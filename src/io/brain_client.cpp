#include "io/brain_client.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <sstream>
#include <sys/socket.h>
#include <sys/time.h>
#include <netdb.h>
#include <unistd.h>

namespace {

std::string json_escape(const std::string& s) {
    std::string out;
    out.reserve(s.size() + 8);
    for (unsigned char c : s) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b";  break;
            case '\f': out += "\\f";  break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
                    out += buf;
                } else {
                    out += static_cast<char>(c);
                }
                break;
        }
    }
    return out;
}

class JsonCursor {
public:
    explicit JsonCursor(const std::string& s) : s_(s), pos_(0) {}

    void skip_ws() {
        while (pos_ < s_.size() && std::isspace(static_cast<unsigned char>(s_[pos_]))) {
            ++pos_;
        }
    }

    char peek() {
        skip_ws();
        return pos_ < s_.size() ? s_[pos_] : '\0';
    }

    bool consume(char expected) {
        if (peek() == expected) {
            ++pos_;
            return true;
        }
        return false;
    }

    bool parse_string(std::string& out) {
        skip_ws();
        if (pos_ >= s_.size() || s_[pos_] != '"') return false;
        ++pos_;
        out.clear();
        while (pos_ < s_.size()) {
            char c = s_[pos_++];
            if (c == '"') return true;
            if (c == '\\') {
                if (pos_ >= s_.size()) return false;
                char esc = s_[pos_++];
                switch (esc) {
                    case '"':  out.push_back('"'); break;
                    case '\\': out.push_back('\\'); break;
                    case '/':  out.push_back('/'); break;
                    case 'b':  out.push_back('\b'); break;
                    case 'f':  out.push_back('\f'); break;
                    case 'n':  out.push_back('\n'); break;
                    case 'r':  out.push_back('\r'); break;
                    case 't':  out.push_back('\t'); break;
                    case 'u': {
                        if (pos_ + 4 > s_.size()) return false;
                        unsigned int cp = 0;
                        for (int i = 0; i < 4; ++i) {
                            char h = s_[pos_++];
                            cp <<= 4;
                            if (h >= '0' && h <= '9') cp |= static_cast<unsigned int>(h - '0');
                            else if (h >= 'a' && h <= 'f') cp |= static_cast<unsigned int>(h - 'a' + 10);
                            else if (h >= 'A' && h <= 'F') cp |= static_cast<unsigned int>(h - 'A' + 10);
                            else return false;
                        }
                        if (cp < 0x80) {
                            out.push_back(static_cast<char>(cp));
                        } else if (cp < 0x800) {
                            out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        } else {
                            out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                            out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                            out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                        }
                        break;
                    }
                    default: out.push_back(esc); break;
                }
            } else {
                out.push_back(c);
            }
        }
        return false;
    }

    bool parse_number(double& out) {
        skip_ws();
        std::size_t start = pos_;
        if (pos_ < s_.size() && (s_[pos_] == '-' || s_[pos_] == '+')) ++pos_;
        bool any_digit = false;
        while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
            ++pos_;
            any_digit = true;
        }
        if (pos_ < s_.size() && s_[pos_] == '.') {
            ++pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
                ++pos_;
                any_digit = true;
            }
        }
        if (pos_ < s_.size() && (s_[pos_] == 'e' || s_[pos_] == 'E')) {
            ++pos_;
            if (pos_ < s_.size() && (s_[pos_] == '-' || s_[pos_] == '+')) ++pos_;
            while (pos_ < s_.size() && std::isdigit(static_cast<unsigned char>(s_[pos_]))) {
                ++pos_;
            }
        }
        if (!any_digit) return false;
        char* endptr = nullptr;
        out = std::strtod(s_.c_str() + start, &endptr);
        if (endptr == s_.c_str() + start) return false;
        pos_ = static_cast<std::size_t>(endptr - s_.c_str());
        return true;
    }

    bool parse_bool(bool& out) {
        skip_ws();
        if (s_.compare(pos_, 4, "true") == 0) {
            pos_ += 4;
            out = true;
            return true;
        }
        if (s_.compare(pos_, 5, "false") == 0) {
            pos_ += 5;
            out = false;
            return true;
        }
        return false;
    }

    void skip_value() {
        char c = peek();
        if (c == '"') {
            std::string tmp;
            parse_string(tmp);
        } else if (c == '{') {
            ++pos_;
            if (!consume('}')) {
                while (pos_ < s_.size()) {
                    std::string k;
                    if (!parse_string(k)) break;
                    consume(':');
                    skip_value();
                    if (consume('}')) break;
                    if (!consume(',')) break;
                }
            }
        } else if (c == '[') {
            ++pos_;
            if (!consume(']')) {
                while (pos_ < s_.size()) {
                    skip_value();
                    if (consume(']')) break;
                    if (!consume(',')) break;
                }
            }
        } else if (c == 't' || c == 'f') {
            bool b = false;
            parse_bool(b);
        } else if (c == 'n') {
            if (s_.compare(pos_, 4, "null") == 0) pos_ += 4;
            else ++pos_;
        } else {
            double d = 0.0;
            if (!parse_number(d)) {
                if (pos_ < s_.size()) ++pos_;
            }
        }
    }

