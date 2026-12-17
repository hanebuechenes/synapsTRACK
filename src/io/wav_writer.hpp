#pragma once

#include <cstddef>
#include <string>

bool write_wav_pcm16(const std::string& path,
                     const float* interleaved_samples,
                     std::size_t total_frames,
                     int num_channels,
                     int sample_rate);
