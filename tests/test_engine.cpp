#include "engine/TuneEngine.h"
#include "test_common.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <numbers>
#include <vector>

namespace {
constexpr auto sampleRate = 48000.0;

std::vector<float> makeSine(float frequency, double seconds, float amplitude)
{
    std::vector<float> signal(static_cast<std::size_t>(sampleRate * seconds));
    for (std::size_t i = 0; i < signal.size(); ++i)
        signal[i] = amplitude * static_cast<float>(std::sin(2.0 * std::numbers::pi * frequency * static_cast<double>(i) / sampleRate));
    return signal;
}

void testCorrectionAndClicks()
{
    constexpr auto detunedA = 430.0f;
    const auto input = makeSine(detunedA, 1.2, 0.4f);
    std::vector<float> output(input.size());

    simplelivetune::engine::TuneEngine engine;
    engine.prepare(sampleRate, 64);
    simplelivetune::engine::TuneParameters params;
    params.retuneTimeMs = 0.0f;
    params.scale = simplelivetune::dsp::ScaleType::Chromatic;
    engine.setParameters(params);

    for (std::size_t pos = 0; pos < input.size(); pos += 37) {
        const auto count = static_cast<int>(std::min<std::size_t>(37, input.size() - pos));
        engine.process(input.data() + pos, output.data() + pos, count);
    }

    FT_EXPECT_TRUE(engine.lastDetectedPitchHz() > 420.0f);

    simplelivetune::dsp::PitchDetector detector;
    detector.prepare(sampleRate);
    const auto offset = static_cast<int>(sampleRate * 0.6);
    const auto result = detector.detect(output.data() + offset, static_cast<int>(sampleRate * 0.08));
    FT_EXPECT_TRUE(result.voiced);
    FT_EXPECT_NEAR(centsBetween(result.f0Hz, 440.0f), 0.0f, 45.0f);

    // No clicks, including when correction first engages: sample-to-sample
    // delta bounded by ~3x the analytic slope of the corrected sine.
    const auto maxSlope = 0.4f * 2.0f * static_cast<float>(std::numbers::pi) * 440.0f / static_cast<float>(sampleRate);
    auto maxDiff = 0.0f;
    for (std::size_t i = static_cast<std::size_t>(sampleRate * 0.02); i < output.size(); ++i)
        maxDiff = std::max(maxDiff, std::abs(output[i] - output[i - 1]));
    FT_EXPECT_TRUE(maxDiff <= 3.0f * maxSlope);
}

void testZeroLatencyOnUnvoiced()
{
    // White noise stays unvoiced, so the ratio stays 1 and the engine must be
    // an exact 2-sample delay (interpolator lookahead only) - no buffering.
    std::uint32_t state = 123456789u;
    std::vector<float> input(static_cast<std::size_t>(sampleRate * 0.5));
    for (auto& sample : input) {
        state = state * 1664525u + 1013904223u;
        sample = (static_cast<float>(state >> 8) / 8388608.0f - 1.0f) * 0.3f;
    }

    std::vector<float> output(input.size());
    simplelivetune::engine::TuneEngine engine;
    engine.prepare(sampleRate, 64);
    engine.setParameters({});
    engine.process(input.data(), output.data(), static_cast<int>(input.size()));

    const auto lag = static_cast<std::size_t>(simplelivetune::dsp::PitchShifter::kMinDelaySamples);
    for (std::size_t i = lag + 1; i < input.size(); ++i)
        FT_EXPECT_NEAR(output[i], input[i - lag], 1.0e-5f);
}

// Sings 430 Hz with +/-40 cent 6 Hz vibrato. With vibrato preservation off
// the output pitch should wobble much less than with it fully on.
float measureOutputPitchSpread(float vibratoAmount, double vibratoHz = 6.0, float retuneTimeMs = 0.0f,
    float toleranceCents = 0.0f)
{
    constexpr auto carrierHz = 430.0;
    constexpr auto vibratoDepthCents = 40.0;

    std::vector<float> input(static_cast<std::size_t>(sampleRate * 1.4));
    double phase = 0.0;
    for (std::size_t i = 0; i < input.size(); ++i) {
        const auto t = static_cast<double>(i) / sampleRate;
        const auto hz = carrierHz * std::exp2((vibratoDepthCents / 1200.0) * std::sin(2.0 * std::numbers::pi * vibratoHz * t));
        phase += 2.0 * std::numbers::pi * hz / sampleRate;
        input[i] = 0.4f * static_cast<float>(std::sin(phase));
    }

    std::vector<float> output(input.size());
    simplelivetune::engine::TuneEngine engine;
    engine.prepare(sampleRate, 64);
    simplelivetune::engine::TuneParameters params;
    params.retuneTimeMs = retuneTimeMs;
    params.vibratoAmount = vibratoAmount;
    params.toleranceCents = toleranceCents;
    engine.setParameters(params);
    engine.process(input.data(), output.data(), static_cast<int>(input.size()));

    simplelivetune::dsp::PitchDetector detector;
    detector.prepare(sampleRate);
    auto minCents = 1.0e9f;
    auto maxCents = -1.0e9f;
    for (auto start = 0.4; start + 0.06 < 1.4; start += 0.05) {
        const auto offset = static_cast<int>(sampleRate * start);
        const auto result = detector.detect(output.data() + offset, static_cast<int>(sampleRate * 0.06));
        if (!result.voiced)
            continue;
        const auto c = centsBetween(result.f0Hz, 440.0f);
        minCents = std::min(minCents, c);
        maxCents = std::max(maxCents, c);
    }
    FT_EXPECT_TRUE(maxCents >= minCents); // at least one voiced window
    return maxCents - minCents;
}

void testVibratoPreservation()
{
    const auto spreadFlattened = measureOutputPitchSpread(0.0f);
    const auto spreadPreserved = measureOutputPitchSpread(1.0f);
    FT_EXPECT_TRUE(spreadPreserved > spreadFlattened + 10.0f);
}

// The correction acts on a pitch reading that is ~20 ms old. Applied naively at
// the default retune speed it leaves vibrato unchanged or makes it wider.
void testVibratoIsNotExaggerated()
{
    simplelivetune::engine::TuneParameters defaults;
    for (auto vibratoHz : { 5.0, 6.0, 7.0 }) {
        // Input spread is 80 cents peak to peak, slightly less as measured
        // through the 60 ms detection window.
        FT_EXPECT_TRUE(measureOutputPitchSpread(0.0f, vibratoHz, defaults.retuneTimeMs) < 35.0f);
        FT_EXPECT_TRUE(measureOutputPitchSpread(0.0f, vibratoHz, 100.0f) < 80.0f);
        FT_EXPECT_TRUE(measureOutputPitchSpread(1.0f, vibratoHz, defaults.retuneTimeMs) < 85.0f);
    }
}

// Preserved vibrato and the tolerance zone both leave movement alone; together
// they must not add it twice.
void testToleranceDoesNotDoublePreservedVibrato()
{
    for (auto vibratoAmount : { 0.5f, 1.0f })
        FT_EXPECT_TRUE(measureOutputPitchSpread(vibratoAmount, 6.0, 20.0f, 50.0f) < 85.0f);
}

// A few ms of noise interrupt detection during steady vibrato. Vibrato is not
// corrected while the pitch is unknown, but must be back in phase right after.
void testVibratoStaysInPhaseThroughDropout()
{
    constexpr auto vibratoHz = 7.0;
    constexpr auto depthCents = 40.0;
    std::vector<float> input(static_cast<std::size_t>(sampleRate * 1.4));
    double phase = 0.0;
    const auto vibratoCents = [&](double t) { return depthCents * std::sin(2.0 * std::numbers::pi * vibratoHz * t); };
    for (std::size_t i = 0; i < input.size(); ++i) {
        const auto hz = 440.0 * std::exp2(vibratoCents(static_cast<double>(i) / sampleRate) / 1200.0);
        phase += 2.0 * std::numbers::pi * hz / sampleRate;
        input[i] = 0.4f * static_cast<float>(std::sin(phase));
    }
    std::uint32_t state = 42u;
    const auto noiseStart = static_cast<std::size_t>(sampleRate * 1.0);
    for (std::size_t i = noiseStart; i < noiseStart + 320; ++i) {
        state = state * 1664525u + 1013904223u;
        input[i] = (static_cast<float>(state >> 8) / 8388608.0f - 1.0f) * 0.4f;
    }

    simplelivetune::engine::TuneEngine engine;
    engine.prepare(sampleRate, 64);
    simplelivetune::engine::TuneParameters params;
    params.retuneTimeMs = 0.0f;
    engine.setParameters(params);
    std::vector<float> output(input.size());
    auto maxResidualCents = 0.0;
    for (std::size_t pos = 0; pos + 64 <= input.size(); pos += 64) {
        engine.process(input.data() + pos, output.data() + pos, 64);
        const auto t = static_cast<double>(pos + 64) / sampleRate;
        if ((t > 0.90 && t < 1.0) || (t > 1.06 && t < 1.25)) {
            const auto correction = 1200.0 * std::log2(static_cast<double>(engine.currentRatio()));
            maxResidualCents = std::max(maxResidualCents, std::abs(vibratoCents(t) + correction));
        }
    }
    FT_EXPECT_TRUE(maxResidualCents < 20.0);
}

// Steady A4, optionally with vibrato, then a short gap and a steady in-tune new
// note. Returns the largest correction from 40 ms into the new note on.
double measureCorrectionAfterNoteChange(double newNoteCents, double vibratoDepthCents, double gapSeconds)
{
    constexpr auto changeSeconds = 1.0;
    std::vector<float> input(static_cast<std::size_t>(sampleRate * 1.4));
    double phase = 0.0;
    for (std::size_t i = 0; i < input.size(); ++i) {
        const auto t = static_cast<double>(i) / sampleRate;
        const auto cents = t < changeSeconds ? vibratoDepthCents * std::sin(2.0 * std::numbers::pi * 6.0 * t) : newNoteCents;
        phase += 2.0 * std::numbers::pi * 440.0 * std::exp2(cents / 1200.0) / sampleRate;
        const auto silent = t >= changeSeconds && t < changeSeconds + gapSeconds;
        input[i] = silent ? 0.0f : 0.4f * static_cast<float>(std::sin(phase));
    }
    simplelivetune::engine::TuneEngine engine;
    engine.prepare(sampleRate, 64);
    engine.setParameters({});
    std::vector<float> output(input.size());
    auto maxCorrection = 0.0;
    for (std::size_t pos = 0; pos + 64 <= input.size(); pos += 64) {
        engine.process(input.data() + pos, output.data() + pos, 64);
        if (static_cast<double>(pos + 64) / sampleRate > changeSeconds + gapSeconds + 0.04)
            maxCorrection = std::max(maxCorrection, std::abs(1200.0 * std::log2(static_cast<double>(engine.currentRatio()))));
    }
    return maxCorrection;
}

// Neither a reading taken mid-step nor the previous note's vibrato may bend the
// start of a new, in-tune note.
void testNoteChangeDoesNotInheritCorrection()
{
    FT_EXPECT_TRUE(measureCorrectionAfterNoteChange(200.0, 0.0, 0.0) < 10.0);
    for (auto newNoteCents : { -200.0, -100.0, 100.0, 200.0 })
        for (auto vibratoDepthCents : { 25.0, 40.0 })
            FT_EXPECT_TRUE(measureCorrectionAfterNoteChange(newNoteCents, vibratoDepthCents, 0.010) < 12.0);
}

// Sings pitchCents(t) (cents above A4) with [gapStart, gapEnd) replaced by noise
// or silence and returns the correction in cents at the requested times.
template <typename PitchFunction>
std::vector<double> correctionsAt(const std::vector<double>& times, PitchFunction pitchCents,
    double gapStart, double gapEnd, float noiseLevel, const simplelivetune::engine::TuneParameters& params = {})
{
    std::vector<float> input(static_cast<std::size_t>(sampleRate * (times.back() + 0.01)));
    std::uint32_t state = 42u;
    double phase = 0.0;
    for (std::size_t i = 0; i < input.size(); ++i) {
        const auto t = static_cast<double>(i) / sampleRate;
        phase += 2.0 * std::numbers::pi * 440.0 * std::exp2(pitchCents(t) / 1200.0) / sampleRate;
        state = state * 1664525u + 1013904223u;
        input[i] = t >= gapStart && t < gapEnd
            ? (static_cast<float>(state >> 8) / 8388608.0f - 1.0f) * noiseLevel
            : 0.4f * static_cast<float>(std::sin(phase));
    }
    simplelivetune::engine::TuneEngine engine;
    engine.prepare(sampleRate, 64);
    engine.setParameters(params);
    std::vector<double> corrections;
    float output = 0.0f;
    for (std::size_t i = 0; i < input.size() && corrections.size() < times.size(); ++i) {
        engine.process(&input[i], &output, 1);
        if (static_cast<double>(i) / sampleRate >= times[corrections.size()])
            corrections.push_back(1200.0 * std::log2(static_cast<double>(engine.currentRatio())));
    }
    FT_EXPECT_TRUE(corrections.size() == times.size());
    return corrections;
}

// The correction of an off-pitch note must not reach across a pause into the
// next, in-tune note.
void testPauseReleasesHeldCorrection()
{
    const auto corrections = correctionsAt({ 0.45, 0.57, 0.59, 0.61, 0.65 },
        [](double t) { return t < 0.52 ? -40.0 : 200.0; }, 0.50, 0.55, 0.0f);
    FT_EXPECT_NEAR(corrections[0], 40.0, 2.0); // first note is corrected
    for (std::size_t i = 1; i < corrections.size(); ++i)
        FT_EXPECT_TRUE(std::abs(corrections[i]) < 8.0);
}

// Dropout right after a glide, with vibrato preserved: the held correction must
// be one that was really applied, not a mix of the two notes' pitch data.
void testDropoutAfterGlideWithPreservedVibrato()
{
    simplelivetune::engine::TuneParameters params;
    params.vibratoAmount = 1.0f;
    const auto glide = [](double t) { return 200.0 * std::clamp((t - 0.50) / 0.08, 0.0, 1.0); };
    for (auto correction : correctionsAt({ 0.59, 0.61, 0.63, 0.65, 0.69 }, glide, 0.58, 0.59, 0.4f, params))
        FT_EXPECT_TRUE(std::abs(correction) < 30.0);
}

// Sings an oscillation between two pitches (cents above A4) and returns the
// smallest and largest interval left between two consecutive notes after
// correction, so that a single wrong note is not averaged away. Steepness 1 is
// a rounded movement, 10 is stepped.
struct IntervalRange {
    double smallest = 1.0e9;
    double largest = -1.0e9;
};
IntervalRange measureOscillationInterval(double lowerCents, double upperCents, double steepness,
    const simplelivetune::engine::TuneParameters& params = {}, double rateHz = 5.0)
{
    const auto inputCents = [&](double t) {
        const auto shape = std::tanh(steepness * std::sin(2.0 * std::numbers::pi * rateHz * t)) / std::tanh(steepness);
        return 0.5 * (lowerCents + upperCents) + 0.5 * (upperCents - lowerCents) * shape;
    };
    std::vector<float> input(static_cast<std::size_t>(sampleRate * 3.0));
    double phase = 0.0;
    for (std::size_t i = 0; i < input.size(); ++i) {
        phase += 2.0 * std::numbers::pi * 440.0 * std::exp2(inputCents(static_cast<double>(i) / sampleRate) / 1200.0) / sampleRate;
        input[i] = 0.4f * static_cast<float>(std::sin(phase));
    }

    simplelivetune::engine::TuneEngine engine;
    engine.prepare(sampleRate, 64);
    engine.setParameters(params);
    std::vector<float> output(input.size());
    // Average corrected pitch around the middle of each upper and lower note.
    struct Note { double sum = 0.0; int count = 0; };
    std::vector<Note> notes(static_cast<std::size_t>(2.0 * rateHz * 3.0) + 2);
    for (std::size_t pos = 0; pos + 64 <= input.size(); pos += 64) {
        engine.process(input.data() + pos, output.data() + pos, 64);
        const auto t = static_cast<double>(pos + 64) / sampleRate;
        const auto halfCycles = 2.0 * rateHz * t;
        const auto index = std::floor(halfCycles);
        if (std::abs(halfCycles - index - 0.5) >= 0.1)
            continue;
        auto& note = notes[static_cast<std::size_t>(index)];
        note.sum += inputCents(t) + 1200.0 * std::log2(static_cast<double>(engine.currentRatio()));
        ++note.count;
    }
    // Skip the first second and a possibly incomplete last note. Even indices
    // are upper notes.
    IntervalRange range;
    const auto first = static_cast<std::size_t>(std::ceil(2.0 * rateHz));
    const auto last = static_cast<std::size_t>(2.0 * rateHz * 2.9);
    for (auto n = first; n + 1 < last; ++n) {
        const auto step = notes[n].sum / notes[n].count - notes[n + 1].sum / notes[n + 1].count;
        const auto interval = n % 2 == 0 ? step : -step;
        range.smallest = std::min(range.smallest, interval);
        range.largest = std::max(range.largest, interval);
    }
    return range;
}

// A trill is an oscillation between two notes, not vibrato around the pitch
// halfway between them, so its interval must survive, also when sung off pitch.
void testTrillKeepsItsInterval()
{
    for (auto intervalCents : { 100.0, 200.0 })
        for (auto steepness : { 1.0, 10.0 })
            for (auto detuneCents : { -25.0, 0.0, 20.0, 25.0 })
                FT_EXPECT_TRUE(measureOscillationInterval(detuneCents, detuneCents + intervalCents, steepness).smallest
                    > 0.6 * intervalCents);

    // No note may be flattened at any speed, also while the tracker locks on.
    for (auto intervalCents : { 200.0, 300.0 })
        for (auto steepness : { 1.0, 10.0 })
            for (auto detuneCents : { -20.0, 0.0, 20.0 })
                for (auto rateHz : { 4.5, 5.5, 6.5, 7.5, 8.5 })
                    FT_EXPECT_TRUE(measureOscillationInterval(
                        detuneCents, detuneCents + intervalCents, steepness, {}, rateHz).smallest > 0.75 * intervalCents);

    // Stepped trills also survive when both notes are off towards each other.
    for (auto intervalCents : { 200.0, 300.0 })
        for (auto squeezeCents : { 15.0, 20.0 })
            for (auto rateHz : { 4.5, 5.0, 5.5, 6.0, 6.5 })
                FT_EXPECT_TRUE(measureOscillationInterval(
                    squeezeCents, intervalCents - squeezeCents, 10.0, {}, rateHz).smallest > 0.6 * intervalCents);
}

// Deep vibrato around a scale note with unequal neighbours (E: D below, F above)
// must be flattened the same way whichever side of the note its centre is on.
void testDeepVibratoIsContinuousAcrossScaleNotes()
{
    simplelivetune::engine::TuneParameters params;
    params.scale = simplelivetune::dsp::ScaleType::Major;
    for (auto noteCents : { 200.0, 700.0 }) // B4 and E5 in C major
        for (auto offsetCents : { -15.0, -0.4, 0.4, 15.0 }) {
            const auto interval = measureOscillationInterval(
                noteCents + offsetCents - 90.0, noteCents + offsetCents + 90.0, 1.0, params);
            FT_EXPECT_TRUE(interval.largest < 80.0);
            FT_EXPECT_TRUE(interval.smallest > -80.0);
        }
}

// Vibrato that starts by swinging past the midpoint to the next note must still
// settle on the note nearest to its centre, wherever in its cycle it starts.
void testVibratoNoteDoesNotDependOnStartingPhase()
{
    for (auto centreCents : { -45.0, 45.0 }) {
        for (int eighth = 0; eighth < 8; ++eighth) {
            std::vector<float> input(static_cast<std::size_t>(sampleRate * 2.0));
            double phase = 0.0;
            for (std::size_t i = 0; i < input.size(); ++i) {
                const auto t = static_cast<double>(i) / sampleRate;
                const auto cents = centreCents
                    + 25.0 * std::sin(2.0 * std::numbers::pi * (6.0 * t + static_cast<double>(eighth) / 8.0));
                phase += 2.0 * std::numbers::pi * 440.0 * std::exp2(cents / 1200.0) / sampleRate;
                input[i] = 0.4f * static_cast<float>(std::sin(phase));
            }
            simplelivetune::engine::TuneEngine engine;
            engine.prepare(sampleRate, 64);
            std::vector<float> output(input.size());
            for (std::size_t pos = 0; pos + 64 <= input.size(); pos += 64) {
                engine.process(input.data() + pos, output.data() + pos, 64);
                if (pos > static_cast<std::size_t>(sampleRate))
                    FT_EXPECT_TRUE(engine.lastTargetMidiNote() == 69);
            }
        }
    }
}

// An engine that never received parameters must behave like one that was given
// the defaults.
void testDefaultParametersApplyWithoutSetParameters()
{
    std::vector<float> input = makeSine(430.0f, 0.5, 0.4f);
    input.insert(input.end(), static_cast<std::size_t>(sampleRate * 0.05), 0.0f);
    const auto next = makeSine(440.0f, 0.3, 0.4f);
    input.insert(input.end(), next.begin(), next.end());

    std::vector<float> implicitOutput(input.size());
    std::vector<float> explicitOutput(input.size());
    simplelivetune::engine::TuneEngine implicitDefaults;
    implicitDefaults.prepare(sampleRate, 64);
    implicitDefaults.process(input.data(), implicitOutput.data(), static_cast<int>(input.size()));
    simplelivetune::engine::TuneEngine explicitDefaults;
    explicitDefaults.prepare(sampleRate, 64);
    explicitDefaults.setParameters({});
    explicitDefaults.process(input.data(), explicitOutput.data(), static_cast<int>(input.size()));
    FT_EXPECT_TRUE(implicitOutput == explicitOutput);

    // The first parameters apply at once: no fade into an initial bypass.
    simplelivetune::engine::TuneEngine bypassed;
    bypassed.prepare(sampleRate, 64);
    simplelivetune::engine::TuneParameters params;
    params.bypass = true;
    bypassed.setParameters(params);
    std::vector<float> bypassedOutput(input.size());
    bypassed.process(input.data(), bypassedOutput.data(), static_cast<int>(input.size()));
    for (std::size_t i = 0; i < input.size(); ++i)
        FT_EXPECT_NEAR(bypassedOutput[i], input[i], 1.0e-6f);
}

// 430 Hz is ~-40 cents from A4. With a 10-cent tolerance the output should
// land at the tolerance edge (-10 ct), and with a 50-cent tolerance the
// input is inside the zone and must pass through untouched.
float measureOutputCents(float toleranceCents)
{
    const auto input = makeSine(430.0f, 1.0, 0.4f);
    std::vector<float> output(input.size());

    simplelivetune::engine::TuneEngine engine;
    engine.prepare(sampleRate, 64);
    simplelivetune::engine::TuneParameters params;
    params.retuneTimeMs = 0.0f;
    params.toleranceCents = toleranceCents;
    engine.setParameters(params);
    engine.process(input.data(), output.data(), static_cast<int>(input.size()));

    simplelivetune::dsp::PitchDetector detector;
    detector.prepare(sampleRate);
    const auto offset = static_cast<int>(sampleRate * 0.6);
    const auto result = detector.detect(output.data() + offset, static_cast<int>(sampleRate * 0.08));
    FT_EXPECT_TRUE(result.voiced);
    return centsBetween(result.f0Hz, 440.0f);
}

void testTuneTolerance()
{
    FT_EXPECT_NEAR(measureOutputCents(0.0f), 0.0f, 6.0f);
    FT_EXPECT_NEAR(measureOutputCents(10.0f), -10.0f, 6.0f);
    FT_EXPECT_NEAR(measureOutputCents(50.0f), -40.0f, 6.0f);
}

void testBlockSizeIndependence()
{
    const auto input = makeSine(435.0f, 0.6, 0.4f);
    std::vector<float> outputA(input.size());
    std::vector<float> outputB(input.size());

    simplelivetune::engine::TuneEngine engineA;
    simplelivetune::engine::TuneEngine engineB;
    engineA.prepare(sampleRate, 512);
    engineB.prepare(sampleRate, 512);
    simplelivetune::engine::TuneParameters params;
    params.retuneTimeMs = 25.0f;
    engineA.setParameters(params);
    engineB.setParameters(params);

    for (std::size_t pos = 0; pos < input.size(); ++pos)
        engineA.process(input.data() + pos, outputA.data() + pos, 1);

    for (std::size_t pos = 0; pos < input.size(); pos += 512) {
        const auto count = static_cast<int>(std::min<std::size_t>(512, input.size() - pos));
        engineB.process(input.data() + pos, outputB.data() + pos, count);
    }

    for (std::size_t i = 0; i < input.size(); ++i)
        FT_EXPECT_NEAR(outputA[i], outputB[i], 1.0e-9f);
}

void testRepeatedUnchangedParametersPreserveOutput()
{
    const auto input = makeSine(435.0f, 0.8, 0.4f);
    std::vector<float> outputA(input.size());
    std::vector<float> outputB(input.size());

    simplelivetune::engine::TuneParameters params;
    params.retuneTimeMs = 17.0f;
    params.noteTransitionMs = 43.0f;
    params.gateDb = -52.0f;

    simplelivetune::engine::TuneEngine engineA;
    simplelivetune::engine::TuneEngine engineB;
    engineA.prepare(sampleRate, 32);
    engineB.prepare(sampleRate, 32);
    engineA.setParameters(params);
    engineB.setParameters(params);

    for (std::size_t pos = 0; pos < input.size(); pos += 32) {
        const auto count = static_cast<int>(std::min<std::size_t>(32, input.size() - pos));
        engineA.process(input.data() + pos, outputA.data() + pos, count);
        engineB.setParameters(params);
        engineB.process(input.data() + pos, outputB.data() + pos, count);
    }

    for (std::size_t i = 0; i < input.size(); ++i)
        FT_EXPECT_NEAR(outputA[i], outputB[i], 1.0e-9f);
}
void testUnpreparedAndNonFiniteInputs()
{
    // Unprepared engine must pass sanitized audio without crashing or hanging.
    simplelivetune::engine::TuneEngine unprepared;
    std::vector<float> badInput { 0.25f, std::numeric_limits<float>::quiet_NaN(), std::numeric_limits<float>::infinity(), -0.5f };
    std::vector<float> badOutput(badInput.size(), 99.0f);
    unprepared.process(badInput.data(), badOutput.data(), static_cast<int>(badInput.size()));
    FT_EXPECT_NEAR(badOutput[0], 0.25f, 1.0e-6f);
    FT_EXPECT_NEAR(badOutput[1], 0.0f, 1.0e-6f);
    FT_EXPECT_NEAR(badOutput[2], 0.0f, 1.0e-6f);
    FT_EXPECT_NEAR(badOutput[3], -0.5f, 1.0e-6f);

    // Invalid sample rate falls back cleanly without NaN output.
    simplelivetune::engine::TuneEngine invalidRate;
    invalidRate.prepare(0.0, 64);
    invalidRate.process(badInput.data(), badOutput.data(), static_cast<int>(badInput.size()));
    for (float s : badOutput)
        FT_EXPECT_TRUE(std::isfinite(s));

    // A single NaN or Inf sample must not permanently disable correction.
    auto input = makeSine(430.0f, 1.2, 0.4f);
    input[static_cast<std::size_t>(sampleRate * 0.1)] = std::numeric_limits<float>::quiet_NaN();
    input[static_cast<std::size_t>(sampleRate * 0.2)] = std::numeric_limits<float>::infinity();
    std::vector<float> output(input.size());

    simplelivetune::engine::TuneEngine engine;
    engine.prepare(sampleRate, 64);
    simplelivetune::engine::TuneParameters params;
    params.retuneTimeMs = 0.0f;
    engine.setParameters(params);
    engine.process(input.data(), output.data(), static_cast<int>(input.size()));

    for (float s : output)
        FT_EXPECT_TRUE(std::isfinite(s));

    simplelivetune::dsp::PitchDetector detector;
    detector.prepare(sampleRate);
    const auto offset = static_cast<int>(sampleRate * 0.8);
    const auto result = detector.detect(output.data() + offset, static_cast<int>(sampleRate * 0.08));
    FT_EXPECT_TRUE(result.voiced);
    FT_EXPECT_NEAR(centsBetween(result.f0Hz, 440.0f), 0.0f, 45.0f);
}

void testSmoothBypassToggle()
{
    const auto input = makeSine(430.0f, 0.8, 0.4f);
    std::vector<float> output(input.size());

    simplelivetune::engine::TuneEngine engine;
    engine.prepare(sampleRate, 64);
    simplelivetune::engine::TuneParameters params;
    params.retuneTimeMs = 0.0f;
    engine.setParameters(params);

    const auto half = input.size() / 2;
    engine.process(input.data(), output.data(), static_cast<int>(half));
    params.bypass = true;
    engine.setParameters(params);
    engine.process(input.data() + half, output.data() + half, static_cast<int>(input.size() - half));

    // Toggle transition must be smooth (no ~0.7 hard step).
    auto maxStepAroundToggle = 0.0f;
    for (std::size_t i = half - 16; i < half + 512; ++i)
        maxStepAroundToggle = std::max(maxStepAroundToggle, std::abs(output[i] - output[i - 1]));
    FT_EXPECT_TRUE(maxStepAroundToggle < 0.08f);
}

void testVibratoLegatoNoOvershoot()
{
    // Glide A3 (220 Hz) -> E4 (329.63 Hz) over 150 ms with vibrato = 1.0.
    constexpr auto totalSeconds = 0.9;
    std::vector<float> input(static_cast<std::size_t>(sampleRate * totalSeconds));
    double phase = 0.0;
    for (std::size_t i = 0; i < input.size(); ++i) {
        const auto t = static_cast<double>(i) / sampleRate;
        double hz = 220.0;
        if (t >= 0.25 && t < 0.40) {
            const auto frac = (t - 0.25) / 0.15;
            hz = 220.0 * std::exp2(7.0 * frac / 12.0);
        } else if (t >= 0.40) {
            hz = 329.6275569;
        }
        phase += 2.0 * std::numbers::pi * hz / sampleRate;
        input[i] = 0.4f * static_cast<float>(std::sin(phase));
    }

    std::vector<float> output(input.size());
    simplelivetune::engine::TuneEngine engine;
    engine.prepare(sampleRate, 64);
    simplelivetune::engine::TuneParameters params;
    params.retuneTimeMs = 20.0f;
    params.vibratoAmount = 1.0f;
    engine.setParameters(params);
    engine.process(input.data(), output.data(), static_cast<int>(input.size()));

    simplelivetune::dsp::PitchDetector detector;
    detector.prepare(sampleRate);
    auto maxOvershootCents = 0.0f;
    auto voicedWindows = 0;
    for (auto start = 0.40; start + 0.06 < totalSeconds; start += 0.02) {
        const auto offset = static_cast<int>(sampleRate * start);
        const auto res = detector.detect(output.data() + offset, static_cast<int>(sampleRate * 0.06));
        if (res.voiced) {
            maxOvershootCents = std::max(maxOvershootCents, centsBetween(res.f0Hz, 329.6275569f));
            ++voicedWindows;
        }
    }
    FT_EXPECT_TRUE(voicedWindows > 5);
    FT_EXPECT_TRUE(maxOvershootCents < 60.0f);
}

void testShortDropoutHoldsCorrection()
{
    // 430 Hz needs ~+40 cents. A few ms of noise makes the detector lose the
    // pitch; the correction must not dip toward zero and back. A long
    // unvoiced stretch must still release it.
    auto input = makeSine(430.0f, 1.2, 0.4f);
    std::uint32_t state = 42u;
    const auto addNoise = [&](double from, double to) {
        for (auto i = static_cast<std::size_t>(sampleRate * from); i < static_cast<std::size_t>(sampleRate * to); ++i) {
            state = state * 1664525u + 1013904223u;
            input[i] = (static_cast<float>(state >> 8) / 8388608.0f - 1.0f) * 0.4f;
        }
    };
    addNoise(0.500, 0.506);
    addNoise(0.800, 1.100);

    simplelivetune::engine::TuneEngine engine;
    engine.prepare(sampleRate, 64);
    simplelivetune::engine::TuneParameters params;
    params.retuneTimeMs = 5.0f;
    engine.setParameters(params);

    std::vector<float> output(input.size());
    auto minCentsAroundDropout = 1.0e9f;
    auto centsAfterLongNoise = 1.0e9f;
    for (std::size_t pos = 0; pos + 64 <= input.size(); pos += 64) {
        engine.process(input.data() + pos, output.data() + pos, 64);
        const auto t = static_cast<double>(pos) / sampleRate;
        const auto cents = 1200.0f * std::log2(engine.currentRatio());
        if (t > 0.45 && t < 0.60)
            minCentsAroundDropout = std::min(minCentsAroundDropout, cents);
        if (t > 1.05 && t < 1.10)
            centsAfterLongNoise = std::min(centsAfterLongNoise, std::abs(cents));
    }
    FT_EXPECT_TRUE(minCentsAroundDropout > 25.0f);
    FT_EXPECT_TRUE(centsAfterLongNoise < 1.0f);
}

// The 1080 Hz harmonic lies above the detector's range, so it must not veto the
// in-range 540 Hz fundamental. Whether its lag is a candidate at all depends on
// the decimated analysis rate, hence the sweep.
void testOutOfRangeHarmonicDoesNotVetoFundamental()
{
    for (auto rate : { 44100.0, 48000.0, 88200.0, 96000.0, 176400.0, 192000.0 }) {
        std::vector<float> input(static_cast<std::size_t>(rate * 0.3));
        for (std::size_t i = 0; i < input.size(); ++i) {
            const auto t = static_cast<double>(i) / rate;
            input[i] = 0.4f * static_cast<float>(std::sin(2.0 * std::numbers::pi * 1080.0 * t)
                + 0.176 * std::sin(2.0 * std::numbers::pi * 540.0 * t));
        }
        std::vector<float> output(input.size());
        simplelivetune::engine::TuneEngine engine;
        engine.prepare(rate, 64);
        engine.setParameters({});
        engine.process(input.data(), output.data(), static_cast<int>(input.size()));
        FT_EXPECT_NEAR(centsBetween(engine.lastDetectedPitchHz(), 540.0f), 0.0f, 20.0f);
    }
}

void testEmptyCustomScaleFallsBackToUnity()
{
    simplelivetune::dsp::ScaleMapper mapper;
    mapper.setScale(simplelivetune::dsp::ScaleType::Custom);
    FT_EXPECT_NEAR(mapper.mapFrequency(440.0f), 0.0f, 1.0e-6f);
    FT_EXPECT_NEAR(mapper.targetRatio(440.0f), 1.0f, 1.0e-6f);
    FT_EXPECT_TRUE(mapper.lastMappedMidiNote() == -1);
}
}

int main()
{
    testCorrectionAndClicks();
    testZeroLatencyOnUnvoiced();
    testVibratoPreservation();
    testVibratoIsNotExaggerated();
    testToleranceDoesNotDoublePreservedVibrato();
    testVibratoStaysInPhaseThroughDropout();
    testNoteChangeDoesNotInheritCorrection();
    testPauseReleasesHeldCorrection();
    testDropoutAfterGlideWithPreservedVibrato();
    testTrillKeepsItsInterval();
    testDeepVibratoIsContinuousAcrossScaleNotes();
    testVibratoNoteDoesNotDependOnStartingPhase();
    testDefaultParametersApplyWithoutSetParameters();
    testTuneTolerance();
    testBlockSizeIndependence();
    testRepeatedUnchangedParametersPreserveOutput();
    testUnpreparedAndNonFiniteInputs();
    testSmoothBypassToggle();
    testVibratoLegatoNoOvershoot();
    testShortDropoutHoldsCorrection();
    testOutOfRangeHarmonicDoesNotVetoFundamental();
    testEmptyCustomScaleFallsBackToUnity();
}