private:
    const std::string& s_;
    std::size_t pos_;
};

std::string http_post_raw(const std::string& host, uint16_t port, const std::string& path,
                          const std::string& body, int timeout_ms, int& out_http_status) {
    out_http_status = 0;

    char port_buf[16];
    std::snprintf(port_buf, sizeof(port_buf), "%u", static_cast<unsigned int>(port));

    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;

    addrinfo* res = nullptr;
    int gai_err = getaddrinfo(host.c_str(), port_buf, &hints, &res);
    if (gai_err != 0 || !res) {
        return {};
    }

    int sock = -1;
    for (addrinfo* rp = res; rp != nullptr; rp = rp->ai_next) {
        sock = socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
        if (sock < 0) continue;

        timeval tv{};
        tv.tv_sec = timeout_ms / 1000;
        tv.tv_usec = (timeout_ms % 1000) * 1000;
        setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(sock, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

        if (connect(sock, rp->ai_addr, rp->ai_addrlen) == 0) {
            break;
        }
        close(sock);
        sock = -1;
    }
    freeaddrinfo(res);

    if (sock < 0) {
        return {};
    }

    std::ostringstream req;
    req << "POST " << path << " HTTP/1.1\r\n"
        << "Host: " << host << ":" << port << "\r\n"
        << "Content-Type: application/json\r\n"
        << "Content-Length: " << body.size() << "\r\n"
        << "Connection: close\r\n\r\n"
        << body;

    const std::string req_str = req.str();
    std::size_t total_sent = 0;
    while (total_sent < req_str.size()) {
        ssize_t n = send(sock, req_str.data() + total_sent, req_str.size() - total_sent, 0);
        if (n <= 0) {
            close(sock);
            return {};
        }
        total_sent += static_cast<std::size_t>(n);
    }

    std::string raw_resp;
    char buf[4096];
    while (true) {
        ssize_t n = recv(sock, buf, sizeof(buf), 0);
        if (n > 0) {
            raw_resp.append(buf, static_cast<std::size_t>(n));
        } else {
            break;
        }
    }
    close(sock);

    const std::size_t hdr_end = raw_resp.find("\r\n\r\n");
    if (hdr_end == std::string::npos) {
        return {};
    }

    const std::string header = raw_resp.substr(0, hdr_end);
    const std::string resp_body = raw_resp.substr(hdr_end + 4);

    const std::size_t sp1 = header.find(' ');
    if (sp1 != std::string::npos) {
        out_http_status = std::atoi(header.c_str() + sp1 + 1);
    }

    return resp_body;
}

} // namespace

