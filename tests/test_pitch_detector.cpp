#include "dsp/PitchDetector.h"
#include "test_common.h"

#include <algorithm>
#include <cmath>
#include <limits>
#include <numbers>
#include <vector>

namespace {
void testIncrementalMatchesFullRecomputation()
{
    constexpr auto sampleRate = 12000.0;
    constexpr auto windowSize = 480;
    constexpr auto advance = 16;
    constexpr auto durationSeconds = 5.0;

    std::vector<float> signal(static_cast<std::size_t>(sampleRate * durationSeconds));
    auto phase = 0.0;
    for (std::size_t i = 0; i < signal.size(); ++i) {
        const auto t = static_cast<double>(i) / sampleRate;
        const auto frequency = 210.0 + 35.0 * std::sin(2.0 * std::numbers::pi * 0.7 * t);
        phase += 2.0 * std::numbers::pi * frequency / sampleRate;
        signal[i] = 0.42f * static_cast<float>(std::sin(phase))
            + 0.08f * static_cast<float>(std::sin(2.0 * phase));
    }

    simplelivetune::dsp::PitchDetector full;
    simplelivetune::dsp::PitchDetector incremental;
    full.prepare(sampleRate, 70.0f, 1000.0f, windowSize);
    incremental.prepare(sampleRate, 70.0f, 1000.0f, windowSize);

    auto comparedFrames = 0;
    for (std::size_t start = 0; start + windowSize <= signal.size(); start += advance) {
        const auto* window = signal.data() + start;
        const auto expected = full.detect(window, windowSize);
        const auto actual = incremental.detectIncremental(
            window, windowSize, start == 0 ? windowSize : advance);
        FT_EXPECT_TRUE(actual.voiced == expected.voiced);
        if (!expected.voiced)
            continue;
        FT_EXPECT_NEAR(centsBetween(actual.f0Hz, expected.f0Hz), 0.0f, 0.02f);
        FT_EXPECT_NEAR(actual.confidence, expected.confidence, 1.0e-5f);
        ++comparedFrames;
    }
    FT_EXPECT_TRUE(comparedFrames > 3000);
}

void testIncrementalLongRunDrift()
{
    constexpr auto sampleRate = 12000.0;
    constexpr auto windowSize = 480;
    constexpr auto advance = 16;
    constexpr auto durationSeconds = 20.0;

    std::vector<float> signal(static_cast<std::size_t>(sampleRate * durationSeconds));
    for (std::size_t i = 0; i < signal.size(); ++i) {
        const auto t = static_cast<double>(i) / sampleRate;
        signal[i] = 0.4f * static_cast<float>(std::sin(2.0 * std::numbers::pi * 233.0 * t));
    }

    simplelivetune::dsp::PitchDetector incremental;
    incremental.prepare(sampleRate, 70.0f, 1000.0f, windowSize);

    auto hop = 0;
    for (std::size_t start = 0; start + windowSize <= signal.size(); start += advance, ++hop) {
        const auto* window = signal.data() + start;
        const auto actual = incremental.detectIncremental(
            window, windowSize, start == 0 ? windowSize : advance);
        if (hop % 257 != 0)
            continue;

        simplelivetune::dsp::PitchDetector reference;
        reference.prepare(sampleRate, 70.0f, 1000.0f, windowSize);
        const auto expected = reference.detect(window, windowSize);
        FT_EXPECT_TRUE(actual.voiced == expected.voiced);
        if (expected.voiced) {
            FT_EXPECT_NEAR(centsBetween(actual.f0Hz, expected.f0Hz), 0.0f, 0.02f);
            FT_EXPECT_NEAR(actual.confidence, expected.confidence, 1.0e-5f);
        }
    }
}
void testNonFiniteRecovery()
{
    constexpr auto sampleRate = 12000.0;
    constexpr auto windowSize = 480;
    constexpr auto advance = 16;

    std::vector<float> signal(static_cast<std::size_t>(sampleRate * 0.5));
    for (std::size_t i = 0; i < signal.size(); ++i)
        signal[i] = 0.4f * static_cast<float>(std::sin(2.0 * std::numbers::pi * 220.0 * static_cast<double>(i) / sampleRate));

    signal[600] = std::numeric_limits<float>::quiet_NaN();
    signal[1800] = std::numeric_limits<float>::infinity();

    simplelivetune::dsp::PitchDetector detector;
    detector.prepare(sampleRate, 70.0f, 1000.0f, windowSize);

    auto recoveredFrames = 0;
    for (std::size_t start = 0; start + windowSize <= signal.size(); start += advance) {
        const auto result = detector.detectIncremental(
            signal.data() + start, windowSize, start == 0 ? windowSize : advance);
        if (start > 2400) {
            FT_EXPECT_TRUE(result.voiced);
            FT_EXPECT_NEAR(centsBetween(result.f0Hz, 220.0f), 0.0f, 5.0f);
            ++recoveredFrames;
        }
    }
    FT_EXPECT_TRUE(recoveredFrames > 100);
}

void testTopRangeBoundaryPeak()
{
    // At 12 kHz analysis rate, 1000 Hz has lag tau == 12 == minTau.
    constexpr auto sampleRate = 12000.0;
    constexpr auto windowSize = 480;
    std::vector<float> signal(windowSize);
    for (int i = 0; i < windowSize; ++i)
        signal[static_cast<std::size_t>(i)] = 0.5f * static_cast<float>(std::sin(2.0 * std::numbers::pi * 1000.0 * static_cast<double>(i) / sampleRate));

    simplelivetune::dsp::PitchDetector detector;
    detector.prepare(sampleRate, 70.0f, 1000.0f, windowSize);
    const auto result = detector.detect(signal.data(), windowSize);
    FT_EXPECT_TRUE(result.voiced);
    FT_EXPECT_NEAR(centsBetween(result.f0Hz, 1000.0f), 0.0f, 10.0f);

    // Dominant 980 Hz tone over a weak 490 Hz component: the first peak misses
    // the 0.95 gate. From one frame this is indistinguishable from an uneven
    // 980 Hz voice, so the detector must abstain rather than guess the octave.
    std::vector<float> harmonic(windowSize);
    for (int i = 0; i < windowSize; ++i) {
        const auto t = static_cast<double>(i) / sampleRate;
        harmonic[static_cast<std::size_t>(i)] = 0.12f * static_cast<float>(std::sin(2.0 * std::numbers::pi * 490.0 * t))
            + 0.68f * static_cast<float>(std::sin(2.0 * std::numbers::pi * 980.0 * t));
    }
    detector.reset();
    detector.setConfidenceThreshold(0.95f);
    const auto harmonicResult = detector.detect(harmonic.data(), windowSize);
    FT_EXPECT_TRUE(!harmonicResult.voiced);

    // A 960 Hz tone with strong harmonics has non-integer lag (12.5 at 12 kHz):
    // its sampled peak (~0.897) is below both the 0.93 relative cutoff and 0.95
    // confidence gate, while its interpolated peak (~0.973) clears both.
    std::vector<float> highHarmonic(windowSize);
    for (int i = 0; i < windowSize; ++i) {
        const auto t = static_cast<double>(i) / sampleRate;
        highHarmonic[static_cast<std::size_t>(i)] = 0.50f * static_cast<float>(std::sin(2.0 * std::numbers::pi * 960.0 * t))
            + 0.35f * static_cast<float>(std::sin(2.0 * std::numbers::pi * 1920.0 * t))
            + 0.30f * static_cast<float>(std::sin(2.0 * std::numbers::pi * 2880.0 * t));
    }
    detector.reset();
    detector.setConfidenceThreshold(0.95f);
    const auto highResult = detector.detect(highHarmonic.data(), windowSize);
    FT_EXPECT_TRUE(highResult.voiced);
    FT_EXPECT_NEAR(centsBetween(highResult.f0Hz, 960.0f), 0.0f, 20.0f);
}

void testLowConfidencePeakDoesNotFallThroughToSubharmonic()
{
    // A 220 Hz voice whose alternate cycles differ slightly (weak 110 Hz
    // component): the true-period peak is ~0.94 clear, the double-period peak
    // ~1.0. Failing the gate must mean "unvoiced", never "an octave lower".
    constexpr auto sampleRate = 12000.0;
    constexpr auto windowSize = 480;
    std::vector<float> signal(windowSize);
    for (int i = 0; i < windowSize; ++i) {
        const auto t = static_cast<double>(i) / sampleRate;
        signal[static_cast<std::size_t>(i)] = 0.4f * static_cast<float>(std::sin(2.0 * std::numbers::pi * 220.0 * t)
            + 0.176 * std::sin(2.0 * std::numbers::pi * 110.0 * t));
    }

    simplelivetune::dsp::PitchDetector detector;
    detector.prepare(sampleRate, 70.0f, 1000.0f, windowSize);
    detector.setConfidenceThreshold(0.95f);
    FT_EXPECT_TRUE(!detector.detect(signal.data(), windowSize).voiced);

    detector.setConfidenceThreshold(0.90f);
    const auto result = detector.detect(signal.data(), windowSize);
    FT_EXPECT_TRUE(result.voiced);
    FT_EXPECT_NEAR(centsBetween(result.f0Hz, 220.0f), 0.0f, 20.0f);
}
}

