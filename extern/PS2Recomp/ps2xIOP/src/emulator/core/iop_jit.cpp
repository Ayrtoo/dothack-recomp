#include "iop_jit.h"

#include "iop_memory.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <vector>

#if defined(_WIN32) && (defined(_M_X64) || defined(__x86_64__))
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#define PS2X_IOP_HAS_X64_JIT 1
#else
#define PS2X_IOP_HAS_X64_JIT 0
#endif

namespace ps2x::iop::detail
{
#if PS2X_IOP_HAS_X64_JIT
    namespace
    {
        static_assert(sizeof(bool) == 1, "x64 JIT assumes 1-byte bool");
        static_assert(sizeof(IopJit::Slot) == 16, "x64 JIT assumes 16-byte Slot");
        static_assert(offsetof(IopJit::Slot, virtualPc) == 0);
        static_assert(offsetof(IopJit::Slot, gen32) == 4);
        static_assert(offsetof(IopJit::Slot, codePtr) == 8);
        static_assert(IopMemory::RamSize == 0x200000u);
        static_assert(IopMemory::CodeLineShift == 8u);

        constexpr int32_t kOffGpr = static_cast<int32_t>(offsetof(IopCpuState, gpr));
        constexpr int32_t kOffHi = static_cast<int32_t>(offsetof(IopCpuState, hi));
        constexpr int32_t kOffLo = static_cast<int32_t>(offsetof(IopCpuState, lo));
        constexpr int32_t kOffPc = static_cast<int32_t>(offsetof(IopCpuState, pc));
        constexpr int32_t kOffPendingLoadReg = static_cast<int32_t>(offsetof(IopCpuState, pendingLoadReg));
        constexpr int32_t kOffPendingLoadValue = static_cast<int32_t>(offsetof(IopCpuState, pendingLoadValue));
        constexpr int32_t kOffPendingLoad = static_cast<int32_t>(offsetof(IopCpuState, pendingLoad));
        constexpr int32_t kOffBranchPending = static_cast<int32_t>(offsetof(IopCpuState, branchPending));
        constexpr int32_t kOffBranchTarget = static_cast<int32_t>(offsetof(IopCpuState, branchTarget));

        constexpr int32_t kOffRtRamBase = static_cast<int32_t>(offsetof(IopJit::SharedState, ramBase));
        constexpr int32_t kOffRtOwnedBase = static_cast<int32_t>(offsetof(IopJit::SharedState, ownedBase));
        constexpr int32_t kOffRtCodeMask = static_cast<int32_t>(offsetof(IopJit::SharedState, codeLineMask));
        constexpr int32_t kOffRtBlockCache = static_cast<int32_t>(offsetof(IopJit::SharedState, blockCache));
        constexpr int32_t kOffRtCodeGen32 = static_cast<int32_t>(offsetof(IopJit::SharedState, codeGen32));
        constexpr int32_t kOffRtOutReason = static_cast<int32_t>(offsetof(IopJit::SharedState, outReason));

        constexpr size_t kMaxBlockInsn = 24u;
        constexpr size_t kReserveTailBytes = 16384u;

        enum Reg : int
        {
            RAX = 0,
            RCX = 1,
            RDX = 2,
            RBX = 3,
            RSP = 4,
            RBP = 5,
            RSI = 6,
            RDI = 7,
            R8 = 8,
            R9 = 9,
            R10 = 10,
            R11 = 11,
            R12 = 12,
            R13 = 13,
            R14 = 14,
            R15 = 15,
        };

        // Pinned registers inside compiled code:
        // RBX = IopCpuState*
        // RBP = uint8_t* ramBase
        // R12 = uint8_t* ownedBase
        // R13 = uint64_t* codeLineMask
        // R14D = remaining budget
        // R15D = deferred load value (valid when compile-time deferredReg != 0)
        // RDI = IopJit::SharedState*

        struct Asm
        {
            uint8_t *base = nullptr;
            size_t pos = 0;

            uint8_t *cur() const noexcept { return base + pos; }

            void emit8(uint8_t b) noexcept { base[pos++] = b; }

            void emit32(uint32_t v) noexcept
            {
                std::memcpy(base + pos, &v, 4);
                pos += 4;
            }

            void emitRex(bool w, int reg, int idx, int rm, bool force = false) noexcept
            {
                const uint8_t rex = static_cast<uint8_t>(
                    0x40 | (w ? 8 : 0) | ((reg & 8) ? 4 : 0) | ((idx & 8) ? 2 : 0) | ((rm & 8) ? 1 : 0));
                if (rex != 0x40 || force)
                    emit8(rex);
            }

            void emitModRmDisp(int reg, int baseReg, int32_t disp) noexcept
            {
                const int low = baseReg & 7;
                if (disp == 0 && low != 5)
                {
                    emit8(static_cast<uint8_t>(((reg & 7) << 3) | low));
                    if (low == 4)
                        emit8(0x24);
                }
                else if (disp >= -128 && disp <= 127)
                {
                    emit8(static_cast<uint8_t>(0x40 | ((reg & 7) << 3) | low));
                    if (low == 4)
                        emit8(0x24);
                    emit8(static_cast<uint8_t>(static_cast<int8_t>(disp)));
                }
                else
                {
                    emit8(static_cast<uint8_t>(0x80 | ((reg & 7) << 3) | low));
                    if (low == 4)
                        emit8(0x24);
                    emit32(static_cast<uint32_t>(disp));
                }
            }

            void emitModRmIdx0(int reg, int baseReg, int idxReg) noexcept
            {
                const int lowBase = baseReg & 7;
                const uint8_t sib = static_cast<uint8_t>(((idxReg & 7) << 3) | lowBase);
                if (lowBase == 5)
                {
                    emit8(static_cast<uint8_t>(0x44 | ((reg & 7) << 3)));
                    emit8(sib);
                    emit8(0x00);
                }
                else
                {
                    emit8(static_cast<uint8_t>(0x04 | ((reg & 7) << 3)));
                    emit8(sib);
                }
            }

            void emitModRmIdxDisp8(int reg, int baseReg, int idxReg, int8_t disp) noexcept
            {
                const uint8_t sib = static_cast<uint8_t>(((idxReg & 7) << 3) | (baseReg & 7));
                emit8(static_cast<uint8_t>(0x44 | ((reg & 7) << 3)));
                emit8(sib);
                emit8(static_cast<uint8_t>(disp));
            }

            void push64(int r) noexcept
            {
                emitRex(false, 0, 0, r);
                emit8(static_cast<uint8_t>(0x50 + (r & 7)));
            }

            void pop64(int r) noexcept
            {
                emitRex(false, 0, 0, r);
                emit8(static_cast<uint8_t>(0x58 + (r & 7)));
            }

            void ret() noexcept { emit8(0xC3); }

            void mov_r32_r32(int dst, int src) noexcept
            {
                emitRex(false, src, 0, dst);
                emit8(0x89);
                emit8(static_cast<uint8_t>(0xC0 | ((src & 7) << 3) | (dst & 7)));
            }

            void mov_r64_r64(int dst, int src) noexcept
            {
                emitRex(true, src, 0, dst);
                emit8(0x89);
                emit8(static_cast<uint8_t>(0xC0 | ((src & 7) << 3) | (dst & 7)));
            }

            void movsxd_r64_r32(int dst, int src) noexcept
            {
                emitRex(true, dst, 0, src);
                emit8(0x63);
                emit8(static_cast<uint8_t>(0xC0 | ((dst & 7) << 3) | (src & 7)));
            }

            void mov_r32_imm32(int dst, uint32_t imm) noexcept
            {
                if (imm == 0u)
                {
                    xor_r32_r32(dst, dst);
                    return;
                }
                emitRex(false, 0, 0, dst);
                emit8(static_cast<uint8_t>(0xB8 + (dst & 7)));
                emit32(imm);
            }

            void mov_r32_m32(int dst, int baseReg, int32_t disp) noexcept
            {
                emitRex(false, dst, 0, baseReg);
                emit8(0x8B);
                emitModRmDisp(dst, baseReg, disp);
            }

