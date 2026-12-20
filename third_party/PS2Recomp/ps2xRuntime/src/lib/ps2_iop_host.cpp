#include "ps2_iop_host.h"

#include "ps2_runtime.h"
#include "ps2_stubs.h"
#include "Kernel/Stubs/SIF.h"
#include "runtime/ps2_memory.h"
#include "Kernel/Stubs/MemoryCard.h"
#include "Kernel/Syscalls/Common.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <unordered_map>
#include <utility>
#include <vector>

namespace
{
    // [kimikiss-recomp] Track ISO byte-offset windows for cdrom0: files opened
    // directly from IoPaths::cdImage without requiring an extracted disc folder.
    std::unordered_map<uint64_t, uint64_t> g_isoFileBaseOffsets;

    bool startsWithCdrom0(std::string_view path)
    {
        if (path.size() < 7u)
            return false;
        static constexpr const char kPrefix[] = "cdrom0:";
        for (size_t i = 0u; i < 7u; ++i)
        {
            if (std::tolower(static_cast<unsigned char>(path[i])) != kPrefix[i])
                return false;
        }
        return true;
    }

    std::string extractCdromRelativePath(std::string_view path)
    {
        std::string rel(path.substr(7u));
        if (const size_t semi = rel.find(';'); semi != std::string::npos)
            rel.resize(semi);
        for (char &c : rel)
        {
            if (c == '/')
                c = '\\';
            else
                c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
        }
        while (!rel.empty() && rel.front() == '\\')
            rel.erase(rel.begin());
        return rel;
    }

    bool findIso9660File(const std::filesystem::path &isoPath,
                         std::string_view relPathUpper,
                         uint64_t &outBaseOffset,
                         uint64_t &outSize)
    {
        outBaseOffset = 0u;
        outSize = 0u;
        if (isoPath.empty() || relPathUpper.empty())
            return false;

        std::ifstream f(isoPath, std::ios::binary);
        if (!f.is_open())
            return false;

        constexpr uint64_t kSector = 2048ull;
        uint8_t pvd[kSector]{};
        f.seekg(static_cast<std::streamoff>(16ull * kSector), std::ios::beg);
        if (!f.read(reinterpret_cast<char *>(pvd), kSector) || std::memcmp(pvd + 1, "CD001", 5) != 0)
            return false;

        auto rd32 = [](const uint8_t *p) -> uint32_t
        {
            return static_cast<uint32_t>(p[0]) | (static_cast<uint32_t>(p[1]) << 8u) |
                   (static_cast<uint32_t>(p[2]) << 16u) | (static_cast<uint32_t>(p[3]) << 24u);
        };

        std::vector<std::string> parts;
        size_t pos = 0u;
        while (pos < relPathUpper.size())
        {
            const size_t slash = relPathUpper.find('\\', pos);
            const size_t len = (slash == std::string_view::npos) ? (relPathUpper.size() - pos) : (slash - pos);
            if (len > 0u)
                parts.emplace_back(relPathUpper.substr(pos, len));
            if (slash == std::string_view::npos)
                break;
            pos = slash + 1u;
        }
        if (parts.empty())
            return false;

        uint32_t dirLsn = rd32(pvd + 156 + 2);
        uint32_t dirSize = std::min<uint32_t>(rd32(pvd + 156 + 10), 256u * 1024u);

        for (size_t partIdx = 0u; partIdx < parts.size(); ++partIdx)
        {
            if (dirLsn == 0u || dirSize == 0u)
                return false;
            std::vector<uint8_t> dirBuf(dirSize, 0u);
            f.seekg(static_cast<std::streamoff>(static_cast<uint64_t>(dirLsn) * kSector), std::ios::beg);
            if (!f.read(reinterpret_cast<char *>(dirBuf.data()), dirSize))
                return false;

            const bool wantDir = (partIdx + 1u < parts.size());
            bool found = false;
            for (uint32_t off = 0u; off + 34u <= dirSize;)
            {
                const uint8_t recLen = dirBuf[off];
                if (recLen == 0u)
                {
                    off = ((off / static_cast<uint32_t>(kSector)) + 1u) * static_cast<uint32_t>(kSector);
                    continue;
                }
                if (recLen < 34u || off + recLen > dirSize)
                    break;
                const uint8_t *rec = dirBuf.data() + off;
                const uint8_t nameLen = rec[32];
                const bool isDir = (rec[25] & 0x02u) != 0u;
                if (nameLen > 0u && 33u + nameLen <= recLen && isDir == wantDir)
                {
                    std::string name(reinterpret_cast<const char *>(rec + 33), nameLen);
                    if (const size_t semi = name.find(';'); semi != std::string::npos)
                        name.resize(semi);
                    for (char &c : name)
                        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                    if (name == parts[partIdx])
                    {
                        const uint32_t entryLsn = rd32(rec + 2);
                        const uint32_t entrySize = rd32(rec + 10);
                        if (wantDir)
                        {
                            dirLsn = entryLsn;
                            dirSize = std::min<uint32_t>(entrySize, 256u * 1024u);
                        }
                        else
                        {
                            outBaseOffset = static_cast<uint64_t>(entryLsn) * kSector;
                            outSize = static_cast<uint64_t>(entrySize);
                        }
                        found = true;
                        break;
                    }
                }
                off += recLen;
            }
            if (!found)
                return false;
        }
        return outSize > 0u;
    }
}

