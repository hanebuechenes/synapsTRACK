#include "seq/sequencer.hpp"

#include <algorithm>
#include <cmath>

namespace {

float apply_interp(float v0, float v1, double t, InterpMode mode) {
    const double clamped_t = std::clamp(t, 0.0, 1.0);
    switch (mode) {
        case InterpMode::Step:
            return v0;
        case InterpMode::Linear:
            return static_cast<float>(static_cast<double>(v0) + (static_cast<double>(v1) - static_cast<double>(v0)) * clamped_t);
        case InterpMode::Smooth: {
            const double smooth_t = clamped_t * clamped_t * (3.0 - 2.0 * clamped_t);
            return static_cast<float>(static_cast<double>(v0) + (static_cast<double>(v1) - static_cast<double>(v0)) * smooth_t);
        }
    }
    return v0;
}

} // namespace

void Sequencer::configure(double bpm, double sample_rate) {
    set_bpm(bpm);
    set_sample_rate(sample_rate);
}

void Sequencer::set_bpm(double bpm) {
    bpm_ = (bpm > 1.0) ? bpm : 120.0;
}

void Sequencer::set_sample_rate(double sample_rate) {
    sample_rate_ = (sample_rate > 1000.0) ? sample_rate : 48000.0;
}

void Sequencer::set_loops(const std::unordered_map<std::string, MidiLoop>& loops) {
    loops_ = loops;
}

void Sequencer::set_clips(const std::vector<TimelineClip>& clips) {
    clips_ = clips;
}

void Sequencer::set_automation_lanes(const std::vector<AutomationLane>& lanes) {
    automation_lanes_ = lanes;
}

void Sequencer::set_loop_region(bool enabled, double start_beat, double end_beat) {
    loop_enabled_ = enabled && (end_beat > start_beat);
    loop_start_beat_ = start_beat;
    loop_end_beat_ = end_beat;
}

void Sequencer::reset(double /*start_beat*/) {
    // Zustandslose Block-Auswertung anhand Sample-Position; Platzhalter für künftige Gate-/Legato-States
}

double Sequencer::beat_to_sample(double beat) const {
    const double samples_per_beat = (60.0 * sample_rate_) / bpm_;
    return beat * samples_per_beat;
}

double Sequencer::sample_to_beat(std::size_t sample_index) const {
    const double beats_per_second = bpm_ / 60.0;
    const double seconds = static_cast<double>(sample_index) / sample_rate_;
    return seconds * beats_per_second;
}

float Sequencer::evaluate_automation_lane(const AutomationLane& lane, double beat) {
    if (lane.points.empty()) {
        return 0.0f;
    }

    if (lane.points.size() == 1) {
        return lane.points.front().value;
    }

    if (beat <= lane.points.front().beat) {
        return lane.points.front().value;
    }

    if (beat >= lane.points.back().beat) {
        return lane.points.back().value;
    }

    for (std::size_t i = 0; i + 1 < lane.points.size(); ++i) {
        const AutomationPoint& p0 = lane.points[i];
        const AutomationPoint& p1 = lane.points[i + 1];

        if (beat >= p0.beat && beat <= p1.beat) {
            const double span = p1.beat - p0.beat;
            if (span <= 0.0) {
                return p1.value;
            }
            const double t = (beat - p0.beat) / span;
            return apply_interp(p0.value, p1.value, t, p0.interp);
        }
    }

    return lane.points.back().value;
}

