#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <limits>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

struct R5900Context;
class PS2Runtime;

namespace ps2_stubs
{
    [[nodiscard]] bool isMpegPlaybackActive();
    void resetMpegStubState();
    [[nodiscard]] bool hasOpenMcWriteFile();
    void saveMemoryCardState(std::vector<uint8_t> &out);
    [[nodiscard]] bool loadMemoryCardState(const uint8_t *data, size_t size, size_t &offset);

    void resumeCdStReadFromAction(uint8_t *rdram,
                                  R5900Context *ctx,
                                  PS2Runtime *runtime,
                                  uint32_t requestedSectors,
                                  uint32_t buffer,
                                  uint32_t errorAddress,
                                  uint32_t sectorsRead);

    void saveCdState(std::vector<uint8_t> &out);
    [[nodiscard]] bool loadCdState(const uint8_t *data, size_t size, size_t &offset);
    void saveDmaStubState(std::vector<uint8_t> &out);
    [[nodiscard]] bool loadDmaStubState(const uint8_t *data, size_t size, size_t &offset);
    void saveGsStubState(std::vector<uint8_t> &out);
    [[nodiscard]] bool loadGsStubState(const uint8_t *data, size_t size, size_t &offset);
    void saveLibCState(std::vector<uint8_t> &out);
    [[nodiscard]] bool loadLibCState(const uint8_t *data, size_t size, size_t &offset);
    void saveSifState(std::vector<uint8_t> &out);
    [[nodiscard]] bool loadSifState(const uint8_t *data, size_t size, size_t &offset);
    void saveAudioStubState(std::vector<uint8_t> &out);
    [[nodiscard]] bool loadAudioStubState(const uint8_t *data, size_t size, size_t &offset);
    void savePadRuntimeState(std::vector<uint8_t> &out);
    [[nodiscard]] bool loadPadRuntimeState(const uint8_t *data, size_t size, size_t &offset);
}

namespace ps2_syscalls
{
    void saveSyscallSharedState(std::vector<uint8_t> &out);
    [[nodiscard]] bool loadSyscallSharedState(const uint8_t *data, size_t size, size_t &offset);
    void saveFileIoState(std::vector<uint8_t> &out);
    [[nodiscard]] bool loadFileIoState(const uint8_t *data, size_t size, size_t &offset);
}

namespace ps2_savestate
{
    inline constexpr std::array<char, 8> kMagic = {'P', 'S', '2', 'R', 'S', 'T', 'A', 'T'};
    inline constexpr uint32_t kFormatVersion = 1u;
    inline constexpr uint32_t kFlagCompressed = 1u << 0;
    inline constexpr uint32_t kFlagHasThumbFirst = 1u << 1;
    inline constexpr size_t kSerializedHeaderSize = 192u;
    inline constexpr size_t kMaxPayloadBytes = 256u * 1024u * 1024u;
    inline constexpr uint32_t kMaxThumbnailDimension = 512u;
    inline constexpr size_t kThumbnailHeaderBytes = 8u; // [uint32_t width][uint32_t height]
    inline constexpr size_t kMaxThumbnailChunkBytes =
        kThumbnailHeaderBytes + static_cast<size_t>(kMaxThumbnailDimension) *
                                    static_cast<size_t>(kMaxThumbnailDimension) * 4u;

    [[nodiscard]] constexpr uint32_t makeFourCC(char a, char b, char c, char d) noexcept
    {
        return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
               (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8u) |
               (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16u) |
               (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24u);
    }

