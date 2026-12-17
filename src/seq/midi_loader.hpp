#pragma once

#include "seq/midi_types.hpp"

#include <string>
#include <vector>

std::vector<MidiLoop> load_midi_file_as_loops(const std::string& path, std::string* out_error = nullptr);
