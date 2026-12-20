#include "mix/track.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

Track::Track(std::string id, std::string name)
    : id_(std::move(id)),
      name_(name.empty() ? id_ : std::move(name)) {}

void Track::set_sound_module(std::unique_ptr<DspModule> module) {
    sound_module_ = std::move(module);
    if (sound_module_) {
        sound_module_->prepare(sample_rate_, max_block_size_);
    }
}

void Track::add_effect(std::string name, std::unique_ptr<DspModule> module) {
    if (!module) {
        return;
    }
    module->prepare(sample_rate_, max_block_size_);
    EffectSlot slot;
    slot.name = name.empty() ? module->type_id() : std::move(name);
    slot.module = std::move(module);
    effects_.push_back(std::move(slot));
}

void Track::set_loops(const std::unordered_map<std::string, MidiLoop>& loops) {
    sequencer_.set_loops(loops);
}

void Track::set_clips(const std::vector<TimelineClip>& clips) {
    clips_ = clips;
    sequencer_.set_clips(clips_);
}

void Track::set_sound_automation_lanes(const std::vector<AutomationLane>& lanes) {
    sound_automation_lanes_ = lanes;
}

void Track::set_bpm(double bpm) {
    sequencer_.set_bpm(bpm);
}

void Track::prepare(double sample_rate, int max_block_size) {
    sample_rate_ = (sample_rate > 1000.0) ? sample_rate : 48000.0;
    max_block_size_ = (max_block_size > 0) ? max_block_size : 512;

    sequencer_.set_sample_rate(sample_rate_);
    track_buffer_.assign(static_cast<std::size_t>(max_block_size_) * 2, 0.0f);

    if (sound_module_) {
        sound_module_->prepare(sample_rate_, max_block_size_);
    }
    for (auto& fx : effects_) {
        if (fx.module) {
            fx.module->prepare(sample_rate_, max_block_size_);
        }
    }
}

void Track::reset(double start_beat) {
    sequencer_.reset(start_beat);
    if (sound_module_) {
        sound_module_->reset();
    }
    for (auto& fx : effects_) {
        if (fx.module) {
            fx.module->reset();
        }
    }
}

void Track::render_block(std::size_t start_sample,
                       int num_frames,
                       int num_channels,
                       bool any_solo_active,
                       float* out_interleaved) {
    if (!out_interleaved || num_frames <= 0 || num_channels <= 0) {
        return;
    }

    const SequencerBlockOutput seq_out = sequencer_.render_block(start_sample, num_frames);
    const double block_start_beat = sequencer_.sample_to_beat(start_sample);

    // Auch wenn die Spur gemutet ist, Sequencer-Zeit fortschreiben, aber kein Audio summieren
    const bool audible = !mute_ && (!any_solo_active || solo_);
    if (!audible) {
        return;
    }

    const std::size_t required_samples = static_cast<std::size_t>(num_frames) * static_cast<std::size_t>(num_channels);
    if (track_buffer_.size() < required_samples) {
        track_buffer_.resize(required_samples, 0.0f);
    }
    std::fill(track_buffer_.begin(), track_buffer_.begin() + static_cast<std::ptrdiff_t>(required_samples), 0.0f);

    if (sound_module_) {
        for (const auto& lane : sound_automation_lanes_) {
            const float val = Sequencer::evaluate_automation_lane(lane, block_start_beat);
            sound_module_->set_param(lane.target_param, val);
        }

        sound_module_->process(seq_out.midi_events.data(),
                               seq_out.midi_events.size(),
                               track_buffer_.data(),
                               num_frames,
                               num_channels,
                               false);
    }

    for (auto& fx : effects_) {
        if (!fx.module || fx.bypass) {
            continue;
        }
        for (const auto& lane : fx.automation_lanes) {
            const float val = Sequencer::evaluate_automation_lane(lane, block_start_beat);
            fx.module->set_param(lane.target_param, val);
        }
        fx.module->process(nullptr,
                           0,
                           track_buffer_.data(),
                           num_frames,
                           num_channels,
                           false);
    }

    // Constant-power Panning bei Stereo, sonst linearer Gain
    const float clamped_gain = std::max(0.0f, gain_);
    float left_gain = clamped_gain;
    float right_gain = clamped_gain;

    if (num_channels >= 2) {
        const float clamped_pan = std::clamp(pan_, -1.0f, 1.0f);
        const float angle = (clamped_pan + 1.0f) * 0.25f * static_cast<float>(M_PI);
        left_gain = clamped_gain * std::cos(angle);
        right_gain = clamped_gain * std::sin(angle);
    }

    for (int frame = 0; frame < num_frames; ++frame) {
        const std::size_t base = static_cast<std::size_t>(frame) * static_cast<std::size_t>(num_channels);
        if (num_channels == 1) {
            out_interleaved[base] += track_buffer_[base] * clamped_gain;
        } else {
            out_interleaved[base] += track_buffer_[base] * left_gain;
            out_interleaved[base + 1] += track_buffer_[base + 1] * right_gain;
            for (int ch = 2; ch < num_channels; ++ch) {
                out_interleaved[base + static_cast<std::size_t>(ch)] +=
                    track_buffer_[base + static_cast<std::size_t>(ch)] * clamped_gain;
            }
        }
    }
}

void Track::set_loop_region(bool enabled, double start_beat, double end_beat) {
    sequencer_.set_loop_region(enabled, start_beat, end_beat);
}
