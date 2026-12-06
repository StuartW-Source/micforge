// Windows backend decisions (src/audio/streampolicy.h), tested on every platform.
#include "audio/streampolicy.h"

#include <cstdio>

using namespace mf::streampolicy;

static int failures = 0;
static void check(bool ok, const char *what) {
    std::printf("[%s] %s\n", ok ? " OK " : "FAIL", what);
    if (!ok) ++failures;
}

int main() {
    { // A missing device never causes retries (the first build re-opened everything every 2 s).
        Slot s;
        s.want("");
        int opens = 0;
        for (int64_t t = 0; t < 3600000; t += 10) opens += s.shouldOpen(t);
        check(opens == 0, "no device: never tries to open, over an hour");
    }
    { // A healthy stream is opened once and left alone.
        Slot s;
        s.want("mic");
        check(s.shouldOpen(0), "wanted device: opens");
        s.opened(0);
        int opens = 0;
        for (int64_t t = 10; t < 600000; t += 10) opens += s.shouldOpen(t);
        check(opens == 0 && s.isOpen(), "open stream: never re-opened");
    }
    { // A device that keeps failing is retried less and less often, and never more than the cap.
        Slot s;
        s.want("cable");
        int attempts = 0;
        int64_t first = -1, last = -1, prev = -1, maxGap = 0;
        for (int64_t t = 0; t < 3600000; t += 10) {
            if (!s.shouldOpen(t)) continue;
            ++attempts;
            if (first < 0) first = t;
            if (prev >= 0) maxGap = std::max(maxGap, t - prev);
            prev = last = t;
            s.attempt(t);
            s.failed(t);
        }
        std::printf("       failing device: %d attempts in an hour, longest wait %lld s\n", attempts, (long long)(maxGap / 1000));
        check(attempts <= 70, "failing device: at most ~1 attempt a minute once backed off");
        check(maxGap == Slot::kMaxRetryMs, "failing device: waits grow to a minute");
        Slot t2;
        t2.want("cable");
        int early = 0;
        for (int64_t t = 0; t < 60000; t += 10)
            if (t2.shouldOpen(t)) { ++early; t2.attempt(t); t2.failed(t); }
        check(early <= Slot::kMaxOpensPerMinute, "failing device: no more than 6 tries in the first minute");
    }
    { // A stream that opens but keeps dying straight away hits the churn cap.
        Slot s;
        s.want("cable");
        int opens = 0;
        for (int64_t t = 0; t < 120000; t += 10) {
            if (s.shouldOpen(t)) { s.opened(t); ++opens; s.healthy(); s.failed(t + 5); }
        }
        check(opens <= 2 * Slot::kMaxOpensPerMinute + 1, "open-then-die loop: capped per minute");
    }
    { // Choosing another device resets the back-off and switches immediately.
        Slot s;
        s.want("a");
        s.attempt(0); s.failed(0);
        s.attempt(2000); s.failed(2000);
        check(!s.shouldOpen(3000), "backing off on device a");
        s.want("b");
        check(s.shouldOpen(3000), "picking device b opens it at once");
        s.opened(3000);
        s.want("");
        check(s.shouldClose(), "device removed from the choice: close");
    }
    { // Microphone choice never picks the cable MicForge plays into.
        const std::vector<Device> caps{{"cable", "CABLE Output"}, {"usb", "USB Mic"}, {"web", "Webcam"}};
        check(chooseInput("", "usb", caps, "cable") == "usb", "input: system default when it's a real mic");
        check(chooseInput("", "cable", caps, "cable") == "usb", "input: default is the cable -> first real mic");
        check(chooseInput("web", "usb", caps, "cable") == "web", "input: the user's choice wins");
        check(chooseInput("gone", "usb", caps, "cable") == "", "input: chosen mic unplugged -> none (never silently another)");
        check(chooseInput("cable", "usb", caps, "cable") == "usb", "input: the cable is never used even if chosen");
        check(chooseInput("", "cable", {{"cable", "CABLE Output"}}, "cable") == "", "input: only the cable -> none");
    }
    { // Loop warnings.
        auto w = loopWarnings("cableIn", "cableIn", "usb", "cableOut", "CABLE Output");
        check(w.size() == 1 && w[0].find("echo") != std::string::npos, "warning: Windows plays sound into the cable");
        w = loopWarnings("speakers", "cableIn", "cableOut", "cableOut", "CABLE Output");
        check(w.size() == 1 && w[0].find("default Windows microphone") != std::string::npos, "warning: cable is the default mic");
        check(loopWarnings("speakers", "cableIn", "usb", "cableOut", "").empty(), "no warning for a normal setup");
    }
    std::printf("\nstream policy tests: %s (%d failure%s)\n", failures ? "FAILED" : "ALL PASSED", failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
