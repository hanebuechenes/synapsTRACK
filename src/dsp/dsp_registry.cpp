#include "dsp/dsp_registry.hpp"
#include "dsp/adapters/synaps_dsp_adapter.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <iostream>
#include <fstream>
#include <regex>
#include <unordered_set>
#include <utility>

namespace {

// Einfacher Test-Oszillator mit Decay, um Host/Sequencer/Mixer ohne externe DSP-Libs zu testen
class TestToneModule final : public DspModule {
public:
    std::string type_id() const override { return "test_tone"; }

    void prepare(double sample_rate, int /*max_block_size*/) override {
        sample_rate_ = (sample_rate > 0.0) ? sample_rate : 48000.0;
        reset();
    }

    void reset() override {
        phase_ = 0.0;
        env_ = 0.0f;
        gate_ = false;
        freq_hz_ = 110.0;
    }

    void set_param(const std::string& key, float value) override {
        if (key == "decay") {
            decay_norm_ = std::clamp(value, 0.0f, 1.0f);
        } else if (key == "gain") {
            gain_ = std::clamp(value, 0.0f, 1.0f);
        }
    }

    float get_param(const std::string& key) const override {
        if (key == "decay") return decay_norm_;
        if (key == "gain") return gain_;
        return 0.0f;
    }

    std::unordered_map<std::string, float> get_all_params() const override {
        return {
            {"decay", decay_norm_},
            {"gain", gain_}
        };
    }

    void process(const MidiEvent* events,
                 std::size_t event_count,
                 float* out_interleaved,
                 int num_frames,
                 int num_channels,
                 bool accumulate) override {
        if (!out_interleaved || num_frames <= 0 || num_channels <= 0) {
            return;
        }

        if (!accumulate) {
            std::fill(out_interleaved,
                      out_interleaved + static_cast<std::size_t>(num_frames) * static_cast<std::size_t>(num_channels),
                      0.0f);
        }

        const float decay_time_sec = 0.03f + decay_norm_ * 0.97f;
        const float decay_coeff = std::exp(-1.0f / (decay_time_sec * static_cast<float>(sample_rate_)));

        std::size_t ev_idx = 0;
        for (int frame = 0; frame < num_frames; ++frame) {
            while (ev_idx < event_count && events[ev_idx].sample_offset == static_cast<uint32_t>(frame)) {
                const MidiEvent& ev = events[ev_idx];
                const uint8_t msg = ev.status & 0xF0u;
                if (msg == 0x90u && ev.data2 > 0) {
                    const double midi_note = static_cast<double>(ev.data1);
                    freq_hz_ = 440.0 * std::pow(2.0, (midi_note - 69.0) / 12.0);
                    env_ = static_cast<float>(ev.data2) / 127.0f;
                    gate_ = true;
                } else if (msg == 0x80u || (msg == 0x90u && ev.data2 == 0)) {
                    gate_ = false;
                }
                ++ev_idx;
            }

            if (!gate_) {
                env_ *= decay_coeff;
            } else {
                env_ *= std::pow(decay_coeff, 0.25f);
            }

            const float sample = static_cast<float>(std::sin(phase_)) * env_ * gain_ * 0.3f;
            phase_ += (2.0 * M_PI * freq_hz_) / sample_rate_;
            if (phase_ >= 2.0 * M_PI) {
                phase_ -= 2.0 * M_PI;
            }

            const std::size_t base = static_cast<std::size_t>(frame) * static_cast<std::size_t>(num_channels);
            for (int ch = 0; ch < num_channels; ++ch) {
                out_interleaved[base + static_cast<std::size_t>(ch)] += sample;
            }
        }
    }

private:
    double sample_rate_ = 48000.0;
    double phase_ = 0.0;
    double freq_hz_ = 110.0;
    float env_ = 0.0f;
    float decay_norm_ = 0.35f;
    float gain_ = 0.8f;
    bool gate_ = false;
};

std::string derive_type_id_from_so_path(const std::filesystem::path& p) {
    std::string stem = p.stem().string();
    if (stem.rfind("lib", 0) == 0 && stem.size() > 3) {
        stem = stem.substr(3);
    }
    return stem;
}

} // namespace


