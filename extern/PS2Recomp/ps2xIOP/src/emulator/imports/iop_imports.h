#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace ps2x::iop::detail
{
    class IopMemory;

    enum class IopImportLib : uint8_t
    {
        Unknown = 0,
        Sysmem,
        Cdvdman,
        Loadcore,
        Thbase,
        Thsemap,
        Thevent,
        Sifcmd,
        Intrman,
        Secrman,
        Modload,
        Ioman,
        Sifman,
        Vblank,
        Timrman,
        Dmacman,
        Stdio,
        Sysclib,
        Heaplib,
        Other,
    };

    struct IopImportCall
    {
        std::string library;
        uint16_t ordinal = 0;
        uint16_t version = 0;
    };

    struct IopFastImport
    {
        std::string_view library;
        uint16_t ordinal = 0;
        uint16_t version = 0;
        IopImportLib lib = IopImportLib::Unknown;
    };

    class IopImportRegistry
    {
    public:
        explicit IopImportRegistry(IopMemory &memory) noexcept;

        void reset();
        [[nodiscard]] std::optional<IopImportCall> decode(uint32_t pc) const;
        [[nodiscard]] bool decodeFast(uint32_t pc, uint32_t delayWord, IopFastImport &out) const;
        [[nodiscard]] bool registerExportTable(uint32_t address);
        [[nodiscard]] bool releaseExportTable(uint32_t address);
        [[nodiscard]] uint32_t findTable(std::string_view library, std::optional<uint16_t> version = std::nullopt) const;
        [[nodiscard]] uint32_t resolve(std::string_view library, uint16_t ordinal, std::optional<uint16_t> version = std::nullopt) const;
        [[nodiscard]] int32_t setRebootTimeLibraryHandlingMode(uint32_t address, uint32_t mode);
        void eraseRange(uint32_t base, uint32_t size);

        void saveState(std::vector<uint8_t> &out) const;
        [[nodiscard]] bool loadState(const uint8_t *data, size_t size, size_t &offset);

    private:
        static constexpr size_t kFastCacheSize = 2048u;

        struct FastCacheEntry
        {
            uint64_t codeGen = 0;
            uint64_t epoch = 0;
            uint32_t physPc = UINT32_MAX;
            uint32_t delayWord = 0;
            uint16_t ordinal = 0;
            uint16_t version = 0;
            IopImportLib lib = IopImportLib::Unknown;
            uint8_t nameLen = 0;
            char name[9]{};
        };

        struct ExportLibrary
        {
            uint32_t tableAddress = 0;
            uint16_t version = 0;
            std::string name;
            std::vector<uint32_t> functions;
        };

        [[nodiscard]] const ExportLibrary *findLibrary(std::string_view name, std::optional<uint16_t> version) const;

        IopMemory &m_memory;
        std::map<uint32_t, ExportLibrary> m_libraries;
        mutable std::array<FastCacheEntry, kFastCacheSize> m_fastCache{};
        uint64_t m_cacheEpoch = 1u;
    };
}
