#include "iop_imports.h"

#include "../core/iop_memory.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <utility>

namespace ps2x::iop::detail
{
    namespace
    {
        constexpr uint32_t kImportMagic = 0x41E00000u;
        constexpr uint32_t kExportMagic = 0x41C00000u;

        bool equalsIgnoreCase(std::string_view lhs, std::string_view rhs)
        {
            if (lhs.size() != rhs.size())
                return false;
            for (size_t i = 0; i < lhs.size(); ++i)
            {
                if (std::tolower(static_cast<unsigned char>(lhs[i])) !=
                    std::tolower(static_cast<unsigned char>(rhs[i])))
                    return false;
            }
            return true;
        }

        std::string trimLibraryName(const char *name)
        {
            size_t length = 0u;
            while (length < 8u && name[length] != '\0')
                ++length;
            return std::string(name, length);
        }

        IopImportLib classifyLibrary(std::string_view name) noexcept
        {
            if (equalsIgnoreCase(name, "sysmem")) return IopImportLib::Sysmem;
            if (equalsIgnoreCase(name, "cdvdman")) return IopImportLib::Cdvdman;
            if (equalsIgnoreCase(name, "loadcore")) return IopImportLib::Loadcore;
            if (equalsIgnoreCase(name, "thbase") || equalsIgnoreCase(name, "threadman")) return IopImportLib::Thbase;
            if (equalsIgnoreCase(name, "thsemap")) return IopImportLib::Thsemap;
            if (equalsIgnoreCase(name, "thevent")) return IopImportLib::Thevent;
            if (equalsIgnoreCase(name, "sifcmd")) return IopImportLib::Sifcmd;
            if (equalsIgnoreCase(name, "intrman")) return IopImportLib::Intrman;
            if (equalsIgnoreCase(name, "secrman")) return IopImportLib::Secrman;
            if (equalsIgnoreCase(name, "modload")) return IopImportLib::Modload;
            if (equalsIgnoreCase(name, "ioman")) return IopImportLib::Ioman;
            if (equalsIgnoreCase(name, "sifman")) return IopImportLib::Sifman;
            if (equalsIgnoreCase(name, "vblank")) return IopImportLib::Vblank;
            if (equalsIgnoreCase(name, "timrman")) return IopImportLib::Timrman;
            if (equalsIgnoreCase(name, "dmacman")) return IopImportLib::Dmacman;
            if (equalsIgnoreCase(name, "stdio")) return IopImportLib::Stdio;
            if (equalsIgnoreCase(name, "sysclib")) return IopImportLib::Sysclib;
            if (equalsIgnoreCase(name, "heaplib")) return IopImportLib::Heaplib;
            return IopImportLib::Other;
        }
    }

    IopImportRegistry::IopImportRegistry(IopMemory &memory) noexcept
        : m_memory(memory)
    {
    }

    void IopImportRegistry::reset()
    {
        m_libraries.clear();
        m_fastCache.fill(FastCacheEntry{});
        ++m_cacheEpoch;
    }