            void mov_r64_m64(int dst, int baseReg, int32_t disp) noexcept
            {
                emitRex(true, dst, 0, baseReg);
                emit8(0x8B);
                emitModRmDisp(dst, baseReg, disp);
            }

            void mov_m32_r32(int baseReg, int32_t disp, int src) noexcept
            {
                emitRex(false, src, 0, baseReg);
                emit8(0x89);
                emitModRmDisp(src, baseReg, disp);
            }

            void mov_m32_imm32(int baseReg, int32_t disp, uint32_t imm) noexcept
            {
                emitRex(false, 0, 0, baseReg);
                emit8(0xC7);
                emitModRmDisp(0, baseReg, disp);
                emit32(imm);
            }

            void mov_m8_imm8(int baseReg, int32_t disp, uint8_t imm) noexcept
            {
                emitRex(false, 0, 0, baseReg);
                emit8(0xC6);
                emitModRmDisp(0, baseReg, disp);
                emit8(imm);
            }

            void mov_r32_idx(int dst, int baseReg, int idxReg) noexcept
            {
                emitRex(false, dst, idxReg, baseReg);
                emit8(0x8B);
                emitModRmIdx0(dst, baseReg, idxReg);
            }

            void movsx8_r32_idx(int dst, int baseReg, int idxReg) noexcept
            {
                emitRex(false, dst, idxReg, baseReg);
                emit8(0x0F);
                emit8(0xBE);
                emitModRmIdx0(dst, baseReg, idxReg);
            }

            void movzx8_r32_idx(int dst, int baseReg, int idxReg) noexcept
            {
                emitRex(false, dst, idxReg, baseReg);
                emit8(0x0F);
                emit8(0xB6);
                emitModRmIdx0(dst, baseReg, idxReg);
            }

            void movsx16_r32_idx(int dst, int baseReg, int idxReg) noexcept
            {
                emitRex(false, dst, idxReg, baseReg);
                emit8(0x0F);
                emit8(0xBF);
                emitModRmIdx0(dst, baseReg, idxReg);
            }

            void movzx16_r32_idx(int dst, int baseReg, int idxReg) noexcept
            {
                emitRex(false, dst, idxReg, baseReg);
                emit8(0x0F);
                emit8(0xB7);
                emitModRmIdx0(dst, baseReg, idxReg);
            }

            void mov_idx_r32(int baseReg, int idxReg, int src) noexcept
            {
                emitRex(false, src, idxReg, baseReg);
                emit8(0x89);
                emitModRmIdx0(src, baseReg, idxReg);
            }

            void mov16_idx_r16(int baseReg, int idxReg, int src) noexcept
            {
                emit8(0x66);
                emitRex(false, src, idxReg, baseReg);
                emit8(0x89);
                emitModRmIdx0(src, baseReg, idxReg);
            }

            void mov8_idx_r8(int baseReg, int idxReg, int src) noexcept
            {
                emitRex(false, src, idxReg, baseReg, src >= 4 && src <= 7);
                emit8(0x88);
                emitModRmIdx0(src, baseReg, idxReg);
            }

            void mov8_idx_imm8(int baseReg, int idxReg, uint8_t imm) noexcept
            {
                emitRex(false, 0, idxReg, baseReg);
                emit8(0xC6);
                emitModRmIdx0(0, baseReg, idxReg);
                emit8(imm);
            }

            void mov16_idx_imm16(int baseReg, int idxReg, uint16_t imm) noexcept
            {
                emit8(0x66);
                emitRex(false, 0, idxReg, baseReg);
                emit8(0xC7);
                emitModRmIdx0(0, baseReg, idxReg);
                emit8(static_cast<uint8_t>(imm & 0xFFu));
                emit8(static_cast<uint8_t>(imm >> 8u));
            }

            void mov32_idx_imm32(int baseReg, int idxReg, uint32_t imm) noexcept
            {
                emitRex(false, 0, idxReg, baseReg);
                emit8(0xC7);
                emitModRmIdx0(0, baseReg, idxReg);
                emit32(imm);
            }

            void xor_r32_r32(int dst, int src) noexcept
            {
                emitRex(false, src, 0, dst);
                emit8(0x31);
                emit8(static_cast<uint8_t>(0xC0 | ((src & 7) << 3) | (dst & 7)));
            }

            void add_r32_r32(int dst, int src) noexcept
            {
                emitRex(false, src, 0, dst);
                emit8(0x01);
                emit8(static_cast<uint8_t>(0xC0 | ((src & 7) << 3) | (dst & 7)));
            }

            void add_r32_m32(int dst, int baseReg, int32_t disp) noexcept
            {
                emitRex(false, dst, 0, baseReg);
                emit8(0x03);
                emitModRmDisp(dst, baseReg, disp);
            }

            void sub_r32_r32(int dst, int src) noexcept
            {
                emitRex(false, src, 0, dst);
                emit8(0x29);
                emit8(static_cast<uint8_t>(0xC0 | ((src & 7) << 3) | (dst & 7)));
            }

            void sub_r32_m32(int dst, int baseReg, int32_t disp) noexcept
            {
                emitRex(false, dst, 0, baseReg);
                emit8(0x2B);
                emitModRmDisp(dst, baseReg, disp);
            }

            void and_r32_r32(int dst, int src) noexcept
            {
                emitRex(false, src, 0, dst);
                emit8(0x21);
                emit8(static_cast<uint8_t>(0xC0 | ((src & 7) << 3) | (dst & 7)));
            }

            void and_r32_m32(int dst, int baseReg, int32_t disp) noexcept
            {
                emitRex(false, dst, 0, baseReg);
                emit8(0x23);
                emitModRmDisp(dst, baseReg, disp);
            }

            void or_r32_r32(int dst, int src) noexcept
            {
                emitRex(false, src, 0, dst);
                emit8(0x09);
                emit8(static_cast<uint8_t>(0xC0 | ((src & 7) << 3) | (dst & 7)));
            }

            void or_r32_m32(int dst, int baseReg, int32_t disp) noexcept
            {
                emitRex(false, dst, 0, baseReg);
                emit8(0x0B);
                emitModRmDisp(dst, baseReg, disp);
            }

            void xor_r32_m32(int dst, int baseReg, int32_t disp) noexcept
            {
                emitRex(false, dst, 0, baseReg);
                emit8(0x33);
                emitModRmDisp(dst, baseReg, disp);
            }

            void not_r32(int dst) noexcept
            {
                emitRex(false, 0, 0, dst);
                emit8(0xF7);
                emit8(static_cast<uint8_t>(0xD0 | (dst & 7)));
            }

            void add_r32_imm32(int dst, int32_t imm) noexcept
            {
                emitRex(false, 0, 0, dst);
                if (imm >= -128 && imm <= 127)
                {
                    emit8(0x83);
                    emit8(static_cast<uint8_t>(0xC0 | (dst & 7)));
                    emit8(static_cast<uint8_t>(static_cast<int8_t>(imm)));
                }
                else
                {
                    emit8(0x81);
                    emit8(static_cast<uint8_t>(0xC0 | (dst & 7)));
                    emit32(static_cast<uint32_t>(imm));
                }
            }

            void and_r32_imm32(int dst, uint32_t imm) noexcept
            {
                emitRex(false, 0, 0, dst);
                emit8(0x81);
                emit8(static_cast<uint8_t>(0xE0 | (dst & 7)));
                emit32(imm);
            }

            void or_r32_imm32(int dst, uint32_t imm) noexcept
            {
                emitRex(false, 0, 0, dst);
                emit8(0x81);
                emit8(static_cast<uint8_t>(0xC8 | (dst & 7)));
                emit32(imm);
            }

            void xor_r32_imm32(int dst, uint32_t imm) noexcept
            {
                emitRex(false, 0, 0, dst);
                emit8(0x81);
                emit8(static_cast<uint8_t>(0xF0 | (dst & 7)));
                emit32(imm);
            }

