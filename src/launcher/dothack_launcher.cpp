// Front program for the all-in-one Windows zip.
//
//   dothack-recomp.exe --prepare --infection=<disc.iso> [--data <dir>]
//       Unpacks a PAL disc image into <dir>\game\infection, without a window, printing
//       "progress <0-1> <text>" lines. --mutation=, --outbreak= and --quarantine= do the same
//       for the other games.
//       Without a disc it only checks that the games unpacked before are up to date.
//   dothack-recomp.exe --play=infection [--data <dir>] [options]
//       Starts that game from the unpacked files. Other options go to the game as they are.
//
// <dir> defaults to the RECOMPLAUNCHER_DATA environment variable. The four game programs don't
// need this one: they start by themselves exactly as described in docs/LAUNCHING_AND_CLI.md.

#include <windows.h>
#include <shellapi.h>

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

namespace fs = std::filesystem;

namespace
{
    struct Game
    {
        const char *id;
        const char *title;
        const char *palSerial;
        const char *usSerial;
        const char *bootElf;
        const wchar_t *exe;
    };

    constexpr Game kGames[] = {
        {"infection", ".hack//INFECTION", "SLES-52237", "SLUS-20267", "HACK.01E", L"dothack-infection-recomp.exe"},
        {"mutation", ".hack//MUTATION", "SLES-52467", "SLUS-20562", "HACK.02E", L"dothack-mutation-recomp.exe"},
        {"outbreak", ".hack//OUTBREAK", "SLES-52469", "SLUS-20563", "HACK.03E", L"dothack-outbreak-recomp.exe"},
        {"quarantine", ".hack//QUARANTINE", "SLES-52468", "SLUS-20564", "HACK.04E", L"dothack-quarantine-recomp.exe"},
    };

    // Raise when what is unpacked, or where it goes, changes.
    constexpr int kUnpackVersion = 1;
    constexpr const char *kMarkerName = "unpacked.txt";

    constexpr int kExitFailed = 1;
    constexpr int kExitNotSetUp = 20;

    constexpr uint32_t kSectorSize = 2048u;

    // The picked file is the problem, not the PC.
    struct WrongDisc : std::runtime_error
    {
        using std::runtime_error::runtime_error;
    };

