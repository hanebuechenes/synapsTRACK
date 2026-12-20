#include "mix/mixer.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

void Mixer::configure(double bpm, double sample_rate, int max_block_size, int num_channels) {
    bpm_ = (bpm > 1.0) ? bpm : 120.0;
    sample_rate_ = (sample_rate > 1000.0) ? sample_rate : 48000.0;
    max_block_size_ = (max_block_size > 0) ? max_block_size : 512;
    num_channels_ = (num_channels > 0) ? num_channels : 2;

    for (auto& trk : tracks_) {
        trk->set_bpm(bpm_);
        trk->set_loops(loops_);
        trk->prepare(sample_rate_, max_block_size_);
    }
}

void Mixer::set_bpm(double bpm) {
    bpm_ = (bpm > 1.0) ? bpm : 120.0;
    for (auto& trk : tracks_) {
        trk->set_bpm(bpm_);
    }
}

void Mixer::add_loop(MidiLoop loop) {
    const std::string key = loop.id;
    loops_[key] = std::move(loop);
    for (auto& trk : tracks_) {
        trk->set_loops(loops_);
    }
}

Track& Mixer::add_track(const std::string& id, const std::string& name) {
    auto trk = std::make_unique<Track>(id, name);
    trk->set_bpm(bpm_);
    trk->set_loops(loops_);
    trk->prepare(sample_rate_, max_block_size_);
    Track& ref = *trk;
    tracks_.push_back(std::move(trk));
    return ref;
}

void Mixer::reset(double start_beat) {
    for (auto& trk : tracks_) {
        trk->reset(start_beat);
    }
}

void Mixer::render_block(std::size_t start_sample, int num_frames, float* out_interleaved) {
    if (!out_interleaved || num_frames <= 0 || num_channels_ <= 0) {
        return;
    }

    const std::size_t total_samples = static_cast<std::size_t>(num_frames) * static_cast<std::size_t>(num_channels_);
    std::fill(out_interleaved, out_interleaved + total_samples, 0.0f);

    bool any_solo = false;
    for (const auto& trk : tracks_) {
        if (trk->solo()) {
            any_solo = true;
            break;
        }
    }

    for (auto& trk : tracks_) {
        trk->render_block(start_sample, num_frames, num_channels_, any_solo, out_interleaved);
    }

    const float clamped_master = std::max(0.0f, master_gain_);
    if (clamped_master != 1.0f) {
        for (std::size_t i = 0; i < total_samples; ++i) {
            out_interleaved[i] *= clamped_master;
        }
    }
}

std::vector<float> Mixer::render_beats(double total_beats, std::size_t* out_total_frames) {
    if (total_beats <= 0.0) {
        if (out_total_frames) {
            *out_total_frames = 0;
        }
        return {};
    }

    const double samples_per_beat = (60.0 * sample_rate_) / bpm_;
    const std::size_t total_frames = static_cast<std::size_t>(std::ceil(total_beats * samples_per_beat));
    if (out_total_frames) {
        *out_total_frames = total_frames;
    }

    std::vector<float> rendered(total_frames * static_cast<std::size_t>(num_channels_), 0.0f);
    std::vector<float> block_buf(static_cast<std::size_t>(max_block_size_) * static_cast<std::size_t>(num_channels_), 0.0f);

    std::size_t cursor = 0;
    while (cursor < total_frames) {
        const int frames_this_block = static_cast<int>(
            std::min<std::size_t>(static_cast<std::size_t>(max_block_size_), total_frames - cursor));

        render_block(cursor, frames_this_block, block_buf.data());

        const std::size_t copy_samples = static_cast<std::size_t>(frames_this_block) * static_cast<std::size_t>(num_channels_);
        std::copy(block_buf.begin(),
                  block_buf.begin() + static_cast<std::ptrdiff_t>(copy_samples),
                  rendered.begin() + static_cast<std::ptrdiff_t>(cursor * static_cast<std::size_t>(num_channels_)));

        cursor += static_cast<std::size_t>(frames_this_block);
    }

    return rendered;
}

void Mixer::set_loop_region(bool enabled, double start_beat, double end_beat) {
    for (auto& trk : tracks_) {
        if (trk) trk->set_loop_region(enabled, start_beat, end_beat);
    }
}
