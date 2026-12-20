#pragma once

#include "mix/track.hpp"
#include "seq/midi_types.hpp"

#include <cstddef>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

class Mixer {
public:
    Mixer() = default;

    void configure(double bpm, double sample_rate, int max_block_size = 512, int num_channels = 2);

    void set_bpm(double bpm);
    double bpm() const { return bpm_; }

    double sample_rate() const { return sample_rate_; }
    int num_channels() const { return num_channels_; }

    void set_master_gain(float gain) { master_gain_ = gain; }
    float master_gain() const { return master_gain_; }

    void add_loop(MidiLoop loop);
    const std::unordered_map<std::string, MidiLoop>& loops() const { return loops_; }

    Track& add_track(const std::string& id, const std::string& name = "");
    std::vector<std::unique_ptr<Track>>& tracks() { return tracks_; }
    const std::vector<std::unique_ptr<Track>>& tracks() const { return tracks_; }

    void set_loop_region(bool enabled, double start_beat, double end_beat);
    void reset(double start_beat = 0.0);

    // Rendert einen kompletten Block aller Spuren in out_interleaved (Größe: num_frames * num_channels)
    void render_block(std::size_t start_sample, int num_frames, float* out_interleaved);

    // Rendert eine Länge in Beats komplett in einen interleaved Sample-Puffer
    std::vector<float> render_beats(double total_beats, std::size_t* out_total_frames = nullptr);

private:
    double bpm_ = 132.0;
    double sample_rate_ = 48000.0;
    int max_block_size_ = 512;
    int num_channels_ = 2;
    float master_gain_ = 1.0f;

    std::unordered_map<std::string, MidiLoop> loops_;
    std::vector<std::unique_ptr<Track>> tracks_;
};
