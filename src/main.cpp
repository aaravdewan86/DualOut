// DualOut - system tray utility that duplicates system audio to two to five playback endpoints.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <windowsx.h>
#include <commctrl.h>
#include <shellapi.h>

#include <algorithm>
#include <cwchar>
#include <string>
#include <vector>

#include "../res/resource.h"
#include "audio.h"
#include "config.h"

namespace {

const wchar_t kMainClass[]  = L"DualOut.TrayWindow";
const wchar_t kPopupClass[] = L"DualOut.Flyout";
const wchar_t kMutexName[]  = L"Local\\DualOut.SingleInstance";

const UINT WM_TRAY       = WM_APP + 1;   // tray icon callback
const UINT WM_DEVCHANGE  = WM_APP + 2;   // posted by DeviceWatcher
const UINT WM_SHOWFLYOUT = WM_APP + 3;   // posted by a second instance

const UINT_PTR TIMER_DEBOUNCE = 1;
const UINT_PTR TIMER_SYNC     = 2;

const UINT kTickMs        = 250;   // failed streams and due retries are noticed within this
const int  kFullSyncTicks = 16;    // full device reconcile every 4 s
const size_t kEventLines = 4;      // stream events shown under the status

struct SlotUi {
    HWND label = nullptr, combo = nullptr;
    HWND volCaption = nullptr, vol = nullptr, volText = nullptr;
    HWND delayCaption = nullptr, delay = nullptr, delayText = nullptr;
    std::vector<DeviceInfo> items;                   // combo contents; [0] is "(none)"
};

struct App {
    HINSTANCE hInst = nullptr;
    HWND  main = nullptr, popup = nullptr;
    HWND  countCaption = nullptr, countCombo = nullptr, defLabel = nullptr;
    HWND  btnStart = nullptr, btnMixer = nullptr, status = nullptr, events = nullptr;
    HWND  autoStart = nullptr;                       // "Start with Windows" checkbox
    bool  trayAdded = false, saveFailed = false;
    SlotUi ui[kMaxOutputs];
    HFONT font = nullptr;
    HICON icon = nullptr;
    UINT  taskbarCreated = 0;
    DWORD lastHideTick = 0;
    int   ticks = 0;

