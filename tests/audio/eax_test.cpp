// The EAX reverb (platform/win32/eax.h): its levels, decay times and delays
// against the parameters it is given, and the sources' muffling.
#include <cmath>
#include <cstdio>
#include <vector>

#include "../../platform/win32/eax.h"

using namespace scimitar::win32::eax;

namespace {

constexpr float kRate = 48000;
int failed = 0;

void check(const char* what, double got, double want, double off) {
    const bool ok = std::fabs(got - want) <= off;
    if (!ok) failed++;
    std::printf("%-44s %8.2f (want %.2f +- %.2f)%s\n", what, got, want, off, ok ? "" : "  FAILED");
}

ReverbProperties room() {
    ReverbProperties p;
    p.room = 0, p.reverb = 0, p.flags = 0;
    p.decay_hf_ratio = 1;
    return p;
}

float noise() {
    static uint32_t s = 1;
    s = s * 1664525u + 1013904223u;
    return (float)(int32_t)s / 2147483648.0f;
}

std::vector<float> run(Reverb& r, const std::vector<float>& in, uint32_t block = 480) {
    std::vector<float> out(2 * in.size());
    for (size_t k = 0; k < in.size(); k += block) r.process(&in[k], &out[2 * k], (uint32_t)std::min<size_t>(block, in.size() - k));
    return out;
}

double level(const std::vector<float>& out, double from, double to, int side = 0) {
    double sum = 0;
    const size_t a = (size_t)(from * kRate), b = (size_t)(to * kRate);
    for (size_t k = a; k < b; k++) sum += out[2 * k + side] * (double)out[2 * k + side];
    return 10 * std::log10(sum / (b - a) + 1e-30);
}

// The level of noise after the reverb, relative to before it.
double steady(const ReverbProperties& p, int side = 0) {
    Reverb r(kRate);
    r.set(p);
    std::vector<float> in((size_t)(kRate * 8));
    double sum = 0;
    for (float& v : in) v = noise(), sum += v * (double)v;
    return level(run(r, in), 4, 8, side) - 10 * std::log10(sum / in.size());
}

// The decay time of a tone after it stops.
double decay_time(const ReverbProperties& p, double tone) {
    Reverb r(kRate);
    r.set(p);
    std::vector<float> in((size_t)(kRate * 6));
    for (size_t k = 0; k < (size_t)(3 * kRate); k++) in[k] = (float)std::sin(6.283185307 * tone * k / kRate) * (0.6f + 0.4f * noise());
    const auto out = run(r, in);
    // Around the tone alone: the noise on it has a decay of its own.
    const auto at = [&](double from) {
        double c = 0, s = 0;
        double best = 0;
        for (double f = tone * 0.98; f <= tone * 1.02; f += 2.5) {
            c = s = 0;
            for (size_t k = (size_t)(from * kRate); k < (size_t)((from + 0.2) * kRate); k++)
                c += out[2 * k] * std::cos(6.283185307 * f * k / kRate), s += out[2 * k] * std::sin(6.283185307 * f * k / kRate);
            best += c * c + s * s;
        }
        return 10 * std::log10(best + 1e-30);
    };
    const double span = 0.4 * p.decay;
    return 60 * span / (at(3.1) - at(3.1 + span));
}

double filter_level(PathGain g, double tone) {
    PathFilter f;
    f.set(g, 5000, kRate, 480);
    double sum = 0;
    for (int k = 0; k < 48000; k++) {
        const float y = f(k < 480 ? 0 : (float)std::sin(6.283185307 * tone * k / kRate));
        if (k == 479) f.set(g, 5000, kRate, 480);
        if (k > 24000) sum += y * (double)y;
    }
    return 10 * std::log10(sum / 24000 * 2 + 1e-30);
}

// How much of the tail from `from` on is filled with arrivals: the share of
// samples beyond one deviation, 1 for noise and near 0 for a few echoes.
double density(ReverbProperties p, double from) {
    Reverb r(kRate);
    r.set(p);
    std::vector<float> in((size_t)kRate);
    run(r, in);
    in[0] = 1;
    const auto out = run(r, in);
    double sum = 0;
    int parts = 0;
    for (double t = from; t < from + 0.1; t += 0.02, parts++) {
        const size_t a = (size_t)(t * kRate), n = 960;
        double power = 0;
        size_t beyond = 0;
        for (size_t k = a; k < a + n; k++) power += out[2 * k] * (double)out[2 * k];
        for (size_t k = a; k < a + n; k++) beyond += std::fabs(out[2 * k]) > std::sqrt(power / n);
        sum += beyond / (0.3173 * n);
    }
    return sum / parts;
}

}  // namespace

