#pragma once

#include "dsp/dsp_module.hpp"

#include <cstddef>
#include <string>
#include <unordered_map>
#include <vector>

// Stereo-Dub-Delay-Effektadapter fuer die Effekt-Kette einer Track-Instanz.
// Haelt eigenen Ringpuffer und Filter-State pro Instanz.
class SynapsDubDelayAdapter final : public DspModule {
public:
    explicit SynapsDubDelayAdapter(std::string module_type_id = "synaps_dub_delay");
    ~SynapsDubDelayAdapter() override = default;

    std::string type_id() const override { return type_id_; }

    void prepare(double sample_rate, int max_block_size) override;
    void reset() override;

    void set_param(const std::string& key, float value) override;
    float get_param(const std::string& key) const override;
    std::unordered_map<std::string, float> get_all_params() const override;

    void process(const MidiEvent* events,
                 std::size_t event_count,
                 float* out_interleaved,
                 int num_frames,
                 int num_channels,
                 bool accumulate = false) override;

private:
    std::string type_id_;
    double sample_rate_ = 48000.0;
    int max_block_size_ = 512;

    // Normierte Parameter (0.0f .. 1.0f)
    // time: 20 ms .. 1000 ms | feedback: 0.0 .. 0.88 | mix: 0.0 .. 1.0 | tone: 0.0 .. 1.0
    std::unordered_map<std::string, float> params_;

    std::vector<float> delay_l_;
    std::vector<float> delay_r_;
    std::size_t write_pos_ = 0;

    float lp_state_l_ = 0.0f;
    float lp_state_r_ = 0.0f;
};
