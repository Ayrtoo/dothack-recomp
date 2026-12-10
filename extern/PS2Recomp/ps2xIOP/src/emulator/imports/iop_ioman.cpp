#include "iop_ioman.h"

#include "../core/iop_cpu.h"
#include "../core/iop_memory.h"
#include "../services/iop_rpc.h"
#include "ps2x/iop/iop_host.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <string>
#include <vector>

namespace ps2x::iop::detail
{
    namespace
    {
        bool startsWithCaseInsensitive(std::string_view text, std::string_view prefix)
        {
            if (text.size() < prefix.size())
                return false;
            for (size_t i = 0; i < prefix.size(); ++i)
            {
                if (std::tolower(static_cast<unsigned char>(text[i])) !=
                    std::tolower(static_cast<unsigned char>(prefix[i])))
                    return false;
            }
            return true;
        }

        std::string resolveIomanHostPath(IopHost &host, const std::string &guestPath)
        {
            if (guestPath.empty())
                return {};

            std::string translated = host.translateGuestPath(guestPath);
            if (!translated.empty())
                return translated;

            std::string rel = guestPath;
            const auto colon = rel.find(':');
            if (colon != std::string::npos)
                rel = rel.substr(colon + 1);
            const auto semi = rel.find(';');
            if (semi != std::string::npos)
                rel.resize(semi);
            for (char &c : rel)
            {
                if (c == '\\')
                    c = '/';
            }
            while (!rel.empty() && rel.front() == '/')
                rel.erase(rel.begin());

            const std::string cdRoot = host.hostPath(HostPathKind::CdRoot);
            if (!cdRoot.empty() && !rel.empty())
            {
                std::filesystem::path candidate = std::filesystem::path(cdRoot) / rel;
                std::error_code ec;
                if (std::filesystem::exists(candidate, ec))
                    return candidate.string();
            }
            return {};
        }
    }

    IopIoman::IopIoman(IopHost &host, IopMemory &memory) noexcept
        : m_host(host),
          m_memory(memory)
    {
    }

    IopIoman::~IopIoman()
    {
        reset();
    }

    void IopIoman::reset()
    {
        for (auto &entry : m_files)
        {
            if (entry.second.hostHandle != 0u)
                m_host.closeHostFile(entry.second.hostHandle);
        }
        m_files.clear();
        m_nextFd = 3;
        m_devices.clear();
    }

