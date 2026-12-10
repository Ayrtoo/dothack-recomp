#include "runtime/ps2_vu1.h"
#include "ps2_vu1_detail.h"

#include <cmath>
#include <cstring>
#include <limits>
#if defined(_MSC_VER) || defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace
{
    int32_t vuFloatToInt(float value, float scale)
    {
        const double scaled = static_cast<double>(value) * static_cast<double>(scale);
        if (scaled >= static_cast<double>(std::numeric_limits<int32_t>::max()))
            return std::numeric_limits<int32_t>::max();
        if (scaled <= static_cast<double>(std::numeric_limits<int32_t>::min()))
            return std::numeric_limits<int32_t>::min();
        return static_cast<int32_t>(scaled);
    }

    inline float fastNorm1(float v)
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

    inline __m128 fastNorm4Vec(const float *src)
    {
#if defined(_MSC_VER) || defined(__SSE2__)
        const __m128 f = _mm_loadu_ps(src);
        const __m128i vi = _mm_castps_si128(f);
        const __m128i expMask = _mm_set1_epi32(0x7F800000);
        const __m128i absVi = _mm_and_si128(vi, _mm_set1_epi32(0x7FFFFFFF));
        const __m128i exp = _mm_and_si128(vi, expMask);
        const __m128i zeroMask = _mm_cmpeq_epi32(exp, _mm_setzero_si128());
        const __m128i denormMask = _mm_and_si128(zeroMask, _mm_cmpgt_epi32(absVi, _mm_setzero_si128()));
        const __m128i infMask = _mm_cmpeq_epi32(exp, expMask);
        if (_mm_movemask_epi8(_mm_or_si128(denormMask, infMask)) == 0)
            return f;
        const __m128i sign = _mm_and_si128(vi, _mm_set1_epi32(static_cast<int>(0x80000000u)));
        const __m128i fltMax = _mm_or_si128(sign, _mm_set1_epi32(0x7F7FFFFF));
        __m128i fixed = _mm_or_si128(_mm_and_si128(infMask, fltMax), _mm_andnot_si128(infMask, vi));
        fixed = _mm_or_si128(_mm_and_si128(zeroMask, sign), _mm_andnot_si128(zeroMask, fixed));
        return _mm_castsi128_ps(fixed);
#else
        return _mm_set_ps(fastNorm1(src[3]), fastNorm1(src[2]), fastNorm1(src[1]), fastNorm1(src[0]));
#endif
    }

    inline void storeDestVec(float *dst, __m128 r, uint8_t dest)
    {
        if (dest == 0xFu)
        {
            _mm_storeu_ps(dst, r);
            return;
        }
        if (dest == 0u)
            return;
        alignas(16) static constexpr uint32_t kDestMask[16][4] = {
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
        const __m128 mask = _mm_load_ps(reinterpret_cast<const float *>(kDestMask[dest & 0xFu]));
        const __m128 oldv = _mm_loadu_ps(dst);
        _mm_storeu_ps(dst, _mm_or_ps(_mm_and_ps(mask, r), _mm_andnot_ps(mask, oldv)));
    }

    inline bool vecHasInfOrNan(__m128 v)
    {
        const __m128i vi = _mm_castps_si128(v);
        const __m128i expMask = _mm_set1_epi32(0x7F800000);
        return _mm_movemask_epi8(_mm_cmpeq_epi32(_mm_and_si128(vi, expMask), expMask)) != 0;
    }
}

// ============================================================================
// Upper instructions (FMAC pipeline)
// ============================================================================
void VU1Interpreter::execUpper(uint32_t instr)
{
    m_currentUpperInstruction = instr;
    const uint8_t dest = DEST(instr);
    const uint8_t ft = FT(instr);
    const uint8_t fs = FS(instr);
    const uint8_t fd = FD(instr);
    const uint8_t op = instr & 0x3Fu;
    if (op >= 0x3Cu)
    {
        const uint8_t specialOp = static_cast<uint8_t>((instr & 3u) | ((instr >> 4) & 0x7Cu));
        if (specialOp == 0x2Fu || specialOp == 0x30u)
            return; // NOP fast path
    }

    float *vd = m_state.vf[fd];
    const bool fastFmac = !m_codeReadsMacStatus;

    auto finishFmacVf = [&](__m128 vec)
    {
        if (fastFmac && !vecHasInfOrNan(vec))
        {
            storeDestVec(vd, vec, dest);
            return;
        }
        alignas(16) float tmp[4];
        _mm_store_ps(tmp, vec);
        applyFmacDest(vd, tmp, dest);
    };

    auto finishFmacAcc = [&](__m128 vec)
    {
        if (fastFmac && !vecHasInfOrNan(vec))
        {
            storeDestVec(m_state.acc, vec, dest);
            return;
        }
        alignas(16) float tmp[4];
        _mm_store_ps(tmp, vec);
        applyFmacDestAcc(tmp, dest);
    };

    switch (op)
    {
    case 0x00:
    case 0x01:
    case 0x02:
    case 0x03: // ADDbc
    {
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 bc = _mm_set1_ps(fastNorm1(m_state.vf[ft][op & 3u]));
        finishFmacVf(_mm_add_ps(vs, bc));
        return;
    }
    case 0x04:
    case 0x05:
    case 0x06:
    case 0x07: // SUBbc
    {
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 bc = _mm_set1_ps(fastNorm1(m_state.vf[ft][op & 3u]));
        finishFmacVf(_mm_sub_ps(vs, bc));
        return;
    }
    case 0x08:
    case 0x09:
    case 0x0A:
    case 0x0B: // MADDbc
    {
        const __m128 acc = fastNorm4Vec(m_state.acc);
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 bc = _mm_set1_ps(fastNorm1(m_state.vf[ft][op & 3u]));
        finishFmacVf(_mm_add_ps(acc, _mm_mul_ps(vs, bc)));
        return;
    }
    case 0x0C:
    case 0x0D:
    case 0x0E:
    case 0x0F: // MSUBbc
    {
        const __m128 acc = fastNorm4Vec(m_state.acc);
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 bc = _mm_set1_ps(fastNorm1(m_state.vf[ft][op & 3u]));
        finishFmacVf(_mm_sub_ps(acc, _mm_mul_ps(vs, bc)));
        return;
    }
    case 0x10:
    case 0x11:
    case 0x12:
    case 0x13: // MAXbc
    {
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 bc = _mm_set1_ps(fastNorm1(m_state.vf[ft][op & 3u]));
        storeDestVec(vd, _mm_max_ps(vs, bc), dest);
        return;
    }
    case 0x14:
    case 0x15:
    case 0x16:
    case 0x17: // MINIbc
    {
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 bc = _mm_set1_ps(fastNorm1(m_state.vf[ft][op & 3u]));
        storeDestVec(vd, _mm_min_ps(vs, bc), dest);
        return;
    }
    case 0x18:
    case 0x19:
    case 0x1A:
    case 0x1B: // MULbc
    {
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 bc = _mm_set1_ps(fastNorm1(m_state.vf[ft][op & 3u]));
        finishFmacVf(_mm_mul_ps(vs, bc));
        return;
    }
    case 0x1C: // MULq
    {
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 qv = _mm_set1_ps(fastNorm1(m_state.q));
        finishFmacVf(_mm_mul_ps(vs, qv));
        return;
    }
    case 0x1D: // MAXi
    {
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 iv = _mm_set1_ps(fastNorm1(m_state.i));
        storeDestVec(vd, _mm_max_ps(vs, iv), dest);
        return;
    }
    case 0x1E: // MULi
    {
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 iv = _mm_set1_ps(fastNorm1(m_state.i));
        finishFmacVf(_mm_mul_ps(vs, iv));
        return;
    }
    case 0x1F: // MINIi
    {
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 iv = _mm_set1_ps(fastNorm1(m_state.i));
        storeDestVec(vd, _mm_min_ps(vs, iv), dest);
        return;
    }
    case 0x20: // ADDq
    {
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 qv = _mm_set1_ps(fastNorm1(m_state.q));
        finishFmacVf(_mm_add_ps(vs, qv));
        return;
    }
    case 0x21: // MADDq
    {
        const __m128 acc = fastNorm4Vec(m_state.acc);
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 qv = _mm_set1_ps(fastNorm1(m_state.q));
        finishFmacVf(_mm_add_ps(acc, _mm_mul_ps(vs, qv)));
        return;
    }
    case 0x22: // ADDi
    {
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 iv = _mm_set1_ps(fastNorm1(m_state.i));
        finishFmacVf(_mm_add_ps(vs, iv));
        return;
    }
    case 0x23: // MADDi
    {
        const __m128 acc = fastNorm4Vec(m_state.acc);
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 iv = _mm_set1_ps(fastNorm1(m_state.i));
        finishFmacVf(_mm_add_ps(acc, _mm_mul_ps(vs, iv)));
        return;
    }
    case 0x24: // SUBq
    {
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 qv = _mm_set1_ps(fastNorm1(m_state.q));
        finishFmacVf(_mm_sub_ps(vs, qv));
        return;
    }
    case 0x25: // MSUBq
    {
        const __m128 acc = fastNorm4Vec(m_state.acc);
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 qv = _mm_set1_ps(fastNorm1(m_state.q));
        finishFmacVf(_mm_sub_ps(acc, _mm_mul_ps(vs, qv)));
        return;
    }
    case 0x26: // SUBi
    {
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 iv = _mm_set1_ps(fastNorm1(m_state.i));
        finishFmacVf(_mm_sub_ps(vs, iv));
        return;
    }
    case 0x27: // MSUBi
    {
        const __m128 acc = fastNorm4Vec(m_state.acc);
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 iv = _mm_set1_ps(fastNorm1(m_state.i));
        finishFmacVf(_mm_sub_ps(acc, _mm_mul_ps(vs, iv)));
        return;
    }
    case 0x28: // ADD
    {
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 vt = fastNorm4Vec(m_state.vf[ft]);
        finishFmacVf(_mm_add_ps(vs, vt));
        return;
    }
    case 0x29: // MADD
    {
        const __m128 acc = fastNorm4Vec(m_state.acc);
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 vt = fastNorm4Vec(m_state.vf[ft]);
        finishFmacVf(_mm_add_ps(acc, _mm_mul_ps(vs, vt)));
        return;
    }
    case 0x2A: // MUL
    {
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 vt = fastNorm4Vec(m_state.vf[ft]);
        finishFmacVf(_mm_mul_ps(vs, vt));
        return;
    }
    case 0x2B: // MAX
    {
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 vt = fastNorm4Vec(m_state.vf[ft]);
        storeDestVec(vd, _mm_max_ps(vs, vt), dest);
        return;
    }
    case 0x2C: // SUB
    {
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 vt = fastNorm4Vec(m_state.vf[ft]);
        finishFmacVf(_mm_sub_ps(vs, vt));
        return;
    }
    case 0x2D: // MSUB
    {
        const __m128 acc = fastNorm4Vec(m_state.acc);
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 vt = fastNorm4Vec(m_state.vf[ft]);
        finishFmacVf(_mm_sub_ps(acc, _mm_mul_ps(vs, vt)));
        return;
    }
    case 0x2E: // OPMSUB
    {
        const __m128 acc = fastNorm4Vec(m_state.acc);
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 vt = fastNorm4Vec(m_state.vf[ft]);
        const __m128 vsRot = _mm_shuffle_ps(vs, vs, _MM_SHUFFLE(3, 0, 2, 1));
        const __m128 vtRot = _mm_shuffle_ps(vt, vt, _MM_SHUFFLE(3, 1, 0, 2));
        const __m128 xyzMask = _mm_castsi128_ps(_mm_set_epi32(0, -1, -1, -1));
        const __m128 r = _mm_and_ps(_mm_sub_ps(acc, _mm_mul_ps(vsRot, vtRot)), xyzMask);
        finishFmacVf(r);
        return;
    }
    case 0x2F: // MINI
    {
        const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
        const __m128 vt = fastNorm4Vec(m_state.vf[ft]);
        storeDestVec(vd, _mm_min_ps(vs, vt), dest);
        return;
    }

    // Upper special group (low op 0x3C..0x3F).
    case 0x3C:
    case 0x3D:
    case 0x3E:
    case 0x3F:
    {
        const uint8_t specialOp = static_cast<uint8_t>((instr & 3u) | ((instr >> 4) & 0x7Cu));
        float *vtDest = m_state.vf[ft];

        switch (specialOp)
        {
        case 0x00:
        case 0x01:
        case 0x02:
        case 0x03: // ADDAbc
        {
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 bc = _mm_set1_ps(fastNorm1(m_state.vf[ft][specialOp & 3u]));
            finishFmacAcc(_mm_add_ps(vs, bc));
            return;
        }
        case 0x04:
        case 0x05:
        case 0x06:
        case 0x07: // SUBAbc
        {
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 bc = _mm_set1_ps(fastNorm1(m_state.vf[ft][specialOp & 3u]));
            finishFmacAcc(_mm_sub_ps(vs, bc));
            return;
        }
        case 0x08:
        case 0x09:
        case 0x0A:
        case 0x0B: // MADDAbc
        {
            const __m128 acc = fastNorm4Vec(m_state.acc);
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 bc = _mm_set1_ps(fastNorm1(m_state.vf[ft][specialOp & 3u]));
            finishFmacAcc(_mm_add_ps(acc, _mm_mul_ps(vs, bc)));
            return;
        }
        case 0x0C:
        case 0x0D:
        case 0x0E:
        case 0x0F: // MSUBAbc
        {
            const __m128 acc = fastNorm4Vec(m_state.acc);
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 bc = _mm_set1_ps(fastNorm1(m_state.vf[ft][specialOp & 3u]));
            finishFmacAcc(_mm_sub_ps(acc, _mm_mul_ps(vs, bc)));
            return;
        }
        case 0x10: // ITOF0
        {
            const __m128i iv = _mm_loadu_si128(reinterpret_cast<const __m128i *>(m_state.vf[fs]));
            storeDestVec(vtDest, _mm_cvtepi32_ps(iv), dest);
            return;
        }
        case 0x11: // ITOF4
        {
            const __m128i iv = _mm_loadu_si128(reinterpret_cast<const __m128i *>(m_state.vf[fs]));
            storeDestVec(vtDest, _mm_mul_ps(_mm_cvtepi32_ps(iv), _mm_set1_ps(1.0f / 16.0f)), dest);
            return;
        }
        case 0x12: // ITOF12
        {
            const __m128i iv = _mm_loadu_si128(reinterpret_cast<const __m128i *>(m_state.vf[fs]));
            storeDestVec(vtDest, _mm_mul_ps(_mm_cvtepi32_ps(iv), _mm_set1_ps(1.0f / 4096.0f)), dest);
            return;
        }
        case 0x13: // ITOF15
        {
            const __m128i iv = _mm_loadu_si128(reinterpret_cast<const __m128i *>(m_state.vf[fs]));
            storeDestVec(vtDest, _mm_mul_ps(_mm_cvtepi32_ps(iv), _mm_set1_ps(1.0f / 32768.0f)), dest);
            return;
        }
        case 0x14: // FTOI0
        case 0x15: // FTOI4
        case 0x16: // FTOI12
        case 0x17: // FTOI15
        {
            static constexpr float kFtoiScales[4] = {1.0f, 16.0f, 4096.0f, 32768.0f};
            const float scale = kFtoiScales[specialOp - 0x14u];
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 scaled = _mm_mul_ps(vs, _mm_set1_ps(scale));
            const __m128 absScaled = _mm_andnot_ps(_mm_set1_ps(-0.0f), scaled);
            if (_mm_movemask_ps(_mm_cmpge_ps(absScaled, _mm_set1_ps(2147483520.0f))) == 0)
            {
                storeDestVec(vtDest, _mm_castsi128_ps(_mm_cvttps_epi32(scaled)), dest);
                return;
            }
            alignas(16) float vsArr[4];
            alignas(16) int32_t outArr[4];
            _mm_store_ps(vsArr, vs);
            for (int c = 0; c < 4; ++c)
                outArr[c] = vuFloatToInt(vsArr[c], scale);
            storeDestVec(vtDest, _mm_castsi128_ps(_mm_load_si128(reinterpret_cast<const __m128i *>(outArr))), dest);
            return;
        }
        case 0x18:
        case 0x19:
        case 0x1A:
        case 0x1B: // MULAbc
        {
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 bc = _mm_set1_ps(fastNorm1(m_state.vf[ft][specialOp & 3u]));
            finishFmacAcc(_mm_mul_ps(vs, bc));
            return;
        }
        case 0x1C: // MULAq
        {
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 qv = _mm_set1_ps(fastNorm1(m_state.q));
            finishFmacAcc(_mm_mul_ps(vs, qv));
            return;
        }
        case 0x1D: // ABS
        {
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            storeDestVec(vtDest, _mm_andnot_ps(_mm_set1_ps(-0.0f), vs), dest);
            return;
        }
        case 0x1E: // MULAi
        {
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 iv = _mm_set1_ps(fastNorm1(m_state.i));
            finishFmacAcc(_mm_mul_ps(vs, iv));
            return;
        }
        case 0x1F: // CLIP
        {
            uint32_t wBits = 0u;
            std::memcpy(&wBits, &m_state.vf[ft][3], sizeof(wBits));
            const int32_t limit = (wBits & 0x7F800000u) != 0u ? static_cast<int32_t>(wBits & 0x7FFFFFFFu) : 0x007FFFFF;

            const auto exceedsClipPlane = [limit](float value, uint32_t signMask)
            {
                uint32_t bits = 0u;
                std::memcpy(&bits, &value, sizeof(bits));
                bits ^= signMask;
                int32_t orderedBits = 0;
                std::memcpy(&orderedBits, &bits, sizeof(orderedBits));
                return orderedBits > limit;
            };

            uint32_t flags = 0u;
            if (exceedsClipPlane(m_state.vf[fs][0], 0x00000000u))
                flags |= 0x01u;
            if (exceedsClipPlane(m_state.vf[fs][0], 0x80000000u))
                flags |= 0x02u;
            if (exceedsClipPlane(m_state.vf[fs][1], 0x00000000u))
                flags |= 0x04u;
            if (exceedsClipPlane(m_state.vf[fs][1], 0x80000000u))
                flags |= 0x08u;
            if (exceedsClipPlane(m_state.vf[fs][2], 0x00000000u))
                flags |= 0x10u;
            if (exceedsClipPlane(m_state.vf[fs][2], 0x80000000u))
                flags |= 0x20u;
            queueClip(flags);
            return;
        }
        case 0x20: // ADDAq
        {
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 qv = _mm_set1_ps(fastNorm1(m_state.q));
            finishFmacAcc(_mm_add_ps(vs, qv));
            return;
        }
        case 0x21: // MADDAq
        {
            const __m128 acc = fastNorm4Vec(m_state.acc);
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 qv = _mm_set1_ps(fastNorm1(m_state.q));
            finishFmacAcc(_mm_add_ps(acc, _mm_mul_ps(vs, qv)));
            return;
        }
        case 0x22: // ADDAi
        {
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 iv = _mm_set1_ps(fastNorm1(m_state.i));
            finishFmacAcc(_mm_add_ps(vs, iv));
            return;
        }
        case 0x23: // MADDAi
        {
            const __m128 acc = fastNorm4Vec(m_state.acc);
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 iv = _mm_set1_ps(fastNorm1(m_state.i));
            finishFmacAcc(_mm_add_ps(acc, _mm_mul_ps(vs, iv)));
            return;
        }
        case 0x24: // SUBAq
        {
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 qv = _mm_set1_ps(fastNorm1(m_state.q));
            finishFmacAcc(_mm_sub_ps(vs, qv));
            return;
        }
        case 0x25: // MSUBAq
        {
            const __m128 acc = fastNorm4Vec(m_state.acc);
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 qv = _mm_set1_ps(fastNorm1(m_state.q));
            finishFmacAcc(_mm_sub_ps(acc, _mm_mul_ps(vs, qv)));
            return;
        }
        case 0x26: // SUBAi
        {
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 iv = _mm_set1_ps(fastNorm1(m_state.i));
            finishFmacAcc(_mm_sub_ps(vs, iv));
            return;
        }
        case 0x27: // MSUBAi
        {
            const __m128 acc = fastNorm4Vec(m_state.acc);
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 iv = _mm_set1_ps(fastNorm1(m_state.i));
            finishFmacAcc(_mm_sub_ps(acc, _mm_mul_ps(vs, iv)));
            return;
        }
        case 0x28: // ADDA
        {
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 vt = fastNorm4Vec(m_state.vf[ft]);
            finishFmacAcc(_mm_add_ps(vs, vt));
            return;
        }
        case 0x29: // MADDA
        {
            const __m128 acc = fastNorm4Vec(m_state.acc);
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 vt = fastNorm4Vec(m_state.vf[ft]);
            finishFmacAcc(_mm_add_ps(acc, _mm_mul_ps(vs, vt)));
            return;
        }
        case 0x2A: // MULA
        {
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 vt = fastNorm4Vec(m_state.vf[ft]);
            finishFmacAcc(_mm_mul_ps(vs, vt));
            return;
        }
        case 0x2C: // SUBA
        {
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 vt = fastNorm4Vec(m_state.vf[ft]);
            finishFmacAcc(_mm_sub_ps(vs, vt));
            return;
        }
        case 0x2D: // MSUBA
        {
            const __m128 acc = fastNorm4Vec(m_state.acc);
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 vt = fastNorm4Vec(m_state.vf[ft]);
            finishFmacAcc(_mm_sub_ps(acc, _mm_mul_ps(vs, vt)));
            return;
        }
        case 0x2E: // OPMULA
        {
            const __m128 vs = fastNorm4Vec(m_state.vf[fs]);
            const __m128 vt = fastNorm4Vec(m_state.vf[ft]);
            const __m128 vsRot = _mm_shuffle_ps(vs, vs, _MM_SHUFFLE(3, 0, 2, 1));
            const __m128 vtRot = _mm_shuffle_ps(vt, vt, _MM_SHUFFLE(3, 1, 0, 2));
            const __m128 xyzMask = _mm_castsi128_ps(_mm_set_epi32(0, -1, -1, -1));
            finishFmacAcc(_mm_and_ps(_mm_mul_ps(vsRot, vtRot), xyzMask));
            return;
        }
        case 0x2F:
        case 0x30: // NOP
            return;
        default:
            reportReservedInstruction(true, instr);
            return;
        }
    }

    case 0x30:
    case 0x31:
    case 0x32:
    case 0x33:
    default:
        reportReservedInstruction(true, instr);
        return;
    }
}
