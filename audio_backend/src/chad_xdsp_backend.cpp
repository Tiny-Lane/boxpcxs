#include "pc_compat_audio/chad_xdsp_backend.h"
#include "pc_compat_audio/audio_decoders.h"
#include "pc_compat_audio/audio_dsp.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <emmintrin.h>
#include <immintrin.h>
#include <intrin.h>

namespace pc_compat::audio {

namespace {
constexpr size_t   kMaxOutputBytesPerSubmit = 64u * 1024u;
constexpr size_t   kFftOverlapAddThreshold  = 64u;
constexpr double   kTwoPi                   = 6.283185307179586476925286766559;
constexpr float    kSilenceThreshold        = 1e-7f;

bool CpuHasAvx2Fma() noexcept {
    static const bool supported = []() noexcept {
        int info[4]{};
        __cpuid(info, 0);
        if (info[0] < 7) {
            return false;
        }
        __cpuid(info, 1);
        const bool hasOsxsave = (info[2] & (1 << 27)) != 0;
        const bool hasAvx     = (info[2] & (1 << 28)) != 0;
        const bool hasFma     = (info[2] & (1 << 12)) != 0;
        if (!hasOsxsave || !hasAvx || !hasFma) {
            return false;
        }
        const unsigned long long xcr0 = _xgetbv(0);
        if ((xcr0 & 0x6ULL) != 0x6ULL) {
            return false;
        }
        __cpuidex(info, 7, 0);
        return (info[1] & (1 << 5)) != 0; // AVX2
    }();
    return supported;
}

uint32_t NextPowerOfTwo(uint32_t v) noexcept {
    uint32_t p = 64u;
    while (p < v && p < (1u << 20u)) {
        p <<= 1u;
    }
    return p;
}

void BuildRealFftPlan(
    uint32_t               realN,
    std::vector<uint32_t>& bitRev,
    std::vector<float>&    fwdRe,
    std::vector<float>&    fwdIm,
    std::vector<float>&    invRe,
    std::vector<float>&    invIm,
    std::vector<float>&    rfftRe,
    std::vector<float>&    rfftIm)
{
    const uint32_t m = realN >> 1u;
    bitRev.resize(m);
    bitRev[0] = 0u;
    uint32_t j = 0u;
    for (uint32_t i = 1u; i < m; ++i) {
        uint32_t bit = m >> 1u;
        while ((j & bit) != 0u) {
            j ^= bit;
            bit >>= 1u;
        }
        j ^= bit;
        bitRev[i] = j;
    }

    fwdRe.resize(m);
    fwdIm.resize(m);
    invRe.resize(m);
    invIm.resize(m);
    for (uint32_t len = 2u; len <= m; len <<= 1u) {
        const uint32_t halfLen = len >> 1u;
        const uint32_t offset = halfLen - 1u;
        const double stepAng = -kTwoPi / static_cast<double>(len);
        for (uint32_t k = 0u; k < halfLen; ++k) {
            const double ang = stepAng * static_cast<double>(k);
            const float c = static_cast<float>(std::cos(ang));
            const float s = static_cast<float>(std::sin(ang));
            fwdRe[offset + k] = c;
            fwdIm[offset + k] = s;
            invRe[offset + k] = c;
            invIm[offset + k] = -s;
        }
    }

    const uint32_t halfM = m >> 1u;
    rfftRe.resize(halfM + 1u);
    rfftIm.resize(halfM + 1u);
    const double rStep = -kTwoPi / static_cast<double>(realN);
    for (uint32_t k = 0u; k <= halfM; ++k) {
        const double ang = rStep * static_cast<double>(k);
        rfftRe[k] = static_cast<float>(std::cos(ang));
        rfftIm[k] = static_cast<float>(std::sin(ang));
    }
}

std::shared_ptr<const SharedRealFftPlan> GetCachedRealFftPlan(uint32_t realN) {
    static std::mutex cacheMutex;
    static std::unordered_map<uint32_t, std::shared_ptr<const SharedRealFftPlan>> cache;
    std::lock_guard<std::mutex> lock(cacheMutex);
    const auto it = cache.find(realN);
    if (it != cache.end()) {
        return it->second;
    }
    auto plan = std::make_shared<SharedRealFftPlan>();
    plan->realN = realN;
    BuildRealFftPlan(
        realN,
        plan->bitRev,
        plan->fwdRe,
        plan->fwdIm,
        plan->invRe,
        plan->invIm,
        plan->rfftRe,
        plan->rfftIm);
    cache.emplace(realN, plan);
    return plan;
}

// Runtime-dispatched AVX2+FMA3 complex butterfly stage (halfLen >= 8, multiple of 8).
void FftStageAvx2Fma(
    float*       re,
    float*       im,
    uint32_t     n,
    uint32_t     len,
    uint32_t     halfLen,
    const float* stageTwRe,
    const float* stageTwIm) noexcept
{
    for (uint32_t i = 0u; i < n; i += len) {
        float* const rU = re + i;
        float* const iU = im + i;
        float* const rV = rU + halfLen;
        float* const iV = iU + halfLen;
        for (uint32_t k = 0u; k < halfLen; k += 8u) {
            const __m256 wRe = _mm256_loadu_ps(stageTwRe + k);
            const __m256 wIm = _mm256_loadu_ps(stageTwIm + k);
            const __m256 uRe = _mm256_loadu_ps(rU + k);
            const __m256 uIm = _mm256_loadu_ps(iU + k);
            const __m256 xRe = _mm256_loadu_ps(rV + k);
            const __m256 xIm = _mm256_loadu_ps(iV + k);

            const __m256 vRe = _mm256_fmsub_ps(xRe, wRe, _mm256_mul_ps(xIm, wIm));
            const __m256 vIm = _mm256_fmadd_ps(xRe, wIm, _mm256_mul_ps(xIm, wRe));

            _mm256_storeu_ps(rU + k, _mm256_add_ps(uRe, vRe));
            _mm256_storeu_ps(iU + k, _mm256_add_ps(uIm, vIm));
            _mm256_storeu_ps(rV + k, _mm256_sub_ps(uRe, vRe));
            _mm256_storeu_ps(iV + k, _mm256_sub_ps(uIm, vIm));
        }
    }
}

// Iterative in-place Cooley-Tukey Radix-2 FFT with fused Radix-4 first two stages and AVX2+FMA3/SSE2 SIMD.
// Unscaled (caller folds 1/M into the frequency-domain IR).
void Radix2FftUnscaled(
    float*          re,
    float*          im,
    uint32_t        n,
    const uint32_t* bitRev,
    const float*    twRe,
    const float*    twIm,
    bool            inverse) noexcept
{
    for (uint32_t i = 1u; i < n; ++i) {
        const uint32_t j = bitRev[i];
        if (i < j) {
            std::swap(re[i], re[j]);
            std::swap(im[i], im[j]);
        }
    }

    // Fused len=2 + len=4 (Radix-4 pass): cuts 2 full memory passes down to 1.
    if (n >= 4u) {
        const float sign = inverse ? 1.0f : -1.0f;
        for (uint32_t i = 0u; i < n; i += 4u) {
            const float r0 = re[i + 0u], im0 = im[i + 0u];
            const float r1 = re[i + 1u], im1 = im[i + 1u];
            const float r2 = re[i + 2u], im2 = im[i + 2u];
            const float r3 = re[i + 3u], im3 = im[i + 3u];

            const float a0r = r0 + r1, a0i = im0 + im1;
            const float a1r = r0 - r1, a1i = im0 - im1;
            const float a2r = r2 + r3, a2i = im2 + im3;
            const float a3r = r2 - r3, a3i = im2 - im3;

            // Multiply a3 by (-i) for forward, (+i) for inverse:
            // (a3r + i*a3i) * (sign * i) = (-sign * a3i) + i*(sign * a3r)
            const float t3r = -sign * a3i;
            const float t3i =  sign * a3r;

            re[i + 0u] = a0r + a2r; im[i + 0u] = a0i + a2i;
            re[i + 2u] = a0r - a2r; im[i + 2u] = a0i - a2i;
            re[i + 1u] = a1r + t3r; im[i + 1u] = a1i + t3i;
            re[i + 3u] = a1r - t3r; im[i + 3u] = a1i - t3i;
        }
    } else if (n == 2u) {
        const float uRe = re[0], uIm = im[0];
        const float vRe = re[1], vIm = im[1];
        re[0] = uRe + vRe; im[0] = uIm + vIm;
        re[1] = uRe - vRe; im[1] = uIm - vIm;
        return;
    }

    const bool useAvx2 = CpuHasAvx2Fma();
    for (uint32_t len = 8u; len <= n; len <<= 1u) {
        const uint32_t halfLen = len >> 1u;
        const uint32_t offset = halfLen - 1u;
        const float* stageTwRe = twRe + offset;
        const float* stageTwIm = twIm + offset;

        if (useAvx2 && halfLen >= 8u) {
            FftStageAvx2Fma(re, im, n, len, halfLen, stageTwRe, stageTwIm);
        } else {
            for (uint32_t i = 0u; i < n; i += len) {
                float* const rU = re + i;
                float* const iU = im + i;
                float* const rV = rU + halfLen;
                float* const iV = iU + halfLen;
                for (uint32_t k = 0u; k < halfLen; k += 4u) {
                    const __m128 wRe = _mm_loadu_ps(stageTwRe + k);
                    const __m128 wIm = _mm_loadu_ps(stageTwIm + k);
                    const __m128 uRe = _mm_loadu_ps(rU + k);
                    const __m128 uIm = _mm_loadu_ps(iU + k);
                    const __m128 xRe = _mm_loadu_ps(rV + k);
                    const __m128 xIm = _mm_loadu_ps(iV + k);

                    const __m128 vRe = _mm_sub_ps(_mm_mul_ps(xRe, wRe), _mm_mul_ps(xIm, wIm));
                    const __m128 vIm = _mm_add_ps(_mm_mul_ps(xRe, wIm), _mm_mul_ps(xIm, wRe));

                    _mm_storeu_ps(rU + k, _mm_add_ps(uRe, vRe));
                    _mm_storeu_ps(iU + k, _mm_add_ps(uIm, vIm));
                    _mm_storeu_ps(rV + k, _mm_sub_ps(uRe, vRe));
                    _mm_storeu_ps(iV + k, _mm_sub_ps(uIm, vIm));
                }
            }
        }
    }
}

// Compute max(|x|) of sanitized samples for a mono or strided channel using SSE2.
float ScanChannelMaxAbs(const float* inF, uint32_t frames, uint32_t ch, uint32_t c) noexcept {
    if (ch == 1u) {
        const __m128 signMask = _mm_set1_ps(-0.0f);
        const __m128 maxFinite = _mm_set1_ps(3.402823466e+38f);
        __m128 vmax = _mm_setzero_ps();
        uint32_t i = 0u;
        for (; i + 4u <= frames; i += 4u) {
            const __m128 v = _mm_loadu_ps(inF + i);
            const __m128 av = _mm_andnot_ps(signMask, v);
            const __m128 finiteMask = _mm_cmple_ps(av, maxFinite);
            vmax = _mm_max_ps(vmax, _mm_and_ps(av, finiteMask));
        }
        alignas(16) float lanes[4]{};
        _mm_store_ps(lanes, vmax);
        float m = std::max(std::max(lanes[0], lanes[1]), std::max(lanes[2], lanes[3]));
        for (; i < frames; ++i) {
            const float v = dsp::Sanitize(inF[i]);
            const float av = std::fabs(v);
            if (av > m) m = av;
        }
        return m;
    }
    float m = 0.0f;
    for (uint32_t i = 0u; i < frames; ++i) {
        const float v = dsp::Sanitize(inF[static_cast<size_t>(i) * ch + c]);
        const float av = std::fabs(v);
        if (av > m) m = av;
    }
    return m;
}

inline __m128 FlushDenormalSse(__m128 v) noexcept {
    const __m128 signMask = _mm_set1_ps(-0.0f);
    const __m128 thresh = _mm_set1_ps(1e-20f);
    const __m128 mask = _mm_cmpge_ps(_mm_andnot_ps(signMask, v), thresh);
    return _mm_and_ps(v, mask);
}

// Pack the even and odd time samples as the real and imaginary inputs of the half-size FFT.
// The output may alias the FFT workspace, provided both arrays have m + 1 elements.
void RealFftForwardPacked(float* re, float* im, float* outRe, float* outIm,
                          uint32_t m, const SharedRealFftPlan& plan, float scale) noexcept
{
    Radix2FftUnscaled(re, im, m, plan.bitRev.data(), plan.fwdRe.data(), plan.fwdIm.data(), false);
    const float dc = re[0] + im[0], nyquist = re[0] - im[0];
    outRe[0] = dc * scale;
    outRe[m] = nyquist * scale;
    outIm[0] = outIm[m] = 0.0f;

    const uint32_t half = m / 2u;
    outRe[half] = re[half] * scale;
    outIm[half] = -im[half] * scale;
    for (uint32_t k = 1; k < half; ++k) {
        const uint32_t j = m - k;
        const float er = 0.5f * (re[k] + re[j]);
        const float ei = 0.5f * (im[k] - im[j]);
        const float or_ = 0.5f * (im[k] + im[j]);
        const float oi = 0.5f * (re[j] - re[k]);
        const float ck = plan.rfftRe[k], sk = plan.rfftIm[k];
        const float tr = ck * or_ - sk * oi;
        const float ti = ck * oi + sk * or_;
        outRe[k] = (er + tr) * scale;
        outIm[k] = (ei + ti) * scale;
        outRe[j] = (er - tr) * scale;
        outIm[j] = (ti - ei) * scale;
    }
}

void RealFftInversePacked(float* re, float* im, uint32_t m, const SharedRealFftPlan& plan) noexcept
{
    const float dc = re[0], nyquist = re[m];
    re[0] = 0.5f * (dc + nyquist);
    im[0] = 0.5f * (dc - nyquist);
    im[m / 2u] = -im[m / 2u];
    for (uint32_t k = 1; k < m / 2u; ++k) {
        const uint32_t j = m - k;
        const float er = 0.5f * (re[k] + re[j]);
        const float ei = 0.5f * (im[k] - im[j]);
        const float dr = 0.5f * (re[k] - re[j]);
        const float di = 0.5f * (im[k] + im[j]);
        const float ck = plan.rfftRe[k], sk = plan.rfftIm[k];
        const float or_ = ck * dr + sk * di;
        const float oi = ck * di - sk * dr;
        re[k] = er - oi;
        im[k] = ei + or_;
        re[j] = er + oi;
        im[j] = or_ - ei;
    }
    Radix2FftUnscaled(re, im, m, plan.bitRev.data(), plan.invRe.data(), plan.invIm.data(), true);
}

// Fused Real-FFT unpack + complex multiply by pre-scaled irFft + inverse Real-FFT repack in-place.
void RealFftConvolveInPlace(
    float*       zr,
    float*       zi,
    uint32_t     m,
    const float* rfftRe,
    const float* rfftIm,
    const float* hRe,
    const float* hIm) noexcept
{
    // DC (k=0) and Nyquist (k=M)
    {
        const float z0r = zr[0];
        const float z0i = zi[0];
        const float y0 = (z0r + z0i) * hRe[0];
        const float yM = (z0r - z0i) * hRe[m];
        zr[0] = 0.5f * (y0 + yM);
        zi[0] = 0.5f * (y0 - yM);
    }

    const uint32_t halfM = m >> 1u;
    // Midpoint (k = M/2)
    {
        const float xr = zr[halfM];
        const float xi = -zi[halfM];
        const float hr = hRe[halfM];
        const float hi = hIm[halfM];
        const float yr = xr * hr - xi * hi;
        const float yi = xr * hi + xi * hr;
        zr[halfM] = yr;
        zi[halfM] = -yi;
    }

    // Pairs (k, j = m - k) for k = 1 .. halfM - 1
    for (uint32_t k = 1u; k < halfM; ++k) {
        const uint32_t j = m - k;
        const float zkr = zr[k], zki = zi[k];
        const float zjr = zr[j], zji = zi[j];

        const float er = 0.5f * (zkr + zjr);
        const float ei = 0.5f * (zki - zji);
        const float or_ = 0.5f * (zki + zji);
        const float oi = 0.5f * (zjr - zkr);

        const float ck = rfftRe[k];
        const float sk = rfftIm[k]; // -sin(2*pi*k/N)
        const float tr = ck * or_ - sk * oi;
        const float ti = ck * oi + sk * or_;

        // X[k] and X[j]
        const float xkr = er + tr, xki = ei + ti;
        const float xjr = er - tr, xji = ti - ei;

        // Y[k] = X[k] * H[k], Y[j] = X[j] * H[j]
        const float hkr = hRe[k], hki = hIm[k];
        const float hjr = hRe[j], hji = hIm[j];
        const float ykr = xkr * hkr - xki * hki;
        const float yki = xkr * hki + xki * hkr;
        const float yjr = xjr * hjr - xji * hji;
        const float yji = xjr * hji + xji * hjr;

        // Inverse repack: E = 0.5*(Y[k] + Y*[j]), D = 0.5*(Y[k] - Y*[j]), O = W_N^{-k} * D
        const float oer = 0.5f * (ykr + yjr);
        const float oei = 0.5f * (yki - yji);
        const float dr  = 0.5f * (ykr - yjr);
        const float di  = 0.5f * (yki + yji);

        // W_N^{-k} = ck - i*sk
        const float oor = ck * dr + sk * di;
        const float ooi = ck * di - sk * dr;

        zr[k] = oer - ooi;
        zi[k] = oei + oor;
        zr[j] = oer + ooi;
        zi[j] = oor - oei;
    }
}
} // namespace

// Keep the frequency accumulators in registers across the active partitions. The last
// Nyquist bin is handled separately by the caller along with the scalar fallback.
__declspec(noinline) void ChadXdspBackend::AccumulatePartitionsAvx2(
    float* outRe, float* outIm, uint32_t bins, const PartitionSpectrumView* active, size_t count) noexcept
{
    for (uint32_t k = 0; k < bins; k += 8u) {
        __m256 re = _mm256_setzero_ps();
        __m256 im = _mm256_setzero_ps();
        for (size_t p = 0; p < count; ++p) {
            const auto& part = active[p];
            const __m256 gain = _mm256_set1_ps(part.gain);
            const __m256 ar = _mm256_loadu_ps(part.inputRe + k);
            const __m256 ai = _mm256_loadu_ps(part.inputIm + k);
            const __m256 br = _mm256_mul_ps(_mm256_loadu_ps(part.filterRe + k), gain);
            const __m256 bi = _mm256_mul_ps(_mm256_loadu_ps(part.filterIm + k), gain);
            re = _mm256_add_ps(re, _mm256_fmsub_ps(ar, br, _mm256_mul_ps(ai, bi)));
            im = _mm256_add_ps(im, _mm256_fmadd_ps(ar, bi, _mm256_mul_ps(ai, br)));
        }
        _mm256_storeu_ps(outRe + k, re);
        _mm256_storeu_ps(outIm + k, im);
    }
}

ChadXdspBackend::~ChadXdspBackend() {
    Disconnect();
}

AudioStatus ChadXdspBackend::Connect(
    void*    memoryBuffer,
    uint32_t memoryBufferBytes,
    uint32_t maxStreams,
    uint32_t queueDepth,
    uint32_t /*flags*/)
{
    if (maxStreams == 0u || maxStreams > kXDspMaxStreamLimit) {
        return AudioStatus::InvalidArg;
    }
    if (queueDepth > kXDspMaxStreamLimit) {
        return AudioStatus::InvalidArg;
    }
    if (memoryBufferBytes > 0u && !memoryBuffer) {
        return AudioStatus::InvalidArg;
    }

    Disconnect();

    std::lock_guard<std::mutex> lock(mutex_);
    connected_ = true;
    memoryBuffer_ = memoryBuffer;
    memoryBufferBytes_ = memoryBufferBytes;
    maxStreams_ = maxStreams;
    activeStreamCount_ = 0u;
    peakActiveStreamCount_ = 0u;
    totalCommandsSubmitted_ = 0u;
    totalFramesProcessed_ = 0u;
    convolutionCommands_ = 0u;
    passthroughCommands_ = 0u;
    streamLimitRejections_ = 0u;
    return AudioStatus::Ok;
}

AudioStatus ChadXdspBackend::Disconnect() {
    std::lock_guard<std::mutex> lock(mutex_);
    activeStreams_.clear();
    ownedStreams_.clear();
    singleStreamFast_.reset();
    activeStreamCount_ = 0u;
    connected_ = false;
    memoryBuffer_ = nullptr;
    memoryBufferBytes_ = 0u;
    return AudioStatus::Ok;
}

bool ChadXdspBackend::IsConnected() const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    return connected_;
}

