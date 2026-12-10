#include "runtime/ps2_save_state.h"

#include <algorithm>
#include <array>
#include <fstream>
#include <system_error>

#if defined(_WIN32)
extern "C" __declspec(dllimport) int __stdcall MoveFileExW(const wchar_t *lpExistingFileName,
                                                           const wchar_t *lpNewFileName,
                                                           unsigned long dwFlags);
#endif

namespace ps2_savestate
{
    namespace
    {
        constexpr uint32_t kMinMatch = 4u;
        constexpr uint32_t kLastLiterals = 5u;
        constexpr uint32_t kMfLimit = 12u;
        constexpr uint32_t kHashLog = 14u;
        constexpr size_t kHashSize = size_t{1u} << kHashLog;
        constexpr size_t kMaxDistance = 65535u;
        constexpr uint32_t kAccelShift = 6u;
        constexpr uint32_t kMaxChunkCount = 1024u;
        constexpr uint32_t kKernelStateMagic = makeFourCC('K', 'R', 'N', '1');
        constexpr uint32_t kKernelStateVersion = 1u;

        inline uint32_t readU32Le(const uint8_t *ptr) noexcept
        {
            uint32_t v = 0u;
            std::memcpy(&v, ptr, sizeof(v));
            return v;
        }

        inline uint32_t hash4(uint32_t value) noexcept
        {
            return (value * 2654435761u) >> (32u - kHashLog);
        }

        void appendExtLength(std::vector<uint8_t> &dst, size_t extra)
        {
            while (extra >= 255u)
            {
                dst.push_back(255u);
                extra -= 255u;
            }
            dst.push_back(static_cast<uint8_t>(extra));
        }

        const std::array<uint32_t, 256> &crc32Table() noexcept
        {
            static const std::array<uint32_t, 256> table = []()
            {
                std::array<uint32_t, 256> t{};
                for (uint32_t i = 0u; i < 256u; ++i)
                {
                    uint32_t c = i;
                    for (int bit = 0; bit < 8; ++bit)
                    {
                        c = (c & 1u) != 0u ? (0xEDB88320u ^ (c >> 1u)) : (c >> 1u);
                    }
                    t[i] = c;
                }
                return t;
            }();
            return table;
        }

        void setError(std::string *errOut, std::string_view msg)
        {
            if (errOut)
            {
                *errOut = std::string(msg);
            }
        }

        void serializeHeader(const SaveStateHeader &hdr, std::vector<uint8_t> &out)
        {
            const size_t start = out.size();
            BinaryWriter w(out);
            w.reserve(kSerializedHeaderSize);
            w.writeBytes(hdr.magic, sizeof(hdr.magic));
            w.writeU32(hdr.formatVersion);
            w.writeU32(hdr.flags);
            w.writeBytes(hdr.elfName, sizeof(hdr.elfName));
            w.writeU32(hdr.elfEntryPoint);
            w.writeU32(hdr.reserved0);
            w.writeBytes(hdr.activeOverlay, sizeof(hdr.activeOverlay));
            w.writeU64(hdr.timestampUtc);
            w.writeU64(hdr.uncompressedSize);
            w.writeU64(hdr.compressedSize);
            w.writeU64(hdr.payloadHash64);
            w.writeU32(hdr.chunkCount);
            const uint32_t hdrCrc = crc32(out.data() + start, out.size() - start);
            w.writeU32(hdrCrc);
        }

        bool deserializeHeader(const uint8_t *data, size_t size, SaveStateHeader &outHdr, std::string *errOut)
        {
            if (!data || size < kSerializedHeaderSize)
            {
                setError(errOut, "save state file is smaller than header size");
                return false;
            }

            BinaryReader r(data, kSerializedHeaderSize, 0u);
            SaveStateHeader hdr{};
            if (!r.readBytes(hdr.magic, sizeof(hdr.magic)) ||
                !r.readU32(hdr.formatVersion) ||
                !r.readU32(hdr.flags) ||
                !r.readBytes(hdr.elfName, sizeof(hdr.elfName)) ||
                !r.readU32(hdr.elfEntryPoint) ||
                !r.readU32(hdr.reserved0) ||
                !r.readBytes(hdr.activeOverlay, sizeof(hdr.activeOverlay)) ||
                !r.readU64(hdr.timestampUtc) ||
                !r.readU64(hdr.uncompressedSize) ||
                !r.readU64(hdr.compressedSize) ||
                !r.readU64(hdr.payloadHash64) ||
                !r.readU32(hdr.chunkCount) ||
                !r.readU32(hdr.headerCrc32))
            {
                setError(errOut, "failed to decode save state header");
                return false;
            }

            if (std::memcmp(hdr.magic, kMagic.data(), kMagic.size()) != 0)
            {
                setError(errOut, "invalid save state magic (expected PS2RSTAT)");
                return false;
            }
            if (hdr.formatVersion != kFormatVersion)
            {
                setError(errOut, "unsupported save state format version");
                return false;
            }
            const uint32_t expectedCrc = crc32(data, kSerializedHeaderSize - sizeof(uint32_t));
            if (hdr.headerCrc32 != expectedCrc)
            {
                setError(errOut, "save state header CRC32 mismatch");
                return false;
            }
            if (hdr.uncompressedSize > kMaxPayloadBytes || hdr.compressedSize > kMaxPayloadBytes)
            {
                setError(errOut, "save state payload exceeds size limit");
                return false;
            }
            if (hdr.chunkCount > kMaxChunkCount)
            {
                setError(errOut, "save state chunk count exceeds limit");
                return false;
            }

            hdr.elfName[sizeof(hdr.elfName) - 1u] = '\0';
            hdr.activeOverlay[sizeof(hdr.activeOverlay) - 1u] = '\0';
            outHdr = hdr;
            return true;
        }

        enum class PrefixDecompressStatus : uint8_t
        {
            Ok = 0,
            NeedMoreInput = 1,
            Corrupt = 2,
        };

