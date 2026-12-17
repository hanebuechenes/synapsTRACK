#include "dsp/adapters/synaps_dsp_adapter.hpp"

#include <algorithm>
#include <cstring>
#include <dlfcn.h>
#include <utility>

namespace {

using GetApiFn = const synaps_dsp_api_t* (*)(void);

} // namespace

SynapsDspAdapter::SynapsDspAdapter(std::string module_type_id)
    : type_id_(std::move(module_type_id)) {}

SynapsDspAdapter::SynapsDspAdapter(std::string module_type_id, const synaps_dsp_api_t* api)
    : type_id_(std::move(module_type_id)), api_(api) {
    if (api_ && api_->abi_major == SYNAPS_DSP_ABI_VERSION_MAJOR && api_->create) {
        if (api_->create(sample_rate_, static_cast<uint32_t>(max_block_size_), &instance_) == SYNAPS_DSP_OK && instance_) {
            if (api_->get_io_spec) {
                api_->get_io_spec(instance_, &io_spec_);
            }
            rebuild_param_table();
        }
    }
}

SynapsDspAdapter::~SynapsDspAdapter() {
    unload();
}

void SynapsDspAdapter::unload() {
    if (instance_ && api_ && api_->destroy) {
        api_->destroy(instance_);
        instance_ = nullptr;
    }
    param_by_id_.clear();
    if (dl_handle_) {
        dlclose(dl_handle_);
        dl_handle_ = nullptr;
        api_ = nullptr;
    }
}

bool SynapsDspAdapter::load_shared_library(const std::string& so_path, std::string* out_error) {
    unload();

    void* handle = dlopen(so_path.c_str(), RTLD_NOW);
    if (!handle) {
        if (out_error) {
            const char* err = dlerror();
            *out_error = "dlopen fehlgeschlagen: " + std::string(err ? err : "unbekannt");
        }
        return false;
    }

    auto get_api = reinterpret_cast<GetApiFn>(dlsym(handle, "synaps_dsp_get_api"));
    if (!get_api) {
        if (out_error) {
            const char* err = dlerror();
            *out_error = "Symbol synaps_dsp_get_api fehlt: " + std::string(err ? err : "unbekannt");
        }
        dlclose(handle);
        return false;
    }

    const synaps_dsp_api_t* api = get_api();
    if (!api || api->abi_major != SYNAPS_DSP_ABI_VERSION_MAJOR || !api->create) {
        if (out_error) {
            *out_error = "Inkompatible oder unvollstaendige synaps_dsp_api_t";
        }
        dlclose(handle);
        return false;
    }

    synaps_dsp_instance_t* inst = nullptr;
    if (api->create(sample_rate_, static_cast<uint32_t>(max_block_size_), &inst) != SYNAPS_DSP_OK || !inst) {
        if (out_error) {
            *out_error = "synaps_dsp_api_t::create fehlgeschlagen";
        }
        dlclose(handle);
        return false;
    }

    dl_handle_ = handle;
    api_ = api;
    instance_ = inst;
    std::memset(&io_spec_, 0, sizeof(io_spec_));
    if (api_->get_io_spec) {
        api_->get_io_spec(instance_, &io_spec_);
    }

    rebuild_param_table();
    for (const auto& kv : cached_params_) {
        set_param(kv.first, kv.second);
    }
    return true;
}

void SynapsDspAdapter::rebuild_param_table() {
    param_by_id_.clear();
    if (!api_ || !instance_ || !api_->get_param_count || !api_->get_param_info) {
        return;
    }

    const uint32_t count = api_->get_param_count(instance_);
    for (uint32_t i = 0; i < count; ++i) {
        synaps_dsp_param_info_t info{};
        if (api_->get_param_info(instance_, i, &info) == SYNAPS_DSP_OK) {
            ParamBinding b;
            b.index = i;
            b.info = info;
            param_by_id_[info.id] = b;
            if (cached_params_.find(info.id) == cached_params_.end()) {
                cached_params_[info.id] = info.default_val;
            }
        }
    }
}

void SynapsDspAdapter::prepare(double sample_rate, int max_block_size) {
    sample_rate_ = (sample_rate > 1000.0) ? sample_rate : 48000.0;
    max_block_size_ = (max_block_size > 0) ? max_block_size : 512;

    if (api_ && instance_ && api_->set_sample_rate) {
        api_->set_sample_rate(instance_, sample_rate_, static_cast<uint32_t>(max_block_size_));
        if (api_->get_io_spec) {
            api_->get_io_spec(instance_, &io_spec_);
        }
    }
    ensure_buffers(max_block_size_, 2);
}

void SynapsDspAdapter::reset() {
    if (api_ && instance_ && api_->reset) {
        api_->reset(instance_, seed_);
    }
}

void SynapsDspAdapter::set_param(const std::string& key, float value) {
    cached_params_[key] = value;
    if (!api_ || !instance_ || !api_->set_param) {
        return;
    }

    const auto it = param_by_id_.find(key);
    if (it != param_by_id_.end()) {
        const float clamped = std::clamp(value, it->second.info.min_val, it->second.info.max_val);
        api_->set_param(instance_, it->second.index, clamped);
        cached_params_[key] = clamped;
    }
}

float SynapsDspAdapter::get_param(const std::string& key) const {
    if (api_ && instance_ && api_->get_param) {
        const auto it = param_by_id_.find(key);
        if (it != param_by_id_.end()) {
            return api_->get_param(instance_, it->second.index);
        }
    }
    const auto cit = cached_params_.find(key);
    return (cit != cached_params_.end()) ? cit->second : 0.0f;
}

