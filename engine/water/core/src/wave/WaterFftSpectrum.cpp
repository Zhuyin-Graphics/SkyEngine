//
// Created on 2026/12/22.
//

#include <water/wave/WaterFftSpectrum.h>

#include "WaterValidation.h"
#include <algorithm>
#include <cmath>
#include <cstring>

namespace sky::water {
    namespace {
        constexpr float    kPi         = 3.14159265359f;
        constexpr float    kGravity    = 9.81f;
        constexpr uint32_t kGpuFftN    = 256u;
        constexpr uint32_t kCpuFftN    = OceanFftH0Table::CPU_FFT_N;
        constexpr uint32_t kCpuFftLogN = 6u;
        constexpr uint32_t kHalfN      = kCpuFftN / 2u;

        // Must match kC1/kC2 rotation constants in WaterDepth.slang (0 deg, +29 deg, -41 deg).
        constexpr std::array<float, 3> kFftRotCos = {{1.0f, 0.8746197f, 0.7547096f}};
        constexpr std::array<float, 3> kFftRotSin = {{0.0f, 0.4848096f, -0.6560590f}};

        // Default cascade split ratios matching (26 / 79) and (5.2 / 13.7).
        constexpr float kSplitRatio01 = 26.f / 79.f;
        constexpr float kSplitRatio12 = 5.2f / 13.7f;

        struct Complex {
            float re = 0.f;
            float im = 0.f;
        };

        struct Float4 {
            float x = 0.f;
            float y = 0.f;
            float z = 0.f;
            float w = 0.f;
        };

        Complex ComplexMul(Complex a, Complex b) noexcept
        {
            return {a.re * b.re - a.im * b.im, a.re * b.im + a.im * b.re};
        }

        Float4 Float4Add(Float4 a, Float4 b) noexcept
        {
            return {a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w};
        }

        Float4 Float4Sub(Float4 a, Float4 b) noexcept
        {
            return {a.x - b.x, a.y - b.y, a.z - b.z, a.w - b.w};
        }

        float Smoothstep(float edge0, float edge1, float x) noexcept
        {
            const float denom = edge1 - edge0;
            if (denom <= 0.f)
                return x >= edge1 ? 1.f : 0.f;
            const float t = std::clamp((x - edge0) / denom, 0.f, 1.f);
            return t * t * (3.f - 2.f * t);
        }

        Vector2 Rotate2D(const Vector2 &v, float c, float s) noexcept
        {
            return {v.x * c - v.y * s, v.x * s + v.y * c};
        }

        uint32_t PcgHash(uint32_t v) noexcept
        {
            const uint32_t state = v * 747796405u + 2891336453u;
            const uint32_t word  = ((state >> ((state >> 28u) + 4u)) ^ state) * 277803737u;
            return (word >> 22u) ^ word;
        }

        Complex BoxMullerGaussian(int32_t ix, int32_t iz, uint32_t seed) noexcept
        {
            const uint32_t h0  = PcgHash(static_cast<uint32_t>(ix) ^ PcgHash(static_cast<uint32_t>(iz) + seed * 1664525u));
            const uint32_t h1  = PcgHash(h0 + 1013904223u);
            const float    u1  = std::max(static_cast<float>(h0 & 0x00FFFFFFu) * (1.f / 16777216.f), 1e-6f);
            const float    u2  = static_cast<float>(h1 & 0x00FFFFFFu) * (1.f / 16777216.f);
            const float    mag = std::sqrt(-2.f * std::log(u1));
            const float    ang = 2.f * kPi * u2;
            return {mag * std::cos(ang), mag * std::sin(ang)};
        }

        uint32_t BitRev6(uint32_t x) noexcept
        {
            uint32_t r = 0u;
            for (uint32_t i = 0u; i < kCpuFftLogN; ++i) {
                r = (r << 1u) | (x & 1u);
                x >>= 1u;
            }
            return r;
        }