std::string BrainClient::build_request_json(const BrainPlanRequest& req) {
    const char q = '"';
    std::ostringstream oss;
    oss << "{"
        << q << "protocol_version" << q << ":1,"
        << q << "request_id" << q << ":" << q << json_escape(req.request_id) << q << ","
        << q << "task" << q << ":" << q << json_escape(req.task) << q << ","
        << q << "seed" << q << ":" << req.seed << ","
        << q << "variant_count" << q << ":" << std::max(1, req.variant_count) << ","
        << q << "project" << q << ":{"
        << q << "name" << q << ":" << q << json_escape(req.project_name) << q << ","
        << q << "bpm" << q << ":" << req.bpm << ","
        << q << "ppqn" << q << ":" << std::max(1, req.ppqn) << ","
        << q << "time_signature" << q << ":[" << std::max(1, req.beats_per_bar) << ",4],"
        << q << "key" << q << ":" << q << json_escape(req.key) << q << ","
        << q << "scale" << q << ":" << q << json_escape(req.scale) << q << ","
        << q << "goal_profile" << q << ":" << q << json_escape(req.goal_profile) << q << ","
        << q << "style" << q << ":" << q << json_escape(req.style) << q << ","
        << q << "manifest_source" << q << ":" << q << json_escape(req.manifest_source) << q << ","
        << q << "bundle_id" << q << ":" << q << json_escape(req.bundle_id) << q
        << "},"
        << q << "target" << q << ":{"
        << q << "section_id" << q << ":" << q << json_escape(req.section_id) << q << ","
        << q << "section_role" << q << ":" << q << json_escape(req.section_role) << q << ","
        << q << "bars" << q << ":" << std::max(1, req.bars) << ","
        << q << "track_id" << q << ":" << q << json_escape(req.track_id) << q << ","
        << q << "dsp_module" << q << ":" << q << json_escape(req.dsp_module) << q << ","
        << q << "steps_per_bar" << q << ":" << std::max(1, req.steps_per_bar) << ","
        << q << "locked" << q << ":" << (req.locked ? "true" : "false")
        << "},"
        << q << "context" << q << ":{"
        << q << "user_notes" << q << ":" << q << json_escape(req.user_notes) << q << ","
        << q << "neighbor_tracks" << q << ":[";
    for (std::size_t ti = 0; ti < req.neighbor_tracks.size(); ++ti) {
        const auto& nt = req.neighbor_tracks[ti];
        if (ti > 0) oss << ",";
        oss << "{"
            << q << "track_id" << q << ":" << q << json_escape(nt.track_id) << q << ","
            << q << "role" << q << ":" << q << json_escape(nt.role) << q << ","
            << q << "active_steps" << q << ":[";
        for (std::size_t si = 0; si < nt.active_steps.size(); ++si) {
            if (si > 0) oss << ",";
            oss << nt.active_steps[si];
        }
        oss << "]," << q << "midi_notes" << q << ":[";
        for (std::size_t ni = 0; ni < nt.midi_notes.size(); ++ni) {
            if (ni > 0) oss << ",";
            oss << nt.midi_notes[ni];
        }
        oss << "]}";
    }
    oss << "]}}";
    return oss.str();
}

