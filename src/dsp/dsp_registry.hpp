#pragma once

#include "dsp/dsp_module.hpp"

#include <cstddef>
#include <functional>
#include <memory>
#include <string>
#include <unordered_map>
#include <vector>

class DspRegistry {
public:
    using FactoryFn = std::function<std::unique_ptr<DspModule>()>;

    static DspRegistry& instance();

    void register_module(const std::string& type_id, FactoryFn factory);
    bool register_shared_library(const std::string& type_id,
                                 const std::string& so_path,
                                 std::string* out_error = nullptr);
    std::size_t scan_shared_libraries(const std::string& dir_path,
                                      std::string* out_error = nullptr);

    std::unique_ptr<DspModule> create(const std::string& type_id) const;
    std::vector<std::string> available_types() const;

private:
    DspRegistry();

    std::unordered_map<std::string, FactoryFn> factories_;
};
