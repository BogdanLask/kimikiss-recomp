#include "runtime/gs/gs_vulkan_backend.h"
#include "runtime/gs/ps2_gs_common.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <string>
#include <thread>

#include <GLFW/glfw3.h>

#include "gs2d_frag_spv.h"
#include "gs2d_vert_spv.h"
#include "gs_present_frag_spv.h"
#include "gs_present_vert_spv.h"
#include "anime4k_prep_frag_spv.h"
#include "anime4k_cnn_frag_spv.h"
#include "anime4k_d2s_frag_spv.h"

namespace
{
    constexpr VkFormat kTargetFormat = VK_FORMAT_R8G8B8A8_UNORM;
    constexpr uint32_t kVramPages = 512u; // 4 MiB / 8192 bytes per GS page

    // [kimikiss-recomp] Opt-in 1 Hz GS/Vulkan bottleneck profiler (PS2X_PROFILE_GS=1).
    struct GsProfileStats
    {
        bool enabled = false;
        bool initialized = false;
        std::chrono::steady_clock::time_point lastReport{};
        uint64_t flushCalls = 0u;
        uint64_t fenceWaitCalls = 0u;
        uint64_t fenceWaitUs = 0u;
        uint64_t execUs = 0u;
        uint64_t decodeCalls = 0u;
        uint64_t decodeUs = 0u;
        uint64_t decodePixels = 0u;
        uint64_t uploadCalls = 0u;
        uint64_t uploadUs = 0u;
        uint64_t invalCalls = 0u;
        uint64_t invalDestroyed = 0u;
        uint64_t invalUs = 0u;
        uint64_t xferUploads = 0u;
        uint64_t xferUs = 0u;
        uint32_t lastTbp0 = 0u;
        uint32_t lastPsm = 0u;
        uint32_t lastTexW = 0u;
        uint32_t lastTexH = 0u;

        void initIfNeeded()
        {
            if (!initialized)
            {
                initialized = true;
                enabled = std::getenv("PS2X_PROFILE_GS") != nullptr;
                lastReport = std::chrono::steady_clock::now();
            }
        }

        void maybeReport(size_t cacheSize)
        {
            if (!enabled)
                return;
            const auto now = std::chrono::steady_clock::now();
            const double dt = std::chrono::duration<double>(now - lastReport).count();
            if (dt < 1.0)
                return;
            std::fprintf(stderr,
                         "[gs-prof] dt=%.2fs flush=%llu(exec=%.1fms) fence=%llu(%.1fms) "
                         "decode=%llu(%.1fms,%.1fMpx,last=0x%X/psm=%u/%ux%u) "
                         "vkUpload=%llu(%.1fms) inval=%llu(del=%llu,%.1fms) "
                         "cpuXfer=%llu(%.1fms) cache=%zu\n",
                         dt,
                         static_cast<unsigned long long>(flushCalls),
                         static_cast<double>(execUs) / 1000.0,
                         static_cast<unsigned long long>(fenceWaitCalls),
                         static_cast<double>(fenceWaitUs) / 1000.0,
                         static_cast<unsigned long long>(decodeCalls),
                         static_cast<double>(decodeUs) / 1000.0,
                         static_cast<double>(decodePixels) / 1.0e6,
                         lastTbp0, lastPsm, lastTexW, lastTexH,
                         static_cast<unsigned long long>(uploadCalls),
                         static_cast<double>(uploadUs) / 1000.0,
                         static_cast<unsigned long long>(invalCalls),
                         static_cast<unsigned long long>(invalDestroyed),
                         static_cast<double>(invalUs) / 1000.0,
                         static_cast<unsigned long long>(xferUploads),
                         static_cast<double>(xferUs) / 1000.0,
                         cacheSize);
            std::fflush(stderr);
            flushCalls = fenceWaitCalls = fenceWaitUs = execUs = 0u;
            decodeCalls = decodeUs = decodePixels = uploadCalls = uploadUs = 0u;
            invalCalls = invalDestroyed = invalUs = xferUploads = xferUs = 0u;
            lastReport = now;
        }
    };
    GsProfileStats g_gsProf;

    void writeFrameBmp24(const char *path, const std::vector<uint8_t> &rgba, uint32_t width, uint32_t height)
    {
        if (!path || width == 0u || height == 0u || rgba.size() < static_cast<size_t>(width) * height * 4u)
            return;
        std::FILE *file = std::fopen(path, "wb");
        if (!file)
            return;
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
        for (uint32_t y = 0u; y < height; ++y)
        {
            const uint8_t *src = rgba.data() + static_cast<size_t>(height - 1u - y) * width * 4u;
            for (uint32_t x = 0u; x < width; ++x)
            {
                row[x * 3u + 0u] = src[x * 4u + 2u];
                row[x * 3u + 1u] = src[x * 4u + 1u];
                row[x * 3u + 2u] = src[x * 4u + 0u];
            }
            std::fwrite(row.data(), 1, rowBytes, file);
        }
        std::fclose(file);
    }

    void writeTestBmp(const char *path, const std::vector<uint8_t> &rgba, uint32_t width, uint32_t height)
    {
        std::FILE *file = std::fopen(path, "wb");
        if (!file)
            return;
        const uint32_t rowBytes = width * 4u;
        const uint32_t imageBytes = rowBytes * height;
        const uint32_t fileBytes = 54u + imageBytes;
        uint8_t header[54] = {};
        header[0] = 'B';
        header[1] = 'M';
        std::memcpy(header + 2, &fileBytes, 4);
        const uint32_t pixelOffset = 54u;
        std::memcpy(header + 10, &pixelOffset, 4);
        const uint32_t dibSize = 40u;
        std::memcpy(header + 14, &dibSize, 4);
        const int32_t w = static_cast<int32_t>(width);
        const int32_t h = static_cast<int32_t>(height);
        std::memcpy(header + 18, &w, 4);
        std::memcpy(header + 22, &h, 4);
        const uint16_t planes = 1u;
        std::memcpy(header + 26, &planes, 2);
        const uint16_t bits = 32u;
        std::memcpy(header + 28, &bits, 2);
        std::memcpy(header + 34, &imageBytes, 4);
        std::fwrite(header, 1, sizeof(header), file);
        std::vector<uint8_t> row(rowBytes);
        for (uint32_t y = 0; y < height; ++y)
        {
            const uint8_t *source = rgba.data() + static_cast<size_t>(height - 1u - y) * rowBytes;
            for (uint32_t x = 0; x < width; ++x)
            {
                row[x * 4u + 0u] = source[x * 4u + 2u];
                row[x * 4u + 1u] = source[x * 4u + 1u];
                row[x * 4u + 2u] = source[x * 4u + 0u];
                row[x * 4u + 3u] = 0xFFu;
            }
            std::fwrite(row.data(), 1, rowBytes, file);
        }
        std::fclose(file);
    }

    VkImageMemoryBarrier imageBarrier(VkImage image,
                                      VkImageLayout oldLayout,
                                      VkImageLayout newLayout,
                                      VkAccessFlags srcAccess,
                                      VkAccessFlags dstAccess)
    {
        VkImageMemoryBarrier barrier{};
        barrier.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER;
        barrier.oldLayout = oldLayout;
        barrier.newLayout = newLayout;
        barrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        barrier.image = image;
        barrier.subresourceRange.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        barrier.subresourceRange.baseMipLevel = 0u;
        barrier.subresourceRange.levelCount = 1u;
        barrier.subresourceRange.baseArrayLayer = 0u;
        barrier.subresourceRange.layerCount = 1u;
        barrier.srcAccessMask = srcAccess;
        barrier.dstAccessMask = dstAccess;
        return barrier;
    }

    void decodeDisplaySize(uint64_t display64, uint32_t &outWidth, uint32_t &outHeight)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);

        outWidth = (dw + 1u) / (magh + 1u);
        outHeight = dh + 1u;
        if (outWidth < 64u || outHeight < 64u)
        {
            outWidth = 640u;
            outHeight = 448u;
        }
        outWidth = std::min<uint32_t>(outWidth, 640u);
        outHeight = std::min<uint32_t>(outHeight, 448u);
    }

    struct GSDisplayReadOrigin
    {
        uint32_t x = 0u;
        uint32_t y = 0u;
    };

    GSDisplayReadOrigin decodeDisplayReadOrigin(uint64_t dispfb64)
    {
        return {
            static_cast<uint32_t>((dispfb64 >> 32) & 0x7FFu),
            static_cast<uint32_t>((dispfb64 >> 43) & 0x7FFu)};
    }

    bool hasDisplaySetup(uint64_t display64, uint32_t fbw)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);
        return fbw != 0u || dw != 0u || dh != 0u || magh != 0u;
    }

    struct GSPmodeState
    {
        bool enableCrt1 = false;
        bool enableCrt2 = false;
    };

    GSPmodeState decodePmode(uint64_t pmode64)
    {
        return {
            (pmode64 & 0x1ull) != 0ull,
            (pmode64 & 0x2ull) != 0ull,
        };
    }

    bool isFieldMode(uint64_t smode2)
    {
        const bool interlaced = (smode2 & 0x1ull) != 0ull;
        const bool frameMode = ((smode2 >> 1) & 0x1ull) != 0ull;
        return interlaced && !frameMode;
    }

    void applyFieldPresentation(std::vector<uint8_t> &pixels,
                                uint32_t width,
                                uint32_t height,
                                bool oddField)
    {
        if (pixels.empty() || width == 0u || height < 2u)
            return;
        const std::vector<uint8_t> source = pixels;
        for (uint32_t y = 0; y < height; ++y)
        {
            uint32_t sourceY = ((y >> 1u) << 1u) + (oddField ? 1u : 0u);
            if (sourceY >= height)
                sourceY = height - 1u;
            std::memcpy(pixels.data() + static_cast<size_t>(y) * width * 4u,
                        source.data() + static_cast<size_t>(sourceY) * width * 4u,
                        static_cast<size_t>(width) * 4u);
        }
    }

    // [kimikiss-recomp] Line-double half-height (<= 256) interlaced field-mode
    // output (e.g. 640x224) into full 4:3 (640x448) without discarding half the
    // scanlines.
    void lineDoubleFieldPresentation(const uint8_t *srcRgba,
                                     uint32_t width,
                                     uint32_t height,
                                     std::vector<uint8_t> &dst)
    {
        const uint32_t outHeight = height * 2u;
        const size_t rowBytes = static_cast<size_t>(width) * 4u;
        dst.resize(rowBytes * static_cast<size_t>(outHeight));
        for (uint32_t y = 0u; y < height; ++y)
        {
            const uint8_t *srcRow = srcRgba + static_cast<size_t>(y) * rowBytes;
            uint8_t *dstEven = dst.data() + static_cast<size_t>(y * 2u) * rowBytes;
            uint8_t *dstOdd = dst.data() + static_cast<size_t>(y * 2u + 1u) * rowBytes;
            std::memcpy(dstEven, srcRow, rowBytes);
            for (size_t i = 3u; i < rowBytes; i += 4u)
                dstEven[i] = 255u;
            std::memcpy(dstOdd, dstEven, rowBytes);
        }
    }

    using PageMask = std::array<uint64_t, 8>;

    void setPageBit(PageMask &mask, uint32_t page)
    {
        const uint32_t p = page & (kVramPages - 1u);
        mask[p >> 6u] |= (1ull << (p & 63u));
    }

    bool pageMaskOverlaps(const PageMask &a, const PageMask &b)
    {
        for (size_t i = 0u; i < a.size(); ++i)
        {
            if ((a[i] & b[i]) != 0ull)
                return true;
        }
        return false;
    }

    void unionPageMask(PageMask &dst, const PageMask &src)
    {
        for (size_t i = 0u; i < dst.size(); ++i)
            dst[i] |= src[i];
    }

    void pageExtentForPsm(uint8_t psm, uint32_t &pageW, uint32_t &pageH)
    {
        switch (psm)
        {
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            pageW = 64u;
            pageH = 64u;
            break;
        case GS_PSM_T8:
            pageW = 128u;
            pageH = 64u;
            break;
        case GS_PSM_T4:
            pageW = 128u;
            pageH = 128u;
            break;
        default:
            pageW = 64u;
            pageH = 32u;
            break;
        }
    }

    void addRectPages(PageMask &mask,
                      uint8_t psm,
                      uint32_t baseBlock,
                      uint32_t bw,
                      uint32_t x,
                      uint32_t y,
                      uint32_t width,
                      uint32_t height)
    {
        if (width == 0u || height == 0u)
            return;

        uint32_t pageW = 64u;
        uint32_t pageH = 32u;
        pageExtentForPsm(psm, pageW, pageH);

        const uint32_t basePage = baseBlock >> 5u;
        const bool unalignedBlock = (baseBlock & 31u) != 0u;
        const uint32_t rowPageStride = std::max<uint32_t>(1u, (bw * 64u) / pageW);
        const uint32_t minCol = x / pageW;
        const uint32_t maxCol = (x + width - 1u) / pageW;
        const uint32_t minRow = y / pageH;
        const uint32_t maxRow = (y + height - 1u) / pageH;

        const uint64_t cols = static_cast<uint64_t>(maxCol - minCol + 1u);
        const uint64_t rows = static_cast<uint64_t>(maxRow - minRow + 1u);
        if (cols * rows >= kVramPages)
        {
            mask.fill(~0ull);
            return;
        }

        for (uint32_t r = minRow; r <= maxRow; ++r)
        {
            for (uint32_t c = minCol; c <= maxCol; ++c)
            {
                const uint32_t page = basePage + r * rowPageStride + c;
                setPageBit(mask, page);
                if (unalignedBlock)
                    setPageBit(mask, page + 1u);
            }
        }
    }

    bool isIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T8 || psm == GS_PSM_T8H ||
               psm == GS_PSM_T4 || psm == GS_PSM_T4HL ||
               psm == GS_PSM_T4HH;
    }

    // [kimikiss-recomp] Compute the tight texel bounding box actually sampled
    // by a non-wrapping FST=1 draw batch. Prevents power-of-two TEX0 padding
    // pages (e.g. 1024x512 tbp0=0x0 overlapping dbp=0x1180 at y=448) from
    // causing false VRAM flushes or full-texture re-decodes, and enables
    // transient sprite atlas snapshotting.
    bool computeBatchSampleRect(const GSPrimitiveBatch &batch,
                                uint32_t texW,
                                uint32_t texH,
                                uint32_t &outX0,
                                uint32_t &outY0,
                                uint32_t &outX1,
                                uint32_t &outY1)
    {
        const GSDrawState &state = batch.state;
        if (!state.prim.tme || !state.prim.fst || batch.vertexCount < 2u || texW == 0u || texH == 0u)
            return false;
        const uint32_t wrapU = static_cast<uint32_t>(state.context.clamp & 0x3u);
        const uint32_t wrapV = static_cast<uint32_t>((state.context.clamp >> 2u) & 0x3u);
        if (wrapU > 2u || wrapV > 2u)
            return false;

        uint32_t minU = batch.vertices[0].u;
        uint32_t maxU = batch.vertices[0].u;
        uint32_t minV = batch.vertices[0].v;
        uint32_t maxV = batch.vertices[0].v;
        for (uint32_t i = 1u; i < batch.vertexCount; ++i)
        {
            minU = std::min<uint32_t>(minU, batch.vertices[i].u);
            maxU = std::max<uint32_t>(maxU, batch.vertices[i].u);
            minV = std::min<uint32_t>(minV, batch.vertices[i].v);
            maxV = std::max<uint32_t>(maxV, batch.vertices[i].v);
        }

        uint32_t x0 = minU >> 4u;
        uint32_t y0 = minV >> 4u;
        uint32_t x1 = (maxU + 15u) >> 4u;
        uint32_t y1 = (maxV + 15u) >> 4u;
        if (x0 >= texW || y0 >= texH || x1 > texW || y1 > texH)
            return false;
        if (state.linearFilter)
        {
            if (x0 > 0u) --x0;
            if (y0 > 0u) --y0;
            x1 = std::min(texW, x1 + 1u);
            y1 = std::min(texH, y1 + 1u);
        }
        x1 = std::min(texW, std::max(x1, x0 + 1u));
        y1 = std::min(texH, std::max(y1, y0 + 1u));
        if (wrapU == 2u)
        {
            const uint32_t regMinU = static_cast<uint32_t>((state.context.clamp >> 4u) & 0x3FFu);
            const uint32_t regMaxU = static_cast<uint32_t>((state.context.clamp >> 14u) & 0x3FFu);
            if (regMinU > regMaxU || regMaxU >= texW || x0 < regMinU || x1 > regMaxU + 1u)
                return false;
        }
        if (wrapV == 2u)
        {
            const uint32_t regMinV = static_cast<uint32_t>((state.context.clamp >> 24u) & 0x3FFu);
            const uint32_t regMaxV = static_cast<uint32_t>((state.context.clamp >> 34u) & 0x3FFu);
            if (regMinV > regMaxV || regMaxV >= texH || y0 < regMinV || y1 > regMaxV + 1u)
                return false;
        }
        outX0 = x0;
        outY0 = y0;
        outX1 = x1;
        outY1 = y1;
        return true;
    }

    bool transferTouchesClutBlock(const PageMask &writeMask,
                                  const GSTransferCommand *xfer,
                                  uint32_t cbpBlock)
    {
        // [kimikiss-recomp] Block-exact overlap for small CSM1 CLUT uploads
        // (e.g. 16x16 CT32 at 0x1FD8 vs 0x1FCC sharing VRAM page 254), falling
        // back to conservative page overlap for larger/offset transfers.
        if (xfer != nullptr &&
            xfer->trxpos.dsax == 0u && xfer->trxpos.dsay == 0u &&
            xfer->trxreg.rrw > 0u && xfer->trxreg.rrh > 0u &&
            xfer->trxreg.rrw <= 16u && xfer->trxreg.rrh <= 16u)
        {
            const uint8_t dpsm = xfer->bitbltbuf.dpsm;
            if (dpsm == GS_PSM_CT32 || dpsm == GS_PSM_CT24 ||
                dpsm == GS_PSM_CT16 || dpsm == GS_PSM_CT16S)
            {
                const uint32_t xStart = xfer->bitbltbuf.dbp;
                const uint32_t xEnd = xStart + 4u;
                return (xStart < cbpBlock + 4u) && (cbpBlock < xEnd);
            }
        }
        const uint32_t p0 = (cbpBlock >> 5u) & (kVramPages - 1u);
        const uint32_t p1 = ((cbpBlock + 3u) >> 5u) & (kVramPages - 1u);
        return ((writeMask[p0 >> 6u] & (1ull << (p0 & 63u))) != 0ull) ||
               ((writeMask[p1 >> 6u] & (1ull << (p1 & 63u))) != 0ull);
    }

    bool pendingReadsOverlapWrite(const PageMask &pendingReadPages,
                                  const std::array<uint32_t, 16> &pendingClutBlocks,
                                  uint32_t pendingClutBlockCount,
                                  bool pendingClutOverflow,
                                  const PageMask &writeMask,
                                  const GSTransferCommand *xfer)
    {
        if (pageMaskOverlaps(pendingReadPages, writeMask))
            return true;
        if (pendingClutOverflow)
            return true;
        for (uint32_t i = 0u; i < pendingClutBlockCount; ++i)
        {
            if (transferTouchesClutBlock(writeMask, xfer, pendingClutBlocks[i]))
                return true;
        }
        return false;
    }

    void computeTexturePixelAndClutPageMasks(const GSDrawState &state,
                                             uint32_t width,
                                             uint32_t height,
                                             PageMask &pixelMask,
                                             PageMask &clutMask)
    {
        pixelMask.fill(0ull);
        clutMask.fill(0ull);
        const auto &tex = state.context.tex0;
        addRectPages(pixelMask, tex.psm, tex.tbp0, tex.tbw, 0u, 0u, width, height);

        if (isIndexedPsm(tex.psm))
        {
            if (tex.csm == 0u)
            {
                const uint32_t cbpPage = tex.cbp >> 5u;
                setPageBit(clutMask, cbpPage);
                setPageBit(clutMask, cbpPage + 1u);
            }
            else
            {
                const uint32_t entryCount = (tex.psm == GS_PSM_T4 || tex.psm == GS_PSM_T4HL || tex.psm == GS_PSM_T4HH)
                                                ? 16u
                                                : 256u;
                const uint32_t cbw = state.texclut.cbw != 0u ? static_cast<uint32_t>(state.texclut.cbw) : 1u;
                addRectPages(clutMask, tex.cpsm, tex.cbp, cbw,
                             static_cast<uint32_t>(state.texclut.cou) << 4u,
                             static_cast<uint32_t>(state.texclut.cov),
                             entryCount, 1u);
            }
        }
    }
}

GSVulkanBackend::GSVulkanBackend() = default;

GSVulkanBackend::~GSVulkanBackend()
{
    destroyGpu();
}

bool GSVulkanBackend::Ready() const noexcept
{
    return m_ready;
}

void GSVulkanBackend::SetHostWindow(void *glfwWindow)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_window = glfwWindow;
}

bool GSVulkanBackend::HasSwapchain() const noexcept
{
    return m_ready && m_swapchainReady;
}

bool GSVulkanBackend::GetVulkanImGuiContextInfo(GSVulkanImGuiContextInfo &outInfo) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    outInfo = {};
    if (!m_ready || !m_swapchainReady || m_presentRenderPass == VK_NULL_HANDLE)
        return false;
    outInfo.instance = static_cast<void *>(m_instance);
    outInfo.physicalDevice = static_cast<void *>(m_physical);
    outInfo.device = static_cast<void *>(m_device);
    outInfo.queueFamily = m_queueFamily;
    outInfo.queue = static_cast<void *>(m_queue);
    outInfo.renderPass = static_cast<void *>(m_presentRenderPass);
    outInfo.minImageCount = m_swapchainMinImageCount;
    outInfo.imageCount = static_cast<uint32_t>(m_swapchainImages.size());
    outInfo.swapchainWidth = m_swapchainExtent.width;
    outInfo.swapchainHeight = m_swapchainExtent.height;
    outInfo.targetWidth = targetPixelWidth();
    outInfo.targetHeight = targetPixelHeight();
    outInfo.internalScale = m_internalScale;
    outInfo.maxInternalScale = m_maxInternalScale;
    outInfo.vsyncActive = m_swapchainVsync;
    outInfo.ready = true;
    return true;
}

void GSVulkanBackend::SetPresentOptions(const GSPresentOptions &options)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GSPresentOptions sanitized = options;
    sanitized.internalScale = std::clamp<uint32_t>(sanitized.internalScale, 1u, m_maxInternalScale);
    sanitized.cropBiasY = std::clamp(sanitized.cropBiasY, 0.0f, 1.0f);
    sanitized.scanlineIntensity = std::clamp(sanitized.scanlineIntensity, 0.0f, 1.0f);
    sanitized.linearFilter = (sanitized.filterMode != GSPresentFilterMode::Nearest);
    if (sanitized.vsync != m_presentOptions.vsync)
        m_swapchainNeedsRecreate = true;
    if (sanitized.internalScale != m_internalScale)
        m_targetsNeedRecreate = true;
    if (sanitized.anime4kMode != m_presentOptions.anime4kMode)
    {
        m_anime4kCharValid = false;
        m_anime4kCharFbp = UINT32_MAX;
        for (auto &[fbp, target] : m_targets)
        {
            (void)fbp;
            target.anime4kDirty = true;
        }
    }
    m_presentOptions = sanitized;
}

GSPresentOptions GSVulkanBackend::GetPresentOptions() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_presentOptions;
}

void GSVulkanBackend::WaitIdle()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_device != VK_NULL_HANDLE)
    {
        vkDeviceWaitIdle(m_device);
        m_fencePending = false;
    }
}

void GSVulkanBackend::ShutdownHostPresentation()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_device != VK_NULL_HANDLE)
    {
        vkDeviceWaitIdle(m_device);
        m_fencePending = false;
    }
    destroyPresentResourcesLocked();
    if (m_surface != VK_NULL_HANDLE && m_instance != VK_NULL_HANDLE)
    {
        vkDestroySurfaceKHR(m_instance, m_surface, nullptr);
        m_surface = VK_NULL_HANDLE;
    }
    m_window = nullptr;
    m_swapchainReady = false;
}

void GSVulkanBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_memory.Initialize(vram, vramSize);
    if (m_initialized)
        return;
    m_initialized = true;

    // [kimikiss-recomp] Seed presentation options from optional env switches.
    m_presentOptions = GSPresentOptions{};
    if (const char *intScale = std::getenv("PS2X_INTEGER_SCALE");
        intScale != nullptr && intScale[0] != '\0' && std::strcmp(intScale, "0") != 0)
    {
        m_presentOptions.scaleMode = GSPresentScaleMode::Integer;
        m_presentOptions.filterMode = GSPresentFilterMode::Nearest;
        m_presentOptions.linearFilter = false;
    }
    if (const char *aspectEnv = std::getenv("PS2X_ASPECT"); aspectEnv != nullptr && aspectEnv[0] != '\0')
    {
        if (std::strcmp(aspectEnv, "4:3") == 0 || std::strcmp(aspectEnv, "4x3") == 0)
            m_presentOptions.scaleMode = GSPresentScaleMode::Aspect4x3;
        else if (std::strcmp(aspectEnv, "integer") == 0 || std::strcmp(aspectEnv, "int") == 0)
        {
            m_presentOptions.scaleMode = GSPresentScaleMode::Integer;
            m_presentOptions.filterMode = GSPresentFilterMode::Nearest;
            m_presentOptions.linearFilter = false;
        }
        else if (std::strcmp(aspectEnv, "16:9-crop") == 0 || std::strcmp(aspectEnv, "crop") == 0 ||
                 std::strcmp(aspectEnv, "16x9-crop") == 0)
            m_presentOptions.scaleMode = GSPresentScaleMode::Crop16x9;
        else if (std::strcmp(aspectEnv, "16:9-stretch") == 0 || std::strcmp(aspectEnv, "stretch") == 0 ||
                 std::strcmp(aspectEnv, "16x9-stretch") == 0 || std::strcmp(aspectEnv, "16:9") == 0)
            m_presentOptions.scaleMode = GSPresentScaleMode::Stretch16x9;
    }
    if (const char *cropBiasEnv = std::getenv("PS2X_CROP_BIAS"); cropBiasEnv != nullptr && cropBiasEnv[0] != '\0')
    {
        m_presentOptions.cropBiasY = std::clamp(static_cast<float>(std::atof(cropBiasEnv)), 0.0f, 1.0f);
    }
    if (const char *gsScaleEnv = std::getenv("PS2X_GS_SCALE"); gsScaleEnv != nullptr && gsScaleEnv[0] != '\0')
    {
        const int parsed = std::atoi(gsScaleEnv);
        m_presentOptions.internalScale = std::clamp<uint32_t>(static_cast<uint32_t>(std::max(parsed, 1)), 1u, kMaxInternalScale);
    }
    if (const char *filterEnv = std::getenv("PS2X_FILTER"); filterEnv != nullptr && filterEnv[0] != '\0')
    {
        if (std::strcmp(filterEnv, "nearest") == 0 || std::strcmp(filterEnv, "point") == 0)
            m_presentOptions.filterMode = GSPresentFilterMode::Nearest;
        else if (std::strcmp(filterEnv, "bilinear") == 0 || std::strcmp(filterEnv, "linear") == 0)
            m_presentOptions.filterMode = GSPresentFilterMode::Bilinear;
        else if (std::strcmp(filterEnv, "sharp") == 0 || std::strcmp(filterEnv, "sharp-bilinear") == 0)
            m_presentOptions.filterMode = GSPresentFilterMode::SharpBilinear;
        else if (std::strcmp(filterEnv, "bicubic") == 0 || std::strcmp(filterEnv, "cubic") == 0)
            m_presentOptions.filterMode = GSPresentFilterMode::Bicubic;
        m_presentOptions.linearFilter = (m_presentOptions.filterMode != GSPresentFilterMode::Nearest);
    }
    if (const char *scanEnv = std::getenv("PS2X_SCANLINES"); scanEnv != nullptr && scanEnv[0] != '\0')
    {
        m_presentOptions.scanlineIntensity = std::clamp(static_cast<float>(std::atof(scanEnv)), 0.0f, 1.0f);
    }
    if (const char *a4kEnv = std::getenv("PS2X_ANIME4K"); a4kEnv != nullptr && a4kEnv[0] != '\0')
    {
        if (std::strcmp(a4kEnv, "characters") == 0 || std::strcmp(a4kEnv, "char") == 0 ||
            std::strcmp(a4kEnv, "sprites") == 0 || std::strcmp(a4kEnv, "1") == 0)
            m_presentOptions.anime4kMode = GSAnime4KMode::Characters;
        else if (std::strcmp(a4kEnv, "full") == 0 || std::strcmp(a4kEnv, "full-frame") == 0 ||
                 std::strcmp(a4kEnv, "fullframe") == 0 || std::strcmp(a4kEnv, "2") == 0)
            m_presentOptions.anime4kMode = GSAnime4KMode::FullFrame;
        else
            m_presentOptions.anime4kMode = GSAnime4KMode::Off;
    }
    if (const char *vsyncEnv = std::getenv("PS2X_VSYNC");
        vsyncEnv != nullptr && std::strcmp(vsyncEnv, "0") == 0)
    {
        m_presentOptions.vsync = false;
    }
    m_internalScale = m_presentOptions.internalScale;

    if (!createDevice() || !createBuffers() || !createRenderPass() || !createPipeline())
    {
        std::fprintf(stderr, "[gs-vulkan] initialization failed; using the CPU rasterizer\n");
        m_ready = false;
        destroyGpu();
        return;
    }

    if (m_surface != VK_NULL_HANDLE)
    {
        if (createPresentResourcesLocked())
        {
            m_swapchainReady = true;
            std::fprintf(stderr, "[gs-vulkan] swapchain ready (%ux%u, %zu images, %s)\n",
                         m_swapchainExtent.width,
                         m_swapchainExtent.height,
                         m_swapchainImages.size(),
                         m_swapchainVsync ? "vsync=FIFO" : "vsync=OFF");
        }
        else
        {
            std::fprintf(stderr, "[gs-vulkan] swapchain setup failed; falling back to readback presenter\n");
            destroyPresentResourcesLocked();
            if (m_surface != VK_NULL_HANDLE)
            {
                vkDestroySurfaceKHR(m_instance, m_surface, nullptr);
                m_surface = VK_NULL_HANDLE;
            }
            m_swapchainReady = false;
        }
    }

    m_ready = true;
    std::fprintf(stderr, "[gs-vulkan] Vulkan GS backend ready (target %ux%u, %ux internal scale)\n",
                 targetPixelWidth(), targetPixelHeight(), m_internalScale);
}

void GSVulkanBackend::Reset()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_memory.Reset();
    m_pending.clear();
    m_vertices.clear();
    m_pendingReadPages.fill(0ull);
    m_pendingClutBlockCount = 0u;
    m_pendingClutOverflow = false;
    ++m_vramWriteEpoch;
    m_clutHashCache = {};
    m_atlasCursorX = 0u;
    m_atlasCursorY = 0u;
    m_atlasRowHeight = 0u;
    m_atlasCpuBytes.clear();
    m_atlasUploads.clear();
    m_activeTransfer = {};
    m_activeTransferDirtyMarked = false;
    destroyTextures();
    destroyTargets();
    m_lastFrame = PresentationFrame{};
    m_hasLastFrame = false;
    m_lastDisplayFbp = 0u;
    m_hasLastDisplayFbp = false;
    m_targetDirty = true;
}

