// Copyright (c) 2026 Timur Maisuradze, SIA SixStarAudio
// SPDX-License-Identifier: MIT
/*
  ==============================================================================

    BEGIN_JUCE_MODULE_DECLARATION

      ID:                 ssa_direct
      vendor:             SixStarAudio
      version:            1.0.0
      name:               SSA Direct
      description:        Low-latency Windows audio through Kernel Streaming, without ASIO.
      website:            https://github.com/6ix-star/ssa-direct
      license:            MIT
      minimumCppStandard: 17

      dependencies:       juce_audio_devices
      windowsLibs:        setupapi avrt winmm

    END_JUCE_MODULE_DECLARATION

  ==============================================================================
*/
#pragma once

#include <juce_audio_devices/juce_audio_devices.h>
#include <memory>

namespace ssa {

struct DirectOptions {
    // The name the device type shows in device lists and is saved under.
    juce::String typeName = "SSA Direct";
    // Stream to the card's Kernel Streaming pins where the driver offers packet streaming.
    bool kernelStreaming = true;
    // Cards without packet streaming (most built-in audio) open in WASAPI exclusive mode instead,
    // listed under the same type so one choice works on any machine.
    bool exclusiveFallback = true;
};

// The device type to add to a juce::AudioDeviceManager. Returns nullptr on other platforms:
// Core Audio and ALSA already are the direct path there.
std::unique_ptr<juce::AudioIODeviceType> createDirectAudioType(const DirectOptions& options = {});

// Kernel Streaming has no notifications, so changes made in the card's own control panel
// have to be polled (twice a second is plenty).
struct PanelChange {
    int bufferSize = 0;       // the panel's buffer size moved to this; 0 if unchanged
    bool streamLost = false;  // the stream stopped answering, typically after a sample-rate change: reopen it
};
PanelChange pollPanelChange(juce::AudioIODevice* device);

} // namespace ssa
