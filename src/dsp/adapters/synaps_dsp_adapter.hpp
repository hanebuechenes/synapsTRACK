#pragma once

#include "dsp/dsp_module.hpp"
#include "synaps_dsp.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

// Adapter-Bruecke zwischen Host-DspModule und der synaps_dsp_api_t ABI (synaps_dsp.h).
class SynapsDspAdapter final : public DspModule {
public:
    explicit SynapsDspAdapter(std::string module_type_id);
    SynapsDspAdapter(std::string module_type_id, const synaps_dsp_api_t* api);
    ~SynapsDspAdapter() override;

    SynapsDspAdapter(const SynapsDspAdapter&) = delete;
    SynapsDspAdapter& operator=(const SynapsDspAdapter&) = delete;

    // Laedt eine synapsDSP-Shared-Library (.so) mit Symbol synaps_dsp_get_api.
    bool load_shared_library(const std::string& so_path, std::string* out_error = nullptr);
    void unload();
    bool is_loaded() const { return api_ != nullptr && instance_ != nullptr; }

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
    struct ParamBinding {
        uint32_t index = 0;
        synaps_dsp_param_info_t info{};
    };

    void rebuild_param_table();
    void ensure_buffers(int num_frames, int num_channels);
    void translate_events(const MidiEvent* events, std::size_t event_count);

    std::string type_id_;
    void* dl_handle_ = nullptr;
    const synaps_dsp_api_t* api_ = nullptr;
    synaps_dsp_instance_t* instance_ = nullptr;
    synaps_dsp_io_spec_t io_spec_{};

    double sample_rate_ = 48000.0;
    int max_block_size_ = 512;
    uint64_t seed_ = 424242ULL;

    std::unordered_map<std::string, ParamBinding> param_by_id_;
    std::unordered_map<std::string, float> cached_params_;

    std::vector<float> in_ch_buf_;
    std::vector<float> out_ch_buf_;
    std::vector<const float*> in_ptrs_;
    std::vector<float*> out_ptrs_;
    std::vector<synaps_dsp_event_t> dsp_events_;
};
