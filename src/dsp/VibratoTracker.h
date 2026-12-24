#pragma once

namespace simplelivetune::dsp {

// Models the detected pitch (in cents) as a slow centre plus one oscillation
// whose rate, depth and phase are tracked. Pitch detection lags the audio, so
// correcting vibrato from the raw reading lands late and can exaggerate it;
// the tracked oscillation can instead be extrapolated to the present.
class VibratoTracker {
public:
    void prepare(double updateRateHz);
    void reset();
    // Feed one pitch reading; call at the rate given to prepare().
    void update(float cents);
    // Coast one step without a reading, so the phase is still right after a
    // detection dropout.
    void advance();

    // 0 = no regular vibrato present, 1 = fully locked on.
    [[nodiscard]] float confidence() const { return confidence_; }
    [[nodiscard]] float centreCents() const { return centreCents_; }
    // Smoothed peak deviation from the centre.
    [[nodiscard]] float depthCents() const;
    // Vibrato offset from the centre at the latest reading.
    [[nodiscard]] float offsetCents() const { return inPhase_; }
    // Vibrato offset extrapolated secondsAhead past the latest reading.
    [[nodiscard]] float predictOffsetCents(float secondsAhead) const;
    [[nodiscard]] float angularRate() const { return angularRate_; } // rad/s

private:
    void seed(float cents);

    float dt_ = 1.0f / 750.0f;
    float centreGain_ = 0.0f;
    float statsGain_ = 0.0f;
    bool active_ = false;
    float centreCents_ = 0.0f;
    float inPhase_ = 0.0f;
    float quadrature_ = 0.0f;
    float angularRate_ = 0.0f;
    float meanSquareDepth_ = 0.0f;
    float meanSquareError_ = 0.0f;
    float confidence_ = 0.0f;
    bool established_ = false; // has been trusted since the last seed
    int missedPredictions_ = 0;
};

} // namespace simplelivetune::dsp
