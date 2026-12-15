#pragma once
#include <windows.h>
#include <string>
#include <vector>

constexpr int kMaxOutputs = 6;

struct DeviceInfo {
    std::wstring id;
    std::wstring name;
    bool         bluetooth = false;
};

// Active (DEVICE_STATE_ACTIVE) eRender endpoints with PKEY_Device_FriendlyName names.
bool         EnumerateRenderDevices(std::vector<DeviceInfo>& out);
std::wstring GetDefaultRenderDeviceId();
bool         IsEndpointMuted(const std::wstring& endpointId);

// Watches IMMNotificationClient events and posts `msg` to `notifyWnd` (no payload).
class DeviceWatcher {
public:
    DeviceWatcher();
    ~DeviceWatcher();
    bool Start(HWND notifyWnd, UINT msg);
    void Stop();
private:
    struct Impl;
    Impl* p_;
};

enum class SlotState   { Off, Waiting, Active, NativeDefault, Error, BluetoothLimit };
enum class CaptureMode { None, Process, Endpoint };

struct EngineStatus {
    bool               enabled = false;
    CaptureMode        mode = CaptureMode::None;
    unsigned           rate = 0;
    bool               defaultMuted = false;             // DualOut is holding the default device muted
    unsigned long long capFrames = 0;
    float              capPeak = 0.f;

    SlotState          slot[kMaxOutputs] = {};           // value-initialised: Off
    unsigned long long outFrames[kMaxOutputs] = {};
    unsigned           underruns[kMaxOutputs] = {};
    int                delayMs[kMaxOutputs] = {};        // buffer delay derived from the signed offsets
    bool               clamped[kMaxOutputs] = {};        // asked to play before the native output
    float              outPeak[kMaxOutputs] = {};        // highest sample written, after volume
    // Filled for SlotState::Error and SlotState::BluetoothLimit:
    unsigned           retryMs[kMaxOutputs] = {};        // time left before the next reopen attempt
    HRESULT            error[kMaxOutputs] = {};          // S_OK when errorTag says it all
    const wchar_t*     errorTag[kMaxOutputs] = {};       // failing step, e.g. L"Initialize"
    std::wstring       errorDetail[kMaxOutputs];         // the endpoint's mix format, when known
};

// Loopback capture -> per-output delay FIFO -> resample/convert -> WASAPI render.
// All methods must be called from one thread (the UI thread, COM initialised).
class AudioEngine {
public:
    AudioEngine();
    ~AudioEngine();

    void SetEnabled(bool on);
    void SetOutput(int slot, const std::wstring& endpointId);   // empty: unused slot
    void SetLatency(int slot, int offsetMs);     // -500..500, relative to the other outputs
    void SetVolume(int slot, int percent);       // 0..100, applied to DualOut's own stream
    void Sync();
    void Poll();                                        // adds what the audio threads noticed to the log
    std::vector<std::wstring> RecentEvents() const;     // "HH:MM:SS ..." lines, oldest first                                 // reconcile threads with the present devices
    bool NeedsSync();                            // cheap: a stream died or a retry is due
    EngineStatus GetStatus();
    void Shutdown();                             // stops streams and unmutes what was muted

    // Endpoints DualOut muted and still has to unmute. Persist it, and hand it back after a crash.
    std::vector<std::wstring> MutedDevices() const;
    void SetMutedDevices(const std::vector<std::wstring>& ids);

private:
    struct Impl;
    Impl* p_;
    AudioEngine(const AudioEngine&) = delete;
    AudioEngine& operator=(const AudioEngine&) = delete;
};