    std::string toUtf8(const std::wstring &text)
    {
        if (text.empty())
            return {};
        const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
        std::string out(static_cast<size_t>(size), '\0');
        WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size, nullptr, nullptr);
        return out;
    }

    void say(const std::string &line)
    {
        std::fprintf(stdout, "%s\n", line.c_str());
        std::fflush(stdout);
    }

    void progress(double fraction, const std::string &text)
    {
        char number[16];
        std::snprintf(number, sizeof(number), "%.3f", std::clamp(fraction, 0.0, 1.0));
        say(std::string("progress ") + number + " " + text);
    }

    std::wstring getEnv(const wchar_t *name)
    {
        const DWORD size = GetEnvironmentVariableW(name, nullptr, 0);
        if (size == 0)
            return {};
        std::wstring value(size, L'\0');
        value.resize(GetEnvironmentVariableW(name, value.data(), size));
        return value;
    }

    fs::path programDir()
    {
        std::wstring buffer(32768, L'\0');
        buffer.resize(GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size())));
        return fs::path(buffer).parent_path();
    }

    // --- Disc image (ISO 9660, 2048-byte sectors) ---

    struct DiscFile
    {
        fs::path path;
        uint32_t sector = 0;
        uint32_t size = 0;
    };

    class DiscImage
    {
    public:
        explicit DiscImage(const fs::path &path) : m_in(path, std::ios::binary)
        {
            if (!m_in)
                throw WrongDisc("The disc image couldn't be opened.");
            m_in.seekg(0, std::ios::end);
            m_size = static_cast<uint64_t>(m_in.tellg());

            uint8_t header[kSectorSize];
            if (m_size < 17ull * kSectorSize)
                throw WrongDisc("This isn't a PlayStation 2 disc image (.iso).");
            read(16ull * kSectorSize, header, sizeof(header));
            if (header[0] != 1 || std::memcmp(header + 1, "CD001", 5) != 0)
                throw WrongDisc("This isn't a PlayStation 2 disc image (.iso).");
            listDirectory(le32(header + 156 + 2), le32(header + 156 + 10), {}, 0);
        }

        const std::vector<DiscFile> &files() const { return m_files; }

        const DiscFile *find(const std::string &name) const
        {
            for (const DiscFile &file : m_files)
            {
                if (file.path == fs::path(name))
                    return &file;
            }
            return nullptr;
        }

        void read(uint64_t offset, void *out, size_t size)
        {
            if (offset + size > m_size)
                throw WrongDisc("This disc image is incomplete: its end is missing.");
            m_in.seekg(static_cast<std::streamoff>(offset));
            m_in.read(static_cast<char *>(out), static_cast<std::streamsize>(size));
            if (!m_in)
                throw std::runtime_error("The disc image couldn't be read to its end.");
        }

    private:
        static uint32_t le32(const uint8_t *p)
        {
            return p[0] | (p[1] << 8) | (p[2] << 16) | (static_cast<uint32_t>(p[3]) << 24);
        }

        void listDirectory(uint32_t sector, uint32_t size, const fs::path &parent, int depth)
        {
            if (depth > 16 || size > 16u * 1024u * 1024u || !m_seenDirectories.insert(sector).second)
                throw WrongDisc("This disc image is damaged: its list of files can't be read.");

            std::vector<uint8_t> data(size);
            read(static_cast<uint64_t>(sector) * kSectorSize, data.data(), data.size());

            for (size_t pos = 0; pos < data.size();)
            {
                const size_t length = data[pos];
                if (length == 0)
                {
                    pos = (pos / kSectorSize + 1) * kSectorSize; // records never cross a sector
                    continue;
                }
                if (length < 34 || pos + length > data.size() || 33u + data[pos + 32] > length)
                    throw WrongDisc("This disc image is damaged: its list of files can't be read.");

                const uint8_t *record = data.data() + pos;
                pos += length;

                std::string name(reinterpret_cast<const char *>(record + 33), record[32]);
                if (name.size() == 1 && (name[0] == '\0' || name[0] == '\1'))
                    continue; // "." and ".."
                name = name.substr(0, name.find(';'));
                if (!name.empty() && name.back() == '.')
                    name.pop_back();
                const bool plain = !name.empty() && std::all_of(name.begin(), name.end(), [](unsigned char c)
                                                                { return c > 0x20 && c < 0x7F && !std::strchr("\\/:*?\"<>|", c); });
                if (!plain || name.back() == '.')
                    throw WrongDisc("This disc image is damaged: its list of files can't be read.");

                const DiscFile entry{parent / name, le32(record + 2), le32(record + 10)};
                if (record[25] & 0x02)
                    listDirectory(entry.sector, entry.size, entry.path, depth + 1);
                else
                    m_files.push_back(entry);
            }
        }

        std::ifstream m_in;
        uint64_t m_size = 0;
        std::vector<DiscFile> m_files;
        std::set<uint32_t> m_seenDirectories;
    };

    // The serial in SYSTEM.CNF ("BOOT2 = cdrom0:\SLES_522.37;1"), as "SLES-52237".
    std::string readSerial(DiscImage &disc)
    {
        const DiscFile *cnf = disc.find("SYSTEM.CNF");
        if (!cnf || cnf->size > 64u * 1024u)
            return {};
        std::string text(cnf->size, '\0');
        disc.read(static_cast<uint64_t>(cnf->sector) * kSectorSize, text.data(), text.size());

        const size_t boot = text.find("BOOT2");
        if (boot == std::string::npos)
            return {};
        const std::string line = text.substr(boot, text.find_first_of("\r\n", boot) - boot);
        const size_t start = line.find_last_of("\\/:");
        if (start == std::string::npos)
            return {};
        std::string serial;
        for (const char c : line.substr(start + 1, line.find(';', start) - start - 1))
        {
            if (c == '_')
                serial += '-';
            else if (c != '.' && c != ' ')
                serial += c;
        }
        return serial;
    }

    void checkDisc(DiscImage &disc, const Game &game)
    {
        const std::string serial = readSerial(disc);
        const std::string needed = std::string("the European (PAL) ") + game.title + ", " + game.palSerial + ".";
        if (serial.empty())
            throw WrongDisc("This isn't a PlayStation 2 game disc. Choose " + needed);
        if (serial != game.palSerial)
        {
            for (const Game &other : kGames)
            {
                if (serial == other.palSerial)
                    throw WrongDisc(std::string("This is ") + other.title + " (" + serial + "). Choose " + needed);
                if (serial == other.usSerial)
                    throw WrongDisc(std::string("This is the US version of ") + other.title + " (" + serial + "), which doesn't work here. Choose " + needed);
            }
            throw WrongDisc("This disc is " + serial + ", which doesn't work here. Choose " + needed);
        }
        if (!disc.find(game.bootElf))
            throw WrongDisc(std::string("This disc image has no ") + game.bootElf + ", which the game starts from. Make a new image of your disc.");
    }

    // --- Unpacking ---

    // Held by the system for as long as this run lives, so a cancelled run never leaves it behind.
    class SetupLock
    {
    public:
        explicit SetupLock(const fs::path &path)
            : m_handle(CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                   FILE_ATTRIBUTE_NORMAL | FILE_FLAG_DELETE_ON_CLOSE, nullptr))
        {
            if (m_handle == INVALID_HANDLE_VALUE)
            {
                throw std::runtime_error(GetLastError() == ERROR_SHARING_VIOLATION
                                             ? "Another setup of these games is still running. Wait for it to finish, then try again."
                                             : "The data folder can't be written to: " + toUtf8(path.parent_path().wstring()));
            }
        }
        ~SetupLock() { CloseHandle(m_handle); }
        SetupLock(const SetupLock &) = delete;
        SetupLock &operator=(const SetupLock &) = delete;

    private:
        HANDLE m_handle;
    };

    std::string markerText(const Game &game)
    {
        return std::string(game.palSerial) + " " + std::to_string(kUnpackVersion);
    }

    fs::path gameDir(const fs::path &dataDir, const Game &game)
    {
        return dataDir / "game" / game.id;
    }

    bool isUnpacked(const fs::path &dataDir, const Game &game)
    {
        const fs::path dir = gameDir(dataDir, game);
        std::ifstream marker(dir / kMarkerName);
        std::string line;
        std::error_code ec;
        return marker && std::getline(marker, line) && line == markerText(game) && fs::is_regular_file(dir / game.bootElf, ec);
    }

    void unpack(DiscImage &disc, const Game &game, const fs::path &dataDir)
    {
        const fs::path target = gameDir(dataDir, game);
        const fs::path partial = dataDir / "game" / (std::string(game.id) + ".partial");
        fs::remove_all(partial); // left by a run that was cancelled
        fs::remove_all(target);  // unpacked by another version, or damaged
        fs::create_directories(partial);

        uint64_t total = 0;
        for (const DiscFile &file : disc.files())
            total += file.size;
        if (fs::space(partial).available < total + 64ull * 1024 * 1024)
        {
            throw std::runtime_error("There isn't enough free space to unpack the disc: it needs " +
                                     std::to_string(total / (1024 * 1024) + 64) + " MB.");
        }

        const std::string text = std::string("Unpacking ") + game.title;
        std::vector<char> buffer(4u * 1024u * 1024u);
        uint64_t done = 0;
        int shown = -1;
        for (const DiscFile &file : disc.files())
        {
            const fs::path path = partial / file.path;
            fs::create_directories(path.parent_path());
            std::ofstream out(path, std::ios::binary | std::ios::trunc);
            for (uint32_t at = 0; at < file.size && out;)
            {
                const uint32_t part = std::min<uint32_t>(file.size - at, static_cast<uint32_t>(buffer.size()));
                disc.read(static_cast<uint64_t>(file.sector) * kSectorSize + at, buffer.data(), part);
                out.write(buffer.data(), part);
                at += part;
                done += part;
                const int percent = static_cast<int>(done * 100 / std::max<uint64_t>(total, 1));
                if (percent != shown)
                {
                    shown = percent;
                    progress(percent * 0.0099, text);
                }
            }
            out.close();
            if (!out)
                throw std::runtime_error("A file from the disc couldn't be written: " + toUtf8(path.wstring()));
        }

        // The marker goes in last, and the folder gets its real name only once it is complete.
        {
            std::ofstream marker(partial / kMarkerName, std::ios::trunc);
            marker << markerText(game) << "\n";
            marker.close();
            if (!marker)
                throw std::runtime_error("The unpacked files couldn't be finished.");
        }
        std::error_code ec;
        for (int attempt = 0; attempt < 20; ++attempt)
        {
            fs::rename(partial, target, ec);
            if (!ec)
                return;
            Sleep(250); // a virus scanner can still be reading the new files
        }
        throw std::runtime_error("The unpacked files are in use by another program. Try again.");
    }

    // Without a disc there is nothing to unpack: it only tells whether the games that were unpacked
    // before are still up to date, so a new release doesn't need the player's discs again.
    int checkUnpacked(const fs::path &dataDir)
    {
        bool found = false;
        for (const Game &game : kGames)
        {
            std::error_code ec;
            if (!fs::exists(gameDir(dataDir, game), ec))
                continue;
            found = true;
            if (!isUnpacked(dataDir, game))
            {
                say(std::string("The files of ") + game.title + " have to be unpacked again. Choose your disc image (.iso).");
                return kExitFailed;
            }
        }
        if (!found)
        {
            say("No game is unpacked yet. Pass --infection=, --mutation=, --outbreak= or --quarantine= with your .iso.");
            return kExitFailed;
        }
        progress(1.0, "Already unpacked");
        return 0;
    }

    int prepare(const fs::path &dataDir, const std::vector<std::pair<const Game *, fs::path>> &discs)
    {
        if (discs.empty())
            return checkUnpacked(dataDir);

        const Game *current = nullptr;
        bool unpackedNow = false;
        try
        {
            fs::create_directories(dataDir);
            const SetupLock lock(dataDir / "setup.lock");
            for (const auto &[game, path] : discs)
            {
                current = game;
                if (isUnpacked(dataDir, *game))
                    continue;
                progress(0.0, "Checking your disc image");
                DiscImage disc(path);
                checkDisc(disc, *game);
                unpack(disc, *game, dataDir);
                unpackedNow = true;
            }
        }
        catch (const WrongDisc &e)
        {
            say(std::string("wrong-input ") + current->id + " " + e.what());
            return kExitFailed;
        }
        catch (const fs::filesystem_error &e)
        {
            say("The game's files couldn't be unpacked into " + toUtf8(dataDir.wstring()) + " (error " +
                std::to_string(e.code().value()) + ").");
            return kExitFailed;
        }
        catch (const std::exception &e)
        {
            say(e.what());
            return kExitFailed;
        }
        progress(1.0, unpackedNow ? "Ready to play" : "Already unpacked");
        return 0;
    }

    // --- Starting a game ---

    // Quotes one argument the way CommandLineToArgvW and the C runtime read it back.
    std::wstring quote(const std::wstring &arg)
    {
        std::wstring out = L"\"";
        size_t slashes = 0;
        for (const wchar_t c : arg)
        {
            if (c == L'\\')
            {
                ++slashes;
                continue;
            }
            out.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
            slashes = 0;
            out += c;
        }
        out.append(slashes * 2, L'\\');
        return out + L"\"";
    }

    int play(const Game &game, const fs::path &dataDir, const std::vector<std::wstring> &gameArgs)
    {
        if (!isUnpacked(dataDir, game))
        {
            say(std::string("The files of ") + game.title + " aren't unpacked yet. Run --prepare --" + game.id + "=<disc.iso> first.");
            return kExitNotSetUp;
        }

        const fs::path exe = programDir() / game.exe;
        std::wstring commandLine = quote(exe.wstring()) + L" " + quote((gameDir(dataDir, game) / game.bootElf).wstring()) +
                                   L" " + quote(L"--mc0=" + (dataDir / "mc0").wstring());
        for (const std::wstring &arg : gameArgs)
            commandLine += L" " + quote(arg);

        // The game keeps its settings, save states, screenshots and cache there.
        SetEnvironmentVariableW(L"RECOMPLAUNCHER_DATA", dataDir.c_str());

        // Ending this program ends the game too.
        const HANDLE job = CreateJobObjectW(nullptr, nullptr);
        JOBOBJECT_EXTENDED_LIMIT_INFORMATION limits{};
        limits.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
        SetInformationJobObject(job, JobObjectExtendedLimitInformation, &limits, sizeof(limits));

        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESTDHANDLES;
        startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        startup.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
        startup.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        PROCESS_INFORMATION process{};
        if (!CreateProcessW(exe.c_str(), commandLine.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW | CREATE_SUSPENDED,
                            nullptr, dataDir.c_str(), &startup, &process))
        {
            say(toUtf8(exe.filename().wstring()) + " couldn't be started (error " + std::to_string(GetLastError()) + ").");
            return kExitFailed;
        }
        AssignProcessToJobObject(job, process.hProcess);
        AllowSetForegroundWindow(process.dwProcessId);
        ResumeThread(process.hThread);
        WaitForSingleObject(process.hProcess, INFINITE);

        DWORD exitCode = kExitFailed;
        GetExitCodeProcess(process.hProcess, &exitCode);
        CloseHandle(process.hThread);
        CloseHandle(process.hProcess);
        CloseHandle(job);
        return static_cast<int>(exitCode);
    }

    constexpr const wchar_t *kUsage =
        L"This program unpacks your PAL disc images and starts the games:\n\n"
        L"dothack-recomp.exe --prepare --infection=<disc.iso> --data <folder>\n"
        L"dothack-recomp.exe --play=infection --data <folder>\n\n"
        L"The games are infection, mutation, outbreak and quarantine.\n"
        L"docs\\LAUNCHING_AND_CLI.md has the rest.";
}