#if !defined(_WIN32)
#include <sys/types.h>
#endif

PS2IopHostAdapter::CallScope::CallScope(PS2IopHostAdapter &owner, R5900Context *context, uint8_t *rdram)
    : m_lock(owner.m_callMutex),
      m_owner(&owner),
      m_previousContext(owner.m_activeContext),
      m_previousRdram(owner.m_activeRdram),
      m_previousToken(owner.m_activeToken)
{
    m_token = owner.m_nextToken++;
    if (m_token == 0)
    {
        m_token = owner.m_nextToken++;
    }
    owner.m_activeContext = context;
    owner.m_activeRdram = rdram;
    owner.m_activeToken = m_token;
}

PS2IopHostAdapter::CallScope::~CallScope()
{
    release();
}

PS2IopHostAdapter::CallScope::CallScope(CallScope &&other) noexcept
    : m_lock(std::move(other.m_lock)),
      m_owner(std::exchange(other.m_owner, nullptr)),
      m_previousContext(other.m_previousContext),
      m_previousRdram(other.m_previousRdram),
      m_previousToken(other.m_previousToken),
      m_token(other.m_token)
{
}

PS2IopHostAdapter::CallScope &PS2IopHostAdapter::CallScope::operator=(CallScope &&other) noexcept
{
    if (this != &other)
    {
        release();
        m_lock = std::move(other.m_lock);
        m_owner = std::exchange(other.m_owner, nullptr);
        m_previousContext = other.m_previousContext;
        m_previousRdram = other.m_previousRdram;
        m_previousToken = other.m_previousToken;
        m_token = other.m_token;
    }
    return *this;
}

void PS2IopHostAdapter::CallScope::release()
{
    if (m_owner)
    {
        m_owner->m_activeContext = m_previousContext;
        m_owner->m_activeRdram = m_previousRdram;
        m_owner->m_activeToken = m_previousToken;
        m_owner = nullptr;
    }
}

PS2IopHostAdapter::PS2IopHostAdapter(PS2Runtime &runtime)
    : m_runtime(runtime)
{
}

PS2IopHostAdapter::~PS2IopHostAdapter()
{
    std::lock_guard<std::mutex> lock(m_hostFileMutex);
    for (auto &[handle, file] : m_hostFiles)
    {
        (void)handle;
        if (file.stream)
        {
            std::fclose(file.stream);
        }
    }
    m_hostFiles.clear();
}

PS2IopHostAdapter::CallScope PS2IopHostAdapter::enterCall(R5900Context *context, uint8_t *rdram)
{
    return CallScope(*this, context, rdram);
}

