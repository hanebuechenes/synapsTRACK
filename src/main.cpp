#include "dsp/adapters/synaps_dsp_adapter.hpp"
#include "dsp/dsp_registry.hpp"
#include "io/brain_client.hpp"
#include "io/project_io.hpp"
#include "io/wav_writer.hpp"
#include "mix/mixer.hpp"
#include "seq/midi_loader.hpp"
#include "seq/midi_types.hpp"

#include <algorithm>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace {

struct ParamOverride {
    std::string id;
    float value = 0.0f;
};

struct SoRegistration {
    std::string type_id;
    std::string path;
};

void print_usage(const char* argv0) {
    std::cout
        << "Verwendung:\n"
        << "  " << argv0 << " <input.mid> [options]        MIDI laden, .strk speichern & .wav rendern\n"
        << "  " << argv0 << " <project.strk> [options]       Bestehendes .strk-Projekt laden & .wav rendern\n"
        << "  " << argv0 << " --brain-task <task> [opt]    Kandidaten/Plan von synapsBrain holen & rendern\n"
        << "Optionen:\n"
        << "  --reg <id=pfad.so>  .so-Modul unter <id> in DspRegistry registrieren (mehrfach angebbar)\n"
        << "  --so-dir <verz>     Verzeichnis rekursiv nach .so-Modulen durchsuchen und registrieren\n"
        << "  --so <pfad.so>      Einzelnes .so direkt auf erste Spur laden (ohne Registry-Eintrag)\n"
        << "  --dsp <type_id>     Sound-Modul aus DspRegistry (Standard: synaps_deep_kick)\n"
        << "  --param <id=val>    Parameterwert setzen (mehrfach angebbar)\n"
        << "  --bpm <float>       Tempo in BPM (Standard: 132.0 bei .mid, 126.0 bei Brain, bei .strk wenn gesetzt)\n"
        << "  --beats <float>     Render-Laenge in Beats (Standard: 0 = automatisch)\n"
        << "  --sr <double>       Sample-Rate in Hz (Standard: 48000.0 bei .mid, bei .strk nur wenn gesetzt)\n"
        << "  --project <file>    Projektdatei (.strk lesen oder schreiben)\n"
        << "  --out <file.wav>    WAV-Ausgabedatei (Standard: out_render.wav)\n"
        << "  --brain-host <ip>   synapsBrain Host (Standard: 10.1.1.190)\n"
        << "  --brain-port <int>  synapsBrain Port (Standard: 8766)\n"
        << "  --brain-task <t>    structure | loop | melody | generate_variants\n"
        << "  --brain-seed <int>  Seed fuer deterministische Kandidaten (Standard: 420783)\n"
        << "  --brain-vars <int>  Anzahl Kandidaten (Standard: 3)\n"
        << "  --brain-pick <int>  1-basierter Index des gewaehlten Kandidaten (Standard: 1)\n"
        << "  --key <note>        Tonart fuer synapsBrain (Standard: F)\n"
        << "  --scale <scale>     Skala fuer synapsBrain (Standard: minor)\n"
        << "  --bars <int>        Taktanzahl fuer synapsBrain (Standard: 4)\n"
        << "  --list-dsp          Registrierte DSP-Typen ausgeben und beenden\n"
        << "  --help              Diese Hilfe anzeigen\n";
}

