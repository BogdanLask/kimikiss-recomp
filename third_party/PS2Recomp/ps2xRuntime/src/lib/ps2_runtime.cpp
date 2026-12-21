#include "ps2_runtime.h"
#include "ps2_log.h"
#include "ps2_stubs.h"
#include "ps2_syscalls.h"
#include "game_overrides.h"
#include "ps2_runtime_macros.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ee_scheduler.h"
#include "ThreadNaming.h"
#include "Kernel/Stubs/Audio.h"
#include "Kernel/Stubs/GS.h"
#include "Kernel/Stubs/MPEG.h"
#include "ps2_host_backend.h"
#if defined(PS2X_ENABLE_VULKAN) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
#include <GLFW/glfw3.h>
#endif
// [kimikiss-recomp] Win32 helpers implemented in ps2_host_config.cpp (no raylib header conflict).
bool ps2xIsGlfwWindowForeground(void *glfwWin);
void ps2xInstallModalMoveRenderHook(void *glfwWin, void (*tickFn)(void *), void *userData);
void ps2xUninstallModalMoveRenderHook(void *glfwWin);
#include "ps2_iop_host.h"
#include "ps2x/iop/iop_subsystem.h"

#include <iostream>
#include <stdexcept>
#include <fstream>
#include <algorithm>
#include <array>
#include <cstring>
#include <limits>
#include <chrono>
#include <atomic>
#include <thread>
#include <unordered_map>
#include <string>

// [kimikiss-recomp] PS2X_TRACE_VM_SYMBOLS counters shared between the guest
// dispatch trace and the periodic [vm] state dump.
static std::atomic<uint32_t> g_vmSchedulerCalls{0};
static std::atomic<uint32_t> g_vmSendCalls{0};

// [kimikiss-recomp] PS2X_TRACE_CALLTIME=1: wall time spent inside each call of
// the boot/script thread loop (entry 0x1034F8). That thread runs the K2_Script
// scheduler and the app task list; when it runs at ~1.5 Hz instead of ~60 Hz,
// one of these calls is stalling and the script looks frozen.
namespace
{
    struct CallTimeSlot
    {
        uint32_t sourcePc = 0u;
        const char *name = "";
        uint64_t calls = 0u;
        uint64_t totalNs = 0u;
        uint64_t maxNs = 0u;
    };

    CallTimeSlot g_callTimeSlots[] = {
        {0x103704u, "sleep"},
        {0x10370Cu, "0x100BC8"},
        {0x103714u, "vmScheduler"},
        {0x10371Cu, "0x10BA50"},
        {0x103724u, "taskList"},
        {0x10374Cu, "task+0x10"},
        {0x1038ACu, "0x17AE40"},
        {0x1038C0u, "objA+0x20"},
        {0x1038D4u, "queue+0x30"},
        {0x1038E8u, "objB+0x0C"},
        {0x115EDCu, "vmExec"},
    };

    int findCallTimeSlot(uint32_t sourcePc)
    {
        for (size_t i = 0u; i < std::size(g_callTimeSlots); ++i)
        {
            if (g_callTimeSlots[i].sourcePc == sourcePc)
                return static_cast<int>(i);
        }
        return -1;
    }
}
#include <sstream>
#include <cstdlib>
#include <cstdio>
#include <utility>

namespace ps2_stubs
{
    void resetSifState();
}

#define ELF_MAGIC 0x464C457F // "\x7FELF" in little endian
#define ET_EXEC 2            // Executable file
#define EM_MIPS 8            // MIPS architecture
#define PT_LOAD 1            // Loadable segment

static constexpr int FB_WIDTH = 640;
static constexpr int FB_HEIGHT = 512;
static constexpr int DEFAULT_DISPLAY_HEIGHT = 448;
static constexpr uint32_t DEFAULT_FB_SIZE = FB_WIDTH * FB_HEIGHT * 4;
static constexpr uint32_t DEFAULT_FB_ADDR = (PS2_RAM_SIZE - DEFAULT_FB_SIZE - 0x10000u);
#if defined(PLATFORM_VITA)
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 544;
#else
// [kimikiss-recomp] Exact 4:3 desktop default (fits 640x448 integer 1x and F1 debug panel).
static constexpr int HOST_WINDOW_WIDTH = 960;
static constexpr int HOST_WINDOW_HEIGHT = 720;
#endif
static std::string g_baseWindowTitle = "PS2 Game"; // [kimikiss-recomp] 1 Hz title FPS counter
struct ElfHeader
{
    uint32_t magic;
    uint8_t elf_class;
    uint8_t endianness;
    uint8_t version;
    uint8_t os_abi;
    uint8_t abi_version;
    uint8_t padding[7];
    uint16_t type;
    uint16_t machine;
    uint32_t version2;
    uint32_t entry;
    uint32_t phoff;
    uint32_t shoff;
    uint32_t flags;
    uint16_t ehsize;
    uint16_t phentsize;
    uint16_t phnum;
    uint16_t shentsize;
    uint16_t shnum;
    uint16_t shstrndx;
};

struct ProgramHeader
{
    uint32_t type;
    uint32_t offset;
    uint32_t vaddr;
    uint32_t paddr;
    uint32_t filesz;
    uint32_t memsz;
    uint32_t flags;
    uint32_t align;
};

namespace
{
    constexpr uint32_t kGuestHeapDefaultBase = 0x00100000u;
    constexpr uint32_t kGuestHeapDefaultAlignment = 16u;
    constexpr uint32_t kGuestHeapSafetyPad = 0x1000u;
    // [kimikiss-recomp] The guest heap needs the last 960 KB: KimiKiss fills the
// 28 MB heap after the SCF compile (741 live blocks, 31 KB free) and the
// PS2RNA pool init then fails its 0x60000 request, leaving the layer array
// null and the boot loop spinning on garbage nodes. The async callback stacks
// keep their own 1 MB window at the top (see kAsyncCallbackStackFloor).
constexpr uint32_t kGuestHeapHardLimit = 0x01FF0000u;
// Fixed floor for the EE async invocation stacks. It must not follow the heap
// limit, otherwise raising the heap shrinks the stack window and the game
// exhausts it during boot ("EE invocation stack space exhausted").
constexpr uint32_t kAsyncCallbackStackFloor = 0x01F00000u;

    constexpr uint32_t COP0_CAUSE_EXCCODE_MASK = 0x0000007Cu;
    constexpr uint32_t COP0_CAUSE_BD = 0x80000000u;
    constexpr uint32_t COP0_STATUS_EXL = 0x00000002u;
    constexpr uint32_t COP0_STATUS_BEV = 0x00400000u;
    constexpr uint32_t EXCEPTION_VECTOR_GENERAL = 0x80000080u;
    constexpr uint32_t EXCEPTION_VECTOR_TLB_REFILL = 0x80000000u;
    constexpr uint32_t EXCEPTION_VECTOR_BOOT = 0xBFC00200u;

    struct DispatchHistory
    {
        std::array<uint32_t, 64> pcs{};
        uint32_t next = 0u;
    };
    static_assert((std::tuple_size_v<decltype(DispatchHistory::pcs)> &
                   (std::tuple_size_v<decltype(DispatchHistory::pcs)> - 1u)) == 0u,
                  "DispatchHistory::pcs size must be a power of two");

    thread_local DispatchHistory g_dispatchHistory;

    inline bool isEeTimerOrGifStatAddress(uint32_t vaddr) noexcept
    {
        const uint32_t phys = vaddr & 0x1FFFFFFFu;
        return (phys >= 0x10000000u && phys < 0x10002000u) || phys == 0x10003020u;
    }

    bool computeFileCrc32(const std::string &path, uint32_t &crcOut)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file.is_open())
        {
            return false;
        }

        static const std::array<uint32_t, 256> table = []
        {
            std::array<uint32_t, 256> values{};
            for (uint32_t i = 0; i < values.size(); ++i)
            {
                uint32_t value = i;
                for (uint32_t bit = 0; bit < 8; ++bit)
                {
                    value = (value & 1u) ? (0xEDB88320u ^ (value >> 1u)) : (value >> 1u);
                }
                values[i] = value;
            }
            return values;
        }();

        uint32_t crc = 0xFFFFFFFFu;
        std::array<uint8_t, 16 * 1024> buffer{};
        while (file.good())
        {
            file.read(reinterpret_cast<char *>(buffer.data()), static_cast<std::streamsize>(buffer.size()));
            const std::streamsize count = file.gcount();
            for (std::streamsize i = 0; i < count; ++i)
            {
                crc = table[(crc ^ buffer[static_cast<size_t>(i)]) & 0xFFu] ^ (crc >> 8u);
            }
        }
        if (file.bad())
        {
            return false;
        }
        crcOut = ~crc;
        return true;
    }

    inline void pushDispatchPc(uint32_t pc) noexcept
    {
        DispatchHistory &h = g_dispatchHistory;
        h.pcs[h.next & 63u] = pc;
        ++h.next;
    }

    std::string formatDispatchHistory()
    {
        const DispatchHistory &h = g_dispatchHistory;
        const uint32_t count = std::min<uint32_t>(h.next, static_cast<uint32_t>(h.pcs.size()));
        if (count == 0u)
        {
            return "(empty)";
        }

        std::ostringstream oss;
        bool first = true;
        for (uint32_t i = 0u; i < count; ++i)
        {
            const uint32_t idx = (h.next - count + i) & 63u;
            if (!first)
            {
                oss << " -> ";
            }
            first = false;
            oss << "0x" << std::hex << h.pcs[idx];
        }
        return oss.str();
    }

    uint32_t selectExceptionVector(const R5900Context *ctx, bool tlbRefill)
    {
        if (ctx->cop0_status & COP0_STATUS_BEV)
        {
            return EXCEPTION_VECTOR_BOOT;
        }
        return tlbRefill ? EXCEPTION_VECTOR_TLB_REFILL : EXCEPTION_VECTOR_GENERAL;
    }

    void seedVu0IdleSuccess(R5900Context *ctx)
    {
        if (!ctx)
        {
            return;
        }

        ctx->vu0_clip_flags = 0;
        ctx->vu0_clip_flags2 = 0;
        ctx->vu0_mac_flags = 0;
        ctx->vu0_status = 0;
        ctx->vu0_q = 1.0f;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));
        ctx->vu0_vpu_stat = 0;
        ctx->vu0_vpu_stat2 = 0;
    }

    void copyVu0ContextToState(const R5900Context *ctx, VU1State &state)
    {
        std::memset(&state, 0, sizeof(state));

        for (uint32_t i = 0; i < 32u; ++i)
        {
            _mm_storeu_ps(state.vf[i], ctx->vu0_vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            state.vi[i] = static_cast<int16_t>(ctx->vi[i]);
        }

        _mm_storeu_ps(state.acc, ctx->vu0_acc);
        state.q = ctx->vu0_q;
        state.p = ctx->vu0_p;
        state.i = ctx->vu0_i;
        alignas(16) uint32_t rWords[4]{};
        _mm_storeu_si128(reinterpret_cast<__m128i *>(rWords), _mm_castps_si128(ctx->vu0_r));
        state.r = 0x3F800000u | (rWords[0] & 0x007FFFFFu);
        state.pc = ctx->vu0_pc;
        state.mac = ctx->vu0_mac_flags;
        state.clip = ctx->vu0_clip_flags;
        state.status = ctx->vu0_status;
        state.itop = ctx->vu0_itop;
        state.dBitEnabled = (ctx->vu0_fbrst & (1u << 2)) != 0u;
        state.tBitEnabled = (ctx->vu0_fbrst & (1u << 3)) != 0u;

        state.vf[0][0] = 0.0f;
        state.vf[0][1] = 0.0f;
        state.vf[0][2] = 0.0f;
        state.vf[0][3] = 1.0f;
        state.vi[0] = 0;
    }

    void copyVu0StateToContext(const VU1State &state, R5900Context *ctx)
    {
        for (uint32_t i = 0; i < 32u; ++i)
        {
            ctx->vu0_vf[i] = _mm_loadu_ps(state.vf[i]);
        }
        for (uint32_t i = 0; i < 16u; ++i)
        {
            ctx->vi[i] = static_cast<uint16_t>(state.vi[i]);
        }

        ctx->vu0_acc = _mm_loadu_ps(state.acc);
        ctx->vu0_q = state.q;
        ctx->vu0_p = state.p;
        ctx->vu0_i = state.i;
        ctx->vu0_r = _mm_castsi128_ps(_mm_set1_epi32(static_cast<int32_t>(state.r)));
        ctx->vu0_mac_flags = state.mac;
        ctx->vu0_clip_flags = state.clip;
        ctx->vu0_clip_flags2 = state.clip;
        ctx->vu0_status = static_cast<uint16_t>(state.status);
        ctx->vu0_itop = state.itop;
        ctx->vu0_pc = state.pc;
        ctx->vu0_tpc = state.pc;
        ctx->vu0_vpu_stat = (ctx->vu0_vpu_stat & 0xFF00u) | (state.stoppedByD ? (1u << 1) : 0u) | (state.stoppedByT ? (1u << 2) : 0u);
        ctx->vu0_vpu_stat2 = 0;

        ctx->vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
        ctx->vi[0] = 0;
    }

    void raiseCop0Exception(R5900Context *ctx, uint32_t exceptionCode, bool tlbRefill = false)
    {
        if (ctx->in_delay_slot)
        {
            ctx->cop0_epc = ctx->branch_pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~COP0_CAUSE_EXCCODE_MASK) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK) |
                              COP0_CAUSE_BD;
        }
        else
        {
            ctx->cop0_epc = ctx->pc;
            ctx->cop0_cause = (ctx->cop0_cause & ~(COP0_CAUSE_EXCCODE_MASK | COP0_CAUSE_BD)) |
                              ((exceptionCode << 2) & COP0_CAUSE_EXCCODE_MASK);
        }

        ctx->cop0_status |= COP0_STATUS_EXL;
        ctx->pc = selectExceptionVector(ctx, tlbRefill);
        ctx->in_delay_slot = false;
    }

    std::filesystem::path normalizeAbsolutePath(const std::filesystem::path &path)
    {
        if (path.empty())
        {
            return {};
        }

#if defined(PLATFORM_VITA)
        const std::string generic = path.generic_string();
        const std::size_t colon = generic.find(':');
        if (colon != std::string::npos && colon != 0u)
        {
            const std::size_t slash = generic.find_first_of("/\\");
            if (slash == std::string::npos || colon < slash)
            {
                return path.lexically_normal();
            }
        }
#endif

        std::error_code ec;
        const std::filesystem::path absolute = std::filesystem::absolute(path, ec);
        if (ec)
        {
            return path.lexically_normal();
        }
        return absolute.lexically_normal();
    }

    PS2Runtime::IoPaths &runtimeIoPaths()
    {
        static PS2Runtime::IoPaths paths = []()
        {
            PS2Runtime::IoPaths defaults;
            std::error_code ec;
            const std::filesystem::path cwd = std::filesystem::current_path(ec);
            defaults.elfDirectory = ec ? std::filesystem::path(".") : cwd.lexically_normal();
            defaults.hostRoot = defaults.elfDirectory;
            defaults.cdRoot = defaults.elfDirectory;
            defaults.mcRoot = defaults.elfDirectory / "mc0";
            return defaults;
        }();

        return paths;
    }

    std::string readGuestPrintableString(const uint8_t *rdram, uint32_t addr, size_t maxLen)
    {
        std::string out;
        if (!rdram || maxLen == 0)
        {
            return out;
        }

        out.reserve(std::min<size_t>(maxLen, 64));
        for (size_t i = 0; i < maxLen; ++i)
        {
            const char ch = static_cast<char>(rdram[(addr + static_cast<uint32_t>(i)) & PS2_RAM_MASK]);
            if (ch == '\0')
            {
                break;
            }
            if (ch >= 0x20 && ch < 0x7F)
            {
                out.push_back(ch);
            }
            else
            {
                out.push_back('.');
            }
        }
        return out;
    }
}

static void UploadFrame(Texture2D &tex, PS2Runtime *rt, uint32_t &outWidth, uint32_t &outHeight)
{
    static uint64_t s_lastPresentationTick = std::numeric_limits<uint64_t>::max();
    static bool s_hasLatchedInitialFrame = false;
    static uint32_t s_lastDisplayFbp = std::numeric_limits<uint32_t>::max();
    static uint32_t s_lastSourceFbp = std::numeric_limits<uint32_t>::max();
    static bool s_lastPreferred = false;
    static uint32_t s_lastWidth = 0u;
    static uint32_t s_lastHeight = 0u;
    static uint64_t s_lastFrameSeq = 0u;
    static bool s_hasUploadedFrame = false;
    static std::vector<uint8_t> s_scratch;
    static std::vector<uint8_t> s_uploadBuffer(DEFAULT_FB_SIZE, 0u);

    const uint64_t currentTick = rt->eeScheduler().currentVSyncTick();
    // [kimikiss-recomp] The EE VSync tick freezes once the game's frame loop
    // switches to sceGsSyncPath (it stopped at 601 in the SCF-load runs), so
    // gating the latch on a tick change froze the window on the boot frame even
    // though the GS kept receiving draw batches. Latch every presentation call.
    const bool needsLatch = true;
    (void)s_lastPresentationTick;
    if (needsLatch)
    {
        rt->gs().latchHostPresentationFrame();
        s_lastPresentationTick = currentTick;
        s_hasLatchedInitialFrame = true;
    }
    else if (s_hasUploadedFrame)
    {
        outWidth = (s_lastWidth != 0u) ? s_lastWidth : FB_WIDTH;
        outHeight = (s_lastHeight != 0u) ? s_lastHeight : DEFAULT_DISPLAY_HEIGHT;
        return;
    }

    s_scratch.clear();
    uint32_t width = 0u;
    uint32_t height = 0u;
    uint32_t displayFbp = 0u;
    uint32_t sourceFbp = 0u;
    uint64_t frameSeq = 0u;
    bool usedPreferredDisplaySource = false;
    if (!rt->gs().copyLatchedHostPresentationFrame(s_scratch,
                                                   width,
                                                   height,
                                                   &displayFbp,
                                                   &sourceFbp,
                                                   &usedPreferredDisplaySource,
                                                   &frameSeq))
    {
        Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, MAGENTA);
        UpdateTexture(tex, blank.data);
        UnloadImage(blank);
        outWidth = FB_WIDTH;
        outHeight = DEFAULT_DISPLAY_HEIGHT;
        s_lastWidth = outWidth;
        s_lastHeight = outHeight;
        s_lastFrameSeq = 0u;
        s_hasUploadedFrame = true;
        return;
    }

    const bool frameUnchanged = s_hasUploadedFrame &&
                                frameSeq != 0u &&
                                frameSeq == s_lastFrameSeq &&
                                width == s_lastWidth &&
                                height == s_lastHeight;

    PS2_IF_AGRESSIVE_LOGS({
        static uint32_t s_uploadDebugCount = 0u;
        if (s_uploadDebugCount < 128u ||
            displayFbp != s_lastDisplayFbp ||
            sourceFbp != s_lastSourceFbp ||
            usedPreferredDisplaySource != s_lastPreferred ||
            width != s_lastWidth ||
            height != s_lastHeight)
        {
            std::cout << "[frame:upload] idx=" << s_uploadDebugCount
                      << " tick=" << currentTick
                      << " displayFbp=" << displayFbp
                      << " sourceFbp=" << sourceFbp
                      << " size=" << width << "x" << height
                      << " preferred=" << static_cast<uint32_t>(usedPreferredDisplaySource ? 1u : 0u)
                      << std::endl;
        }
        ++s_uploadDebugCount;
    });
    s_lastDisplayFbp = displayFbp;
    s_lastSourceFbp = sourceFbp;
    s_lastPreferred = usedPreferredDisplaySource;
    s_lastWidth = width;
    s_lastHeight = height;
    s_lastFrameSeq = frameSeq;

    if (!frameUnchanged)
    {
        std::fill(s_uploadBuffer.begin(), s_uploadBuffer.end(), 0u);
        if (!s_scratch.empty() && width != 0u && height != 0u)
        {
            const uint32_t copyWidth = std::min<uint32_t>(width, FB_WIDTH);
            const uint32_t copyHeight = std::min<uint32_t>(height, FB_HEIGHT);
            const size_t srcRowBytes = static_cast<size_t>(width) * 4u;
            const size_t dstRowBytes = static_cast<size_t>(FB_WIDTH) * 4u;
            const size_t copyRowBytes = static_cast<size_t>(copyWidth) * 4u;
            for (uint32_t y = 0; y < copyHeight; ++y)
            {
                const size_t srcOffset = static_cast<size_t>(y) * srcRowBytes;
                const size_t dstOffset = static_cast<size_t>(y) * dstRowBytes;
                if (srcOffset + copyRowBytes > s_scratch.size() ||
                    dstOffset + copyRowBytes > s_uploadBuffer.size())
                {
                    break;
                }
                std::memcpy(s_uploadBuffer.data() + dstOffset, s_scratch.data() + srcOffset, copyRowBytes);
            }
        }

        UpdateTexture(tex, s_uploadBuffer.data());
    }

    // [kimikiss-recomp] Opt-in periodic presented-frame dump:
    //   PS2X_DUMP_FRAME=frame.bmp  (writes frame.bmp.<vsyncTick>.bmp every
    //   500 vsync ticks, so the post-compile frames can be inspected)
    {
        static const char *dumpPath = std::getenv("PS2X_DUMP_FRAME");
        static uint64_t lastDumpTick = 0u;
        static uint64_t presentCalls = 0u;
        ++presentCalls;
        if (dumpPath != nullptr)
        {
            if ((presentCalls % 600u) == 0u)
            {
                std::fprintf(stderr, "[frame:state] call=%llu tick=%llu latch=%d w=%u h=%u scratch=%zu dfbp=0x%X sfbp=0x%X pref=%d\n",
                             static_cast<unsigned long long>(presentCalls),
                             static_cast<unsigned long long>(currentTick),
                             needsLatch ? 1 : 0, width, height, s_scratch.size(),
                             displayFbp, sourceFbp, usedPreferredDisplaySource ? 1 : 0);
            }
        }
        if (dumpPath != nullptr && presentCalls >= 1u && presentCalls - lastDumpTick >= 600u &&
            width != 0u && height != 0u && width <= FB_WIDTH && height <= FB_HEIGHT)
        {
            char dumpName[512];
            std::snprintf(dumpName, sizeof(dumpName), "%s.%llu.bmp", dumpPath,
                          static_cast<unsigned long long>(presentCalls));
            if (FILE *file = std::fopen(dumpName, "wb"))
            {
                const uint32_t rowBytes = (width * 3u + 3u) & ~3u;
                const uint32_t pixelBytes = rowBytes * height;
                const uint32_t fileSize = 54u + pixelBytes;
                uint8_t header[54] = {};
                header[0] = 'B';
                header[1] = 'M';
                std::memcpy(header + 2, &fileSize, 4);
                const uint32_t dataOffset = 54u;
                std::memcpy(header + 10, &dataOffset, 4);
                const uint32_t dibSize = 40u;
                std::memcpy(header + 14, &dibSize, 4);
                std::memcpy(header + 18, &width, 4);
                std::memcpy(header + 22, &height, 4);
                const uint16_t planes = 1u;
                std::memcpy(header + 26, &planes, 2);
                const uint16_t bpp = 24u;
                std::memcpy(header + 28, &bpp, 2);
                std::memcpy(header + 34, &pixelBytes, 4);
                std::fwrite(header, 1, sizeof(header), file);
                std::vector<uint8_t> row(rowBytes, 0u);
                for (uint32_t y = 0; y < height; ++y)
                {
                    // [kimikiss-recomp] Positive-height BMP rows are stored bottom-up.
                    const uint8_t *src = s_uploadBuffer.data() + static_cast<size_t>(height - 1u - y) * FB_WIDTH * 4u;
                    for (uint32_t x = 0; x < width; ++x)
                    {
                        row[x * 3u + 0u] = src[x * 4u + 2u];
                        row[x * 3u + 1u] = src[x * 4u + 1u];
                        row[x * 3u + 2u] = src[x * 4u + 0u];
                    }
                    std::fwrite(row.data(), 1, rowBytes, file);
                }
                std::fclose(file);
                std::fprintf(stderr, "[frame:dump] wrote %s (%ux%u) at call=%llu tick=%llu\n",
                             dumpName, width, height,
                             static_cast<unsigned long long>(presentCalls),
                             static_cast<unsigned long long>(currentTick));
                lastDumpTick = presentCalls;
            }
        }
    }

    outWidth = width;
    outHeight = height;
    s_hasUploadedFrame = true;
}

