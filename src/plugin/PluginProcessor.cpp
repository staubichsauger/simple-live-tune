#include "plugin/PluginProcessor.h"

#include "plugin/PluginEditor.h"

#include <algorithm>
#include <cmath>

namespace {
constexpr auto kFallbackBlockSize = 512;
constexpr auto kBypassFadeSeconds = 0.008;
}

SimpleLiveTuneAudioProcessor::SimpleLiveTuneAudioProcessor()
    : juce::AudioProcessor(BusesProperties()
              .withInput("Input", juce::AudioChannelSet::stereo(), true)
              .withOutput("Output", juce::AudioChannelSet::stereo(), true))
    , apvts_(*this, nullptr, "PARAMETERS", createParameterLayout())
{
    keyParam_ = apvts_.getRawParameterValue("key");
    scaleParam_ = apvts_.getRawParameterValue("scale");
    retuneParam_ = apvts_.getRawParameterValue("retune");
    transitionParam_ = apvts_.getRawParameterValue("transition");
    amountParam_ = apvts_.getRawParameterValue("amount");
    vibratoParam_ = apvts_.getRawParameterValue("vibrato");
    toleranceParam_ = apvts_.getRawParameterValue("tolerance");
    confidenceParam_ = apvts_.getRawParameterValue("confidence");
    gateParam_ = apvts_.getRawParameterValue("gate");
    bypassParam_ = apvts_.getRawParameterValue("bypass");
}

juce::AudioProcessorValueTreeState::ParameterLayout SimpleLiveTuneAudioProcessor::createParameterLayout()
{
    using namespace juce;
    AudioProcessorValueTreeState::ParameterLayout layout;

    layout.add(std::make_unique<AudioParameterChoice>(ParameterID { "key", 1 }, "Key",
        StringArray { "C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B" }, 0));
    layout.add(std::make_unique<AudioParameterChoice>(ParameterID { "scale", 1 }, "Scale",
        StringArray { "Chromatic", "Major", "Minor" }, 0));
    layout.add(std::make_unique<AudioParameterFloat>(ParameterID { "retune", 1 }, "Retune Speed",
        NormalisableRange<float>(0.0f, 400.0f, 0.1f, 0.5f), 20.0f,
        AudioParameterFloatAttributes().withLabel("ms")));
    layout.add(std::make_unique<AudioParameterFloat>(ParameterID { "transition", 1 }, "Note Transition",
        NormalisableRange<float>(0.0f, 200.0f, 0.1f, 0.5f), 60.0f,
        AudioParameterFloatAttributes().withLabel("ms")));
    layout.add(std::make_unique<AudioParameterFloat>(ParameterID { "amount", 1 }, "Correction Amount",
        NormalisableRange<float>(0.0f, 1.0f, 0.01f), 1.0f));
    layout.add(std::make_unique<AudioParameterFloat>(ParameterID { "vibrato", 1 }, "Vibrato",
        NormalisableRange<float>(0.0f, 1.0f, 0.01f), 0.0f));
    layout.add(std::make_unique<AudioParameterFloat>(ParameterID { "tolerance", 1 }, "Tune Tolerance",
        NormalisableRange<float>(0.0f, 50.0f, 0.5f), 0.0f,
        AudioParameterFloatAttributes().withLabel("ct")));
    layout.add(std::make_unique<AudioParameterFloat>(ParameterID { "confidence", 1 }, "Confidence Threshold",
        NormalisableRange<float>(0.5f, 0.95f, 0.01f), 0.95f));
    layout.add(std::make_unique<AudioParameterFloat>(ParameterID { "gate", 1 }, "Gate",
        NormalisableRange<float>(-80.0f, -20.0f, 0.5f), -45.0f,
        AudioParameterFloatAttributes().withLabel("dB")));
    layout.add(std::make_unique<AudioParameterBool>(ParameterID { "bypass", 1 }, "Bypass", false));

    return layout;
}

void SimpleLiveTuneAudioProcessor::prepareToPlay(double sampleRate, int samplesPerBlock)
{
    const auto safeRate = (std::isfinite(sampleRate) && sampleRate > 0.0) ? sampleRate : 48000.0;
    resetPending_.store(false, std::memory_order_relaxed);
    engine_.prepare(safeRate, samplesPerBlock);
    monoBuffer_.setSize(1, std::max(samplesPerBlock, kFallbackBlockSize));
    stereoBypassStep_ = 1.0f / std::max(1.0f, static_cast<float>(safeRate * kBypassFadeSeconds));
    const auto bypassed = applyParametersToEngine();
    stereoBypassMix_ = bypassed ? 1.0f : 0.0f;
    publishNeutralMeters();

    // The audio path is never buffered for analysis; the shifter's small
    // signal-dependent delay cannot be host-compensated, so we report zero.
    setLatencySamples(0);
}

