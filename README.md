# RemoteJSFX (PC @gfx UI + Android External DSP)

Offload JSFX audio DSP (`@init`, `@slider`, `@block`, `@sample`) from REAPER (macOS / Windows) to an Android phone over USB (`adb forward tcp:19876 tcp:19876`), while keeping native `@gfx` UI rendering on the computer.

## Highlights
- **PC VST3 (`pc-vst3/`)**:
  - Auto-runs `adb forward tcp:19876 tcp:19876` in the background when disconnected (checks `~/Downloads/pt34/platform-tools/adb`, Homebrew, and PATH).
  - Lock-free async SPSC ring-buffer (`juce::AbstractFifo`, 3-block PDC) with zero dry-audio leak on underruns and `NaN`/peak safety limiting (`±2.0f`).
  - Native JSFX `@gfx` rendering via `ysfx` (`ysfx_gfx_*`) on the UI thread, forwarding slider changes to Android DSP.
- **Android DSP (`android/`)**:
  - Multi-client TCP server (`std::thread` per connection) supporting multiple REAPER tracks simultaneously.
  - Smoothed (~1.5s EMA) DSP CPU load and remaining headroom display.

## Latest Downloads (GitHub Releases)
- [Windows VST3 (`RemoteJSFX-Win64-VST3.zip`)](https://github.com/qj6216578-blip/dsp-/releases/download/latest/RemoteJSFX-Win64-VST3.zip)
- [macOS Universal VST3 (`RemoteJSFX-macOS-VST3.zip`)](https://github.com/qj6216578-blip/dsp-/releases/download/latest/RemoteJSFX-macOS-VST3.zip)
- [Android APK (`RemoteJSFX-Android-APK.apk`)](https://github.com/qj6216578-blip/dsp-/releases/download/latest/RemoteJSFX-Android-APK.apk)
