#include "runtime/gs/gs_frontend.h"
#include "runtime/gs/gs_cpu_backend.h"
#if !defined(PS2X_GS_NO_VULKAN)
#include "runtime/gs/gs_vulkan_backend.h"
#endif
#include "ps2_log.h"
#include "runtime/ps2_memory.h"
#include <atomic>
#include <algorithm>
#include <chrono>
#include <map>
std::atomic<uint64_t> g_profGifPktUs{0};
std::atomic<uint64_t> g_profGifPktCalls{0};
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <sstream>

namespace
{
    inline bool isEnvFlagEnabled(const char *name) noexcept
    {
        const char *v = std::getenv(name);
        return v && v[0] != '\0' && v[0] != '0';
    }

    static constexpr uint32_t kHostFrameWidth = 640u;

    GSPrimReg decodePrimRegister(uint64_t value)
    {
        GSPrimReg prim{};
        prim.type = static_cast<GSPrimType>(value & 0x7u);
        prim.iip = ((value >> 3) & 1u) != 0u;
        prim.tme = ((value >> 4) & 1u) != 0u;
        prim.fge = ((value >> 5) & 1u) != 0u;
        prim.abe = ((value >> 6) & 1u) != 0u;
        prim.aa1 = ((value >> 7) & 1u) != 0u;
        prim.fst = ((value >> 8) & 1u) != 0u;
        prim.ctxt = ((value >> 9) & 1u) != 0u;
        prim.fix = ((value >> 10) & 1u) != 0u;
        return prim;
    }

    static inline uint64_t loadLE64(const uint8_t *p)
    {
        uint64_t v;
        std::memcpy(&v, p, 8);
        return v;
    }

    struct PackedGifPacketTag
    {
        uint64_t lo = 0u;
        uint64_t hi = 0u;
        uint32_t payloadOffset = 0u;
        uint32_t nloop = 0u;
        uint32_t nreg = 0u;
        uint8_t regs[16]{};
    };

    template <typename Visitor>
    bool visitPackedGifPacket(const uint8_t *data, uint32_t sizeBytes, Visitor &&visitor)
    {
        uint32_t offset = 0u;
        while (offset + 16u <= sizeBytes)
        {
            PackedGifPacketTag tag{};
            tag.lo = loadLE64(data + offset);
            tag.hi = loadLE64(data + offset + 8u);

            const uint8_t flg = static_cast<uint8_t>((tag.lo >> 58u) & 0x3u);
            if (flg != GIF_FMT_PACKED)
                return false;

            tag.nloop = static_cast<uint32_t>(tag.lo & 0x7FFFu);
            tag.nreg = static_cast<uint32_t>((tag.lo >> 60u) & 0xFu);
            if (tag.nreg == 0u)
                tag.nreg = 16u;

            const uint64_t payloadBytes64 =
                static_cast<uint64_t>(tag.nloop) * static_cast<uint64_t>(tag.nreg) * 16ull;
            if (payloadBytes64 > 0xFFFFFFFFull)
                return false;

            offset += 16u;
            const uint32_t payloadBytes = static_cast<uint32_t>(payloadBytes64);
            if (payloadBytes > sizeBytes - offset)
                return false;

            tag.payloadOffset = offset;
            for (uint32_t i = 0u; i < tag.nreg; ++i)
                tag.regs[i] = static_cast<uint8_t>((tag.hi >> (i * 4u)) & 0xFu);

            if (!visitor(tag))
                return false;

            offset += payloadBytes;
        }

        return offset == sizeBytes;
    }

    bool validatePackedGifPacket(const uint8_t *data, uint32_t sizeBytes)
    {
        return visitPackedGifPacket(data, sizeBytes, [](const PackedGifPacketTag &)
                                    { return true; });
    }

    std::atomic<uint32_t> s_debugGifPacketCount{0};
    std::atomic<uint32_t> s_debugGsRegisterCount{0};
    std::atomic<uint32_t> s_debugGsPackedVertexCount{0};
    std::atomic<uint32_t> s_debugGsVertexKickCount{0};
    std::atomic<uint32_t> s_debugCopyRegCount{0};
    std::atomic<uint32_t> s_debugTexaWriteCount{0};
    std::atomic<uint32_t> s_debugCvFontUploadCount{0};
    std::atomic<uint32_t> s_debugLocalCopyCount{0};
    std::atomic<uint64_t> s_gsDrawStateGen{1u};
}


GS::GS()
    : m_backend(std::make_unique<GSCpuBackend>())
{
    reset();
}

void GS::init(uint8_t *vram, uint32_t vramSize, GSRegisters *privRegs)
{
    m_localMemoryStorage = vram;
    m_localMemorySize = vramSize;
    m_privRegs = privRegs;
    if (!m_backend)
        m_backend = std::make_unique<GSCpuBackend>();
    m_backend->Initialize(vram, vramSize);
    reset();
}

void GS::reset()
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    s_gsDrawStateGen.fetch_add(1u, std::memory_order_relaxed);
    std::memset(m_ctx, 0, sizeof(m_ctx));
    m_prim = {};
    m_primRegister = {};
    m_prmodeRegister = {};
    m_curR = 0x80;
    m_curG = 0x80;
    m_curB = 0x80;
    m_curA = 0x80;
    m_curQ = 1.0f;
    m_curS = 0.0f;
    m_curT = 0.0f;
    m_curU = 0;
    m_curV = 0;
    m_curFog = 0;
    m_fogR = 0;
    m_fogG = 0;
    m_fogB = 0;
    m_prmodecont = true;
    m_pabe = false;
    m_scanmsk = 0u;
    m_dimx = 0u;
    m_dthe = 0u;
    m_colclamp = 0u;
    m_texa = {0u, false, 0u};
    m_texclut = {0u, 0u, 0u};
    m_bitbltbuf = {};
    m_trxpos = {};
    m_trxreg = {};
    m_trxdir = 3;
    m_vtxCount = 0;
    m_vtxIndex = 0;
    m_preferredDisplaySourceFrame = {};
    m_preferredDisplayDestFbp = 0;
    m_hasPreferredDisplaySource = false;
    if (m_backend)
    {
        m_backend->Flush();
        m_backend->Sync(GSSyncReason::Reset);
        m_backend->Reset();
    }
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        m_hostPresentationFrame.clear();
        m_hostPresentationWidth = 0u;
        m_hostPresentationHeight = 0u;
        m_hostPresentationDisplayFbp = 0u;
        m_hostPresentationSourceFbp = 0u;
        m_hostPresentationUsedPreferred = false;
        m_hasHostPresentationFrame = false;
    }

    m_debugHistoryWrite = 0;
    m_debugHistoryCount = 0;
    m_debugNextSeq = 1;
    m_debugFrameIndex = 0;
    m_debugLastVsyncTick = UINT64_MAX;

    for (int i = 0; i < 2; ++i)
    {
        m_ctx[i].frame.fbw = 10;
        m_ctx[i].scissor = {0, 639, 0, 447};
        m_ctx[i].xyoffset = {0, 0};
    }
}

GSContext &GS::activeContext()
{
    return m_ctx[m_prim.ctxt ? 1 : 0];
}

void GS::snapshotVRAM()
{
    // Presentation/debug snapshots run outside m_stateMutex so the EE can keep
    // feeding the GS while a backend performs host-side conversion. Keep the
    // selected backend alive and unswappable for the duration of the call.
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    if (!m_backend)
        return;
    std::vector<uint8_t> snapshot;
    m_backend->Sync(GSSyncReason::DebugReadback);
    m_backend->SnapshotVram(snapshot);
    std::lock_guard<std::mutex> lock(m_snapshotMutex);
    m_displaySnapshot.swap(snapshot);
}

const uint8_t *GS::lockDisplaySnapshot(uint32_t &outSize)
{
    m_snapshotMutex.lock();
    if (m_displaySnapshot.empty())
    {
        outSize = 0;
        return nullptr;
    }

    outSize = static_cast<uint32_t>(m_displaySnapshot.size());
    return m_displaySnapshot.data();
}

GSDebugSnapshot GS::getDebugSnapshot() const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);

    GSDebugSnapshot snapshot{};
    snapshot.ctx[0] = m_ctx[0];
    snapshot.ctx[1] = m_ctx[1];
    snapshot.prim = m_prim;
    snapshot.texa = m_texa;
    snapshot.texclut = m_texclut;
    snapshot.scanmsk = m_scanmsk;
    snapshot.dimx = m_dimx;
    snapshot.dthe = m_dthe;
    snapshot.colclamp = m_colclamp;
    snapshot.bitbltbuf = m_bitbltbuf;
    snapshot.trxpos = m_trxpos;
    snapshot.trxreg = m_trxreg;
    const GSTransferSnapshot transfer = m_backend ? m_backend->GetTransferSnapshot() : GSTransferSnapshot{};
    snapshot.trxdir = transfer.direction;
    snapshot.transferX = transfer.x;
    snapshot.transferY = transfer.y;
    snapshot.transferTotalPixels = transfer.totalPixels;
    snapshot.transferCopiedPixels = transfer.copiedPixels;
    snapshot.lastDisplayBaseBytes = m_lastDisplayBaseBytes;
    snapshot.preferredDisplaySourceFrame = m_preferredDisplaySourceFrame;
    snapshot.preferredDisplayDestFbp = m_preferredDisplayDestFbp;
    snapshot.hasPreferredDisplaySource = m_hasPreferredDisplaySource;
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        snapshot.hostPresentationWidth = m_hostPresentationWidth;
        snapshot.hostPresentationHeight = m_hostPresentationHeight;
        snapshot.hostPresentationDisplayFbp = m_hostPresentationDisplayFbp;
        snapshot.hostPresentationSourceFbp = m_hostPresentationSourceFbp;
        snapshot.hostPresentationUsedPreferred = m_hostPresentationUsedPreferred;
        snapshot.hasHostPresentationFrame = m_hasHostPresentationFrame;
    }
    snapshot.localToHostPendingBytes = transfer.localToHostPendingBytes;
    return snapshot;
}

std::vector<GSDebugHistoryEntry> GS::getDebugHistory() const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);

    std::vector<GSDebugHistoryEntry> out;
    out.reserve(m_debugHistoryCount);
    const size_t first = (m_debugHistoryWrite + kDebugHistoryCapacity - m_debugHistoryCount) % kDebugHistoryCapacity;
    for (size_t i = 0; i < m_debugHistoryCount; ++i)
    {
        out.push_back(m_debugHistory[(first + i) % kDebugHistoryCapacity]);
    }
    return out;
}

void GS::clearDebugHistory()
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    m_debugHistoryWrite = 0;
    m_debugHistoryCount = 0;
    m_debugNextSeq = 1;
    m_debugFrameIndex = 0;
    m_debugLastVsyncTick = UINT64_MAX;
}

bool GS::isDebugHistoryPaused() const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_debugHistoryPaused;
}

void GS::setDebugHistoryPaused(bool paused)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    m_debugHistoryPaused = paused;
}

GSDebugHistoryEntry GS::makeDebugEventUnlocked(GSDebugEventKind kind) const
{
    GSDebugHistoryEntry entry{};
    entry.kind = kind;
    entry.prim = m_prim;
    const uint32_t ci = m_prim.ctxt ? 1u : 0u;
    entry.frame = m_ctx[ci].frame;
    entry.zbuf = m_ctx[ci].zbuf;
    entry.tex0 = m_ctx[ci].tex0;
    entry.scissor = m_ctx[ci].scissor;
    entry.test = m_ctx[ci].test;
    entry.alpha = m_ctx[ci].alpha;
    entry.bitbltbuf = m_bitbltbuf;
    entry.trxpos = m_trxpos;
    entry.trxreg = m_trxreg;
    const GSTransferSnapshot transfer = m_backend ? m_backend->GetTransferSnapshot() : GSTransferSnapshot{};
    entry.trxdir = transfer.direction;
    entry.transferPixels = transfer.totalPixels;
    return entry;
}

void GS::recordDebugEventUnlocked(GSDebugHistoryEntry entry)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    const uint64_t tick = m_privRegs ? m_privRegs->vsyncTick.load(std::memory_order_acquire) : 0u;
    if (m_debugLastVsyncTick == UINT64_MAX)
    {
        m_debugLastVsyncTick = tick;
    }
    else if (tick != m_debugLastVsyncTick)
    {
        ++m_debugFrameIndex;
        m_debugLastVsyncTick = tick;
    }

    entry.seq = m_debugNextSeq++;
    entry.vsyncTick = tick;
    entry.frameIndex = m_debugFrameIndex;

    m_debugHistory[m_debugHistoryWrite] = entry;
    m_debugHistoryWrite = (m_debugHistoryWrite + 1u) % kDebugHistoryCapacity;
    if (m_debugHistoryCount < kDebugHistoryCapacity)
    {
        ++m_debugHistoryCount;
    }
}

void GS::recordGifTagDebugEventUnlocked(uint32_t sizeBytes, uint32_t nloop, uint8_t flg, uint32_t nreg)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::GifTag);
    entry.gifSizeBytes = sizeBytes;
    entry.gifNloop = nloop;
    entry.gifFlg = flg;
    entry.gifNreg = static_cast<uint8_t>(std::min<uint32_t>(nreg, 16u));
    recordDebugEventUnlocked(entry);
}

void GS::recordRegisterDebugEventUnlocked(uint8_t regAddr, uint64_t value)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    switch (regAddr)
    {
    case GS_REG_PRIM:
    case GS_REG_TEX0_1:
    case GS_REG_TEX0_2:
    case GS_REG_TEX2_1:
    case GS_REG_TEX2_2:
    case GS_REG_TEXA:
    case GS_REG_TEXCLUT:
    case GS_REG_FRAME_1:
    case GS_REG_FRAME_2:
    case GS_REG_ZBUF_1:
    case GS_REG_ZBUF_2:
    case GS_REG_ALPHA_1:
    case GS_REG_ALPHA_2:
    case GS_REG_TEST_1:
    case GS_REG_TEST_2:
    case GS_REG_SCISSOR_1:
    case GS_REG_SCISSOR_2:
    case GS_REG_XYOFFSET_1:
    case GS_REG_XYOFFSET_2:
    case GS_REG_BITBLTBUF:
    case GS_REG_TRXPOS:
    case GS_REG_TRXREG:
    case GS_REG_TRXDIR:
        break;
    default:
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Register);
    entry.reg = regAddr;
    entry.regValue = value;
    recordDebugEventUnlocked(entry);
}

