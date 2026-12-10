#include "Common.h"
#include "MemoryCard.h"
#include "runtime/ps2_save_state.h"

#include <chrono>
#include <string_view>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOGDI
#define NOGDI
#endif
#ifndef NOUSER
#define NOUSER
#endif
#include <windows.h>
#include <io.h>
#include <share.h>
#else
#include <unistd.h>
#endif

namespace ps2_stubs
{
    namespace
    {
        constexpr int32_t kMcCmdGetInfo = 0x01;
        constexpr int32_t kMcCmdOpen = 0x02;
        constexpr int32_t kMcCmdClose = 0x03;
        constexpr int32_t kMcCmdSeek = 0x04;
        constexpr int32_t kMcCmdRead = 0x05;
        constexpr int32_t kMcCmdWrite = 0x06;
        constexpr int32_t kMcCmdFlush = 0x0A;
        constexpr int32_t kMcCmdMkdir = 0x0B;
        constexpr int32_t kMcCmdChdir = 0x0C;
        constexpr int32_t kMcCmdGetDir = 0x0D;
        constexpr int32_t kMcCmdSetFileInfo = 0x0E;
        constexpr int32_t kMcCmdDelete = 0x0F;
        constexpr int32_t kMcCmdFormat = 0x10;
        constexpr int32_t kMcCmdUnformat = 0x11;
        constexpr int32_t kMcCmdGetEntSpace = 0x12;
        constexpr int32_t kMcCmdRename = 0x13;

        constexpr int32_t kMcResultSucceed = 0;
        constexpr int32_t kMcResultChangedCard = -1;
        constexpr int32_t kMcResultNoFormat = -2;
        constexpr int32_t kMcResultNoEntry = -4;
        constexpr int32_t kMcResultDeniedPermit = -5;
        constexpr int32_t kMcResultNotEmpty = -6;
        constexpr int32_t kMcResultUpLimitHandle = -7;

        constexpr int32_t kMcTypePs2 = 2;
        constexpr int32_t kMcFormatted = 1;
        constexpr int32_t kMcUnformatted = 0;
        constexpr int32_t kMcFreeClusters = 0x2000;
        constexpr size_t kMcMaxPathLen = 1024;
        constexpr size_t kMcMaxOpenFiles = 32;

        constexpr uint16_t kMcAttrReadable = 0x0001;
        constexpr uint16_t kMcAttrWriteable = 0x0002;
        constexpr uint16_t kMcAttrFile = 0x0010;
        constexpr uint16_t kMcAttrSubdir = 0x0020;
        constexpr uint16_t kMcAttrClosed = 0x0080;
        constexpr uint16_t kMcAttrExists = 0x8000;

        struct SceMcStDateTime
        {
            uint8_t Resv2 = 0;
            uint8_t Sec = 0;
            uint8_t Min = 0;
            uint8_t Hour = 0;
            uint8_t Day = 0;
            uint8_t Month = 0;
            uint16_t Year = 0;
        };

        struct SceMcTblGetDir
        {
            SceMcStDateTime _Create{};
            SceMcStDateTime _Modify{};
            uint32_t FileSizeByte = 0;
            uint16_t AttrFile = 0;
            uint16_t Reserve1 = 0;
            uint32_t Reserve2 = 0;
            uint32_t PdaAplNo = 0;
            char EntryName[32]{};
        };

        static_assert(sizeof(SceMcTblGetDir) == 64, "sceMcTblGetDir size mismatch");
        static_assert(offsetof(SceMcTblGetDir, EntryName) == 0x20u, "sceMcTblGetDir::EntryName offset mismatch");

        constexpr uint32_t kMcSetFileInfoNameFlag = 0x10u; // SCE_CST_NAME
        constexpr size_t kMcMaxRollingBackups = 5u;
        constexpr std::string_view kMcBackupDirName = ".backups";
        constexpr std::string_view kMcStagingSuffix = ".ps2tmp";

        struct McOpenFile
        {
            FILE *file = nullptr;
            int32_t port = 0;
            uint32_t openFlags = 0u;
            std::filesystem::path hostPath;
            std::filesystem::path stagingPath;
            bool stagedWrite = false;
            bool dirty = false;
        };

        struct McPortState
        {
            std::string currentDir = "/";
            bool formatted = true;
        };

        std::mutex g_mcStateMutex;
        int32_t g_mcNextFd = 1;
        int32_t g_mcLastCmd = 0;
        bool g_mcCommandPending = false;
        int32_t g_mcLastResult = 0;
        std::unordered_map<int32_t, McOpenFile> g_mcFiles;
        std::array<McPortState, 2> g_mcPorts{};
        int32_t g_cvMcFileCursor = 0;
        uint64_t g_mcLastBackupEpochMs = 0u;

        constexpr int32_t kCvMcSaveFileBytes = 0x838;
        constexpr int32_t kCvMcConfigFileBytes = 0x34;
        constexpr int32_t kCvMcIconInfoBytes = 0x3C4;
        constexpr int32_t kCvMcIconFileBytes = 0xB3F8;

        constexpr int32_t cvMcKilobytes(int32_t bytes)
        {
            return (bytes + 1023) / 1024;
        }

        constexpr int32_t kCvMcRequiredFreeKb =
            cvMcKilobytes(kCvMcSaveFileBytes) * 15 +
            cvMcKilobytes(kCvMcConfigFileBytes) +
            cvMcKilobytes(kCvMcIconInfoBytes) +
            cvMcKilobytes(kCvMcIconFileBytes) + 11;

        bool isValidMcPortSlot(int32_t port, int32_t slot)
        {
            return port >= 0 && port < static_cast<int32_t>(g_mcPorts.size()) && slot == 0;
        }

        std::filesystem::path getMcRootPath(int32_t port)
        {
            const PS2Runtime::IoPaths &paths = PS2Runtime::getIoPaths();
            std::filesystem::path root = paths.mcRoot;
            if (root.empty())
            {
                if (!paths.elfDirectory.empty())
                {
                    root = paths.elfDirectory / "mc0";
                }
                else
                {
                    std::error_code ec;
                    const std::filesystem::path cwd = std::filesystem::current_path(ec);
                    root = ec ? std::filesystem::path("mc0") : (cwd / "mc0");
                }
            }

            root = root.lexically_normal();
            if (port <= 0)
            {
                return root;
            }

            const std::filesystem::path parent = root.parent_path();
            const std::string leaf = root.filename().string();
            const std::string lowerLeaf = toLowerAscii(leaf);
            if (lowerLeaf == "mc0")
            {
                return (parent / "mc1").lexically_normal();
            }
            if (leaf.empty())
            {
                return (root / "mc1").lexically_normal();
            }

            return (parent / (leaf + "_slot" + std::to_string(port))).lexically_normal();
        }

        void ensureMcRootExists(int32_t port)
        {
            std::error_code ec;
            std::filesystem::create_directories(getMcRootPath(port), ec);
        }

        std::vector<std::string> splitMcPathComponents(const std::string &value)
        {
            std::vector<std::string> parts;
            std::string current;
            for (char c : value)
            {
                if (c == '/' || c == '\\')
                {
                    if (!current.empty())
                    {
                        parts.push_back(current);
                        current.clear();
                    }
                }
                else
                {
                    current.push_back(c);
                }
            }

            if (!current.empty())
            {
                parts.push_back(current);
            }

            return parts;
        }

        std::string joinMcPathComponents(const std::vector<std::string> &parts)
        {
            if (parts.empty())
            {
                return "/";
            }

            std::string joined = "/";
            for (size_t i = 0; i < parts.size(); ++i)
            {
                if (i != 0u)
                {
                    joined.push_back('/');
                }
                joined.append(parts[i]);
            }
            return joined;
        }

        std::string normalizeGuestMcPathLocked(int32_t port, std::string path)
        {
            std::replace(path.begin(), path.end(), '\\', '/');
            const std::string lower = toLowerAscii(path);
            if (lower.rfind("mc0:", 0) == 0 || lower.rfind("mc1:", 0) == 0)
            {
                path = path.substr(4);
            }

            const bool absolute = !path.empty() && path.front() == '/';
            std::vector<std::string> parts;
            if (!absolute && port >= 0 && port < static_cast<int32_t>(g_mcPorts.size()))
            {
                parts = splitMcPathComponents(g_mcPorts[static_cast<size_t>(port)].currentDir);
            }

            for (const std::string &part : splitMcPathComponents(path))
            {
                if (part.empty() || part == ".")
                {
                    continue;
                }

                if (part == "..")
                {
                    if (!parts.empty())
                    {
                        parts.pop_back();
                    }
                    continue;
                }

                parts.push_back(part);
            }

            return joinMcPathComponents(parts);
        }

