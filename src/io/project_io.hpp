#pragma once

#include "mix/mixer.hpp"

#include <string>

bool save_project_file(const std::string& path, const Mixer& mixer, std::string* out_error = nullptr);
bool load_project_file(const std::string& path, Mixer& mixer, std::string* out_error = nullptr);