PS2Runtime::PS2Runtime()
{
    m_iopHost = std::make_unique<PS2IopHostAdapter>(*this);
    m_iopSubsystem = std::make_unique<ps2x::iop::IopSubsystem>(*m_iopHost);

    m_eeScheduler = std::make_unique<EeScheduler>(*this);

    // Assign rather than memset: R5900Context's constructor zeroes itself and
    // then applies the COP0 reset values, which a memset here would discard.
    m_cpuContext = R5900Context{};

    // R0 is always zero in MIPS
    m_cpuContext.r[0] = _mm_set1_epi32(0);
    m_cpuContext.vu0_vf[0] = _mm_set_ps(1.0f, 0.0f, 0.0f, 0.0f);
    m_cpuContext.vu0_q = 1.0f;
    m_cpuContext.vu0_r = _mm_castsi128_ps(_mm_set1_epi32(0x3F800000));

    // Stack pointer (SP) and global pointer (GP) will be set by the loaded ELF

    m_loadedModules.clear();
    m_guestHeapBlocks.clear();
    m_guestHeapBase = kGuestHeapDefaultBase;
    m_guestHeapEnd = kGuestHeapDefaultBase;
    m_guestHeapLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    m_guestHeapSuggestedBase = kGuestHeapDefaultBase;
    m_guestHeapConfigured = false;
    m_asyncCallbackStackFloor = kAsyncCallbackStackFloor;
    m_asyncCallbackStackTop = PS2_RAM_SIZE;
}

void PS2Runtime::setDebugUiCallbacks(DebugUiCallback initCallback,
                                     DebugUiCallback drawCallback,
                                     DebugUiCallback shutdownCallback,
                                     void *userData)
{
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    m_debugUiInitCallback = initCallback;
    m_debugUiDrawCallback = drawCallback;
    m_debugUiShutdownCallback = shutdownCallback;
    m_debugUiUserData = userData;
}

void PS2Runtime::setFullscreenMode(GSFullscreenMode mode)
{
    if (m_fullscreenMode == mode)
        return;
    const bool wasFullscreen = m_isFullscreen;
    if (wasFullscreen)
        toggleFullscreen();
    m_fullscreenMode = mode;
    if (wasFullscreen)
        toggleFullscreen();
}

bool PS2Runtime::saveHostConfig()
{
    // Snapshot live display, presentation, audio, and controller state into m_hostConfig.
#if defined(PS2X_ENABLE_VULKAN) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    if (m_useVulkanSwapchain && m_glfwWindow != nullptr && !m_isFullscreen)
    {
        int curW = 0, curH = 0;
        glfwGetWindowSize(static_cast<GLFWwindow *>(m_glfwWindow), &curW, &curH);
        if (curW >= 320 && curH >= 240)
        {
            m_windowedWidth = curW;
            m_windowedHeight = curH;
        }
    }
#endif
    m_hostConfig.windowWidth = std::clamp(m_windowedWidth, 320, 7680);
    m_hostConfig.windowHeight = std::clamp(m_windowedHeight, 240, 4320);
    m_hostConfig.fullscreen = m_isFullscreen;
    m_hostConfig.fullscreenMode = m_fullscreenMode;

    const GSPresentOptions opts = m_gs.getPresentOptions();
    m_hostConfig.aspectMode = opts.scaleMode;
    m_hostConfig.cropBiasY = opts.cropBiasY;
    m_hostConfig.internalScale = opts.internalScale;
    m_hostConfig.filterMode = opts.filterMode;
    m_hostConfig.anime4kMode = opts.anime4kMode;
    m_hostConfig.scanlineIntensity = opts.scanlineIntensity;
    m_hostConfig.vsync = opts.vsync;

    m_hostConfig.masterVolume = m_hostAudio.masterVolume();
    m_hostConfig.muteAudio = m_hostAudio.isMuted();
    m_hostConfig.pad = m_padBackend.config();

    if (m_hostConfigPath.empty())
        m_hostConfigPath = PS2HostConfig::defaultConfigPath();

    const bool ok = m_hostConfig.saveToFile(m_hostConfigPath);
    if (ok)
    {
        m_hostConfigDirty = false;
        std::fprintf(stderr, "[config] saved %s\n", m_hostConfigPath.string().c_str());
    }
    return ok;
}

void PS2Runtime::resetHostConfigDefaults()
{
    const std::string keepIso = m_hostConfig.isoPath;
    const std::string keepSave = m_hostConfig.saveDir;
    const std::string keepModDir = m_hostConfig.modDir;
    m_hostConfig = PS2HostConfig{};
    m_hostConfig.isoPath = keepIso;
    m_hostConfig.saveDir = keepSave;
    m_hostConfig.modDir = keepModDir;

    if (m_isFullscreen)
        toggleFullscreen();
    setFullscreenMode(m_hostConfig.fullscreenMode);
    setWindowResolution(m_hostConfig.windowWidth, m_hostConfig.windowHeight);

    GSPresentOptions opts{};
    opts.scaleMode = m_hostConfig.aspectMode;
    opts.cropBiasY = m_hostConfig.cropBiasY;
    opts.internalScale = m_hostConfig.internalScale;
    opts.filterMode = m_hostConfig.filterMode;
    opts.anime4kMode = m_hostConfig.anime4kMode;
    opts.linearFilter = (opts.filterMode != GSPresentFilterMode::Nearest);
    opts.scanlineIntensity = m_hostConfig.scanlineIntensity;
    opts.vsync = m_hostConfig.vsync;
    m_gs.setPresentOptions(opts);

    m_hostAudio.setMasterVolume(m_hostConfig.masterVolume);
    m_hostAudio.setMuted(m_hostConfig.muteAudio);
    m_hostAudio.setFocusMuted(false);
    m_padBackend.setConfig(m_hostConfig.pad);
    m_hostConfigDirty = true;
}

void PS2Runtime::setWindowResolution(int width, int height)
{
    width = std::clamp(width, 320, 7680);
    height = std::clamp(height, 240, 4320);
#if defined(PS2X_ENABLE_VULKAN) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    if (m_useVulkanSwapchain && m_glfwWindow != nullptr)
    {
        GLFWwindow *win = static_cast<GLFWwindow *>(m_glfwWindow);
        if (m_isFullscreen)
            toggleFullscreen();
        m_windowedWidth = width;
        m_windowedHeight = height;
        glfwSetWindowSize(win, width, height);

        // Center on the monitor workarea when resizing via preset so the window stays visible.
        int wx = 0, wy = 0;
        glfwGetWindowPos(win, &wx, &wy);
        GLFWmonitor *monitor = glfwGetPrimaryMonitor();
        int monitorCount = 0;
        GLFWmonitor **monitors = glfwGetMonitors(&monitorCount);
        if (monitors != nullptr && monitorCount > 0)
        {
            const int cx = wx + width / 2;
            const int cy = wy + height / 2;
            for (int i = 0; i < monitorCount; ++i)
            {
                int mx = 0, my = 0;
                glfwGetMonitorPos(monitors[i], &mx, &my);
                const GLFWvidmode *mode = glfwGetVideoMode(monitors[i]);
                if (mode && cx >= mx && cx < mx + mode->width && cy >= my && cy < my + mode->height)
                {
                    monitor = monitors[i];
                    break;
                }
            }
        }
        if (monitor != nullptr)
        {
            int ax = 0, ay = 0, aw = 0, ah = 0;
            glfwGetMonitorWorkarea(monitor, &ax, &ay, &aw, &ah);
            if (aw > 0 && ah > 0)
            {
                const int nx = ax + std::max(0, (aw - width) / 2);
                const int ny = ay + std::max(0, (ah - height) / 2);
                glfwSetWindowPos(win, nx, ny);
                m_windowedPosX = nx;
                m_windowedPosY = ny;
            }
        }
        return;
    }
#endif
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    if (IsWindowReady())
    {
        if (m_isFullscreen)
            toggleFullscreen();
        m_windowedWidth = width;
        m_windowedHeight = height;
        SetWindowSize(width, height);
    }
#endif
}

void PS2Runtime::getWindowSize(int &outWidth, int &outHeight) const
{
#if defined(PS2X_ENABLE_VULKAN) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    if (m_useVulkanSwapchain && m_glfwWindow != nullptr)
    {
        glfwGetFramebufferSize(static_cast<GLFWwindow *>(m_glfwWindow), &outWidth, &outHeight);
        return;
    }
#endif
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    if (IsWindowReady())
    {
        outWidth = GetScreenWidth();
        outHeight = GetScreenHeight();
        return;
    }
#endif
    outWidth = m_windowedWidth;
    outHeight = m_windowedHeight;
}

// [kimikiss-recomp] Update base window title (both GLFW/Vulkan and raylib fallback).
void PS2Runtime::setWindowTitle(const std::string &title)
{
    g_baseWindowTitle = title.empty() ? "PS2 Game" : title;
#if defined(PS2X_ENABLE_VULKAN) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    if (m_useVulkanSwapchain && m_glfwWindow != nullptr)
    {
        glfwSetWindowTitle(static_cast<GLFWwindow *>(m_glfwWindow), g_baseWindowTitle.c_str());
        return;
    }
#endif
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    if (IsWindowReady())
    {
        SetWindowTitle(g_baseWindowTitle.c_str());
    }
#endif
}

// [kimikiss-recomp] Apply an RGBA8 window/taskbar icon (with premultiplied-alpha
// mip-downsampling for crisp Windows titlebar + taskbar icons on GLFW).
void PS2Runtime::setWindowIconRgba(int width, int height, const uint8_t *rgbaPixels)
{
    if (width <= 0 || height <= 0 || rgbaPixels == nullptr)
        return;

    auto downsampleRgba = [](const uint8_t *src, int srcW, int srcH, int dstW, int dstH) -> std::vector<uint8_t>
    {
        std::vector<uint8_t> dst(static_cast<size_t>(dstW) * static_cast<size_t>(dstH) * 4u, 0u);
        for (int dy = 0; dy < dstH; ++dy)
        {
            const float y0 = (static_cast<float>(dy) * static_cast<float>(srcH)) / static_cast<float>(dstH);
            const float y1 = (static_cast<float>(dy + 1) * static_cast<float>(srcH)) / static_cast<float>(dstH);
            const int iy0 = std::clamp(static_cast<int>(std::floor(y0)), 0, srcH - 1);
            const int iy1 = std::clamp(static_cast<int>(std::ceil(y1)), iy0 + 1, srcH);
            for (int dx = 0; dx < dstW; ++dx)
            {
                const float x0 = (static_cast<float>(dx) * static_cast<float>(srcW)) / static_cast<float>(dstW);
                const float x1 = (static_cast<float>(dx + 1) * static_cast<float>(srcW)) / static_cast<float>(dstW);
                const int ix0 = std::clamp(static_cast<int>(std::floor(x0)), 0, srcW - 1);
                const int ix1 = std::clamp(static_cast<int>(std::ceil(x1)), ix0 + 1, srcW);

                float sumR = 0.0f, sumG = 0.0f, sumB = 0.0f, sumA = 0.0f, totalW = 0.0f;
                for (int sy = iy0; sy < iy1; ++sy)
                {
                    const float wy = std::min(y1, static_cast<float>(sy + 1)) - std::max(y0, static_cast<float>(sy));
                    for (int sx = ix0; sx < ix1; ++sx)
                    {
                        const float wx = std::min(x1, static_cast<float>(sx + 1)) - std::max(x0, static_cast<float>(sx));
                        const float w = wx * wy;
                        const size_t idx = (static_cast<size_t>(sy) * static_cast<size_t>(srcW) + static_cast<size_t>(sx)) * 4u;
                        const float a = static_cast<float>(src[idx + 3u]) / 255.0f;
                        sumR += static_cast<float>(src[idx + 0u]) * a * w;
                        sumG += static_cast<float>(src[idx + 1u]) * a * w;
                        sumB += static_cast<float>(src[idx + 2u]) * a * w;
                        sumA += a * w;
                        totalW += w;
                    }
                }

                const size_t outIdx = (static_cast<size_t>(dy) * static_cast<size_t>(dstW) + static_cast<size_t>(dx)) * 4u;
                if (totalW > 0.0f && sumA > 1e-5f)
                {
                    dst[outIdx + 0u] = static_cast<uint8_t>(std::clamp(std::lround(sumR / sumA), 0l, 255l));
                    dst[outIdx + 1u] = static_cast<uint8_t>(std::clamp(std::lround(sumG / sumA), 0l, 255l));
                    dst[outIdx + 2u] = static_cast<uint8_t>(std::clamp(std::lround(sumB / sumA), 0l, 255l));
                    dst[outIdx + 3u] = static_cast<uint8_t>(std::clamp(std::lround((sumA / totalW) * 255.0f), 0l, 255l));
                }
            }
        }
        return dst;
    };

#if defined(PS2X_ENABLE_VULKAN) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    if (m_useVulkanSwapchain && m_glfwWindow != nullptr)
    {
        std::vector<uint8_t> base(rgbaPixels, rgbaPixels + static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
        std::vector<uint8_t> mip48 = downsampleRgba(base.data(), width, height, 48, 48);
        std::vector<uint8_t> mip32 = downsampleRgba(base.data(), width, height, 32, 32);
        std::vector<uint8_t> mip16 = downsampleRgba(base.data(), width, height, 16, 16);

        GLFWimage images[4]{};
        images[0] = { width, height, base.data() };
        images[1] = { 48, 48, mip48.data() };
        images[2] = { 32, 32, mip32.data() };
        images[3] = { 16, 16, mip16.data() };
        glfwSetWindowIcon(static_cast<GLFWwindow *>(m_glfwWindow), 4, images);
        return;
    }
#endif
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    if (IsWindowReady())
    {
        std::vector<uint8_t> copy(rgbaPixels, rgbaPixels + static_cast<size_t>(width) * static_cast<size_t>(height) * 4u);
        Image img{};
        img.data = copy.data();
        img.width = width;
        img.height = height;
        img.mipmaps = 1;
        img.format = PIXELFORMAT_UNCOMPRESSED_R8G8B8A8;
        SetWindowIcon(img);
    }
#endif
}

void PS2Runtime::toggleFullscreen()
{
#if defined(PS2X_ENABLE_VULKAN) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    if (m_useVulkanSwapchain && m_glfwWindow != nullptr)
    {
        GLFWwindow *win = static_cast<GLFWwindow *>(m_glfwWindow);
        if (!m_isFullscreen)
        {
            glfwGetWindowPos(win, &m_windowedPosX, &m_windowedPosY);
            glfwGetWindowSize(win, &m_windowedWidth, &m_windowedHeight);

            GLFWmonitor *monitor = glfwGetPrimaryMonitor();
            int monitorCount = 0;
            GLFWmonitor **monitors = glfwGetMonitors(&monitorCount);
            if (monitors != nullptr && monitorCount > 0)
            {
                const int cx = m_windowedPosX + m_windowedWidth / 2;
                const int cy = m_windowedPosY + m_windowedHeight / 2;
                for (int i = 0; i < monitorCount; ++i)
                {
                    int mx = 0, my = 0;
                    glfwGetMonitorPos(monitors[i], &mx, &my);
                    const GLFWvidmode *mode = glfwGetVideoMode(monitors[i]);
                    if (mode && cx >= mx && cx < mx + mode->width && cy >= my && cy < my + mode->height)
                    {
                        monitor = monitors[i];
                        break;
                    }
                }
            }

            if (monitor != nullptr)
            {
                if (const GLFWvidmode *mode = glfwGetVideoMode(monitor))
                {
                    if (m_fullscreenMode == GSFullscreenMode::Exclusive)
                    {
                        glfwSetWindowMonitor(win, monitor, 0, 0, mode->width, mode->height, mode->refreshRate);
                        m_fullscreenWasExclusive = true;
                    }
                    else
                    {
                        int mx = 0, my = 0;
                        glfwGetMonitorPos(monitor, &mx, &my);
                        glfwSetWindowAttrib(win, GLFW_DECORATED, GLFW_FALSE);
                        glfwSetWindowPos(win, mx, my);
                        glfwSetWindowSize(win, mode->width, mode->height);
                        m_fullscreenWasExclusive = false;
                    }
                    m_isFullscreen = true;
                }
            }
        }
        else
        {
            const int restoreW = std::max(320, m_windowedWidth);
            const int restoreH = std::max(240, m_windowedHeight);
            if (m_fullscreenWasExclusive)
            {
                glfwSetWindowMonitor(win, nullptr,
                                     m_windowedPosX, m_windowedPosY,
                                     restoreW, restoreH, 0);
            }
            else
            {
                glfwSetWindowAttrib(win, GLFW_DECORATED, GLFW_TRUE);
                glfwSetWindowPos(win, m_windowedPosX, m_windowedPosY);
                glfwSetWindowSize(win, restoreW, restoreH);
            }
            m_isFullscreen = false;
            m_fullscreenWasExclusive = false;
        }
        return;
    }
#endif
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
    if (IsWindowReady())
    {
        ToggleBorderlessWindowed();
        m_isFullscreen = IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE);
    }
#endif
}

PS2Runtime::~PS2Runtime()
{
    try
    {
        requestStop();
        m_padBackend.shutdown(); // [kimikiss-recomp] Stop XInput vibration motors cleanly
        if (m_hostConfigDirty)
            (void)saveHostConfig();
        m_iopSubsystem.reset();
        m_iopHost.reset();
        m_hostAudio.shutdown(); // [kimikiss-recomp] Stop stream before CloseAudioDevice
#if defined(PLATFORM_VITA)
        m_audioBackend.stopAll();
        m_audioBackend.setAudioReady(false);
#else
        if (IsAudioDeviceReady())
        {
            CloseAudioDevice();
            m_audioBackend.setAudioReady(false);
        }
#endif
        m_gs.waitBackendIdle();
        if (m_debugUiInitialized && m_debugUiShutdownCallback)
        {
            m_debugUiShutdownCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = false;
        }

#if defined(PS2X_ENABLE_VULKAN) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
        m_gs.shutdownHostPresentation();
        if (m_glfwWindow != nullptr)
        {
            glfwDestroyWindow(static_cast<GLFWwindow *>(m_glfwWindow));
            m_glfwWindow = nullptr;
        }
        if (m_glfwInitialized)
        {
            glfwTerminate();
            m_glfwInitialized = false;
        }
        m_useVulkanSwapchain = false;
#endif

        if (IsWindowReady())
        {
            CloseWindow();
        }

        m_loadedModules.clear();
    }
    catch (const std::exception &e)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "[~PS2Runtime] cleanup exception: unknown" << std::endl;
    }
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModule(std::string_view path, const void *arguments, uint32_t argumentSize)
{
    if (m_eeScheduler)
        m_eeScheduler->flushPendingCyclesIfExecutor();
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModule(path, arguments, argumentSize);
}

ps2x::iop::ModuleLoadResult PS2Runtime::loadIopModuleBuffer(uint32_t guestAddress, const void *arguments, uint32_t argumentSize)
{
    if (m_eeScheduler)
        m_eeScheduler->flushPendingCyclesIfExecutor();
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->loadModuleBuffer(guestAddress, arguments, argumentSize);
}

bool PS2Runtime::stopIopModule(int32_t moduleId, int32_t *result)
{
    if (m_eeScheduler)
        m_eeScheduler->flushPendingCyclesIfExecutor();
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->stopModule(moduleId, result);
}

ps2x::iop::RpcAbi PS2Runtime::selectIopRpcAbi(const ps2x::iop::RpcAbiRequest &request) const
{
    return m_iopSubsystem->selectRpcAbi(request);
}

bool PS2Runtime::canBindIopRpc(uint32_t sid) const noexcept
{
    if (m_eeScheduler)
        m_eeScheduler->flushPendingCyclesIfExecutor();
    return m_iopSubsystem->canBindRpc(sid);
}

ps2x::iop::RpcResult PS2Runtime::handleIopRpc(uint8_t *rdram, R5900Context *ctx, ps2x::iop::RpcRequest request)
{
    if (m_eeScheduler)
        m_eeScheduler->flushPendingCyclesIfExecutor();
    auto scope = m_iopHost->enterCall(ctx, rdram);
    request.callToken = scope.token();
    return m_iopSubsystem->handleRpc(request);
}

bool PS2Runtime::submitIopSifCommand(uint32_t commandId,
                                     const uint8_t *packet,
                                     uint32_t packetSize,
                                     const uint8_t *extra,
                                     uint32_t extraSize,
                                     uint32_t extraDestination)
{
    if (!m_iopSubsystem)
    {
        return false;
    }

    if (m_eeScheduler)
        m_eeScheduler->flushPendingCyclesIfExecutor();
    auto scope = m_iopHost->enterCall(nullptr, m_memory.getRDRAM());
    return m_iopSubsystem->handleSifCommand(commandId,
                                            packet,
                                            packetSize,
                                            extra,
                                            extraSize,
                                            extraDestination);
}

void PS2Runtime::notifyIopSifTransfer(uint8_t *rdram, const ps2x::iop::SifTransfer &transfer)
{
    if (m_eeScheduler)
        m_eeScheduler->flushPendingCyclesIfExecutor();
    auto scope = m_iopHost->enterCall(nullptr, rdram);
    m_iopSubsystem->onSifTransfer(transfer);
}

void PS2Runtime::advanceIopEeCycles(uint64_t eeCycles) noexcept
{
    m_iopSubsystem->runEeCycles(eeCycles);
}

void PS2Runtime::resetIop()
{
    if (m_eeScheduler)
        m_eeScheduler->clearPendingCyclesIfExecutor();
    m_iopSubsystem->reset();
    // Re-install anything a game needs after every IOP reset (for example the
    // drivers embedded in the game's IOPRP image, which the runtime HLE does
    // not provide).
    for (const auto &callback : m_iopResetCallbacks)
        callback();
}

void PS2Runtime::addIopResetCallback(std::function<void()> callback)
{
    if (callback)
        m_iopResetCallbacks.push_back(std::move(callback));
}

ps2x::iop::DebugSnapshot PS2Runtime::iopDebugSnapshot() const
{
    return m_iopSubsystem->debugSnapshot();
}

uint32_t PS2Runtime::allocateIopMemory(uint32_t size, uint32_t alignment)
{
    if (m_eeScheduler)
        m_eeScheduler->flushPendingCyclesIfExecutor();
    const uint32_t result = m_iopSubsystem ? m_iopSubsystem->allocateMemory(size, alignment) : 0u;
    static const bool trace = std::getenv("PS2X_TRACE_IOP_HEAP") != nullptr;
    if (trace)
    {
        std::fprintf(stderr, "[iop-heap] alloc size=0x%X align=%u -> 0x%08X%s\n",
                     size, alignment, result, result == 0u ? " FAILED" : "");
    }
    return result;
}

bool PS2Runtime::freeIopMemory(uint32_t address)
{
    if (m_eeScheduler)
        m_eeScheduler->flushPendingCyclesIfExecutor();
    static const bool trace = std::getenv("PS2X_TRACE_IOP_HEAP") != nullptr;
    if (trace)
        std::fprintf(stderr, "[iop-heap] free 0x%08X\n", address);
    return m_iopSubsystem && m_iopSubsystem->freeMemory(address);
}

bool PS2Runtime::readIopMemory(uint32_t address, void *destination, size_t size) const
{
    if (m_eeScheduler)
        m_eeScheduler->flushPendingCyclesIfExecutor();
    return m_iopSubsystem && m_iopSubsystem->readMemory(address, destination, size);
}

bool PS2Runtime::writeIopMemory(uint32_t address, const void *source, size_t size)
{
    if (m_eeScheduler)
        m_eeScheduler->flushPendingCyclesIfExecutor();
    return m_iopSubsystem && m_iopSubsystem->writeMemory(address, source, size);
}

bool PS2Runtime::zeroIopMemory(uint32_t address, size_t size)
{
    if (m_eeScheduler)
        m_eeScheduler->flushPendingCyclesIfExecutor();
    return m_iopSubsystem && m_iopSubsystem->zeroMemory(address, size);
}

bool PS2Runtime::isIopMemoryRange(uint32_t address, size_t size) const
{
    return m_iopSubsystem && m_iopSubsystem->isMemoryRange(address, size);
}