void GS::recordDrawDebugEventUnlocked(int vertexCount)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    if (vertexCount <= 0)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Draw);
    entry.vertexCount = static_cast<uint32_t>(vertexCount);

    const int count = std::min(vertexCount, kMaxVerts);
    entry.xMin = entry.xMax = m_vtxQueue[0].x;
    entry.yMin = entry.yMax = m_vtxQueue[0].y;
    entry.zMin = entry.zMax = m_vtxQueue[0].z;
    entry.aMin = entry.aMax = m_vtxQueue[0].a;

    for (int i = 1; i < count; ++i)
    {
        const GSVertex &v = m_vtxQueue[i];
        entry.xMin = std::min(entry.xMin, v.x);
        entry.xMax = std::max(entry.xMax, v.x);
        entry.yMin = std::min(entry.yMin, v.y);
        entry.yMax = std::max(entry.yMax, v.y);
        entry.zMin = std::min(entry.zMin, v.z);
        entry.zMax = std::max(entry.zMax, v.z);
        entry.aMin = std::min(entry.aMin, v.a);
        entry.aMax = std::max(entry.aMax, v.a);
    }

    recordDebugEventUnlocked(entry);
}

void GS::recordTransferDebugEventUnlocked()
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Transfer);
    entry.transferPixels = m_backend ? m_backend->GetTransferSnapshot().totalPixels : 0u;
    recordDebugEventUnlocked(entry);
}

void GS::recordPresentDebugEventUnlocked(uint32_t displayFbp, uint32_t sourceFbp, uint32_t width, uint32_t height, bool usedPreferred)
{
    if (m_debugHistoryPaused)
    {
        return;
    }

    GSDebugHistoryEntry entry = makeDebugEventUnlocked(GSDebugEventKind::Present);
    entry.displayFbp = displayFbp;
    entry.sourceFbp = sourceFbp;
    entry.width = width;
    entry.height = height;
    entry.usedPreferred = usedPreferred;
    recordDebugEventUnlocked(entry);
}

bool GS::getPreferredDisplaySource(GSFrameReg &outSource, uint32_t &outDestFbp) const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (!m_hasPreferredDisplaySource)
    {
        outSource = {};
        outDestFbp = 0u;
        return false;
    }

    outSource = m_preferredDisplaySourceFrame;
    outDestFbp = m_preferredDisplayDestFbp;
    return true;
}

void GS::unlockDisplaySnapshot()
{
    m_snapshotMutex.unlock();
}

uint32_t GS::getLastDisplayBaseBytes() const
{
    return m_lastDisplayBaseBytes;
}

void GS::refreshDisplaySnapshot()
{
    snapshotVRAM();
}

GSPresentationRequest GS::buildPresentationRequestUnlocked() const
{
    GSPresentationRequest request{};
    if (!m_privRegs)
        return request;
    request.pmode = m_privRegs->pmode;
    request.smode2 = m_privRegs->smode2;
    request.dispfb1 = m_privRegs->dispfb1;
    request.display1 = m_privRegs->display1;
    request.dispfb2 = m_privRegs->dispfb2;
    request.display2 = m_privRegs->display2;
    request.bgcolor = m_privRegs->bgcolor;
    request.vsyncTick = m_privRegs->vsyncTick.load(std::memory_order_acquire);
    request.contextFrames[0] = m_ctx[0].frame;
    request.contextFrames[1] = m_ctx[1].frame;
    request.preferredSource = m_preferredDisplaySourceFrame;
    request.preferredDestFbp = m_preferredDisplayDestFbp;
    request.hasPreferredSource = m_hasPreferredDisplaySource;
    return request;
}

bool GS::buildPresentationRequest(GSPresentationRequest &outRequest) const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (!m_backend || !m_privRegs)
        return false;
    outRequest = buildPresentationRequestUnlocked();
    return true;
}

void GS::latchHostPresentationFrame()
{

    GSPresentationRequest request{};
    {
        std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
        if (!m_backend || !m_privRegs)
        {
            std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
            m_hostPresentationFrame.clear();
            m_hasHostPresentationFrame = false;
            m_hostPresentationWidth = m_hostPresentationHeight = 0u;
            return;
        }
        request = buildPresentationRequestUnlocked();
    }

    PresentationFrame frame{};
    {
        std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
        if (m_backend)
        {
            m_backend->Flush();
            m_backend->Sync(GSSyncReason::Presentation);
            frame = m_backend->Present(request);
        }
    }

    const bool hasFrame = static_cast<bool>(frame);
    const uint32_t displayFbp = frame.displayFbp;
    const uint32_t sourceFbp = frame.sourceFbp;
    const uint32_t width = frame.width;
    const uint32_t height = frame.height;
    const bool usedPreferred = frame.usedPreferred;
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        m_hostPresentationFrame = std::move(frame.pixels);
        m_hostPresentationWidth = width;
        m_hostPresentationHeight = height;
        m_hostPresentationDisplayFbp = displayFbp;
        m_hostPresentationSourceFbp = sourceFbp;
        m_hostPresentationUsedPreferred = usedPreferred;
        m_hasHostPresentationFrame = hasFrame;
    }

    if (hasFrame)
    {
        std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
        recordPresentDebugEventUnlocked(displayFbp, sourceFbp, width, height, usedPreferred);
    }
}

bool GS::copyLatchedHostPresentationFrame(std::vector<uint8_t> &outPixels,
                                          uint32_t &outWidth,
                                          uint32_t &outHeight,
                                          uint32_t *outDisplayFbp,
                                          uint32_t *outSourceFbp,
                                          bool *outUsedPreferred) const
{
    std::lock_guard<std::mutex> lock(m_presentationMutex);
    if (!m_hasHostPresentationFrame || m_hostPresentationFrame.empty())
    {
        outPixels.clear();
        outWidth = 0u;
        outHeight = 0u;
        if (outDisplayFbp)
            *outDisplayFbp = 0u;
        if (outSourceFbp)
            *outSourceFbp = 0u;
        if (outUsedPreferred)
            *outUsedPreferred = false;
        return false;
    }

    outWidth = m_hostPresentationWidth;
    outHeight = m_hostPresentationHeight;
    if (outDisplayFbp)
        *outDisplayFbp = m_hostPresentationDisplayFbp;
    if (outSourceFbp)
        *outSourceFbp = m_hostPresentationSourceFbp;
    if (outUsedPreferred)
        *outUsedPreferred = m_hostPresentationUsedPreferred;

    const size_t packedRowBytes = static_cast<size_t>(outWidth) * 4u;
    outPixels.resize(packedRowBytes * static_cast<size_t>(outHeight));
    if (outWidth != 0u && outHeight != 0u)
    {
        if (m_hostPresentationFrame.size() == packedRowBytes * static_cast<size_t>(outHeight))
        {
            std::memcpy(outPixels.data(), m_hostPresentationFrame.data(), outPixels.size());
            return true;
        }
        const size_t sourceRowBytes = static_cast<size_t>(kHostFrameWidth) * 4u;
        for (uint32_t y = 0; y < outHeight; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * sourceRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * packedRowBytes;
            if (srcOffset + packedRowBytes > m_hostPresentationFrame.size() ||
                dstOffset + packedRowBytes > outPixels.size())
            {
                outPixels.clear();
                outWidth = 0u;
                outHeight = 0u;
                if (outDisplayFbp)
                    *outDisplayFbp = 0u;
                if (outSourceFbp)
                    *outSourceFbp = 0u;
                if (outUsedPreferred)
                    *outUsedPreferred = false;
                return false;
            }

            std::memcpy(outPixels.data() + dstOffset,
                        m_hostPresentationFrame.data() + srcOffset,
                        packedRowBytes);
        }
    }
    return true;
}

bool GS::withLatchedHostPresentationFrame(
    std::vector<uint8_t> &fallbackScratch,
    const std::function<void(const uint8_t *, uint32_t, uint32_t, uint32_t, uint32_t, bool)> &visitor) const
{
    std::lock_guard<std::mutex> lock(m_presentationMutex);
    if (!m_hasHostPresentationFrame || m_hostPresentationFrame.empty() ||
        m_hostPresentationWidth == 0u || m_hostPresentationHeight == 0u)
    {
        return false;
    }

    const uint32_t w = m_hostPresentationWidth;
    const uint32_t h = m_hostPresentationHeight;
    const size_t packedRowBytes = static_cast<size_t>(w) * 4u;
    const size_t packedTotalBytes = packedRowBytes * static_cast<size_t>(h);
    const uint8_t *pixelsPtr = nullptr;

    if (m_hostPresentationFrame.size() == packedTotalBytes)
    {
        pixelsPtr = m_hostPresentationFrame.data();
    }
    else
    {
        fallbackScratch.resize(packedTotalBytes);
        const size_t sourceRowBytes = static_cast<size_t>(kHostFrameWidth) * 4u;
        for (uint32_t y = 0; y < h; ++y)
        {
            const size_t srcOffset = static_cast<size_t>(y) * sourceRowBytes;
            const size_t dstOffset = static_cast<size_t>(y) * packedRowBytes;
            if (srcOffset + packedRowBytes > m_hostPresentationFrame.size() ||
                dstOffset + packedRowBytes > fallbackScratch.size())
            {
                return false;
            }
            std::memcpy(fallbackScratch.data() + dstOffset,
                        m_hostPresentationFrame.data() + srcOffset,
                        packedRowBytes);
        }
        pixelsPtr = fallbackScratch.data();
    }

    if (visitor)
    {
        visitor(pixelsPtr, w, h, m_hostPresentationDisplayFbp, m_hostPresentationSourceFbp, m_hostPresentationUsedPreferred);
    }
    return true;
}

