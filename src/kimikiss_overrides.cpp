#include "game_overrides.h"
#include "ps2_runtime.h"
#include "ps2_stubs.h"
#include "runtime/ee_scheduler.h"
#include "Stubs/MemoryCard.h"
#include "Stubs/Pad.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

void ps2xSetActiveModStatus(const char *status);

namespace
{
    // KimiKiss stores libsif's software-register shadow at this EE address.
    // sceSifMInitRpc sends SIF_CMD_SET_SREG for index 1 and then polls here.
    constexpr uint32_t kKimiKissSifSregBase = 0x003E6FC0u;

    PS2Runtime::RecompiledFunction g_originalMcGetInfo = nullptr;
    PS2Runtime::RecompiledFunction g_originalPadHeld = nullptr;
    PS2Runtime::RecompiledFunction g_originalPadTrig = nullptr;
    PS2Runtime::RecompiledFunction g_originalPadTrig2 = nullptr;
    PS2Runtime::RecompiledFunction g_originalAbort = nullptr;
    PS2Runtime::RecompiledFunction g_originalTerminate = nullptr;
    PS2Runtime::RecompiledFunction g_originalImplTerminate = nullptr;
    PS2Runtime::RecompiledFunction g_originalUnexpected = nullptr;
    PS2Runtime::RecompiledFunction g_originalPureVirtual = nullptr;
    PS2Runtime::RecompiledFunction g_originalThrow = nullptr;
    PS2Runtime::RecompiledFunction g_originalStringFromCStr = nullptr;
    PS2Runtime::RecompiledFunction g_originalPoolAlloc = nullptr;
    PS2Runtime::RecompiledFunction g_originalVmSend = nullptr;

    uint32_t readGuestU32(uint8_t *rdram, uint32_t address)
    {
        const uint8_t *ptr = getConstMemPtr(rdram, address);
        if (!ptr)
        {
            return 0u;
        }

        uint32_t value = 0u;
        std::memcpy(&value, ptr, sizeof(value));
        return value;
    }

    uint8_t readGuestU8(uint8_t *rdram, uint32_t address)
    {
        const uint8_t *ptr = getConstMemPtr(rdram, address);
        return ptr ? *ptr : 0u;
    }

    void writeGuestU16(uint8_t *rdram, uint32_t address, uint16_t value)
    {
        uint8_t *ptr = getMemPtr(rdram, address);
        if (ptr)
        {
            std::memcpy(ptr, &value, sizeof(value));
        }
    }

    void writeGuestU32(uint8_t *rdram, uint32_t address, uint32_t value)
    {
        uint8_t *ptr = getMemPtr(rdram, address);
        if (ptr)
        {
            std::memcpy(ptr, &value, sizeof(value));
        }
    }

    void writeGuestU64(uint8_t *rdram, uint32_t address, uint64_t value)
    {
        uint8_t *ptr = getMemPtr(rdram, address);
        if (ptr)
        {
            std::memcpy(ptr, &value, sizeof(value));
        }
    }

    // [kimikiss-recomp] Native implementation of BrokenMesh/KimiKiss_AI_Translation
    // ELF patch D-027 (`string_from_cstr`, 0x00116030):
    // Counts logical characters (1 byte if <0x80, 2 bytes if >=0x80) instead of
    // strlen() bytes so double-byte English strings fit comfortably inside KimiKiss's
    // fixed 0x940000-byte SCF VM object heap without hanging at boot.
    // Runs the 0x116030..0x116048 prologue once on fresh entry and forwards to
    // g_originalStringFromCStr at 0x116054 so all inner calls and cooperative EE
    // checkpoints resume cleanly through the generated switch table.
    void kimiKissStringFromCStr(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx->pc == 0x00116030u)
        {
            const uint32_t srcAddr = getRegU32(ctx, 4);
            uint32_t charCount = 0u;
            if (srcAddr != 0u)
            {
                uint32_t cursor = srcAddr;
                while (const uint8_t lead = readGuestU8(rdram, cursor))
                {
                    if ((lead & 0x80u) != 0u && readGuestU8(rdram, cursor + 1u) != 0u)
                        cursor += 2u;
                    else
                        cursor += 1u;
                    ++charCount;
                }
            }

            const uint32_t newSp = getRegU32(ctx, 29) - 0x30u;
            ctx->r[29] = _mm_set_epi64x(0, static_cast<int64_t>(static_cast<int32_t>(newSp)));
            writeGuestU64(rdram, newSp + 0x00u, static_cast<uint64_t>(_mm_cvtsi128_si64(ctx->r[16])));
            writeGuestU64(rdram, newSp + 0x08u, static_cast<uint64_t>(_mm_cvtsi128_si64(ctx->r[17])));
            writeGuestU64(rdram, newSp + 0x10u, static_cast<uint64_t>(_mm_cvtsi128_si64(ctx->r[18])));
            writeGuestU64(rdram, newSp + 0x18u, static_cast<uint64_t>(_mm_cvtsi128_si64(ctx->r[19])));
            writeGuestU64(rdram, newSp + 0x20u, static_cast<uint64_t>(_mm_cvtsi128_si64(ctx->r[20])));
            writeGuestU64(rdram, newSp + 0x28u, static_cast<uint64_t>(_mm_cvtsi128_si64(ctx->r[31])));
            ctx->r[17] = _mm_set_epi64x(0, _mm_cvtsi128_si64(ctx->r[4])); // $s1 = $a0
            setReturnU32(ctx, charCount);
            ctx->pc = 0x00116054u;
        }