bool PS2Runtime::syncCoreSubsystems()
{
    uint8_t *const rdram = m_memory.getRDRAM();
    uint8_t *const gsVram = m_memory.getGSVRAM();
    if (!rdram || !gsVram)
    {
        return false;
    }

    if (m_boundRdram == rdram && m_boundGSVram == gsVram)
    {
        return true;
    }

    m_gs.init(gsVram, static_cast<uint32_t>(PS2_GS_VRAM_SIZE), &m_memory.gs());
    m_gifArbiter.setProcessPacketFn([this](const uint8_t *data, uint32_t size)
                                    { m_gs.processGIFPacket(data, size); });
    m_memory.setGifArbiter(&m_gifArbiter);
    m_memory.setVu1MscalCallback([this](uint32_t startPC, uint32_t top, uint32_t itop)
                                 {
                                     R5900Context *cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                     if (!cpuContext)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     m_vu1.state().dBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
                                     m_vu1.execute(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                   m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                   m_gs, &m_memory, startPC, top, itop, 65536);
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1.state().stoppedByT ? 0x0400u : 0u); });
    m_memory.setVu1MscntCallback([this](uint32_t top, uint32_t itop)
                                 {
                                     R5900Context *cpuContext = m_eeScheduler ? m_eeScheduler->currentContext() : nullptr;
                                     if (!cpuContext)
                                     {
                                         cpuContext = &m_cpuContext;
                                     }
                                     m_vu1.state().dBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 10)) != 0u;
                                     m_vu1.state().tBitEnabled =
                                         (cpuContext->vu0_fbrst & (1u << 11)) != 0u;
                                     m_vu1.resume(m_memory.getVU1Code(), PS2_VU1_CODE_SIZE,
                                                  m_memory.getVU1Data(), PS2_VU1_DATA_SIZE,
                                                  m_gs, &m_memory, top, itop, 65536);
                                     cpuContext->vu0_vpu_stat =
                                         (cpuContext->vu0_vpu_stat & ~0x0600u) |
                                         (m_vu1.state().stoppedByD ? 0x0200u : 0u) |
                                         (m_vu1.state().stoppedByT ? 0x0400u : 0u); });
    resetIop();
    m_vu0.reset();
    m_vu1.reset();

    m_boundRdram = rdram;
    m_boundGSVram = gsVram;
    return true;
}

bool PS2Runtime::initialize(const char *title)
{
    try
    {
        g_baseWindowTitle = (title != nullptr && title[0] != '\0') ? title : "PS2 Game";
        if (!m_memory.initialize())
        {
            std::cerr << "Failed to initialize PS2 memory" << std::endl;
            return false;
        }

        // [kimikiss-recomp] Load persistent host settings (kimikiss.ini) and apply
        // explicit PS2X_* environment overrides on top (env vars always win for the session).
        m_hostConfigPath = PS2HostConfig::defaultConfigPath();
        m_hostConfig = PS2HostConfig{};
        if (m_hostConfig.loadFromFile(m_hostConfigPath))
        {
            std::fprintf(stderr, "[config] loaded %s\n", m_hostConfigPath.string().c_str());
        }
        m_hostConfig.applyEnvironmentOverrides();
        m_hostConfigDirty = false;

        const int initialWinW = std::clamp(m_hostConfig.windowWidth, 320, 7680);
        const int initialWinH = std::clamp(m_hostConfig.windowHeight, 240, 4320);
        const bool startFullscreen = m_hostConfig.fullscreen;
        m_fullscreenMode = m_hostConfig.fullscreenMode;

        // Apply controller & audio settings before presentation/audio start.
        m_padBackend.setConfig(m_hostConfig.pad);
        m_hostAudio.setMasterVolume(m_hostConfig.masterVolume);
        m_hostAudio.setMuted(m_hostConfig.muteAudio);

#if defined(PS2X_ENABLE_VULKAN) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
        // [kimikiss-recomp] Direct GLFW + Vulkan swapchain desktop host window.
        // Created before syncCoreSubsystems() so GSVulkanBackend can attach
        // VkSurfaceKHR + VkSwapchainKHR directly to the GLFW window.
        const char *gsOverride = std::getenv("PS2X_GS");
        const bool forceCpu = gsOverride != nullptr && std::strcmp(gsOverride, "cpu") == 0;
        if (!forceCpu)
        {
            if (glfwInit() == GLFW_TRUE)
            {
                m_glfwInitialized = true;
                glfwWindowHint(GLFW_CLIENT_API, GLFW_NO_API);
                glfwWindowHint(GLFW_RESIZABLE, GLFW_TRUE);
                GLFWwindow *win = glfwCreateWindow(initialWinW, initialWinH, title, nullptr, nullptr);
                if (win != nullptr)
                {
                    m_glfwWindow = static_cast<void *>(win);
                    m_windowedWidth = initialWinW;
                    m_windowedHeight = initialWinH;
                    // [kimikiss-recomp] Install scroll callback before ImGui_ImplGlfw_Init
                    // so ImGui automatically chains it for optional VN mouse wheel support.
                    glfwSetWindowUserPointer(win, this);
                    glfwSetScrollCallback(win, [](GLFWwindow *w, double /*xoff*/, double yoff)
                    {
                        if (auto *rt = static_cast<PS2Runtime *>(glfwGetWindowUserPointer(w)))
                            rt->padBackend().addMouseScrollDelta(yoff);
                    });
                    m_gs.setHostWindow(m_glfwWindow);
                }
                else
                {
                    glfwTerminate();
                    m_glfwInitialized = false;
                }
            }
        }
#endif

        if (!syncCoreSubsystems())
        {
            std::cerr << "Failed to bind runtime core subsystems" << std::endl;
            return false;
        }

        // [kimikiss-recomp] Apply merged config + env presentation options to GS backend.
        {
            GSPresentOptions initOpts = m_gs.getPresentOptions();
            initOpts.scaleMode = m_hostConfig.aspectMode;
            initOpts.cropBiasY = m_hostConfig.cropBiasY;
            initOpts.internalScale = m_hostConfig.internalScale;
            initOpts.filterMode = m_hostConfig.filterMode;
            initOpts.anime4kMode = m_hostConfig.anime4kMode;
            initOpts.linearFilter = (initOpts.filterMode != GSPresentFilterMode::Nearest);
            initOpts.scanlineIntensity = m_hostConfig.scanlineIntensity;
            initOpts.vsync = m_hostConfig.vsync;
            m_gs.setPresentOptions(initOpts);
        }

#if defined(PLATFORM_VITA)
        InitWindow(HOST_WINDOW_WIDTH, HOST_WINDOW_HEIGHT, title); // raylib vita does not support audio
        m_hostAudio.initialize(false); // [kimikiss-recomp]
        SetTargetFPS(60);
#else
#if defined(PS2X_ENABLE_VULKAN) && !defined(__ANDROID__)
        m_useVulkanSwapchain = (m_glfwWindow != nullptr && m_gs.hasDirectSwapchain());
        if (m_useVulkanSwapchain)
        {
            if (startFullscreen)
                toggleFullscreen();
            InitAudioDevice();
            const bool audioReady = IsAudioDeviceReady();
            m_audioBackend.setAudioReady(audioReady);
            m_hostAudio.initialize(audioReady); // [kimikiss-recomp]
        }
        else
        {
            if (m_glfwWindow != nullptr)
            {
                m_gs.shutdownHostPresentation();
                glfwDestroyWindow(static_cast<GLFWwindow *>(m_glfwWindow));
                m_glfwWindow = nullptr;
            }
            if (m_glfwInitialized)
            {
                glfwTerminate();
                m_glfwInitialized = false;
            }
#endif
            SetConfigFlags(FLAG_WINDOW_RESIZABLE | FLAG_VSYNC_HINT);
            InitWindow(initialWinW, initialWinH, title);
            m_windowedWidth = initialWinW;
            m_windowedHeight = initialWinH;
            SetExitKey(KEY_NULL); // [kimikiss-recomp] Keep Escape mapped to PS2 Cross (Cancel)
            if (startFullscreen)
                toggleFullscreen();
            InitAudioDevice();
            const bool audioReady = IsAudioDeviceReady();
            m_audioBackend.setAudioReady(audioReady);
            m_hostAudio.initialize(audioReady); // [kimikiss-recomp]
            SetTargetFPS(60);
#if defined(PS2X_ENABLE_VULKAN) && !defined(__ANDROID__)
        }
#endif
#endif
        if (m_debugUiInitCallback)
        {
            m_debugUiInitCallback(*this, m_debugUiUserData);
            m_debugUiInitialized = true;
        }

        return true;
    }
    catch (const std::exception &e)
    {
        std::cerr << "Failed to initialize PS2 runtime: " << e.what() << std::endl;
    }
    catch (...)
    {
        std::cerr << "Failed to initialize PS2 runtime: unknown exception" << std::endl;
    }

    return false;
}

bool PS2Runtime::loadELF(const std::string &elfPath)
{
    configureIoPathsFromElf(elfPath);

    std::ifstream file(elfPath, std::ios::binary);
    if (!file)
    {
        std::cerr << "Failed to open ELF file: " << elfPath << std::endl;
        return false;
    }

    file.seekg(0, std::ios::end);
    const std::streamoff fileSize = file.tellg();
    if (fileSize < static_cast<std::streamoff>(sizeof(ElfHeader)))
    {
        std::cerr << "ELF file is too small: " << elfPath << std::endl;
        return false;
    }
    file.seekg(0, std::ios::beg);

    ElfHeader header{};
    if (!file.read(reinterpret_cast<char *>(&header), sizeof(header)))
    {
        std::cerr << "Failed to read ELF header from: " << elfPath << std::endl;
        return false;
    }

    if (header.magic != ELF_MAGIC)
    {
        std::cerr << "Invalid ELF magic number" << std::endl;
        return false;
    }

    if (header.elf_class != 1u || header.endianness != 1u)
    {
        std::cerr << "Unsupported ELF format (expected 32-bit little-endian)." << std::endl;
        return false;
    }

    if (header.machine != EM_MIPS || header.type != ET_EXEC)
    {
        std::cerr << "Not a MIPS executable ELF file" << std::endl;
        return false;
    }

    if (header.phnum != 0u && header.phentsize < sizeof(ProgramHeader))
    {
        std::cerr << "Unsupported ELF program-header entry size: " << header.phentsize << std::endl;
        return false;
    }

    const uint64_t programHeaderTableEnd =
        static_cast<uint64_t>(header.phoff) +
        static_cast<uint64_t>(header.phnum) * static_cast<uint64_t>(header.phentsize);
    if (programHeaderTableEnd > static_cast<uint64_t>(fileSize))
    {
        std::cerr << "ELF program-header table is out of range." << std::endl;
        return false;
    }

    m_cpuContext.pc = header.entry;
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);

    uint32_t maxLoadedRdramEnd = kGuestHeapDefaultBase;
    uint32_t moduleBase = std::numeric_limits<uint32_t>::max();
    uint32_t moduleEnd = 0u;
    bool loadedAnySegment = false;

    for (uint16_t i = 0; i < header.phnum; i++)
    {
        const uint64_t phOffset =
            static_cast<uint64_t>(header.phoff) +
            static_cast<uint64_t>(i) * static_cast<uint64_t>(header.phentsize);
        if (phOffset + sizeof(ProgramHeader) > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF program header " << i << " is out of range." << std::endl;
            return false;
        }

        ProgramHeader ph{};
        file.seekg(static_cast<std::streamoff>(phOffset), std::ios::beg);
        if (!file.read(reinterpret_cast<char *>(&ph), sizeof(ph)))
        {
            std::cerr << "Failed to read ELF program header " << i << std::endl;
            return false;
        }

        if (ph.type != PT_LOAD || ph.memsz == 0u)
        {
            continue;
        }

        if (ph.filesz > ph.memsz)
        {
            std::cerr << "ELF segment " << i << " has filesz > memsz." << std::endl;
            return false;
        }

        const uint64_t segmentFileEnd = static_cast<uint64_t>(ph.offset) + static_cast<uint64_t>(ph.filesz);
        if (segmentFileEnd > static_cast<uint64_t>(fileSize))
        {
            std::cerr << "ELF segment " << i << " exceeds file bounds." << std::endl;
            return false;
        }

        const bool scratch =
            ph.vaddr >= PS2_SCRATCHPAD_BASE &&
            ph.vaddr < (PS2_SCRATCHPAD_BASE + PS2_SCRATCHPAD_SIZE);

        uint32_t physAddr = 0u;
        try
        {
            physAddr = m_memory.translateAddress(ph.vaddr);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Failed to translate ELF segment " << i
                      << " virtual address 0x" << std::hex << ph.vaddr
                      << std::dec << ": " << e.what() << std::endl;
            return false;
        }
        const uint64_t regionSize = scratch ? static_cast<uint64_t>(PS2_SCRATCHPAD_SIZE)
                                            : static_cast<uint64_t>(PS2_RAM_SIZE);
        const uint64_t segmentMemEnd = static_cast<uint64_t>(physAddr) + static_cast<uint64_t>(ph.memsz);
        if (segmentMemEnd > regionSize)
        {
            std::cerr << "ELF segment " << i << " exceeds "
                      << (scratch ? "scratchpad" : "RDRAM")
                      << " bounds (vaddr=0x" << std::hex << ph.vaddr
                      << " memsz=0x" << ph.memsz << std::dec << ")." << std::endl;
            return false;
        }

        uint8_t *destBase = scratch ? m_memory.getScratchpad() : m_memory.getRDRAM();
        if (!destBase)
        {
            std::cerr << "ELF segment " << i << " has no destination memory backing." << std::endl;
            return false;
        }

        uint8_t *dest = destBase + physAddr;
        if (ph.filesz > 0u)
        {
            file.seekg(static_cast<std::streamoff>(ph.offset), std::ios::beg);
            if (!file.read(reinterpret_cast<char *>(dest), ph.filesz))
            {
                std::cerr << "Failed to read ELF segment " << i << " payload." << std::endl;
                return false;
            }
        }

        if (ph.memsz > ph.filesz)
        {
            std::memset(dest + ph.filesz, 0, ph.memsz - ph.filesz);
        }

        RUNTIME_LOG("Loading segment: 0x" << std::hex << ph.vaddr
                                          << " - 0x" << (static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz))
                                          << " (filesz: 0x" << ph.filesz
                                          << ", memsz: 0x" << ph.memsz << ")"
                                          << std::dec << std::endl);

        if (!scratch)
        {
            maxLoadedRdramEnd = std::max(maxLoadedRdramEnd, static_cast<uint32_t>(segmentMemEnd));
        }

        if (ph.flags & 0x1u) // PF_X
        {
            const uint64_t execEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.filesz);
            if (execEnd <= std::numeric_limits<uint32_t>::max())
            {
                m_memory.registerCodeRegion(ph.vaddr, static_cast<uint32_t>(execEnd));
            }
        }

        loadedAnySegment = true;
        moduleBase = std::min(moduleBase, ph.vaddr);
        const uint64_t segmentVirtualEnd = static_cast<uint64_t>(ph.vaddr) + static_cast<uint64_t>(ph.memsz);
        const uint32_t clampedVirtualEnd =
            (segmentVirtualEnd > std::numeric_limits<uint32_t>::max())
                ? std::numeric_limits<uint32_t>::max()
                : static_cast<uint32_t>(segmentVirtualEnd);
        moduleEnd = std::max(moduleEnd, clampedVirtualEnd);
    }

    if (!loadedAnySegment)
    {
        std::cerr << "ELF contains no loadable PT_LOAD segments." << std::endl;
        return false;
    }

    if (maxLoadedRdramEnd > PS2_RAM_SIZE)
    {
        maxLoadedRdramEnd = PS2_RAM_SIZE;
    }

    const uint32_t paddedEnd = (maxLoadedRdramEnd > (PS2_RAM_SIZE - kGuestHeapSafetyPad))
                                   ? PS2_RAM_SIZE
                                   : (maxLoadedRdramEnd + kGuestHeapSafetyPad);
    const uint32_t suggestedHeapBase = alignGuestHeapValue(paddedEnd, kGuestHeapDefaultAlignment);
    {
        std::lock_guard<std::mutex> lock(m_guestHeapMutex);
        if (!m_guestHeapConfigured)
        {
            const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
            m_guestHeapSuggestedBase = std::min(suggestedHeapBase, hardLimit);
            m_guestHeapBase = m_guestHeapSuggestedBase;
            m_guestHeapEnd = m_guestHeapSuggestedBase;
            m_guestHeapLimit = hardLimit;
        }
    }
    {
        std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
        const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
        m_asyncCallbackStackFloor = kAsyncCallbackStackFloor;
        m_asyncCallbackStackTop = PS2_RAM_SIZE;
    }

    LoadedModule module;
    module.name = elfPath.substr(elfPath.find_last_of("/\\") + 1);
    module.baseAddress = (moduleBase == std::numeric_limits<uint32_t>::max()) ? 0x00100000u : moduleBase;
    module.size = (moduleEnd > module.baseAddress) ? static_cast<size_t>(moduleEnd - module.baseAddress) : 0u;
    module.active = true;

    m_loadedModules.push_back(module);

    uint32_t elfCrc32 = 0u;
    const bool elfCrc32Valid = computeFileCrc32(elfPath, elfCrc32);
    if (!elfCrc32Valid)
    {
        std::cerr << "[ps2xIOP] failed to compute ELF CRC32 for '" << elfPath << "'" << std::endl;
    }
    ps2x::iop::GameIdentity identity;
    identity.elfName = module.name;
    identity.entryPoint = m_cpuContext.pc;
    identity.crc32 = elfCrc32;
    std::string romError;
    if (!m_romDevice.configure(identity, &romError))
    {
        std::cerr << "[ROM0] failed to configure profile: " << romError << std::endl;
        return false;
    }

    m_iopSubsystem->reset();

    ps2_game_overrides::applyMatching(*this,
                                      elfPath,
                                      m_cpuContext.pc,
                                      elfCrc32,
                                      elfCrc32Valid);

    RUNTIME_LOG("ELF file loaded successfully. Entry point: 0x" << std::hex << m_cpuContext.pc << std::dec);
    return true;
}

const PS2Runtime::IoPaths &PS2Runtime::getIoPaths()
{
    return runtimeIoPaths();
}

void PS2Runtime::setIoPaths(const IoPaths &paths)
{
    IoPaths normalized = paths;
    normalized.elfPath = normalizeAbsolutePath(normalized.elfPath);
    normalized.elfDirectory = normalizeAbsolutePath(normalized.elfDirectory);
    normalized.hostRoot = normalizeAbsolutePath(normalized.hostRoot);
    normalized.cdRoot = normalizeAbsolutePath(normalized.cdRoot);
    normalized.mcRoot = normalizeAbsolutePath(normalized.mcRoot);
    normalized.cdImage = normalizeAbsolutePath(normalized.cdImage);
    normalized.modRoot = normalizeAbsolutePath(normalized.modRoot);

    if (normalized.elfDirectory.empty() && !normalized.elfPath.empty())
    {
        normalized.elfDirectory = normalized.elfPath.parent_path();
    }

    if (normalized.hostRoot.empty())
    {
        normalized.hostRoot = normalized.elfDirectory;
    }
    if (normalized.cdRoot.empty())
    {
        normalized.cdRoot = normalized.elfDirectory;
    }
    if (normalized.mcRoot.empty())
    {
        normalized.mcRoot = normalized.elfDirectory / "mc0";
    }

    runtimeIoPaths() = normalized;
}

void PS2Runtime::configureIoPathsFromElf(const std::string &elfPath)
{
    IoPaths paths = runtimeIoPaths();
    paths.elfPath = normalizeAbsolutePath(std::filesystem::path(elfPath));
    if (!paths.elfPath.empty())
    {
        paths.elfDirectory = paths.elfPath.parent_path();
    }

    if (!paths.elfDirectory.empty())
    {
        paths.hostRoot = paths.elfDirectory;
        paths.cdRoot = paths.elfDirectory;
        paths.mcRoot = paths.elfDirectory / "mc0";
    }

    setIoPaths(paths);
}

namespace
{
    bool generatedFunctionTableSlot(uint32_t address, uint32_t &slot)
    {
        if ((address & 3u) != 0u || g_ps2RecompiledFunctionTableSlotCount == 0u)
        {
            return false;
        }

        if (address < g_ps2RecompiledFunctionTableBase || address >= g_ps2RecompiledFunctionTableEnd)
        {
            return false;
        }

        const uint32_t offset = address - g_ps2RecompiledFunctionTableBase;
        slot = offset >> 2;
        return slot < g_ps2RecompiledFunctionTableSlotCount;
    }
}

bool PS2Runtime::replaceFunction(uint32_t address, RecompiledFunction func)
{
    uint32_t slot = 0u;
    if (!generatedFunctionTableSlot(address, slot))
    {
        std::cerr << "[function-table] cannot replace guest PC 0x" << std::hex << address
                  << ": outside generated dense table [0x" << g_ps2RecompiledFunctionTableBase
                  << ", 0x" << g_ps2RecompiledFunctionTableEnd << ")"
                  << std::dec << std::endl;
        return false;
    }

    g_ps2RecompiledFunctionTable[slot] = func;
    return true;
}

bool PS2Runtime::registerFunction(uint32_t address, RecompiledFunction func)
{
    return replaceFunction(address, func);
}

bool PS2Runtime::hasFunction(uint32_t address) const
{
    uint32_t slot = 0u;
    return generatedFunctionTableSlot(address, slot) && g_ps2RecompiledFunctionTable[slot] != nullptr;
}

const char *describeGuestBranchKind(PS2Runtime::GuestBranchKind kind)
{
    switch (kind)
    {
    case PS2Runtime::GuestBranchKind::DirectJump:
        return "DirectJump";
    case PS2Runtime::GuestBranchKind::DirectCall:
        return "DirectCall";
    case PS2Runtime::GuestBranchKind::IndirectJump:
        return "IndirectJump";
    case PS2Runtime::GuestBranchKind::IndirectCall:
        return "IndirectCall";
    case PS2Runtime::GuestBranchKind::Return:
        return "Return";
    default:
        return "Unknown";
    }
}

PS2Runtime::RecompiledFunction PS2Runtime::lookupFunction(uint32_t address)
{
    pushDispatchPc(address);

    uint32_t slot = 0u;
    if (generatedFunctionTableSlot(address, slot))
    {
        RecompiledFunction fn = g_ps2RecompiledFunctionTable[slot];
        if (fn != nullptr)
        {
            return fn;
        }
    }

    std::cerr << "Error: No exact recompiled function for guest PC 0x" << std::hex << address
              << " tableBase=0x" << g_ps2RecompiledFunctionTableBase
              << " tableEnd=0x" << g_ps2RecompiledFunctionTableEnd
              << " codeRegion=" << (m_memory.isCodeAddress(address) ? "yes" : "no")
              << " trace=" << formatDispatchHistory()
              << std::dec << std::endl;

    static RecompiledFunction missingFunction = [](uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t badPc = ctx->pc;
        runtime->reportMissingFunction(rdram,
                                       ctx,
                                       badPc,
                                       0u,
                                       PS2Runtime::GuestBranchKind::IndirectJump,
                                       "dispatch");
    };

    return missingFunction;
}

void PS2Runtime::setMissingFunctionPolicy(MissingFunctionPolicy policy)
{
    m_missingFunctionPolicy.store(static_cast<uint32_t>(policy), std::memory_order_release);
}

PS2Runtime::MissingFunctionPolicy PS2Runtime::missingFunctionPolicy() const
{
    return static_cast<MissingFunctionPolicy>(m_missingFunctionPolicy.load(std::memory_order_acquire));
}

void PS2Runtime::resetMissingFunctionReportOnce()
{
    m_missingFunctionReported.store(false, std::memory_order_release);
}