        std::filesystem::path guestMcPathToHostPath(int32_t port, const std::string &guestPath)
        {
            std::filesystem::path resolved = getMcRootPath(port);
            if (guestPath.size() > 1u)
            {
                resolved /= std::filesystem::path(guestPath.substr(1));
            }
            return resolved.lexically_normal();
        }

        bool isHostPathStrictlyInsideMcRoot(int32_t port, const std::filesystem::path &candidate)
        {
            const std::filesystem::path root = getMcRootPath(port).lexically_normal();
            const std::filesystem::path normCandidate = candidate.lexically_normal();
            const std::filesystem::path rel = normCandidate.lexically_relative(root);
            if (rel.empty() || rel == ".")
            {
                return false;
            }
            for (const auto &part : rel)
            {
                if (part == "..")
                {
                    return false;
                }
            }
            return true;
        }

        bool resolveRenameTargetLocked(int32_t port,
                                       const std::filesystem::path &oldHostPath,
                                       const std::string &newNameOrPath,
                                       std::filesystem::path &outNewHostPath)
        {
            if (newNameOrPath.empty())
            {
                return false;
            }

            const std::filesystem::path normOld = oldHostPath.lexically_normal();
            if (!isHostPathStrictlyInsideMcRoot(port, normOld))
            {
                return false;
            }

            const bool hasSeparator =
                newNameOrPath.find('/') != std::string::npos ||
                newNameOrPath.find('\\') != std::string::npos;
            const std::string lower = toLowerAscii(newNameOrPath);
            const bool hasMcDevicePrefix =
                lower.rfind("mc0:", 0) == 0 || lower.rfind("mc1:", 0) == 0;

            if (!hasSeparator && !hasMcDevicePrefix)
            {
                if (newNameOrPath == "." || newNameOrPath == ".." ||
                    newNameOrPath.find(':') != std::string::npos)
                {
                    return false;
                }

                const std::filesystem::path candidate =
                    (normOld.parent_path() / newNameOrPath).lexically_normal();
                if (!isHostPathStrictlyInsideMcRoot(port, candidate))
                {
                    return false;
                }
                outNewHostPath = candidate;
                return true;
            }

            const std::string withoutDevice = hasMcDevicePrefix ? newNameOrPath.substr(4) : newNameOrPath;
            if (withoutDevice.find(':') != std::string::npos)
            {
                return false;
            }
            for (const std::string &part : splitMcPathComponents(withoutDevice))
            {
                if (part == "..")
                {
                    return false;
                }
            }

            const std::string normalizedGuest = normalizeGuestMcPathLocked(port, newNameOrPath);
            if (normalizedGuest == "/")
            {
                return false;
            }

            const std::filesystem::path candidate = guestMcPathToHostPath(port, normalizedGuest);
            if (!isHostPathStrictlyInsideMcRoot(port, candidate))
            {
                return false;
            }
            outNewHostPath = candidate;
            return true;
        }

        bool localtimeSafeMc(const std::time_t *value, std::tm *out)
        {
#ifdef _WIN32
            return localtime_s(out, value) == 0;
#else
            return localtime_r(value, out) != nullptr;
#endif
        }

        bool isHiddenMcInternalEntry(const std::string &name)
        {
            const std::string lower = toLowerAscii(name);
            if (lower == kMcBackupDirName)
            {
                return true;
            }
            if (lower.size() >= kMcStagingSuffix.size() &&
                lower.compare(lower.size() - kMcStagingSuffix.size(), kMcStagingSuffix.size(), kMcStagingSuffix) == 0)
            {
                return true;
            }
            return false;
        }

        bool hasHiddenMcComponent(const std::filesystem::path &relPath)
        {
            for (const auto &part : relPath)
            {
                if (isHiddenMcInternalEntry(part.string()))
                {
                    return true;
                }
            }
            return false;
        }

        FILE *fopenMcPath(const std::filesystem::path &path, const char *mode)
        {
#ifdef _WIN32
            std::wstring wmode;
            for (const char *p = mode; *p != '\0'; ++p)
            {
                wmode.push_back(static_cast<wchar_t>(static_cast<unsigned char>(*p)));
            }
            return _wfsopen(path.wstring().c_str(), wmode.c_str(), _SH_DENYNO);
#else
            return std::fopen(path.c_str(), mode);
#endif
        }

        bool flushFileToDisk(FILE *fp)
        {
            if (!fp)
            {
                return true;
            }
            if (std::fflush(fp) != 0)
            {
                return false;
            }
#ifdef _WIN32
            const int fd = _fileno(fp);
            if (fd >= 0)
            {
                (void)_commit(fd);
            }
#else
            const int fd = fileno(fp);
            if (fd >= 0)
            {
                (void)fsync(fd);
            }
#endif
            return true;
        }

