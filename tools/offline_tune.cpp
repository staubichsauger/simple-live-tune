#include "engine/TuneEngine.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <vector>

namespace {
struct WavData {
    uint32_t sampleRate = 0;
    uint16_t channels = 0;
    std::vector<float> samples;
};

bool readU32(std::istream& in, uint32_t& out)
{
    uint8_t b[4] {};
    in.read(reinterpret_cast<char*>(b), 4);
    if (in.gcount() != 4)
        return false;
    out = static_cast<uint32_t>(b[0]) | (static_cast<uint32_t>(b[1]) << 8)
        | (static_cast<uint32_t>(b[2]) << 16) | (static_cast<uint32_t>(b[3]) << 24);
    return true;
}

bool readU16(std::istream& in, uint16_t& out)
{
    uint8_t b[2] {};
    in.read(reinterpret_cast<char*>(b), 2);
    if (in.gcount() != 2)
        return false;
    out = static_cast<uint16_t>(b[0]) | (static_cast<uint16_t>(b[1]) << 8);
    return true;
}

void writeU32(std::ostream& out, uint32_t value)
{
    const uint8_t b[4] { static_cast<uint8_t>(value), static_cast<uint8_t>(value >> 8), static_cast<uint8_t>(value >> 16), static_cast<uint8_t>(value >> 24) };
    out.write(reinterpret_cast<const char*>(b), 4);
}

void writeU16(std::ostream& out, uint16_t value)
{
    const uint8_t b[2] { static_cast<uint8_t>(value), static_cast<uint8_t>(value >> 8) };
    out.write(reinterpret_cast<const char*>(b), 2);
}

bool readWav(const std::string& path, WavData& wav)
{
    std::ifstream in(path, std::ios::binary);
    if (!in)
        return false;

    in.seekg(0, std::ios::end);
    const auto fileSizePos = in.tellg();
    if (fileSizePos < 12)
        return false;
    const auto fileSize = static_cast<uint64_t>(fileSizePos);
    in.seekg(0, std::ios::beg);

    char id[4] {};
    in.read(id, 4);
    uint32_t riffSize = 0;
    char wave[4] {};
    if (in.gcount() != 4 || !readU32(in, riffSize) || riffSize < 4)
        return false;
    in.read(wave, 4);
    if (in.gcount() != 4 || std::string(id, 4) != "RIFF" || std::string(wave, 4) != "WAVE")
        return false;

    const auto containerEnd = std::min<uint64_t>(fileSize, static_cast<uint64_t>(riffSize) + 8u);
    bool hasFmt = false;
    bool hasData = false;
    uint16_t format = 0;
    uint16_t bits = 0;
    std::vector<int16_t> pcm;

    while (true) {
        const auto pos = in.tellg();
        if (pos < 0 || static_cast<uint64_t>(pos) + 8 > containerEnd)
            break;

        in.read(id, 4);
        uint32_t size = 0;
        if (in.gcount() != 4 || !readU32(in, size))
            return false;

        const auto chunkDataPos = static_cast<uint64_t>(in.tellg());
        if (chunkDataPos > containerEnd || static_cast<uint64_t>(size) > containerEnd - chunkDataPos)
            return false;

        const std::string chunkId(id, 4);
        if (chunkId == "fmt ") {
            if (hasFmt || size < 16)
                return false;
            uint32_t byteRate = 0;
            uint16_t blockAlign = 0;
            if (!readU16(in, format) || !readU16(in, wav.channels) || !readU32(in, wav.sampleRate)
                || !readU32(in, byteRate) || !readU16(in, blockAlign) || !readU16(in, bits))
                return false;
            if (wav.channels == 0 || wav.channels > 64 || wav.sampleRate < 8000 || wav.sampleRate > 384000)
                return false;
            if (size > 16) {
                in.ignore(static_cast<std::streamsize>(size - 16));
                if (in.gcount() != static_cast<std::streamsize>(size - 16))
                    return false;
            }
            hasFmt = true;
        } else if (chunkId == "data") {
            if (!hasFmt || hasData || format != 1 || bits != 16 || wav.channels == 0 || wav.sampleRate == 0)
                return false;
            const auto frameBytes = static_cast<uint64_t>(wav.channels) * sizeof(int16_t);
            if (size == 0 || (static_cast<uint64_t>(size) % frameBytes) != 0)
                return false;
            pcm.resize(static_cast<std::size_t>(size) / sizeof(int16_t));
            const auto byteCount = static_cast<std::streamsize>(pcm.size() * sizeof(int16_t));
            in.read(reinterpret_cast<char*>(pcm.data()), byteCount);
            if (in.gcount() != byteCount)
                return false;
            hasData = true;
        } else {
            in.ignore(static_cast<std::streamsize>(size));
            if (in.gcount() != static_cast<std::streamsize>(size))
                return false;
        }

        if ((size % 2 == 1) && (chunkDataPos + size < containerEnd)) {
            in.ignore(1);
            if (in.gcount() != 1)
                return false;
        }
    }

    if (!hasFmt || !hasData || pcm.empty())
        return false;

    wav.samples.resize(pcm.size());
    for (std::size_t i = 0; i < pcm.size(); ++i)
        wav.samples[i] = static_cast<float>(pcm[i]) / 32768.0f;
    return true;
}

bool writeWav(const std::string& path, const WavData& wav)
{
    if (wav.channels == 0 || wav.sampleRate == 0)
        return false;
    const auto dataBytes64 = static_cast<uint64_t>(wav.samples.size()) * sizeof(int16_t);
    if (dataBytes64 > std::numeric_limits<uint32_t>::max() - 36u)
        return false;

    std::ofstream out(path, std::ios::binary);
    if (!out)
        return false;

    const auto dataBytes = static_cast<uint32_t>(dataBytes64);
    out.write("RIFF", 4);
    writeU32(out, 36u + dataBytes);
    out.write("WAVEfmt ", 8);
    writeU32(out, 16);
    writeU16(out, 1);
    writeU16(out, wav.channels);
    writeU32(out, wav.sampleRate);
    writeU32(out, wav.sampleRate * wav.channels * 2);
    writeU16(out, static_cast<uint16_t>(wav.channels * 2));
    writeU16(out, 16);
    out.write("data", 4);
    writeU32(out, dataBytes);

    for (auto sample : wav.samples) {
        const auto clamped = std::isfinite(sample) ? std::clamp(sample, -1.0f, 1.0f) : 0.0f;
        const auto pcm = static_cast<int16_t>(std::lround(clamped * 32767.0f));
        out.write(reinterpret_cast<const char*>(&pcm), sizeof(pcm));
    }

    out.flush();
    out.close();
    return out.good();
}
}

