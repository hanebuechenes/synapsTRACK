#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace synaps::track {

struct AutomationKeyframe {
    uint16_t bar = 0;
    float step_offset = 0.0f;
    float value_norm = 0.0f;
    float tension = 0.0f;
    uint8_t curve_type = 1; // 0=step, 1=linear, 2=smooth_slew, 3=bezier
};

struct AutomationBinding {
    uint32_t module_hash = 0;
    uint16_t param_index = 0;
    float min_val = 0.0f;
    float max_val = 1.0f;
    float default_val = 0.5f;
    float slew_ms = 8.0f;
    uint8_t curve_mapping = 0; // 0=linear, 1=log, 2=exp, 3=db
    uint8_t target_domain = 0; // 0=dsp_and_signal, 1=signal_only
};

struct AutomationLaneSnapshot {
    char lane_id[64] = {0};
    char lane_hash[20] = {0};
    uint8_t track_role = 0; // 0=rhythm, 1=bassline, 2=harmonic, 3=master_bus
    uint8_t priority = 100;
    uint8_t enabled = 1;
    uint8_t locked = 0;
    uint16_t bars = 32;
    AutomationBinding binding{};
    uint16_t keyframe_count = 0;
    std::array<AutomationKeyframe, 64> keyframes{};
};

struct FeedbackEventMsg {
    char bundle_id[64] = {0};
    char lane_id[64] = {0};
    char lane_hash[20] = {0};
    float interlock_delta = 0.0f;
    float masking_delta = 0.0f;
    uint32_t clip_samples = 0;
    float rms_db = -14.0f;
    float transient_overlap = 0.0f;
};

template <typename T, size_t Capacity>
class LockFreeRingBuffer {
    static_assert((Capacity & (Capacity - 1)) == 0, "Capacity must be power of two");
public:
    bool push(const T& item) noexcept {
        const size_t head = head_.load(std::memory_order_relaxed);
        const size_t next = (head + 1) & (Capacity - 1);
        if (next == tail_.load(std::memory_order_acquire)) return false;
        buffer_[head] = item;
        head_.store(next, std::memory_order_release);
        return true;
    }
    bool pop(T& out) noexcept {
        const size_t tail = tail_.load(std::memory_order_relaxed);
        if (tail == head_.load(std::memory_order_acquire)) return false;
        out = buffer_[tail];
        tail_.store((tail + 1) & (Capacity - 1), std::memory_order_release);
        return true;
    }
private:
    std::array<T, Capacity> buffer_{};
    alignas(64) std::atomic<size_t> head_{0};
    alignas(64) std::atomic<size_t> tail_{0};
};

class AutomationBridge {
public:
    LockFreeRingBuffer<AutomationLaneSnapshot, 64> lane_inbox;
    LockFreeRingBuffer<FeedbackEventMsg, 256> feedback_outbox;

    static float eval_lane(const AutomationLaneSnapshot& lane, double pos_bars) noexcept {
        if (!lane.enabled || lane.keyframe_count == 0) return lane.binding.default_val;
        const double wrapped = pos_bars - static_cast<double>(lane.bars) *
            static_cast<double>(static_cast<int>(pos_bars / (lane.bars > 0 ? lane.bars : 1)));
        const AutomationKeyframe* prev = &lane.keyframes[0];
        const AutomationKeyframe* next = prev;
        for (uint16_t i = 0; i < lane.keyframe_count; ++i) {
            const auto& kf = lane.keyframes[i];
            const double kf_pos = static_cast<double>(kf.bar) + (kf.step_offset / 16.0);
            if (kf_pos <= wrapped) prev = &kf;
            else { next = &kf; break; }
        }
        float norm = prev->value_norm;
        const double p_pos = static_cast<double>(prev->bar) + (prev->step_offset / 16.0);
        const double n_pos = static_cast<double>(next->bar) + (next->step_offset / 16.0);
        if (next != prev && n_pos > p_pos) {
            const float t = static_cast<float>((wrapped - p_pos) / (n_pos - p_pos));
            const float s = (prev->curve_type == 2) ? (t * t * (3.0f - 2.0f * t)) : t;
            norm = prev->value_norm + (next->value_norm - prev->value_norm) * s;
        }
        return map_range(lane.binding, norm);
    }

    static float map_range(const AutomationBinding& b, float norm) noexcept {
        const float x = (norm < 0.0f) ? 0.0f : (norm > 1.0f ? 1.0f : norm);
        if (b.curve_mapping == 1 && b.min_val > 0.0f && b.max_val > b.min_val) {
            float ratio = b.max_val / b.min_val;
            float v = b.min_val;
            for (int i = 0; i < 1; ++i) v = b.min_val * (1.0f - x) + b.max_val * x;
            (void)ratio;
            return v;
        }
        return b.min_val + (b.max_val - b.min_val) * x;
    }
};

} // namespace synaps::track