BrainPlanResponse BrainClient::parse_response_json(const std::string& json_text, int http_status) {
    BrainPlanResponse resp;
    resp.http_status = http_status;

    JsonCursor cur(json_text);
    if (!cur.consume('{')) {
        resp.ok = false;
        resp.error_code = "INVALID_JSON";
        resp.error_message = "Antwort ist kein gültiges JSON-Objekt";
        return resp;
    }

    int default_ppqn = 96;
    int default_beats_per_bar = 4;
    std::string status_str;

    if (!cur.consume('}')) {
        while (true) {
            std::string key;
            if (!cur.parse_string(key)) break;
            if (!cur.consume(':')) break;

            if (key == "request_id") {
                cur.parse_string(resp.request_id);
            } else if (key == "status") {
                cur.parse_string(status_str);
            } else if (key == "seed_used") {
                double d = 0.0;
                if (cur.parse_number(d)) resp.seed_used = static_cast<int64_t>(d);
            } else if (key == "brain_meta" && cur.peek() == '{') {
                cur.consume('{');
                if (!cur.consume('}')) {
                    while (true) {
                        std::string mk;
                        if (!cur.parse_string(mk)) break;
                        cur.consume(':');
                        if (mk == "decision_id") cur.parse_string(resp.decision_id);
                        else if (mk == "preserve_module_preset") { bool b = true; if (cur.parse_bool(b)) resp.preserve_module_preset = b; else cur.skip_value(); }
                        else cur.skip_value();
                        if (cur.consume('}')) break;
                        if (!cur.consume(',')) break;
                    }
                }
            } else if (key == "error" && cur.peek() == '{') {
                cur.consume('{');
                if (!cur.consume('}')) {
                    while (true) {
                        std::string ek;
                        if (!cur.parse_string(ek)) break;
                        cur.consume(':');
                        if (ek == "code") cur.parse_string(resp.error_code);
                        else if (ek == "message") cur.parse_string(resp.error_message);
                        else cur.skip_value();
                        if (cur.consume('}')) break;
                        if (!cur.consume(',')) break;
                    }
                }
            } else if (key == "preserve_module_preset") {
                bool b = true;
                if (cur.parse_bool(b)) resp.preserve_module_preset = b;
                else cur.skip_value();
            } else if (key == "param_hints" && cur.peek() == '[') {
                cur.consume('[');
                if (!cur.consume(']')) {
                    while (true) {
                        if (cur.peek() == '{') {
                            cur.consume('{');
                            BrainParamHint hint;
                            if (!cur.consume('}')) {
                                while (true) {
                                    std::string hk;
                                    if (!cur.parse_string(hk)) break;
                                    cur.consume(':');
                                    double hd = 0.0;
                                    if (hk == "role") cur.parse_string(hint.role);
                                    else if (hk == "module_name") cur.parse_string(hint.module_name);
                                    else if (hk == "param_id") cur.parse_string(hint.param_id);
                                    else if (hk == "delta_ewma" && cur.parse_number(hd)) hint.delta_ewma = hd;
                                    else if (hk == "samples" && cur.parse_number(hd)) hint.samples = static_cast<int>(hd);
                                    else cur.skip_value();
                                    if (cur.consume('}')) break;
                                    if (!cur.consume(',')) break;
                                }
                            }
                            resp.param_hints.push_back(std::move(hint));
                        } else {
                            cur.skip_value();
                        }
                        if (cur.consume(']')) break;
                        if (!cur.consume(',')) break;
                    }
                }
            } else if (key == "structure_plan" && cur.peek() == '[') {
                cur.consume('[');
                if (!cur.consume(']')) {
                    while (true) {
                        if (cur.peek() == '{') {
                            cur.consume('{');
                            BrainSectionPlan sec;
                            if (!cur.consume('}')) {
                                while (true) {
                                    std::string sk;
                                    if (!cur.parse_string(sk)) break;
                                    cur.consume(':');
                                    double d = 0.0;
                                    if (sk == "section_id") cur.parse_string(sec.section_id);
                                    else if (sk == "role") cur.parse_string(sec.role);
                                    else if (sk == "bars" && cur.parse_number(d)) sec.bars = static_cast<int>(d);
                                    else if (sk == "energy" && cur.parse_number(d)) sec.energy = d;
                                    else cur.skip_value();
                                    if (cur.consume('}')) break;
                                    if (!cur.consume(',')) break;
                                }
                            }
                            resp.structure_plan.push_back(sec);
                        } else {
                            cur.skip_value();
                        }
                        if (cur.consume(']')) break;
                        if (!cur.consume(',')) break;
                    }
                }
            } else if (key == "candidates" && cur.peek() == '[') {
                cur.consume('[');
                if (!cur.consume(']')) {
                    while (true) {
                        if (cur.peek() == '{') {
                            cur.consume('{');
                            BrainCandidate cand;
                            int pat_bars = 4;
                            int pat_steps_per_bar = 16;
                            std::map<std::string, std::vector<AutomationPoint>> lane_map;

                            if (!cur.consume('}')) {
                                while (true) {
                                    std::string ck;
                                    if (!cur.parse_string(ck)) break;
                                    cur.consume(':');
                                    double d = 0.0;
                                    if (ck == "candidate_id") {
                                        cur.parse_string(cand.candidate_id);
                                        cand.loop.id = cand.candidate_id;
                                        cand.loop.name = cand.candidate_id;
                                    } else if (ck == "score" && cur.parse_number(d)) {
                                        cand.score = d;
                                    } else if (ck == "seed" && cur.parse_number(d)) {
                                        cand.seed = static_cast<int64_t>(d);
                                    } else if (ck == "summary") {
                                        cur.parse_string(cand.summary);
                                    } else if (ck == "suggested_module") {
                                        cur.parse_string(cand.suggested_module);
                                    } else if (ck == "suggested_preset") {
                                        cur.parse_string(cand.suggested_preset);
                                    } else if (ck == "dsp_match_source") {
                                        cur.parse_string(cand.dsp_match_source);
                                    } else if (ck == "bundle_id") {
                                        cur.parse_string(cand.bundle_id);
                                    } else if (ck == "pattern" && cur.peek() == '{') {
                                        cur.consume('{');
                                        if (!cur.consume('}')) {
                                            while (true) {
                                                std::string pk;
                                                if (!cur.parse_string(pk)) break;
                                                cur.consume(':');
                                                double pd = 0.0;
                                                if (pk == "bars" && cur.parse_number(pd)) {
                                                    pat_bars = std::max(1, static_cast<int>(pd));
                                                } else if (pk == "steps_per_bar" && cur.parse_number(pd)) {
                                                    pat_steps_per_bar = std::max(1, static_cast<int>(pd));
                                                } else if (pk == "notes" && cur.peek() == '[') {
                                                    cur.consume('[');
                                                    if (!cur.consume(']')) {
                                                        while (true) {
                                                            if (cur.peek() == '{') {
                                                                cur.consume('{');
                                                                double tick = 0.0;
                                                                double dur_ticks = 24.0;
                                                                int midi_note = 48;
                                                                double vel = 0.8;
                                                                if (!cur.consume('}')) {
                                                                    while (true) {
                                                                        std::string nk;
                                                                        if (!cur.parse_string(nk)) break;
                                                                        cur.consume(':');
                                                                        double nd = 0.0;
                                                                        if (nk == "tick" && cur.parse_number(nd)) tick = nd;
                                                                        else if (nk == "duration_ticks" && cur.parse_number(nd)) dur_ticks = nd;
                                                                        else if (nk == "midi" && cur.parse_number(nd)) midi_note = static_cast<int>(nd);
                                                                        else if (nk == "velocity" && cur.parse_number(nd)) vel = nd;
                                                                        else cur.skip_value();
                                                                        if (cur.consume('}')) break;
                                                                        if (!cur.consume(',')) break;
                                                                    }
                                                                }
                                                                MidiNote mn;
                                                                mn.start_beat = tick / static_cast<double>(default_ppqn);
                                                                mn.length_beats = std::max(0.03125, dur_ticks / static_cast<double>(default_ppqn));
                                                                mn.note = static_cast<uint8_t>(std::clamp(midi_note, 0, 127));
                                                                mn.velocity = static_cast<uint8_t>(std::clamp(static_cast<int>(vel * 127.0), 1, 127));
                                                                cand.loop.notes.push_back(mn);
                                                            } else {
                                                                cur.skip_value();
                                                            }
                                                            if (cur.consume(']')) break;
                                                            if (!cur.consume(',')) break;
                                                        }
                                                    }
                                                } else if (pk == "param_automation" && cur.peek() == '[') {
                                                    cur.consume('[');
                                                    if (!cur.consume(']')) {
                                                        while (true) {
                                                            if (cur.peek() == '{') {
                                                                cur.consume('{');
                                                                double tick = 0.0;
                                                                std::string param_name = "cutoff";
                                                                double val = 0.5;
                                                                if (!cur.consume('}')) {
                                                                    while (true) {
                                                                        std::string ak;
                                                                        if (!cur.parse_string(ak)) break;
                                                                        cur.consume(':');
                                                                        double ad = 0.0;
                                                                        if (ak == "tick" && cur.parse_number(ad)) tick = ad;
                                                                        else if (ak == "param") cur.parse_string(param_name);
                                                                        else if (ak == "value" && cur.parse_number(ad)) val = ad;
                                                                        else cur.skip_value();
                                                                        if (cur.consume('}')) break;
                                                                        if (!cur.consume(',')) break;
                                                                    }
                                                                }
                                                                AutomationPoint ap;
                                                                ap.beat = tick / static_cast<double>(default_ppqn);
                                                                ap.value = static_cast<float>(std::clamp(val, 0.0, 1.0));
                                                                ap.interp = InterpMode::Linear;
                                                                lane_map[param_name].push_back(ap);
                                                            } else {
                                                                cur.skip_value();
                                                            }
                                                            if (cur.consume(']')) break;
                                                            if (!cur.consume(',')) break;
                                                        }
                                                    }
                                                } else {
                                                    cur.skip_value();
                                                }
                                                if (cur.consume('}')) break;
                                                if (!cur.consume(',')) break;
                                            }
                                        }
                                    } else {
                                        cur.skip_value();
                                    }
                                    if (cur.consume('}')) break;
                                    if (!cur.consume(',')) break;
                                }
                            }

                            (void)pat_steps_per_bar;
                            cand.loop.length_beats = static_cast<double>(pat_bars * default_beats_per_bar);
                            for (auto& kv : lane_map) {
                                AutomationLane lane;
                                lane.target_param = kv.first;
                                lane.points = std::move(kv.second);
                                cand.automation_lanes.push_back(std::move(lane));
                            }
                            resp.candidates.push_back(std::move(cand));
                        } else {
                            cur.skip_value();
                        }
                        if (cur.consume(']')) break;
                        if (!cur.consume(',')) break;
                    }
                }
            } else {
                cur.skip_value();
            }

            if (cur.consume('}')) break;
            if (!cur.consume(',')) break;
        }
    }

    resp.ok = (http_status >= 200 && http_status < 300 && status_str == "ok");
    if (!resp.ok && resp.error_code.empty()) {
        resp.error_code = "PLAN_FAILED";
        resp.error_message = status_str.empty() ? "Keine gültige status-Antwort" : ("Status: " + status_str);
    }
    return resp;
}

