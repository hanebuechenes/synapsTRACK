#include "dsp/adapters/synaps_dub_delay_adapter.hpp"

#include <algorithm>
#include <cmath>
#include <utility>

namespace {

constexpr double kPi = 3.14159265358979323846;

float clamp01(float v) {
    return std::clamp(v, 0.0f, 1.0f);
}

} // namespace

SynapsDubDelayAdapter::SynapsDubDelayAdapter(std::string module_type_id)
    : type_id_(std::move(module_type_id)) {
    params_["time"]     = 0.375f; // ca. 387 ms
    params_["feedback"] = 0.50f;
    params_["mix"]      = 0.35f;
    params_["tone"]     = 0.55f;
}

void SynapsDubDelayAdapter::prepare(double sample_rate, int max_block_size) {
    sample_rate_ = (sample_rate > 1000.0) ? sample_rate : 48000.0;
    max_block_size_ = (max_block_size > 0) ? max_block_size : 512;

    // Maximal 2.0 Sekunden Delay-Puffer vorhalten
    const std::size_t max_delay_samples = static_cast<std::size_t>(std::ceil(sample_rate_ * 2.0)) + 4;
    delay_l_.assign(max_delay_samples, 0.0f);
    delay_r_.assign(max_delay_samples, 0.0f);
    reset();
}

void SynapsDubDelayAdapter::reset() {
    std::fill(delay_l_.begin(), delay_l_.end(), 0.0f);
    std::fill(delay_r_.begin(), delay_r_.end(), 0.0f);
    write_pos_ = 0;
    lp_state_l_ = 0.0f;
    lp_state_r_ = 0.0f;
}

void SynapsDubDelayAdapter::set_param(const std::string& key, float value) {
    params_[key] = clamp01(value);
}

float SynapsDubDelayAdapter::get_param(const std::string& key) const {
    const auto it = params_.find(key);
    return (it != params_.end()) ? it->second : 0.0f;
}

std::unordered_map<std::string, float> SynapsDubDelayAdapter::get_all_params() const {
    return params_;
}

void SynapsDubDelayAdapter::process(const MidiEvent* /*events*/,
                                      std::size_t /*event_count*/,
                                      float* out_interleaved,
                                      int num_frames,
                                      int num_channels,
                                      bool accumulate) {
    if (!out_interleaved || num_frames <= 0 || num_channels <= 0) {
        return;
    }

    if (delay_l_.empty() || delay_r_.empty()) {
        prepare(sample_rate_, max_block_size_);
    }

    const float time_norm = clamp01(params_["time"]);
    const float fb_norm   = clamp01(params_["feedback"]);
    const float mix_norm  = clamp01(params_["mix"]);
    const float tone_norm = clamp01(params_["tone"]);

    // Delay-Zeit in Sekunden: 20 ms .. 1000 ms
    const double delay_sec = 0.02 + static_cast<double>(time_norm) * 0.98;
    const std::size_t max_len = delay_l_.size();
    const double delay_samples_d = std::clamp(delay_sec * sample_rate_, 1.0, static_cast<double>(max_len - 2));
    const std::size_t delay_int = static_cast<std::size_t>(delay_samples_d);
    const float frac = static_cast<float>(delay_samples_d - static_cast<double>(delay_int));

    // Feedback auf < 0.90 begrenzen, damit der Loop stabil bleibt
    const float feedback = fb_norm * 0.88f;

    // One-Pole Tiefpass im Feedback-Pfad (ca. 400 Hz .. 9000 Hz)
    const double cutoff_hz = 400.0 * std::pow(9000.0 / 400.0, static_cast<double>(tone_norm));
    const double x = std::exp(-2.0 * kPi * cutoff_hz / sample_rate_);
    const float lp_a = static_cast<float>(1.0 - x);

    // Optionaler accumulate-Puffer falls aufgerufen
    std::vector<float> accum_backup;
    if (accumulate) {
        accum_backup.assign(out_interleaved,
                            out_interleaved + static_cast<std::size_t>(num_frames) * static_cast<std::size_t>(num_channels));
    }

    for (int frame = 0; frame < num_frames; ++frame) {
        const std::size_t base = static_cast<std::size_t>(frame) * static_cast<std::size_t>(num_channels);
        const float in_l = out_interleaved[base];
        const float in_r = (num_channels >= 2) ? out_interleaved[base + 1] : in_l;

        const std::size_t idx0 = (write_pos_ + max_len - delay_int) % max_len;
        const std::size_t idx1 = (idx0 + max_len - 1) % max_len;

        const float tap_l = delay_l_[idx0] + frac * (delay_l_[idx1] - delay_l_[idx0]);
        const float tap_r = delay_r_[idx0] + frac * (delay_r_[idx1] - delay_r_[idx0]);

        lp_state_l_ += lp_a * (tap_l - lp_state_l_);
        lp_state_r_ += lp_a * (tap_r - lp_state_r_);

        // Sanfte Saettigung im Feedback-Pfad fuer warmen Dub-Charakter
        const float fb_in_l = std::tanh((in_l + lp_state_l_ * feedback) * 1.15f) / std::tanh(1.15f);
        const float fb_in_r = std::tanh((in_r + lp_state_r_ * feedback) * 1.15f) / std::tanh(1.15f);

        delay_l_[write_pos_] = fb_in_l;
        delay_r_[write_pos_] = fb_in_r;
        write_pos_ = (write_pos_ + 1) % max_len;

        const float wet_l = lp_state_l_;
        const float wet_r = lp_state_r_;

        const float out_l = in_l * (1.0f - mix_norm) + wet_l * mix_norm;
        const float out_r = in_r * (1.0f - mix_norm) + wet_r * mix_norm;

        if (num_channels == 1) {
            out_interleaved[base] = (accumulate ? accum_backup[base] : 0.0f) + 0.5f * (out_l + out_r);
        } else {
            out_interleaved[base]     = (accumulate ? accum_backup[base]     : 0.0f) + out_l;
            out_interleaved[base + 1] = (accumulate ? accum_backup[base + 1] : 0.0f) + out_r;
            for (int ch = 2; ch < num_channels; ++ch) {
                const std::size_t idx = base + static_cast<std::size_t>(ch);
                out_interleaved[idx] = (accumulate ? accum_backup[idx] : 0.0f) + out_interleaved[idx];
            }
        }
    }
}
