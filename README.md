# SSA Direct

**Low-latency audio on Windows for JUCE apps, without ASIO.**
A JUCE `AudioIODeviceType` that streams straight to the audio interface's Kernel Streaming pins, past the Windows
audio engine. One file, MIT-licensed, no driver to install.

[![Build](https://github.com/6ix-star/ssa-direct/actions/workflows/build.yml/badge.svg)](https://github.com/6ix-star/ssa-direct/actions/workflows/build.yml)
[![License: MIT](https://img.shields.io/badge/license-MIT-7c9cff.svg)](LICENSE)

It is the "SSA Direct" driver in the [PULSTAR](https://sixstaraudio.com/pulstar) DAW, where it sits next to ASIO and
WASAPI in the audio settings.

## Why

JUCE on Windows ships WASAPI, DirectSound and ASIO. WASAPI shared mode adds 10 ms or more each way, exclusive mode
bottoms out around 3 ms per buffer and holds the card, and ASIO needs a licence agreement with Steinberg before a
closed-source app may ship it. SSA Direct is the fourth option: Windows Kernel Streaming, a public Windows API, used
directly from your process.

Round trip through a Universal Audio Volt 176 at 48 kHz, measured with a cable from output to input:

| buffer | SSA Direct | ASIO (vendor driver) | WASAPI exclusive | WASAPI shared |
|---|---|---|---|---|
| 128 | 12.25 ms | 12.12 ms | | |
| 64 | 10.25 ms | 8.79 ms | | |
| 32 | 9.6 ms | 8.40 ms | | |
| smallest it opens | | | 144 samples: 13.7 ms | ≈ 20 ms (10 ms each way) |

From 128 samples up it matches the vendor's ASIO driver; below that ASIO is 1–1.5 ms faster, because an ASIO driver
writes straight into the USB stream while Kernel Streaming adds a fixed 7.6 ms of its own path.

## Use it

Add the module and register the type with your device manager:

```cmake
juce_add_module(path/to/ssa-direct/modules/ssa_direct)
target_link_libraries(YourApp PRIVATE ssa_direct)
```

```cpp
#include <ssa_direct/ssa_direct.h>

deviceManager.addAudioDeviceType(ssa::createDirectAudioType());   // nullptr off Windows: skip it there
```

It then appears in `juce::AudioDeviceSelectorComponent` like any other driver. Options:

```cpp
ssa::DirectOptions options;
options.typeName = "Direct";          // the name in device lists
options.exclusiveFallback = false;    // list only cards that stream packets
deviceManager.addAudioDeviceType(ssa::createDirectAudioType(options));
```

Kernel Streaming sends no notifications, so changes made in the card's own control panel are polled:

```cpp
// twice a second, on the message thread
const auto change = ssa::pollPanelChange(deviceManager.getCurrentAudioDevice());
if (change.streamLost) reopenTheDevice();              // e.g. the panel changed the sample rate
if (change.bufferSize) setBufferSize(change.bufferSize);
```

## How it works

- **Finding cards.** Every audio device interface Windows lists under `KSCATEGORY_AUDIO`, keeping the pins that take a
  PCM stream with packet streaming (`KSINTERFACE_STANDARD_STREAMING`). Virtual cables, software endpoints and
  Bluetooth are skipped.
- **Streaming.** A pin opened with `KsCreatePin` in 24-bit, then 32 or 16 if the card refuses, driven with overlapped
  `IOCTL_KS_WRITE_STREAM` / `IOCTL_KS_READ_STREAM` packets on a thread registered with MMCSS as "Pro Audio".
- **One callback per block of input**, its output queued behind the packets already in flight. The queue holds at least
  1.3 ms and three quarters of a block, so the callback gets the same time budget it would under ASIO. If the queue runs
  dry while the callback is keeping up, it grows by one packet (up to eight) for that card.
- **After a slow block** the callback catches up on the input it missed and whatever overflows is dropped, so one slow
  block costs one gap and the latency comes straight back instead of drifting up.
- **Cards without packet streaming** (WaveRT, which is most built-in audio) open in WASAPI exclusive mode under the same
  driver name, so one choice works on any machine. Built-in microphones are left off there: they sit next to the
  speakers and would feed back.
- **The card's control panel** opens from `showControlPanel()` when the driver installs one beside its files.

## Limits

- Measured on a Universal Audio Volt 176 (packet streaming) and Realtek built-in audio (the exclusive fallback). Other
  cards should work, but the queue thresholds and the reported latency are calibrated on the Volt.
- The sample rate is the card's current one: Kernel Streaming offers no way to change it without the vendor's panel.
- Kernel Streaming takes the card for itself while it streams, like WASAPI exclusive.
- Windows only. On macOS Core Audio already is the direct path.

## Try it

```sh
cmake -S . -B build              # fetches JUCE 8; or -DFETCHCONTENT_SOURCE_DIR_JUCE=/path/to/JUCE
cmake --build build --config Release
build/ssa_direct_check_artefacts/Release/ssa_direct_check.exe            # list the cards
build/ssa_direct_check_artefacts/Release/ssa_direct_check.exe 1 128      # stream silence for 5 s and report
```

```
Volt 176
  48000 Hz, 24-bit, buffer 128 (2.67 ms)
  output latency 405 samples (8.44 ms)
  1843 blocks in 5 s, 0 dropouts
```

## License

MIT © 2026 Timur Maisuradze, SIA SixStarAudio, for this module ([LICENSE](LICENSE)). JUCE itself is under its own licence (AGPLv3 or commercial). SSA Direct uses no part of the ASIO
SDK and no ASIO interface; ASIO is a trademark of Steinberg Media Technologies GmbH.

Made by [SixStarAudio](https://sixstaraudio.com) — the home of the [PULSTAR](https://sixstaraudio.com/pulstar) DAW,
[free VST3 plugins](https://sixstaraudio.com/free-vst-plugins) and [free online audio tools](https://sixstaraudio.com/tools).
