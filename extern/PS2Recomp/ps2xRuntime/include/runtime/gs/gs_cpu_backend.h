#pragma once

#include "runtime/gs/gs_backend.h"
#include "runtime/gs/gs_texture_page_cache.h"

#include <array>
#include <mutex>
#include <vector>

class GSCpuBackend final : public GSRasterBackend
{
public:
    GSCpuBackend();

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

    // Shared decoded texture / local-memory helpers for hardware backends.
    const uint32_t *resolveDecodedTextureRgba(const GSDrawState &state,
                                              uint64_t &outDecodeSeq,
                                              uint64_t &outHash64,
                                              int &outW,
                                              int &outH);
    const GSTransferCommand &currentTransferCommand() const noexcept { return m_transfer; }
    PresentationFrame presentFromLocalMemory(const GSPresentationRequest &request);
    void writeLinearRgbaToLocalMemory(uint32_t fbpPages,
                                      uint32_t fbw,
                                      uint8_t psm,
                                      uint32_t width,
                                      uint32_t height,
                                      const uint8_t *rgbaPixels);
    void readLinearRgbaFromLocalMemory(uint32_t fbpPages,
                                       uint32_t fbw,
                                       uint8_t psm,
                                       uint32_t width,
                                       uint32_t height,
                                       uint32_t *outRgbaPixels) const;