    bool IopIoman::dispatchImport(uint16_t ordinal, IopCpuState &cpu, IopGuestExecutor &executor)
    {
        constexpr size_t kMaxDevices = 16u;
        const uint32_t a0 = cpu.gpr[4];
        const uint32_t a1 = cpu.gpr[5];
        const uint32_t a2 = cpu.gpr[6];
        const uint32_t a3 = cpu.gpr[7];
        const auto setV0 = [&](uint32_t value)
        {
            cpu.gpr[2] = value;
        };

        switch (ordinal)
        {
        case 4: // open(const char *name, int mode)
        {
            const std::string guestPath = m_memory.readString(a0, 512u);
            const std::string hostPath = resolveIomanHostPath(m_host, guestPath);
            if (hostPath.empty())
            {
                setV0(0xFFFFFFFFu);
                return true;
            }
            const uint64_t handle = m_host.openHostFile(hostPath);
            if (handle == 0u)
            {
                setV0(0xFFFFFFFFu);
                return true;
            }
            uint64_t fileSize = 0u;
            (void)m_host.hostFileSize(handle, fileSize);
            const int32_t fd = m_nextFd++;
            m_files[fd] = OpenFile{handle, 0u, fileSize, a1, guestPath};
            setV0(static_cast<uint32_t>(fd));
            return true;
        }
        case 5: // close(int fd)
        {
            const int32_t fd = static_cast<int32_t>(a0);
            const auto it = m_files.find(fd);
            if (it == m_files.end())
            {
                setV0(0xFFFFFFFFu);
                return true;
            }
            if (it->second.hostHandle != 0u)
                m_host.closeHostFile(it->second.hostHandle);
            m_files.erase(it);
            setV0(0u);
            return true;
        }
        case 6: // read(int fd, void *ptr, int size)
        {
            const int32_t fd = static_cast<int32_t>(a0);
            const uint32_t dstAddr = a1;
            const int32_t reqSize = static_cast<int32_t>(a2);
            const auto it = m_files.find(fd);
            if (it == m_files.end() || reqSize < 0)
            {
                setV0(0xFFFFFFFFu);
                return true;
            }
            if (reqSize == 0)
            {
                setV0(0u);
                return true;
            }
            std::vector<uint8_t> tmp(static_cast<size_t>(reqSize));
            size_t bytesRead = 0u;
            if (!m_host.readHostFile(it->second.hostHandle, it->second.offset, tmp.data(), tmp.size(), bytesRead))
            {
                setV0(0xFFFFFFFFu);
                return true;
            }
            if (bytesRead > 0u)
            {
                if (!m_memory.writeRam(dstAddr, tmp.data(), bytesRead))
                {
                    setV0(0xFFFFFFFFu);
                    return true;
                }
                it->second.offset += bytesRead;
            }
            setV0(static_cast<uint32_t>(bytesRead));
            return true;
        }
        case 7: // write(int fd, const void *ptr, int size)
        {
            const int32_t fd = static_cast<int32_t>(a0);
            if (fd == 1 || fd == 2)
            {
                setV0(a2);
                return true;
            }
            setV0(0xFFFFFFFFu);
            return true;
        }
        case 8: // lseek(int fd, int pos, int whence)
        {
            const int32_t fd = static_cast<int32_t>(a0);
            const int64_t pos = static_cast<int32_t>(a1);
            const uint32_t whence = a2;
            const auto it = m_files.find(fd);
            if (it == m_files.end())
            {
                setV0(0xFFFFFFFFu);
                return true;
            }
            int64_t target = 0;
            if (whence == 0u)
                target = pos;
            else if (whence == 1u)
                target = static_cast<int64_t>(it->second.offset) + pos;
            else if (whence == 2u)
                target = static_cast<int64_t>(it->second.size) + pos;
            else
            {
                setV0(0xFFFFFFFFu);
                return true;
            }
            if (target < 0)
                target = 0;
            it->second.offset = static_cast<uint64_t>(target);
            setV0(static_cast<uint32_t>(it->second.offset));
            return true;
        }
        case 9: // ioctl
        {
            setV0(0u);
            return true;
        }
        case 20: // AddDrv
        {
            if (a0 == 0u || m_devices.size() >= kMaxDevices)
            {
                setV0(0xFFFFFFFFu);
                return true;
            }

            const uint32_t nameAddress = m_memory.read32(a0);
            const uint32_t operations = m_memory.read32(a0 + 16u);
            const std::string name = m_memory.readString(nameAddress, 64u);
            if (nameAddress == 0u || operations == 0u || name.empty())
            {
                setV0(0xFFFFFFFFu);
                return true;
            }

            m_devices.push_back({a0, cpu.gpr[28], name});
            const uint32_t init = m_memory.read32(operations);
            if (init != 0u)
            {
                const int32_t result = static_cast<int32_t>(
                    executor.executeGuestFunction(init, a0, 0u, 0u, 0u, cpu.gpr[28]));
                if (result < 0)
                {
                    m_devices.pop_back();
                    setV0(0xFFFFFFFFu);
                    return true;
                }
            }

            setV0(0u);
            return true;
        }
        case 21: // DelDrv
        {
            const std::string name = m_memory.readString(a0, 64u);
            const auto device = std::find_if(
                m_devices.begin(), m_devices.end(),
                [&](const Device &candidate)
                { return candidate.name == name; });
            if (device == m_devices.end())
            {
                setV0(0xFFFFFFFFu);
                return true;
            }

            const uint32_t operations = m_memory.read32(device->address + 16u);
            const uint32_t deinit = operations != 0u ? m_memory.read32(operations + 4u) : 0u;
            if (deinit != 0u)
                (void)executor.executeGuestFunction(deinit, device->address, 0u, 0u, 0u, device->gp);
            m_devices.erase(device);
            setV0(0u);
            return true;
        }
        case 29: // iomanx devctl
        case 31: // ioman v1.04 devctl(devname, cmd, arg, arglen, bufp, buflen)
        {
            const std::string devName = m_memory.readString(a0, 128u);
            const uint32_t cmd = a1;
            const uint32_t sp = cpu.gpr[29];
            const uint32_t bufp = m_memory.read32(sp + 0x10u);
            const uint32_t buflen = m_memory.read32(sp + 0x14u);
            (void)a2;
            (void)a3;

            if (startsWithCaseInsensitive(devName, "cdrom"))
            {
                switch (cmd)
                {
                case 0x4320u: // CDI_GETERROR -> SCECdErNO (0)
                    if (bufp != 0u && buflen >= 4u)
                        m_memory.write32(bufp, 0u);
                    setV0(0u);
                    return true;
                case 0x4325u: // CDI_DISK_READY -> SCECdComplete (2)
                    if (bufp != 0u && buflen >= 4u)
                        m_memory.write32(bufp, 2u);
                    setV0(0u);
                    return true;
                default:
                    if (bufp != 0u && buflen >= 4u)
                        m_memory.write32(bufp, 0u);
                    setV0(0u);
                    return true;
                }
            }
            setV0(0u);
            return true;
        }
        default:
            return false;
        }
    }