            void shl_r32_imm8(int dst, uint8_t sa) noexcept
            {
                if (sa == 0u)
                    return;
                emitRex(false, 0, 0, dst);
                emit8(0xC1);
                emit8(static_cast<uint8_t>(0xE0 | (dst & 7)));
                emit8(sa & 31u);
            }

            void shr_r32_imm8(int dst, uint8_t sa) noexcept
            {
                if (sa == 0u)
                    return;
                emitRex(false, 0, 0, dst);
                emit8(0xC1);
                emit8(static_cast<uint8_t>(0xE8 | (dst & 7)));
                emit8(sa & 31u);
            }

            void sar_r32_imm8(int dst, uint8_t sa) noexcept
            {
                if (sa == 0u)
                    return;
                emitRex(false, 0, 0, dst);
                emit8(0xC1);
                emit8(static_cast<uint8_t>(0xF8 | (dst & 7)));
                emit8(sa & 31u);
            }

            void shr_r64_imm8(int dst, uint8_t sa) noexcept
            {
                emitRex(true, 0, 0, dst);
                emit8(0xC1);
                emit8(static_cast<uint8_t>(0xE8 | (dst & 7)));
                emit8(sa & 63u);
            }

            void shl_r32_cl(int dst) noexcept
            {
                emitRex(false, 0, 0, dst);
                emit8(0xD3);
                emit8(static_cast<uint8_t>(0xE0 | (dst & 7)));
            }

            void shr_r32_cl(int dst) noexcept
            {
                emitRex(false, 0, 0, dst);
                emit8(0xD3);
                emit8(static_cast<uint8_t>(0xE8 | (dst & 7)));
            }

            void sar_r32_cl(int dst) noexcept
            {
                emitRex(false, 0, 0, dst);
                emit8(0xD3);
                emit8(static_cast<uint8_t>(0xF8 | (dst & 7)));
            }

            void cmp_r32_r32(int lhs, int rhs) noexcept
            {
                emitRex(false, rhs, 0, lhs);
                emit8(0x39);
                emit8(static_cast<uint8_t>(0xC0 | ((rhs & 7) << 3) | (lhs & 7)));
            }

            void cmp_r32_m32(int lhs, int baseReg, int32_t disp) noexcept
            {
                emitRex(false, lhs, 0, baseReg);
                emit8(0x3B);
                emitModRmDisp(lhs, baseReg, disp);
            }

            void cmp_r32_imm32(int lhs, int32_t imm) noexcept
            {
                emitRex(false, 0, 0, lhs);
                if (imm >= -128 && imm <= 127)
                {
                    emit8(0x83);
                    emit8(static_cast<uint8_t>(0xF8 | (lhs & 7)));
                    emit8(static_cast<uint8_t>(static_cast<int8_t>(imm)));
                }
                else
                {
                    emit8(0x81);
                    emit8(static_cast<uint8_t>(0xF8 | (lhs & 7)));
                    emit32(static_cast<uint32_t>(imm));
                }
            }

            void test_r32_r32(int a, int b) noexcept
            {
                emitRex(false, b, 0, a);
                emit8(0x85);
                emit8(static_cast<uint8_t>(0xC0 | ((b & 7) << 3) | (a & 7)));
            }

            void test_r32_imm8_low(int a, uint8_t mask) noexcept
            {
                emitRex(false, 0, 0, a, a >= 4 && a <= 7);
                emit8(0xF6);
                emit8(static_cast<uint8_t>(0xC0 | (a & 7)));
                emit8(mask);
            }

            void setcc_al(uint8_t cc) noexcept
            {
                emit8(0x0F);
                emit8(static_cast<uint8_t>(0x90 | cc));
                emit8(0xC0);
                emit8(0x0F);
                emit8(0xB6);
                emit8(0xC0);
            }

            void cmovs_r32_r32(int dst, int src) noexcept
            {
                emitRex(false, dst, 0, src);
                emit8(0x0F);
                emit8(0x48);
                emit8(static_cast<uint8_t>(0xC0 | ((dst & 7) << 3) | (src & 7)));
            }

            void bt_m32_r32(int baseReg, int bitReg) noexcept
            {
                emitRex(false, bitReg, 0, baseReg);
                emit8(0x0F);
                emit8(0xA3);
                emitModRmDisp(bitReg, baseReg, 0);
            }

            void inc_r32(int r) noexcept
            {
                emitRex(false, 0, 0, r);
                emit8(0xFF);
                emit8(static_cast<uint8_t>(0xC0 | (r & 7)));
            }

            void dec_r32(int r) noexcept
            {
                emitRex(false, 0, 0, r);
                emit8(0xFF);
                emit8(static_cast<uint8_t>(0xC8 | (r & 7)));
            }

            void sub_rsp_imm8(uint8_t imm) noexcept
            {
                emitRex(true, 0, 0, RSP);
                emit8(0x83);
                emit8(0xEC);
                emit8(imm);
            }

            void add_rsp_imm8(uint8_t imm) noexcept
            {
                emitRex(true, 0, 0, RSP);
                emit8(0x83);
                emit8(0xC4);
                emit8(imm);
            }

            void imul_r64_r64(int src) noexcept
            {
                emitRex(true, 0, 0, src);
                emit8(0xF7);
                emit8(static_cast<uint8_t>(0xE8 | (src & 7)));
            }

            void mul_r64_r64(int src) noexcept
            {
                emitRex(true, 0, 0, src);
                emit8(0xF7);
                emit8(static_cast<uint8_t>(0xE0 | (src & 7)));
            }

            void cdq() noexcept { emit8(0x99); }

            void idiv_r32(int src) noexcept
            {
                emitRex(false, 0, 0, src);
                emit8(0xF7);
                emit8(static_cast<uint8_t>(0xF8 | (src & 7)));
            }

            void div_r32(int src) noexcept
            {
                emitRex(false, 0, 0, src);
                emit8(0xF7);
                emit8(static_cast<uint8_t>(0xF0 | (src & 7)));
            }

            size_t jmpRel32Placeholder() noexcept
            {
                emit8(0xE9);
                const size_t dispPos = pos;
                emit32(0u);
                return dispPos;
            }

            void jmpTo(size_t targetOffset) noexcept
            {
                const size_t dispPos = jmpRel32Placeholder();
                patchRel32(dispPos, targetOffset);
            }

            size_t jccRel32Placeholder(uint8_t cc) noexcept
            {
                emit8(0x0F);
                emit8(static_cast<uint8_t>(0x80 | cc));
                const size_t dispPos = pos;
                emit32(0u);
                return dispPos;
            }

            void patchRel32(size_t dispPos, size_t targetOffset) noexcept
            {
                const intptr_t diff = static_cast<intptr_t>(targetOffset) - static_cast<intptr_t>(dispPos + 4u);
                const int32_t rel = static_cast<int32_t>(diff);
                std::memcpy(base + dispPos, &rel, 4);
            }
        };

        // x86 condition codes
        constexpr uint8_t CC_B = 0x02;
        constexpr uint8_t CC_AE = 0x03;
        constexpr uint8_t CC_E = 0x04;
        constexpr uint8_t CC_NE = 0x05;
        constexpr uint8_t CC_S = 0x08;
        constexpr uint8_t CC_NS = 0x09;
        constexpr uint8_t CC_L = 0x0C;
        constexpr uint8_t CC_GE = 0x0D;
        constexpr uint8_t CC_LE = 0x0E;
        constexpr uint8_t CC_G = 0x0F;

        bool isBranchOrJump(uint32_t insn) noexcept
        {
            const uint32_t op = insn >> 26u;
            if (op == 0x00u)
            {
                const uint32_t funct = insn & 63u;
                return funct == 0x08u || funct == 0x09u;
            }
            return op == 0x01u || (op >= 0x02u && op <= 0x07u);
        }