int main()
{
    constexpr auto sampleRate = 48000.0;
    simplelivetune::dsp::PitchDetector detector;
    detector.prepare(sampleRate);

    for (auto frequency : { 82.41f, 110.0f, 220.0f, 440.0f, 880.0f }) {
        std::vector<float> signal(static_cast<std::size_t>(sampleRate * 0.05));
        for (std::size_t i = 0; i < signal.size(); ++i)
            signal[i] = std::sin(2.0 * std::numbers::pi * frequency * static_cast<double>(i) / sampleRate);

        const auto result = detector.detect(signal.data(), static_cast<int>(signal.size()));
        FT_EXPECT_TRUE(result.voiced);
        FT_EXPECT_TRUE(result.confidence > 0.9f);
        FT_EXPECT_NEAR(centsBetween(result.f0Hz, frequency), 0.0f, 5.0f);
    }

    std::vector<float> silence(2400, 0.0f);
    const auto silent = detector.detect(silence.data(), static_cast<int>(silence.size()));
    FT_EXPECT_TRUE(!silent.voiced);

    // A very quiet tone (-60 dBFS) is below the default -45 dB gate and must
    // stay unvoiced despite being perfectly periodic; lowering the gate
    // lets it through again.
    std::vector<float> quiet(static_cast<std::size_t>(sampleRate * 0.05));
    for (std::size_t i = 0; i < quiet.size(); ++i)
        quiet[i] = 0.001f * std::sin(2.0 * std::numbers::pi * 220.0 * static_cast<double>(i) / sampleRate);
    FT_EXPECT_TRUE(!detector.detect(quiet.data(), static_cast<int>(quiet.size())).voiced);
    detector.setMinimumRmsLevel(0.0001f); // -80 dB
    FT_EXPECT_TRUE(detector.detect(quiet.data(), static_cast<int>(quiet.size())).voiced);

    testIncrementalMatchesFullRecomputation();
    testIncrementalLongRunDrift();
    testNonFiniteRecovery();
    testTopRangeBoundaryPeak();
    testLowConfidencePeakDoesNotFallThroughToSubharmonic();
}