    Config cfg;
    std::vector<DeviceInfo> devices;                 // active endpoints
    AudioEngine engine;
    DeviceWatcher watcher;
} g;

int S(int v) { return MulDiv(v, (int)GetDpiForSystem(), 96); }

void SetTextIfChanged(HWND h, const std::wstring& text) {     // avoids flicker on timer refreshes
    std::vector<wchar_t> current(1024, L'\0');
    GetWindowTextW(h, current.data(), (int)current.size());
    if (text != current.data()) SetWindowTextW(h, text.c_str());
}

// ------------------------------------------------------------------ tray

void TrayFill(NOTIFYICONDATAW& n) {
    n = {};
    n.cbSize = sizeof(n);
    n.hWnd = g.main;
    n.uID = 1;
}

void TrayAdd() {
    NOTIFYICONDATAW n;
    TrayFill(n);
    n.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP | NIF_SHOWTIP;
    n.uCallbackMessage = WM_TRAY;
    n.hIcon = g.icon;
    wcscpy_s(n.szTip, g.cfg.enabled ? L"DualOut - on" : L"DualOut - off");
    // At sign-in the taskbar may not be ready: a failed add is tried again on the timer. A busy
    // shell can also report failure for an icon it did add, which modifying it reveals.
    g.trayAdded = Shell_NotifyIconW(NIM_ADD, &n) || Shell_NotifyIconW(NIM_MODIFY, &n);
    if (!g.trayAdded) return;
    n.uVersion = NOTIFYICON_VERSION_4;
    Shell_NotifyIconW(NIM_SETVERSION, &n);
}

void TrayUpdateTip() {
    NOTIFYICONDATAW n;
    TrayFill(n);
    n.uFlags = NIF_TIP | NIF_SHOWTIP;
    wcscpy_s(n.szTip, g.cfg.enabled ? L"DualOut - on" : L"DualOut - off");
    Shell_NotifyIconW(NIM_MODIFY, &n);
}

void TrayRemove() {
    NOTIFYICONDATAW n;
    TrayFill(n);
    Shell_NotifyIconW(NIM_DELETE, &n);
}

POINT TrayAnchor() {
    NOTIFYICONIDENTIFIER id = {};
    id.cbSize = sizeof(id);
    id.hWnd = g.main;
    id.uID = 1;
    RECT rc;
    POINT pt;
    if (SUCCEEDED(Shell_NotifyIconGetRect(&id, &rc))) {
        pt.x = (rc.left + rc.right) / 2;
        pt.y = (rc.top + rc.bottom) / 2;
    } else {
        GetCursorPos(&pt);
    }
    return pt;
}

// ---------------------------------------------------------------- engine

// Every change is written at once; a failure is shown in the popup rather than lost silently.
void Save() { g.saveFailed = !SaveConfig(g.cfg); }

// The list of muted devices is saved as it changes, so a crash cannot leave one muted for good.
void PersistMutes() {
    const std::vector<std::wstring> muted = g.engine.MutedDevices();
    if (muted == g.cfg.muted) return;
    g.cfg.muted = muted;
    Save();
}

void SyncEngine() {
    g.engine.Sync();
    PersistMutes();
}

void StopEngine() {
    g.engine.Shutdown();
    PersistMutes();
}

void ApplyToEngine() {
    g.engine.SetEnabled(g.cfg.enabled);
    for (int i = 0; i < kMaxOutputs; ++i) {
        g.engine.SetOutput(i, i < g.cfg.count ? g.cfg.id[i] : std::wstring());
        g.engine.SetLatency(i, g.cfg.latency[i]);
        g.engine.SetVolume(i, g.cfg.volume[i]);
    }
    SyncEngine();
}

// ------------------------------------------------------------ UI helpers

// e.g. "Out 2: retry in 1.5s (Initialize 0x8889000A)"
std::wstring SlotText(const EngineStatus& s, int i) {
    const std::wstring p = L"Out " + std::to_wstring(i + 1) + L": ";
    wchar_t hex[16] = L"";
    if (FAILED(s.error[i])) swprintf_s(hex, L"0x%08X", (unsigned)s.error[i]);

    switch (s.slot[i]) {
        case SlotState::Off:           return p + L"not set";
        case SlotState::Waiting:       return p + L"waiting for device";
        case SlotState::Active:
            if (s.clamped[i]) {
                for (int n = 0; n < kMaxOutputs; ++n)
                    if (s.slot[n] == SlotState::NativeDefault)
                        return p + L"active, can't play ahead of Out " + std::to_wstring(n + 1);
            }
            if (s.delayMs[i]) return p + L"active, delayed " + std::to_wstring(s.delayMs[i]) + L" ms";
            return p + L"active";
        case SlotState::NativeDefault: return p + L"Windows default, played by Windows";
        case SlotState::BluetoothLimit:
            return p + L"Windows limits simultaneous Bluetooth audio streams (" + hex +
                   (s.errorDetail[i].empty() ? L"" : L"; " + s.errorDetail[i]) + L")";
        case SlotState::Error:         break;
    }
    wchar_t when[32] = L"retrying";
    if (s.retryMs[i]) swprintf_s(when, L"retry in %.1fs", ((s.retryMs[i] + 99) / 100) / 10.0);
    std::wstring code = s.errorTag[i];
    if (hex[0]) code += (code.empty() ? L"" : L" ") + std::wstring(hex);
    if (!s.errorDetail[i].empty()) code += L"; " + s.errorDetail[i];
    return p + when + L" (" + code + L")";
}

std::wstring RoutingText() {
    if (!g.cfg.enabled) return L"Stopped.";
    bool any = false;
    for (int i = 0; i < g.cfg.count; ++i) any = any || !g.cfg.id[i].empty();
    if (!any) return L"Choose at least one output device.";
    const EngineStatus s = g.engine.GetStatus();
    std::wstring text;
    for (int i = 0; i < g.cfg.count; ++i)             // one line per output
        text += (i ? L"\r\n" : L"") + SlotText(s, i);
    return text;
}

std::wstring StatusText() {
    // e.g. the exe was put somewhere read-only, such as Program Files
    const std::wstring warning = g.saveFailed ? L"Can't save config.ini next to DualOut.exe.\r\n" : L"";
    return warning + RoutingText();
}

// The latest stream events, newest first, so that a dropout can be read off after the fact.
std::wstring EventsText() {
    const std::vector<std::wstring> events = g.engine.RecentEvents();
    std::wstring text = L"Recent events:";
    if (events.empty()) return text + L" none";
    const size_t shown = std::min<size_t>(events.size(), kEventLines);
    for (size_t i = 0; i < shown; ++i) text += L"\r\n" + events[events.size() - 1 - i];
    return text;
}

void SetDelayLabel(int slot, int ms) {
    const std::wstring sign = ms > 0 ? L"+" : L"";
    SetTextIfChanged(g.ui[slot].delayText, sign + std::to_wstring(ms) + L" ms");
}

// Shows which endpoint Windows plays to, and flags an output that is that endpoint.
void RefreshDefaultInfo() {
    const std::wstring def = GetDefaultRenderDeviceId();
    std::wstring name = L"(none)";
    for (const auto& d : g.devices)
        if (d.id == def) name = d.name;
    const bool muted = g.engine.GetStatus().defaultMuted;
    SetTextIfChanged(g.defLabel, (muted ? L"Windows default (muted): " : L"Windows default: ") + name);

    for (int i = 0; i < g.cfg.count; ++i) {
        const bool isDefault = !def.empty() && g.cfg.id[i] == def;
        std::wstring text = L"Output " + std::to_wstring(i + 1);
        if (isDefault) text += L"  -  Windows default, plays natively";
        SetTextIfChanged(g.ui[i].label, text);
        // DualOut does not render to the default device, so there is no stream of ours to scale.
        EnableWindow(g.ui[i].vol, !isDefault);
        SetTextIfChanged(g.ui[i].volText, isDefault ? L"Windows" : std::to_wstring(g.cfg.volume[i]) + L"%");
    }
}

void RefreshStatus() {
    RefreshDefaultInfo();
    SetTextIfChanged(g.status, StatusText());
    SetTextIfChanged(g.events, EventsText());
}

// The checkbox shows the Run key itself, not a remembered setting.
void ShowAutoStart() {
    SendMessageW(g.autoStart, BM_SETCHECK, GetAutoStart() ? BST_CHECKED : BST_UNCHECKED, 0);
}

void UpdateUi() {
    ShowAutoStart();
    SetTextIfChanged(g.btnStart, g.cfg.enabled ? L"Stop" : L"Start");
    SendMessageW(g.countCombo, CB_SETCURSEL, g.cfg.count - kMinOutputs, 0);
    for (int i = 0; i < kMaxOutputs; ++i) {
        SendMessageW(g.ui[i].delay, TBM_SETPOS, TRUE, g.cfg.latency[i] / 5);
        SetDelayLabel(i, g.cfg.latency[i]);
        SendMessageW(g.ui[i].vol, TBM_SETPOS, TRUE, g.cfg.volume[i]);
    }
    RefreshStatus();
    TrayUpdateTip();
}

void PopulateCombos() {
    g.devices.clear();
    EnumerateRenderDevices(g.devices);
    const std::wstring def = GetDefaultRenderDeviceId();
    for (int i = 0; i < kMaxOutputs; ++i) {
        SlotUi& u = g.ui[i];
        u.items.clear();
        u.items.push_back({L"", L"(none)", false});
        int sel = 0;
        for (const auto& d : g.devices) {
            if (d.id == g.cfg.id[i]) sel = (int)u.items.size();
            u.items.push_back(d);
        }
        const bool absent = !g.cfg.id[i].empty() && sel == 0;
        if (absent) {                                // e.g. still connecting after boot: keep it chosen
            sel = (int)u.items.size();
            u.items.push_back({g.cfg.id[i], g.cfg.name[i].empty() ? g.cfg.id[i] : g.cfg.name[i], false});
        }
        SendMessageW(u.combo, CB_RESETCONTENT, 0, 0);
        for (size_t n = 0; n < u.items.size(); ++n) {
            // Suffixes are display only; the saved device name stays clean.
            const DeviceInfo& it = u.items[n];
            std::wstring text = it.name;
            if (absent && (int)n == sel) text += L" (not connected)";
            else if (!def.empty() && it.id == def) text += L"  [default]";
            SendMessageW(u.combo, CB_ADDSTRING, 0, (LPARAM)text.c_str());
        }
        SendMessageW(u.combo, CB_SETCURSEL, sel, 0);
    }
}

void Place(HWND c, int x, int y, int w, int h) {
    SetWindowPos(c, nullptr, S(x), S(y), S(w), S(h), SWP_NOZORDER | SWP_NOACTIVATE);
}

// Arranges the popup for the chosen number of outputs: one column up to three, two columns beyond,
// so that it still fits on a small or highly scaled screen.
void LayoutPopup() {
    const int count = g.cfg.count;
    const int cols = count > 3 ? 2 : 1;
    const int rows = (count + cols - 1) / cols;
    const int colWidth = 338, blockHeight = 106, top = 58;
    const int width = cols * colWidth + 12;

    Place(g.countCaption, 12, 12, 110, 16);
    Place(g.countCombo, 126, 8, 56, 150);
    Place(g.autoStart, 200, 10, 140, 20);
    Place(g.defLabel, 12, 38, width - 24, 16);
    for (int i = 0; i < kMaxOutputs; ++i) {
        const SlotUi& u = g.ui[i];
        const int x = 12 + (i % cols) * colWidth, y = top + (i / cols) * blockHeight;
        Place(u.label, x, y, 326, 16);
        Place(u.combo, x, y + 17, 326, 220);
        Place(u.volCaption, x, y + 49, 46, 16);
        Place(u.vol, x + 46, y + 44, 220, 28);
        Place(u.volText, x + 272, y + 49, 56, 16);
        Place(u.delayCaption, x, y + 77, 46, 16);
        Place(u.delay, x + 46, y + 72, 220, 28);
        Place(u.delayText, x + 272, y + 77, 56, 16);
        for (HWND c : {u.label, u.combo, u.volCaption, u.vol, u.volText, u.delayCaption, u.delay, u.delayText})
            ShowWindow(c, i < count ? SW_SHOWNA : SW_HIDE);
    }
    const int y = top + rows * blockHeight;
    const int statusHeight = (cols == 1 ? count * 2 : count + 1) * 15 + 4;   // room for long messages
    Place(g.btnStart, 12, y + 2, 100, 26);
    Place(g.btnMixer, 122, y + 2, 150, 26);
    Place(g.status, 12, y + 36, width - 24, statusHeight);
    const int eventsTop = y + 36 + statusHeight + 4;
    const int eventsHeight = ((int)kEventLines + 1) * 15 + 4;
    Place(g.events, 12, eventsTop, width - 24, eventsHeight);

    const DWORD style = (DWORD)GetWindowLongPtrW(g.popup, GWL_STYLE);
    const DWORD ex = (DWORD)GetWindowLongPtrW(g.popup, GWL_EXSTYLE);
    RECT rc = {0, 0, S(width), S(eventsTop + eventsHeight + 8)};
    AdjustWindowRectEx(&rc, style & ~WS_VISIBLE, FALSE, ex);
    const int w = rc.right - rc.left, h = rc.bottom - rc.top;

    // An open popup keeps its bottom-right corner (next to the tray) and stays on screen.
    RECT old;
    GetWindowRect(g.popup, &old);
    MONITORINFO mi = {sizeof(mi)};
    GetMonitorInfoW(MonitorFromWindow(g.popup, MONITOR_DEFAULTTONEAREST), &mi);
    const int left = std::max<int>(mi.rcWork.left, std::min<int>(old.right - w, mi.rcWork.right - w));
    const int upper = std::max<int>(mi.rcWork.top, std::min<int>(old.bottom - h, mi.rcWork.bottom - h));
    SetWindowPos(g.popup, nullptr, left, upper, w, h, SWP_NOZORDER | SWP_NOACTIVATE);
    InvalidateRect(g.popup, nullptr, TRUE);
}

void HideFlyout() {
    if (g.popup && IsWindowVisible(g.popup)) {
        ShowWindow(g.popup, SW_HIDE);
        g.lastHideTick = GetTickCount();
    }
}

void ShowFlyout(POINT anchor) {
    PopulateCombos();
    UpdateUi();

    RECT wr;
    GetWindowRect(g.popup, &wr);
    int w = wr.right - wr.left, h = wr.bottom - wr.top;
    MONITORINFO mi = {sizeof(mi)};
    GetMonitorInfoW(MonitorFromPoint(anchor, MONITOR_DEFAULTTONEAREST), &mi);
    const RECT& wa = mi.rcWork;
    const int gap = S(8);
    int x, y;
    if (anchor.y >= wa.bottom) {                     // taskbar at the bottom
        x = anchor.x - w / 2;
        y = wa.bottom - h - gap;
    } else if (anchor.y < wa.top) {                  // taskbar at the top
        x = anchor.x - w / 2;
        y = wa.top + gap;
    } else if (anchor.x < wa.left) {                 // taskbar at the left
        x = wa.left + gap;
        y = anchor.y - h / 2;
    } else {                                         // taskbar at the right
        x = wa.right - w - gap;
        y = anchor.y - h / 2;
    }
    x = std::max<int>(wa.left + gap, std::min<int>(x, wa.right - w - gap));
    y = std::max<int>(wa.top + gap, std::min<int>(y, wa.bottom - h - gap));

    SetWindowPos(g.popup, HWND_TOPMOST, x, y, w, h, SWP_SHOWWINDOW);
    SetForegroundWindow(g.popup);
    SetFocus(g.ui[0].combo);
}

void ToggleFlyout(POINT anchor) {
    if (IsWindowVisible(g.popup)) { HideFlyout(); return; }
    if (GetTickCount() - g.lastHideTick < 250) return;   // this click is what just deactivated (hid) it
    ShowFlyout(anchor);
}

void ToggleAutoStart(bool on) {                      // applied to the registry at once
    SetAutoStart(on);
    ShowAutoStart();                                 // what the key now says, even if the write failed
    Save();
    RefreshStatus();
}

void SetEnabled(bool on) {
    g.cfg.enabled = on;
    Save();
    ApplyToEngine();
    UpdateUi();
}

void OnCountChange() {
    const int sel = (int)SendMessageW(g.countCombo, CB_GETCURSEL, 0, 0);
    if (sel < 0 || sel + kMinOutputs == g.cfg.count) return;
    g.cfg.count = sel + kMinOutputs;
    Save();
    LayoutPopup();
    ApplyToEngine();                                 // hidden outputs stop; their settings are kept
    UpdateUi();
}

void OnComboChange(int slot) {
    const SlotUi& u = g.ui[slot];
    int sel = (int)SendMessageW(u.combo, CB_GETCURSEL, 0, 0);
    if (sel < 0 || sel >= (int)u.items.size()) return;
    const DeviceInfo& d = u.items[sel];
    g.cfg.id[slot] = d.id;
    g.cfg.name[slot] = d.id.empty() ? L"" : d.name;
    Save();
    ApplyToEngine();
    UpdateUi();
}

void SetOffset(int slot, int ms) {
    SetDelayLabel(slot, ms);
    if (ms == g.cfg.latency[slot]) return;
    g.cfg.latency[slot] = ms;
    Save();
    g.engine.SetLatency(slot, ms);
    RefreshStatus();                                 // shows the resulting buffer delays
}

void OnDelayScroll(int slot, WPARAM wp) {
    int pos = (int)SendMessageW(g.ui[slot].delay, TBM_GETPOS, 0, 0);
    int ms = SnapLatency(pos * 5);
    if (LOWORD(wp) == TB_THUMBTRACK) SetDelayLabel(slot, ms);   // apply when the thumb is released
    else SetOffset(slot, ms);
}

void OnVolumeScroll(int slot, WPARAM wp) {
    const int percent = (int)SendMessageW(g.ui[slot].vol, TBM_GETPOS, 0, 0);
    g.cfg.volume[slot] = percent;                    // volume follows the thumb live
    g.engine.SetVolume(slot, percent);
    SetTextIfChanged(g.ui[slot].volText, std::to_wstring(percent) + L"%");
    if (LOWORD(wp) != TB_THUMBTRACK) Save();         // once the thumb is released, or per key/wheel step
}

// Double-clicking a Delay slider puts it back to 0 ms.
LRESULT CALLBACK DelayProc(HWND h, UINT m, WPARAM wp, LPARAM lp, UINT_PTR id, DWORD_PTR slot) {
    if (m == WM_LBUTTONDBLCLK) {
        SendMessageW(h, TBM_SETPOS, TRUE, 0);
        SetOffset((int)slot, 0);
        return 0;
    }
    if (m == WM_NCDESTROY) RemoveWindowSubclass(h, DelayProc, id);
    return DefSubclassProc(h, m, wp, lp);
}

void OpenMixer() {
    if ((INT_PTR)ShellExecuteW(nullptr, L"open", L"sndvol.exe", nullptr, nullptr, SW_SHOWNORMAL) <= 32)
        ShellExecuteW(nullptr, L"open", L"ms-settings:apps-volume", nullptr, nullptr, SW_SHOWNORMAL);
}

void DoExit() {
    KillTimer(g.main, TIMER_SYNC);
    KillTimer(g.main, TIMER_DEBOUNCE);
    g.watcher.Stop();
    StopEngine();
    Save();
    TrayRemove();
    DestroyWindow(g.main);
}

void ShowContextMenu(POINT pt) {
    HMENU m = CreatePopupMenu();
    AppendMenuW(m, MF_STRING | (g.cfg.enabled ? MF_CHECKED : 0), IDM_ENABLE, L"Enable Dual Audio");
    AppendMenuW(m, MF_STRING, IDM_CONFIG, L"Configure Outputs...");
    AppendMenuW(m, MF_STRING | (GetAutoStart() ? MF_CHECKED : 0), IDM_AUTOSTART, L"Start with Windows");
    AppendMenuW(m, MF_SEPARATOR, 0, nullptr);
    AppendMenuW(m, MF_STRING, IDM_EXIT, L"Exit");
    SetMenuDefaultItem(m, IDM_CONFIG, FALSE);

    SetForegroundWindow(g.main);                     // required so the menu closes when clicking elsewhere
    MONITORINFO mi = {sizeof(mi)};
    GetMonitorInfoW(MonitorFromPoint(pt, MONITOR_DEFAULTTONEAREST), &mi);
    UINT flags = TPM_RIGHTBUTTON | TPM_RETURNCMD | (pt.y >= mi.rcWork.bottom ? TPM_BOTTOMALIGN : TPM_TOPALIGN);
    int cmd = TrackPopupMenu(m, flags, pt.x, pt.y, 0, g.main, nullptr);
    PostMessageW(g.main, WM_NULL, 0, 0);
    DestroyMenu(m);

    switch (cmd) {
        case IDM_ENABLE:    SetEnabled(!g.cfg.enabled); break;
        case IDM_CONFIG:    ShowFlyout(pt); break;
        case IDM_AUTOSTART: ToggleAutoStart(!GetAutoStart()); break;
        case IDM_EXIT:      DoExit(); break;
    }
}

// --------------------------------------------------------- window procs

LRESULT CALLBACK PopupProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    switch (m) {
        case WM_ACTIVATE:
            if (LOWORD(wp) == WA_INACTIVE) {
                HWND other = (HWND)lp;                // ignore the combo box drop-down list
                if (other && (other == h || IsChild(h, other) || GetWindow(other, GW_OWNER) == h)) break;
                HideFlyout();
            }
            return 0;
        case WM_COMMAND: {
            const int id = LOWORD(wp), code = HIWORD(wp);
            if (id == IDCANCEL) { HideFlyout(); return 0; }
            if (id == IDOK) {                         // Enter on a focused push button
                HWND f = GetFocus();
                if (f == g.btnStart || f == g.btnMixer || f == g.autoStart) SendMessageW(f, BM_CLICK, 0, 0);
                return 0;
            }
            if (id == IDC_STARTSTOP && code == BN_CLICKED) SetEnabled(!g.cfg.enabled);
            else if (id == IDC_AUTOSTART && code == BN_CLICKED)
                ToggleAutoStart(SendMessageW(g.autoStart, BM_GETCHECK, 0, 0) == BST_CHECKED);
            else if (id == IDC_MIXER && code == BN_CLICKED) OpenMixer();
            else if (id == IDC_COUNT && code == CBN_SELCHANGE) OnCountChange();
            else if (code == CBN_SELCHANGE) {
                for (int i = 0; i < kMaxOutputs; ++i)
                    if ((HWND)lp == g.ui[i].combo) OnComboChange(i);
            }
            return 0;
        }
        case WM_HSCROLL:
            for (int i = 0; i < kMaxOutputs; ++i) {
                if ((HWND)lp == g.ui[i].delay) OnDelayScroll(i, wp);
                else if ((HWND)lp == g.ui[i].vol) OnVolumeScroll(i, wp);
            }
            return 0;
        case WM_CLOSE:
            HideFlyout();
            return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

LRESULT CALLBACK MainProc(HWND h, UINT m, WPARAM wp, LPARAM lp) {
    if (m == g.taskbarCreated) {                     // explorer.exe restarted
        TrayAdd();
        return 0;
    }
    switch (m) {
        case WM_TRAY:
            switch (LOWORD(lp)) {
                case NIN_SELECT:
                case NIN_KEYSELECT: {
                    POINT pt = {GET_X_LPARAM(wp), GET_Y_LPARAM(wp)};
                    ToggleFlyout(pt);
                    break;
                }
                case WM_CONTEXTMENU: {
                    POINT pt = {GET_X_LPARAM(wp), GET_Y_LPARAM(wp)};
                    ShowContextMenu(pt);
                    break;
                }
            }
            return 0;
        case WM_SHOWFLYOUT:
            if (!IsWindowVisible(g.popup)) ShowFlyout(TrayAnchor());
            else SetForegroundWindow(g.popup);
            return 0;
        case WM_DEVCHANGE:
            SetTimer(h, TIMER_DEBOUNCE, 700, nullptr);   // device events arrive in bursts
            return 0;
        case WM_TIMER:
            if (wp == TIMER_DEBOUNCE) {
                KillTimer(h, TIMER_DEBOUNCE);
                if (IsWindowVisible(g.popup)) PopulateCombos();
                SyncEngine();
                UpdateUi();
            } else if (wp == TIMER_SYNC) {
                if (!g.trayAdded) TrayAdd();
                g.engine.Poll();                         // events are logged with the popup closed too
                if (g.engine.NeedsSync() || ++g.ticks >= kFullSyncTicks) {
                    g.ticks = 0;
                    SyncEngine();                        // the engine enforces the retry cooldown
                }
                if (IsWindowVisible(g.popup)) RefreshStatus();
            }
            return 0;
        case WM_ENDSESSION:
            if (wp) { StopEngine(); Save(); TrayRemove(); }   // Windows is signing out or restarting
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(h, m, wp, lp);
}

// ------------------------------------------------------------- creation

HWND MakeChild(const wchar_t* cls, const wchar_t* text, DWORD style, int id) {
    HWND c = CreateWindowExW(0, cls, text, WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0,
                             g.popup, (HMENU)(INT_PTR)id, g.hInst, nullptr);
    SendMessageW(c, WM_SETFONT, (WPARAM)g.font, TRUE);
    return c;
}

bool CreatePopup() {
    NONCLIENTMETRICSW ncm = {sizeof(ncm)};
    SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0);
    g.font = CreateFontIndirectW(&ncm.lfMessageFont);

    const DWORD style = WS_POPUP | WS_BORDER | WS_CLIPCHILDREN;
    const DWORD ex = WS_EX_TOOLWINDOW | WS_EX_TOPMOST;
    g.popup = CreateWindowExW(ex, kPopupClass, L"DualOut", style, 0, 0, 0, 0, nullptr, nullptr, g.hInst, nullptr);
    if (!g.popup) return false;

    const DWORD cbStyle = CBS_DROPDOWNLIST | WS_VSCROLL | WS_TABSTOP;
    const DWORD tbStyle = TBS_HORZ | TBS_AUTOTICKS | WS_TABSTOP;

    g.countCaption = MakeChild(L"STATIC", L"Number of outputs", SS_LEFT, IDC_CAPTION);
    g.countCombo = MakeChild(L"COMBOBOX", L"", cbStyle, IDC_COUNT);
    for (int n = kMinOutputs; n <= kMaxOutputs; ++n)
        SendMessageW(g.countCombo, CB_ADDSTRING, 0, (LPARAM)std::to_wstring(n).c_str());
    g.autoStart = MakeChild(L"BUTTON", L"Start with Windows", BS_AUTOCHECKBOX | WS_TABSTOP, IDC_AUTOSTART);
    g.defLabel = MakeChild(L"STATIC", L"", SS_LEFT | SS_NOPREFIX | SS_ENDELLIPSIS, IDC_DEFAULT);

    for (int i = 0; i < kMaxOutputs; ++i) {           // creation order is the tab order
        SlotUi& u = g.ui[i];
        const int base = IDC_SLOT + i * 10;
        u.label = MakeChild(L"STATIC", L"", SS_LEFT, base + IDC_PART_LABEL);
        u.combo = MakeChild(L"COMBOBOX", L"", cbStyle, base + IDC_PART_COMBO);

        u.volCaption = MakeChild(L"STATIC", L"Volume", SS_LEFT, IDC_CAPTION);
        u.vol = MakeChild(TRACKBAR_CLASSW, L"", tbStyle, base + IDC_PART_VOL);
        u.volText = MakeChild(L"STATIC", L"100%", SS_LEFT, base + IDC_PART_VOLTXT);
        SendMessageW(u.vol, TBM_SETRANGE, TRUE, MAKELONG(0, 100));
        SendMessageW(u.vol, TBM_SETTICFREQ, 25, 0);
        SendMessageW(u.vol, TBM_SETPAGESIZE, 0, 10);
        SendMessageW(u.vol, TBM_SETLINESIZE, 0, 1);

        u.delayCaption = MakeChild(L"STATIC", L"Delay", SS_LEFT, IDC_CAPTION);
        u.delay = MakeChild(TRACKBAR_CLASSW, L"", tbStyle, base + IDC_PART_DELAY);
        u.delayText = MakeChild(L"STATIC", L"0 ms", SS_LEFT, base + IDC_PART_DLYTXT);
        SendMessageW(u.delay, TBM_SETRANGEMIN, FALSE, -100);            // x 5 ms = -500..+500 ms
        SendMessageW(u.delay, TBM_SETRANGEMAX, TRUE, 100);
        SendMessageW(u.delay, TBM_SETTICFREQ, 50, 0);
        SendMessageW(u.delay, TBM_SETPAGESIZE, 0, 2);
        SendMessageW(u.delay, TBM_SETLINESIZE, 0, 1);
        // The trackbar class does not ask for double-clicks; without this style none are sent.
        SetClassLongPtrW(u.delay, GCL_STYLE, GetClassLongPtrW(u.delay, GCL_STYLE) | CS_DBLCLKS);
        SetWindowSubclass(u.delay, DelayProc, 1, (DWORD_PTR)i);
    }
    g.btnStart = MakeChild(L"BUTTON", L"Start", BS_PUSHBUTTON | WS_TABSTOP, IDC_STARTSTOP);
    g.btnMixer = MakeChild(L"BUTTON", L"Open Volume Mixer", BS_PUSHBUTTON | WS_TABSTOP, IDC_MIXER);
    g.status   = MakeChild(L"STATIC", L"", SS_LEFT | SS_NOPREFIX, IDC_STATUS);
    g.events   = MakeChild(L"STATIC", L"", SS_LEFTNOWORDWRAP | SS_NOPREFIX, IDC_EVENTS);
    return true;
}

bool RegisterClasses() {
    WNDCLASSEXW wc = {sizeof(wc)};
    wc.hInstance = g.hInst;
    wc.hIcon = g.icon;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);

    wc.lpfnWndProc = MainProc;
    wc.lpszClassName = kMainClass;
    if (!RegisterClassExW(&wc)) return false;

    wc.lpfnWndProc = PopupProc;
    wc.lpszClassName = kPopupClass;
    wc.hbrBackground = (HBRUSH)(COLOR_BTNFACE + 1);
    return RegisterClassExW(&wc) != 0;
}

// Headless diagnostic: capture + render for 12 s and write a log to %TEMP%\DualOut-selftest.txt.
// --selftest uses the first two devices; --selftest=2,0,4 picks up to five by position in the list.
// Like the app, it mutes the default device while streaming (unless picked) and restores it.
int SelfTest(const wchar_t* args) {
    std::wstring out;
    std::vector<int> pick;
    if (const wchar_t* p = wcsstr(args, L"--selftest=")) {
        p += wcslen(L"--selftest=");
        while ((int)pick.size() < kMaxOutputs) {
            wchar_t* end = nullptr;
            const long v = wcstol(p, &end, 10);
            if (end == p) break;
            pick.push_back((int)v);
            if (*end != L',') break;
            p = end + 1;
        }
    }
    if (pick.empty()) pick = {0, 1};
    const int count = (int)pick.size();

    std::vector<DeviceInfo> devs;
    EnumerateRenderDevices(devs);
    const std::wstring def = GetDefaultRenderDeviceId();
    out += L"devices: " + std::to_wstring(devs.size()) + L"\r\n";
    for (const auto& d : devs)
        out += L"  " + d.name + (d.bluetooth ? L"  [bluetooth]" : L"") + (d.id == def ? L"  [default]" : L"") + L"\r\n";
    out += L"default muted before=" + std::to_wstring(IsEndpointMuted(def)) + L"\r\n";
    if (!devs.empty()) {
        AudioEngine e;
        e.SetEnabled(true);
        for (int i = 0; i < count; ++i) {
            const int n = std::max(0, std::min(pick[i], (int)devs.size() - 1));
            e.SetOutput(i, devs[n].id);
            out += L"Out " + std::to_wstring(i + 1) + L" -> " + devs[n].name + L"\r\n";
        }
        e.SetLatency(0, -200);                           // signed offsets -> delays 0 / 300 ms
        e.SetLatency(1, 100);
        e.SetVolume(1, 50);                              // squared taper: peak about 1/4 of Out 1
        const ULONGLONG t0 = GetTickCount64();
        auto log = [&](const wchar_t* why) {
            const EngineStatus st = e.GetStatus();
            out += L"t=" + std::to_wstring(GetTickCount64() - t0) + L"ms " + why + L" | default muted=" +
                   std::to_wstring(IsEndpointMuted(def));
            for (int i = 0; i < count; ++i)
                out += L" | " + SlotText(st, i) + L" [" + std::to_wstring(st.outFrames[i]) + L"]";
            out += L"\r\n";
        };
        e.Sync();
        log(L"start");
        for (int i = 0; i < 48; ++i) {                   // same 250 ms tick as the tray app
            Sleep(kTickMs);
            e.Poll();
            if (e.NeedsSync()) { e.Sync(); log(L"reap/retry"); }
            else if (i % kFullSyncTicks == kFullSyncTicks - 1) { e.Sync(); log(L"full sync"); }
        }
        const EngineStatus s = e.GetStatus();
        out += L"mode=" + std::to_wstring((int)s.mode) + L" rate=" + std::to_wstring(s.rate) +
               L" capFrames=" + std::to_wstring(s.capFrames) + L" peak=" + std::to_wstring(s.capPeak) + L"\r\n";
        for (int i = 0; i < count; ++i)
            out += L"slot" + std::to_wstring(i) + L" state=" + std::to_wstring((int)s.slot[i]) +
                   L" outFrames=" + std::to_wstring(s.outFrames[i]) + L" underruns=" + std::to_wstring(s.underruns[i]) +
                   L" outPeak=" + std::to_wstring(s.outPeak[i]) + L"\r\n";
        e.Poll();
        for (const auto& line : e.RecentEvents()) out += L"event " + line + L"\r\n";
        e.Shutdown();
        out += L"default muted after stop=" + std::to_wstring(IsEndpointMuted(def)) + L"\r\n";
    }
    wchar_t tmp[MAX_PATH];
    GetTempPathW(MAX_PATH, tmp);
    std::wstring path = std::wstring(tmp) + L"DualOut-selftest.txt";
    HANDLE f = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (f != INVALID_HANDLE_VALUE) {
        const WORD bom = 0xFEFF;
        DWORD n;
        WriteFile(f, &bom, 2, &n, nullptr);
        WriteFile(f, out.c_str(), (DWORD)(out.size() * sizeof(wchar_t)), &n, nullptr);
        CloseHandle(f);
    }
    return 0;
}

}  // namespace

