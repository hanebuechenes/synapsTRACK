#include "io/project_io.hpp"

#include "dsp/dsp_registry.hpp"

#include <cstdlib>
#include <fstream>
#include <sstream>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

std::string interp_to_str(InterpMode mode) {
    switch (mode) {
        case InterpMode::Step: return "step";
        case InterpMode::Linear: return "linear";
        case InterpMode::Smooth: return "smooth";
    }
    return "linear";
}

InterpMode str_to_interp(const std::string& s) {
    if (s == "step") return InterpMode::Step;
    if (s == "smooth") return InterpMode::Smooth;
    return InterpMode::Linear;
}

std::vector<std::string> split_ws(const std::string& line) {
    std::istringstream iss(line);
    std::vector<std::string> tokens;
    std::string tok;
    while (iss >> tok) {
        tokens.push_back(tok);
    }
    return tokens;
}

} // namespace

bool save_project_file(const std::string& path, const Mixer& mixer, std::string* out_error) {
    std::ofstream out(path);
    if (!out.is_open()) {
        if (out_error) *out_error = "Kann Projektdatei nicht schreiben: " + path;
        return false;
    }

    out << "SYNAPSTRACK_PROJECT 2\n";
    out << "bpm " << mixer.bpm() << "\n";
    out << "sample_rate " << mixer.sample_rate() << "\n";
    out << "master_gain " << mixer.master_gain() << "\n";

    for (const auto& kv : mixer.loops()) {
        const MidiLoop& loop = kv.second;
        out << "loop " << loop.id << " " << loop.length_beats << " " << loop.notes.size() << "\n";
        for (const auto& n : loop.notes) {
            out << "  note " << n.start_beat << " " << n.length_beats << " "
                << static_cast<int>(n.note) << " " << static_cast<int>(n.velocity) << "\n";
        }
    }

    for (const auto& trk_ptr : mixer.tracks()) {
        const Track& trk = *trk_ptr;
        const std::string dsp_type = trk.sound_module() ? trk.sound_module()->type_id() : "none";
        out << "track " << trk.id() << " " << dsp_type << " "
            << trk.gain() << " " << trk.pan() << " "
            << (trk.mute() ? 1 : 0) << " " << (trk.solo() ? 1 : 0) << "\n";

        if (trk.sound_module()) {
            for (const auto& p : trk.sound_module()->get_all_params()) {
                out << "  param " << p.first << " " << p.second << "\n";
            }
        }

        for (const auto& clip : trk.clips()) {
            out << "  clip " << clip.id << " " << clip.loop_id << " "
                << clip.start_beat << " " << clip.length_beats << " " << clip.loop_offset_beats << "\n";
        }

        for (const auto& lane : trk.sound_automation_lanes()) {
            out << "  auto_lane " << lane.target_param << " " << lane.points.size() << "\n";
            for (const auto& pt : lane.points) {
                out << "    pt " << pt.beat << " " << pt.value << " " << interp_to_str(pt.interp) << "\n";
            }
        }

        for (const auto& fx : trk.effects()) {
            const std::string fx_type = fx.module ? fx.module->type_id() : "none";
            out << "  effect " << fx.name << " " << fx_type << " " << (fx.bypass ? 1 : 0) << "\n";
            if (fx.module) {
                for (const auto& p : fx.module->get_all_params()) {
                    out << "    fx_param " << p.first << " " << p.second << "\n";
                }
            }
            for (const auto& lane : fx.automation_lanes) {
                out << "    fx_auto_lane " << lane.target_param << " " << lane.points.size() << "\n";
                for (const auto& pt : lane.points) {
                    out << "      pt " << pt.beat << " " << pt.value << " " << interp_to_str(pt.interp) << "\n";
                }
            }
        }
    }

    return out.good();
}