int main() {
    ReverbProperties p = room();
    check("late reverb at 0 dB, left", steady(p), 0, 1), check("the same, right", steady(p, 1), 0, 1);
    p.decay = 5, check("at a decay of 5 s", steady(p), 0, 1.5);
    p = room(), p.room = -1000, p.reverb = 200, check("room -10 dB, reverb +2 dB", steady(p), -8, 1);
    p.echo_depth = 1, p.diffusion = 0.21f, check("with echo and little diffusion", steady(p), -8, 1.5);
    p = room(), p.reverb = -10000, p.reflections = -600, check("reflections alone at -6 dB", steady(p), -6, 1);
    p = room(), p.room = -10000, check("room at -100 dB is silent", steady(p) < -200, 1, 0);

    p = room(), check("decay of 1.49 s at 1 kHz", decay_time(p, 1000), 1.49, 0.3);
    p.decay = 3, check("decay of 3 s", decay_time(p, 1000), 3, 0.5);
    p.decay = 2, p.decay_hf_ratio = 0.5f, check("a ratio of 0.5 at 5 kHz: 1 s", decay_time(p, 5000), 1, 0.25);

    {
        Reverb r(kRate);
        p = room(), p.reflections = 0, p.reflections_delay = 0.05f, p.reverb_delay = 0.02f;
        r.set(p);
        std::vector<float> in(48000);
        run(r, in);
        in[0] = 1;
        const auto out = run(r, in);
        size_t first = 0;
        while (first < 48000 && std::fabs(out[2 * first]) < 1e-4f) first++;
        check("first reflection after 50 ms", first / 48.0, 50, 0.1);
    }
    {
        // From one place to another while a tone plays: no jump in the sound.
        Reverb r(kRate);
        p = room(), p.reflections = 0;
        r.set(p);
        std::vector<float> in(480), out(960);
        double worst = 0, last = 0, before = 0;
        for (int b = 0; b < 600; b++) {
            for (int k = 0; k < 480; k++) in[k] = (float)std::sin(6.283185307 * 200 * (b * 480 + k) / kRate);
            if (b > 300 && b % 10 == 0) p.reflections_delay = 0.007f + 0.017f * ((b / 10) % 9), p.reverb_delay = 0.01f * ((b / 10) % 9), r.set(p);
            std::fill(out.begin(), out.end(), 0.0f);
            r.process(in.data(), out.data(), 480);
            for (int k = 0; k < 480; k++) {
                const double step = std::fabs(out[2 * k] - last);
                last = out[2 * k];
                if (b > 200) (b <= 300 ? before : worst) = std::max(b <= 300 ? before : worst, step);
            }
        }
        check("largest step while the place changes, times", worst / before, 1, 1.5);
    }

    SourceProperties s;
    {
        // A cut of 20 dB at 5 kHz has two poles: little left out at 1 kHz, and
        // falling by up to 12 dB an octave above.
        ReverbProperties p = room(), flat = room();
        p.room_hf = -2000, p.reverb = flat.reverb = -10000, p.reflections = flat.reflections = 0;
        const auto tone = [](const ReverbProperties& q, double f) {
            Reverb r(kRate);
            r.set(q);
            std::vector<float> in((size_t)kRate);
            for (size_t k = 0; k < in.size(); k++) in[k] = (float)std::sin(6.283185307 * f * k / kRate);
            return level(run(r, in), 0.5, 1);
        };
        check("room HF -20 dB: at 5 kHz", tone(p, 5000) - tone(flat, 5000), -20, 1);
        check("and at 1 kHz", tone(p, 1000) - tone(flat, 1000), -3.5, 1.5);
    }
    {
        // Little diffusion leaves distinct echoes, full diffusion fills up.
        ReverbProperties p = room();
        p.diffusion = 1;
        check("full diffusion fills the tail", density(p, 0.2), 0.95, 0.15);
        p.diffusion = 0.2f;
        check("little diffusion stays grainy", density(p, 0.2), 0.15, 0.15);
    }
    {
        // The echo loses its high range like the rest of the reverb.
        ReverbProperties p = room();
        p.echo_depth = 1, p.diffusion = 0.2f, p.decay_hf_ratio = 0.5f;
        p.decay = 2;
        check("with echo, a ratio of 0.5 at 5 kHz: 1 s", decay_time(p, 5000), 1, 0.3);
    }
    check("no occlusion: 5 kHz", filter_level(direct_path(s), 5000), 0, 0.1);
    s.occlusion = -2000, s.occlusion_lf = 0.25f;
    check("occlusion -20 dB: at 5 kHz", filter_level(direct_path(s), 5000), -20, 1);
    check("and at 50 Hz a quarter", filter_level(direct_path(s), 50), -5, 0.5);
    s = {}, s.obstruction = -1500, check("obstruction -15 dB: at 5 kHz", filter_level(direct_path(s), 5000), -15, 1);
    check("obstruction leaves the reverb", filter_level(room_path(s), 5000), 0, 0.1);
    s = {}, s.room = -10000, check("a source kept out of the reverb", room_path(s).all, 0, 0);

    std::printf("%s\n", failed ? "FAILED" : "ok");
    return failed != 0;
}