void GSVulkanBackend::Submit(const GSPrimitiveBatch &batch)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_ready || batch.vertexCount == 0u)
        return;
    if (batch.state.prim.tme)
    {
        const uint32_t texW = std::clamp<uint32_t>(batch.state.textureWidth, 1u, 1024u);
        const uint32_t texH = std::clamp<uint32_t>(batch.state.textureHeight, 1u, 1024u);
        const auto &tex = batch.state.context.tex0;
        PageMask pixelMask{};
        uint32_t sx0 = 0u, sy0 = 0u, sx1 = texW, sy1 = texH;
        if (computeBatchSampleRect(batch, texW, texH, sx0, sy0, sx1, sy1))
            addRectPages(pixelMask, tex.psm, tex.tbp0, tex.tbw, sx0, sy0, sx1 - sx0, sy1 - sy0);
        else
            addRectPages(pixelMask, tex.psm, tex.tbp0, tex.tbw, 0u, 0u, texW, texH);
        unionPageMask(m_pendingReadPages, pixelMask);

        if (isIndexedPsm(tex.psm))
        {
            if (tex.csm == 0u)
            {
                bool found = false;
                for (uint32_t i = 0u; i < m_pendingClutBlockCount; ++i)
                {
                    if (m_pendingClutBlocks[i] == tex.cbp)
                    {
                        found = true;
                        break;
                    }
                }
                if (!found)
                {
                    if (m_pendingClutBlockCount < m_pendingClutBlocks.size())
                        m_pendingClutBlocks[m_pendingClutBlockCount++] = tex.cbp;
                    else
                        m_pendingClutOverflow = true;
                }
            }
            else
            {
                PageMask unusedPixel{}, clutMask{};
                computeTexturePixelAndClutPageMasks(batch.state, texW, texH, unusedPixel, clutMask);
                unionPageMask(m_pendingReadPages, clutMask);
            }
        }
    }
    PendingCommand command;
    command.kind = PendingCommand::Kind::Draw;
    command.batch = batch;
    m_pending.push_back(command);
    m_targetDirty = true;
}

void GSVulkanBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    // [kimikiss-recomp] LoadClut only snapshots into CPU m_clut without
    // modifying VRAM, and DecodeTexture already reloads CLUT from VRAM per draw
    // (textureKey hashes all CLUT regs), so do not drop the GPU texture cache.
    m_memory.LoadClut(tex0, texclut);
}

void GSVulkanBackend::BeginTransfer(const GSTransferCommand &command)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (command.direction == 0u)
    {
        // [kimikiss-recomp] Host-to-local setup does not mutate VRAM until
        // UploadImage arrives; defer any overlap flush until the first payload.
        m_memory.BeginTransfer(command);
        m_activeTransfer = command;
        m_activeTransferDirtyMarked = false;
        return;
    }

    m_activeTransfer = {};
    m_activeTransferDirtyMarked = false;
    if (command.direction == 2u)
    {
        PageMask writeMask{};
        addRectPages(writeMask,
                     command.bitbltbuf.dpsm,
                     command.bitbltbuf.dbp,
                     std::max<uint32_t>(command.bitbltbuf.dbw, 1u),
                     command.trxpos.dsax,
                     command.trxpos.dsay,
                     command.trxreg.rrw,
                     command.trxreg.rrh);
        resolvePendingOverlapLocked(writeMask, &command);
        m_memory.BeginTransfer(command);
        ++m_vramWriteEpoch;
        markTexturesDirtyLocked(writeMask, &command);
    }
    else
    {
        m_memory.BeginTransfer(command);
    }
}

void GSVulkanBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    g_gsProf.initIfNeeded();
    if (!m_activeTransferDirtyMarked &&
        m_activeTransfer.direction == 0u &&
        m_activeTransfer.trxreg.rrw > 0u &&
        m_activeTransfer.trxreg.rrh > 0u)
    {
        PageMask writeMask{};
        addRectPages(writeMask,
                     m_activeTransfer.bitbltbuf.dpsm,
                     m_activeTransfer.bitbltbuf.dbp,
                     std::max<uint32_t>(m_activeTransfer.bitbltbuf.dbw, 1u),
                     m_activeTransfer.trxpos.dsax,
                     m_activeTransfer.trxpos.dsay,
                     m_activeTransfer.trxreg.rrw,
                     m_activeTransfer.trxreg.rrh);
        resolvePendingOverlapLocked(writeMask, &m_activeTransfer);
        markTexturesDirtyLocked(writeMask, &m_activeTransfer);
        m_activeTransferDirtyMarked = true;
    }

    const auto t0 = g_gsProf.enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    m_memory.UploadImage(data, sizeBytes);
    ++m_vramWriteEpoch;
    if (g_gsProf.enabled)
    {
        ++g_gsProf.xferUploads;
        g_gsProf.xferUs += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
    }
}

void GSVulkanBackend::Flush()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_pending.empty())
        flushPendingLocked();
}

void GSVulkanBackend::TextureFlush()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_memory.TextureFlush();
}

void GSVulkanBackend::Sync(GSSyncReason reason)
{
    (void)reason;
}

void GSVulkanBackend::injectTestShapesLocked(uint32_t displayFbp)
{
    const auto addTestSprite = [&](float x0, float y0, float x1, float y1,
                                   uint8_t r, uint8_t g, uint8_t b, uint8_t a,
                                   bool blend)
    {
        PendingCommand command;
        command.kind = PendingCommand::Kind::Draw;
        command.batch.vertexCount = 2u;
        GSVertex &v0 = command.batch.vertices[0];
        GSVertex &v1 = command.batch.vertices[1];
        v0.x = x0;
        v0.y = y0;
        v1.x = x1;
        v1.y = y1;
        for (GSVertex *v : {&v0, &v1})
        {
            v->r = r;
            v->g = g;
            v->b = b;
            v->a = a;
        }
        command.batch.state.prim.type = GS_PRIM_SPRITE;
        command.batch.state.prim.iip = true;
        command.batch.state.prim.abe = blend;
        command.batch.state.context.scissor = {0u, 639u, 0u, 447u};
        command.batch.state.context.alpha = 0x44u;
        command.batch.state.context.test = 0x30000u;
        command.batch.state.context.frame.fbp = displayFbp;
        command.batch.state.context.frame.psm = GS_PSM_CT32;
        m_pending.push_back(command);
    };

    addTestSprite(60.0f, 30.0f, 300.0f, 190.0f, 255u, 32u, 32u, 128u, false);
    addTestSprite(240.0f, 110.0f, 480.0f, 220.0f, 32u, 255u, 32u, 64u, true);

    PendingCommand triangle;
    triangle.kind = PendingCommand::Kind::Draw;
    triangle.batch.vertexCount = 3u;
    const std::array<std::array<float, 7>, 3> vertices = {{
        {{360.0f, 20.0f, 255.0f, 255.0f, 0.0f, 255.0f, 255.0f}},
        {{620.0f, 180.0f, 0.0f, 255.0f, 255.0f, 255.0f, 255.0f}},
        {{360.0f, 220.0f, 64.0f, 64.0f, 255.0f, 255.0f, 255.0f}},
    }};
    for (size_t i = 0; i < vertices.size(); ++i)
    {
        GSVertex &v = triangle.batch.vertices[i];
        v.x = vertices[i][0];
        v.y = vertices[i][1];
        v.r = static_cast<uint8_t>(vertices[i][2]);
        v.g = static_cast<uint8_t>(vertices[i][3]);
        v.b = static_cast<uint8_t>(vertices[i][4]);
        v.a = static_cast<uint8_t>(vertices[i][5]);
    }
    triangle.batch.state.prim.type = GS_PRIM_TRIANGLE;
    triangle.batch.state.prim.iip = true;
    triangle.batch.state.context.scissor = {0u, 639u, 0u, 447u};
    triangle.batch.state.context.test = 0x30000u;
    triangle.batch.state.context.frame.fbp = displayFbp;
    triangle.batch.state.context.frame.psm = GS_PSM_CT32;
    m_pending.push_back(triangle);

    PendingCommand checker;
    checker.kind = PendingCommand::Kind::Draw;
    checker.batch.vertexCount = 2u;
    checker.batch.vertices[0].x = 470.0f;
    checker.batch.vertices[0].y = 20.0f;
    checker.batch.vertices[1].x = 630.0f;
    checker.batch.vertices[1].y = 180.0f;
    for (GSVertex *v : {&checker.batch.vertices[0], &checker.batch.vertices[1]})
    {
        v->r = 255u;
        v->g = 255u;
        v->b = 255u;
        v->a = 255u;
        v->u = 0u;
        v->v = 0u;
    }
    checker.batch.vertices[1].u = 64u * 16u;
    checker.batch.vertices[1].v = 64u * 16u;
    checker.batch.state.prim.type = GS_PRIM_SPRITE;
    checker.batch.state.prim.iip = true;
    checker.batch.state.prim.tme = true;
    checker.batch.state.prim.fst = true;
    checker.batch.state.context.tex0.psm = GS_PSM_CT32;
    checker.batch.state.context.tex0.tcc = 1u;
    checker.batch.state.context.scissor = {0u, 639u, 0u, 447u};
    checker.batch.state.context.test = 0x30000u;
    checker.batch.state.context.frame.fbp = displayFbp;
    checker.batch.state.context.frame.psm = GS_PSM_CT32;
    checker.batch.state.textureWidth = 64u;
    checker.batch.state.textureHeight = 64u;
    checker.textureOverride = &m_testTexture;
    m_pending.push_back(checker);
}

bool GSVulkanBackend::PresentSwapchain(const GSPresentationRequest &request,
                                       const std::function<void(void *vkCommandBuffer)> &overlayCallback,
                                       uint32_t *outWidth,
                                       uint32_t *outHeight,
                                       uint32_t *outDisplayFbp)
{
    if (!m_ready || !m_swapchainReady || m_window == nullptr)
        return false;

    const GSPmodeState pmode = decodePmode(request.pmode);
    uint32_t width = 640u;
    uint32_t height = 448u;
    GSDisplayReadOrigin origin{};
    uint32_t displayFbp = 0u;
    const uint32_t fbw1 = static_cast<uint32_t>((request.dispfb1 >> 9) & 0x3Fu);
    if (pmode.enableCrt1 && hasDisplaySetup(request.display1, fbw1))
    {
        decodeDisplaySize(request.display1, width, height);
        origin = decodeDisplayReadOrigin(request.dispfb1);
        displayFbp = static_cast<uint32_t>(request.dispfb1 & 0x1FFu);
    }
    else
    {
        const uint32_t fbw2 = static_cast<uint32_t>((request.dispfb2 >> 9) & 0x3Fu);
        if (pmode.enableCrt2 && hasDisplaySetup(request.display2, fbw2))
        {
            decodeDisplaySize(request.display2, width, height);
            origin = decodeDisplayReadOrigin(request.dispfb2);
            displayFbp = static_cast<uint32_t>(request.dispfb2 & 0x1FFu);
        }
    }

    const bool fieldMode = isFieldMode(request.smode2);
    const bool lineDouble = (height <= 256u) && (width >= height * 2u || fieldMode);
    const bool oddField = fieldMode && !lineDouble && ((request.vsyncTick & 1ull) != 0ull);
    const uint32_t presentWidth = width;
    const uint32_t presentHeight = lineDouble ? (height * 2u) : height;
    if (outWidth)
        *outWidth = presentWidth;
    if (outHeight)
        *outHeight = presentHeight;
    if (outDisplayFbp)
        *outDisplayFbp = displayFbp;

    int fbW = 0;
    int fbH = 0;
    glfwGetFramebufferSize(static_cast<GLFWwindow *>(m_window), &fbW, &fbH);
    if (fbW <= 0 || fbH <= 0)
    {
        // Window is minimized; sleep briefly so we do not busy-spin.
        std::this_thread::sleep_for(std::chrono::milliseconds(16));
        return true;
    }

    bool needRecreate = false;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        needRecreate = m_swapchainNeedsRecreate ||
                       m_swapchain == VK_NULL_HANDLE ||
                       static_cast<uint32_t>(fbW) != m_swapchainExtent.width ||
                       static_cast<uint32_t>(fbH) != m_swapchainExtent.height ||
                       m_presentOptions.vsync != m_swapchainVsync;
        if (needRecreate)
        {
            if (!recreateSwapchainLocked())
            {
                std::this_thread::sleep_for(std::chrono::milliseconds(16));
                return true;
            }
        }
    }

    // [kimikiss-recomp] Wait on the per-frame swapchain fence and acquire the
    // next swapchain image WITHOUT holding m_mutex, so GameThread::Submit()
    // never stalls behind FIFO VSync pacing.
    const VkFence frameFence = m_inFlightFences[m_currentFrame];
    const VkSemaphore imageAvailable = m_imageAvailableSemaphores[m_currentFrame];
    vkWaitForFences(m_device, 1u, &frameFence, VK_TRUE, UINT64_MAX);

    uint32_t imageIndex = 0u;
    const VkResult acquireResult = vkAcquireNextImageKHR(
        m_device, m_swapchain, UINT64_MAX, imageAvailable, VK_NULL_HANDLE, &imageIndex);
    if (acquireResult == VK_ERROR_OUT_OF_DATE_KHR)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_swapchainNeedsRecreate = true;
        (void)recreateSwapchainLocked();
        return true;
    }
    if (acquireResult != VK_SUCCESS && acquireResult != VK_SUBOPTIMAL_KHR)
    {
        return false;
    }
    const bool acquireSuboptimal = (acquireResult == VK_SUBOPTIMAL_KHR);

    if (imageIndex < m_imagesInFlight.size() && m_imagesInFlight[imageIndex] != VK_NULL_HANDLE)
    {
        vkWaitForFences(m_device, 1u, &m_imagesInFlight[imageIndex], VK_TRUE, UINT64_MAX);
    }
    if (imageIndex < m_imagesInFlight.size())
    {
        m_imagesInFlight[imageIndex] = frameFence;
    }

    VkResult presentResult = VK_SUCCESS;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_presentCount;

        static const bool gsTestEnabled = std::getenv("PS2X_GS_TEST") != nullptr;
        static const char *dumpTargetPath = std::getenv("PS2X_DUMP_TARGET");
        static const char *dumpFramePath = std::getenv("PS2X_DUMP_FRAME");
        static const char *dumpPresentPath = std::getenv("PS2X_DUMP_PRESENT");
        static bool dumpedTestBmp = false;

        if (m_targetsNeedRecreate && m_presentOptions.internalScale != m_internalScale)
        {
            (void)recreateTargetsForScaleLocked(m_presentOptions.internalScale);
        }

        if (gsTestEnabled)
        {
            static bool logged = false;
            if (!logged)
            {
                logged = true;
                std::fprintf(stderr,
                             "[gs-vulkan] present pmode=0x%llx dispfb1=0x%llx display1=0x%llx size=%ux%u origin=%u,%u crt1=%u crt2=%u\n",
                             static_cast<unsigned long long>(request.pmode),
                             static_cast<unsigned long long>(request.dispfb1),
                             static_cast<unsigned long long>(request.display1),
                             width, height, origin.x, origin.y,
                             pmode.enableCrt1 ? 1u : 0u,
                             pmode.enableCrt2 ? 1u : 0u);
            }
            injectTestShapesLocked(displayFbp);
        }

        const bool dumpTargetDue = (dumpTargetPath != nullptr) && ((m_presentCount % 600u) == 0u);
        const bool dumpFrameDue = (dumpFramePath != nullptr) && ((m_presentCount % 600u) == 0u);
        const bool testReadbackDue = gsTestEnabled && !dumpedTestBmp;
        const bool needReadback = dumpTargetDue || dumpFrameDue || testReadbackDue;

        if (needReadback)
        {
            ReadbackRequest readback{};
            readback.displayFbp = displayFbp;
            readback.width = width;
            readback.height = height;
            readback.originX = origin.x;
            readback.originY = origin.y;
            readback.dumpFullTarget = dumpTargetDue;
            executePendingLocked(&readback);
            m_targetDirty = false;

            if (testReadbackDue || dumpFrameDue)
            {
                if (lineDouble)
                {
                    lineDoubleFieldPresentation(static_cast<const uint8_t *>(m_readbackMapped),
                                                readback.width,
                                                readback.height,
                                                m_presentation);
                }
                else
                {
                    m_presentation.resize(static_cast<size_t>(readback.width) * readback.height * 4u);
                    std::memcpy(m_presentation.data(), m_readbackMapped, m_presentation.size());
                    if (fieldMode)
                        applyFieldPresentation(m_presentation, presentWidth, presentHeight, oddField);
                    for (size_t i = 3u; i < m_presentation.size(); i += 4u)
                        m_presentation[i] = 255u;
                }

                if (testReadbackDue)
                {
                    dumpedTestBmp = true;
                    writeTestBmp("gs_vulkan_test.bmp", m_presentation, presentWidth, presentHeight);
                }
                if (dumpFrameDue)
                {
                    std::fprintf(stderr, "[frame:state] call=%llu tick=%llu latch=1 w=%u h=%u scratch=%zu dfbp=0x%X sfbp=0x%X pref=0\n",
                                 static_cast<unsigned long long>(m_presentCount),
                                 static_cast<unsigned long long>(request.vsyncTick),
                                 presentWidth, presentHeight, m_presentation.size(),
                                 displayFbp, displayFbp);
                    char dumpName[512];
                    std::snprintf(dumpName, sizeof(dumpName), "%s.%llu.bmp", dumpFramePath,
                                  static_cast<unsigned long long>(m_presentCount));
                    writeFrameBmp24(dumpName, m_presentation, presentWidth, presentHeight);
                    std::fprintf(stderr, "[frame:dump] wrote %s (%ux%u) at call=%llu tick=%llu\n",
                                 dumpName, presentWidth, presentHeight,
                                 static_cast<unsigned long long>(m_presentCount),
                                 static_cast<unsigned long long>(request.vsyncTick));
                }
            }
        }
        else if (!m_pending.empty())
        {
            // [kimikiss-recomp] When double-buffered (drawFbp != displayFbp),
            // do not flush half-built back-buffer draws during PresentSwapchain;
            // sceGsSwapDBuff flushes the completed frame right before flipping DISPFB.
            bool touchesDisplayFbp = false;
            for (const PendingCommand &cmd : m_pending)
            {
                const uint32_t cmdFbp = (cmd.kind == PendingCommand::Kind::Clear)
                                            ? cmd.clearContext.frame.fbp
                                            : cmd.batch.state.context.frame.fbp;
                if (cmdFbp == displayFbp)
                {
                    touchesDisplayFbp = true;
                    break;
                }
            }
            if (touchesDisplayFbp)
            {
                executePendingLocked(nullptr);
                m_targetDirty = false;
            }
        }

        GpuTarget *displayTarget = getOrCreateTarget(displayFbp, VK_NULL_HANDLE);
        if (!displayTarget || displayTarget->presentDescriptor == VK_NULL_HANDLE)
            return false;

        // If the overlay renders ImGui, ensure any async GS fence is completed
        // before ImGui_ImplVulkan_RenderDrawData might upload new font textures
        // on m_queue via vkQueueWaitIdle.
        if (overlayCallback)
            waitForFenceLocked();

        const VkCommandBuffer cmd = m_presentCommands[m_currentFrame];
        vkResetFences(m_device, 1u, &frameFence);
        vkResetCommandBuffer(cmd, 0u);

        VkCommandBufferBeginInfo beginInfo{};
        beginInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
        beginInfo.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(cmd, &beginInfo);

        const VkImageMemoryBarrier toSample = imageBarrier(
            displayTarget->image,
            VK_IMAGE_LAYOUT_GENERAL,
            VK_IMAGE_LAYOUT_GENERAL,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
            VK_ACCESS_SHADER_READ_BIT);
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0u, 0u, nullptr, 0u, nullptr, 1u, &toSample);

        const uint32_t clampedWidth = std::clamp<uint32_t>(width, 1u, kDisplayWidth);
        const uint32_t clampedHeight = std::clamp<uint32_t>(height, 1u, kDisplayHeight);
        const uint32_t clampedOriginX = std::min<uint32_t>(origin.x, kTargetWidth - clampedWidth);
        const uint32_t clampedOriginY = std::min<uint32_t>(origin.y, kTargetHeight - clampedHeight);

        const float scaleF = static_cast<float>(m_internalScale);
        float dispOriginX = static_cast<float>(clampedOriginX) * scaleF;
        float dispOriginY = static_cast<float>(clampedOriginY) * scaleF;
        float dispW = static_cast<float>(clampedWidth) * scaleF;
        float dispH = static_cast<float>(clampedHeight) * scaleF;
        float invPresentW = 1.0f / static_cast<float>(targetPixelWidth());
        float invPresentH = 1.0f / static_cast<float>(targetPixelHeight());
        VkDescriptorSet presentDescriptor = displayTarget->presentDescriptor;
        int32_t presentFieldMode = (fieldMode && !lineDouble) ? (oddField ? 2 : 1) : 0;

        // [kimikiss-recomp] Optional Anime4K v3.2/v4 Upscale-CNN-x2 (M) Full-Frame pass:
        // resamples the active display region onto its true 1x logical grid (640x448)
        // and runs the 2x CNN into m_anime4kFullOut (1280x896) before swapchain presentation.
        if (m_presentOptions.anime4kMode == GSAnime4KMode::FullFrame &&
            ensureAnime4KResourcesLocked())
        {
            const uint32_t activeW = clampedWidth;
            const uint32_t activeH = std::clamp<uint32_t>(presentHeight, 1u, kDisplayHeight);
            recordAnime4KPassLocked(cmd, *displayTarget, /*isCharMode=*/false,
                                    dispOriginX, dispOriginY, dispW, dispH,
                                    activeW, activeH);
            const VkImageMemoryBarrier fullToSample = imageBarrier(
                m_anime4kFullOut.image,
                VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_GENERAL,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                VK_ACCESS_SHADER_READ_BIT);
            vkCmdPipelineBarrier(cmd,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 0u, 0u, nullptr, 0u, nullptr, 1u, &fullToSample);

            presentDescriptor = m_anime4kFullPresentDescriptor;
            dispOriginX = 0.0f;
            dispOriginY = 0.0f;
            dispW = static_cast<float>(activeW * 2u);
            dispH = static_cast<float>(activeH * 2u);
            invPresentW = 1.0f / static_cast<float>(m_anime4kFullOut.width);
            invPresentH = 1.0f / static_cast<float>(m_anime4kFullOut.height);
            presentFieldMode = 0;
        }

        VkClearValue clearColor{};
        clearColor.color = {{0.0f, 0.0f, 0.0f, 1.0f}};
        VkRenderPassBeginInfo rpBegin{};
        rpBegin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        rpBegin.renderPass = m_presentRenderPass;
        rpBegin.framebuffer = m_swapchainFramebuffers[imageIndex];
        rpBegin.renderArea = {{0, 0}, m_swapchainExtent};
        rpBegin.clearValueCount = 1u;
        rpBegin.pClearValues = &clearColor;
        vkCmdBeginRenderPass(cmd, &rpBegin, VK_SUBPASS_CONTENTS_INLINE);

        const uint32_t sw = std::max<uint32_t>(1u, m_swapchainExtent.width);
        const uint32_t sh = std::max<uint32_t>(1u, m_swapchainExtent.height);
        const float winAspect = static_cast<float>(sw) / static_cast<float>(sh);
        float dstW = static_cast<float>(sw);
        float dstH = static_cast<float>(sh);
        GSPresentFilterMode activeFilter = m_presentOptions.filterMode;

        auto fitAspect = [&](float targetAspect)
        {
            if (winAspect >= targetAspect)
            {
                dstH = static_cast<float>(sh);
                dstW = dstH * targetAspect;
            }
            else
            {
                dstW = static_cast<float>(sw);
                dstH = dstW / targetAspect;
            }
        };

        if (m_presentOptions.scaleMode == GSPresentScaleMode::Integer)
        {
            const uint32_t baseW = std::max<uint32_t>(1u, presentWidth);
            const uint32_t baseH = std::max<uint32_t>(1u, presentHeight);
            const uint32_t factor = std::min(sw / baseW, sh / baseH);
            if (factor >= 1u)
            {
                dstW = static_cast<float>(baseW * factor);
                dstH = static_cast<float>(baseH * factor);
            }
            else
            {
                fitAspect(4.0f / 3.0f);
            }
        }
        else if (m_presentOptions.scaleMode == GSPresentScaleMode::Crop16x9 ||
                 m_presentOptions.scaleMode == GSPresentScaleMode::Stretch16x9)
        {
            fitAspect(16.0f / 9.0f);
        }
        else
        {
            // Authentic 4:3 display aspect ratio (corrects PS2 640x448 10:7 PAR).
            fitAspect(4.0f / 3.0f);
        }

        const float vpX = std::floor((static_cast<float>(sw) - dstW) * 0.5f);
        const float vpY = std::floor((static_cast<float>(sh) - dstH) * 0.5f);
        VkViewport viewport{};
        viewport.x = vpX;
        viewport.y = vpY;
        viewport.width = std::max(1.0f, std::floor(dstW + 0.5f));
        viewport.height = std::max(1.0f, std::floor(dstH + 0.5f));
        viewport.minDepth = 0.0f;
        viewport.maxDepth = 1.0f;

        VkRect2D scissor{};
        scissor.offset = {std::max(0, static_cast<int32_t>(vpX)),
                          std::max(0, static_cast<int32_t>(vpY))};
        scissor.extent = {
            std::min<uint32_t>(sw - static_cast<uint32_t>(scissor.offset.x), static_cast<uint32_t>(viewport.width)),
            std::min<uint32_t>(sh - static_cast<uint32_t>(scissor.offset.y), static_cast<uint32_t>(viewport.height))};

        float cropOriginX = dispOriginX;
        float cropOriginY = dispOriginY;
        float cropW = dispW;
        float cropH = dispH;
        float scanlineCount = static_cast<float>(clampedHeight);
        if (m_presentOptions.scaleMode == GSPresentScaleMode::Crop16x9)
        {
            // Keep authentic 4:3 proportions while filling 16:9 horizontally:
            // visible vertical fraction is (4/3) / (16/9) = 0.75.
            constexpr float kVisibleFraction = (4.0f / 3.0f) / (16.0f / 9.0f);
            cropH = dispH * kVisibleFraction;
            cropOriginY = dispOriginY + (dispH - cropH) * std::clamp(m_presentOptions.cropBiasY, 0.0f, 1.0f);
            scanlineCount *= kVisibleFraction;
        }

        PresentPushConstants pc{};
        pc.dispOriginX = dispOriginX;
        pc.dispOriginY = dispOriginY;
        pc.dispWidth = dispW;
        pc.dispHeight = dispH;
        pc.cropOriginX = cropOriginX;
        pc.cropOriginY = cropOriginY;
        pc.cropWidth = cropW;
        pc.cropHeight = cropH;
        pc.invTargetW = invPresentW;
        pc.invTargetH = invPresentH;
        pc.scanlineIntensity = m_presentOptions.scanlineIntensity;
        pc.scanlineCount = scanlineCount;
        pc.fieldMode = presentFieldMode;
        pc.filterMode = static_cast<int32_t>(activeFilter);
        pc.internalScale = static_cast<int32_t>(m_internalScale);

        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_presentPipeline);
        vkCmdSetViewport(cmd, 0u, 1u, &viewport);
        vkCmdSetScissor(cmd, 0u, 1u, &scissor);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_presentPipelineLayout,
                                0u, 1u, &presentDescriptor, 0u, nullptr);
        vkCmdPushConstants(cmd, m_presentPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
                           0u, sizeof(pc), &pc);
        vkCmdDraw(cmd, 3u, 1u, 0u, 0u);

        if (overlayCallback)
        {
            overlayCallback(static_cast<void *>(cmd));
        }

        vkCmdEndRenderPass(cmd);

        const VkImageMemoryBarrier toDraw = imageBarrier(
            displayTarget->image,
            VK_IMAGE_LAYOUT_GENERAL,
            VK_IMAGE_LAYOUT_GENERAL,
            VK_ACCESS_SHADER_READ_BIT,
            VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
                VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0u, 0u, nullptr, 0u, nullptr, 1u, &toDraw);

        vkEndCommandBuffer(cmd);

        const VkPipelineStageFlags waitStage = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
        const VkSemaphore renderFinished = m_renderFinishedSemaphores[imageIndex];
        VkSubmitInfo submitInfo{};
        submitInfo.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
        submitInfo.waitSemaphoreCount = 1u;
        submitInfo.pWaitSemaphores = &imageAvailable;
        submitInfo.pWaitDstStageMask = &waitStage;
        submitInfo.commandBufferCount = 1u;
        submitInfo.pCommandBuffers = &cmd;
        submitInfo.signalSemaphoreCount = 1u;
        submitInfo.pSignalSemaphores = &renderFinished;
        if (vkQueueSubmit(m_queue, 1u, &submitInfo, frameFence) != VK_SUCCESS)
            return false;

        if (dumpPresentPath != nullptr && dumpPresentPath[0] != '\0' && m_swapchainSupportsTransferSrc &&
            ((m_presentCount % 600u) == 0u || (gsTestEnabled && m_presentCount == 2u)))
        {
            dumpSwapchainImageLocked(imageIndex, dumpPresentPath);
        }

        VkPresentInfoKHR presentInfo{};
        presentInfo.sType = VK_STRUCTURE_TYPE_PRESENT_INFO_KHR;
        presentInfo.waitSemaphoreCount = 1u;
        presentInfo.pWaitSemaphores = &renderFinished;
        presentInfo.swapchainCount = 1u;
        presentInfo.pSwapchains = &m_swapchain;
        presentInfo.pImageIndices = &imageIndex;
        presentResult = vkQueuePresentKHR(m_queue, &presentInfo);
    }

    if (presentResult == VK_ERROR_OUT_OF_DATE_KHR || presentResult == VK_SUBOPTIMAL_KHR || acquireSuboptimal)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_swapchainNeedsRecreate = true;
    }

    m_currentFrame = (m_currentFrame + 1u) % kMaxFramesInFlight;
    return true;
}

