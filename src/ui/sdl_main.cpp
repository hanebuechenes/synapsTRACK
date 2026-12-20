#include "dsp/adapters/synaps_dsp_adapter.hpp"
#include "dsp/dsp_registry.hpp"
#include "io/brain_client.hpp"
#include "io/project_io.hpp"
#include "io/wav_writer.hpp"
#include "mix/mixer.hpp"
#include "seq/midi_types.hpp"

#include "imgui.h"
#include "imgui_impl_sdl2.h"
#include "imgui_impl_sdlrenderer2.h"

#include <SDL.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <fstream>
#include <string>
#include <atomic>
#include <optional>
#include <thread>
#include <vector>

namespace {

constexpr int kWindowW = 1600;
constexpr int kWindowH = 960;
constexpr int kBlockSize = 256;
constexpr int kChannels = 2;

struct AudioEngineState {
    std::mutex mtx;
    Mixer* mixer = nullptr;
    bool playing = false;
    double playhead_beat = 0.0;
    bool loop_enabled = false;
    double loop_start_beat = 0.0;
    double loop_end_beat = 16.0;
    double total_beats = 8.0;
    double sample_rate = 48000.0;
    std::size_t sample_cursor = 0;
    std::size_t global_sample = 0;
};

struct LoopFormulaDialogState {
    bool open_popup = false;
    std::string target_track_id;
    std::string target_clip_id;
    std::string target_loop_id;
    int formula_idx = 0;
    int semitones = 12;
    int vel_start = 70;
    int vel_end = 124;
    bool as_new_loop = false;
    std::array<char, 96> new_name_buf{};
};

struct BrainGuiState {
    bool open_window = false;
    std::atomic<bool> in_flight{false};
    std::mutex mtx;
    std::optional<BrainPlanResponse> pending_resp;
    BrainPlanResponse last_resp;
    int selected_candidate = 0;

