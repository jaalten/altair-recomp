// EAX 4's environmental reverb and per-source filters, as far as the games use
// them: one reverb (the primary effect slot), and per 3D buffer its level into
// it, occlusion and obstruction. The reverb is a feedback delay network of our
// own, driven by EAX's parameters: it follows their levels and decay times, and
// does not reproduce a sound card's exact sound.
//
// Not applied: the panning vectors and modulation. The environment size only
// sets how far the early reflections spread (the delays and decay times it
// implies are given separately).
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <vector>

namespace scimitar::win32::eax {

inline float gain_of(float millibels) { return millibels <= -10000 ? 0.0f : std::pow(10.0f, millibels / 2000.0f); }

// EAXREVERBPROPERTIES, as the guest passes it. Levels in millibels, times in
// seconds. The defaults are silence.
struct ReverbProperties {
    uint32_t environment = 0;
    float size = 7.5f, diffusion = 1;
    int32_t room = -10000, room_hf = 0, room_lf = 0;
    float decay = 1.49f, decay_hf_ratio = 0.83f, decay_lf_ratio = 1;
    int32_t reflections = -10000;
    float reflections_delay = 0.007f, reflections_pan[3] = {};
    int32_t reverb = -10000;
    float reverb_delay = 0.011f, reverb_pan[3] = {};
    float echo_time = 0.25f, echo_depth = 0, modulation_time = 0.25f, modulation_depth = 0;
    float air_absorption_hf = -5, hf_reference = 5000, lf_reference = 250, room_rolloff = 0;
    uint32_t flags = 0x3f;

    // Within EAX's ranges, whatever the guest wrote (NaN too).
    void clamp() {
        const auto in = [](float& v, float lo, float hi) { v = v >= lo ? std::min(v, hi) : lo; };
        in(size, 1, 100), in(diffusion, 0, 1), in(decay, 0.1f, 20), in(decay_hf_ratio, 0.1f, 2), in(decay_lf_ratio, 0.1f, 2);
        in(reflections_delay, 0, 0.3f), in(reverb_delay, 0, 0.1f), in(echo_time, 0.075f, 0.25f), in(echo_depth, 0, 1);
        in(air_absorption_hf, -100, 0), in(hf_reference, 1000, 20000), in(lf_reference, 20, 1000);
        room = std::clamp(room, -10000, 0), room_hf = std::clamp(room_hf, -10000, 0), room_lf = std::clamp(room_lf, -10000, 0);
        reflections = std::clamp(reflections, -10000, 1000), reverb = std::clamp(reverb, -10000, 2000);
    }
};
static_assert(sizeof(ReverbProperties) == 112);

// A low-pass of one pole with a given gain at a frequency.
struct OnePole {
    float a = 0, y = 0;
    void set(float gain, float frequency, float rate) {
        gain = std::clamp(gain, 0.001f, 1.0f);
        if (gain > 0.9999f) return (void)(a = 0);
        // |H|^2 = (1-a)^2 / (1 - 2 a cos w + a^2) = g^2, solved for a in [0, 1).
        const float w = 6.2831853f * std::min(frequency, 0.45f * rate) / rate, g2 = gain * gain;
        const float b = (1 - g2 * std::cos(w)) / (1 - g2);
        a = b - std::sqrt(std::max(0.0f, b * b - 1));
    }
    float operator()(float x) { return y = x + a * (y - x); }
};

// Changes the level below a frequency (a first order shelf).
struct LowShelf {
    float gain = 1;
    OnePole low;
    void set(float g, float frequency, float rate) {
        gain = g;
        low.a = std::exp(-6.2831853f * frequency / rate);
    }
    float operator()(float x) { return x + (gain - 1) * low(x); }
};

// A source's two paths: straight to the listener, and into the reverb.
struct SourceProperties {
    int32_t room = 0, obstruction = 0, occlusion = 0;
    float obstruction_lf = 0, occlusion_lf = 0.25f, occlusion_room = 1.5f, occlusion_direct = 1;
};
struct PathGain {
    float all = 1, high = 1;  // `high`: at the high frequency reference, on top of `all`
};
inline PathGain occluded(float occlusion, float lf_ratio, float path_ratio) {
    const float all = occlusion * std::max(path_ratio + lf_ratio - 1, path_ratio * lf_ratio);
    return {gain_of(all), gain_of(std::min(0.0f, occlusion * path_ratio - all))};
}
inline PathGain direct_path(const SourceProperties& s) {
    PathGain g = occluded((float)s.occlusion, s.occlusion_lf, s.occlusion_direct);
    g.all *= gain_of(s.obstruction * s.obstruction_lf), g.high *= gain_of(s.obstruction * (1 - s.obstruction_lf));
    return g;
}
inline PathGain room_path(const SourceProperties& s) {
    PathGain g = occluded((float)s.occlusion, s.occlusion_lf, s.occlusion_room);
    g.all *= gain_of((float)s.room);
    return g;
}

// Two poles, so that strong muffling keeps the low range; its level moves to a
// new one over a block, without a click.
struct PathFilter {
    OnePole first, second;
    float level = 0, target = 0, slope = 0;
    void set(PathGain g, float reference, float rate, uint32_t frames) {
        first.set(std::sqrt(g.high), reference, rate), second.a = first.a;
        level = fresh ? g.all : target, fresh = false;
        target = g.all, slope = (target - level) / std::max(1u, frames);
    }
    float operator()(float x) { return second(first(x)) * (level += slope); }
    void reset() { *this = {}; }
    bool fresh = true;
};

class Reverb {
public:
    explicit Reverb(float rate) : rate_(rate), line_(kLine) {
        // The lengths are for 48 kHz: mutually prime, 23 to 71 ms.
        static constexpr int lengths[8] = {1117, 1361, 1613, 1933, 2311, 2659, 3001, 3389};
        for (int i = 0; i < 8; i++) tank_[i].assign((size_t)(lengths[i] * rate / 48000), 0.0f);
        static constexpr int diffusers[kDiffusers] = {613, 229};
        for (int i = 0; i < kDiffusers; i++) diffuse_[i].assign((size_t)(diffusers[i] * rate / 48000), 0.0f);
        echo_.assign((size_t)(0.25f * rate) + 1, 0.0f);
        set({});
        settle();
    }