PresentationFrame GSVulkanBackend::Present(const GSPresentationRequest &request)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    PresentationFrame frame;
    if (!m_ready)
        return frame;

    const GSPmodeState pmode = decodePmode(request.pmode);
    uint32_t width = 640u;
    uint32_t height = 448u;
    GSDisplayReadOrigin origin{};
    uint32_t displayFbp = 0u;
    const uint32_t fbw1 = static_cast<uint32_t>((request.dispfb1 >> 9) & 0x3Fu);
    if (pmode.enableCrt1 && hasDisplaySetup(request.display1, fbw1))
    {
        decodeDisplaySize(request.display1, width, height);
        origin = decodeDisplayReadOrigin(request.dispfb1);
        displayFbp = static_cast<uint32_t>(request.dispfb1 & 0x1FFu);
    }
    else
    {
        const uint32_t fbw2 = static_cast<uint32_t>((request.dispfb2 >> 9) & 0x3Fu);
        if (pmode.enableCrt2 && hasDisplaySetup(request.display2, fbw2))
        {
            decodeDisplaySize(request.display2, width, height);
            origin = decodeDisplayReadOrigin(request.dispfb2);
            displayFbp = static_cast<uint32_t>(request.dispfb2 & 0x1FFu);
        }
    }

    const bool fieldMode = isFieldMode(request.smode2);
    // [kimikiss-recomp] KimiKiss calls sceGsResetGraph(0, 1, 2, 1) (SMODE2=3:
    // INT=1, FFMD=1) with DISPLAY1 640x224 (DH=223). Line-double any half-height
    // half-aspect or field-mode display (e.g. 640x224 -> 640x448) so the host
    // window presents proper 4:3 aspect without discarding scanlines.
    const bool lineDouble = (height <= 256u) && (width >= height * 2u || fieldMode);
    const bool oddField = fieldMode && !lineDouble && ((request.vsyncTick & 1ull) != 0ull);

    // [kimikiss-recomp] Redundant-present skip (see header note). The test
    // pattern injects draws into m_pending below, so it always takes the
    // record path. Dump cadence is driven by present count (every 600) so
    // idle stretches still dump on schedule: a due dump forces a record.
    ++m_presentCount;
    static const bool gsTestEnabled = std::getenv("PS2X_GS_TEST") != nullptr;
    static const char *dumpPath = std::getenv("PS2X_DUMP_TARGET");
    {
        const bool dumpDue = dumpPath != nullptr && (m_presentCount % 600u) == 0u;
        if (!gsTestEnabled && m_hasLastFrame && m_pending.empty() &&
            !m_targetDirty &&
            width == m_lastPresentWidth && height == m_lastPresentHeight &&
            origin.x == m_lastOriginX && origin.y == m_lastOriginY && oddField == m_lastOddField &&
            m_hasLastDisplayFbp && displayFbp == m_lastDisplayFbp &&
            !dumpDue)
        {
            frame = m_lastFrame;
            frame.displayFbp = displayFbp;
            frame.sourceFbp = displayFbp;
            return frame;
        }
        m_dumpFullTargetOnce = dumpDue;
    }

    if (gsTestEnabled)
    {
        static bool logged = false;
        if (!logged)
        {
            logged = true;
            std::fprintf(stderr,
                         "[gs-vulkan] present pmode=0x%llx dispfb1=0x%llx display1=0x%llx size=%ux%u origin=%u,%u crt1=%u crt2=%u\n",
                         static_cast<unsigned long long>(request.pmode),
                         static_cast<unsigned long long>(request.dispfb1),
                         static_cast<unsigned long long>(request.display1),
                         width, height, origin.x, origin.y,
                         pmode.enableCrt1 ? 1u : 0u,
                         pmode.enableCrt2 ? 1u : 0u);
        }

        injectTestShapesLocked(displayFbp);
    }

    ReadbackRequest readback{};
    readback.displayFbp = displayFbp;
    readback.width = width;
    readback.height = height;
    readback.originX = origin.x;
    readback.originY = origin.y;
    readback.dumpFullTarget = (dumpPath != nullptr) && m_dumpFullTargetOnce;
    m_dumpFullTargetOnce = false;

    executePendingLocked(&readback);
    m_targetDirty = false;
    ++m_frameSeq;

    uint32_t presentWidth = readback.width;
    uint32_t presentHeight = readback.height;
    if (lineDouble)
    {
        lineDoubleFieldPresentation(static_cast<const uint8_t *>(m_readbackMapped),
                                    readback.width,
                                    readback.height,
                                    m_presentation);
        presentHeight = readback.height * 2u;
    }
    else
    {
        m_presentation.resize(static_cast<size_t>(readback.width) * readback.height * 4u);
        std::memcpy(m_presentation.data(), m_readbackMapped, m_presentation.size());
        if (fieldMode)
            applyFieldPresentation(m_presentation, presentWidth, presentHeight, oddField);
        for (size_t i = 3u; i < m_presentation.size(); i += 4u)
            m_presentation[i] = 255u;
    }

    if (gsTestEnabled)
    {
        static bool dumped = false;
        if (!dumped)
        {
            dumped = true;
            writeTestBmp("gs_vulkan_test.bmp", m_presentation, presentWidth, presentHeight);
        }
    }

    frame.pixels = m_presentation;
    frame.width = presentWidth;
    frame.height = presentHeight;
    frame.displayFbp = displayFbp;
    frame.sourceFbp = displayFbp;
    frame.frameSeq = m_frameSeq;
    frame.usedPreferred = false;
    // [kimikiss-recomp] Cache for the redundant-present skip above.
    m_lastFrame = frame;
    m_lastPresentWidth = width;
    m_lastPresentHeight = height;
    m_lastOriginX = origin.x;
    m_lastOriginY = origin.y;
    m_lastOddField = oddField;
    m_hasLastFrame = true;
    m_lastDisplayFbp = displayFbp;
    m_hasLastDisplayFbp = true;
    return frame;
}

bool GSVulkanBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_pending.empty())
    {
        PageMask fbMask{};
        const uint32_t x0 = std::min<uint32_t>(context.scissor.x0, kTargetWidth - 1u);
        const uint32_t y0 = std::min<uint32_t>(context.scissor.y0, kTargetHeight - 1u);
        const uint32_t x1 = std::min<uint32_t>(std::max<uint32_t>(context.scissor.x1, x0), kTargetWidth - 1u);
        const uint32_t y1 = std::min<uint32_t>(std::max<uint32_t>(context.scissor.y1, y0), kTargetHeight - 1u);
        addRectPages(fbMask, context.frame.psm, context.frame.fbp << 5u,
                     std::max<uint32_t>(context.frame.fbw, 1u), x0, y0, x1 - x0 + 1u, y1 - y0 + 1u);
        resolvePendingOverlapLocked(fbMask, nullptr);
    }
    m_memory.ClearFramebuffer(context, rgba);
    ++m_vramWriteEpoch;
    if (!m_ready)
        return false;
    PendingCommand command;
    command.kind = PendingCommand::Kind::Clear;
    command.clearContext = context;
    command.clearColor = rgba;
    m_pending.push_back(command);
    m_targetDirty = true;
    return true;
}

uint32_t GSVulkanBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_memory.ConsumeLocalToHostBytes(dst, maxBytes);
}

uint32_t GSVulkanBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    return m_memory.ReadVram(psm, base, bw, x, y);
}

void GSVulkanBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    PageMask writeMask{};
    addRectPages(writeMask, static_cast<uint8_t>(psm), base, std::max<uint32_t>(bw, 1u), x, y, 1u, 1u);
    resolvePendingOverlapLocked(writeMask, nullptr);
    m_memory.WriteVram(psm, base, bw, x, y, value);
    ++m_vramWriteEpoch;
    markTexturesDirtyLocked(writeMask, nullptr);
}

void GSVulkanBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    m_memory.SnapshotVram(out);
}

GSTransferSnapshot GSVulkanBackend::GetTransferSnapshot() const
{
    return m_memory.GetTransferSnapshot();
}

bool GSVulkanBackend::createDevice()
{
    VkApplicationInfo application{};
    application.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    application.pApplicationName = "KimiKissRecomp";
    application.applicationVersion = VK_MAKE_VERSION(1, 0, 0);
    application.pEngineName = "PS2Recomp";
    application.engineVersion = VK_MAKE_VERSION(1, 0, 0);
    application.apiVersion = VK_API_VERSION_1_2;

    std::vector<const char *> instanceExtensions;
    if (m_window != nullptr)
    {
        uint32_t glfwExtCount = 0u;
        const char **glfwExts = glfwGetRequiredInstanceExtensions(&glfwExtCount);
        if (glfwExts != nullptr && glfwExtCount > 0u)
        {
            instanceExtensions.assign(glfwExts, glfwExts + glfwExtCount);
        }
    }

    VkInstanceCreateInfo instanceInfo{};
    instanceInfo.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    instanceInfo.pApplicationInfo = &application;
    instanceInfo.enabledExtensionCount = static_cast<uint32_t>(instanceExtensions.size());
    instanceInfo.ppEnabledExtensionNames = instanceExtensions.empty() ? nullptr : instanceExtensions.data();
    if (vkCreateInstance(&instanceInfo, nullptr, &m_instance) != VK_SUCCESS)
        return false;

    if (m_window != nullptr)
    {
        if (glfwCreateWindowSurface(m_instance, static_cast<GLFWwindow *>(m_window), nullptr, &m_surface) != VK_SUCCESS)
        {
            std::fprintf(stderr, "[gs-vulkan] glfwCreateWindowSurface failed; continuing headless\n");
            m_surface = VK_NULL_HANDLE;
        }
    }

    uint32_t deviceCount = 0u;
    if (vkEnumeratePhysicalDevices(m_instance, &deviceCount, nullptr) != VK_SUCCESS || deviceCount == 0u)
        return false;
    std::vector<VkPhysicalDevice> devices(deviceCount);
    vkEnumeratePhysicalDevices(m_instance, &deviceCount, devices.data());

    auto supportsSwapchain = [](VkPhysicalDevice device) -> bool
    {
        uint32_t extCount = 0u;
        if (vkEnumerateDeviceExtensionProperties(device, nullptr, &extCount, nullptr) != VK_SUCCESS)
            return false;
        std::vector<VkExtensionProperties> exts(extCount);
        vkEnumerateDeviceExtensionProperties(device, nullptr, &extCount, exts.data());
        for (const VkExtensionProperties &ext : exts)
        {
            if (std::strcmp(ext.extensionName, VK_KHR_SWAPCHAIN_EXTENSION_NAME) == 0)
                return true;
        }
        return false;
    };

    bool foundAny = false;
    for (VkPhysicalDevice device : devices)
    {
        if (m_surface != VK_NULL_HANDLE && !supportsSwapchain(device))
            continue;
        if (m_surface != VK_NULL_HANDLE)
        {
            uint32_t formatCount = 0u;
            uint32_t presentModeCount = 0u;
            vkGetPhysicalDeviceSurfaceFormatsKHR(device, m_surface, &formatCount, nullptr);
            vkGetPhysicalDeviceSurfacePresentModesKHR(device, m_surface, &presentModeCount, nullptr);
            if (formatCount == 0u || presentModeCount == 0u)
                continue;
        }

        VkPhysicalDeviceProperties properties{};
        vkGetPhysicalDeviceProperties(device, &properties);

        uint32_t familyCount = 0u;
        vkGetPhysicalDeviceQueueFamilyProperties(device, &familyCount, nullptr);
        std::vector<VkQueueFamilyProperties> families(familyCount);
        vkGetPhysicalDeviceQueueFamilyProperties(device, &familyCount, families.data());

        uint32_t queueFamily = std::numeric_limits<uint32_t>::max();
        for (uint32_t i = 0u; i < familyCount; ++i)
        {
            if ((families[i].queueFlags & VK_QUEUE_GRAPHICS_BIT) == 0u)
                continue;
            if (m_surface != VK_NULL_HANDLE)
            {
                VkBool32 presentSupport = VK_FALSE;
                if (vkGetPhysicalDeviceSurfaceSupportKHR(device, i, m_surface, &presentSupport) != VK_SUCCESS ||
                    presentSupport != VK_TRUE)
                    continue;
            }
            queueFamily = i;
            break;
        }
        if (queueFamily == std::numeric_limits<uint32_t>::max())
            continue;

        if (!foundAny)
        {
            m_physical = device;
            m_queueFamily = queueFamily;
            foundAny = true;
        }
        if (properties.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU)
        {
            m_physical = device;
            m_queueFamily = queueFamily;
            break;
        }
    }

    if (m_physical == VK_NULL_HANDLE)
        return false;

    const float priority = 1.0f;
    VkDeviceQueueCreateInfo queueInfo{};
    queueInfo.sType = VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO;
    queueInfo.queueFamilyIndex = m_queueFamily;
    queueInfo.queueCount = 1u;
    queueInfo.pQueuePriorities = &priority;

    const char *swapchainExt = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    VkDeviceCreateInfo deviceInfo{};
    deviceInfo.sType = VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO;
    deviceInfo.queueCreateInfoCount = 1u;
    deviceInfo.pQueueCreateInfos = &queueInfo;
    if (m_surface != VK_NULL_HANDLE)
    {
        deviceInfo.enabledExtensionCount = 1u;
        deviceInfo.ppEnabledExtensionNames = &swapchainExt;
    }
    if (vkCreateDevice(m_physical, &deviceInfo, nullptr, &m_device) != VK_SUCCESS)
        return false;

    vkGetDeviceQueue(m_device, m_queueFamily, 0u, &m_queue);

    VkCommandPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    poolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    poolInfo.queueFamilyIndex = m_queueFamily;
    if (vkCreateCommandPool(m_device, &poolInfo, nullptr, &m_commandPool) != VK_SUCCESS)
        return false;

    VkCommandBufferAllocateInfo commandInfo{};
    commandInfo.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    commandInfo.commandPool = m_commandPool;
    commandInfo.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    commandInfo.commandBufferCount = 1u;
    if (vkAllocateCommandBuffers(m_device, &commandInfo, &m_command) != VK_SUCCESS)
        return false;

    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    if (vkCreateFence(m_device, &fenceInfo, nullptr, &m_fence) != VK_SUCCESS)
        return false;

    VkPhysicalDeviceProperties properties{};
    vkGetPhysicalDeviceProperties(m_physical, &properties);
    const uint32_t maxDim = std::min({properties.limits.maxImageDimension2D,
                                      properties.limits.maxFramebufferWidth,
                                      properties.limits.maxFramebufferHeight});
    m_maxInternalScale = std::clamp<uint32_t>(maxDim / std::max(kTargetWidth, kTargetHeight), 1u, kMaxInternalScale);
    m_presentOptions.internalScale = std::clamp<uint32_t>(m_presentOptions.internalScale, 1u, m_maxInternalScale);
    m_internalScale = m_presentOptions.internalScale;
    std::fprintf(stderr, "[gs-vulkan] device: %s (max internal scale %ux)\n",
                 properties.deviceName, m_maxInternalScale);
    return true;
}

bool GSVulkanBackend::createRenderPass()
{
    VkAttachmentDescription attachment{};
    attachment.format = kTargetFormat;
    attachment.samples = VK_SAMPLE_COUNT_1_BIT;
    attachment.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
    attachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    attachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    attachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    attachment.initialLayout = VK_IMAGE_LAYOUT_GENERAL;
    attachment.finalLayout = VK_IMAGE_LAYOUT_GENERAL;

    VkAttachmentReference reference{};
    reference.attachment = 0u;
    reference.layout = VK_IMAGE_LAYOUT_GENERAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1u;
    subpass.pColorAttachments = &reference;

    VkRenderPassCreateInfo renderInfo{};
    renderInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    renderInfo.attachmentCount = 1u;
    renderInfo.pAttachments = &attachment;
    renderInfo.subpassCount = 1u;
    renderInfo.pSubpasses = &subpass;
    return vkCreateRenderPass(m_device, &renderInfo, nullptr, &m_renderPass) == VK_SUCCESS;
}