void PS2Runtime::reportMissingFunction(uint8_t *rdram,
                                       R5900Context *ctx,
                                       uint32_t targetPc,
                                       uint32_t sourcePc,
                                       GuestBranchKind kind,
                                       const char *debugName)
{
    const MissingFunctionPolicy policy = missingFunctionPolicy();
    const bool firstReport = !m_missingFunctionReported.exchange(true, std::memory_order_acq_rel);

    const uint32_t pc = ctx->pc;
    const uint32_t ra = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[31], 0));
    const uint32_t sp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[29], 0));
    const uint32_t gp = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[28], 0));
    const uint32_t a0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[4], 0));
    const uint32_t a1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[5], 0));
    const uint32_t a2 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[6], 0));
    const uint32_t a3 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[7], 0));
    const uint32_t s0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[16], 0));
    const uint32_t s1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[17], 0));
    const uint32_t v0 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[2], 0));
    const uint32_t v1 = static_cast<uint32_t>(_mm_extract_epi32(ctx->r[3], 0));

    auto readGuestU32At = [rdram](uint32_t addr, uint32_t &out) -> bool
    {
        // TODO this !rdram exist only because of test fix those test later
        if (!rdram || addr > PS2_RAM_SIZE - sizeof(uint32_t))
        {
            out = 0u;
            return false;
        }

        std::memcpy(&out, rdram + addr, sizeof(uint32_t));
        return true;
    };

    auto readGuestU32Offset = [&readGuestU32At](uint32_t base, uint32_t offset, uint32_t &out) -> bool
    {
        if (base > PS2_RAM_SIZE - sizeof(uint32_t) || offset > PS2_RAM_SIZE - sizeof(uint32_t) - base)
        {
            out = 0u;
            return false;
        }

        return readGuestU32At(base + offset, out);
    };

    uint32_t a0Word0 = 0u;
    uint32_t a0Word4 = 0u;
    uint32_t a0Word8 = 0u;
    uint32_t a0WordC = 0u;
    const bool a0Readable =
        readGuestU32Offset(a0, 0x00u, a0Word0) &&
        readGuestU32Offset(a0, 0x04u, a0Word4) &&
        readGuestU32Offset(a0, 0x08u, a0Word8) &&
        readGuestU32Offset(a0, 0x0cu, a0WordC);

    uint32_t s0Word0 = 0u;
    uint32_t s0Word4 = 0u;
    uint32_t s0Word8 = 0u;
    uint32_t s0WordC = 0u;
    const bool s0Readable =
        readGuestU32Offset(s0, 0x00u, s0Word0) &&
        readGuestU32Offset(s0, 0x04u, s0Word4) &&
        readGuestU32Offset(s0, 0x08u, s0Word8) &&
        readGuestU32Offset(s0, 0x0cu, s0WordC);

    uint32_t recordWord0 = 0u;
    uint32_t recordWord4 = 0u;
    uint32_t recordWord8 = 0u;
    uint32_t recordWordC = 0u;
    const bool recordReadable =
        s0Readable && s0Word4 != 0u &&
        readGuestU32Offset(s0Word4, 0x00u, recordWord0) &&
        readGuestU32Offset(s0Word4, 0x04u, recordWord4) &&
        readGuestU32Offset(s0Word4, 0x08u, recordWord8) &&
        readGuestU32Offset(s0Word4, 0x0cu, recordWordC);

    uint32_t vtableSlot0 = 0u;
    uint32_t vtableSlot4 = 0u;
    uint32_t vtableSlot8 = 0u;
    uint32_t vtableSlotC = 0u;
    const bool vtableReadable =
        a0Readable && a0Word0 != 0u &&
        readGuestU32Offset(a0Word0, 0x00u, vtableSlot0) &&
        readGuestU32Offset(a0Word0, 0x04u, vtableSlot4) &&
        readGuestU32Offset(a0Word0, 0x08u, vtableSlot8) &&
        readGuestU32Offset(a0Word0, 0x0cu, vtableSlotC);

    // [kimikiss-recomp] Collect every missing target, not just the first: the
    // recompiler's function table has gaps at merged function boundaries, and
    // the scheduler dormants a thread that resumes at one of them.
    //   PS2X_TRACE_MISSING=1
    static const bool traceMissing = std::getenv("PS2X_TRACE_MISSING") != nullptr;
    static std::atomic<uint32_t> s_missingLogCount{0};
    const uint32_t missingIndex = s_missingLogCount.fetch_add(1u, std::memory_order_relaxed) + 1u;
    if (traceMissing && missingIndex <= 400u)
    {
        std::fprintf(stderr, "[missing] #%u kind=%s source=0x%08X target=0x%08X pc=0x%08X ra=0x%08X\n",
                     missingIndex, describeGuestBranchKind(kind), sourcePc, targetPc, pc, ra);
    }

    if (firstReport)
    {
        std::ostringstream oss;
        oss << "[guest-branch:missing-target] kind=" << describeGuestBranchKind(kind)            << " op=" << (debugName ? debugName : "<unknown>")
            << " source=0x" << std::hex << sourcePc
            << " target=0x" << targetPc
            << " pc=0x" << pc
            << " ra=0x" << ra
            << " sp=0x" << sp
            << " gp=0x" << gp
            << " a0=0x" << a0
            << " a1=0x" << a1
            << " a2=0x" << a2
            << " a3=0x" << a3
            << " s0=0x" << s0
            << " s1=0x" << s1
            << " v0=0x" << v0
            << " v1=0x" << v1
            << " a0Readable=" << (a0Readable ? "yes" : "no")
            << " a0[0]=0x" << a0Word0
            << " a0[4]=0x" << a0Word4
            << " a0[8]=0x" << a0Word8
            << " a0[c]=0x" << a0WordC
            << " s0Readable=" << (s0Readable ? "yes" : "no")
            << " s0[0]=0x" << s0Word0
            << " s0[4]=0x" << s0Word4
            << " s0[8]=0x" << s0Word8
            << " s0[c]=0x" << s0WordC
            << " recordReadable=" << (recordReadable ? "yes" : "no")
            << " record[0]=0x" << recordWord0
            << " record[4]=0x" << recordWord4
            << " record[8]=0x" << recordWord8
            << " record[c]=0x" << recordWordC
            << " vtableReadable=" << (vtableReadable ? "yes" : "no")
            << " vtbl[0]=0x" << vtableSlot0
            << " vtbl[4]=0x" << vtableSlot4
            << " vtbl[8]=0x" << vtableSlot8
            << " vtbl[c]=0x" << vtableSlotC
            << " codeRegion=" << (m_memory.isCodeAddress(targetPc) ? "yes" : "no")
            << " policy=" << static_cast<uint32_t>(policy)
            << " trace=" << formatDispatchHistory()
            << std::dec;

        static std::mutex s_missingFunctionLogMutex;
        {
            std::lock_guard<std::mutex> lock(s_missingFunctionLogMutex);
            std::cerr << oss.str() << std::endl;
        }
    }

    if (firstReport && policy == MissingFunctionPolicy::BreakOnce)
    {
#if defined(_MSC_VER)
        __debugbreak();
#endif // TODO others breakpoints
    }

    if (ctx)
    {
        ctx->pc = targetPc;
    }

    if (policy == MissingFunctionPolicy::Stop)
    {
        requestStop();
    }
}

namespace
{
    struct DispatchVmSymbolState
    {
        std::unordered_map<std::string, int> nameCalls;
        std::unordered_map<uint32_t, std::string> symNames;
        std::string lastName;
        uint32_t internCalls = 0u;
        uint32_t guardCalls = 0u;
        uint32_t guardTrue = 0u;
        uint32_t classCtorCalls = 0u;
        uint32_t classCompileCalls = 0u;
        uint32_t widgetWriterCalls = 0u;
        uint32_t lastDecompressDst = 0u;
        uint32_t lastAllocSize = 0u;
    };

    DispatchVmSymbolState &dispatchVmSymbolState()
    {
        static DispatchVmSymbolState state;
        return state;
    }

    inline uint32_t dispatchReadU32(const uint8_t *rdram, uint32_t address)
    {
        if (address + 3u >= PS2_RAM_SIZE)
            return 0u;
        uint32_t value = 0u;
        std::memcpy(&value, rdram + address, sizeof(value));
        return value;
    }

    inline uint32_t dispatchReadU8(const uint8_t *rdram, uint32_t address)
    {
        return (address < PS2_RAM_SIZE) ? rdram[address] : 0u;
    }

    inline void dispatchReadCString(const uint8_t *rdram, uint32_t address, char *out, size_t capacity)
    {
        out[0] = '\0';
        if (address == 0u || address >= PS2_RAM_SIZE)
            return;
        size_t i = 0u;
        while (i + 1u < capacity && address + i < PS2_RAM_SIZE && rdram[address + i] != 0u)
        {
            out[i] = static_cast<char>(rdram[address + i]);
            ++i;
        }
        out[i] = '\0';
    }

    // [kimikiss-recomp] Out-of-line opt-in branch trace so the default
    // dispatchGuestBranch hot path has no hash lookups, strings, or getenv calls.
    PS2_FLOAT_NOINLINE void dispatchGuestBranchDebugTrace(uint8_t *rdram,
                                                          R5900Context *ctx,
                                                          uint32_t targetPc,
                                                          uint32_t sourcePc,
                                                          PS2Runtime::GuestBranchKind kind)
    {
        struct CallTraceFilter
        {
            bool enabled = false;
            std::unordered_set<uint32_t> addresses;
            std::vector<std::pair<uint32_t, uint32_t>> ranges;
            bool matches(uint32_t pc) const
            {
                if (!enabled)
                    return false;
                if (addresses.count(pc) != 0u)
                    return true;
                for (const auto &range : ranges)
                {
                    if (pc >= range.first && pc < range.second)
                        return true;
                }
                return false;
            }
        };
        static const CallTraceFilter traceCalls = []()
        {
            CallTraceFilter filter;
            const char *list = std::getenv("PS2X_TRACE_CALLS");
            if (list == nullptr)
                return filter;
            const char *cursor = list;
            while (*cursor != '\0')
            {
                char *end = nullptr;
                const unsigned long value = std::strtoul(cursor, &end, 0);
                if (end == cursor)
                {
                    ++cursor;
                    continue;
                }
                if (*end == '-')
                {
                    char *rangeEnd = nullptr;
                    const unsigned long high = std::strtoul(end + 1, &rangeEnd, 0);
                    if (rangeEnd != end + 1)
                    {
                        filter.ranges.emplace_back(static_cast<uint32_t>(value),
                                                   static_cast<uint32_t>(high));
                        end = rangeEnd;
                    }
                }
                else
                {
                    filter.addresses.insert(static_cast<uint32_t>(value));
                }
                cursor = end;
                while (*cursor == ',' || *cursor == ' ')
                    ++cursor;
            }
            filter.enabled = !filter.addresses.empty() || !filter.ranges.empty();
            return filter;
        }();
        if (traceCalls.matches(targetPc))
        {
            std::fprintf(stderr,
                         "[call] 0x%08X <- 0x%08X kind=%d a0=0x%08X a1=0x%08X a2=0x%08X a3=0x%08X ra=0x%08X\n",
                         targetPc, sourcePc, static_cast<int>(kind),
                         static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[4])),
                         static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[5])),
                         static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[6])),
                         static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[7])),
                         static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[31])));
        }

        static const bool traceVmSymbols = std::getenv("PS2X_TRACE_VM_SYMBOLS") != nullptr;
        if (!traceVmSymbols)
            return;

        static const bool traceHeapDispatch = std::getenv("PS2X_TRACE_GUEST_HEAP") != nullptr;
        DispatchVmSymbolState &vm = dispatchVmSymbolState();
        const uint32_t a0 = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[4]));
        const uint32_t ra = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[31]));
        if (targetPc == 0x113F38u)
        {
            ++vm.internCalls;
            char name[64];
            dispatchReadCString(rdram, a0, name, sizeof(name));
            vm.lastName.assign(name);
            const int seen = ++vm.nameCalls[vm.lastName];
            if (seen <= 3)
            {
                const uint32_t gp = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[28]));
                const uint32_t internTable = dispatchReadU32(rdram, gp - 0x5C08u);
                std::fprintf(stderr,
                             "[sym] #%u name=0x%08X \"%s\" ra=0x%08X internTable=0x%08X size=%u count=%u listCount=%u\n",
                             vm.internCalls, a0, name, ra, internTable,
                             dispatchReadU32(rdram, internTable), dispatchReadU32(rdram, internTable + 4u),
                             dispatchReadU32(rdram, 0x2BF8B4u));
            }
        }
        else if (targetPc == 0x11B924u)
        {
            ++vm.guardCalls;
            if (vm.guardCalls <= 420u)
                std::fprintf(stderr, "[guard] #%u sym=0x%08X ra=0x%08X\n", vm.guardCalls, a0, ra);
        }
        else if (targetPc == 0x11CBBCu)
        {
            ++vm.classCtorCalls;
            std::fprintf(stderr, "[class] ctor #%u a0=0x%08X a1=0x%08X ra=0x%08X\n",
                         vm.classCtorCalls, a0,
                         static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[5])), ra);
        }
        else if (targetPc == 0x136978u || targetPc == 0x137678u)
        {
            ++vm.widgetWriterCalls;
            if (vm.widgetWriterCalls <= 24u)
                std::fprintf(stderr, "[widget] writer 0x%08X #%u a0=0x%08X a1=0x%08X ra=0x%08X\n",
                             targetPc, vm.widgetWriterCalls, a0,
                             static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[5])), ra);
        }
        else if (targetPc == 0x115E3Cu)
        {
            g_vmSchedulerCalls.fetch_add(1u, std::memory_order_relaxed);
        }
        else if (sourcePc == 0x10374Cu || sourcePc == 0x1038E8u)
        {
            static uint32_t taskDispatches = 0u;
            ++taskDispatches;
            if (taskDispatches <= 24u)
                std::fprintf(stderr, "[task] #%u from=0x%08X target=0x%08X a0=0x%08X ra=0x%08X\n",
                             taskDispatches, sourcePc, targetPc, a0, ra);
        }
        else if (targetPc == 0x115050u)
        {
            const uint32_t sendIndex = g_vmSendCalls.fetch_add(1u, std::memory_order_relaxed) + 1u;
            if (sendIndex <= 120u)
            {
                const uint32_t selector = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[5]));
                uint32_t chars = dispatchReadU32(rdram, selector + 0xCu);
                if (chars == 0u || dispatchReadU8(rdram, chars) == 0u)
                {
                    const uint32_t block = dispatchReadU32(rdram, selector + 8u);
                    const uint32_t symbol = dispatchReadU32(rdram, block + 4u);
                    chars = dispatchReadU32(rdram, symbol + 0xCu);
                }
                char selName[64];
                dispatchReadCString(rdram, chars, selName, sizeof(selName));
                std::fprintf(stderr, "[send] #%u frame=0x%08X sel=0x%08X \"%s\" ra=0x%08X\n",
                             sendIndex, a0, selector, selName, ra);
            }
        }
        else if (targetPc == 0x1003C0u)
        {
            const uint32_t poolSize = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[5]));
            if (poolSize >= 0xC0u)
            {
                static uint32_t poolAllocs = 0u;
                ++poolAllocs;
                if (poolAllocs <= 30u)
                    std::fprintf(stderr, "[pool] #%u alloc pool=0x%08X size=0x%08X ra=0x%08X\n",
                                 poolAllocs, a0, poolSize, ra);
            }
        }
        else if (sourcePc == 0x10379Cu)
        {
            static uint32_t drawCalls = 0u;
            ++drawCalls;
            if (drawCalls <= 20u)
            {
                const uint32_t layer = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[17]));
                const uint32_t ctxPtr = dispatchReadU32(rdram, layer + 0x14u);
                const uint32_t vtbl = dispatchReadU32(rdram, ctxPtr);
                std::fprintf(stderr,
                             "[draw] #%u layer=0x%08X id=%u counter=%u ctx=0x%08X vtbl=0x%08X method=0x%08X\n",
                             drawCalls, layer, dispatchReadU32(rdram, layer + 0x10u) & 0xFFFFu,
                             dispatchReadU32(rdram, layer + 0x12u) & 0xFFFFu, ctxPtr, vtbl, targetPc);
            }
        }
        else if (targetPc == 0x160980u && traceHeapDispatch)
        {
            const uint32_t size = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[5]));
            if (size >= 0x10000u)
            {
                vm.lastAllocSize = size;
                const uint32_t heap = dispatchReadU32(rdram, 0x2A5880u);
                std::fprintf(stderr, "[heap] alloc align=0x%08X size=0x%08X heap=0x%08X ra=0x%08X\n",
                             a0, size, heap, ra);
            }
        }
        else if (targetPc == 0x1127D8u)
        {
            std::fprintf(stderr, "[img] 0x1127D8 src=0x%08X size=0x%08X bytes=%02X %02X %02X %02X %02X %02X %02X %02X\n",
                         a0, dispatchReadU32(rdram, a0),
                         dispatchReadU8(rdram, a0 + 0u), dispatchReadU8(rdram, a0 + 1u),
                         dispatchReadU8(rdram, a0 + 2u), dispatchReadU8(rdram, a0 + 3u),
                         dispatchReadU8(rdram, a0 + 4u), dispatchReadU8(rdram, a0 + 5u),
                         dispatchReadU8(rdram, a0 + 6u), dispatchReadU8(rdram, a0 + 7u));
        }
        else if (targetPc == 0x1127E0u)
        {
            vm.lastDecompressDst = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[5]));
            std::fprintf(stderr, "[img] 0x1127E0 src=0x%08X dst=0x%08X\n", a0, vm.lastDecompressDst);
        }
        else if (targetPc == 0x11B954u)
        {
            const uint32_t count = dispatchReadU32(rdram, a0 + 4u);
            std::fprintf(stderr,
                         "[img] 0x11B954 image=0x%08X hdr=%08X %08X %08X %08X count=%u\n",
                         a0, dispatchReadU32(rdram, a0), count,
                         dispatchReadU32(rdram, a0 + 8u), dispatchReadU32(rdram, a0 + 12u), count);
            for (uint32_t i = 0u; i < 8u && i < count; ++i)
            {
                const uint32_t offA = dispatchReadU32(rdram, a0 + 8u + i * 4u);
                const uint32_t offB = dispatchReadU32(rdram, a0 + 8u + count * 4u + i * 4u);
                std::fprintf(stderr,
                             "[img] #%u offA=0x%08X offB=0x%08X bytesA=%02X %02X %02X %02X %02X %02X %02X %02X\n",
                             i, offA, offB,
                             dispatchReadU8(rdram, a0 + offA + 0u), dispatchReadU8(rdram, a0 + offA + 1u),
                             dispatchReadU8(rdram, a0 + offA + 2u), dispatchReadU8(rdram, a0 + offA + 3u),
                             dispatchReadU8(rdram, a0 + offA + 4u), dispatchReadU8(rdram, a0 + offA + 5u),
                             dispatchReadU8(rdram, a0 + offA + 6u), dispatchReadU8(rdram, a0 + offA + 7u));
            }
        }
        else if (targetPc == 0x11B750u)
        {
            ++vm.classCompileCalls;
            if (vm.classCompileCalls <= 40u)
            {
                std::fprintf(stderr,
                             "[class] #%u name=0x%08X blob=0x%08X nameBytes=%02X %02X %02X %02X %02X %02X %02X %02X ra=0x%08X\n",
                             vm.classCompileCalls, a0,
                             static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[5])),
                             dispatchReadU8(rdram, a0 + 0u), dispatchReadU8(rdram, a0 + 1u),
                             dispatchReadU8(rdram, a0 + 2u), dispatchReadU8(rdram, a0 + 3u),
                             dispatchReadU8(rdram, a0 + 4u), dispatchReadU8(rdram, a0 + 5u),
                             dispatchReadU8(rdram, a0 + 6u), dispatchReadU8(rdram, a0 + 7u), ra);
            }
        }
    }

    // [kimikiss-recomp] Out-of-line opt-in call wrapper for VM/calltime/MC diagnostics.
    PS2_FLOAT_NOINLINE void dispatchGuestBranchDebugCall(PS2Runtime *runtime,
                                                         uint8_t *rdram,
                                                         R5900Context *ctx,
                                                         uint32_t targetPc,
                                                         uint32_t sourcePc,
                                                         bool isCall,
                                                         PS2Runtime::RecompiledFunction targetFn)
    {
        static const bool traceVmSend = std::getenv("PS2X_TRACE_VM_SEND") != nullptr;
        static const bool traceVmSymbols = std::getenv("PS2X_TRACE_VM_SYMBOLS") != nullptr;
        static const bool traceVmExec = std::getenv("PS2X_TRACE_VMEXEC") != nullptr;
        static const bool traceCallTime = std::getenv("PS2X_TRACE_CALLTIME") != nullptr;
        static const bool mcClearAfterPoll = std::getenv("PS2X_MC_CLEAR_AFTER_POLL") != nullptr;
        static const int schedMult = []() -> int {
            const char *value = std::getenv("PS2X_VM_SCHED_MULT");
            return value ? static_cast<int>(std::strtol(value, nullptr, 0)) : 1;
        }();

        if (traceVmSend && sourcePc == 0x115304u)
        {
            const uint32_t index = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[5]));
            static std::unordered_map<uint32_t, uint32_t> primSeen;
            const uint32_t key = (index << 24) ^ (targetPc & 0x00FFFFFFu);
            if (primSeen.emplace(key, 1u).second && primSeen.size() <= 128u)
            {
                std::fprintf(stderr, "[prim] idx=%u fn=0x%08X ra=0x%08X\n",
                             index, targetPc,
                             static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[31])));
            }
            static uint32_t mcPrimFrame = 0u;
            static uint32_t mcPrimStack = 0u;
            static uint32_t mcPrimLogs = 0u;
            static const bool mcKeepChanged = std::getenv("PS2X_MC_KEEP_CHANGED") != nullptr;
            static const bool mcTrace = std::getenv("PS2X_TRACE_MC_CHANGED") != nullptr;
            if (mcPrimFrame != 0u && mcTrace && mcPrimLogs < 40u)
            {
                ++mcPrimLogs;
                std::fprintf(stderr, "[mcchg] frame=0x%08X result=%d flag=%d\n",
                             mcPrimFrame,
                             static_cast<int32_t>(dispatchReadU32(rdram, mcPrimStack)),
                             static_cast<int32_t>(dispatchReadU32(rdram, 0x2BF624u)));
            }
            if (mcPrimFrame != 0u && mcKeepChanged)
            {
                if (uint8_t *flagPtr = getMemPtr(rdram, 0x2BF624u))
                {
                    const uint32_t one = 1u;
                    std::memcpy(flagPtr, &one, sizeof(one));
                }
            }
            mcPrimFrame = 0u;
            if (index == 0u && mcTrace)
            {
                const uint32_t frame = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[4]));
                if (frame != 0u && frame + 0x2Cu < PS2_RAM_SIZE)
                {
                    const uint32_t stackBase = dispatchReadU32(rdram, frame + 0x28u);
                    if (stackBase != 0u && stackBase + 4u < PS2_RAM_SIZE)
                    {
                        mcPrimFrame = frame;
                        mcPrimStack = stackBase;
                        std::fprintf(stderr, "[mcchg] enter frame=0x%08X self=0x%08X flag=%d\n",
                                     frame, dispatchReadU32(rdram, stackBase),
                                     static_cast<int32_t>(dispatchReadU32(rdram, 0x2BF624u)));
                    }
                }
            }
        }

        if (traceVmSend && (targetPc == 0x114F4Cu || targetPc == 0x114FE8u))
        {
            const uint8_t *sendRdram = runtime->memory().getRDRAM();
            const uint32_t sym = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[5]));
            char name[40] = {0};
            if (sym != 0u && (sym & 1u) == 0u && sym + 0x10u < PS2_RAM_SIZE)
            {
                uint32_t chars = dispatchReadU32(sendRdram, sym + 0x0Cu);
                uint32_t len = dispatchReadU32(sendRdram, sym + 0x08u);
                if (chars == 0u || chars + 4u >= PS2_RAM_SIZE || sendRdram[chars] == 0u)
                {
                    const uint32_t block = dispatchReadU32(sendRdram, sym + 8u);
                    if (block != 0u && block + 8u < PS2_RAM_SIZE)
                    {
                        const uint32_t str = dispatchReadU32(sendRdram, block + 4u);
                        if (str != 0u && str + 0x10u < PS2_RAM_SIZE)
                        {
                            chars = dispatchReadU32(sendRdram, str + 0x0Cu);
                            len = dispatchReadU32(sendRdram, str + 0x08u);
                        }
                    }
                }
                if (chars != 0u && chars + 32u < PS2_RAM_SIZE)
                {
                    if (len > 31u || len == 0u)
                        len = 31u;
                    for (uint32_t i = 0u; i < len; ++i)
                    {
                        const uint8_t ch = sendRdram[chars + i];
                        if (ch == 0u)
                            break;
                        name[i] = (ch >= 0x20u && ch < 0x7Fu) ? static_cast<char>(ch) : '?';
                    }
                }
            }
            static std::unordered_map<std::string, uint32_t> sendCounts;
            static std::unordered_map<std::string, uint32_t> sendSeen;
            static uint64_t sendTotal = 0u;
            static auto sendLastPrint = std::chrono::steady_clock::now();
            static std::chrono::steady_clock::time_point sendT0{};
            static bool sendT0Init = false;
            static uint32_t sendNewLines = 0u;
            const std::string key(name);
            ++sendTotal;
            ++sendCounts[key];
            if (!sendT0Init)
            {
                sendT0Init = true;
                sendT0 = std::chrono::steady_clock::now();
            }
            const uint64_t sendMs =
                static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now() - sendT0)
                                          .count());
            {
                static bool parsed = false;
                static std::vector<std::string> watch;
                static uint32_t repLines = 0u;
                if (!parsed)
                {
                    parsed = true;
                    if (const char *list = std::getenv("PS2X_TRACE_SEND_COUNT"))
                    {
                        std::string cur;
                        for (const char *p = list;; ++p)
                        {
                            if (*p == ',' || *p == '\0')
                            {
                                if (!cur.empty())
                                    watch.push_back(cur);
                                cur.clear();
                                if (*p == '\0')
                                    break;
                            }
                            else
                            {
                                cur.push_back(*p);
                            }
                        }
                    }
                }
                if (!watch.empty() && !key.empty() && repLines < 2000u)
                {
                    for (const auto &w : watch)
                    {
                        if (key == w)
                        {
                            ++repLines;
                            std::fprintf(stderr, "[sendrep] t=%llu \"%s\" #%u\n",
                                         static_cast<unsigned long long>(sendMs), key.c_str(), sendCounts[key]);
                            break;
                        }
                    }
                }
            }
            if (sendSeen[key]++ == 0u && sendNewLines < 400u)
            {
                ++sendNewLines;
                const uint32_t frame = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[4]));
                uint32_t code = 0u;
                char codeBytes[24] = {0};
                if (frame != 0u && frame + 0x10u < PS2_RAM_SIZE)
                {
                    const uint32_t method = dispatchReadU32(sendRdram, frame + 0x0Cu);
                    if (method != 0u && method + 0x10u < PS2_RAM_SIZE)
                    {
                        code = dispatchReadU32(sendRdram, method + 0x0Cu);
                        if (code != 0u && code + 8u < PS2_RAM_SIZE)
                        {
                            std::snprintf(codeBytes, sizeof(codeBytes), "%02X %02X %02X %02X %02X %02X",
                                          sendRdram[code], sendRdram[code + 1u], sendRdram[code + 2u],
                                          sendRdram[code + 3u], sendRdram[code + 4u], sendRdram[code + 5u]);
                        }
                    }
                }
                std::fprintf(stderr, "[send] new #%u t=%llu \"%s\"%s total=%llu code=0x%08X bytes[%s]\n",
                             sendNewLines, static_cast<unsigned long long>(sendMs), name,
                             (targetPc == 0x114FE8u) ? " (super)" : "",
                             static_cast<unsigned long long>(sendTotal), code, codeBytes);
            }
            const auto now = std::chrono::steady_clock::now();
            if (now - sendLastPrint >= std::chrono::seconds(2))
            {
                sendLastPrint = now;
                std::vector<std::pair<uint32_t, std::string>> sorted;
                sorted.reserve(sendCounts.size());
                for (const auto &entry : sendCounts)
                    sorted.emplace_back(entry.second, entry.first);
                std::sort(sorted.begin(), sorted.end(),
                          [](const auto &a, const auto &b) { return a.first > b.first; });
                std::ostringstream hist;
                hist << "[send] total=" << sendTotal << " distinct=" << sendCounts.size() << " top:";
                const size_t limit = std::min<size_t>(sorted.size(), 24u);
                for (size_t i = 0u; i < limit; ++i)
                    hist << " " << sorted[i].second << "=" << sorted[i].first;
                std::cerr << hist.str() << std::endl;
                sendCounts.clear();
            }
        }

        uint32_t vmEntryPc = 0u;
        uint32_t vmEntryOp = 0u;
        uint32_t vmEntryStack = 0u;
        uint32_t vmEntryFlags = 0u;
        if (traceVmExec && targetPc == 0x115458u)
        {
            const uint32_t proc = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[4]));
            if (proc != 0u && proc + 0xBCu < PS2_RAM_SIZE)
            {
                vmEntryPc = dispatchReadU32(rdram, proc + 0x1Cu);
                vmEntryOp = dispatchReadU8(rdram, vmEntryPc);
                vmEntryStack = dispatchReadU32(rdram, proc + 0x24u);
                vmEntryFlags = dispatchReadU32(rdram, proc);
            }
        }

        int callTimeSlot = -1;
        std::chrono::steady_clock::time_point callTimeStart{};
        if (traceCallTime)
        {
            callTimeSlot = findCallTimeSlot(sourcePc);
            if (callTimeSlot >= 0)
                callTimeStart = std::chrono::steady_clock::now();
        }

        targetFn(rdram, ctx, runtime);

        if (schedMult > 1 && targetPc == 0x115E3Cu && isCall)
        {
            const __m128i savedV0 = ctx->r[2];
            for (int i = 1; i < schedMult; ++i)
            {
                ctx->pc = 0x00115E3Cu;
                ctx->in_delay_slot = false;
                targetFn(rdram, ctx, runtime);
            }
            ctx->r[2] = savedV0;

            static uint32_t schedLogs = 0u;
            if (schedLogs < 3u)
            {
                ++schedLogs;
                std::fprintf(stderr, "[sched] mult=%d source=0x%08X extra=%d\n",
                             schedMult, sourcePc, schedMult - 1);
            }
        }

        if (mcClearAfterPoll && targetPc == 0x10B488u)
        {
            if (uint8_t *flagPtr = getMemPtr(rdram, 0x2BF624u))
            {
                const uint32_t zero = 0u;
                std::memcpy(flagPtr, &zero, sizeof(zero));
            }
        }

        if (callTimeSlot >= 0)
        {
            const uint64_t elapsedNs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::nanoseconds>(
                    std::chrono::steady_clock::now() - callTimeStart)
                    .count());
            CallTimeSlot &slot = g_callTimeSlots[static_cast<size_t>(callTimeSlot)];
            ++slot.calls;
            slot.totalNs += elapsedNs;
            slot.maxNs = std::max(slot.maxNs, elapsedNs);
        }

        if (traceVmSymbols && !runtime->isStopRequested())
        {
            DispatchVmSymbolState &vm = dispatchVmSymbolState();
            const uint32_t v0 = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[2]));
            if (targetPc == 0x115458u && traceVmExec)
            {
                static std::unordered_map<uint32_t, uint32_t> vmExecPerProc;
                static uint32_t vmExecLog = 0u;
                const uint32_t proc = static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[4]));
                uint32_t &count = vmExecPerProc[proc];
                ++count;
                if (vmExecLog < 400u)
                {
                    ++vmExecLog;
                    const uint32_t saved = (proc != 0u && proc + 0xBCu < PS2_RAM_SIZE) ? dispatchReadU32(rdram, proc + 0xB8u) : 0u;
                    const uint32_t method = (proc != 0u && proc + 0x10u < PS2_RAM_SIZE) ? dispatchReadU32(rdram, proc + 0x0Cu) : 0u;
                    const uint32_t code = (method != 0u && method + 0x10u < PS2_RAM_SIZE) ? dispatchReadU32(rdram, method + 0xCu) : 0u;
                    const uint32_t startPc = code + saved;
                    char byteDump[64];
                    byteDump[0] = '\0';
                    if (vmEntryPc != 0u && vmEntryPc + 8u < PS2_RAM_SIZE)
                    {
                        std::snprintf(byteDump, sizeof(byteDump), "%02X %02X %02X %02X %02X %02X %02X %02X",
                                      dispatchReadU8(rdram, vmEntryPc), dispatchReadU8(rdram, vmEntryPc + 1u),
                                      dispatchReadU8(rdram, vmEntryPc + 2u), dispatchReadU8(rdram, vmEntryPc + 3u),
                                      dispatchReadU8(rdram, vmEntryPc + 4u), dispatchReadU8(rdram, vmEntryPc + 5u),
                                      dispatchReadU8(rdram, vmEntryPc + 6u), dispatchReadU8(rdram, vmEntryPc + 7u));
                    }
                    std::fprintf(stderr,
                                 "[vmexec] #%u proc=0x%08X count=%u ret=%u fl=0x%X entryPc=0x%08X op=0x%02X stack=0x%08X sav=0x%X startPc=0x%08X now=0x%08X bytes[%s]\n",
                                 vmExecLog, proc, count, v0, vmEntryFlags, vmEntryPc, vmEntryOp,
                                 vmEntryStack, saved, startPc,
                                 (proc != 0u && proc + 0x20u < PS2_RAM_SIZE) ? dispatchReadU32(rdram, proc + 0x1Cu) : 0u,
                                 byteDump);
                }
            }
            if (targetPc == 0x113F38u)
            {
                const auto inserted = vm.symNames.emplace(v0, vm.lastName);
                if (!inserted.second && inserted.first->second != vm.lastName)
                {
                    std::fprintf(stderr,
                                 "[sym] COLLISION sym=0x%08X first=\"%s\" now=\"%s\"\n",
                                 v0, inserted.first->second.c_str(), vm.lastName.c_str());
                }
                if (vm.internCalls <= 420u)
                    std::fprintf(stderr, "[sym] #%u -> sym=0x%08X distinctNames=%u distinctSyms=%u listCount=%u\n",
                                 vm.internCalls, v0,
                                 static_cast<uint32_t>(vm.nameCalls.size()),
                                 static_cast<uint32_t>(vm.symNames.size()),
                                 dispatchReadU32(rdram, 0x2BF8B4u));
            }
            else if (targetPc == 0x1003C0u)
            {
                static uint32_t poolRets = 0u;
                ++poolRets;
                if (poolRets <= 30u)
                    std::fprintf(stderr, "[pool] #%u ret=0x%08X\n", poolRets, v0);
            }
            else if (targetPc == 0x11B924u)
            {
                if (v0 != 0u)
                    ++vm.guardTrue;
                if (vm.guardCalls <= 420u)
                    std::fprintf(stderr, "[guard] #%u -> %u (true=%u/%u)\n",
                                 vm.guardCalls, v0, vm.guardTrue, vm.guardCalls);
            }
            else if (targetPc == 0x1127E0u && vm.lastDecompressDst != 0u)
            {
                const uint32_t dst = vm.lastDecompressDst;
                std::fprintf(stderr,
                             "[img] 0x1127E0 done dst=0x%08X B0=%08X %08X %08X %08X names=%02X %02X %02X %02X %02X %02X %02X %02X %02X %02X\n",
                             dst,
                             dispatchReadU32(rdram, dst + 0x610u), dispatchReadU32(rdram, dst + 0x614u),
                             dispatchReadU32(rdram, dst + 0x618u), dispatchReadU32(rdram, dst + 0x61Cu),
                             dispatchReadU8(rdram, dst + 0xC18u), dispatchReadU8(rdram, dst + 0xC19u),
                             dispatchReadU8(rdram, dst + 0xC1Au), dispatchReadU8(rdram, dst + 0xC1Bu),
                             dispatchReadU8(rdram, dst + 0xC1Cu), dispatchReadU8(rdram, dst + 0xC1Du),
                             dispatchReadU8(rdram, dst + 0xC1Eu), dispatchReadU8(rdram, dst + 0xC1Fu),
                             dispatchReadU8(rdram, dst + 0xC20u), dispatchReadU8(rdram, dst + 0xC21u));
                vm.lastDecompressDst = 0u;
            }
        }
    }
}