bool PS2IopHostAdapter::guestRange(uint32_t address, size_t size, uint8_t *&begin) const
{
    begin = nullptr;
    uint8_t *const rdram = m_activeRdram
                               ? m_activeRdram
                               : m_runtime.memory().getRDRAM();
    if (!rdram)
    {
        return false;
    }
    if (size == 0)
    {
        begin = getMemPtr(rdram, address);
        return begin != nullptr;
    }
    if (size - 1 > std::numeric_limits<uint32_t>::max() - address)
    {
        return false;
    }
    uint8_t *const first = getMemPtr(rdram, address);
    uint8_t *const last = getMemPtr(rdram, address + static_cast<uint32_t>(size - 1));
    if (!first || !last || last < first || static_cast<size_t>(last - first) != size - 1)
    {
        return false;
    }
    begin = first;
    return true;
}

bool PS2IopHostAdapter::readGuest(uint32_t address, void *destination, size_t size) const
{
    if (!destination && size != 0)
    {
        return false;
    }
    uint8_t *source = nullptr;
    if (!guestRange(address, size, source))
    {
        return false;
    }
    if (size != 0)
    {
        std::memcpy(destination, source, size);
    }
    return true;
}

bool PS2IopHostAdapter::writeGuest(uint32_t address, const void *source, size_t size)
{
    if (!source && size != 0)
    {
        return false;
    }
    uint8_t *destination = nullptr;
    if (!guestRange(address, size, destination))
    {
        return false;
    }
    if (size != 0)
    {
        uint8_t *const rdram = m_activeRdram ? m_activeRdram : m_runtime.memory().getRDRAM();
        ps2TraceGuestRangeWrite(rdram, address, static_cast<uint32_t>(size), "IopHost::writeGuest", nullptr);
        std::memcpy(destination, source, size);
    }
    return true;
}

bool PS2IopHostAdapter::zeroGuest(uint32_t address, size_t size)
{
    uint8_t *destination = nullptr;
    if (!guestRange(address, size, destination))
    {
        return false;
    }
    if (size != 0)
    {
        uint8_t *const rdram = m_activeRdram ? m_activeRdram : m_runtime.memory().getRDRAM();
        ps2TraceGuestRangeWrite(rdram, address, static_cast<uint32_t>(size), "IopHost::zeroGuest", nullptr);
        std::memset(destination, 0, size);
    }
    return true;
}

bool PS2IopHostAdapter::normalizeGuestAddress(uint32_t address, uint32_t &normalized) const
{
    bool scratchpad = false;
    if (!ps2ResolveGuestPointer(address, normalized, scratchpad) || scratchpad)
    {
        normalized = 0;
        return false;
    }
    return true;
}

bool PS2IopHostAdapter::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    return m_runtime.readIopMemory(address, destination, size);
}

bool PS2IopHostAdapter::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    return m_runtime.writeIopMemory(address, source, size);
}

bool PS2IopHostAdapter::zeroIopMemory(uint32_t address, size_t size)
{
    return m_runtime.zeroIopMemory(address, size);
}

bool PS2IopHostAdapter::normalizeIopAddress(uint32_t address, uint32_t &normalized) const
{
    if (!m_runtime.isIopMemoryRange(address, 0u))
    {
        normalized = 0u;
        return false;
    }
    normalized = address & 0x1FFFFFFFu;
    return true;
}

uint32_t PS2IopHostAdapter::allocateIopHandle(ps2x::iop::IopHandleKind kind)
{
    uint8_t *const rdram = m_activeRdram
                               ? m_activeRdram
                               : m_runtime.memory().getRDRAM();
    if (!rdram)
    {
        return 0;
    }
    return kind == ps2x::iop::IopHandleKind::RpcPacket
               ? rpcAllocPacketAddr(rdram)
               : rpcAllocServerAddr(rdram);
}

uint32_t PS2IopHostAdapter::allocateGuest(uint32_t size, uint32_t alignment)
{
    return m_runtime.guestMalloc(size, alignment);
}

void PS2IopHostAdapter::freeGuest(uint32_t address)
{
    m_runtime.guestFree(address);
}