bool GSVulkanBackend::createBuffers()
{
    const VkDeviceSize vertexBytes = static_cast<VkDeviceSize>(kMaxVertices) * sizeof(Vertex);
    VkBufferCreateInfo bufferInfo{};
    bufferInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufferInfo.size = vertexBytes;
    bufferInfo.usage = VK_BUFFER_USAGE_VERTEX_BUFFER_BIT;
    bufferInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(m_device, &bufferInfo, nullptr, &m_vertexBuffer) != VK_SUCCESS)
        return false;
    VkMemoryRequirements requirements{};
    vkGetBufferMemoryRequirements(m_device, m_vertexBuffer, &requirements);
    VkMemoryAllocateInfo allocation{};
    allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = findMemoryType(requirements.memoryTypeBits,
                                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (allocation.memoryTypeIndex == std::numeric_limits<uint32_t>::max() ||
        vkAllocateMemory(m_device, &allocation, nullptr, &m_vertexMemory) != VK_SUCCESS ||
        vkBindBufferMemory(m_device, m_vertexBuffer, m_vertexMemory, 0u) != VK_SUCCESS ||
        vkMapMemory(m_device, m_vertexMemory, 0u, VK_WHOLE_SIZE, 0u, &m_vertexMapped) != VK_SUCCESS)
        return false;

    bufferInfo.size = static_cast<VkDeviceSize>(kMaxDraws) * kUniformStride;
    bufferInfo.usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    if (vkCreateBuffer(m_device, &bufferInfo, nullptr, &m_uniformBuffer) != VK_SUCCESS)
        return false;
    vkGetBufferMemoryRequirements(m_device, m_uniformBuffer, &requirements);
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = findMemoryType(requirements.memoryTypeBits,
                                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (allocation.memoryTypeIndex == std::numeric_limits<uint32_t>::max() ||
        vkAllocateMemory(m_device, &allocation, nullptr, &m_uniformMemory) != VK_SUCCESS ||
        vkBindBufferMemory(m_device, m_uniformBuffer, m_uniformMemory, 0u) != VK_SUCCESS ||
        vkMapMemory(m_device, m_uniformMemory, 0u, VK_WHOLE_SIZE, 0u, &m_uniformMapped) != VK_SUCCESS)
        return false;

    // [kimikiss-recomp] The readback buffer holds the display region at offset 0
    // and, when PS2X_DUMP_TARGET is set, the whole target after it, so geometry
    // that lands outside the display window can be inspected.
    bufferInfo.size = static_cast<VkDeviceSize>(kDisplayWidth) * kDisplayHeight * 4u +
                      static_cast<VkDeviceSize>(kTargetWidth) * kTargetHeight * 4u;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    if (vkCreateBuffer(m_device, &bufferInfo, nullptr, &m_readbackBuffer) != VK_SUCCESS)
        return false;
    vkGetBufferMemoryRequirements(m_device, m_readbackBuffer, &requirements);
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = findMemoryType(requirements.memoryTypeBits,
                                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (allocation.memoryTypeIndex == std::numeric_limits<uint32_t>::max() ||
        vkAllocateMemory(m_device, &allocation, nullptr, &m_readbackMemory) != VK_SUCCESS ||
        vkBindBufferMemory(m_device, m_readbackBuffer, m_readbackMemory, 0u) != VK_SUCCESS ||
        vkMapMemory(m_device, m_readbackMemory, 0u, VK_WHOLE_SIZE, 0u, &m_readbackMapped) != VK_SUCCESS)
        return false;

    // [kimikiss-recomp] Persistent texture staging buffer: eliminates per-texture
    // vkCreateBuffer/vkAllocateMemory/vkQueueWaitIdle stalls.
    bufferInfo.size = kStagingBufferBytes;
    bufferInfo.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    if (vkCreateBuffer(m_device, &bufferInfo, nullptr, &m_stagingBuffer) != VK_SUCCESS)
        return false;
    vkGetBufferMemoryRequirements(m_device, m_stagingBuffer, &requirements);
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = findMemoryType(requirements.memoryTypeBits,
                                                VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (allocation.memoryTypeIndex == std::numeric_limits<uint32_t>::max() ||
        vkAllocateMemory(m_device, &allocation, nullptr, &m_stagingMemory) != VK_SUCCESS ||
        vkBindBufferMemory(m_device, m_stagingBuffer, m_stagingMemory, 0u) != VK_SUCCESS ||
        vkMapMemory(m_device, m_stagingMemory, 0u, VK_WHOLE_SIZE, 0u, &m_stagingMapped) != VK_SUCCESS)
        return false;

    return true;
}

bool GSVulkanBackend::createPipeline()
{
    VkDescriptorSetLayoutBinding bindings[2]{};
    bindings[0].binding = 0u;
    bindings[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    bindings[0].descriptorCount = 1u;
    bindings[0].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
    bindings[1].binding = 1u;
    bindings[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    bindings[1].descriptorCount = 1u;
    bindings[1].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;

    VkDescriptorSetLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount = 2u;
    layoutInfo.pBindings = bindings;
    if (vkCreateDescriptorSetLayout(m_device, &layoutInfo, nullptr, &m_descriptorLayout) != VK_SUCCESS)
        return false;

    // [kimikiss-recomp] Separate pool for immortal fallback/test/atlas textures
    // so resetting/freeing dynamic texture sets never disturbs them.
    VkDescriptorPoolSize staticSizes[2]{};
    staticSizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    staticSizes[0].descriptorCount = 3u;
    staticSizes[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    staticSizes[1].descriptorCount = 3u;
    VkDescriptorPoolCreateInfo staticPoolInfo{};
    staticPoolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    staticPoolInfo.maxSets = 3u;
    staticPoolInfo.poolSizeCount = 2u;
    staticPoolInfo.pPoolSizes = staticSizes;
    if (vkCreateDescriptorPool(m_device, &staticPoolInfo, nullptr, &m_staticDescriptorPool) != VK_SUCCESS)
        return false;

    // [kimikiss-recomp] Pool for GpuTarget drawTextureDescriptors (render-target-as-texture).
    VkDescriptorPoolSize targetDrawSizes[2]{};
    targetDrawSizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    targetDrawSizes[0].descriptorCount = 32u;
    targetDrawSizes[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    targetDrawSizes[1].descriptorCount = 32u;
    VkDescriptorPoolCreateInfo targetDrawPoolInfo{};
    targetDrawPoolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    targetDrawPoolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    targetDrawPoolInfo.maxSets = 32u;
    targetDrawPoolInfo.poolSizeCount = 2u;
    targetDrawPoolInfo.pPoolSizes = targetDrawSizes;
    if (vkCreateDescriptorPool(m_device, &targetDrawPoolInfo, nullptr, &m_targetDrawDescriptorPool) != VK_SUCCESS)
        return false;

    constexpr uint32_t kDynamicPoolSets = kMaxDraws * 2u;
    VkDescriptorPoolSize poolSizes[2]{};
    poolSizes[0].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    poolSizes[0].descriptorCount = kDynamicPoolSets;
    poolSizes[1].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    poolSizes[1].descriptorCount = kDynamicPoolSets;
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    poolInfo.maxSets = kDynamicPoolSets;
    poolInfo.poolSizeCount = 2u;
    poolInfo.pPoolSizes = poolSizes;
    if (vkCreateDescriptorPool(m_device, &poolInfo, nullptr, &m_descriptorPool) != VK_SUCCESS)
        return false;

    VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
    pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfo.setLayoutCount = 1u;
    pipelineLayoutInfo.pSetLayouts = &m_descriptorLayout;
    if (vkCreatePipelineLayout(m_device, &pipelineLayoutInfo, nullptr, &m_pipelineLayout) != VK_SUCCESS)
        return false;

    VkShaderModule vertexModule = VK_NULL_HANDLE;
    VkShaderModule fragmentModule = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo shaderInfo{};
    shaderInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    shaderInfo.codeSize = sizeof(gs2d_vert_spv);
    shaderInfo.pCode = gs2d_vert_spv;
    if (vkCreateShaderModule(m_device, &shaderInfo, nullptr, &vertexModule) != VK_SUCCESS)
        return false;
    shaderInfo.codeSize = sizeof(gs2d_frag_spv);
    shaderInfo.pCode = gs2d_frag_spv;
    if (vkCreateShaderModule(m_device, &shaderInfo, nullptr, &fragmentModule) != VK_SUCCESS)
        return false;

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertexModule;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragmentModule;
    stages[1].pName = "main";

    VkVertexInputBindingDescription vertexBinding{};
    vertexBinding.binding = 0u;
    vertexBinding.stride = sizeof(Vertex);
    vertexBinding.inputRate = VK_VERTEX_INPUT_RATE_VERTEX;
    VkVertexInputAttributeDescription attributes[4]{};
    attributes[0] = {0u, 0u, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, x)};
    attributes[1] = {1u, 0u, VK_FORMAT_R32G32_SFLOAT, offsetof(Vertex, u)};
    attributes[2] = {2u, 0u, VK_FORMAT_R8G8B8A8_UNORM, offsetof(Vertex, r)};
    attributes[3] = {3u, 0u, VK_FORMAT_R32_SFLOAT, offsetof(Vertex, fog)};

    VkPipelineVertexInputStateCreateInfo vertexInput{};
    vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;
    vertexInput.vertexBindingDescriptionCount = 1u;
    vertexInput.pVertexBindingDescriptions = &vertexBinding;
    vertexInput.vertexAttributeDescriptionCount = 4u;
    vertexInput.pVertexAttributeDescriptions = attributes;

    VkPipelineInputAssemblyStateCreateInfo assembly{};
    assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo viewportState{};
    viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportState.viewportCount = 1u;
    viewportState.scissorCount = 1u;

    VkPipelineRasterizationStateCreateInfo raster{};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisample{};
    multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState blendAttachment{};
    blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                     VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;

    VkPipelineColorBlendStateCreateInfo blend{};
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = 1u;
    blend.pAttachments = &blendAttachment;

    const VkDynamicState dynamicStates[] = {
        VK_DYNAMIC_STATE_VIEWPORT,
        VK_DYNAMIC_STATE_SCISSOR,
        VK_DYNAMIC_STATE_BLEND_CONSTANTS,
    };
    VkPipelineDynamicStateCreateInfo dynamic{};
    dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic.dynamicStateCount = static_cast<uint32_t>(std::size(dynamicStates));
    dynamic.pDynamicStates = dynamicStates;

    VkGraphicsPipelineCreateInfo pipelineInfo{};
    pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipelineInfo.stageCount = 2u;
    pipelineInfo.pStages = stages;
    pipelineInfo.pVertexInputState = &vertexInput;
    pipelineInfo.pInputAssemblyState = &assembly;
    pipelineInfo.pViewportState = &viewportState;
    pipelineInfo.pRasterizationState = &raster;
    pipelineInfo.pMultisampleState = &multisample;
    pipelineInfo.pColorBlendState = &blend;
    pipelineInfo.pDynamicState = &dynamic;
    pipelineInfo.layout = m_pipelineLayout;
    pipelineInfo.renderPass = m_renderPass;
    pipelineInfo.subpass = 0u;

    auto createColorPipeline = [&](bool enabled,
                                   VkBlendFactor srcColor,
                                   VkBlendFactor dstColor,
                                   VkBlendOp colorOp,
                                   VkBlendFactor srcAlpha,
                                   VkBlendFactor dstAlpha,
                                   VkPipeline *out) -> bool
    {
        blendAttachment.blendEnable = enabled ? VK_TRUE : VK_FALSE;
        blendAttachment.srcColorBlendFactor = srcColor;
        blendAttachment.dstColorBlendFactor = dstColor;
        blendAttachment.colorBlendOp = colorOp;
        blendAttachment.srcAlphaBlendFactor = srcAlpha;
        blendAttachment.dstAlphaBlendFactor = dstAlpha;
        blendAttachment.alphaBlendOp = VK_BLEND_OP_ADD;
        return vkCreateGraphicsPipelines(m_device, VK_NULL_HANDLE, 1u, &pipelineInfo, nullptr, out) == VK_SUCCESS;
    };

    // [kimikiss-recomp] PS2 GS ALPHA blend pipelines:
    // - Alpha (0x44): (Cs - Cd)*As + Cd
    // - Under (0x11): (Cd - Cs)*Ad + Cs (front-to-back character compositing on FBP=0x110)
    // - Additive (0x48): (Cs - 0)*As + Cd
    // - AdditiveConst (0x68): (Cs - 0)*FIX + Cd
    // - ConstantAlpha (0x64): (Cs - Cd)*FIX + Cd
    // - Subtractive (0x42): (0 - Cs)*As + Cd
    const bool pipelinesCreated =
        createColorPipeline(false, VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, VK_BLEND_OP_ADD,
                            VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, &m_pipelineOpaque) &&
        createColorPipeline(true, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA, VK_BLEND_OP_ADD,
                            VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, &m_pipelineAlpha) &&
        createColorPipeline(true, VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_DST_ALPHA, VK_BLEND_OP_ADD,
                            VK_BLEND_FACTOR_ONE_MINUS_DST_ALPHA, VK_BLEND_FACTOR_ONE, &m_pipelineUnder) &&
        createColorPipeline(true, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD,
                            VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, &m_pipelineAdditive) &&
        createColorPipeline(true, VK_BLEND_FACTOR_CONSTANT_ALPHA, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_ADD,
                            VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, &m_pipelineAdditiveConst) &&
        createColorPipeline(true, VK_BLEND_FACTOR_CONSTANT_ALPHA, VK_BLEND_FACTOR_ONE_MINUS_CONSTANT_ALPHA, VK_BLEND_OP_ADD,
                            VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, &m_pipelineConstantAlpha) &&
        createColorPipeline(true, VK_BLEND_FACTOR_SRC_ALPHA, VK_BLEND_FACTOR_ONE, VK_BLEND_OP_REVERSE_SUBTRACT,
                            VK_BLEND_FACTOR_ONE, VK_BLEND_FACTOR_ZERO, &m_pipelineSubtractive);

    vkDestroyShaderModule(m_device, fragmentModule, nullptr);
    vkDestroyShaderModule(m_device, vertexModule, nullptr);
    if (!pipelinesCreated)
        return false;

    VkSamplerCreateInfo samplerInfo{};
    samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    samplerInfo.magFilter = VK_FILTER_NEAREST;
    samplerInfo.minFilter = VK_FILTER_NEAREST;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_REPEAT;
    if (vkCreateSampler(m_device, &samplerInfo, nullptr, &m_sampler) != VK_SUCCESS)
        return false;

    std::vector<uint8_t> whitePixels = {255u, 255u, 255u, 255u};
    if (!uploadTexture(m_whiteTexture, whitePixels, 1u, 1u, m_staticDescriptorPool, VK_NULL_HANDLE))
        return false;

    // [kimikiss-recomp] Persistent per-frame transient sprite atlas (1024x1024):
    // snapshots overwritten small sprites/glyphs so UploadImage never forces a
    // mid-frame vkQueueSubmit + vkWaitForFences stall per glyph.
    std::vector<uint8_t> atlasInit(static_cast<size_t>(kAtlasSize) * kAtlasSize * 4u, 0u);
    if (!uploadTexture(m_atlasTexture, atlasInit, kAtlasSize, kAtlasSize, m_staticDescriptorPool, VK_NULL_HANDLE))
        return false;

    if (std::getenv("PS2X_GS_TEST") != nullptr)
    {
        std::vector<uint8_t> checker(64u * 64u * 4u);
        for (uint32_t y = 0; y < 64u; ++y)
        {
            for (uint32_t x = 0; x < 64u; ++x)
            {
                uint8_t *pixel = checker.data() + (static_cast<size_t>(y) * 64u + x) * 4u;
                const bool odd = ((x / 8u) + (y / 8u)) % 2u != 0u;
                pixel[0] = odd ? 255u : 32u;
                pixel[1] = odd ? 255u : 200u;
                pixel[2] = odd ? 0u : 255u;
                pixel[3] = odd ? 255u : 128u;
            }
        }
        if (!uploadTexture(m_testTexture, checker, 64u, 64u, m_staticDescriptorPool, VK_NULL_HANDLE))
            return false;
    }
    return true;
}

bool GSVulkanBackend::createPresentResourcesLocked()
{
    if (m_device == VK_NULL_HANDLE || m_surface == VK_NULL_HANDLE || m_window == nullptr)
        return false;

    VkDescriptorSetLayoutBinding binding{};
    binding.binding = 0u;
    binding.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    binding.descriptorCount = 1u;
    binding.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    VkDescriptorSetLayoutCreateInfo layoutInfo{};
    layoutInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
    layoutInfo.bindingCount = 1u;
    layoutInfo.pBindings = &binding;
    if (vkCreateDescriptorSetLayout(m_device, &layoutInfo, nullptr, &m_presentDescriptorLayout) != VK_SUCCESS)
        return false;

    VkDescriptorPoolSize poolSize{};
    poolSize.type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    poolSize.descriptorCount = 64u;
    VkDescriptorPoolCreateInfo poolInfo{};
    poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
    poolInfo.flags = VK_DESCRIPTOR_POOL_CREATE_FREE_DESCRIPTOR_SET_BIT;
    poolInfo.maxSets = 64u;
    poolInfo.poolSizeCount = 1u;
    poolInfo.pPoolSizes = &poolSize;
    if (vkCreateDescriptorPool(m_device, &poolInfo, nullptr, &m_presentDescriptorPool) != VK_SUCCESS)
        return false;

    VkSamplerCreateInfo samplerInfo{};
    samplerInfo.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO;
    samplerInfo.magFilter = VK_FILTER_LINEAR;
    samplerInfo.minFilter = VK_FILTER_LINEAR;
    samplerInfo.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    samplerInfo.addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    samplerInfo.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    if (vkCreateSampler(m_device, &samplerInfo, nullptr, &m_presentSampler) != VK_SUCCESS)
        return false;

    VkPushConstantRange pushRange{};
    pushRange.stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    pushRange.offset = 0u;
    pushRange.size = sizeof(PresentPushConstants);
    VkPipelineLayoutCreateInfo pipelineLayoutInfo{};
    pipelineLayoutInfo.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
    pipelineLayoutInfo.setLayoutCount = 1u;
    pipelineLayoutInfo.pSetLayouts = &m_presentDescriptorLayout;
    pipelineLayoutInfo.pushConstantRangeCount = 1u;
    pipelineLayoutInfo.pPushConstantRanges = &pushRange;
    if (vkCreatePipelineLayout(m_device, &pipelineLayoutInfo, nullptr, &m_presentPipelineLayout) != VK_SUCCESS)
        return false;

    VkCommandPoolCreateInfo cmdPoolInfo{};
    cmdPoolInfo.sType = VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO;
    cmdPoolInfo.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    cmdPoolInfo.queueFamilyIndex = m_queueFamily;
    if (vkCreateCommandPool(m_device, &cmdPoolInfo, nullptr, &m_presentCommandPool) != VK_SUCCESS)
        return false;

    VkCommandBufferAllocateInfo cmdAlloc{};
    cmdAlloc.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    cmdAlloc.commandPool = m_presentCommandPool;
    cmdAlloc.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    cmdAlloc.commandBufferCount = kMaxFramesInFlight;
    if (vkAllocateCommandBuffers(m_device, &cmdAlloc, m_presentCommands.data()) != VK_SUCCESS)
        return false;

    VkSemaphoreCreateInfo semInfo{};
    semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    VkFenceCreateInfo fenceInfo{};
    fenceInfo.sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;
    fenceInfo.flags = VK_FENCE_CREATE_SIGNALED_BIT;
    for (uint32_t i = 0u; i < kMaxFramesInFlight; ++i)
    {
        if (vkCreateSemaphore(m_device, &semInfo, nullptr, &m_imageAvailableSemaphores[i]) != VK_SUCCESS ||
            vkCreateFence(m_device, &fenceInfo, nullptr, &m_inFlightFences[i]) != VK_SUCCESS)
            return false;
    }

    return createSwapchainLocked();
}

bool GSVulkanBackend::createPresentRenderPassAndPipelineLocked()
{
    if (m_presentPipeline != VK_NULL_HANDLE)
    {
        vkDestroyPipeline(m_device, m_presentPipeline, nullptr);
        m_presentPipeline = VK_NULL_HANDLE;
    }
    if (m_presentRenderPass != VK_NULL_HANDLE)
    {
        vkDestroyRenderPass(m_device, m_presentRenderPass, nullptr);
        m_presentRenderPass = VK_NULL_HANDLE;
    }

    VkAttachmentDescription colorAttachment{};
    colorAttachment.format = m_swapchainFormat;
    colorAttachment.samples = VK_SAMPLE_COUNT_1_BIT;
    colorAttachment.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
    colorAttachment.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
    colorAttachment.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
    colorAttachment.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
    colorAttachment.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    colorAttachment.finalLayout = VK_IMAGE_LAYOUT_PRESENT_SRC_KHR;

    VkAttachmentReference colorRef{};
    colorRef.attachment = 0u;
    colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

    VkSubpassDescription subpass{};
    subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
    subpass.colorAttachmentCount = 1u;
    subpass.pColorAttachments = &colorRef;

    VkSubpassDependency dependency{};
    dependency.srcSubpass = VK_SUBPASS_EXTERNAL;
    dependency.dstSubpass = 0u;
    dependency.srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT;
    dependency.srcAccessMask = 0u;
    dependency.dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;

    VkRenderPassCreateInfo rpInfo{};
    rpInfo.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
    rpInfo.attachmentCount = 1u;
    rpInfo.pAttachments = &colorAttachment;
    rpInfo.subpassCount = 1u;
    rpInfo.pSubpasses = &subpass;
    rpInfo.dependencyCount = 1u;
    rpInfo.pDependencies = &dependency;
    if (vkCreateRenderPass(m_device, &rpInfo, nullptr, &m_presentRenderPass) != VK_SUCCESS)
        return false;

    VkShaderModule vertModule = VK_NULL_HANDLE;
    VkShaderModule fragModule = VK_NULL_HANDLE;
    VkShaderModuleCreateInfo shaderInfo{};
    shaderInfo.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    shaderInfo.codeSize = sizeof(gs_present_vert_spv);
    shaderInfo.pCode = gs_present_vert_spv;
    if (vkCreateShaderModule(m_device, &shaderInfo, nullptr, &vertModule) != VK_SUCCESS)
        return false;
    shaderInfo.codeSize = sizeof(gs_present_frag_spv);
    shaderInfo.pCode = gs_present_frag_spv;
    if (vkCreateShaderModule(m_device, &shaderInfo, nullptr, &fragModule) != VK_SUCCESS)
    {
        vkDestroyShaderModule(m_device, vertModule, nullptr);
        return false;
    }

    VkPipelineShaderStageCreateInfo stages[2]{};
    stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    stages[0].module = vertModule;
    stages[0].pName = "main";
    stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    stages[1].module = fragModule;
    stages[1].pName = "main";

    VkPipelineVertexInputStateCreateInfo vertexInput{};
    vertexInput.sType = VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO;

    VkPipelineInputAssemblyStateCreateInfo assembly{};
    assembly.sType = VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO;
    assembly.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

    VkPipelineViewportStateCreateInfo viewportState{};
    viewportState.sType = VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO;
    viewportState.viewportCount = 1u;
    viewportState.scissorCount = 1u;

    VkPipelineRasterizationStateCreateInfo raster{};
    raster.sType = VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO;
    raster.polygonMode = VK_POLYGON_MODE_FILL;
    raster.cullMode = VK_CULL_MODE_NONE;
    raster.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    raster.lineWidth = 1.0f;

    VkPipelineMultisampleStateCreateInfo multisample{};
    multisample.sType = VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO;
    multisample.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

    VkPipelineColorBlendAttachmentState blendAttachment{};
    blendAttachment.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                                     VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
    blendAttachment.blendEnable = VK_FALSE;

    VkPipelineColorBlendStateCreateInfo blend{};
    blend.sType = VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO;
    blend.attachmentCount = 1u;
    blend.pAttachments = &blendAttachment;

    const VkDynamicState dynamicStates[] = {
        VK_DYNAMIC_STATE_VIEWPORT,
        VK_DYNAMIC_STATE_SCISSOR,
    };
    VkPipelineDynamicStateCreateInfo dynamic{};
    dynamic.sType = VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO;
    dynamic.dynamicStateCount = static_cast<uint32_t>(std::size(dynamicStates));
    dynamic.pDynamicStates = dynamicStates;

    VkGraphicsPipelineCreateInfo pipelineInfo{};
    pipelineInfo.sType = VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO;
    pipelineInfo.stageCount = 2u;
    pipelineInfo.pStages = stages;
    pipelineInfo.pVertexInputState = &vertexInput;
    pipelineInfo.pInputAssemblyState = &assembly;
    pipelineInfo.pViewportState = &viewportState;
    pipelineInfo.pRasterizationState = &raster;
    pipelineInfo.pMultisampleState = &multisample;
    pipelineInfo.pColorBlendState = &blend;
    pipelineInfo.pDynamicState = &dynamic;
    pipelineInfo.layout = m_presentPipelineLayout;
    pipelineInfo.renderPass = m_presentRenderPass;
    pipelineInfo.subpass = 0u;

    const VkResult result = vkCreateGraphicsPipelines(m_device, VK_NULL_HANDLE, 1u, &pipelineInfo, nullptr, &m_presentPipeline);
    vkDestroyShaderModule(m_device, fragModule, nullptr);
    vkDestroyShaderModule(m_device, vertModule, nullptr);
    return result == VK_SUCCESS;
}

bool GSVulkanBackend::createSwapchainLocked()
{
    if (m_device == VK_NULL_HANDLE || m_surface == VK_NULL_HANDLE || m_window == nullptr)
        return false;

    int fbW = 0;
    int fbH = 0;
    glfwGetFramebufferSize(static_cast<GLFWwindow *>(m_window), &fbW, &fbH);
    if (fbW <= 0 || fbH <= 0)
        return false;

    VkSurfaceCapabilitiesKHR caps{};
    if (vkGetPhysicalDeviceSurfaceCapabilitiesKHR(m_physical, m_surface, &caps) != VK_SUCCESS)
        return false;

    uint32_t formatCount = 0u;
    vkGetPhysicalDeviceSurfaceFormatsKHR(m_physical, m_surface, &formatCount, nullptr);
    if (formatCount == 0u)
        return false;
    std::vector<VkSurfaceFormatKHR> formats(formatCount);
    vkGetPhysicalDeviceSurfaceFormatsKHR(m_physical, m_surface, &formatCount, formats.data());

    VkSurfaceFormatKHR chosenFormat = formats[0];
    for (const VkSurfaceFormatKHR &fmt : formats)
    {
        if (fmt.format == VK_FORMAT_B8G8R8A8_UNORM && fmt.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
        {
            chosenFormat = fmt;
            break;
        }
        if (fmt.format == VK_FORMAT_R8G8B8A8_UNORM && fmt.colorSpace == VK_COLOR_SPACE_SRGB_NONLINEAR_KHR)
        {
            chosenFormat = fmt;
        }
    }

    uint32_t modeCount = 0u;
    vkGetPhysicalDeviceSurfacePresentModesKHR(m_physical, m_surface, &modeCount, nullptr);
    std::vector<VkPresentModeKHR> modes(modeCount);
    if (modeCount > 0u)
        vkGetPhysicalDeviceSurfacePresentModesKHR(m_physical, m_surface, &modeCount, modes.data());

    VkPresentModeKHR chosenMode = VK_PRESENT_MODE_FIFO_KHR;
    if (!m_presentOptions.vsync)
    {
        for (VkPresentModeKHR mode : modes)
        {
            if (mode == VK_PRESENT_MODE_IMMEDIATE_KHR)
            {
                chosenMode = mode;
                break;
            }
            if (mode == VK_PRESENT_MODE_MAILBOX_KHR)
            {
                chosenMode = mode;
            }
        }
    }

    VkExtent2D extent{};
    if (caps.currentExtent.width != std::numeric_limits<uint32_t>::max())
    {
        extent = caps.currentExtent;
    }
    else
    {
        extent.width = std::clamp<uint32_t>(static_cast<uint32_t>(fbW), caps.minImageExtent.width, caps.maxImageExtent.width);
        extent.height = std::clamp<uint32_t>(static_cast<uint32_t>(fbH), caps.minImageExtent.height, caps.maxImageExtent.height);
    }
    if (extent.width == 0u || extent.height == 0u)
        return false;

    uint32_t minImageCount = std::max<uint32_t>(2u, caps.minImageCount);
    uint32_t desiredImages = minImageCount + 1u;
    if (caps.maxImageCount > 0u && desiredImages > caps.maxImageCount)
        desiredImages = caps.maxImageCount;

    const bool wantPresentDump = std::getenv("PS2X_DUMP_PRESENT") != nullptr;
    m_swapchainSupportsTransferSrc =
        wantPresentDump && ((caps.supportedUsageFlags & VK_IMAGE_USAGE_TRANSFER_SRC_BIT) != 0u);

    VkSwapchainCreateInfoKHR scInfo{};
    scInfo.sType = VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR;
    scInfo.surface = m_surface;
    scInfo.minImageCount = desiredImages;
    scInfo.imageFormat = chosenFormat.format;
    scInfo.imageColorSpace = chosenFormat.colorSpace;
    scInfo.imageExtent = extent;
    scInfo.imageArrayLayers = 1u;
    scInfo.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT |
                        (m_swapchainSupportsTransferSrc ? VK_IMAGE_USAGE_TRANSFER_SRC_BIT : 0u);
    scInfo.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    scInfo.preTransform = caps.currentTransform;
    scInfo.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    scInfo.presentMode = chosenMode;
    scInfo.clipped = VK_TRUE;
    scInfo.oldSwapchain = VK_NULL_HANDLE;

    if (vkCreateSwapchainKHR(m_device, &scInfo, nullptr, &m_swapchain) != VK_SUCCESS)
        return false;

    const bool formatChanged = (m_swapchainFormat != chosenFormat.format);
    m_swapchainFormat = chosenFormat.format;
    m_swapchainExtent = extent;
    m_swapchainMinImageCount = minImageCount;
    m_swapchainVsync = m_presentOptions.vsync;
    m_swapchainNeedsRecreate = false;

    if (m_presentRenderPass == VK_NULL_HANDLE || m_presentPipeline == VK_NULL_HANDLE || formatChanged)
    {
        if (!createPresentRenderPassAndPipelineLocked())
            return false;
    }

    uint32_t imageCount = 0u;
    vkGetSwapchainImagesKHR(m_device, m_swapchain, &imageCount, nullptr);
    m_swapchainImages.resize(imageCount);
    vkGetSwapchainImagesKHR(m_device, m_swapchain, &imageCount, m_swapchainImages.data());

    m_swapchainImageViews.resize(imageCount, VK_NULL_HANDLE);
    m_swapchainFramebuffers.resize(imageCount, VK_NULL_HANDLE);
    m_renderFinishedSemaphores.resize(imageCount, VK_NULL_HANDLE);
    m_imagesInFlight.assign(imageCount, VK_NULL_HANDLE);

    VkSemaphoreCreateInfo semInfo{};
    semInfo.sType = VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;
    for (uint32_t i = 0u; i < imageCount; ++i)
    {
        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.image = m_swapchainImages[i];
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = m_swapchainFormat;
        viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        if (vkCreateImageView(m_device, &viewInfo, nullptr, &m_swapchainImageViews[i]) != VK_SUCCESS)
            return false;

        VkFramebufferCreateInfo fbInfo{};
        fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbInfo.renderPass = m_presentRenderPass;
        fbInfo.attachmentCount = 1u;
        fbInfo.pAttachments = &m_swapchainImageViews[i];
        fbInfo.width = m_swapchainExtent.width;
        fbInfo.height = m_swapchainExtent.height;
        fbInfo.layers = 1u;
        if (vkCreateFramebuffer(m_device, &fbInfo, nullptr, &m_swapchainFramebuffers[i]) != VK_SUCCESS)
            return false;

        if (vkCreateSemaphore(m_device, &semInfo, nullptr, &m_renderFinishedSemaphores[i]) != VK_SUCCESS)
            return false;
    }

    return true;
}

void GSVulkanBackend::destroySwapchainLocked()
{
    if (m_device == VK_NULL_HANDLE)
        return;

    for (VkSemaphore sem : m_renderFinishedSemaphores)
    {
        if (sem != VK_NULL_HANDLE)
            vkDestroySemaphore(m_device, sem, nullptr);
    }
    m_renderFinishedSemaphores.clear();
    m_imagesInFlight.clear();

    for (VkFramebuffer fb : m_swapchainFramebuffers)
    {
        if (fb != VK_NULL_HANDLE)
            vkDestroyFramebuffer(m_device, fb, nullptr);
    }
    m_swapchainFramebuffers.clear();

    for (VkImageView view : m_swapchainImageViews)
    {
        if (view != VK_NULL_HANDLE)
            vkDestroyImageView(m_device, view, nullptr);
    }
    m_swapchainImageViews.clear();
    m_swapchainImages.clear();

    if (m_swapchain != VK_NULL_HANDLE)
    {
        vkDestroySwapchainKHR(m_device, m_swapchain, nullptr);
        m_swapchain = VK_NULL_HANDLE;
    }
    m_swapchainExtent = {};
}

void GSVulkanBackend::destroyPresentResourcesLocked()
{
    if (m_device == VK_NULL_HANDLE)
        return;

    destroyAnime4KResourcesLocked();
    destroySwapchainLocked();

    for (auto &[fbp, target] : m_targets)
    {
        (void)fbp;
        target.presentDescriptor = VK_NULL_HANDLE;
    }

    for (uint32_t i = 0u; i < kMaxFramesInFlight; ++i)
    {
        if (m_imageAvailableSemaphores[i] != VK_NULL_HANDLE)
        {
            vkDestroySemaphore(m_device, m_imageAvailableSemaphores[i], nullptr);
            m_imageAvailableSemaphores[i] = VK_NULL_HANDLE;
        }
        if (m_inFlightFences[i] != VK_NULL_HANDLE)
        {
            vkDestroyFence(m_device, m_inFlightFences[i], nullptr);
            m_inFlightFences[i] = VK_NULL_HANDLE;
        }
    }
    if (m_presentCommandPool != VK_NULL_HANDLE)
    {
        vkDestroyCommandPool(m_device, m_presentCommandPool, nullptr);
        m_presentCommandPool = VK_NULL_HANDLE;
    }
    m_presentCommands.fill(VK_NULL_HANDLE);
    if (m_presentPipeline != VK_NULL_HANDLE)
    {
        vkDestroyPipeline(m_device, m_presentPipeline, nullptr);
        m_presentPipeline = VK_NULL_HANDLE;
    }
    if (m_presentPipelineLayout != VK_NULL_HANDLE)
    {
        vkDestroyPipelineLayout(m_device, m_presentPipelineLayout, nullptr);
        m_presentPipelineLayout = VK_NULL_HANDLE;
    }
    if (m_presentRenderPass != VK_NULL_HANDLE)
    {
        vkDestroyRenderPass(m_device, m_presentRenderPass, nullptr);
        m_presentRenderPass = VK_NULL_HANDLE;
    }
    if (m_presentSampler != VK_NULL_HANDLE)
    {
        vkDestroySampler(m_device, m_presentSampler, nullptr);
        m_presentSampler = VK_NULL_HANDLE;
    }
    if (m_presentDescriptorPool != VK_NULL_HANDLE)
    {
        vkDestroyDescriptorPool(m_device, m_presentDescriptorPool, nullptr);
        m_presentDescriptorPool = VK_NULL_HANDLE;
    }
    if (m_presentDescriptorLayout != VK_NULL_HANDLE)
    {
        vkDestroyDescriptorSetLayout(m_device, m_presentDescriptorLayout, nullptr);
        m_presentDescriptorLayout = VK_NULL_HANDLE;
    }
    m_swapchainFormat = VK_FORMAT_UNDEFINED;
    m_swapchainReady = false;
}

bool GSVulkanBackend::createAnime4KSurfaceLocked(Anime4KSurface &surf, uint32_t width, uint32_t height,
                                                 VkFormat format, VkRenderPass renderPass)
{
    VkImageCreateInfo imageInfo{};
    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = format;
    imageInfo.extent = {width, height, 1u};
    imageInfo.mipLevels = 1u;
    imageInfo.arrayLayers = 1u;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(m_device, &imageInfo, nullptr, &surf.image) != VK_SUCCESS)
        return false;

    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(m_device, surf.image, &req);
    const uint32_t memType = findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (memType == UINT32_MAX)
        return false;

    VkMemoryAllocateInfo allocInfo{};
    allocInfo.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocInfo.allocationSize = req.size;
    allocInfo.memoryTypeIndex = memType;
    if (vkAllocateMemory(m_device, &allocInfo, nullptr, &surf.memory) != VK_SUCCESS)
        return false;
    if (vkBindImageMemory(m_device, surf.image, surf.memory, 0u) != VK_SUCCESS)
        return false;

    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = surf.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = format;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    if (vkCreateImageView(m_device, &viewInfo, nullptr, &surf.view) != VK_SUCCESS)
        return false;

    VkFramebufferCreateInfo fbInfo{};
    fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    fbInfo.renderPass = renderPass;
    fbInfo.attachmentCount = 1u;
    fbInfo.pAttachments = &surf.view;
    fbInfo.width = width;
    fbInfo.height = height;
    fbInfo.layers = 1u;
    if (vkCreateFramebuffer(m_device, &fbInfo, nullptr, &surf.framebuffer) != VK_SUCCESS)
        return false;

    surf.width = width;
    surf.height = height;
    return true;
}

void GSVulkanBackend::destroyAnime4KSurfaceLocked(Anime4KSurface &surf)
{
    if (m_device == VK_NULL_HANDLE)
        return;
    if (surf.framebuffer != VK_NULL_HANDLE)
        vkDestroyFramebuffer(m_device, surf.framebuffer, nullptr);
    if (surf.view != VK_NULL_HANDLE)
        vkDestroyImageView(m_device, surf.view, nullptr);
    if (surf.image != VK_NULL_HANDLE)
        vkDestroyImage(m_device, surf.image, nullptr);
    if (surf.memory != VK_NULL_HANDLE)
        vkFreeMemory(m_device, surf.memory, nullptr);
    surf = {};
}

void GSVulkanBackend::destroyAnime4KResourcesLocked()
{
    if (m_device == VK_NULL_HANDLE)
        return;

    for (Anime4KSurface &surf : m_anime4kScratch)
        destroyAnime4KSurfaceLocked(surf);
    destroyAnime4KSurfaceLocked(m_anime4kCharOut);
    destroyAnime4KSurfaceLocked(m_anime4kFullOut);

    if (m_anime4kPrepPipeline != VK_NULL_HANDLE)
    {
        vkDestroyPipeline(m_device, m_anime4kPrepPipeline, nullptr);
        m_anime4kPrepPipeline = VK_NULL_HANDLE;
    }
    for (VkPipeline &p : m_anime4kCnnPipelines)
    {
        if (p != VK_NULL_HANDLE)
        {
            vkDestroyPipeline(m_device, p, nullptr);
            p = VK_NULL_HANDLE;
        }
    }
    if (m_anime4kD2sPipeline != VK_NULL_HANDLE)
    {
        vkDestroyPipeline(m_device, m_anime4kD2sPipeline, nullptr);
        m_anime4kD2sPipeline = VK_NULL_HANDLE;
    }
    if (m_anime4kPrepPipelineLayout != VK_NULL_HANDLE)
    {
        vkDestroyPipelineLayout(m_device, m_anime4kPrepPipelineLayout, nullptr);
        m_anime4kPrepPipelineLayout = VK_NULL_HANDLE;
    }
    if (m_anime4kCnnPipelineLayout != VK_NULL_HANDLE)
    {
        vkDestroyPipelineLayout(m_device, m_anime4kCnnPipelineLayout, nullptr);
        m_anime4kCnnPipelineLayout = VK_NULL_HANDLE;
    }
    if (m_anime4kD2sPipelineLayout != VK_NULL_HANDLE)
    {
        vkDestroyPipelineLayout(m_device, m_anime4kD2sPipelineLayout, nullptr);
        m_anime4kD2sPipelineLayout = VK_NULL_HANDLE;
    }
    if (m_anime4kCnnLayout != VK_NULL_HANDLE)
    {
        vkDestroyDescriptorSetLayout(m_device, m_anime4kCnnLayout, nullptr);
        m_anime4kCnnLayout = VK_NULL_HANDLE;
    }
    if (m_anime4kD2sLayout != VK_NULL_HANDLE)
    {
        vkDestroyDescriptorSetLayout(m_device, m_anime4kD2sLayout, nullptr);
        m_anime4kD2sLayout = VK_NULL_HANDLE;
    }
    if (m_anime4kDescriptorPool != VK_NULL_HANDLE)
    {
        vkDestroyDescriptorPool(m_device, m_anime4kDescriptorPool, nullptr);
        m_anime4kDescriptorPool = VK_NULL_HANDLE;
    }
    if (m_anime4kRenderPassF16 != VK_NULL_HANDLE)
    {
        vkDestroyRenderPass(m_device, m_anime4kRenderPassF16, nullptr);
        m_anime4kRenderPassF16 = VK_NULL_HANDLE;
    }
    if (m_anime4kRenderPassU8 != VK_NULL_HANDLE)
    {
        vkDestroyRenderPass(m_device, m_anime4kRenderPassU8, nullptr);
        m_anime4kRenderPassU8 = VK_NULL_HANDLE;
    }
    m_anime4kCnnSets.fill(VK_NULL_HANDLE);
    m_anime4kD2sSet = VK_NULL_HANDLE;
    m_anime4kCharDrawDescriptor = VK_NULL_HANDLE;
    m_anime4kFullPresentDescriptor = VK_NULL_HANDLE;
    m_anime4kCharFbp = UINT32_MAX;
    m_anime4kCharValid = false;
    m_anime4kInitialized = false;
    m_anime4kReady = false;
}

bool GSVulkanBackend::ensureAnime4KResourcesLocked()
{
    if (m_anime4kInitialized)
        return m_anime4kReady;
    m_anime4kInitialized = true;
    m_anime4kReady = false;

    if (m_device == VK_NULL_HANDLE ||
        m_presentDescriptorLayout == VK_NULL_HANDLE ||
        m_presentSampler == VK_NULL_HANDLE ||
        m_descriptorLayout == VK_NULL_HANDLE ||
        m_sampler == VK_NULL_HANDLE ||
        m_uniformBuffer == VK_NULL_HANDLE)
    {
        return false;
    }

    auto createSimpleRenderPass = [&](VkFormat format, VkAttachmentLoadOp loadOp, VkRenderPass &outPass) -> bool
    {
        VkAttachmentDescription color{};
        color.format = format;
        color.samples = VK_SAMPLE_COUNT_1_BIT;
        color.loadOp = loadOp;
        color.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        color.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        color.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        color.initialLayout = VK_IMAGE_LAYOUT_GENERAL;
        color.finalLayout = VK_IMAGE_LAYOUT_GENERAL;

        VkAttachmentReference colorRef{};
        colorRef.attachment = 0u;
        colorRef.layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;

        VkSubpassDescription subpass{};
        subpass.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        subpass.colorAttachmentCount = 1u;
        subpass.pColorAttachments = &colorRef;

        VkRenderPassCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO;
        info.attachmentCount = 1u;
        info.pAttachments = &color;
        info.subpassCount = 1u;
        info.pSubpasses = &subpass;
        return vkCreateRenderPass(m_device, &info, nullptr, &outPass) == VK_SUCCESS;
    };

    if (!createSimpleRenderPass(VK_FORMAT_R16G16B16A16_SFLOAT, VK_ATTACHMENT_LOAD_OP_DONT_CARE, m_anime4kRenderPassF16) ||
        !createSimpleRenderPass(VK_FORMAT_R8G8B8A8_UNORM, VK_ATTACHMENT_LOAD_OP_CLEAR, m_anime4kRenderPassU8))
    {
        destroyAnime4KResourcesLocked();
        m_anime4kInitialized = true;
        return false;
    }

    for (Anime4KSurface &surf : m_anime4kScratch)
    {
        if (!createAnime4KSurfaceLocked(surf, kAnime4KScratchWidth, kAnime4KScratchHeight,
                                        VK_FORMAT_R16G16B16A16_SFLOAT, m_anime4kRenderPassF16))
        {
            destroyAnime4KResourcesLocked();
            m_anime4kInitialized = true;
            return false;
        }
    }
    if (!createAnime4KSurfaceLocked(m_anime4kCharOut, kTargetWidth * 2u, kTargetHeight * 2u,
                                    VK_FORMAT_R8G8B8A8_UNORM, m_anime4kRenderPassU8) ||
        !createAnime4KSurfaceLocked(m_anime4kFullOut, kAnime4KFullOutWidth, kAnime4KFullOutHeight,
                                    VK_FORMAT_R8G8B8A8_UNORM, m_anime4kRenderPassU8))
    {
        destroyAnime4KResourcesLocked();
        m_anime4kInitialized = true;
        return false;
    }

    // Transition all newly created Anime4K images into GENERAL layout once.
    waitForFenceLocked();
    oneTimeCommand([&](VkCommandBuffer initCmd)
    {
        std::array<VkImageMemoryBarrier, 11> barriers{};
        for (size_t i = 0u; i < m_anime4kScratch.size(); ++i)
        {
            barriers[i] = imageBarrier(m_anime4kScratch[i].image,
                                       VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                                       0u, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT);
        }
        barriers[9] = imageBarrier(m_anime4kCharOut.image,
                                   VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                                   0u, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT);
        barriers[10] = imageBarrier(m_anime4kFullOut.image,
                                    VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                                    0u, VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT);
        vkCmdPipelineBarrier(initCmd,
                             VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0u, 0u, nullptr, 0u, nullptr,
                             static_cast<uint32_t>(barriers.size()), barriers.data());
    });

    // Descriptor set layouts & pool
    {
        std::array<VkDescriptorSetLayoutBinding, 7> cnnBindings{};
        for (uint32_t i = 0u; i < 7u; ++i)
        {
            cnnBindings[i].binding = i;
            cnnBindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            cnnBindings[i].descriptorCount = 1u;
            cnnBindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        }
        VkDescriptorSetLayoutCreateInfo cnnInfo{};
        cnnInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        cnnInfo.bindingCount = static_cast<uint32_t>(cnnBindings.size());
        cnnInfo.pBindings = cnnBindings.data();
        if (vkCreateDescriptorSetLayout(m_device, &cnnInfo, nullptr, &m_anime4kCnnLayout) != VK_SUCCESS)
        {
            destroyAnime4KResourcesLocked();
            m_anime4kInitialized = true;
            return false;
        }

        std::array<VkDescriptorSetLayoutBinding, 2> d2sBindings{};
        for (uint32_t i = 0u; i < 2u; ++i)
        {
            d2sBindings[i].binding = i;
            d2sBindings[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            d2sBindings[i].descriptorCount = 1u;
            d2sBindings[i].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
        }
        VkDescriptorSetLayoutCreateInfo d2sInfo{};
        d2sInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO;
        d2sInfo.bindingCount = static_cast<uint32_t>(d2sBindings.size());
        d2sInfo.pBindings = d2sBindings.data();
        if (vkCreateDescriptorSetLayout(m_device, &d2sInfo, nullptr, &m_anime4kD2sLayout) != VK_SUCCESS)
        {
            destroyAnime4KResourcesLocked();
            m_anime4kInitialized = true;
            return false;
        }

        VkDescriptorPoolSize poolSizes[2]{};
        poolSizes[0].type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        poolSizes[0].descriptorCount = 96u;
        poolSizes[1].type = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
        poolSizes[1].descriptorCount = 4u;

        VkDescriptorPoolCreateInfo poolInfo{};
        poolInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO;
        poolInfo.maxSets = 16u;
        poolInfo.poolSizeCount = 2u;
        poolInfo.pPoolSizes = poolSizes;
        if (vkCreateDescriptorPool(m_device, &poolInfo, nullptr, &m_anime4kDescriptorPool) != VK_SUCCESS)
        {
            destroyAnime4KResourcesLocked();
            m_anime4kInitialized = true;
            return false;
        }
    }

    // Allocate & populate descriptor sets
    {
        std::array<VkDescriptorSetLayout, 8> cnnLayouts{};
        cnnLayouts.fill(m_anime4kCnnLayout);
        VkDescriptorSetAllocateInfo allocCnn{};
        allocCnn.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocCnn.descriptorPool = m_anime4kDescriptorPool;
        allocCnn.descriptorSetCount = 8u;
        allocCnn.pSetLayouts = cnnLayouts.data();
        if (vkAllocateDescriptorSets(m_device, &allocCnn, m_anime4kCnnSets.data()) != VK_SUCCESS)
        {
            destroyAnime4KResourcesLocked();
            m_anime4kInitialized = true;
            return false;
        }

        for (uint32_t pass = 0u; pass < 8u; ++pass)
        {
            std::array<VkDescriptorImageInfo, 7> imgInfos{};
            std::array<VkWriteDescriptorSet, 7> writes{};
            for (uint32_t b = 0u; b < 7u; ++b)
            {
                const uint32_t srcIdx = (pass < 7u) ? pass : (b + 1u);
                imgInfos[b].sampler = m_sampler;
                imgInfos[b].imageView = m_anime4kScratch[srcIdx].view;
                imgInfos[b].imageLayout = VK_IMAGE_LAYOUT_GENERAL;
                writes[b].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[b].dstSet = m_anime4kCnnSets[pass];
                writes[b].dstBinding = b;
                writes[b].descriptorCount = 1u;
                writes[b].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[b].pImageInfo = &imgInfos[b];
            }
            vkUpdateDescriptorSets(m_device, static_cast<uint32_t>(writes.size()), writes.data(), 0u, nullptr);
        }

        auto allocSingle = [&](VkDescriptorSetLayout layout, VkDescriptorSet &outSet) -> bool
        {
            VkDescriptorSetAllocateInfo a{};
            a.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
            a.descriptorPool = m_anime4kDescriptorPool;
            a.descriptorSetCount = 1u;
            a.pSetLayouts = &layout;
            return vkAllocateDescriptorSets(m_device, &a, &outSet) == VK_SUCCESS;
        };

        if (!allocSingle(m_anime4kD2sLayout, m_anime4kD2sSet) ||
            !allocSingle(m_descriptorLayout, m_anime4kCharDrawDescriptor) ||
            !allocSingle(m_presentDescriptorLayout, m_anime4kFullPresentDescriptor))
        {
            destroyAnime4KResourcesLocked();
            m_anime4kInitialized = true;
            return false;
        }

        // D2S descriptor set: binding 0 = prep (LINEAR), binding 1 = convLast (NEAREST)
        {
            VkDescriptorImageInfo imgs[2]{};
            imgs[0] = {m_presentSampler, m_anime4kScratch[0].view, VK_IMAGE_LAYOUT_GENERAL};
            imgs[1] = {m_sampler, m_anime4kScratch[8].view, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet writes[2]{};
            for (uint32_t i = 0u; i < 2u; ++i)
            {
                writes[i].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
                writes[i].dstSet = m_anime4kD2sSet;
                writes[i].dstBinding = i;
                writes[i].descriptorCount = 1u;
                writes[i].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
                writes[i].pImageInfo = &imgs[i];
            }
            vkUpdateDescriptorSets(m_device, 2u, writes, 0u, nullptr);
        }

        // Character draw descriptor (matches gs2d layout: binding 0 = dynamic UBO, binding 1 = charOut)
        {
            VkDescriptorBufferInfo bufInfo{m_uniformBuffer, 0u, sizeof(Uniforms)};
            VkDescriptorImageInfo imgInfo{m_sampler, m_anime4kCharOut.view, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet writes[2]{};
            writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[0].dstSet = m_anime4kCharDrawDescriptor;
            writes[0].dstBinding = 0u;
            writes[0].descriptorCount = 1u;
            writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
            writes[0].pBufferInfo = &bufInfo;
            writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            writes[1].dstSet = m_anime4kCharDrawDescriptor;
            writes[1].dstBinding = 1u;
            writes[1].descriptorCount = 1u;
            writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            writes[1].pImageInfo = &imgInfo;
            vkUpdateDescriptorSets(m_device, 2u, writes, 0u, nullptr);
        }

        // Full-frame present descriptor (matches gs_present layout: binding 0 = fullOut)
        {
            VkDescriptorImageInfo imgInfo{m_presentSampler, m_anime4kFullOut.view, VK_IMAGE_LAYOUT_GENERAL};
            VkWriteDescriptorSet write{};
            write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
            write.dstSet = m_anime4kFullPresentDescriptor;
            write.dstBinding = 0u;
            write.descriptorCount = 1u;
            write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
            write.pImageInfo = &imgInfo;
            vkUpdateDescriptorSets(m_device, 1u, &write, 0u, nullptr);
        }
    }

    // Pipeline layouts & graphics pipelines
    auto createPipeLayout = [&](VkDescriptorSetLayout setLayout, uint32_t pcSize, VkPipelineLayout &outLayout) -> bool
    {
        VkPushConstantRange pcRange{VK_SHADER_STAGE_FRAGMENT_BIT, 0u, pcSize};
        VkPipelineLayoutCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO;
        info.setLayoutCount = 1u;
        info.pSetLayouts = &setLayout;
        info.pushConstantRangeCount = 1u;
        info.pPushConstantRanges = &pcRange;
        return vkCreatePipelineLayout(m_device, &info, nullptr, &outLayout) == VK_SUCCESS;
    };

    if (!createPipeLayout(m_presentDescriptorLayout, 48u, m_anime4kPrepPipelineLayout) ||
        !createPipeLayout(m_anime4kCnnLayout, 8u, m_anime4kCnnPipelineLayout) ||
        !createPipeLayout(m_anime4kD2sLayout, 32u, m_anime4kD2sPipelineLayout))
    {
        destroyAnime4KResourcesLocked();
        m_anime4kInitialized = true;
        return false;
    }

    auto createShaderModule = [&](const uint32_t *code, size_t sizeBytes) -> VkShaderModule
    {
        VkShaderModuleCreateInfo info{};
        info.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
        info.codeSize = sizeBytes;
        info.pCode = code;
        VkShaderModule mod = VK_NULL_HANDLE;
        if (vkCreateShaderModule(m_device, &info, nullptr, &mod) != VK_SUCCESS)
            return VK_NULL_HANDLE;
        return mod;
    };

    VkShaderModule vertMod = createShaderModule(gs_present_vert_spv, sizeof(gs_present_vert_spv));
    VkShaderModule prepMod = createShaderModule(anime4k_prep_frag_spv, sizeof(anime4k_prep_frag_spv));
    VkShaderModule cnnMod = createShaderModule(anime4k_cnn_frag_spv, sizeof(anime4k_cnn_frag_spv));
    VkShaderModule d2sMod = createShaderModule(anime4k_d2s_frag_spv, sizeof(anime4k_d2s_frag_spv));
    if (vertMod == VK_NULL_HANDLE || prepMod == VK_NULL_HANDLE ||
        cnnMod == VK_NULL_HANDLE || d2sMod == VK_NULL_HANDLE)
    {
        if (vertMod) vkDestroyShaderModule(m_device, vertMod, nullptr);
        if (prepMod) vkDestroyShaderModule(m_device, prepMod, nullptr);
        if (cnnMod) vkDestroyShaderModule(m_device, cnnMod, nullptr);
        if (d2sMod) vkDestroyShaderModule(m_device, d2sMod, nullptr);
        destroyAnime4KResourcesLocked();
        m_anime4kInitialized = true;
        return false;
    }

    auto createFullscreenPipeline = [&](VkShaderModule fragMod,
                                        VkPipelineLayout layout,
                                        VkRenderPass renderPass,
                                        const VkSpecializationInfo *specInfo,
                                        VkPipeline &outPipe) -> bool
    {
        VkPipelineShaderStageCreateInfo stages[2]{};
        stages[0].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = vertMod;
        stages[0].pName = "main";
        stages[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = fragMod;
        stages[1].pName = "main";
        stages[1].pSpecializationInfo = specInfo;

        VkPipelineVertexInputStateCreateInfo vi{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;

        VkPipelineViewportStateCreateInfo vp{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vp.viewportCount = 1u;
        vp.scissorCount = 1u;

        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_CLOCKWISE;
        rs.lineWidth = 1.0f;

        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;

        VkPipelineColorBlendAttachmentState cbAtt{};
        cbAtt.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT |
                               VK_COLOR_COMPONENT_B_BIT | VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1u;
        cb.pAttachments = &cbAtt;

        const VkDynamicState dynStates[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo dyn{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        dyn.dynamicStateCount = 2u;
        dyn.pDynamicStates = dynStates;

        VkGraphicsPipelineCreateInfo pipeInfo{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        pipeInfo.stageCount = 2u;
        pipeInfo.pStages = stages;
        pipeInfo.pVertexInputState = &vi;
        pipeInfo.pInputAssemblyState = &ia;
        pipeInfo.pViewportState = &vp;
        pipeInfo.pRasterizationState = &rs;
        pipeInfo.pMultisampleState = &ms;
        pipeInfo.pColorBlendState = &cb;
        pipeInfo.pDynamicState = &dyn;
        pipeInfo.layout = layout;
        pipeInfo.renderPass = renderPass;
        return vkCreateGraphicsPipelines(m_device, VK_NULL_HANDLE, 1u, &pipeInfo, nullptr, &outPipe) == VK_SUCCESS;
    };

    bool ok = createFullscreenPipeline(prepMod, m_anime4kPrepPipelineLayout, m_anime4kRenderPassF16, nullptr, m_anime4kPrepPipeline) &&
              createFullscreenPipeline(d2sMod, m_anime4kD2sPipelineLayout, m_anime4kRenderPassU8, nullptr, m_anime4kD2sPipeline);
    for (int32_t pass = 0; ok && pass < 8; ++pass)
    {
        VkSpecializationMapEntry mapEntry{0u, 0u, sizeof(int32_t)};
        VkSpecializationInfo specInfo{1u, &mapEntry, sizeof(int32_t), &pass};
        ok = createFullscreenPipeline(cnnMod, m_anime4kCnnPipelineLayout, m_anime4kRenderPassF16,
                                      &specInfo, m_anime4kCnnPipelines[static_cast<size_t>(pass)]);
    }

    vkDestroyShaderModule(m_device, vertMod, nullptr);
    vkDestroyShaderModule(m_device, prepMod, nullptr);
    vkDestroyShaderModule(m_device, cnnMod, nullptr);
    vkDestroyShaderModule(m_device, d2sMod, nullptr);

    if (!ok)
    {
        destroyAnime4KResourcesLocked();
        m_anime4kInitialized = true;
        return false;
    }

    m_anime4kReady = true;
    std::fprintf(stderr, "[gs-vulkan] Anime4K v3.2/v4 Upscale-CNN-x2 (M) ready\n");
    return true;
}

void GSVulkanBackend::recordAnime4KPassLocked(VkCommandBuffer cmd,
                                              const GpuTarget &sourceTarget,
                                              bool isCharMode,
                                              float srcOriginX,
                                              float srcOriginY,
                                              float srcWidth,
                                              float srcHeight,
                                              uint32_t activeW,
                                              uint32_t activeH)
{
    activeW = std::clamp<uint32_t>(activeW, 1u, kAnime4KScratchWidth);
    activeH = std::clamp<uint32_t>(activeH, 1u, kAnime4KScratchHeight);

    const VkViewport vp1x{0.0f, 0.0f, static_cast<float>(activeW), static_cast<float>(activeH), 0.0f, 1.0f};
    const VkRect2D sc1x{{0, 0}, {activeW, activeH}};

    auto barrierWriteToRead = [&](VkImage img)
    {
        const VkImageMemoryBarrier b = imageBarrier(
            img, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0u, 0u, nullptr, 0u, nullptr, 1u, &b);
    };

    // Guard against previous frame's shader reads before overwriting shared scratch pyramid.
    {
        std::array<VkImageMemoryBarrier, 9> preBarriers{};
        for (size_t i = 0u; i < m_anime4kScratch.size(); ++i)
        {
            preBarriers[i] = imageBarrier(m_anime4kScratch[i].image,
                                          VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                                          VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                                          VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        }
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             0u, 0u, nullptr, 0u, nullptr,
                             static_cast<uint32_t>(preBarriers.size()), preBarriers.data());
    }

    // Pass Prep: resample source target region onto exact 1x logical grid (+ alpha bleed for characters)
    {
        struct PrepPC
        {
            float srcOriginX, srcOriginY;
            float srcStepX, srcStepY;
            float invSrcW, invSrcH;
            float srcMinX, srcMinY;
            float srcMaxX, srcMaxY;
            int32_t alphaBleed;
            int32_t pad0;
        } pc{};
        pc.srcOriginX = srcOriginX;
        pc.srcOriginY = srcOriginY;
        pc.srcStepX = srcWidth / static_cast<float>(activeW);
        pc.srcStepY = srcHeight / static_cast<float>(activeH);
        pc.invSrcW = 1.0f / static_cast<float>(targetPixelWidth());
        pc.invSrcH = 1.0f / static_cast<float>(targetPixelHeight());
        pc.srcMinX = srcOriginX + 0.5f;
        pc.srcMinY = srcOriginY + 0.5f;
        pc.srcMaxX = std::max(pc.srcMinX, srcOriginX + srcWidth - 0.5f);
        pc.srcMaxY = std::max(pc.srcMinY, srcOriginY + srcHeight - 0.5f);
        pc.alphaBleed = isCharMode ? 1 : 0;

        VkRenderPassBeginInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rp.renderPass = m_anime4kRenderPassF16;
        rp.framebuffer = m_anime4kScratch[0].framebuffer;
        rp.renderArea = sc1x;
        vkCmdBeginRenderPass(cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_anime4kPrepPipeline);
        vkCmdSetViewport(cmd, 0u, 1u, &vp1x);
        vkCmdSetScissor(cmd, 0u, 1u, &sc1x);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_anime4kPrepPipelineLayout,
                                0u, 1u, &sourceTarget.presentDescriptor, 0u, nullptr);
        vkCmdPushConstants(cmd, m_anime4kPrepPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
                           0u, sizeof(pc), &pc);
        vkCmdDraw(cmd, 3u, 1u, 0u, 0u);
        vkCmdEndRenderPass(cmd);
        barrierWriteToRead(m_anime4kScratch[0].image);
    }

    // Passes 0..7: Anime4K_Upscale_CNN_x2_M (conv0..conv6 + dense skip-connection conv_last)
    const int32_t maxCoord[2] = {static_cast<int32_t>(activeW - 1u), static_cast<int32_t>(activeH - 1u)};
    for (uint32_t pass = 0u; pass < 8u; ++pass)
    {
        Anime4KSurface &dst = m_anime4kScratch[pass + 1u];
        VkRenderPassBeginInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rp.renderPass = m_anime4kRenderPassF16;
        rp.framebuffer = dst.framebuffer;
        rp.renderArea = sc1x;
        vkCmdBeginRenderPass(cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_anime4kCnnPipelines[pass]);
        vkCmdSetViewport(cmd, 0u, 1u, &vp1x);
        vkCmdSetScissor(cmd, 0u, 1u, &sc1x);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_anime4kCnnPipelineLayout,
                                0u, 1u, &m_anime4kCnnSets[pass], 0u, nullptr);
        vkCmdPushConstants(cmd, m_anime4kCnnPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
                           0u, sizeof(maxCoord), maxCoord);
        vkCmdDraw(cmd, 3u, 1u, 0u, 0u);
        vkCmdEndRenderPass(cmd);
        barrierWriteToRead(dst.image);
    }

    // Pass D2S: 2x depth-to-space residual combine into charOut (2048x2048) or fullOut (1280x896)
    {
        Anime4KSurface &outSurf = isCharMode ? m_anime4kCharOut : m_anime4kFullOut;
        const VkImageMemoryBarrier outPre = imageBarrier(
            outSurf.image, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
            VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        vkCmdPipelineBarrier(cmd,
                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT | VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             0u, 0u, nullptr, 0u, nullptr, 1u, &outPre);

        const uint32_t outW = std::min<uint32_t>(activeW * 2u, outSurf.width);
        const uint32_t outH = std::min<uint32_t>(activeH * 2u, outSurf.height);
        const VkViewport vp2x{0.0f, 0.0f, static_cast<float>(outW), static_cast<float>(outH), 0.0f, 1.0f};
        const VkRect2D sc2x{{0, 0}, {outW, outH}};

        struct D2SPC
        {
            int32_t maxCoordX, maxCoordY;
            float activeW, activeH;
            float invScratchW, invScratchH;
            int32_t preserveAlpha;
            int32_t pad0;
        } pc{};
        pc.maxCoordX = static_cast<int32_t>(activeW - 1u);
        pc.maxCoordY = static_cast<int32_t>(activeH - 1u);
        pc.activeW = static_cast<float>(activeW);
        pc.activeH = static_cast<float>(activeH);
        pc.invScratchW = 1.0f / static_cast<float>(kAnime4KScratchWidth);
        pc.invScratchH = 1.0f / static_cast<float>(kAnime4KScratchHeight);
        pc.preserveAlpha = isCharMode ? 1 : 0;

        VkClearValue clearZero{};
        clearZero.color = {{0.0f, 0.0f, 0.0f, isCharMode ? 0.0f : 1.0f}};
        VkRenderPassBeginInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rp.renderPass = m_anime4kRenderPassU8;
        rp.framebuffer = outSurf.framebuffer;
        rp.renderArea = {{0, 0}, {outSurf.width, outSurf.height}};
        rp.clearValueCount = 1u;
        rp.pClearValues = &clearZero;
        vkCmdBeginRenderPass(cmd, &rp, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_anime4kD2sPipeline);
        vkCmdSetViewport(cmd, 0u, 1u, &vp2x);
        vkCmdSetScissor(cmd, 0u, 1u, &sc2x);
        vkCmdBindDescriptorSets(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, m_anime4kD2sPipelineLayout,
                                0u, 1u, &m_anime4kD2sSet, 0u, nullptr);
        vkCmdPushConstants(cmd, m_anime4kD2sPipelineLayout, VK_SHADER_STAGE_FRAGMENT_BIT,
                           0u, sizeof(pc), &pc);
        vkCmdDraw(cmd, 3u, 1u, 0u, 0u);
        vkCmdEndRenderPass(cmd);
    }
}

bool GSVulkanBackend::recreateSwapchainLocked()
{
    if (m_device == VK_NULL_HANDLE || m_surface == VK_NULL_HANDLE || m_window == nullptr)
        return false;
    vkDeviceWaitIdle(m_device);
    m_fencePending = false;
    destroySwapchainLocked();
    return createSwapchainLocked();
}

void GSVulkanBackend::updateTargetPresentDescriptorLocked(GpuTarget &target)
{
    if (m_presentDescriptorPool == VK_NULL_HANDLE ||
        m_presentDescriptorLayout == VK_NULL_HANDLE ||
        m_presentSampler == VK_NULL_HANDLE ||
        target.view == VK_NULL_HANDLE)
    {
        return;
    }

    if (target.presentDescriptor == VK_NULL_HANDLE)
    {
        VkDescriptorSetAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocInfo.descriptorPool = m_presentDescriptorPool;
        allocInfo.descriptorSetCount = 1u;
        allocInfo.pSetLayouts = &m_presentDescriptorLayout;
        if (vkAllocateDescriptorSets(m_device, &allocInfo, &target.presentDescriptor) != VK_SUCCESS)
        {
            target.presentDescriptor = VK_NULL_HANDLE;
            return;
        }
    }

    VkDescriptorImageInfo imageInfo{};
    imageInfo.sampler = m_presentSampler;
    imageInfo.imageView = target.view;
    imageInfo.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    VkWriteDescriptorSet write{};
    write.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    write.dstSet = target.presentDescriptor;
    write.dstBinding = 0u;
    write.descriptorCount = 1u;
    write.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    write.pImageInfo = &imageInfo;
    vkUpdateDescriptorSets(m_device, 1u, &write, 0u, nullptr);
}

void GSVulkanBackend::destroyGpu()
{
    if (m_device != VK_NULL_HANDLE)
    {
        vkDeviceWaitIdle(m_device);
        m_fencePending = false;
    }
    waitForFenceLocked();
    destroyPresentResourcesLocked();
    destroyTextures();
    destroyTargets();
    if (m_device == VK_NULL_HANDLE)
    {
        if (m_surface != VK_NULL_HANDLE && m_instance != VK_NULL_HANDLE)
        {
            vkDestroySurfaceKHR(m_instance, m_surface, nullptr);
            m_surface = VK_NULL_HANDLE;
        }
        if (m_instance != VK_NULL_HANDLE)
        {
            vkDestroyInstance(m_instance, nullptr);
            m_instance = VK_NULL_HANDLE;
        }
        return;
    }

    if (m_whiteTexture.descriptor != VK_NULL_HANDLE ||
        m_whiteTexture.image != VK_NULL_HANDLE ||
        m_whiteTexture.memory != VK_NULL_HANDLE)
    {
        if (m_whiteTexture.view != VK_NULL_HANDLE)
            vkDestroyImageView(m_device, m_whiteTexture.view, nullptr);
        if (m_whiteTexture.image != VK_NULL_HANDLE)
            vkDestroyImage(m_device, m_whiteTexture.image, nullptr);
        if (m_whiteTexture.memory != VK_NULL_HANDLE)
            vkFreeMemory(m_device, m_whiteTexture.memory, nullptr);
        m_whiteTexture = {};
    }

    if (m_testTexture.image != VK_NULL_HANDLE || m_testTexture.memory != VK_NULL_HANDLE)
    {
        if (m_testTexture.view != VK_NULL_HANDLE)
            vkDestroyImageView(m_device, m_testTexture.view, nullptr);
        if (m_testTexture.image != VK_NULL_HANDLE)
            vkDestroyImage(m_device, m_testTexture.image, nullptr);
        if (m_testTexture.memory != VK_NULL_HANDLE)
            vkFreeMemory(m_device, m_testTexture.memory, nullptr);
        m_testTexture = {};
    }

    if (m_atlasTexture.image != VK_NULL_HANDLE || m_atlasTexture.memory != VK_NULL_HANDLE)
    {
        if (m_atlasTexture.view != VK_NULL_HANDLE)
            vkDestroyImageView(m_device, m_atlasTexture.view, nullptr);
        if (m_atlasTexture.image != VK_NULL_HANDLE)
            vkDestroyImage(m_device, m_atlasTexture.image, nullptr);
        if (m_atlasTexture.memory != VK_NULL_HANDLE)
            vkFreeMemory(m_device, m_atlasTexture.memory, nullptr);
        m_atlasTexture = {};
    }

    if (m_sampler != VK_NULL_HANDLE) vkDestroySampler(m_device, m_sampler, nullptr);
    if (m_pipelineSubtractive != VK_NULL_HANDLE) vkDestroyPipeline(m_device, m_pipelineSubtractive, nullptr);
    if (m_pipelineConstantAlpha != VK_NULL_HANDLE) vkDestroyPipeline(m_device, m_pipelineConstantAlpha, nullptr);
    if (m_pipelineAdditiveConst != VK_NULL_HANDLE) vkDestroyPipeline(m_device, m_pipelineAdditiveConst, nullptr);
    if (m_pipelineAdditive != VK_NULL_HANDLE) vkDestroyPipeline(m_device, m_pipelineAdditive, nullptr);
    if (m_pipelineUnder != VK_NULL_HANDLE) vkDestroyPipeline(m_device, m_pipelineUnder, nullptr);
    if (m_pipelineAlpha != VK_NULL_HANDLE) vkDestroyPipeline(m_device, m_pipelineAlpha, nullptr);
    if (m_pipelineOpaque != VK_NULL_HANDLE) vkDestroyPipeline(m_device, m_pipelineOpaque, nullptr);
    if (m_pipelineLayout != VK_NULL_HANDLE) vkDestroyPipelineLayout(m_device, m_pipelineLayout, nullptr);
    if (m_descriptorPool != VK_NULL_HANDLE) vkDestroyDescriptorPool(m_device, m_descriptorPool, nullptr);
    if (m_targetDrawDescriptorPool != VK_NULL_HANDLE) vkDestroyDescriptorPool(m_device, m_targetDrawDescriptorPool, nullptr);
    if (m_staticDescriptorPool != VK_NULL_HANDLE) vkDestroyDescriptorPool(m_device, m_staticDescriptorPool, nullptr);
    if (m_descriptorLayout != VK_NULL_HANDLE) vkDestroyDescriptorSetLayout(m_device, m_descriptorLayout, nullptr);
    if (m_renderPass != VK_NULL_HANDLE) vkDestroyRenderPass(m_device, m_renderPass, nullptr);
    if (m_stagingBuffer != VK_NULL_HANDLE) vkDestroyBuffer(m_device, m_stagingBuffer, nullptr);
    if (m_stagingMemory != VK_NULL_HANDLE) vkFreeMemory(m_device, m_stagingMemory, nullptr);
    if (m_vertexBuffer != VK_NULL_HANDLE) vkDestroyBuffer(m_device, m_vertexBuffer, nullptr);
    if (m_vertexMemory != VK_NULL_HANDLE) vkFreeMemory(m_device, m_vertexMemory, nullptr);
    if (m_uniformBuffer != VK_NULL_HANDLE) vkDestroyBuffer(m_device, m_uniformBuffer, nullptr);
    if (m_uniformMemory != VK_NULL_HANDLE) vkFreeMemory(m_device, m_uniformMemory, nullptr);
    if (m_readbackBlitImage != VK_NULL_HANDLE) vkDestroyImage(m_device, m_readbackBlitImage, nullptr);
    if (m_readbackBlitMemory != VK_NULL_HANDLE) vkFreeMemory(m_device, m_readbackBlitMemory, nullptr);
    if (m_readbackBuffer != VK_NULL_HANDLE) vkDestroyBuffer(m_device, m_readbackBuffer, nullptr);
    if (m_readbackMemory != VK_NULL_HANDLE) vkFreeMemory(m_device, m_readbackMemory, nullptr);
    if (m_fence != VK_NULL_HANDLE) vkDestroyFence(m_device, m_fence, nullptr);
    if (m_commandPool != VK_NULL_HANDLE) vkDestroyCommandPool(m_device, m_commandPool, nullptr);
    vkDestroyDevice(m_device, nullptr);
    if (m_surface != VK_NULL_HANDLE && m_instance != VK_NULL_HANDLE)
    {
        vkDestroySurfaceKHR(m_instance, m_surface, nullptr);
        m_surface = VK_NULL_HANDLE;
    }
    if (m_instance != VK_NULL_HANDLE) vkDestroyInstance(m_instance, nullptr);

    m_instance = VK_NULL_HANDLE;
    m_physical = VK_NULL_HANDLE;
    m_device = VK_NULL_HANDLE;
    m_queue = VK_NULL_HANDLE;
    m_commandPool = VK_NULL_HANDLE;
    m_command = VK_NULL_HANDLE;
    m_fence = VK_NULL_HANDLE;
    m_renderPass = VK_NULL_HANDLE;
    m_descriptorLayout = VK_NULL_HANDLE;
    m_staticDescriptorPool = VK_NULL_HANDLE;
    m_targetDrawDescriptorPool = VK_NULL_HANDLE;
    m_descriptorPool = VK_NULL_HANDLE;
    m_pipelineLayout = VK_NULL_HANDLE;
    m_pipelineOpaque = VK_NULL_HANDLE;
    m_pipelineAlpha = VK_NULL_HANDLE;
    m_pipelineUnder = VK_NULL_HANDLE;
    m_pipelineAdditive = VK_NULL_HANDLE;
    m_pipelineAdditiveConst = VK_NULL_HANDLE;
    m_pipelineConstantAlpha = VK_NULL_HANDLE;
    m_pipelineSubtractive = VK_NULL_HANDLE;
    m_sampler = VK_NULL_HANDLE;
    m_stagingBuffer = VK_NULL_HANDLE;
    m_stagingMemory = VK_NULL_HANDLE;
    m_stagingMapped = nullptr;
    m_stagingOffset = 0u;
    m_vertexBuffer = VK_NULL_HANDLE;
    m_vertexMemory = VK_NULL_HANDLE;
    m_vertexMapped = nullptr;
    m_uniformBuffer = VK_NULL_HANDLE;
    m_uniformMemory = VK_NULL_HANDLE;
    m_uniformMapped = nullptr;
    m_readbackBlitImage = VK_NULL_HANDLE;
    m_readbackBlitMemory = VK_NULL_HANDLE;
    m_readbackBuffer = VK_NULL_HANDLE;
    m_readbackMemory = VK_NULL_HANDLE;
    m_readbackMapped = nullptr;
    m_ready = false;
}

void GSVulkanBackend::destroyTargets()
{
    if (m_device != VK_NULL_HANDLE && m_swapchainReady)
    {
        vkDeviceWaitIdle(m_device);
        m_fencePending = false;
    }
    waitForFenceLocked();
    if (m_device == VK_NULL_HANDLE)
    {
        m_targets.clear();
        return;
    }
    for (auto &[fbp, target] : m_targets)
    {
        (void)fbp;
        if (target.presentDescriptor != VK_NULL_HANDLE && m_presentDescriptorPool != VK_NULL_HANDLE)
            vkFreeDescriptorSets(m_device, m_presentDescriptorPool, 1u, &target.presentDescriptor);
        if (target.drawTextureDescriptor != VK_NULL_HANDLE && m_targetDrawDescriptorPool != VK_NULL_HANDLE)
            vkFreeDescriptorSets(m_device, m_targetDrawDescriptorPool, 1u, &target.drawTextureDescriptor);
        if (target.framebuffer != VK_NULL_HANDLE)
            vkDestroyFramebuffer(m_device, target.framebuffer, nullptr);
        if (target.view != VK_NULL_HANDLE)
            vkDestroyImageView(m_device, target.view, nullptr);
        if (target.image != VK_NULL_HANDLE)
            vkDestroyImage(m_device, target.image, nullptr);
        if (target.memory != VK_NULL_HANDLE)
            vkFreeMemory(m_device, target.memory, nullptr);
    }
    m_targets.clear();
}

void GSVulkanBackend::destroyTextures()
{
    waitForFenceLocked();
    if (m_device == VK_NULL_HANDLE)
    {
        m_textures.clear();
        return;
    }
    for (auto &[key, texture] : m_textures)
    {
        (void)key;
        if (texture.view != VK_NULL_HANDLE)
            vkDestroyImageView(m_device, texture.view, nullptr);
        if (texture.image != VK_NULL_HANDLE)
            vkDestroyImage(m_device, texture.image, nullptr);
        if (texture.memory != VK_NULL_HANDLE)
            vkFreeMemory(m_device, texture.memory, nullptr);
    }
    m_textures.clear();
    if (m_descriptorPool != VK_NULL_HANDLE)
        vkResetDescriptorPool(m_device, m_descriptorPool, 0u);
}

void GSVulkanBackend::markTexturesDirtyLocked(const PageMask &writeMask, const GSTransferCommand *xfer)
{
    if (m_textures.empty())
        return;

    const auto t0 = g_gsProf.enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    uint64_t marked = 0u;
    for (auto &[key, texture] : m_textures)
    {
        (void)key;
        // [kimikiss-recomp] Cached textures are keyed by their exact resolved
        // CLUT content hash, so CLUT uploads never invalidate pixel textures;
        // only pixel-page writes mark dirty rectangles.
        if (!pageMaskOverlaps(texture.pixelPageMask, writeMask))
            continue;

        uint32_t rx0 = 0u;
        uint32_t ry0 = 0u;
        uint32_t rx1 = texture.width;
        uint32_t ry1 = texture.height;
        bool exactSubRect = false;

        if (xfer != nullptr && xfer->trxreg.rrw > 0u && xfer->trxreg.rrh > 0u)
        {
            const uint32_t xferDbw = std::max<uint32_t>(xfer->bitbltbuf.dbw, 1u);
            const uint32_t texTbw = std::max<uint32_t>(texture.tbw, 1u);
            const bool compatPsm =
                (xfer->bitbltbuf.dpsm == texture.psm) ||
                (texture.psm == GS_PSM_T8H && xfer->bitbltbuf.dpsm == GS_PSM_CT32) ||
                (texture.psm == GS_PSM_CT32 && xfer->bitbltbuf.dpsm == GS_PSM_T8H);
            if (compatPsm && xferDbw == texTbw && xfer->bitbltbuf.dbp >= texture.tbp0)
            {
                const uint32_t blockDelta = xfer->bitbltbuf.dbp - texture.tbp0;
                if ((blockDelta & 31u) == 0u)
                {
                    uint32_t pageW = 64u;
                    uint32_t pageH = 32u;
                    pageExtentForPsm(texture.psm, pageW, pageH);
                    const uint32_t rowPageStride = std::max<uint32_t>(1u, (texTbw * 64u) / pageW);
                    const uint32_t pageDelta = blockDelta >> 5u;
                    const uint32_t offCol = (pageDelta % rowPageStride) * pageW;
                    const uint32_t offRow = (pageDelta / rowPageStride) * pageH;
                    const uint32_t startX = offCol + static_cast<uint32_t>(xfer->trxpos.dsax);
                    const uint32_t startY = offRow + static_cast<uint32_t>(xfer->trxpos.dsay);
                    const uint32_t endX = startX + static_cast<uint32_t>(xfer->trxreg.rrw);
                    const uint32_t endY = startY + static_cast<uint32_t>(xfer->trxreg.rrh);
                    if (endX <= texTbw * 64u)
                    {
                        rx0 = std::min(startX, texture.width);
                        ry0 = std::min(startY, texture.height);
                        rx1 = std::min(endX, texture.width);
                        ry1 = std::min(endY, texture.height);
                        exactSubRect = true;
                        if (rx0 >= rx1 || ry0 >= ry1)
                            continue;
                    }
                }
            }
        }
        if (exactSubRect)
        {
            if (!texture.dirty)
            {
                texture.dirty = true;
                texture.dirtyMinX = rx0;
                texture.dirtyMinY = ry0;
                texture.dirtyMaxX = rx1;
                texture.dirtyMaxY = ry1;
            }
            else
            {
                texture.dirtyMinX = std::min(texture.dirtyMinX, rx0);
                texture.dirtyMinY = std::min(texture.dirtyMinY, ry0);
                texture.dirtyMaxX = std::max(texture.dirtyMaxX, rx1);
                texture.dirtyMaxY = std::max(texture.dirtyMaxY, ry1);
            }
        }
        else
        {
            // [kimikiss-recomp] Record only the exact overlapping VRAM pages
            // instead of widening to a full 1024x512 re-decode; power-of-two
            // padding pages (e.g. dbp=0x1180 overlapping tbp0=0x0 at y>=448)
            // will never trigger a decode unless a draw actually samples them.
            for (size_t i = 0u; i < texture.dirtyPages.size(); ++i)
                texture.dirtyPages[i] |= (texture.pixelPageMask[i] & writeMask[i]);
            texture.hasDirtyPages = true;
        }
        ++marked;
    }

    if (g_gsProf.enabled)
    {
        ++g_gsProf.invalCalls;
        g_gsProf.invalDestroyed += marked;
        g_gsProf.invalUs += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
    }
}

void GSVulkanBackend::rebuildPendingReadSetLocked()
{
    m_pendingReadPages.fill(0ull);
    m_pendingClutBlockCount = 0u;
    m_pendingClutOverflow = false;
    for (const PendingCommand &cmd : m_pending)
    {
        if (cmd.kind != PendingCommand::Kind::Draw || !cmd.batch.state.prim.tme || cmd.textureOverride != nullptr)
            continue;
        const uint32_t texW = std::clamp<uint32_t>(cmd.batch.state.textureWidth, 1u, 1024u);
        const uint32_t texH = std::clamp<uint32_t>(cmd.batch.state.textureHeight, 1u, 1024u);
        const auto &tex = cmd.batch.state.context.tex0;
        PageMask pixelMask{};
        uint32_t sx0 = 0u, sy0 = 0u, sx1 = texW, sy1 = texH;
        if (computeBatchSampleRect(cmd.batch, texW, texH, sx0, sy0, sx1, sy1))
            addRectPages(pixelMask, tex.psm, tex.tbp0, tex.tbw, sx0, sy0, sx1 - sx0, sy1 - sy0);
        else
            addRectPages(pixelMask, tex.psm, tex.tbp0, tex.tbw, 0u, 0u, texW, texH);
        unionPageMask(m_pendingReadPages, pixelMask);

        if (isIndexedPsm(tex.psm))
        {
            if (tex.csm == 0u)
            {
                bool found = false;
                for (uint32_t i = 0u; i < m_pendingClutBlockCount; ++i)
                {
                    if (m_pendingClutBlocks[i] == tex.cbp)
                    {
                        found = true;
                        break;
                    }
                }
                if (!found)
                {
                    if (m_pendingClutBlockCount < m_pendingClutBlocks.size())
                        m_pendingClutBlocks[m_pendingClutBlockCount++] = tex.cbp;
                    else
                        m_pendingClutOverflow = true;
                }
            }
            else
            {
                PageMask unusedPixel{}, clutMask{};
                computeTexturePixelAndClutPageMasks(cmd.batch.state, texW, texH, unusedPixel, clutMask);
                unionPageMask(m_pendingReadPages, clutMask);
            }
        }
    }
}

void GSVulkanBackend::resolvePendingOverlapLocked(const PageMask &writeMask, const GSTransferCommand *xfer)
{
    if (m_pending.empty() ||
        !pendingReadsOverlapWrite(m_pendingReadPages, m_pendingClutBlocks,
                                  m_pendingClutBlockCount, m_pendingClutOverflow,
                                  writeMask, xfer))
    {
        return;
    }

    if (m_atlasTexture.image == VK_NULL_HANDLE)
    {
        flushPendingLocked();
        return;
    }

    struct SnapshotCandidate
    {
        size_t cmdIndex = 0u;
        uint32_t sx0 = 0u;
        uint32_t sy0 = 0u;
        uint32_t rw = 0u;
        uint32_t rh = 0u;
        uint32_t dstX = 0u;
        uint32_t dstY = 0u;
    };

    // [kimikiss-recomp] Snapshot overwritten small FST=1 sprites/glyphs into
    // m_atlasTexture instead of issuing a full Vulkan flush + fence wait.
    constexpr size_t kMaxAtlasCpuBytes = 12u * 1024u * 1024u;
    std::vector<SnapshotCandidate> candidates;
    uint32_t simX = m_atlasCursorX;
    uint32_t simY = m_atlasCursorY;
    uint32_t simRowH = m_atlasRowHeight;
    size_t simBytes = m_atlasCpuBytes.size();

    for (size_t idx = 0u; idx < m_pending.size(); ++idx)
    {
        const PendingCommand &cmd = m_pending[idx];
        if (cmd.kind != PendingCommand::Kind::Draw || !cmd.batch.state.prim.tme || cmd.textureOverride != nullptr)
            continue;

        uint32_t gpuTargetFbp = 0u;
        if (findGpuTargetForTextureLocked(cmd.batch.state, gpuTargetFbp) != nullptr)
            continue;

        const uint32_t texW = std::clamp<uint32_t>(cmd.batch.state.textureWidth, 1u, 1024u);
        const uint32_t texH = std::clamp<uint32_t>(cmd.batch.state.textureHeight, 1u, 1024u);
        const auto &tex = cmd.batch.state.context.tex0;
        uint32_t sx0 = 0u, sy0 = 0u, sx1 = texW, sy1 = texH;
        const bool hasRect = computeBatchSampleRect(cmd.batch, texW, texH, sx0, sy0, sx1, sy1);

        PageMask pixelMask{};
        if (hasRect)
            addRectPages(pixelMask, tex.psm, tex.tbp0, tex.tbw, sx0, sy0, sx1 - sx0, sy1 - sy0);
        else
            addRectPages(pixelMask, tex.psm, tex.tbp0, tex.tbw, 0u, 0u, texW, texH);

        bool overlaps = pageMaskOverlaps(pixelMask, writeMask);
        if (!overlaps && isIndexedPsm(tex.psm))
        {
            if (tex.csm == 0u)
            {
                overlaps = transferTouchesClutBlock(writeMask, xfer, tex.cbp);
            }
            else
            {
                PageMask unusedPixel{}, clutMask{};
                computeTexturePixelAndClutPageMasks(cmd.batch.state, texW, texH, unusedPixel, clutMask);
                overlaps = pageMaskOverlaps(clutMask, writeMask);
            }
        }
        if (!overlaps)
            continue;

        if (!hasRect)
        {
            flushPendingLocked();
            return;
        }
        const uint32_t rw = sx1 - sx0;
        const uint32_t rh = sy1 - sy0;
        if (rw == 0u || rh == 0u || rw > kAtlasSize || rh > kAtlasSize ||
            static_cast<uint64_t>(rw) * rh > 512ull * 512ull)
        {
            flushPendingLocked();
            return;
        }
        const size_t rectBytes = static_cast<size_t>(rw) * rh * 4u;
        if (simBytes + rectBytes > kMaxAtlasCpuBytes)
        {
            flushPendingLocked();
            return;
        }
        if (simX + rw > kAtlasSize)
        {
            simX = 0u;
            simY += simRowH + 1u;
            simRowH = 0u;
        }
        if (simY + rh > kAtlasSize)
        {
            flushPendingLocked();
            return;
        }

        candidates.push_back({idx, sx0, sy0, rw, rh, simX, simY});
        simX += rw + 1u;
        simRowH = std::max(simRowH, rh);
        simBytes += rectBytes;
    }

    for (const SnapshotCandidate &cand : candidates)
    {
        PendingCommand &cmd = m_pending[cand.cmdIndex];
        const auto tDec0 = g_gsProf.enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        if (!m_memory.DecodeTextureRect(cmd.batch.state, cand.sx0, cand.sy0, cand.rw, cand.rh, m_decodeScratch))
        {
            flushPendingLocked();
            return;
        }
        if (g_gsProf.enabled)
        {
            ++g_gsProf.decodeCalls;
            g_gsProf.decodePixels += static_cast<uint64_t>(cand.rw) * cand.rh;
            g_gsProf.lastTbp0 = cmd.batch.state.context.tex0.tbp0;
            g_gsProf.lastPsm = cmd.batch.state.context.tex0.psm;
            g_gsProf.lastTexW = cand.rw;
            g_gsProf.lastTexH = cand.rh;
            g_gsProf.decodeUs += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - tDec0).count());
        }

        const uint32_t byteOffset = static_cast<uint32_t>(m_atlasCpuBytes.size());
        const size_t rectBytes = static_cast<size_t>(cand.rw) * cand.rh * 4u;
        m_atlasCpuBytes.resize(byteOffset + rectBytes);
        std::memcpy(m_atlasCpuBytes.data() + byteOffset, m_decodeScratch.data(), rectBytes);
        m_atlasUploads.push_back({cand.dstX, cand.dstY, cand.rw, cand.rh, byteOffset});

        const int32_t du = (static_cast<int32_t>(cand.dstX) - static_cast<int32_t>(cand.sx0)) * 16;
        const int32_t dv = (static_cast<int32_t>(cand.dstY) - static_cast<int32_t>(cand.sy0)) * 16;
        for (uint32_t i = 0u; i < cmd.batch.vertexCount; ++i)
        {
            cmd.batch.vertices[i].u = static_cast<uint16_t>(static_cast<int32_t>(cmd.batch.vertices[i].u) + du);
            cmd.batch.vertices[i].v = static_cast<uint16_t>(static_cast<int32_t>(cmd.batch.vertices[i].v) + dv);
        }
        cmd.batch.state.textureWidth = kAtlasSize;
        cmd.batch.state.textureHeight = kAtlasSize;
        cmd.batch.state.context.clamp =
            2ull | (2ull << 2u) |
            (static_cast<uint64_t>(cand.dstX) << 4u) |
            (static_cast<uint64_t>(cand.dstX + cand.rw - 1u) << 14u) |
            (static_cast<uint64_t>(cand.dstY) << 24u) |
            (static_cast<uint64_t>(cand.dstY + cand.rh - 1u) << 34u);
        cmd.textureOverride = &m_atlasTexture;
    }

    m_atlasCursorX = simX;
    m_atlasCursorY = simY;
    m_atlasRowHeight = simRowH;
    rebuildPendingReadSetLocked();
}

void GSVulkanBackend::uploadAtlasRegionsLocked(VkCommandBuffer command)
{
    if (m_atlasUploads.empty() || m_atlasTexture.image == VK_NULL_HANDLE || !m_stagingMapped)
        return;

    const auto tUp0 = g_gsProf.enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const VkDeviceSize totalBytes = static_cast<VkDeviceSize>(m_atlasCpuBytes.size());
    if (totalBytes == 0u || totalBytes > kStagingBufferBytes)
        return;

    const VkDeviceSize baseOffset = (m_stagingOffset + 15ull) & ~15ull;
    if (baseOffset + totalBytes > kStagingBufferBytes)
        flushStagingCommandLocked(command);
    const VkDeviceSize alignedBase = (m_stagingOffset + 15ull) & ~15ull;

    std::memcpy(static_cast<uint8_t *>(m_stagingMapped) + alignedBase,
                m_atlasCpuBytes.data(),
                static_cast<size_t>(totalBytes));

    m_atlasCopiesScratch.clear();
    m_atlasCopiesScratch.reserve(m_atlasUploads.size());
    for (const AtlasUpload &up : m_atlasUploads)
    {
        VkBufferImageCopy region{};
        region.bufferOffset = alignedBase + up.byteOffset;
        region.bufferRowLength = 0u;
        region.bufferImageHeight = 0u;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        region.imageOffset = {static_cast<int32_t>(up.dstX), static_cast<int32_t>(up.dstY), 0};
        region.imageExtent = {up.width, up.height, 1u};
        m_atlasCopiesScratch.push_back(region);
    }

    VkImageMemoryBarrier barrier = imageBarrier(m_atlasTexture.image,
                                                VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                                VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                                VK_ACCESS_SHADER_READ_BIT,
                                                VK_ACCESS_TRANSFER_WRITE_BIT);
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                         0u, 0u, nullptr, 0u, nullptr, 1u, &barrier);
    vkCmdCopyBufferToImage(command, m_stagingBuffer, m_atlasTexture.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           static_cast<uint32_t>(m_atlasCopiesScratch.size()),
                           m_atlasCopiesScratch.data());
    barrier = imageBarrier(m_atlasTexture.image,
                           VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                           VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                           VK_ACCESS_TRANSFER_WRITE_BIT,
                           VK_ACCESS_SHADER_READ_BIT);
    vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                         0u, 0u, nullptr, 0u, nullptr, 1u, &barrier);

    m_stagingOffset = alignedBase + totalBytes;
    if (g_gsProf.enabled)
    {
        ++g_gsProf.uploadCalls;
        g_gsProf.uploadUs += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - tUp0).count());
    }
}

bool GSVulkanBackend::updateTextureDirtyRectLocked(const GSDrawState &state,
                                                   GpuTexture &texture,
                                                   VkCommandBuffer uploadCommand)
{
    if (!texture.dirty || texture.image == VK_NULL_HANDLE || !m_stagingMapped)
        return true;

    const uint32_t x0 = std::min(texture.dirtyMinX, texture.width);
    const uint32_t y0 = std::min(texture.dirtyMinY, texture.height);
    const uint32_t x1 = std::min(texture.dirtyMaxX, texture.width);
    const uint32_t y1 = std::min(texture.dirtyMaxY, texture.height);
    texture.dirty = false;
    if (x0 >= x1 || y0 >= y1)
        return true;

    const uint32_t rectW = x1 - x0;
    const uint32_t rectH = y1 - y0;

    const auto tDec0 = g_gsProf.enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (!m_memory.DecodeTextureRect(state, x0, y0, rectW, rectH, m_decodeScratch))
        return false;
    if (g_gsProf.enabled)
    {
        ++g_gsProf.decodeCalls;
        g_gsProf.decodePixels += static_cast<uint64_t>(rectW) * rectH;
        g_gsProf.lastTbp0 = state.context.tex0.tbp0;
        g_gsProf.lastPsm = state.context.tex0.psm;
        g_gsProf.lastTexW = rectW;
        g_gsProf.lastTexH = rectH;
        g_gsProf.decodeUs += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - tDec0).count());
    }

    const auto tUp0 = g_gsProf.enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const VkDeviceSize imageBytes = static_cast<VkDeviceSize>(rectW) * rectH * 4u;
    if (imageBytes > kStagingBufferBytes)
        return false;

    VkDeviceSize alignedOffset = (m_stagingOffset + 15ull) & ~15ull;
    if (uploadCommand != VK_NULL_HANDLE)
    {
        if (alignedOffset + imageBytes > kStagingBufferBytes)
        {
            flushStagingCommandLocked(uploadCommand);
            alignedOffset = 0u;
        }
    }
    else
    {
        alignedOffset = 0u;
    }

    std::memcpy(static_cast<uint8_t *>(m_stagingMapped) + alignedOffset,
                m_decodeScratch.data(),
                static_cast<size_t>(imageBytes));

    auto recordSubCopy = [&](VkCommandBuffer command)
    {
        VkImageMemoryBarrier barrier = imageBarrier(texture.image,
                                                    VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                                                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                                    VK_ACCESS_SHADER_READ_BIT,
                                                    VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0u, 0u, nullptr, 0u, nullptr, 1u, &barrier);
        VkBufferImageCopy region{};
        region.bufferOffset = alignedOffset;
        region.bufferRowLength = 0u;
        region.bufferImageHeight = 0u;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        region.imageOffset = {static_cast<int32_t>(x0), static_cast<int32_t>(y0), 0};
        region.imageExtent = {rectW, rectH, 1u};
        vkCmdCopyBufferToImage(command, m_stagingBuffer, texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &region);
        barrier = imageBarrier(texture.image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               VK_ACCESS_TRANSFER_WRITE_BIT,
                               VK_ACCESS_SHADER_READ_BIT);
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0u, 0u, nullptr, 0u, nullptr, 1u, &barrier);
    };

    if (uploadCommand != VK_NULL_HANDLE)
    {
        recordSubCopy(uploadCommand);
        m_stagingOffset = alignedOffset + imageBytes;
    }
    else
    {
        oneTimeCommand(recordSubCopy);
    }

    if (g_gsProf.enabled)
    {
        ++g_gsProf.uploadCalls;
        g_gsProf.uploadUs += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - tUp0).count());
    }
    return true;
}

uint32_t GSVulkanBackend::findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags properties) const
{
    VkPhysicalDeviceMemoryProperties memoryProperties{};
    vkGetPhysicalDeviceMemoryProperties(m_physical, &memoryProperties);
    for (uint32_t i = 0u; i < memoryProperties.memoryTypeCount; ++i)
    {
        if ((typeBits & (1u << i)) != 0u &&
            (memoryProperties.memoryTypes[i].propertyFlags & properties) == properties)
            return i;
    }
    return std::numeric_limits<uint32_t>::max();
}

void GSVulkanBackend::oneTimeCommand(const std::function<void(VkCommandBuffer)> &record)
{
    waitForFenceLocked();
    VkCommandBufferAllocateInfo info{};
    info.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;
    info.commandPool = m_commandPool;
    info.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    info.commandBufferCount = 1u;
    VkCommandBuffer command = VK_NULL_HANDLE;
    if (vkAllocateCommandBuffers(m_device, &info, &command) != VK_SUCCESS)
        return;

    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(command, &begin);
    record(command);
    vkEndCommandBuffer(command);

    vkResetFences(m_device, 1u, &m_fence);
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1u;
    submit.pCommandBuffers = &command;
    vkQueueSubmit(m_queue, 1u, &submit, m_fence);
    m_fencePending = true;
    waitForFenceLocked();
    vkFreeCommandBuffers(m_device, m_commandPool, 1u, &command);
}

void GSVulkanBackend::flushStagingCommandLocked(VkCommandBuffer command)
{
    vkEndCommandBuffer(command);
    vkResetFences(m_device, 1u, &m_fence);
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1u;
    submit.pCommandBuffers = &command;
    vkQueueSubmit(m_queue, 1u, &submit, m_fence);
    m_fencePending = true;
    waitForFenceLocked();

    vkResetCommandBuffer(command, 0u);
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(command, &begin);
    m_stagingOffset = 0u;
}

GSVulkanBackend::GpuTarget *GSVulkanBackend::getOrCreateTarget(uint32_t fbp, VkCommandBuffer command)
{
    const auto existing = m_targets.find(fbp);
    if (existing != m_targets.end())
        return &existing->second;

    const uint32_t targetW = targetPixelWidth();
    const uint32_t targetH = targetPixelHeight();

    GpuTarget target{};
    VkImageCreateInfo imageInfo{};
    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = kTargetFormat;
    imageInfo.extent = {targetW, targetH, 1u};
    imageInfo.mipLevels = 1u;
    imageInfo.arrayLayers = 1u;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                      VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(m_device, &imageInfo, nullptr, &target.image) != VK_SUCCESS)
        return nullptr;

    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(m_device, target.image, &requirements);
    VkMemoryAllocateInfo allocation{};
    allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = findMemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (allocation.memoryTypeIndex == std::numeric_limits<uint32_t>::max() ||
        vkAllocateMemory(m_device, &allocation, nullptr, &target.memory) != VK_SUCCESS ||
        vkBindImageMemory(m_device, target.image, target.memory, 0u) != VK_SUCCESS)
    {
        if (target.image != VK_NULL_HANDLE)
            vkDestroyImage(m_device, target.image, nullptr);
        if (target.memory != VK_NULL_HANDLE)
            vkFreeMemory(m_device, target.memory, nullptr);
        return nullptr;
    }

    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = target.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = kTargetFormat;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    if (vkCreateImageView(m_device, &viewInfo, nullptr, &target.view) != VK_SUCCESS)
    {
        vkDestroyImage(m_device, target.image, nullptr);
        vkFreeMemory(m_device, target.memory, nullptr);
        return nullptr;
    }

    VkFramebufferCreateInfo framebufferInfo{};
    framebufferInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
    framebufferInfo.renderPass = m_renderPass;
    framebufferInfo.attachmentCount = 1u;
    framebufferInfo.pAttachments = &target.view;
    framebufferInfo.width = targetW;
    framebufferInfo.height = targetH;
    framebufferInfo.layers = 1u;
    if (vkCreateFramebuffer(m_device, &framebufferInfo, nullptr, &target.framebuffer) != VK_SUCCESS)
    {
        vkDestroyImageView(m_device, target.view, nullptr);
        vkDestroyImage(m_device, target.image, nullptr);
        vkFreeMemory(m_device, target.memory, nullptr);
        return nullptr;
    }

    auto initTargetLayout = [&](VkCommandBuffer cmd)
    {
        const VkImageMemoryBarrier toTransfer = imageBarrier(target.image,
                                                             VK_IMAGE_LAYOUT_UNDEFINED,
                                                             VK_IMAGE_LAYOUT_GENERAL,
                                                             0u,
                                                             VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0u, 0u, nullptr, 0u, nullptr, 1u, &toTransfer);
        VkClearColorValue clear{};
        const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
        vkCmdClearColorImage(cmd, target.image, VK_IMAGE_LAYOUT_GENERAL, &clear, 1u, &range);
        const VkImageMemoryBarrier toDraw = imageBarrier(target.image,
                                                         VK_IMAGE_LAYOUT_GENERAL,
                                                         VK_IMAGE_LAYOUT_GENERAL,
                                                         VK_ACCESS_TRANSFER_WRITE_BIT,
                                                         VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             0u, 0u, nullptr, 0u, nullptr, 1u, &toDraw);
    };

    if (command != VK_NULL_HANDLE)
        initTargetLayout(command);
    else
        oneTimeCommand(initTargetLayout);

    updateTargetPresentDescriptorLocked(target);
    updateTargetDrawDescriptorLocked(target);

    const auto [it, inserted] = m_targets.emplace(fbp, target);
    (void)inserted;
    return &it->second;
}

bool GSVulkanBackend::recreateTargetsForScaleLocked(uint32_t newScale)
{
    newScale = std::clamp<uint32_t>(newScale, 1u, m_maxInternalScale);
    m_targetsNeedRecreate = false;
    if (newScale == m_internalScale || m_device == VK_NULL_HANDLE)
        return true;

    vkDeviceWaitIdle(m_device);
    m_fencePending = false;

    const uint32_t oldW = targetPixelWidth();
    const uint32_t oldH = targetPixelHeight();
    const uint32_t newW = kTargetWidth * newScale;
    const uint32_t newH = kTargetHeight * newScale;

    if (m_targets.empty())
    {
        m_internalScale = newScale;
        m_targetDirty = true;
        m_hasLastFrame = false;
        std::fprintf(stderr, "[gs-vulkan] internal scale -> %ux (target %ux%u)\n", newScale, newW, newH);
        return true;
    }

    struct MigratedTarget
    {
        uint32_t fbp = 0u;
        VkImage oldImage = VK_NULL_HANDLE;
        VkDeviceMemory oldMemory = VK_NULL_HANDLE;
        VkImageView oldView = VK_NULL_HANDLE;
        VkFramebuffer oldFramebuffer = VK_NULL_HANDLE;
        VkImage newImage = VK_NULL_HANDLE;
        VkDeviceMemory newMemory = VK_NULL_HANDLE;
        VkImageView newView = VK_NULL_HANDLE;
        VkFramebuffer newFramebuffer = VK_NULL_HANDLE;
        bool hadContent = false;
    };

    std::vector<MigratedTarget> migrated;
    migrated.reserve(m_targets.size());
    bool allocOk = true;

    for (const auto &[fbp, oldTarget] : m_targets)
    {
        MigratedTarget m{};
        m.fbp = fbp;
        m.oldImage = oldTarget.image;
        m.oldMemory = oldTarget.memory;
        m.oldView = oldTarget.view;
        m.oldFramebuffer = oldTarget.framebuffer;
        m.hadContent = oldTarget.hasGpuContent;

        VkImageCreateInfo imageInfo{};
        imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
        imageInfo.imageType = VK_IMAGE_TYPE_2D;
        imageInfo.format = kTargetFormat;
        imageInfo.extent = {newW, newH, 1u};
        imageInfo.mipLevels = 1u;
        imageInfo.arrayLayers = 1u;
        imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
        imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
        imageInfo.usage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT |
                          VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
        imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
        imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;

        VkMemoryRequirements req{};
        VkMemoryAllocateInfo alloc{};
        alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;

        VkImageViewCreateInfo viewInfo{};
        viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
        viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
        viewInfo.format = kTargetFormat;
        viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};

        VkFramebufferCreateInfo fbInfo{};
        fbInfo.sType = VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO;
        fbInfo.renderPass = m_renderPass;
        fbInfo.attachmentCount = 1u;
        fbInfo.width = newW;
        fbInfo.height = newH;
        fbInfo.layers = 1u;

        if (vkCreateImage(m_device, &imageInfo, nullptr, &m.newImage) != VK_SUCCESS)
        {
            allocOk = false;
            migrated.push_back(m);
            break;
        }
        vkGetImageMemoryRequirements(m_device, m.newImage, &req);
        alloc.allocationSize = req.size;
        alloc.memoryTypeIndex = findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        if (alloc.memoryTypeIndex == std::numeric_limits<uint32_t>::max() ||
            vkAllocateMemory(m_device, &alloc, nullptr, &m.newMemory) != VK_SUCCESS ||
            vkBindImageMemory(m_device, m.newImage, m.newMemory, 0u) != VK_SUCCESS)
        {
            allocOk = false;
            migrated.push_back(m);
            break;
        }
        viewInfo.image = m.newImage;
        if (vkCreateImageView(m_device, &viewInfo, nullptr, &m.newView) != VK_SUCCESS)
        {
            allocOk = false;
            migrated.push_back(m);
            break;
        }
        fbInfo.pAttachments = &m.newView;
        if (vkCreateFramebuffer(m_device, &fbInfo, nullptr, &m.newFramebuffer) != VK_SUCCESS)
        {
            allocOk = false;
            migrated.push_back(m);
            break;
        }
        migrated.push_back(m);
    }

    if (!allocOk)
    {
        for (const MigratedTarget &m : migrated)
        {
            if (m.newFramebuffer != VK_NULL_HANDLE) vkDestroyFramebuffer(m_device, m.newFramebuffer, nullptr);
            if (m.newView != VK_NULL_HANDLE) vkDestroyImageView(m_device, m.newView, nullptr);
            if (m.newImage != VK_NULL_HANDLE) vkDestroyImage(m_device, m.newImage, nullptr);
            if (m.newMemory != VK_NULL_HANDLE) vkFreeMemory(m_device, m.newMemory, nullptr);
        }
        m_presentOptions.internalScale = m_internalScale;
        std::fprintf(stderr, "[gs-vulkan] failed to allocate %ux targets (%ux%u); keeping %ux\n",
                     newScale, newW, newH, m_internalScale);
        return false;
    }

    // [kimikiss-recomp] Preserve existing GPU target contents (including cached
    // offscreen character compositor FBP=0x110) via GPU blit so live resolution
    // switches never flash black or lose static sprites.
    oneTimeCommand([&](VkCommandBuffer cmd)
    {
        for (const MigratedTarget &m : migrated)
        {
            const VkImageMemoryBarrier toTransferDst = imageBarrier(
                m.newImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
                0u, VK_ACCESS_TRANSFER_WRITE_BIT);
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0u, 0u, nullptr, 0u, nullptr, 1u, &toTransferDst);

            if (m.hadContent && m.oldImage != VK_NULL_HANDLE)
            {
                const VkImageMemoryBarrier toTransferSrc = imageBarrier(
                    m.oldImage, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                    VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                    VK_ACCESS_TRANSFER_READ_BIT);
                vkCmdPipelineBarrier(cmd,
                                     VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     VK_PIPELINE_STAGE_TRANSFER_BIT,
                                     0u, 0u, nullptr, 0u, nullptr, 1u, &toTransferSrc);

                VkImageBlit blit{};
                blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
                blit.srcOffsets[0] = {0, 0, 0};
                blit.srcOffsets[1] = {static_cast<int32_t>(oldW), static_cast<int32_t>(oldH), 1};
                blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
                blit.dstOffsets[0] = {0, 0, 0};
                blit.dstOffsets[1] = {static_cast<int32_t>(newW), static_cast<int32_t>(newH), 1};
                vkCmdBlitImage(cmd,
                               m.oldImage, VK_IMAGE_LAYOUT_GENERAL,
                               m.newImage, VK_IMAGE_LAYOUT_GENERAL,
                               1u, &blit, VK_FILTER_LINEAR);
            }
            else
            {
                VkClearColorValue clear{};
                const VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
                vkCmdClearColorImage(cmd, m.newImage, VK_IMAGE_LAYOUT_GENERAL, &clear, 1u, &range);
            }

            const VkImageMemoryBarrier toUse = imageBarrier(
                m.newImage, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT);
            vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 0u, 0u, nullptr, 0u, nullptr, 1u, &toUse);
        }
    });

    for (const MigratedTarget &m : migrated)
    {
        GpuTarget &dst = m_targets.at(m.fbp);
        dst.image = m.newImage;
        dst.memory = m.newMemory;
        dst.view = m.newView;
        dst.framebuffer = m.newFramebuffer;
        dst.anime4kDirty = true;
        m_anime4kCharValid = false;
        updateTargetPresentDescriptorLocked(dst);
        updateTargetDrawDescriptorLocked(dst);

        if (m.oldFramebuffer != VK_NULL_HANDLE) vkDestroyFramebuffer(m_device, m.oldFramebuffer, nullptr);
        if (m.oldView != VK_NULL_HANDLE) vkDestroyImageView(m_device, m.oldView, nullptr);
        if (m.oldImage != VK_NULL_HANDLE) vkDestroyImage(m_device, m.oldImage, nullptr);
        if (m.oldMemory != VK_NULL_HANDLE) vkFreeMemory(m_device, m.oldMemory, nullptr);
    }

    m_internalScale = newScale;
    m_targetDirty = true;
    m_hasLastFrame = false;
    std::fprintf(stderr, "[gs-vulkan] internal scale -> %ux (target %ux%u, migrated %zu targets)\n",
                 newScale, newW, newH, migrated.size());
    return true;
}