AudioStatus ChadXdspBackend::Activate(
    const XDspActivateConfig* config,
    XDspStreamStatus**        outStatusBlock,
    XDspStreamId&             outStreamId,
    bool                      enableEnvelope)
{
    outStreamId = kInvalidXDspStreamId;
    if (outStatusBlock) {
        *outStatusBlock = nullptr;
    }

    XDspActivateConfig cfg{};
    if (config) {
        cfg = *config;
    } else {
        cfg.streamType = 1u;
        cfg.blockSize = kXDspDefaultBlockSamples;
        cfg.channels = 1u;
    }

    auto slot = std::make_shared<StreamSlot>();
    slot->blockSamples = (cfg.blockSize > 0u && cfg.blockSize <= 8192u) ? cfg.blockSize : kXDspDefaultBlockSamples;
    slot->channels = (cfg.channels > 0u && cfg.channels <= kMaxMixChannels) ? cfg.channels : 1u;
    slot->active = true;
    slot->status = XDspStreamStatus{1u, 0u, 0u, 0u};
    slot->processType = cfg.streamType;
    slot->polarFormat = (cfg.mode & 4u) != 0u;
    if (cfg.streamType == 2u || cfg.streamType == 3u) {
        if (cfg.channels != 1u || cfg.irSamples || cfg.irDataPtr ||
            (cfg.mode & ~4u) != 0u ||
            (cfg.blockSize != 512u && cfg.blockSize != 1024u && cfg.blockSize != 2048u)) {
            return AudioStatus::InvalidArg;
        }
        slot->fftPlan = GetCachedRealFftPlan(cfg.blockSize * 2u);
        slot->fftBufRe.resize(cfg.blockSize);
        slot->fftBufIm.resize(cfg.blockSize);
    } else if (cfg.streamType != 1u) {
        return AudioStatus::InvalidArg;
    }

    // Load optional convolution impulse response:
    //   - mode==8 or mode==10: Scarlett partitioned 2048-float real half-spectrum FFT-IR (AdatCodecId::FftIr)
    //   - mode==2 with ch==1 && irSamples==2048: legacy single-partition FFT-IR
    //   - mode==0 or mode==2 (ch==2): title-compatible direct time-domain float32 IR
    if (cfg.irDataPtr && cfg.irSamples > 0u) {
        const bool isFftIr =
            ((cfg.mode == 8u || cfg.mode == 10u) && cfg.irSamples >= 2048u) ||
            (cfg.mode == 2u && slot->channels == 1u && cfg.irSamples == 2048u);
        if (isFftIr) {
            if (cfg.irSamples % 2048u != 0u) return AudioStatus::MalformedData;
            const size_t byteLen = static_cast<size_t>(cfg.irSamples) * sizeof(float);
            const auto result = DecodeFftIrToFloat(static_cast<const uint8_t*>(cfg.irDataPtr),
                byteLen, cfg.irSamples / 2u, slot->irCoeffs, nullptr, false);
            if (!Succeeded(result)) return result;
        }
        if (slot->irCoeffs.empty()) {
            const uint32_t taps = cfg.irSamples;
            slot->irCoeffs.resize(taps);
            std::memcpy(slot->irCoeffs.data(), cfg.irDataPtr, static_cast<size_t>(taps) * sizeof(float));
            for (float& c : slot->irCoeffs) {
                c = dsp::Sanitize(c);
            }
        }
        if (slot->irCoeffs.size() > (enableEnvelope ? size_t{slot->blockSamples} : std::max<size_t>(2048u, size_t{slot->blockSamples} * 4u)) && slot->blockSamples >= 2u) {
            const size_t block = slot->blockSamples;
            if ((block & (block - 1u)) != 0u || block < 2u) return AudioStatus::InvalidArg;
            const uint32_t m = slot->blockSamples;
            const size_t parts = (slot->irCoeffs.size() + block - 1u) / block;
            const size_t bins = size_t{m} + 1u;
            slot->partitionCount = parts;
            slot->fftPlan = GetCachedRealFftPlan(m * 2u);
            const auto& plan = *slot->fftPlan;
            slot->partitionIrRe.resize(parts * bins);
            slot->partitionIrIm.resize(parts * bins);
            slot->partitionHistoryCount = parts + (enableEnvelope ? 1u : 0u);
            const size_t historyBins = slot->partitionHistoryCount * bins * slot->channels;
            slot->partitionHistoryRe.resize(historyBins);
            slot->partitionHistoryIm.resize(historyBins);
            slot->partitionHistoryActive.resize(slot->partitionHistoryCount * slot->channels);
            if (enableEnvelope) slot->partitionGains.assign(parts, 1.0f);
            slot->fftBufRe.resize(bins);
            slot->fftBufIm.resize(bins);
            slot->overlapTail.resize(block * slot->channels);
            for (size_t p = 0; p < parts; ++p) {
                const auto first = slot->irCoeffs.begin() + static_cast<ptrdiff_t>(p * block);
                const auto count = std::min(block, slot->irCoeffs.size() - p * block);
                if (std::all_of(first, first + count, [](float x) { return x == 0.0f; })) continue;
                slot->nonzeroPartitions.push_back(p);
                float* re = slot->partitionIrRe.data() + p * bins;
                float* im = slot->partitionIrIm.data() + p * bins;
                for (size_t k = 0; k < count; ++k) {
                    ((k & 1u) == 0u ? re : im)[k / 2u] = first[k];
                }
                RealFftForwardPacked(re, im, re, im, m, plan, 1.0f / static_cast<float>(m));
            }
            slot->activePartitions.resize(slot->nonzeroPartitions.size());
            std::vector<float>().swap(slot->irCoeffs); // Spectra now own the full filter.
        } else if (!slot->irCoeffs.empty()) {
            slot->overlapTail.assign(slot->irCoeffs.size() * static_cast<size_t>(slot->channels), 0.0f);
            slot->tailActiveSamples.assign(slot->channels, 0u);
            slot->nextTailScratch.assign(slot->irCoeffs.size(), 0.0f);
            if (slot->irCoeffs.size() >= kFftOverlapAddThreshold) {
                const uint32_t minFft = slot->blockSamples + static_cast<uint32_t>(slot->irCoeffs.size()) - 1u;
                slot->fftSize = NextPowerOfTwo(minFft);
                slot->halfFftSize = slot->fftSize >> 1u;
                const uint32_t m = slot->halfFftSize;
                slot->fftPlan = GetCachedRealFftPlan(slot->fftSize);
                const auto& plan = *slot->fftPlan;
                slot->irFftRe.assign(static_cast<size_t>(m) + 1u, 0.0f);
                slot->irFftIm.assign(static_cast<size_t>(m) + 1u, 0.0f);
                slot->fftBufRe.assign(m, 0.0f);
                slot->fftBufIm.assign(m, 0.0f);
                slot->convOutScratch.assign(slot->fftSize, 0.0f);

                // Pack IR into M complex pairs, transform, unpack M+1 bins, and pre-scale by 1/M.
                const size_t irLen = slot->irCoeffs.size();
                for (size_t i = 0u; i < irLen; ++i) {
                    if ((i & 1u) == 0u) {
                        slot->fftBufRe[i >> 1u] = slot->irCoeffs[i];
                    } else {
                        slot->fftBufIm[i >> 1u] = slot->irCoeffs[i];
                    }
                }
                RealFftForwardPacked(slot->fftBufRe.data(), slot->fftBufIm.data(), slot->irFftRe.data(),
                                     slot->irFftIm.data(), m, plan, 1.0f / static_cast<float>(m));
            }
        }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (!connected_) {
        return AudioStatus::NotReady;
    }
    if (activeStreamCount_ >= maxStreams_) {
        ++streamLimitRejections_;
        return AudioStatus::LimitReached;
    }

    const XDspStreamId id = nextStreamId_++;
    if (nextStreamId_ == kInvalidXDspStreamId) {
        nextStreamId_ = 1u;
    }
    slot->id = id;

    ++activeStreamCount_;
    peakActiveStreamCount_ = std::max(peakActiveStreamCount_, activeStreamCount_);
    ownedStreams_.push_back(slot);
    activeStreams_[id] = slot;
    if (maxStreams_ == 1u) {
        singleStreamFast_ = slot;
    }

    outStreamId = id;
    if (outStatusBlock) {
        *outStatusBlock = &slot->status;
    }
    return AudioStatus::Ok;
}

void ChadXdspBackend::ProcessStreamAudio(
    StreamSlot&  slot,
    const float* inF,
    float*       outF,
    uint32_t     frames,
    float        p0,
    float        p1,
    bool         planarLayout,
    bool&        outUsedConvolution,
    bool&        outHasNonZero,
    bool&        outFastSkipped,
    const float* envelope) noexcept
{
    (void)p1; // Scarlett callers broadcast 1.0f to both param0 and param1 (pure-wet convolution bus, NOT dry gain).
    outUsedConvolution = false;
    outHasNonZero = false;
    outFastSkipped = false;
    const uint32_t ch = slot.channels;
    const size_t totalSamples = static_cast<size_t>(frames) * ch;
    if (!inF || frames == 0u) {
        if (outF && totalSamples > 0u) {
            std::memset(outF, 0, totalSamples * sizeof(float));
        }
        outFastSkipped = true;
        return;
    }

    if (slot.processType == 2u || slot.processType == 3u) {
        const auto& plan = *slot.fftPlan;
        float* re = slot.fftBufRe.data();
        float* im = slot.fftBufIm.data();
        if (slot.processType == 2u) {
            for (uint32_t i = 0; i < frames; ++i) re[i] = dsp::Sanitize(inF[i]);
            std::fill_n(im, frames, 0.0f);
            Radix2FftUnscaled(re, im, frames, plan.bitRev.data(), plan.fwdRe.data(), plan.fwdIm.data(), false);
            // Packed real spectrum: DC, Nyquist, then positive-frequency pairs.
            outF[0] = re[0];
            outF[1] = re[frames / 2u];
            for (uint32_t k = 1; k < frames / 2u; ++k) {
                outF[2u*k] = slot.polarFormat ? std::hypot(re[k], im[k]) : re[k];
                outF[2u*k+1u] = slot.polarFormat ? std::atan2(im[k], re[k]) : im[k];
            }
        } else {
            re[0] = dsp::Sanitize(inF[0]);
            re[frames / 2u] = dsp::Sanitize(inF[1]);
            im[0] = im[frames / 2u] = 0.0f;
            for (uint32_t k = 1; k < frames / 2u; ++k) {
                const float a = dsp::Sanitize(inF[2u*k]), b = dsp::Sanitize(inF[2u*k+1u]);
                re[k] = slot.polarFormat ? a * std::cos(b) : a;
                im[k] = slot.polarFormat ? a * std::sin(b) : b;
                re[frames-k] = re[k];
                im[frames-k] = -im[k];
            }
            Radix2FftUnscaled(re, im, frames, plan.bitRev.data(), plan.invRe.data(), plan.invIm.data(), true);
            const float invN = 1.0f / static_cast<float>(frames);
            for (uint32_t i = 0; i < frames; ++i) outF[i] = re[i] * invN;
        }
        outHasNonZero = std::any_of(outF, outF + frames, [](float x) { return std::fabs(x) > 1e-6f; });
        return;
    }

    if (slot.partitionCount != 0u) {
        outUsedConvolution = true;
        const size_t historyCount = slot.partitionHistoryCount;
        const uint32_t bins = frames + 1u;
        const auto& plan = *slot.fftPlan;
        const size_t head = slot.partitionHead;
        const bool useAvx2 = frames >= 8u && CpuHasAvx2Fma();
        bool gainChanged = false;
        for (size_t p = 0; p < slot.partitionGains.size(); ++p) {
            const float gain = envelope ? envelope[p] : 1.0f;
            gainChanged |= gain != slot.partitionGains[p];
            slot.partitionGains[p] = gain;
        }
        bool anyTransform = false;
        for (uint32_t c = 0; c < ch; ++c) {
            const size_t historyBase = size_t{c} * historyCount;
            const size_t index = historyBase + head;
            float* xr = slot.partitionHistoryRe.data() + index * bins;
            float* xi = slot.partitionHistoryIm.data() + index * bins;
            bool nonzero = false;
            const size_t stride = planarLayout ? 1u : ch;
            const float* input = inF + (planarLayout ? size_t{c} * frames : c);
            for (uint32_t i = 0; i < frames / 2u; ++i) {
                xr[i] = dsp::Sanitize(input[size_t{2u * i} * stride]);
                xi[i] = dsp::Sanitize(input[size_t{2u * i + 1u} * stride]);
                nonzero |= xr[i] != 0.0f || xi[i] != 0.0f;
            }
            slot.partitionHistoryActive[index] = nonzero;
            if (nonzero) {
                std::fill(xr + frames / 2u, xr + frames, 0.0f);
                std::fill(xi + frames / 2u, xi + frames, 0.0f);
                RealFftForwardPacked(xr, xi, xr, xi, frames, plan, 1.0f);
            }
            float* yr = slot.fftBufRe.data();
            float* yi = slot.fftBufIm.data();
            auto convolve = [&](size_t at) {
                size_t activeCount = 0;
                for (size_t p : slot.nonzeroPartitions) {
                    const size_t hist = historyBase + (at + historyCount - p) % historyCount;
                    const float gain = envelope ? envelope[p] : 1.0f;
                    if (!slot.partitionHistoryActive[hist] || gain == 0.0f) continue;
                    slot.activePartitions[activeCount++] = {
                        slot.partitionHistoryRe.data() + hist * bins,
                        slot.partitionHistoryIm.data() + hist * bins,
                        slot.partitionIrRe.data() + p * bins,
                        slot.partitionIrIm.data() + p * bins,
                        gain
                    };
                }
                if (activeCount == 0u) {
                    std::fill_n(yr, frames, 0.0f);
                    std::fill_n(yi, frames, 0.0f);
                    return;
                }
                if (useAvx2) {
                    AccumulatePartitionsAvx2(yr, yi, frames, slot.activePartitions.data(), activeCount);
                } else {
                    for (uint32_t k = 0; k + 4u <= frames; k += 4u) {
                        __m128 real = _mm_setzero_ps();
                        __m128 imag = _mm_setzero_ps();
                        for (size_t p = 0; p < activeCount; ++p) {
                            const auto& part = slot.activePartitions[p];
                            const __m128 gain = _mm_set1_ps(part.gain);
                            const __m128 ar = _mm_loadu_ps(part.inputRe + k);
                            const __m128 ai = _mm_loadu_ps(part.inputIm + k);
                            const __m128 br = _mm_mul_ps(_mm_loadu_ps(part.filterRe + k), gain);
                            const __m128 bi = _mm_mul_ps(_mm_loadu_ps(part.filterIm + k), gain);
                            real = _mm_add_ps(real, _mm_sub_ps(_mm_mul_ps(ar, br), _mm_mul_ps(ai, bi)));
                            imag = _mm_add_ps(imag, _mm_add_ps(_mm_mul_ps(ar, bi), _mm_mul_ps(ai, br)));
                        }
                        _mm_storeu_ps(yr + k, real);
                        _mm_storeu_ps(yi + k, imag);
                    }
                }
                // Power-of-two blocks leave only the Nyquist bin, except for the two-sample fallback.
                for (uint32_t k = frames & ~3u; k < bins; ++k) {
                    float real = 0.0f;
                    float imag = 0.0f;
                    for (size_t p = 0; p < activeCount; ++p) {
                        const auto& part = slot.activePartitions[p];
                        const float br = part.filterRe[k] * part.gain;
                        const float bi = part.filterIm[k] * part.gain;
                        real += part.inputRe[k] * br - part.inputIm[k] * bi;
                        imag += part.inputRe[k] * bi + part.inputIm[k] * br;
                    }
                    yr[k] = real;
                    yi[k] = imag;
                }
                RealFftInversePacked(yr, yi, frames, plan);
                anyTransform = true;
            };
            float* tail = slot.overlapTail.data() + size_t{c} * frames;
            // Keep one extra input spectrum when envelopes are supported.
            // Only a gain change requires recomputing the previous block's
            // overlap tail. Unchanged gains retain the normal fast path.
            if (gainChanged) {
                convolve((head + historyCount - 1u) % historyCount);
                for (uint32_t i = 0; i < frames; ++i) {
                    tail[i] = ((i & 1u) == 0u ? yr : yi)[(frames + i) / 2u];
                }
            }
            convolve(head);
            for (uint32_t i = 0; i < frames; ++i) {
                const float* packed = (i & 1u) == 0u ? yr : yi;
                const float y = dsp::FlushDenormal((tail[i] + packed[i / 2u]) * p0);
                outF[planarLayout ? size_t{c} * frames + i : size_t{i} * ch + c] = y;
                outHasNonZero |= std::fabs(y) > 1e-6f;
                tail[i] = packed[(frames + i) / 2u];
            }
            anyTransform |= nonzero;
        }
        slot.partitionHead = (head + 1u) % historyCount;
        outFastSkipped = !anyTransform;
        return;
    }

    if (!slot.irCoeffs.empty()) {
        outUsedConvolution = true;
        const size_t irLen = slot.irCoeffs.size();
        const size_t tailLen = irLen - 1u;
        const bool useFft = (slot.fftSize > 0u) && (slot.fftPlan != nullptr) &&
                            (static_cast<size_t>(frames) + irLen - 1u <= slot.fftSize);
        const float gainScale = std::fabs(p0) + 1.0f;
        bool allChannelsFastSkipped = true;
        const bool contiguousChannel = (ch == 1u) || planarLayout;

        if (useFft) {
            const uint32_t m = slot.halfFftSize;
            const auto& plan = *slot.fftPlan;
            for (uint32_t c = 0u; c < ch; ++c) {
                float* const tail = slot.overlapTail.data() + static_cast<size_t>(c) * irLen;
                uint32_t& tailActive = slot.tailActiveSamples[c];
                const float* const inCh = contiguousChannel ? (inF + static_cast<size_t>(c) * frames) : inF;
                float* const outCh = contiguousChannel ? (outF + static_cast<size_t>(c) * frames) : outF;
                const float inMax = contiguousChannel
                    ? ScanChannelMaxAbs(inCh, frames, 1u, 0u)
                    : ScanChannelMaxAbs(inF, frames, ch, c);

                // Fast path: silent / ultra-low-energy input skips both forward & inverse FFTs!
                if (inMax * gainScale < kSilenceThreshold) {
                    if (tailActive == 0u) {
                        if (contiguousChannel) {
                            std::memset(outCh, 0, frames * sizeof(float));
                        } else {
                            for (uint32_t n = 0u; n < frames; ++n) {
                                outF[static_cast<size_t>(n) * ch + c] = 0.0f;
                            }
                        }
                        continue;
                    }

                    // Drain overlap tail without running FFTs.
                    const uint32_t tailOut = static_cast<uint32_t>(std::min<size_t>(frames, tailLen));
                    float outPeak = 0.0f;
                    if (contiguousChannel) {
                        const __m128 vp0 = _mm_set1_ps(p0);
                        const __m128 signMask = _mm_set1_ps(-0.0f);
                        __m128 vpeak = _mm_setzero_ps();
                        uint32_t n = 0u;
                        for (; n + 4u <= tailOut; n += 4u) {
                            const __m128 y = FlushDenormalSse(_mm_mul_ps(_mm_loadu_ps(tail + n), vp0));
                            _mm_storeu_ps(outCh + n, y);
                            vpeak = _mm_max_ps(vpeak, _mm_andnot_ps(signMask, y));
                        }
                        alignas(16) float pLanes[4]{};
                        _mm_store_ps(pLanes, vpeak);
                        outPeak = std::max(std::max(pLanes[0], pLanes[1]), std::max(pLanes[2], pLanes[3]));
                        for (; n < tailOut; ++n) {
                            const float y = dsp::FlushDenormal(tail[n] * p0);
                            outCh[n] = y;
                            outPeak = std::max(outPeak, std::fabs(y));
                        }
                        if (frames > tailOut) {
                            std::memset(outCh + tailOut, 0, (frames - tailOut) * sizeof(float));
                        }
                    } else {
                        for (uint32_t n = 0u; n < tailOut; ++n) {
                            const float y = dsp::FlushDenormal(tail[n] * p0);
                            outF[static_cast<size_t>(n) * ch + c] = y;
                            outPeak = std::max(outPeak, std::fabs(y));
                        }
                        for (uint32_t n = tailOut; n < frames; ++n) {
                            outF[static_cast<size_t>(n) * ch + c] = 0.0f;
                        }
                    }
                    if (outPeak > 1e-6f) {
                        outHasNonZero = true;
                    }

                    if (frames < tailLen) {
                        const size_t remain = tailLen - frames;
                        std::memmove(tail, tail + frames, remain * sizeof(float));
                        std::memset(tail + remain, 0, frames * sizeof(float));
                        if (tailActive > frames) {
                            tailActive -= frames;
                            const float remPeak = ScanChannelMaxAbs(tail, tailActive, 1u, 0u);
                            if (remPeak < kSilenceThreshold) {
                                std::memset(tail, 0, tailActive * sizeof(float));
                                tailActive = 0u;
                            }
                        } else {
                            tailActive = 0u;
                        }
                    } else {
                        std::memset(tail, 0, tailLen * sizeof(float));
                        tailActive = 0u;
                    }
                    continue;
                }

                allChannelsFastSkipped = false;
                float* const bufRe = slot.fftBufRe.data();
                float* const bufIm = slot.fftBufIm.data();
                const uint32_t halfFrames = frames >> 1u;
                const uint32_t packedPairs = (frames + 1u) >> 1u;
                if (packedPairs < m) {
                    std::memset(bufRe + packedPairs, 0, (m - packedPairs) * sizeof(float));
                    std::memset(bufIm + packedPairs, 0, (m - packedPairs) * sizeof(float));
                }
                if (contiguousChannel) {
                    uint32_t k = 0u;
                    for (; k + 4u <= halfFrames; k += 4u) {
                        const __m128 a = _mm_loadu_ps(inCh + (k << 1u));
                        const __m128 b = _mm_loadu_ps(inCh + (k << 1u) + 4u);
                        const __m128 ev = _mm_shuffle_ps(a, b, _MM_SHUFFLE(2, 0, 2, 0));
                        const __m128 od = _mm_shuffle_ps(a, b, _MM_SHUFFLE(3, 1, 3, 1));
                        const __m128 signMask = _mm_set1_ps(-0.0f);
                        const __m128 maxFin = _mm_set1_ps(3.402823466e+38f);
                        const __m128 evFin = _mm_and_ps(ev, _mm_cmple_ps(_mm_andnot_ps(signMask, ev), maxFin));
                        const __m128 odFin = _mm_and_ps(od, _mm_cmple_ps(_mm_andnot_ps(signMask, od), maxFin));
                        _mm_storeu_ps(bufRe + k, evFin);
                        _mm_storeu_ps(bufIm + k, odFin);
                    }
                    for (; k < halfFrames; ++k) {
                        bufRe[k] = dsp::Sanitize(inCh[k << 1u]);
                        bufIm[k] = dsp::Sanitize(inCh[(k << 1u) + 1u]);
                    }
                    if ((frames & 1u) != 0u) {
                        bufRe[halfFrames] = dsp::Sanitize(inCh[frames - 1u]);
                        bufIm[halfFrames] = 0.0f;
                    }
                } else {
                    for (uint32_t k = 0u; k < halfFrames; ++k) {
                        bufRe[k] = dsp::Sanitize(inF[static_cast<size_t>(k << 1u) * ch + c]);
                        bufIm[k] = dsp::Sanitize(inF[static_cast<size_t>((k << 1u) + 1u) * ch + c]);
                    }
                    if ((frames & 1u) != 0u) {
                        bufRe[halfFrames] = dsp::Sanitize(inF[static_cast<size_t>(frames - 1u) * ch + c]);
                        bufIm[halfFrames] = 0.0f;
                    }
                }

                Radix2FftUnscaled(
                    bufRe, bufIm, m,
                    plan.bitRev.data(),
                    plan.fwdRe.data(),
                    plan.fwdIm.data(),
                    false);

                RealFftConvolveInPlace(
                    bufRe, bufIm, m,
                    plan.rfftRe.data(),
                    plan.rfftIm.data(),
                    slot.irFftRe.data(),
                    slot.irFftIm.data());

                Radix2FftUnscaled(
                    bufRe, bufIm, m,
                    plan.bitRev.data(),
                    plan.invRe.data(),
                    plan.invIm.data(),
                    true);

                // Unpack interleaved real convolution result [0 .. frames + tailLen - 1].
                const size_t neededConv = static_cast<size_t>(frames) + tailLen;
                const size_t unpackPairs = (neededConv + 1u) >> 1u;
                float* const conv = slot.convOutScratch.data();
                {
                    size_t k = 0u;
                    for (; k + 4u <= unpackPairs; k += 4u) {
                        const __m128 ev = _mm_loadu_ps(bufRe + k);
                        const __m128 od = _mm_loadu_ps(bufIm + k);
                        _mm_storeu_ps(conv + (k << 1u),      _mm_unpacklo_ps(ev, od));
                        _mm_storeu_ps(conv + (k << 1u) + 4u, _mm_unpackhi_ps(ev, od));
                    }
                    for (; k < unpackPairs; ++k) {
                        conv[k << 1u]      = bufRe[k];
                        conv[(k << 1u) + 1u] = bufIm[k];
                    }
                }

                float outPeak = 0.0f;
                const uint32_t overlapFrames = static_cast<uint32_t>(std::min<size_t>(frames, tailLen));
                if (contiguousChannel) {
                    const __m128 vp0 = _mm_set1_ps(p0);
                    const __m128 signMask = _mm_set1_ps(-0.0f);
                    __m128 vpeak = _mm_setzero_ps();
                    uint32_t n = 0u;
                    for (; n + 4u <= overlapFrames; n += 4u) {
                        const __m128 wet = _mm_add_ps(_mm_loadu_ps(tail + n), _mm_loadu_ps(conv + n));
                        __m128 y = _mm_mul_ps(wet, vp0);
                        y = FlushDenormalSse(y);
                        _mm_storeu_ps(outCh + n, y);
                        vpeak = _mm_max_ps(vpeak, _mm_andnot_ps(signMask, y));
                    }
                    for (; n < overlapFrames; ++n) {
                        const float wet = tail[n] + conv[n];
                        const float y = dsp::FlushDenormal(wet * p0);
                        outCh[n] = y;
                        outPeak = std::max(outPeak, std::fabs(y));
                    }
                    for (; n + 4u <= frames; n += 4u) {
                        __m128 y = _mm_mul_ps(_mm_loadu_ps(conv + n), vp0);
                        y = FlushDenormalSse(y);
                        _mm_storeu_ps(outCh + n, y);
                        vpeak = _mm_max_ps(vpeak, _mm_andnot_ps(signMask, y));
                    }
                    alignas(16) float pLanes[4]{};
                    _mm_store_ps(pLanes, vpeak);
                    outPeak = std::max(outPeak, std::max(std::max(pLanes[0], pLanes[1]), std::max(pLanes[2], pLanes[3])));
                    for (; n < frames; ++n) {
                        const float y = dsp::FlushDenormal(conv[n] * p0);
                        outCh[n] = y;
                        outPeak = std::max(outPeak, std::fabs(y));
                    }
                } else {
                    for (uint32_t n = 0u; n < frames; ++n) {
                        const float prevTail = (n < tailLen) ? tail[n] : 0.0f;
                        const float wet = prevTail + conv[n];
                        const float y = dsp::FlushDenormal(wet * p0);
                        outF[static_cast<size_t>(n) * ch + c] = y;
                        outPeak = std::max(outPeak, std::fabs(y));
                    }
                }
                if (outPeak > 1e-6f) {
                    outHasNonZero = true;
                }

                // Update overlap tail: tail[t] = carried_tail[frames + t] + conv[frames + t]
                const size_t carryCount = (tailLen > frames) ? (tailLen - frames) : 0u;
                const float* const convTail = conv + frames;
                size_t t = 0u;
                for (; t + 4u <= carryCount; t += 4u) {
                    const __m128 sum = _mm_add_ps(_mm_loadu_ps(tail + frames + t), _mm_loadu_ps(convTail + t));
                    _mm_storeu_ps(tail + t, FlushDenormalSse(sum));
                }
                for (; t < carryCount; ++t) {
                    tail[t] = dsp::FlushDenormal(tail[frames + t] + convTail[t]);
                }
                for (; t + 4u <= tailLen; t += 4u) {
                    _mm_storeu_ps(tail + t, FlushDenormalSse(_mm_loadu_ps(convTail + t)));
                }
                for (; t < tailLen; ++t) {
                    tail[t] = dsp::FlushDenormal(convTail[t]);
                }
                tailActive = static_cast<uint32_t>(tailLen);
            }
            outFastSkipped = allChannelsFastSkipped;
        } else {
            if (slot.nextTailScratch.size() < irLen) {
                slot.nextTailScratch.resize(irLen, 0.0f);
            }
            for (uint32_t c = 0u; c < ch; ++c) {
                float* const tail = slot.overlapTail.data() + static_cast<size_t>(c) * irLen;
                const float* const inCh = contiguousChannel ? (inF + static_cast<size_t>(c) * frames) : inF;
                float* const outCh = contiguousChannel ? (outF + static_cast<size_t>(c) * frames) : outF;
                for (uint32_t n = 0u; n < frames; ++n) {
                    float wet = (n < tailLen) ? tail[n] : 0.0f;
                    const size_t maxK = std::min<size_t>(irLen, static_cast<size_t>(n) + 1u);
                    for (size_t k = 0u; k < maxK; ++k) {
                        const float x = contiguousChannel
                            ? dsp::Sanitize(inCh[static_cast<size_t>(n) - k])
                            : dsp::Sanitize(inF[(static_cast<size_t>(n) - k) * ch + c]);
                        wet += x * slot.irCoeffs[k];
                    }
                    const float y = dsp::FlushDenormal(wet * p0);
                    if (contiguousChannel) {
                        outCh[n] = y;
                    } else {
                        outF[static_cast<size_t>(n) * ch + c] = y;
                    }
                    if (std::fabs(y) > 1e-6f) {
                        outHasNonZero = true;
                    }
                }

                if (tailLen > 0u) {
                    std::fill(slot.nextTailScratch.begin(), slot.nextTailScratch.begin() + static_cast<ptrdiff_t>(irLen), 0.0f);
                    for (size_t t = 0u; t < tailLen; ++t) {
                        float acc = (frames + t < tailLen) ? tail[frames + t] : 0.0f;
                        const size_t globalN = static_cast<size_t>(frames) + t;
                        const size_t minK = (globalN >= static_cast<size_t>(frames))
                            ? (globalN - static_cast<size_t>(frames) + 1u)
                            : 0u;
                        for (size_t k = minK; k < irLen; ++k) {
                            if (globalN >= k) {
                                const size_t inIdx = globalN - k;
                                if (inIdx < frames) {
                                    const float x = contiguousChannel
                                        ? dsp::Sanitize(inCh[inIdx])
                                        : dsp::Sanitize(inF[inIdx * ch + c]);
                                    acc += x * slot.irCoeffs[k];
                                }
                            }
                        }
                        slot.nextTailScratch[t] = dsp::FlushDenormal(acc);
                    }
                    std::memcpy(tail, slot.nextTailScratch.data(), irLen * sizeof(float));
                }
            }
        }
    } else {
        for (size_t i = 0u; i < totalSamples; ++i) {
            const float y = dsp::FlushDenormal(dsp::Sanitize(inF[i]) * p0);
            outF[i] = y;
            if (std::fabs(y) > 1e-6f) {
                outHasNonZero = true;
            }
        }
    }
}

AudioStatus ChadXdspBackend::SubmitSingleStreamFast(
    XDspStreamId streamId,
    float        param0,
    float        param1,
    const float* inputBuffer,
    float*       outputBuffer,
    uint32_t     frames,
    bool*        outHasNonZero,
    bool*        outFastSkipped,
    bool         planarLayout,
    const float* envelope) noexcept
{
    StreamSlot* slot = singleStreamFast_.get();
    if (!slot || !connected_ || !slot->active || slot->id != streamId || !outputBuffer) {
        return AudioStatus::NotReady;
    }
    if (frames != slot->blockSamples || !inputBuffer) return AudioStatus::InvalidArg;
    const float p0 = dsp::Sanitize(param0);
    const float p1 = dsp::Sanitize(param1);
    bool usedConv = false;
    bool hasNonZero = false;
    bool fastSkipped = false;
    if (envelope && slot->partitionCount && slot->partitionGains.empty()) return AudioStatus::InvalidArg;
    if (envelope && slot->processType == 1u && slot->partitionCount == 0u &&
        slot->irCoeffs.size() > frames) return AudioStatus::InvalidArg;
    const float scale = envelope && slot->processType == 1u && slot->partitionCount == 0u &&
        !slot->irCoeffs.empty() ? p0 * envelope[0] : p0;
    ProcessStreamAudio(*slot, inputBuffer, outputBuffer, frames, scale, p1, planarLayout, usedConv, hasNonZero, fastSkipped, envelope);
    if (usedConv) {
        ++convolutionCommands_;
    } else {
        ++passthroughCommands_;
    }
    ++totalCommandsSubmitted_;
    totalFramesProcessed_ += frames;
    if (outHasNonZero) {
        *outHasNonZero = hasNonZero;
    }
    if (outFastSkipped) {
        *outFastSkipped = fastSkipped;
    }
    return AudioStatus::Ok;
}

AudioStatus ChadXdspBackend::SubmitCommand(
    XDspStreamId                 streamId,
    const XDspSubmitCommandDesc& commandDesc,
    uint32_t*                    outCommandId)
{
    if (outCommandId) {
        *outCommandId = 0u;
    }

    uint32_t completedCmdId = 0u;

    {
        std::lock_guard<std::mutex> lock(mutex_);
        if (!connected_) {
            return AudioStatus::NotReady;
        }
        const auto it = activeStreams_.find(streamId);
        if (it == activeStreams_.end() || !it->second) {
            return AudioStatus::NotFound;
        }
        auto& slot = *it->second;
        if (!slot.active) {
            return AudioStatus::NotReady;
        }

        const uint32_t ch = slot.channels;
        size_t targetBytes = static_cast<size_t>(slot.blockSamples) * ch * sizeof(float);
        targetBytes = std::min(targetBytes, kMaxOutputBytesPerSubmit);
        if (commandDesc.outputBuffer && memoryBuffer_ && memoryBufferBytes_ > 0u) {
            const auto base = reinterpret_cast<uintptr_t>(memoryBuffer_);
            const auto end = base + static_cast<size_t>(memoryBufferBytes_);
            const auto dst = reinterpret_cast<uintptr_t>(commandDesc.outputBuffer);
            if (dst >= base && dst < end) {
                targetBytes = std::min(targetBytes, end - dst);
            }
        }

        const uint32_t frames = static_cast<uint32_t>(targetBytes / (static_cast<size_t>(ch) * sizeof(float)));
        if (frames != slot.blockSamples || !commandDesc.inputBuffer || !commandDesc.outputBuffer) return AudioStatus::InvalidArg;
        const size_t totalSamples = static_cast<size_t>(frames) * ch;
        if (slot.scratchOut.size() < totalSamples) {
            slot.scratchOut.resize(totalSamples, 0.0f);
        }

        const float p0 = dsp::Sanitize(commandDesc.param0);
        const float p1 = dsp::Sanitize(commandDesc.param1);

        bool usedConv = false;
        bool hasNonZero = false;
        bool fastSkipped = false;
        ProcessStreamAudio(
            slot,
            static_cast<const float*>(commandDesc.inputBuffer),
            slot.scratchOut.data(),
            frames,
            p0,
            p1,
            false,
            usedConv,
            hasNonZero,
            fastSkipped);
        if (usedConv) {
            ++convolutionCommands_;
        } else {
            ++passthroughCommands_;
        }

        if (commandDesc.outputBuffer && totalSamples > 0u) {
            std::memcpy(commandDesc.outputBuffer, slot.scratchOut.data(), totalSamples * sizeof(float));
        }

        completedCmdId = slot.nextCommandId++;
        if (completedCmdId == 0u) {
            completedCmdId = slot.nextCommandId++;
        }

        ++totalCommandsSubmitted_;
        totalFramesProcessed_ += frames;

        slot.status.state = 1u;
        slot.status.errorCode = 0u;
        std::atomic_thread_fence(std::memory_order_release);
        slot.status.completedCommandId = completedCmdId;

    }

    if (outCommandId) {
        *outCommandId = completedCmdId;
    }
    return AudioStatus::Ok;
}

AudioStatus ChadXdspBackend::Deactivate(XDspStreamId streamId) {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = activeStreams_.find(streamId);
    if (it == activeStreams_.end()) return AudioStatus::NotFound;
    auto slot = it->second;
    activeStreams_.erase(it);
    if (slot && slot->active) {
        slot->active = false;
        slot->status.state = 0u;
        if (singleStreamFast_ == slot) singleStreamFast_.reset();
        --activeStreamCount_;
    }
    return AudioStatus::Ok;
}

ChadXdspStats ChadXdspBackend::GetStats() const {
    std::lock_guard<std::mutex> lock(mutex_);
    ChadXdspStats st{};
    st.maxStreams            = maxStreams_;
    st.activeStreams         = activeStreamCount_;
    st.peakActiveStreams     = peakActiveStreamCount_;
    st.commandsSubmitted     = totalCommandsSubmitted_;
    st.framesProcessed       = totalFramesProcessed_;
    st.convolutionCommands   = convolutionCommands_;
    st.passthroughCommands   = passthroughCommands_;
    st.streamLimitRejections = streamLimitRejections_;
    return st;
}

} // namespace pc_compat::audio
