#include "runtime/ps2_vu1.h"
#include "runtime/gs/ps2_gif_arbiter.h"
#include "runtime/gs/gs_frontend.h"
#include "runtime/ps2_memory.h"
#include "runtime/ps2_save_state.h"
#include "ps2_vu1_detail.h"

#include <algorithm>
#include <atomic>
#include <bit>
std::atomic<uint64_t> g_profVu1Cycles{0};
std::atomic<uint64_t> g_profVu1MaxHits{0};

static inline bool isEnvFlagEnabled(const char *name) noexcept
{
    const char *v = std::getenv(name);
    return v && v[0] != '\0' && v[0] != '0';
}

static inline bool vuProfEnabled() noexcept
{
    static const bool enabled = isEnvFlagEnabled("DOTHACK_PROFILE");
    return enabled;
}

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#include <cfenv>
#if defined(_MSC_VER) || defined(__SSE__)
#include <xmmintrin.h>
#endif
#if defined(_MSC_VER) || defined(__SSE2__)
#include <emmintrin.h>
#endif
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <limits>
#include <ps2_log.h>

namespace
{
    constexpr uint8_t laneForComponent(uint32_t component)
    {
        return static_cast<uint8_t>(1u << (3u - component));
    }

    enum VuUpperKind : uint8_t
    {
        U_NOP = 0,
        U_ADDBC,
        U_SUBBC,
        U_MADDBC,
        U_MSUBBC,
        U_MAXBC,
        U_MINIBC,
        U_MULBC,
        U_MULQ,
        U_MAXI,
        U_MULI,
        U_MINII,
        U_ADDQ,
        U_MADDQ,
        U_ADDI,
        U_MADDI,
        U_SUBQ,
        U_MSUBQ,
        U_SUBI,
        U_MSUBI,
        U_ADD,
        U_MADD,
        U_MUL,
        U_MAX,
        U_SUB,
        U_MSUB,
        U_OPMSUB,
        U_MINI,
        U_ADDABC,
        U_SUBABC,
        U_MADDABC,
        U_MSUBABC,
        U_ITOF,
        U_FTOI,
        U_MULABC,
        U_MULAQ,
        U_ABS,
        U_MULAI,
        U_CLIP,
        U_ADDAQ,
        U_MADDAQ,
        U_ADDAI,
        U_MADDAI,
        U_SUBAQ,
        U_MSUBAQ,
        U_SUBAI,
        U_MSUBAI,
        U_ADDA,
        U_MADDA,
        U_MULA,
        U_SUBA,
        U_MSUBA,
        U_OPMULA,
        U_RESERVED
    };

    enum VuLowerKind : uint8_t
    {
        L_NOP = 0,
        L_LOI,
        L_LQ,
        L_SQ,
        L_ILW,
        L_ISW,
        L_IADDIU,
        L_ISUBIU,
        L_B,
        L_BAL,
        L_JR,
        L_JALR,
        L_IBEQ,
        L_IBNE,
        L_IBLTZ,
        L_IBGTZ,
        L_IBLEZ,
        L_IBGEZ,
        L_IADD,
        L_ISUB,
        L_IADDI,
        L_IAND,
        L_IOR,
        L_MOVE,
        L_MR32,
        L_LQI,
        L_SQI,
        L_LQD,
        L_SQD,
        L_FCEQ,
        L_FCSET,
        L_FCAND,
        L_FCOR,
        L_FSEQ,
        L_FSSET,
        L_FSAND,
        L_FSOR,
        L_FMEQ,
        L_FMAND,
        L_FMOR,
        L_FCGET,
        L_DIV,
        L_SQRT,
        L_RSQRT,
        L_WAITQ,
        L_MTIR,
        L_MFIR,
        L_ILWR,
        L_ISWR,
        L_RNEXT,
        L_RGET,
        L_RINIT,
        L_RXOR,
        L_MFP,
        L_XTOP,
        L_XITOP,
        L_XGKICK,
        L_ESADD,
        L_ERSADD,
        L_ELENG,
        L_ERLENG,
        L_ESUM,
        L_ESQRT,
        L_ERSQRT,
        L_ERCPR,
        L_WAITP,
        L_COLD
    };

    enum FastPairCtrlFlags : uint16_t
    {
        kCtrlEBit = 1u << 0,
        kCtrlHalt = 1u << 1,        // (dBit && ...) || (tBit && ...) checked at runtime
        kCtrlIsBranch = 1u << 2,
        kCtrlDelaysBranch = 1u << 3,
        kCtrlViLatGt1 = 1u << 4,
        kCtrlSpecialHazard = 1u << 5, // fdiv / efu / waitQ / waitP / xgkick
        kCtrlReserved = 1u << 6,
        kCtrlUpperNoEffectNoFlags = 1u << 7, // writes only vf0, no ACC, not CLIP, not reserved
        kCtrlFlagNeedMac = 1u << 8,
        kCtrlFlagNeedStatCur = 1u << 9,
        kCtrlFlagNeedSticky = 1u << 10,
        kCtrlFlagAnyLive = kCtrlFlagNeedMac | kCtrlFlagNeedStatCur | kCtrlFlagNeedSticky
    };

    struct FastVuPair
    {
        uint32_t upper;
        uint32_t lower;
        float loiImm;
        int32_t imm;
        uint32_t branchTarget;

        uint8_t uKind;
        uint8_t lKind;
        uint16_t ctrlFlags;
        uint8_t vfReadCount;

        // Pre-decoded upper fields (uDst == uFd or uFt depending on op; 0 for ACC/CLIP/NOP)
        uint8_t uFs;
        uint8_t uFt;
        uint8_t uDst;
        uint8_t uDest;
        uint8_t uBc;

        // Pre-decoded lower fields using architectural instruction positions
        uint8_t lVfT;
        uint8_t lVfS;
        uint8_t lViT;
        uint8_t lViS;
        uint8_t lViD;
        uint8_t lDest;
        uint8_t lComp;
        uint8_t lFtf;
        uint8_t hazardFlags;

        // Hazard / writeback metadata
        uint8_t upperVfShadowReg;
        uint8_t suppressedLowerVf;
        uint8_t writtenVi;
        uint8_t viLat;
        uint8_t uWriteReg;
        uint8_t uWriteLanes;
        uint8_t lWriteReg;
        uint8_t lWriteLanes;
        uint8_t lWriteLat;
        uint8_t uAccWrite;
        uint8_t uAccRead;
        uint8_t vfReadReg[4];
        uint8_t vfReadLanes[4];
        uint16_t viReadMask;
        uint8_t dBit;
        uint8_t tBit;
        uint32_t vfReadRegMask32;
    };



    inline float vuFastNorm1(float v)
    {
        uint32_t bits;
        std::memcpy(&bits, &v, 4);
        const uint32_t exp = bits & 0x7F800000u;
        if (exp != 0u && exp != 0x7F800000u)
            return v;
        bits = (exp == 0u) ? (bits & 0x80000000u) : ((bits & 0x80000000u) | 0x7F7FFFFFu);
        std::memcpy(&v, &bits, 4);
        return v;
    }

    template <bool CheckDenorm>
    inline __m128 vuFastNorm4VecT(const float *src)
    {
#if defined(_MSC_VER) || defined(__SSE2__)
        const __m128 f = _mm_loadu_ps(src);
        const __m128i vi = _mm_castps_si128(f);
        const __m128i expMask = _mm_set1_epi32(0x7F800000);
        const __m128i exp = _mm_and_si128(vi, expMask);
        const __m128i infMask = _mm_cmpeq_epi32(exp, expMask);
        if constexpr (CheckDenorm)
        {
            const __m128i absVi = _mm_and_si128(vi, _mm_set1_epi32(0x7FFFFFFF));
            const __m128i zeroMask = _mm_cmpeq_epi32(exp, _mm_setzero_si128());
            const __m128i denormMask = _mm_and_si128(zeroMask, _mm_cmpgt_epi32(absVi, _mm_setzero_si128()));
            if (_mm_movemask_epi8(_mm_or_si128(denormMask, infMask)) == 0)
                return f;
            const __m128i sign = _mm_and_si128(vi, _mm_set1_epi32(static_cast<int>(0x80000000u)));
            const __m128i fltMax = _mm_or_si128(sign, _mm_set1_epi32(0x7F7FFFFF));
            __m128i fixed = _mm_or_si128(_mm_and_si128(infMask, fltMax), _mm_andnot_si128(infMask, vi));
            fixed = _mm_or_si128(_mm_and_si128(zeroMask, sign), _mm_andnot_si128(zeroMask, fixed));
            return _mm_castsi128_ps(fixed);
        }
        else
        {
            if (_mm_movemask_epi8(infMask) == 0)
                return f;
            const __m128i sign = _mm_and_si128(vi, _mm_set1_epi32(static_cast<int>(0x80000000u)));
            const __m128i fltMax = _mm_or_si128(sign, _mm_set1_epi32(0x7F7FFFFF));
            const __m128i zeroMask = _mm_cmpeq_epi32(exp, _mm_setzero_si128());
            __m128i fixed = _mm_or_si128(_mm_and_si128(infMask, fltMax), _mm_andnot_si128(infMask, vi));
            fixed = _mm_or_si128(_mm_and_si128(zeroMask, sign), _mm_andnot_si128(zeroMask, fixed));
            return _mm_castsi128_ps(fixed);
        }
#else
        return _mm_set_ps(vuFastNorm1(src[3]), vuFastNorm1(src[2]), vuFastNorm1(src[1]), vuFastNorm1(src[0]));
#endif
    }

    alignas(16) constexpr uint32_t kVuDestMask[16][4] = {
        {0u, 0u, 0u, 0u},
        {0u, 0u, 0u, 0xFFFFFFFFu},
        {0u, 0u, 0xFFFFFFFFu, 0u},
        {0u, 0u, 0xFFFFFFFFu, 0xFFFFFFFFu},
        {0u, 0xFFFFFFFFu, 0u, 0u},
        {0u, 0xFFFFFFFFu, 0u, 0xFFFFFFFFu},
        {0u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0u},
        {0u, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu},
        {0xFFFFFFFFu, 0u, 0u, 0u},
        {0xFFFFFFFFu, 0u, 0u, 0xFFFFFFFFu},
        {0xFFFFFFFFu, 0u, 0xFFFFFFFFu, 0u},
        {0xFFFFFFFFu, 0u, 0xFFFFFFFFu, 0xFFFFFFFFu},
        {0xFFFFFFFFu, 0xFFFFFFFFu, 0u, 0u},
        {0xFFFFFFFFu, 0xFFFFFFFFu, 0u, 0xFFFFFFFFu},
        {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0u},
        {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu}};

    constexpr uint8_t kVuSseSignToLane[16] = {
        0x0u, 0x8u, 0x4u, 0xCu, 0x2u, 0xAu, 0x6u, 0xEu,
        0x1u, 0x9u, 0x5u, 0xDu, 0x3u, 0xBu, 0x7u, 0xFu};

    inline void vuStoreDestVec(float *dst, __m128 r, uint8_t dest)
    {
        if (dest == 0xFu)
        {
            _mm_storeu_ps(dst, r);
            return;
        }
        if (dest == 0u)
            return;
        const __m128 mask = _mm_load_ps(reinterpret_cast<const float *>(kVuDestMask[dest & 0xFu]));
        const __m128 oldv = _mm_loadu_ps(dst);
        _mm_storeu_ps(dst, _mm_or_ps(_mm_and_ps(mask, r), _mm_andnot_ps(mask, oldv)));
    }

    inline bool vuVecHasInfOrNan(__m128 v)
    {
        const __m128i vi = _mm_castps_si128(v);
        const __m128i expMask = _mm_set1_epi32(0x7F800000);
        return _mm_movemask_epi8(_mm_cmpeq_epi32(_mm_and_si128(vi, expMask), expMask)) != 0;
    }

    inline bool vuVecNeedsNormNoFlags(__m128 v)
    {
        const __m128i vi = _mm_castps_si128(v);
        const __m128i expMask = _mm_set1_epi32(0x7F800000);
        const __m128i absMask = _mm_set1_epi32(0x7FFFFFFF);
        const __m128i zero = _mm_setzero_si128();
        const __m128i exp = _mm_and_si128(vi, expMask);
        const __m128i absVi = _mm_and_si128(vi, absMask);
        const __m128i bad = _mm_or_si128(
            _mm_cmpeq_epi32(exp, expMask),
            _mm_andnot_si128(_mm_cmpeq_epi32(absVi, zero), _mm_cmpeq_epi32(exp, zero)));
        return _mm_movemask_epi8(bad) != 0;
    }

    inline int32_t vuFastFloatToInt(float value, float scale)
    {
        const double scaled = static_cast<double>(value) * static_cast<double>(scale);
        if (scaled >= static_cast<double>(std::numeric_limits<int32_t>::max()))
            return std::numeric_limits<int32_t>::max();
        if (scaled <= static_cast<double>(std::numeric_limits<int32_t>::min()))
            return std::numeric_limits<int32_t>::min();
        return static_cast<int32_t>(scaled);
    }
}

struct VU1Interpreter::VuFastExecCache
{
    struct JitFlagSlot
    {
        uint64_t readyCycle = 0;
        uint16_t mac = 0;
        uint16_t status = 0;
        uint16_t extraSticky = 0;
        uint16_t stickyVal = 0;
        uint32_t clip = 0;
        uint8_t ops = 0; // 1=mac, 2=status, 4=sticky, 8=clip
    };

    struct alignas(16) JitConstPool
    {
        uint32_t absMask[4] = {0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu};
        uint32_t expMask[4] = {0x7F800000u, 0x7F800000u, 0x7F800000u, 0x7F800000u};
        uint32_t signMask[4] = {0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u};
        uint32_t fltMax[4] = {0x7F7FFFFFu, 0x7F7FFFFFu, 0x7F7FFFFFu, 0x7F7FFFFFu};
        uint32_t fltMin[4] = {0x00800000u, 0x00800000u, 0x00800000u, 0x00800000u};
        uint32_t fltMaxMinus2[4] = {0x7F7FFFFEu, 0x7F7FFFFEu, 0x7F7FFFFEu, 0x7F7FFFFEu};
        uint32_t prodLo[4] = {0x20800000u, 0x20800000u, 0x20800000u, 0x20800000u};
        uint32_t prodHi[4] = {0x5E800000u, 0x5E800000u, 0x5E800000u, 0x5E800000u};
        uint32_t xyzMask[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0x00000000u};
        uint32_t zeroVec[4] = {0u, 0u, 0u, 0u};
        float itofScales[4][4] = {
            {1.0f, 1.0f, 1.0f, 1.0f},
            {1.0f / 16.0f, 1.0f / 16.0f, 1.0f / 16.0f, 1.0f / 16.0f},
            {1.0f / 4096.0f, 1.0f / 4096.0f, 1.0f / 4096.0f, 1.0f / 4096.0f},
            {1.0f / 32768.0f, 1.0f / 32768.0f, 1.0f / 32768.0f, 1.0f / 32768.0f}};
        float ftoiScales[4][4] = {
            {1.0f, 1.0f, 1.0f, 1.0f},
            {16.0f, 16.0f, 16.0f, 16.0f},
            {4096.0f, 4096.0f, 4096.0f, 4096.0f},
            {32768.0f, 32768.0f, 32768.0f, 32768.0f}};
        float ftoiLimit[4] = {2147483520.0f, 2147483520.0f, 2147483520.0f, 2147483520.0f};
        uint32_t destExpMask[16][4] = {};
        uint16_t sseSignToMac[16] = {};
        uint16_t sseZeroToMac[16] = {};
    };

    bool programHasFlagRead = true;
    uint8_t entryReadsMacStatus[2048] = {};
    uint8_t pairFastFlags[2048] = {};
    const uint8_t *codePtr = nullptr;
    const PS2Memory *memPtr = nullptr;
    uint64_t gen = 0;
    uint64_t nextSlowCommitCycle = ~0ull;
    alignas(64) FastVuPair fastPairs[2048] = {};

#ifdef _WIN32
    JitConstPool jitConst{};
    JitFlagSlot jitFlagRing[8] = {};
    uint32_t jitFlagRingMask = 0u;
    uint32_t jitVfDirtyMask = 0u;
    uint32_t jitAccDirty = 0u;
    uint32_t jitDataMask = 0u;
    uint32_t jitCodeSize = 0u;
    uint32_t jitPairMask = 0u;
    uint32_t jitPairCount = 0u;
    uint32_t jitProgramEnded = 0u;
    float jitCachedINorm = 0.0f;
    float jitCachedQNorm = 0.0f;
    uint64_t jitXgkickSyncedCycle = 0u;
    uint32_t jitXgkickUncopiedStart = 0u;
    uint32_t jitXgkickSourceEnd = 0u;
    uint64_t jitXgkickEndCycle = 0u;
    uint8_t jitXgkickFastNoWrap = 0u;
    uint64_t jitBudgetEnd = 0u;
    void *jitBlocks[2][2048] = {};
    struct JitPendingLink
    {
        uint32_t targetPair;
        uint32_t dispPos;
    };
    std::vector<JitPendingLink> jitPendingLinks[2];
    void **jitActiveBlocks = nullptr;
    uint8_t *jitCodeMem = nullptr;
    size_t jitCodeCap = 0u;
    size_t jitCodeUsed = 0u;
    size_t jitSharedEnd = 0u;
    void *jitProloguePtr = nullptr;
    void *jitExitCommonPtr = nullptr;
    void *jitUncompiledStubPtr = nullptr;
    void *jitNormTrackPtr = nullptr;
    void *jitNormNoTrackPtr = nullptr;
    void *jitCommitSlotStubPtr = nullptr;
    using JitEnterFn = uint32_t (*)(VU1Interpreter *interp, uint8_t *vuData, uint64_t budgetEnd, VuFastExecCache *cache);

    struct JitOffsets
    {
        int32_t offMState = 0;
        int32_t offMCycle = 0;
        int32_t offVfReady = 0;
        int32_t offViReady = 0;
        int32_t offMaxVfReady = 0;
        int32_t offMaxViReady = 0;
        int32_t offFdivValid = 0;
        int32_t offFdivReady = 0;
        int32_t offFdivValue = 0;
        int32_t offFdivStatusDi = 0;
        int32_t offXgkickActive = 0;
        int32_t offEfuActiveMask = 0;
        int32_t offWorkingClip = 0;
        int32_t offViBackupValid = 0;
        int32_t offViBackupReg = 0;
        int32_t offViBackupVal = 0;

        int32_t offSVf = 0;
        int32_t offSVi = 0;
        int32_t offSAcc = 0;
        int32_t offSQ = 0;
        int32_t offSP = 0;
        int32_t offSI = 0;
        int32_t offSR = 0;
        int32_t offSPc = 0;
        int32_t offSMac = 0;
        int32_t offSClip = 0;
        int32_t offSStatus = 0;
        int32_t offSCycles = 0;
        int32_t offSEbit = 0;
        int32_t offSTop = 0;
        int32_t offSItop = 0;

        int32_t offConst = 0;
        int32_t offFlagRing = 0;
        int32_t offFlagRingMask = 0;
        int32_t offVfDirtyMask = 0;
        int32_t offAccDirty = 0;
        int32_t offDataMask = 0;
        int32_t offPairMask = 0;
        int32_t offProgEnded = 0;
        int32_t offCachedINorm = 0;
        int32_t offCachedQNorm = 0;
        int32_t offXgkickUncopiedStart = 0;
        int32_t offXgkickSourceEnd = 0;
        int32_t offXgkickEndCycle = 0;
        int32_t offXgkickFastNoWrap = 0;
        int32_t offActiveBlocks = 0;
        bool initialized = false;
    } jitOff{};

    ~VuFastExecCache()
    {
        if (jitCodeMem)
        {
            VirtualFree(jitCodeMem, 0, MEM_RELEASE);
            jitCodeMem = nullptr;
        }
    }

    static constexpr uint32_t kVuDestByteMask16[16] = {
        0x0000u, 0xF000u, 0x0F00u, 0xFF00u,
        0x00F0u, 0xF0F0u, 0x0FF0u, 0xFFF0u,
        0x000Fu, 0xF00Fu, 0x0F0Fu, 0xFF0Fu,
        0x00FFu, 0xF0FFu, 0x0FFFu, 0xFFFFu};

    static void jitApplyFlagSlot(VU1Interpreter *interp, JitFlagSlot &f)
    {
        if (f.ops & 0x1u)
            interp->m_state.mac = f.mac;
        if (f.ops & 0x2u)
        {
            const uint32_t current = f.status & 0xFu;
            interp->m_state.status = (interp->m_state.status & 0xFF0u) | current | ((current | f.extraSticky) << 6);
        }
        if (f.ops & 0x4u)
            interp->m_state.status = (interp->m_state.status & 0x03Fu) | f.stickyVal;
        if (f.ops & 0x8u)
            interp->m_state.clip = f.clip;
        f.ops = 0u;
    }

    static void jitCommitFlagRingUpTo(VU1Interpreter *interp, uint64_t targetCycle)
    {
        VuFastExecCache &fc = *interp->m_fastExecCache;
        uint32_t mask = fc.jitFlagRingMask;
        if (mask == 0u)
            return;
        while (mask != 0u)
        {
            uint32_t bestIdx = 8u;
            uint64_t bestCycle = UINT64_MAX;
            for (uint32_t tmp = mask; tmp != 0u; tmp &= tmp - 1u)
            {
                const uint32_t idx = static_cast<uint32_t>(std::countr_zero(tmp));
                const uint64_t rc = fc.jitFlagRing[idx].readyCycle;
                if (rc <= targetCycle && rc < bestCycle)
                {
                    bestCycle = rc;
                    bestIdx = idx;
                }
            }
            if (bestIdx >= 8u)
                break;
            jitApplyFlagSlot(interp, fc.jitFlagRing[bestIdx]);
            mask &= ~(1u << bestIdx);
        }
        fc.jitFlagRingMask = mask;
    }

    static void jitQueueFlagSlot(VU1Interpreter *interp, uint64_t readyCycle, uint16_t mac, uint16_t status, uint16_t extraSticky)
    {
        VuFastExecCache &fc = *interp->m_fastExecCache;
        const uint32_t slotIdx = static_cast<uint32_t>(readyCycle & 7u);
        const uint32_t sBit = 1u << slotIdx;
        JitFlagSlot &f = fc.jitFlagRing[slotIdx];
        if ((fc.jitFlagRingMask & sBit) == 0u)
            f.ops = 0u;
        f.readyCycle = readyCycle;
        f.mac = mac;
        f.status = status;
        f.extraSticky = extraSticky;
        f.ops |= 0x3u;
        fc.jitFlagRingMask |= sBit;
    }

    static void jitDrainFlagRingToPipeline(VU1Interpreter *interp)
    {
        VuFastExecCache &fc = *interp->m_fastExecCache;
        uint32_t mask = fc.jitFlagRingMask;
        if (mask == 0u)
            return;
        for (uint32_t slotIdx = 0u; slotIdx < 8u; ++slotIdx)
        {
            const uint32_t sBit = 1u << slotIdx;
            if ((mask & sBit) == 0u)
                continue;
            JitFlagSlot &f = fc.jitFlagRing[slotIdx];
            const uint64_t rc = f.readyCycle;
            if (f.ops & 0x3u)
            {
                const uint32_t freeMask = (~interp->m_flagActiveMask) & ((1u << kMaxFlagEntries) - 1u);
                if (freeMask != 0u)
                {
                    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
                    interp->m_flagActiveMask |= (1u << idx);
                    FlagPipelineEntry &entry = interp->m_flagPipeline[idx];
                    entry = {};
                    entry.valid = true;
                    entry.issueCycle = rc - kFmacLatency;
                    entry.readyCycle = rc;
                    entry.mac = f.mac;
                    entry.status = f.status;
                    entry.extraSticky = f.extraSticky;
                    entry.writesMac = (f.ops & 0x1u) != 0u;
                    entry.writesStatus = (f.ops & 0x2u) != 0u;
                    if (interp->m_nextFlagCommitCycle == 0u || rc < interp->m_nextFlagCommitCycle)
                        interp->m_nextFlagCommitCycle = rc;
                }
            }
            if (f.ops & 0x4u)
            {
                const uint32_t freeMask = (~interp->m_flagActiveMask) & ((1u << kMaxFlagEntries) - 1u);
                if (freeMask != 0u)
                {
                    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
                    interp->m_flagActiveMask |= (1u << idx);
                    FlagPipelineEntry &entry = interp->m_flagPipeline[idx];
                    entry = {};
                    entry.valid = true;
                    entry.issueCycle = rc - kFmacLatency;
                    entry.readyCycle = rc;
                    entry.status = f.stickyVal;
                    entry.writesSticky = true;
                    if (interp->m_nextFlagCommitCycle == 0u || rc < interp->m_nextFlagCommitCycle)
                        interp->m_nextFlagCommitCycle = rc;
                }
            }
            if (f.ops & 0x8u)
            {
                const uint32_t freeMask = (~interp->m_flagActiveMask) & ((1u << kMaxFlagEntries) - 1u);
                if (freeMask != 0u)
                {
                    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
                    interp->m_flagActiveMask |= (1u << idx);
                    FlagPipelineEntry &entry = interp->m_flagPipeline[idx];
                    entry = {};
                    entry.valid = true;
                    entry.issueCycle = rc - kFmacLatency;
                    entry.readyCycle = rc;
                    entry.clip = f.clip;
                    entry.writesClip = true;
                    if (interp->m_nextFlagCommitCycle == 0u || rc < interp->m_nextFlagCommitCycle)
                        interp->m_nextFlagCommitCycle = rc;
                }
            }
            f.ops = 0u;
            mask &= ~sBit;
        }
        fc.jitFlagRingMask = 0u;
    }

    static void jitUpdateXgkickBounds(VU1Interpreter *interp) noexcept
    {
        VuFastExecCache &fc = *interp->m_fastExecCache;
        const auto &xg = interp->m_xgkick;
        const uint32_t dataSize = interp->m_activeVuDataSize;
        if (!xg.active || dataSize < 16u)
        {
            fc.jitXgkickFastNoWrap = 0u;
            return;
        }
        const uint32_t dataMask = ((dataSize & (dataSize - 1u)) == 0u) ? (dataSize - 1u) : 0u;
        if (xg.currentTagEop && xg.currentTagEnd >= xg.copiedBytes &&
            static_cast<uint64_t>(xg.sourceAddress) + xg.totalBytes <= dataSize)
        {
            fc.jitXgkickUncopiedStart = xg.sourceAddress + xg.copiedBytes;
            fc.jitXgkickSourceEnd = xg.sourceAddress + xg.totalBytes;
            const uint32_t remQwords = (xg.totalBytes > xg.copiedBytes) ? ((xg.totalBytes - xg.copiedBytes) >> 4u) : 0u;
            const uint64_t needCredits = static_cast<uint64_t>(remQwords) * 2ull;
            const uint64_t remCycles = (needCredits > xg.cycleCredit) ? (needCredits - xg.cycleCredit) : 0ull;
            fc.jitXgkickEndCycle = fc.jitXgkickSyncedCycle + remCycles;
            fc.jitXgkickFastNoWrap = 1u;
            return;
        }
        if (!xg.currentTagEop && xg.currentTagEnd > xg.copiedBytes &&
            static_cast<uint64_t>(xg.sourceAddress) + xg.currentTagEnd <= dataSize)
        {
            fc.jitXgkickUncopiedStart = xg.sourceAddress + xg.copiedBytes;
            fc.jitXgkickSourceEnd = xg.sourceAddress + xg.currentTagEnd;
            const uint32_t remQwords = (xg.currentTagEnd - xg.copiedBytes) >> 4u;
            const uint64_t needCredits = static_cast<uint64_t>(remQwords) * 2ull;
            const uint64_t remCycles = (needCredits > xg.cycleCredit) ? (needCredits - xg.cycleCredit) : 0ull;
            fc.jitXgkickEndCycle = fc.jitXgkickSyncedCycle + remCycles;
            fc.jitXgkickFastNoWrap = 1u;
            return;
        }
        if (xg.currentTagEnd == 0u || (!xg.currentTagEop && xg.copiedBytes >= xg.currentTagEnd))
        {
            const uint32_t nextSrc = dataMask ? ((xg.sourceAddress + xg.copiedBytes) & dataMask)
                                              : ((xg.sourceAddress + xg.copiedBytes) % dataSize);
            if (static_cast<uint64_t>(nextSrc) + 16u <= dataSize)
            {
                fc.jitXgkickUncopiedStart = nextSrc;
                fc.jitXgkickSourceEnd = nextSrc + 16u;
                const uint64_t remCycles = (xg.cycleCredit >= 2u) ? 0ull : static_cast<uint64_t>(2u - xg.cycleCredit);
                fc.jitXgkickEndCycle = fc.jitXgkickSyncedCycle + remCycles;
                fc.jitXgkickFastNoWrap = 1u;
                return;
            }
        }
        fc.jitXgkickFastNoWrap = 0u;
    }

    static void jitSyncXgkick(VU1Interpreter *interp)
    {
        VuFastExecCache &fc = *interp->m_fastExecCache;
        if (!interp->m_xgkick.active)
        {
            fc.jitXgkickSyncedCycle = interp->m_cycle;
            fc.jitXgkickFastNoWrap = 0u;
            return;
        }
        if (interp->m_cycle <= fc.jitXgkickSyncedCycle)
            return;
        const uint64_t delta = interp->m_cycle - fc.jitXgkickSyncedCycle;
        fc.jitXgkickSyncedCycle = interp->m_cycle;
        if (delta > 1u)
            interp->m_xgkick.cycleCredit += static_cast<uint32_t>(delta - 1u);
        interp->progressXgkick();
        jitUpdateXgkickBounds(interp);
    }

    static void jitExecXgkick(VU1Interpreter *interp, uint32_t pairIdx)
    {
        VuFastExecCache &fc = *interp->m_fastExecCache;
        jitSyncXgkick(interp);
        while (interp->m_xgkick.active && interp->m_cycle < fc.jitBudgetEnd)
        {
            uint64_t nextEvent = fc.jitBudgetEnd;
            if (fc.jitXgkickFastNoWrap != 0u)
            {
                const uint64_t xgTarget = (fc.jitXgkickEndCycle > interp->m_cycle) ? fc.jitXgkickEndCycle : (interp->m_cycle + 1ull);
                if (xgTarget < nextEvent)
                    nextEvent = xgTarget;
            }
            else
            {
                const uint32_t credit = interp->m_xgkick.cycleCredit;
                const uint64_t need = (credit >= 2u) ? 1ull : static_cast<uint64_t>(2u - credit);
                const uint64_t xgStep = interp->m_cycle + need;
                if (xgStep < nextEvent)
                    nextEvent = xgStep;
            }
            if (fc.jitFlagRingMask != 0u)
            {
                for (uint32_t tmp = fc.jitFlagRingMask; tmp != 0u; tmp &= tmp - 1u)
                {
                    const uint64_t rc = fc.jitFlagRing[std::countr_zero(tmp)].readyCycle;
                    if (rc > interp->m_cycle && rc < nextEvent)
                        nextEvent = rc;
                    else if (rc <= interp->m_cycle && (interp->m_cycle + 1ull) < nextEvent)
                        nextEvent = interp->m_cycle + 1ull;
                }
            }
            if (interp->m_fdiv.valid)
            {
                const uint64_t rc = interp->m_fdiv.readyCycle;
                if (rc > interp->m_cycle && rc < nextEvent)
                    nextEvent = rc;
                else if (rc <= interp->m_cycle && (interp->m_cycle + 1ull) < nextEvent)
                    nextEvent = interp->m_cycle + 1ull;
            }

            if (nextEvent <= interp->m_cycle)
                nextEvent = interp->m_cycle + 1ull;

            interp->m_cycle = nextEvent;
            interp->m_state.cycles = nextEvent;
            if (fc.jitFlagRingMask != 0u)
                jitCommitFlagRingUpTo(interp, nextEvent);
            if (interp->m_fdiv.valid && nextEvent >= interp->m_fdiv.readyCycle)
            {
                interp->m_state.q = interp->m_fdiv.value;
                const uint32_t currentDi = interp->m_fdiv.statusDi & 0x30u;
                interp->m_state.status = (interp->m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
                interp->m_fdiv.valid = false;
                fc.jitCachedQNorm = interp->normalizeOperand(interp->m_state.q);
            }
            jitSyncXgkick(interp);
        }
        if (!interp->m_xgkick.active)
        {
            const FastVuPair &fp = fc.fastPairs[pairIdx];
            interp->startXgkick(static_cast<uint32_t>(static_cast<uint16_t>(interp->m_state.vi[fp.lViS])));
            fc.jitXgkickSyncedCycle = interp->m_cycle;
        }
        jitUpdateXgkickBounds(interp);
    }

    static void jitCommitFlagSlotByCycle(VU1Interpreter *interp)
    {
        jitCommitFlagRingUpTo(interp, interp->m_cycle);
    }

    static void jitFinishFmacSlow(VU1Interpreter *interp, uint32_t pairIdx, float *vecPtr, uint32_t isProdAndNeedFlags)
    {
        VuFastExecCache &fc = *interp->m_fastExecCache;
        const FastVuPair &fp = fc.fastPairs[pairIdx];
        const bool isProd = (isProdAndNeedFlags & 1u) != 0u;
        const bool trackFlags = (isProdAndNeedFlags & 2u) != 0u;
        if (!trackFlags)
        {
            uint32_t ignored = 0u;
            for (uint32_t c = 0u; c < 4u; ++c)
                if (fp.uDest & (0x8u >> c))
                    vecPtr[c] = interp->normalizeResult(vecPtr[c], ignored);
            return;
        }
        interp->m_currentUpperInstruction = fp.upper;
        uint8_t laneFlags[4]{};
        interp->normalizeFmacResult(vecPtr, fp.uDest, laneFlags);
        const uint32_t extra = isProd ? interp->calculateFmacProductSticky(fp.uDest) : 0u;
        uint32_t mac = 0u;
        uint32_t status = 0u;
        for (uint32_t c = 0u; c < 4u; ++c)
        {
            const uint8_t lane = static_cast<uint8_t>(1u << (3u - c));
            if ((fp.uDest & lane) == 0u)
                continue;
            const uint32_t fl = laneFlags[c];
            if (fl & 0x1u) mac |= lane;
            if (fl & 0x2u) mac |= static_cast<uint32_t>(lane) << 4;
            if (fl & 0x4u) mac |= static_cast<uint32_t>(lane) << 8;
            if (fl & 0x8u) mac |= static_cast<uint32_t>(lane) << 12;
            status |= fl;
        }
        jitQueueFlagSlot(interp, interp->m_cycle + kFmacLatency, static_cast<uint16_t>(mac),
                         static_cast<uint16_t>(status), static_cast<uint16_t>(extra));
    }

    static void jitExecClip(VU1Interpreter *interp, uint32_t pairIdx)
    {
        VuFastExecCache &fc = *interp->m_fastExecCache;
        const FastVuPair &fp = fc.fastPairs[pairIdx];
        uint32_t wBits = 0u;
        std::memcpy(&wBits, &interp->m_state.vf[fp.uFt][3], sizeof(wBits));
        const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;
        auto exceeds = [limit](float value, uint32_t signMask) -> bool
        {
            uint32_t bits = 0u;
            std::memcpy(&bits, &value, sizeof(bits));
            bits ^= signMask;
            int32_t orderedBits = 0;
            std::memcpy(&orderedBits, &bits, sizeof(orderedBits));
            return orderedBits > limit;
        };
        uint32_t flags = 0u;
        if (exceeds(interp->m_state.vf[fp.uFs][0], 0x00000000u)) flags |= 0x01u;
        if (exceeds(interp->m_state.vf[fp.uFs][0], 0x80000000u)) flags |= 0x02u;
        if (exceeds(interp->m_state.vf[fp.uFs][1], 0x00000000u)) flags |= 0x04u;
        if (exceeds(interp->m_state.vf[fp.uFs][1], 0x80000000u)) flags |= 0x08u;
        if (exceeds(interp->m_state.vf[fp.uFs][2], 0x00000000u)) flags |= 0x10u;
        if (exceeds(interp->m_state.vf[fp.uFs][2], 0x80000000u)) flags |= 0x20u;
        interp->m_workingClip = ((interp->m_workingClip << 6) | (flags & 0x3Fu)) & 0xFFFFFFu;
        const uint64_t rc = interp->m_cycle + kFmacLatency;
        const uint32_t slotIdx = static_cast<uint32_t>(rc & 7u);
        const uint32_t sBit = 1u << slotIdx;
        JitFlagSlot &f = fc.jitFlagRing[slotIdx];
        if ((fc.jitFlagRingMask & sBit) == 0u) f.ops = 0u;
        f.readyCycle = rc;
        f.clip = interp->m_workingClip;
        f.ops |= 0x8u;
        fc.jitFlagRingMask |= sBit;
    }

    static void jitExecFcset(VU1Interpreter *interp, uint32_t immVal)
    {
        VuFastExecCache &fc = *interp->m_fastExecCache;
        interp->m_workingClip = immVal & 0xFFFFFFu;
        const uint64_t rc = interp->m_cycle + kFmacLatency;
        const uint32_t slotIdx = static_cast<uint32_t>(rc & 7u);
        const uint32_t sBit = 1u << slotIdx;
        JitFlagSlot &f = fc.jitFlagRing[slotIdx];
        if ((fc.jitFlagRingMask & sBit) == 0u) f.ops = 0u;
        f.readyCycle = rc;
        f.clip = interp->m_workingClip;
        f.ops |= 0x8u;
        fc.jitFlagRingMask |= sBit;
    }

    static void jitExecFsset(VU1Interpreter *interp, uint32_t immVal)
    {
        VuFastExecCache &fc = *interp->m_fastExecCache;
        const uint64_t rc = interp->m_cycle + kFmacLatency;
        const uint32_t slotIdx = static_cast<uint32_t>(rc & 7u);
        const uint32_t sBit = 1u << slotIdx;
        JitFlagSlot &f = fc.jitFlagRing[slotIdx];
        if ((fc.jitFlagRingMask & sBit) == 0u) f.ops = 0u;
        f.readyCycle = rc;
        f.stickyVal = static_cast<uint16_t>(immVal) & 0xFC0u;
        f.ops = static_cast<uint8_t>((f.ops & ~0x2u) | 0x4u);
        fc.jitFlagRingMask |= sBit;
    }

    static void jitSyncFdiv(VU1Interpreter *interp, uint32_t waitReady)
    {
        VuFastExecCache &fc = *interp->m_fastExecCache;
        if (!interp->m_fdiv.valid)
            return;
        if (waitReady && interp->m_cycle < interp->m_fdiv.readyCycle)
        {
            const uint64_t target = std::min(interp->m_fdiv.readyCycle, fc.jitBudgetEnd);
            interp->m_cycle = target;
            interp->m_state.cycles = target;
            if (fc.jitFlagRingMask != 0u)
                jitCommitFlagRingUpTo(interp, target);
            if (interp->m_xgkick.active)
                jitSyncXgkick(interp);
        }
        if (interp->m_fdiv.valid && interp->m_cycle >= interp->m_fdiv.readyCycle)
        {
            interp->m_state.q = interp->m_fdiv.value;
            const uint32_t currentDi = interp->m_fdiv.statusDi & 0x30u;
            interp->m_state.status = (interp->m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
            interp->m_fdiv.valid = false;
            fc.jitCachedQNorm = interp->normalizeOperand(interp->m_state.q);
        }
    }

    static void jitExecFdiv(VU1Interpreter *interp, uint32_t pairIdx)
    {
        VuFastExecCache &fc = *interp->m_fastExecCache;
        jitSyncFdiv(interp, 1u);
        if (interp->m_cycle >= fc.jitBudgetEnd)
            return;
        const FastVuPair &fp = fc.fastPairs[pairIdx];
        if (fp.lKind == L_WAITQ)
            return;
        if (fp.lKind == L_DIV)
        {
            const float num = vuFastNorm1(interp->m_state.vf[fp.lVfS][fp.lComp]);
            const float den = vuFastNorm1(interp->m_state.vf[fp.lVfT][fp.lFtf]);
            uint32_t statusDi = 0u;
            float result = 0.0f;
            if (den == 0.0f)
            {
                statusDi = (num == 0.0f) ? 0x10u : 0x20u;
                result = (std::signbit(num) != std::signbit(den))
                             ? -std::numeric_limits<float>::max()
                             : std::numeric_limits<float>::max();
            }
            else
                result = num / den;
            interp->queueQ(result, 7u, statusDi);
        }
        else if (fp.lKind == L_SQRT)
        {
            const float val = vuFastNorm1(interp->m_state.vf[fp.lVfT][fp.lFtf]);
            interp->queueQ(std::sqrt(std::fabs(val)), 7u, val < 0.0f ? 0x10u : 0u);
        }
        else if (fp.lKind == L_RSQRT)
        {
            const float num = vuFastNorm1(interp->m_state.vf[fp.lVfS][fp.lComp]);
            const float radicand = vuFastNorm1(interp->m_state.vf[fp.lVfT][fp.lFtf]);
            const float den = std::sqrt(std::fabs(radicand));
            uint32_t statusDi = radicand < 0.0f ? 0x10u : 0u;
            float result = 0.0f;
            if (den != 0.0f)
                result = num / den;
            else
            {
                statusDi = (num == 0.0f) ? 0x10u : 0x20u;
                result = std::signbit(num) ? -std::numeric_limits<float>::max() : std::numeric_limits<float>::max();
            }
            interp->queueQ(result, 13u, statusDi);
        }
    }

    static void jitExecFtoi(VU1Interpreter *interp, uint32_t pairIdx, int32_t *outArr)
    {
        static constexpr float kFtoiScales[4] = {1.0f, 16.0f, 4096.0f, 32768.0f};
        const FastVuPair &fp = interp->m_fastExecCache->fastPairs[pairIdx];
        const float scale = kFtoiScales[fp.uBc];
        const __m128 vs = vuFastNorm4VecT<true>(interp->m_state.vf[fp.uFs]);
        alignas(16) float vsArr[4];
        _mm_store_ps(vsArr, vs);
        for (int c = 0; c < 4; ++c)
            outArr[c] = vuFastFloatToInt(vsArr[c], scale);
    }

    static void jitSyncEfu(VU1Interpreter *interp, uint32_t waitAll)
    {
        VuFastExecCache &fc = *interp->m_fastExecCache;
        if (interp->m_efuActiveMask == 0u)
            return;
        if (waitAll)
        {
            uint64_t target = interp->m_cycle;
            for (uint32_t m = interp->m_efuActiveMask; m != 0u; m &= m - 1u)
            {
                const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
                if (interp->m_efu[idx].readyCycle > target)
                    target = interp->m_efu[idx].readyCycle;
            }
            if (target > interp->m_cycle)
            {
                target = std::min(target, fc.jitBudgetEnd);
                interp->m_cycle = target;
                interp->m_state.cycles = target;
                if (fc.jitFlagRingMask != 0u)
                    jitCommitFlagRingUpTo(interp, target);
                if (interp->m_xgkick.active)
                    jitSyncXgkick(interp);
                if (interp->m_fdiv.valid && interp->m_cycle >= interp->m_fdiv.readyCycle)
                    jitSyncFdiv(interp, 0u);
            }
        }
        while (interp->m_efuActiveMask != 0u)
        {
            uint32_t bestIdx = 4u;
            uint64_t bestCycle = UINT64_MAX;
            for (uint32_t m = interp->m_efuActiveMask; m != 0u; m &= m - 1u)
            {
                const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
                const uint64_t rc = interp->m_efu[idx].readyCycle;
                if (rc <= interp->m_cycle && rc < bestCycle)
                {
                    bestCycle = rc;
                    bestIdx = idx;
                }
            }
            if (bestIdx >= 4u)
                break;
            ScalarPipelineEntry &entry = interp->m_efu[bestIdx];
            interp->m_state.p = entry.value;
            entry.valid = false;
            interp->m_efuActiveMask &= ~(1u << bestIdx);
        }
    }

    static void jitSyncReadyEfu(VU1Interpreter *interp)
    {
        jitSyncEfu(interp, 0u);
    }

    static void jitExecEfu(VU1Interpreter *interp, uint32_t pairIdx)
    {
        VuFastExecCache &fc = *interp->m_fastExecCache;
        const FastVuPair &fp = fc.fastPairs[pairIdx];
        if (fp.lKind == L_WAITP)
        {
            jitSyncEfu(interp, 1u);
            return;
        }
        if (interp->m_cycle < interp->m_efuResourceReady)
        {
            const uint64_t target = std::min(interp->m_efuResourceReady, fc.jitBudgetEnd);
            interp->m_cycle = target;
            interp->m_state.cycles = target;
            if (fc.jitFlagRingMask != 0u)
                jitCommitFlagRingUpTo(interp, target);
            if (interp->m_xgkick.active)
                jitSyncXgkick(interp);
            if (interp->m_fdiv.valid && interp->m_cycle >= interp->m_fdiv.readyCycle)
                jitSyncFdiv(interp, 0u);
        }
        jitSyncEfu(interp, 0u);
        if (interp->m_cycle >= fc.jitBudgetEnd)
            return;
        switch (fp.lKind)
        {
        case L_ESADD:
        {
            const float x = vuFastNorm1(interp->m_state.vf[fp.lVfS][0]);
            const float y = vuFastNorm1(interp->m_state.vf[fp.lVfS][1]);
            const float z = vuFastNorm1(interp->m_state.vf[fp.lVfS][2]);
            interp->queueP(x * x + y * y + z * z, 11u);
            break;
        }
        case L_ERSADD:
        {
            const float x = vuFastNorm1(interp->m_state.vf[fp.lVfS][0]);
            const float y = vuFastNorm1(interp->m_state.vf[fp.lVfS][1]);
            const float z = vuFastNorm1(interp->m_state.vf[fp.lVfS][2]);
            const float sum = x * x + y * y + z * z;
            interp->queueP(sum != 0.0f ? 1.0f / sum : sum, 18u);
            break;
        }
        case L_ELENG:
        {
            const float x = vuFastNorm1(interp->m_state.vf[fp.lVfS][0]);
            const float y = vuFastNorm1(interp->m_state.vf[fp.lVfS][1]);
            const float z = vuFastNorm1(interp->m_state.vf[fp.lVfS][2]);
            interp->queueP(std::sqrt(x * x + y * y + z * z), 18u);
            break;
        }
        case L_ERLENG:
        {
            const float x = vuFastNorm1(interp->m_state.vf[fp.lVfS][0]);
            const float y = vuFastNorm1(interp->m_state.vf[fp.lVfS][1]);
            const float z = vuFastNorm1(interp->m_state.vf[fp.lVfS][2]);
            const float len = std::sqrt(x * x + y * y + z * z);
            interp->queueP(len != 0.0f ? 1.0f / len : len, 24u);
            break;
        }
        case L_ESUM:
        {
            const float sum = vuFastNorm1(interp->m_state.vf[fp.lVfS][0]) +
                              vuFastNorm1(interp->m_state.vf[fp.lVfS][1]) +
                              vuFastNorm1(interp->m_state.vf[fp.lVfS][2]) +
                              vuFastNorm1(interp->m_state.vf[fp.lVfS][3]);
            interp->queueP(sum, 12u);
            break;
        }
        case L_ESQRT:
        {
            const float value = vuFastNorm1(interp->m_state.vf[fp.lVfS][fp.lComp]);
            interp->queueP(value >= 0.0f ? std::sqrt(value) : value, 12u);
            break;
        }
        case L_ERSQRT:
        {
            const float value = vuFastNorm1(interp->m_state.vf[fp.lVfS][fp.lComp]);
            float result = value;
            if (result >= 0.0f)
            {
                result = std::sqrt(result);
                if (result != 0.0f)
                    result = 1.0f / result;
            }
            interp->queueP(result, 18u);
            break;
        }
        case L_ERCPR:
        {
            const float value = vuFastNorm1(interp->m_state.vf[fp.lVfS][fp.lComp]);
            interp->queueP(value != 0.0f ? 1.0f / value : value, 12u);
            break;
        }
        default:
            break;
        }
    }

    static void jitExecRop(VU1Interpreter *interp, uint32_t pairIdx, float *outArr)
    {
        const FastVuPair &fp = interp->m_fastExecCache->fastPairs[pairIdx];
        switch (fp.lKind)
        {
        case L_RNEXT:
        {
            const uint32_t x = (interp->m_state.r >> 4) & 1u;
            const uint32_t y = (interp->m_state.r >> 22) & 1u;
            interp->m_state.r = (((interp->m_state.r << 1) ^ x ^ y) & 0x007FFFFFu) | 0x3F800000u;
            if (outArr)
            {
                float value = 0.0f;
                std::memcpy(&value, &interp->m_state.r, sizeof(value));
                outArr[0] = outArr[1] = outArr[2] = outArr[3] = value;
            }
            break;
        }
        case L_RGET:
            if (outArr)
            {
                float value = 0.0f;
                std::memcpy(&value, &interp->m_state.r, sizeof(value));
                outArr[0] = outArr[1] = outArr[2] = outArr[3] = value;
            }
            break;
        case L_RINIT:
        {
            uint32_t bits = 0u;
            std::memcpy(&bits, &interp->m_state.vf[fp.lVfS][fp.lComp], sizeof(bits));
            interp->m_state.r = 0x3F800000u | (bits & 0x007FFFFFu);
            break;
        }
        case L_RXOR:
        {
            uint32_t bits = 0u;
            std::memcpy(&bits, &interp->m_state.vf[fp.lVfS][fp.lComp], sizeof(bits));
            interp->m_state.r = 0x3F800000u | ((interp->m_state.r ^ bits) & 0x007FFFFFu);
            break;
        }
        default:
            break;
        }
    }

    static void jitOnEbitExit(VU1Interpreter *interp)
    {
        VuFastExecCache &fc = *interp->m_fastExecCache;
        fc.jitProgramEnded = 1u;
        uint64_t endTarget = interp->m_cycle;
        if (interp->m_maxVfReadyCycle > endTarget) endTarget = interp->m_maxVfReadyCycle;
        if (interp->m_maxViReadyCycle > endTarget) endTarget = interp->m_maxViReadyCycle;
        for (uint32_t s = 0u; s < 8u; ++s)
        {
            if ((fc.jitFlagRingMask & (1u << s)) != 0u && fc.jitFlagRing[s].readyCycle > endTarget)
                endTarget = fc.jitFlagRing[s].readyCycle;
        }
        if (endTarget > interp->m_cycle)
        {
            interp->m_cycle = endTarget;
            interp->m_state.cycles = endTarget;
        }
        if (interp->m_xgkick.active)
            jitSyncXgkick(interp);
        jitCommitFlagRingUpTo(interp, ~0ull);
        jitSyncFdiv(interp, 1u);
        jitSyncEfu(interp, 1u);
    }

    enum GpReg : uint8_t
    {
        RAX = 0, RCX = 1, RDX = 2, RBX = 3, RSP = 4, RBP = 5, RSI = 6, RDI = 7,
        R8 = 8, R9 = 9, R10 = 10, R11 = 11, R12 = 12, R13 = 13, R14 = 14, R15 = 15
    };
    enum XmmReg : uint8_t
    {
        XMM0 = 0, XMM1 = 1, XMM2 = 2, XMM3 = 3, XMM4 = 4, XMM5 = 5, XMM6 = 6
    };

    struct X64Asm
    {
        uint8_t *buf = nullptr;
        size_t cap = 0u;
        size_t pos = 0u;

        void emitU8(uint8_t v) { if (pos < cap) buf[pos] = v; ++pos; }
        void emitU16(uint16_t v) { if (pos + 2u <= cap) std::memcpy(buf + pos, &v, 2u); pos += 2u; }
        void emitU32(uint32_t v) { if (pos + 4u <= cap) std::memcpy(buf + pos, &v, 4u); pos += 4u; }
        void emitI32(int32_t v) { if (pos + 4u <= cap) std::memcpy(buf + pos, &v, 4u); pos += 4u; }
        void emitU64(uint64_t v) { if (pos + 8u <= cap) std::memcpy(buf + pos, &v, 8u); pos += 8u; }

        void emitRex(bool W, uint8_t reg, uint8_t idx, uint8_t base)
        {
            const uint8_t v = 0x40u | (W ? 8u : 0u) | ((reg >> 3) << 2) | ((idx >> 3) << 1) | (base >> 3);
            if (v != 0x40u) emitU8(v);
        }
        void emitRexAlways(bool W, uint8_t reg, uint8_t idx, uint8_t base)
        {
            emitU8(0x40u | (W ? 8u : 0u) | ((reg >> 3) << 2) | ((idx >> 3) << 1) | (base >> 3));
        }

        void emitModRmDisp(uint8_t regField, uint8_t base, int32_t disp)
        {
            const uint8_t r3 = regField & 7u;
            const uint8_t b3 = base & 7u;
            uint8_t mod = 0u;
            if (disp != 0 || b3 == 5u)
                mod = (disp >= -128 && disp <= 127) ? 1u : 2u;
            emitU8(static_cast<uint8_t>((mod << 6) | (r3 << 3) | b3));
            if (b3 == 4u) emitU8(0x24u);
            if (mod == 1u) emitU8(static_cast<uint8_t>(static_cast<int8_t>(disp)));
            else if (mod == 2u) emitI32(disp);
        }

        void emitModRmSib(uint8_t regField, uint8_t base, uint8_t idx, uint8_t scale, int32_t disp)
        {
            const uint8_t r3 = regField & 7u;
            const uint8_t b3 = base & 7u;
            const uint8_t i3 = idx & 7u;
            uint8_t mod = 0u;
            if (disp != 0 || b3 == 5u)
                mod = (disp >= -128 && disp <= 127) ? 1u : 2u;
            emitU8(static_cast<uint8_t>((mod << 6) | (r3 << 3) | 4u));
            emitU8(static_cast<uint8_t>((scale << 6) | (i3 << 3) | b3));
            if (mod == 1u) emitU8(static_cast<uint8_t>(static_cast<int8_t>(disp)));
            else if (mod == 2u) emitI32(disp);
        }

        void emitVex3(uint8_t map, uint8_t W, uint8_t pp, uint8_t reg, uint8_t vvvv, uint8_t b, uint8_t x = 0u)
        {
            emitU8(0xC4u);
            emitU8(static_cast<uint8_t>(
                (((reg >> 3) ^ 1u) << 7) |
                (((x >> 3) ^ 1u) << 6) |
                (((b >> 3) ^ 1u) << 5) |
                (map & 0x1Fu)));
            emitU8(static_cast<uint8_t>(
                ((W & 1u) << 7) |
                (((~vvvv) & 0xFu) << 3) |
                (pp & 3u)));
        }

        void vmovupsLoad(uint8_t dst, uint8_t base, int32_t disp)
        {
            emitVex3(1u, 0u, 0u, dst, 0u, base);
            emitU8(0x10u);
            emitModRmDisp(dst, base, disp);
        }
        void vmovupsLoadSib(uint8_t dst, uint8_t base, uint8_t idx)
        {
            emitVex3(1u, 0u, 0u, dst, 0u, base, idx);
            emitU8(0x10u);
            emitModRmSib(dst, base, idx, 0u, 0);
        }
        void vmovupsStore(uint8_t base, int32_t disp, uint8_t src)
        {
            emitVex3(1u, 0u, 0u, src, 0u, base);
            emitU8(0x11u);
            emitModRmDisp(src, base, disp);
        }
        void vmovupsStoreSib(uint8_t base, uint8_t idx, uint8_t src)
        {
            emitVex3(1u, 0u, 0u, src, 0u, base, idx);
            emitU8(0x11u);
            emitModRmSib(src, base, idx, 0u, 0);
        }
        void vmovdquLoad(uint8_t dst, uint8_t base, int32_t disp)
        {
            emitVex3(1u, 0u, 2u, dst, 0u, base);
            emitU8(0x6Fu);
            emitModRmDisp(dst, base, disp);
        }
        void vmovdquStore(uint8_t base, int32_t disp, uint8_t src)
        {
            emitVex3(1u, 0u, 2u, src, 0u, base);
            emitU8(0x7Fu);
            emitModRmDisp(src, base, disp);
        }
        void vmovaps(uint8_t dst, uint8_t src)
        {
            if (dst == src) return;
            emitVex3(1u, 0u, 0u, dst, 0u, src);
            emitU8(0x28u);
            emitU8(static_cast<uint8_t>(0xC0u | ((dst & 7u) << 3) | (src & 7u)));
        }
        void vbroadcastss(uint8_t dst, uint8_t base, int32_t disp)
        {
            emitVex3(2u, 0u, 1u, dst, 0u, base);
            emitU8(0x18u);
            emitModRmDisp(dst, base, disp);
        }
        void vps3op(uint8_t op, uint8_t dst, uint8_t s1, uint8_t s2)
        {
            emitVex3(1u, 0u, 0u, dst, s1, s2);
            emitU8(op);
            emitU8(static_cast<uint8_t>(0xC0u | ((dst & 7u) << 3) | (s2 & 7u)));
        }
        void vps3opMem(uint8_t op, uint8_t dst, uint8_t s1, uint8_t base, int32_t disp)
        {
            emitVex3(1u, 0u, 0u, dst, s1, base);
            emitU8(op);
            emitModRmDisp(dst, base, disp);
        }
        void vp66op(uint8_t op, uint8_t dst, uint8_t s1, uint8_t s2)
        {
            emitVex3(1u, 0u, 1u, dst, s1, s2);
            emitU8(op);
            emitU8(static_cast<uint8_t>(0xC0u | ((dst & 7u) << 3) | (s2 & 7u)));
        }
        void vp66opMem(uint8_t op, uint8_t dst, uint8_t s1, uint8_t base, int32_t disp)
        {
            emitVex3(1u, 0u, 1u, dst, s1, base);
            emitU8(op);
            emitModRmDisp(dst, base, disp);
        }
        void vptest(uint8_t xmm1, uint8_t xmm2)
        {
            emitVex3(2u, 0u, 1u, xmm1, 0u, xmm2);
            emitU8(0x17u);
            emitU8(static_cast<uint8_t>(0xC0u | ((xmm1 & 7u) << 3) | (xmm2 & 7u)));
        }
        void vptestMem(uint8_t xmm1, uint8_t base, int32_t disp)
        {
            emitVex3(2u, 0u, 1u, xmm1, 0u, base);
            emitU8(0x17u);
            emitModRmDisp(xmm1, base, disp);
        }
        void vpermilps(uint8_t dst, uint8_t src, uint8_t imm8)
        {
            emitVex3(3u, 0u, 1u, dst, 0u, src);
            emitU8(0x04u);
            emitU8(static_cast<uint8_t>(0xC0u | ((dst & 7u) << 3) | (src & 7u)));
            emitU8(imm8);
        }
        void vblendps(uint8_t dst, uint8_t s1, uint8_t s2, uint8_t imm8)
        {
            emitVex3(3u, 0u, 1u, dst, s1, s2);
            emitU8(0x0Cu);
            emitU8(static_cast<uint8_t>(0xC0u | ((dst & 7u) << 3) | (s2 & 7u)));
            emitU8(imm8);
        }
        void vblendpsMem(uint8_t dst, uint8_t s1, uint8_t base, int32_t disp, uint8_t imm8)
        {
            emitVex3(3u, 0u, 1u, dst, s1, base);
            emitU8(0x0Cu);
            emitModRmDisp(dst, base, disp);
            emitU8(imm8);
        }
        void vextractpsMem(uint8_t base, int32_t disp, uint8_t src, uint8_t lane)
        {
            emitVex3(3u, 0u, 1u, src, 0u, base);
            emitU8(0x17u);
            emitModRmDisp(src, base, disp);
            emitU8(lane & 3u);
        }
        void vcvtdq2psMem(uint8_t dst, uint8_t base, int32_t disp)
        {
            emitVex3(1u, 0u, 0u, dst, 0u, base);
            emitU8(0x5Bu);
            emitModRmDisp(dst, base, disp);
        }
        void vcvttps2dq(uint8_t dst, uint8_t src)
        {
            emitVex3(1u, 0u, 2u, dst, 0u, src);
            emitU8(0x5Bu);
            emitU8(static_cast<uint8_t>(0xC0u | ((dst & 7u) << 3) | (src & 7u)));
        }
        void vcmpltpsMem(uint8_t dst, uint8_t s1, uint8_t base, int32_t disp)
        {
            emitVex3(1u, 0u, 0u, dst, s1, base);
            emitU8(0xC2u);
            emitModRmDisp(dst, base, disp);
            emitU8(1u);
        }
        void vpmovmskb(uint8_t gpDst, uint8_t xmmSrc)
        {
            emitVex3(1u, 0u, 1u, gpDst, 0u, xmmSrc);
            emitU8(0xD7u);
            emitU8(static_cast<uint8_t>(0xC0u | ((gpDst & 7u) << 3) | (xmmSrc & 7u)));
        }
        void vmovmskps(uint8_t gpDst, uint8_t xmmSrc)
        {
            emitVex3(1u, 0u, 0u, gpDst, 0u, xmmSrc);
            emitU8(0x50u);
            emitU8(static_cast<uint8_t>(0xC0u | ((gpDst & 7u) << 3) | (xmmSrc & 7u)));
        }
        void vmovdFromGp(uint8_t xmmDst, uint8_t gpSrc)
        {
            emitVex3(1u, 0u, 1u, xmmDst, 0u, gpSrc);
            emitU8(0x6Eu);
            emitU8(static_cast<uint8_t>(0xC0u | ((xmmDst & 7u) << 3) | (gpSrc & 7u)));
        }
        void vmovdToGp(uint8_t gpDst, uint8_t xmmSrc)
        {
            emitVex3(1u, 0u, 1u, xmmSrc, 0u, gpDst);
            emitU8(0x7Eu);
            emitU8(static_cast<uint8_t>(0xC0u | ((xmmSrc & 7u) << 3) | (gpDst & 7u)));
        }
        void vdivss(uint8_t dst, uint8_t s1, uint8_t s2)
        {
            emitVex3(1u, 0u, 2u, dst, s1, s2);
            emitU8(0x5Eu);
            emitU8(static_cast<uint8_t>(0xC0u | ((dst & 7u) << 3) | (s2 & 7u)));
        }
        void vsqrtss(uint8_t dst, uint8_t s1, uint8_t s2)
        {
            emitVex3(1u, 0u, 2u, dst, s1, s2);
            emitU8(0x51u);
            emitU8(static_cast<uint8_t>(0xC0u | ((dst & 7u) << 3) | (s2 & 7u)));
        }
        void vmovqFromGp(uint8_t xmmDst, uint8_t gpSrc)
        {
            emitVex3(1u, 1u, 1u, xmmDst, 0u, gpSrc);
            emitU8(0x6Eu);
            emitU8(static_cast<uint8_t>(0xC0u | ((xmmDst & 7u) << 3) | (gpSrc & 7u)));
        }
        void vpshufd(uint8_t dst, uint8_t src, uint8_t imm8)
        {
            emitVex3(1u, 0u, 1u, dst, 0u, src);
            emitU8(0x70u);
            emitU8(static_cast<uint8_t>(0xC0u | ((dst & 7u) << 3) | (src & 7u)));
            emitU8(imm8);
        }

        // Scalar x86-64
        void push(uint8_t r) { if (r >= 8u) emitU8(0x41u); emitU8(static_cast<uint8_t>(0x50u + (r & 7u))); }
        void pop(uint8_t r) { if (r >= 8u) emitU8(0x41u); emitU8(static_cast<uint8_t>(0x58u + (r & 7u))); }
        void ret() { emitU8(0xC3u); }
        void movR64Imm(uint8_t dst, uint64_t imm)
        {
            emitU8(dst >= 8u ? 0x49u : 0x48u);
            emitU8(static_cast<uint8_t>(0xB8u + (dst & 7u)));
            emitU64(imm);
        }
        void movR32Imm(uint8_t dst, uint32_t imm)
        {
            if (dst >= 8u) emitU8(0x41u);
            emitU8(static_cast<uint8_t>(0xB8u + (dst & 7u)));
            emitU32(imm);
        }
        void movR64R64(uint8_t dst, uint8_t src)
        {
            emitRex(true, src, 0u, dst);
            emitU8(0x89u);
            emitU8(static_cast<uint8_t>(0xC0u | ((src & 7u) << 3) | (dst & 7u)));
        }
        void movR32R32(uint8_t dst, uint8_t src)
        {
            emitRex(false, src, 0u, dst);
            emitU8(0x89u);
            emitU8(static_cast<uint8_t>(0xC0u | ((src & 7u) << 3) | (dst & 7u)));
        }
        void movLoad64(uint8_t dst, uint8_t base, int32_t disp)
        {
            emitRex(true, dst, 0u, base);
            emitU8(0x8Bu);
            emitModRmDisp(dst, base, disp);
        }
        void movStore64(uint8_t base, int32_t disp, uint8_t src)
        {
            emitRex(true, src, 0u, base);
            emitU8(0x89u);
            emitModRmDisp(src, base, disp);
        }
        void movLoad32(uint8_t dst, uint8_t base, int32_t disp)
        {
            emitRex(false, dst, 0u, base);
            emitU8(0x8Bu);
            emitModRmDisp(dst, base, disp);
        }
        void movStore32(uint8_t base, int32_t disp, uint8_t src)
        {
            emitRex(false, src, 0u, base);
            emitU8(0x89u);
            emitModRmDisp(src, base, disp);
        }
        void movStore16(uint8_t base, int32_t disp, uint8_t src)
        {
            emitU8(0x66u);
            emitRex(false, src, 0u, base);
            emitU8(0x89u);
            emitModRmDisp(src, base, disp);
        }
        void movStore8(uint8_t base, int32_t disp, uint8_t src)
        {
            if (src >= 4u) emitRexAlways(false, src, 0u, base);
            else emitRex(false, 0u, 0u, base);
            emitU8(0x88u);
            emitModRmDisp(src, base, disp);
        }
        void movStore32Imm(uint8_t base, int32_t disp, uint32_t imm)
        {
            emitRex(false, 0u, 0u, base);
            emitU8(0xC7u);
            emitModRmDisp(0u, base, disp);
            emitU32(imm);
        }
        void movStore8Imm(uint8_t base, int32_t disp, uint8_t imm)
        {
            emitRex(false, 0u, 0u, base);
            emitU8(0xC6u);
            emitModRmDisp(0u, base, disp);
            emitU8(imm);
        }
        void movLoad32SibScale(uint8_t dst, uint8_t base, uint8_t idx, uint8_t scaleShift, int32_t disp)
        {
            emitRex(false, dst, idx, base);
            emitU8(0x8Bu);
            emitModRmSib(dst, base, idx, scaleShift, disp);
        }
        void movLoad16U(uint8_t dst, uint8_t base, int32_t disp)
        {
            emitRex(false, dst, 0u, base);
            emitU8(0x0Fu);
            emitU8(0xB7u);
            emitModRmDisp(dst, base, disp);
        }
        void movLoad16USibScale(uint8_t dst, uint8_t base, uint8_t idx, uint8_t scaleShift, int32_t disp)
        {
            emitRex(false, dst, idx, base);
            emitU8(0x0Fu);
            emitU8(0xB7u);
            emitModRmSib(dst, base, idx, scaleShift, disp);
        }
        void movLoad16S(uint8_t dst, uint8_t base, int32_t disp)
        {
            emitRex(false, dst, 0u, base);
            emitU8(0x0Fu);
            emitU8(0xBFu);
            emitModRmDisp(dst, base, disp);
        }
        void movLoad16SSib(uint8_t dst, uint8_t base, uint8_t idx, int32_t disp)
        {
            emitRex(false, dst, idx, base);
            emitU8(0x0Fu);
            emitU8(0xBFu);
            emitModRmSib(dst, base, idx, 0u, disp);
        }
        void movLoad8U(uint8_t dst, uint8_t base, int32_t disp)
        {
            emitRex(false, dst, 0u, base);
            emitU8(0x0Fu);
            emitU8(0xB6u);
            emitModRmDisp(dst, base, disp);
        }
        void movsx16(uint8_t dst, uint8_t src)
        {
            emitRex(false, dst, 0u, src);
            emitU8(0x0Fu);
            emitU8(0xBFu);
            emitU8(static_cast<uint8_t>(0xC0u | ((dst & 7u) << 3) | (src & 7u)));
        }
        void movzx16(uint8_t dst, uint8_t src)
        {
            emitRex(false, dst, 0u, src);
            emitU8(0x0Fu);
            emitU8(0xB7u);
            emitU8(static_cast<uint8_t>(0xC0u | ((dst & 7u) << 3) | (src & 7u)));
        }
        void lea64(uint8_t dst, uint8_t base, int32_t disp)
        {
            emitRex(true, dst, 0u, base);
            emitU8(0x8Du);
            emitModRmDisp(dst, base, disp);
        }
        void lea32(uint8_t dst, uint8_t base, int32_t disp)
        {
            emitRex(false, dst, 0u, base);
            emitU8(0x8Du);
            emitModRmDisp(dst, base, disp);
        }
        void addR64Imm(uint8_t dst, int32_t imm)
        {
            emitRex(true, 0u, 0u, dst);
            if (imm >= -128 && imm <= 127)
            {
                emitU8(0x83u);
                emitU8(static_cast<uint8_t>(0xC0u | (dst & 7u)));
                emitU8(static_cast<uint8_t>(static_cast<int8_t>(imm)));
            }
            else
            {
                emitU8(0x81u);
                emitU8(static_cast<uint8_t>(0xC0u | (dst & 7u)));
                emitI32(imm);
            }
        }
        void subR64Imm(uint8_t dst, int32_t imm) { addR64Imm(dst, -imm); }
        void addR32Imm(uint8_t dst, int32_t imm)
        {
            emitRex(false, 0u, 0u, dst);
            if (imm >= -128 && imm <= 127)
            {
                emitU8(0x83u);
                emitU8(static_cast<uint8_t>(0xC0u | (dst & 7u)));
                emitU8(static_cast<uint8_t>(static_cast<int8_t>(imm)));
            }
            else
            {
                emitU8(0x81u);
                emitU8(static_cast<uint8_t>(0xC0u | (dst & 7u)));
                emitI32(imm);
            }
        }
        void addR32R32(uint8_t dst, uint8_t src)
        {
            emitRex(false, src, 0u, dst);
            emitU8(0x01u);
            emitU8(static_cast<uint8_t>(0xC0u | ((src & 7u) << 3) | (dst & 7u)));
        }
        void subR32R32(uint8_t dst, uint8_t src)
        {
            emitRex(false, src, 0u, dst);
            emitU8(0x29u);
            emitU8(static_cast<uint8_t>(0xC0u | ((src & 7u) << 3) | (dst & 7u)));
        }
        void andR32R32(uint8_t dst, uint8_t src)
        {
            emitRex(false, src, 0u, dst);
            emitU8(0x21u);
            emitU8(static_cast<uint8_t>(0xC0u | ((src & 7u) << 3) | (dst & 7u)));
        }
        void orR32R32(uint8_t dst, uint8_t src)
        {
            emitRex(false, src, 0u, dst);
            emitU8(0x09u);
            emitU8(static_cast<uint8_t>(0xC0u | ((src & 7u) << 3) | (dst & 7u)));
        }
        void xorR32R32(uint8_t dst, uint8_t src)
        {
            emitRex(false, src, 0u, dst);
            emitU8(0x31u);
            emitU8(static_cast<uint8_t>(0xC0u | ((src & 7u) << 3) | (dst & 7u)));
        }
        void andR32Imm(uint8_t dst, uint32_t imm)
        {
            emitRex(false, 0u, 0u, dst);
            emitU8(0x81u);
            emitU8(static_cast<uint8_t>(0xE0u | (dst & 7u)));
            emitU32(imm);
        }
        void orR32Imm(uint8_t dst, uint32_t imm)
        {
            emitRex(false, 0u, 0u, dst);
            emitU8(0x81u);
            emitU8(static_cast<uint8_t>(0xC8u | (dst & 7u)));
            emitU32(imm);
        }
        void shlR32Imm(uint8_t dst, uint8_t cnt)
        {
            emitRex(false, 0u, 0u, dst);
            emitU8(0xC1u);
            emitU8(static_cast<uint8_t>(0xE0u | (dst & 7u)));
            emitU8(cnt);
        }
        void shrR32Imm(uint8_t dst, uint8_t cnt)
        {
            emitRex(false, 0u, 0u, dst);
            emitU8(0xC1u);
            emitU8(static_cast<uint8_t>(0xE8u | (dst & 7u)));
            emitU8(cnt);
        }
        void testR32Imm(uint8_t reg, uint32_t imm)
        {
            emitRex(false, 0u, 0u, reg);
            emitU8(0xF7u);
            emitU8(static_cast<uint8_t>(0xC0u | (reg & 7u)));
            emitU32(imm);
        }
        void notR32(uint8_t reg)
        {
            emitRex(false, 0u, 0u, reg);
            emitU8(0xF7u);
            emitU8(static_cast<uint8_t>(0xD0u | (reg & 7u)));
        }
        void testR32R32(uint8_t a, uint8_t b)
        {
            emitRex(false, b, 0u, a);
            emitU8(0x85u);
            emitU8(static_cast<uint8_t>(0xC0u | ((b & 7u) << 3) | (a & 7u)));
        }
        void testMem8Imm(uint8_t base, int32_t disp, uint8_t imm)
        {
            emitRex(false, 0u, 0u, base);
            emitU8(0xF6u);
            emitModRmDisp(0u, base, disp);
            emitU8(imm);
        }
        void cmpMem8Imm(uint8_t base, int32_t disp, uint8_t imm)
        {
            emitRex(false, 0u, 0u, base);
            emitU8(0x80u);
            emitModRmDisp(7u, base, disp);
            emitU8(imm);
        }
        void cmpMem32Imm(uint8_t base, int32_t disp, uint32_t imm)
        {
            emitRex(false, 0u, 0u, base);
            emitU8(0x81u);
            emitModRmDisp(7u, base, disp);
            emitU32(imm);
        }
        void cmpR32R32(uint8_t a, uint8_t b)
        {
            emitRex(false, b, 0u, a);
            emitU8(0x39u);
            emitU8(static_cast<uint8_t>(0xC0u | ((b & 7u) << 3) | (a & 7u)));
        }
        void cmpR32Imm(uint8_t a, int32_t imm)
        {
            emitRex(false, 0u, 0u, a);
            emitU8(0x81u);
            emitU8(static_cast<uint8_t>(0xF8u | (a & 7u)));
            emitI32(imm);
        }
        void cmpR64R64(uint8_t a, uint8_t b)
        {
            emitRex(true, b, 0u, a);
            emitU8(0x39u);
            emitU8(static_cast<uint8_t>(0xC0u | ((b & 7u) << 3) | (a & 7u)));
        }
        void cmpR32Mem32(uint8_t a, uint8_t base, int32_t disp)
        {
            emitRex(false, a, 0u, base);
            emitU8(0x3Bu);
            emitModRmDisp(a, base, disp);
        }
        void cmpR64Mem64(uint8_t a, uint8_t base, int32_t disp)
        {
            emitRex(true, a, 0u, base);
            emitU8(0x3Bu);
            emitModRmDisp(a, base, disp);
        }
        void cmovb64(uint8_t dst, uint8_t src)
        {
            emitRex(true, dst, 0u, src);
            emitU8(0x0Fu);
            emitU8(0x42u);
            emitU8(static_cast<uint8_t>(0xC0u | ((dst & 7u) << 3) | (src & 7u)));
        }
        void cmovb64Mem(uint8_t dst, uint8_t base, int32_t disp)
        {
            emitRex(true, dst, 0u, base);
            emitU8(0x0Fu);
            emitU8(0x42u);
            emitModRmDisp(dst, base, disp);
        }
        void setcc(uint8_t cc, uint8_t dst8)
        {
            if (dst8 >= 4u) emitRexAlways(false, 0u, 0u, dst8);
            emitU8(0x0Fu);
            emitU8(static_cast<uint8_t>(0x90u + cc));
            emitU8(static_cast<uint8_t>(0xC0u | (dst8 & 7u)));
        }
        void storeSib32(uint8_t base, uint8_t idx, uint8_t src, int32_t disp)
        {
            emitRex(false, src, idx, base);
            emitU8(0x89u);
            emitModRmSib(src, base, idx, 0u, disp);
        }
        void jmpAbsR64(uint8_t reg)
        {
            if (reg >= 8u) emitU8(0x41u);
            emitU8(0xFFu);
            emitU8(static_cast<uint8_t>(0xE0u | (reg & 7u)));
        }
        void jmpSibTable(uint8_t base, uint8_t idx, int32_t disp)
        {
            emitRex(false, 0u, idx, base);
            emitU8(0xFFu);
            emitModRmSib(4u, base, idx, 3u, disp);
        }
        void callAbsR64(uint8_t reg)
        {
            if (reg >= 8u) emitU8(0x41u);
            emitU8(0xFFu);
            emitU8(static_cast<uint8_t>(0xD0u | (reg & 7u)));
        }
        size_t emitCallRel32Placeholder() { emitU8(0xE8u); const size_t p = pos; emitI32(0); return p; }
        size_t emitJmpRel32Placeholder() { emitU8(0xE9u); const size_t p = pos; emitI32(0); return p; }
        size_t emitJccRel32Placeholder(uint8_t cc) { emitU8(0x0Fu); emitU8(static_cast<uint8_t>(0x80u + cc)); const size_t p = pos; emitI32(0); return p; }
        void patchRel32(size_t dispPos, size_t targetPos)
        {
            const int32_t rel = static_cast<int32_t>(static_cast<intptr_t>(targetPos) - static_cast<intptr_t>(dispPos + 4u));
            if (dispPos + 4u <= cap) std::memcpy(buf + dispPos, &rel, 4u);
        }
        void jmpToAddr(void *target)
        {
            const intptr_t rel = reinterpret_cast<const uint8_t *>(target) - (buf + pos + 5u);
            if (rel >= INT32_MIN && rel <= INT32_MAX)
            {
                emitU8(0xE9u);
                emitI32(static_cast<int32_t>(rel));
            }
            else
            {
                movR64Imm(RAX, reinterpret_cast<uint64_t>(target));
                jmpAbsR64(RAX);
            }
        }
        void callToAddr(void *target)
        {
            const intptr_t rel = reinterpret_cast<const uint8_t *>(target) - (buf + pos + 5u);
            if (rel >= INT32_MIN && rel <= INT32_MAX)
            {
                emitU8(0xE8u);
                emitI32(static_cast<int32_t>(rel));
            }
            else
            {
                movR64Imm(RAX, reinterpret_cast<uint64_t>(target));
                callAbsR64(RAX);
            }
        }
    };

    void jitResetBlocks()
    {
        if (!jitCodeMem || !jitUncompiledStubPtr)
            return;
        for (uint32_t m = 0u; m < 2u; ++m)
        {
            for (uint32_t i = 0u; i < 2048u; ++i)
                jitBlocks[m][i] = jitUncompiledStubPtr;
            jitPendingLinks[m].clear();
        }
        jitCodeUsed = jitSharedEnd;
    }

    bool initJit(VU1Interpreter &interp)
    {
        if (!jitOff.initialized)
        {
            for (uint32_t i = 0u; i < 16u; ++i)
            {
                const uint32_t laneBits = kVuSseSignToLane[i];
                jitConst.sseSignToMac[i] = static_cast<uint16_t>(laneBits << 4);
                jitConst.sseZeroToMac[i] = static_cast<uint16_t>(laneBits);
                for (uint32_t c = 0u; c < 4u; ++c)
                    jitConst.destExpMask[i][c] = (i & (0x8u >> c)) ? 0x7F800000u : 0u;
            }
            const auto bI = reinterpret_cast<const char *>(&interp);
            const auto bS = reinterpret_cast<const char *>(&interp.m_state);
            const auto bC = reinterpret_cast<const char *>(this);
            auto offI = [&](const void *p) { return static_cast<int32_t>(reinterpret_cast<const char *>(p) - bI); };
            auto offS = [&](const void *p) { return static_cast<int32_t>(reinterpret_cast<const char *>(p) - bS); };
            auto offC = [&](const void *p) { return static_cast<int32_t>(reinterpret_cast<const char *>(p) - bC); };

            jitOff.offMState = offI(&interp.m_state);
            jitOff.offMCycle = offI(&interp.m_cycle);
            jitOff.offVfReady = offI(&interp.m_vfReady[0][0]);
            jitOff.offViReady = offI(&interp.m_viReady[0]);
            jitOff.offMaxVfReady = offI(&interp.m_maxVfReadyCycle);
            jitOff.offMaxViReady = offI(&interp.m_maxViReadyCycle);
            jitOff.offFdivValid = offI(&interp.m_fdiv.valid);
            jitOff.offFdivReady = offI(&interp.m_fdiv.readyCycle);
            jitOff.offFdivValue = offI(&interp.m_fdiv.value);
            jitOff.offFdivStatusDi = offI(&interp.m_fdiv.statusDi);
            jitOff.offXgkickActive = offI(&interp.m_xgkick.active);
            jitOff.offEfuActiveMask = offI(&interp.m_efuActiveMask);
            jitOff.offWorkingClip = offI(&interp.m_workingClip);
            jitOff.offViBackupValid = offI(&interp.m_viBranchBackupValid);
            jitOff.offViBackupReg = offI(&interp.m_viBranchBackupReg);
            jitOff.offViBackupVal = offI(&interp.m_viBranchBackupValue);

            jitOff.offSVf = offS(&interp.m_state.vf[0][0]);
            jitOff.offSVi = offS(&interp.m_state.vi[0]);
            jitOff.offSAcc = offS(&interp.m_state.acc[0]);
            jitOff.offSQ = offS(&interp.m_state.q);
            jitOff.offSP = offS(&interp.m_state.p);
            jitOff.offSI = offS(&interp.m_state.i);
            jitOff.offSR = offS(&interp.m_state.r);
            jitOff.offSPc = offS(&interp.m_state.pc);
            jitOff.offSMac = offS(&interp.m_state.mac);
            jitOff.offSClip = offS(&interp.m_state.clip);
            jitOff.offSStatus = offS(&interp.m_state.status);
            jitOff.offSCycles = offS(&interp.m_state.cycles);
            jitOff.offSEbit = offS(&interp.m_state.ebit);
            jitOff.offSTop = offS(&interp.m_state.top);
            jitOff.offSItop = offS(&interp.m_state.itop);

            jitOff.offConst = offC(&jitConst);
            jitOff.offFlagRing = offC(&jitFlagRing[0]);
            jitOff.offFlagRingMask = offC(&jitFlagRingMask);
            jitOff.offVfDirtyMask = offC(&jitVfDirtyMask);
            jitOff.offAccDirty = offC(&jitAccDirty);
            jitOff.offDataMask = offC(&jitDataMask);
            jitOff.offPairMask = offC(&jitPairMask);
            jitOff.offProgEnded = offC(&jitProgramEnded);
            jitOff.offCachedINorm = offC(&jitCachedINorm);
            jitOff.offCachedQNorm = offC(&jitCachedQNorm);
            jitOff.offXgkickUncopiedStart = offC(&jitXgkickUncopiedStart);
            jitOff.offXgkickSourceEnd = offC(&jitXgkickSourceEnd);
            jitOff.offXgkickEndCycle = offC(&jitXgkickEndCycle);
            jitOff.offXgkickFastNoWrap = offC(&jitXgkickFastNoWrap);
            jitOff.offActiveBlocks = offC(&jitActiveBlocks);
            jitOff.initialized = true;
        }
        if (jitCodeMem)
            return true;

        constexpr size_t kJitCap = 2048u * 1024u;
        jitCodeMem = static_cast<uint8_t *>(VirtualAlloc(nullptr, kJitCap, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
        if (!jitCodeMem)
            return false;
        jitCodeCap = kJitCap;

        X64Asm a{jitCodeMem, kJitCap, 0u};

        // Shared exit common: eax holds exit reason
        jitExitCommonPtr = jitCodeMem + a.pos;
        a.movStore64(RSI, jitOff.offMCycle, R13);
        a.movStore64(RBX, jitOff.offSCycles, R13);
        a.movStore32(RBP, jitOff.offVfDirtyMask, R15);
        a.vmovupsLoad(XMM6, RSP, 72);
        a.addR64Imm(RSP, 88);
        a.pop(R15);
        a.pop(R14);
        a.pop(R13);
        a.pop(R12);
        a.pop(RSI);
        a.pop(RDI);
        a.pop(RBP);
        a.pop(RBX);
        a.ret();

        // Uncompiled block stub: returns 1 to compile m_state.pc >> 3
        jitUncompiledStubPtr = jitCodeMem + a.pos;
        a.movR32Imm(RAX, 1u);
        a.jmpToAddr(jitExitCommonPtr);

        // Prologue: (RCX=interp, RDX=vuData, R8=budgetEnd, R9=fastCache)
        jitProloguePtr = jitCodeMem + a.pos;
        a.push(RBX);
        a.push(RBP);
        a.push(RDI);
        a.push(RSI);
        a.push(R12);
        a.push(R13);
        a.push(R14);
        a.push(R15);
        a.subR64Imm(RSP, 88);
        a.vmovupsStore(RSP, 72, XMM6);
        a.movR64R64(RSI, RCX);
        a.movR64R64(RDI, RDX);
        a.movR64R64(R14, R8);
        a.movR64R64(RBP, R9);
        a.vmovupsLoad(XMM6, RBP, jitOff.offConst + static_cast<int32_t>(offsetof(JitConstPool, expMask)));
        a.lea64(RBX, RSI, jitOff.offMState);
        a.movLoad32(R12, RBP, jitOff.offDataMask);
        a.movLoad64(R13, RSI, jitOff.offMCycle);
        a.movLoad32(R15, RBP, jitOff.offVfDirtyMask);
        a.movLoad32(RAX, RBX, jitOff.offSPc);
        a.shrR32Imm(RAX, 3u);
        a.movLoad32(RCX, RBP, jitOff.offPairMask);
        a.andR32R32(RAX, RCX);
        a.movLoad64(RDX, RBP, jitOff.offActiveBlocks);
        // jmp qword ptr [rdx + rax*8]
        a.emitU8(0xFFu);
        a.emitU8(0x24u);
        a.emitU8(0xC2u);

        // In-buffer norm XMM0 stub (no track: inf/nan only). Clobbers: xmm4, xmm5, rax (XMM6=expMask)
        jitNormNoTrackPtr = jitCodeMem + a.pos;
        {
            const int32_t cBase = jitOff.offConst;
            a.vp66op(0xDBu, XMM4, XMM0, XMM6);
            a.vp66op(0x76u, XMM4, XMM4, XMM6);
            a.vptest(XMM4, XMM6);
            const size_t jnzFix = a.emitJccRel32Placeholder(0x5u);
            a.ret();
            a.patchRel32(jnzFix, a.pos);
            a.vp66opMem(0xDBu, XMM5, XMM0, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, signMask)));
            a.vp66opMem(0xEBu, XMM5, XMM5, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, fltMax)));
            a.vp66op(0xDBu, XMM5, XMM5, XMM4);
            a.vp66op(0xDFu, XMM0, XMM4, XMM0);
            a.vp66op(0xEBu, XMM0, XMM0, XMM5);
            a.ret();
        }

        // In-buffer norm XMM0 stub (track: inf/nan & denorm flush). Clobbers: xmm4, xmm5, rax, rcx
        jitNormTrackPtr = jitCodeMem + a.pos;
        {
            const int32_t cBase = jitOff.offConst;
            a.vp66opMem(0xDBu, XMM4, XMM0, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, expMask)));
            a.vp66opMem(0x76u, XMM5, XMM4, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, expMask)));
            a.vpmovmskb(RAX, XMM5);
            a.testR32R32(RAX, RAX);
            const size_t jInf = a.emitJccRel32Placeholder(0x5u);
            a.vp66opMem(0x76u, XMM4, XMM4, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, zeroVec)));
            a.vp66opMem(0xDBu, XMM5, XMM0, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, absMask)));
            a.vp66opMem(0x76u, XMM5, XMM5, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, zeroVec)));
            a.vp66op(0xDFu, XMM5, XMM5, XMM4);
            a.vpmovmskb(RAX, XMM5);
            a.testR32R32(RAX, RAX);
            const size_t jDen = a.emitJccRel32Placeholder(0x5u);
            a.ret();
            a.patchRel32(jInf, a.pos);
            a.patchRel32(jDen, a.pos);
            // Use 24-byte temp on stack (leaf, no call) and normalize 4 uint32 lanes in RAX/RCX/RDX:
            a.subR64Imm(RSP, 24);
            a.vmovupsStore(RSP, 0, XMM0);
            for (int32_t lane = 0; lane < 4; ++lane)
            {
                a.movLoad32(RAX, RSP, lane * 4);
                a.movR32R32(RCX, RAX);
                a.andR32Imm(RCX, 0x7F800000u);
                const size_t jNotZero = a.emitJccRel32Placeholder(0x5u); // jnz check_inf
                a.andR32Imm(RAX, 0x80000000u);
                a.movStore32(RSP, lane * 4, RAX);
                const size_t jDone0 = a.emitJmpRel32Placeholder();
                a.patchRel32(jNotZero, a.pos);
                a.cmpR32Imm(RCX, 0x7F800000);
                const size_t jOk = a.emitJccRel32Placeholder(0x5u); // jnz ok
                a.andR32Imm(RAX, 0x80000000u);
                a.orR32Imm(RAX, 0x7F7FFFFFu);
                a.movStore32(RSP, lane * 4, RAX);
                a.patchRel32(jDone0, a.pos);
                a.patchRel32(jOk, a.pos);
            }
            a.vmovupsLoad(XMM0, RSP, 0);
            a.addR64Imm(RSP, 24);
            a.ret();
        }

        // In-buffer commit flag slot stub (caller checks bt [rbp+offFlagRingMask], ecx before calling? Or unconditionally checks slot r13&7)
        // Clobbers: rax, rcx, rdx (preserves all callee-saved and XMM0..5)
        jitCommitSlotStubPtr = jitCodeMem + a.pos;
        {
            // slotIdx = r13d & 7 -> rcx = slotIdx; eax = jitFlagRingMask
            a.movR32R32(RCX, R13);
            a.andR32Imm(RCX, 7u);
            // eax = 1 << ecx
            a.movR32Imm(RDX, 1u);
            // shl edx, cl: D3 E2
            a.emitU8(0xD3u); a.emitU8(0xE2u);
            a.movLoad32(RAX, RBP, jitOff.offFlagRingMask);
            a.testR32R32(RAX, RDX);
            const size_t jMiss = a.emitJccRel32Placeholder(0x4u); // jz
            // rdx = slot mask bit, clobber safe: compute &jitFlagRing[rcx] in rax: sizeof(JitFlagSlot) == 24 (8 + 2*4 + 4 + 1 + pad = 24!)
            static_assert(sizeof(JitFlagSlot) == 24u, "JitFlagSlot must be 24 bytes");
            // rcx = rcx * 24 = (rcx * 3) * 8: lea rcx, [rcx + rcx*2]; shl rcx, 3
            a.emitU8(0x48u); a.emitU8(0x8Du); a.emitU8(0x0Cu); a.emitU8(0x49u); // lea rcx, [rcx + rcx*2]
            a.shlR32Imm(RCX, 3u); // wait 64-bit doesn't matter since <= 192
            a.lea64(RAX, RBP, jitOff.offFlagRing);
            a.emitU8(0x48u); a.emitU8(0x01u); a.emitU8(0xC8u); // add rax, rcx -> rax = &jitFlagRing[slotIdx]
            // if (f.readyCycle <= r13): cmp [rax], r13; ja skip (note ja = 0x7!)
            a.emitU8(0x4Cu); a.emitU8(0x39u); a.emitU8(0x28u); // cmp qword ptr [rax], r13 -> compare [rax] vs r13! Wait: if [rax] > r13 -> ja!
            const size_t jNotReady = a.emitJccRel32Placeholder(0x7u); // ja not_ready
            // Clear bit in jitFlagRingMask: xor [rbp + offFlagRingMask], edx (or btr)
            a.movLoad32(RCX, RBP, jitOff.offFlagRingMask);
            a.xorR32R32(RCX, RDX);
            a.movStore32(RBP, jitOff.offFlagRingMask, RCX);
            // r8d = ops (byte [rax + 20]): offsetof(JitFlagSlot, ops)
            a.movLoad8U(R8, RAX, static_cast<int32_t>(offsetof(JitFlagSlot, ops)));
            a.movStore8Imm(RAX, static_cast<int32_t>(offsetof(JitFlagSlot, ops)), 0u);
            // ops & 1: mac
            a.testR32Imm(R8, 1u);
            const size_t jNoMac = a.emitJccRel32Placeholder(0x4u);
            a.movLoad16U(RCX, RAX, static_cast<int32_t>(offsetof(JitFlagSlot, mac)));
            a.movStore32(RBX, jitOff.offSMac, RCX);
            a.patchRel32(jNoMac, a.pos);
            // ops & 2: status cur & sticky
            a.testR32Imm(R8, 2u);
            const size_t jNoSt = a.emitJccRel32Placeholder(0x4u);
            a.movLoad16U(RCX, RAX, static_cast<int32_t>(offsetof(JitFlagSlot, status)));
            a.andR32Imm(RCX, 0xFu);
            a.movLoad16U(RDX, RAX, static_cast<int32_t>(offsetof(JitFlagSlot, extraSticky)));
            a.orR32R32(RDX, RCX);
            a.shlR32Imm(RDX, 6u);
            a.orR32R32(RCX, RDX);
            a.movLoad32(RDX, RBX, jitOff.offSStatus);
            a.andR32Imm(RDX, 0xFF0u);
            a.orR32R32(RDX, RCX);
            a.movStore32(RBX, jitOff.offSStatus, RDX);
            a.patchRel32(jNoSt, a.pos);
            // ops & 4: stickyVal
            a.testR32Imm(R8, 4u);
            const size_t jNoStk = a.emitJccRel32Placeholder(0x4u);
            a.movLoad16U(RCX, RAX, static_cast<int32_t>(offsetof(JitFlagSlot, stickyVal)));
            a.movLoad32(RDX, RBX, jitOff.offSStatus);
            a.andR32Imm(RDX, 0x03Fu);
            a.orR32R32(RDX, RCX);
            a.movStore32(RBX, jitOff.offSStatus, RDX);
            a.patchRel32(jNoStk, a.pos);
            // ops & 8: clip
            a.testR32Imm(R8, 8u);
            const size_t jNoClip = a.emitJccRel32Placeholder(0x4u);
            a.movLoad32(RCX, RAX, static_cast<int32_t>(offsetof(JitFlagSlot, clip)));
            a.movStore32(RBX, jitOff.offSClip, RCX);
            a.patchRel32(jNoClip, a.pos);

            a.patchRel32(jMiss, a.pos);
            a.patchRel32(jNotReady, a.pos);
            a.ret();
        }

        jitSharedEnd = a.pos;
        jitResetBlocks();
        return true;
    }

    static bool jitIsPairSupported(const FastVuPair &fp)
    {
        if (fp.ctrlFlags & kCtrlReserved)
            return false;
        if (fp.uKind == U_RESERVED)
            return false;
        return fp.lKind != L_COLD;
    }

    void *compileJitBlock(VU1Interpreter &interp, uint32_t startPair, bool trackFlags)
    {
        if (!initJit(interp))
            return nullptr;
        if (jitCodeUsed + 65536u > jitCodeCap)
            jitResetBlocks();

        constexpr uint32_t kMaxBlockLen = 64u;
        uint32_t pairs[kMaxBlockLen]{};
        uint32_t len = 0u;
        uint32_t cur = startPair;
        bool endsWithEbit = false;
        bool endsWithBranch = false;
        bool endsWithFallback = false;

        auto wrapPair = [this](uint32_t idx) -> uint32_t
        {
            return (jitPairCount & (jitPairCount - 1u)) == 0u ? (idx & jitPairMask) : (idx % jitPairCount);
        };

        while (len < kMaxBlockLen)
        {
            const FastVuPair &fp = fastPairs[cur];
            if (!jitIsPairSupported(fp))
            {
                if (len == 0u)
                    return nullptr;
                endsWithFallback = true;
                break;
            }
            if ((fp.ctrlFlags & (kCtrlEBit | kCtrlIsBranch)) != 0u)
            {
                const uint32_t ds = wrapPair(cur + 1u);
                const FastVuPair &fds = fastPairs[ds];
                if (!jitIsPairSupported(fds) || (fds.ctrlFlags & (kCtrlEBit | kCtrlIsBranch)) != 0u)
                {
                    if (len == 0u)
                        return nullptr;
                    endsWithFallback = true;
                    break;
                }
                if (len + 2u > kMaxBlockLen)
                {
                    endsWithFallback = true;
                    break;
                }
                pairs[len++] = cur;
                pairs[len++] = ds;
                if (fp.ctrlFlags & kCtrlEBit)
                    endsWithEbit = true;
                else
                    endsWithBranch = true;
                break;
            }
            pairs[len++] = cur;
            cur = wrapPair(cur + 1u);
            if (cur == startPair)
                break;
        }
        if (len == 0u)
            return nullptr;

        struct PairPlan
        {
            uint32_t constStall = 0u;
            bool dynCheckVf = false;
            bool dynCheckVi = false;
            uint8_t dynCheckVfLanes[4]{};
            uint16_t dynCheckViMask = 0u;
            bool needStoreU = false;
            bool needStoreL = false;
            bool needStoreMaxU = false;
            bool needStoreMaxL = false;
        };
        PairPlan plan[kMaxBlockLen]{};

        if (trackFlags)
        {
            for (uint32_t i = 0u; i < len; ++i)
            {
                const FastVuPair &fp = fastPairs[pairs[i]];
                bool checkVf = (fp.vfReadCount != 0u) && (i < 3u);
                if (!checkVf && fp.vfReadCount != 0u)
                {
                    for (uint32_t j = (i >= 3u ? i - 3u : 0u); j < i; ++j)
                    {
                        const FastVuPair &prev = fastPairs[pairs[j]];
                        const uint32_t wm = ((prev.uWriteReg != 0u) ? (1u << prev.uWriteReg) : 0u) |
                                            ((prev.lWriteReg != 0u) ? (1u << prev.lWriteReg) : 0u);
                        if (wm & fp.vfReadRegMask32) { checkVf = true; break; }
                    }
                }
                if (checkVf)
                {
                    plan[i].dynCheckVf = true;
                    for (uint32_t k = 0u; k < fp.vfReadCount; ++k)
                        plan[i].dynCheckVfLanes[k] = fp.vfReadLanes[k];
                }
                bool checkVi = (fp.viReadMask != 0u) && (i < 3u);
                if (!checkVi && fp.viReadMask != 0u)
                {
                    for (uint32_t j = (i >= 3u ? i - 3u : 0u); j < i; ++j)
                    {
                        const FastVuPair &prev = fastPairs[pairs[j]];
                        if ((prev.ctrlFlags & kCtrlViLatGt1) && prev.writtenVi != 0u &&
                            (fp.viReadMask & (1u << prev.writtenVi)))
                        {
                            checkVi = true;
                            break;
                        }
                    }
                }
                if (checkVi)
                {
                    plan[i].dynCheckVi = true;
                    plan[i].dynCheckViMask = fp.viReadMask;
                }

                if (fp.uWriteReg == 0u && fp.lWriteReg == 0u)
                    continue;
                bool needStore = (i + 3u >= len || endsWithFallback);
                if (!needStore)
                {
                    const uint32_t wMask = ((fp.uWriteReg != 0u) ? (1u << fp.uWriteReg) : 0u) |
                                           ((fp.lWriteReg != 0u) ? (1u << fp.lWriteReg) : 0u);
                    for (uint32_t j = i + 1u; j <= i + 3u && j < len; ++j)
                    {
                        if ((fastPairs[pairs[j]].vfReadRegMask32 & wMask) != 0u ||
                            (fastPairs[pairs[j]].ctrlFlags & kCtrlSpecialHazard) != 0u)
                        {
                            needStore = true;
                            break;
                        }
                    }
                }
                if (needStore)
                {
                    if (fp.uWriteReg != 0u)
                    {
                        plan[i].needStoreU = true;
                        plan[i].needStoreMaxU = (i + 3u >= len || endsWithFallback);
                    }
                    if (fp.lWriteReg != 0u)
                    {
                        plan[i].needStoreL = true;
                        plan[i].needStoreMaxL = (i + 3u >= len || endsWithFallback);
                    }
                }
            }
        }
        else
        {
            bool exactSinceWb[kMaxBlockLen]{};
            uint32_t distSinceWb[kMaxBlockLen]{};
            uint32_t minDistSinceWb[kMaxBlockLen]{};
            uint32_t minElapsed = 0u;

            for (uint32_t i = 0u; i < len; ++i)
            {
                const FastVuPair &fp = fastPairs[pairs[i]];
                const bool needCheckFdiv = (fp.hazardFlags & 0x1u) != 0u;
                const bool uReadsQ = (fp.uKind == U_MULQ || fp.uKind == U_ADDQ || fp.uKind == U_SUBQ ||
                                      fp.uKind == U_MADDQ || fp.uKind == U_MSUBQ || fp.uKind == U_MULAQ ||
                                      fp.uKind == U_ADDAQ || fp.uKind == U_SUBAQ || fp.uKind == U_MADDAQ || fp.uKind == U_MSUBAQ);
                const bool isEfuLower = (fp.lKind >= L_ESADD && fp.lKind <= L_WAITP);
                const bool hasStep3Unknown = (fp.lKind == L_XGKICK || fp.lKind == L_DIV || fp.lKind == L_SQRT ||
                                              fp.lKind == L_RSQRT || fp.lKind == L_WAITQ || isEfuLower ||
                                              fp.lKind == L_MFP || fp.lKind == L_FSEQ || fp.lKind == L_FSAND || fp.lKind == L_FSOR);
                const bool canEarlyExit = (fp.lKind == L_XGKICK || fp.lKind == L_DIV || fp.lKind == L_SQRT ||
                                           fp.lKind == L_RSQRT || fp.lKind == L_WAITQ || isEfuLower) &&
                                          (!endsWithEbit || i + 1u < len);

                int32_t bestW[4] = {-1, -1, -1, -1};
                uint8_t bestSampleLane[4]{};
                uint8_t bestLat[4]{};
                bool bestFromU[4]{};
                bool anyNon4Lat = false;
                bool hasAnyRealRead = ((fp.viReadMask & ~1u) != 0u);

                for (uint32_t k = 0u; k < fp.vfReadCount; ++k)
                {
                    const uint8_t reg = fp.vfReadReg[k];
                    const uint8_t lanes = fp.vfReadLanes[k];
                    if (reg == 0u || lanes == 0u)
                        continue;
                    hasAnyRealRead = true;
                    for (int32_t w = static_cast<int32_t>(i) - 1; w >= 0; --w)
                    {
                        const FastVuPair &fw = fastPairs[pairs[w]];
                        uint32_t hitLat = 0u;
                        uint8_t hitLanes = 0u;
                        bool fromU = false;
                        if (fw.uWriteReg == reg && (fw.uWriteLanes & lanes) != 0u && minDistSinceWb[w] < 4u)
                        {
                            hitLat = 4u;
                            hitLanes = static_cast<uint8_t>(fw.uWriteLanes & lanes);
                            fromU = true;
                        }
                        if (fw.lWriteReg == reg && (fw.lWriteLanes & lanes) != 0u && minDistSinceWb[w] < fw.lWriteLat)
                        {
                            if (fw.lWriteLat >= hitLat)
                            {
                                hitLat = fw.lWriteLat;
                                hitLanes = static_cast<uint8_t>(fw.lWriteLanes & lanes);
                                fromU = false;
                            }
                        }
                        if (hitLanes != 0u)
                        {
                            if (hitLat != 4u)
                                anyNon4Lat = true;
                            if (bestW[k] < 0)
                            {
                                bestW[k] = w;
                                bestLat[k] = static_cast<uint8_t>(hitLat);
                                bestFromU[k] = fromU;
                                for (uint32_t c = 0u; c < 4u; ++c)
                                {
                                    const uint8_t bit = static_cast<uint8_t>(0x8u >> c);
                                    if (hitLanes & bit) { bestSampleLane[k] = bit; break; }
                                }
                            }
                        }
                    }
                }

                int32_t bestViW[16];
                uint8_t bestViLat[16]{};
                for (uint32_t r = 0u; r < 16u; ++r) bestViW[r] = -1;
                if ((fp.viReadMask & ~1u) != 0u)
                {
                    for (uint32_t r = 1u; r < 16u; ++r)
                    {
                        if ((fp.viReadMask & (1u << r)) == 0u)
                            continue;
                        for (int32_t w = static_cast<int32_t>(i) - 1; w >= 0; --w)
                        {
                            const FastVuPair &fw = fastPairs[pairs[w]];
                            if ((fw.ctrlFlags & kCtrlViLatGt1) && fw.writtenVi == r && minDistSinceWb[w] < fw.viLat)
                            {
                                if (fw.viLat != 4u)
                                    anyNon4Lat = true;
                                bestViW[r] = w;
                                bestViLat[r] = fw.viLat;
                                break;
                            }
                        }
                    }
                }

                bool canStatic = !anyNon4Lat;
                uint32_t maxNeeded = 0u;
                if (!hasAnyRealRead)
                {
                    canStatic = true;
                    maxNeeded = 0u;
                }
                else
                {
                    for (uint32_t k = 0u; k < fp.vfReadCount; ++k)
                    {
                        if (bestW[k] >= 0)
                        {
                            if (!exactSinceWb[bestW[k]])
                                canStatic = false;
                            else if (bestLat[k] > distSinceWb[bestW[k]])
                            {
                                const uint32_t need = bestLat[k] - distSinceWb[bestW[k]];
                                if (need > maxNeeded) maxNeeded = need;
                            }
                        }
                    }
                    for (uint32_t r = 1u; r < 16u; ++r)
                    {
                        if (bestViW[r] >= 0)
                        {
                            if (!exactSinceWb[bestViW[r]])
                                canStatic = false;
                            else if (bestViLat[r] > distSinceWb[bestViW[r]])
                            {
                                const uint32_t need = bestViLat[r] - distSinceWb[bestViW[r]];
                                if (need > maxNeeded) maxNeeded = need;
                            }
                        }
                    }
                    if (minElapsed < 4u && (minElapsed + maxNeeded) < 4u)
                        canStatic = false;
                }

                if (canStatic)
                {
                    plan[i].constStall = maxNeeded;
                    minElapsed += maxNeeded;
                    for (uint32_t w = 0u; w < i; ++w)
                    {
                        minDistSinceWb[w] += maxNeeded;
                        if (exactSinceWb[w]) distSinceWb[w] += maxNeeded;
                    }
                }
                else
                {
                    for (uint32_t k = 0u; k < fp.vfReadCount; ++k)
                    {
                        const uint8_t reg = fp.vfReadReg[k];
                        const uint8_t lanes = fp.vfReadLanes[k];
                        if (reg == 0u || lanes == 0u)
                            continue;
                        if (bestW[k] >= 0 && bestLat[k] >= 4u && !anyNon4Lat)
                        {
                            plan[i].dynCheckVf = true;
                            plan[i].dynCheckVfLanes[k] = bestSampleLane[k];
                            if (bestFromU[k])
                                plan[bestW[k]].needStoreU = true;
                            else
                                plan[bestW[k]].needStoreL = true;
                        }
                        else if (bestW[k] >= 0 || minElapsed < 4u)
                        {
                            plan[i].dynCheckVf = true;
                            plan[i].dynCheckVfLanes[k] = lanes;
                            for (uint32_t w = 0u; w < i; ++w)
                            {
                                const FastVuPair &fw = fastPairs[pairs[w]];
                                if (fw.uWriteReg == reg && (fw.uWriteLanes & lanes) != 0u && minDistSinceWb[w] < 4u)
                                    plan[w].needStoreU = true;
                                if (fw.lWriteReg == reg && (fw.lWriteLanes & lanes) != 0u && minDistSinceWb[w] < fw.lWriteLat)
                                    plan[w].needStoreL = true;
                            }
                        }
                    }
                    for (uint32_t r = 1u; r < 16u; ++r)
                    {
                        if ((fp.viReadMask & (1u << r)) != 0u && (bestViW[r] >= 0 || minElapsed < 4u))
                        {
                            plan[i].dynCheckVi = true;
                            plan[i].dynCheckViMask |= static_cast<uint16_t>(1u << r);
                        }
                    }
                    for (uint32_t w = 0u; w < i; ++w)
                        exactSinceWb[w] = false;
                }

                if (needCheckFdiv || uReadsQ || hasStep3Unknown)
                {
                    for (uint32_t w = 0u; w < i; ++w)
                        exactSinceWb[w] = false;
                }

                exactSinceWb[i] = true;
                distSinceWb[i] = 0u;
                minDistSinceWb[i] = 0u;

                minElapsed += 1u;
                for (uint32_t w = 0u; w <= i; ++w)
                {
                    minDistSinceWb[w] += 1u;
                    if (exactSinceWb[w]) distSinceWb[w] += 1u;
                }

                if (canEarlyExit)
                {
                    for (uint32_t w = 0u; w <= i; ++w)
                    {
                        if (minDistSinceWb[w] < 4u)
                        {
                            const FastVuPair &fw = fastPairs[pairs[w]];
                            if (fw.uWriteReg != 0u) { plan[w].needStoreU = true; plan[w].needStoreMaxU = true; }
                            if (fw.lWriteReg != 0u) { plan[w].needStoreL = true; plan[w].needStoreMaxL = true; }
                        }
                    }
                }
            }

            for (uint32_t w = 0u; w < len; ++w)
            {
                const FastVuPair &fw = fastPairs[pairs[w]];
                const uint32_t maxLat = std::max<uint32_t>(fw.uWriteReg != 0u ? 4u : 0u, fw.lWriteReg != 0u ? fw.lWriteLat : 0u);
                if (minDistSinceWb[w] < maxLat)
                {
                    if (fw.uWriteReg != 0u && minDistSinceWb[w] < 4u) { plan[w].needStoreU = true; plan[w].needStoreMaxU = true; }
                    if (fw.lWriteReg != 0u && minDistSinceWb[w] < fw.lWriteLat) { plan[w].needStoreL = true; plan[w].needStoreMaxL = true; }
                }
            }
        }

        X64Asm a{jitCodeMem, jitCodeCap, jitCodeUsed};
        void *const blockStartPtr = jitCodeMem + a.pos;

        // Budget guard at block entry: worstCycles = len * 5 + 16
        const uint32_t worstCycles = len * 5u + 16u;
        a.lea64(RAX, R13, static_cast<int32_t>(worstCycles));
        a.cmpR64R64(RAX, R14);
        const size_t jBudgetFail = a.emitJccRel32Placeholder(0x3u); // jae -> exit 3 (fallback remaining)

        struct DeferredStub
        {
            enum Kind { NormSlow, FmacSlow, SyncXg, ExecXg, FdivSync, ExecFdiv, ExecClip, ExecFcset, ExecFsset, ExecFtoi, CommitFlagsStall } kind;
            size_t jccPos = 0u;
            size_t resumePos = 0u;
            uint32_t pairIdx = 0u;
            uint32_t arg = 0u;
            bool saveXmm0 = false;
        };
        std::vector<DeferredStub> stubs;
        stubs.reserve(16);

        auto emitCallC = [&](void *fnPtr, bool syncInOutCycleDirty)
        {
            if (syncInOutCycleDirty)
            {
                a.movStore64(RSI, jitOff.offMCycle, R13);
                a.movStore32(RBP, jitOff.offVfDirtyMask, R15);
            }
            a.callToAddr(fnPtr);
            if (syncInOutCycleDirty)
            {
                a.movLoad64(R13, RSI, jitOff.offMCycle);
                a.movLoad32(R15, RBP, jitOff.offVfDirtyMask);
            }
        };

        auto emitStoreVfDest = [&](uint8_t reg, uint8_t dest, uint8_t xmmSrc)
        {
            if (reg == 0u || dest == 0u)
                return;
            const int32_t off = jitOff.offSVf + static_cast<int32_t>(reg) * 16;
            if (dest == 0xFu)
            {
                a.vmovupsStore(RBX, off, xmmSrc);
            }
            else if (dest == 0x8u)
            {
                a.vextractpsMem(RBX, off, xmmSrc, 0u);
            }
            else if (dest == 0x4u)
            {
                a.vextractpsMem(RBX, off + 4, xmmSrc, 1u);
            }
            else if (dest == 0x2u)
            {
                a.vextractpsMem(RBX, off + 8, xmmSrc, 2u);
            }
            else if (dest == 0x1u)
            {
                a.vextractpsMem(RBX, off + 12, xmmSrc, 3u);
            }
            else
            {
                const uint8_t sseImm = kVuSseSignToLane[dest & 0xFu];
                a.vblendpsMem(XMM3, xmmSrc, RBX, off, static_cast<uint8_t>((~sseImm) & 0xFu));
                a.vmovupsStore(RBX, off, XMM3);
            }
        };

        uint32_t cleanMask = 1u;
        bool accClean = false;

        auto emitReadNorm4 = [&](uint8_t xmmDst, uint8_t reg)
        {
            const int32_t off = jitOff.offSVf + static_cast<int32_t>(reg) * 16;
            if (reg == 0u || (cleanMask & (1u << reg)) != 0u)
            {
                a.vmovupsLoad(xmmDst, RBX, off);
                return;
            }
            // Load into XMM0 if dirty normalize is needed? Use XMM0 directly if xmmDst == XMM0, else move via XMM0 if dirty:
            a.vmovupsLoad(xmmDst, RBX, off);
            a.testR32Imm(R15, 1u << reg);
            const size_t jDirty = a.emitJccRel32Placeholder(0x5u); // jnz -> norm stub
            const size_t resume = a.pos;
            stubs.push_back({DeferredStub::NormSlow, jDirty, resume, 0u, xmmDst, false});
        };

        auto emitReadNormAcc = [&](uint8_t xmmDst)
        {
            a.vmovupsLoad(xmmDst, RBX, jitOff.offSAcc);
            if (!accClean)
            {
                a.cmpMem8Imm(RBP, jitOff.offAccDirty, 0u);
                const size_t jDirty = a.emitJccRel32Placeholder(0x5u);
                const size_t resume = a.pos;
                stubs.push_back({DeferredStub::NormSlow, jDirty, resume, 0u, xmmDst, false});
            }
        };

        auto emitCommitFlagSlotIfMask = [&]()
        {
            a.movR32R32(RAX, R13);
            a.andR32Imm(RAX, 7u);
            a.emitU8(0x0Fu);
            a.emitU8(0xA3u);
            a.emitU8(0x85u);
            a.emitI32(jitOff.offFlagRingMask); // bt dword ptr [rbp + offFlagRingMask], eax
            const size_t jSkip = a.emitJccRel32Placeholder(0x3u); // jnc skip
            a.callToAddr(jitCommitSlotStubPtr);
            a.patchRel32(jSkip, a.pos);
        };

        const uint32_t pairMask = jitPairMask;

        for (uint32_t i = 0u; i < len; ++i)
        {
            const uint32_t pIdx = pairs[i];
            const FastVuPair &fp = fastPairs[pIdx];

            // 1. Stall / hazard waits
            const bool needCheckFdiv = (fp.hazardFlags & 0x1u) != 0u;
            const bool uReadsQ = (fp.uKind == U_MULQ || fp.uKind == U_ADDQ || fp.uKind == U_SUBQ ||
                                  fp.uKind == U_MADDQ || fp.uKind == U_MSUBQ || fp.uKind == U_MULAQ ||
                                  fp.uKind == U_ADDAQ || fp.uKind == U_SUBAQ || fp.uKind == U_MADDAQ || fp.uKind == U_MSUBAQ);
            if (plan[i].constStall != 0u)
                a.addR64Imm(R13, static_cast<int32_t>(plan[i].constStall));

            if (plan[i].dynCheckVf || plan[i].dynCheckVi)
            {
                if (trackFlags)
                    a.movR64R64(RDX, R13);
                if (plan[i].dynCheckVf)
                {
                    for (uint32_t k = 0u; k < fp.vfReadCount; ++k)
                    {
                        const uint8_t reg = fp.vfReadReg[k];
                        const uint8_t lanes = plan[i].dynCheckVfLanes[k];
                        if (reg == 0u || lanes == 0u)
                            continue;
                        for (uint32_t c = 0u; c < 4u; ++c)
                        {
                            if ((lanes & (0x8u >> c)) == 0u)
                                continue;
                            const int32_t rOff = jitOff.offVfReady + static_cast<int32_t>(reg) * 32 + static_cast<int32_t>(c) * 8;
                            a.movLoad64(RAX, RSI, rOff);
                            a.cmpR64R64(R13, RAX);
                            a.cmovb64(R13, RAX);
                        }
                    }
                }
                if (plan[i].dynCheckVi)
                {
                    for (uint32_t r = 1u; r < 16u; ++r)
                    {
                        if (plan[i].dynCheckViMask & (1u << r))
                        {
                            const int32_t rOff = jitOff.offViReady + static_cast<int32_t>(r) * 8;
                            a.movLoad64(RAX, RSI, rOff);
                            a.cmpR64R64(R13, RAX);
                            a.cmovb64(R13, RAX);
                        }
                    }
                }
                if (trackFlags)
                {
                    a.cmpR64R64(R13, RDX);
                    const size_t jNoStall = a.emitJccRel32Placeholder(0x6u); // jbe no_stall
                    a.cmpMem8Imm(RBP, jitOff.offFlagRingMask, 0u);
                    const size_t jNoFlg = a.emitJccRel32Placeholder(0x4u);
                    const size_t jStallFlg = a.emitJmpRel32Placeholder();
                    const size_t resStall = a.pos;
                    stubs.push_back({DeferredStub::CommitFlagsStall, jStallFlg, resStall, pIdx, 0u, false});
                    a.patchRel32(jNoStall, a.pos);
                    a.patchRel32(jNoFlg, a.pos);
                }
            }
            if (needCheckFdiv)
            {
                a.cmpMem8Imm(RSI, jitOff.offFdivValid, 0u);
                const size_t jNoFdiv = a.emitJccRel32Placeholder(0x4u);
                const size_t jFdivSync = a.emitJmpRel32Placeholder();
                const size_t resFdiv = a.pos;
                stubs.push_back({DeferredStub::FdivSync, jFdivSync, resFdiv, pIdx, 1u, false});
                a.patchRel32(jNoFdiv, a.pos);
            }
            else if (uReadsQ)
            {
                a.cmpMem8Imm(RSI, jitOff.offFdivValid, 0u);
                const size_t jNoFdiv = a.emitJccRel32Placeholder(0x4u);
                a.cmpR64Mem64(R13, RSI, jitOff.offFdivReady);
                const size_t jNotReady = a.emitJccRel32Placeholder(0x2u); // jb not_ready
                const size_t jFdivSync = a.emitJmpRel32Placeholder();
                const size_t resFdiv = a.pos;
                stubs.push_back({DeferredStub::FdivSync, jFdivSync, resFdiv, pIdx, 0u, false});
                a.patchRel32(jNoFdiv, a.pos);
                a.patchRel32(jNotReady, a.pos);
            }

            // 2. Compute UPPER into XMM0 (if writes result)
            bool uWritesVf = false;
            bool uWritesAcc = false;
            bool uResultDirty = false;
            const bool pairNeedFlags = trackFlags && ((fp.ctrlFlags & kCtrlFlagAnyLive) != 0u);
            const bool pairNeedSticky = trackFlags && ((fp.ctrlFlags & kCtrlFlagNeedSticky) != 0u);
            const bool skipUpper = (fp.uKind == U_NOP) || ((fp.ctrlFlags & kCtrlUpperNoEffectNoFlags) && !pairNeedFlags);

            if (!skipUpper)
            {
                auto emitFmacFinish = [&](bool isProd, bool toAcc)
                {
                    if (fp.uDest == 0u) return;
                    const size_t firstStubIdx = stubs.size();
                    if (toAcc) uWritesAcc = true; else uWritesVf = (fp.uDst != 0u);
                    if (!trackFlags)
                    {
                        a.vp66op(0xDBu, XMM3, XMM0, XMM6);
                        a.vp66op(0x76u, XMM3, XMM3, XMM6);
                        if (fp.uDest == 0xFu)
                            a.vptest(XMM3, XMM6);
                        else
                            a.vptestMem(XMM3, RBP, jitOff.offConst + static_cast<int32_t>(offsetof(JitConstPool, destExpMask)) + static_cast<int32_t>(fp.uDest & 0xFu) * 16);
                        const size_t jSlow = a.emitJccRel32Placeholder(0x5u);
                        stubs.push_back({DeferredStub::FmacSlow, jSlow, a.pos, pIdx, 0u, false});
                        return;
                    }
                    if (!pairNeedFlags)
                    {
                        const int32_t cBase = jitOff.offConst;
                        a.vp66opMem(0xDBu, XMM3, XMM0, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, expMask)));
                        a.vp66opMem(0x76u, XMM4, XMM3, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, expMask)));
                        a.vp66opMem(0x76u, XMM3, XMM3, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, zeroVec)));
                        a.vp66opMem(0xDBu, XMM5, XMM0, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, absMask)));
                        a.vp66opMem(0x76u, XMM5, XMM5, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, zeroVec)));
                        a.vp66op(0xDFu, XMM5, XMM5, XMM3);
                        a.vp66op(0xEBu, XMM4, XMM4, XMM5);
                        a.vpmovmskb(RAX, XMM4);
                        a.testR32Imm(RAX, kVuDestByteMask16[fp.uDest]);
                        const size_t jSlow = a.emitJccRel32Placeholder(0x5u);
                        stubs.push_back({DeferredStub::FmacSlow, jSlow, a.pos, pIdx, 0u, false});
                        return;
                    }
                    // Track flags and pairNeedFlags == true!
                    const int32_t cBase = jitOff.offConst;
                    const uint32_t dSseMask = kVuSseSignToLane[fp.uDest & 0xFu];
                    if (isProd)
                    {
                        // XMM0=vec, XMM5=leftVec, XMM1=rightVec, XMM2=accVec
                        // Check accZero into R9D first to free XMM2
                        a.vp66opMem(0xDBu, XMM3, XMM2, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, absMask)));
                        a.vp66opMem(0x76u, XMM3, XMM3, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, zeroVec)));
                        a.vmovmskps(R9, XMM3);

                        // anyZero = (abs(l)==0 | abs(r)==0) -> ECX (4 bits)
                        a.vp66opMem(0xDBu, XMM3, XMM5, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, absMask)));
                        a.vp66opMem(0xDBu, XMM4, XMM1, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, absMask)));
                        a.vp66opMem(0x76u, XMM3, XMM3, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, zeroVec)));
                        a.vp66opMem(0x76u, XMM4, XMM4, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, zeroVec)));
                        a.vp66op(0xEBu, XMM3, XMM3, XMM4);
                        a.vmovmskps(RCX, XMM3);

                        // okL = (lExp > prodLo) & (prodHi > lExp)
                        a.vp66opMem(0xDBu, XMM3, XMM5, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, expMask)));
                        a.vmovdquLoad(XMM4, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, prodHi)));
                        a.vp66op(0x66u, XMM4, XMM4, XMM3);
                        a.vp66opMem(0x66u, XMM3, XMM3, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, prodLo)));
                        a.vp66op(0xDBu, XMM3, XMM3, XMM4);

                        // okR = (rExp > prodLo) & (prodHi > rExp)
                        a.vp66opMem(0xDBu, XMM4, XMM1, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, expMask)));
                        a.vmovdquLoad(XMM2, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, prodHi)));
                        a.vp66op(0x66u, XMM2, XMM2, XMM4);
                        a.vp66opMem(0x66u, XMM4, XMM4, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, prodLo)));
                        a.vp66op(0xDBu, XMM4, XMM4, XMM2);

                        a.vp66op(0xDBu, XMM3, XMM3, XMM4);
                        a.vmovmskps(RAX, XMM3);
                        a.orR32R32(RAX, RCX);
                        a.andR32Imm(RAX, dSseMask);
                        a.cmpR32Imm(RAX, static_cast<int32_t>(dSseMask));
                        const size_t jProdSlow = a.emitJccRel32Placeholder(0x5u); // jne -> slow
                        stubs.push_back({DeferredStub::FmacSlow, jProdSlow, a.pos, pIdx, 3u, false});

                        if (pairNeedSticky)
                        {
                            a.vps3op(0x57u, XMM2, XMM5, XMM1);
                            a.vmovmskps(R8, XMM2);
                            a.xorR32R32(RAX, RAX);
                            a.testR32Imm(RCX, dSseMask);
                            a.setcc(0x5u, RAX); // setnz al
                            a.testR32Imm(R8, dSseMask);
                            a.setcc(0x5u, R8); // setnz r8b
                            a.andR32Imm(R8, 1u);
                            a.shlR32Imm(R8, 1u);
                            a.andR32Imm(RAX, 1u);
                            a.orR32R32(R8, RAX); // R8D = extraSticky
                        }
                        else
                        {
                            a.xorR32R32(R8, R8);
                        }
                    }
                    else
                    {
                        a.xorR32R32(R8, R8);
                    }

                    // Check vec (XMM0) badAll = (abs > fltMaxMinus2) | (~zeroVal & exp==0) without clobbering XMM5 or XMM1
                    a.vp66opMem(0xDBu, XMM2, XMM0, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, absMask)));
                    a.vp66opMem(0x66u, XMM4, XMM2, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, fltMaxMinus2))); // inf/nan/fltmax
                    a.vp66opMem(0xDBu, XMM3, XMM2, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, expMask))); // exp
                    a.vp66opMem(0x76u, XMM2, XMM2, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, zeroVec))); // zeroVal
                    a.vmovmskps(RAX, XMM2);
                    a.andR32Imm(RAX, dSseMask); // EAX = active zero lanes
                    a.vp66opMem(0x76u, XMM3, XMM3, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, zeroVec))); // exp==0
                    a.vp66op(0xDFu, XMM3, XMM2, XMM3); // denorm = ~zeroVal & (exp==0)
                    a.vp66op(0xEBu, XMM4, XMM4, XMM3);
                    a.vmovmskps(RDX, XMM4);
                    a.testR32Imm(RDX, dSseMask);
                    const size_t jVecBad = a.emitJccRel32Placeholder(0x5u);
                    stubs.push_back({DeferredStub::FmacSlow, jVecBad, a.pos, pIdx, isProd ? 3u : 2u, false});

                    if (isProd)
                    {
                        // Verify activeZeros: EAX & ~(ECX & R9D) == 0
                        a.movR32R32(RDX, RCX);
                        a.andR32R32(RDX, R9);
                        a.notR32(RDX);
                        a.testR32R32(RAX, RDX);
                        const size_t jBadZero = a.emitJccRel32Placeholder(0x5u);
                        stubs.push_back({DeferredStub::FmacSlow, jBadZero, a.pos, pIdx, 3u, false});
                    }
                    else
                    {
                        a.testR32R32(RAX, RAX);
                        const size_t jSkipSafeZero = a.emitJccRel32Placeholder(0x4u); // jz ok (no zero lanes)
                        // okL = (abs(XMM5)==0) | (exp(XMM5)>prodLo & prodHi>exp(XMM5))
                        a.vp66opMem(0xDBu, XMM3, XMM5, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, absMask)));
                        a.vp66opMem(0x76u, XMM3, XMM3, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, zeroVec)));
                        a.vp66opMem(0xDBu, XMM4, XMM5, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, expMask)));
                        a.vmovdquLoad(XMM2, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, prodHi)));
                        a.vp66op(0x66u, XMM2, XMM2, XMM4);
                        a.vp66opMem(0x66u, XMM4, XMM4, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, prodLo)));
                        a.vp66op(0xDBu, XMM4, XMM4, XMM2);
                        a.vp66op(0xEBu, XMM3, XMM3, XMM4); // okL
                        // okR = (abs(XMM1)==0) | (exp(XMM1)>prodLo & prodHi>exp(XMM1))
                        a.vp66opMem(0xDBu, XMM4, XMM1, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, absMask)));
                        a.vp66opMem(0x76u, XMM4, XMM4, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, zeroVec)));
                        a.vp66opMem(0xDBu, XMM2, XMM1, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, expMask)));
                        a.vmovdquLoad(XMM5, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, prodHi)));
                        a.vp66op(0x66u, XMM5, XMM5, XMM2);
                        a.vp66opMem(0x66u, XMM2, XMM2, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, prodLo)));
                        a.vp66op(0xDBu, XMM2, XMM2, XMM5);
                        a.vp66op(0xEBu, XMM4, XMM4, XMM2); // okR
                        a.vp66op(0xDBu, XMM3, XMM3, XMM4); // okZero
                        a.vmovmskps(RDX, XMM3);
                        a.notR32(RDX);
                        a.testR32R32(RAX, RDX);
                        const size_t jBadBinZero = a.emitJccRel32Placeholder(0x5u);
                        stubs.push_back({DeferredStub::FmacSlow, jBadBinZero, a.pos, pIdx, 2u, false});
                        a.patchRel32(jSkipSafeZero, a.pos);
                    }

                    // Compute mac & status & store into jitFlagRing[(r13+4)&7]
                    a.vmovmskps(RDX, XMM0);
                    a.andR32Imm(RDX, dSseMask); // sign sse lanes
                    // mac = sseSignToMac[rdx] | sseZeroToMac[rax]
                    a.movLoad16USibScale(RCX, RBP, RDX, 1u, cBase + static_cast<int32_t>(offsetof(JitConstPool, sseSignToMac)));
                    a.movLoad16USibScale(R9, RBP, RAX, 1u, cBase + static_cast<int32_t>(offsetof(JitConstPool, sseZeroToMac)));
                    a.orR32R32(RCX, R9); // ECX = mac

                    // status = (rdx != 0 ? 2 : 0) | (rax != 0 ? 1 : 0)
                    a.testR32R32(RDX, RDX);
                    a.setcc(0x5u, RDX);
                    a.andR32Imm(RDX, 1u);
                    a.shlR32Imm(RDX, 1u);
                    a.testR32R32(RAX, RAX);
                    a.setcc(0x5u, RAX);
                    a.andR32Imm(RAX, 1u);
                    a.orR32R32(RDX, RAX); // EDX = status

                    // R9 = (r13 + 4) & 7, RAX = 1 << R9 -> slotPtr in R9
                    a.movR32R32(R9, R13);
                    a.addR32Imm(R9, 4);
                    a.andR32Imm(R9, 7u);
                    // Wait preserve ECX (mac) while shifting: copy R9 -> RAX? Wait shift uses CL (RCX)! Save ECX to R10 first!
                    a.movR32R32(R10, RCX); // R10 = mac
                    a.movR32R32(RCX, R9);  // CL = slotIdx
                    a.movR32Imm(RAX, 1u);
                    a.emitU8(0xD3u); a.emitU8(0xE0u); // shl eax, cl -> RAX = sBit
                    // R9 = R9 * 24 + rbp + offFlagRing
                    a.emitU8(0x4Fu); a.emitU8(0x8Du); a.emitU8(0x0Cu); a.emitU8(0x49u); // lea r9, [r9 + r9*2]
                    a.shlR32Imm(R9, 3u);
                    a.lea64(RCX, RBP, jitOff.offFlagRing);
                    a.emitU8(0x4Cu); a.emitU8(0x01u); a.emitU8(0xC9u); // add rcx, r9 -> RCX = &jitFlagRing[slotIdx]
                    // If (jitFlagRingMask & sBit) == 0: f.ops = 0; jitFlagRingMask |= sBit
                    a.movLoad32(R9, RBP, jitOff.offFlagRingMask);
                    a.testR32R32(R9, RAX);
                    const size_t jSlotUsed = a.emitJccRel32Placeholder(0x5u);
                    a.movStore8Imm(RCX, static_cast<int32_t>(offsetof(JitFlagSlot, ops)), 0u);
                    a.orR32R32(R9, RAX);
                    a.movStore32(RBP, jitOff.offFlagRingMask, R9);
                    a.patchRel32(jSlotUsed, a.pos);
                    // Store readyCycle = r13 + 4, mac=R10, status=RDX, extraSticky=R8, ops |= 3
                    a.lea64(RAX, R13, 4);
                    a.movStore64(RCX, static_cast<int32_t>(offsetof(JitFlagSlot, readyCycle)), RAX);
                    a.movStore16(RCX, static_cast<int32_t>(offsetof(JitFlagSlot, mac)), R10);
                    a.movStore16(RCX, static_cast<int32_t>(offsetof(JitFlagSlot, status)), RDX);
                    a.movStore16(RCX, static_cast<int32_t>(offsetof(JitFlagSlot, extraSticky)), R8);
                    a.movLoad8U(RAX, RCX, static_cast<int32_t>(offsetof(JitFlagSlot, ops)));
                    a.orR32Imm(RAX, 3u);
                    a.movStore8(RCX, static_cast<int32_t>(offsetof(JitFlagSlot, ops)), RAX);
                    for (size_t s = firstStubIdx; s < stubs.size(); ++s)
                        stubs[s].resumePos = a.pos;
                };

                auto emitUpperRhs = [&](uint8_t xmmDst, uint8_t kind)
                {
                    if (kind == 0u) // FT
                    {
                        emitReadNorm4(xmmDst, fp.uFt);
                    }
                    else if (kind == 1u) // BC
                    {
                        const int32_t off = jitOff.offSVf + static_cast<int32_t>(fp.uFt) * 16 + static_cast<int32_t>(fp.uBc) * 4;
                        a.vbroadcastss(xmmDst, RBX, off);
                        if (fp.uFt != 0u && (cleanMask & (1u << fp.uFt)) == 0u)
                        {
                            a.testR32Imm(R15, 1u << fp.uFt);
                            const size_t jD = a.emitJccRel32Placeholder(0x5u);
                            stubs.push_back({DeferredStub::NormSlow, jD, a.pos, (static_cast<uint32_t>(fp.uFt) << 8) | fp.uBc | 0x80000000u, xmmDst, false});
                        }
                    }
                    else if (kind == 2u) // I
                    {
                        a.vbroadcastss(xmmDst, RBP, jitOff.offCachedINorm);
                    }
                    else // Q
                    {
                        a.vbroadcastss(xmmDst, RBP, jitOff.offCachedQNorm);
                    }
                };

                switch (fp.uKind)
                {
                case U_ADD: case U_ADDBC: case U_ADDI: case U_ADDQ:
                case U_ADDA: case U_ADDABC: case U_ADDAI: case U_ADDAQ:
                {
                    const uint8_t rhsK = (fp.uKind == U_ADDBC || fp.uKind == U_ADDABC) ? 1u :
                                         (fp.uKind == U_ADDI || fp.uKind == U_ADDAI) ? 2u :
                                         (fp.uKind == U_ADDQ || fp.uKind == U_ADDAQ) ? 3u : 0u;
                    const bool toAcc = (fp.uAccWrite != 0u);
                    emitUpperRhs(XMM1, rhsK);
                    emitReadNorm4(XMM5, fp.uFs);
                    a.vps3op(0x58u, XMM0, XMM5, XMM1);
                    emitFmacFinish(false, toAcc);
                    break;
                }
                case U_SUB: case U_SUBBC: case U_SUBI: case U_SUBQ:
                case U_SUBA: case U_SUBABC: case U_SUBAI: case U_SUBAQ:
                {
                    const uint8_t rhsK = (fp.uKind == U_SUBBC || fp.uKind == U_SUBABC) ? 1u :
                                         (fp.uKind == U_SUBI || fp.uKind == U_SUBAI) ? 2u :
                                         (fp.uKind == U_SUBQ || fp.uKind == U_SUBAQ) ? 3u : 0u;
                    const bool toAcc = (fp.uAccWrite != 0u);
                    emitUpperRhs(XMM1, rhsK);
                    emitReadNorm4(XMM5, fp.uFs);
                    a.vps3op(0x5Cu, XMM0, XMM5, XMM1);
                    emitFmacFinish(false, toAcc);
                    break;
                }
                case U_MUL: case U_MULBC: case U_MULI: case U_MULQ:
                case U_MULA: case U_MULABC: case U_MULAI: case U_MULAQ:
                {
                    const uint8_t rhsK = (fp.uKind == U_MULBC || fp.uKind == U_MULABC) ? 1u :
                                         (fp.uKind == U_MULI || fp.uKind == U_MULAI) ? 2u :
                                         (fp.uKind == U_MULQ || fp.uKind == U_MULAQ) ? 3u : 0u;
                    const bool toAcc = (fp.uAccWrite != 0u);
                    emitUpperRhs(XMM1, rhsK);
                    emitReadNorm4(XMM5, fp.uFs);
                    a.vps3op(0x59u, XMM0, XMM5, XMM1);
                    emitFmacFinish(false, toAcc);
                    break;
                }
                case U_MADD: case U_MADDBC: case U_MADDI: case U_MADDQ:
                case U_MADDA: case U_MADDABC: case U_MADDAI: case U_MADDAQ:
                {
                    const uint8_t rhsK = (fp.uKind == U_MADDBC || fp.uKind == U_MADDABC) ? 1u :
                                         (fp.uKind == U_MADDI || fp.uKind == U_MADDAI) ? 2u :
                                         (fp.uKind == U_MADDQ || fp.uKind == U_MADDAQ) ? 3u : 0u;
                    const bool toAcc = (fp.uAccWrite != 0u);
                    emitReadNormAcc(XMM2);
                    emitUpperRhs(XMM1, rhsK);
                    emitReadNorm4(XMM5, fp.uFs);
                    a.vps3op(0x59u, XMM0, XMM5, XMM1);
                    a.vps3op(0x58u, XMM0, XMM2, XMM0);
                    emitFmacFinish(true, toAcc);
                    break;
                }
                case U_MSUB: case U_MSUBBC: case U_MSUBI: case U_MSUBQ:
                case U_MSUBA: case U_MSUBABC: case U_MSUBAI: case U_MSUBAQ:
                {
                    const uint8_t rhsK = (fp.uKind == U_MSUBBC || fp.uKind == U_MSUBABC) ? 1u :
                                         (fp.uKind == U_MSUBI || fp.uKind == U_MSUBAI) ? 2u :
                                         (fp.uKind == U_MSUBQ || fp.uKind == U_MSUBAQ) ? 3u : 0u;
                    const bool toAcc = (fp.uAccWrite != 0u);
                    emitReadNormAcc(XMM2);
                    emitUpperRhs(XMM1, rhsK);
                    emitReadNorm4(XMM5, fp.uFs);
                    a.vps3op(0x59u, XMM0, XMM5, XMM1);
                    a.vps3op(0x5Cu, XMM0, XMM2, XMM0);
                    emitFmacFinish(true, toAcc);
                    break;
                }
                case U_OPMULA:
                case U_OPMSUB:
                {
                    const bool toAcc = (fp.uKind == U_OPMULA);
                    if (!toAcc)
                        emitReadNormAcc(XMM2);
                    emitReadNorm4(XMM1, fp.uFt);
                    emitReadNorm4(XMM5, fp.uFs);
                    a.vpermilps(XMM5, XMM5, 0xC9u);
                    a.vpermilps(XMM1, XMM1, 0xD2u);
                    if (toAcc)
                    {
                        a.vp66op(0xEFu, XMM2, XMM2, XMM2); // zero
                        a.vps3op(0x59u, XMM0, XMM5, XMM1);
                    }
                    else
                    {
                        a.vps3op(0x59u, XMM0, XMM5, XMM1);
                        a.vps3op(0x5Cu, XMM0, XMM2, XMM0);
                    }
                    a.vps3opMem(0x54u, XMM0, XMM0, RBP, jitOff.offConst + static_cast<int32_t>(offsetof(JitConstPool, xyzMask)));
                    emitFmacFinish(true, toAcc);
                    break;
                }
                case U_MAX: case U_MAXBC: case U_MAXI:
                    if (fp.uDst != 0u && fp.uDest != 0u)
                    {
                        const uint8_t rhsK = (fp.uKind == U_MAXBC) ? 1u : (fp.uKind == U_MAXI ? 2u : 0u);
                        emitUpperRhs(XMM1, rhsK);
                        emitReadNorm4(XMM0, fp.uFs);
                        a.vps3op(0x5Fu, XMM0, XMM0, XMM1);
                        uWritesVf = true;
                    }
                    break;
                case U_MINI: case U_MINIBC: case U_MINII:
                    if (fp.uDst != 0u && fp.uDest != 0u)
                    {
                        const uint8_t rhsK = (fp.uKind == U_MINIBC) ? 1u : (fp.uKind == U_MINII ? 2u : 0u);
                        emitUpperRhs(XMM1, rhsK);
                        emitReadNorm4(XMM0, fp.uFs);
                        a.vps3op(0x5Du, XMM0, XMM0, XMM1);
                        uWritesVf = true;
                    }
                    break;
                case U_ABS:
                    if (fp.uDst != 0u && fp.uDest != 0u)
                    {
                        emitReadNorm4(XMM0, fp.uFs);
                        a.vps3opMem(0x54u, XMM0, XMM0, RBP, jitOff.offConst + static_cast<int32_t>(offsetof(JitConstPool, absMask)));
                        uWritesVf = true;
                    }
                    break;
                case U_ITOF:
                    if (fp.uDst != 0u && fp.uDest != 0u)
                    {
                        a.vcvtdq2psMem(XMM0, RBX, jitOff.offSVf + static_cast<int32_t>(fp.uFs) * 16);
                        if (fp.uBc != 0u)
                            a.vps3opMem(0x59u, XMM0, XMM0, RBP, jitOff.offConst + static_cast<int32_t>(offsetof(JitConstPool, itofScales)) + static_cast<int32_t>(fp.uBc) * 16);
                        uWritesVf = true;
                    }
                    break;
                case U_FTOI:
                    if (fp.uDst != 0u && fp.uDest != 0u)
                    {
                        const int32_t cBase = jitOff.offConst;
                        emitReadNorm4(XMM0, fp.uFs);
                        a.vps3opMem(0x59u, XMM1, XMM0, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, ftoiScales)) + static_cast<int32_t>(fp.uBc) * 16);
                        a.vp66opMem(0xDBu, XMM2, XMM1, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, absMask)));
                        a.vcmpltpsMem(XMM2, XMM2, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, ftoiLimit)));
                        a.vmovmskps(RAX, XMM2);
                        a.cmpR32Imm(RAX, 0xF);
                        const size_t jFtoiSlow = a.emitJccRel32Placeholder(0x5u);
                        a.vcvttps2dq(XMM0, XMM1);
                        stubs.push_back({DeferredStub::ExecFtoi, jFtoiSlow, a.pos, pIdx, 0u, false});
                        uWritesVf = true;
                        uResultDirty = true;
                    }
                    break;
                case U_CLIP:
                    a.movR64R64(RCX, RSI);
                    a.movR32Imm(RDX, pIdx);
                    emitCallC(reinterpret_cast<void *>(&jitExecClip), true);
                    break;
                default:
                    break;
                }
            }

            // 3. Execute LOWER (reading pre-pair architectural state!)
            bool lWritesVf = false;
            bool lResultDirty = false;
            bool lLoadedCleanCheck = false;
            const bool upperHasXmm0 = uWritesVf || uWritesAcc;
            const bool isEfuLower = (fp.lKind >= L_ESADD && fp.lKind <= L_WAITP);
            const bool isRLower = (fp.lKind == L_RNEXT || fp.lKind == L_RGET || fp.lKind == L_RINIT || fp.lKind == L_RXOR);
            const bool lowerCallsC = (fp.lKind == L_XGKICK || fp.lKind == L_FCSET || fp.lKind == L_FSSET ||
                                      fp.lKind == L_MFP || isEfuLower || isRLower);
            if (upperHasXmm0 && lowerCallsC)
                a.vmovupsStore(RSP, 32, XMM0);

            // Check DelaysBranch saving oldVi for next pair (if next pair in this block is a branch reading writtenVi)
            bool savedDelayViHere = false;
            if ((fp.ctrlFlags & kCtrlDelaysBranch) && fp.writtenVi != 0u)
            {
                if (i + 1u < len && (fastPairs[pairs[i + 1u]].ctrlFlags & kCtrlIsBranch) &&
                    (fastPairs[pairs[i + 1u]].viReadMask & (1u << fp.writtenVi)))
                {
                    a.movLoad32(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.writtenVi) * 4);
                    a.movStore32(RSP, 64, RAX);
                    savedDelayViHere = true;
                }
                else if (i + 1u == len)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.writtenVi) * 4);
                    a.movStore32(RSI, jitOff.offViBackupVal, RAX);
                    a.movStore8Imm(RSI, jitOff.offViBackupReg, fp.writtenVi);
                    a.movStore8Imm(RSI, jitOff.offViBackupValid, 1u);
                }
            }
            (void)savedDelayViHere;

            auto loadViForBranch = [&](uint8_t reg)
            {
                if (reg == 0u)
                {
                    a.xorR32R32(RAX, RAX);
                    return;
                }
                if (i > 0u && (fastPairs[pairs[i - 1u]].ctrlFlags & kCtrlDelaysBranch) && fastPairs[pairs[i - 1u]].writtenVi == reg)
                {
                    a.movLoad16S(RAX, RSP, 64);
                }
                else if (i == 0u)
                {
                    a.movLoad16S(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(reg) * 4);
                    a.cmpMem8Imm(RSI, jitOff.offViBackupValid, 0u);
                    const size_t jNoB = a.emitJccRel32Placeholder(0x4u);
                    a.movLoad8U(RCX, RSI, jitOff.offViBackupReg);
                    a.cmpR32Imm(RCX, static_cast<int32_t>(reg));
                    const size_t jDiffR = a.emitJccRel32Placeholder(0x5u);
                    a.movLoad16S(RAX, RSI, jitOff.offViBackupVal);
                    a.patchRel32(jNoB, a.pos);
                    a.patchRel32(jDiffR, a.pos);
                }
                else
                {
                    a.movLoad16S(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(reg) * 4);
                }
            };

            auto loadViForBranch2 = [&](uint8_t reg)
            {
                if (reg == 0u)
                {
                    a.xorR32R32(RDX, RDX);
                    return;
                }
                if (i > 0u && (fastPairs[pairs[i - 1u]].ctrlFlags & kCtrlDelaysBranch) && fastPairs[pairs[i - 1u]].writtenVi == reg)
                {
                    a.movLoad16S(RDX, RSP, 64);
                }
                else if (i == 0u)
                {
                    a.movLoad16S(RDX, RBX, jitOff.offSVi + static_cast<int32_t>(reg) * 4);
                    a.cmpMem8Imm(RSI, jitOff.offViBackupValid, 0u);
                    const size_t jNoB = a.emitJccRel32Placeholder(0x4u);
                    a.movLoad8U(RCX, RSI, jitOff.offViBackupReg);
                    a.cmpR32Imm(RCX, static_cast<int32_t>(reg));
                    const size_t jDiffR = a.emitJccRel32Placeholder(0x5u);
                    a.movLoad16S(RDX, RSI, jitOff.offViBackupVal);
                    a.patchRel32(jNoB, a.pos);
                    a.patchRel32(jDiffR, a.pos);
                }
                else
                {
                    a.movLoad16S(RDX, RBX, jitOff.offSVi + static_cast<int32_t>(reg) * 4);
                }
            };

            // Precondition: EAX holds target VU data byte address [0 .. dataSize-16]; preserves EAX across stub.
            auto syncXgkickBeforeStore = [&]()
            {
                a.cmpMem8Imm(RSI, jitOff.offXgkickActive, 0u);
                const size_t jNoXg = a.emitJccRel32Placeholder(0x4u); // je done
                a.cmpMem8Imm(RBP, jitOff.offXgkickFastNoWrap, 0u);
                const size_t jDoStub1 = a.emitJccRel32Placeholder(0x4u); // je stub
                a.cmpR64Mem64(R13, RBP, jitOff.offXgkickEndCycle);
                const size_t jDoStub2 = a.emitJccRel32Placeholder(0x3u); // jae stub
                a.cmpR32Mem32(RAX, RBP, jitOff.offXgkickSourceEnd);
                const size_t jNoOverlap1 = a.emitJccRel32Placeholder(0x3u); // jae done (RAX >= SourceEnd)
                a.lea32(RDX, RAX, 16);
                a.cmpR32Mem32(RDX, RBP, jitOff.offXgkickUncopiedStart);
                const size_t jNoOverlap2 = a.emitJccRel32Placeholder(0x6u); // jbe done (RAX + 16 <= UncopiedStart)
                a.patchRel32(jDoStub1, a.pos);
                a.patchRel32(jDoStub2, a.pos);
                const size_t jXgStub = a.emitJmpRel32Placeholder();
                stubs.push_back({DeferredStub::SyncXg, jXgStub, a.pos, pIdx, 0u, upperHasXmm0});
                a.patchRel32(jNoXg, a.pos);
                a.patchRel32(jNoOverlap1, a.pos);
                a.patchRel32(jNoOverlap2, a.pos);
            };

            auto syncFdivBeforeStatusRead = [&]()
            {
                a.cmpMem8Imm(RSI, jitOff.offFdivValid, 0u);
                const size_t jNoFd = a.emitJccRel32Placeholder(0x4u);
                const size_t jFdStub = a.emitJmpRel32Placeholder();
                stubs.push_back({DeferredStub::FdivSync, jFdStub, a.pos, pIdx, 0u, upperHasXmm0});
                a.patchRel32(jNoFd, a.pos);
            };

            auto emitInlineWaitq = [&](bool fromFdivOp)
            {
                a.cmpMem8Imm(RSI, jitOff.offFdivValid, 0u);
                const size_t jDoneWaitq = a.emitJccRel32Placeholder(0x4u);
                a.movLoad64(RAX, RSI, jitOff.offFdivReady);
                a.cmpR64R64(R13, RAX);
                const size_t jWaitqReady = a.emitJccRel32Placeholder(0x3u); // jae ready
                a.cmpR64R64(RAX, R14);
                const size_t jStub1 = a.emitJccRel32Placeholder(0x3u); // jae stub
                a.cmpMem8Imm(RSI, jitOff.offXgkickActive, 0u);
                const size_t jStub2 = a.emitJccRel32Placeholder(0x5u); // jne stub
                size_t jStub3 = 0u;
                bool hasStub3 = false;
                if (trackFlags)
                {
                    a.cmpMem8Imm(RBP, jitOff.offFlagRingMask, 0u);
                    jStub3 = a.emitJccRel32Placeholder(0x5u); // jne stub
                    hasStub3 = true;
                }
                a.movR64R64(R13, RAX);
                a.patchRel32(jWaitqReady, a.pos);
                a.cmpMem32Imm(RSI, jitOff.offFdivStatusDi, 0u);
                const size_t jStub4 = a.emitJccRel32Placeholder(0x5u); // jne stub
                a.movLoad32(RAX, RSI, jitOff.offFdivValue);
                a.movR32R32(RDX, RAX);
                a.andR32Imm(RDX, 0x7F800000u);
                a.cmpR32Imm(RDX, 0x7F800000);
                const size_t jStub5 = a.emitJccRel32Placeholder(0x4u); // je stub (Inf/NaN)
                size_t jStub6 = 0u;
                bool hasStub6 = false;
                if (trackFlags)
                {
                    a.testR32R32(RDX, RDX);
                    const size_t jExpNz = a.emitJccRel32Placeholder(0x5u);
                    a.testR32Imm(RAX, 0x7FFFFFFFu);
                    jStub6 = a.emitJccRel32Placeholder(0x5u); // jnz stub (denorm)
                    hasStub6 = true;
                    a.patchRel32(jExpNz, a.pos);
                }
                a.movStore32(RBX, jitOff.offSQ, RAX);
                a.movStore32(RBP, jitOff.offCachedQNorm, RAX);
                a.movLoad32(RDX, RBX, jitOff.offSStatus);
                a.andR32Imm(RDX, 0xFFFFFFCFu);
                a.movStore32(RBX, jitOff.offSStatus, RDX);
                a.movStore8Imm(RSI, jitOff.offFdivValid, 0u);
                const size_t jDoneFast = a.emitJmpRel32Placeholder();

                a.patchRel32(jStub1, a.pos);
                a.patchRel32(jStub2, a.pos);
                if (hasStub3) a.patchRel32(jStub3, a.pos);
                a.patchRel32(jStub4, a.pos);
                a.patchRel32(jStub5, a.pos);
                if (hasStub6) a.patchRel32(jStub6, a.pos);
                const size_t jSlow = a.emitJmpRel32Placeholder();
                stubs.push_back({fromFdivOp ? DeferredStub::ExecFdiv : DeferredStub::FdivSync,
                                 jSlow, a.pos, pIdx, fromFdivOp ? 0u : 1u, upperHasXmm0});
                a.patchRel32(jDoneWaitq, a.pos);
                a.patchRel32(jDoneFast, a.pos);
            };

            switch (fp.lKind)
            {
            case L_NOP:
                break;
            case L_LOI:
            {
                uint32_t normBits = 0u;
                std::memcpy(&normBits, &fp.loiImm, 4u);
                a.movStore32Imm(RBX, jitOff.offSI, fp.lower);
                a.movStore32Imm(RBP, jitOff.offCachedINorm, normBits);
                break;
            }
            case L_LQ:
                if (fp.lWriteReg != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4);
                    if (fp.imm != 0) a.addR32Imm(RAX, fp.imm);
                    a.shlR32Imm(RAX, 4u);
                    a.andR32R32(RAX, R12);
                    a.vmovupsLoadSib(XMM4, RDI, RAX);
                    lWritesVf = true;
                    if (fp.lDest == 0xFu) lLoadedCleanCheck = true;
                    else lResultDirty = true;
                }
                break;
            case L_LQI:
                a.movLoad16U(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4);
                if (fp.lViS != 0u)
                {
                    a.lea32(RDX, RAX, 1);
                    a.movsx16(RDX, RDX);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4, RDX);
                }
                if (fp.lWriteReg != 0u)
                {
                    a.shlR32Imm(RAX, 4u);
                    a.andR32R32(RAX, R12);
                    a.vmovupsLoadSib(XMM4, RDI, RAX);
                    lWritesVf = true;
                    if (fp.lDest == 0xFu) lLoadedCleanCheck = true;
                    else lResultDirty = true;
                }
                break;
            case L_LQD:
                if (fp.lViS != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4);
                    a.addR32Imm(RAX, -1);
                    a.movsx16(RAX, RAX);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4, RAX);
                    a.movzx16(RAX, RAX);
                }
                else
                {
                    a.xorR32R32(RAX, RAX);
                }
                if (fp.lWriteReg != 0u)
                {
                    a.shlR32Imm(RAX, 4u);
                    a.andR32R32(RAX, R12);
                    a.vmovupsLoadSib(XMM4, RDI, RAX);
                    lWritesVf = true;
                    if (fp.lDest == 0xFu) lLoadedCleanCheck = true;
                    else lResultDirty = true;
                }
                break;
            case L_SQ:
                a.movLoad32(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4);
                if (fp.imm != 0) a.addR32Imm(RAX, fp.imm);
                a.shlR32Imm(RAX, 4u);
                a.andR32R32(RAX, R12);
                syncXgkickBeforeStore();
                a.vmovupsLoad(XMM1, RBX, jitOff.offSVf + static_cast<int32_t>(fp.lVfS) * 16);
                if (fp.lDest != 0xFu)
                {
                    a.vmovupsLoadSib(XMM2, RDI, RAX);
                    a.vblendps(XMM1, XMM2, XMM1, kVuSseSignToLane[fp.lDest & 0xFu]);
                }
                a.vmovupsStoreSib(RDI, RAX, XMM1);
                break;
            case L_SQI:
                a.movLoad16U(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4);
                if (fp.lViT != 0u)
                {
                    a.lea32(RDX, RAX, 1);
                    a.movsx16(RDX, RDX);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4, RDX);
                }
                a.shlR32Imm(RAX, 4u);
                a.andR32R32(RAX, R12);
                syncXgkickBeforeStore();
                a.vmovupsLoad(XMM1, RBX, jitOff.offSVf + static_cast<int32_t>(fp.lVfS) * 16);
                if (fp.lDest != 0xFu)
                {
                    a.vmovupsLoadSib(XMM2, RDI, RAX);
                    a.vblendps(XMM1, XMM2, XMM1, kVuSseSignToLane[fp.lDest & 0xFu]);
                }
                a.vmovupsStoreSib(RDI, RAX, XMM1);
                break;
            case L_SQD:
                if (fp.lViT != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4);
                    a.addR32Imm(RAX, -1);
                    a.movsx16(RAX, RAX);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4, RAX);
                    a.movzx16(RAX, RAX);
                }
                else
                {
                    a.xorR32R32(RAX, RAX);
                }
                a.shlR32Imm(RAX, 4u);
                a.andR32R32(RAX, R12);
                syncXgkickBeforeStore();
                a.vmovupsLoad(XMM1, RBX, jitOff.offSVf + static_cast<int32_t>(fp.lVfS) * 16);
                if (fp.lDest != 0xFu)
                {
                    a.vmovupsLoadSib(XMM2, RDI, RAX);
                    a.vblendps(XMM1, XMM2, XMM1, kVuSseSignToLane[fp.lDest & 0xFu]);
                }
                a.vmovupsStoreSib(RDI, RAX, XMM1);
                break;
            case L_MOVE:
                if (fp.lWriteReg != 0u)
                {
                    a.vmovupsLoad(XMM4, RBX, jitOff.offSVf + static_cast<int32_t>(fp.lVfS) * 16);
                    lWritesVf = true;
                    lResultDirty = (fp.lVfS != 0u) && ((cleanMask & (1u << fp.lVfS)) == 0u);
                }
                break;
            case L_MR32:
                if (fp.lWriteReg != 0u)
                {
                    a.vmovupsLoad(XMM4, RBX, jitOff.offSVf + static_cast<int32_t>(fp.lVfS) * 16);
                    a.vpermilps(XMM4, XMM4, 0x39u); // _MM_SHUFFLE(0,3,2,1)
                    lWritesVf = true;
                    lResultDirty = (fp.lVfS != 0u) && ((cleanMask & (1u << fp.lVfS)) == 0u);
                }
                break;
            case L_IADDIU:
                if (fp.lViT != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4);
                    a.addR32Imm(RAX, fp.imm);
                    a.movsx16(RAX, RAX);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4, RAX);
                }
                break;
            case L_ISUBIU:
                if (fp.lViT != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4);
                    a.addR32Imm(RAX, -fp.imm);
                    a.movsx16(RAX, RAX);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4, RAX);
                }
                break;
            case L_IADDI:
                if (fp.lViT != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4);
                    a.addR32Imm(RAX, fp.imm);
                    a.movsx16(RAX, RAX);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4, RAX);
                }
                break;
            case L_IADD:
                if (fp.lViD != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4);
                    a.movLoad32(RDX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4);
                    a.addR32R32(RAX, RDX);
                    a.movsx16(RAX, RAX);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViD) * 4, RAX);
                }
                break;
            case L_ISUB:
                if (fp.lViD != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4);
                    a.movLoad32(RDX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4);
                    a.subR32R32(RAX, RDX);
                    a.movsx16(RAX, RAX);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViD) * 4, RAX);
                }
                break;
            case L_IAND:
                if (fp.lViD != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4);
                    a.movLoad32(RDX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4);
                    a.andR32R32(RAX, RDX);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViD) * 4, RAX);
                }
                break;
            case L_IOR:
                if (fp.lViD != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4);
                    a.movLoad32(RDX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4);
                    a.orR32R32(RAX, RDX);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViD) * 4, RAX);
                }
                break;
            case L_ILW:
                if (fp.lViT != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4);
                    if (fp.imm != 0) a.addR32Imm(RAX, fp.imm);
                    a.shlR32Imm(RAX, 4u);
                    a.andR32R32(RAX, R12);
                    a.movLoad16SSib(RAX, RDI, RAX, static_cast<int32_t>(fp.lComp) * 4);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4, RAX);
                    a.lea64(RAX, R13, 4);
                    a.movStore64(RSI, jitOff.offViReady + static_cast<int32_t>(fp.lViT) * 8, RAX);
                    a.cmpR64Mem64(RAX, RSI, jitOff.offMaxViReady);
                    const size_t jNoMax = a.emitJccRel32Placeholder(0x6u);
                    a.movStore64(RSI, jitOff.offMaxViReady, RAX);
                    a.patchRel32(jNoMax, a.pos);
                }
                break;
            case L_ILWR:
                if (fp.lViT != 0u)
                {
                    a.movLoad16U(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4);
                    a.shlR32Imm(RAX, 4u);
                    a.andR32R32(RAX, R12);
                    a.movLoad16SSib(RAX, RDI, RAX, static_cast<int32_t>(fp.lComp) * 4);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4, RAX);
                    a.lea64(RAX, R13, 4);
                    a.movStore64(RSI, jitOff.offViReady + static_cast<int32_t>(fp.lViT) * 8, RAX);
                    a.cmpR64Mem64(RAX, RSI, jitOff.offMaxViReady);
                    const size_t jNoMax = a.emitJccRel32Placeholder(0x6u);
                    a.movStore64(RSI, jitOff.offMaxViReady, RAX);
                    a.patchRel32(jNoMax, a.pos);
                }
                break;
            case L_ISW:
                a.movLoad32(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4);
                if (fp.imm != 0) a.addR32Imm(RAX, fp.imm);
                a.shlR32Imm(RAX, 4u);
                a.andR32R32(RAX, R12);
                syncXgkickBeforeStore();
                a.movR64R64(RCX, RAX);
                a.movLoad16U(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4);
                for (uint32_t c = 0u; c < 4u; ++c)
                    if (fp.lDest & (0x8u >> c))
                        a.storeSib32(RDI, RCX, RAX, static_cast<int32_t>(c * 4u));
                break;
            case L_ISWR:
                a.movLoad16U(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4);
                a.shlR32Imm(RAX, 4u);
                a.andR32R32(RAX, R12);
                syncXgkickBeforeStore();
                a.movR64R64(RCX, RAX);
                a.movLoad16U(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4);
                for (uint32_t c = 0u; c < 4u; ++c)
                    if (fp.lDest & (0x8u >> c))
                        a.storeSib32(RDI, RCX, RAX, static_cast<int32_t>(c * 4u));
                break;
            case L_MTIR:
                if (fp.lViT != 0u)
                {
                    a.movLoad16S(RAX, RBX, jitOff.offSVf + static_cast<int32_t>(fp.lVfS) * 16 + static_cast<int32_t>(fp.lComp) * 4);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4, RAX);
                }
                break;
            case L_MFIR:
                if (fp.lWriteReg != 0u)
                {
                    a.movLoad16S(RAX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4);
                    a.vmovdFromGp(XMM4, RAX);
                    a.vpshufd(XMM4, XMM4, 0u);
                    lWritesVf = true;
                    lResultDirty = true;
                }
                break;
            case L_XTOP:
                if (fp.lViT != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSTop);
                    a.andR32Imm(RAX, 0x3FFu);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4, RAX);
                }
                break;
            case L_XITOP:
                if (fp.lViT != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSItop);
                    a.andR32Imm(RAX, 0x3FFu);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4, RAX);
                }
                break;
            case L_FCEQ:
                a.movLoad32(RAX, RBX, jitOff.offSClip);
                a.andR32Imm(RAX, 0xFFFFFFu);
                a.cmpR32Imm(RAX, fp.imm);
                a.setcc(0x4u, RAX); // sete
                a.andR32Imm(RAX, 1u);
                a.movStore32(RBX, jitOff.offSVi + 4, RAX);
                break;
            case L_FCAND:
                a.movLoad32(RAX, RBX, jitOff.offSClip);
                a.testR32Imm(RAX, static_cast<uint32_t>(fp.imm));
                a.setcc(0x5u, RAX); // setnz
                a.andR32Imm(RAX, 1u);
                a.movStore32(RBX, jitOff.offSVi + 4, RAX);
                break;
            case L_FCOR:
                a.movLoad32(RAX, RBX, jitOff.offSClip);
                a.orR32Imm(RAX, static_cast<uint32_t>(fp.imm));
                a.cmpR32Imm(RAX, 0xFFFFFF);
                a.setcc(0x4u, RAX);
                a.andR32Imm(RAX, 1u);
                a.movStore32(RBX, jitOff.offSVi + 4, RAX);
                break;
            case L_FCGET:
                if (fp.lViT != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSClip);
                    a.andR32Imm(RAX, 0xFFFu);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4, RAX);
                }
                break;
            case L_FCSET:
                a.movR64R64(RCX, RSI);
                a.movR32Imm(RDX, static_cast<uint32_t>(fp.imm));
                emitCallC(reinterpret_cast<void *>(&jitExecFcset), true);
                break;
            case L_FSSET:
                a.movR64R64(RCX, RSI);
                a.movR32Imm(RDX, static_cast<uint32_t>(fp.imm));
                emitCallC(reinterpret_cast<void *>(&jitExecFsset), true);
                break;
            case L_FSEQ:
                syncFdivBeforeStatusRead();
                if (fp.lViT != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSStatus);
                    a.andR32Imm(RAX, 0xFFFu);
                    a.cmpR32Imm(RAX, fp.imm);
                    a.setcc(0x4u, RAX);
                    a.andR32Imm(RAX, 1u);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4, RAX);
                }
                break;
            case L_FSAND:
                syncFdivBeforeStatusRead();
                if (fp.lViT != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSStatus);
                    a.andR32Imm(RAX, 0xFFFu & static_cast<uint32_t>(fp.imm));
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4, RAX);
                }
                break;
            case L_FSOR:
                syncFdivBeforeStatusRead();
                if (fp.lViT != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSStatus);
                    a.andR32Imm(RAX, 0xFFFu);
                    a.orR32Imm(RAX, static_cast<uint32_t>(fp.imm));
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4, RAX);
                }
                break;
            case L_FMEQ:
                if (fp.lViT != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSMac);
                    a.andR32Imm(RAX, 0xFFFFu);
                    a.movLoad16U(RDX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4);
                    a.cmpR32R32(RAX, RDX);
                    a.setcc(0x4u, RAX);
                    a.andR32Imm(RAX, 1u);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4, RAX);
                }
                break;
            case L_FMAND:
                if (fp.lViT != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSMac);
                    a.movLoad16U(RDX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4);
                    a.andR32R32(RAX, RDX);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4, RAX);
                }
                break;
            case L_FMOR:
                if (fp.lViT != 0u)
                {
                    a.movLoad32(RAX, RBX, jitOff.offSMac);
                    a.movLoad16U(RDX, RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViS) * 4);
                    a.orR32R32(RAX, RDX);
                    a.movStore32(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4, RAX);
                }
                break;
            case L_XGKICK:
                a.movR64R64(RCX, RSI);
                a.movR32Imm(RDX, pIdx);
                emitCallC(reinterpret_cast<void *>(&jitExecXgkick), true);
                break;
            case L_WAITQ:
                emitInlineWaitq(false);
                break;
            case L_DIV:
            case L_SQRT:
            case L_RSQRT:
            {
                emitInlineWaitq(true);
                const uint32_t opVfMask = ((fp.lKind != L_SQRT && fp.lVfS != 0u) ? (1u << fp.lVfS) : 0u) |
                                          ((fp.lVfT != 0u) ? (1u << fp.lVfT) : 0u);
                size_t jDirtyOp = 0u;
                bool hasDirtyOp = false;
                if (opVfMask != 0u)
                {
                    a.testR32Imm(R15, opVfMask);
                    jDirtyOp = a.emitJccRel32Placeholder(0x5u); // jnz slow
                    hasDirtyOp = true;
                }
                const int32_t offT = jitOff.offSVf + static_cast<int32_t>(fp.lVfT) * 16 + static_cast<int32_t>(fp.lFtf) * 4;
                a.movLoad32(RCX, RBX, offT);
                a.movR32R32(RDX, RCX);
                if (fp.lKind == L_DIV)
                    a.andR32Imm(RDX, 0x7FFFFFFFu); // |den| must be positive normal [0x00800000, 0x7F800000)
                a.addR32Imm(RDX, -0x00800000);
                a.cmpR32Imm(RDX, 0x7F000000);
                const size_t jBadT = a.emitJccRel32Placeholder(0x3u); // jae slow
                if (fp.lKind == L_DIV || fp.lKind == L_RSQRT)
                {
                    const int32_t offS = jitOff.offSVf + static_cast<int32_t>(fp.lVfS) * 16 + static_cast<int32_t>(fp.lComp) * 4;
                    a.movLoad32(RAX, RBX, offS);
                    a.vmovdFromGp(XMM1, RAX);
                    a.vmovdFromGp(XMM2, RCX);
                    if (fp.lKind == L_RSQRT)
                        a.vsqrtss(XMM2, XMM2, XMM2);
                    a.vdivss(XMM1, XMM1, XMM2);
                }
                else // L_SQRT
                {
                    a.vmovdFromGp(XMM1, RCX);
                    a.vsqrtss(XMM1, XMM1, XMM1);
                }
                a.vmovdToGp(RAX, XMM1);
                a.movStore32(RSI, jitOff.offFdivValue, RAX);
                a.movStore32Imm(RSI, jitOff.offFdivStatusDi, 0u);
                a.lea64(RAX, R13, (fp.lKind == L_RSQRT) ? 13 : 7);
                a.movStore64(RSI, jitOff.offFdivReady, RAX);
                a.movStore8Imm(RSI, jitOff.offFdivValid, 1u);
                const size_t jFdivFastDone = a.emitJmpRel32Placeholder();

                if (hasDirtyOp) a.patchRel32(jDirtyOp, a.pos);
                a.patchRel32(jBadT, a.pos);
                const size_t jFdivSlow = a.emitJmpRel32Placeholder();
                stubs.push_back({DeferredStub::ExecFdiv, jFdivSlow, a.pos, pIdx, 0u, upperHasXmm0});
                a.patchRel32(jFdivFastDone, a.pos);
                break;
            }
            case L_MFP:
                if constexpr (sizeof(interp.m_efuActiveMask) == 1u)
                    a.cmpMem8Imm(RSI, jitOff.offEfuActiveMask, 0u);
                else
                    a.cmpMem32Imm(RSI, jitOff.offEfuActiveMask, 0u);
                {
                    const size_t jNoEfu = a.emitJccRel32Placeholder(0x4u);
                    a.movR64R64(RCX, RSI);
                    emitCallC(reinterpret_cast<void *>(&jitSyncReadyEfu), true);
                    a.patchRel32(jNoEfu, a.pos);
                }
                if (fp.lWriteReg != 0u)
                {
                    a.vbroadcastss(XMM4, RBX, jitOff.offSP);
                    lWritesVf = true;
                    lResultDirty = true;
                }
                break;
            case L_RNEXT:
            case L_RGET:
                a.movR64R64(RCX, RSI);
                a.movR32Imm(RDX, pIdx);
                if (fp.lWriteReg != 0u)
                {
                    a.lea64(R8, RSP, 48);
                    emitCallC(reinterpret_cast<void *>(&jitExecRop), true);
                    a.vmovupsLoad(XMM4, RSP, 48);
                    lWritesVf = true;
                    lResultDirty = true;
                }
                else
                {
                    a.xorR32R32(R8, R8);
                    emitCallC(reinterpret_cast<void *>(&jitExecRop), true);
                }
                break;
            case L_RINIT:
            case L_RXOR:
                a.movR64R64(RCX, RSI);
                a.movR32Imm(RDX, pIdx);
                a.xorR32R32(R8, R8);
                emitCallC(reinterpret_cast<void *>(&jitExecRop), true);
                break;
            case L_ESADD:
            case L_ERSADD:
            case L_ELENG:
            case L_ERLENG:
            case L_ESUM:
            case L_ESQRT:
            case L_ERSQRT:
            case L_ERCPR:
            case L_WAITP:
                a.movR64R64(RCX, RSI);
                a.movR32Imm(RDX, pIdx);
                emitCallC(reinterpret_cast<void *>(&jitExecEfu), true);
                break;
            case L_B:
                a.movStore32Imm(RSP, 64, wrapPair(fp.branchTarget >> 3));
                break;
            case L_BAL:
                if (fp.lViT != 0u)
                {
                    const uint32_t retVal = ((pIdx * 8u) + 16u) >> 3;
                    a.movStore32Imm(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4, retVal);
                }
                a.movStore32Imm(RSP, 64, wrapPair(fp.branchTarget >> 3));
                break;
            case L_JR:
                loadViForBranch(fp.lViS);
                a.movzx16(RAX, RAX);
                a.andR32Imm(RAX, pairMask);
                a.movStore32(RSP, 64, RAX);
                break;
            case L_JALR:
                loadViForBranch(fp.lViS);
                a.movzx16(RAX, RAX);
                a.andR32Imm(RAX, pairMask);
                a.movStore32(RSP, 64, RAX);
                if (fp.lViT != 0u)
                {
                    const uint32_t retVal = ((pIdx * 8u) + 16u) >> 3;
                    a.movStore32Imm(RBX, jitOff.offSVi + static_cast<int32_t>(fp.lViT) * 4, retVal);
                }
                break;
            case L_IBEQ: case L_IBNE: case L_IBLTZ: case L_IBGTZ: case L_IBLEZ: case L_IBGEZ:
            {
                const uint32_t tgtPair = wrapPair(fp.branchTarget >> 3);
                const uint32_t fallPair = wrapPair(pIdx + 2u);
                loadViForBranch(fp.lViS);
                uint8_t cc = 0x4u;
                if (fp.lKind == L_IBEQ || fp.lKind == L_IBNE)
                {
                    loadViForBranch2(fp.lViT);
                    a.cmpR32R32(RAX, RDX);
                    cc = (fp.lKind == L_IBEQ) ? 0x4u : 0x5u;
                }
                else
                {
                    a.testR32R32(RAX, RAX);
                    if (fp.lKind == L_IBLTZ) cc = 0xCu;      // jl
                    else if (fp.lKind == L_IBGTZ) cc = 0xFu; // jg
                    else if (fp.lKind == L_IBLEZ) cc = 0xEu; // jle
                    else cc = 0xDu;                          // jge
                }
                a.movStore32Imm(RSP, 64, fallPair);
                const size_t jNotTaken = a.emitJccRel32Placeholder(cc ^ 1u);
                a.movStore32Imm(RSP, 64, tgtPair);
                a.patchRel32(jNotTaken, a.pos);
                break;
            }
            default:
                break;
            }

            if (upperHasXmm0 && lowerCallsC)
                a.vmovupsLoad(XMM0, RSP, 32);

            // 4. Writeback UPPER and LOWER VF / ACC + dirty mask + vfReady
            if (uWritesVf)
            {
                emitStoreVfDest(fp.uDst, fp.uDest, XMM0);
                if (uResultDirty)
                {
                    a.orR32Imm(R15, 1u << fp.uDst);
                    cleanMask &= ~(1u << fp.uDst);
                }
                else if (fp.uDest == 0xFu)
                {
                    if ((cleanMask & (1u << fp.uDst)) == 0u)
                    {
                        a.andR32Imm(R15, ~(1u << fp.uDst));
                        cleanMask |= (1u << fp.uDst);
                    }
                }
            }
            if (uWritesAcc)
            {
                if (fp.uDest == 0xFu)
                {
                    a.vmovupsStore(RBX, jitOff.offSAcc, XMM0);
                    if (!accClean)
                    {
                        a.movStore8Imm(RBP, jitOff.offAccDirty, 0u);
                        accClean = true;
                    }
                }
                else
                {
                    const uint8_t sseImm = kVuSseSignToLane[fp.uDest & 0xFu];
                    a.vblendpsMem(XMM3, XMM0, RBX, jitOff.offSAcc, static_cast<uint8_t>((~sseImm) & 0xFu));
                    a.vmovupsStore(RBX, jitOff.offSAcc, XMM3);
                }
            }
            if (lWritesVf)
            {
                emitStoreVfDest(fp.lWriteReg, fp.lDest, XMM4);
                if (lLoadedCleanCheck)
                {
                    if (!trackFlags)
                    {
                        a.vp66op(0xDBu, XMM3, XMM4, XMM6);
                        a.vp66op(0x76u, XMM3, XMM3, XMM6);
                        a.vptest(XMM3, XMM6);
                    }
                    else
                    {
                        const int32_t cBase = jitOff.offConst;
                        a.vp66op(0xDBu, XMM3, XMM4, XMM6);
                        a.vp66op(0x76u, XMM2, XMM3, XMM6);
                        a.vp66opMem(0x76u, XMM3, XMM3, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, zeroVec)));
                        a.vp66opMem(0xDBu, XMM5, XMM4, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, absMask)));
                        a.vp66opMem(0x76u, XMM5, XMM5, RBP, cBase + static_cast<int32_t>(offsetof(JitConstPool, zeroVec)));
                        a.vp66op(0xDFu, XMM3, XMM5, XMM3);
                        a.vp66op(0xEBu, XMM2, XMM2, XMM3);
                        a.vpmovmskb(RAX, XMM2);
                        a.testR32R32(RAX, RAX);
                    }
                    const size_t jDirty = a.emitJccRel32Placeholder(0x5u); // jnz -> dirty
                    a.andR32Imm(R15, ~(1u << fp.lWriteReg));
                    const size_t jDone = a.emitJmpRel32Placeholder();
                    a.patchRel32(jDirty, a.pos);
                    a.orR32Imm(R15, 1u << fp.lWriteReg);
                    a.patchRel32(jDone, a.pos);
                    cleanMask &= ~(1u << fp.lWriteReg);
                }
                else if (lResultDirty)
                {
                    if (fp.lKind == L_MOVE || fp.lKind == L_MR32)
                    {
                        a.testR32Imm(R15, 1u << fp.lVfS);
                        const size_t jSrcClean = a.emitJccRel32Placeholder(0x4u);
                        a.orR32Imm(R15, 1u << fp.lWriteReg);
                        const size_t jDoneD = a.emitJmpRel32Placeholder();
                        a.patchRel32(jSrcClean, a.pos);
                        if (fp.lDest == 0xFu)
                            a.andR32Imm(R15, ~(1u << fp.lWriteReg));
                        a.patchRel32(jDoneD, a.pos);
                        cleanMask &= ~(1u << fp.lWriteReg);
                    }
                    else
                    {
                        a.orR32Imm(R15, 1u << fp.lWriteReg);
                        cleanMask &= ~(1u << fp.lWriteReg);
                    }
                }
                else if (fp.lDest == 0xFu)
                {
                    if ((cleanMask & (1u << fp.lWriteReg)) == 0u)
                    {
                        a.andR32Imm(R15, ~(1u << fp.lWriteReg));
                        cleanMask |= (1u << fp.lWriteReg);
                    }
                }
            }

            if (plan[i].needStoreU && fp.uWriteReg != 0u)
            {
                a.lea64(RAX, R13, 4);
                if (fp.uWriteLanes == 0xFu)
                {
                    a.vmovqFromGp(XMM3, RAX);
                    a.vpshufd(XMM3, XMM3, 0x44u);
                    a.vmovdquStore(RSI, jitOff.offVfReady + static_cast<int32_t>(fp.uWriteReg) * 32, XMM3);
                    a.vmovdquStore(RSI, jitOff.offVfReady + static_cast<int32_t>(fp.uWriteReg) * 32 + 16, XMM3);
                }
                else
                {
                    for (uint32_t c = 0u; c < 4u; ++c)
                        if (fp.uWriteLanes & (0x8u >> c))
                            a.movStore64(RSI, jitOff.offVfReady + static_cast<int32_t>(fp.uWriteReg) * 32 + static_cast<int32_t>(c) * 8, RAX);
                }
                if (plan[i].needStoreMaxU)
                {
                    a.cmpR64Mem64(RAX, RSI, jitOff.offMaxVfReady);
                    const size_t jNoM = a.emitJccRel32Placeholder(0x6u);
                    a.movStore64(RSI, jitOff.offMaxVfReady, RAX);
                    a.patchRel32(jNoM, a.pos);
                }
            }
            if (plan[i].needStoreL && fp.lWriteReg != 0u)
            {
                a.lea64(RAX, R13, fp.lWriteLat);
                if (fp.lWriteLanes == 0xFu)
                {
                    a.vmovqFromGp(XMM3, RAX);
                    a.vpshufd(XMM3, XMM3, 0x44u);
                    a.vmovdquStore(RSI, jitOff.offVfReady + static_cast<int32_t>(fp.lWriteReg) * 32, XMM3);
                    a.vmovdquStore(RSI, jitOff.offVfReady + static_cast<int32_t>(fp.lWriteReg) * 32 + 16, XMM3);
                }
                else
                {
                    for (uint32_t c = 0u; c < 4u; ++c)
                        if (fp.lWriteLanes & (0x8u >> c))
                            a.movStore64(RSI, jitOff.offVfReady + static_cast<int32_t>(fp.lWriteReg) * 32 + static_cast<int32_t>(c) * 8, RAX);
                }
                if (plan[i].needStoreMaxL)
                {
                    a.cmpR64Mem64(RAX, RSI, jitOff.offMaxVfReady);
                    const size_t jNoM = a.emitJccRel32Placeholder(0x6u);
                    a.movStore64(RSI, jitOff.offMaxVfReady, RAX);
                    a.patchRel32(jNoM, a.pos);
                }
            }

            // 5. Advance cycle +1 & commit flagRing
            a.addR64Imm(R13, 1);
            if (trackFlags)
                emitCommitFlagSlotIfMask();
            if (fp.lKind == L_XGKICK || fp.lKind == L_DIV || fp.lKind == L_SQRT || fp.lKind == L_RSQRT || fp.lKind == L_WAITQ || isEfuLower)
            {
                // Stall inside C++ might have hit budgetEnd -> exit cleanly if r13 >= r14 unless E-bit handles it
                if (!endsWithEbit || i + 1u < len)
                {
                    a.cmpR64R64(R13, R14);
                    const size_t jUnderB = a.emitJccRel32Placeholder(0x2u); // jb ok
                    // Store next PC before exiting:
                    if (endsWithBranch && i + 1u == len)
                    {
                        a.movLoad32(RAX, RSP, 64);
                        a.shlR32Imm(RAX, 3u);
                        a.movStore32(RBX, jitOff.offSPc, RAX);
                    }
                    else
                    {
                        a.movStore32Imm(RBX, jitOff.offSPc, wrapPair(pIdx + 1u) * 8u);
                    }
                    a.xorR32R32(RAX, RAX);
                    a.jmpToAddr(jitExitCommonPtr);
                    a.patchRel32(jUnderB, a.pos);
                }
            }
        }

        // Clear viBranchBackupValid unless last pair itself set it!
        if (!((fastPairs[pairs[len - 1u]].ctrlFlags & kCtrlDelaysBranch) && fastPairs[pairs[len - 1u]].writtenVi != 0u))
            a.movStore8Imm(RSI, jitOff.offViBackupValid, 0u);

        struct ChainStub
        {
            size_t jmpDispPos = 0u;
            uint32_t targetPair = 0u;
        };
        std::vector<ChainStub> chainStubs;
        const uint32_t modeIdx = trackFlags ? 1u : 0u;
        auto emitDirectChainTo = [&](uint32_t tgtPair)
        {
            if (tgtPair == startPair)
            {
                a.jmpToAddr(blockStartPtr);
            }
            else if (jitBlocks[modeIdx][tgtPair] != jitUncompiledStubPtr)
            {
                a.jmpToAddr(jitBlocks[modeIdx][tgtPair]);
            }
            else
            {
                const size_t dispPos = a.emitJmpRel32Placeholder();
                chainStubs.push_back({dispPos, tgtPair});
            }
        };

        // 6. Block Epilogue: jump to next block or exit
        if (endsWithEbit)
        {
            const uint32_t nextPc = wrapPair(pairs[len - 1u] + 1u) * 8u;
            a.movStore32Imm(RBX, jitOff.offSPc, nextPc);
            a.movR64R64(RCX, RSI);
            emitCallC(reinterpret_cast<void *>(&jitOnEbitExit), true);
            a.xorR32R32(RAX, RAX);
            a.jmpToAddr(jitExitCommonPtr);
        }
        else if (endsWithBranch)
        {
            const FastVuPair &fb = fastPairs[pairs[len - 2u]];
            if (fb.lKind == L_B || fb.lKind == L_BAL)
            {
                emitDirectChainTo(wrapPair(fb.branchTarget >> 3));
            }
            else if (fb.lKind >= L_IBEQ && fb.lKind <= L_IBGEZ)
            {
                const uint32_t tgtPair = wrapPair(fb.branchTarget >> 3);
                const uint32_t fallPair = wrapPair(pairs[len - 2u] + 2u);
                if (tgtPair == fallPair)
                {
                    emitDirectChainTo(tgtPair);
                }
                else
                {
                    a.movLoad32(RAX, RSP, 64);
                    a.cmpR32Imm(RAX, static_cast<int32_t>(fallPair));
                    const size_t jTaken = a.emitJccRel32Placeholder(0x5u); // jne taken
                    emitDirectChainTo(fallPair);
                    a.patchRel32(jTaken, a.pos);
                    emitDirectChainTo(tgtPair);
                }
            }
            else
            {
                a.movLoad32(RAX, RSP, 64);
                a.movR32R32(RDX, RAX);
                a.shlR32Imm(RDX, 3u);
                a.movStore32(RBX, jitOff.offSPc, RDX);
                a.movLoad64(RDX, RBP, jitOff.offActiveBlocks);
                a.emitU8(0xFFu);
                a.emitU8(0x24u);
                a.emitU8(0xC2u); // jmp qword ptr [rdx + rax*8]
            }
        }
        else if (endsWithFallback)
        {
            const uint32_t nextPc = wrapPair(pairs[len - 1u] + 1u) * 8u;
            a.movStore32Imm(RBX, jitOff.offSPc, nextPc);
            a.movR32Imm(RAX, 3u);
            a.jmpToAddr(jitExitCommonPtr);
        }
        else
        {
            emitDirectChainTo(wrapPair(pairs[len - 1u] + 1u));
        }

        // Budget fail exit
        a.patchRel32(jBudgetFail, a.pos);
        a.movStore32Imm(RBX, jitOff.offSPc, startPair * 8u);
        a.movR32Imm(RAX, 3u);
        a.jmpToAddr(jitExitCommonPtr);

        // Out-of-line slow stubs
        for (const DeferredStub &st : stubs)
        {
            a.patchRel32(st.jccPos, a.pos);
            switch (st.kind)
            {
            case DeferredStub::NormSlow:
                if (st.pairIdx & 0x80000000u)
                {
                    // Broadcast slow norm: arg=xmmDst, pairIdx low=reg|(bc<<?) wait: packed (reg<<8)|bc
                    const uint32_t reg = (st.pairIdx >> 8) & 0xFFu;
                    const uint32_t bc = st.pairIdx & 3u;
                    if (st.arg != XMM0) a.vmovupsStore(RSP, 48, XMM0);
                    a.vmovupsLoad(XMM0, RBX, jitOff.offSVf + static_cast<int32_t>(reg) * 16);
                    a.callToAddr(trackFlags ? jitNormTrackPtr : jitNormNoTrackPtr);
                    a.vpermilps(static_cast<uint8_t>(st.arg), XMM0, static_cast<uint8_t>(bc * 0x55u));
                    if (st.arg != XMM0) a.vmovupsLoad(XMM0, RSP, 48);
                }
                else
                {
                    if (st.arg != XMM0)
                    {
                        a.vmovupsStore(RSP, 48, XMM0);
                        a.vmovaps(XMM0, static_cast<uint8_t>(st.arg));
                        a.callToAddr(trackFlags ? jitNormTrackPtr : jitNormNoTrackPtr);
                        a.vmovaps(static_cast<uint8_t>(st.arg), XMM0);
                        a.vmovupsLoad(XMM0, RSP, 48);
                    }
                    else
                    {
                        a.callToAddr(trackFlags ? jitNormTrackPtr : jitNormNoTrackPtr);
                    }
                }
                break;
            case DeferredStub::FmacSlow:
                a.vmovupsStore(RSP, 32, XMM0);
                a.movR64R64(RCX, RSI);
                a.movR32Imm(RDX, st.pairIdx);
                a.lea64(R8, RSP, 32);
                a.movR32Imm(R9, st.arg);
                emitCallC(reinterpret_cast<void *>(&jitFinishFmacSlow), true);
                a.vmovupsLoad(XMM0, RSP, 32);
                break;
            case DeferredStub::SyncXg:
                if (st.saveXmm0) a.vmovupsStore(RSP, 32, XMM0);
                a.movStore32(RSP, 68, RAX);
                a.movR64R64(RCX, RSI);
                emitCallC(reinterpret_cast<void *>(&jitSyncXgkick), true);
                a.movLoad32(RAX, RSP, 68);
                if (st.saveXmm0) a.vmovupsLoad(XMM0, RSP, 32);
                break;
            case DeferredStub::FdivSync:
                if (st.saveXmm0) a.vmovupsStore(RSP, 32, XMM0);
                a.movR64R64(RCX, RSI);
                a.movR32Imm(RDX, st.arg);
                emitCallC(reinterpret_cast<void *>(&jitSyncFdiv), true);
                if (st.saveXmm0) a.vmovupsLoad(XMM0, RSP, 32);
                break;
            case DeferredStub::ExecFdiv:
                if (st.saveXmm0) a.vmovupsStore(RSP, 32, XMM0);
                a.movR64R64(RCX, RSI);
                a.movR32Imm(RDX, st.pairIdx);
                emitCallC(reinterpret_cast<void *>(&jitExecFdiv), true);
                if (st.saveXmm0) a.vmovupsLoad(XMM0, RSP, 32);
                break;
            case DeferredStub::ExecFtoi:
                a.lea64(R8, RSP, 32);
                a.movR64R64(RCX, RSI);
                a.movR32Imm(RDX, st.pairIdx);
                emitCallC(reinterpret_cast<void *>(&jitExecFtoi), true);
                a.vmovupsLoad(XMM0, RSP, 32);
                break;
            case DeferredStub::CommitFlagsStall:
                a.movR64R64(RCX, RSI);
                a.movR64R64(RDX, R13);
                emitCallC(reinterpret_cast<void *>(&jitCommitFlagRingUpTo), true);
                break;
            default:
                break;
            }
            a.jmpToAddr(jitCodeMem + st.resumePos);
        }

        for (const ChainStub &cs : chainStubs)
        {
            a.patchRel32(cs.jmpDispPos, a.pos);
            jitPendingLinks[modeIdx].push_back({cs.targetPair, static_cast<uint32_t>(cs.jmpDispPos)});
            a.movStore32Imm(RBX, jitOff.offSPc, cs.targetPair * 8u);
            a.jmpToAddr(jitUncompiledStubPtr);
        }

        auto &pendingLinks = jitPendingLinks[modeIdx];
        const size_t blockPos = static_cast<size_t>(reinterpret_cast<const uint8_t *>(blockStartPtr) - jitCodeMem);
        for (size_t pi = 0u; pi < pendingLinks.size();)
        {
            if (pendingLinks[pi].targetPair == startPair)
            {
                a.patchRel32(pendingLinks[pi].dispPos, blockPos);
                pendingLinks[pi] = pendingLinks.back();
                pendingLinks.pop_back();
            }
            else
            {
                ++pi;
            }
        }

        jitCodeUsed = a.pos;
        return blockStartPtr;
    }

    void runJitLoop(VU1Interpreter &interp, uint8_t *vuData, uint32_t dataSize, uint32_t codeSize,
                    bool trackFlags, uint64_t budgetEnd, bool &programEnded)
    {
        if (!initJit(interp))
            return;

        jitDataMask = dataSize - 1u;
        jitCodeSize = codeSize;
        jitPairCount = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
        if (jitPairCount == 0u || (jitPairCount & (jitPairCount - 1u)) != 0u)
            return;
        jitPairMask = jitPairCount - 1u;
        jitBudgetEnd = budgetEnd;
        jitProgramEnded = 0u;
        jitFlagRingMask = 0u;
        jitXgkickSyncedCycle = interp.m_cycle;
        jitUpdateXgkickBounds(&interp);
        jitCachedINorm = interp.normalizeOperand(interp.m_state.i);
        jitCachedQNorm = interp.normalizeOperand(interp.m_state.q);
        jitActiveBlocks = jitBlocks[trackFlags ? 1u : 0u];

        auto vecDirtyFn = [trackFlags](__m128 v) -> bool
        {
            const __m128i vi = _mm_castps_si128(v);
            const __m128i expMask = _mm_set1_epi32(0x7F800000);
            const __m128i exp = _mm_and_si128(vi, expMask);
            const __m128i infMask = _mm_cmpeq_epi32(exp, expMask);
            if (!trackFlags)
                return _mm_movemask_epi8(infMask) != 0;
            const __m128i absVi = _mm_and_si128(vi, _mm_set1_epi32(0x7FFFFFFF));
            const __m128i denorm = _mm_and_si128(
                _mm_cmpeq_epi32(exp, _mm_setzero_si128()),
                _mm_cmpgt_epi32(absVi, _mm_setzero_si128()));
            return _mm_movemask_epi8(_mm_or_si128(infMask, denorm)) != 0;
        };
        uint32_t dirtyM = 0u;
        for (uint32_t r = 1u; r < 32u; ++r)
            if (vecDirtyFn(_mm_loadu_ps(interp.m_state.vf[r])))
                dirtyM |= (1u << r);
        jitVfDirtyMask = dirtyM;
        jitAccDirty = vecDirtyFn(_mm_loadu_ps(interp.m_state.acc)) ? 1u : 0u;

        const auto enterFn = reinterpret_cast<JitEnterFn>(jitProloguePtr);
        for (;;)
        {
            const uint32_t reason = enterFn(&interp, vuData, budgetEnd, this);
            if (reason == 1u)
            {
                const uint32_t pIdx = (interp.m_state.pc >> 3) % jitPairCount;
                void *blk = compileJitBlock(interp, pIdx, trackFlags);
                if (!blk)
                    break;
                jitActiveBlocks[pIdx] = blk;
                continue;
            }
            break;
        }
        jitSyncXgkick(&interp);
        if (jitProgramEnded != 0u)
        {
            programEnded = true;
            jitCommitFlagRingUpTo(&interp, ~0ull);
        }
        else if (jitFlagRingMask != 0u)
        {
            jitDrainFlagRingToPipeline(&interp);
        }
        interp.m_state.cycles = interp.m_cycle;
    }
#endif
};

void VU1Interpreter::VuFastExecCacheDeleter::operator()(VuFastExecCache *cache) const noexcept
{
    delete cache;
}

VU1Interpreter::VuFastExecCache &VU1Interpreter::ensureFastExecCache()
{
    if (!m_fastExecCache)
    {
        m_fastExecCache.reset(new VuFastExecCache());
    }
    return *m_fastExecCache;
}


void VU1Interpreter::addVfRead(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (lanes == 0u)
        return;
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
        {
            usage.vfRead[index].lanes |= lanes;
            return;
        }
    }
    if (usage.vfReadCount < usage.vfRead.size())
        usage.vfRead[usage.vfReadCount++] = {reg, lanes};
}

void VU1Interpreter::addVfWrite(InstructionUsage &usage, uint8_t reg, uint8_t lanes)
{
    if (reg == 0u || lanes == 0u)
        return;
    if (usage.vfWrite.reg == 0u)
        usage.vfWrite = {reg, lanes};
    else if (usage.vfWrite.reg == reg)
        usage.vfWrite.lanes |= lanes;
}

uint8_t VU1Interpreter::vfReadLanes(const InstructionUsage &usage, uint8_t reg)
{
    for (uint32_t index = 0; index < usage.vfReadCount; ++index)
    {
        if (usage.vfRead[index].reg == reg)
            return usage.vfRead[index].lanes;
    }
    return 0u;
}

VU1Interpreter::VU1Interpreter(Unit unit)
    : m_unit(unit)
{
    reset();
}

void VU1Interpreter::resetScheduler()
{
    if (m_flagActiveMask != 0u)
    {
        m_flagPipeline = {};
        m_flagActiveMask = 0u;
    }
    if (m_fdiv.valid)
        m_fdiv = {};
    if (m_efuActiveMask != 0u)
    {
        m_efu = {};
        m_efuActiveMask = 0u;
    }
    if (m_storeActiveMask != 0u)
    {
        m_storePipeline = {};
        m_storeActiveMask = 0u;
    }
    if (m_vfActiveMask != 0u)
    {
        m_vfWritePipeline = {};
        m_vfActiveMask = 0u;
    }
    if (m_viActiveMask != 0u)
    {
        m_viWritePipeline = {};
        m_viActiveMask = 0u;
    }
    if (m_accActiveMask != 0u)
    {
        m_accWritePipeline = {};
        m_accActiveMask = 0u;
    }
    m_xgkick.sourceAddress = 0u;
    m_xgkick.totalBytes = 0u;
    m_xgkick.copiedBytes = 0u;
    m_xgkick.currentTagEnd = 0u;
    m_xgkick.cycleCredit = 0u;
    m_xgkick.issueCycle = 0u;
    m_xgkick.active = false;
    m_xgkick.currentTagEop = false;
    if (m_maxVfReadyCycle > m_cycle)
        m_vfReady = {};
    if (m_maxViReadyCycle > m_cycle)
        m_viReady = {};
    if (m_maxAccReadyCycle > m_cycle)
        m_accReady = {};
    m_maxVfReadyCycle = 0;
    m_maxViReadyCycle = 0;
    m_maxAccReadyCycle = 0;
    m_nextFlagCommitCycle = 0;
    m_efuResourceReady = 0;
    if (m_vfRingMask != 0u)
    {
        m_vfRing = {};
        m_vfRingMask = 0u;
    }
    if (m_pendingAccLanes != 0u)
    {
        std::memset(m_pendingAccVal, 0, sizeof(m_pendingAccVal));
        m_pendingAccLanes = 0u;
    }
    m_pendingAccReadyCycle = 0;
    m_lastRingCommittedCycle = m_cycle;
    m_workingClip = m_state.clip;
    m_viBranchBackupValue = 0;
    m_viBranchBackupReg = 0;
    m_viBranchBackupValid = false;
    m_stopRequested = false;
    m_pendingHaltD = false;
    m_pendingHaltT = false;
    if (m_fastExecCache)
        m_fastExecCache->nextSlowCommitCycle = ~0ull;
}

void VU1Interpreter::reset()
{
    std::memset(&m_state, 0, sizeof(m_state));
    m_state.vf[0][3] = 1.0f;
    m_state.q = 1.0f;
    m_state.r = 0x3F800000u;
    m_cycle = 0;
    resetScheduler();
    m_codeReadsMacStatus = true;
}

float VU1Interpreter::broadcast(const float *vf, uint8_t bc)
{
    return normalizeOperand(vf[bc & 3u]);
}

float VU1Interpreter::normalizeOperand(float value) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t exponent = (bits >> 23) & 0xFFu;
    if (exponent == 0u)
    {
        bits &= 0x80000000u;
    }
    else if (exponent == 0xFFu)
    {
        bits = (bits & 0x80000000u) | 0x7F7FFFFFu;
    }
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

float VU1Interpreter::normalizeResult(float value, uint32_t &laneFlags) const
{
    uint32_t bits = 0;
    std::memcpy(&bits, &value, sizeof(bits));
    const uint32_t sign = bits & 0x80000000u;
    const uint32_t magnitude = bits & 0x7FFFFFFFu;
    const uint32_t exponent = (bits >> 23) & 0xFFu;

    laneFlags = sign != 0u ? 0x2u : 0u;
    if (magnitude == 0u)
    {
        laneFlags |= 0x1u;
    }
    else if (exponent == 0u)
    {
        laneFlags |= 0x5u;
        bits = sign;
    }
    else if (exponent == 0xFFu)
    {
        laneFlags |= 0x8u;
        bits = sign | 0x7F7FFFFFu;
    }

    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

uint32_t VU1Interpreter::microAddressMask() const
{
    return m_unit == Unit::VU1 ? 0x3FFFu : 0x0FFFu;
}

int32_t VU1Interpreter::readBranchVi(uint8_t reg) const
{
    if (reg == 0u)
        return 0;
    if (m_viBranchBackupValid &&
        m_viBranchBackupReg == reg)
    {
        return m_viBranchBackupValue;
    }
    return m_state.vi[reg];
}

void VU1Interpreter::recordViWriteForBranch(uint8_t reg, int32_t oldValue)
{
    if (reg == 0u)
        return;
    m_viBranchBackupValue = oldValue;
    m_viBranchBackupReg = reg;
    m_viBranchBackupValid = true;
}

void VU1Interpreter::applyDest(float *dst, const float *result, uint8_t dest)
{
    if (dest & 0x8u)
        dst[0] = result[0];
    if (dest & 0x4u)
        dst[1] = result[1];
    if (dest & 0x2u)
        dst[2] = result[2];
    if (dest & 0x1u)
        dst[3] = result[3];
}

void VU1Interpreter::applyDestAcc(const float *result, uint8_t dest)
{
    applyDest(m_state.acc, result, dest);
}

void VU1Interpreter::normalizeFmacResult(float *result, uint8_t dest,
                                         uint8_t laneFlags[4])
{
    for (uint32_t component = 0; component < 4u; ++component)
    {
        laneFlags[component] = 0u;
        if ((dest & laneForComponent(component)) == 0u)
            continue;

        uint32_t rBits = 0u;
        std::memcpy(&rBits, &result[component], sizeof(rBits));
        const uint32_t rExp = rBits & 0x7F800000u;
        // Fast path: finite normal float strictly below FLT_MAX cannot have overflowed, underflowed, or be zero.
        if (rExp != 0u && rExp != 0x7F800000u && (rBits & 0x7FFFFFFFu) != 0x7F7FFFFFu)
        {
            laneFlags[component] = static_cast<uint8_t>((rBits >> 30) & 0x2u);
            continue;
        }
        if ((rBits & 0x7FFFFFFFu) == 0u)
        {
            const uint8_t op = static_cast<uint8_t>(m_currentUpperInstruction & 0x3Fu);
            const uint8_t special = op >= 0x3Cu
                                        ? static_cast<uint8_t>((m_currentUpperInstruction & 3u) | ((m_currentUpperInstruction >> 4) & 0x7Cu))
                                        : op;
            const bool pureBinary =
                (special <= 0x07u) || (special >= 0x18u && special <= 0x1Cu) ||
                special == 0x1Eu || special == 0x20u || special == 0x22u ||
                special == 0x24u || special == 0x26u || special == 0x28u ||
                special == 0x2Au || special == 0x2Cu;
            if (pureBinary)
            {
                auto safeZeroOperand = [](float v) -> bool
                {
                    uint32_t b = 0u;
                    std::memcpy(&b, &v, sizeof(b));
                    const uint32_t e = (b >> 23) & 0xFFu;
                    return e == 0u || (e >= 0x42u && e <= 0xBCu);
                };
                if (safeZeroOperand(m_state.vf[FS(m_currentUpperInstruction)][component]))
                {
                    float rhsVal = 0.0f;
                    if (special <= 0x07u || (special >= 0x18u && special <= 0x1Bu))
                        rhsVal = m_state.vf[FT(m_currentUpperInstruction)][special & 3u];
                    else if (special == 0x1Cu || special == 0x20u || special == 0x24u)
                        rhsVal = m_state.q;
                    else if (special == 0x1Eu || special == 0x22u || special == 0x26u)
                        rhsVal = m_state.i;
                    else
                        rhsVal = m_state.vf[FT(m_currentUpperInstruction)][component];
                    if (safeZeroOperand(rhsVal))
                    {
                        laneFlags[component] = static_cast<uint8_t>(1u | ((rBits >> 30) & 0x2u));
                        continue;
                    }
                }
            }
        }

        long double exactResult = 0.0L;
        if (calculateFmacExactResult(component, exactResult))
        {
            laneFlags[component] = normalizeFmacExactResult(result[component], exactResult);
            continue;
        }

        uint32_t flags = 0u;
        result[component] = normalizeResult(result[component], flags);
        laneFlags[component] = static_cast<uint8_t>(flags);
    }
}

bool VU1Interpreter::calculateFmacExactResult(uint32_t component,
                                               long double &result) const
{
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu
                                ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu))
                                : 0xFFu;
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);

    const auto operand = [this](float value)
    {
        return static_cast<long double>(normalizeOperand(value));
    };
    const auto vs = [&](uint32_t lane)
    {
        return operand(m_state.vf[fs][lane]);
    };
    const auto vt = [&](uint32_t lane)
    {
        return operand(m_state.vf[ft][lane]);
    };
    const auto acc = [&](uint32_t lane)
    {
        return operand(m_state.acc[lane]);
    };

    const long double q = operand(m_state.q);
    const long double i = operand(m_state.i);

    if (op < 0x3Cu)
    {
        if (op <= 0x03u)
            result = vs(component) + vt(op & 3u);
        else if (op <= 0x07u)
            result = vs(component) - vt(op & 3u);
        else if (op <= 0x0Bu)
            result = acc(component) + vs(component) * vt(op & 3u);
        else if (op <= 0x0Fu)
            result = acc(component) - vs(component) * vt(op & 3u);
        else if (op >= 0x18u && op <= 0x1Bu)
            result = vs(component) * vt(op & 3u);
        else
        {
            switch (op)
            {
            case 0x1Cu:
                result = vs(component) * q;
                break;
            case 0x1Eu:
                result = vs(component) * i;
                break;
            case 0x20u:
                result = vs(component) + q;
                break;
            case 0x21u:
                result = acc(component) + vs(component) * q;
                break;
            case 0x22u:
                result = vs(component) + i;
                break;
            case 0x23u:
                result = acc(component) + vs(component) * i;
                break;
            case 0x24u:
                result = vs(component) - q;
                break;
            case 0x25u:
                result = acc(component) - vs(component) * q;
                break;
            case 0x26u:
                result = vs(component) - i;
                break;
            case 0x27u:
                result = acc(component) - vs(component) * i;
                break;
            case 0x28u:
                result = vs(component) + vt(component);
                break;
            case 0x29u:
                result = acc(component) + vs(component) * vt(component);
                break;
            case 0x2Au:
                result = vs(component) * vt(component);
                break;
            case 0x2Cu:
                result = vs(component) - vt(component);
                break;
            case 0x2Du:
                result = acc(component) - vs(component) * vt(component);
                break;
            case 0x2Eu:
            {
                static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
                static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
                result = component == 3u
                             ? 0.0L
                             : acc(component) - vs(left[component]) * vt(right[component]);
                break;
            }
            default:
                return false;
            }
        }
        return true;
    }

    if (special <= 0x03u)
        result = vs(component) + vt(special & 3u);
    else if (special <= 0x07u)
        result = vs(component) - vt(special & 3u);
    else if (special <= 0x0Bu)
        result = acc(component) + vs(component) * vt(special & 3u);
    else if (special <= 0x0Fu)
        result = acc(component) - vs(component) * vt(special & 3u);
    else if (special >= 0x18u && special <= 0x1Bu)
        result = vs(component) * vt(special & 3u);
    else
    {
        switch (special)
        {
        case 0x1Cu:
            result = vs(component) * q;
            break;
        case 0x1Eu:
            result = vs(component) * i;
            break;
        case 0x20u:
            result = vs(component) + q;
            break;
        case 0x21u:
            result = acc(component) + vs(component) * q;
            break;
        case 0x22u:
            result = vs(component) + i;
            break;
        case 0x23u:
            result = acc(component) + vs(component) * i;
            break;
        case 0x24u:
            result = vs(component) - q;
            break;
        case 0x25u:
            result = acc(component) - vs(component) * q;
            break;
        case 0x26u:
            result = vs(component) - i;
            break;
        case 0x27u:
            result = acc(component) - vs(component) * i;
            break;
        case 0x28u:
            result = vs(component) + vt(component);
            break;
        case 0x29u:
            result = acc(component) + vs(component) * vt(component);
            break;
        case 0x2Au:
            result = vs(component) * vt(component);
            break;
        case 0x2Cu:
            result = vs(component) - vt(component);
            break;
        case 0x2Du:
            result = acc(component) - vs(component) * vt(component);
            break;
        case 0x2Eu:
        {
            static constexpr uint8_t left[4] = {1u, 2u, 0u, 3u};
            static constexpr uint8_t right[4] = {2u, 0u, 1u, 3u};
            result = component == 3u
                         ? 0.0L
                         : vs(left[component]) * vt(right[component]);
            break;
        }
        default:
            return false;
        }
    }
    return true;
}

uint8_t VU1Interpreter::normalizeFmacExactResult(float &value,
                                                  long double exactResult) const
{
    const bool negative = std::signbit(exactResult);
    const long double magnitude = std::fabs(exactResult);
    const long double maximum = static_cast<long double>(std::numeric_limits<float>::max());
    const long double minimum = static_cast<long double>(std::numeric_limits<float>::min());
    uint8_t flags = negative ? 0x2u : 0u;

    uint32_t bits = negative ? 0x80000000u : 0u;
    if (magnitude == 0.0L)
    {
        flags |= 0x1u;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude > maximum)
    {
        flags |= 0x8u;
        bits |= 0x7F7FFFFFu;
        std::memcpy(&value, &bits, sizeof(value));
    }
    else if (magnitude < minimum)
    {
        flags |= 0x5u;
        std::memcpy(&value, &bits, sizeof(value));
    }

    return flags;
}

uint32_t VU1Interpreter::calculateFmacProductSticky(uint8_t dest) const
{
    uint32_t extraSticky = 0u;
    const uint32_t upper = m_currentUpperInstruction;
    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t special = op >= 0x3Cu ? static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu)) : 0xFFu;
    const bool productSum =
        (op >= 0x08u && op <= 0x0Fu) ||
        op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
        op == 0x29u || op == 0x2Du || op == 0x2Eu ||
        (special >= 0x08u && special <= 0x0Fu) ||
        special == 0x21u || special == 0x23u || special == 0x25u ||
        special == 0x27u || special == 0x29u || special == 0x2Du;
    if (!productSum)
        return 0u;

    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    for (uint32_t component = 0; component < 4u; ++component)
    {
        if ((dest & laneForComponent(component)) == 0u)
            continue;
        static constexpr uint8_t crossLeft[4] = {1u, 2u, 0u, 3u};
        static constexpr uint8_t crossRight[4] = {2u, 0u, 1u, 3u};
        const uint8_t leftComponent = op == 0x2Eu ? crossLeft[component] : static_cast<uint8_t>(component);
        const float left = normalizeOperand(m_state.vf[fs][leftComponent]);
        float right = 0.0f;
        if ((op >= 0x08u && op <= 0x0Fu) || (special >= 0x08u && special <= 0x0Fu))
        {
            right = normalizeOperand(m_state.vf[ft][(op >= 0x08u && op <= 0x0Fu ? op : special) & 3u]);
        }
        else if (op == 0x21u || op == 0x25u || special == 0x21u || special == 0x25u)
        {
            right = normalizeOperand(m_state.q);
        }
        else if (op == 0x23u || op == 0x27u || special == 0x23u || special == 0x27u)
        {
            right = normalizeOperand(m_state.i);
        }
        else if (op == 0x2Eu)
        {
            right = normalizeOperand(m_state.vf[ft][crossRight[component]]);
        }
        else
        {
            right = normalizeOperand(m_state.vf[ft][component]);
        }

        uint32_t lBits = 0u, rBits = 0u;
        std::memcpy(&lBits, &left, sizeof(lBits));
        std::memcpy(&rBits, &right, sizeof(rBits));
        const uint32_t lExp = (lBits >> 23) & 0xFFu;
        const uint32_t rExp = (rBits >> 23) & 0xFFu;
        if (lExp >= 0x42u && lExp <= 0xBCu && rExp >= 0x42u && rExp <= 0xBCu)
        {
            extraSticky |= ((lBits ^ rBits) >> 30) & 0x2u;
            continue;
        }
        float product = left * right;
        const long double exactProduct = static_cast<long double>(left) * static_cast<long double>(right);
        const uint8_t productFlags = normalizeFmacExactResult(product, exactProduct);
        // Product-sum instructions report Z/S/U/O from the add/subtract result
        // as current flags, while every product condition accumulates into the
        // corresponding sticky flag.
        extraSticky |= productFlags & 0xFu;
    }
    return extraSticky;
}

void VU1Interpreter::updateFmacFlags(const uint8_t laneFlags[4], uint8_t dest,
                                     uint32_t extraSticky)
{
    if (dest == 0u)
        return;

    uint32_t mac = 0u;
    uint32_t status = 0u;
    for (uint32_t component = 0; component < 4u; ++component)
    {
        const uint8_t lane = laneForComponent(component);
        if ((dest & lane) == 0u)
            continue;

        const uint32_t flags = laneFlags[component];
        if ((flags & 0x1u) != 0u)
            mac |= lane;
        if ((flags & 0x2u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 4;
        if ((flags & 0x4u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 8;
        if ((flags & 0x8u) != 0u)
            mac |= static_cast<uint32_t>(lane) << 12;
        status |= flags;
    }

    const uint32_t freeMask = (~m_flagActiveMask) & ((1u << kMaxFlagEntries) - 1u);
    if (freeMask == 0u)
    {
        reportReservedInstruction(true, 0xFFFFFFFFu);
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
    m_flagActiveMask |= (1u << idx);
    FlagPipelineEntry &entry = m_flagPipeline[idx];
    entry.valid = true;
    entry.issueCycle = m_cycle;
    entry.readyCycle = m_cycle + kFmacLatency;
    entry.mac = mac;
    entry.status = status;
    entry.extraSticky = extraSticky;
    entry.clip = 0u;
    entry.writesMac = true;
    entry.writesStatus = true;
    entry.writesSticky = false;
    entry.writesClip = false;
    if (m_nextFlagCommitCycle == 0u || entry.readyCycle < m_nextFlagCommitCycle)
        m_nextFlagCommitCycle = entry.readyCycle;
}

void VU1Interpreter::applyFmacDest(float *dst, float *result, uint8_t dest)
{
    if (m_codeReadsMacStatus)
    {
        uint8_t laneFlags[4]{};
        normalizeFmacResult(result, dest, laneFlags);
        updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    }
    applyDest(dst, result, dest);
}

void VU1Interpreter::applyFmacDestAcc(float *result, uint8_t dest)
{
    if (m_codeReadsMacStatus)
    {
        uint8_t laneFlags[4]{};
        normalizeFmacResult(result, dest, laneFlags);
        updateFmacFlags(laneFlags, dest, calculateFmacProductSticky(dest));
    }
    applyDestAcc(result, dest);
}

void VU1Interpreter::queueFsset(uint16_t immediate)
{
    uint32_t m = m_flagActiveMask;
    while (m != 0u)
    {
        const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
        m &= m - 1u;
        if (m_flagPipeline[idx].issueCycle == m_cycle)
            m_flagPipeline[idx].writesStatus = false;
    }

    const uint32_t freeMask = (~m_flagActiveMask) & ((1u << kMaxFlagEntries) - 1u);
    if (freeMask == 0u)
    {
        reportReservedInstruction(false, 0xFFFFFFFEu);
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
    m_flagActiveMask |= (1u << idx);
    FlagPipelineEntry &entry = m_flagPipeline[idx];
    entry = {};
    entry.valid = true;
    entry.issueCycle = m_cycle;
    entry.readyCycle = m_cycle + kFmacLatency;
    entry.status = static_cast<uint32_t>(immediate) & 0xFC0u;
    entry.writesSticky = true;
    if (m_nextFlagCommitCycle == 0u || entry.readyCycle < m_nextFlagCommitCycle)
        m_nextFlagCommitCycle = entry.readyCycle;
}

void VU1Interpreter::queueClip(uint32_t clip)
{
    m_workingClip = ((m_workingClip << 6) | (clip & 0x3Fu)) & 0xFFFFFFu;
    const uint32_t freeMask = (~m_flagActiveMask) & ((1u << kMaxFlagEntries) - 1u);
    if (freeMask == 0u)
    {
        reportReservedInstruction(true, 0xFFFFFFFDu);
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
    m_flagActiveMask |= (1u << idx);
    FlagPipelineEntry &entry = m_flagPipeline[idx];
    entry = {};
    entry.valid = true;
    entry.issueCycle = m_cycle;
    entry.readyCycle = m_cycle + kFmacLatency;
    entry.clip = m_workingClip;
    entry.writesClip = true;
    if (m_nextFlagCommitCycle == 0u || entry.readyCycle < m_nextFlagCommitCycle)
        m_nextFlagCommitCycle = entry.readyCycle;
}

void VU1Interpreter::queueFcset(uint32_t clip)
{
    m_workingClip = clip & 0xFFFFFFu;
    uint32_t m = m_flagActiveMask;
    while (m != 0u)
    {
        const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
        m &= m - 1u;
        if (m_flagPipeline[idx].issueCycle == m_cycle)
            m_flagPipeline[idx].writesClip = false;
    }
    const uint32_t freeMask = (~m_flagActiveMask) & ((1u << kMaxFlagEntries) - 1u);
    if (freeMask == 0u)
    {
        reportReservedInstruction(false, 0xFFFFFFFAu);
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
    m_flagActiveMask |= (1u << idx);
    FlagPipelineEntry &entry = m_flagPipeline[idx];
    entry = {};
    entry.valid = true;
    entry.issueCycle = m_cycle;
    entry.readyCycle = m_cycle + kFmacLatency;
    entry.clip = m_workingClip;
    entry.writesClip = true;
    if (m_nextFlagCommitCycle == 0u || entry.readyCycle < m_nextFlagCommitCycle)
        m_nextFlagCommitCycle = entry.readyCycle;
}

void VU1Interpreter::queueQ(float value, uint32_t latency, uint32_t statusDi)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    const uint64_t readyCycle = m_cycle + latency;
    m_fdiv.valid = true;
    m_fdiv.readyCycle = readyCycle;
    m_fdiv.value = value;
    m_fdiv.statusDi = statusDi & 0x30u;
    if (m_fastExecCache && readyCycle < m_fastExecCache->nextSlowCommitCycle)
        m_fastExecCache->nextSlowCommitCycle = readyCycle;
}

void VU1Interpreter::queueP(float value, uint32_t latency)
{
    uint32_t ignoredFlags = 0u;
    value = normalizeResult(value, ignoredFlags);
    const uint32_t freeMask = (~m_efuActiveMask) & 0x3u;
    if (freeMask == 0u)
    {
        reportReservedInstruction(false, 0xFFFFFFF9u);
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
    m_efuActiveMask |= (1u << idx);
    ScalarPipelineEntry &entry = m_efu[idx];
    const uint64_t readyCycle = m_cycle + latency;
    entry.valid = true;
    entry.readyCycle = readyCycle;
    entry.value = value;
    m_efuResourceReady = m_cycle + (latency > 0u ? latency - 1u : 0u);
    if (m_fastExecCache && readyCycle < m_fastExecCache->nextSlowCommitCycle)
        m_fastExecCache->nextSlowCommitCycle = readyCycle;
}

void VU1Interpreter::queueStore(uint32_t address, const uint32_t words[4], uint8_t laneMask)
{
    if (!m_xgkick.active && m_storeActiveMask == 0u)
    {
        if (m_activeVuData && address + 16u <= m_activeVuDataSize)
        {
            if (laneMask == 0xFu)
            {
                std::memcpy(m_activeVuData + address, words, 16u);
            }
            else
            {
                uint32_t oldWords[4];
                std::memcpy(oldWords, m_activeVuData + address, 16u);
                if (laneMask & 0x8u) oldWords[0] = words[0];
                if (laneMask & 0x4u) oldWords[1] = words[1];
                if (laneMask & 0x2u) oldWords[2] = words[2];
                if (laneMask & 0x1u) oldWords[3] = words[3];
                std::memcpy(m_activeVuData + address, oldWords, 16u);
            }
        }
        return;
    }
    const uint32_t freeMask = (~m_storeActiveMask) & ((1u << kMaxPendingStores) - 1u);
    if (freeMask == 0u)
    {
        reportReservedInstruction(false, 0xFFFFFFFCu);
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
    m_storeActiveMask |= (1u << idx);
    PendingStore &store = m_storePipeline[idx];
    const uint64_t readyCycle = m_cycle + 1u;
    store.valid = true;
    store.readyCycle = readyCycle;
    store.address = address;
    store.laneMask = laneMask;
    store.words[0] = words[0];
    store.words[1] = words[1];
    store.words[2] = words[2];
    store.words[3] = words[3];
    if (m_fastExecCache && readyCycle < m_fastExecCache->nextSlowCommitCycle)
        m_fastExecCache->nextSlowCommitCycle = readyCycle;
}

void VU1Interpreter::queueVfWrite(uint8_t reg, uint8_t laneMask,
                                  const float value[4], uint32_t latency)
{
    if (reg == 0u || laneMask == 0u)
        return;
    const uint32_t freeMask = (~m_vfActiveMask) & ((1u << kMaxPendingVfWrites) - 1u);
    if (freeMask == 0u)
    {
        reportReservedInstruction(false, 0xFFFFFFF7u);
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
    m_vfActiveMask |= (1u << idx);
    PendingVfWrite &write = m_vfWritePipeline[idx];
    const uint64_t readyCycle = m_cycle + latency;
    write.valid = true;
    write.readyCycle = readyCycle;
    const uint64_t seq = ++m_nextWriteSequence;
    write.sequence = seq;
    write.reg = reg;
    write.laneMask = laneMask;
    write.value[0] = value[0];
    write.value[1] = value[1];
    write.value[2] = value[2];
    write.value[3] = value[3];
    if (laneMask & 0x8u) m_vfLatestWrite[reg][0] = seq;
    if (laneMask & 0x4u) m_vfLatestWrite[reg][1] = seq;
    if (laneMask & 0x2u) m_vfLatestWrite[reg][2] = seq;
    if (laneMask & 0x1u) m_vfLatestWrite[reg][3] = seq;
    if (m_fastExecCache && readyCycle < m_fastExecCache->nextSlowCommitCycle)
        m_fastExecCache->nextSlowCommitCycle = readyCycle;
}

void VU1Interpreter::queueViWrite(uint8_t reg, int32_t value, uint32_t latency)
{
    if (reg == 0u)
        return;
    const uint32_t freeMask = (~m_viActiveMask) & ((1u << kMaxPendingViWrites) - 1u);
    if (freeMask == 0u)
    {
        reportReservedInstruction(false, 0xFFFFFFF6u);
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
    m_viActiveMask |= (1u << idx);
    PendingViWrite &write = m_viWritePipeline[idx];
    const uint64_t readyCycle = m_cycle + latency;
    write.valid = true;
    write.readyCycle = readyCycle;
    write.sequence = ++m_nextWriteSequence;
    write.reg = reg;
    write.value = value;
    m_viLatestWrite[reg] = write.sequence;
    if (m_fastExecCache && readyCycle < m_fastExecCache->nextSlowCommitCycle)
        m_fastExecCache->nextSlowCommitCycle = readyCycle;
}

void VU1Interpreter::queueAccWrite(uint8_t laneMask, const float value[4], uint32_t latency)
{
    if (laneMask == 0u)
        return;
    const uint32_t freeMask = (~m_accActiveMask) & ((1u << kMaxPendingAccWrites) - 1u);
    if (freeMask == 0u)
    {
        reportReservedInstruction(true, 0xFFFFFFF5u);
        return;
    }
    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
    m_accActiveMask |= (1u << idx);
    PendingAccWrite &write = m_accWritePipeline[idx];
    const uint64_t readyCycle = m_cycle + latency;
    write.valid = true;
    write.readyCycle = readyCycle;
    const uint64_t seq = ++m_nextWriteSequence;
    write.sequence = seq;
    write.laneMask = laneMask;
    write.value[0] = value[0];
    write.value[1] = value[1];
    write.value[2] = value[2];
    write.value[3] = value[3];
    if (laneMask & 0x8u) m_accLatestWrite[0] = seq;
    if (laneMask & 0x4u) m_accLatestWrite[1] = seq;
    if (laneMask & 0x2u) m_accLatestWrite[2] = seq;
    if (laneMask & 0x1u) m_accLatestWrite[3] = seq;
    if (m_fastExecCache && readyCycle < m_fastExecCache->nextSlowCommitCycle)
        m_fastExecCache->nextSlowCommitCycle = readyCycle;
}

void VU1Interpreter::commitReadyPipelines()
{
    if ((m_flagActiveMask | m_efuActiveMask | m_storeActiveMask | m_vfActiveMask | m_viActiveMask | m_accActiveMask | m_vfRingMask | m_pendingAccLanes) == 0u && !m_fdiv.valid)
    {
        m_lastRingCommittedCycle = m_cycle;
        if (m_fastExecCache)
            m_fastExecCache->nextSlowCommitCycle = ~0ull;
        return;
    }

    if (m_flagActiveMask != 0u && m_cycle >= m_nextFlagCommitCycle)
    {
        uint64_t nextFlagCycle = ~0ull;
        uint32_t m = m_flagActiveMask;
        while (m != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
            m &= m - 1u;
            FlagPipelineEntry &entry = m_flagPipeline[idx];
            if (entry.readyCycle > m_cycle)
            {
                if (entry.readyCycle < nextFlagCycle)
                    nextFlagCycle = entry.readyCycle;
                continue;
            }
            if (entry.writesMac)
                m_state.mac = entry.mac;
            if (entry.writesStatus)
            {
                const uint32_t current = entry.status & 0xFu;
                m_state.status = (m_state.status & 0xFF0u) | current | ((current | entry.extraSticky) << 6);
            }
            if (entry.writesSticky)
            {
                m_state.status = (m_state.status & 0x03Fu) | (entry.status & 0xFC0u);
            }
            if (entry.writesClip)
                m_state.clip = entry.clip;
            entry.valid = false;
            m_flagActiveMask &= ~(1u << idx);
        }
        m_nextFlagCommitCycle = (m_flagActiveMask != 0u) ? nextFlagCycle : 0u;
    }

    if (m_fdiv.valid && m_fdiv.readyCycle <= m_cycle)
    {
        m_state.q = m_fdiv.value;
        const uint32_t currentDi = m_fdiv.statusDi & 0x30u;
        m_state.status = (m_state.status & 0xFCFu) | currentDi | (currentDi << 6);
        m_fdiv.valid = false;
    }

    if (m_efuActiveMask != 0u)
    {
        uint32_t m = m_efuActiveMask;
        while (m != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
            m &= m - 1u;
            ScalarPipelineEntry &entry = m_efu[idx];
            if (entry.readyCycle <= m_cycle)
            {
                m_state.p = entry.value;
                entry.valid = false;
                m_efuActiveMask &= ~(1u << idx);
            }
        }
    }

    if (m_storeActiveMask != 0u)
    {
        uint32_t m = m_storeActiveMask;
        while (m != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
            m &= m - 1u;
            PendingStore &store = m_storePipeline[idx];
            if (store.readyCycle > m_cycle)
                continue;
            if (m_activeVuData && store.address + 16u <= m_activeVuDataSize)
            {
                if (store.laneMask == 0xFu)
                {
                    std::memcpy(m_activeVuData + store.address, store.words.data(), 16u);
                }
                else
                {
                    uint32_t oldWords[4];
                    std::memcpy(oldWords, m_activeVuData + store.address, 16u);
                    if (store.laneMask & 0x8u) oldWords[0] = store.words[0];
                    if (store.laneMask & 0x4u) oldWords[1] = store.words[1];
                    if (store.laneMask & 0x2u) oldWords[2] = store.words[2];
                    if (store.laneMask & 0x1u) oldWords[3] = store.words[3];
                    std::memcpy(m_activeVuData + store.address, oldWords, 16u);
                }
            }
            store.valid = false;
            m_storeActiveMask &= ~(1u << idx);
        }
    }

    if (m_vfRingMask != 0u && m_cycle > m_lastRingCommittedCycle)
    {
        const uint64_t endC = std::min(m_cycle, m_lastRingCommittedCycle + 8u);
        for (uint64_t c = m_lastRingCommittedCycle + 1u; c <= endC && m_vfRingMask != 0u; ++c)
        {
            const uint32_t slotIdx = static_cast<uint32_t>(c & 7u);
            if ((m_vfRingMask & (1u << slotIdx)) == 0u)
                continue;
            PendingVfRingSlot &slot = m_vfRing[slotIdx];
            if (slot.readyCycle <= c)
            {
                if (slot.uReg != 0u)
                {
                    vuStoreDestVec(m_state.vf[slot.uReg], _mm_load_ps(slot.uVal), slot.uMask);
                    slot.uReg = 0u;
                    slot.uMask = 0u;
                }
                if (slot.lReg != 0u)
                {
                    vuStoreDestVec(m_state.vf[slot.lReg], _mm_load_ps(slot.lVal), slot.lMask);
                    slot.lReg = 0u;
                    slot.lMask = 0u;
                }
                m_vfRingMask &= static_cast<uint8_t>(~(1u << slotIdx));
            }
        }
    }
    m_lastRingCommittedCycle = m_cycle;

    if (m_vfActiveMask != 0u)
    {
        uint32_t m = m_vfActiveMask;
        while (m != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
            m &= m - 1u;
            PendingVfWrite &write = m_vfWritePipeline[idx];
            if (write.readyCycle > m_cycle)
                continue;
            const uint8_t reg = write.reg;
            const uint8_t lm = write.laneMask;
            const uint64_t seq = write.sequence;
            if ((lm & 0x8u) && m_vfLatestWrite[reg][0] == seq) m_state.vf[reg][0] = write.value[0];
            if ((lm & 0x4u) && m_vfLatestWrite[reg][1] == seq) m_state.vf[reg][1] = write.value[1];
            if ((lm & 0x2u) && m_vfLatestWrite[reg][2] == seq) m_state.vf[reg][2] = write.value[2];
            if ((lm & 0x1u) && m_vfLatestWrite[reg][3] == seq) m_state.vf[reg][3] = write.value[3];
            write.valid = false;
            m_vfActiveMask &= ~(1u << idx);
        }
    }

    if (m_viActiveMask != 0u)
    {
        uint32_t m = m_viActiveMask;
        while (m != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
            m &= m - 1u;
            PendingViWrite &write = m_viWritePipeline[idx];
            if (write.readyCycle > m_cycle)
                continue;
            if (m_viLatestWrite[write.reg] == write.sequence)
                m_state.vi[write.reg] = static_cast<int16_t>(write.value);
            write.valid = false;
            m_viActiveMask &= ~(1u << idx);
        }
    }

    if (m_pendingAccLanes != 0u && m_cycle >= m_pendingAccReadyCycle)
    {
        vuStoreDestVec(m_state.acc, _mm_load_ps(m_pendingAccVal), m_pendingAccLanes);
        m_pendingAccLanes = 0u;
    }

    if (m_accActiveMask != 0u)
    {
        uint32_t m = m_accActiveMask;
        while (m != 0u)
        {
            const uint32_t idx = static_cast<uint32_t>(std::countr_zero(m));
            m &= m - 1u;
            PendingAccWrite &write = m_accWritePipeline[idx];
            if (write.readyCycle > m_cycle)
                continue;
            const uint8_t lm = write.laneMask;
            const uint64_t seq = write.sequence;
            if ((lm & 0x8u) && m_accLatestWrite[0] == seq) m_state.acc[0] = write.value[0];
            if ((lm & 0x4u) && m_accLatestWrite[1] == seq) m_state.acc[1] = write.value[1];
            if ((lm & 0x2u) && m_accLatestWrite[2] == seq) m_state.acc[2] = write.value[2];
            if ((lm & 0x1u) && m_accLatestWrite[3] == seq) m_state.acc[3] = write.value[3];
            write.valid = false;
            m_accActiveMask &= ~(1u << idx);
        }
    }

    if (m_fastExecCache)
    {
        uint64_t nextSlow = ~0ull;
        if (((m_efuActiveMask | m_storeActiveMask | m_vfActiveMask | m_viActiveMask | m_accActiveMask) != 0u) || m_fdiv.valid)
        {
            if (m_fdiv.valid && m_fdiv.readyCycle < nextSlow)
                nextSlow = m_fdiv.readyCycle;
            for (uint32_t m = m_efuActiveMask; m != 0u; m &= m - 1u)
            {
                const uint64_t c = m_efu[std::countr_zero(m)].readyCycle;
                if (c < nextSlow) nextSlow = c;
            }
            for (uint32_t m = m_storeActiveMask; m != 0u; m &= m - 1u)
            {
                const uint64_t c = m_storePipeline[std::countr_zero(m)].readyCycle;
                if (c < nextSlow) nextSlow = c;
            }
            for (uint32_t m = m_vfActiveMask; m != 0u; m &= m - 1u)
            {
                const uint64_t c = m_vfWritePipeline[std::countr_zero(m)].readyCycle;
                if (c < nextSlow) nextSlow = c;
            }
            for (uint32_t m = m_viActiveMask; m != 0u; m &= m - 1u)
            {
                const uint64_t c = m_viWritePipeline[std::countr_zero(m)].readyCycle;
                if (c < nextSlow) nextSlow = c;
            }
            for (uint32_t m = m_accActiveMask; m != 0u; m &= m - 1u)
            {
                const uint64_t c = m_accWritePipeline[std::countr_zero(m)].readyCycle;
                if (c < nextSlow) nextSlow = c;
            }
        }
        m_fastExecCache->nextSlowCommitCycle = nextSlow;
    }
}

void VU1Interpreter::progressXgkick()
{
    if (!m_xgkick.active || !m_activeVuData || m_activeVuDataSize == 0u)
        return;

    ++m_xgkick.cycleCredit;
    const uint32_t dataSize = m_activeVuDataSize;
    const uint32_t dataMask = ((dataSize & (dataSize - 1u)) == 0u) ? (dataSize - 1u) : 0u;
    while (m_xgkick.active && m_xgkick.cycleCredit >= 2u)
    {
        if (m_xgkick.currentTagEnd > m_xgkick.copiedBytes)
        {
            const uint32_t availQwords = m_xgkick.cycleCredit >> 1u;
            const uint32_t remQwords = (m_xgkick.currentTagEnd - m_xgkick.copiedBytes) >> 4u;
            const uint32_t copyQwords = (availQwords < remQwords) ? availQwords : remQwords;
            if (copyQwords > 0u)
            {
                const uint32_t copyBytes = copyQwords * 16u;
                const uint32_t qwordOffset = m_xgkick.copiedBytes;
                if (qwordOffset > XgkickPipeline::kBufferSize - copyBytes)
                {
                    reportReservedInstruction(false, 0xFFFFFFFBu);
                    m_xgkick.active = false;
                    return;
                }
                const uint32_t srcBase = dataMask ? ((m_xgkick.sourceAddress + qwordOffset) & dataMask)
                                                  : ((m_xgkick.sourceAddress + qwordOffset) % dataSize);
                uint32_t dstOff = qwordOffset;
                uint32_t srcOff = srcBase;
                uint32_t left = copyBytes;
                while (left > 0u)
                {
                    const uint32_t chunk = (srcOff + left <= dataSize) ? left : (dataSize - srcOff);
                    std::memcpy(m_xgkick.packet.data() + dstOff, m_activeVuData + srcOff, chunk);
                    dstOff += chunk;
                    left -= chunk;
                    srcOff = 0u;
                }
                m_xgkick.copiedBytes += copyBytes;
                m_xgkick.cycleCredit -= copyQwords * 2u;
                if (m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
                {
                    if (m_xgkick.currentTagEop)
                        finishXgkick();
                    else
                    {
                        // The next transferred qword is another GIFtag.
                        m_xgkick.currentTagEnd = 0u;
                        m_xgkick.currentTagEop = false;
                    }
                }
                continue;
            }
        }

        m_xgkick.cycleCredit -= 2u;
        if (m_xgkick.copiedBytes > XgkickPipeline::kBufferSize - 16u)
        {
            reportReservedInstruction(false, 0xFFFFFFFBu);
            m_xgkick.active = false;
            return;
        }

        const uint32_t qwordOffset = m_xgkick.copiedBytes;
        const uint32_t srcBase = dataMask ? ((m_xgkick.sourceAddress + qwordOffset) & dataMask)
                                          : ((m_xgkick.sourceAddress + qwordOffset) % dataSize);
        if (srcBase + 16u <= dataSize)
        {
            std::memcpy(m_xgkick.packet.data() + qwordOffset, m_activeVuData + srcBase, 16u);
        }
        else
        {
            for (uint32_t i = 0; i < 16u; ++i)
            {
                const uint32_t source = dataMask ? ((srcBase + i) & dataMask) : ((srcBase + i) % dataSize);
                m_xgkick.packet[qwordOffset + i] = m_activeVuData[source];
            }
        }
        m_xgkick.copiedBytes += 16u;

        if (m_xgkick.currentTagEnd == 0u)
        {
            uint64_t tagLo = 0;
            std::memcpy(&tagLo, m_xgkick.packet.data() + qwordOffset, sizeof(tagLo));
            const uint32_t nloop = static_cast<uint32_t>(tagLo & 0x7FFFu);
            const uint32_t format = static_cast<uint32_t>((tagLo >> 58) & 0x3u);
            uint32_t nreg = static_cast<uint32_t>((tagLo >> 60) & 0xFu);
            if (nreg == 0u)
                nreg = 16u;

            uint64_t tagBytes = 16u;
            if (format == 0u)
                tagBytes += static_cast<uint64_t>(nloop) * nreg * 16u;
            else if (format == 1u)
                tagBytes += ((static_cast<uint64_t>(nloop) * nreg + 1u) & ~1ull) * 8u;
            else if (format == 2u || format == 3u) // FLG=3 ("disabled" in the GS manual) behaves exactly like IMAGE: NLOOP qwords of image data.
                tagBytes += static_cast<uint64_t>(nloop) * 16u;
            else
            {
                reportReservedInstruction(false, 0xFFFFFFF8u);
                m_xgkick.active = false;
                return;
            }

            if (tagBytes > XgkickPipeline::kBufferSize - qwordOffset)
            {
                reportReservedInstruction(false, 0xFFFFFFFBu);
                m_xgkick.active = false;
                return;
            }
            m_xgkick.currentTagEnd = qwordOffset + static_cast<uint32_t>(tagBytes);
            m_xgkick.currentTagEop = ((tagLo >> 15) & 1u) != 0u;
            if (m_xgkick.currentTagEop)
                m_xgkick.totalBytes = m_xgkick.currentTagEnd;
        }

        if (m_xgkick.copiedBytes >= m_xgkick.currentTagEnd)
        {
            if (m_xgkick.currentTagEop)
                finishXgkick();
            else
            {
                // The next transferred qword is another GIFtag.
                m_xgkick.currentTagEnd = 0u;
                m_xgkick.currentTagEop = false;
            }
        }
    }
}

void VU1Interpreter::finishXgkick()
{
    if (!m_xgkick.active)
        return;

    if (m_activeMemory)
        m_activeMemory->submitGifPacket(GifPathId::Path1, m_xgkick.packet.data(), m_xgkick.totalBytes);
    else if (m_activeGs)
        m_activeGs->processGIFPacket(m_xgkick.packet.data(), m_xgkick.totalBytes);
    m_xgkick.active = false;
}

void VU1Interpreter::startXgkick(uint32_t qwordAddress)
{
    if (m_unit != Unit::VU1 || !m_activeVuData || m_activeVuDataSize < 16u)
        return;

    const uint32_t sourceAddress = ((m_activeVuDataSize & (m_activeVuDataSize - 1u)) == 0u)
                                       ? ((qwordAddress * 16u) & (m_activeVuDataSize - 1u))
                                       : ((qwordAddress * 16u) % m_activeVuDataSize);
    m_xgkick.sourceAddress = 0u;
    m_xgkick.totalBytes = 0u;
    m_xgkick.copiedBytes = 0u;
    m_xgkick.currentTagEnd = 0u;
    m_xgkick.cycleCredit = 0u;
    m_xgkick.issueCycle = 0u;
    m_xgkick.active = false;
    m_xgkick.currentTagEop = false;
    m_xgkick.active = true;
    m_xgkick.sourceAddress = sourceAddress;
    m_xgkick.cycleCredit = 1u; // XGKICK's issue cycle counts toward PATH1.
    m_xgkick.issueCycle = m_cycle;
}

void VU1Interpreter::advanceOneCycle()
{
    ++m_cycle;
    m_state.cycles = m_cycle;
    // LSU commits become visible at the cycle boundary before PATH1 consumes
    // its next qword from VU memory.
    if (((m_flagActiveMask | m_efuActiveMask | m_storeActiveMask | m_vfActiveMask | m_viActiveMask | m_accActiveMask | m_vfRingMask | m_pendingAccLanes) != 0u) || m_fdiv.valid)
        commitReadyPipelines();
    else
        m_lastRingCommittedCycle = m_cycle;
    if (m_xgkick.active)
        progressXgkick();
}

void VU1Interpreter::advanceTo(uint64_t targetCycle)
{
    if (targetCycle <= m_cycle)
        return;
    const bool mixedVfOrAcc = (m_vfRingMask != 0u && m_vfActiveMask != 0u) || (m_pendingAccLanes != 0u && m_accActiveMask != 0u);
    if (!m_xgkick.active)
    {
        if (mixedVfOrAcc)
        {
            while (m_cycle < targetCycle)
                advanceOneCycle();
            return;
        }
        m_cycle = targetCycle;
        m_state.cycles = m_cycle;
        commitReadyPipelines();
        return;
    }
    if (m_storeActiveMask == 0u && !mixedVfOrAcc)
    {
        const uint64_t delta = targetCycle - m_cycle;
        m_cycle = targetCycle;
        m_state.cycles = m_cycle;
        commitReadyPipelines();
        if (delta > 1u)
            m_xgkick.cycleCredit += static_cast<uint32_t>(delta - 1u);
        progressXgkick();
        return;
    }
    while (m_cycle < targetCycle)
        advanceOneCycle();
}

bool VU1Interpreter::pipelinesPending() const
{
    return m_fdiv.valid || m_xgkick.active ||
           ((m_flagActiveMask | m_efuActiveMask | m_storeActiveMask |
             m_vfActiveMask | m_viActiveMask | m_accActiveMask |
             m_vfRingMask | m_pendingAccLanes) != 0u);
}

void VU1Interpreter::flushPipelines()
{
    while (m_fdiv.valid || ((m_flagActiveMask | m_efuActiveMask | m_storeActiveMask |
                             m_vfActiveMask | m_viActiveMask | m_accActiveMask |
                             m_vfRingMask | m_pendingAccLanes) != 0u))
    {
        advanceOneCycle();
    }
    // Once all register/store pipelines have committed, no VU1 instruction can modify vuData;
    // drain any remaining XGKICK directly in chunks without per-cycle commitReadyPipelines() spins.
    while (m_xgkick.active && m_activeVuData && m_activeVuDataSize > 0u)
    {
        uint32_t cycles = 2u;
        if (m_xgkick.currentTagEnd > m_xgkick.copiedBytes)
        {
            const uint32_t remQwords = (m_xgkick.currentTagEnd - m_xgkick.copiedBytes) >> 4u;
            if (remQwords > 0u)
                cycles = remQwords * 2u;
        }
        m_xgkick.cycleCredit = cycles;
        m_cycle += cycles;
        m_state.cycles = m_cycle;
        progressXgkick();
    }
}

uint64_t VU1Interpreter::calculatePairReadyCycle(const DecodedInstructionPair &decoded) const
{
    uint64_t ready = m_cycle;
    const bool checkVf = m_cycle < m_maxVfReadyCycle;
    const bool checkVi = m_cycle < m_maxViReadyCycle;
    const bool checkAcc = m_cycle < m_maxAccReadyCycle;
    if (checkVf || checkVi || checkAcc)
    {
        const InstructionUsage *usages[2] = {
            &decoded.upperUsage,
            &decoded.lowerUsage};
        for (const InstructionUsage *usage : usages)
        {
            if (checkVf)
            {
                for (uint32_t index = 0; index < usage->vfReadCount; ++index)
                {
                    const VfAccess &access = usage->vfRead[index];
                    const uint8_t lanes = access.lanes;
                    const uint64_t *vfR = m_vfReady[access.reg].data();
                    if (lanes == 0xFu)
                    {
                        const uint64_t m01 = vfR[0] > vfR[1] ? vfR[0] : vfR[1];
                        const uint64_t m23 = vfR[2] > vfR[3] ? vfR[2] : vfR[3];
                        const uint64_t mAll = m01 > m23 ? m01 : m23;
                        if (mAll > ready) ready = mAll;
                    }
                    else
                    {
                        if ((lanes & 0x8u) && vfR[0] > ready) ready = vfR[0];
                        if ((lanes & 0x4u) && vfR[1] > ready) ready = vfR[1];
                        if ((lanes & 0x2u) && vfR[2] > ready) ready = vfR[2];
                        if ((lanes & 0x1u) && vfR[3] > ready) ready = vfR[3];
                    }
                }
            }
            if (checkVi && usage->viRead != 0u)
            {
                uint32_t viMask = usage->viRead & 0xFFFEu;
                while (viMask != 0u)
                {
                    const uint32_t reg = static_cast<uint32_t>(std::countr_zero(viMask));
                    viMask &= viMask - 1u;
                    if (m_viReady[reg] > ready)
                        ready = m_viReady[reg];
                }
            }
            if (checkAcc && usage->accRead != 0u)
            {
                const uint8_t lanes = usage->accRead;
                if ((lanes & 0x8u) && m_accReady[0] > ready) ready = m_accReady[0];
                if ((lanes & 0x4u) && m_accReady[1] > ready) ready = m_accReady[1];
                if ((lanes & 0x2u) && m_accReady[2] > ready) ready = m_accReady[2];
                if ((lanes & 0x1u) && m_accReady[3] > ready) ready = m_accReady[3];
            }
        }
    }

    if (decoded.lowerUsage.pipeline == PipelineFdiv && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.pipeline == PipelineEfu)
        ready = std::max(ready, m_efuResourceReady);
    if (decoded.lowerUsage.waitQ && m_fdiv.valid)
        ready = std::max(ready, m_fdiv.readyCycle);
    if (decoded.lowerUsage.waitP)
    {
        for (const ScalarPipelineEntry &entry : m_efu)
            if (entry.valid)
                ready = std::max(ready, entry.readyCycle);
    }
    if (decoded.lowerUsage.pipeline == PipelineXgkick && m_xgkick.active)
        ready = std::max(ready, m_cycle + 1u);
    return ready;
}

void VU1Interpreter::markPairWrites(const DecodedInstructionPair &decoded)
{
    const VfAccess lowerWrite = decoded.lowerUsage.vfWrite;
    if (lowerWrite.reg != 0u &&
        decoded.suppressedLowerVf != lowerWrite.reg)
    {
        const uint32_t latency = decoded.lowerUsage.vfLatency != 0u
                                     ? decoded.lowerUsage.vfLatency
                                     : decoded.lowerUsage.latency;
        const uint64_t readyCycle = m_cycle + latency;
        if (readyCycle > m_maxVfReadyCycle)
            m_maxVfReadyCycle = readyCycle;
        uint64_t *vfR = m_vfReady[lowerWrite.reg].data();
        if (lowerWrite.lanes == 0xFu)
        {
            vfR[0] = vfR[1] = vfR[2] = vfR[3] = readyCycle;
        }
        else
        {
            if (lowerWrite.lanes & 0x8u) vfR[0] = readyCycle;
            if (lowerWrite.lanes & 0x4u) vfR[1] = readyCycle;
            if (lowerWrite.lanes & 0x2u) vfR[2] = readyCycle;
            if (lowerWrite.lanes & 0x1u) vfR[3] = readyCycle;
        }
    }

    const VfAccess upperWrite = decoded.upperUsage.vfWrite;
    if (upperWrite.reg != 0u)
    {
        const uint32_t latency = decoded.upperUsage.vfLatency != 0u
                                     ? decoded.upperUsage.vfLatency
                                     : decoded.upperUsage.latency;
        const uint64_t readyCycle = m_cycle + latency;
        if (readyCycle > m_maxVfReadyCycle)
            m_maxVfReadyCycle = readyCycle;
        uint64_t *vfR = m_vfReady[upperWrite.reg].data();
        if (upperWrite.lanes == 0xFu)
        {
            vfR[0] = vfR[1] = vfR[2] = vfR[3] = readyCycle;
        }
        else
        {
            if (upperWrite.lanes & 0x8u) vfR[0] = readyCycle;
            if (upperWrite.lanes & 0x4u) vfR[1] = readyCycle;
            if (upperWrite.lanes & 0x2u) vfR[2] = readyCycle;
            if (upperWrite.lanes & 0x1u) vfR[3] = readyCycle;
        }
    }

    if (decoded.lowerUsage.viWrite != 0u)
    {
        const uint32_t viLat = decoded.lowerUsage.viLatency != 0u ? decoded.lowerUsage.viLatency : decoded.lowerUsage.latency;
        const uint64_t readyCycle = m_cycle + viLat;
        if (readyCycle > m_maxViReadyCycle)
            m_maxViReadyCycle = readyCycle;
        uint32_t viMask = decoded.lowerUsage.viWrite & 0xFFFEu;
        while (viMask != 0u)
        {
            const uint32_t reg = static_cast<uint32_t>(std::countr_zero(viMask));
            viMask &= viMask - 1u;
            m_viReady[reg] = readyCycle;
        }
    }
    if (decoded.upperUsage.accWrite != 0u)
    {
        const uint64_t readyCycle = m_cycle + kAccForwardLatency;
        if (readyCycle > m_maxAccReadyCycle)
            m_maxAccReadyCycle = readyCycle;
        if (decoded.upperUsage.accWrite == 0xFu)
        {
            m_accReady[0] = m_accReady[1] = m_accReady[2] = m_accReady[3] = readyCycle;
        }
        else
        {
            if (decoded.upperUsage.accWrite & 0x8u) m_accReady[0] = readyCycle;
            if (decoded.upperUsage.accWrite & 0x4u) m_accReady[1] = readyCycle;
            if (decoded.upperUsage.accWrite & 0x2u) m_accReady[2] = readyCycle;
            if (decoded.upperUsage.accWrite & 0x1u) m_accReady[3] = readyCycle;
        }
    }
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeUpperUsage(uint32_t upper) const
{
    InstructionUsage usage;
    usage.pipeline = PipelineFmac;
    usage.latency = kFmacLatency;

    const uint8_t op = static_cast<uint8_t>(upper & 0x3Fu);
    const uint8_t dest = DEST(upper);
    const uint8_t fs = FS(upper);
    const uint8_t ft = FT(upper);
    const uint8_t fd = FD(upper);

    if (op <= 0x2Fu)
    {
        addVfRead(usage, fs, dest);
        addVfWrite(usage, fd, dest);
        if (op <= 0x1Bu)
            addVfRead(usage, ft, laneForComponent(op & 3u));
        else if (op >= 0x28u)
            addVfRead(usage, ft, op == 0x2Eu ? 0xEu : dest);
        if (op == 0x08u || op == 0x09u || op == 0x0Au || op == 0x0Bu ||
            op == 0x0Cu || op == 0x0Du || op == 0x0Eu || op == 0x0Fu ||
            op == 0x21u || op == 0x23u || op == 0x25u || op == 0x27u ||
            op == 0x29u || op == 0x2Du || op == 0x2Eu)
        {
            usage.accRead = dest;
        }
        return usage;
    }

    if (op >= 0x3Cu)
    {
        const uint8_t special = static_cast<uint8_t>((upper & 3u) | ((upper >> 4) & 0x7Cu));
        const bool writesAcc =
            special <= 0x0Fu ||
            (special >= 0x18u && special <= 0x1Cu) ||
            special == 0x1Eu ||
            (special >= 0x20u && special <= 0x2Au) ||
            (special >= 0x2Cu && special <= 0x2Eu);
        if (writesAcc)
        {
            addVfRead(usage, fs, dest);
            if (special <= 0x1Bu)
                addVfRead(usage, ft, laneForComponent(special & 3u));
            else if ((special >= 0x28u && special <= 0x2Eu))
                addVfRead(usage, ft, special == 0x2Eu ? 0xEu : dest);
            usage.accWrite = dest;
            if ((special >= 0x08u && special <= 0x0Fu) ||
                special == 0x21u || special == 0x23u || special == 0x25u ||
                special == 0x27u || special == 0x29u || special == 0x2Du)
            {
                usage.accRead = dest;
            }
        }
        else if (special >= 0x10u && special <= 0x17u)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Du)
        {
            addVfRead(usage, fs, dest);
            addVfWrite(usage, ft, dest);
        }
        else if (special == 0x1Fu)
        {
            addVfRead(usage, fs, 0xEu);
            addVfRead(usage, ft, 0x1u);
            usage.writesClip = true;
        }
        else if (special != 0x2Fu && special != 0x30u)
        {
            usage.reserved = true;
        }
        return usage;
    }

    usage.reserved = true;
    return usage;
}

VU1Interpreter::InstructionUsage VU1Interpreter::decodeLowerUsage(uint32_t lower) const
{
    InstructionUsage usage;
    if (lower == 0u || lower == 0x8000033Cu)
        return usage;

    const uint8_t opHi = static_cast<uint8_t>((lower >> 25) & 0x7Fu);
    const uint8_t vfT = FT(lower);
    const uint8_t vfS = FS(lower);
    const uint8_t viT = VIT(lower);
    const uint8_t viS = VIS(lower);
    const uint8_t viD = VID(lower);
    const uint8_t dest = DEST(lower);
    auto readVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viRead |= static_cast<uint16_t>(1u << reg);
    };
    auto writeVi = [&](uint8_t reg)
    {
        if (reg != 0u)
            usage.viWrite |= static_cast<uint16_t>(1u << reg);
    };

    switch (opHi)
    {
    case 0x00:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        return usage;
    case 0x01:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viT);
        addVfRead(usage, vfS, dest);
        return usage;
    case 0x04:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x05:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x08:
    case 0x09:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x10:
    case 0x12:
    case 0x13:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(1u);
        return usage;
    case 0x11:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        usage.writesClip = true;
        return usage;
    case 0x14:
    case 0x16:
    case 0x17:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x15:
        usage.pipeline = PipelineFmac;
        usage.latency = kFmacLatency;
        return usage;
    case 0x18:
    case 0x1A:
    case 0x1B:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x1C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.readsClip = true;
        writeVi(viT);
        return usage;
    case 0x20:
        usage.pipeline = PipelineBranch;
        return usage;
    case 0x21:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        writeVi(viT);
        return usage;
    case 0x24:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x25:
        usage.pipeline = PipelineBranch;
        usage.latency = 1u;
        readVi(viS);
        writeVi(viT);
        return usage;
    case 0x28:
    case 0x29:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        readVi(viT);
        return usage;
    case 0x2C:
    case 0x2D:
    case 0x2E:
    case 0x2F:
        usage.pipeline = PipelineBranch;
        readVi(viS);
        return usage;
    case 0x40:
        break;
    default:
        usage.reserved = true;
        return usage;
    }

    const uint8_t direct = static_cast<uint8_t>(lower & 0x3Fu);
    if (direct == 0x30u || direct == 0x31u || direct == 0x34u || direct == 0x35u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        readVi(viT);
        writeVi(viD);
        return usage;
    }
    if (direct == 0x32u)
    {
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viT);
        return usage;
    }
    if (direct < 0x3Cu)
    {
        usage.reserved = true;
        return usage;
    }

    const uint8_t special = static_cast<uint8_t>((lower & 3u) | ((lower >> 4) & 0x7Cu));
    switch (special)
    {
    case 0x30:
    case 0x31:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfRead(usage, vfS, special == 0x31u ? 0xFu : dest);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x34:
    case 0x36:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        usage.viLatency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viS);
        writeVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x35:
    case 0x37:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        readVi(viT);
        writeVi(viT);
        addVfRead(usage, vfS, dest);
        break;
    case 0x38:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x39:
        usage.pipeline = PipelineFdiv;
        usage.latency = 7u;
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3A:
        usage.pipeline = PipelineFdiv;
        usage.latency = 13u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        addVfRead(usage, vfT, laneForComponent((lower >> 23) & 3u));
        break;
    case 0x3B:
        usage.pipeline = PipelineFdiv;
        usage.waitQ = true;
        break;
    case 0x3C:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        usage.delaysNextBranchRead = true;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        writeVi(viT);
        break;
    case 0x3D:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        readVi(viS);
        addVfWrite(usage, vfT, dest);
        break;
    case 0x3E:
        usage.pipeline = PipelineLsu;
        usage.latency = 4u;
        readVi(viS);
        writeVi(viT);
        break;
    case 0x3F:
        usage.pipeline = PipelineLsu;
        usage.latency = 1u;
        readVi(viS);
        readVi(viT);
        break;
    case 0x40:
    case 0x41:
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x42:
    case 0x43:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x64:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineFmac;
        usage.latency = 4u;
        addVfWrite(usage, vfT, dest);
        break;
    case 0x68:
    case 0x69:
        usage.pipeline = PipelineIalu;
        usage.latency = 1u;
        writeVi(viT);
        break;
    case 0x6C:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineXgkick;
        usage.latency = 2u;
        readVi(viS);
        break;
    case 0x70:
    case 0x71:
    case 0x72:
    case 0x73:
    case 0x74:
    case 0x75:
    case 0x76:
    case 0x78:
    case 0x79:
    case 0x7A:
    case 0x7C:
    case 0x7D:
    case 0x7E:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        switch (special)
        {
        case 0x70:
            usage.latency = 11u;
            break;
        case 0x71:
        case 0x72:
        case 0x79:
            usage.latency = 18u;
            break;
        case 0x73:
            usage.latency = 24u;
            break;
        case 0x74:
        case 0x75:
        case 0x7D:
            usage.latency = 54u;
            break;
        case 0x76:
        case 0x78:
        case 0x7A:
            usage.latency = 12u;
            break;
        case 0x7C:
            usage.latency = 29u;
            break;
        case 0x7E:
            usage.latency = 44u;
            break;
        default:
            break;
        }
        if (special >= 0x70u && special <= 0x73u)
            addVfRead(usage, vfS, 0xEu);
        else if (special == 0x74u)
            addVfRead(usage, vfS, 0xCu);
        else if (special == 0x75u)
            addVfRead(usage, vfS, 0xAu);
        else if (special == 0x76u)
            addVfRead(usage, vfS, 0xFu);
        else
            addVfRead(usage, vfS, laneForComponent((lower >> 21) & 3u));
        break;
    case 0x7B:
        if (m_unit == Unit::VU0)
        {
            usage.reserved = true;
            break;
        }
        usage.pipeline = PipelineEfu;
        usage.waitP = true;
        break;
    default:
        usage.reserved = true;
        break;
    }
    return usage;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::decodeInstructionPair(const uint8_t *vuCode, uint32_t pc) const
{
    DecodedInstructionPair decoded;
    std::memcpy(&decoded.lower, vuCode + pc, sizeof(decoded.lower));
    std::memcpy(&decoded.upper, vuCode + pc + sizeof(decoded.lower), sizeof(decoded.upper));
    decoded.iBit = (decoded.upper & 0x80000000u) != 0u;
    decoded.eBit = (decoded.upper & 0x40000000u) != 0u;
    decoded.mBit = (decoded.upper & 0x20000000u) != 0u;
    decoded.dBit = (decoded.upper & 0x10000000u) != 0u;
    decoded.tBit = (decoded.upper & 0x08000000u) != 0u;
    decoded.upperUsage = decodeUpperUsage(decoded.upper);
    if (!decoded.iBit)
        decoded.lowerUsage = decodeLowerUsage(decoded.lower);

    const uint8_t upperWriteReg = decoded.upperUsage.vfWrite.reg;
    if (upperWriteReg != 0u && (vfReadLanes(decoded.lowerUsage, upperWriteReg) != 0u || decoded.lowerUsage.vfWrite.reg == upperWriteReg))
    {
        decoded.upperVfShadowReg = upperWriteReg;
        if (decoded.lowerUsage.vfWrite.reg == upperWriteReg)
            decoded.suppressedLowerVf = upperWriteReg;
    }
    for (uint32_t reg = 1; reg < 16u; ++reg)
    {
        if ((decoded.lowerUsage.viWrite & (1u << reg)) != 0u)
        {
            decoded.writtenVi = static_cast<uint8_t>(reg);
            break;
        }
    }
    return decoded;
}

void VU1Interpreter::rebuildDecodedCodeCache(const uint8_t *vuCode, uint32_t codeSize,
                                             const PS2Memory *memory, uint64_t generation)
{
    const uint32_t pairCount = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
    VuFastExecCache &fastCache = ensureFastExecCache();
    const uint32_t pcMask = microAddressMask();
    bool readsMacStatus = (m_unit == Unit::VU0);

    auto fillFastVuPair = [pcMask](uint32_t pairIdx,
                                   const DecodedInstructionPair &decoded,
                                   FastVuPair &fp,
                                   uint8_t &fastFlagsOut)
    {
        fp = {};
        fp.upper = decoded.upper;
        fp.lower = decoded.lower;
        fp.upperVfShadowReg = decoded.upperVfShadowReg;
        fp.suppressedLowerVf = decoded.suppressedLowerVf;
        fp.writtenVi = decoded.writtenVi;
        fp.dBit = decoded.dBit ? 1u : 0u;
        fp.tBit = decoded.tBit ? 1u : 0u;

        uint16_t ctrl = kCtrlFlagAnyLive;
        if (decoded.eBit) ctrl |= kCtrlEBit;
        if (decoded.dBit || decoded.tBit) ctrl |= kCtrlHalt;
        if (!decoded.iBit && decoded.lowerUsage.pipeline == PipelineBranch)
            ctrl |= kCtrlIsBranch;
        if (decoded.writtenVi != 0u && decoded.lowerUsage.delaysNextBranchRead)
            ctrl |= kCtrlDelaysBranch;
        if (decoded.lowerUsage.pipeline == PipelineEfu || decoded.lowerUsage.waitP)
            ctrl |= kCtrlSpecialHazard;
        if (decoded.upperUsage.reserved || decoded.lowerUsage.reserved)
            ctrl |= kCtrlReserved;

        const uint32_t u = decoded.upper;
        const uint8_t uOp = static_cast<uint8_t>(u & 0x3Fu);
        fp.uDest = DEST(u);
        fp.uFt = FT(u);
        fp.uFs = FS(u);
        const uint8_t uFd = FD(u);
        fp.uBc = static_cast<uint8_t>(u & 3u);
        fp.uDst = 0u;

        uint8_t uKind = U_RESERVED;
        if (uOp <= 0x2Fu)
        {
            fp.uDst = uFd;
            if (uOp <= 0x03u) uKind = U_ADDBC;
            else if (uOp <= 0x07u) uKind = U_SUBBC;
            else if (uOp <= 0x0Bu) uKind = U_MADDBC;
            else if (uOp <= 0x0Fu) uKind = U_MSUBBC;
            else if (uOp <= 0x13u) uKind = U_MAXBC;
            else if (uOp <= 0x17u) uKind = U_MINIBC;
            else if (uOp <= 0x1Bu) uKind = U_MULBC;
            else
            {
                static constexpr uint8_t kPrimaryMap[20] = {
                    U_MULQ, U_MAXI, U_MULI, U_MINII,
                    U_ADDQ, U_MADDQ, U_ADDI, U_MADDI,
                    U_SUBQ, U_MSUBQ, U_SUBI, U_MSUBI,
                    U_ADD, U_MADD, U_MUL, U_MAX,
                    U_SUB, U_MSUB, U_OPMSUB, U_MINI};
                uKind = kPrimaryMap[uOp - 0x1Cu];
            }
        }
        else if (uOp >= 0x3Cu)
        {
            const uint8_t uSop = static_cast<uint8_t>((u & 3u) | ((u >> 4) & 0x7Cu));
            if (uSop <= 0x03u) uKind = U_ADDABC;
            else if (uSop <= 0x07u) uKind = U_SUBABC;
            else if (uSop <= 0x0Bu) uKind = U_MADDABC;
            else if (uSop <= 0x0Fu) uKind = U_MSUBABC;
            else if (uSop <= 0x13u) { uKind = U_ITOF; fp.uDst = fp.uFt; }
            else if (uSop <= 0x17u) { uKind = U_FTOI; fp.uDst = fp.uFt; }
            else if (uSop <= 0x1Bu) uKind = U_MULABC;
            else if (uSop == 0x1Cu) uKind = U_MULAQ;
            else if (uSop == 0x1Du) { uKind = U_ABS; fp.uDst = fp.uFt; }
            else if (uSop == 0x1Eu) uKind = U_MULAI;
            else if (uSop == 0x1Fu) uKind = U_CLIP;
            else if (uSop == 0x20u) uKind = U_ADDAQ;
            else if (uSop == 0x21u) uKind = U_MADDAQ;
            else if (uSop == 0x22u) uKind = U_ADDAI;
            else if (uSop == 0x23u) uKind = U_MADDAI;
            else if (uSop == 0x24u) uKind = U_SUBAQ;
            else if (uSop == 0x25u) uKind = U_MSUBAQ;
            else if (uSop == 0x26u) uKind = U_SUBAI;
            else if (uSop == 0x27u) uKind = U_MSUBAI;
            else if (uSop == 0x28u) uKind = U_ADDA;
            else if (uSop == 0x29u) uKind = U_MADDA;
            else if (uSop == 0x2Au) uKind = U_MULA;
            else if (uSop == 0x2Cu) uKind = U_SUBA;
            else if (uSop == 0x2Du) uKind = U_MSUBA;
            else if (uSop == 0x2Eu) uKind = U_OPMULA;
            else if (uSop == 0x2Fu || uSop == 0x30u) uKind = U_NOP;
        }
        fp.uKind = uKind;

        uint8_t flags = 0u;
        if (uKind == U_NOP)
            flags |= 0x01u;

        fp.uWriteReg = decoded.upperUsage.vfWrite.reg;
        fp.uWriteLanes = decoded.upperUsage.vfWrite.lanes;
        fp.uAccWrite = decoded.upperUsage.accWrite;
        fp.uAccRead = decoded.upperUsage.accRead;
        if (uKind == U_NOP || (uKind != U_CLIP && uKind != U_RESERVED && fp.uAccWrite == 0u && (fp.uDst == 0u || fp.uDest == 0u)))
            ctrl |= kCtrlUpperNoEffectNoFlags;

        const uint32_t l = decoded.lower;
        fp.lVfT = FT(l);
        fp.lVfS = FS(l);
        fp.lViT = VIT(l);
        fp.lViS = VIS(l);
        fp.lViD = VID(l);
        fp.lDest = static_cast<uint8_t>((l >> 21) & 0xFu);
        const uint32_t pc = pairIdx * 8u;

        if (decoded.iBit)
        {
            fp.lKind = L_LOI;
            float raw = 0.0f;
            std::memcpy(&raw, &l, sizeof(raw));
            fp.loiImm = vuFastNorm1(raw);
        }
        else if (l == 0u || l == 0x8000033Cu)
        {
            fp.lKind = L_NOP;
            if (l == 0x8000033Cu)
                flags |= 0x02u;
        }
        else
        {
            const uint8_t opHi = static_cast<uint8_t>((l >> 25) & 0x7Fu);
            const auto branchTgt = [pc, pcMask](int32_t imm11) -> uint32_t
            {
                return static_cast<uint32_t>(static_cast<int32_t>(pc) + 8 + imm11 * 8) & pcMask;
            };
            const auto firstComp = [](uint8_t d) -> uint8_t
            {
                if (d & 0x8u) return 0u;
                if (d & 0x4u) return 1u;
                if (d & 0x2u) return 2u;
                return 3u;
            };

            uint8_t lKind = L_COLD;
            switch (opHi)
            {
            case 0x00: lKind = L_LQ; fp.imm = IMM11(l); break;
            case 0x01: lKind = L_SQ; fp.imm = IMM11(l); break;
            case 0x04: lKind = L_ILW; fp.imm = IMM11(l); fp.lComp = firstComp(fp.lDest); break;
            case 0x05: lKind = L_ISW; fp.imm = IMM11(l); break;
            case 0x08: lKind = L_IADDIU; fp.imm = static_cast<int32_t>(static_cast<int16_t>((l & 0x7FFu) | ((l >> 10) & 0x7800u))); break;
            case 0x09: lKind = L_ISUBIU; fp.imm = static_cast<int32_t>(static_cast<int16_t>((l & 0x7FFu) | ((l >> 10) & 0x7800u))); break;
            case 0x10: lKind = L_FCEQ; fp.imm = static_cast<int32_t>(l & 0xFFFFFFu); break;
            case 0x11: lKind = L_FCSET; fp.imm = static_cast<int32_t>(l & 0xFFFFFFu); break;
            case 0x12: lKind = L_FCAND; fp.imm = static_cast<int32_t>(l & 0xFFFFFFu); break;
            case 0x13: lKind = L_FCOR; fp.imm = static_cast<int32_t>(l & 0xFFFFFFu); break;
            case 0x14: lKind = L_FSEQ; fp.imm = static_cast<int32_t>((((l >> 21) & 0x1u) << 11) | (l & 0x7FFu)); break;
            case 0x15: lKind = L_FSSET; fp.imm = static_cast<int32_t>((((l >> 21) & 0x1u) << 11) | (l & 0x7FFu)); break;
            case 0x16: lKind = L_FSAND; fp.imm = static_cast<int32_t>((((l >> 21) & 0x1u) << 11) | (l & 0x7FFu)); break;
            case 0x17: lKind = L_FSOR; fp.imm = static_cast<int32_t>((((l >> 21) & 0x1u) << 11) | (l & 0x7FFu)); break;
            case 0x18: lKind = L_FMEQ; break;
            case 0x1A: lKind = L_FMAND; break;
            case 0x1B: lKind = L_FMOR; break;
            case 0x1C: lKind = L_FCGET; break;
            case 0x20: lKind = L_B; fp.branchTarget = branchTgt(IMM11(l)); break;
            case 0x21: lKind = L_BAL; fp.branchTarget = branchTgt(IMM11(l)); break;
            case 0x24: lKind = L_JR; break;
            case 0x25: lKind = L_JALR; break;
            case 0x28: lKind = L_IBEQ; fp.branchTarget = branchTgt(IMM11(l)); break;
            case 0x29: lKind = L_IBNE; fp.branchTarget = branchTgt(IMM11(l)); break;
            case 0x2C: lKind = L_IBLTZ; fp.branchTarget = branchTgt(IMM11(l)); break;
            case 0x2D: lKind = L_IBGTZ; fp.branchTarget = branchTgt(IMM11(l)); break;
            case 0x2E: lKind = L_IBLEZ; fp.branchTarget = branchTgt(IMM11(l)); break;
            case 0x2F: lKind = L_IBGEZ; fp.branchTarget = branchTgt(IMM11(l)); break;
            case 0x40:
            {
                const uint8_t funct = static_cast<uint8_t>(l & 0x3Fu);
                if (funct == 0x30u) lKind = L_IADD;
                else if (funct == 0x31u) lKind = L_ISUB;
                else if (funct == 0x32u)
                {
                    lKind = L_IADDI;
                    fp.imm = static_cast<int16_t>((static_cast<int32_t>((l >> 6) & 0x1Fu) << 27) >> 27);
                }
                else if (funct == 0x34u) lKind = L_IAND;
                else if (funct == 0x35u) lKind = L_IOR;
                else if (funct >= 0x3Cu)
                {
                    const uint8_t funct2 = static_cast<uint8_t>((l & 3u) | ((l >> 4) & 0x7Cu));
                    switch (funct2)
                    {
                    case 0x30: lKind = L_MOVE; break;
                    case 0x31: lKind = L_MR32; break;
                    case 0x34: lKind = L_LQI; break;
                    case 0x35: lKind = L_SQI; break;
                    case 0x36: lKind = L_LQD; break;
                    case 0x37: lKind = L_SQD; break;
                    case 0x38: lKind = L_DIV; fp.lComp = static_cast<uint8_t>((l >> 21) & 3u); fp.lFtf = static_cast<uint8_t>((l >> 23) & 3u); break;
                    case 0x39: lKind = L_SQRT; fp.lFtf = static_cast<uint8_t>((l >> 23) & 3u); break;
                    case 0x3A: lKind = L_RSQRT; fp.lComp = static_cast<uint8_t>((l >> 21) & 3u); fp.lFtf = static_cast<uint8_t>((l >> 23) & 3u); break;
                    case 0x3B: lKind = L_WAITQ; break;
                    case 0x3C: lKind = L_MTIR; fp.lComp = static_cast<uint8_t>((l >> 21) & 3u); break;
                    case 0x3D: lKind = L_MFIR; break;
                    case 0x3E: lKind = L_ILWR; fp.lComp = firstComp(fp.lDest); break;
                    case 0x3F: lKind = L_ISWR; break;
                    case 0x40: lKind = L_RNEXT; break;
                    case 0x41: lKind = L_RGET; break;
                    case 0x42: lKind = L_RINIT; fp.lComp = static_cast<uint8_t>((l >> 21) & 3u); break;
                    case 0x43: lKind = L_RXOR; fp.lComp = static_cast<uint8_t>((l >> 21) & 3u); break;
                    case 0x64: lKind = L_MFP; break;
                    case 0x68: lKind = L_XTOP; break;
                    case 0x69: lKind = L_XITOP; break;
                    case 0x6C: lKind = L_XGKICK; break;
                    case 0x70: lKind = L_ESADD; break;
                    case 0x71: lKind = L_ERSADD; break;
                    case 0x72: lKind = L_ELENG; break;
                    case 0x73: lKind = L_ERLENG; break;
                    case 0x76: lKind = L_ESUM; break;
                    case 0x78: lKind = L_ESQRT; fp.lComp = static_cast<uint8_t>((l >> 21) & 3u); break;
                    case 0x79: lKind = L_ERSQRT; fp.lComp = static_cast<uint8_t>((l >> 21) & 3u); break;
                    case 0x7A: lKind = L_ERCPR; fp.lComp = static_cast<uint8_t>((l >> 21) & 3u); break;
                    case 0x7B: lKind = L_WAITP; break;
                    default: break;
                    }
                }
                break;
            }
            default:
                break;
            }
            fp.lKind = lKind;
        }

        uint8_t hFlags = 0u;
        if (decoded.lowerUsage.pipeline == PipelineFdiv || decoded.lowerUsage.waitQ)
            hFlags |= 0x01u;
        if (decoded.lowerUsage.pipeline == PipelineEfu && !decoded.lowerUsage.waitP)
            hFlags |= 0x02u;
        if (decoded.lowerUsage.waitP)
            hFlags |= 0x04u;
        if (decoded.lowerUsage.pipeline == PipelineXgkick)
            hFlags |= 0x08u;
        fp.hazardFlags = hFlags;

        if (decoded.lowerUsage.vfWrite.reg != 0u && decoded.suppressedLowerVf != decoded.lowerUsage.vfWrite.reg)
        {
            fp.lWriteReg = decoded.lowerUsage.vfWrite.reg;
            fp.lWriteLanes = decoded.lowerUsage.vfWrite.lanes;
            const uint32_t lat = decoded.lowerUsage.vfLatency != 0u ? decoded.lowerUsage.vfLatency : decoded.lowerUsage.latency;
            fp.lWriteLat = static_cast<uint8_t>(lat);
        }
        const uint32_t viLat = decoded.lowerUsage.viLatency != 0u ? decoded.lowerUsage.viLatency : decoded.lowerUsage.latency;
        fp.viLat = static_cast<uint8_t>(viLat);
        if (fp.writtenVi != 0u && viLat > 1u)
            ctrl |= kCtrlViLatGt1;

        uint8_t rc = 0u;
        auto pushVfRead = [&](uint8_t reg, uint8_t lanes)
        {
            if (lanes == 0u) return;
            for (uint8_t k = 0u; k < rc; ++k)
            {
                if (fp.vfReadReg[k] == reg)
                {
                    fp.vfReadLanes[k] |= lanes;
                    return;
                }
            }
            if (rc < 4u)
            {
                fp.vfReadReg[rc] = reg;
                fp.vfReadLanes[rc] = lanes;
                ++rc;
            }
        };
        for (uint32_t k = 0u; k < decoded.upperUsage.vfReadCount; ++k)
            pushVfRead(decoded.upperUsage.vfRead[k].reg, decoded.upperUsage.vfRead[k].lanes);
        for (uint32_t k = 0u; k < decoded.lowerUsage.vfReadCount; ++k)
            pushVfRead(decoded.lowerUsage.vfRead[k].reg, decoded.lowerUsage.vfRead[k].lanes);
        fp.vfReadCount = rc;
        uint32_t vfMask32 = 0u;
        for (uint32_t k = 0u; k < decoded.upperUsage.vfReadCount; ++k)
            if (decoded.upperUsage.vfRead[k].reg != 0u)
                vfMask32 |= (1u << decoded.upperUsage.vfRead[k].reg);
        for (uint32_t k = 0u; k < decoded.lowerUsage.vfReadCount; ++k)
            if (decoded.lowerUsage.vfRead[k].reg != 0u)
                vfMask32 |= (1u << decoded.lowerUsage.vfRead[k].reg);
        fp.vfReadRegMask32 = vfMask32;
        fp.viReadMask = static_cast<uint16_t>((decoded.upperUsage.viRead | decoded.lowerUsage.viRead) & 0xFFFEu);
        fp.ctrlFlags = ctrl;
        fastFlagsOut = flags;
    };

    for (uint32_t i = 0; i < pairCount; ++i)
    {
        const DecodedInstructionPair decoded = decodeInstructionPair(vuCode, i * 8u);
        m_decodedCodeCache[i] = decoded;
        uint8_t flags = 0u;
        fillFastVuPair(i, decoded, fastCache.fastPairs[i], flags);
        if (!decoded.iBit)
        {
            const uint8_t lop = static_cast<uint8_t>((decoded.lower >> 25) & 0x7Fu);
            if (lop >= 0x14u && lop <= 0x1Bu) // FSEQ, FSSET, FSAND, FSOR, FMEQ, FMAND, FMOR
                readsMacStatus = true;
        }
        fastCache.pairFastFlags[i] = flags;
    }
    auto upperWritesFmacFlags = [](const FastVuPair &fp) -> bool
    {
        if (fp.uDest == 0u)
            return false;
        switch (fp.uKind)
        {
        case U_NOP:
        case U_MAXBC:
        case U_MINIBC:
        case U_MAXI:
        case U_MINII:
        case U_MAX:
        case U_MINI:
        case U_ITOF:
        case U_FTOI:
        case U_ABS:
        case U_CLIP:
        case U_RESERVED:
            return false;
        default:
            return true;
        }
    };
    if (m_unit == Unit::VU1 && pairCount > 0u)
    {
        if (!readsMacStatus)
        {
            for (uint32_t i = 0; i < pairCount; ++i)
                fastCache.fastPairs[i].ctrlFlags &= static_cast<uint16_t>(~kCtrlFlagAnyLive);
        }
        else
        {
            bool anyEBit = false;
            bool progReadsMac = false;
            bool progReadsCur = false;
            bool progReadsSticky = false;
            for (uint32_t i = 0; i < pairCount; ++i)
            {
                FastVuPair &fp = fastCache.fastPairs[i];
                if (!upperWritesFmacFlags(fp))
                    fp.ctrlFlags &= static_cast<uint16_t>(~kCtrlFlagAnyLive);
                if (fp.ctrlFlags & kCtrlEBit)
                    anyEBit = true;
                switch (fp.lKind)
                {
                case L_FMEQ:
                case L_FMAND:
                case L_FMOR:
                    progReadsMac = true;
                    break;
                case L_FSEQ:
                    progReadsCur = true;
                    progReadsSticky = true;
                    break;
                case L_FSAND:
                    if ((fp.imm & 0x00Fu) != 0u) progReadsCur = true;
                    if ((fp.imm & 0x3C0u) != 0u) progReadsSticky = true;
                    break;
                case L_FSOR:
                    if ((fp.imm & 0x00Fu) != 0x00Fu) progReadsCur = true;
                    if ((fp.imm & 0x3C0u) != 0x3C0u) progReadsSticky = true;
                    break;
                case L_COLD:
                    progReadsMac = true;
                    progReadsCur = true;
                    progReadsSticky = true;
                    break;
                default:
                    break;
                }
            }
            if (anyEBit)
            {
                const bool pow2Pairs = (pairCount & (pairCount - 1u)) == 0u;
                auto wrapPair = [pairCount, pow2Pairs](uint32_t idx) -> uint32_t
                {
                    return pow2Pairs ? (idx & (pairCount - 1u)) : (idx % pairCount);
                };
                struct LiveTriple
                {
                    uint8_t mac;
                    uint8_t cur;
                    uint8_t stk;
                };
                std::array<LiveTriple, kMaxDecodedPairs> inLive{};
                auto stepPair = [&](uint32_t idx, const LiveTriple &after) -> LiveTriple
                {
                    const FastVuPair &fp = fastCache.fastPairs[idx];
                    const bool wFlags = upperWritesFmacFlags(fp);
                    bool rMac = false;
                    bool rCur = false;
                    bool rStk = false;
                    switch (fp.lKind)
                    {
                    case L_FMEQ:
                    case L_FMAND:
                    case L_FMOR:
                        rMac = true;
                        break;
                    case L_FSEQ:
                        rCur = true;
                        rStk = true;
                        break;
                    case L_FSAND:
                        rCur = (fp.imm & 0x00Fu) != 0u;
                        rStk = (fp.imm & 0x3C0u) != 0u;
                        break;
                    case L_FSOR:
                        rCur = (fp.imm & 0x00Fu) != 0x00Fu;
                        rStk = (fp.imm & 0x3C0u) != 0x3C0u;
                        break;
                    case L_COLD:
                        rMac = progReadsMac;
                        rCur = progReadsCur;
                        rStk = progReadsSticky;
                        break;
                    default:
                        break;
                    }
                    const bool kStk = (fp.lKind == L_FSSET);
                    auto adv = [](uint8_t m, bool r, bool k) -> uint8_t
                    {
                        const uint8_t surv = k ? static_cast<uint8_t>(m & 0x07u) : m;
                        uint8_t sh = static_cast<uint8_t>(((surv << 1) & 0x1Eu) | (surv & 0x10u));
                        if (r)
                            sh |= 0x01u;
                        return sh;
                    };
                    return {
                        adv(after.mac, rMac, wFlags),
                        adv(after.cur, rCur, wFlags),
                        adv(after.stk, rStk, kStk)};
                };
                auto joinTriple = [](const LiveTriple &a, const LiveTriple &b) -> LiveTriple
                {
                    return {
                        static_cast<uint8_t>(a.mac | b.mac),
                        static_cast<uint8_t>(a.cur | b.cur),
                        static_cast<uint8_t>(a.stk | b.stk)};
                };
                const LiveTriple jrConserv{
                    static_cast<uint8_t>(progReadsMac ? 0x1Fu : 0u),
                    static_cast<uint8_t>(progReadsCur ? 0x1Fu : 0u),
                    static_cast<uint8_t>(progReadsSticky ? 0x1Fu : 0u)};
                auto computeAfter = [&](uint32_t i) -> LiveTriple
                {
                    const FastVuPair &fp = fastCache.fastPairs[i];
                    if (fp.ctrlFlags & kCtrlEBit)
                    {
                        const uint32_t ds = wrapPair(i + 1u);
                        return stepPair(ds, LiveTriple{});
                    }
                    if ((fp.ctrlFlags & kCtrlIsBranch) == 0u)
                        return inLive[wrapPair(i + 1u)];
                    const uint32_t ds = wrapPair(i + 1u);
                    LiveTriple afterDs{};
                    if (fp.lKind == L_JR || fp.lKind == L_JALR)
                    {
                        afterDs = jrConserv;
                    }
                    else
                    {
                        const uint32_t tgt = wrapPair(fp.branchTarget >> 3);
                        afterDs = inLive[tgt];
                        if (fp.lKind != L_B && fp.lKind != L_BAL)
                            afterDs = joinTriple(afterDs, inLive[wrapPair(i + 2u)]);
                    }
                    return stepPair(ds, afterDs);
                };
                for (uint32_t iter = 0; iter < 256u; ++iter)
                {
                    bool changed = false;
                    for (uint32_t rev = pairCount; rev-- > 0u;)
                    {
                        const LiveTriple after = computeAfter(rev);
                        const LiveTriple nextIn = stepPair(rev, after);
                        if (nextIn.mac != inLive[rev].mac ||
                            nextIn.cur != inLive[rev].cur ||
                            nextIn.stk != inLive[rev].stk)
                        {
                            inLive[rev] = nextIn;
                            changed = true;
                        }
                    }
                    if (!changed)
                        break;
                }
                for (uint32_t i = 0; i < pairCount; ++i)
                {
                    FastVuPair &fp = fastCache.fastPairs[i];
                    fp.ctrlFlags &= static_cast<uint16_t>(~kCtrlFlagAnyLive);
                    if (upperWritesFmacFlags(fp))
                    {
                        const LiveTriple after = computeAfter(i);
                        if (after.mac != 0u) fp.ctrlFlags |= kCtrlFlagNeedMac;
                        if (after.cur != 0u) fp.ctrlFlags |= kCtrlFlagNeedStatCur;
                        if (after.stk != 0u) fp.ctrlFlags |= kCtrlFlagNeedSticky;
                    }
                }
            }
        }
    }
    fastCache.programHasFlagRead = readsMacStatus;
    m_codeReadsMacStatus = readsMacStatus;
    std::memset(fastCache.entryReadsMacStatus, 0, sizeof(fastCache.entryReadsMacStatus));
    fastCache.codePtr = vuCode;
    fastCache.memPtr = memory;
    fastCache.gen = generation;
    fastCache.jitResetBlocks();

    m_cachedVuCode = vuCode;
    m_cachedMemory = memory;
    m_cachedCodeSize = codeSize;
    m_cachedCodeGeneration = generation;
    m_decodedCodeCacheValid = true;
}

VU1Interpreter::DecodedInstructionPair VU1Interpreter::getDecodedInstructionPairForPc(
    const uint8_t *vuCode, uint32_t codeSize, PS2Memory *memory, uint32_t pc)
{
    if ((pc & 7u) != 0u)
        return decodeInstructionPair(vuCode, pc);

    const bool trackedVu1Code = memory != nullptr &&
                                ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
                                 (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    if (!trackedVu1Code)
        return decodeInstructionPair(vuCode, pc);

    const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
    if (!m_decodedCodeCacheValid ||
        m_cachedVuCode != vuCode ||
        m_cachedMemory != memory ||
        m_cachedCodeSize != codeSize ||
        m_cachedCodeGeneration != generation)
    {
        rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
    }
    const uint32_t pairIndex = pc / 8u;
    if (pairIndex >= kMaxDecodedPairs)
        return decodeInstructionPair(vuCode, pc);
    return m_decodedCodeCache[pairIndex];
}

void VU1Interpreter::reportReservedInstruction(bool upper, uint32_t instruction)
{
    RUNTIME_ERROR(
        "[VU" << (m_unit == Unit::VU1 ? "1" : "0")
              << " reserved " << (upper ? "upper" : "lower")
              << "] cycle=" << m_cycle
              << " pc=0x" << std::hex << m_state.pc
              << " instruction=0x" << instruction
              << std::dec << '\n');
    m_stopRequested = true;
}

void VU1Interpreter::execute(uint8_t *vuCode, uint32_t codeSize,
                             uint8_t *vuData, uint32_t dataSize,
                             GS &gs, PS2Memory *memory,
                             uint32_t startPC, uint32_t top, uint32_t itop,
                             uint32_t maxCycles)
{
    resetScheduler();
    m_state.pc = startPC & microAddressMask();
    m_state.ebit = false;
    m_state.haltAfterDelaySlot = false;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    m_state.top = top;
    m_state.itop = itop;
    m_state.branchPending = false;
    m_state.branchTarget = 0;
    m_state.branchDelay = 0;
    m_state.vf[0][0] = 0.0f;
    m_state.vf[0][1] = 0.0f;
    m_state.vf[0][2] = 0.0f;
    m_state.vf[0][3] = 1.0f;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

void VU1Interpreter::resume(uint8_t *vuCode, uint32_t codeSize,
                            uint8_t *vuData, uint32_t dataSize,
                            GS &gs, PS2Memory *memory,
                            uint32_t top, uint32_t itop, uint32_t maxCycles)
{
    m_state.top = top;
    m_state.itop = itop;
    m_state.stoppedByD = false;
    m_state.stoppedByT = false;
    run(vuCode, codeSize, vuData, dataSize, gs, memory, maxCycles);
}

template <bool TrackFlags>
#if defined(_MSC_VER)
__declspec(noinline)
#elif defined(__GNUC__)
__attribute__((noinline))
#endif
void VU1Interpreter::runFastLoopImpl(uint8_t * /*vuCode*/, uint32_t codeSize,
                                     uint8_t *vuData, uint32_t dataSize,
                                     GS &gs, PS2Memory *memory,
                                     uint64_t budgetEnd, bool &programEnded)
{
    VuFastExecCache &fastCache = ensureFastExecCache();
    const FastVuPair *const fastPairs = fastCache.fastPairs;
    const uint32_t dataMask = dataSize - 1u;
    const uint32_t pcMask = microAddressMask();
    const uint64_t loopStartCycle = m_cycle;
    const bool forceAllFlags = (m_unit != Unit::VU1) || ((budgetEnd - loopStartCycle) < 4096ull);

    struct FastFlagSlot
    {
        uint64_t readyCycle;
        uint16_t mac;
        uint16_t status;
        uint16_t extraSticky;
        uint16_t stickyVal;
        uint32_t clip;
        uint8_t ops; // 1=mac, 2=status, 4=sticky, 8=clip
    };
    FastFlagSlot flagRing[8] = {};
    uint8_t flagRingMask = 0u;

    auto applyFlagSlot = [&](FastFlagSlot &f)
    {
        if (f.ops & 0x1u)
            m_state.mac = f.mac;
        if (f.ops & 0x2u)
        {
            const uint32_t current = f.status & 0xFu;
            m_state.status = (m_state.status & 0xFF0u) | current | ((current | f.extraSticky) << 6);
        }
        if (f.ops & 0x4u)
            m_state.status = (m_state.status & 0x03Fu) | f.stickyVal;
        if (f.ops & 0x8u)
            m_state.clip = f.clip;
        f.ops = 0u;
    };

    auto commitFlagRingUpTo = [&](uint64_t targetCycle)
    {
        if (flagRingMask == 0u)
            return;
        for (uint32_t d = 1u; d <= 8u && flagRingMask != 0u; ++d)
        {
            const uint32_t slotIdx = static_cast<uint32_t>((m_cycle + d) & 7u);
            const uint8_t sBit = static_cast<uint8_t>(1u << slotIdx);
            if ((flagRingMask & sBit) == 0u)
                continue;
            FastFlagSlot &f = flagRing[slotIdx];
            if (f.readyCycle <= targetCycle)
            {
                applyFlagSlot(f);
                flagRingMask &= static_cast<uint8_t>(~sBit);
            }
        }
    };

    auto drainFlagRingToPipeline = [&]()
    {
        if (flagRingMask == 0u)
            return;
        for (uint32_t d = 1u; d <= 8u && flagRingMask != 0u; ++d)
        {
            const uint32_t slotIdx = static_cast<uint32_t>((m_cycle + d) & 7u);
            const uint8_t sBit = static_cast<uint8_t>(1u << slotIdx);
            if ((flagRingMask & sBit) == 0u)
                continue;
            FastFlagSlot &f = flagRing[slotIdx];
            const uint64_t rc = f.readyCycle;
            if (f.ops & 0x3u)
            {
                const uint32_t freeMask = (~m_flagActiveMask) & ((1u << kMaxFlagEntries) - 1u);
                if (freeMask != 0u)
                {
                    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
                    m_flagActiveMask |= (1u << idx);
                    FlagPipelineEntry &entry = m_flagPipeline[idx];
                    entry = {};
                    entry.valid = true;
                    entry.issueCycle = rc - kFmacLatency;
                    entry.readyCycle = rc;
                    entry.mac = f.mac;
                    entry.status = f.status;
                    entry.extraSticky = f.extraSticky;
                    entry.writesMac = (f.ops & 0x1u) != 0u;
                    entry.writesStatus = (f.ops & 0x2u) != 0u;
                    if (m_nextFlagCommitCycle == 0u || rc < m_nextFlagCommitCycle)
                        m_nextFlagCommitCycle = rc;
                }
            }
            if (f.ops & 0x4u)
            {
                const uint32_t freeMask = (~m_flagActiveMask) & ((1u << kMaxFlagEntries) - 1u);
                if (freeMask != 0u)
                {
                    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
                    m_flagActiveMask |= (1u << idx);
                    FlagPipelineEntry &entry = m_flagPipeline[idx];
                    entry = {};
                    entry.valid = true;
                    entry.issueCycle = rc - kFmacLatency;
                    entry.readyCycle = rc;
                    entry.status = f.stickyVal;
                    entry.writesSticky = true;
                    if (m_nextFlagCommitCycle == 0u || rc < m_nextFlagCommitCycle)
                        m_nextFlagCommitCycle = rc;
                }
            }
            if (f.ops & 0x8u)
            {
                const uint32_t freeMask = (~m_flagActiveMask) & ((1u << kMaxFlagEntries) - 1u);
                if (freeMask != 0u)
                {
                    const uint32_t idx = static_cast<uint32_t>(std::countr_zero(freeMask));
                    m_flagActiveMask |= (1u << idx);
                    FlagPipelineEntry &entry = m_flagPipeline[idx];
                    entry = {};
                    entry.valid = true;
                    entry.issueCycle = rc - kFmacLatency;
                    entry.readyCycle = rc;
                    entry.clip = f.clip;
                    entry.writesClip = true;
                    if (m_nextFlagCommitCycle == 0u || rc < m_nextFlagCommitCycle)
                        m_nextFlagCommitCycle = rc;
                }
            }
            f.ops = 0u;
            flagRingMask &= static_cast<uint8_t>(~sBit);
        }
    };

    auto queueFmacFlagFast = [&](uint32_t mac, uint32_t status, uint32_t extraSticky)
    {
        const uint64_t readyCycle = m_cycle + kFmacLatency;
        const uint32_t slotIdx = static_cast<uint32_t>(readyCycle & 7u);
        const uint8_t sBit = static_cast<uint8_t>(1u << slotIdx);
        FastFlagSlot &f = flagRing[slotIdx];
        if ((flagRingMask & sBit) == 0u)
            f.ops = 0u;
        f.readyCycle = readyCycle;
        f.mac = static_cast<uint16_t>(mac);
        f.status = static_cast<uint16_t>(status);
        f.extraSticky = static_cast<uint16_t>(extraSticky);
        f.ops |= 0x3u;
        flagRingMask |= sBit;
    };

    auto queueClipFast = [&](uint32_t flags)
    {
        m_workingClip = ((m_workingClip << 6) | (flags & 0x3Fu)) & 0xFFFFFFu;
        const uint64_t readyCycle = m_cycle + kFmacLatency;
        const uint32_t slotIdx = static_cast<uint32_t>(readyCycle & 7u);
        const uint8_t sBit = static_cast<uint8_t>(1u << slotIdx);
        FastFlagSlot &f = flagRing[slotIdx];
        if ((flagRingMask & sBit) == 0u)
            f.ops = 0u;
        f.readyCycle = readyCycle;
        f.clip = m_workingClip;
        f.ops |= 0x8u;
        flagRingMask |= sBit;
    };

    auto queueFcsetFast = [&](uint32_t clipVal)
    {
        m_workingClip = clipVal & 0xFFFFFFu;
        const uint64_t readyCycle = m_cycle + kFmacLatency;
        const uint32_t slotIdx = static_cast<uint32_t>(readyCycle & 7u);
        const uint8_t sBit = static_cast<uint8_t>(1u << slotIdx);
        FastFlagSlot &f = flagRing[slotIdx];
        if ((flagRingMask & sBit) == 0u)
            f.ops = 0u;
        f.readyCycle = readyCycle;
        f.clip = m_workingClip;
        f.ops |= 0x8u;
        flagRingMask |= sBit;
    };

    auto queueFssetFast = [&](uint16_t immVal)
    {
        const uint64_t readyCycle = m_cycle + kFmacLatency;
        const uint32_t slotIdx = static_cast<uint32_t>(readyCycle & 7u);
        const uint8_t sBit = static_cast<uint8_t>(1u << slotIdx);
        FastFlagSlot &f = flagRing[slotIdx];
        if ((flagRingMask & sBit) == 0u)
            f.ops = 0u;
        f.readyCycle = readyCycle;
        f.stickyVal = static_cast<uint16_t>(immVal) & 0xFC0u;
        f.ops = static_cast<uint8_t>((f.ops & ~0x2u) | 0x4u);
        flagRingMask |= sBit;
    };

    auto vecIsDirty = [&](__m128 v) -> bool
    {
        const __m128i vi = _mm_castps_si128(v);
        const __m128i expMask = _mm_set1_epi32(0x7F800000);
        const __m128i exp = _mm_and_si128(vi, expMask);
        const __m128i infMask = _mm_cmpeq_epi32(exp, expMask);
        if constexpr (!TrackFlags)
        {
            return _mm_movemask_epi8(infMask) != 0;
        }
        const __m128i absVi = _mm_and_si128(vi, _mm_set1_epi32(0x7FFFFFFF));
        const __m128i denorm = _mm_and_si128(
            _mm_cmpeq_epi32(exp, _mm_setzero_si128()),
            _mm_cmpgt_epi32(absVi, _mm_setzero_si128()));
        return _mm_movemask_epi8(_mm_or_si128(infMask, denorm)) != 0;
    };

    uint32_t vfDirtyMask = 0u;
    for (uint32_t r = 1u; r < 32u; ++r)
    {
        if (vecIsDirty(_mm_loadu_ps(m_state.vf[r])))
            vfDirtyMask |= (1u << r);
    }
    bool accDirty = vecIsDirty(_mm_loadu_ps(m_state.acc));
    uint8_t ringDirtyU = m_vfRingMask;
    uint8_t ringDirtyL = m_vfRingMask;
    uint32_t ringSlotMask[8] = {};
    uint32_t pendingVfMask = 0u;
    if (m_vfRingMask != 0u)
    {
        for (uint32_t s = 0u; s < 8u; ++s)
        {
            if (m_vfRingMask & (1u << s))
            {
                uint32_t rm = 0u;
                if (m_vfRing[s].uReg != 0u) rm |= (1u << m_vfRing[s].uReg);
                if (m_vfRing[s].lReg != 0u) rm |= (1u << m_vfRing[s].lReg);
                ringSlotMask[s] = rm;
                pendingVfMask |= rm;
            }
        }
    }
    bool pendingAccDirty = (m_pendingAccLanes != 0u);
    float cachedINorm = normalizeOperand(m_state.i);
    float cachedQNorm = normalizeOperand(m_state.q);

    auto readNorm4 = [&](uint8_t reg) -> __m128
    {
        if ((vfDirtyMask & (1u << reg)) == 0u)
            return _mm_loadu_ps(m_state.vf[reg]);
        return vuFastNorm4VecT<TrackFlags>(m_state.vf[reg]);
    };
    auto readNormBc = [&](uint8_t reg, uint8_t bc) -> float
    {
        if ((vfDirtyMask & (1u << reg)) == 0u)
            return m_state.vf[reg][bc];
        return vuFastNorm1(m_state.vf[reg][bc]);
    };
    auto readNormAcc = [&]() -> __m128
    {
        if (!accDirty)
            return _mm_loadu_ps(m_state.acc);
        return vuFastNorm4VecT<TrackFlags>(m_state.acc);
    };

    auto execUpperFast = [&](const FastVuPair &fp)
    {
        if (fp.uKind == U_NOP)
            return;
        if (fp.ctrlFlags & kCtrlUpperNoEffectNoFlags)
        {
            if constexpr (!TrackFlags)
                return;
            else if (!forceAllFlags && (fp.ctrlFlags & kCtrlFlagAnyLive) == 0u)
                return;
        }

        auto pushFmacLaneFlags = [&](const uint8_t laneFlags[4], uint8_t dest, uint32_t extraSticky)
        {
            uint32_t mac = 0u;
            uint32_t status = 0u;
            for (uint32_t c = 0u; c < 4u; ++c)
            {
                const uint8_t lane = static_cast<uint8_t>(1u << (3u - c));
                if ((dest & lane) == 0u)
                    continue;
                const uint32_t fl = laneFlags[c];
                if (fl & 0x1u) mac |= lane;
                if (fl & 0x2u) mac |= static_cast<uint32_t>(lane) << 4;
                if (fl & 0x4u) mac |= static_cast<uint32_t>(lane) << 8;
                if (fl & 0x8u) mac |= static_cast<uint32_t>(lane) << 12;
                status |= fl;
            }
            queueFmacFlagFast(mac, status, extraSticky);
        };

        auto sseTryFastFlagsBin = [&](__m128 vec, __m128 lVec, __m128 rVec, uint8_t dest) -> bool
        {
            const __m128i vi = _mm_castps_si128(vec);
            const __m128i expMask = _mm_set1_epi32(0x7F800000);
            const __m128i absMask = _mm_set1_epi32(0x7FFFFFFF);
            const __m128i zero = _mm_setzero_si128();
            const __m128i exp = _mm_and_si128(vi, expMask);
            const __m128i absVi = _mm_and_si128(vi, absMask);
            const __m128i zeroValMask = _mm_cmpeq_epi32(absVi, zero);
            const __m128i badAll = _mm_or_si128(
                _mm_or_si128(
                    _mm_andnot_si128(zeroValMask, _mm_cmpeq_epi32(exp, zero)),
                    _mm_cmpeq_epi32(exp, expMask)),
                _mm_cmpeq_epi32(absVi, _mm_set1_epi32(0x7F7FFFFF)));
            const __m128i dMask = _mm_load_si128(reinterpret_cast<const __m128i *>(kVuDestMask[dest & 0xFu]));
            if (_mm_movemask_epi8(_mm_and_si128(badAll, dMask)) != 0)
                return false;
            const __m128i activeZeros = _mm_and_si128(zeroValMask, dMask);
            uint32_t zeroLanes = 0u;
            if (_mm_movemask_epi8(activeZeros) != 0)
            {
                auto safeZeroVec = [&](__m128 op) -> __m128i
                {
                    const __m128i oi = _mm_castps_si128(op);
                    const __m128i oExp = _mm_and_si128(oi, expMask);
                    const __m128i oAbs = _mm_and_si128(oi, absMask);
                    return _mm_or_si128(
                        _mm_cmpeq_epi32(oAbs, zero),
                        _mm_and_si128(_mm_cmpgt_epi32(oExp, _mm_set1_epi32(0x20800000)),
                                      _mm_cmplt_epi32(oExp, _mm_set1_epi32(0x5E800000))));
                };
                const __m128i okZero = _mm_and_si128(safeZeroVec(lVec), safeZeroVec(rVec));
                if (_mm_movemask_epi8(_mm_andnot_si128(okZero, activeZeros)) != 0)
                    return false;
                zeroLanes = kVuSseSignToLane[_mm_movemask_ps(_mm_castsi128_ps(zeroValMask))] & dest;
            }
            const uint32_t signLanes = kVuSseSignToLane[_mm_movemask_ps(vec)] & dest;
            queueFmacFlagFast(zeroLanes | (signLanes << 4),
                              ((zeroLanes != 0u) ? 0x1u : 0u) | ((signLanes != 0u) ? 0x2u : 0u),
                              0u);
            return true;
        };

        auto sseTryProdSticky = [&](__m128 leftVec, __m128 rightVec, uint8_t dest, uint32_t &extraStickyOut, __m128i &zeroProdOut) -> bool
        {
            const __m128i expMask = _mm_set1_epi32(0x7F800000);
            const __m128i absMask = _mm_set1_epi32(0x7FFFFFFF);
            const __m128i zero = _mm_setzero_si128();
            const __m128i loBound = _mm_set1_epi32(0x20800000);
            const __m128i hiBound = _mm_set1_epi32(0x5E800000);
            const __m128i lv = _mm_castps_si128(leftVec);
            const __m128i rv = _mm_castps_si128(rightVec);
            const __m128i lAbs = _mm_and_si128(lv, absMask);
            const __m128i rAbs = _mm_and_si128(rv, absMask);
            const __m128i lZero = _mm_cmpeq_epi32(lAbs, zero);
            const __m128i rZero = _mm_cmpeq_epi32(rAbs, zero);
            const __m128i lExp = _mm_and_si128(lv, expMask);
            const __m128i rExp = _mm_and_si128(rv, expMask);
            const __m128i okL = _mm_and_si128(_mm_cmpgt_epi32(lExp, loBound), _mm_cmplt_epi32(lExp, hiBound));
            const __m128i okR = _mm_and_si128(_mm_cmpgt_epi32(rExp, loBound), _mm_cmplt_epi32(rExp, hiBound));
            const __m128i anyZero = _mm_or_si128(lZero, rZero);
            zeroProdOut = anyZero;
            const __m128i okAll = _mm_or_si128(_mm_and_si128(okL, okR), anyZero);
            const __m128i dMask = _mm_load_si128(reinterpret_cast<const __m128i *>(kVuDestMask[dest & 0xFu]));
            if (_mm_movemask_epi8(_mm_andnot_si128(okAll, dMask)) != 0)
                return false;
            const uint32_t zeroProdLanes = kVuSseSignToLane[_mm_movemask_ps(_mm_castsi128_ps(anyZero))] & dest;
            const uint32_t negLanes = kVuSseSignToLane[_mm_movemask_ps(_mm_xor_ps(leftVec, rightVec))] & dest;
            extraStickyOut = (zeroProdLanes != 0u ? 1u : 0u) | (negLanes != 0u ? 2u : 0u);
            return true;
        };

        auto sseTryFastFlagsProd = [&](__m128 vec, __m128 accVec, __m128i zeroProdMask, uint8_t dest, uint32_t extraSticky) -> bool
        {
            const __m128i vi = _mm_castps_si128(vec);
            const __m128i expMask = _mm_set1_epi32(0x7F800000);
            const __m128i absMask = _mm_set1_epi32(0x7FFFFFFF);
            const __m128i zero = _mm_setzero_si128();
            const __m128i exp = _mm_and_si128(vi, expMask);
            const __m128i absVi = _mm_and_si128(vi, absMask);
            const __m128i zeroValMask = _mm_cmpeq_epi32(absVi, zero);
            const __m128i badAll = _mm_or_si128(
                _mm_or_si128(
                    _mm_andnot_si128(zeroValMask, _mm_cmpeq_epi32(exp, zero)),
                    _mm_cmpeq_epi32(exp, expMask)),
                _mm_cmpeq_epi32(absVi, _mm_set1_epi32(0x7F7FFFFF)));
            const __m128i dMask = _mm_load_si128(reinterpret_cast<const __m128i *>(kVuDestMask[dest & 0xFu]));
            if (_mm_movemask_epi8(_mm_and_si128(badAll, dMask)) != 0)
                return false;
            const __m128i activeZeros = _mm_and_si128(zeroValMask, dMask);
            uint32_t zeroLanes = 0u;
            if (_mm_movemask_epi8(activeZeros) != 0)
            {
                const __m128i aZero = _mm_cmpeq_epi32(_mm_and_si128(_mm_castps_si128(accVec), absMask), zero);
                const __m128i guaranteedZero = _mm_and_si128(zeroProdMask, aZero);
                if (_mm_movemask_epi8(_mm_andnot_si128(guaranteedZero, activeZeros)) != 0)
                    return false;
                zeroLanes = kVuSseSignToLane[_mm_movemask_ps(_mm_castsi128_ps(zeroValMask))] & dest;
            }
            const uint32_t signLanes = kVuSseSignToLane[_mm_movemask_ps(vec)] & dest;
            queueFmacFlagFast(zeroLanes | (signLanes << 4),
                              ((zeroLanes != 0u) ? 0x1u : 0u) | ((signLanes != 0u) ? 0x2u : 0u),
                              extraSticky);
            return true;
        };

        auto queueUpperVf = [&](__m128 vec, bool isDirty = false)
        {
            if (fp.uDst == 0u || fp.uDest == 0u)
                return;
            const uint64_t readyCycle = m_cycle + kFmacLatency;
            const uint32_t slotIdx = static_cast<uint32_t>(readyCycle & 7u);
            const uint8_t slotBit = static_cast<uint8_t>(1u << slotIdx);
            PendingVfRingSlot &slot = m_vfRing[slotIdx];
            if ((m_vfRingMask & slotBit) == 0u)
            {
                slot.uReg = 0u;
                slot.lReg = 0u;
                ringSlotMask[slotIdx] = 0u;
            }
            slot.readyCycle = readyCycle;
            slot.uReg = fp.uDst;
            slot.uMask = fp.uDest;
            _mm_store_ps(slot.uVal, vec);
            m_vfRingMask |= slotBit;
            const uint32_t rbit = 1u << fp.uDst;
            ringSlotMask[slotIdx] |= rbit;
            pendingVfMask |= rbit;
            if (isDirty)
                ringDirtyU |= slotBit;
            else
                ringDirtyU &= static_cast<uint8_t>(~slotBit);
        };

        auto queueUpperAcc = [&](__m128 vec, bool isDirty = false)
        {
            if (fp.uDest == 0u)
                return;
            _mm_store_ps(m_pendingAccVal, vec);
            m_pendingAccReadyCycle = m_cycle + kAccForwardLatency;
            m_pendingAccLanes = fp.uDest;
            pendingAccDirty = isDirty;
        };

        auto finishVf = [&](__m128 vec, __m128 lVec, __m128 rVec)
        {
            if (fp.uDest == 0u)
                return;
            if constexpr (!TrackFlags)
            {
                if (vuVecHasInfOrNan(vec))
                {
                    alignas(16) float tmp[4];
                    _mm_store_ps(tmp, vec);
                    uint32_t ignored = 0u;
                    for (uint32_t c = 0; c < 4u; ++c)
                        if (fp.uDest & (0x8u >> c))
                            tmp[c] = normalizeResult(tmp[c], ignored);
                    vec = _mm_load_ps(tmp);
                }
                queueUpperVf(vec);
                return;
            }
            else
            {
                if (!forceAllFlags && (fp.ctrlFlags & kCtrlFlagAnyLive) == 0u)
                {
                    if (vuVecNeedsNormNoFlags(vec))
                    {
                        alignas(16) float tmp[4];
                        _mm_store_ps(tmp, vec);
                        uint32_t ignored = 0u;
                        for (uint32_t c = 0; c < 4u; ++c)
                            if (fp.uDest & (0x8u >> c))
                                tmp[c] = normalizeResult(tmp[c], ignored);
                        vec = _mm_load_ps(tmp);
                    }
                    queueUpperVf(vec);
                    return;
                }
                if (sseTryFastFlagsBin(vec, lVec, rVec, fp.uDest))
                {
                    queueUpperVf(vec);
                    return;
                }
                alignas(16) float tmp[4];
                _mm_store_ps(tmp, vec);
                m_currentUpperInstruction = fp.upper;
                uint8_t laneFlags[4]{};
                normalizeFmacResult(tmp, fp.uDest, laneFlags);
                pushFmacLaneFlags(laneFlags, fp.uDest, 0u);
                queueUpperVf(_mm_load_ps(tmp));
            }
        };

        auto finishVfProd = [&](__m128 vec, __m128 leftVec, __m128 rightVec, __m128 accVec)
        {
            if (fp.uDest == 0u)
                return;
            if constexpr (!TrackFlags)
            {
                if (vuVecHasInfOrNan(vec))
                {
                    alignas(16) float tmp[4];
                    _mm_store_ps(tmp, vec);
                    uint32_t ignored = 0u;
                    for (uint32_t c = 0; c < 4u; ++c)
                        if (fp.uDest & (0x8u >> c))
                            tmp[c] = normalizeResult(tmp[c], ignored);
                    vec = _mm_load_ps(tmp);
                }
                queueUpperVf(vec);
                return;
            }
            else
            {
                if (!forceAllFlags && (fp.ctrlFlags & kCtrlFlagAnyLive) == 0u)
                {
                    if (vuVecNeedsNormNoFlags(vec))
                    {
                        alignas(16) float tmp[4];
                        _mm_store_ps(tmp, vec);
                        uint32_t ignored = 0u;
                        for (uint32_t c = 0; c < 4u; ++c)
                            if (fp.uDest & (0x8u >> c))
                                tmp[c] = normalizeResult(tmp[c], ignored);
                        vec = _mm_load_ps(tmp);
                    }
                    queueUpperVf(vec);
                    return;
                }
                uint32_t extra = 0u;
                __m128i zeroProd = _mm_setzero_si128();
                if (sseTryProdSticky(leftVec, rightVec, fp.uDest, extra, zeroProd) &&
                    sseTryFastFlagsProd(vec, accVec, zeroProd, fp.uDest, extra))
                {
                    queueUpperVf(vec);
                    return;
                }
                alignas(16) float tmp[4];
                _mm_store_ps(tmp, vec);
                m_currentUpperInstruction = fp.upper;
                uint8_t laneFlags[4]{};
                normalizeFmacResult(tmp, fp.uDest, laneFlags);
                pushFmacLaneFlags(laneFlags, fp.uDest, calculateFmacProductSticky(fp.uDest));
                queueUpperVf(_mm_load_ps(tmp));
            }
        };

        auto finishAcc = [&](__m128 vec, __m128 lVec, __m128 rVec)
        {
            if (fp.uDest == 0u)
                return;
            if constexpr (!TrackFlags)
            {
                if (vuVecHasInfOrNan(vec))
                {
                    alignas(16) float tmp[4];
                    _mm_store_ps(tmp, vec);
                    uint32_t ignored = 0u;
                    for (uint32_t c = 0; c < 4u; ++c)
                        if (fp.uDest & (0x8u >> c))
                            tmp[c] = normalizeResult(tmp[c], ignored);
                    vec = _mm_load_ps(tmp);
                }
                queueUpperAcc(vec);
                return;
            }
            else
            {
                if (!forceAllFlags && (fp.ctrlFlags & kCtrlFlagAnyLive) == 0u)
                {
                    if (vuVecNeedsNormNoFlags(vec))
                    {
                        alignas(16) float tmp[4];
                        _mm_store_ps(tmp, vec);
                        uint32_t ignored = 0u;
                        for (uint32_t c = 0; c < 4u; ++c)
                            if (fp.uDest & (0x8u >> c))
                                tmp[c] = normalizeResult(tmp[c], ignored);
                        vec = _mm_load_ps(tmp);
                    }
                    queueUpperAcc(vec);
                    return;
                }
                if (sseTryFastFlagsBin(vec, lVec, rVec, fp.uDest))
                {
                    queueUpperAcc(vec);
                    return;
                }
                alignas(16) float tmp[4];
                _mm_store_ps(tmp, vec);
                m_currentUpperInstruction = fp.upper;
                uint8_t laneFlags[4]{};
                normalizeFmacResult(tmp, fp.uDest, laneFlags);
                pushFmacLaneFlags(laneFlags, fp.uDest, 0u);
                queueUpperAcc(_mm_load_ps(tmp));
            }
        };

        auto finishAccProd = [&](__m128 vec, __m128 leftVec, __m128 rightVec, __m128 accVec)
        {
            if (fp.uDest == 0u)
                return;
            if constexpr (!TrackFlags)
            {
                if (vuVecHasInfOrNan(vec))
                {
                    alignas(16) float tmp[4];
                    _mm_store_ps(tmp, vec);
                    uint32_t ignored = 0u;
                    for (uint32_t c = 0; c < 4u; ++c)
                        if (fp.uDest & (0x8u >> c))
                            tmp[c] = normalizeResult(tmp[c], ignored);
                    vec = _mm_load_ps(tmp);
                }
                queueUpperAcc(vec);
                return;
            }
            else
            {
                if (!forceAllFlags && (fp.ctrlFlags & kCtrlFlagAnyLive) == 0u)
                {
                    if (vuVecNeedsNormNoFlags(vec))
                    {
                        alignas(16) float tmp[4];
                        _mm_store_ps(tmp, vec);
                        uint32_t ignored = 0u;
                        for (uint32_t c = 0; c < 4u; ++c)
                            if (fp.uDest & (0x8u >> c))
                                tmp[c] = normalizeResult(tmp[c], ignored);
                        vec = _mm_load_ps(tmp);
                    }
                    queueUpperAcc(vec);
                    return;
                }
                uint32_t extra = 0u;
                __m128i zeroProd = _mm_setzero_si128();
                if (sseTryProdSticky(leftVec, rightVec, fp.uDest, extra, zeroProd) &&
                    sseTryFastFlagsProd(vec, accVec, zeroProd, fp.uDest, extra))
                {
                    queueUpperAcc(vec);
                    return;
                }
                alignas(16) float tmp[4];
                _mm_store_ps(tmp, vec);
                m_currentUpperInstruction = fp.upper;
                uint8_t laneFlags[4]{};
                normalizeFmacResult(tmp, fp.uDest, laneFlags);
                pushFmacLaneFlags(laneFlags, fp.uDest, calculateFmacProductSticky(fp.uDest));
                queueUpperAcc(_mm_load_ps(tmp));
            }
        };

        switch (fp.uKind)
        {
        case U_ADDBC:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 bc = _mm_set1_ps(readNormBc(fp.uFt, fp.uBc));
            finishVf(_mm_add_ps(vs, bc), vs, bc);
            return;
        }
        case U_SUBBC:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 bc = _mm_set1_ps(readNormBc(fp.uFt, fp.uBc));
            finishVf(_mm_sub_ps(vs, bc), vs, bc);
            return;
        }
        case U_MADDBC:
        {
            const __m128 ac = readNormAcc();
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 bc = _mm_set1_ps(readNormBc(fp.uFt, fp.uBc));
            finishVfProd(_mm_add_ps(ac, _mm_mul_ps(vs, bc)), vs, bc, ac);
            return;
        }
        case U_MSUBBC:
        {
            const __m128 ac = readNormAcc();
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 bc = _mm_set1_ps(readNormBc(fp.uFt, fp.uBc));
            finishVfProd(_mm_sub_ps(ac, _mm_mul_ps(vs, bc)), vs, bc, ac);
            return;
        }
        case U_MAXBC:
            if (fp.uDst != 0u && fp.uDest != 0u)
                queueUpperVf(_mm_max_ps(readNorm4(fp.uFs), _mm_set1_ps(readNormBc(fp.uFt, fp.uBc))));
            return;
        case U_MINIBC:
            if (fp.uDst != 0u && fp.uDest != 0u)
                queueUpperVf(_mm_min_ps(readNorm4(fp.uFs), _mm_set1_ps(readNormBc(fp.uFt, fp.uBc))));
            return;
        case U_MULBC:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 bc = _mm_set1_ps(readNormBc(fp.uFt, fp.uBc));
            finishVf(_mm_mul_ps(vs, bc), vs, bc);
            return;
        }
        case U_MULQ:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 qv = _mm_set1_ps(cachedQNorm);
            finishVf(_mm_mul_ps(vs, qv), vs, qv);
            return;
        }
        case U_MAXI:
            if (fp.uDst != 0u && fp.uDest != 0u)
                queueUpperVf(_mm_max_ps(readNorm4(fp.uFs), _mm_set1_ps(cachedINorm)));
            return;
        case U_MULI:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 iv = _mm_set1_ps(cachedINorm);
            finishVf(_mm_mul_ps(vs, iv), vs, iv);
            return;
        }
        case U_MINII:
            if (fp.uDst != 0u && fp.uDest != 0u)
                queueUpperVf(_mm_min_ps(readNorm4(fp.uFs), _mm_set1_ps(cachedINorm)));
            return;
        case U_ADDQ:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 qv = _mm_set1_ps(cachedQNorm);
            finishVf(_mm_add_ps(vs, qv), vs, qv);
            return;
        }
        case U_MADDQ:
        {
            const __m128 ac = readNormAcc();
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 qv = _mm_set1_ps(cachedQNorm);
            finishVfProd(_mm_add_ps(ac, _mm_mul_ps(vs, qv)), vs, qv, ac);
            return;
        }
        case U_ADDI:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 iv = _mm_set1_ps(cachedINorm);
            finishVf(_mm_add_ps(vs, iv), vs, iv);
            return;
        }
        case U_MADDI:
        {
            const __m128 ac = readNormAcc();
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 iv = _mm_set1_ps(cachedINorm);
            finishVfProd(_mm_add_ps(ac, _mm_mul_ps(vs, iv)), vs, iv, ac);
            return;
        }
        case U_SUBQ:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 qv = _mm_set1_ps(cachedQNorm);
            finishVf(_mm_sub_ps(vs, qv), vs, qv);
            return;
        }
        case U_MSUBQ:
        {
            const __m128 ac = readNormAcc();
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 qv = _mm_set1_ps(cachedQNorm);
            finishVfProd(_mm_sub_ps(ac, _mm_mul_ps(vs, qv)), vs, qv, ac);
            return;
        }
        case U_SUBI:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 iv = _mm_set1_ps(cachedINorm);
            finishVf(_mm_sub_ps(vs, iv), vs, iv);
            return;
        }
        case U_MSUBI:
        {
            const __m128 ac = readNormAcc();
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 iv = _mm_set1_ps(cachedINorm);
            finishVfProd(_mm_sub_ps(ac, _mm_mul_ps(vs, iv)), vs, iv, ac);
            return;
        }
        case U_ADD:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 vt = readNorm4(fp.uFt);
            finishVf(_mm_add_ps(vs, vt), vs, vt);
            return;
        }
        case U_MADD:
        {
            const __m128 ac = readNormAcc();
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 vt = readNorm4(fp.uFt);
            finishVfProd(_mm_add_ps(ac, _mm_mul_ps(vs, vt)), vs, vt, ac);
            return;
        }
        case U_MUL:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 vt = readNorm4(fp.uFt);
            finishVf(_mm_mul_ps(vs, vt), vs, vt);
            return;
        }
        case U_MAX:
            if (fp.uDst != 0u && fp.uDest != 0u)
                queueUpperVf(_mm_max_ps(readNorm4(fp.uFs), readNorm4(fp.uFt)));
            return;
        case U_SUB:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 vt = readNorm4(fp.uFt);
            finishVf(_mm_sub_ps(vs, vt), vs, vt);
            return;
        }
        case U_MSUB:
        {
            const __m128 ac = readNormAcc();
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 vt = readNorm4(fp.uFt);
            finishVfProd(_mm_sub_ps(ac, _mm_mul_ps(vs, vt)), vs, vt, ac);
            return;
        }
        case U_OPMSUB:
        {
            const __m128 acc = readNormAcc();
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 vt = readNorm4(fp.uFt);
            const __m128 vsRot = _mm_shuffle_ps(vs, vs, _MM_SHUFFLE(3, 0, 2, 1));
            const __m128 vtRot = _mm_shuffle_ps(vt, vt, _MM_SHUFFLE(3, 1, 0, 2));
            const __m128 xyzMask = _mm_castsi128_ps(_mm_set_epi32(0, -1, -1, -1));
            finishVfProd(_mm_and_ps(_mm_sub_ps(acc, _mm_mul_ps(vsRot, vtRot)), xyzMask), vsRot, vtRot, acc);
            return;
        }
        case U_MINI:
            if (fp.uDst != 0u && fp.uDest != 0u)
                queueUpperVf(_mm_min_ps(readNorm4(fp.uFs), readNorm4(fp.uFt)));
            return;
        case U_ADDABC:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 bc = _mm_set1_ps(readNormBc(fp.uFt, fp.uBc));
            finishAcc(_mm_add_ps(vs, bc), vs, bc);
            return;
        }
        case U_SUBABC:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 bc = _mm_set1_ps(readNormBc(fp.uFt, fp.uBc));
            finishAcc(_mm_sub_ps(vs, bc), vs, bc);
            return;
        }
        case U_MADDABC:
        {
            const __m128 ac = readNormAcc();
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 bc = _mm_set1_ps(readNormBc(fp.uFt, fp.uBc));
            finishAccProd(_mm_add_ps(ac, _mm_mul_ps(vs, bc)), vs, bc, ac);
            return;
        }
        case U_MSUBABC:
        {
            const __m128 ac = readNormAcc();
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 bc = _mm_set1_ps(readNormBc(fp.uFt, fp.uBc));
            finishAccProd(_mm_sub_ps(ac, _mm_mul_ps(vs, bc)), vs, bc, ac);
            return;
        }
        case U_ITOF:
        {
            if (fp.uDst == 0u || fp.uDest == 0u)
                return;
            const __m128i iv = _mm_loadu_si128(reinterpret_cast<const __m128i *>(m_state.vf[fp.uFs]));
            __m128 f = _mm_cvtepi32_ps(iv);
            if (fp.uBc != 0u)
            {
                static constexpr float kItofScales[4] = {1.0f, 1.0f / 16.0f, 1.0f / 4096.0f, 1.0f / 32768.0f};
                f = _mm_mul_ps(f, _mm_set1_ps(kItofScales[fp.uBc]));
            }
            queueUpperVf(f);
            return;
        }
        case U_FTOI:
        {
            if (fp.uDst == 0u || fp.uDest == 0u)
                return;
            static constexpr float kFtoiScales[4] = {1.0f, 16.0f, 4096.0f, 32768.0f};
            const float scale = kFtoiScales[fp.uBc];
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 scaled = _mm_mul_ps(vs, _mm_set1_ps(scale));
            const __m128 absScaled = _mm_andnot_ps(_mm_set1_ps(-0.0f), scaled);
            if (_mm_movemask_ps(_mm_cmpge_ps(absScaled, _mm_set1_ps(2147483520.0f))) == 0)
            {
                queueUpperVf(_mm_castsi128_ps(_mm_cvttps_epi32(scaled)), true);
                return;
            }
            alignas(16) float vsArr[4];
            alignas(16) int32_t outArr[4];
            _mm_store_ps(vsArr, vs);
            for (int c = 0; c < 4; ++c)
                outArr[c] = vuFastFloatToInt(vsArr[c], scale);
            queueUpperVf(_mm_castsi128_ps(_mm_load_si128(reinterpret_cast<const __m128i *>(outArr))), true);
            return;
        }
        case U_MULABC:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 bc = _mm_set1_ps(readNormBc(fp.uFt, fp.uBc));
            finishAcc(_mm_mul_ps(vs, bc), vs, bc);
            return;
        }
        case U_MULAQ:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 qv = _mm_set1_ps(cachedQNorm);
            finishAcc(_mm_mul_ps(vs, qv), vs, qv);
            return;
        }
        case U_ABS:
            if (fp.uDst != 0u && fp.uDest != 0u)
                queueUpperVf(_mm_andnot_ps(_mm_set1_ps(-0.0f), readNorm4(fp.uFs)));
            return;
        case U_MULAI:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 iv = _mm_set1_ps(cachedINorm);
            finishAcc(_mm_mul_ps(vs, iv), vs, iv);
            return;
        }
        case U_CLIP:
        {
            uint32_t wBits = 0u;
            std::memcpy(&wBits, &m_state.vf[fp.uFt][3], sizeof(wBits));
            const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;
            const auto exceedsClipPlane = [limit](float value, uint32_t signMask) -> bool
            {
                uint32_t bits = 0u;
                std::memcpy(&bits, &value, sizeof(bits));
                bits ^= signMask;
                int32_t orderedBits = 0;
                std::memcpy(&orderedBits, &bits, sizeof(orderedBits));
                return orderedBits > limit;
            };
            uint32_t flags = 0u;
            if (exceedsClipPlane(m_state.vf[fp.uFs][0], 0x00000000u)) flags |= 0x01u;
            if (exceedsClipPlane(m_state.vf[fp.uFs][0], 0x80000000u)) flags |= 0x02u;
            if (exceedsClipPlane(m_state.vf[fp.uFs][1], 0x00000000u)) flags |= 0x04u;
            if (exceedsClipPlane(m_state.vf[fp.uFs][1], 0x80000000u)) flags |= 0x08u;
            if (exceedsClipPlane(m_state.vf[fp.uFs][2], 0x00000000u)) flags |= 0x10u;
            if (exceedsClipPlane(m_state.vf[fp.uFs][2], 0x80000000u)) flags |= 0x20u;
            queueClipFast(flags);
            return;
        }
        case U_ADDAQ:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 qv = _mm_set1_ps(cachedQNorm);
            finishAcc(_mm_add_ps(vs, qv), vs, qv);
            return;
        }
        case U_MADDAQ:
        {
            const __m128 ac = readNormAcc();
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 qv = _mm_set1_ps(cachedQNorm);
            finishAccProd(_mm_add_ps(ac, _mm_mul_ps(vs, qv)), vs, qv, ac);
            return;
        }
        case U_ADDAI:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 iv = _mm_set1_ps(cachedINorm);
            finishAcc(_mm_add_ps(vs, iv), vs, iv);
            return;
        }
        case U_MADDAI:
        {
            const __m128 ac = readNormAcc();
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 iv = _mm_set1_ps(cachedINorm);
            finishAccProd(_mm_add_ps(ac, _mm_mul_ps(vs, iv)), vs, iv, ac);
            return;
        }
        case U_SUBAQ:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 qv = _mm_set1_ps(cachedQNorm);
            finishAcc(_mm_sub_ps(vs, qv), vs, qv);
            return;
        }
        case U_MSUBAQ:
        {
            const __m128 ac = readNormAcc();
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 qv = _mm_set1_ps(cachedQNorm);
            finishAccProd(_mm_sub_ps(ac, _mm_mul_ps(vs, qv)), vs, qv, ac);
            return;
        }
        case U_SUBAI:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 iv = _mm_set1_ps(cachedINorm);
            finishAcc(_mm_sub_ps(vs, iv), vs, iv);
            return;
        }
        case U_MSUBAI:
        {
            const __m128 ac = readNormAcc();
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 iv = _mm_set1_ps(cachedINorm);
            finishAccProd(_mm_sub_ps(ac, _mm_mul_ps(vs, iv)), vs, iv, ac);
            return;
        }
        case U_ADDA:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 vt = readNorm4(fp.uFt);
            finishAcc(_mm_add_ps(vs, vt), vs, vt);
            return;
        }
        case U_MADDA:
        {
            const __m128 ac = readNormAcc();
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 vt = readNorm4(fp.uFt);
            finishAccProd(_mm_add_ps(ac, _mm_mul_ps(vs, vt)), vs, vt, ac);
            return;
        }
        case U_MULA:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 vt = readNorm4(fp.uFt);
            finishAcc(_mm_mul_ps(vs, vt), vs, vt);
            return;
        }
        case U_SUBA:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 vt = readNorm4(fp.uFt);
            finishAcc(_mm_sub_ps(vs, vt), vs, vt);
            return;
        }
        case U_MSUBA:
        {
            const __m128 ac = readNormAcc();
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 vt = readNorm4(fp.uFt);
            finishAccProd(_mm_sub_ps(ac, _mm_mul_ps(vs, vt)), vs, vt, ac);
            return;
        }
        case U_OPMULA:
        {
            const __m128 vs = readNorm4(fp.uFs);
            const __m128 vt = readNorm4(fp.uFt);
            const __m128 vsRot = _mm_shuffle_ps(vs, vs, _MM_SHUFFLE(3, 0, 2, 1));
            const __m128 vtRot = _mm_shuffle_ps(vt, vt, _MM_SHUFFLE(3, 1, 0, 2));
            const __m128 xyzMask = _mm_castsi128_ps(_mm_set_epi32(0, -1, -1, -1));
            finishAccProd(_mm_and_ps(_mm_mul_ps(vsRot, vtRot), xyzMask), vsRot, vtRot, _mm_setzero_ps());
            return;
        }
        default:
        {
            drainFlagRingToPipeline();
            float oldVf[4]{};
            float oldAcc[4]{};
            if (fp.uWriteReg != 0u)
                std::memcpy(oldVf, m_state.vf[fp.uWriteReg], sizeof(oldVf));
            if (fp.uAccWrite != 0u)
                std::memcpy(oldAcc, m_state.acc, sizeof(oldAcc));
            execUpper(fp.upper);
            if (fp.uWriteReg != 0u)
            {
                const __m128 newVf = _mm_loadu_ps(m_state.vf[fp.uWriteReg]);
                std::memcpy(m_state.vf[fp.uWriteReg], oldVf, sizeof(oldVf));
                queueUpperVf(newVf, vecIsDirty(newVf));
            }
            if (fp.uAccWrite != 0u)
            {
                const __m128 newAcc = _mm_loadu_ps(m_state.acc);
                std::memcpy(m_state.acc, oldAcc, sizeof(oldAcc));
                queueUpperAcc(newAcc, vecIsDirty(newAcc));
            }
            return;
        }
        }
    };

    auto execLowerFast = [&](const FastVuPair &fp)
    {
        auto queueLowerVf = [&](__m128 vec, bool isDirty = false)
        {
            if (fp.lWriteReg == 0u || fp.lDest == 0u)
                return;
            const uint64_t readyCycle = m_cycle + kFmacLatency;
            const uint32_t slotIdx = static_cast<uint32_t>(readyCycle & 7u);
            const uint8_t slotBit = static_cast<uint8_t>(1u << slotIdx);
            PendingVfRingSlot &slot = m_vfRing[slotIdx];
            if ((m_vfRingMask & slotBit) == 0u)
            {
                slot.uReg = 0u;
                slot.lReg = 0u;
                ringSlotMask[slotIdx] = 0u;
            }
            slot.readyCycle = readyCycle;
            slot.lReg = fp.lWriteReg;
            slot.lMask = fp.lDest;
            _mm_store_ps(slot.lVal, vec);
            m_vfRingMask |= slotBit;
            const uint32_t rbit = 1u << fp.lWriteReg;
            ringSlotMask[slotIdx] |= rbit;
            pendingVfMask |= rbit;
            if (isDirty)
                ringDirtyL |= slotBit;
            else
                ringDirtyL &= static_cast<uint8_t>(~slotBit);
        };

        switch (fp.lKind)
        {
        case L_NOP:
            return;
        case L_LQ:
        {
            const uint32_t addr = (static_cast<uint32_t>(m_state.vi[fp.lViS] + fp.imm) * 16u) & dataMask;
            if (addr + 16u <= dataSize && fp.lWriteReg != 0u)
            {
                const __m128 lv = _mm_loadu_ps(reinterpret_cast<const float *>(vuData + addr));
                queueLowerVf(lv, vecIsDirty(lv));
            }
            return;
        }
        case L_SQ:
        {
            const uint32_t addr = (static_cast<uint32_t>(m_state.vi[fp.lViT] + fp.imm) * 16u) & dataMask;
            if (addr + 16u <= dataSize)
            {
                if (fp.lDest == 0xFu && !m_xgkick.active && m_storeActiveMask == 0u)
                {
                    _mm_storeu_ps(reinterpret_cast<float *>(vuData + addr), _mm_loadu_ps(m_state.vf[fp.lVfS]));
                }
                else
                {
                    uint32_t words[4];
                    std::memcpy(words, m_state.vf[fp.lVfS], sizeof(words));
                    queueStore(addr, words, fp.lDest);
                }
            }
            return;
        }
        case L_LQI:
        {
            const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lViS])) * 16u) & dataMask;
            if (addr + 16u <= dataSize && fp.lWriteReg != 0u)
            {
                const __m128 lv = _mm_loadu_ps(reinterpret_cast<const float *>(vuData + addr));
                queueLowerVf(lv, vecIsDirty(lv));
            }
            if (fp.lViS != 0u)
                m_state.vi[fp.lViS] = static_cast<int16_t>(m_state.vi[fp.lViS] + 1);
            return;
        }
        case L_SQI:
        {
            const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lViT])) * 16u) & dataMask;
            if (addr + 16u <= dataSize)
            {
                if (fp.lDest == 0xFu && !m_xgkick.active && m_storeActiveMask == 0u)
                {
                    _mm_storeu_ps(reinterpret_cast<float *>(vuData + addr), _mm_loadu_ps(m_state.vf[fp.lVfS]));
                }
                else
                {
                    uint32_t words[4];
                    std::memcpy(words, m_state.vf[fp.lVfS], sizeof(words));
                    queueStore(addr, words, fp.lDest);
                }
            }
            if (fp.lViT != 0u)
                m_state.vi[fp.lViT] = static_cast<int16_t>(m_state.vi[fp.lViT] + 1);
            return;
        }
        case L_LQD:
        {
            if (fp.lViS != 0u)
                m_state.vi[fp.lViS] = static_cast<int16_t>(m_state.vi[fp.lViS] - 1);
            const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lViS])) * 16u) & dataMask;
            if (addr + 16u <= dataSize && fp.lWriteReg != 0u)
            {
                const __m128 lv = _mm_loadu_ps(reinterpret_cast<const float *>(vuData + addr));
                queueLowerVf(lv, vecIsDirty(lv));
            }
            return;
        }
        case L_SQD:
        {
            if (fp.lViT != 0u)
                m_state.vi[fp.lViT] = static_cast<int16_t>(m_state.vi[fp.lViT] - 1);
            const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lViT])) * 16u) & dataMask;
            if (addr + 16u <= dataSize)
            {
                if (fp.lDest == 0xFu && !m_xgkick.active && m_storeActiveMask == 0u)
                {
                    _mm_storeu_ps(reinterpret_cast<float *>(vuData + addr), _mm_loadu_ps(m_state.vf[fp.lVfS]));
                }
                else
                {
                    uint32_t words[4];
                    std::memcpy(words, m_state.vf[fp.lVfS], sizeof(words));
                    queueStore(addr, words, fp.lDest);
                }
            }
            return;
        }
        case L_MOVE:
            if (fp.lWriteReg != 0u)
                queueLowerVf(_mm_loadu_ps(m_state.vf[fp.lVfS]), (vfDirtyMask & (1u << fp.lVfS)) != 0u);
            return;
        case L_MR32:
            if (fp.lWriteReg != 0u)
            {
                const __m128 vs = _mm_loadu_ps(m_state.vf[fp.lVfS]);
                queueLowerVf(_mm_shuffle_ps(vs, vs, _MM_SHUFFLE(0, 3, 2, 1)), (vfDirtyMask & (1u << fp.lVfS)) != 0u);
            }
            return;
        case L_IADDIU:
            if (fp.lViT != 0u)
                m_state.vi[fp.lViT] = static_cast<int16_t>(m_state.vi[fp.lViS] + fp.imm);
            return;
        case L_ISUBIU:
            if (fp.lViT != 0u)
                m_state.vi[fp.lViT] = static_cast<int16_t>(m_state.vi[fp.lViS] - fp.imm);
            return;
        case L_IADD:
            if (fp.lViD != 0u)
                m_state.vi[fp.lViD] = static_cast<int16_t>(m_state.vi[fp.lViS] + m_state.vi[fp.lViT]);
            return;
        case L_ISUB:
            if (fp.lViD != 0u)
                m_state.vi[fp.lViD] = static_cast<int16_t>(m_state.vi[fp.lViS] - m_state.vi[fp.lViT]);
            return;
        case L_IADDI:
            if (fp.lViT != 0u)
                m_state.vi[fp.lViT] = static_cast<int16_t>(m_state.vi[fp.lViS] + fp.imm);
            return;
        case L_IAND:
            if (fp.lViD != 0u)
                m_state.vi[fp.lViD] = m_state.vi[fp.lViS] & m_state.vi[fp.lViT];
            return;
        case L_IOR:
            if (fp.lViD != 0u)
                m_state.vi[fp.lViD] = m_state.vi[fp.lViS] | m_state.vi[fp.lViT];
            return;
        case L_B:
            m_state.branchPending = true;
            m_state.branchTarget = fp.branchTarget;
            m_state.branchDelay = 1;
            return;
        case L_BAL:
            if (fp.lViT != 0u)
                m_state.vi[fp.lViT] = static_cast<int32_t>((m_state.pc + 16u) >> 3);
            m_state.branchPending = true;
            m_state.branchTarget = fp.branchTarget;
            m_state.branchDelay = 1;
            return;
        case L_JR:
            m_state.branchPending = true;
            m_state.branchTarget = (static_cast<uint32_t>(static_cast<uint16_t>(readBranchVi(fp.lViS))) * 8u) & pcMask;
            m_state.branchDelay = 1;
            return;
        case L_JALR:
        {
            const uint32_t target = (static_cast<uint32_t>(static_cast<uint16_t>(readBranchVi(fp.lViS))) * 8u) & pcMask;
            if (fp.lViT != 0u)
                m_state.vi[fp.lViT] = static_cast<int32_t>((m_state.pc + 16u) >> 3);
            m_state.branchPending = true;
            m_state.branchTarget = target;
            m_state.branchDelay = 1;
            return;
        }
        case L_IBEQ:
            if (static_cast<int16_t>(readBranchVi(fp.lViS)) == static_cast<int16_t>(readBranchVi(fp.lViT)))
            {
                m_state.branchPending = true;
                m_state.branchTarget = fp.branchTarget;
                m_state.branchDelay = 1;
            }
            return;
        case L_IBNE:
            if (static_cast<int16_t>(readBranchVi(fp.lViS)) != static_cast<int16_t>(readBranchVi(fp.lViT)))
            {
                m_state.branchPending = true;
                m_state.branchTarget = fp.branchTarget;
                m_state.branchDelay = 1;
            }
            return;
        case L_IBLTZ:
            if (static_cast<int16_t>(readBranchVi(fp.lViS)) < 0)
            {
                m_state.branchPending = true;
                m_state.branchTarget = fp.branchTarget;
                m_state.branchDelay = 1;
            }
            return;
        case L_IBGTZ:
            if (static_cast<int16_t>(readBranchVi(fp.lViS)) > 0)
            {
                m_state.branchPending = true;
                m_state.branchTarget = fp.branchTarget;
                m_state.branchDelay = 1;
            }
            return;
        case L_IBLEZ:
            if (static_cast<int16_t>(readBranchVi(fp.lViS)) <= 0)
            {
                m_state.branchPending = true;
                m_state.branchTarget = fp.branchTarget;
                m_state.branchDelay = 1;
            }
            return;
        case L_IBGEZ:
            if (static_cast<int16_t>(readBranchVi(fp.lViS)) >= 0)
            {
                m_state.branchPending = true;
                m_state.branchTarget = fp.branchTarget;
                m_state.branchDelay = 1;
            }
            return;
        case L_ILW:
        {
            const uint32_t addr = (static_cast<uint32_t>(m_state.vi[fp.lViS] + fp.imm) * 16u) & dataMask;
            if (addr + 16u <= dataSize && fp.lViT != 0u)
            {
                uint32_t v;
                std::memcpy(&v, vuData + addr + fp.lComp * 4u, 4);
                m_state.vi[fp.lViT] = static_cast<int32_t>(static_cast<int16_t>(v & 0xFFFFu));
            }
            return;
        }
        case L_ISW:
        {
            const uint32_t addr = (static_cast<uint32_t>(m_state.vi[fp.lViS] + fp.imm) * 16u) & dataMask;
            if (addr + 16u <= dataSize)
            {
                const uint32_t val = static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lViT] & 0xFFFF));
                const uint32_t words[4] = {val, val, val, val};
                queueStore(addr, words, fp.lDest);
            }
            return;
        }
        case L_MTIR:
            if (fp.lViT != 0u)
            {
                uint32_t fval;
                std::memcpy(&fval, &m_state.vf[fp.lVfS][fp.lComp], 4);
                m_state.vi[fp.lViT] = static_cast<int32_t>(static_cast<int16_t>(fval & 0xFFFFu));
            }
            return;
        case L_MFIR:
            if (fp.lWriteReg != 0u)
            {
                const int32_t val = static_cast<int32_t>(static_cast<int16_t>(m_state.vi[fp.lViS] & 0xFFFF));
                const __m128 v = _mm_castsi128_ps(_mm_set1_epi32(val));
                queueLowerVf(v, vecIsDirty(v));
            }
            return;
        case L_ILWR:
        {
            const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lViS])) * 16u) & dataMask;
            if (addr + 16u <= dataSize && fp.lViT != 0u)
            {
                uint32_t v;
                std::memcpy(&v, vuData + addr + fp.lComp * 4u, 4);
                m_state.vi[fp.lViT] = static_cast<int32_t>(static_cast<int16_t>(v & 0xFFFFu));
            }
            return;
        }
        case L_ISWR:
        {
            const uint32_t addr = (static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lViS])) * 16u) & dataMask;
            if (addr + 16u <= dataSize)
            {
                const uint32_t val = static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lViT] & 0xFFFF));
                const uint32_t words[4] = {val, val, val, val};
                queueStore(addr, words, fp.lDest);
            }
            return;
        }
        case L_MFP:
            if (fp.lWriteReg != 0u)
            {
                const __m128 pv = _mm_set1_ps(m_state.p);
                queueLowerVf(pv, vecIsDirty(pv));
            }
            return;
        case L_XTOP:
            if (fp.lViT != 0u)
                m_state.vi[fp.lViT] = static_cast<int32_t>(m_state.top & 0x3FFu);
            return;
        case L_XITOP:
            if (fp.lViT != 0u)
                m_state.vi[fp.lViT] = static_cast<int32_t>(m_state.itop & 0x3FFu);
            return;
        case L_XGKICK:
            startXgkick(static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lViS])));
            return;
        case L_FCEQ:
            m_state.vi[1] = ((m_state.clip & 0xFFFFFFu) == static_cast<uint32_t>(fp.imm)) ? 1 : 0;
            return;
        case L_FCSET:
            queueFcsetFast(static_cast<uint32_t>(fp.imm));
            return;
        case L_FCAND:
            m_state.vi[1] = ((m_state.clip & static_cast<uint32_t>(fp.imm)) != 0u) ? 1 : 0;
            return;
        case L_FCOR:
            m_state.vi[1] = ((m_state.clip | static_cast<uint32_t>(fp.imm)) == 0xFFFFFFu) ? 1 : 0;
            return;
        case L_FSEQ:
            if (fp.lViT != 0u)
                m_state.vi[fp.lViT] = ((m_state.status & 0xFFFu) == static_cast<uint32_t>(fp.imm)) ? 1 : 0;
            return;
        case L_FSSET:
            queueFssetFast(static_cast<uint16_t>(fp.imm));
            return;
        case L_FSAND:
            if (fp.lViT != 0u)
                m_state.vi[fp.lViT] = static_cast<int32_t>((m_state.status & 0xFFFu) & static_cast<uint32_t>(fp.imm));
            return;
        case L_FSOR:
            if (fp.lViT != 0u)
                m_state.vi[fp.lViT] = static_cast<int32_t>((m_state.status & 0xFFFu) | static_cast<uint32_t>(fp.imm));
            return;
        case L_FMEQ:
            if (fp.lViT != 0u)
                m_state.vi[fp.lViT] = ((m_state.mac & 0xFFFFu) == static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lViS]))) ? 1 : 0;
            return;
        case L_FMAND:
            if (fp.lViT != 0u)
                m_state.vi[fp.lViT] = static_cast<int32_t>(m_state.mac & static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lViS])));
            return;
        case L_FMOR:
            if (fp.lViT != 0u)
                m_state.vi[fp.lViT] = static_cast<int32_t>(m_state.mac | static_cast<uint32_t>(static_cast<uint16_t>(m_state.vi[fp.lViS])));
            return;
        case L_FCGET:
            if (fp.lViT != 0u)
                m_state.vi[fp.lViT] = static_cast<int32_t>(m_state.clip & 0x0FFFu);
            return;
        case L_DIV:
        {
            const float num = vuFastNorm1(m_state.vf[fp.lVfS][fp.lComp]);
            const float den = vuFastNorm1(m_state.vf[fp.lVfT][fp.lFtf]);
            uint32_t statusDi = 0u;
            float result = 0.0f;
            if (den == 0.0f)
            {
                statusDi = (num == 0.0f) ? 0x10u : 0x20u;
                result = (std::signbit(num) != std::signbit(den))
                             ? -std::numeric_limits<float>::max()
                             : std::numeric_limits<float>::max();
            }
            else
            {
                result = num / den;
            }
            queueQ(result, 7u, statusDi);
            return;
        }
        case L_SQRT:
        {
            const float val = vuFastNorm1(m_state.vf[fp.lVfT][fp.lFtf]);
            queueQ(std::sqrt(std::fabs(val)), 7u, val < 0.0f ? 0x10u : 0u);
            return;
        }
        case L_RSQRT:
        {
            const float num = vuFastNorm1(m_state.vf[fp.lVfS][fp.lComp]);
            const float radicand = vuFastNorm1(m_state.vf[fp.lVfT][fp.lFtf]);
            const float den = std::sqrt(std::fabs(radicand));
            uint32_t statusDi = radicand < 0.0f ? 0x10u : 0u;
            float result = 0.0f;
            if (den != 0.0f)
            {
                result = num / den;
            }
            else
            {
                statusDi = (num == 0.0f) ? 0x10u : 0x20u;
                result = std::signbit(num)
                             ? -std::numeric_limits<float>::max()
                             : std::numeric_limits<float>::max();
            }
            queueQ(result, 13u, statusDi);
            return;
        }
        case L_RNEXT:
        {
            const uint32_t x = (m_state.r >> 4) & 1u;
            const uint32_t y = (m_state.r >> 22) & 1u;
            m_state.r = (((m_state.r << 1) ^ x ^ y) & 0x007FFFFFu) | 0x3F800000u;
            if (fp.lWriteReg != 0u)
            {
                float value = 0.0f;
                std::memcpy(&value, &m_state.r, sizeof(value));
                queueLowerVf(_mm_set1_ps(value));
            }
            return;
        }
        case L_RGET:
            if (fp.lWriteReg != 0u)
            {
                float value = 0.0f;
                std::memcpy(&value, &m_state.r, sizeof(value));
                queueLowerVf(_mm_set1_ps(value));
            }
            return;
        case L_RINIT:
        {
            uint32_t bits = 0u;
            std::memcpy(&bits, &m_state.vf[fp.lVfS][fp.lComp], sizeof(bits));
            m_state.r = 0x3F800000u | (bits & 0x007FFFFFu);
            return;
        }
        case L_RXOR:
        {
            uint32_t bits = 0u;
            std::memcpy(&bits, &m_state.vf[fp.lVfS][fp.lComp], sizeof(bits));
            m_state.r = 0x3F800000u | ((m_state.r ^ bits) & 0x007FFFFFu);
            return;
        }
        case L_ESADD:
        {
            const float x = vuFastNorm1(m_state.vf[fp.lVfS][0]);
            const float y = vuFastNorm1(m_state.vf[fp.lVfS][1]);
            const float z = vuFastNorm1(m_state.vf[fp.lVfS][2]);
            queueP(x * x + y * y + z * z, 11u);
            return;
        }
        case L_ERSADD:
        {
            const float x = vuFastNorm1(m_state.vf[fp.lVfS][0]);
            const float y = vuFastNorm1(m_state.vf[fp.lVfS][1]);
            const float z = vuFastNorm1(m_state.vf[fp.lVfS][2]);
            const float sum = x * x + y * y + z * z;
            queueP(sum != 0.0f ? 1.0f / sum : sum, 18u);
            return;
        }
        case L_ELENG:
        {
            const float x = vuFastNorm1(m_state.vf[fp.lVfS][0]);
            const float y = vuFastNorm1(m_state.vf[fp.lVfS][1]);
            const float z = vuFastNorm1(m_state.vf[fp.lVfS][2]);
            queueP(std::sqrt(x * x + y * y + z * z), 18u);
            return;
        }
        case L_ERLENG:
        {
            const float x = vuFastNorm1(m_state.vf[fp.lVfS][0]);
            const float y = vuFastNorm1(m_state.vf[fp.lVfS][1]);
            const float z = vuFastNorm1(m_state.vf[fp.lVfS][2]);
            const float len = std::sqrt(x * x + y * y + z * z);
            queueP(len != 0.0f ? 1.0f / len : len, 24u);
            return;
        }
        case L_ESUM:
        {
            const float sum = vuFastNorm1(m_state.vf[fp.lVfS][0]) +
                              vuFastNorm1(m_state.vf[fp.lVfS][1]) +
                              vuFastNorm1(m_state.vf[fp.lVfS][2]) +
                              vuFastNorm1(m_state.vf[fp.lVfS][3]);
            queueP(sum, 12u);
            return;
        }
        case L_ESQRT:
        {
            const float value = vuFastNorm1(m_state.vf[fp.lVfS][fp.lComp]);
            queueP(value >= 0.0f ? std::sqrt(value) : value, 12u);
            return;
        }
        case L_ERSQRT:
        {
            const float value = vuFastNorm1(m_state.vf[fp.lVfS][fp.lComp]);
            float result = value;
            if (result >= 0.0f)
            {
                result = std::sqrt(result);
                if (result != 0.0f)
                    result = 1.0f / result;
            }
            queueP(result, 18u);
            return;
        }
        case L_ERCPR:
        {
            const float value = vuFastNorm1(m_state.vf[fp.lVfS][fp.lComp]);
            queueP(value != 0.0f ? 1.0f / value : value, 12u);
            return;
        }
        case L_WAITQ:
        case L_WAITP:
            return;
        default:
        {
            drainFlagRingToPipeline();
            float oldVf[4]{};
            if (fp.lVfT != 0u)
                std::memcpy(oldVf, m_state.vf[fp.lVfT], sizeof(oldVf));
            execLower(fp.lower, vuData, dataSize, gs, memory, fp.upper);
            if (fp.lVfT != 0u)
            {
                const __m128 newVf = _mm_loadu_ps(m_state.vf[fp.lVfT]);
                std::memcpy(m_state.vf[fp.lVfT], oldVf, sizeof(oldVf));
                if (fp.lWriteReg != 0u)
                    queueLowerVf(newVf, vecIsDirty(newVf));
            }
            cachedINorm = normalizeOperand(m_state.i);
            cachedQNorm = normalizeOperand(m_state.q);
            m_state.vf[0][0] = 0.0f;
            m_state.vf[0][1] = 0.0f;
            m_state.vf[0][2] = 0.0f;
            m_state.vf[0][3] = 1.0f;
            m_state.vi[0] = 0;
            return;
        }
        }
    };

    auto calcFastReady = [&](const FastVuPair &fp) -> uint64_t
    {
        uint64_t ready = m_cycle;
        if (m_cycle < m_maxVfReadyCycle && fp.vfReadCount != 0u)
        {
            auto checkOne = [&](uint32_t idx)
            {
                const uint8_t lanes = fp.vfReadLanes[idx];
                const uint64_t *vfR = m_vfReady[fp.vfReadReg[idx]].data();
                if (lanes == 0xFu)
                {
                    const uint64_t m01 = vfR[0] > vfR[1] ? vfR[0] : vfR[1];
                    const uint64_t m23 = vfR[2] > vfR[3] ? vfR[2] : vfR[3];
                    const uint64_t mAll = m01 > m23 ? m01 : m23;
                    if (mAll > ready) ready = mAll;
                }
                else
                {
                    if ((lanes & 0x8u) && vfR[0] > ready) ready = vfR[0];
                    if ((lanes & 0x4u) && vfR[1] > ready) ready = vfR[1];
                    if ((lanes & 0x2u) && vfR[2] > ready) ready = vfR[2];
                    if ((lanes & 0x1u) && vfR[3] > ready) ready = vfR[3];
                }
            };
            checkOne(0u);
            if (fp.vfReadCount > 1u)
            {
                checkOne(1u);
                if (fp.vfReadCount > 2u)
                {
                    checkOne(2u);
                    if (fp.vfReadCount > 3u)
                        checkOne(3u);
                }
            }
        }
        if (fp.viReadMask != 0u && m_cycle < m_maxViReadyCycle)
        {
            uint32_t viMask = fp.viReadMask;
            while (viMask != 0u)
            {
                const uint32_t reg = static_cast<uint32_t>(std::countr_zero(viMask));
                viMask &= viMask - 1u;
                if (m_viReady[reg] > ready)
                    ready = m_viReady[reg];
            }
        }
        if (fp.uAccRead != 0u && m_cycle < m_maxAccReadyCycle)
        {
            const uint8_t lanes = fp.uAccRead;
            if ((lanes & 0x8u) && m_accReady[0] > ready) ready = m_accReady[0];
            if ((lanes & 0x4u) && m_accReady[1] > ready) ready = m_accReady[1];
            if ((lanes & 0x2u) && m_accReady[2] > ready) ready = m_accReady[2];
            if ((lanes & 0x1u) && m_accReady[3] > ready) ready = m_accReady[3];
        }
        if (fp.hazardFlags != 0u)
        {
            if ((fp.hazardFlags & 0x01u) && m_fdiv.valid && m_fdiv.readyCycle > ready)
                ready = m_fdiv.readyCycle;
            if ((fp.hazardFlags & 0x02u) && m_efuResourceReady > ready)
                ready = m_efuResourceReady;
            if (fp.hazardFlags & 0x04u)
            {
                for (const ScalarPipelineEntry &entry : m_efu)
                    if (entry.valid && entry.readyCycle > ready)
                        ready = entry.readyCycle;
            }
            if ((fp.hazardFlags & 0x08u) && m_xgkick.active && m_cycle + 1u > ready)
                ready = m_cycle + 1u;
        }
        return ready;
    };

    while (m_cycle < budgetEnd && !m_stopRequested)
    {
        if (m_state.pc + 8u > codeSize)
            break;
        const uint32_t pairIndex = m_state.pc >> 3;
        const FastVuPair &fp = fastPairs[pairIndex];
        if (fp.ctrlFlags & kCtrlReserved)
        {
            const DecodedInstructionPair &decoded = m_decodedCodeCache[pairIndex];
            reportReservedInstruction(decoded.upperUsage.reserved, decoded.upperUsage.reserved ? fp.upper : fp.lower);
            break;
        }

        uint32_t activeVfMask = pendingVfMask;
        if (m_vfActiveMask != 0u)
        {
            for (uint32_t m = m_vfActiveMask; m != 0u; m &= m - 1u)
                activeVfMask |= (1u << m_vfWritePipeline[std::countr_zero(m)].reg);
        }
        if (((fp.vfReadRegMask32 & activeVfMask) != 0u) ||
            (fp.viReadMask != 0u && m_cycle < m_maxViReadyCycle) ||
            (fp.uAccRead != 0u && m_cycle < m_maxAccReadyCycle) ||
            fp.hazardFlags != 0u)
        {
            auto beforeAdvanceTo = [&](uint64_t targetC)
            {
                const bool hadFdiv = m_fdiv.valid;
                const bool accAllClean = (!pendingAccDirty && m_pendingAccLanes == 0xFu);
                if ((ringDirtyU | ringDirtyL | m_vfActiveMask) != 0u || pendingAccDirty)
                {
                    for (uint32_t m = ringDirtyU; m != 0u; m &= m - 1u)
                        vfDirtyMask |= (1u << m_vfRing[std::countr_zero(m)].uReg);
                    for (uint32_t m = ringDirtyL; m != 0u; m &= m - 1u)
                        vfDirtyMask |= (1u << m_vfRing[std::countr_zero(m)].lReg);
                    for (uint32_t m = m_vfActiveMask; m != 0u; m &= m - 1u)
                        vfDirtyMask |= (1u << m_vfWritePipeline[std::countr_zero(m)].reg);
                    if (pendingAccDirty)
                        accDirty = true;
                }
                if (flagRingMask != 0u)
                {
                    if (m_flagActiveMask != 0u)
                        drainFlagRingToPipeline();
                    else
                        commitFlagRingUpTo(targetC);
                }
                advanceTo(targetC);
                ringDirtyU &= m_vfRingMask;
                ringDirtyL &= m_vfRingMask;
                for (uint32_t s = 0u; s < 8u; ++s)
                    if ((m_vfRingMask & (1u << s)) == 0u)
                        ringSlotMask[s] = 0u;
                const __m128i m0 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(ringSlotMask));
                const __m128i m1 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(ringSlotMask + 4));
                __m128i mAll = _mm_or_si128(m0, m1);
                mAll = _mm_or_si128(mAll, _mm_srli_si128(mAll, 8));
                mAll = _mm_or_si128(mAll, _mm_srli_si128(mAll, 4));
                pendingVfMask = static_cast<uint32_t>(_mm_cvtsi128_si32(mAll));
                if (m_pendingAccLanes == 0u)
                {
                    pendingAccDirty = false;
                    if (accAllClean)
                        accDirty = false;
                }
                if (hadFdiv && !m_fdiv.valid)
                    cachedQNorm = m_state.q;
            };
            for (;;)
            {
                const uint64_t readyCycle = calcFastReady(fp);
                if (readyCycle <= m_cycle)
                    break;
                if (readyCycle >= budgetEnd)
                {
                    beforeAdvanceTo(budgetEnd);
                    break;
                }
                beforeAdvanceTo(readyCycle);
            }
            if (m_cycle >= budgetEnd)
                break;
        }

        const uint8_t writtenVi = fp.writtenVi;
        const int32_t oldVi = writtenVi != 0u ? m_state.vi[writtenVi] : 0;

        execUpperFast(fp);
        if (fp.lKind != L_NOP)
        {
            if (fp.lKind == L_LOI)
            {
                m_state.i = fp.loiImm;
                cachedINorm = normalizeOperand(fp.loiImm);
            }
            else
                execLowerFast(fp);
        }

        m_viBranchBackupValid = false;

        if (writtenVi != 0u)
        {
            if (fp.ctrlFlags & kCtrlViLatGt1)
            {
                const int32_t newVi = m_state.vi[writtenVi];
                m_state.vi[writtenVi] = oldVi;
                queueViWrite(writtenVi, newVi, fp.viLat);
            }
            else if (m_viActiveMask != 0u)
            {
                m_viLatestWrite[writtenVi] = ++m_nextWriteSequence;
            }
            const uint64_t viReady = m_cycle + fp.viLat;
            if (viReady > m_maxViReadyCycle)
                m_maxViReadyCycle = viReady;
            m_viReady[writtenVi] = viReady;
            if (fp.ctrlFlags & kCtrlDelaysBranch)
                recordViWriteForBranch(writtenVi, oldVi);
        }

        if (fp.uWriteReg != 0u)
        {
            const uint64_t readyCycle = m_cycle + kFmacLatency;
            if (readyCycle > m_maxVfReadyCycle)
                m_maxVfReadyCycle = readyCycle;
            uint64_t *vfR = m_vfReady[fp.uWriteReg].data();
            if (fp.uWriteLanes == 0xFu)
            {
                const __m128i rc = _mm_set1_epi64x(static_cast<long long>(readyCycle));
                _mm_storeu_si128(reinterpret_cast<__m128i *>(vfR), rc);
                _mm_storeu_si128(reinterpret_cast<__m128i *>(vfR + 2), rc);
            }
            else
            {
                if (fp.uWriteLanes & 0x8u) vfR[0] = readyCycle;
                if (fp.uWriteLanes & 0x4u) vfR[1] = readyCycle;
                if (fp.uWriteLanes & 0x2u) vfR[2] = readyCycle;
                if (fp.uWriteLanes & 0x1u) vfR[3] = readyCycle;
            }
        }
        if (fp.lWriteReg != 0u)
        {
            const uint64_t readyCycle = m_cycle + fp.lWriteLat;
            if (readyCycle > m_maxVfReadyCycle)
                m_maxVfReadyCycle = readyCycle;
            uint64_t *vfR = m_vfReady[fp.lWriteReg].data();
            if (fp.lWriteLanes == 0xFu)
            {
                const __m128i rc = _mm_set1_epi64x(static_cast<long long>(readyCycle));
                _mm_storeu_si128(reinterpret_cast<__m128i *>(vfR), rc);
                _mm_storeu_si128(reinterpret_cast<__m128i *>(vfR + 2), rc);
            }
            else
            {
                if (fp.lWriteLanes & 0x8u) vfR[0] = readyCycle;
                if (fp.lWriteLanes & 0x4u) vfR[1] = readyCycle;
                if (fp.lWriteLanes & 0x2u) vfR[2] = readyCycle;
                if (fp.lWriteLanes & 0x1u) vfR[3] = readyCycle;
            }
        }
        if (fp.uAccWrite != 0u)
        {
            const uint64_t readyCycle = m_cycle + kAccForwardLatency;
            if (readyCycle > m_maxAccReadyCycle)
                m_maxAccReadyCycle = readyCycle;
            if (fp.uAccWrite == 0xFu)
            {
                const __m128i rc = _mm_set1_epi64x(static_cast<long long>(readyCycle));
                _mm_storeu_si128(reinterpret_cast<__m128i *>(m_accReady.data()), rc);
                _mm_storeu_si128(reinterpret_cast<__m128i *>(m_accReady.data() + 2), rc);
            }
            else
            {
                if (fp.uAccWrite & 0x8u) m_accReady[0] = readyCycle;
                if (fp.uAccWrite & 0x4u) m_accReady[1] = readyCycle;
                if (fp.uAccWrite & 0x2u) m_accReady[2] = readyCycle;
                if (fp.uAccWrite & 0x1u) m_accReady[3] = readyCycle;
            }
        }

        uint32_t nextPc = m_state.pc + 8u;
        if (nextPc >= codeSize)
            nextPc = 0u;
        m_state.pc = nextPc;

        if (m_state.branchPending)
        {
            if (m_state.branchDelay == 0u)
            {
                m_state.pc = m_state.branchTarget;
                m_state.branchPending = false;
            }
            else
            {
                --m_state.branchDelay;
            }
        }

        if (m_state.haltAfterDelaySlot)
        {
            m_state.stoppedByD = m_pendingHaltD;
            m_state.stoppedByT = m_pendingHaltT;
            programEnded = true;
        }
        else if (m_state.ebit)
        {
            programEnded = true;
        }
        else if (fp.ctrlFlags & (kCtrlHalt | kCtrlEBit))
        {
            const bool dHalt = (fp.dBit != 0u) && m_state.dBitEnabled;
            const bool tHalt = (fp.tBit != 0u) && m_state.tBitEnabled;
            const bool haltBit = dHalt || tHalt;
            const bool haltBranch = haltBit && ((fp.ctrlFlags & kCtrlIsBranch) != 0u);
            if (haltBit && !haltBranch)
            {
                m_state.stoppedByD = dHalt;
                m_state.stoppedByT = tHalt;
                programEnded = true;
            }
            else if (fp.ctrlFlags & kCtrlEBit)
            {
                m_state.ebit = true;
            }
            else if (haltBranch)
            {
                m_state.haltAfterDelaySlot = true;
                m_pendingHaltD = dHalt;
                m_pendingHaltT = tHalt;
            }
        }

        ++m_cycle;
        m_state.cycles = m_cycle;
        if (m_pendingAccLanes != 0u && m_cycle >= m_pendingAccReadyCycle)
        {
            vuStoreDestVec(m_state.acc, _mm_load_ps(m_pendingAccVal), m_pendingAccLanes);
            if (pendingAccDirty)
                accDirty = true;
            else if (m_pendingAccLanes == 0xFu)
                accDirty = false;
            pendingAccDirty = false;
            m_pendingAccLanes = 0u;
        }
        if (m_vfRingMask != 0u)
        {
            const uint32_t slotIdx = static_cast<uint32_t>(m_cycle & 7u);
            const uint8_t slotBit = static_cast<uint8_t>(1u << slotIdx);
            if (m_vfRingMask & slotBit)
            {
                PendingVfRingSlot &slot = m_vfRing[slotIdx];
                if (slot.readyCycle <= m_cycle)
                {
                    if (slot.uReg != 0u)
                    {
                        vuStoreDestVec(m_state.vf[slot.uReg], _mm_load_ps(slot.uVal), slot.uMask);
                        if (ringDirtyU & slotBit)
                            vfDirtyMask |= (1u << slot.uReg);
                        else if (slot.uMask == 0xFu)
                            vfDirtyMask &= ~(1u << slot.uReg);
                        slot.uReg = 0u;
                        slot.uMask = 0u;
                    }
                    if (slot.lReg != 0u)
                    {
                        vuStoreDestVec(m_state.vf[slot.lReg], _mm_load_ps(slot.lVal), slot.lMask);
                        if (ringDirtyL & slotBit)
                            vfDirtyMask |= (1u << slot.lReg);
                        else if (slot.lMask == 0xFu)
                            vfDirtyMask &= ~(1u << slot.lReg);
                        slot.lReg = 0u;
                        slot.lMask = 0u;
                    }
                    ringDirtyU &= static_cast<uint8_t>(~slotBit);
                    ringDirtyL &= static_cast<uint8_t>(~slotBit);
                    m_vfRingMask &= static_cast<uint8_t>(~slotBit);
                    ringSlotMask[slotIdx] = 0u;
                    const __m128i m0 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(ringSlotMask));
                    const __m128i m1 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(ringSlotMask + 4));
                    __m128i mAll = _mm_or_si128(m0, m1);
                    mAll = _mm_or_si128(mAll, _mm_srli_si128(mAll, 8));
                    mAll = _mm_or_si128(mAll, _mm_srli_si128(mAll, 4));
                    pendingVfMask = static_cast<uint32_t>(_mm_cvtsi128_si32(mAll));
                }
            }
        }
        m_lastRingCommittedCycle = m_cycle;
        if (flagRingMask != 0u)
        {
            const uint32_t fSlotIdx = static_cast<uint32_t>(m_cycle & 7u);
            const uint8_t fSlotBit = static_cast<uint8_t>(1u << fSlotIdx);
            if (flagRingMask & fSlotBit)
            {
                FastFlagSlot &f = flagRing[fSlotIdx];
                if (f.readyCycle <= m_cycle)
                {
                    applyFlagSlot(f);
                    flagRingMask &= static_cast<uint8_t>(~fSlotBit);
                }
            }
        }
        if ((m_flagActiveMask != 0u && m_cycle >= m_nextFlagCommitCycle) ||
            m_cycle >= fastCache.nextSlowCommitCycle)
        {
            const bool fdivWasValid = m_fdiv.valid;
            for (uint32_t m = m_vfActiveMask; m != 0u; m &= m - 1u)
                vfDirtyMask |= (1u << m_vfWritePipeline[std::countr_zero(m)].reg);
            commitReadyPipelines();
            if (fdivWasValid && !m_fdiv.valid)
                cachedQNorm = m_state.q;
        }
        if (m_xgkick.active)
            progressXgkick();
        if (programEnded)
            break;
    }
    if (flagRingMask != 0u)
    {
        if (programEnded && m_flagActiveMask == 0u)
            commitFlagRingUpTo(~0ull);
        else
            drainFlagRingToPipeline();
    }
}

void VU1Interpreter::run(uint8_t *vuCode, uint32_t codeSize,
                         uint8_t *vuData, uint32_t dataSize,
                         GS &gs, PS2Memory *memory, uint32_t maxCycles)
{
    m_activeVuData = vuData;
    m_activeVuDataSize = dataSize;
    m_activeGs = &gs;
    m_activeMemory = memory;

    const bool trackedCode = memory != nullptr &&
                             ((m_unit == Unit::VU1 && vuCode == memory->getVU1Code()) ||
                              (m_unit == Unit::VU0 && vuCode == memory->getVU0Code()));
    VuFastExecCache &fastCache = ensureFastExecCache();
    uint32_t pairCount = 0u;
    const uint32_t pcMask = microAddressMask();
    if (trackedCode)
    {
        const uint64_t generation = m_unit == Unit::VU1 ? memory->getVU1CodeGeneration() : memory->getVU0CodeGeneration();
        if (!m_decodedCodeCacheValid ||
            m_cachedVuCode != vuCode ||
            m_cachedMemory != memory ||
            m_cachedCodeSize != codeSize ||
            m_cachedCodeGeneration != generation ||
            fastCache.codePtr != vuCode ||
            fastCache.memPtr != memory ||
            fastCache.gen != generation)
        {
            rebuildDecodedCodeCache(vuCode, codeSize, memory, generation);
        }
        pairCount = std::min<uint32_t>(codeSize / 8u, kMaxDecodedPairs);
        if (m_unit == Unit::VU0 || pairCount == 0u)
        {
            m_codeReadsMacStatus = true;
        }
        else
        {
            const bool pow2Pairs = (pairCount & (pairCount - 1u)) == 0u;
            const auto wrapPair = [pairCount, pow2Pairs](uint32_t idx) -> uint32_t {
                return pow2Pairs ? (idx & (pairCount - 1u)) : (idx % pairCount);
            };
            const uint32_t startPair = wrapPair(m_state.pc / 8u);
            uint8_t &cached = fastCache.entryReadsMacStatus[startPair];
            if (cached == 0u)
            {
                const bool programHasFlags = fastCache.programHasFlagRead;
                bool reads = false;
                bool sawExit = false;
                uint32_t reason = 0u; // 1=FS/FM, 2=JR/JALR, 3=noExit
                uint64_t visited[32] = {};
                uint16_t queue[2048];
                uint32_t qHead = 0, qTail = 0;
                auto enqueue = [&](uint32_t idx) {
                    idx = wrapPair(idx);
                    const uint64_t bit = 1ull << (idx & 63u);
                    if ((visited[idx >> 6] & bit) == 0ull)
                    {
                        visited[idx >> 6] |= bit;
                        queue[qTail++] = static_cast<uint16_t>(idx);
                    }
                };
                enqueue(startPair);
                while (qHead < qTail && !reads)
                {
                    const uint32_t p = queue[qHead++];
                    const auto &d = m_decodedCodeCache[p];
                    if (!d.iBit)
                    {
                        const uint8_t lop = static_cast<uint8_t>((d.lower >> 25) & 0x7Fu);
                        if (lop >= 0x14u && lop <= 0x1Bu)
                        {
                            reads = true;
                            reason = 1u;
                            break;
                        }
                        if (programHasFlags && (lop == 0x24u || lop == 0x25u))
                        {
                            reads = true;
                            reason = 2u;
                            break;
                        }
                        if (d.eBit)
                        {
                            sawExit = true;
                            // Check delay slot only, do not continue past E-bit
                            const uint32_t ds = wrapPair(p + 1u);
                            const auto &dd = m_decodedCodeCache[ds];
                            if (!dd.iBit)
                            {
                                const uint8_t dlop = static_cast<uint8_t>((dd.lower >> 25) & 0x7Fu);
                                if (dlop >= 0x14u && dlop <= 0x1Bu) { reads = true; reason = 1u; }
                                else if (programHasFlags && (dlop == 0x24u || dlop == 0x25u)) { reads = true; reason = 2u; }
                            }
                            continue;
                        }
                        if (lop == 0x20u || lop == 0x21u || (lop >= 0x28u && lop <= 0x2Fu))
                        {
                            int32_t imm11 = static_cast<int32_t>(d.lower & 0x7FFu);
                            if (imm11 & 0x400) imm11 |= ~0x7FF;
                            const int32_t targetRaw = static_cast<int32_t>(p + 1u) + imm11;
                            const uint32_t target = wrapPair(static_cast<uint32_t>(targetRaw >= 0 ? targetRaw : (targetRaw % static_cast<int32_t>(pairCount) + static_cast<int32_t>(pairCount))));
                            enqueue(target);
                            // Check delay slot
                            const uint32_t ds = wrapPair(p + 1u);
                            const auto &dd = m_decodedCodeCache[ds];
                            if (!dd.iBit)
                            {
                                const uint8_t dlop = static_cast<uint8_t>((dd.lower >> 25) & 0x7Fu);
                                if (dlop >= 0x14u && dlop <= 0x1Bu)
                                {
                                    reads = true;
                                    reason = 1u;
                                    break;
                                }
                                if (programHasFlags && (dlop == 0x24u || dlop == 0x25u))
                                {
                                    reads = true;
                                    reason = 2u;
                                    break;
                                }
                            }
                            if (lop != 0x20u) // BAL or conditional branch also continues at p+2
                                enqueue(p + 2u);
                            continue;
                        }
                    }
                    else if (d.eBit)
                    {
                        sawExit = true;
                        const uint32_t ds = wrapPair(p + 1u);
                        const auto &dd = m_decodedCodeCache[ds];
                        if (!dd.iBit)
                        {
                            const uint8_t dlop = static_cast<uint8_t>((dd.lower >> 25) & 0x7Fu);
                            if (dlop >= 0x14u && dlop <= 0x1Bu) { reads = true; reason = 1u; }
                            else if (programHasFlags && (dlop == 0x24u || dlop == 0x25u)) { reads = true; reason = 2u; }
                        }
                        continue;
                    }
                    enqueue(p + 1u);
                }
                if (!sawExit)
                {
                    reads = true;
                }
                cached = reads ? 2u : 1u;
            }
            m_codeReadsMacStatus = (cached == 2u);
        }
    }
    else
    {
        m_codeReadsMacStatus = true;
    }

#if defined(_MSC_VER) || defined(__SSE__)
    const unsigned int prevMxcsr = _mm_getcsr();
    constexpr unsigned int kVuMxcsrMask = 0xE040u; // RTZ (0x6000) | FTZ (0x8000) | DAZ (0x0040)
    const unsigned int wantMxcsr = m_codeReadsMacStatus ? 0x6000u : 0xE040u;
    if ((prevMxcsr & kVuMxcsrMask) != wantMxcsr)
        _mm_setcsr((prevMxcsr & ~kVuMxcsrMask) | wantMxcsr);
#else
    const int previousRoundingMode = std::fegetround();
    const bool useVuRounding = std::fesetround(FE_TOWARDZERO) == 0;
#endif

    const uint64_t startCycle = m_cycle;
    const uint64_t budgetEnd = m_cycle + maxCycles;
    bool programEnded = false;
    commitReadyPipelines();

    if (trackedCode && ((m_state.pc & 7u) == 0u) && pairCount > 0u && codeSize <= kMaxDecodedPairs * 8u &&
        vuData != nullptr && dataSize >= 16u && ((dataSize & (dataSize - 1u)) == 0u))
    {
        m_state.vf[0][0] = 0.0f;
        m_state.vf[0][1] = 0.0f;
        m_state.vf[0][2] = 0.0f;
        m_state.vf[0][3] = 1.0f;
        m_state.vi[0] = 0;

#ifdef _WIN32
        const bool canJit = ((m_unit == Unit::VU1 || m_unit == Unit::VU0) && !m_state.dBitEnabled && !m_state.tBitEnabled &&
            !m_state.branchPending && !m_state.haltAfterDelaySlot && !m_state.ebit &&
            !m_fdiv.valid && !m_xgkick.active &&
            m_efuActiveMask == 0u && m_vfActiveMask == 0u && m_viActiveMask == 0u &&
            m_accActiveMask == 0u && m_flagActiveMask == 0u && m_storeActiveMask == 0u &&
            m_vfRingMask == 0u && m_pendingAccLanes == 0u &&
            (budgetEnd - m_cycle) >= 4096ull);
        if (canJit)
            fastCache.runJitLoop(*this, vuData, dataSize, codeSize, m_codeReadsMacStatus, budgetEnd, programEnded);
        if (!programEnded && m_cycle < budgetEnd && !m_stopRequested)
        {
            if (!m_codeReadsMacStatus)
                runFastLoopImpl<false>(vuCode, codeSize, vuData, dataSize, gs, memory, budgetEnd, programEnded);
            else
                runFastLoopImpl<true>(vuCode, codeSize, vuData, dataSize, gs, memory, budgetEnd, programEnded);
        }
#else
        if (!programEnded && m_cycle < budgetEnd && !m_stopRequested)
        {
            if (!m_codeReadsMacStatus)
                runFastLoopImpl<false>(vuCode, codeSize, vuData, dataSize, gs, memory, budgetEnd, programEnded);
            else
                runFastLoopImpl<true>(vuCode, codeSize, vuData, dataSize, gs, memory, budgetEnd, programEnded);
        }
#endif
    }
    else
    {
        DecodedInstructionPair fallbackDecoded{};
        while (m_cycle < budgetEnd && !m_stopRequested)
        {
            if (m_state.pc + 8u > codeSize)
                break;

            const uint32_t pairIndex = m_state.pc >> 3;
            const bool canUseCache = trackedCode && ((m_state.pc & 7u) == 0u) && (pairIndex < kMaxDecodedPairs);
            if (!canUseCache)
                fallbackDecoded = decodeInstructionPair(vuCode, m_state.pc);
            const DecodedInstructionPair &decoded = canUseCache ? m_decodedCodeCache[pairIndex] : fallbackDecoded;
            const uint8_t pairFlags = canUseCache ? fastCache.pairFastFlags[pairIndex] : 0u;
            if (decoded.upperUsage.reserved || decoded.lowerUsage.reserved)
            {
                reportReservedInstruction(decoded.upperUsage.reserved, decoded.upperUsage.reserved ? decoded.upper : decoded.lower);
                break;
            }

            if (m_cycle < m_maxVfReadyCycle || m_cycle < m_maxViReadyCycle || m_cycle < m_maxAccReadyCycle ||
                m_fdiv.valid || m_xgkick.active ||
                decoded.lowerUsage.pipeline == PipelineEfu || decoded.lowerUsage.waitP)
            {
                uint64_t readyCycle = calculatePairReadyCycle(decoded);
                while (readyCycle > m_cycle)
                {
                    if (readyCycle >= budgetEnd)
                    {
                        advanceTo(budgetEnd);
                        break;
                    }
                    advanceTo(readyCycle);
                    readyCycle = calculatePairReadyCycle(decoded);
                }
                if (m_cycle >= budgetEnd)
                    break;
            }

            const uint8_t writtenVi = decoded.writtenVi;
            const int32_t oldVi = writtenVi != 0u ? m_state.vi[writtenVi] : 0;
            const uint8_t upperVfReg = (pairFlags & 0x01u) == 0u ? decoded.upperUsage.vfWrite.reg : 0u;
            const uint8_t upperVfLanes = decoded.upperUsage.vfWrite.lanes;
            const uint8_t lowerVfReg =
                (!decoded.iBit &&
                 (pairFlags & 0x02u) == 0u &&
                 decoded.lowerUsage.vfWrite.reg != 0u &&
                 decoded.suppressedLowerVf != decoded.lowerUsage.vfWrite.reg)
                    ? decoded.lowerUsage.vfWrite.reg
                    : 0u;
            const uint8_t lowerVfLanes = decoded.lowerUsage.vfWrite.lanes;
            const uint8_t suppressedVfReg = (!decoded.iBit && (pairFlags & 0x02u) == 0u) ? decoded.suppressedLowerVf : 0u;
            const uint8_t accWriteLanes = (pairFlags & 0x01u) == 0u ? decoded.upperUsage.accWrite : 0u;

            float oldUpperVf[4]{};
            float newUpperVf[4]{};
            float oldLowerVf[4]{};
            float newLowerVf[4]{};
            float oldSuppressedVf[4]{};
            float oldAcc[4]{};
            if (upperVfReg != 0u)
                std::memcpy(oldUpperVf, m_state.vf[upperVfReg], sizeof(oldUpperVf));
            if (lowerVfReg != 0u)
                std::memcpy(oldLowerVf, m_state.vf[lowerVfReg], sizeof(oldLowerVf));
            if (suppressedVfReg != 0u && suppressedVfReg != upperVfReg)
                std::memcpy(oldSuppressedVf, m_state.vf[suppressedVfReg], sizeof(oldSuppressedVf));
            if (accWriteLanes != 0u)
                std::memcpy(oldAcc, m_state.acc, sizeof(oldAcc));

            if (decoded.iBit)
            {
                if ((pairFlags & 0x01u) == 0u)
                {
                    execUpper(decoded.upper);
                    if (upperVfReg != 0u)
                        std::memcpy(newUpperVf, m_state.vf[upperVfReg], sizeof(newUpperVf));
                }
                float immediate = 0.0f;
                std::memcpy(&immediate, &decoded.lower, sizeof(immediate));
                m_state.i = normalizeOperand(immediate);
            }
            else
            {
                if ((pairFlags & 0x01u) == 0u)
                {
                    execUpper(decoded.upper);
                    if (upperVfReg != 0u)
                    {
                        std::memcpy(newUpperVf, m_state.vf[upperVfReg], sizeof(newUpperVf));
                        std::memcpy(m_state.vf[upperVfReg], oldUpperVf, sizeof(oldUpperVf));
                    }
                }
                if ((pairFlags & 0x02u) == 0u)
                    execLower(decoded.lower, vuData, dataSize, gs, memory, decoded.upper);
            }

            if (lowerVfReg != 0u)
            {
                std::memcpy(newLowerVf, m_state.vf[lowerVfReg], sizeof(newLowerVf));
                const uint32_t lowerVfLat = decoded.lowerUsage.vfLatency != 0u ? decoded.lowerUsage.vfLatency : decoded.lowerUsage.latency;
                if (lowerVfLat > 1u)
                {
                    std::memcpy(m_state.vf[lowerVfReg], oldLowerVf, sizeof(oldLowerVf));
                    queueVfWrite(lowerVfReg, lowerVfLanes, newLowerVf, lowerVfLat);
                }
                else if (m_vfActiveMask != 0u)
                {
                    const uint64_t seq = ++m_nextWriteSequence;
                    if (lowerVfLanes & 0x8u) m_vfLatestWrite[lowerVfReg][0] = seq;
                    if (lowerVfLanes & 0x4u) m_vfLatestWrite[lowerVfReg][1] = seq;
                    if (lowerVfLanes & 0x2u) m_vfLatestWrite[lowerVfReg][2] = seq;
                    if (lowerVfLanes & 0x1u) m_vfLatestWrite[lowerVfReg][3] = seq;
                }
            }
            if (suppressedVfReg != 0u)
            {
                std::memcpy(m_state.vf[suppressedVfReg],
                            suppressedVfReg == upperVfReg ? oldUpperVf : oldSuppressedVf,
                            sizeof(oldUpperVf));
            }
            if (upperVfReg != 0u)
            {
                const uint32_t upperVfLat = decoded.upperUsage.vfLatency != 0u ? decoded.upperUsage.vfLatency : decoded.upperUsage.latency;
                if (upperVfLat > 1u)
                {
                    std::memcpy(m_state.vf[upperVfReg], oldUpperVf, sizeof(oldUpperVf));
                    queueVfWrite(upperVfReg, upperVfLanes, newUpperVf, upperVfLat);
                }
                else
                {
                    applyDest(m_state.vf[upperVfReg], newUpperVf, upperVfLanes);
                    if (m_vfActiveMask != 0u)
                    {
                        const uint64_t seq = ++m_nextWriteSequence;
                        if (upperVfLanes & 0x8u) m_vfLatestWrite[upperVfReg][0] = seq;
                        if (upperVfLanes & 0x4u) m_vfLatestWrite[upperVfReg][1] = seq;
                        if (upperVfLanes & 0x2u) m_vfLatestWrite[upperVfReg][2] = seq;
                        if (upperVfLanes & 0x1u) m_vfLatestWrite[upperVfReg][3] = seq;
                    }
                }
            }
            if (accWriteLanes != 0u)
            {
                float newAcc[4]{};
                std::memcpy(newAcc, m_state.acc, sizeof(newAcc));
                std::memcpy(m_state.acc, oldAcc, sizeof(oldAcc));
                queueAccWrite(accWriteLanes, newAcc, kAccForwardLatency);
            }

            m_viBranchBackupValid = false;

            if (writtenVi != 0u)
            {
                const uint32_t latency =
                    decoded.lowerUsage.viLatency != 0u
                        ? decoded.lowerUsage.viLatency
                        : decoded.lowerUsage.latency;
                if (latency > 1u)
                {
                    const int32_t newVi = m_state.vi[writtenVi];
                    m_state.vi[writtenVi] = oldVi;
                    queueViWrite(writtenVi, newVi, latency);
                }
                else if (m_viActiveMask != 0u)
                {
                    m_viLatestWrite[writtenVi] = ++m_nextWriteSequence;
                }
            }

            if (pairFlags != 0x03u)
                markPairWrites(decoded);
            if (writtenVi != 0u && decoded.lowerUsage.delaysNextBranchRead)
                recordViWriteForBranch(writtenVi, oldVi);

            m_state.vf[0][0] = 0.0f;
            m_state.vf[0][1] = 0.0f;
            m_state.vf[0][2] = 0.0f;
            m_state.vf[0][3] = 1.0f;
            m_state.vi[0] = 0;

            uint32_t nextPc = m_state.pc + 8u;
            if (nextPc >= codeSize)
                nextPc = 0u;
            m_state.pc = nextPc;

            if (m_state.branchPending)
            {
                if (m_state.branchDelay == 0u)
                {
                    m_state.pc = m_state.branchTarget & pcMask;
                    m_state.branchPending = false;
                }
                else
                {
                    --m_state.branchDelay;
                }
            }

            const bool dHalt = decoded.dBit && m_state.dBitEnabled;
            const bool tHalt = decoded.tBit && m_state.tBitEnabled;
            const bool haltBit = dHalt || tHalt;
            const bool haltBranch = haltBit && decoded.lowerUsage.pipeline == PipelineBranch;

            if (m_state.haltAfterDelaySlot)
            {
                m_state.stoppedByD = m_pendingHaltD;
                m_state.stoppedByT = m_pendingHaltT;
                programEnded = true;
            }
            else if (m_state.ebit)
                programEnded = true;
            else if (haltBit && !haltBranch)
            {
                m_state.stoppedByD = dHalt;
                m_state.stoppedByT = tHalt;
                programEnded = true;
            }
            else if (decoded.eBit)
                m_state.ebit = true;
            else if (haltBranch)
            {
                m_state.haltAfterDelaySlot = true;
                m_pendingHaltD = dHalt;
                m_pendingHaltT = tHalt;
            }

            ++m_cycle;
            m_state.cycles = m_cycle;
            if (((m_flagActiveMask | m_efuActiveMask | m_storeActiveMask | m_vfActiveMask | m_viActiveMask | m_accActiveMask | m_vfRingMask | m_pendingAccLanes) != 0u) || m_fdiv.valid)
                commitReadyPipelines();
            else
                m_lastRingCommittedCycle = m_cycle;
            if (m_xgkick.active)
                progressXgkick();
            if (programEnded)
                break;
        }
    }

    if (programEnded)
    {
        flushPipelines();
        m_state.ebit = false;
        m_state.haltAfterDelaySlot = false;
        m_pendingHaltD = false;
        m_pendingHaltT = false;
    }
    if (m_unit == Unit::VU1 && vuProfEnabled())
    {
        g_profVu1Cycles.fetch_add(m_cycle - startCycle, std::memory_order_relaxed);
        if (!programEnded && m_cycle >= budgetEnd)
            g_profVu1MaxHits.fetch_add(1u, std::memory_order_relaxed);
    }
    m_state.cycles = m_cycle;
#if defined(_MSC_VER) || defined(__SSE__)
    if ((prevMxcsr & kVuMxcsrMask) != wantMxcsr)
        _mm_setcsr(prevMxcsr);
#else
    if (useVuRounding && previousRoundingMode != -1)
        std::fesetround(previousRoundingMode);
#endif
}

void VU1Interpreter::saveState(std::vector<uint8_t> &out) const
{
    ps2_savestate::BinaryWriter w(out);

    constexpr uint32_t kVersion = 1u;
    w.writePod(kVersion);
    w.writePod(static_cast<uint8_t>(m_unit));

    // VU1State architectural registers & control flags
    w.writeBytes(m_state.vf, sizeof(m_state.vf));
    w.writeBytes(m_state.vi, sizeof(m_state.vi));
    w.writeBytes(m_state.acc, sizeof(m_state.acc));
    w.writePod(m_state.q);
    w.writePod(m_state.p);
    w.writePod(m_state.i);
    w.writePod(m_state.r);
    w.writePod(m_state.pc);
    w.writePod(m_state.mac);
    w.writePod(m_state.clip);
    w.writePod(m_state.status);
    w.writePod(m_state.cycles);
    w.writeBool(m_state.ebit);
    w.writeBool(m_state.haltAfterDelaySlot);
    w.writeBool(m_state.dBitEnabled);
    w.writeBool(m_state.tBitEnabled);
    w.writeBool(m_state.stoppedByD);
    w.writeBool(m_state.stoppedByT);
    w.writePod(m_state.top);
    w.writePod(m_state.itop);
    w.writeBool(m_state.branchPending);
    w.writePod(m_state.branchTarget);
    w.writePod(m_state.branchDelay);

    // Flag pipeline
    for (const FlagPipelineEntry &e : m_flagPipeline)
    {
        w.writePod(e.readyCycle);
        w.writePod(e.issueCycle);
        w.writePod(e.mac);
        w.writePod(e.status);
        w.writePod(e.extraSticky);
        w.writePod(e.clip);
        w.writeBool(e.valid);
        w.writeBool(e.writesMac);
        w.writeBool(e.writesStatus);
        w.writeBool(e.writesSticky);
        w.writeBool(e.writesClip);
    }

    auto writeScalar = [&](const ScalarPipelineEntry &s) {
        w.writePod(s.readyCycle);
        w.writePod(s.value);
        w.writePod(s.statusDi);
        w.writeBool(s.valid);
    };
    writeScalar(m_fdiv);
    for (const ScalarPipelineEntry &s : m_efu)
        writeScalar(s);

    for (const PendingStore &st : m_storePipeline)
    {
        w.writePod(st.readyCycle);
        w.writePod(st.address);
        w.writePod(st.words);
        w.writePod(st.laneMask);
        w.writeBool(st.valid);
    }

    for (const PendingVfWrite &vf : m_vfWritePipeline)
    {
        w.writePod(vf.readyCycle);
        w.writePod(vf.sequence);
        w.writePod(vf.value);
        w.writePod(vf.reg);
        w.writePod(vf.laneMask);
        w.writeBool(vf.valid);
    }

    for (const PendingViWrite &vi : m_viWritePipeline)
    {
        w.writePod(vi.readyCycle);
        w.writePod(vi.sequence);
        w.writePod(vi.value);
        w.writePod(vi.reg);
        w.writeBool(vi.valid);
    }

    for (const PendingAccWrite &ac : m_accWritePipeline)
    {
        w.writePod(ac.readyCycle);
        w.writePod(ac.sequence);
        w.writePod(ac.value);
        w.writePod(ac.laneMask);
        w.writeBool(ac.valid);
    }

    // XGKICK pipeline
    w.writeBool(m_xgkick.active);
    w.writeBool(m_xgkick.currentTagEop);
    w.writePod(m_xgkick.sourceAddress);
    w.writePod(m_xgkick.totalBytes);
    w.writePod(m_xgkick.copiedBytes);
    w.writePod(m_xgkick.currentTagEnd);
    w.writePod(m_xgkick.cycleCredit);
    w.writePod(m_xgkick.issueCycle);
    const uint32_t xgkickBytes = m_xgkick.active
                                     ? std::min<uint32_t>(std::max(m_xgkick.copiedBytes, m_xgkick.totalBytes),
                                                          XgkickPipeline::kBufferSize)
                                     : 0u;
    w.writePod(xgkickBytes);
    if (xgkickBytes != 0u)
        w.writeBytes(m_xgkick.packet.data(), xgkickBytes);

    // Ready & latest write tables
    w.writeBytes(m_vfReady.data(), sizeof(m_vfReady));
    w.writeBytes(m_viReady.data(), sizeof(m_viReady));
    w.writeBytes(m_accReady.data(), sizeof(m_accReady));
    w.writeBytes(m_vfLatestWrite.data(), sizeof(m_vfLatestWrite));
    w.writeBytes(m_viLatestWrite.data(), sizeof(m_viLatestWrite));
    w.writeBytes(m_accLatestWrite.data(), sizeof(m_accLatestWrite));

    // Pending VF ring & pending ACC
    for (const PendingVfRingSlot &slot : m_vfRing)
    {
        w.writePod(slot.readyCycle);
        w.writeBytes(slot.uVal, sizeof(slot.uVal));
        w.writeBytes(slot.lVal, sizeof(slot.lVal));
        w.writePod(slot.uReg);
        w.writePod(slot.uMask);
        w.writePod(slot.lReg);
        w.writePod(slot.lMask);
    }
    w.writeBytes(m_pendingAccVal, sizeof(m_pendingAccVal));
    w.writePod(m_pendingAccReadyCycle);
    w.writePod(m_lastRingCommittedCycle);
    w.writePod(m_vfRingMask);
    w.writePod(m_pendingAccLanes);

    // Cycle counters, active masks, branch backup, halt flags
    w.writePod(m_cycle);
    w.writePod(m_nextWriteSequence);
    w.writePod(m_maxVfReadyCycle);
    w.writePod(m_maxViReadyCycle);
    w.writePod(m_maxAccReadyCycle);
    w.writePod(m_nextFlagCommitCycle);
    w.writePod(m_efuResourceReady);
    w.writePod(m_flagActiveMask);
    w.writePod(m_efuActiveMask);
    w.writePod(m_storeActiveMask);
    w.writePod(m_vfActiveMask);
    w.writePod(m_viActiveMask);
    w.writePod(m_accActiveMask);
    w.writePod(m_workingClip);
    w.writePod(m_currentUpperInstruction);
    w.writePod(m_viBranchBackupValue);
    w.writePod(m_viBranchBackupReg);
    w.writeBool(m_viBranchBackupValid);
    w.writeBool(m_stopRequested);
    w.writeBool(m_pendingHaltD);
    w.writeBool(m_pendingHaltT);
}

bool VU1Interpreter::loadState(const uint8_t *data, size_t size, size_t &offset)
{
    ps2_savestate::BinaryReader r(data, size, offset);

    uint32_t version = 0u;
    uint8_t unitVal = 0u;
    if (!r.readPod(version) || version != 1u || !r.readPod(unitVal) || unitVal != static_cast<uint8_t>(m_unit))
        return false;

    VU1State newState{};
    if (!r.readBytes(newState.vf, sizeof(newState.vf)) ||
        !r.readBytes(newState.vi, sizeof(newState.vi)) ||
        !r.readBytes(newState.acc, sizeof(newState.acc)) ||
        !r.readPod(newState.q) || !r.readPod(newState.p) || !r.readPod(newState.i) ||
        !r.readPod(newState.r) || !r.readPod(newState.pc) || !r.readPod(newState.mac) ||
        !r.readPod(newState.clip) || !r.readPod(newState.status) || !r.readPod(newState.cycles) ||
        !r.readBool(newState.ebit) || !r.readBool(newState.haltAfterDelaySlot) ||
        !r.readBool(newState.dBitEnabled) || !r.readBool(newState.tBitEnabled) ||
        !r.readBool(newState.stoppedByD) || !r.readBool(newState.stoppedByT) ||
        !r.readPod(newState.top) || !r.readPod(newState.itop) ||
        !r.readBool(newState.branchPending) || !r.readPod(newState.branchTarget) ||
        !r.readPod(newState.branchDelay))
        return false;

    std::array<FlagPipelineEntry, kMaxFlagEntries> newFlagPipeline{};
    for (FlagPipelineEntry &e : newFlagPipeline)
    {
        if (!r.readPod(e.readyCycle) || !r.readPod(e.issueCycle) || !r.readPod(e.mac) ||
            !r.readPod(e.status) || !r.readPod(e.extraSticky) || !r.readPod(e.clip) ||
            !r.readBool(e.valid) || !r.readBool(e.writesMac) || !r.readBool(e.writesStatus) ||
            !r.readBool(e.writesSticky) || !r.readBool(e.writesClip))
            return false;
    }

    auto readScalar = [&](ScalarPipelineEntry &s) -> bool {
        return r.readPod(s.readyCycle) && r.readPod(s.value) &&
               r.readPod(s.statusDi) && r.readBool(s.valid);
    };
    ScalarPipelineEntry newFdiv{};
    std::array<ScalarPipelineEntry, 2> newEfu{};
    if (!readScalar(newFdiv) || !readScalar(newEfu[0]) || !readScalar(newEfu[1]))
        return false;

    std::array<PendingStore, kMaxPendingStores> newStorePipeline{};
    for (PendingStore &st : newStorePipeline)
    {
        if (!r.readPod(st.readyCycle) || !r.readPod(st.address) || !r.readPod(st.words) ||
            !r.readPod(st.laneMask) || !r.readBool(st.valid))
            return false;
    }

    std::array<PendingVfWrite, kMaxPendingVfWrites> newVfWritePipeline{};
    for (PendingVfWrite &vf : newVfWritePipeline)
    {
        if (!r.readPod(vf.readyCycle) || !r.readPod(vf.sequence) || !r.readPod(vf.value) ||
            !r.readPod(vf.reg) || !r.readPod(vf.laneMask) || !r.readBool(vf.valid))
            return false;
    }

    std::array<PendingViWrite, kMaxPendingViWrites> newViWritePipeline{};
    for (PendingViWrite &vi : newViWritePipeline)
    {
        if (!r.readPod(vi.readyCycle) || !r.readPod(vi.sequence) || !r.readPod(vi.value) ||
            !r.readPod(vi.reg) || !r.readBool(vi.valid))
            return false;
    }

    std::array<PendingAccWrite, kMaxPendingAccWrites> newAccWritePipeline{};
    for (PendingAccWrite &ac : newAccWritePipeline)
    {
        if (!r.readPod(ac.readyCycle) || !r.readPod(ac.sequence) || !r.readPod(ac.value) ||
            !r.readPod(ac.laneMask) || !r.readBool(ac.valid))
            return false;
    }

    auto newXgkick = std::make_unique<XgkickPipeline>();
    uint32_t xgkickBytes = 0u;
    if (!r.readBool(newXgkick->active) || !r.readBool(newXgkick->currentTagEop) ||
        !r.readPod(newXgkick->sourceAddress) || !r.readPod(newXgkick->totalBytes) ||
        !r.readPod(newXgkick->copiedBytes) || !r.readPod(newXgkick->currentTagEnd) ||
        !r.readPod(newXgkick->cycleCredit) || !r.readPod(newXgkick->issueCycle) ||
        !r.readPod(xgkickBytes) || xgkickBytes > XgkickPipeline::kBufferSize)
        return false;
    if (xgkickBytes != 0u && !r.readBytes(newXgkick->packet.data(), xgkickBytes))
        return false;

    std::array<std::array<uint64_t, 4>, 32> newVfReady{};
    std::array<uint64_t, 16> newViReady{};
    std::array<uint64_t, 4> newAccReady{};
    std::array<std::array<uint64_t, 4>, 32> newVfLatestWrite{};
    std::array<uint64_t, 16> newViLatestWrite{};
    std::array<uint64_t, 4> newAccLatestWrite{};
    if (!r.readBytes(newVfReady.data(), sizeof(newVfReady)) ||
        !r.readBytes(newViReady.data(), sizeof(newViReady)) ||
        !r.readBytes(newAccReady.data(), sizeof(newAccReady)) ||
        !r.readBytes(newVfLatestWrite.data(), sizeof(newVfLatestWrite)) ||
        !r.readBytes(newViLatestWrite.data(), sizeof(newViLatestWrite)) ||
        !r.readBytes(newAccLatestWrite.data(), sizeof(newAccLatestWrite)))
        return false;

    std::array<PendingVfRingSlot, 8> newVfRing{};
    for (PendingVfRingSlot &slot : newVfRing)
    {
        if (!r.readPod(slot.readyCycle) ||
            !r.readBytes(slot.uVal, sizeof(slot.uVal)) ||
            !r.readBytes(slot.lVal, sizeof(slot.lVal)) ||
            !r.readPod(slot.uReg) || !r.readPod(slot.uMask) ||
            !r.readPod(slot.lReg) || !r.readPod(slot.lMask))
            return false;
    }

    alignas(16) float newPendingAccVal[4]{};
    uint64_t newPendingAccReadyCycle = 0u;
    uint64_t newLastRingCommittedCycle = 0u;
    uint8_t newVfRingMask = 0u;
    uint8_t newPendingAccLanes = 0u;
    if (!r.readBytes(newPendingAccVal, sizeof(newPendingAccVal)) ||
        !r.readPod(newPendingAccReadyCycle) || !r.readPod(newLastRingCommittedCycle) ||
        !r.readPod(newVfRingMask) || !r.readPod(newPendingAccLanes))
        return false;

    uint64_t newCycle = 0u;
    uint64_t newNextWriteSequence = 0u;
    uint64_t newMaxVfReadyCycle = 0u;
    uint64_t newMaxViReadyCycle = 0u;
    uint64_t newMaxAccReadyCycle = 0u;
    uint64_t newNextFlagCommitCycle = 0u;
    uint64_t newEfuResourceReady = 0u;
    uint32_t newFlagActiveMask = 0u;
    uint32_t newEfuActiveMask = 0u;
    uint32_t newStoreActiveMask = 0u;
    uint32_t newVfActiveMask = 0u;
    uint32_t newViActiveMask = 0u;
    uint32_t newAccActiveMask = 0u;
    uint32_t newWorkingClip = 0u;
    uint32_t newCurrentUpperInstruction = 0u;
    int32_t newViBranchBackupValue = 0;
    uint8_t newViBranchBackupReg = 0u;
    bool newViBranchBackupValid = false;
    bool newStopRequested = false;
    bool newPendingHaltD = false;
    bool newPendingHaltT = false;
    if (!r.readPod(newCycle) || !r.readPod(newNextWriteSequence) ||
        !r.readPod(newMaxVfReadyCycle) || !r.readPod(newMaxViReadyCycle) ||
        !r.readPod(newMaxAccReadyCycle) || !r.readPod(newNextFlagCommitCycle) ||
        !r.readPod(newEfuResourceReady) || !r.readPod(newFlagActiveMask) ||
        !r.readPod(newEfuActiveMask) || !r.readPod(newStoreActiveMask) ||
        !r.readPod(newVfActiveMask) || !r.readPod(newViActiveMask) ||
        !r.readPod(newAccActiveMask) || !r.readPod(newWorkingClip) ||
        !r.readPod(newCurrentUpperInstruction) || !r.readPod(newViBranchBackupValue) ||
        !r.readPod(newViBranchBackupReg) || !r.readBool(newViBranchBackupValid) ||
        !r.readBool(newStopRequested) || !r.readBool(newPendingHaltD) ||
        !r.readBool(newPendingHaltT))
        return false;

    // Validate masks fit array capacities so countr_zero can never index OOB.
    if ((newFlagActiveMask & ~((1u << kMaxFlagEntries) - 1u)) != 0u ||
        (newEfuActiveMask & ~0x3u) != 0u ||
        (newStoreActiveMask & ~((1u << kMaxPendingStores) - 1u)) != 0u ||
        (newVfActiveMask & ~((1u << kMaxPendingVfWrites) - 1u)) != 0u ||
        (newViActiveMask & ~((1u << kMaxPendingViWrites) - 1u)) != 0u ||
        (newAccActiveMask & ~((1u << kMaxPendingAccWrites) - 1u)) != 0u)
        return false;

    m_state = newState;
    m_flagPipeline = newFlagPipeline;
    m_fdiv = newFdiv;
    m_efu = newEfu;
    m_storePipeline = newStorePipeline;
    m_vfWritePipeline = newVfWritePipeline;
    m_viWritePipeline = newViWritePipeline;
    m_accWritePipeline = newAccWritePipeline;
    m_xgkick = *newXgkick;
    m_vfReady = newVfReady;
    m_viReady = newViReady;
    m_accReady = newAccReady;
    m_vfLatestWrite = newVfLatestWrite;
    m_viLatestWrite = newViLatestWrite;
    m_accLatestWrite = newAccLatestWrite;
    m_vfRing = newVfRing;
    std::memcpy(m_pendingAccVal, newPendingAccVal, sizeof(m_pendingAccVal));
    m_pendingAccReadyCycle = newPendingAccReadyCycle;
    m_lastRingCommittedCycle = newLastRingCommittedCycle;
    m_vfRingMask = newVfRingMask;
    m_pendingAccLanes = newPendingAccLanes;
    m_cycle = newCycle;
    m_nextWriteSequence = newNextWriteSequence;
    m_maxVfReadyCycle = newMaxVfReadyCycle;
    m_maxViReadyCycle = newMaxViReadyCycle;
    m_maxAccReadyCycle = newMaxAccReadyCycle;
    m_nextFlagCommitCycle = newNextFlagCommitCycle;
    m_efuResourceReady = newEfuResourceReady;
    m_flagActiveMask = newFlagActiveMask;
    m_efuActiveMask = newEfuActiveMask;
    m_storeActiveMask = newStoreActiveMask;
    m_vfActiveMask = newVfActiveMask;
    m_viActiveMask = newViActiveMask;
    m_accActiveMask = newAccActiveMask;
    m_workingClip = newWorkingClip;
    m_currentUpperInstruction = newCurrentUpperInstruction;
    m_viBranchBackupValue = newViBranchBackupValue;
    m_viBranchBackupReg = newViBranchBackupReg;
    m_viBranchBackupValid = newViBranchBackupValid;
    m_stopRequested = newStopRequested;
    m_pendingHaltD = newPendingHaltD;
    m_pendingHaltT = newPendingHaltT;

    // Clear transient runtime pointers
    m_activeVuData = nullptr;
    m_activeVuDataSize = 0u;
    m_activeGs = nullptr;
    m_activeMemory = nullptr;

    // CRITICAL: invalidate decoded code cache and fast exec / JIT cache!
    m_cachedVuCode = nullptr;
    m_cachedMemory = nullptr;
    m_cachedCodeSize = 0u;
    m_cachedCodeGeneration = 0u;
    m_decodedCodeCacheValid = false;
    m_codeReadsMacStatus = true;

    if (m_fastExecCache)
    {
        m_fastExecCache->codePtr = nullptr;
        m_fastExecCache->memPtr = nullptr;
        m_fastExecCache->gen = 0u;
        m_fastExecCache->programHasFlagRead = true;
        std::memset(m_fastExecCache->entryReadsMacStatus, 1, sizeof(m_fastExecCache->entryReadsMacStatus));
        std::memset(m_fastExecCache->pairFastFlags, 0, sizeof(m_fastExecCache->pairFastFlags));

        uint64_t nextSlow = ~0ull;
        if (((m_efuActiveMask | m_storeActiveMask | m_vfActiveMask | m_viActiveMask | m_accActiveMask) != 0u) || m_fdiv.valid)
        {
            if (m_fdiv.valid && m_fdiv.readyCycle < nextSlow)
                nextSlow = m_fdiv.readyCycle;
            for (uint32_t m = m_efuActiveMask; m != 0u; m &= m - 1u)
                nextSlow = std::min(nextSlow, m_efu[std::countr_zero(m)].readyCycle);
            for (uint32_t m = m_storeActiveMask; m != 0u; m &= m - 1u)
                nextSlow = std::min(nextSlow, m_storePipeline[std::countr_zero(m)].readyCycle);
            for (uint32_t m = m_vfActiveMask; m != 0u; m &= m - 1u)
                nextSlow = std::min(nextSlow, m_vfWritePipeline[std::countr_zero(m)].readyCycle);
            for (uint32_t m = m_viActiveMask; m != 0u; m &= m - 1u)
                nextSlow = std::min(nextSlow, m_viWritePipeline[std::countr_zero(m)].readyCycle);
            for (uint32_t m = m_accActiveMask; m != 0u; m &= m - 1u)
                nextSlow = std::min(nextSlow, m_accWritePipeline[std::countr_zero(m)].readyCycle);
        }
        m_fastExecCache->nextSlowCommitCycle = nextSlow;
#ifdef _WIN32
        m_fastExecCache->jitFlagRingMask = 0u;
        m_fastExecCache->jitVfDirtyMask = 0u;
        m_fastExecCache->jitAccDirty = 0u;
        m_fastExecCache->jitProgramEnded = 0u;
        m_fastExecCache->jitResetBlocks();
#endif
    }

    offset = r.offset();
    return true;
}
