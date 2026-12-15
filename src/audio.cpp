// DualOut audio engine: WASAPI loopback capture, per-output delay FIFO,
// sample-rate/channel/sample-format conversion and event-driven render threads.
//
// What it would take for "DualOut" to appear as a playback device in Windows Sound output:
//  * A user-mode program cannot register an endpoint. Windows builds endpoints (AudioEndpointBuilder)
//    from the device interfaces of a KERNEL-MODE audio driver. An APO or a service is not enough.
//  * So it needs a virtual audio driver written with the WDK: a root-enumerated (no hardware) PortCls
//    WaveRT miniport with a topology miniport, or an ACX driver (Audio Class Extensions, KMDF).
//    Microsoft's SysVAD and ACX samples (github.com/microsoft/Windows-driver-samples, "audio" folder)
//    are the usual starting points. It is installed from an INF with administrator rights.
//  * Audio path: the driver exposes a render endpoint; this app loopback-captures that endpoint (or
//    reads a companion capture pin) and renders to the physical devices. With the virtual device as
//    the Windows default, no real output plays natively, so all get delay and volume control.
//  * Signing: 64-bit Windows loads only Microsoft-signed kernel drivers. Release builds go through
//    the Partner Center hardware dashboard, whose account requires an EV code-signing certificate:
//    attestation signing (client Windows 10/11 only) or HLK/WHQL certification (needed for Windows
//    Server and retail Windows Update). The driver should also be compatible with Memory Integrity
//    (HVCI). For development only: a test certificate plus "bcdedit /set testsigning on", with
//    Secure Boot turned off. Check the current Partner Center rules before relying on this.
//  * Without writing a driver, an already signed third-party virtual cable set as the Windows default
//    gives DualOut the same silent source.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <initguid.h>
#include <mmreg.h>
#include <mmdeviceapi.h>
#include <audioclient.h>
#include <audioclientactivationparams.h>
#include <endpointvolume.h>
#include <functiondiscoverykeys_devpkey.h>

#include <atomic>
#include <algorithm>
#include <cmath>
#include <cstring>
#include <cwchar>
#include <memory>
#include <mutex>
#include <thread>

#include "audio.h"

namespace {

// ---------------------------------------------------------------- helpers

template <class T>
class Com {
public:
    Com() = default;
    ~Com() { Reset(); }
    Com(const Com&) = delete;
    Com& operator=(const Com&) = delete;
    T** operator&() { Reset(); return &p_; }
    T* operator->() const { return p_; }
    T* Get() const { return p_; }
    explicit operator bool() const { return p_ != nullptr; }
    void Reset() { if (p_) { p_->Release(); p_ = nullptr; } }
private:
    T* p_ = nullptr;
};

struct TaskMemFree { void operator()(void* p) const { CoTaskMemFree(p); } };
using FormatPtr = std::unique_ptr<WAVEFORMATEX, TaskMemFree>;

const GUID kSubtypePcm   = {0x00000001, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};
const GUID kSubtypeFloat = {0x00000003, 0x0000, 0x0010, {0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}};

// A failed stream is not reopened sooner than this, so a bad endpoint can never spin.
const ULONGLONG kRetryCooldownMs = 1500;
// A second Bluetooth stream that is refused this often is not tried again until something changes.
const int kBluetoothAttempts = 2;
// A stream that survived this long counts as working again.
const ULONGLONG kStableStreamMs = 10000;
// The default device stays muted this long while streams are being reopened.
const ULONGLONG kMuteHoldMs = 5000;

// Loopback can stop delivering for ~100 ms when a sound starts, and the old endpoint loopback
// delivers nothing while idle. After this long without a packet, silence stands in for it.
const double kGapStart = 0.020;          // seconds; packets normally arrive every 10 ms
const double kGapReport = 0.050;         // shorter fills are ordinary jitter, not worth logging
// Errors other than a disconnect keep the stream, unless they persist this long.
const ULONGLONG kTroubleLimitMs = 2000;
// An endpoint that has not accepted a frame for this long is reported as stalled.
const ULONGLONG kStallMs = 1000;

#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif

// The device or the audio service went away: only a new client can bring the stream back.
bool IsDisconnect(HRESULT hr) {
    return hr == AUDCLNT_E_DEVICE_INVALIDATED || hr == AUDCLNT_E_RESOURCES_INVALIDATED ||
           hr == AUDCLNT_E_SERVICE_NOT_RUNNING;
}

// Failed calls on a running stream. Written by its audio thread, read by the engine for the log.
struct Health {
    std::atomic<unsigned> errors{0};          // runs of failures the stream was kept through
    std::atomic<const wchar_t*> tag{L""};     // the latest of them
    std::atomic<HRESULT> hr{S_OK};
    ULONGLONG since = 0;                      // audio thread only