        bool isSupportedNonBranch(uint32_t insn) noexcept
        {
            const uint32_t op = insn >> 26u;
            switch (op)
            {
            case 0x00u:
            {
                const uint32_t funct = insn & 63u;
                switch (funct)
                {
                case 0x00u:
                case 0x02u:
                case 0x03u:
                case 0x04u:
                case 0x06u:
                case 0x07u:
                case 0x10u:
                case 0x11u:
                case 0x12u:
                case 0x13u:
                case 0x18u:
                case 0x19u:
                case 0x1Au:
                case 0x1Bu:
                case 0x21u:
                case 0x23u:
                case 0x24u:
                case 0x25u:
                case 0x26u:
                case 0x27u:
                case 0x2Au:
                case 0x2Bu:
                    return true;
                default:
                    return false;
                }
            }
            case 0x09u:
            case 0x0Au:
            case 0x0Bu:
            case 0x0Cu:
            case 0x0Du:
            case 0x0Eu:
            case 0x0Fu:
            case 0x20u:
            case 0x21u:
            case 0x23u:
            case 0x24u:
            case 0x25u:
            case 0x28u:
            case 0x29u:
            case 0x2Bu:
                return true;
            default:
                return false;
            }
        }

        bool isSupportedBranch(uint32_t insn) noexcept
        {
            const uint32_t op = insn >> 26u;
            if (op == 0x00u)
            {
                const uint32_t funct = insn & 63u;
                return funct == 0x08u || funct == 0x09u;
            }
            if (op == 0x01u)
            {
                const uint32_t rt = (insn >> 16u) & 31u;
                return rt == 0x00u || rt == 0x01u || rt == 0x10u || rt == 0x11u;
            }
            return op >= 0x02u && op <= 0x07u;
        }

        struct ColdFixup
        {
            size_t jccDispPos = 0;
            uint32_t pc = 0;
            int deferredReg = 0;
            bool isBudget = false;
            bool isDelaySlot = false;
            bool needIncBudget = false;
        };

        void emitGprLoad(Asm &a, int dstReg, uint32_t mipsReg) noexcept
        {
            if (mipsReg == 0u)
                a.xor_r32_r32(dstReg, dstReg);
            else
                a.mov_r32_m32(dstReg, RBX, kOffGpr + static_cast<int32_t>(mipsReg * 4u));
        }

        void emitCommitDeferred(Asm &a, int &deferredReg, uint32_t writtenReg) noexcept
        {
            if (deferredReg != 0)
            {
                if (static_cast<uint32_t>(deferredReg) != writtenReg)
                    a.mov_m32_r32(RBX, kOffGpr + deferredReg * 4, R15);
                deferredReg = 0;
            }
        }