    inline constexpr uint32_t kChunkMeta = makeFourCC('M', 'E', 'T', 'A');
    inline constexpr uint32_t kChunkMemory = makeFourCC('M', 'E', 'M', '0');
    inline constexpr uint32_t kChunkEeScheduler = makeFourCC('E', 'E', 'S', 'C');
    inline constexpr uint32_t kChunkVu0 = makeFourCC('V', 'U', '0', '0');
    inline constexpr uint32_t kChunkVu1 = makeFourCC('V', 'U', '1', '0');
    inline constexpr uint32_t kChunkIop = makeFourCC('I', 'O', 'P', '0');
    inline constexpr uint32_t kChunkGs = makeFourCC('G', 'S', '0', '0');
    inline constexpr uint32_t kChunkGif = makeFourCC('G', 'I', 'F', '0');
    inline constexpr uint32_t kChunkVfs = makeFourCC('V', 'F', 'S', '0');
    inline constexpr uint32_t kChunkKernel = makeFourCC('K', 'E', 'R', 'N');
    inline constexpr uint32_t kChunkAudio = makeFourCC('A', 'U', 'D', '0');
    inline constexpr uint32_t kChunkRuntime = makeFourCC('R', 'T', '0', '0');
    inline constexpr uint32_t kChunkThumb = makeFourCC('T', 'H', 'M', 'B');

    class BinaryWriter
    {
    public:
        explicit BinaryWriter(std::vector<uint8_t> &buffer) noexcept
            : m_buffer(buffer)
        {
        }

        void reserve(size_t extraBytes)
        {
            m_buffer.reserve(m_buffer.size() + extraBytes);
        }

        [[nodiscard]] size_t size() const noexcept
        {
            return m_buffer.size();
        }

        template <typename T>
        void writePod(const T &value)
        {
            static_assert(std::is_trivially_copyable_v<T>, "BinaryWriter::writePod requires trivially copyable type");
            const size_t oldSize = m_buffer.size();
            m_buffer.resize(oldSize + sizeof(T));
            std::memcpy(m_buffer.data() + oldSize, &value, sizeof(T));
        }

        void writeBool(bool value)
        {
            writeU8(value ? 1u : 0u);
        }

        void writeU8(uint8_t value) { writePod(value); }
        void writeU16(uint16_t value) { writePod(value); }
        void writeU32(uint32_t value) { writePod(value); }
        void writeU64(uint64_t value) { writePod(value); }
        void writeI32(int32_t value) { writePod(value); }
        void writeI64(int64_t value) { writePod(value); }
        void writeF32(float value) { writePod(value); }
        void writeF64(double value) { writePod(value); }

        void writeBytes(const void *data, size_t sizeBytes)
        {
            if (sizeBytes == 0u || !data)
            {
                return;
            }
            const size_t oldSize = m_buffer.size();
            m_buffer.resize(oldSize + sizeBytes);
            std::memcpy(m_buffer.data() + oldSize, data, sizeBytes);
        }

        void writeByteVector(const std::vector<uint8_t> &bytes)
        {
            writeU32(static_cast<uint32_t>(bytes.size()));
            writeBytes(bytes.data(), bytes.size());
        }

        void writeString(std::string_view text)
        {
            writeU32(static_cast<uint32_t>(text.size()));
            writeBytes(text.data(), text.size());
        }

        template <typename T>
        void writePodVector(const std::vector<T> &vec)
        {
            static_assert(std::is_trivially_copyable_v<T>, "BinaryWriter::writePodVector requires trivially copyable type");
            writeU32(static_cast<uint32_t>(vec.size()));
            if (!vec.empty())
            {
                writeBytes(vec.data(), vec.size() * sizeof(T));
            }
        }

        template <typename Container, typename WriteElemFn>
        void writeSequence(const Container &container, WriteElemFn &&writeElem)
        {
            writeU32(static_cast<uint32_t>(container.size()));
            for (const auto &elem : container)
            {
                if constexpr (std::is_invocable_v<WriteElemFn &, BinaryWriter &, decltype((elem))>)
                {
                    writeElem(*this, elem);
                }
                else
                {
                    writeElem(elem);
                }
            }
        }

        template <typename Map, typename WritePairFn>
        void writeMap(const Map &map, WritePairFn &&writePair)
        {
            writeU32(static_cast<uint32_t>(map.size()));
            for (const auto &[k, v] : map)
            {
                if constexpr (std::is_invocable_v<WritePairFn &, BinaryWriter &, decltype((k)), decltype((v))>)
                {
                    writePair(*this, k, v);
                }
                else
                {
                    writePair(k, v);
                }
            }
        }

