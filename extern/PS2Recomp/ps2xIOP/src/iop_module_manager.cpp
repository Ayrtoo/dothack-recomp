#include "iop_module_manager.h"

#include "ps2x/iop/ps2_path.h"

#include <algorithm>
#include <cstring>

namespace ps2x::iop::detail
{
    IopModuleManager::IopModuleManager()
    {
        // ROM modules that the no-BIOS HLE environment can legitimately provide. 
        // Entries with RPC services become routable only after load.
        constexpr std::string_view modules[] = {
            "sysmem",
            "loadcore",
            "intrman",
            "sifman",
            "sifcmd",
            "sifinit",
            "ioman",
            "iomanx",
            "modload",
            "stdio",
            "sysclib",
            "thbase",
            "thevent",
            "thsemap",
            "thmsgbx",
            "timrman",
            "vblank",
            "secrman",
            "sio2man",
            "xsio2man",
            "sio2d",
            "padman",
            "xpadman",
            "mcman",
            "xmcman",
            "mcserv",
            "libsd",
            "cdvdman",
            "cdvdfsv",
            "dev9",
            "usbd",
            "usbhdfsd",
            "udnl",
            "fileio",
            "poweroff",
            "netman",
            "ps2ip",
            "dbcman",
            "dbcm",
        };
        for (const std::string_view module : modules)
            m_builtinKeys.emplace(module);
    }

    void IopModuleManager::reset()
    {
        m_records.clear();
        m_hleIdsByKey.clear();
        m_loadedKeyReferences.clear();
        m_nextHleId = 0x40000000;
    }

    void IopModuleManager::setServiceModuleKeys(std::vector<std::string> keys)
    {
        m_serviceKeys.clear();
        for (std::string &key : keys)
        {
            const std::string normalized = ps2PathLeafKey(key);
            if (!normalized.empty())
                m_serviceKeys.emplace(normalized);
        }
    }

    ModuleLoadResult IopModuleManager::loadHle(std::string_view path)
    {
        ModuleLoadResult result{true, -1, -1};
        const std::string key = ps2PathLeafKey(path);
        if (key.empty() || (!m_builtinKeys.contains(key) && !m_serviceKeys.contains(key)))
            return result;

        const auto existing = m_hleIdsByKey.find(key);
        if (existing != m_hleIdsByKey.end())
        {
            Record &record = m_records[existing->second];
            ++record.references;
            addLoadedKey(key);
            result.moduleId = existing->second;
            result.startResult = 0;
            return result;
        }

        if (m_nextHleId <= 0)
            return result;
        const int32_t id = m_nextHleId++;
        m_records.emplace(id, Record{key, 1u, false});
        m_hleIdsByKey.emplace(key, id);
        addLoadedKey(key);
        result.moduleId = id;
        result.startResult = 0;
        return result;
    }

    void IopModuleManager::observePhysicalLoad(int32_t moduleId, std::string_view path)
    {
        if (moduleId <= 0)
            return;
        const std::string key = ps2PathLeafKey(path);
        if (key.empty())
            return;
        m_records[moduleId] = Record{key, 1u, true};
        addLoadedKey(key);
    }

    bool IopModuleManager::stopHle(int32_t moduleId, int32_t *result)
    {
        const auto found = m_records.find(moduleId);
        if (found == m_records.end() || found->second.physical)
            return false;

        Record &record = found->second;
        removeLoadedKey(record.key);
        if (record.references > 1u)
        {
            --record.references;
        }
        else
        {
            m_hleIdsByKey.erase(record.key);
            m_records.erase(found);
        }
        if (result)
            *result = 0;
        return true;
    }

    void IopModuleManager::observePhysicalStop(int32_t moduleId)
    {
        const auto found = m_records.find(moduleId);
        if (found == m_records.end() || !found->second.physical)
            return;
        removeLoadedKey(found->second.key);
        m_records.erase(found);
    }

