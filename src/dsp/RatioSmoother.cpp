#include "dsp/RatioSmoother.h"

#include <algorithm>
#include <cmath>

namespace simplelivetune::dsp {

void RatioSmoother::prepare(double sampleRate)
{
    sampleRate_ = sampleRate;
    updateAlpha();
    reset();
}

void RatioSmoother::reset(float ratio)
{
    if (!std::isfinite(ratio))
        ratio = 1.0f;
    currentRatio_ = std::clamp(ratio, 0.01f, 100.0f);
    currentCents_ = 1200.0f * std::log2(currentRatio_);
    lastTargetRatio_ = currentRatio_;
    lastCorrectionAmount_ = correctionAmount_;
    cachedTargetCents_ = correctionAmount_ * currentCents_;
    transitionActive_ = false;
}

void RatioSmoother::setRetuneTimeMs(float milliseconds)
{
    retuneTimeMs_ = std::max(0.0f, milliseconds);
    updateAlpha();
}

void RatioSmoother::setNoteTransitionTimeMs(float milliseconds)
{
    noteTransitionMs_ = std::max(0.0f, milliseconds);
    updateAlpha();
}

void RatioSmoother::setCorrectionAmount(float amount)
{
    correctionAmount_ = std::clamp(amount, 0.0f, 1.0f);
}

float RatioSmoother::alphaForTime(double sampleRate, float milliseconds)
{
    if (milliseconds <= 0.001f)
        return 1.0f;
    const auto tauSamples = sampleRate * static_cast<double>(milliseconds) * 0.001;
    return static_cast<float>(1.0 - std::exp(-1.0 / tauSamples));
}

void RatioSmoother::updateAlpha()
{
    alphaPerSample_ = alphaForTime(sampleRate_, retuneTimeMs_);
    transitionAlpha_ = alphaForTime(sampleRate_, noteTransitionMs_);
}

float RatioSmoother::process(float targetRatio, int numSamples)
{
    if (numSamples <= 0)
        return currentRatio_;

    if (!std::isfinite(targetRatio))
        targetRatio = 1.0f;
    targetRatio = std::clamp(targetRatio, 0.01f, 100.0f);

    if (targetRatio != lastTargetRatio_ || correctionAmount_ != lastCorrectionAmount_) {
        lastTargetRatio_ = targetRatio;
        lastCorrectionAmount_ = correctionAmount_;
        cachedTargetCents_ = correctionAmount_ * 1200.0f * std::log2(targetRatio);
    }
    const auto targetCents = cachedTargetCents_;

    if (std::abs(targetCents - currentCents_) < 1.0e-4f) {
        transitionActive_ = false;
        if (currentCents_ != targetCents) {
            currentCents_ = targetCents;
            currentRatio_ = std::exp2(currentCents_ / 1200.0f);
        }
        return currentRatio_;
    }

    auto alpha = transitionActive_ ? transitionAlpha_ : alphaPerSample_;
    if (alpha >= 1.0f) {
        currentCents_ = targetCents;
    } else {
        if (numSamples > 1)
            alpha = 1.0f - std::pow(1.0f - alpha, static_cast<float>(numSamples));
        currentCents_ += alpha * (targetCents - currentCents_);
    }

    if (transitionActive_ && std::abs(targetCents - currentCents_) < kConvergedCents)
        transitionActive_ = false;

    currentRatio_ = std::exp2(currentCents_ / 1200.0f);
    return currentRatio_;
}

} // namespace simplelivetune::dsp