void ps2TraceGuestWriteSlow(uint32_t guestAddr,
                            uint32_t size,
                            uint64_t valueLo,
                            uint64_t valueHi,
                            const char *op,
                            const R5900Context *ctx)
{
    if (static_cast<uint64_t>(guestAddr) + size <= g_ps2GuestWriteWatch.address ||
        guestAddr >= static_cast<uint64_t>(g_ps2GuestWriteWatch.address) + g_ps2GuestWriteWatch.size)
        return;

    std::fprintf(stderr,
                 "[watch] %s addr=0x%08X size=%u value=0x%016llX%016llX pc=0x%08X ra=0x%08X\n",
                 op ? op : "?",
                 guestAddr,
                 size,
                 static_cast<unsigned long long>(valueHi),
                 static_cast<unsigned long long>(valueLo),
                 ctx ? ctx->pc : 0u,
                 ctx ? static_cast<uint32_t>(_mm_cvtsi128_si32(ctx->r[31])) : 0u);
}

bool PS2Runtime::dispatchGuestBranch(uint8_t *rdram,
                                     R5900Context *ctx,
                                     uint32_t targetPc,
                                     uint32_t sourcePc,
                                     uint32_t fallthroughPc,
                                     GuestBranchKind kind,
                                     const char *debugName)
{
    // [kimikiss-recomp] Single cached check guards all opt-in dispatch traces
    // so normal execution avoids hash lookups, getenv calls, and bulky stack frames.
    static const bool s_anyDispatchDebug =
        std::getenv("PS2X_TRACE_CALLS") != nullptr ||
        std::getenv("PS2X_TRACE_VM_SYMBOLS") != nullptr ||
        std::getenv("PS2X_TRACE_VM_SEND") != nullptr ||
        std::getenv("PS2X_TRACE_VMEXEC") != nullptr ||
        std::getenv("PS2X_TRACE_CALLTIME") != nullptr ||
        std::getenv("PS2X_VM_SCHED_MULT") != nullptr ||
        std::getenv("PS2X_MC_CLEAR_AFTER_POLL") != nullptr;

    if (s_anyDispatchDebug) [[unlikely]]
    {
        dispatchGuestBranchDebugTrace(rdram, ctx, targetPc, sourcePc, kind);
    }

    ctx->pc = targetPc;
    const bool isCall = (kind == GuestBranchKind::DirectCall || kind == GuestBranchKind::IndirectCall);
    uint32_t slot = 0u;
    const bool hasSlot = generatedFunctionTableSlot(targetPc, slot);
    RecompiledFunction targetFn = hasSlot ? g_ps2RecompiledFunctionTable[slot] : nullptr;

    // [kimikiss-recomp] Resolve a missing target *before* the checkpoint.
    // The checkpoint yields with ctx->pc == targetPc; if the target is not a
    // recompiled function (for example a vtable address the guest loads and
    // calls indirectly), the scheduler then sees an unresolvable pc and marks
    // the whole thread Dormant. Handling the miss first lets the skip policy
    // return to the fallthrough instruction instead.
    if (!isCall)
    {
        if (targetFn == nullptr) [[unlikely]]
        {
            reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);
        }

        // Every inter-function transfer is also a deterministic EE safe point.
        // Backward edges inside generated functions use eeCheckpointDue(), while
        // this charge bounds straight-line call chains that have no local loop.
        if (m_eeScheduler && m_eeScheduler->checkpointDue(EeScheduler::kGuestDispatchCycles))
        {
            return false;
        }

        ctx->pc = targetPc;
        return false;
    }

    if (targetFn == nullptr) [[unlikely]]
    {
        reportMissingFunction(rdram, ctx, targetPc, sourcePc, kind, debugName);

        const MissingFunctionPolicy policy = missingFunctionPolicy();
        if (policy == MissingFunctionPolicy::Stop)
        {
            requestStop();
            return false;
        }

        // [kimikiss-recomp] A missing *call* target must not yield at that
        // target: the scheduler checks hasFunction(ctx->pc) when it resumes and
        // marks the whole EE thread Dormant if the pc is not a recompiled
        // function. The guest reaches this with an indirect call through an
        // object slot that holds a table address, so skip the call and continue
        // at the fallthrough. Jumps still take the policy below.
        //
        // Clear v0 as well: the skipped callers in this game use the return
        // value as a "next node" pointer (e.g. 0x1037E0 -> 0x1037E4), and a
        // stale v0 turns the skip into an endless traversal of garbage nodes.
        SET_GPR_U32(ctx, 2, 0u);
        ctx->pc = fallthroughPc;
        return true;
    }

    // Every inter-function transfer is a deterministic EE safe point. Jumps
    // took theirs above; a valid call takes it here, after the missing-target
    // check so a skipped call cannot yield at an invalid pc.
    if (m_eeScheduler && m_eeScheduler->checkpointDue(EeScheduler::kGuestDispatchCycles))
    {
        return false;
    }

    pushDispatchPc(targetPc);
    targetFn = g_ps2RecompiledFunctionTable[slot];
    const uint32_t entryPc = ctx->pc;

    if (!s_anyDispatchDebug) [[likely]]
    {
        targetFn(rdram, ctx, this);
    }
    else
    {
        dispatchGuestBranchDebugCall(this, rdram, ctx, targetPc, sourcePc, isCall, targetFn);
    }

    if (isStopRequested() || ctx->pc == 0u)
    {
        return false;
    }

    if (ctx->pc == entryPc)
    {
        ctx->pc = fallthroughPc;
    }

    return ctx->pc == fallthroughPc;
}

void PS2Runtime::SignalException(R5900Context *ctx, PS2Exception exception)
{
    if (exception == EXCEPTION_INTEGER_OVERFLOW)
    {
        HandleIntegerOverflow(ctx);
        return;
    }

    raiseCop0Exception(ctx, static_cast<uint32_t>(exception),
                       exception == EXCEPTION_TLB_REFILL);
}

void PS2Runtime::executeVU0Microprogram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    (void)rdram;

    uint8_t *const vu0Code = m_memory.getVU0Code();
    uint8_t *const vu0Data = m_memory.getVU0Data();
    const uint32_t startPC = address & ~0x7u;

    if (!vu0Code || !vu0Data || startPC + 8u > PS2_VU0_CODE_SIZE)
    {
        seedVu0IdleSuccess(ctx);
        return;
    }

    m_vu0.reset();
    copyVu0ContextToState(ctx, m_vu0.state());
    m_vu0.execute(vu0Code, PS2_VU0_CODE_SIZE,
                  vu0Data, PS2_VU0_DATA_SIZE,
                  m_gs, &m_memory,
                  startPC, 0u, ctx->vu0_itop, 4096);
    copyVu0StateToContext(m_vu0.state(), ctx);
}

void PS2Runtime::vu0StartMicroProgram(uint8_t *rdram, R5900Context *ctx, uint32_t address)
{
    // VCALLMS and VCALLMSR both route here.
    executeVU0Microprogram(rdram, ctx, address);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx)
{
    handleSyscall(rdram, ctx, 0);
}

void PS2Runtime::handleSyscall(uint8_t *rdram, R5900Context *ctx, uint32_t encodedSyscallId)
{
    if (ctx->in_delay_slot)
    {
        throw std::runtime_error("Attempted to execute a syscall inside a branch delay slot! "
                                 "This breaks the atomic basic block model and is structurally unsupported by the emulator.");
    }

    const uint32_t syscallId = (encodedSyscallId != 0u)
                                   ? encodedSyscallId
                                   : getRegU32(ctx, 3); // $v1 / $3 is the EE kernel syscall number

    if (ps2_syscalls::dispatchNumericSyscall(syscallId, rdram, ctx, this))
    {
        return;
    }

    // God help you
    ps2_syscalls::TODO(rdram, ctx, this, encodedSyscallId);
}

void PS2Runtime::handleBreak(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_BREAKPOINT);
}

void PS2Runtime::drainCompletedDmacHandlers(uint8_t *rdram)
{
    for (uint32_t cause : m_memory.consumeCompletedDmacCauses())
    {
        ps2_syscalls::dispatchDmacHandlersForCause(rdram, this, cause);
    }
}

void PS2Runtime::handleTrap(uint8_t *rdram, R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_TRAP);
}