void PS2IopHostAdapter::audioCommand(uint32_t sid,
                                     uint32_t function,
                                     ps2x::iop::GuestBuffer send,
                                     ps2x::iop::GuestBuffer receive)
{
    uint8_t *sendPointer = nullptr;
    uint8_t *receivePointer = nullptr;
    if (send.address && !guestRange(send.address, send.size, sendPointer))
    {
        sendPointer = nullptr;
    }
    if (receive.address && !guestRange(receive.address, receive.size, receivePointer))
    {
        receivePointer = nullptr;
    }
    m_runtime.audioBackend().onSoundCommand(sid,
                                            function,
                                            sendPointer,
                                            send.size,
                                            receivePointer,
                                            receive.size);
}

void PS2IopHostAdapter::audioSamples(const int16_t *stereo, uint32_t frames)
{
    m_runtime.hostAudio().pushSamples(stereo, frames);
}

std::string PS2IopHostAdapter::hostPath(ps2x::iop::HostPathKind kind) const
{
    const PS2Runtime::IoPaths &paths = PS2Runtime::getIoPaths();
    switch (kind)
    {
    case ps2x::iop::HostPathKind::CdRoot:
        return paths.cdRoot.string();
    case ps2x::iop::HostPathKind::CdImage:
        return paths.cdImage.string();
    case ps2x::iop::HostPathKind::HostRoot:
        return paths.hostRoot.string();
    case ps2x::iop::HostPathKind::MemoryCardRoot:
        return paths.mcRoot.string();
    case ps2x::iop::HostPathKind::ModRoot:
        return paths.modRoot.string();
    case ps2x::iop::HostPathKind::ElfDirectory:
    default:
        return paths.elfDirectory.string();
    }
}

std::string PS2IopHostAdapter::translateGuestPath(std::string_view path) const
{
    const PS2Runtime::IoPaths &paths = PS2Runtime::getIoPaths();
    // [kimikiss-recomp] Check loose-file mod overlay first for cdrom0: opens.
    if (!paths.modRoot.empty())
    {
        const PS2VfsMounts modMounts{paths.hostRoot, paths.modRoot, paths.mcRoot};
        std::filesystem::path modHostPath;
        std::error_code ec;
        if (m_runtime.vfs().resolveHostPath(path, modMounts, modHostPath) &&
            std::filesystem::is_regular_file(modHostPath, ec))
        {
            return modHostPath.string();
        }
    }
    const PS2VfsMounts mounts{paths.hostRoot, paths.cdRoot, paths.mcRoot};
    std::filesystem::path hostPath;
    if (m_runtime.vfs().resolveHostPath(path, mounts, hostPath))
    {
        std::error_code ec;
        if (std::filesystem::is_regular_file(hostPath, ec))
            return hostPath.string();
    }

    // [kimikiss-recomp] Fall back to opening cdrom0: files directly from IoPaths::cdImage
    // so running from an ISO never requires an extracted MODULES\ folder on disk.
    if (startsWithCdrom0(path) && !paths.cdImage.empty())
    {
        std::error_code ec;
        if (std::filesystem::is_regular_file(paths.cdImage, ec))
        {
            const std::string rel = extractCdromRelativePath(path);
            if (!rel.empty())
            {
                return std::string("__iso__:") + rel;
            }
        }
    }

    if (!hostPath.empty())
        return hostPath.string();
    return {};
}