        template <typename Map, typename WriteKeyFn, typename WriteValFn>
        void writeMap(const Map &map, WriteKeyFn &&writeKey, WriteValFn &&writeVal)
        {
            writeU32(static_cast<uint32_t>(map.size()));
            for (const auto &[k, v] : map)
            {
                writeKey(*this, k);
                writeVal(*this, v);
            }
        }

    private:
        std::vector<uint8_t> &m_buffer;
    };

    class BinaryReader
    {
    public:
        BinaryReader(const uint8_t *data, size_t size, size_t startOffset = 0u) noexcept
            : m_data(data),
              m_size(size),
              m_offset(startOffset <= size ? startOffset : size),
              m_invalid(!data && size != 0u)
        {
            if (startOffset > size)
            {
                m_invalid = true;
            }
        }

        [[nodiscard]] size_t offset() const noexcept { return m_offset; }
        [[nodiscard]] size_t size() const noexcept { return m_size; }
        [[nodiscard]] size_t remaining() const noexcept { return m_invalid ? 0u : (m_size - m_offset); }
        [[nodiscard]] bool atEnd() const noexcept { return !m_invalid && m_offset == m_size; }
        [[nodiscard]] bool hasRemaining(size_t bytes) const noexcept { return !m_invalid && bytes <= (m_size - m_offset); }

        template <typename T>
        [[nodiscard]] bool readPod(T &out) noexcept
        {
            static_assert(std::is_trivially_copyable_v<T>, "BinaryReader::readPod requires trivially copyable type");
            if (!hasRemaining(sizeof(T)))
            {
                return false;
            }
            std::memcpy(&out, m_data + m_offset, sizeof(T));
            m_offset += sizeof(T);
            return true;
        }

        [[nodiscard]] bool readBool(bool &out) noexcept
        {
            uint8_t raw = 0u;
            if (!readU8(raw) || raw > 1u)
            {
                return false;
            }
            out = (raw != 0u);
            return true;
        }

        [[nodiscard]] bool readU8(uint8_t &out) noexcept { return readPod(out); }
        [[nodiscard]] bool readU16(uint16_t &out) noexcept { return readPod(out); }
        [[nodiscard]] bool readU32(uint32_t &out) noexcept { return readPod(out); }
        [[nodiscard]] bool readU64(uint64_t &out) noexcept { return readPod(out); }
        [[nodiscard]] bool readI32(int32_t &out) noexcept { return readPod(out); }
        [[nodiscard]] bool readI64(int64_t &out) noexcept { return readPod(out); }
        [[nodiscard]] bool readF32(float &out) noexcept { return readPod(out); }
        [[nodiscard]] bool readF64(double &out) noexcept { return readPod(out); }

        [[nodiscard]] bool readBytes(void *dst, size_t sizeBytes) noexcept
        {
            if (sizeBytes == 0u)
            {
                return !m_invalid;
            }
            if (!dst || !hasRemaining(sizeBytes))
            {
                return false;
            }
            std::memcpy(dst, m_data + m_offset, sizeBytes);
            m_offset += sizeBytes;
            return true;
        }

        [[nodiscard]] bool skip(size_t sizeBytes) noexcept
        {
            if (!hasRemaining(sizeBytes))
            {
                return false;
            }
            m_offset += sizeBytes;
            return true;
        }

        [[nodiscard]] bool readByteVector(std::vector<uint8_t> &out, size_t maxBytes = 64u * 1024u * 1024u)
        {
            uint32_t len = 0u;
            if (!readU32(len) || static_cast<size_t>(len) > maxBytes || !hasRemaining(len))
            {
                return false;
            }
            out.resize(len);
            if (len > 0u)
            {
                std::memcpy(out.data(), m_data + m_offset, len);
                m_offset += len;
            }
            return true;
        }

        [[nodiscard]] bool readString(std::string &out, size_t maxBytes = 1024u * 1024u)
        {
            uint32_t len = 0u;
            if (!readU32(len) || static_cast<size_t>(len) > maxBytes || !hasRemaining(len))
            {
                return false;
            }
            out.resize(len);
            if (len > 0u)
            {
                std::memcpy(out.data(), m_data + m_offset, len);
                m_offset += len;
            }
            return true;
        }