void SimpleLiveTuneAudioProcessor::releaseResources()
{
    const juce::ScopedLock lock(getCallbackLock());
    resetPending_.store(false, std::memory_order_relaxed);
    engine_.reset();
    const auto bypassed = bypassParam_->load(std::memory_order_relaxed) >= 0.5f;
    stereoBypassMix_ = bypassed ? 1.0f : 0.0f;
    publishNeutralMeters();
}

void SimpleLiveTuneAudioProcessor::reset()
{
    // Hosts may call reset() from a non-audio thread while rendering continues;
    // defer the actual reset to the audio thread to avoid data races.
    resetPending_.store(true, std::memory_order_release);
}

void SimpleLiveTuneAudioProcessor::handlePendingReset(bool bypassed)
{
    if (!resetPending_.exchange(false, std::memory_order_acquire))
        return;
    engine_.reset();
    stereoBypassMix_ = bypassed ? 1.0f : 0.0f;
    publishNeutralMeters();
}

void SimpleLiveTuneAudioProcessor::publishMeters(float pitchHz, float ratio, int targetNote)
{
    const auto seq = meterSeq_.load(std::memory_order_relaxed);
    meterSeq_.store(seq + 1u, std::memory_order_relaxed);
    std::atomic_thread_fence(std::memory_order_release);
    lastPitchHz_.store(pitchHz, std::memory_order_relaxed);
    currentRatio_.store(ratio, std::memory_order_relaxed);
    targetNote_.store(targetNote, std::memory_order_relaxed);
    meterSeq_.store(seq + 2u, std::memory_order_release);
}

void SimpleLiveTuneAudioProcessor::publishNeutralMeters()
{
    publishMeters(0.0f, 1.0f, -1);
}

SimpleLiveTuneAudioProcessor::MeterSnapshot SimpleLiveTuneAudioProcessor::meterSnapshot() const
{
    for (int attempt = 0; attempt < 8; ++attempt) {
        const auto seqBefore = meterSeq_.load(std::memory_order_acquire);
        if ((seqBefore & 1u) != 0u)
            continue;
        MeterSnapshot snapshot;
        snapshot.pitchHz = lastPitchHz_.load(std::memory_order_relaxed);
        snapshot.ratio = currentRatio_.load(std::memory_order_relaxed);
        snapshot.targetMidiNote = targetNote_.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        const auto seqAfter = meterSeq_.load(std::memory_order_relaxed);
        if (seqBefore == seqAfter) {
            lastValidSnapshot_ = snapshot;
            return snapshot;
        }
    }
    return lastValidSnapshot_;
}

bool SimpleLiveTuneAudioProcessor::isBusesLayoutSupported(const BusesLayout& layouts) const
{
    const auto& in = layouts.getMainInputChannelSet();
    const auto& out = layouts.getMainOutputChannelSet();
    if (in != out)
        return false;
    return in == juce::AudioChannelSet::mono() || in == juce::AudioChannelSet::stereo();
}

bool SimpleLiveTuneAudioProcessor::applyParametersToEngine(bool forceBypass)
{
    simplelivetune::engine::TuneParameters params;
    const auto keyRaw = keyParam_->load(std::memory_order_relaxed);
    const auto scaleRaw = scaleParam_->load(std::memory_order_relaxed);
    params.key = std::isfinite(keyRaw) ? std::clamp(static_cast<int>(std::lround(keyRaw)), 0, 11) : 0;
    const auto scaleIndex = std::isfinite(scaleRaw) ? std::clamp(static_cast<int>(std::lround(scaleRaw)), 0, 2) : 0;
    params.scale = static_cast<simplelivetune::dsp::ScaleType>(scaleIndex);
    params.retuneTimeMs = retuneParam_->load(std::memory_order_relaxed);
    params.noteTransitionMs = transitionParam_->load(std::memory_order_relaxed);
    params.correctionAmount = amountParam_->load(std::memory_order_relaxed);
    params.vibratoAmount = vibratoParam_->load(std::memory_order_relaxed);
    params.toleranceCents = toleranceParam_->load(std::memory_order_relaxed);
    params.confidenceThreshold = confidenceParam_->load(std::memory_order_relaxed);
    params.gateDb = gateParam_->load(std::memory_order_relaxed);
    params.bypass = forceBypass || (bypassParam_->load(std::memory_order_relaxed) >= 0.5f);
    engine_.setParameters(params);
    return params.bypass;
}