        PrefixDecompressStatus decompressBlockPrefix(const uint8_t *src,
                                                     size_t srcSize,
                                                     bool srcIsComplete,
                                                     uint8_t *dst,
                                                     size_t targetOutSize,
                                                     size_t totalUncompressedSize) noexcept
        {
            if (targetOutSize == 0u)
            {
                return PrefixDecompressStatus::Ok;
            }
            if (!src || !dst || targetOutSize > totalUncompressedSize)
            {
                return PrefixDecompressStatus::Corrupt;
            }
            if (srcSize == 0u)
            {
                return srcIsComplete ? PrefixDecompressStatus::Corrupt : PrefixDecompressStatus::NeedMoreInput;
            }

            size_t inPos = 0u;
            size_t outPos = 0u;

            while (outPos < targetOutSize)
            {
                if (inPos >= srcSize)
                {
                    return srcIsComplete ? PrefixDecompressStatus::Corrupt : PrefixDecompressStatus::NeedMoreInput;
                }
                const uint8_t token = src[inPos++];
                size_t litLen = static_cast<size_t>(token >> 4u);
                if (litLen == 15u)
                {
                    for (;;)
                    {
                        if (inPos >= srcSize)
                        {
                            return srcIsComplete ? PrefixDecompressStatus::Corrupt : PrefixDecompressStatus::NeedMoreInput;
                        }
                        const uint8_t extra = src[inPos++];
                        if (litLen > totalUncompressedSize - outPos ||
                            static_cast<size_t>(extra) > (totalUncompressedSize - outPos) - litLen)
                        {
                            return PrefixDecompressStatus::Corrupt;
                        }
                        litLen += extra;
                        if (extra != 255u)
                        {
                            break;
                        }
                    }
                }

                if (litLen > totalUncompressedSize - outPos)
                {
                    return PrefixDecompressStatus::Corrupt;
                }
                const size_t needFromLit = std::min(litLen, targetOutSize - outPos);
                if (needFromLit > srcSize - inPos)
                {
                    return srcIsComplete ? PrefixDecompressStatus::Corrupt : PrefixDecompressStatus::NeedMoreInput;
                }
                if (needFromLit > 0u)
                {
                    std::memcpy(dst + outPos, src + inPos, needFromLit);
                    inPos += needFromLit;
                    outPos += needFromLit;
                }
                if (outPos >= targetOutSize)
                {
                    return PrefixDecompressStatus::Ok;
                }

                if (inPos == srcSize)
                {
                    return srcIsComplete ? PrefixDecompressStatus::Corrupt : PrefixDecompressStatus::NeedMoreInput;
                }
                if (srcSize - inPos < 2u)
                {
                    return srcIsComplete ? PrefixDecompressStatus::Corrupt : PrefixDecompressStatus::NeedMoreInput;
                }
                const uint16_t offset = static_cast<uint16_t>(
                    static_cast<uint16_t>(src[inPos]) |
                    (static_cast<uint16_t>(src[inPos + 1u]) << 8u));
                inPos += 2u;
                if (offset == 0u || static_cast<size_t>(offset) > outPos)
                {
                    return PrefixDecompressStatus::Corrupt;
                }

                size_t matchLen = static_cast<size_t>(token & 0x0Fu) + kMinMatch;
                if ((token & 0x0Fu) == 15u)
                {
                    for (;;)
                    {
                        if (inPos >= srcSize)
                        {
                            return srcIsComplete ? PrefixDecompressStatus::Corrupt : PrefixDecompressStatus::NeedMoreInput;
                        }
                        const uint8_t extra = src[inPos++];
                        if (matchLen > totalUncompressedSize - outPos ||
                            static_cast<size_t>(extra) > (totalUncompressedSize - outPos) - matchLen)
                        {
                            return PrefixDecompressStatus::Corrupt;
                        }
                        matchLen += extra;
                        if (extra != 255u)
                        {
                            break;
                        }
                    }
                }

                if (matchLen > totalUncompressedSize - outPos)
                {
                    return PrefixDecompressStatus::Corrupt;
                }

                const size_t copyLen = std::min(matchLen, targetOutSize - outPos);
                if (offset == 1u)
                {
                    std::memset(dst + outPos, dst[outPos - 1u], copyLen);
                }
                else if (static_cast<size_t>(offset) >= copyLen)
                {
                    std::memcpy(dst + outPos, dst + outPos - offset, copyLen);
                }
                else
                {
                    const size_t dist = static_cast<size_t>(offset);
                    for (size_t i = 0u; i < copyLen; ++i)
                    {
                        dst[outPos + i] = dst[outPos - dist + i];
                    }
                }
                outPos += copyLen;
            }

            return PrefixDecompressStatus::Ok;
        }
    }

    uint32_t crc32(const uint8_t *data, size_t size, uint32_t seed) noexcept
    {
        if (!data || size == 0u)
        {
            return seed;
        }
        const auto &table = crc32Table();
        uint32_t crc = ~seed;
        for (size_t i = 0u; i < size; ++i)
        {
            crc = table[(crc ^ data[i]) & 0xFFu] ^ (crc >> 8u);
        }
        return ~crc;
    }

    uint64_t fnv1a64(const uint8_t *data, size_t size, uint64_t seed) noexcept
    {
        if (!data || size == 0u)
        {
            return seed;
        }
        uint64_t hash = seed;
        for (size_t i = 0u; i < size; ++i)
        {
            hash ^= static_cast<uint64_t>(data[i]);
            hash *= 1099511628211ull;
        }
        return hash;
    }

