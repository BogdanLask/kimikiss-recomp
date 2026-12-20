#pragma once

#include "runtime/gs/gs_backend.h"
#include "runtime/gs/gs_cpu_backend.h"

#include <array>
#include <cstdint>
#include <functional>
#include <mutex>
#include <unordered_map>
#include <vector>

#include <vulkan/vulkan.h>

// Vulkan GS backend: keeps all GS memory/transfers in a CPU helper, turns
// sprites/triangles into GPU draws into an offscreen RGBA target, and reads
// the displayed region back for the host presenter. No other graphics API is
// used for GS drawing.
class GSVulkanBackend final : public GSRasterBackend
{
public:
    GSVulkanBackend();
    ~GSVulkanBackend() override;

    [[nodiscard]] bool Ready() const noexcept override;

    // [kimikiss-recomp] Direct Vulkan swapchain presentation overrides.
    void SetHostWindow(void *glfwWindow) override;
    [[nodiscard]] bool HasSwapchain() const noexcept override;
    bool GetVulkanImGuiContextInfo(GSVulkanImGuiContextInfo &outInfo) const override;
    void SetPresentOptions(const GSPresentOptions &options) override;
    GSPresentOptions GetPresentOptions() const override;
    bool PresentSwapchain(const GSPresentationRequest &request,
                          const std::function<void(void *vkCommandBuffer)> &overlayCallback,
                          uint32_t *outWidth = nullptr,
                          uint32_t *outHeight = nullptr,
                          uint32_t *outDisplayFbp = nullptr) override;
    void WaitIdle() override;
    void ShutdownHostPresentation() override;

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void Submit(const GSPrimitiveBatch &batch) override;
    void LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut) override;

    void BeginTransfer(const GSTransferCommand &command) override;
    void UploadImage(const uint8_t *data, uint32_t sizeBytes) override;

    void Flush() override;
    void TextureFlush() override;
    void Sync(GSSyncReason reason) override;
    PresentationFrame Present(const GSPresentationRequest &request) override;

    bool ClearFramebuffer(const GSContext &context, uint32_t rgba) override;
    uint32_t ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes) override;

    uint32_t ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const override;
    void WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value) override;
    void SnapshotVram(std::vector<uint8_t> &out) const override;
    GSTransferSnapshot GetTransferSnapshot() const override;