uint64_t PS2IopHostAdapter::openHostFile(std::string_view path)
{
    if (path.empty())
    {
        return 0u;
    }

    // [kimikiss-recomp] Direct ISO9660 read path for cdrom0: files (e.g. IOPRP310.IMG / *.IRX).
    constexpr std::string_view kIsoPrefix = "__iso__:";
    if (path.size() > kIsoPrefix.size() && path.substr(0, kIsoPrefix.size()) == kIsoPrefix)
    {
        const std::filesystem::path isoPath = PS2Runtime::getIoPaths().cdImage;
        uint64_t baseOffset = 0u;
        uint64_t fileSize = 0u;
        if (!findIso9660File(isoPath, path.substr(kIsoPrefix.size()), baseOffset, fileSize))
        {
            return 0u;
        }
#if defined(_WIN32)
        std::FILE *stream = ::_wfopen(isoPath.c_str(), L"rb");
#else
        std::FILE *stream = std::fopen(isoPath.string().c_str(), "rb");
#endif
        if (!stream)
        {
            return 0u;
        }
        std::lock_guard<std::mutex> lock(m_hostFileMutex);
        uint64_t handle = m_nextHostFileHandle++;
        if (handle == 0u)
        {
            handle = m_nextHostFileHandle++;
        }
        m_hostFiles.emplace(handle, HostFile{stream, fileSize});
        g_isoFileBaseOffsets[handle] = baseOffset;
        return handle;
    }

    const std::filesystem::path hostPath{std::string(path)};
#if defined(_WIN32)
    std::FILE *stream = ::_wfopen(hostPath.c_str(), L"rb");
#else
    std::FILE *stream = std::fopen(hostPath.string().c_str(), "rb");
#endif
    if (!stream)
    {
        return 0u;
    }

    std::error_code error;
    const uint64_t size = std::filesystem::file_size(hostPath, error);
    if (error)
    {
        std::fclose(stream);
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_hostFileMutex);
    uint64_t handle = m_nextHostFileHandle++;
    if (handle == 0u)
    {
        handle = m_nextHostFileHandle++;
    }
    m_hostFiles.emplace(handle, HostFile{stream, size});
    return handle;
}

bool PS2IopHostAdapter::hostFileSize(uint64_t handle, uint64_t &size) const
{
    size = 0u;
    std::lock_guard<std::mutex> lock(m_hostFileMutex);
    const auto it = m_hostFiles.find(handle);
    if (it == m_hostFiles.end() || !it->second.stream)
    {
        return false;
    }
    size = it->second.size;
    return true;
}

bool PS2IopHostAdapter::readHostFile(uint64_t handle,
                                     uint64_t offset,
                                     void *destination,
                                     size_t size,
                                     size_t &bytesRead)
{
    bytesRead = 0u;
    if (!destination && size != 0u)
    {
        return false;
    }

    std::lock_guard<std::mutex> lock(m_hostFileMutex);
    const auto it = m_hostFiles.find(handle);
    if (it == m_hostFiles.end() || !it->second.stream)
    {
        return false;
    }

    uint64_t baseOffset = 0u;
    if (const auto isoIt = g_isoFileBaseOffsets.find(handle); isoIt != g_isoFileBaseOffsets.end())
    {
        baseOffset = isoIt->second;
        if (offset >= it->second.size)
        {
            bytesRead = 0u;
            return true;
        }
        const uint64_t remaining = it->second.size - offset;
        if (size > remaining)
        {
            size = static_cast<size_t>(remaining);
        }
    }

    const uint64_t filePos = baseOffset + offset;
#if defined(_WIN32)
    if (filePos > static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) ||
        _fseeki64(it->second.stream, static_cast<int64_t>(filePos), SEEK_SET) != 0)
#else
    if (filePos > static_cast<uint64_t>(std::numeric_limits<off_t>::max()) ||
        fseeko(it->second.stream, static_cast<off_t>(filePos), SEEK_SET) != 0)
#endif
    {
        return false;
    }

    bytesRead = size == 0u
                    ? 0u
                    : std::fread(destination, 1u, size, it->second.stream);
    if (bytesRead < size && std::ferror(it->second.stream))
    {
        std::clearerr(it->second.stream);
        return false;
    }
    return true;
}

void PS2IopHostAdapter::closeHostFile(uint64_t handle)
{
    std::FILE *stream = nullptr;
    {
        std::lock_guard<std::mutex> lock(m_hostFileMutex);
        const auto it = m_hostFiles.find(handle);
        if (it == m_hostFiles.end())
        {
            return;
        }
        stream = it->second.stream;
        m_hostFiles.erase(it);
        g_isoFileBaseOffsets.erase(handle);
    }
    if (stream)
    {
        std::fclose(stream);
    }
}

