#include "MiniTest.h"
#include "games_database.h"
#include "ps2_runtime.h"
#include "ps2_syscalls.h"
#include "ps2_stubs.h"
#include "runtime/ee_scheduler.h"
#include "runtime/ps2_save_state.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <string>
#include <utility>
#include <vector>
#include <cstring>
#include <chrono>

using namespace ps2_syscalls;

namespace
{
    // Guest memory address ranges for test data
    constexpr uint32_t GUEST_STRING_AREA_START = 0x1000;
    constexpr uint32_t GUEST_BUFFER_AREA_START = 0x2000;
    constexpr uint32_t GUEST_STACK_AREA_START = 0x6000;
    constexpr uint32_t GUEST_MC_SYNC_CMD_ADDR = GUEST_BUFFER_AREA_START + 0x1C00;
    constexpr uint32_t GUEST_MC_SYNC_RESULT_ADDR = GUEST_BUFFER_AREA_START + 0x1C04;
    constexpr uint32_t GUEST_MC_TABLE_ADDR = GUEST_BUFFER_AREA_START + 0x2000;
    
    // Common file I/O flag combinations
    constexpr uint32_t PS2_FIO_WRITE_CREATE_TRUNC = 
        PS2_FIO_O_WRONLY | PS2_FIO_O_CREAT | PS2_FIO_O_TRUNC;

    struct SceMcStDateTime
    {
        uint8_t resv2;
        uint8_t sec;
        uint8_t min;
        uint8_t hour;
        uint8_t day;
        uint8_t month;
        uint16_t year;
    };

    struct SceMcTblGetDir
    {
        SceMcStDateTime create;
        SceMcStDateTime modify;
        uint32_t fileSizeByte;
        uint16_t attrFile;
        uint16_t reserve1;
        uint32_t reserve2;
        uint32_t pdaAplNo;
        char entryName[32];
    };

    static_assert(sizeof(SceMcTblGetDir) == 64, "sceMcTblGetDir size mismatch");

    struct GuestIoStat
    {
        uint32_t mode;
        uint32_t attr;
        uint32_t size;
        uint8_t ctime[8];
        uint8_t atime[8];
        uint8_t mtime[8];
        uint32_t hisize;
    };

    static_assert(sizeof(GuestIoStat) == 40u);

    void setRegU32(R5900Context &ctx, int reg, uint32_t value)
    {
        ctx.r[reg] = _mm_set_epi64x(0, static_cast<int64_t>(value));
    }

    int32_t getRegS32(const R5900Context *ctx, int reg)
    {
        return static_cast<int32_t>(::getRegU32(ctx, reg));
    }

    void writeGuestString(uint8_t *rdram, uint32_t addr, const std::string &value)
    {
        std::memcpy(rdram + addr, value.c_str(), value.size() + 1);
    }

    void writeGuestU32(uint8_t *rdram, uint32_t addr, uint32_t value)
    {
        std::memcpy(rdram + addr, &value, sizeof(value));
    }

    int32_t readGuestS32(const uint8_t *rdram, uint32_t addr)
    {
        int32_t value = 0;
        std::memcpy(&value, rdram + addr, sizeof(value));
        return value;
    }

    uint32_t readGuestU32(const uint8_t *rdram, uint32_t addr)
    {
        uint32_t value = 0;
        std::memcpy(&value, rdram + addr, sizeof(value));
        return value;
    }

    void clearContext(R5900Context &ctx)
    {
        std::memset(&ctx, 0, sizeof(ctx));
    }

    int32_t syncMc(std::vector<uint8_t> &rdram, int32_t *cmdOut = nullptr)
    {
        R5900Context syncCtx{};
        setRegU32(syncCtx, 4, 0u);
        setRegU32(syncCtx, 5, GUEST_MC_SYNC_CMD_ADDR);
        setRegU32(syncCtx, 6, GUEST_MC_SYNC_RESULT_ADDR);
        ps2_stubs::sceMcSync(rdram.data(), &syncCtx, nullptr);

        if (cmdOut)
        {
            *cmdOut = readGuestS32(rdram.data(), GUEST_MC_SYNC_CMD_ADDR);
        }
        return readGuestS32(rdram.data(), GUEST_MC_SYNC_RESULT_ADDR);
    }

    struct TempPaths
    {
        std::filesystem::path base;
        std::filesystem::path mcRoot;
        std::filesystem::path cdRoot;

        ~TempPaths()
        {
            std::error_code ec;
            std::filesystem::remove_all(base, ec);
        }
    };

    TempPaths makeTempPaths()
    {
        TempPaths paths;
        const auto now = std::chrono::steady_clock::now().time_since_epoch().count();
        paths.base = std::filesystem::temp_directory_path()
                   / ("ps2recomp-mc0-" + std::to_string(now));
        paths.mcRoot = paths.base / "mcroot";
        paths.cdRoot = paths.base / "cdroot";
        std::filesystem::create_directories(paths.mcRoot);
        std::filesystem::create_directories(paths.cdRoot);
        return paths;
    }

    struct TestContext
    {
        TempPaths paths;
        std::vector<uint8_t> rdram;
        R5900Context ctx;
        PS2Runtime runtime;

        TestContext() : paths(makeTempPaths()), rdram(PS2_RAM_SIZE, 0)
        {
            PS2Runtime::IoPaths ioPaths;
            ioPaths.elfDirectory = paths.cdRoot;
            ioPaths.hostRoot = paths.cdRoot;
            ioPaths.cdRoot = paths.cdRoot;
            ioPaths.mcRoot = paths.mcRoot;
            PS2Runtime::setIoPaths(ioPaths);
        }
    };

    struct ScopedEnvVar
    {
        std::string name;
        bool hadOriginal = false;
        std::string originalValue;

        explicit ScopedEnvVar(const char *envName) : name(envName)
        {
            if (const char *cur = std::getenv(envName))
            {
                hadOriginal = true;
                originalValue = cur;
            }
        }

        void set(const std::string &value) const
        {
#if defined(_WIN32)
            _putenv_s(name.c_str(), value.c_str());
#else
            setenv(name.c_str(), value.c_str(), 1);
#endif
        }

        void unset() const
        {
#if defined(_WIN32)
            _putenv_s(name.c_str(), "");
#else
            unsetenv(name.c_str());
#endif
        }

        ~ScopedEnvVar()
        {
            if (hadOriginal)
            {
                set(originalValue);
            }
            else
            {
                unset();
            }
        }
    };

    struct ScopedIoPathsRestore
    {
        PS2Runtime::IoPaths saved;

        ScopedIoPathsRestore() : saved(PS2Runtime::getIoPaths()) {}
        ~ScopedIoPathsRestore() { PS2Runtime::setIoPaths(saved); }
    };

    std::filesystem::path normalizeTestPath(const std::filesystem::path &path)
    {
        std::error_code ec;
        const std::filesystem::path absPath = std::filesystem::absolute(path, ec);
        return ec ? path.lexically_normal() : absPath.lexically_normal();
    }

    void touchTestFile(const std::filesystem::path &path)
    {
        std::filesystem::create_directories(path.parent_path());
        std::ofstream out(path, std::ios::binary);
        out << "test";
    }
}