void PS2Runtime::handleTLBR(uint8_t *rdram, R5900Context *ctx)
{
    uint32_t vpn = 0;
    uint32_t pfn = 0;
    uint32_t mask = 0;
    bool valid = false;

    const uint32_t index = ctx->cop0_index & 0x3Fu;
    if (!m_memory.tlbRead(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Preserve low ASID bits in EntryHi.
    ctx->cop0_entryhi = (ctx->cop0_entryhi & 0x00000FFFu) | (vpn & 0xFFFFF000u);
    ctx->cop0_entrylo0 = (ctx->cop0_entrylo0 & ~0x03FFFFC2u) |
                         ((pfn & 0x000FFFFFu) << 6) |
                         (valid ? 0x2u : 0u);
    ctx->cop0_pagemask = mask & 0x01FFE000u;
}

void PS2Runtime::handleTLBWI(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t index = ctx->cop0_index & 0x3Fu;
    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(index, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
    }
}

void PS2Runtime::handleTLBWR(uint8_t *rdram, R5900Context *ctx)
{
    const uint32_t entryCount = static_cast<uint32_t>(m_memory.tlbEntryCount());
    if (entryCount == 0)
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    const uint32_t wired = std::min(ctx->cop0_wired, entryCount - 1);
    uint32_t random = ctx->cop0_random % entryCount;
    if (random < wired)
    {
        random = wired;
    }

    const uint32_t vpn = ctx->cop0_entryhi & 0xFFFFF000u;
    const uint32_t pfn = (ctx->cop0_entrylo0 >> 6) & 0x000FFFFFu;
    const uint32_t mask = ctx->cop0_pagemask & 0x01FFE000u;
    const bool valid = (ctx->cop0_entrylo0 & 0x2u) != 0u;

    if (!m_memory.tlbWrite(random, vpn, pfn, mask, valid))
    {
        raiseCop0Exception(ctx, EXCEPTION_RESERVED_INSTRUCTION);
        return;
    }

    // Keep COP0 bookkeeping in sync with the selected slot.
    ctx->cop0_index = (ctx->cop0_index & ~0x3Fu) | (random & 0x3Fu);
    ctx->cop0_random = (random <= wired) ? (entryCount - 1) : (random - 1);
}

void PS2Runtime::handleTLBP(uint8_t *rdram, R5900Context *ctx)
{
    const int32_t index = m_memory.tlbProbe(ctx->cop0_entryhi & 0xFFFFF000u);
    if (index >= 0)
    {
        ctx->cop0_index = (ctx->cop0_index & ~0x8000003Fu) |
                          (static_cast<uint32_t>(index) & 0x3Fu);
    }
    else
    {
        // MIPS sets probe failure bit (P) in Index[31].
        ctx->cop0_index |= 0x80000000u;
    }
}

void PS2Runtime::clearLLBit(R5900Context *ctx)
{
    // LL/SC reservation is tracked separately from COP0 Status.
    ctx->llbit = 0;
    ctx->lladdr = 0;
}

uint32_t PS2Runtime::alignGuestHeapValue(uint32_t value, uint32_t alignment)
{
    if (alignment == 0)
    {
        return value;
    }

    const uint32_t mask = alignment - 1u;
    if (value > (std::numeric_limits<uint32_t>::max() - mask))
    {
        return std::numeric_limits<uint32_t>::max();
    }
    return (value + mask) & ~mask;
}

bool PS2Runtime::isGuestHeapAlignmentValid(uint32_t alignment)
{
    return alignment != 0u && (alignment & (alignment - 1u)) == 0u;
}

uint32_t PS2Runtime::normalizeGuestHeapAlignment(uint32_t alignment)
{
    if (!isGuestHeapAlignmentValid(alignment))
    {
        return kGuestHeapDefaultAlignment;
    }
    return std::max(alignment, kGuestHeapDefaultAlignment);
}

uint32_t PS2Runtime::clampGuestHeapBase(uint32_t guestBase) const
{
    uint32_t normalized = guestBase;
    if (normalized >= PS2_RAM_SIZE)
    {
        normalized &= PS2_RAM_MASK;
    }
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    return std::min(normalized, hardLimit);
}

uint32_t PS2Runtime::clampGuestHeapLimit(uint32_t guestLimit) const
{
    const uint32_t hardLimit = std::min(kGuestHeapHardLimit, PS2_RAM_SIZE);
    if (guestLimit == 0u || guestLimit > hardLimit)
    {
        return hardLimit;
    }
    return guestLimit;
}

void PS2Runtime::resetGuestHeapLocked(uint32_t guestBase, uint32_t guestLimit)
{
    uint32_t base = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    uint32_t limit = clampGuestHeapLimit(guestLimit);
    if (base == 0u)
    {
        const uint32_t fallbackBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
        base = alignGuestHeapValue(clampGuestHeapBase(fallbackBase), kGuestHeapDefaultAlignment);
    }

    if (limit <= base)
    {
        base = alignGuestHeapValue(clampGuestHeapBase(m_guestHeapSuggestedBase), kGuestHeapDefaultAlignment);
        limit = clampGuestHeapLimit(0u);
    }

    if (limit <= base)
    {
        base = 0u;
        limit = 0u;
    }

    m_guestHeapBlocks.clear();
    if (limit > base)
    {
        m_guestHeapBlocks.push_back({base, limit - base, true});
    }

    m_guestHeapBase = base;
    m_guestHeapEnd = base;
    m_guestHeapLimit = limit;
    m_guestHeapConfigured = true;
}

void PS2Runtime::ensureGuestHeapInitializedLocked()
{
    if (m_guestHeapConfigured)
    {
        return;
    }

    const uint32_t suggested = (m_guestHeapSuggestedBase == 0u) ? kGuestHeapDefaultBase : m_guestHeapSuggestedBase;
    resetGuestHeapLocked(suggested, clampGuestHeapLimit(0u));
}

int32_t PS2Runtime::findGuestHeapBlockIndexLocked(uint32_t guestAddr) const
{
    const uint32_t normalizedAddr = guestAddr & PS2_RAM_MASK;
    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock &block = m_guestHeapBlocks[i];
        if (!block.free && block.addr == normalizedAddr)
        {
            return static_cast<int32_t>(i);
        }
    }
    return -1;
}

uint32_t PS2Runtime::allocateGuestBlockLocked(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    // [kimikiss-recomp] Reserve >=8 bytes trailing guard after every guest heap
    // block, matching PS2 dlmalloc's inter-chunk metadata separation so benign 1-byte
    // off-by-one NUL writes (e.g. KimiKiss 0x101728 malloc(strlen(s)) + strcpy) do
    // not touch the adjacent allocation and fuse "GRAPH\GRAPH1.ARCGRAPH\GRAPH2.ARC".
    constexpr uint32_t kGuestHeapInterBlockGuard = 8u;
    if (size > (std::numeric_limits<uint32_t>::max() - (kGuestHeapInterBlockGuard + kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t allocSize = alignGuestHeapValue(size + kGuestHeapInterBlockGuard, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    for (size_t i = 0; i < m_guestHeapBlocks.size(); ++i)
    {
        const GuestHeapBlock block = m_guestHeapBlocks[i];
        if (!block.free)
        {
            continue;
        }

        const uint64_t blockStart = block.addr;
        const uint64_t blockEnd = blockStart + static_cast<uint64_t>(block.size);
        const uint32_t alignedAddr = alignGuestHeapValue(block.addr, normalizedAlignment);
        if (alignedAddr < block.addr)
        {
            continue;
        }

        const uint64_t alignedStart = alignedAddr;
        if (alignedStart > blockEnd)
        {
            continue;
        }

        const uint64_t allocEnd = alignedStart + static_cast<uint64_t>(allocSize);
        if (allocEnd > blockEnd)
        {
            continue;
        }

        const uint32_t prefixSize = static_cast<uint32_t>(alignedStart - blockStart);
        const uint32_t suffixSize = static_cast<uint32_t>(blockEnd - allocEnd);

        std::vector<GuestHeapBlock> replacement;
        replacement.reserve(3);
        if (prefixSize > 0u)
        {
            replacement.push_back({block.addr, prefixSize, true});
        }
        replacement.push_back({alignedAddr, allocSize, false});
        if (suffixSize > 0u)
        {
            replacement.push_back({static_cast<uint32_t>(allocEnd), suffixSize, true});
        }

        m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
        m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i),
                                 replacement.begin(),
                                 replacement.end());

        m_guestHeapEnd = std::max(m_guestHeapEnd, static_cast<uint32_t>(allocEnd));
        return alignedAddr;
    }

    return 0u;
}

void PS2Runtime::coalesceGuestHeapLocked()
{
    if (m_guestHeapBlocks.empty())
    {
        return;
    }

    size_t i = 1;
    while (i < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &prev = m_guestHeapBlocks[i - 1];
        GuestHeapBlock &curr = m_guestHeapBlocks[i];
        const uint64_t prevEnd = static_cast<uint64_t>(prev.addr) + static_cast<uint64_t>(prev.size);
        if (prev.free && curr.free && prevEnd == curr.addr)
        {
            prev.size += curr.size;
            m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(i));
            continue;
        }
        ++i;
    }
}

void PS2Runtime::freeGuestBlockLocked(uint32_t guestAddr)
{
    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    // [kimikiss-recomp] PS2X_TRACE_GUEST_HEAP=1: every tracked free.
    static const bool traceGuestHeap = std::getenv("PS2X_TRACE_GUEST_HEAP") != nullptr;
    if (traceGuestHeap && guestAddr >= 0x01000000u)
        std::fprintf(stderr, "[gheap] free 0x%08X index=%d\n", guestAddr, index);
    // Large frees are rare; show them under the heap trace so a missing
    // image/file-buffer release is visible without the full per-free log.
    if (traceGuestHeap && index >= 0 && m_guestHeapBlocks[static_cast<size_t>(index)].size >= 0x00100000u)
        std::fprintf(stderr, "[gheap] free large 0x%08X size=0x%08X\n",
                     guestAddr, m_guestHeapBlocks[static_cast<size_t>(index)].size);
    else if (traceGuestHeap && index < 0 && guestAddr >= 0x00100000u)
        std::fprintf(stderr, "[gheap] free UNMATCHED 0x%08X\n", guestAddr);
    if (index < 0)
    {
        return;
    }

    m_guestHeapBlocks[static_cast<size_t>(index)].free = true;
    coalesceGuestHeapLocked();
}

void PS2Runtime::configureGuestHeap(uint32_t guestBase, uint32_t guestLimit)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    uint32_t normalizedBase = alignGuestHeapValue(clampGuestHeapBase(guestBase), kGuestHeapDefaultAlignment);
    if (normalizedBase == 0u)
    {
        normalizedBase = (m_guestHeapSuggestedBase != 0u) ? m_guestHeapSuggestedBase : kGuestHeapDefaultBase;
    }
    m_guestHeapSuggestedBase = normalizedBase;
    resetGuestHeapLocked(normalizedBase, guestLimit);
}

uint32_t PS2Runtime::guestMalloc(uint32_t size, uint32_t alignment)
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    // [kimikiss-recomp] Opt-in guest heap trace:
    //   PS2X_TRACE_GUEST_HEAP=1
    // The SCRIPT.IMG path allocates a 1.85 MB file buffer and then a 4.2 MB
    // decompression buffer. If the second allocation returns the first block,
    // the decompressor runs in place and destroys its own input, which is what
    // starves the SCF class compiler.
    static const bool traceGuestHeap = std::getenv("PS2X_TRACE_GUEST_HEAP") != nullptr;
    if (traceGuestHeap && size >= 0x10000u)
    {
        std::fprintf(stderr, "[gheap] malloc size=0x%08X align=0x%08X blocks=%zu:", size, alignment, m_guestHeapBlocks.size());
        for (size_t i = 0; i < m_guestHeapBlocks.size() && i < 12u; ++i)
        {
            const GuestHeapBlock &b = m_guestHeapBlocks[i];
            std::fprintf(stderr, " [%zu]%08X+%08X%s", i, b.addr, b.size, b.free ? "f" : "U");
        }
        std::fprintf(stderr, "\n");
    }
    const uint32_t result = allocateGuestBlockLocked(size, alignment);
    if (result == 0u && size >= 0x10000u)
    {
        // [kimikiss-recomp] A large guest allocation failed: summarize the
        // free list so fragmentation can be told apart from an exhausted heap.
        uint64_t totalFree = 0u;
        uint32_t largestFree = 0u;
        uint32_t largestFreeAddr = 0u;
        for (const GuestHeapBlock &b : m_guestHeapBlocks)
        {
            if (!b.free)
                continue;
            totalFree += b.size;
            if (b.size > largestFree)
            {
                largestFree = b.size;
                largestFreeAddr = b.addr;
            }
        }
        std::fprintf(stderr,
                     "[gheap] FAILED size=0x%08X align=0x%08X blocks=%zu totalFree=0x%llX largestFree=0x%08X@0x%08X\n",
                     size, alignment, m_guestHeapBlocks.size(),
                     static_cast<unsigned long long>(totalFree), largestFree, largestFreeAddr);
        uint32_t shown = 0u;
        for (const GuestHeapBlock &b : m_guestHeapBlocks)
        {
            if (!b.free || b.size < 0x8000u)
                continue;
            std::fprintf(stderr, "[gheap]   free 0x%08X+0x%08X\n", b.addr, b.size);
            if (++shown >= 12u)
                break;
        }
        // Largest live blocks: tells a real working set apart from a leak.
        struct UsedBlock
        {
            uint32_t addr;
            uint32_t size;
        };
        UsedBlock topUsed[10]{};
        uint32_t topUsedCount = 0u;
        for (const GuestHeapBlock &b : m_guestHeapBlocks)
        {
            if (b.free || b.size < 0x8000u)
                continue;
            uint32_t pos = topUsedCount;
            while (pos > 0u && topUsed[pos - 1u].size < b.size)
                --pos;
            if (pos >= 10u)
                continue;
            const uint32_t moveEnd = (topUsedCount < 10u) ? topUsedCount : 9u;
            for (uint32_t i = moveEnd; i > pos; --i)
                topUsed[i] = topUsed[i - 1u];
            topUsed[pos] = UsedBlock{b.addr, b.size};
            if (topUsedCount < 10u)
                ++topUsedCount;
        }
        for (uint32_t i = 0u; i < topUsedCount; ++i)
            std::fprintf(stderr, "[gheap]   used 0x%08X+0x%08X\n", topUsed[i].addr, topUsed[i].size);
    }
    if (traceGuestHeap && size >= 0x10000u)
    {
        std::fprintf(stderr, "[gheap] malloc size=0x%08X -> 0x%08X blocks=%zu:", size, result, m_guestHeapBlocks.size());
        for (size_t i = 0; i < m_guestHeapBlocks.size() && i < 12u; ++i)
        {
            const GuestHeapBlock &b = m_guestHeapBlocks[i];
            std::fprintf(stderr, " [%zu]%08X+%08X%s", i, b.addr, b.size, b.free ? "f" : "U");
        }
        std::fprintf(stderr, "\n");
    }
    return result;
}

uint32_t PS2Runtime::guestCalloc(uint32_t count, uint32_t size, uint32_t alignment)
{
    if (count == 0u || size == 0u)
    {
        return 0u;
    }
    if (count > (std::numeric_limits<uint32_t>::max() / size))
    {
        return 0u;
    }

    const uint32_t totalSize = count * size;
    const uint32_t guestAddr = guestMalloc(totalSize, alignment);
    if (guestAddr != 0u)
    {
        uint8_t *rdram = m_memory.getRDRAM();
        if (rdram)
        {
            uint32_t physAddr = guestAddr & PS2_RAM_MASK;
            if (physAddr + totalSize <= PS2_RAM_SIZE)
                std::memset(rdram + physAddr, 0, totalSize);
        }
    }

    return guestAddr;
}

uint32_t PS2Runtime::guestRealloc(uint32_t guestAddr, uint32_t newSize, uint32_t alignment)
{
    if (guestAddr == 0u)
    {
        return guestMalloc(newSize, alignment);
    }
    if (newSize == 0u)
    {
        guestFree(guestAddr);
        return 0u;
    }

    constexpr uint32_t kGuestHeapInterBlockGuard = 8u;
    if (newSize > (std::numeric_limits<uint32_t>::max() - (kGuestHeapInterBlockGuard + kGuestHeapDefaultAlignment - 1u)))
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t requestedSize = alignGuestHeapValue(newSize + kGuestHeapInterBlockGuard, kGuestHeapDefaultAlignment);

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();

    const int32_t index = findGuestHeapBlockIndexLocked(guestAddr);
    if (index < 0)
    {
        return 0u;
    }

    const size_t blockIndex = static_cast<size_t>(index);
    const uint32_t oldAddr = m_guestHeapBlocks[blockIndex].addr;
    const uint32_t oldSize = m_guestHeapBlocks[blockIndex].size;

    if (requestedSize <= oldSize)
    {
        if (requestedSize < oldSize)
        {
            const uint32_t tailAddr = oldAddr + requestedSize;
            const uint32_t tailSize = oldSize - requestedSize;
            m_guestHeapBlocks[blockIndex].size = requestedSize;
            m_guestHeapBlocks.insert(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u),
                                     GuestHeapBlock{tailAddr, tailSize, true});
            coalesceGuestHeapLocked();
        }
        return oldAddr;
    }

    if (blockIndex + 1u < m_guestHeapBlocks.size())
    {
        GuestHeapBlock &next = m_guestHeapBlocks[blockIndex + 1u];
        const uint64_t blockEnd = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].addr) +
                                  static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size);
        if (next.free && blockEnd == next.addr)
        {
            const uint64_t combined = static_cast<uint64_t>(m_guestHeapBlocks[blockIndex].size) +
                                      static_cast<uint64_t>(next.size);
            if (combined >= requestedSize)
            {
                const uint32_t extraNeeded = requestedSize - m_guestHeapBlocks[blockIndex].size;
                m_guestHeapBlocks[blockIndex].size = requestedSize;
                if (next.size == extraNeeded)
                {
                    m_guestHeapBlocks.erase(m_guestHeapBlocks.begin() + static_cast<std::ptrdiff_t>(blockIndex + 1u));
                }
                else
                {
                    next.addr += extraNeeded;
                    next.size -= extraNeeded;
                }
                m_guestHeapEnd = std::max(m_guestHeapEnd, oldAddr + requestedSize);
                return oldAddr;
            }
        }
    }

    const uint32_t newAddr = allocateGuestBlockLocked(newSize, normalizedAlignment);
    if (newAddr == 0u)
    {
        return 0u;
    }

    uint8_t *rdram = m_memory.getRDRAM();
    if (rdram)
    {
        const uint32_t copyBytes = std::min(oldSize, newSize);
        uint32_t dstPhys = newAddr & PS2_RAM_MASK;
        uint32_t srcPhys = oldAddr & PS2_RAM_MASK;
        if (dstPhys + copyBytes <= PS2_RAM_SIZE && srcPhys + copyBytes <= PS2_RAM_SIZE)
            std::memmove(rdram + dstPhys, rdram + srcPhys, copyBytes);
    }

    freeGuestBlockLocked(oldAddr);
    return newAddr;
}

void PS2Runtime::guestFree(uint32_t guestAddr)
{
    if (guestAddr == 0u)
    {
        return;
    }

    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    ensureGuestHeapInitializedLocked();
    freeGuestBlockLocked(guestAddr);
}

uint32_t PS2Runtime::guestHeapBase() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapBase : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapEnd() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapEnd : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::guestHeapLimit() const
{
    std::lock_guard<std::mutex> lock(m_guestHeapMutex);
    return m_guestHeapConfigured ? m_guestHeapLimit : m_guestHeapSuggestedBase;
}

uint32_t PS2Runtime::reserveAsyncCallbackStack(uint32_t size, uint32_t alignment)
{
    if (size == 0u)
    {
        return 0u;
    }

    const uint32_t normalizedAlignment = normalizeGuestHeapAlignment(alignment);
    const uint32_t allocSize = alignGuestHeapValue(size, kGuestHeapDefaultAlignment);
    if (allocSize == 0u)
    {
        return 0u;
    }

    std::lock_guard<std::mutex> lock(m_asyncCallbackStackMutex);
    uint32_t top = m_asyncCallbackStackTop;
    if (top > PS2_RAM_SIZE)
    {
        top = PS2_RAM_SIZE;
    }
    top &= ~(kGuestHeapDefaultAlignment - 1u);

    if (top <= allocSize)
    {
        return 0u;
    }

    uint32_t base = top - allocSize;
    base &= ~(normalizedAlignment - 1u);
    if (base < m_asyncCallbackStackFloor || base >= top)
    {
        return 0u;
    }

    m_asyncCallbackStackTop = base;
    return top - 0x10u;
}

