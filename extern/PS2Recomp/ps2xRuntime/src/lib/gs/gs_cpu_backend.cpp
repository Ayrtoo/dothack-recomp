#include "runtime/gs/gs_cpu_backend.h"
#include "runtime/gs/ps2_gs_common.h"
#include "runtime/gs/ps2_gs_psmct16.h"
#include "runtime/gs/ps2_gs_psmct32.h"
#include "runtime/gs/ps2_gs_psmt4.h"
#include "runtime/gs/ps2_gs_psmt8.h"
#include "runtime/gs/ps2_gs_memory.h"
#include "ps2_log.h"
#include <atomic>
#include <chrono>
std::atomic<uint64_t> g_profDrawTriUs{0};
std::atomic<uint64_t> g_profDrawTriCalls{0};
std::atomic<uint64_t> g_profTriFastUs{0};
std::atomic<uint64_t> g_profTriFastCalls{0};
std::atomic<uint64_t> g_profTriSlowUs{0};
std::atomic<uint64_t> g_profTriSlowCalls{0};
std::atomic<uint64_t> g_profTriOmpCalls{0};
std::atomic<uint64_t> g_profTriPx{0};
std::atomic<uint64_t> g_profDrawSprUs{0};
std::atomic<uint64_t> g_profDrawSprCalls{0};
std::atomic<uint64_t> g_profSprOmpCalls{0};
std::atomic<uint64_t> g_profSprPx{0};
std::atomic<uint64_t> g_profClearUs{0};
std::atomic<uint64_t> g_profClearCalls{0};
std::atomic<uint64_t> g_profUploadUs{0};
std::atomic<uint64_t> g_profUploadCalls{0};
std::atomic<uint64_t> g_profUploadBytes{0};
std::atomic<uint64_t> g_profCopyHostUs{0};
std::atomic<uint64_t> g_profCopyHostCalls{0};
std::atomic<uint64_t> g_profTexDecUs{0};
std::atomic<uint64_t> g_profTexHits{0};
std::atomic<uint64_t> g_profTexMisses{0};
std::atomic<uint64_t> g_profTriAteFail{0};
std::atomic<uint64_t> g_profTriZTestLt2{0};
std::atomic<uint64_t> g_profTriDate{0};
std::atomic<uint64_t> g_profTriFge{0};
std::atomic<uint64_t> g_profTriPabe{0};
std::atomic<uint64_t> g_profTriFba{0};
std::atomic<uint64_t> g_profTriFbmsk{0};
std::atomic<uint64_t> g_profTriNotFb32{0};
std::atomic<uint64_t> g_profTriNotZ32{0};
std::atomic<uint64_t> g_profTriZmsk{0};
std::atomic<uint64_t> g_profTriNoCachedTex{0};
std::atomic<uint64_t> g_profTriTexEqFb{0};
std::atomic<uint64_t> g_profTriAbe{0};
std::atomic<uint64_t> g_profTriIip{0};
std::atomic<uint64_t> g_profTriSmall{0};
std::atomic<uint64_t> g_profTriMed{0};
std::atomic<uint64_t> g_profTriLarge{0};
std::atomic<uint64_t> g_profUpCt32{0};
std::atomic<uint64_t> g_profUpCt16{0};
std::atomic<uint64_t> g_profUpT8{0};
std::atomic<uint64_t> g_profUpT4{0};
std::atomic<uint64_t> g_profUpOther{0};
std::atomic<uint64_t> g_profClrCt32{0};
std::atomic<uint64_t> g_profClrCt16{0};
std::atomic<uint64_t> g_profClrMasked{0};
std::atomic<uint64_t> g_profClrPx{0};
std::atomic<uint64_t> g_profTexMissT8{0};
std::atomic<uint64_t> g_profTexMissT4{0};
std::atomic<uint64_t> g_profTexMissCt32{0};
std::atomic<uint64_t> g_profTexMissCt16{0};
std::atomic<uint64_t> g_profTexMissOther{0};
std::atomic<uint64_t> g_profTexDecPx{0};
std::atomic<uint64_t> g_profSprCached{0};
std::atomic<uint64_t> g_profSprDirect32{0};
std::atomic<uint64_t> g_profSprDirect16{0};
std::atomic<uint64_t> g_profSprFallback{0};
std::atomic<uint64_t> g_profSprNonTex{0};
#include <algorithm>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <thread>
#if defined(_MSC_VER)
#include <intrin.h>
#endif
#if defined(__AVX2__) || defined(_M_X64) || defined(__x86_64__)
#include <immintrin.h>
#endif

using namespace GSInternal;

namespace
{
    inline bool isEnvFlagEnabled(const char *name) noexcept
    {
        const char *v = std::getenv(name);
        return v && v[0] != '\0' && v[0] != '0';
    }

    class GsRowPool
    {
    public:
        GsRowPool()
        {
            const unsigned hw = std::thread::hardware_concurrency();
            m_totalWorkers = (hw >= 4u) ? std::min<int>(static_cast<int>(hw / 2u), 8) : (hw >= 2u ? 2 : 1);
            if (m_totalWorkers > 1)
            {
                m_slots = std::make_unique<WorkerSlot[]>(static_cast<size_t>(m_totalWorkers));
                m_threads.reserve(static_cast<size_t>(m_totalWorkers - 1));
                for (int w = 1; w < m_totalWorkers; ++w)
                {
                    m_threads.emplace_back([this, w]() { workerLoop(w); });
                }
            }
        }

        ~GsRowPool()
        {
            if (m_threads.empty())
                return;
            {
                std::lock_guard<std::mutex> lk(m_cvMutex);
                m_stop.store(true, std::memory_order_release);
            }
            m_cv.notify_all();
            for (std::thread &t : m_threads)
            {
                if (t.joinable())
                    t.join();
            }
        }

        template <typename Fn>
        void parallelForRows(int yBegin, int yEndInclusive, Fn &&fn)
        {
            const int totalRows = yEndInclusive - yBegin + 1;
            if (totalRows <= 1 || m_totalWorkers <= 1)
            {
                fn(yBegin, yEndInclusive);
                return;
            }
            bool expected = false;
            if (!m_busy.compare_exchange_strong(expected, true, std::memory_order_acquire))
            {
                fn(yBegin, yEndInclusive);
                return;
            }

            const int blkBegin = yBegin >> 3;
            const int blkEnd = yEndInclusive >> 3;
            const int totalBlks = blkEnd - blkBegin + 1;
            const int active = std::min(m_totalWorkers, totalBlks);
            if (active <= 1)
            {
                m_busy.store(false, std::memory_order_release);
                fn(yBegin, yEndInclusive);
                return;
            }

            m_yBegin = yBegin;
            m_yEnd = yEndInclusive;
            m_blkBegin = blkBegin;
            m_blkEnd = blkEnd;
            m_activeWorkers = active;
            using FnObj = std::remove_reference_t<Fn>;
            m_fnCtx = const_cast<void *>(static_cast<const void *>(std::addressof(fn)));
            m_fnCall = [](void *ctx, int ys, int ye)
            {
                (*static_cast<FnObj *>(ctx))(ys, ye);
            };

            const uint64_t g = ++m_nextGen;
            for (int w = 1; w < active; ++w)
                m_slots[w].cmdGen.store(g, std::memory_order_release);
            std::atomic_thread_fence(std::memory_order_seq_cst);
            bool needNotify = false;
            for (int w = 1; w < active; ++w)
            {
                if (m_slots[w].sleeping.load(std::memory_order_relaxed))
                {
                    needNotify = true;
                    break;
                }
            }
            if (needNotify)
            {
                std::lock_guard<std::mutex> lk(m_cvMutex);
                m_cv.notify_all();
            }

            runWorkerStripes(0);

            for (int w = 1; w < active; ++w)
            {
                while (m_slots[w].doneGen.load(std::memory_order_acquire) != g)
                {
#if defined(_MSC_VER) || defined(__SSE2__)
                    _mm_pause();
#endif
                }
            }

            m_fnCall = nullptr;
            m_fnCtx = nullptr;
            m_busy.store(false, std::memory_order_release);
        }

    private:
        struct alignas(64) WorkerSlot
        {
            std::atomic<uint64_t> cmdGen{0};
            std::atomic<uint64_t> doneGen{0};
            std::atomic<bool> sleeping{false};
        };

        void runWorkerStripes(int workerIdx) const
        {
            const int yMin = m_yBegin;
            const int yMax = m_yEnd;
            const int stride = m_activeWorkers;
            void *const ctx = m_fnCtx;
            auto fn = m_fnCall;
            for (int b = m_blkBegin + workerIdx; b <= m_blkEnd; b += stride)
            {
                const int ys = std::max(yMin, b << 3);
                const int ye = std::min(yMax, (b << 3) + 7);
                if (ys <= ye)
                    fn(ctx, ys, ye);
            }
        }

        void workerLoop(int workerIdx)
        {
            uint64_t localGen = 0;
            WorkerSlot &slot = m_slots[workerIdx];
            for (;;)
            {
                uint64_t target = slot.cmdGen.load(std::memory_order_acquire);
                if (target == localGen)
                {
                    for (int spin = 0; spin < 16000; ++spin)
                    {
#if defined(_MSC_VER) || defined(__SSE2__)
                        _mm_pause();
#endif
                        target = slot.cmdGen.load(std::memory_order_acquire);
                        if (target != localGen || m_stop.load(std::memory_order_acquire))
                            break;
                    }
                    if (target == localGen)
                    {
                        std::unique_lock<std::mutex> lk(m_cvMutex);
                        slot.sleeping.store(true, std::memory_order_release);
                        std::atomic_thread_fence(std::memory_order_seq_cst);
                        m_cv.wait(lk, [&]()
                        {
                            return slot.cmdGen.load(std::memory_order_acquire) != localGen ||
                                   m_stop.load(std::memory_order_acquire);
                        });
                        slot.sleeping.store(false, std::memory_order_relaxed);
                        if (m_stop.load(std::memory_order_acquire))
                            return;
                        target = slot.cmdGen.load(std::memory_order_acquire);
                    }
                }
                if (m_stop.load(std::memory_order_acquire))
                    return;
                localGen = target;
                runWorkerStripes(workerIdx);
                slot.doneGen.store(localGen, std::memory_order_release);
            }
        }

        int m_totalWorkers = 1;
        std::unique_ptr<WorkerSlot[]> m_slots;
        std::vector<std::thread> m_threads;
        std::mutex m_cvMutex;
        std::condition_variable m_cv;
        std::atomic<bool> m_stop{false};
        std::atomic<bool> m_busy{false};
        uint64_t m_nextGen = 0;
        int m_yBegin = 0;
        int m_yEnd = -1;
        int m_blkBegin = 0;
        int m_blkEnd = -1;
        int m_activeWorkers = 1;
        void *m_fnCtx = nullptr;
        void (*m_fnCall)(void *, int, int) = nullptr;
    };

    GsRowPool &getGsRowPool()
    {
        static GsRowPool pool;
        return pool;
    }

#if defined(__AVX2__)
    inline __m256i gsLoadBlock8(const uint32_t *basePtr)
    {
        const uint64_t *pq = reinterpret_cast<const uint64_t *>(basePtr);
        const __m128i lo = _mm_set_epi64x(static_cast<int64_t>(pq[2]), static_cast<int64_t>(pq[0]));
        const __m128i hi = _mm_set_epi64x(static_cast<int64_t>(pq[6]), static_cast<int64_t>(pq[4]));
        return _mm256_inserti128_si256(_mm256_castsi128_si256(lo), hi, 1);
    }

    inline void gsStoreBlock8(uint32_t *basePtr, __m256i v)
    {
        uint64_t *pq = reinterpret_cast<uint64_t *>(basePtr);
        const __m128i lo = _mm256_castsi256_si128(v);
        const __m128i hi = _mm256_extracti128_si256(v, 1);
        pq[0] = static_cast<uint64_t>(_mm_cvtsi128_si64(lo));
        pq[2] = static_cast<uint64_t>(_mm_extract_epi64(lo, 1));
        pq[4] = static_cast<uint64_t>(_mm_cvtsi128_si64(hi));
        pq[6] = static_cast<uint64_t>(_mm_extract_epi64(hi, 1));
    }

    inline __m256i gsAvx2ClampU8(__m256i v)
    {
        return _mm256_min_epi32(_mm256_max_epi32(v, _mm256_setzero_si256()), _mm256_set1_epi32(255));
    }

    inline __m256i gsAvx2StdBlend8(__m256i sr, __m256i sg, __m256i sb, __m256i sa, __m256i oldFb, int csel, uint8_t alphaFix)
    {
        const __m256i mask00FF = _mm256_set1_epi32(0x00FF00FF);
        const __m256i maskFF = _mm256_set1_epi32(0xFF);
        const __m256i max255_16 = _mm256_set1_epi16(255);
        const __m256i zero = _mm256_setzero_si256();
        const __m256i drb = _mm256_and_si256(oldFb, mask00FF);
        const __m256i dg16 = _mm256_and_si256(_mm256_srli_epi32(oldFb, 8), maskFF);
        const __m256i srb = _mm256_or_si256(sr, _mm256_slli_epi32(sb, 16));
        const __m256i cAlpha = (csel == 0) ? sa : ((csel == 1) ? _mm256_srli_epi32(oldFb, 24) : _mm256_set1_epi32(alphaFix));
        const __m256i cAlphaRB = _mm256_or_si256(cAlpha, _mm256_slli_epi32(cAlpha, 16));
        auto blend16 = [&](__m256i s, __m256i d, __m256i a) noexcept -> __m256i
        {
            const __m256i diff = _mm256_sub_epi16(s, d);
            const __m256i lo = _mm256_mullo_epi16(diff, a);
            const __m256i hi = _mm256_mulhi_epi16(diff, a);
            const __m256i scaled = _mm256_or_si256(_mm256_slli_epi16(hi, 9), _mm256_srli_epi16(lo, 7));
            const __m256i sum = _mm256_add_epi16(scaled, d);
            return _mm256_min_epi16(_mm256_max_epi16(sum, zero), max255_16);
        };
        const __m256i rbOut = blend16(srb, drb, cAlphaRB);
        const __m256i gOut = blend16(sg, dg16, cAlpha);
        return _mm256_or_si256(
            rbOut,
            _mm256_or_si256(_mm256_slli_epi32(gOut, 8), _mm256_slli_epi32(sa, 24)));
    }

#if defined(_MSC_VER)
    __declspec(noinline)
#elif defined(__GNUC__)
    __attribute__((noinline))
#endif
    __m256i gsAvx2GenBlend8(__m256i sr, __m256i sg, __m256i sb, __m256i sa, __m256i oldFb,
                            uint8_t asel, uint8_t bsel, uint8_t csel, uint8_t dsel, uint8_t alphaFix)
    {
        const __m256i maskFF = _mm256_set1_epi32(0xFF);
        const __m256i dr = _mm256_and_si256(oldFb, maskFF);
        const __m256i dg = _mm256_and_si256(_mm256_srli_epi32(oldFb, 8), maskFF);
        const __m256i db = _mm256_and_si256(_mm256_srli_epi32(oldFb, 16), maskFF);
        const __m256i cAlpha = (csel == 0u) ? sa : ((csel == 1u) ? _mm256_srli_epi32(oldFb, 24) : _mm256_set1_epi32(alphaFix));
        auto pickV = [](uint8_t sel, __m256i cs, __m256i cd) -> __m256i
        {
            return (sel == 0u) ? cs : ((sel == 1u) ? cd : _mm256_setzero_si256());
        };
        const __m256i ar = pickV(asel, sr, dr), br = pickV(bsel, sr, dr), drOut = pickV(dsel, sr, dr);
        const __m256i ag = pickV(asel, sg, dg), bg = pickV(bsel, sg, dg), dgOut = pickV(dsel, sg, dg);
        const __m256i ab = pickV(asel, sb, db), bb = pickV(bsel, sb, db), dbOut = pickV(dsel, sb, db);
        const __m256i orVec = gsAvx2ClampU8(_mm256_add_epi32(_mm256_srai_epi32(_mm256_mullo_epi32(_mm256_sub_epi32(ar, br), cAlpha), 7), drOut));
        const __m256i ogVec = gsAvx2ClampU8(_mm256_add_epi32(_mm256_srai_epi32(_mm256_mullo_epi32(_mm256_sub_epi32(ag, bg), cAlpha), 7), dgOut));
        const __m256i obVec = gsAvx2ClampU8(_mm256_add_epi32(_mm256_srai_epi32(_mm256_mullo_epi32(_mm256_sub_epi32(ab, bb), cAlpha), 7), dbOut));
        return _mm256_or_si256(
            _mm256_or_si256(orVec, _mm256_slli_epi32(ogVec, 8)),
            _mm256_or_si256(_mm256_slli_epi32(obVec, 16), _mm256_slli_epi32(sa, 24)));
    }

#if defined(_MSC_VER)
    __forceinline
#else
    inline
#endif
    __m256i gsComputeZ328(__m256d zLo, __m256d zHi)
    {
        const __m256d zZero = _mm256_setzero_pd();
        const __m256d zHalf = _mm256_set1_pd(0.5);
        const __m256d zMaxClamp = _mm256_set1_pd(4294967295.0);
        const __m256d zBiasD = _mm256_set1_pd(2147483648.0);
        const __m256i zSignFlip = _mm256_set1_epi32(INT32_MIN);
        const __m256d zcLo = _mm256_min_pd(_mm256_floor_pd(_mm256_add_pd(_mm256_max_pd(zLo, zZero), zHalf)), zMaxClamp);
        const __m256d zcHi = _mm256_min_pd(_mm256_floor_pd(_mm256_add_pd(_mm256_max_pd(zHi, zZero), zHalf)), zMaxClamp);
        const __m128i z32Lo = _mm256_cvttpd_epi32(_mm256_sub_pd(zcLo, zBiasD));
        const __m128i z32Hi = _mm256_cvttpd_epi32(_mm256_sub_pd(zcHi, zBiasD));
        const __m256i zKey8 = _mm256_inserti128_si256(_mm256_castsi128_si256(z32Lo), z32Hi, 1);
        return _mm256_xor_si256(zKey8, zSignFlip);
    }

#if defined(_MSC_VER)
    __forceinline
#else
    inline
#endif
    __m256i gsTestZ32Block8(__m256d zLo, __m256d zHi, __m256i oldZ8, uint32_t ztestMethod, __m256i &outZ8)
    {
        const __m256d zZero = _mm256_setzero_pd();
        const __m256d zHalf = _mm256_set1_pd(0.5);
        const __m256d zMaxClamp = _mm256_set1_pd(4294967295.0);
        const __m256d zBiasD = _mm256_set1_pd(2147483648.0);
        const __m256i zSignFlip = _mm256_set1_epi32(INT32_MIN);
        const __m256i allOnes = _mm256_set1_epi32(-1);
        const __m256d zcLo = _mm256_min_pd(_mm256_floor_pd(_mm256_add_pd(_mm256_max_pd(zLo, zZero), zHalf)), zMaxClamp);
        const __m256d zcHi = _mm256_min_pd(_mm256_floor_pd(_mm256_add_pd(_mm256_max_pd(zHi, zZero), zHalf)), zMaxClamp);
        const __m128i z32Lo = _mm256_cvttpd_epi32(_mm256_sub_pd(zcLo, zBiasD));
        const __m128i z32Hi = _mm256_cvttpd_epi32(_mm256_sub_pd(zcHi, zBiasD));
        const __m256i zKey8 = _mm256_inserti128_si256(_mm256_castsi128_si256(z32Lo), z32Hi, 1);
        const __m256i storedKey8 = _mm256_xor_si256(oldZ8, zSignFlip);
        const __m256i passVec = (ztestMethod == 2u)
            ? _mm256_xor_si256(_mm256_cmpgt_epi32(storedKey8, zKey8), allOnes)
            : _mm256_cmpgt_epi32(zKey8, storedKey8);
        outZ8 = _mm256_xor_si256(zKey8, zSignFlip);
        return passVec;
    }

    inline __m256i gsAvx2AlphaTestMask8(__m256i alpha, uint32_t atst, uint8_t aref)
    {
        const __m256i refVec = _mm256_set1_epi32(static_cast<int>(aref));
        const __m256i allOnes = _mm256_set1_epi32(-1);
        switch (atst)
        {
        case 0u:
            return _mm256_setzero_si256();
        case 1u:
            return allOnes;
        case 2u: // alpha < aref
            return _mm256_cmpgt_epi32(refVec, alpha);
        case 3u: // alpha <= aref
            return _mm256_xor_si256(_mm256_cmpgt_epi32(alpha, refVec), allOnes);
        case 4u: // alpha == aref
            return _mm256_cmpeq_epi32(alpha, refVec);
        case 5u: // alpha >= aref
            return _mm256_xor_si256(_mm256_cmpgt_epi32(refVec, alpha), allOnes);
        case 6u: // alpha > aref
            return _mm256_cmpgt_epi32(alpha, refVec);
        case 7u: // alpha != aref
            return _mm256_xor_si256(_mm256_cmpeq_epi32(alpha, refVec), allOnes);
        default:
            return allOnes;
        }
    }

#if defined(_MSC_VER)
    __forceinline
#else
    inline
#endif
    __m256i gsAvx2SampleRepeat8(const uint32_t *cachedTex, int texW, int texWShift, int maskW, int maskH,
                                 bool linearFilter, __m256 uVec, __m256 vVec)
    {
        const __m256i wMask = _mm256_set1_epi32(maskW);
        const __m256i hMask = _mm256_set1_epi32(maskH);
        if (!linearFilter)
        {
            const __m256i ru = _mm256_and_si256(_mm256_cvttps_epi32(uVec), wMask);
            const __m256i rv = _mm256_and_si256(_mm256_cvttps_epi32(vVec), hMask);
            const __m256i idxVec = _mm256_add_epi32(_mm256_slli_epi32(rv, texWShift), ru);
            const __m128i idxLo = _mm256_castsi256_si128(idxVec);
            const __m128i idxHi = _mm256_extracti128_si256(idxVec, 1);
            const uint64_t p01 = static_cast<uint64_t>(_mm_cvtsi128_si64(idxLo));
            const uint64_t p23 = static_cast<uint64_t>(_mm_extract_epi64(idxLo, 1));
            const uint64_t p45 = static_cast<uint64_t>(_mm_cvtsi128_si64(idxHi));
            const uint64_t p67 = static_cast<uint64_t>(_mm_extract_epi64(idxHi, 1));
            return _mm256_set_epi32(
                static_cast<int>(cachedTex[static_cast<uint32_t>(p67 >> 32)]),
                static_cast<int>(cachedTex[static_cast<uint32_t>(p67)]),
                static_cast<int>(cachedTex[static_cast<uint32_t>(p45 >> 32)]),
                static_cast<int>(cachedTex[static_cast<uint32_t>(p45)]),
                static_cast<int>(cachedTex[static_cast<uint32_t>(p23 >> 32)]),
                static_cast<int>(cachedTex[static_cast<uint32_t>(p23)]),
                static_cast<int>(cachedTex[static_cast<uint32_t>(p01 >> 32)]),
                static_cast<int>(cachedTex[static_cast<uint32_t>(p01)]));
        }
        const __m256i iZero = _mm256_setzero_si256();
        const __m256 half = _mm256_set1_ps(0.5f);
        const __m256 su = _mm256_sub_ps(uVec, half);
        const __m256 sv = _mm256_sub_ps(vVec, half);
        const __m256 fu0 = _mm256_floor_ps(su);
        const __m256 fv0 = _mm256_floor_ps(sv);
        const __m256i u0 = _mm256_cvttps_epi32(fu0);
        const __m256i v0 = _mm256_cvttps_epi32(fv0);
        const __m256 f256 = _mm256_set1_ps(256.0f);
        const __m256i i255 = _mm256_set1_epi32(255);
        const __m256i fx8 = _mm256_min_epi32(_mm256_max_epi32(_mm256_cvttps_epi32(_mm256_mul_ps(_mm256_sub_ps(su, fu0), f256)), iZero), i255);
        const __m256i fy8 = _mm256_min_epi32(_mm256_max_epi32(_mm256_cvttps_epi32(_mm256_mul_ps(_mm256_sub_ps(sv, fv0), f256)), iZero), i255);
        const __m256i i256 = _mm256_set1_epi32(256);
        const __m256i ifx8 = _mm256_sub_epi32(i256, fx8);
        const __m256i ify8 = _mm256_sub_epi32(i256, fy8);
        const __m256i w10 = _mm256_srli_epi16(_mm256_mullo_epi16(fx8, ify8), 8);
        const __m256i w01 = _mm256_srli_epi16(_mm256_mullo_epi16(ifx8, fy8), 8);
        const __m256i w11 = _mm256_srli_epi16(_mm256_mullo_epi16(fx8, fy8), 8);
        const __m256i w00 = _mm256_sub_epi32(i256, _mm256_add_epi32(_mm256_add_epi32(w10, w01), w11));

        const __m256i ones = _mm256_set1_epi32(1);
        const __m256i ru0 = _mm256_and_si256(u0, wMask);
        const __m256i v0Wrap = _mm256_and_si256(v0, hMask);
        const __m256i rv0 = _mm256_slli_epi32(v0Wrap, texWShift);
        const __m256i idxVec00 = _mm256_add_epi32(rv0, ru0);

        const __m128i idx00Lo = _mm256_castsi256_si128(idxVec00);
        const __m128i idx00Hi = _mm256_extracti128_si256(idxVec00, 1);
        const uint64_t q01 = static_cast<uint64_t>(_mm_cvtsi128_si64(idx00Lo));
        const uint64_t q23 = static_cast<uint64_t>(_mm_extract_epi64(idx00Lo, 1));
        const uint64_t q45 = static_cast<uint64_t>(_mm_cvtsi128_si64(idx00Hi));
        const uint64_t q67 = static_cast<uint64_t>(_mm_extract_epi64(idx00Hi, 1));
        const uint32_t i00_0 = static_cast<uint32_t>(q01), i00_1 = static_cast<uint32_t>(q01 >> 32);
        const uint32_t i00_2 = static_cast<uint32_t>(q23), i00_3 = static_cast<uint32_t>(q23 >> 32);
        const uint32_t i00_4 = static_cast<uint32_t>(q45), i00_5 = static_cast<uint32_t>(q45 >> 32);
        const uint32_t i00_6 = static_cast<uint32_t>(q67), i00_7 = static_cast<uint32_t>(q67 >> 32);

        const __m256i wrapAny = _mm256_or_si256(_mm256_cmpeq_epi32(ru0, wMask), _mm256_cmpeq_epi32(v0Wrap, hMask));
        __m256i c00, c10, c01, c11;
        if (_mm256_movemask_ps(_mm256_castsi256_ps(wrapAny)) == 0)
        {
            auto loadPair = [](const uint32_t *ptr) noexcept -> long long
            {
                uint64_t val;
                std::memcpy(&val, ptr, sizeof(val));
                return static_cast<long long>(val);
            };
            const uint32_t *const row1Base = cachedTex + texW;
            const __m256i p0a = _mm256_set_epi64x(
                loadPair(cachedTex + i00_3), loadPair(cachedTex + i00_2),
                loadPair(cachedTex + i00_1), loadPair(cachedTex + i00_0));
            const __m256i p0b = _mm256_set_epi64x(
                loadPair(cachedTex + i00_7), loadPair(cachedTex + i00_6),
                loadPair(cachedTex + i00_5), loadPair(cachedTex + i00_4));
            const __m256i p1a = _mm256_set_epi64x(
                loadPair(row1Base + i00_3), loadPair(row1Base + i00_2),
                loadPair(row1Base + i00_1), loadPair(row1Base + i00_0));
            const __m256i p1b = _mm256_set_epi64x(
                loadPair(row1Base + i00_7), loadPair(row1Base + i00_6),
                loadPair(row1Base + i00_5), loadPair(row1Base + i00_4));
            c00 = _mm256_permute4x64_epi64(
                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(p0a), _mm256_castsi256_ps(p0b), _MM_SHUFFLE(2, 0, 2, 0))),
                _MM_SHUFFLE(3, 1, 2, 0));
            c10 = _mm256_permute4x64_epi64(
                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(p0a), _mm256_castsi256_ps(p0b), _MM_SHUFFLE(3, 1, 3, 1))),
                _MM_SHUFFLE(3, 1, 2, 0));
            c01 = _mm256_permute4x64_epi64(
                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(p1a), _mm256_castsi256_ps(p1b), _MM_SHUFFLE(2, 0, 2, 0))),
                _MM_SHUFFLE(3, 1, 2, 0));
            c11 = _mm256_permute4x64_epi64(
                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(p1a), _mm256_castsi256_ps(p1b), _MM_SHUFFLE(3, 1, 3, 1))),
                _MM_SHUFFLE(3, 1, 2, 0));
        }
        else
        {
            const __m256i ru1 = _mm256_and_si256(_mm256_add_epi32(u0, ones), wMask);
            const __m256i rv1 = _mm256_slli_epi32(_mm256_and_si256(_mm256_add_epi32(v0, ones), hMask), texWShift);
            auto loadFromVec = [&](__m256i vIdx) noexcept -> __m256i
            {
                const __m128i lo = _mm256_castsi256_si128(vIdx);
                const __m128i hi = _mm256_extracti128_si256(vIdx, 1);
                const uint64_t a = static_cast<uint64_t>(_mm_cvtsi128_si64(lo));
                const uint64_t b = static_cast<uint64_t>(_mm_extract_epi64(lo, 1));
                const uint64_t c = static_cast<uint64_t>(_mm_cvtsi128_si64(hi));
                const uint64_t d = static_cast<uint64_t>(_mm_extract_epi64(hi, 1));
                return _mm256_set_epi32(
                    static_cast<int>(cachedTex[static_cast<uint32_t>(d >> 32)]),
                    static_cast<int>(cachedTex[static_cast<uint32_t>(d)]),
                    static_cast<int>(cachedTex[static_cast<uint32_t>(c >> 32)]),
                    static_cast<int>(cachedTex[static_cast<uint32_t>(c)]),
                    static_cast<int>(cachedTex[static_cast<uint32_t>(b >> 32)]),
                    static_cast<int>(cachedTex[static_cast<uint32_t>(b)]),
                    static_cast<int>(cachedTex[static_cast<uint32_t>(a >> 32)]),
                    static_cast<int>(cachedTex[static_cast<uint32_t>(a)]));
            };
            c00 = _mm256_set_epi32(
                static_cast<int>(cachedTex[i00_7]), static_cast<int>(cachedTex[i00_6]),
                static_cast<int>(cachedTex[i00_5]), static_cast<int>(cachedTex[i00_4]),
                static_cast<int>(cachedTex[i00_3]), static_cast<int>(cachedTex[i00_2]),
                static_cast<int>(cachedTex[i00_1]), static_cast<int>(cachedTex[i00_0]));
            c10 = loadFromVec(_mm256_add_epi32(rv0, ru1));
            c01 = loadFromVec(_mm256_add_epi32(rv1, ru0));
            c11 = loadFromVec(_mm256_add_epi32(rv1, ru1));
        }

        const __m256i w00_16 = _mm256_or_si256(w00, _mm256_slli_epi32(w00, 16));
        const __m256i w10_16 = _mm256_or_si256(w10, _mm256_slli_epi32(w10, 16));
        const __m256i w01_16 = _mm256_or_si256(w01, _mm256_slli_epi32(w01, 16));
        const __m256i w11_16 = _mm256_or_si256(w11, _mm256_slli_epi32(w11, 16));

        const __m256i mask00FF = _mm256_set1_epi32(0x00FF00FF);
        const __m256i rbSum = _mm256_add_epi16(
            _mm256_add_epi16(_mm256_mullo_epi16(_mm256_and_si256(c00, mask00FF), w00_16),
                             _mm256_mullo_epi16(_mm256_and_si256(c10, mask00FF), w10_16)),
            _mm256_add_epi16(_mm256_mullo_epi16(_mm256_and_si256(c01, mask00FF), w01_16),
                             _mm256_mullo_epi16(_mm256_and_si256(c11, mask00FF), w11_16)));
        const __m256i rb = _mm256_and_si256(_mm256_srli_epi16(rbSum, 8), mask00FF);

        const __m256i gaSum = _mm256_add_epi16(
            _mm256_add_epi16(_mm256_mullo_epi16(_mm256_srli_epi16(c00, 8), w00_16),
                             _mm256_mullo_epi16(_mm256_srli_epi16(c10, 8), w10_16)),
            _mm256_add_epi16(_mm256_mullo_epi16(_mm256_srli_epi16(c01, 8), w01_16),
                             _mm256_mullo_epi16(_mm256_srli_epi16(c11, 8), w11_16)));
        const __m256i ga = _mm256_and_si256(gaSum, _mm256_set1_epi32(static_cast<int>(0xFF00FF00u)));
        return _mm256_or_si256(rb, ga);
    }

#if defined(_MSC_VER)
    __declspec(noinline)
#elif defined(__GNUC__)
    __attribute__((noinline))
#endif
    __m256i gsAvx2SampleClamp8(const uint32_t *cachedTex, int texW, int texWShift, int maskW, int maskH,
                               bool clampU, bool clampV, bool linearFilter, __m256 uVec, __m256 vVec)
    {
        const __m256i wMask = _mm256_set1_epi32(maskW);
        const __m256i hMask = _mm256_set1_epi32(maskH);
        const __m256i iZero = _mm256_setzero_si256();
        if (!linearFilter)
        {
            const __m256i uInt = _mm256_cvttps_epi32(uVec);
            const __m256i vInt = _mm256_cvttps_epi32(vVec);
            const __m256i ru = clampU ? _mm256_min_epi32(_mm256_max_epi32(uInt, iZero), wMask) : _mm256_and_si256(uInt, wMask);
            const __m256i rv = clampV ? _mm256_min_epi32(_mm256_max_epi32(vInt, iZero), hMask) : _mm256_and_si256(vInt, hMask);
            const __m256i idxVec = _mm256_add_epi32(_mm256_slli_epi32(rv, texWShift), ru);
            const __m128i idxLo = _mm256_castsi256_si128(idxVec);
            const __m128i idxHi = _mm256_extracti128_si256(idxVec, 1);
            const uint64_t p01 = static_cast<uint64_t>(_mm_cvtsi128_si64(idxLo));
            const uint64_t p23 = static_cast<uint64_t>(_mm_extract_epi64(idxLo, 1));
            const uint64_t p45 = static_cast<uint64_t>(_mm_cvtsi128_si64(idxHi));
            const uint64_t p67 = static_cast<uint64_t>(_mm_extract_epi64(idxHi, 1));
            return _mm256_set_epi32(
                static_cast<int>(cachedTex[static_cast<uint32_t>(p67 >> 32)]),
                static_cast<int>(cachedTex[static_cast<uint32_t>(p67)]),
                static_cast<int>(cachedTex[static_cast<uint32_t>(p45 >> 32)]),
                static_cast<int>(cachedTex[static_cast<uint32_t>(p45)]),
                static_cast<int>(cachedTex[static_cast<uint32_t>(p23 >> 32)]),
                static_cast<int>(cachedTex[static_cast<uint32_t>(p23)]),
                static_cast<int>(cachedTex[static_cast<uint32_t>(p01 >> 32)]),
                static_cast<int>(cachedTex[static_cast<uint32_t>(p01)]));
        }
        const __m256 half = _mm256_set1_ps(0.5f);
        const __m256 su = _mm256_sub_ps(uVec, half);
        const __m256 sv = _mm256_sub_ps(vVec, half);
        const __m256 fu0 = _mm256_floor_ps(su);
        const __m256 fv0 = _mm256_floor_ps(sv);
        const __m256i u0 = _mm256_cvttps_epi32(fu0);
        const __m256i v0 = _mm256_cvttps_epi32(fv0);
        const __m256 f256 = _mm256_set1_ps(256.0f);
        const __m256i i255 = _mm256_set1_epi32(255);
        const __m256i fx8 = _mm256_min_epi32(_mm256_max_epi32(_mm256_cvttps_epi32(_mm256_mul_ps(_mm256_sub_ps(su, fu0), f256)), iZero), i255);
        const __m256i fy8 = _mm256_min_epi32(_mm256_max_epi32(_mm256_cvttps_epi32(_mm256_mul_ps(_mm256_sub_ps(sv, fv0), f256)), iZero), i255);
        const __m256i i256 = _mm256_set1_epi32(256);
        const __m256i ifx8 = _mm256_sub_epi32(i256, fx8);
        const __m256i ify8 = _mm256_sub_epi32(i256, fy8);
        const __m256i w10 = _mm256_srli_epi16(_mm256_mullo_epi16(fx8, ify8), 8);
        const __m256i w01 = _mm256_srli_epi16(_mm256_mullo_epi16(ifx8, fy8), 8);
        const __m256i w11 = _mm256_srli_epi16(_mm256_mullo_epi16(fx8, fy8), 8);
        const __m256i w00 = _mm256_sub_epi32(i256, _mm256_add_epi32(_mm256_add_epi32(w10, w01), w11));

        const __m256i ones = _mm256_set1_epi32(1);
        const __m256i ru0 = clampU ? _mm256_min_epi32(_mm256_max_epi32(u0, iZero), wMask) : _mm256_and_si256(u0, wMask);
        const __m256i v0Wrap = clampV ? _mm256_min_epi32(_mm256_max_epi32(v0, iZero), hMask) : _mm256_and_si256(v0, hMask);
        const __m256i rv0 = _mm256_slli_epi32(v0Wrap, texWShift);
        const __m256i idxVec00 = _mm256_add_epi32(rv0, ru0);

        const __m128i idx00Lo = _mm256_castsi256_si128(idxVec00);
        const __m128i idx00Hi = _mm256_extracti128_si256(idxVec00, 1);
        const uint64_t q01 = static_cast<uint64_t>(_mm_cvtsi128_si64(idx00Lo));
        const uint64_t q23 = static_cast<uint64_t>(_mm_extract_epi64(idx00Lo, 1));
        const uint64_t q45 = static_cast<uint64_t>(_mm_cvtsi128_si64(idx00Hi));
        const uint64_t q67 = static_cast<uint64_t>(_mm_extract_epi64(idx00Hi, 1));
        const uint32_t i00_0 = static_cast<uint32_t>(q01), i00_1 = static_cast<uint32_t>(q01 >> 32);
        const uint32_t i00_2 = static_cast<uint32_t>(q23), i00_3 = static_cast<uint32_t>(q23 >> 32);
        const uint32_t i00_4 = static_cast<uint32_t>(q45), i00_5 = static_cast<uint32_t>(q45 >> 32);
        const uint32_t i00_6 = static_cast<uint32_t>(q67), i00_7 = static_cast<uint32_t>(q67 >> 32);

        const __m256i signBias = _mm256_set1_epi32(INT32_MIN);
        const __m256i allOnes = _mm256_set1_epi32(-1);
        const __m256i badU = clampU
            ? _mm256_xor_si256(_mm256_cmpgt_epi32(_mm256_xor_si256(wMask, signBias), _mm256_xor_si256(u0, signBias)), allOnes)
            : _mm256_cmpeq_epi32(ru0, wMask);
        const __m256i badV = clampV
            ? _mm256_xor_si256(_mm256_cmpgt_epi32(_mm256_xor_si256(hMask, signBias), _mm256_xor_si256(v0, signBias)), allOnes)
            : _mm256_cmpeq_epi32(v0Wrap, hMask);
        const __m256i wrapAny = _mm256_or_si256(badU, badV);
        __m256i c00, c10, c01, c11;
        if (_mm256_movemask_ps(_mm256_castsi256_ps(wrapAny)) == 0)
        {
            auto loadPair = [](const uint32_t *ptr) noexcept -> long long
            {
                uint64_t val;
                std::memcpy(&val, ptr, sizeof(val));
                return static_cast<long long>(val);
            };
            const uint32_t *const row1Base = cachedTex + texW;
            const __m256i p0a = _mm256_set_epi64x(
                loadPair(cachedTex + i00_3), loadPair(cachedTex + i00_2),
                loadPair(cachedTex + i00_1), loadPair(cachedTex + i00_0));
            const __m256i p0b = _mm256_set_epi64x(
                loadPair(cachedTex + i00_7), loadPair(cachedTex + i00_6),
                loadPair(cachedTex + i00_5), loadPair(cachedTex + i00_4));
            const __m256i p1a = _mm256_set_epi64x(
                loadPair(row1Base + i00_3), loadPair(row1Base + i00_2),
                loadPair(row1Base + i00_1), loadPair(row1Base + i00_0));
            const __m256i p1b = _mm256_set_epi64x(
                loadPair(row1Base + i00_7), loadPair(row1Base + i00_6),
                loadPair(row1Base + i00_5), loadPair(row1Base + i00_4));
            c00 = _mm256_permute4x64_epi64(
                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(p0a), _mm256_castsi256_ps(p0b), _MM_SHUFFLE(2, 0, 2, 0))),
                _MM_SHUFFLE(3, 1, 2, 0));
            c10 = _mm256_permute4x64_epi64(
                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(p0a), _mm256_castsi256_ps(p0b), _MM_SHUFFLE(3, 1, 3, 1))),
                _MM_SHUFFLE(3, 1, 2, 0));
            c01 = _mm256_permute4x64_epi64(
                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(p1a), _mm256_castsi256_ps(p1b), _MM_SHUFFLE(2, 0, 2, 0))),
                _MM_SHUFFLE(3, 1, 2, 0));
            c11 = _mm256_permute4x64_epi64(
                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(p1a), _mm256_castsi256_ps(p1b), _MM_SHUFFLE(3, 1, 3, 1))),
                _MM_SHUFFLE(3, 1, 2, 0));
        }
        else
        {
            const __m256i u1 = _mm256_add_epi32(u0, ones);
            const __m256i v1 = _mm256_add_epi32(v0, ones);
            const __m256i ru1 = clampU ? _mm256_min_epi32(_mm256_max_epi32(u1, iZero), wMask) : _mm256_and_si256(u1, wMask);
            const __m256i rv1 = _mm256_slli_epi32(clampV ? _mm256_min_epi32(_mm256_max_epi32(v1, iZero), hMask) : _mm256_and_si256(v1, hMask), texWShift);
            auto loadFromVec = [&](__m256i vIdx) noexcept -> __m256i
            {
                const __m128i lo = _mm256_castsi256_si128(vIdx);
                const __m128i hi = _mm256_extracti128_si256(vIdx, 1);
                const uint64_t a = static_cast<uint64_t>(_mm_cvtsi128_si64(lo));
                const uint64_t b = static_cast<uint64_t>(_mm_extract_epi64(lo, 1));
                const uint64_t c = static_cast<uint64_t>(_mm_cvtsi128_si64(hi));
                const uint64_t d = static_cast<uint64_t>(_mm_extract_epi64(hi, 1));
                return _mm256_set_epi32(
                    static_cast<int>(cachedTex[static_cast<uint32_t>(d >> 32)]),
                    static_cast<int>(cachedTex[static_cast<uint32_t>(d)]),
                    static_cast<int>(cachedTex[static_cast<uint32_t>(c >> 32)]),
                    static_cast<int>(cachedTex[static_cast<uint32_t>(c)]),
                    static_cast<int>(cachedTex[static_cast<uint32_t>(b >> 32)]),
                    static_cast<int>(cachedTex[static_cast<uint32_t>(b)]),
                    static_cast<int>(cachedTex[static_cast<uint32_t>(a >> 32)]),
                    static_cast<int>(cachedTex[static_cast<uint32_t>(a)]));
            };
            c00 = _mm256_set_epi32(
                static_cast<int>(cachedTex[i00_7]), static_cast<int>(cachedTex[i00_6]),
                static_cast<int>(cachedTex[i00_5]), static_cast<int>(cachedTex[i00_4]),
                static_cast<int>(cachedTex[i00_3]), static_cast<int>(cachedTex[i00_2]),
                static_cast<int>(cachedTex[i00_1]), static_cast<int>(cachedTex[i00_0]));
            c10 = loadFromVec(_mm256_add_epi32(rv0, ru1));
            c01 = loadFromVec(_mm256_add_epi32(rv1, ru0));
            c11 = loadFromVec(_mm256_add_epi32(rv1, ru1));
        }

        const __m256i w00_16 = _mm256_or_si256(w00, _mm256_slli_epi32(w00, 16));
        const __m256i w10_16 = _mm256_or_si256(w10, _mm256_slli_epi32(w10, 16));
        const __m256i w01_16 = _mm256_or_si256(w01, _mm256_slli_epi32(w01, 16));
        const __m256i w11_16 = _mm256_or_si256(w11, _mm256_slli_epi32(w11, 16));

        const __m256i mask00FF = _mm256_set1_epi32(0x00FF00FF);
        const __m256i rbSum = _mm256_add_epi16(
            _mm256_add_epi16(_mm256_mullo_epi16(_mm256_and_si256(c00, mask00FF), w00_16),
                             _mm256_mullo_epi16(_mm256_and_si256(c10, mask00FF), w10_16)),
            _mm256_add_epi16(_mm256_mullo_epi16(_mm256_and_si256(c01, mask00FF), w01_16),
                             _mm256_mullo_epi16(_mm256_and_si256(c11, mask00FF), w11_16)));
        const __m256i rb = _mm256_and_si256(_mm256_srli_epi16(rbSum, 8), mask00FF);

        const __m256i gaSum = _mm256_add_epi16(
            _mm256_add_epi16(_mm256_mullo_epi16(_mm256_srli_epi16(c00, 8), w00_16),
                             _mm256_mullo_epi16(_mm256_srli_epi16(c10, 8), w10_16)),
            _mm256_add_epi16(_mm256_mullo_epi16(_mm256_srli_epi16(c01, 8), w01_16),
                             _mm256_mullo_epi16(_mm256_srli_epi16(c11, 8), w11_16)));
        const __m256i ga = _mm256_and_si256(gaSum, _mm256_set1_epi32(static_cast<int>(0xFF00FF00u)));
        return _mm256_or_si256(rb, ga);
    }

    struct SpriteAvxSlowCtx
    {
        uint32_t *vram32;
        __m256i baseRVec;
        __m256i baseGVec;
        __m256i baseBVec;
        __m256i baseAVec;
        __m256i z1Vec;
        __m256i z1KeyVec;
        __m256i fbmskVec;
        uint32_t fbmsk;
        uint32_t ztestMethod;
        uint32_t atst;
        uint8_t baseA;
        uint8_t aref;
        uint8_t asel;
        uint8_t bsel;
        uint8_t csel;
        uint8_t dsel;
        uint8_t alphaFix;
        bool texHasAlpha;
        bool noModulate;
        bool noModulateRgb;
        bool fastZ24;
        bool zWriteEnabled;
        bool alphaSimplePass;
        bool abe;
        bool stdAlphaBlend;
        bool fbaBit;
    };

#if defined(_MSC_VER)
    __declspec(noinline)
#elif defined(__GNUC__)
    __attribute__((noinline))
#endif
    void gsEmitSpriteAvx8Slow(const SpriteAvxSlowCtx &ctx, int bx, uint32_t fbBaseIdx, __m256i texel8,
                              const uint16_t *zRowTbl, uint32_t zPageRow, __m256i xActiveMask, bool hasXMask)
    {
        const __m256i maskFF = _mm256_set1_epi32(0xFF);
        const __m256i rgbMask = _mm256_set1_epi32(0x00FFFFFF);
        const __m256i maskTopByte = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
        const __m256i max255 = _mm256_set1_epi32(255);
        const __m256i allOnes = _mm256_set1_epi32(-1);
        const __m256i zeroI = _mm256_setzero_si256();
        const __m256i zSignFlip = _mm256_set1_epi32(INT32_MIN);
        const __m256i fbaMaskVec = _mm256_set1_epi32(static_cast<int>(0x80000000u));

        __m256i sr = _mm256_and_si256(texel8, maskFF);
        __m256i sg = _mm256_and_si256(_mm256_srli_epi32(texel8, 8), maskFF);
        __m256i sb = _mm256_and_si256(_mm256_srli_epi32(texel8, 16), maskFF);
        __m256i sa = ctx.texHasAlpha ? _mm256_srli_epi32(texel8, 24) : ctx.baseAVec;
        if (!ctx.noModulate)
        {
            if (!ctx.noModulateRgb)
            {
                sr = _mm256_min_epi32(_mm256_srli_epi32(_mm256_mullo_epi16(sr, ctx.baseRVec), 7), max255);
                sg = _mm256_min_epi32(_mm256_srli_epi32(_mm256_mullo_epi16(sg, ctx.baseGVec), 7), max255);
                sb = _mm256_min_epi32(_mm256_srli_epi32(_mm256_mullo_epi16(sb, ctx.baseBVec), 7), max255);
            }
            if (ctx.texHasAlpha && ctx.baseA != 128u)
                sa = _mm256_min_epi32(_mm256_srli_epi32(_mm256_mullo_epi16(sa, ctx.baseAVec), 7), max255);
        }

        const uint32_t zBaseIdx = (ctx.ztestMethod >= 2u || ctx.zWriteEnabled)
            ? ((((zPageRow + (static_cast<uint32_t>(bx) >> 6u)) << 11u) + zRowTbl[bx & 63]) & 0xFFFFFu)
            : 0u;
        __m256i oldZ8 = zeroI;
        __m256i writeMask = hasXMask ? xActiveMask : allOnes;
        if (ctx.ztestMethod >= 2u)
        {
            oldZ8 = gsLoadBlock8(ctx.vram32 + zBaseIdx);
            __m256i zPassVec;
            if (ctx.fastZ24)
            {
                const __m256i storedZ8 = _mm256_and_si256(oldZ8, rgbMask);
                zPassVec = (ctx.ztestMethod == 2u)
                    ? _mm256_xor_si256(_mm256_cmpgt_epi32(storedZ8, ctx.z1Vec), allOnes)
                    : _mm256_cmpgt_epi32(ctx.z1Vec, storedZ8);
            }
            else
            {
                const __m256i storedKey8 = _mm256_xor_si256(oldZ8, zSignFlip);
                zPassVec = (ctx.ztestMethod == 2u)
                    ? _mm256_xor_si256(_mm256_cmpgt_epi32(storedKey8, ctx.z1KeyVec), allOnes)
                    : _mm256_cmpgt_epi32(ctx.z1KeyVec, storedKey8);
            }
            writeMask = hasXMask ? _mm256_and_si256(zPassVec, xActiveMask) : zPassVec;
            if (_mm256_movemask_ps(_mm256_castsi256_ps(writeMask)) == 0)
                return;
        }
        if (!ctx.alphaSimplePass)
        {
            const __m256i atePass = gsAvx2AlphaTestMask8(sa, ctx.atst, ctx.aref);
            writeMask = _mm256_and_si256(writeMask, atePass);
            if (_mm256_movemask_ps(_mm256_castsi256_ps(writeMask)) == 0)
                return;
        }

        const int writeInt = (hasXMask || ctx.ztestMethod >= 2u || !ctx.alphaSimplePass)
            ? _mm256_movemask_ps(_mm256_castsi256_ps(writeMask))
            : 0xFF;
        if (writeInt != 0 && ctx.fbmsk != 0xFFFFFFFFu)
        {
            const bool needOldFb = ctx.abe || (writeInt != 0xFF) || (ctx.fbmsk != 0u);
            const __m256i oldFb8 = needOldFb ? gsLoadBlock8(ctx.vram32 + fbBaseIdx) : zeroI;
            __m256i pixel8;
            if (ctx.abe)
            {
                pixel8 = ctx.stdAlphaBlend
                    ? gsAvx2StdBlend8(sr, sg, sb, sa, oldFb8, static_cast<int>(ctx.csel), ctx.alphaFix)
                    : gsAvx2GenBlend8(sr, sg, sb, sa, oldFb8, ctx.asel, ctx.bsel, ctx.csel, ctx.dsel, ctx.alphaFix);
            }
            else
            {
                pixel8 = _mm256_or_si256(
                    _mm256_or_si256(sr, _mm256_slli_epi32(sg, 8)),
                    _mm256_or_si256(_mm256_slli_epi32(sb, 16), _mm256_slli_epi32(sa, 24)));
            }
            if (ctx.fbaBit)
                pixel8 = _mm256_or_si256(pixel8, fbaMaskVec);
            if (ctx.fbmsk != 0u)
            {
                pixel8 = _mm256_or_si256(
                    _mm256_andnot_si256(ctx.fbmskVec, pixel8),
                    _mm256_and_si256(oldFb8, ctx.fbmskVec));
            }
            if (writeInt != 0xFF)
                pixel8 = _mm256_blendv_epi8(oldFb8, pixel8, writeMask);
            gsStoreBlock8(ctx.vram32 + fbBaseIdx, pixel8);
        }
        if (ctx.zWriteEnabled && writeInt != 0)
        {
            if (ctx.ztestMethod < 2u && (ctx.fastZ24 || writeInt != 0xFF))
                oldZ8 = gsLoadBlock8(ctx.vram32 + zBaseIdx);
            const __m256i newZ = ctx.fastZ24
                ? _mm256_or_si256(_mm256_and_si256(oldZ8, maskTopByte), ctx.z1Vec)
                : ctx.z1Vec;
            const __m256i outZ = (writeInt == 0xFF) ? newZ : _mm256_blendv_epi8(oldZ8, newZ, writeMask);
            gsStoreBlock8(ctx.vram32 + zBaseIdx, outZ);
        }
    }
#endif

    float fabsQ(float q)
    {
        return (std::fabs(q) > 1.0e-20f) ? q : 1.0f;
    }

    u16 Rgba8888ToRgba5551(u32 c)
    {
        uint32_t r = ((c >> 0) & 0xFF) >> 3;
        uint32_t g = ((c >> 8) & 0xFF) >> 3;
        uint32_t b = ((c >> 16) & 0xFF) >> 3;
        uint32_t a = ((c >> 24) & 0xFF) >> 7;

        return (r | (g << 5) | (b << 10) | (a << 15));
    }

    u32 Rgba5551ToRgba8888(u16 c)
    {
        u32 r = ((c >> 0) & 0x1F) << 3;
        u32 g = ((c >> 5) & 0x1F) << 3;
        u32 b = ((c >> 10) & 0x1F) << 3;
        u32 a = ((c >> 15) & 0x01) << 7;

        return (r | (g << 8) | (b << 16) | (a << 24));
    }

    u32 pack32(u8 r, u8 g, u8 b, u8 a)
    {
        return static_cast<u32>(r) | (g << 8) | (b << 16) | (a << 24);
    }

    uint32_t applyTexa(const GSTexaReg &texa, uint8_t psm, uint32_t texel)
    {
        if (psm == GS_PSM_CT32)
            return texel;

        const uint8_t r = static_cast<uint8_t>(texel & 0xFFu);
        const uint8_t g = static_cast<uint8_t>((texel >> 8) & 0xFFu);
        const uint8_t b = static_cast<uint8_t>((texel >> 16) & 0xFFu);
        const bool rgbZero = r == 0u && g == 0u && b == 0u;
        uint8_t a = static_cast<uint8_t>((texel >> 24) & 0xFFu);

        switch (psm)
        {
        case GS_PSM_CT24:
            a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            if ((a & 0x80u) != 0u)
                a = texa.ta1;
            else
                a = (texa.aem && rgbZero) ? 0u : texa.ta0;
            break;
        default:
            break;
        }

        return (texel & 0x00FFFFFFu) | (static_cast<uint32_t>(a) << 24);
    }

    uint32_t addrPSMCT16Family(uint32_t basePtr, uint32_t width, uint8_t psm, uint32_t x, uint32_t y)
    {
        switch (psm)
        {
        case GS_PSM_CT16:
            return GSPSMCT16::addrPSMCT16(basePtr, width, x, y);
        case GS_PSM_CT16S:
            return GSPSMCT16::addrPSMCT16S(basePtr, width, x, y);
        case GS_PSM_Z16:
            return GSPSMCT16::addrPSMZ16(basePtr, width, x, y);
        case GS_PSM_Z16S:
            return GSPSMCT16::addrPSMZ16S(basePtr, width, x, y);
        default:
            return 0u;
        }
    }

    std::atomic<uint32_t> s_debugPrimitiveCount{0};
    std::atomic<uint32_t> s_debugPixelCount{0};
    std::atomic<uint32_t> s_debugContext1PrimitiveCount{0};
    std::atomic<uint32_t> s_debugFbp150PixelCount{0};

    int wrapTextureCoordinate(int coordinate,
                              int textureSize,
                              uint8_t mode,
                              uint16_t regionMin,
                              uint16_t regionMax)
    {
        switch (mode & 0x3u)
        {
        case 0: // REPEAT
            return static_cast<int>(static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(textureSize - 1));
        case 1: // CLAMP
            return clampInt(coordinate, 0, textureSize - 1);
        case 2: // REGION_CLAMP
            return std::min(std::max(coordinate, static_cast<int>(regionMin)), static_cast<int>(regionMax));
        case 3: // REGION_REPEAT
            return static_cast<int>((static_cast<uint32_t>(coordinate) & static_cast<uint32_t>(regionMin)) | static_cast<uint32_t>(regionMax));
        default:
            return coordinate;
        }
    }

    bool passesAlphaTest(uint64_t testReg, uint8_t alpha)
    {
        if ((testReg & 0x1u) == 0u)
            return true;

        const uint8_t atst = static_cast<uint8_t>((testReg >> 1) & 0x7u);
        const uint8_t aref = static_cast<uint8_t>((testReg >> 4) & 0xFFu);

        switch (atst)
        {
        case 0:
            return false;
        case 1:
            return true;
        case 2:
            return alpha < aref;
        case 3:
            return alpha <= aref;
        case 4:
            return alpha == aref;
        case 5:
            return alpha >= aref;
        case 6:
            return alpha > aref;
        case 7:
            return alpha != aref;
        default:
            return true;
        }
    }

    inline int fastFloor(float val)
    {
        const int xi = static_cast<int>(val);
        return xi - (val < static_cast<float>(xi) ? 1 : 0);
    }

    inline bool passesAlphaTestFast(uint32_t atst, uint8_t aref, uint8_t alpha)
    {
        switch (atst)
        {
        case 0:
            return false;
        case 1:
            return true;
        case 2:
            return alpha < aref;
        case 3:
            return alpha <= aref;
        case 4:
            return alpha == aref;
        case 5:
            return alpha >= aref;
        case 6:
            return alpha > aref;
        case 7:
            return alpha != aref;
        default:
            return true;
        }
    }

    // 0 = mixed alpha, 1 = all pixels have A == 0x80, 2 = all pixels have A == 0x00 or 0x80
    inline uint8_t classifyTexAlphaKind(const void *be,
                                        size_t cacheIdx,
                                        const uint32_t *pixels,
                                        size_t pxCount,
                                        uint64_t hash64,
                                        uint64_t texGen,
                                        uint64_t clutHash)
    {
        if (!pixels || pxCount == 0u)
            return 0u;
        struct Slot
        {
            const void *be = nullptr;
            size_t idx = ~size_t(0);
            const uint32_t *ptr = nullptr;
            uint64_t hash64 = 0u;
            uint64_t texGen = 0u;
            uint64_t clutHash = 0u;
            uint8_t kind = 0u;
        };
        static constexpr size_t kSlots = 1024u;
        static thread_local std::array<Slot, kSlots> s_cache{};
        const size_t slotIdx = (cacheIdx ^ (reinterpret_cast<uintptr_t>(be) >> 6)) & (kSlots - 1u);
        Slot &s = s_cache[slotIdx];
        if (s.be == be && s.idx == cacheIdx && s.ptr == pixels &&
            s.hash64 == hash64 && s.texGen == texGen && s.clutHash == clutHash)
        {
            return s.kind;
        }
        uint32_t anyNot128 = 0u;
        uint32_t anyOtherAlpha = 0u;
        size_t i = 0u;
#if defined(__AVX2__)
        const __m256i alphaMask = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
        const __m256i alpha128 = _mm256_set1_epi32(static_cast<int>(0x80000000u));
        const __m256i nonBinMask = _mm256_set1_epi32(static_cast<int>(0x7F000000u));
        __m256i accNot128 = _mm256_setzero_si256();
        __m256i accOther = _mm256_setzero_si256();
        for (; i + 8u <= pxCount; i += 8u)
        {
            const __m256i px = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(pixels + i));
            accNot128 = _mm256_or_si256(accNot128, _mm256_xor_si256(_mm256_and_si256(px, alphaMask), alpha128));
            accOther = _mm256_or_si256(accOther, _mm256_and_si256(px, nonBinMask));
        }
        anyNot128 = _mm256_testz_si256(accNot128, accNot128) ? 0u : 1u;
        anyOtherAlpha = _mm256_testz_si256(accOther, accOther) ? 0u : 1u;
#endif
        for (; i < pxCount; ++i)
        {
            const uint32_t px = pixels[i];
            anyNot128 |= ((px & 0xFF000000u) ^ 0x80000000u);
            anyOtherAlpha |= (px & 0x7F000000u);
        }
        const uint8_t kind = (anyNot128 == 0u) ? 1u : ((anyOtherAlpha == 0u) ? 2u : 0u);
        s = {be, cacheIdx, pixels, hash64, texGen, clutHash, kind};
        return kind;
    }

    struct PixelWriteMask
    {
        bool writeRgb = true;
        bool writeAlpha = true;
        bool writeDepth = true;

        bool writesFramebuffer() const
        {
            return writeRgb || writeAlpha;
        }

        bool writesAnything() const
        {
            return writesFramebuffer() || writeDepth;
        }
    };

    PixelWriteMask classifyAlphaTest(uint64_t testReg, uint8_t alpha, uint8_t framePsm)
    {
        const bool pass = passesAlphaTest(testReg, alpha);
        if (pass)
            return {};

        // TEST.AFAIL controls what happens when the alpha comparison fails.
        switch (static_cast<uint8_t>((testReg >> 12) & 0x3u))
        {
        case 1: // FB_ONLY
            return {true, true, false};
        case 2: // ZB_ONLY
            return {false, false, true};
        case 3: // RGB_ONLY
            // RGB_ONLY is only distinct for RGBA32. The GS treats it as
            // FB_ONLY for RGB24 and RGBA16 framebuffers.
            if (framePsm == GS_PSM_CT32)
                return {true, false, false};
            return {true, true, false};
        case 0: // KEEP
        default:
            return {false, false, false};
        }
    }

    bool passesDestinationAlphaTest(uint64_t testReg, uint8_t framePsm, uint32_t rawFramebufferPixel)
    {
        const bool date = ((testReg >> 14) & 0x1u) != 0u;
        if (!date)
            return true;

        const bool datm = ((testReg >> 15) & 0x1u) != 0u;
        switch (framePsm)
        {
        case GS_PSM_CT32:
            return (((rawFramebufferPixel >> 31) & 0x1u) != 0u) == datm;
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
            return (((rawFramebufferPixel >> 15) & 0x1u) != 0u) == datm;
        case GS_PSM_CT24:
            // RGB24 has no destination alpha, so DATE always passes.
            return true;
        default:
            return true;
        }
    }

    struct TextureCombineResult
    {
        uint8_t r;
        uint8_t g;
        uint8_t b;
        uint8_t a;
    };

    TextureCombineResult combineTexture(const GSTex0Reg &tex,
                                        uint8_t vr,
                                        uint8_t vg,
                                        uint8_t vb,
                                        uint8_t va,
                                        uint8_t tr,
                                        uint8_t tg,
                                        uint8_t tb,
                                        uint8_t ta)
    {
        const bool textureHasAlpha = tex.tcc != 0u;
        TextureCombineResult out{tr, tg, tb, textureHasAlpha ? ta : va};

        switch (tex.tfx)
        {
        case 0: // MODULATE
            out.r = clampU8((tr * vr) >> 7);
            out.g = clampU8((tg * vg) >> 7);
            out.b = clampU8((tb * vb) >> 7);
            out.a = textureHasAlpha ? clampU8((ta * va) >> 7) : va;
            break;
        case 1: // DECAL
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        case 2: // HIGHLIGHT
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? clampU8(ta + va) : va;
            break;
        case 3: // HIGHLIGHT2
            out.r = clampU8(((tr * vr) >> 7) + va);
            out.g = clampU8(((tg * vg) >> 7) + va);
            out.b = clampU8(((tb * vb) >> 7) + va);
            out.a = textureHasAlpha ? ta : va;
            break;
        default:
            out.r = tr;
            out.g = tg;
            out.b = tb;
            out.a = textureHasAlpha ? ta : va;
            break;
        }

        return out;
    }

    uint32_t swizzleClutIndexCSM1(uint32_t index)
    {
        // CSM1 swaps address bits 3 and 4. Preserve the remaining bits:
        // 16-bit CLUTs expose a ninth address bit through CSA[4].
        return (index & ~0x18u) | ((index & 0x08u) << 1u) | ((index & 0x10u) >> 1u);
    }

    bool isFourBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T4 || psm == GS_PSM_T4HL || psm == GS_PSM_T4HH;
    }

    bool isEightBitIndexedPsm(uint8_t psm)
    {
        return psm == GS_PSM_T8 || psm == GS_PSM_T8H;
    }

    uint8_t lerpChannel(uint8_t c00, uint8_t c10, uint8_t c01, uint8_t c11, float fx, float fy)
    {
        const float top = static_cast<float>(c00) + (static_cast<float>(c10) - static_cast<float>(c00)) * fx;
        const float bottom = static_cast<float>(c01) + (static_cast<float>(c11) - static_cast<float>(c01)) * fx;
        return clampU8(static_cast<int>(std::lround(top + (bottom - top) * fy)));
    }
}

namespace
{
    static constexpr uint32_t kDefaultDisplayWidth = 640u;
    static constexpr uint32_t kDefaultDisplayHeight = 448u;
    static constexpr uint32_t kHostFrameWidth = 640u;
    static constexpr uint32_t kHostFrameHeight = 512u;

    uint16_t encodeFramePixelPSMCT16(uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        return static_cast<uint16_t>(((r >> 3) & 0x1Fu) |
                                     (((g >> 3) & 0x1Fu) << 5) |
                                     (((b >> 3) & 0x1Fu) << 10) |
                                     ((a >= 0x40u) ? 0x8000u : 0u));
    }

    void decodeDisplaySize(uint64_t display64, uint32_t &outWidth, uint32_t &outHeight)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);

        outWidth = (dw + 1u) / (magh + 1u);
        outHeight = dh + 1u;
        if (outWidth < 64u || outHeight < 64u)
        {
            outWidth = kDefaultDisplayWidth;
            outHeight = kDefaultDisplayHeight;
        }
        outWidth = std::min<uint32_t>(outWidth, kHostFrameWidth);
        outHeight = std::min<uint32_t>(outHeight, kHostFrameHeight);
    }

    GSFrameReg decodeDisplayFrame(uint64_t dispfb64)
    {
        GSFrameReg frame{};
        frame.fbp = static_cast<uint32_t>(dispfb64 & 0x1FFu);
        frame.fbw = static_cast<uint32_t>((dispfb64 >> 9) & 0x3Fu);
        frame.psm = static_cast<uint8_t>((dispfb64 >> 15) & 0x1Fu);
        return frame;
    }

    struct GSDisplayReadOrigin
    {
        uint32_t x = 0u;
        uint32_t y = 0u;
    };

    GSDisplayReadOrigin decodeDisplayReadOrigin(uint64_t dispfb64)
    {
        return {
            static_cast<uint32_t>((dispfb64 >> 32) & 0x7FFu),
            static_cast<uint32_t>((dispfb64 >> 43) & 0x7FFu)};
    }

    bool hasDisplaySetup(uint64_t display64, const GSFrameReg &frame)
    {
        const uint32_t dw = static_cast<uint32_t>((display64 >> 32) & 0x0FFFu);
        const uint32_t dh = static_cast<uint32_t>((display64 >> 44) & 0x07FFu);
        const uint32_t magh = static_cast<uint32_t>((display64 >> 23) & 0x0Fu);
        return frame.fbw != 0u || dw != 0u || dh != 0u || magh != 0u;
    }

    struct GSPmodeState
    {
        bool enableCrt1 = false;
        bool enableCrt2 = false;
        bool mmod = false;
        bool amod = false;
        bool slbg = false;
        uint8_t alp = 0u;
    };

    GSPmodeState decodePmode(uint64_t pmode64)
    {
        return {
            (pmode64 & 0x1ull) != 0ull,
            (pmode64 & 0x2ull) != 0ull,
            ((pmode64 >> 5) & 0x1ull) != 0ull,
            ((pmode64 >> 6) & 0x1ull) != 0ull,
            ((pmode64 >> 7) & 0x1ull) != 0ull,
            static_cast<uint8_t>((pmode64 >> 8) & 0xFFu)};
    }

    void normalizePresentationAlpha(std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        for (uint32_t y = 0; y < height; ++y)
        {
            uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
                row[x * 4u + 3u] = 255u;
        }
    }

    uint8_t blendPresentationChannel(uint8_t src, uint8_t dst, uint32_t factor)
    {
        const int delta = static_cast<int>(src) - static_cast<int>(dst);
        return GSInternal::clampU8(static_cast<int>(dst) + ((delta * static_cast<int>(factor)) / 255));
    }

    uint32_t countNonBlackPixels(const std::vector<uint8_t> &pixels, uint32_t width, uint32_t height)
    {
        uint32_t count = 0u;
        for (uint32_t y = 0; y < height; ++y)
        {
            const uint8_t *row = pixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width; ++x)
            {
                if (row[x * 4u] != 0u || row[x * 4u + 1u] != 0u || row[x * 4u + 2u] != 0u)
                    ++count;
            }
        }
        return count;
    }
}

GSCpuBackend::GSCpuBackend()
{
    using namespace GSMem;
    static std::once_flag lookupTablesOnce;
    std::call_once(lookupTablesOnce, []()
                   { InitLookupTables(); });
    for (size_t i = 0; i < kPsmHandlerCount; ++i)
    {
        switch (i)
        {
        case GS_PSM_CT32:
            m_readVramFuncs[i] = ReadCT32;
            m_writeVramFuncs[i] = WriteCT32;
            break;
        case GS_PSM_CT24:
            m_readVramFuncs[i] = ReadCT24;
            m_writeVramFuncs[i] = WriteCT24;
            break;
        case GS_PSM_CT16:
            m_readVramFuncs[i] = ReadCT16;
            m_writeVramFuncs[i] = WriteCT16;
            break;
        case GS_PSM_CT16S:
            m_readVramFuncs[i] = ReadCT16S;
            m_writeVramFuncs[i] = WriteCT16S;
            break;
        case GS_PSM_T8:
            m_readVramFuncs[i] = ReadP8;
            m_writeVramFuncs[i] = WriteP8;
            break;
        case GS_PSM_T8H:
            m_readVramFuncs[i] = ReadP8H;
            m_writeVramFuncs[i] = WriteP8H;
            break;
        case GS_PSM_T4:
            m_readVramFuncs[i] = ReadP4;
            m_writeVramFuncs[i] = WriteP4;
            break;
        case GS_PSM_T4HH:
            m_readVramFuncs[i] = ReadP4HH;
            m_writeVramFuncs[i] = WriteP4HH;
            break;
        case GS_PSM_T4HL:
            m_readVramFuncs[i] = ReadP4HL;
            m_writeVramFuncs[i] = WriteP4HL;
            break;
        case GS_PSM_Z32:
            m_readVramFuncs[i] = ReadZ32;
            m_writeVramFuncs[i] = WriteZ32;
            break;
        case GS_PSM_Z24:
            m_readVramFuncs[i] = ReadZ24;
            m_writeVramFuncs[i] = WriteZ24;
            break;
        case GS_PSM_Z16:
            m_readVramFuncs[i] = ReadZ16;
            m_writeVramFuncs[i] = WriteZ16;
            break;
        case GS_PSM_Z16S:
            m_readVramFuncs[i] = ReadZ16S;
            m_writeVramFuncs[i] = WriteZ16S;
            break;
        default:
            m_readVramFuncs[i] = ReadNull;
            m_writeVramFuncs[i] = WriteNull;
            break;
        }
    }
    Reset();
}

void GSCpuBackend::Initialize(uint8_t *vram, uint32_t vramSize)
{
    if (vram && vramSize < GSMem::MEMORY_SIZE)
        throw std::invalid_argument("GS CPU backend requires at least 4 MiB of VRAM");

    std::lock_guard<std::mutex> lock(m_mutex);
    m_vram = vram;
    m_vramSize = vramSize;
    ResetUnlocked();
}


namespace
{
    struct P8SpanAccel
    {
        uint32_t contig4[32][64]{};
        uint16_t contig8[32][64]{};
        const u16 *p8RowOff[32][64]{};
        const u16 *c32Row0[32]{};
        const u16 *z32Row0[32]{};

        P8SpanAccel()
        {
            for (uint32_t y = 0; y < 32u; ++y)
            {
                c32Row0[y] = GSMem::GetPageTableRowC32(0u, y);
                z32Row0[y] = GSMem::GetPageTableRowZ32(0u, y);
            }
            for (uint32_t b = 0; b < 32u; ++b)
            {
                for (uint32_t y = 0; y < 64u; ++y)
                {
                    const u16 *const rowOff = GSMem::GetPageSpan(GS_PSM_T8, b, 1u, 0u, y).rowOff;
                    p8RowOff[b][y] = rowOff;
                    if (!rowOff)
                        continue;
                    uint32_t m4 = 0u;
                    for (uint32_t g = 0; g < 32u; ++g)
                    {
                        const u16 r0 = rowOff[g * 4u];
                        if (rowOff[g * 4u + 1u] == r0 + 1u &&
                            rowOff[g * 4u + 2u] == r0 + 2u &&
                            rowOff[g * 4u + 3u] == r0 + 3u)
                        {
                            m4 |= (1u << g);
                        }
                    }
                    contig4[b][y] = m4;

                    uint16_t m8 = 0u;
                    for (uint32_t g = 0; g < 16u; ++g)
                    {
                        const uint32_t pairBits = (m4 >> (g * 2u)) & 0x3u;
                        if (pairBits == 0x3u && rowOff[g * 8u + 4u] == rowOff[g * 8u] + 4u)
                            m8 |= static_cast<uint16_t>(1u << g);
                    }
                    contig8[b][y] = m8;
                }
            }
        }
    };

    inline const P8SpanAccel &getP8SpanAccel()
    {
        static const P8SpanAccel s_accel;
        return s_accel;
    }

    inline uint32_t vramRegionBlocks(uint8_t psm, uint32_t bw, uint32_t heightPx)
    {
        uint32_t pageW = 64u, pageH = 32u;
        switch (psm)
        {
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            pageW = 64u; pageH = 64u;
            break;
        case GS_PSM_T8:
            pageW = 128u; pageH = 64u;
            break;
        case GS_PSM_T4:
            pageW = 128u; pageH = 128u;
            break;
        default:
            pageW = 64u; pageH = 32u;
            break;
        }
        const uint32_t pagesPerRow = std::max<uint32_t>(1u, (std::max<uint32_t>(bw, 1u) * 64u) / pageW);
        const uint32_t pageRows = std::max<uint32_t>(1u, (heightPx + pageH - 1u) / pageH);
        const uint32_t totalPages = std::min<uint32_t>(512u, pagesPerRow * pageRows);
        return totalPages * 32u;
    }

    inline uint32_t blockPixelShiftForPsm(uint8_t psm)
    {
        switch (psm)
        {
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            return 7u;
        case GS_PSM_T8:
            return 8u;
        case GS_PSM_T4:
            return 9u;
        default:
            return 6u;
        }
    }

    inline void psmGridParams(uint8_t psm, uint32_t &pageW, uint32_t &pageH, uint32_t &blockW, uint32_t &blockH, uint32_t &blockShift)
    {
        switch (psm)
        {
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            pageW = 64u; pageH = 64u; blockW = 16u; blockH = 8u; blockShift = 7u;
            break;
        case GS_PSM_T8:
            pageW = 128u; pageH = 64u; blockW = 16u; blockH = 16u; blockShift = 8u;
            break;
        case GS_PSM_T4:
            pageW = 128u; pageH = 128u; blockW = 32u; blockH = 16u; blockShift = 9u;
            break;
        default:
            pageW = 64u; pageH = 32u; blockW = 8u; blockH = 8u; blockShift = 6u;
            break;
        }
    }

    struct GsFastPagePool
    {
        static constexpr uint32_t kNumSlots = 256u;
        struct alignas(64) Slot
        {
            uint32_t pageIdx = UINT32_MAX;
            uint8_t bytes[8192];
        };
        std::array<Slot, kNumSlots> slots;

        void invalidateAll() noexcept
        {
            for (auto &s : slots)
                s.pageIdx = UINT32_MAX;
        }

        const uint32_t *getPrewarmed32(uint32_t pageIdx) const noexcept
        {
            return reinterpret_cast<const uint32_t *>(slots[pageIdx & (kNumSlots - 1u)].bytes);
        }

        const uint32_t *resolvePage32(const uint8_t *vram, uint32_t pageIdx) noexcept
        {
            Slot &s = slots[pageIdx & (kNumSlots - 1u)];
            if (s.pageIdx != pageIdx)
            {
                std::memcpy(s.bytes, vram + (static_cast<size_t>(pageIdx) << 13u), 8192u);
                s.pageIdx = pageIdx;
            }
            return reinterpret_cast<const uint32_t *>(s.bytes);
        }
    };

    std::mutex g_fastPagePoolMutex;
    std::vector<std::pair<const void *, std::unique_ptr<GsFastPagePool>>> g_fastPagePools;

    GsFastPagePool *getFastPagePool(const void *owner)
    {
        std::lock_guard<std::mutex> lock(g_fastPagePoolMutex);
        for (auto &kv : g_fastPagePools)
        {
            if (kv.first == owner)
                return kv.second.get();
        }
        auto pool = std::make_unique<GsFastPagePool>();
        GsFastPagePool *raw = pool.get();
        g_fastPagePools.emplace_back(owner, std::move(pool));
        return raw;
    }

    void invalidateFastPagePool(const void *owner) noexcept
    {
        std::lock_guard<std::mutex> lock(g_fastPagePoolMutex);
        for (auto &kv : g_fastPagePools)
        {
            if (kv.first == owner)
            {
                kv.second->invalidateAll();
                break;
            }
        }
    }
}

void GSCpuBackend::markDirtyPhysicalBlockUnlocked(uint32_t blockIdx)
{
    const uint32_t b = blockIdx & 16383u;
    m_dirtyVramBlocks[b >> 6u] |= (1ull << (b & 63u));
    const uint32_t page = b >> 5u;
    m_dirtyVramPages[page >> 6u] |= (1ull << (page & 63u));
    m_anyDirtyVram = true;
}

void GSCpuBackend::markWrittenPhysicalBlockUnlocked(uint32_t blockIdx)
{
    const uint32_t b = blockIdx & 16383u;
    m_writtenVramBlocks[b >> 6u] |= (1ull << (b & 63u));
    const uint32_t page = b >> 5u;
    m_writtenVramPages[page >> 6u] |= (1ull << (page & 63u));
}

void GSCpuBackend::markVramDirtyBlocksUnlocked(uint32_t startBlock, uint32_t blockCount)
{
    if (blockCount == 0u)
        return;
    if (blockCount >= 16384u)
    {
        m_dirtyVramBlocks.fill(~0ull);
        m_dirtyVramPages.fill(~0ull);
        m_anyDirtyVram = true;
        return;
    }

    const uint32_t total = std::min<uint32_t>(blockCount, 16384u);
    uint32_t b = startBlock & 16383u;
    uint32_t rem = total;
    while (rem > 0u)
    {
        const uint32_t bit = b & 63u;
        const uint32_t take = std::min<uint32_t>(rem, 64u - bit);
        const uint64_t mask = (take == 64u) ? ~0ull : (((1ull << take) - 1ull) << bit);
        m_dirtyVramBlocks[b >> 6u] |= mask;
        const uint32_t p0 = b >> 5u;
        m_dirtyVramPages[p0 >> 6u] |= (1ull << (p0 & 63u));
        const uint32_t p1 = (b + take - 1u) >> 5u;
        if (p1 != p0)
            m_dirtyVramPages[p1 >> 6u] |= (1ull << (p1 & 63u));
        b = (b + take) & 16383u;
        rem -= take;
    }
    m_anyDirtyVram = true;
}

void GSCpuBackend::markDirtyRegionUnlocked(uint8_t psm, uint32_t baseBlock, uint32_t bw,
                                           uint32_t x0, uint32_t y0, uint32_t width, uint32_t height)
{
    if (width == 0u || height == 0u)
        return;
    uint32_t pageW = 64u, pageH = 32u, blockW = 8u, blockH = 8u, blockShift = 6u;
    psmGridParams(psm, pageW, pageH, blockW, blockH, blockShift);
    const uint32_t effBw = std::max<uint32_t>(bw, 1u);

    if ((baseBlock & 31u) == 0u && width >= pageW * 2u && height >= pageH * 2u)
    {
        const uint32_t pagesPerRow = std::max<uint32_t>(1u, (effBw * 64u) / pageW);
        const uint32_t pxStart = x0 / pageW;
        const uint32_t pxEnd = (x0 + width - 1u) / pageW;
        const uint32_t pyStart = y0 / pageH;
        const uint32_t pyEnd = (y0 + height - 1u) / pageH;
        const uint32_t numRows = pyEnd - pyStart + 1u;
        const uint32_t numCols = std::min<uint32_t>(pagesPerRow, pxEnd - pxStart + 1u);
        if (numRows * pagesPerRow >= 512u || (numRows * numCols >= 512u))
        {
            m_dirtyVramBlocks.fill(~0ull);
            m_dirtyVramPages.fill(~0ull);
            m_anyDirtyVram = true;
            return;
        }
        const uint32_t basePage = baseBlock >> 5u;
        for (uint32_t py = pyStart; py <= pyEnd; ++py)
        {
            const uint32_t rowBase = basePage + py * pagesPerRow;
            for (uint32_t px = pxStart; px <= pxEnd; ++px)
            {
                const uint32_t p = (rowBase + px) & 511u;
                m_dirtyVramBlocks[p >> 1u] |= (0xFFFFFFFFull << ((p & 1u) << 5u));
                m_dirtyVramPages[p >> 6u] |= (1ull << (p & 63u));
            }
        }
        m_anyDirtyVram = true;
        return;
    }

    if ((baseBlock & 31u) == 0u &&
        (psm == GS_PSM_CT32 || psm == GS_PSM_CT24 || psm == GS_PSM_Z32 || psm == GS_PSM_Z24))
    {
        static constexpr uint8_t kC32Block[4][8] = {
            {  0,  1,  4,  5, 16, 17, 20, 21 },
            {  2,  3,  6,  7, 18, 19, 22, 23 },
            {  8,  9, 12, 13, 24, 25, 28, 29 },
            { 10, 11, 14, 15, 26, 27, 30, 31 }
        };
        static constexpr uint8_t kZ32Block[4][8] = {
            { 24, 25, 28, 29,  8,  9, 12, 13 },
            { 26, 27, 30, 31, 10, 11, 14, 15 },
            { 16, 17, 20, 21,  0,  1,  4,  5 },
            { 18, 19, 22, 23,  2,  3,  6,  7 }
        };
        const auto &tbl = (psm == GS_PSM_Z32 || psm == GS_PSM_Z24) ? kZ32Block : kC32Block;
        const uint32_t xEnd = x0 + width - 1u;
        const uint32_t yEnd = y0 + height - 1u;
        const uint32_t bx0 = x0 >> 3u;
        const uint32_t by0 = y0 >> 3u;
        const uint32_t bx1 = xEnd >> 3u;
        const uint32_t by1 = yEnd >> 3u;
        const uint32_t basePage = baseBlock >> 5u;
        if (bx0 == bx1 && by0 == by1)
        {
            const uint32_t p = (basePage + (by0 >> 2u) * effBw + (bx0 >> 3u)) & 511u;
            markDirtyPhysicalBlockUnlocked((p << 5u) + tbl[by0 & 3u][bx0 & 7u]);
            return;
        }
        const uint32_t px0 = bx0 >> 3u;
        const uint32_t py0 = by0 >> 2u;
        const uint32_t px1 = bx1 >> 3u;
        const uint32_t py1 = by1 >> 2u;
        if (px0 == px1 && py0 == py1)
        {
            const uint32_t p = (basePage + py0 * effBw + px0) & 511u;
            uint32_t mask = 0u;
            const uint32_t rx0 = bx0 & 7u;
            const uint32_t rx1 = bx1 & 7u;
            const uint32_t ry0 = by0 & 3u;
            const uint32_t ry1 = by1 & 3u;
            for (uint32_t ry = ry0; ry <= ry1; ++ry)
            {
                for (uint32_t rx = rx0; rx <= rx1; ++rx)
                {
                    mask |= (1u << tbl[ry][rx]);
                }
            }
            m_dirtyVramBlocks[p >> 1u] |= static_cast<uint64_t>(mask) << ((p & 1u) << 5u);
            m_dirtyVramPages[p >> 6u] |= (1ull << (p & 63u));
            m_anyDirtyVram = true;
            return;
        }
        for (uint32_t py = py0; py <= py1; ++py)
        {
            const uint32_t rowBase = basePage + py * effBw;
            const uint32_t ry0 = (py == py0) ? (by0 & 3u) : 0u;
            const uint32_t ry1 = (py == py1) ? (by1 & 3u) : 3u;
            for (uint32_t px = px0; px <= px1; ++px)
            {
                const uint32_t p = (rowBase + px) & 511u;
                const uint32_t rx0 = (px == px0) ? (bx0 & 7u) : 0u;
                const uint32_t rx1 = (px == px1) ? (bx1 & 7u) : 7u;
                uint32_t mask = 0u;
                if (rx0 == 0u && rx1 == 7u && ry0 == 0u && ry1 == 3u)
                {
                    mask = 0xFFFFFFFFu;
                }
                else
                {
                    for (uint32_t ry = ry0; ry <= ry1; ++ry)
                    {
                        for (uint32_t rx = rx0; rx <= rx1; ++rx)
                        {
                            mask |= (1u << tbl[ry][rx]);
                        }
                    }
                }
                m_dirtyVramBlocks[p >> 1u] |= static_cast<uint64_t>(mask) << ((p & 1u) << 5u);
                m_dirtyVramPages[p >> 6u] |= (1ull << (p & 63u));
            }
        }
        m_anyDirtyVram = true;
        return;
    }

    if ((baseBlock & 31u) == 0u && psm == GS_PSM_T8)
    {
        const uint32_t pagesPerRow = std::max<uint32_t>(1u, effBw >> 1u);
        const uint32_t xEnd = x0 + width - 1u;
        const uint32_t yEnd = y0 + height - 1u;
        const uint32_t bx0 = x0 >> 4u;
        const uint32_t by0 = y0 >> 4u;
        const uint32_t bx1 = xEnd >> 4u;
        const uint32_t by1 = yEnd >> 4u;
        const uint32_t basePage = baseBlock >> 5u;
        if (bx0 == bx1 && by0 == by1)
        {
            const uint32_t p = (basePage + (by0 >> 2u) * pagesPerRow + (bx0 >> 3u)) & 511u;
            markDirtyPhysicalBlockUnlocked((p << 5u) + GSPSMT8::blockTable8[by0 & 3u][bx0 & 7u]);
            return;
        }
        const uint32_t px0 = bx0 >> 3u;
        const uint32_t py0 = by0 >> 2u;
        const uint32_t px1 = bx1 >> 3u;
        const uint32_t py1 = by1 >> 2u;
        if (px0 == px1 && py0 == py1)
        {
            const uint32_t p = (basePage + py0 * pagesPerRow + px0) & 511u;
            uint32_t mask = 0u;
            const uint32_t rx0 = bx0 & 7u;
            const uint32_t rx1 = bx1 & 7u;
            const uint32_t ry0 = by0 & 3u;
            const uint32_t ry1 = by1 & 3u;
            for (uint32_t ry = ry0; ry <= ry1; ++ry)
                for (uint32_t rx = rx0; rx <= rx1; ++rx)
                    mask |= (1u << GSPSMT8::blockTable8[ry][rx]);
            m_dirtyVramBlocks[p >> 1u] |= static_cast<uint64_t>(mask) << ((p & 1u) << 5u);
            m_dirtyVramPages[p >> 6u] |= (1ull << (p & 63u));
            m_anyDirtyVram = true;
            return;
        }
        for (uint32_t py = py0; py <= py1; ++py)
        {
            const uint32_t rowBase = basePage + py * pagesPerRow;
            const uint32_t ry0 = (py == py0) ? (by0 & 3u) : 0u;
            const uint32_t ry1 = (py == py1) ? (by1 & 3u) : 3u;
            for (uint32_t px = px0; px <= px1; ++px)
            {
                const uint32_t p = (rowBase + px) & 511u;
                const uint32_t rx0 = (px == px0) ? (bx0 & 7u) : 0u;
                const uint32_t rx1 = (px == px1) ? (bx1 & 7u) : 7u;
                uint32_t mask = 0u;
                if (rx0 == 0u && rx1 == 7u && ry0 == 0u && ry1 == 3u)
                    mask = 0xFFFFFFFFu;
                else
                    for (uint32_t ry = ry0; ry <= ry1; ++ry)
                        for (uint32_t rx = rx0; rx <= rx1; ++rx)
                            mask |= (1u << GSPSMT8::blockTable8[ry][rx]);
                m_dirtyVramBlocks[p >> 1u] |= static_cast<uint64_t>(mask) << ((p & 1u) << 5u);
                m_dirtyVramPages[p >> 6u] |= (1ull << (p & 63u));
            }
        }
        m_anyDirtyVram = true;
        return;
    }

    if ((baseBlock & 31u) == 0u && psm == GS_PSM_T4)
    {
        const uint32_t pagesPerRow = std::max<uint32_t>(1u, effBw >> 1u);
        const uint32_t xEnd = x0 + width - 1u;
        const uint32_t yEnd = y0 + height - 1u;
        const uint32_t bx0 = x0 >> 5u;
        const uint32_t by0 = y0 >> 4u;
        const uint32_t bx1 = xEnd >> 5u;
        const uint32_t by1 = yEnd >> 4u;
        const uint32_t basePage = baseBlock >> 5u;
        if (bx0 == bx1 && by0 == by1)
        {
            const uint32_t p = (basePage + (by0 >> 3u) * pagesPerRow + (bx0 >> 2u)) & 511u;
            markDirtyPhysicalBlockUnlocked((p << 5u) + GSPSMT4::blockTable4[by0 & 7u][bx0 & 3u]);
            return;
        }
        const uint32_t px0 = bx0 >> 2u;
        const uint32_t py0 = by0 >> 3u;
        const uint32_t px1 = bx1 >> 2u;
        const uint32_t py1 = by1 >> 3u;
        if (px0 == px1 && py0 == py1)
        {
            const uint32_t p = (basePage + py0 * pagesPerRow + px0) & 511u;
            uint32_t mask = 0u;
            const uint32_t rx0 = bx0 & 3u;
            const uint32_t rx1 = bx1 & 3u;
            const uint32_t ry0 = by0 & 7u;
            const uint32_t ry1 = by1 & 7u;
            for (uint32_t ry = ry0; ry <= ry1; ++ry)
                for (uint32_t rx = rx0; rx <= rx1; ++rx)
                    mask |= (1u << GSPSMT4::blockTable4[ry][rx]);
            m_dirtyVramBlocks[p >> 1u] |= static_cast<uint64_t>(mask) << ((p & 1u) << 5u);
            m_dirtyVramPages[p >> 6u] |= (1ull << (p & 63u));
            m_anyDirtyVram = true;
            return;
        }
        for (uint32_t py = py0; py <= py1; ++py)
        {
            const uint32_t rowBase = basePage + py * pagesPerRow;
            const uint32_t ry0 = (py == py0) ? (by0 & 7u) : 0u;
            const uint32_t ry1 = (py == py1) ? (by1 & 7u) : 7u;
            for (uint32_t px = px0; px <= px1; ++px)
            {
                const uint32_t p = (rowBase + px) & 511u;
                const uint32_t rx0 = (px == px0) ? (bx0 & 3u) : 0u;
                const uint32_t rx1 = (px == px1) ? (bx1 & 3u) : 3u;
                uint32_t mask = 0u;
                if (rx0 == 0u && rx1 == 3u && ry0 == 0u && ry1 == 7u)
                    mask = 0xFFFFFFFFu;
                else
                    for (uint32_t ry = ry0; ry <= ry1; ++ry)
                        for (uint32_t rx = rx0; rx <= rx1; ++rx)
                            mask |= (1u << GSPSMT4::blockTable4[ry][rx]);
                m_dirtyVramBlocks[p >> 1u] |= static_cast<uint64_t>(mask) << ((p & 1u) << 5u);
                m_dirtyVramPages[p >> 6u] |= (1ull << (p & 63u));
            }
        }
        m_anyDirtyVram = true;
        return;
    }

    const uint32_t bxStart = x0 & ~(blockW - 1u);
    const uint32_t byStart = y0 & ~(blockH - 1u);
    const uint32_t xEnd = x0 + width - 1u;
    const uint32_t yEnd = y0 + height - 1u;
    const uint32_t pageMaskX = pageW - 1u;
    for (uint32_t by = byStart; by <= yEnd; by += blockH)
    {
        for (uint32_t bx = bxStart; bx <= xEnd;)
        {
            const GSMem::PageSpanInfo span = GSMem::GetPageSpan(psm, baseBlock, effBw, bx, by);
            if (!span.rowOff)
                return;
            const uint32_t pageStartX = bx & ~pageMaskX;
            const uint32_t pageSpanEnd = std::min<uint32_t>(xEnd + 1u, pageStartX + pageW);
            const uint32_t base = span.pagePixelBase;
            const uint16_t *const rowOff = span.rowOff;
            for (; bx < pageSpanEnd; bx += blockW)
            {
                const uint32_t physBlock = (base + rowOff[bx - pageStartX]) >> blockShift;
                markDirtyPhysicalBlockUnlocked(physBlock);
            }
        }
    }
}

void GSCpuBackend::recordEntryFootprintUnlocked(DecodedTexEntry &entry, uint8_t psm, uint32_t baseBlock,
                                                uint32_t bw, uint32_t width, uint32_t height) const
{
    entry.pageCount = 0u;
    if (width == 0u || height == 0u)
        return;

    uint32_t pageW = 64u, pageH = 32u, blockW = 8u, blockH = 8u, blockShift = 6u;
    psmGridParams(psm, pageW, pageH, blockW, blockH, blockShift);
    const uint32_t effBw = std::max<uint32_t>(bw, 1u);

    auto addBlock = [&](uint32_t physBlock)
    {
        const uint32_t b = physBlock & 16383u;
        const uint16_t page = static_cast<uint16_t>(b >> 5u);
        const uint32_t bit = 1u << (b & 31u);
        if (entry.pageCount <= DecodedTexEntry::kMaxExactPages)
        {
            for (uint16_t i = 0u; i < entry.pageCount; ++i)
            {
                if (entry.pageIds[i] == page)
                {
                    entry.pageBlockMasks[i] |= bit;
                    return;
                }
            }
            if (entry.pageCount < DecodedTexEntry::kMaxExactPages)
            {
                const uint16_t idx = entry.pageCount++;
                entry.pageIds[idx] = page;
                entry.pageBlockMasks[idx] = bit;
                return;
            }
            entry.broadPageBits.fill(0ull);
            for (uint16_t i = 0u; i < DecodedTexEntry::kMaxExactPages; ++i)
            {
                const uint16_t ep = entry.pageIds[i];
                entry.broadPageBits[ep >> 6u] |= (1ull << (ep & 63u));
            }
            entry.pageCount = DecodedTexEntry::kMaxExactPages + 1u;
        }
        entry.broadPageBits[page >> 6u] |= (1ull << (page & 63u));
    };

    const uint32_t pageMaskX = pageW - 1u;
    for (uint32_t by = 0u; by < height; by += blockH)
    {
        for (uint32_t bx = 0u; bx < width;)
        {
            const GSMem::PageSpanInfo span = GSMem::GetPageSpan(psm, baseBlock, effBw, bx, by);
            if (!span.rowOff)
                return;
            const uint32_t pageStartX = bx & ~pageMaskX;
            const uint32_t pageSpanEnd = std::min<uint32_t>(width, pageStartX + pageW);
            const uint32_t base = span.pagePixelBase;
            const uint16_t *const rowOff = span.rowOff;
            for (; bx < pageSpanEnd; bx += blockW)
            {
                addBlock((base + rowOff[bx - pageStartX]) >> blockShift);
            }
        }
    }
}

bool GSCpuBackend::isEntryDirtyUnlocked(const DecodedTexEntry &entry) const
{
    if (!m_anyDirtyVram)
        return false;
    if (entry.pageCount <= DecodedTexEntry::kMaxExactPages)
    {
        for (uint16_t i = 0u; i < entry.pageCount; ++i)
        {
            const uint32_t p = entry.pageIds[i];
            if ((m_dirtyVramPages[p >> 6u] & (1ull << (p & 63u))) != 0ull)
            {
                const uint32_t dirtyMask = static_cast<uint32_t>(m_dirtyVramBlocks[p >> 1u] >> ((p & 1u) << 5u));
                if ((dirtyMask & entry.pageBlockMasks[i]) != 0u)
                    return true;
            }
        }
        return false;
    }
    for (size_t w = 0u; w < 8u; ++w)
    {
        if ((m_dirtyVramPages[w] & entry.broadPageBits[w]) != 0ull)
            return true;
    }
    return false;
}

bool GSCpuBackend::isVramRangeDirtyUnlocked(uint32_t startBlock, uint32_t blockCount) const
{
    if (!m_anyDirtyVram || blockCount == 0u)
        return false;
    if (blockCount >= 16384u)
        return true;

    const uint32_t total = std::min<uint32_t>(blockCount, 16384u);
    uint32_t b = startBlock & 16383u;
    uint32_t rem = total;
    while (rem > 0u)
    {
        const uint32_t bit = b & 63u;
        const uint32_t take = std::min<uint32_t>(rem, 64u - bit);
        const uint64_t mask = (take == 64u) ? ~0ull : (((1ull << take) - 1ull) << bit);
        if ((m_dirtyVramBlocks[b >> 6u] & mask) != 0ull)
            return true;
        b = (b + take) & 16383u;
        rem -= take;
    }
    return false;
}

void GSCpuBackend::invalidateDecodedTexSlotUnlocked(size_t idx)
{
    auto &entry = m_decodedTexCache[idx];
    if (!entry.valid)
        return;

    const size_t bucket = static_cast<size_t>(entry.hash64 & (kDecodedTexHashBuckets - 1u));
    int16_t *prev = &m_decodedTexHashHead[bucket];
    while (*prev >= 0)
    {
        if (*prev == static_cast<int16_t>(idx))
        {
            *prev = entry.hashNext;
            break;
        }
        prev = &m_decodedTexCache[static_cast<size_t>(*prev)].hashNext;
    }

    entry.valid = false;
    entry.hashNext = -1;
    entry.lastUse = 0u;
}

void GSCpuBackend::flushDirtyVramPagesUnlocked()
{
    if (!m_anyDirtyVram)
        return;

    for (size_t i = 0u; i < kDecodedTexCacheSize; ++i)
    {
        const auto &e = m_decodedTexCache[i];
        if (!e.valid)
            continue;
        if (isEntryDirtyUnlocked(e))
            invalidateDecodedTexSlotUnlocked(i);
    }
    m_dirtyVramPages.fill(0ull);
    m_dirtyVramBlocks.fill(0ull);
    m_anyDirtyVram = false;
}

void GSCpuBackend::refreshClutSliceHashesUnlocked()
{
    for (uint32_t s = 0u; s < 16u; ++s)
    {
        uint64_t h = 14695981039346656037ull;
        const uint32_t base = s << 4u;
        for (uint32_t i = 0u; i < 16u; ++i)
        {
            const uint32_t pair = static_cast<uint32_t>(m_clut[base + i]) |
                                  (static_cast<uint32_t>(m_clut[256u + base + i]) << 16u);
            h ^= static_cast<uint64_t>(pair);
            h *= 1099511628211ull;
        }
        h ^= h >> 30u;
        h *= 0xbf58476d1ce4e5b9ull;
        h ^= h >> 27u;
        m_clutSliceHash[s] = h;
    }
    m_clutSliceHashesDirty = false;
}

void GSCpuBackend::Reset()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    ResetUnlocked();
}

void GSCpuBackend::ResetUnlocked()
{
    m_clut.fill(0u);
    m_clutCbp.fill(0u);
    m_texturePageCache.Invalidate();
    invalidateFastPagePool(this);
    for (auto &ce : m_clutLutCache)
        ce.valid = false;
    for (auto &te : m_decodedTexCache)
    {
        te.valid = false;
        te.hashNext = -1;
        te.lastUse = 0u;
    }
    m_decodedTexHashHead.fill(-1);
    m_clutSliceHash.fill(0u);
    m_clutSliceHashesDirty = true;
    m_dirtyVramPages.fill(0ull);
    m_dirtyVramBlocks.fill(0ull);
    m_writtenVramPages.fill(0ull);
    m_writtenVramBlocks.fill(0ull);
    m_anyDirtyVram = false;
    m_clutLutCacheNext = 0u;
    m_lastDecodedTexIdx = 0u;
    m_decodedTexUseClock = 0u;
    ++m_texGen;
    ++m_clutGen;
    m_transfer = {};
    m_transfer.direction = 3u;
    m_transferState = {};
    m_transferState.direction = 3u;
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
}

void GSCpuBackend::Submit(const GSPrimitiveBatch &batch)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || batch.vertexCount == 0u)
        return;
    DrawPrimitive(batch);
}

void GSCpuBackend::LoadClut(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || (!isFourBitIndexedPsm(tex0.psm) && !isEightBitIndexedPsm(tex0.psm)))
        return;

    switch (tex0.cld)
    {
    case 0u:
    case 6u:
    case 7u:
        return;
    case 1u:
        break;
    case 2u:
        m_clutCbp[0] = tex0.cbp;
        break;
    case 3u:
        m_clutCbp[1] = tex0.cbp;
        break;
    case 4u:
        if (m_clutCbp[0] == tex0.cbp)
            return;
        m_clutCbp[0] = tex0.cbp;
        break;
    case 5u:
        if (m_clutCbp[1] == tex0.cbp)
            return;
        m_clutCbp[1] = tex0.cbp;
        break;
    default:
        return;
    }

    LoadClutUnlocked(tex0, texclut);
}

void GSCpuBackend::LoadClutUnlocked(const GSTex0Reg &tex0, const GSTexClutReg &texclut)
{
    const bool fourBit = isFourBitIndexedPsm(tex0.psm);
    const bool sixteenBit = tex0.cpsm == GS_PSM_CT16 || tex0.cpsm == GS_PSM_CT16S;
    const bool thirtyTwoBit = tex0.cpsm == GS_PSM_CT32 || tex0.cpsm == GS_PSM_CT24;
    if (!sixteenBit && !thirtyTwoBit)
        return;

    const uint32_t entryCount = fourBit ? 16u : 256u;
    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t destinationBase = (static_cast<uint32_t>(tex0.csa) & csaMask) << 4u;

    const bool loadCsm1Suffix = tex0.csm == 0u && thirtyTwoBit && !fourBit;
    const uint32_t firstEntry = loadCsm1Suffix ? destinationBase : 0u;
    bool changed = false;

    for (uint32_t entry = firstEntry; entry < entryCount; ++entry)
    {
        uint32_t sourceX = 0u;
        uint32_t sourceY = 0u;
        uint32_t sourceWidth = 1u;

        if (tex0.csm == 0u)
        {
            const uint32_t sourceIndex = swizzleClutIndexCSM1(entry);
            sourceX = sourceIndex & 0x0Fu;
            sourceY = sourceIndex >> 4u;
        }
        else
        {
            sourceWidth = texclut.cbw != 0u ? static_cast<uint32_t>(texclut.cbw) : 1u;
            sourceX = (static_cast<uint32_t>(texclut.cou) << 4u) + entry;
            sourceY = static_cast<uint32_t>(texclut.cov);
        }

        const uint32_t raw = GSMem::ReadTexture(m_texturePageCache, m_vram, tex0.cpsm, tex0.cbp, sourceWidth, sourceX, sourceY);
        const uint32_t destination = (loadCsm1Suffix ? entry : destinationBase + entry) & (sixteenBit ? 0x1FFu : 0x0FFu);
        if (sixteenBit)
        {
            const uint16_t val = static_cast<uint16_t>(raw);
            if (m_clut[destination] != val)
            {
                m_clut[destination] = val;
                changed = true;
            }
        }
        else
        {
            const uint16_t lo = static_cast<uint16_t>(raw & 0xFFFFu);
            const uint16_t hi = static_cast<uint16_t>(raw >> 16u);
            if (m_clut[destination] != lo)
            {
                m_clut[destination] = lo;
                changed = true;
            }
            if (m_clut[destination + 256u] != hi)
            {
                m_clut[destination + 256u] = hi;
                changed = true;
            }
        }
    }

    if (changed)
    {
        m_clutSliceHashesDirty = true;
        ++m_clutGen;
    }
}

void GSCpuBackend::Flush()
{
    // CPU backend is immediate. GPU backends may submit command buffers here.
}

void GSCpuBackend::TextureFlush()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_texturePageCache.Invalidate();
    invalidateFastPagePool(this);
    for (size_t i = 0; i < 8u; ++i)
    {
        const uint64_t writtenPages = m_writtenVramPages[i];
        if (writtenPages != 0ull)
        {
            m_dirtyVramPages[i] |= writtenPages;
            m_writtenVramPages[i] = 0ull;
            m_anyDirtyVram = true;
            const size_t blkBase = i << 5u;
            for (size_t k = 0u; k < 32u; ++k)
            {
                if (m_writtenVramBlocks[blkBase + k] != 0ull)
                {
                    m_dirtyVramBlocks[blkBase + k] |= m_writtenVramBlocks[blkBase + k];
                    m_writtenVramBlocks[blkBase + k] = 0ull;
                }
            }
        }
    }
    flushDirtyVramPagesUnlocked();
}

void GSCpuBackend::Sync(GSSyncReason)
{
    // CPU backend is immediate. GPU backends may wait on fences/readbacks here.
}

uint32_t GSCpuBackend::ReadVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return ReadVramUnlocked(psm, base, bw, x, y);
}

uint32_t GSCpuBackend::ReadVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y) const
{
    if (!m_vram)
        return 0u;
    return m_readVramFuncs[psm & 0x3Fu](m_vram, base, bw, x, y);
}

uint32_t GSCpuBackend::ReadTextureVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y)
{
    if (!m_vram)
        return 0u;

    return GSMem::ReadTexture(m_texturePageCache, m_vram, psm, base, bw, x, y);
}

void GSCpuBackend::WriteVram(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    WriteVramUnlocked(psm, base, bw, x, y, value);
}

void GSCpuBackend::WriteVramUnlocked(uint32_t psm, uint32_t base, uint32_t bw, uint32_t x, uint32_t y, uint32_t value)
{
    if (!m_vram)
        return;
    const uint32_t p = psm & 0x3Fu;
    m_writeVramFuncs[p](m_vram, base, bw, x, y, value);
    uint32_t pageW = 64u, pageH = 32u, blockW = 8u, blockH = 8u, blockShift = 6u;
    switch (p)
    {
    case GS_PSM_CT32:
    case GS_PSM_CT24:
    case GS_PSM_Z32:
    case GS_PSM_Z24:
    case GS_PSM_T8H:
    case GS_PSM_T4HL:
    case GS_PSM_T4HH:
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
    case GS_PSM_T8:
    case GS_PSM_T4:
    {
        psmGridParams(static_cast<uint8_t>(p), pageW, pageH, blockW, blockH, blockShift);
        const uint32_t effBw = std::max<uint32_t>(bw, 1u);
        const GSMem::PageSpanInfo span = GSMem::GetPageSpan(p, base, effBw, x, y);
        if (span.rowOff)
        {
            const uint32_t physBlock = (span.pagePixelBase + span.rowOff[x & (pageW - 1u)]) >> blockShift;
            markWrittenPhysicalBlockUnlocked(physBlock);
        }
        break;
    }
    default:
        break;
    }
}

void GSCpuBackend::SnapshotVram(std::vector<uint8_t> &out) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || m_vramSize == 0u)
    {
        out.clear();
        return;
    }
    out.resize(m_vramSize);
    std::memcpy(out.data(), m_vram, m_vramSize);
}

GSTransferSnapshot GSCpuBackend::GetTransferSnapshot() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    GSTransferSnapshot result = m_transferState;
    result.localToHostPendingBytes = m_localToHostReadPos < m_localToHostBuffer.size()
                                         ? m_localToHostBuffer.size() - m_localToHostReadPos
                                         : 0u;
    return result;
}

void GSCpuBackend::DrawPrimitive(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const auto &ctx = state.context;
    PS2_IF_AGRESSIVE_LOGS({
        const uint32_t primitiveIndex = s_debugPrimitiveCount.fetch_add(1u, std::memory_order_relaxed);
        if (primitiveIndex < 64u)
        {
            std::cout << "[gs:prim] idx=" << primitiveIndex
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tw=" << static_cast<uint32_t>(ctx.tex0.tw)
                      << " th=" << static_cast<uint32_t>(ctx.tex0.th)
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec
                      << " v0=(" << batch.vertices[0].x << "," << batch.vertices[0].y << ")"
                      << " uv0=(" << (batch.vertices[0].u >> 4) << "," << (batch.vertices[0].v >> 4) << ")"
                      << " stq0=(" << batch.vertices[0].s << "," << batch.vertices[0].t << "," << batch.vertices[0].q << ")"
                      << " v1=(" << batch.vertices[1].x << "," << batch.vertices[1].y << ")"
                      << " uv1=(" << (batch.vertices[1].u >> 4) << "," << (batch.vertices[1].v >> 4) << ")"
                      << " stq1=(" << batch.vertices[1].s << "," << batch.vertices[1].t << "," << batch.vertices[1].q << ")"
                      << " v2=(" << batch.vertices[2].x << "," << batch.vertices[2].y << ")"
                      << " uv2=(" << (batch.vertices[2].u >> 4) << "," << (batch.vertices[2].v >> 4) << ")"
                      << " stq2=(" << batch.vertices[2].s << "," << batch.vertices[2].t << "," << batch.vertices[2].q << ")"
                      << " rgba0=(" << static_cast<uint32_t>(batch.vertices[0].r) << ","
                      << static_cast<uint32_t>(batch.vertices[0].g) << ","
                      << static_cast<uint32_t>(batch.vertices[0].b) << ","
                      << static_cast<uint32_t>(batch.vertices[0].a) << ")"
                      << " rgba1=(" << static_cast<uint32_t>(batch.vertices[1].r) << ","
                      << static_cast<uint32_t>(batch.vertices[1].g) << ","
                      << static_cast<uint32_t>(batch.vertices[1].b) << ","
                      << static_cast<uint32_t>(batch.vertices[1].a) << ")"
                      << " rgba2=(" << static_cast<uint32_t>(batch.vertices[2].r) << ","
                      << static_cast<uint32_t>(batch.vertices[2].g) << ","
                      << static_cast<uint32_t>(batch.vertices[2].b) << ","
                      << static_cast<uint32_t>(batch.vertices[2].a) << ")"
                      << std::endl;
        }
    });

    PS2_IF_AGRESSIVE_LOGS({
        if ((state.prim.ctxt != 0u || ctx.frame.fbp == 150u) &&
            s_debugContext1PrimitiveCount.fetch_add(1u, std::memory_order_relaxed) < 32u)
        {
            std::cout << "[gs:copy-prim]"
                      << " type=" << static_cast<uint32_t>(state.prim.type)
                      << " tme=" << static_cast<uint32_t>(state.prim.tme)
                      << " abe=" << static_cast<uint32_t>(state.prim.abe)
                      << " fst=" << static_cast<uint32_t>(state.prim.fst)
                      << " ctxt=" << static_cast<uint32_t>(state.prim.ctxt)
                      << " fbp=" << ctx.frame.fbp
                      << " fbw=" << ctx.frame.fbw
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.frame.psm) << std::dec
                      << " tex0=("
                      << "tbp0=" << ctx.tex0.tbp0
                      << " tbw=" << static_cast<uint32_t>(ctx.tex0.tbw)
                      << " psm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.psm) << std::dec
                      << " tcc=" << static_cast<uint32_t>(ctx.tex0.tcc)
                      << " tfx=" << static_cast<uint32_t>(ctx.tex0.tfx)
                      << " cbp=" << ctx.tex0.cbp
                      << " cpsm=0x" << std::hex << static_cast<uint32_t>(ctx.tex0.cpsm) << std::dec
                      << " csm=" << static_cast<uint32_t>(ctx.tex0.csm)
                      << " csa=" << static_cast<uint32_t>(ctx.tex0.csa)
                      << ")"
                      << " texclut=("
                      << "cbw=" << static_cast<uint32_t>(state.texclut.cbw)
                      << " cou=" << static_cast<uint32_t>(state.texclut.cou)
                      << " cov=" << state.texclut.cov
                      << ")"
                      << " ofx=" << (ctx.xyoffset.ofx >> 4)
                      << " ofy=" << (ctx.xyoffset.ofy >> 4)
                      << " scissor=(" << ctx.scissor.x0
                      << "," << ctx.scissor.y0
                      << ")-(" << ctx.scissor.x1
                      << "," << ctx.scissor.y1 << ")"
                      << " test=0x" << std::hex << ctx.test
                      << " alpha=0x" << ctx.alpha
                      << std::dec << std::endl;
        }
    });

    switch (state.prim.type)
    {
    case GS_PRIM_SPRITE:
        DrawSprite(batch);
        break;
    case GS_PRIM_TRIANGLE:
    case GS_PRIM_TRISTRIP:
    case GS_PRIM_TRIFAN:
    {
        static const bool s_profTri = isEnvFlagEnabled("DOTHACK_PROFILE");
        const auto t0 = s_profTri ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
        DrawTriangle(batch);
        if (s_profTri)
        {
            const auto t1 = std::chrono::steady_clock::now();
            g_profDrawTriUs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()), std::memory_order_relaxed);
            g_profDrawTriCalls.fetch_add(1u, std::memory_order_relaxed);
        }
        break;
    }
    case GS_PRIM_LINE:
    case GS_PRIM_LINESTRIP:
        DrawLine(batch);
        break;
    case GS_PRIM_POINT:
    {
        const GSVertex &v = batch.vertices[0];
        int px = static_cast<int>(v.x) - (ctx.xyoffset.ofx >> 4);
        int py = static_cast<int>(v.y) - (ctx.xyoffset.ofy >> 4);
        WritePixel(state, px, py, static_cast<u32>(v.z), v.r, v.g, v.b, v.a, v.fog);
        if (ctx.scissor.x1 >= 0 && ctx.scissor.y1 >= 0 &&
            px >= std::max<int>(0, ctx.scissor.x0) && px <= ctx.scissor.x1 &&
            py >= std::max<int>(0, ctx.scissor.y0) && py <= ctx.scissor.y1)
        {
            const u32 fbw = std::max<u32>(ctx.frame.fbw, 1u);
            if (ctx.frame.fbmsk != 0xFFFFFFFFu)
                markDirtyRegionUnlocked(ctx.frame.psm, GSInternal::framePageBaseToBlock(ctx.frame.fbp), fbw,
                                        static_cast<u32>(px), static_cast<u32>(py), 1u, 1u);
            if (!ctx.zbuf.zmask)
                markDirtyRegionUnlocked(ctx.zbuf.psm, GSInternal::framePageBaseToBlock(ctx.zbuf.zbp), fbw,
                                        static_cast<u32>(px), static_cast<u32>(py), 1u, 1u);
        }
        break;
    }
    default:
        break;
    }
}

void GSCpuBackend::WritePixel(const GSDrawState &state, int x, int y, int z, uint8_t r, uint8_t g, uint8_t b, uint8_t a, uint8_t fog)
{
    const auto &ctx = state.context;
    if (x < ctx.scissor.x0 || x > ctx.scissor.x1 || y < ctx.scissor.y0 || y > ctx.scissor.y1)
        return;

    if (state.prim.fge)
    {
        const uint32_t inverseFog = 255u - fog;
        auto applyFog = [&](uint8_t input, uint8_t fogColor) -> uint8_t
        {
            return static_cast<uint8_t>(((static_cast<uint32_t>(fog) * input) >> 8) + ((inverseFog * fogColor) >> 8));
        };

        r = applyFog(r, state.fogR);
        g = applyFog(g, state.fogG);
        b = applyFog(b, state.fogB);
    }

    const u32 fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    const u32 fbw = std::max<u32>(ctx.frame.fbw, 1u);
    const u32 fpsm = ctx.frame.psm;
    const u32 zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    const u32 zpsm = ctx.zbuf.psm;

    const PixelWriteMask writeMask = classifyAlphaTest(ctx.test, a, static_cast<uint8_t>(fpsm));
    if (!writeMask.writesAnything())
    {
        return;
    }

    const uint32_t ztestMethod = (((ctx.test >> 16) & 1ull) != 0ull) ? static_cast<uint32_t>((ctx.test >> 17) & 3u) : 1u;
    const bool alphaBlendEnabled = state.prim.abe;
    const bool preserveDestinationAlpha = writeMask.writeRgb && !writeMask.writeAlpha && fpsm == GS_PSM_CT32;
    const bool destinationAlphaTestNeedsRead = ((ctx.test >> 14) & 0x1u) != 0u && (fpsm == GS_PSM_CT32 || fpsm == GS_PSM_CT16 || fpsm == GS_PSM_CT16S);

    // small optimization, avoid reading the framebuffer for simple draws
    // TODO: only one address lookup for rmw
    const bool frmw = destinationAlphaTestNeedsRead || (writeMask.writesFramebuffer() && ((ctx.frame.fbmsk != 0) || alphaBlendEnabled || preserveDestinationAlpha));

    u32 rawFramebufferPixel = 0;
    u32 fbrgba = 0;
    if (frmw)
    {
        rawFramebufferPixel = ReadVramUnlocked(fpsm, fbp, fbw, x, y);
        fbrgba = rawFramebufferPixel;

        if (bitsPerPixel(fpsm) == 16)
        {
            fbrgba = Rgba5551ToRgba8888(fbrgba);
        }
        else if (fpsm == GS_PSM_CT24)
        {
            // The GS supplies 0x80 as destination alpha for RGB24 blending.
            fbrgba |= 0x80000000u;
        }
    }

    if (!passesDestinationAlphaTest(ctx.test, static_cast<uint8_t>(fpsm), rawFramebufferPixel))
    {
        return;
    }

    bool zpass = false;
    uint32_t storedZ = 0u;
    switch (ztestMethod)
    {
    case 0:
        zpass = false;
        break;
    case 1:
        zpass = true;
        break;
    case 2:
        storedZ = ReadVramUnlocked(zpsm, zbp, fbw, x, y);
        zpass = static_cast<uint32_t>(z) >= storedZ;
        break;
    case 3:
        storedZ = ReadVramUnlocked(zpsm, zbp, fbw, x, y);
        zpass = static_cast<uint32_t>(z) > storedZ;
        break;
    }

    if (!zpass)
    {
        return;
    }

    if (writeMask.writesFramebuffer())
    {
        const u8 srcR = r;
        const u8 srcG = g;
        const u8 srcB = b;

        if (state.prim.abe)
        {
            uint8_t dr = fbrgba & 0xFF;
            uint8_t dg = (fbrgba >> 8) & 0xFF;
            uint8_t db = (fbrgba >> 16) & 0xFF;
            uint8_t da = (fbrgba >> 24) & 0xFF;

            // PABE disables alpha blending when the source alpha MSB is clear.
            if (!(state.pabe && (a & 0x80u) == 0u))
            {
                uint64_t alphaReg = ctx.alpha;
                uint8_t asel = alphaReg & 3;
                uint8_t bsel = (alphaReg >> 2) & 3;
                uint8_t csel = (alphaReg >> 4) & 3;
                uint8_t dsel = (alphaReg >> 6) & 3;
                uint8_t fix = static_cast<uint8_t>((alphaReg >> 32) & 0xFF);

                auto pickRGB = [&](uint8_t sel, int cs, int cd) -> int
                {
                    if (sel == 0)
                        return cs;
                    if (sel == 1)
                        return cd;
                    return 0;
                };
                int cAlpha = (csel == 0) ? a : (csel == 1) ? da
                                                           : fix;

                r = clampU8(((pickRGB(asel, r, dr) - pickRGB(bsel, r, dr)) * cAlpha >> 7) + pickRGB(dsel, r, dr));
                g = clampU8(((pickRGB(asel, g, dg) - pickRGB(bsel, g, dg)) * cAlpha >> 7) + pickRGB(dsel, g, dg));
                b = clampU8(((pickRGB(asel, b, db) - pickRGB(bsel, b, db)) * cAlpha >> 7) + pickRGB(dsel, b, db));
            }
            else
            {
                r = srcR;
                g = srcG;
                b = srcB;
            }
        }

        if (writeMask.writeAlpha && (ctx.fba & 0x1ull) != 0ull && ctx.frame.psm != GS_PSM_CT24)
        {
            a = static_cast<uint8_t>(a | 0x80u);
        }

        u32 pixel = pack32(r, g, b, a);

        if (ctx.frame.fbmsk != 0)
        {
            pixel = (pixel & ~ctx.frame.fbmsk) | (fbrgba & ctx.frame.fbmsk);
        }

        if (preserveDestinationAlpha)
        {
            pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
        }

        // format conversion
        if (bitsPerPixel(fpsm) == 16)
        {
            pixel = Rgba8888ToRgba5551(pixel);
        }

        WriteVramUnlocked(fpsm, fbp, fbw, x, y, pixel);
    }

    if (writeMask.writeDepth && !ctx.zbuf.zmask)
    {
        WriteVramUnlocked(zpsm, zbp, fbw, x, y, z);
    }
}

uint32_t GSCpuBackend::LookupCLUT(const GSDrawState &state,
                                  uint8_t index,
                                  uint8_t cpsm,
                                  uint8_t csm,
                                  uint8_t csa,
                                  uint8_t sourcePsm)
{
    const bool sixteenBit = cpsm == GS_PSM_CT16 || cpsm == GS_PSM_CT16S;
    const uint32_t csaMask = sixteenBit ? 0x1Fu : 0x0Fu;
    const uint32_t clutBase = (static_cast<uint32_t>(csa) & csaMask) << 4u;
    const uint32_t sourceIndex = isFourBitIndexedPsm(sourcePsm)
                                     ? (static_cast<uint32_t>(index) & 0x0Fu)
                                     : static_cast<uint32_t>(index);

    uint32_t clutIndex = (clutBase + sourceIndex) & (sixteenBit ? 0x1FFu : 0x0FFu);
    if (!sixteenBit && csm == 0u && isEightBitIndexedPsm(sourcePsm))
    {
        const uint32_t block = std::min((sourceIndex & 0xF0u) + clutBase, 240u);
        clutIndex = block + (sourceIndex & 0x0Fu);
    }

    switch (cpsm)
    {
    case GS_PSM_CT32:
    {
        const uint32_t raw = static_cast<uint32_t>(m_clut[clutIndex]) | (static_cast<uint32_t>(m_clut[clutIndex + 256u]) << 16u);
        return applyTexa(state.texa, cpsm, raw);
    }
    case GS_PSM_CT24:
    {
        const uint32_t raw = static_cast<uint32_t>(m_clut[clutIndex]) | (static_cast<uint32_t>(m_clut[clutIndex + 256u]) << 16u);
        return applyTexa(state.texa, cpsm, raw & 0x00FFFFFFu);
    }
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
        return applyTexa(state.texa, cpsm, Rgba5551ToRgba8888(m_clut[clutIndex]));
    default:
        break;
    }

    return 0xFFFF00FFu;
}

uint32_t GSCpuBackend::SampleTexture(const GSDrawState &state, float s, float t, float q, uint16_t u, uint16_t v)
{
    const auto &ctx = state.context;
    const auto &tex = ctx.tex0;

    const int texW = state.textureWidth;
    const int texH = state.textureHeight;
    const uint64_t clamp = ctx.clamp;
    const uint8_t wrapU = static_cast<uint8_t>(clamp & 0x3u);
    const uint8_t wrapV = static_cast<uint8_t>((clamp >> 2) & 0x3u);
    const uint16_t minU = static_cast<uint16_t>((clamp >> 4) & 0x3FFu);
    const uint16_t maxU = static_cast<uint16_t>((clamp >> 14) & 0x3FFu);
    const uint16_t minV = static_cast<uint16_t>((clamp >> 24) & 0x3FFu);
    const uint16_t maxV = static_cast<uint16_t>((clamp >> 34) & 0x3FFu);

    float texUf, texVf;
    if (state.prim.fst)
    {
        texUf = static_cast<float>(u) / 16.0f;
        texVf = static_cast<float>(v) / 16.0f;
    }
    else
    {
        const float invQ = 1.0f / fabsQ(q);
        texUf = s * invQ * static_cast<float>(texW);
        texVf = t * invQ * static_cast<float>(texH);
    }

    auto samplePoint = [&](int sampleU, int sampleV) -> uint32_t
    {
        sampleU = wrapTextureCoordinate(sampleU, texW, wrapU, minU, maxU);
        sampleV = wrapTextureCoordinate(sampleV, texH, wrapV, minV, maxV);

        u32 out = ReadTextureVramUnlocked(tex.psm, tex.tbp0, tex.tbw, sampleU, sampleV);

        switch (tex.psm)
        {
        case GS_PSM_CT32:
        case GS_PSM_Z32:
        case GS_PSM_CT24:
        case GS_PSM_Z24:
            return applyTexa(state.texa, tex.psm, out);
        case GS_PSM_CT16:
        case GS_PSM_CT16S:
        case GS_PSM_Z16:
        case GS_PSM_Z16S:
            return applyTexa(state.texa, tex.psm, Rgba5551ToRgba8888(out));
        case GS_PSM_T8:
        case GS_PSM_T8H:
        case GS_PSM_T4:
        case GS_PSM_T4HL:
        case GS_PSM_T4HH:
            return LookupCLUT(state, static_cast<u8>(out), tex.cpsm, tex.csm, tex.csa, tex.psm);
        }

        return 0xFFFF00FFu;
    };

    if (!state.linearFilter)
    {
        return samplePoint(static_cast<int>(texUf), static_cast<int>(texVf));
    }

    const float sampleU = texUf - 0.5f;
    const float sampleV = texVf - 0.5f;
    const int u0 = static_cast<int>(std::floor(sampleU));
    const int v0 = static_cast<int>(std::floor(sampleV));
    const int u1 = u0 + 1;
    const int v1 = v0 + 1;
    const float fx = sampleU - static_cast<float>(u0);
    const float fy = sampleV - static_cast<float>(v0);

    const uint32_t c00 = samplePoint(u0, v0);
    const uint32_t c10 = samplePoint(u1, v0);
    const uint32_t c01 = samplePoint(u0, v1);
    const uint32_t c11 = samplePoint(u1, v1);

    const uint8_t r = lerpChannel(static_cast<uint8_t>(c00 & 0xFFu),
                                  static_cast<uint8_t>(c10 & 0xFFu),
                                  static_cast<uint8_t>(c01 & 0xFFu),
                                  static_cast<uint8_t>(c11 & 0xFFu),
                                  fx, fy);
    const uint8_t g = lerpChannel(static_cast<uint8_t>((c00 >> 8) & 0xFFu),
                                  static_cast<uint8_t>((c10 >> 8) & 0xFFu),
                                  static_cast<uint8_t>((c01 >> 8) & 0xFFu),
                                  static_cast<uint8_t>((c11 >> 8) & 0xFFu),
                                  fx, fy);
    const uint8_t b = lerpChannel(static_cast<uint8_t>((c00 >> 16) & 0xFFu),
                                  static_cast<uint8_t>((c10 >> 16) & 0xFFu),
                                  static_cast<uint8_t>((c01 >> 16) & 0xFFu),
                                  static_cast<uint8_t>((c11 >> 16) & 0xFFu),
                                  fx, fy);
    const uint8_t a = lerpChannel(static_cast<uint8_t>((c00 >> 24) & 0xFFu),
                                  static_cast<uint8_t>((c10 >> 24) & 0xFFu),
                                  static_cast<uint8_t>((c01 >> 24) & 0xFFu),
                                  static_cast<uint8_t>((c11 >> 24) & 0xFFu),
                                  fx, fy);

    return static_cast<uint32_t>(r) |
           (static_cast<uint32_t>(g) << 8) |
           (static_cast<uint32_t>(b) << 16) |
           (static_cast<uint32_t>(a) << 24);
}

void GSCpuBackend::DrawSprite(const GSPrimitiveBatch &batch)
{
    static const bool s_profSpr = isEnvFlagEnabled("DOTHACK_PROFILE");
    const auto t0 = s_profSpr ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};

    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    const float ofx = static_cast<float>(ctx.xyoffset.ofx) * (1.0f / 16.0f);
    const float ofy = static_cast<float>(ctx.xyoffset.ofy) * (1.0f / 16.0f);

    float fx0 = v0.x - ofx;
    float fy0 = v0.y - ofy;
    float fx1 = v1.x - ofx;
    float fy1 = v1.y - ofy;
    const u32 z1 = static_cast<u32>(v1.z);

    float u0f = 0.0f, v0f = 0.0f, u1f = 0.0f, v1f = 0.0f;
    const int texW = state.textureWidth;
    const int texH = state.textureHeight;
    if (state.prim.tme)
    {
        if (state.prim.fst)
        {
            u0f = static_cast<float>(v0.u) * (1.0f / 16.0f);
            v0f = static_cast<float>(v0.v) * (1.0f / 16.0f);
            u1f = static_cast<float>(v1.u) * (1.0f / 16.0f);
            v1f = static_cast<float>(v1.v) * (1.0f / 16.0f);
        }
        else
        {
            const float q0 = fabsQ(v0.q);
            const float q1 = fabsQ(v1.q);
            u0f = (v0.s / q0) * static_cast<float>(texW);
            v0f = (v0.t / q0) * static_cast<float>(texH);
            u1f = (v1.s / q1) * static_cast<float>(texW);
            v1f = (v1.t / q1) * static_cast<float>(texH);
        }
    }

    if (fx0 > fx1)
    {
        std::swap(fx0, fx1);
        std::swap(u0f, u1f);
    }
    if (fy0 > fy1)
    {
        std::swap(fy0, fy1);
        std::swap(v0f, v1f);
    }

    int unclippedX0 = static_cast<int>(std::ceil(fx0 - 0.5f));
    int unclippedX1 = static_cast<int>(std::ceil(fx1 - 0.5f)) - 1;
    int unclippedY0 = static_cast<int>(std::ceil(fy0 - 0.5f));
    int unclippedY1 = static_cast<int>(std::ceil(fy1 - 0.5f)) - 1;

    if (unclippedX1 < unclippedX0)
        unclippedX1 = unclippedX0;
    if (unclippedY1 < unclippedY0)
        unclippedY1 = unclippedY0;

    if (unclippedX1 < ctx.scissor.x0 || unclippedX0 > ctx.scissor.x1 ||
        unclippedY1 < ctx.scissor.y0 || unclippedY0 > ctx.scissor.y1)
        return;

    const int drawX0 = clampInt(unclippedX0, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY0 = clampInt(unclippedY0, ctx.scissor.y0, ctx.scissor.y1);
    const int drawX1 = clampInt(unclippedX1, ctx.scissor.x0, ctx.scissor.x1);
    const int drawY1 = clampInt(unclippedY1, ctx.scissor.y0, ctx.scissor.y1);

    const uint32_t fpsm = ctx.frame.psm;
    const uint32_t fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    const uint32_t fbw = std::max<uint32_t>(ctx.frame.fbw, 1u);
    const u32 zpsm = ctx.zbuf.psm;
    const uint32_t zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    const uint64_t testReg = ctx.test;
    const bool ate = (testReg & 1ull) != 0ull;
    const uint32_t atst = static_cast<uint32_t>((testReg >> 1) & 7u);
    const uint8_t aref = static_cast<uint8_t>((testReg >> 4) & 0xFFu);
    const uint8_t afail = static_cast<uint8_t>((testReg >> 12) & 0x3u);
    const uint32_t ztestMethod = (((testReg >> 16) & 1ull) != 0ull) ? static_cast<uint32_t>((testReg >> 17) & 3u) : 1u;
    if (ztestMethod == 0u)
        return;
    if (ate && atst == 0u && afail == 0u)
        return;
    const bool date = ((testReg >> 14) & 1ull) != 0ull && (fpsm == GS_PSM_CT32 || fpsm == GS_PSM_CT16 || fpsm == GS_PSM_CT16S);
    const bool zWriteEnabled = !ctx.zbuf.zmask;
    const bool abe = state.prim.abe;
    const bool pabe = state.pabe;
    const bool fge = state.prim.fge;
    const bool fbaBit = ((ctx.fba & 1ull) != 0ull) && (fpsm != GS_PSM_CT24);
    const u32 fbmsk = ctx.frame.fbmsk;
    const bool fb16 = (bitsPerPixel(fpsm) == 16);
    const bool fb24 = (fpsm == GS_PSM_CT24);
    const uint64_t alphaReg = ctx.alpha;
    const uint8_t asel = static_cast<uint8_t>(alphaReg & 3u);
    const uint8_t bsel = static_cast<uint8_t>((alphaReg >> 2) & 3u);
    const uint8_t csel = static_cast<uint8_t>((alphaReg >> 4) & 3u);
    const uint8_t dsel = static_cast<uint8_t>((alphaReg >> 6) & 3u);
    const uint8_t alphaFix = static_cast<uint8_t>((alphaReg >> 32) & 0xFFu);
    const bool alphaSimplePass = (!ate || atst == 1u);

    const auto readFbFn = m_readVramFuncs[fpsm & 0x3Fu];
    const auto writeFbFn = m_writeVramFuncs[fpsm & 0x3Fu];
    const auto readZFn = m_readVramFuncs[zpsm & 0x3Fu];
    const auto writeZFn = m_writeVramFuncs[zpsm & 0x3Fu];
    uint8_t *const vram = m_vram;
    uint32_t *const vram32 = reinterpret_cast<uint32_t *>(vram);
    const bool fbIsZ32 = (fpsm == GS_PSM_Z32);
    const bool fastFb32 = (fpsm == GS_PSM_CT32 || (fbIsZ32 && alphaSimplePass));
    const bool fastZ32 = (zpsm == GS_PSM_Z24 || zpsm == GS_PSM_Z32);
    const bool fastZ24 = (zpsm == GS_PSM_Z24);

    const uint8_t baseR = v1.r, baseG = v1.g, baseB = v1.b, baseA = v1.a;
    const uint32_t fogVal = v1.fog;
    const uint32_t invFog = 255u - fogVal;

    auto emitPixel = [&](int x, int y, const u16 *fbRowTbl, u32 fbPageRow, const u16 *zRowTbl, u32 zPageRow,
                         uint8_t r, uint8_t g, uint8_t b, uint8_t a)
    {
        if (fge)
        {
            r = static_cast<uint8_t>(((fogVal * r) >> 8) + ((invFog * state.fogR) >> 8));
            g = static_cast<uint8_t>(((fogVal * g) >> 8) + ((invFog * state.fogG) >> 8));
            b = static_cast<uint8_t>(((fogVal * b) >> 8) + ((invFog * state.fogB) >> 8));
        }

        PixelWriteMask writeMask{true, true, true};
        if (!alphaSimplePass)
        {
            writeMask = classifyAlphaTest(testReg, a, static_cast<uint8_t>(fpsm));
            if (!writeMask.writesAnything())
                return;
        }

        const bool preserveDstAlpha = writeMask.writeRgb && !writeMask.writeAlpha && fpsm == GS_PSM_CT32;
        const bool frmw = date || (writeMask.writesFramebuffer() && (fbmsk != 0u || abe || preserveDstAlpha));
        const u32 fbWordIdx = fastFb32 ? ((((fbPageRow + (static_cast<u32>(x) >> 6)) << 11) + fbRowTbl[x & 63]) & 0xFFFFFu) : 0u;
        const u32 zWordIdx = fastZ32 ? ((((zPageRow + (static_cast<u32>(x) >> 6)) << 11) + zRowTbl[x & 63]) & 0xFFFFFu) : 0u;

        u32 rawFb = 0u;
        u32 fbrgba = 0u;
        if (frmw)
        {
            rawFb = fastFb32 ? vram32[fbWordIdx] : readFbFn(vram, fbp, fbw, x, y);
            fbrgba = fb16 ? Rgba5551ToRgba8888(static_cast<u16>(rawFb)) : (fb24 ? (rawFb | 0x80000000u) : rawFb);
        }

        if (date && !passesDestinationAlphaTest(testReg, static_cast<uint8_t>(fpsm), rawFb))
            return;

        if (ztestMethod >= 2u)
        {
            const uint32_t storedZ = fastZ32 ? (fastZ24 ? (vram32[zWordIdx] & 0x00FFFFFFu) : vram32[zWordIdx])
                                             : readZFn(vram, zbp, fbw, x, y);
            if (ztestMethod == 2u ? (z1 < storedZ) : (z1 <= storedZ))
                return;
        }

        if (writeMask.writesFramebuffer())
        {
            if (abe && !(pabe && (a & 0x80u) == 0u))
            {
                const int dr = static_cast<int>(fbrgba & 0xFFu);
                const int dg = static_cast<int>((fbrgba >> 8) & 0xFFu);
                const int db = static_cast<int>((fbrgba >> 16) & 0xFFu);
                const int da = static_cast<int>((fbrgba >> 24) & 0xFFu);
                const int cAlpha = (csel == 0u) ? static_cast<int>(a) : (csel == 1u ? da : static_cast<int>(alphaFix));
                auto pick = [](uint8_t sel, int cs, int cd) -> int { return sel == 0u ? cs : (sel == 1u ? cd : 0); };
                r = clampU8((((pick(asel, r, dr) - pick(bsel, r, dr)) * cAlpha) >> 7) + pick(dsel, r, dr));
                g = clampU8((((pick(asel, g, dg) - pick(bsel, g, dg)) * cAlpha) >> 7) + pick(dsel, g, dg));
                b = clampU8((((pick(asel, b, db) - pick(bsel, b, db)) * cAlpha) >> 7) + pick(dsel, b, db));
            }
            if (writeMask.writeAlpha && fbaBit)
                a |= 0x80u;
            u32 pixel = pack32(r, g, b, a);
            if (fbmsk != 0u)
                pixel = (pixel & ~fbmsk) | (fbrgba & fbmsk);
            if (preserveDstAlpha)
                pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
            if (fb16)
                pixel = Rgba8888ToRgba5551(pixel);

            if (fastFb32)
                vram32[fbWordIdx] = pixel;
            else
                writeFbFn(vram, fbp, fbw, x, y, pixel);
        }

        if (writeMask.writeDepth && zWriteEnabled)
        {
            if (fastZ32)
            {
                if (fastZ24)
                    vram32[zWordIdx] = (vram32[zWordIdx] & 0xFF000000u) | (z1 & 0x00FFFFFFu);
                else
                    vram32[zWordIdx] = z1;
            }
            else
            {
                writeZFn(vram, zbp, fbw, x, y, z1);
            }
        }
    };

    const int64_t spriteArea = static_cast<int64_t>(drawX1 - drawX0 + 1) * static_cast<int64_t>(drawY1 - drawY0 + 1);
    const int spriteRows = drawY1 - drawY0 + 1;

    if (state.prim.tme)
    {
        const auto &tex = ctx.tex0;
        const float spriteW = std::max(1.0f, fx1 - fx0);
        const float spriteH = std::max(1.0f, fy1 - fy0);
        const float invSpriteW = 1.0f / spriteW;
        const float invSpriteH = 1.0f / spriteH;
        const float du_dx = (u1f - u0f) * invSpriteW;
        const float dv_dy = (v1f - v0f) * invSpriteH;
        // On PS2 GS hardware, FST=1 SPRITE primitives evaluate U/V at integer pixel
        // coordinates (X - x0, Y - y0) rather than pixel centers (X + 0.5 - x0) for
        // both NEAREST and LINEAR filtering. Games rely on this for dynamic font
        // chunks (UV span = W + 1 with NEAREST) and for half-texel-offset bilinear
        // sprites (UV0 = 0.5, UV1 = W + 0.5 with LINEAR, e.g. boot logos / PSS FMV).
        const bool topLeftFst = state.prim.fst;
        const float texUfStart = u0f + (topLeftFst
                                            ? std::max(0.0f, static_cast<float>(drawX0) - fx0)
                                            : (static_cast<float>(drawX0) + 0.5f - fx0)) *
                                           du_dx;

        const bool texIndexed = isFourBitIndexedPsm(tex.psm) || isEightBitIndexedPsm(tex.psm);
        const int64_t texArea = static_cast<int64_t>(texW) * static_cast<int64_t>(texH);
        const bool directLargeColorSprite = !texIndexed && texArea > 256 * 256 && !state.linearFilter &&
                                            (tex.psm == GS_PSM_CT32 || tex.psm == GS_PSM_CT24 || tex.psm == GS_PSM_Z32 ||
                                             tex.psm == GS_PSM_CT16 || tex.psm == GS_PSM_CT16S);
        const uint32_t *cachedTex = nullptr;
        if (tex.tbp0 != fbp && texW > 0 && texH > 0 && texW <= 1024 && texH <= 1024 && !directLargeColorSprite &&
            ((texIndexed && (texArea <= 256 * 256 || spriteArea >= texArea / 8)) ||
             spriteArea >= std::max<int64_t>(2048, texArea / 8)))
        {
            cachedTex = getOrDecodeTextureUnlocked(state);
        }

        const uint64_t clampReg = ctx.clamp;
        const uint8_t wrapU = static_cast<uint8_t>(clampReg & 0x3u);
        const uint8_t wrapV = static_cast<uint8_t>((clampReg >> 2) & 0x3u);
        const uint16_t minU = static_cast<uint16_t>((clampReg >> 4) & 0x3FFu);
        const uint16_t maxU = static_cast<uint16_t>((clampReg >> 14) & 0x3FFu);
        const uint16_t minV = static_cast<uint16_t>((clampReg >> 24) & 0x3FFu);
        const uint16_t maxV = static_cast<uint16_t>((clampReg >> 34) & 0x3FFu);
        const bool simpleRepeat = (wrapU == 0u && wrapV == 0u && (texW & (texW - 1)) == 0 && (texH & (texH - 1)) == 0);
        const int maskW = texW - 1;
        const int maskH = texH - 1;
        const bool linearFilter = state.linearFilter;
        const bool srcIsZ32 = (tex.psm == GS_PSM_Z32);
        const bool fastDirectCt32 = (!cachedTex && !linearFilter &&
                                     (tex.psm == GS_PSM_CT32 || tex.psm == GS_PSM_CT24 || srcIsZ32) &&
                                     (tex.tbp0 & 31u) == 0u && tex.tbw >= 1u && texW > 0 && texH > 0);
        const bool fastDirectCt16 = (!cachedTex && !linearFilter && (tex.psm == GS_PSM_CT16 || tex.psm == GS_PSM_CT16S) &&
                                     texW > 0 && texH > 0);
        const uint32_t srcTbp = tex.tbp0;
        const uint32_t srcTbw = std::max<uint32_t>(tex.tbw, 1u);
        const uint32_t ta0Shifted = static_cast<uint32_t>(state.texa.ta0) << 24u;
        const uint32_t ta1Shifted = static_cast<uint32_t>(state.texa.ta1) << 24u;
        const bool aem = state.texa.aem != 0u;
        const bool wantParallelSprite = (spriteRows >= 32) && (spriteArea >= 16384);
        const uint32_t texPageCols = (static_cast<uint32_t>(texW) + 63u) >> 6u;
        const uint32_t texPageRows = (static_cast<uint32_t>(texH) + 31u) >> 5u;
        const bool texPageBounded = (wrapU <= 1u && wrapV <= 1u) && (texPageCols <= srcTbw) && (texPageCols > 0u && texPageRows > 0u);
        GsFastPagePool *const fastPagePool = (fastDirectCt32 && tex.tbp0 != fbp)
                                                 ? getFastPagePool(this)
                                                 : nullptr;
        const bool poolCanPrewarm = (fastPagePool != nullptr) && texPageBounded &&
                                    (static_cast<uint64_t>(srcTbw) * static_cast<uint64_t>(texPageRows) <= GsFastPagePool::kNumSlots);
        const bool canParallel = ((cachedTex != nullptr) ||
                                  (fastDirectCt16 && tex.tbp0 == fbp) ||
                                  (fastDirectCt32 && (tex.tbp0 == fbp || poolCanPrewarm))) &&
                                 wantParallelSprite;
        const bool poolPrewarmed = canParallel && fastDirectCt32 && (fastPagePool != nullptr) && poolCanPrewarm;
        if (poolPrewarmed)
        {
            uint32_t pr0 = 0u, pr1 = texPageRows - 1u;
            uint32_t pc0 = 0u, pc1 = texPageCols - 1u;
            if (du_dx >= 0.0f && dv_dy >= 0.0f)
            {
                const int suMin = fastFloor(texUfStart);
                const int suMax = fastFloor(texUfStart + static_cast<float>(drawX1 - drawX0) * du_dx);
                const float tv0 = v0f + (topLeftFst
                                             ? std::max(0.0f, static_cast<float>(drawY0) - fy0)
                                             : (static_cast<float>(drawY0) + 0.5f - fy0)) *
                                            dv_dy;
                const float tv1 = v0f + (topLeftFst
                                             ? std::max(0.0f, static_cast<float>(drawY1) - fy0)
                                             : (static_cast<float>(drawY1) + 0.5f - fy0)) *
                                            dv_dy;
                const int svMin = fastFloor(tv0);
                const int svMax = fastFloor(tv1);
                const bool uBounded = (wrapU == 1u) || (suMin >= 0 && suMax < texW);
                const bool vBounded = (wrapV == 1u) || (svMin >= 0 && svMax < texH);
                if (uBounded && suMin <= suMax)
                {
                    pc0 = static_cast<uint32_t>(clampInt(suMin, 0, texW - 1)) >> 6u;
                    pc1 = static_cast<uint32_t>(clampInt(suMax, 0, texW - 1)) >> 6u;
                }
                if (vBounded && svMin <= svMax)
                {
                    pr0 = static_cast<uint32_t>(clampInt(svMin, 0, texH - 1)) >> 5u;
                    pr1 = static_cast<uint32_t>(clampInt(svMax, 0, texH - 1)) >> 5u;
                }
            }
            const uint32_t basePage = srcTbp >> 5u;
            for (uint32_t pr = pr0; pr <= pr1; ++pr)
            {
                const uint32_t rowBase = basePage + pr * srcTbw;
                for (uint32_t pc = pc0; pc <= pc1; ++pc)
                {
                    fastPagePool->resolvePage32(vram, (rowBase + pc) & 511u);
                }
            }
        }
        const bool oneToOneStep = !linearFilter && (du_dx == 1.0f) && state.prim.fst && texW > 0;
        const int startSuFloor = oneToOneStep ? fastFloor(texUfStart) : 0;

        const bool fastSprite32 = fastFb32 && !date && !pabe && !fge && !fbaBit && fbmsk == 0u &&
                                  ztestMethod < 2u && (alphaSimplePass || afail == 0u) && (!zWriteEnabled || fastZ32);
        const bool texHasAlpha = (tex.tcc != 0u);
        const bool noModulate = (tex.tfx == 1u) ||
                                (tex.tfx == 0u && baseR == 128u && baseG == 128u && baseB == 128u && (!texHasAlpha || baseA == 128u));
        const bool noModulateRgb = (tex.tfx == 1u) ||
                                   (tex.tfx == 0u && baseR == 128u && baseG == 128u && baseB == 128u);
        const bool stdAlphaBlend = (asel == 0u && bsel == 1u && dsel == 1u);
        const bool opaqueNoAteFast = fastSprite32 && !abe && alphaSimplePass && !zWriteEnabled && noModulate;
        const bool simpleClampOrRepeat = (wrapU <= 1u && wrapV <= 1u) &&
                                         ((wrapU == 1u) || (texW & (texW - 1)) == 0) &&
                                         ((wrapV == 1u) || (texH & (texH - 1)) == 0);
        const bool clampU = (wrapU == 1u);
        const bool clampV = (wrapV == 1u);
        const bool avxSprite32 = fastFb32 && !date && !pabe && !fge && (!zWriteEnabled || fastZ32) &&
                                 (alphaSimplePass || afail == 0u) && (tex.tfx <= 1u) && simpleClampOrRepeat;
        const u32 fixedBaseAlphaShifted = static_cast<u32>(baseA) << 24u;

        auto emitFastSprite32Texel = [&](int x, const u16 *fbRowTbl, u32 fbPageRow, const u16 *zRowTbl, u32 zPageRow, uint32_t texel)
        {
            const u32 fbWordIdx = (((fbPageRow + (static_cast<u32>(x) >> 6u)) << 11u) + fbRowTbl[x & 63]) & 0xFFFFFu;
            if (opaqueNoAteFast)
            {
                vram32[fbWordIdx] = texHasAlpha ? texel : ((texel & 0x00FFFFFFu) | fixedBaseAlphaShifted);
                return;
            }
            uint8_t cr, cg, cb, ca;
            if (noModulate)
            {
                cr = static_cast<uint8_t>(texel & 0xFFu);
                cg = static_cast<uint8_t>((texel >> 8u) & 0xFFu);
                cb = static_cast<uint8_t>((texel >> 16u) & 0xFFu);
                ca = texHasAlpha ? static_cast<uint8_t>((texel >> 24u) & 0xFFu) : baseA;
            }
            else
            {
                const TextureCombineResult combined = combineTexture(
                    tex, baseR, baseG, baseB, baseA,
                    static_cast<uint8_t>(texel & 0xFFu),
                    static_cast<uint8_t>((texel >> 8u) & 0xFFu),
                    static_cast<uint8_t>((texel >> 16u) & 0xFFu),
                    static_cast<uint8_t>((texel >> 24u) & 0xFFu));
                cr = combined.r;
                cg = combined.g;
                cb = combined.b;
                ca = combined.a;
            }
            if (!alphaSimplePass && !passesAlphaTestFast(atst, aref, ca))
                return;
            if (abe)
            {
                const u32 fbrgba = vram32[fbWordIdx];
                const int dr = static_cast<int>(fbrgba & 0xFFu);
                const int dg = static_cast<int>((fbrgba >> 8u) & 0xFFu);
                const int db = static_cast<int>((fbrgba >> 16u) & 0xFFu);
                const int da = static_cast<int>((fbrgba >> 24u) & 0xFFu);
                const int cAlpha = (csel == 0u) ? static_cast<int>(ca) : (csel == 1u ? da : static_cast<int>(alphaFix));
                if (stdAlphaBlend)
                {
                    cr = clampU8((((static_cast<int>(cr) - dr) * cAlpha) >> 7) + dr);
                    cg = clampU8((((static_cast<int>(cg) - dg) * cAlpha) >> 7) + dg);
                    cb = clampU8((((static_cast<int>(cb) - db) * cAlpha) >> 7) + db);
                }
                else
                {
                    auto pick = [](uint8_t sel, int cs, int cd) -> int { return sel == 0u ? cs : (sel == 1u ? cd : 0); };
                    cr = clampU8((((pick(asel, cr, dr) - pick(bsel, cr, dr)) * cAlpha) >> 7) + pick(dsel, cr, dr));
                    cg = clampU8((((pick(asel, cg, dg) - pick(bsel, cg, dg)) * cAlpha) >> 7) + pick(dsel, cg, dg));
                    cb = clampU8((((pick(asel, cb, db) - pick(bsel, cb, db)) * cAlpha) >> 7) + pick(dsel, cb, db));
                }
            }
            vram32[fbWordIdx] = pack32(cr, cg, cb, ca);
            if (zWriteEnabled)
            {
                const u32 zWordIdx = (((zPageRow + (static_cast<u32>(x) >> 6u)) << 11u) + zRowTbl[x & 63]) & 0xFFFFFu;
                vram32[zWordIdx] = fastZ24 ? ((vram32[zWordIdx] & 0xFF000000u) | (z1 & 0x00FFFFFFu)) : z1;
            }
        };

        if (s_profSpr)
        {
            if (cachedTex && !linearFilter) g_profSprCached.fetch_add(1u, std::memory_order_relaxed);
            else if (fastDirectCt32) g_profSprDirect32.fetch_add(1u, std::memory_order_relaxed);
            else if (fastDirectCt16) g_profSprDirect16.fetch_add(1u, std::memory_order_relaxed);
            else g_profSprFallback.fetch_add(1u, std::memory_order_relaxed);
        }

        auto emitSpriteScalarTexel = [&](int x, int y, const u16 *fbRowTbl, u32 fbPageRow, const u16 *zRowTbl, u32 zPageRow, uint32_t texel)
        {
            if (fastSprite32)
            {
                emitFastSprite32Texel(x, fbRowTbl, fbPageRow, zRowTbl, zPageRow, texel);
                return;
            }
            const uint8_t tr = static_cast<uint8_t>(texel & 0xFFu);
            const uint8_t tg = static_cast<uint8_t>((texel >> 8u) & 0xFFu);
            const uint8_t tb = static_cast<uint8_t>((texel >> 16u) & 0xFFu);
            const uint8_t ta = static_cast<uint8_t>((texel >> 24u) & 0xFFu);
            const TextureCombineResult color = combineTexture(tex, baseR, baseG, baseB, baseA, tr, tg, tb, ta);
            emitPixel(x, y, fbRowTbl, fbPageRow, zRowTbl, zPageRow, color.r, color.g, color.b, color.a);
        };

        auto drawTexRows = [&](int yStart, int yEnd)
        {
#if defined(__AVX2__)
        const __m256i maskFF = _mm256_set1_epi32(0xFF);
        const __m256i rgbMask = _mm256_set1_epi32(0x00FFFFFF);
        const __m256i maskTopByte = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
        const __m256i max255 = _mm256_set1_epi32(255);
        const __m256i allOnes = _mm256_set1_epi32(-1);
        const __m256i zeroI = _mm256_setzero_si256();
        const __m256i onesI = _mm256_set1_epi32(1);
        const __m256i lane07 = _mm256_set_epi32(7, 6, 5, 4, 3, 2, 1, 0);
        const __m256i fixAlphaVec = _mm256_set1_epi32(static_cast<int>(fixedBaseAlphaShifted));
        const __m256i baseRVec = _mm256_set1_epi32(baseR);
        const __m256i baseGVec = _mm256_set1_epi32(baseG);
        const __m256i baseBVec = _mm256_set1_epi32(baseB);
        const __m256i baseAVec = _mm256_set1_epi32(baseA);
        const __m256i z1Vec = _mm256_set1_epi32(static_cast<int>(fastZ24 ? (z1 & 0x00FFFFFFu) : z1));
        const __m256i zSignFlip = _mm256_set1_epi32(INT32_MIN);
        const __m256i z1KeyVec = _mm256_xor_si256(z1Vec, zSignFlip);
        const __m256i fbmskVec = _mm256_set1_epi32(static_cast<int>(fbmsk));
        const __m256i fbaMaskVec = _mm256_set1_epi32(static_cast<int>(0x80000000u));
        const bool sprFastOpaque = noModulate && !abe && alphaSimplePass && ztestMethod < 2u && !zWriteEnabled && !fbaBit && fbmsk == 0u;
        const SpriteAvxSlowCtx spriteSlowCtx{
            vram32,
            baseRVec, baseGVec, baseBVec, baseAVec,
            z1Vec, z1KeyVec, fbmskVec,
            static_cast<uint32_t>(fbmsk),
            static_cast<uint32_t>(ztestMethod),
            static_cast<uint32_t>(atst),
            static_cast<uint8_t>(baseA),
            static_cast<uint8_t>(aref),
            static_cast<uint8_t>(asel),
            static_cast<uint8_t>(bsel),
            static_cast<uint8_t>(csel),
            static_cast<uint8_t>(dsel),
            static_cast<uint8_t>(alphaFix),
            texHasAlpha, noModulate, noModulateRgb, fastZ24,
            zWriteEnabled, alphaSimplePass, abe, stdAlphaBlend, fbaBit
        };

        auto emitSpriteAvx8 = [&](int bx, __m256i texel8, const u16 *fbRowTbl, u32 fbPageRow, const u16 *zRowTbl, u32 zPageRow, __m256i xActiveMask, auto hasXMaskTag)
        {
            constexpr bool HasXMask = decltype(hasXMaskTag)::value;
            const u32 fbBaseIdx = (((fbPageRow + (static_cast<u32>(bx) >> 6u)) << 11u) + fbRowTbl[bx & 63]) & 0xFFFFFu;
            if constexpr (!HasXMask)
            {
                if (sprFastOpaque)
                {
                    if (!texHasAlpha)
                        texel8 = _mm256_or_si256(_mm256_and_si256(texel8, rgbMask), fixAlphaVec);
                    gsStoreBlock8(vram32 + fbBaseIdx, texel8);
                    return;
                }
            }
            gsEmitSpriteAvx8Slow(spriteSlowCtx, bx, fbBaseIdx, texel8, zRowTbl, zPageRow, xActiveMask, HasXMask);
        };
#endif

        for (int y = yStart; y <= yEnd; ++y)
        {
            const u16 *const fbRowTbl = fastFb32
                ? (fbIsZ32 ? GSMem::GetPageTableRowZ32(fbp, static_cast<u32>(y)) : GSMem::GetPageTableRowC32(fbp, static_cast<u32>(y)))
                : nullptr;
            const u32 fbPageRow = (fbp >> 5) + (static_cast<u32>(y) >> 5) * fbw;
            const u16 *const zRowTbl = fastZ32 ? GSMem::GetPageTableRowZ32(zbp, static_cast<u32>(y)) : nullptr;
            const u32 zPageRow = (zbp >> 5) + (static_cast<u32>(y) >> 5) * fbw;
            const float texVf = v0f + (topLeftFst
                                           ? std::max(0.0f, static_cast<float>(y) - fy0)
                                           : (static_cast<float>(y) + 0.5f - fy0)) *
                                          dv_dy;

            if (cachedTex && !linearFilter)
            {
                const int svRaw = fastFloor(texVf);
                const int svWrapped = simpleRepeat ? (svRaw & maskH)
                                                   : (clampV ? clampInt(svRaw, 0, maskH) : wrapTextureCoordinate(svRaw, texH, wrapV, minV, maxV));
                const uint32_t *const texRow = cachedTex + static_cast<size_t>(svWrapped) * static_cast<size_t>(texW);
                float texUf = texUfStart;
                int suCur = startSuFloor;
                int x = drawX0;
#if defined(__AVX2__)
                if (avxSprite32 && (drawX1 - drawX0 + 1) >= 4)
                {
                    const int leadOffset = x & 7;
                    const int firstEnd = std::min(drawX1, (x | 7));
                    const int leadCount = firstEnd - x + 1;
                    const bool doLeadMask = (leadOffset != 0) && (leadCount >= 3);
                    if (leadOffset != 0 && !doLeadMask)
                    {
                        while (x <= firstEnd)
                        {
                            const int su = oneToOneStep ? suCur : fastFloor(texUf);
                            const int suW = clampU ? clampInt(su, 0, maskW) : (su & maskW);
                            emitSpriteScalarTexel(x, y, fbRowTbl, fbPageRow, zRowTbl, zPageRow, texRow[suW]);
                            ++x; texUf += du_dx; ++suCur;
                        }
                    }
                    else if (doLeadMask)
                    {
                        suCur -= leadOffset;
                        x &= ~7;
                    }

                    const __m256 du8 = _mm256_set1_ps(8.0f * du_dx);
                    const __m256 laneDelta = _mm256_sub_ps(
                        _mm256_set_ps(7.0f, 6.0f, 5.0f, 4.0f, 3.0f, 2.0f, 1.0f, 0.0f),
                        _mm256_set1_ps(static_cast<float>(doLeadMask ? leadOffset : 0)));
                    __m256 uVec = _mm256_add_ps(_mm256_set1_ps(texUf),
                                                _mm256_mul_ps(laneDelta, _mm256_set1_ps(du_dx)));
                    const __m256i wMaskVec = _mm256_set1_epi32(maskW);
                    const int *const rowIntPtr = reinterpret_cast<const int *>(texRow);

                    auto fetchNearestTex8 = [&]() -> __m256i
                    {
                        if (oneToOneStep)
                        {
                            if (!clampU)
                            {
                                const int suStart = suCur & maskW;
                                if (suStart + 8 <= texW)
                                    return _mm256_loadu_si256(reinterpret_cast<const __m256i *>(texRow + suStart));
                                const __m256i suIdx = _mm256_and_si256(_mm256_add_epi32(_mm256_set1_epi32(suCur), lane07), wMaskVec);
                                return _mm256_i32gather_epi32(rowIntPtr, suIdx, 4);
                            }
                            if (suCur >= 0 && suCur + 8 <= texW)
                                return _mm256_loadu_si256(reinterpret_cast<const __m256i *>(texRow + suCur));
                            const __m256i suRaw = _mm256_add_epi32(_mm256_set1_epi32(suCur), lane07);
                            const __m256i suIdx = _mm256_max_epi32(zeroI, _mm256_min_epi32(suRaw, wMaskVec));
                            return _mm256_i32gather_epi32(rowIntPtr, suIdx, 4);
                        }
                        const __m256i uInt = _mm256_cvttps_epi32(_mm256_floor_ps(uVec));
                        const __m256i suIdx = clampU ? _mm256_max_epi32(zeroI, _mm256_min_epi32(uInt, wMaskVec))
                                                     : _mm256_and_si256(uInt, wMaskVec);
                        return _mm256_i32gather_epi32(rowIntPtr, suIdx, 4);
                    };

                    if (doLeadMask)
                    {
                        const __m256i leadMask = _mm256_and_si256(
                            _mm256_cmpgt_epi32(lane07, _mm256_set1_epi32(leadOffset - 1)),
                            _mm256_cmpgt_epi32(_mm256_set1_epi32(firstEnd - x + 1), lane07));
                        emitSpriteAvx8(x, fetchNearestTex8(), fbRowTbl, fbPageRow, zRowTbl, zPageRow, leadMask, std::true_type{});
                        uVec = _mm256_add_ps(uVec, du8);
                        texUf += static_cast<float>(8 - leadOffset) * du_dx;
                        suCur += 8;
                        x = firstEnd + 1;
                    }
                    for (; x + 7 <= drawX1; x += 8, uVec = _mm256_add_ps(uVec, du8), texUf += 8.0f * du_dx, suCur += 8)
                    {
                        emitSpriteAvx8(x, fetchNearestTex8(), fbRowTbl, fbPageRow, zRowTbl, zPageRow, allOnes, std::false_type{});
                    }
                    if (x <= drawX1 && (drawX1 - x + 1) >= 3)
                    {
                        const int rem = drawX1 - x + 1;
                        const __m256i trailMask = _mm256_cmpgt_epi32(_mm256_set1_epi32(rem), lane07);
                        emitSpriteAvx8(x, fetchNearestTex8(), fbRowTbl, fbPageRow, zRowTbl, zPageRow, trailMask, std::true_type{});
                        x = drawX1 + 1;
                    }
                }
#endif
                for (; x <= drawX1; ++x, texUf += du_dx, ++suCur)
                {
                    const int su = oneToOneStep ? suCur : fastFloor(texUf);
                    const uint32_t texel = simpleRepeat ? texRow[su & maskW]
                                                        : (clampU ? texRow[clampInt(su, 0, maskW)] : texRow[wrapTextureCoordinate(su, texW, wrapU, minU, maxU)]);
                    emitSpriteScalarTexel(x, y, fbRowTbl, fbPageRow, zRowTbl, zPageRow, texel);
                }
            }
            else if (cachedTex && linearFilter)
            {
                const float sv = texVf - 0.5f;
                const int v0i = fastFloor(sv);
                const int fy8 = static_cast<int>((sv - static_cast<float>(v0i)) * 256.0f);
                const int ify8 = 256 - fy8;
                const int rv0 = (simpleRepeat ? (v0i & maskH) : (clampV ? clampInt(v0i, 0, maskH) : wrapTextureCoordinate(v0i, texH, wrapV, minV, maxV))) * texW;
                const int rv1 = (simpleRepeat ? ((v0i + 1) & maskH) : (clampV ? clampInt(v0i + 1, 0, maskH) : wrapTextureCoordinate(v0i + 1, texH, wrapV, minV, maxV))) * texW;
                const uint32_t *const row0 = cachedTex + rv0;
                const uint32_t *const row1 = cachedTex + rv1;
                float texUf = texUfStart;
                int x = drawX0;
#if defined(__AVX2__)
                if (avxSprite32 && (drawX1 - drawX0 + 1) >= 4)
                {
                    const int leadOffset = x & 7;
                    const int firstEnd = std::min(drawX1, (x | 7));
                    const int leadCount = firstEnd - x + 1;
                    const bool doLeadMask = (leadOffset != 0) && (leadCount >= 3);
                    if (leadOffset != 0 && !doLeadMask)
                    {
                        while (x <= firstEnd)
                        {
                            const float su = texUf - 0.5f;
                            const int u0 = fastFloor(su);
                            const int fx8 = static_cast<int>((su - static_cast<float>(u0)) * 256.0f);
                            const int ifx8 = 256 - fx8;
                            const int w00 = (ifx8 * ify8) >> 8;
                            const int w10 = (fx8 * ify8) >> 8;
                            const int w01 = (ifx8 * fy8) >> 8;
                            const int w11 = 256 - w00 - w10 - w01;
                            const int ru0 = clampU ? clampInt(u0, 0, maskW) : (u0 & maskW);
                            const int ru1 = clampU ? clampInt(u0 + 1, 0, maskW) : ((u0 + 1) & maskW);
                            const uint32_t c00 = row0[ru0], c10 = row0[ru1], c01 = row1[ru0], c11 = row1[ru1];
                            const uint32_t rb = (((c00 & 0x00FF00FFu) * w00 + (c10 & 0x00FF00FFu) * w10 +
                                                  (c01 & 0x00FF00FFu) * w01 + (c11 & 0x00FF00FFu) * w11) >> 8) & 0x00FF00FFu;
                            const uint32_t ga = ((((c00 >> 8) & 0x00FF00FFu) * w00 + ((c10 >> 8) & 0x00FF00FFu) * w10 +
                                                  ((c01 >> 8) & 0x00FF00FFu) * w01 + ((c11 >> 8) & 0x00FF00FFu) * w11)) & 0xFF00FF00u;
                            emitSpriteScalarTexel(x, y, fbRowTbl, fbPageRow, zRowTbl, zPageRow, rb | ga);
                            ++x; texUf += du_dx;
                        }
                    }
                    else if (doLeadMask)
                    {
                        x &= ~7;
                    }

                    const __m256 du8 = _mm256_set1_ps(8.0f * du_dx);
                    const __m256 laneDelta = _mm256_sub_ps(
                        _mm256_set_ps(7.0f, 6.0f, 5.0f, 4.0f, 3.0f, 2.0f, 1.0f, 0.0f),
                        _mm256_set1_ps(static_cast<float>(doLeadMask ? leadOffset : 0)));
                    __m256 suVec = _mm256_sub_ps(
                        _mm256_add_ps(_mm256_set1_ps(texUf),
                                      _mm256_mul_ps(laneDelta, _mm256_set1_ps(du_dx))),
                        _mm256_set1_ps(0.5f));
                    const __m256i wMaskVec = _mm256_set1_epi32(maskW);
                    const __m256i i256 = _mm256_set1_epi32(256);
                    const __m256i fy8Vec = _mm256_set1_epi32(fy8);
                    const __m256i ify8Vec = _mm256_set1_epi32(ify8);
                    const __m256 f256 = _mm256_set1_ps(256.0f);
                    const __m256i mask00FF = _mm256_set1_epi32(0x00FF00FF);
                    const __m256i maskFF00 = _mm256_set1_epi32(static_cast<int>(0xFF00FF00u));
                    const int *const r0Ptr = reinterpret_cast<const int *>(row0);
                    const int *const r1Ptr = reinterpret_cast<const int *>(row1);

                    auto fetchBilinearTex8 = [&]() -> __m256i
                    {
                        const __m256 fu0 = _mm256_floor_ps(suVec);
                        const __m256i u0 = _mm256_cvttps_epi32(fu0);
                        const __m256i fx8 = _mm256_cvttps_epi32(_mm256_mul_ps(_mm256_sub_ps(suVec, fu0), f256));
                        const __m256i ifx8 = _mm256_sub_epi32(i256, fx8);
                        const __m256i w00 = _mm256_srai_epi32(_mm256_mullo_epi32(ifx8, ify8Vec), 8);
                        const __m256i w10 = _mm256_srai_epi32(_mm256_mullo_epi32(fx8, ify8Vec), 8);
                        const __m256i w01 = _mm256_srai_epi32(_mm256_mullo_epi32(ifx8, fy8Vec), 8);
                        const __m256i w11 = _mm256_sub_epi32(_mm256_sub_epi32(_mm256_sub_epi32(i256, w00), w10), w01);
                        const __m256i u1 = _mm256_add_epi32(u0, onesI);
                        const __m256i ru0 = clampU ? _mm256_max_epi32(zeroI, _mm256_min_epi32(u0, wMaskVec)) : _mm256_and_si256(u0, wMaskVec);
                        const __m256i ru1 = clampU ? _mm256_max_epi32(zeroI, _mm256_min_epi32(u1, wMaskVec)) : _mm256_and_si256(u1, wMaskVec);
                        const __m128i ru0Lo = _mm256_castsi256_si128(ru0);
                        const __m128i ru0Hi = _mm256_extracti128_si256(ru0, 1);
                        const uint32_t u0_0 = static_cast<uint32_t>(_mm_cvtsi128_si32(ru0Lo));
                        const uint32_t u0_1 = static_cast<uint32_t>(_mm_extract_epi32(ru0Lo, 1));
                        const uint32_t u0_2 = static_cast<uint32_t>(_mm_extract_epi32(ru0Lo, 2));
                        const uint32_t u0_3 = static_cast<uint32_t>(_mm_extract_epi32(ru0Lo, 3));
                        const uint32_t u0_4 = static_cast<uint32_t>(_mm_cvtsi128_si32(ru0Hi));
                        const uint32_t u0_5 = static_cast<uint32_t>(_mm_extract_epi32(ru0Hi, 1));
                        const uint32_t u0_6 = static_cast<uint32_t>(_mm_extract_epi32(ru0Hi, 2));
                        const uint32_t u0_7 = static_cast<uint32_t>(_mm_extract_epi32(ru0Hi, 3));
                        __m256i c00, c10, c01, c11;
                        if (_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_cmpeq_epi32(ru1, _mm256_add_epi32(ru0, onesI)))) == 0xFF)
                        {
                            auto loadPair = [](const uint32_t *ptr) noexcept -> long long
                            {
                                uint64_t val;
                                std::memcpy(&val, ptr, sizeof(val));
                                return static_cast<long long>(val);
                            };
                            const __m256i p0a = _mm256_set_epi64x(
                                loadPair(row0 + u0_3), loadPair(row0 + u0_2),
                                loadPair(row0 + u0_1), loadPair(row0 + u0_0));
                            const __m256i p0b = _mm256_set_epi64x(
                                loadPair(row0 + u0_7), loadPair(row0 + u0_6),
                                loadPair(row0 + u0_5), loadPair(row0 + u0_4));
                            const __m256i p1a = _mm256_set_epi64x(
                                loadPair(row1 + u0_3), loadPair(row1 + u0_2),
                                loadPair(row1 + u0_1), loadPair(row1 + u0_0));
                            const __m256i p1b = _mm256_set_epi64x(
                                loadPair(row1 + u0_7), loadPair(row1 + u0_6),
                                loadPair(row1 + u0_5), loadPair(row1 + u0_4));
                            c00 = _mm256_permute4x64_epi64(
                                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(p0a), _mm256_castsi256_ps(p0b), _MM_SHUFFLE(2, 0, 2, 0))),
                                _MM_SHUFFLE(3, 1, 2, 0));
                            c10 = _mm256_permute4x64_epi64(
                                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(p0a), _mm256_castsi256_ps(p0b), _MM_SHUFFLE(3, 1, 3, 1))),
                                _MM_SHUFFLE(3, 1, 2, 0));
                            c01 = _mm256_permute4x64_epi64(
                                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(p1a), _mm256_castsi256_ps(p1b), _MM_SHUFFLE(2, 0, 2, 0))),
                                _MM_SHUFFLE(3, 1, 2, 0));
                            c11 = _mm256_permute4x64_epi64(
                                _mm256_castps_si256(_mm256_shuffle_ps(_mm256_castsi256_ps(p1a), _mm256_castsi256_ps(p1b), _MM_SHUFFLE(3, 1, 3, 1))),
                                _MM_SHUFFLE(3, 1, 2, 0));
                        }
                        else
                        {
                            const __m128i ru1Lo = _mm256_castsi256_si128(ru1);
                            const __m128i ru1Hi = _mm256_extracti128_si256(ru1, 1);
                            c00 = _mm256_set_epi32(
                                static_cast<int>(row0[u0_7]), static_cast<int>(row0[u0_6]),
                                static_cast<int>(row0[u0_5]), static_cast<int>(row0[u0_4]),
                                static_cast<int>(row0[u0_3]), static_cast<int>(row0[u0_2]),
                                static_cast<int>(row0[u0_1]), static_cast<int>(row0[u0_0]));
                            c10 = _mm256_set_epi32(
                                static_cast<int>(row0[static_cast<uint32_t>(_mm_extract_epi32(ru1Hi, 3))]),
                                static_cast<int>(row0[static_cast<uint32_t>(_mm_extract_epi32(ru1Hi, 2))]),
                                static_cast<int>(row0[static_cast<uint32_t>(_mm_extract_epi32(ru1Hi, 1))]),
                                static_cast<int>(row0[static_cast<uint32_t>(_mm_cvtsi128_si32(ru1Hi))]),
                                static_cast<int>(row0[static_cast<uint32_t>(_mm_extract_epi32(ru1Lo, 3))]),
                                static_cast<int>(row0[static_cast<uint32_t>(_mm_extract_epi32(ru1Lo, 2))]),
                                static_cast<int>(row0[static_cast<uint32_t>(_mm_extract_epi32(ru1Lo, 1))]),
                                static_cast<int>(row0[static_cast<uint32_t>(_mm_cvtsi128_si32(ru1Lo))]));
                            c01 = _mm256_set_epi32(
                                static_cast<int>(row1[u0_7]), static_cast<int>(row1[u0_6]),
                                static_cast<int>(row1[u0_5]), static_cast<int>(row1[u0_4]),
                                static_cast<int>(row1[u0_3]), static_cast<int>(row1[u0_2]),
                                static_cast<int>(row1[u0_1]), static_cast<int>(row1[u0_0]));
                            c11 = _mm256_set_epi32(
                                static_cast<int>(row1[static_cast<uint32_t>(_mm_extract_epi32(ru1Hi, 3))]),
                                static_cast<int>(row1[static_cast<uint32_t>(_mm_extract_epi32(ru1Hi, 2))]),
                                static_cast<int>(row1[static_cast<uint32_t>(_mm_extract_epi32(ru1Hi, 1))]),
                                static_cast<int>(row1[static_cast<uint32_t>(_mm_cvtsi128_si32(ru1Hi))]),
                                static_cast<int>(row1[static_cast<uint32_t>(_mm_extract_epi32(ru1Lo, 3))]),
                                static_cast<int>(row1[static_cast<uint32_t>(_mm_extract_epi32(ru1Lo, 2))]),
                                static_cast<int>(row1[static_cast<uint32_t>(_mm_extract_epi32(ru1Lo, 1))]),
                                static_cast<int>(row1[static_cast<uint32_t>(_mm_cvtsi128_si32(ru1Lo))]));
                        }
                        const __m256i w00_16 = _mm256_or_si256(w00, _mm256_slli_epi32(w00, 16));
                        const __m256i w10_16 = _mm256_or_si256(w10, _mm256_slli_epi32(w10, 16));
                        const __m256i w01_16 = _mm256_or_si256(w01, _mm256_slli_epi32(w01, 16));
                        const __m256i w11_16 = _mm256_or_si256(w11, _mm256_slli_epi32(w11, 16));
                        const __m256i rbSum = _mm256_add_epi16(
                            _mm256_add_epi16(_mm256_mullo_epi16(_mm256_and_si256(c00, mask00FF), w00_16),
                                             _mm256_mullo_epi16(_mm256_and_si256(c10, mask00FF), w10_16)),
                            _mm256_add_epi16(_mm256_mullo_epi16(_mm256_and_si256(c01, mask00FF), w01_16),
                                             _mm256_mullo_epi16(_mm256_and_si256(c11, mask00FF), w11_16)));
                        const __m256i rb = _mm256_and_si256(_mm256_srli_epi16(rbSum, 8), mask00FF);
                        const __m256i gaSum = _mm256_add_epi16(
                            _mm256_add_epi16(_mm256_mullo_epi16(_mm256_and_si256(_mm256_srli_epi32(c00, 8), mask00FF), w00_16),
                                             _mm256_mullo_epi16(_mm256_and_si256(_mm256_srli_epi32(c10, 8), mask00FF), w10_16)),
                            _mm256_add_epi16(_mm256_mullo_epi16(_mm256_and_si256(_mm256_srli_epi32(c01, 8), mask00FF), w01_16),
                                             _mm256_mullo_epi16(_mm256_and_si256(_mm256_srli_epi32(c11, 8), mask00FF), w11_16)));
                        return _mm256_or_si256(rb, _mm256_and_si256(gaSum, maskFF00));
                    };

                    if (doLeadMask)
                    {
                        const __m256i leadMask = _mm256_and_si256(
                            _mm256_cmpgt_epi32(lane07, _mm256_set1_epi32(leadOffset - 1)),
                            _mm256_cmpgt_epi32(_mm256_set1_epi32(firstEnd - x + 1), lane07));
                        emitSpriteAvx8(x, fetchBilinearTex8(), fbRowTbl, fbPageRow, zRowTbl, zPageRow, leadMask, std::true_type{});
                        suVec = _mm256_add_ps(suVec, du8);
                        texUf += static_cast<float>(8 - leadOffset) * du_dx;
                        x = firstEnd + 1;
                    }
                    for (; x + 7 <= drawX1; x += 8, suVec = _mm256_add_ps(suVec, du8), texUf += 8.0f * du_dx)
                    {
                        emitSpriteAvx8(x, fetchBilinearTex8(), fbRowTbl, fbPageRow, zRowTbl, zPageRow, allOnes, std::false_type{});
                    }
                    if (x <= drawX1 && (drawX1 - x + 1) >= 3)
                    {
                        const int rem = drawX1 - x + 1;
                        const __m256i trailMask = _mm256_cmpgt_epi32(_mm256_set1_epi32(rem), lane07);
                        emitSpriteAvx8(x, fetchBilinearTex8(), fbRowTbl, fbPageRow, zRowTbl, zPageRow, trailMask, std::true_type{});
                        x = drawX1 + 1;
                    }
                }
#endif
                for (; x <= drawX1; ++x, texUf += du_dx)
                {
                    const float su = texUf - 0.5f;
                    const int u0 = fastFloor(su);
                    const int fx8 = static_cast<int>((su - static_cast<float>(u0)) * 256.0f);
                    const int ifx8 = 256 - fx8;
                    const int w00 = (ifx8 * ify8) >> 8;
                    const int w10 = (fx8 * ify8) >> 8;
                    const int w01 = (ifx8 * fy8) >> 8;
                    const int w11 = 256 - w00 - w10 - w01;
                    int ru0, ru1;
                    if (simpleRepeat)
                    {
                        ru0 = u0 & maskW;
                        ru1 = (u0 + 1) & maskW;
                    }
                    else
                    {
                        ru0 = wrapTextureCoordinate(u0, texW, wrapU, minU, maxU);
                        ru1 = wrapTextureCoordinate(u0 + 1, texW, wrapU, minU, maxU);
                    }
                    const uint32_t c00 = row0[ru0];
                    const uint32_t c10 = row0[ru1];
                    const uint32_t c01 = row1[ru0];
                    const uint32_t c11 = row1[ru1];
                    const uint32_t rb = (((c00 & 0x00FF00FFu) * w00 + (c10 & 0x00FF00FFu) * w10 +
                                          (c01 & 0x00FF00FFu) * w01 + (c11 & 0x00FF00FFu) * w11) >> 8) & 0x00FF00FFu;
                    const uint32_t ga = ((((c00 >> 8) & 0x00FF00FFu) * w00 + ((c10 >> 8) & 0x00FF00FFu) * w10 +
                                          ((c01 >> 8) & 0x00FF00FFu) * w01 + ((c11 >> 8) & 0x00FF00FFu) * w11)) & 0xFF00FF00u;
                    emitSpriteScalarTexel(x, y, fbRowTbl, fbPageRow, zRowTbl, zPageRow, rb | ga);
                }
            }
            else if (fastDirectCt32)
            {
                const int svRaw = fastFloor(texVf);
                const u32 svWrapped = static_cast<u32>(simpleRepeat ? (svRaw & maskH)
                                                                    : (clampV ? clampInt(svRaw, 0, maskH) : wrapTextureCoordinate(svRaw, texH, wrapV, minV, maxV)));
                const u16 *const srcRowTbl = srcIsZ32 ? GSMem::GetPageTableRowZ32(srcTbp, svWrapped) : GSMem::GetPageTableRowC32(srcTbp, svWrapped);
                const u32 srcPageRow = (srcTbp >> 5u) + (svWrapped >> 5u) * srcTbw;
                const bool isCt32 = (tex.psm == GS_PSM_CT32 || srcIsZ32);
                const u32 numPageCols = (static_cast<u32>(texW) + 63u) >> 6u;
                const u32 *rowPages[16];
                const u32 preCols = std::min<u32>(numPageCols, 16u);
                for (u32 c = 0u; c < preCols; ++c)
                {
                    const u32 pageIdx = (srcPageRow + c) & 511u;
                    rowPages[c] = poolPrewarmed
                                      ? fastPagePool->getPrewarmed32(pageIdx)
                                      : (fastPagePool ? fastPagePool->resolvePage32(vram, pageIdx) : (vram32 + (pageIdx << 11u)));
                }
                auto resolveRowPageCol = [&](u32 col) -> const u32 *
                {
                    if (col < 16u)
                        return rowPages[col];
                    const u32 pageIdx = (srcPageRow + col) & 511u;
                    return poolPrewarmed
                               ? fastPagePool->getPrewarmed32(pageIdx)
                               : (fastPagePool ? fastPagePool->resolvePage32(vram, pageIdx) : (vram32 + (pageIdx << 11u)));
                };
                auto loadSrcWord = [&](u32 suW) -> u32
                {
                    return resolveRowPageCol(suW >> 6u)[srcRowTbl[suW & 63u]];
                };
                float texUf = texUfStart;
                int suCur = startSuFloor;
                int x = drawX0;
#if defined(__AVX2__)
                if (avxSprite32 && (drawX1 - drawX0 + 1) >= 8)
                {
                    for (; x <= drawX1 && (x & 7) != 0; ++x, texUf += du_dx, ++suCur)
                    {
                        const int su = oneToOneStep ? suCur : fastFloor(texUf);
                        const u32 suWrapped = static_cast<u32>(simpleRepeat ? (su & maskW)
                                                                            : (clampU ? clampInt(su, 0, maskW) : wrapTextureCoordinate(su, texW, wrapU, minU, maxU)));
                        uint32_t texel = loadSrcWord(suWrapped);
                        if (!isCt32)
                        {
                            texel &= 0x00FFFFFFu;
                            texel |= (aem && texel == 0u) ? 0u : ta0Shifted;
                        }
                        emitSpriteScalarTexel(x, y, fbRowTbl, fbPageRow, zRowTbl, zPageRow, texel);
                    }
                    const __m256 du8 = _mm256_set1_ps(8.0f * du_dx);
                    __m256 uVec = _mm256_add_ps(_mm256_set1_ps(texUf),
                                                _mm256_mul_ps(_mm256_set_ps(7.0f, 6.0f, 5.0f, 4.0f, 3.0f, 2.0f, 1.0f, 0.0f), _mm256_set1_ps(du_dx)));
                    const __m256i ta0Vec = _mm256_set1_epi32(static_cast<int>(ta0Shifted));
                    for (; x + 7 <= drawX1; x += 8, uVec = _mm256_add_ps(uVec, du8), texUf += 8.0f * du_dx, suCur += 8)
                    {
                        __m256i texel8;
                        if (oneToOneStep)
                        {
                            const int suW = clampU ? clampInt(suCur, 0, maskW) : (suCur & maskW);
                            if ((!clampU || (suCur >= 0 && suCur + 7 <= maskW)) && (texW >= 8))
                            {
                                const u32 col0 = static_cast<u32>(suW & ~7);
                                const __m256i b0 = gsLoadBlock8(resolveRowPageCol(col0 >> 6u) + srcRowTbl[col0 & 63u]);
                                const int phase = suW & 7;
                                if (phase == 0)
                                {
                                    texel8 = b0;
                                }
                                else
                                {
                                    alignas(32) static constexpr int32_t kBlendMask[8][8] = {
                                        {  0,  0,  0,  0,  0,  0,  0,  0 },
                                        { -1,  0,  0,  0,  0,  0,  0,  0 },
                                        { -1, -1,  0,  0,  0,  0,  0,  0 },
                                        { -1, -1, -1,  0,  0,  0,  0,  0 },
                                        { -1, -1, -1, -1,  0,  0,  0,  0 },
                                        { -1, -1, -1, -1, -1,  0,  0,  0 },
                                        { -1, -1, -1, -1, -1, -1,  0,  0 },
                                        { -1, -1, -1, -1, -1, -1, -1,  0 }
                                    };
                                    alignas(32) static constexpr int32_t kRotPerm[8][8] = {
                                        { 0, 1, 2, 3, 4, 5, 6, 7 },
                                        { 1, 2, 3, 4, 5, 6, 7, 0 },
                                        { 2, 3, 4, 5, 6, 7, 0, 1 },
                                        { 3, 4, 5, 6, 7, 0, 1, 2 },
                                        { 4, 5, 6, 7, 0, 1, 2, 3 },
                                        { 5, 6, 7, 0, 1, 2, 3, 4 },
                                        { 6, 7, 0, 1, 2, 3, 4, 5 },
                                        { 7, 0, 1, 2, 3, 4, 5, 6 }
                                    };
                                    const u32 col1 = static_cast<u32>(clampU ? (col0 + 8u) : ((col0 + 8u) & static_cast<u32>(maskW)));
                                    const __m256i b1 = gsLoadBlock8(resolveRowPageCol(col1 >> 6u) + srcRowTbl[col1 & 63u]);
                                    const __m256i bm = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(kBlendMask[phase]));
                                    const __m256i pm = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(kRotPerm[phase]));
                                    texel8 = _mm256_permutevar8x32_epi32(_mm256_blendv_epi8(b0, b1, bm), pm);
                                }
                            }
                            else
                            {
                                alignas(32) uint32_t tmp[8];
                                for (int k = 0; k < 8; ++k)
                                {
                                    const int sk = suCur + k;
                                    const u32 sw = static_cast<u32>(clampU ? clampInt(sk, 0, maskW) : (sk & maskW));
                                    tmp[k] = loadSrcWord(sw);
                                }
                                texel8 = _mm256_load_si256(reinterpret_cast<const __m256i *>(tmp));
                            }
                        }
                        else
                        {
                            alignas(32) int uArr[8];
                            _mm256_store_si256(reinterpret_cast<__m256i *>(uArr), _mm256_cvttps_epi32(_mm256_floor_ps(uVec)));
                            alignas(32) uint32_t tmp[8];
                            for (int k = 0; k < 8; ++k)
                            {
                                const u32 sw = static_cast<u32>(clampU ? clampInt(uArr[k], 0, maskW) : (uArr[k] & maskW));
                                tmp[k] = loadSrcWord(sw);
                            }
                            texel8 = _mm256_load_si256(reinterpret_cast<const __m256i *>(tmp));
                        }
                        if (!isCt32)
                        {
                            texel8 = _mm256_and_si256(texel8, rgbMask);
                            if (aem)
                            {
                                const __m256i nz = _mm256_xor_si256(_mm256_cmpeq_epi32(texel8, zeroI), allOnes);
                                texel8 = _mm256_or_si256(texel8, _mm256_and_si256(ta0Vec, nz));
                            }
                            else
                            {
                                texel8 = _mm256_or_si256(texel8, ta0Vec);
                            }
                        }
                        emitSpriteAvx8(x, texel8, fbRowTbl, fbPageRow, zRowTbl, zPageRow, allOnes, std::false_type{});
                    }
                }
#endif
                for (; x <= drawX1; ++x, texUf += du_dx, ++suCur)
                {
                    const int su = oneToOneStep ? suCur : fastFloor(texUf);
                    const u32 suWrapped = static_cast<u32>(simpleRepeat ? (su & maskW)
                                                                        : (clampU ? clampInt(su, 0, maskW) : wrapTextureCoordinate(su, texW, wrapU, minU, maxU)));
                    uint32_t texel = loadSrcWord(suWrapped);
                    if (!isCt32)
                    {
                        texel &= 0x00FFFFFFu;
                        texel |= (aem && texel == 0u) ? 0u : ta0Shifted;
                    }
                    emitSpriteScalarTexel(x, y, fbRowTbl, fbPageRow, zRowTbl, zPageRow, texel);
                }
            }
            else if (fastDirectCt16)
            {
                const int svRaw = fastFloor(texVf);
                const u32 svWrapped = static_cast<u32>(simpleRepeat ? (svRaw & maskH) : wrapTextureCoordinate(svRaw, texH, wrapV, minV, maxV));
                const bool usePageCache16 = (tex.tbp0 != fbp);
                float texUf = texUfStart;
                for (int x = drawX0; x <= drawX1; ++x, texUf += du_dx)
                {
                    const int su = fastFloor(texUf);
                    const u32 suWrapped = static_cast<u32>(simpleRepeat ? (su & maskW) : wrapTextureCoordinate(su, texW, wrapU, minU, maxU));
                    const u16 raw16 = static_cast<u16>(
                        usePageCache16 ? GSMem::ReadTexture(m_texturePageCache, vram, tex.psm, srcTbp, srcTbw, suWrapped, svWrapped)
                                       : GSMem::ReadTextureDirect(vram, tex.psm, srcTbp, srcTbw, suWrapped, svWrapped));
                    const uint32_t rgb = Rgba5551ToRgba8888(raw16) & 0x00FFFFFFu;
                    const uint32_t a = (raw16 & 0x8000u) ? ta1Shifted : ((aem && (raw16 & 0x7FFFu) == 0u) ? 0u : ta0Shifted);
                    const uint32_t texel = rgb | a;
                    if (fastSprite32)
                    {
                        emitFastSprite32Texel(x, fbRowTbl, fbPageRow, zRowTbl, zPageRow, texel);
                    }
                    else
                    {
                        const uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                        const uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                        const uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                        const uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);
                        const TextureCombineResult color = combineTexture(tex, baseR, baseG, baseB, baseA, tr, tg, tb, ta);
                        emitPixel(x, y, fbRowTbl, fbPageRow, zRowTbl, zPageRow, color.r, color.g, color.b, color.a);
                    }
                }
            }
            else if (fastFb32 && linearFilter && (tex.psm == GS_PSM_CT32 || tex.psm == GS_PSM_CT24) &&
                     (tex.tbp0 == fbp) && (srcTbp & 31u) == 0u && texW > 0 && texH > 0)
            {
                const float sv = texVf - 0.5f;
                const int v0i = fastFloor(sv);
                const int fy8 = static_cast<int>((sv - static_cast<float>(v0i)) * 256.0f);
                const int ify8 = 256 - fy8;
                const int rv0 = simpleRepeat ? (v0i & maskH)
                                             : (clampV ? clampInt(v0i, 0, maskH) : wrapTextureCoordinate(v0i, texH, wrapV, minV, maxV));
                const int rv1 = simpleRepeat ? ((v0i + 1) & maskH)
                                             : (clampV ? clampInt(v0i + 1, 0, maskH) : wrapTextureCoordinate(v0i + 1, texH, wrapV, minV, maxV));
                const u16 *const row0Tbl = GSMem::GetPageTableRowC32(srcTbp, static_cast<u32>(rv0));
                const u32 srcPageRow0 = (srcTbp >> 5u) + (static_cast<u32>(rv0) >> 5u) * srcTbw;
                const u16 *const row1Tbl = GSMem::GetPageTableRowC32(srcTbp, static_cast<u32>(rv1));
                const u32 srcPageRow1 = (srcTbp >> 5u) + (static_cast<u32>(rv1) >> 5u) * srcTbw;
                const bool isCt32 = (tex.psm == GS_PSM_CT32);
                auto fixSrcTexel = [&](uint32_t raw) -> uint32_t
                {
                    if (isCt32)
                        return raw;
                    const uint32_t rgb = raw & 0x00FFFFFFu;
                    return rgb | ((aem && rgb == 0u) ? 0u : ta0Shifted);
                };
                float texUf = texUfStart;
                int x = drawX0;
#if defined(__AVX2__)
                if (avxSprite32 && (drawX1 - drawX0 + 1) >= 4)
                {
                    const int leadOffset = x & 7;
                    const int firstEnd = std::min(drawX1, (x | 7));
                    const int leadCount = firstEnd - x + 1;
                    const bool doLeadMask = (leadOffset != 0) && (leadCount >= 3);
                    if (leadOffset != 0 && !doLeadMask)
                    {
                        while (x <= firstEnd)
                        {
                            const float su = texUf - 0.5f;
                            const int u0 = fastFloor(su);
                            const int fx8 = static_cast<int>((su - static_cast<float>(u0)) * 256.0f);
                            const int ifx8 = 256 - fx8;
                            const int w00 = (ifx8 * ify8) >> 8;
                            const int w10 = (fx8 * ify8) >> 8;
                            const int w01 = (ifx8 * fy8) >> 8;
                            const int w11 = 256 - w00 - w10 - w01;
                            const u32 ru0 = static_cast<u32>(clampU ? clampInt(u0, 0, maskW) : (u0 & maskW));
                            const u32 ru1 = static_cast<u32>(clampU ? clampInt(u0 + 1, 0, maskW) : ((u0 + 1) & maskW));
                            const uint32_t c00 = fixSrcTexel(vram32[(((srcPageRow0 + (ru0 >> 6u)) << 11u) + row0Tbl[ru0 & 63u]) & 0xFFFFFu]);
                            const uint32_t c10 = fixSrcTexel(vram32[(((srcPageRow0 + (ru1 >> 6u)) << 11u) + row0Tbl[ru1 & 63u]) & 0xFFFFFu]);
                            const uint32_t c01 = fixSrcTexel(vram32[(((srcPageRow1 + (ru0 >> 6u)) << 11u) + row1Tbl[ru0 & 63u]) & 0xFFFFFu]);
                            const uint32_t c11 = fixSrcTexel(vram32[(((srcPageRow1 + (ru1 >> 6u)) << 11u) + row1Tbl[ru1 & 63u]) & 0xFFFFFu]);
                            const uint32_t rb = (((c00 & 0x00FF00FFu) * w00 + (c10 & 0x00FF00FFu) * w10 +
                                                  (c01 & 0x00FF00FFu) * w01 + (c11 & 0x00FF00FFu) * w11) >> 8) & 0x00FF00FFu;
                            const uint32_t ga = ((((c00 >> 8) & 0x00FF00FFu) * w00 + ((c10 >> 8) & 0x00FF00FFu) * w10 +
                                                  ((c01 >> 8) & 0x00FF00FFu) * w01 + ((c11 >> 8) & 0x00FF00FFu) * w11)) & 0xFF00FF00u;
                            emitSpriteScalarTexel(x, y, fbRowTbl, fbPageRow, zRowTbl, zPageRow, rb | ga);
                            ++x; texUf += du_dx;
                        }
                    }
                    else if (doLeadMask)
                    {
                        x &= ~7;
                    }

                    const __m256 du8 = _mm256_set1_ps(8.0f * du_dx);
                    const __m256 laneDelta = _mm256_sub_ps(
                        _mm256_set_ps(7.0f, 6.0f, 5.0f, 4.0f, 3.0f, 2.0f, 1.0f, 0.0f),
                        _mm256_set1_ps(static_cast<float>(doLeadMask ? leadOffset : 0)));
                    __m256 suVec = _mm256_sub_ps(
                        _mm256_add_ps(_mm256_set1_ps(texUf),
                                      _mm256_mul_ps(laneDelta, _mm256_set1_ps(du_dx))),
                        _mm256_set1_ps(0.5f));
                    const __m256i wMaskVec = _mm256_set1_epi32(maskW);
                    const __m256i i256 = _mm256_set1_epi32(256);
                    const __m256i fy8Vec = _mm256_set1_epi32(fy8);
                    const __m256i ify8Vec = _mm256_set1_epi32(ify8);
                    const __m256 f256 = _mm256_set1_ps(256.0f);
                    const __m256i mask00FF = _mm256_set1_epi32(0x00FF00FF);
                    const __m256i maskFF00 = _mm256_set1_epi32(static_cast<int>(0xFF00FF00u));

                    const bool step1Fast = isCt32 && (du_dx == 1.0f) && (texW >= 16) && ((texW & (texW - 1)) == 0);
                    auto fetchBilinearVram32_8 = [&]() -> __m256i
                    {
                        if (step1Fast)
                        {
                            const float suStart = texUf - 0.5f;
                            const int u0Start = fastFloor(suStart);
                            const int su0Wrap = clampU ? u0Start : (u0Start & maskW);
                            if (su0Wrap >= 0 && (su0Wrap + 8) <= maskW)
                            {
                                alignas(32) static constexpr int32_t kFbBlendMask[8][8] = {
                                    {  0,  0,  0,  0,  0,  0,  0,  0 },
                                    { -1,  0,  0,  0,  0,  0,  0,  0 },
                                    { -1, -1,  0,  0,  0,  0,  0,  0 },
                                    { -1, -1, -1,  0,  0,  0,  0,  0 },
                                    { -1, -1, -1, -1,  0,  0,  0,  0 },
                                    { -1, -1, -1, -1, -1,  0,  0,  0 },
                                    { -1, -1, -1, -1, -1, -1,  0,  0 },
                                    { -1, -1, -1, -1, -1, -1, -1,  0 }
                                };
                                alignas(32) static constexpr int32_t kFbRotPerm[8][8] = {
                                    { 0, 1, 2, 3, 4, 5, 6, 7 },
                                    { 1, 2, 3, 4, 5, 6, 7, 0 },
                                    { 2, 3, 4, 5, 6, 7, 0, 1 },
                                    { 3, 4, 5, 6, 7, 0, 1, 2 },
                                    { 4, 5, 6, 7, 0, 1, 2, 3 },
                                    { 5, 6, 7, 0, 1, 2, 3, 4 },
                                    { 6, 7, 0, 1, 2, 3, 4, 5 },
                                    { 7, 0, 1, 2, 3, 4, 5, 6 }
                                };
                                const u32 col0 = static_cast<u32>(su0Wrap) & ~7u;
                                const u32 col1 = col0 + 8u;
                                const int phase = static_cast<int>(static_cast<u32>(su0Wrap) & 7u);
                                const __m256i b00 = gsLoadBlock8(vram32 + ((((srcPageRow0 + (col0 >> 6u)) << 11u) + row0Tbl[col0 & 63u]) & 0xFFFFFu));
                                const __m256i b01 = gsLoadBlock8(vram32 + ((((srcPageRow0 + (col1 >> 6u)) << 11u) + row0Tbl[col1 & 63u]) & 0xFFFFFu));
                                const __m256i b10 = gsLoadBlock8(vram32 + ((((srcPageRow1 + (col0 >> 6u)) << 11u) + row1Tbl[col0 & 63u]) & 0xFFFFFu));
                                const __m256i b11 = gsLoadBlock8(vram32 + ((((srcPageRow1 + (col1 >> 6u)) << 11u) + row1Tbl[col1 & 63u]) & 0xFFFFFu));

                                __m256i c00, c01, c10, c11;
                                if (phase == 0)
                                {
                                    c00 = b00;
                                    c01 = b10;
                                }
                                else
                                {
                                    const __m256i bm0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(kFbBlendMask[phase]));
                                    const __m256i pm0 = _mm256_load_si256(reinterpret_cast<const __m256i *>(kFbRotPerm[phase]));
                                    c00 = _mm256_permutevar8x32_epi32(_mm256_blendv_epi8(b00, b01, bm0), pm0);
                                    c01 = _mm256_permutevar8x32_epi32(_mm256_blendv_epi8(b10, b11, bm0), pm0);
                                }
                                if (phase == 7)
                                {
                                    c10 = b01;
                                    c11 = b11;
                                }
                                else
                                {
                                    const __m256i bm1 = _mm256_load_si256(reinterpret_cast<const __m256i *>(kFbBlendMask[phase + 1]));
                                    const __m256i pm1 = _mm256_load_si256(reinterpret_cast<const __m256i *>(kFbRotPerm[phase + 1]));
                                    c10 = _mm256_permutevar8x32_epi32(_mm256_blendv_epi8(b00, b01, bm1), pm1);
                                    c11 = _mm256_permutevar8x32_epi32(_mm256_blendv_epi8(b10, b11, bm1), pm1);
                                }

                                const int fx8 = static_cast<int>((suStart - static_cast<float>(u0Start)) * 256.0f);
                                const int ifx8 = 256 - fx8;
                                const int w00s = (ifx8 * ify8) >> 8;
                                const int w10s = (fx8 * ify8) >> 8;
                                const int w01s = (ifx8 * fy8) >> 8;
                                const int w11s = 256 - w00s - w10s - w01s;
                                const __m256i w00_16 = _mm256_set1_epi16(static_cast<int16_t>(w00s));
                                const __m256i w10_16 = _mm256_set1_epi16(static_cast<int16_t>(w10s));
                                const __m256i w01_16 = _mm256_set1_epi16(static_cast<int16_t>(w01s));
                                const __m256i w11_16 = _mm256_set1_epi16(static_cast<int16_t>(w11s));
                                const __m256i rbSum = _mm256_add_epi16(
                                    _mm256_add_epi16(_mm256_mullo_epi16(_mm256_and_si256(c00, mask00FF), w00_16),
                                                     _mm256_mullo_epi16(_mm256_and_si256(c10, mask00FF), w10_16)),
                                    _mm256_add_epi16(_mm256_mullo_epi16(_mm256_and_si256(c01, mask00FF), w01_16),
                                                     _mm256_mullo_epi16(_mm256_and_si256(c11, mask00FF), w11_16)));
                                const __m256i rb = _mm256_and_si256(_mm256_srli_epi16(rbSum, 8), mask00FF);
                                const __m256i gaSum = _mm256_add_epi16(
                                    _mm256_add_epi16(_mm256_mullo_epi16(_mm256_and_si256(_mm256_srli_epi32(c00, 8), mask00FF), w00_16),
                                                     _mm256_mullo_epi16(_mm256_and_si256(_mm256_srli_epi32(c10, 8), mask00FF), w10_16)),
                                    _mm256_add_epi16(_mm256_mullo_epi16(_mm256_and_si256(_mm256_srli_epi32(c01, 8), mask00FF), w01_16),
                                                     _mm256_mullo_epi16(_mm256_and_si256(_mm256_srli_epi32(c11, 8), mask00FF), w11_16)));
                                return _mm256_or_si256(rb, _mm256_and_si256(gaSum, maskFF00));
                            }
                        }
                        const __m256 fu0 = _mm256_floor_ps(suVec);
                        const __m256i u0 = _mm256_cvttps_epi32(fu0);
                        const __m256i fx8 = _mm256_cvttps_epi32(_mm256_mul_ps(_mm256_sub_ps(suVec, fu0), f256));
                        const __m256i ifx8 = _mm256_sub_epi32(i256, fx8);
                        const __m256i w00 = _mm256_srai_epi32(_mm256_mullo_epi32(ifx8, ify8Vec), 8);
                        const __m256i w10 = _mm256_srai_epi32(_mm256_mullo_epi32(fx8, ify8Vec), 8);
                        const __m256i w01 = _mm256_srai_epi32(_mm256_mullo_epi32(ifx8, fy8Vec), 8);
                        const __m256i w11 = _mm256_sub_epi32(_mm256_sub_epi32(_mm256_sub_epi32(i256, w00), w10), w01);
                        const __m256i u1 = _mm256_add_epi32(u0, onesI);
                        const __m256i ru0 = clampU ? _mm256_max_epi32(zeroI, _mm256_min_epi32(u0, wMaskVec)) : _mm256_and_si256(u0, wMaskVec);
                        const __m256i ru1 = clampU ? _mm256_max_epi32(zeroI, _mm256_min_epi32(u1, wMaskVec)) : _mm256_and_si256(u1, wMaskVec);
                        alignas(32) int ru0Arr[8], ru1Arr[8];
                        _mm256_store_si256(reinterpret_cast<__m256i *>(ru0Arr), ru0);
                        _mm256_store_si256(reinterpret_cast<__m256i *>(ru1Arr), ru1);
                        alignas(32) uint32_t c00a[8], c10a[8], c01a[8], c11a[8];
                        for (int k = 0; k < 8; ++k)
                        {
                            const u32 p0 = static_cast<u32>(ru0Arr[k]);
                            const u32 p1 = static_cast<u32>(ru1Arr[k]);
                            const u32 page0a = (srcPageRow0 + (p0 >> 6u)) << 11u;
                            const u32 page0b = (srcPageRow0 + (p1 >> 6u)) << 11u;
                            const u32 page1a = (srcPageRow1 + (p0 >> 6u)) << 11u;
                            const u32 page1b = (srcPageRow1 + (p1 >> 6u)) << 11u;
                            const u32 col0a = row0Tbl[p0 & 63u];
                            const u32 col0b = row0Tbl[p1 & 63u];
                            const u32 col1a = row1Tbl[p0 & 63u];
                            const u32 col1b = row1Tbl[p1 & 63u];
                            if (isCt32)
                            {
                                c00a[k] = vram32[(page0a + col0a) & 0xFFFFFu];
                                c10a[k] = vram32[(page0b + col0b) & 0xFFFFFu];
                                c01a[k] = vram32[(page1a + col1a) & 0xFFFFFu];
                                c11a[k] = vram32[(page1b + col1b) & 0xFFFFFu];
                            }
                            else
                            {
                                c00a[k] = fixSrcTexel(vram32[(page0a + col0a) & 0xFFFFFu]);
                                c10a[k] = fixSrcTexel(vram32[(page0b + col0b) & 0xFFFFFu]);
                                c01a[k] = fixSrcTexel(vram32[(page1a + col1a) & 0xFFFFFu]);
                                c11a[k] = fixSrcTexel(vram32[(page1b + col1b) & 0xFFFFFu]);
                            }
                        }
                        const __m256i c00 = _mm256_load_si256(reinterpret_cast<const __m256i *>(c00a));
                        const __m256i c10 = _mm256_load_si256(reinterpret_cast<const __m256i *>(c10a));
                        const __m256i c01 = _mm256_load_si256(reinterpret_cast<const __m256i *>(c01a));
                        const __m256i c11 = _mm256_load_si256(reinterpret_cast<const __m256i *>(c11a));
                        const __m256i w00_16 = _mm256_or_si256(w00, _mm256_slli_epi32(w00, 16));
                        const __m256i w10_16 = _mm256_or_si256(w10, _mm256_slli_epi32(w10, 16));
                        const __m256i w01_16 = _mm256_or_si256(w01, _mm256_slli_epi32(w01, 16));
                        const __m256i w11_16 = _mm256_or_si256(w11, _mm256_slli_epi32(w11, 16));
                        const __m256i rbSum = _mm256_add_epi16(
                            _mm256_add_epi16(_mm256_mullo_epi16(_mm256_and_si256(c00, mask00FF), w00_16),
                                             _mm256_mullo_epi16(_mm256_and_si256(c10, mask00FF), w10_16)),
                            _mm256_add_epi16(_mm256_mullo_epi16(_mm256_and_si256(c01, mask00FF), w01_16),
                                             _mm256_mullo_epi16(_mm256_and_si256(c11, mask00FF), w11_16)));
                        const __m256i rb = _mm256_and_si256(_mm256_srli_epi16(rbSum, 8), mask00FF);
                        const __m256i gaSum = _mm256_add_epi16(
                            _mm256_add_epi16(_mm256_mullo_epi16(_mm256_and_si256(_mm256_srli_epi32(c00, 8), mask00FF), w00_16),
                                             _mm256_mullo_epi16(_mm256_and_si256(_mm256_srli_epi32(c10, 8), mask00FF), w10_16)),
                            _mm256_add_epi16(_mm256_mullo_epi16(_mm256_and_si256(_mm256_srli_epi32(c01, 8), mask00FF), w01_16),
                                             _mm256_mullo_epi16(_mm256_and_si256(_mm256_srli_epi32(c11, 8), mask00FF), w11_16)));
                        return _mm256_or_si256(rb, _mm256_and_si256(gaSum, maskFF00));
                    };

                    if (doLeadMask)
                    {
                        const __m256i leadMask = _mm256_and_si256(
                            _mm256_cmpgt_epi32(lane07, _mm256_set1_epi32(leadOffset - 1)),
                            _mm256_cmpgt_epi32(_mm256_set1_epi32(firstEnd - x + 1), lane07));
                        emitSpriteAvx8(x, fetchBilinearVram32_8(), fbRowTbl, fbPageRow, zRowTbl, zPageRow, leadMask, std::true_type{});
                        suVec = _mm256_add_ps(suVec, du8);
                        texUf += static_cast<float>(8 - leadOffset) * du_dx;
                        x = firstEnd + 1;
                    }
                    for (; x + 7 <= drawX1; x += 8, suVec = _mm256_add_ps(suVec, du8), texUf += 8.0f * du_dx)
                    {
                        emitSpriteAvx8(x, fetchBilinearVram32_8(), fbRowTbl, fbPageRow, zRowTbl, zPageRow, allOnes, std::false_type{});
                    }
                    if (x <= drawX1 && (drawX1 - x + 1) >= 3)
                    {
                        const int rem = drawX1 - x + 1;
                        const __m256i trailMask = _mm256_cmpgt_epi32(_mm256_set1_epi32(rem), lane07);
                        emitSpriteAvx8(x, fetchBilinearVram32_8(), fbRowTbl, fbPageRow, zRowTbl, zPageRow, trailMask, std::true_type{});
                        x = drawX1 + 1;
                    }
                }
#endif
                for (; x <= drawX1; ++x, texUf += du_dx)
                {
                    const float su = texUf - 0.5f;
                    const int u0 = fastFloor(su);
                    const int fx8 = static_cast<int>((su - static_cast<float>(u0)) * 256.0f);
                    const int ifx8 = 256 - fx8;
                    const int w00 = (ifx8 * ify8) >> 8;
                    const int w10 = (fx8 * ify8) >> 8;
                    const int w01 = (ifx8 * fy8) >> 8;
                    const int w11 = 256 - w00 - w10 - w01;
                    const u32 ru0 = static_cast<u32>(simpleRepeat ? (u0 & maskW)
                                                                   : (clampU ? clampInt(u0, 0, maskW) : wrapTextureCoordinate(u0, texW, wrapU, minU, maxU)));
                    const u32 ru1 = static_cast<u32>(simpleRepeat ? ((u0 + 1) & maskW)
                                                                   : (clampU ? clampInt(u0 + 1, 0, maskW) : wrapTextureCoordinate(u0 + 1, texW, wrapU, minU, maxU)));
                    const uint32_t c00 = fixSrcTexel(vram32[(((srcPageRow0 + (ru0 >> 6u)) << 11u) + row0Tbl[ru0 & 63u]) & 0xFFFFFu]);
                    const uint32_t c10 = fixSrcTexel(vram32[(((srcPageRow0 + (ru1 >> 6u)) << 11u) + row0Tbl[ru1 & 63u]) & 0xFFFFFu]);
                    const uint32_t c01 = fixSrcTexel(vram32[(((srcPageRow1 + (ru0 >> 6u)) << 11u) + row1Tbl[ru0 & 63u]) & 0xFFFFFu]);
                    const uint32_t c11 = fixSrcTexel(vram32[(((srcPageRow1 + (ru1 >> 6u)) << 11u) + row1Tbl[ru1 & 63u]) & 0xFFFFFu]);
                    const uint32_t rb = (((c00 & 0x00FF00FFu) * w00 + (c10 & 0x00FF00FFu) * w10 +
                                          (c01 & 0x00FF00FFu) * w01 + (c11 & 0x00FF00FFu) * w11) >> 8) & 0x00FF00FFu;
                    const uint32_t ga = ((((c00 >> 8) & 0x00FF00FFu) * w00 + ((c10 >> 8) & 0x00FF00FFu) * w10 +
                                          ((c01 >> 8) & 0x00FF00FFu) * w01 + ((c11 >> 8) & 0x00FF00FFu) * w11)) & 0xFF00FF00u;
                    emitSpriteScalarTexel(x, y, fbRowTbl, fbPageRow, zRowTbl, zPageRow, rb | ga);
                }
            }
            else
            {
                float texUf = texUfStart;
                for (int x = drawX0; x <= drawX1; ++x, texUf += du_dx)
                {
                    uint32_t texel = 0xFFFF00FFu;
                    if (state.prim.fst)
                    {
                        const int fixedU = static_cast<int>((texUf * 16.0f) + 0.5f);
                        const int fixedV = static_cast<int>((texVf * 16.0f) + 0.5f);
                        const uint16_t sampleU = static_cast<uint16_t>(clampInt(fixedU, 0, 0xFFFF));
                        const uint16_t sampleV = static_cast<uint16_t>(clampInt(fixedV, 0, 0xFFFF));
                        texel = SampleTexture(state, 0.0f, 0.0f, 1.0f, sampleU, sampleV);
                    }
                    else
                    {
                        texel = SampleTexture(state, texUf / static_cast<float>(texW), texVf / static_cast<float>(texH), 1.0f, 0u, 0u);
                    }

                    const uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                    const uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                    const uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                    const uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);
                    const TextureCombineResult color = combineTexture(tex, baseR, baseG, baseB, baseA, tr, tg, tb, ta);
                    emitPixel(x, y, fbRowTbl, fbPageRow, zRowTbl, zPageRow, color.r, color.g, color.b, color.a);
                }
            }
        }
        };
        if (canParallel)
            getGsRowPool().parallelForRows(drawY0, drawY1, drawTexRows);
        else
            drawTexRows(drawY0, drawY1);
    }
    else
    {
        const uint8_t ntR = fge ? static_cast<uint8_t>(((fogVal * baseR) >> 8) + ((invFog * state.fogR) >> 8)) : baseR;
        const uint8_t ntG = fge ? static_cast<uint8_t>(((fogVal * baseG) >> 8) + ((invFog * state.fogG) >> 8)) : baseG;
        const uint8_t ntB = fge ? static_cast<uint8_t>(((fogVal * baseB) >> 8) + ((invFog * state.fogB) >> 8)) : baseB;
        const PixelWriteMask ntMask = alphaSimplePass
                                          ? PixelWriteMask{true, true, true}
                                          : classifyAlphaTest(testReg, baseA, static_cast<uint8_t>(fpsm));
        if (!ntMask.writesAnything())
            return;

        const bool ntFast32 = fastFb32 && !date && !pabe && fbmsk == 0u && ztestMethod < 2u &&
                              ntMask.writeRgb && ntMask.writeAlpha && (!zWriteEnabled || fastZ32);
        const bool ntStdBlend = ntFast32 && abe && (asel == 0u && bsel == 1u && dsel == 1u) && (csel != 1u);
        const uint8_t ntOutA = (ntMask.writeAlpha && fbaBit) ? static_cast<uint8_t>(baseA | 0x80u) : baseA;
        const u32 ntConstPix = pack32(ntR, ntG, ntB, ntOutA);
        const u32 ntOutAShift = static_cast<u32>(ntOutA) << 24u;
        const int ntCAlpha = (csel == 0u) ? static_cast<int>(baseA) : static_cast<int>(alphaFix);
        const u32 ntEffFbmsk = fbmsk | (ntMask.writeRgb ? 0u : 0x00FFFFFFu) | (ntMask.writeAlpha ? 0u : 0xFF000000u);
        const bool ntAvxGeneral32 = fastFb32 && !date && !pabe && ntMask.writesAnything() && (!zWriteEnabled || fastZ32);

        const bool canParallel = (spriteRows >= 32) && (spriteArea >= 16384);
        auto drawNtRows = [&](int yStart, int yEnd)
        {
#if defined(__AVX2__)
        const __m256i srVec = _mm256_set1_epi32(ntR);
        const __m256i sgVec = _mm256_set1_epi32(ntG);
        const __m256i sbVec = _mm256_set1_epi32(ntB);
        const __m256i saVec = _mm256_set1_epi32(ntOutA);
        const __m256i ntConstPixVec = _mm256_set1_epi32(static_cast<int>(ntConstPix));
        const __m256i cAlphaVec = _mm256_set1_epi32(ntCAlpha);
        const __m256i outAVec = _mm256_set1_epi32(static_cast<int>(ntOutAShift));
        const __m256i maskFF = _mm256_set1_epi32(0xFF);
        const __m256i rgbMask = _mm256_set1_epi32(0x00FFFFFF);
        const __m256i maskTopByte = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
        const __m256i allOnes = _mm256_set1_epi32(-1);
        const __m256i zeroI = _mm256_setzero_si256();
        const __m256i lane07 = _mm256_set_epi32(7, 6, 5, 4, 3, 2, 1, 0);
        const __m256i z1Vec = _mm256_set1_epi32(static_cast<int>(fastZ24 ? (z1 & 0x00FFFFFFu) : z1));
        const __m256i zSignFlip = _mm256_set1_epi32(INT32_MIN);
        const __m256i z1KeyVec = _mm256_xor_si256(z1Vec, zSignFlip);
        const __m256i ntFbmskVec = _mm256_set1_epi32(static_cast<int>(ntEffFbmsk));
        const __m256i fbaMaskVec = _mm256_set1_epi32(static_cast<int>(0x80000000u));
        const bool ntStdBlendMode = (asel == 0u && bsel == 1u && dsel == 1u);
        const bool ntZWrite = zWriteEnabled && ntMask.writeDepth;
#endif
        for (int y = yStart; y <= yEnd; ++y)
        {
            const u16 *const fbRowTbl = fastFb32
                ? (fbIsZ32 ? GSMem::GetPageTableRowZ32(fbp, static_cast<u32>(y)) : GSMem::GetPageTableRowC32(fbp, static_cast<u32>(y)))
                : nullptr;
            const u32 fbPageRow = (fbp >> 5) + (static_cast<u32>(y) >> 5) * fbw;
            const u16 *const zRowTbl = fastZ32 ? GSMem::GetPageTableRowZ32(zbp, static_cast<u32>(y)) : nullptr;
            const u32 zPageRow = (zbp >> 5) + (static_cast<u32>(y) >> 5) * fbw;
            if (ntFast32 && !abe)
            {
                int x = drawX0;
#if defined(__AVX2__)
                if ((drawX1 - drawX0 + 1) >= 8 && !(zWriteEnabled && ntMask.writeDepth))
                {
                    for (; x <= drawX1 && (x & 7) != 0; ++x)
                    {
                        const u32 fbWordIdx = (((fbPageRow + (static_cast<u32>(x) >> 6u)) << 11u) + fbRowTbl[x & 63]) & 0xFFFFFu;
                        vram32[fbWordIdx] = ntConstPix;
                    }
                    for (; x + 7 <= drawX1; x += 8)
                    {
                        const u32 fbBaseIdx = (((fbPageRow + (static_cast<u32>(x) >> 6u)) << 11u) + fbRowTbl[x & 63]) & 0xFFFFFu;
                        gsStoreBlock8(vram32 + fbBaseIdx, ntConstPixVec);
                    }
                }
#endif
                for (; x <= drawX1; ++x)
                {
                    const u32 fbWordIdx = (((fbPageRow + (static_cast<u32>(x) >> 6u)) << 11u) + fbRowTbl[x & 63]) & 0xFFFFFu;
                    vram32[fbWordIdx] = ntConstPix;
                    if (zWriteEnabled && ntMask.writeDepth)
                    {
                        const u32 zWordIdx = (((zPageRow + (static_cast<u32>(x) >> 6u)) << 11u) + zRowTbl[x & 63]) & 0xFFFFFu;
                        vram32[zWordIdx] = fastZ24 ? ((vram32[zWordIdx] & 0xFF000000u) | (z1 & 0x00FFFFFFu)) : z1;
                    }
                }
            }
            else if (ntStdBlend)
            {
                int x = drawX0;
#if defined(__AVX2__)
                if ((drawX1 - drawX0 + 1) >= 8 && !(zWriteEnabled && ntMask.writeDepth))
                {
                    for (; x <= drawX1 && (x & 7) != 0; ++x)
                    {
                        const u32 fbWordIdx = (((fbPageRow + (static_cast<u32>(x) >> 6u)) << 11u) + fbRowTbl[x & 63]) & 0xFFFFFu;
                        const u32 fbrgba = vram32[fbWordIdx];
                        const int dr = static_cast<int>(fbrgba & 0xFFu);
                        const int dg = static_cast<int>((fbrgba >> 8u) & 0xFFu);
                        const int db = static_cast<int>((fbrgba >> 16u) & 0xFFu);
                        const uint32_t outR = clampU8((((static_cast<int>(ntR) - dr) * ntCAlpha) >> 7) + dr);
                        const uint32_t outG = clampU8((((static_cast<int>(ntG) - dg) * ntCAlpha) >> 7) + dg);
                        const uint32_t outB = clampU8((((static_cast<int>(ntB) - db) * ntCAlpha) >> 7) + db);
                        vram32[fbWordIdx] = outR | (outG << 8u) | (outB << 16u) | ntOutAShift;
                    }
                    for (; x + 7 <= drawX1; x += 8)
                    {
                        const u32 fbBaseIdx = (((fbPageRow + (static_cast<u32>(x) >> 6u)) << 11u) + fbRowTbl[x & 63]) & 0xFFFFFu;
                        const __m256i oldFb = gsLoadBlock8(vram32 + fbBaseIdx);
                        const __m256i dr = _mm256_and_si256(oldFb, maskFF);
                        const __m256i dg = _mm256_and_si256(_mm256_srli_epi32(oldFb, 8), maskFF);
                        const __m256i db = _mm256_and_si256(_mm256_srli_epi32(oldFb, 16), maskFF);
                        const __m256i orVec = gsAvx2ClampU8(_mm256_add_epi32(_mm256_srai_epi32(_mm256_mullo_epi32(_mm256_sub_epi32(srVec, dr), cAlphaVec), 7), dr));
                        const __m256i ogVec = gsAvx2ClampU8(_mm256_add_epi32(_mm256_srai_epi32(_mm256_mullo_epi32(_mm256_sub_epi32(sgVec, dg), cAlphaVec), 7), dg));
                        const __m256i obVec = gsAvx2ClampU8(_mm256_add_epi32(_mm256_srai_epi32(_mm256_mullo_epi32(_mm256_sub_epi32(sbVec, db), cAlphaVec), 7), db));
                        const __m256i pix8 = _mm256_or_si256(
                            _mm256_or_si256(orVec, _mm256_slli_epi32(ogVec, 8)),
                            _mm256_or_si256(_mm256_slli_epi32(obVec, 16), outAVec));
                        gsStoreBlock8(vram32 + fbBaseIdx, pix8);
                    }
                }
#endif
                for (; x <= drawX1; ++x)
                {
                    const u32 fbWordIdx = (((fbPageRow + (static_cast<u32>(x) >> 6u)) << 11u) + fbRowTbl[x & 63]) & 0xFFFFFu;
                    const u32 fbrgba = vram32[fbWordIdx];
                    const int dr = static_cast<int>(fbrgba & 0xFFu);
                    const int dg = static_cast<int>((fbrgba >> 8u) & 0xFFu);
                    const int db = static_cast<int>((fbrgba >> 16u) & 0xFFu);
                    const uint32_t outR = clampU8((((static_cast<int>(ntR) - dr) * ntCAlpha) >> 7) + dr);
                    const uint32_t outG = clampU8((((static_cast<int>(ntG) - dg) * ntCAlpha) >> 7) + dg);
                    const uint32_t outB = clampU8((((static_cast<int>(ntB) - db) * ntCAlpha) >> 7) + db);
                    vram32[fbWordIdx] = outR | (outG << 8u) | (outB << 16u) | ntOutAShift;
                    if (zWriteEnabled && ntMask.writeDepth)
                    {
                        const u32 zWordIdx = (((zPageRow + (static_cast<u32>(x) >> 6u)) << 11u) + zRowTbl[x & 63]) & 0xFFFFFu;
                        vram32[zWordIdx] = fastZ24 ? ((vram32[zWordIdx] & 0xFF000000u) | (z1 & 0x00FFFFFFu)) : z1;
                    }
                }
            }
            else if (ntAvxGeneral32)
            {
                int x = drawX0;
#if defined(__AVX2__)
                auto emitNtAvx8 = [&](int bx, __m256i xActiveMask, auto hasXMaskTag)
                {
                    constexpr bool HasXMask = decltype(hasXMaskTag)::value;
                    const u32 zBaseIdx = (ztestMethod >= 2u || ntZWrite)
                        ? ((((zPageRow + (static_cast<u32>(bx) >> 6u)) << 11u) + zRowTbl[bx & 63]) & 0xFFFFFu)
                        : 0u;
                    __m256i oldZ8 = zeroI;
                    __m256i writeMask = HasXMask ? xActiveMask : allOnes;
                    if (ztestMethod >= 2u)
                    {
                        oldZ8 = gsLoadBlock8(vram32 + zBaseIdx);
                        __m256i zPassVec;
                        if (fastZ24)
                        {
                            const __m256i storedZ8 = _mm256_and_si256(oldZ8, rgbMask);
                            zPassVec = (ztestMethod == 2u)
                                ? _mm256_xor_si256(_mm256_cmpgt_epi32(storedZ8, z1Vec), allOnes)
                                : _mm256_cmpgt_epi32(z1Vec, storedZ8);
                        }
                        else
                        {
                            const __m256i storedKey8 = _mm256_xor_si256(oldZ8, zSignFlip);
                            zPassVec = (ztestMethod == 2u)
                                ? _mm256_xor_si256(_mm256_cmpgt_epi32(storedKey8, z1KeyVec), allOnes)
                                : _mm256_cmpgt_epi32(z1KeyVec, storedKey8);
                        }
                        writeMask = HasXMask ? _mm256_and_si256(zPassVec, xActiveMask) : zPassVec;
                        if (_mm256_movemask_ps(_mm256_castsi256_ps(writeMask)) == 0)
                            return;
                    }
                    const int writeInt = (HasXMask || ztestMethod >= 2u)
                        ? _mm256_movemask_ps(_mm256_castsi256_ps(writeMask))
                        : 0xFF;
                    if (writeInt != 0 && ntEffFbmsk != 0xFFFFFFFFu)
                    {
                        const u32 fbBaseIdx = (((fbPageRow + (static_cast<u32>(bx) >> 6u)) << 11u) + fbRowTbl[bx & 63]) & 0xFFFFFu;
                        const bool needOldFb = abe || (writeInt != 0xFF) || (ntEffFbmsk != 0u);
                        const __m256i oldFb8 = needOldFb ? gsLoadBlock8(vram32 + fbBaseIdx) : zeroI;
                        __m256i pixel8;
                        if (abe)
                        {
                            pixel8 = ntStdBlendMode
                                ? gsAvx2StdBlend8(srVec, sgVec, sbVec, saVec, oldFb8, static_cast<int>(csel), alphaFix)
                                : gsAvx2GenBlend8(srVec, sgVec, sbVec, saVec, oldFb8, asel, bsel, csel, dsel, alphaFix);
                            if (fbaBit && ntMask.writeAlpha)
                                pixel8 = _mm256_or_si256(pixel8, fbaMaskVec);
                        }
                        else
                        {
                            pixel8 = ntConstPixVec;
                        }
                        if (ntEffFbmsk != 0u)
                        {
                            pixel8 = _mm256_or_si256(
                                _mm256_andnot_si256(ntFbmskVec, pixel8),
                                _mm256_and_si256(oldFb8, ntFbmskVec));
                        }
                        if (writeInt != 0xFF)
                            pixel8 = _mm256_blendv_epi8(oldFb8, pixel8, writeMask);
                        gsStoreBlock8(vram32 + fbBaseIdx, pixel8);
                    }
                    if (ntZWrite && writeInt != 0)
                    {
                        if (ztestMethod < 2u && (fastZ24 || writeInt != 0xFF))
                            oldZ8 = gsLoadBlock8(vram32 + zBaseIdx);
                        const __m256i newZ = fastZ24
                            ? _mm256_or_si256(_mm256_and_si256(oldZ8, maskTopByte), z1Vec)
                            : z1Vec;
                        const __m256i outZ = (writeInt == 0xFF) ? newZ : _mm256_blendv_epi8(oldZ8, newZ, writeMask);
                        gsStoreBlock8(vram32 + zBaseIdx, outZ);
                    }
                };

                if ((drawX1 - drawX0 + 1) >= 4)
                {
                    const int leadOffset = x & 7;
                    const int firstEnd = std::min(drawX1, (x | 7));
                    const int leadCount = firstEnd - x + 1;
                    const bool doLeadMask = (leadOffset != 0) && (leadCount >= 3);
                    if (leadOffset != 0 && !doLeadMask)
                    {
                        while (x <= firstEnd)
                        {
                            emitPixel(x, y, fbRowTbl, fbPageRow, zRowTbl, zPageRow, baseR, baseG, baseB, baseA);
                            ++x;
                        }
                    }
                    else if (doLeadMask)
                    {
                        const int alignedX = x & ~7;
                        const __m256i leadMask = _mm256_and_si256(
                            _mm256_cmpgt_epi32(lane07, _mm256_set1_epi32(leadOffset - 1)),
                            _mm256_cmpgt_epi32(_mm256_set1_epi32(firstEnd - alignedX + 1), lane07));
                        emitNtAvx8(alignedX, leadMask, std::true_type{});
                        x = firstEnd + 1;
                    }
                    for (; x + 7 <= drawX1; x += 8)
                    {
                        emitNtAvx8(x, allOnes, std::false_type{});
                    }
                    if (x <= drawX1 && (drawX1 - x + 1) >= 3)
                    {
                        const int rem = drawX1 - x + 1;
                        const __m256i trailMask = _mm256_cmpgt_epi32(_mm256_set1_epi32(rem), lane07);
                        emitNtAvx8(x, trailMask, std::true_type{});
                        x = drawX1 + 1;
                    }
                }
#endif
                for (; x <= drawX1; ++x)
                {
                    emitPixel(x, y, fbRowTbl, fbPageRow, zRowTbl, zPageRow, baseR, baseG, baseB, baseA);
                }
            }
            else
            {
                for (int x = drawX0; x <= drawX1; ++x)
                {
                    emitPixel(x, y, fbRowTbl, fbPageRow, zRowTbl, zPageRow, baseR, baseG, baseB, baseA);
                }
            }
        }
        };
        if (canParallel)
            getGsRowPool().parallelForRows(drawY0, drawY1, drawNtRows);
        else
            drawNtRows(drawY0, drawY1);
    }

    if (drawX0 <= drawX1 && drawY0 <= drawY1)
    {
        if (fbmsk != 0xFFFFFFFFu)
            markDirtyRegionUnlocked(static_cast<uint8_t>(fpsm), fbp, fbw,
                                    static_cast<uint32_t>(drawX0), static_cast<uint32_t>(drawY0),
                                    static_cast<uint32_t>(drawX1 - drawX0 + 1), static_cast<uint32_t>(drawY1 - drawY0 + 1));
        if (zWriteEnabled)
            markDirtyRegionUnlocked(static_cast<uint8_t>(zpsm), zbp, fbw,
                                    static_cast<uint32_t>(drawX0), static_cast<uint32_t>(drawY0),
                                    static_cast<uint32_t>(drawX1 - drawX0 + 1), static_cast<uint32_t>(drawY1 - drawY0 + 1));
    }

    if (s_profSpr)
    {
        const auto t1 = std::chrono::steady_clock::now();
        const uint64_t us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count());
        g_profDrawSprUs.fetch_add(us, std::memory_order_relaxed);
        g_profDrawSprCalls.fetch_add(1u, std::memory_order_relaxed);
        g_profSprPx.fetch_add(static_cast<uint64_t>(spriteArea), std::memory_order_relaxed);
        if (spriteRows >= 48 && spriteArea >= 24576)
            g_profSprOmpCalls.fetch_add(1u, std::memory_order_relaxed);
        if (!state.prim.tme)
            g_profSprNonTex.fetch_add(1u, std::memory_order_relaxed);
    }
}

namespace
{
    inline int wrapCoordTri(int coord, int size, uint8_t mode, uint16_t rmin, uint16_t rmax)
    {
        switch (mode & 0x3u)
        {
        case 0:
            return static_cast<int>(static_cast<uint32_t>(coord) & static_cast<uint32_t>(size - 1));
        case 1:
            return clampInt(coord, 0, size - 1);
        case 2:
            return std::min(std::max(coord, static_cast<int>(rmin)), static_cast<int>(rmax));
        case 3:
            return static_cast<int>((static_cast<uint32_t>(coord) & static_cast<uint32_t>(rmin)) | static_cast<uint32_t>(rmax));
        default:
            return coord;
        }
    }

    struct TriFastRowCtx
    {
        int minX, maxX;
        int minY;
        float baseE0, baseE1, baseE2;
        float a0, b0, invA0;
        float a1, b1, invA1;
        float a2, b2, invA2;
        bool tl0, tl1, tl2;

        double zBase, dz_dx, dz_dy;
        float rBase, dr_dx, dr_dy;
        float gBase, dg_dx, dg_dy;
        float bBase, db_dx, db_dy;
        float aBase, da_dx, da_dy;
        float uBase, du_dx, du_dy;
        float vBase, dv_dx, dv_dy;
        float sBase, ds_dx, ds_dy;
        float tBase, dt_dx, dt_dy;
        float qBase, dq_dx, dq_dy;
        float fogBase, dfog_dx, dfog_dy;

        u32 *vram32;
        const uint32_t *cachedTex;
        GSTex0Reg tex0;
        u32 fbp, fbw, zbp;
        u32 fbmsk;
        u32 ztestMethod, atst;
        int texW, texH, texWShift, maskW, maskH;
        uint16_t minU, maxU, minV, maxV;
        uint8_t wrapU, wrapV;
        uint8_t aref, afail;
        uint8_t asel, bsel, csel, dsel, alphaFix;
        uint8_t flatR, flatG, flatB, flatA;
        uint32_t fogR, fogG, fogB, flatFog;
        bool fastZ24, zWriteEnabled, tme, effFst, effIip;
        bool identityTex, modulateTex, texHasAlpha, simpleRepeat, simpleClampOrRepeat, clampU, clampV;
        bool linearFilter, constFog, stdAlphaBlend, fbaBit;
    };

    template <bool HasAte, bool HasFge, bool HasAbe, bool HasMasks>
#if defined(_MSC_VER)
    __declspec(noinline)
#elif defined(__GNUC__)
    __attribute__((noinline))
#endif
    void drawTriFast32ScalarRows(const TriFastRowCtx &rc, int yStart, int yEnd)
    {
        const int minX = rc.minX;
        const int maxX = rc.maxX;
        const int minY = rc.minY;
        const u32 fbp = rc.fbp;
        const u32 fbw = rc.fbw;
        const u32 zbp = rc.zbp;
        const P8SpanAccel &pageTblAccel = getP8SpanAccel();
        const bool fbPageAligned = (fbp & 31u) == 0u;
        const bool zPageAligned = (zbp & 31u) == 0u;
        u32 *const vram32 = rc.vram32;
        const uint32_t *const cachedTex = rc.cachedTex;
        const int texW = rc.texW;
        const int texH = rc.texH;
        const int maskW = rc.maskW;
        const int maskH = rc.maskH;
        const bool fastZ24 = rc.fastZ24;
        const u32 ztestMethod = rc.ztestMethod;
        const bool zWriteEnabled = rc.zWriteEnabled;
        const u32 fbmsk = rc.fbmsk;
        const u32 atst = rc.atst;
        const uint8_t aref = rc.aref;
        const uint8_t afail = rc.afail;
        const uint8_t asel = rc.asel, bsel = rc.bsel, csel = rc.csel, dsel = rc.dsel, alphaFix = rc.alphaFix;
        const bool stdAlphaBlend = rc.stdAlphaBlend;
        const bool tme = rc.tme;
        const bool effFst = rc.effFst;
        const bool effIip = rc.effIip;
        const bool identityTex = rc.identityTex;
        const bool modulateTex = rc.modulateTex;
        const bool texHasAlpha = rc.texHasAlpha;
        const bool simpleRepeat = rc.simpleRepeat;
        const bool linearFilter = rc.linearFilter;
        const bool constFog = rc.constFog;
        const uint8_t flatR = rc.flatR, flatG = rc.flatG, flatB = rc.flatB, flatA = rc.flatA;
        const uint32_t fogR = rc.fogR, fogG = rc.fogG, fogB = rc.fogB, flatFog = rc.flatFog;
        const uint8_t wrapU = rc.wrapU, wrapV = rc.wrapV;
        const uint16_t minU = rc.minU, maxU = rc.maxU, minV = rc.minV, maxV = rc.maxV;
        const double zBase = rc.zBase, dz_dx = rc.dz_dx, dz_dy = rc.dz_dy;
        const float rBase = rc.rBase, dr_dx = rc.dr_dx, dr_dy = rc.dr_dy;
        const float gBase = rc.gBase, dg_dx = rc.dg_dx, dg_dy = rc.dg_dy;
        const float bBase = rc.bBase, db_dx = rc.db_dx, db_dy = rc.db_dy;
        const float aBase = rc.aBase, da_dx = rc.da_dx, da_dy = rc.da_dy;
        const float uBase = rc.uBase, du_dx = rc.du_dx, du_dy = rc.du_dy;
        const float vBase = rc.vBase, dv_dx = rc.dv_dx, dv_dy = rc.dv_dy;
        const float sBase = rc.sBase, ds_dx = rc.ds_dx, ds_dy = rc.ds_dy;
        const float tBase = rc.tBase, dt_dx = rc.dt_dx, dt_dy = rc.dt_dy;
        const float qBase = rc.qBase, dq_dx = rc.dq_dx, dq_dy = rc.dq_dy;
        const float fogBase = rc.fogBase, dfog_dx = rc.dfog_dx, dfog_dy = rc.dfog_dy;

        auto sampleCachedCoord = [&](float texUf, float texVf) -> uint32_t
        {
            if (!linearFilter)
            {
                int su = static_cast<int>(texUf);
                int sv = static_cast<int>(texVf);
                if (simpleRepeat)
                    return cachedTex[(sv & maskH) * texW + (su & maskW)];
                su = wrapCoordTri(su, texW, wrapU, minU, maxU);
                sv = wrapCoordTri(sv, texH, wrapV, minV, maxV);
                return cachedTex[sv * texW + su];
            }
            const float su = texUf - 0.5f;
            const float sv = texVf - 0.5f;
            const int u0 = fastFloor(su);
            const int v0 = fastFloor(sv);
            const int fx8 = static_cast<int>((su - static_cast<float>(u0)) * 256.0f);
            const int fy8 = static_cast<int>((sv - static_cast<float>(v0)) * 256.0f);
            const int ifx8 = 256 - fx8;
            const int ify8 = 256 - fy8;
            const int w00 = (ifx8 * ify8) >> 8;
            const int w10 = (fx8 * ify8) >> 8;
            const int w01 = (ifx8 * fy8) >> 8;
            const int w11 = 256 - w00 - w10 - w01;
            uint32_t c00, c10, c01, c11;
            if (simpleRepeat)
            {
                const int ru0 = u0 & maskW, ru1 = (u0 + 1) & maskW;
                const int rv0 = (v0 & maskH) * texW, rv1 = ((v0 + 1) & maskH) * texW;
                c00 = cachedTex[rv0 + ru0];
                c10 = cachedTex[rv0 + ru1];
                c01 = cachedTex[rv1 + ru0];
                c11 = cachedTex[rv1 + ru1];
            }
            else
            {
                const int ru0 = wrapCoordTri(u0, texW, wrapU, minU, maxU);
                const int ru1 = wrapCoordTri(u0 + 1, texW, wrapU, minU, maxU);
                const int rv0 = wrapCoordTri(v0, texH, wrapV, minV, maxV) * texW;
                const int rv1 = wrapCoordTri(v0 + 1, texH, wrapV, minV, maxV) * texW;
                c00 = cachedTex[rv0 + ru0];
                c10 = cachedTex[rv0 + ru1];
                c01 = cachedTex[rv1 + ru0];
                c11 = cachedTex[rv1 + ru1];
            }
            const uint32_t rb = (((c00 & 0x00FF00FFu) * w00 + (c10 & 0x00FF00FFu) * w10 +
                                  (c01 & 0x00FF00FFu) * w01 + (c11 & 0x00FF00FFu) * w11) >> 8) & 0x00FF00FFu;
            const uint32_t ga = ((((c00 >> 8) & 0x00FF00FFu) * w00 + ((c10 >> 8) & 0x00FF00FFu) * w10 +
                                  ((c01 >> 8) & 0x00FF00FFu) * w01 + ((c11 >> 8) & 0x00FF00FFu) * w11)) & 0xFF00FF00u;
            return rb | ga;
        };

        for (int y = yStart; y <= yEnd; ++y)
        {
            const float dy = static_cast<float>(y - minY);
            const float e0 = rc.baseE0 + dy * rc.b0;
            const float e1 = rc.baseE1 + dy * rc.b1;
            const float e2 = rc.baseE2 + dy * rc.b2;
            if (rc.a0 == 0.0f && (rc.tl0 ? (e0 < 0.0f) : (e0 <= 0.0f))) continue;
            if (rc.a1 == 0.0f && (rc.tl1 ? (e1 < 0.0f) : (e1 <= 0.0f))) continue;
            if (rc.a2 == 0.0f && (rc.tl2 ? (e2 < 0.0f) : (e2 <= 0.0f))) continue;

            int rowX0 = minX;
            int rowX1 = maxX;
            auto clipEdgeSpan = [&](float rowE, float a, float invA, bool tl)
            {
                if (a > 0.0f)
                {
                    const int sMax = rowX1 - minX;
                    if (sMax < 0) { rowX0 = rowX1 + 1; return; }
                    const float endVal = rowE + static_cast<float>(sMax) * a;
                    if (tl ? (endVal < 0.0f) : (endVal <= 0.0f)) { rowX0 = rowX1 + 1; return; }
                    int s = rowX0 - minX;
                    const float startVal = rowE + static_cast<float>(s) * a;
                    if (tl ? (startVal < 0.0f) : (startVal <= 0.0f))
                    {
                        if (invA > 0.0f)
                        {
                            const float t = (-rowE) * invA;
                            if (t > 1.0f)
                            {
                                const int est = (t < static_cast<float>(sMax + 2)) ? (static_cast<int>(t) - 1) : sMax;
                                if (est > s) s = est;
                            }
                        }
                        while (s <= sMax)
                        {
                            const float v = rowE + static_cast<float>(s) * a;
                            if (tl ? (v >= 0.0f) : (v > 0.0f)) break;
                            ++s;
                        }
                        rowX0 = minX + s;
                    }
                }
                else if (a < 0.0f)
                {
                    const int sMin = rowX0 - minX;
                    const float startVal = rowE + static_cast<float>(sMin) * a;
                    if (tl ? (startVal < 0.0f) : (startVal <= 0.0f)) { rowX0 = rowX1 + 1; return; }
                    int s1 = rowX1 - minX;
                    const float endVal = rowE + static_cast<float>(s1) * a;
                    if (tl ? (endVal < 0.0f) : (endVal <= 0.0f))
                    {
                        if (invA < 0.0f)
                        {
                            const float t = (-rowE) * invA;
                            if (t < static_cast<float>(s1))
                            {
                                const int est = (t > -1.0f) ? (static_cast<int>(t) + 2) : (sMin - 1);
                                if (est < s1) s1 = est;
                            }
                        }
                        while (s1 >= sMin)
                        {
                            const float v = rowE + static_cast<float>(s1) * a;
                            if (tl ? (v >= 0.0f) : (v > 0.0f)) break;
                            --s1;
                        }
                        rowX1 = minX + s1;
                    }
                }
            };
            clipEdgeSpan(e0, rc.a0, rc.invA0, rc.tl0);
            if (rowX0 <= rowX1) clipEdgeSpan(e1, rc.a1, rc.invA1, rc.tl1);
            if (rowX0 <= rowX1) clipEdgeSpan(e2, rc.a2, rc.invA2, rc.tl2);
            if (rowX0 > rowX1) continue;

            const u16 *const fbRowTbl = fbPageAligned ? pageTblAccel.c32Row0[static_cast<u32>(y) & 31u]
                                                     : GSMem::GetPageTableRowC32(fbp, static_cast<u32>(y));
            const u32 fbPageRow = (fbp >> 5) + (static_cast<u32>(y) >> 5) * fbw;
            const u16 *const zRowTbl = zPageAligned ? pageTblAccel.z32Row0[static_cast<u32>(y) & 31u]
                                                    : GSMem::GetPageTableRowZ32(zbp, static_cast<u32>(y));
            const u32 zPageRow = (zbp >> 5) + (static_cast<u32>(y) >> 5) * fbw;

            const int stepX = rowX0 - minX;
            const float fStepX = static_cast<float>(stepX);
            double zCur = zBase + static_cast<double>(y - minY) * dz_dy + static_cast<double>(stepX) * dz_dx;
            float rCur = effIip ? (rBase + dy * dr_dy + fStepX * dr_dx) : 0.0f;
            float gCur = effIip ? (gBase + dy * dg_dy + fStepX * dg_dx) : 0.0f;
            float bCur = effIip ? (bBase + dy * db_dy + fStepX * db_dx) : 0.0f;
            float aCur = effIip ? (aBase + dy * da_dy + fStepX * da_dx) : 0.0f;
            float uCur = (tme && effFst) ? (uBase + dy * du_dy + fStepX * du_dx) : 0.0f;
            float vCur = (tme && effFst) ? (vBase + dy * dv_dy + fStepX * dv_dx) : 0.0f;
            float sCur = (tme && !effFst) ? (sBase + dy * ds_dy + fStepX * ds_dx) : 0.0f;
            float tCur = (tme && !effFst) ? (tBase + dy * dt_dy + fStepX * dt_dx) : 0.0f;
            float qCur = (tme && !effFst) ? (qBase + dy * dq_dy + fStepX * dq_dx) : 1.0f;
            float fogCur = (HasFge && !constFog) ? (fogBase + dy * dfog_dy + fStepX * dfog_dx) : 0.0f;

            for (int x = rowX0; x <= rowX1; ++x)
            {
                u32 z = 0u, zWordIdx = 0u, oldZ = 0u;
                bool zPassed = true;
                if constexpr (!HasMasks)
                {
                    z = static_cast<u32>(std::max(0.0, zCur) + 0.5);
                    zWordIdx = (((zPageRow + (static_cast<u32>(x) >> 6)) << 11) + zRowTbl[x & 63]) & 0xFFFFFu;
                    oldZ = vram32[zWordIdx];
                    const uint32_t storedZ = fastZ24 ? (oldZ & 0x00FFFFFFu) : oldZ;
                    if (ztestMethod == 2u ? (z < storedZ) : (z <= storedZ))
                        zPassed = false;
                }
                else if (ztestMethod >= 2u || zWriteEnabled)
                {
                    z = static_cast<u32>(std::max(0.0, zCur) + 0.5);
                    zWordIdx = (((zPageRow + (static_cast<u32>(x) >> 6)) << 11) + zRowTbl[x & 63]) & 0xFFFFFu;
                    if (ztestMethod >= 2u)
                    {
                        oldZ = vram32[zWordIdx];
                        const uint32_t storedZ = fastZ24 ? (oldZ & 0x00FFFFFFu) : oldZ;
                        if (ztestMethod == 2u ? (z < storedZ) : (z <= storedZ))
                            zPassed = false;
                    }
                }
                if (zPassed)
                {
                    uint8_t r, g, b, a;
                    if (tme)
                    {
                        uint32_t texel;
                        if (effFst)
                        {
                            texel = sampleCachedCoord(uCur, vCur);
                        }
                        else
                        {
                            const float invQ = 1.0f / fabsQ(qCur);
                            texel = sampleCachedCoord(sCur * invQ, tCur * invQ);
                        }
                        if (identityTex)
                        {
                            r = static_cast<uint8_t>(texel & 0xFFu);
                            g = static_cast<uint8_t>((texel >> 8) & 0xFFu);
                            b = static_cast<uint8_t>((texel >> 16) & 0xFFu);
                            a = static_cast<uint8_t>((texel >> 24) & 0xFFu);
                        }
                        else
                        {
                            const uint8_t vr = effIip ? clampU8(static_cast<int>(rCur)) : flatR;
                            const uint8_t vg = effIip ? clampU8(static_cast<int>(gCur)) : flatG;
                            const uint8_t vb = effIip ? clampU8(static_cast<int>(bCur)) : flatB;
                            const uint8_t va = effIip ? clampU8(static_cast<int>(aCur)) : flatA;
                            if (modulateTex)
                            {
                                r = clampU8((static_cast<int>(texel & 0xFFu) * vr) >> 7);
                                g = clampU8((static_cast<int>((texel >> 8) & 0xFFu) * vg) >> 7);
                                b = clampU8((static_cast<int>((texel >> 16) & 0xFFu) * vb) >> 7);
                                a = texHasAlpha ? clampU8((static_cast<int>((texel >> 24) & 0xFFu) * va) >> 7) : va;
                            }
                            else
                            {
                                const TextureCombineResult color = combineTexture(
                                    rc.tex0, vr, vg, vb, va,
                                    static_cast<uint8_t>(texel & 0xFFu),
                                    static_cast<uint8_t>((texel >> 8) & 0xFFu),
                                    static_cast<uint8_t>((texel >> 16) & 0xFFu),
                                    static_cast<uint8_t>((texel >> 24) & 0xFFu));
                                r = color.r; g = color.g; b = color.b; a = color.a;
                            }
                        }
                    }
                    else
                    {
                        r = effIip ? clampU8(static_cast<int>(rCur)) : flatR;
                        g = effIip ? clampU8(static_cast<int>(gCur)) : flatG;
                        b = effIip ? clampU8(static_cast<int>(bCur)) : flatB;
                        a = effIip ? clampU8(static_cast<int>(aCur)) : flatA;
                    }
                    if constexpr (HasFge)
                    {
                        const uint32_t fog = constFog ? flatFog : clampU8(static_cast<int>(fogCur));
                        const uint32_t invFog = 255u - fog;
                        r = static_cast<uint8_t>(((fog * r) >> 8) + ((invFog * fogR) >> 8));
                        g = static_cast<uint8_t>(((fog * g) >> 8) + ((invFog * fogG) >> 8));
                        b = static_cast<uint8_t>(((fog * b) >> 8) + ((invFog * fogB) >> 8));
                    }
                    bool writeFb = true, preserveAlpha = false, writeDepthPixel = true;
                    if constexpr (HasAte)
                    {
                        if (!passesAlphaTestFast(atst, aref, a))
                        {
                            if (afail == 0u) { writeFb = false; writeDepthPixel = false; }
                            else if (afail == 2u) writeFb = false;
                            else { writeDepthPixel = false; preserveAlpha = (afail == 3u); }
                        }
                    }
                    if (writeFb)
                    {
                        const u32 fbWordIdx = (((fbPageRow + (static_cast<u32>(x) >> 6)) << 11) + fbRowTbl[x & 63]) & 0xFFFFFu;
                        u32 fbrgba = 0u;
                        if constexpr (HasAbe)
                        {
                            fbrgba = vram32[fbWordIdx];
                            const int dr = static_cast<int>(fbrgba & 0xFFu);
                            const int dg = static_cast<int>((fbrgba >> 8) & 0xFFu);
                            const int db = static_cast<int>((fbrgba >> 16) & 0xFFu);
                            const int da = static_cast<int>((fbrgba >> 24) & 0xFFu);
                            const int cAlpha = (csel == 0u) ? static_cast<int>(a) : (csel == 1u ? da : static_cast<int>(alphaFix));
                            if (stdAlphaBlend)
                            {
                                r = clampU8((((static_cast<int>(r) - dr) * cAlpha) >> 7) + dr);
                                g = clampU8((((static_cast<int>(g) - dg) * cAlpha) >> 7) + dg);
                                b = clampU8((((static_cast<int>(b) - db) * cAlpha) >> 7) + db);
                            }
                            else
                            {
                                auto pick = [](uint8_t sel, int cs, int cd) -> int { return sel == 0u ? cs : (sel == 1u ? cd : 0); };
                                r = clampU8((((pick(asel, r, dr) - pick(bsel, r, dr)) * cAlpha) >> 7) + pick(dsel, r, dr));
                                g = clampU8((((pick(asel, g, dg) - pick(bsel, g, dg)) * cAlpha) >> 7) + pick(dsel, g, dg));
                                b = clampU8((((pick(asel, b, db) - pick(bsel, b, db)) * cAlpha) >> 7) + pick(dsel, b, db));
                            }
                        }
                        else if ((HasMasks && fbmsk != 0u) || preserveAlpha)
                        {
                            fbrgba = vram32[fbWordIdx];
                        }
                        u32 pixel = pack32(r, g, b, a);
                        if (rc.fbaBit)
                            pixel |= 0x80000000u;
                        if constexpr (HasMasks)
                        {
                            if (fbmsk != 0u)
                                pixel = (pixel & ~fbmsk) | (fbrgba & fbmsk);
                        }
                        if constexpr (HasAte)
                        {
                            if (preserveAlpha)
                                pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
                        }
                        vram32[fbWordIdx] = pixel;
                    }
                    if constexpr (!HasMasks)
                    {
                        if (writeDepthPixel)
                            vram32[zWordIdx] = fastZ24 ? ((oldZ & 0xFF000000u) | (z & 0x00FFFFFFu)) : z;
                    }
                    else if (zWriteEnabled && writeDepthPixel)
                    {
                        const u32 prevZ = (ztestMethod >= 2u) ? oldZ : vram32[zWordIdx];
                        vram32[zWordIdx] = fastZ24 ? ((prevZ & 0xFF000000u) | (z & 0x00FFFFFFu)) : z;
                    }
                }
                zCur += dz_dx;
                rCur += dr_dx; gCur += dg_dx; bCur += db_dx; aCur += da_dx;
                uCur += du_dx; vCur += dv_dx; sCur += ds_dx; tCur += dt_dx; qCur += dq_dx; fogCur += dfog_dx;
            }
        }
    }

    template <bool HasAte, bool HasFge, bool HasAbe, bool HasMasks>
#if defined(_MSC_VER)
    __declspec(noinline)
#elif defined(__GNUC__)
    __attribute__((noinline))
#endif
    void drawTriFast32Rows(const TriFastRowCtx &rc, int yStart, int yEnd)
    {
        const int minX = rc.minX;
        const int maxX = rc.maxX;
        const int minY = rc.minY;
        const u32 fbp = rc.fbp;
        const u32 fbw = rc.fbw;
        const u32 zbp = rc.zbp;
        u32 *const vram32 = rc.vram32;
        const uint32_t *const cachedTex = rc.cachedTex;
        const int texW = rc.texW;
        const int texWShift = rc.texWShift;
        const int maskW = rc.maskW;
        const int maskH = rc.maskH;
        const bool fastZ24 = rc.fastZ24;
        const u32 ztestMethod = rc.ztestMethod;
        const bool zWriteEnabled = rc.zWriteEnabled;
        const u32 fbmsk = rc.fbmsk;
        const u32 atst = rc.atst;
        const uint8_t aref = rc.aref;
        const uint8_t afail = rc.afail;
        const uint8_t asel = rc.asel, bsel = rc.bsel, csel = rc.csel, dsel = rc.dsel, alphaFix = rc.alphaFix;
        const bool stdAlphaBlend = rc.stdAlphaBlend;
        const bool tme = rc.tme;
        const bool effFst = rc.effFst;
        const bool effIip = rc.effIip;
        const bool identityTex = rc.identityTex;
        const bool modulateTex = rc.modulateTex;
        const bool texHasAlpha = rc.texHasAlpha;
        const bool linearFilter = rc.linearFilter;
        const bool constFog = rc.constFog;
        const uint8_t flatR = rc.flatR, flatG = rc.flatG, flatB = rc.flatB, flatA = rc.flatA;
        const uint32_t fogR = rc.fogR, fogG = rc.fogG, fogB = rc.fogB, flatFog = rc.flatFog;
        const double zBase = rc.zBase, dz_dx = rc.dz_dx, dz_dy = rc.dz_dy;
        const float rBase = rc.rBase, dr_dx = rc.dr_dx, dr_dy = rc.dr_dy;
        const float gBase = rc.gBase, dg_dx = rc.dg_dx, dg_dy = rc.dg_dy;
        const float bBase = rc.bBase, db_dx = rc.db_dx, db_dy = rc.db_dy;
        const float aBase = rc.aBase, da_dx = rc.da_dx, da_dy = rc.da_dy;
        const float uBase = rc.uBase, du_dx = rc.du_dx, du_dy = rc.du_dy;
        const float vBase = rc.vBase, dv_dx = rc.dv_dx, dv_dy = rc.dv_dy;
        const float sBase = rc.sBase, ds_dx = rc.ds_dx, ds_dy = rc.ds_dy;
        const float tBase = rc.tBase, dt_dx = rc.dt_dx, dt_dy = rc.dt_dy;
        const float qBase = rc.qBase, dq_dx = rc.dq_dx, dq_dy = rc.dq_dy;
        const float fogBase = rc.fogBase, dfog_dx = rc.dfog_dx, dfog_dy = rc.dfog_dy;

#if !defined(__AVX2__)
        drawTriFast32ScalarRows<HasAte, HasFge, HasAbe, HasMasks>(rc, yStart, yEnd);
        return;
#else
        const bool canSimdTex = (!tme || (cachedTex != nullptr && rc.simpleClampOrRepeat && (identityTex || modulateTex)));
        const int bboxSpanW = maxX - minX + 1;
        const int rowCount = yEnd - yStart + 1;
        if (!canSimdTex || bboxSpanW <= 3 || (bboxSpanW * rowCount <= 24))
        {
            drawTriFast32ScalarRows<HasAte, HasFge, HasAbe, HasMasks>(rc, yStart, yEnd);
            return;
        }
        const P8SpanAccel &pageTblAccel = getP8SpanAccel();
        const bool fbPageAligned = (fbp & 31u) == 0u;
        const bool zPageAligned = (zbp & 31u) == 0u;
        const __m256 fLaneOff = _mm256_set_ps(7.0f, 6.0f, 5.0f, 4.0f, 3.0f, 2.0f, 1.0f, 0.0f);
        const __m256d zOffLo = _mm256_set_pd(3.0 * dz_dx, 2.0 * dz_dx, dz_dx, 0.0);
        const __m256d dz4 = _mm256_set1_pd(4.0 * dz_dx);
        const __m256d dz8 = _mm256_set1_pd(8.0 * dz_dx);
        const __m256 zeroF = _mm256_setzero_ps();
        const __m256 drOff = effIip ? _mm256_mul_ps(fLaneOff, _mm256_set1_ps(dr_dx)) : zeroF;
        const __m256 dgOff = effIip ? _mm256_mul_ps(fLaneOff, _mm256_set1_ps(dg_dx)) : zeroF;
        const __m256 dbOff = effIip ? _mm256_mul_ps(fLaneOff, _mm256_set1_ps(db_dx)) : zeroF;
        const __m256 daOff = effIip ? _mm256_mul_ps(fLaneOff, _mm256_set1_ps(da_dx)) : zeroF;
        const __m256 duOff = (tme && effFst) ? _mm256_mul_ps(fLaneOff, _mm256_set1_ps(du_dx)) : zeroF;
        const __m256 dvOff = (tme && effFst) ? _mm256_mul_ps(fLaneOff, _mm256_set1_ps(dv_dx)) : zeroF;
        const __m256 dsOff = (tme && !effFst) ? _mm256_mul_ps(fLaneOff, _mm256_set1_ps(ds_dx)) : zeroF;
        const __m256 dtOff = (tme && !effFst) ? _mm256_mul_ps(fLaneOff, _mm256_set1_ps(dt_dx)) : zeroF;
        const __m256 dqOff = (tme && !effFst) ? _mm256_mul_ps(fLaneOff, _mm256_set1_ps(dq_dx)) : zeroF;
        const __m256 dfogOff = (HasFge && !constFog) ? _mm256_mul_ps(fLaneOff, _mm256_set1_ps(dfog_dx)) : zeroF;
        const __m256 dr8 = effIip ? _mm256_set1_ps(8.0f * dr_dx) : zeroF;
        const __m256 dg8 = effIip ? _mm256_set1_ps(8.0f * dg_dx) : zeroF;
        const __m256 db8 = effIip ? _mm256_set1_ps(8.0f * db_dx) : zeroF;
        const __m256 da8 = effIip ? _mm256_set1_ps(8.0f * da_dx) : zeroF;
        const __m256 du8 = (tme && effFst) ? _mm256_set1_ps(8.0f * du_dx) : zeroF;
        const __m256 dv8 = (tme && effFst) ? _mm256_set1_ps(8.0f * dv_dx) : zeroF;
        const __m256 ds8 = (tme && !effFst) ? _mm256_set1_ps(8.0f * ds_dx) : zeroF;
        const __m256 dt8 = (tme && !effFst) ? _mm256_set1_ps(8.0f * dt_dx) : zeroF;
        const __m256 dq8 = (tme && !effFst) ? _mm256_set1_ps(8.0f * dq_dx) : zeroF;
        const __m256 dfog8 = (HasFge && !constFog) ? _mm256_set1_ps(8.0f * dfog_dx) : zeroF;

        const __m256d zMaxClamp = _mm256_set1_pd(2147483000.0);
        const __m256d zZero = _mm256_setzero_pd();
        const __m256d zHalf = _mm256_set1_pd(0.5);
        const __m256i maskZ24 = _mm256_set1_epi32(0x00FFFFFF);
        const __m256i maskTopByte = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
        const __m256i maskFF = _mm256_set1_epi32(0xFF);
        const __m256i allOnes = _mm256_set1_epi32(-1);
        const __m256i max255 = _mm256_set1_epi32(255);
        const __m256 absMaskF = _mm256_castsi256_ps(_mm256_set1_epi32(0x7FFFFFFF));
        const __m256 epsQ = _mm256_set1_ps(1.0e-20f);
        const __m256 onesF = _mm256_set1_ps(1.0f);
        const __m256 twosF = _mm256_set1_ps(2.0f);
        const __m256i lane07 = _mm256_set_epi32(7, 6, 5, 4, 3, 2, 1, 0);
        const __m256i fbmskVec = _mm256_set1_epi32(static_cast<int>(fbmsk));
        const bool fbaBit = rc.fbaBit;
        const __m256i fbaOrVec = _mm256_set1_epi32(static_cast<int>(0x80000000u));
        const __m256i fRVec = _mm256_set1_epi32(static_cast<int>(fogR));
        const __m256i fGVec = _mm256_set1_epi32(static_cast<int>(fogG));
        const __m256i fBVec = _mm256_set1_epi32(static_cast<int>(fogB));
        const __m256i fogConst8 = _mm256_set1_epi32(static_cast<int>(flatFog));
        const __m256i invFogConst8 = _mm256_set1_epi32(static_cast<int>(255u - flatFog));
        const __m256i flatR8 = _mm256_set1_epi32(flatR);
        const __m256i flatG8 = _mm256_set1_epi32(flatG);
        const __m256i flatB8 = _mm256_set1_epi32(flatB);
        const __m256i flatA8 = _mm256_set1_epi32(flatA);
        const bool doZTest = (!HasMasks) || (ztestMethod >= 2u);
        const bool doZWrite = (!HasMasks) || zWriteEnabled;

        struct EdgeTerm { float baseE, a, b, invA; bool tl; };
        EdgeTerm leftEdges[3]{};
        EdgeTerm rightEdges[3]{};
        int nLeft = 0, nRight = 0;
        auto addEdge = [&](float baseE, float a, float b, float invA, bool tl) noexcept -> bool
        {
            if (a == 0.0f)
            {
                if (b == 0.0f)
                    return tl ? (baseE >= 0.0f) : (baseE > 0.0f);
                const float invB = 1.0f / b;
                const float t = (-baseE) * invB;
                if (b > 0.0f)
                {
                    if (t > static_cast<float>(yStart - minY) - 1.0f)
                    {
                        if (t > static_cast<float>(yEnd - minY) + 1.0f) return false;
                        int s = std::max(yStart - minY, static_cast<int>(t) - 1);
                        const int sMax = yEnd - minY;
                        while (s <= sMax)
                        {
                            const float val = baseE + static_cast<float>(s) * b;
                            if (tl ? (val >= 0.0f) : (val > 0.0f)) break;
                            ++s;
                        }
                        yStart = minY + s;
                    }
                }
                else
                {
                    if (t < static_cast<float>(yEnd - minY) + 1.0f)
                    {
                        if (t < static_cast<float>(yStart - minY) - 1.0f) return false;
                        int s = std::min(yEnd - minY, static_cast<int>(t) + 1);
                        const int sMin = yStart - minY;
                        while (s >= sMin)
                        {
                            const float val = baseE + static_cast<float>(s) * b;
                            if (tl ? (val >= 0.0f) : (val > 0.0f)) break;
                            --s;
                        }
                        yEnd = minY + s;
                    }
                }
                return yStart <= yEnd;
            }
            if (a > 0.0f) leftEdges[nLeft++] = {baseE, a, b, invA, tl};
            else rightEdges[nRight++] = {baseE, a, b, invA, tl};
            return true;
        };
        if (!addEdge(rc.baseE0, rc.a0, rc.b0, rc.invA0, rc.tl0) ||
            !addEdge(rc.baseE1, rc.a1, rc.b1, rc.invA1, rc.tl1) ||
            !addEdge(rc.baseE2, rc.a2, rc.b2, rc.invA2, rc.tl2))
            return;

        for (int y = yStart; y <= yEnd; ++y)
        {
            const float dy = static_cast<float>(y - minY);
            int rowX0 = minX;
            int rowX1 = maxX;
            for (int li = 0; li < nLeft; ++li)
            {
                const EdgeTerm &e = leftEdges[li];
                const float rowE = e.baseE + dy * e.b;
                const int sMin = rowX0 - minX;
                const int sMax = rowX1 - minX;
                if (e.invA > 0.0f)
                {
                    const float t = (-rowE) * e.invA;
                    if (t > static_cast<float>(sMin) - 1.0f)
                    {
                        if (t > static_cast<float>(sMax) + 1.0f) { rowX0 = rowX1 + 1; break; }
                        int s = std::max(sMin, static_cast<int>(t) - 1);
                        while (s <= sMax)
                        {
                            const float v = rowE + static_cast<float>(s) * e.a;
                            if (e.tl ? (v >= 0.0f) : (v > 0.0f)) break;
                            ++s;
                        }
                        rowX0 = minX + s;
                    }
                }
                else
                {
                    int s = sMin;
                    while (s <= sMax)
                    {
                        const float v = rowE + static_cast<float>(s) * e.a;
                        if (e.tl ? (v >= 0.0f) : (v > 0.0f)) break;
                        ++s;
                    }
                    rowX0 = minX + s;
                }
                if (rowX0 > rowX1) break;
            }
            if (rowX0 <= rowX1)
            {
                for (int ri = 0; ri < nRight; ++ri)
                {
                    const EdgeTerm &e = rightEdges[ri];
                    const float rowE = e.baseE + dy * e.b;
                    const int sMin = rowX0 - minX;
                    const int sMax = rowX1 - minX;
                    if (e.invA < 0.0f)
                    {
                        const float t = (-rowE) * e.invA;
                        if (t < static_cast<float>(sMax) + 1.0f)
                        {
                            if (t < static_cast<float>(sMin) - 1.0f) { rowX0 = rowX1 + 1; break; }
                            int s1 = std::min(sMax, static_cast<int>(t) + 1);
                            while (s1 >= sMin)
                            {
                                const float v = rowE + static_cast<float>(s1) * e.a;
                                if (e.tl ? (v >= 0.0f) : (v > 0.0f)) break;
                                --s1;
                            }
                            rowX1 = minX + s1;
                        }
                    }
                    else
                    {
                        int s1 = sMax;
                        while (s1 >= sMin)
                        {
                            const float v = rowE + static_cast<float>(s1) * e.a;
                            if (e.tl ? (v >= 0.0f) : (v > 0.0f)) break;
                            --s1;
                        }
                        rowX1 = minX + s1;
                    }
                    if (rowX0 > rowX1) break;
                }
            }
            if (rowX0 > rowX1)
                continue;

            const u16 *const fbRowTbl = fbPageAligned ? pageTblAccel.c32Row0[static_cast<u32>(y) & 31u]
                                                     : GSMem::GetPageTableRowC32(fbp, static_cast<u32>(y));
            const u32 fbPageRow = (fbp >> 5) + (static_cast<u32>(y) >> 5) * fbw;
            const u16 *const zRowTbl = zPageAligned ? pageTblAccel.z32Row0[static_cast<u32>(y) & 31u]
                                                    : GSMem::GetPageTableRowZ32(zbp, static_cast<u32>(y));
            const u32 zPageRow = (zbp >> 5) + (static_cast<u32>(y) >> 5) * fbw;

            const int bx0 = rowX0 & ~7;
            const int bx1 = rowX1 & ~7;
            const int avxStartStep = bx0 - minX;
            const float fAvxStartStep = static_cast<float>(avxStartStep);
                    const double zStart = zBase + static_cast<double>(y - minY) * dz_dy + static_cast<double>(avxStartStep) * dz_dx;
                    __m256d zLo = _mm256_add_pd(_mm256_set1_pd(zStart), zOffLo);
                    __m256d zHi = _mm256_add_pd(zLo, dz4);
                    __m256 rVec = effIip ? _mm256_add_ps(_mm256_set1_ps(rBase + dy * dr_dy + fAvxStartStep * dr_dx), drOff) : _mm256_setzero_ps();
                    __m256 gVec = effIip ? _mm256_add_ps(_mm256_set1_ps(gBase + dy * dg_dy + fAvxStartStep * dg_dx), dgOff) : _mm256_setzero_ps();
                    __m256 bVec = effIip ? _mm256_add_ps(_mm256_set1_ps(bBase + dy * db_dy + fAvxStartStep * db_dx), dbOff) : _mm256_setzero_ps();
                    __m256 aVec = effIip ? _mm256_add_ps(_mm256_set1_ps(aBase + dy * da_dy + fAvxStartStep * da_dx), daOff) : _mm256_setzero_ps();
                    __m256 uVec = (tme && effFst) ? _mm256_add_ps(_mm256_set1_ps(uBase + dy * du_dy + fAvxStartStep * du_dx), duOff) : _mm256_setzero_ps();
                    __m256 vVec = (tme && effFst) ? _mm256_add_ps(_mm256_set1_ps(vBase + dy * dv_dy + fAvxStartStep * dv_dx), dvOff) : _mm256_setzero_ps();
                    __m256 sVec = (tme && !effFst) ? _mm256_add_ps(_mm256_set1_ps(sBase + dy * ds_dy + fAvxStartStep * ds_dx), dsOff) : _mm256_setzero_ps();
                    __m256 tVec = (tme && !effFst) ? _mm256_add_ps(_mm256_set1_ps(tBase + dy * dt_dy + fAvxStartStep * dt_dx), dtOff) : _mm256_setzero_ps();
                    __m256 qVec = (tme && !effFst) ? _mm256_add_ps(_mm256_set1_ps(qBase + dy * dq_dy + fAvxStartStep * dq_dx), dqOff) : onesF;
                    __m256 fogVec = (HasFge && !constFog) ? _mm256_add_ps(_mm256_set1_ps(fogBase + dy * dfog_dy + fAvxStartStep * dfog_dx), dfogOff) : _mm256_setzero_ps();

            alignas(32) static constexpr int32_t kLeadMask8[8][8] = {
                { -1, -1, -1, -1, -1, -1, -1, -1 },
                {  0, -1, -1, -1, -1, -1, -1, -1 },
                {  0,  0, -1, -1, -1, -1, -1, -1 },
                {  0,  0,  0, -1, -1, -1, -1, -1 },
                {  0,  0,  0,  0, -1, -1, -1, -1 },
                {  0,  0,  0,  0,  0, -1, -1, -1 },
                {  0,  0,  0,  0,  0,  0, -1, -1 },
                {  0,  0,  0,  0,  0,  0,  0, -1 }
            };
            alignas(32) static constexpr int32_t kTrailMask8[8][8] = {
                { -1,  0,  0,  0,  0,  0,  0,  0 },
                { -1, -1,  0,  0,  0,  0,  0,  0 },
                { -1, -1, -1,  0,  0,  0,  0,  0 },
                { -1, -1, -1, -1,  0,  0,  0,  0 },
                { -1, -1, -1, -1, -1,  0,  0,  0 },
                { -1, -1, -1, -1, -1, -1,  0,  0 },
                { -1, -1, -1, -1, -1, -1, -1,  0 },
                { -1, -1, -1, -1, -1, -1, -1, -1 }
            };
            const __m256i leadMask = _mm256_load_si256(reinterpret_cast<const __m256i *>(kLeadMask8[rowX0 & 7]));
            const __m256i trailMask = _mm256_load_si256(reinterpret_cast<const __m256i *>(kTrailMask8[rowX1 & 7]));

            for (int bx = bx0; ; )
            {
                const __m256i xActiveVec = (bx == bx0)
                    ? ((bx == bx1) ? _mm256_and_si256(leadMask, trailMask) : leadMask)
                    : ((bx == bx1) ? trailMask : allOnes);
                do
                {
                    const u32 zBaseIdx = (doZTest || doZWrite)
                        ? ((((zPageRow + (static_cast<u32>(bx) >> 6u)) << 11u) + zRowTbl[bx & 63]) & 0xFFFFFu)
                        : 0u;
                    __m256i oldZ8 = _mm256_setzero_si256();
                    __m256i z8 = _mm256_setzero_si256();
                    __m256i zPassVec = xActiveVec;

                    auto computeZ8 = [&]() -> __m256i
                    {
                        if (fastZ24)
                        {
                            const __m256d zcLo = _mm256_min_pd(_mm256_max_pd(zLo, zZero), zMaxClamp);
                            const __m256d zcHi = _mm256_min_pd(_mm256_max_pd(zHi, zZero), zMaxClamp);
                            const __m128i z32Lo = _mm256_cvttpd_epi32(_mm256_add_pd(zcLo, zHalf));
                            const __m128i z32Hi = _mm256_cvttpd_epi32(_mm256_add_pd(zcHi, zHalf));
                            return _mm256_inserti128_si256(_mm256_castsi128_si256(z32Lo), z32Hi, 1);
                        }
                        return gsComputeZ328(zLo, zHi);
                    };

                    if (doZTest)
                    {
                        oldZ8 = gsLoadBlock8(vram32 + zBaseIdx);
                        if (fastZ24)
                        {
                            z8 = computeZ8();
                            const __m256i storedZ8 = _mm256_and_si256(oldZ8, maskZ24);
                            zPassVec = (ztestMethod == 2u)
                                ? _mm256_xor_si256(_mm256_cmpgt_epi32(storedZ8, z8), allOnes)
                                : _mm256_cmpgt_epi32(z8, storedZ8);
                        }
                        else
                        {
                            zPassVec = gsTestZ32Block8(zLo, zHi, oldZ8, ztestMethod, z8);
                        }
                        zPassVec = _mm256_and_si256(zPassVec, xActiveVec);
                        if (_mm256_movemask_ps(_mm256_castsi256_ps(zPassVec)) == 0)
                            break;
                    }
                    else if (doZWrite)
                    {
                        z8 = computeZ8();
                    }

                    __m256i r8, g8, b8, a8;
                    if (!tme || !identityTex)
                    {
                        if (effIip)
                        {
                            r8 = gsAvx2ClampU8(_mm256_cvttps_epi32(rVec));
                            g8 = gsAvx2ClampU8(_mm256_cvttps_epi32(gVec));
                            b8 = gsAvx2ClampU8(_mm256_cvttps_epi32(bVec));
                            a8 = gsAvx2ClampU8(_mm256_cvttps_epi32(aVec));
                        }
                        else
                        {
                            r8 = flatR8; g8 = flatG8; b8 = flatB8; a8 = flatA8;
                        }
                    }
                    if (tme)
                    {
                        __m256 uTex = uVec, vTex = vVec;
                        if (!effFst)
                        {
                            const __m256 qAbs = _mm256_and_ps(qVec, absMaskF);
                            const __m256 safeQ = _mm256_blendv_ps(onesF, qVec, _mm256_cmp_ps(qAbs, epsQ, _CMP_GT_OQ));
                            const __m256 rcpQ = _mm256_rcp_ps(safeQ);
                            const __m256 invQ = _mm256_mul_ps(rcpQ, _mm256_sub_ps(twosF, _mm256_mul_ps(safeQ, rcpQ)));
                            uTex = _mm256_mul_ps(sVec, invQ);
                            vTex = _mm256_mul_ps(tVec, invQ);
                        }
                        const __m256i texel8 = (!rc.clampU && !rc.clampV)
                            ? gsAvx2SampleRepeat8(cachedTex, texW, texWShift, maskW, maskH, linearFilter, uTex, vTex)
                            : gsAvx2SampleClamp8(cachedTex, texW, texWShift, maskW, maskH, rc.clampU, rc.clampV, linearFilter, uTex, vTex);
                        const __m256i tr = _mm256_and_si256(texel8, maskFF);
                        const __m256i tg = _mm256_and_si256(_mm256_srli_epi32(texel8, 8), maskFF);
                        const __m256i tb = _mm256_and_si256(_mm256_srli_epi32(texel8, 16), maskFF);
                        const __m256i ta = _mm256_srli_epi32(texel8, 24);
                        if (identityTex)
                        {
                            r8 = tr; g8 = tg; b8 = tb; a8 = ta;
                        }
                        else
                        {
                            r8 = _mm256_min_epi32(_mm256_srli_epi32(_mm256_mullo_epi16(tr, r8), 7), max255);
                            g8 = _mm256_min_epi32(_mm256_srli_epi32(_mm256_mullo_epi16(tg, g8), 7), max255);
                            b8 = _mm256_min_epi32(_mm256_srli_epi32(_mm256_mullo_epi16(tb, b8), 7), max255);
                            if (texHasAlpha)
                                a8 = _mm256_min_epi32(_mm256_srli_epi32(_mm256_mullo_epi16(ta, a8), 7), max255);
                        }
                    }

                    if constexpr (HasFge)
                    {
                        const __m256i fog8 = constFog ? fogConst8 : gsAvx2ClampU8(_mm256_cvttps_epi32(fogVec));
                        const __m256i invFog8 = constFog ? invFogConst8 : _mm256_sub_epi32(max255, fog8);
                        r8 = _mm256_add_epi32(_mm256_srli_epi32(_mm256_mullo_epi16(fog8, r8), 8),
                                              _mm256_srli_epi32(_mm256_mullo_epi16(invFog8, fRVec), 8));
                        g8 = _mm256_add_epi32(_mm256_srli_epi32(_mm256_mullo_epi16(fog8, g8), 8),
                                              _mm256_srli_epi32(_mm256_mullo_epi16(invFog8, fGVec), 8));
                        b8 = _mm256_add_epi32(_mm256_srli_epi32(_mm256_mullo_epi16(fog8, b8), 8),
                                              _mm256_srli_epi32(_mm256_mullo_epi16(invFog8, fBVec), 8));
                    }

                    __m256i fbWriteMask = zPassVec;
                    __m256i zWriteMask = zPassVec;
                    __m256i preserveAlphaMask = _mm256_setzero_si256();
                    if constexpr (HasAte)
                    {
                        const __m256i atePassVec = gsAvx2AlphaTestMask8(a8, atst, aref);
                        if (afail == 0u)
                        {
                            fbWriteMask = _mm256_and_si256(zPassVec, atePassVec);
                            zWriteMask = fbWriteMask;
                            if (_mm256_movemask_ps(_mm256_castsi256_ps(fbWriteMask)) == 0)
                                break;
                        }
                        else if (afail == 2u)
                        {
                            fbWriteMask = _mm256_and_si256(zPassVec, atePassVec);
                        }
                        else
                        {
                            zWriteMask = _mm256_and_si256(zPassVec, atePassVec);
                            if (afail == 3u)
                                preserveAlphaMask = _mm256_andnot_si256(atePassVec, zPassVec);
                        }
                    }

                    const int fbWriteInt = _mm256_movemask_ps(_mm256_castsi256_ps(fbWriteMask));
                    if (fbWriteInt != 0 && (!HasMasks || fbmsk != 0xFFFFFFFFu))
                    {
                        const u32 fbBaseIdx = (((fbPageRow + (static_cast<u32>(bx) >> 6u)) << 11u) + fbRowTbl[bx & 63]) & 0xFFFFFu;
                        const bool needOldFb = HasAbe || (fbWriteInt != 0xFF) || (HasAte && afail == 3u) || (HasMasks && fbmsk != 0u);
                        const __m256i oldFb8 = needOldFb ? gsLoadBlock8(vram32 + fbBaseIdx) : _mm256_setzero_si256();
                        __m256i pixel8;
                        if constexpr (HasAbe)
                        {
                            if (stdAlphaBlend)
                                pixel8 = gsAvx2StdBlend8(r8, g8, b8, a8, oldFb8, static_cast<int>(csel), alphaFix);
                            else
                                pixel8 = gsAvx2GenBlend8(r8, g8, b8, a8, oldFb8, asel, bsel, csel, dsel, alphaFix);
                        }
                        else
                        {
                            pixel8 = _mm256_or_si256(
                                _mm256_or_si256(r8, _mm256_slli_epi32(g8, 8)),
                                _mm256_or_si256(_mm256_slli_epi32(b8, 16), _mm256_slli_epi32(a8, 24)));
                        }
                        if (fbaBit)
                            pixel8 = _mm256_or_si256(pixel8, fbaOrVec);
                        if constexpr (HasMasks)
                        {
                            if (fbmsk != 0u)
                            {
                                pixel8 = _mm256_or_si256(
                                    _mm256_andnot_si256(fbmskVec, pixel8),
                                    _mm256_and_si256(oldFb8, fbmskVec));
                            }
                        }
                        if constexpr (HasAte)
                        {
                            if (afail == 3u)
                            {
                                const __m256i keepAlphaPix = _mm256_or_si256(
                                    _mm256_and_si256(pixel8, maskZ24),
                                    _mm256_and_si256(oldFb8, maskTopByte));
                                pixel8 = _mm256_blendv_epi8(pixel8, keepAlphaPix, preserveAlphaMask);
                            }
                        }
                        if (fbWriteInt != 0xFF)
                            pixel8 = _mm256_blendv_epi8(oldFb8, pixel8, fbWriteMask);
                        gsStoreBlock8(vram32 + fbBaseIdx, pixel8);
                    }

                    if (doZWrite)
                    {
                        const int zWriteInt = _mm256_movemask_ps(_mm256_castsi256_ps(zWriteMask));
                        if (zWriteInt != 0)
                        {
                            if (!doZTest && (fastZ24 || zWriteInt != 0xFF))
                                oldZ8 = gsLoadBlock8(vram32 + zBaseIdx);
                            const __m256i newZ = fastZ24
                                ? _mm256_or_si256(_mm256_and_si256(oldZ8, maskTopByte), _mm256_and_si256(z8, maskZ24))
                                : z8;
                            const __m256i outZ8 = (zWriteInt == 0xFF) ? newZ : _mm256_blendv_epi8(oldZ8, newZ, zWriteMask);
                            gsStoreBlock8(vram32 + zBaseIdx, outZ8);
                        }
                    }
                } while (false);

                if (bx >= bx1)
                    break;
                bx += 8;
                zLo = _mm256_add_pd(zLo, dz8);
                zHi = _mm256_add_pd(zHi, dz8);
                if (effIip)
                {
                    rVec = _mm256_add_ps(rVec, dr8);
                    gVec = _mm256_add_ps(gVec, dg8);
                    bVec = _mm256_add_ps(bVec, db8);
                    aVec = _mm256_add_ps(aVec, da8);
                }
                if (tme)
                {
                    if (effFst)
                    {
                        uVec = _mm256_add_ps(uVec, du8);
                        vVec = _mm256_add_ps(vVec, dv8);
                    }
                    else
                    {
                        sVec = _mm256_add_ps(sVec, ds8);
                        tVec = _mm256_add_ps(tVec, dt8);
                        qVec = _mm256_add_ps(qVec, dq8);
                    }
                }
                if constexpr (HasFge)
                {
                    if (!constFog)
                        fogVec = _mm256_add_ps(fogVec, dfog8);
                }
            }
        }
#endif
    }
}

void GSCpuBackend::DrawTriangle(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const auto &ctx = state.context;
    const uint64_t testReg = ctx.test;
    const uint32_t ztestMethod = (((testReg >> 16) & 1ull) != 0ull) ? static_cast<uint32_t>((testReg >> 17) & 3u) : 1u;
    if (ztestMethod == 0u)
        return; // ZTEST NEVER
    const bool ate = (testReg & 1ull) != 0ull;
    const uint32_t atst = static_cast<uint32_t>((testReg >> 1) & 7u);
    const uint8_t afail = static_cast<uint8_t>((testReg >> 12) & 0x3u);
    if (ate && atst == 0u && afail == 0u)
        return;
    if (ctx.scissor.x1 < 0 || ctx.scissor.y1 < 0 || ctx.scissor.x0 > ctx.scissor.x1 || ctx.scissor.y0 > ctx.scissor.y1)
        return;

    GSVertex v0 = batch.vertices[0];
    GSVertex v1 = batch.vertices[1];
    GSVertex v2 = batch.vertices[2];
    const uint8_t flatR = v2.r;
    const uint8_t flatG = v2.g;
    const uint8_t flatB = v2.b;
    const uint8_t flatA = v2.a;

    const float ofx = static_cast<float>(ctx.xyoffset.ofx) * (1.0f / 16.0f);
    const float ofy = static_cast<float>(ctx.xyoffset.ofy) * (1.0f / 16.0f);

    float fx0 = v0.x - ofx;
    float fy0 = v0.y - ofy;
    float fx1 = v1.x - ofx;
    float fy1 = v1.y - ofy;
    float fx2 = v2.x - ofx;
    float fy2 = v2.y - ofy;

    float denom = (fy1 - fy2) * (fx0 - fx2) + (fx2 - fx1) * (fy0 - fy2);
    if (std::fabs(denom) < 0.001f)
        return;

    const float fMinX = std::min({fx0, fx1, fx2});
    const float fMaxX = std::max({fx0, fx1, fx2});
    const float fMinY = std::min({fy0, fy1, fy2});
    const float fMaxY = std::max({fy0, fy1, fy2});
    if (fMaxX < static_cast<float>(std::max<int>(0, ctx.scissor.x0)) ||
        fMinX > static_cast<float>(ctx.scissor.x1) + 1.0f ||
        fMaxY < static_cast<float>(std::max<int>(0, ctx.scissor.y0)) ||
        fMinY > static_cast<float>(ctx.scissor.y1) + 1.0f)
        return;

    int minX = static_cast<int>(std::ceil(fMinX - 0.5f - 1.0e-4f));
    int maxX = static_cast<int>(std::floor(fMaxX - 0.5f + 1.0e-4f));
    int minY = static_cast<int>(std::ceil(fMinY - 0.5f - 1.0e-4f));
    int maxY = static_cast<int>(std::floor(fMaxY - 0.5f + 1.0e-4f));

    if (minX > maxX || minY > maxY)
        return;
    if (maxX < ctx.scissor.x0 || minX > ctx.scissor.x1 || maxY < ctx.scissor.y0 || minY > ctx.scissor.y1)
        return;

    if (denom < 0.0f)
    {
        std::swap(v1, v2);
        std::swap(fx1, fx2);
        std::swap(fy1, fy2);
        denom = -denom;
    }

    minX = clampInt(minX, ctx.scissor.x0, ctx.scissor.x1);
    maxX = clampInt(maxX, ctx.scissor.x0, ctx.scissor.x1);
    minY = clampInt(minY, ctx.scissor.y0, ctx.scissor.y1);
    maxY = clampInt(maxY, ctx.scissor.y0, ctx.scissor.y1);

    const int bboxW = maxX - minX + 1;
    const int bboxH = maxY - minY + 1;

    const double invDenomD = 1.0 / static_cast<double>(denom);
    const float a0 = fy1 - fy2, b0 = fx2 - fx1;
    const float a1 = fy2 - fy0, b1 = fx0 - fx2;
    const float a2 = fy0 - fy1, b2 = fx1 - fx0;
    const bool tl0 = (a0 > 0.0f) || (a0 == 0.0f && b0 > 0.0f);
    const bool tl1 = (a1 > 0.0f) || (a1 == 0.0f && b1 > 0.0f);
    const bool tl2 = (a2 > 0.0f) || (a2 == 0.0f && b2 > 0.0f);

    const float invA0 = (std::fabs(a0) > 1.0e-5f) ? (1.0f / a0) : 0.0f;
    const float invA1 = (std::fabs(a1) > 1.0e-5f) ? (1.0f / a1) : 0.0f;
    const float invA2 = (std::fabs(a2) > 1.0e-5f) ? (1.0f / a2) : 0.0f;

    const float startPx = static_cast<float>(minX) + 0.5f;
    const float startPy = static_cast<float>(minY) + 0.5f;
    const float baseE0 = a0 * (startPx - fx2) + b0 * (startPy - fy2);
    const float baseE1 = a1 * (startPx - fx0) + b1 * (startPy - fy0);
    const float baseE2 = a2 * (startPx - fx1) + b2 * (startPy - fy1);

    // Hoist framebuffer, depth, alpha-test, and blend state out of the inner pixel loop.
    const u32 fbp = GSInternal::framePageBaseToBlock(ctx.frame.fbp);
    const u32 fbw = std::max<u32>(ctx.frame.fbw, 1u);
    const u32 fpsm = ctx.frame.psm;
    const u32 zbp = GSInternal::framePageBaseToBlock(ctx.zbuf.zbp);
    const u32 zpsm = ctx.zbuf.psm;
    const uint8_t aref = static_cast<uint8_t>((testReg >> 4) & 0xFFu);
    const bool date = ((testReg >> 14) & 1ull) != 0ull && (fpsm == GS_PSM_CT32 || fpsm == GS_PSM_CT16 || fpsm == GS_PSM_CT16S);
    const bool zWriteEnabled = !ctx.zbuf.zmask;
    const bool abe = state.prim.abe;
    const bool pabe = state.pabe;
    const bool fge = state.prim.fge;
    const bool fbaBit = ((ctx.fba & 1ull) != 0ull) && (fpsm != GS_PSM_CT24);
    const u32 fbmsk = ctx.frame.fbmsk;
    const bool fb16 = (bitsPerPixel(fpsm) == 16);
    const bool fb24 = (fpsm == GS_PSM_CT24);
    const uint64_t alphaReg = ctx.alpha;
    const uint8_t asel = static_cast<uint8_t>(alphaReg & 3u);
    const uint8_t bsel = static_cast<uint8_t>((alphaReg >> 2) & 3u);
    const uint8_t csel = static_cast<uint8_t>((alphaReg >> 4) & 3u);
    const uint8_t dsel = static_cast<uint8_t>((alphaReg >> 6) & 3u);
    const uint8_t alphaFix = static_cast<uint8_t>((alphaReg >> 32) & 0xFFu);
    if (ate && afail == 0u && ((atst == 4u && aref == 255u) || (atst == 2u && aref == 0u)))
        return;
    bool alphaSimplePass = (!ate || atst == 1u || (atst == 6u && aref == 0u) || (atst == 5u && aref == 0u) || (atst == 3u && aref == 255u));
    const bool canEarlyZ = !date && (ztestMethod >= 2u);

    const auto readFbFn = m_readVramFuncs[fpsm & 0x3Fu];
    const auto writeFbFn = m_writeVramFuncs[fpsm & 0x3Fu];
    const auto readZFn = m_readVramFuncs[zpsm & 0x3Fu];
    const auto writeZFn = m_writeVramFuncs[zpsm & 0x3Fu];
    uint8_t *const vram = m_vram;
    uint32_t *const vram32 = reinterpret_cast<uint32_t *>(vram);
    const bool fastFb32 = (fpsm == GS_PSM_CT32);
    const bool fastZ32 = (zpsm == GS_PSM_Z24 || zpsm == GS_PSM_Z32);
    const bool fastZ24 = (zpsm == GS_PSM_Z24);

    const uint32_t *cachedTex = nullptr;
    const int texW = state.textureWidth;
    const int texH = state.textureHeight;
    const uint64_t clampReg = ctx.clamp;
    const uint8_t wrapU = static_cast<uint8_t>(clampReg & 0x3u);
    const uint8_t wrapV = static_cast<uint8_t>((clampReg >> 2) & 0x3u);
    const uint16_t minU = static_cast<uint16_t>((clampReg >> 4) & 0x3FFu);
    const uint16_t maxU = static_cast<uint16_t>((clampReg >> 14) & 0x3FFu);
    const uint16_t minV = static_cast<uint16_t>((clampReg >> 24) & 0x3FFu);
    const uint16_t maxV = static_cast<uint16_t>((clampReg >> 34) & 0x3FFu);
    const bool simpleRepeat = (wrapU == 0u && wrapV == 0u && texW > 0 && texH > 0 &&
                               (texW & (texW - 1)) == 0 && (texH & (texH - 1)) == 0);
    const bool simpleClampOrRepeat = (wrapU <= 1u && wrapV <= 1u && texW > 0 && texH > 0 &&
                                      (texW & (texW - 1)) == 0 && (texH & (texH - 1)) == 0);
    int texWShift = 0;
    if (simpleClampOrRepeat)
    {
        while ((1 << texWShift) < texW)
            ++texWShift;
    }
    const int maskW = texW - 1;
    const int maskH = texH - 1;
    const bool tme = state.prim.tme;
    const bool fst = state.prim.fst;
    const bool iip = state.prim.iip;
    const bool effIip = iip && !(v0.r == v2.r && v1.r == v2.r &&
                                 v0.g == v2.g && v1.g == v2.g &&
                                 v0.b == v2.b && v1.b == v2.b &&
                                 v0.a == v2.a && v1.a == v2.a);
    const bool linearFilter = state.linearFilter;
    const float fTexW = static_cast<float>(texW);
    const float fTexH = static_cast<float>(texH);

    if (tme)
    {
        if (ctx.tex0.tbp0 != fbp && texW > 0 && texH > 0 && texW <= 1024 && texH <= 1024)
        {
            cachedTex = getOrDecodeTextureUnlocked(state);
        }
    }

    // Linear screen-space attribute gradients from barycentric basis.
    const double baseW0 = static_cast<double>(baseE0) * invDenomD;
    const double baseW1 = static_cast<double>(baseE1) * invDenomD;
    const double baseW2 = 1.0 - baseW0 - baseW1;
    const double dw0_dx = static_cast<double>(a0) * invDenomD;
    const double dw1_dx = static_cast<double>(a1) * invDenomD;
    const double dw0_dy = static_cast<double>(b0) * invDenomD;
    const double dw1_dy = static_cast<double>(b1) * invDenomD;

    const double zBase = v0.z * baseW0 + v1.z * baseW1 + v2.z * baseW2;
    const double dz_dx = (v0.z - v2.z) * dw0_dx + (v1.z - v2.z) * dw1_dx;
    const double dz_dy = (v0.z - v2.z) * dw0_dy + (v1.z - v2.z) * dw1_dy;

    const float fw0 = static_cast<float>(baseW0), fw1 = static_cast<float>(baseW1), fw2 = static_cast<float>(baseW2);
    const float fdw0_dx = static_cast<float>(dw0_dx), fdw1_dx = static_cast<float>(dw1_dx);
    const float fdw0_dy = static_cast<float>(dw0_dy), fdw1_dy = static_cast<float>(dw1_dy);

    float rBase = 0.0f, dr_dx = 0.0f, dr_dy = 0.0f;
    float gBase = 0.0f, dg_dx = 0.0f, dg_dy = 0.0f;
    float bBase = 0.0f, db_dx = 0.0f, db_dy = 0.0f;
    float aBase = 0.0f, da_dx = 0.0f, da_dy = 0.0f;
    if (effIip)
    {
        const float r0 = static_cast<float>(v0.r), r1 = static_cast<float>(v1.r), r2 = static_cast<float>(v2.r);
        const float g0 = static_cast<float>(v0.g), g1 = static_cast<float>(v1.g), g2 = static_cast<float>(v2.g);
        const float b0c = static_cast<float>(v0.b), b1c = static_cast<float>(v1.b), b2c = static_cast<float>(v2.b);
        const float a0c = static_cast<float>(v0.a), a1c = static_cast<float>(v1.a), a2c = static_cast<float>(v2.a);
        rBase = r0 * fw0 + r1 * fw1 + r2 * fw2;
        dr_dx = (r0 - r2) * fdw0_dx + (r1 - r2) * fdw1_dx;
        dr_dy = (r0 - r2) * fdw0_dy + (r1 - r2) * fdw1_dy;
        gBase = g0 * fw0 + g1 * fw1 + g2 * fw2;
        dg_dx = (g0 - g2) * fdw0_dx + (g1 - g2) * fdw1_dx;
        dg_dy = (g0 - g2) * fdw0_dy + (g1 - g2) * fdw1_dy;
        bBase = b0c * fw0 + b1c * fw1 + b2c * fw2;
        db_dx = (b0c - b2c) * fdw0_dx + (b1c - b2c) * fdw1_dx;
        db_dy = (b0c - b2c) * fdw0_dy + (b1c - b2c) * fdw1_dy;
        aBase = a0c * fw0 + a1c * fw1 + a2c * fw2;
        da_dx = (a0c - a2c) * fdw0_dx + (a1c - a2c) * fdw1_dx;
        da_dy = (a0c - a2c) * fdw0_dy + (a1c - a2c) * fdw1_dy;
    }

    float uBase = 0.0f, du_dx = 0.0f, du_dy = 0.0f;
    float vBase = 0.0f, dv_dx = 0.0f, dv_dy = 0.0f;
    float sBase = 0.0f, ds_dx = 0.0f, ds_dy = 0.0f;
    float tBase = 0.0f, dt_dx = 0.0f, dt_dy = 0.0f;
    float qBase = 1.0f, dq_dx = 0.0f, dq_dy = 0.0f;
    if (tme)
    {
        if (fst)
        {
            const float u0c = static_cast<float>(v0.u), u1c = static_cast<float>(v1.u), u2c = static_cast<float>(v2.u);
            const float v0c = static_cast<float>(v0.v), v1c = static_cast<float>(v1.v), v2c = static_cast<float>(v2.v);
            const float uvScale = cachedTex ? (1.0f / 16.0f) : 1.0f;
            uBase = (u0c * fw0 + u1c * fw1 + u2c * fw2) * uvScale;
            du_dx = ((u0c - u2c) * fdw0_dx + (u1c - u2c) * fdw1_dx) * uvScale;
            du_dy = ((u0c - u2c) * fdw0_dy + (u1c - u2c) * fdw1_dy) * uvScale;
            vBase = (v0c * fw0 + v1c * fw1 + v2c * fw2) * uvScale;
            dv_dx = ((v0c - v2c) * fdw0_dx + (v1c - v2c) * fdw1_dx) * uvScale;
            dv_dy = ((v0c - v2c) * fdw0_dy + (v1c - v2c) * fdw1_dy) * uvScale;
        }
        else
        {
            const float sxScale = cachedTex ? fTexW : 1.0f;
            const float syScale = cachedTex ? fTexH : 1.0f;
            sBase = (v0.s * fw0 + v1.s * fw1 + v2.s * fw2) * sxScale;
            ds_dx = ((v0.s - v2.s) * fdw0_dx + (v1.s - v2.s) * fdw1_dx) * sxScale;
            ds_dy = ((v0.s - v2.s) * fdw0_dy + (v1.s - v2.s) * fdw1_dy) * sxScale;
            tBase = (v0.t * fw0 + v1.t * fw1 + v2.t * fw2) * syScale;
            dt_dx = ((v0.t - v2.t) * fdw0_dx + (v1.t - v2.t) * fdw1_dx) * syScale;
            dt_dy = ((v0.t - v2.t) * fdw0_dy + (v1.t - v2.t) * fdw1_dy) * syScale;
            qBase = v0.q * fw0 + v1.q * fw1 + v2.q * fw2;
            dq_dx = (v0.q - v2.q) * fdw0_dx + (v1.q - v2.q) * fdw1_dx;
            dq_dy = (v0.q - v2.q) * fdw0_dy + (v1.q - v2.q) * fdw1_dy;
        }
    }

    const bool constFog = fge && (v0.fog == v2.fog && v1.fog == v2.fog);
    const uint32_t flatFog = v2.fog;
    float fogBase = 0.0f, dfog_dx = 0.0f, dfog_dy = 0.0f;
    if (fge && !constFog)
    {
        const float f0c = static_cast<float>(v0.fog), f1c = static_cast<float>(v1.fog), f2c = static_cast<float>(v2.fog);
        fogBase = f0c * fw0 + f1c * fw1 + f2c * fw2;
        dfog_dx = (f0c - f2c) * fdw0_dx + (f1c - f2c) * fdw1_dx;
        dfog_dy = (f0c - f2c) * fdw0_dy + (f1c - f2c) * fdw1_dy;
    }

    const bool constQ = (tme && !fst && dq_dx == 0.0f && dq_dy == 0.0f);
    if (constQ)
    {
        const float invQConst = 1.0f / fabsQ(qBase);
        uBase = sBase * invQConst;
        du_dx = ds_dx * invQConst;
        du_dy = ds_dy * invQConst;
        vBase = tBase * invQConst;
        dv_dx = dt_dx * invQConst;
        dv_dy = dt_dy * invQConst;
    }
    const bool effFst = fst || constQ;

    const bool canParallel = (cachedTex != nullptr || !tme) && (bboxH >= 32) && (bboxW * bboxH >= 16384) && (denom >= 16384.0f);
    const bool fastStandard32 = !date && !pabe && fastFb32 && fastZ32 && (cachedTex != nullptr || !tme);
    const bool identityTex = tme && ((ctx.tex0.tfx == 1u && ctx.tex0.tcc != 0u) ||
                                     (!effIip && flatR == 128u && flatG == 128u && flatB == 128u &&
                                      ctx.tex0.tfx == 0u && ctx.tex0.tcc != 0u && flatA == 128u));
    const bool modulateTex = tme && (ctx.tex0.tfx == 0u);
    const bool texHasAlpha = (ctx.tex0.tcc != 0u);
    if (!alphaSimplePass && !effIip && (!tme || (!texHasAlpha && ctx.tex0.tfx <= 1u)))
    {
        if (passesAlphaTestFast(atst, aref, flatA))
            alphaSimplePass = true;
        else if (afail == 0u)
            return;
    }
    const bool stdAlphaBlend = (asel == 0u && bsel == 1u && dsel == 1u);
    const bool hasAteCheck = !alphaSimplePass;
    bool effAbe = abe;
    bool effHasAteCheck = hasAteCheck;
    if (fastStandard32 && (effAbe || effHasAteCheck))
    {
        const bool vertAIs128 = effIip
            ? (da_dx == 0.0f && da_dy == 0.0f && aBase == 128.0f)
            : (flatA == 128u);
        uint8_t texAlphaKind = 0u;
        if (tme && texHasAlpha && cachedTex != nullptr && m_lastDecodedTexIdx < kDecodedTexCacheSize)
        {
            const DecodedTexEntry &dte = m_decodedTexCache[m_lastDecodedTexIdx];
            if (dte.valid && dte.pixels.data() == cachedTex)
            {
                texAlphaKind = classifyTexAlphaKind(
                    this, m_lastDecodedTexIdx, cachedTex, dte.pixels.size(),
                    dte.hash64, dte.key.texGen, dte.key.clutHash);
            }
        }
        bool allPxA128 = false;
        bool cutoutSurvivingPxA128 = false;
        if (!tme || (!texHasAlpha && ctx.tex0.tfx <= 1u))
        {
            allPxA128 = vertAIs128;
        }
        else if (tme && texHasAlpha)
        {
            const bool a128Ok = (ctx.tex0.tfx == 1u) || (ctx.tex0.tfx == 0u && vertAIs128);
            if (a128Ok)
            {
                if (texAlphaKind == 1u)
                {
                    allPxA128 = true;
                }
                else if (!linearFilter && texAlphaKind == 2u && ate && afail == 0u &&
                         !passesAlphaTestFast(atst, aref, 0u) && passesAlphaTestFast(atst, aref, 128u))
                {
                    cutoutSurvivingPxA128 = true;
                }
            }
        }
        if (allPxA128 && effHasAteCheck && passesAlphaTestFast(atst, aref, 128u))
            effHasAteCheck = false;
        if (effAbe && stdAlphaBlend)
        {
            if ((csel == 2u && alphaFix == 0x80u) || (csel == 0u && (allPxA128 || cutoutSurvivingPxA128)))
                effAbe = false;
        }
    }
    const bool hasMasks = (fbmsk != 0u) || !zWriteEnabled || (ztestMethod < 2u);
    const uint32_t fastMode = (effHasAteCheck ? 8u : 0u) | (fge ? 4u : 0u) | (effAbe ? 2u : 0u) | (hasMasks ? 1u : 0u);
    const uint32_t fogR = state.fogR;
    const uint32_t fogG = state.fogG;
    const uint32_t fogB = state.fogB;

    auto wrapCoordInline = [](int coord, int size, uint8_t mode, uint16_t rmin, uint16_t rmax) -> int
    {
        return wrapCoordTri(coord, size, mode, rmin, rmax);
    };

    auto sampleCachedCoord = [&](float texUf, float texVf) -> uint32_t
    {
        if (!linearFilter)
        {
            int su = static_cast<int>(texUf);
            int sv = static_cast<int>(texVf);
            if (simpleRepeat)
                return cachedTex[(sv & maskH) * texW + (su & maskW)];
            su = wrapCoordInline(su, texW, wrapU, minU, maxU);
            sv = wrapCoordInline(sv, texH, wrapV, minV, maxV);
            return cachedTex[sv * texW + su];
        }
        const float su = texUf - 0.5f;
        const float sv = texVf - 0.5f;
        const int u0 = fastFloor(su);
        const int v0 = fastFloor(sv);
        const int fx8 = static_cast<int>((su - static_cast<float>(u0)) * 256.0f);
        const int fy8 = static_cast<int>((sv - static_cast<float>(v0)) * 256.0f);
        const int ifx8 = 256 - fx8;
        const int ify8 = 256 - fy8;
        const int w00 = (ifx8 * ify8) >> 8;
        const int w10 = (fx8 * ify8) >> 8;
        const int w01 = (ifx8 * fy8) >> 8;
        const int w11 = 256 - w00 - w10 - w01;
        uint32_t c00, c10, c01, c11;
        if (simpleRepeat)
        {
            const int ru0 = u0 & maskW, ru1 = (u0 + 1) & maskW;
            const int rv0 = (v0 & maskH) * texW, rv1 = ((v0 + 1) & maskH) * texW;
            c00 = cachedTex[rv0 + ru0];
            c10 = cachedTex[rv0 + ru1];
            c01 = cachedTex[rv1 + ru0];
            c11 = cachedTex[rv1 + ru1];
        }
        else
        {
            const int ru0 = wrapCoordInline(u0, texW, wrapU, minU, maxU);
            const int ru1 = wrapCoordInline(u0 + 1, texW, wrapU, minU, maxU);
            const int rv0 = wrapCoordInline(v0, texH, wrapV, minV, maxV) * texW;
            const int rv1 = wrapCoordInline(v0 + 1, texH, wrapV, minV, maxV) * texW;
            c00 = cachedTex[rv0 + ru0];
            c10 = cachedTex[rv0 + ru1];
            c01 = cachedTex[rv1 + ru0];
            c11 = cachedTex[rv1 + ru1];
        }
        const uint32_t rb = (((c00 & 0x00FF00FFu) * w00 + (c10 & 0x00FF00FFu) * w10 +
                              (c01 & 0x00FF00FFu) * w01 + (c11 & 0x00FF00FFu) * w11) >> 8) & 0x00FF00FFu;
        const uint32_t ga = ((((c00 >> 8) & 0x00FF00FFu) * w00 + ((c10 >> 8) & 0x00FF00FFu) * w10 +
                              ((c01 >> 8) & 0x00FF00FFu) * w01 + ((c11 >> 8) & 0x00FF00FFu) * w11)) & 0xFF00FF00u;
        return rb | ga;
    };

    static const bool s_profTriDet = isEnvFlagEnabled("DOTHACK_PROFILE");
    auto incTriStat = [](std::atomic<uint64_t> &ctr, uint64_t delta = 1u)
    {
        ctr.store(ctr.load(std::memory_order_relaxed) + delta, std::memory_order_relaxed);
    };
    if (s_profTriDet)
    {
        const int area = bboxW * bboxH;
        if (area < 128) incTriStat(g_profTriSmall);
        else if (area < 2048) incTriStat(g_profTriMed);
        else incTriStat(g_profTriLarge);
        if (effAbe) incTriStat(g_profTriAbe);
        if (iip) incTriStat(g_profTriIip);
        if (!fastStandard32)
        {
            if (ate && atst != 1u) incTriStat(g_profTriAteFail);
            if (ztestMethod < 2u) incTriStat(g_profTriZTestLt2);
            if (date) incTriStat(g_profTriDate);
            if (fge) incTriStat(g_profTriFge);
            if (pabe) incTriStat(g_profTriPabe);
            if (fbaBit) incTriStat(g_profTriFba);
            if (fbmsk != 0u) incTriStat(g_profTriFbmsk);
            if (!fastFb32) incTriStat(g_profTriNotFb32);
            if (!fastZ32) incTriStat(g_profTriNotZ32);
            if (!zWriteEnabled) incTriStat(g_profTriZmsk);
            if (tme && cachedTex == nullptr)
            {
                incTriStat(g_profTriNoCachedTex);
                if (ctx.tex0.tbp0 == fbp) incTriStat(g_profTriTexEqFb);
            }
        }
    }
    const auto triLoopT0 = s_profTriDet ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (fastStandard32)
    {
        TriFastRowCtx rc{};
        rc.minX = minX; rc.maxX = maxX; rc.minY = minY;
        rc.baseE0 = baseE0; rc.baseE1 = baseE1; rc.baseE2 = baseE2;
        rc.a0 = a0; rc.b0 = b0; rc.invA0 = invA0;
        rc.a1 = a1; rc.b1 = b1; rc.invA1 = invA1;
        rc.a2 = a2; rc.b2 = b2; rc.invA2 = invA2;
        rc.tl0 = tl0; rc.tl1 = tl1; rc.tl2 = tl2;
        rc.zBase = zBase; rc.dz_dx = dz_dx; rc.dz_dy = dz_dy;
        rc.rBase = rBase; rc.dr_dx = dr_dx; rc.dr_dy = dr_dy;
        rc.gBase = gBase; rc.dg_dx = dg_dx; rc.dg_dy = dg_dy;
        rc.bBase = bBase; rc.db_dx = db_dx; rc.db_dy = db_dy;
        rc.aBase = aBase; rc.da_dx = da_dx; rc.da_dy = da_dy;
        rc.uBase = uBase; rc.du_dx = du_dx; rc.du_dy = du_dy;
        rc.vBase = vBase; rc.dv_dx = dv_dx; rc.dv_dy = dv_dy;
        rc.sBase = sBase; rc.ds_dx = ds_dx; rc.ds_dy = ds_dy;
        rc.tBase = tBase; rc.dt_dx = dt_dx; rc.dt_dy = dt_dy;
        rc.qBase = qBase; rc.dq_dx = dq_dx; rc.dq_dy = dq_dy;
        rc.fogBase = fogBase; rc.dfog_dx = dfog_dx; rc.dfog_dy = dfog_dy;
        rc.vram32 = vram32;
        rc.cachedTex = cachedTex;
        rc.tex0 = ctx.tex0;
        rc.fbp = fbp; rc.fbw = fbw; rc.zbp = zbp;
        rc.fbmsk = fbmsk; rc.ztestMethod = ztestMethod; rc.atst = atst;
        rc.texW = texW; rc.texH = texH; rc.texWShift = texWShift; rc.maskW = maskW; rc.maskH = maskH;
        rc.minU = minU; rc.maxU = maxU; rc.minV = minV; rc.maxV = maxV;
        rc.wrapU = wrapU; rc.wrapV = wrapV;
        rc.aref = aref; rc.afail = afail;
        rc.asel = asel; rc.bsel = bsel; rc.csel = csel; rc.dsel = dsel; rc.alphaFix = alphaFix;
        rc.flatR = flatR; rc.flatG = flatG; rc.flatB = flatB; rc.flatA = flatA;
        rc.fogR = fogR; rc.fogG = fogG; rc.fogB = fogB; rc.flatFog = flatFog;
        rc.fastZ24 = fastZ24; rc.zWriteEnabled = zWriteEnabled;
        rc.tme = tme; rc.effFst = effFst; rc.effIip = effIip;
        rc.identityTex = identityTex; rc.modulateTex = modulateTex; rc.texHasAlpha = texHasAlpha;
        rc.simpleRepeat = simpleRepeat; rc.simpleClampOrRepeat = simpleClampOrRepeat;
        rc.clampU = (wrapU == 1u); rc.clampV = (wrapV == 1u); rc.linearFilter = linearFilter;
        rc.constFog = constFog; rc.stdAlphaBlend = stdAlphaBlend; rc.fbaBit = fbaBit;

        auto dispatchFast32 = [&](auto ateTag, auto fgeTag, auto abeTag, auto maskTag)
        {
            constexpr bool HA = decltype(ateTag)::value;
            constexpr bool HF = decltype(fgeTag)::value;
            constexpr bool HB = decltype(abeTag)::value;
            constexpr bool HM = decltype(maskTag)::value;
            if (canParallel)
                getGsRowPool().parallelForRows(minY, maxY, [&](int ys, int ye) { drawTriFast32Rows<HA, HF, HB, HM>(rc, ys, ye); });
            else
                drawTriFast32Rows<HA, HF, HB, HM>(rc, minY, maxY);
        };
        switch (fastMode)
        {
        case 0u:  dispatchFast32(std::false_type{}, std::false_type{}, std::false_type{}, std::false_type{}); break;
        case 1u:  dispatchFast32(std::false_type{}, std::false_type{}, std::false_type{}, std::true_type{});  break;
        case 2u:  dispatchFast32(std::false_type{}, std::false_type{}, std::true_type{},  std::false_type{}); break;
        case 3u:  dispatchFast32(std::false_type{}, std::false_type{}, std::true_type{},  std::true_type{});  break;
        case 4u:  dispatchFast32(std::false_type{}, std::true_type{},  std::false_type{}, std::false_type{}); break;
        case 5u:  dispatchFast32(std::false_type{}, std::true_type{},  std::false_type{}, std::true_type{});  break;
        case 6u:  dispatchFast32(std::false_type{}, std::true_type{},  std::true_type{},  std::false_type{}); break;
        case 7u:  dispatchFast32(std::false_type{}, std::true_type{},  std::true_type{},  std::true_type{});  break;
        case 8u:  dispatchFast32(std::true_type{},  std::false_type{}, std::false_type{}, std::false_type{}); break;
        case 9u:  dispatchFast32(std::true_type{},  std::false_type{}, std::false_type{}, std::true_type{});  break;
        case 10u: dispatchFast32(std::true_type{},  std::false_type{}, std::true_type{},  std::false_type{}); break;
        case 11u: dispatchFast32(std::true_type{},  std::false_type{}, std::true_type{},  std::true_type{});  break;
        case 12u: dispatchFast32(std::true_type{},  std::true_type{},  std::false_type{}, std::false_type{}); break;
        case 13u: dispatchFast32(std::true_type{},  std::true_type{},  std::false_type{}, std::true_type{});  break;
        case 14u: dispatchFast32(std::true_type{},  std::true_type{},  std::true_type{},  std::false_type{}); break;
        case 15u: dispatchFast32(std::true_type{},  std::true_type{},  std::true_type{},  std::true_type{});  break;
        }
    }
    else
    {
    auto drawTriRows = [&](int yStart, int yEnd)
    {
    for (int y = yStart; y <= yEnd; ++y)
    {
        const u16 *const fbRowTbl = fastFb32 ? GSMem::GetPageTableRowC32(fbp, static_cast<u32>(y)) : nullptr;
        const u32 fbPageRow = (fbp >> 5) + (static_cast<u32>(y) >> 5) * fbw;
        const u16 *const zRowTbl = fastZ32 ? GSMem::GetPageTableRowZ32(zbp, static_cast<u32>(y)) : nullptr;
        const u32 zPageRow = (zbp >> 5) + (static_cast<u32>(y) >> 5) * fbw;
        const float dy = static_cast<float>(y - minY);
        const float e0 = baseE0 + dy * b0;
        const float e1 = baseE1 + dy * b1;
        const float e2 = baseE2 + dy * b2;

        if (a0 == 0.0f && (tl0 ? (e0 < 0.0f) : (e0 <= 0.0f))) continue;
        if (a1 == 0.0f && (tl1 ? (e1 < 0.0f) : (e1 <= 0.0f))) continue;
        if (a2 == 0.0f && (tl2 ? (e2 < 0.0f) : (e2 <= 0.0f))) continue;

        int rowX0 = minX;
        int rowX1 = maxX;
        auto clipEdgeSpan = [&](float rowE, float a, float invA, bool tl)
        {
            if (a > 0.0f)
            {
                const int sMax = rowX1 - minX;
                if (sMax < 0) { rowX0 = rowX1 + 1; return; }
                const float endVal = rowE + static_cast<float>(sMax) * a;
                if (tl ? (endVal < 0.0f) : (endVal <= 0.0f)) { rowX0 = rowX1 + 1; return; }
                int s = rowX0 - minX;
                const float startVal = rowE + static_cast<float>(s) * a;
                if (tl ? (startVal < 0.0f) : (startVal <= 0.0f))
                {
                    if (invA > 0.0f)
                    {
                        const float t = (-rowE) * invA;
                        if (t > 1.0f)
                        {
                            const int est = (t < static_cast<float>(sMax + 2)) ? (static_cast<int>(t) - 1) : sMax;
                            if (est > s) s = est;
                        }
                    }
                    while (s <= sMax)
                    {
                        const float v = rowE + static_cast<float>(s) * a;
                        if (tl ? (v >= 0.0f) : (v > 0.0f)) break;
                        ++s;
                    }
                    rowX0 = minX + s;
                }
            }
            else if (a < 0.0f)
            {
                const int sMin = rowX0 - minX;
                const float startVal = rowE + static_cast<float>(sMin) * a;
                if (tl ? (startVal < 0.0f) : (startVal <= 0.0f)) { rowX0 = rowX1 + 1; return; }
                int s1 = rowX1 - minX;
                const float endVal = rowE + static_cast<float>(s1) * a;
                if (tl ? (endVal < 0.0f) : (endVal <= 0.0f))
                {
                    if (invA < 0.0f)
                    {
                        const float t = (-rowE) * invA;
                        if (t < static_cast<float>(s1))
                        {
                            const int est = (t > -1.0f) ? (static_cast<int>(t) + 2) : (sMin - 1);
                            if (est < s1) s1 = est;
                        }
                    }
                    while (s1 >= sMin)
                    {
                        const float v = rowE + static_cast<float>(s1) * a;
                        if (tl ? (v >= 0.0f) : (v > 0.0f)) break;
                        --s1;
                    }
                    rowX1 = minX + s1;
                }
            }
        };
        clipEdgeSpan(e0, a0, invA0, tl0);
        if (rowX0 <= rowX1) clipEdgeSpan(e1, a1, invA1, tl1);
        if (rowX0 <= rowX1) clipEdgeSpan(e2, a2, invA2, tl2);
        if (rowX0 > rowX1)
            continue;

        const int stepX = rowX0 - minX;
        const float fStepX = static_cast<float>(stepX);

        double zCur = zBase + static_cast<double>(y - minY) * dz_dy + static_cast<double>(stepX) * dz_dx;
        float rCur = effIip ? (rBase + dy * dr_dy + fStepX * dr_dx) : 0.0f;
        float gCur = effIip ? (gBase + dy * dg_dy + fStepX * dg_dx) : 0.0f;
        float bCur = effIip ? (bBase + dy * db_dy + fStepX * db_dx) : 0.0f;
        float aCur = effIip ? (aBase + dy * da_dy + fStepX * da_dx) : 0.0f;
        float uCur = (tme && effFst) ? (uBase + dy * du_dy + fStepX * du_dx) : 0.0f;
        float vCur = (tme && effFst) ? (vBase + dy * dv_dy + fStepX * dv_dx) : 0.0f;
        float sCur = (tme && !effFst) ? (sBase + dy * ds_dy + fStepX * ds_dx) : 0.0f;
        float tCur = (tme && !effFst) ? (tBase + dy * dt_dy + fStepX * dt_dx) : 0.0f;
        float qCur = (tme && !effFst) ? (qBase + dy * dq_dy + fStepX * dq_dx) : 1.0f;
        float fogCur = (fge && !constFog) ? (fogBase + dy * dfog_dy + fStepX * dfog_dx) : 0.0f;

        for (int x = rowX0; x <= rowX1; ++x, zCur += dz_dx,
                 rCur += dr_dx, gCur += dg_dx, bCur += db_dx, aCur += da_dx,
                 uCur += du_dx, vCur += dv_dx, sCur += ds_dx, tCur += dt_dx, qCur += dq_dx, fogCur += dfog_dx)
        {

            const u32 z = static_cast<u32>(std::max(0.0, zCur) + 0.5);

            // Early-Z rejection when alpha test always passes and DATE is off.
            u32 zWordIdx = 0u;
            if (fastZ32)
                zWordIdx = (((zPageRow + (static_cast<u32>(x) >> 6)) << 11) + zRowTbl[x & 63]) & 0xFFFFFu;

            if (canEarlyZ)
            {
                const uint32_t storedZ = fastZ32 ? (fastZ24 ? (vram32[zWordIdx] & 0x00FFFFFFu) : vram32[zWordIdx])
                                                 : readZFn(vram, zbp, fbw, x, y);
                if (ztestMethod == 2u ? (z < storedZ) : (z <= storedZ))
                    continue;
            }

            uint8_t r, g, b, a;
            if (effIip)
            {
                r = clampU8(static_cast<int>(rCur));
                g = clampU8(static_cast<int>(gCur));
                b = clampU8(static_cast<int>(bCur));
                a = clampU8(static_cast<int>(aCur));
            }
            else
            {
                r = flatR;
                g = flatG;
                b = flatB;
                a = flatA;
            }

            if (tme)
            {
                uint32_t texel;
                if (cachedTex)
                {
                    if (fst)
                    {
                        texel = sampleCachedCoord(uCur, vCur);
                    }
                    else
                    {
                        const float invQ = 1.0f / fabsQ(qCur);
                        texel = sampleCachedCoord(sCur * invQ, tCur * invQ);
                    }
                }
                else if (fst)
                {
                    const uint16_t iu = static_cast<uint16_t>(std::max(0.0f, uCur));
                    const uint16_t iv = static_cast<uint16_t>(std::max(0.0f, vCur));
                    texel = SampleTexture(state, 0.0f, 0.0f, 1.0f, iu, iv);
                }
                else
                {
                    texel = SampleTexture(state, sCur, tCur, qCur, 0u, 0u);
                }

                const uint8_t tr = static_cast<uint8_t>(texel & 0xFF);
                const uint8_t tg = static_cast<uint8_t>((texel >> 8) & 0xFF);
                const uint8_t tb = static_cast<uint8_t>((texel >> 16) & 0xFF);
                const uint8_t ta = static_cast<uint8_t>((texel >> 24) & 0xFF);

                const TextureCombineResult color = combineTexture(ctx.tex0, r, g, b, a, tr, tg, tb, ta);
                r = color.r;
                g = color.g;
                b = color.b;
                a = color.a;
            }

            if (fge)
            {
                const uint32_t fog = constFog ? flatFog : clampU8(static_cast<int>(fogCur));
                const uint32_t invFog = 255u - fog;
                r = static_cast<uint8_t>(((fog * r) >> 8) + ((invFog * state.fogR) >> 8));
                g = static_cast<uint8_t>(((fog * g) >> 8) + ((invFog * state.fogG) >> 8));
                b = static_cast<uint8_t>(((fog * b) >> 8) + ((invFog * state.fogB) >> 8));
            }

            PixelWriteMask writeMask{true, true, true};
            if (!alphaSimplePass)
            {
                bool pass = true;
                switch (atst)
                {
                case 0: pass = false; break;
                case 2: pass = a < aref; break;
                case 3: pass = a <= aref; break;
                case 4: pass = a == aref; break;
                case 5: pass = a >= aref; break;
                case 6: pass = a > aref; break;
                case 7: pass = a != aref; break;
                default: pass = true; break;
                }
                if (!pass)
                {
                    if (afail == 0u)
                        continue;
                    writeMask = classifyAlphaTest(testReg, a, static_cast<uint8_t>(fpsm));
                    if (!writeMask.writesAnything())
                        continue;
                }
            }

            const bool preserveDstAlpha = writeMask.writeRgb && !writeMask.writeAlpha && fpsm == GS_PSM_CT32;
            const bool frmw = date || (writeMask.writesFramebuffer() && (fbmsk != 0u || abe || preserveDstAlpha));

            u32 fbWordIdx = 0u;
            if (fastFb32 && (frmw || writeMask.writesFramebuffer()))
                fbWordIdx = (((fbPageRow + (static_cast<u32>(x) >> 6)) << 11) + fbRowTbl[x & 63]) & 0xFFFFFu;

            u32 rawFb = 0u;
            u32 fbrgba = 0u;
            if (frmw)
            {
                rawFb = fastFb32 ? vram32[fbWordIdx] : readFbFn(vram, fbp, fbw, x, y);
                fbrgba = fb16 ? Rgba5551ToRgba8888(static_cast<u16>(rawFb)) : (fb24 ? (rawFb | 0x80000000u) : rawFb);
            }

            if (date && !passesDestinationAlphaTest(testReg, static_cast<uint8_t>(fpsm), rawFb))
                continue;

            if (!canEarlyZ && ztestMethod >= 2u)
            {
                const uint32_t storedZ = fastZ32 ? (fastZ24 ? (vram32[zWordIdx] & 0x00FFFFFFu) : vram32[zWordIdx])
                                                 : readZFn(vram, zbp, fbw, x, y);
                if (ztestMethod == 2u ? (z < storedZ) : (z <= storedZ))
                    continue;
            }

            if (writeMask.writesFramebuffer())
            {
                if (abe && !(pabe && (a & 0x80u) == 0u))
                {
                    const int dr = static_cast<int>(fbrgba & 0xFFu);
                    const int dg = static_cast<int>((fbrgba >> 8) & 0xFFu);
                    const int db = static_cast<int>((fbrgba >> 16) & 0xFFu);
                    const int da = static_cast<int>((fbrgba >> 24) & 0xFFu);
                    const int cAlpha = (csel == 0u) ? static_cast<int>(a) : (csel == 1u ? da : static_cast<int>(alphaFix));
                    auto pick = [](uint8_t sel, int cs, int cd) -> int { return sel == 0u ? cs : (sel == 1u ? cd : 0); };
                    r = clampU8((((pick(asel, r, dr) - pick(bsel, r, dr)) * cAlpha) >> 7) + pick(dsel, r, dr));
                    g = clampU8((((pick(asel, g, dg) - pick(bsel, g, dg)) * cAlpha) >> 7) + pick(dsel, g, dg));
                    b = clampU8((((pick(asel, b, db) - pick(bsel, b, db)) * cAlpha) >> 7) + pick(dsel, b, db));
                }

                if (writeMask.writeAlpha && fbaBit)
                    a |= 0x80u;

                u32 pixel = pack32(r, g, b, a);
                if (fbmsk != 0u)
                    pixel = (pixel & ~fbmsk) | (fbrgba & fbmsk);
                if (preserveDstAlpha)
                    pixel = (pixel & 0x00FFFFFFu) | (fbrgba & 0xFF000000u);
                if (fb16)
                    pixel = Rgba8888ToRgba5551(pixel);

                if (fastFb32)
                    vram32[fbWordIdx] = pixel;
                else
                    writeFbFn(vram, fbp, fbw, x, y, pixel);
            }

            if (writeMask.writeDepth && zWriteEnabled)
            {
                if (fastZ32)
                {
                    if (fastZ24)
                        vram32[zWordIdx] = (vram32[zWordIdx] & 0xFF000000u) | (z & 0x00FFFFFFu);
                    else
                        vram32[zWordIdx] = z;
                }
                else
                {
                    writeZFn(vram, zbp, fbw, x, y, z);
                }
            }
        }
    }
    };
    if (canParallel)
        getGsRowPool().parallelForRows(minY, maxY, drawTriRows);
    else
        drawTriRows(minY, maxY);
    }
    if (ctx.frame.fbmsk != 0xFFFFFFFFu)
        markDirtyRegionUnlocked(fpsm, fbp, fbw, static_cast<u32>(minX), static_cast<u32>(minY), static_cast<u32>(bboxW), static_cast<u32>(bboxH));
    if (zWriteEnabled)
        markDirtyRegionUnlocked(zpsm, zbp, fbw, static_cast<u32>(minX), static_cast<u32>(minY), static_cast<u32>(bboxW), static_cast<u32>(bboxH));
    if (s_profTriDet)
    {
        const auto triLoopT1 = std::chrono::steady_clock::now();
        const uint64_t us = static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(triLoopT1 - triLoopT0).count());
        const uint64_t area = static_cast<uint64_t>(bboxW) * static_cast<uint64_t>(bboxH);
        incTriStat(g_profTriPx, area);
        if (canParallel)
            incTriStat(g_profTriOmpCalls);
        if (fastStandard32)
        {
            incTriStat(g_profTriFastUs, us);
            incTriStat(g_profTriFastCalls);
        }
        else
        {
            incTriStat(g_profTriSlowUs, us);
            incTriStat(g_profTriSlowCalls);
        }
    }
}

const uint32_t *GSCpuBackend::getOrDecodeTextureUnlocked(const GSDrawState &state)
{
    const auto &tex = state.context.tex0;
    const int texW = state.textureWidth;
    const int texH = state.textureHeight;
    const bool indexed = (tex.psm == GS_PSM_T8 || tex.psm == GS_PSM_T8H || tex.psm == GS_PSM_T4 || tex.psm == GS_PSM_T4HL || tex.psm == GS_PSM_T4HH);
    const uint64_t keyTexa = (static_cast<uint64_t>(state.texa.ta0)) |
                             (static_cast<uint64_t>(state.texa.aem ? 1u : 0u) << 8) |
                             (static_cast<uint64_t>(state.texa.ta1) << 16);

    uint32_t clutLut[256];
    const uint32_t *clutPtr = clutLut;
    uint64_t clutHash = 0u;
    if (indexed)
    {
        const bool is4 = isFourBitIndexedPsm(tex.psm);
        const uint32_t count = is4 ? 16u : 256u;
        if (m_clutSliceHashesDirty)
            refreshClutSliceHashesUnlocked();

        uint64_t sliceHash = 0u;
        if (is4)
        {
            sliceHash = m_clutSliceHash[tex.csa & 15u];
        }
        else
        {
            if (m_cachedT8HashGen == m_clutGen) [[likely]]
            {
                sliceHash = m_cachedT8Hash;
            }
            else
            {
                uint64_t h = 14695981039346656037ull;
                for (uint32_t s = 0u; s < 16u; ++s)
                {
                    h ^= m_clutSliceHash[s];
                    h *= 1099511628211ull;
                }
                sliceHash = h;
                m_cachedT8Hash = sliceHash;
                m_cachedT8HashGen = m_clutGen;
            }
        }

        if (tex.csm == 0u)
        {
            clutHash = sliceHash;
        }
        else
        {
            uint64_t h = 14695981039346656037ull;
            for (uint32_t i = 0u; i < count; ++i)
            {
                const uint32_t c = LookupCLUT(state, static_cast<uint8_t>(i), tex.cpsm, tex.csm, tex.csa, tex.psm);
                clutLut[i] = c;
                h ^= static_cast<uint64_t>(c);
                h *= 1099511628211ull;
            }
            clutHash = h;
        }
    }

    DecodedTexKey key{};
    key.tbp0 = tex.tbp0;
    key.tbw = tex.tbw;
    key.psm = tex.psm;
    key.texW = texW;
    key.texH = texH;
    key.cpsm = indexed ? tex.cpsm : 0u;
    key.csm = indexed ? tex.csm : 0u;
    key.csa = indexed ? tex.csa : 0u;
    key.texa = keyTexa;
    key.texGen = m_texGen;
    key.clutHash = clutHash;

    static const bool s_profTex = isEnvFlagEnabled("DOTHACK_PROFILE");
    {
        auto &last = m_decodedTexCache[m_lastDecodedTexIdx];
        if (last.valid && last.key == key)
        {
            if (!m_anyDirtyVram || !isEntryDirtyUnlocked(last))
            {
                last.lastUse = ++m_decodedTexUseClock;
                if (s_profTex)
                    g_profTexHits.fetch_add(1u, std::memory_order_relaxed);
                return last.pixels.data();
            }
            flushDirtyVramPagesUnlocked();
        }
    }

    auto fnvStep = [](uint64_t &h, uint64_t v)
    {
        h ^= v;
        h *= 1099511628211ull;
    };
    uint64_t keyHash = 14695981039346656037ull;
    fnvStep(keyHash, static_cast<uint64_t>(key.tbp0) | (static_cast<uint64_t>(key.tbw) << 32u));
    fnvStep(keyHash, static_cast<uint64_t>(key.psm) | (static_cast<uint64_t>(key.texW) << 16u) | (static_cast<uint64_t>(key.texH) << 32u));
    fnvStep(keyHash, static_cast<uint64_t>(key.cpsm) | (static_cast<uint64_t>(key.csm) << 16u) | (static_cast<uint64_t>(key.csa) << 32u));
    fnvStep(keyHash, key.texa);
    fnvStep(keyHash, key.texGen);
    fnvStep(keyHash, key.clutHash);
    keyHash ^= keyHash >> 33u;
    keyHash *= 0xff51afd7ed558ccdull;
    keyHash ^= keyHash >> 33u;

    const size_t bucket = static_cast<size_t>(keyHash & (kDecodedTexHashBuckets - 1u));
    for (int16_t idx = m_decodedTexHashHead[bucket]; idx >= 0;)
    {
        auto &e = m_decodedTexCache[static_cast<size_t>(idx)];
        if (e.valid && e.hash64 == keyHash && e.key == key)
        {
            if (!m_anyDirtyVram || !isEntryDirtyUnlocked(e))
            {
                e.lastUse = ++m_decodedTexUseClock;
                m_lastDecodedTexIdx = static_cast<size_t>(idx);
                if (s_profTex)
                    g_profTexHits.fetch_add(1u, std::memory_order_relaxed);
                return e.pixels.data();
            }
            flushDirtyVramPagesUnlocked();
            break;
        }
        idx = e.hashNext;
    }

    if (m_anyDirtyVram)
        flushDirtyVramPagesUnlocked();

    if (indexed && tex.csm == 0u)
    {
        const bool is4 = isFourBitIndexedPsm(tex.psm);
        const uint32_t count = is4 ? 16u : 256u;
        bool clutCached = false;
        for (auto &ce : m_clutLutCache)
        {
            if (ce.valid && ce.clutHash == clutHash && ce.cpsm == tex.cpsm &&
                ce.csa == tex.csa && ce.is4bit == is4 && ce.texa == keyTexa)
            {
                ce.lastUse = ++m_decodedTexUseClock;
                clutPtr = ce.lut.data();
                clutCached = true;
                break;
            }
        }
        if (!clutCached)
        {
            for (uint32_t i = 0u; i < count; ++i)
                clutLut[i] = LookupCLUT(state, static_cast<uint8_t>(i), tex.cpsm, 0u, tex.csa, tex.psm);

            size_t victimIdx = 0u;
            uint64_t oldestUse = UINT64_MAX;
            for (size_t idx = 0u; idx < kClutLutCacheSize; ++idx)
            {
                if (!m_clutLutCache[idx].valid)
                {
                    victimIdx = idx;
                    break;
                }
                if (m_clutLutCache[idx].lastUse < oldestUse)
                {
                    oldestUse = m_clutLutCache[idx].lastUse;
                    victimIdx = idx;
                }
            }
            auto &ce = m_clutLutCache[victimIdx];
            ce.valid = true;
            ce.clutHash = clutHash;
            ce.cpsm = tex.cpsm;
            ce.csa = tex.csa;
            ce.texa = keyTexa;
            ce.is4bit = is4;
            ce.lastUse = ++m_decodedTexUseClock;
            std::memcpy(ce.lut.data(), clutLut, count * sizeof(uint32_t));
            clutPtr = ce.lut.data();
        }
    }

    const auto decT0 = s_profTex ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    if (s_profTex)
    {
        g_profTexMisses.fetch_add(1u, std::memory_order_relaxed);
        g_profTexDecPx.fetch_add(static_cast<uint64_t>(texW) * static_cast<uint64_t>(texH), std::memory_order_relaxed);
        if (tex.psm == GS_PSM_T8 || tex.psm == GS_PSM_T8H) g_profTexMissT8.fetch_add(1u, std::memory_order_relaxed);
        else if (tex.psm == GS_PSM_T4 || tex.psm == GS_PSM_T4HL || tex.psm == GS_PSM_T4HH) g_profTexMissT4.fetch_add(1u, std::memory_order_relaxed);
        else if (tex.psm == GS_PSM_CT32 || tex.psm == GS_PSM_CT24) g_profTexMissCt32.fetch_add(1u, std::memory_order_relaxed);
        else if (tex.psm == GS_PSM_CT16 || tex.psm == GS_PSM_CT16S) g_profTexMissCt16.fetch_add(1u, std::memory_order_relaxed);
        else g_profTexMissOther.fetch_add(1u, std::memory_order_relaxed);
    }

    size_t lruIdx = 0u;
    uint64_t lruTime = UINT64_MAX;
    for (size_t i = 0u; i < kDecodedTexCacheSize; ++i)
    {
        const auto &e = m_decodedTexCache[i];
        if (!e.valid)
        {
            lruIdx = i;
            break;
        }
        if (e.lastUse < lruTime)
        {
            lruIdx = i;
            lruTime = e.lastUse;
        }
    }

    if (m_decodedTexCache[lruIdx].valid)
        invalidateDecodedTexSlotUnlocked(lruIdx);

    auto &slot = m_decodedTexCache[lruIdx];
    m_lastDecodedTexIdx = lruIdx;
    slot.valid = true;
    slot.key = key;
    slot.hash64 = keyHash;
    slot.hashNext = m_decodedTexHashHead[bucket];
    m_decodedTexHashHead[bucket] = static_cast<int16_t>(lruIdx);
    slot.lastUse = ++m_decodedTexUseClock;
    slot.decodeSeq = ++m_decodedTexSeq;
    recordEntryFootprintUnlocked(slot, tex.psm, tex.tbp0, std::max<uint32_t>(tex.tbw, 1u),
                                 static_cast<uint32_t>(texW), static_cast<uint32_t>(texH));
    slot.pixels.resize(static_cast<size_t>(texW) * static_cast<size_t>(texH));

    uint32_t *dst = slot.pixels.data();
    const uint8_t *const vram = m_vram;
    const uint32_t ta0Shifted = static_cast<uint32_t>(state.texa.ta0) << 24u;
    const uint32_t ta1Shifted = static_cast<uint32_t>(state.texa.ta1) << 24u;
    const bool aem = state.texa.aem != 0u;
    const bool canParallelDec = (static_cast<size_t>(texW) * static_cast<size_t>(texH) >= 65536u) && (texH >= 32);
    auto runDecRows = [&](auto &&fn)
    {
        if (canParallelDec)
            getGsRowPool().parallelForRows(0, texH - 1, fn);
        else
            fn(0, texH - 1);
    };

    switch (tex.psm)
    {
    case GS_PSM_T8:
    {
        const auto &p8Accel = getP8SpanAccel();
        const uint32_t blockMod = tex.tbp0 & 31u;
        const bool fastT8Span = (blockMod == 0u) && (tex.tbw >= 2u) && ((tex.tbw & 1u) == 0u);
        const uint32_t t8PagesPerRow = std::max<uint32_t>(1u, tex.tbw >> 1u);
        const bool canTileDecode = fastT8Span && (texW >= 16) && ((texW & 15) == 0) && (texH >= 4) && (m_vramSize >= 0x400000u);
        const uint32_t vramLimitBytes = m_vramSize;
        runDecRows([&](int y0, int y1)
        {
            auto decodeSingleRow = [&](int ty)
            {
                uint32_t *dstRow = dst + static_cast<size_t>(ty) * static_cast<size_t>(texW);
                const uint32_t pageRow = fastT8Span ? ((tex.tbp0 >> 5u) + (static_cast<uint32_t>(ty) >> 6u) * t8PagesPerRow) : 0u;
                for (int tx = 0; tx < texW;)
                {
                    uint32_t base;
                    const uint16_t *rowOff;
                    if (fastT8Span)
                    {
                        base = ((pageRow + (static_cast<uint32_t>(tx) >> 7u)) & 511u) << 13u;
                        rowOff = p8Accel.p8RowOff[0u][static_cast<uint32_t>(ty) & 63u];
                    }
                    else
                    {
                        const GSMem::PageSpanInfo span = GSMem::GetPageSpan(GS_PSM_T8, tex.tbp0, tex.tbw, static_cast<uint32_t>(tx), static_cast<uint32_t>(ty));
                        base = span.pagePixelBase;
                        rowOff = span.rowOff;
                    }
                    const int alignedX = tx & ~127;
                    const int spanEnd = std::min<int>(texW, alignedX + 128);
                    int px = tx - alignedX;
                    const int pxEnd = spanEnd - alignedX;
                    if (base + 8192u <= vramLimitBytes)
                    {
                        const uint8_t *const vramBase = vram + base;
                        for (; px + 8 <= pxEnd; px += 8)
                        {
                            const int outX = alignedX + px;
                            dstRow[outX + 0] = clutPtr[vramBase[rowOff[px + 0]]];
                            dstRow[outX + 1] = clutPtr[vramBase[rowOff[px + 1]]];
                            dstRow[outX + 2] = clutPtr[vramBase[rowOff[px + 2]]];
                            dstRow[outX + 3] = clutPtr[vramBase[rowOff[px + 3]]];
                            dstRow[outX + 4] = clutPtr[vramBase[rowOff[px + 4]]];
                            dstRow[outX + 5] = clutPtr[vramBase[rowOff[px + 5]]];
                            dstRow[outX + 6] = clutPtr[vramBase[rowOff[px + 6]]];
                            dstRow[outX + 7] = clutPtr[vramBase[rowOff[px + 7]]];
                        }
                        for (; px < pxEnd; ++px)
                            dstRow[alignedX + px] = clutPtr[vramBase[rowOff[px]]];
                    }
                    else
                    {
                        for (; px < pxEnd; ++px)
                            dstRow[alignedX + px] = clutPtr[vram[(base + rowOff[px]) & 0x3FFFFFu]];
                    }
                    tx = spanEnd;
                }
            };

            int ty = y0;
#if defined(__AVX2__)
            if (canTileDecode)
            {
                while (ty <= y1 && (ty & 3) != 0)
                {
                    decodeSingleRow(ty);
                    ++ty;
                }
                if (ty + 3 <= y1)
                {
                    const int *const clutInt = reinterpret_cast<const int *>(clutPtr);
                    const __m128i shufEvenLo = _mm_setr_epi8(0, 4, 8, 12, -1, -1, -1, -1, 2, 6, 10, 14, -1, -1, -1, -1);
                    const __m128i shufEvenHi = _mm_setr_epi8(-1, -1, -1, -1, 0, 4, 8, 12, -1, -1, -1, -1, 2, 6, 10, 14);
                    const __m128i shufOddLo  = _mm_setr_epi8(1, 5, 9, 13, -1, -1, -1, -1, 3, 7, 11, 15, -1, -1, -1, -1);
                    const __m128i shufOddHi  = _mm_setr_epi8(-1, -1, -1, -1, 1, 5, 9, 13, -1, -1, -1, -1, 3, 7, 11, 15);
                    for (; ty + 3 <= y1; ty += 4)
                    {
                        const uint32_t pageRowBase = (tex.tbp0 >> 5u) + (static_cast<uint32_t>(ty) >> 6u) * t8PagesPerRow;
                        const uint32_t rowBlkY = (static_cast<uint32_t>(ty) >> 4u) & 3u;
                        const uint32_t subOff = (static_cast<uint32_t>(ty) & 12u) << 4u;
                        const bool swapPair01 = (ty & 4) != 0;
                        uint32_t *const d0 = dst + static_cast<size_t>(ty) * static_cast<size_t>(texW);
                        uint32_t *const d1 = d0 + texW;
                        uint32_t *const d2 = d1 + texW;
                        uint32_t *const d3 = d2 + texW;
                        for (int tx = 0; tx < texW; tx += 16)
                        {
                            const uint32_t pageIdx = (pageRowBase + (static_cast<uint32_t>(tx) >> 7u)) & 511u;
                            const uint32_t blockId = GSPSMT8::blockTable8[rowBlkY][(static_cast<uint32_t>(tx) >> 4u) & 7u];
                            const uint8_t *const src64 = vram + (pageIdx << 13u) + (static_cast<uint32_t>(blockId) << 8u) + subOff;
                            const __m128i v0 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src64 + 0u));
                            const __m128i v1 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src64 + 16u));
                            const __m128i v2 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src64 + 32u));
                            const __m128i v3 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src64 + 48u));
                            const __m128i g02Lo = _mm_unpacklo_epi64(v0, v1);
                            const __m128i g13Lo = _mm_unpackhi_epi64(v0, v1);
                            const __m128i g02Hi = _mm_unpacklo_epi64(v2, v3);
                            const __m128i g13Hi = _mm_unpackhi_epi64(v2, v3);
                            __m128i r0 = _mm_or_si128(_mm_shuffle_epi8(g02Lo, shufEvenLo), _mm_shuffle_epi8(g02Hi, shufEvenHi));
                            __m128i r2 = _mm_or_si128(_mm_shuffle_epi8(g02Lo, shufOddLo),  _mm_shuffle_epi8(g02Hi, shufOddHi));
                            __m128i r1 = _mm_or_si128(_mm_shuffle_epi8(g13Lo, shufEvenLo), _mm_shuffle_epi8(g13Hi, shufEvenHi));
                            __m128i r3 = _mm_or_si128(_mm_shuffle_epi8(g13Lo, shufOddLo),  _mm_shuffle_epi8(g13Hi, shufOddHi));
                            if (swapPair01)
                            {
                                r0 = _mm_shuffle_epi32(r0, _MM_SHUFFLE(2, 3, 0, 1));
                                r1 = _mm_shuffle_epi32(r1, _MM_SHUFFLE(2, 3, 0, 1));
                            }
                            else
                            {
                                r2 = _mm_shuffle_epi32(r2, _MM_SHUFFLE(2, 3, 0, 1));
                                r3 = _mm_shuffle_epi32(r3, _MM_SHUFFLE(2, 3, 0, 1));
                            }
                            auto storeRow16 = [&](uint32_t *outPtr, __m128i idx16)
                            {
                                const __m256i idxLo = _mm256_cvtepu8_epi32(idx16);
                                const __m256i idxHi = _mm256_cvtepu8_epi32(_mm_srli_si128(idx16, 8));
                                _mm256_storeu_si256(reinterpret_cast<__m256i *>(outPtr + tx), _mm256_i32gather_epi32(clutInt, idxLo, 4));
                                _mm256_storeu_si256(reinterpret_cast<__m256i *>(outPtr + tx + 8), _mm256_i32gather_epi32(clutInt, idxHi, 4));
                            };
                            storeRow16(d0, r0);
                            storeRow16(d1, r1);
                            storeRow16(d2, r2);
                            storeRow16(d3, r3);
                        }
                    }
                }
            }
#endif
            for (; ty <= y1; ++ty)
                decodeSingleRow(ty);
        });
        break;
    }

    case GS_PSM_T4:
        runDecRows([&](int y0, int y1)
        {
            for (int ty = y0; ty <= y1; ++ty)
            {
                uint32_t *dstRow = dst + static_cast<size_t>(ty) * static_cast<size_t>(texW);
                for (int tx = 0; tx < texW;)
                {
                    const GSMem::PageSpanInfo span = GSMem::GetPageSpan(GS_PSM_T4, tex.tbp0, tex.tbw, static_cast<uint32_t>(tx), static_cast<uint32_t>(ty));
                    const int alignedX = tx & ~127;
                    const int spanEnd = std::min<int>(texW, alignedX + 128);
                    const uint32_t base = span.pagePixelBase;
                    const uint16_t *const rowOff = span.rowOff;
                    int px = tx - alignedX;
                    const int pxEnd = spanEnd - alignedX;
                    if (base <= 0x7F8000u)
                    {
                        for (; px + 4 <= pxEnd; px += 4)
                        {
                            const int outX = alignedX + px;
                            const uint32_t n0 = base + rowOff[px + 0];
                            const uint32_t n1 = base + rowOff[px + 1];
                            const uint32_t n2 = base + rowOff[px + 2];
                            const uint32_t n3 = base + rowOff[px + 3];
                            dstRow[outX + 0] = clutPtr[(vram[n0 >> 1u] >> ((n0 & 1u) << 2u)) & 0x0Fu];
                            dstRow[outX + 1] = clutPtr[(vram[n1 >> 1u] >> ((n1 & 1u) << 2u)) & 0x0Fu];
                            dstRow[outX + 2] = clutPtr[(vram[n2 >> 1u] >> ((n2 & 1u) << 2u)) & 0x0Fu];
                            dstRow[outX + 3] = clutPtr[(vram[n3 >> 1u] >> ((n3 & 1u) << 2u)) & 0x0Fu];
                        }
                        for (; px < pxEnd; ++px)
                        {
                            const uint32_t nib = base + rowOff[px];
                            dstRow[alignedX + px] = clutPtr[(vram[nib >> 1u] >> ((nib & 1u) << 2u)) & 0x0Fu];
                        }
                    }
                    else
                    {
                        for (; px < pxEnd; ++px)
                        {
                            const uint32_t nib = base + rowOff[px];
                            const uint8_t packed = vram[(nib >> 1u) & 0x3FFFFFu];
                            dstRow[alignedX + px] = clutPtr[(packed >> ((nib & 1u) << 2u)) & 0x0Fu];
                        }
                    }
                    tx = spanEnd;
                }
            }
        });
        break;

    case GS_PSM_T8H:
        for (int ty = 0; ty < texH; ++ty)
        {
            uint32_t *dstRow = dst + static_cast<size_t>(ty) * static_cast<size_t>(texW);
            for (int tx = 0; tx < texW;)
            {
                const GSMem::PageSpanInfo span = GSMem::GetPageSpan(GS_PSM_T8H, tex.tbp0, tex.tbw, static_cast<uint32_t>(tx), static_cast<uint32_t>(ty));
                const int alignedX = tx & ~63;
                const int spanEnd = std::min<int>(texW, alignedX + 64);
                const uint32_t base = span.pagePixelBase;
                const uint16_t *const rowOff = span.rowOff;
                for (int px = tx - alignedX; tx < spanEnd; ++tx, ++px)
                    dstRow[tx] = clutPtr[vram[(((base + rowOff[px]) & 0xFFFFFu) * 4u) + 3u]];
            }
        }
        break;

    case GS_PSM_T4HL:
        for (int ty = 0; ty < texH; ++ty)
        {
            uint32_t *dstRow = dst + static_cast<size_t>(ty) * static_cast<size_t>(texW);
            for (int tx = 0; tx < texW;)
            {
                const GSMem::PageSpanInfo span = GSMem::GetPageSpan(GS_PSM_T4HL, tex.tbp0, tex.tbw, static_cast<uint32_t>(tx), static_cast<uint32_t>(ty));
                const int alignedX = tx & ~63;
                const int spanEnd = std::min<int>(texW, alignedX + 64);
                const uint32_t base = span.pagePixelBase;
                const uint16_t *const rowOff = span.rowOff;
                for (int px = tx - alignedX; tx < spanEnd; ++tx, ++px)
                    dstRow[tx] = clutPtr[vram[(((base + rowOff[px]) & 0xFFFFFu) * 4u) + 3u] & 0x0Fu];
            }
        }
        break;

    case GS_PSM_T4HH:
        for (int ty = 0; ty < texH; ++ty)
        {
            uint32_t *dstRow = dst + static_cast<size_t>(ty) * static_cast<size_t>(texW);
            for (int tx = 0; tx < texW;)
            {
                const GSMem::PageSpanInfo span = GSMem::GetPageSpan(GS_PSM_T4HH, tex.tbp0, tex.tbw, static_cast<uint32_t>(tx), static_cast<uint32_t>(ty));
                const int alignedX = tx & ~63;
                const int spanEnd = std::min<int>(texW, alignedX + 64);
                const uint32_t base = span.pagePixelBase;
                const uint16_t *const rowOff = span.rowOff;
                for (int px = tx - alignedX; tx < spanEnd; ++tx, ++px)
                    dstRow[tx] = clutPtr[(vram[(((base + rowOff[px]) & 0xFFFFFu) * 4u) + 3u] >> 4u) & 0x0Fu];
            }
        }
        break;

    case GS_PSM_CT32:
    case GS_PSM_Z32:
    {
        const uint32_t *const vram32 = reinterpret_cast<const uint32_t *>(vram);
        runDecRows([&](int y0, int y1)
        {
            for (int ty = y0; ty <= y1; ++ty)
            {
                uint32_t *dstRow = dst + static_cast<size_t>(ty) * static_cast<size_t>(texW);
                for (int tx = 0; tx < texW;)
                {
                    const GSMem::PageSpanInfo span = GSMem::GetPageSpan(tex.psm, tex.tbp0, tex.tbw, static_cast<uint32_t>(tx), static_cast<uint32_t>(ty));
                    const int alignedX = tx & ~63;
                    const int spanEnd = std::min<int>(texW, alignedX + 64);
                    const uint32_t base = span.pagePixelBase;
                    const uint16_t *const rowOff = span.rowOff;
                    int px = tx - alignedX;
#if defined(__AVX2__)
                    while (tx < spanEnd && (px & 7) != 0)
                    {
                        dstRow[tx] = vram32[(base + rowOff[px]) & 0xFFFFFu];
                        ++tx; ++px;
                    }
                    for (; tx + 7 < spanEnd; tx += 8, px += 8)
                    {
                        const __m256i pix8 = gsLoadBlock8(vram32 + ((base + rowOff[px]) & 0xFFFFFu));
                        _mm256_storeu_si256(reinterpret_cast<__m256i *>(dstRow + tx), pix8);
                    }
#endif
                    for (; tx < spanEnd; ++tx, ++px)
                        dstRow[tx] = vram32[(base + rowOff[px]) & 0xFFFFFu];
                }
            }
        });
        break;
    }

    case GS_PSM_Z24:
    {
        const uint32_t *const vram32 = reinterpret_cast<const uint32_t *>(vram);
        runDecRows([&](int y0, int y1)
        {
            for (int ty = y0; ty <= y1; ++ty)
            {
                uint32_t *dstRow = dst + static_cast<size_t>(ty) * static_cast<size_t>(texW);
                for (int tx = 0; tx < texW;)
                {
                    const GSMem::PageSpanInfo span = GSMem::GetPageSpan(GS_PSM_Z24, tex.tbp0, tex.tbw, static_cast<uint32_t>(tx), static_cast<uint32_t>(ty));
                    const int alignedX = tx & ~63;
                    const int spanEnd = std::min<int>(texW, alignedX + 64);
                    const uint32_t base = span.pagePixelBase;
                    const uint16_t *const rowOff = span.rowOff;
                    int px = tx - alignedX;
#if defined(__AVX2__)
                    const __m256i maskZ24 = _mm256_set1_epi32(0x00FFFFFF);
                    while (tx < spanEnd && (px & 7) != 0)
                    {
                        dstRow[tx] = vram32[(base + rowOff[px]) & 0xFFFFFu] & 0x00FFFFFFu;
                        ++tx; ++px;
                    }
                    for (; tx + 7 < spanEnd; tx += 8, px += 8)
                    {
                        const __m256i pix8 = _mm256_and_si256(gsLoadBlock8(vram32 + ((base + rowOff[px]) & 0xFFFFFu)), maskZ24);
                        _mm256_storeu_si256(reinterpret_cast<__m256i *>(dstRow + tx), pix8);
                    }
#endif
                    for (; tx < spanEnd; ++tx, ++px)
                        dstRow[tx] = vram32[(base + rowOff[px]) & 0xFFFFFu] & 0x00FFFFFFu;
                }
            }
        });
        break;
    }

    case GS_PSM_CT24:
    {
        const uint32_t *const vram32 = reinterpret_cast<const uint32_t *>(vram);
        runDecRows([&](int y0, int y1)
        {
            for (int ty = y0; ty <= y1; ++ty)
            {
                uint32_t *dstRow = dst + static_cast<size_t>(ty) * static_cast<size_t>(texW);
                for (int tx = 0; tx < texW;)
                {
                    const GSMem::PageSpanInfo span = GSMem::GetPageSpan(GS_PSM_CT24, tex.tbp0, tex.tbw, static_cast<uint32_t>(tx), static_cast<uint32_t>(ty));
                    const int alignedX = tx & ~63;
                    const int spanEnd = std::min<int>(texW, alignedX + 64);
                    const uint32_t base = span.pagePixelBase;
                    const uint16_t *const rowOff = span.rowOff;
                    for (int px = tx - alignedX; tx < spanEnd; ++tx, ++px)
                    {
                        const uint32_t raw = vram32[(base + rowOff[px]) & 0xFFFFFu] & 0x00FFFFFFu;
                        const uint32_t a = (aem && raw == 0u) ? 0u : ta0Shifted;
                        dstRow[tx] = raw | a;
                    }
                }
            }
        });
        break;
    }

    case GS_PSM_CT16:
    case GS_PSM_CT16S:
    {
        const uint16_t *const vram16 = reinterpret_cast<const uint16_t *>(vram);
        runDecRows([&](int y0, int y1)
        {
            for (int ty = y0; ty <= y1; ++ty)
            {
                uint32_t *dstRow = dst + static_cast<size_t>(ty) * static_cast<size_t>(texW);
                for (int tx = 0; tx < texW;)
                {
                    const GSMem::PageSpanInfo span = GSMem::GetPageSpan(tex.psm, tex.tbp0, tex.tbw, static_cast<uint32_t>(tx), static_cast<uint32_t>(ty));
                    const int alignedX = tx & ~63;
                    const int spanEnd = std::min<int>(texW, alignedX + 64);
                    const uint32_t base = span.pagePixelBase;
                    const uint16_t *const rowOff = span.rowOff;
                    for (int px = tx - alignedX; tx < spanEnd; ++tx, ++px)
                    {
                        const uint16_t raw16 = vram16[(base + rowOff[px]) & 0x1FFFFFu];
                        const uint32_t rgb = Rgba5551ToRgba8888(raw16) & 0x00FFFFFFu;
                        const uint32_t a = (raw16 & 0x8000u) ? ta1Shifted : ((aem && (raw16 & 0x7FFFu) == 0u) ? 0u : ta0Shifted);
                        dstRow[tx] = rgb | a;
                    }
                }
            }
        });
        break;
    }

    case GS_PSM_Z16:
    case GS_PSM_Z16S:
    {
        const uint16_t *const vram16 = reinterpret_cast<const uint16_t *>(vram);
        runDecRows([&](int y0, int y1)
        {
            for (int ty = y0; ty <= y1; ++ty)
            {
                uint32_t *dstRow = dst + static_cast<size_t>(ty) * static_cast<size_t>(texW);
                for (int tx = 0; tx < texW;)
                {
                    const GSMem::PageSpanInfo span = GSMem::GetPageSpan(tex.psm, tex.tbp0, tex.tbw, static_cast<uint32_t>(tx), static_cast<uint32_t>(ty));
                    const int alignedX = tx & ~63;
                    const int spanEnd = std::min<int>(texW, alignedX + 64);
                    const uint32_t base = span.pagePixelBase;
                    const uint16_t *const rowOff = span.rowOff;
                    for (int px = tx - alignedX; tx < spanEnd; ++tx, ++px)
                        dstRow[tx] = Rgba5551ToRgba8888(vram16[(base + rowOff[px]) & 0x1FFFFFu]);
                }
            }
        });
        break;
    }

    default:
        for (int ty = 0; ty < texH; ++ty)
        {
            for (int tx = 0; tx < texW; ++tx)
            {
                const u32 raw = GSMem::ReadTextureDirect(vram, tex.psm, tex.tbp0, tex.tbw, static_cast<uint32_t>(tx), static_cast<uint32_t>(ty));
                uint32_t rgba = 0xFFFF00FFu;
                if (indexed)
                    rgba = clutPtr[raw & 0xFFu];
                else if (tex.psm == GS_PSM_Z32 || tex.psm == GS_PSM_Z24)
                    rgba = applyTexa(state.texa, tex.psm, raw);
                else if (tex.psm == GS_PSM_Z16 || tex.psm == GS_PSM_Z16S)
                    rgba = applyTexa(state.texa, tex.psm, Rgba5551ToRgba8888(static_cast<uint16_t>(raw)));
                dst[ty * texW + tx] = rgba;
            }
        }
        break;
    }

    if (s_profTex)
    {
        const auto decT1 = std::chrono::steady_clock::now();
        g_profTexDecUs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(decT1 - decT0).count()), std::memory_order_relaxed);
    }
    return dst;
}

void GSCpuBackend::DrawLine(const GSPrimitiveBatch &batch)
{
    const GSDrawState &state = batch.state;
    const GSVertex &v0 = batch.vertices[0];
    const GSVertex &v1 = batch.vertices[1];
    const auto &ctx = state.context;

    int ofx = ctx.xyoffset.ofx >> 4;
    int ofy = ctx.xyoffset.ofy >> 4;

    int x0 = static_cast<int>(v0.x) - ofx;
    int y0 = static_cast<int>(v0.y) - ofy;
    int x1 = static_cast<int>(v1.x) - ofx;
    int y1 = static_cast<int>(v1.y) - ofy;

    if (ctx.scissor.x1 < 0 || ctx.scissor.y1 < 0 || ctx.scissor.x0 > ctx.scissor.x1 || ctx.scissor.y0 > ctx.scissor.y1)
        return;

    const int minScX = std::max<int>(0, ctx.scissor.x0);
    const int minScY = std::max<int>(0, ctx.scissor.y0);
    const int lx0 = std::min(x0, x1);
    const int lx1 = std::max(x0, x1);
    const int ly0 = std::min(y0, y1);
    const int ly1 = std::max(y0, y1);
    if (lx1 < minScX || lx0 > ctx.scissor.x1 || ly1 < minScY || ly0 > ctx.scissor.y1)
        return;

    const int rx0 = clampInt(lx0, minScX, ctx.scissor.x1);
    const int rx1 = clampInt(lx1, minScX, ctx.scissor.x1);
    const int ry0 = clampInt(ly0, minScY, ctx.scissor.y1);
    const int ry1 = clampInt(ly1, minScY, ctx.scissor.y1);

    int dx = std::abs(x1 - x0);
    int dy = -std::abs(y1 - y0);
    int sx = (x0 < x1) ? 1 : -1;
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;

    int totalSteps = std::max(std::abs(x1 - x0), std::abs(y1 - y0));
    if (totalSteps == 0)
        totalSteps = 1;
    int step = 0;

    for (;;)
    {
        float t = static_cast<float>(step) / static_cast<float>(totalSteps);
        uint8_t r, g, b, a;
        if (state.prim.iip)
        {
            r = clampU8(static_cast<int>(v0.r + (v1.r - v0.r) * t));
            g = clampU8(static_cast<int>(v0.g + (v1.g - v0.g) * t));
            b = clampU8(static_cast<int>(v0.b + (v1.b - v0.b) * t));
            a = clampU8(static_cast<int>(v0.a + (v1.a - v0.a) * t));
        }
        else
        {
            r = v1.r;
            g = v1.g;
            b = v1.b;
            a = v1.a;
        }

        double z = (v0.z + (v1.z - v0.z) * t);
        const uint8_t fog = clampU8(static_cast<int>(v0.fog + (v1.fog - v0.fog) * t));
        WritePixel(state, x0, y0, static_cast<u32>(z), r, g, b, a, fog);

        if (x0 == x1 && y0 == y1)
            break;

        int e2 = 2 * err;
        if (e2 >= dy)
        {
            err += dy;
            x0 += sx;
        }
        if (e2 <= dx)
        {
            err += dx;
            y0 += sy;
        }
        ++step;
    }

    if (rx0 <= rx1 && ry0 <= ry1)
    {
        const u32 fbw = std::max<u32>(ctx.frame.fbw, 1u);
        if (ctx.frame.fbmsk != 0xFFFFFFFFu)
            markDirtyRegionUnlocked(ctx.frame.psm, GSInternal::framePageBaseToBlock(ctx.frame.fbp), fbw,
                                    static_cast<u32>(rx0), static_cast<u32>(ry0),
                                    static_cast<u32>(rx1 - rx0 + 1), static_cast<u32>(ry1 - ry0 + 1));
        if (!ctx.zbuf.zmask)
            markDirtyRegionUnlocked(ctx.zbuf.psm, GSInternal::framePageBaseToBlock(ctx.zbuf.zbp), fbw,
                                    static_cast<u32>(rx0), static_cast<u32>(ry0),
                                    static_cast<u32>(rx1 - rx0 + 1), static_cast<u32>(ry1 - ry0 + 1));
    }
}

void GSCpuBackend::BeginTransfer(const GSTransferCommand &command)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_transfer = command;
    m_transferState.x = command.trxpos.dsax;
    m_transferState.y = command.trxpos.dsay;
    m_transferState.totalPixels = static_cast<uint32_t>(command.trxreg.rrw) * static_cast<uint32_t>(command.trxreg.rrh);
    m_transferState.copiedPixels = 0u;
    m_transferState.direction = command.direction;
    m_transferState.localToHostPendingBytes = 0u;

    if (command.direction == 2u)
        PerformLocalToLocalTransfer();
    else if (command.direction == 1u)
        PerformLocalToHostTransfer();
}

void GSCpuBackend::UploadImage(const uint8_t *data, uint32_t sizeBytes)
{
    if (!data || sizeBytes == 0u)
        return;
    static const bool s_profUp = isEnvFlagEnabled("DOTHACK_PROFILE");
    const auto upT0 = s_profUp ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    struct UpProfGuard
    {
        bool enabled;
        std::chrono::steady_clock::time_point t0;
        uint32_t sz;
        ~UpProfGuard()
        {
            if (enabled)
            {
                const auto t1 = std::chrono::steady_clock::now();
                g_profUploadUs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()), std::memory_order_relaxed);
                g_profUploadCalls.fetch_add(1u, std::memory_order_relaxed);
                g_profUploadBytes.fetch_add(sz, std::memory_order_relaxed);
            }
        }
    } upProfGuard{s_profUp, upT0, sizeBytes};
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || m_transferState.direction != 0u)
        return;
    if (m_transfer.trxreg.rrw == 0u || m_transfer.trxreg.rrh == 0u || m_transferState.totalPixels == 0u)
        return;

    const uint32_t dbp = m_transfer.bitbltbuf.dbp;
    const uint32_t dbw = std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u);
    const uint8_t dpsm = m_transfer.bitbltbuf.dpsm;
    const uint32_t rrw = m_transfer.trxreg.rrw;
    if (s_profUp)
    {
        if (dpsm == GS_PSM_CT32 || dpsm == GS_PSM_CT24 || dpsm == GS_PSM_Z32 || dpsm == GS_PSM_Z24) g_profUpCt32.fetch_add(1u, std::memory_order_relaxed);
        else if (dpsm == GS_PSM_CT16 || dpsm == GS_PSM_CT16S || dpsm == GS_PSM_Z16 || dpsm == GS_PSM_Z16S) g_profUpCt16.fetch_add(1u, std::memory_order_relaxed);
        else if (dpsm == GS_PSM_T8 || dpsm == GS_PSM_T8H) g_profUpT8.fetch_add(1u, std::memory_order_relaxed);
        else if (dpsm == GS_PSM_T4 || dpsm == GS_PSM_T4HL || dpsm == GS_PSM_T4HH) g_profUpT4.fetch_add(1u, std::memory_order_relaxed);
        else g_profUpOther.fetch_add(1u, std::memory_order_relaxed);
    }

    const uint32_t dsax = m_transfer.trxpos.dsax;
    const uint32_t dsay = m_transfer.trxpos.dsay;
    const uint32_t remPixels = m_transferState.totalPixels - m_transferState.copiedPixels;
    uint32_t availPixels = 0u;
    switch (dpsm)
    {
    case GS_PSM_CT32:
    case GS_PSM_Z32:
        availPixels = std::min<uint32_t>(remPixels, sizeBytes / 4u);
        break;
    case GS_PSM_CT24:
    case GS_PSM_Z24:
        availPixels = std::min<uint32_t>(remPixels, sizeBytes / 3u);
        break;
    case GS_PSM_CT16:
    case GS_PSM_CT16S:
    case GS_PSM_Z16:
    case GS_PSM_Z16S:
        availPixels = std::min<uint32_t>(remPixels, sizeBytes / 2u);
        break;
    case GS_PSM_T8:
    case GS_PSM_T8H:
        availPixels = std::min<uint32_t>(remPixels, sizeBytes);
        break;
    case GS_PSM_T4:
    case GS_PSM_T4HL:
    case GS_PSM_T4HH:
        availPixels = (sizeBytes >= (remPixels + 1u) / 2u) ? remPixels : (sizeBytes * 2u);
        break;
    default:
        return;
    }

    if (availPixels == 0u)
        return;

    const uint32_t startCol = m_transferState.copiedPixels % rrw;
    const uint32_t startRow = dsay + (m_transferState.copiedPixels / rrw);
    const uint32_t lastIdx = m_transferState.copiedPixels + availPixels - 1u;
    const uint32_t endRow = dsay + (lastIdx / rrw);
    if (startRow == endRow)
        markDirtyRegionUnlocked(dpsm, dbp, dbw, dsax + startCol, startRow, availPixels, 1u);
    else
        markDirtyRegionUnlocked(dpsm, dbp, dbw, dsax, startRow, rrw, (endRow - startRow) + 1u);

    uint32_t pageW = 64u, pageH = 32u, blockW = 8u, blockH = 8u, blockShift = 6u;
    psmGridParams(dpsm, pageW, pageH, blockW, blockH, blockShift);
    const uint32_t pageMaskX = pageW - 1u;

    uint32_t curLocalX = startCol;
    uint32_t curY = startRow;
    uint32_t left = availPixels;
    const uint8_t *src = data;
    uint32_t nibPos = 0u;
    u32 *const vram32 = reinterpret_cast<u32 *>(m_vram);
    u16 *const vram16 = reinterpret_cast<u16 *>(m_vram);
    const P8SpanAccel &pageTblAccel = getP8SpanAccel();
    const P8SpanAccel *const p8Accel = (dpsm == GS_PSM_T8) ? &pageTblAccel : nullptr;
    const uint32_t dbpBlockMod = dbp & 31u;
    const bool fastSpanC32 = (dbpBlockMod == 0u) && (dpsm == GS_PSM_CT32 || dpsm == GS_PSM_Z32);
    const bool fastSpanT8 = (dbpBlockMod == 0u) && (dpsm == GS_PSM_T8) && (dbw >= 2u) && ((dbw & 1u) == 0u);
    const uint32_t t8PagesPerRow = dbw >> 1u;
    const uint32_t vramWords = m_vramSize >> 2u;

    while (left > 0u)
    {
#if defined(__AVX2__) || defined(_M_X64) || defined(__x86_64__)
        if (fastSpanT8 && curLocalX == 0u && (dsax & 15u) == 0u && (rrw & 15u) == 0u &&
            rrw >= 16u && left >= rrw * 4u && (curY & 3u) == 0u && m_vramSize >= 0x400000u)
        {
            const uint32_t pageRowBase = (dbp >> 5u) + (curY >> 6u) * t8PagesPerRow;
            const uint32_t rowBlkY = (curY >> 4u) & 3u;
            const uint32_t subOff = (curY & 12u) << 4u;
            const bool swapPair01 = (curY & 4u) != 0u;
            const uint32_t xEndAll = dsax + rrw;
            const uint32_t rowStride = rrw;
            for (uint32_t tx = dsax; tx < xEndAll; tx += 16u)
            {
                const uint32_t pageIdx = (pageRowBase + (tx >> 7u)) & 511u;
                const uint32_t baseTile = pageIdx << 13u;
                const uint32_t blockId = GSPSMT8::blockTable8[rowBlkY][(tx >> 4u) & 7u];
                uint8_t *const dst64 = m_vram + baseTile + (static_cast<uint32_t>(blockId) << 8u) + subOff;
                const uint8_t *const p0 = src + (tx - dsax);
                __m128i r0 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p0));
                __m128i r1 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p0 + rowStride));
                __m128i r2 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p0 + rowStride * 2u));
                __m128i r3 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(p0 + rowStride * 3u));
                if (swapPair01)
                {
                    r0 = _mm_shuffle_epi32(r0, _MM_SHUFFLE(2, 3, 0, 1));
                    r1 = _mm_shuffle_epi32(r1, _MM_SHUFFLE(2, 3, 0, 1));
                }
                else
                {
                    r2 = _mm_shuffle_epi32(r2, _MM_SHUFFLE(2, 3, 0, 1));
                    r3 = _mm_shuffle_epi32(r3, _MM_SHUFFLE(2, 3, 0, 1));
                }
                const __m128i e02 = _mm_unpacklo_epi8(r0, r2);
                const __m128i o02 = _mm_unpackhi_epi8(r0, r2);
                const __m128i e13 = _mm_unpacklo_epi8(r1, r3);
                const __m128i o13 = _mm_unpackhi_epi8(r1, r3);
                const __m128i g02Lo = _mm_unpacklo_epi16(e02, o02);
                const __m128i g02Hi = _mm_unpackhi_epi16(e02, o02);
                const __m128i g13Lo = _mm_unpacklo_epi16(e13, o13);
                const __m128i g13Hi = _mm_unpackhi_epi16(e13, o13);
                _mm_storeu_si128(reinterpret_cast<__m128i *>(dst64 + 0u),  _mm_unpacklo_epi64(g02Lo, g13Lo));
                _mm_storeu_si128(reinterpret_cast<__m128i *>(dst64 + 16u), _mm_unpackhi_epi64(g02Lo, g13Lo));
                _mm_storeu_si128(reinterpret_cast<__m128i *>(dst64 + 32u), _mm_unpacklo_epi64(g02Hi, g13Hi));
                _mm_storeu_si128(reinterpret_cast<__m128i *>(dst64 + 48u), _mm_unpackhi_epi64(g02Hi, g13Hi));
            }
            const uint32_t consumed = rrw * 4u;
            src += consumed;
            left -= consumed;
            curY += 4u;
            continue;
        }
#endif
        const uint32_t rowTake = std::min<uint32_t>(left, rrw - curLocalX);
        uint32_t x = dsax + curLocalX;
        const uint32_t xEnd = x + rowTake;
        while (x < xEnd)
        {
            uint32_t base;
            const uint16_t *rowOff;
            if (fastSpanC32)
            {
                const uint32_t pageIdx = ((dbp >> 5u) + (curY >> 5u) * dbw + (x >> 6u)) & 511u;
                base = pageIdx << 11u;
                rowOff = (dpsm == GS_PSM_CT32) ? pageTblAccel.c32Row0[curY & 31u] : pageTblAccel.z32Row0[curY & 31u];
            }
            else if (fastSpanT8)
            {
                const uint32_t pageIdx = ((dbp >> 5u) + (curY >> 6u) * t8PagesPerRow + (x >> 7u)) & 511u;
                base = pageIdx << 13u;
                rowOff = pageTblAccel.p8RowOff[0u][curY & 63u];
            }
            else
            {
                const GSMem::PageSpanInfo span = GSMem::GetPageSpan(dpsm, dbp, dbw, x, curY);
                base = span.pagePixelBase;
                rowOff = span.rowOff;
            }
            const uint32_t pageStartX = x & ~pageMaskX;
            const uint32_t spanEndX = std::min<uint32_t>(xEnd, pageStartX + pageW);
            uint32_t px = x - pageStartX;
            const uint32_t pxEnd = spanEndX - pageStartX;

            switch (dpsm)
            {
            case GS_PSM_CT32:
            case GS_PSM_Z32:
                if (base + 2048u <= vramWords)
                {
                    u32 *const vramBase32 = vram32 + base;
#if defined(__AVX2__)
                    while (px < pxEnd && (px & 7u) != 0u)
                    {
                        if ((px & 3u) == 0u && px + 4u <= pxEnd && rowOff[px + 3u] == rowOff[px] + 3u)
                        {
                            const __m128i pix4 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src));
                            _mm_storeu_si128(reinterpret_cast<__m128i *>(vramBase32 + rowOff[px]), pix4);
                            px += 4u;
                            src += 16u;
                            break;
                        }
                        uint32_t val;
                        std::memcpy(&val, src, 4u);
                        vramBase32[rowOff[px]] = val;
                        ++px;
                        src += 4u;
                    }
                    for (; px + 8u <= pxEnd; px += 8u, src += 32u)
                    {
                        const __m256i pix8 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src));
                        gsStoreBlock8(vramBase32 + rowOff[px], pix8);
                    }
                    if (px + 4u <= pxEnd && (px & 3u) == 0u && rowOff[px + 3u] == rowOff[px] + 3u)
                    {
                        const __m128i pix4 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src));
                        _mm_storeu_si128(reinterpret_cast<__m128i *>(vramBase32 + rowOff[px]), pix4);
                        px += 4u;
                        src += 16u;
                    }
#endif
                    for (; px < pxEnd; ++px, src += 4u)
                    {
                        uint32_t val;
                        std::memcpy(&val, src, 4u);
                        vramBase32[rowOff[px]] = val;
                    }
                }
                else
                {
#if defined(__AVX2__)
                    while (px < pxEnd && (px & 7u) != 0u)
                    {
                        if ((px & 3u) == 0u && px + 4u <= pxEnd && rowOff[px + 3u] == rowOff[px] + 3u &&
                            ((base + rowOff[px]) & 0xFFFFFu) <= 0xFFFFCu)
                        {
                            const __m128i pix4 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src));
                            _mm_storeu_si128(reinterpret_cast<__m128i *>(vram32 + ((base + rowOff[px]) & 0xFFFFFu)), pix4);
                            px += 4u;
                            src += 16u;
                            break;
                        }
                        uint32_t val;
                        std::memcpy(&val, src, 4u);
                        vram32[(base + rowOff[px]) & 0xFFFFFu] = val;
                        ++px;
                        src += 4u;
                    }
                    for (; px + 8u <= pxEnd; px += 8u, src += 32u)
                    {
                        const __m256i pix8 = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(src));
                        gsStoreBlock8(vram32 + ((base + rowOff[px]) & 0xFFFFFu), pix8);
                    }
                    if (px + 4u <= pxEnd && (px & 3u) == 0u && rowOff[px + 3u] == rowOff[px] + 3u &&
                        ((base + rowOff[px]) & 0xFFFFFu) <= 0xFFFFCu)
                    {
                        const __m128i pix4 = _mm_loadu_si128(reinterpret_cast<const __m128i *>(src));
                        _mm_storeu_si128(reinterpret_cast<__m128i *>(vram32 + ((base + rowOff[px]) & 0xFFFFFu)), pix4);
                        px += 4u;
                        src += 16u;
                    }
#endif
                    for (; px < pxEnd; ++px, src += 4u)
                    {
                        uint32_t val;
                        std::memcpy(&val, src, 4u);
                        vram32[(base + rowOff[px]) & 0xFFFFFu] = val;
                    }
                }
                break;
            case GS_PSM_CT24:
            case GS_PSM_Z24:
                for (; px < pxEnd; ++px, src += 3u)
                {
                    const uint32_t val = static_cast<uint32_t>(src[0]) |
                                         (static_cast<uint32_t>(src[1]) << 8u) |
                                         (static_cast<uint32_t>(src[2]) << 16u);
                    const uint32_t idx = (base + rowOff[px]) & 0xFFFFFu;
                    vram32[idx] = (vram32[idx] & 0xFF000000u) | val;
                }
                break;
            case GS_PSM_CT16:
            case GS_PSM_CT16S:
            case GS_PSM_Z16:
            case GS_PSM_Z16S:
                if (base <= 0x1FC000u)
                {
                    u16 *const vramBase16 = vram16 + base;
                    for (; px + 4u <= pxEnd; px += 4u, src += 8u)
                    {
                        uint16_t v0, v1, v2, v3;
                        std::memcpy(&v0, src + 0, 2u);
                        std::memcpy(&v1, src + 2, 2u);
                        std::memcpy(&v2, src + 4, 2u);
                        std::memcpy(&v3, src + 6, 2u);
                        vramBase16[rowOff[px + 0u]] = v0;
                        vramBase16[rowOff[px + 1u]] = v1;
                        vramBase16[rowOff[px + 2u]] = v2;
                        vramBase16[rowOff[px + 3u]] = v3;
                    }
                    for (; px < pxEnd; ++px, src += 2u)
                    {
                        uint16_t val;
                        std::memcpy(&val, src, 2u);
                        vramBase16[rowOff[px]] = val;
                    }
                }
                else
                {
                    for (; px < pxEnd; ++px, src += 2u)
                    {
                        uint16_t val;
                        std::memcpy(&val, src, 2u);
                        vram16[(base + rowOff[px]) & 0x1FFFFFu] = val;
                    }
                }
                break;
            case GS_PSM_T8:
            {
                if (base <= 0x3FC000u)
                {
                    const uint32_t py = curY & 63u;
                    const uint16_t contig8Mask = p8Accel->contig8[dbpBlockMod][py];
                    const uint32_t contig4Mask = p8Accel->contig4[dbpBlockMod][py];
                    uint8_t *const vramBase = m_vram + base;
                    while (px < pxEnd && (px & 7u) != 0u)
                    {
                        if ((px & 3u) == 0u && px + 4u <= pxEnd && ((contig4Mask >> (px >> 2u)) & 1u))
                        {
                            std::memcpy(vramBase + rowOff[px], src, 4u);
                            px += 4u;
                            src += 4;
                            break;
                        }
                        vramBase[rowOff[px]] = *src;
                        ++px;
                        ++src;
                    }
                    for (; px + 8u <= pxEnd; px += 8u, src += 8)
                    {
                        if ((contig8Mask >> (px >> 3u)) & 1u)
                        {
                            std::memcpy(vramBase + rowOff[px], src, 8u);
                        }
                        else if (((contig4Mask >> (px >> 2u)) & 0x3u) == 0x3u)
                        {
                            std::memcpy(vramBase + rowOff[px + 0u], src + 0, 4u);
                            std::memcpy(vramBase + rowOff[px + 4u], src + 4, 4u);
                        }
                        else
                        {
                            vramBase[rowOff[px + 0u]] = src[0];
                            vramBase[rowOff[px + 1u]] = src[1];
                            vramBase[rowOff[px + 2u]] = src[2];
                            vramBase[rowOff[px + 3u]] = src[3];
                            vramBase[rowOff[px + 4u]] = src[4];
                            vramBase[rowOff[px + 5u]] = src[5];
                            vramBase[rowOff[px + 6u]] = src[6];
                            vramBase[rowOff[px + 7u]] = src[7];
                        }
                    }
                    if (px + 4u <= pxEnd && (px & 3u) == 0u && ((contig4Mask >> (px >> 2u)) & 1u))
                    {
                        std::memcpy(vramBase + rowOff[px], src, 4u);
                        px += 4u;
                        src += 4;
                    }
                    for (; px < pxEnd; ++px, ++src)
                        vramBase[rowOff[px]] = *src;
                }
                else
                {
                    for (; px < pxEnd; ++px, ++src)
                        m_vram[(base + rowOff[px]) & 0x3FFFFFu] = *src;
                }
                break;
            }
            case GS_PSM_T8H:
                for (; px < pxEnd; ++px, ++src)
                    m_vram[(((base + rowOff[px]) & 0xFFFFFu) * 4u) + 3u] = *src;
                break;
            case GS_PSM_T4:
                while (px + 1u < pxEnd && (nibPos & 1u) == 0u)
                {
                    const uint8_t packed = data[nibPos >> 1u];
                    const uint32_t nib0 = base + rowOff[px];
                    uint8_t &b0 = m_vram[(nib0 >> 1u) & 0x3FFFFFu];
                    const uint32_t sh0 = (nib0 & 1u) << 2u;
                    b0 = static_cast<uint8_t>((b0 & ~(0x0Fu << sh0)) | ((packed & 0x0Fu) << sh0));

                    const uint32_t nib1 = base + rowOff[px + 1u];
                    uint8_t &b1 = m_vram[(nib1 >> 1u) & 0x3FFFFFu];
                    const uint32_t sh1 = (nib1 & 1u) << 2u;
                    b1 = static_cast<uint8_t>((b1 & ~(0x0Fu << sh1)) | ((packed >> 4u) << sh1));

                    px += 2u;
                    nibPos += 2u;
                }
                while (px < pxEnd)
                {
                    const uint8_t nibVal = (data[nibPos >> 1u] >> ((nibPos & 1u) << 2u)) & 0x0Fu;
                    const uint32_t nib = base + rowOff[px];
                    uint8_t &b = m_vram[(nib >> 1u) & 0x3FFFFFu];
                    const uint32_t sh = (nib & 1u) << 2u;
                    b = static_cast<uint8_t>((b & ~(0x0Fu << sh)) | (nibVal << sh));
                    ++px;
                    ++nibPos;
                }
                break;
            case GS_PSM_T4HL:
                for (; px < pxEnd; ++px, ++nibPos)
                {
                    const uint8_t nibVal = (data[nibPos >> 1u] >> ((nibPos & 1u) << 2u)) & 0x0Fu;
                    uint8_t &alphaByte = m_vram[(((base + rowOff[px]) & 0xFFFFFu) * 4u) + 3u];
                    alphaByte = static_cast<uint8_t>((alphaByte & 0xF0u) | nibVal);
                }
                break;
            case GS_PSM_T4HH:
                for (; px < pxEnd; ++px, ++nibPos)
                {
                    const uint8_t nibVal = (data[nibPos >> 1u] >> ((nibPos & 1u) << 2u)) & 0x0Fu;
                    uint8_t &alphaByte = m_vram[(((base + rowOff[px]) & 0xFFFFFu) * 4u) + 3u];
                    alphaByte = static_cast<uint8_t>((alphaByte & 0x0Fu) | (nibVal << 4u));
                }
                break;
            default:
                break;
            }
            x = spanEndX;
        }
        left -= rowTake;
        curLocalX = 0u;
        ++curY;
    }

    m_transferState.copiedPixels += availPixels;
    if (m_transferState.copiedPixels >= m_transferState.totalPixels)
    {
        m_transferState.direction = 3u;
        m_transferState.totalPixels = 0u;
    }
    else
    {
        m_transferState.x = dsax + (m_transferState.copiedPixels % rrw);
        m_transferState.y = dsay + (m_transferState.copiedPixels / rrw);
    }
}

void GSCpuBackend::PerformLocalToLocalTransfer()
{
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t total = rrw * rrh;
    if (total == 0u)
    {
        m_transferState.direction = 3u;
        return;
    }
    const uint32_t dbp = m_transfer.bitbltbuf.dbp;
    const uint32_t dbw = std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u);
    const uint8_t dpsm = m_transfer.bitbltbuf.dpsm;
    markDirtyRegionUnlocked(dpsm, dbp, dbw, m_transfer.trxpos.dsax, m_transfer.trxpos.dsay, rrw, rrh);

    for (uint32_t pixel = 0; pixel < total; ++pixel)
    {
        uint32_t x = pixel % rrw;
        uint32_t y = pixel / rrw;
        if ((m_transfer.trxpos.dir & 0x2u) != 0u)
            x = rrw - x - 1u;
        if ((m_transfer.trxpos.dir & 0x1u) != 0u)
            y = rrh - y - 1u;

        const uint32_t value = ReadVramUnlocked(m_transfer.bitbltbuf.spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u),
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        WriteVramUnlocked(m_transfer.bitbltbuf.dpsm,
                          m_transfer.bitbltbuf.dbp,
                          std::max<uint32_t>(m_transfer.bitbltbuf.dbw, 1u),
                          x + m_transfer.trxpos.dsax,
                          y + m_transfer.trxpos.dsay,
                          value);
    }

    m_transferState.copiedPixels = total;
    m_transferState.direction = 3u;
}

void GSCpuBackend::PerformLocalToHostTransfer()
{
    m_localToHostBuffer.clear();
    m_localToHostReadPos = 0u;
    if (!m_vram)
        return;

    const uint32_t rrw = m_transfer.trxreg.rrw;
    const uint32_t rrh = m_transfer.trxreg.rrh;
    const uint32_t sbw = std::max<uint32_t>(m_transfer.bitbltbuf.sbw, 1u);
    const uint8_t spsm = m_transfer.bitbltbuf.spsm;
    const uint32_t bpp = static_cast<uint32_t>(GSMem::BitsPerPixel(static_cast<GSMem::PixelStorageMode>(spsm)));
    const uint32_t total = rrw * rrh;
    m_localToHostBuffer.reserve((static_cast<size_t>(total) * bpp + 7u) / 8u);

    for (uint32_t pixel = 0u; pixel < total; ++pixel)
    {
        const uint32_t x = pixel % rrw;
        const uint32_t y = pixel / rrw;
        const uint32_t value = ReadVramUnlocked(spsm,
                                                m_transfer.bitbltbuf.sbp,
                                                sbw,
                                                x + m_transfer.trxpos.ssax,
                                                y + m_transfer.trxpos.ssay);
        switch (bpp)
        {
        case 32:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 24u));
            break;
        case 24:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 16u));
            break;
        case 16:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value >> 8u));
            break;
        case 8:
            m_localToHostBuffer.push_back(static_cast<uint8_t>(value));
            break;
        case 4:
        {
            if ((pixel & 1u) != 0u)
                break;
            uint32_t next = 0u;
            if (pixel + 1u < total)
            {
                const uint32_t nextPixel = pixel + 1u;
                const uint32_t nextX = nextPixel % rrw;
                const uint32_t nextY = nextPixel / rrw;
                next = ReadVramUnlocked(spsm, m_transfer.bitbltbuf.sbp, sbw,
                                        nextX + m_transfer.trxpos.ssax,
                                        nextY + m_transfer.trxpos.ssay);
            }
            m_localToHostBuffer.push_back(static_cast<uint8_t>((value & 0x0Fu) | ((next & 0x0Fu) << 4u)));
            break;
        }
        default:
            break;
        }
    }

    m_transferState.copiedPixels = total;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size();
}

uint32_t GSCpuBackend::ConsumeLocalToHostBytes(uint8_t *dst, uint32_t maxBytes)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!dst || maxBytes == 0u || m_localToHostReadPos >= m_localToHostBuffer.size())
        return 0u;
    const size_t count = std::min<size_t>(maxBytes, m_localToHostBuffer.size() - m_localToHostReadPos);
    std::memcpy(dst, m_localToHostBuffer.data() + m_localToHostReadPos, count);
    m_localToHostReadPos += count;
    m_transferState.localToHostPendingBytes = m_localToHostBuffer.size() - m_localToHostReadPos;
    return static_cast<uint32_t>(count);
}

bool GSCpuBackend::ClearFramebuffer(const GSContext &context, uint32_t rgba)
{
    static const bool s_profClr = isEnvFlagEnabled("DOTHACK_PROFILE");
    const auto clrT0 = s_profClr ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    struct ClrProfGuard
    {
        bool enabled;
        std::chrono::steady_clock::time_point t0;
        ~ClrProfGuard()
        {
            if (enabled)
            {
                const auto t1 = std::chrono::steady_clock::now();
                g_profClearUs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()), std::memory_order_relaxed);
                g_profClearCalls.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    } clrProfGuard{s_profClr, clrT0};
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || context.frame.fbw == 0u)
        return false;

    const uint32_t x0 = context.scissor.x0;
    const uint32_t x1 = std::max<uint32_t>(x0, context.scissor.x1);
    const uint32_t y0 = context.scissor.y0;
    const uint32_t y1 = std::max<uint32_t>(y0, context.scissor.y1);
    uint8_t r = static_cast<uint8_t>(rgba);
    uint8_t g = static_cast<uint8_t>(rgba >> 8u);
    uint8_t b = static_cast<uint8_t>(rgba >> 16u);
    uint8_t a = static_cast<uint8_t>(rgba >> 24u);
    if ((context.fba & 1ull) != 0ull && context.frame.psm != GS_PSM_CT24)
        a |= 0x80u;

    const uint32_t fbp = GSInternal::framePageBaseToBlock(context.frame.fbp);
    const uint32_t fbw = std::max<uint32_t>(context.frame.fbw, 1u);
    markDirtyRegionUnlocked(context.frame.psm, fbp, fbw, x0, y0, x1 - x0 + 1u, y1 - y0 + 1u);
    if (s_profClr)
    {
        g_profClrPx.fetch_add(static_cast<uint64_t>(x1 - x0 + 1u) * static_cast<uint64_t>(y1 - y0 + 1u), std::memory_order_relaxed);
        if (context.frame.psm == GS_PSM_CT32 || context.frame.psm == GS_PSM_CT24) g_profClrCt32.fetch_add(1u, std::memory_order_relaxed);
        else g_profClrCt16.fetch_add(1u, std::memory_order_relaxed);
        if (context.frame.fbmsk != 0u) g_profClrMasked.fetch_add(1u, std::memory_order_relaxed);
    }
    if (context.frame.psm == GS_PSM_CT32 || context.frame.psm == GS_PSM_CT24)
    {
        const uint32_t source = static_cast<uint32_t>(r) |
                                (static_cast<uint32_t>(g) << 8u) |
                                (static_cast<uint32_t>(b) << 16u) |
                                (static_cast<uint32_t>(a) << 24u);
        const uint32_t effMask = (context.frame.psm == GS_PSM_CT24) ? (context.frame.fbmsk | 0xFF000000u) : context.frame.fbmsk;
        u32 *const vram32 = reinterpret_cast<u32 *>(m_vram);

        if (effMask == 0u)
        {
            const uint32_t xPageFirst = (x0 + 63u) >> 6u;
            const uint32_t xPageEnd = (x1 + 1u) >> 6u;
            const uint32_t yPageFirst = (y0 + 31u) >> 5u;
            const uint32_t yPageEnd = (y1 + 1u) >> 5u;
            const bool hasInterior = (xPageEnd > xPageFirst) && (yPageEnd > yPageFirst);
            if (hasInterior)
            {
                const uint32_t basePage = fbp >> 5u;
                for (uint32_t py = yPageFirst; py < yPageEnd; ++py)
                {
                    const uint32_t rowBase = basePage + py * fbw;
                    for (uint32_t px = xPageFirst; px < xPageEnd; ++px)
                    {
                        std::fill_n(vram32 + (((rowBase + px) & 511u) << 11u), 2048u, source);
                    }
                }
            }

            auto fillSpanC32 = [&](uint32_t y, uint32_t rx0, uint32_t rx1)
            {
                if (rx0 > rx1)
                    return;
                const u16 *const rowTbl = GSMem::GetPageTableRowC32(fbp, y);
                const uint32_t pageRow = (fbp >> 5u) + (y >> 5u) * fbw;
                uint32_t x = rx0;
                while (x <= rx1)
                {
                    const uint32_t pageCol = x >> 6u;
                    const uint32_t pageEndX = std::min<uint32_t>(rx1, (pageCol << 6u) + 63u);
                    u32 *const pagePtr = vram32 + (((pageRow + pageCol) & 511u) << 11u);
                    const uint32_t lxEnd = pageEndX & 63u;
                    for (uint32_t lx = x & 63u; lx <= lxEnd; ++lx)
                        pagePtr[rowTbl[lx]] = source;
                    x = pageEndX + 1u;
                }
            };

            if (hasInterior)
            {
                const uint32_t iy0 = yPageFirst << 5u;
                const uint32_t iy1 = (yPageEnd << 5u) - 1u;
                const uint32_t ix0 = xPageFirst << 6u;
                const uint32_t ix1 = (xPageEnd << 6u) - 1u;
                for (uint32_t y = y0; y <= y1; ++y)
                {
                    if (y >= iy0 && y <= iy1)
                    {
                        if (x0 < ix0)
                            fillSpanC32(y, x0, ix0 - 1u);
                        if (ix1 < x1)
                            fillSpanC32(y, ix1 + 1u, x1);
                    }
                    else
                    {
                        fillSpanC32(y, x0, x1);
                    }
                }
            }
            else
            {
                for (uint32_t y = y0; y <= y1; ++y)
                    fillSpanC32(y, x0, x1);
            }
        }
        else
        {
            const uint32_t sourceMasked = source & ~effMask;
            for (uint32_t y = y0; y <= y1; ++y)
            {
                const u16 *const rowTbl = GSMem::GetPageTableRowC32(fbp, y);
                const uint32_t pageRow = (fbp >> 5u) + (y >> 5u) * fbw;
                uint32_t x = x0;
                while (x <= x1)
                {
                    const uint32_t pageCol = x >> 6u;
                    const uint32_t pageEndX = std::min<uint32_t>(x1, (pageCol << 6u) + 63u);
                    u32 *const pagePtr = vram32 + (((pageRow + pageCol) & 511u) << 11u);
                    const uint32_t lxEnd = pageEndX & 63u;
                    for (uint32_t lx = x & 63u; lx <= lxEnd; ++lx)
                    {
                        const u16 off = rowTbl[lx];
                        pagePtr[off] = sourceMasked | (pagePtr[off] & effMask);
                    }
                    x = pageEndX + 1u;
                }
            }
        }
        return true;
    }

    if (context.frame.psm == GS_PSM_CT16 || context.frame.psm == GS_PSM_CT16S)
    {
        const uint16_t source = encodeFramePixelPSMCT16(r, g, b, a);
        const uint16_t mask = static_cast<uint16_t>(context.frame.fbmsk);
        uint16_t *const vram16 = reinterpret_cast<uint16_t *>(m_vram);
        const uint16_t sourceMasked = static_cast<uint16_t>(source & ~mask);
        for (uint32_t y = y0; y <= y1; ++y)
        {
            uint32_t x = x0;
            while (x <= x1)
            {
                const GSMem::PageSpanInfo span = GSMem::GetPageSpan(context.frame.psm, fbp, fbw, x, y);
                const uint32_t pageStartX = x & ~63u;
                const uint32_t pageEndX = std::min<uint32_t>(x1, pageStartX + 63u);
                const uint32_t base = span.pagePixelBase;
                const uint16_t *const rowOff = span.rowOff;
                uint32_t lx = x - pageStartX;
                const uint32_t lxEnd = pageEndX - pageStartX;
                if (mask == 0u)
                {
                    for (; lx <= lxEnd; ++lx)
                        vram16[(base + rowOff[lx]) & 0x1FFFFFu] = source;
                }
                else
                {
                    for (; lx <= lxEnd; ++lx)
                    {
                        const uint32_t idx = (base + rowOff[lx]) & 0x1FFFFFu;
                        vram16[idx] = static_cast<uint16_t>(sourceMasked | (vram16[idx] & mask));
                    }
                }
                x = pageEndX + 1u;
            }
        }
        return true;
    }
    return false;
}

bool GSCpuBackend::CopyFrameToHostRgba(const GSFrameReg &frame,
                                       uint32_t width,
                                       uint32_t height,
                                       std::vector<uint8_t> &outPixels,
                                       bool preserveAlpha,
                                       bool useLocalMemoryLayout,
                                       bool frameBaseIsPages,
                                       uint32_t sourceOriginX,
                                       uint32_t sourceOriginY) const
{
    static const bool s_profCopy = isEnvFlagEnabled("DOTHACK_PROFILE");
    const auto copyT0 = s_profCopy ? std::chrono::steady_clock::now() : std::chrono::steady_clock::time_point{};
    struct CopyProfGuard
    {
        bool enabled;
        std::chrono::steady_clock::time_point t0;
        ~CopyProfGuard()
        {
            if (enabled)
            {
                const auto t1 = std::chrono::steady_clock::now();
                g_profCopyHostUs.fetch_add(static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count()), std::memory_order_relaxed);
                g_profCopyHostCalls.fetch_add(1u, std::memory_order_relaxed);
            }
        }
    } copyProfGuard{s_profCopy, copyT0};
    if (!m_vram || m_vramSize == 0u)
        return false;

    const size_t frameBufferBytes = static_cast<size_t>(kHostFrameWidth) * static_cast<size_t>(kHostFrameHeight) * 4u;
    if (outPixels.size() != frameBufferBytes)
        outPixels.resize(frameBufferBytes);
    const uint32_t baseBytes = frameBaseIsPages ? frame.fbp * 8192u : frame.fbp * 256u;
    const uint32_t basePtr = frameBaseIsPages ? GSInternal::framePageBaseToBlock(frame.fbp) : frame.fbp;
    const uint32_t fbw = frame.fbw ? frame.fbw : kHostFrameWidth / 64u;
    const uint32_t bytesPerPixel = (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S) ? 2u : 4u;
    const uint32_t stride = fbw * 64u * bytesPerPixel;

    if (useLocalMemoryLayout && (frame.psm == GS_PSM_CT32 || frame.psm == GS_PSM_CT24))
    {
        const uint8_t *const vram = m_vram;
        const bool isCt32 = (frame.psm == GS_PSM_CT32);
        const bool copyAlpha = preserveAlpha && isCt32;
        for (uint32_t y = 0; y < height; ++y)
        {
            const uint32_t sy = sourceOriginY + y;
            const u16 *const rowTbl = GSMem::GetPageTableRowC32(basePtr, sy);
            const uint32_t pageRow = (basePtr >> 5u) + (sy >> 5u) * fbw;
            uint8_t *const dst = outPixels.data() + y * kHostFrameWidth * 4u;
            for (uint32_t x = 0; x < width;)
            {
                const uint32_t sx0 = sourceOriginX + x;
                const uint32_t pageCol = sx0 >> 6u;
                const uint32_t pageBaseWord = (pageRow + pageCol) << 11u;
                const uint32_t spanEnd = std::min<uint32_t>(width, x + (64u - (sx0 & 63u)));
                for (uint32_t px = sx0 & 63u; x < spanEnd; ++x, ++px)
                {
                    const uint32_t wordIdx = (pageBaseWord + rowTbl[px]) & 0xFFFFFu;
                    uint32_t color;
                    std::memcpy(&color, vram + wordIdx * 4u, sizeof(color));
                    if (!copyAlpha)
                        color |= 0xFF000000u;
                    std::memcpy(dst + x * 4u, &color, sizeof(color));
                }
            }
        }
        return true;
    }

    std::fill(outPixels.begin(), outPixels.end(), 0u);
    for (uint32_t y = 0; y < height; ++y)
    {
        uint8_t *dst = outPixels.data() + y * kHostFrameWidth * 4u;
        for (uint32_t x = 0; x < width; ++x)
        {
            const uint32_t sx = sourceOriginX + x;
            const uint32_t sy = sourceOriginY + y;
            if (frame.psm == GS_PSM_CT32 || frame.psm == GS_PSM_CT24)
            {
                uint32_t color = 0u;
                if (useLocalMemoryLayout)
                    color = ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy);
                else
                {
                    const uint32_t pixelBytes = frame.psm == GS_PSM_CT24 ? 3u : 4u;
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * pixelBytes;
                    if (offset + pixelBytes > m_vramSize)
                        return false;
                    color = m_vram[offset] | (static_cast<uint32_t>(m_vram[offset + 1u]) << 8u) |
                            (static_cast<uint32_t>(m_vram[offset + 2u]) << 16u);
                    if (pixelBytes == 4u)
                        color |= static_cast<uint32_t>(m_vram[offset + 3u]) << 24u;
                }
                dst[x * 4u] = static_cast<uint8_t>(color);
                dst[x * 4u + 1u] = static_cast<uint8_t>(color >> 8u);
                dst[x * 4u + 2u] = static_cast<uint8_t>(color >> 16u);
                dst[x * 4u + 3u] = preserveAlpha && frame.psm != GS_PSM_CT24 ? static_cast<uint8_t>(color >> 24u) : 255u;
            }
            else if (frame.psm == GS_PSM_CT16 || frame.psm == GS_PSM_CT16S)
            {
                uint16_t color = 0u;
                if (useLocalMemoryLayout)
                    color = static_cast<uint16_t>(ReadVramUnlocked(frame.psm, basePtr, fbw, sx, sy));
                else
                {
                    const uint64_t offset = static_cast<uint64_t>(baseBytes) + static_cast<uint64_t>(sy) * stride + static_cast<uint64_t>(sx) * 2u;
                    if (offset + 2u > m_vramSize)
                        return false;
                    std::memcpy(&color, m_vram + offset, sizeof(color));
                }
                const uint32_t r = color & 31u;
                const uint32_t g = (color >> 5u) & 31u;
                const uint32_t b = (color >> 10u) & 31u;
                dst[x * 4u] = static_cast<uint8_t>((r << 3u) | (r >> 2u));
                dst[x * 4u + 1u] = static_cast<uint8_t>((g << 3u) | (g >> 2u));
                dst[x * 4u + 2u] = static_cast<uint8_t>((b << 3u) | (b >> 2u));
                dst[x * 4u + 3u] = preserveAlpha ? ((color & 0x8000u) ? 0x80u : 0u) : 255u;
            }
            else
            {
                outPixels.clear();
                return false;
            }
        }
    }
    return true;
}

PresentationFrame GSCpuBackend::Present(const GSPresentationRequest &request)
{
    // Snapshot local memory under the backend lock, then perform the expensive
    // display conversion without holding the producer-side raster lock.
    thread_local std::vector<uint8_t> snapshot;
    SnapshotVram(snapshot);
    if (snapshot.empty())
        return {};

    thread_local GSCpuBackend snapshotBackend;
    if (snapshotBackend.m_vram == nullptr)
    {
        snapshotBackend.Initialize(snapshot.data(), static_cast<uint32_t>(snapshot.size()));
    }
    else
    {
        snapshotBackend.m_vram = snapshot.data();
        snapshotBackend.m_vramSize = static_cast<uint32_t>(snapshot.size());
    }
    return snapshotBackend.PresentFromLocalMemory(request);
}

PresentationFrame GSCpuBackend::PresentFromLocalMemory(const GSPresentationRequest &request)
{
    PresentationFrame result{};
    const GSPmodeState pmode = decodePmode(request.pmode);
    // Present full framebuffer lines directly to the progressive host surface without dropping alternating fields.
    const GSFrameReg displayFrame1 = decodeDisplayFrame(request.dispfb1);
    const GSFrameReg displayFrame2 = decodeDisplayFrame(request.dispfb2);
    const GSDisplayReadOrigin origin1 = decodeDisplayReadOrigin(request.dispfb1);
    const GSDisplayReadOrigin origin2 = decodeDisplayReadOrigin(request.dispfb2);
    uint32_t width1 = 0u, height1 = 0u, width2 = 0u, height2 = 0u;
    decodeDisplaySize(request.display1, width1, height1);
    decodeDisplaySize(request.display2, width2, height2);
    const bool valid1 = pmode.enableCrt1 && hasDisplaySetup(request.display1, displayFrame1);
    const bool valid2 = pmode.enableCrt2 && hasDisplaySetup(request.display2, displayFrame2);
    if (!valid1 && !valid2)
        return result;

    auto copySource = [&](const GSFrameReg &displayFrame,
                          const GSDisplayReadOrigin &origin,
                          uint32_t width,
                          uint32_t height,
                          bool allowPreferred,
                          bool preserveAlpha,
                          GSFrameReg &selected,
                          std::vector<uint8_t> &pixels,
                          bool &usedPreferred) -> bool
    {
        selected = displayFrame;
        pixels.clear();
        usedPreferred = false;
        if (allowPreferred && request.hasPreferredSource && request.preferredDestFbp == displayFrame.fbp &&
            (request.preferredSource.fbw != 0u || request.preferredSource.fbp != displayFrame.fbp) &&
            CopyFrameToHostRgba(request.preferredSource, width, height, pixels, preserveAlpha, true, false, 0u, 0u))
        {
            selected = request.preferredSource;
            usedPreferred = true;
        }
        if (pixels.empty() && !CopyFrameToHostRgba(displayFrame, width, height, pixels, preserveAlpha, true, true, origin.x, origin.y))
            return false;

        if (!usedPreferred && displayFrame.fbp == 0u && countNonBlackPixels(pixels, width, height) == 0u)
        {
            for (const GSFrameReg &candidate : request.contextFrames)
            {
                if (candidate.fbp == selected.fbp && candidate.fbw == selected.fbw && candidate.psm == selected.psm)
                    continue;
                std::vector<uint8_t> candidatePixels;
                if (!CopyFrameToHostRgba(candidate, width, height, candidatePixels, preserveAlpha, true, true, 0u, 0u))
                    continue;
                if (countNonBlackPixels(candidatePixels, width, height) == 0u)
                    continue;
                selected = candidate;
                pixels.swap(candidatePixels);
                break;
            }
        }
        return true;
    };

    if (valid1 && valid2)
    {
        GSFrameReg selected1{}, selected2{};
        std::vector<uint8_t> crt1, crt2;
        bool preferred1 = false, preferred2 = false;
        if (copySource(displayFrame1, origin1, width1, height1, false, true, selected1, crt1, preferred1) &&
            copySource(displayFrame2, origin2, width2, height2, false, true, selected2, crt2, preferred2))
        {
            result.width = std::max(width1, width2);
            result.height = std::max(height1, height2);
            result.pixels.assign(kHostFrameWidth * kHostFrameHeight * 4u, 0u);
            const uint8_t bgR = static_cast<uint8_t>(request.bgcolor);
            const uint8_t bgG = static_cast<uint8_t>(request.bgcolor >> 8u);
            const uint8_t bgB = static_cast<uint8_t>(request.bgcolor >> 16u);
            for (uint32_t y = 0; y < result.height; ++y)
                for (uint32_t x = 0; x < result.width; ++x)
                {
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    dst[0] = bgR;
                    dst[1] = bgG;
                    dst[2] = bgB;
                    dst[3] = pmode.alp;
                }
            if (!pmode.slbg)
                for (uint32_t y = 0; y < height2; ++y)
                    std::memcpy(result.pixels.data() + y * kHostFrameWidth * 4u, crt2.data() + y * kHostFrameWidth * 4u, width2 * 4u);
            for (uint32_t y = 0; y < height1; ++y)
                for (uint32_t x = 0; x < width1; ++x)
                {
                    const uint8_t *src = crt1.data() + (y * kHostFrameWidth + x) * 4u;
                    uint8_t *dst = result.pixels.data() + (y * kHostFrameWidth + x) * 4u;
                    const uint32_t factor = pmode.mmod ? pmode.alp : std::min<uint32_t>(255u, static_cast<uint32_t>(src[3]) * 2u);
                    dst[0] = blendPresentationChannel(src[0], dst[0], factor);
                    dst[1] = blendPresentationChannel(src[1], dst[1], factor);
                    dst[2] = blendPresentationChannel(src[2], dst[2], factor);
                    dst[3] = pmode.amod ? dst[3] : src[3];
                }
            normalizePresentationAlpha(result.pixels, result.width, result.height);
            result.displayFbp = displayFrame1.fbp;
            result.sourceFbp = selected1.fbp;
            return result;
        }
    }

    const GSFrameReg &displayFrame = valid1 ? displayFrame1 : displayFrame2;
    const GSDisplayReadOrigin &origin = valid1 ? origin1 : origin2;
    result.width = valid1 ? width1 : width2;
    result.height = valid1 ? height1 : height2;
    GSFrameReg selected = displayFrame;
    if (!copySource(displayFrame, origin, result.width, result.height, true, false, selected, result.pixels, result.usedPreferred))
        return {};
    normalizePresentationAlpha(result.pixels, result.width, result.height);
    result.displayFbp = displayFrame.fbp;
    result.sourceFbp = selected.fbp;
    return result;
}

const uint32_t *GSCpuBackend::resolveDecodedTextureRgba(const GSDrawState &state,
                                                        uint64_t &outDecodeSeq,
                                                        uint64_t &outHash64,
                                                        int &outW,
                                                        int &outH)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    outDecodeSeq = 0u;
    outHash64 = 0u;
    outW = state.textureWidth;
    outH = state.textureHeight;
    if (!m_vram || state.textureWidth <= 0 || state.textureHeight <= 0)
        return nullptr;

    const uint32_t *px = getOrDecodeTextureUnlocked(state);
    if (!px)
        return nullptr;
    const DecodedTexEntry &slot = m_decodedTexCache[m_lastDecodedTexIdx];
    outDecodeSeq = slot.decodeSeq;
    outHash64 = slot.hash64;
    outW = slot.key.texW;
    outH = slot.key.texH;
    return px;
}

PresentationFrame GSCpuBackend::presentFromLocalMemory(const GSPresentationRequest &request)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return PresentFromLocalMemory(request);
}

void GSCpuBackend::writeLinearRgbaToLocalMemory(uint32_t fbpPages,
                                                uint32_t fbw,
                                                uint8_t psm,
                                                uint32_t width,
                                                uint32_t height,
                                                const uint8_t *rgbaPixels)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || !rgbaPixels || width == 0u || height == 0u)
        return;

    const uint32_t baseBlock = GSInternal::framePageBaseToBlock(fbpPages);
    const uint32_t effBw = std::max<uint32_t>(fbw, 1u);
    markDirtyRegionUnlocked(psm, baseBlock, effBw, 0u, 0u, width, height);

    if (psm == GS_PSM_CT32 || psm == GS_PSM_CT24)
    {
        uint32_t *const vram32 = reinterpret_cast<uint32_t *>(m_vram);
        const bool keepDstAlpha = (psm == GS_PSM_CT24);
        for (uint32_t y = 0u; y < height; ++y)
        {
            const u16 *const rowTbl = GSMem::GetPageTableRowC32(baseBlock, y);
            const uint32_t pageRow = (baseBlock >> 5u) + (y >> 5u) * effBw;
            const uint8_t *const srcRow = rgbaPixels + static_cast<size_t>(y) * static_cast<size_t>(width) * 4u;
            for (uint32_t x = 0u; x < width;)
            {
                const uint32_t pageCol = x >> 6u;
                const uint32_t pageBaseWord = ((pageRow + pageCol) & 511u) << 11u;
                const uint32_t spanEnd = std::min<uint32_t>(width, x + (64u - (x & 63u)));
                for (uint32_t lx = x & 63u; x < spanEnd; ++x, ++lx)
                {
                    uint32_t val;
                    std::memcpy(&val, srcRow + static_cast<size_t>(x) * 4u, sizeof(val));
                    const uint32_t wordIdx = (pageBaseWord + rowTbl[lx]) & 0xFFFFFu;
                    if (keepDstAlpha)
                        val = (val & 0x00FFFFFFu) | (vram32[wordIdx] & 0xFF000000u);
                    vram32[wordIdx] = val;
                }
            }
        }
        return;
    }

    for (uint32_t y = 0u; y < height; ++y)
    {
        const uint8_t *const srcRow = rgbaPixels + static_cast<size_t>(y) * static_cast<size_t>(width) * 4u;
        for (uint32_t x = 0u; x < width; ++x)
        {
            uint32_t rgba;
            std::memcpy(&rgba, srcRow + static_cast<size_t>(x) * 4u, sizeof(rgba));
            const uint32_t px = (psm == GS_PSM_CT16 || psm == GS_PSM_CT16S)
                                    ? static_cast<uint32_t>(Rgba8888ToRgba5551(rgba))
                                    : rgba;
            WriteVramUnlocked(psm, baseBlock, effBw, x, y, px);
        }
    }
}

void GSCpuBackend::readLinearRgbaFromLocalMemory(uint32_t fbpPages,
                                                 uint32_t fbw,
                                                 uint8_t psm,
                                                 uint32_t width,
                                                 uint32_t height,
                                                 uint32_t *outRgbaPixels) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_vram || !outRgbaPixels || width == 0u || height == 0u)
        return;

    const uint32_t baseBlock = GSInternal::framePageBaseToBlock(fbpPages);
    const uint32_t effBw = std::max<uint32_t>(fbw, 1u);
    if (psm == GS_PSM_CT32 || psm == GS_PSM_CT24)
    {
        const uint32_t *const vram32 = reinterpret_cast<const uint32_t *>(m_vram);
        const uint32_t alphaOr = (psm == GS_PSM_CT24) ? 0x80000000u : 0u;
        for (uint32_t y = 0u; y < height; ++y)
        {
            const u16 *const rowTbl = GSMem::GetPageTableRowC32(baseBlock, y);
            const uint32_t pageRow = (baseBlock >> 5u) + (y >> 5u) * effBw;
            uint32_t *const dstRow = outRgbaPixels + static_cast<size_t>(y) * width;
            for (uint32_t x = 0u; x < width;)
            {
                const uint32_t pageCol = x >> 6u;
                const uint32_t pageBaseWord = ((pageRow + pageCol) & 511u) << 11u;
                const uint32_t spanEnd = std::min<uint32_t>(width, x + (64u - (x & 63u)));
                for (uint32_t lx = x & 63u; x < spanEnd; ++x, ++lx)
                    dstRow[x] = vram32[(pageBaseWord + rowTbl[lx]) & 0xFFFFFu] | alphaOr;
            }
        }
        return;
    }

    for (uint32_t y = 0u; y < height; ++y)
    {
        uint32_t *const dstRow = outRgbaPixels + static_cast<size_t>(y) * width;
        for (uint32_t x = 0u; x < width; ++x)
            dstRow[x] = ReadVramUnlocked(psm, baseBlock, effBw, x, y);
    }
}

namespace
{
    constexpr uint32_t kCpuBackendStateMagic = 0x55504347u; // "GCPU"
    constexpr uint32_t kCpuBackendStateVersion = 1u;
    constexpr uint32_t kMaxLocalToHostBufferBytes = 64u * 1024u * 1024u;

    template <typename T>
    void appendCpuPod(std::vector<uint8_t> &out, const T &value)
    {
        const uint8_t *bytes = reinterpret_cast<const uint8_t *>(&value);
        out.insert(out.end(), bytes, bytes + sizeof(T));
    }

    template <typename T>
    bool readCpuPod(const uint8_t *data, size_t size, size_t &offset, T &value)
    {
        if (!data || offset > size || sizeof(T) > size - offset)
            return false;
        std::memcpy(&value, data + offset, sizeof(T));
        offset += sizeof(T);
        return true;
    }
} // namespace

void GSCpuBackend::invalidateAfterVramRestoreUnlocked()
{
    m_texturePageCache.Invalidate();
    invalidateFastPagePool(this);
    for (auto &ce : m_clutLutCache)
        ce.valid = false;
    for (auto &te : m_decodedTexCache)
    {
        te.valid = false;
        te.hashNext = -1;
        te.lastUse = 0u;
    }
    m_decodedTexHashHead.fill(-1);
    m_clutSliceHash.fill(0u);
    m_clutSliceHashesDirty = true;
    m_cachedT8HashGen = UINT64_MAX;
    m_cachedT8Hash = 0u;
    m_dirtyVramPages.fill(~0ull);
    m_dirtyVramBlocks.fill(~0ull);
    m_writtenVramPages.fill(~0ull);
    m_writtenVramBlocks.fill(~0ull);
    m_anyDirtyVram = true;
    m_clutLutCacheNext = 0u;
    m_lastDecodedTexIdx = 0u;
    m_decodedTexUseClock = 0u;
    ++m_decodedTexSeq;
    ++m_texGen;
    ++m_clutGen;
}

void GSCpuBackend::invalidateAfterVramRestore()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    invalidateAfterVramRestoreUnlocked();
}

void GSCpuBackend::saveBackendState(std::vector<uint8_t> &out) const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    appendCpuPod(out, kCpuBackendStateMagic);
    appendCpuPod(out, kCpuBackendStateVersion);

    for (uint16_t entry : m_clut)
        appendCpuPod(out, entry);
    for (uint32_t cbp : m_clutCbp)
        appendCpuPod(out, cbp);

    // m_transfer
    appendCpuPod(out, m_transfer.bitbltbuf.sbp);
    appendCpuPod(out, m_transfer.bitbltbuf.sbw);
    appendCpuPod(out, m_transfer.bitbltbuf.spsm);
    appendCpuPod(out, m_transfer.bitbltbuf.dbp);
    appendCpuPod(out, m_transfer.bitbltbuf.dbw);
    appendCpuPod(out, m_transfer.bitbltbuf.dpsm);
    appendCpuPod(out, m_transfer.trxpos.ssax);
    appendCpuPod(out, m_transfer.trxpos.ssay);
    appendCpuPod(out, m_transfer.trxpos.dsax);
    appendCpuPod(out, m_transfer.trxpos.dsay);
    appendCpuPod(out, m_transfer.trxpos.dir);
    appendCpuPod(out, m_transfer.trxreg.rrw);
    appendCpuPod(out, m_transfer.trxreg.rrh);
    appendCpuPod(out, m_transfer.direction);

    // m_transferState
    appendCpuPod(out, m_transferState.x);
    appendCpuPod(out, m_transferState.y);
    appendCpuPod(out, m_transferState.totalPixels);
    appendCpuPod(out, m_transferState.copiedPixels);
    appendCpuPod(out, m_transferState.direction);
    const uint64_t pendingBytes = static_cast<uint64_t>(m_transferState.localToHostPendingBytes);
    appendCpuPod(out, pendingBytes);

    // m_localToHostBuffer & m_localToHostReadPos
    const uint32_t l2hSize = static_cast<uint32_t>(m_localToHostBuffer.size());
    const uint64_t l2hReadPos = static_cast<uint64_t>(m_localToHostReadPos);
    appendCpuPod(out, l2hSize);
    appendCpuPod(out, l2hReadPos);
    if (l2hSize > 0u)
        out.insert(out.end(), m_localToHostBuffer.begin(), m_localToHostBuffer.end());
}

bool GSCpuBackend::loadBackendState(const uint8_t *data, size_t size, size_t &offset)
{
    size_t curOffset = offset;
    uint32_t magic = 0u;
    uint32_t version = 0u;
    if (!readCpuPod(data, size, curOffset, magic) ||
        !readCpuPod(data, size, curOffset, version))
    {
        return false;
    }
    if (magic != kCpuBackendStateMagic || version != kCpuBackendStateVersion)
        return false;

    std::array<uint16_t, 512> clut{};
    for (uint16_t &entry : clut)
    {
        if (!readCpuPod(data, size, curOffset, entry))
            return false;
    }

    std::array<uint32_t, 2> clutCbp{};
    for (uint32_t &cbp : clutCbp)
    {
        if (!readCpuPod(data, size, curOffset, cbp))
            return false;
    }

    GSTransferCommand transfer{};
    if (!readCpuPod(data, size, curOffset, transfer.bitbltbuf.sbp) ||
        !readCpuPod(data, size, curOffset, transfer.bitbltbuf.sbw) ||
        !readCpuPod(data, size, curOffset, transfer.bitbltbuf.spsm) ||
        !readCpuPod(data, size, curOffset, transfer.bitbltbuf.dbp) ||
        !readCpuPod(data, size, curOffset, transfer.bitbltbuf.dbw) ||
        !readCpuPod(data, size, curOffset, transfer.bitbltbuf.dpsm) ||
        !readCpuPod(data, size, curOffset, transfer.trxpos.ssax) ||
        !readCpuPod(data, size, curOffset, transfer.trxpos.ssay) ||
        !readCpuPod(data, size, curOffset, transfer.trxpos.dsax) ||
        !readCpuPod(data, size, curOffset, transfer.trxpos.dsay) ||
        !readCpuPod(data, size, curOffset, transfer.trxpos.dir) ||
        !readCpuPod(data, size, curOffset, transfer.trxreg.rrw) ||
        !readCpuPod(data, size, curOffset, transfer.trxreg.rrh) ||
        !readCpuPod(data, size, curOffset, transfer.direction))
    {
        return false;
    }

    GSTransferSnapshot transferState{};
    uint64_t pendingBytes = 0u;
    if (!readCpuPod(data, size, curOffset, transferState.x) ||
        !readCpuPod(data, size, curOffset, transferState.y) ||
        !readCpuPod(data, size, curOffset, transferState.totalPixels) ||
        !readCpuPod(data, size, curOffset, transferState.copiedPixels) ||
        !readCpuPod(data, size, curOffset, transferState.direction) ||
        !readCpuPod(data, size, curOffset, pendingBytes))
    {
        return false;
    }

    uint32_t l2hSize = 0u;
    uint64_t l2hReadPos = 0u;
    if (!readCpuPod(data, size, curOffset, l2hSize) ||
        !readCpuPod(data, size, curOffset, l2hReadPos))
    {
        return false;
    }
    if (l2hSize > kMaxLocalToHostBufferBytes ||
        l2hReadPos > static_cast<uint64_t>(l2hSize) ||
        static_cast<size_t>(l2hSize) > size - curOffset)
    {
        return false;
    }

    std::vector<uint8_t> localToHostBuffer;
    if (l2hSize > 0u)
    {
        localToHostBuffer.assign(data + curOffset, data + curOffset + l2hSize);
        curOffset += l2hSize;
    }
    transferState.localToHostPendingBytes = static_cast<size_t>(l2hSize - static_cast<uint32_t>(l2hReadPos));
    (void)pendingBytes;

    std::lock_guard<std::mutex> lock(m_mutex);
    m_clut = clut;
    m_clutCbp = clutCbp;
    m_transfer = transfer;
    m_transferState = transferState;
    m_localToHostBuffer = std::move(localToHostBuffer);
    m_localToHostReadPos = static_cast<size_t>(l2hReadPos);
    invalidateAfterVramRestoreUnlocked();
    offset = curOffset;
    return true;
}
