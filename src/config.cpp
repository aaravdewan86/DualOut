#include "config.h"

#include <windows.h>
#include <cstdlib>
#include <map>
#include <vector>

namespace {

const wchar_t* kRunKey  = L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
const wchar_t* kRunName = L"DualOut";

// Set when config.ini exists but could not be read: it is copied aside before it is replaced.
bool g_unread = false;

std::wstring ExePath() {
    std::vector<wchar_t> buf(MAX_PATH);
    for (;;) {
        const DWORD n = GetModuleFileNameW(nullptr, buf.data(), (DWORD)buf.size());
        if (n == 0) return L"";
        if (n < buf.size()) return std::wstring(buf.data(), n);
        buf.resize(buf.size() * 2);                  // truncated: a long path
    }
}

// Always next to the exe, whatever the working directory is (at sign-in it is System32).
std::wstring ConfigPath() {
    const std::wstring exe = ExePath();
    return exe.substr(0, exe.find_last_of(L'\\') + 1) + L"config.ini";
}

// Where versions before this one kept the file; read once if there is none next to the exe.
std::wstring OldConfigPath() {
    wchar_t buf[MAX_PATH];
    const DWORD n = GetEnvironmentVariableW(L"APPDATA", buf, MAX_PATH);
    return n > 0 && n < MAX_PATH ? std::wstring(buf) + L"\\DualOut\\config.ini" : std::wstring();
}

enum class ReadResult { Ok, Missing, Failed };

// Reads UTF-8 (with or without BOM), or UTF-16 with a BOM as older versions wrote it.
ReadResult ReadText(const std::wstring& path, std::wstring& text) {
    text.clear();
    if (path.empty()) return ReadResult::Missing;
    for (int attempt = 0; attempt < 10; ++attempt) {
        if (attempt) Sleep(100);                     // e.g. a scanner has it open just after boot
        HANDLE h = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
        if (h == INVALID_HANDLE_VALUE) {
            const DWORD e = GetLastError();
            if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) return ReadResult::Missing;
            continue;
        }
        std::vector<char> bytes(64 * 1024);
        DWORD got = 0;
        const BOOL ok = ReadFile(h, bytes.data(), (DWORD)bytes.size(), &got, nullptr);
        CloseHandle(h);
        if (!ok) continue;

        const unsigned char* b = reinterpret_cast<const unsigned char*>(bytes.data());
        if (got >= 2 && b[0] == 0xFF && b[1] == 0xFE) {
            text.assign(reinterpret_cast<const wchar_t*>(bytes.data() + 2), (got - 2) / sizeof(wchar_t));
        } else {
            const int skip = got >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF ? 3 : 0;
            const int len = (int)got - skip;
            if (len > 0) {
                text.resize((size_t)len);            // UTF-16 never needs more units than UTF-8 bytes
                text.resize((size_t)MultiByteToWideChar(CP_UTF8, 0, bytes.data() + skip, len, &text[0], len));
            }
        }
        return ReadResult::Ok;
    }
    return ReadResult::Failed;
}

using Values = std::map<std::wstring, std::wstring>;

// key=value lines; section headers and lines starting with ';' or '#' are ignored.
Values Parse(const std::wstring& text) {
    Values v;
    for (size_t start = 0; start < text.size();) {
        size_t end = text.find(L'\n', start);
        if (end == std::wstring::npos) end = text.size();
        std::wstring line = text.substr(start, end - start);
        start = end + 1;
        while (!line.empty() && (line.back() == L'\r' || line.back() == L' ' || line.back() == L'\t')) line.pop_back();
        const size_t eq = line.find(L'=');
        if (line.empty() || line[0] == L';' || line[0] == L'#' || line[0] == L'[' || eq == std::wstring::npos) continue;
        v[line.substr(0, eq)] = line.substr(eq + 1);
    }
    return v;
}

std::wstring Str(const Values& v, const std::wstring& key) {
    const auto it = v.find(key);
    return it == v.end() ? std::wstring() : it->second;
}

int Int(const Values& v, const std::wstring& key, int fallback) {
    const std::wstring s = Str(v, key);
    return s.empty() ? fallback : _wtoi(s.c_str());
}

int Clamp(int x, int low, int high) { return x < low ? low : x > high ? high : x; }

}  // namespace

int SnapLatency(int ms) {
    if (ms < -500) ms = -500;
    if (ms > 500) ms = 500;
    return ((ms + (ms < 0 ? -2 : 2)) / 5) * 5;
}

