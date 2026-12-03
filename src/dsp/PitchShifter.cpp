#include "dsp/PitchShifter.h"

#include <algorithm>
#include <bit>
#include <cmath>
#include <numbers>

namespace simplelivetune::dsp {

void PitchShifter::prepare(double sampleRate)
{
    sampleRate_ = sampleRate;
    const auto minSize = static_cast<std::size_t>(std::max(8192, static_cast<int>(sampleRate_ * 0.12)));
    const auto pow2Size = std::bit_ceil(minSize);
    buffer_.assign(pow2Size, 0.0f);
    bufferMask_ = static_cast<int>(pow2Size - 1);
    maxDelaySamples_ = static_cast<float>(buffer_.size() - 4);
    maxFadeSamples_ = std::max(16, static_cast<int>(sampleRate_ * 0.003));
    reset();
}

void PitchShifter::reset()
{
    std::fill(buffer_.begin(), buffer_.end(), 0.0f);
    writeIndex_ = 0;
    ratio_ = 1.0f;
    periodSamples_ = static_cast<float>(sampleRate_ / 220.0);
    delay_ = kMinDelaySamples;
    fadeDelay_ = kMinDelaySamples;
    fadeLength_ = 0;
    fadeRemaining_ = 0;
}

void PitchShifter::setRatio(float ratio)
{
    if (!std::isfinite(ratio))
        ratio = 1.0f;
    ratio_ = std::clamp(ratio, 0.5f, 2.0f);
}

void PitchShifter::setPitchPeriodSamples(float periodSamples)
{
    if (!std::isfinite(periodSamples))
        return;
    periodSamples_ = std::clamp(periodSamples, 8.0f, maxDelaySamples_ * 0.5f);
}

float PitchShifter::readInterpolated(float delaySamples) const
{
    if (!std::isfinite(delaySamples))
        delaySamples = kMinDelaySamples;
    delaySamples = std::clamp(delaySamples, kMinDelaySamples, maxDelaySamples_);

    // Split delay into integer/fractional parts before subtracting from
    // writeIndex_ to preserve full 24-bit fractional precision and guarantee
    // base + 2 <= writeIndex_.
    const auto intDelay = static_cast<int>(std::ceil(delaySamples));
    const auto frac = static_cast<float>(intDelay) - delaySamples;
    const auto base = (writeIndex_ - intDelay) & bufferMask_;

    const auto at = [&](int offset) {
        return buffer_[static_cast<std::size_t>((base + offset) & bufferMask_)];
    };

    const auto y0 = at(-1);
    const auto y1 = at(0);
    const auto y2 = at(1);
    const auto y3 = at(2);
    const auto c0 = y1;
    const auto c1 = 0.5f * (y2 - y0);
    const auto c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
    const auto c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
    return ((c3 * frac + c2) * frac + c1) * frac + c0;
}

void PitchShifter::startCrossfade(float jumpAmount)
{
    const auto drift = std::abs(1.0f - ratio_);
    auto fadeLen = static_cast<float>(maxFadeSamples_);
    if (drift > 1.0e-4f)
        fadeLen = std::min(fadeLen, 0.45f * periodSamples_ / drift);
    fadeLength_ = std::max(8, static_cast<int>(fadeLen));
    fadeRemaining_ = fadeLength_;
    fadeDelay_ = delay_;
    delay_ = std::clamp(delay_ + jumpAmount, kMinDelaySamples, maxDelaySamples_);

    // Recursive cosine oscillator for raised-cosine fade weights (1 cos per fade).
    const auto step = std::numbers::pi_v<float> / static_cast<float>(fadeLength_);
    const auto cosStep = std::cos(step);
    fadeCosCurr_ = 1.0f;
    fadeCosPrev_ = cosStep; // cos(-step) == cos(step)
    fadeCosCoeff_ = 2.0f * cosStep;
}

float PitchShifter::processSample(float input)
{
    if (buffer_.empty())
        return input;

    buffer_[static_cast<std::size_t>(writeIndex_)] = input;

    // The tap drifts at (1 - ratio) samples per sample; ratio == 1 freezes it,
    // so engaging/disengaging correction never causes a delay discontinuity.
    const auto drift = 1.0f - ratio_;
    delay_ += drift;
    if (fadeRemaining_ > 0)
        fadeDelay_ += drift;

    // Only start a new crossfade once any active fade has completed, and jump
    // by an integer multiple of periodSamples_ in one step so sudden period
    // shrinks cannot trigger consecutive clobbering splices.
    if (fadeRemaining_ == 0) {
        const auto absDrift = std::abs(drift);
        auto fadeLen = static_cast<float>(maxFadeSamples_);
        if (absDrift > 1.0e-4f)
            fadeLen = std::min(fadeLen, 0.45f * periodSamples_ / absDrift);
        const auto actualFadeLen = std::max(8, static_cast<int>(fadeLen));
        const auto fadeGuard = absDrift * static_cast<float>(actualFadeLen);
        const auto lowerBound = kMinDelaySamples + fadeGuard;
        const auto upperBound = lowerBound + periodSamples_;

        if (delay_ < lowerBound) {
            const auto periods = std::max(1.0f, std::ceil((lowerBound - delay_) / periodSamples_));
            startCrossfade(periods * periodSamples_);
        } else if (delay_ > upperBound) {
            const auto periods = std::max(1.0f, std::ceil((delay_ - upperBound) / periodSamples_));
            startCrossfade(-periods * periodSamples_);
        }
    }

    auto out = readInterpolated(delay_);
    if (fadeRemaining_ > 0) {
        const auto newWeight = std::clamp(0.5f - 0.5f * fadeCosCurr_, 0.0f, 1.0f);
        const auto nextCos = fadeCosCoeff_ * fadeCosCurr_ - fadeCosPrev_;
        fadeCosPrev_ = fadeCosCurr_;
        fadeCosCurr_ = nextCos;
        out = newWeight * out + (1.0f - newWeight) * readInterpolated(fadeDelay_);
        --fadeRemaining_;
    }

    writeIndex_ = (writeIndex_ + 1) & bufferMask_;
    return out;
}

void PitchShifter::process(const float* input, float* output, int numSamples)
{
    for (int i = 0; i < numSamples; ++i)
        output[i] = processSample(input[i]);
}

} // namespace simplelivetune::dsp
