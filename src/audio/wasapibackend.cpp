// Windows audio backend (WASAPI, shared mode). See docs/WINDOWS.md.
//
// Threads:
//  - control thread: device lists, the system default microphone, picking the output (a virtual audio cable),
//    whether an app records from the cable, and recovery. Woken by device notifications or once a second.
//  - audio thread (MMCSS "Pro Audio"): owns the streams. Event-driven capture at 48 kHz float (Windows
//    converts the format), AudioCore::processInput, then tops up the output stream (the cable) and the
//    monitor stream (speakers) from AudioCore's rings. Rebuilds the streams when the control thread changes
//    the configuration or a device disappears.
// Windows has no user-mode virtual microphone, so the processed voice goes to a virtual cable's playback
// end ("CABLE Input"); apps record from its other end ("CABLE Output"). MicForge never captures from the
// cable it plays into (that would feed back).
#include "audio/audiobackend.h"
#include "audio/audiocore.h"

#include <windows.h>
#include <initguid.h> // defines the property keys and GUIDs below in this file
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audiopolicy.h>
#include <avrt.h>
#include <ksmedia.h>
#include <propkeydef.h>
#include <functiondiscoverykeys_devpkey.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cwctype>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace mf {
namespace {

// ---------------------------------------------------------------- small helpers

template <typename T> struct Com {
    T *p = nullptr;
    Com() = default;
    Com(const Com &) = delete;
    Com &operator=(const Com &) = delete;
    ~Com() { reset(); }
    void reset() { if (p) { p->Release(); p = nullptr; } }
    T **put() { reset(); return &p; }
    T *operator->() const { return p; }
    explicit operator bool() const { return p != nullptr; }
};

struct ComInit {
    bool ok;
    ComInit() : ok(SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED))) {}
    ~ComInit() { if (ok) CoUninitialize(); }
};