    // False: the client has to be recreated.
    bool Survives(const wchar_t* step, HRESULT result) {
        if (IsDisconnect(result)) return false;
        const ULONGLONG now = GetTickCount64();
        if (!since) {
            since = now;
            tag = step;
            hr = result;
            ++errors;
        }
        return now - since < kTroubleLimitMs;
    }
    void Ok() { since = 0; }
};

// Why a stream failed to open or write: the WASAPI step and its HRESULT (S_OK: the tag says it all).
struct Failure {
    const wchar_t* tag = L"";
    HRESULT hr = S_OK;
    std::wstring detail;                 // the endpoint's mix format, for format/endpoint errors
};

bool Check(Failure& f, const wchar_t* tag, HRESULT hr) {
    if (SUCCEEDED(hr)) return true;
    f.tag = tag;
    f.hr = hr;
    return false;
}

enum class Sample { Float32, Int16, Int24, Int32 };

bool SampleTypeOf(const WAVEFORMATEX* f, Sample& out) {
    bool isFloat = f->wFormatTag == WAVE_FORMAT_IEEE_FLOAT;
    bool isPcm = f->wFormatTag == WAVE_FORMAT_PCM;
    if (f->wFormatTag == WAVE_FORMAT_EXTENSIBLE && f->cbSize >= 22) {
        const GUID& sub = reinterpret_cast<const WAVEFORMATEXTENSIBLE*>(f)->SubFormat;
        isFloat = sub == kSubtypeFloat;
        isPcm = sub == kSubtypePcm;
    }
    if (f->nChannels == 0 || f->nBlockAlign != f->nChannels * (f->wBitsPerSample / 8)) return false;
    if (isFloat && f->wBitsPerSample == 32) { out = Sample::Float32; return true; }
    if (isPcm && f->wBitsPerSample == 16) { out = Sample::Int16; return true; }
    if (isPcm && f->wBitsPerSample == 24) { out = Sample::Int24; return true; }
    if (isPcm && f->wBitsPerSample == 32) { out = Sample::Int32; return true; }   // incl. 24-in-32
    return false;
}

std::wstring Describe(const WAVEFORMATEX* f) {
    Sample s = Sample::Int16;
    const bool known = SampleTypeOf(f, s);
    wchar_t buf[64];
    swprintf_s(buf, L"%uch %luHz %u-bit%ls", (unsigned)f->nChannels, (unsigned long)f->nSamplesPerSec,
               (unsigned)f->wBitsPerSample, known && s == Sample::Float32 ? L" float" : L"");
    return buf;
}

// Writes clamped float samples (-1..1) in the endpoint's own sample format.
void WriteSamples(BYTE* dst, const float* src, size_t count, Sample type) {
    switch (type) {
        case Sample::Float32:
            memcpy(dst, src, count * sizeof(float));
            break;
        case Sample::Int16: {
            int16_t* out = reinterpret_cast<int16_t*>(dst);
            for (size_t i = 0; i < count; ++i) out[i] = (int16_t)std::lrintf(src[i] * 32767.f);
            break;
        }
        case Sample::Int24:
            for (size_t i = 0; i < count; ++i) {
                const int32_t v = (int32_t)std::lrintf(src[i] * 8388607.f);
                dst[3 * i] = (BYTE)(v & 0xFF);
                dst[3 * i + 1] = (BYTE)((v >> 8) & 0xFF);
                dst[3 * i + 2] = (BYTE)((v >> 16) & 0xFF);
            }
            break;
        case Sample::Int32: {
            int32_t* out = reinterpret_cast<int32_t*>(dst);
            for (size_t i = 0; i < count; ++i) out[i] = (int32_t)std::llrint((double)src[i] * 2147483647.0);
            break;
        }
    }
}

WAVEFORMATEXTENSIBLE MakeFloatFormat(DWORD rate, WORD ch) {
    WAVEFORMATEXTENSIBLE w = {};
    w.Format.wFormatTag = WAVE_FORMAT_EXTENSIBLE;
    w.Format.nChannels = ch;
    w.Format.nSamplesPerSec = rate;
    w.Format.wBitsPerSample = 32;
    w.Format.nBlockAlign = (WORD)(ch * 4);
    w.Format.nAvgBytesPerSec = rate * w.Format.nBlockAlign;
    w.Format.cbSize = 22;
    w.Samples.wValidBitsPerSample = 32;
    w.dwChannelMask = ch == 1 ? 0x4 : ch == 2 ? 0x3 : ch == 4 ? 0x33 : ch == 6 ? 0x3F : ch == 8 ? 0x63F : 0;
    w.SubFormat = kSubtypeFloat;
    return w;
}

// Audio threads get MMCSS "Pro Audio" scheduling (avrt.dll is loaded dynamically
// so the exe only needs the standard libraries).
void BoostThread() {
    typedef HANDLE(WINAPI * Fn)(LPCWSTR, LPDWORD);
    static Fn fn = [] {
        HMODULE m = LoadLibraryExW(L"avrt.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        return m ? (Fn)GetProcAddress(m, "AvSetMmThreadCharacteristicsW") : (Fn) nullptr;
    }();
    DWORD idx = 0;
    if (!fn || !fn(L"Pro Audio", &idx)) SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
}

std::wstring FriendlyName(IPropertyStore* ps) {
    PROPVARIANT v;
    PropVariantInit(&v);
    std::wstring r;
    if (SUCCEEDED(ps->GetValue(PKEY_Device_FriendlyName, &v)) && v.vt == VT_LPWSTR && v.pwszVal)
        r = v.pwszVal;
    PropVariantClear(&v);
    return r;
}

// The device enumerator is not enough: with driver offload (e.g. Intel Smart Sound) a Bluetooth
// speaker reports "INTELAUDIO". Some property still names the Bluetooth PnP device behind it.
bool IsBluetooth(IPropertyStore* ps) {
    DWORD count = 0;
    if (FAILED(ps->GetCount(&count))) return false;
    for (DWORD i = 0; i < count; ++i) {
        PROPERTYKEY key;
        if (FAILED(ps->GetAt(i, &key))) continue;
        PROPVARIANT v;
        PropVariantInit(&v);
        bool hit = false;
        if (SUCCEEDED(ps->GetValue(key, &v)) && v.vt == VT_LPWSTR && v.pwszVal)
            hit = wcsstr(v.pwszVal, L"BTHENUM") || wcsstr(v.pwszVal, L"BTHHFENUM") || wcsstr(v.pwszVal, L"BTHLE");
        PropVariantClear(&v);
        if (hit) return true;
    }
    return false;
}

bool EndpointVolume(const std::wstring& id, Com<IAudioEndpointVolume>& volume) {
    Com<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return false;
    Com<IMMDevice> dev;
    if (FAILED(en->GetDevice(id.c_str(), &dev))) return false;
    DWORD state = 0;
    if (FAILED(dev->GetState(&state)) || state != DEVICE_STATE_ACTIVE) return false;
    return SUCCEEDED(dev->Activate(__uuidof(IAudioEndpointVolume), CLSCTX_ALL, nullptr,
                                   reinterpret_cast<void**>(&volume)));
}

bool SetEndpointMute(const std::wstring& id, bool mute) {
    Com<IAudioEndpointVolume> volume;
    return EndpointVolume(id, volume) && SUCCEEDED(volume->SetMute(mute ? TRUE : FALSE, nullptr));
}

// Fold any channel layout down to interleaved stereo (standard SMPTE order).
void ToStereo(const float* in, UINT32 frames, int ch, float* out) {
    if (ch == 2) {
        memcpy(out, in, (size_t)frames * 2 * sizeof(float));
        return;
    }
    const float k = 0.7071f;
    for (UINT32 f = 0; f < frames; ++f) {
        const float* s = in + (size_t)f * ch;
        float L, R;
        if (ch == 1) {
            L = R = s[0];
        } else {
            L = s[0];
            R = s[1];
            if (ch >= 6) {                    // FL FR FC LFE BL BR [SL SR]
                L += k * s[2] + k * s[4];
                R += k * s[2] + k * s[5];
                if (ch >= 8) { L += k * s[6]; R += k * s[7]; }
            } else if (ch == 4) {             // FL FR BL BR
                L += k * s[2];
                R += k * s[3];
            }
            L = std::max(-1.f, std::min(1.f, L));
            R = std::max(-1.f, std::min(1.f, R));
        }
        out[2 * f] = L;
        out[2 * f + 1] = R;
    }
}

// ------------------------------------------------------- SPSC stereo FIFO

struct Fifo {
    std::vector<float> d;
    uint64_t mask = 0;
    uint32_t rate = 48000;
    std::atomic<uint64_t> wr{0}, rd{0};

    void Init(uint32_t sampleRate) {
        rate = sampleRate;
        size_t cap = 1;
        while (cap < (size_t)sampleRate * 2) cap <<= 1;   // >= 2 s: delays reach 1000 ms
        d.assign(cap * 2, 0.f);
        mask = cap - 1;
        wr = 0;
        rd = 0;
    }
    void Write(const float* s, size_t n) {         // producer: drops new data if full
        uint64_t w = wr.load(std::memory_order_relaxed);
        uint64_t r = rd.load(std::memory_order_acquire);
        size_t freeFrames = (size_t)(mask + 1 - (w - r));
        if (n > freeFrames) n = freeFrames;
        for (size_t i = 0; i < n; ++i) {
            size_t idx = (size_t)((w + i) & mask);
            d[idx * 2] = s[2 * i];
            d[idx * 2 + 1] = s[2 * i + 1];
        }
        wr.store(w + n, std::memory_order_release);
    }
};

// ----------------------------------------------- activation (process loopback)

class ActivationHandler : public IActivateAudioInterfaceCompletionHandler, public IAgileObject {
public:
    ActivationHandler() { ev_ = CreateEventW(nullptr, TRUE, FALSE, nullptr); }
    HANDLE Event() const { return ev_; }
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IActivateAudioInterfaceCompletionHandler))
            *ppv = static_cast<IActivateAudioInterfaceCompletionHandler*>(this);
        else if (riid == __uuidof(IAgileObject))
            *ppv = static_cast<IAgileObject*>(this);
        else { *ppv = nullptr; return E_NOINTERFACE; }
        AddRef();
        return S_OK;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = (ULONG)InterlockedDecrement(&ref_);
        if (r == 0) { CloseHandle(ev_); delete this; }
        return r;
    }
    STDMETHODIMP ActivateCompleted(IActivateAudioInterfaceAsyncOperation*) override {
        SetEvent(ev_);
        return S_OK;
    }
private:
    LONG ref_ = 1;
    HANDLE ev_ = nullptr;
};

typedef HRESULT(STDAPICALLTYPE* ActivateAsyncFn)(LPCWSTR, REFIID, PROPVARIANT*,
                                                 IActivateAudioInterfaceCompletionHandler*,
                                                 IActivateAudioInterfaceAsyncOperation**);

// ------------------------------------------------------------- Capture

class Capture {
public:
    ~Capture() { Stop(); }

