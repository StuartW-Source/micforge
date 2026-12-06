// Replays a raw recording through MicForge's processing with a saved settings file and prints, block by block
// (5.3 ms), what the Voice Gate heard and decided. Local diagnosis tool, not run by ctest:
//   g++ -std=c++20 -O2 -Isrc tests/gate_trace.cpp src/optional/rnnoise_api.cpp -ldl -o gate_trace
//   ./gate_trace MicForge.conf|MicForge.ini raw.wav <from s> <to s> [paramId value]...
// The settings file is MicForge's own (Linux ~/.config/MicForge/MicForge.conf, Windows
// %APPDATA%\MicForge\MicForge.ini); the processing is identical on both systems. Input gain is applied as saved.
#include "dsp.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <map>
#include <string>
#include <vector>

using namespace mf;

static std::vector<float> loadWav(const char *path, int &rate) {
    std::ifstream f(path, std::ios::binary);
    std::vector<char> b((std::istreambuf_iterator<char>(f)), {});
    size_t pos = 12;
    int channels = 1;
    rate = 48000;
    std::vector<float> out;
    while (pos + 8 <= b.size()) {
        std::string id(b.data() + pos, 4);
        uint32_t sz;
        std::memcpy(&sz, b.data() + pos + 4, 4);
        if (id == "fmt ") {
            uint16_t ch; uint32_t r;
            std::memcpy(&ch, b.data() + pos + 10, 2);
            std::memcpy(&r, b.data() + pos + 12, 4);
            channels = ch; rate = int(r);
        } else if (id == "data") {
            const auto *s = reinterpret_cast<const int16_t *>(b.data() + pos + 8);
            const size_t n = sz / 2 / size_t(channels);
            // the louder channel (interfaces often put the mic on one input)
            double e[2] = {0, 0};
            for (size_t i = 0; i < n; i += 50) for (int c = 0; c < std::min(channels, 2); ++c) e[c] += double(s[i * channels + c]) * s[i * channels + c];
            const int use = channels > 1 && e[1] > e[0] ? 1 : 0;
            for (size_t i = 0; i < n; ++i) out.push_back(s[i * size_t(channels) + size_t(use)] / 32768.0f);
            break;
        }
        pos += 8 + sz + (sz & 1);
    }
    return out;
}

int main(int argc, char **argv) {
    if (argc < 5) { std::fprintf(stderr, "usage: %s settings raw.wav from to [paramId value]...\n", argv[0]); return 1; }
    std::map<std::string, double> user;
    std::ifstream conf(argv[1]);
    std::string line;
    bool inParams = false;
    while (std::getline(conf, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (!line.empty() && line[0] == '[') { inParams = line == "[params]"; continue; }
        if (!inParams) continue;
        const auto eq = line.find('=');
        if (eq != std::string::npos) user[line.substr(0, eq)] = std::atof(line.c_str() + eq + 1);
    }
    int rate = 48000;
    const auto raw = loadWav(argv[2], rate);
    if (rate != 48000) std::fprintf(stderr, "note: %d Hz recording processed as if 48 kHz\n", rate);
    Params p;
    for (int i = 0; i < PARAM_COUNT; ++i) if (auto it = user.find(kParams[i].key); it != user.end()) p.set(i, float(it->second));
    p.set(Mute, 0); p.set(Bypass, 0); p.set(PluginsOn, 0);
    for (int a = 5; a + 1 < argc; a += 2) p.set(std::atoi(argv[a]), float(std::atof(argv[a + 1])));
    std::vector<float> in(raw.size() * 2), out(raw.size());
    for (size_t i = 0; i < raw.size(); ++i) in[2 * i] = raw[i];
    VoiceChain chain(48000);
    Meters m;
    const double t0 = std::atof(argv[3]), t1 = std::atof(argv[4]);
    const char *reasons[] = {"off", "quiet", "noise-floor", "not-voice", "FAR", "open"};
    std::printf("  time   raw dB  detector  opens at  tilt   cut dB  reason\n");
    for (size_t i = 0; i + 256 <= raw.size(); i += 256) {
        m.gateReason = 0; m.gateLevel = -120; m.gateTilt = -120; m.gateReduction = 0; m.gateOpenAt = -120;
        chain.process(in.data() + 2 * i, 2, out.data() + i, 256, p, m);
        const double t = double(i) / 48000;
        if (t < t0 || t > t1) continue;
        double e = 0;
        for (int k = 0; k < 256; ++k) e += double(raw[i + k]) * raw[i + k];
        std::printf("%7.3f %7.1f %8.1f %9.1f %6.1f %7.1f  %s\n", t, 10 * std::log10(e / 256 + 1e-14), m.gateLevel.load(),
                    m.gateOpenAt.load(), m.gateTilt.load(), m.gateReduction.load(), reasons[m.gateReason.load()]);
    }
    // TRACE_OUT=<file.wav>: also save the processed result (mono, 16-bit, 48 kHz).
    if (const char *outPath = std::getenv("TRACE_OUT")) {
        std::ofstream w(outPath, std::ios::binary);
        const uint32_t bytes = uint32_t(out.size() * 2), rate48 = 48000, byteRate = 96000, fmtLen = 16, riffLen = 36 + bytes;
        const uint16_t pcm = 1, mono = 1, align = 2, bits = 16;
        w.write("RIFF", 4); w.write(reinterpret_cast<const char *>(&riffLen), 4); w.write("WAVEfmt ", 8);
        w.write(reinterpret_cast<const char *>(&fmtLen), 4); w.write(reinterpret_cast<const char *>(&pcm), 2);
        w.write(reinterpret_cast<const char *>(&mono), 2); w.write(reinterpret_cast<const char *>(&rate48), 4);
        w.write(reinterpret_cast<const char *>(&byteRate), 4); w.write(reinterpret_cast<const char *>(&align), 2);
        w.write(reinterpret_cast<const char *>(&bits), 2); w.write("data", 4); w.write(reinterpret_cast<const char *>(&bytes), 4);
        for (float v : out) { const int16_t q = int16_t(std::clamp(v, -1.0f, 1.0f) * 32767.0f); w.write(reinterpret_cast<const char *>(&q), 2); }
    }
    return 0;
}
