#include "iop_cdvd.h"

#include "../core/iop_cpu.h"
#include "../core/iop_kernel.h"
#include "../core/iop_memory.h"
#include "ps2x/iop/iop_host.h"
#include "ps2x/iop/ps2_path.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <functional>
#include <limits>
#include <mutex>
#include <string>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace ps2x::iop
{
    namespace
    {
        struct SharedModExtent
        {
            std::filesystem::path hostPath;
            uint32_t lsn = 0u;
            uint32_t size = 0u;
            uint32_t sectors = 0u;
        };

        std::mutex g_sharedModMutex;
        std::vector<SharedModExtent> g_sharedModExtents;
    }

    // [kimikiss-recomp] Exposed so EE-side Stubs/CD.cpp (sceCdRead) can read
    // the exact virtual LSNs handed out by IOP IopCdvd::searchFile().
    bool isActiveModOverlayLsn(uint32_t lsn)
    {
        std::lock_guard<std::mutex> lock(g_sharedModMutex);
        for (const SharedModExtent &e : g_sharedModExtents)
        {
            if (lsn >= e.lsn && lsn < e.lsn + e.sectors)
                return true;
        }
        return false;
    }

    bool readActiveModOverlaySectors(uint32_t lsn, uint32_t sectors, uint8_t *dst, size_t byteCount)
    {
        if (!dst || byteCount == 0u || sectors == 0u)
            return false;

        std::filesystem::path hostPath;
        uint32_t baseLsn = 0u;
        uint32_t fileSize = 0u;
        {
            std::lock_guard<std::mutex> lock(g_sharedModMutex);
            for (const SharedModExtent &e : g_sharedModExtents)
            {
                if (lsn >= e.lsn && lsn < e.lsn + e.sectors)
                {
                    hostPath = e.hostPath;
                    baseLsn = e.lsn;
                    fileSize = e.size;
                    break;
                }
            }
        }
        if (hostPath.empty())
            return false;

        std::memset(dst, 0, byteCount);
        const uint64_t offset = static_cast<uint64_t>(lsn - baseLsn) * 2048ull;
        if (offset >= fileSize)
            return true;

        const size_t wanted = static_cast<size_t>(
            std::min<uint64_t>(byteCount, static_cast<uint64_t>(fileSize) - offset));
#if defined(_WIN32)
        std::FILE *f = ::_wfopen(hostPath.c_str(), L"rb");
#else
        std::FILE *f = std::fopen(hostPath.string().c_str(), "rb");
#endif
        if (!f)
            return false;
#if defined(_WIN32)
        const bool seekOk = _fseeki64(f, static_cast<int64_t>(offset), SEEK_SET) == 0;
#else
        const bool seekOk = fseeko(f, static_cast<off_t>(offset), SEEK_SET) == 0;
#endif
        const size_t got = seekOk ? std::fread(dst, 1u, wanted, f) : 0u;
        std::fclose(f);
        return seekOk && got == wanted;
    }
}

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kSectorSize = 2048u;
        constexpr uint32_t kPrimaryVolumeDescriptorLsn = 16u;
        constexpr uint32_t kVolumeDescriptorTerminatorLsn = 17u;
        constexpr uint32_t kFirstDirectoryLsn = 20u;
        constexpr uint32_t kCdvdErrorNone = 0u;
        constexpr uint32_t kCdvdErrorRead = 0x30u;
        constexpr uint32_t kCdvdTypePs2Dvd = 0x14u;
        constexpr uint32_t kCdvdReadyComplete = 2u;
        constexpr uint32_t kCdvdStatusPause = 0x0Au;
        constexpr uint32_t kCdvdInitExit = 5u;
        constexpr uint32_t kCdvdCallbackRead = 1u;
        constexpr uint32_t kCdvdCallbackSeek = 4u;
        constexpr uint32_t kCdvdInterruptReadyBits = 0x29u;
        constexpr uint32_t kEventFlagMulti = 2u;
        constexpr uint32_t kCdvdStreamTimeout = 5000u;
        constexpr uint32_t kCdvdSyncTimeout = 15000u;
        constexpr uint32_t kCdvdmanVersion = 0x0226u;

        bool cdvdTraceEnabled()
        {
            static const bool enabled = std::getenv("PS2X_TRACE_CDVD") != nullptr;
            return enabled;
        }

        uint32_t alignSectors(uint64_t bytes)
        {
            return static_cast<uint32_t>((bytes + kSectorSize - 1u) / kSectorSize);
        }

        void writeLe16(uint8_t *destination, uint16_t value)
        {
            destination[0] = static_cast<uint8_t>(value);
            destination[1] = static_cast<uint8_t>(value >> 8u);
        }

        void writeBe16(uint8_t *destination, uint16_t value)
        {
            destination[0] = static_cast<uint8_t>(value >> 8u);
            destination[1] = static_cast<uint8_t>(value);
        }

        void writeLe32(uint8_t *destination, uint32_t value)
        {
            for (uint32_t i = 0u; i < 4u; ++i)
                destination[i] = static_cast<uint8_t>(value >> (i * 8u));
        }

        void writeBe32(uint8_t *destination, uint32_t value)
        {
            for (uint32_t i = 0u; i < 4u; ++i)
                destination[i] = static_cast<uint8_t>(value >> ((3u - i) * 8u));
        }

        void writeBoth16(uint8_t *destination, uint16_t value)
        {
            writeLe16(destination, value);
            writeBe16(destination + 2u, value);
        }

        void writeBoth32(uint8_t *destination, uint32_t value)
        {
            writeLe32(destination, value);
            writeBe32(destination + 4u, value);
        }

        std::string isoName(const std::filesystem::path &path, bool directory)
        {
            std::string name = path.filename().string();
            for (char &character : name)
            {
                const unsigned char byte = static_cast<unsigned char>(character);
                character = byte < 0x80u ? static_cast<char>(std::toupper(byte)) : '_';
            }
            if (name.size() > 200u)
                name.resize(200u);
            if (!directory && name.find(';') == std::string::npos)
                name += ";1";
            return name;
        }

        size_t directoryRecordSize(size_t identifierSize)
        {
            const size_t unpadded = 33u + identifierSize;
            return unpadded + (unpadded & 1u);
        }

        uint32_t directoryBytesFor(const std::vector<size_t> &identifierSizes)
        {
            uint64_t cursor = 0u;
            for (const size_t identifierSize : identifierSizes)
            {
                const uint64_t recordSize = directoryRecordSize(identifierSize);
                const uint64_t sectorOffset = cursor % kSectorSize;
                if (sectorOffset + recordSize > kSectorSize)
                    cursor += kSectorSize - sectorOffset;
                cursor += recordSize;
            }
            return static_cast<uint32_t>(std::max<uint64_t>(kSectorSize, alignSectors(cursor) * kSectorSize));
        }

        std::string normalizedIsoComponent(std::string_view value)
        {
            std::string result(value);
            const size_t semicolon = result.rfind(';');
            if (semicolon != std::string::npos && semicolon + 1u < result.size() &&
                std::all_of(result.begin() + static_cast<std::ptrdiff_t>(semicolon + 1u), result.end(),
                            [](unsigned char ch)
                            { return std::isdigit(ch) != 0; }))
            {
                result.resize(semicolon);
            }
            std::transform(result.begin(), result.end(), result.begin(),
                           [](unsigned char ch)
                           { return static_cast<char>(std::toupper(ch)); });
            return result;
        }

        std::string normalizeIsoPathKey(std::string_view value)
        {
            std::string result;
            result.reserve(value.size() + 1u);
            result.push_back('\\');
            for (const char character : value)
            {
                if (character == '/' || character == '\\')
                {
                    if (result.size() != 1u && result.back() != '\\')
                        result.push_back('\\');
                    continue;
                }
                result.push_back(static_cast<char>(std::toupper(static_cast<unsigned char>(character))));
            }
            const size_t semicolon = result.find(';');
            if (semicolon != std::string::npos)
                result.resize(semicolon);
            while (result.size() > 1u && result.back() == '\\')
                result.pop_back();
            return result;
        }

        uint32_t readLe32(const uint8_t *source)
        {
            return static_cast<uint32_t>(source[0]) |
                   (static_cast<uint32_t>(source[1]) << 8u) |
                   (static_cast<uint32_t>(source[2]) << 16u) |
                   (static_cast<uint32_t>(source[3]) << 24u);
        }

        uint16_t readLe16(const uint8_t *source)
        {
            return static_cast<uint16_t>(source[0]) |
                   static_cast<uint16_t>(static_cast<uint16_t>(source[1]) << 8u);
        }

        size_t writeDirectoryRecord(uint8_t *destination,
                                    uint32_t lsn,
                                    uint32_t size,
                                    bool directory,
                                    const uint8_t *identifier,
                                    size_t identifierSize)
        {
            const size_t recordSize = directoryRecordSize(identifierSize);
            std::memset(destination, 0, recordSize);
            destination[0] = static_cast<uint8_t>(recordSize);
            writeBoth32(destination + 2u, lsn);
            writeBoth32(destination + 10u, size);
            destination[25] = directory ? 2u : 0u;
            writeBoth16(destination + 28u, 1u);
            destination[32] = static_cast<uint8_t>(identifierSize);
            std::memcpy(destination + 33u, identifier, identifierSize);
            return recordSize;
        }
    }

    class IopCdvd::Impl
    {
    public:
        struct Callback
        {
            uint32_t address = 0u;
            uint32_t gp = 0u;
        };

        struct IsoNode
        {
            std::filesystem::path hostPath;
            std::string identifier;
            size_t parent = 0u;
            bool directory = false;
            uint32_t lsn = 0u;
            uint32_t size = 0u;
            uint32_t sectors = 0u;
            uint64_t handle = 0u;
            std::vector<size_t> children;
        };

        struct RealIsoEntry
        {
            uint32_t lsn = 0u;
            uint32_t size = 0u;
            bool directory = false;
        };

        // [kimikiss-recomp] Loose-file mod overlay entry mapped into a virtual
        // LSN window strictly beyond the end of the real ISO.
        struct ModOverlayEntry
        {
            std::filesystem::path hostPath;
            std::string leafName;
            uint32_t lsn = 0u;
            uint32_t size = 0u;
            uint32_t sectors = 0u;
            uint64_t handle = 0u;
        };

        Impl(IopHost &hostRef, IopMemory &memoryRef, IopKernel &kernelRef)
            : host(hostRef), memory(memoryRef), kernel(kernelRef)
        {
        }

        ~Impl()
        {
            closeFiles();
        }

        void reset()
        {
            closeFiles();
            callback = {};
            initialized = false;
            mediaMode = 0u;
            currentLsn = 0u;
            lastError = kCdvdErrorNone;
            streamFlag = 0u;
            lastReadTimeout = 0u;
            interruptEventFlagId = 0;
            fsvEventFlagId = 0;
            virtualIsoBuilt = false;
            virtualIsoValid = false;
            completionCallback.reset();
            nodes.clear();
            metadataSectors.clear();
            imageHandle = 0u;
            fsvBuffer = 0u;
            realIsoEntries.clear();
            realIsoIndexBuilt = false;
            realIsoIndexValid = false;
            realIsoEndSector = 32u;
            modEntries.clear();
            modOverlayBuilt = false;
            {
                std::lock_guard<std::mutex> lock(ps2x::iop::g_sharedModMutex);
                ps2x::iop::g_sharedModExtents.clear();
            }
        }

        bool dispatchImport(uint16_t ordinal, IopCpuState &cpu)
        {
            const uint32_t a0 = cpu.gpr[4];
            const uint32_t a1 = cpu.gpr[5];
            const uint32_t a2 = cpu.gpr[6];

            if (cdvdTraceEnabled())
            {
                std::fprintf(stderr,
                             "[cdvd] ordinal=%u a0=0x%08X a1=0x%08X a2=0x%08X pc=0x%08X ra=0x%08X\n",
                             static_cast<unsigned>(ordinal), a0, a1, a2, cpu.pc, cpu.gpr[31]);
            }

            switch (ordinal)
            {
            case 4: // sceCdInit
                initialized = a0 != kCdvdInitExit;
                if (initialized)
                {
                    callback = {};
                    completionCallback.reset();
                }
                lastError = kCdvdErrorNone;
                cpu.gpr[2] = 1u;
                return true;

            case 5: // sceCdStandby
                cpu.gpr[2] = 1u;
                return true;

            case 6: // sceCdRead
                if (readSectors(a0, a1, a2))
                {
                    signalCommandComplete();
                    if (callback.address != 0u)
                    {
                        completionCallback = CompletionCallback{
                            callback.address,
                            callback.gp,
                            kCdvdCallbackRead,
                        };
                    }
                    cpu.gpr[2] = 1u;
                }
                else
                    cpu.gpr[2] = 0u;
                return true;

            case 7: // sceCdSeek
                currentLsn = a0;
                lastError = kCdvdErrorNone;
                signalCommandComplete();
                if (callback.address != 0u)
                {
                    completionCallback = CompletionCallback{
                        callback.address,
                        callback.gp,
                        kCdvdCallbackSeek,
                    };
                }
                cpu.gpr[2] = 1u;
                return true;

            case 8: // sceCdGetError
                cpu.gpr[2] = lastError;
                return true;

            case 10: // sceCdSearchFile
                cpu.gpr[2] = searchFile(a0, a1) ? 1u : 0u;
                return true;

            case 11: // sceCdSync
                cpu.gpr[2] = 0u;
                return true;

            case 12: // sceCdGetDiskType
                cpu.gpr[2] = kCdvdTypePs2Dvd;
                return true;

            case 13: // sceCdDiskReady
                cpu.gpr[2] = kCdvdReadyComplete;
                return true;

            case 28: // sceCdStatus
                cpu.gpr[2] = kCdvdStatusPause;
                return true;

            case 37: // sceCdCallback
            {
                const uint32_t previous = callback.address;
                callback = {a0, cpu.gpr[28]};
                cpu.gpr[2] = previous;
                return true;
            }

            case 50: // sceCdSC
            {
                const int32_t code = static_cast<int32_t>(a0);
                switch (code)
                {
                case -23: // Translate a logical sector for a dual-layer disc.
                    // The host image exposes one continuous LSN space, so no layer offset is required.
                    cpu.gpr[2] = a1 != 0u ? memory.read32(a1) : 0u;
                    return true;
                case -18:
                    lastReadTimeout = a1 != 0u ? memory.read32(a1) : 0u;
                    cpu.gpr[2] = 0u;
                    return true;
                case -17:
                    cpu.gpr[2] = kCdvdStreamTimeout;
                    return true;
                case -15:
                    cpu.gpr[2] = kCdvdSyncTimeout;
                    return true;
                case -11:
                    cpu.gpr[2] = static_cast<uint32_t>(ensureInterruptEventFlag());
                    return true;
                case -10: // g_fio_fsv_evfid file-search / EE-RPC lock
                {
                    // cdvdman: sceCdSC(0xFFFFFFF6, &param)
                    //   *param != 0 -> WaitEventFlag(g_fio_fsv_evfid, 1, WEF_AND|WEF_CLEAR)
                    //   *param == 0 -> SetEventFlag(g_fio_fsv_evfid, 1)
                    // Returns *param. The driver's callers sit in the nested RPC
                    // handler, where a real block is impossible; the HLE search is
                    // synchronous, so treat that case as acquired.
                    const uint32_t value = a1 != 0u ? memory.read32(a1) : 0u;
                    const int eventId = ensureFsvEventFlag();
                    if (value != 0u)
                    {
                        const IopKernel::EventFlagWait result =
                            kernel.waitInternalEventFlag(eventId, 1u, 0x10u, cpu, 0u);
                        if (result == IopKernel::EventFlagWait::NotBlockable && cdvdTraceEnabled())
                        {
                            std::fprintf(stderr,
                                         "[cdvd] fsv wait not blockable pc=0x%08X ra=0x%08X\n",
                                         cpu.pc,
                                         cpu.gpr[31]);
                        }
                    }
                    else
                    {
                        (void)kernel.setInternalEventFlag(eventId, 1u);
                    }
                    cpu.gpr[2] = value;
                    return true;
                }
                case -9:
                    cpu.gpr[2] = kCdvdmanVersion;
                    return true;
                case -2:
                    lastError = a1 != 0u ? memory.read8(a1) : kCdvdErrorNone;
                    cpu.gpr[2] = lastError;
                    return true;
                case -1:
                case 0:
                case 1:
                case 2:
                    if (a1 != 0u)
                        memory.write32(a1, lastError & 0xFFu);
                    if (code != -1)
                        streamFlag = static_cast<uint32_t>(code);
                    cpu.gpr[2] = streamFlag;
                    return true;
                default:
                    // sceCdSC is intentionally extensible; unsupported controls are no-ops in cdvdman.
                    cpu.gpr[2] = 0u;
                    return true;
                }
            }

            case 75: // sceCdMmode
                mediaMode = a0;
                cpu.gpr[2] = 1u;
                return true;

            case 47: // sceGetFsvRbuf
            {
                if (fsvBuffer == 0u)
                    fsvBuffer = memory.allocate(42128u, 64u);
                cpu.gpr[2] = fsvBuffer;
                return true;
            }

            case 84: // sceCdLayerSearchFile
                // Layer 0 lives on the physical disc; layer 1 only exists on
                // dual-layer media.
                cpu.gpr[2] = (a2 == 0u && searchFile(a0, a1)) ? 1u : 0u;
                return true;

            default:
                return false;
            }
        }

        std::optional<CompletionCallback> takeCompletionCallback() noexcept
        {
            std::optional<CompletionCallback> result = completionCallback;
            completionCallback.reset();
            return result;
        }

    private:
        int ensureInterruptEventFlag()
        {
            if (interruptEventFlagId == 0)
            {
                interruptEventFlagId = kernel.createInternalEventFlag(
                    kEventFlagMulti, 0u, kCdvdInterruptReadyBits);
                if (cdvdTraceEnabled())
                {
                    std::fprintf(stderr,
                                 "[cdvd] created interrupt event flag id=%d initial=0x%02X\n",
                                 interruptEventFlagId,
                                 static_cast<unsigned>(kCdvdInterruptReadyBits));
                }
            }
            return interruptEventFlagId;
        }

        int ensureFsvEventFlag()
        {
            if (fsvEventFlagId == 0)
            {
                // cdvdman creates the FSV flag with bit 1 set (unlocked).
                fsvEventFlagId = kernel.createInternalEventFlag(kEventFlagMulti, 0u, 1u);
                if (cdvdTraceEnabled())
                    std::fprintf(stderr, "[cdvd] created fsv event flag id=%d bits=1\n", fsvEventFlagId);
            }
            return fsvEventFlagId;
        }

        void signalCommandComplete()
        {
            if (interruptEventFlagId != 0)
            {
                (void)kernel.setInternalEventFlag(interruptEventFlagId, kCdvdInterruptReadyBits);
                if (cdvdTraceEnabled())
                {
                    std::fprintf(stderr,
                                 "[cdvd] signalCommandComplete event=%d bits=0x%02X\n",
                                 interruptEventFlagId,
                                 static_cast<unsigned>(kCdvdInterruptReadyBits));
                }
            }
        }

        void closeFiles()
        {
            if (imageHandle != 0u)
                host.closeHostFile(imageHandle);
            imageHandle = 0u;
            for (IsoNode &node : nodes)
            {
                if (node.handle != 0u)
                    host.closeHostFile(node.handle);
                node.handle = 0u;
            }
            for (auto &[key, entry] : modEntries)
            {
                (void)key;
                if (entry.handle != 0u)
                    host.closeHostFile(entry.handle);
                entry.handle = 0u;
            }
        }

        bool addDirectory(size_t parent, const std::filesystem::path &path)
        {
            std::error_code error;
            std::vector<std::filesystem::directory_entry> entries;
            for (
                std::filesystem::directory_iterator iterator(path, std::filesystem::directory_options::skip_permission_denied, error),
                end;
                !error && iterator != end;
                iterator.increment(error))
            {
                const std::filesystem::directory_entry &entry = *iterator;
                if (entry.is_symlink(error))
                {
                    error.clear();
                    continue;
                }
                error.clear();
                if (entry.is_directory(error) || entry.is_regular_file(error))
                    entries.push_back(entry);
                error.clear();
            }

            std::sort(entries.begin(), entries.end(),
                      [](const auto &lhs, const auto &rhs)
                      {
                          return isoName(lhs.path(), lhs.is_directory()) < isoName(rhs.path(), rhs.is_directory());
                      });

            for (const auto &entry : entries)
            {
                error.clear();
                const bool directory = entry.is_directory(error);
                if (error)
                    continue;
                IsoNode node;
                node.hostPath = entry.path();
                node.identifier = isoName(entry.path(), directory);
                node.parent = parent;
                node.directory = directory;
                if (!directory)
                {
                    const uint64_t fileSize = entry.file_size(error);
                    if (error)
                        continue;
                    node.size = static_cast<uint32_t>(std::min<uint64_t>(fileSize, std::numeric_limits<uint32_t>::max()));
                }
                const size_t index = nodes.size();
                nodes.push_back(std::move(node));
                nodes[parent].children.push_back(index);
                if (directory && !addDirectory(index, entry.path()))
                    return false;
            }
            return true;
        }

        std::string nodePathKey(size_t index) const
        {
            std::string path;
            size_t guard = 0u;
            while (index != 0u && index < nodes.size() && guard++ < 64u)
            {
                const IsoNode &node = nodes[index];
                path.insert(0u, "\\" + node.identifier);
                index = node.parent;
            }
            return normalizeIsoPathKey(path);
        }

        bool buildRealIsoIndex()
        {
            if (realIsoIndexBuilt)
                return realIsoIndexValid;
            realIsoIndexBuilt = true;

            const std::string imagePath = host.hostPath(HostPathKind::CdImage);
            if (imagePath.empty())
                return false;
            if (imageHandle == 0u)
                imageHandle = host.openHostFile(imagePath);
            if (imageHandle == 0u)
                return false;

            const auto readImageSector = [&](uint32_t lsn, std::array<uint8_t, kSectorSize> &out) -> bool
            {
                size_t bytesRead = 0u;
                return host.readHostFile(imageHandle,
                                         static_cast<uint64_t>(lsn) * kSectorSize,
                                         out.data(),
                                         out.size(),
                                         bytesRead) &&
                       bytesRead == out.size();
            };

            std::array<uint8_t, kSectorSize> primary{};
            if (!readImageSector(kPrimaryVolumeDescriptorLsn, primary))
                return false;
            if (std::memcmp(primary.data() + 1u, "CD001", 5u) != 0)
                return false;

            const uint8_t *rootRecord = primary.data() + 156u;
            const uint32_t rootLsn = readLe32(rootRecord + 2u);
            const uint32_t rootSize = readLe32(rootRecord + 10u);
            if (rootLsn == 0u || rootSize == 0u)
                return false;

            std::function<void(uint32_t, uint32_t, const std::string &, int)> parseDirectory;
            parseDirectory = [&](uint32_t lsn, uint32_t size, const std::string &parent, int depth)
            {
                if (depth > 12 || size == 0u || realIsoEntries.size() > 10000u)
                    return;

                size = std::min<uint32_t>(size, 4u * 1024u * 1024u);
                std::vector<uint8_t> data(size, 0u);
                for (uint32_t offset = 0u; offset < size; offset += kSectorSize)
                {
                    std::array<uint8_t, kSectorSize> sector{};
                    if (!readImageSector(lsn + offset / kSectorSize, sector))
                        return;
                    std::memcpy(data.data() + offset, sector.data(),
                                std::min<uint32_t>(kSectorSize, size - offset));
                }

                for (uint32_t offset = 0u; offset + 34u <= size;)
                {
                    const uint8_t recordLength = data[offset];
                    if (recordLength == 0u)
                    {
                        offset = ((offset / kSectorSize) + 1u) * kSectorSize;
                        continue;
                    }
                    if (recordLength < 34u || offset + recordLength > size)
                        break;

                    const uint8_t *record = data.data() + offset;
                    const uint32_t extent = readLe32(record + 2u);
                    const uint32_t fileSize = readLe32(record + 10u);
                    const bool directory = (record[25u] & 2u) != 0u;
                    const uint8_t nameLength = record[32u];
                    const bool dotEntry =
                        nameLength == 1u && (record[33u] == 0u || record[33u] == 1u);
                    if (!dotEntry && nameLength != 0u && 33u + nameLength <= recordLength)
                    {
                        std::string name(reinterpret_cast<const char *>(record + 33u), nameLength);
                        if (!directory)
                        {
                            const size_t semicolon = name.find(';');
                            if (semicolon != std::string::npos)
                                name.resize(semicolon);
                        }
                        const std::string key = normalizeIsoPathKey(parent + "\\" + name);
                        realIsoEntries[key] = RealIsoEntry{extent, fileSize, directory};
                        if (directory)
                            parseDirectory(extent, fileSize, key, depth + 1);
                    }
                    offset += recordLength;
                }
            };

            parseDirectory(rootLsn, rootSize, std::string(), 0);
            realIsoIndexValid = !realIsoEntries.empty();
            realIsoEndSector = std::max<uint32_t>(32u, readLe32(primary.data() + 80u));
            for (const auto &[key, entry] : realIsoEntries)
            {
                (void)key;
                realIsoEndSector = std::max(realIsoEndSector, entry.lsn + alignSectors(entry.size));
            }
            return realIsoIndexValid;
        }

        // [kimikiss-recomp] Scan optional HostPathKind::ModRoot for loose-file
        // overrides (e.g. mods/SCRIPT.IMG, mods/GRAPH/GRAPH0.ARC) and assign
        // disjoint virtual LSNs past the end of the real ISO.
        void buildModOverlay()
        {
            if (modOverlayBuilt)
                return;
            modOverlayBuilt = true;

            const std::string modRootStr = host.hostPath(HostPathKind::ModRoot);
            if (modRootStr.empty())
                return;
            const std::filesystem::path modRoot(modRootStr);
            std::error_code ec;
            if (!std::filesystem::is_directory(modRoot, ec) || ec)
                return;

            (void)buildRealIsoIndex();
            uint32_t cursor = std::max<uint32_t>(std::max<uint32_t>(realIsoEndSector, volumeSectors), 64u) + 64u;

            std::vector<std::pair<std::string, std::filesystem::path>> found;
            for (std::filesystem::recursive_directory_iterator it(
                     modRoot, std::filesystem::directory_options::skip_permission_denied, ec),
                 end;
                 !ec && it != end;
                 it.increment(ec))
            {
                std::error_code itemEc;
                if (!it->is_regular_file(itemEc) || itemEc)
                    continue;
                const std::filesystem::path rel = std::filesystem::relative(it->path(), modRoot, itemEc);
                if (itemEc || rel.empty())
                    continue;
                const std::string key = normalizeIsoPathKey(rel.generic_string());
                if (key.size() <= 1u)
                    continue;
                found.emplace_back(key, it->path());
            }

            std::sort(found.begin(), found.end(),
                      [](const auto &a, const auto &b) { return a.first < b.first; });

            for (const auto &[key, hostPath] : found)
            {
                std::error_code sizeEc;
                const uint64_t fileSize64 = std::filesystem::file_size(hostPath, sizeEc);
                if (sizeEc)
                    continue;
                const uint32_t fileSize = static_cast<uint32_t>(
                    std::min<uint64_t>(fileSize64, std::numeric_limits<uint32_t>::max()));
                const uint32_t sectors = std::max<uint32_t>(1u, alignSectors(fileSize));

                ModOverlayEntry entry{};
                entry.hostPath = hostPath;
                entry.leafName = normalizedIsoComponent(hostPath.filename().string());
                entry.lsn = cursor;
                entry.size = fileSize;
                entry.sectors = sectors;
                cursor += sectors;

                std::fprintf(stderr,
                             "[cdvd-mod] override %s -> %s (%u bytes, vlsn=%u..%u)\n",
                             key.c_str(),
                             hostPath.string().c_str(),
                             fileSize,
                             entry.lsn,
                             entry.lsn + entry.sectors - 1u);
                modEntries.emplace(key, std::move(entry));
            }

            {
                std::lock_guard<std::mutex> lock(ps2x::iop::g_sharedModMutex);
                ps2x::iop::g_sharedModExtents.clear();
                ps2x::iop::g_sharedModExtents.reserve(modEntries.size());
                for (const auto &[k, e] : modEntries)
                {
                    (void)k;
                    ps2x::iop::g_sharedModExtents.push_back(
                        ps2x::iop::SharedModExtent{e.hostPath, e.lsn, e.size, e.sectors});
                }
            }
        }

        ModOverlayEntry *modEntryForSector(uint32_t lsn)
        {
            for (auto &[key, entry] : modEntries)
            {
                (void)key;
                if (lsn >= entry.lsn && lsn < entry.lsn + entry.sectors)
                    return &entry;
            }
            return nullptr;
        }

        bool buildVirtualIso()
        {
            if (virtualIsoBuilt)
                return virtualIsoValid;
            virtualIsoBuilt = true;

            const std::string rootValue = host.hostPath(HostPathKind::CdRoot);
            if (rootValue.empty())
                return false;
            const std::filesystem::path rootPath(rootValue);
            std::error_code error;
            if (!std::filesystem::is_directory(rootPath, error) || error)
                return false;

            nodes.clear();
            IsoNode root;
            root.hostPath = rootPath;
            root.identifier.clear();
            root.parent = 0u;
            root.directory = true;
            nodes.push_back(std::move(root));
            if (!addDirectory(0u, rootPath))
                return false;

            for (IsoNode &node : nodes)
            {
                if (!node.directory)
                    continue;
                std::vector<size_t> identifierSizes = {1u, 1u};
                identifierSizes.reserve(node.children.size() + 2u);
                for (const size_t child : node.children)
                    identifierSizes.push_back(nodes[child].identifier.size());
                node.size = directoryBytesFor(identifierSizes);
                node.sectors = node.size / kSectorSize;
            }

            const bool haveRealIso = buildRealIsoIndex();
            if (haveRealIso)
            {
                for (size_t index = 0u; index < nodes.size(); ++index)
                {
                    IsoNode &node = nodes[index];
                    const auto entry = realIsoEntries.find(nodePathKey(index));
                    if (entry == realIsoEntries.end())
                        continue;
                    node.lsn = entry->second.lsn;
                    node.size = entry->second.size;
                    node.sectors = alignSectors(entry->second.size);
                }
                uint32_t volumeEnd = 32u;
                for (const IsoNode &node : nodes)
                    volumeEnd = std::max(volumeEnd, node.lsn + node.sectors);
                volumeSectors = volumeEnd;
            }
            else
            {
                uint32_t cursor = kFirstDirectoryLsn;
                for (IsoNode &node : nodes)
                {
                    if (!node.directory)
                        continue;
                    node.lsn = cursor;
                    cursor += node.sectors;
                }
                for (IsoNode &node : nodes)
                {
                    if (node.directory)
                        continue;
                    node.lsn = cursor;
                    node.sectors = alignSectors(node.size);
                    cursor += node.sectors;
                }
                volumeSectors = std::max<uint32_t>(cursor, 32u);

                std::array<uint8_t, kSectorSize> primary{};
                primary[0] = 1u;
                std::memcpy(primary.data() + 1u, "CD001", 5u);
                primary[6] = 1u;
                std::memset(primary.data() + 8u, ' ', 32u);
                std::memcpy(primary.data() + 8u, "PS2XRECOMP", 10u);
                std::memset(primary.data() + 40u, ' ', 32u);
                std::memcpy(primary.data() + 40u, "PS2X VIRTUAL DISC", 17u);
                writeBoth32(primary.data() + 80u, volumeSectors);
                writeBoth16(primary.data() + 120u, 1u);
                writeBoth16(primary.data() + 124u, 1u);
                writeBoth16(primary.data() + 128u, static_cast<uint16_t>(kSectorSize));
                const uint8_t rootIdentifier = 0u;
                (void)writeDirectoryRecord(primary.data() + 156u, nodes[0].lsn, nodes[0].size, true, &rootIdentifier, 1u);
                primary[881] = 1u;
                metadataSectors[kPrimaryVolumeDescriptorLsn] = primary;

                std::array<uint8_t, kSectorSize> terminator{};
                terminator[0] = 255u;
                std::memcpy(terminator.data() + 1u, "CD001", 5u);
                terminator[6] = 1u;
                metadataSectors[kVolumeDescriptorTerminatorLsn] = terminator;

                for (size_t nodeIndex = 0u; nodeIndex < nodes.size(); ++nodeIndex)
                {
                    const IsoNode &node = nodes[nodeIndex];
                    if (!node.directory)
                        continue;
                    std::vector<uint8_t> bytes(node.size, 0u);
                    size_t offset = 0u;
                    const auto appendRecord = [&](const IsoNode &entry, const uint8_t *identifier, size_t identifierSize)
                    {
                        const size_t recordSize = directoryRecordSize(identifierSize);
                        const size_t sectorOffset = offset % kSectorSize;
                        if (sectorOffset + recordSize > kSectorSize)
                            offset += kSectorSize - sectorOffset;
                        offset += writeDirectoryRecord(bytes.data() + offset,
                                                       entry.lsn,
                                                       entry.size,
                                                       entry.directory,
                                                       identifier,
                                                       identifierSize);
                    };
                    const uint8_t selfIdentifier = 0u;
                    const uint8_t parentIdentifier = 1u;
                    appendRecord(node, &selfIdentifier, 1u);
                    appendRecord(nodes[node.parent], &parentIdentifier, 1u);
                    for (const size_t childIndex : node.children)
                    {
                        const IsoNode &child = nodes[childIndex];
                        appendRecord(child, reinterpret_cast<const uint8_t *>(child.identifier.data()), child.identifier.size());
                    }
                    for (uint32_t sector = 0u; sector < node.sectors; ++sector)
                    {
                        std::array<uint8_t, kSectorSize> contents{};
                        std::memcpy(contents.data(), bytes.data() + sector * kSectorSize, kSectorSize);
                        metadataSectors[node.lsn + sector] = contents;
                    }
                }
            }

            virtualIsoValid = true;
            return true;
        }

        IsoNode *findVirtualIsoNode(std::string_view guestPath)
        {
            if (!buildVirtualIso())
                return nullptr;

            const ParsedPs2Path parsed = parsePs2Path(guestPath);
            if (!parsed || parsed.device != Ps2PathDevice::Cdrom)
                return nullptr;

            size_t current = 0u;
            size_t begin = 0u;
            while (begin <= parsed.path.size())
            {
                const size_t end = parsed.path.find('/', begin);
                const size_t length = (end == std::string::npos) ? parsed.path.size() - begin : end - begin;
                const std::string_view component(parsed.path.data() + begin, length);
                begin = (end == std::string::npos) ? parsed.path.size() + 1u : end + 1u;

                if (component.empty() || component == ".")
                    continue;
                if (component == "..")
                    return nullptr;

                const std::string wanted = normalizedIsoComponent(component);
                const auto child = std::find_if(nodes[current].children.begin(), nodes[current].children.end(),
                                                [&](size_t childIndex)
                                                {
                                                    return normalizedIsoComponent(nodes[childIndex].identifier) == wanted;
                                                });
                if (child == nodes[current].children.end())
                    return nullptr;
                current = *child;
            }
            return &nodes[current];
        }

        bool searchFile(uint32_t resultAddress, uint32_t nameAddress)
        {
            if (resultAddress == 0u || nameAddress == 0u)
                return false;

            const std::string guestPath = memory.readString(nameAddress, 1024u);
            const ParsedPs2Path parsed = parsePs2Path(guestPath);
            if (parsed && parsed.device == Ps2PathDevice::Cdrom)
            {
                const std::string key = normalizeIsoPathKey(parsed.path);

                // [kimikiss-recomp] Check loose-file mod overlay first.
                buildModOverlay();
                if (const auto modIt = modEntries.find(key); modIt != modEntries.end())
                {
                    const ModOverlayEntry &mod = modIt->second;
                    std::array<uint8_t, 32u> result{};
                    writeLe32(result.data(), mod.lsn);
                    writeLe32(result.data() + 4u, mod.size);
                    std::memcpy(result.data() + 8u, mod.leafName.data(), std::min<size_t>(16u, mod.leafName.size()));
                    result[24u] = 0u;
                    return memory.writeRam(resultAddress, result.data(), result.size());
                }

                // Prefer real ISO index directly when available so patched/relocated ISOs
                // work even if CdRoot is missing or differs from the ISO.
                if (buildRealIsoIndex())
                {
                    if (const auto isoIt = realIsoEntries.find(key); isoIt != realIsoEntries.end())
                    {
                        const RealIsoEntry &isoEntry = isoIt->second;
                        std::array<uint8_t, 32u> result{};
                        writeLe32(result.data(), isoEntry.lsn);
                        writeLe32(result.data() + 4u, isoEntry.size);
                        const size_t slash = key.rfind('\\');
                        const std::string leaf = (slash != std::string::npos) ? key.substr(slash + 1u) : key;
                        std::memcpy(result.data() + 8u, leaf.data(), std::min<size_t>(16u, leaf.size()));
                        result[24u] = isoEntry.directory ? 2u : 0u;
                        return memory.writeRam(resultAddress, result.data(), result.size());
                    }
                }
            }

            IsoNode *node = findVirtualIsoNode(guestPath);
            if (!node)
                return false;

            // sceCdlFILE: lsn, size, name[16], date/flags[8].
            std::array<uint8_t, 32u> result{};
            writeLe32(result.data(), node->lsn);
            writeLe32(result.data() + 4u, node->size);
            const std::string leaf = normalizedIsoComponent(node->identifier);
            std::memcpy(result.data() + 8u, leaf.data(), std::min<size_t>(16u, leaf.size()));
            result[24u] = node->directory ? 2u : 0u;
            return memory.writeRam(resultAddress, result.data(), result.size());
        }

        IsoNode *fileForSector(uint32_t lsn)
        {
            for (IsoNode &node : nodes)
            {
                if (!node.directory && lsn >= node.lsn && lsn < node.lsn + node.sectors)
                    return &node;
            }
            return nullptr;
        }

        bool readVirtualSector(uint32_t lsn, uint8_t *destination)
        {
            const auto metadata = metadataSectors.find(lsn);
            if (metadata != metadataSectors.end())
            {
                std::memcpy(destination, metadata->second.data(), kSectorSize);
                return true;
            }

            IsoNode *node = fileForSector(lsn);
            if (!node)
            {
                std::memset(destination, 0, kSectorSize);
                return lsn < volumeSectors;
            }
            if (node->handle == 0u)
                node->handle = host.openHostFile(node->hostPath.string());
            if (node->handle == 0u)
                return false;

            std::memset(destination, 0, kSectorSize);
            const uint64_t offset = static_cast<uint64_t>(lsn - node->lsn) * kSectorSize;
            const size_t wanted = static_cast<size_t>(std::min<uint64_t>(kSectorSize, static_cast<uint64_t>(node->size) - offset));
            size_t bytesRead = 0u;
            return host.readHostFile(node->handle, offset, destination, wanted, bytesRead) && bytesRead == wanted;
        }

        bool readSectors(uint32_t lsn, uint32_t sectors, uint32_t destination)
        {
            if (sectors == 0u)
            {
                lastError = kCdvdErrorNone;
                return true;
            }
            const uint64_t byteCount64 = static_cast<uint64_t>(sectors) * kSectorSize;
            if (byteCount64 > IopMemory::RamSize || !memory.ownsRamRange(destination, static_cast<size_t>(byteCount64)))
            {
                lastError = kCdvdErrorRead;
                return false;
            }
            const size_t byteCount = static_cast<size_t>(byteCount64);
            std::vector<uint8_t> bytes(byteCount, 0u);

            bool read = false;

            // [kimikiss-recomp] Serve virtual LSNs belonging to loose-file mod overrides.
            if (!modEntries.empty())
            {
                if (ModOverlayEntry *mod = modEntryForSector(lsn))
                {
                    if (mod->handle == 0u)
                        mod->handle = host.openHostFile(mod->hostPath.string());
                    if (mod->handle != 0u)
                    {
                        const uint64_t offset = static_cast<uint64_t>(lsn - mod->lsn) * kSectorSize;
                        if (offset < mod->size)
                        {
                            const size_t wanted = static_cast<size_t>(
                                std::min<uint64_t>(byteCount, static_cast<uint64_t>(mod->size) - offset));
                            size_t bytesRead = 0u;
                            read = host.readHostFile(mod->handle, offset, bytes.data(), wanted, bytesRead) &&
                                   bytesRead == wanted;
                        }
                        else
                        {
                            read = true; // Tail zero-padded sector
                        }
                    }
                }
            }

            if (!read)
            {
                const std::string imagePath = host.hostPath(HostPathKind::CdImage);
                if (!imagePath.empty())
                {
                    if (imageHandle == 0u)
                        imageHandle = host.openHostFile(imagePath);
                    if (imageHandle != 0u)
                    {
                        size_t bytesRead = 0u;
                        read = host.readHostFile(imageHandle,
                                                 static_cast<uint64_t>(lsn) * kSectorSize,
                                                 bytes.data(),
                                                 byteCount,
                                                 bytesRead) &&
                               bytesRead == byteCount;
                    }
                }
            }

            if (!read && buildVirtualIso())
            {
                read = true;
                for (uint32_t sector = 0u; sector < sectors; ++sector)
                {
                    if (!readVirtualSector(lsn + sector, bytes.data() + static_cast<size_t>(sector) * kSectorSize))
                    {
                        read = false;
                        break;
                    }
                }
            }

            if (!read || !memory.writeRam(destination, bytes.data(), bytes.size()))
            {
                lastError = kCdvdErrorRead;
                return false;
            }
            lastError = kCdvdErrorNone;
            return true;
        }

        IopHost &host;
        IopMemory &memory;
        IopKernel &kernel;
        Callback callback;
        std::optional<CompletionCallback> completionCallback;
        bool initialized = false;
        uint32_t mediaMode = 0u;
        uint32_t currentLsn = 0u;
        uint32_t lastError = kCdvdErrorNone;
        uint32_t streamFlag = 0u;
        uint32_t lastReadTimeout = 0u;
        int interruptEventFlagId = 0;
        int fsvEventFlagId = 0;
        uint64_t imageHandle = 0u;
        uint32_t fsvBuffer = 0u; // sceGetFsvRbuf backing buffer
        bool virtualIsoBuilt = false;
        bool virtualIsoValid = false;
        bool realIsoIndexBuilt = false;
        bool realIsoIndexValid = false;
        uint32_t realIsoEndSector = 32u;
        bool modOverlayBuilt = false;
        uint32_t volumeSectors = 0u;
        std::vector<IsoNode> nodes;
        std::unordered_map<std::string, RealIsoEntry> realIsoEntries;
        std::unordered_map<std::string, ModOverlayEntry> modEntries;
        std::unordered_map<uint32_t, std::array<uint8_t, kSectorSize>> metadataSectors;
    };

    IopCdvd::IopCdvd(IopHost &host, IopMemory &memory, IopKernel &kernel)
        : m_impl(std::make_unique<Impl>(host, memory, kernel))
    {
    }

    IopCdvd::~IopCdvd() = default;

    void IopCdvd::reset() noexcept
    {
        m_impl->reset();
    }

    bool IopCdvd::dispatchImport(uint16_t ordinal, IopCpuState &cpu)
    {
        return m_impl->dispatchImport(ordinal, cpu);
    }

    std::optional<IopCdvd::CompletionCallback> IopCdvd::takeCompletionCallback() noexcept
    {
        return m_impl->takeCompletionCallback();
    }
}
