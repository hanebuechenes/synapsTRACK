#pragma once

#include "seq/midi_types.hpp"

#include <cstdint>
#include <string>
#include <vector>

struct BrainNeighborTrack {
    std::string track_id;
    std::string role = "groove";
    std::vector<int> active_steps;
    std::vector<int> midi_notes;
};

struct BrainPlanRequest {
    std::string host = "10.1.1.190";
    uint16_t port = 8766;
    int timeout_ms = 2500;

    std::string request_id = "req_track_001";
    std::string task = "generate_variants"; // "structure" | "loop" | "melody" | "generate_variants"
    int64_t seed = 420783;
    int variant_count = 3;

    std::string project_name = "synaps_track";
    double bpm = 126.0;
    int ppqn = 96;
    int beats_per_bar = 4;
    std::string key = "F";
    std::string scale = "minor";
    std::string goal_profile = "balanced";
    std::string style = "hypnotic_techno";
    std::string manifest_source = "live"; // "live" | "bundles" | "dub64"
    std::string bundle_id;

    std::string section_id = "sec_groove_a";
    std::string section_role = "main_groove";
    int bars = 4;
    std::string track_id = "trk_dub_chord";
    std::string dsp_module = "dub_chord";
    int steps_per_bar = 16;
    bool locked = false;
    std::string user_notes;
    std::vector<BrainNeighborTrack> neighbor_tracks;
};

struct BrainSectionPlan {
    std::string section_id;
    std::string role;
    int bars = 8;
    double energy = 0.5;
};

struct BrainCandidate {
    std::string candidate_id;
    double score = 0.0;
    int64_t seed = 0;
    std::string summary;
    std::string suggested_module;
    std::string suggested_preset;
    std::string dsp_match_source;
    std::string bundle_id;
    MidiLoop loop;
    std::vector<AutomationLane> automation_lanes;
};

struct BrainParamHint {
    std::string role;
    std::string module_name;
    std::string param_id;
    double delta_ewma = 0.0;
    int samples = 0;
};

struct BrainPlanResponse {
    bool ok = false;
    int http_status = 0;
    std::string request_id;
    int64_t seed_used = 0;
    std::string decision_id;
    std::string error_code;
    std::string error_message;
    bool preserve_module_preset = true;
    std::vector<BrainParamHint> param_hints;
    std::vector<BrainSectionPlan> structure_plan;
    std::vector<BrainCandidate> candidates;
};

class BrainClient {
public:
    static std::string build_request_json(const BrainPlanRequest& req);
    static BrainPlanResponse parse_response_json(const std::string& json_text, int http_status = 200);
    BrainPlanResponse request_plan(const BrainPlanRequest& req) const;
};

bool append_param_delta_outbox(const std::string& take_id,
                               const std::string& role,
                               const std::string& module_name,
                               const std::string& param_id,
                               double delta,
                               const std::string& outbox_path = "/opt/synapsTRACK/data/outbox.jsonl");