    bool IopImportRegistry::decodeFast(uint32_t pc, uint32_t delayWord, IopFastImport &out) const
    {
        const uint32_t physicalPc = IopMemory::physicalAddress(pc);
        const uint64_t codeGen = m_memory.codeGen();
        FastCacheEntry &slot = m_fastCache[(physicalPc >> 2u) & (kFastCacheSize - 1u)];
        if (slot.physPc == physicalPc &&
            slot.codeGen == codeGen &&
            slot.epoch == m_cacheEpoch &&
            slot.delayWord == delayWord)
        {
            out.library = std::string_view(slot.name, slot.nameLen);
            out.ordinal = slot.ordinal;
            out.version = slot.version;
            out.lib = slot.lib;
            return true;
        }

        const uint32_t searchBegin = physicalPc > 0x10000u ? physicalPc - 0x10000u : 0u;
        for (uint32_t candidate = physicalPc & ~3u; candidate >= searchBegin + 20u; candidate -= 4u)
        {
            const uint32_t table = candidate - 20u;
            if (m_memory.read32(table) != kImportMagic)
            {
                if (candidate == searchBegin + 20u)
                    break;
                continue;
            }

            char name[9]{};
            for (uint32_t i = 0; i < 8u; ++i)
                name[i] = static_cast<char>(m_memory.read8(table + 12u + i));
            const uint32_t stubs = table + 20u;
            if (physicalPc < stubs || ((physicalPc - stubs) & 7u) != 0u)
                continue;

            bool valid = false;
            for (uint32_t stub = stubs;
                 stub + 7u < IopMemory::RamSize && stub <= physicalPc;
                 stub += 8u)
            {
                const uint32_t first = m_memory.read32(stub);
                const uint32_t second = m_memory.read32(stub + 4u);
                if (first == 0u && second == 0u)
                    break;
                if (stub == physicalPc)
                {
                    valid = true;
                    break;
                }
            }
            if (valid)
            {
                m_memory.markCodeRange(table, physicalPc + 8u);
                uint8_t nameLen = 0u;
                while (nameLen < 8u && name[nameLen] != '\0')
                    ++nameLen;
                slot.codeGen = m_memory.codeGen();
                slot.epoch = m_cacheEpoch;
                slot.physPc = physicalPc;
                slot.delayWord = delayWord;
                slot.ordinal = static_cast<uint16_t>(delayWord & 0xFFFFu);
                slot.version = m_memory.read16(table + 8u);
                std::memcpy(slot.name, name, sizeof(slot.name));
                slot.name[nameLen] = '\0';
                slot.nameLen = nameLen;
                slot.lib = classifyLibrary(std::string_view(slot.name, slot.nameLen));

                out.library = std::string_view(slot.name, slot.nameLen);
                out.ordinal = slot.ordinal;
                out.version = slot.version;
                out.lib = slot.lib;
                return true;
            }
        }
        return false;
    }

    std::optional<IopImportCall> IopImportRegistry::decode(uint32_t pc) const
    {
        if (m_memory.read32(pc) != 0x03E00008u)
            return std::nullopt;
        const uint32_t delay = m_memory.read32(pc + 4u);
        if ((delay & 0xFFFF0000u) != 0x24000000u)
            return std::nullopt;

        IopFastImport fast;
        if (!decodeFast(pc, delay, fast))
            return std::nullopt;
        return IopImportCall{
            std::string(fast.library),
            fast.ordinal,
            fast.version,
        };
    }

    bool IopImportRegistry::registerExportTable(uint32_t address)
    {
        const uint32_t physical = IopMemory::physicalAddress(address);
        if (physical + 20u > IopMemory::RamSize ||
            m_memory.read32(physical) != kExportMagic)
            return false;

        char name[9]{};
        for (uint32_t i = 0; i < 8u; ++i)
            name[i] = static_cast<char>(m_memory.read8(physical + 12u + i));

        ExportLibrary library;
        library.tableAddress = physical;
        library.version = m_memory.read16(physical + 8u);
        library.name = trimLibraryName(name);
        for (uint32_t cursor = physical + 20u; cursor + 3u < IopMemory::RamSize; cursor += 4u)
        {
            const uint32_t function = m_memory.read32(cursor);
            if (function == 0u)
                break;
            library.functions.push_back(function);
            if (library.functions.size() > 1024u)
                return false;
        }
        m_libraries[physical] = std::move(library);
        return true;
    }

    bool IopImportRegistry::releaseExportTable(uint32_t address)
    {
        return m_libraries.erase(IopMemory::physicalAddress(address)) != 0u;
    }

    const IopImportRegistry::ExportLibrary *IopImportRegistry::findLibrary(std::string_view name, std::optional<uint16_t> version) const
    {
        const ExportLibrary *selected = nullptr;
        for (const auto &[address, library] : m_libraries)
        {
            (void)address;
            if (!equalsIgnoreCase(library.name, name) ||
                (version && (library.version >> 8u) != (*version >> 8u)))
                continue;
            // LOADCORE links by major version; a newer minor supersedes older exports.
            if (!selected || library.version > selected->version)
                selected = &library;
        }
        return selected;
    }

    uint32_t IopImportRegistry::findTable(std::string_view library, std::optional<uint16_t> version) const
    {
        const ExportLibrary *found = findLibrary(library, version);
        return found ? found->tableAddress : 0u;
    }