bool ends_with(const std::string& s, const std::string& suffix) {
    if (s.size() < suffix.size()) {
        return false;
    }
    return s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

bool parse_param_override(const std::string& arg, ParamOverride* out) {
    const std::size_t eq = arg.find('=');
    if (eq == std::string::npos || eq == 0 || eq + 1 >= arg.size()) {
        return false;
    }
    out->id = arg.substr(0, eq);
    out->value = static_cast<float>(std::atof(arg.substr(eq + 1).c_str()));
    return true;
}

bool parse_so_registration(const std::string& arg, SoRegistration* out) {
    const std::size_t eq = arg.find('=');
    if (eq == std::string::npos || eq == 0 || eq + 1 >= arg.size()) {
        return false;
    }
    out->type_id = arg.substr(0, eq);
    out->path = arg.substr(eq + 1);
    return true;
}

std::vector<BrainNeighborTrack> collect_neighbor_tracks(const Mixer& mixer, int steps_per_bar) {
    std::vector<BrainNeighborTrack> out;
    const int spb = std::max(1, steps_per_bar);
    const double beats_per_step = 4.0 / static_cast<double>(spb);
    for (std::size_t idx = 0; idx < mixer.tracks().size(); ++idx) {
        const auto& trk_ptr = mixer.tracks()[idx];
        if (!trk_ptr) continue;
        BrainNeighborTrack nt;
        nt.track_id = trk_ptr->id().empty() ? ("trk_" + std::to_string(idx)) : trk_ptr->id();
        nt.role = (nt.track_id.find("kick") != std::string::npos) ? "kick" : "groove";
        for (const auto& clip : trk_ptr->clips()) {
            const auto lp_it = mixer.loops().find(clip.loop_id);
            if (lp_it == mixer.loops().end()) continue;
            const MidiLoop* lp = &lp_it->second;
            for (const auto& note : lp->notes) {
                const double abs_beat = clip.start_beat + std::max(0.0, note.start_beat - clip.loop_offset_beats);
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

double estimate_project_beats(const Mixer& mixer) {
    double max_beat = 4.0;
    for (const auto& trk_ptr : mixer.tracks()) {
        if (!trk_ptr) continue;
        for (const auto& clip : trk_ptr->clips()) {
            max_beat = std::max(max_beat, clip.start_beat + clip.length_beats);
        }
    }
    return max_beat;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        print_usage(argv[0]);
        return 1;
    }

    std::string input_path;
    std::string so_path;
    std::string so_dir;
    bool list_dsp = false;
    double bpm = 132.0;
    bool has_bpm = false;
    double beats_arg = 0.0;
    double sample_rate = 48000.0;
    bool has_sr = false;
    std::string dsp_type = "synaps_deep_kick";
    std::string project_path;
    std::string wav_path = "out_render.wav";
    std::vector<ParamOverride> overrides;
    std::vector<SoRegistration> registrations;

    std::string brain_host = "10.1.1.190";
    int brain_port = 8766;
    std::string brain_task;
    int64_t brain_seed = 420783;
    int brain_vars = 3;
    int brain_pick = 1;
    std::string brain_key = "F";
    std::string brain_scale = "minor";
    int brain_bars = 4;

    for (int i = 1; i < argc; ++i) {
        const std::string arg = argv[i];
        if (arg == "--help" || arg == "-h") {
            print_usage(argv[0]);
            return 0;
        } else if (arg == "--list-dsp") {
            list_dsp = true;
        } else if (arg == "--reg" && i + 1 < argc) {
            SoRegistration reg;
            if (!parse_so_registration(argv[++i], &reg)) {
                std::cerr << "Ungueltiges --reg Format (erwartet id=/pfad/zu/lib.so).\n";
                return 1;
            }
            registrations.push_back(std::move(reg));
        } else if (arg == "--so-dir" && i + 1 < argc) {
            so_dir = argv[++i];
        } else if (arg == "--so" && i + 1 < argc) {
            so_path = argv[++i];
        } else if (arg == "--bpm" && i + 1 < argc) {
            bpm = std::atof(argv[++i]);
            has_bpm = true;
        } else if (arg == "--beats" && i + 1 < argc) {
            beats_arg = std::atof(argv[++i]);
        } else if (arg == "--sr" && i + 1 < argc) {
            sample_rate = std::atof(argv[++i]);
            has_sr = true;
        } else if (arg == "--dsp" && i + 1 < argc) {
            dsp_type = argv[++i];
        } else if (arg == "--param" && i + 1 < argc) {
            ParamOverride po;
            if (!parse_param_override(argv[++i], &po)) {
                std::cerr << "Ungueltiges --param Format (erwartet id=zahl).\n";
                return 1;
            }
            overrides.push_back(std::move(po));
        } else if (arg == "--project" && i + 1 < argc) {
            project_path = argv[++i];
        } else if (arg == "--out" && i + 1 < argc) {
            wav_path = argv[++i];
        } else if (arg == "--brain-host" && i + 1 < argc) {
            brain_host = argv[++i];
        } else if (arg == "--brain-port" && i + 1 < argc) {
            brain_port = std::atoi(argv[++i]);
        } else if (arg == "--brain-task" && i + 1 < argc) {
            brain_task = argv[++i];
        } else if (arg == "--brain-seed" && i + 1 < argc) {
            brain_seed = static_cast<int64_t>(std::atoll(argv[++i]));
        } else if (arg == "--brain-vars" && i + 1 < argc) {
            brain_vars = std::max(1, std::atoi(argv[++i]));
        } else if (arg == "--brain-pick" && i + 1 < argc) {
            brain_pick = std::max(1, std::atoi(argv[++i]));
        } else if (arg == "--key" && i + 1 < argc) {
            brain_key = argv[++i];
        } else if (arg == "--scale" && i + 1 < argc) {
            brain_scale = argv[++i];
        } else if (arg == "--bars" && i + 1 < argc) {
            brain_bars = std::max(1, std::atoi(argv[++i]));
        } else if (!arg.empty() && arg[0] != '-' && input_path.empty()) {
            input_path = arg;
        } else {
            std::cerr << "Unbekanntes oder unvollstaendiges Argument: " << arg << "\n";
            print_usage(argv[0]);
            return 1;
        }
    }

    std::string err;
    if (!so_dir.empty()) {
        const std::size_t count = DspRegistry::instance().scan_shared_libraries(so_dir, &err);
        std::cout << "Scan '" << so_dir << "': " << count << " .so-Module registriert";
        if (!err.empty()) std::cout << " (" << err << ")";
        std::cout << "\n";
    }

    for (const auto& reg : registrations) {
        if (!DspRegistry::instance().register_shared_library(reg.type_id, reg.path, &err)) {
            std::cerr << "Fehler bei --reg (" << reg.type_id << "=" << reg.path << "): " << err << "\n";
            return 1;
        }
        std::cout << "Registriert: '" << reg.type_id << "' -> " << reg.path << "\n";
    }

    if (list_dsp) {
        for (const auto& t : DspRegistry::instance().available_types()) {
            std::cout << "  " << t << "\n";
        }
        return 0;
    }

    const bool use_brain = !brain_task.empty();
    if (!use_brain && input_path.empty() && project_path.empty()) {
        std::cerr << "Fehler: Keine .mid-, .strk-Datei oder --brain-task angegeben.\n";
        print_usage(argv[0]);
        return 1;
    }

    constexpr int kBlockSize = 256;
    constexpr int kChannels = 2;

    Mixer mixer;
    double render_beats = 4.0;

    if (use_brain) {
        BrainPlanRequest req;
        req.host = brain_host;
        req.port = static_cast<uint16_t>(brain_port);
        req.request_id = "cli_" + std::to_string(brain_seed);
        req.task = brain_task;
        req.seed = brain_seed;
        req.variant_count = brain_vars;
        req.bpm = has_bpm ? bpm : 126.0;
        req.key = brain_key;
        req.scale = brain_scale;
        req.bars = brain_bars;
        req.dsp_module = dsp_type;
        req.neighbor_tracks = collect_neighbor_tracks(mixer, req.steps_per_bar);

        BrainClient client;
        const BrainPlanResponse resp = client.request_plan(req);
        if (!resp.ok) {
            std::cerr << "synapsBrain Fehler (" << resp.error_code << "): " << resp.error_message << "\n";
            return 1;
        }

        const double eff_bpm = has_bpm ? bpm : 126.0;
        const double eff_sr = has_sr ? sample_rate : 48000.0;
        mixer.configure(eff_bpm, eff_sr, kBlockSize, kChannels);
        mixer.set_master_gain(0.85f);

        std::cout << "synapsBrain OK | request_id=" << resp.request_id
                  << " seed_used=" << resp.seed_used
                  << " decision_id=" << resp.decision_id << "\n";

        if (!resp.structure_plan.empty()) {
            std::cout << "Strukturplan (" << resp.structure_plan.size() << " Sektionen):\n";
            for (const auto& sec : resp.structure_plan) {
                std::cout << "  - " << sec.section_id << " [" << sec.role << "] bars="
                          << sec.bars << " energy=" << sec.energy << "\n";
            }
        }

        Track& trk = mixer.add_track("trk_brain", "Brain Track");
        auto mod = DspRegistry::instance().create(dsp_type);
        if (!mod) {
            std::cerr << "Warnung: DSP-Modul '" << dsp_type
                      << "' nicht gefunden, Fallback auf 'test_tone'.\n";
            mod = DspRegistry::instance().create("test_tone");
        }
        if (mod) {
            mod->set_param("decay", 0.35f);
            mod->set_param("gain", 0.85f);
            trk.set_sound_module(std::move(mod));
        }

        if (!resp.candidates.empty()) {
            const std::size_t pick_idx = std::min<std::size_t>(
                static_cast<std::size_t>(brain_pick - 1),
                resp.candidates.size() - 1
            );
            const BrainCandidate& chosen = resp.candidates[pick_idx];
            std::cout << "Kandidaten erhalten: " << resp.candidates.size()
                      << " | gewaehlt #" << (pick_idx + 1) << " (" << chosen.candidate_id
                      << ", score=" << chosen.score << "): " << chosen.summary << "\n";

            MidiLoop lp = chosen.loop;
            if (lp.id.empty()) lp.id = "brain_loop_1";
            if (lp.length_beats <= 0.0) lp.length_beats = static_cast<double>(brain_bars * 4);
            const double len = lp.length_beats;
            const std::string loop_id = lp.id;
            mixer.add_loop(std::move(lp));

            TimelineClip clip;
            clip.id = "clip_brain_1";
            clip.loop_id = loop_id;
            clip.start_beat = 0.0;
            clip.length_beats = len;
            clip.loop_offset_beats = 0.0;
            trk.set_clips({clip});
            if (!chosen.automation_lanes.empty()) {
                trk.set_sound_automation_lanes(chosen.automation_lanes);
                std::cout << "Automation-Lanes gesetzt: " << chosen.automation_lanes.size() << "\n";
            }

            render_beats = (beats_arg > 0.0) ? beats_arg : std::max(4.0, len);
        } else {
            double cursor = 0.0;
            std::vector<TimelineClip> clips;
            MidiLoop sec_loop;
            sec_loop.id = "struct_pulse";
            sec_loop.name = "Structure Pulse";
            sec_loop.length_beats = 4.0;
            MidiNote n0{0.0, 0.25, 36, 110};
            sec_loop.notes.push_back(n0);
            mixer.add_loop(sec_loop);

            int idx = 0;
            for (const auto& sec : resp.structure_plan) {
                const double sec_beats = static_cast<double>(std::max(1, sec.bars) * 4);
                clips.push_back(TimelineClip{
                    "clip_sec_" + std::to_string(++idx),
                    "struct_pulse",
                    cursor,
                    sec_beats,
                    0.0
                });
                cursor += sec_beats;
            }
            trk.set_clips(clips);
            render_beats = (beats_arg > 0.0) ? beats_arg : std::max(16.0, cursor);
        }

        if (!project_path.empty()) {
            if (!save_project_file(project_path, mixer, &err)) {
                std::cerr << "Fehler beim Speichern des Projekts (" << project_path << "): " << err << "\n";
                return 1;
            }
            std::cout << "Projekt gespeichert: " << project_path << "\n";
        }
    } else {
        const std::string source_path = !input_path.empty() ? input_path : project_path;
        const bool is_strk_input = ends_with(source_path, ".strk");

        if (is_strk_input) {
            if (!load_project_file(source_path, mixer, &err)) {
                std::cerr << "Fehler beim Laden des Projekts (" << source_path << "): " << err << "\n";
                return 1;
            }

            const double eff_bpm = has_bpm ? bpm : mixer.bpm();
            const double eff_sr = has_sr ? sample_rate : mixer.sample_rate();
            mixer.configure(eff_bpm, eff_sr, kBlockSize, kChannels);
            render_beats = (beats_arg > 0.0) ? beats_arg : estimate_project_beats(mixer);

            std::cout << "Projekt geladen: " << source_path << "\n";
        } else {
            std::vector<MidiLoop> loops = load_midi_file_as_loops(source_path, &err);
            if (loops.empty()) {
                std::cerr << "Fehler beim Laden der MIDI-Datei (" << source_path << "): "
                          << (err.empty() ? "Keine Noten gefunden" : err) << "\n";
                return 1;
            }

            const double eff_bpm = has_bpm ? bpm : 132.0;
            const double eff_sr = has_sr ? sample_rate : 48000.0;

            mixer.configure(eff_bpm, eff_sr, kBlockSize, kChannels);
            mixer.set_master_gain(0.85f);

            std::vector<TimelineClip> clips;
            double cursor_beat = 0.0;
            std::size_t clip_idx = 0;

            for (auto& lp : loops) {
                const double len = (lp.length_beats > 0.0) ? lp.length_beats : 4.0;
                lp.length_beats = len;
                const std::string id = lp.id;
                mixer.add_loop(std::move(lp));

                TimelineClip clip;
                clip.id = "clip_" + std::to_string(++clip_idx);
                clip.loop_id = id;
                clip.start_beat = cursor_beat;
                clip.length_beats = len;
                clip.loop_offset_beats = 0.0;
                clips.push_back(std::move(clip));
                cursor_beat += len;
            }

            Track& trk = mixer.add_track("trk_midi", "MIDI Track");
            auto mod = DspRegistry::instance().create(dsp_type);
            if (!mod) {
                std::cerr << "Warnung: DSP-Modul '" << dsp_type
                          << "' nicht gefunden, Fallback auf 'test_tone'.\n";
                mod = DspRegistry::instance().create("test_tone");
            }
            if (mod) {
                mod->set_param("decay", 0.35f);
                mod->set_param("gain", 0.85f);
                trk.set_sound_module(std::move(mod));
            }
            trk.set_clips(clips);

            const std::string target_project = project_path.empty() ? "out_project.strk" : project_path;
            if (!save_project_file(target_project, mixer, &err)) {
                std::cerr << "Fehler beim Speichern des Projekts (" << target_project << "): " << err << "\n";
                return 1;
            }
            std::cout << "MIDI geladen: " << source_path << " (" << clips.size() << " Clips)\n"
                      << "Projekt gespeichert: " << target_project << "\n";

            render_beats = (beats_arg > 0.0) ? beats_arg : std::max(4.0, cursor_beat);
        }
    }

    if (!so_path.empty() && !mixer.tracks().empty()) {
        auto adapter = std::make_unique<SynapsDspAdapter>(dsp_type);
        if (!adapter->load_shared_library(so_path, &err)) {
            std::cerr << "Fehler beim Laden der Shared Library (" << so_path << "): " << err << "\n";
            return 1;
        }
        mixer.tracks().front()->set_sound_module(std::move(adapter));
        std::cout << "Shared Object geladen: " << so_path << "\n";
    }

    if (!overrides.empty() && !mixer.tracks().empty() && mixer.tracks().front()->sound_module()) {
        DspModule* active_mod = mixer.tracks().front()->sound_module();
        for (const auto& po : overrides) {
            active_mod->set_param(po.id, po.value);
        }
    }

    mixer.configure(mixer.bpm(), mixer.sample_rate(), kBlockSize, kChannels);
    mixer.reset(0.0);

    std::size_t total_frames = 0;
    const std::vector<float> audio = mixer.render_beats(render_beats, &total_frames);
    if (!write_wav_pcm16(wav_path, audio.data(), total_frames, kChannels, static_cast<int>(mixer.sample_rate()))) {
        std::cerr << "Fehler beim Schreiben der WAV-Datei: " << wav_path << "\n";
        return 1;
    }

    std::cout << "WAV gerendert: " << wav_path << " (" << total_frames << " Frames, "
              << render_beats << " Beats @ " << mixer.bpm() << " BPM)\n";
    return 0;
}