BrainPlanResponse BrainClient::request_plan(const BrainPlanRequest& req) const {
    int http_status = 0;
    const std::string payload = build_request_json(req);
    const std::string raw_body = http_post_raw(req.host, req.port, "/api/track/plan", payload, req.timeout_ms, http_status);
    if (raw_body.empty()) {
        BrainPlanResponse err;
        err.ok = false;
        err.http_status = http_status;
        err.request_id = req.request_id;
        err.error_code = "NETWORK_ERROR";
        err.error_message = "Keine Antwort von synapsBrain (" + req.host + ":" + std::to_string(req.port) + ")";
        return err;
    }
    return parse_response_json(raw_body, http_status);
}

#include <atomic>
#include <chrono>
#include <filesystem>
#include <fstream>

bool append_param_delta_outbox(const std::string& take_id,
                               const std::string& role,
                               const std::string& module_name,
                               const std::string& param_id,
                               double delta,
                               const std::string& outbox_path) {
    if (module_name.empty() || param_id.empty()) return false;
    static std::atomic<uint64_t> seq{0};
    const auto now_sec = std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
    const uint64_t n = seq.fetch_add(1, std::memory_order_relaxed) + 1;
    std::error_code ec;
    const std::filesystem::path p(outbox_path);
    if (p.has_parent_path()) std::filesystem::create_directories(p.parent_path(), ec);
    std::ofstream out(p, std::ios::app);
    if (!out.is_open()) return false;
    out << "{"
        << "\"event_id\":\"trk_pdelta_" << now_sec << "_" << n << "\","
        << "\"event_type\":\"param_delta\","
        << "\"take_id\":\"" << json_escape(take_id.empty() ? "take_live" : take_id) << "\","
        << "\"source\":\"synapsTRACK\","
        << "\"module_name\":\"" << json_escape(module_name) << "\","
        << "\"context\":{\"role\":\"" << json_escape(role.empty() ? "unknown" : role) << "\"},"
        << "\"payload\":{\"param_id\":\"" << json_escape(param_id) << "\",\"delta\":" << delta << "},"
        << "\"ts\":" << now_sec
        << "}\n";
    return static_cast<bool>(out);
}