int main(int argc, char** argv)
{
    if (argc < 3) {
        std::cerr << "usage: offline_tune <input-16bit-wav> <output-wav>\n";
        return 2;
    }

    WavData wav;
    if (!readWav(argv[1], wav)) {
        std::cerr << "failed to read 16-bit PCM WAV: " << argv[1] << "\n";
        return 1;
    }

    if (wav.channels > 1)
        std::cerr << "note: processing left channel only; result is duplicated to all " << wav.channels << " channels\n";

    simplelivetune::engine::TuneEngine engine;
    engine.prepare(wav.sampleRate, 512);
    simplelivetune::engine::TuneParameters params;
    params.scale = simplelivetune::dsp::ScaleType::Chromatic;
    params.retuneTimeMs = 60.0f;
    engine.setParameters(params);

    std::vector<float> mono(wav.samples.size() / wav.channels);
    for (std::size_t frame = 0; frame < mono.size(); ++frame)
        mono[frame] = wav.samples[frame * wav.channels];

    std::vector<float> processed(mono.size());
    for (std::size_t pos = 0; pos < mono.size(); pos += 512) {
        const auto count = static_cast<int>(std::min<std::size_t>(512, mono.size() - pos));
        engine.process(mono.data() + pos, processed.data() + pos, count);
    }

    for (std::size_t frame = 0; frame < mono.size(); ++frame)
        for (uint16_t ch = 0; ch < wav.channels; ++ch)
            wav.samples[frame * wav.channels + ch] = processed[frame];

    if (!writeWav(argv[2], wav)) {
        std::cerr << "failed to write WAV: " << argv[2] << "\n";
        return 1;
    }
}