void GS::processGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    static const bool s_profGif = isEnvFlagEnabled("DOTHACK_PROFILE");
    const auto gifT0 = s_profGif ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    struct GifProfGuard
    {
        bool enabled;
        std::chrono::steady_clock::time_point t0;
        ~GifProfGuard()
        {
            if (enabled)
            {
                const auto t1 = std::chrono::steady_clock::now();
                g_profGifPktUs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()), std::memory_order_relaxed);
                g_profGifPktCalls.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    } gifProfGuard{s_profGif, gifT0};

    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (!data || sizeBytes < 16 || !m_backend)
        return;

    if (tryProcessNativeImageUploadPacket(data, sizeBytes))
        return;

    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t packetIndex = s_debugGifPacketCount.fetch_add(1, std::memory_order_relaxed);
        if (packetIndex < 48u)
        {
            const uint64_t tagLo = loadLE64(data);
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;
            RUNTIME_LOG("[gs:gif] idx=" << packetIndex
                                        << " size=" << sizeBytes
                                        << " nloop=" << nloop
                                        << " flg=" << static_cast<uint32_t>(flg)
                                        << " nreg=" << nreg
                                        << " ctx0fbp=" << m_ctx[0].frame.fbp
                                        << " ctx1fbp=" << m_ctx[1].frame.fbp
                                        << std::endl);
        }
    });

    uint32_t offset = 0;
    while (offset + 16 <= sizeBytes)
    {
        uint64_t tagLo = loadLE64(data + offset);
        uint64_t tagHi = loadLE64(data + offset + 8);
        offset += 16;

        m_curQ = 1.0f;

        uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFF);
        uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3);
        uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xF);
        if (nreg == 0)
            nreg = 16;

        if (!m_debugHistoryPaused) [[unlikely]]
            recordGifTagDebugEventUnlocked(sizeBytes, nloop, flg, nreg);

        bool pre = ((tagLo >> 46) & 1) != 0;
        if (pre)
        {
            writeRegisterUnlocked(GS_REG_PRIM, (tagLo >> 47) & 0x7FF);
        }

        uint8_t regs[16];
        for (uint32_t i = 0; i < nreg; ++i)
            regs[i] = static_cast<uint8_t>((tagHi >> (i * 4)) & 0xF);

        if (flg == GIF_FMT_PACKED)
        {
            const uint64_t totalBytes64 = static_cast<uint64_t>(nloop) * static_cast<uint64_t>(nreg) * 16ull;
            if (totalBytes64 <= static_cast<uint64_t>(sizeBytes - offset))
            {
                const uint8_t *ptr = data + offset;
                offset += static_cast<uint32_t>(totalBytes64);
                if (nreg == 1u && regs[0] == 0x0Eu)
                {
                    for (uint32_t loop = 0; loop < nloop; ++loop, ptr += 16)
                    {
                        const uint64_t lo = loadLE64(ptr);
                        const uint64_t hi = loadLE64(ptr + 8);
                        writeRegisterUnlocked(static_cast<uint8_t>(hi & 0xFFu), lo);
                    }
                }
#if !AGRESSIVE_LOGS
                else if (nreg == 4u && regs[0] == 0x0Au && regs[1] == 0x02u && regs[2] == 0x01u && (regs[3] == 0x04u || regs[3] == 0x05u))
                {
                    const bool isXyzf = (regs[3] == 0x04u);
                    const bool canBatchTris =
                        (m_backend != nullptr) &&
                        m_debugHistoryPaused &&
                        !m_hasPreferredDisplaySource &&
                        (m_prim.type == GS_PRIM_TRISTRIP || m_prim.type == GS_PRIM_TRIANGLE || m_prim.type == GS_PRIM_TRIFAN) &&
                        nloop >= 3u;
                    if (canBatchTris)
                    {
                        static thread_local std::vector<GSVertex> s_batchedFogTriVerts;
                        s_batchedFogTriVerts.clear();
                        if (s_batchedFogTriVerts.capacity() < static_cast<size_t>(nloop) * 3u)
                            s_batchedFogTriVerts.reserve(static_cast<size_t>(nloop) * 3u);
                        const GSPrimType primType = m_prim.type;
                        for (uint32_t loop = 0; loop < nloop; ++loop, ptr += 64)
                        {
                            const uint64_t fogHi = loadLE64(ptr + 8);
                            m_curFog = static_cast<uint8_t>((fogHi >> 36) & 0xFFu);

                            const uint64_t stLo = loadLE64(ptr + 16);
                            const uint64_t stHi = loadLE64(ptr + 24);
                            const uint32_t sBits = static_cast<uint32_t>(stLo);
                            const uint32_t tBits = static_cast<uint32_t>(stLo >> 32);
                            const uint32_t qBits = static_cast<uint32_t>(stHi);
                            std::memcpy(&m_curS, &sBits, 4);
                            std::memcpy(&m_curT, &tBits, 4);
                            std::memcpy(&m_curQ, &qBits, 4);
                            if (m_curQ == 0.0f)
                                m_curQ = 1.0f;

                            const uint64_t cLo = loadLE64(ptr + 32);
                            const uint64_t cHi = loadLE64(ptr + 40);
                            m_curR = static_cast<uint8_t>(cLo);
                            m_curG = static_cast<uint8_t>(cLo >> 32);
                            m_curB = static_cast<uint8_t>(cHi);
                            m_curA = static_cast<uint8_t>(cHi >> 32);

                            const uint64_t xyzLo = loadLE64(ptr + 48);
                            const uint64_t xyzHi = loadLE64(ptr + 56);
                            const uint16_t x = static_cast<uint16_t>(xyzLo);
                            const uint16_t y = static_cast<uint16_t>(xyzLo >> 32);
                            const uint32_t z = isXyzf
                                ? static_cast<uint32_t>((xyzHi >> 4) & 0xFFFFFFu)
                                : static_cast<uint32_t>(xyzHi);
                            const uint8_t f = isXyzf ? static_cast<uint8_t>((xyzHi >> 36) & 0xFFu) : m_curFog;
                            const bool adk = ((xyzHi >> 47) & 1ull) != 0ull;

                            GSVertex &vtx = m_vtxQueue[(m_vtxCount < kMaxVerts) ? m_vtxCount : (m_vtxCount % kMaxVerts)];
                            vtx.x = static_cast<float>(x) * (1.0f / 16.0f);
                            vtx.y = static_cast<float>(y) * (1.0f / 16.0f);
                            vtx.z = static_cast<double>(z);
                            vtx.r = m_curR;
                            vtx.g = m_curG;
                            vtx.b = m_curB;
                            vtx.a = m_curA;
                            vtx.q = m_curQ;
                            vtx.s = m_curS;
                            vtx.t = m_curT;
                            vtx.u = m_curU;
                            vtx.v = m_curV;
                            vtx.fog = f;

                            ++m_vtxCount;
                            ++m_vtxIndex;
                            if (m_vtxCount >= 3)
                            {
                                if (!adk)
                                {
                                    s_batchedFogTriVerts.push_back(m_vtxQueue[0]);
                                    s_batchedFogTriVerts.push_back(m_vtxQueue[1]);
                                    s_batchedFogTriVerts.push_back(m_vtxQueue[2]);
                                }
                                if (primType == GS_PRIM_TRIANGLE)
                                {
                                    m_vtxCount = 0;
                                }
                                else if (primType == GS_PRIM_TRISTRIP)
                                {
                                    m_vtxQueue[0] = m_vtxQueue[1];
                                    m_vtxQueue[1] = m_vtxQueue[2];
                                    m_vtxCount = 2;
                                }
                                else // GS_PRIM_TRIFAN
                                {
                                    m_vtxQueue[1] = m_vtxQueue[2];
                                    m_vtxCount = 2;
                                }
                            }
                        }
                        if (!s_batchedFogTriVerts.empty())
                        {
                            const GSPrimitiveBatch stateHolder = buildDrawBatch(0);
                            m_backend->SubmitTriangles(stateHolder.state,
                                                       s_batchedFogTriVerts.data(),
                                                       static_cast<uint32_t>(s_batchedFogTriVerts.size() / 3u));
                        }
                    }
                    else
                    {
                        for (uint32_t loop = 0; loop < nloop; ++loop, ptr += 64)
                        {
                            const uint64_t fogHi = loadLE64(ptr + 8);
                            m_curFog = static_cast<uint8_t>((fogHi >> 36) & 0xFFu);

                            const uint64_t stLo = loadLE64(ptr + 16);
                            const uint64_t stHi = loadLE64(ptr + 24);
                            const uint32_t sBits = static_cast<uint32_t>(stLo);
                            const uint32_t tBits = static_cast<uint32_t>(stLo >> 32);
                            const uint32_t qBits = static_cast<uint32_t>(stHi);
                            std::memcpy(&m_curS, &sBits, 4);
                            std::memcpy(&m_curT, &tBits, 4);
                            std::memcpy(&m_curQ, &qBits, 4);
                            if (m_curQ == 0.0f)
                                m_curQ = 1.0f;

                            const uint64_t cLo = loadLE64(ptr + 32);
                            const uint64_t cHi = loadLE64(ptr + 40);
                            m_curR = static_cast<uint8_t>(cLo);
                            m_curG = static_cast<uint8_t>(cLo >> 32);
                            m_curB = static_cast<uint8_t>(cHi);
                            m_curA = static_cast<uint8_t>(cHi >> 32);

                            const uint64_t xyzLo = loadLE64(ptr + 48);
                            const uint64_t xyzHi = loadLE64(ptr + 56);
                            const uint16_t x = static_cast<uint16_t>(xyzLo);
                            const uint16_t y = static_cast<uint16_t>(xyzLo >> 32);
                            const uint32_t z = isXyzf
                                ? static_cast<uint32_t>((xyzHi >> 4) & 0xFFFFFFu)
                                : static_cast<uint32_t>(xyzHi);
                            const uint8_t f = isXyzf ? static_cast<uint8_t>((xyzHi >> 36) & 0xFFu) : m_curFog;
                            const bool adk = ((xyzHi >> 47) & 1ull) != 0ull;

                            GSVertex &vtx = m_vtxQueue[(m_vtxCount < kMaxVerts) ? m_vtxCount : (m_vtxCount % kMaxVerts)];
                            vtx.x = static_cast<float>(x) * (1.0f / 16.0f);
                            vtx.y = static_cast<float>(y) * (1.0f / 16.0f);
                            vtx.z = static_cast<double>(z);
                            vtx.r = m_curR;
                            vtx.g = m_curG;
                            vtx.b = m_curB;
                            vtx.a = m_curA;
                            vtx.q = m_curQ;
                            vtx.s = m_curS;
                            vtx.t = m_curT;
                            vtx.u = m_curU;
                            vtx.v = m_curV;
                            vtx.fog = f;
                            vertexKick(!adk);
                        }
                    }
                }
                else if (nreg == 3u && regs[0] == 0x02u && regs[1] == 0x01u && (regs[2] == 0x04u || regs[2] == 0x05u))
                {
                    const bool isXyzf = (regs[2] == 0x04u);
                    const bool canBatchTris =
                        (m_backend != nullptr) &&
                        m_debugHistoryPaused &&
                        !m_hasPreferredDisplaySource &&
                        (m_prim.type == GS_PRIM_TRISTRIP || m_prim.type == GS_PRIM_TRIANGLE || m_prim.type == GS_PRIM_TRIFAN) &&
                        nloop >= 3u;
                    if (canBatchTris)
                    {
                        static thread_local std::vector<GSVertex> s_batchedTriVerts;
                        s_batchedTriVerts.clear();
                        if (s_batchedTriVerts.capacity() < static_cast<size_t>(nloop) * 3u)
                            s_batchedTriVerts.reserve(static_cast<size_t>(nloop) * 3u);
                        const GSPrimType primType = m_prim.type;
                        for (uint32_t loop = 0; loop < nloop; ++loop, ptr += 48)
                        {
                            const uint64_t stLo = loadLE64(ptr);
                            const uint64_t stHi = loadLE64(ptr + 8);
                            const uint32_t sBits = static_cast<uint32_t>(stLo);
                            const uint32_t tBits = static_cast<uint32_t>(stLo >> 32);
                            const uint32_t qBits = static_cast<uint32_t>(stHi);
                            std::memcpy(&m_curS, &sBits, 4);
                            std::memcpy(&m_curT, &tBits, 4);
                            std::memcpy(&m_curQ, &qBits, 4);
                            if (m_curQ == 0.0f)
                                m_curQ = 1.0f;

                            const uint64_t cLo = loadLE64(ptr + 16);
                            const uint64_t cHi = loadLE64(ptr + 24);
                            m_curR = static_cast<uint8_t>(cLo);
                            m_curG = static_cast<uint8_t>(cLo >> 32);
                            m_curB = static_cast<uint8_t>(cHi);
                            m_curA = static_cast<uint8_t>(cHi >> 32);

                            const uint64_t xyzLo = loadLE64(ptr + 32);
                            const uint64_t xyzHi = loadLE64(ptr + 40);
                            const uint16_t x = static_cast<uint16_t>(xyzLo);
                            const uint16_t y = static_cast<uint16_t>(xyzLo >> 32);
                            const uint32_t z = isXyzf
                                ? static_cast<uint32_t>((xyzHi >> 4) & 0xFFFFFFu)
                                : static_cast<uint32_t>(xyzHi);
                            const uint8_t f = isXyzf ? static_cast<uint8_t>((xyzHi >> 36) & 0xFFu) : m_curFog;
                            const bool adk = ((xyzHi >> 47) & 1ull) != 0ull;

                            GSVertex &vtx = m_vtxQueue[(m_vtxCount < kMaxVerts) ? m_vtxCount : (m_vtxCount % kMaxVerts)];
                            vtx.x = static_cast<float>(x) * (1.0f / 16.0f);
                            vtx.y = static_cast<float>(y) * (1.0f / 16.0f);
                            vtx.z = static_cast<double>(z);
                            vtx.r = m_curR;
                            vtx.g = m_curG;
                            vtx.b = m_curB;
                            vtx.a = m_curA;
                            vtx.q = m_curQ;
                            vtx.s = m_curS;
                            vtx.t = m_curT;
                            vtx.u = m_curU;
                            vtx.v = m_curV;
                            vtx.fog = f;

                            ++m_vtxCount;
                            ++m_vtxIndex;
                            if (m_vtxCount >= 3)
                            {
                                if (!adk)
                                {
                                    s_batchedTriVerts.push_back(m_vtxQueue[0]);
                                    s_batchedTriVerts.push_back(m_vtxQueue[1]);
                                    s_batchedTriVerts.push_back(m_vtxQueue[2]);
                                }
                                if (primType == GS_PRIM_TRIANGLE)
                                {
                                    m_vtxCount = 0;
                                }
                                else if (primType == GS_PRIM_TRISTRIP)
                                {
                                    m_vtxQueue[0] = m_vtxQueue[1];
                                    m_vtxQueue[1] = m_vtxQueue[2];
                                    m_vtxCount = 2;
                                }
                                else // GS_PRIM_TRIFAN
                                {
                                    m_vtxQueue[1] = m_vtxQueue[2];
                                    m_vtxCount = 2;
                                }
                            }
                        }
                        if (!s_batchedTriVerts.empty())
                        {
                            const GSPrimitiveBatch stateHolder = buildDrawBatch(0);
                            m_backend->SubmitTriangles(stateHolder.state,
                                                       s_batchedTriVerts.data(),
                                                       static_cast<uint32_t>(s_batchedTriVerts.size() / 3u));
                        }
                    }
                    else
                    {
                        for (uint32_t loop = 0; loop < nloop; ++loop, ptr += 48)
                        {
                            const uint64_t stLo = loadLE64(ptr);
                            const uint64_t stHi = loadLE64(ptr + 8);
                            const uint32_t sBits = static_cast<uint32_t>(stLo);
                            const uint32_t tBits = static_cast<uint32_t>(stLo >> 32);
                            const uint32_t qBits = static_cast<uint32_t>(stHi);
                            std::memcpy(&m_curS, &sBits, 4);
                            std::memcpy(&m_curT, &tBits, 4);
                            std::memcpy(&m_curQ, &qBits, 4);
                            if (m_curQ == 0.0f)
                                m_curQ = 1.0f;

                            const uint64_t cLo = loadLE64(ptr + 16);
                            const uint64_t cHi = loadLE64(ptr + 24);
                            m_curR = static_cast<uint8_t>(cLo);
                            m_curG = static_cast<uint8_t>(cLo >> 32);
                            m_curB = static_cast<uint8_t>(cHi);
                            m_curA = static_cast<uint8_t>(cHi >> 32);

                            const uint64_t xyzLo = loadLE64(ptr + 32);
                            const uint64_t xyzHi = loadLE64(ptr + 40);
                            const uint16_t x = static_cast<uint16_t>(xyzLo);
                            const uint16_t y = static_cast<uint16_t>(xyzLo >> 32);
                            const uint32_t z = isXyzf
                                ? static_cast<uint32_t>((xyzHi >> 4) & 0xFFFFFFu)
                                : static_cast<uint32_t>(xyzHi);
                            const uint8_t f = isXyzf ? static_cast<uint8_t>((xyzHi >> 36) & 0xFFu) : m_curFog;
                            const bool adk = ((xyzHi >> 47) & 1ull) != 0ull;

                            GSVertex &vtx = m_vtxQueue[(m_vtxCount < kMaxVerts) ? m_vtxCount : (m_vtxCount % kMaxVerts)];
                            vtx.x = static_cast<float>(x) * (1.0f / 16.0f);
                            vtx.y = static_cast<float>(y) * (1.0f / 16.0f);
                            vtx.z = static_cast<float>(z);
                            vtx.r = m_curR;
                            vtx.g = m_curG;
                            vtx.b = m_curB;
                            vtx.a = m_curA;
                            vtx.q = m_curQ;
                            vtx.s = m_curS;
                            vtx.t = m_curT;
                            vtx.u = m_curU;
                            vtx.v = m_curV;
                            vtx.fog = f;
                            vertexKick(!adk);
                        }
                    }
                }
                else if (nreg == 2u && regs[0] == 0x01u && (regs[1] == 0x04u || regs[1] == 0x05u))
                {
                    const bool isXyzf = (regs[1] == 0x04u);
                    const bool canBatchTris =
                        (m_backend != nullptr) &&
                        m_debugHistoryPaused &&
                        !m_hasPreferredDisplaySource &&
                        (m_prim.type == GS_PRIM_TRISTRIP || m_prim.type == GS_PRIM_TRIANGLE || m_prim.type == GS_PRIM_TRIFAN) &&
                        nloop >= 3u;
                    if (canBatchTris)
                    {
                        static thread_local std::vector<GSVertex> s_batchedColTriVerts;
                        s_batchedColTriVerts.clear();
                        if (s_batchedColTriVerts.capacity() < static_cast<size_t>(nloop) * 3u)
                            s_batchedColTriVerts.reserve(static_cast<size_t>(nloop) * 3u);
                        const GSPrimType primType = m_prim.type;
                        for (uint32_t loop = 0; loop < nloop; ++loop, ptr += 32)
                        {
                            const uint64_t cLo = loadLE64(ptr);
                            const uint64_t cHi = loadLE64(ptr + 8);
                            m_curR = static_cast<uint8_t>(cLo);
                            m_curG = static_cast<uint8_t>(cLo >> 32);
                            m_curB = static_cast<uint8_t>(cHi);
                            m_curA = static_cast<uint8_t>(cHi >> 32);

                            const uint64_t xyzLo = loadLE64(ptr + 16);
                            const uint64_t xyzHi = loadLE64(ptr + 24);
                            const uint16_t x = static_cast<uint16_t>(xyzLo);
                            const uint16_t y = static_cast<uint16_t>(xyzLo >> 32);
                            const uint32_t z = isXyzf
                                ? static_cast<uint32_t>((xyzHi >> 4) & 0xFFFFFFu)
                                : static_cast<uint32_t>(xyzHi);
                            const uint8_t f = isXyzf ? static_cast<uint8_t>((xyzHi >> 36) & 0xFFu) : m_curFog;
                            const bool adk = ((xyzHi >> 47) & 1ull) != 0ull;

                            GSVertex &vtx = m_vtxQueue[(m_vtxCount < kMaxVerts) ? m_vtxCount : (m_vtxCount % kMaxVerts)];
                            vtx.x = static_cast<float>(x) * (1.0f / 16.0f);
                            vtx.y = static_cast<float>(y) * (1.0f / 16.0f);
                            vtx.z = static_cast<double>(z);
                            vtx.r = m_curR;
                            vtx.g = m_curG;
                            vtx.b = m_curB;
                            vtx.a = m_curA;
                            vtx.q = m_curQ;
                            vtx.s = m_curS;
                            vtx.t = m_curT;
                            vtx.u = m_curU;
                            vtx.v = m_curV;
                            vtx.fog = f;

                            ++m_vtxCount;
                            ++m_vtxIndex;
                            if (m_vtxCount >= 3)
                            {
                                if (!adk)
                                {
                                    s_batchedColTriVerts.push_back(m_vtxQueue[0]);
                                    s_batchedColTriVerts.push_back(m_vtxQueue[1]);
                                    s_batchedColTriVerts.push_back(m_vtxQueue[2]);
                                }
                                if (primType == GS_PRIM_TRIANGLE)
                                {
                                    m_vtxCount = 0;
                                }
                                else if (primType == GS_PRIM_TRISTRIP)
                                {
                                    m_vtxQueue[0] = m_vtxQueue[1];
                                    m_vtxQueue[1] = m_vtxQueue[2];
                                    m_vtxCount = 2;
                                }
                                else
                                {
                                    m_vtxQueue[1] = m_vtxQueue[2];
                                    m_vtxCount = 2;
                                }
                            }
                        }
                        if (!s_batchedColTriVerts.empty())
                        {
                            const GSPrimitiveBatch stateHolder = buildDrawBatch(0);
                            m_backend->SubmitTriangles(stateHolder.state,
                                                       s_batchedColTriVerts.data(),
                                                       static_cast<uint32_t>(s_batchedColTriVerts.size() / 3u));
                        }
                    }
                    else
                    {
                        for (uint32_t loop = 0; loop < nloop; ++loop, ptr += 32)
                        {
                            const uint64_t cLo = loadLE64(ptr);
                            const uint64_t cHi = loadLE64(ptr + 8);
                            m_curR = static_cast<uint8_t>(cLo);
                            m_curG = static_cast<uint8_t>(cLo >> 32);
                            m_curB = static_cast<uint8_t>(cHi);
                            m_curA = static_cast<uint8_t>(cHi >> 32);

                            const uint64_t xyzLo = loadLE64(ptr + 16);
                            const uint64_t xyzHi = loadLE64(ptr + 24);
                            const uint16_t x = static_cast<uint16_t>(xyzLo);
                            const uint16_t y = static_cast<uint16_t>(xyzLo >> 32);
                            const uint32_t z = isXyzf
                                ? static_cast<uint32_t>((xyzHi >> 4) & 0xFFFFFFu)
                                : static_cast<uint32_t>(xyzHi);
                            const uint8_t f = isXyzf ? static_cast<uint8_t>((xyzHi >> 36) & 0xFFu) : m_curFog;
                            const bool adk = ((xyzHi >> 47) & 1ull) != 0ull;

                            GSVertex &vtx = m_vtxQueue[(m_vtxCount < kMaxVerts) ? m_vtxCount : (m_vtxCount % kMaxVerts)];
                            vtx.x = static_cast<float>(x) * (1.0f / 16.0f);
                            vtx.y = static_cast<float>(y) * (1.0f / 16.0f);
                            vtx.z = static_cast<double>(z);
                            vtx.r = m_curR;
                            vtx.g = m_curG;
                            vtx.b = m_curB;
                            vtx.a = m_curA;
                            vtx.q = m_curQ;
                            vtx.s = m_curS;
                            vtx.t = m_curT;
                            vtx.u = m_curU;
                            vtx.v = m_curV;
                            vtx.fog = f;
                            vertexKick(!adk);
                        }
                    }
                }
                else if (nreg == 2u && regs[0] == 0x03u && (regs[1] == 0x05u || regs[1] == 0x04u))
                {
                    const bool isXyzf = (regs[1] == 0x04u);
                    for (uint32_t loop = 0; loop < nloop; ++loop, ptr += 32)
                    {
                        const uint64_t uvLo = loadLE64(ptr);
                        m_curU = static_cast<uint16_t>(uvLo & 0x3FFFu);
                        m_curV = static_cast<uint16_t>((uvLo >> 32) & 0x3FFFu);

                        const uint64_t xyzLo = loadLE64(ptr + 16);
                        const uint64_t xyzHi = loadLE64(ptr + 24);
                        const uint16_t x = static_cast<uint16_t>(xyzLo);
                        const uint16_t y = static_cast<uint16_t>(xyzLo >> 32);
                        const uint32_t z = isXyzf
                            ? static_cast<uint32_t>((xyzHi >> 4) & 0xFFFFFFu)
                            : static_cast<uint32_t>(xyzHi);
                        const uint8_t f = isXyzf ? static_cast<uint8_t>((xyzHi >> 36) & 0xFFu) : m_curFog;
                        const bool adk = ((xyzHi >> 47) & 1ull) != 0ull;

                        GSVertex &vtx = m_vtxQueue[(m_vtxCount < kMaxVerts) ? m_vtxCount : (m_vtxCount % kMaxVerts)];
                        vtx.x = static_cast<float>(x) * (1.0f / 16.0f);
                        vtx.y = static_cast<float>(y) * (1.0f / 16.0f);
                        vtx.z = static_cast<float>(z);
                        vtx.r = m_curR;
                        vtx.g = m_curG;
                        vtx.b = m_curB;
                        vtx.a = m_curA;
                        vtx.q = m_curQ;
                        vtx.s = m_curS;
                        vtx.t = m_curT;
                        vtx.u = m_curU;
                        vtx.v = m_curV;
                        vtx.fog = f;
                        vertexKick(!adk);
                    }
                }
#endif
                else
                {
                    for (uint32_t loop = 0; loop < nloop; ++loop)
                    {
                        for (uint32_t r = 0; r < nreg; ++r, ptr += 16)
                        {
                            const uint64_t lo = loadLE64(ptr);
                            const uint64_t hi = loadLE64(ptr + 8);
                            writeRegisterPacked(regs[r], lo, hi);
                        }
                    }
                }
            }
            else
            {
                for (uint32_t loop = 0; loop < nloop; ++loop)
                {
                    for (uint32_t r = 0; r < nreg; ++r)
                    {
                        if (offset + 16 > sizeBytes)
                            return;
                        uint64_t lo = loadLE64(data + offset);
                        uint64_t hi = loadLE64(data + offset + 8);
                        offset += 16;
                        writeRegisterPacked(regs[r], lo, hi);
                    }
                }
            }
        }
        else if (flg == GIF_FMT_REGLIST)
        {
            const uint64_t totalBytes64 = static_cast<uint64_t>(nloop) * static_cast<uint64_t>(nreg) * 8ull;
            if (totalBytes64 <= static_cast<uint64_t>(sizeBytes - offset))
            {
                const uint8_t *ptr = data + offset;
                offset += static_cast<uint32_t>(totalBytes64);
                for (uint32_t loop = 0; loop < nloop; ++loop)
                {
                    for (uint32_t r = 0; r < nreg; ++r, ptr += 8)
                    {
                        writeRegisterUnlocked(regs[r], loadLE64(ptr));
                    }
                }
            }
            else
            {
                for (uint32_t loop = 0; loop < nloop; ++loop)
                {
                    for (uint32_t r = 0; r < nreg; ++r)
                    {
                        if (offset + 8 > sizeBytes)
                            return;
                        writeRegisterUnlocked(regs[r], loadLE64(data + offset));
                        offset += 8;
                    }
                }
            }
            if ((nloop * nreg) & 1)
                offset += 8;
        }
        else if (flg == GIF_FMT_IMAGE || flg == GIF_FMT_DISABLED)
        {
            // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
            uint32_t imageBytes = nloop * 16;
            if (offset + imageBytes > sizeBytes)
                imageBytes = sizeBytes - offset;
            if (imageBytes > 0u)
                processImageData(data + offset, imageBytes);
            offset += imageBytes;
        }
    }
}

