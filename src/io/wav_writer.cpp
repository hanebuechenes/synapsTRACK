#include "io/wav_writer.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>

namespace {

void write_u16(std::ofstream& out, uint16_t v) {
    out.write(reinterpret_cast<const char*>(&v), sizeof(v));
}

void write_u32(std::ofstream& out, uint32_t v) {
    out.write(reinterpret_cast<const char*>(&v), sizeof(v));
}

int16_t float_to_pcm16(float sample) {
    const float clamped = std::clamp(sample, -1.0f, 1.0f);
    if (clamped < 0.0f) {
        return static_cast<int16_t>(clamped * 32768.0f);
    }
    return static_cast<int16_t>(clamped * 32767.0f);
}

} // namespace

bool write_wav_pcm16(const std::string& path,
                     const float* interleaved_samples,
                     std::size_t total_frames,
                     int num_channels,
                     int sample_rate) {
    if (!interleaved_samples || total_frames == 0 || num_channels <= 0 || sample_rate <= 0) {
        return false;
    }

    std::ofstream out(path, std::ios::binary);
    if (!out.is_open()) {
        return false;
    }

    const uint16_t channels = static_cast<uint16_t>(num_channels);
    const uint16_t bits_per_sample = 16;
    const uint16_t block_align = static_cast<uint16_t>(channels * (bits_per_sample / 8));
    const uint32_t byte_rate = static_cast<uint32_t>(sample_rate) * block_align;
    const uint32_t data_bytes = static_cast<uint32_t>(total_frames) * block_align;
    const uint32_t riff_chunk_size = 36 + data_bytes;

    // RIFF header
    out.write("RIFF", 4);
    write_u32(out, riff_chunk_size);
    out.write("WAVE", 4);

    // fmt subchunk
    out.write("fmt ", 4);
    write_u32(out, 16); // PCM chunk size
    write_u16(out, 1);  // PCM integer format
    write_u16(out, channels);
    write_u32(out, static_cast<uint32_t>(sample_rate));
    write_u32(out, byte_rate);
    write_u16(out, block_align);
    write_u16(out, bits_per_sample);

    // data subchunk
    out.write("data", 4);
    write_u32(out, data_bytes);

    const std::size_t total_samples = total_frames * static_cast<std::size_t>(num_channels);
    for (std::size_t i = 0; i < total_samples; ++i) {
        const int16_t s = float_to_pcm16(interleaved_samples[i]);
        out.write(reinterpret_cast<const char*>(&s), sizeof(s));
    }

    return out.good();
}
