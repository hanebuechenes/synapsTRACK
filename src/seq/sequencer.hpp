#pragma once

#include "dsp/dsp_module.hpp"
#include "seq/midi_types.hpp"

#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

struct ParameterAutomationSample {
    std::string param_name;
    float value = 0.0f;
};

struct SequencerBlockOutput {
    std::vector<MidiEvent> midi_events;
    std::vector<ParameterAutomationSample> automations;
};

class Sequencer {
public:
    Sequencer() = default;

    void configure(double bpm, double sample_rate);
    void set_bpm(double bpm);
    double bpm() const { return bpm_; }

    void set_sample_rate(double sample_rate);
    double sample_rate() const { return sample_rate_; }

    void set_loops(const std::unordered_map<std::string, MidiLoop>& loops);
    void set_clips(const std::vector<TimelineClip>& clips);
    void set_automation_lanes(const std::vector<AutomationLane>& lanes);

    void set_loop_region(bool enabled, double start_beat, double end_beat);
    void reset(double start_beat = 0.0);

    // Wandelt eine Beat-Position in die exakte Sample-Position um
    double beat_to_sample(double beat) const;

    // Wandelt eine Sample-Position in die Beat-Position um
    double sample_to_beat(std::size_t sample_index) const;

    // Interpoliert eine AutomationLane an einer gegebenen Beat-Position
    static float evaluate_automation_lane(const AutomationLane& lane, double beat);

    // Erzeugt MIDI-Events und Automationswerte für einen Audio-Block [start_sample, start_sample + num_frames)
    SequencerBlockOutput render_block(std::size_t start_sample, int num_frames) const;

private:
    double bpm_ = 132.0;
    double sample_rate_ = 48000.0;

    bool loop_enabled_ = false;
    double loop_start_beat_ = 0.0;
    double loop_end_beat_ = 16.0;

    std::unordered_map<std::string, MidiLoop> loops_;
    std::vector<TimelineClip> clips_;
    std::vector<AutomationLane> automation_lanes_;
};