bool GS::processNativePackedGIFPacket(const uint8_t *data, uint32_t sizeBytes)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (!data || sizeBytes < 16u || !m_backend)
        return false;

    if (!validatePackedGifPacket(data, sizeBytes))
        return false;

    const bool processed = visitPackedGifPacket(data, sizeBytes, [&](const PackedGifPacketTag &tag)
                                                {
        m_curQ = 1.0f;

        recordGifTagDebugEventUnlocked(sizeBytes, tag.nloop, GIF_FMT_PACKED, tag.nreg);

        const bool pre = ((tag.lo >> 46u) & 1u) != 0u;
        if (pre)
            writeRegisterUnlocked(GS_REG_PRIM, (tag.lo >> 47u) & 0x7FFu);

        uint32_t offset = tag.payloadOffset;
        for (uint32_t loop = 0u; loop < tag.nloop; ++loop)
        {
            for (uint32_t r = 0u; r < tag.nreg; ++r)
            {
                const uint64_t lo = loadLE64(data + offset);
                const uint64_t hi = loadLE64(data + offset + 8u);
                offset += 16u;
                writeRegisterPacked(tag.regs[r], lo, hi);
            }
        }

        return true; });

    if (!processed)
        return false;

    ++m_nativePackedGIFPacketCount;
    return true;
}

void GS::uploadImageNative(uint64_t bitbltbuf,
                           uint64_t trxpos,
                           uint64_t trxreg,
                           uint64_t trxdir,
                           const uint8_t *data,
                           uint32_t sizeBytes)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    uploadImageNativeUnlocked(bitbltbuf, trxpos, trxreg, trxdir, data, sizeBytes);
}

void GS::uploadImageNativeUnlocked(uint64_t bitbltbuf,
                                   uint64_t trxpos,
                                   uint64_t trxreg,
                                   uint64_t trxdir,
                                   const uint8_t *data,
                                   uint32_t sizeBytes)
{
    if (!data || sizeBytes == 0 || !m_backend)
        return;

    writeRegisterUnlocked(GS_REG_BITBLTBUF, bitbltbuf);
    writeRegisterUnlocked(GS_REG_TRXPOS, trxpos);
    writeRegisterUnlocked(GS_REG_TRXREG, trxreg);
    writeRegisterUnlocked(GS_REG_TRXDIR, trxdir);
    processImageData(data, sizeBytes);
    ++m_nativeImageUploadCount;
}

bool GS::tryProcessNativeImageUploadPacket(const uint8_t *data, uint32_t sizeBytes)
{
    constexpr uint32_t kSetupRegisters = 4u;
    constexpr uint32_t kPackedAdPayloadBytes = kSetupRegisters * 16u;
    constexpr uint64_t kPackedAdDescriptor = 0x0Eull;

    if (!data || sizeBytes < 16u + kPackedAdPayloadBytes + 16u)
        return false;

    const uint64_t setupTagLo = loadLE64(data);
    const uint64_t setupTagHi = loadLE64(data + 8u);
    const uint32_t setupNloop = static_cast<uint32_t>(setupTagLo & 0x7FFFu);
    const uint8_t setupFlg = static_cast<uint8_t>((setupTagLo >> 58u) & 0x3u);
    uint32_t setupNreg = static_cast<uint32_t>((setupTagLo >> 60u) & 0xFu);
    if (setupNreg == 0u)
        setupNreg = 16u;

    if (setupNloop != kSetupRegisters ||
        setupFlg != GIF_FMT_PACKED ||
        setupNreg != 1u ||
        (setupTagHi & 0xFull) != kPackedAdDescriptor)
    {
        return false;
    }

    uint64_t regs[kSetupRegisters] = {};
    uint32_t offset = 16u;
    constexpr uint8_t expectedRegs[kSetupRegisters] = {
        GS_REG_BITBLTBUF,
        GS_REG_TRXPOS,
        GS_REG_TRXREG,
        GS_REG_TRXDIR,
    };

    for (uint32_t i = 0; i < kSetupRegisters; ++i)
    {
        regs[i] = loadLE64(data + offset);
        const uint64_t reg = loadLE64(data + offset + 8u);
        if ((reg & 0xFFu) != expectedRegs[i])
            return false;
        offset += 16u;
    }

    const uint32_t trxdirMode = static_cast<uint32_t>(regs[3] & 0x3ull);
    const uint32_t rrw = static_cast<uint32_t>(regs[2] & 0xFFFull);
    const uint32_t rrh = static_cast<uint32_t>((regs[2] >> 32u) & 0xFFFull);
    if (trxdirMode != 0u || rrw == 0u || rrh == 0u)
        return false;

    if (offset + 16u > sizeBytes)
        return false;

    const uint64_t imageTagLo = loadLE64(data + offset);
    const uint8_t imageFlg = static_cast<uint8_t>((imageTagLo >> 58u) & 0x3u);
    const uint32_t imageNloop = static_cast<uint32_t>(imageTagLo & 0x7FFFu);
    if (imageFlg != GIF_FMT_IMAGE || imageNloop == 0u)
        return false;

    offset += 16u;
    const uint64_t imageBytes64 = static_cast<uint64_t>(imageNloop) * 16ull;
    if (imageBytes64 > 0xFFFFFFFFull)
        return false;
    const uint32_t imageBytes = static_cast<uint32_t>(imageBytes64);
    if (offset + imageBytes != sizeBytes)
        return false;

    uploadImageNativeUnlocked(regs[0], regs[1], regs[2], regs[3], data + offset, imageBytes);
    return true;
}