std::string utf8(const wchar_t *w) {
    if (!w) return {};
    const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(size_t(std::max(n, 1)) - 1, '\0');
    if (n > 1) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

std::wstring wide(const std::string &s) {
    const int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(size_t(std::max(n, 1)) - 1, L'\0');
    if (n > 1) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return s;
}

std::string hr(HRESULT h) {
    char b[32];
    std::snprintf(b, sizeof b, "0x%08lX", static_cast<unsigned long>(h));
    return b;
}

std::string propString(IMMDevice *d, const PROPERTYKEY &key) {
    Com<IPropertyStore> store;
    if (FAILED(d->OpenPropertyStore(STGM_READ, store.put()))) return {};
    PROPVARIANT v;
    PropVariantInit(&v);
    std::string out;
    if (SUCCEEDED(store->GetValue(key, &v)) && v.vt == VT_LPWSTR) out = utf8(v.pwszVal);
    PropVariantClear(&v);
    return out;
}

std::string deviceId(IMMDevice *d) {
    LPWSTR id = nullptr;
    if (FAILED(d->GetId(&id))) return {};
    std::string s = utf8(id);
    CoTaskMemFree(id);
    return s;
}

struct Endpoint {
    std::string id, name, adapter; // adapter: the driver's name, e.g. "VB-Audio Virtual Cable"
};

std::vector<Endpoint> listEndpoints(IMMDeviceEnumerator *en, EDataFlow flow) {
    std::vector<Endpoint> out;
    Com<IMMDeviceCollection> col;
    if (FAILED(en->EnumAudioEndpoints(flow, DEVICE_STATE_ACTIVE, col.put()))) return out;
    UINT n = 0;
    col->GetCount(&n);
    for (UINT i = 0; i < n; ++i) {
        Com<IMMDevice> d;
        if (FAILED(col->Item(i, d.put()))) continue;
        out.push_back({deviceId(d.p), propString(d.p, PKEY_Device_FriendlyName), propString(d.p, PKEY_DeviceInterface_FriendlyName)});
    }
    return out;
}

std::string defaultEndpoint(IMMDeviceEnumerator *en, EDataFlow flow) {
    Com<IMMDevice> d;
    if (FAILED(en->GetDefaultAudioEndpoint(flow, eConsole, d.put()))) return {};
    return deviceId(d.p);
}

// A playback device that is a virtual cable (VB-CABLE, VB-Audio VoiceMeeter, Virtual Audio Cable, ...).
bool looksVirtual(const Endpoint &e) {
    const std::string s = lower(e.name + " " + e.adapter);
    return s.find("cable") != std::string::npos || s.find("vb-audio") != std::string::npos
        || s.find("virtual") != std::string::npos || s.find("voicemeeter") != std::string::npos;
}

WAVEFORMATEXTENSIBLE floatFormat(int channels) {
    WAVEFORMATEXTENSIBLE f{};
    f.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    f.Format.nChannels = WORD(channels);
    f.Format.nSamplesPerSec = AudioCore::kRate;
    f.Format.wBitsPerSample = 32;
    f.Format.nBlockAlign = WORD(channels * 4);
    f.Format.nAvgBytesPerSec = DWORD(AudioCore::kRate * channels * 4);
    f.Format.cbSize = sizeof(WAVEFORMATEXTENSIBLE) - sizeof(WAVEFORMATEX);
    f.Samples.wValidBitsPerSample = 32;
    f.dwChannelMask = channels == 1 ? SPEAKER_FRONT_CENTER : (SPEAKER_FRONT_LEFT | SPEAKER_FRONT_RIGHT);
    f.SubFormat = KSDATAFORMAT_SUBTYPE_IEEE_FLOAT;
    return f;
}

constexpr DWORD kConvert = AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
constexpr REFERENCE_TIME kCaptureBuffer = 200000; // 20 ms (100 ns units)
constexpr REFERENCE_TIME kRenderBuffer = 600000;  // 60 ms
constexpr uint32_t kRenderTarget = 1440;          // keep ~30 ms queued in each output

// One playback stream fed from an AudioCore ring by the audio thread.
struct RenderStream {
    Com<IAudioClient> client;
    Com<IAudioRenderClient> render;
    UINT32 bufferFrames = 0;
    int channels = 2;
    std::vector<float> mono;

    HRESULT open(IMMDeviceEnumerator *en, const std::string &id) {
        close();
        Com<IMMDevice> dev;
        HRESULT h = en->GetDevice(wide(id).c_str(), dev.put());
        if (FAILED(h)) return h;
        if (FAILED(h = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(client.put())))) return h;
        WAVEFORMATEXTENSIBLE f = floatFormat(channels);
        if (FAILED(h = client->Initialize(AUDCLNT_SHAREMODE_SHARED, kConvert, kRenderBuffer, 0, &f.Format, nullptr))) return h;
        if (FAILED(h = client->GetBufferSize(&bufferFrames))) return h;
        if (FAILED(h = client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void **>(render.put())))) return h;
        mono.assign(bufferFrames, 0.0f);
        return client->Start();
    }
    void close() {
        if (client) client->Stop();
        render.reset();
        client.reset();
    }
    // Top up to ~30 ms queued. `read` fills mono samples (AudioCore::readVirtualMic / readMonitor).
    template <typename F> HRESULT feed(F &&read) {
        if (!client) return S_OK;
        UINT32 padding = 0;
        HRESULT h = client->GetCurrentPadding(&padding);
        if (FAILED(h)) return h;
        if (padding >= kRenderTarget) return S_OK;
        const UINT32 n = std::min(kRenderTarget - padding, bufferFrames - padding);
        if (n == 0) return S_OK;
        BYTE *data = nullptr;
        if (FAILED(h = render->GetBuffer(n, &data))) return h;
        read(mono.data(), n);
        float *out = reinterpret_cast<float *>(data);
        for (UINT32 i = 0; i < n; ++i)
            for (int c = 0; c < channels; ++c) out[size_t(i) * size_t(channels) + size_t(c)] = mono[i];
        return render->ReleaseBuffer(n, 0);
    }
};

class WasapiBackend;

// Device notifications arrive on a system thread: just wake the control thread.
class Notifier final : public IMMNotificationClient {
public:
    explicit Notifier(WasapiBackend *b) : m_backend(b) {}
    ULONG STDMETHODCALLTYPE AddRef() override { return ++m_refs; }
    ULONG STDMETHODCALLTYPE Release() override { const ULONG r = --m_refs; if (r == 0) delete this; return r; }
    HRESULT STDMETHODCALLTYPE QueryInterface(REFIID iid, void **out) override {
        if (iid == __uuidof(IUnknown) || iid == __uuidof(IMMNotificationClient)) { *out = this; AddRef(); return S_OK; }
        *out = nullptr;
        return E_NOINTERFACE;
    }
    HRESULT STDMETHODCALLTYPE OnDeviceStateChanged(LPCWSTR, DWORD) override;
    HRESULT STDMETHODCALLTYPE OnDeviceAdded(LPCWSTR) override;
    HRESULT STDMETHODCALLTYPE OnDeviceRemoved(LPCWSTR) override;
    HRESULT STDMETHODCALLTYPE OnDefaultDeviceChanged(EDataFlow, ERole, LPCWSTR) override;
    HRESULT STDMETHODCALLTYPE OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }

