#include "dsp/ScaleMapper.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace simplelivetune::dsp {

namespace {
constexpr auto kMaxTrillReach = 4; // semitones either side of the centre

// Linear ramp: 0 at zeroAt, 1 at oneAt, clamped beyond.
float fade(float value, float zeroAt, float oneAt)
{
    return std::clamp((value - zeroAt) / (oneAt - zeroAt), 0.0f, 1.0f);
}

float midiToHz(int midiNote)
{
    return 440.0f * std::pow(2.0f, (static_cast<float>(midiNote) - 69.0f) / 12.0f);
}

float hzToMidiFloat(float hz)
{
    return 69.0f + 12.0f * std::log2(hz / 440.0f);
}
}

void ScaleMapper::setKey(int semitoneFromC)
{
    key_ = ((semitoneFromC % 12) + 12) % 12;
}

void ScaleMapper::setScale(ScaleType scale)
{
    scale_ = scale;
}

void ScaleMapper::setCustomMask(std::array<bool, 12> mask)
{
    customMask_ = mask;
}

void ScaleMapper::reset()
{
    heldMidiNote_ = -1;
}

bool ScaleMapper::isAllowedMidi(int midiNote) const
{
    const auto degree = ((midiNote - key_) % 12 + 12) % 12;
    if (scale_ == ScaleType::Chromatic)
        return true;
    if (scale_ == ScaleType::Custom)
        return customMask_[static_cast<std::size_t>(degree)];

    static constexpr std::array<bool, 12> major { true, false, true, false, true, true, false, true, false, true, false, true };
    static constexpr std::array<bool, 12> minor { true, false, true, true, false, true, false, true, true, false, true, false };
    return scale_ == ScaleType::Major ? major[static_cast<std::size_t>(degree)] : minor[static_cast<std::size_t>(degree)];
}

float ScaleMapper::mapFrequency(float f0Hz)
{
    if (!std::isfinite(f0Hz) || f0Hz <= 0.0f)
        return 0.0f;

    const auto midi = hzToMidiFloat(f0Hz);
    if (!std::isfinite(midi))
        return 0.0f;
    if (heldMidiNote_ >= 0 && isAllowedMidi(heldMidiNote_)) {
        const auto centsFromHeld = (midi - static_cast<float>(heldMidiNote_)) * 100.0f;
        if (std::abs(centsFromHeld) <= hysteresisCents_)
            return midiToHz(heldMidiNote_);
    }

    auto nearest = 0;
    auto bestDistance = std::numeric_limits<float>::infinity();
    const auto clampedMidi = std::clamp(midi, -1000.0f, 1000.0f);
    const auto center = static_cast<int>(std::lround(clampedMidi));
    for (int note = center - 24; note <= center + 24; ++note) {
        if (!isAllowedMidi(note))
            continue;
        const auto distance = std::abs(midi - static_cast<float>(note));
        if (distance < bestDistance) {
            bestDistance = distance;
            nearest = note;
        }
    }

    if (!std::isfinite(bestDistance))
        return 0.0f;

    heldMidiNote_ = nearest;
    return midiToHz(nearest);
}

void ScaleMapper::chooseNearest(float centsFromA4)
{
    reset();
    static_cast<void>(mapFrequency(440.0f * std::exp2(centsFromA4 / 1200.0f)));
}

float ScaleMapper::trillLikelihood(float centreMidiNote, float depthSemitones) const
{
    // Tolerances leave room for off-pitch singing and overshoot. The lower depth
    // bound is tight so that ordinary vibrato sung off pitch is not taken for a
    // trill.
    const auto base = static_cast<int>(std::floor(centreMidiNote));
    auto likelihood = 0.0f;
    for (int lower = base - kMaxTrillReach; lower <= base + 1; ++lower) {
        if (!isAllowedMidi(lower))
            continue;
        for (int upper = lower + 1; upper <= base + kMaxTrillReach + 1; ++upper) {
            if (!isAllowedMidi(upper))
                continue;
            const auto halfInterval = 0.5f * static_cast<float>(upper - lower);
            const auto offCentre = std::abs(centreMidiNote - 0.5f * static_cast<float>(lower + upper));
            const auto relativeDepth = depthSemitones / halfInterval;
            likelihood = std::max(likelihood, std::min({
                fade(offCentre, 0.32f, 0.26f),
                fade(relativeDepth, 0.85f, 0.95f),
                fade(relativeDepth, 1.50f, 1.35f) }));
        }
    }
    return likelihood;
}

float ScaleMapper::targetRatio(float f0Hz)
{
    const auto target = mapFrequency(f0Hz);
    return target > 0.0f ? target / f0Hz : 1.0f;
}

} // namespace simplelivetune::dsp