    bool compressBlock(const uint8_t *src, size_t srcSize, std::vector<uint8_t> &dst)
    {
        dst.clear();
        if (srcSize == 0u)
        {
            return true;
        }
        if (!src || srcSize > kMaxPayloadBytes)
        {
            return false;
        }

        dst.reserve(srcSize / 2u + 64u);

        if (srcSize <= kMfLimit)
        {
            const uint8_t litToken = static_cast<uint8_t>(srcSize < 15u ? srcSize : 15u);
            dst.push_back(static_cast<uint8_t>(litToken << 4u));
            if (srcSize >= 15u)
            {
                appendExtLength(dst, srcSize - 15u);
            }
            dst.insert(dst.end(), src, src + srcSize);
            return true;
        }

        std::vector<uint32_t> hashTable(kHashSize, std::numeric_limits<uint32_t>::max());
        const size_t matchLimit = srcSize - kLastLiterals;
        const size_t mfLimit = srcSize - kMfLimit;

        size_t anchor = 0u;
        size_t ip = 0u;
        hashTable[hash4(readU32Le(src))] = 0u;
        ip = 1u;

        for (;;)
        {
            size_t forwardIp = ip;
            uint32_t step = 1u;
            uint32_t searchMatchNb = 1u << kAccelShift;
            size_t matchPos = 0u;
            bool foundMatch = false;

            for (;;)
            {
                ip = forwardIp;
                forwardIp += step;
                step = (searchMatchNb++) >> kAccelShift;
                if (forwardIp > mfLimit)
                {
                    break;
                }

                const uint32_t val = readU32Le(src + ip);
                const uint32_t h = hash4(val);
                const uint32_t ref = hashTable[h];
                hashTable[h] = static_cast<uint32_t>(ip);

                if (ref != std::numeric_limits<uint32_t>::max() &&
                    ip > static_cast<size_t>(ref) &&
                    (ip - static_cast<size_t>(ref)) <= kMaxDistance &&
                    readU32Le(src + ref) == val)
                {
                    matchPos = static_cast<size_t>(ref);
                    foundMatch = true;
                    break;
                }
            }

            if (!foundMatch)
            {
                break;
            }

            while (ip > anchor && matchPos > 0u && src[ip - 1u] == src[matchPos - 1u])
            {
                --ip;
                --matchPos;
            }

            const size_t litLen = ip - anchor;
            size_t tokenPos = dst.size();
            const uint8_t litNibble = static_cast<uint8_t>(litLen < 15u ? litLen : 15u);
            dst.push_back(static_cast<uint8_t>(litNibble << 4u));
            if (litLen >= 15u)
            {
                appendExtLength(dst, litLen - 15u);
            }
            if (litLen > 0u)
            {
                dst.insert(dst.end(), src + anchor, src + anchor + litLen);
            }

            for (;;)
            {
                const uint16_t offset = static_cast<uint16_t>(ip - matchPos);
                dst.push_back(static_cast<uint8_t>(offset & 0xFFu));
                dst.push_back(static_cast<uint8_t>(offset >> 8u));

                size_t matchEnd = ip + kMinMatch;
                size_t refEnd = matchPos + kMinMatch;
                while (matchEnd + 8u <= matchLimit)
                {
                    uint64_t a = 0u;
                    uint64_t b = 0u;
                    std::memcpy(&a, src + matchEnd, 8u);
                    std::memcpy(&b, src + refEnd, 8u);
                    if (a != b)
                    {
                        break;
                    }
                    matchEnd += 8u;
                    refEnd += 8u;
                }
                while (matchEnd < matchLimit && src[matchEnd] == src[refEnd])
                {
                    ++matchEnd;
                    ++refEnd;
                }

                const size_t matchCode = (matchEnd - ip) - kMinMatch;
                if (matchCode < 15u)
                {
                    dst[tokenPos] = static_cast<uint8_t>(dst[tokenPos] | static_cast<uint8_t>(matchCode));
                }
                else
                {
                    dst[tokenPos] = static_cast<uint8_t>(dst[tokenPos] | 15u);
                    appendExtLength(dst, matchCode - 15u);
                }

                ip = matchEnd;
                anchor = ip;
                if (ip > mfLimit)
                {
                    goto emit_last_literals;
                }

                hashTable[hash4(readU32Le(src + ip - 2u))] = static_cast<uint32_t>(ip - 2u);

                const uint32_t val = readU32Le(src + ip);
                const uint32_t h = hash4(val);
                const uint32_t ref = hashTable[h];
                hashTable[h] = static_cast<uint32_t>(ip);

                if (ref != std::numeric_limits<uint32_t>::max() &&
                    ip > static_cast<size_t>(ref) &&
                    (ip - static_cast<size_t>(ref)) <= kMaxDistance &&
                    readU32Le(src + ref) == val)
                {
                    matchPos = static_cast<size_t>(ref);
                    tokenPos = dst.size();
                    dst.push_back(0u);
                    continue;
                }

                ++ip;
                break;
            }
        }

    emit_last_literals:
        const size_t lastLit = srcSize - anchor;
        const uint8_t lastToken = static_cast<uint8_t>(lastLit < 15u ? lastLit : 15u);
        dst.push_back(static_cast<uint8_t>(lastToken << 4u));
        if (lastLit >= 15u)
        {
            appendExtLength(dst, lastLit - 15u);
        }
        if (lastLit > 0u)
        {
            dst.insert(dst.end(), src + anchor, src + srcSize);
        }
        return true;
    }