bool GSVulkanBackend::ensureReadbackBlitImageLocked()
{
    if (m_readbackBlitImage != VK_NULL_HANDLE)
        return true;
    if (m_device == VK_NULL_HANDLE)
        return false;

    VkImageCreateInfo imageInfo{};
    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = kTargetFormat;
    imageInfo.extent = {kTargetWidth, kTargetHeight, 1u};
    imageInfo.mipLevels = 1u;
    imageInfo.arrayLayers = 1u;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(m_device, &imageInfo, nullptr, &m_readbackBlitImage) != VK_SUCCESS)
        return false;

    VkMemoryRequirements req{};
    vkGetImageMemoryRequirements(m_device, m_readbackBlitImage, &req);
    VkMemoryAllocateInfo alloc{};
    alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = findMemoryType(req.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (alloc.memoryTypeIndex == std::numeric_limits<uint32_t>::max() ||
        vkAllocateMemory(m_device, &alloc, nullptr, &m_readbackBlitMemory) != VK_SUCCESS ||
        vkBindImageMemory(m_device, m_readbackBlitImage, m_readbackBlitMemory, 0u) != VK_SUCCESS)
    {
        if (m_readbackBlitImage != VK_NULL_HANDLE)
        {
            vkDestroyImage(m_device, m_readbackBlitImage, nullptr);
            m_readbackBlitImage = VK_NULL_HANDLE;
        }
        if (m_readbackBlitMemory != VK_NULL_HANDLE)
        {
            vkFreeMemory(m_device, m_readbackBlitMemory, nullptr);
            m_readbackBlitMemory = VK_NULL_HANDLE;
        }
        return false;
    }

    oneTimeCommand([&](VkCommandBuffer cmd)
    {
        const VkImageMemoryBarrier toGeneral = imageBarrier(
            m_readbackBlitImage, VK_IMAGE_LAYOUT_UNDEFINED, VK_IMAGE_LAYOUT_GENERAL,
            0u, VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0u, 0u, nullptr, 0u, nullptr, 1u, &toGeneral);
    });
    return true;
}