        template <typename T>
        [[nodiscard]] bool readPodVector(std::vector<T> &out, size_t maxCount = 16u * 1024u * 1024u)
        {
            static_assert(std::is_trivially_copyable_v<T>, "BinaryReader::readPodVector requires trivially copyable type");
            uint32_t count = 0u;
            if (!readU32(count) || static_cast<size_t>(count) > maxCount)
            {
                return false;
            }
            if (count > std::numeric_limits<size_t>::max() / sizeof(T))
            {
                return false;
            }
            const size_t totalBytes = static_cast<size_t>(count) * sizeof(T);
            if (!hasRemaining(totalBytes))
            {
                return false;
            }
            out.resize(count);
            if (totalBytes > 0u)
            {
                std::memcpy(out.data(), m_data + m_offset, totalBytes);
                m_offset += totalBytes;
            }
            return true;
        }

        template <typename Container, typename ReadElemFn>
        [[nodiscard]] bool readSequence(Container &out, ReadElemFn &&readElem, size_t maxCount = 65536u)
        {
            using ElemT = typename Container::value_type;
            uint32_t count = 0u;
            if (!readU32(count) || static_cast<size_t>(count) > maxCount)
            {
                return false;
            }
            out.clear();
            for (uint32_t i = 0u; i < count; ++i)
            {
                ElemT elem{};
                bool ok = false;
                if constexpr (std::is_invocable_r_v<bool, ReadElemFn &, BinaryReader &, ElemT &>)
                {
                    ok = readElem(*this, elem);
                }
                else
                {
                    ok = readElem(elem);
                }
                if (!ok)
                {
                    return false;
                }
                out.push_back(std::move(elem));
            }
            return true;
        }

        template <typename Container, typename ElemT, typename ReadElemFn>
        [[nodiscard]] bool readSequence(Container &out, size_t maxCount, ReadElemFn &&readElem)
        {
            uint32_t count = 0u;
            if (!readU32(count) || static_cast<size_t>(count) > maxCount)
            {
                return false;
            }
            out.clear();
            for (uint32_t i = 0u; i < count; ++i)
            {
                ElemT elem{};
                if (!readElem(*this, elem))
                {
                    return false;
                }
                out.push_back(std::move(elem));
            }
            return true;
        }

        template <typename Map, typename ReadPairFn>
        [[nodiscard]] bool readMap(Map &out, ReadPairFn &&readPair, size_t maxCount = 65536u)
        {
            using KeyT = typename Map::key_type;
            using ValT = typename Map::mapped_type;
            uint32_t count = 0u;
            if (!readU32(count) || static_cast<size_t>(count) > maxCount)
            {
                return false;
            }
            out.clear();
            for (uint32_t i = 0u; i < count; ++i)
            {
                KeyT key{};
                ValT val{};
                bool ok = false;
                if constexpr (std::is_invocable_r_v<bool, ReadPairFn &, BinaryReader &, KeyT &, ValT &>)
                {
                    ok = readPair(*this, key, val);
                }
                else
                {
                    ok = readPair(key, val);
                }
                if (!ok)
                {
                    return false;
                }
                out.emplace(std::move(key), std::move(val));
            }
            return true;
        }

        template <typename Map, typename KeyT, typename ValT, typename ReadKeyFn, typename ReadValFn>
        [[nodiscard]] bool readMap(Map &out, size_t maxCount, ReadKeyFn &&readKey, ReadValFn &&readVal)
        {
            uint32_t count = 0u;
            if (!readU32(count) || static_cast<size_t>(count) > maxCount)
            {
                return false;
            }
            out.clear();
            for (uint32_t i = 0u; i < count; ++i)
            {
                KeyT key{};
                ValT val{};
                if (!readKey(*this, key) || !readVal(*this, val))
                {
                    return false;
                }
                out.emplace(std::move(key), std::move(val));
            }
            return true;
        }