private:
    std::atomic<ULONG> m_refs{1};
    WasapiBackend *m_backend;
};

// ---------------------------------------------------------------- backend

class WasapiBackend final : public IAudioBackend {
public:
    WasapiBackend(AudioCore &core, const BackendConfig &cfg) : m_core(core), m_cfg(cfg) {
        m_wakeControl = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        m_wakeAudio = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    }
    ~WasapiBackend() override {
        m_quit = true;
        SetEvent(m_wakeControl);
        SetEvent(m_wakeAudio);
        if (m_control.joinable()) m_control.join();
        if (m_audio.joinable()) m_audio.join();
        CloseHandle(m_wakeControl);
        CloseHandle(m_wakeAudio);
    }

    std::string name() const override { return "WASAPI"; }
    std::string version() const override {
        OSVERSIONINFOEXW v{};
        v.dwOSVersionInfoSize = sizeof v;
        using RtlGetVersionFn = LONG(WINAPI *)(OSVERSIONINFOEXW *);
        if (auto fn = reinterpret_cast<RtlGetVersionFn>(GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "RtlGetVersion"))) fn(&v);
        return "WASAPI (Windows " + std::to_string(v.dwMajorVersion) + "." + std::to_string(v.dwMinorVersion) + "."
             + std::to_string(v.dwBuildNumber) + ")";
    }

    bool start() override {
        if (m_started) return m_connected;
        m_started = true;
        m_control = std::thread([this] { controlLoop(); });
        m_audio = std::thread([this] { audioLoop(); });
        // Wait briefly for the first device scan so the UI starts with a device list.
        std::unique_lock lk(m_mutex);
        m_cv.wait_for(lk, std::chrono::seconds(3), [this] { return m_scanned || m_quit; });
        return m_connected;
    }
    std::string error() const override { std::lock_guard lk(m_mutex); return m_error; }
    bool connected() const override { return m_connected; }
    bool inputRunning() const override {
        const int64_t last = m_lastPacketMs.load();
        return last != 0 && nowMs() - last < 500;
    }
    bool virtualMicInUse() const override { return m_inUse; }

    void setInputDevice(const std::string &id) override {
        { std::lock_guard lk(m_mutex); m_wantInput = id; }
        SetEvent(m_wakeControl);
    }
    void setMonitor(bool on) override {
        m_core.setMonitorEnabled(on);
        m_wantMonitor = on;
        SetEvent(m_wakeControl);
    }
    std::string defaultInputDevice() const override { std::lock_guard lk(m_mutex); return m_defaultInput; }

    bool hasOutputChoice() const override { return true; }
    std::vector<InputDevice> outputDevices() const override {
        std::lock_guard lk(m_mutex);
        std::vector<InputDevice> out;
        for (const auto &e : m_renders) out.push_back({e.id, e.name});
        return out;
    }
    void setOutputDevice(const std::string &id) override {
        { std::lock_guard lk(m_mutex); m_wantOutput = id; }
        SetEvent(m_wakeControl);
    }
    std::string outputDevice() const override { std::lock_guard lk(m_mutex); return m_output.id; }
    std::string virtualMicName() const override { std::lock_guard lk(m_mutex); return m_cableCapture.name; }

    void notify(bool defaultChanged) {
        if (defaultChanged) m_defaultDirty = true;
        m_devicesDirty = true;
        SetEvent(m_wakeControl);
    }

