#include "engine/TuneEngine.h"

#include <algorithm>
#include <cmath>
#include <numbers>

namespace simplelivetune::engine {

namespace {
constexpr auto kVibratoTrackerCutoffHz = 1.5;
constexpr auto kUnvoicedHoldSeconds = 0.040;
constexpr auto kCorrectionHoldSeconds = 0.045;
constexpr auto kBypassFadeSeconds = 0.008;
// Retune time at which half of a tracked vibrato is still flattened; slower
// settings progressively leave it to the singer.
constexpr auto kVibratoHalfFlattenMs = 40.0f;
// Vibrato correction has its own short smoothing: it must track the oscillation
// and vanish as soon as the vibrato does, unlike the retune glide.
constexpr auto kVibratoSmoothingMs = 3.0f;
// Pitch change over kSettledReadings (~11 ms) that still counts as settled.
constexpr auto kSettledChangeCents = 15.0f;
// Input below the gate for this long is a pause, not a detection dropout.
constexpr auto kSilenceSeconds = 0.008;
// One period of the slowest tracked oscillation.
constexpr auto kTrillWindowSeconds = 0.250;
// An oscillation this square and deep rests on its notes, unlike vibrato.
constexpr auto kSmoothShape = 0.57f; // a sine measures 0.44-0.56 in the window
constexpr auto kSteppedShape = 0.64f;
constexpr auto kSteppedMinDepthCents = 30.0f;
constexpr auto kSteppedFullDepthCents = 40.0f;
// Vibrato trust at which its centre is known, and at which it is lost again.
constexpr auto kLockedOnTrust = 0.9f;
constexpr auto kLockLostTrust = 0.5f;
constexpr auto kMaxCentreErrorCents = 10.0f; // of the tracker when it locks on
constexpr auto kAnalysisFilterLagSeconds = 0.0005;
}

void TuneEngine::prepare(double sampleRate, int /*maxBlockSize*/)
{
    if (!std::isfinite(sampleRate) || sampleRate <= 0.0)
        sampleRate = 48000.0;
    sampleRate_ = sampleRate;
    downsampler_.prepare(sampleRate_, 12000.0);
    analysisSampleRate_ = downsampler_.outputSampleRate();
    hopSize_ = std::max(16, 16 * downsampler_.factor());
    detectorWindow_ = static_cast<int>(std::clamp(analysisSampleRate_ * 0.04, 384.0, 4096.0));
    // Ring and window are in analysis-rate samples; sized in prepare so the
    // audio thread never allocates.
    analysisRing_.resize(static_cast<std::size_t>(detectorWindow_ * 2));
    analysisWindow_.assign(static_cast<std::size_t>(detectorWindow_), 0.0f);
    detector_.prepare(analysisSampleRate_, 70.0f, 1000.0f, detectorWindow_);
    smoother_.prepare(sampleRate_);
    vibratoSmoother_.prepare(sampleRate_);
    vibratoSmoother_.setRetuneTimeMs(kVibratoSmoothingMs);
    shifter_.prepare(sampleRate_);
    const auto hopRate = sampleRate_ / static_cast<double>(hopSize_);
    vibratoAlpha_ = static_cast<float>(1.0 - std::exp(-2.0 * std::numbers::pi * kVibratoTrackerCutoffHz / hopRate));
    vibrato_.prepare(hopRate);
    pitchRange_.prepare(hopRate, kTrillWindowSeconds);
    recentNoteHops_ = std::max(1, static_cast<int>(std::lround(kTrillWindowSeconds * hopRate)));
    // A detected pitch describes the middle of its trailing window.
    detectionLagSeconds_ = static_cast<float>(
        0.5 * static_cast<double>(detectorWindow_) / analysisSampleRate_ + kAnalysisFilterLagSeconds);
    unvoicedHoldHops_ = std::max(1, static_cast<int>(std::lround(kUnvoicedHoldSeconds * hopRate)));
    correctionHoldHops_ = std::max(1, static_cast<int>(std::lround(kCorrectionHoldSeconds * hopRate)));
    bypassStep_ = 1.0f / std::max(1.0f, static_cast<float>(sampleRate_ * kBypassFadeSeconds));
    const auto hadParameters = parametersInitialized_;
    parametersInitialized_ = false;
    prepared_ = true;
    reset();
    setParameters(parameters_);
    // The caller's first parameters still apply at once, without a bypass fade.
    parametersInitialized_ = hadParameters;
}

void TuneEngine::reset()
{
    analysisRing_.clear();
    downsampler_.reset();
    mapper_.reset();
    detector_.reset();
    pitchRange_.reset();
    vibrato_.reset();
    smoother_.reset();
    vibratoSmoother_.reset();
    shifter_.reset();
    hopCounter_ = 0;
    analysisSamplesSinceDetection_ = 0;
    lastPitchHz_ = 0.0f;
    releaseCorrection();
    recentReadings_ = 0;
    slowInputCents_ = 0.0f;
    previousMappedNote_ = -1;
    noteAgeHops_ = 0;
    unvoicedHops_ = 0;
    bypassMix_ = parameters_.bypass ? 1.0f : 0.0f;
}

void TuneEngine::setParameters(const TuneParameters& parameters)
{
    auto clean = parameters;
    clean.retuneTimeMs = std::isfinite(clean.retuneTimeMs) ? std::max(0.0f, clean.retuneTimeMs) : 20.0f;
    clean.noteTransitionMs = std::isfinite(clean.noteTransitionMs) ? std::max(0.0f, clean.noteTransitionMs) : 60.0f;
    clean.correctionAmount = std::isfinite(clean.correctionAmount) ? std::clamp(clean.correctionAmount, 0.0f, 1.0f) : 1.0f;
    clean.vibratoAmount = std::isfinite(clean.vibratoAmount) ? std::clamp(clean.vibratoAmount, 0.0f, 1.0f) : 0.0f;
    clean.toleranceCents = std::isfinite(clean.toleranceCents) ? std::max(0.0f, clean.toleranceCents) : 0.0f;
    clean.confidenceThreshold = std::isfinite(clean.confidenceThreshold) ? std::clamp(clean.confidenceThreshold, 0.0f, 1.0f) : 0.95f;
    clean.gateDb = std::isfinite(clean.gateDb) ? std::clamp(clean.gateDb, -120.0f, 0.0f) : -45.0f;

    const auto force = !parametersInitialized_;
    if (force || clean.key != parameters_.key)
        mapper_.setKey(clean.key);
    if (force || clean.scale != parameters_.scale)
        mapper_.setScale(clean.scale);
    if (force || clean.confidenceThreshold != parameters_.confidenceThreshold)
        detector_.setConfidenceThreshold(clean.confidenceThreshold);
    if (force || clean.gateDb != parameters_.gateDb) {
        gateRms_ = std::pow(10.0f, clean.gateDb / 20.0f);
        detector_.setMinimumRmsLevel(gateRms_);
    }
    if (force || clean.retuneTimeMs != parameters_.retuneTimeMs)
        smoother_.setRetuneTimeMs(clean.retuneTimeMs);
    if (force || clean.noteTransitionMs != parameters_.noteTransitionMs)
        smoother_.setNoteTransitionTimeMs(clean.noteTransitionMs);
    if (force || clean.correctionAmount != parameters_.correctionAmount) {
        smoother_.setCorrectionAmount(clean.correctionAmount);
        vibratoSmoother_.setCorrectionAmount(clean.correctionAmount);
    }
    if (force)
        bypassMix_ = clean.bypass ? 1.0f : 0.0f;
    parameters_ = clean;
    parametersInitialized_ = true;
}

float TuneEngine::vibratoTrust() const
{
    // A trill oscillates too, but treating it as vibrato would flatten it to a
    // pitch between its two notes. Judge that from the notes actually reached:
    // the tracker's own estimate is unreliable while it is locking on.
    if (pitchRange_.empty())
        return 0.0f;
    const auto centreCents = pitchRange_.middle();
    // The detector averages over its window, which makes fast movement read
    // shallower than it is. (The cap only matters below ~6 kHz sample rate.)
    const auto halfWindowPhase = std::min(0.5f * std::numbers::pi_v<float>, 0.5f * vibrato_.angularRate()
        * static_cast<float>(static_cast<double>(detectorWindow_) / analysisSampleRate_));
    const auto depthCents = 0.5f * (pitchRange_.high() - pitchRange_.low())
        * halfWindowPhase / std::sin(halfWindowPhase);
    const auto matchesNotes = mapper_.trillLikelihood(69.0f + centreCents / 100.0f, depthCents / 100.0f);
    // Sung notes need not match the scale to be notes: a trill whose notes are
    // off in opposite directions shows only in its stepped shape.
    const auto stepped = std::clamp((pitchRange_.squareness() - kSmoothShape) / (kSteppedShape - kSmoothShape), 0.0f, 1.0f)
        * std::clamp((depthCents - kSteppedMinDepthCents) / (kSteppedFullDepthCents - kSteppedMinDepthCents), 0.0f, 1.0f);
    return vibrato_.confidence() * (1.0f - matchesNotes) * (1.0f - stepped);
}

void TuneEngine::updateCorrection(float steadyCents, float noteCents)
{
    // Vibrato as it will be once its correction takes effect, reduced for slow
    // retune settings.
    const auto slowness = parameters_.retuneTimeMs / kVibratoHalfFlattenMs;
    const auto predictedVibrato = vibratoTrust_ / (1.0f + slowness * slowness)
        * vibrato_.predictOffsetCents(detectionLagSeconds_ + kVibratoSmoothingMs * 0.001f);

    const auto correctionFor = [this, noteCents](float pitchCents) {
        // Only pull the pitch to the edge of the tolerance zone; leave it
        // untouched if it is already within +/- toleranceCents of the note.
        // Preserved vibrato is excluded first so it is not counted twice.
        const auto preservedVibrato = parameters_.vibratoAmount * (pitchCents - slowInputCents_);
        const auto allowedDeviation = std::clamp(pitchCents - preservedVibrato - noteCents,
            -parameters_.toleranceCents, parameters_.toleranceCents);
        const auto targetOutputCents = noteCents + allowedDeviation + preservedVibrato;
        return std::clamp(targetOutputCents - pitchCents, -1200.0f, 1200.0f);
    };
    const auto steadyCorrection = correctionFor(steadyCents);
    const auto fullCorrection = correctionFor(steadyCents + predictedVibrato);
    targetRatio_ = std::exp2(steadyCorrection / 1200.0f);
    vibratoTargetRatio_ = std::exp2((fullCorrection - steadyCorrection) / 1200.0f);
    correctionActive_ = true;
}

void TuneEngine::releaseCorrection()
{
    targetRatio_ = 1.0f;
    vibratoTargetRatio_ = 1.0f;
    correctionActive_ = false;
    vibratoTrust_ = 0.0f;
    vibratoLockedOn_ = false;
    vibratoTrackerActive_ = false;
}

bool TuneEngine::inputFellSilent() const
{
    const auto count = std::min(analysisWindow_.size(),
        static_cast<std::size_t>(std::max(1.0, analysisSampleRate_ * kSilenceSeconds)));
    auto energy = 0.0f;
    for (auto i = analysisWindow_.size() - count; i < analysisWindow_.size(); ++i)
        energy += analysisWindow_[i] * analysisWindow_[i];
    return energy < gateRms_ * gateRms_ * static_cast<float>(count);
}

void TuneEngine::rememberSettledCorrection(float steadyCents)
{
    // Just before detection is lost, readings often slide towards a new note.
    auto& oldest = recentSteadyCents_[static_cast<std::size_t>(recentReadings_ % kSettledReadings)];
    if (recentReadings_ < kSettledReadings || std::abs(steadyCents - oldest) < kSettledChangeCents)
        settledRatio_ = targetRatio_;
    oldest = steadyCents;
    // Keep the counter bounded without changing its phase.
    if (++recentReadings_ >= 2 * kSettledReadings)
        recentReadings_ -= kSettledReadings;
}

void TuneEngine::runControlHop()
{
    if (!analysisRing_.filled(static_cast<std::size_t>(detectorWindow_))) {
        targetRatio_ = 1.0f;
        return;
    }

    analysisRing_.copyLatest(analysisWindow_.data(), analysisWindow_.size());
    const auto pitch = detector_.detectIncremental(
        analysisWindow_.data(),
        static_cast<int>(analysisWindow_.size()),
        analysisSamplesSinceDetection_);
    analysisSamplesSinceDetection_ = 0;
    if (pitch.voiced) {
        lastPitchHz_ = pitch.f0Hz;
        unvoicedHops_ = 0;
        shifter_.setPitchPeriodSamples(static_cast<float>(sampleRate_ / pitch.f0Hz));

        const auto inputCents = 1200.0f * std::log2(pitch.f0Hz / 440.0f);
        vibrato_.update(inputCents);
        pitchRange_.add(inputCents);
        // Split off tracked vibrato so it neither flips the target note nor
        // gets corrected late. With no regular vibrato, steadyCents is simply
        // the detected pitch.
        vibratoTrust_ = vibratoTrust();
        const auto steadyCents = inputCents - vibratoTrust_ * vibrato_.offsetCents();
        if (noteAgeHops_ < recentNoteHops_)
            ++noteAgeHops_;
        if (vibratoTrust_ < kLockLostTrust) {
            vibratoLockedOn_ = false;
        } else if (!vibratoLockedOn_ && vibratoTrust_ >= kLockedOnTrust) {
            vibratoLockedOn_ = true;
            // Until now each swing could change the note. If one just did,
            // choose again by the centre rather than keep a chance result. The
            // middle of the range is more exact than the new tracker centre,
            // but wrong if the range includes a slide into the note.
            if (noteAgeHops_ < recentNoteHops_)
                mapper_.chooseNearest(std::clamp(pitchRange_.middle(),
                    steadyCents - kMaxCentreErrorCents, steadyCents + kMaxCentreErrorCents));
        }
        const auto mappedHz = mapper_.mapFrequency(440.0f * std::exp2(steadyCents / 1200.0f));
        if (mappedHz > 0.0f) {
            const auto mappedNote = mapper_.lastMappedMidiNote();
            if (mappedNote != previousMappedNote_) {
                smoother_.beginNoteTransition();
                // Re-seed the slow vibrato tracker on note changes so legato
                // interval glides do not overshoot the new target note.
                slowInputCents_ = steadyCents;
                vibratoTrackerActive_ = true;
                previousMappedNote_ = mappedNote;
                noteAgeHops_ = 0;
            } else if (!vibratoTrackerActive_) {
                slowInputCents_ = steadyCents;
                vibratoTrackerActive_ = true;
            }
            slowInputCents_ += vibratoAlpha_ * (steadyCents - slowInputCents_);

            updateCorrection(steadyCents, 1200.0f * std::log2(mappedHz / 440.0f));
            rememberSettledCorrection(steadyCents);
        } else {
            releaseCorrection();
        }
    } else {
        if (unvoicedHops_ < std::max(unvoicedHoldHops_, correctionHoldHops_))
            ++unvoicedHops_;
        // Hold the last pitch briefly (display continuity across consonants),
        // then report silence so UIs can show gaps.
        if (unvoicedHops_ >= unvoicedHoldHops_)
            lastPitchHz_ = 0.0f;
        // Hold the last settled correction through short detection dropouts;
        // releasing it and re-engaging a few ms later is audible as pitch
        // wobble. Vibrato is not extended into the gap, which may be the start
        // of another note, but keeps its phase in case it continues. A pause
        // releases the correction at once: what follows is a new note.
        vibrato_.advance();
        pitchRange_.skip();
        recentReadings_ = 0;
        if (correctionActive_ && unvoicedHops_ < correctionHoldHops_ && !inputFellSilent()) {
            targetRatio_ = settledRatio_;
            vibratoTargetRatio_ = 1.0f;
        } else {
            releaseCorrection();
            vibrato_.reset();
        }
    }
}

void TuneEngine::process(const float* input, float* output, int numSamples)
{
    if (input == nullptr || output == nullptr || numSamples <= 0)
        return;

    if (!prepared_) {
        for (int i = 0; i < numSamples; ++i)
            output[i] = std::isfinite(input[i]) ? input[i] : 0.0f;
        return;
    }

    const auto bypassTarget = parameters_.bypass ? 1.0f : 0.0f;
    for (int i = 0; i < numSamples; ++i) {
        const auto sample = std::isfinite(input[i]) ? input[i] : 0.0f;
        float analysisSample = 0.0f;
        if (downsampler_.processSample(sample, analysisSample)) {
            analysisRing_.push(analysisSample);
            ++analysisSamplesSinceDetection_;
        }
        if (hopCounter_ == 0)
            runControlHop();
        if (++hopCounter_ >= hopSize_)
            hopCounter_ = 0;

        const auto ratio = smoother_.process(parameters_.bypass ? 1.0f : targetRatio_, 1)
            * vibratoSmoother_.process(parameters_.bypass ? 1.0f : vibratoTargetRatio_, 1);
        shifter_.setRatio(ratio);
        // Always feed the shifter so its buffer stays warm across bypass
        // toggles; crossfade dry/wet smoothly to avoid clicks.
        const auto shifted = shifter_.processSample(sample);
        if (bypassMix_ < bypassTarget)
            bypassMix_ = std::min(bypassTarget, bypassMix_ + bypassStep_);
        else if (bypassMix_ > bypassTarget)
            bypassMix_ = std::max(bypassTarget, bypassMix_ - bypassStep_);
        output[i] = shifted + bypassMix_ * (sample - shifted);
    }
}

} // namespace simplelivetune::engine