private:
    static constexpr uint32_t kTargetWidth = 1024u;
    static constexpr uint32_t kTargetHeight = 1024u;
    static constexpr uint32_t kMaxInternalScale = 8u;
    static constexpr uint32_t kDisplayWidth = 640u;
    static constexpr uint32_t kDisplayHeight = 448u;
    static constexpr uint32_t kMaxVertices = 131072u;
    static constexpr uint32_t kMaxDraws = 16384u;
    static constexpr uint32_t kMaxDynamicTextures = 192u;
    static constexpr uint32_t kAtlasSize = 1024u;
    static constexpr uint32_t kUniformStride = 256u;
    static constexpr VkDeviceSize kStagingBufferBytes = 16u * 1024u * 1024u;

    using PageMask = std::array<uint64_t, 8>;

    struct AtlasUpload
    {
        uint32_t dstX = 0u;
        uint32_t dstY = 0u;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint32_t byteOffset = 0u;
    };

    struct GpuTexture
    {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkDescriptorSet descriptor = VK_NULL_HANDLE;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint32_t tbp0 = 0u;
        uint32_t tbw = 0u;
        uint8_t psm = 0u;
        PageMask pixelPageMask{};
        PageMask clutPageMask{};
        PageMask dirtyPages{};
        bool hasDirtyPages = false;
        bool dirty = false;
        uint32_t dirtyMinX = 0u;
        uint32_t dirtyMinY = 0u;
        uint32_t dirtyMaxX = 0u;
        uint32_t dirtyMaxY = 0u;
    };

    struct GpuTarget
    {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkFramebuffer framebuffer = VK_NULL_HANDLE;
        VkDescriptorSet presentDescriptor = VK_NULL_HANDLE;     // [kimikiss-recomp]
        VkDescriptorSet drawTextureDescriptor = VK_NULL_HANDLE; // [kimikiss-recomp] GPU render-target-as-texture feedback
        bool hasGpuContent = false;                             // [kimikiss-recomp]
        bool anime4kDirty = true;                               // [kimikiss-recomp]
        uint32_t contentMaxX = 0u;                              // [kimikiss-recomp] logical 1x content bounds
        uint32_t contentMaxY = 0u;                              // [kimikiss-recomp]
    };

    struct Anime4KSurface
    {
        VkImage image = VK_NULL_HANDLE;
        VkDeviceMemory memory = VK_NULL_HANDLE;
        VkImageView view = VK_NULL_HANDLE;
        VkFramebuffer framebuffer = VK_NULL_HANDLE;
        uint32_t width = 0u;
        uint32_t height = 0u;
    };

    struct PresentPushConstants
    {
        float dispOriginX = 0.0f;
        float dispOriginY = 0.0f;
        float dispWidth = 640.0f;
        float dispHeight = 448.0f;
        float cropOriginX = 0.0f;
        float cropOriginY = 0.0f;
        float cropWidth = 640.0f;
        float cropHeight = 448.0f;
        float invTargetW = 1.0f / 1024.0f;
        float invTargetH = 1.0f / 1024.0f;
        float scanlineIntensity = 0.0f;
        float scanlineCount = 224.0f;
        int32_t fieldMode = 0;
        int32_t filterMode = 1;
        int32_t internalScale = 1;
        int32_t pad0 = 0;
    };

    struct ReadbackRequest
    {
        uint32_t displayFbp = 0u;
        uint32_t width = 640u;
        uint32_t height = 448u;
        uint32_t originX = 0u;
        uint32_t originY = 0u;
        bool dumpFullTarget = false;
    };

    struct PendingCommand
    {
        enum class Kind : uint8_t
        {
            Draw,
            Clear,
        };

        Kind kind = Kind::Draw;
        GSPrimitiveBatch batch{};
        GSContext clearContext{};
        uint32_t clearColor = 0u;
        GpuTexture *textureOverride = nullptr;
    };

    struct Uniforms
    {
        float targetWidth = 0.0f;
        float targetHeight = 0.0f;
        float textureWidth = 1.0f;
        float textureHeight = 1.0f;
        int32_t tme = 0;
        int32_t tcc = 0;
        int32_t tfx = 0;
        int32_t atst = 0;
        float aref = 0.0f;
        float fogR = 0.0f;
        float fogG = 0.0f;
        float fogB = 0.0f;
        float fogFactor = 0.0f;
        int32_t fge = 0;
        int32_t ate = 0;
        int32_t linearFilter = 0;
        int32_t wrapU = 1;
        int32_t wrapV = 1;
        int32_t minU = 0;
        int32_t maxU = 0;
        int32_t minV = 0;
        int32_t maxV = 0;
        float texAlphaScale = 1.0f;
        float alphaBlendScale = 255.0f / 128.0f;
        float vertexShift = 0.46875f;
        float pad1 = 0.0f;
    };

    struct Vertex
    {
        float x = 0.0f;
        float y = 0.0f;
        float u = 0.0f;
        float v = 0.0f;
        uint8_t r = 0;
        uint8_t g = 0;
        uint8_t b = 0;
        uint8_t a = 0;
        float fog = 0.0f;
        float pad = 0.0f;
    };

    bool createDevice();
    bool createRenderPass();
    bool createPipeline();
    bool createBuffers();
    bool createPresentResourcesLocked();
    bool createSwapchainLocked();
    bool createPresentRenderPassAndPipelineLocked();
    void destroySwapchainLocked();
    void destroyPresentResourcesLocked();
    bool ensureAnime4KResourcesLocked();
    void destroyAnime4KResourcesLocked();
    bool createAnime4KSurfaceLocked(Anime4KSurface &surf, uint32_t width, uint32_t height,
                                    VkFormat format, VkRenderPass renderPass);
    void destroyAnime4KSurfaceLocked(Anime4KSurface &surf);
    void recordAnime4KPassLocked(VkCommandBuffer cmd,
                                 const GpuTarget &sourceTarget,
                                 bool isCharMode,
                                 float srcOriginX,
                                 float srcOriginY,
                                 float srcWidth,
                                 float srcHeight,
                                 uint32_t activeW,
                                 uint32_t activeH);
    bool recreateSwapchainLocked();
    [[nodiscard]] uint32_t targetPixelWidth() const noexcept { return kTargetWidth * m_internalScale; }
    [[nodiscard]] uint32_t targetPixelHeight() const noexcept { return kTargetHeight * m_internalScale; }
    bool recreateTargetsForScaleLocked(uint32_t newScale);
    bool ensureReadbackBlitImageLocked();
    void dumpSwapchainImageLocked(uint32_t imageIndex, const char *prefix);
    void injectTestShapesLocked(uint32_t displayFbp);
    void updateTargetPresentDescriptorLocked(GpuTarget &target);
    void updateTargetDrawDescriptorLocked(GpuTarget &target);
    GpuTarget *findGpuTargetForTextureLocked(const GSDrawState &state, uint32_t &outTargetFbp);
    void destroyGpu();
    void destroyTargets();
    void destroyTextures();
    void markTexturesDirtyLocked(const PageMask &writeMask, const GSTransferCommand *xfer);
    bool updateTextureDirtyRectLocked(const GSDrawState &state, GpuTexture &texture, VkCommandBuffer uploadCommand);
    void resolvePendingOverlapLocked(const PageMask &writeMask, const GSTransferCommand *xfer);
    void rebuildPendingReadSetLocked();
    void uploadAtlasRegionsLocked(VkCommandBuffer command);

    uint64_t textureKey(const GSDrawState &state, uint64_t clutHash) const;
    uint64_t resolveClutHashLocked(const GSDrawState &state);
    GpuTexture *getTexture(const GSPrimitiveBatch &batch, VkCommandBuffer uploadCommand);
    GpuTexture *createTexture(const GSDrawState &state, uint64_t key, VkCommandBuffer uploadCommand);
    bool uploadTexture(GpuTexture &texture,
                       const std::vector<uint8_t> &rgba,
                       uint32_t width,
                       uint32_t height,
                       VkDescriptorPool descriptorPool,
                       VkCommandBuffer uploadCommand);
    GpuTarget *getOrCreateTarget(uint32_t fbp, VkCommandBuffer command);

    void flushPendingLocked();
    void executePendingLocked(const ReadbackRequest *readback);
    void waitForFenceLocked();
    void flushStagingCommandLocked(VkCommandBuffer command);
    void oneTimeCommand(const std::function<void(VkCommandBuffer)> &record);
    uint32_t findMemoryType(uint32_t typeBits, VkMemoryPropertyFlags properties) const;

    GSCpuBackend m_memory;

    mutable std::mutex m_mutex;
    bool m_ready = false;
    bool m_initialized = false;

    VkInstance m_instance = VK_NULL_HANDLE;
    VkPhysicalDevice m_physical = VK_NULL_HANDLE;
    VkDevice m_device = VK_NULL_HANDLE;
    VkQueue m_queue = VK_NULL_HANDLE;
    uint32_t m_queueFamily = 0u;

    VkCommandPool m_commandPool = VK_NULL_HANDLE;
    VkCommandBuffer m_command = VK_NULL_HANDLE;
    VkFence m_fence = VK_NULL_HANDLE;
    bool m_fencePending = false;

    VkRenderPass m_renderPass = VK_NULL_HANDLE;
    std::unordered_map<uint32_t, GpuTarget> m_targets;

    VkDescriptorSetLayout m_descriptorLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_staticDescriptorPool = VK_NULL_HANDLE;
    VkDescriptorPool m_targetDrawDescriptorPool = VK_NULL_HANDLE;
    VkDescriptorPool m_descriptorPool = VK_NULL_HANDLE;
    VkPipelineLayout m_pipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_pipelineOpaque = VK_NULL_HANDLE;
    VkPipeline m_pipelineAlpha = VK_NULL_HANDLE;
    VkPipeline m_pipelineUnder = VK_NULL_HANDLE;
    VkPipeline m_pipelineAdditive = VK_NULL_HANDLE;
    VkPipeline m_pipelineAdditiveConst = VK_NULL_HANDLE;
    VkPipeline m_pipelineConstantAlpha = VK_NULL_HANDLE;
    VkPipeline m_pipelineSubtractive = VK_NULL_HANDLE;
    VkSampler m_sampler = VK_NULL_HANDLE;

    VkBuffer m_vertexBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_vertexMemory = VK_NULL_HANDLE;
    void *m_vertexMapped = nullptr;
    VkBuffer m_uniformBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_uniformMemory = VK_NULL_HANDLE;
    void *m_uniformMapped = nullptr;
    VkBuffer m_readbackBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_readbackMemory = VK_NULL_HANDLE;
    void *m_readbackMapped = nullptr;
    VkBuffer m_stagingBuffer = VK_NULL_HANDLE;
    VkDeviceMemory m_stagingMemory = VK_NULL_HANDLE;
    void *m_stagingMapped = nullptr;
    VkDeviceSize m_stagingOffset = 0u;

    GpuTexture m_whiteTexture{};
    GpuTexture m_testTexture{};
    GpuTexture m_atlasTexture{};
    uint32_t m_atlasCursorX = 0u;
    uint32_t m_atlasCursorY = 0u;
    uint32_t m_atlasRowHeight = 0u;
    std::vector<uint8_t> m_atlasCpuBytes;
    std::vector<AtlasUpload> m_atlasUploads;
    std::vector<VkBufferImageCopy> m_atlasCopiesScratch;
    std::unordered_map<uint64_t, GpuTexture> m_textures;
    GSTransferCommand m_activeTransfer{};
    bool m_activeTransferDirtyMarked = false;
    PageMask m_pendingReadPages{};
    std::array<uint32_t, 16> m_pendingClutBlocks{};
    uint32_t m_pendingClutBlockCount = 0u;
    bool m_pendingClutOverflow = false;
    uint64_t m_vramWriteEpoch = 1u;
    struct ClutHashCacheEntry
    {
        uint64_t regKey = 0u;
        uint64_t epoch = 0u;
        uint64_t contentHash = 0u;
    };
    ClutHashCacheEntry m_clutHashCache{};
    std::vector<uint8_t> m_decodeScratch;
    struct OpRecord
    {
        bool isClear = false;
        uint32_t fbp = 0u;
        VkClearAttachment clearAttachment{};
        VkClearRect clearRect{};
        uint32_t firstVertex = 0u;
        uint32_t vertexCount = 0u;
        uint32_t uniformIndex = 0u;
        VkDescriptorSet descriptor = VK_NULL_HANDLE;
        VkPipeline pipeline = VK_NULL_HANDLE;
        VkRect2D scissor{};
        float blendConstant = 1.0f;
        uint32_t sampledTargetFbp = 0u;
        bool hasSampledTarget = false;
        bool useAnime4KChar = false;
    };

    std::vector<PendingCommand> m_pending;
    std::vector<Vertex> m_vertices;
    std::vector<OpRecord> m_opsScratch;
    std::vector<Vertex> m_verticesScratch;
    std::vector<uint8_t> m_presentation;
    bool m_targetDirty = true;
    // [kimikiss-recomp] Redundant-present skip: the host calls Present ~60/s
    // while the guest draws at ~4Hz, so most presents re-submit, fence-wait
    // and read back an unchanged target (EE Submit() blocks on m_mutex while
    // the fence wait holds it). When nothing was submitted and the read
    // window + field parity match the last recorded frame, return the cached
    // pixels instead of touching the GPU. Pure overhead removal: pixels and
    // metadata are identical to what recordFrame would produce.
    PresentationFrame m_lastFrame{};
    uint32_t m_lastPresentWidth = 0u;
    uint32_t m_lastPresentHeight = 0u;
    uint32_t m_lastOriginX = 0u;
    uint32_t m_lastOriginY = 0u;
    bool m_lastOddField = false;
    bool m_hasLastFrame = false;
    uint32_t m_lastDisplayFbp = 0u;
    bool m_hasLastDisplayFbp = false;
    uint64_t m_presentCount = 0u;
    uint64_t m_frameSeq = 0u;
    bool m_dumpFullTargetOnce = false;

    // [kimikiss-recomp] Direct Vulkan swapchain presentation state.
    static constexpr uint32_t kMaxFramesInFlight = 2u;
    void *m_window = nullptr;
    VkSurfaceKHR m_surface = VK_NULL_HANDLE;
    VkSwapchainKHR m_swapchain = VK_NULL_HANDLE;
    VkFormat m_swapchainFormat = VK_FORMAT_UNDEFINED;
    VkExtent2D m_swapchainExtent{};
    uint32_t m_swapchainMinImageCount = 2u;
    bool m_swapchainVsync = true;
    bool m_swapchainReady = false;
    bool m_swapchainNeedsRecreate = false;
    std::vector<VkImage> m_swapchainImages;
    std::vector<VkImageView> m_swapchainImageViews;
    std::vector<VkFramebuffer> m_swapchainFramebuffers;
    std::vector<VkSemaphore> m_renderFinishedSemaphores;
    std::vector<VkFence> m_imagesInFlight;

    VkRenderPass m_presentRenderPass = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_presentDescriptorLayout = VK_NULL_HANDLE;
    VkDescriptorPool m_presentDescriptorPool = VK_NULL_HANDLE;
    VkPipelineLayout m_presentPipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_presentPipeline = VK_NULL_HANDLE;
    VkSampler m_presentSampler = VK_NULL_HANDLE;

    VkCommandPool m_presentCommandPool = VK_NULL_HANDLE;
    std::array<VkCommandBuffer, kMaxFramesInFlight> m_presentCommands{};
    std::array<VkSemaphore, kMaxFramesInFlight> m_imageAvailableSemaphores{};
    std::array<VkFence, kMaxFramesInFlight> m_inFlightFences{};
    uint32_t m_currentFrame = 0u;
    GSPresentOptions m_presentOptions{};
    uint32_t m_internalScale = 1u;
    uint32_t m_maxInternalScale = kMaxInternalScale;
    bool m_targetsNeedRecreate = false;
    bool m_swapchainSupportsTransferSrc = false;
    VkImage m_readbackBlitImage = VK_NULL_HANDLE;
    VkDeviceMemory m_readbackBlitMemory = VK_NULL_HANDLE;

    // [kimikiss-recomp] Lazy-allocated Anime4K v3.2/v4 Upscale-CNN-x2 (M) resources.
    static constexpr uint32_t kAnime4KScratchWidth = kTargetWidth;
    static constexpr uint32_t kAnime4KScratchHeight = kTargetHeight;
    static constexpr uint32_t kAnime4KFullOutWidth = kDisplayWidth * 2u;   // 1280
    static constexpr uint32_t kAnime4KFullOutHeight = kDisplayHeight * 2u; // 896
    bool m_anime4kInitialized = false;
    bool m_anime4kReady = false;
    VkRenderPass m_anime4kRenderPassF16 = VK_NULL_HANDLE;
    VkRenderPass m_anime4kRenderPassU8 = VK_NULL_HANDLE;
    VkDescriptorPool m_anime4kDescriptorPool = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_anime4kCnnLayout = VK_NULL_HANDLE;
    VkDescriptorSetLayout m_anime4kD2sLayout = VK_NULL_HANDLE;
    VkPipelineLayout m_anime4kPrepPipelineLayout = VK_NULL_HANDLE;
    VkPipelineLayout m_anime4kCnnPipelineLayout = VK_NULL_HANDLE;
    VkPipelineLayout m_anime4kD2sPipelineLayout = VK_NULL_HANDLE;
    VkPipeline m_anime4kPrepPipeline = VK_NULL_HANDLE;
    std::array<VkPipeline, 8> m_anime4kCnnPipelines{};
    VkPipeline m_anime4kD2sPipeline = VK_NULL_HANDLE;
    std::array<Anime4KSurface, 9> m_anime4kScratch{}; // [0]=prep, [1..7]=conv0..6, [8]=convLast
    Anime4KSurface m_anime4kCharOut{};                // 2048x2048 RGBA8 for FBP=0x110 characters
    Anime4KSurface m_anime4kFullOut{};                // 1280x896 RGBA8 for FullFrame presentation
    std::array<VkDescriptorSet, 8> m_anime4kCnnSets{};
    VkDescriptorSet m_anime4kD2sSet = VK_NULL_HANDLE;
    VkDescriptorSet m_anime4kCharDrawDescriptor = VK_NULL_HANDLE;
    VkDescriptorSet m_anime4kFullPresentDescriptor = VK_NULL_HANDLE;
    uint32_t m_anime4kCharFbp = UINT32_MAX;
    bool m_anime4kCharValid = false;
};