    bool decompressBlock(const uint8_t *src, size_t srcSize, uint8_t *dst, size_t uncompressedSize) noexcept
    {
        if (uncompressedSize == 0u)
        {
            return srcSize == 0u;
        }
        if (!src || !dst || srcSize == 0u)
        {
            return false;
        }

        size_t inPos = 0u;
        size_t outPos = 0u;

        while (inPos < srcSize)
        {
            const uint8_t token = src[inPos++];
            size_t litLen = static_cast<size_t>(token >> 4u);
            if (litLen == 15u)
            {
                for (;;)
                {
                    if (inPos >= srcSize)
                    {
                        return false;
                    }
                    const uint8_t extra = src[inPos++];
                    if (litLen > uncompressedSize - outPos ||
                        static_cast<size_t>(extra) > (uncompressedSize - outPos) - litLen)
                    {
                        return false;
                    }
                    litLen += extra;
                    if (extra != 255u)
                    {
                        break;
                    }
                }
            }

            if (litLen > srcSize - inPos || litLen > uncompressedSize - outPos)
            {
                return false;
            }
            if (litLen > 0u)
            {
                std::memcpy(dst + outPos, src + inPos, litLen);
                inPos += litLen;
                outPos += litLen;
            }

            if (inPos == srcSize)
            {
                break;
            }

            if (srcSize - inPos < 2u)
            {
                return false;
            }
            const uint16_t offset = static_cast<uint16_t>(
                static_cast<uint16_t>(src[inPos]) |
                (static_cast<uint16_t>(src[inPos + 1u]) << 8u));
            inPos += 2u;
            if (offset == 0u || static_cast<size_t>(offset) > outPos)
            {
                return false;
            }

            size_t matchLen = static_cast<size_t>(token & 0x0Fu) + kMinMatch;
            if ((token & 0x0Fu) == 15u)
            {
                for (;;)
                {
                    if (inPos >= srcSize)
                    {
                        return false;
                    }
                    const uint8_t extra = src[inPos++];
                    if (matchLen > uncompressedSize - outPos ||
                        static_cast<size_t>(extra) > (uncompressedSize - outPos) - matchLen)
                    {
                        return false;
                    }
                    matchLen += extra;
                    if (extra != 255u)
                    {
                        break;
                    }
                }
            }

            if (matchLen > uncompressedSize - outPos)
            {
                return false;
            }

            if (offset == 1u)
            {
                std::memset(dst + outPos, dst[outPos - 1u], matchLen);
            }
            else if (static_cast<size_t>(offset) >= matchLen)
            {
                std::memcpy(dst + outPos, dst + outPos - offset, matchLen);
            }
            else
            {
                const size_t dist = static_cast<size_t>(offset);
                for (size_t i = 0u; i < matchLen; ++i)
                {
                    dst[outPos + i] = dst[outPos - dist + i];
                }
            }
            outPos += matchLen;
        }

        return inPos == srcSize && outPos == uncompressedSize;
    }

    void SaveStateHeader::setElfName(std::string_view name) noexcept
    {
        std::memset(elfName, 0, sizeof(elfName));
        const size_t n = std::min(name.size(), sizeof(elfName) - 1u);
        if (n > 0u)
        {
            std::memcpy(elfName, name.data(), n);
        }
    }

    void SaveStateHeader::setActiveOverlay(std::string_view overlay) noexcept
    {
        std::memset(activeOverlay, 0, sizeof(activeOverlay));
        const size_t n = std::min(overlay.size(), sizeof(activeOverlay) - 1u);
        if (n > 0u)
        {
            std::memcpy(activeOverlay, overlay.data(), n);
        }
    }

    std::string SaveStateHeader::elfNameString() const
    {
        size_t len = 0u;
        while (len < sizeof(elfName) && elfName[len] != '\0')
        {
            ++len;
        }
        return std::string(elfName, len);
    }

    std::string SaveStateHeader::activeOverlayString() const
    {
        size_t len = 0u;
        while (len < sizeof(activeOverlay) && activeOverlay[len] != '\0')
        {
            ++len;
        }
        return std::string(activeOverlay, len);
    }

    const ChunkEntry *SaveStateContainer::findChunk(uint32_t fourcc) const noexcept
    {
        for (const ChunkEntry &c : chunks)
        {
            if (c.fourcc == fourcc)
            {
                return &c;
            }
        }
        return nullptr;
    }

    ChunkEntry *SaveStateContainer::findChunk(uint32_t fourcc) noexcept
    {
        for (ChunkEntry &c : chunks)
        {
            if (c.fourcc == fourcc)
            {
                return &c;
            }
        }
        return nullptr;
    }

    void SaveStateContainer::setChunk(uint32_t fourcc, uint32_t version, std::vector<uint8_t> data)
    {
        if (ChunkEntry *existing = findChunk(fourcc))
        {
            existing->version = version;
            existing->data = std::move(data);
            return;
        }
        chunks.push_back(ChunkEntry{fourcc, version, std::move(data)});
    }