    bool Start() {
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        th_ = std::thread(&Capture::Thread, this);
        const bool signalled = WaitForSingleObject(ready_, 10000) == WAIT_OBJECT_0;
        if (!signalled || !initOk_) {
            Stop();                                  // joins, so fail_ is safe to touch
            if (!signalled) fail_ = {L"CaptureTimeout", HRESULT_FROM_WIN32(ERROR_TIMEOUT), L""};
            return false;
        }
        pacer_ = std::thread(&Capture::Pace, this);
        return true;
    }
    const Failure& Error() const { return fail_; }   // valid after Start() == false or Dead()
    void Stop() {
        if (stop_) SetEvent(stop_);
        if (pacer_.joinable()) pacer_.join();
        if (th_.joinable()) th_.join();
        if (stop_) { CloseHandle(stop_); stop_ = nullptr; }
        if (ready_) { CloseHandle(ready_); ready_ = nullptr; }
    }

    bool Dead() const { return dead_.load(); }
    CaptureMode Mode() const { return mode_; }
    unsigned Rate() const { return rate_; }
    const std::wstring& DeviceId() const { return deviceId_; }

    void SetSink(int slot, Fifo* f) {
        std::lock_guard<std::mutex> lk(mu_);
        sinks_[slot] = f;
    }

    std::atomic<unsigned long long> frames{0};
    std::atomic<float> peak{0.f};
    std::atomic<unsigned> gaps{0};           // input gaps that were filled with silence
    std::atomic<unsigned> lastGapMs{0};
    Health health;

private:
    void Thread() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        BoostThread();
        {
            bool ok = InitProcessLoopback();
            if (!ok) { ResetClient(); ok = InitEndpointLoopback(); }
            initOk_ = ok;
            QueryPerformanceFrequency(&freq_);
            QueryPerformanceCounter(&last_);         // before the pacer can look at it
            SetEvent(ready_);
            if (ok) Loop();
            if (client_) client_->Stop();
            ResetClient();
        }
        CoUninitialize();
    }

    void ResetClient() {
        cap_.Reset();
        client_.Reset();
        if (bufEvent_) { CloseHandle(bufEvent_); bufEvent_ = nullptr; }
    }

    // The system mix minus this process (so rendering never feeds back). It is taken before the
    // endpoint's mute and volume, so the default device can be muted while it is being captured.
    bool InitProcessLoopback() {
        static ActivateAsyncFn fn = [] {
            HMODULE m = LoadLibraryExW(L"mmdevapi.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
            return m ? (ActivateAsyncFn)GetProcAddress(m, "ActivateAudioInterfaceAsync") : (ActivateAsyncFn) nullptr;
        }();
        if (!fn) return false;

        AUDIOCLIENT_ACTIVATION_PARAMS ap = {};
        ap.ActivationType = AUDIOCLIENT_ACTIVATION_TYPE_PROCESS_LOOPBACK;
        ap.ProcessLoopbackParams.TargetProcessId = GetCurrentProcessId();
        ap.ProcessLoopbackParams.ProcessLoopbackMode = PROCESS_LOOPBACK_MODE_EXCLUDE_TARGET_PROCESS_TREE;
        PROPVARIANT pv = {};
        pv.vt = VT_BLOB;
        pv.blob.cbSize = sizeof(ap);
        pv.blob.pBlobData = reinterpret_cast<BYTE*>(&ap);

        ActivationHandler* h = new ActivationHandler();
        Com<IActivateAudioInterfaceAsyncOperation> op;
        HRESULT hr = fn(VIRTUAL_AUDIO_DEVICE_PROCESS_LOOPBACK, __uuidof(IAudioClient), &pv, h, &op);
        bool got = false;
        if (SUCCEEDED(hr) && WaitForSingleObject(h->Event(), 5000) == WAIT_OBJECT_0) {
            HRESULT act = E_FAIL;
            Com<IUnknown> unk;
            if (SUCCEEDED(op->GetActivateResult(&act, &unk)) && SUCCEEDED(act) && unk)
                got = SUCCEEDED(unk->QueryInterface(__uuidof(IAudioClient), reinterpret_cast<void**>(&client_)));
        }
        h->Release();
        if (!got) return false;

        WAVEFORMATEXTENSIBLE fmt = MakeFloatFormat(48000, 2);
        bufEvent_ = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED,
                                 AUDCLNT_STREAMFLAGS_LOOPBACK | AUDCLNT_STREAMFLAGS_EVENTCALLBACK |
                                     AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY,
                                 0, 0, &fmt.Format, nullptr);
        if (FAILED(hr)) return false;
        if (FAILED(client_->SetEventHandle(bufEvent_))) return false;
        if (FAILED(client_->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(&cap_)))) return false;
        if (FAILED(client_->Start())) return false;
        channels_ = 2;
        rate_ = 48000;
        mode_ = CaptureMode::Process;
        return true;
    }

    // Classic loopback of the default render endpoint (older Windows 10 builds).
    bool InitEndpointLoopback() {
        Com<IMMDeviceEnumerator> en;
        if (!Check(fail_, L"CaptureEnumerator",
                   CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return false;
        Com<IMMDevice> dev;
        if (!Check(fail_, L"CaptureDevice", en->GetDefaultAudioEndpoint(eRender, eConsole, &dev))) return false;
        LPWSTR id = nullptr;
        if (SUCCEEDED(dev->GetId(&id)) && id) { deviceId_ = id; CoTaskMemFree(id); }
        if (!Check(fail_, L"CaptureActivate",
                   dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&client_)))) return false;

        WAVEFORMATEX* raw = nullptr;
        HRESULT mixHr = client_->GetMixFormat(&raw);
        FormatPtr mix(raw);
        if (SUCCEEDED(mixHr) && !mix) mixHr = E_POINTER;
        if (!Check(fail_, L"CaptureFormat", mixHr)) return false;
        WAVEFORMATEXTENSIBLE fl = MakeFloatFormat(mix->nSamplesPerSec, mix->nChannels);
        DWORD flags = AUDCLNT_STREAMFLAGS_LOOPBACK;
        const WAVEFORMATEX* use = mix.get();
        Sample type = Sample::Float32;
        if (!SampleTypeOf(mix.get(), type) || type != Sample::Float32) {
            use = &fl.Format;
            flags |= AUDCLNT_STREAMFLAGS_AUTOCONVERTPCM | AUDCLNT_STREAMFLAGS_SRC_DEFAULT_QUALITY;
        }
        rate_ = use->nSamplesPerSec;
        channels_ = use->nChannels;
        HRESULT hr = client_->Initialize(AUDCLNT_SHAREMODE_SHARED, flags, 1000000 /*100 ms*/, 0, use, nullptr);
        if (!Check(fail_, L"CaptureInitialize", hr)) return false;
        if (!Check(fail_, L"CaptureService",
                   client_->GetService(__uuidof(IAudioCaptureClient), reinterpret_cast<void**>(&cap_)))) return false;
        if (!Check(fail_, L"CaptureStart", client_->Start())) return false;
        mode_ = CaptureMode::Endpoint;
        return true;
    }

    void Lost(const wchar_t* tag, HRESULT hr) {
        fail_ = {tag, hr, L""};
        dead_ = true;                                // publishes fail_
    }

    // The capture thread and the pacer both write; mu_ makes them one producer and keeps every
    // output's timeline identical. The functions named ...Locked need it held.
    void WriteLocked(const float* data, size_t n) {
        for (int s = 0; s < kMaxOutputs; ++s)
            if (sinks_[s]) sinks_[s]->Write(data, n);    // discontinuities simply continue the stream
    }

    double IdleLocked() const {                          // seconds since the latest packet
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        return (double)(now.QuadPart - last_.QuadPart) / (double)freq_.QuadPart;
    }

    // Raises the silence sent since the latest packet to `seconds` worth.
    void PadLocked(double seconds) {
        if (seconds <= 0) return;
        const uint64_t want = (uint64_t)(seconds * rate_);
        if (want <= filled_) return;
        zeros_.assign((size_t)std::min<uint64_t>(want - filled_, rate_ / 2) * 2, 0.f);
        WriteLocked(zeros_.data(), zeros_.size() / 2);
        filled_ = want;
    }

    // A packet from loopback.
    void Deliver(const float* data, size_t n) {
        std::lock_guard<std::mutex> lk(mu_);
        if (filled_) {
            // Ending a gap: first make the silence reach up to where this packet starts.
            PadLocked(IdleLocked() - (double)n / rate_);
            if (filled_ >= (uint64_t)(kGapReport * rate_)) {
                lastGapMs = (unsigned)(filled_ * 1000 / rate_);
                ++gaps;
            }
            filled_ = 0;
        }
        WriteLocked(data, n);
        QueryPerformanceCounter(&last_);
    }

    // Forwards every waiting packet. False: the client is gone.
    bool Drain(std::vector<float>& st) {
        for (;;) {
            UINT32 pkt = 0;
            HRESULT hr = cap_->GetNextPacketSize(&pkt);
            if (FAILED(hr)) return Keep(L"CaptureSize", hr);
            if (pkt == 0) { health.Ok(); return true; }
            BYTE* data = nullptr;
            UINT32 nf = 0;
            DWORD flags = 0;
            hr = cap_->GetBuffer(&data, &nf, &flags, nullptr, nullptr);
            if (hr == AUDCLNT_S_BUFFER_EMPTY) return true;     // a success code: nothing to release
            if (FAILED(hr)) return Keep(L"CaptureRead", hr);
            st.resize((size_t)nf * 2);
            if ((flags & AUDCLNT_BUFFERFLAGS_SILENT) || !data) {
                std::fill(st.begin(), st.end(), 0.f);          // silent packet: data is undefined
            } else {
                ToStereo(reinterpret_cast<const float*>(data), nf, (int)channels_, st.data());
                float pk = peak.load(std::memory_order_relaxed);
                for (float v : st) pk = std::max(pk, std::fabs(v));
                peak.store(pk, std::memory_order_relaxed);
            }
            hr = cap_->ReleaseBuffer(nf);
            frames += nf;
            if (nf) Deliver(st.data(), nf);
            if (FAILED(hr)) return Keep(L"CaptureRelease", hr);
            if (nf == 0) return true;
        }
    }

    bool Keep(const wchar_t* tag, HRESULT hr) {
        if (health.Survives(tag, hr)) return true;       // tried again on the next wake-up
        Lost(tag, hr);
        return false;
    }

    void Loop() {
        HANDLE h[2] = {stop_, bufEvent_};
        const DWORD count = bufEvent_ ? 2 : 1;
        std::vector<float> st;
        for (;;) {
            // The 10 ms timeout doubles as a poll for the endpoint loopback, which has no events.
            if (WaitForMultipleObjects(count, h, FALSE, 10) == WAIT_OBJECT_0) break;
            if (!Drain(st)) break;
        }
    }

    // Keeps the outputs fed while loopback delivers nothing. This has to be its own thread: when a
    // sound starts, the capture calls themselves can block for ~100 ms. It also runs on after the
    // capture client is lost, so the outputs play silence until a new one takes over.
    void Pace() {
        BoostThread();
        // A 5 ms high-resolution tick covers a gap well within the outputs' 40 ms headroom.
        // Without it (before Windows 10 1803) the wait timeout does the job more coarsely.
        HANDLE tick = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION,
                                             TIMER_ALL_ACCESS);
        HANDLE h[2] = {stop_, tick};
        for (;;) {
            if (tick) {
                LARGE_INTEGER due;
                due.QuadPart = -50000;                   // 5 ms
                SetWaitableTimer(tick, &due, 0, nullptr, nullptr, FALSE);
            }
            if (WaitForMultipleObjects(tick ? 2 : 1, h, FALSE, tick ? 20 : 5) == WAIT_OBJECT_0) break;
            std::lock_guard<std::mutex> lk(mu_);
            const double idle = IdleLocked();
            // A period is held back: the packet ending the gap may hold it.
            if (idle > kGapStart) PadLocked(idle - 0.010);
        }
        if (tick) CloseHandle(tick);
    }

    HANDLE stop_ = nullptr, ready_ = nullptr, bufEvent_ = nullptr;
    std::thread th_;
    std::atomic<bool> dead_{false};
    bool initOk_ = false;
    Failure fail_;
    CaptureMode mode_ = CaptureMode::None;
    unsigned rate_ = 0;
    unsigned channels_ = 2;
    std::wstring deviceId_;
    // gap filling, shared by the capture thread and the pacer (mu_)
    std::thread pacer_;
    LARGE_INTEGER freq_ = {}, last_ = {};            // `last_`: when the latest packet arrived
    uint64_t filled_ = 0;                            // silent frames sent since then
    std::vector<float> zeros_;
    Com<IAudioClient> client_;
    Com<IAudioCaptureClient> cap_;
    std::mutex mu_;
    Fifo* sinks_[kMaxOutputs] = {};
};