        if (g_originalStringFromCStr)
        {
            g_originalStringFromCStr(rdram, ctx, runtime);
        }
    }

    // [kimikiss-recomp] Native implementation of BrokenMesh/KimiKiss_AI_Translation
    // ELF patch D-041 (draw packet pool overflow sink guard on 0x17E468..0x17EA08):
    // Wraps the pool allocator 0x001003C0. On the fast path (v0 != 0) or mid-call
    // EE checkpoints, behaves identically to the original guest function. When the
    // 512 KB draw packet pool fills up (v0 == 0) from any of the five draw-manager
    // allocators, recycles the unused node back to its free list, returns an unlinked
    // 0x1000-byte scratch sink (for <=0x1000 B requests on size-checked paths), and
    // transfers directly to that allocator's register-restore epilogue.
    uint32_t g_drawPoolOverflowSink = 0u;
    uint32_t g_drawPoolOverflowCount = 0u;

    void kimiKissDrawPoolAllocGuard(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!g_originalPoolAlloc)
        {
            return;
        }
        g_originalPoolAlloc(rdram, ctx, runtime);

        // Only act when 0x001003C0 actually returned 0 to one of the five draw-pool
        // allocator call sites (preemption mid-call leaves ctx->pc inside 0x1003C0..0x100650).
        if (getRegU32(ctx, 2) != 0u)
        {
            return;
        }

        uint32_t epiloguePc = 0u;
        uint32_t freeListAddr = 0u;
        uint32_t nodeReg = 0u;
        bool checkSinkLimit = false;
        switch (ctx->pc)
        {
        case 0x0017E500u: // sub_0017E468 (vtable +0x08)
            epiloguePc = 0x0017E570u;
            freeListAddr = 0x003EE080u;
            nodeReg = 18u; // $s2
            checkSinkLimit = true;
            break;
        case 0x0017E630u: // sub_0017E5A0 (vtable +0x0C)
            epiloguePc = 0x0017E69Cu;
            freeListAddr = 0x003EE080u;
            nodeReg = 18u; // $s2
            checkSinkLimit = false;
            break;
        case 0x0017E758u: // sub_0017E6C8 (vtable +0x10)
            epiloguePc = 0x0017E840u;
            freeListAddr = 0x003EE0A8u;
            nodeReg = 17u; // $s1
            checkSinkLimit = false;
            break;
        case 0x0017E8F8u: // sub_0017E868 (vtable +0x14)
            epiloguePc = 0x0017E9E0u;
            freeListAddr = 0x003EE0A8u;
            nodeReg = 17u; // $s1
            checkSinkLimit = false;
            break;
        case 0x0017EA98u: // sub_0017EA08 (vtable +0x18)
            epiloguePc = 0x0017EB04u;
            freeListAddr = 0x003EE080u;
            nodeReg = 18u; // $s2
            checkSinkLimit = true;
            break;
        default:
            return;
        }

        // Recycle the pre-popped tracking node before skipping registration/OT-linking.
        const uint32_t node = getRegU32(ctx, nodeReg);
        if (node != 0u)
        {
            writeGuestU32(rdram, node, readGuestU32(rdram, freeListAddr));
            writeGuestU32(rdram, freeListAddr, node);
        }

        const uint32_t bytes = getRegU32(ctx, 16); // $s0 holds (qwords << 4) in all 5 allocators
        uint32_t result = 0u;
        if (!checkSinkLimit || bytes <= 0x1000u)
        {
            if (g_drawPoolOverflowSink == 0u && runtime)
            {
                g_drawPoolOverflowSink = runtime->guestMalloc(0x1000u, 16u);
            }
            result = g_drawPoolOverflowSink;
            ++g_drawPoolOverflowCount;
            if (g_drawPoolOverflowCount == 1u)
            {
                std::fprintf(stderr,
                             "[kimikiss-en] draw packet pool full (req=%u B, site=0x%08X); using overflow sink 0x%08X\n",
                             bytes, ctx->pc, result);
            }
        }

        setReturnU32(ctx, result);
        ctx->pc = epiloguePc;
    }

    // [kimikiss-recomp] Minimal ISO9660 root-file extractor used at boot to inspect
    // SLPS_258.50 inside a patched ISO (e.g. KimiKiss_EN.iso) for D-027/D-041/D-035.
    bool readRootFileFromIso(const std::filesystem::path &isoPath,
                             const char *targetUpper,
                             std::vector<uint8_t> &outBytes)
    {
        outBytes.clear();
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

        const uint32_t rootLsn = rd32(pvd + 156 + 2);
        const uint32_t rootSize = std::min<uint32_t>(rd32(pvd + 156 + 10), 256u * 1024u);
        if (rootLsn == 0u || rootSize == 0u)
            return false;

        std::vector<uint8_t> rootDir(rootSize, 0u);
        f.seekg(static_cast<std::streamoff>(static_cast<uint64_t>(rootLsn) * kSector), std::ios::beg);
        if (!f.read(reinterpret_cast<char *>(rootDir.data()), rootSize))
            return false;

        for (uint32_t off = 0u; off + 34u <= rootSize;)
        {
            const uint8_t recLen = rootDir[off];
            if (recLen == 0u)
            {
                off = ((off / static_cast<uint32_t>(kSector)) + 1u) * static_cast<uint32_t>(kSector);
                continue;
            }
            if (recLen < 34u || off + recLen > rootSize)
                break;

            const uint8_t *rec = rootDir.data() + off;
            const uint8_t nameLen = rec[32];
            if (nameLen > 0u && 33u + nameLen <= recLen)
            {
                std::string name(reinterpret_cast<const char *>(rec + 33), nameLen);
                if (const size_t semi = name.find(';'); semi != std::string::npos)
                    name.resize(semi);
                for (char &c : name)
                    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                if (name == targetUpper)
                {
                    const uint32_t fileLsn = rd32(rec + 2);
                    const uint32_t fileSize = rd32(rec + 10);
                    if (fileSize == 0u || fileSize > 8u * 1024u * 1024u)
                        return false;
                    outBytes.resize(fileSize);
                    f.seekg(static_cast<std::streamoff>(static_cast<uint64_t>(fileLsn) * kSector), std::ios::beg);
                    return static_cast<bool>(f.read(reinterpret_cast<char *>(outBytes.data()), fileSize));
                }
            }
            off += recLen;
        }
        return false;
    }

    // [kimikiss-recomp] Resolve a '/'-separated path inside an ISO9660 image (e.g. "GRAPH/GRAPH0.ARC").
    bool findIsoFileEntry(std::ifstream &f, const char *pathUpper, uint32_t &outLsn, uint32_t &outSize)
    {
        outLsn = 0u;
        outSize = 0u;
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

        uint32_t curLsn = rd32(pvd + 156 + 2);
        uint32_t curSize = std::min<uint32_t>(rd32(pvd + 156 + 10), 256u * 1024u);

        std::string fullPath = pathUpper ? pathUpper : "";
        size_t pos = 0u;
        while (pos < fullPath.size())
        {
            const size_t slash = fullPath.find('/', pos);
            const std::string part = (slash == std::string::npos)
                                         ? fullPath.substr(pos)
                                         : fullPath.substr(pos, slash - pos);
            const bool isLast = (slash == std::string::npos);
            pos = isLast ? fullPath.size() : (slash + 1u);
            if (part.empty())
                continue;

            if (curLsn == 0u || curSize == 0u)
                return false;
            std::vector<uint8_t> dirBuf(curSize, 0u);
            f.seekg(static_cast<std::streamoff>(static_cast<uint64_t>(curLsn) * kSector), std::ios::beg);
            if (!f.read(reinterpret_cast<char *>(dirBuf.data()), curSize))
                return false;

            bool found = false;
            for (uint32_t off = 0u; off + 34u <= curSize;)
            {
                const uint8_t recLen = dirBuf[off];
                if (recLen == 0u)
                {
                    off = ((off / static_cast<uint32_t>(kSector)) + 1u) * static_cast<uint32_t>(kSector);
                    continue;
                }
                if (recLen < 34u || off + recLen > curSize)
                    break;
                const uint8_t *rec = dirBuf.data() + off;
                const uint8_t nameLen = rec[32];
                if (nameLen > 0u && 33u + nameLen <= recLen)
                {
                    std::string name(reinterpret_cast<const char *>(rec + 33), nameLen);
                    if (const size_t semi = name.find(';'); semi != std::string::npos)
                        name.resize(semi);
                    for (char &c : name)
                        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                    if (name == part)
                    {
                        const uint32_t nextLsn = rd32(rec + 2);
                        const uint32_t nextSize = rd32(rec + 10);
                        if (isLast)
                        {
                            outLsn = nextLsn;
                            outSize = nextSize;
                            return nextSize > 0u;
                        }
                        curLsn = nextLsn;
                        curSize = std::min<uint32_t>(nextSize, 256u * 1024u);
                        found = true;
                        break;
                    }
                }
                off += recLen;
            }
            if (!found)
                return false;
        }
        return false;
    }

    // [kimikiss-recomp] Decode KimiKiss's embedded PS2 Memory Card save icon
    // (mc_icon/kimikiss.ico inside GRAPH/GRAPH0.ARC) into a 128x128 RGBA8 image
    // with top/left/right-edge white background flood-filled to transparent.
    bool decodePs2SaveIconFromArc(const std::vector<uint8_t> &arc, std::vector<uint8_t> &outRgba128)
    {
        auto rd16 = [&](size_t o) -> uint16_t
        {
            return static_cast<uint16_t>(arc[o]) | (static_cast<uint16_t>(arc[o + 1]) << 8u);
        };
        auto rd32 = [&](size_t o) -> uint32_t
        {
            return static_cast<uint32_t>(arc[o]) | (static_cast<uint32_t>(arc[o + 1]) << 8u) |
                   (static_cast<uint32_t>(arc[o + 2]) << 16u) | (static_cast<uint32_t>(arc[o + 3]) << 24u);
        };

        for (size_t off = 0u; off + 20u <= arc.size(); off += 4u)
        {
            if (rd32(off) != 0x00010000u)
                continue;
            const uint32_t anim = rd32(off + 4u);
            const uint32_t ttype = rd32(off + 8u);
            const uint32_t res = rd32(off + 12u);
            const uint32_t nverts = rd32(off + 16u);
            if (anim < 1u || anim > 32u || ttype > 15u || (ttype & 4u) == 0u ||
                res != 0x3F800000u || nverts < 3u || nverts > 10000u)
                continue;

            size_t p = off + 20u + static_cast<size_t>(nverts) * (static_cast<size_t>(anim) * 8u + 16u);
            if (p + 20u > arc.size())
                continue;
            const uint32_t nframes = rd32(p + 16u);
            if (nframes > 256u)
                continue;
            p += 20u;
            bool okFrames = true;
            for (uint32_t fr = 0u; fr < nframes; ++fr)
            {
                if (p + 8u > arc.size())
                {
                    okFrames = false;
                    break;
                }
                const uint32_t nkeys = rd32(p + 4u);
                if (nkeys > 1024u)
                {
                    okFrames = false;
                    break;
                }
                p += 8u + static_cast<size_t>(nkeys) * 8u;
            }
            if (!okFrames || p > arc.size())
                continue;

            std::vector<uint16_t> pixels;
            pixels.reserve(128u * 128u);
            if ((ttype & 8u) != 0u)
            {
                if (p + 4u > arc.size())
                    continue;
                const uint32_t rleBytes = rd32(p);
                p += 4u;
                if (rleBytes == 0u || rleBytes > 128u * 1024u || p + rleBytes > arc.size())
                    continue;
                const size_t endP = p + rleBytes;
                while (p + 2u <= endP && pixels.size() < 128u * 128u)
                {
                    const uint16_t code = rd16(p);
                    p += 2u;
                    if (code < 0xFF00u)
                    {
                        if (p + 2u > endP)
                            break;
                        const uint16_t val = rd16(p);
                        p += 2u;
                        const size_t count = std::min<size_t>(code, 128u * 128u - pixels.size());
                        pixels.insert(pixels.end(), count, val);
                    }
                    else
                    {
                        const size_t run = static_cast<size_t>(0x10000u - code);
                        for (size_t i = 0u; i < run && p + 2u <= endP && pixels.size() < 128u * 128u; ++i)
                        {
                            pixels.push_back(rd16(p));
                            p += 2u;
                        }
                    }
                }
            }
            else
            {
                if (p + 128u * 128u * 2u > arc.size())
                    continue;
                for (size_t i = 0u; i < 128u * 128u; ++i)
                {
                    pixels.push_back(rd16(p + i * 2u));
                }
            }

            if (pixels.size() != 128u * 128u)
                continue;

            outRgba128.assign(128u * 128u * 4u, 255u);
            for (size_t i = 0u; i < 128u * 128u; ++i)
            {
                const uint16_t val = pixels[i];
                outRgba128[i * 4u + 0u] = static_cast<uint8_t>(((val >> 0u) & 31u) * 255u / 31u);
                outRgba128[i * 4u + 1u] = static_cast<uint8_t>(((val >> 5u) & 31u) * 255u / 31u);
                outRgba128[i * 4u + 2u] = static_cast<uint8_t>(((val >> 10u) & 31u) * 255u / 31u);
                outRgba128[i * 4u + 3u] = 255u;
            }

            // Flood-fill pure-white (0x7FFF) outer background from top, left, and right
            // edges only (preserving Mao's white uniform along the bottom edge).
            auto isWhiteBg = [&](uint32_t idx) -> bool
            {
                return outRgba128[idx * 4u + 0u] == 255u &&
                       outRgba128[idx * 4u + 1u] == 255u &&
                       outRgba128[idx * 4u + 2u] == 255u;
            };
            std::vector<uint8_t> visited(128u * 128u, 0u);
            std::vector<uint32_t> queue;
            queue.reserve(8192u);
            auto pushSeed = [&](uint32_t idx)
            {
                if (!visited[idx] && isWhiteBg(idx))
                {
                    visited[idx] = 1u;
                    queue.push_back(idx);
                }
            };
            for (uint32_t x = 0u; x < 128u; ++x)
                pushSeed(x);
            for (uint32_t y = 0u; y < 128u; ++y)
            {
                pushSeed(y * 128u + 0u);
                pushSeed(y * 128u + 127u);
            }
            for (size_t head = 0u; head < queue.size(); ++head)
            {
                const uint32_t idx = queue[head];
                outRgba128[idx * 4u + 3u] = 0u;
                const uint32_t x = idx & 127u;
                const uint32_t y = idx >> 7u;
                if (x > 0u) pushSeed(idx - 1u);
                if (x < 127u) pushSeed(idx + 1u);
                if (y > 0u) pushSeed(idx - 128u);
                if (y < 127u) pushSeed(idx + 128u);
            }
            return true;
        }
        return false;
    }

    bool loadKimiKissWindowIcon(const PS2Runtime::IoPaths &io, std::vector<uint8_t> &outRgba128)
    {
        auto readWholeFile = [](const std::filesystem::path &p, std::vector<uint8_t> &buf) -> bool
        {
            std::ifstream f(p, std::ios::binary | std::ios::ate);
            if (!f.is_open())
                return false;
            const auto sz = f.tellg();
            if (sz <= 0 || sz > 16ll * 1024ll * 1024ll)
                return false;
            buf.resize(static_cast<size_t>(sz));
            f.seekg(0, std::ios::beg);
            return static_cast<bool>(f.read(reinterpret_cast<char *>(buf.data()), sz));
        };

        std::vector<uint8_t> arc;
        if (!io.modRoot.empty())
        {
            std::error_code ec;
            const auto modArc = io.modRoot / "GRAPH" / "GRAPH0.ARC";
            if (std::filesystem::is_regular_file(modArc, ec) &&
                readWholeFile(modArc, arc) &&
                decodePs2SaveIconFromArc(arc, outRgba128))
            {
                return true;
            }
        }
        if (!io.cdImage.empty())
        {
            std::ifstream f(io.cdImage, std::ios::binary);
            uint32_t lsn = 0u, size = 0u;
            if (f.is_open() && findIsoFileEntry(f, "GRAPH/GRAPH0.ARC", lsn, size) &&
                size <= 16u * 1024u * 1024u)
            {
                arc.resize(size);
                f.seekg(static_cast<std::streamoff>(static_cast<uint64_t>(lsn) * 2048ull), std::ios::beg);
                if (f.read(reinterpret_cast<char *>(arc.data()), size) &&
                    decodePs2SaveIconFromArc(arc, outRgba128))
                {
                    return true;
                }
            }
        }
        return false;
    }

    bool readElfVaddrBytes(const std::vector<uint8_t> &elf, uint32_t vaddr, uint32_t size, uint8_t *out)
    {
        if (elf.size() < 52u || std::memcmp(elf.data(), "\x7F" "ELF", 4) != 0)
            return false;
        auto rd16 = [&](size_t o) -> uint16_t
        {
            return static_cast<uint16_t>(elf[o]) | (static_cast<uint16_t>(elf[o + 1]) << 8u);
        };
        auto rd32 = [&](size_t o) -> uint32_t
        {
            return static_cast<uint32_t>(elf[o]) | (static_cast<uint32_t>(elf[o + 1]) << 8u) |
                   (static_cast<uint32_t>(elf[o + 2]) << 16u) | (static_cast<uint32_t>(elf[o + 3]) << 24u);
        };

        const uint32_t phoff = rd32(0x1Cu);
        const uint16_t phentsize = rd16(0x2Au);
        const uint16_t phnum = rd16(0x2Cu);
        for (uint16_t i = 0u; i < phnum; ++i)
        {
            const size_t base = static_cast<size_t>(phoff) + static_cast<size_t>(i) * phentsize;
            if (base + 32u > elf.size())
                break;
            const uint32_t pType = rd32(base + 0u);
            if (pType != 1u) // PT_LOAD
                continue;
            const uint32_t pOffset = rd32(base + 4u);
            const uint32_t pVaddr = rd32(base + 8u);
            const uint32_t pFilesz = rd32(base + 16u);
            if (vaddr >= pVaddr && (vaddr - pVaddr) + size <= pFilesz &&
                static_cast<size_t>(pOffset) + (vaddr - pVaddr) + size <= elf.size())
            {
                std::memcpy(out, elf.data() + pOffset + (vaddr - pVaddr), size);
                return true;
            }
        }
        return false;
    }

    // KimiKiss-specific SIF command bridge.
    //
    // SET_SREG updates the EE shadow directly because libsif polls it while
    // booting. Every other command is forwarded to the IOP sifcmd handlers;
    // the IOP-side MSIFRPC service owns its own state and replies through the
    // normal SIF path. There is no local fake MRPC completion.
    void kimiKissSceSifSendCmd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t cid = getRegU32(ctx, 4);
        const uint32_t packet = getRegU32(ctx, 5);
        const uint32_t packetSize = getRegU32(ctx, 6);
        const uint32_t srcExtra = getRegU32(ctx, 7);
        // libsif's sceSifSendCmd ABI passes the 5th and 6th arguments in
        // $t0/$t1 (extra destination / extra size), not on the stack.
        const uint32_t destExtra = getRegU32(ctx, 8);
        const uint32_t sizeExtra = getRegU32(ctx, 9);

        if (runtime && sizeExtra != 0u && srcExtra != 0u && destExtra != 0u)
        {
            const uint8_t *src = getConstMemPtr(rdram, srcExtra);
            if (src)
            {
                (void)runtime->writeIopMemory(destExtra, src, sizeExtra);
            }
        }

        if (cid == 0x80000001u && packet != 0u && packetSize >= 24u)
        {
            const uint32_t index = readGuestU32(rdram, packet + 0x10u);
            const uint32_t value = readGuestU32(rdram, packet + 0x14u);
            if (index < 32u)
            {
                writeGuestU32(rdram, kKimiKissSifSregBase + index * 4u, value);
            }
            setReturnU32(ctx, 1u);
        }
        else
        {
            const uint8_t *packetPtr = packet != 0u ? getConstMemPtr(rdram, packet) : nullptr;
            const uint8_t *extraPtr = (sizeExtra != 0u && srcExtra != 0u)
                                          ? getConstMemPtr(rdram, srcExtra)
                                          : nullptr;
            bool forwarded = false;
            if (runtime && packetPtr && packetSize != 0u)
            {
                forwarded = runtime->submitIopSifCommand(cid,
                                                         packetPtr,
                                                         packetSize,
                                                         extraPtr,
                                                         sizeExtra,
                                                         destExtra);
            }
            (void)forwarded;
            setReturnU32(ctx, 1u);
        }

        ctx->pc = getRegU32(ctx, 31);
    }

    // [kimikiss-recomp] Diagnostic: MemoryCard>>isChanged (primitive 0, native
    // 0x10A540) reads and *clears* the global one-shot flag DAT_002BF624. The
    // script only reads `status` when isChanged is true, and the measured state
    // is "flag==1 at primitive entry, yet MemoryCard>>status is never invoked",
    // so this replacement returns the flag without clearing it and logs both
    // sides. PS2X_TRACE_MC_CHANGED=1 enables the log; the behaviour change is
    // opt-in only (PS2X_MC_KEEP_CHANGED=1).
    void kimiKissMcIsChanged(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t flagAddress = 0x002BF624u;
        uint32_t flag = 0u;
        if (const uint8_t *ptr = getConstMemPtr(rdram, flagAddress))
        {
            std::memcpy(&flag, ptr, sizeof(flag));
        }

        static const bool keepChanged = std::getenv("PS2X_MC_KEEP_CHANGED") != nullptr;
        static const bool traceChanged = std::getenv("PS2X_TRACE_MC_CHANGED") != nullptr;
        static uint32_t logs = 0u;
        if (traceChanged && logs < 40u)
        {
            ++logs;
            std::fprintf(stderr, "[mcchg] frame=0x%08X flag=%u ra=0x%08X\n",
                         getRegU32(ctx, 4), flag, getRegU32(ctx, 31));
        }

        if (!keepChanged)
        {
            writeGuestU32(rdram, flagAddress, 0u);
        }

        // The primitive writes its result into the method's stack base slot and
        // returns 0 to the interpreter (see 0x10BD38).
        const uint32_t frame = getRegU32(ctx, 4);
        if (frame != 0u)
        {
            const uint32_t stackBase = readGuestU32(rdram, frame + 0x28u);
            if (stackBase != 0u)
            {
                writeGuestU32(rdram, stackBase, (flag != 0u) ? 4u : 2u);
            }
        }
        setReturnU32(ctx, 0u);
    }

    // [kimikiss-recomp] KimiKiss's libmc command wrappers use the game's own
    // libsif (0x16CF38 -> 0x16C338 RPC call), so the guest MCSERV module
    // answers inside the IOP and the runtime's native memory-card service
    // never sees the request. Replace the GetInfo wrapper (0x1543B0) with the
    // native command and publish the reply exactly like the wrapper's RPC
    // completion does:
    //   0x2A3010 = 1              command pending
    //   0x3D3680 = result         libmc result (first call: -1)
    //   semaphore 0x2A3018        completion, signalled
    // The guest sync wrapper (0x154290) is left untouched, so it consumes the
    // completion and releases the command lock as usual.
    void kimiKissMcGetInfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (!runtime || readGuestU32(rdram, 0x003D20E4u) == 0u)
        {
            if (g_originalMcGetInfo)
            {
                g_originalMcGetInfo(rdram, ctx, runtime);
            }
            else
            {
                setReturnU32(ctx, 0u);
            }
            return;
        }

        const uint32_t lockId = readGuestU32(rdram, 0x002A3014u);
        const uint32_t doneId = readGuestU32(rdram, 0x002A3018u);
        if (lockId == 0u || doneId == 0u ||
            runtime->eeScheduler().pollSemaphore(static_cast<int>(lockId)) != static_cast<int>(lockId))
        {
            // Not initialized yet or another command owns the lock; let the
            // guest wrapper handle the blocking/error path.
            if (g_originalMcGetInfo)
            {
                g_originalMcGetInfo(rdram, ctx, runtime);
            }
            else
            {
                setReturnU32(ctx, 0u);
            }
            return;
        }

        ps2_stubs::sceMcGetInfo(rdram, ctx, runtime);
        const ps2_stubs::MemoryCardDebugSnapshot snapshot = ps2_stubs::getMemoryCardDebugSnapshot();
        writeGuestU32(rdram, 0x003D3680u, static_cast<uint32_t>(snapshot.lastResult));
        writeGuestU32(rdram, 0x002A3010u, 1u);
        (void)runtime->eeScheduler().signalSemaphore(static_cast<int>(doneId), false);
        setReturnU32(ctx, 0u);
    }

    // [kimikiss-recomp] ControlPad trig probe / autostart force. 0x10BBD8 reads
    // held (0x19AA90), 0x10BBF8 reads trig (0x19AA92), 0x10BCD0 reads rapid
    // (0x19AA94; primitive 5, Ghidra-verified — not "trig2"). When PS2X_PAD_AUTOSTART is set, OR in Right+R1+Start+Cross
    // (0x4828) so MainMenu (trig & 0x20) and TitleLogo (trig & 0x800) advance.
    // Logs the first few values to verify the pad byte-order fix.
    void kimiKissPadButton(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime,
                           uint32_t dataAddr, PS2Runtime::RecompiledFunction original)
    {
        // [kimikiss-recomp] PS2X_PAD_FILE=<path>: closed-loop scripted pad for
        // menu navigation. The file holds a hex mask in KimiKiss guest 0x19AA90
        // order (big-endian ~((data[2]<<8)|data[3]): Circle=0x0020, Cross=0x0040,
        // Start=0x0800, Up=0x1000, Right=0x2000, Down=0x4000, Left=0x8000, ...).
        // Byte-swap back to standard PS2 libpad little-endian bit order before
        // pushing into the HLE pad override (active-low) so 0x100A48's edge/repeat
        // logic sees the exact guest bitmask requested by the script.
        static const bool fileMode = std::getenv("PS2X_PAD_FILE") != nullptr;
        if (fileMode)
        {
            static const char *padPath = std::getenv("PS2X_PAD_FILE");
            uint32_t mask = 0u;
            unsigned lx = 0x80u, ly = 0x80u, rx = 0x80u, ry = 0x80u;
            if (FILE *f = std::fopen(padPath, "r"))
            {
                char buf[96] = {0};
                (void)std::fread(buf, 1, sizeof(buf) - 1u, f);
                std::fclose(f);
                unsigned m = 0u;
                const int n = std::sscanf(buf, "%x %x %x %x %x", &m, &lx, &ly, &rx, &ry);
                if (n >= 1)
                    mask = m & 0xFFFFu;
                if (n < 2) lx = 0x80u;
                if (n < 3) ly = 0x80u;
                if (n < 4) rx = 0x80u;
                if (n < 5) ry = 0x80u;
            }
            const uint16_t libpadMask =
                static_cast<uint16_t>(((mask & 0xFFu) << 8) | ((mask >> 8) & 0xFFu));
            ps2_stubs::setPadOverrideState(static_cast<uint16_t>(0xFFFFu & ~libpadMask),
                                           static_cast<uint8_t>(lx & 0xFFu),
                                           static_cast<uint8_t>(ly & 0xFFu),
                                           static_cast<uint8_t>(rx & 0xFFu),
                                           static_cast<uint8_t>(ry & 0xFFu));
            static uint64_t lastPacked = ~0ull;
            static uint32_t fileLogs = 0u;
            const uint64_t packed = (static_cast<uint64_t>(mask) << 32) |
                                    (static_cast<uint64_t>(lx & 0xFFu) << 24) |
                                    (static_cast<uint64_t>(ly & 0xFFu) << 16) |
                                    (static_cast<uint64_t>(rx & 0xFFu) << 8) |
                                    static_cast<uint64_t>(ry & 0xFFu);
            if (packed != lastPacked)
            {
                lastPacked = packed;
                if (fileLogs < 80u)
                {
                    ++fileLogs;
                    std::fprintf(stderr, "[padfile] mask=0x%04X lx=0x%02X ly=0x%02X rx=0x%02X ry=0x%02X ra=0x%08X\n",
                                 mask, lx & 0xFFu, ly & 0xFFu, rx & 0xFFu, ry & 0xFFu, getRegU32(ctx, 31));
                }
            }
            if (original)
            {
                original(rdram, ctx, runtime);
                return;
            }
            setReturnU32(ctx, 0u);
            return;
        }
        const uint32_t rawHalf = readGuestU32(rdram, dataAddr) & 0xFFFFu;
        static const bool autoStart = std::getenv("PS2X_PAD_AUTOSTART") != nullptr;
        static const bool tracePad = std::getenv("PS2X_TRACE_PAD") != nullptr;
        const uint32_t raw = autoStart ? (rawHalf | 0x4828u) : rawHalf;
        if (autoStart || tracePad)
        {
            static uint32_t logs = 0u;
            if (logs < 10u)
            {
                ++logs;
                std::fprintf(stderr, "[padtrig] addr=0x%08X raw=0x%04X auto=%d ra=0x%08X\n",
                             dataAddr, raw, autoStart ? 1 : 0, getRegU32(ctx, 31));
            }
        }
        if (autoStart)
        {
            const uint32_t frame = getRegU32(ctx, 4);
            if (frame != 0u)
            {
                const uint32_t stackBase = readGuestU32(rdram, frame + 0x28u);
                if (stackBase != 0u)
                {
                    writeGuestU32(rdram, stackBase, (raw << 1) | 1u);
                }
            }
            setReturnU32(ctx, 0u);
            return;
        }
        if (original)
        {
            original(rdram, ctx, runtime);
            return;
        }
        setReturnU32(ctx, 0u);
    }

    void kimiKissPadHeld(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        kimiKissPadButton(rdram, ctx, runtime, 0x0019AA90u, g_originalPadHeld);
    }

    void kimiKissPadTrig(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        kimiKissPadButton(rdram, ctx, runtime, 0x0019AA92u, g_originalPadTrig);
    }

    void kimiKissPadTrig2(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        kimiKissPadButton(rdram, ctx, runtime, 0x0019AA94u, g_originalPadTrig2);
    }

    // [kimikiss-recomp] Opt-in non-suppressing diagnostic logger for C++ EH /
    // newlib fatal entry points (PS2X_TRACE_ABORT=1). Logs register and stack
    // return candidates, then forwards directly to the original guest code.
    void logAbortSiteAndForward(const char *label,
                                uint8_t *rdram,
                                R5900Context *ctx,
                                PS2Runtime *runtime,
                                PS2Runtime::RecompiledFunction original)
    {
        const uint32_t sp = getRegU32(ctx, 29);
        const uint32_t ra = getRegU32(ctx, 31);
        const uint32_t a0 = getRegU32(ctx, 4);
        const uint32_t a1 = getRegU32(ctx, 5);
        const uint32_t termHandler = rdram ? readGuestU32(rdram, 0x002A3148u) : 0u;
        std::fprintf(stderr,
                     "[abort-trace] %s pc=0x%08X ra=0x%08X sp=0x%08X "
                     "a0=0x%08X a1=0x%08X a2=0x%08X a3=0x%08X termHandler=0x%08X\n",
                     label,
                     ctx ? ctx->pc : 0u,
                     ra,
                     sp,
                     a0,
                     a1,
                     getRegU32(ctx, 6),
                     getRegU32(ctx, 7),
                     termHandler);
        if (rdram && sp >= 0x00100000u && sp < 0x02000000u)
        {
            std::fprintf(stderr, "[abort-trace] stack candidate RAs:");
            uint32_t found = 0u;
            for (uint32_t off = 0u; off < 0x180u && found < 12u; off += 4u)
            {
                const uint32_t word = readGuestU32(rdram, sp + off);
                if (word >= 0x00100000u && word < 0x002A0000u && (word & 3u) == 0u)
                {
                    std::fprintf(stderr, " +0x%X=0x%08X", off, word);
                    ++found;
                }
            }
            std::fprintf(stderr, "\n");
        }
        std::fflush(stderr);
        if (original)
        {
            original(rdram, ctx, runtime);
        }
    }

    void kimiKissTraceAbort(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        logAbortSiteAndForward("abort(0x160368)", rdram, ctx, runtime, g_originalAbort);
    }

    void kimiKissTraceTerminate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        logAbortSiteAndForward("std::terminate(0x156918)", rdram, ctx, runtime, g_originalTerminate);
    }

    void kimiKissTraceImplTerminate(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        logAbortSiteAndForward("__terminate(0x1568F0)", rdram, ctx, runtime, g_originalImplTerminate);
    }

    void kimiKissTraceUnexpected(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        logAbortSiteAndForward("std::unexpected(0x156930)", rdram, ctx, runtime, g_originalUnexpected);
    }

    void kimiKissTracePureVirtual(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        logAbortSiteAndForward("__pure_virtual(0x156B80)", rdram, ctx, runtime, g_originalPureVirtual);
    }

    void kimiKissTraceThrow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        logAbortSiteAndForward("__throw(0x15DD28)", rdram, ctx, runtime, g_originalThrow);
    }

    // [kimikiss-recomp] Opt-in mid/late-game smoke test hook on K2_Script bytecode
    // send (0x00114F4C). Only installed when PS2X_SMOKE_EVENT or PS2X_SMOKE_TRACE
    // is set; zero impact on normal play.
    //   PS2X_SMOKE_EVENT=char,type,sub  redirects GameMain>>prolog's execEvent(0,0,1)
    //                                   once to execEvent(char,type,sub).
    //   PS2X_SMOKE_TRACE=1              logs high-level K2_Script scene/day milestones.
    struct SmokeEventSpec
    {
        bool enabled = false;
        bool fired = false;
        int charId = 0;
        int eventType = 0;
        int subId = 1;
    };

    SmokeEventSpec g_smokeEvent{};
    bool g_smokeTrace = false;

    void readK2SymbolName(uint8_t *rdram, uint32_t sym, char *out, size_t outSize)
    {
        if (!out || outSize == 0u)
            return;
        out[0] = '\0';
        if (!rdram || sym == 0u || (sym & 1u) != 0u || sym + 0x10u >= PS2_RAM_SIZE)
            return;

        uint32_t chars = readGuestU32(rdram, sym + 0x0Cu);
        uint32_t len = readGuestU32(rdram, sym + 0x08u);
        if (chars == 0u || chars + 4u >= PS2_RAM_SIZE || readGuestU8(rdram, chars) == 0u)
        {
            const uint32_t block = readGuestU32(rdram, sym + 0x08u);
            if (block != 0u && block + 8u < PS2_RAM_SIZE)
            {
                const uint32_t str = readGuestU32(rdram, block + 4u);
                if (str != 0u && str + 0x10u < PS2_RAM_SIZE)
                {
                    chars = readGuestU32(rdram, str + 0x0Cu);
                    len = readGuestU32(rdram, str + 0x08u);
                }
            }
        }
        if (chars == 0u || chars >= PS2_RAM_SIZE)
            return;
        const size_t maxLen = std::min<size_t>(outSize - 1u, (len > 0u && len < outSize) ? len : (outSize - 1u));
        size_t i = 0u;
        for (; i < maxLen && chars + i < PS2_RAM_SIZE; ++i)
        {
            const uint8_t ch = readGuestU8(rdram, chars + static_cast<uint32_t>(i));
            if (ch == 0u)
                break;
            out[i] = (ch >= 0x20u && ch < 0x7Fu) ? static_cast<char>(ch) : '?';
        }
        out[i] = '\0';
    }

    void kimiKissSmokeVmSend(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        if (ctx && ctx->pc == 0x00114F4Cu && rdram)
        {
            const uint32_t frame = getRegU32(ctx, 4);
            const uint32_t sym = getRegU32(ctx, 5);
            const uint32_t argc = getRegU32(ctx, 6);
            char sel[48] = {0};
            readK2SymbolName(rdram, sym, sel, sizeof(sel));

            if (sel[0] != '\0')
            {
                if (std::strcmp(sel, "execEvent") == 0 && argc == 3u && frame != 0u)
                {
                    const uint32_t sp = readGuestU32(rdram, frame + 0x24u);
                    if (sp >= 12u && sp + 4u < PS2_RAM_SIZE)
                    {
                        const uint32_t a0 = readGuestU32(rdram, sp - 8u);
                        const uint32_t a1 = readGuestU32(rdram, sp - 4u);
                        const uint32_t a2 = readGuestU32(rdram, sp);
                        const int c0 = ((a0 & 1u) != 0u) ? static_cast<int>(static_cast<int32_t>(a0) >> 1) : -1;
                        const int t0 = ((a1 & 1u) != 0u) ? static_cast<int>(static_cast<int32_t>(a1) >> 1) : -1;
                        const int s0 = ((a2 & 1u) != 0u) ? static_cast<int>(static_cast<int32_t>(a2) >> 1) : -1;
                        if (g_smokeEvent.enabled && !g_smokeEvent.fired)
                        {
                            g_smokeEvent.fired = true;
                            writeGuestU32(rdram, sp - 8u, static_cast<uint32_t>((g_smokeEvent.charId << 1) | 1));
                            writeGuestU32(rdram, sp - 4u, static_cast<uint32_t>((g_smokeEvent.eventType << 1) | 1));
                            writeGuestU32(rdram, sp, static_cast<uint32_t>((g_smokeEvent.subId << 1) | 1));
                            std::fprintf(stderr,
                                         "[smoke] redirected execEvent(%d, %d, %d) -> execEvent(%d, %d, %d)\n",
                                         c0, t0, s0,
                                         g_smokeEvent.charId, g_smokeEvent.eventType, g_smokeEvent.subId);
                            std::fflush(stderr);
                        }
                        else if (g_smokeTrace || g_smokeEvent.enabled)
                        {
                            std::fprintf(stderr, "[smoke] execEvent(%d, %d, %d)\n", c0, t0, s0);
                            std::fflush(stderr);
                        }
                    }
                }
                else if (g_smokeTrace || g_smokeEvent.enabled)
                {
                    // Log key mid/late-game lifecycle transitions (bounded).
                    static uint32_t milestoneLogs = 0u;
                    const bool isMilestone =
                        (std::strcmp(sel, "makeMenu") == 0) ||
                        (std::strcmp(sel, "prolog") == 0) ||
                        (std::strcmp(sel, "mainLoop") == 0) ||
                        (std::strcmp(sel, "roomManu") == 0) ||
                        (std::strcmp(sel, "toukou") == 0) ||
                        (std::strcmp(sel, "kounai") == 0) ||
                        (std::strcmp(sel, "houkago") == 0) ||
                        (std::strcmp(sel, "gekou") == 0) ||
                        (std::strcmp(sel, "holiday") == 0) ||
                        (std::strcmp(sel, "matchingTalk") == 0) ||
                        (std::strcmp(sel, "nextDay") == 0) ||
                        (std::strcmp(sel, "END_OP") == 0) ||
                        (std::strcmp(sel, "EPI_HANTEI") == 0) ||
                        (std::strcmp(sel, "EPILOGUE") == 0) ||
                        (std::strcmp(sel, "FIN") == 0) ||
                        (std::strcmp(sel, "preLoadSub") == 0) ||
                        (std::strcmp(sel, "setClear") == 0) ||
                        (std::strcmp(sel, "setAlbum") == 0) ||
                        (std::strcmp(sel, "showPage") == 0) ||
                        (std::strcmp(sel, "selectPicture") == 0) ||
                        (std::strcmp(sel, "confirmation") == 0) ||
                        (std::strcmp(sel, "checkAlbumAll") == 0) ||
                        (std::strcmp(sel, "numOfClear") == 0) ||
                        (std::strcmp(sel, "makeSystemData") == 0) ||
                        (std::strcmp(sel, "writeSystemData") == 0) ||
                        (std::strcmp(sel, "writeAllData") == 0) ||
                        (std::strcmp(sel, "readShioriBody") == 0) ||
                        (std::strcmp(sel, "setTension") == 0) ||
                        (std::strcmp(sel, "setMouth") == 0) ||
                        (std::strcmp(sel, "analog") == 0) ||
                        (std::strcmp(sel, "actuator") == 0);
                    if (isMilestone && milestoneLogs < 240u)
                    {
                        // Throttle noisy per-frame selectors (analog/actuator/setMouth).
                        static uint32_t analogHits = 0u;
                        static uint32_t actuatorHits = 0u;
                        static uint32_t mouthHits = 0u;
                        bool emit = true;
                        if (std::strcmp(sel, "analog") == 0)
                            emit = (++analogHits <= 3u || (analogHits % 120u) == 0u);
                        else if (std::strcmp(sel, "actuator") == 0)
                            emit = (++actuatorHits <= 10u || (actuatorHits % 30u) == 0u);
                        else if (std::strcmp(sel, "setMouth") == 0)
                            emit = (++mouthHits <= 3u || (mouthHits % 200u) == 0u);
                        if (emit)
                        {
                            ++milestoneLogs;
                            std::fprintf(stderr, "[smoke] send #%s (argc=%u)\n", sel, argc);
                            std::fflush(stderr);
                        }
                    }
                }
            }
        }
        if (g_originalVmSend)
        {
            g_originalVmSend(rdram, ctx, runtime);
        }
    }

    // [kimikiss-recomp] Portable ISO auto-discovery helper: checks config/PS2X_ISO
    // first, then scans portable directories (config dir, cwd, elf dir, elf parent)
    // for a KimiKiss/SLPS ISO, and falls back to the checked-in dev path.
    std::filesystem::path resolveKimiKissIsoPath(const PS2Runtime &runtime,
                                                 const PS2Runtime::IoPaths &io)
    {
        std::error_code ec;
        if (!runtime.hostConfig().isoPath.empty())
        {
            const std::filesystem::path configured(runtime.hostConfig().isoPath);
            if (std::filesystem::is_regular_file(configured, ec))
                return configured;
        }

        auto toLower = [](std::string s)
        {
            for (char &c : s)
                c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            return s;
        };

        std::vector<std::filesystem::path> searchDirs;
        if (!runtime.hostConfigPath().empty() && runtime.hostConfigPath().has_parent_path())
            searchDirs.push_back(runtime.hostConfigPath().parent_path());
        if (auto cwd = std::filesystem::current_path(ec); !ec)
            searchDirs.push_back(cwd);
        if (!io.elfDirectory.empty())
        {
            searchDirs.push_back(io.elfDirectory);
            if (io.elfDirectory.has_parent_path())
                searchDirs.push_back(io.elfDirectory.parent_path());
        }

        std::filesystem::path fallbackIso;
        for (const std::filesystem::path &dir : searchDirs)
        {
            if (dir.empty() || !std::filesystem::is_directory(dir, ec))
                continue;
            for (const auto &entry : std::filesystem::directory_iterator(dir, ec))
            {
                if (ec || !entry.is_regular_file(ec))
                    continue;
                const std::string ext = toLower(entry.path().extension().string());
                if (ext != ".iso")
                    continue;
                const std::string name = toLower(entry.path().filename().string());
                if (name.find("kimikiss") != std::string::npos || name.find("25850") != std::string::npos)
                    return entry.path();
                if (fallbackIso.empty())
                    fallbackIso = entry.path();
            }
        }
        if (!fallbackIso.empty())
            return fallbackIso;

        return {};
    }

    void applyKimiKissOverrides(PS2Runtime &runtime)
    {
        PS2Runtime::IoPaths io = PS2Runtime::getIoPaths();
        io.cdImage = resolveKimiKissIsoPath(runtime, io);
        io.modRoot = runtime.hostConfig().resolveModDir();
        if (!runtime.hostConfig().saveDir.empty())
        {
            io.mcRoot = std::filesystem::path(runtime.hostConfig().saveDir);
        }

        // [kimikiss-recomp] Inspect optional mod directory & active ISO SLPS_258.50
        // for unofficial English translation / mod patches (D-027, D-041, D-035).
        std::error_code ec;
        size_t modFileCount = 0u;
        bool hasModScriptImg = false;
        std::filesystem::path modElfPath;
        if (!io.modRoot.empty() && std::filesystem::is_directory(io.modRoot, ec))
        {
            for (std::filesystem::recursive_directory_iterator it(
                     io.modRoot, std::filesystem::directory_options::skip_permission_denied, ec),
                 end;
                 !ec && it != end;
                 it.increment(ec))
            {
                std::error_code itemEc;
                if (!it->is_regular_file(itemEc) || itemEc)
                    continue;
                ++modFileCount;
                std::string name = it->path().filename().string();
                for (char &c : name)
                    c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
                if (name == "SCRIPT.IMG")
                    hasModScriptImg = true;
                else if (name == "SLPS_258.50")
                    modElfPath = it->path();
            }
        }

        std::vector<uint8_t> discElfBytes;
        const char *discElfSource = nullptr;
        if (!modElfPath.empty())
        {
            std::ifstream ef(modElfPath, std::ios::binary);
            if (ef.is_open())
            {
                discElfBytes.assign(std::istreambuf_iterator<char>(ef), std::istreambuf_iterator<char>());
                discElfSource = "mods/SLPS_258.50";
            }
        }
        else if (!io.cdImage.empty() && readRootFileFromIso(io.cdImage, "SLPS_258.50", discElfBytes))
        {
            discElfSource = "ISO SLPS_258.50";
        }

        uint8_t *rdram = runtime.memory().getRDRAM();
        bool detectedD027 = false;
        bool detectedD041 = false;
        uint32_t syncedSpriteRecords = 0u;
        bool syncedIconTitle = false;

        // Check boot-loaded RDRAM first (in case user passed a patched SLPS_258.50 as argv[1]).
        if (rdram != nullptr)
        {
            if (readGuestU32(rdram, 0x0011604Cu) != 0x0C0588C9u)
                detectedD027 = true;
            if (readGuestU32(rdram, 0x0017DFD4u) == 0x24051410u)
                detectedD041 = true;
        }

        // Check active ISO / mod SLPS_258.50 and sync any patched .data tables into RDRAM.
        if (!discElfBytes.empty() && rdram != nullptr)
        {
            uint32_t word11604c = 0u;
            if (readElfVaddrBytes(discElfBytes, 0x0011604Cu, 4u, reinterpret_cast<uint8_t *>(&word11604c)) &&
                word11604c != 0x0C0588C9u)
            {
                detectedD027 = true;
            }
            uint32_t word17dfd4 = 0u;
            if (readElfVaddrBytes(discElfBytes, 0x0017DFD4u, 4u, reinterpret_cast<uint8_t *>(&word17dfd4)) &&
                word17dfd4 == 0x24051410u)
            {
                detectedD041 = true;
            }

            // D-035: Sync 152 x 36-byte sprite canvas table at 0x001DF1F0.
            constexpr uint32_t kSpriteTableAddr = 0x001DF1F0u;
            constexpr uint32_t kSpriteRecordCount = 152u;
            constexpr uint32_t kSpriteRecordSize = 36u;
            constexpr uint32_t kSpriteTableBytes = kSpriteRecordCount * kSpriteRecordSize;
            std::vector<uint8_t> elfSprites(kSpriteTableBytes, 0u);
            if (readElfVaddrBytes(discElfBytes, kSpriteTableAddr, kSpriteTableBytes, elfSprites.data()))
            {
                uint8_t *dstSprites = getMemPtr(rdram, kSpriteTableAddr);
                if (dstSprites != nullptr && std::memcmp(dstSprites, elfSprites.data(), kSpriteTableBytes) != 0)
                {
                    for (uint32_t i = 0u; i < kSpriteRecordCount; ++i)
                    {
                        const uint32_t off = i * kSpriteRecordSize;
                        if (std::memcmp(dstSprites + off, elfSprites.data() + off, kSpriteRecordSize) != 0)
                            ++syncedSpriteRecords;
                    }
                    std::memcpy(dstSprites, elfSprites.data(), kSpriteTableBytes);
                    std::fprintf(stderr,
                                 "[kimikiss-en] synced %u resized sprite record(s) from %s (0x%08X)\n",
                                 syncedSpriteRecords, discElfSource, kSpriteTableAddr);
                }
            }

            // Optional memory-card icon.sys save title string at 0x002B26C8 (40 bytes).
            uint8_t elfIconTitle[40]{};
            if (readElfVaddrBytes(discElfBytes, 0x002B26C8u, sizeof(elfIconTitle), elfIconTitle))
            {
                if (uint8_t *dstTitle = getMemPtr(rdram, 0x002B26C8u);
                    dstTitle != nullptr && std::memcmp(dstTitle, elfIconTitle, sizeof(elfIconTitle)) != 0)
                {
                    std::memcpy(dstTitle, elfIconTitle, sizeof(elfIconTitle));
                    syncedIconTitle = true;
                }
            }
        }

        const PS2EnCompatMode enMode = runtime.hostConfig().enCompatMode;
        const bool anyPatchedSignal = detectedD027 || detectedD041 || syncedSpriteRecords > 0u || hasModScriptImg;
        const bool enableEnHooks =
            (enMode == PS2EnCompatMode::On) ||
            (enMode == PS2EnCompatMode::Auto && anyPatchedSignal);

        if (enableEnHooks)
        {
            g_drawPoolOverflowSink = 0u;
            g_drawPoolOverflowCount = 0u;
            g_originalStringFromCStr = runtime.lookupFunction(0x00116030u);
            g_originalPoolAlloc = runtime.lookupFunction(0x001003C0u);
            runtime.replaceFunction(0x00116030u, kimiKissStringFromCStr);
            runtime.replaceFunction(0x001003C0u, kimiKissDrawPoolAllocGuard);
            std::fprintf(stderr,
                         "[kimikiss-en] EN/mod compatibility hooks ACTIVE (mode=%s, D-027=%d, D-041=%d, sprites=%u, iconTitle=%d)\n",
                         enMode == PS2EnCompatMode::On ? "forced" : "auto",
                         detectedD027 ? 1 : 0,
                         detectedD041 ? 1 : 0,
                         syncedSpriteRecords,
                         syncedIconTitle ? 1 : 0);
        }

        // Optional save isolation when modded/EN play is active and no explicit save_dir was set.
        if (runtime.hostConfig().separateModSaves &&
            runtime.hostConfig().saveDir.empty() &&
            (enableEnHooks || modFileCount > 0u))
        {
            if (!io.mcRoot.empty())
                io.mcRoot = io.mcRoot.parent_path() / "mc0_mod";
            else if (!io.elfDirectory.empty())
                io.mcRoot = io.elfDirectory / "mc0_mod";
        }

        PS2Runtime::setIoPaths(io);

        char modStatusBuf[256]{};
        if (enableEnHooks && modFileCount > 0u)
        {
            std::snprintf(modStatusBuf, sizeof(modStatusBuf),
                          "EN/Mod Active (D-027+D-041, %zu loose file(s), %u sprites synced)",
                          modFileCount, syncedSpriteRecords);
        }
        else if (enableEnHooks)
        {
            std::snprintf(modStatusBuf, sizeof(modStatusBuf),
                          "EN Compat Active (D-027+D-041%s, %u sprites synced)",
                          enMode == PS2EnCompatMode::On ? ", forced" : ", patched ISO",
                          syncedSpriteRecords);
        }
        else if (modFileCount > 0u)
        {
            std::snprintf(modStatusBuf, sizeof(modStatusBuf),
                          "Loose Mod Overlay Active (%zu file(s))",
                          modFileCount);
        }
        else
        {
            std::snprintf(modStatusBuf, sizeof(modStatusBuf), "Vanilla JP (no mod active)");
        }
        ps2xSetActiveModStatus(modStatusBuf);

        std::fprintf(stderr, "[kimikiss] ISO=%s | MC=%s | MOD=%s | %s\n",
                     PS2Runtime::getIoPaths().cdImage.string().c_str(),
                     PS2Runtime::getIoPaths().mcRoot.string().c_str(),
                     PS2Runtime::getIoPaths().modRoot.empty()
                         ? "(none)"
                         : PS2Runtime::getIoPaths().modRoot.string().c_str(),
                     modStatusBuf);

        // [kimikiss-recomp] Set authentic game window title and load the PS2 save
        // icon (mc_icon/kimikiss.ico from GRAPH/GRAPH0.ARC) as the window/taskbar icon.
        runtime.setWindowTitle("KimiKiss: EbiKore+");
        {
            std::vector<uint8_t> iconRgba;
            if (loadKimiKissWindowIcon(PS2Runtime::getIoPaths(), iconRgba))
            {
                runtime.setWindowIconRgba(128, 128, iconRgba.data());
                std::fprintf(stderr, "[kimikiss] loaded 128x128 window icon from GRAPH/GRAPH0.ARC\n");
            }
        }

        // The game boots with Sony's IOPRP310 image. The runtime HLEs the IOP
        // kernel, but the image also carries the CDVD EE driver that serves
        // SID 0x80000597. The runtime resets the IOP just before the game
        // starts, so install the driver after every reset.
        runtime.addIopResetCallback([&runtime]()
        {
            (void)runtime.loadIopModule("cdrom0:\\MODULES\\IOPRP310.IMG;1");
        });

        // Route libmrpc's SIF commands to the real IOP MSIFRPC service.
        runtime.replaceFunction(0x0016C338u, kimiKissSceSifSendCmd);

        // [kimikiss-recomp] Use the native memory card for the GetInfo gate.
        g_originalMcGetInfo = runtime.lookupFunction(0x001543B0u);
        runtime.replaceFunction(0x001543B0u, kimiKissMcGetInfo);

        // See kimiKissMcIsChanged: opt-in probe for the memory-card gate.
        static const bool mcProbe = std::getenv("PS2X_MC_CHANGED_PROBE") != nullptr;
        if (mcProbe)
        {
            runtime.replaceFunction(0x0010BD38u, kimiKissMcIsChanged);
        }

        // [kimikiss-recomp] ControlPad probe/injection (opt-in only via
        // PS2X_PAD_FILE, PS2X_PAD_AUTOSTART, or PS2X_TRACE_PAD). Default path
        // runs the authentic guest halfword readers directly.
        static const bool padHookNeeded =
            std::getenv("PS2X_PAD_FILE") != nullptr ||
            std::getenv("PS2X_PAD_AUTOSTART") != nullptr ||
            std::getenv("PS2X_TRACE_PAD") != nullptr;
        if (padHookNeeded)
        {
            g_originalPadHeld = runtime.lookupFunction(0x0010BBD8u);
            g_originalPadTrig = runtime.lookupFunction(0x0010BBF8u);
            g_originalPadTrig2 = runtime.lookupFunction(0x0010BCD0u);
            runtime.replaceFunction(0x0010BBD8u, kimiKissPadHeld);
            runtime.replaceFunction(0x0010BBF8u, kimiKissPadTrig);
            runtime.replaceFunction(0x0010BCD0u, kimiKissPadTrig2);
        }

        // [kimikiss-recomp] Opt-in C++ EH / abort caller tracer (never suppresses
        // abort/terminate/exit).
        static const bool traceAbort = std::getenv("PS2X_TRACE_ABORT") != nullptr;
        if (traceAbort)
        {
            g_originalAbort = runtime.lookupFunction(0x00160368u);
            g_originalTerminate = runtime.lookupFunction(0x00156918u);
            g_originalImplTerminate = runtime.lookupFunction(0x001568F0u);
            g_originalUnexpected = runtime.lookupFunction(0x00156930u);
            g_originalPureVirtual = runtime.lookupFunction(0x00156B80u);
            g_originalThrow = runtime.lookupFunction(0x0015DD28u);
            runtime.replaceFunction(0x00160368u, kimiKissTraceAbort);
            runtime.replaceFunction(0x00156918u, kimiKissTraceTerminate);
            runtime.replaceFunction(0x001568F0u, kimiKissTraceImplTerminate);
            runtime.replaceFunction(0x00156930u, kimiKissTraceUnexpected);
            runtime.replaceFunction(0x00156B80u, kimiKissTracePureVirtual);
            runtime.replaceFunction(0x0015DD28u, kimiKissTraceThrow);
        }

        // [kimikiss-recomp] Opt-in mid/late-game smoke harness (zero effect when unset).
        g_smokeEvent = SmokeEventSpec{};
        g_smokeTrace = std::getenv("PS2X_SMOKE_TRACE") != nullptr;
        if (const char *evSpec = std::getenv("PS2X_SMOKE_EVENT"))
        {
            int c = 0, t = 0, s = 1;
            const int parsed = std::sscanf(evSpec, "%d,%d,%d", &c, &t, &s);
            if (parsed >= 2)
            {
                g_smokeEvent.enabled = true;
                g_smokeEvent.charId = c;
                g_smokeEvent.eventType = t;
                g_smokeEvent.subId = (parsed >= 3) ? s : 1;
                std::fprintf(stderr, "[smoke] armed PS2X_SMOKE_EVENT=%d,%d,%d\n",
                             g_smokeEvent.charId, g_smokeEvent.eventType, g_smokeEvent.subId);
            }
        }
        if (g_smokeEvent.enabled || g_smokeTrace)
        {
            g_originalVmSend = runtime.lookupFunction(0x00114F4Cu);
            runtime.replaceFunction(0x00114F4Cu, kimiKissSmokeVmSend);
        }
    }
}

PS2_REGISTER_GAME_OVERRIDE(
    "kimikiss-jp-first-boot",
    "SLPS_258.50",
    0x00100134u,
    0u,
    applyKimiKissOverrides);
