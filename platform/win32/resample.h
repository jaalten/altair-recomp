// A sound's samples at the mix's rate: a windowed sinc, as Windows' mixer
// converts rates. Taking the nearest sample instead repeats the sound's
// spectrum above its own range, and at rates that do not divide the mix's
// also below it: speech at 24 or 32 kHz sounded as if in 8 bits.
#pragma once

#include <algorithm>
#include <cmath>
#include <map>
#include <memory>
#include <vector>

namespace scimitar::win32 {

class Resampler {
public:
    static constexpr int kHalf = 16, kTaps = 2 * kHalf, kPhases = 256;

    // The filter for `step` source samples per output sample. Above 1 the range
    // the output cannot hold is taken out too (in steps of an eighth).
    static const Resampler& get(double step) {
        static std::map<int, std::unique_ptr<Resampler>> made;  // the mixer's lock covers it
        const int k = step <= 1 ? 8 : (int)std::ceil(std::min(step, 8.0) * 8);
        auto& r = made[k];
        if (!r) r.reset(new Resampler(8.0 / k));
        return *r;
    }

    // The value at `at` + `frac`: reads kHalf - 1 samples before `at` and kHalf after.
    float sample(const float* at, double frac) const {
        const double p = frac * kPhases;
        const int k = std::min((int)p, kPhases - 1);
        const float t = (float)(p - k);
        const float *a = &table_[(size_t)k * kTaps], *b = a + kTaps, *x = at - (kHalf - 1);
        float sum[4] = {};
        for (int i = 0; i < kTaps; i += 4)
            for (int j = 0; j < 4; j++) sum[j] += x[i + j] * (a[i + j] + t * (b[i + j] - a[i + j]));
        return sum[0] + sum[1] + sum[2] + sum[3];
    }

private:
    explicit Resampler(double range) : table_((size_t)(kPhases + 1) * kTaps) {
        const double cutoff = 0.92 * range, beta = 8, pi = 3.14159265358979323846;
        const auto bessel = [](double x) {
            double sum = 1, term = 1;
            for (int k = 1; k < 40; k++) term *= x / (2 * k) * (x / (2 * k)), sum += term;
            return sum;
        };
        for (int p = 0; p <= kPhases; p++) {
            float* row = &table_[(size_t)p * kTaps];
            double total = 0;
            std::vector<double> v(kTaps);
            for (int i = 0; i < kTaps; i++) {
                const double x = i - (kHalf - 1) - (double)p / kPhases, w = x / kHalf;
                const double sinc = std::fabs(x) < 1e-9 ? cutoff : std::sin(pi * cutoff * x) / (pi * x);
                v[i] = std::fabs(w) >= 1 ? 0 : sinc * bessel(beta * std::sqrt(1 - w * w)) / bessel(beta);
                total += v[i];
            }
            for (int i = 0; i < kTaps; i++) row[i] = (float)(v[i] / total);
        }
    }
    std::vector<float> table_;
};

}  // namespace scimitar::win32