        bool atomicReplaceFile(const std::filesystem::path &stagingPath,
                               const std::filesystem::path &targetPath)
        {
#ifdef _WIN32
            const std::wstring srcW = stagingPath.wstring();
            const std::wstring dstW = targetPath.wstring();
            return MoveFileExW(srcW.c_str(), dstW.c_str(),
                               MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
            std::error_code ec;
            std::filesystem::rename(stagingPath, targetPath, ec);
            return !ec;
#endif
        }

        std::string formatMcBackupTimestamp(uint64_t epochMs)
        {
            const std::time_t sec = static_cast<std::time_t>(epochMs / 1000ull);
            const uint32_t ms = static_cast<uint32_t>(epochMs % 1000ull);
            std::tm tm{};
            if (!localtimeSafeMc(&sec, &tm))
            {
                char fallback[32]{};
                std::snprintf(fallback, sizeof(fallback), "00000000_000000_%03u", ms);
                return std::string(fallback);
            }
            char buf[32]{};
            std::snprintf(buf, sizeof(buf), "%04d%02d%02d_%02d%02d%02d_%03u",
                          tm.tm_year + 1900,
                          tm.tm_mon + 1,
                          tm.tm_mday,
                          tm.tm_hour,
                          tm.tm_min,
                          tm.tm_sec,
                          ms);
            return std::string(buf);
        }

        bool isRollingBackupForFile(const std::string &entryName, const std::string &targetFilename)
        {
            // Expected exact format: <targetFilename>.<YYYYMMDD_HHMMSS_mmm>.bak
            constexpr size_t kTimestampLen = 19u;
            constexpr size_t kExtLen = 4u; // ".bak"
            if (entryName.size() != targetFilename.size() + 1u + kTimestampLen + kExtLen)
            {
                return false;
            }
            if (entryName.compare(0u, targetFilename.size(), targetFilename) != 0)
            {
                return false;
            }
            if (entryName[targetFilename.size()] != '.')
            {
                return false;
            }
            if (entryName.compare(entryName.size() - kExtLen, kExtLen, ".bak") != 0)
            {
                return false;
            }

            const size_t tsOff = targetFilename.size() + 1u;
            for (size_t i = 0u; i < kTimestampLen; ++i)
            {
                const char ch = entryName[tsOff + i];
                if (i == 8u || i == 15u)
                {
                    if (ch != '_')
                    {
                        return false;
                    }
                }
                else if (!std::isdigit(static_cast<unsigned char>(ch)))
                {
                    return false;
                }
            }
            return true;
        }

        void createRollingMcBackupLocked(int32_t port, const std::filesystem::path &targetPath)
        {
            std::error_code ec;
            if (!std::filesystem::exists(targetPath, ec) || ec ||
                !std::filesystem::is_regular_file(targetPath, ec) || ec)
            {
                return;
            }

            const uintmax_t existingSize = std::filesystem::file_size(targetPath, ec);
            if (ec || existingSize == 0u)
            {
                return;
            }

            const std::filesystem::path mcRoot = getMcRootPath(port).lexically_normal();
            const std::filesystem::path normTarget = targetPath.lexically_normal();
            const std::filesystem::path relPath = normTarget.lexically_relative(mcRoot);
            if (relPath.empty() || relPath == ".")
            {
                return;
            }
            for (const auto &part : relPath)
            {
                if (part == "..")
                {
                    return;
                }
            }

            const std::string filename = relPath.filename().string();
            if (filename.empty())
            {
                return;
            }

            const std::filesystem::path relParent = relPath.parent_path();
            std::filesystem::path backupDir = mcRoot / std::filesystem::path(kMcBackupDirName);
            if (!relParent.empty() && relParent != ".")
            {
                backupDir /= relParent;
            }
            backupDir = backupDir.lexically_normal();

            std::filesystem::create_directories(backupDir, ec);
            if (ec)
            {
                std::fprintf(stderr, "[MC] Warning: failed to create backup dir '%s': %s\n",
                             backupDir.string().c_str(), ec.message().c_str());
                return;
            }

            const auto nowDur = std::chrono::system_clock::now().time_since_epoch();
            uint64_t epochMs = static_cast<uint64_t>(
                std::chrono::duration_cast<std::chrono::milliseconds>(nowDur).count());
            if (epochMs <= g_mcLastBackupEpochMs)
            {
                epochMs = g_mcLastBackupEpochMs + 1ull;
            }

            std::filesystem::path backupPath;
            for (uint32_t attempt = 0u; attempt < 1000u; ++attempt)
            {
                const std::string backupName = filename + "." + formatMcBackupTimestamp(epochMs) + ".bak";
                backupPath = backupDir / backupName;
                std::error_code existsEc;
                if (!std::filesystem::exists(backupPath, existsEc) && !existsEc)
                {
                    break;
                }
                ++epochMs;
            }
            g_mcLastBackupEpochMs = epochMs;

            std::filesystem::copy_file(normTarget, backupPath,
                                       std::filesystem::copy_options::overwrite_existing, ec);
            if (ec)
            {
                std::fprintf(stderr, "[MC] Warning: failed to back up '%s' to '%s': %s\n",
                             normTarget.string().c_str(), backupPath.string().c_str(), ec.message().c_str());
                return;
            }

            // Prune older backups for this same filename, keeping at most kMcMaxRollingBackups newest.
            std::vector<std::pair<std::string, std::filesystem::path>> backups;
            std::error_code iterEc;
            for (const auto &entry : std::filesystem::directory_iterator(
                     backupDir, std::filesystem::directory_options::skip_permission_denied, iterEc))
            {
                if (iterEc)
                {
                    break;
                }
                std::error_code typeEc;
                if (!entry.is_regular_file(typeEc) || typeEc)
                {
                    continue;
                }
                const std::string entryName = entry.path().filename().string();
                if (isRollingBackupForFile(entryName, filename))
                {
                    backups.emplace_back(entryName, entry.path());
                }
            }

            if (backups.size() > kMcMaxRollingBackups)
            {
                std::sort(backups.begin(), backups.end(),
                          [](const auto &lhs, const auto &rhs)
                          { return lhs.first < rhs.first; });
                const size_t removeCount = backups.size() - kMcMaxRollingBackups;
                for (size_t i = 0u; i < removeCount; ++i)
                {
                    std::error_code rmEc;
                    std::filesystem::remove(backups[i].second, rmEc);
                    if (rmEc)
                    {
                        std::fprintf(stderr, "[MC] Warning: failed to prune old backup '%s': %s\n",
                                     backups[i].second.string().c_str(), rmEc.message().c_str());
                    }
                }
            }
        }

        int32_t renameHostEntryLocked(int32_t port,
                                      const std::filesystem::path &oldHostPath,
                                      const std::filesystem::path &newHostPath)
        {
            std::error_code ec;
            if (!std::filesystem::exists(oldHostPath, ec) || ec)
            {
                return kMcResultNoEntry;
            }
            if (!std::filesystem::exists(newHostPath.parent_path(), ec) || ec)
            {
                return kMcResultNoEntry;
            }

            const std::filesystem::path normOld = oldHostPath.lexically_normal();
            const std::filesystem::path normNew = newHostPath.lexically_normal();
            if (normOld == normNew)
            {
                return kMcResultSucceed;
            }

            const bool targetExists = std::filesystem::exists(normNew, ec) && !ec;
            ec.clear();
            if (targetExists)
            {
                const bool sameFile = std::filesystem::equivalent(normOld, normNew, ec) && !ec;
                ec.clear();
                if (!sameFile)
                {
                    if (std::filesystem::is_regular_file(normOld, ec) && !ec &&
                        std::filesystem::is_regular_file(normNew, ec) && !ec)
                    {
                        createRollingMcBackupLocked(port, normNew);
                        return atomicReplaceFile(normOld, normNew) ? kMcResultSucceed : kMcResultDeniedPermit;
                    }
                    else
                    {
                        return kMcResultDeniedPermit;
                    }
                }
            }

            std::filesystem::rename(normOld, normNew, ec);
            return ec ? kMcResultDeniedPermit : kMcResultSucceed;
        }

        std::time_t fileTimeToTimeTMc(std::filesystem::file_time_type value)
        {
            const auto systemTime = std::chrono::time_point_cast<std::chrono::system_clock::duration>(
                value - std::filesystem::file_time_type::clock::now() + std::chrono::system_clock::now());
            return std::chrono::system_clock::to_time_t(systemTime);
        }

        void writeMcCString(uint8_t *rdram, uint32_t addr, const std::string &value)
        {
            if (addr == 0u)
            {
                return;
            }

            uint8_t *dst = getMemPtr(rdram, addr);
            if (!dst)
            {
                return;
            }

            std::memcpy(dst, value.c_str(), value.size() + 1u);
        }

        void writeMcDateTime(SceMcStDateTime &out, std::time_t value)
        {
            std::tm tm{};
            if (!localtimeSafeMc(&value, &tm))
            {
                std::memset(&out, 0, sizeof(out));
                return;
            }

            out.Resv2 = 0;
            out.Sec = static_cast<uint8_t>(tm.tm_sec);
            out.Min = static_cast<uint8_t>(tm.tm_min);
            out.Hour = static_cast<uint8_t>(tm.tm_hour);
            out.Day = static_cast<uint8_t>(tm.tm_mday);
            out.Month = static_cast<uint8_t>(tm.tm_mon + 1);
            out.Year = static_cast<uint16_t>(tm.tm_year + 1900);
        }

        void fillMcDirTableEntry(SceMcTblGetDir &entry,
                                 const std::string &name,
                                 bool isDirectory,
                                 uint32_t sizeBytes,
                                 std::time_t modifiedTime)
        {
            std::memset(&entry, 0, sizeof(entry));
            writeMcDateTime(entry._Create, modifiedTime);
            writeMcDateTime(entry._Modify, modifiedTime);
            entry.FileSizeByte = isDirectory ? 0u : sizeBytes;
            entry.AttrFile = static_cast<uint16_t>(kMcAttrReadable |
                                                   kMcAttrWriteable |
                                                   (isDirectory ? kMcAttrSubdir : kMcAttrFile) |
                                                   kMcAttrClosed |
                                                   kMcAttrExists);
            std::strncpy(entry.EntryName, name.c_str(), sizeof(entry.EntryName) - 1u);
            entry.EntryName[sizeof(entry.EntryName) - 1u] = '\0';
        }

        bool wildcardMatch(const std::string &pattern, const std::string &value)
        {
            size_t patternPos = 0u;
            size_t valuePos = 0u;
            size_t starPos = std::string::npos;
            size_t matchPos = 0u;

            while (valuePos < value.size())
            {
                if (patternPos < pattern.size() &&
                    (pattern[patternPos] == '?' || pattern[patternPos] == value[valuePos]))
                {
                    ++patternPos;
                    ++valuePos;
                }
                else if (patternPos < pattern.size() && pattern[patternPos] == '*')
                {
                    starPos = patternPos++;
                    matchPos = valuePos;
                }
                else if (starPos != std::string::npos)
                {
                    patternPos = starPos + 1u;
                    valuePos = ++matchPos;
                }
                else
                {
                    return false;
                }
            }

            while (patternPos < pattern.size() && pattern[patternPos] == '*')
            {
                ++patternPos;
            }

            return patternPos == pattern.size();
        }

        void setMcCommandResultLocked(int32_t cmd, int32_t result)
        {
            g_mcLastCmd = cmd;
            g_mcLastResult = result;
            g_mcCommandPending = true;
        }

        void discardMcFileLocked(McOpenFile &openFile)
        {
            if (openFile.file)
            {
                std::fclose(openFile.file);
                openFile.file = nullptr;
            }
            if (openFile.stagedWrite && !openFile.stagingPath.empty())
            {
                std::error_code rmEc;
                std::filesystem::remove(openFile.stagingPath, rmEc);
                openFile.stagingPath.clear();
            }
            openFile.stagedWrite = false;
            openFile.dirty = false;
        }

        int32_t commitOrCloseMcFileLocked(McOpenFile &openFile)
        {
            if (!openFile.stagedWrite)
            {
                if (!openFile.file)
                {
                    return kMcResultSucceed;
                }
                const bool closed = (std::fclose(openFile.file) == 0);
                openFile.file = nullptr;
                return closed ? kMcResultSucceed : kMcResultDeniedPermit;
            }

            bool flushOk = true;
            bool closeOk = true;
            if (openFile.file)
            {
                flushOk = flushFileToDisk(openFile.file);
                closeOk = (std::fclose(openFile.file) == 0);
                openFile.file = nullptr;
            }

            if (!openFile.dirty)
            {
                std::error_code rmEc;
                std::filesystem::remove(openFile.stagingPath, rmEc);
                openFile.stagingPath.clear();
                openFile.stagedWrite = false;
                return (flushOk && closeOk) ? kMcResultSucceed : kMcResultDeniedPermit;
            }

            if (!flushOk || !closeOk)
            {
                std::error_code rmEc;
                std::filesystem::remove(openFile.stagingPath, rmEc);
                openFile.stagingPath.clear();
                openFile.stagedWrite = false;
                return kMcResultDeniedPermit;
            }

            // Rolling auto-backup of existing non-empty target (best-effort; never fails the save).
            createRollingMcBackupLocked(openFile.port, openFile.hostPath);

            // Atomically replace target with staging file.
            if (!atomicReplaceFile(openFile.stagingPath, openFile.hostPath))
            {
                std::fprintf(stderr, "[MC] Error: atomic replace failed for '%s'\n",
                             openFile.hostPath.string().c_str());
                std::error_code rmEc;
                std::filesystem::remove(openFile.stagingPath, rmEc);
                openFile.stagingPath.clear();
                openFile.stagedWrite = false;
                return kMcResultDeniedPermit;
            }

            openFile.stagingPath.clear();
            openFile.stagedWrite = false;
            openFile.dirty = false;
            return kMcResultSucceed;
        }

        void closeMcFilesLocked()
        {
            for (auto &[fd, openFile] : g_mcFiles)
            {
                (void)fd;
                discardMcFileLocked(openFile);
            }
            g_mcFiles.clear();
        }

        void closeMcFilesForPortLocked(int32_t port)
        {
            for (auto it = g_mcFiles.begin(); it != g_mcFiles.end();)
            {
                if (it->second.port == port)
                {
                    discardMcFileLocked(it->second);
                    it = g_mcFiles.erase(it);
                }
                else
                {
                    ++it;
                }
            }
        }

        std::filesystem::path makeStagingPathLocked(const std::filesystem::path &targetPath)
        {
            auto makeCandidate = [&](const std::string &suffix) -> std::filesystem::path
            {
                std::filesystem::path candidate = targetPath;
                candidate += suffix;
                return candidate;
            };

            auto inUse = [&](const std::filesystem::path &candidate) -> bool
            {
                for (const auto &[fd, openFile] : g_mcFiles)
                {
                    (void)fd;
                    if (openFile.stagedWrite && openFile.stagingPath == candidate)
                    {
                        return true;
                    }
                }
                return false;
            };

            std::filesystem::path primary = makeCandidate(std::string(kMcStagingSuffix));
            if (!inUse(primary))
            {
                return primary;
            }
            for (uint32_t seq = 1u; seq < 1024u; ++seq)
            {
                std::filesystem::path alt = makeCandidate("." + std::to_string(seq) + std::string(kMcStagingSuffix));
                if (!inUse(alt))
                {
                    return alt;
                }
            }
            return primary;
        }

        int32_t allocateMcFdLocked(McOpenFile &&openFile)
        {
            if (!openFile.file)
            {
                return kMcResultDeniedPermit;
            }
            if (g_mcFiles.size() >= kMcMaxOpenFiles)
            {
                return kMcResultUpLimitHandle;
            }

            for (int attempt = 0; attempt < 0x10000; ++attempt)
            {
                if (g_mcNextFd <= 0)
                {
                    g_mcNextFd = 1;
                }

                const int32_t fd = g_mcNextFd++;
                if (g_mcFiles.find(fd) != g_mcFiles.end())
                {
                    continue;
                }

                g_mcFiles.emplace(fd, std::move(openFile));
                return fd;
            }

            return kMcResultUpLimitHandle;
        }

        bool isWriteOpenFlags(uint32_t flags)
        {
            const uint32_t access = flags & PS2_FIO_O_RDWR;
            const bool write = (access == PS2_FIO_O_WRONLY) || (access == PS2_FIO_O_RDWR);
            const bool append = (flags & PS2_FIO_O_APPEND) != 0u;
            const bool create = (flags & PS2_FIO_O_CREAT) != 0u;
            const bool truncate = (flags & PS2_FIO_O_TRUNC) != 0u;
            return write || append || create || truncate;
        }

        FILE *openMcStagedWriteLocked(const std::filesystem::path &hostPath,
                                      uint32_t flags,
                                      std::filesystem::path &outStagingPath,
                                      bool &outInitialDirty)
        {
            const uint32_t access = flags & PS2_FIO_O_RDWR;
            const bool read = (access == PS2_FIO_O_RDONLY) || (access == PS2_FIO_O_RDWR);
            const bool append = (flags & PS2_FIO_O_APPEND) != 0u;
            const bool truncate = (flags & PS2_FIO_O_TRUNC) != 0u;

            std::error_code ec;
            const bool exists = std::filesystem::exists(hostPath, ec) && !ec;
            const std::filesystem::path stagingPath = makeStagingPathLocked(hostPath);

            const char *mode = "wb";
            bool initialDirty = true;
            if (exists && !truncate)
            {
                // Preserve existing bytes in the staging file so seeks, reads, appends,
                // and partial in-place updates see the exact pre-existing file contents.
                std::filesystem::copy_file(hostPath, stagingPath,
                                           std::filesystem::copy_options::overwrite_existing, ec);
                if (ec)
                {
                    std::error_code rmEc;
                    std::filesystem::remove(stagingPath, rmEc);
                    return nullptr;
                }
                if (append)
                {
                    mode = read ? "a+b" : "ab";
                }
                else
                {
                    mode = "r+b";
                }
                initialDirty = false;
            }
            else
            {
                mode = read ? "w+b" : "wb";
                initialDirty = true;
            }

            FILE *fp = fopenMcPath(stagingPath, mode);
            if (!fp)
            {
                std::error_code rmEc;
                std::filesystem::remove(stagingPath, rmEc);
                return nullptr;
            }

            outStagingPath = stagingPath;
            outInitialDirty = initialDirty;
            return fp;
        }
    }