    bool writeSaveStateFile(const std::filesystem::path &path,
                            const SaveStateContainer &container,
                            std::string *errOut)
    {
        if (path.empty())
        {
            setError(errOut, "save state path is empty");
            return false;
        }
        if (container.chunks.size() > kMaxChunkCount)
        {
            setError(errOut, "save state chunk count exceeds limit");
            return false;
        }

        size_t estimatedPayload = 0u;
        for (const ChunkEntry &chunk : container.chunks)
        {
            if (chunk.data.size() > kMaxPayloadBytes ||
                estimatedPayload > kMaxPayloadBytes - chunk.data.size() - 16u)
            {
                setError(errOut, "save state payload exceeds maximum allowed size");
                return false;
            }
            estimatedPayload += 16u + chunk.data.size();
        }

        size_t thumbChunkIndex = container.chunks.size();
        for (size_t i = 0u; i < container.chunks.size(); ++i)
        {
            if (container.chunks[i].fourcc == kChunkThumb)
            {
                thumbChunkIndex = i;
                break;
            }
        }

        std::vector<uint8_t> payload;
        payload.reserve(estimatedPayload);
        {
            BinaryWriter w(payload);
            auto emitChunk = [&w](const ChunkEntry &chunk)
            {
                w.writeU32(chunk.fourcc);
                w.writeU32(chunk.version);
                w.writeU32(static_cast<uint32_t>(chunk.data.size()));
                w.writeU32(crc32(chunk.data.data(), chunk.data.size()));
                w.writeBytes(chunk.data.data(), chunk.data.size());
            };
            // Always serialize THMB first so inspectSaveStateFile() can partially decompress only
            // the small thumbnail chunk without touching RDRAM/VRAM/IOP chunks.
            if (thumbChunkIndex < container.chunks.size())
            {
                emitChunk(container.chunks[thumbChunkIndex]);
            }
            for (size_t i = 0u; i < container.chunks.size(); ++i)
            {
                if (i == thumbChunkIndex)
                {
                    continue;
                }
                emitChunk(container.chunks[i]);
            }
        }

        SaveStateHeader hdr = container.header;
        std::memcpy(hdr.magic, kMagic.data(), kMagic.size());
        hdr.formatVersion = kFormatVersion;
        if (thumbChunkIndex < container.chunks.size())
        {
            hdr.flags |= kFlagHasThumbFirst;
        }
        else
        {
            hdr.flags &= ~kFlagHasThumbFirst;
        }
        hdr.elfName[sizeof(hdr.elfName) - 1u] = '\0';
        hdr.activeOverlay[sizeof(hdr.activeOverlay) - 1u] = '\0';
        hdr.uncompressedSize = static_cast<uint64_t>(payload.size());
        hdr.payloadHash64 = fnv1a64(payload.data(), payload.size());
        hdr.chunkCount = static_cast<uint32_t>(container.chunks.size());

        std::vector<uint8_t> compressed;
        const uint8_t *wireData = payload.data();
        size_t wireSize = payload.size();
        if (!payload.empty() && compressBlock(payload.data(), payload.size(), compressed) &&
            compressed.size() < payload.size())
        {
            hdr.flags |= kFlagCompressed;
            wireData = compressed.data();
            wireSize = compressed.size();
        }
        else
        {
            hdr.flags &= ~kFlagCompressed;
        }
        hdr.compressedSize = static_cast<uint64_t>(wireSize);

        std::vector<uint8_t> headerBytes;
        serializeHeader(hdr, headerBytes);

        std::error_code ec;
        if (const std::filesystem::path parent = path.parent_path(); !parent.empty())
        {
            std::filesystem::create_directories(parent, ec);
            if (ec)
            {
                setError(errOut, "failed to create save state directory: " + ec.message());
                return false;
            }
        }

        std::filesystem::path tmpPath = path;
        tmpPath += ".tmp";

        {
            std::ofstream out(tmpPath, std::ios::binary | std::ios::trunc);
            if (!out.is_open())
            {
                setError(errOut, "failed to open temporary save state file for writing");
                return false;
            }
            out.write(reinterpret_cast<const char *>(headerBytes.data()),
                      static_cast<std::streamsize>(headerBytes.size()));
            if (wireSize > 0u)
            {
                out.write(reinterpret_cast<const char *>(wireData),
                          static_cast<std::streamsize>(wireSize));
            }
            out.flush();
            if (!out.good())
            {
                out.close();
                std::filesystem::remove(tmpPath, ec);
                setError(errOut, "failed while writing save state file");
                return false;
            }
        }

#if defined(_WIN32)
        constexpr unsigned long kMoveReplaceExisting = 0x1ul;
        constexpr unsigned long kMoveWriteThrough = 0x8ul;
        const std::wstring srcW = tmpPath.wstring();
        const std::wstring dstW = path.wstring();
        if (MoveFileExW(srcW.c_str(), dstW.c_str(), kMoveReplaceExisting | kMoveWriteThrough) == 0)
        {
            std::filesystem::remove(tmpPath, ec);
            setError(errOut, "failed to atomically rename temporary save state file");
            return false;
        }
#else
        std::filesystem::rename(tmpPath, path, ec);
        if (ec)
        {
            std::error_code rmEc;
            std::filesystem::remove(tmpPath, rmEc);
            setError(errOut, "failed to atomically rename temporary save state file: " + ec.message());
            return false;
        }
#endif
        return true;
    }

    std::vector<uint8_t> encodeThumbnailChunk(const SaveStateThumbnail &thumb)
    {
        if (thumb.width == 0u || thumb.height == 0u ||
            thumb.width > kMaxThumbnailDimension || thumb.height > kMaxThumbnailDimension)
        {
            return {};
        }
        const size_t expectedBytes =
            static_cast<size_t>(thumb.width) * static_cast<size_t>(thumb.height) * 4u;
        if (thumb.rgba.size() != expectedBytes)
        {
            return {};
        }

        std::vector<uint8_t> out;
        out.reserve(kThumbnailHeaderBytes + expectedBytes);
        BinaryWriter w(out);
        w.writeU32(thumb.width);
        w.writeU32(thumb.height);
        w.writeBytes(thumb.rgba.data(), expectedBytes);
        return out;
    }

    bool decodeThumbnailChunk(const uint8_t *data, size_t size, SaveStateThumbnail &out)
    {
        out = SaveStateThumbnail{};
        if (!data || size < kThumbnailHeaderBytes || size > kMaxThumbnailChunkBytes)
        {
            return false;
        }

        BinaryReader r(data, size, 0u);
        uint32_t w = 0u;
        uint32_t h = 0u;
        if (!r.readU32(w) || !r.readU32(h))
        {
            return false;
        }
        if (w == 0u || h == 0u || w > kMaxThumbnailDimension || h > kMaxThumbnailDimension)
        {
            return false;
        }

        const uint64_t pixelCount = static_cast<uint64_t>(w) * static_cast<uint64_t>(h);
        const uint64_t rgbaBytes64 = pixelCount * 4ull;
        if (rgbaBytes64 > static_cast<uint64_t>(std::numeric_limits<size_t>::max() - kThumbnailHeaderBytes))
        {
            return false;
        }
        const size_t rgbaBytes = static_cast<size_t>(rgbaBytes64);
        if (size != kThumbnailHeaderBytes + rgbaBytes)
        {
            return false;
        }

        out.width = w;
        out.height = h;
        out.rgba.resize(rgbaBytes);
        if (!r.readBytes(out.rgba.data(), rgbaBytes))
        {
            out = SaveStateThumbnail{};
            return false;
        }
        return true;
    }