// -------------------------------------------------------------- Output

class Output {
public:
    Output(int slot, const std::wstring& id, Capture* cap, int delayMs, int volume)
        : slot_(slot), id_(id), cap_(cap), delay_(delayMs), volume_(volume), gain_(Gain(volume)) {}
    ~Output() { Stop(); }

    bool Start() {
        fifo_.Init(cap_->Rate());
        stop_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        ready_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        th_ = std::thread(&Output::Thread, this);
        const bool signalled = WaitForSingleObject(ready_, 10000) == WAIT_OBJECT_0;
        if (!signalled || !initOk_) {
            Stop();                                  // joins, so fail_ is safe to touch
            if (!signalled) fail_ = {L"Timeout", HRESULT_FROM_WIN32(ERROR_TIMEOUT), L""};
            return false;
        }
        cap_->SetSink(slot_, &fifo_);
        return true;
    }
    // The stream outlives its capture: it plays silence until another one (same rate) is attached.
    void Detach() {
        if (cap_) cap_->SetSink(slot_, nullptr);     // capture thread is guaranteed out of fifo_ after this
        cap_ = nullptr;
    }
    void Attach(Capture* cap) {
        cap_ = cap;
        cap_->SetSink(slot_, &fifo_);
    }
    void Stop() {
        Detach();
        if (stop_) SetEvent(stop_);
        if (th_.joinable()) th_.join();
        if (stop_) { CloseHandle(stop_); stop_ = nullptr; }
        if (ready_) { CloseHandle(ready_); ready_ = nullptr; }
    }

    bool Dead() const { return dead_.load(); }
    const Failure& Error() const { return fail_; }   // valid after Start() == false or Dead()
    const std::wstring& Id() const { return id_; }
    void SetDelay(int ms) { delay_.store(ms); }
    void SetVolume(int percent) { volume_.store(percent); }

    std::atomic<unsigned long long> frames{0};
    std::atomic<unsigned> underruns{0};
    std::atomic<float> peak{0.f};
    std::atomic<unsigned> skips{0};          // times queued audio was dropped to catch up
    std::atomic<unsigned> lastSkipMs{0};
    std::atomic<bool> stalled{false};        // the endpoint has stopped taking audio
    Health health;

private:
    // Squared taper, so the slider's lower half is not crammed into a few percent of loudness.
    static float Gain(int percent) {
        const float v = (float)percent / 100.f;
        return v * v;
    }

    void Thread() {
        CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        BoostThread();
        {
            Com<IAudioClient> client;
            Com<IAudioRenderClient> render;
            HANDLE evt = CreateEventW(nullptr, FALSE, FALSE, nullptr);
            bool ok = Init(client, render, evt);
            initOk_ = ok;
            SetEvent(ready_);
            if (ok) Loop(client.Get(), render.Get(), evt);
            if (client) client->Stop();
            render.Reset();
            client.Reset();
            CloseHandle(evt);
        }
        CoUninitialize();
    }