    std::array<char, 64> host_buf{"10.1.1.190"};
    int port = 8766;
    int task_idx = 0;
    int64_t seed = 420783;
    int variants = 3;
    int bars = 4;
    std::array<char, 16> key_buf{"F"};
    std::array<char, 24> scale_buf{"minor"};
    std::string status_line = "Bereit (10.1.1.190:8766)";
    std::size_t last_sent_neighbor_tracks = 0;
    std::size_t last_sent_active_steps = 0;
};

struct TrackEditDialogState {
    bool open_popup = false;
    std::string target_track_id;
    std::array<char, 96> name_buf{};
    float gain = 1.0f;
    float pan = 0.0f;
    int insert_preset_idx = 0;
};

std::string to_lower_copy(std::string s) {
    for (char& c : s) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return s;
}

bool contains_any(const std::string& hay, std::initializer_list<const char*> needles) {
    for (const char* n : needles) {
        if (hay.find(n) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool is_effect_type_id(const std::string& type_id) {
    const std::string low = to_lower_copy(type_id);
    if (low.rfind("chain_", 0) == 0 || low.rfind("fx_", 0) == 0 ||
        low.rfind("eff_", 0) == 0 || low.rfind("effect_", 0) == 0) {
        return true;
    }
    return contains_any(low, {
        "delay", "echo", "reverb", "verb", "chorus", "flanger", "phaser",
        "filter", "eq", "comp", "limiter", "drive", "dist", "overdrive",
        "fold", "crush", "bit", "sat", "duck", "widener", "pan", "tremolo", "vibrato"
    });
}

std::string derive_type_id_from_so_path(const std::filesystem::path& p) {
    std::string stem = p.stem().string();
    if (stem.rfind("lib", 0) == 0 && stem.size() > 3) {
        stem = stem.substr(3);
    }
    return stem;
}

std::size_t scan_modules_recursive(const std::string& root_dir, std::string* out_err) {
    namespace fs = std::filesystem;
    std::size_t registered = 0;

    std::error_code ec;
    if (!fs::exists(root_dir, ec) || !fs::is_directory(root_dir, ec)) {
        if (out_err) *out_err = "Verzeichnis nicht gefunden: " + root_dir;
        return 0;
    }

    std::vector<fs::path> raw_so;
    for (fs::recursive_directory_iterator it(root_dir, fs::directory_options::skip_permission_denied, ec), end;
         it != end; it.increment(ec)) {
        if (ec) {
            ec.clear();
            continue;
        }
        if (it->is_regular_file(ec) && it->path().extension() == ".so") {
            const fs::path canon = fs::weakly_canonical(it->path(), ec);
            raw_so.push_back(ec ? it->path() : canon);
            ec.clear();
        }
    }

    // Eindeutige kanonische Pfade herstellen
    std::sort(raw_so.begin(), raw_so.end());
    raw_so.erase(std::unique(raw_so.begin(), raw_so.end()), raw_so.end());

    auto path_priority = [](const fs::path& p) -> int {
        const std::string s = p.generic_string();
        if (s.find("/bin/linux_x86_64/") != std::string::npos) return 0;
        if (s.find("/bin/") != std::string::npos) return 1;
        return 2;
    };

    // Bevorzugte Pfade (bin/linux_x86_64) zuerst, danach deterministisch nach Pfad
    std::sort(raw_so.begin(), raw_so.end(), [&](const fs::path& a, const fs::path& b) {
        const int pa = path_priority(a);
        const int pb = path_priority(b);
        if (pa != pb) return pa < pb;
        return a.generic_string() < b.generic_string();
    });

    std::vector<std::string> seen_types;
    seen_types.reserve(raw_so.size());

    for (const auto& so_path : raw_so) {
        const std::string type_id = derive_type_id_from_so_path(so_path);
        if (type_id.empty()) continue;
        if (std::find(seen_types.begin(), seen_types.end(), type_id) != seen_types.end()) {
            continue;
        }
        seen_types.push_back(type_id);
        DspRegistry::instance().register_shared_library(type_id, so_path.string(), nullptr);
        ++registered;
    }

    return registered;
}
void partition_dsp_types(const std::vector<std::string>& all_types,
                         std::vector<std::string>& out_synths,
                         std::vector<std::string>& out_effects) {
    out_synths.clear();
    out_effects.clear();
    for (const auto& t : all_types) {
        if (is_effect_type_id(t)) {
            out_effects.push_back(t);
        } else {
            out_synths.push_back(t);
        }
    }
    std::sort(out_synths.begin(), out_synths.end());
    std::sort(out_effects.begin(), out_effects.end());
    if (out_synths.empty() && out_effects.empty() && !all_types.empty()) {
        out_synths = all_types;
    }
}

std::unique_ptr<DspModule> instantiate_prepared_module(const std::string& type_id,
                                                       double sample_rate,
                                                       int block_size,
                                                       std::string* out_err) {
    auto mod = DspRegistry::instance().create(type_id);
    if (!mod) {
        if (out_err) *out_err = "Unbekannter DSP-Typ: " + type_id;
        return nullptr;
    }
    if (auto* adapter = dynamic_cast<SynapsDspAdapter*>(mod.get())) {
        if (!adapter->is_loaded()) {
            if (out_err) *out_err = "Shared Object fuer '" + type_id + "' nicht geladen";
            return nullptr;
        }
    }
    mod->prepare(sample_rate, block_size);
    mod->reset();
    return mod;
}

const MidiLoop* find_loop_by_id(const Mixer& mixer, const std::string& loop_id) {
    const auto& loops_map = mixer.loops();
    const auto it = loops_map.find(loop_id);
    if (it == loops_map.end()) return nullptr;
    return &it->second;
}

Track* find_track_by_id(Mixer& mixer, const std::string& track_id, int* out_idx = nullptr) {
    auto& tracks = mixer.tracks();
    for (int i = 0; i < static_cast<int>(tracks.size()); ++i) {
        if (tracks[i] && tracks[i]->id() == track_id) {
            if (out_idx) *out_idx = i;
            return tracks[i].get();
        }
    }
    return nullptr;
}

double estimate_project_beats(const Mixer& mixer) {
    double max_beat = 64.0;
    for (const auto& trk_ptr : mixer.tracks()) {
        if (!trk_ptr) continue;
        for (const auto& clip : trk_ptr->clips()) {
            max_beat = std::max(max_beat, clip.start_beat + clip.length_beats);
        }
    }
    return max_beat;
}

void tune_module_for_role(DspModule* mod, bool is_kick_track) {
    if (!mod) return;
    const auto params = mod->get_all_params();
    auto set_if_present = [&](const char* key, float val) {
        if (params.find(key) != params.end()) {
            mod->set_param(key, val);
        }
    };
    if (is_kick_track) {
        set_if_present("decay", 0.28f);
        set_if_present("pitch_decay", 0.22f);
        set_if_present("punch", 0.72f);
        set_if_present("drive", 0.25f);
        set_if_present("tone", 0.45f);
        set_if_present("gain", 0.90f);
    } else {
        set_if_present("decay", 0.35f);
        set_if_present("gain", 0.75f);
    }
}

MidiLoop build_preset_loop(const std::string& id, const std::string& name, int preset_idx) {
    MidiLoop lp;
    lp.id = id;
    lp.name = name;
    lp.length_beats = 4.0;

    if (preset_idx == 0) {
        const uint8_t vels[4] = {124, 112, 120, 114};
        for (int b = 0; b < 4; ++b) {
            MidiNote n{};
            n.start_beat = static_cast<double>(b);
            n.length_beats = 0.45;
            n.note = 36;
            n.velocity = vels[b];
            lp.notes.push_back(n);
        }
    } else if (preset_idx == 1) {
        const uint8_t notes[8] = {36, 48, 36, 43, 36, 48, 41, 46};
        for (int s = 0; s < 8; ++s) {
            MidiNote n{};
            n.start_beat = static_cast<double>(s) * 0.5;
            n.length_beats = 0.30;
            n.note = notes[s];
            n.velocity = (s % 2 == 0) ? 112 : 84;
            lp.notes.push_back(n);
        }
    } else if (preset_idx == 2) {
        for (int b = 0; b < 4; ++b) {
            MidiNote n{};
            n.start_beat = static_cast<double>(b) + 0.5;
            n.length_beats = 0.20;
            n.note = 42;
            n.velocity = (b % 2 == 1) ? 105 : 88;
            lp.notes.push_back(n);
        }
    } else {
        const double starts[3] = {1.5, 2.5, 3.5};
        const uint8_t chord_notes[3] = {48, 51, 55};
        for (int i = 0; i < 3; ++i) {
            MidiNote n{};
            n.start_beat = starts[i];
            n.length_beats = 0.40;
            n.note = chord_notes[i];
            n.velocity = 102;
            lp.notes.push_back(n);
        }
    }
    return lp;
}

void apply_loop_formula(MidiLoop& lp,
                        int formula_idx,
                        int semitone_shift,
                        int vel_start,
                        int vel_end) {
    if (lp.notes.empty() || lp.length_beats <= 0.0) return;

    if (formula_idx == 0) {
        for (auto& n : lp.notes) {
            const int shifted = std::clamp(static_cast<int>(n.note) + semitone_shift, 0, 127);
            n.note = static_cast<uint8_t>(shifted);
        }
    } else if (formula_idx == 1) {
        const int pivot = static_cast<int>(lp.notes.front().note);
        for (auto& n : lp.notes) {
            const int inv = std::clamp(2 * pivot - static_cast<int>(n.note) + semitone_shift, 0, 127);
            n.note = static_cast<uint8_t>(inv);
        }
    } else if (formula_idx == 2) {
        for (auto& n : lp.notes) {
            const double end_rel = n.start_beat + std::max(0.05, n.length_beats);
            const double new_start = std::clamp(lp.length_beats - end_rel, 0.0, std::max(0.0, lp.length_beats - 0.05));
            n.start_beat = new_start;
            if (semitone_shift != 0) {
                n.note = static_cast<uint8_t>(std::clamp(static_cast<int>(n.note) + semitone_shift, 0, 127));
            }
        }
        std::sort(lp.notes.begin(), lp.notes.end(), [](const MidiNote& a, const MidiNote& b) {
            return a.start_beat < b.start_beat;
        });
    } else if (formula_idx == 3) {
        const int v0 = std::clamp(vel_start, 1, 127);
        const int v1 = std::clamp(vel_end, 1, 127);
        const std::size_t cnt = lp.notes.size();
        for (std::size_t i = 0; i < cnt; ++i) {
            const double t = (cnt > 1) ? static_cast<double>(i) / static_cast<double>(cnt - 1) : 0.0;
            const double v = static_cast<double>(v0) + (static_cast<double>(v1) - static_cast<double>(v0)) * t;
            lp.notes[i].velocity = static_cast<uint8_t>(std::clamp<int>(static_cast<int>(std::llround(v)), 1, 127));
        }
    } else if (formula_idx == 4) {
        std::vector<MidiNote> expanded;
        expanded.reserve(lp.notes.size() * 2);
        for (const auto& n : lp.notes) {
            const double half_len = std::max(0.05, n.length_beats * 0.5);
            MidiNote n1 = n;
            n1.length_beats = half_len;
            MidiNote n2 = n;
            n2.start_beat = n.start_beat + half_len;
            n2.length_beats = half_len;
            n2.velocity = static_cast<uint8_t>(std::max<int>(1, (static_cast<int>(n.velocity) * 85) / 100));
            if (n2.start_beat < lp.length_beats) {
                expanded.push_back(n1);
                expanded.push_back(n2);
            } else {
                expanded.push_back(n1);
            }
        }
        lp.notes = std::move(expanded);
    }
}

std::unique_ptr<DspModule> create_synth_or_fallback_vec(
    const std::vector<std::string>& synth_types,
    const std::vector<std::string>& preferred_ids,
    bool drum_role) {
    for (const auto& pref : preferred_ids) {
        if (std::find(synth_types.begin(), synth_types.end(), pref) != synth_types.end()) {
            auto m = DspRegistry::instance().create(pref);
            if (m) {
                tune_module_for_role(m.get(), drum_role);
                return m;
            }
        }
    }
    for (const auto& st : synth_types) {
        if (st == "test_tone") continue;
        auto m = DspRegistry::instance().create(st);
        if (m) {
            tune_module_for_role(m.get(), drum_role);
            return m;
        }
    }
    auto fb = DspRegistry::instance().create("test_tone");
    if (fb) {
        tune_module_for_role(fb.get(), drum_role);
    }
    return fb;
}

std::unique_ptr<DspModule> create_synth_or_fallback(
    const std::vector<std::string>& synth_types,
    std::initializer_list<const char*> preferred_ids,
    bool drum_role) {
    return create_synth_or_fallback_vec(
        synth_types,
        std::vector<std::string>(preferred_ids.begin(), preferred_ids.end()),
        drum_role);
}

void build_demo_project(Mixer& mixer) {
    mixer.configure(130.0, 48000.0, kBlockSize, kChannels);
    mixer.set_master_gain(0.85f);

    MidiLoop kick_loop = build_preset_loop("loop_deep_kick_44", "Deep Techno 4/4 Kick", 0);
    mixer.add_loop(kick_loop);

    MidiLoop lp;
    lp.id = "loop_kick_44";
    lp.name = "4/4 Kick + Arp";
    lp.length_beats = 4.0;

    const uint8_t pattern_notes[8] = {36, 48, 36, 55, 36, 48, 38, 51};
    for (int step = 0; step < 8; ++step) {
        MidiNote n{};
        n.start_beat = static_cast<double>(step) * 0.5;
        n.length_beats = 0.35;
        n.note = pattern_notes[step];
        n.velocity = (step % 2 == 0) ? 115 : 85;
        lp.notes.push_back(n);
    }
    mixer.add_loop(lp);

    Track& kick_trk = mixer.add_track("trk_kick", "Deep Kick");
    auto kick_mod = DspRegistry::instance().create("deep_kick");
    if (!kick_mod) {
        kick_mod = DspRegistry::instance().create("test_tone");
    }
    if (kick_mod) {
        tune_module_for_role(kick_mod.get(), true);
        kick_trk.set_sound_module(std::move(kick_mod));
    }

    TimelineClip kc1{};
    kc1.id = "kick_clip_1";
    kc1.loop_id = "loop_deep_kick_44";
    kc1.start_beat = 0.0;
    kc1.length_beats = 4.0;
    kc1.loop_offset_beats = 0.0;

    TimelineClip kc2 = kc1;
    kc2.id = "kick_clip_2";
    kc2.start_beat = 4.0;
    kick_trk.set_clips({kc1, kc2});
    kick_trk.set_gain(0.95f);

    Track& trk = mixer.add_track("trk_1", "Synth / Drum 2");
    const std::vector<std::string> demo_avail_types = DspRegistry::instance().available_types();
    auto mod = create_synth_or_fallback_vec(
        demo_avail_types,
        {"dub_chord", "spacedrone", "dark_pad_drone", "cymatics", "resonator"},
        false);
    if (mod) {
        trk.set_sound_module(std::move(mod));
    }

    TimelineClip c1{};
    c1.id = "clip_1";
    c1.loop_id = "loop_kick_44";
    c1.start_beat = 0.0;
    c1.length_beats = 4.0;
    c1.loop_offset_beats = 0.0;

    TimelineClip c2 = c1;
    c2.id = "clip_2";
    c2.start_beat = 4.0;

    trk.set_clips({c1, c2});

    std::vector<MidiLoop> expanded_loops;
    for (const auto& kv : mixer.loops()) {
        MidiLoop lp_copy = kv.second;
        if (lp_copy.length_beats > 0.0) {
            std::vector<MidiNote> base_notes = lp_copy.notes;
            std::vector<MidiNote> full_notes;
            const int reps = static_cast<int>(std::ceil(64.0 / lp_copy.length_beats));
            for (int r = 0; r < reps; ++r) {
                const double shift = static_cast<double>(r) * lp_copy.length_beats;
                for (auto n : base_notes) {
                    n.start_beat += shift;
                    if (n.start_beat < 64.0) {
                        n.length_beats = std::min(n.length_beats, 64.0 - n.start_beat);
                        full_notes.push_back(n);
                    }
                }
            }
            lp_copy.notes = std::move(full_notes);
            lp_copy.length_beats = 64.0;
        }
        expanded_loops.push_back(std::move(lp_copy));
    }
    for (auto& elp : expanded_loops) {
        mixer.add_loop(elp);
    }

    auto stretch_track_to_64 = [](Track& t_ref) {
        auto cs = t_ref.clips();
        if (!cs.empty()) {
            cs[0].start_beat = 0.0;
            cs[0].length_beats = 64.0;
            cs[0].loop_offset_beats = 0.0;
            cs.resize(1);
            t_ref.set_clips(cs);
        }
    };
    stretch_track_to_64(kick_trk);
    stretch_track_to_64(trk);

    auto add_deep_drum_lane = [&](const std::string& tid, const std::string& tname,
                                  const std::string& lid, int preset_idx,
                                  int step_mod, int note_pitch, float gain_val) {
        MidiLoop dlp = build_preset_loop(lid, tname + " 4x16", preset_idx);
        dlp.length_beats = 64.0;
        dlp.notes.clear();
        for (int step = 0; step < 256; ++step) {
            if ((step % step_mod) == 0) {
                MidiNote mn{};
                mn.note = static_cast<uint8_t>(note_pitch);
                mn.velocity = static_cast<uint8_t>((step % (step_mod * 4) == 0) ? 112 : 84);
                mn.start_beat = static_cast<double>(step) * 0.25;
                mn.length_beats = 0.125;
                dlp.notes.push_back(mn);
            }
        }
        mixer.add_loop(dlp);

        Track& new_t = mixer.add_track(tid, tname);
        const std::vector<std::string> avail_types = DspRegistry::instance().available_types();
        std::vector<std::string> drum_prefs;
        if (tid.find("hat") != std::string::npos) {
            drum_prefs = {"deep_hat", "metal_perc", "techno_drum", "deep_perc"};
        } else if (tid.find("snare") != std::string::npos) {
            drum_prefs = {"deep_snare", "techno_drum", "deep_perc", "metal_perc"};
        } else if (tid.find("perc") != std::string::npos) {
            drum_prefs = {"deep_perc", "metal_perc", "techno_drum", "deep_hat"};
        } else {
            drum_prefs = {"techno_drum", "deep_perc", "deep_hat", "deep_snare"};
        }
        auto m_ptr = create_synth_or_fallback_vec(avail_types, drum_prefs, true);
        if (m_ptr) {
            tune_module_for_role(m_ptr.get(), true);
            new_t.set_sound_module(std::move(m_ptr));
        }
        TimelineClip dc{};
        dc.id = tid + "_clip_64";
        dc.loop_id = lid;
        dc.start_beat = 0.0;
        dc.length_beats = 64.0;
        dc.loop_offset_beats = 0.0;
        new_t.set_clips({dc});
        new_t.set_gain(gain_val);
    };

    add_deep_drum_lane("trk_hihats", "Hi-Hats", "loop_deep_hihats_64", 2, 2, 72, 0.62f);
    add_deep_drum_lane("trk_snare",  "Snare",   "loop_deep_snare_64",  3, 8, 41, 0.72f);
    add_deep_drum_lane("trk_perc",   "Perc",    "loop_deep_perc_64",   1, 3, 60, 0.65f);

    auto& all_t = mixer.tracks();
    if (all_t.size() >= 5) {
        auto perc_u   = std::move(all_t[all_t.size() - 1]);
        auto snare_u  = std::move(all_t[all_t.size() - 2]);
        auto hihats_u = std::move(all_t[all_t.size() - 3]);
        all_t.erase(all_t.end() - 3, all_t.end());
        all_t.insert(all_t.begin() + 1, std::move(perc_u));
        all_t.insert(all_t.begin() + 1, std::move(snare_u));
        all_t.insert(all_t.begin() + 1, std::move(hihats_u));
    }
}

bool export_project_wav(Mixer& mixer, double beats, const std::string& out_wav) {
    mixer.configure(mixer.bpm(), mixer.sample_rate(), kBlockSize, kChannels);
    mixer.reset(0.0);

    std::size_t total_frames = 0;
    const std::vector<float> audio = mixer.render_beats(beats, &total_frames);
    if (audio.empty() || total_frames == 0) return false;
    return write_wav_pcm16(out_wav, audio.data(), total_frames, kChannels, static_cast<int>(mixer.sample_rate()));
}

void sdl_audio_callback(void* userdata, Uint8* stream, int len_bytes) {
    auto* st = static_cast<AudioEngineState*>(userdata);
    float* out = reinterpret_cast<float*>(stream);
    const int total_samples = len_bytes / static_cast<int>(sizeof(float));
    const int total_frames = total_samples / kChannels;

    if (!st || !out || total_frames <= 0) {
        if (out && total_samples > 0) {
            std::memset(out, 0, static_cast<std::size_t>(total_samples) * sizeof(float));
        }
        return;
    }

    std::lock_guard<std::mutex> lock(st->mtx);
    if (!st->playing || !st->mixer) {
        std::memset(out, 0, static_cast<std::size_t>(total_frames) * kChannels * sizeof(float));
        return;
    }

    const double bpm = (st->mixer->bpm() > 1.0) ? st->mixer->bpm() : 130.0;
    const double sr = (st->sample_rate > 1000.0) ? st->sample_rate : 48000.0;
    const double spb = (sr * 60.0) / bpm;
    const std::size_t total_frames_loop = static_cast<std::size_t>(
        std::max<long long>(1LL, std::llround((st->total_beats * 60.0 / bpm) * sr)));
    const bool use_region = st->loop_enabled && (st->loop_end_beat > st->loop_start_beat + 1e-6);
    const std::size_t reg_start = use_region
        ? static_cast<std::size_t>(std::max<long long>(0LL, std::llround(st->loop_start_beat * spb))) : 0;
    const std::size_t reg_end = use_region
        ? std::min(total_frames_loop, static_cast<std::size_t>(std::llround(st->loop_end_beat * spb))) : total_frames_loop;
const std::size_t active_end = use_region ? ((reg_end > reg_start) ? reg_end : total_frames_loop) : total_frames_loop;
      st->mixer->set_loop_region(st->loop_enabled, st->loop_start_beat, st->loop_end_beat);

      int written_frames = 0;
      while (written_frames < total_frames) {
          if (use_region && st->sample_cursor >= active_end) {
              st->sample_cursor = reg_start;
              st->global_sample = 0;
              st->playhead_beat = st->loop_start_beat;
              st->mixer->reset(st->loop_start_beat);
          } else if (st->sample_cursor >= total_frames_loop) {
              st->sample_cursor = 0;
              st->global_sample = 0;
              st->playhead_beat = 0.0;
              st->mixer->reset(0.0);
          }

          const std::size_t rem_loop = active_end - st->sample_cursor;
        const int chunk_frames = static_cast<int>(std::min<std::size_t>({
            static_cast<std::size_t>(kBlockSize),
            static_cast<std::size_t>(total_frames - written_frames),
            rem_loop
        }));

        float* dst = out + static_cast<std::size_t>(written_frames) * kChannels;
        st->mixer->render_block(st->global_sample, chunk_frames, dst);

        st->global_sample += static_cast<std::size_t>(chunk_frames);
        st->sample_cursor += static_cast<std::size_t>(chunk_frames);
        st->playhead_beat = (static_cast<double>(st->sample_cursor) / sr) * (bpm / 60.0);
        written_frames += chunk_frames;
    }
}

void draw_clip_notes_imgui(ImDrawList* draw_list,
                          ImVec2 clip_min,
                          ImVec2 clip_max,
                          const TimelineClip& clip,
                          const MidiLoop& loop,
                          float px_per_beat) {
    if (loop.notes.empty()) {
        if (clip.length_beats <= 0.0 || px_per_beat <= 0.0f) return;
        draw_list->PushClipRect(clip_min, clip_max, true);
        const float mid_y = 0.5f * (clip_min.y + clip_max.y);
        const float tick_h = std::clamp((clip_max.y - clip_min.y) * 0.35f, 4.0f, 14.0f);
        const double beat_step = 1.0;
        const double start_beat = std::floor(clip.loop_offset_beats / beat_step) * beat_step;
        for (double b = start_beat; b < clip.loop_offset_beats + clip.length_beats; b += beat_step) {
            const float rel = static_cast<float>(b - clip.loop_offset_beats);
            if (rel < 0.0f) continue;
            const float x = clip_min.x + rel * px_per_beat;
            const bool is_bar = (static_cast<long long>(std::llround(b)) % 4) == 0;
            draw_list->AddRectFilled(
                ImVec2(x, mid_y - tick_h * 0.5f),
                ImVec2(x + (is_bar ? 4.0f : 2.5f), mid_y + tick_h * 0.5f),
                is_bar ? IM_COL32(120, 210, 255, 220) : IM_COL32(120, 210, 255, 130),
                1.0f);
        }
        draw_list->PopClipRect();
        return;
    }

    uint8_t min_note = 127;
    uint8_t max_note = 0;
    for (const auto& n : loop.notes) {
        min_note = std::min(min_note, n.note);
        max_note = std::max(max_note, n.note);
    }
    if (min_note == max_note) {
        min_note = (min_note >= 6) ? static_cast<uint8_t>(min_note - 6) : 0;
        max_note = (max_note <= 121) ? static_cast<uint8_t>(max_note + 6) : 127;
    }
    const float note_span = std::max(1.0f, static_cast<float>(max_note - min_note) + 1.0f);

    draw_list->PushClipRect(clip_min, clip_max, true);
    const float inner_top = clip_min.y + 4.0f;
    const float inner_h = std::max(4.0f, (clip_max.y - clip_min.y) - 8.0f);
    const float note_h = std::clamp(inner_h / 10.0f, 3.0f, 8.0f);

    for (const auto& n : loop.notes) {
        const float rel_beat = static_cast<float>(n.start_beat - clip.loop_offset_beats);
        if (rel_beat + static_cast<float>(n.length_beats) < 0.0f ||
            rel_beat > static_cast<float>(clip.length_beats)) {
            continue;
        }
        const float nx = clip_min.x + rel_beat * px_per_beat;
        const float nw = std::max(2.0f, static_cast<float>(n.length_beats) * px_per_beat - 1.0f);
        const float pitch_norm = std::clamp(
            (static_cast<float>(n.note) - static_cast<float>(min_note)) / note_span, 0.0f, 1.0f);
        const float ny = inner_top + (1.0f - pitch_norm) * std::max(1.0f, inner_h - note_h);

        const int bright = std::clamp(130 + (static_cast<int>(n.velocity) * 125) / 127, 130, 255);
        draw_list->AddRectFilled(
            ImVec2(nx, ny),
            ImVec2(nx + nw, ny + note_h),
            IM_COL32(250, bright, 90, 255),
            1.5f);
    }
    draw_list->PopClipRect();
}

double snap_beat_value(double val, int snap_mode) {
    // 0: 1/1 Beat (1.0), 1: 1/2 Beat (0.5), 2: 1/4 Beat (0.25), 3: 1/8 Beat (0.125), 4: Frei (0.0)
    double step = 0.25;
    if (snap_mode == 0) step = 1.0;
    else if (snap_mode == 1) step = 0.5;
    else if (snap_mode == 2) step = 0.25;
    else if (snap_mode == 3) step = 0.125;
    else return val;
    return std::round(val / step) * step;
}

void draw_module_param_sliders(DspModule* mod,
                               AudioEngineState& audio_state,
                               const std::string& module_name = {},
                               const std::string& role = "unknown",
                               const std::string& take_id = "take_live") {
    if (!mod) return;
    const auto params = mod->get_all_params();
    if (params.empty()) {
        ImGui::TextDisabled("Keine Parameter (get_all_params leer)");
        return;
    }
    static std::unordered_map<std::string, float> drag_start_vals;
    const std::string eff_module = module_name.empty() ? mod->type_id() : module_name;
    std::map<std::string, float> sorted_params(params.begin(), params.end());
    for (auto& kv : sorted_params) {
        const float old_val = kv.second;
        float val = old_val;
        const std::string key = reinterpret_cast<uintptr_t>(mod) ? (std::to_string(reinterpret_cast<uintptr_t>(mod)) + ":" + kv.first) : kv.first;
        if (ImGui::SliderFloat(kv.first.c_str(), &val, 0.0f, 1.0f, "%.3f")) {
            std::lock_guard<std::mutex> lock(audio_state.mtx);
            mod->set_param(kv.first, val);
        }
        if (ImGui::IsItemActivated()) {
            drag_start_vals[key] = old_val;
        }
        if (ImGui::IsItemDeactivatedAfterEdit()) {
            auto it = drag_start_vals.find(key);
            const float base = (it != drag_start_vals.end()) ? it->second : old_val;
            const double delta = static_cast<double>(val - base);
            if (std::abs(delta) > 1e-6) {
                append_param_delta_outbox(take_id, role, eff_module, kv.first, delta);
            }
            if (it != drag_start_vals.end()) drag_start_vals.erase(it);
        }
    }
}

} // namespace

// --- Synapsen-Netzwerk Theme & Vertikaler Fader Helper ---
static void apply_synapse_space_theme() {
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 10.0f;
    st.ChildRounding = 8.0f;
    st.FrameRounding = 6.0f;
    st.GrabRounding = 6.0f;
    st.PopupRounding = 8.0f;
    st.ScrollbarRounding = 8.0f;
    st.WindowBorderSize = 1.0f;
    st.FrameBorderSize = 1.0f;
    st.WindowPadding = ImVec2(12.0f, 10.0f);
    st.FramePadding = ImVec2(8.0f, 5.0f);
    st.ItemSpacing = ImVec2(8.0f, 7.0f);

    ImVec4* c = st.Colors;
    c[ImGuiCol_WindowBg]         = ImVec4(0.045f, 0.055f, 0.080f, 0.96f);
    c[ImGuiCol_ChildBg]          = ImVec4(0.060f, 0.075f, 0.110f, 0.92f);
    c[ImGuiCol_PopupBg]          = ImVec4(0.055f, 0.068f, 0.100f, 0.98f);
    c[ImGuiCol_Border]           = ImVec4(0.18f, 0.42f, 0.56f, 0.45f);
    c[ImGuiCol_TitleBg]          = ImVec4(0.06f, 0.08f, 0.13f, 0.98f);
    c[ImGuiCol_TitleBgActive]    = ImVec4(0.10f, 0.18f, 0.28f, 1.00f);
    c[ImGuiCol_FrameBg]          = ImVec4(0.09f, 0.12f, 0.18f, 0.95f);
    c[ImGuiCol_FrameBgHovered]   = ImVec4(0.14f, 0.22f, 0.32f, 0.98f);
    c[ImGuiCol_FrameBgActive]    = ImVec4(0.18f, 0.32f, 0.46f, 1.00f);
    c[ImGuiCol_Button]           = ImVec4(0.10f, 0.17f, 0.26f, 0.95f);
    c[ImGuiCol_ButtonHovered]    = ImVec4(0.16f, 0.36f, 0.52f, 1.00f);
    c[ImGuiCol_ButtonActive]     = ImVec4(0.24f, 0.58f, 0.78f, 1.00f);
    c[ImGuiCol_Header]           = ImVec4(0.14f, 0.24f, 0.38f, 0.85f);
    c[ImGuiCol_HeaderHovered]    = ImVec4(0.20f, 0.42f, 0.62f, 0.95f);
    c[ImGuiCol_HeaderActive]     = ImVec4(0.28f, 0.60f, 0.84f, 1.00f);
    c[ImGuiCol_SliderGrab]       = ImVec4(0.24f, 0.82f, 0.92f, 0.95f);
    c[ImGuiCol_SliderGrabActive] = ImVec4(0.62f, 0.38f, 0.96f, 1.00f);
    c[ImGuiCol_CheckMark]        = ImVec4(0.28f, 0.90f, 0.84f, 1.00f);
    c[ImGuiCol_Separator]        = ImVec4(0.22f, 0.48f, 0.68f, 0.35f);
    ImGui::GetIO().FontGlobalScale = 1.15f;
}

static void draw_synapse_web_backdrop(ImDrawList* dl, ImVec2 p_min, ImVec2 p_max, double time_sec) {
    struct Soma { float nx, ny, phase, speed, radius; bool violet; };
    static const Soma kSomas[] = {
        {0.10f, 0.18f, 0.0f, 0.55f, 9.0f, false},
        {0.27f, 0.36f, 1.2f, 0.68f, 7.5f, true},
        {0.46f, 0.15f, 2.3f, 0.48f, 8.5f, false},
        {0.68f, 0.27f, 0.8f, 0.62f, 10.0f, true},
        {0.89f, 0.17f, 1.9f, 0.52f, 8.0f, false},
        {0.14f, 0.68f, 2.7f, 0.60f, 9.5f, true},
        {0.34f, 0.83f, 1.5f, 0.50f, 8.0f, false},
        {0.58f, 0.74f, 0.5f, 0.72f, 10.5f, false},
        {0.81f, 0.66f, 2.1f, 0.58f, 8.5f, true},
        {0.93f, 0.84f, 3.1f, 0.46f, 7.0f, false}
    };
    const int n_cnt = static_cast<int>(sizeof(kSomas) / sizeof(kSomas[0]));
    ImVec2 pts[10];
    const float w = std::max(1.0f, p_max.x - p_min.x);
    const float h = std::max(1.0f, p_max.y - p_min.y);
    const float t = static_cast<float>(time_sec);

    for (int i = 0; i < n_cnt; ++i) {
        const float dx = std::sin(t * kSomas[i].speed + kSomas[i].phase) * 16.0f;
        const float dy = std::cos(t * kSomas[i].speed * 0.82f + kSomas[i].phase) * 13.0f;
        pts[i] = ImVec2(p_min.x + kSomas[i].nx * w + dx, p_min.y + kSomas[i].ny * h + dy);
    }

    // Synaptische Verbindungen (organische Bezier-Axone/Dendriten) + Signal-Impulse
    for (int i = 0; i < n_cnt; ++i) {
        for (int j = i + 1; j < n_cnt; ++j) {
            const float dist = std::hypot(pts[i].x - pts[j].x, pts[i].y - pts[j].y);
            if (dist < 430.0f) {
                const float strength = 1.0f - (dist / 430.0f);
                const float mx = (pts[i].x + pts[j].x) * 0.5f;
                const float my = (pts[i].y + pts[j].y) * 0.5f;
                const float nx = -(pts[j].y - pts[i].y) / std::max(1.0f, dist);
                const float ny =  (pts[j].x - pts[i].x) / std::max(1.0f, dist);
                const float bend = std::sin(t * 0.9f + kSomas[i].phase + kSomas[j].phase) * 28.0f;

                const ImVec2 cp1(pts[i].x + (mx - pts[i].x) * 0.6f + nx * bend,
                                 pts[i].y + (my - pts[i].y) * 0.6f + ny * bend);
                const ImVec2 cp2(pts[j].x + (mx - pts[j].x) * 0.6f - nx * bend,
                                 pts[j].y + (my - pts[j].y) * 0.6f - ny * bend);

                const int base_a = static_cast<int>(strength * 68.0f);
                const ImU32 axon_col = kSomas[i].violet
                    ? IM_COL32(158, 96, 255, base_a)
                    : IM_COL32(46, 214, 238, base_a);
                dl->AddBezierCubic(pts[i], cp1, cp2, pts[j], axon_col, 1.35f, 24);

                // Synaptischer Impuls wandert entlang der Kurve
                const float u = std::fmod(t * (0.28f + 0.12f * (i % 3)) + kSomas[j].phase * 0.25f, 1.0f);
                const float inv_u = 1.0f - u;
                const float b0 = inv_u * inv_u * inv_u;
                const float b1 = 3.0f * inv_u * inv_u * u;
                const float b2 = 3.0f * inv_u * u * u;
                const float b3 = u * u * u;
                const float px = b0 * pts[i].x + b1 * cp1.x + b2 * cp2.x + b3 * pts[j].x;
                const float py = b0 * pts[i].y + b1 * cp1.y + b2 * cp2.y + b3 * pts[j].y;
                const int imp_a = static_cast<int>(strength * 185.0f);
                dl->AddCircleFilled(ImVec2(px, py), 2.4f, IM_COL32(140, 245, 255, imp_a));
            }
        }
    }

    // Neuronen-Soma + feine Dendriten-Spitzen + Glow
    for (int i = 0; i < n_cnt; ++i) {
        const float pulse = 0.5f + 0.5f * std::sin(t * 2.2f + kSomas[i].phase);
        const float r = kSomas[i].radius + pulse * 1.8f;

        // Kurze Dendriten-Auslaeufer am Soma
        for (int d = 0; d < 4; ++d) {
            const float ang = kSomas[i].phase + d * 1.5708f + std::sin(t * 0.6f + i) * 0.25f;
            const ImVec2 d_tip(pts[i].x + std::cos(ang) * (r + 14.0f),
                               pts[i].y + std::sin(ang) * (r + 14.0f));
            const ImU32 dend_col = kSomas[i].violet
                ? IM_COL32(166, 104, 255, 65)
                : IM_COL32(56, 224, 240, 65);
            dl->AddLine(pts[i], d_tip, dend_col, 1.1f);
            dl->AddCircleFilled(d_tip, 1.7f, dend_col);
        }

        const ImU32 halo_col = kSomas[i].violet
            ? IM_COL32(150, 88, 255, static_cast<int>(26 + pulse * 26))
            : IM_COL32(42, 212, 238, static_cast<int>(28 + pulse * 28));
        const ImU32 core_col = kSomas[i].violet
            ? IM_COL32(186, 136, 255, static_cast<int>(135 + pulse * 85))
            : IM_COL32(96, 236, 252, static_cast<int>(140 + pulse * 85));

        dl->AddCircleFilled(pts[i], r * 2.3f, halo_col);
        dl->AddCircleFilled(pts[i], r * 0.68f, core_col);
        dl->AddCircle(pts[i], r, IM_COL32(215, 248, 255, static_cast<int>(85 + pulse * 70)), 20, 1.2f);
    }
}

static bool draw_vertical_fader(const char* id_str, float* val, float v_min, float v_max,
                                float height, ImU32 accent_col, bool muted) {
    ImGui::PushID(id_str);
    const float width = 34.0f;
    ImVec2 pos = ImGui::GetCursorScreenPos();
    ImGui::InvisibleButton("##vfader", ImVec2(width, height));
    const bool hovered = ImGui::IsItemHovered();
    const bool active  = ImGui::IsItemActive();

    bool changed = false;
    if (active && ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
        const float pad = 10.0f;
        const float usable_h = std::max(1.0f, height - 2.0f * pad);
        const float my = ImGui::GetIO().MousePos.y;
        const float norm = std::clamp(1.0f - ((my - (pos.y + pad)) / usable_h), 0.0f, 1.0f);
        const float new_v = v_min + norm * (v_max - v_min);
        if (std::fabs(new_v - *val) > 1e-5f) {
            *val = new_v;
            changed = true;
        }
    }
    if (hovered && std::fabs(ImGui::GetIO().MouseWheel) > 0.0f) {
        const float step = (v_max - v_min) * 0.03f * ImGui::GetIO().MouseWheel;
        *val = std::clamp(*val + step, v_min, v_max);
        changed = true;
    }

    ImDrawList* dl = ImGui::GetWindowDrawList();
    const float pad = 10.0f;
    const float usable_h = std::max(1.0f, height - 2.0f * pad);
    const float norm = std::clamp((*val - v_min) / std::max(1e-6f, v_max - v_min), 0.0f, 1.0f);
    const float cx = pos.x + width * 0.5f;
    const float cap_y = pos.y + pad + (1.0f - norm) * usable_h;

    // Strip-Gehaeuse
    dl->AddRectFilled(pos, ImVec2(pos.x + width, pos.y + height),
                      IM_COL32(14, 18, 28, 235), 6.0f);
    dl->AddRect(pos, ImVec2(pos.x + width, pos.y + height),
                active ? accent_col : IM_COL32(56, 98, 128, 140), 6.0f, 0, 1.0f);

    // Fader-Rille + aktiver Pegel-Strang
    const float slot_w = 5.0f;
    dl->AddRectFilled(ImVec2(cx - slot_w * 0.5f, pos.y + pad),
                      ImVec2(cx + slot_w * 0.5f, pos.y + pad + usable_h),
                      IM_COL32(8, 10, 16, 255), 2.5f);
    const ImU32 fill_col = muted ? IM_COL32(110, 118, 134, 130) : accent_col;
    dl->AddRectFilled(ImVec2(cx - slot_w * 0.5f, cap_y),
                      ImVec2(cx + slot_w * 0.5f, pos.y + pad + usable_h),
                      fill_col, 2.5f);

    // Unity-Markierung bei 1.0 falls im Bereich
    if (v_max > 1.0f && v_min < 1.0f) {
        const float u_norm = (1.0f - v_min) / (v_max - v_min);
        const float u_y = pos.y + pad + (1.0f - u_norm) * usable_h;
        dl->AddLine(ImVec2(pos.x + 5.0f, u_y), ImVec2(pos.x + width - 5.0f, u_y),
                    IM_COL32(220, 240, 255, 110), 1.0f);
    }

    // Fader-Kappe
    const float cap_h = 11.0f;
    dl->AddRectFilled(ImVec2(pos.x + 4.0f, cap_y - cap_h * 0.5f),
                      ImVec2(pos.x + width - 4.0f, cap_y + cap_h * 0.5f),
                      active ? IM_COL32(235, 248, 255, 255) : IM_COL32(46, 58, 78, 255), 3.0f);
    dl->AddRect(ImVec2(pos.x + 4.0f, cap_y - cap_h * 0.5f),
                ImVec2(pos.x + width - 4.0f, cap_y + cap_h * 0.5f),
                IM_COL32(120, 225, 248, 220), 3.0f, 0, 1.0f);
    dl->AddLine(ImVec2(pos.x + 7.0f, cap_y), ImVec2(pos.x + width - 7.0f, cap_y),
                accent_col, 1.5f);

    ImGui::PopID();
    return changed;
}

// --- Fenstergröße & Projekt-Speicher Helper ---
static void load_saved_window_size(int& w, int& h) {
    std::ifstream in("synapstrack_window.cfg");
    int sw = 0, sh = 0;
    if (in >> sw >> sh && sw >= 640 && sh >= 400 && sw <= 7680 && sh <= 4320) {
        w = sw;
        h = sh;
    }
}

static void save_window_size(SDL_Window* win) {
    if (!win) return;
    int w = 0, h = 0;
    SDL_GetWindowSize(win, &w, &h);
    if (w >= 640 && h >= 400) {
        std::ofstream out("synapstrack_window.cfg", std::ios::trunc);
        if (out) out << w << " " << h << "\n";
    }
}

static bool export_project_summary(const Mixer& mixer, const std::string& path) {
    std::ofstream out(path, std::ios::trunc);
    if (!out) return false;
    out << "# SynapsTrack Project State\n";
    out << "bpm=" << mixer.bpm() << "\n";
    out << "master_gain=" << mixer.master_gain() << "\n";
    out << "loops=" << mixer.loops().size() << "\n";
    for (const auto& kv : mixer.loops()) {
        const MidiLoop& lp = kv.second;
        out << "loop id=" << lp.id << " name=\"" << lp.name << "\" len_beats=" << lp.length_beats
            << " notes=" << lp.notes.size() << "\n";
    }
    const auto& trks = mixer.tracks();
    out << "tracks=" << trks.size() << "\n";
    for (std::size_t i = 0; i < trks.size(); ++i) {
        const Track* t = trks[i].get();
        if (!t) continue;
        out << "track idx=" << i << " id=" << t->id() << " name=\"" << t->name()
            << "\" gain=" << t->gain() << " pan=" << t->pan()
            << " mute=" << (t->mute() ? 1 : 0) << " solo=" << (t->solo() ? 1 : 0)
            << " clips=" << t->clips().size() << "\n";
        for (const auto& c : t->clips()) {
            out << "  clip id=" << c.id << " loop=" << c.loop_id
                << " start=" << c.start_beat << " len=" << c.length_beats
                << " offset=" << c.loop_offset_beats << "\n";
        }
    }
    return true;
}

// --- Synth Module Preset Loader ---
struct SynthModulePreset {
    std::string label;
    std::string path;
    std::vector<std::pair<std::string, float>> params;
};

static std::vector<std::pair<std::string, float>> extract_json_numbers_in_params(const std::string& text) {
    std::vector<std::pair<std::string, float>> out;
    std::size_t pos = 0;
    while (pos < text.size()) {
        std::size_t p_idx = text.find("\"params\"", pos);
        if (p_idx == std::string::npos) break;
        std::size_t open_b = text.find('{', p_idx + 8);
        if (open_b == std::string::npos) break;
        int depth = 0;
        std::size_t i = open_b;
        while (i < text.size()) {
            char c = text[i];
            if (c == '{') ++depth;
            else if (c == '}') {
                --depth;
                if (depth == 0) break;
            } else if (c == '"') {
                std::size_t k_end = text.find('"', i + 1);
                if (k_end == std::string::npos) break;
                std::string key = text.substr(i + 1, k_end - (i + 1));
                std::size_t colon = text.find(':', k_end + 1);
                if (colon != std::string::npos) {
                    std::size_t v_start = colon + 1;
                    while (v_start < text.size() && std::isspace(static_cast<unsigned char>(text[v_start]))) {
                        ++v_start;
                    }
                    std::size_t v_end = v_start;
                    while (v_end < text.size() &&
                           (std::isdigit(static_cast<unsigned char>(text[v_end])) ||
                            text[v_end] == '-' || text[v_end] == '+' ||
                            text[v_end] == '.' || text[v_end] == 'e' || text[v_end] == 'E')) {
                        ++v_end;
                    }
                    if (v_end > v_start) {
                        try {
                            out.emplace_back(std::move(key), std::stof(text.substr(v_start, v_end - v_start)));
                        } catch (...) {
                        }
                    }
                    i = v_end;
                    continue;
                }
                i = k_end;
            }
            ++i;
        }
        pos = (i < text.size()) ? i + 1 : text.size();
    }
    return out;
}

static std::vector<SynthModulePreset> load_presets_for_module(const std::filesystem::path& dsp_root,
                                                              const std::string& mod_type) {
    std::vector<SynthModulePreset> result;
    std::error_code ec;
    std::vector<std::filesystem::path> search_dirs;
    const std::filesystem::path mod_preset_dir = dsp_root / "modules" / (mod_type + ".synapsdsp") / "presets";
    if (std::filesystem::exists(mod_preset_dir, ec) && std::filesystem::is_directory(mod_preset_dir, ec)) {
        search_dirs.push_back(mod_preset_dir);
    }
    const std::filesystem::path mod_dir = dsp_root / "modules" / (mod_type + ".synapsdsp");
    if (std::filesystem::exists(mod_dir, ec) && std::filesystem::is_directory(mod_dir, ec)) {
        search_dirs.push_back(mod_dir);
    }

    for (const auto& dir : search_dirs) {
        for (const auto& entry : std::filesystem::recursive_directory_iterator(dir, ec)) {
            if (ec) break;
            if (!entry.is_regular_file(ec)) continue;
            if (entry.path().extension() != ".json") continue;
            std::ifstream in(entry.path(), std::ios::binary);
            if (!in) continue;
            std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
            auto kv_list = extract_json_numbers_in_params(content);
            if (kv_list.empty()) continue;

            SynthModulePreset item;
            item.path = entry.path().string();
            item.label = std::filesystem::relative(entry.path(), dir, ec).string();
            if (item.label.empty()) item.label = entry.path().filename().string();
            item.params = std::move(kv_list);
            result.push_back(std::move(item));
        }
    }
    std::sort(result.begin(), result.end(), [](const SynthModulePreset& a, const SynthModulePreset& b) {
        return a.label < b.label;
    });
    return result;
}

std::vector<BrainNeighborTrack> collect_gui_neighbor_tracks(const Mixer& mixer, int steps_per_bar) {
    std::vector<BrainNeighborTrack> out;
    const int spb = std::max(1, steps_per_bar);
    const double beats_per_step = 4.0 / static_cast<double>(spb);
    const auto& trks = mixer.tracks();
    for (std::size_t idx = 0; idx < trks.size(); ++idx) {
        const auto& trk_ptr = trks[idx];
        if (!trk_ptr) continue;

        BrainNeighborTrack nt;
        nt.track_id = trk_ptr->id().empty() ? ("trk_" + std::to_string(idx)) : trk_ptr->id();
        const std::string low_id = to_lower_copy(nt.track_id);
        nt.role = (low_id.find("kick") != std::string::npos) ? "kick" : "groove";

        for (const auto& clip : trk_ptr->clips()) {
            const MidiLoop* lp = find_loop_by_id(mixer, clip.loop_id);
            if (!lp) continue;
            for (const auto& note : lp->notes) {
                const double rel_beat = std::max(0.0, note.start_beat - clip.loop_offset_beats);
                if (rel_beat >= clip.length_beats) continue;
                const double abs_beat = clip.start_beat + rel_beat;
                nt.active_steps.push_back(std::max(0, static_cast<int>(abs_beat / beats_per_step)));
                nt.midi_notes.push_back(static_cast<int>(note.note));
            }
        }

        std::sort(nt.active_steps.begin(), nt.active_steps.end());
        nt.active_steps.erase(std::unique(nt.active_steps.begin(), nt.active_steps.end()), nt.active_steps.end());
        std::sort(nt.midi_notes.begin(), nt.midi_notes.end());
        nt.midi_notes.erase(std::unique(nt.midi_notes.begin(), nt.midi_notes.end()), nt.midi_notes.end());

        if (!nt.active_steps.empty() || !nt.midi_notes.empty()) {
            out.push_back(std::move(nt));
        }
    }
    return out;
}


int main(int argc, char** argv) {
    std::string project_path;
    std::string out_wav = "gui_render.wav";
    std::string so_dir = "../synapsDSP/modules";

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--out" && i + 1 < argc) {
            out_wav = argv[++i];
        } else if (arg == "--so-dir" && i + 1 < argc) {
            so_dir = argv[++i];
        } else if (!arg.empty() && arg[0] != '-' && project_path.empty()) {
            project_path = arg;
        }
    }

    std::string scan_err;
    const std::size_t scanned_count = scan_modules_recursive(so_dir, &scan_err);

    std::vector<std::string> synth_types;
    std::vector<std::string> effect_types;
    partition_dsp_types(DspRegistry::instance().available_types(), synth_types, effect_types);

    std::cout << "[GUI] Scan '" << so_dir << "': " << scanned_count
              << " .so (" << synth_types.size() << " Synth, " << effect_types.size() << " FX)";
    if (!scan_err.empty()) std::cout << " [" << scan_err << "]";
    std::cout << "\n";

    Mixer mixer;
    std::string err;
    if (!project_path.empty()) {
        if (!load_project_file(project_path, mixer, &err)) {
            std::cerr << "Fehler beim Laden von " << project_path << ": " << err
                      << " (nutze Demo-Projekt)\n";
            build_demo_project(mixer);
        }
    } else {
        build_demo_project(mixer);
    }

    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_AUDIO | SDL_INIT_TIMER) != 0) {
        std::cerr << "SDL_Init fehlgeschlagen: " << SDL_GetError() << "\n";
        return 1;
    }

    int win_w = kWindowW;
    int win_h = kWindowH;
    load_saved_window_size(win_w, win_h);
    SDL_Window* win = SDL_CreateWindow(
        "SynapsTrack GUI (ImGui)",
        SDL_WINDOWPOS_CENTERED,
        SDL_WINDOWPOS_CENTERED,
        win_w,
        win_h,
        SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE);
    if (!win) {
        std::cerr << "SDL_CreateWindow fehlgeschlagen: " << SDL_GetError() << "\n";
        SDL_Quit();
        return 1;
    }

    SDL_Renderer* ren = SDL_CreateRenderer(
        win, -1, SDL_RENDERER_ACCELERATED | SDL_RENDERER_PRESENTVSYNC);
    if (!ren) {
        std::cerr << "SDL_CreateRenderer fehlgeschlagen: " << SDL_GetError() << "\n";
        SDL_DestroyWindow(win);
        SDL_Quit();
        return 1;
    }

    AudioEngineState audio_state;
    {
        std::lock_guard<std::mutex> lock(audio_state.mtx);
        audio_state.mixer = &mixer;
        audio_state.total_beats = std::max(4.0, estimate_project_beats(mixer));
        audio_state.sample_rate = (mixer.sample_rate() > 1000.0) ? mixer.sample_rate() : 48000.0;
        mixer.configure((mixer.bpm() > 1.0) ? mixer.bpm() : 130.0,
                        audio_state.sample_rate,
                        kBlockSize,
                        kChannels);
        mixer.reset(0.0);
    }

    SDL_AudioSpec desired{};
    desired.freq = static_cast<int>(audio_state.sample_rate);
    desired.format = AUDIO_F32SYS;
    desired.channels = kChannels;
    desired.samples = kBlockSize;
    desired.callback = sdl_audio_callback;
    desired.userdata = &audio_state;

    SDL_AudioSpec obtained{};
    const SDL_AudioDeviceID audio_dev = SDL_OpenAudioDevice(
        nullptr, 0, &desired, &obtained, SDL_AUDIO_ALLOW_FREQUENCY_CHANGE);

    bool audio_ready = false;
    if (audio_dev > 0) {
        std::cout << "[SDL Audio] freq=" << obtained.freq
                  << " format=0x" << std::hex << obtained.format << std::dec
                  << " ch=" << static_cast<int>(obtained.channels)
                  << " samples=" << obtained.samples << "\n";
        if (obtained.format == AUDIO_F32SYS && obtained.channels == kChannels) {
            audio_ready = true;
            {
                std::lock_guard<std::mutex> lock(audio_state.mtx);
                audio_state.sample_rate = static_cast<double>(obtained.freq);
                audio_state.sample_cursor = 0;
                audio_state.global_sample = 0;
                audio_state.playhead_beat = 0.0;
                mixer.configure(mixer.bpm(), audio_state.sample_rate, kBlockSize, kChannels);
                mixer.reset(0.0);
            }
            SDL_PauseAudioDevice(audio_dev, 0);
        } else {
            std::cerr << "[SDL Audio] Warnung: unerwartetes Format/Kanalzahl, nutze Visual-Fallback\n";
            SDL_CloseAudioDevice(audio_dev);
        }
    }

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    apply_synapse_space_theme();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.FontGlobalScale = 1.20f;

    static const std::string ini_path_str =
        (std::filesystem::current_path() / "synapstrack_imgui.ini").string();
    io.IniFilename = ini_path_str.c_str();
    ImGui::LoadIniSettingsFromDisk(io.IniFilename);

    ImGui::StyleColorsDark();

    ImGui_ImplSDL2_InitForSDLRenderer(win, ren);
    ImGui_ImplSDLRenderer2_Init(ren);

    bool running = true;
    float px_per_beat = 78.0f;
    bool follow_cursor_on_play = true;
    float arr_scroll_x_request = -1.0f;
    int grid_snap_idx = 2; // Standard: 1/4 Beat
    int selected_track = 0;
    int last_synced_track = -1;
    int synth_combo_idx = 0;
    int fx_combo_idx = 0;
    std::array<char, 256> so_scan_buf{};
    std::snprintf(so_scan_buf.data(), so_scan_buf.size(), "%s", so_dir.c_str());
    std::string status_msg = "Bereit - " + std::to_string(synth_types.size()) +
                             " Synth, " + std::to_string(effect_types.size()) + " FX";

    LoopFormulaDialogState formula_dlg;
    TrackEditDialogState track_dlg;

    // Drag-Status fuer Clips im Arrangement
    bool dragging_clip = false;
    bool resizing_clip = false;
    bool resizing_left_clip = false;
    bool lock_arr_window_pos = false;
    ImVec2 locked_arr_pos(0.0f, 0.0f);
    std::string drag_track_id;
    std::string drag_clip_id;
    double drag_orig_offset = 0.0;
    double drag_orig_start = 0.0;
    double drag_orig_len = 4.0;

    // Ziel-Beat fuer Rechtsklick auf leere Stelle im Track
    double lane_ctx_beat = 0.0;
    float measured_lane_start_x = 0.0f;
    int lane_ctx_preset = 1;

    uint64_t last_ticks = SDL_GetPerformanceCounter();
    const double perf_freq = static_cast<double>(SDL_GetPerformanceFrequency());

    BrainGuiState brain_ui;

    while (running) {
        const uint64_t now_ticks = SDL_GetPerformanceCounter();
        const double dt_sec = static_cast<double>(now_ticks - last_ticks) / perf_freq;
        last_ticks = now_ticks;

        const double total_beats = std::max(4.0, estimate_project_beats(mixer));
        double bpm_val = (mixer.bpm() > 1.0) ? mixer.bpm() : 130.0;

        bool playing_snap = false;
        double playhead_snap = 0.0;
        {
            std::lock_guard<std::mutex> lock(audio_state.mtx);
            audio_state.total_beats = total_beats;
            if (!audio_ready && audio_state.playing) {
                audio_state.playhead_beat += (dt_sec * bpm_val) / 60.0;
                mixer.set_loop_region(audio_state.loop_enabled, audio_state.loop_start_beat, audio_state.loop_end_beat);
                if (audio_state.loop_enabled && audio_state.loop_end_beat > audio_state.loop_start_beat + 1e-6) {
                    if (audio_state.playhead_beat >= audio_state.loop_end_beat) {
                        const double sr_d = (audio_state.sample_rate > 0) ? static_cast<double>(audio_state.sample_rate) : 48000.0;
                        const double bpm_d = (bpm_val > 1.0) ? bpm_val : 130.0;
                        audio_state.playhead_beat = audio_state.loop_start_beat;
                        audio_state.sample_cursor = static_cast<std::size_t>((audio_state.loop_start_beat * 60.0 / bpm_d) * sr_d);
                        mixer.reset(audio_state.playhead_beat);
                    }
                } else if (audio_state.playhead_beat >= total_beats) {
                    audio_state.playhead_beat = 0.0;
                }
            }
            playing_snap = audio_state.playing;
            playhead_snap = audio_state.playhead_beat;
        }

        SDL_Event ev{};
        while (SDL_PollEvent(&ev)) {
            ImGui_ImplSDL2_ProcessEvent(&ev);
            if (ev.type == SDL_QUIT) {
                running = false;
            }
        }

        ImGui_ImplSDLRenderer2_NewFrame();
        ImGui_ImplSDL2_NewFrame();
        ImGui::NewFrame();
        draw_synapse_web_backdrop(ImGui::GetBackgroundDrawList(), ImVec2(0.0f, 0.0f), io.DisplaySize, static_cast<double>(now_ticks) / perf_freq);

        // 1. Transport-Fenster
        if (ImGui::Begin("Transport")) {
            if (ImGui::Button(playing_snap ? "Pause" : "Play")) {
                std::lock_guard<std::mutex> lock(audio_state.mtx);
                audio_state.playing = !audio_state.playing;
                status_msg = audio_state.playing ? "Transport: PLAY" : "Transport: STOP";
            }
            ImGui::SameLine();
            if (ImGui::Button("Stop")) {
                std::lock_guard<std::mutex> lock(audio_state.mtx);
                audio_state.playing = false;
                if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
                    audio_state.playhead_beat = 0.0;
                    audio_state.sample_cursor = 0;
                    audio_state.global_sample = 0;
                    mixer.reset(0.0);
                }
            }
            ImGui::SameLine();
            if (ImGui::Button("-1 Takt##bar_prev")) {
                std::lock_guard<std::mutex> lock(audio_state.mtx);
                const double cur_bar = std::floor(audio_state.playhead_beat / 4.0);
                const double target = std::max(0.0, (cur_bar - 1.0) * 4.0);
                const double sr_d = (audio_state.sample_rate > 0) ? static_cast<double>(audio_state.sample_rate) : 48000.0;
                const double bpm_d = (bpm_val > 1.0) ? bpm_val : 130.0;
                audio_state.playhead_beat = target;
                audio_state.sample_cursor = static_cast<std::size_t>((target * 60.0 / bpm_d) * sr_d);
                audio_state.global_sample = 0;
                mixer.reset(target);
            }
            ImGui::SameLine();
            if (ImGui::Button("+1 Takt##bar_next")) {
                std::lock_guard<std::mutex> lock(audio_state.mtx);
                const double cur_bar = std::floor(audio_state.playhead_beat / 4.0);
                const double target = std::min(total_beats, (cur_bar + 1.0) * 4.0);
                const double sr_d = (audio_state.sample_rate > 0) ? static_cast<double>(audio_state.sample_rate) : 48000.0;
                const double bpm_d = (bpm_val > 1.0) ? bpm_val : 130.0;
                audio_state.playhead_beat = target;
                audio_state.sample_cursor = static_cast<std::size_t>((target * 60.0 / bpm_d) * sr_d);
                audio_state.global_sample = 0;
                mixer.reset(target);
            }
            ImGui::SameLine();
            ImGui::SameLine();
            ImGui::SameLine();
            if (ImGui::Button("synapsBrain")) {
                brain_ui.open_window = !brain_ui.open_window;
            }
            ImGui::SameLine();
            if (ImGui::Button("Projekt speichern")) {
                std::lock_guard<std::mutex> lock(audio_state.mtx);
                if (export_project_summary(mixer, "synapstrack_project.txt")) {
                    status_msg = "Projekt gespeichert -> synapstrack_project.txt";
                } else {
                    status_msg = "Fehler beim Speichern von synapstrack_project.txt";
                }
            }
            if (ImGui::Button("WAV Export")) {
                bool was_playing = false;
                {
                    std::lock_guard<std::mutex> lock(audio_state.mtx);
                    was_playing = audio_state.playing;
                    audio_state.playing = false;
                }
                const bool ok = export_project_wav(mixer, total_beats, out_wav);
                {
                    std::lock_guard<std::mutex> lock(audio_state.mtx);
                    audio_state.playhead_beat = 0.0;
                    audio_state.sample_cursor = 0;
                    audio_state.global_sample = 0;
                    mixer.reset(0.0);
                    audio_state.playing = was_playing;
                }
                status_msg = ok ? ("WAV exportiert: " + out_wav) : ("WAV-Fehler: " + out_wav);
            }

            float bpm_f = static_cast<float>(bpm_val);
            if (ImGui::SliderFloat("BPM", &bpm_f, 40.0f, 240.0f, "%.1f")) {
                std::lock_guard<std::mutex> lock(audio_state.mtx);
                mixer.configure(static_cast<double>(bpm_f), mixer.sample_rate(), kBlockSize, kChannels);
            }

            float ph_f = static_cast<float>(playhead_snap);
            if (ImGui::SliderFloat("Playhead (Beat)", &ph_f, 0.0f, static_cast<float>(total_beats), "%.2f")) {
                std::lock_guard<std::mutex> lock(audio_state.mtx);
                audio_state.playhead_beat = static_cast<double>(ph_f);
                mixer.reset(audio_state.playhead_beat);
            }

            ImGui::SliderFloat("Zoom (px/Beat)", &px_per_beat, 12.0f, 220.0f, "%.0f");
            ImGui::SameLine();
                ImGui::Checkbox("Folge Cursor bei Play", &follow_cursor_on_play);
            static const char* kSnapModes[] = {
                "1/1 Beat",
                "1/2 Beat",
                "1/4 Beat",
                "1/8 Beat",
                "Frei (Off)"
            };
            ImGui::Combo("Grid Snap", &grid_snap_idx, kSnapModes, 5);
            ImGui::TextUnformatted(status_msg.c_str());
        }
        ImGui::End();

        // 2. Master-Mixer Fenster (Saubere Strip-Spalten & Fader auf einer Linie)
        auto& tracks = mixer.tracks();
        if (ImGui::Begin("Master Mixer")) {
            ImGui::TextDisabled("Spuren: %zu | %.0f Hz | Loop 4x16 (64 Beats)", tracks.size(), audio_state.sample_rate);
            ImGui::Separator();

            const float strip_w  = 96.0f;
            const float fader_h  = 144.0f;
            const float fader_w  = 34.0f;
            const float fader_dx = (strip_w - fader_w) * 0.5f;
            const ImU32 cyan_col   = IM_COL32(48, 218, 240, 245);
            const ImU32 violet_col = IM_COL32(166, 104, 255, 245);

            const ImVec2 grid_origin = ImGui::GetCursorScreenPos();
            const float row_h = 26.0f + 4.0f + 22.0f + 8.0f + fader_h + 6.0f + 22.0f;

            for (int t_idx = 0; t_idx < static_cast<int>(tracks.size()); ++t_idx) {
                Track* trk = tracks[t_idx].get();
                if (!trk) continue;
                ImGui::PushID(t_idx);

                const float sx = grid_origin.x + static_cast<float>(t_idx) * (strip_w + 10.0f);
                const float sy = grid_origin.y;

                const std::string label = trk->name().empty() ? trk->id() : trk->name();
                const bool is_sel_trk = (t_idx == selected_track);

                ImGui::SetCursorScreenPos(ImVec2(sx, sy));
                if (is_sel_trk) {
                    ImGui::PushStyleColor(ImGuiCol_Button, ImVec4(0.18f, 0.44f, 0.62f, 0.96f));
                }
                if (ImGui::Button(label.c_str(), ImVec2(strip_w, 26.0f))) {
                    selected_track = t_idx;
                }
                if (is_sel_trk) {
                    ImGui::PopStyleColor();
                }

                bool m = trk->mute();
                bool s = trk->solo();
                const float half_w = (strip_w - 6.0f) * 0.5f;
                const float btn_y = sy + 30.0f;

                ImGui::SetCursorScreenPos(ImVec2(sx, btn_y));
                if (ImGui::Button(m ? "M*" : "M", ImVec2(half_w, 22.0f))) {
                    std::lock_guard<std::mutex> lock(audio_state.mtx);
                    trk->set_mute(!m);
                    m = !m;
                }
                ImGui::SetCursorScreenPos(ImVec2(sx + half_w + 6.0f, btn_y));
                if (ImGui::Button(s ? "S*" : "S", ImVec2(half_w, 22.0f))) {
                    std::lock_guard<std::mutex> lock(audio_state.mtx);
                    trk->set_solo(!s);
                    s = !s;
                }

                float tg = trk->gain();
                const float fader_y = btn_y + 30.0f;
                ImGui::SetCursorScreenPos(ImVec2(sx + fader_dx, fader_y));
                if (draw_vertical_fader("##ch_fader", &tg, 0.0f, 1.5f, fader_h, cyan_col, m)) {
                    std::lock_guard<std::mutex> lock(audio_state.mtx);
                    trk->set_gain(tg);
                }

                ImGui::SetCursorScreenPos(ImVec2(sx + 24.0f, fader_y + fader_h + 6.0f));
                ImGui::Text("%.2f", tg);

                ImGui::PopID();
            }

            {
                const float mx = grid_origin.x + static_cast<float>(tracks.size()) * (strip_w + 10.0f) + 6.0f;
                const float my = grid_origin.y;
                const float fader_y = my + 30.0f + 30.0f;

                ImGui::SetCursorScreenPos(ImVec2(mx, my));
                ImGui::Button("MASTER", ImVec2(strip_w, 26.0f));

                float master_g = mixer.master_gain();
                ImGui::SetCursorScreenPos(ImVec2(mx + fader_dx, fader_y));
                if (draw_vertical_fader("##master_fader", &master_g, 0.0f, 1.5f, fader_h, violet_col, false)) {
                    std::lock_guard<std::mutex> lock(audio_state.mtx);
                    mixer.set_master_gain(master_g);
                }

                ImGui::SetCursorScreenPos(ImVec2(mx + 24.0f, fader_y + fader_h + 6.0f));
                ImGui::Text("%.2f", master_g);
            }

            const float total_w = (static_cast<float>(tracks.size()) + 1.0f) * (strip_w + 10.0f) + 16.0f;
            ImGui::SetCursorScreenPos(ImVec2(grid_origin.x, grid_origin.y + row_h));
            ImGui::Dummy(ImVec2(total_w, 4.0f));
        }
        ImGui::End();

        // 3. Arrangement / Spuren & Clips (mit Rechtsklick auf Spur & Loop)
        if (!tracks.empty()) {
            selected_track = std::clamp(selected_track, 0, static_cast<int>(tracks.size()) - 1);
        }

        std::string delete_track_id;
        const bool clip_manip_active = (dragging_clip || resizing_clip || resizing_left_clip);
        if (clip_manip_active && lock_arr_window_pos) {
            ImGui::SetNextWindowPos(locked_arr_pos, ImGuiCond_Always);
        }
        const ImGuiWindowFlags arr_flags =
            ImGuiWindowFlags_HorizontalScrollbar |
            (clip_manip_active ? ImGuiWindowFlags_NoMove : ImGuiWindowFlags_None);
        if (ImGui::Begin("Arrangement", nullptr, arr_flags)) {
            const bool zoom_wheel_active = ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) &&
                                         !ImGui::IsAnyItemActive() &&
                                         std::fabs(ImGui::GetIO().MouseWheel) > 0.0f;
            if (follow_cursor_on_play && audio_state.playing && !ImGui::IsMouseDragging(ImGuiMouseButton_Left) && !zoom_wheel_active) {
                const double play_b = audio_state.playhead_beat;
                const float avail_w = std::max(1.0f, ImGui::GetContentRegionAvail().x);
                const float cur_sx = ImGui::GetScrollX();
                const float lane_offset = (measured_lane_start_x > 1.0f) ? std::clamp(measured_lane_start_x - ImGui::GetWindowPos().x, 0.0f, avail_w * 0.5f) : 260.0f;
                const float eff_w = std::max(120.0f, avail_w - lane_offset);
                const float ph_x = static_cast<float>(play_b) * px_per_beat;
                if (ph_x < cur_sx + eff_w * 0.10f || ph_x > cur_sx + eff_w * 0.78f) {
                    arr_scroll_x_request = std::max(0.0f, ph_x - eff_w * 0.25f);
                }
            }
            if (arr_scroll_x_request >= 0.0f) {
                ImGui::SetScrollX(arr_scroll_x_request);
                arr_scroll_x_request = -1.0f;
            }
            if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) && !ImGui::IsAnyItemActive()) {
                const ImGuiIO& io_now = ImGui::GetIO();
                if (std::fabs(io_now.MouseWheel) > 0.0f) {
                    const float factor = (io_now.MouseWheel > 0.0f) ? 1.15f : (1.0f / 1.15f);
                    const float old_px = px_per_beat;
                    const float new_px = std::clamp(old_px * factor, 12.0f, 220.0f);
                    if (std::fabs(new_px - old_px) > 0.01f) {
                        const float cur_sx = ImGui::GetScrollX();
                        const float mouse_rel = std::max(0.0f, io_now.MousePos.x - ImGui::GetWindowPos().x + cur_sx - 260.0f);
                        const float beat_at_mouse = mouse_rel / std::max(1.0f, old_px);
                        px_per_beat = new_px;
                        ImGui::SetScrollX(std::max(0.0f, beat_at_mouse * new_px - (io_now.MousePos.x - ImGui::GetWindowPos().x - 260.0f)));
                    }
                }
                if (std::fabs(io_now.MouseWheelH) > 0.0f) {
                    ImGui::SetScrollX(std::max(0.0f, ImGui::GetScrollX() - io_now.MouseWheelH * 80.0f));
                }
            }
            if (ImGui::IsWindowHovered(ImGuiHoveredFlags_ChildWindows) && !ImGui::IsAnyItemActive()) {
                const ImGuiIO& io_now = ImGui::GetIO();
                if (std::fabs(io_now.MouseWheel) > 0.0f) {
                    const float factor = (io_now.MouseWheel > 0.0f) ? 1.15f : (1.0f / 1.15f);
                    const float old_px = px_per_beat;
                    const float new_px = std::clamp(old_px * factor, 12.0f, 220.0f);
                    if (std::fabs(new_px - old_px) > 0.01f) {
                        const float cur_sx = ImGui::GetScrollX();
                        const float mouse_rel = std::max(0.0f, io_now.MousePos.x - ImGui::GetWindowPos().x + cur_sx - 260.0f);
                        const float beat_at_mouse = mouse_rel / std::max(1.0f, old_px);
                        px_per_beat = new_px;
                        ImGui::SetScrollX(std::max(0.0f, beat_at_mouse * new_px - (io_now.MousePos.x - ImGui::GetWindowPos().x - 260.0f)));
                    }
                }
                if (std::fabs(io_now.MouseWheelH) > 0.0f) {
                    ImGui::SetScrollX(std::max(0.0f, ImGui::GetScrollX() - io_now.MouseWheelH * 80.0f));
                }
            }

            // Beat- & Takt-Lineal oben ueber den Spur-Lanes (Klick setzt Playhead)
            {
                const float ruler_h = 22.0f;
                const float ruler_w = std::max(240.0f, static_cast<float>(total_beats) * px_per_beat);
                ImGui::AlignTextToFramePadding();
                ImGui::TextDisabled("Lineal");
                ImGui::SameLine();
                ImGui::Checkbox("Loop", &audio_state.loop_enabled);
                ImGui::SameLine();
                {
                    float lp_a = static_cast<float>(audio_state.loop_start_beat);
                    float lp_b = static_cast<float>(audio_state.loop_end_beat);
                    ImGui::SetNextItemWidth(74.0f);
                    if (ImGui::DragFloat("##loop_a", &lp_a, 0.25f, 0.0f, static_cast<float>(total_beats), "L %.1f")) {
                        audio_state.loop_start_beat = std::max(0.0, static_cast<double>(lp_a));
                        if (audio_state.loop_end_beat <= audio_state.loop_start_beat + 0.25) {
                            audio_state.loop_end_beat = audio_state.loop_start_beat + 4.0;
                        }
                    }
                    ImGui::SameLine();
                    ImGui::SetNextItemWidth(74.0f);
                    if (ImGui::DragFloat("##loop_b", &lp_b, 0.25f, 0.25f, static_cast<float>(total_beats), "R %.1f")) {
                        audio_state.loop_end_beat = std::max(audio_state.loop_start_beat + 0.25, static_cast<double>(lp_b));
                    }
                    ImGui::SameLine();
                    if (ImGui::SmallButton("16b")) {
                        const double base = std::floor(audio_state.playhead_beat / 4.0) * 4.0;
                        audio_state.loop_start_beat = base;
                        audio_state.loop_end_beat = base + 16.0;
                        audio_state.loop_enabled = true;
                    }
                    ImGui::SameLine();
                    if (ImGui::SmallButton("64b")) {
                        audio_state.loop_start_beat = 0.0;
                        audio_state.loop_end_beat = 64.0;
                        audio_state.loop_enabled = true;
                    }
                }
                ImGui::SameLine(0.0f, 12.0f);
                const ImVec2 raw_r_pos = ImGui::GetCursorScreenPos();
                const float ruler_x = (measured_lane_start_x > 1.0f) ? (measured_lane_start_x - ImGui::GetScrollX()) : (raw_r_pos.x + 260.0f);
                const ImVec2 r_min(ruler_x, raw_r_pos.y);
                const ImVec2 r_max(r_min.x + ruler_w, r_min.y + ruler_h);
                ImDrawList* rdl = ImGui::GetWindowDrawList();

                rdl->AddRectFilled(r_min, r_max, IM_COL32(28, 33, 42, 255), 3.0f);
                rdl->AddRect(r_min, r_max, IM_COL32(55, 64, 78, 255), 3.0f);

                const double snap_step = (grid_snap_idx == 0) ? 1.0
                                       : (grid_snap_idx == 1) ? 0.5
                                       : (grid_snap_idx == 2) ? 0.25
                                       : (grid_snap_idx == 3) ? 0.125
                                       : 1.0;
                const float step_px = static_cast<float>(snap_step) * px_per_beat;
                const bool draw_sub = (grid_snap_idx != 4) && (snap_step < 1.0) && (step_px >= 6.0f);
                const double tick_step = draw_sub ? snap_step : 1.0;
                const int ticks_per_beat = static_cast<int>(std::llround(1.0 / tick_step));
                const int total_ticks = static_cast<int>(std::ceil(total_beats / tick_step));

                for (int tk = 0; tk <= total_ticks; ++tk) {
                    const double b_pos = static_cast<double>(tk) * tick_step;
                    const float tx = r_min.x + static_cast<float>(b_pos) * px_per_beat;
                    const bool whole_beat = (ticks_per_beat <= 1) || (tk % ticks_per_beat == 0);
                    if (whole_beat) {
                        const int beat_idx = static_cast<int>(std::llround(b_pos));
                        const bool is_bar = (beat_idx % 4 == 0);
                        rdl->AddLine(ImVec2(tx, is_bar ? r_min.y : r_min.y + 8.0f),
                                     ImVec2(tx, r_max.y),
                                     is_bar ? IM_COL32(110, 130, 160, 255) : IM_COL32(66, 76, 92, 255));
                        if (px_per_beat >= 28.0f || is_bar) {
                            const int bar_num = (beat_idx / 4) + 1;
                            const int beat_in_bar = (beat_idx % 4) + 1;
                            char lbl[32];
                            if (is_bar) {
                                std::snprintf(lbl, sizeof(lbl), "%d.%d", bar_num, beat_in_bar);
                            } else {
                                std::snprintf(lbl, sizeof(lbl), "%d", beat_idx + 1);
                            }
                            rdl->AddText(ImVec2(tx + 3.0f, r_min.y + 3.0f),
                                         is_bar ? IM_COL32(220, 232, 248, 255) : IM_COL32(150, 162, 180, 255),
                                         lbl);
                        }
                    } else {
                        rdl->AddLine(ImVec2(tx, r_max.y - 6.0f),
                                     ImVec2(tx, r_max.y),
                                     IM_COL32(52, 60, 72, 255));
                    }
                }

                // Aktuellen Playhead im Lineal anzeigen
                double ph_now = 0.0;
                {
                    std::lock_guard<std::mutex> lock(audio_state.mtx);
                    ph_now = audio_state.playhead_beat;
                }
                  // --- ARRANGEMENT_LOOP_RULER_OVERLAY ---
                  {
                      double lp_s = 0.0, lp_e = 0.0;
                      bool lp_en = false;
                      {
                          std::lock_guard<std::mutex> lock(audio_state.mtx);
                          lp_s = audio_state.loop_start_beat;
                          lp_e = audio_state.loop_end_beat;
                          lp_en = audio_state.loop_enabled;
                      }
                      if (lp_e > lp_s) {
                          const float lx0 = std::clamp(r_min.x + static_cast<float>(lp_s) * px_per_beat, r_min.x, r_max.x);
                          const float lx1 = std::clamp(r_min.x + static_cast<float>(lp_e) * px_per_beat, r_min.x, r_max.x);
                          if (lx1 > lx0 + 0.5f) {
                              const ImU32 fill = lp_en ? IM_COL32(30, 144, 255, 110) : IM_COL32(120, 135, 160, 55);
                              const ImU32 edge = lp_en ? IM_COL32(80, 220, 255, 255) : IM_COL32(160, 175, 200, 160);
                              const ImU32 cap  = lp_en ? IM_COL32(0, 240, 255, 255)  : IM_COL32(170, 185, 210, 180);
                              rdl->PushClipRect(r_min, r_max, true);
                              rdl->AddRectFilled(ImVec2(lx0, r_min.y), ImVec2(lx1, r_max.y), fill);
                              rdl->AddRectFilled(ImVec2(lx0, r_min.y), ImVec2(lx1, r_min.y + 5.0f), cap);
                              rdl->AddLine(ImVec2(lx0, r_min.y), ImVec2(lx0, r_max.y), edge, 3.0f);
                              rdl->AddLine(ImVec2(lx1, r_min.y), ImVec2(lx1, r_max.y), edge, 3.0f);
                              rdl->PopClipRect();
                          }
                      }
                  }
                const float ph_x = r_min.x + static_cast<float>(ph_now) * px_per_beat;
                rdl->PushClipRect(r_min, r_max, true);
                rdl->AddLine(ImVec2(ph_x, r_min.y), ImVec2(ph_x, r_max.y), IM_COL32(255, 190, 60, 255), 2.5f);
                rdl->AddCircleFilled(ImVec2(ph_x, r_min.y + 4.0f), 4.0f, IM_COL32(255, 190, 60, 255));
                rdl->PopClipRect();

                const ImVec2 m_pos = ImGui::GetMousePos();
                const bool in_ruler = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByPopup) &&
                                      m_pos.x >= r_min.x && m_pos.x <= r_max.x &&
                                      m_pos.y >= r_min.y && m_pos.y <= r_max.y;
                if (in_ruler && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                    const double raw_b = static_cast<double>((m_pos.x - r_min.x) / std::max(1.0f, px_per_beat));
                    const double target_b = std::clamp(
                        (grid_snap_idx == 4) ? raw_b : snap_beat_value(raw_b, grid_snap_idx),
                        0.0,
                        total_beats);
                    std::lock_guard<std::mutex> lock(audio_state.mtx);
                    audio_state.playhead_beat = target_b;
                    status_msg = "Playhead auf Beat " + std::to_string(target_b);
                }

                ImGui::Dummy(ImVec2(ruler_w, ruler_h));
                ImGui::Separator();
            }

            for (int t_idx = 0; t_idx < static_cast<int>(tracks.size()); ++t_idx) {
                Track* trk = tracks[t_idx].get();
                if (!trk) continue;

                ImGui::PushID(t_idx);
                const bool is_sel = (t_idx == selected_track);
                const std::string trk_label = trk->name().empty() ? trk->id() : trk->name();
                if (ImGui::Selectable(trk_label.c_str(), is_sel, 0, ImVec2(160.0f, 0.0f))) {
                    selected_track = t_idx;
                }

                // Rechtsklick auf die Spur: Track bearbeiten + Spur-Aktionen
                if (ImGui::BeginPopupContextItem("TrackContext")) {
                    selected_track = t_idx;
                    if (ImGui::MenuItem("Track bearbeiten...")) {
                        track_dlg.target_track_id = trk->id();
                        std::snprintf(track_dlg.name_buf.data(), track_dlg.name_buf.size(), "%s", trk_label.c_str());
                        track_dlg.gain = trk->gain();
                        track_dlg.pan = trk->pan();
                        track_dlg.insert_preset_idx = 1;
                        track_dlg.open_popup = true;
                    }
                    if (ImGui::MenuItem("Neuen Loop-Clip anhaengen")) {
                        std::lock_guard<std::mutex> lock(audio_state.mtx);
                        const std::size_t lp_num = mixer.loops().size() + 1;
                        const std::string new_lp_id = "loop_" + trk->id() + "_" + std::to_string(lp_num);
                        MidiLoop lp = build_preset_loop(new_lp_id, "Loop " + std::to_string(lp_num), 1);
                        mixer.add_loop(lp);

                        auto cur_clips = trk->clips();
                        double start_b = 0.0;
                        for (const auto& c : cur_clips) {
                            start_b = std::max(start_b, c.start_beat + c.length_beats);
                        }
                        TimelineClip nc{};
                        nc.id = new_lp_id + "_clip";
                        nc.loop_id = new_lp_id;
                        nc.start_beat = start_b;
                        nc.length_beats = lp.length_beats;
                        nc.loop_offset_beats = 0.0;
                        cur_clips.push_back(nc);
                        trk->set_clips(cur_clips);
                        status_msg = "Neuer Loop + Clip auf " + trk_label;
                    }
                    ImGui::Separator();
                    if (ImGui::MenuItem("Spur loeschen")) {
                        delete_track_id = trk->id();
                    }
                    ImGui::EndPopup();
                }

                ImGui::SameLine();
                bool m = trk->mute();
                if (ImGui::Checkbox("M", &m)) {
                    std::lock_guard<std::mutex> lock(audio_state.mtx);
                    trk->set_mute(m);
                }
                ImGui::SameLine();
                bool s = trk->solo();
                if (ImGui::Checkbox("S", &s)) {
                    std::lock_guard<std::mutex> lock(audio_state.mtx);
                    trk->set_solo(s);
                }
                ImGui::SameLine();
                ImGui::Text("FX:%zu", trk->effects().size());

                ImGui::SameLine();
                const float lane_w = std::max(240.0f, static_cast<float>(total_beats) * px_per_beat);
                const float lane_h = 58.0f;
                const ImVec2 lane_pos = ImGui::GetCursorScreenPos();
                if (t_idx == 0) {
                    measured_lane_start_x = lane_pos.x;
                }
                ImDrawList* dl = ImGui::GetWindowDrawList();

                dl->AddRectFilled(lane_pos,
                                  ImVec2(lane_pos.x + lane_w, lane_pos.y + lane_h),
                                  is_sel ? IM_COL32(34, 42, 54, 255) : IM_COL32(25, 29, 37, 255),
                                  3.0f);

                const double snap_step = (grid_snap_idx == 0) ? 1.0
                                       : (grid_snap_idx == 1) ? 0.5
                                       : (grid_snap_idx == 2) ? 0.25
                                       : (grid_snap_idx == 3) ? 0.125
                                       : 1.0;
                const float step_px = static_cast<float>(snap_step) * px_per_beat;
                const bool draw_sub_steps = (grid_snap_idx != 4) && (snap_step < 1.0) && (step_px >= 6.0f);
                const double draw_step = draw_sub_steps ? snap_step : 1.0;
                const int steps_per_beat = static_cast<int>(std::llround(1.0 / draw_step));
                const int total_steps = static_cast<int>(std::ceil(total_beats / draw_step));

                for (int s = 0; s <= total_steps; ++s) {
                    const double beat_pos = static_cast<double>(s) * draw_step;
                    const float gx = lane_pos.x + static_cast<float>(beat_pos) * px_per_beat;
                    const bool is_whole_beat = (steps_per_beat <= 1) || (s % steps_per_beat == 0);
                    const int beat_idx = static_cast<int>(std::llround(beat_pos));
                    ImU32 line_col = IM_COL32(34, 39, 48, 255);
                    if (is_whole_beat) {
                        line_col = (beat_idx % 4 == 0) ? IM_COL32(68, 78, 94, 255) : IM_COL32(44, 51, 62, 255);
                    }
                    dl->AddLine(ImVec2(gx, lane_pos.y),
                                ImVec2(gx, lane_pos.y + lane_h),
                                line_col);
                }

                auto point_in_rect = [](ImVec2 pt, ImVec2 r_min, ImVec2 r_max) -> bool {
                    return pt.x >= r_min.x && pt.x <= r_max.x && pt.y >= r_min.y && pt.y <= r_max.y;
                };
                const ImVec2 lane_max(lane_pos.x + lane_w, lane_pos.y + lane_h);
                const ImVec2 mouse_pos = ImGui::GetMousePos();
                const bool hovering_lane = ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByPopup) &&
                                           point_in_rect(mouse_pos, lane_pos, lane_max);

                // Laufenden Clip-Drag oder -Resize global ausfuehren, solange linke Maustaste gedrueckt ist
                if ((dragging_clip || resizing_clip || resizing_left_clip) && drag_track_id == trk->id()) {
                    if (ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
                        const ImVec2 delta = ImGui::GetMouseDragDelta(ImGuiMouseButton_Left, 0.0f);
                        const double delta_beats = static_cast<double>(delta.x / std::max(1.0f, px_per_beat));
                        std::lock_guard<std::mutex> lock(audio_state.mtx);
                        auto cur_clips = trk->clips();
                        for (auto& cl : cur_clips) {
                            if (cl.id == drag_clip_id) {
                                const double min_len = 0.125;
                                if (resizing_left_clip) {
                                    const double orig_end = drag_orig_start + drag_orig_len;
                                    const double max_start = std::max(0.0, orig_end - min_len);
                                    const double snapped_start = std::clamp(
                                        snap_beat_value(drag_orig_start + delta_beats, grid_snap_idx),
                                        0.0,
                                        max_start);
                                    const double applied_shift = snapped_start - drag_orig_start;
                                    cl.start_beat = snapped_start;
                                    cl.length_beats = std::max(min_len, drag_orig_len - applied_shift);
                                    cl.loop_offset_beats = std::max(0.0, drag_orig_offset + applied_shift);
                                    status_msg = "Clip links getrimmt: Start=" + std::to_string(cl.start_beat) +
                                                 " Offset=" + std::to_string(cl.loop_offset_beats) +
                                                 " Len=" + std::to_string(cl.length_beats);
                                } else if (resizing_clip) {
                                    const double raw_len = std::max(min_len, drag_orig_len + delta_beats);
                                    cl.length_beats = std::max(min_len, snap_beat_value(raw_len, grid_snap_idx));
                                    status_msg = "Clip-Laenge: " + std::to_string(cl.length_beats) +
                                                 " Beats (Offset " + std::to_string(cl.loop_offset_beats) + ")";
                                } else if (dragging_clip) {
                                    const double raw_start = std::max(0.0, drag_orig_start + delta_beats);
                                    cl.start_beat = std::max(0.0, snap_beat_value(raw_start, grid_snap_idx));
                                    status_msg = "Clip verschoben auf Beat " + std::to_string(cl.start_beat);
                                }
                                break;
                            }
                        }
                        trk->set_clips(cur_clips);
                    } else {
                        dragging_clip = false;
                        resizing_clip = false;
                        resizing_left_clip = false;
                        lock_arr_window_pos = false;
                        drag_track_id.clear();
                        drag_clip_id.clear();
                    }
                }

                // Clips zeichnen und Treffer pruefen (vor der leeren Lane, damit Clips Prioritaet haben)
                auto clips_copy = trk->clips();
                int hovered_clip_idx = -1;
                int right_clicked_clip_idx = -1;

                for (int c_idx = 0; c_idx < static_cast<int>(clips_copy.size()); ++c_idx) {
                    const auto& clip = clips_copy[c_idx];
                    const float cx = lane_pos.x + static_cast<float>(clip.start_beat) * px_per_beat;
                    const float cw = std::max(14.0f, static_cast<float>(clip.length_beats) * px_per_beat - 2.0f);
                    const ImVec2 c_min(cx + 1.0f, lane_pos.y + 5.0f);
                    const ImVec2 c_max(c_min.x + cw, lane_pos.y + lane_h - 5.0f);
                    const float edge_w = std::min(10.0f, cw * 0.35f);

                    const bool is_sel_clip = (selected_track == t_idx);
                    const ImU32 clip_bg = trk->mute()
                        ? IM_COL32(36, 40, 50, 210)
                        : (is_sel_clip ? IM_COL32(22, 34, 54, 245) : IM_COL32(14, 20, 34, 238));
                    dl->AddRectFilled(c_min, c_max, clip_bg, 6.0f);
                    const MidiLoop* lp_ptr = find_loop_by_id(mixer, clip.loop_id);
                    if (lp_ptr) {
                        draw_clip_notes_imgui(dl, c_min, c_max, clip, *lp_ptr, px_per_beat);
                    }
                    dl->AddRectFilled(c_min,
                                      ImVec2(c_min.x + edge_w, c_max.y),
                                      IM_COL32(48, 218, 240, 55),
                                      4.0f);
                    dl->AddRectFilled(ImVec2(c_max.x - edge_w, c_min.y),
                                      c_max,
                                      IM_COL32(166, 104, 255, 65),
                                      4.0f);
                    const ImU32 clip_border = is_sel_clip
                        ? IM_COL32(166, 104, 255, 255)
                        : IM_COL32(56, 214, 238, 195);
                    dl->AddRect(c_min, c_max, clip_border, 6.0f, 0, is_sel_clip ? 1.8f : 1.2f);

                    const bool hit = hovering_lane && point_in_rect(mouse_pos, c_min, c_max);
                    if (hit) {
                        hovered_clip_idx = c_idx;
                        const bool over_left_edge = (mouse_pos.x <= c_min.x + edge_w);
                        const bool over_right_edge = (!over_left_edge && mouse_pos.x >= c_max.x - edge_w);
                        if (over_left_edge || over_right_edge ||
                            ((resizing_clip || resizing_left_clip) && drag_clip_id == clip.id)) {
                            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeEW);
                        } else {
                            ImGui::SetMouseCursor(ImGuiMouseCursor_ResizeAll);
                        }

                        if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) &&
                            !dragging_clip && !resizing_clip && !resizing_left_clip) {
                            selected_track = t_idx;
                            locked_arr_pos = ImGui::GetWindowPos();
                            lock_arr_window_pos = true;
                            drag_track_id = trk->id();
                            drag_clip_id = clip.id;
                            drag_orig_start = clip.start_beat;
                            drag_orig_len = clip.length_beats;
                            drag_orig_offset = clip.loop_offset_beats;
                            resizing_left_clip = over_left_edge;
                            resizing_clip = over_right_edge;
                            dragging_clip = (!over_left_edge && !over_right_edge);
                        }

                        if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                            selected_track = t_idx;
                            right_clicked_clip_idx = c_idx;
                        }
                    }
                }

                // Rechtsklick gezielt auf einen Clip
                if (right_clicked_clip_idx >= 0 && right_clicked_clip_idx < static_cast<int>(clips_copy.size())) {
                    ImGui::OpenPopup("ClipLoopContextPopup");
                }
                if (ImGui::BeginPopup("ClipLoopContextPopup")) {
                    const int c_idx = std::clamp(right_clicked_clip_idx >= 0 ? right_clicked_clip_idx : 0,
                                                 0, std::max(0, static_cast<int>(clips_copy.size()) - 1));
                    if (!clips_copy.empty()) {
                        const auto& clip = clips_copy[c_idx];
                        const MidiLoop* lp_ptr = find_loop_by_id(mixer, clip.loop_id);
                        const std::string lp_title = lp_ptr ? (lp_ptr->name + " [" + clip.loop_id + "]") : clip.loop_id;
                        ImGui::TextDisabled("Loop: %s", lp_title.c_str());

                        float edit_len = static_cast<float>(clip.length_beats);
                        ImGui::SetNextItemWidth(170.0f);
                        if (ImGui::SliderFloat("Laenge (Beats)", &edit_len, 0.125f, 16.0f, "%.3f")) {
                            std::lock_guard<std::mutex> lock(audio_state.mtx);
                            auto cur = trk->clips();
                            if (c_idx < static_cast<int>(cur.size())) {
                                cur[c_idx].length_beats = std::max(0.125, static_cast<double>(edit_len));
                                trk->set_clips(cur);
                            }
                        }

                        float edit_off = static_cast<float>(clip.loop_offset_beats);
                        ImGui::SetNextItemWidth(170.0f);
                        if (ImGui::SliderFloat("Loop Offset", &edit_off, 0.0f, 16.0f, "%.3f")) {
                            std::lock_guard<std::mutex> lock(audio_state.mtx);
                            auto cur = trk->clips();
                            if (c_idx < static_cast<int>(cur.size())) {
                                cur[c_idx].loop_offset_beats = std::max(0.0, static_cast<double>(edit_off));
                                trk->set_clips(cur);
                            }
                        }
                        ImGui::Separator();

                        auto apply_on_this_loop = [&](int f_idx, int semi, const char* label) {
                            std::lock_guard<std::mutex> lock(audio_state.mtx);
                            const auto it = mixer.loops().find(clip.loop_id);
                            if (it == mixer.loops().end()) return;
                            MidiLoop work = it->second;
                            apply_loop_formula(work, f_idx, semi, 70, 124);

                            const std::string isolated_id = clip.id + "_loop_" + std::to_string(mixer.loops().size() + 1);
                            work.id = isolated_id;
                            work.name = it->second.name + " [" + clip.id + "]";
                            mixer.add_loop(std::move(work));

                            auto cur_clips = trk->clips();
                            for (auto& cl : cur_clips) {
                                if (cl.id == clip.id) {
                                    cl.loop_id = isolated_id;
                                    break;
                                }
                            }
                            trk->set_clips(cur_clips);
                            status_msg = std::string("Loop-Formel (") + label + ") nur auf '" + clip.id + "'";
                        };

                        if (ImGui::MenuItem("Oktave +1 (+12)")) apply_on_this_loop(0, 12, "Oct +1");
                        if (ImGui::MenuItem("Oktave -1 (-12)")) apply_on_this_loop(0, -12, "Oct -1");
                        if (ImGui::MenuItem("Invert (Spiegeln)")) apply_on_this_loop(1, 0, "Invert");
                        if (ImGui::MenuItem("Retrograde (Krebsgang)")) apply_on_this_loop(2, 0, "Retrograde");
                        if (ImGui::MenuItem("Velocity Ramp (70 -> 124)")) apply_on_this_loop(3, 0, "Vel Ramp");
                        if (ImGui::MenuItem("Subdivide x2 (Halbe Steps)")) apply_on_this_loop(4, 0, "Subdivide x2");

                        if (ImGui::MenuItem("Formel-Dialog (Parameter)...")) {
                            formula_dlg.target_track_id = trk->id();
                            formula_dlg.target_clip_id = clip.id;
                            formula_dlg.target_loop_id = clip.loop_id;
                            formula_dlg.formula_idx = 0;
                            formula_dlg.semitones = 12;
                            formula_dlg.vel_start = 70;
                            formula_dlg.vel_end = 124;
                            formula_dlg.as_new_loop = false;
                            std::snprintf(formula_dlg.new_name_buf.data(), formula_dlg.new_name_buf.size(),
                                          "%s_var", lp_ptr ? lp_ptr->name.c_str() : clip.loop_id.c_str());
                            formula_dlg.open_popup = true;
                        }

                        ImGui::Separator();
                        if (ImGui::MenuItem("Clip duplizieren")) {
                            std::lock_guard<std::mutex> lock(audio_state.mtx);
                            auto cur = trk->clips();
                            if (c_idx < static_cast<int>(cur.size())) {
                                TimelineClip dup = cur[c_idx];
                                dup.id = dup.id + "_copy";
                                dup.start_beat = cur[c_idx].start_beat + cur[c_idx].length_beats;
                                cur.push_back(dup);
                                trk->set_clips(cur);
                            }
                        }
                        if (ImGui::MenuItem("Clip loeschen")) {
                            std::lock_guard<std::mutex> lock(audio_state.mtx);
                            auto cur = trk->clips();
                            if (c_idx < static_cast<int>(cur.size())) {
                                cur.erase(cur.begin() + c_idx);
                                trk->set_clips(cur);
                            }
                        }

                        double cur_ph = 0.0;
                        {
                            std::lock_guard<std::mutex> lock(audio_state.mtx);
                            cur_ph = audio_state.playhead_beat;
                        }
                        const double min_split_len = 0.125;
                        const double clip_start = clip.start_beat;
                        const double clip_end = clip.start_beat + clip.length_beats;
                        const bool can_split = (cur_ph > clip_start + min_split_len) &&
                                               (cur_ph < clip_end - min_split_len);

                        if (ImGui::MenuItem("Am Playhead teilen", nullptr, false, can_split)) {
                            std::lock_guard<std::mutex> lock(audio_state.mtx);
                            auto cur = trk->clips();
                            if (c_idx < static_cast<int>(cur.size())) {
                                TimelineClip left_clip = cur[c_idx];
                                const double orig_start = left_clip.start_beat;
                                const double orig_len = left_clip.length_beats;
                                const double orig_off = left_clip.loop_offset_beats;
                                const double split_pos = cur_ph;
                                const double left_len = split_pos - orig_start;
                                const double right_len = (orig_start + orig_len) - split_pos;

                                if (left_len >= min_split_len && right_len >= min_split_len) {
                                    left_clip.length_beats = left_len;

                                    TimelineClip right_clip = left_clip;
                                    right_clip.id = left_clip.id + "_split_" +
                                                    std::to_string(static_cast<long long>(std::llround(split_pos * 1000.0)));
                                    right_clip.start_beat = split_pos;
                                    right_clip.length_beats = right_len;
                                    right_clip.loop_offset_beats = orig_off + (split_pos - orig_start);

                                    cur[c_idx] = left_clip;
                                    cur.insert(cur.begin() + c_idx + 1, right_clip);
                                    trk->set_clips(cur);
                                    status_msg = "Clip geteilt bei Beat " + std::to_string(split_pos) +
                                                 " (Offset rechts: " + std::to_string(right_clip.loop_offset_beats) + ")";
                                }
                            }
                        }
                    }
                    ImGui::EndPopup();
                }

                // Rechtsklick auf leere Stelle im Track (nur wenn kein Clip getroffen wurde)
                if (hovering_lane && hovered_clip_idx < 0) {
                    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
                        selected_track = t_idx;
                    }
                    if (ImGui::IsMouseClicked(ImGuiMouseButton_Right)) {
                        selected_track = t_idx;
                        const float rel_x = std::max(0.0f, mouse_pos.x - lane_pos.x);
                        const double raw_beat = static_cast<double>(rel_x / std::max(1.0f, px_per_beat));
                        lane_ctx_beat = std::max(0.0, snap_beat_value(raw_beat, grid_snap_idx));
                        ImGui::OpenPopup("EmptyLaneContextPopup");
                    }
                }
                if (ImGui::BeginPopup("EmptyLaneContextPopup")) {
                    ImGui::TextDisabled("Leere Stelle @ Beat %.2f", lane_ctx_beat);
                    static const char* kAddLoopPresets[] = {
                        "Deep Kick 4/4",
                        "Hypnotic 8th Arp",
                        "Offbeat Hi-Hat",
                        "Dub Chord Stab"
                    };
                    ImGui::Combo("Vorlage", &lane_ctx_preset, kAddLoopPresets, 4);

                    if (ImGui::MenuItem("Neuen Clip hier anlegen") || ImGui::MenuItem("Neuen Loop hinzufuegen")) {
                        std::lock_guard<std::mutex> lock(audio_state.mtx);
                        const std::size_t lp_num = mixer.loops().size() + 1;
                        const std::string new_lp_id = "loop_" + trk->id() + "_" + std::to_string(lp_num);
                        MidiLoop lp = build_preset_loop(new_lp_id,
                                                       std::string(kAddLoopPresets[lane_ctx_preset]) + " #" + std::to_string(lp_num),
                                                       lane_ctx_preset);
                        mixer.add_loop(lp);

                        auto cur_clips = trk->clips();
                        TimelineClip nc{};
                        nc.id = trk->id() + "_clip_" + std::to_string(cur_clips.size() + 1) + "_" + std::to_string(lp_num);
                        nc.loop_id = new_lp_id;
                        nc.start_beat = lane_ctx_beat;
                        nc.length_beats = lp.length_beats;
                        nc.loop_offset_beats = 0.0;
                        cur_clips.push_back(nc);
                        trk->set_clips(cur_clips);
                        status_msg = "Neuen Loop bei Beat " + std::to_string(lane_ctx_beat) + " eingefuegt";
                    }
                    ImGui::EndPopup();
                }

                // Cursor und Platzhalter fuer die Lane setzen, damit Horizontal-Scroll die volle Spurbreite kennt
                ImGui::SetCursorScreenPos(ImVec2(lane_pos.x, lane_pos.y + lane_h));
                ImGui::Dummy(ImVec2(lane_w, 0.0f));

                double ph_lane = playhead_snap;
                {
                    std::lock_guard<std::mutex> lock(audio_state.mtx);
                    ph_lane = audio_state.playhead_beat;
                }
                const float ph_x = lane_pos.x + static_cast<float>(ph_lane) * px_per_beat;
                dl->AddLine(ImVec2(ph_x, lane_pos.y),
                            ImVec2(ph_x, lane_pos.y + lane_h),
                            IM_COL32(245, 92, 92, 255),
                            2.0f);

                ImGui::PopID();
            }

            {
            std::optional<BrainPlanResponse> done_resp;
            {
                std::lock_guard<std::mutex> lock(brain_ui.mtx);
                if (brain_ui.pending_resp.has_value()) {
                    done_resp = std::move(*brain_ui.pending_resp);
                    brain_ui.pending_resp.reset();
                }
            }
            if (done_resp.has_value()) {
                brain_ui.in_flight.store(false);
                brain_ui.last_resp = std::move(*done_resp);
                brain_ui.selected_candidate = 0;
                if (brain_ui.last_resp.ok) {
                    brain_ui.status_line = "OK: " + std::to_string(brain_ui.last_resp.candidates.size()) +
                                           " Kandidaten | hints=" + std::to_string(brain_ui.last_resp.param_hints.size()) +
                                           " | preset_guard=" + (brain_ui.last_resp.preserve_module_preset ? "ON" : "OFF") +
                                           " (seed=" + std::to_string(brain_ui.last_resp.seed_used) + ")";
                } else {
                    brain_ui.status_line = "Fehler [" + brain_ui.last_resp.error_code + "]: " +
                                           brain_ui.last_resp.error_message;
                }
            }
        }

        if (brain_ui.open_window) {
            if (ImGui::Begin("synapsBrain Planner", &brain_ui.open_window)) {
                static const char* kBrainTasks[] = {"generate_variants", "loop", "melody", "structure"};
                ImGui::InputText("Host", brain_ui.host_buf.data(), brain_ui.host_buf.size());
                ImGui::SameLine();
                ImGui::SetNextItemWidth(74.0f);
                ImGui::InputInt("Port", &brain_ui.port, 0, 0);

                ImGui::SetNextItemWidth(180.0f);
                ImGui::Combo("Task", &brain_ui.task_idx, kBrainTasks, 4);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(130.0f);
                int seed_i = static_cast<int>(brain_ui.seed);
                if (ImGui::InputInt("Seed", &seed_i)) {
                    brain_ui.seed = static_cast<int64_t>(seed_i);
                }

                ImGui::SetNextItemWidth(64.0f);
                ImGui::InputInt("Varianten", &brain_ui.variants, 0, 0);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(64.0f);
                ImGui::InputInt("Bars", &brain_ui.bars, 0, 0);

                static const char* kBrainKeys[] = {
                    "C", "C#", "Db", "D", "D#", "Eb", "E", "F", "F#", "Gb", "G", "G#", "Ab", "A", "A#", "Bb", "B"
                };
                static const char* kBrainScales[] = {
                    "minor", "major", "dorian", "phrygian", "lydian", "mixolydian", "locrian", "harmonic_minor", "melodic_minor"
                };
                int key_idx = 0;
                for (int i = 0; i < (int)(sizeof(kBrainKeys) / sizeof(kBrainKeys[0])); ++i) {
                    if (std::string(brain_ui.key_buf.data()) == kBrainKeys[i]) { key_idx = i; break; }
                }
                ImGui::SetNextItemWidth(80.0f);
                if (ImGui::Combo("Key", &key_idx, kBrainKeys, (int)(sizeof(kBrainKeys) / sizeof(kBrainKeys[0])))) {
                    std::snprintf(brain_ui.key_buf.data(), brain_ui.key_buf.size(), "%s", kBrainKeys[key_idx]);
                }
                ImGui::SameLine();
                int scale_idx = 0;
                for (int i = 0; i < (int)(sizeof(kBrainScales) / sizeof(kBrainScales[0])); ++i) {
                    if (std::string(brain_ui.scale_buf.data()) == kBrainScales[i]) { scale_idx = i; break; }
                }
                ImGui::SetNextItemWidth(130.0f);
                if (ImGui::Combo("Scale", &scale_idx, kBrainScales, (int)(sizeof(kBrainScales) / sizeof(kBrainScales[0])))) {
                    std::snprintf(brain_ui.scale_buf.data(), brain_ui.scale_buf.size(), "%s", kBrainScales[scale_idx]);
                }
                static const char* kBrainStyles[] = {
                    "hypnotic_techno", "dub_techno", "deep_techno", "minimal_techno", "industrial_techno", "chaotic", "kinetic"
                };
                static int brain_style_idx = 0;
                static const char* kBrainSources[] = {"live", "bundles", "dub64"};
                static int brain_source_idx = 0;
                ImGui::SetNextItemWidth(160.0f);
                ImGui::Combo("Style", &brain_style_idx, kBrainStyles, 7);
                ImGui::SameLine();
                ImGui::SetNextItemWidth(110.0f);
                ImGui::Combo("Source", &brain_source_idx, kBrainSources, 3);

                const bool busy = brain_ui.in_flight.load();
                if (busy) {
                    ImGui::BeginDisabled();
                }
                if (ImGui::Button("Plan anfordern")) {
                    BrainPlanRequest req;
                    req.host = brain_ui.host_buf.data();
                    req.port = static_cast<uint16_t>(std::clamp(brain_ui.port, 1, 65535));
                    req.request_id = "gui_" + std::to_string(brain_ui.seed);
                    req.task = kBrainTasks[std::clamp(brain_ui.task_idx, 0, 3)];
                    req.seed = brain_ui.seed;
                    req.variant_count = std::max(1, brain_ui.variants);
                    req.bars = std::max(1, brain_ui.bars);
                    req.key = brain_ui.key_buf.data();
                    req.scale = brain_ui.scale_buf.data();
                    req.style = kBrainStyles[std::clamp(brain_style_idx, 0, 6)];
                    req.manifest_source = kBrainSources[std::clamp(brain_source_idx, 0, 2)];
                    {
                        std::lock_guard<std::mutex> lock(audio_state.mtx);
                        req.bpm = (mixer.bpm() > 1.0) ? mixer.bpm() : 130.0;
                        req.neighbor_tracks = collect_gui_neighbor_tracks(mixer, req.steps_per_bar);
                        std::size_t step_cnt = 0;
                        for (const auto& nt : req.neighbor_tracks) {
                            step_cnt += nt.active_steps.size();
                        }
                        brain_ui.last_sent_neighbor_tracks = req.neighbor_tracks.size();
                        brain_ui.last_sent_active_steps = step_cnt;
                    }

                    brain_ui.in_flight.store(true);
                    brain_ui.status_line = "Anfrage laeuft asynchron...";
                    std::thread([req, &brain_ui]() {
                        BrainClient client;
                        BrainPlanResponse resp = client.request_plan(req);
                        std::lock_guard<std::mutex> lock(brain_ui.mtx);
                        brain_ui.pending_resp = std::move(resp);
                    }).detach();
                }
                if (busy) {
                    ImGui::EndDisabled();
                    ImGui::SameLine();
                    ImGui::TextDisabled("Warte auf 10.1.1.190...");
                }

                ImGui::TextUnformatted(brain_ui.status_line.c_str());
                ImGui::TextDisabled("Kontext gesendet: %zu neighbor_tracks | %zu aktive Steps",
                                   brain_ui.last_sent_neighbor_tracks, brain_ui.last_sent_active_steps);
                ImGui::Separator();

                if (!brain_ui.last_resp.candidates.empty()) {
                    ImGui::Text("Kandidaten (%zu):", brain_ui.last_resp.candidates.size());
                    for (int ci = 0; ci < static_cast<int>(brain_ui.last_resp.candidates.size()); ++ci) {
                        const auto& c = brain_ui.last_resp.candidates[static_cast<std::size_t>(ci)];
                        const std::string lbl = c.candidate_id + " | seed=" + std::to_string(c.seed) +
                                                " | score=" + std::to_string(c.score) + "##cand_" + std::to_string(ci);
                        if (ImGui::Selectable(lbl.c_str(), brain_ui.selected_candidate == ci)) {
                            brain_ui.selected_candidate = ci;
                        }
                        if (!c.summary.empty()) {
                            ImGui::TextDisabled("  %s", c.summary.c_str());
                        }
                    }

                    if (ImGui::Button("Gewaehlten Kandidaten als neue Spur anlegen")) {
                        const int idx = std::clamp(brain_ui.selected_candidate, 0,
                                                   static_cast<int>(brain_ui.last_resp.candidates.size()) - 1);
                        const BrainCandidate& chosen = brain_ui.last_resp.candidates[static_cast<std::size_t>(idx)];
                        std::lock_guard<std::mutex> lock(audio_state.mtx);

                        const std::size_t trk_num = mixer.tracks().size() + 1;
                        const std::string new_trk_id = "brain_trk_" + std::to_string(trk_num);
                        const std::string new_trk_name = "Brain #" + std::to_string(trk_num) + " (" + chosen.candidate_id + ")";
                        Track& new_trk = mixer.add_track(new_trk_id, new_trk_name);
                        std::fprintf(stderr, "[brain-import] id=%s sug_mod=%s preset=%s\n", chosen.candidate_id.c_str(), chosen.suggested_module.c_str(), chosen.suggested_preset.c_str());

                        std::unique_ptr<DspModule> new_mod;
                        if (!chosen.suggested_module.empty()) {
                            new_mod = create_synth_or_fallback(
                                synth_types,
                                {chosen.suggested_module.c_str()},
                                false);
                        }
                        if (!new_mod) {
                            new_mod = create_synth_or_fallback(
                                synth_types,
                                {"spacedrone", "resonator", "cymatics", "pulsar", "planetensynth"},
                                false);
                        }
                        if (new_mod) {
                            tune_module_for_role(new_mod.get(), false);
                            if (!chosen.suggested_preset.empty()) {
                                const auto presets = load_presets_for_module(
                                    std::filesystem::path(so_dir).parent_path(), new_mod->type_id());
                                const auto existing = new_mod->get_all_params();
                                for (const auto& mp : presets) {
                                    if (mp.label == chosen.suggested_preset ||
                                        mp.label.find(chosen.suggested_preset) != std::string::npos) {
                                        for (const auto& kv : mp.params) {
                                            if (existing.find(kv.first) != existing.end()) {
                                                new_mod->set_param(kv.first, kv.second);
                                            }
                                        }
                                        break;
                                    }
                                }
                            }
                            new_trk.set_sound_module(std::move(new_mod));
                        }

                        MidiLoop lp = chosen.loop;
                        if (lp.id.empty()) {
                            lp.id = "brain_lp_" + std::to_string(mixer.loops().size() + 1);
                        }
                        if (lp.length_beats <= 0.0) {
                            lp.length_beats = static_cast<double>(std::max(1, brain_ui.bars) * 4);
                        }
                        const std::string lid = lp.id;
                        const double len = lp.length_beats;
                        mixer.add_loop(std::move(lp));

                        TimelineClip cl;
                        cl.id = new_trk_id + "_clip_1";
                        cl.loop_id = lid;
                        cl.start_beat = 0.0;
                        cl.length_beats = len;
                        cl.loop_offset_beats = 0.0;
                        new_trk.set_clips({cl});

                        if (!chosen.automation_lanes.empty()) {
                            new_trk.set_sound_automation_lanes(chosen.automation_lanes);
                        }

                        selected_track = static_cast<int>(mixer.tracks().size()) - 1;
                        mixer.reset(0.0);
                        status_msg = "Kandidat " + chosen.candidate_id + " als neue Spur '" + new_trk.name() + "' angelegt";
                    }
                }
            }
            ImGui::End();

        }

        // Tastenkuerzel 'S': Gewaehlten (oder am Playhead liegenden) Clip am Playhead teilen
            if (!ImGui::GetIO().WantTextInput && ImGui::IsKeyPressed(ImGuiKey_S, false)) {
                std::lock_guard<std::mutex> lock(audio_state.mtx);
                auto& all_trks = mixer.tracks();
                if (!all_trks.empty()) {
                    const int trk_idx = std::clamp(selected_track, 0, static_cast<int>(all_trks.size()) - 1);
                    Track* atrk = all_trks[trk_idx].get();
                    if (atrk) {
                        auto clips = atrk->clips();
                        int target_idx = -1;
                        for (int i = 0; i < static_cast<int>(clips.size()); ++i) {
                            const double c_start = clips[i].start_beat;
                            const double c_end = c_start + clips[i].length_beats;
                            if (playhead_snap > c_start + 1e-6 && playhead_snap < c_end - 1e-6) {
                                target_idx = i;
                                break;
                            }
                        }
                        if (target_idx >= 0) {
                            TimelineClip left_c = clips[target_idx];
                            TimelineClip right_c = clips[target_idx];
                            const double split_beat = playhead_snap;
                            const double left_len = split_beat - left_c.start_beat;
                            const double right_len = (left_c.start_beat + left_c.length_beats) - split_beat;

                            left_c.length_beats = left_len;
                            right_c.id = left_c.id + "_s" + std::to_string(clips.size() + 1);
                            right_c.start_beat = split_beat;
                            right_c.length_beats = right_len;
                            right_c.loop_offset_beats = left_c.loop_offset_beats + left_len;

                            clips[target_idx] = left_c;
                            clips.insert(clips.begin() + target_idx + 1, right_c);
                            atrk->set_clips(clips);
                            status_msg = "Clip geteilt bei Beat " + std::to_string(split_beat);
                        }
                    }
                }
            }

            if (!delete_track_id.empty()) {
                std::lock_guard<std::mutex> lock(audio_state.mtx);
                auto& all_trks = mixer.tracks();
                all_trks.erase(
                    std::remove_if(all_trks.begin(), all_trks.end(),
                                   [&](const std::unique_ptr<Track>& t) { return t && t->id() == delete_track_id; }),
                    all_trks.end());
                if (!all_trks.empty()) {
                    selected_track = std::clamp(selected_track, 0, static_cast<int>(all_trks.size()) - 1);
                } else {
                    selected_track = 0;
                }
                last_synced_track = -1;
                status_msg = "Spur geloescht: " + delete_track_id;
            }

            ImGui::Separator();
            if (ImGui::Button("+ Neuer Track")) {
                std::lock_guard<std::mutex> lock(audio_state.mtx);
                const std::size_t idx_num = mixer.tracks().size() + 1;
                const std::string new_id = "trk_" + std::to_string(idx_num);
                const std::string new_name = "Track " + std::to_string(idx_num);

                Track& added = mixer.add_track(new_id, new_name);
                if (!synth_types.empty()) {
                    std::string inst_err;
                    auto def_mod = instantiate_prepared_module(
                        synth_types.front(), audio_state.sample_rate, kBlockSize, &inst_err);
                    if (def_mod) {
                        tune_module_for_role(def_mod.get(), false);
                        added.set_sound_module(std::move(def_mod));
                    }
                }

                const std::string lp_id = "loop_" + new_id + "_1";
                MidiLoop lp = build_preset_loop(lp_id, new_name + " Loop", 1);
                mixer.add_loop(lp);

                TimelineClip c{};
                c.id = new_id + "_clip_1";
                c.loop_id = lp_id;
                c.start_beat = 0.0;
                c.length_beats = lp.length_beats;
                c.loop_offset_beats = 0.0;
                added.set_clips({c});

                selected_track = static_cast<int>(mixer.tracks().size()) - 1;
                last_synced_track = -1;
                status_msg = "Spur hinzugefuegt: " + new_name;
            }
        }
        ImGui::End();

        // Popup 1: Gezielte Formel auf einzelnen Loop anwenden
        if (formula_dlg.open_popup) {
            ImGui::OpenPopup("Loop Formel");
            formula_dlg.open_popup = false;
        }
        if (ImGui::BeginPopupModal("Loop Formel", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Ziel-Loop: %s", formula_dlg.target_loop_id.c_str());
            static const char* kFormulas[] = {
                "Transpose (Halbtoene)",
                "Invert (Spiegeln + Shift)",
                "Retrograde (Krebsgang)",
                "Velocity Ramp (Start -> Ende)",
                "Subdivide x2 (Halbe Steps)"
            };
            ImGui::Combo("Formel", &formula_dlg.formula_idx, kFormulas, 5);
            if (formula_dlg.formula_idx == 0 || formula_dlg.formula_idx == 1 || formula_dlg.formula_idx == 2) {
                ImGui::SliderInt("Halbtoene", &formula_dlg.semitones, -24, 24);
            }
            if (formula_dlg.formula_idx == 3) {
                ImGui::SliderInt("Vel Start", &formula_dlg.vel_start, 1, 127);
                ImGui::SliderInt("Vel Ende", &formula_dlg.vel_end, 1, 127);
            }
            ImGui::Checkbox("Als neuen Loop speichern & auf Clip legen", &formula_dlg.as_new_loop);
            if (formula_dlg.as_new_loop) {
                ImGui::InputText("Neuer Loop-Name", formula_dlg.new_name_buf.data(), formula_dlg.new_name_buf.size());
            }

            if (ImGui::Button("Anwenden")) {
                std::lock_guard<std::mutex> lock(audio_state.mtx);
                const auto it = mixer.loops().find(formula_dlg.target_loop_id);
                if (it != mixer.loops().end()) {
                    MidiLoop work = it->second;
                    apply_loop_formula(work,
                                       formula_dlg.formula_idx,
                                       formula_dlg.semitones,
                                       formula_dlg.vel_start,
                                       formula_dlg.vel_end);
                    if (formula_dlg.as_new_loop) {
                        const std::string copy_id = formula_dlg.target_loop_id + "_f" +
                                                      std::to_string(mixer.loops().size() + 1);
                        work.id = copy_id;
                        work.name = formula_dlg.new_name_buf.data()[0]
                            ? std::string(formula_dlg.new_name_buf.data())
                            : (it->second.name + " [Formel]");
                        mixer.add_loop(std::move(work));

                        if (Track* t_ptr = find_track_by_id(mixer, formula_dlg.target_track_id)) {
                            auto clips_mut = t_ptr->clips();
                            for (auto& cl : clips_mut) {
                                if (cl.id == formula_dlg.target_clip_id) {
                                    cl.loop_id = copy_id;
                                }
                            }
                            t_ptr->set_clips(clips_mut);
                        }
                        status_msg = "Neuer Loop '" + copy_id + "' transformiert & zugewiesen";
                    } else {
                        mixer.add_loop(std::move(work));
                        status_msg = "Loop '" + formula_dlg.target_loop_id + "' direkt transformiert";
                    }
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Abbrechen")) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        // Popup 2: Track bearbeiten
        if (track_dlg.open_popup) {
            ImGui::OpenPopup("Track bearbeiten");
            track_dlg.open_popup = false;
        }
        if (ImGui::BeginPopupModal("Track bearbeiten", nullptr, ImGuiWindowFlags_AlwaysAutoResize)) {
            ImGui::Text("Track-ID: %s", track_dlg.target_track_id.c_str());
            ImGui::InputText("Spurname", track_dlg.name_buf.data(), track_dlg.name_buf.size());
            ImGui::SliderFloat("Gain", &track_dlg.gain, 0.0f, 1.5f, "%.3f");
            ImGui::SliderFloat("Pan", &track_dlg.pan, -1.0f, 1.0f, "%.2f");
            static const char* kInsertPresets[] = {
                "Keinen Clip einfuegen",
                "Neuer 4/4 Kick-Loop",
                "Neuer 8th Arp-Loop",
                "Neuer Offbeat-Hat-Loop",
                "Neuer Dub-Chord-Loop"
            };
            ImGui::Combo("Clip einfuegen", &track_dlg.insert_preset_idx, kInsertPresets, 5);

            if (ImGui::Button("Speichern")) {
                std::lock_guard<std::mutex> lock(audio_state.mtx);
                int t_idx_found = -1;
                if (Track* t_ptr = find_track_by_id(mixer, track_dlg.target_track_id, &t_idx_found)) {
                    (void)t_idx_found;
                    t_ptr->set_gain(track_dlg.gain);
                    t_ptr->set_pan(track_dlg.pan);

                    if (track_dlg.insert_preset_idx > 0) {
                        const int p_idx = track_dlg.insert_preset_idx - 1;
                        const std::string lp_id = "loop_" + t_ptr->id() + "_" +
                                                     std::to_string(mixer.loops().size() + 1);
                        MidiLoop lp = build_preset_loop(lp_id, kInsertPresets[track_dlg.insert_preset_idx], p_idx);
                        mixer.add_loop(lp);

                        auto cur_clips = t_ptr->clips();
                        double start_b = 0.0;
                        for (const auto& c : cur_clips) {
                            start_b = std::max(start_b, c.start_beat + c.length_beats);
                        }
                        TimelineClip nc{};
                        nc.id = lp_id + "_clip";
                        nc.loop_id = lp_id;
                        nc.start_beat = start_b;
                        nc.length_beats = lp.length_beats;
                        nc.loop_offset_beats = 0.0;
                        cur_clips.push_back(nc);
                        t_ptr->set_clips(cur_clips);
                    }
                    status_msg = "Track aktualisiert: " + std::string(track_dlg.name_buf.data());
                }
                ImGui::CloseCurrentPopup();
            }
            ImGui::SameLine();
            if (ImGui::Button("Abbrechen")) {
                ImGui::CloseCurrentPopup();
            }
            ImGui::EndPopup();
        }

        // 4. Inspector: Synth-Dropdown (synchron zur Spur) + Effekt-Chain + Parameter
        if (ImGui::Begin("Inspector")) {

            ImGui::InputText(".so Verzeichnis", so_scan_buf.data(), so_scan_buf.size());
            if (ImGui::Button("Verzeichnis neu scannen")) {
                std::string re_err;
                const std::size_t n = scan_modules_recursive(so_scan_buf.data(), &re_err);
                partition_dsp_types(DspRegistry::instance().available_types(), synth_types, effect_types);
                synth_combo_idx = 0;
                fx_combo_idx = 0;
                last_synced_track = -1;
                status_msg = "Neu gescannt: " + std::to_string(n) + " .so (" +
                             std::to_string(synth_types.size()) + " Synth, " +
                             std::to_string(effect_types.size()) + " FX)";
            }

            ImGui::Separator();
            if (!tracks.empty() && tracks[selected_track]) {
                Track* trk = tracks[selected_track].get();
                if (selected_track != last_synced_track) {
                    last_synced_track = selected_track;
                    if (const DspModule* cur_mod = trk->sound_module()) {
                        const auto found = std::find(synth_types.begin(), synth_types.end(), cur_mod->type_id());
                        if (found != synth_types.end()) {
                            synth_combo_idx = static_cast<int>(std::distance(synth_types.begin(), found));
                        }
                    }
                }
                ImGui::Text("Spur: %s (%s)", trk->name().c_str(), trk->id().c_str());

                float g = trk->gain();
                if (ImGui::SliderFloat("Track Gain", &g, 0.0f, 1.5f, "%.3f")) {
                    std::lock_guard<std::mutex> lock(audio_state.mtx);
                    trk->set_gain(g);
                }

                float p = trk->pan();
                if (ImGui::SliderFloat("Pan", &p, -1.0f, 1.0f, "%.2f")) {
                    std::lock_guard<std::mutex> lock(audio_state.mtx);
                    trk->set_pan(p);
                }

                ImGui::Separator();
                ImGui::Text("Synth / Sound-Modul (%zu)", synth_types.size());
                if (!synth_types.empty()) {
                    synth_combo_idx = std::clamp(synth_combo_idx, 0, static_cast<int>(synth_types.size()) - 1);
                    const char* cur_synth_label = synth_types[synth_combo_idx].c_str();
                    if (ImGui::BeginCombo("Synth Typ", cur_synth_label)) {
                        for (int i = 0; i < static_cast<int>(synth_types.size()); ++i) {
                            const bool sel = (i == synth_combo_idx);
                            if (ImGui::Selectable(synth_types[i].c_str(), sel)) {
                                synth_combo_idx = i;
                            }
                            if (sel) ImGui::SetItemDefaultFocus();
                        }
                        ImGui::EndCombo();
                    }
                    if (ImGui::Button("Synth auf Spur setzen")) {
                        std::string inst_err;
                        auto new_mod = instantiate_prepared_module(
                            synth_types[synth_combo_idx], audio_state.sample_rate, kBlockSize, &inst_err);
                        if (new_mod) {
                            std::lock_guard<std::mutex> lock(audio_state.mtx);
                            const bool is_kick = (to_lower_copy(trk->name()).find("kick") != std::string::npos) ||
                                                 (to_lower_copy(synth_types[synth_combo_idx]).find("kick") != std::string::npos);
                            tune_module_for_role(new_mod.get(), is_kick);
                            trk->set_sound_module(std::move(new_mod));
                            status_msg = "Synth gesetzt: " + synth_types[synth_combo_idx];
                        } else {
                            status_msg = "Synth-Fehler: " + inst_err;
                        }
                    }
                }

                if (DspModule* mod = trk->sound_module()) {
                    ImGui::Text("Aktiv: %s", mod->type_id().c_str());
                    {
                        static std::string cached_mod_type;
                        static std::vector<SynthModulePreset> cached_mod_presets;
                        static int mod_preset_idx = 0;
                        const std::string cur_mtype = mod->type_id();
                        if (cur_mtype != cached_mod_type) {
                            cached_mod_type = cur_mtype;
                            cached_mod_presets = load_presets_for_module(
                                std::filesystem::path(so_dir).parent_path(), cur_mtype);
                            mod_preset_idx = 0;
                        }
                        if (!cached_mod_presets.empty()) {
                            std::vector<const char*> labels;
                            labels.reserve(cached_mod_presets.size());
                            for (const auto& mp : cached_mod_presets) labels.push_back(mp.label.c_str());
                            mod_preset_idx = std::clamp(mod_preset_idx, 0, static_cast<int>(labels.size()) - 1);
                            ImGui::Combo("Synth Preset", &mod_preset_idx, labels.data(), static_cast<int>(labels.size()));
                            if (ImGui::Button("Preset auf Synth anwenden")) {
                                const auto& chosen = cached_mod_presets[mod_preset_idx];
                                int applied_cnt = 0;
                                std::lock_guard<std::mutex> lock(audio_state.mtx);
                                const auto existing = mod->get_all_params();
                                for (const auto& kv : chosen.params) {
                                    const auto it = existing.find(kv.first);
                                    if (it != existing.end()) {
                                        const double delta = static_cast<double>(kv.second - it->second);
                                        mod->set_param(kv.first, kv.second);
                                        if (std::abs(delta) > 1e-6) {
                                            append_param_delta_outbox("take_preset", "synth", cur_mtype, kv.first, delta);
                                        }
                                        ++applied_cnt;
                                    }
                                }
                                status_msg = "Synth-Preset '" + chosen.label + "' geladen (" +
                                             std::to_string(applied_cnt) + " Params)";
                            }
                        } else {
                            ImGui::TextDisabled("(keine Modul-Presets fuer %s gefunden)", cur_mtype.c_str());
                        }
                    }
                    draw_module_param_sliders(mod, audio_state, mod->type_id(), "synth", "take_live");
                }

                ImGui::Separator();
                ImGui::Text("Effekt-Chain (%zu)", effect_types.size());
                if (effect_types.empty()) {
                    ImGui::TextDisabled("(keine FX .so im Verzeichnis gefunden)");
                } else {
                    fx_combo_idx = std::clamp(fx_combo_idx, 0, static_cast<int>(effect_types.size()) - 1);
                    const char* cur_fx_label = effect_types[fx_combo_idx].c_str();
                    if (ImGui::BeginCombo("Effekt Typ", cur_fx_label)) {
                        for (int i = 0; i < static_cast<int>(effect_types.size()); ++i) {
                            const bool sel = (i == fx_combo_idx);
                            if (ImGui::Selectable(effect_types[i].c_str(), sel)) {
                                fx_combo_idx = i;
                            }
                            if (sel) ImGui::SetItemDefaultFocus();
                        }
                        ImGui::EndCombo();
                    }
                    if (ImGui::Button("+ Effekt an Chain anhaengen")) {
                        std::string inst_err;
                        auto fx_mod = instantiate_prepared_module(
                            effect_types[fx_combo_idx], audio_state.sample_rate, kBlockSize, &inst_err);
                        if (fx_mod) {
                            std::lock_guard<std::mutex> lock(audio_state.mtx);
                            const std::string slot_name = effect_types[fx_combo_idx] + "_" +
                                                           std::to_string(trk->effects().size() + 1);
                            trk->add_effect(slot_name, std::move(fx_mod));
                            status_msg = "Effekt hinzugefuegt: " + slot_name;
                        } else {
                            status_msg = "Effekt-Fehler: " + inst_err;
                        }
                    }
                }

                auto& fx_chain = trk->effects();
                int remove_fx_idx = -1;
                for (int f_idx = 0; f_idx < static_cast<int>(fx_chain.size()); ++f_idx) {
                    EffectSlot& slot = fx_chain[f_idx];
                    ImGui::PushID(1000 + f_idx);
                    const std::string hdr_label = slot.name.empty()
                        ? ("Slot " + std::to_string(f_idx + 1))
                        : slot.name;
                    if (ImGui::CollapsingHeader(hdr_label.c_str(), ImGuiTreeNodeFlags_DefaultOpen)) {
                        bool bypassed = slot.bypass;
                        if (ImGui::Checkbox("Bypass", &bypassed)) {
                            std::lock_guard<std::mutex> lock(audio_state.mtx);
                            slot.bypass = bypassed;
                        }
                        ImGui::SameLine();
                        if (ImGui::SmallButton("Entfernen")) {
                            remove_fx_idx = f_idx;
                        }
                        if (slot.module) {
                            ImGui::Text("Modul: %s", slot.module->type_id().c_str());
                            draw_module_param_sliders(slot.module.get(), audio_state, slot.module->type_id(), "fx", "take_live");
                        }
                    }
                    ImGui::PopID();
                }
                if (remove_fx_idx >= 0 && remove_fx_idx < static_cast<int>(fx_chain.size())) {
                    std::lock_guard<std::mutex> lock(audio_state.mtx);
                    fx_chain.erase(fx_chain.begin() + remove_fx_idx);
                    status_msg = "Effekt-Slot entfernt";
                }
            }
        }
        ImGui::End();

        ImGui::Render();
        SDL_SetRenderDrawColor(ren, 18, 21, 26, 255);
        SDL_RenderClear(ren);
        ImGui_ImplSDLRenderer2_RenderDrawData(ImGui::GetDrawData(), ren);
        SDL_RenderPresent(ren);
    }

    if (io.IniFilename) {
        ImGui::SaveIniSettingsToDisk(io.IniFilename);
    }

    ImGui_ImplSDLRenderer2_Shutdown();
    ImGui_ImplSDL2_Shutdown();
    ImGui::DestroyContext();

    if (audio_dev > 0) {
        SDL_PauseAudioDevice(audio_dev, 1);
        SDL_CloseAudioDevice(audio_dev);
    }
    save_window_size(win);
    SDL_DestroyRenderer(ren);
    SDL_DestroyWindow(win);
    SDL_Quit();
    return 0;
}