    SaveStateThumbnail downsampleRgbaThumbnail(const uint8_t *srcRgba,
                                               int srcW,
                                               int srcH,
                                               int dstW,
                                               int dstH)
    {
        SaveStateThumbnail out{};
        if (!srcRgba || srcW <= 0 || srcH <= 0 || dstW <= 0 || dstH <= 0 ||
            srcW > 16384 || srcH > 16384 ||
            dstW > static_cast<int>(kMaxThumbnailDimension) ||
            dstH > static_cast<int>(kMaxThumbnailDimension))
        {
            return out;
        }

        const size_t uSrcW = static_cast<size_t>(srcW);
        const size_t uDstW = static_cast<size_t>(dstW);
        const size_t uDstH = static_cast<size_t>(dstH);

        out.width = static_cast<uint32_t>(dstW);
        out.height = static_cast<uint32_t>(dstH);
        out.rgba.resize(uDstW * uDstH * 4u, 0u);

        std::vector<size_t> x0Table(uDstW);
        std::vector<size_t> x1Table(uDstW);
        std::vector<uint32_t> wxTable(uDstW);

        const float scaleX = static_cast<float>(srcW) / static_cast<float>(dstW);
        const float maxSrcX = static_cast<float>(srcW - 1);
        for (size_t dx = 0u; dx < uDstW; ++dx)
        {
            float fx = (static_cast<float>(dx) + 0.5f) * scaleX - 0.5f;
            fx = std::clamp(fx, 0.0f, maxSrcX);
            const size_t x0 = static_cast<size_t>(fx);
            const size_t x1 = (x0 + 1u < uSrcW) ? (x0 + 1u) : x0;
            const float frac = fx - static_cast<float>(x0);
            const uint32_t uwx = static_cast<uint32_t>(std::clamp(static_cast<int>(frac * 256.0f + 0.5f), 0, 256));
            x0Table[dx] = x0 * 4u;
            x1Table[dx] = x1 * 4u;
            wxTable[dx] = uwx;
        }

        const size_t srcStride = uSrcW * 4u;
        const float scaleY = static_cast<float>(srcH) / static_cast<float>(dstH);
        const float maxSrcY = static_cast<float>(srcH - 1);
        const size_t uSrcH = static_cast<size_t>(srcH);

        for (size_t dy = 0u; dy < uDstH; ++dy)
        {
            float fy = (static_cast<float>(dy) + 0.5f) * scaleY - 0.5f;
            fy = std::clamp(fy, 0.0f, maxSrcY);
            const size_t y0 = static_cast<size_t>(fy);
            const size_t y1 = (y0 + 1u < uSrcH) ? (y0 + 1u) : y0;
            const float fracY = fy - static_cast<float>(y0);
            const uint32_t uwy = static_cast<uint32_t>(std::clamp(static_cast<int>(fracY * 256.0f + 0.5f), 0, 256));
            const uint32_t invWy = 256u - uwy;

            const uint8_t *row0 = srcRgba + y0 * srcStride;
            const uint8_t *row1 = srcRgba + y1 * srcStride;
            uint8_t *dstRow = out.rgba.data() + dy * (uDstW * 4u);

            for (size_t dx = 0u; dx < uDstW; ++dx)
            {
                const uint32_t uwx = wxTable[dx];
                const uint32_t invWx = 256u - uwx;
                const uint32_t w00 = invWx * invWy;
                const uint32_t w10 = uwx * invWy;
                const uint32_t w01 = invWx * uwy;
                const uint32_t w11 = uwx * uwy;

                const uint8_t *p00 = row0 + x0Table[dx];
                const uint8_t *p10 = row0 + x1Table[dx];
                const uint8_t *p01 = row1 + x0Table[dx];
                const uint8_t *p11 = row1 + x1Table[dx];
                uint8_t *dstPx = dstRow + dx * 4u;

                for (size_t c = 0u; c < 4u; ++c)
                {
                    const uint32_t sum =
                        static_cast<uint32_t>(p00[c]) * w00 +
                        static_cast<uint32_t>(p10[c]) * w10 +
                        static_cast<uint32_t>(p01[c]) * w01 +
                        static_cast<uint32_t>(p11[c]) * w11 + 32768u;
                    dstPx[c] = static_cast<uint8_t>(sum >> 16u);
                }
            }
        }

        return out;
    }