        // Emits non-branch supported instruction. Returns true cleanly; sets deferredReg appropriately.
        void emitNonBranch(Asm &a, uint32_t pc, uint32_t insn, int &deferredReg, bool inDelaySlot, std::vector<ColdFixup> &fixups)
        {
            const uint32_t op = insn >> 26u;
            const uint32_t rs = (insn >> 21u) & 31u;
            const uint32_t rt = (insn >> 16u) & 31u;
            const uint32_t rd = (insn >> 11u) & 31u;
            const uint32_t sa = (insn >> 6u) & 31u;
            const uint32_t funct = insn & 63u;
            const uint32_t imm = insn & 0xFFFFu;
            const int32_t simm = static_cast<int16_t>(imm);

            auto writeSync = [&](uint32_t dstReg, int srcHostReg)
            {
                if (dstReg != 0u)
                    a.mov_m32_r32(RBX, kOffGpr + static_cast<int32_t>(dstReg * 4u), srcHostReg);
                emitCommitDeferred(a, deferredReg, dstReg);
            };

            if (op == 0x00u)
            {
                switch (funct)
                {
                case 0x00u: // sll
                    if (rd == 0u)
                    {
                        emitCommitDeferred(a, deferredReg, 0u);
                        return;
                    }
                    emitGprLoad(a, RAX, rt);
                    a.shl_r32_imm8(RAX, static_cast<uint8_t>(sa));
                    writeSync(rd, RAX);
                    return;
                case 0x02u: // srl
                    if (rd == 0u)
                    {
                        emitCommitDeferred(a, deferredReg, 0u);
                        return;
                    }
                    emitGprLoad(a, RAX, rt);
                    a.shr_r32_imm8(RAX, static_cast<uint8_t>(sa));
                    writeSync(rd, RAX);
                    return;
                case 0x03u: // sra
                    if (rd == 0u)
                    {
                        emitCommitDeferred(a, deferredReg, 0u);
                        return;
                    }
                    emitGprLoad(a, RAX, rt);
                    a.sar_r32_imm8(RAX, static_cast<uint8_t>(sa));
                    writeSync(rd, RAX);
                    return;
                case 0x04u: // sllv
                case 0x06u: // srlv
                case 0x07u: // srav
                    if (rd == 0u)
                    {
                        emitCommitDeferred(a, deferredReg, 0u);
                        return;
                    }
                    emitGprLoad(a, RAX, rt);
                    emitGprLoad(a, RCX, rs);
                    if (funct == 0x04u)
                        a.shl_r32_cl(RAX);
                    else if (funct == 0x06u)
                        a.shr_r32_cl(RAX);
                    else
                        a.sar_r32_cl(RAX);
                    writeSync(rd, RAX);
                    return;
                case 0x10u: // mfhi
                    if (rd == 0u)
                    {
                        emitCommitDeferred(a, deferredReg, 0u);
                        return;
                    }
                    a.mov_r32_m32(RAX, RBX, kOffHi);
                    writeSync(rd, RAX);
                    return;
                case 0x11u: // mthi
                    emitGprLoad(a, RAX, rs);
                    a.mov_m32_r32(RBX, kOffHi, RAX);
                    emitCommitDeferred(a, deferredReg, 0u);
                    return;
                case 0x12u: // mflo
                    if (rd == 0u)
                    {
                        emitCommitDeferred(a, deferredReg, 0u);
                        return;
                    }
                    a.mov_r32_m32(RAX, RBX, kOffLo);
                    writeSync(rd, RAX);
                    return;
                case 0x13u: // mtlo
                    emitGprLoad(a, RAX, rs);
                    a.mov_m32_r32(RBX, kOffLo, RAX);
                    emitCommitDeferred(a, deferredReg, 0u);
                    return;
                case 0x18u: // mult
                    if (rs == 0u || rt == 0u)
                    {
                        a.mov_m32_imm32(RBX, kOffLo, 0u);
                        a.mov_m32_imm32(RBX, kOffHi, 0u);
                    }
                    else
                    {
                        emitGprLoad(a, RAX, rs);
                        a.movsxd_r64_r32(RAX, RAX);
                        emitGprLoad(a, RCX, rt);
                        a.movsxd_r64_r32(RCX, RCX);
                        a.imul_r64_r64(RCX);
                        a.mov_m32_r32(RBX, kOffLo, RAX);
                        a.shr_r64_imm8(RAX, 32u);
                        a.mov_m32_r32(RBX, kOffHi, RAX);
                    }
                    emitCommitDeferred(a, deferredReg, 0u);
                    return;
                case 0x19u: // multu
                    if (rs == 0u || rt == 0u)
                    {
                        a.mov_m32_imm32(RBX, kOffLo, 0u);
                        a.mov_m32_imm32(RBX, kOffHi, 0u);
                    }
                    else
                    {
                        emitGprLoad(a, RAX, rs);
                        emitGprLoad(a, RCX, rt);
                        a.mul_r64_r64(RCX);
                        a.mov_m32_r32(RBX, kOffLo, RAX);
                        a.shr_r64_imm8(RAX, 32u);
                        a.mov_m32_r32(RBX, kOffHi, RAX);
                    }
                    emitCommitDeferred(a, deferredReg, 0u);
                    return;
                case 0x1Au: // div
                {
                    emitGprLoad(a, RAX, rs);
                    emitGprLoad(a, RCX, rt);
                    a.test_r32_r32(RCX, RCX);
                    const size_t jZero = a.jccRel32Placeholder(CC_E);
                    a.cmp_r32_imm32(RAX, static_cast<int32_t>(0x80000000u));
                    const size_t jDoDiv1 = a.jccRel32Placeholder(CC_NE);
                    a.cmp_r32_imm32(RCX, -1);
                    const size_t jDoDiv2 = a.jccRel32Placeholder(CC_NE);
                    a.mov_m32_imm32(RBX, kOffLo, 0x80000000u);
                    a.mov_m32_imm32(RBX, kOffHi, 0u);
                    const size_t jDone1 = a.jmpRel32Placeholder();

                    const size_t zeroPos = a.pos;
                    a.patchRel32(jZero, zeroPos);
                    a.mov_r32_r32(RDX, RAX);
                    a.mov_r32_imm32(RAX, 0xFFFFFFFFu);
                    a.mov_r32_imm32(RCX, 1u);
                    a.test_r32_r32(RDX, RDX);
                    a.cmovs_r32_r32(RAX, RCX);
                    a.mov_m32_r32(RBX, kOffLo, RAX);
                    a.mov_m32_r32(RBX, kOffHi, RDX);
                    const size_t jDone2 = a.jmpRel32Placeholder();

                    const size_t doDivPos = a.pos;
                    a.patchRel32(jDoDiv1, doDivPos);
                    a.patchRel32(jDoDiv2, doDivPos);
                    a.cdq();
                    a.idiv_r32(RCX);
                    a.mov_m32_r32(RBX, kOffLo, RAX);
                    a.mov_m32_r32(RBX, kOffHi, RDX);

                    const size_t donePos = a.pos;
                    a.patchRel32(jDone1, donePos);
                    a.patchRel32(jDone2, donePos);
                    emitCommitDeferred(a, deferredReg, 0u);
                    return;
                }
                case 0x1Bu: // divu
                {
                    emitGprLoad(a, RAX, rs);
                    emitGprLoad(a, RCX, rt);
                    a.test_r32_r32(RCX, RCX);
                    const size_t jZero = a.jccRel32Placeholder(CC_E);
                    a.xor_r32_r32(RDX, RDX);
                    a.div_r32(RCX);
                    a.mov_m32_r32(RBX, kOffLo, RAX);
                    a.mov_m32_r32(RBX, kOffHi, RDX);
                    const size_t jDone = a.jmpRel32Placeholder();

                    a.patchRel32(jZero, a.pos);
                    a.mov_m32_r32(RBX, kOffHi, RAX);
                    a.mov_m32_imm32(RBX, kOffLo, 0xFFFFFFFFu);
                    a.patchRel32(jDone, a.pos);
                    emitCommitDeferred(a, deferredReg, 0u);
                    return;
                }
                case 0x21u: // addu
                    if (rd == 0u)
                    {
                        emitCommitDeferred(a, deferredReg, 0u);
                        return;
                    }
                    emitGprLoad(a, RAX, rs);
                    if (rt != 0u)
                        a.add_r32_m32(RAX, RBX, kOffGpr + static_cast<int32_t>(rt * 4u));
                    writeSync(rd, RAX);
                    return;
                case 0x23u: // subu
                    if (rd == 0u)
                    {
                        emitCommitDeferred(a, deferredReg, 0u);
                        return;
                    }
                    emitGprLoad(a, RAX, rs);
                    if (rt != 0u)
                        a.sub_r32_m32(RAX, RBX, kOffGpr + static_cast<int32_t>(rt * 4u));
                    writeSync(rd, RAX);
                    return;
                case 0x24u: // and
                    if (rd == 0u)
                    {
                        emitCommitDeferred(a, deferredReg, 0u);
                        return;
                    }
                    emitGprLoad(a, RAX, rs);
                    if (rt == 0u)
                        a.xor_r32_r32(RAX, RAX);
                    else
                        a.and_r32_m32(RAX, RBX, kOffGpr + static_cast<int32_t>(rt * 4u));
                    writeSync(rd, RAX);
                    return;
                case 0x25u: // or
                    if (rd == 0u)
                    {
                        emitCommitDeferred(a, deferredReg, 0u);
                        return;
                    }
                    emitGprLoad(a, RAX, rs);
                    if (rt != 0u)
                        a.or_r32_m32(RAX, RBX, kOffGpr + static_cast<int32_t>(rt * 4u));
                    writeSync(rd, RAX);
                    return;
                case 0x26u: // xor
                    if (rd == 0u)
                    {
                        emitCommitDeferred(a, deferredReg, 0u);
                        return;
                    }
                    emitGprLoad(a, RAX, rs);
                    if (rt != 0u)
                        a.xor_r32_m32(RAX, RBX, kOffGpr + static_cast<int32_t>(rt * 4u));
                    writeSync(rd, RAX);
                    return;
                case 0x27u: // nor
                    if (rd == 0u)
                    {
                        emitCommitDeferred(a, deferredReg, 0u);
                        return;
                    }
                    emitGprLoad(a, RAX, rs);
                    if (rt != 0u)
                        a.or_r32_m32(RAX, RBX, kOffGpr + static_cast<int32_t>(rt * 4u));
                    a.not_r32(RAX);
                    writeSync(rd, RAX);
                    return;
                case 0x2Au: // slt
                case 0x2Bu: // sltu
                    if (rd == 0u)
                    {
                        emitCommitDeferred(a, deferredReg, 0u);
                        return;
                    }
                    emitGprLoad(a, RAX, rs);
                    emitGprLoad(a, RCX, rt);
                    a.cmp_r32_r32(RAX, RCX);
                    a.setcc_al(funct == 0x2Au ? CC_L : CC_B);
                    writeSync(rd, RAX);
                    return;
                default:
                    return;
                }
            }

            switch (op)
            {
            case 0x09u: // addiu
                if (rt == 0u)
                {
                    emitCommitDeferred(a, deferredReg, 0u);
                    return;
                }
                if (rs == 0u)
                {
                    a.mov_m32_imm32(RBX, kOffGpr + static_cast<int32_t>(rt * 4u), static_cast<uint32_t>(simm));
                    emitCommitDeferred(a, deferredReg, rt);
                    return;
                }
                emitGprLoad(a, RAX, rs);
                if (simm != 0)
                    a.add_r32_imm32(RAX, simm);
                writeSync(rt, RAX);
                return;
            case 0x0Au: // slti
            case 0x0Bu: // sltiu
                if (rt == 0u)
                {
                    emitCommitDeferred(a, deferredReg, 0u);
                    return;
                }
                emitGprLoad(a, RAX, rs);
                a.cmp_r32_imm32(RAX, simm);
                a.setcc_al(op == 0x0Au ? CC_L : CC_B);
                writeSync(rt, RAX);
                return;
            case 0x0Cu: // andi
                if (rt == 0u)
                {
                    emitCommitDeferred(a, deferredReg, 0u);
                    return;
                }
                emitGprLoad(a, RAX, rs);
                a.and_r32_imm32(RAX, imm);
                writeSync(rt, RAX);
                return;
            case 0x0Du: // ori
                if (rt == 0u)
                {
                    emitCommitDeferred(a, deferredReg, 0u);
                    return;
                }
                if (rs == 0u)
                {
                    a.mov_m32_imm32(RBX, kOffGpr + static_cast<int32_t>(rt * 4u), imm);
                    emitCommitDeferred(a, deferredReg, rt);
                    return;
                }
                emitGprLoad(a, RAX, rs);
                if (imm != 0u)
                    a.or_r32_imm32(RAX, imm);
                writeSync(rt, RAX);
                return;
            case 0x0Eu: // xori
                if (rt == 0u)
                {
                    emitCommitDeferred(a, deferredReg, 0u);
                    return;
                }
                emitGprLoad(a, RAX, rs);
                if (imm != 0u)
                    a.xor_r32_imm32(RAX, imm);
                writeSync(rt, RAX);
                return;
            case 0x0Fu: // lui
                if (rt == 0u)
                {
                    emitCommitDeferred(a, deferredReg, 0u);
                    return;
                }
                a.mov_m32_imm32(RBX, kOffGpr + static_cast<int32_t>(rt * 4u), imm << 16u);
                emitCommitDeferred(a, deferredReg, rt);
                return;
            case 0x20u: // lb
            case 0x24u: // lbu
            case 0x21u: // lh
            case 0x25u: // lhu
            case 0x23u: // lw
            {
                emitGprLoad(a, RAX, rs);
                if (simm != 0)
                    a.add_r32_imm32(RAX, simm);
                if (op == 0x21u || op == 0x25u)
                {
                    a.test_r32_imm8_low(RAX, 1u);
                    fixups.push_back({a.jccRel32Placeholder(CC_NE), pc, deferredReg, false, inDelaySlot, true});
                }
                else if (op == 0x23u)
                {
                    a.test_r32_imm8_low(RAX, 3u);
                    fixups.push_back({a.jccRel32Placeholder(CC_NE), pc, deferredReg, false, inDelaySlot, true});
                }
                a.mov_r32_r32(RDX, RAX);
                a.and_r32_imm32(RDX, 0x1FFFFFFFu);
                a.cmp_r32_imm32(RDX, static_cast<int32_t>(IopMemory::RamSize));
                fixups.push_back({a.jccRel32Placeholder(CC_AE), pc, deferredReg, false, inDelaySlot, true});

                if (rt != 0u)
                {
                    if (op == 0x20u)
                        a.movsx8_r32_idx(RAX, RBP, RDX);
                    else if (op == 0x24u)
                        a.movzx8_r32_idx(RAX, RBP, RDX);
                    else if (op == 0x21u)
                        a.movsx16_r32_idx(RAX, RBP, RDX);
                    else if (op == 0x25u)
                        a.movzx16_r32_idx(RAX, RBP, RDX);
                    else
                        a.mov_r32_idx(RAX, RBP, RDX);
                }
                emitCommitDeferred(a, deferredReg, 0u);
                if (rt != 0u)
                {
                    a.mov_r32_r32(R15, RAX);
                    deferredReg = static_cast<int>(rt);
                }
                return;
            }
            case 0x28u: // sb
            case 0x29u: // sh
            case 0x2Bu: // sw
            {
                emitGprLoad(a, RAX, rs);
                if (simm != 0)
                    a.add_r32_imm32(RAX, simm);
                if (op == 0x29u)
                {
                    a.test_r32_imm8_low(RAX, 1u);
                    fixups.push_back({a.jccRel32Placeholder(CC_NE), pc, deferredReg, false, inDelaySlot, true});
                }
                else if (op == 0x2Bu)
                {
                    a.test_r32_imm8_low(RAX, 3u);
                    fixups.push_back({a.jccRel32Placeholder(CC_NE), pc, deferredReg, false, inDelaySlot, true});
                }
                a.mov_r32_r32(RDX, RAX);
                a.and_r32_imm32(RDX, 0x1FFFFFFFu);
                a.cmp_r32_imm32(RDX, static_cast<int32_t>(IopMemory::RamSize));
                fixups.push_back({a.jccRel32Placeholder(CC_AE), pc, deferredReg, false, inDelaySlot, true});

                // Check self-modifying code watch bitmap before storing into RAM
                a.mov_r32_r32(RCX, RDX);
                a.shr_r32_imm8(RCX, static_cast<uint8_t>(IopMemory::CodeLineShift));
                a.bt_m32_r32(R13, RCX);
                fixups.push_back({a.jccRel32Placeholder(CC_B), pc, deferredReg, false, inDelaySlot, true});

                emitGprLoad(a, RAX, rt);
                if (op == 0x28u)
                {
                    a.mov8_idx_r8(RBP, RDX, RAX);
                    a.mov8_idx_imm8(R12, RDX, 1u);
                }
                else if (op == 0x29u)
                {
                    a.mov16_idx_r16(RBP, RDX, RAX);
                    a.mov16_idx_imm16(R12, RDX, 0x0101u);
                }
                else
                {
                    a.mov_idx_r32(RBP, RDX, RAX);
                    a.mov32_idx_imm32(R12, RDX, 0x01010101u);
                }
                emitCommitDeferred(a, deferredReg, 0u);
                return;
            }
            default:
                return;
            }
        }
    }

