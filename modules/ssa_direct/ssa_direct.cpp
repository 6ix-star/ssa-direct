// Copyright (c) 2026 Timur Maisuradze, SIA SixStarAudio
// SPDX-License-Identifier: MIT
#include "ssa_direct.h"

#if JUCE_WINDOWS

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <vector>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <initguid.h>
#include <setupapi.h>
#include <shellapi.h>
#include <avrt.h>
#include <mmsystem.h>
#include <ks.h>
#include <ksmedia.h>

namespace ssa {

namespace {

using juce::BigInteger;
using juce::String;
using juce::StringArray;

// Measured on a Universal Audio Volt 176 at 48 kHz: less than ~1.3 ms of queued output starves the driver.
constexpr double kQueueSeconds = 0.00133;
// The share of a block the audio callback gets. ASIO gives it all; three quarters matches ASIO from 128 samples up.
constexpr int kBudgetQuarters = 3;
// Converters and the Kernel Streaming path itself, split evenly between input and output (7.58 ms round trip).
constexpr double kFixedSeconds = 0.00379;

struct Port { String path; ULONG pin = 0; int channels = 0; };
struct Card { String name, panel, driver; Port out, in; int rate = 0; juce::Array<int> rates; };

// The buffer size a Thesycon-based driver keeps for its own control panel; 0 if it keeps none.
int panelBuffer(const String& driver, int rate) {
    if (driver.isEmpty()) return 0;
    const String key = "SYSTEM\\CurrentControlSet\\Services\\" + driver + "\\ParametersDriver\\Settings\\AsioInstance0";
    DWORD value = 0, size = sizeof value;
    if (RegGetValueW(HKEY_LOCAL_MACHINE, key.toWideCharPointer(), L"PrefAsioBufferSizeMultiplyMode_48k",
                     RRF_RT_REG_DWORD, nullptr, &value, &size)) return 0;
    const int n = (int)value * (rate >= 176400 ? 4 : rate >= 88200 ? 2 : 1);
    return n >= 16 && n <= 4096 && n % 8 == 0 ? n : 0;
}

bool ioctl(HANDLE h, DWORD code, void* in, DWORD inSize, void* out, DWORD outSize, DWORD* got = nullptr) {
    OVERLAPPED ov{};
    ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    DWORD n = 0;
    BOOL ok = DeviceIoControl(h, code, in, inSize, out, outSize, &n, &ov);
    if (!ok && GetLastError() == ERROR_IO_PENDING) ok = GetOverlappedResult(h, &ov, &n, TRUE);
    CloseHandle(ov.hEvent);
    if (got) *got = n;
    return ok != 0;
}

bool pinProperty(HANDLE filter, ULONG pin, ULONG id, void* out, DWORD size, DWORD* got = nullptr) {
    KSP_PIN p{};
    p.Property.Set = KSPROPSETID_Pin;
    p.Property.Id = id;
    p.Property.Flags = KSPROPERTY_TYPE_GET;
    p.PinId = pin;
    return ioctl(filter, IOCTL_KS_PROPERTY, &p, sizeof p, out, size, got);
}

// WaveRT pins run a looped buffer and offer no packet streaming, so they do not qualify.
bool streamsPackets(HANDLE filter, ULONG pin) {
    std::vector<BYTE> buf(1024);
    DWORD got = 0;
    if (!pinProperty(filter, pin, KSPROPERTY_PIN_INTERFACES, buf.data(), (DWORD)buf.size(), &got)) return false;
    auto* m = (KSMULTIPLE_ITEM*)buf.data();
    auto* items = (KSIDENTIFIER*)(m + 1);
    for (ULONG i = 0; i < m->Count; ++i)
        if (IsEqualGUID(items[i].Set, KSINTERFACESETID_Standard) && items[i].Id == KSINTERFACE_STANDARD_STREAMING) return true;
    return false;
}

bool audioRange(HANDLE filter, ULONG pin, int& channels, juce::Array<int>& rates) {
    std::vector<BYTE> buf(16384);
    if (!pinProperty(filter, pin, KSPROPERTY_PIN_DATARANGES, buf.data(), (DWORD)buf.size())) return false;
    auto* m = (KSMULTIPLE_ITEM*)buf.data();
    BYTE* it = (BYTE*)(m + 1);
    bool found = false;
    for (ULONG k = 0; k < m->Count; ++k) {
        auto* d = (KSDATARANGE*)it;
        if (d->FormatSize >= sizeof(KSDATARANGE_AUDIO) && IsEqualGUID(d->MajorFormat, KSDATAFORMAT_TYPE_AUDIO)) {
            auto* a = (KSDATARANGE_AUDIO*)d;
            channels = std::max(channels, (int)a->MaximumChannels);
            for (int r : { 44100, 48000, 88200, 96000, 176400, 192000 })
                if ((ULONG)r >= a->MinimumSampleFrequency && (ULONG)r <= a->MaximumSampleFrequency) rates.addIfNotAlreadyThere(r);
            found = true;
        }
        it += (d->FormatSize + 7) & ~7u;
    }
    return found && channels > 0 && !rates.isEmpty();
}

// A card's control panel is a program installed beside its driver's files. The registered
// ASIO libraries are the one place Windows records where those are; ASIO itself is not used.
String findPanel(const String& service) {
    if (!service.endsWithIgnoreCase("ks")) return {};
    const String exe = service.dropLastCharacters(2) + "Cpl.exe";
    HKEY root = nullptr;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SOFTWARE\\ASIO", 0, KEY_READ, &root)) return {};
    String found;
    wchar_t name[256];
    for (DWORD i = 0; found.isEmpty(); ++i) {
        DWORD size = 256;
        if (RegEnumKeyExW(root, i, name, &size, nullptr, nullptr, nullptr, nullptr)) break;
        wchar_t clsid[64] = {}, dll[MAX_PATH] = {};
        DWORD bytes = sizeof clsid;
        if (RegGetValueW(root, name, L"CLSID", RRF_RT_REG_SZ, nullptr, clsid, &bytes)) continue;
        const String key = "CLSID\\" + String(clsid) + "\\InprocServer32";
        bytes = sizeof dll;
        if (RegGetValueW(HKEY_CLASSES_ROOT, key.toWideCharPointer(), nullptr, RRF_RT_REG_SZ, nullptr, dll, &bytes)) continue;
        const auto candidate = juce::File(String(dll)).getSiblingFile(exe);
        if (candidate.existsAsFile()) found = candidate.getFullPathName();
    }
    RegCloseKey(root);
    return found;
}

std::vector<Card> scanCards() {
    std::map<DWORD, Card> byDevice;
    HDEVINFO set = SetupDiGetClassDevsW(&KSCATEGORY_AUDIO, nullptr, nullptr, DIGCF_PRESENT | DIGCF_DEVICEINTERFACE);
    if (set == INVALID_HANDLE_VALUE) return {};
    SP_DEVICE_INTERFACE_DATA di{};
    di.cbSize = sizeof di;
    for (DWORD i = 0; SetupDiEnumDeviceInterfaces(set, nullptr, &KSCATEGORY_AUDIO, i, &di); ++i) {
        DWORD need = 0;
        SetupDiGetDeviceInterfaceDetailW(set, &di, nullptr, 0, &need, nullptr);
        std::vector<BYTE> buf(need);
        auto* det = (SP_DEVICE_INTERFACE_DETAIL_DATA_W*)buf.data();
        det->cbSize = sizeof *det;
        SP_DEVINFO_DATA dd{};
        dd.cbSize = sizeof dd;
        if (!SetupDiGetDeviceInterfaceDetailW(set, &di, det, need, nullptr, &dd)) continue;
        wchar_t id[512] = {}, desc[256] = {}, service[128] = {};
        SetupDiGetDeviceInstanceIdW(set, &dd, id, 512, nullptr);
        // Virtual cables and software effects are not interfaces, and Bluetooth cannot stream this way.
        const String instance(id);
        if (instance.startsWithIgnoreCase("ROOT\\") || instance.startsWithIgnoreCase("SWD\\") || instance.startsWithIgnoreCase("BTH")) continue;
        SetupDiGetDeviceRegistryPropertyW(set, &dd, SPDRP_DEVICEDESC, nullptr, (BYTE*)desc, sizeof desc, nullptr);
        SetupDiGetDeviceRegistryPropertyW(set, &dd, SPDRP_SERVICE, nullptr, (BYTE*)service, sizeof service, nullptr);

        HANDLE f = CreateFileW(det->DevicePath, GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                               FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
        if (f == INVALID_HANDLE_VALUE) continue;
        ULONG pins = 0;
        pinProperty(f, 0, KSPROPERTY_PIN_CTYPES, &pins, sizeof pins);
        for (ULONG p = 0; p < pins; ++p) {
            KSPIN_DATAFLOW flow{};
            KSPIN_COMMUNICATION com{};
            pinProperty(f, p, KSPROPERTY_PIN_DATAFLOW, &flow, sizeof flow);
            pinProperty(f, p, KSPROPERTY_PIN_COMMUNICATION, &com, sizeof com);
            if (com != KSPIN_COMMUNICATION_SINK && com != KSPIN_COMMUNICATION_BOTH) continue;
            int channels = 0;
            juce::Array<int> rates;
            if (!audioRange(f, p, channels, rates) || !streamsPackets(f, p)) continue;
            Card& c = byDevice[dd.DevInst];
            c.name = String(desc);
            if (c.rates.isEmpty()) c.rates = rates;
            else c.rates.removeValuesNotIn(rates);
            c.rate = c.rates.contains(48000) ? 48000 : c.rates.isEmpty() ? 0 : c.rates.getLast();
            if (c.panel.isEmpty()) c.panel = findPanel(String(service));
            if (String(service).endsWithIgnoreCase("ks")) c.driver = String(service).dropLastCharacters(2);
            Port& port = flow == KSPIN_DATAFLOW_IN ? c.out : c.in;
            if (port.path.isEmpty()) port = { String(det->DevicePath), p, channels };
        }
        CloseHandle(f);
    }
    SetupDiDestroyDeviceInfoList(set);
    std::vector<Card> cards;
    for (auto& [dev, c] : byDevice)
        if (c.out.path.isNotEmpty() && c.rate > 0) cards.push_back(c);
    return cards;
}

#pragma pack(push, 1)
struct Connect { KSPIN_CONNECT c; KSDATAFORMAT d; WAVEFORMATEXTENSIBLE w; };
#pragma pack(pop)

using CreatePinFn = DWORD(WINAPI*)(HANDLE, PKSPIN_CONNECT, ACCESS_MASK, PHANDLE);

CreatePinFn createPinFn() {
    static HMODULE lib = LoadLibraryW(L"ksuser.dll");
    return lib ? (CreatePinFn)GetProcAddress(lib, "KsCreatePin") : nullptr;
}

HANDLE openPin(HANDLE filter, ULONG pin, int rate, int channels, int container, int valid, DWORD& error) {
    Connect q{};
    q.c.Interface.Set = KSINTERFACESETID_Standard;
    q.c.Interface.Id = KSINTERFACE_STANDARD_STREAMING;
    q.c.Medium.Set = KSMEDIUMSETID_Standard;
    q.c.Medium.Id = KSMEDIUM_TYPE_ANYINSTANCE;
    q.c.PinId = pin;
    q.c.Priority.PriorityClass = KSPRIORITY_NORMAL;
    q.c.Priority.PrioritySubClass = 1;
    q.d.FormatSize = sizeof(KSDATAFORMAT) + sizeof(WAVEFORMATEXTENSIBLE);
    q.d.MajorFormat = KSDATAFORMAT_TYPE_AUDIO;
    q.d.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    q.d.Specifier = KSDATAFORMAT_SPECIFIER_WAVEFORMATEX;
    q.d.SampleSize = (ULONG)(channels * container / 8);
    auto& f = q.w;
    f.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    f.Format.nChannels = (WORD)channels;
    f.Format.nSamplesPerSec = (DWORD)rate;
    f.Format.wBitsPerSample = (WORD)container;
    f.Format.nBlockAlign = (WORD)(channels * container / 8);
    f.Format.nAvgBytesPerSec = (DWORD)rate * f.Format.nBlockAlign;
    f.Format.cbSize = 22;
    f.Samples.wValidBitsPerSample = (WORD)valid;
    f.dwChannelMask = channels == 2 ? 3u : 0u;
    f.SubFormat = KSDATAFORMAT_SUBTYPE_PCM;
    HANDLE h = nullptr;
    auto create = createPinFn();
    error = create ? create(filter, &q.c, GENERIC_READ | GENERIC_WRITE, &h) : ERROR_PROC_NOT_FOUND;
    return error ? nullptr : h;
}

bool setState(HANDLE pin, KSSTATE s) {
    KSPROPERTY p{};
    p.Set = KSPROPSETID_Connection;
    p.Id = KSPROPERTY_CONNECTION_STATE;
    p.Flags = KSPROPERTY_TYPE_SET;
    return ioctl(pin, IOCTL_KS_PROPERTY, &p, sizeof p, &s, sizeof s);
}

struct Packet {
    OVERLAPPED ov{};
    KSSTREAM_HEADER h{};
    std::vector<BYTE> data;
    bool busy = false;
};

void submit(HANDLE pin, Packet& p, bool write, DWORD bytes) {
    std::memset(&p.h, 0, sizeof p.h);
    p.h.Size = sizeof p.h;
    p.h.Data = p.data.data();
    p.h.FrameExtent = bytes;
    p.h.DataUsed = write ? bytes : 0;
    p.h.PresentationTime.Numerator = 1;
    p.h.PresentationTime.Denominator = 1;
    HANDLE ev = p.ov.hEvent;
    std::memset(&p.ov, 0, sizeof p.ov);
    p.ov.hEvent = ev;
    ResetEvent(ev);
    p.busy = true;
    DWORD n = 0;
    DeviceIoControl(pin, write ? IOCTL_KS_WRITE_STREAM : IOCTL_KS_READ_STREAM, nullptr, 0, &p.h, sizeof p.h, &n, &p.ov);
}

inline float readSample(const BYTE* p, int bytes) {
    if (bytes == 4) { int v; std::memcpy(&v, p, 4); return (float)(v / 2147483648.0); }
    if (bytes == 2) { short v; std::memcpy(&v, p, 2); return v / 32768.0f; }
    const int v = (int)(((unsigned)p[0] << 8) | ((unsigned)p[1] << 16) | ((unsigned)p[2] << 24));
    return (float)(v / 2147483648.0);
}

inline void writeSample(BYTE* p, int bytes, float x) {
    const int v = (int)(std::clamp((double)x, -1.0, 1.0) * 2147483392.0);
    if (bytes == 4) std::memcpy(p, &v, 4);
    else if (bytes == 2) { const short s = (short)(v >> 16); std::memcpy(p, &s, 2); }
    else { p[0] = (BYTE)(v >> 8); p[1] = (BYTE)(v >> 16); p[2] = (BYTE)(v >> 24); }
}

class DirectDevice final : public juce::AudioIODevice, private juce::Thread {
public:
    DirectDevice(const Card& card, const String& typeName)
        : juce::AudioIODevice(card.name, typeName), juce::Thread("SSA Direct"), card_(card) {}

    ~DirectDevice() override { close(); }

    StringArray getOutputChannelNames() override { return names(card_.out.channels, "Output"); }
    StringArray getInputChannelNames() override { return names(card_.in.channels, "Input"); }

    juce::Array<double> getAvailableSampleRates() override {
        juce::Array<double> rates;
        for (int r : card_.rates) rates.add(r);
        return rates;
    }

    juce::Array<int> getAvailableBufferSizes() override {
        juce::Array<int> sizes { 32, 64, 128, 256, 512, 1024, 2048 };
        if (const int panel = panelBuffer(card_.driver, card_.rate)) sizes.addIfNotAlreadyThere(panel);
        sizes.sort();
        return sizes;
    }

    int getDefaultBufferSize() override {
        const int panel = panelBuffer(card_.driver, card_.rate);
        return panel ? panel : 128;
    }

    // A buffer counts only when it moves in the panel, so one chosen in the app stays.
    PanelChange panelChange() {
        PanelChange change;
        const auto lost = lostAt_.load();
        change.streamLost = lost && juce::Time::currentTimeMillis() - lost > 300;
        const int now = panelBuffer(card_.driver, card_.rate);
        if (now && now != panelSeen_) {
            panelSeen_ = now;
            if (now != block_) change.bufferSize = now;
        }
        return change;
    }

    String open(const BigInteger& ins, const BigInteger& outs, double rate, int buffer) override {
        close();
        // A rate change renames the card's filters, so the paths are looked up again.
        for (auto& c : scanCards())
            if (c.name == card_.name) card_ = c;
        if (card_.rates.contains((int)rate)) card_.rate = (int)rate;
        block_ = std::max(16, buffer);
        activeIn_ = ins;
        activeIn_.setRange(card_.in.channels, std::max(0, activeIn_.getHighestBit() + 1 - card_.in.channels), false);
        activeOut_ = outs;
        activeOut_.setRange(card_.out.channels, std::max(0, activeOut_.getHighestBit() + 1 - card_.out.channels), false);

        filterOut_ = openFilter(card_.out.path);
        const bool wantIn = card_.in.path.isNotEmpty() && activeIn_.countNumberOfSetBits() > 0;
        filterIn_ = wantIn ? openFilter(card_.in.path) : INVALID_HANDLE_VALUE;
        if (filterOut_ == INVALID_HANDLE_VALUE || (wantIn && filterIn_ == INVALID_HANDLE_VALUE)) {
            close();
            return error_ = "The interface could not be opened.";
        }
        const int formats[][2] = { { 24, 24 }, { 32, 24 }, { 32, 32 }, { 16, 16 } };
        DWORD code = 0;
        for (auto& f : formats) {
            pinOut_ = openPin(filterOut_, card_.out.pin, card_.rate, card_.out.channels, f[0], f[1], code);
            if (!pinOut_) continue;
            if (wantIn) {
                pinIn_ = openPin(filterIn_, card_.in.pin, card_.rate, card_.in.channels, f[0], f[1], code);
                if (!pinIn_) { CloseHandle(pinOut_); pinOut_ = nullptr; continue; }
            }
            bytes_ = f[0] / 8;
            depth_ = f[1];
            break;
        }
        if (!pinOut_) {
            close();
            return error_ = code == ERROR_BUSY || code == ERROR_SHARING_VIOLATION || code == ERROR_NO_SYSTEM_RESOURCES
                ? "Another program is using this interface. Close it, or stop its sound, and try again."
                : "This interface does not accept a direct stream (code " + String((int)code) + ").";
        }
        for (HANDLE h : { pinIn_, pinOut_ })
            if (h) { setState(h, KSSTATE_ACQUIRE); setState(h, KSSTATE_PAUSE); }

        // Small packets for small blocks: the queue, not the packet, sets the latency.
        packet_ = std::max(16, block_ / 8);
        while (block_ % packet_) --packet_;
        panelSeen_ = panelBuffer(card_.driver, card_.rate);
        lostAt_ = 0;
        const int need = std::max({ (int)std::ceil(kQueueSeconds * card_.rate), block_ * kBudgetQuarters / 4, learned()[card_.name] });
        queue_ = (need + packet_ - 1) / packet_ * packet_;
        open_ = true;
        error_.clear();
        return {};
    }

    void close() override {
        stop();
        for (HANDLE* h : { &pinIn_, &pinOut_ })
            if (*h) {
                setState(*h, KSSTATE_STOP);
                CloseHandle(*h);
                *h = nullptr;
            }
        for (HANDLE* h : { &filterIn_, &filterOut_ })
            if (*h != INVALID_HANDLE_VALUE) {
                CloseHandle(*h);
                *h = INVALID_HANDLE_VALUE;
            }
        open_ = false;
    }

    bool isOpen() override { return open_; }

    void start(juce::AudioIODeviceCallback* cb) override {
        if (!open_ || playing_ || !cb) return;
        callback_ = cb;
        cb->audioDeviceAboutToStart(this);
        playing_ = true;
        startThread(juce::Thread::Priority::highest);
    }

    void stop() override {
        if (!playing_) return;
        stopThread(4000);
        playing_ = false;
        if (auto* cb = callback_) cb->audioDeviceStopped();
        callback_ = nullptr;
    }

    bool isPlaying() override { return playing_; }
    String getLastError() override { return error_; }
    int getCurrentBufferSizeSamples() override { return block_; }
    double getCurrentSampleRate() override { return card_.rate; }
    int getCurrentBitDepth() override { return depth_; }
    BigInteger getActiveOutputChannels() const override { return activeOut_; }
    BigInteger getActiveInputChannels() const override { return activeIn_; }
    int getOutputLatencyInSamples() override { return block_ + queue_ + (int)(kFixedSeconds * card_.rate); }
    int getInputLatencyInSamples() override { return (int)(kFixedSeconds * card_.rate); }
    int getXRunCount() const noexcept override { return xruns_.load(); }
    bool hasControlPanel() const override { return card_.panel.isNotEmpty(); }

    // The panel runs beside the app; a rate changed there ends the stream (see pollPanelChange).
    bool showControlPanel() override {
        const juce::File exe(card_.panel);
        ShellExecuteW(nullptr, L"open", exe.getFullPathName().toWideCharPointer(), nullptr,
                      exe.getParentDirectory().getFullPathName().toWideCharPointer(), SW_SHOWNORMAL);
        return false;
    }

private:
    // The queue each card turned out to need, kept for the life of the process.
    static std::map<String, int>& learned() {
        static std::map<String, int> queues;
        return queues;
    }

    static StringArray names(int n, const char* word) {
        StringArray s;
        for (int i = 0; i < n; ++i) s.add(String(word) + " " + String(i + 1));
        return s;
    }

    static HANDLE openFilter(const String& path) {
        return CreateFileW(path.toWideCharPointer(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OVERLAPPED, nullptr);
    }

    void run() override {
        DWORD task = 0;
        HANDLE mm = AvSetMmThreadCharacteristicsW(L"Pro Audio", &task);
        if (mm) AvSetMmThreadPriority(mm, AVRT_PRIORITY_CRITICAL);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
        timeBeginPeriod(1);
        stream();
        timeEndPeriod(1);
        if (mm) AvRevertMmThreadCharacteristics(mm);
    }

    // One callback per block of input. Its output joins the queue behind the packets already
    // there, so the queue swings between queue_ and queue_ + block_. After a slow block the
    // callback catches up on the input it missed and whatever overflows is dropped, so one slow
    // block costs one gap and the latency comes straight back.
    void stream() {
        const int outCh = card_.out.channels, inCh = card_.in.channels;
        const int outFrame = outCh * bytes_, inFrame = inCh * bytes_;
        const int mostQueue = queue_ + 8 * packet_;
        const int outPackets = (2 * block_ + mostQueue) / packet_ + 4;
        const int inPackets = 2 * block_ / packet_ + 4;   // input keeps arriving during a slow block
        std::vector<Packet> outs((size_t)outPackets), ins(pinIn_ ? (size_t)inPackets : 0);
        std::vector<HANDLE> events;
        for (auto& p : outs) {
            p.data.assign((size_t)packet_ * outFrame, 0);
            p.ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            events.push_back(p.ov.hEvent);
        }
        for (auto& p : ins) {
            p.data.assign((size_t)packet_ * inFrame, 0);
            p.ov.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            events.push_back(p.ov.hEvent);
        }

        const int numIn = activeIn_.countNumberOfSetBits(), numOut = activeOut_.countNumberOfSetBits();
        juce::AudioBuffer<float> inBuf(std::max(1, numIn), block_), outBuf(std::max(1, numOut), block_);
        std::vector<const float*> inPtr((size_t)std::max(1, numIn));
        std::vector<float*> outPtr((size_t)std::max(1, numOut));
        std::vector<int> inMap, outMap;
        for (int c = 0; c < inCh; ++c) if (activeIn_[c]) inMap.push_back(c);
        for (int c = 0; c < outCh; ++c) if (activeOut_[c]) outMap.push_back(c);
        for (int i = 0; i < numIn; ++i) inPtr[(size_t)i] = inBuf.getReadPointer(i);
        for (int i = 0; i < numOut; ++i) outPtr[(size_t)i] = outBuf.getWritePointer(i);

        const DWORD outBytes = (DWORD)(packet_ * outFrame), inBytes = (DWORD)(packet_ * inFrame);
        int outHead = 0, outTail = 0, queued = 0;   // head: next to complete, tail: next to send
        int inHead = 0, filled = 0, paced = 0;
        bool wasDry = false, alive = true;
        juce::uint32 slowAt = 0;
        long long steps = 0;

        auto reapOut = [&] {
            DWORD n = 0;
            while (outs[(size_t)outHead].busy && HasOverlappedIoCompleted(&outs[(size_t)outHead].ov)) {
                Packet& p = outs[(size_t)outHead];
                if (!GetOverlappedResult(pinOut_, &p.ov, &n, FALSE)) alive = false;
                p.busy = false;
                ResetEvent(p.ov.hEvent);
                outHead = (outHead + 1) % outPackets;
                queued -= packet_;
                paced += packet_;
            }
        };
        auto sendSilence = [&] {
            Packet& p = outs[(size_t)outTail];
            std::memset(p.data.data(), 0, outBytes);
            submit(pinOut_, p, true, outBytes);
            outTail = (outTail + 1) % outPackets;
            queued += packet_;
        };
        auto step = [&] {
            juce::AudioIODeviceCallbackContext ctx{};
            outBuf.clear();
            const auto began = juce::Time::getHighResolutionTicks();
            callback_->audioDeviceIOCallbackWithContext(inPtr.data(), numIn, outPtr.data(), numOut, block_, ctx);
            const double took = juce::Time::highResolutionTicksToSeconds(juce::Time::getHighResolutionTicks() - began);
            if (took * card_.rate > queue_) slowAt = juce::Time::getMillisecondCounter();
            ++steps;
            reapOut();
            // A block with nowhere to go is as much a dropout as an empty queue.
            if (queued >= queue_ + block_) { xruns_.fetch_add(1); return; }
            for (int at = 0; at < block_; at += packet_) {
                Packet& p = outs[(size_t)outTail];
                if (p.busy) { xruns_.fetch_add(1); return; }
                const int n = std::min(packet_, block_ - at);
                std::memset(p.data.data(), 0, outBytes);
                for (int i = 0; i < numOut; ++i) {
                    const float* src = outPtr[(size_t)i] + at;
                    BYTE* dst = p.data.data() + (size_t)outMap[(size_t)i] * bytes_;
                    for (int s = 0; s < n; ++s) writeSample(dst + (size_t)s * outFrame, bytes_, src[s]);
                }
                submit(pinOut_, p, true, outBytes);
                outTail = (outTail + 1) % outPackets;
                queued += packet_;
            }
        };

        for (auto& p : ins) submit(pinIn_, p, false, inBytes);
        while (queued < block_ + queue_) sendSilence();
        if (pinIn_) setState(pinIn_, KSSTATE_RUN);
        setState(pinOut_, KSSTATE_RUN);

        int silent = 0;
        while (alive && !threadShouldExit()) {
            const DWORD w = WaitForMultipleObjects((DWORD)events.size(), events.data(), FALSE, 200);
            if (w == WAIT_FAILED) break;
            // A card changing its rate may simply stop answering instead of failing the packets.
            if (w == WAIT_TIMEOUT) { if (++silent >= 3) alive = false; continue; }
            silent = 0;
            DWORD n = 0;
            reapOut();
            while (!ins.empty() && ins[(size_t)inHead].busy && HasOverlappedIoCompleted(&ins[(size_t)inHead].ov)) {
                Packet& p = ins[(size_t)inHead];
                if (!GetOverlappedResult(pinIn_, &p.ov, &n, FALSE)) { alive = false; p.busy = false; break; }
                const int frames = (int)(p.h.DataUsed / (DWORD)inFrame);
                for (int f = 0; f < frames; ++f) {
                    const BYTE* src = p.data.data() + (size_t)f * inFrame;
                    for (int i = 0; i < numIn; ++i)
                        inBuf.setSample(i, filled, readSample(src + (size_t)inMap[(size_t)i] * bytes_, bytes_));
                    if (++filled == block_) { step(); filled = 0; }
                }
                submit(pinIn_, p, false, inBytes);
                inHead = (inHead + 1) % inPackets;
            }
            // Without input, completed output packets pace the callback.
            if (ins.empty())
                while (paced >= block_) { paced -= block_; step(); }
            if (queued <= 0 && !wasDry) {
                xruns_.fetch_add(1);
                // The callback has been on time, so this card wants more queued: one packet more, up to eight.
                if (juce::Time::getMillisecondCounter() - slowAt > 500 && steps > 0 && queue_ < mostQueue) {
                    queue_ += packet_;
                    learned()[card_.name] = queue_;
                }
            }
            wasDry = queued <= 0;
            if (wasDry && ins.empty())
                while (queued < queue_ + block_ && !outs[(size_t)outTail].busy) sendSilence();
        }

        if (pinIn_) setState(pinIn_, KSSTATE_PAUSE);
        setState(pinOut_, KSSTATE_PAUSE);
        CancelIoEx(pinOut_, nullptr);
        if (pinIn_) CancelIoEx(pinIn_, nullptr);
        DWORD n = 0;
        for (auto& p : outs) if (p.busy) GetOverlappedResult(pinOut_, &p.ov, &n, TRUE);
        for (auto& p : ins) if (p.busy) GetOverlappedResult(pinIn_, &p.ov, &n, TRUE);
        for (HANDLE e : events) CloseHandle(e);
        if (!threadShouldExit()) lostAt_ = juce::Time::currentTimeMillis();
    }

    Card card_;
    HANDLE filterOut_ = INVALID_HANDLE_VALUE, filterIn_ = INVALID_HANDLE_VALUE, pinOut_ = nullptr, pinIn_ = nullptr;
    BigInteger activeIn_, activeOut_;
    juce::AudioIODeviceCallback* callback_ = nullptr;
    String error_;
    int block_ = 128, packet_ = 16, bytes_ = 3, depth_ = 24;
    std::atomic<int> queue_ { 64 };
    bool open_ = false, playing_ = false;
    int panelSeen_ = 0;
    std::atomic<juce::int64> lostAt_ { 0 };
    std::atomic<int> xruns_ { 0 };
};

// WASAPI exclusive under the card's name and this type's name, for cards without packet streaming.
class FallbackDevice final : public juce::AudioIODevice {
public:
    FallbackDevice(const String& name, const String& typeName, juce::AudioIODevice* inner)
        : juce::AudioIODevice(name, typeName), inner_(inner) {}

    StringArray getOutputChannelNames() override { return inner_->getOutputChannelNames(); }
    StringArray getInputChannelNames() override { return inner_->getInputChannelNames(); }
    juce::Array<double> getAvailableSampleRates() override { return inner_->getAvailableSampleRates(); }
    juce::Array<int> getAvailableBufferSizes() override { return inner_->getAvailableBufferSizes(); }
    int getDefaultBufferSize() override { return inner_->getDefaultBufferSize(); }
    String open(const BigInteger& ins, const BigInteger& outs, double rate, int buffer) override { return inner_->open(ins, outs, rate, buffer); }
    void close() override { inner_->close(); }
    bool isOpen() override { return inner_->isOpen(); }
    void start(juce::AudioIODeviceCallback* cb) override { inner_->start(cb); }
    void stop() override { inner_->stop(); }
    bool isPlaying() override { return inner_->isPlaying(); }
    String getLastError() override { return inner_->getLastError(); }
    int getCurrentBufferSizeSamples() override { return inner_->getCurrentBufferSizeSamples(); }
    double getCurrentSampleRate() override { return inner_->getCurrentSampleRate(); }
    int getCurrentBitDepth() override { return inner_->getCurrentBitDepth(); }
    BigInteger getActiveOutputChannels() const override { return inner_->getActiveOutputChannels(); }
    BigInteger getActiveInputChannels() const override { return inner_->getActiveInputChannels(); }
    int getOutputLatencyInSamples() override { return inner_->getOutputLatencyInSamples(); }
    int getInputLatencyInSamples() override { return inner_->getInputLatencyInSamples(); }
    int getXRunCount() const noexcept override { return inner_->getXRunCount(); }

private:
    std::unique_ptr<juce::AudioIODevice> inner_;
};

class DirectType final : public juce::AudioIODeviceType {
public:
    explicit DirectType(const DirectOptions& o)
        : juce::AudioIODeviceType(o.typeName), options_(o) {
        if (o.exclusiveFallback)
            exclusive_.reset(juce::AudioIODeviceType::createAudioIODeviceType_WASAPI(juce::WASAPIDeviceMode::exclusive));
        // Scanned now: a type added after the manager's first scan is otherwise empty when a saved device reopens.
        scanForDevices();
    }

    void scanForDevices() override {
        cards_ = options_.kernelStreaming ? scanCards() : std::vector<Card>();
        fallbacks_.clear();
        if (!exclusive_) return;
        exclusive_->scanForDevices();
        const auto ins = exclusive_->getDeviceNames(true);
        for (auto& out : exclusive_->getDeviceNames(false)) {
            const String card = cardOf(out);
            if (skipped(card)) continue;
            bool served = false;
            for (auto& c : cards_) served = served || card.containsIgnoreCase(c.name) || c.name.containsIgnoreCase(card);
            if (served) continue;
            Fallback f { card, out, {} };
            // A built-in microphone sits next to the built-in speakers and would feed back.
            if (!builtIn(card))
                for (auto& in : ins)
                    if (cardOf(in) == card) { f.in = in; break; }
            fallbacks_.push_back(f);
        }
    }

    StringArray getDeviceNames(bool) const override {
        StringArray s;
        for (auto& c : cards_) s.add(c.name);
        for (auto& f : fallbacks_) s.add(f.name);
        return s;
    }

    int getDefaultDeviceIndex(bool) const override { return 0; }

    int getIndexOfDevice(juce::AudioIODevice* d, bool asInput) const override {
        return d ? getDeviceNames(asInput).indexOf(d->getName()) : -1;
    }

    bool hasSeparateInputsAndOutputs() const override { return false; }

    juce::AudioIODevice* createDevice(const String& out, const String& in) override {
        const String name = out.isNotEmpty() ? out : in;
        for (auto& c : cards_)
            if (c.name == name) return new DirectDevice(c, options_.typeName);
        for (auto& f : fallbacks_)
            if (f.name == name)
                if (auto* d = exclusive_->createDevice(f.out, f.in)) return new FallbackDevice(f.name, options_.typeName, d);
        return nullptr;
    }

private:
    struct Fallback { String name, out, in; };

    // Windows names an endpoint "Speakers (The Card)".
    static String cardOf(const String& endpoint) {
        return endpoint.containsChar('(') ? endpoint.fromFirstOccurrenceOf("(", false, false).upToLastOccurrenceOf(")", false, false) : endpoint;
    }

    static bool skipped(const String& card) {
        for (auto* word : { "Virtual", "Bluetooth", "Hands-Free", "Nahimic", "NVIDIA", "Sonar" })
            if (card.containsIgnoreCase(word)) return true;
        return false;
    }

    static bool builtIn(const String& card) {
        for (auto* word : { "Realtek", "High Definition", "Intel", "Conexant", "Cirrus", "SoundWire" })
            if (card.containsIgnoreCase(word)) return true;
        return false;
    }

    DirectOptions options_;
    std::vector<Card> cards_;
    std::vector<Fallback> fallbacks_;
    std::unique_ptr<juce::AudioIODeviceType> exclusive_;
};

} // namespace

std::unique_ptr<juce::AudioIODeviceType> createDirectAudioType(const DirectOptions& options) {
    return std::make_unique<DirectType>(options);
}

PanelChange pollPanelChange(juce::AudioIODevice* device) {
    auto* direct = dynamic_cast<DirectDevice*>(device);
    return direct ? direct->panelChange() : PanelChange{};
}

} // namespace ssa

#else

namespace ssa {
std::unique_ptr<juce::AudioIODeviceType> createDirectAudioType(const DirectOptions&) { return nullptr; }
PanelChange pollPanelChange(juce::AudioIODevice*) { return {}; }
} // namespace ssa

#endif