void GSVulkanBackend::dumpSwapchainImageLocked(uint32_t imageIndex, const char *prefix)
{
    if (m_device == VK_NULL_HANDLE || imageIndex >= m_swapchainImages.size() || !prefix)
        return;
    const uint32_t sw = m_swapchainExtent.width;
    const uint32_t sh = m_swapchainExtent.height;
    if (sw == 0u || sh == 0u)
        return;

    vkQueueWaitIdle(m_queue);

    const VkDeviceSize byteSize = static_cast<VkDeviceSize>(sw) * sh * 4u;
    VkBuffer dumpBuf = VK_NULL_HANDLE;
    VkDeviceMemory dumpMem = VK_NULL_HANDLE;
    void *mapped = nullptr;

    VkBufferCreateInfo bufInfo{};
    bufInfo.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;
    bufInfo.size = byteSize;
    bufInfo.usage = VK_BUFFER_USAGE_TRANSFER_DST_BIT;
    bufInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    if (vkCreateBuffer(m_device, &bufInfo, nullptr, &dumpBuf) != VK_SUCCESS)
        return;

    VkMemoryRequirements req{};
    vkGetBufferMemoryRequirements(m_device, dumpBuf, &req);
    VkMemoryAllocateInfo alloc{};
    alloc.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    alloc.allocationSize = req.size;
    alloc.memoryTypeIndex = findMemoryType(req.memoryTypeBits,
                                           VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (alloc.memoryTypeIndex == std::numeric_limits<uint32_t>::max() ||
        vkAllocateMemory(m_device, &alloc, nullptr, &dumpMem) != VK_SUCCESS ||
        vkBindBufferMemory(m_device, dumpBuf, dumpMem, 0u) != VK_SUCCESS ||
        vkMapMemory(m_device, dumpMem, 0u, VK_WHOLE_SIZE, 0u, &mapped) != VK_SUCCESS)
    {
        if (dumpBuf != VK_NULL_HANDLE) vkDestroyBuffer(m_device, dumpBuf, nullptr);
        if (dumpMem != VK_NULL_HANDLE) vkFreeMemory(m_device, dumpMem, nullptr);
        return;
    }

    const VkImage srcImg = m_swapchainImages[imageIndex];
    oneTimeCommand([&](VkCommandBuffer cmd)
    {
        const VkImageMemoryBarrier toSrc = imageBarrier(
            srcImg, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL,
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT, VK_ACCESS_TRANSFER_READ_BIT);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0u, 0u, nullptr, 0u, nullptr, 1u, &toSrc);

        VkBufferImageCopy region{};
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        region.imageExtent = {sw, sh, 1u};
        vkCmdCopyImageToBuffer(cmd, srcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dumpBuf, 1u, &region);

        const VkImageMemoryBarrier toPresent = imageBarrier(
            srcImg, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_PRESENT_SRC_KHR,
            VK_ACCESS_TRANSFER_READ_BIT, VK_ACCESS_MEMORY_READ_BIT);
        vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,
                             0u, 0u, nullptr, 0u, nullptr, 1u, &toPresent);
    });

    std::vector<uint8_t> rgba(static_cast<size_t>(byteSize));
    const uint8_t *src = static_cast<const uint8_t *>(mapped);
    const bool isBgra = (m_swapchainFormat == VK_FORMAT_B8G8R8A8_UNORM ||
                         m_swapchainFormat == VK_FORMAT_B8G8R8A8_SRGB);
    if (isBgra)
    {
        const size_t pixels = static_cast<size_t>(sw) * sh;
        for (size_t i = 0u; i < pixels; ++i)
        {
            rgba[i * 4u + 0u] = src[i * 4u + 2u];
            rgba[i * 4u + 1u] = src[i * 4u + 1u];
            rgba[i * 4u + 2u] = src[i * 4u + 0u];
            rgba[i * 4u + 3u] = 255u;
        }
    }
    else
    {
        std::memcpy(rgba.data(), src, rgba.size());
    }

    char outPath[512];
    std::snprintf(outPath, sizeof(outPath), "%s.%llu.bmp", prefix, static_cast<unsigned long long>(m_presentCount));
    writeFrameBmp24(outPath, rgba, sw, sh);
    std::fprintf(stderr, "[gs-vulkan] swapchain dump %s (%ux%u, scale=%ux, mode=%u, filter=%u)\n",
                 outPath, sw, sh, m_internalScale,
                 static_cast<unsigned>(m_presentOptions.scaleMode),
                 static_cast<unsigned>(m_presentOptions.filterMode));

    vkUnmapMemory(m_device, dumpMem);
    vkDestroyBuffer(m_device, dumpBuf, nullptr);
    vkFreeMemory(m_device, dumpMem, nullptr);
}

