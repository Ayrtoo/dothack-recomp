#pragma once

#include "runtime/gs/gs_backend.h"
#include "runtime/gs/gs_cpu_backend.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

class GSVulkanBackend final : public GSRasterBackend
{
public:
    explicit GSVulkanBackend(uint32_t scaleFactor = 0u, uint32_t msaaSamples = 0u);
    ~GSVulkanBackend() override;

    bool isReady() const noexcept;
    const char *deviceName() const noexcept;
    uint32_t scaleFactor() const noexcept;
    uint32_t horizontalScaleFactor() const noexcept;
    void setScaleFactor(uint32_t scale);
    uint32_t msaaSamples() const noexcept;
    uint32_t maxMsaaSamples() const noexcept;
    void setMsaaSamples(uint32_t samples);
    float displayAspectRatio() const noexcept;
    void setDisplayAspectRatio(float aspectRatio);
    bool mipmapsEnabled() const noexcept;
    void setMipmapsEnabled(bool enabled);
    uint32_t anisotropyLevel() const noexcept;
    uint32_t maxAnisotropyLevel() const noexcept;
    void setAnisotropyLevel(uint32_t level);
    bool flowGuideEnabled() const noexcept;
    void setFlowGuideEnabled(bool enabled);
    bool hasFlowGuideResourcesAllocated() const noexcept;
    bool readFlowGuideRgba(const GSPresentationRequest &request,
                           std::vector<uint8_t> &outRgba,
                           uint32_t &outW,
                           uint32_t &outH);
    void setTexturePackDirectory(const std::string &dir);
    void setTextureDumpDirectory(const std::string &dir);
    std::string texturePackDirectory() const;
    std::string textureDumpDirectory() const;
    size_t texturePackEntryCount() const noexcept;
    size_t texturePackLoadedCount() const noexcept;
    size_t textureDumpedCount() const noexcept;
    static uint64_t computeTextureContentHash(uint32_t w, uint32_t h, const uint32_t *rgba) noexcept;
    void flushPipelineCache();

    struct SharedGlFrameExport
    {
        static constexpr uint32_t kSharedGlRingSize = 2u;

        void *memHandles[kSharedGlRingSize]{};
        uint64_t memSizes[kSharedGlRingSize]{};
        void *vkReadySemHandles[kSharedGlRingSize]{};
        void *glDoneSemHandles[kSharedGlRingSize]{};

        uint32_t activeSlot = 0u;
        uint32_t prevSlot = 0u;
        bool hasPrevSlot = false;
        bool isNewFrame = false;
        bool signaledReady = false;
        bool needsGlReset = false;
        uint32_t width = 0u;
        uint32_t height = 0u;
        uint32_t displayFbp = 0u;
        uint32_t displayWidth = 0u;
        uint32_t displayHeight = 0u;
        uint64_t importGeneration = 0u;
        uint64_t presentedTick = 0u;

        // Backwards-compatible single-slot aliases mirroring activeSlot / importGeneration
        void *memHandle = nullptr;
        uint64_t memSize = 0u;
        void *vkReadySemHandle = nullptr;
        void *glDoneSemHandle = nullptr;
        uint64_t generation = 0u;
        uint32_t sourceFbp = 0u;
        bool usedPreferred = false;
        bool dedicatedMemory = true;
        bool valid = false;

        // Optional Depth + 2D-HUD flow guide export (zero allocation when flowGuideEnabled() == false).
        // Format: VK_FORMAT_R8G8B8A8_UNORM (GL_RGBA8):
        //   R = perceptual normalized GS depth [0..1] (0 = sky/far/clear, 1 = near)
        //   G = 2D/HUD overlay mask (1.0 = non-depth-tested 2D/HUD overlay pixel, 0.0 = 3D world/clear)
        //   B = valid 3D depth mask (1.0 = depth > 0 written, 0.0 = sky/cleared)
        //   A = 1.0
        // Synchronized via the same vkReadySemHandles[slot] / glDoneSemHandles[slot] as the color ring.
        void *flowGuideMemHandles[kSharedGlRingSize]{};
        uint64_t flowGuideMemSizes[kSharedGlRingSize]{};
        uint32_t flowGuideWidth = 0u;
        uint32_t flowGuideHeight = 0u;
        bool hasFlowGuide = false;
    };

    bool supportsSharedGlPresent() const noexcept;
    bool presentToSharedGlImage(const GSPresentationRequest &request, SharedGlFrameExport &outExport);
    void markSharedGlFrameConsumed(uint32_t slot = UINT32_MAX) noexcept;
    void notifySharedGlObjectsReleased() noexcept;
    void releaseSharedGlResources();

    void invalidateAfterVramRestore();
    void saveBackendState(std::vector<uint8_t> &out) const;
    bool loadBackendState(const uint8_t *data, size_t size, size_t &offset);

    void Initialize(uint8_t *vram, uint32_t vramSize) override;
    void Reset() override;

    void Submit(const GSPrimitiveBatch &batch) override;
    void SubmitTriangles(const GSDrawState &state, const GSVertex *triVerts, uint32_t triCount) override;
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
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};
