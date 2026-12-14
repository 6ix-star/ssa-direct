// Copyright (c) 2026 Timur Maisuradze, SIA SixStarAudio
// SPDX-License-Identifier: MIT
// Lists what SSA Direct finds, opens a card and streams for a few seconds, then reports
// the buffer, the latency it reports and the dropouts it counted.
//
//   ssa-direct-check                 list the cards
//   ssa-direct-check 1 128           stream silence on card 1 at a 128-sample buffer
//   ssa-direct-check 1 128 --tone    the same with a quiet 440 Hz tone (-30 dBFS)
#include <ssa_direct/ssa_direct.h>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstdio>

namespace {

class Tone final : public juce::AudioIODeviceCallback {
public:
    explicit Tone(bool audible) : audible_(audible) {}

    void audioDeviceAboutToStart(juce::AudioIODevice* d) override { rate_ = d->getCurrentSampleRate(); }
    void audioDeviceStopped() override {}

    void audioDeviceIOCallbackWithContext(const float* const*, int, float* const* out, int channels, int n,
                                          const juce::AudioIODeviceCallbackContext&) override {
        for (int i = 0; i < n; ++i) {
            const float v = audible_ ? 0.0316f * (float)std::sin(phase_) : 0.f;
            phase_ = std::fmod(phase_ + 2 * juce::MathConstants<double>::pi * 440.0 / rate_, 2 * juce::MathConstants<double>::pi);
            for (int c = 0; c < channels; ++c)
                if (out[c]) out[c][i] = v;
        }
        ++blocks;
    }

    std::atomic<long long> blocks { 0 };

private:
    bool audible_;
    double rate_ = 48000, phase_ = 0;
};

} // namespace

int main(int argc, char** argv) {
    juce::ScopedJuceInitialiser_GUI juce;
    auto type = ssa::createDirectAudioType();
    if (!type) { std::puts("SSA Direct is Windows only."); return 1; }

    const auto names = type->getDeviceNames(false);
    if (argc < 2) {
        std::puts("SSA Direct sees:");
        for (int i = 0; i < names.size(); ++i) std::printf("  %d  %s\n", i + 1, names[i].toRawUTF8());
        std::puts("\nusage: ssa-direct-check <card number> [buffer] [--tone]");
        return 0;
    }

    const int index = std::atoi(argv[1]) - 1;
    const int buffer = argc > 2 ? std::atoi(argv[2]) : 128;
    const bool tone = argc > 3 && juce::String(argv[3]) == "--tone";
    if (index < 0 || index >= names.size()) { std::puts("No such card."); return 1; }

    std::unique_ptr<juce::AudioIODevice> device(type->createDevice(names[index], names[index]));
    juce::BigInteger outs;
    outs.setRange(0, 2, true);
    const auto error = device->open({}, outs, 0, buffer);
    if (error.isNotEmpty()) { std::printf("Could not open: %s\n", error.toRawUTF8()); return 1; }

    const double rate = device->getCurrentSampleRate();
    Tone callback(tone);
    device->start(&callback);
    juce::Thread::sleep(5000);
    device->stop();

    const int outLatency = device->getOutputLatencyInSamples();
    std::printf("%s\n  %.0f Hz, %d-bit, buffer %d (%.2f ms)\n  output latency %d samples (%.2f ms)\n"
                "  %lld blocks in 5 s, %d dropouts\n",
                names[index].toRawUTF8(), rate, device->getCurrentBitDepth(), device->getCurrentBufferSizeSamples(),
                1000.0 * device->getCurrentBufferSizeSamples() / rate, outLatency, 1000.0 * outLatency / rate,
                callback.blocks.load(), device->getXRunCount());
    device->close();
    return 0;
}