void GSVulkanBackend::updateTargetDrawDescriptorLocked(GpuTarget &target)
{
    if (m_targetDrawDescriptorPool == VK_NULL_HANDLE ||
        m_descriptorLayout == VK_NULL_HANDLE ||
        m_sampler == VK_NULL_HANDLE ||
        m_uniformBuffer == VK_NULL_HANDLE ||
        target.view == VK_NULL_HANDLE)
    {
        return;
    }

    if (target.drawTextureDescriptor == VK_NULL_HANDLE)
    {
        VkDescriptorSetAllocateInfo allocInfo{};
        allocInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
        allocInfo.descriptorPool = m_targetDrawDescriptorPool;
        allocInfo.descriptorSetCount = 1u;
        allocInfo.pSetLayouts = &m_descriptorLayout;
        if (vkAllocateDescriptorSets(m_device, &allocInfo, &target.drawTextureDescriptor) != VK_SUCCESS)
        {
            target.drawTextureDescriptor = VK_NULL_HANDLE;
            return;
        }
    }

    VkDescriptorBufferInfo bufferDescriptor{};
    bufferDescriptor.buffer = m_uniformBuffer;
    bufferDescriptor.offset = 0u;
    bufferDescriptor.range = sizeof(Uniforms);

    VkDescriptorImageInfo imageDescriptor{};
    imageDescriptor.sampler = m_sampler;
    imageDescriptor.imageView = target.view;
    imageDescriptor.imageLayout = VK_IMAGE_LAYOUT_GENERAL;

    VkWriteDescriptorSet writes[2]{};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = target.drawTextureDescriptor;
    writes[0].dstBinding = 0u;
    writes[0].descriptorCount = 1u;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    writes[0].pBufferInfo = &bufferDescriptor;
    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = target.drawTextureDescriptor;
    writes[1].dstBinding = 1u;
    writes[1].descriptorCount = 1u;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[1].pImageInfo = &imageDescriptor;
    vkUpdateDescriptorSets(m_device, 2u, writes, 0u, nullptr);
}

GSVulkanBackend::GpuTarget *GSVulkanBackend::findGpuTargetForTextureLocked(const GSDrawState &state,
                                                                           uint32_t &outTargetFbp)
{
    if (!state.prim.tme)
        return nullptr;
    const auto &tex = state.context.tex0;
    if ((tex.tbp0 & 31u) != 0u)
        return nullptr;
    if (tex.psm != GS_PSM_CT32 && tex.psm != GS_PSM_CT24)
        return nullptr;
    const uint32_t candidateFbp = tex.tbp0 >> 5u;
    if (candidateFbp == state.context.frame.fbp)
        return nullptr;
    const auto it = m_targets.find(candidateFbp);
    if (it == m_targets.end() || !it->second.hasGpuContent || it->second.drawTextureDescriptor == VK_NULL_HANDLE)
        return nullptr;
    outTargetFbp = candidateFbp;
    return &it->second;
}

uint64_t GSVulkanBackend::resolveClutHashLocked(const GSDrawState &state)
{
    const auto &tex = state.context.tex0;
    if (!isIndexedPsm(tex.psm))
        return 0ull;

    uint64_t regKey = 1469598103934665603ull;
    const auto mix = [&regKey](uint64_t value)
    {
        regKey ^= value;
        regKey *= 1099511628211ull;
    };
    mix(tex.psm);
    mix(tex.cbp);
    mix(tex.cpsm);
    mix(tex.csm);
    mix(tex.csa);
    mix(state.texa.ta0 | (static_cast<uint64_t>(state.texa.ta1) << 8u) | (state.texa.aem ? 0x10000ull : 0ull));
    mix(state.texclut.cbw | (static_cast<uint64_t>(state.texclut.cou) << 8u) |
        (static_cast<uint64_t>(state.texclut.cov) << 16u));

    if (m_clutHashCache.epoch == m_vramWriteEpoch && m_clutHashCache.regKey == regKey)
        return m_clutHashCache.contentHash;

    uint64_t contentHash = 0ull;
    (void)m_memory.ExtractClutHash(state, contentHash);
    m_clutHashCache.epoch = m_vramWriteEpoch;
    m_clutHashCache.regKey = regKey;
    m_clutHashCache.contentHash = contentHash;
    return contentHash;
}

uint64_t GSVulkanBackend::textureKey(const GSDrawState &state, uint64_t clutHash) const
{
    const auto &tex = state.context.tex0;
    uint64_t hash = 1469598103934665603ull;
    const auto mix = [&hash](uint64_t value)
    {
        hash ^= value;
        hash *= 1099511628211ull;
    };
    mix(tex.tbp0);
    mix(tex.tbw);
    mix(tex.psm);
    mix(tex.tw);
    mix(tex.th);
    mix(tex.tcc);
    mix(tex.tfx);
    mix(state.textureWidth);
    mix(state.textureHeight);
    mix(state.texa.ta0 | (static_cast<uint64_t>(state.texa.ta1) << 8u) | (state.texa.aem ? 0x10000ull : 0ull));
    mix(clutHash);
    return hash;
}

GSVulkanBackend::GpuTexture *GSVulkanBackend::getTexture(const GSPrimitiveBatch &batch, VkCommandBuffer uploadCommand)
{
    const GSDrawState &state = batch.state;
    if (!state.prim.tme)
        return &m_whiteTexture;
    const uint64_t clutHash = resolveClutHashLocked(state);
    const uint64_t key = textureKey(state, clutHash);
    const auto existing = m_textures.find(key);
    if (existing != m_textures.end())
    {
        GpuTexture &tex = existing->second;
        if (tex.hasDirtyPages)
        {
            PageMask sampleMask{};
            uint32_t sx0 = 0u, sy0 = 0u, sx1 = tex.width, sy1 = tex.height;
            const bool hasSampleRect = computeBatchSampleRect(batch, tex.width, tex.height, sx0, sy0, sx1, sy1);
            if (hasSampleRect)
                addRectPages(sampleMask, tex.psm, tex.tbp0, tex.tbw, sx0, sy0, sx1 - sx0, sy1 - sy0);
            else
                sampleMask = tex.pixelPageMask;

            if (pageMaskOverlaps(tex.dirtyPages, sampleMask))
            {
                // [kimikiss-recomp] Only re-decode the page-aligned sub-rect
                // overlapping the drawn sprite instead of widening a single
                // glyph write in a 1024x512 T8H atlas to a full-texture decode.
                uint32_t rx0 = 0u, ry0 = 0u, rx1 = tex.width, ry1 = tex.height;
                if (hasSampleRect)
                {
                    uint32_t pageW = 64u, pageH = 32u;
                    pageExtentForPsm(tex.psm, pageW, pageH);
                    rx0 = (sx0 / pageW) * pageW;
                    ry0 = (sy0 / pageH) * pageH;
                    rx1 = std::min(tex.width, ((sx1 + pageW - 1u) / pageW) * pageW);
                    ry1 = std::min(tex.height, ((sy1 + pageH - 1u) / pageH) * pageH);
                    if (rx1 <= rx0)
                        rx1 = std::min(tex.width, rx0 + pageW);
                    if (ry1 <= ry0)
                        ry1 = std::min(tex.height, ry0 + pageH);

                    bool anyRemaining = false;
                    for (size_t i = 0u; i < tex.dirtyPages.size(); ++i)
                    {
                        tex.dirtyPages[i] &= ~sampleMask[i];
                        if (tex.dirtyPages[i] != 0ull)
                            anyRemaining = true;
                    }
                    tex.hasDirtyPages = anyRemaining;
                }
                else
                {
                    tex.dirtyPages.fill(0ull);
                    tex.hasDirtyPages = false;
                }

                if (!tex.dirty)
                {
                    tex.dirty = true;
                    tex.dirtyMinX = rx0;
                    tex.dirtyMinY = ry0;
                    tex.dirtyMaxX = rx1;
                    tex.dirtyMaxY = ry1;
                }
                else
                {
                    tex.dirtyMinX = std::min(tex.dirtyMinX, rx0);
                    tex.dirtyMinY = std::min(tex.dirtyMinY, ry0);
                    tex.dirtyMaxX = std::max(tex.dirtyMaxX, rx1);
                    tex.dirtyMaxY = std::max(tex.dirtyMaxY, ry1);
                }
            }
        }
        if (tex.dirty)
            (void)updateTextureDirtyRectLocked(state, tex, uploadCommand);
        return &tex;
    }
    return createTexture(state, key, uploadCommand);
}

GSVulkanBackend::GpuTexture *GSVulkanBackend::createTexture(const GSDrawState &state,
                                                            uint64_t key,
                                                            VkCommandBuffer uploadCommand)
{
    const uint32_t width = std::clamp<uint32_t>(state.textureWidth, 1u, 1024u);
    const uint32_t height = std::clamp<uint32_t>(state.textureHeight, 1u, 1024u);
    const auto tDec0 = g_gsProf.enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (!m_memory.DecodeTextureRect(state, 0u, 0u, width, height, m_decodeScratch))
        return &m_whiteTexture;
    if (g_gsProf.enabled)
    {
        ++g_gsProf.decodeCalls;
        g_gsProf.decodePixels += static_cast<uint64_t>(width) * height;
        g_gsProf.lastTbp0 = state.context.tex0.tbp0;
        g_gsProf.lastPsm = state.context.tex0.psm;
        g_gsProf.lastTexW = width;
        g_gsProf.lastTexH = height;
        g_gsProf.decodeUs += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - tDec0).count());
    }

    GpuTexture texture{};
    texture.tbp0 = state.context.tex0.tbp0;
    texture.tbw = state.context.tex0.tbw;
    texture.psm = state.context.tex0.psm;
    computeTexturePixelAndClutPageMasks(state, width, height, texture.pixelPageMask, texture.clutPageMask);
    const auto tUp0 = g_gsProf.enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    const bool uploaded = uploadTexture(texture, m_decodeScratch, width, height, m_descriptorPool, uploadCommand);
    if (g_gsProf.enabled)
    {
        ++g_gsProf.uploadCalls;
        g_gsProf.uploadUs += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - tUp0).count());
    }
    if (!uploaded)
    {
        if (texture.descriptor != VK_NULL_HANDLE && m_descriptorPool != VK_NULL_HANDLE)
            vkFreeDescriptorSets(m_device, m_descriptorPool, 1u, &texture.descriptor);
        if (texture.view != VK_NULL_HANDLE)
            vkDestroyImageView(m_device, texture.view, nullptr);
        if (texture.image != VK_NULL_HANDLE)
            vkDestroyImage(m_device, texture.image, nullptr);
        if (texture.memory != VK_NULL_HANDLE)
            vkFreeMemory(m_device, texture.memory, nullptr);
        return &m_whiteTexture;
    }
    const auto [it, inserted] = m_textures.emplace(key, texture);
    (void)inserted;
    return &it->second;
}

bool GSVulkanBackend::uploadTexture(GpuTexture &texture,
                                    const std::vector<uint8_t> &rgba,
                                    uint32_t width,
                                    uint32_t height,
                                    VkDescriptorPool descriptorPool,
                                    VkCommandBuffer uploadCommand)
{
    VkImageCreateInfo imageInfo{};
    imageInfo.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;
    imageInfo.imageType = VK_IMAGE_TYPE_2D;
    imageInfo.format = kTargetFormat;
    imageInfo.extent = {width, height, 1u};
    imageInfo.mipLevels = 1u;
    imageInfo.arrayLayers = 1u;
    imageInfo.samples = VK_SAMPLE_COUNT_1_BIT;
    imageInfo.tiling = VK_IMAGE_TILING_OPTIMAL;
    imageInfo.usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT;
    imageInfo.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    imageInfo.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    if (vkCreateImage(m_device, &imageInfo, nullptr, &texture.image) != VK_SUCCESS)
        return false;

    VkMemoryRequirements requirements{};
    vkGetImageMemoryRequirements(m_device, texture.image, &requirements);
    VkMemoryAllocateInfo allocation{};
    allocation.sType = VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;
    allocation.allocationSize = requirements.size;
    allocation.memoryTypeIndex = findMemoryType(requirements.memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    if (allocation.memoryTypeIndex == std::numeric_limits<uint32_t>::max() ||
        vkAllocateMemory(m_device, &allocation, nullptr, &texture.memory) != VK_SUCCESS ||
        vkBindImageMemory(m_device, texture.image, texture.memory, 0u) != VK_SUCCESS)
        return false;

    const VkDeviceSize imageBytes = static_cast<VkDeviceSize>(width) * height * 4u;
    if (!m_stagingMapped || imageBytes > kStagingBufferBytes)
        return false;

    VkDeviceSize alignedOffset = (m_stagingOffset + 15ull) & ~15ull;
    if (uploadCommand != VK_NULL_HANDLE)
    {
        if (alignedOffset + imageBytes > kStagingBufferBytes)
        {
            flushStagingCommandLocked(uploadCommand);
            alignedOffset = 0u;
        }
    }
    else
    {
        alignedOffset = 0u;
    }

    std::memcpy(static_cast<uint8_t *>(m_stagingMapped) + alignedOffset,
                rgba.data(),
                static_cast<size_t>(imageBytes));

    auto recordCopy = [&](VkCommandBuffer command)
    {
        VkImageMemoryBarrier barrier = imageBarrier(texture.image,
                                                    VK_IMAGE_LAYOUT_UNDEFINED,
                                                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                                                    0u,
                                                    VK_ACCESS_TRANSFER_WRITE_BIT);
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0u, 0u, nullptr, 0u, nullptr, 1u, &barrier);
        VkBufferImageCopy region{};
        region.bufferOffset = alignedOffset;
        region.bufferRowLength = 0u;
        region.bufferImageHeight = 0u;
        region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        region.imageOffset = {0, 0, 0};
        region.imageExtent = {width, height, 1u};
        vkCmdCopyBufferToImage(command, m_stagingBuffer, texture.image, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1u, &region);
        barrier = imageBarrier(texture.image,
                               VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                               VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                               VK_ACCESS_TRANSFER_WRITE_BIT,
                               VK_ACCESS_SHADER_READ_BIT);
        vkCmdPipelineBarrier(command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                             0u, 0u, nullptr, 0u, nullptr, 1u, &barrier);
    };

    if (uploadCommand != VK_NULL_HANDLE)
    {
        recordCopy(uploadCommand);
        m_stagingOffset = alignedOffset + imageBytes;
    }
    else
    {
        oneTimeCommand(recordCopy);
    }

    VkImageViewCreateInfo viewInfo{};
    viewInfo.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO;
    viewInfo.image = texture.image;
    viewInfo.viewType = VK_IMAGE_VIEW_TYPE_2D;
    viewInfo.format = kTargetFormat;
    viewInfo.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 1u, 0u, 1u};
    if (vkCreateImageView(m_device, &viewInfo, nullptr, &texture.view) != VK_SUCCESS)
        return false;

    VkDescriptorSetAllocateInfo descriptorInfo{};
    descriptorInfo.sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO;
    descriptorInfo.descriptorPool = descriptorPool;
    descriptorInfo.descriptorSetCount = 1u;
    descriptorInfo.pSetLayouts = &m_descriptorLayout;
    if (vkAllocateDescriptorSets(m_device, &descriptorInfo, &texture.descriptor) != VK_SUCCESS)
        return false;

    VkDescriptorBufferInfo bufferDescriptor{};
    bufferDescriptor.buffer = m_uniformBuffer;
    bufferDescriptor.offset = 0u;
    bufferDescriptor.range = sizeof(Uniforms);
    VkDescriptorImageInfo imageDescriptor{};
    imageDescriptor.sampler = m_sampler;
    imageDescriptor.imageView = texture.view;
    imageDescriptor.imageLayout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    VkWriteDescriptorSet writes[2]{};
    writes[0].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[0].dstSet = texture.descriptor;
    writes[0].dstBinding = 0u;
    writes[0].descriptorCount = 1u;
    writes[0].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER_DYNAMIC;
    writes[0].pBufferInfo = &bufferDescriptor;
    writes[1].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
    writes[1].dstSet = texture.descriptor;
    writes[1].dstBinding = 1u;
    writes[1].descriptorCount = 1u;
    writes[1].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
    writes[1].pImageInfo = &imageDescriptor;
    vkUpdateDescriptorSets(m_device, 2u, writes, 0u, nullptr);

    texture.width = width;
    texture.height = height;
    return true;
}

void GSVulkanBackend::waitForFenceLocked()
{
    if (m_fencePending && m_device != VK_NULL_HANDLE && m_fence != VK_NULL_HANDLE)
    {
        const auto t0 = g_gsProf.enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        vkWaitForFences(m_device, 1u, &m_fence, VK_TRUE, UINT64_MAX);
        m_fencePending = false;
        if (g_gsProf.enabled)
        {
            ++g_gsProf.fenceWaitCalls;
            g_gsProf.fenceWaitUs += static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
        }
    }
}

void GSVulkanBackend::flushPendingLocked()
{
    if (!m_ready || m_pending.empty())
        return;
    g_gsProf.initIfNeeded();
    ++g_gsProf.flushCalls;
    const auto t0 = g_gsProf.enabled ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    executePendingLocked(nullptr);
    if (g_gsProf.enabled)
    {
        g_gsProf.execUs += static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - t0).count());
        g_gsProf.maybeReport(m_textures.size());
    }
}