void GS::writeRegisterPacked(uint8_t regDesc, uint64_t lo, uint64_t hi)
{
    switch (regDesc)
    {
    case 0x00:
        writeRegisterUnlocked(GS_REG_PRIM, lo & 0x7FF);
        break;
    case 0x01:
    {
        m_curR = static_cast<uint8_t>(lo & 0xFF);
        m_curG = static_cast<uint8_t>((lo >> 32) & 0xFF);
        m_curB = static_cast<uint8_t>(hi & 0xFF);
        m_curA = static_cast<uint8_t>((hi >> 32) & 0xFF);
        break;
    }
    case 0x02:
    {
        uint32_t sBits = static_cast<uint32_t>(lo & 0xFFFFFFFF);
        uint32_t tBits = static_cast<uint32_t>((lo >> 32) & 0xFFFFFFFF);
        uint32_t qBits = static_cast<uint32_t>(hi & 0xFFFFFFFF);
        std::memcpy(&m_curS, &sBits, 4);
        std::memcpy(&m_curT, &tBits, 4);
        std::memcpy(&m_curQ, &qBits, 4);
        if (m_curQ == 0.0f)
            m_curQ = 1.0f;
        break;
    }
    case 0x03:
        m_curU = static_cast<uint16_t>(lo & 0x3FFFu);
        m_curV = static_cast<uint16_t>((lo >> 32) & 0x3FFFu);
        break;
    case 0x04:
    {
        uint16_t x = static_cast<uint16_t>(lo & 0xFFFF);
        uint16_t y = static_cast<uint16_t>((lo >> 32) & 0xFFFF);
        uint32_t z = static_cast<uint32_t>((hi >> 4) & 0xFFFFFF);
        uint8_t f = static_cast<uint8_t>((hi >> 36) & 0xFF);
        bool adk = ((hi >> 47) & 1) != 0;
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyzf] idx=" << debugIndex
                                                    << " x=" << x
                                                    << " y=" << y
                                                    << " z=0x" << std::hex << z
                                                    << std::dec
                                                    << " fog=" << static_cast<uint32_t>(f)
                                                    << " kick=" << static_cast<uint32_t>(!adk ? 1u : 0u)
                                                    << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                    << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[(m_vtxCount < kMaxVerts) ? m_vtxCount : (m_vtxCount % kMaxVerts)];
        vtx.x = static_cast<float>(x) / 16.0f;
        vtx.y = static_cast<float>(y) / 16.0f;
        vtx.z = static_cast<float>(z);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = f;
        vertexKick(!adk);
        break;
    }
    case 0x05:
    {
        uint16_t x = static_cast<uint16_t>(lo & 0xFFFF);
        uint16_t y = static_cast<uint16_t>((lo >> 32) & 0xFFFF);
        uint32_t z = static_cast<uint32_t>(hi & 0xFFFFFFFF);
        bool adk = ((hi >> 47) & 1) != 0;
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyz] idx=" << debugIndex
                                                   << " x=" << x
                                                   << " y=" << y
                                                   << " z=0x" << std::hex << z
                                                   << std::dec
                                                   << " kick=" << static_cast<uint32_t>(!adk ? 1u : 0u)
                                                   << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                   << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[(m_vtxCount < kMaxVerts) ? m_vtxCount : (m_vtxCount % kMaxVerts)];
        vtx.x = static_cast<float>(x) / 16.0f;
        vtx.y = static_cast<float>(y) / 16.0f;
        vtx.z = static_cast<float>(z);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = m_curFog;
        vertexKick(!adk);
        break;
    }
    case 0x0A:
        m_curFog = static_cast<uint8_t>((hi >> 36) & 0xFF);
        break;
    case 0x0C:
    {
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyzf3] idx=" << debugIndex
                                                     << " x=" << static_cast<uint32_t>(lo & 0xFFFFu)
                                                     << " y=" << static_cast<uint32_t>((lo >> 32) & 0xFFFFu)
                                                     << " kick=0"
                                                     << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                     << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[(m_vtxCount < kMaxVerts) ? m_vtxCount : (m_vtxCount % kMaxVerts)];
        vtx.x = static_cast<float>(lo & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((lo >> 32) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<float>((hi >> 4) & 0xFFFFFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = static_cast<uint8_t>((hi >> 36) & 0xFF);
        vertexKick(false);
        break;
    }
    case 0x0D:
    {
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t debugIndex = s_debugGsPackedVertexCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 64u)
            {
                RUNTIME_LOG("[gs:packed-xyz3] idx=" << debugIndex
                                                    << " x=" << static_cast<uint32_t>(lo & 0xFFFFu)
                                                    << " y=" << static_cast<uint32_t>((lo >> 32) & 0xFFFFu)
                                                    << " kick=0"
                                                    << " prim=" << static_cast<uint32_t>(m_prim.type)
                                                    << std::endl);
            }
        });
        GSVertex &vtx = m_vtxQueue[(m_vtxCount < kMaxVerts) ? m_vtxCount : (m_vtxCount % kMaxVerts)];
        vtx.x = static_cast<float>(lo & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((lo >> 32) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<float>(hi & 0xFFFFFFFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = m_curFog;
        vertexKick(false);
        break;
    }
    case 0x0E:
    {
        uint8_t addr = static_cast<uint8_t>(hi & 0xFF);
        writeRegisterUnlocked(addr, lo);
        break;
    }
    case 0x0F:
        break;
    default:
        writeRegisterUnlocked(regDesc, lo);
        break;
    }
}

void GS::writeRegister(uint8_t regAddr, uint64_t value)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    writeRegisterUnlocked(regAddr, value);
}