namespace {
std::unordered_set<std::string> load_quarantined_modules() {
    std::unordered_set<std::string> blocked;
    const char* candidates[] = {
        "/opt/synapsTRACK/config/quarantined_modules.json",
        "config/quarantined_modules.json"
    };
    for (const char* path : candidates) {
        std::ifstream ifs(path);
        if (!ifs.is_open()) continue;
        const std::string content((std::istreambuf_iterator<char>(ifs)),
                                    std::istreambuf_iterator<char>());
        std::regex item_re(R"re("([a-zA-Z0-9_\-]+)")re");
        for (std::sregex_iterator it(content.begin(), content.end(), item_re), end; it != end; ++it) {
            const std::string tok = (*it)[1].str();
            if (tok != "quarantined_modules" && tok != "count") {
                blocked.insert(tok);
            }
        }
        break;
    }
    return blocked;
}

bool is_module_quarantined(const std::string& type_id) {
    static const std::unordered_set<std::string> blocked = load_quarantined_modules();
    return blocked.find(type_id) != blocked.end();
}
} // namespace

DspRegistry::DspRegistry() {
    register_module("test_tone", []() { return std::make_unique<TestToneModule>(); });
    register_module("synaps_deep_kick", []() { return std::make_unique<SynapsDspAdapter>("synaps_deep_kick"); });
}

DspRegistry& DspRegistry::instance() {
    static DspRegistry reg;
    return reg;
}

void DspRegistry::register_module(const std::string& type_id, FactoryFn factory) {
    factories_[type_id] = std::move(factory);
}

bool DspRegistry::register_shared_library(const std::string& type_id,
                                          const std::string& so_path,
                                          std::string* out_error) {
    if (type_id.empty()) {
        if (out_error) *out_error = "type_id darf nicht leer sein";
        return false;
    }
    if (is_module_quarantined(type_id)) {
        if (out_error) *out_error = "Modul ist in quarantined_modules.json gesperrt: " + type_id;
        return false;
    }

    // Einmal vorab pruefen, ob Pfad existiert und ein gueltiges synapsDSP-.so liefert
    auto probe = std::make_unique<SynapsDspAdapter>(type_id);
    std::string load_err;
    if (!probe->load_shared_library(so_path, &load_err)) {
        if (out_error) *out_error = load_err;
        return false;
    }
    probe->unload();

    const std::string resolved_path = so_path;
    const std::string resolved_id = type_id;
    factories_[resolved_id] = [resolved_id, resolved_path]() -> std::unique_ptr<DspModule> {
        auto adapter = std::make_unique<SynapsDspAdapter>(resolved_id);
        std::string err;
        if (!adapter->load_shared_library(resolved_path, &err)) {
            std::cerr << "Warnung: Konnte .so '" << resolved_path
                      << "' fuer '" << resolved_id << "' nicht laden: " << err << "\n";
        }
        return adapter;
    };
    return true;
}

std::size_t DspRegistry::scan_shared_libraries(const std::string& dir_path,
                                               std::string* out_error) {
    namespace fs = std::filesystem;
    std::error_code ec;
    if (!fs::exists(dir_path, ec) || !fs::is_directory(dir_path, ec)) {
        if (out_error) *out_error = "Verzeichnis nicht gefunden: " + dir_path;
        return 0;
    }

    std::size_t registered = 0;
    for (const auto& entry : fs::recursive_directory_iterator(dir_path, ec)) {
        if (ec || !entry.is_regular_file(ec)) {
            continue;
        }
        const fs::path p = entry.path();
        if (p.extension() == ".so") {
            const std::string id = derive_type_id_from_so_path(p);
            if (!id.empty() && register_shared_library(id, p.string(), nullptr)) {
                ++registered;
            }
        }
    }
    return registered;
}

std::unique_ptr<DspModule> DspRegistry::create(const std::string& type_id) const {
    const auto it = factories_.find(type_id);
    if (it == factories_.end()) {
        return nullptr;
    }
    return it->second();
}

std::vector<std::string> DspRegistry::available_types() const {
    std::vector<std::string> out;
    out.reserve(factories_.size());
    for (const auto& kv : factories_) {
        out.push_back(kv.first);
    }
    std::sort(out.begin(), out.end());
    return out;
}