    // Opens the endpoint in exactly its own mix format; captured audio is converted to it.
    bool Init(Com<IAudioClient>& client, Com<IAudioRenderClient>& render, HANDLE evt) {
        Com<IMMDeviceEnumerator> en;
        if (!Check(fail_, L"Enumerator",
                   CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return false;
        Com<IMMDevice> dev;
        if (!Check(fail_, L"GetDevice", en->GetDevice(id_.c_str(), &dev))) return false;
        DWORD state = 0;
        if (!Check(fail_, L"GetState", dev->GetState(&state))) return false;
        if (state != DEVICE_STATE_ACTIVE) { fail_ = {L"NotActive", S_OK, L""}; return false; }

        auto activate = [&] {
            return Check(fail_, L"Activate", dev->Activate(__uuidof(IAudioClient), CLSCTX_ALL, nullptr,
                                                           reinterpret_cast<void**>(&client)));
        };
        if (!activate()) return false;

        WAVEFORMATEX* raw = nullptr;
        HRESULT mixHr = client->GetMixFormat(&raw);
        FormatPtr mix(raw);
        if (SUCCEEDED(mixHr) && !mix) mixHr = E_POINTER;
        if (!Check(fail_, L"GetMixFormat", mixHr)) return false;
        const std::wstring mixText = Describe(mix.get());

        REFERENCE_TIME defP = 0, minP = 0;
        client->GetDevicePeriod(&defP, &minP);
        const REFERENCE_TIME buf = std::max<REFERENCE_TIME>(defP * 3, 400000);   // >= 40 ms

        const WAVEFORMATEX* use = mix.get();
        if (!SampleTypeOf(use, type_)) {
            fail_ = {L"MixFormat", AUDCLNT_E_UNSUPPORTED_FORMAT, mixText};
            return false;
        }
        HRESULT hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, buf, 0,
                                        use, nullptr);

        FormatPtr closest;
        std::wstring detail = mixText;
        if (hr == AUDCLNT_E_UNSUPPORTED_FORMAT || hr == AUDCLNT_E_ENDPOINT_CREATE_FAILED) {
            // Ask the endpoint about its own format: "accepted" means the format is not the problem.
            WAVEFORMATEX* other = nullptr;
            const HRESULT sup = client->IsFormatSupported(AUDCLNT_SHAREMODE_SHARED, mix.get(), &other);
            closest.reset(other);
            detail += sup == S_OK ? L", format accepted" : L", format refused";
            if (hr == AUDCLNT_E_UNSUPPORTED_FORMAT && sup == S_FALSE && closest &&
                SampleTypeOf(closest.get(), type_)) {
                if (!activate()) return false;       // a client cannot be initialised twice
                use = closest.get();
                hr = client->Initialize(AUDCLNT_SHAREMODE_SHARED, AUDCLNT_STREAMFLAGS_EVENTCALLBACK, buf, 0,
                                        use, nullptr);
            }
        }
        if (FAILED(hr)) { fail_ = {L"Initialize", hr, detail}; return false; }
        rate_ = use->nSamplesPerSec;
        channels_ = use->nChannels;

        if (!Check(fail_, L"SetEvent", client->SetEventHandle(evt))) return false;
        if (!Check(fail_, L"BufferSize", client->GetBufferSize(&bufFrames_))) return false;
        if (!Check(fail_, L"GetService",
                   client->GetService(__uuidof(IAudioRenderClient), reinterpret_cast<void**>(&render)))) return false;
        scratch_.assign((size_t)bufFrames_ * channels_, 0.f);

        BYTE* p = nullptr;                                   // start with a buffer of silence
        if (!Check(fail_, L"GetBuffer", render->GetBuffer(bufFrames_, &p))) return false;
        if (!Check(fail_, L"ReleaseBuffer", render->ReleaseBuffer(bufFrames_, AUDCLNT_BUFFERFLAGS_SILENT))) return false;
        if (!Check(fail_, L"Start", client->Start())) { fail_.detail = mixText; return false; }
        return true;
    }

    void Lost(const wchar_t* tag, HRESULT hr) {
        fail_ = {tag, hr, L""};
        dead_ = true;                                        // publishes fail_
    }

    void Loop(IAudioClient* client, IAudioRenderClient* render, HANDLE evt) {
        HANDLE h[2] = {stop_, evt};
        ULONGLONG lastWrite = GetTickCount64();
        // False: give the client up. A passing error is retried on the next event instead.
        auto keep = [&](const wchar_t* tag, HRESULT hr) {
            if (health.Survives(tag, hr)) return true;
            Lost(tag, hr);
            return false;
        };
        for (;;) {
            if (WaitForMultipleObjects(2, h, FALSE, 200) == WAIT_OBJECT_0) break;
            UINT32 pad = 0;
            HRESULT hr = client->GetCurrentPadding(&pad);    // e.g. device invalidated
            if (FAILED(hr)) { if (keep(L"Padding", hr)) continue; return; }
            const UINT32 n = pad < bufFrames_ ? bufFrames_ - pad : 0;
            if (n == 0) {
                if (GetTickCount64() - lastWrite > kStallMs) stalled = true;
                continue;
            }
            BYTE* p = nullptr;
            hr = render->GetBuffer(n, &p);
            if (FAILED(hr)) { if (keep(L"GetBuffer", hr)) continue; return; }
            Fill(scratch_.data(), n);                        // silence wherever there is no audio
            WriteSamples(p, scratch_.data(), (size_t)n * channels_, type_);
            hr = render->ReleaseBuffer(n, 0);
            if (FAILED(hr)) { if (keep(L"ReleaseBuffer", hr)) continue; return; }
            health.Ok();
            stalled = false;
            lastWrite = GetTickCount64();
            frames += n;
        }
    }

    // Produces `n` device frames: delay alignment, drift control and Catmull-Rom resampling.
    void Fill(float* dst, UINT32 n) {
        const uint32_t Fs = fifo_.rate;
        const int nch = (int)channels_;
        const uint64_t tgtDelay = (uint64_t)delay_.load() * Fs / 1000;
        uint64_t w = fifo_.wr.load(std::memory_order_acquire);
        uint64_t r = fifo_.rd.load(std::memory_order_relaxed);

        if (tgtDelay != curDelay_) {
            if (tgtDelay < curDelay_) {                      // shorter delay: drop the surplus now
                uint64_t d = curDelay_ - tgtDelay, avail = w - r;
                r += std::min(d, avail);
            } else {
                primed_ = false;                             // longer delay: re-prime (brief gap)
            }
            curDelay_ = tgtDelay;
        }
        const uint64_t margin = (uint64_t)Fs * 40 / 1000;    // jitter headroom common to all outputs
        const uint64_t target = curDelay_ + margin;

        auto pop = [&](float* o) {
            size_t idx = (size_t)(r & fifo_.mask);
            o[0] = fifo_.d[idx * 2];
            o[1] = fifo_.d[idx * 2 + 1];
            ++r;
        };

        if (!primed_ && w - r >= target) {
            float f0[2], f1[2], f2[2];
            pop(f0); pop(f1); pop(f2);
            for (int c = 0; c < 2; ++c) { p_[0][c] = f0[c]; p_[1][c] = f0[c]; p_[2][c] = f1[c]; p_[3][c] = f2[c]; }
            t_ = 0.0;
            primed_ = true;
        }

        UINT32 produced = 0;
        if (primed_) {
            // Far too much queued (e.g. after a stall): resync. A pull larger than the usual 10 ms
            // period (the endpoint ran empty) must not eat the headroom, so that much is kept on top.
            const uint64_t pull = (uint64_t)n * Fs / rate_, usual = Fs / 100;
            const uint64_t keep = target + (pull > usual ? pull - usual : 0);
            if (w - r > target + Fs / 10 && w - r > keep) {
                lastSkipMs = (unsigned)((w - r - keep) * 1000 / Fs);
                ++skips;
                r = w - keep;
            }
            double err = ((double)(w - r) - (double)target) / Fs;
            double adj = 0.0;
            if (std::fabs(err) > 0.002) adj = std::max(-0.002, std::min(0.002, err * 0.05));   // clock-drift trim
            const double step = ((double)Fs / (double)rate_) * (1.0 + adj);

            for (; produced < n; ++produced) {
                float o[2];
                for (int c = 0; c < 2; ++c) {
                    const float p0 = p_[0][c], p1 = p_[1][c], p2 = p_[2][c], p3 = p_[3][c];
                    const float t = (float)t_;
                    float v = p1 + 0.5f * t * (p2 - p0 + t * (2.f * p0 - 5.f * p1 + 4.f * p2 - p3 +
                                                              t * (3.f * (p1 - p2) + p3 - p0)));
                    o[c] = std::max(-1.f, std::min(1.f, v));
                }
                float* out = dst + (size_t)produced * nch;
                if (nch == 1) {
                    out[0] = 0.5f * (o[0] + o[1]);
                } else {
                    out[0] = o[0];
                    out[1] = o[1];
                    for (int c = 2; c < nch; ++c) out[c] = 0.f;
                }
                t_ += step;
                bool starved = false;
                while (t_ >= 1.0) {
                    if (r >= w) { starved = true; break; }
                    t_ -= 1.0;
                    for (int c = 0; c < 2; ++c) { p_[0][c] = p_[1][c]; p_[1][c] = p_[2][c]; p_[2][c] = p_[3][c]; }
                    pop(p_[3]);
                }
                if (starved) {
                    ++produced;
                    primed_ = false;                         // out of data: play silence until re-primed
                    ++underruns;
                    break;
                }
            }
        }
        if (produced < n) std::memset(dst + (size_t)produced * nch, 0, (size_t)(n - produced) * nch * sizeof(float));
        fifo_.rd.store(r, std::memory_order_release);
        ApplyVolume(dst, n);
    }

    // Ramps across the buffer so that moving the slider does not click.
    void ApplyVolume(float* dst, UINT32 n) {
        const float want = Gain(volume_.load());
        const float step = (want - gain_) / (float)n;
        float pk = peak.load(std::memory_order_relaxed);
        for (UINT32 f = 0; f < n; ++f) {
            const float g = gain_ + step * (float)(f + 1);
            for (unsigned c = 0; c < channels_; ++c) {
                float& v = dst[(size_t)f * channels_ + c];
                v *= g;
                pk = std::max(pk, std::fabs(v));
            }
        }
        gain_ = want;
        peak.store(pk, std::memory_order_relaxed);
    }

    int slot_;
    std::wstring id_;
    Capture* cap_;
    std::atomic<int> delay_;
    std::atomic<int> volume_;
    float gain_;                                     // render thread only
    Fifo fifo_;
    HANDLE stop_ = nullptr, ready_ = nullptr;
    std::thread th_;
    std::atomic<bool> dead_{false};
    bool initOk_ = false;
    Failure fail_;
    Sample type_ = Sample::Float32;
    unsigned rate_ = 48000, channels_ = 2;
    UINT32 bufFrames_ = 0;
    // render-thread state
    std::vector<float> scratch_;
    bool primed_ = false;
    uint64_t curDelay_ = 0;
    float p_[4][2] = {};
    double t_ = 0.0;
};

}  // namespace

