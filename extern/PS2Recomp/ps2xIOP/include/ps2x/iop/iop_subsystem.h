#pragma once

#include "ps2x/iop/iop_host.h"
#include "ps2x/iop/iop_types.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace ps2x::iop
{
    class IopSubsystem
    {
    public:
        explicit IopSubsystem(IopHost &host);
        ~IopSubsystem();

        IopSubsystem(const IopSubsystem &) = delete;
        IopSubsystem &operator=(const IopSubsystem &) = delete;
        IopSubsystem(IopSubsystem &&) noexcept;
        IopSubsystem &operator=(IopSubsystem &&) noexcept;

        void reset();

        [[nodiscard]] ModuleLoadResult loadModule(std::string_view path, const void *arguments = nullptr, uint32_t argumentSize = 0);
        [[nodiscard]] ModuleLoadResult loadModuleBuffer(uint32_t guestAddress, const void *arguments = nullptr, uint32_t argumentSize = 0);
        [[nodiscard]] bool stopModule(int32_t moduleId, int32_t *result = nullptr);
        void runEeCycles(uint64_t eeCycles) noexcept;

        [[nodiscard]] RpcAbi selectRpcAbi(const RpcAbiRequest &request) const;
        [[nodiscard]] bool canBindRpc(uint32_t sid) const noexcept;
        [[nodiscard]] RpcResult handleRpc(const RpcRequest &request);
        void onSifTransfer(const SifTransfer &transfer);

        // Physical IOP RAM access shared by the emulator, SIF DMA, and HLE services. Addresses are IOP addresses.
        [[nodiscard]] uint32_t allocateMemory(uint32_t size, uint32_t alignment = 16u);
        [[nodiscard]] bool freeMemory(uint32_t address);
        [[nodiscard]] bool readMemory(uint32_t address, void *destination, size_t size) const;
        [[nodiscard]] bool writeMemory(uint32_t address, const void *source, size_t size);
        [[nodiscard]] bool zeroMemory(uint32_t address, size_t size);
        [[nodiscard]] bool isMemoryRange(uint32_t address, size_t size) const;

        [[nodiscard]] DebugSnapshot debugSnapshot() const;

        struct Spu2Stats
        {
            uint32_t activeVoices = 0;
            uint64_t keyOnCount = 0;
            uint64_t dmaWriteBytes = 0;
            uint64_t autoDmaBytes = 0;
            int32_t peakL = 0;
            int32_t peakR = 0;
            uint8_t reverbActiveMask = 0u;  // bit0/1 = Core 0/1 reverb ran; bit2/3 = Core 0/1 ATTR bit7 write-enabled
            int32_t reverbWetPeakL = 0;     // max |wetL| post-EVOL since last takeStats()
            int32_t reverbWetPeakR = 0;     // max |wetR| post-EVOL since last takeStats()
        };
        size_t renderSpu2Audio(int16_t *stereoOut, size_t frameCount);
        [[nodiscard]] size_t bufferedSpu2Frames() const noexcept;
        size_t dropOldestSpu2Frames(size_t count, size_t fadeSamples = 48u) noexcept;
        [[nodiscard]] Spu2Stats takeSpu2Stats();

        void saveState(std::vector<uint8_t> &out) const;
        [[nodiscard]] bool loadState(const uint8_t *data, size_t size, size_t &offset);

    private:
        class Impl;
        std::unique_ptr<Impl> m_impl;
    };
}