std::unordered_map<std::string, float> SynapsDspAdapter::get_all_params() const {
    std::unordered_map<std::string, float> out = cached_params_;
    if (api_ && instance_ && api_->get_param) {
        for (const auto& kv : param_by_id_) {
            out[kv.first] = api_->get_param(instance_, kv.second.index);
        }
    }
    return out;
}

void SynapsDspAdapter::ensure_buffers(int num_frames, int num_channels) {
    const std::size_t frames = static_cast<std::size_t>(std::max(1, num_frames));
    const std::size_t in_ch = static_cast<std::size_t>(std::max<uint32_t>(
        io_spec_.audio_inputs > 0 ? io_spec_.audio_inputs : static_cast<uint32_t>(std::max(1, num_channels)),
        static_cast<uint32_t>(std::max(1, num_channels))));
    const std::size_t out_ch = static_cast<std::size_t>(std::max<uint32_t>(
        io_spec_.audio_outputs > 0 ? io_spec_.audio_outputs : static_cast<uint32_t>(std::max(1, num_channels)),
        static_cast<uint32_t>(std::max(1, num_channels))));

    in_ch_buf_.assign(in_ch * frames, 0.0f);
    out_ch_buf_.assign(out_ch * frames, 0.0f);

    in_ptrs_.resize(in_ch);
    for (std::size_t c = 0; c < in_ch; ++c) {
        in_ptrs_[c] = in_ch_buf_.data() + c * frames;
    }

    out_ptrs_.resize(out_ch);
    for (std::size_t c = 0; c < out_ch; ++c) {
        out_ptrs_[c] = out_ch_buf_.data() + c * frames;
    }
}

void SynapsDspAdapter::translate_events(const MidiEvent* events, std::size_t event_count) {
    dsp_events_.clear();
    if (!events || event_count == 0) {
        return;
    }

    dsp_events_.reserve(event_count);
    for (std::size_t i = 0; i < event_count; ++i) {
        const MidiEvent& m = events[i];
        const uint8_t status_type = m.status & 0xF0u;
        const int32_t ch = static_cast<int32_t>(m.status & 0x0Fu);

        synaps_dsp_event_t ev{};
        ev.sample_offset = m.sample_offset;
        ev.channel = ch;
        ev.data1 = static_cast<int32_t>(m.data1);
        ev.data2 = static_cast<int32_t>(m.data2);

        if (status_type == 0x90u && m.data2 > 0) {
            ev.type = SYNAPS_DSP_EVENT_NOTE_ON;
            ev.value = static_cast<float>(m.data2) / 127.0f;
            dsp_events_.push_back(ev);
        } else if (status_type == 0x80u || (status_type == 0x90u && m.data2 == 0)) {
            ev.type = SYNAPS_DSP_EVENT_NOTE_OFF;
            ev.value = 0.0f;
            dsp_events_.push_back(ev);
        } else if (status_type == 0xB0u) {
            ev.type = SYNAPS_DSP_EVENT_CC;
            ev.value = static_cast<float>(m.data2) / 127.0f;
            dsp_events_.push_back(ev);
        }
    }
}

void SynapsDspAdapter::process(const MidiEvent* events,
                               std::size_t event_count,
                               float* out_interleaved,
                               int num_frames,
                               int num_channels,
                               bool accumulate) {
    if (!out_interleaved || num_frames <= 0 || num_channels <= 0) {
        return;
    }

    if (!api_ || !instance_ || !api_->process) {
        if (!accumulate) {
            std::fill(out_interleaved,
                      out_interleaved + static_cast<std::size_t>(num_frames) * static_cast<std::size_t>(num_channels),
                      0.0f);
        }
        return;
    }

    ensure_buffers(num_frames, num_channels);
    const std::size_t frames = static_cast<std::size_t>(num_frames);
    const std::size_t ch_count = static_cast<std::size_t>(num_channels);

    for (std::size_t c = 0; c < in_ptrs_.size(); ++c) {
        float* dst = const_cast<float*>(in_ptrs_[c]);
        std::fill(dst, dst + frames, 0.0f);
    }
    for (std::size_t f = 0; f < frames; ++f) {
        for (std::size_t c = 0; c < ch_count && c < in_ptrs_.size(); ++c) {
            const_cast<float*>(in_ptrs_[c])[f] = out_interleaved[f * ch_count + c];
        }
    }

    for (std::size_t c = 0; c < out_ptrs_.size(); ++c) {
        std::fill(out_ptrs_[c], out_ptrs_[c] + frames, 0.0f);
    }

    translate_events(events, event_count);

    synaps_dsp_process_ctx_t ctx{};
    ctx.audio_in = (io_spec_.audio_inputs > 0) ? in_ptrs_.data() : nullptr;
    ctx.audio_out = out_ptrs_.data();
    ctx.mod_in = nullptr;
    ctx.mod_out = nullptr;
    ctx.events = dsp_events_.empty() ? nullptr : dsp_events_.data();
    ctx.num_events = static_cast<uint32_t>(dsp_events_.size());
    ctx.num_frames = static_cast<uint32_t>(num_frames);
    ctx.sample_rate = sample_rate_;

    api_->process(instance_, &ctx);

    if (!accumulate) {
        std::fill(out_interleaved, out_interleaved + frames * ch_count, 0.0f);
    }

    const std::size_t avail_out = out_ptrs_.size();
    for (std::size_t f = 0; f < frames; ++f) {
        for (std::size_t c = 0; c < ch_count; ++c) {
            const std::size_t src_ch = (c < avail_out) ? c : (avail_out - 1);
            out_interleaved[f * ch_count + c] += out_ptrs_[src_ch][f];
        }
    }
}