// ========================================================== device helpers

bool EnumerateRenderDevices(std::vector<DeviceInfo>& out) {
    out.clear();
    Com<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return false;
    Com<IMMDeviceCollection> col;
    if (FAILED(en->EnumAudioEndpoints(eRender, DEVICE_STATE_ACTIVE, &col))) return false;
    UINT n = 0;
    col->GetCount(&n);
    for (UINT i = 0; i < n; ++i) {
        Com<IMMDevice> d;
        if (FAILED(col->Item(i, &d))) continue;
        LPWSTR id = nullptr;
        if (FAILED(d->GetId(&id)) || !id) continue;
        DeviceInfo di;
        di.id = id;
        CoTaskMemFree(id);
        Com<IPropertyStore> ps;
        if (SUCCEEDED(d->OpenPropertyStore(STGM_READ, &ps))) {
            di.name = FriendlyName(ps.Get());
            di.bluetooth = IsBluetooth(ps.Get());
        }
        if (di.name.empty()) di.name = di.id;
        out.push_back(std::move(di));
    }
    return true;
}

std::wstring GetDefaultRenderDeviceId() {
    Com<IMMDeviceEnumerator> en;
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&en)))) return L"";
    Com<IMMDevice> d;
    if (FAILED(en->GetDefaultAudioEndpoint(eRender, eConsole, &d))) return L"";
    LPWSTR id = nullptr;
    std::wstring r;
    if (SUCCEEDED(d->GetId(&id)) && id) { r = id; CoTaskMemFree(id); }
    return r;
}

bool IsEndpointMuted(const std::wstring& endpointId) {
    Com<IAudioEndpointVolume> volume;
    BOOL muted = FALSE;
    return EndpointVolume(endpointId, volume) && SUCCEEDED(volume->GetMute(&muted)) && muted;
}

// ========================================================== DeviceWatcher

namespace {
class NotifClient : public IMMNotificationClient {
public:
    NotifClient(HWND w, UINT m) : wnd_(w), msg_(m) {}
    STDMETHODIMP QueryInterface(REFIID riid, void** ppv) override {
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IMMNotificationClient)) {
            *ppv = static_cast<IMMNotificationClient*>(this);
            AddRef();
            return S_OK;
        }
        *ppv = nullptr;
        return E_NOINTERFACE;
    }
    STDMETHODIMP_(ULONG) AddRef() override { return (ULONG)InterlockedIncrement(&ref_); }
    STDMETHODIMP_(ULONG) Release() override {
        ULONG r = (ULONG)InterlockedDecrement(&ref_);
        if (r == 0) delete this;
        return r;
    }
    STDMETHODIMP OnDeviceStateChanged(LPCWSTR, DWORD) override { Poke(); return S_OK; }
    STDMETHODIMP OnDeviceAdded(LPCWSTR) override { Poke(); return S_OK; }
    STDMETHODIMP OnDeviceRemoved(LPCWSTR) override { Poke(); return S_OK; }
    STDMETHODIMP OnDefaultDeviceChanged(EDataFlow, ERole, LPCWSTR) override { Poke(); return S_OK; }
    STDMETHODIMP OnPropertyValueChanged(LPCWSTR, const PROPERTYKEY) override { return S_OK; }
    void Detach() { InterlockedExchangePointer(reinterpret_cast<void* volatile*>(&wnd_), nullptr); }
private:
    void Poke() {
        HWND w = wnd_;
        if (w) PostMessageW(w, msg_, 0, 0);
    }
    LONG ref_ = 1;
    HWND wnd_;
    UINT msg_;
};
}  // namespace

struct DeviceWatcher::Impl {
    Com<IMMDeviceEnumerator> en;
    NotifClient* client = nullptr;
};

DeviceWatcher::DeviceWatcher() : p_(new Impl) {}
DeviceWatcher::~DeviceWatcher() { Stop(); delete p_; }

bool DeviceWatcher::Start(HWND notifyWnd, UINT msg) {
    Stop();
    if (FAILED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, IID_PPV_ARGS(&p_->en)))) return false;
    p_->client = new NotifClient(notifyWnd, msg);
    if (FAILED(p_->en->RegisterEndpointNotificationCallback(p_->client))) {
        p_->client->Release();
        p_->client = nullptr;
        p_->en.Reset();
        return false;
    }
    return true;
}

void DeviceWatcher::Stop() {
    if (p_->client) {
        p_->client->Detach();
        if (p_->en) p_->en->UnregisterEndpointNotificationCallback(p_->client);
        p_->client->Release();
        p_->client = nullptr;
    }
    p_->en.Reset();
}

// ============================================================ AudioEngine

struct AudioEngine::Impl {
    // Everything is per slot, so one failing endpoint never touches another stream.
    struct Slot {
        std::wstring want;
        int offset = 0;                  // signed user setting
        int delay = 0;                   // non-negative buffer delay derived from it
        bool clamped = false;
        int volume = 100;
        bool bluetooth = false;
        SlotState st = SlotState::Off;
        std::unique_ptr<Output> out;
        Failure fail;
        ULONGLONG retryAt = 0;           // GetTickCount64 time before which the slot is not reopened
        ULONGLONG openedAt = 0;
        int refused = 0;                 // times refused as an additional Bluetooth stream
        bool GivenUp() const { return refused >= kBluetoothAttempts; }
        // What the event log has already reported, about the slot and about its current stream.
        SlotState loggedState = SlotState::Off;
        HRESULT loggedHr = S_OK;
        std::wstring loggedTag;
        unsigned seenUnderruns = 0, seenSkips = 0, seenErrors = 0;
        bool seenStalled = false;
    };

    bool enabled = false;
    Slot slot[kMaxOutputs];
    std::unique_ptr<Capture> cap;
    ULONGLONG captureOpenedAt = 0;