    void set(ReverbProperties p) {
        p.clamp();
        const float room = gain_of((float)p.room);
        target_ = {room * gain_of((float)p.reflections), room * gain_of((float)p.reverb), p.echo_depth};
        // Two poles: a strong cut darkens the top and leaves the middle.
        room_hf_[0].set(gain_of(0.5f * p.room_hf), p.hf_reference, rate_), room_hf_[1].a = room_hf_[0].a;
        room_lf_.set(gain_of((float)p.room_lf), p.lf_reference, rate_);
        // The air takes from the high range on every metre, and so limits its decay.
        float high = p.decay * p.decay_hf_ratio;
        if (p.flags & 0x20 && p.air_absorption_hf < 0) high = std::min(high, 60 / (-p.air_absorption_hf / 100 * 343));
        high = std::max(high, 0.05f);
        const float low = p.decay * p.decay_lf_ratio;
        float left = 0, kept = 0;
        for (int i = 0; i < 8; i++) {
            const float s = tank_[i].size() / rate_, g = decay(s, p.decay);
            loop_[i] = g, left += 1 - g * g, kept += g * g;
            damp_[i].set(std::min(1.0f, decay(s, high) / g), p.hf_reference, rate_);
            lift_[i].set(std::min(decay(s, low) / g, 0.9999f / g), p.lf_reference, rate_);
        }
        tank_gain_ = std::sqrt(left / kept);  // steady noise comes out as loud as it went in
        // Low diffusion: distinct echoes, each line mostly feeding itself.
        diffusion_ = kDiffuse * p.diffusion;
        const float turn = 0.78539816f * p.diffusion * p.diffusion;
        keep_ = std::cos(turn), swap_ = std::sin(turn);
        echo_length_ = std::min((size_t)(p.echo_time * rate_), echo_.size() - 1);
        echo_loop_ = decay(p.echo_time, p.decay);
        echo_gain_ = std::sqrt(1 - echo_loop_ * echo_loop_);
        echo_damp_.set(std::min(1.0f, decay(p.echo_time, high) / echo_loop_), p.hf_reference, rate_);
        // The early reflections: for each side its own pattern, over 30 ms in a
        // small room and up to 42 ms in a large one.
        const float spread = std::min(0.5f + 0.0145f * p.size, 0.85f);
        static constexpr float times[2][kTaps] = {{0, 0.0043f, 0.0099f, 0.0173f, 0.0251f, 0.0357f, 0.0449f},
                                                  {0.0011f, 0.0061f, 0.0127f, 0.0193f, 0.0283f, 0.0391f, 0.0497f}};
        Taps t;
        for (int side = 0; side < 2; side++)
            for (int i = 0; i < kTaps; i++) t.early[side][i] = (uint32_t)((p.reflections_delay + spread * times[side][i]) * rate_);
        t.late = (uint32_t)((p.reflections_delay + p.reverb_delay) * rate_);
        wanted_ = t;
    }