int WINAPI wWinMain(HINSTANCE, HINSTANCE, PWSTR, int)
{
    int argc = 0;
    wchar_t **argv = CommandLineToArgvW(GetCommandLineW(), &argc);

    bool doPrepare = false;
    const Game *playGame = nullptr;
    fs::path dataDir = getEnv(L"RECOMPLAUNCHER_DATA");
    std::vector<std::pair<const Game *, fs::path>> discs;
    std::vector<std::wstring> gameArgs;

    for (int i = 1; i < argc; ++i)
    {
        const std::wstring arg = argv[i];
        bool known = false;
        for (const Game &game : kGames)
        {
            const std::wstring id(game.id, game.id + std::strlen(game.id));
            const std::wstring prefix = L"--" + id + L"=";
            if (arg == L"--play=" + id)
            {
                playGame = &game;
                known = true;
            }
            else if (arg.starts_with(prefix) && arg.size() > prefix.size())
            {
                discs.emplace_back(&game, arg.substr(prefix.size()));
                known = true;
            }
        }
        if (known)
            continue;
        if (arg == L"--prepare")
            doPrepare = true;
        else if (arg == L"--data" && i + 1 < argc)
            dataDir = argv[++i];
        else if (arg.starts_with(L"--data="))
            dataDir = arg.substr(7);
        else
            gameArgs.push_back(arg);
    }
    LocalFree(argv);

    if (!doPrepare && !playGame)
    {
        MessageBoxW(nullptr, kUsage, L".hack//Recompilation", MB_OK | MB_ICONINFORMATION);
        return kExitFailed;
    }
    if (dataDir.empty())
    {
        say("No data folder was given. Pass --data <folder>.");
        return kExitFailed;
    }
    std::error_code ec;
    dataDir = fs::absolute(dataDir, ec).lexically_normal();
    return doPrepare ? prepare(dataDir, discs) : play(*playGame, dataDir, gameArgs);
}
