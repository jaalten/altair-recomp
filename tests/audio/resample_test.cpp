// The mixer's resampler (platform/win32/resample.h): tones at the rates games
// use, converted to 48 kHz, against the same tones made there.
#include <cmath>
#include <cstdio>
#include <vector>

#include "../../platform/win32/resample.h"

using scimitar::win32::Resampler;

namespace {

constexpr double kPi = 3.14159265358979323846;

// Decibels between a tone and what the conversion of it adds or loses.
double quality(double rate, double tone) {
    const double step = rate / 48000;
    std::vector<float> in((size_t)(4800 * step) + 2 * Resampler::kTaps);
    for (size_t k = 0; k < in.size(); k++) in[k] = (float)std::sin(2 * kPi * tone * k / rate);
    const Resampler& r = Resampler::get(step);
    double signal = 0, noise = 0;
    for (int k = 0; k < 4800; k++) {
        const double at = Resampler::kHalf + k * step;
        const size_t f = (size_t)at;
        const double want = std::sin(2 * kPi * tone * at / rate), got = r.sample(&in[f], at - f);
        signal += want * want, noise += (got - want) * (got - want);
    }
    return 10 * std::log10(signal / noise);
}

// How loud a tone above what 48 kHz can hold comes out.
double leak(double rate, double tone) {
    const double step = rate / 48000;
    std::vector<float> in((size_t)(4800 * step) + 2 * Resampler::kTaps);
    for (size_t k = 0; k < in.size(); k++) in[k] = (float)std::sin(2 * kPi * tone * k / rate);
    const Resampler& r = Resampler::get(step);
    double sum = 0;
    for (int k = 0; k < 4800; k++) {
        const double at = Resampler::kHalf + k * step;
        const size_t f = (size_t)at;
        const double got = r.sample(&in[f], at - f);
        sum += got * got;
    }
    return 10 * std::log10(sum / 4800 * 2);
}

}  // namespace

int main() {
    int failed = 0;
    for (double rate : {11025.0, 22050.0, 24000.0, 31877.0, 32000.0, 44100.0, 48000.0, 52800.0})
        for (double part : {0.05, 0.2, 0.35}) {
            const double tone = part * std::min(rate, 48000.0), db = quality(rate, tone);
            const bool ok = db > 60;
            if (!ok) failed++;
            std::printf("%6.0f Hz, tone at %6.0f Hz: %5.1f dB%s\n", rate, tone, db, ok ? "" : "  FAILED");
        }
    const double db = leak(96000, 36000);
    std::printf("96000 Hz, tone at 36000 Hz: %.1f dB left%s\n", db, db < -60 ? "" : "  FAILED");
    if (db >= -60) failed++;
    std::printf("%s\n", failed ? "FAILED" : "ok");
    return failed != 0;
}