        void RunIfft1D64(std::array<Float4, kCpuFftN> &buf) noexcept
        {
            for (uint32_t s = 0u; s < kCpuFftLogN; ++s) {
                const uint32_t halfSize = 1u << s;
                const uint32_t step     = halfSize << 1u;
                for (uint32_t start = 0u; start < kCpuFftN; start += step) {
                    for (uint32_t j = 0u; j < halfSize; ++j) {
                        const uint32_t idx0  = start + j;
                        const uint32_t idx1  = idx0 + halfSize;
                        const float    angle = (kPi * static_cast<float>(j)) / static_cast<float>(halfSize);
                        const Complex  tw{std::cos(angle), std::sin(angle)};
                        const Float4   a = buf[idx0];
                        const Float4   b = buf[idx1];
                        const Complex  t0 = ComplexMul({b.x, b.y}, tw);
                        const Complex  t1 = ComplexMul({b.z, b.w}, tw);
                        const Float4   t{t0.re, t0.im, t1.re, t1.im};
                        buf[idx0] = Float4Add(a, t);
                        buf[idx1] = Float4Sub(a, t);
                    }
                }
            }
        }

        Complex EvalH0Mode(const OceanFftResolvedParams &params,
                           uint32_t                      c,
                           int32_t                       ix,
                           int32_t                       iz,
                           float                         patchLength,
                           float                         dk) noexcept
        {
            if ((ix == 0 && iz == 0) || ix == -static_cast<int32_t>(kHalfN) || iz == -static_cast<int32_t>(kHalfN))
                return {};

            const float kx = static_cast<float>(ix) * dk;
            const float kz = static_cast<float>(iz) * dk;
            const float k  = std::sqrt(kx * kx + kz * kz);
            if (k <= 1e-6f)
                return {};

            const float kMin           = params.kMin[c];
            const float kMax           = params.kMax[c];
            const float amplitudeScale = params.ampScales[c];
            const float dirAlign       = std::clamp(params.dirAligns[c], 0.f, 1.f);
            // Match GPU FFT_N = 256 Nyquist mask so spectral attenuation aligns across CPU and GPU.
            const float kNyq      = (kPi * static_cast<float>(kGpuFftN)) / patchLength;
            const float lowMask   = (kMin > 0.f) ? Smoothstep(kMin * 0.85f, kMin * 1.15f, k) : 1.f;
            const float highMask  = 1.f - Smoothstep(kMax * 0.85f, kMax * 1.15f, k);
            const float nyqMask   = 1.f - Smoothstep(kNyq * 0.78f, kNyq * 0.98f, k);
            const float bandMask  = lowMask * highMask * nyqMask;
            if (bandMask <= 1e-5f)
                return {};

            const float windSpeed = std::max(params.effectiveWind, 1.f);
            const float fetch     = std::max(params.fetchMeters, 100.f);
            float       wdX       = params.windCX[c];
            float       wdZ       = params.windCZ[c];
            const float wdLenSq   = wdX * wdX + wdZ * wdZ;
            if (wdLenSq > 1e-6f) {
                const float inv = 1.f / std::sqrt(wdLenSq);
                wdX *= inv;
                wdZ *= inv;
            } else {
                wdX = 1.f;
                wdZ = 0.f;
            }

            const float kCap   = k / 370.f;
            const float omega  = std::sqrt(kGravity * k * (1.f + kCap * kCap));
            const float omegaP = 22.f * std::pow((kGravity * kGravity) / std::max(windSpeed * fetch, 1.f), 1.f / 3.f);
            const float alpha  = 0.076f * std::pow((windSpeed * windSpeed) / std::max(fetch * kGravity, 1.f), 0.22f);
            const float sigma  = (omega <= omegaP) ? 0.07f : 0.09f;
            const float delta  = (omega - omegaP) / std::max(sigma * omegaP, 1e-4f);
            const float r      = std::exp(-0.5f * delta * delta);
            const float omP5   = std::max(omega * omega * omega * omega * omega, 1e-6f);
            const float ratio  = omegaP / std::max(omega, 1e-4f);
            const float r2     = ratio * ratio;
            const float sJons  = (alpha * kGravity * kGravity / omP5) * std::exp(-1.25f * r2 * r2) * std::pow(3.3f, r);
            float       sIso   = sJons * (kGravity / std::max(2.f * omega * k, 1e-6f));
            const float capLift = 1.f + 0.22f * std::pow(std::max(k - 1.5f, 0.f), 1.15f);
            sIso *= std::min(capLift, 5.5f);
            if (c == 0u) {
                const float swD = (k - 0.085f) / 0.065f;
                sIso *= 1.f + 0.40f * std::exp(-0.5f * swD * swD);
            }

            const float cosT   = (kx / k) * wdX + (kz / k) * wdZ;
            const float cosPow = cosT * cosT;
            const float dIso   = 1.f / (2.f * kPi);
            const float dDir   = (1.f / (0.56f * kPi)) * (cosPow * (0.35f + 0.65f * std::abs(cosT))) * (cosT > 0.f ? 1.f : 0.16f);
            const float dTheta = dIso + (dDir - dIso) * dirAlign;

            const float   amp = std::sqrt(std::max(sIso * dTheta * dk * dk, 0.f)) * bandMask * amplitudeScale;
            const Complex xi  = BoxMullerGaussian(ix, iz, params.seeds[c]);
            return {xi.re * (amp * 0.70710678f), xi.im * (amp * 0.70710678f)};
        }
    } // namespace

