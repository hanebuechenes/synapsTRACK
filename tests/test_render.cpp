#include "dsp/dsp_registry.hpp"
#include "io/project_io.hpp"
#include "io/wav_writer.hpp"
#include "mix/mixer.hpp"
#include "seq/midi_types.hpp"

#include <iostream>
#include <string>
#include <vector>

int run_render_test() {
    constexpr double kBpm = 132.0;
    constexpr double kSampleRate = 48000.0;
    constexpr int kBlockSize = 256;
    constexpr int kChannels = 2;
    constexpr double kRenderBeats = 16.0;
    const std::string kProjectFile = "test_project.strk";
    const std::string kOutWav = "test_render.wav";

    Mixer source_mixer;
    source_mixer.configure(kBpm, kSampleRate, kBlockSize, kChannels);
    source_mixer.set_master_gain(0.85f);

    MidiLoop kick_loop;
    kick_loop.id = "kick_44";
    kick_loop.name = "Kick 4/4";
    kick_loop.length_beats = 4.0;
    for (int beat = 0; beat < 4; ++beat) {
        MidiNote n;
        n.start_beat = static_cast<double>(beat);
        n.length_beats = 0.25;
        n.note = 36;
        n.velocity = 118;
        kick_loop.notes.push_back(n);
    }

    source_mixer.add_loop(kick_loop);

    Track& kick_track = source_mixer.add_track("trk_kick", "Kick");
    auto kick_mod = DspRegistry::instance().create("synaps_deep_kick");
    if (kick_mod) {
        kick_mod->set_param("pitch", 0.35f);
        kick_mod->set_param("decay", 0.35f);
        kick_mod->set_param("drive", 0.30f);
        kick_mod->set_param("gain", 0.90f);
        kick_track.set_sound_module(std::move(kick_mod));
    }
    kick_track.set_clips({TimelineClip{"clip_k1", "kick_44", 0.0, 16.0, 0.0}});

    std::string io_err;
    if (!save_project_file(kProjectFile, source_mixer, &io_err)) {
        std::cerr << "Fehler beim Speichern: " << io_err << "\n";
        return 1;
    }

    Mixer loaded_mixer;
    if (!load_project_file(kProjectFile, loaded_mixer, &io_err)) {
        std::cerr << "Fehler beim Laden: " << io_err << "\n";
        return 1;
    }
    loaded_mixer.configure(kBpm, kSampleRate, kBlockSize, kChannels);
    loaded_mixer.reset(0.0);

    std::size_t total_frames = 0;
    const std::vector<float> audio = loaded_mixer.render_beats(kRenderBeats, &total_frames);
    if (!write_wav_pcm16(kOutWav, audio.data(), total_frames, kChannels, static_cast<int>(kSampleRate))) {
        std::cerr << "Fehler beim Schreiben von " << kOutWav << "\n";
        return 1;
    }

    std::cout << "Render-Test OK -> " << kOutWav << "\n";
    return 0;
}

#ifdef SYNAPSTRACK_TEST_MAIN
int main() {
    return run_render_test();
}
#endif