SequencerBlockOutput Sequencer::render_block(std::size_t start_sample, int num_frames) const {
    SequencerBlockOutput out;
    if (num_frames <= 0) {
        return out;
    }

    const double block_start_beat = sample_to_beat(start_sample);
    const double block_end_beat = sample_to_beat(start_sample + static_cast<std::size_t>(num_frames));

    // 1. Automation am Block-Anfang auswerten (optional Loop-Bereich berücksichtigen)
    double eval_beat = block_start_beat;
    if (loop_enabled_) {
        const double loop_len = loop_end_beat_ - loop_start_beat_;
        if (eval_beat >= loop_start_beat_ && loop_len > 0.0) {
            eval_beat = loop_start_beat_ + std::fmod(eval_beat - loop_start_beat_, loop_len);
        }
    }

    out.automations.reserve(automation_lanes_.size());
    for (const auto& lane : automation_lanes_) {
        ParameterAutomationSample sample;
        sample.param_name = lane.target_param;
        sample.value = evaluate_automation_lane(lane, eval_beat);
        out.automations.push_back(std::move(sample));
    }

    // 2. MIDI-Events aus Clips im Fenster [block_start_beat, block_end_beat) sammeln
    for (const auto& clip : clips_) {
        if (clip.length_beats <= 0.0) {
            continue;
        }

        const auto loop_it = loops_.find(clip.loop_id);
        if (loop_it == loops_.end()) {
            continue;
        }

        const MidiLoop& loop = loop_it->second;
        if (loop.length_beats <= 0.0 || loop.notes.empty()) {
            continue;
        }

        const double clip_end_beat = clip.start_beat + clip.length_beats;
        if (clip_end_beat <= block_start_beat || clip.start_beat >= block_end_beat) {
            continue;
        }

        // Loop-Wiederholungen innerhalb des Clips durchgehen
        const double first_rel_beat = std::max(0.0, block_start_beat - clip.start_beat);
        const std::size_t start_iter = static_cast<std::size_t>(std::floor(first_rel_beat / loop.length_beats));
        const std::size_t end_iter = static_cast<std::size_t>(std::floor((clip.length_beats - 1e-9) / loop.length_beats));

        for (std::size_t iter = start_iter; iter <= end_iter; ++iter) {
            const double cycle_start_in_clip = static_cast<double>(iter) * loop.length_beats;

            for (const auto& note : loop.notes) {
                const double note_rel_start = cycle_start_in_clip + note.start_beat - clip.loop_offset_beats;
                if (note_rel_start < 0.0 || note_rel_start >= clip.length_beats) {
                    continue;
                }

                const double abs_note_on_beat = clip.start_beat + note_rel_start;
                const double note_len = std::max(0.001, note.length_beats);
                const double abs_note_off_beat = std::min(clip_end_beat, abs_note_on_beat + note_len);

                // Note On innerhalb dieses Blocks
                if (abs_note_on_beat >= block_start_beat && abs_note_on_beat < block_end_beat) {
                    const double exact_sample = beat_to_sample(abs_note_on_beat);
                    const uint32_t offset = static_cast<uint32_t>(
                        std::clamp(static_cast<long>(std::llround(exact_sample)) - static_cast<long>(start_sample),
                                   0L,
                                   static_cast<long>(num_frames - 1)));

                    MidiEvent ev;
                    ev.sample_offset = offset;
                    ev.status = 0x90;
                    ev.data1 = note.note;
                    ev.data2 = note.velocity;
                    out.midi_events.push_back(ev);
                }

                // Note Off innerhalb dieses Blocks
                if (abs_note_off_beat >= block_start_beat && abs_note_off_beat < block_end_beat) {
                    const double exact_sample = beat_to_sample(abs_note_off_beat);
                    const uint32_t offset = static_cast<uint32_t>(
                        std::clamp(static_cast<long>(std::llround(exact_sample)) - static_cast<long>(start_sample),
                                   0L,
                                   static_cast<long>(num_frames - 1)));

                    MidiEvent ev;
                    ev.sample_offset = offset;
                    ev.status = 0x80;
                    ev.data1 = note.note;
                    ev.data2 = 0;
                    out.midi_events.push_back(ev);
                }
            }
        }
    }

    // Nach sample_offset sortieren, damit DSP-Module Events chronologisch verarbeiten
    std::stable_sort(out.midi_events.begin(), out.midi_events.end(),
                     [](const MidiEvent& a, const MidiEvent& b) {
                         return a.sample_offset < b.sample_offset;
                     });

    return out;
}