void register_ps2_runtime_io_tests()
{
    MiniTest::Case("PS2RuntimeIO", [](TestCase &tc)
    {
        tc.Run("ROM0 ROMVER is exposed as the 14-byte firmware pseudo-file", [](TestCase &t)
        {
            TestContext test;
            constexpr uint32_t kPathAddr = GUEST_STRING_AREA_START;
            constexpr uint32_t kBufferAddr = GUEST_BUFFER_AREA_START;
            constexpr char kExpectedRomVersion[] = "0200AC20040614";
            static_assert(sizeof(kExpectedRomVersion) - 1u == 14u);

            writeGuestString(test.rdram.data(), kPathAddr, "rom0:ROMVER");
            std::memset(test.rdram.data() + kBufferAddr, 0xA5, 16u);
            setRegU32(test.ctx, 4, kPathAddr);
            setRegU32(test.ctx, 5, PS2_FIO_O_RDONLY);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            const int32_t fd = getRegS32(&test.ctx, 2);
            t.IsTrue(fd >= 0, "fioOpen should recognize rom0:ROMVER without a host file");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, kBufferAddr);
            setRegU32(test.ctx, 6, 14u);
            fioRead(test.rdram.data(), &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 14, "fioRead should return the complete ROMVER payload");
            t.IsTrue(std::memcmp(test.rdram.data() + kBufferAddr,
                                 kExpectedRomVersion,
                                 sizeof(kExpectedRomVersion) - 1u) == 0,
                     "ROMVER should use the normal consumer-console format");
            t.Equals(static_cast<uint32_t>(test.rdram[kBufferAddr + 14u]), 0xA5u,
                     "ROMVER reads must not append a terminator");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 0, "fioClose should release the ROMVER descriptor");
        });

        tc.Run("ROM0 profiles can extend and override files without a BIOS", [](TestCase &t)
        {
            PS2RomProfile profile;
            profile.id = "runtime-io-test";
            profile.provider = "test-extension";
            profile.matcher.elfName = "rom_profile_test.elf";
            profile.files["CONFIG"] = {'p', 'r', 'o', 'f', 'i', 'l', 'e'};
            profile.files["ROMVER"] = {'9', '9', '9', '9', 'T', '2', '0', '2', '6', '0', '8', '2', '4', 'X'};
            PS2RomDevice::registerProfile(std::move(profile));

            TestContext test;
            std::string error;
            t.IsTrue(test.runtime.romDevice().configure({"rom_profile_test.elf", 0u, 0u}, &error),
                     "a uniquely matched ROM0 profile should configure");
            t.Equals(std::string(test.runtime.romDevice().activeProvider()), std::string("test-extension"),
                     "the selected ROM0 profile should expose its provider");

            constexpr uint32_t kPathAddr = GUEST_STRING_AREA_START;
            constexpr uint32_t kBufferAddr = GUEST_BUFFER_AREA_START;
            writeGuestString(test.rdram.data(), kPathAddr, "rom0:CONFIG");
            setRegU32(test.ctx, 4, kPathAddr);
            setRegU32(test.ctx, 5, PS2_FIO_O_RDONLY);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            const int32_t fd = getRegS32(&test.ctx, 2);
            t.IsTrue(fd >= 0, "a profile-provided ROM0 file should open through normal FileIO");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, kBufferAddr);
            setRegU32(test.ctx, 6, 7u);
            fioRead(test.rdram.data(), &test.ctx, &test.runtime);
            t.Equals(getRegS32(&test.ctx, 2), 7, "profile-provided ROM0 bytes should be readable");
            t.IsTrue(std::memcmp(test.rdram.data() + kBufferAddr, "profile", 7u) == 0,
                     "ROM0 profile contents should reach the guest unchanged");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);
        });

        tc.Run("ROM0 uses VFS stat and per-runtime descriptors", [](TestCase &t)
        {
            TestContext owner;
            TestContext other;
            constexpr uint32_t kPathAddr = GUEST_STRING_AREA_START;
            constexpr uint32_t kBufferAddr = GUEST_BUFFER_AREA_START;
            constexpr uint32_t kStatAddr = GUEST_BUFFER_AREA_START + 0x100u;
            writeGuestString(owner.rdram.data(), kPathAddr, "rom0:ROMVER");

            setRegU32(owner.ctx, 4, kPathAddr);
            setRegU32(owner.ctx, 5, PS2_FIO_O_RDONLY);
            fioOpen(owner.rdram.data(), &owner.ctx, &owner.runtime);
            const int32_t fd = getRegS32(&owner.ctx, 2);
            t.IsTrue(fd >= 3, "ROM0 should return a normal VFS descriptor");

            setRegU32(owner.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(owner.ctx, 5, kBufferAddr);
            setRegU32(owner.ctx, 6, 4u);
            fioRead(owner.rdram.data(), &owner.ctx, &other.runtime);
            t.Equals(getRegS32(&owner.ctx, 2), -1,
                     "a descriptor must not leak into a different runtime instance");

            setRegU32(owner.ctx, 4, kPathAddr);
            setRegU32(owner.ctx, 5, kStatAddr);
            fioGetstat(owner.rdram.data(), &owner.ctx, &owner.runtime);
            t.Equals(getRegS32(&owner.ctx, 2), 0, "fioGetstat should see ROM0 virtual files");
            GuestIoStat stat{};
            std::memcpy(&stat, owner.rdram.data() + kStatAddr, sizeof(stat));
            t.Equals(stat.size, 14u, "ROMVER stat should report its exact payload size");
            t.Equals(stat.mode & 0x38u, 0x10u, "ROMVER should be reported as an ioman regular file");

            setRegU32(owner.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(owner.rdram.data(), &owner.ctx, &owner.runtime);
        });

        tc.Run("mc0 directory creation", [](TestCase &t)
        {
            TestContext test;

            const std::string dirPath = "mc0:/SAVEDATA";
            const uint32_t dirAddr = GUEST_STRING_AREA_START;
            writeGuestString(test.rdram.data(), dirAddr, dirPath);

            setRegU32(test.ctx, 4, dirAddr);
            fioMkdir(test.rdram.data(), &test.ctx, &test.runtime);
            
            const int32_t result = getRegS32(&test.ctx, 2);
            t.IsTrue(result >= 0, "fioMkdir should succeed for mc0: directory");

            const std::filesystem::path expected = test.paths.mcRoot / "SAVEDATA";
            t.IsTrue(std::filesystem::exists(expected), 
                "Directory should exist under mcRoot");
            t.IsTrue(std::filesystem::is_directory(expected), 
                "Created path should be a directory");
        });

        tc.Run("mc0 file write operations", [](TestCase &t)
        {
            TestContext test;

            // Setup: create directory first
            const std::string dirPath = "mc0:/SAVEDATA";
            const uint32_t dirAddr = GUEST_STRING_AREA_START;
            writeGuestString(test.rdram.data(), dirAddr, dirPath);
            setRegU32(test.ctx, 4, dirAddr);
            fioMkdir(test.rdram.data(), &test.ctx, &test.runtime);

            // Test: open file for writing
            const std::string filePath = "mc0:/SAVEDATA/test.txt";
            const uint32_t fileAddr = GUEST_STRING_AREA_START + 0x100;
            writeGuestString(test.rdram.data(), fileAddr, filePath);

            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, PS2_FIO_WRITE_CREATE_TRUNC);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            
            const int32_t fd = getRegS32(&test.ctx, 2);
            t.IsTrue(fd >= 0, "fioOpen should return valid file descriptor");

            // Write payload
            const std::string payload = "hello mc0";
            const uint32_t bufAddr = GUEST_BUFFER_AREA_START;
            std::memcpy(test.rdram.data() + bufAddr, payload.data(), payload.size());

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, bufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            fioWrite(test.rdram.data(), &test.ctx, &test.runtime);
            
            const int32_t bytesWritten = getRegS32(&test.ctx, 2);
            t.Equals(bytesWritten, static_cast<int32_t>(payload.size()), 
                "fioWrite should write all bytes");

            // Close file
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);
            
            const int32_t closeResult = getRegS32(&test.ctx, 2);
            t.IsTrue(closeResult >= 0, "fioClose should succeed");

            // Verify on host filesystem
            const std::filesystem::path expectedPath = 
                test.paths.mcRoot / "SAVEDATA" / "test.txt";
            t.IsTrue(std::filesystem::exists(expectedPath), 
                "File should exist under mcRoot");

            std::ifstream in(expectedPath, std::ios::binary);
            std::string readback(
                (std::istreambuf_iterator<char>(in)), 
                std::istreambuf_iterator<char>());
            t.Equals(readback, payload, "File content should match written payload");
        });

        tc.Run("mc0 file read operations", [](TestCase &t)
        {
            TestContext test;

            // Setup: create directory and write file
            const std::string dirPath = "mc0:/SAVEDATA";
            const uint32_t dirAddr = GUEST_STRING_AREA_START;
            writeGuestString(test.rdram.data(), dirAddr, dirPath);
            setRegU32(test.ctx, 4, dirAddr);
            fioMkdir(test.rdram.data(), &test.ctx, &test.runtime);

            const std::string filePath = "mc0:/SAVEDATA/test.txt";
            const uint32_t fileAddr = GUEST_STRING_AREA_START + 0x100;
            writeGuestString(test.rdram.data(), fileAddr, filePath);

            // Write data
            const std::string payload = "hello mc0 read test";
            const uint32_t writeBufAddr = GUEST_BUFFER_AREA_START;
            std::memcpy(test.rdram.data() + writeBufAddr, payload.data(), payload.size());

            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, PS2_FIO_WRITE_CREATE_TRUNC);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            int32_t fd = getRegS32(&test.ctx, 2);

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, writeBufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            fioWrite(test.rdram.data(), &test.ctx, &test.runtime);

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);

            // Test: read back via fioRead
            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, PS2_FIO_O_RDONLY);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            fd = getRegS32(&test.ctx, 2);
            t.IsTrue(fd >= 0, "fioOpen for reading should succeed");

            // Read into different buffer area
            const uint32_t readBufAddr = GUEST_BUFFER_AREA_START + 0x1000;
            std::memset(test.rdram.data() + readBufAddr, 0, payload.size());

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, readBufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            fioRead(test.rdram.data(), &test.ctx, &test.runtime);

            const int32_t bytesRead = getRegS32(&test.ctx, 2);
            t.Equals(bytesRead, static_cast<int32_t>(payload.size()), 
                "fioRead should read all bytes");

            std::string readback(
                reinterpret_cast<const char*>(test.rdram.data() + readBufAddr),
                payload.size()
            );
            t.Equals(readback, payload, "fioRead content should match original");

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);
        });

        tc.Run("mc0 paths isolated from cdRoot", [](TestCase &t)
        {
            TestContext test;

            const std::string dirPath = "mc0:/ISOLATED";
            const std::string filePath = "mc0:/ISOLATED/test.txt";
            const uint32_t dirAddr = GUEST_STRING_AREA_START;
            const uint32_t fileAddr = GUEST_STRING_AREA_START + 0x100;
            
            writeGuestString(test.rdram.data(), dirAddr, dirPath);
            writeGuestString(test.rdram.data(), fileAddr, filePath);

            // Create directory and file on mc0:
            setRegU32(test.ctx, 4, dirAddr);
            fioMkdir(test.rdram.data(), &test.ctx, &test.runtime);

            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, PS2_FIO_WRITE_CREATE_TRUNC);
            fioOpen(test.rdram.data(), &test.ctx, &test.runtime);
            const int32_t fd = getRegS32(&test.ctx, 2);

            const std::string payload = "isolation test";
            const uint32_t bufAddr = GUEST_BUFFER_AREA_START;
            std::memcpy(test.rdram.data() + bufAddr, payload.data(), payload.size());

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, bufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            fioWrite(test.rdram.data(), &test.ctx, &test.runtime);

            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            fioClose(test.rdram.data(), &test.ctx, &test.runtime);

            // Verify isolation
            const std::filesystem::path expectedMc = 
                test.paths.mcRoot / "ISOLATED" / "test.txt";
            const std::filesystem::path unexpectedCd = 
                test.paths.cdRoot / "ISOLATED" / "test.txt";

            t.IsTrue(std::filesystem::exists(expectedMc), 
                "mc0: file should exist under mcRoot");
            t.IsFalse(std::filesystem::exists(unexpectedCd), 
                "mc0: file should NOT exist under cdRoot");

            // Verify mcRoot directory structure
            t.IsTrue(std::filesystem::exists(test.paths.mcRoot / "ISOLATED"), 
                "mc0: directory should exist under mcRoot");
            t.IsFalse(std::filesystem::exists(test.paths.cdRoot / "ISOLATED"), 
                "mc0: directory should NOT exist under cdRoot");
        });

        tc.Run("sceMc open write read and close roundtrip through sync", [](TestCase &t)
        {
            TestContext test;

            const uint32_t dirAddr = GUEST_STRING_AREA_START + 0x400;
            const uint32_t fileAddr = GUEST_STRING_AREA_START + 0x500;
            const uint32_t writeBufAddr = GUEST_BUFFER_AREA_START + 0x300;
            const uint32_t readBufAddr = GUEST_BUFFER_AREA_START + 0x500;
            const std::string payload = "libmc roundtrip";

            writeGuestString(test.rdram.data(), dirAddr, "/SAVEDATA");
            writeGuestString(test.rdram.data(), fileAddr, "/SAVEDATA/test.bin");
            std::memcpy(test.rdram.data() + writeBufAddr, payload.data(), payload.size());

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, dirAddr);
            ps2_stubs::sceMcMkdir(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(getRegS32(&test.ctx, 2), 0, "sceMcMkdir should dispatch successfully");

            int32_t cmd = 0;
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcMkdir should finish successfully");
            t.Equals(cmd, 0x0B, "sceMcSync should report MKDIR as the last command");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, fileAddr);
            setRegU32(test.ctx, 7, PS2_FIO_O_RDWR | PS2_FIO_O_CREAT | PS2_FIO_O_TRUNC);
            ps2_stubs::sceMcOpen(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(getRegS32(&test.ctx, 2), 0, "sceMcOpen should dispatch successfully");

            const int32_t fd = syncMc(test.rdram, &cmd);
            t.IsTrue(fd > 0, "sceMcOpen should produce a positive descriptor in sceMcSync");
            t.Equals(cmd, 0x02, "sceMcSync should report OPEN as the last command");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, writeBufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            ps2_stubs::sceMcWrite(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), static_cast<int32_t>(payload.size()),
                     "sceMcWrite should report the full byte count via sceMcSync");
            t.Equals(cmd, 0x06, "sceMcSync should report WRITE as the last command");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, PS2_FIO_SEEK_SET);
            ps2_stubs::sceMcSeek(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcSeek should rewind to offset zero");
            t.Equals(cmd, 0x04, "sceMcSync should report SEEK as the last command");

            std::memset(test.rdram.data() + readBufAddr, 0, payload.size());
            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            setRegU32(test.ctx, 5, readBufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
            ps2_stubs::sceMcRead(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), static_cast<int32_t>(payload.size()),
                     "sceMcRead should report the full byte count via sceMcSync");
            t.Equals(cmd, 0x05, "sceMcSync should report READ as the last command");

            std::string readback(reinterpret_cast<const char *>(test.rdram.data() + readBufAddr), payload.size());
            t.Equals(readback, payload, "sceMcRead should fill the guest buffer with the written payload");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
            ps2_stubs::sceMcClose(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcClose should finish successfully");
            t.Equals(cmd, 0x03, "sceMcSync should report CLOSE as the last command");

            const std::filesystem::path hostPath = test.paths.mcRoot / "SAVEDATA" / "test.bin";
            t.IsTrue(std::filesystem::exists(hostPath), "sceMcOpen/sceMcWrite should create the host file under mcRoot");
        });

        tc.Run("sceMcGetDir includes dot entries and file metadata", [](TestCase &t)
        {
            TestContext test;

            std::filesystem::create_directories(test.paths.mcRoot / "SAVEDATA");
            const std::string hostPayload = "abc123";
            {
                std::ofstream out(test.paths.mcRoot / "SAVEDATA" / "game.dat", std::ios::binary);
                out.write(hostPayload.data(), static_cast<std::streamsize>(hostPayload.size()));
            }

            const uint32_t patternAddr = GUEST_STRING_AREA_START + 0x700;
            writeGuestString(test.rdram.data(), patternAddr, "/SAVEDATA/*");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, patternAddr);
            setRegU32(test.ctx, 7, 0u);
            // EE n32 ABI: arguments 5 and 6 travel in $t0/$t1
            setRegU32(test.ctx, 8, 8u);
            setRegU32(test.ctx, 9, GUEST_MC_TABLE_ADDR);

            ps2_stubs::sceMcGetDir(test.rdram.data(), &test.ctx, nullptr);

            int32_t cmd = 0;
            const int32_t entryCount = syncMc(test.rdram, &cmd);
            t.Equals(cmd, 0x0D, "sceMcSync should report GETDIR as the last command");
            t.Equals(entryCount, 3, "sceMcGetDir should return '.', '..', and the matching file");

            const auto *entries = reinterpret_cast<const SceMcTblGetDir *>(test.rdram.data() + GUEST_MC_TABLE_ADDR);
            t.Equals(std::string(entries[0].entryName), std::string("."), "sceMcGetDir should return '.' first");
            t.Equals(std::string(entries[1].entryName), std::string(".."), "sceMcGetDir should return '..' second");
            t.Equals(std::string(entries[2].entryName), std::string("game.dat"), "sceMcGetDir should include the matching file entry");
            t.Equals(entries[2].fileSizeByte, static_cast<uint32_t>(hostPayload.size()),
                     "sceMcGetDir should report the host file size");
            t.IsTrue((entries[2].attrFile & 0x0080u) != 0u,
                     "sceMcGetDir file entries should carry the closed-file attribute");
        });

        tc.Run("sceMcGetInfo reports formatted and unformatted states", [](TestCase &t)
        {
            TestContext test;

            constexpr uint32_t typeAddr = GUEST_BUFFER_AREA_START + 0x900;
            constexpr uint32_t freeAddr = GUEST_BUFFER_AREA_START + 0x904;
            constexpr uint32_t formatAddr = GUEST_BUFFER_AREA_START + 0x908;

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, typeAddr);
            setRegU32(test.ctx, 7, freeAddr);
            // EE n32 ABI: the fifth argument travels in $t0
            setRegU32(test.ctx, 8, formatAddr);
            ps2_stubs::sceMcGetInfo(test.rdram.data(), &test.ctx, nullptr);

            int32_t cmd = 0;
            t.Equals(syncMc(test.rdram, &cmd), 0, "formatted cards should report success through sceMcSync");
            t.Equals(cmd, 0x01, "sceMcSync should report GETINFO as the last command");
            t.Equals(readGuestS32(test.rdram.data(), typeAddr), 2, "sceMcGetInfo should report a PS2 memory card");
            t.Equals(readGuestS32(test.rdram.data(), formatAddr), 1, "sceMcGetInfo should report a formatted card");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            ps2_stubs::sceMcUnformat(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcUnformat should complete successfully");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, typeAddr);
            setRegU32(test.ctx, 7, freeAddr);
            setRegU32(test.ctx, 8, formatAddr);
            ps2_stubs::sceMcGetInfo(test.rdram.data(), &test.ctx, nullptr);

            t.Equals(syncMc(test.rdram, &cmd), -2, "unformatted cards should report sceMcResNoFormat through sceMcSync");
            t.Equals(readGuestS32(test.rdram.data(), formatAddr), 0, "sceMcGetInfo should report an unformatted card after sceMcUnformat");
        });

        tc.Run("sceMcEnd resets libmc state so sync reports no active command", [](TestCase &t)
        {
            TestContext test;

            constexpr uint32_t dirAddr = GUEST_STRING_AREA_START + 0xB00;

            clearContext(test.ctx);
            ps2_stubs::sceMcInit(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(getRegS32(&test.ctx, 2), 0, "sceMcInit should succeed");

            writeGuestString(test.rdram.data(), dirAddr, "/SAVEDATA");
            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, dirAddr);
            ps2_stubs::sceMcMkdir(test.rdram.data(), &test.ctx, nullptr);
            int32_t cmd = 0;
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcMkdir should complete before teardown");
            t.Equals(cmd, 0x0B, "sceMcSync should report MKDIR before teardown");

            clearContext(test.ctx);
            ps2_stubs::sceMcEnd(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(getRegS32(&test.ctx, 2), 0, "sceMcEnd should succeed");

            // libmc semantics: with no async command pending, sceMcSync returns -1
            // and leaves the cmd/result out-parameters untouched.
            R5900Context syncCtx{};
            setRegU32(syncCtx, 4, 0u);
            setRegU32(syncCtx, 5, GUEST_MC_SYNC_CMD_ADDR);
            setRegU32(syncCtx, 6, GUEST_MC_SYNC_RESULT_ADDR);
            ps2_stubs::sceMcSync(test.rdram.data(), &syncCtx, nullptr);
            t.Equals(getRegS32(&syncCtx, 2), -1,
                     "sceMcSync after sceMcEnd should report that no command is active");
        });

        tc.Run("sceMcRename renames leaf names inside subdirectories and replaces existing files", [](TestCase &t)
        {
            TestContext test;

            clearContext(test.ctx);
            ps2_stubs::sceMcInit(test.rdram.data(), &test.ctx, nullptr);

            const std::filesystem::path saveDir = test.paths.mcRoot / "BESLES-52469DOTHACK";
            const std::filesystem::path tempSys = saveDir / "tempsys";
            const std::filesystem::path finalSys = saveDir / "BESLES-52469DOTHACK";
            std::filesystem::create_directories(saveDir);
            {
                std::ofstream out(tempSys, std::ios::binary);
                out << "sys-v1";
            }

            constexpr uint32_t oldPathAddr = GUEST_STRING_AREA_START + 0xC00;
            constexpr uint32_t newNameAddr = GUEST_STRING_AREA_START + 0xD00;
            writeGuestString(test.rdram.data(), oldPathAddr, "/BESLES-52469DOTHACK/tempsys");
            writeGuestString(test.rdram.data(), newNameAddr, "BESLES-52469DOTHACK");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, oldPathAddr);
            setRegU32(test.ctx, 7, newNameAddr);
            ps2_stubs::sceMcRename(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(getRegS32(&test.ctx, 2), 0, "sceMcRename should dispatch successfully");

            int32_t cmd = 0;
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcRename should succeed for leaf name inside subdir");
            t.Equals(cmd, 0x13, "sceMcSync should report RENAME as the last command");
            t.IsFalse(std::filesystem::exists(tempSys), "tempsys should no longer exist after rename");
            t.IsTrue(std::filesystem::is_regular_file(finalSys), "renamed system file should exist inside save dir");
            {
                std::ifstream in(finalSys, std::ios::binary);
                std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                t.Equals(data, std::string("sys-v1"), "renamed system file should retain original contents");
            }

            // Second rename over existing destination file should replace cleanly
            {
                std::ofstream out(tempSys, std::ios::binary);
                out << "sys-v2";
            }
            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, oldPathAddr);
            setRegU32(test.ctx, 7, newNameAddr);
            ps2_stubs::sceMcRename(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcRename should replace an existing destination file");
            t.IsFalse(std::filesystem::exists(tempSys), "tempsys should be moved when replacing destination");
            {
                std::ifstream in(finalSys, std::ios::binary);
                std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                t.Equals(data, std::string("sys-v2"), "replaced system file should have updated contents");
            }

            // Path traversal must be rejected
            writeGuestString(test.rdram.data(), oldPathAddr, "/BESLES-52469DOTHACK/BESLES-52469DOTHACK");
            writeGuestString(test.rdram.data(), newNameAddr, "../escape");
            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, oldPathAddr);
            setRegU32(test.ctx, 7, newNameAddr);
            ps2_stubs::sceMcRename(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), -5, "sceMcRename must reject path traversal targets");
            t.IsTrue(std::filesystem::is_regular_file(finalSys), "rejected rename must leave source file intact");
        });

        tc.Run("sceMcSetFileInfo honors SCE_CST_NAME rename via SceMcTblGetDir::EntryName", [](TestCase &t)
        {
            TestContext test;

            clearContext(test.ctx);
            ps2_stubs::sceMcInit(test.rdram.data(), &test.ctx, nullptr);

            const std::filesystem::path saveDir = test.paths.mcRoot / "BESLES-52467DOTHACK";
            const std::filesystem::path tempSys = saveDir / "tempsys";
            const std::filesystem::path finalSys = saveDir / "BESLES-52467DOTHACK";
            std::filesystem::create_directories(saveDir);
            {
                std::ofstream out(tempSys, std::ios::binary);
                out << "mutation-sys-v1";
            }

            constexpr uint32_t pathAddr = GUEST_STRING_AREA_START + 0xE00;
            constexpr uint32_t infoAddr = GUEST_MC_TABLE_ADDR + 0x200;
            writeGuestString(test.rdram.data(), pathAddr, "/BESLES-52467DOTHACK/tempsys");

            SceMcTblGetDir info{};
            std::strncpy(info.entryName, "BESLES-52467DOTHACK", sizeof(info.entryName) - 1u);
            std::memcpy(test.rdram.data() + infoAddr, &info, sizeof(info));

            // Without SCE_CST_NAME (0x10), file should remain unrenamed and succeed
            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, pathAddr);
            setRegU32(test.ctx, 7, infoAddr);
            setRegU32(test.ctx, 8, 0x04u);
            ps2_stubs::sceMcSetFileInfo(test.rdram.data(), &test.ctx, nullptr);
            int32_t cmd = 0;
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcSetFileInfo without SCE_CST_NAME should succeed");
            t.Equals(cmd, 0x0E, "sceMcSync should report SETFILEINFO as the last command");
            t.IsTrue(std::filesystem::is_regular_file(tempSys), "file must not be renamed without SCE_CST_NAME");

            // With SCE_CST_NAME (0x10), rename tempsys -> BESLES-52467DOTHACK
            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, pathAddr);
            setRegU32(test.ctx, 7, infoAddr);
            setRegU32(test.ctx, 8, 0x10u);
            ps2_stubs::sceMcSetFileInfo(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(getRegS32(&test.ctx, 2), 0, "sceMcSetFileInfo should dispatch successfully");
            t.Equals(syncMc(test.rdram, &cmd), 0, "sceMcSetFileInfo with SCE_CST_NAME should rename the file");
            t.Equals(cmd, 0x0E, "sceMcSync should report SETFILEINFO as the last command");
            t.IsFalse(std::filesystem::exists(tempSys), "tempsys should no longer exist after SCE_CST_NAME rename");
            t.IsTrue(std::filesystem::is_regular_file(finalSys), "renamed system file should exist under save dir");
            {
                std::ifstream in(finalSys, std::ios::binary);
                std::string data((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
                t.Equals(data, std::string("mutation-sys-v1"), "renamed file should preserve payload");
            }

            // Invalid leaf name with path separator must be rejected
            writeGuestString(test.rdram.data(), pathAddr, "/BESLES-52467DOTHACK/BESLES-52467DOTHACK");
            std::memset(&info, 0, sizeof(info));
            std::strncpy(info.entryName, "../bad", sizeof(info.entryName) - 1u);
            std::memcpy(test.rdram.data() + infoAddr, &info, sizeof(info));
            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, pathAddr);
            setRegU32(test.ctx, 7, infoAddr);
            setRegU32(test.ctx, 8, 0x10u);
            ps2_stubs::sceMcSetFileInfo(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram, &cmd), -5, "sceMcSetFileInfo must reject unsafe EntryName values");
            t.IsTrue(std::filesystem::is_regular_file(finalSys), "rejected SCE_CST_NAME rename must preserve source");
        });

        tc.Run("sceIoctl cmd1 updates wait flag state", [](TestCase &t)
        {
            TestContext test;

            constexpr uint32_t statusAddr = GUEST_BUFFER_AREA_START + 0x1800;
            const uint32_t busy = 1u;
            std::memcpy(test.rdram.data() + statusAddr, &busy, sizeof(busy));

            setRegU32(test.ctx, 4, 3u);          // fd
            setRegU32(test.ctx, 5, 1u);          // cmd
            setRegU32(test.ctx, 6, statusAddr);  // arg

            ps2_stubs::sceIoctl(test.rdram.data(), &test.ctx, nullptr);

            t.Equals(getRegS32(&test.ctx, 2), 0, "sceIoctl cmd1 should return success");

            uint32_t state = 0xFFFFFFFFu;
            std::memcpy(&state, test.rdram.data() + statusAddr, sizeof(state));
            t.Equals(state, 0u, "sceIoctl cmd1 should clear wait state from busy to ready");
        });

        tc.Run("sceCdSearchFile resolves movie filenames with zero-padded host leaf", [](TestCase &t)
        {
            TestContext test;

            std::filesystem::create_directories(test.paths.cdRoot / "movie");
            {
                std::ofstream out(test.paths.cdRoot / "movie" / "mv_016.pss", std::ios::binary);
                const std::string payload = "pss";
                out.write(payload.data(), static_cast<std::streamsize>(payload.size()));
            }

            constexpr uint32_t fileAddr = GUEST_BUFFER_AREA_START + 0x1A00;
            constexpr uint32_t pathAddr = GUEST_STRING_AREA_START + 0xA00;
            writeGuestString(test.rdram.data(), pathAddr, "\\MOVIE\\MV_16.PSS;1");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, fileAddr);
            setRegU32(test.ctx, 5, pathAddr);
            ps2_stubs::sceCdSearchFile(test.rdram.data(), &test.ctx, nullptr);

            t.Equals(getRegS32(&test.ctx, 2), 1, "sceCdSearchFile should resolve the extracted movie file");
            t.Equals(readGuestU32(test.rdram.data(), fileAddr + 4), 3u,
                     "sceCdSearchFile should report the host file size");
            t.IsTrue(readGuestU32(test.rdram.data(), fileAddr + 0) >= 0x00100000u,
                     "sceCdSearchFile should assign a pseudo LSN for the resolved host file");
        });

        tc.Run("sceCdRead reads from explicit cdImage path", [](TestCase &t)
        {
            TestContext test;

            constexpr uint32_t kSectorSize = 2048u;
            constexpr uint32_t bufAddr = GUEST_BUFFER_AREA_START + 0x1C80;
            const std::filesystem::path imagePath = test.paths.base / "disc.iso";
            {
                std::vector<uint8_t> sector(kSectorSize, 0);
                const char payload[] = "cd-image";
                std::memcpy(sector.data(), payload, sizeof(payload) - 1);

                std::ofstream out(imagePath, std::ios::binary);
                out.write(reinterpret_cast<const char *>(sector.data()),
                          static_cast<std::streamsize>(sector.size()));
            }

            PS2Runtime::IoPaths ioPaths;
            ioPaths.elfDirectory = test.paths.cdRoot;
            ioPaths.hostRoot = test.paths.cdRoot;
            ioPaths.cdRoot = test.paths.cdRoot;
            ioPaths.mcRoot = test.paths.mcRoot;
            ioPaths.cdImage = imagePath;
            PS2Runtime::setIoPaths(ioPaths);

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 1u);
            setRegU32(test.ctx, 6, bufAddr);
            ps2_stubs::sceCdRead(test.rdram.data(), &test.ctx, nullptr);

            t.Equals(getRegS32(&test.ctx, 2), 1, "sceCdRead should succeed when cdImage is configured");
            t.Equals(std::memcmp(test.rdram.data() + bufAddr, "cd-image", 8), 0,
                     "sceCdRead should copy sector data from the configured image");
        });

        tc.Run("configureIoPathsFromElf resolves DOTHACK_MC0_DIR, shared parent mc0, and local fallback", [](TestCase &t)
        {
            TempPaths temp = makeTempPaths();
            ScopedIoPathsRestore restoreIo;
            ScopedEnvVar envMc0("DOTHACK_MC0_DIR");
            ScopedEnvVar envIso("DOTHACK_ISO_PATH");
            envMc0.unset();
            envIso.unset();

            const std::filesystem::path gameRoot = temp.base / "game";
            const std::filesystem::path infectionElf = gameRoot / "infection-pal" / "HACK.01E";
            const std::filesystem::path mutationElf = gameRoot / "mutation-pal" / "HACK.02E";
            const std::filesystem::path customMc0 = temp.base / "custom-mc0";
            touchTestFile(infectionElf);
            touchTestFile(mutationElf);
            std::filesystem::create_directories(customMc0);

            // 1. Without parent/mc0 or DOTHACK_MC0_DIR, fall back to elfDir/mc0
            PS2Runtime::setIoPaths({});
            PS2Runtime::configureIoPathsFromElf(mutationElf.string());
            t.Equals(PS2Runtime::getIoPaths().mcRoot.string(),
                     normalizeTestPath(gameRoot / "mutation-pal" / "mc0").string(),
                     "mcRoot should fall back to elfDir/mc0 when shared parent/mc0 does not exist");

            // 2. When parent/mc0 exists as a directory, share it automatically across sibling games
            const std::filesystem::path sharedMc0 = gameRoot / "mc0";
            std::filesystem::create_directories(sharedMc0);

            PS2Runtime::setIoPaths({});
            PS2Runtime::configureIoPathsFromElf(mutationElf.string());
            t.Equals(PS2Runtime::getIoPaths().mcRoot.string(),
                     normalizeTestPath(sharedMc0).string(),
                     "mcRoot should auto-discover shared parent/mc0 for mutation-pal");

            PS2Runtime::setIoPaths({});
            PS2Runtime::configureIoPathsFromElf(infectionElf.string());
            t.Equals(PS2Runtime::getIoPaths().mcRoot.string(),
                     normalizeTestPath(sharedMc0).string(),
                     "mcRoot should auto-discover shared parent/mc0 for infection-pal");

            // 3. Explicit DOTHACK_MC0_DIR always overrides shared parent/mc0
            envMc0.set(customMc0.string());
            PS2Runtime::setIoPaths({});
            PS2Runtime::configureIoPathsFromElf(mutationElf.string());
            t.Equals(PS2Runtime::getIoPaths().mcRoot.string(),
                     normalizeTestPath(customMc0).string(),
                     "DOTHACK_MC0_DIR should override shared parent/mc0");
        });

        tc.Run("configureIoPathsFromElf auto-discovers game-specific ISO without cross-mounting", [](TestCase &t)
        {
            TempPaths temp = makeTempPaths();
            ScopedIoPathsRestore restoreIo;
            ScopedEnvVar envMc0("DOTHACK_MC0_DIR");
            ScopedEnvVar envIso("DOTHACK_ISO_PATH");
            envMc0.unset();
            envIso.unset();

            const std::filesystem::path gameRoot = temp.base / "game";
            const std::filesystem::path infectionElf = gameRoot / "infection-pal" / "HACK.01E";
            const std::filesystem::path mutationElf = gameRoot / "mutation-pal" / "HACK.02E";
            const std::filesystem::path outbreakElf = gameRoot / "outbreak-pal" / "HACK.03E";
            const std::filesystem::path infectionIso = gameRoot / "infection-pal.iso";
            const std::filesystem::path parentMutationIso = gameRoot / "mutation-pal.iso";
            const std::filesystem::path localMutationIso = gameRoot / "mutation-pal" / "mutation-pal.iso";
            const std::filesystem::path overrideIso = temp.base / "explicit.iso";

            touchTestFile(infectionElf);
            touchTestFile(mutationElf);
            touchTestFile(outbreakElf);
            touchTestFile(infectionIso);

            // 1. Part 2 must never mount Part 1's ISO when mutation-pal.iso is absent
            PS2Runtime::setIoPaths({});
            PS2Runtime::configureIoPathsFromElf(mutationElf.string());
            t.IsTrue(PS2Runtime::getIoPaths().cdImage.empty(),
                     "mutation-pal must not cross-mount infection-pal.iso");

            // 2. Part 1 still discovers parent infection-pal.iso
            PS2Runtime::setIoPaths({});
            PS2Runtime::configureIoPathsFromElf(infectionElf.string());
            t.Equals(PS2Runtime::getIoPaths().cdImage.string(),
                     normalizeTestPath(infectionIso).string(),
                     "infection-pal should auto-discover parent infection-pal.iso");

            // 3. Part 2 discovers parent mutation-pal.iso when present
            touchTestFile(parentMutationIso);
            PS2Runtime::setIoPaths({});
            PS2Runtime::configureIoPathsFromElf(mutationElf.string());
            t.Equals(PS2Runtime::getIoPaths().cdImage.string(),
                     normalizeTestPath(parentMutationIso).string(),
                     "mutation-pal should auto-discover parent mutation-pal.iso");

            // 4. Local elfDir/<dirName>.iso takes precedence over parent/<dirName>.iso
            touchTestFile(localMutationIso);
            PS2Runtime::setIoPaths({});
            PS2Runtime::configureIoPathsFromElf(mutationElf.string());
            t.Equals(PS2Runtime::getIoPaths().cdImage.string(),
                     normalizeTestPath(localMutationIso).string(),
                     "elfDir/<dirName>.iso should take precedence over parent/<dirName>.iso");

            // 5. DOTHACK_ISO_PATH overrides auto-discovery
            touchTestFile(overrideIso);
            envIso.set(overrideIso.string());
            PS2Runtime::setIoPaths({});
            PS2Runtime::configureIoPathsFromElf(outbreakElf.string());
            t.Equals(PS2Runtime::getIoPaths().cdImage.string(),
                     normalizeTestPath(overrideIso).string(),
                     "DOTHACK_ISO_PATH should override ISO auto-discovery");
        });

        tc.Run("games_database resolves all four PAL .hack//IMOQ SLES and HACK0xE IDs", [](TestCase &t)
        {
            auto checkTitle = [&](const char *id, const char *expected)
            {
                const char *actual = getGameName(id);
                t.IsTrue(actual != nullptr, std::string("getGameName should recognize ") + id);
                if (actual)
                {
                    t.Equals(std::string(actual), std::string(expected),
                             std::string("unexpected title for ") + id);
                }
            };

            checkTitle("SLES-52237", ".hack//INFECTION (Europe)");
            checkTitle("HACK01E", ".hack//INFECTION (Europe)");
            checkTitle("SLES-52467", ".hack//MUTATION (Europe)");
            checkTitle("HACK02E", ".hack//MUTATION (Europe)");
            checkTitle("SLES-52469", ".hack//OUTBREAK (Europe)");
            checkTitle("HACK03E", ".hack//OUTBREAK (Europe)");
            checkTitle("SLES-52468", ".hack//QUARANTINE (Europe)");
            checkTitle("HACK04E", ".hack//QUARANTINE (Europe)");
        });

        tc.Run("ps2_savestate LZ4 block codec handles zeros, repetitive RAM, random bytes, and rejects corruption", [](TestCase &t)
        {
            // 1. Empty payload
            std::vector<uint8_t> comp;
            t.IsTrue(ps2_savestate::compressBlock(nullptr, 0u, comp), "empty compress should succeed");
            t.IsTrue(comp.empty(), "empty compress output should be empty");
            t.IsTrue(ps2_savestate::decompressBlock(nullptr, 0u, nullptr, 0u), "empty decompress should succeed");

            // 2. All zeros (64 KB)
            std::vector<uint8_t> zeros(65536u, 0u);
            t.IsTrue(ps2_savestate::compressBlock(zeros.data(), zeros.size(), comp), "zeros compress should succeed");
            t.IsTrue(comp.size() < 1024u, "64 KB zeros should compress to < 1 KB");
            std::vector<uint8_t> out(zeros.size(), 0xAAu);
            t.IsTrue(ps2_savestate::decompressBlock(comp.data(), comp.size(), out.data(), out.size()), "zeros decompress should succeed");
            t.IsTrue(out == zeros, "zeros round-trip must match exactly");

            // 3. Repetitive RAM-like pattern (128 KB)
            std::vector<uint8_t> ramPattern(131072u, 0u);
            for (size_t i = 0u; i < ramPattern.size(); ++i)
            {
                ramPattern[i] = static_cast<uint8_t>(((i / 64u) & 0x3u) == 0u ? (i & 0x1Fu) : 0u);
            }
            t.IsTrue(ps2_savestate::compressBlock(ramPattern.data(), ramPattern.size(), comp), "repetitive RAM compress should succeed");
            t.IsTrue(comp.size() < ramPattern.size() / 4u, "repetitive RAM should achieve >4x compression");
            out.assign(ramPattern.size(), 0x55u);
            t.IsTrue(ps2_savestate::decompressBlock(comp.data(), comp.size(), out.data(), out.size()), "repetitive RAM decompress should succeed");
            t.IsTrue(out == ramPattern, "repetitive RAM round-trip must match exactly");

            // 4. Deterministic pseudo-random incompressible bytes (32 KB)
            std::vector<uint8_t> randomBytes(32768u, 0u);
            uint32_t rng = 0x13579BDFu;
            for (uint8_t &b : randomBytes)
            {
                rng ^= rng << 13u;
                rng ^= rng >> 17u;
                rng ^= rng << 5u;
                b = static_cast<uint8_t>(rng & 0xFFu);
            }
            t.IsTrue(ps2_savestate::compressBlock(randomBytes.data(), randomBytes.size(), comp), "random bytes compress should succeed");
            out.assign(randomBytes.size(), 0u);
            t.IsTrue(ps2_savestate::decompressBlock(comp.data(), comp.size(), out.data(), out.size()), "random bytes decompress should succeed");
            t.IsTrue(out == randomBytes, "random bytes round-trip must match exactly");

            // 5. Truncated & corrupted block rejection
            if (comp.size() > 8u)
            {
                t.IsFalse(ps2_savestate::decompressBlock(comp.data(), comp.size() / 2u, out.data(), out.size()),
                          "truncated compressed block must be rejected");
            }
            const std::vector<uint8_t> badOffset = {0x00u, 0x00u, 0x00u};
            t.IsFalse(ps2_savestate::decompressBlock(badOffset.data(), badOffset.size(), out.data(), 16u),
                      "zero match offset must be rejected");
        });

        tc.Run("ps2_savestate container validates header CRC, payload hash, and chunk CRCs", [](TestCase &t)
        {
            TempPaths tmp = makeTempPaths();
            const std::filesystem::path statePath = tmp.base / "container_test.ps2state";

            ps2_savestate::SaveStateContainer src{};
            src.header.setElfName("HACK.01E");
            src.header.elfEntryPoint = 0x00100008u;
            src.header.setActiveOverlay("gcmn.prg");
            src.header.timestampUtc = 1770000000ull;
            src.setChunk(ps2_savestate::kChunkMeta, 1u, {'h', 'e', 'l', 'l', 'o'});
            src.setChunk(ps2_savestate::kChunkRuntime, 1u, std::vector<uint8_t>(4096u, 0x5Au));

            std::string err;
            t.IsTrue(ps2_savestate::writeSaveStateFile(statePath, src, &err), "writeSaveStateFile should succeed: " + err);

            ps2_savestate::SaveStateHeader hdrOnly{};
            t.IsTrue(ps2_savestate::readSaveStateHeaderOnly(statePath, hdrOnly, &err), "readSaveStateHeaderOnly should succeed");
            t.Equals(hdrOnly.elfNameString(), std::string("HACK.01E"), "header elfName should match");
            t.Equals(hdrOnly.elfEntryPoint, 0x00100008u, "header elfEntryPoint should match");
            t.Equals(hdrOnly.activeOverlayString(), std::string("gcmn.prg"), "header activeOverlay should match");
            t.Equals(hdrOnly.chunkCount, 2u, "header chunkCount should be 2");

            ps2_savestate::SaveStateContainer loaded{};
            t.IsTrue(ps2_savestate::readSaveStateFile(statePath, loaded, &err), "readSaveStateFile should succeed");
            const auto *metaChunk = loaded.findChunk(ps2_savestate::kChunkMeta);
            const auto *rtChunk = loaded.findChunk(ps2_savestate::kChunkRuntime);
            t.IsTrue(metaChunk != nullptr && metaChunk->data.size() == 5u, "META chunk should restore");
            t.IsTrue(rtChunk != nullptr && rtChunk->data.size() == 4096u && rtChunk->data[1234] == 0x5Au, "RT00 chunk should restore");

            // Flip a byte in the header -> must fail header CRC
            std::vector<uint8_t> raw;
            {
                std::ifstream in(statePath, std::ios::binary);
                raw.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
            }
            {
                auto badHeader = raw;
                badHeader[20] ^= 0x01u;
                const std::filesystem::path badHdrPath = tmp.base / "bad_hdr.ps2state";
                std::ofstream out(badHdrPath, std::ios::binary);
                out.write(reinterpret_cast<const char *>(badHeader.data()), static_cast<std::streamsize>(badHeader.size()));
                out.close();
                ps2_savestate::SaveStateContainer dummy{};
                t.IsFalse(ps2_savestate::readSaveStateFile(badHdrPath, dummy, &err), "corrupt header CRC must be rejected");
            }
            // Flip a byte in the payload -> must fail decompression or payload hash
            {
                auto badPayload = raw;
                badPayload.back() ^= 0xFFu;
                const std::filesystem::path badPayPath = tmp.base / "bad_payload.ps2state";
                std::ofstream out(badPayPath, std::ios::binary);
                out.write(reinterpret_cast<const char *>(badPayload.data()), static_cast<std::streamsize>(badPayload.size()));
                out.close();
                ps2_savestate::SaveStateContainer dummy{};
                t.IsFalse(ps2_savestate::readSaveStateFile(badPayPath, dummy, &err), "corrupt payload must be rejected");
            }
        });

        tc.Run("PS2Runtime full saveStateToFile and loadStateFromFile round-trips RDRAM, VRAM, timers, syscalls, VU, EE, IOP, and extensions", [](TestCase &t)
        {
            TempPaths tmp = makeTempPaths();
            ScopedIoPathsRestore restoreIo;
            ScopedEnvVar envHeadless("DOTHACK_HEADLESS");
            ScopedEnvVar envGs("DOTHACK_GS_BACKEND");
            ScopedEnvVar envNoSave("DOTHACK_NO_SAVE_SETTINGS");
            envHeadless.set("1");
            envGs.set("cpu");
            envNoSave.set("1");

            PS2Runtime::IoPaths io{};
            io.elfDirectory = tmp.cdRoot;
            io.hostRoot = tmp.cdRoot;
            io.cdRoot = tmp.cdRoot;
            io.mcRoot = tmp.mcRoot;
            PS2Runtime::setIoPaths(io);

            // Register a test SaveStateExtension
            static bool s_testExtCanSave = true;
            static uint32_t s_testExtMagicVal = 0u;
            s_testExtCanSave = true;
            s_testExtMagicVal = 0xCAFEBABEu;
            PS2Runtime::SaveStateExtension testExt{};
            testExt.id = "test.roundtrip_ext";
            testExt.canSave = []() -> bool { return s_testExtCanSave; };
            testExt.save = [](std::vector<uint8_t> &out)
            {
                ps2_savestate::BinaryWriter w(out);
                w.writeU32(s_testExtMagicVal);
            };
            testExt.load = [](const uint8_t *data, size_t size, size_t &offset) -> bool
            {
                ps2_savestate::BinaryReader r(data, size, offset);
                if (!r.readU32(s_testExtMagicVal))
                    return false;
                offset = r.offset();
                return true;
            };
            PS2Runtime::registerSaveStateExtension(testExt);

            PS2Runtime rt;
            t.IsTrue(rt.initialize("SaveStateUnitTest"), "runtime initialize should succeed in headless CPU mode");

            uint8_t *rdram = rt.memory().getRDRAM();
            t.IsTrue(rdram != nullptr, "RDRAM should be allocated");

            // 0. Bind EeScheduler main context first (first call resets scheduler & EE timers)
            R5900Context mainCtx{};
            mainCtx.pc = 0x00105000u;
            rt.eeScheduler().bindMainContextForSyscall(mainCtx, rdram);

            // 1. Mutate RDRAM
            constexpr uint32_t kTestRdramAddr = 0x00123400u;
            const uint32_t expectedRdramWord = 0xDEADC0DEu;
            std::memcpy(rdram + kTestRdramAddr, &expectedRdramWord, sizeof(expectedRdramWord));

            // 2. Mutate GS VRAM
            rt.gs().WriteVram(GS_PSM_CT32, 0u, 1u, 3u, 4u, 0x11223344u);
            t.Equals(rt.gs().ReadVram(GS_PSM_CT32, 0u, 1u, 3u, 4u), 0x11223344u, "GS VRAM write should read back before save");

            // 3. Enable EE Timer 0 (populates MemHotState::activeTimerMask)
            rt.memory().writeIORegister(0x10000020u, 0x0400u); // T0_COMP
            rt.memory().writeIORegister(0x10000000u, 0x0010u); // T0_COUNT
            rt.memory().writeIORegister(0x10000010u, 0x0180u); // T0_MODE: CUE | CMPE
            const uint64_t savedNextTimerCycles = rt.memory().cyclesUntilNextEeTimerInterrupt();
            t.IsTrue(savedNextTimerCycles < std::numeric_limits<uint64_t>::max(),
                     "enabled EE Timer 0 must produce finite cyclesUntilNextEeTimerInterrupt");

            // 4. Register EE syscall override
            rt.setEeSyscallOverride(rdram, 0x2Au, 0x00201000u);
            uint32_t handlerCheck = 0u;
            t.IsTrue(rt.findEeSyscallOverride(0x2Au, handlerCheck) && handlerCheck == 0x00201000u,
                     "syscall override should be registered before save");

            // 5. Mutate VU0 and VU1 state
            rt.vu0().state().vi[3] = 0x1234;
            rt.vu1().state().vf[5][2] = 42.5f;

            // 6. Populate EeScheduler state (create semaphore + event flag)
            const int semaId = rt.eeScheduler().createSemaphore(2, 5, 0u, 0u);
            const int flagId = rt.eeScheduler().createEventFlag(0xA5A5u, 0u, 0u);
            t.IsTrue(semaId > 0 && flagId > 0, "EeScheduler semaphore & event flag creation should succeed");

            // 7. Mutate IOP memory (and verify SPU2/IOP subsystem state round-trip)
            const uint32_t iopPtr = rt.allocateIopMemory(64u, 16u);
            t.IsTrue(iopPtr != 0u, "IOP memory allocation should succeed");
            const uint32_t iopMagic = 0x55AA7788u;
            t.IsTrue(rt.writeIopMemory(iopPtr, &iopMagic, sizeof(iopMagic)), "writeIopMemory should succeed");

            const std::filesystem::path statePath = tmp.base / "full_roundtrip.ps2state";
            std::string err;

            // Verify SaveStateExtension::canSave blocking rejects save cleanly
            s_testExtCanSave = false;
            t.IsFalse(rt.saveStateToFile(statePath, &err), "saveStateToFile must fail when an extension blocks save");
            s_testExtCanSave = true;

            // Save full state
            t.IsTrue(rt.saveStateToFile(statePath, &err), "saveStateToFile should succeed: " + err);
            t.IsTrue(std::filesystem::is_regular_file(statePath), "save state file should exist on disk");

            // Heavily mutate all subsystems
            const uint32_t zeroWord = 0u;
            std::memcpy(rdram + kTestRdramAddr, &zeroWord, sizeof(zeroWord));
            rt.gs().WriteVram(GS_PSM_CT32, 0u, 1u, 3u, 4u, 0x99887766u);
            rt.memory().writeIORegister(0x10000010u, 0x0000u); // disable Timer 0
            t.Equals(rt.memory().cyclesUntilNextEeTimerInterrupt(), std::numeric_limits<uint64_t>::max(),
                     "disabled Timer 0 should report infinite cycles until interrupt");
            rt.setEeSyscallOverride(rdram, 0x2Au, 0u);
            t.IsFalse(rt.findEeSyscallOverride(0x2Au, handlerCheck), "cleared syscall override should be absent");
            rt.vu0().state().vi[3] = 0;
            rt.vu1().state().vf[5][2] = 0.0f;
            rt.eeScheduler().setEventFlag(flagId, 0xFFFFu, false);
            rt.eeScheduler().pollSemaphore(semaId);
            const uint32_t iopZero = 0u;
            t.IsTrue(rt.writeIopMemory(iopPtr, &iopZero, sizeof(iopZero)), "mutating IOP memory should succeed");
            s_testExtMagicVal = 0x11111111u;

            // Load full state back
            t.IsTrue(rt.loadStateFromFile(statePath, &err), "loadStateFromFile should succeed: " + err);

            // Verify EVERY subsystem restored identically
            uint32_t restoredRdram = 0u;
            std::memcpy(&restoredRdram, rdram + kTestRdramAddr, sizeof(restoredRdram));
            t.Equals(restoredRdram, expectedRdramWord, "RDRAM word should be restored");
            t.Equals(rt.gs().ReadVram(GS_PSM_CT32, 0u, 1u, 3u, 4u), 0x11223344u, "GS VRAM pixel should be restored");
            t.Equals(rt.memory().cyclesUntilNextEeTimerInterrupt(), savedNextTimerCycles,
                     "EE Timer activeTimerMask and cyclesUntilNextEeTimerInterrupt should be restored");
            handlerCheck = 0u;
            t.IsTrue(rt.findEeSyscallOverride(0x2Au, handlerCheck) && handlerCheck == 0x00201000u,
                     "EE syscall override and g_eeSyscallOverrideCount should be restored");
            t.Equals(rt.vu0().state().vi[3], static_cast<int32_t>(0x1234), "VU0 VI[3] should be restored");
            t.IsTrue(std::fabs(rt.vu1().state().vf[5][2] - 42.5f) < 1e-4f, "VU1 VF[5].z should be restored");

            const EeSemaphore *restoredSema = rt.eeScheduler().semaphore(semaId);
            const EeEventFlag *restoredFlag = rt.eeScheduler().eventFlag(flagId);
            t.IsTrue(restoredSema != nullptr && restoredSema->count == 2, "EeScheduler semaphore count should be restored");
            t.IsTrue(restoredFlag != nullptr && restoredFlag->bits == 0xA5A5u, "EeScheduler event flag bits should be restored");

            uint32_t restoredIop = 0u;
            t.IsTrue(rt.readIopMemory(iopPtr, &restoredIop, sizeof(restoredIop)), "readIopMemory should succeed after load");
            t.Equals(restoredIop, iopMagic, "IOP RAM contents should be restored");
            t.Equals(s_testExtMagicVal, 0xCAFEBABEu, "SaveStateExtension payload should be restored");

            // Ensure test extension never blocks any subsequent test
            s_testExtCanSave = true;
        });

        tc.Run("sceMc atomic writes stage via .ps2tmp, support O_RDWR partial updates, and leave no .ps2tmp behind", [](TestCase &t)
        {
            ScopedIoPathsRestore restoreIo;
            TestContext test;

            clearContext(test.ctx);
            ps2_stubs::sceMcInit(test.rdram.data(), &test.ctx, nullptr);

            const uint32_t dirAddr = GUEST_STRING_AREA_START + 0x400u;
            const uint32_t fileAddr = GUEST_STRING_AREA_START + 0x500u;
            const uint32_t bufAddr = GUEST_BUFFER_AREA_START + 0x300u;
            writeGuestString(test.rdram.data(), dirAddr, "/SAVEDATA");
            writeGuestString(test.rdram.data(), fileAddr, "/SAVEDATA/save01.dat");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, dirAddr);
            ps2_stubs::sceMcMkdir(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram), 0, "sceMcMkdir should succeed");

            auto readFileStr = [](const std::filesystem::path &p) -> std::string
            {
                std::ifstream in(p, std::ios::binary);
                return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            };

            const std::filesystem::path targetPath = test.paths.mcRoot / "SAVEDATA" / "save01.dat";
            const std::filesystem::path stagingPath = test.paths.mcRoot / "SAVEDATA" / "save01.dat.ps2tmp";

            // 1. Create new save via O_WRONLY | O_CREAT | O_TRUNC -> staged until sceMcClose
            const std::string initialPayload = "AAAABBBBCCCC";
            std::memcpy(test.rdram.data() + bufAddr, initialPayload.data(), initialPayload.size());

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, fileAddr);
            setRegU32(test.ctx, 7, PS2_FIO_WRITE_CREATE_TRUNC);
            ps2_stubs::sceMcOpen(test.rdram.data(), &test.ctx, nullptr);
            const int32_t fd1 = syncMc(test.rdram);
            t.IsTrue(fd1 > 0, "sceMcOpen for write should return a valid descriptor");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd1));
            setRegU32(test.ctx, 5, bufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(initialPayload.size()));
            ps2_stubs::sceMcWrite(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram), static_cast<int32_t>(initialPayload.size()),
                     "sceMcWrite should write full initial payload");

            // While still open, writes live in .ps2tmp and target is not yet published
            t.IsTrue(std::filesystem::exists(stagingPath), "Staged .ps2tmp file should exist while open for write");
            t.IsFalse(std::filesystem::exists(targetPath), "Target file should not appear until sceMcClose commits");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd1));
            ps2_stubs::sceMcClose(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram), 0, "sceMcClose should commit staged file atomically");

            t.IsTrue(std::filesystem::exists(targetPath), "Target file must exist after sceMcClose");
            t.IsFalse(std::filesystem::exists(stagingPath), "No .ps2tmp file may remain after sceMcClose");
            t.Equals(readFileStr(targetPath), initialPayload, "Committed target must contain exact written bytes");
            t.IsFalse(std::filesystem::exists(test.paths.mcRoot / ".backups"),
                      "Initial creation of a non-existent file must not create an empty backup");

            // 2. Partial in-place update via O_RDWR WITHOUT O_TRUNC must copy existing bytes into staging
            const std::string patch = "XXXX";
            std::memcpy(test.rdram.data() + bufAddr, patch.data(), patch.size());

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, fileAddr);
            setRegU32(test.ctx, 7, PS2_FIO_O_RDWR);
            ps2_stubs::sceMcOpen(test.rdram.data(), &test.ctx, nullptr);
            const int32_t fd2 = syncMc(test.rdram);
            t.IsTrue(fd2 > 0, "sceMcOpen O_RDWR without O_TRUNC should succeed");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd2));
            setRegU32(test.ctx, 5, 4u);
            setRegU32(test.ctx, 6, PS2_FIO_SEEK_SET);
            ps2_stubs::sceMcSeek(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram), 4, "sceMcSeek should position at offset 4");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd2));
            setRegU32(test.ctx, 5, bufAddr);
            setRegU32(test.ctx, 6, static_cast<uint32_t>(patch.size()));
            ps2_stubs::sceMcWrite(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram), static_cast<int32_t>(patch.size()),
                     "Partial sceMcWrite should write 4 bytes");

            // Original target must remain untouched until sceMcClose!
            t.Equals(readFileStr(targetPath), initialPayload,
                     "Existing target must stay intact until sceMcClose atomically swaps");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(fd2));
            ps2_stubs::sceMcClose(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram), 0, "sceMcClose should commit partial O_RDWR update");

            t.Equals(readFileStr(targetPath), std::string("AAAAXXXXCCCC"),
                     "Partial O_RDWR update must preserve untouched prefix/suffix bytes");
            t.IsFalse(std::filesystem::exists(stagingPath), "No .ps2tmp may remain after partial O_RDWR commit");

            clearContext(test.ctx);
            ps2_stubs::sceMcEnd(test.rdram.data(), &test.ctx, nullptr);
        });

        tc.Run("sceMc rolling auto-backup preserves exact previous bytes and caps at 5 backups across 7 overwrites", [](TestCase &t)
        {
            ScopedIoPathsRestore restoreIo;
            TestContext test;

            clearContext(test.ctx);
            ps2_stubs::sceMcInit(test.rdram.data(), &test.ctx, nullptr);

            const uint32_t dirAddr = GUEST_STRING_AREA_START + 0x400u;
            const uint32_t fileAddr = GUEST_STRING_AREA_START + 0x500u;
            const uint32_t siblingAddr = GUEST_STRING_AREA_START + 0x600u;
            const uint32_t bufAddr = GUEST_BUFFER_AREA_START + 0x300u;

            writeGuestString(test.rdram.data(), dirAddr, "/BESLES-52237DOTHACK");
            writeGuestString(test.rdram.data(), fileAddr, "/BESLES-52237DOTHACK/slot0.bin");
            writeGuestString(test.rdram.data(), siblingAddr, "/BESLES-52237DOTHACK/other.bin");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, dirAddr);
            ps2_stubs::sceMcMkdir(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram), 0, "sceMcMkdir should create save subdir");

            auto writeMcFile = [&](uint32_t guestPathAddr, const std::string &payload)
            {
                std::memcpy(test.rdram.data() + bufAddr, payload.data(), payload.size());
                clearContext(test.ctx);
                setRegU32(test.ctx, 4, 0u);
                setRegU32(test.ctx, 5, 0u);
                setRegU32(test.ctx, 6, guestPathAddr);
                setRegU32(test.ctx, 7, PS2_FIO_WRITE_CREATE_TRUNC);
                ps2_stubs::sceMcOpen(test.rdram.data(), &test.ctx, nullptr);
                const int32_t fd = syncMc(test.rdram);
                t.IsTrue(fd > 0, "sceMcOpen should succeed");

                clearContext(test.ctx);
                setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
                setRegU32(test.ctx, 5, bufAddr);
                setRegU32(test.ctx, 6, static_cast<uint32_t>(payload.size()));
                ps2_stubs::sceMcWrite(test.rdram.data(), &test.ctx, nullptr);
                t.Equals(syncMc(test.rdram), static_cast<int32_t>(payload.size()), "sceMcWrite should write full payload");

                clearContext(test.ctx);
                setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
                ps2_stubs::sceMcClose(test.rdram.data(), &test.ctx, nullptr);
                t.Equals(syncMc(test.rdram), 0, "sceMcClose should succeed");
            };

            auto readFileStr = [](const std::filesystem::path &p) -> std::string
            {
                std::ifstream in(p, std::ios::binary);
                return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            };

            // Write sibling file twice so it creates 1 backup in the same backup directory
            writeMcFile(siblingAddr, "sibling-v0");
            writeMcFile(siblingAddr, "sibling-v1");

            // Initial write (v0) + 7 overwrites (v1..v7) -> should back up v0..v6 and retain newest 5 (v2..v6)
            writeMcFile(fileAddr, "save-payload-v0");
            for (int rev = 1; rev <= 7; ++rev)
            {
                writeMcFile(fileAddr, "save-payload-v" + std::to_string(rev));
            }

            const std::filesystem::path saveDir = test.paths.mcRoot / "BESLES-52237DOTHACK";
            const std::filesystem::path targetPath = saveDir / "slot0.bin";
            t.Equals(readFileStr(targetPath), std::string("save-payload-v7"),
                     "Final save file should hold the latest 7th overwrite payload");

            // Confirm zero .ps2tmp files remain in saveDir
            for (const auto &entry : std::filesystem::directory_iterator(saveDir))
            {
                const std::string name = entry.path().filename().string();
                t.IsTrue(name.size() < 7u || name.substr(name.size() - 7u) != ".ps2tmp",
                         "No .ps2tmp files should remain in save directory");
            }

            const std::filesystem::path backupDir = test.paths.mcRoot / ".backups" / "BESLES-52237DOTHACK";
            t.IsTrue(std::filesystem::is_directory(backupDir),
                     "Rolling backups directory should mirror relative parent path under <mc0>/.backups");

            std::vector<std::filesystem::path> slot0Backups;
            std::vector<std::filesystem::path> siblingBackups;
            for (const auto &entry : std::filesystem::directory_iterator(backupDir))
            {
                const std::string name = entry.path().filename().string();
                if (name.rfind("slot0.bin.", 0u) == 0u)
                    slot0Backups.push_back(entry.path());
                else if (name.rfind("other.bin.", 0u) == 0u)
                    siblingBackups.push_back(entry.path());
            }

            std::sort(slot0Backups.begin(), slot0Backups.end(),
                      [](const std::filesystem::path &a, const std::filesystem::path &b)
                      { return a.filename().string() < b.filename().string(); });

            t.Equals(slot0Backups.size(), static_cast<size_t>(5u),
                     "Overwriting a save 7 times must cap rolling backups at exactly 5 newest files");
            t.Equals(siblingBackups.size(), static_cast<size_t>(1u),
                     "Pruning slot0.bin backups must not delete sibling file backups");

            for (size_t i = 0u; i < slot0Backups.size(); ++i)
            {
                const std::string expected = "save-payload-v" + std::to_string(i + 2u);
                t.Equals(readFileStr(slot0Backups[i]), expected,
                         "Rolling backup #" + std::to_string(i) + " must retain exact previous save bytes");
            }
            t.Equals(readFileStr(siblingBackups[0]), std::string("sibling-v0"),
                     "Sibling backup must preserve exact previous bytes");

            clearContext(test.ctx);
            ps2_stubs::sceMcEnd(test.rdram.data(), &test.ctx, nullptr);
        });

        tc.Run("sceMcGetDir completely hides .backups and *.ps2tmp files", [](TestCase &t)
        {
            ScopedIoPathsRestore restoreIo;
            TestContext test;

            clearContext(test.ctx);
            ps2_stubs::sceMcInit(test.rdram.data(), &test.ctx, nullptr);

            const uint32_t dirAddr = GUEST_STRING_AREA_START + 0x400u;
            const uint32_t fileAddr = GUEST_STRING_AREA_START + 0x500u;
            const uint32_t liveAddr = GUEST_STRING_AREA_START + 0x600u;
            const uint32_t patternAddr = GUEST_STRING_AREA_START + 0x700u;
            const uint32_t bufAddr = GUEST_BUFFER_AREA_START + 0x300u;

            writeGuestString(test.rdram.data(), dirAddr, "/SAVEDATA");
            writeGuestString(test.rdram.data(), fileAddr, "/SAVEDATA/game.dat");
            writeGuestString(test.rdram.data(), liveAddr, "/SAVEDATA/live.dat");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, dirAddr);
            ps2_stubs::sceMcMkdir(test.rdram.data(), &test.ctx, nullptr);
            t.Equals(syncMc(test.rdram), 0, "sceMcMkdir should succeed");

            // Write game.dat twice so <mcRoot>/.backups/SAVEDATA/game.dat.*.bak exists
            for (int i = 0; i < 2; ++i)
            {
                const std::string data = (i == 0) ? "first" : "second";
                std::memcpy(test.rdram.data() + bufAddr, data.data(), data.size());
                clearContext(test.ctx);
                setRegU32(test.ctx, 4, 0u);
                setRegU32(test.ctx, 5, 0u);
                setRegU32(test.ctx, 6, fileAddr);
                setRegU32(test.ctx, 7, PS2_FIO_WRITE_CREATE_TRUNC);
                ps2_stubs::sceMcOpen(test.rdram.data(), &test.ctx, nullptr);
                const int32_t fd = syncMc(test.rdram);
                clearContext(test.ctx);
                setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
                setRegU32(test.ctx, 5, bufAddr);
                setRegU32(test.ctx, 6, static_cast<uint32_t>(data.size()));
                ps2_stubs::sceMcWrite(test.rdram.data(), &test.ctx, nullptr);
                (void)syncMc(test.rdram);
                clearContext(test.ctx);
                setRegU32(test.ctx, 4, static_cast<uint32_t>(fd));
                ps2_stubs::sceMcClose(test.rdram.data(), &test.ctx, nullptr);
                t.Equals(syncMc(test.rdram), 0, "sceMcClose should succeed");
            }
            t.IsTrue(std::filesystem::is_directory(test.paths.mcRoot / ".backups"),
                     ".backups directory must exist on disk for visibility test");

            // Also plant stray .ps2tmp files and keep a live staged write open
            touchTestFile(test.paths.mcRoot / "stray.ps2tmp");
            touchTestFile(test.paths.mcRoot / "SAVEDATA" / "leftover.ps2tmp");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, 0u);
            setRegU32(test.ctx, 5, 0u);
            setRegU32(test.ctx, 6, liveAddr);
            setRegU32(test.ctx, 7, PS2_FIO_WRITE_CREATE_TRUNC);
            ps2_stubs::sceMcOpen(test.rdram.data(), &test.ctx, nullptr);
            const int32_t liveFd = syncMc(test.rdram);
            t.IsTrue(liveFd > 0, "Open staged file should create live.dat.ps2tmp");
            t.IsTrue(std::filesystem::exists(test.paths.mcRoot / "SAVEDATA" / "live.dat.ps2tmp"),
                     "live.dat.ps2tmp should exist while handle is open");

            auto runGetDir = [&](const std::string &query, std::vector<std::string> &outNames) -> int32_t
            {
                outNames.clear();
                writeGuestString(test.rdram.data(), patternAddr, query);
                clearContext(test.ctx);
                setRegU32(test.ctx, 4, 0u);
                setRegU32(test.ctx, 5, 0u);
                setRegU32(test.ctx, 6, patternAddr);
                setRegU32(test.ctx, 7, 0u);
                setRegU32(test.ctx, 8, 16u);
                setRegU32(test.ctx, 9, GUEST_MC_TABLE_ADDR);
                ps2_stubs::sceMcGetDir(test.rdram.data(), &test.ctx, nullptr);
                const int32_t count = syncMc(test.rdram);
                if (count > 0)
                {
                    const auto *tbl = reinterpret_cast<const SceMcTblGetDir *>(test.rdram.data() + GUEST_MC_TABLE_ADDR);
                    for (int32_t i = 0; i < count; ++i)
                        outNames.emplace_back(tbl[i].entryName);
                }
                return count;
            };

            // Root listing must see only '.', '..', and 'SAVEDATA' (no '.backups', no 'stray.ps2tmp')
            std::vector<std::string> rootNames;
            const int32_t rootCount = runGetDir("/*", rootNames);
            t.Equals(rootCount, 3, "Root sceMcGetDir must return only '.', '..', and 'SAVEDATA'");
            for (const std::string &name : rootNames)
            {
                t.IsTrue(name != ".backups", "sceMcGetDir must never expose .backups");
                t.IsTrue(name.find(".ps2tmp") == std::string::npos, "sceMcGetDir must never expose *.ps2tmp at root");
            }

            // Subdir listing must see only '.', '..', and 'game.dat' (no 'leftover.ps2tmp', no 'live.dat.ps2tmp')
            std::vector<std::string> subNames;
            const int32_t subCount = runGetDir("/SAVEDATA/*", subNames);
            t.Equals(subCount, 3, "Subdir sceMcGetDir must return only '.', '..', and 'game.dat'");
            for (const std::string &name : subNames)
            {
                t.IsTrue(name.find(".ps2tmp") == std::string::npos, "sceMcGetDir must never expose *.ps2tmp in subdirs");
            }

            // Direct queries into /.backups must return kMcResultNoEntry (-4)
            std::vector<std::string> hiddenNames;
            t.Equals(runGetDir("/.backups", hiddenNames), -4, "Direct sceMcGetDir on /.backups must report NoEntry");
            t.Equals(runGetDir("/.backups/*", hiddenNames), -4, "Direct sceMcGetDir on /.backups/* must report NoEntry");

            clearContext(test.ctx);
            setRegU32(test.ctx, 4, static_cast<uint32_t>(liveFd));
            ps2_stubs::sceMcClose(test.rdram.data(), &test.ctx, nullptr);
            (void)syncMc(test.rdram);

            clearContext(test.ctx);
            ps2_stubs::sceMcEnd(test.rdram.data(), &test.ctx, nullptr);
        });
    });
}