    private:
        const uint8_t *m_data = nullptr;
        size_t m_size = 0u;
        size_t m_offset = 0u;
        bool m_invalid = false;
    };

    [[nodiscard]] uint32_t crc32(const uint8_t *data, size_t size, uint32_t seed = 0u) noexcept;
    [[nodiscard]] uint64_t fnv1a64(const uint8_t *data, size_t size, uint64_t seed = 14695981039346656037ull) noexcept;

    [[nodiscard]] bool compressBlock(const uint8_t *src, size_t srcSize, std::vector<uint8_t> &dst);
    [[nodiscard]] bool decompressBlock(const uint8_t *src, size_t srcSize, uint8_t *dst, size_t uncompressedSize) noexcept;

    struct SaveStateHeader
    {
        char magic[8] = {'P', 'S', '2', 'R', 'S', 'T', 'A', 'T'};
        uint32_t formatVersion = kFormatVersion;
        uint32_t flags = 0u;
        char elfName[64]{};
        uint32_t elfEntryPoint = 0u;
        uint32_t reserved0 = 0u;
        char activeOverlay[64]{};
        uint64_t timestampUtc = 0u;
        uint64_t uncompressedSize = 0u;
        uint64_t compressedSize = 0u;
        uint64_t payloadHash64 = 0u;
        uint32_t chunkCount = 0u;
        uint32_t headerCrc32 = 0u;

        void setElfName(std::string_view name) noexcept;
        void setActiveOverlay(std::string_view overlay) noexcept;
        [[nodiscard]] std::string elfNameString() const;
        [[nodiscard]] std::string activeOverlayString() const;
    };

    struct ChunkEntry
    {
        uint32_t fourcc = 0u;
        uint32_t version = 1u;
        std::vector<uint8_t> data;
    };

    struct SaveStateContainer
    {
        SaveStateHeader header{};
        std::vector<ChunkEntry> chunks;

        [[nodiscard]] const ChunkEntry *findChunk(uint32_t fourcc) const noexcept;
        [[nodiscard]] ChunkEntry *findChunk(uint32_t fourcc) noexcept;
        void setChunk(uint32_t fourcc, uint32_t version, std::vector<uint8_t> data);
    };

    struct SaveStateThumbnail
    {
        uint32_t width = 0u;
        uint32_t height = 0u;
        std::vector<uint8_t> rgba; // width * height * 4 bytes (RGBA8)
    };

    struct SaveStateSlotInfo
    {
        bool exists = false;
        bool valid = false;
        uint32_t version = 0u;
        uint64_t timestampUtc = 0u;
        uint64_t fileSizeBytes = 0u;
        std::string elfName;
        std::string gameId;
        SaveStateThumbnail thumbnail; // populated if "THMB" chunk exists
        std::string activeOverlay;
    };

    [[nodiscard]] std::vector<uint8_t> encodeThumbnailChunk(const SaveStateThumbnail &thumb);
    [[nodiscard]] bool decodeThumbnailChunk(const uint8_t *data, size_t size, SaveStateThumbnail &out);
    [[nodiscard]] SaveStateSlotInfo inspectSaveStateFile(const std::filesystem::path &path, bool loadThumbnail = true);
    [[nodiscard]] SaveStateThumbnail downsampleRgbaThumbnail(const uint8_t *srcRgba,
                                                             int srcW,
                                                             int srcH,
                                                             int dstW = 240,
                                                             int dstH = 120);

    [[nodiscard]] bool writeSaveStateFile(const std::filesystem::path &path,
                                          const SaveStateContainer &container,
                                          std::string *errOut = nullptr);

    [[nodiscard]] bool readSaveStateFile(const std::filesystem::path &path,
                                         SaveStateContainer &out,
                                         std::string *errOut = nullptr);

    [[nodiscard]] bool readSaveStateHeaderOnly(const std::filesystem::path &path,
                                               SaveStateHeader &outHeader,
                                               std::string *errOut = nullptr);

    void saveKernelAndStubState(std::vector<uint8_t> &out);
    [[nodiscard]] bool loadKernelAndStubState(const uint8_t *data, size_t size, size_t &offset);
}