private:
    static int64_t nowMs() {
        return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    void setError(const std::string &e) {
        bool changed;
        { std::lock_guard lk(m_mutex); changed = m_error != e; m_error = e; }
        if (changed && onStateChanged) onStateChanged();
    }

    // ---- control thread
    void controlLoop() {
        ComInit com;
        Com<IMMDeviceEnumerator> en;
        Notifier *notifier = nullptr;
        if (!com.ok || FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                               reinterpret_cast<void **>(en.put())))) {
            setError("Windows audio isn't available (couldn't open the device list)");
            std::lock_guard lk(m_mutex);
            m_scanned = true;
            m_cv.notify_all();
            return;
        }
        notifier = new Notifier(this);
        en->RegisterEndpointNotificationCallback(notifier);
        m_connected = true;
        m_devicesDirty = true;
        std::string lastDefault;
        while (!m_quit) {
            if (m_devicesDirty.exchange(false)) rescan(en.p);
            const std::string def = defaultEndpoint(en.p, eCapture);
            if (def != lastDefault || m_defaultDirty.exchange(false)) {
                bool changed;
                {
                    std::lock_guard lk(m_mutex);
                    // Never offer the cable's recording end as "your microphone": MicForge would hear itself.
                    m_defaultInput = def == m_cableCapture.id ? std::string() : def;
                    changed = def != lastDefault;
                }
                lastDefault = def;
                if (changed && onDefaultInputChanged) onDefaultInputChanged();
            }
            publishConfig(en.p);
            pollSessions(en.p);
            WaitForSingleObject(m_wakeControl, 1000);
        }
        en->UnregisterEndpointNotificationCallback(notifier);
        notifier->Release();
    }

    void rescan(IMMDeviceEnumerator *en) {
        const auto captures = listEndpoints(en, eCapture);
        const auto renders = listEndpoints(en, eRender);
        std::vector<InputDevice> inputs;
        bool outputsChanged = false;
        {
            std::lock_guard lk(m_mutex);
            m_captures = captures;
            outputsChanged = renders.size() != m_renders.size()
                || !std::equal(renders.begin(), renders.end(), m_renders.begin(), [](const Endpoint &a, const Endpoint &b) { return a.id == b.id; });
            m_renders = renders;
            resolveOutputLocked();
            for (const auto &c : captures)
                if (c.id != m_cableCapture.id) inputs.push_back({c.id, c.name});
            m_scanned = true;
        }
        m_cv.notify_all();
        if (onDevicesChanged) onDevicesChanged(inputs);
        if (outputsChanged && onOutputsChanged) onOutputsChanged();
    }

    // Pick the output (the user's choice, else the first virtual cable) and the cable's recording end.
    void resolveOutputLocked() {
        Endpoint out;
        for (const auto &r : m_renders) if (!m_wantOutput.empty() && r.id == m_wantOutput) out = r;
        if (out.id.empty() && m_wantOutput.empty())
            for (const auto &r : m_renders) if (looksVirtual(r)) { out = r; break; }
        Endpoint cap;
        if (!out.id.empty())
            for (const auto &c : m_captures)
                if (!out.adapter.empty() && c.adapter == out.adapter) { cap = c; break; }
        const bool changed = out.id != m_output.id || cap.id != m_cableCapture.id || cap.name != m_cableCapture.name;
        m_output = out;
        m_cableCapture = cap;
        if (changed) m_outputsDirty = true;
    }

    // Hand the wanted configuration to the audio thread.
    void publishConfig(IMMDeviceEnumerator *en) {
        Config c;
        bool outputsChanged = false;
        {
            std::lock_guard lk(m_mutex);
            resolveOutputLocked();
            outputsChanged = m_outputsDirty;
            m_outputsDirty = false;
            c.input = m_wantInput.empty() ? m_defaultInput : m_wantInput;
            if (c.input == m_cableCapture.id) c.input.clear();
            c.output = m_output.id;
            if (m_wantMonitor) {
                const std::string speakers = defaultEndpoint(en, eRender);
                if (speakers != m_output.id) c.monitor = speakers; // never monitor into the cable
            }
            if (!(c == m_config)) {
                m_config = c;
                ++m_configGen;
                SetEvent(m_wakeAudio);
            }
        }
        if (outputsChanged && onOutputsChanged) onOutputsChanged();
    }

    // Is an app recording from the cable's other end? (Active audio sessions on it, other than ours.)
    void pollSessions(IMMDeviceEnumerator *en) {
        std::string capId;
        { std::lock_guard lk(m_mutex); capId = m_cableCapture.id; }
        bool inUse = false;
        if (!capId.empty()) {
            Com<IMMDevice> dev;
            Com<IAudioSessionManager2> mgr;
            Com<IAudioSessionEnumerator> sessions;
            if (SUCCEEDED(en->GetDevice(wide(capId).c_str(), dev.put()))
                && SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(mgr.put())))
                && SUCCEEDED(mgr->GetSessionEnumerator(sessions.put()))) {
                int n = 0;
                sessions->GetCount(&n);
                for (int i = 0; i < n && !inUse; ++i) {
                    Com<IAudioSessionControl> ctl;
                    Com<IAudioSessionControl2> ctl2;
                    AudioSessionState st = AudioSessionStateInactive;
                    DWORD pid = 0;
                    if (FAILED(sessions->GetSession(i, ctl.put())) || FAILED(ctl->GetState(&st))) continue;
                    if (SUCCEEDED(ctl->QueryInterface(__uuidof(IAudioSessionControl2), reinterpret_cast<void **>(ctl2.put()))))
                        ctl2->GetProcessId(&pid);
                    if (st == AudioSessionStateActive && pid != GetCurrentProcessId()) inUse = true;
                }
            }
        }
        if (inUse != m_inUse.exchange(inUse) && onStateChanged) onStateChanged();
    }

    // ---- audio thread
    struct Config {
        std::string input, output, monitor;
        bool operator==(const Config &o) const { return input == o.input && output == o.output && monitor == o.monitor; }
    };

    void audioLoop() {
        ComInit com;
        DWORD taskIndex = 0;
        HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
        Com<IMMDeviceEnumerator> en;
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), reinterpret_cast<void **>(en.put()));
        HANDLE captureEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        Com<IAudioClient> capClient;
        Com<IAudioCaptureClient> capture;
        RenderStream out, monitor;
        int channels = 2;
        uint64_t gen = ~0ull;
        Config cfg;
        int64_t retryAt = 0;

        auto teardown = [&] {
            if (capClient) capClient->Stop();
            capture.reset();
            capClient.reset();
            out.close();
            monitor.close();
            m_lastPacketMs = 0;
        };
        // (Re)create the streams for `cfg`. Called only here, so AudioCore's reset functions are safe.
        auto build = [&]() -> bool {
            teardown();
            m_core.resetChain();
            m_core.resetOutputs();
            if (!en) { setError("Windows audio isn't available"); return false; }
            std::string problem;
            if (!cfg.input.empty()) {
                Com<IMMDevice> dev;
                HRESULT h = en->GetDevice(wide(cfg.input).c_str(), dev.put());
                WAVEFORMATEX *mix = nullptr;
                if (SUCCEEDED(h)) h = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(capClient.put()));
                if (SUCCEEDED(h) && SUCCEEDED(capClient->GetMixFormat(&mix))) {
                    channels = std::clamp<int>(mix->nChannels, 1, 2);
                    CoTaskMemFree(mix);
                }
                WAVEFORMATEXTENSIBLE f = floatFormat(channels);
                if (SUCCEEDED(h)) h = capClient->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK | kConvert,
                                                            kCaptureBuffer, 0, &f.Format, nullptr);
                if (SUCCEEDED(h)) h = capClient->SetEventHandle(captureEvent);
                if (SUCCEEDED(h)) h = capClient->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void **>(capture.put()));
                if (SUCCEEDED(h)) {
                    REFERENCE_TIME lat = 0;
                    capClient->GetStreamLatency(&lat);
                    m_core.stats.inputLatencyMs.store(float(lat + kCaptureBuffer) / 10000.0f);
                    h = capClient->Start();
                }
                if (FAILED(h)) {
                    capture.reset();
                    capClient.reset();
                    problem = h == E_ACCESSDENIED
                        ? "Windows is blocking microphone access: allow it in Settings > Privacy & security > Microphone ("
                              "\"Let desktop apps access your microphone\")"
                        : "couldn't open the microphone (" + hr(h) + ")";
                }
            } else {
                problem = "no microphone found";
            }
            if (!cfg.output.empty()) {
                const HRESULT h = out.open(en.p, cfg.output);
                if (FAILED(h)) { out.close(); if (problem.empty()) problem = "couldn't open the output device (" + hr(h) + ")"; }
                else m_core.stats.outputLatencyMs.store(float(kRenderTarget) * 1000.0f / AudioCore::kRate);
            } else if (problem.empty()) {
                problem = "no virtual audio cable found: install one (e.g. VB-CABLE) so apps can hear MicForge";
            }
            if (!cfg.monitor.empty() && FAILED(monitor.open(en.p, cfg.monitor))) monitor.close();
            m_core.stats.graphRate.store(AudioCore::kRate);
            setError(problem);
            return problem.empty();
        };

        std::vector<float> silence;
        while (!m_quit) {
            const uint64_t g = m_configGen.load();
            if (g != gen || (retryAt != 0 && nowMs() >= retryAt)) {
                gen = g;
                { std::lock_guard lk(m_mutex); cfg = m_config; }
                retryAt = build() ? 0 : nowMs() + 2000;
                if (onStateChanged) onStateChanged();
            }
            HANDLE waits[2] = {captureEvent, m_wakeAudio};
            const DWORD r = WaitForMultipleObjects(2, waits, FALSE, capture ? 50 : 10);
            if (m_quit) break;
            HRESULT h = S_OK;
            if (capture && r == WAIT_OBJECT_0) {
                UINT32 packet = 0;
                while (SUCCEEDED(h = capture->GetNextPacketSize(&packet)) && packet > 0) {
                    BYTE *data = nullptr;
                    UINT32 frames = 0;
                    DWORD flags = 0;
                    if (FAILED(h = capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
                    if (flags & AUDCLNT_BUFFERFLAGS_SILENT) {
                        if (silence.size() < size_t(frames) * size_t(channels)) silence.assign(size_t(frames) * size_t(channels), 0.0f);
                        m_core.processInput(silence.data(), channels, frames);
                    } else {
                        m_core.processInput(reinterpret_cast<const float *>(data), channels, frames);
                    }
                    capture->ReleaseBuffer(frames);
                    m_lastPacketMs = nowMs();
                }
            }
            // Without a microphone, keep the outputs fed with silence-on-underrun from the rings.
            if (SUCCEEDED(h)) h = out.feed([&](float *o, uint32_t n) { m_core.readVirtualMic(o, n); });
            if (SUCCEEDED(h) && monitor.client) {
                const HRESULT hm = monitor.feed([&](float *o, uint32_t n) { m_core.readMonitor(o, n); });
                if (FAILED(hm)) monitor.close(); // speakers gone: carry on without listening
            }
            if (FAILED(h)) {
                // Device unplugged or the audio service restarted: rebuild shortly.
                teardown();
                setError(h == AUDCLNT_E_DEVICE_INVALIDATED ? "the microphone or output device was disconnected"
                         : h == AUDCLNT_E_SERVICE_NOT_RUNNING ? "the Windows audio service isn't running" : "audio stream error (" + hr(h) + ")");
                retryAt = nowMs() + 1000;
                m_devicesDirty = true;
                SetEvent(m_wakeControl);
                if (onStateChanged) onStateChanged();
            }
        }
        teardown();
        CloseHandle(captureEvent);
        if (mmcss) AvRevertMmThreadCharacteristics(mmcss);
    }

    AudioCore &m_core;
    BackendConfig m_cfg;
    std::thread m_control, m_audio;
    HANDLE m_wakeControl = nullptr, m_wakeAudio = nullptr;
    std::atomic<bool> m_quit{false}, m_connected{false}, m_inUse{false}, m_wantMonitor{false};
    std::atomic<bool> m_devicesDirty{false}, m_defaultDirty{false};
    std::atomic<int64_t> m_lastPacketMs{0};
    std::atomic<uint64_t> m_configGen{0};
    bool m_started = false;

    mutable std::mutex m_mutex; // everything below
    std::condition_variable m_cv;
    bool m_scanned = false, m_outputsDirty = false;
    std::string m_error, m_wantInput, m_wantOutput, m_defaultInput;
    std::vector<Endpoint> m_captures, m_renders;
    Endpoint m_output, m_cableCapture;
    Config m_config;
};

HRESULT Notifier::OnDeviceStateChanged(LPCWSTR, DWORD) { m_backend->notify(false); return S_OK; }
HRESULT Notifier::OnDeviceAdded(LPCWSTR) { m_backend->notify(false); return S_OK; }
HRESULT Notifier::OnDeviceRemoved(LPCWSTR) { m_backend->notify(false); return S_OK; }
HRESULT Notifier::OnDefaultDeviceChanged(EDataFlow, ERole role, LPCWSTR) {
    if (role == eConsole) m_backend->notify(true);
    return S_OK;
}

} // namespace

std::unique_ptr<IAudioBackend> createAudioBackend(AudioCore &core, const BackendConfig &config) {
    return std::make_unique<WasapiBackend>(core, config);
}

} // namespace mf