void GS::writeRegisterUnlocked(uint8_t regAddr, uint64_t value)
{
    PS2_IF_AGRESSIVE_LOGS({
        const bool interestingReg =
            regAddr == GS_REG_PRIM ||
            regAddr == GS_REG_RGBAQ ||
            regAddr == GS_REG_ST ||
            regAddr == GS_REG_UV ||
            regAddr == GS_REG_XYZ2 ||
            regAddr == GS_REG_XYZ3 ||
            regAddr == GS_REG_XYZF2 ||
            regAddr == GS_REG_XYZF3 ||
            regAddr == GS_REG_TEX0_1 ||
            regAddr == GS_REG_TEX0_2 ||
            regAddr == GS_REG_TEX2_1 ||
            regAddr == GS_REG_TEX2_2 ||
            regAddr == GS_REG_TEXCLUT ||
            regAddr == GS_REG_TEXA ||
            regAddr == GS_REG_XYOFFSET_1 ||
            regAddr == GS_REG_XYOFFSET_2 ||
            regAddr == GS_REG_SCISSOR_1 ||
            regAddr == GS_REG_SCISSOR_2 ||
            regAddr == GS_REG_FRAME_1 ||
            regAddr == GS_REG_FRAME_2 ||
            regAddr == GS_REG_ALPHA_1 ||
            regAddr == GS_REG_ALPHA_2 ||
            regAddr == GS_REG_TEST_1 ||
            regAddr == GS_REG_TEST_2 ||
            regAddr == GS_REG_BITBLTBUF ||
            regAddr == GS_REG_TRXPOS ||
            regAddr == GS_REG_TRXREG ||
            regAddr == GS_REG_TRXDIR;
        if (interestingReg)
        {
            const uint32_t debugIndex = s_debugGsRegisterCount.fetch_add(1, std::memory_order_relaxed);
            if (debugIndex < 128u)
            {
                RUNTIME_LOG("[gs:reg] idx=" << debugIndex
                                            << " reg=0x" << std::hex << static_cast<uint32_t>(regAddr)
                                            << " value=0x" << value
                                            << std::dec
                                            << std::endl);
            }
        }
    });

    PS2_IF_AGRESSIVE_LOGS({
        const bool isCopyRelevantReg =
            regAddr == GS_REG_PRIM ||
            regAddr == GS_REG_TEX0_2 ||
            regAddr == GS_REG_TEX1_2 ||
            regAddr == GS_REG_ALPHA_2 ||
            regAddr == GS_REG_TEST_2 ||
            regAddr == GS_REG_PABE ||
            regAddr == GS_REG_FRAME_2 ||
            regAddr == GS_REG_XYOFFSET_2 ||
            regAddr == GS_REG_SCISSOR_2;
        if (isCopyRelevantReg &&
            s_debugCopyRegCount.fetch_add(1u, std::memory_order_relaxed) < 64u)
        {
            RUNTIME_LOG("[gs:copy-reg] reg=0x"
                        << std::hex << static_cast<uint32_t>(regAddr)
                        << " value=0x" << value
                        << std::dec
                        << " primCtxt=" << static_cast<uint32_t>(m_prim.ctxt)
                        << " ctx0fbp=" << m_ctx[0].frame.fbp
                        << " ctx1fbp=" << m_ctx[1].frame.fbp
                        << std::endl);
        }
    });

    switch (regAddr)
    {
    case GS_REG_PRIM:
    {
        m_primRegister = decodePrimRegister(value);
        if (m_prmodecont)
        {
            m_prim = m_primRegister;
        }
        else
        {
            // PRIM always selects the primitive topology. With AC=0, all
            // rendering attributes remain sourced from PRMODE.
            m_prim.type = m_primRegister.type;
        }
        m_vtxCount = 0;
        m_vtxIndex = 0;
        break;
    }
    case GS_REG_RGBAQ:
    {
        m_curR = static_cast<uint8_t>(value & 0xFF);
        m_curG = static_cast<uint8_t>((value >> 8) & 0xFF);
        m_curB = static_cast<uint8_t>((value >> 16) & 0xFF);
        m_curA = static_cast<uint8_t>((value >> 24) & 0xFF);
        uint32_t qBits = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        std::memcpy(&m_curQ, &qBits, 4);
        if (m_curQ == 0.0f)
            m_curQ = 1.0f;
        break;
    }
    case GS_REG_ST:
    {
        uint32_t sBits = static_cast<uint32_t>(value & 0xFFFFFFFF);
        uint32_t tBits = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        std::memcpy(&m_curS, &sBits, 4);
        std::memcpy(&m_curT, &tBits, 4);
        break;
    }
    case GS_REG_UV:
    {
        m_curU = static_cast<uint16_t>(value & 0x3FFFu);
        m_curV = static_cast<uint16_t>((value >> 16) & 0x3FFFu);
        break;
    }
    case GS_REG_XYZF2:
    case GS_REG_XYZF3:
    {
        GSVertex &vtx = m_vtxQueue[(m_vtxCount < kMaxVerts) ? m_vtxCount : (m_vtxCount % kMaxVerts)];
        vtx.x = static_cast<float>(value & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((value >> 16) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<double>((value >> 32) & 0xFFFFFF);
        vtx.fog = static_cast<uint8_t>((value >> 56) & 0xFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vertexKick(regAddr == GS_REG_XYZF2);
        break;
    }
    case GS_REG_XYZ2:
    case GS_REG_XYZ3:
    {
        GSVertex &vtx = m_vtxQueue[(m_vtxCount < kMaxVerts) ? m_vtxCount : (m_vtxCount % kMaxVerts)];
        vtx.x = static_cast<float>(value & 0xFFFF) / 16.0f;
        vtx.y = static_cast<float>((value >> 16) & 0xFFFF) / 16.0f;
        vtx.z = static_cast<double>((value >> 32) & 0xFFFFFFFF);
        vtx.r = m_curR;
        vtx.g = m_curG;
        vtx.b = m_curB;
        vtx.a = m_curA;
        vtx.q = m_curQ;
        vtx.s = m_curS;
        vtx.t = m_curT;
        vtx.u = m_curU;
        vtx.v = m_curV;
        vtx.fog = m_curFog;
        vertexKick(regAddr == GS_REG_XYZ2);
        break;
    }
    case GS_REG_TEX0_1:
    case GS_REG_TEX0_2:
    {
        int ci = (regAddr == GS_REG_TEX0_2) ? 1 : 0;
        auto &t = m_ctx[ci].tex0;
        t.tbp0 = static_cast<uint32_t>(value & 0x3FFF);
        t.tbw = static_cast<uint8_t>((value >> 14) & 0x3F);
        t.psm = static_cast<uint8_t>((value >> 20) & 0x3F);
        t.tw = static_cast<uint8_t>((value >> 26) & 0xF);
        t.th = static_cast<uint8_t>((value >> 30) & 0xF);
        t.tcc = static_cast<uint8_t>((value >> 34) & 0x1);
        t.tfx = static_cast<uint8_t>((value >> 35) & 0x3);
        t.cbp = static_cast<uint32_t>((value >> 37) & 0x3FFF);
        t.cpsm = static_cast<uint8_t>((value >> 51) & 0xF);
        t.csm = static_cast<uint8_t>((value >> 55) & 0x1);
        t.csa = static_cast<uint8_t>((value >> 56) & 0x1F);
        t.cld = static_cast<uint8_t>((value >> 61) & 0x7);
        m_backend->LoadClut(t, m_texclut);
        break;
    }
    case GS_REG_CLAMP_1:
    case GS_REG_CLAMP_2:
    {
        int ci = (regAddr == GS_REG_CLAMP_2) ? 1 : 0;
        m_ctx[ci].clamp = value;
        break;
    }
    case GS_REG_FOG:
        m_curFog = static_cast<uint8_t>((value >> 56) & 0xFF);
        break;
    case GS_REG_TEX1_1:
    case GS_REG_TEX1_2:
    {
        int ci = (regAddr == GS_REG_TEX1_2) ? 1 : 0;
        m_ctx[ci].tex1 = value;
        break;
    }
    case GS_REG_TEX2_1:
    case GS_REG_TEX2_2:
    {
        int ci = (regAddr == GS_REG_TEX2_2) ? 1 : 0;
        auto &t = m_ctx[ci].tex0;
        t.psm = static_cast<uint8_t>((value >> 20) & 0x3F);
        t.cbp = static_cast<uint32_t>((value >> 37) & 0x3FFF);
        t.cpsm = static_cast<uint8_t>((value >> 51) & 0xF);
        t.csm = static_cast<uint8_t>((value >> 55) & 0x1);
        t.csa = static_cast<uint8_t>((value >> 56) & 0x1F);
        t.cld = static_cast<uint8_t>((value >> 61) & 0x7);
        m_backend->LoadClut(t, m_texclut);
        break;
    }
    case GS_REG_XYOFFSET_1:
    case GS_REG_XYOFFSET_2:
    {
        int ci = (regAddr == GS_REG_XYOFFSET_2) ? 1 : 0;
        m_ctx[ci].xyoffset.ofx = static_cast<uint16_t>(value & 0xFFFF);
        m_ctx[ci].xyoffset.ofy = static_cast<uint16_t>((value >> 32) & 0xFFFF);
        break;
    }
    case GS_REG_PRMODECONT:
    {
        m_prmodecont = (value & 1) != 0;
        const GSPrimType type = m_primRegister.type;
        m_prim = m_prmodecont ? m_primRegister : m_prmodeRegister;
        m_prim.type = type;
        break;
    }
    case GS_REG_PRMODE:
    {
        m_prmodeRegister = decodePrimRegister(value);
        if (!m_prmodecont)
        {
            const GSPrimType type = m_primRegister.type;
            m_prim = m_prmodeRegister;
            m_prim.type = type;
        }
        break;
    }
    case GS_REG_TEXCLUT:
        m_texclut.cbw = static_cast<uint8_t>(value & 0x3Fu);
        m_texclut.cou = static_cast<uint8_t>((value >> 6) & 0x3Fu);
        m_texclut.cov = static_cast<uint16_t>((value >> 12) & 0x3FFu);
        break;
    case GS_REG_SCISSOR_1:
    case GS_REG_SCISSOR_2:
    {
        int ci = (regAddr == GS_REG_SCISSOR_2) ? 1 : 0;
        m_ctx[ci].scissor.x0 = static_cast<uint16_t>(value & 0x7FF);
        m_ctx[ci].scissor.x1 = static_cast<uint16_t>((value >> 16) & 0x7FF);
        m_ctx[ci].scissor.y0 = static_cast<uint16_t>((value >> 32) & 0x7FF);
        m_ctx[ci].scissor.y1 = static_cast<uint16_t>((value >> 48) & 0x7FF);
        break;
    }
    case GS_REG_ALPHA_1:
    case GS_REG_ALPHA_2:
    {
        int ci = (regAddr == GS_REG_ALPHA_2) ? 1 : 0;
        m_ctx[ci].alpha = value;
        break;
    }
    case GS_REG_TEST_1:
    case GS_REG_TEST_2:
    {
        int ci = (regAddr == GS_REG_TEST_2) ? 1 : 0;
        m_ctx[ci].test = value;
        break;
    }
    case GS_REG_FRAME_1:
    case GS_REG_FRAME_2:
    {
        int ci = (regAddr == GS_REG_FRAME_2) ? 1 : 0;
        m_ctx[ci].frame.fbp = static_cast<uint32_t>(value & 0x1FF);
        m_ctx[ci].frame.fbw = static_cast<uint32_t>((value >> 16) & 0x3F);
        m_ctx[ci].frame.psm = static_cast<uint8_t>((value >> 24) & 0x3F);
        m_ctx[ci].frame.fbmsk = static_cast<uint32_t>((value >> 32) & 0xFFFFFFFF);
        break;
    }
    case GS_REG_ZBUF_1:
    case GS_REG_ZBUF_2:
    {
        int ci = (regAddr == GS_REG_ZBUF_2) ? 1 : 0;
        m_ctx[ci].zbuf.zbp = value & 0x1FF;
        m_ctx[ci].zbuf.psm = ((value >> 24) & 0xF) | 0x30;
        m_ctx[ci].zbuf.zmask = (value >> 32) & 1;
        break;
    }
    case GS_REG_FBA_1:
    case GS_REG_FBA_2:
    {
        int ci = (regAddr == GS_REG_FBA_2) ? 1 : 0;
        m_ctx[ci].fba = value;
        break;
    }
    case GS_REG_BITBLTBUF:
    {
        m_bitbltbuf.sbp = static_cast<uint32_t>(value & 0x3FFF);
        m_bitbltbuf.sbw = static_cast<uint8_t>((value >> 16) & 0x3F);
        m_bitbltbuf.spsm = static_cast<uint8_t>((value >> 24) & 0x3F);
        m_bitbltbuf.dbp = static_cast<uint32_t>((value >> 32) & 0x3FFF);
        m_bitbltbuf.dbw = static_cast<uint8_t>((value >> 48) & 0x3F);
        m_bitbltbuf.dpsm = static_cast<uint8_t>((value >> 56) & 0x3F);
        break;
    }
    case GS_REG_TRXPOS:
    {
        m_trxpos.ssax = static_cast<uint16_t>(value & 0x7FF);
        m_trxpos.ssay = static_cast<uint16_t>((value >> 16) & 0x7FF);
        m_trxpos.dsax = static_cast<uint16_t>((value >> 32) & 0x7FF);
        m_trxpos.dsay = static_cast<uint16_t>((value >> 48) & 0x7FF);
        m_trxpos.dir = static_cast<uint8_t>((value >> 59) & 0x3);
        break;
    }
    case GS_REG_TRXREG:
    {
        m_trxreg.rrw = static_cast<uint16_t>(value & 0xFFF);
        m_trxreg.rrh = static_cast<uint16_t>((value >> 32) & 0xFFF);
        break;
    }
    case GS_REG_TRXDIR:
    {
        m_trxdir = static_cast<uint32_t>(value & 0x3);

        if (m_backend)
        {
            GSTransferCommand command{};
            command.bitbltbuf = m_bitbltbuf;
            command.trxpos = m_trxpos;
            command.trxreg = m_trxreg;
            command.direction = m_trxdir;
            m_backend->BeginTransfer(command);
        }
        recordTransferDebugEventUnlocked();
        break;
    }
    case GS_REG_HWREG:
    {
        uint8_t buf[8];
        std::memcpy(buf, &value, 8);
        processImageData(buf, 8);
        break;
    }
    case GS_REG_PABE:
        m_pabe = (value & 1u) != 0u;
        break;
    case GS_REG_FOGCOL:
        m_fogR = static_cast<uint8_t>(value & 0xFFu);
        m_fogG = static_cast<uint8_t>((value >> 8) & 0xFFu);
        m_fogB = static_cast<uint8_t>((value >> 16) & 0xFFu);
        break;
    case GS_REG_TEXFLUSH:
        if (m_backend)
            m_backend->TextureFlush();
        break;
    case GS_REG_SCANMSK:
        m_scanmsk = value;
        break;
    case GS_REG_DIMX:
        m_dimx = value;
        break;
    case GS_REG_DTHE:
        m_dthe = value;
        break;
    case GS_REG_COLCLAMP:
        m_colclamp = value;
        break;
    case GS_REG_MIPTBP1_1:
    case GS_REG_MIPTBP1_2:
    {
        const int ci = (regAddr == GS_REG_MIPTBP1_2) ? 1 : 0;
        m_ctx[ci].miptbp1 = value;
        break;
    }
    case GS_REG_MIPTBP2_1:
    case GS_REG_MIPTBP2_2:
    {
        const int ci = (regAddr == GS_REG_MIPTBP2_2) ? 1 : 0;
        m_ctx[ci].miptbp2 = value;
        break;
    }
    case GS_REG_TEXA:
    {
        m_texa.ta0 = static_cast<uint8_t>(value & 0xFFu);
        m_texa.aem = ((value >> 15) & 0x1u) != 0u;
        m_texa.ta1 = static_cast<uint8_t>((value >> 32) & 0xFFu);
        PS2_IF_AGRESSIVE_LOGS({
            const uint32_t texaIndex = s_debugTexaWriteCount.fetch_add(1u, std::memory_order_relaxed);
            if (texaIndex < 24u)
            {
                RUNTIME_LOG("[gs:texa] idx=" << texaIndex
                                             << " value=0x" << std::hex << value
                                             << " ta0=0x" << ((value >> 0) & 0xFFu)
                                             << " aem=" << ((value >> 15) & 0x1u)
                                             << " ta1=0x" << ((value >> 32) & 0xFFu)
                                             << std::dec
                                             << std::endl);
            }
        });
        break;
    }
    case GS_REG_SIGNAL:
    {
        if (m_privRegs)
        {
            uint32_t id = static_cast<uint32_t>(value & 0xFFFFFFFF);
            uint32_t mask = static_cast<uint32_t>(value >> 32);
            uint32_t lo = static_cast<uint32_t>(m_privRegs->siglblid & 0xFFFFFFFF);
            lo = (lo & ~mask) | (id & mask);
            m_privRegs->siglblid = (m_privRegs->siglblid & 0xFFFFFFFF00000000ULL) | lo;
            m_privRegs->csr.fetch_or(0x1);
        }
        break;
    }
    case GS_REG_FINISH:
    {
        if (m_backend)
        {
            m_backend->Flush();
            m_backend->Sync(GSSyncReason::Finish);
        }
        if (m_privRegs)
            m_privRegs->csr.fetch_or(0x2);
        break;
    }
    case GS_REG_LABEL:
    {
        if (m_privRegs)
        {
            uint32_t id = static_cast<uint32_t>(value & 0xFFFFFFFF);
            uint32_t mask = static_cast<uint32_t>(value >> 32);
            uint32_t hi = static_cast<uint32_t>(m_privRegs->siglblid >> 32);
            hi = (hi & ~mask) | (id & mask);
            m_privRegs->siglblid = (static_cast<uint64_t>(hi) << 32) | (m_privRegs->siglblid & 0xFFFFFFFF);
        }
        break;
    }
    case 0x59:
        if (m_privRegs)
            m_privRegs->dispfb1 = value;
        break;
    case 0x5a:
        if (m_privRegs)
            m_privRegs->display1 = value;
        break;
    case 0x5b:
        if (m_privRegs)
            m_privRegs->dispfb2 = value;
        break;
    case 0x5c:
        if (m_privRegs)
            m_privRegs->display2 = value;
        break;
    case 0x5f:
        if (m_privRegs)
            m_privRegs->bgcolor = value;
        break;
    default:
        break;
    }

    if (regAddr != GS_REG_RGBAQ && regAddr != GS_REG_ST && regAddr != GS_REG_UV &&
        regAddr != GS_REG_XYZF2 && regAddr != GS_REG_XYZF3 &&
        regAddr != GS_REG_XYZ2 && regAddr != GS_REG_XYZ3 &&
        regAddr != GS_REG_FOG && regAddr != GS_REG_HWREG)
    {
        s_gsDrawStateGen.fetch_add(1u, std::memory_order_relaxed);
    }

    if (!m_debugHistoryPaused)
        recordRegisterDebugEventUnlocked(regAddr, value);
}

void GS::vertexKick(bool drawing)
{
    ++m_vtxCount;
    ++m_vtxIndex;

    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t debugIndex = s_debugGsVertexKickCount.fetch_add(1, std::memory_order_relaxed);
        if (debugIndex < 96u)
        {
            RUNTIME_LOG("[gs:kick] idx=" << debugIndex
                                         << " drawing=" << static_cast<uint32_t>(drawing ? 1u : 0u)
                                         << " prim=" << static_cast<uint32_t>(m_prim.type)
                                         << " vtxCount=" << m_vtxCount
                                         << std::endl);
        }
    });

    int needed = 0;
    int resetCount = 0;
    switch (m_prim.type)
    {
    case GS_PRIM_POINT:
        needed = 1;
        resetCount = 0;
        break;
    case GS_PRIM_LINE:
    case GS_PRIM_SPRITE:
        needed = 2;
        resetCount = 0;
        break;
    case GS_PRIM_LINESTRIP:
        needed = 2;
        resetCount = 1;
        break;
    case GS_PRIM_TRIANGLE:
        needed = 3;
        resetCount = 0;
        break;
    case GS_PRIM_TRISTRIP:
    case GS_PRIM_TRIFAN:
        needed = 3;
        resetCount = 2;
        break;
    default:
        return;
    }

    if (m_vtxCount < needed)
        return;

    if (drawing && m_backend) [[likely]]
    {
        struct CachedDrawBatchState
        {
            const GS *gs = nullptr;
            uint64_t gen = 0u;
            GSDrawState state{};
        };
        static thread_local CachedDrawBatchState s_cachedState{};
        const uint64_t curGen = s_gsDrawStateGen.load(std::memory_order_relaxed);
        if (s_cachedState.gs != this || s_cachedState.gen != curGen)
        {
            s_cachedState.state.context = m_ctx[m_prim.ctxt ? 1 : 0];
            s_cachedState.state.prim = m_prim;
            s_cachedState.state.texa = m_texa;
            s_cachedState.state.texclut = m_texclut;
            s_cachedState.state.pabe = m_pabe;
            s_cachedState.state.scanmsk = m_scanmsk;
            s_cachedState.state.dimx = m_dimx;
            s_cachedState.state.dthe = m_dthe;
            s_cachedState.state.colclamp = m_colclamp;
            s_cachedState.state.fogR = m_fogR;
            s_cachedState.state.fogG = m_fogG;
            s_cachedState.state.fogB = m_fogB;
            s_cachedState.state.textureWidth = static_cast<uint16_t>(1u << std::min<uint32_t>(s_cachedState.state.context.tex0.tw, 10u));
            s_cachedState.state.textureHeight = static_cast<uint16_t>(1u << std::min<uint32_t>(s_cachedState.state.context.tex0.th, 10u));
            const uint64_t tex1 = s_cachedState.state.context.tex1;
            const uint8_t mmag = static_cast<uint8_t>((tex1 >> 5u) & 0x1u);
            const uint8_t mmin = static_cast<uint8_t>((tex1 >> 6u) & 0x7u);
            s_cachedState.state.linearFilter = mmag != 0u || mmin == 1u || (mmin & 0x4u) != 0u;
            s_cachedState.gs = this;
            s_cachedState.gen = curGen;
        }

        static thread_local GSPrimitiveBatch s_batch{};
        s_batch.vertexCount = static_cast<uint8_t>(needed);
        for (int i = 0; i < needed; ++i)
            s_batch.vertices[static_cast<size_t>(i)] = m_vtxQueue[i];
        s_batch.state = s_cachedState.state;
        if (m_hasPreferredDisplaySource || m_prim.type == GS_PRIM_SPRITE) [[unlikely]]
            updatePreferredDisplaySourceForDraw(s_batch);
        m_backend->Submit(s_batch);
        if (!m_debugHistoryPaused) [[unlikely]]
            recordDrawDebugEventUnlocked(needed);
    }

    if (resetCount == 0)
    {
        m_vtxCount = 0;
    }
    else if (m_prim.type == GS_PRIM_LINESTRIP)
    {
        m_vtxQueue[0] = m_vtxQueue[1];
        m_vtxCount = 1;
    }
    else if (m_prim.type == GS_PRIM_TRISTRIP)
    {
        m_vtxQueue[0] = m_vtxQueue[1];
        m_vtxQueue[1] = m_vtxQueue[2];
        m_vtxCount = 2;
    }
    else
    {
        m_vtxQueue[1] = m_vtxQueue[2];
        m_vtxCount = 2;
    }
}

void GS::processImageData(const uint8_t *data, uint32_t sizeBytes)
{
    if (m_backend)
        m_backend->UploadImage(data, sizeBytes);
}


bool GS::clearFramebufferContext(uint32_t contextIndex, uint32_t rgba)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_backend && m_backend->ClearFramebuffer(m_ctx[(contextIndex != 0u) ? 1 : 0], rgba);
}