bool LoadConfig(Config& cfg) {
    std::wstring text;
    const ReadResult own = ReadText(ConfigPath(), text);
    g_unread = own == ReadResult::Failed;
    if (own == ReadResult::Missing) ReadText(OldConfigPath(), text);

    const Values v = Parse(text);
    cfg.enabled = Int(v, L"Enabled", 0) != 0;
    cfg.count = Clamp(Int(v, L"OutputCount", kMinOutputs), kMinOutputs, kMaxOutputs);
    for (int i = 0; i < kMaxOutputs; ++i) {
        const std::wstring p = L"Output" + std::to_wstring(i + 1);
        cfg.id[i]      = Str(v, p + L"Id");
        cfg.name[i]    = Str(v, p + L"Name");
        cfg.latency[i] = SnapLatency(Int(v, p + L"LatencyMs", 0));
        cfg.volume[i]  = Clamp(Int(v, p + L"Volume", 100), 0, 100);
    }
    cfg.muted.clear();                                   // ';'-separated endpoint IDs
    const std::wstring list = Str(v, L"MutedByDualOut");
    for (size_t start = 0; start < list.size();) {
        size_t end = list.find(L';', start);
        if (end == std::wstring::npos) end = list.size();
        if (end > start) cfg.muted.push_back(list.substr(start, end - start));
        start = end + 1;
    }
    return own == ReadResult::Missing;
}

bool SaveConfig(const Config& cfg) {
    std::wstring text = L"[DualOut]\r\n";
    auto line = [&](const std::wstring& key, const std::wstring& value) { text += key + L"=" + value + L"\r\n"; };
    line(L"Enabled", cfg.enabled ? L"1" : L"0");
    line(L"StartWithWindows", GetAutoStart() ? L"1" : L"0");     // a record; the Run key decides
    line(L"OutputCount", std::to_wstring(cfg.count));
    for (int i = 0; i < kMaxOutputs; ++i) {
        const std::wstring p = L"Output" + std::to_wstring(i + 1);
        line(p + L"Id", cfg.id[i]);
        line(p + L"Name", cfg.name[i]);
        line(p + L"LatencyMs", std::to_wstring(cfg.latency[i]));
        line(p + L"Volume", std::to_wstring(cfg.volume[i]));
    }
    std::wstring list;
    for (const auto& id : cfg.muted) list += (list.empty() ? L"" : L";") + id;
    line(L"MutedByDualOut", list);

    const int len = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), nullptr, 0, nullptr, nullptr);
    std::vector<char> bytes((size_t)len);
    WideCharToMultiByte(CP_UTF8, 0, text.c_str(), (int)text.size(), bytes.data(), len, nullptr, nullptr);

    // Written beside the file and renamed over it, so a shutdown or power cut cannot leave half a file.
    const std::wstring path = ConfigPath(), temp = path + L".tmp";
    HANDLE h = CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    DWORD written = 0;
    const bool ok = WriteFile(h, bytes.data(), (DWORD)bytes.size(), &written, nullptr) &&
                    written == bytes.size() && FlushFileBuffers(h);
    CloseHandle(h);
    if (ok) {
        if (g_unread && CopyFileW(path.c_str(), (path + L".bak").c_str(), FALSE)) g_unread = false;
        for (int attempt = 0; attempt < 5; ++attempt) {
            if (attempt) Sleep(50);
            if (MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
                return true;
        }
    }
    DeleteFileW(temp.c_str());
    return false;
}

bool GetAutoStart() {
    return RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunName, RRF_RT_ANY, nullptr, nullptr, nullptr) == ERROR_SUCCESS;
}

void SetAutoStart(bool on) {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS)
        return;
    const std::wstring exe = ExePath();
    if (on && !exe.empty()) {
        const std::wstring cmd = L"\"" + exe + L"\"";
        RegSetValueExW(key, kRunName, 0, REG_SZ, (const BYTE*)cmd.c_str(),
                       (DWORD)((cmd.size() + 1) * sizeof(wchar_t)));
    } else if (!on) {
        RegDeleteValueW(key, kRunName);
    }
    RegCloseKey(key);
}

// A registered exe that has since been moved or renamed would silently not start: point to this one.
void RepairAutoStart() {
    std::vector<wchar_t> buf(2048);
    DWORD size = (DWORD)(buf.size() * sizeof(wchar_t));
    if (RegGetValueW(HKEY_CURRENT_USER, kRunKey, kRunName, RRF_RT_REG_SZ, nullptr, buf.data(), &size) != ERROR_SUCCESS)
        return;
    std::wstring path = buf.data();
    if (!path.empty() && path[0] == L'"') path = path.substr(1, path.find(L'"', 1) - 1);
    if (GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES) return;
    const DWORD e = GetLastError();
    if (e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND) SetAutoStart(true);
}