int WINAPI wWinMain(HINSTANCE hInst, HINSTANCE, PWSTR cmdLine, int) {
    g.hInst = hInst;

    if (wcsstr(cmdLine, L"--selftest")) {            // diagnostic: runs beside a resident copy
        CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
        const int rc = SelfTest(cmdLine);
        CoUninitialize();
        return rc;
    }

    HANDLE mutex = CreateMutexW(nullptr, FALSE, kMutexName);
    if (GetLastError() == ERROR_ALREADY_EXISTS) {    // already running: just show its flyout
        HWND other = FindWindowW(kMainClass, nullptr);
        if (other) {
            DWORD pid = 0;
            GetWindowThreadProcessId(other, &pid);
            AllowSetForegroundWindow(pid);
            PostMessageW(other, WM_SHOWFLYOUT, 0, 0);
        }
        if (mutex) CloseHandle(mutex);
        return 0;
    }

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    INITCOMMONCONTROLSEX icc = {sizeof(icc), ICC_BAR_CLASSES | ICC_STANDARD_CLASSES};
    InitCommonControlsEx(&icc);

    g.icon = (HICON)LoadImageW(hInst, MAKEINTRESOURCEW(IDI_APP), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                               GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR);
    g.taskbarCreated = RegisterWindowMessageW(L"TaskbarCreated");
    if (!RegisterClasses()) return 1;

    // Hidden top-level tool window: owns the tray icon and receives the TaskbarCreated broadcast.
    g.main = CreateWindowExW(WS_EX_TOOLWINDOW, kMainClass, L"DualOut", WS_POPUP, 0, 0, 0, 0, nullptr, nullptr, hInst, nullptr);
    if (!g.main || !CreatePopup()) return 1;

    const bool noFile = LoadConfig(g.cfg);
    RepairAutoStart();
    if (noFile) Save();                              // first run here, or imported from %AppData%
    g.engine.SetMutedDevices(g.cfg.muted);           // left over from a crash: the first sync unmutes
    LayoutPopup();
    PopulateCombos();
    UpdateUi();
    TrayAdd();

    g.watcher.Start(g.main, WM_DEVCHANGE);
    ApplyToEngine();                                 // resumes routing from saved config if devices are present
    UpdateUi();
    SetTimer(g.main, TIMER_SYNC, kTickMs, nullptr);

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        if (g.popup && IsWindowVisible(g.popup) && IsDialogMessageW(g.popup, &msg)) continue;
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    StopEngine();
    CoUninitialize();
    if (mutex) CloseHandle(mutex);
    return (int)msg.wParam;
}