bool GS::clearActiveFramebuffer(uint32_t rgba)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_backend && m_backend->ClearFramebuffer(activeContext(), rgba);
}

uint32_t GS::consumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_backend ? m_backend->ConsumeLocalToHostBytes(dst, maxBytes) : 0u;
}

void GS::setRasterBackend(std::unique_ptr<GSRasterBackend> backend)
{
    if (!backend)
        backend = std::make_unique<GSCpuBackend>();

    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    if (m_backend)
    {
        m_backend->Flush();
        m_backend->Sync(GSSyncReason::Reset);

        // The external 4 MiB GS allocation is the backend hand-off format.
        // This keeps hot backend replacement deterministic even when a future
        // GPU backend keeps a private/mirrored local-memory representation.
        if (m_localMemoryStorage && m_localMemorySize != 0u)
        {
            std::vector<uint8_t> localMemory;
            m_backend->SnapshotVram(localMemory);
            const size_t bytes = std::min<size_t>(localMemory.size(), m_localMemorySize);
            if (bytes != 0u)
                std::memcpy(m_localMemoryStorage, localMemory.data(), bytes);
        }
    }

    m_backend = std::move(backend);
    m_backend->Initialize(m_localMemoryStorage, m_localMemorySize);
}

uint32_t GS::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    return m_backend ? m_backend->ReadVram(psm, base, bw, x, y) : 0u;
}

void GS::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    if (m_backend)
        m_backend->WriteVram(psm, base, bw, x, y, value);
}

GSPrimitiveBatch GS::buildDrawBatch(int vertexCount) const
{
    GSPrimitiveBatch batch;
    batch.vertexCount = static_cast<uint8_t>(std::min(vertexCount, 3));
    for (int i = 0; i < batch.vertexCount; ++i)
        batch.vertices[static_cast<size_t>(i)] = m_vtxQueue[i];
    batch.state.context = m_ctx[m_prim.ctxt ? 1 : 0];
    batch.state.prim = m_prim;
    batch.state.texa = m_texa;
    batch.state.texclut = m_texclut;
    batch.state.pabe = m_pabe;
    batch.state.scanmsk = m_scanmsk;
    batch.state.dimx = m_dimx;
    batch.state.dthe = m_dthe;
    batch.state.colclamp = m_colclamp;
    batch.state.fogR = m_fogR;
    batch.state.fogG = m_fogG;
    batch.state.fogB = m_fogB;
    batch.state.textureWidth = static_cast<uint16_t>(1u << std::min<uint32_t>(batch.state.context.tex0.tw, 10u));
    batch.state.textureHeight = static_cast<uint16_t>(1u << std::min<uint32_t>(batch.state.context.tex0.th, 10u));
    const uint64_t tex1 = batch.state.context.tex1;
    const uint8_t mmag = static_cast<uint8_t>((tex1 >> 5u) & 0x1u);
    const uint8_t mmin = static_cast<uint8_t>((tex1 >> 6u) & 0x7u);
    batch.state.linearFilter = mmag != 0u || mmin == 1u || (mmin & 0x4u) != 0u;
    return batch;
}

void GS::updatePreferredDisplaySourceForDraw(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSContext &ctx = state.context;
    if (m_hasPreferredDisplaySource && ctx.frame.fbp == m_preferredDisplayDestFbp)
        m_hasPreferredDisplaySource = false;
    if (state.prim.type != GS_PRIM_SPRITE || batch.vertexCount < 2u)
        return;

    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    int x0 = static_cast<int>(v0.x) - (ctx.xyoffset.ofx >> 4);
    int y0 = static_cast<int>(v0.y) - (ctx.xyoffset.ofy >> 4);
    int x1 = static_cast<int>(v1.x) - (ctx.xyoffset.ofx >> 4);
    int y1 = static_cast<int>(v1.y) - (ctx.xyoffset.ofy >> 4);
    if (x0 > x1) std::swap(x0, x1);
    if (y0 > y1) std::swap(y0, y1);
    const int xEnd = x0 + std::max(1, x1 - x0) - 1;
    const int yEnd = y0 + std::max(1, y1 - y0) - 1;
    const uint8_t alphaMode = static_cast<uint8_t>(ctx.alpha & 0xFFu);
    const uint8_t alphaFix = static_cast<uint8_t>((ctx.alpha >> 32u) & 0xFFu);
    const bool displayCopy = state.prim.tme && state.prim.abe && state.prim.fst && state.prim.ctxt &&
                             ctx.frame.fbp != ctx.tex0.tbp0 && alphaMode == 0x64u &&
                             (alphaFix == 0x60u || alphaFix == 0x80u) &&
                             x0 <= 0 && y0 <= 0 && xEnd >= 639 && yEnd >= 447;
    if (displayCopy)
    {
        m_preferredDisplaySourceFrame = {ctx.tex0.tbp0, ctx.tex0.tbw, ctx.tex0.psm, 0u};
        m_preferredDisplayDestFbp = ctx.frame.fbp;
        m_hasPreferredDisplaySource = true;
    }
}

namespace
{
    constexpr uint32_t kGsFrontendStateMagic = 0x53465347u; // "GSFS"
    constexpr uint32_t kGsFrontendStateVersion = 1u;

    template <typename T>
    void appendGsPod(std::vector<uint8_t> &out, const T &value)
    {
        const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&value);
        out.insert(out.end(), bytes, bytes + sizeof(T));
    }

    void appendGsBool(std::vector<uint8_t> &out, bool value)
    {
        const uint8_t b = value ? 1u : 0u;
        out.push_back(b);
    }

    template <typename T>
    bool readGsPod(const uint8_t *data, size_t size, size_t &offset, T &value)
    {
        if (!data || offset > size || sizeof(T) > size - offset)
            return false;
        std::memcpy(&value, data + offset, sizeof(T));
        offset += sizeof(T);
        return true;
    }

    bool readGsBool(const uint8_t *data, size_t size, size_t &offset, bool &value)
    {
        uint8_t b = 0u;
        if (!readGsPod(data, size, offset, b))
            return false;
        value = (b != 0u);
        return true;
    }

    void appendGsFrame(std::vector<uint8_t> &out, const GSFrameReg &frame)
    {
        appendGsPod(out, frame.fbp);
        appendGsPod(out, frame.fbw);
        appendGsPod(out, frame.psm);
        appendGsPod(out, frame.fbmsk);
    }

    bool readGsFrame(const uint8_t *data, size_t size, size_t &offset, GSFrameReg &frame)
    {
        return readGsPod(data, size, offset, frame.fbp) &&
               readGsPod(data, size, offset, frame.fbw) &&
               readGsPod(data, size, offset, frame.psm) &&
               readGsPod(data, size, offset, frame.fbmsk);
    }

    void appendGsPrim(std::vector<uint8_t> &out, const GSPrimReg &prim)
    {
        appendGsPod(out, static_cast<uint8_t>(prim.type));
        appendGsBool(out, prim.iip);
        appendGsBool(out, prim.tme);
        appendGsBool(out, prim.fge);
        appendGsBool(out, prim.abe);
        appendGsBool(out, prim.aa1);
        appendGsBool(out, prim.fst);
        appendGsBool(out, prim.ctxt);
        appendGsBool(out, prim.fix);
    }

    bool readGsPrim(const uint8_t *data, size_t size, size_t &offset, GSPrimReg &prim)
    {
        uint8_t typeRaw = 0u;
        if (!readGsPod(data, size, offset, typeRaw) || typeRaw > 7u)
            return false;
        prim.type = static_cast<GSPrimType>(typeRaw);
        return readGsBool(data, size, offset, prim.iip) &&
               readGsBool(data, size, offset, prim.tme) &&
               readGsBool(data, size, offset, prim.fge) &&
               readGsBool(data, size, offset, prim.abe) &&
               readGsBool(data, size, offset, prim.aa1) &&
               readGsBool(data, size, offset, prim.fst) &&
               readGsBool(data, size, offset, prim.ctxt) &&
               readGsBool(data, size, offset, prim.fix);
    }

    void appendGsContext(std::vector<uint8_t> &out, const GSContext &ctx)
    {
        appendGsFrame(out, ctx.frame);
        appendGsPod(out, ctx.scissor.x0);
        appendGsPod(out, ctx.scissor.x1);
        appendGsPod(out, ctx.scissor.y0);
        appendGsPod(out, ctx.scissor.y1);
        appendGsPod(out, ctx.tex0.tbp0);
        appendGsPod(out, ctx.tex0.tbw);
        appendGsPod(out, ctx.tex0.psm);
        appendGsPod(out, ctx.tex0.tw);
        appendGsPod(out, ctx.tex0.th);
        appendGsPod(out, ctx.tex0.tcc);
        appendGsPod(out, ctx.tex0.tfx);
        appendGsPod(out, ctx.tex0.cbp);
        appendGsPod(out, ctx.tex0.cpsm);
        appendGsPod(out, ctx.tex0.csm);
        appendGsPod(out, ctx.tex0.csa);
        appendGsPod(out, ctx.tex0.cld);
        appendGsPod(out, ctx.xyoffset.ofx);
        appendGsPod(out, ctx.xyoffset.ofy);
        appendGsPod(out, ctx.zbuf.zbp);
        appendGsPod(out, ctx.zbuf.psm);
        appendGsBool(out, ctx.zbuf.zmask);
        appendGsPod(out, ctx.tex1);
        appendGsPod(out, ctx.miptbp1);
        appendGsPod(out, ctx.miptbp2);
        appendGsPod(out, ctx.clamp);
        appendGsPod(out, ctx.alpha);
        appendGsPod(out, ctx.test);
        appendGsPod(out, ctx.fba);
    }

    bool readGsContext(const uint8_t *data, size_t size, size_t &offset, GSContext &ctx)
    {
        return readGsFrame(data, size, offset, ctx.frame) &&
               readGsPod(data, size, offset, ctx.scissor.x0) &&
               readGsPod(data, size, offset, ctx.scissor.x1) &&
               readGsPod(data, size, offset, ctx.scissor.y0) &&
               readGsPod(data, size, offset, ctx.scissor.y1) &&
               readGsPod(data, size, offset, ctx.tex0.tbp0) &&
               readGsPod(data, size, offset, ctx.tex0.tbw) &&
               readGsPod(data, size, offset, ctx.tex0.psm) &&
               readGsPod(data, size, offset, ctx.tex0.tw) &&
               readGsPod(data, size, offset, ctx.tex0.th) &&
               readGsPod(data, size, offset, ctx.tex0.tcc) &&
               readGsPod(data, size, offset, ctx.tex0.tfx) &&
               readGsPod(data, size, offset, ctx.tex0.cbp) &&
               readGsPod(data, size, offset, ctx.tex0.cpsm) &&
               readGsPod(data, size, offset, ctx.tex0.csm) &&
               readGsPod(data, size, offset, ctx.tex0.csa) &&
               readGsPod(data, size, offset, ctx.tex0.cld) &&
               readGsPod(data, size, offset, ctx.xyoffset.ofx) &&
               readGsPod(data, size, offset, ctx.xyoffset.ofy) &&
               readGsPod(data, size, offset, ctx.zbuf.zbp) &&
               readGsPod(data, size, offset, ctx.zbuf.psm) &&
               readGsBool(data, size, offset, ctx.zbuf.zmask) &&
               readGsPod(data, size, offset, ctx.tex1) &&
               readGsPod(data, size, offset, ctx.miptbp1) &&
               readGsPod(data, size, offset, ctx.miptbp2) &&
               readGsPod(data, size, offset, ctx.clamp) &&
               readGsPod(data, size, offset, ctx.alpha) &&
               readGsPod(data, size, offset, ctx.test) &&
               readGsPod(data, size, offset, ctx.fba);
    }

    void appendGsVertex(std::vector<uint8_t> &out, const GSVertex &v)
    {
        appendGsPod(out, v.x);
        appendGsPod(out, v.y);
        appendGsPod(out, v.z);
        appendGsPod(out, v.r);
        appendGsPod(out, v.g);
        appendGsPod(out, v.b);
        appendGsPod(out, v.a);
        appendGsPod(out, v.q);
        appendGsPod(out, v.s);
        appendGsPod(out, v.t);
        appendGsPod(out, v.u);
        appendGsPod(out, v.v);
        appendGsPod(out, v.fog);
    }

    bool readGsVertex(const uint8_t *data, size_t size, size_t &offset, GSVertex &v)
    {
        return readGsPod(data, size, offset, v.x) &&
               readGsPod(data, size, offset, v.y) &&
               readGsPod(data, size, offset, v.z) &&
               readGsPod(data, size, offset, v.r) &&
               readGsPod(data, size, offset, v.g) &&
               readGsPod(data, size, offset, v.b) &&
               readGsPod(data, size, offset, v.a) &&
               readGsPod(data, size, offset, v.q) &&
               readGsPod(data, size, offset, v.s) &&
               readGsPod(data, size, offset, v.t) &&
               readGsPod(data, size, offset, v.u) &&
               readGsPod(data, size, offset, v.v) &&
               readGsPod(data, size, offset, v.fog);
    }
} // namespace