    // Adds the reverb of `in` (mono) to `out` (interleaved stereo).
    void process(const float* in, float* out, uint32_t frames) {
        bool heard = false;
        for (uint32_t k = 0; k < frames && !heard; k++) heard = std::fabs(in[k]) > 1e-9f;
        quiet_ = heard ? 0 : quiet_ + frames;
        // After the longest delay and decay there is nothing left to compute.
        if (quiet_ > 24 * rate_) return settle();
        const float ease = 1 - std::exp(-1 / (0.03f * rate_));
        for (uint32_t k = 0; k < frames; k++) {
            if (fade_ <= 0 && std::memcmp(&next_, &wanted_, sizeof next_)) next_ = wanted_, fade_ = 1;
            for (int i = 0; i < 3; i++) level_[i] += ease * (target_[i] - level_[i]);
            // A tiny constant keeps the tail out of the slow denormal range.
            line_[at_ & (kLine - 1)] = room_lf_(room_hf_[1](room_hf_[0](in[k]))) + 1e-15f;

            float side[2] = {early(taps_, 0), early(taps_, 1)}, x = tap(taps_.late);
            if (fade_ > 0) {
                for (int s = 0; s < 2; s++) side[s] += (1 - fade_) * (early(next_, s) - side[s]);
                x += (1 - fade_) * (tap(next_.late) - x);
                fade_ -= 1 / (0.04f * rate_);
                if (fade_ <= 0) taps_ = next_;
            }
            at_++;

            for (int i = 0; i < kDiffusers; i++) {  // all-passes: more and denser arrivals
                float& m = diffuse_[i][diffuse_at_[i]];
                const float v = x - diffusion_ * m;
                x = m + diffusion_ * v, m = v;
                if (++diffuse_at_[i] == diffuse_[i].size()) diffuse_at_[i] = 0;
            }
            const size_t from = echo_at_ >= echo_length_ ? echo_at_ - echo_length_ : echo_at_ + echo_.size() - echo_length_;
            const float beat = x + echo_damp_(echo_[from]) * echo_loop_;
            // The right side hears it a little later, so that it has width.
            const size_t later = (size_t)(0.009f * rate_);
            const float beat_right = echo_[echo_at_ >= later ? echo_at_ - later : echo_at_ + echo_.size() - later];
            echo_[echo_at_] = beat;
            if (++echo_at_ == echo_.size()) echo_at_ = 0;

            float v[8];
            for (int i = 0; i < 8; i++) v[i] = lift_[i](damp_[i](tank_[i][tank_at_[i]])) * loop_[i];
            const float left = v[0] - v[1] + v[2] - v[3] + v[4] - v[5] + v[6] - v[7];
            const float right = v[0] + v[1] - v[2] - v[3] + v[4] + v[5] - v[6] - v[7];
            for (int n = 1; n < 8; n *= 2)  // the lines feed each other (rotations, so no power is lost)
                for (int i = 0; i < 8; i++)
                    if (!(i & n)) {
                        const float a = v[i], b = v[i + n];
                        v[i] = keep_ * a + swap_ * b, v[i + n] = swap_ * a - keep_ * b;
                    }
            for (int i = 0; i < 8; i++) {
                tank_[i][tank_at_[i]] = v[i] + x * 0.35355339f;
                if (++tank_at_[i] == tank_[i].size()) tank_at_[i] = 0;
            }
            // The echo takes up to half of the late reverb's power.
            const float e = 0.5f * level_[2], tail = std::sqrt(1 - e) * tank_gain_, pulse = std::sqrt(e) * echo_gain_;
            out[2 * k] += level_[0] * side[0] + level_[1] * (tail * left + pulse * beat);
            out[2 * k + 1] += level_[0] * side[1] + level_[1] * (tail * right + pulse * beat_right);
        }
    }

private:
    static constexpr uint32_t kLine = 1u << 15;
    static constexpr int kTaps = 7, kDiffusers = 2;
    static constexpr float kDiffuse = 0.5f;
    struct Taps {
        uint32_t early[2][kTaps], late;
    };
    void settle() { taps_ = next_ = wanted_, fade_ = 0, level_ = target_; }
    static float decay(float seconds, float t60) { return std::pow(10.0f, -3 * seconds / t60); }
    float tap(uint32_t delay) const { return line_[(at_ - delay) & (kLine - 1)]; }
    float early(const Taps& t, int side) const {
        static constexpr float g[kTaps] = {0.62f, -0.48f, 0.40f, 0.32f, -0.26f, 0.21f, 0.16f};  // power 1
        float sum = 0;
        for (int i = 0; i < kTaps; i++) sum += g[i] * tap(t.early[side][i]);
        return sum;
    }

    float rate_;
    std::vector<float> line_, echo_;
    uint32_t at_ = 0;
    Taps taps_{}, next_{}, wanted_{};
    float fade_ = 0;
    std::array<float, 3> level_{}, target_{};  // reflections, late reverb, echo depth
    OnePole room_hf_[2], echo_damp_;
    LowShelf room_lf_;
    std::vector<float> diffuse_[kDiffusers], tank_[8];
    size_t diffuse_at_[kDiffusers] = {}, tank_at_[8] = {}, echo_at_ = 0, echo_length_ = 1;
    float diffusion_ = 0, keep_ = 1, swap_ = 0, echo_loop_ = 0, echo_gain_ = 0, tank_gain_ = 0, loop_[8] = {};
    OnePole damp_[8];
    LowShelf lift_[8];
    double quiet_ = 1e9;
};

}  // namespace scimitar::win32::eax
