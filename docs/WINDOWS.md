# MicForge on Windows (Phase 8, started 2026-12-05)

Status: **first test build**. Built by GitHub Actions (`.github/workflows/windows.yml`, MSVC x64, Qt 6.8);
being tested by the user on Windows 11. Nothing here is verified on real hardware until that report.

## Decisions (approved 2026-12-05)
- **Virtual microphone: Path A, a virtual audio cable** the user installs (e.g. VB-CABLE). MicForge plays the
  processed voice into the cable's playback end; apps record from its other end. MicForge never bundles or
  installs a driver. A MicForge driver (Path B, `docs/WINDOWS_RESEARCH.md`) is not started.
- **Build: GitHub Actions** on `windows-latest` (no MSVC on the Linux dev machine). Each push to `main` or
  `windows-port` produces `MicForge-<version>-windows-x64.zip`; `v*` tags attach it to the release.
- **Settings in an INI file** (`%APPDATA%\MicForge\MicForge.ini`, `QSettings::setDefaultFormat`), not the
  registry, so backups, safe mode and damaged-settings recovery work as on Linux.

## What the Windows build has
| Area | Implementation |
|---|---|
| Audio | `src/audio/wasapibackend.cpp`: WASAPI shared mode, event-driven capture at 48 kHz float (Windows converts), MMCSS "Pro Audio" thread; output and monitor streams topped up from AudioCore's rings (~30 ms queued). Device list, hot-plug and default-mic changes via `IMMNotificationClient`; streams rebuilt on device loss or audio-service restart. |
| Output choice | `IAudioBackend::hasOutputChoice/outputDevices/setOutputDevice/virtualMicName`. Automatic = first playback device that looks like a virtual cable (name/driver contains cable, virtual, VB-Audio, VoiceMeeter). The cable's recording end (same driver name) is the "virtual mic" shown to the user, is hidden from the microphone list and is never used as the default mic (feedback). "In use" = an active audio session on it from another process. |
| Monitor (Listen) | Windows default playback device, never the cable. |
| Noise Removal | `rnnoise.dll` built in CI from xiph/rnnoise v0.2 with the model v0.2 pins (`model_version` = 0b50c45, SHA-512 checked; the newer model vcpkg uses removed only ~2 dB of steady noise and failed the DSP tests), SSE2 path, via `packaging/windows/rnnoise/CMakeLists.txt`. Its delay is measured at start-up as on Linux. |
| Autostart | `src/platform/autostart_win.cpp`: `HKCU\Software\Microsoft\Windows\CurrentVersion\Run` (test instance: its own key). |
| VST3 | `%LOCALAPPDATA%\Programs\Common\VST3`, `%CommonProgramFiles%\VST3`, `VST3_PATH` (`;`-separated). In-process only. |
| Packaging | zip: `micforge.exe` + `windeployqt` output + `rnnoise.dll` + licences + `README.txt` (`packaging/windows/README-windows.txt`). Icon and version info: `packaging/windows/micforge.rc`. |

## Not yet on Windows
- System-wide shortcuts (`globalshortcuts_none.cpp`; planned: `RegisterHotKey` + a key recorder, since Windows
  has no shortcut dialog).
- Plugins in a separate process and plugin windows (the bridge uses POSIX shared memory/futexes; planned:
  file mapping + events; editors need `HWND` embedding instead of X11).
- LV2, installer (Inno Setup/WiX), code signing (SmartScreen will warn), ARM64.
- Tests run in CI: dsp, audiocore, privacy, calibprofiles, presetfile, undostack, plus a start-up smoke test
  that renders the Overview page. Controller, startup-lifecycle and reconnect tests are Linux-only so far.

## Acceptance still to check on real Windows 11
Opens; finds the microphone; processed voice reaches Discord/OBS through the cable; Listen works; unplugging and
re-plugging the mic recovers; autostart; settings persist; CPU and latency measured (Diagnostics).

## Local Windows 11 test VM (2026-12-06)
`win11-micforge` (libvirt `qemu:///system`, 8 GB, 6 threads, 80 GB qcow2, swtpm TPM 2.0, OVMF Secure Boot,
ich9 sound via SPICE, e1000e NAT). Windows 11 Pro build 26300, local account `stuart-windows`, OpenSSH
server with key `~/.ssh/micforge_vm` (known hosts `~/.ssh/micforge_vm_known_hosts`), SPICE guest tools
(clipboard), Sysinternals Autologon. VB-CABLE 4.5 installed silently (`VBCABLE_Setup_x64.exe -i -h`).
Restore point: volume `win11-micforge-clean-install.qcow2` (clean Windows, before VB-CABLE): shut the VM
down and `vol-clone` it back over `win11-micforge.qcow2`. Host firewall: `ufw allow in on virbr0` and route
rules (else no DHCP).
- Programs started over SSH run in a hidden session: launch GUI apps on the desktop with a scheduled task
  (`schtasks /create ... /it /rl highest`, then `schtasks /run`).
- Audio checks: ffmpeg (`C:\MicForgeTest\bin`) records `dshow` devices; `volumedetect` gives levels.
- `Disable-PnpDevice` fails on this build for audio devices; restart `Audiosrv` to simulate losing every
  device at once.

Findings: the zip lacked the Microsoft C++ runtime (0xC0000135 on a fresh Windows; fixed). Audio service
restart: no reopen attempts while devices were gone, each stream reopened once when they returned. VB-CABLE
4.5 adds two playback ends ("CABLE Input" and "CABLE In 16 Ch"); MicForge picks "CABLE Input".

In-app update, tested 2026-12-06 in the VM: a local test release (`MICFORGE_UPDATE_URL` + `MICFORGE_UPDATE_CURRENT`
+ `MICFORGE_UPDATE_ALLOW_HTTP`, a Python http server on 192.168.122.1) offered the branch build; download
verified (SHA-256), backup made, new version copied, restarted after 3 s, backup removed after 8 s, settings kept.

