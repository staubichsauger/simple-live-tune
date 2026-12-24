#include "dsp/PitchDetector.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <utility>

namespace simplelivetune::dsp {

void PitchDetector::prepare(
    double sampleRate, float minFrequencyHz, float maxFrequencyHz, int maximumWindowSize)
{
    sampleRate_ = sampleRate;
    minFrequencyHz_ = minFrequencyHz;
    maxFrequencyHz_ = maxFrequencyHz;
    // Preallocate for the largest possible lag (+1 neighbor for boundary
    // parabolic interpolation) so neither detection path allocates on the
    // audio thread.
    const auto maxTauCap = static_cast<std::size_t>(std::ceil(sampleRate_ / minFrequencyHz_)) + 3;
    nsdf_.assign(maxTauCap, 0.0f);
    acf_.assign(maxTauCap, 0.0);
    divisor_.assign(maxTauCap, 0.0);
    previousWindow_.assign(static_cast<std::size_t>(std::max(16, maximumWindowSize)), 0.0f);
    reset();
}

void PitchDetector::reset()
{
    previousF0Hz_ = 0.0f;
    unvoicedStreak_ = 0;
    cachedWindowSize_ = 0;
    cachedMinTau_ = 0;
    cachedMaxTau_ = 0;
    refreshTau_ = 0;
    correlationCacheValid_ = false;
}

PitchResult PitchDetector::detect(const float* samples, int numSamples)
{
    return detectImpl(samples, numSamples, numSamples, false);
}

PitchResult PitchDetector::detectIncremental(
    const float* samples, int numSamples, int advancedSamples)
{
    return detectImpl(samples, numSamples, advancedSamples, true);
}

PitchResult PitchDetector::detectImpl(
    const float* samples, int numSamples, int advancedSamples, bool allowIncremental)
{
    const auto unvoiced = [this]() -> PitchResult {
        if (unvoicedStreak_ < kUnvoicedFramesToReset)
            ++unvoicedStreak_;
        if (unvoicedStreak_ >= kUnvoicedFramesToReset)
            previousF0Hz_ = 0.0f;
        return {};
    };

    if (numSamples < 16)
        return unvoiced();

    const auto minTau = std::max(2, static_cast<int>(std::floor(sampleRate_ / maxFrequencyHz_)));
    const auto maxTau = std::min({ numSamples - 3,
        static_cast<int>(std::ceil(sampleRate_ / minFrequencyHz_)),
        static_cast<int>(nsdf_.size()) - 2 });
    if (minTau >= maxTau)
        return unvoiced();

    auto energy = 0.0;
    for (int i = 0; i < numSamples; ++i)
        energy += static_cast<double>(samples[i]) * samples[i];
    if (!std::isfinite(energy)) {
        cachedWindowSize_ = 0;
        correlationCacheValid_ = false;
        return unvoiced();
    }
    const auto rms = std::sqrt(energy / static_cast<double>(numSamples));

    const auto computeMinTau = minTau - 1;
    const auto computeMaxTau = maxTau + 1;
    const auto cacheMatches = allowIncremental
        && correlationCacheValid_
        && cachedWindowSize_ == numSamples
        && cachedMinTau_ == computeMinTau
        && cachedMaxTau_ == computeMaxTau
        && numSamples <= static_cast<int>(previousWindow_.size());

    if (cacheMatches && advancedSamples == 0) {
        if (rms < static_cast<double>(minimumRms_))
            return unvoiced();
        return pickResult(minTau, maxTau);
    }

    computeDivisors(samples, numSamples, computeMaxTau, energy);

    if (cacheMatches && advancedSamples > 0 && advancedSamples < numSamples) {
        updateCorrelations(samples, numSamples, computeMinTau, computeMaxTau, advancedSamples);
        // Round-robin refresh 1 lag per hop to bound long-run FP drift.
        if (refreshTau_ < computeMinTau || refreshTau_ > computeMaxTau)
            refreshTau_ = computeMinTau;
        auto freshAcf = 0.0;
        const auto pairCount = numSamples - refreshTau_;
        for (int i = 0; i < pairCount; ++i)
            freshAcf += static_cast<double>(samples[i]) * static_cast<double>(samples[i + refreshTau_]);
        acf_[static_cast<std::size_t>(refreshTau_)] = freshAcf;
        ++refreshTau_;
    } else {
        recomputeCorrelations(samples, numSamples, computeMinTau, computeMaxTau);
        refreshTau_ = computeMinTau;
    }

    computeNsdf(computeMinTau, computeMaxTau);
    storeWindow(samples, numSamples, computeMinTau, computeMaxTau);

    if (rms < static_cast<double>(minimumRms_))
        return unvoiced();

    return pickResult(minTau, maxTau);
}

void PitchDetector::computeDivisors(const float* samples, int numSamples, int maxTau, double energy)
{
    // Exact O(1)-per-lag MPM divisor recurrence:
    //   m(0) = 2 * sum(x^2)
    //   m(tau) = m(tau - 1) - x[N - tau]^2 - x[tau - 1]^2
    auto running = 2.0 * energy;
    divisor_[0] = running;
    for (int tau = 1; tau <= maxTau; ++tau) {
        const auto tail = static_cast<double>(samples[numSamples - tau]);
        const auto head = static_cast<double>(samples[tau - 1]);
        running -= tail * tail + head * head;
        divisor_[static_cast<std::size_t>(tau)] = running > 0.0 ? running : 0.0;
    }
}

void PitchDetector::recomputeCorrelations(const float* samples, int numSamples, int minTau, int maxTau)
{
    for (int tau = minTau; tau <= maxTau; ++tau) {
        auto acf = 0.0;
        const auto pairCount = numSamples - tau;
        for (int i = 0; i < pairCount; ++i)
            acf += static_cast<double>(samples[i]) * static_cast<double>(samples[i + tau]);
        acf_[static_cast<std::size_t>(tau)] = acf;
    }
}

void PitchDetector::updateCorrelations(
    const float* samples, int numSamples, int minTau, int maxTau, int advancedSamples)
{
    for (int tau = minTau; tau <= maxTau; ++tau) {
        const auto pairCount = numSamples - tau;
        if (advancedSamples >= pairCount) {
            auto acf = 0.0;
            for (int i = 0; i < pairCount; ++i)
                acf += static_cast<double>(samples[i]) * static_cast<double>(samples[i + tau]);
            acf_[static_cast<std::size_t>(tau)] = acf;
        } else {
            auto& acf = acf_[static_cast<std::size_t>(tau)];
            for (int i = 0; i < advancedSamples; ++i)
                acf -= static_cast<double>(previousWindow_[static_cast<std::size_t>(i)])
                    * static_cast<double>(previousWindow_[static_cast<std::size_t>(i + tau)]);
            for (int i = pairCount - advancedSamples; i < pairCount; ++i)
                acf += static_cast<double>(samples[i]) * static_cast<double>(samples[i + tau]);
        }
    }
}

void PitchDetector::computeNsdf(int minTau, int maxTau)
{
    for (int tau = minTau; tau <= maxTau; ++tau) {
        const auto divisor = divisor_[static_cast<std::size_t>(tau)];
        const auto acf = acf_[static_cast<std::size_t>(tau)];
        nsdf_[static_cast<std::size_t>(tau)] = (divisor > 0.0 && std::isfinite(acf))
            ? static_cast<float>((2.0 * acf) / divisor)
            : 0.0f;
    }
}

void PitchDetector::storeWindow(const float* samples, int numSamples, int minTau, int maxTau)
{
    if (numSamples > static_cast<int>(previousWindow_.size())) {
        cachedWindowSize_ = 0;
        correlationCacheValid_ = false;
        return;
    }
    std::copy_n(samples, numSamples, previousWindow_.data());
    cachedWindowSize_ = numSamples;
    cachedMinTau_ = minTau;
    cachedMaxTau_ = maxTau;
    correlationCacheValid_ = true;
}

PitchResult PitchDetector::pickResult(int minTau, int maxTau)
{
    PitchResult result;
    const auto unvoiced = [this, &result]() -> PitchResult {
        if (unvoicedStreak_ < kUnvoicedFramesToReset)
            ++unvoicedStreak_;
        if (unvoicedStreak_ >= kUnvoicedFramesToReset)
            previousF0Hz_ = 0.0f;
        return result;
    };

    const auto isLocalPeak = [this](int tau) {
        return nsdf_[static_cast<std::size_t>(tau)] > nsdf_[static_cast<std::size_t>(tau - 1)]
            && nsdf_[static_cast<std::size_t>(tau)] >= nsdf_[static_cast<std::size_t>(tau + 1)]
            && nsdf_[static_cast<std::size_t>(tau)] > kPeakPickFloor;
    };

    const auto interpolatePeak = [this](int tau) {
        const auto ym1 = nsdf_[static_cast<std::size_t>(tau - 1)];
        const auto y0 = nsdf_[static_cast<std::size_t>(tau)];
        const auto yp1 = nsdf_[static_cast<std::size_t>(tau + 1)];
        auto refinedTau = static_cast<float>(tau);
        auto refinedValue = y0;
        const auto denom = ym1 - 2.0f * y0 + yp1;
        if (std::abs(denom) > 1.0e-6f) {
            const auto delta = 0.5f * (ym1 - yp1) / denom;
            refinedTau += delta;
            refinedValue = y0 - 0.25f * (ym1 - yp1) * delta;
        }
        if (!std::isfinite(refinedTau) || !std::isfinite(refinedValue))
            return std::pair { 0.0f, 0.0f };
        return std::pair { refinedTau, std::clamp(refinedValue, 0.0f, 1.0f) };
    };

    // MPM: find the highest candidate peak, then pick the first (shortest-lag)
    // peak within 93% of it. Use interpolated peak heights in both passes so
    // non-integer high-frequency fundamentals are not discarded before
    // parabolic refinement.
    auto globalPeak = 0.0f;
    for (int tau = minTau; tau <= maxTau; ++tau) {
        if (!isLocalPeak(tau))
            continue;
        const auto [refinedTau, refinedValue] = interpolatePeak(tau);
        if (refinedTau >= 1.0f)
            globalPeak = std::max(globalPeak, refinedValue);
    }
    if (globalPeak <= 0.0f)
        return unvoiced();

    auto bestTau = 0;
    auto bestValue = 0.0f;
    auto bestF0Hz = 0.0f;
    for (int tau = minTau; tau <= maxTau; ++tau) {
        if (!isLocalPeak(tau))
            continue;
        const auto [refinedTau, refinedValue] = interpolatePeak(tau);
        if (refinedTau < 1.0f || refinedValue < 0.93f * globalPeak)
            continue;

        const auto f0Hz = static_cast<float>(sampleRate_ / refinedTau);
        if (!std::isfinite(f0Hz)
            || f0Hz < minFrequencyHz_ * 0.95f
            || f0Hz > maxFrequencyHz_ * 1.05f)
            continue;

        // Gate the first in-range peak only. Skipping ahead to a clearer longer-lag
        // peak would report a subharmonic (usually an octave down).
        if (refinedValue < confidenceThreshold_)
            break;

        bestTau = tau;
        bestValue = refinedValue;
        bestF0Hz = f0Hz;
        break;
    }

    if (bestTau == 0)
        return unvoiced();

    result.f0Hz = bestF0Hz;
    result.confidence = std::clamp(bestValue, 0.0f, 1.0f);
    result.voiced = true;

    if (previousF0Hz_ > 0.0f) {
        const auto jump = std::abs(1200.0f * std::log2(result.f0Hz / previousF0Hz_));
        if (jump > 900.0f && result.confidence < 0.9f)
            result.voiced = false;
    }

    if (!result.voiced)
        return unvoiced();

    previousF0Hz_ = result.f0Hz;
    unvoicedStreak_ = 0;
    return result;
}

} // namespace simplelivetune::dsp
