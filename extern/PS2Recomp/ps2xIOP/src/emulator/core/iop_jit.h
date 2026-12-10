#pragma once

#include "iop_cpu.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace ps2x::iop::detail
{
    class IopMemory;

    class IopJit
    {
    public:
        enum class ExitReason : uint32_t
        {
            BudgetExhausted = 0,
            CacheMiss = 1,
            SlowInstruction = 2,
        };

        struct Slot
        {
            uint32_t virtualPc = UINT32_MAX;
            uint32_t gen32 = 0u;
            void *codePtr = nullptr;
        };

        struct SharedState
        {
            uint8_t *ramBase = nullptr;
            uint8_t *ownedBase = nullptr;
            uint64_t *codeLineMask = nullptr;
            Slot *blockCache = nullptr;
            uint32_t codeGen32 = 1u;
            uint32_t outReason = 0u;
        };

        explicit IopJit(IopMemory &memory);
        ~IopJit();

        IopJit(const IopJit &) = delete;
        IopJit &operator=(const IopJit &) = delete;

        void reset();
        [[nodiscard]] bool isEnabled() const noexcept { return m_enabled; }
        [[nodiscard]] uint32_t run(IopCpuState &cpu, uint32_t budget, ExitReason &outReason);
        [[nodiscard]] bool compileAt(uint32_t virtualPc);

    private:
        static constexpr size_t kBlockCacheCount = 8192u;
        static constexpr size_t kArenaSize = 4u * 1024u * 1024u;

        void resetArena();
        void buildTrampoline();
        [[nodiscard]] static bool canCompileOpcode(uint32_t insn, uint32_t nextInsn) noexcept;

        IopMemory &m_memory;
        bool m_enabled = false;
        uint8_t *m_arena = nullptr;
        size_t m_cursor = 0u;
        size_t m_blocksStart = 0u;
        uint64_t m_lastMemCodeGen = 0u;
        SharedState m_state{};
        std::array<Slot, kBlockCacheCount> m_blockCache{};
        using RunTrampolineFn = uint32_t (*)(IopCpuState *cpu, SharedState *rt, uint32_t budget);
        RunTrampolineFn m_trampoline = nullptr;
    };
}