    SaveStateSlotInfo inspectSaveStateFile(const std::filesystem::path &path, bool loadThumbnail)
    {
        SaveStateSlotInfo info{};
        if (path.empty())
        {
            return info;
        }

        std::error_code ec;
        if (!std::filesystem::exists(path, ec) || ec || !std::filesystem::is_regular_file(path, ec) || ec)
        {
            return info;
        }

        info.exists = true;
        const uint64_t fileSize64 = std::filesystem::file_size(path, ec);
        if (ec)
        {
            return info;
        }
        info.fileSizeBytes = fileSize64;
        if (fileSize64 < kSerializedHeaderSize || fileSize64 > kSerializedHeaderSize + kMaxPayloadBytes)
        {
            return info;
        }

        std::ifstream in(path, std::ios::binary);
        if (!in.is_open())
        {
            return info;
        }

        std::array<uint8_t, kSerializedHeaderSize> rawHeader{};
        in.read(reinterpret_cast<char *>(rawHeader.data()),
                static_cast<std::streamsize>(rawHeader.size()));
        if (in.gcount() != static_cast<std::streamsize>(rawHeader.size()))
        {
            return info;
        }

        SaveStateHeader hdr{};
        if (!deserializeHeader(rawHeader.data(), rawHeader.size(), hdr, nullptr))
        {
            return info;
        }

        if (fileSize64 != static_cast<uint64_t>(kSerializedHeaderSize) + hdr.compressedSize)
        {
            return info;
        }
        const bool isCompressed = (hdr.flags & kFlagCompressed) != 0u;
        if (!isCompressed && hdr.compressedSize != hdr.uncompressedSize)
        {
            return info;
        }

        info.version = hdr.formatVersion;
        info.timestampUtc = hdr.timestampUtc;
        info.elfName = hdr.elfNameString();
        info.activeOverlay = hdr.activeOverlayString();
        info.gameId = !info.elfName.empty() ? info.elfName : path.parent_path().filename().string();

        if (!loadThumbnail || hdr.chunkCount == 0u || hdr.uncompressedSize < 16u)
        {
            info.valid = true;
            return info;
        }

        if (!isCompressed)
        {
            uint64_t cursor = 0u;
            for (uint32_t i = 0u; i < hdr.chunkCount; ++i)
            {
                if (hdr.uncompressedSize - cursor < 16u)
                {
                    return info;
                }
                uint8_t chunkHdr[16]{};
                in.read(reinterpret_cast<char *>(chunkHdr), static_cast<std::streamsize>(sizeof(chunkHdr)));
                if (in.gcount() != static_cast<std::streamsize>(sizeof(chunkHdr)))
                {
                    return info;
                }
                cursor += 16u;

                BinaryReader r(chunkHdr, sizeof(chunkHdr), 0u);
                uint32_t fourcc = 0u;
                uint32_t chunkVer = 0u;
                uint32_t dataSize = 0u;
                uint32_t expectedCrc = 0u;
                if (!r.readU32(fourcc) || !r.readU32(chunkVer) || !r.readU32(dataSize) || !r.readU32(expectedCrc))
                {
                    return info;
                }
                (void)chunkVer;
                if (static_cast<uint64_t>(dataSize) > hdr.uncompressedSize - cursor)
                {
                    return info;
                }

                if (fourcc == kChunkThumb)
                {
                    if (dataSize > kMaxThumbnailChunkBytes)
                    {
                        return info;
                    }
                    std::vector<uint8_t> thumbBytes(dataSize);
                    if (dataSize > 0u)
                    {
                        in.read(reinterpret_cast<char *>(thumbBytes.data()), static_cast<std::streamsize>(dataSize));
                        if (in.gcount() != static_cast<std::streamsize>(dataSize))
                        {
                            return info;
                        }
                    }
                    if (crc32(thumbBytes.data(), thumbBytes.size()) != expectedCrc)
                    {
                        return info;
                    }
                    SaveStateThumbnail decoded{};
                    if (!decodeThumbnailChunk(thumbBytes.data(), thumbBytes.size(), decoded))
                    {
                        return info;
                    }
                    info.thumbnail = std::move(decoded);
                    info.valid = true;
                    return info;
                }

                // Skip heavy non-thumbnail chunks without reading their payloads.
                in.seekg(static_cast<std::streamoff>(dataSize), std::ios::cur);
                if (!in.good())
                {
                    return info;
                }
                cursor += dataSize;
            }
            info.valid = true;
            return info;
        }

        // Compressed container: partially read & LZ4-decompress ONLY chunk 0 ("THMB"),
        // skipping all subsequent heavy chunks (RDRAM/VRAM/IOP/etc.).
        const size_t wireSize = static_cast<size_t>(hdr.compressedSize);
        const size_t totalUncompressed = static_cast<size_t>(hdr.uncompressedSize);
        const bool hasThumbFirstFlag = (hdr.flags & kFlagHasThumbFirst) != 0u;

        std::vector<uint8_t> compBuf;
        auto ensureCompressedBytes = [&](size_t wantBytes) -> bool
        {
            const size_t clampedWant = std::min(wantBytes, wireSize);
            if (compBuf.size() >= clampedWant)
            {
                return true;
            }
            const size_t toRead = clampedWant - compBuf.size();
            const size_t oldSize = compBuf.size();
            compBuf.resize(clampedWant);
            in.read(reinterpret_cast<char *>(compBuf.data() + oldSize),
                    static_cast<std::streamsize>(toRead));
            return in.gcount() == static_cast<std::streamsize>(toRead);
        };

        auto decompressTarget = [&](std::vector<uint8_t> &outBuf, size_t targetBytes) -> bool
        {
            outBuf.resize(targetBytes);
            size_t askComp = std::max<size_t>(compBuf.size(), targetBytes + (targetBytes / 32u) + 4096u);
            for (;;)
            {
                if (!ensureCompressedBytes(askComp))
                {
                    return false;
                }
                const bool isComplete = (compBuf.size() == wireSize);
                const PrefixDecompressStatus st = decompressBlockPrefix(
                    compBuf.data(),
                    compBuf.size(),
                    isComplete,
                    outBuf.data(),
                    targetBytes,
                    totalUncompressed);
                if (st == PrefixDecompressStatus::Ok)
                {
                    return true;
                }
                if (st == PrefixDecompressStatus::Corrupt || isComplete)
                {
                    return false;
                }
                const size_t doubled = (compBuf.size() > wireSize / 2u) ? wireSize : (compBuf.size() * 2u);
                const size_t stepped = (wireSize <= 65536u || askComp > wireSize - 65536u) ? wireSize : (askComp + 65536u);
                askComp = std::min(std::max(doubled, stepped), wireSize);
            }
        };

        std::vector<uint8_t> firstChunkHdr;
        if (!decompressTarget(firstChunkHdr, 16u))
        {
            return info;
        }

        BinaryReader hdrReader(firstChunkHdr.data(), firstChunkHdr.size(), 0u);
        uint32_t fourcc = 0u;
        uint32_t chunkVer = 0u;
        uint32_t dataSize = 0u;
        uint32_t expectedCrc = 0u;
        if (!hdrReader.readU32(fourcc) || !hdrReader.readU32(chunkVer) ||
            !hdrReader.readU32(dataSize) || !hdrReader.readU32(expectedCrc))
        {
            return info;
        }
        (void)chunkVer;

        if (fourcc != kChunkThumb)
        {
            if (hasThumbFirstFlag)
            {
                return info; // Flag promised THMB first, but payload disagrees.
            }
            // Legacy v1 or thumbnail-less save state: valid with empty thumbnail, zero heavy decompression!
            info.valid = true;
            return info;
        }

        if (dataSize > kMaxThumbnailChunkBytes ||
            static_cast<uint64_t>(dataSize) > hdr.uncompressedSize - 16u)
        {
            return info;
        }

        std::vector<uint8_t> thumbChunkBuf;
        if (!decompressTarget(thumbChunkBuf, 16u + static_cast<size_t>(dataSize)))
        {
            return info;
        }

        const uint8_t *thumbData = thumbChunkBuf.data() + 16u;
        if (crc32(thumbData, static_cast<size_t>(dataSize)) != expectedCrc)
        {
            return info;
        }

        SaveStateThumbnail decoded{};
        if (!decodeThumbnailChunk(thumbData, static_cast<size_t>(dataSize), decoded))
        {
            return info;
        }

        info.thumbnail = std::move(decoded);
        info.valid = true;
        return info;
    }

    bool readSaveStateHeaderOnly(const std::filesystem::path &path,
                                 SaveStateHeader &outHeader,
                                 std::string *errOut)
    {
        std::ifstream in(path, std::ios::binary);
        if (!in.is_open())
        {
            setError(errOut, "failed to open save state file");
            return false;
        }
        std::array<uint8_t, kSerializedHeaderSize> rawHeader{};
        in.read(reinterpret_cast<char *>(rawHeader.data()),
                static_cast<std::streamsize>(rawHeader.size()));
        if (in.gcount() != static_cast<std::streamsize>(rawHeader.size()))
        {
            setError(errOut, "truncated save state header");
            return false;
        }
        return deserializeHeader(rawHeader.data(), rawHeader.size(), outHeader, errOut);
    }