    uint32_t IopImportRegistry::resolve(std::string_view library, uint16_t ordinal, std::optional<uint16_t> version) const
    {
        const ExportLibrary *found = findLibrary(library, version);
        if (!found || ordinal >= found->functions.size())
            return 0u;
        return found->functions[ordinal];
    }

    int32_t IopImportRegistry::setRebootTimeLibraryHandlingMode(uint32_t address, uint32_t mode)
    {
        constexpr int32_t kLibraryNotFound = -213;
        constexpr int32_t kIllegalLibrary = -214;

        if (address == 0u)
            return kIllegalLibrary;
        const uint32_t physical = IopMemory::physicalAddress(address);
        if (physical + 12u > IopMemory::RamSize)
            return kLibraryNotFound;

        const bool registered = m_libraries.find(physical) != m_libraries.end();
        if (!registered && m_memory.read32(physical) != kExportMagic)
            return kLibraryNotFound;

        const uint16_t oldMode = m_memory.read16(physical + 10u);
        m_memory.write16(physical + 10u, static_cast<uint16_t>((oldMode & ~6u) | (mode & 6u)));
        return 0;
    }

    void IopImportRegistry::eraseRange(uint32_t base, uint32_t size)
    {
        for (auto library = m_libraries.begin(); library != m_libraries.end();)
        {
            if (library->first >= base && library->first < base + size)
                library = m_libraries.erase(library);
            else
                ++library;
        }
        ++m_cacheEpoch;
    }

    void IopImportRegistry::saveState(std::vector<uint8_t> &out) const
    {
        auto appendPod = [&](const auto &v)
        {
            const auto *p = reinterpret_cast<const uint8_t *>(&v);
            out.insert(out.end(), p, p + sizeof(v));
        };
        auto appendString = [&](const std::string &s)
        {
            const uint32_t len = static_cast<uint32_t>(s.size());
            appendPod(len);
            if (len != 0u)
                out.insert(out.end(), reinterpret_cast<const uint8_t *>(s.data()),
                           reinterpret_cast<const uint8_t *>(s.data()) + len);
        };

        constexpr uint32_t kVersion = 1u;
        appendPod(kVersion);
        const uint32_t libCount = static_cast<uint32_t>(m_libraries.size());
        appendPod(libCount);
        for (const auto &[addr, lib] : m_libraries)
        {
            appendPod(addr);
            appendPod(lib.tableAddress);
            appendPod(lib.version);
            appendString(lib.name);
            const uint32_t fnCount = static_cast<uint32_t>(lib.functions.size());
            appendPod(fnCount);
            for (uint32_t fn : lib.functions)
                appendPod(fn);
        }
    }

    bool IopImportRegistry::loadState(const uint8_t *data, size_t size, size_t &offset)
    {
        if (!data || offset > size)
            return false;

        size_t cursor = offset;
        auto readPod = [&](auto &v) -> bool
        {
            if (sizeof(v) > size - cursor)
                return false;
            std::memcpy(&v, data + cursor, sizeof(v));
            cursor += sizeof(v);
            return true;
        };
        auto readString = [&](std::string &s) -> bool
        {
            uint32_t len = 0u;
            if (!readPod(len) || len > 256u || len > size - cursor)
                return false;
            s.assign(reinterpret_cast<const char *>(data + cursor), len);
            cursor += len;
            return true;
        };

        uint32_t version = 0u;
        uint32_t libCount = 0u;
        if (!readPod(version) || version != 1u || !readPod(libCount) || libCount > 4096u)
            return false;

        std::map<uint32_t, ExportLibrary> libs;
        for (uint32_t i = 0u; i < libCount; ++i)
        {
            uint32_t keyAddr = 0u;
            ExportLibrary lib{};
            uint32_t fnCount = 0u;
            if (!readPod(keyAddr) || !readPod(lib.tableAddress) || !readPod(lib.version) ||
                !readString(lib.name) || !readPod(fnCount) || fnCount > 4096u)
                return false;
            lib.functions.resize(fnCount);
            for (uint32_t j = 0u; j < fnCount; ++j)
            {
                if (!readPod(lib.functions[j]))
                    return false;
            }
            libs.emplace(keyAddr, std::move(lib));
        }

        m_libraries = std::move(libs);
        m_fastCache.fill(FastCacheEntry{});
        ++m_cacheEpoch;
        offset = cursor;
        return true;
    }
}
