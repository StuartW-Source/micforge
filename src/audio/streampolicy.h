// Decisions for the Windows audio backend that don't need Windows: when to (re)open a stream, which
// microphone to use, and which setups loop sound back. Kept here, free of WASAPI types, so they are tested
// on every platform (tests/streampolicy_test.cpp).
//
// Why this exists: the first Windows build re-created every stream (microphone, cable, speakers) every
// 1-2 seconds whenever anything was missing or failed, forever. Rapid open/close cycles can destabilise
// audio drivers and the Windows audio service. Now each stream recovers on its own, a missing device never
// causes retries, failures back off exponentially, and a hard cap stops any loop.
#pragma once

#include <algorithm>
#include <cstdint>
#include <deque>
#include <string>
#include <vector>

namespace mf::streampolicy {

// One stream (microphone capture, cable output or monitor) and its recovery state.
class Slot {
public:
    static constexpr int64_t kFirstRetryMs = 2000;
    static constexpr int64_t kMaxRetryMs = 60000;
    static constexpr int kMaxOpensPerMinute = 6; // more than this and the slot waits a full minute

    // The device it should use ("" = none: stay closed, no retries).
    void want(const std::string &id) {
        if (id == m_want) return;
        m_want = id;
        m_failures = 0;     // a different device deserves a fresh start
        m_retryAt = 0;
    }
    const std::string &wanted() const { return m_want; }
    const std::string &current() const { return m_have; }
    bool isOpen() const { return !m_have.empty(); }

    // Should the audio thread (re)open now? Only when it wants a device it doesn't have, and any back-off
    // has passed. Never for "" (missing device): that waits for a device notification instead.
    bool shouldOpen(int64_t nowMs) const {
        if (m_want.empty() || m_want == m_have) return false;
        if (nowMs < m_retryAt) return false;
        return true;
    }
    // Should an open stream be closed (it wants another device, or none)?
    bool shouldClose() const { return !m_have.empty() && m_have != m_want; }

    void opened(int64_t nowMs) {
        m_have = m_want;
        noteOpen(nowMs);
    }
    // Opening failed, or a running stream failed: close it and wait before the next try.
    void failed(int64_t nowMs) {
        m_have.clear();
        ++m_failures;
        int64_t wait = kFirstRetryMs;
        for (int i = 1; i < m_failures && wait < kMaxRetryMs; ++i) wait *= 2;
        wait = std::min(wait, kMaxRetryMs);
        if (churning(nowMs)) wait = kMaxRetryMs;
        m_retryAt = nowMs + wait;
    }
    void closed() { m_have.clear(); }
    // Ran fine for a while: forget earlier failures.
    void healthy() { m_failures = 0; }

    int failures() const { return m_failures; }
    int64_t retryAt() const { return m_retryAt; }
    // Opens in the last minute (also counts attempts that failed later).
    int opensLastMinute(int64_t nowMs) {
        prune(nowMs);
        return int(m_opens.size());
    }
    void attempt(int64_t nowMs) { noteOpen(nowMs); }

private:
    void noteOpen(int64_t nowMs) {
        prune(nowMs);
        if (m_opens.empty() || m_opens.back() != nowMs) m_opens.push_back(nowMs);
    }
    void prune(int64_t nowMs) {
        while (!m_opens.empty() && nowMs - m_opens.front() > 60000) m_opens.pop_front();
    }
    bool churning(int64_t nowMs) {
        prune(nowMs);
        return int(m_opens.size()) >= kMaxOpensPerMinute;
    }

    std::string m_want, m_have;
    int m_failures = 0;
    int64_t m_retryAt = 0;
    std::deque<int64_t> m_opens;
};

struct Device {
    std::string id, name;
};

// The microphone to process: the user's choice if it's present; otherwise the system default unless that
// is the cable MicForge plays into (it would hear itself); otherwise the first real microphone.
inline std::string chooseInput(const std::string &chosen, const std::string &systemDefault,
                               const std::vector<Device> &captures, const std::string &cableCapture) {
    auto present = [&](const std::string &id) {
        return !id.empty() && std::any_of(captures.begin(), captures.end(), [&](const Device &d) { return d.id == id; });
    };
    if (!chosen.empty() && chosen != cableCapture) return present(chosen) ? chosen : std::string();
    if (present(systemDefault) && systemDefault != cableCapture) return systemDefault;
    for (const auto &d : captures)
        if (d.id != cableCapture) return d.id;
    return {};
}

// Setups that send sound round in a loop, worth telling the user about (plain English).
inline std::vector<std::string> loopWarnings(const std::string &defaultPlayback, const std::string &output,
                                             const std::string &defaultRecording, const std::string &cableCapture,
                                             const std::string &cableName) {
    std::vector<std::string> w;
    if (!output.empty() && defaultPlayback == output)
        w.push_back("Windows is playing all sound into the virtual cable, so your calls would hear themselves (echo, "
                    "feedback). In Windows Sound settings, set your speakers or headphones as the default output.");
    if (!cableCapture.empty() && defaultRecording == cableCapture)
        w.push_back("The virtual cable (" + (cableName.empty() ? std::string("CABLE Output") : cableName)
                    + ") is your default Windows microphone. That's fine for apps, but MicForge itself needs your real "
                      "microphone: pick it in Audio Devices.");
    return w;
}

} // namespace mf::streampolicy