    MemoryCardDebugSnapshot getMemoryCardDebugSnapshot()
    {
        MemoryCardDebugSnapshot snapshot{};
        std::lock_guard<std::mutex> lock(g_mcStateMutex);
        snapshot.nextFd = g_mcNextFd;
        snapshot.lastCmd = g_mcLastCmd;
        snapshot.lastResult = g_mcLastResult;
        snapshot.cvFileCursor = g_cvMcFileCursor;

        for (size_t i = 0; i < g_mcPorts.size(); ++i)
        {
            snapshot.ports[i].port = static_cast<int32_t>(i);
            snapshot.ports[i].currentDir = g_mcPorts[i].currentDir;
            snapshot.ports[i].formatted = g_mcPorts[i].formatted;
            snapshot.ports[i].rootPath = getMcRootPath(static_cast<int32_t>(i));
        }

        snapshot.openFiles.reserve(g_mcFiles.size());
        for (const auto &[fd, file] : g_mcFiles)
        {
            MemoryCardDebugOpenFile row{};
            row.fd = fd;
            row.port = file.port;
            row.hostPath = file.hostPath;
            snapshot.openFiles.push_back(std::move(row));
        }
        std::sort(snapshot.openFiles.begin(), snapshot.openFiles.end(), [](const MemoryCardDebugOpenFile &a, const MemoryCardDebugOpenFile &b)
                  { return a.fd < b.fd; });
        return snapshot;
    }