uint8_t PS2Runtime::Load8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (m_eeScheduler && isEeTimerOrGifStatAddress(vaddr))
    {
        m_eeScheduler->flushEeTimersIfExecutor();
    }
    try
    {
        return m_memory.read8(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint16_t PS2Runtime::Load16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (m_eeScheduler && isEeTimerOrGifStatAddress(vaddr))
    {
        m_eeScheduler->flushEeTimersIfExecutor();
    }
    try
    {
        return m_memory.read16(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint32_t PS2Runtime::Load32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (m_eeScheduler && isEeTimerOrGifStatAddress(vaddr))
    {
        m_eeScheduler->flushEeTimersIfExecutor();
    }
    try
    {
        return m_memory.read32(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

uint64_t PS2Runtime::Load64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    if (m_eeScheduler && isEeTimerOrGifStatAddress(vaddr))
    {
        m_eeScheduler->flushEeTimersIfExecutor();
    }
    try
    {
        return m_memory.read64(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return 0;
    }
}

__m128i PS2Runtime::Load128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr)
{
    try
    {
        return m_memory.read128(vaddr);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_LOAD);
        return _mm_setzero_si128();
    }
}

void PS2Runtime::Store8(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint8_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 1u, value, 0u, "WRITE8", ctx);
    if (m_eeScheduler && isEeTimerOrGifStatAddress(vaddr))
    {
        m_eeScheduler->flushEeTimersIfExecutor();
    }
    try
    {
        m_memory.write8(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store16(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint16_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 2u, value, 0u, "WRITE16", ctx);
    if (m_eeScheduler && isEeTimerOrGifStatAddress(vaddr))
    {
        m_eeScheduler->flushEeTimersIfExecutor();
    }
    try
    {
        m_memory.write16(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store32(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint32_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 4u, value, 0u, "WRITE32", ctx);
    if (m_eeScheduler && isEeTimerOrGifStatAddress(vaddr))
    {
        m_eeScheduler->flushEeTimersIfExecutor();
    }
    try
    {
        m_memory.write32(vaddr, value);
        drainCompletedDmacHandlers(rdram);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store64(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, uint64_t value)
{
    ps2TraceGuestWrite(rdram, vaddr, 8u, value, 0u, "WRITE64", ctx);
    if (m_eeScheduler && isEeTimerOrGifStatAddress(vaddr))
    {
        m_eeScheduler->flushEeTimersIfExecutor();
    }
    try
    {
        m_memory.write64(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::Store128(uint8_t *rdram, R5900Context *ctx, uint32_t vaddr, __m128i value)
{
    if (g_ps2GuestWriteWatch.enabled) [[unlikely]]
    {
        alignas(16) uint64_t _parts[2];
        _mm_storeu_si128(reinterpret_cast<__m128i *>(_parts), value);
        ps2TraceGuestWrite(rdram, vaddr, 16u, _parts[0], _parts[1], "WRITE128", ctx);
    }
    try
    {
        m_memory.write128(vaddr, value);
    }
    catch (const std::exception &)
    {
        SignalException(ctx, EXCEPTION_ADDRESS_ERROR_STORE);
    }
}

void PS2Runtime::kickGifDmaChainFromMMIO(uint8_t *rdram,
                                         R5900Context *ctx,
                                         uint32_t dPcrValue,
                                         uint32_t dStatValue,
                                         uint32_t tadr,
                                         uint32_t chcr)
{
    constexpr uint32_t D_PCR = 0x1000E020u;
    constexpr uint32_t D_STAT = 0x1000E010u;
    constexpr uint32_t GIF_TADR = 0x1000A030u;
    constexpr uint32_t GIF_CHCR = 0x1000A000u;

    ps2TraceGuestWrite(rdram, D_PCR, 4u, dPcrValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_PCR, dPcrValue);
    ps2TraceGuestWrite(rdram, D_STAT, 4u, dStatValue, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(D_STAT, dStatValue);
    ps2TraceGuestWrite(rdram, GIF_TADR, 4u, tadr, 0u, "WRITE32", ctx);
    m_memory.writeIORegister(GIF_TADR, tadr);
    ps2TraceGuestWrite(rdram, GIF_CHCR, 4u, chcr, 0u, "WRITE32", ctx);
    if (m_memory.tryProcessNativeGifImageUploadChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    if (m_memory.tryProcessNativeGifPackedChain(m_gs, tadr, chcr))
    {
        drainCompletedDmacHandlers(rdram);
        return;
    }
    m_memory.writeIORegister(GIF_CHCR, chcr);
    m_memory.processPendingTransfers();
    drainCompletedDmacHandlers(rdram);
}

void PS2Runtime::requestStop()
{
    m_stopRequested.store(true, std::memory_order_relaxed);
    if (m_eeScheduler)
    {
        m_eeScheduler->requestStop();
    }
}

bool PS2Runtime::isStopRequested() const
{
    return m_stopRequested.load(std::memory_order_relaxed);
}

EeScheduler &PS2Runtime::eeScheduler()
{
    return *m_eeScheduler;
}

const EeScheduler &PS2Runtime::eeScheduler() const
{
    return *m_eeScheduler;
}

void PS2Runtime::postEeEvent(EeEvent event)
{
    m_eeScheduler->postEvent(event);
}

bool PS2Runtime::eeCheckpointDue(uint32_t cycles) noexcept
{
    return m_eeScheduler->checkpointDue(cycles);
}

[[noreturn]] void PS2Runtime::eeWaitVSyncTicks(uint32_t ticks, uint32_t resumePc)
{
    const uint64_t currentTick = m_eeScheduler->currentVSyncTick();
    const uint64_t waitTicks = std::max<uint64_t>(1u, ticks);
    m_eeScheduler->waitVSync(currentTick + waitTicks - 1u,
                             0,
                             [resumePc](R5900Context &context)
                             {
                                 context.pc = resumePc;
                             });
}

void PS2Runtime::addEeExitHandler(int threadId, uint32_t function, uint32_t argument)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers[threadId].push_back({function, argument});
}

std::vector<PS2Runtime::EeExitHandlerRegistration> PS2Runtime::takeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    auto it = m_eeExitHandlers.find(threadId);
    if (it == m_eeExitHandlers.end())
    {
        return {};
    }
    auto handlers = std::move(it->second);
    m_eeExitHandlers.erase(it);
    return handlers;
}

void PS2Runtime::removeEeExitHandlers(int threadId)
{
    std::lock_guard lock(m_eeKernelStateMutex);
    m_eeExitHandlers.erase(threadId);
}

bool PS2Runtime::findEeSyscallOverride(uint32_t syscallNumber, uint32_t &handler) const
{
    std::lock_guard lock(m_eeKernelStateMutex);
    const auto it = m_eeSyscallOverrides.find(syscallNumber);
    if (it == m_eeSyscallOverrides.end())
    {
        return false;
    }
    handler = it->second;
    return true;
}

void PS2Runtime::setEeSyscallOverride(uint8_t *rdram, uint32_t syscallNumber, uint32_t handler)
{
    constexpr uint32_t kTableBase = 0x80011F80u & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
    const int64_t address = static_cast<int64_t>(kTableBase) + offset;

    std::lock_guard lock(m_eeKernelStateMutex);
    if (handler == 0u)
    {
        m_eeSyscallOverrides.erase(syscallNumber);
    }
    else
    {
        m_eeSyscallOverrides[syscallNumber] = handler;
    }
    if (!rdram || address < 0 || address + 4 > kMirrorLimit)
    {
        return;
    }
    const uint32_t guestAddress = static_cast<uint32_t>(address);
    std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
    if (handler == 0u)
    {
        m_eeSyscallMirrorAddresses.erase(guestAddress);
    }
    else
    {
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::initializeEeKernelState(uint8_t *rdram)
{
    if (!rdram)
    {
        return;
    }
    constexpr uint32_t kTableGuestBase = 0x80011F80u;
    constexpr uint32_t kTableBase = kTableGuestBase & 0x1FFFFFFFu;
    constexpr uint32_t kMirrorLimit = 0x00080000u;
    constexpr uint32_t kProbeBase = 0x000002F0u;

    std::lock_guard lock(m_eeKernelStateMutex);
    for (const uint32_t address : m_eeSyscallMirrorAddresses)
    {
        const uint32_t zero = 0u;
        std::memcpy(rdram + address, &zero, sizeof(zero));
    }
    m_eeSyscallMirrorAddresses.clear();
    const uint32_t high = kTableGuestBase >> 16;
    const uint32_t low = kTableGuestBase & 0xFFFFu;
    std::memcpy(rdram + kProbeBase, &high, sizeof(high));
    std::memcpy(rdram + kProbeBase + 8u, &low, sizeof(low));
    m_eeSyscallMirrorAddresses.insert(kProbeBase);
    m_eeSyscallMirrorAddresses.insert(kProbeBase + 8u);

    for (const auto &[syscallNumber, handler] : m_eeSyscallOverrides)
    {
        const int64_t offset = static_cast<int64_t>(static_cast<int32_t>(syscallNumber)) * 4;
        const int64_t address = static_cast<int64_t>(kTableBase) + offset;
        if (address < 0 || address + 4 > kMirrorLimit)
        {
            continue;
        }
        const uint32_t guestAddress = static_cast<uint32_t>(address);
        std::memcpy(rdram + guestAddress, &handler, sizeof(handler));
        m_eeSyscallMirrorAddresses.insert(guestAddress);
    }
}

void PS2Runtime::HandleIntegerOverflow(R5900Context *ctx)
{
    raiseCop0Exception(ctx, EXCEPTION_INTEGER_OVERFLOW);
}

void PS2Runtime::run()
{
    m_stopRequested.store(false, std::memory_order_relaxed);
    ps2_stubs::resetSifState();
    resetIop();
    ps2_stubs::resetAudioStubState();
    ps2_stubs::resetMpegStubState();
    initializeEeKernelState(m_memory.getRDRAM());
    m_cpuContext.r[4] = _mm_setzero_si128();
    m_cpuContext.r[5] = _mm_setzero_si128();
    m_cpuContext.r[29] = _mm_set_epi64x(0, static_cast<int64_t>(PS2_RAM_SIZE - 0x10u));
    m_debugPc.store(m_cpuContext.pc, std::memory_order_relaxed);
    m_debugRa.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)), std::memory_order_relaxed);
    m_debugSp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[29], 0)), std::memory_order_relaxed);
    m_debugGp.store(static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[28], 0)), std::memory_order_relaxed);

    RUNTIME_LOG("Starting execution at address 0x" << std::hex << m_cpuContext.pc << std::dec);

    // [kimikiss-recomp] Only allocate the raylib OpenGL texture when not using
    // the direct Vulkan swapchain presenter.
    Texture2D frameTex{};
    bool hasRaylibFrameTex = false;
    if (!m_useVulkanSwapchain)
    {
        Image blank = GenImageColor(FB_WIDTH, FB_HEIGHT, BLANK);
        frameTex = LoadTextureFromImage(blank);
        UnloadImage(blank);
        SetTextureFilter(frameTex, TEXTURE_FILTER_BILINEAR);
        hasRaylibFrameTex = true;
    }

    std::atomic<bool> gameThreadFinished{false};

    std::thread gameThread([&]()
                           {
        ThreadNaming::SetCurrentThreadName("GameThread");
        try
        {
            m_eeScheduler->reset(m_memory.getRDRAM(), m_cpuContext);
            m_eeScheduler->run();
            uint32_t pc = m_debugPc.load(std::memory_order_relaxed);
            RUNTIME_LOG("Game thread returned. PC=0x" << std::hex << pc
                      << " RA=0x" << static_cast<uint32_t>(_mm_extract_epi32(m_cpuContext.r[31], 0)) << std::dec << std::endl);
        }
        catch (const std::exception &e)
        {
            std::cerr << "Error during program execution: " << e.what() << std::endl;
        }
        catch (...)
        {
            std::cerr << "Error during program execution: unknown exception" << std::endl;
        }
        ps2xHostExitTrace("game thread finished");
        gameThreadFinished.store(true, std::memory_order_release); });

    uint64_t tick = 0;
    while (!isStopRequested() && !gameThreadFinished.load(std::memory_order_acquire))
    {
        // [kimikiss-recomp] Opt-in cvFs / ADXF / SRD state dump (once per second):
        //   PS2X_TRACE_CVFS=1
        //
        // The boot thread blocks in 0x177230 polling the ADXF handle status byte
        // (handle+1) until it leaves 2. The ADXF "read" only arms state; the
        // transfer is advanced by the ADXT file-server pump (0x120A78), which
        // drives SRD (0x130368 -> 0x12FFA0 -> sceCdRead). This dump shows which
        // layer stops progressing.
        static const bool traceAdxt = std::getenv("PS2X_TRACE_ADXT") != nullptr;
        if (traceAdxt)
        {
            static uint32_t adxtTick = 0u;
            static uint64_t prevHash[10] = {};
            ++adxtTick;
            const uint8_t *rdram = m_memory.getRDRAM();
            auto r8 = [rdram](uint32_t a) -> uint32_t { return (a < PS2_RAM_SIZE) ? rdram[a] : 0u; };
            auto r32 = [rdram](uint32_t a) -> uint32_t {
                if (a + 3u >= PS2_RAM_SIZE) return 0u;
                uint32_t v = 0u;
                std::memcpy(&v, rdram + a, 4u);
                return v;
            };
            auto sjuniBytes = [&](uint32_t sjuni, uint32_t dir) -> uint32_t {
                if (!sjuni || sjuni + 0x28u >= PS2_RAM_SIZE) return 0xFFFFFFFFu;
                uint32_t sum = 0u;
                uint32_t node = r32(sjuni + 0x18u + dir * 4u);
                for (uint32_t hop = 0u; hop < 64u && node != 0u && node + 0x10u < PS2_RAM_SIZE; ++hop)
                {
                    sum += r32(node + 0xCu);
                    node = r32(node);
                }
                return sum;
            };
            for (uint32_t i = 1u; i < 8u; ++i)
            {
                const uint32_t b = 0x27D848u + i * 200u;
                if (r8(b) == 0u)
                    continue;
                const uint32_t st = r8(b + 1u);
                const uint32_t pend = r8(b + 0xACu);
                const uint32_t adxd = r32(b + 4u);
                const uint32_t adxf = r32(b + 8u);
                const uint32_t adxo = r32(b + 0xCu);
                const uint32_t sjOut = r32(b + 0x18u);
                const uint32_t adxdDec = adxd ? r32(adxd + 4u) : 0u;
                const uint32_t ahx = adxdDec ? r32(adxdDec + 0xB4u) : 0u;
                const uint32_t dma0 = adxo ? r32(adxo + 0x10u) : 0u;
                const uint32_t rnaCh = adxo ? r32(adxo + 8u) : 0u;
                const uint32_t eeSjUni = rnaCh ? r32(rnaCh + 8u) : 0u;
                const uint32_t iopSjFree = sjuniBytes(eeSjUni, 0u);
                const uint32_t iopSjData = sjuniBytes(eeSjUni, 1u);
                const uint32_t adxdSt = adxd ? r8(adxd + 1u) : 99u;
                const uint32_t decSt = adxdDec ? r32(adxdDec + 4u) : 99u;
                const uint32_t ahxSt = ahx ? r8(ahx + 9u) : 99u;
                const uint32_t adxfSt = adxf ? r8(adxf + 1u) : 99u;
                const uint32_t a50 = adxo ? r8(adxo + 0x50u) : 99u;
                const uint32_t a51 = adxo ? r8(adxo + 0x51u) : 99u;
                const uint32_t a58 = adxo ? r8(adxo + 0x58u) : 99u;
                const uint32_t a5a = adxo ? r8(adxo + 0x5Au) : 99u;
                const uint32_t a5b = adxo ? r8(adxo + 0x5Bu) : 99u;
                const uint32_t d1 = dma0 ? r8(dma0 + 1u) : 99u;
                const uint32_t d2 = dma0 ? r8(dma0 + 2u) : 99u;
                const int32_t vol = adxo ? static_cast<int32_t>(r32(adxo + 0x38u)) : -9999;
                const uint32_t iopH = adxo ? r32(adxo + 0x20u) : 0u;
                uint32_t iopFlush = 99u;
                uint32_t psmPlay = 99u;
                if (iopH != 0u)
                {
                    uint8_t iopHdr[16] = {};
                    if (readIopMemory(iopH, iopHdr, sizeof(iopHdr)))
                    {
                        iopFlush = iopHdr[1];
                        uint32_t psmPtr = 0u;
                        std::memcpy(&psmPtr, iopHdr + 12, 4u);
                        uint8_t psmHdr[4] = {};
                        if (psmPtr != 0u && readIopMemory(psmPtr, psmHdr, sizeof(psmHdr)))
                            psmPlay = psmHdr[1];
                    }
                }
                const uint64_t h = (uint64_t)st | ((uint64_t)pend << 4) | ((uint64_t)adxdSt << 8) |
                                   ((uint64_t)decSt << 12) | ((uint64_t)ahxSt << 16) | ((uint64_t)adxfSt << 20) |
                                   ((uint64_t)a50 << 24) | ((uint64_t)a51 << 28) | ((uint64_t)a58 << 32) |
                                   ((uint64_t)a5a << 36) | ((uint64_t)a5b << 40) | ((uint64_t)d1 << 44) |
                                   ((uint64_t)d2 << 48) | ((uint64_t)(iopFlush & 3u) << 52) |
                                   ((uint64_t)(psmPlay & 3u) << 54) | ((uint64_t)(vol & 0xFF) << 56);
                if (h != prevHash[i] || (adxtTick % 60u) == 0u)
                {
                    prevHash[i] = h;
                    const uint32_t sjBytes = sjOut ? r32(sjOut + 0x18u) : 0u;
                    const uint32_t dmaXferCnt = dma0 ? r32(dma0 + 0x2Cu) : 0u;
                    std::fprintf(stderr,
                                 "[adxt] t=%u #%u(0x%X) st=%u pend=%u err=%d | adxd(%u,dec=%u,ahx=%u) sj=0x%X "
                                 "| adxf(st=%u f=%u,%u,%u,%u,%u) | adxo(iopH=0x%X fl=%u psm=%u iopSj=0x%X/0x%X vol=%d/%d 50=%u/%u 58=%u 5b=%u/%u dma=%u/%u id=%u)\n",
                                 adxtTick, i, b, st, pend,
                                 static_cast<int16_t>(r32(b + 0x60u) & 0xFFFFu),
                                 adxdSt, decSt, ahxSt, sjBytes,
                                 adxfSt,
                                 adxf ? r8(adxf + 0x49u) : 99u, adxf ? r8(adxf + 0x4Au) : 99u,
                                 adxf ? r8(adxf + 0x4Bu) : 99u, adxf ? r8(adxf + 0x4Cu) : 99u,
                                 adxf ? r8(adxf + 0x4Du) : 99u,
                                 iopH, iopFlush, psmPlay, iopSjFree, iopSjData,
                                 vol, adxo ? static_cast<int32_t>(r32(adxo + 0x3Cu)) : -9999,
                                 a50, a51, a58, a5b, a5a, d1, d2, dmaXferCnt);
                }
            }
        }

        static const bool traceCvfs = std::getenv("PS2X_TRACE_CVFS") != nullptr;
        if (traceCvfs)
        {
            // Read the guest view of the file stack straight out of RDRAM. The
            // public PS2Memory accessors are avoided here because this runs on the
            // presentation thread while the guest is executing on the game thread.
            const uint8_t *rdram = m_memory.getRDRAM();
            auto cvfsU8 = [rdram](uint32_t address) -> uint32_t {
                return (address < PS2_RAM_SIZE) ? rdram[address] : 0u;
            };
            auto cvfsU32 = [rdram](uint32_t address) -> uint32_t {
                if (address + 3u >= PS2_RAM_SIZE)
                    return 0u;
                uint32_t value = 0u;
                std::memcpy(&value, rdram + address, sizeof(value));
                return value;
            };

            static uint32_t cvfsTick = 0;
            ++cvfsTick;
            if ((cvfsTick % 30u) == 0u || cvfsTick <= 3u)
            {
                std::ostringstream line;
                line << "[cvfs] t=" << cvfsTick;
                // SRD server object (0x287A58): +0 in-use, +1 stat, +2 state.
                line << " srd=" << cvfsU8(0x287A58u)
                     << "/" << cvfsU8(0x287A59u)
                     << "/" << cvfsU8(0x287A5Au)
                     << " srdBusy=" << cvfsU32(0x287A94u)
                     << " adxt=" << cvfsU32(0x27D800u)
                     << " cb=" << std::hex << cvfsU32(0x27D804u) << std::dec;
                // 16 ADXF handles at 0x2AA100, stride 0x34.
                line << " ref=" << cvfsU32(0x29A0F8u) << " adxf:";
                for (uint32_t i = 0; i < 16u; ++i)
                {
                    const uint32_t base = 0x29A100u + i * 0x34u;
                    const uint32_t stm = cvfsU32(base + 4u);
                    line << " #" << i
                         << "[stat=" << cvfsU8(base + 1u)
                         << " sub=" << cvfsU8(base + 2u)
                         << "/" << cvfsU8(base + 3u)
                         << " pos=0x" << std::hex << cvfsU32(base + 0x10u)
                         << std::dec
                         << " len=0x" << std::hex << cvfsU32(base + 0x18u)
                         << std::dec
                         << " size=0x" << std::hex << cvfsU32(base + 0x0Cu)
                         << std::dec
                         << " stm=0x" << std::hex << stm;
                    if (stm != 0u && stm < PS2_RAM_SIZE)
                    {
                        line << "(" << cvfsU8(stm + 1u)
                             << "," << cvfsU8(stm + 2u)
                             << "/" << cvfsU8(stm + 3u)
                             << ",p=0x" << cvfsU32(stm + 0x10u)
                             << ",r=0x" << cvfsU32(stm + 0x1Cu) << ")";
                    }
                    line << std::dec << "]";
                }
                line << " q=" << cvfsU32(0x29A968u)
                     << "/" << cvfsU32(0x29A96Cu)
                     << "/" << cvfsU32(0x29A970u)
                     << "/" << cvfsU32(0x29A974u);
                std::cerr << line.str() << std::endl;

                // [kimikiss-recomp] K2_Script VM state, so a stalled script can
                // be told apart from an idle one. See docs/GAME_INTERNALS.md for
                // what each global means.
                {
                    const uint32_t classDict = cvfsU32(0x2BF8B8u);
                    const uint32_t symbolTable = cvfsU32(0x2BF968u);
                    std::ostringstream vm;
                    vm << "[vm] procs=" << cvfsU32(0x2BF98Cu)
                       << " freeFrames=" << cvfsU32(0x2BFFE0u)
                       << " roots=" << cvfsU32(0x2BF8B4u)
                       << " classes=" << (classDict != 0u ? cvfsU32(classDict + 4u) : 0u)
                       << " symbols=" << (symbolTable != 0u ? cvfsU32(symbolTable + 4u) : 0u)
                       << " vtx=" << m_gs.vertexKickCount()
                       << " draws=" << m_gs.drawBatchCount()
                       << " gif=" << m_memory.gifCopyCount();
                    // Widget table at 0x291DA0: 16 records of 0x64 bytes; record[0]
                    // is the "live" flag the PS2RNA diff emitter tests.
                    uint32_t liveWidgets = 0u;
                    for (uint32_t i = 0u; i < 16u; ++i)
                    {
                        if (cvfsU32(0x291DA0u + i * 0x64u) == 1u)
                            ++liveWidgets;
                    }
                    vm << " widgets=" << liveWidgets
                       << " mode=" << cvfsU32(0x285E1Cu)
                       << " sched=" << g_vmSchedulerCalls.load(std::memory_order_relaxed)
                       << " sends=" << g_vmSendCalls.load(std::memory_order_relaxed);
                    {
                        const GSRegisters &gsRegs = m_memory.gs();
                        vm << " dispfb1=0x" << std::hex << gsRegs.dispfb1
                           << " display1=0x" << gsRegs.display1
                           << " dispfb2=0x" << gsRegs.dispfb2
                           << " display2=0x" << gsRegs.display2 << std::dec;
                    }
                    // [kimikiss-recomp] The process table is at 0x27AE68, not
                    // 0x28AE68: 0x115E3C materialises it as `lui 0x28;
                    // addiu -0x5198`, and the status array at 0x27B268. The old
                    // address was 0x10000 too high and always read zero.
                    vm << " cursor=" << cvfsU32(0x2BF988u)
                       << " ranFlag=" << cvfsU32(0x2BFAE0u)
                       << " taskCount=" << cvfsU32(0x2C06F0u)
                       << " taskSlots=" << cvfsU32(0x2C06F2u)
                       << " taskArray=0x" << std::hex << cvfsU32(0x2C06F8u) << std::dec;
                    {
                        // Per-process state: flags bit0 = runnable, +0xB4 = wait
                        // counter, +0x1C = pc, +0xB8 = saved pc offset.
                        uint32_t shownProcs = 0u;
                        for (uint32_t i = 0u; i < 32u && shownProcs < 32u; ++i)
                        {
                            const uint32_t proc = cvfsU32(0x27AE68u + i * 4u);
                            if (proc == 0u || proc + 0xC0u >= PS2_RAM_SIZE)
                                continue;
                            const uint32_t method = cvfsU32(proc + 0x0Cu);
                            vm << " p" << i
                               << "[fl=0x" << std::hex << cvfsU32(proc)
                               << " w=" << std::dec << cvfsU32(proc + 0xB4u)
                               << " pc=0x" << std::hex << cvfsU32(proc + 0x1Cu)
                               << " sav=0x" << cvfsU32(proc + 0xB8u)
                               << " m=0x" << method
                               << " code=0x" << (method != 0u && method + 0x10u < PS2_RAM_SIZE ? cvfsU32(method + 0x0Cu) : 0u);
                            // [kimikiss-recomp] First 32 bytecode bytes of the
                            // method, so a parked process can be matched against
                            // the decompressed SCF image offline.
                            {
                                const uint32_t codeBase =
                                    (method != 0u && method + 0x10u < PS2_RAM_SIZE) ? cvfsU32(method + 0x0Cu) : 0u;
                                vm << " b=";
                                if (codeBase != 0u && codeBase + 32u < PS2_RAM_SIZE)
                                {
                                    static const char *kHex = "0123456789ABCDEF";
                                    for (uint32_t b = 0u; b < 32u; ++b)
                                    {
                                        const uint8_t value = rdram[codeBase + b];
                                        vm << kHex[value >> 4] << kHex[value & 0xFu];
                                    }
                                }
                                else
                                {
                                    vm << "??";
                                }
                            }
                            vm << std::dec << "]";

                            // [kimikiss-recomp] The receiver ("self") is at
                            // process+0x28. Its slot block starts at self+8 and
                            // slot[0] is the word count, so slot n is at
                            // block+4+4n. Dumping the first slots shows the live
                            // fade/alpha fields of the object each process runs.
                            {
                                const uint32_t self = cvfsU32(proc + 0x28u);
                                vm << " self=0x" << std::hex << self;
                                if (self != 0u && self + 0x10u < PS2_RAM_SIZE)
                                {
                                    const uint32_t block = cvfsU32(self + 8u);
                                    vm << " tag=0x" << cvfsU32(self) << " blk=0x" << block;
                                    if (block != 0u && block + 0x40u < PS2_RAM_SIZE)
                                    {
                                        vm << " n=" << std::dec << cvfsU32(block) << " s:";
                                        for (uint32_t s = 0u; s < 10u; ++s)
                                        {
                                            vm << std::hex << " " << cvfsU32(block + 4u + s * 4u);
                                        }
                                    }
                                }
                                vm << std::dec;
                            }
                            ++shownProcs;
                        }
                        if (shownProcs == 0u)
                            vm << " pnone";
                    }
                    vm << " frames:";
                    uint32_t shown = 0u;
                    for (uint32_t i = 0u; i < 16u && shown < 4u; ++i)
                    {
                        // [kimikiss-recomp] 0x3CC448 stores frame *indices* into
                        // the 0x2C0848 pool (256 x 0x10BC), not frame pointers.
                        const uint32_t frameIndex = cvfsU32(0x3CC448u + i * 4u);
                        if (frameIndex >= 256u)
                            continue;
                        const uint32_t frame = 0x2C0848u + frameIndex * 0x10BCu;
                        if (frame + 0xBCu >= PS2_RAM_SIZE)
                            continue;
                        vm << " #" << i
                           << "[idx=" << frameIndex
                           << " flags=0x" << std::hex << cvfsU32(frame)
                           << " pc=0x" << cvfsU32(frame + 0x1Cu)
                           << " sav=0x" << cvfsU32(frame + 0xB8u)
                           << std::dec << "]";
                        ++shown;
                    }
                    if (shown == 0u)
                        vm << " none";
                    std::cerr << vm.str() << std::endl;

                    // [kimikiss-recomp] PS2X_TRACE_CVFS=1: the 16-object update
                    // list that 0x10BA50 walks every frame (vtable+0x18). If a
                    // fade/screen updater lives here, this shows whether it is
                    // registered and what its update method is.
                    {
                        std::ostringstream up;
                        up << "[upd]";
                        for (uint32_t i = 0u; i < 16u; ++i)
                        {
                            const uint32_t obj = cvfsU32(0x1E2EC0u + i * 4u);
                            const uint32_t vtbl = (obj != 0u && obj + 4u < PS2_RAM_SIZE) ? cvfsU32(obj) : 0u;
                            const uint32_t meth = (vtbl != 0u && vtbl + 0x1Cu < PS2_RAM_SIZE) ? cvfsU32(vtbl + 0x18u) : 0u;
                            up << " " << std::hex << obj << "/" << vtbl << "@" << meth;
                        }
                        std::cerr << up.str() << std::endl;
                    }
                    // [kimikiss-recomp] PS2X_TRACE_CVFS=1: the 16 special
                    // selectors (0x10..0x1F dispatch) that 0x114348 installs at
                    // 0x3CC848. isFade uses selector 0x19, so a wrong entry here
                    // would make every fade comparison wrong.
                    {
                        std::ostringstream sel;
                        sel << "[sel]";
                        for (uint32_t i = 0u; i < 16u; ++i)
                        {
                            const uint32_t sym = cvfsU32(0x3CC848u + i * 4u);
                            char name[32] = {0};
                            if (sym != 0u && sym + 0x10u < PS2_RAM_SIZE)
                            {
                                uint32_t chars = cvfsU32(sym + 0x0Cu);
                                if (chars == 0u || chars + 4u >= PS2_RAM_SIZE || rdram[chars] == 0u)
                                {
                                    // 0x113F38 returns a 0x300 wrapper: +8 -> block,
                                    // block+4 -> symbol, symbol+0xC -> chars.
                                    const uint32_t block = cvfsU32(sym + 8u);
                                    if (block != 0u && block + 8u < PS2_RAM_SIZE)
                                        chars = cvfsU32(cvfsU32(block + 4u) + 0x0Cu);
                                }
                                if (chars != 0u && chars + 24u < PS2_RAM_SIZE)
                                {
                                    for (uint32_t c = 0u; c < 23u; ++c)
                                    {
                                        const uint8_t ch = rdram[chars + c];
                                        if (ch == 0u)
                                            break;
                                        name[c] = static_cast<char>(ch);
                                    }
                                }
                            }
                            sel << " " << std::hex << (0x10u + i) << "=0x" << sym << ":" << name;
                        }
                        std::cerr << sel.str() << std::endl;
                    }
                    // [kimikiss-recomp] PS2X_TRACE_CALLTIME=1: what the
                    // boot/script thread loop spends its time in. Counters are
                    // reset every dump so the window is the last interval.
                    if (std::getenv("PS2X_TRACE_CALLTIME") != nullptr)
                    {
                        std::ostringstream ct;
                        ct << "[calltime]";
                        for (CallTimeSlot &slot : g_callTimeSlots)
                        {
                            const uint64_t avgUs = (slot.calls != 0u) ? (slot.totalNs / slot.calls / 1000u) : 0u;
                            ct << " " << slot.name << "=" << slot.calls
                               << "/avg" << avgUs << "us/max" << (slot.maxNs / 1000u) << "us";
                            slot.calls = 0u;
                            slot.totalNs = 0u;
                            slot.maxNs = 0u;
                        }
                        std::cerr << ct.str() << std::endl;
                    }
                }

                // Thread table snapshot: where each EE thread currently sits.
                const auto eeSnapshot = m_eeScheduler->snapshot();
                for (const EeThreadSnapshot &thread : eeSnapshot.threads)
                {
                    const char *status = "?";
                    switch (thread.status)
                    {
                    case EeThreadStatus::Running: status = "Run"; break;
                    case EeThreadStatus::Ready: status = "Ready"; break;
                    case EeThreadStatus::Waiting: status = "Wait"; break;
                    case EeThreadStatus::WaitingSuspended: status = "WaitSusp"; break;
                    case EeThreadStatus::Suspended: status = "Susp"; break;
                    case EeThreadStatus::Dormant: status = "Dormant"; break;
                    }
                    const char *reason = "?";
                    switch (thread.waitReason)
                    {
                    case EeWaitReason::None: reason = "None"; break;
                    case EeWaitReason::Sleep: reason = "Sleep"; break;
                    case EeWaitReason::Semaphore: reason = "Sema"; break;
                    case EeWaitReason::EventFlag: reason = "Event"; break;
                    case EeWaitReason::VSync: reason = "VSync"; break;
                    case EeWaitReason::External: reason = "External"; break;
                    case EeWaitReason::Mpeg: reason = "Mpeg"; break;
                    }
                    std::cerr << "[cvfs:th] id=" << thread.id
                              << " entry=0x" << std::hex << thread.entry
                              << " pc=0x" << thread.pc
                              << " ra=0x" << thread.ra
                              << std::dec
                              << " prio=" << thread.currentPriority
                              << " " << status
                              << " " << reason
                              << " waitId=" << thread.waitId
                              << std::endl;
                }
            }
        }

        // [kimikiss-recomp] PS2X_DUMP_SCENE=1: the real 2D scene manager.
        //
        // 0x108BD0 builds it at 0x2C06C0: a 0x60000 pool, 24 layer slots at
        // [0x2C06F8] (8 bytes each) and a 513-entry sprite-record pool at
        // [0x2C06F4] (0x1C bytes per record, indexed by the script object's
        // vmUID). The per-frame update 0x1034F8 walks the layer array and calls
        // vtable+0x24 on each active layer with dt = 1.0f. This dump shows what
        // the layers and records actually contain, which no static pass can.
        static const bool dumpScene = std::getenv("PS2X_DUMP_SCENE") != nullptr;
        if (dumpScene)
        {
            const uint8_t *sceneRdram = m_memory.getRDRAM();
            auto sceneU8 = [sceneRdram](uint32_t address) -> uint32_t {
                return (address < PS2_RAM_SIZE) ? sceneRdram[address] : 0u;
            };
            auto sceneU16 = [sceneRdram](uint32_t address) -> uint32_t {
                if (address + 2u >= PS2_RAM_SIZE)
                    return 0u;
                uint16_t value = 0u;
                std::memcpy(&value, sceneRdram + address, sizeof(value));
                return value;
            };
            auto sceneU32 = [sceneRdram](uint32_t address) -> uint32_t {
                if (address + 4u >= PS2_RAM_SIZE)
                    return 0u;
                uint32_t value = 0u;
                std::memcpy(&value, sceneRdram + address, sizeof(value));
                return value;
            };
            auto sceneF32 = [&sceneU32](uint32_t address) -> float {
                const uint32_t raw = sceneU32(address);
                float value = 0.0f;
                std::memcpy(&value, &raw, sizeof(value));
                return value;
            };
            static uint32_t sceneTick = 0u;
            ++sceneTick;
            if ((sceneTick % 30u) == 0u || sceneTick <= 2u)
            {
                // [kimikiss-recomp] Memory-card status seen by the script:
                // DAT_002BF610 is what MemoryCard>>status returns and
                // DAT_002BF624 is the isChanged flag MemoryCard>>run polls.
                // MemoryCard>>run only notifies its listener when the value is
                // exactly 3, so the value sequence explains the gate.
                std::fprintf(stderr, "[mcstat] t=%u status=%d changed=%d reply=0x%08X inflight=%u cmdstate=%u data=0x%08X\n",
                             sceneTick, static_cast<int32_t>(sceneU32(0x2BF610u)),
                             static_cast<int32_t>(sceneU32(0x2BF624u)),
                             sceneU32(0x3D3680u), sceneU32(0x2A3010u),
                             sceneU32(0x2BF614u), sceneU32(0x2BF60Cu));
                constexpr uint32_t kMgr = 0x2C06C0u;
                const uint32_t pool = sceneU32(0x2C06F4u);
                const uint32_t layers = sceneU32(0x2C06F8u);
                const uint32_t layerCount = sceneU16(kMgr + 0x32u);
                std::fprintf(stderr,
                             "[scene] t=%u mgr=0x%08X time=%.3f layerCount=%u pool=0x%08X layers=0x%08X"
                             " draw0=0x%016llX%08X draw1=0x%016llX%08X\n",
                             sceneTick, kMgr, sceneF32(kMgr + 0x2Cu), layerCount, pool, layers,
                             static_cast<unsigned long long>(sceneU32(0x2C05E4u)), sceneU32(0x2C05E0u),
                             static_cast<unsigned long long>(sceneU32(0x2C04F4u)), sceneU32(0x2C04F0u));
                if (layers != 0u && layers < PS2_RAM_SIZE)
                {
                    std::ostringstream layerLine;
                    layerLine << "[scene] layers:";
                    const uint32_t count = std::min<uint32_t>(layerCount, 24u);
                    for (uint32_t i = 0u; i < count; ++i)
                    {
                        const uint32_t a = sceneU32(layers + i * 8u);
                        const uint32_t b = sceneU32(layers + i * 8u + 4u);
                        if (a == 0u && b == 0u)
                            continue;
                        layerLine << " L" << i << "=0x" << std::hex << a << "/0x" << b << std::dec;
                    }
                    std::cerr << layerLine.str() << std::endl;
                }
                if (pool != 0u && pool < PS2_RAM_SIZE)
                {
                    std::ostringstream recLine;
                    uint32_t used = 0u;
                    for (uint32_t i = 0u; i < 64u; ++i)
                    {
                        const uint32_t rec = pool + i * 0x1Cu;
                        const uint32_t vtable = sceneU32(rec);
                        if (vtable == 0u)
                            continue;
                        ++used;
                        if (used <= 10u)
                        {
                            recLine << " R" << i << "[v=0x" << std::hex << vtable
                                    << " id=0x" << sceneU32(rec + 4u)
                                    << " uid=0x" << sceneU32(rec + 8u)
                                    << " c=0x" << sceneU32(rec + 0xCu)
                                    << " b4=" << sceneU8(rec + 4u)
                                    << " f0=0x" << sceneU32(rec + 0x10u)
                                    << " f1=0x" << sceneU32(rec + 0x14u)
                                    << " f2=0x" << sceneU32(rec + 0x18u) << std::dec << "]";
                        }
                    }
                    recLine << " used(first64)=" << used;
                    std::cerr << "[scene] recs:" << recLine.str() << std::endl;
                }
            }
        }

        PS2_IF_AGRESSIVE_LOGS({
            tick++;
            if ((tick % 120) == 0)
            {
                uint64_t curDma = m_memory.dmaStartCount();
                uint64_t curGif = m_memory.gifCopyCount();
                uint64_t curGs = m_memory.gsWriteCount();
                uint64_t curVif = m_memory.vifWriteCount();
                const GSRegisters &gs = m_memory.gs();
                const uint32_t dbgPc = m_debugPc.load(std::memory_order_relaxed);
                const uint32_t dbgRa = m_debugRa.load(std::memory_order_relaxed);
                const uint32_t dbgSp = m_debugSp.load(std::memory_order_relaxed);
                const uint32_t dbgGp = m_debugGp.load(std::memory_order_relaxed);
                const auto eeSnapshot = m_eeScheduler->snapshot();

                RUNTIME_LOG("[run:tick] tick=" << tick
                                               << " pc=0x" << std::hex << dbgPc
                                               << " ra=0x" << dbgRa
                                               << " sp=0x" << dbgSp
                                               << " gp=0x" << dbgGp
                                               << " dispfb1=0x" << gs.dispfb1
                                               << " display1=0x" << gs.display1
                                               << std::dec
                                               << " activeThreads=" << eeSnapshot.threads.size()
                                               << " dma=" << curDma
                                               << " gif=" << curGif
                                               << " gsw=" << curGs
                                               << " vtx=" << m_gs.vertexKickCount()
                                               << " draws=" << m_gs.drawBatchCount()
                                               << " gate=0x" << std::hex << m_memory.read32(0x2BD6C0u)
                                               << "/0x" << m_memory.read32(0x2BD6C4u) << std::dec
                                               << " vif=" << curVif
                                               << std::endl);

                static const bool traceEeThreads = std::getenv("PS2X_TRACE_EE_THREADS") != nullptr;
                if (traceEeThreads)
                {
                    for (const EeThreadSnapshot &thread : eeSnapshot.threads)
                    {
                        const char *status = "?";
                        switch (thread.status)
                        {
                        case EeThreadStatus::Running: status = "Running"; break;
                        case EeThreadStatus::Ready: status = "Ready"; break;
                        case EeThreadStatus::Waiting: status = "Waiting"; break;
                        case EeThreadStatus::WaitingSuspended: status = "WaitSusp"; break;
                        case EeThreadStatus::Suspended: status = "Suspended"; break;
                        case EeThreadStatus::Dormant: status = "Dormant"; break;
                        }
                        const char *reason = "?";
                        switch (thread.waitReason)
                        {
                        case EeWaitReason::None: reason = "None"; break;
                        case EeWaitReason::Sleep: reason = "Sleep"; break;
                        case EeWaitReason::Semaphore: reason = "Sema"; break;
                        case EeWaitReason::EventFlag: reason = "Event"; break;
                        case EeWaitReason::VSync: reason = "VSync"; break;
                        case EeWaitReason::External: reason = "External"; break;
                        case EeWaitReason::Mpeg: reason = "Mpeg"; break;
                        }
                        RUNTIME_LOG("[ee-thread] id=" << thread.id
                                                      << " entry=0x" << std::hex << thread.entry
                                                      << " pc=0x" << thread.pc
                                                      << " ra=0x" << thread.ra
                                                      << " sp=0x" << thread.sp
                                                      << std::dec
                                                      << " prio=" << thread.currentPriority
                                                      << " status=" << status
                                                      << " wait=" << reason
                                                      << " waitId=" << thread.waitId
                                                      << " susp=" << thread.suspendCount
                                                      << std::endl);
                    }
                }
            }
        });

        if (m_useVulkanSwapchain)
        {
#if defined(PS2X_ENABLE_VULKAN) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
            // [kimikiss-recomp] Pace the Vulkan host presentation loop to 60 Hz
            // (configurable via PS2X_MAX_FPS, 0 = uncapped) so high-refresh displays
            // or non-blocking windowed FIFO drivers do not spin at 500-1000 FPS and
            // contend with GameThread on GSVulkanBackend::m_mutex.
            static const int s_maxFps = []()
            {
                if (const char *env = std::getenv("PS2X_MAX_FPS"); env != nullptr && env[0] != '\0')
                    return std::max(0, std::atoi(env));
                return 60;
            }();
            static auto s_nextFrameDeadline = std::chrono::steady_clock::now();

            GLFWwindow *win = static_cast<GLFWwindow *>(m_glfwWindow);

            // [kimikiss-recomp] Keep rendering smoothly while the user drags or resizes
            // the Win32 window (inside glfwPollEvents()'s modal DefWindowProc loop).
            struct ModalMoveState
            {
                PS2Runtime *self = nullptr;
                GLFWwindow *window = nullptr;
                bool inPresent = false;
            };
            static ModalMoveState s_modalState{};
            s_modalState.self = this;
            s_modalState.window = win;

            auto presentVulkanFrame = [&](bool isModalTick)
            {
                if (s_modalState.inPresent || isStopRequested())
                    return;
                s_modalState.inPresent = true;

                m_activeVulkanOverlayCmd = nullptr;
                m_vulkanOverlayFrameReady = false;
                m_overlayCapturesMouse = false;
                m_overlayCapturesKeyboard = false;
                if (m_debugUiInitialized && m_debugUiDrawCallback)
                {
                    m_debugUiDrawCallback(*this, m_debugUiUserData);
                }

                std::function<void(void *)> overlayFn;
                if (m_vulkanOverlayFrameReady && m_debugUiInitialized && m_debugUiDrawCallback)
                {
                    overlayFn = [this](void *vkCmd)
                    {
                        m_activeVulkanOverlayCmd = vkCmd;
                        m_debugUiDrawCallback(*this, m_debugUiUserData);
                        m_activeVulkanOverlayCmd = nullptr;
                    };
                }

                uint32_t presentWidth = FB_WIDTH;
                uint32_t presentHeight = DEFAULT_DISPLAY_HEIGHT;
                (void)m_gs.presentToSwapchain(overlayFn, &presentWidth, &presentHeight);

                const bool winFocused = (glfwGetWindowAttrib(win, GLFW_FOCUSED) != 0) &&
                                        ps2xIsGlfwWindowForeground(win);
                m_hostAudio.setFocusMuted(m_hostConfig.muteOnFocusLoss && !winFocused);
                if (!isModalTick)
                {
                    m_padBackend.pollHostInput(m_glfwWindow, m_overlayCapturesMouse, m_overlayCapturesKeyboard); // [kimikiss-recomp]
                }
                m_hostAudio.pollDiagnostics(); // [kimikiss-recomp]
                s_modalState.inPresent = false;
            };

            static std::function<void()> s_modalTickCallable;
            s_modalTickCallable = [&]() { presentVulkanFrame(true); };
            ps2xInstallModalMoveRenderHook(
                m_glfwWindow,
                [](void *)
                {
                    if (s_modalTickCallable)
                        s_modalTickCallable();
                },
                nullptr);

            glfwPollEvents();
            s_modalTickCallable = nullptr;

            static bool s_prevFullscreenKey = false;
            static bool s_prevScaleKey = false;
            static bool s_prevFilterKey = false;
            const bool altHeld = glfwGetKey(win, GLFW_KEY_LEFT_ALT) == GLFW_PRESS ||
                                 glfwGetKey(win, GLFW_KEY_RIGHT_ALT) == GLFW_PRESS;
            const bool fullscreenKey = (glfwGetKey(win, GLFW_KEY_F11) == GLFW_PRESS) ||
                                       (altHeld && (glfwGetKey(win, GLFW_KEY_ENTER) == GLFW_PRESS ||
                                                    glfwGetKey(win, GLFW_KEY_KP_ENTER) == GLFW_PRESS));
            if (fullscreenKey && !s_prevFullscreenKey)
            {
                toggleFullscreen();
                m_hostConfigDirty = true;
            }
            s_prevFullscreenKey = fullscreenKey;

            const bool scaleKey = glfwGetKey(win, GLFW_KEY_F10) == GLFW_PRESS;
            if (scaleKey && !s_prevScaleKey)
            {
                GSPresentOptions opts = m_gs.getPresentOptions();
                switch (opts.scaleMode)
                {
                case GSPresentScaleMode::Aspect4x3:
                    opts.scaleMode = GSPresentScaleMode::Integer;
                    opts.filterMode = GSPresentFilterMode::Nearest;
                    break;
                case GSPresentScaleMode::Integer:
                    opts.scaleMode = GSPresentScaleMode::Crop16x9;
                    if (opts.filterMode == GSPresentFilterMode::Nearest)
                        opts.filterMode = GSPresentFilterMode::Bilinear;
                    break;
                case GSPresentScaleMode::Crop16x9:
                    opts.scaleMode = GSPresentScaleMode::Stretch16x9;
                    break;
                case GSPresentScaleMode::Stretch16x9:
                default:
                    opts.scaleMode = GSPresentScaleMode::Aspect4x3;
                    break;
                }
                m_gs.setPresentOptions(opts);
                m_hostConfigDirty = true;
            }
            s_prevScaleKey = scaleKey;

            const bool filterKey = glfwGetKey(win, GLFW_KEY_F9) == GLFW_PRESS;
            if (filterKey && !s_prevFilterKey)
            {
                GSPresentOptions opts = m_gs.getPresentOptions();
                switch (opts.filterMode)
                {
                case GSPresentFilterMode::Bilinear:
                    opts.filterMode = GSPresentFilterMode::SharpBilinear;
                    break;
                case GSPresentFilterMode::SharpBilinear:
                    opts.filterMode = GSPresentFilterMode::Bicubic;
                    break;
                case GSPresentFilterMode::Bicubic:
                    opts.filterMode = GSPresentFilterMode::Nearest;
                    break;
                case GSPresentFilterMode::Nearest:
                default:
                    opts.filterMode = GSPresentFilterMode::Bilinear;
                    break;
                }
                m_gs.setPresentOptions(opts);
                m_hostConfigDirty = true;
            }
            s_prevFilterKey = filterKey;

            presentVulkanFrame(false);

            // [kimikiss-recomp] Update window title once per second with host & guest FPS.
            {
                static auto s_fpsLastTime = std::chrono::steady_clock::now();
                static uint32_t s_hostFrames = 0u;
                static uint64_t s_lastVsyncTick = m_eeScheduler ? m_eeScheduler->currentVSyncTick() : 0u;
                static uint64_t s_lastDraws = m_gs.drawBatchCount();
                ++s_hostFrames;
                const auto nowFps = std::chrono::steady_clock::now();
                const double dt = std::chrono::duration<double>(nowFps - s_fpsLastTime).count();
                if (dt >= 1.0)
                {
                    const uint64_t curVsync = m_eeScheduler ? m_eeScheduler->currentVSyncTick() : 0u;
                    const uint64_t curDraws = m_gs.drawBatchCount();
                    const double hostFps = static_cast<double>(s_hostFrames) / dt;
                    const double guestFps = static_cast<double>(curVsync - s_lastVsyncTick) / dt;
                    const double speedPct = (guestFps / 60.0) * 100.0;
                    const uint64_t drawsPerSec = static_cast<uint64_t>(static_cast<double>(curDraws - s_lastDraws) / dt);
                    char titleBuf[256];
                    std::snprintf(titleBuf, sizeof(titleBuf),
                                  "%s | %.1f fps (Host: %.1f, Speed: %.0f%%, Draws/s: %llu)",
                                  g_baseWindowTitle.c_str(),
                                  guestFps,
                                  hostFps,
                                  speedPct,
                                  static_cast<unsigned long long>(drawsPerSec));
                    glfwSetWindowTitle(win, titleBuf);
                    s_hostFrames = 0u;
                    s_lastVsyncTick = curVsync;
                    s_lastDraws = curDraws;
                    s_fpsLastTime = nowFps;
                }
            }

            if (glfwWindowShouldClose(win))
            {
                RUNTIME_LOG("[run] window close requested, breaking out of loop");
                requestStop();
                break;
            }

            if (s_maxFps > 0)
            {
                const auto framePeriod = std::chrono::microseconds(1000000 / s_maxFps);
                const auto now = std::chrono::steady_clock::now();
                if (s_nextFrameDeadline <= now)
                {
                    s_nextFrameDeadline = now + framePeriod;
                }
                else
                {
                    std::this_thread::sleep_until(s_nextFrameDeadline);
                    s_nextFrameDeadline += framePeriod;
                    const auto after = std::chrono::steady_clock::now();
                    if (s_nextFrameDeadline < after)
                        s_nextFrameDeadline = after + framePeriod;
                }
            }
#endif
        }
        else
        {
#if !defined(PLATFORM_VITA) && !defined(__ANDROID__)
            const bool altHeld = IsKeyDown(KEY_LEFT_ALT) || IsKeyDown(KEY_RIGHT_ALT);
            if (IsKeyPressed(KEY_F11) || (altHeld && IsKeyPressed(KEY_ENTER)))
                toggleFullscreen();
            if (IsKeyPressed(KEY_F10))
            {
                GSPresentOptions opts = m_gs.getPresentOptions();
                switch (opts.scaleMode)
                {
                case GSPresentScaleMode::Aspect4x3:
                    opts.scaleMode = GSPresentScaleMode::Integer;
                    opts.filterMode = GSPresentFilterMode::Nearest;
                    break;
                case GSPresentScaleMode::Integer:
                    opts.scaleMode = GSPresentScaleMode::Crop16x9;
                    if (opts.filterMode == GSPresentFilterMode::Nearest)
                        opts.filterMode = GSPresentFilterMode::Bilinear;
                    break;
                case GSPresentScaleMode::Crop16x9:
                    opts.scaleMode = GSPresentScaleMode::Stretch16x9;
                    break;
                case GSPresentScaleMode::Stretch16x9:
                default:
                    opts.scaleMode = GSPresentScaleMode::Aspect4x3;
                    break;
                }
                m_gs.setPresentOptions(opts);
            }
            if (IsKeyPressed(KEY_F9))
            {
                GSPresentOptions opts = m_gs.getPresentOptions();
                opts.filterMode = (opts.filterMode == GSPresentFilterMode::Nearest)
                                      ? GSPresentFilterMode::Bilinear
                                      : GSPresentFilterMode::Nearest;
                m_gs.setPresentOptions(opts);
            }
#endif
            uint32_t presentWidth = FB_WIDTH;
            uint32_t presentHeight = DEFAULT_DISPLAY_HEIGHT;
            UploadFrame(frameTex, this, presentWidth, presentHeight);

            const GSPresentOptions opts = m_gs.getPresentOptions();
            static int s_lastRaylibFilter = -1;
            const int desiredRaylibFilter = (opts.filterMode == GSPresentFilterMode::Nearest)
                                                ? TEXTURE_FILTER_POINT
                                                : TEXTURE_FILTER_BILINEAR;
            if (desiredRaylibFilter != s_lastRaylibFilter)
            {
                SetTextureFilter(frameTex, desiredRaylibFilter);
                s_lastRaylibFilter = desiredRaylibFilter;
            }

            BeginDrawing();
            ClearBackground(BLACK);
            const float srcWidth = static_cast<float>(std::max<uint32_t>(1u, presentWidth));
            const float srcHeight = static_cast<float>(std::max<uint32_t>(1u, presentHeight));
            const float screenWidth = static_cast<float>(GetScreenWidth());
            const float screenHeight = static_cast<float>(GetScreenHeight());
            float dstWidth = screenWidth;
            float dstHeight = screenHeight;
            auto fitRaylibAspect = [&](float targetAspect)
            {
                if (screenWidth / std::max(1.0f, screenHeight) >= targetAspect)
                {
                    dstHeight = screenHeight;
                    dstWidth = dstHeight * targetAspect;
                }
                else
                {
                    dstWidth = screenWidth;
                    dstHeight = dstWidth / targetAspect;
                }
            };
            Rectangle srcRect{0.0f, 0.0f, srcWidth, srcHeight};
            if (opts.scaleMode == GSPresentScaleMode::Integer)
            {
                const int factor = std::min(static_cast<int>(screenWidth / srcWidth),
                                            static_cast<int>(screenHeight / srcHeight));
                if (factor >= 1)
                {
                    dstWidth = srcWidth * static_cast<float>(factor);
                    dstHeight = srcHeight * static_cast<float>(factor);
                }
                else
                {
                    fitRaylibAspect(4.0f / 3.0f);
                }
            }
            else if (opts.scaleMode == GSPresentScaleMode::Crop16x9)
            {
                fitRaylibAspect(16.0f / 9.0f);
                constexpr float kVisibleFraction = (4.0f / 3.0f) / (16.0f / 9.0f);
                const float cropH = srcHeight * kVisibleFraction;
                srcRect.y = (srcHeight - cropH) * std::clamp(opts.cropBiasY, 0.0f, 1.0f);
                srcRect.height = cropH;
            }
            else if (opts.scaleMode == GSPresentScaleMode::Stretch16x9)
            {
                fitRaylibAspect(16.0f / 9.0f);
            }
            else
            {
                fitRaylibAspect(4.0f / 3.0f);
            }
            const Rectangle dstRect{
                (screenWidth - dstWidth) * 0.5f,
                (screenHeight - dstHeight) * 0.5f,
                dstWidth,
                dstHeight};
            DrawTexturePro(frameTex, srcRect, dstRect, Vector2{0.0f, 0.0f}, 0.0f, WHITE);
            m_overlayCapturesMouse = false;
            m_overlayCapturesKeyboard = false;
            if (m_debugUiInitialized && m_debugUiDrawCallback)
            {
                m_debugUiDrawCallback(*this, m_debugUiUserData);
            }
            EndDrawing();
            m_hostAudio.setFocusMuted(m_hostConfig.muteOnFocusLoss && !IsWindowFocused());
            m_padBackend.pollHostInput(nullptr, m_overlayCapturesMouse, m_overlayCapturesKeyboard); // [kimikiss-recomp]
            m_hostAudio.pollDiagnostics();       // [kimikiss-recomp]

            // [kimikiss-recomp] Update window title once per second on raylib fallback too.
            {
                static auto s_fpsLastTime = std::chrono::steady_clock::now();
                static uint32_t s_hostFrames = 0u;
                static uint64_t s_lastVsyncTick = m_eeScheduler ? m_eeScheduler->currentVSyncTick() : 0u;
                ++s_hostFrames;
                const auto nowFps = std::chrono::steady_clock::now();
                const double dt = std::chrono::duration<double>(nowFps - s_fpsLastTime).count();
                if (dt >= 1.0)
                {
                    const uint64_t curVsync = m_eeScheduler ? m_eeScheduler->currentVSyncTick() : 0u;
                    const double hostFps = static_cast<double>(s_hostFrames) / dt;
                    const double guestFps = static_cast<double>(curVsync - s_lastVsyncTick) / dt;
                    const double speedPct = (guestFps / 60.0) * 100.0;
                    char titleBuf[256];
                    std::snprintf(titleBuf, sizeof(titleBuf),
                                  "%s | %.1f fps (Host: %.1f, Speed: %.0f%%)",
                                  g_baseWindowTitle.c_str(),
                                  guestFps,
                                  hostFps,
                                  speedPct);
                    SetWindowTitle(titleBuf);
                    s_hostFrames = 0u;
                    s_lastVsyncTick = curVsync;
                    s_fpsLastTime = nowFps;
                }
            }

            if (WindowShouldClose())
            {
                RUNTIME_LOG("[run] window close requested, breaking out of loop");
                requestStop();
                break;
            }
        }
    }

    requestStop();
    ps2xHostExitTrace("presentation loop exited");
    if (gameThreadFinished.load(std::memory_order_acquire))
    {
        std::cerr << "[run] presentation loop ended: game thread finished" << std::endl;
    }
    else
    {
        std::cerr << "[run] presentation loop ended: stop requested (window/menu)"
                  << " gs=" << m_memory.gsWriteCount()
                  << " dma=" << m_memory.dmaStartCount()
                  << std::endl;
    }
    if (gameThread.joinable())
    {
        gameThread.join();
    }

    // [kimikiss-recomp] Stop rumble & save dirty config before teardown/exit.
    m_padBackend.shutdown();
    if (m_hostConfigDirty)
        (void)saveHostConfig();

    // [kimikiss-recomp] Stop IOP/SPU2 and flush host audio/WAV before tearing down
    // graphics/window so main.cpp's std::_Exit(0) does not bypass ~PS2Runtime().
    m_iopSubsystem.reset();
    m_iopHost.reset();
    m_hostAudio.shutdown();
#if defined(PLATFORM_VITA)
    m_audioBackend.stopAll();
    m_audioBackend.setAudioReady(false);
#else
    if (IsAudioDeviceReady())
    {
        CloseAudioDevice();
        m_audioBackend.setAudioReady(false);
    }
#endif

    if (m_useVulkanSwapchain)
    {
        ps2xUninstallModalMoveRenderHook(m_glfwWindow);
    }

    m_gs.waitBackendIdle();
    if (m_debugUiInitialized && m_debugUiShutdownCallback)
    {
        m_debugUiShutdownCallback(*this, m_debugUiUserData);
        m_debugUiInitialized = false;
    }

    if (m_useVulkanSwapchain)
    {
#if defined(PS2X_ENABLE_VULKAN) && !defined(PLATFORM_VITA) && !defined(__ANDROID__)
        m_gs.shutdownHostPresentation();
        if (m_glfwWindow != nullptr)
        {
            glfwDestroyWindow(static_cast<GLFWwindow *>(m_glfwWindow));
            m_glfwWindow = nullptr;
        }
        if (m_glfwInitialized)
        {
            glfwTerminate();
            m_glfwInitialized = false;
        }
        m_useVulkanSwapchain = false;
#endif
    }
    else
    {
        if (hasRaylibFrameTex)
            UnloadTexture(frameTex);
        if (IsWindowReady())
            CloseWindow();
    }

    RUNTIME_LOG("[run] exiting loop");
}
