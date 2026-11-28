#include "rnnoise_api.h"

#include "platform/dynlib.h"

#include <cmath>
#include <cstdlib>
#include <mutex>
#include <vector>

namespace mf::rnnoise {
namespace {

// Signatures from rnnoise.h (declared here so building MicForge doesn't require rnnoise headers).
struct RNNModel;
using CreateFn = DenoiseState *(*)(RNNModel *);
using DestroyFn = void (*)(DenoiseState *);
using ProcessFn = float (*)(DenoiseState *, float *, const float *);

struct Api {
    DynLib lib;
    CreateFn create = nullptr;
    DestroyFn destroy = nullptr;
    ProcessFn process = nullptr;
    bool ok = false;
    std::string error;
};

Api &api() {
    static Api a;
    static std::once_flag once;
    std::call_once(once, [] {
#ifdef _WIN32
        const auto names = {"rnnoise.dll", "librnnoise.dll"};
#else
        const auto names = {"librnnoise.so.0", "librnnoise.so"};
#endif
        std::string err, missing;
        if (!a.lib.open(names, &err)) {
            a.error = "the rnnoise library isn't installed (" + err + ")";
            return;
        }
        if (!a.lib.get("rnnoise_create", a.create, &missing) || !a.lib.get("rnnoise_destroy", a.destroy, &missing) ||
            !a.lib.get("rnnoise_process_frame", a.process, &missing)) {
            a.error = "the installed rnnoise library is missing " + missing;
            return;
        }
        a.ok = true;
    });
    return a;
}

} // namespace

bool available() { return api().ok; }
const std::string &error() { return api().error; }
DenoiseState *create() { return api().ok ? api().create(nullptr) : nullptr; }
void destroy(DenoiseState *st) { if (st && api().ok) api().destroy(st); }
float processFrame(DenoiseState *st, float *out, const float *in) { return api().process(st, out, in); }

int latencySamples() {
    static int lat = -1;
    static std::once_flag once;
    std::call_once(once, [] {
        lat = kFrameSize;
        if (!available()) return;
        // 1 s of a vowel-like sound (pulses at a gliding 110-150 Hz through two resonances), which RNNoise keeps.
        const int n = 48000;
        std::vector<float> x(static_cast<size_t>(n)), y(static_cast<size_t>(n));
        double ph = 0, z1[2] = {0, 0}, z2[2] = {0, 0};
        auto reson = [](double in, double *z, double f, double r) { const double c = 2 * r * std::cos(2 * M_PI * f / 48000);
                                                                    const double o = in + c * z[0] - r * r * z[1]; z[1] = z[0]; z[0] = o; return o; };
        for (int i = 0; i < n; ++i) {
            ph += (130 + 20 * std::sin(2 * M_PI * 0.9 * i / 48000.0)) / 48000;
            double pulse = 0; if (ph >= 1) { ph -= 1; pulse = 1; }
            x[size_t(i)] = float(3000 * (reson(pulse, z1, 700, 0.97) + 0.6 * reson(pulse, z2, 1200, 0.97)));
        }
        DenoiseState *st = create();
        for (int i = 0; i + kFrameSize <= n; i += kFrameSize) processFrame(st, &y[size_t(i)], &x[size_t(i)]);
        destroy(st);
        double best = -1; int bestLag = kFrameSize;
        for (int d = 0; d <= 3 * kFrameSize; ++d) {
            double c = 0, a = 0, b = 0;
            for (int i = 12000; i + d < n; i += 2) { c += double(x[size_t(i)]) * y[size_t(i + d)]; a += double(x[size_t(i)]) * x[size_t(i)]; b += double(y[size_t(i + d)]) * y[size_t(i + d)]; }
            const double r = c / std::sqrt(a * b + 1e-20);
            if (r > best) { best = r; bestLag = d; }
        }
        if (best > 0.5) lat = std::abs(bestLag - 960) <= 8 ? 960 : std::abs(bestLag - 480) <= 8 ? 480 : bestLag;
    });
    return lat;
}

} // namespace mf::rnnoise