void GSVulkanBackend::executePendingLocked(const ReadbackRequest *readback)
{
    // [kimikiss-recomp] Wait on the prior async submit before touching shared
    // command/vertex/uniform/staging buffers, so mid-frame flushes overlap GPU
    // execution with CPU VRAM uploads and guest code.
    waitForFenceLocked();

    if (m_targetsNeedRecreate && m_presentOptions.internalScale != m_internalScale)
    {
        (void)recreateTargetsForScaleLocked(m_presentOptions.internalScale);
    }

    const uint32_t scale = m_internalScale;
    const uint32_t targetW = targetPixelWidth();
    const uint32_t targetH = targetPixelHeight();

    if (readback != nullptr && scale > 1u)
    {
        (void)ensureReadbackBlitImageLocked();
    }

    static const char *targetDumpPath = std::getenv("PS2X_DUMP_TARGET");
    const bool dumpFullTarget = readback != nullptr && readback->dumpFullTarget && targetDumpPath != nullptr;
    constexpr VkDeviceSize kFullTargetOffset =
        static_cast<VkDeviceSize>(kDisplayWidth) * kDisplayHeight * 4u;

    if (m_textures.size() > kMaxDynamicTextures)
        destroyTextures();

    vkResetCommandBuffer(m_command, 0u);
    VkCommandBufferBeginInfo begin{};
    begin.sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    begin.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    vkBeginCommandBuffer(m_command, &begin);
    m_stagingOffset = 0u;
    uploadAtlasRegionsLocked(m_command);

    std::vector<OpRecord> &ops = m_opsScratch;
    ops.clear();
    if (ops.capacity() < m_pending.size())
        ops.reserve(m_pending.size());
    std::vector<Vertex> &vertices = m_verticesScratch;
    vertices.clear();
    if (vertices.capacity() < m_pending.size() * 6u)
        vertices.reserve(m_pending.size() * 6u);
    uint32_t uniformCount = 0u;

    for (const PendingCommand &command : m_pending)
    {
        if (command.kind == PendingCommand::Kind::Clear)
        {
            const uint32_t x0 = std::min<uint32_t>(command.clearContext.scissor.x0, kTargetWidth - 1u);
            const uint32_t y0 = std::min<uint32_t>(command.clearContext.scissor.y0, kTargetHeight - 1u);
            const uint32_t x1 = std::min<uint32_t>(std::max<uint32_t>(command.clearContext.scissor.x1, x0), kTargetWidth - 1u);
            const uint32_t y1 = std::min<uint32_t>(std::max<uint32_t>(command.clearContext.scissor.y1, y0), kTargetHeight - 1u);

            uint32_t rgba = command.clearColor;
            if ((command.clearContext.fba & 1ull) != 0ull && command.clearContext.frame.psm != GS_PSM_CT24)
                rgba |= 0x80000000u;

            GpuTarget *clearTarget = getOrCreateTarget(command.clearContext.frame.fbp, m_command);
            if (clearTarget == nullptr)
                continue;
            clearTarget->anime4kDirty = true;
            if (x0 == 0u && y0 == 0u && x1 >= 511u && y1 >= 447u)
            {
                clearTarget->contentMaxX = 0u;
                clearTarget->contentMaxY = 0u;
            }

            OpRecord op{};
            op.isClear = true;
            op.fbp = command.clearContext.frame.fbp;
            op.clearAttachment.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
            op.clearAttachment.colorAttachment = 0u;
            op.clearAttachment.clearValue.color.float32[0] = static_cast<float>(rgba & 0xFFu) / 255.0f;
            op.clearAttachment.clearValue.color.float32[1] = static_cast<float>((rgba >> 8u) & 0xFFu) / 255.0f;
            op.clearAttachment.clearValue.color.float32[2] = static_cast<float>((rgba >> 16u) & 0xFFu) / 255.0f;
            op.clearAttachment.clearValue.color.float32[3] = static_cast<float>((rgba >> 24u) & 0xFFu) / 255.0f;
            op.clearRect.rect = {{static_cast<int32_t>(x0 * scale), static_cast<int32_t>(y0 * scale)},
                                 {(x1 - x0 + 1u) * scale, (y1 - y0 + 1u) * scale}};
            op.clearRect.baseArrayLayer = 0u;
            op.clearRect.layerCount = 1u;
            ops.push_back(op);
            continue;
        }

        const GSPrimitiveBatch &batch = command.batch;
        const GSDrawState &state = batch.state;
        const auto &ctx = state.context;

        // [kimikiss-recomp] Opt-in draw-state signature trace (PS2X_TRACE_GS_SUMMARY=1)
        // to inspect unique FBP / TBP0 / ALPHA / TEST / PRIM combinations live.
        static const bool traceSummary = std::getenv("PS2X_TRACE_GS_SUMMARY") != nullptr;
        if (traceSummary)
        {
            static std::unordered_map<uint64_t, uint32_t> s_seen;
            const uint64_t sig =
                (static_cast<uint64_t>(ctx.frame.fbp & 0x1FFu)) |
                (static_cast<uint64_t>(state.prim.type & 0x7u) << 9u) |
                (static_cast<uint64_t>(state.prim.tme ? 1u : 0u) << 12u) |
                (static_cast<uint64_t>(state.prim.abe ? 1u : 0u) << 13u) |
                (static_cast<uint64_t>(state.prim.fst ? 1u : 0u) << 14u) |
                (static_cast<uint64_t>(ctx.tex0.tbp0 & 0x3FFFu) << 15u) |
                (static_cast<uint64_t>(ctx.tex0.psm & 0x3Fu) << 29u) |
                (static_cast<uint64_t>(ctx.alpha & 0xFFu) << 35u) |
                (static_cast<uint64_t>((ctx.alpha >> 32u) & 0xFFu) << 43u) |
                (static_cast<uint64_t>(ctx.test & 0x3FFu) << 51u);
            auto &cnt = s_seen[sig];
            ++cnt;
            if (cnt == 1u && s_seen.size() <= 160u)
            {
                std::fprintf(stderr,
                             "[gs-sum] #%zu fbp=0x%X(%u) fbw=%u fpsm=%u prim=%u tme=%d abe=%d fst=%d lin=%d "
                             "alpha=0x%02llX(fix=0x%02llX) test=0x%llX clamp=0x%llX tbp0=0x%X(p=%u) tbw=%u tpsm=%u %ux%u "
                             "cbp=0x%X tcc=%u tfx=%u v0=(%.2f,%.2f uv=%u,%u) v1=(%.2f,%.2f uv=%u,%u) rgba=%u,%u,%u,%u\n",
                             s_seen.size(),
                             ctx.frame.fbp, ctx.frame.fbp, ctx.frame.fbw, ctx.frame.psm,
                             static_cast<uint32_t>(state.prim.type),
                             state.prim.tme ? 1 : 0, state.prim.abe ? 1 : 0, state.prim.fst ? 1 : 0,
                             state.linearFilter ? 1 : 0,
                             static_cast<unsigned long long>(ctx.alpha & 0xFFu),
                             static_cast<unsigned long long>((ctx.alpha >> 32u) & 0xFFu),
                             static_cast<unsigned long long>(ctx.test),
                             static_cast<unsigned long long>(ctx.clamp),
                             ctx.tex0.tbp0, ctx.tex0.tbp0 >> 5u, ctx.tex0.tbw, ctx.tex0.psm,
                             state.textureWidth, state.textureHeight,
                             ctx.tex0.cbp, ctx.tex0.tcc, ctx.tex0.tfx,
                             batch.vertices[0].x - (static_cast<int>(ctx.xyoffset.ofx) >> 4),
                             batch.vertices[0].y - (static_cast<int>(ctx.xyoffset.ofy) >> 4),
                             batch.vertices[0].u, batch.vertices[0].v,
                             batch.vertices[1].x - (static_cast<int>(ctx.xyoffset.ofx) >> 4),
                             batch.vertices[1].y - (static_cast<int>(ctx.xyoffset.ofy) >> 4),
                             batch.vertices[1].u, batch.vertices[1].v,
                             batch.vertices[1].r, batch.vertices[1].g, batch.vertices[1].b, batch.vertices[1].a);
                std::fflush(stderr);
            }
        }

        // Z-test NEVER draws nothing at all.
        if (((ctx.test >> 17u) & 3u) == 0u)
            continue;
        if (batch.vertexCount < 2u)
            continue;

        const uint32_t scissorX0 = std::min<uint32_t>(std::max<int32_t>(static_cast<int32_t>(ctx.scissor.x0), 0), kTargetWidth - 1u);
        const uint32_t scissorY0 = std::min<uint32_t>(std::max<int32_t>(static_cast<int32_t>(ctx.scissor.y0), 0), kTargetHeight - 1u);
        const uint32_t scissorX1 = std::min<uint32_t>(std::max<int32_t>(static_cast<int32_t>(ctx.scissor.x1), 0), kTargetWidth - 1u);
        const uint32_t scissorY1 = std::min<uint32_t>(std::max<int32_t>(static_cast<int32_t>(ctx.scissor.y1), 0), kTargetHeight - 1u);
        if (scissorX1 < scissorX0 || scissorY1 < scissorY0)
            continue;

        if (vertices.size() + 6u > kMaxVertices || uniformCount >= kMaxDraws)
        {
            static bool logged = false;
            if (!logged)
            {
                std::fprintf(stderr, "[gs-vulkan] per-frame draw limit reached; dropping primitives\n");
                logged = true;
            }
            break;
        }

        const int ofx = static_cast<int>(ctx.xyoffset.ofx) >> 4;
        const int ofy = static_cast<int>(ctx.xyoffset.ofy) >> 4;
        const float texW = static_cast<float>(std::max<uint32_t>(1u, state.textureWidth));
        const float texH = static_cast<float>(std::max<uint32_t>(1u, state.textureHeight));
        const GSVertex &last = batch.vertices[batch.vertexCount - 1u];
        const uint32_t firstVertex = static_cast<uint32_t>(vertices.size());

        auto flatColor = [&](const GSVertex &vertex) -> GSVertex
        {
            if (state.prim.iip)
                return vertex;
            GSVertex out = vertex;
            out.r = last.r;
            out.g = last.g;
            out.b = last.b;
            out.a = last.a;
            return out;
        };

        auto textureCoordinate = [&](const GSVertex &vertex) -> std::array<float, 2>
        {
            if (state.prim.fst)
                return {static_cast<float>(vertex.u) / 16.0f / texW,
                        static_cast<float>(vertex.v) / 16.0f / texH};
            const float q = std::fabs(vertex.q) > 1.0e-6f ? std::fabs(vertex.q) : 1.0f;
            return {vertex.s / q,
                    vertex.t / q};
        };

        if (state.prim.type == GS_PRIM_SPRITE && batch.vertexCount >= 2u)
        {
            const GSVertex &v0 = batch.vertices[0];
            const GSVertex &v1 = batch.vertices[1];
            const float rawX0 = std::min(v0.x, v1.x) - static_cast<float>(ofx);
            const float rawY0 = std::min(v0.y, v1.y) - static_cast<float>(ofy);
            const float rawX1 = std::max(v0.x, v1.x) - static_cast<float>(ofx);
            const float rawY1 = std::max(v0.y, v1.y) - static_cast<float>(ofy);
            // [kimikiss-recomp] PS2 GS SPRITE primitives cover integer pixels
            // [ceil(x0), ceil(x1)) x [ceil(y0), ceil(y1)). For nearest-neighbor
            // sprites (lin=0, e.g. FBP=0x110 character compositing which mixes
            // .50 and .00 tile coordinates), snapping to ceil() matches 1x GS
            // hardware coverage and prevents sub-pixel tile seams at >1x scale.
            const bool snapNearestSprite = !state.linearFilter;
            const float x0 = snapNearestSprite ? std::ceil(rawX0) : rawX0;
            const float y0 = snapNearestSprite ? std::ceil(rawY0) : rawY0;
            const float x1 = snapNearestSprite ? std::ceil(rawX1) : rawX1;
            const float y1 = snapNearestSprite ? std::ceil(rawY1) : rawY1;
            const float xEnd = x0 + std::max(1.0f, x1 - x0);
            const float yEnd = y0 + std::max(1.0f, y1 - y0);
            const auto uv0 = textureCoordinate(v0);
            const auto uv1 = textureCoordinate(v1);
            // [kimikiss-recomp] Pair each UV with its screen side: the HW
            // interpolates U0 at X0 -> U1 at X1, so a mirrored sprite
            // (v0.x > v1.x or v0.y > v1.y) must swap the UV sides instead of
            // un-mirroring the image.
            const bool flipU = v0.x > v1.x;
            const bool flipV = v0.y > v1.y;
            float uLeft = flipU ? uv1[0] : uv0[0];
            float uRight = flipU ? uv0[0] : uv1[0];
            float vTop = flipV ? uv1[1] : uv0[1];
            float vBottom = flipV ? uv0[1] : uv1[1];
            // [kimikiss-recomp] For nearest FST=1 sprites at >1x scale, convert
            // PS2 half-texel-center UVs (e.g. 0.5..3.5 or 0.5..79.5) to exact
            // texel-edge bounds (0.0..3.0 or 0.0..80.0) so subpixels at the
            // right/bottom edge of a tile never step +1 texel out of bounds.
            if (snapNearestSprite && state.prim.fst && (state.prim.tme || command.textureOverride) && scale > 1u)
            {
                auto alignNearestAxisUv = [](float &aNorm, float &bNorm, float texDim, float pixSpan)
                {
                    const float a = aNorm * texDim;
                    const float b = bNorm * texDim;
                    if (std::fabs(b - a) < 1.0e-4f)
                        return;
                    const bool aHalf = std::fabs((a - std::floor(a)) - 0.5f) < 0.02f;
                    const bool bHalf = std::fabs((b - std::floor(b)) - 0.5f) < 0.02f;
                    if (!aHalf || !bHalf)
                        return;
                    const float span = std::fabs(b - a);
                    const bool closedEndpoint = (pixSpan > 1.5f) && (std::fabs(span - (pixSpan - 1.0f)) < 0.05f);
                    if (b > a)
                    {
                        const float aEdge = std::floor(a);
                        const float bEdge = closedEndpoint ? (std::floor(b) + 1.0f) : std::floor(b);
                        aNorm = aEdge / texDim;
                        bNorm = bEdge / texDim;
                    }
                    else
                    {
                        const float aEdge = std::floor(a) + 1.0f;
                        const float bEdge = closedEndpoint ? std::floor(b) : (std::floor(b) + 1.0f);
                        aNorm = aEdge / texDim;
                        bNorm = bEdge / texDim;
                    }
                };
                alignNearestAxisUv(uLeft, uRight, texW, xEnd - x0);
                alignNearestAxisUv(vTop, vBottom, texH, yEnd - y0);
            }
            const float fog = static_cast<float>(v1.fog) / 255.0f;

            const auto add = [&](float x, float y, float u, float v)
            {
                Vertex vertex{};
                vertex.x = x;
                vertex.y = y;
                vertex.u = u;
                vertex.v = v;
                vertex.r = v1.r;
                vertex.g = v1.g;
                vertex.b = v1.b;
                vertex.a = v1.a;
                vertex.fog = fog;
                vertices.push_back(vertex);
            };

            add(x0, y0, uLeft, vTop);
            add(xEnd, y0, uRight, vTop);
            add(xEnd, yEnd, uRight, vBottom);
            add(x0, y0, uLeft, vTop);
            add(xEnd, yEnd, uRight, vBottom);
            add(x0, yEnd, uLeft, vBottom);
        }
        else if (batch.vertexCount >= 3u)
        {
            for (uint32_t i = 0u; i < 3u; ++i)
            {
                const GSVertex vertex = flatColor(batch.vertices[i]);
                const auto uv = textureCoordinate(vertex);
                Vertex out{};
                out.x = vertex.x - static_cast<float>(ofx);
                out.y = vertex.y - static_cast<float>(ofy);
                out.u = uv[0];
                out.v = uv[1];
                out.r = vertex.r;
                out.g = vertex.g;
                out.b = vertex.b;
                out.a = vertex.a;
                out.fog = static_cast<float>(vertex.fog) / 255.0f;
                vertices.push_back(out);
            }
        }
        else
        {
            continue;
        }

        GpuTarget *dstTarget = getOrCreateTarget(ctx.frame.fbp, m_command);
        if (dstTarget == nullptr)
        {
            vertices.resize(firstVertex);
            continue;
        }
        dstTarget->hasGpuContent = true;
        dstTarget->anime4kDirty = true;
        dstTarget->contentMaxX = std::max(dstTarget->contentMaxX, scissorX1 + 1u);
        dstTarget->contentMaxY = std::max(dstTarget->contentMaxY, scissorY1 + 1u);

        uint32_t sampledTargetFbp = 0u;
        GpuTarget *sampledTarget = command.textureOverride
                                       ? nullptr
                                       : findGpuTargetForTextureLocked(state, sampledTargetFbp);
        const bool useAnime4KChar = (sampledTarget != nullptr) &&
                                    (m_presentOptions.anime4kMode == GSAnime4KMode::Characters) &&
                                    (sampledTarget->presentDescriptor != VK_NULL_HANDLE) &&
                                    ensureAnime4KResourcesLocked();
        GpuTexture *texture = nullptr;
        VkDescriptorSet descriptor = m_whiteTexture.descriptor;
        if (useAnime4KChar)
        {
            descriptor = m_anime4kCharDrawDescriptor;
        }
        else if (sampledTarget != nullptr)
        {
            descriptor = sampledTarget->drawTextureDescriptor;
        }
        else
        {
            texture = command.textureOverride
                          ? command.textureOverride
                          : getTexture(batch, m_command);
            descriptor = texture ? texture->descriptor : m_whiteTexture.descriptor;
        }

        Uniforms uniforms{};
        uniforms.targetWidth = static_cast<float>(kTargetWidth);
        uniforms.targetHeight = static_cast<float>(kTargetHeight);
        uniforms.textureWidth = useAnime4KChar
                                    ? static_cast<float>(kTargetWidth * 2u)
                                    : (sampledTarget ? static_cast<float>(targetW) : texW);
        uniforms.textureHeight = useAnime4KChar
                                     ? static_cast<float>(kTargetHeight * 2u)
                                     : (sampledTarget ? static_cast<float>(targetH) : texH);
        uniforms.tme = (state.prim.tme || command.textureOverride) ? 1 : 0;
        uniforms.tcc = (state.prim.tme || command.textureOverride) ? (ctx.tex0.tcc ? 1 : 0) : 0;
        uniforms.tfx = (state.prim.tme || command.textureOverride) ? (ctx.tex0.tfx & 3) : 0;
        uniforms.ate = (ctx.test & 1u) != 0u ? 1 : 0;
        uniforms.atst = static_cast<int32_t>((ctx.test >> 1u) & 7u);
        uniforms.aref = static_cast<float>((ctx.test >> 4u) & 0xFFu);
        uniforms.fge = state.prim.fge ? 1 : 0;
        uniforms.fogR = static_cast<float>(state.fogR) / 255.0f;
        uniforms.fogG = static_cast<float>(state.fogG) / 255.0f;
        uniforms.fogB = static_cast<float>(state.fogB) / 255.0f;
        uniforms.linearFilter = state.linearFilter ? 1 : 0;
        uniforms.wrapU = static_cast<int32_t>(ctx.clamp & 0x3u);
        uniforms.wrapV = static_cast<int32_t>((ctx.clamp >> 2u) & 0x3u);
        uniforms.minU = static_cast<int32_t>((ctx.clamp >> 4u) & 0x3FFu);
        uniforms.maxU = static_cast<int32_t>((ctx.clamp >> 14u) & 0x3FFu);
        uniforms.minV = static_cast<int32_t>((ctx.clamp >> 24u) & 0x3FFu);
        uniforms.maxV = static_cast<int32_t>((ctx.clamp >> 34u) & 0x3FFu);
        const uint32_t sampledScale = useAnime4KChar ? 2u : scale;
        if (sampledTarget != nullptr && sampledScale > 1u)
        {
            const int32_t scaleI = static_cast<int32_t>(sampledScale);
            if (uniforms.wrapU == 2)
            {
                uniforms.minU *= scaleI;
                uniforms.maxU = (uniforms.maxU + 1) * scaleI - 1;
            }
            if (uniforms.wrapV == 2)
            {
                uniforms.minV *= scaleI;
                uniforms.maxV = (uniforms.maxV + 1) * scaleI - 1;
            }
        }
        uniforms.texAlphaScale = sampledTarget ? (128.0f / 255.0f) : 1.0f;
        uniforms.alphaBlendScale = 255.0f / 128.0f;
        uniforms.vertexShift = 0.46875f / static_cast<float>(scale);

        const uint32_t uniformIndex = uniformCount++;
        std::memcpy(static_cast<uint8_t *>(m_uniformMapped) + static_cast<size_t>(uniformIndex) * kUniformStride,
                    &uniforms, sizeof(uniforms));

        const uint64_t alphaReg = ctx.alpha;
        const uint32_t asel = static_cast<uint32_t>(alphaReg & 3u);
        const uint32_t bsel = static_cast<uint32_t>((alphaReg >> 2u) & 3u);
        const uint32_t csel = static_cast<uint32_t>((alphaReg >> 4u) & 3u);
        const uint32_t dsel = static_cast<uint32_t>((alphaReg >> 6u) & 3u);
        const uint8_t alphaFix = static_cast<uint8_t>((alphaReg >> 32u) & 0xFFu);

        const bool pabeDisables = state.pabe && (last.a & 0x80u) == 0u;
        VkPipeline pipeline = m_pipelineOpaque;
        float blendConstant = 1.0f;
        if (state.prim.abe && !pabeDisables)
        {
            if (asel == 1u && bsel == 0u && csel == 1u && dsel == 0u)
            {
                // ALPHA=0x11: (Cd - Cs)*Ad + Cs (front-to-back character compositing)
                pipeline = m_pipelineUnder;
            }
            else if (asel == 0u && bsel == 2u && csel == 0u && dsel == 1u)
            {
                // ALPHA=0x48: (Cs - 0)*As + Cd (additive with source alpha)
                pipeline = m_pipelineAdditive;
            }
            else if (asel == 0u && bsel == 2u && csel == 2u && dsel == 1u)
            {
                // ALPHA=0x68: (Cs - 0)*FIX + Cd (additive with constant alpha)
                pipeline = m_pipelineAdditiveConst;
                blendConstant = std::min(static_cast<float>(alphaFix) / 128.0f, 1.0f);
            }
            else if (asel == 0u && bsel == 1u && csel == 2u && dsel == 1u)
            {
                // ALPHA=0x64: (Cs - Cd)*FIX + Cd (constant alpha)
                pipeline = m_pipelineConstantAlpha;
                blendConstant = std::min(static_cast<float>(alphaFix) / 128.0f, 1.0f);
            }
            else if (asel == 2u && bsel == 0u && csel == 0u && dsel == 1u)
            {
                // ALPHA=0x42: (0 - Cs)*As + Cd (subtractive)
                pipeline = m_pipelineSubtractive;
            }
            else
            {
                pipeline = m_pipelineAlpha;
            }
        }

        OpRecord op{};
        op.isClear = false;
        op.fbp = ctx.frame.fbp;
        op.firstVertex = firstVertex;
        op.vertexCount = static_cast<uint32_t>(vertices.size()) - firstVertex;
        op.uniformIndex = uniformIndex;
        op.descriptor = descriptor;
        op.pipeline = pipeline;
        op.blendConstant = blendConstant;
        op.scissor = {{static_cast<int32_t>(scissorX0 * scale), static_cast<int32_t>(scissorY0 * scale)},
                      {(scissorX1 - scissorX0 + 1u) * scale, (scissorY1 - scissorY0 + 1u) * scale}};
        op.sampledTargetFbp = sampledTargetFbp;
        op.hasSampledTarget = (sampledTarget != nullptr);
        op.useAnime4KChar = useAnime4KChar;
        ops.push_back(op);
    }

    GpuTarget *displayTarget = nullptr;
    if (readback != nullptr)
        displayTarget = getOrCreateTarget(readback->displayFbp, m_command);

    if (!vertices.empty())
        std::memcpy(m_vertexMapped, vertices.data(), vertices.size() * sizeof(Vertex));

    std::array<uint32_t, 16> renderedFbps{};
    size_t renderedFbpCount = 0u;
    size_t opIndex = 0u;
    while (opIndex < ops.size())
    {
        const uint32_t currentFbp = ops[opIndex].fbp;
        GpuTarget &target = m_targets.at(currentFbp);
        bool alreadyRendered = false;
        for (size_t i = 0u; i < renderedFbpCount; ++i)
        {
            if (renderedFbps[i] == currentFbp)
            {
                alreadyRendered = true;
                break;
            }
        }
        if (!alreadyRendered && renderedFbpCount < renderedFbps.size())
            renderedFbps[renderedFbpCount++] = currentFbp;
        if (alreadyRendered)
        {
            const VkImageMemoryBarrier passBarrier = imageBarrier(
                target.image,
                VK_IMAGE_LAYOUT_GENERAL,
                VK_IMAGE_LAYOUT_GENERAL,
                VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT,
                VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
            vkCmdPipelineBarrier(m_command,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                 VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                 0u, 0u, nullptr, 0u, nullptr, 1u, &passBarrier);
        }

        // [kimikiss-recomp] Synchronize any offscreen GPU target (e.g. FBP=0x110
        // character composite buffer) before sampling it inside this render pass,
        // and run Anime4K CNN 2x upscaling when Characters mode is enabled.
        std::array<uint32_t, 8> sampledFbps{};
        size_t sampledFbpCount = 0u;
        for (size_t scan = opIndex; scan < ops.size() && ops[scan].fbp == currentFbp; ++scan)
        {
            if (!ops[scan].hasSampledTarget)
                continue;
            const uint32_t sf = ops[scan].sampledTargetFbp;
            const bool wantA4k = ops[scan].useAnime4KChar;
            bool seen = false;
            for (size_t j = 0u; j < sampledFbpCount; ++j)
            {
                if (sampledFbps[j] == sf)
                {
                    seen = true;
                    break;
                }
            }
            if (!seen && sampledFbpCount < sampledFbps.size())
            {
                sampledFbps[sampledFbpCount++] = sf;
                auto sit = m_targets.find(sf);
                if (sit != m_targets.end() && sit->second.image != VK_NULL_HANDLE)
                {
                    const VkImageMemoryBarrier sampleBarrier = imageBarrier(
                        sit->second.image,
                        VK_IMAGE_LAYOUT_GENERAL,
                        VK_IMAGE_LAYOUT_GENERAL,
                        VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                        VK_ACCESS_SHADER_READ_BIT);
                    vkCmdPipelineBarrier(m_command,
                                         VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                         VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                         0u, 0u, nullptr, 0u, nullptr, 1u, &sampleBarrier);

                    if (wantA4k && m_anime4kReady &&
                        (sit->second.anime4kDirty || !m_anime4kCharValid || m_anime4kCharFbp != sf))
                    {
                        const uint32_t rawMaxX = sit->second.contentMaxX ? sit->second.contentMaxX : kTargetWidth;
                        const uint32_t rawMaxY = sit->second.contentMaxY ? sit->second.contentMaxY : kTargetHeight;
                        const uint32_t activeW = std::clamp<uint32_t>((rawMaxX + 63u) & ~63u, 64u, kTargetWidth);
                        const uint32_t activeH = std::clamp<uint32_t>((rawMaxY + 63u) & ~63u, 64u, kTargetHeight);
                        recordAnime4KPassLocked(m_command, sit->second, /*isCharMode=*/true,
                                                0.0f, 0.0f,
                                                static_cast<float>(activeW * scale),
                                                static_cast<float>(activeH * scale),
                                                activeW, activeH);
                        const VkImageMemoryBarrier charToSample = imageBarrier(
                            m_anime4kCharOut.image,
                            VK_IMAGE_LAYOUT_GENERAL,
                            VK_IMAGE_LAYOUT_GENERAL,
                            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT,
                            VK_ACCESS_SHADER_READ_BIT);
                        vkCmdPipelineBarrier(m_command,
                                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                                             VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                             0u, 0u, nullptr, 0u, nullptr, 1u, &charToSample);
                        sit->second.anime4kDirty = false;
                        m_anime4kCharValid = true;
                        m_anime4kCharFbp = sf;
                    }
                }
            }
        }

        VkRenderPassBeginInfo renderBegin{};
        renderBegin.sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO;
        renderBegin.renderPass = m_renderPass;
        renderBegin.framebuffer = target.framebuffer;
        renderBegin.renderArea = {{0, 0}, {targetW, targetH}};
        vkCmdBeginRenderPass(m_command, &renderBegin, VK_SUBPASS_CONTENTS_INLINE);

        VkViewport drawViewport{};
        drawViewport.x = 0.0f;
        drawViewport.y = 0.0f;
        drawViewport.width = static_cast<float>(targetW);
        drawViewport.height = static_cast<float>(targetH);
        drawViewport.minDepth = 0.0f;
        drawViewport.maxDepth = 1.0f;
        vkCmdSetViewport(m_command, 0u, 1u, &drawViewport);

        const float defaultBlendConstants[4] = {1.0f, 1.0f, 1.0f, 1.0f};
        vkCmdSetBlendConstants(m_command, defaultBlendConstants);

        while (opIndex < ops.size() && ops[opIndex].fbp == currentFbp)
        {
            const OpRecord &op = ops[opIndex++];
            if (op.isClear)
            {
                vkCmdClearAttachments(m_command, 1u, &op.clearAttachment, 1u, &op.clearRect);
                continue;
            }
            vkCmdBindPipeline(m_command, VK_PIPELINE_BIND_POINT_GRAPHICS, op.pipeline);
            vkCmdSetScissor(m_command, 0u, 1u, &op.scissor);
            const float blendConstants[4] = {op.blendConstant, op.blendConstant, op.blendConstant, op.blendConstant};
            vkCmdSetBlendConstants(m_command, blendConstants);
            const VkDeviceSize vertexOffset = static_cast<VkDeviceSize>(op.firstVertex) * sizeof(Vertex);
            const VkBuffer vertexBuffer = m_vertexBuffer;
            vkCmdBindVertexBuffers(m_command, 0u, 1u, &vertexBuffer, &vertexOffset);
            const uint32_t uniformOffset = op.uniformIndex * kUniformStride;
            vkCmdBindDescriptorSets(m_command, VK_PIPELINE_BIND_POINT_GRAPHICS, m_pipelineLayout,
                                    0u, 1u, &op.descriptor, 1u, &uniformOffset);
            vkCmdDraw(m_command, op.vertexCount, 1u, 0u, 0u);
        }

        vkCmdEndRenderPass(m_command);
        target.anime4kDirty = true;
    }

    if (readback != nullptr && displayTarget != nullptr)
    {
        const uint32_t width = std::clamp<uint32_t>(readback->width, 1u, kDisplayWidth);
        const uint32_t height = std::clamp<uint32_t>(readback->height, 1u, kDisplayHeight);
        const uint32_t originX = std::min<uint32_t>(readback->originX, kTargetWidth - width);
        const uint32_t originY = std::min<uint32_t>(readback->originY, kTargetHeight - height);

        VkImageMemoryBarrier toTransfer = imageBarrier(displayTarget->image,
                                                       VK_IMAGE_LAYOUT_GENERAL,
                                                       VK_IMAGE_LAYOUT_GENERAL,
                                                       VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                                                       VK_ACCESS_TRANSFER_READ_BIT);
        vkCmdPipelineBarrier(m_command,
                             VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                             VK_PIPELINE_STAGE_TRANSFER_BIT,
                             0u, 0u, nullptr, 0u, nullptr, 1u, &toTransfer);

        VkImage readbackSourceImage = displayTarget->image;
        if (scale > 1u && m_readbackBlitImage != VK_NULL_HANDLE)
        {
            const VkImageMemoryBarrier blitDstBarrier = imageBarrier(
                m_readbackBlitImage, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_ACCESS_TRANSFER_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_TRANSFER_WRITE_BIT);
            vkCmdPipelineBarrier(m_command,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0u, 0u, nullptr, 0u, nullptr, 1u, &blitDstBarrier);

            VkImageBlit blit{};
            blit.srcSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            blit.dstSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            if (dumpFullTarget)
            {
                blit.srcOffsets[0] = {0, 0, 0};
                blit.srcOffsets[1] = {static_cast<int32_t>(targetW), static_cast<int32_t>(targetH), 1};
                blit.dstOffsets[0] = {0, 0, 0};
                blit.dstOffsets[1] = {static_cast<int32_t>(kTargetWidth), static_cast<int32_t>(kTargetHeight), 1};
            }
            else
            {
                blit.srcOffsets[0] = {static_cast<int32_t>(originX * scale), static_cast<int32_t>(originY * scale), 0};
                blit.srcOffsets[1] = {static_cast<int32_t>((originX + width) * scale),
                                      static_cast<int32_t>((originY + height) * scale), 1};
                blit.dstOffsets[0] = {static_cast<int32_t>(originX), static_cast<int32_t>(originY), 0};
                blit.dstOffsets[1] = {static_cast<int32_t>(originX + width), static_cast<int32_t>(originY + height), 1};
            }
            vkCmdBlitImage(m_command,
                           displayTarget->image, VK_IMAGE_LAYOUT_GENERAL,
                           m_readbackBlitImage, VK_IMAGE_LAYOUT_GENERAL,
                           1u, &blit, VK_FILTER_LINEAR);

            const VkImageMemoryBarrier blitSrcBarrier = imageBarrier(
                m_readbackBlitImage, VK_IMAGE_LAYOUT_GENERAL, VK_IMAGE_LAYOUT_GENERAL,
                VK_ACCESS_TRANSFER_WRITE_BIT,
                VK_ACCESS_TRANSFER_READ_BIT);
            vkCmdPipelineBarrier(m_command,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 VK_PIPELINE_STAGE_TRANSFER_BIT,
                                 0u, 0u, nullptr, 0u, nullptr, 1u, &blitSrcBarrier);
            readbackSourceImage = m_readbackBlitImage;
        }

        VkBufferImageCopy copy{};
        copy.bufferOffset = 0u;
        copy.bufferRowLength = 0u;
        copy.bufferImageHeight = 0u;
        copy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
        copy.imageOffset = {static_cast<int32_t>(originX), static_cast<int32_t>(originY), 0};
        copy.imageExtent = {width, height, 1u};
        vkCmdCopyImageToBuffer(m_command, readbackSourceImage, VK_IMAGE_LAYOUT_GENERAL, m_readbackBuffer, 1u, &copy);

        if (dumpFullTarget)
        {
            VkBufferImageCopy fullCopy{};
            fullCopy.bufferOffset = kFullTargetOffset;
            fullCopy.bufferRowLength = 0u;
            fullCopy.bufferImageHeight = 0u;
            fullCopy.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0u, 0u, 1u};
            fullCopy.imageOffset = {0, 0, 0};
            fullCopy.imageExtent = {kTargetWidth, kTargetHeight, 1u};
            vkCmdCopyImageToBuffer(m_command, readbackSourceImage, VK_IMAGE_LAYOUT_GENERAL, m_readbackBuffer, 1u, &fullCopy);
        }

        VkBufferMemoryBarrier hostBarrier{};
        hostBarrier.sType = VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER;
        hostBarrier.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        hostBarrier.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        hostBarrier.srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        hostBarrier.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
        hostBarrier.buffer = m_readbackBuffer;
        hostBarrier.offset = 0u;
        hostBarrier.size = VK_WHOLE_SIZE;
        vkCmdPipelineBarrier(m_command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT,
                             0u, 0u, nullptr, 1u, &hostBarrier, 0u, nullptr);

        VkImageMemoryBarrier toDraw = imageBarrier(displayTarget->image,
                                                   VK_IMAGE_LAYOUT_GENERAL,
                                                   VK_IMAGE_LAYOUT_GENERAL,
                                                   VK_ACCESS_TRANSFER_READ_BIT,
                                                   VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT);
        vkCmdPipelineBarrier(m_command, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT,
                             0u, 0u, nullptr, 0u, nullptr, 1u, &toDraw);
    }

    vkEndCommandBuffer(m_command);

    vkResetFences(m_device, 1u, &m_fence);
    VkSubmitInfo submit{};
    submit.sType = VK_STRUCTURE_TYPE_SUBMIT_INFO;
    submit.commandBufferCount = 1u;
    submit.pCommandBuffers = &m_command;
    vkQueueSubmit(m_queue, 1u, &submit, m_fence);
    m_fencePending = true;
    if (readback != nullptr)
        waitForFenceLocked();

    if (dumpFullTarget && m_readbackMapped)
    {
        const uint8_t *full = static_cast<const uint8_t *>(m_readbackMapped) + kFullTargetOffset;
        std::vector<uint8_t> pixels(full, full + static_cast<size_t>(kTargetWidth) * kTargetHeight * 4u);
        char dumpName[512];
        std::snprintf(dumpName, sizeof(dumpName), "%s.%llu.bmp", targetDumpPath,
                      static_cast<unsigned long long>(m_presentCount));
        writeTestBmp(dumpName, pixels, kTargetWidth, kTargetHeight);
        std::fprintf(stderr, "[gs-vulkan] target dump %s (%ux%u) at present %llu\n",
                     dumpName, kTargetWidth, kTargetHeight,
                     static_cast<unsigned long long>(m_presentCount));
    }

    m_pending.clear();
    m_vertices.clear();
    m_pendingReadPages.fill(0ull);
    m_pendingClutBlockCount = 0u;
    m_pendingClutOverflow = false;
    m_atlasCursorX = 0u;
    m_atlasCursorY = 0u;
    m_atlasRowHeight = 0u;
    m_atlasCpuBytes.clear();
    m_atlasUploads.clear();
    if (g_gsProf.enabled)
        g_gsProf.maybeReport(m_textures.size());
}