    void sceMcChangeThreadPriority(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void sceMcChdir(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));
        const uint32_t pathAddr = getRegU32(ctx, 6);
        const uint32_t currentDirAddr = getRegU32(ctx, 7);
        const std::string requestedDir =
            (pathAddr != 0u) ? readPs2CStringBounded(rdram, pathAddr, kMcMaxPathLen) : std::string{};

        std::string currentDir = "/";
        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                McPortState &state = g_mcPorts[static_cast<size_t>(port)];
                currentDir = state.currentDir;
                if (!state.formatted)
                {
                    result = kMcResultNoFormat;
                }
                else
                {
                    ensureMcRootExists(port);
                    const std::string resolvedDir =
                        requestedDir.empty() ? state.currentDir : normalizeGuestMcPathLocked(port, requestedDir);
                    const std::filesystem::path hostDir = guestMcPathToHostPath(port, resolvedDir);
                    std::error_code ec;
                    if (std::filesystem::exists(hostDir, ec) && !ec &&
                        std::filesystem::is_directory(hostDir, ec))
                    {
                        state.currentDir = resolvedDir;
                        currentDir = resolvedDir;
                        result = kMcResultSucceed;
                    }
                }
            }

            setMcCommandResultLocked(kMcCmdChdir, result);
        }

        RUNTIME_LOG("[MC] Chdir port=" << port << " '" << requestedDir
                                       << "' -> result=" << result << " cwd='" << currentDir << "'");
        writeMcCString(rdram, currentDirAddr, currentDir);
        setReturnS32(ctx, 0);
    }

    void sceMcClose(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t fd = static_cast<int32_t>(getRegU32(ctx, 4));
        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            auto it = g_mcFiles.find(fd);
            if (it != g_mcFiles.end())
            {
                result = commitOrCloseMcFileLocked(it->second);
                g_mcFiles.erase(it);
            }
            setMcCommandResultLocked(kMcCmdClose, result);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcDelete(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));
        const std::string path = readPs2CStringBounded(rdram, getRegU32(ctx, 6), kMcMaxPathLen);

        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                McPortState &state = g_mcPorts[static_cast<size_t>(port)];
                if (!state.formatted)
                {
                    result = kMcResultNoFormat;
                }
                else
                {
                    const std::string guestPath = normalizeGuestMcPathLocked(port, path);
                    if (guestPath != "/")
                    {
                        const std::filesystem::path hostPath = guestMcPathToHostPath(port, guestPath);
                        std::error_code ec;
                        if (std::filesystem::exists(hostPath, ec) && !ec)
                        {
                            if (std::filesystem::is_directory(hostPath, ec) &&
                                !std::filesystem::is_empty(hostPath, ec))
                            {
                                result = kMcResultNotEmpty;
                            }
                            else if (std::filesystem::remove(hostPath, ec) && !ec)
                            {
                                result = kMcResultSucceed;
                            }
                            else
                            {
                                result = kMcResultDeniedPermit;
                            }
                        }
                    }
                }
            }

            setMcCommandResultLocked(kMcCmdDelete, result);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcEnd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            closeMcFilesLocked();
            g_mcNextFd = 1;
            g_mcLastCmd = 0;
            g_mcLastResult = 0;
            g_mcCommandPending = false;
            for (McPortState &state : g_mcPorts)
            {
                state.currentDir = "/";
            }
        }

        // libmc teardown is just a local state reset in this immediate runtime model.
        setReturnS32(ctx, 0);
    }

    void sceMcFlush(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t fd = static_cast<int32_t>(getRegU32(ctx, 4));
        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            auto it = g_mcFiles.find(fd);
            if (it != g_mcFiles.end() && it->second.file)
            {
                result = flushFileToDisk(it->second.file) ? kMcResultSucceed : kMcResultDeniedPermit;
            }
            setMcCommandResultLocked(kMcCmdFlush, result);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcFormat(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));

        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                closeMcFilesForPortLocked(port);
                const std::filesystem::path root = getMcRootPath(port);
                std::error_code ec;
                std::filesystem::remove_all(root, ec);
                ec.clear();
                std::filesystem::create_directories(root, ec);
                if (!ec)
                {
                    McPortState &state = g_mcPorts[static_cast<size_t>(port)];
                    state.currentDir = "/";
                    state.formatted = true;
                    result = kMcResultSucceed;
                }
            }

            setMcCommandResultLocked(kMcCmdFormat, result);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcGetDir(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));
        const std::string rawPath = readPs2CStringBounded(rdram, getRegU32(ctx, 6), kMcMaxPathLen);
        const int32_t maxEntries = static_cast<int32_t>(getRegU32(ctx, 8));
        const uint32_t tableAddr = getRegU32(ctx, 9);

        std::vector<SceMcTblGetDir> entries;
        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                McPortState &state = g_mcPorts[static_cast<size_t>(port)];
                if (!state.formatted)
                {
                    result = kMcResultNoFormat;
                }
                else
                {
                    ensureMcRootExists(port);
                    const std::string guestQuery =
                        normalizeGuestMcPathLocked(port, rawPath.empty() ? "." : rawPath);
                    const bool hasWildcard =
                        guestQuery.find('*') != std::string::npos || guestQuery.find('?') != std::string::npos;

                    const std::filesystem::path queryRel =
                        (guestQuery.size() > 1u) ? std::filesystem::path(guestQuery.substr(1)) : std::filesystem::path{};

                    if (!hasHiddenMcComponent(queryRel))
                    {
                        std::filesystem::path parentRel;
                        std::string pattern;
                        if (hasWildcard)
                        {
                            parentRel = queryRel.parent_path();
                            pattern = queryRel.filename().string();
                        }
                        else
                        {
                            const std::filesystem::path queryHostPath = guestMcPathToHostPath(port, guestQuery);
                            std::error_code queryEc;
                            if (std::filesystem::exists(queryHostPath, queryEc) && !queryEc &&
                                std::filesystem::is_directory(queryHostPath, queryEc))
                            {
                                parentRel = queryRel;
                                pattern = "*";
                            }
                            else
                            {
                                parentRel = queryRel.parent_path();
                                pattern = queryRel.filename().string();
                            }
                        }

                        if (pattern.empty())
                        {
                            pattern = "*";
                        }

                        std::filesystem::path hostDir = getMcRootPath(port);
                        if (!parentRel.empty())
                        {
                            hostDir /= parentRel;
                        }
                        hostDir = hostDir.lexically_normal();

                        std::error_code ec;
                        if (std::filesystem::exists(hostDir, ec) && !ec &&
                            std::filesystem::is_directory(hostDir, ec))
                        {
                            const std::time_t now = std::time(nullptr);
                            auto appendSpecial = [&](const std::string &name)
                            {
                                if (!wildcardMatch(pattern, name))
                                {
                                    return;
                                }
                                SceMcTblGetDir entry{};
                                fillMcDirTableEntry(entry, name, true, 0u, now);
                                entries.push_back(entry);
                            };

                            appendSpecial(".");
                            appendSpecial("..");

                            std::vector<std::filesystem::directory_entry> dirEntries;
                            for (const auto &entry : std::filesystem::directory_iterator(
                                     hostDir, std::filesystem::directory_options::skip_permission_denied, ec))
                            {
                                if (ec)
                                {
                                    break;
                                }
                                dirEntries.push_back(entry);
                            }

                            std::sort(dirEntries.begin(), dirEntries.end(),
                                      [](const std::filesystem::directory_entry &lhs,
                                         const std::filesystem::directory_entry &rhs)
                                      {
                                          return toLowerAscii(lhs.path().filename().string()) <
                                                 toLowerAscii(rhs.path().filename().string());
                                      });

                            for (const auto &entry : dirEntries)
                            {
                                const std::string name = entry.path().filename().string();
                                if (isHiddenMcInternalEntry(name))
                                {
                                    continue;
                                }
                                if (!wildcardMatch(pattern, name))
                                {
                                    continue;
                                }

                                std::error_code entryEc;
                                const bool isDirectory = entry.is_directory(entryEc) && !entryEc;
                                const uint32_t sizeBytes =
                                    isDirectory ? 0u : static_cast<uint32_t>(entry.file_size(entryEc));
                                entryEc.clear();
                                const std::time_t modifiedTime = fileTimeToTimeTMc(entry.last_write_time(entryEc));
                                SceMcTblGetDir tableEntry{};
                                fillMcDirTableEntry(tableEntry,
                                                    name,
                                                    isDirectory,
                                                    sizeBytes,
                                                    entryEc ? now : modifiedTime);
                                entries.push_back(tableEntry);
                            }

                            const size_t entryCount =
                                std::min(entries.size(), maxEntries > 0 ? static_cast<size_t>(maxEntries) : 0u);
                            if (entryCount == 0u || tableAddr == 0u)
                            {
                                result = static_cast<int32_t>(entryCount);
                            }
                            else if (uint8_t *dst = getMemPtr(rdram, tableAddr))
                            {
                                std::memcpy(dst, entries.data(), entryCount * sizeof(SceMcTblGetDir));
                                result = static_cast<int32_t>(entryCount);
                            }
                            else
                            {
                                result = kMcResultDeniedPermit;
                            }
                        }
                    }
                }
            }

            setMcCommandResultLocked(kMcCmdGetDir, result);
        }
        RUNTIME_LOG("[MC] GetDir port=" << port << " '" << rawPath
                                        << "' maxent=" << maxEntries << " -> result=" << result);
        setReturnS32(ctx, 0);
    }

    void sceMcGetEntSpace(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            setMcCommandResultLocked(kMcCmdGetEntSpace, 1024);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcGetInfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));
        const uint32_t typePtr = getRegU32(ctx, 6);
        const uint32_t freePtr = getRegU32(ctx, 7);
        const uint32_t formatPtr = getRegU32(ctx, 8);

        int32_t cardType = 0;
        int32_t freeBlocks = 0;
        int32_t format = kMcUnformatted;
        int32_t result = kMcResultNoEntry;

        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                McPortState &state = g_mcPorts[static_cast<size_t>(port)];
                cardType = kMcTypePs2;
                freeBlocks = state.formatted ? kMcFreeClusters : 0;
                format = state.formatted ? kMcFormatted : kMcUnformatted;
                result = state.formatted ? kMcResultSucceed : kMcResultNoFormat;
            }

            setMcCommandResultLocked(kMcCmdGetInfo, result);
        }

        if (typePtr != 0u)
        {
            if (uint8_t *out = getMemPtr(rdram, typePtr))
            {
                std::memcpy(out, &cardType, sizeof(cardType));
            }
        }
        if (freePtr != 0u)
        {
            if (uint8_t *out = getMemPtr(rdram, freePtr))
            {
                std::memcpy(out, &freeBlocks, sizeof(freeBlocks));
            }
        }
        if (formatPtr != 0u)
        {
            if (uint8_t *out = getMemPtr(rdram, formatPtr))
            {
                std::memcpy(out, &format, sizeof(format));
            }
        }

        RUNTIME_LOG("[MC] GetInfo port=" << port << " type=" << cardType
                                         << " free=" << freeBlocks << " format=" << format
                                         << " result=" << result);
        setReturnS32(ctx, 0);
    }

    void sceMcGetSlotMax(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void sceMcInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            closeMcFilesLocked();
            g_mcNextFd = 1;
            g_mcLastCmd = 0;
            g_mcLastResult = 0;
            g_mcCommandPending = false;
            for (McPortState &state : g_mcPorts)
            {
                state.currentDir = "/";
                state.formatted = true;
            }
        }
        ensureMcRootExists(0);
        ensureMcRootExists(1);
        setReturnS32(ctx, 0);
    }

    void sceMcMkdir(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));
        const std::string path = readPs2CStringBounded(rdram, getRegU32(ctx, 6), kMcMaxPathLen);

        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                McPortState &state = g_mcPorts[static_cast<size_t>(port)];
                if (!state.formatted)
                {
                    result = kMcResultNoFormat;
                }
                else
                {
                    ensureMcRootExists(port);
                    const std::string guestPath = normalizeGuestMcPathLocked(port, path);
                    const std::filesystem::path hostPath = guestMcPathToHostPath(port, guestPath);
                    std::error_code ec;
                    if (std::filesystem::exists(hostPath, ec) && !ec)
                    {
                        result = std::filesystem::is_directory(hostPath, ec) ? kMcResultSucceed : kMcResultDeniedPermit;
                    }
                    else if (std::filesystem::create_directory(hostPath, ec) && !ec)
                    {
                        result = kMcResultSucceed;
                    }
                    else
                    {
                        result = std::filesystem::exists(hostPath.parent_path(), ec) && !ec
                                     ? kMcResultDeniedPermit
                                     : kMcResultNoEntry;
                    }
                }
            }

            setMcCommandResultLocked(kMcCmdMkdir, result);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcOpen(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));
        const std::string path = readPs2CStringBounded(rdram, getRegU32(ctx, 6), kMcMaxPathLen);
        const uint32_t flags = getRegU32(ctx, 7);

        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                McPortState &state = g_mcPorts[static_cast<size_t>(port)];
                if (!state.formatted)
                {
                    result = kMcResultNoFormat;
                }
                else
                {
                    const std::string guestPath = normalizeGuestMcPathLocked(port, path);
                    const std::filesystem::path hostPath = guestMcPathToHostPath(port, guestPath);
                    std::error_code ec;
                    const bool create = (flags & PS2_FIO_O_CREAT) != 0u;
                    const bool exists = std::filesystem::exists(hostPath, ec) && !ec;
                    if (guestPath == "/")
                    {
                        result = kMcResultDeniedPermit;
                    }
                    else if (exists && std::filesystem::is_directory(hostPath, ec))
                    {
                        result = kMcResultDeniedPermit;
                    }
                    else if (!exists && !create)
                    {
                        result = kMcResultNoEntry;
                    }
                    else if (!std::filesystem::exists(hostPath.parent_path(), ec) || ec)
                    {
                        result = kMcResultNoEntry;
                    }
                    else
                    {
                        const bool stagedWrite = isWriteOpenFlags(flags);
                        std::filesystem::path stagingPath;
                        bool initialDirty = false;
                        FILE *file = stagedWrite
                                         ? openMcStagedWriteLocked(hostPath, flags, stagingPath, initialDirty)
                                         : fopenMcPath(hostPath, "rb");
                        if (!file)
                        {
                            result = exists ? kMcResultDeniedPermit : kMcResultNoEntry;
                        }
                        else
                        {
                            McOpenFile entry{};
                            entry.file = file;
                            entry.port = port;
                            entry.openFlags = flags;
                            entry.hostPath = hostPath;
                            entry.stagingPath = stagingPath;
                            entry.stagedWrite = stagedWrite;
                            entry.dirty = initialDirty;
                            result = allocateMcFdLocked(std::move(entry));
                            if (result < 0)
                            {
                                std::fclose(file);
                                if (stagedWrite && !stagingPath.empty())
                                {
                                    std::error_code rmEc;
                                    std::filesystem::remove(stagingPath, rmEc);
                                }
                            }
                        }
                    }
                }
            }
            setMcCommandResultLocked(kMcCmdOpen, result);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcRead(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t fd = static_cast<int32_t>(getRegU32(ctx, 4));
        const uint32_t dstAddr = getRegU32(ctx, 5);
        const int32_t size = static_cast<int32_t>(getRegU32(ctx, 6));
        uint8_t *dst = (size > 0) ? getMemPtr(rdram, dstAddr) : nullptr;

        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            auto it = g_mcFiles.find(fd);
            if (size <= 0)
            {
                result = 0;
            }
            else if (it == g_mcFiles.end() || !it->second.file)
            {
                result = kMcResultNoEntry;
            }
            else if (!dst)
            {
                result = kMcResultDeniedPermit;
            }
            else
            {
                const size_t bytesRead = std::fread(dst, 1u, static_cast<size_t>(size), it->second.file);
                result = std::ferror(it->second.file) ? kMcResultDeniedPermit : static_cast<int32_t>(bytesRead);
                if (std::ferror(it->second.file))
                {
                    std::clearerr(it->second.file);
                }
            }

            setMcCommandResultLocked(kMcCmdRead, result);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcRename(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));
        const std::string oldPath = readPs2CStringBounded(rdram, getRegU32(ctx, 6), kMcMaxPathLen);
        const std::string newPath = readPs2CStringBounded(rdram, getRegU32(ctx, 7), kMcMaxPathLen);

        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                McPortState &state = g_mcPorts[static_cast<size_t>(port)];
                if (!state.formatted)
                {
                    result = kMcResultNoFormat;
                }
                else
                {
                    const std::string oldGuestPath = normalizeGuestMcPathLocked(port, oldPath);
                    const std::filesystem::path oldHostPath = guestMcPathToHostPath(port, oldGuestPath);
                    std::error_code ec;
                    if (oldGuestPath == "/")
                    {
                        result = kMcResultDeniedPermit;
                    }
                    else if (std::filesystem::exists(oldHostPath, ec) && !ec)
                    {
                        std::filesystem::path newHostPath;
                        if (!resolveRenameTargetLocked(port, oldHostPath, newPath, newHostPath))
                        {
                            result = kMcResultDeniedPermit;
                        }
                        else
                        {
                            result = renameHostEntryLocked(port, oldHostPath, newHostPath);
                        }
                    }
                }
            }

            setMcCommandResultLocked(kMcCmdRename, result);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcSeek(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t fd = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t offset = static_cast<int32_t>(getRegU32(ctx, 5));
        const int32_t origin = static_cast<int32_t>(getRegU32(ctx, 6));

        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            auto it = g_mcFiles.find(fd);
            if (it != g_mcFiles.end() && it->second.file)
            {
                int whence = SEEK_SET;
                if (origin == PS2_FIO_SEEK_CUR)
                {
                    whence = SEEK_CUR;
                }
                else if (origin == PS2_FIO_SEEK_END)
                {
                    whence = SEEK_END;
                }

                if (std::fseek(it->second.file, offset, whence) == 0)
                {
                    const long position = std::ftell(it->second.file);
                    result = (position >= 0) ? static_cast<int32_t>(position) : kMcResultDeniedPermit;
                }
                else
                {
                    result = kMcResultDeniedPermit;
                }
            }

            setMcCommandResultLocked(kMcCmdSeek, result);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcSetFileInfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));
        const std::string path = readPs2CStringBounded(rdram, getRegU32(ctx, 6), kMcMaxPathLen);
        const uint32_t infoPtr = getRegU32(ctx, 7);
        const uint32_t validFlags = getRegU32(ctx, 8);

        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                McPortState &state = g_mcPorts[static_cast<size_t>(port)];
                if (!state.formatted)
                {
                    result = kMcResultNoFormat;
                }
                else
                {
                    const std::filesystem::path hostPath =
                        guestMcPathToHostPath(port, normalizeGuestMcPathLocked(port, path));
                    std::error_code ec;
                    if (std::filesystem::exists(hostPath, ec) && !ec)
                    {
                        if ((validFlags & kMcSetFileInfoNameFlag) != 0u)
                        {
                            if (infoPtr == 0u)
                            {
                                result = kMcResultDeniedPermit;
                            }
                            else
                            {
                                const uint32_t entryNameAddr =
                                    infoPtr + static_cast<uint32_t>(offsetof(SceMcTblGetDir, EntryName));
                                const std::string newName =
                                    readPs2CStringBounded(rdram, entryNameAddr, sizeof(SceMcTblGetDir::EntryName));
                                std::filesystem::path newHostPath;
                                if (newName.find('/') != std::string::npos ||
                                    newName.find('\\') != std::string::npos ||
                                    newName.find(':') != std::string::npos ||
                                    !resolveRenameTargetLocked(port, hostPath, newName, newHostPath))
                                {
                                    result = kMcResultDeniedPermit;
                                }
                                else
                                {
                                    result = renameHostEntryLocked(port, hostPath, newHostPath);
                                }
                            }
                        }
                        else
                        {
                            result = kMcResultSucceed;
                        }
                    }
                }
            }

            setMcCommandResultLocked(kMcCmdSetFileInfo, result);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcSync(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t cmdPtr = getRegU32(ctx, 5);
        const uint32_t resultPtr = getRegU32(ctx, 6);
        int32_t cmd = 0;
        int32_t result = 0;
        bool hadPending = false;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            hadPending = g_mcCommandPending;
            g_mcCommandPending = false;
            cmd = g_mcLastCmd;
            result = g_mcLastResult;
        }

        // libmc semantics: -1 means no async operation was executing; games rely
        // on it to tell idle polling apart from command completion.
        if (!hadPending)
        {
            setReturnS32(ctx, -1);
            return;
        }

        RUNTIME_LOG("[MC] Sync cmd=" << cmd << " result=" << result);

        if (cmdPtr != 0u)
        {
            if (uint8_t *out = getMemPtr(rdram, cmdPtr))
            {
                std::memcpy(out, &cmd, sizeof(cmd));
            }
        }
        if (resultPtr != 0u)
        {
            if (uint8_t *out = getMemPtr(rdram, resultPtr))
            {
                std::memcpy(out, &result, sizeof(result));
            }
        }

        // 1 = command finished in this runtime's immediate model.
        setReturnS32(ctx, 1);
    }

    void sceMcUnformat(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t port = static_cast<int32_t>(getRegU32(ctx, 4));
        const int32_t slot = static_cast<int32_t>(getRegU32(ctx, 5));

        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            if (isValidMcPortSlot(port, slot))
            {
                closeMcFilesForPortLocked(port);
                const std::filesystem::path root = getMcRootPath(port);
                std::error_code ec;
                std::filesystem::remove_all(root, ec);
                ec.clear();
                std::filesystem::create_directories(root, ec);
                if (!ec)
                {
                    McPortState &state = g_mcPorts[static_cast<size_t>(port)];
                    state.currentDir = "/";
                    state.formatted = false;
                    result = kMcResultSucceed;
                }
            }

            setMcCommandResultLocked(kMcCmdUnformat, result);
        }
        setReturnS32(ctx, 0);
    }

    void sceMcWrite(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t fd = static_cast<int32_t>(getRegU32(ctx, 4));
        const uint32_t srcAddr = getRegU32(ctx, 5);
        const int32_t size = static_cast<int32_t>(getRegU32(ctx, 6));
        const uint8_t *src = (size > 0) ? getConstMemPtr(rdram, srcAddr) : nullptr;

        int32_t result = kMcResultNoEntry;
        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            auto it = g_mcFiles.find(fd);
            if (size <= 0)
            {
                result = 0;
            }
            else if (it == g_mcFiles.end() || !it->second.file)
            {
                result = kMcResultNoEntry;
            }
            else if (!src)
            {
                result = kMcResultDeniedPermit;
            }
            else
            {
                const size_t bytesWritten = std::fwrite(src, 1u, static_cast<size_t>(size), it->second.file);
                result = std::ferror(it->second.file) ? kMcResultDeniedPermit : static_cast<int32_t>(bytesWritten);
                if (!std::ferror(it->second.file))
                {
                    if (bytesWritten > 0u)
                    {
                        it->second.dirty = true;
                    }
                    std::fflush(it->second.file);
                }
                else
                {
                    std::clearerr(it->second.file);
                }
            }

            setMcCommandResultLocked(kMcCmdWrite, result);
        }
        setReturnS32(ctx, 0);
    }

    void mcCallMessageTypeSe(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcCheckReadStartConfigFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcCheckReadStartSaveFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcCheckWriteStartConfigFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcCheckWriteStartSaveFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcCreateConfigInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcCreateFileSelectWindow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcCreateIconInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcCreateSaveFileInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcDispFileName(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcDispFileNumber(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcDisplayFileSelectWindow(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcDisplaySelectFileInfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcDisplaySelectFileInfoMesCount(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcDispWindowCurSol(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcDispWindowFoundtion(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mceGetInfoApdx(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mceIntrReadFixAlign(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mceStorePwd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcGetConfigCapacitySize(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, kCvMcConfigFileBytes);
    }

    void mcGetFileSelectWindowCursol(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, g_cvMcFileCursor);
    }

    void mcGetFreeCapacitySize(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, kCvMcRequiredFreeKb);
    }

    void mcGetIconCapacitySize(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, kCvMcIconInfoBytes);
    }

    void mcGetIconFileCapacitySize(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, kCvMcIconFileBytes);
    }

    void mcGetPortSelectDirInfo(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcGetSaveFileCapacitySize(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, kCvMcSaveFileBytes);
    }

    void mcGetStringEnd(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const uint32_t strAddr = getRegU32(ctx, 4);
        const std::string value = readPs2CStringBounded(rdram, runtime, strAddr, 1024);
        setReturnU32(ctx, strAddr + static_cast<uint32_t>(value.size()));
    }

    void mcMoveFileSelectWindowCursor(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        const int32_t delta = static_cast<int32_t>(getRegU32(ctx, 5));
        g_cvMcFileCursor += delta;
        g_cvMcFileCursor = std::clamp(g_cvMcFileCursor, -1, 15);
        setReturnS32(ctx, 0);
    }

    void mcNewCreateConfigFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcNewCreateIcon(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcNewCreateSaveFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcReadIconData(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcReadStartConfigFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcReadStartSaveFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcSelectFileInfoInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_cvMcFileCursor = 0;
        setReturnS32(ctx, 1);
    }

    void mcSelectSaveFileCheck(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcSetFileSelectWindowCursol(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_cvMcFileCursor = static_cast<int32_t>(getRegU32(ctx, 5));
        g_cvMcFileCursor = std::clamp(g_cvMcFileCursor, -1, 15);
        setReturnS32(ctx, 0);
    }

    void mcSetFileSelectWindowCursolInit(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        g_cvMcFileCursor = 0;
        setReturnS32(ctx, 0);
    }

    void mcSetStringSaveFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcSetTyepWriteMode(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 0);
    }

    void mcWriteIconData(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcWriteStartConfigFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    void mcWriteStartSaveFile(uint8_t *rdram, R5900Context *ctx, PS2Runtime *runtime)
    {
        setReturnS32(ctx, 1);
    }

    bool hasOpenMcWriteFile()
    {
        std::lock_guard<std::mutex> lock(g_mcStateMutex);
        for (const auto &[fd, entry] : g_mcFiles)
        {
            (void)fd;
            if (entry.stagedWrite || (entry.openFlags & PS2_FIO_O_WRONLY) != 0u)
                return true;
        }
        return false;
    }

    void saveMemoryCardState(std::vector<uint8_t> &out)
    {
        ps2_savestate::BinaryWriter w(out);
        constexpr uint32_t kVersion = 2u;
        w.writePod(kVersion);

        std::lock_guard<std::mutex> lock(g_mcStateMutex);
        w.writePod(g_mcNextFd);
        w.writePod(g_mcLastCmd);
        w.writeBool(g_mcCommandPending);
        w.writePod(g_mcLastResult);
        w.writePod(g_cvMcFileCursor);

        for (const McPortState &port : g_mcPorts)
        {
            w.writeString(port.currentDir);
            w.writeBool(port.formatted);
        }

        w.writePod(static_cast<uint32_t>(g_mcFiles.size()));
        for (const auto &[fd, entry] : g_mcFiles)
        {
            w.writePod(fd);
            w.writePod(entry.port);
            w.writePod(entry.openFlags);
            w.writeString(entry.hostPath.generic_string());
            int64_t pos = 0;
            if (entry.file)
            {
                const long tellPos = std::ftell(entry.file);
                if (tellPos > 0)
                    pos = static_cast<int64_t>(tellPos);
            }
            w.writePod(pos);
            w.writeBool(entry.stagedWrite);
            w.writeBool(entry.dirty);
            w.writeString(entry.stagingPath.generic_string());
        }
    }

    bool loadMemoryCardState(const uint8_t *data, size_t size, size_t &offset)
    {
        ps2_savestate::BinaryReader r(data, size, offset);
        uint32_t version = 0u;
        int32_t nextFd = 1;
        int32_t lastCmd = 0;
        bool commandPending = false;
        int32_t lastResult = 0;
        int32_t cvCursor = 0;
        if (!r.readPod(version) || (version != 1u && version != 2u) ||
            !r.readPod(nextFd) || !r.readPod(lastCmd) ||
            !r.readBool(commandPending) || !r.readPod(lastResult) ||
            !r.readPod(cvCursor))
            return false;

        std::array<McPortState, 2> ports{};
        for (McPortState &port : ports)
        {
            if (!r.readString(port.currentDir, 1024u) || !r.readBool(port.formatted))
                return false;
        }

        uint32_t fileCount = 0u;
        if (!r.readPod(fileCount) || fileCount > kMcMaxOpenFiles)
            return false;

        struct SavedMcFile
        {
            int32_t fd = 0;
            int32_t port = 0;
            uint32_t openFlags = 0u;
            std::filesystem::path hostPath;
            std::filesystem::path stagingPath;
            bool stagedWrite = false;
            bool dirty = false;
            int64_t pos = 0;
        };
        std::vector<SavedMcFile> saved;
        saved.reserve(fileCount);
        for (uint32_t i = 0u; i < fileCount; ++i)
        {
            SavedMcFile sf{};
            std::string pathStr;
            if (!r.readPod(sf.fd) || !r.readPod(sf.port) || !r.readPod(sf.openFlags) ||
                !r.readString(pathStr, 4096u) || !r.readPod(sf.pos) || sf.pos < 0)
                return false;
            sf.hostPath = std::filesystem::path(pathStr);
            if (version >= 2u)
            {
                std::string stagingStr;
                if (!r.readBool(sf.stagedWrite) || !r.readBool(sf.dirty) ||
                    !r.readString(stagingStr, 4096u))
                    return false;
                if (!stagingStr.empty())
                    sf.stagingPath = std::filesystem::path(stagingStr);
            }
            saved.push_back(std::move(sf));
        }

        std::unordered_map<int32_t, McOpenFile> reopened;
        reopened.reserve(saved.size());
        auto cleanupReopened = [&]() {
            for (auto &[fd, f] : reopened)
            {
                (void)fd;
                if (f.file)
                    std::fclose(f.file);
            }
            reopened.clear();
        };

        for (const SavedMcFile &sf : saved)
        {
            const bool writable = sf.stagedWrite || ((sf.openFlags & PS2_FIO_O_WRONLY) != 0u);
            FILE *fp = nullptr;
            std::filesystem::path activeStagingPath = sf.stagingPath;
            if (sf.stagedWrite && !activeStagingPath.empty())
            {
                std::error_code ec;
                if (!std::filesystem::exists(activeStagingPath, ec) || ec)
                {
                    ec.clear();
                    if (std::filesystem::exists(sf.hostPath, ec) && !ec)
                    {
                        std::filesystem::copy_file(sf.hostPath, activeStagingPath,
                                                   std::filesystem::copy_options::overwrite_existing, ec);
                    }
                }
                fp = fopenMcPath(activeStagingPath, "r+b");
                if (!fp)
                {
                    fp = fopenMcPath(activeStagingPath, "w+b");
                }
            }
            else if (writable)
            {
                // NEVER truncate an existing memory card save file on load!
                fp = fopenMcPath(sf.hostPath, "r+b");
            }
            else
            {
                fp = fopenMcPath(sf.hostPath, "rb");
            }
            if (!fp)
            {
                cleanupReopened();
                return false;
            }
            if (sf.pos > 0 && sf.pos <= static_cast<int64_t>(std::numeric_limits<long>::max()))
            {
                if (std::fseek(fp, static_cast<long>(sf.pos), SEEK_SET) != 0)
                {
                    std::fclose(fp);
                    cleanupReopened();
                    return false;
                }
            }
            McOpenFile entry{};
            entry.file = fp;
            entry.port = sf.port;
            entry.openFlags = sf.openFlags;
            entry.hostPath = sf.hostPath;
            entry.stagingPath = activeStagingPath;
            entry.stagedWrite = sf.stagedWrite;
            entry.dirty = sf.dirty;
            reopened.emplace(sf.fd, std::move(entry));
        }

        {
            std::lock_guard<std::mutex> lock(g_mcStateMutex);
            for (auto &[fd, f] : g_mcFiles)
            {
                (void)fd;
                if (f.file)
                {
                    std::fclose(f.file);
                    f.file = nullptr;
                }
                if (f.stagedWrite && !f.stagingPath.empty())
                {
                    bool reused = false;
                    for (const auto &[newFd, newF] : reopened)
                    {
                        (void)newFd;
                        if (newF.stagedWrite && newF.stagingPath == f.stagingPath)
                        {
                            reused = true;
                            break;
                        }
                    }
                    if (!reused)
                    {
                        std::error_code rmEc;
                        std::filesystem::remove(f.stagingPath, rmEc);
                    }
                }
            }
            g_mcFiles = std::move(reopened);
            g_mcPorts = std::move(ports);
            g_mcNextFd = (nextFd > 0) ? nextFd : 1;
            g_mcLastCmd = lastCmd;
            g_mcCommandPending = commandPending;
            g_mcLastResult = lastResult;
            g_cvMcFileCursor = cvCursor;
        }

        offset = r.offset();
        return true;
    }
}
