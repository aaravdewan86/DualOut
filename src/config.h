#pragma once
#include <string>
#include <vector>

#include "audio.h"      // kMaxOutputs

constexpr int kMinOutputs = 2;

// Persistent settings, stored as UTF-8 key=value lines in config.ini next to DualOut.exe.
struct Config {
    bool         enabled = false;
    int          count = kMinOutputs;                        // output slots shown and used (2..kMaxOutputs)
    std::wstring id[kMaxOutputs];                            // endpoint IDs (IMMDevice::GetId)
    std::wstring name[kMaxOutputs];                          // friendly names (when the device is absent)
    int          latency[kMaxOutputs] = {};                  // signed offset in ms, -500..500, 5 ms steps
    int          volume[kMaxOutputs];                        // percent, 100 unless set
    std::vector<std::wstring> muted;                         // devices DualOut muted and must unmute

    Config() { for (int& v : volume) v = 100; }
};

int  SnapLatency(int ms);               // clamp to -500..500 and snap to 5 ms
bool LoadConfig(Config& cfg);           // true: there is no file next to the exe yet, so write one
bool SaveConfig(const Config& cfg);     // false: the file could not be written

bool GetAutoStart();                    // HKCU\...\Run\DualOut present?
void SetAutoStart(bool on);             // writes the quoted exe path, or removes the value
void RepairAutoStart();                 // re-point a Run value whose exe no longer exists
