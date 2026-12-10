#include "iop_intrman.h"

#include "../core/iop_cpu.h"
#include "../core/iop_memory.h"
#include "../services/iop_rpc.h"

#include <cstring>

namespace ps2x::iop::detail
{
    IopIntrman::IopIntrman(IopMemory &memory) noexcept
        : m_memory(memory)
    {
    }

    void IopIntrman::reset()
    {
        m_handlers.clear();
        m_enabled.clear();
    }

    bool IopIntrman::dispatchImport(uint16_t ordinal, IopCpuState &cpu, IopGuestExecutor &executor)
    {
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
        case 3:
            setV0(0u);
            return true;
        case 4: // RegisterIntrHandler
            m_handlers[static_cast<int>(a0)] = {a2, a3, cpu.gpr[28]};
            setV0(0u);
            return true;
        case 5: // ReleaseIntrHandler
            m_handlers.erase(static_cast<int>(a0));
            setV0(0u);
            return true;
        case 6: // EnableIntr
            m_enabled[static_cast<int>(a0)] = true;
            if (a0 < 32u)
                m_memory.setInterruptMask(m_memory.interruptMask() | (1u << a0));
            setV0(0u);
            return true;
        case 7: // DisableIntr
            if (a1 != 0u)
                m_memory.write32(a1, a0);
            if (a0 < 32u)
                m_memory.setInterruptMask(m_memory.interruptMask() & ~(1u << a0));
            m_enabled[static_cast<int>(a0)] = false;
            setV0(0u);
            return true;
        case 8: // CpuDisableIntr
            m_memory.setInterruptControl(0u);
            setV0(0u);
            return true;
        case 9: // CpuEnableIntr
            m_memory.setInterruptControl(1u);
            setV0(0u);
            return true;
        case 14:
            setV0(a0 != 0u
                      ? executor.executeGuestFunctionWithBudget(a0, a1, a2, a3, 0u, cpu.gpr[28], 100000u)
                      : 0u);
            return true;
        case 15:
        case 16:
        case 23:
        case 24:
        case 25:
        case 28:
        case 30:
            setV0(0u);
            return true;
        case 17:
            if (a0 != 0u)
                m_memory.write32(a0, m_memory.interruptControl());
            m_memory.setInterruptControl(0u);
            setV0(0u);
            return true;
        case 18:
            m_memory.setInterruptControl(a0 != 0u ? 1u : 0u);
            setV0(0u);
            return true;
        default:
            return false;
        }
    }

    bool IopIntrman::dispatchInterrupt(int irq, IopGuestExecutor &executor) const
    {
        const auto enabled = m_enabled.find(irq);
        if (enabled == m_enabled.end() || !enabled->second)
            return false;
        const auto handler = m_handlers.find(irq);
        if (handler == m_handlers.end() || handler->second.function == 0u)
            return false;

        (void)executor.executeGuestFunctionWithBudget(handler->second.function,
                                                      handler->second.argument,
                                                      0u,
                                                      0u,
                                                      0u,
                                                      handler->second.gp,
                                                      100000u);
        return true;
    }

    void IopIntrman::saveState(std::vector<uint8_t> &out) const
    {
        auto appendPod = [&](const auto &v)
        {
            const auto *p = reinterpret_cast<const uint8_t *>(&v);
            out.insert(out.end(), p, p + sizeof(v));
        };

        constexpr uint32_t kVersion = 1u;
        appendPod(kVersion);

        const uint32_t handlerCount = static_cast<uint32_t>(m_handlers.size());
        appendPod(handlerCount);
        for (const auto &[irq, h] : m_handlers)
        {
            const int32_t k = static_cast<int32_t>(irq);
            appendPod(k);
            appendPod(h.function);
            appendPod(h.argument);
            appendPod(h.gp);
        }

        const uint32_t enabledCount = static_cast<uint32_t>(m_enabled.size());
        appendPod(enabledCount);
        for (const auto &[irq, en] : m_enabled)
        {
            const int32_t k = static_cast<int32_t>(irq);
            const uint8_t v = en ? 1u : 0u;
            appendPod(k);
            appendPod(v);
        }
    }

    bool IopIntrman::loadState(const uint8_t *data, size_t size, size_t &offset)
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

        uint32_t version = 0u;
        uint32_t handlerCount = 0u;
        if (!readPod(version) || version != 1u || !readPod(handlerCount) || handlerCount > 4096u)
            return false;

        std::map<int, Handler> handlers;
        for (uint32_t i = 0u; i < handlerCount; ++i)
        {
            int32_t irq = 0;
            Handler h{};
            if (!readPod(irq) || !readPod(h.function) || !readPod(h.argument) || !readPod(h.gp))
                return false;
            handlers[static_cast<int>(irq)] = h;
        }

        uint32_t enabledCount = 0u;
        if (!readPod(enabledCount) || enabledCount > 4096u)
            return false;

        std::map<int, bool> enabled;
        for (uint32_t i = 0u; i < enabledCount; ++i)
        {
            int32_t irq = 0;
            uint8_t v = 0u;
            if (!readPod(irq) || !readPod(v))
                return false;
            enabled[static_cast<int>(irq)] = (v != 0u);
        }

        m_handlers = std::move(handlers);
        m_enabled = std::move(enabled);
        offset = cursor;
        return true;
    }
}