    void invalidateAfterVramRestore();
    void saveBackendState(std::vector<uint8_t> &out) const;
    bool loadBackendState(const uint8_t *data, size_t size, size_t &offset);

private:
    void ResetUnlocked();
    void invalidateAfterVramRestoreUnlocked();
    void LoadClutUnlocked(const GSTex0Reg &tex0, const GSTexClutReg &texclut);
    uint32_t ReadVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const;
    uint32_t ReadTextureVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y);
    void WriteVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value);

    void DrawPrimitive(const GSPrimitiveBatch &batch);
    void DrawSprite(const GSPrimitiveBatch &batch);
    void DrawTriangle(const GSPrimitiveBatch &batch);
    void DrawLine(const GSPrimitiveBatch &batch);
    void WritePixel(const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog);
    uint32_t SampleTexture(const GSDrawState &state, float s, float t, float q, uint16_t u, uint16_t v);
    uint32_t LookupCLUT(const GSDrawState &state, uint8_t index, uint8_t cpsm, uint8_t csm, uint8_t csa, uint8_t sourcePsm);

    void PerformLocalToLocalTransfer();
    void PerformLocalToHostTransfer();
    PresentationFrame PresentFromLocalMemory(const GSPresentationRequest &request);
    bool CopyFrameToHostRgba(const GSFrameReg &frame,
                             uint32_t width,
                             uint32_t height,
                             std::vector<uint8_t> &outPixels,
                             bool preserveAlpha,
                             bool useLocalMemoryLayout,
                             bool frameBaseIsPages,
                             uint32_t sourceOriginX,
                             uint32_t sourceOriginY) const;

    using WriteVramFunc = void (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t);
    using ReadVramFunc = uint32_t (*)(uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t);

    static constexpr size_t kPsmHandlerCount = 1u << 6u;
    mutable std::mutex m_mutex;
    uint8_t *m_vram = nullptr;
    uint32_t m_vramSize = 0;
    std::array<ReadVramFunc, kPsmHandlerCount> m_readVramFuncs{};
    std::array<WriteVramFunc, kPsmHandlerCount> m_writeVramFuncs{};
    std::array<uint16_t, 512> m_clut{};
    std::array<uint32_t, 2> m_clutCbp{};
    GSMem::TexturePageCache m_texturePageCache;

    GSTransferCommand m_transfer{};
    GSTransferSnapshot m_transferState{};
    std::vector<uint8_t> m_localToHostBuffer;
    size_t m_localToHostReadPos = 0;

    struct DecodedTexKey
    {
        uint32_t tbp0 = 0;
        uint32_t tbw = 0;
        uint32_t psm = 0;
        int texW = 0;
        int texH = 0;
        uint32_t cpsm = 0;
        uint32_t csm = 0;
        uint32_t csa = 0;
        uint64_t texa = 0;
        uint64_t texGen = 0;
        uint64_t clutHash = 0;
        bool operator==(const DecodedTexKey &o) const
        {
            return tbp0 == o.tbp0 && tbw == o.tbw && psm == o.psm &&
                   texW == o.texW && texH == o.texH && cpsm == o.cpsm &&
                   csm == o.csm && csa == o.csa && texa == o.texa &&
                   texGen == o.texGen && clutHash == o.clutHash;
        }
    };
    struct DecodedTexEntry
    {
        static constexpr size_t kMaxExactPages = 16u;
        bool valid = false;
        DecodedTexKey key{};
        std::vector<uint32_t> pixels;
        uint64_t lastUse = 0;
        uint64_t decodeSeq = 0;
        uint64_t hash64 = 0;
        int16_t hashNext = -1;
        uint16_t pageCount = 0u;
        std::array<uint16_t, kMaxExactPages> pageIds{};
        std::array<uint32_t, kMaxExactPages> pageBlockMasks{};
        std::array<uint64_t, 8u> broadPageBits{};
    };
    static constexpr size_t kDecodedTexCacheSize = 512u;
    static constexpr size_t kDecodedTexHashBuckets = 1024u;
    static constexpr size_t kClutLutCacheSize = 64u;
    std::array<DecodedTexEntry, kDecodedTexCacheSize> m_decodedTexCache{};
    std::array<int16_t, kDecodedTexHashBuckets> m_decodedTexHashHead{};
    uint64_t m_texGen = 1u;
    uint64_t m_clutGen = 1u;
    uint64_t m_cachedT8HashGen = UINT64_MAX;
    uint64_t m_cachedT8Hash = 0u;
    std::array<uint64_t, 16u> m_clutSliceHash{};
    bool m_clutSliceHashesDirty = true;
    struct ClutLutCacheEntry
    {
        bool valid = false;
        uint64_t clutHash = 0;
        uint32_t cpsm = 0;
        uint32_t csa = 0;
        uint64_t texa = 0;
        bool is4bit = false;
        uint64_t lastUse = 0;
        uint64_t decodeSeq = 0;
        std::array<uint32_t, 256> lut{};
    };
    std::array<ClutLutCacheEntry, kClutLutCacheSize> m_clutLutCache{};
    std::array<uint64_t, 8u> m_dirtyVramPages{};
    std::array<uint64_t, 256u> m_dirtyVramBlocks{};
    std::array<uint64_t, 8u> m_writtenVramPages{};
    std::array<uint64_t, 256u> m_writtenVramBlocks{};
    bool m_anyDirtyVram = false;
    size_t m_clutLutCacheNext = 0u;
    size_t m_lastDecodedTexIdx = 0u;
    uint64_t m_decodedTexUseClock = 0u;
    uint64_t m_decodedTexSeq = 0u;
    const uint32_t *getOrDecodeTextureUnlocked(const GSDrawState &state);
    void markVramDirtyBlocksUnlocked(uint32_t startBlock, uint32_t blockCount);
    void markDirtyPhysicalBlockUnlocked(uint32_t blockIdx);
    void markDirtyRegionUnlocked(uint8_t psm, uint32_t baseBlock, uint32_t bw,
                                 uint32_t x0, uint32_t y0, uint32_t width, uint32_t height);
    void markWrittenPhysicalBlockUnlocked(uint32_t blockIdx);
    void recordEntryFootprintUnlocked(DecodedTexEntry &entry, uint8_t psm, uint32_t baseBlock,
                                      uint32_t bw, uint32_t width, uint32_t height) const;
    bool isEntryDirtyUnlocked(const DecodedTexEntry &entry) const;
    void flushDirtyVramPagesUnlocked();
    bool isVramRangeDirtyUnlocked(uint32_t startBlock, uint32_t blockCount) const;
    void invalidateDecodedTexSlotUnlocked(size_t idx);
    void refreshClutSliceHashesUnlocked();
};
