#pragma once

#include "dsp/dsp_module.hpp"
#include "seq/midi_types.hpp"
#include "seq/sequencer.hpp"

#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

struct EffectSlot {
    std::string name;
    std::unique_ptr<DspModule> module;
    bool bypass = false;
    std::vector<AutomationLane> automation_lanes;
};

class Track {
public:
    explicit Track(std::string id, std::string name = "");

    const std::string& id() const { return id_; }
    const std::string& name() const { return name_; }
    void set_name(const std::string& name) { name_ = name; }

    void set_sound_module(std::unique_ptr<DspModule> module);
    DspModule* sound_module() { return sound_module_.get(); }
    const DspModule* sound_module() const { return sound_module_.get(); }

    void add_effect(std::string name, std::unique_ptr<DspModule> module);
    std::vector<EffectSlot>& effects() { return effects_; }
    const std::vector<EffectSlot>& effects() const { return effects_; }

    void set_loops(const std::unordered_map<std::string, MidiLoop>& loops);
    void set_loop_region(bool enabled, double start_beat, double end_beat);
    void set_clips(const std::vector<TimelineClip>& clips);
    const std::vector<TimelineClip>& clips() const { return clips_; }

    void set_sound_automation_lanes(const std::vector<AutomationLane>& lanes);
    std::vector<AutomationLane>& sound_automation_lanes() { return sound_automation_lanes_; }
    const std::vector<AutomationLane>& sound_automation_lanes() const { return sound_automation_lanes_; }

    void set_bpm(double bpm);
    void prepare(double sample_rate, int max_block_size);
    void reset(double start_beat = 0.0);

    void set_gain(float gain) { gain_ = gain; }
    float gain() const { return gain_; }

    // -1.0f = links, 0.0f = mitte, +1.0f = rechts
    void set_pan(float pan) { pan_ = pan; }
    float pan() const { return pan_; }

    void set_mute(bool mute) { mute_ = mute; }
    bool mute() const { return mute_; }

    void set_solo(bool solo) { solo_ = solo; }
    bool solo() const { return solo_; }

    // Rendert einen Stereo-Block und addiert auf out_interleaved (sofern nicht gemutet/ausgeblendet)
    void render_block(std::size_t start_sample,
                      int num_frames,
                      int num_channels,
                      bool any_solo_active,
                      float* out_interleaved);

private:
    std::string id_;
    std::string name_;

    std::unique_ptr<DspModule> sound_module_;
    std::vector<EffectSlot> effects_;

    Sequencer sequencer_;
    std::vector<TimelineClip> clips_;
    std::vector<AutomationLane> sound_automation_lanes_;

    double sample_rate_ = 48000.0;
    int max_block_size_ = 512;

    float gain_ = 1.0f;
    float pan_ = 0.0f;
    bool mute_ = false;
    bool solo_ = false;

    std::vector<float> track_buffer_;
};