    void IopIoman::saveState(std::vector<uint8_t> &out) const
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
        appendPod(m_nextFd);

        const uint32_t devCount = static_cast<uint32_t>(m_devices.size());
        appendPod(devCount);
        for (const Device &d : m_devices)
        {
            appendPod(d.address);
            appendPod(d.gp);
            appendString(d.name);
        }

        const uint32_t fileCount = static_cast<uint32_t>(m_files.size());
        appendPod(fileCount);
        for (const auto &[fd, f] : m_files)
        {
            appendPod(fd);
            appendString(f.guestPath);
            appendPod(f.offset);
            appendPod(f.size);
            appendPod(f.openMode);
            const uint8_t hasHandle = (f.hostHandle != 0u) ? 1u : 0u;
            appendPod(hasHandle);
        }
    }

    bool IopIoman::loadState(const uint8_t *data, size_t size, size_t &offset)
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
        int32_t nextFd = 3;
        uint32_t devCount = 0u;
        if (!readPod(version) || version != 1u || !readPod(nextFd) || !readPod(devCount) || devCount > 256u)
            return false;

        std::vector<Device> devices;
        devices.reserve(devCount);
        for (uint32_t i = 0u; i < devCount; ++i)
        {
            Device d{};
            if (!readPod(d.address) || !readPod(d.gp) || !readString(d.name))
                return false;
            devices.push_back(std::move(d));
        }

        uint32_t fileCount = 0u;
        if (!readPod(fileCount) || fileCount > 4096u)
            return false;

        struct PendingFile
        {
            int32_t fd = 0;
            std::string guestPath;
            uint64_t offset = 0u;
            uint64_t size = 0u;
            uint32_t openMode = 0u;
            bool hadHandle = false;
        };
        std::vector<PendingFile> pending;
        pending.reserve(fileCount);
        for (uint32_t i = 0u; i < fileCount; ++i)
        {
            PendingFile pf{};
            uint8_t hasHandle = 0u;
            if (!readPod(pf.fd) || !readString(pf.guestPath) || !readPod(pf.offset) ||
                !readPod(pf.size) || !readPod(pf.openMode) || !readPod(hasHandle))
                return false;
            pf.hadHandle = (hasHandle != 0u);
            pending.push_back(std::move(pf));
        }

        std::unordered_map<int32_t, OpenFile> reopened;
        reopened.reserve(pending.size());
        auto cleanupReopened = [&]()
        {
            for (auto &entry : reopened)
            {
                if (entry.second.hostHandle != 0u)
                    m_host.closeHostFile(entry.second.hostHandle);
            }
            reopened.clear();
        };

        for (const PendingFile &pf : pending)
        {
            uint64_t handle = 0u;
            uint64_t fileSize = pf.size;
            if (pf.hadHandle && !pf.guestPath.empty())
            {
                const std::string hostPath = resolveIomanHostPath(m_host, pf.guestPath);
                if (hostPath.empty())
                {
                    cleanupReopened();
                    return false;
                }
                handle = m_host.openHostFile(hostPath);
                if (handle == 0u)
                {
                    cleanupReopened();
                    return false;
                }
                uint64_t curSize = 0u;
                if (m_host.hostFileSize(handle, curSize))
                    fileSize = curSize;
            }
            reopened[pf.fd] = OpenFile{handle, pf.offset, fileSize, pf.openMode, pf.guestPath};
        }

        for (auto &entry : m_files)
        {
            if (entry.second.hostHandle != 0u)
                m_host.closeHostFile(entry.second.hostHandle);
        }
        m_files = std::move(reopened);
        m_devices = std::move(devices);
        m_nextFd = nextFd;
        offset = cursor;
        return true;
    }
}
