#include "seq/midi_loader.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <unordered_map>

namespace {

bool read_u16_be(std::ifstream& in, uint16_t& out) {
    uint8_t buf[2];
    if (!in.read(reinterpret_cast<char*>(buf), 2)) {
        return false;
    }
    out = static_cast<uint16_t>((static_cast<uint16_t>(buf[0]) << 8) | static_cast<uint16_t>(buf[1]));
    return true;
}

bool read_u32_be(std::ifstream& in, uint32_t& out) {
    uint8_t buf[4];
    if (!in.read(reinterpret_cast<char*>(buf), 4)) {
        return false;
    }
    out = (static_cast<uint32_t>(buf[0]) << 24) |
          (static_cast<uint32_t>(buf[1]) << 16) |
          (static_cast<uint32_t>(buf[2]) << 8)  |
          static_cast<uint32_t>(buf[3]);
    return true;
}

bool read_vlq(const uint8_t* data, std::size_t size, std::size_t& pos, uint32_t& out_val) {
    out_val = 0;
    for (int i = 0; i < 4; ++i) {
        if (pos >= size) {
            return false;
        }
        const uint8_t b = data[pos++];
        out_val = (out_val << 7) | static_cast<uint32_t>(b & 0x7Fu);
        if ((b & 0x80u) == 0) {
            return true;
        }
    }
    return false;
}

struct ActiveNote {
    double start_beat = 0.0;
    uint8_t velocity = 100;
};

} // namespace

std::vector<MidiLoop> load_midi_file_as_loops(const std::string& path, std::string* out_error) {
    auto fail = [&](const std::string& msg) -> std::vector<MidiLoop> {
        if (out_error) {
            *out_error = msg;
        }
        return {};
    };

    std::ifstream in(path, std::ios::binary);
    if (!in.is_open()) {
        return fail("Kann MIDI-Datei nicht oeffnen: " + path);
    }

    char chunk_id[4];
    uint32_t chunk_len = 0;
    if (!in.read(chunk_id, 4) || std::string(chunk_id, 4) != "MThd" || !read_u32_be(in, chunk_len) || chunk_len < 6) {
        return fail("Ungueltiger MThd-Header");
    }

    uint16_t format = 0;
    uint16_t num_tracks = 0;
    uint16_t division = 0;
    if (!read_u16_be(in, format) || !read_u16_be(in, num_tracks) || !read_u16_be(in, division)) {
        return fail("Konnte MThd-Felder nicht lesen");
    }

    if (chunk_len > 6) {
        in.seekg(static_cast<std::streamoff>(chunk_len - 6), std::ios::cur);
    }

    if (division & 0x8000u) {
        return fail("SMPTE-Timecode wird aktuell nicht unterstuetzt (nur PPQ)");
    }
    const double ppq = (division > 0) ? static_cast<double>(division) : 480.0;

    std::vector<MidiLoop> loops;
    for (uint16_t t = 0; t < num_tracks; ++t) {
        if (!in.read(chunk_id, 4) || !read_u32_be(in, chunk_len)) {
            break;
        }
        if (std::string(chunk_id, 4) != "MTrk") {
            in.seekg(static_cast<std::streamoff>(chunk_len), std::ios::cur);
            continue;
        }

        std::vector<uint8_t> track_data(chunk_len);
        if (!in.read(reinterpret_cast<char*>(track_data.data()), static_cast<std::streamsize>(chunk_len))) {
            return fail("Unerwartetes Dateiende in MTrk");
        }

        std::size_t pos = 0;
        uint64_t abs_ticks = 0;
        uint8_t running_status = 0;
        std::string track_name = "MIDI Track " + std::to_string(t + 1);
        std::unordered_map<uint8_t, ActiveNote> active_notes;
        std::vector<MidiNote> notes;
        double max_beat = 0.0;

        while (pos < track_data.size()) {
            uint32_t delta = 0;
            if (!read_vlq(track_data.data(), track_data.size(), pos, delta)) {
                break;
            }
            abs_ticks += delta;
            const double cur_beat = static_cast<double>(abs_ticks) / ppq;

            if (pos >= track_data.size()) {
                break;
            }

            uint8_t status = track_data[pos];
            if (status == 0xFF) {
                // Meta-Event
                ++pos;
                if (pos >= track_data.size()) break;
                const uint8_t meta_type = track_data[pos++];
                uint32_t meta_len = 0;
                if (!read_vlq(track_data.data(), track_data.size(), pos, meta_len)) break;
                if (pos + meta_len > track_data.size()) break;

                if (meta_type == 0x03 && meta_len > 0) {
                    track_name.assign(reinterpret_cast<const char*>(track_data.data() + pos), meta_len);
                }
                pos += meta_len;
                continue;
            }

            if (status == 0xF0 || status == 0xF7) {
                // SysEx
                ++pos;
                uint32_t sysex_len = 0;
                if (!read_vlq(track_data.data(), track_data.size(), pos, sysex_len)) break;
                if (pos + sysex_len > track_data.size()) break;
                pos += sysex_len;
                running_status = 0;
                continue;
            }

            if ((status & 0x80u) != 0) {
                running_status = status;
                ++pos;
            } else {
                status = running_status;
            }

            if (status == 0) {
                break;
            }

            const uint8_t msg_type = status & 0xF0u;
            const auto data_bytes_for = [](uint8_t m) -> std::size_t {
                if (m == 0xC0u || m == 0xD0u) return 1;
                if (m == 0x80u || m == 0x90u || m == 0xA0u || m == 0xB0u || m == 0xE0u) return 2;
                return 0;
            };

            const std::size_t needed = data_bytes_for(msg_type);
            if (pos + needed > track_data.size()) {
                break;
            }

            const uint8_t d1 = (needed >= 1) ? track_data[pos] : 0;
            const uint8_t d2 = (needed >= 2) ? track_data[pos + 1] : 0;
            pos += needed;

            if (msg_type == 0x90u && d2 > 0) {
                active_notes[d1] = ActiveNote{cur_beat, d2};
            } else if (msg_type == 0x80u || (msg_type == 0x90u && d2 == 0)) {
                const auto it = active_notes.find(d1);
                if (it != active_notes.end()) {
                    MidiNote n;
                    n.start_beat = it->second.start_beat;
                    n.length_beats = std::max(0.01, cur_beat - it->second.start_beat);
                    n.note = d1;
                    n.velocity = it->second.velocity;
                    max_beat = std::max(max_beat, n.start_beat + n.length_beats);
                    notes.push_back(n);
                    active_notes.erase(it);
                }
            }
        }

        // Offene Noten am Track-Ende sauber schließen
        for (const auto& kv : active_notes) {
            MidiNote n;
            n.start_beat = kv.second.start_beat;
            n.length_beats = 0.25;
            n.note = kv.first;
            n.velocity = kv.second.velocity;
            max_beat = std::max(max_beat, n.start_beat + n.length_beats);
            notes.push_back(n);
        }

        if (!notes.empty()) {
            std::sort(notes.begin(), notes.end(), [](const MidiNote& a, const MidiNote& b) {
                return a.start_beat < b.start_beat;
            });

            MidiLoop loop;
            loop.id = "midi_trk_" + std::to_string(t + 1);
            loop.name = track_name;
            // Auf naechsten vollen Takt (4 Beats) runden, mindestens 4 Beats
            const double rounded_beats = std::max(4.0, std::ceil(max_beat / 4.0) * 4.0);
            loop.length_beats = rounded_beats;
            loop.notes = std::move(notes);
            loops.push_back(std::move(loop));
        }
    }

    return loops;
}
