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
#include "audio/streampolicy.h"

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
        // Windows turns "other sounds" down by 80% while a call runs (Sound > Communications). Our stream is
        // the user's voice going into the call, so opt out; and name it in the volume mixer.
        Com<IAudioSessionControl> session;
        if (SUCCEEDED(client->GetService(__uuidof(IAudioSessionControl), reinterpret_cast<void **>(session.put())))) {
            session->SetDisplayName(L"MicForge", nullptr);
            Com<IAudioSessionControl2> session2;
            if (SUCCEEDED(session->QueryInterface(__uuidof(IAudioSessionControl2), reinterpret_cast<void **>(session2.put()))))
                session2->SetDuckingPreference(TRUE);
        }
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
    std::string warning() const override { std::lock_guard lk(m_mutex); return m_warning; }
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
    void log(const std::string &line) { if (onLog) onLog("audio (WASAPI): " + line); }
    void setError(const std::string &e) {
        bool changed;
        { std::lock_guard lk(m_mutex); changed = m_error != e; m_error = e; }
        if (changed) {
            if (!e.empty()) log("problem: " + e);
            if (onStateChanged) onStateChanged();
        }
    }

    // ---- control thread: devices, defaults, the output choice, "in use". Never touches streams.
    void controlLoop() {
        ComInit com;
        Com<IMMDeviceEnumerator> en;
        if (!com.ok || FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator),
                                               reinterpret_cast<void **>(en.put())))) {
            setError("Windows audio isn't available (couldn't open the device list)");
            std::lock_guard lk(m_mutex);
            m_scanned = true;
            m_cv.notify_all();
            return;
        }
        auto *notifier = new Notifier(this);
        en->RegisterEndpointNotificationCallback(notifier);
        m_connected = true;
        m_devicesDirty = true;
        std::string lastDefault = "?";
        int64_t nextSessionPoll = 0;
        while (!m_quit) {
            if (m_devicesDirty.exchange(false)) {
                // Device changes come in bursts (a driver install or a USB replug fires many): let them settle.
                for (int i = 0; i < 4 && !m_quit && WaitForSingleObject(m_wakeControl, 150) == WAIT_OBJECT_0;) ++i;
                m_devicesDirty = false;
                rescan(en.p);
            }
            const std::string def = defaultEndpoint(en.p, eCapture);
            if (def != lastDefault || m_defaultDirty.exchange(false)) {
                bool changed;
                {
                    std::lock_guard lk(m_mutex);
                    m_systemDefaultInput = def;
                    changed = updateDefaultInputLocked();
                }
                lastDefault = def;
                if (changed && onDefaultInputChanged) onDefaultInputChanged();
            }
            publishConfig(en.p);
            if (nowMs() >= nextSessionPoll) {
                pollSessions(en.p);
                nextSessionPoll = nowMs() + 3000;
            }
            WaitForSingleObject(m_wakeControl, 2000);
        }
        m_sessionMgr.reset();
        en->UnregisterEndpointNotificationCallback(notifier);
        notifier->Release();
    }

    // The microphone offered as "system default": never the cable MicForge plays into (it would hear itself);
    // if Windows' default is the cable (VB-CABLE's installer often does that), the first real microphone.
    bool updateDefaultInputLocked() {
        std::vector<streampolicy::Device> caps;
        for (const auto &c : m_captures) caps.push_back({c.id, c.name});
        const std::string d = streampolicy::chooseInput("", m_systemDefaultInput, caps, m_cableCapture.id);
        const bool changed = d != m_defaultInput;
        m_defaultInput = d;
        return changed;
    }

    void rescan(IMMDeviceEnumerator *en) {
        const auto captures = listEndpoints(en, eCapture);
        const auto renders = listEndpoints(en, eRender);
        std::vector<InputDevice> inputs;
        bool outputsChanged = false, defaultChanged = false;
        {
            std::lock_guard lk(m_mutex);
            m_captures = captures;
            outputsChanged = renders.size() != m_renders.size()
                || !std::equal(renders.begin(), renders.end(), m_renders.begin(), [](const Endpoint &a, const Endpoint &b) { return a.id == b.id; });
            m_renders = renders;
            resolveOutputLocked();
            defaultChanged = updateDefaultInputLocked();
            for (const auto &c : captures)
                if (c.id != m_cableCapture.id) inputs.push_back({c.id, c.name});
            m_scanned = true;
        }
        m_cv.notify_all();
        log(std::to_string(captures.size()) + " recording and " + std::to_string(renders.size()) + " playback devices");
        if (onDevicesChanged) onDevicesChanged(inputs);
        if (outputsChanged && onOutputsChanged) onOutputsChanged();
        if (defaultChanged && onDefaultInputChanged) onDefaultInputChanged();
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

    std::string nameOfLocked(const std::string &id) const {
        for (const auto &e : m_captures) if (e.id == id) return e.name;
        for (const auto &e : m_renders) if (e.id == id) return e.name;
        return id;
    }

    // Hand the wanted configuration to the audio thread, and work out setup warnings.
    void publishConfig(IMMDeviceEnumerator *en) {
        Config c;
        bool outputsChanged = false, warningChanged = false;
        std::string warning;
        const std::string speakers = defaultEndpoint(en, eRender);
        {
            std::lock_guard lk(m_mutex);
            resolveOutputLocked();
            outputsChanged = m_outputsDirty;
            m_outputsDirty = false;
            std::vector<streampolicy::Device> caps;
            for (const auto &e : m_captures) caps.push_back({e.id, e.name});
            c.input = streampolicy::chooseInput(m_wantInput, m_defaultInput, caps, m_cableCapture.id);
            c.output = m_output.id;
            // Listen goes to the default playback device, but never into the cable.
            if (m_wantMonitor && speakers != m_output.id) c.monitor = speakers;
            c.inputName = nameOfLocked(c.input);
            c.outputName = nameOfLocked(c.output);
            c.monitorName = nameOfLocked(c.monitor);
            c.inputMissing = !m_wantInput.empty() && c.input.empty();
            c.haveAnyMic = std::any_of(m_captures.begin(), m_captures.end(), [&](const Endpoint &e) { return e.id != m_cableCapture.id; });
            if (!(c == m_config) || m_configGen.load() == 0) {
                m_config = c;
                ++m_configGen; // the first publish (after the first device scan) is generation 1
                SetEvent(m_wakeAudio);
            }
            std::string w;
            for (const auto &line : streampolicy::loopWarnings(speakers, m_output.id, m_systemDefaultInput, m_cableCapture.id, m_cableCapture.name))
                w += (w.empty() ? "" : "\n") + line;
            warningChanged = w != m_warning;
            m_warning = w;
            warning = w;
        }
        if (warningChanged && !warning.empty()) log("warning: " + warning);
        if (outputsChanged && onOutputsChanged) onOutputsChanged();
        if (warningChanged && onStateChanged) onStateChanged();
    }

    // Is an app recording from the cable's other end? (Active audio sessions on it, other than ours.)
    // The session manager is kept while the cable stays the same, rather than re-activated on every poll.
    void pollSessions(IMMDeviceEnumerator *en) {
        std::string capId;
        { std::lock_guard lk(m_mutex); capId = m_cableCapture.id; }
        if (capId != m_sessionDevice) {
            m_sessionMgr.reset();
            m_sessionDevice = capId;
            Com<IMMDevice> dev;
            if (!capId.empty() && SUCCEEDED(en->GetDevice(wide(capId).c_str(), dev.put())))
                dev->Activate(__uuidof(IAudioSessionManager2), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(m_sessionMgr.put()));
        }
        bool inUse = false;
        Com<IAudioSessionEnumerator> sessions;
        if (m_sessionMgr && SUCCEEDED(m_sessionMgr->GetSessionEnumerator(sessions.put()))) {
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
        } else if (m_sessionMgr) {
            m_sessionMgr.reset(); // device gone: activate again next time
            m_sessionDevice.clear();
        }
        if (inUse != m_inUse.exchange(inUse) && onStateChanged) onStateChanged();
    }

    // ---- audio thread: owns the streams. Each one is opened, kept, and recovered on its own
    // (streampolicy::Slot): a missing device never causes retries, failures back off up to a minute.
    struct Config {
        std::string input, output, monitor, inputName, outputName, monitorName;
        bool inputMissing = false, haveAnyMic = false;
        bool operator==(const Config &o) const {
            return input == o.input && output == o.output && monitor == o.monitor && inputName == o.inputName
                && outputName == o.outputName && monitorName == o.monitorName && inputMissing == o.inputMissing
                && haveAnyMic == o.haveAnyMic;
        }
    };

    struct Capture {
        Com<IAudioClient> client;
        Com<IAudioCaptureClient> capture;
        int channels = 2;
        void close() {
            if (client) client->Stop();
            capture.reset();
            client.reset();
        }
    };

    HRESULT openCapture(IMMDeviceEnumerator *en, Capture &c, const std::string &id, HANDLE event) {
        c.close();
        Com<IMMDevice> dev;
        HRESULT h = en->GetDevice(wide(id).c_str(), dev.put());
        if (SUCCEEDED(h)) h = dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void **>(c.client.put()));
        if (SUCCEEDED(h)) {
            WAVEFORMATEX *mix = nullptr;
            if (SUCCEEDED(c.client->GetMixFormat(&mix)) && mix) {
                c.channels = std::clamp<int>(mix->nChannels, 1, 2);
                CoTaskMemFree(mix);
            }
            WAVEFORMATEXTENSIBLE f = floatFormat(c.channels);
            h = c.client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK | kConvert, kCaptureBuffer, 0, &f.Format, nullptr);
        }
        if (SUCCEEDED(h)) h = c.client->SetEventHandle(event);
        if (SUCCEEDED(h)) h = c.client->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void **>(c.capture.put()));
        if (SUCCEEDED(h)) {
            REFERENCE_TIME lat = 0;
            c.client->GetStreamLatency(&lat);
            m_core.stats.inputLatencyMs.store(float(lat + kCaptureBuffer) / 10000.0f);
            h = c.client->Start();
        }
        if (FAILED(h)) c.close();
        return h;
    }

    static std::string describe(HRESULT h) {
        switch (h) {
        case E_ACCESSDENIED: return "Windows is blocking microphone access: allow it in Settings > Privacy & security > Microphone "
                                    "(\"Let desktop apps access your microphone\")";
        case AUDCLNT_E_DEVICE_INVALIDATED: return "the device was disconnected";
        case AUDCLNT_E_DEVICE_IN_USE: return "another app is using the device exclusively";
        case AUDCLNT_E_SERVICE_NOT_RUNNING: return "the Windows audio service isn't running";
        case AUDCLNT_E_UNSUPPORTED_FORMAT: return "the device doesn't accept the audio format";
        default: return "error " + hr(h);
        }
    }

    void audioLoop() {
        ComInit com;
        DWORD taskIndex = 0;
        HANDLE mmcss = AvSetMmThreadCharacteristicsW(L"Pro Audio", &taskIndex);
        Com<IMMDeviceEnumerator> en;
        CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), reinterpret_cast<void **>(en.put()));
        HANDLE captureEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        Capture cap;
        RenderStream out, monitor;
        streampolicy::Slot capSlot, outSlot, monSlot;
        std::string capError, outError;
        int64_t capOpenedAt = 0, outOpenedAt = 0, monOpenedAt = 0;
        uint64_t gen = ~0ull;
        Config cfg;
        std::vector<float> silence;

        auto status = [&] {
            std::string e;
            if (!en) e = "Windows audio isn't available";
            else if (cfg.input.empty())
                e = cfg.inputMissing ? "the chosen microphone isn't connected" : cfg.haveAnyMic ? "no microphone chosen" : "no microphone found";
            else if (!capSlot.isOpen() && !capError.empty()) e = "couldn't use the microphone: " + capError;
            if (e.empty()) {
                if (cfg.output.empty()) e = "no virtual audio cable found: install one (e.g. VB-CABLE) so apps can hear MicForge";
                else if (!outSlot.isOpen() && !outError.empty()) e = "couldn't play into " + cfg.outputName + ": " + outError;
            }
            setError(e);
        };
        auto retryNote = [](const streampolicy::Slot &s, int64_t now) {
            return "; next try in " + std::to_string(std::max<int64_t>(0, s.retryAt() - now) / 1000) + " s";
        };
        // A stream failed while running: close only that one.
        auto streamFailed = [&](const char *what, streampolicy::Slot &slot, HRESULT h, std::string *err) {
            const int64_t now = nowMs();
            slot.failed(now);
            if (err) *err = describe(h);
            log(std::string(what) + " stopped: " + describe(h) + retryNote(slot, now));
            if (h == AUDCLNT_E_DEVICE_INVALIDATED || h == AUDCLNT_E_SERVICE_NOT_RUNNING) {
                m_devicesDirty = true;
                SetEvent(m_wakeControl);
            }
        };

        while (!m_quit) {
            const int64_t now = nowMs();
            // Nothing to do until the control thread has scanned the devices once (else "no microphone").
            if (const uint64_t g = m_configGen.load(); g != 0 && g != gen) {
                gen = g;
                { std::lock_guard lk(m_mutex); cfg = m_config; }
                if (capSlot.wanted() != cfg.input) capError.clear(); // a different device: old errors don't apply
                if (outSlot.wanted() != cfg.output) outError.clear();
                capSlot.want(cfg.input);
                outSlot.want(cfg.output);
                monSlot.want(cfg.monitor);
                if (!capSlot.shouldOpen(nowMs()) && !outSlot.shouldOpen(nowMs())) status(); // else after opening
            }
            // Close what is no longer wanted.
            if (capSlot.shouldClose()) { cap.close(); capSlot.closed(); m_lastPacketMs = 0; log("closed the microphone"); }
            if (outSlot.shouldClose()) { out.close(); outSlot.closed(); log("closed the output"); }
            if (monSlot.shouldClose()) { monitor.close(); monSlot.closed(); }
            // Open what is wanted and due (never for a missing device; failures back off).
            if (en && capSlot.shouldOpen(now)) {
                capSlot.attempt(now);
                const HRESULT h = openCapture(en.p, cap, cfg.input, captureEvent);
                if (SUCCEEDED(h)) {
                    m_core.resetChain(); // only this thread runs the chain, so this is safe here
                    capSlot.opened(now);
                    capOpenedAt = now;
                    capError.clear();
                    log("microphone \"" + cfg.inputName + "\" open (" + std::to_string(cap.channels) + " ch, 48 kHz)");
                } else {
                    capSlot.failed(now);
                    capError = describe(h);
                    log("couldn't open the microphone \"" + cfg.inputName + "\": " + capError + retryNote(capSlot, now));
                }
                status();
            }
            if (en && outSlot.shouldOpen(now)) {
                outSlot.attempt(now);
                const HRESULT h = out.open(en.p, cfg.output);
                if (SUCCEEDED(h)) {
                    m_core.resetOutputs();
                    outSlot.opened(now);
                    outOpenedAt = now;
                    outError.clear();
                    m_core.stats.outputLatencyMs.store(float(kRenderTarget) * 1000.0f / AudioCore::kRate);
                    log("playing into \"" + cfg.outputName + "\"");
                } else {
                    out.close();
                    outSlot.failed(now);
                    outError = describe(h);
                    log("couldn't open the output \"" + cfg.outputName + "\": " + outError + retryNote(outSlot, now));
                }
                status();
            }
            if (en && monSlot.shouldOpen(now)) {
                monSlot.attempt(now);
                if (SUCCEEDED(monitor.open(en.p, cfg.monitor))) { m_core.resetMonitor(); monSlot.opened(now); monOpenedAt = now; }
                else { monitor.close(); monSlot.failed(now); log("couldn't open \"" + cfg.monitorName + "\" for Listen" + retryNote(monSlot, now)); }
            }
            // Running for a minute without trouble: forget earlier failures.
            if (capSlot.isOpen() && capSlot.failures() && now - capOpenedAt > 60000) capSlot.healthy();
            if (outSlot.isOpen() && outSlot.failures() && now - outOpenedAt > 60000) outSlot.healthy();
            if (monSlot.isOpen() && monSlot.failures() && now - monOpenedAt > 60000) monSlot.healthy();
            m_core.stats.graphRate.store(AudioCore::kRate);

            HANDLE waits[2] = {captureEvent, m_wakeAudio};
            const DWORD r = WaitForMultipleObjects(2, waits, FALSE, cap.capture ? 50 : 10);
            if (m_quit) break;

            if (cap.capture && r == WAIT_OBJECT_0) {
                HRESULT h = S_OK;
                UINT32 packet = 0;
                while (SUCCEEDED(h = cap.capture->GetNextPacketSize(&packet)) && packet > 0) {
                    BYTE *data = nullptr;
                    UINT32 frames = 0;
                    DWORD flags = 0;
                    if (FAILED(h = cap.capture->GetBuffer(&data, &frames, &flags, nullptr, nullptr))) break;
                    if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
                        if (silence.size() < size_t(frames) * size_t(cap.channels)) silence.assign(size_t(frames) * size_t(cap.channels), 0.0f);
                        m_core.processInput(silence.data(), cap.channels, frames);
                    } else {
                        m_core.processInput(reinterpret_cast<const float *>(data), cap.channels, frames);
                    }
                    cap.capture->ReleaseBuffer(frames);
                    m_lastPacketMs = nowMs();
                }
                if (FAILED(h)) { cap.close(); m_lastPacketMs = 0; streamFailed("microphone", capSlot, h, &capError); status(); }
            }
            // The outputs are topped up whether or not a microphone runs (silence when nothing arrives).
            if (out.client) {
                const HRESULT h = out.feed([&](float *o, uint32_t n) { m_core.readVirtualMic(o, n); });
                if (FAILED(h)) { out.close(); streamFailed("output", outSlot, h, &outError); status(); }
            }
            if (monitor.client) {
                const HRESULT h = monitor.feed([&](float *o, uint32_t n) { m_core.readMonitor(o, n); });
                if (FAILED(h)) { monitor.close(); streamFailed("Listen", monSlot, h, nullptr); }
            }
        }
        cap.close();
        out.close();
        monitor.close();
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
    // control thread only
    Com<IAudioSessionManager2> m_sessionMgr;
    std::string m_sessionDevice;

    mutable std::mutex m_mutex; // everything below
    std::condition_variable m_cv;
    bool m_scanned = false, m_outputsDirty = false;
    std::string m_error, m_warning, m_wantInput, m_wantOutput, m_defaultInput, m_systemDefaultInput;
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