    // Default-device muting.
    std::vector<std::wstring> muted;     // endpoints muted by DualOut and not yet restored
    std::wstring handledDefault;         // default device the mute decision was last applied to
    ULONGLONG lastStreamTick = 0;
    std::wstring defId;
    bool defBluetooth = false;

    void Teardown() {                    // outputs must go before the capture they feed from
        for (auto& s : slot) s.out.reset();
        cap.reset();
    }

    // Is a Bluetooth stream, other than slot i's own device, already running?
    bool OtherBluetoothActive(int i) const {
        if (defBluetooth && defId != slot[i].want) return true;
        for (int j = 0; j < kMaxOutputs; ++j) {
            const Slot& o = slot[j];
            if (j == i || !o.bluetooth || o.want == slot[i].want) continue;
            if ((o.out && !o.out->Dead()) || o.st == SlotState::NativeDefault) return true;
        }
        return false;
    }

    void Failed(int i, const Failure& f) {
        Slot& s = slot[i];
        s.fail = f;
        s.retryAt = GetTickCount64() + kRetryCooldownMs;
        const bool refusal = f.hr == AUDCLNT_E_UNSUPPORTED_FORMAT || f.hr == AUDCLNT_E_ENDPOINT_CREATE_FAILED ||
                             f.hr == AUDCLNT_E_DEVICE_IN_USE;
        if (refusal && s.bluetooth && OtherBluetoothActive(i)) ++s.refused;
    }

    // Offsets only mean something relative to each other; a buffer can only delay. So the output
    // that should lead gets no delay and the others wait for the difference. A native (Windows
    // default) output cannot be delayed at all: it is the fixed reference, and the others cannot
    // be moved ahead of it.
    void ApplyDelays() {
        int native = -1, configured = 0, lowest = 0;
        for (int i = 0; i < kMaxOutputs; ++i) {
            if (slot[i].want.empty()) continue;
            if (slot[i].st == SlotState::NativeDefault) native = i;
            lowest = configured ? std::min(lowest, slot[i].offset) : slot[i].offset;
            ++configured;
        }
        for (auto& s : slot) {
            int d = 0;
            s.clamped = false;
            if (!s.want.empty() && s.st != SlotState::NativeDefault) {
                if (native >= 0) {
                    d = s.offset - slot[native].offset;
                    s.clamped = d < 0;
                } else if (configured > 1) {
                    d = s.offset - lowest;
                } else {
                    d = s.offset;                     // single output: only a positive delay applies
                }
            }
            s.delay = std::max(0, d);
            if (s.out) s.out->SetDelay(s.delay);
        }
    }

    // While DualOut is playing, the default device is muted unless it is one of the chosen
    // outputs; every device it muted is unmuted again as soon as that no longer holds. A device the
    // user had muted already is left alone, and a manual unmute is respected.
    void UpdateDefaultMute() {
        const ULONGLONG now = GetTickCount64();
        bool streaming = false, chosen = false;
        for (const auto& s : slot) {
            if (s.out && !s.out->Dead()) streaming = true;
            if (!s.want.empty() && s.want == defId) chosen = true;
        }
        if (!enabled) lastStreamTick = 0;
        else if (streaming) lastStreamTick = now;
        // Never mute when nothing is playing, but ride out short reopen gaps.
        const bool duck = enabled && !chosen && !defId.empty() && lastStreamTick && now - lastStreamTick < kMuteHoldMs;
        const std::wstring target = duck ? defId : std::wstring();

        for (auto it = muted.begin(); it != muted.end();) {
            if (*it != target && SetEndpointMute(*it, false)) it = muted.erase(it);
            else ++it;                                    // absent device: retried on a later Sync
        }
        if (target == handledDefault) return;
        handledDefault.clear();
        if (target.empty()) return;
        Com<IAudioEndpointVolume> volume;
        BOOL was = FALSE;
        if (!EndpointVolume(target, volume) || FAILED(volume->GetMute(&was))) return;
        if (!was) {                                       // already muted: not ours unless listed
            if (FAILED(volume->SetMute(TRUE, nullptr))) return;
            if (std::find(muted.begin(), muted.end(), target) == muted.end()) muted.push_back(target);
        }
        handledDefault = target;
    }

    // ------------------------------------------------------------ event log

    std::vector<std::wstring> events;    // oldest first
    unsigned seenGaps = 0, seenCaptureErrors = 0;

    void Log(const std::wstring& text) {
        SYSTEMTIME t;
        GetLocalTime(&t);
        wchar_t at[16];
        swprintf_s(at, L"%02u:%02u:%02u ", t.wHour, t.wMinute, t.wSecond);
        events.push_back(at + text);
        if (events.size() > 20) events.erase(events.begin());
    }

    static std::wstring Code(const wchar_t* tag, HRESULT hr) {
        std::wstring text = tag;
        if (FAILED(hr)) {
            wchar_t hex[16];
            swprintf_s(hex, L" 0x%08X", (unsigned)hr);
            text += hex;
        }
        return text;
    }
    static std::wstring Times(unsigned n) { return n > 1 ? L" (x" + std::to_wstring(n) + L")" : L""; }

    // Collects what the audio threads noticed since the last call.
    void Poll() {
        if (cap) {
            const unsigned gaps = cap->gaps, errors = cap->health.errors;
            if (gaps != seenGaps)
                Log(L"Input gap " + std::to_wstring(cap->lastGapMs.load()) + L" ms, sent silence" +
                    Times(gaps - seenGaps));
            if (errors != seenCaptureErrors)
                Log(L"Input: " + Code(cap->health.tag, cap->health.hr) + L", kept capturing");
            seenGaps = gaps;
            seenCaptureErrors = errors;
        }
        for (int i = 0; i < kMaxOutputs; ++i) {
            Slot& s = slot[i];
            if (!s.out) continue;
            const std::wstring p = L"Out " + std::to_wstring(i + 1) + L": ";
            const unsigned underruns = s.out->underruns, skips = s.out->skips, errors = s.out->health.errors;
            const bool stalled = s.out->stalled;
            if (underruns != s.seenUnderruns) Log(p + L"ran out of audio" + Times(underruns - s.seenUnderruns));
            if (skips != s.seenSkips)
                Log(p + L"skipped " + std::to_wstring(s.out->lastSkipMs.load()) + L" ms to catch up");
            if (errors != s.seenErrors)
                Log(p + Code(s.out->health.tag, s.out->health.hr) + L", kept stream");
            if (stalled != s.seenStalled) Log(p + (stalled ? L"device stopped taking audio" : L"device resumed"));
            s.seenUnderruns = underruns;
            s.seenSkips = skips;
            s.seenErrors = errors;
            s.seenStalled = stalled;
        }
    }

    // Logs every slot whose state or error differs from what was last reported.
    void NoteStates() {
        for (int i = 0; i < kMaxOutputs; ++i) {
            Slot& s = slot[i];
            const bool bad = s.st == SlotState::Error || s.st == SlotState::BluetoothLimit;
            const HRESULT hr = bad ? s.fail.hr : S_OK;
            const std::wstring tag = bad ? s.fail.tag : L"";
            if (s.st == s.loggedState && hr == s.loggedHr && tag == s.loggedTag) continue;
            s.loggedState = s.st;
            s.loggedHr = hr;
            s.loggedTag = tag;
            std::wstring what;
            switch (s.st) {
                case SlotState::Off:            what = L"off"; break;
                case SlotState::Waiting:        what = L"waiting for device"; break;
                case SlotState::Active:         what = L"playing"; break;
                case SlotState::NativeDefault:  what = L"played by Windows"; break;
                case SlotState::Error:          what = Code(tag.c_str(), hr) + L", retrying"; break;
                case SlotState::BluetoothLimit: what = Code(L"Bluetooth limit", hr); break;
            }
            Log(L"Out " + std::to_wstring(i + 1) + L": " + what);
        }
    }