int32_t PS2IopHostAdapter::memoryCard(const ps2x::iop::MemoryCardRequest &request)
{
    using Handler = void (*)(uint8_t *, R5900Context *, PS2Runtime *);
    Handler handler = nullptr;
    switch (request.operation)
    {
    case ps2x::iop::MemoryCardOperation::Init:
        handler = ps2_stubs::sceMcInit;
        break;
    case ps2x::iop::MemoryCardOperation::GetInfo:
        handler = ps2_stubs::sceMcGetInfo;
        break;
    case ps2x::iop::MemoryCardOperation::Open:
        handler = ps2_stubs::sceMcOpen;
        break;
    case ps2x::iop::MemoryCardOperation::Close:
        handler = ps2_stubs::sceMcClose;
        break;
    case ps2x::iop::MemoryCardOperation::Seek:
        handler = ps2_stubs::sceMcSeek;
        break;
    case ps2x::iop::MemoryCardOperation::Read:
        handler = ps2_stubs::sceMcRead;
        break;
    case ps2x::iop::MemoryCardOperation::Write:
        handler = ps2_stubs::sceMcWrite;
        break;
    case ps2x::iop::MemoryCardOperation::Flush:
        handler = ps2_stubs::sceMcFlush;
        break;
    case ps2x::iop::MemoryCardOperation::Chdir:
        handler = ps2_stubs::sceMcChdir;
        break;
    case ps2x::iop::MemoryCardOperation::GetDir:
        handler = ps2_stubs::sceMcGetDir;
        break;
    case ps2x::iop::MemoryCardOperation::SetFileInfo:
        handler = ps2_stubs::sceMcSetFileInfo;
        break;
    case ps2x::iop::MemoryCardOperation::Delete:
        handler = ps2_stubs::sceMcDelete;
        break;
    case ps2x::iop::MemoryCardOperation::Format:
        handler = ps2_stubs::sceMcFormat;
        break;
    case ps2x::iop::MemoryCardOperation::Unformat:
        handler = ps2_stubs::sceMcUnformat;
        break;
    case ps2x::iop::MemoryCardOperation::Mkdir:
        handler = ps2_stubs::sceMcMkdir;
        break;
    }
    if (!handler)
    {
        return -1;
    }

    R5900Context context{};
    for (size_t i = 0; i < 4u; ++i)
    {
        setRegU32(&context, static_cast<int>(4 + i), request.arguments[i]);
    }

    // EE n32 ABI: the fifth argument travels in $t0, matching the sceMc* stubs.
    setRegU32(&context, 8, request.arguments[4]);

    handler(m_activeRdram ? m_activeRdram : m_runtime.memory().getRDRAM(),
            &context,
            &m_runtime);
    return ps2_stubs::getMemoryCardDebugSnapshot().lastResult;
}

bool PS2IopHostAdapter::hasGuestFunction(uint32_t address) const
{
    return m_runtime.hasFunction(address);
}

bool PS2IopHostAdapter::invokeGuestFunction(uint64_t callToken,
                                            uint32_t address,
                                            uint32_t a0,
                                            uint32_t a1,
                                            uint32_t a2,
                                            uint32_t a3,
                                            uint32_t *resultAddress)
{
    (void)callToken;
    (void)address;
    (void)a0;
    (void)a1;
    (void)a2;
    (void)a3;
    if (resultAddress)
    {
        *resultAddress = 0u;
    }
    return false;
}

bool PS2IopHostAdapter::sendSifCommand(uint32_t commandId,
                                       const void *packet,
                                       size_t packetSize)
{
    uint8_t *const rdram = m_activeRdram
                               ? m_activeRdram
                               : m_runtime.memory().getRDRAM();
    return ps2_stubs::dispatchSifCommand(rdram,
                                         &m_runtime,
                                         commandId,
                                         packet,
                                         packetSize);
}

void PS2IopHostAdapter::log(ps2x::iop::LogLevel level, std::string_view message)
{
    const char *prefix = "[ps2xIOP]";
    if (level == ps2x::iop::LogLevel::Warning)
    {
        prefix = "[ps2xIOP:warning]";
    }
    else if (level == ps2x::iop::LogLevel::Error)
    {
        prefix = "[ps2xIOP:error]";
    }
    std::cerr << prefix << ' ' << message << std::endl;
}