void SimpleLiveTuneAudioProcessor::processBlock(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;

    const auto numChannels = buffer.getNumChannels();
    const auto numSamples = buffer.getNumSamples();
    if (numChannels == 0 || numSamples == 0)
        return;

    const auto bypassed = applyParametersToEngine();
    handlePendingReset(bypassed);

    // Mono processes directly in place with zero intermediate copies.
    if (numChannels == 1) {
        if (monoBuffer_.getNumChannels() <= 0 || monoBuffer_.getNumSamples() <= 0)
            return;
        auto* ch0 = buffer.getWritePointer(0);
        engine_.process(ch0, ch0, numSamples);
        publishMeters(engine_.lastDetectedPitchHz(), engine_.currentRatio(), engine_.lastTargetMidiNote());
        return;
    }

    // The engine is mono: stereo input is summed to mid before correction and
    // the corrected signal is written to all output channels. When bypassed,
    // stereo dry channels are preserved via a smooth crossfade while the engine
    // stays warm.
    const auto capacity = monoBuffer_.getNumSamples();
    if (monoBuffer_.getNumChannels() <= 0 || capacity <= 0)
        return;
    auto* mono = monoBuffer_.getWritePointer(0);

    for (int position = 0; position < numSamples;) {
        const auto count = std::min(numSamples - position, capacity);

        const auto gain = 1.0f / static_cast<float>(numChannels);
        std::fill_n(mono, count, 0.0f);
        for (int channel = 0; channel < numChannels; ++channel) {
            auto* ch = buffer.getWritePointer(channel) + position;
            for (int i = 0; i < count; ++i) {
                const auto s = std::isfinite(ch[i]) ? ch[i] : 0.0f;
                ch[i] = s;
                mono[i] += s;
            }
        }
        for (int i = 0; i < count; ++i)
            mono[i] *= gain;

        engine_.process(mono, mono, count);

        const auto bypassTarget = bypassed ? 1.0f : 0.0f;
        if (!bypassed && stereoBypassMix_ <= 0.0f) {
            for (int channel = 0; channel < numChannels; ++channel)
                std::copy_n(mono, count, buffer.getWritePointer(channel) + position);
        } else if (bypassed && stereoBypassMix_ >= 1.0f) {
            // Stereo dry buffer is already sanitized and in place.
        } else {
            for (int i = 0; i < count; ++i) {
                if (stereoBypassMix_ < bypassTarget)
                    stereoBypassMix_ = std::min(bypassTarget, stereoBypassMix_ + stereoBypassStep_);
                else if (stereoBypassMix_ > bypassTarget)
                    stereoBypassMix_ = std::max(bypassTarget, stereoBypassMix_ - stereoBypassStep_);
                const auto wet = mono[i];
                for (int channel = 0; channel < numChannels; ++channel) {
                    auto* out = buffer.getWritePointer(channel) + position;
                    out[i] = wet + stereoBypassMix_ * (out[i] - wet);
                }
            }
        }

        position += count;
    }

    publishMeters(engine_.lastDetectedPitchHz(), engine_.currentRatio(), engine_.lastTargetMidiNote());
}

void SimpleLiveTuneAudioProcessor::processBlockBypassed(juce::AudioBuffer<float>& buffer, juce::MidiBuffer&)
{
    juce::ScopedNoDenormals noDenormals;

    const auto numChannels = buffer.getNumChannels();
    const auto numSamples = buffer.getNumSamples();
    if (numChannels == 0 || numSamples == 0)
        return;

    applyParametersToEngine(true);
    handlePendingReset(true);
    stereoBypassMix_ = 1.0f;

    const auto capacity = monoBuffer_.getNumSamples();
    if (monoBuffer_.getNumChannels() <= 0 || capacity <= 0)
        return;
    auto* mono = monoBuffer_.getWritePointer(0);

    // Keep the engine warm while host bypass is active without modifying the
    // dry stereo/mono audio (beyond sanitizing non-finite samples).
    for (int position = 0; position < numSamples;) {
        const auto count = std::min(numSamples - position, capacity);
        const auto gain = 1.0f / static_cast<float>(numChannels);
        std::fill_n(mono, count, 0.0f);
        for (int channel = 0; channel < numChannels; ++channel) {
            auto* ch = buffer.getWritePointer(channel) + position;
            for (int i = 0; i < count; ++i) {
                const auto s = std::isfinite(ch[i]) ? ch[i] : 0.0f;
                ch[i] = s;
                mono[i] += s;
            }
        }
        for (int i = 0; i < count; ++i)
            mono[i] *= gain;

        engine_.process(mono, mono, count);
        position += count;
    }

    publishMeters(engine_.lastDetectedPitchHz(), engine_.currentRatio(), engine_.lastTargetMidiNote());
}

juce::AudioProcessorEditor* SimpleLiveTuneAudioProcessor::createEditor()
{
    return new SimpleLiveTuneAudioProcessorEditor(*this);
}

void SimpleLiveTuneAudioProcessor::getStateInformation(juce::MemoryBlock& destData)
{
    if (const auto xml = apvts_.copyState().createXml())
        copyXmlToBinary(*xml, destData);
}

void SimpleLiveTuneAudioProcessor::setStateInformation(const void* data, int sizeInBytes)
{
    if (const auto xml = getXmlFromBinary(data, sizeInBytes))
        if (xml->hasTagName(apvts_.state.getType()))
            apvts_.replaceState(juce::ValueTree::fromXml(*xml));
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter()
{
    return new SimpleLiveTuneAudioProcessor();
}
