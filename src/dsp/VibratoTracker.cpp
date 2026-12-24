#include "dsp/VibratoTracker.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace simplelivetune::dsp {

namespace {
constexpr auto kTwoPi = 2.0f * std::numbers::pi_v<float>;
constexpr auto kInitialRate = 5.7f * kTwoPi;
constexpr auto kMinRate = 4.0f * kTwoPi;
constexpr auto kMaxRate = 8.0f * kTwoPi;
constexpr auto kRateFadeWidth = 2.0f; // rad/s above kMinRate until fully trusted
constexpr auto kCentreCutoffHz = 1.5f;
constexpr auto kStatsSeconds = 0.05f;
constexpr auto kDamping = 0.5f; // width of the band around the tracked rate
constexpr auto kRateAdaptation = 4.0f;
constexpr auto kReseedJumpCents = 120.0f; // larger steps are notes, not vibrato
// A model that misses by this much (or this share of the depth) on consecutive
// readings does not describe the singer. Once established, it is discarded, as
// after a note change; before that it is only distrusted and keeps learning.
constexpr auto kMissCents = 20.0f;
constexpr auto kMissDepthRatio = 0.6f;
constexpr auto kMaxMisses = 3;
constexpr auto kEstablishedConfidence = 0.9f;
constexpr auto kMinDepthCents = 6.0f; // confidence ramps up from here to twice this
// Prediction error relative to vibrato depth: trusted below the first bound,
// ignored above the second.
constexpr auto kTrustedErrorRatio = 0.5f;
constexpr auto kRejectedErrorRatio = 1.0f;
constexpr auto kUnknownError = 1000.0f;
}

void VibratoTracker::prepare(double updateRateHz)
{
    dt_ = static_cast<float>(1.0 / std::max(1.0, updateRateHz));
    centreGain_ = 1.0f - std::exp(-kTwoPi * kCentreCutoffHz * dt_);
    statsGain_ = std::min(1.0f, dt_ / kStatsSeconds);
    reset();
}

void VibratoTracker::reset()
{
    seed(0.0f);
    active_ = false;
    angularRate_ = kInitialRate;
}

void VibratoTracker::seed(float cents)
{
    active_ = true;
    centreCents_ = cents;
    inPhase_ = 0.0f;
    quadrature_ = 0.0f;
    meanSquareDepth_ = 0.0f;
    meanSquareError_ = kUnknownError;
    confidence_ = 0.0f;
    established_ = false;
    missedPredictions_ = 0;
}

void VibratoTracker::advance()
{
    const auto c = std::cos(angularRate_ * dt_);
    const auto s = std::sin(angularRate_ * dt_);
    const auto rotated = inPhase_ * c - quadrature_ * s;
    quadrature_ = inPhase_ * s + quadrature_ * c;
    inPhase_ = rotated;
}

void VibratoTracker::update(float cents)
{
    if (!std::isfinite(cents))
        return;
    if (!active_ || std::abs(cents - centreCents_ - inPhase_) > kReseedJumpCents) {
        seed(cents);
        return;
    }

    // Predict one step ahead, then correct by the prediction error.
    advance();

    const auto error = cents - centreCents_ - inPhase_;
    const auto missed = std::abs(error) > std::max(kMissCents, kMissDepthRatio * depthCents());
    missedPredictions_ = missed ? std::min(missedPredictions_ + 1, kMaxMisses) : 0;
    const auto mismatched = missedPredictions_ >= kMaxMisses;
    if (mismatched && established_) {
        seed(cents);
        return;
    }

    centreCents_ += centreGain_ * error;
    inPhase_ += 2.0f * kDamping * angularRate_ * dt_ * error;

    const auto depthSquared = inPhase_ * inPhase_ + quadrature_ * quadrature_;
    angularRate_ = std::clamp(
        angularRate_ - kRateAdaptation * angularRate_ * dt_ * error * quadrature_ / (depthSquared + 25.0f),
        kMinRate, kMaxRate);

    // Only trust the model while it predicts the singer well. The error memory
    // is bounded so one onset does not block recognition for long.
    meanSquareDepth_ += statsGain_ * (depthSquared - meanSquareDepth_);
    meanSquareError_ = std::min(meanSquareError_, 4.0f * meanSquareDepth_ + 400.0f);
    meanSquareError_ += statsGain_ * (error * error - meanSquareError_);

    const auto errorRatio = std::sqrt(2.0f * meanSquareError_ / (meanSquareDepth_ + 1.0e-3f));
    const auto regularity = std::clamp(
        (kRejectedErrorRatio - errorRatio) / (kRejectedErrorRatio - kTrustedErrorRatio), 0.0f, 1.0f);
    const auto depth = std::clamp(depthCents() / kMinDepthCents - 1.0f, 0.0f, 1.0f);
    // Pinned at the lower limit means the movement is slower than vibrato.
    const auto inRange = std::clamp((angularRate_ - kMinRate) / kRateFadeWidth, 0.0f, 1.0f);
    confidence_ = mismatched ? 0.0f : regularity * depth * inRange;
    established_ = established_ || confidence_ >= kEstablishedConfidence;
}

float VibratoTracker::depthCents() const
{
    return std::sqrt(meanSquareDepth_);
}

float VibratoTracker::predictOffsetCents(float secondsAhead) const
{
    const auto angle = angularRate_ * secondsAhead;
    return inPhase_ * std::cos(angle) - quadrature_ * std::sin(angle);
}

} // namespace simplelivetune::dsp
