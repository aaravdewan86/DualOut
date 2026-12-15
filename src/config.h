#pragma once
#include <string>
#include <vector>

#include "audio.h"      // kMaxOutputs

constexpr int kMinOutputs = 2;

// Persistent settings, stored as UTF-8 key=value lines in config.ini next to DualOut.exe.
struct Config {
    bool         enabled = false;
    int          count = kMinOutputs;                        // output slots shown and used (2..5)
    std::wstring id[kMaxOutputs];                            // endpoint IDs (IMMDevice::GetId)
    std::wstring name[kMaxOutputs];                          // friendly names (when the device is absent)
    int          latency[kMaxOutputs] = {0, 0, 0, 0, 0};     // signed offset in ms, -500..500, 5 ms steps
    int          volume[kMaxOutputs] = {100, 100, 100, 100, 100};   // percent
    std::vector<std::wstring> muted;                         // devices DualOut muted and must unmute
};

int  SnapLatency(int ms);               // clamp to -500..500 and snap to 5 ms
bool LoadConfig(Config& cfg);           // true: there is no file next to the exe yet, so write one
bool SaveConfig(const Config& cfg);     // false: the file could not be written

bool GetAutoStart();                    // HKCU\...\Run\DualOut present?
void SetAutoStart(bool on);             // writes the quoted exe path, or removes the value
void RepairAutoStart();                 // re-point a Run value whose exe no longer exists
