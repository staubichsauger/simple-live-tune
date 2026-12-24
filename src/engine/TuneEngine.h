#pragma once

#include "dsp/Downsampler.h"
#include "dsp/PitchDetector.h"
#include "dsp/PitchShifter.h"
#include "dsp/RatioSmoother.h"
#include "dsp/RecentRange.h"
#include "dsp/RingBuffer.h"
#include "dsp/ScaleMapper.h"
#include "dsp/VibratoTracker.h"

#include <array>
#include <vector>

namespace simplelivetune::engine {

struct TuneParameters {
    int key = 0;
    dsp::ScaleType scale = dsp::ScaleType::Chromatic;
    float retuneTimeMs = 20.0f;
    float noteTransitionMs = 60.0f;
    float correctionAmount = 1.0f;
    float vibratoAmount = 0.0f; // 0 = flatten, 1 = keep the input's fast pitch modulation
    // Dead zone around the target note: input is only pulled to within
    // +/- toleranceCents of the note centre; input already inside the zone
    // is left untouched.
    float toleranceCents = 0.0f;
    float confidenceThreshold = 0.95f;
    float gateDb = -45.0f; // input staying below this RMS level is not corrected
    bool bypass = false;
};

class TuneEngine {
public:
    void prepare(double sampleRate, int maxBlockSize);
    void reset();
    void setParameters(const TuneParameters& parameters);
    void process(const float* input, float* output, int numSamples);

    [[nodiscard]] float lastDetectedPitchHz() const { return lastPitchHz_; }
    [[nodiscard]] float currentRatio() const { return smoother_.currentRatio() * vibratoSmoother_.currentRatio(); }
    // Target note of the most recent correction, or -1 while unvoiced.
    [[nodiscard]] int lastTargetMidiNote() const { return lastPitchHz_ > 0.0f ? previousMappedNote_ : -1; }

private:
    void runControlHop();
    [[nodiscard]] float vibratoTrust() const;
    void updateCorrection(float steadyCents, float noteCents);
    void rememberSettledCorrection(float steadyCents);
    void releaseCorrection();
    [[nodiscard]] bool inputFellSilent() const;

    double sampleRate_ = 48000.0;
    double analysisSampleRate_ = 12000.0;
    int hopSize_ = 64;
    int hopCounter_ = 0;
    int analysisSamplesSinceDetection_ = 0;
    int detectorWindow_ = 512;
    float detectionLagSeconds_ = 0.0f;
    TuneParameters parameters_;
    dsp::RingBuffer analysisRing_;
    std::vector<float> analysisWindow_;
    dsp::Downsampler downsampler_;
    dsp::PitchDetector detector_;
    dsp::ScaleMapper mapper_;
    dsp::VibratoTracker vibrato_;
    dsp::RecentRange pitchRange_;
    dsp::RatioSmoother smoother_;
    dsp::RatioSmoother vibratoSmoother_;
    dsp::PitchShifter shifter_;
    float targetRatio_ = 1.0f;
    float vibratoTargetRatio_ = 1.0f;
    float lastPitchHz_ = 0.0f;
    bool correctionActive_ = false;
    float vibratoTrust_ = 0.0f;
    bool vibratoLockedOn_ = false;
    // Last correction made while the pitch was not moving fast; this is what
    // bridges detection dropouts.
    static constexpr int kSettledReadings = 8;
    std::array<float, kSettledReadings> recentSteadyCents_ {};
    int recentReadings_ = 0;
    float settledRatio_ = 1.0f;
    float gateRms_ = 0.0f; // set from parameters_ in prepare()
    // Vibrato preservation: slow tracker of the input pitch (in cents); the
    // fast remainder is the vibrato that vibratoAmount adds back.
    bool vibratoTrackerActive_ = false;
    float slowInputCents_ = 0.0f;
    float vibratoAlpha_ = 0.0125f;
    int previousMappedNote_ = -1;
    int noteAgeHops_ = 0; // counts up to recentNoteHops_
    int recentNoteHops_ = 188;
    int unvoicedHops_ = 0;
    int unvoicedHoldHops_ = 30;
    int correctionHoldHops_ = 34;
    float bypassMix_ = 0.0f;
    float bypassStep_ = 0.0025f;
    bool parametersInitialized_ = false;
    bool prepared_ = false;
};

} // namespace simplelivetune::engine
