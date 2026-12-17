#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct MidiNote {
    double start_beat = 0.0;
    double length_beats = 0.25;
    uint8_t note = 36;
    uint8_t velocity = 100;
};

struct MidiLoop {
    std::string id;
    std::string name;
    double length_beats = 4.0;
    std::vector<MidiNote> notes;
};

struct TimelineClip {
    std::string id;
    std::string loop_id;
    double start_beat = 0.0;
    double length_beats = 4.0;
    double loop_offset_beats = 0.0;
};

enum class InterpMode {
    Step,
    Linear,
    Smooth
};

struct AutomationPoint {
    double beat = 0.0;
    float value = 0.0f; // normiert 0.0f .. 1.0f
    InterpMode interp = InterpMode::Linear;
};

struct AutomationLane {
    std::string target_param;
    std::vector<AutomationPoint> points;
};