bool load_project_file(const std::string& path, Mixer& mixer, std::string* out_error) {
    std::ifstream in(path);
    if (!in.is_open()) {
        if (out_error) *out_error = "Kann Projektdatei nicht lesen: " + path;
        return false;
    }

    double bpm = 132.0;
    double sample_rate = 48000.0;
    float master_gain = 1.0f;

    std::vector<MidiLoop> loaded_loops;
    MidiLoop* cur_loop = nullptr;

    struct ParsedEffect {
        std::string name;
        std::string fx_type;
        bool bypass = false;
        std::unordered_map<std::string, float> params;
        std::vector<AutomationLane> lanes;
    };

    struct ParsedTrack {
        std::string id;
        std::string dsp_type;
        float gain = 1.0f;
        float pan = 0.0f;
        bool mute = false;
        bool solo = false;
        std::unordered_map<std::string, float> params;
        std::vector<TimelineClip> clips;
        std::vector<AutomationLane> lanes;
        std::vector<ParsedEffect> effects;
    };

    std::vector<ParsedTrack> parsed_tracks;
    ParsedTrack* cur_track = nullptr;
    ParsedEffect* cur_effect = nullptr;
    AutomationLane* cur_lane = nullptr;

    std::string line;
    while (std::getline(in, line)) {
        const auto t = split_ws(line);
        if (t.empty() || t[0][0] == '#') {
            continue;
        }

        if (t[0] == "bpm" && t.size() >= 2) {
            bpm = std::atof(t[1].c_str());
        } else if (t[0] == "sample_rate" && t.size() >= 2) {
            sample_rate = std::atof(t[1].c_str());
        } else if (t[0] == "master_gain" && t.size() >= 2) {
            master_gain = static_cast<float>(std::atof(t[1].c_str()));
        } else if (t[0] == "loop" && t.size() >= 3) {
            cur_track = nullptr;
            cur_effect = nullptr;
            cur_lane = nullptr;
            MidiLoop lp;
            lp.id = t[1];
            lp.name = t[1];
            lp.length_beats = std::atof(t[2].c_str());
            loaded_loops.push_back(std::move(lp));
            cur_loop = &loaded_loops.back();
        } else if (t[0] == "note" && cur_loop && t.size() >= 5) {
            MidiNote n;
            n.start_beat = std::atof(t[1].c_str());
            n.length_beats = std::atof(t[2].c_str());
            n.note = static_cast<uint8_t>(std::atoi(t[3].c_str()));
            n.velocity = static_cast<uint8_t>(std::atoi(t[4].c_str()));
            cur_loop->notes.push_back(n);
        } else if (t[0] == "track" && t.size() >= 3) {
            cur_loop = nullptr;
            cur_effect = nullptr;
            cur_lane = nullptr;
            ParsedTrack pt;
            pt.id = t[1];
            pt.dsp_type = t[2];
            if (t.size() >= 4) pt.gain = static_cast<float>(std::atof(t[3].c_str()));
            if (t.size() >= 5) pt.pan = static_cast<float>(std::atof(t[4].c_str()));
            if (t.size() >= 6) pt.mute = (std::atoi(t[5].c_str()) != 0);
            if (t.size() >= 7) pt.solo = (std::atoi(t[6].c_str()) != 0);
            parsed_tracks.push_back(std::move(pt));
            cur_track = &parsed_tracks.back();
        } else if (t[0] == "param" && cur_track && !cur_effect && t.size() >= 3) {
            cur_track->params[t[1]] = static_cast<float>(std::atof(t[2].c_str()));
        } else if (t[0] == "clip" && cur_track && t.size() >= 5) {
            TimelineClip c;
            c.id = t[1];
            c.loop_id = t[2];
            c.start_beat = std::atof(t[3].c_str());
            c.length_beats = std::atof(t[4].c_str());
            c.loop_offset_beats = (t.size() >= 6) ? std::atof(t[5].c_str()) : 0.0;
            cur_track->clips.push_back(std::move(c));
        } else if (t[0] == "auto_lane" && cur_track && !cur_effect && t.size() >= 2) {
            AutomationLane al;
            al.target_param = t[1];
            cur_track->lanes.push_back(std::move(al));
            cur_lane = &cur_track->lanes.back();
        } else if (t[0] == "effect" && cur_track && t.size() >= 3) {
            cur_lane = nullptr;
            ParsedEffect pe;
            pe.name = t[1];
            pe.fx_type = t[2];
            pe.bypass = (t.size() >= 4) ? (std::atoi(t[3].c_str()) != 0) : false;
            cur_track->effects.push_back(std::move(pe));
            cur_effect = &cur_track->effects.back();
        } else if (t[0] == "fx_param" && cur_effect && t.size() >= 3) {
            cur_effect->params[t[1]] = static_cast<float>(std::atof(t[2].c_str()));
        } else if (t[0] == "fx_auto_lane" && cur_effect && t.size() >= 2) {
            AutomationLane al;
            al.target_param = t[1];
            cur_effect->lanes.push_back(std::move(al));
            cur_lane = &cur_effect->lanes.back();
        } else if (t[0] == "pt" && cur_lane && t.size() >= 3) {
            AutomationPoint ap;
            ap.beat = std::atof(t[1].c_str());
            ap.value = static_cast<float>(std::atof(t[2].c_str()));
            ap.interp = (t.size() >= 4) ? str_to_interp(t[3]) : InterpMode::Linear;
            cur_lane->points.push_back(ap);
        }
    }

    mixer.tracks().clear();
    mixer.configure(bpm, sample_rate, 512, 2);
    mixer.set_master_gain(master_gain);

    for (auto& lp : loaded_loops) {
        mixer.add_loop(std::move(lp));
    }

    for (auto& pt : parsed_tracks) {
        Track& trk = mixer.add_track(pt.id, pt.id);
        trk.set_gain(pt.gain);
        trk.set_pan(pt.pan);
        trk.set_mute(pt.mute);
        trk.set_solo(pt.solo);

        if (pt.dsp_type != "none") {
            auto mod = DspRegistry::instance().create(pt.dsp_type);
            if (mod) {
                for (const auto& p : pt.params) {
                    mod->set_param(p.first, p.second);
                }
                trk.set_sound_module(std::move(mod));
            }
        }

        trk.set_clips(pt.clips);
        trk.set_sound_automation_lanes(pt.lanes);

        for (auto& pe : pt.effects) {
            if (pe.fx_type == "none") {
                continue;
            }
            auto fx_mod = DspRegistry::instance().create(pe.fx_type);
            if (fx_mod) {
                for (const auto& p : pe.params) {
                    fx_mod->set_param(p.first, p.second);
                }
                trk.add_effect(pe.name, std::move(fx_mod));
                if (!trk.effects().empty()) {
                    EffectSlot& slot = trk.effects().back();
                    slot.bypass = pe.bypass;
                    slot.automation_lanes = std::move(pe.lanes);
                }
            }
        }
    }

    return true;
}
