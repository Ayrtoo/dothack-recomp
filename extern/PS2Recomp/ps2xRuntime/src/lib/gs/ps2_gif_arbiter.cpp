#include "runtime/gs/ps2_gif_arbiter.h"
#include <algorithm>
#include <cstring>

GifArbiter::GifArbiter(ProcessPacketFn processFn)
    : m_processFn(std::move(processFn))
{
}

bool GifArbiter::isImagePacket(const uint8_t *data, uint32_t sizeBytes)
{
    if (!data || sizeBytes < 16u)
        return false;

    uint64_t tagLo = 0;
    std::memcpy(&tagLo, data, sizeof(tagLo));
    const uint8_t flg = static_cast<uint8_t>((tagLo >> 58) & 0x3u);
    // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
    return flg == 2u || flg == 3u;
}

void GifArbiter::submit(GifPathId pathId, const uint8_t *data, uint32_t sizeBytes, bool path2DirectHl)
{
    if (!data || sizeBytes < 16 || !m_processFn)
        return;

    GifArbiterPacket pkt;
    pkt.pathId = pathId;
    pkt.path2DirectHl = (pathId == GifPathId::Path2) && path2DirectHl;
    pkt.path3Image = (pathId == GifPathId::Path3) && isImagePacket(data, sizeBytes);
    if (!m_freeBuffers.empty())
    {
        size_t chosen = m_freeBuffers.size() - 1u;
        for (size_t i = m_freeBuffers.size(); i-- > 0u;)
        {
            if (m_freeBuffers[i].capacity() >= sizeBytes)
            {
                chosen = i;
                break;
            }
        }
        pkt.data = std::move(m_freeBuffers[chosen]);
        if (chosen + 1u < m_freeBuffers.size())
            m_freeBuffers[chosen] = std::move(m_freeBuffers.back());
        m_freeBuffers.pop_back();
    }
    pkt.data.assign(data, data + sizeBytes);
    m_queue.push_back(std::move(pkt));
}

void GifArbiter::drain()
{
    if (!m_processFn || m_queue.empty())
    {
        if (!m_queue.empty())
            m_queue.clear();
        return;
    }

    if (m_queue.size() > 1u)
    {
        std::stable_sort(m_queue.begin(), m_queue.end(),
                         [](const GifArbiterPacket &a, const GifArbiterPacket &b)
                         {
                             // DIRECTHL cannot preempt PATH3 IMAGE transfers.
                             if (a.path2DirectHl != b.path2DirectHl || a.path3Image != b.path3Image)
                             {
                                 if (a.path3Image && b.path2DirectHl)
                                     return true;
                                 if (a.path2DirectHl && b.path3Image)
                                     return false;
                             }
                             return pathPriority(a.pathId) < pathPriority(b.pathId);
                         });
    }

    for (size_t i = 0; i < m_queue.size(); ++i)
    {
        auto &pkt = m_queue[i];
        if (!pkt.data.empty())
        {
            m_processFn(pkt.data.data(), static_cast<uint32_t>(pkt.data.size()));
        }
        if (m_freeBuffers.size() < 64u)
        {
            pkt.data.clear();
            m_freeBuffers.push_back(std::move(pkt.data));
        }
    }
    m_queue.clear();
}

uint8_t GifArbiter::pathPriority(GifPathId id)
{
    return static_cast<uint8_t>(id);
}

namespace
{
    constexpr uint32_t kGifArbiterStateMagic = 0x41464947u; // "GIFA"
    constexpr uint32_t kGifArbiterStateVersion = 1u;
    constexpr uint32_t kMaxSerializedGifPackets = 65536u;

    template <typename T>
    void appendPod(std::vector<uint8_t> &out, const T &value)
    {
        const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&value);
        out.insert(out.end(), bytes, bytes + sizeof(T));
    }

    template <typename T>
    bool readPod(const uint8_t *data, size_t size, size_t &offset, T &value)
    {
        if (!data || offset > size || sizeof(T) > size - offset)
            return false;
        std::memcpy(&value, data + offset, sizeof(T));
        offset += sizeof(T);
        return true;
    }
} // namespace

void GifArbiter::saveState(std::vector<uint8_t> &out) const
{
    appendPod(out, kGifArbiterStateMagic);
    appendPod(out, kGifArbiterStateVersion);
    const uint32_t packetCount = static_cast<uint32_t>(m_queue.size());
    appendPod(out, packetCount);
    for (const GifArbiterPacket &pkt : m_queue)
    {
        const uint8_t pathId = static_cast<uint8_t>(pkt.pathId);
        const uint8_t path2DirectHl = pkt.path2DirectHl ? 1u : 0u;
        const uint8_t path3Image = pkt.path3Image ? 1u : 0u;
        const uint8_t reserved = 0u;
        const uint32_t dataSize = static_cast<uint32_t>(pkt.data.size());
        appendPod(out, pathId);
        appendPod(out, path2DirectHl);
        appendPod(out, path3Image);
        appendPod(out, reserved);
        appendPod(out, dataSize);
        if (dataSize > 0u)
            out.insert(out.end(), pkt.data.begin(), pkt.data.end());
    }
}

bool GifArbiter::loadState(const uint8_t *data, size_t size, size_t &offset)
{
    size_t curOffset = offset;
    uint32_t magic = 0u;
    uint32_t version = 0u;
    uint32_t packetCount = 0u;
    if (!readPod(data, size, curOffset, magic) ||
        !readPod(data, size, curOffset, version) ||
        !readPod(data, size, curOffset, packetCount))
    {
        return false;
    }
    if (magic != kGifArbiterStateMagic ||
        version != kGifArbiterStateVersion ||
        packetCount > kMaxSerializedGifPackets)
    {
        return false;
    }

    std::vector<GifArbiterPacket> loadedQueue;
    loadedQueue.reserve(packetCount);
    for (uint32_t i = 0u; i < packetCount; ++i)
    {
        uint8_t pathIdRaw = 0u;
        uint8_t path2DirectHl = 0u;
        uint8_t path3Image = 0u;
        uint8_t reserved = 0u;
        uint32_t dataSize = 0u;
        if (!readPod(data, size, curOffset, pathIdRaw) ||
            !readPod(data, size, curOffset, path2DirectHl) ||
            !readPod(data, size, curOffset, path3Image) ||
            !readPod(data, size, curOffset, reserved) ||
            !readPod(data, size, curOffset, dataSize))
        {
            return false;
        }
        (void)reserved;
        if (pathIdRaw < static_cast<uint8_t>(GifPathId::Path1) ||
            pathIdRaw > static_cast<uint8_t>(GifPathId::Path3))
        {
            return false;
        }
        if (static_cast<size_t>(dataSize) > size - curOffset)
            return false;

        GifArbiterPacket pkt{};
        pkt.pathId = static_cast<GifPathId>(pathIdRaw);
        pkt.path2DirectHl = (path2DirectHl != 0u);
        pkt.path3Image = (path3Image != 0u);
        if (dataSize > 0u)
        {
            pkt.data.assign(data + curOffset, data + curOffset + dataSize);
            curOffset += dataSize;
        }
        loadedQueue.push_back(std::move(pkt));
    }

    m_queue = std::move(loadedQueue);
    offset = curOffset;
    return true;
}