    bool OceanFftResolvedParams::MatchesH0(const OceanFftResolvedParams &other) const noexcept
    {
        return active && other.active && fetchMeters == other.fetchMeters && effectiveWind == other.effectiveWind &&
               cascadeLengths == other.cascadeLengths && kMin == other.kMin && kMax == other.kMax && ampScales == other.ampScales &&
               dirAligns == other.dirAligns && windCX == other.windCX && windCZ == other.windCZ && seeds == other.seeds;
    }

    WaterStatus ValidateOceanFftSettings(const OceanFftSettings &value)
    {
        if (!detail::InRange(value.fetchMeters, 100.0, 1.0e7) ||
            !detail::InRange(value.amplitudeScale, 0.0, 8.0) ||
            !detail::InRange(value.choppiness, 0.0, 3.0) ||
            !detail::InRange(value.foamScale, 0.0, 20.0)) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid OceanFftSettings scalar parameter"};
        }
        for (size_t i = 0; i < 3u; ++i) {
            if (!detail::InRange(value.cascadeLengths[i], 1.0, 10000.0) ||
                !detail::InRange(value.cascadeAmpBoosts[i], 0.0, 16.0) ||
                !detail::InRange(value.cascadeChopScales[i], 0.0, 8.0) ||
                !detail::InRange(value.cascadeFoamBiases[i], 0.0, 4.0) ||
                !detail::InRange(value.cascadeDirAligns[i], 0.0, 1.0)) {
                return WaterError{WaterErrorCode::INVALID_ARGUMENT, "Invalid OceanFftSettings cascade parameter"};
            }
        }
        if (!(value.cascadeLengths[0] > value.cascadeLengths[1] && value.cascadeLengths[1] > value.cascadeLengths[2])) {
            return WaterError{WaterErrorCode::INVALID_ARGUMENT, "OceanFftSettings cascadeLengths must be strictly decreasing"};
        }
        return {};
    }

    float EstimateJonswapRms(float windSpeed, float fetchMeters) noexcept
    {
        const float        omegaP = 22.f * std::pow((kGravity * kGravity) / std::max(windSpeed * fetchMeters, 1.f), 1.f / 3.f);
        const float        alpha  = 0.076f * std::pow((windSpeed * windSpeed) / std::max(fetchMeters * kGravity, 1.f), 0.22f);
        constexpr uint32_t kBins  = 64u;
        constexpr float    kMinOm = 0.1f;
        constexpr float    kMaxOm = 16.0f;
        const float        dOm    = (kMaxOm - kMinOm) / static_cast<float>(kBins);
        float              m0     = 0.f;
        for (uint32_t i = 0u; i < kBins; ++i) {
            const float om    = kMinOm + (static_cast<float>(i) + 0.5f) * dOm;
            const float sigma = (om <= omegaP) ? 0.07f : 0.09f;
            const float delta = (om - omegaP) / std::max(sigma * omegaP, 1e-4f);
            const float r     = std::exp(-0.5f * delta * delta);
            const float om5   = std::max(om * om * om * om * om, 1e-6f);
            const float ratio = omegaP / std::max(om, 1e-4f);
            const float r2    = ratio * ratio;
            const float s     = (alpha * kGravity * kGravity / om5) * std::exp(-1.25f * r2 * r2) * std::pow(3.3f, r);
            m0 += s * dOm;
        }
        return std::sqrt(std::max(m0, 1e-6f));
    }

    OceanFftResolvedParams ResolveOceanFftRuntimeParams(const OceanFftSettings   &fft,
                                                        const GerstnerWaveConfig &gerstner,
                                                        const Vector3            &wind) noexcept
    {
        OceanFftResolvedParams out;
        if (!fft.enabled || ValidateOceanFftSettings(fft) || !detail::FiniteVec3(wind))
            return out;
        if (gerstner.waveCount > WaterStateLimits::MAX_GERSTNER_WAVES)
            return out;

        const uint32_t pWaveCount = gerstner.waveCount;
        float          ampSqSum   = 0.f;
        float          steepSum   = 0.f;
        float          speedSum   = 0.f;
        uint32_t       activeW    = 0u;
        for (uint32_t i = 0u; i < pWaveCount; ++i) {
            const auto &w = gerstner.waves[i];
            if (!std::isfinite(w.amplitude) || !std::isfinite(w.steepness) || !std::isfinite(w.speedScale) ||
                !std::isfinite(w.directionRadians) || w.amplitude < 0.f) {
                return out;
            }
            if (w.amplitude > 1e-5f) {
                ampSqSum += w.amplitude * w.amplitude;
                steepSum += w.steepness;
                speedSum += w.speedScale;
                ++activeW;
            }
        }
        const float windSpeedRaw = std::hypot(wind.x, wind.z);
        if (!std::isfinite(windSpeedRaw) || !std::isfinite(ampSqSum) || !std::isfinite(steepSum) || !std::isfinite(speedSum))
            return out;
        const float gerstnerRms = std::sqrt(0.5f * ampSqSum);
        float       targetRms   = gerstnerRms;
        if (activeW == 0u && windSpeedRaw > 0.25f)
            targetRms = std::clamp(0.035f * windSpeedRaw, 0.05f, 1.5f);
        if (!std::isfinite(targetRms) || targetRms <= 1e-4f)
            return out;

        float windDirX = 1.f;
        float windDirZ = 0.f;
        if (windSpeedRaw > 0.25f) {
            windDirX = wind.x / windSpeedRaw;
            windDirZ = wind.z / windSpeedRaw;
        } else if (pWaveCount > 0u) {
            windDirX = std::cos(gerstner.waves[0].directionRadians);
            windDirZ = std::sin(gerstner.waves[0].directionRadians);
        }

        const float fetchMeters    = fft.fetchMeters;
        const float effectiveWind  = std::clamp(std::max(windSpeedRaw, 8.0f + gerstnerRms * 20.0f), 5.0f, 26.0f);
        const float specRms        = EstimateJonswapRms(effectiveWind, fetchMeters);
        const float amplitudeScale = std::clamp(targetRms / std::max(specRms, 1e-4f), 0.f, 4.0f) * fft.amplitudeScale;
        if (amplitudeScale <= 1e-4f)
            return out;

        const float avgSteep      = activeW > 0u ? (steepSum / static_cast<float>(activeW)) : 0.25f;
        const float baseLambda    = std::clamp(avgSteep * 2.8f, 0.45f, 1.25f) * fft.choppiness;
        const float avgSpeedScale = activeW > 0u ? std::max(speedSum / static_cast<float>(activeW), 0.05f) : 1.0f;

        const float splitLen01 = std::max(0.5f, fft.cascadeLengths[1] * kSplitRatio01);
        const float splitLen12 = std::max(0.25f, fft.cascadeLengths[2] * kSplitRatio12);

        out.active         = true;
        out.fetchMeters    = fetchMeters;
        out.effectiveWind  = effectiveWind;
        out.speedScale     = avgSpeedScale;
        out.foamScale      = fft.foamScale;
        out.cascadeLengths = fft.cascadeLengths;
        out.kMin           = {{0.f, (2.f * kPi) / splitLen01, (2.f * kPi) / splitLen12}};
        out.kMax           = {{(2.f * kPi) / splitLen01, (2.f * kPi) / splitLen12, (kPi * static_cast<float>(kGpuFftN)) / fft.cascadeLengths[2]}};
        out.dirAligns      = fft.cascadeDirAligns;
        out.foamBiases     = fft.cascadeFoamBiases;
        out.seeds          = fft.cascadeSeeds;

        for (uint32_t c = 0u; c < 3u; ++c) {
            out.ampScales[c] = amplitudeScale * fft.cascadeAmpBoosts[c];
            out.lambdas[c]   = baseLambda * fft.cascadeChopScales[c];
            const float rc   = kFftRotCos[c];
            const float rs   = kFftRotSin[c];
            out.windCX[c]    = windDirX * rc + windDirZ * rs;
            out.windCZ[c]    = -windDirX * rs + windDirZ * rc;
        }
        return out;
    }

    std::shared_ptr<const OceanFftH0Table> BuildOceanFftH0Table(const OceanFftResolvedParams &params)
    {
        if (!params.active)
            return nullptr;
        auto table = std::make_shared<OceanFftH0Table>();
        table->packedH0.assign(static_cast<size_t>(OceanFftH0Table::CASCADES) * kCpuFftN * kCpuFftN * 4u, 0.f);

        for (uint32_t c = 0u; c < OceanFftH0Table::CASCADES; ++c) {
            const float patchLength = std::max(params.cascadeLengths[c], 0.5f);
            const float dk          = (2.f * kPi) / patchLength;
            for (uint32_t n = 0u; n < kCpuFftN; ++n) {
                const int32_t kzIdx = (n < kHalfN) ? static_cast<int32_t>(n) : (static_cast<int32_t>(n) - static_cast<int32_t>(kCpuFftN));
                for (uint32_t m = 0u; m < kCpuFftN; ++m) {
                    const int32_t kxIdx =
                        (m < kHalfN) ? static_cast<int32_t>(m) : (static_cast<int32_t>(m) - static_cast<int32_t>(kCpuFftN));
                    if ((m == 0u && n == 0u) || m == kHalfN || n == kHalfN)
                        continue;
                    const Complex h0Pos = EvalH0Mode(params, c, kxIdx, kzIdx, patchLength, dk);
                    const Complex h0Neg = EvalH0Mode(params, c, -kxIdx, -kzIdx, patchLength, dk);
                    const size_t  idx   = ((static_cast<size_t>(c) * kCpuFftN + n) * kCpuFftN + m) * 4u;
                    table->packedH0[idx + 0] = h0Pos.re;
                    table->packedH0[idx + 1] = h0Pos.im;
                    table->packedH0[idx + 2] = h0Neg.re;
                    table->packedH0[idx + 3] = -h0Neg.im;
                }
            }
        }
        return table;
    }

    std::shared_ptr<const OceanFftCpuField> OceanFftCpuField::Evaluate(const OceanFftResolvedParams &params,
                                                                       const OceanFftH0Table        &h0,
                                                                       double                        wavePhaseSeconds)
    {
        if (!params.active || h0.packedH0.size() < static_cast<size_t>(CASCADES) * CPU_FFT_N * CPU_FFT_N * 4u)
            return nullptr;

        auto field          = std::make_shared<OceanFftCpuField>();
        field->phaseSeconds = wavePhaseSeconds;
        field->grid.assign(static_cast<size_t>(CASCADES) * CPU_FFT_N * CPU_FFT_N * 6u, 0.f);
        for (uint32_t c = 0u; c < CASCADES; ++c)
            field->invLengths[c] = 1.f / std::max(params.cascadeLengths[c], 0.5f);

        std::vector<Float4> temp0(static_cast<size_t>(CPU_FFT_N) * CPU_FFT_N);
        std::vector<Float4> temp1(static_cast<size_t>(CPU_FFT_N) * CPU_FFT_N);
        std::array<Float4, CPU_FFT_N> row0{};
        std::array<Float4, CPU_FFT_N> row1{};

        const float timeSec = static_cast<float>(wavePhaseSeconds);
        for (uint32_t c = 0u; c < CASCADES; ++c) {
            const float patchLength = std::max(params.cascadeLengths[c], 0.5f);
            const float dk          = (2.f * kPi) / patchLength;
            const float lambda      = params.lambdas[c];
            const float foamBias    = params.foamBiases[c];
            const float foamScale   = params.foamScale;

            for (uint32_t n = 0u; n < CPU_FFT_N; ++n) {
                const int32_t kzIdx = (n < kHalfN) ? static_cast<int32_t>(n) : (static_cast<int32_t>(n) - static_cast<int32_t>(CPU_FFT_N));
                for (uint32_t m = 0u; m < CPU_FFT_N; ++m) {
                    const int32_t kxIdx =
                        (m < kHalfN) ? static_cast<int32_t>(m) : (static_cast<int32_t>(m) - static_cast<int32_t>(CPU_FFT_N));
                    const float   kx    = static_cast<float>(kxIdx) * dk;
                    const float   kz    = static_cast<float>(kzIdx) * dk;
                    const float   k     = std::sqrt(kx * kx + kz * kz);
                    Complex       hTilde{};
                    if (!((m == 0u && n == 0u) || m == kHalfN || n == kHalfN) && k > 1e-6f) {
                        const size_t hIdx  = ((static_cast<size_t>(c) * CPU_FFT_N + n) * CPU_FFT_N + m) * 4u;
                        const float  kCap  = k / 370.f;
                        const float  omega = std::sqrt(kGravity * k * (1.f + kCap * kCap));
                        const float  phase = omega * params.speedScale * timeSec;
                        const float  sp    = std::sin(phase);
                        const float  cp    = std::cos(phase);
                        const Complex p0   = ComplexMul({h0.packedH0[hIdx + 0], h0.packedH0[hIdx + 1]}, {cp, sp});
                        const Complex p1   = ComplexMul({h0.packedH0[hIdx + 2], h0.packedH0[hIdx + 3]}, {cp, -sp});
                        hTilde             = {0.70710678f * (p0.re + p1.re), 0.70710678f * (p0.im + p1.im)};
                    }
                    const float   invK = (k > 1e-6f) ? (1.f / k) : 0.f;
                    const Complex b0x  = ComplexMul({1.f, -(kx * kz) * invK}, hTilde);
                    const Complex b0z  = ComplexMul({-kz * invK, kx * invK}, hTilde);
                    const Complex b1x  = ComplexMul({-kz, kx}, hTilde);
                    const Complex b1z  = ComplexMul({-(kx * kx) * invK, -(kz * kz) * invK}, hTilde);
                    const uint32_t rev = BitRev6(m);
                    row0[rev]          = {b0x.re, b0x.im, b0z.re, b0z.im};
                    row1[rev]          = {b1x.re, b1x.im, b1z.re, b1z.im};
                }
                RunIfft1D64(row0);
                RunIfft1D64(row1);
                for (uint32_t m = 0u; m < CPU_FFT_N; ++m) {
                    const size_t tIdx = static_cast<size_t>(n) * CPU_FFT_N + m;
                    temp0[tIdx]       = row0[m];
                    temp1[tIdx]       = row1[m];
                }
            }

            for (uint32_t x = 0u; x < CPU_FFT_N; ++x) {
                for (uint32_t y = 0u; y < CPU_FFT_N; ++y) {
                    const size_t   tIdx = static_cast<size_t>(y) * CPU_FFT_N + x;
                    const uint32_t rev  = BitRev6(y);
                    row0[rev]           = temp0[tIdx];
                    row1[rev]           = temp1[tIdx];
                }
                RunIfft1D64(row0);
                RunIfft1D64(row1);
                for (uint32_t y = 0u; y < CPU_FFT_N; ++y) {
                    const Float4 b0    = row0[y];
                    const Float4 b1    = row1[y];
                    const float  h     = std::clamp(b0.x, -16.f, 16.f);
                    const float  dDxdz = b0.y * lambda;
                    const float  dx    = std::clamp(b0.z * lambda, -16.f, 16.f);
                    const float  dz    = std::clamp(b0.w * lambda, -16.f, 16.f);
                    const float  sx    = b1.x;
                    const float  sz    = b1.y;
                    const float  dDxdx = b1.z * lambda;
                    const float  dDzdz = b1.w * lambda;

                    const float jxx    = 1.f + dDxdx;
                    const float jzz    = 1.f + dDzdz;
                    const float J      = jxx * jzz - dDxdz * dDxdz;
                    const float fold   = std::clamp((foamBias - J) * foamScale, 0.f, 1.f);
                    const float denom  = std::max(1.f + dDxdx + dDzdz, 0.35f);
                    const float slopeX = std::clamp(sx / denom, -4.f, 4.f);
                    const float slopeZ = std::clamp(sz / denom, -4.f, 4.f);

                    const size_t outIdx = ((static_cast<size_t>(c) * CPU_FFT_N + y) * CPU_FFT_N + x) * 6u;
                    field->grid[outIdx + 0] = dx;
                    field->grid[outIdx + 1] = h;
                    field->grid[outIdx + 2] = dz;
                    field->grid[outIdx + 3] = fold;
                    field->grid[outIdx + 4] = slopeX;
                    field->grid[outIdx + 5] = slopeZ;
                }
            }
        }
        return field;
    }

    OceanFftCpuField::RawSample OceanFftCpuField::SampleCascade(uint32_t c, const Vector2 &rotatedXZ) const noexcept
    {
        const float   nF = static_cast<float>(CPU_FFT_N);
        const float   u  = rotatedXZ.x * invLengths[c];
        const float   v  = rotatedXZ.y * invLengths[c];
        const float   fu = u - std::floor(u);
        const float   fv = v - std::floor(v);
        // Match GPU 256x256 texture texel-center shift (0.5 / 256 of patch length) instead of 0.5 / 64.
        constexpr float kGpuTexelShift = 0.5f * static_cast<float>(CPU_FFT_N) / static_cast<float>(kGpuFftN);
        const float     fx             = fu * nF - kGpuTexelShift;
        const float     fy             = fv * nF - kGpuTexelShift;
        const float   ixF = std::floor(fx);
        const float   iyF = std::floor(fy);
        const float   tx  = fx - ixF;
        const float   ty  = fy - iyF;
        constexpr int32_t kMask = static_cast<int32_t>(CPU_FFT_N - 1u);
        const int32_t x0  = static_cast<int32_t>(ixF) & kMask;
        const int32_t y0  = static_cast<int32_t>(iyF) & kMask;
        const int32_t x1  = (x0 + 1) & kMask;
        const int32_t y1  = (y0 + 1) & kMask;

        const size_t base = static_cast<size_t>(c) * CPU_FFT_N * CPU_FFT_N;
        const float *p00  = grid.data() + (base + static_cast<size_t>(y0) * CPU_FFT_N + static_cast<size_t>(x0)) * 6u;
        const float *p10  = grid.data() + (base + static_cast<size_t>(y0) * CPU_FFT_N + static_cast<size_t>(x1)) * 6u;
        const float *p01  = grid.data() + (base + static_cast<size_t>(y1) * CPU_FFT_N + static_cast<size_t>(x0)) * 6u;
        const float *p11  = grid.data() + (base + static_cast<size_t>(y1) * CPU_FFT_N + static_cast<size_t>(x1)) * 6u;

        const auto bilerp = [&](size_t ch) noexcept -> float {
            const float a = p00[ch] + (p10[ch] - p00[ch]) * tx;
            const float b = p01[ch] + (p11[ch] - p01[ch]) * tx;
            return a + (b - a) * ty;
        };
        return {
            Vector3{bilerp(0), bilerp(1), bilerp(2)},
            Vector2{bilerp(4), bilerp(5)},
            bilerp(3),
        };
    }

    OceanFftCpuField::RawSample OceanFftCpuField::SampleRaw(const Vector2 &xz) const noexcept
    {
        const RawSample r0 = SampleCascade(0u, xz);
        const RawSample r1 = SampleCascade(1u, Rotate2D(xz, kFftRotCos[1], -kFftRotSin[1]));
        const RawSample r2 = SampleCascade(2u, Rotate2D(xz, kFftRotCos[2], -kFftRotSin[2]));

        const Vector2 d1xz = Rotate2D({r1.displacement.x, r1.displacement.z}, kFftRotCos[1], kFftRotSin[1]);
        const Vector2 d2xz = Rotate2D({r2.displacement.x, r2.displacement.z}, kFftRotCos[2], kFftRotSin[2]);
        const Vector2 s1   = Rotate2D(r1.slope, kFftRotCos[1], kFftRotSin[1]);
        const Vector2 s2   = Rotate2D(r2.slope, kFftRotCos[2], kFftRotSin[2]);

        return {
            Vector3{r0.displacement.x + d1xz.x + d2xz.x,
                    r0.displacement.y + r1.displacement.y + r2.displacement.y,
                    r0.displacement.z + d1xz.y + d2xz.y},
            Vector2{r0.slope.x + s1.x + s2.x, r0.slope.y + s1.y + s2.y},
            std::clamp(r0.fold * 0.90f + r1.fold * 0.85f + r2.fold * 0.48f, 0.f, 1.f),
        };
    }

    OceanFftCpuSample OceanFftCpuField::Sample(const Vector2 &worldXZ) const noexcept
    {
        const RawSample first = SampleRaw(worldXZ);
        // One Eulerian fixed-point step to invert horizontal choppy displacement.
        const Vector2   evalXZ{worldXZ.x - first.displacement.x, worldXZ.y - first.displacement.z};
        const RawSample corrected = SampleRaw(evalXZ);

        Vector3 normal{-corrected.slope.x, 1.f, -corrected.slope.y};
        const float lenSq = normal.x * normal.x + normal.y * normal.y + normal.z * normal.z;
        if (std::isfinite(lenSq) && lenSq > 1e-8f) {
            const float inv = 1.f / std::sqrt(lenSq);
            normal          = {normal.x * inv, normal.y * inv, normal.z * inv};
        } else {
            normal = {0.f, 1.f, 0.f};
        }
        return {
            corrected.displacement,
            normal,
            Vector3{corrected.slope.x * 1.5f, 0.f, corrected.slope.y * 1.5f},
            corrected.fold,
        };
    }
} // namespace sky::water
