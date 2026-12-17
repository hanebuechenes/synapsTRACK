#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>

struct MidiEvent {
    uint32_t sample_offset = 0;
    uint8_t status = 0; // 0x90 = Note On, 0x80 = Note Off, 0xB0 = CC
    uint8_t data1 = 0;
    uint8_t data2 = 0;
};

class DspModule {
public:
    virtual ~DspModule() = default;

    virtual std::string type_id() const = 0;
    virtual void prepare(double sample_rate, int max_block_size) = 0;
    virtual void reset() = 0;

    virtual void set_param(const std::string& key, float value) = 0;
    virtual float get_param(const std::string& key) const = 0;
    virtual std::unordered_map<std::string, float> get_all_params() const = 0;

    virtual void process(const MidiEvent* events,
                         std::size_t event_count,
                         float* out_interleaved,
                         int num_frames,
                         int num_channels,
                         bool accumulate = false) = 0;
};