    bool readSaveStateFile(const std::filesystem::path &path,
                           SaveStateContainer &out,
                           std::string *errOut)
    {
        std::error_code ec;
        const uint64_t fileSize64 = std::filesystem::file_size(path, ec);
        if (ec)
        {
            setError(errOut, "failed to stat save state file: " + ec.message());
            return false;
        }
        if (fileSize64 < kSerializedHeaderSize || fileSize64 > kSerializedHeaderSize + kMaxPayloadBytes)
        {
            setError(errOut, "save state file size is out of valid range");
            return false;
        }

        std::ifstream in(path, std::ios::binary);
        if (!in.is_open())
        {
            setError(errOut, "failed to open save state file");
            return false;
        }

        std::vector<uint8_t> rawFile(static_cast<size_t>(fileSize64));
        in.read(reinterpret_cast<char *>(rawFile.data()),
                static_cast<std::streamsize>(rawFile.size()));
        if (in.gcount() != static_cast<std::streamsize>(rawFile.size()))
        {
            setError(errOut, "failed to read complete save state file");
            return false;
        }

        SaveStateHeader hdr{};
        if (!deserializeHeader(rawFile.data(), rawFile.size(), hdr, errOut))
        {
            return false;
        }

        const size_t wireSize = rawFile.size() - kSerializedHeaderSize;
        if (static_cast<uint64_t>(wireSize) != hdr.compressedSize)
        {
            setError(errOut, "save state compressed payload size mismatch");
            return false;
        }

        const uint8_t *wireData = rawFile.data() + kSerializedHeaderSize;
        std::vector<uint8_t> payload;
        if ((hdr.flags & kFlagCompressed) != 0u)
        {
            payload.resize(static_cast<size_t>(hdr.uncompressedSize));
            if (!decompressBlock(wireData, wireSize, payload.data(), payload.size()))
            {
                setError(errOut, "save state decompression failed (corrupt block)");
                return false;
            }
        }
        else
        {
            if (hdr.compressedSize != hdr.uncompressedSize)
            {
                setError(errOut, "uncompressed save state size mismatch");
                return false;
            }
            payload.assign(wireData, wireData + wireSize);
        }

        const uint64_t actualHash = fnv1a64(payload.data(), payload.size());
        if (actualHash != hdr.payloadHash64)
        {
            setError(errOut, "save state payload integrity hash mismatch");
            return false;
        }

        BinaryReader r(payload.data(), payload.size(), 0u);
        std::vector<ChunkEntry> parsedChunks;
        parsedChunks.reserve(hdr.chunkCount);
        for (uint32_t i = 0u; i < hdr.chunkCount; ++i)
        {
            ChunkEntry entry{};
            uint32_t dataSize = 0u;
            uint32_t expectedChunkCrc = 0u;
            if (!r.readU32(entry.fourcc) ||
                !r.readU32(entry.version) ||
                !r.readU32(dataSize) ||
                !r.readU32(expectedChunkCrc) ||
                !r.hasRemaining(dataSize))
            {
                setError(errOut, "corrupt chunk header in save state");
                return false;
            }
            entry.data.resize(dataSize);
            if (dataSize > 0u && !r.readBytes(entry.data.data(), dataSize))
            {
                setError(errOut, "failed to read chunk bytes in save state");
                return false;
            }
            if (crc32(entry.data.data(), entry.data.size()) != expectedChunkCrc)
            {
                setError(errOut, "chunk CRC32 mismatch in save state");
                return false;
            }
            parsedChunks.push_back(std::move(entry));
        }

        if (!r.atEnd())
        {
            setError(errOut, "trailing unread bytes in save state payload");
            return false;
        }

        out.header = hdr;
        out.chunks = std::move(parsedChunks);
        return true;
    }

    void saveKernelAndStubState(std::vector<uint8_t> &out)
    {
        BinaryWriter w(out);
        w.writeU32(kKernelStateMagic);
        w.writeU32(kKernelStateVersion);

        ps2_syscalls::saveSyscallSharedState(out);
        ps2_syscalls::saveFileIoState(out);
        ps2_stubs::saveSifState(out);
        ps2_stubs::saveCdState(out);
        ps2_stubs::saveMemoryCardState(out);
        ps2_stubs::saveDmaStubState(out);
        ps2_stubs::saveGsStubState(out);
        ps2_stubs::saveLibCState(out);
        ps2_stubs::saveAudioStubState(out);
        ps2_stubs::savePadRuntimeState(out);
    }

    bool loadKernelAndStubState(const uint8_t *data, size_t size, size_t &offset)
    {
        BinaryReader r(data, size, offset);
        uint32_t magic = 0u;
        uint32_t version = 0u;
        if (!r.readU32(magic) || magic != kKernelStateMagic ||
            !r.readU32(version) || version != kKernelStateVersion)
        {
            return false;
        }

        size_t cur = r.offset();
        if (!ps2_syscalls::loadSyscallSharedState(data, size, cur) ||
            !ps2_syscalls::loadFileIoState(data, size, cur) ||
            !ps2_stubs::loadSifState(data, size, cur) ||
            !ps2_stubs::loadCdState(data, size, cur) ||
            !ps2_stubs::loadMemoryCardState(data, size, cur) ||
            !ps2_stubs::loadDmaStubState(data, size, cur) ||
            !ps2_stubs::loadGsStubState(data, size, cur) ||
            !ps2_stubs::loadLibCState(data, size, cur) ||
            !ps2_stubs::loadAudioStubState(data, size, cur) ||
            !ps2_stubs::loadPadRuntimeState(data, size, cur))
        {
            return false;
        }

        // Cleanly destroy any live host FFmpeg decoder state on Quick-Load.
        ps2_stubs::resetMpegStubState();

        offset = cur;
        return true;
    }
}