void GS::invalidateAfterVramRestore()
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);
    s_gsDrawStateGen.fetch_add(1u, std::memory_order_release);
    if (m_backend)
    {
#if !defined(PS2X_GS_NO_VULKAN)
        if (auto *vk = dynamic_cast<GSVulkanBackend *>(m_backend.get()))
            vk->invalidateAfterVramRestore();
        else
#endif
        if (auto *cpu = dynamic_cast<GSCpuBackend *>(m_backend.get()))
            cpu->invalidateAfterVramRestore();
    }
    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        m_hostPresentationFrame.clear();
        m_hostPresentationWidth = 0u;
        m_hostPresentationHeight = 0u;
        m_hostPresentationDisplayFbp = 0u;
        m_hostPresentationSourceFbp = 0u;
        m_hostPresentationUsedPreferred = false;
        m_hasHostPresentationFrame = false;
    }
}

void GS::saveState(std::vector<uint8_t> &out) const
{
    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);

    std::vector<uint8_t> backendBlob;
    uint8_t hasBackendState = 0u;
    if (m_backend)
    {
        m_backend->Flush();
        m_backend->Sync(GSSyncReason::DebugReadback);
#if !defined(PS2X_GS_NO_VULKAN)
        if (const auto *vk = dynamic_cast<const GSVulkanBackend *>(m_backend.get()))
        {
            vk->saveBackendState(backendBlob);
            hasBackendState = 1u;
        }
        else
#endif
        if (const auto *cpu = dynamic_cast<const GSCpuBackend *>(m_backend.get()))
        {
            cpu->saveBackendState(backendBlob);
            hasBackendState = 1u;
        }
    }

    appendGsPod(out, kGsFrontendStateMagic);
    appendGsPod(out, kGsFrontendStateVersion);

    appendGsContext(out, m_ctx[0]);
    appendGsContext(out, m_ctx[1]);
    appendGsPrim(out, m_prim);
    appendGsPrim(out, m_primRegister);
    appendGsPrim(out, m_prmodeRegister);
    appendGsBool(out, m_prmodecont);

    appendGsPod(out, m_curR);
    appendGsPod(out, m_curG);
    appendGsPod(out, m_curB);
    appendGsPod(out, m_curA);
    appendGsPod(out, m_curQ);
    appendGsPod(out, m_curS);
    appendGsPod(out, m_curT);
    appendGsPod(out, m_curU);
    appendGsPod(out, m_curV);
    appendGsPod(out, m_curFog);

    appendGsPod(out, m_fogR);
    appendGsPod(out, m_fogG);
    appendGsPod(out, m_fogB);

    appendGsBool(out, m_pabe);
    appendGsPod(out, m_scanmsk);
    appendGsPod(out, m_dimx);
    appendGsPod(out, m_dthe);
    appendGsPod(out, m_colclamp);

    appendGsPod(out, m_texa.ta0);
    appendGsBool(out, m_texa.aem);
    appendGsPod(out, m_texa.ta1);

    appendGsPod(out, m_texclut.cbw);
    appendGsPod(out, m_texclut.cou);
    appendGsPod(out, m_texclut.cov);

    appendGsPod(out, m_bitbltbuf.sbp);
    appendGsPod(out, m_bitbltbuf.sbw);
    appendGsPod(out, m_bitbltbuf.spsm);
    appendGsPod(out, m_bitbltbuf.dbp);
    appendGsPod(out, m_bitbltbuf.dbw);
    appendGsPod(out, m_bitbltbuf.dpsm);

    appendGsPod(out, m_trxpos.ssax);
    appendGsPod(out, m_trxpos.ssay);
    appendGsPod(out, m_trxpos.dsax);
    appendGsPod(out, m_trxpos.dsay);
    appendGsPod(out, m_trxpos.dir);

    appendGsPod(out, m_trxreg.rrw);
    appendGsPod(out, m_trxreg.rrh);
    appendGsPod(out, m_trxdir);

    for (int i = 0; i < kMaxVerts; ++i)
        appendGsVertex(out, m_vtxQueue[i]);
    appendGsPod(out, static_cast<int32_t>(m_vtxCount));
    appendGsPod(out, static_cast<int32_t>(m_vtxIndex));

    appendGsFrame(out, m_preferredDisplaySourceFrame);
    appendGsPod(out, m_preferredDisplayDestFbp);
    appendGsBool(out, m_hasPreferredDisplaySource);
    appendGsPod(out, m_lastDisplayBaseBytes);

    appendGsPod(out, hasBackendState);
    const uint32_t backendBytes = static_cast<uint32_t>(backendBlob.size());
    appendGsPod(out, backendBytes);
    if (backendBytes > 0u)
        out.insert(out.end(), backendBlob.begin(), backendBlob.end());
}

bool GS::loadState(const uint8_t *data, size_t size, size_t &offset)
{
    size_t curOffset = offset;
    uint32_t magic = 0u;
    uint32_t version = 0u;
    if (!readGsPod(data, size, curOffset, magic) ||
        !readGsPod(data, size, curOffset, version))
    {
        return false;
    }
    if (magic != kGsFrontendStateMagic || version != kGsFrontendStateVersion)
        return false;

    GSContext ctx[2]{};
    GSPrimReg prim{};
    GSPrimReg primRegister{};
    GSPrimReg prmodeRegister{};
    bool prmodecont = true;
    uint8_t curR = 0x80u, curG = 0x80u, curB = 0x80u, curA = 0x80u;
    float curQ = 1.0f, curS = 0.0f, curT = 0.0f;
    uint16_t curU = 0u, curV = 0u;
    uint8_t curFog = 0u;
    uint8_t fogR = 0u, fogG = 0u, fogB = 0u;
    bool pabe = false;
    uint64_t scanmsk = 0u, dimx = 0u, dthe = 0u, colclamp = 0u;
    GSTexaReg texa{};
    GSTexClutReg texclut{};
    GSBitBltBuf bitbltbuf{};
    GSTrxPos trxpos{};
    GSTrxReg trxreg{};
    uint32_t trxdir = 3u;
    GSVertex vtxQueue[kMaxVerts]{};
    int32_t vtxCount = 0;
    int32_t vtxIndex = 0;
    GSFrameReg preferredDisplaySourceFrame{};
    uint32_t preferredDisplayDestFbp = 0u;
    bool hasPreferredDisplaySource = false;
    uint32_t lastDisplayBaseBytes = 0u;
    uint8_t hasBackendState = 0u;
    uint32_t backendBytes = 0u;

    if (!readGsContext(data, size, curOffset, ctx[0]) ||
        !readGsContext(data, size, curOffset, ctx[1]) ||
        !readGsPrim(data, size, curOffset, prim) ||
        !readGsPrim(data, size, curOffset, primRegister) ||
        !readGsPrim(data, size, curOffset, prmodeRegister) ||
        !readGsBool(data, size, curOffset, prmodecont) ||
        !readGsPod(data, size, curOffset, curR) ||
        !readGsPod(data, size, curOffset, curG) ||
        !readGsPod(data, size, curOffset, curB) ||
        !readGsPod(data, size, curOffset, curA) ||
        !readGsPod(data, size, curOffset, curQ) ||
        !readGsPod(data, size, curOffset, curS) ||
        !readGsPod(data, size, curOffset, curT) ||
        !readGsPod(data, size, curOffset, curU) ||
        !readGsPod(data, size, curOffset, curV) ||
        !readGsPod(data, size, curOffset, curFog) ||
        !readGsPod(data, size, curOffset, fogR) ||
        !readGsPod(data, size, curOffset, fogG) ||
        !readGsPod(data, size, curOffset, fogB) ||
        !readGsBool(data, size, curOffset, pabe) ||
        !readGsPod(data, size, curOffset, scanmsk) ||
        !readGsPod(data, size, curOffset, dimx) ||
        !readGsPod(data, size, curOffset, dthe) ||
        !readGsPod(data, size, curOffset, colclamp) ||
        !readGsPod(data, size, curOffset, texa.ta0) ||
        !readGsBool(data, size, curOffset, texa.aem) ||
        !readGsPod(data, size, curOffset, texa.ta1) ||
        !readGsPod(data, size, curOffset, texclut.cbw) ||
        !readGsPod(data, size, curOffset, texclut.cou) ||
        !readGsPod(data, size, curOffset, texclut.cov) ||
        !readGsPod(data, size, curOffset, bitbltbuf.sbp) ||
        !readGsPod(data, size, curOffset, bitbltbuf.sbw) ||
        !readGsPod(data, size, curOffset, bitbltbuf.spsm) ||
        !readGsPod(data, size, curOffset, bitbltbuf.dbp) ||
        !readGsPod(data, size, curOffset, bitbltbuf.dbw) ||
        !readGsPod(data, size, curOffset, bitbltbuf.dpsm) ||
        !readGsPod(data, size, curOffset, trxpos.ssax) ||
        !readGsPod(data, size, curOffset, trxpos.ssay) ||
        !readGsPod(data, size, curOffset, trxpos.dsax) ||
        !readGsPod(data, size, curOffset, trxpos.dsay) ||
        !readGsPod(data, size, curOffset, trxpos.dir) ||
        !readGsPod(data, size, curOffset, trxreg.rrw) ||
        !readGsPod(data, size, curOffset, trxreg.rrh) ||
        !readGsPod(data, size, curOffset, trxdir))
    {
        return false;
    }

    for (int i = 0; i < kMaxVerts; ++i)
    {
        if (!readGsVertex(data, size, curOffset, vtxQueue[i]))
            return false;
    }

    if (!readGsPod(data, size, curOffset, vtxCount) ||
        !readGsPod(data, size, curOffset, vtxIndex) ||
        vtxCount < 0 || vtxCount > kMaxVerts ||
        !readGsFrame(data, size, curOffset, preferredDisplaySourceFrame) ||
        !readGsPod(data, size, curOffset, preferredDisplayDestFbp) ||
        !readGsBool(data, size, curOffset, hasPreferredDisplaySource) ||
        !readGsPod(data, size, curOffset, lastDisplayBaseBytes) ||
        !readGsPod(data, size, curOffset, hasBackendState) ||
        !readGsPod(data, size, curOffset, backendBytes))
    {
        return false;
    }

    if (static_cast<size_t>(backendBytes) > size - curOffset)
        return false;

    const size_t backendStart = curOffset;
    const size_t backendEnd = curOffset + static_cast<size_t>(backendBytes);

    std::lock_guard<std::recursive_mutex> lock(m_stateMutex);
    std::lock_guard<std::mutex> backendLock(m_backendLifetimeMutex);

    bool backendInvalidated = false;
    if (hasBackendState != 0u && m_backend)
    {
        size_t backendOffset = backendStart;
#if !defined(PS2X_GS_NO_VULKAN)
        if (auto *vk = dynamic_cast<GSVulkanBackend *>(m_backend.get()))
        {
            if (!vk->loadBackendState(data, backendEnd, backendOffset) || backendOffset != backendEnd)
                return false;
            backendInvalidated = true;
        }
        else
#endif
        if (auto *cpu = dynamic_cast<GSCpuBackend *>(m_backend.get()))
        {
            if (!cpu->loadBackendState(data, backendEnd, backendOffset) || backendOffset != backendEnd)
                return false;
            backendInvalidated = true;
        }
    }

    m_ctx[0] = ctx[0];
    m_ctx[1] = ctx[1];
    m_prim = prim;
    m_primRegister = primRegister;
    m_prmodeRegister = prmodeRegister;
    m_prmodecont = prmodecont;
    m_curR = curR;
    m_curG = curG;
    m_curB = curB;
    m_curA = curA;
    m_curQ = curQ;
    m_curS = curS;
    m_curT = curT;
    m_curU = curU;
    m_curV = curV;
    m_curFog = curFog;
    m_fogR = fogR;
    m_fogG = fogG;
    m_fogB = fogB;
    m_pabe = pabe;
    m_scanmsk = scanmsk;
    m_dimx = dimx;
    m_dthe = dthe;
    m_colclamp = colclamp;
    m_texa = texa;
    m_texclut = texclut;
    m_bitbltbuf = bitbltbuf;
    m_trxpos = trxpos;
    m_trxreg = trxreg;
    m_trxdir = trxdir;
    for (int i = 0; i < kMaxVerts; ++i)
        m_vtxQueue[i] = vtxQueue[i];
    m_vtxCount = static_cast<int>(vtxCount);
    m_vtxIndex = static_cast<int>(vtxIndex);
    m_preferredDisplaySourceFrame = preferredDisplaySourceFrame;
    m_preferredDisplayDestFbp = preferredDisplayDestFbp;
    m_hasPreferredDisplaySource = hasPreferredDisplaySource;
    m_lastDisplayBaseBytes = lastDisplayBaseBytes;

    {
        std::lock_guard<std::mutex> presentationLock(m_presentationMutex);
        m_hostPresentationFrame.clear();
        m_hostPresentationWidth = 0u;
        m_hostPresentationHeight = 0u;
        m_hostPresentationDisplayFbp = 0u;
        m_hostPresentationSourceFbp = 0u;
        m_hostPresentationUsedPreferred = false;
        m_hasHostPresentationFrame = false;
    }

    s_gsDrawStateGen.fetch_add(1u, std::memory_order_release);
    if (!backendInvalidated && m_backend)
    {
#if !defined(PS2X_GS_NO_VULKAN)
        if (auto *vk = dynamic_cast<GSVulkanBackend *>(m_backend.get()))
            vk->invalidateAfterVramRestore();
        else
#endif
        if (auto *cpu = dynamic_cast<GSCpuBackend *>(m_backend.get()))
            cpu->invalidateAfterVramRestore();
    }

    offset = backendEnd;
    return true;
}