    // Swaps in a new capture underneath the running streams, which have not failed themselves.
    // False: that was not possible, and they have to be reopened along with it.
    bool ReplaceCapture() {
        Log(L"Input: " + (cap->Dead() ? Code(cap->Error().tag, cap->Error().hr) : L"default device changed") +
            L", reopening capture");
        const unsigned rate = cap->Rate();
        for (auto& s : slot) if (s.out) s.out->Detach();
        cap.reset();
        // A capture that died right after opening is left to the retry cooldown.
        if (GetTickCount64() - captureOpenedAt < kRetryCooldownMs) return false;
        auto c = std::make_unique<Capture>();
        if (!c->Start() || c->Rate() != rate) return false;
        cap = std::move(c);
        captureOpenedAt = GetTickCount64();
        seenGaps = seenCaptureErrors = 0;
        for (auto& s : slot) if (s.out) s.out->Attach(cap.get());
        return true;
    }

    void Sync() {
        Poll();                              // before any stream is destroyed
        Reconcile();
        NoteStates();
        UpdateDefaultMute();
    }

    void Reconcile() {
        std::vector<DeviceInfo> devs;
        EnumerateRenderDevices(devs);
        defId = GetDefaultRenderDeviceId();
        auto find = [&](const std::wstring& id) -> const DeviceInfo* {
            for (const auto& d : devs) if (d.id == id) return &d;
            return nullptr;
        };
        const DeviceInfo* def = find(defId);
        defBluetooth = def && def->bluetooth;

        bool render[kMaxOutputs] = {};
        for (int i = 0; i < kMaxOutputs; ++i) {
            Slot& s = slot[i];
            const DeviceInfo* d = s.want.empty() ? nullptr : find(s.want);
            if (d) s.bluetooth = d->bluetooth;
            if (!enabled || s.want.empty()) { s.st = SlotState::Off; s.refused = 0; }
            else if (!d) { s.st = SlotState::Waiting; s.refused = 0; }         // speaker not (yet) connected
            // The default device already plays the mix natively; a second copy would echo (and,
            // with endpoint loopback, feed back), so it is not re-rendered.
            else if (s.want == defId) s.st = SlotState::NativeDefault;
            else { render[i] = true; s.st = SlotState::Waiting; }
        }
        ApplyDelays();                                // the default device may just have changed

        const ULONGLONG now = GetTickCount64();
        for (int i = 0; i < kMaxOutputs; ++i) {
            Slot& s = slot[i];
            if (!s.out) continue;
            if (s.out->Dead()) { Failed(i, s.out->Error()); s.out.reset(); }
            else if (!render[i] || s.out->Id() != s.want) s.out.reset();      // unwanted or re-selected
            else if (now - s.openedAt >= kStableStreamMs) s.refused = 0;
        }
        // A dead capture, or (endpoint loopback only) one still listening to the previous default.
        if (cap && (cap->Dead() || (cap->Mode() == CaptureMode::Endpoint && cap->DeviceId() != defId))) {
            const bool dead = cap->Dead();
            const Failure why = dead ? cap->Error() : Failure{};
            if (!ReplaceCapture()) {
                if (dead) for (int i = 0; i < kMaxOutputs; ++i) if (render[i]) Failed(i, why);
                Teardown();
            }
        }

        // A given-up Bluetooth slot gets another chance once the competing stream is gone.
        for (int i = 0; i < kMaxOutputs; ++i)
            if (slot[i].refused && !OtherBluetoothActive(i)) slot[i].refused = 0;

        bool need = false, due[kMaxOutputs] = {}, anyDue = false;
        for (int i = 0; i < kMaxOutputs; ++i) {
            Slot& s = slot[i];
            if (!render[i]) continue;
            if (s.out) { s.st = SlotState::Active; need = true; continue; }
            if (s.GivenUp()) { s.st = SlotState::BluetoothLimit; continue; }
            s.st = SlotState::Error;                  // until an attempt succeeds
            need = true;
            due[i] = now >= s.retryAt;                // opened only once its cooldown has passed
            anyDue = anyDue || due[i];
        }

        if (cap && !need) Teardown();
        if (!need) return;

        if (!cap) {
            if (!anyDue) return;
            auto c = std::make_unique<Capture>();
            if (!c->Start()) {
                for (int i = 0; i < kMaxOutputs; ++i) if (due[i]) Failed(i, c->Error());
                return;
            }
            cap = std::move(c);
            captureOpenedAt = GetTickCount64();
            seenGaps = seenCaptureErrors = 0;
        }
        for (int i = 0; i < kMaxOutputs; ++i) {
            Slot& s = slot[i];
            if (!due[i]) continue;
            auto o = std::make_unique<Output>(i, s.want, cap.get(), s.delay, s.volume);
            if (!o->Start()) {
                Failed(i, o->Error());
                if (s.GivenUp()) s.st = SlotState::BluetoothLimit;
                continue;
            }
            s.out = std::move(o);
            s.seenUnderruns = s.seenSkips = s.seenErrors = 0;
            s.seenStalled = false;
            s.openedAt = GetTickCount64();
            s.st = SlotState::Active;
        }
    }

    bool NeedsSync() const {
        if (cap && cap->Dead()) return true;
        const ULONGLONG now = GetTickCount64();
        for (const auto& s : slot) {
            if (s.out) { if (s.out->Dead()) return true; }
            else if (s.st == SlotState::Error && now >= s.retryAt) return true;
        }
        return false;
    }
};

AudioEngine::AudioEngine() : p_(new Impl) {}
AudioEngine::~AudioEngine() { Shutdown(); delete p_; }

void AudioEngine::SetEnabled(bool on) { p_->enabled = on; }
void AudioEngine::SetOutput(int slot, const std::wstring& id) {
    Impl::Slot& s = p_->slot[slot];
    if (s.want == id) return;
    s.want = id;
    s.bluetooth = false;
    s.retryAt = 0;                                   // a newly chosen device is tried at once
    s.refused = 0;
}
void AudioEngine::SetLatency(int slot, int offsetMs) {
    p_->slot[slot].offset = offsetMs;
    p_->ApplyDelays();
}
void AudioEngine::SetVolume(int slot, int percent) {
    p_->slot[slot].volume = percent;
    if (p_->slot[slot].out) p_->slot[slot].out->SetVolume(percent);
}
void AudioEngine::Sync() { p_->Sync(); }
void AudioEngine::Poll() { p_->Poll(); }
std::vector<std::wstring> AudioEngine::RecentEvents() const { return p_->events; }
bool AudioEngine::NeedsSync() { return p_->NeedsSync(); }

std::vector<std::wstring> AudioEngine::MutedDevices() const { return p_->muted; }
void AudioEngine::SetMutedDevices(const std::vector<std::wstring>& ids) { p_->muted = ids; }

EngineStatus AudioEngine::GetStatus() {
    EngineStatus s;
    s.enabled = p_->enabled;
    s.defaultMuted = !p_->handledDefault.empty() &&
                     std::find(p_->muted.begin(), p_->muted.end(), p_->handledDefault) != p_->muted.end();
    if (p_->cap) {
        s.mode = p_->cap->Mode();
        s.rate = p_->cap->Rate();
        s.capFrames = p_->cap->frames.load();
        s.capPeak = p_->cap->peak.load();
    }
    const ULONGLONG now = GetTickCount64();
    for (int i = 0; i < kMaxOutputs; ++i) {
        const Impl::Slot& slot = p_->slot[i];
        s.slot[i] = slot.st;
        s.delayMs[i] = slot.delay;
        s.clamped[i] = slot.clamped;
        s.errorTag[i] = L"";
        if (slot.st == SlotState::Error || slot.st == SlotState::BluetoothLimit) {
            s.retryMs[i] = slot.retryAt > now ? (unsigned)(slot.retryAt - now) : 0;
            s.error[i] = slot.fail.hr;
            s.errorTag[i] = slot.fail.tag;
            s.errorDetail[i] = slot.fail.detail;
        }
        if (slot.out) {
            s.outFrames[i] = slot.out->frames.load();
            s.underruns[i] = slot.out->underruns.load();
            s.outPeak[i] = slot.out->peak.load();
        }
    }
    return s;
}

void AudioEngine::Shutdown() {
    p_->Teardown();
    p_->enabled = false;
    for (auto& s : p_->slot) s.st = SlotState::Off;
    p_->defId.clear();
    p_->UpdateDefaultMute();                          // disabled: unmutes everything DualOut muted
}
