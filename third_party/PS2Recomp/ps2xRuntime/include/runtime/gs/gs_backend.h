#pragma once

#include "runtime/gs/gs_types.h"

#include <cstdint>
#include <functional>
#include <vector>

class GSRasterBackend
{
public:
    virtual ~GSRasterBackend() = default;

    // False when the backend could not create its host resources; the GS
    // frontend then falls back to the CPU rasterizer.
    [[nodiscard]] virtual bool Ready() const noexcept { return true; }

    // [kimikiss-recomp] Optional direct Vulkan swapchain presentation hooks.
    virtual void SetHostWindow(void *glfwWindow) { (void)glfwWindow; }
    [[nodiscard]] virtual bool HasSwapchain() const noexcept { return false; }
    virtual bool GetVulkanImGuiContextInfo(GSVulkanImGuiContextInfo &outInfo) const
    {
        (void)outInfo;
        return false;
    }
    virtual void SetPresentOptions(const GSPresentOptions &options)
    {
        m_defaultPresentOptions = options;
        m_defaultPresentOptions.internalScale = 1u;
        m_defaultPresentOptions.cropBiasY = (options.cropBiasY < 0.0f) ? 0.0f : (options.cropBiasY > 1.0f ? 1.0f : options.cropBiasY);
        m_defaultPresentOptions.scanlineIntensity = (options.scanlineIntensity < 0.0f) ? 0.0f : (options.scanlineIntensity > 1.0f ? 1.0f : options.scanlineIntensity);
        m_defaultPresentOptions.linearFilter = (options.filterMode != GSPresentFilterMode::Nearest);
    }
    virtual GSPresentOptions GetPresentOptions() const { return m_defaultPresentOptions; }
    virtual bool PresentSwapchain(const GSPresentationRequest &request,
                                  const std::function<void(void *vkCommandBuffer)> &overlayCallback,
                                  uint32_t *outWidth = nullptr,
                                  uint32_t *outHeight = nullptr,
                                  uint32_t *outDisplayFbp = nullptr)
    {
        (void)request;
        (void)overlayCallback;
        (void)outWidth;
        (void)outHeight;
        (void)outDisplayFbp;
        return false;
    }
    virtual void WaitIdle() {}
    virtual void ShutdownHostPresentation() {}

    virtual void Initialize(uint8_t *vram, uint32_t vramSize) = 0;
    virtual void Reset() = 0;

    virtual void Submit(const GSPrimitiveBatch &batch) = 0;
    virtual void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) = 0;

    virtual void BeginTransfer(const GSTransferCommand &command) = 0;
    virtual void UploadImage(const uint8_t *data, uint32_t sizeBytes) = 0;

    virtual void Flush() = 0;
    virtual void TextureFlush() = 0;
    virtual void Sync(GSSyncReason reason) = 0;
    virtual PresentationFrame Present(const GSPresentationRequest &request) = 0;

    virtual bool ClearFramebuffer(const GSContext &context, uint32_t rgba) = 0;
    virtual uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) = 0;

    virtual uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const = 0;
    virtual void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) = 0;
    virtual void SnapshotVram(std::vector<uint8_t> &out) const = 0;
    virtual GSTransferSnapshot GetTransferSnapshot() const = 0;

protected:
    GSPresentOptions m_defaultPresentOptions{};
};
