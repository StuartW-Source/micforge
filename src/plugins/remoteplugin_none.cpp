// Platforms without the out-of-process plugin bridge yet (Windows): plugins run inside MicForge.
// The Linux bridge uses POSIX shared memory and futexes; a Windows port (file mapping + events) is
// planned (docs/WINDOWS.md). Until then "Run separately" is unavailable and RemotePlugin::create fails.
#include "plugins/remoteplugin.h"

#include <cstdio>

namespace mf {

namespace bridge {
Segment::~Segment() = default;
} // namespace bridge

std::unique_ptr<RemotePlugin> RemotePlugin::create(const PluginInfo &, double, QString *error) {
    if (error) *error = QStringLiteral("can't run in a separate process on this system yet");
    return nullptr;
}

RemotePlugin::~RemotePlugin() = default;
void RemotePlugin::process(float *, int) {}
void RemotePlugin::showEditor(bool) {}
void RemotePlugin::onValueSet(int, float) {}

int runPluginHost(int, char **) {
    std::fprintf(stderr, "micforge: --plugin-host isn't available on this system yet\n");
    return 1;
}

} // namespace mf