    IopJit::IopJit(IopMemory &memory)
        : m_memory(memory)
    {
        if (std::getenv("PS2X_DISABLE_IOP_JIT") != nullptr)
            return;

        m_arena = static_cast<uint8_t *>(VirtualAlloc(nullptr, kArenaSize, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!m_arena)
            return;

        m_enabled = true;
        m_state.ramBase = m_memory.ramData();
        m_state.ownedBase = m_memory.ownedData();
        m_state.codeLineMask = m_memory.codeLineMaskData();
        m_state.blockCache = m_blockCache.data();
        m_state.codeGen32 = 1u;
        m_lastMemCodeGen = m_memory.codeGen();

        buildTrampoline();
    }

    IopJit::~IopJit()
    {
        if (m_arena)
        {
            VirtualFree(m_arena, 0, MEM_RELEASE);
            m_arena = nullptr;
        }
    }

    void IopJit::buildTrampoline()
    {
        Asm a{m_arena, 0u};
        // Win64 ABI: RCX=cpu, RDX=rt, R8D=budget
        a.push64(RBX);
        a.push64(RBP);
        a.push64(RSI);
        a.push64(RDI);
        a.push64(R12);
        a.push64(R13);
        a.push64(R14);
        a.push64(R15);
        a.sub_rsp_imm8(40u); // 8*8 + 8(ret) + 40 = 112 (16-byte aligned)

        a.mov_r64_r64(RBX, RCX);
        a.mov_r64_r64(RDI, RDX);
        a.mov_r64_m64(RBP, RDI, kOffRtRamBase);
        a.mov_r64_m64(R12, RDI, kOffRtOwnedBase);
        a.mov_r64_m64(R13, RDI, kOffRtCodeMask);
        a.mov_r32_r32(R14, R8);
        a.mov_m32_r32(RSP, 32, R8);
        a.mov_m32_imm32(RDI, kOffRtOutReason, 0u);

        // Offset 0 = entry, track fixed jump offsets inside m_arena via static member offsets:
        // Place jump stubs right after dispatch_loop? Store offsets inside first 24 bytes? Better: fixed well-known labels stored in arena tail?
        // Actually we rebuild arena cleanly once, and can store the 3 fixed offsets right in known slots or call resetArena from buildTrampoline.
        // Wait: dispatch_loop starts RIGHT HERE; let's emit 3 fixed jumps right at start? Even cleaner: compute offsets and store in fixed positions!
        const size_t dispatchOff = a.pos; // dispatch_loop
        a.test_r32_r32(R14, R14);
        const size_t jBudget = a.jccRel32Placeholder(CC_LE);
        a.mov_r32_m32(RAX, RBX, kOffPc);
        a.mov_r32_r32(RCX, RAX);
        a.and_r32_imm32(RCX, 0x1FFFFFFFu);
        a.cmp_r32_imm32(RCX, static_cast<int32_t>(IopMemory::RamSize));
        const size_t jSlow1 = a.jccRel32Placeholder(CC_AE);
        a.test_r32_imm8_low(RCX, 3u);
        const size_t jSlow2 = a.jccRel32Placeholder(CC_NE);

        // Cache lookup: index = ((virtualPc >> 2) & (kBlockCacheCount - 1)) * 16
        a.mov_r32_r32(RDX, RAX);
        a.and_r32_imm32(RDX, static_cast<uint32_t>((kBlockCacheCount - 1u) << 2u));
        a.shl_r32_imm8(RDX, 2u);
        a.mov_r64_m64(RSI, RDI, kOffRtBlockCache);
        // cmp [rsi + rdx], eax
        a.emitRex(false, RAX, RDX, RSI);
        a.emit8(0x39);
        a.emitModRmIdx0(RAX, RSI, RDX);
        const size_t jMiss1 = a.jccRel32Placeholder(CC_NE);
        // mov ecx, [rsi + rdx + 4]
        a.emitRex(false, RCX, RDX, RSI);
        a.emit8(0x8B);
        a.emitModRmIdxDisp8(RCX, RSI, RDX, 4);
        a.cmp_r32_m32(RCX, RDI, kOffRtCodeGen32);
        const size_t jMiss2 = a.jccRel32Placeholder(CC_NE);
        // jmp qword ptr [rsi + rdx + 8]
        a.emit8(0xFF);
        a.emitModRmIdxDisp8(4, RSI, RDX, 8);

        const size_t exitBudgetOff = a.pos;
        a.patchRel32(jBudget, exitBudgetOff);
        a.mov_m32_imm32(RDI, kOffRtOutReason, static_cast<uint32_t>(ExitReason::BudgetExhausted));
        const size_t jEpi1 = a.jmpRel32Placeholder();

        const size_t exitMissOff = a.pos;
        a.patchRel32(jMiss1, exitMissOff);
        a.patchRel32(jMiss2, exitMissOff);
        a.mov_m32_imm32(RDI, kOffRtOutReason, static_cast<uint32_t>(ExitReason::CacheMiss));
        const size_t jEpi2 = a.jmpRel32Placeholder();

        const size_t exitSlowOff = a.pos;
        a.patchRel32(jSlow1, exitSlowOff);
        a.patchRel32(jSlow2, exitSlowOff);
        a.mov_m32_imm32(RDI, kOffRtOutReason, static_cast<uint32_t>(ExitReason::SlowInstruction));

        const size_t epilogueOff = a.pos;
        a.patchRel32(jEpi1, epilogueOff);
        a.patchRel32(jEpi2, epilogueOff);
        a.mov_r32_m32(RAX, RSP, 32);
        a.sub_r32_r32(RAX, R14);
        a.add_rsp_imm8(40u);
        a.pop64(R15);
        a.pop64(R14);
        a.pop64(R13);
        a.pop64(R12);
        a.pop64(RDI);
        a.pop64(RSI);
        a.pop64(RBP);
        a.pop64(RBX);
        a.ret();

        // Store well-known offsets right in fixed trampolines? No, m_blocksStart begins here,
        // wait: store dispatchOff / exitBudgetOff / exitSlowOff in bytes [m_arena + kArenaSize - 24] OR just place 3 tiny 5-byte jmp slots right at m_arena + kTrampolineReserved!
        // Look how clean 3 fixed slots BEFORE m_blocksStart is:
        // Wait: better yet, place 3 fixed jmp targets at fixed offsets `0, 8, 16` and put entry trampoline at `24`!
        (void)dispatchOff;
        // Let's relocate cleanly: rebuild starting at offset 24, placing 3 5-byte jumps at 0, 8, 16!
        const size_t endOfTramp = a.pos;
        const size_t entryOffset = 24u;
        std::memmove(m_arena + entryOffset, m_arena, endOfTramp);
        // Patch internal rel jumps? Relative jumps inside moved chunk STILL match relative distances to each other!
        // Emit 3 fixed dispatch jump gates at offsets 0 (dispatch), 8 (exitBudget), 16 (exitSlow):
        Asm gate{m_arena, 0u};
        gate.jmpTo(entryOffset + dispatchOff);
        gate.pos = 8u;
        gate.jmpTo(entryOffset + exitBudgetOff);
        gate.pos = 16u;
        gate.jmpTo(entryOffset + exitSlowOff);

        m_trampoline = reinterpret_cast<RunTrampolineFn>(m_arena + entryOffset);
        m_blocksStart = (entryOffset + endOfTramp + 15u) & ~size_t(15u);
        m_cursor = m_blocksStart;
        FlushInstructionCache(GetCurrentProcess(), m_arena, m_blocksStart);
    }

    void IopJit::resetArena()
    {
        if (!m_enabled)
            return;
        m_cursor = m_blocksStart;
        m_blockCache.fill(Slot{});
        ++m_state.codeGen32;
        if (m_state.codeGen32 == 0u)
            m_state.codeGen32 = 1u;
        FlushInstructionCache(GetCurrentProcess(), m_arena, kArenaSize);
    }

    void IopJit::reset()
    {
        if (!m_enabled)
            return;
        m_state.ramBase = m_memory.ramData();
        m_state.ownedBase = m_memory.ownedData();
        m_state.codeLineMask = m_memory.codeLineMaskData();
        m_lastMemCodeGen = m_memory.codeGen();
        resetArena();
    }

    bool IopJit::canCompileOpcode(uint32_t insn, uint32_t nextInsn) noexcept
    {
        if (insn == 0x03E00008u && (nextInsn & 0xFFFF0000u) == 0x24000000u)
            return false;
        return isSupportedNonBranch(insn) || isSupportedBranch(insn);
    }

    uint32_t IopJit::run(IopCpuState &cpu, uint32_t budget, ExitReason &outReason)
    {
        if (!m_enabled || budget == 0u)
        {
            outReason = ExitReason::SlowInstruction;
            return 0u;
        }
        const uint64_t curGen = m_memory.codeGen();
        if (curGen != m_lastMemCodeGen)
        {
            m_lastMemCodeGen = curGen;
            m_blockCache.fill(Slot{});
            ++m_state.codeGen32;
            if (m_state.codeGen32 == 0u)
                m_state.codeGen32 = 1u;
        }
        const uint32_t ran = m_trampoline(&cpu, &m_state, budget);
        outReason = static_cast<ExitReason>(m_state.outReason);
        return ran;
    }

    bool IopJit::compileAt(uint32_t virtualPc)
    {
        if (!m_enabled)
            return false;
        const uint32_t physPc = IopMemory::physicalAddress(virtualPc);
        if ((physPc & 3u) != 0u || physPc + 3u >= IopMemory::RamSize)
            return false;

        const uint8_t *ram = m_memory.ramData();
        auto fetchRam32 = [ram](uint32_t phys) -> uint32_t
        {
            uint32_t v = 0u;
            std::memcpy(&v, ram + phys, 4u);
            return v;
        };

        const uint32_t insn0 = fetchRam32(physPc);
        const uint32_t next0 = (physPc + 7u < IopMemory::RamSize) ? fetchRam32(physPc + 4u) : 0u;
        if (!canCompileOpcode(insn0, next0))
            return false;

        if (m_cursor + kReserveTailBytes > kArenaSize)
            resetArena();

        m_cursor = (m_cursor + 15u) & ~size_t(15u);
        const size_t blockStartOff = m_cursor;
        Asm a{m_arena, m_cursor};

        int deferredReg = 0;
        std::vector<ColdFixup> fixups;
        fixups.reserve(16u);

        uint32_t curVirtPc = virtualPc;
        uint32_t curPhysPc = physPc;
        bool endedWithBranch = false;

        for (size_t i = 0u; i < kMaxBlockInsn; ++i)
        {
            if (curPhysPc + 3u >= IopMemory::RamSize)
                break;
            const uint32_t insn = fetchRam32(curPhysPc);
            const uint32_t nextInsn = (curPhysPc + 7u < IopMemory::RamSize) ? fetchRam32(curPhysPc + 4u) : 0u;

            if (insn == 0x03E00008u && (nextInsn & 0xFFFF0000u) == 0x24000000u)
                break;

            if (isBranchOrJump(insn))
            {
                if (!isSupportedBranch(insn))
                    break;

                // Budget check before executing branch instruction
                a.dec_r32(R14);
                fixups.push_back({a.jccRel32Placeholder(CC_S), curVirtPc, deferredReg, true, false, false});

                const uint32_t op = insn >> 26u;
                const uint32_t rs = (insn >> 21u) & 31u;
                const uint32_t rt = (insn >> 16u) & 31u;
                const uint32_t rd = (insn >> 11u) & 31u;
                const int32_t simm = static_cast<int16_t>(insn & 0xFFFFu);
                const uint32_t nextPc = curVirtPc + 4u;
                const uint32_t fallPc = curVirtPc + 8u;
                const uint32_t relTarget = nextPc + (static_cast<uint32_t>(simm) << 2u);
                const uint32_t jumpTarget = (nextPc & 0xF0000000u) | ((insn & 0x03FFFFFFu) << 2u);

                uint32_t writtenReg = 0u;
                if (op == 0x00u)
                {
                    const uint32_t funct = insn & 63u;
                    if (funct == 0x09u) // jalr
                    {
                        writtenReg = rd ? rd : 31u;
                        a.mov_m32_imm32(RBX, kOffGpr + static_cast<int32_t>(writtenReg * 4u), fallPc);
                    }
                    emitGprLoad(a, RAX, rs);
                    a.mov_m32_r32(RBX, kOffBranchTarget, RAX);
                }
                else if (op == 0x02u || op == 0x03u) // j / jal
                {
                    if (op == 0x03u)
                    {
                        writtenReg = 31u;
                        a.mov_m32_imm32(RBX, kOffGpr + 31 * 4, fallPc);
                    }
                    a.mov_m32_imm32(RBX, kOffBranchTarget, jumpTarget);
                }
                else
                {
                    if (op == 0x01u && (rt == 0x10u || rt == 0x11u))
                    {
                        writtenReg = 31u;
                        a.mov_m32_imm32(RBX, kOffGpr + 31 * 4, fallPc);
                    }
                    uint8_t cc = CC_E;
                    if (op == 0x01u)
                    {
                        emitGprLoad(a, RAX, rs);
                        a.test_r32_r32(RAX, RAX);
                        cc = (rt == 0x00u || rt == 0x10u) ? CC_S : CC_NS;
                    }
                    else if (op == 0x04u || op == 0x05u)
                    {
                        emitGprLoad(a, RAX, rs);
                        emitGprLoad(a, RCX, rt);
                        a.cmp_r32_r32(RAX, RCX);
                        cc = (op == 0x04u) ? CC_E : CC_NE;
                    }
                    else
                    {
                        emitGprLoad(a, RAX, rs);
                        a.cmp_r32_imm32(RAX, 0);
                        cc = (op == 0x06u) ? CC_LE : CC_G;
                    }
                    const size_t jTaken = a.jccRel32Placeholder(cc);
                    a.mov_m32_imm32(RBX, kOffBranchTarget, fallPc);
                    const size_t jEndCond = a.jmpRel32Placeholder();
                    a.patchRel32(jTaken, a.pos);
                    a.mov_m32_imm32(RBX, kOffBranchTarget, relTarget);
                    a.patchRel32(jEndCond, a.pos);
                }

                emitCommitDeferred(a, deferredReg, writtenReg);

                // Compile delay slot instruction at curPhysPc + 4u if safe non-branch
                const uint32_t delayPhys = curPhysPc + 4u;
                const uint32_t delayVirt = curVirtPc + 4u;
                bool compiledDelay = false;
                if (delayPhys + 3u < IopMemory::RamSize)
                {
                    const uint32_t dInsn = fetchRam32(delayPhys);
                    const uint32_t dNext = (delayPhys + 7u < IopMemory::RamSize) ? fetchRam32(delayPhys + 4u) : 0u;
                    if (!isBranchOrJump(dInsn) && canCompileOpcode(dInsn, dNext))
                    {
                        a.dec_r32(R14);
                        fixups.push_back({a.jccRel32Placeholder(CC_S), delayVirt, 0, true, true, false});
                        emitNonBranch(a, delayVirt, dInsn, deferredReg, true, fixups);
                        compiledDelay = true;
                    }
                }

                if (!compiledDelay)
                {
                    a.mov_m8_imm8(RBX, kOffBranchPending, 1u);
                    a.mov_m32_imm32(RBX, kOffPc, delayVirt);
                    a.jmpTo(16u); // exitSlow
                }
                else
                {
                    a.mov_r32_m32(RAX, RBX, kOffBranchTarget);
                    a.mov_m32_r32(RBX, kOffPc, RAX);
                    if (deferredReg != 0)
                    {
                        a.mov_m8_imm8(RBX, kOffPendingLoad, 1u);
                        a.mov_m32_imm32(RBX, kOffPendingLoadReg, static_cast<uint32_t>(deferredReg));
                        a.mov_m32_r32(RBX, kOffPendingLoadValue, R15);
                        a.jmpTo(16u); // exitSlow
                    }
                    else
                    {
                        a.jmpTo(0u); // dispatchLoop
                    }
                }

                curPhysPc += 8u;
                curVirtPc += 8u;
                endedWithBranch = true;
                break;
            }

            if (!isSupportedNonBranch(insn))
                break;

            a.dec_r32(R14);
            fixups.push_back({a.jccRel32Placeholder(CC_S), curVirtPc, deferredReg, true, false, false});
            emitNonBranch(a, curVirtPc, insn, deferredReg, false, fixups);

            curPhysPc += 4u;
            curVirtPc += 4u;
        }

        if (!endedWithBranch)
        {
            a.mov_m32_imm32(RBX, kOffPc, curVirtPc);
            if (deferredReg != 0)
            {
                a.mov_m8_imm8(RBX, kOffPendingLoad, 1u);
                a.mov_m32_imm32(RBX, kOffPendingLoadReg, static_cast<uint32_t>(deferredReg));
                a.mov_m32_r32(RBX, kOffPendingLoadValue, R15);
                a.jmpTo(16u); // exitSlow
            }
            else if (curPhysPc + 3u < IopMemory::RamSize)
            {
                const uint32_t nextInsn = fetchRam32(curPhysPc);
                const uint32_t next2 = (curPhysPc + 7u < IopMemory::RamSize) ? fetchRam32(curPhysPc + 4u) : 0u;
                if (canCompileOpcode(nextInsn, next2))
                    a.jmpTo(0u); // dispatchLoop
                else
                    a.jmpTo(16u); // exitSlow (next instruction must run in interpreter)
            }
            else
            {
                a.jmpTo(16u); // exitSlow
            }
        }

        // Emit cold stubs for budget exhaustion / slow-path fallbacks
        for (const ColdFixup &f : fixups)
        {
            a.patchRel32(f.jccDispPos, a.pos);
            if (f.isBudget)
                a.xor_r32_r32(R14, R14);
            else if (f.needIncBudget)
                a.inc_r32(R14);

            if (f.isDelaySlot)
                a.mov_m8_imm8(RBX, kOffBranchPending, 1u);
            if (f.deferredReg != 0)
            {
                a.mov_m8_imm8(RBX, kOffPendingLoad, 1u);
                a.mov_m32_imm32(RBX, kOffPendingLoadReg, static_cast<uint32_t>(f.deferredReg));
                a.mov_m32_r32(RBX, kOffPendingLoadValue, R15);
            }
            a.mov_m32_imm32(RBX, kOffPc, f.pc);
            a.jmpTo(f.isBudget ? 8u : 16u);
        }

        m_cursor = a.pos;
        const uint32_t coverEnd = std::min<uint32_t>(curPhysPc, IopMemory::RamSize);
        m_memory.markCodeRange(physPc, coverEnd);
        m_lastMemCodeGen = m_memory.codeGen();

        Slot &slot = m_blockCache[(virtualPc >> 2u) & (kBlockCacheCount - 1u)];
        slot.virtualPc = virtualPc;
        slot.gen32 = m_state.codeGen32;
        slot.codePtr = m_arena + blockStartOff;
        return true;
    }
#else
    IopJit::IopJit(IopMemory &memory) : m_memory(memory) {}
    IopJit::~IopJit() = default;
    void IopJit::reset() {}
    void IopJit::resetArena() {}
    void IopJit::buildTrampoline() {}
    bool IopJit::canCompileOpcode(uint32_t, uint32_t) noexcept { return false; }
    uint32_t IopJit::run(IopCpuState &, uint32_t, ExitReason &outReason)
    {
        outReason = ExitReason::SlowInstruction;
        return 0u;
    }
    bool IopJit::compileAt(uint32_t) { return false; }
#endif
}