    bool IopModuleManager::isLoaded(std::span<const std::string_view> aliases) const
    {
        if (aliases.empty())
            return true;
        return std::any_of(aliases.begin(), aliases.end(), [&](std::string_view alias)
                           {
                               const std::string key = ps2PathLeafKey(alias);
                               const auto found = m_loadedKeyReferences.find(key);
                               return found != m_loadedKeyReferences.end() && found->second != 0u; });
    }

    bool IopModuleManager::recognizes(std::string_view path) const
    {
        const std::string key = ps2PathLeafKey(path);
        return m_builtinKeys.contains(key) || m_serviceKeys.contains(key);
    }

    void IopModuleManager::addLoadedKey(std::string_view key)
    {
        ++m_loadedKeyReferences[std::string(key)];
    }

    void IopModuleManager::removeLoadedKey(std::string_view key)
    {
        const auto found = m_loadedKeyReferences.find(std::string(key));
        if (found == m_loadedKeyReferences.end())
            return;
        if (found->second > 1u)
            --found->second;
        else
            m_loadedKeyReferences.erase(found);
    }

    void IopModuleManager::saveState(std::vector<uint8_t> &out) const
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
        appendPod(m_nextHleId);

        const uint32_t recordCount = static_cast<uint32_t>(m_records.size());
        appendPod(recordCount);
        for (const auto &[id, rec] : m_records)
        {
            appendPod(id);
            appendString(rec.key);
            appendPod(rec.references);
            const uint8_t physical = rec.physical ? 1u : 0u;
            appendPod(physical);
        }

        const uint32_t hleCount = static_cast<uint32_t>(m_hleIdsByKey.size());
        appendPod(hleCount);
        for (const auto &[key, id] : m_hleIdsByKey)
        {
            appendString(key);
            appendPod(id);
        }

        const uint32_t refCount = static_cast<uint32_t>(m_loadedKeyReferences.size());
        appendPod(refCount);
        for (const auto &[key, refs] : m_loadedKeyReferences)
        {
            appendString(key);
            appendPod(refs);
        }
    }

    bool IopModuleManager::loadState(const uint8_t *data, size_t size, size_t &offset)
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
            if (!readPod(len) || len > 4096u || len > size - cursor)
                return false;
            s.assign(reinterpret_cast<const char *>(data + cursor), len);
            cursor += len;
            return true;
        };

        uint32_t version = 0u;
        int32_t nextHleId = 0x40000000;
        if (!readPod(version) || version != 1u || !readPod(nextHleId))
            return false;

        uint32_t recordCount = 0u;
        if (!readPod(recordCount) || recordCount > 16384u)
            return false;
        std::unordered_map<int32_t, Record> records;
        records.reserve(recordCount);
        for (uint32_t i = 0u; i < recordCount; ++i)
        {
            int32_t id = 0;
            Record rec{};
            uint8_t physical = 0u;
            if (!readPod(id) || !readString(rec.key) || !readPod(rec.references) || !readPod(physical))
                return false;
            rec.physical = (physical != 0u);
            records.emplace(id, std::move(rec));
        }

        uint32_t hleCount = 0u;
        if (!readPod(hleCount) || hleCount > 16384u)
            return false;
        std::unordered_map<std::string, int32_t> hleIdsByKey;
        hleIdsByKey.reserve(hleCount);
        for (uint32_t i = 0u; i < hleCount; ++i)
        {
            std::string key;
            int32_t id = 0;
            if (!readString(key) || !readPod(id))
                return false;
            hleIdsByKey.emplace(std::move(key), id);
        }

        uint32_t refCount = 0u;
        if (!readPod(refCount) || refCount > 16384u)
            return false;
        std::unordered_map<std::string, uint32_t> loadedKeyRefs;
        loadedKeyRefs.reserve(refCount);
        for (uint32_t i = 0u; i < refCount; ++i)
        {
            std::string key;
            uint32_t refs = 0u;
            if (!readString(key) || !readPod(refs))
                return false;
            loadedKeyRefs.emplace(std::move(key), refs);
        }

        m_nextHleId = nextHleId;
        m_records = std::move(records);
        m_hleIdsByKey = std::move(hleIdsByKey);
        m_loadedKeyReferences = std::move(loadedKeyRefs);
        offset = cursor;
        return true;
    }
}
