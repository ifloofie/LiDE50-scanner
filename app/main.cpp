// LiDE50 Scan - portable scanning application for the Canon CanoScan LiDE 50
// on 64-bit Windows 10/11. The scanner driver is built into this executable.
// The interface is drawn with Direct2D in a "liquid glass" style with light
// and dark themes.
//
// Licensed GPL-2.0-or-later (it contains code from SANE's genesys backend).
// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 the LiDE50 Scan contributors

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <windows.h>
#include <windowsx.h>
#include <commdlg.h>
#include <dbt.h>
#include <shellapi.h>
#include <shlobj.h>
#include <shobjidl.h>
#include <initguid.h>
#include <usbiodef.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "../core/include/lide50_diag.h"
#include "image.h"
#include "log.h"
#include "problems.h"
#include "process.h"
#include "progress.h"
#include "scanner_engine.h"
#include "sysdll.h"
#include "ui/gfx.h"
#include "ui/ui.h"
#include "winusb_setup.h"
#include "writers.h"

extern "C" void lide50_set_usb_trace(int on);

namespace {

const wchar_t kAppName[] = L"LiDE50 Scan";
const wchar_t kMainClass[] = L"LiDE50ScanGlass";

enum : UINT {
    WM_ENGINE = WM_APP + 1,      // wParam = EngineEvent, lParam = std::string*
    WM_SETUP_DONE = WM_APP + 2,  // lParam = TaskResult*
    WM_SAVE_DONE = WM_APP + 3,   // lParam = TaskResult*
};

// result of a background task (saving, access setup)
struct TaskResult {
    bool ok = false;
    std::wstring message;   // shown on success
    Problem problem;        // shown on failure
};

enum : int { ID_PREVIEW = 100, ID_SCAN, ID_SAVE_PAGE, ID_SAVE_ALL, ID_SHOWGLASS };
enum : UINT_PTR { TIMER_FRAME = 1, TIMER_LIVE = 2, TIMER_USBCHECK = 3 };

const int kResolutions[] = {75, 150, 200, 300, 600, 1200, 2400};
const int kResCount = static_cast<int>(sizeof(kResolutions) / sizeof(kResolutions[0]));

struct AreaPreset { const wchar_t* name; double w, h; };
const AreaPreset kAreas[] = {
    {L"Entire glass", 0, 0},
    {L"Custom selection", -1, -1},
    {L"A4", 210, 297},
    {L"US Letter", 215.9, 279.4},
    {L"A5", 148, 210},
    {L"Photo 6 × 4 in", 152.4, 101.6},
    {L"Photo 4 × 6 in", 101.6, 152.4},
    {L"Photo 7 × 5 in", 177.8, 127},
    {L"Photo 5 × 7 in", 127, 177.8},
    {L"Business card", 85, 55},
};
const int kAreaCount = static_cast<int>(sizeof(kAreas) / sizeof(kAreas[0]));
const int kAreaGlass = 0, kAreaCustom = 1;

const std::vector<std::wstring> kFormatNames = {L"PDF document", L"Word document", L"PNG image",
                                                 L"JPEG image", L"TIFF image", L"Bitmap image"};

// ------------------------------------------------------------------- state

struct Page {
    Image raw;              // full resolution as scanned
    Image small;            // downscaled copy of raw (cached)
    Image display;          // adjusted, downscaled for the screen
    Image thumb;            // small copy of display for the list
    Adjustments adj, display_adj;
    bool display_valid = false;
    unsigned version = 0;
    int number = 0;
    double born = 0;
    GpuImage gi_display, gi_thumb;
};

struct RectMM { double l = 0, t = 0, r = 0, b = 0; };

enum class View { Glass, Page, Scanning };
enum class ScannerUi { Searching, NotFound, NeedsSetup, Connecting, Ready, Error };

HINSTANCE g_inst;
HWND g_main;
HACCEL g_accel;
Gfx g_gfx;
Ui g_ui(g_gfx);
float g_dpi = 96.0f;
bool g_rendering = false;
bool g_force_close = false;
bool g_active = true;      // window is in the foreground (background motion pauses otherwise)
LARGE_INTEGER g_qpf, g_qp0;

ScannerEngine g_engine;
bool g_simulate = false;
bool g_log = false;
bool g_fake_usb = false;
std::wstring g_data_dir, g_ini;
UsbAccessState g_usb_state = UsbAccessState::NotConnected;
ScannerUi g_scanner_ui = ScannerUi::Searching;
std::wstring g_scanner_name = L"Canon CanoScan LiDE 50";
std::wstring g_scanner_detail = L"Looking for the scanner";
std::wstring g_status;
bool g_setup_running = false;
std::atomic<bool> g_saving{false};
// progress of the save that is running (or that ran last), for the bars and the taskbar
ProgressReport g_save_progress;
std::atomic<int> g_save_file{0};   // file being written, from 1, when each scan is its own file
int g_save_files = 0;              // files the save writes
int g_save_scans = 0;              // scans it holds
bool g_save_failed = false;
Problem g_scanner_problem;          // why the scanner can't be used right now (sidebar card)
ScanRequest g_last_request;         // for "Try again"
bool g_have_last_request = false;
bool g_settings_writable = true;

// settings
bool g_dark = false;
bool g_motion = true;
bool g_lide60 = false;     // driver tables: LiDE 60 profile instead of the LiDE 50's (settings key "profile")
int g_dpi_idx = 3;
int g_area_idx = 0;
int g_format_idx = 0;
int g_quality = 90;
bool g_lossless = false;

std::vector<std::shared_ptr<Page>> g_pages;
int g_selected = -1;
int g_page_counter = 0;

Image g_preview;
RectMM g_preview_area;
bool g_have_preview = false;
unsigned g_preview_version = 0;
Image g_preview_display;
Adjustments g_preview_display_adj;
bool g_preview_display_valid = false;
GpuImage g_gi_preview;

RectMM g_sel;
Adjustments g_default_adj;

View g_view = View::Glass;

// live scan
Image g_live;
double g_live_factor = 1.0;
int g_live_rows_done = 0, g_live_rows_uploaded = 0;
int g_live_src_width = 0;
bool g_live_preview = false;
ScanRequest g_live_req;
int g_live_lines_done = 0, g_live_lines_total = 0;
GpuImage g_gi_live;
unsigned g_live_gen = 0;

// page view zoom
float g_zoom = 0;  // 0 = fit
float g_pan_x = 0, g_pan_y = 0;

// scrolling panels
float g_side_scroll = 0, g_side_target = 0, g_side_content = 0;
float g_list_scroll = 0, g_list_target = 0, g_list_content = 0;
double g_side_scroll_time = -10, g_list_scroll_time = -10;

// canvas selection drag
int g_drag_mode = 0;
float g_drag_x = 0, g_drag_y = 0;
RectMM g_drag_orig;

// ------------------------------------------------------------- utilities

std::wstring widen(const std::string& s)
{
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(static_cast<size_t>(n), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, &w[0], n);
    w.resize(static_cast<size_t>(n - 1));
    return w;
}

std::wstring exe_path()
{
    wchar_t p[MAX_PATH * 4] = {};
    GetModuleFileNameW(nullptr, p, MAX_PATH * 4);
    return p;
}

const wchar_t kGuideUrl[] = L"https://github.com/ifloofie/LiDE50-scanner/blob/main/TROUBLESHOOTING.md";

std::wstring exe_dir()
{
    std::wstring p = exe_path();
    return p.substr(0, p.find_last_of(L"\\/"));
}

bool dir_writable(const std::wstring& dir)
{
    std::wstring probe = dir + L"\\.lide50_write_test";
    HANDLE h = CreateFileW(probe.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_TEMPORARY | FILE_FLAG_DELETE_ON_CLOSE, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    CloseHandle(h);
    return true;
}

int ini_int(const wchar_t* key, int def) { return GetPrivateProfileIntW(L"settings", key, def, g_ini.c_str()); }
void ini_set(const wchar_t* key, int v)
{
    WritePrivateProfileStringW(L"settings", key, std::to_wstring(v).c_str(), g_ini.c_str());
}
std::wstring ini_str(const wchar_t* key)
{
    wchar_t buf[MAX_PATH * 2] = {};
    GetPrivateProfileStringW(L"settings", key, L"", buf, MAX_PATH * 2, g_ini.c_str());
    return buf;
}
void ini_set_str(const wchar_t* key, const std::wstring& v)
{
    WritePrivateProfileStringW(L"settings", key, v.c_str(), g_ini.c_str());
}

double now_seconds()
{
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart - g_qp0.QuadPart) / static_cast<double>(g_qpf.QuadPart);
}

void redraw() { InvalidateRect(g_main, nullptr, FALSE); }

// draws a frame immediately (used for mouse button changes)
void frame_now()
{
    InvalidateRect(g_main, nullptr, FALSE);
    UpdateWindow(g_main);
}

void set_status(const std::wstring& s) { g_status = s; redraw(); }

void run_access_setup(bool remove);
void begin_scan(const ScanRequest& r);
void check_scanner();

// Full paths for the Windows programs the app starts, so a file with the same name in the
// current folder can never be started instead.
std::wstring system_file(const wchar_t* name)
{
    wchar_t dir[MAX_PATH] = {};
    UINT n = GetSystemDirectoryW(dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return name;
    return std::wstring(dir) + L"\\" + name;
}
std::wstring windows_file(const wchar_t* name)
{
    wchar_t dir[MAX_PATH] = {};
    UINT n = GetWindowsDirectoryW(dir, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return name;
    return std::wstring(dir) + L"\\" + name;
}

bool copy_to_clipboard(const std::wstring& text)
{
    if (!OpenClipboard(g_main)) return false;
    bool ok = false;
    EmptyClipboard();
    size_t bytes = (text.size() + 1) * sizeof(wchar_t);
    if (HGLOBAL mem = GlobalAlloc(GMEM_MOVEABLE, bytes)) {
        if (void* dst = GlobalLock(mem)) {
            std::memcpy(dst, text.c_str(), bytes);
            GlobalUnlock(mem);
            ok = SetClipboardData(CF_UNICODETEXT, mem) != nullptr;
        }
        if (!ok) GlobalFree(mem);
    }
    CloseClipboard();
    return ok;
}

// Replaces the user's profile folder (which contains the Windows user name) with
// %USERPROFILE%, so a pasted report doesn't give the name away.
std::wstring hide_user_folder(std::wstring t)
{
    PWSTR p = nullptr;
    std::wstring profile;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Profile, 0, nullptr, &p)) && p) profile = p;
    CoTaskMemFree(p);
    if (profile.size() < 4) return t;
    auto lower = [](std::wstring v) {
        if (!v.empty()) CharLowerBuffW(&v[0], static_cast<DWORD>(v.size()));
        return v;
    };
    const std::wstring needle = lower(profile);
    std::wstring hay = lower(t);
    const std::wstring with = L"%USERPROFILE%";
    for (size_t at = hay.find(needle); at != std::wstring::npos; at = hay.find(needle, at + with.size())) {
        t.replace(at, needle.size(), with);
        hay.replace(at, needle.size(), with);
    }
    return t;
}

// A report the user can paste into a bug report: the problem, the app and Windows
// versions, and the end of the log.
void copy_problem_report(const Problem* p)
{
    std::wstring t = L"LiDE50 Scan " + widen(app_version()) + L" on " + windows_version_text() +
                     (g_lide60 ? L", LiDE 60 settings" : L"") + L"\n";
    if (g_simulate) t += L"(simulation mode)\n";
    if (g_fake_usb) t += L"(fake USB test device)\n";
    t += L"\n";
    if (p && !p->empty()) t += p->report_text() + L"\n";
    t += L"Log file: " + log_path() + L"\n\n--- last part of the log ---\n";
    std::string tail = log_tail(48 * 1024);
    // keep the clipboard text a reasonable size: about the last 400 lines
    size_t lines = 0, cut = tail.size();
    while (cut > 0 && lines < 400) {
        size_t nl = tail.rfind('\n', cut - 1);
        if (nl == std::string::npos) { cut = 0; break; }
        cut = nl;
        ++lines;
    }
    if (cut > 0) tail.erase(0, cut + 1);
    t += widen(tail);
    t = hide_user_folder(t);
    if (copy_to_clipboard(t)) {
        LOG_UI("copied a problem report (%s) to the clipboard", p ? p->code.c_str() : "general");
        g_ui.toast(L"Details copied. Paste them into your report or message.", 1);
    } else {
        g_ui.toast(L"Couldn't copy to the clipboard. Open the log from the ⋯ menu instead.", 2);
    }
}

// Switches the driver tables between the LiDE 50 profile (default) and the LiDE 60 profile, then
// reconnects so the driver rebuilds its tables. Each profile keeps its own calibration.
void set_lide60_profile(bool on)
{
    if (g_engine.busy() || g_engine.parking()) {
        g_ui.toast(L"The scanner is still busy. Try again in a moment.", 2);
        return;
    }
    g_lide60 = on;
    ini_set(L"profile", on ? 1 : 0);
    LOG_UI("scanner profile set to %s", on ? "LiDE 60" : "LiDE 50");
    g_engine.set_profile(on ? LIDE50_PROFILE_LIDE60 : LIDE50_PROFILE_LIDE50);
    if (g_engine.thread_alive()) g_engine.connect();
    g_ui.toast(on ? L"Using LiDE 60 settings. The first scan calibrates again."
                  : L"Using the standard LiDE 50 settings again.", 3);
}

void ask_lide60_profile()
{
    g_ui.alert(L"Try LiDE 60 settings?",
               L"The LiDE 60 is almost the same scanner as the LiDE 50, and Canon's LiDE 60 driver is known to "
               L"run the LiDE 50. Its settings drive the sensor with slightly different timing and move the motor "
               L"more gently. Try them if your scanner grinds or gives stretched scans. You can switch back at "
               L"any time from the ⋯ menu.",
               {L"Cancel", L"Use LiDE 60 settings"}, [](int b) { if (b == 1) set_lide60_profile(true); }, 1, 0);
}

void run_fix(FixAction fix, const std::function<void()>& retry)
{
    switch (fix) {
        case FixAction::EnableAccess: run_access_setup(false); break;
        case FixAction::ManualSetup:
            g_ui.alert(L"Manual setup", usb_manual_setup_instructions(), {L"OK"}, nullptr);
            break;
        case FixAction::OpenDeviceManager:
            ShellExecuteW(g_main, L"open", system_file(L"devmgmt.msc").c_str(), nullptr, nullptr, SW_SHOWNORMAL);
            break;
        case FixAction::OpenRansomwareSettings:
            if (reinterpret_cast<INT_PTR>(ShellExecuteW(g_main, L"open", L"windowsdefender://ransomwareprotection",
                                                        nullptr, nullptr, SW_SHOWNORMAL)) <= 32)
                g_ui.toast(L"Open Windows Security from the Start menu, then Virus & threat protection.", 2);
            break;
        case FixAction::TryAgain:
            if (retry) retry();
            break;
        case FixAction::ToggleLide60:
            if (g_lide60) set_lide60_profile(false);
            else ask_lide60_profile();
            break;
        case FixAction::RestartApp:
        case FixAction::None: break;
    }
}

// Shows a problem with its steps. `retry` runs for a "Try again" fix.
void show_problem(const Problem& p, std::function<void()> retry = {})
{
    if (p.empty()) return;
    logf(p.warning ? "WARN" : "UI", "showing problem %s to the user: %s", p.code.c_str(), to_utf8(p.title).c_str());
    Ui::AlertSpec a;
    a.title = p.title;
    a.message = p.what;
    a.steps = p.steps;
    a.footer = L"Code " + widen(p.code) + L". Copy details puts this message and the recent log on the clipboard "
               L"for a bug report.";
    a.warning = p.warning;
    a.problem = true;
    bool has_fix = p.fix != FixAction::None && !p.fix_label.empty() && (p.fix != FixAction::TryAgain || retry);
    if (has_fix) a.buttons.push_back(p.fix_label);
    a.buttons.push_back(L"Copy details");
    a.buttons.push_back(has_fix ? L"Close" : L"OK");
    const int copy = has_fix ? 1 : 0;
    a.keep_open = {copy};
    a.def = has_fix ? 0 : copy + 1;
    a.cancel = static_cast<int>(a.buttons.size()) - 1;
    Problem keep = p;
    a.on_click = [keep, retry, has_fix, copy](int b) {
        if (b == copy) copy_problem_report(&keep);
        else if (has_fix && b == 0) run_fix(keep.fix, retry);
    };
    g_ui.alert(std::move(a));
    redraw();
}

bool system_prefers_dark()
{
    DWORD v = 1, size = sizeof(v);
    if (RegGetValueW(HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
                     L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &v, &size) == ERROR_SUCCESS)
        return v == 0;
    return false;
}

void apply_title_bar_theme()
{
    BOOL dark = g_dark ? TRUE : FALSE;
    sys_DwmSetWindowAttribute(g_main, 20 /*DWMWA_USE_IMMERSIVE_DARK_MODE*/, &dark, sizeof(dark));
    Theme t = g_dark ? theme_dark() : theme_light();
    COLORREF cap = RGB(static_cast<int>(t.base2.r * 255), static_cast<int>(t.base2.g * 255),
                       static_cast<int>(t.base2.b * 255));
    sys_DwmSetWindowAttribute(g_main, 35 /*DWMWA_CAPTION_COLOR*/, &cap, sizeof(cap));
    COLORREF txt = g_dark ? RGB(245, 245, 247) : RGB(28, 28, 30);
    sys_DwmSetWindowAttribute(g_main, 36 /*DWMWA_TEXT_COLOR*/, &txt, sizeof(txt));
}

// ------------------------------------------------------- page/adj helpers

Page* selected_page()
{
    if (g_view != View::Page) return nullptr;
    if (g_selected < 0 || g_selected >= static_cast<int>(g_pages.size())) return nullptr;
    return g_pages[static_cast<size_t>(g_selected)].get();
}

Adjustments& current_adj()
{
    if (Page* p = selected_page()) return p->adj;
    return g_default_adj;
}

int mode_of(const Adjustments& a, int channels)
{
    return a.black_white ? 2 : ((a.grayscale || channels == 1) ? 1 : 0);
}

ColorMode next_scan_mode()
{
    if (g_default_adj.black_white) return ColorMode::BlackWhite;
    if (g_default_adj.grayscale) return ColorMode::Gray;
    return ColorMode::Color;
}

int ui_dpi() { return kResolutions[std::clamp(g_dpi_idx, 0, kResCount - 1)]; }
OutFormat ui_format() { return static_cast<OutFormat>(std::clamp(g_format_idx, 0, 5)); }

void ensure_page_display(Page& p)
{
    if (p.display_valid && p.display_adj == p.adj) return;
    if (p.small.empty()) p.small = downscale(p.raw, 1800);
    double hint = p.raw.width > 0 ? static_cast<double>(p.small.width) / p.raw.width : 1.0;
    p.display = apply_adjustments(p.small, p.adj, hint);
    p.display_adj = p.adj;
    p.display_valid = true;
    p.thumb = downscale(p.display, 400);
    ++p.version;
}

void show_page(int index)
{
    if (index < 0 || index >= static_cast<int>(g_pages.size())) return;
    g_selected = index;
    g_view = View::Page;
    g_zoom = 0;
    g_pan_x = g_pan_y = 0;
    redraw();
}

void show_glass()
{
    g_view = View::Glass;
    redraw();
}

std::wstring timestamp_name()
{
    SYSTEMTIME t;
    GetLocalTime(&t);
    wchar_t buf[64];
    swprintf(buf, 64, L"Scan_%04d-%02d-%02d_%02d%02d%02d", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    return buf;
}

void apply_area_preset(int i)
{
    double bw = g_engine.bed_width_mm(), bh = g_engine.bed_height_mm();
    if (i == kAreaGlass) g_sel = {0, 0, bw, bh};
    else if (i > kAreaCustom && i < kAreaCount) g_sel = {0, 0, std::min(bw, kAreas[i].w), std::min(bh, kAreas[i].h)};
    g_area_idx = i;
    ini_set(L"area", i);
    redraw();
}

// -------------------------------------------------------------- scanner

void set_scanner_state(ScannerUi s, const std::wstring& detail)
{
    g_scanner_ui = s;
    g_scanner_detail = detail;
    redraw();
}

// Test hook, only with --fake-usb: LIDE50_TEST_USB=none|needs-setup|other-driver|disabled|error
// pretends Windows reports the scanner that way, to see (and photograph for the
// troubleshooting guide) the messages for states a test machine can't produce.
bool test_usb_state(UsbAccessInfo& info)
{
    const char* t = g_fake_usb ? std::getenv("LIDE50_TEST_USB") : nullptr;
    if (!t || !*t) return false;
    const std::string v = t;
    info = UsbAccessInfo();
    info.instance_id = L"USB\\VID_04A9&PID_2213\\TEST";
    if (v == "needs-setup") info.state = UsbAccessState::NeedsSetup;
    else if (v == "other-driver") { info.state = UsbAccessState::NeedsSetup; info.service = L"usbscan"; }
    else if (v == "disabled") { info.state = UsbAccessState::NeedsSetup; info.service = L"WinUSB"; info.problem = 22; }
    else if (v == "error") { info.state = UsbAccessState::NeedsSetup; info.service = L"WinUSB"; info.problem = 43; }
    else info.state = UsbAccessState::NotConnected;
    return true;
}

void check_scanner()
{
    UsbAccessInfo info;
    const bool test_state = test_usb_state(info);
    if ((g_simulate || g_fake_usb) && !test_state) {
        if (!g_engine.connected() && !g_engine.busy()) {
            set_scanner_state(ScannerUi::Connecting, L"Connecting");
            g_engine.connect();
        }
        return;
    }
    if (!test_state) info = usb_detect_lide50();
    UsbAccessState prev = g_usb_state;
    g_usb_state = info.state;
    if (prev != info.state || info.state != UsbAccessState::Ready) {
        const char* st = info.state == UsbAccessState::Ready ? "ready (WinUSB assigned)"
                         : info.state == UsbAccessState::NeedsSetup ? "plugged in, needs one-time access setup"
                                                                    : "not connected";
        logf("INFO", "USB check: Canon LiDE 50 %s; device id '%s', driver service '%s', problem code %u", st,
             to_utf8(info.instance_id).c_str(), to_utf8(info.service).c_str(), info.problem);
    }
    switch (info.state) {
        case UsbAccessState::NotConnected:
            if (g_engine.connected() && !g_engine.busy()) g_engine.disconnect();
            g_scanner_problem = problem_not_connected();
            set_scanner_state(ScannerUi::NotFound, L"Not connected");
            break;
        case UsbAccessState::NeedsSetup: {
            if (g_engine.connected() && !g_engine.busy()) g_engine.disconnect();
            const bool winusb = _wcsicmp(info.service.c_str(), L"WinUSB") == 0;
            if (!info.service.empty() && !winusb) {
                // another driver owns the scanner (for example Canon's own driver)
                g_scanner_problem = problem_other_driver(info.service);
                set_scanner_state(ScannerUi::NeedsSetup, L"Used by another driver");
            } else if (info.problem != 0 && (winusb || (info.problem != 28 && info.problem != 1 &&
                                                       info.problem != 18))) {
                g_scanner_problem = problem_device_error(info.problem, info.service);
                set_scanner_state(g_scanner_problem.fix == FixAction::EnableAccess ? ScannerUi::NeedsSetup
                                                                                   : ScannerUi::Error,
                                  L"Windows reports a problem");
            } else {
                g_scanner_problem = Problem();
                set_scanner_state(ScannerUi::NeedsSetup, L"Needs permission");
            }
            break;
        }
        case UsbAccessState::Ready:
            if (prev != UsbAccessState::Ready || !g_engine.connected()) {
                g_scanner_problem = Problem();
                set_scanner_state(ScannerUi::Connecting, L"Connecting");
                if (!g_engine.busy() && g_engine.thread_alive()) g_engine.connect();
            }
            break;
    }
}

void begin_scan(const ScanRequest& r)
{
    LOG_UI("starting %s: %d dpi, mode %d, area %.1f,%.1f - %.1f,%.1f mm", r.preview ? "preview" : "scan", r.dpi,
           static_cast<int>(r.mode), r.tl_x, r.tl_y, r.br_x, r.br_y);
    g_live = Image();
    g_live_rows_done = g_live_rows_uploaded = 0;
    g_live_src_width = 0;
    g_live_preview = r.preview;
    g_live_req = r;
    g_live_lines_done = 0;
    g_live_lines_total = 0;
    g_gi_live.release();
    ++g_live_gen;
    g_view = r.preview ? View::Glass : View::Scanning;
    g_ui.close_popover();
    g_last_request = r;
    g_have_last_request = true;
    g_engine.scan(r);
    SetTimer(g_main, TIMER_LIVE, 66, nullptr);
    redraw();
}

// Repeats the last preview or scan (the "Try again" button).
void retry_last_scan()
{
    if (!g_have_last_request) return;
    if (!g_engine.connected() || g_engine.busy()) {
        g_ui.toast(g_engine.busy() ? L"The scanner is still busy. Try again in a moment."
                                   : L"The scanner isn't connected yet. It will reconnect by itself.", 2);
        check_scanner();
        return;
    }
    LOG_UI("clicked 'Try again'");
    begin_scan(g_last_request);
}

void start_scan(bool preview)
{
    if (!g_engine.thread_alive()) {
        show_problem(problem_engine_stopped("the scanner thread is not running"));
        return;
    }
    if (!g_engine.connected()) {
        if (!g_scanner_problem.empty()) {
            show_problem(g_scanner_problem, [] {
                g_usb_state = UsbAccessState::NotConnected;
                check_scanner();
            });
        } else {
            g_ui.toast(L"Connecting to the scanner. Try again in a moment.", 0);
            g_usb_state = UsbAccessState::NotConnected;
            check_scanner();
        }
        return;
    }
    if (g_engine.busy()) return;
    LOG_UI("clicked '%s'", preview ? "Preview" : "Scan");
    ScanRequest r;
    r.preview = preview;
    if (preview) {
        r.dpi = 75;
        r.mode = ColorMode::Color;
        r.tl_x = 0; r.tl_y = 0; r.br_x = g_engine.bed_width_mm(); r.br_y = g_engine.bed_height_mm();
        begin_scan(r);
        return;
    }
    r.dpi = ui_dpi();
    r.mode = next_scan_mode();
    r.tl_x = g_sel.l; r.tl_y = g_sel.t; r.br_x = g_sel.r; r.br_y = g_sel.b;
    if (r.br_x - r.tl_x < 1.0 || r.br_y - r.tl_y < 1.0) {
        g_ui.toast(L"The selected area is too small. Drag on the glass to choose what to scan.", 2);
        return;
    }
    double mb = (r.br_x - r.tl_x) / 25.4 * r.dpi * (r.br_y - r.tl_y) / 25.4 * r.dpi *
                (r.mode == ColorMode::Color ? 3 : 1) / 1048576.0;
    {
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (GlobalMemoryStatusEx(&ms)) {
            double avail = std::min(ms.ullAvailPageFile, ms.ullAvailVirtual) / 1048576.0;
            if (mb * 1.15 + 64 > avail) {
                show_problem(problem_not_enough_memory(mb * 1.15 + 64, avail, true));
                return;
            }
        }
    }
    if (mb > 900) {
        wchar_t msg[300];
        swprintf(msg, 300, L"This scan needs about %.0f MB of memory and will take a long time. "
                           L"Selecting a smaller area on the preview or a lower resolution makes it faster.", mb);
        g_ui.alert(L"Large scan", msg, {L"Cancel", L"Scan anyway"}, [r](int b) { if (b == 1) begin_scan(r); }, 0, 0);
        return;
    }
    begin_scan(r);
}

// Copies newly scanned rows into the downscaled live image.
void update_live()
{
    ScanProgress& pr = g_engine.progress();
    std::lock_guard<std::mutex> lock(pr.mutex);
    if (pr.image.empty() || !pr.active) return;
    const Image& src = pr.image;
    if (g_live.empty() || g_live_src_width != src.width) {
        int total = pr.lines_total > 0 ? pr.lines_total : src.height;
        g_live_factor = std::min(1.0, 1600.0 / std::max(src.width, total));
        int lw = std::max(1, static_cast<int>(src.width * g_live_factor));
        int lh = std::max(1, static_cast<int>(total * g_live_factor));
        g_live.alloc(lw, lh, src.channels);
        std::fill(g_live.data.begin(), g_live.data.end(), g_dark ? 40 : 235);
        g_live.dpi = static_cast<int>(src.dpi * g_live_factor);
        g_live_rows_done = g_live_rows_uploaded = 0;
        g_live_src_width = src.width;
        g_gi_live.release();
        ++g_live_gen;
    }
    g_live_lines_done = pr.lines_done;
    g_live_lines_total = pr.lines_total;
    const double f = g_live_factor;
    const int c = src.channels;
    while (g_live_rows_done < g_live.height) {
        int y0 = static_cast<int>(g_live_rows_done / f);
        int y1 = std::max(y0 + 1, static_cast<int>((g_live_rows_done + 1) / f));
        if (y1 > pr.lines_done || y1 > src.height) break;
        std::uint8_t* out = g_live.row(g_live_rows_done);
        for (int x = 0; x < g_live.width; ++x) {
            int x0 = static_cast<int>(x / f), x1 = std::max(x0 + 1, std::min(src.width, static_cast<int>((x + 1) / f)));
            for (int k = 0; k < c; ++k) {
                unsigned sum = 0, cnt = 0;
                for (int sy = y0; sy < y1; sy += std::max(1, (y1 - y0) / 4))
                    for (int sx = x0; sx < x1; sx += std::max(1, (x1 - x0) / 4)) { sum += src.row(sy)[sx * c + k]; ++cnt; }
                out[x * c + k] = static_cast<std::uint8_t>(sum / std::max(1u, cnt));
            }
        }
        ++g_live_rows_done;
    }
}

// ---------------------------------------------------------------- saving

std::wstring documents_dir()
{
    std::wstring last = ini_str(L"last_dir");
    if (!last.empty() && GetFileAttributesW(last.c_str()) != INVALID_FILE_ATTRIBUTES) return last;
    PWSTR p = nullptr;
    std::wstring out;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &p))) out = p;
    CoTaskMemFree(p);
    return out;
}

// `numbered`: the name is only the base for name_001, name_002..., so the dialog's own
// "replace this file?" question would be about a file that is never written.
bool ask_save_path(OutFormat f, const std::wstring& suggested, std::wstring& path, bool numbered = false)
{
    wchar_t file[MAX_PATH * 4] = {};
    std::wstring name = suggested + L"." + format_extension(f);
    wcsncpy(file, name.c_str(), MAX_PATH * 4 - 1);
    std::wstring dir = documents_dir();
    std::wstring filter = std::wstring(format_filter(f), wcslen(format_filter(f)) + 1);
    const wchar_t* second = format_filter(f) + wcslen(format_filter(f)) + 1;
    filter += std::wstring(second) + L'\0' + L'\0';
    OPENFILENAMEW ofn{};
    ofn.lStructSize = sizeof(ofn);
    ofn.hwndOwner = g_main;
    ofn.lpstrFilter = filter.c_str();
    ofn.lpstrFile = file;
    ofn.nMaxFile = MAX_PATH * 4;
    ofn.lpstrInitialDir = dir.empty() ? nullptr : dir.c_str();
    ofn.lpstrDefExt = format_extension(f);
    ofn.Flags = (numbered ? 0 : OFN_OVERWRITEPROMPT) | OFN_PATHMUSTEXIST | OFN_NOCHANGEDIR;
    if (!GetSaveFileNameW(&ofn)) {
        DWORD e = CommDlgExtendedError();
        if (e == 0) return false;  // the user cancelled
        // the remembered folder or name was rejected: try once more with plain defaults
        LOG_WARN("save dialog error 0x%04lx; retrying without the remembered folder", static_cast<unsigned long>(e));
        wcsncpy(file, name.c_str(), MAX_PATH * 4 - 1);
        ofn.lpstrInitialDir = nullptr;
        if (!GetSaveFileNameW(&ofn)) {
            if (CommDlgExtendedError() != 0)
                g_ui.toast(L"The Save dialog couldn't open. Restart LiDE50 Scan and try again.", 2);
            return false;
        }
    }
    path = file;
    ini_set_str(L"last_dir", path.substr(0, path.find_last_of(L"\\/")));
    return true;
}

bool g_last_save_all = false;   // what "Try again" after a failed save repeats

// The files a save writes: one file, or name_001.ext, name_002.ext... when the format
// holds one scan per file.
std::vector<std::wstring> save_targets(const std::wstring& path, OutFormat f, size_t count)
{
    if (format_multipage(f) || count == 1) return {path};
    std::wstring base = path, ext;
    size_t dot = path.find_last_of(L'.');
    size_t slash = path.find_last_of(L"\\/");
    if (dot != std::wstring::npos && (slash == std::wstring::npos || dot > slash)) {
        base = path.substr(0, dot);
        ext = path.substr(dot);
    }
    std::vector<std::wstring> out;
    for (size_t i = 0; i < count; ++i) {
        wchar_t num[16];
        swprintf(num, 16, L"_%03zu", i + 1);
        out.push_back(base + num + ext);
    }
    return out;
}

std::wstring file_name_of(const std::wstring& path) { return path.substr(path.find_last_of(L"\\/") + 1); }

// Starts the save thread. The thread shares ownership of the scans, so deleting or
// clearing scans while it runs can never pull the images out from under it.
void launch_save(std::vector<std::shared_ptr<Page>> pages, OutFormat f, const std::wstring& path)
{
    if (pages.empty() || g_saving) return;
    SaveOptions opt;
    opt.jpeg_quality = g_quality;
    opt.pdf_lossless = g_lossless;

    struct Job { std::shared_ptr<Page> page; Adjustments adj; };
    std::vector<Job> jobs;
    for (auto& p : pages) jobs.push_back({p, p->adj});
    const std::vector<std::wstring> targets = save_targets(path, f, jobs.size());

    // Rough memory check. While saving there is the adjusted copy of each scan, up to two
    // more copies while noise reduction or sharpening runs, and the encoded file.
    auto job_mb = [f](const Job& j) {
        double mb = static_cast<double>(j.page->raw.data.size()) / 1048576.0;
        double copies = (j.adj.denoise > 0 || j.adj.sharpness > 0) ? 3.2 : 1.2;   // while adjusting
        double encode = (f == OutFormat::PNG || f == OutFormat::TIFF || f == OutFormat::BMP) ? 2.2 : 1.0;
        return mb * (copies > 1.0 + encode ? copies : 1.0 + encode);
    };
    double need_mb = 0;
    if (targets.size() == 1 && jobs.size() > 1) {
        // one file holding every scan: all adjusted copies exist at the same time
        double adjusted = 0, peak = 0;
        for (auto& j : jobs) {
            adjusted += static_cast<double>(j.page->raw.data.size()) / 1048576.0;
            peak = std::max(peak, job_mb(j));
        }
        need_mb = adjusted * 2.0 + peak;
    } else {
        for (auto& j : jobs) need_mb = std::max(need_mb, job_mb(j));   // one scan at a time
    }
    need_mb += 32;
    {
        MEMORYSTATUSEX ms{};
        ms.dwLength = sizeof(ms);
        if (GlobalMemoryStatusEx(&ms) && need_mb > std::min(ms.ullAvailPageFile, ms.ullAvailVirtual) / 1048576.0) {
            show_problem(problem_save_memory(need_mb));
            return;
        }
    }

    // share of the progress bar for each step: adjusting a scan, then encoding and writing
    // the file, each by its size and by how long that kind of work takes
    struct Share { double adjust, write; };
    std::vector<Share> shares;
    for (auto& j : jobs) {
        const double mb = static_cast<double>(j.page->raw.data.size()) / 1048576.0;
        const int out_channels = (j.adj.grayscale || j.adj.black_white) ? 1 : j.page->raw.channels;
        const double out_mb = mb * out_channels / std::max(1, j.page->raw.channels);
        shares.push_back({mb * adjust_cost(j.adj, j.page->raw.channels), out_mb * encode_cost(f, opt)});
    }

    g_save_progress.reset();
    g_save_file = 1;
    g_save_files = static_cast<int>(targets.size());
    g_save_scans = static_cast<int>(jobs.size());
    g_save_failed = false;
    g_saving = true;
    g_ui.close_popover();
    set_status(L"Saving");
    logw("UI", L"saving " + std::to_wstring(jobs.size()) + L" scan(s) as " + format_extension(f) + L" to " + path);
    std::thread([jobs, targets, f, path, opt, shares]() {
        prepare_thread_for_crash_logging("save");
        progress_bind(&g_save_progress);
        double total = 0;
        for (auto& s : shares) total += s.adjust + s.write;
        ProgressParts parts(total);
        auto* result = new TaskResult();
        std::wstring err;
        unsigned long code = 0;
        double needed = 0, free_mb = 0;
        bool ok = true;
        size_t count = 0;
        std::wstring failed_path = path;
        // every error in this thread must be caught: an escaping exception would close the app
        try {
            if (targets.size() == 1) {
                std::vector<Image> processed;
                processed.reserve(jobs.size());
                double writing = 0;
                for (size_t i = 0; i < jobs.size(); ++i) {
                    parts.next(shares[i].adjust);
                    processed.push_back(apply_adjustments(jobs[i].page->raw, jobs[i].adj, 1.0));
                    writing += shares[i].write;
                }
                std::vector<const Image*> ptrs;
                for (auto& p : processed) ptrs.push_back(&p);
                parts.next(writing);
                ok = write_document(path, f, ptrs, opt, err, &code, &needed, &free_mb);
                count = ok ? processed.size() : 0;
            } else {
                for (size_t i = 0; i < jobs.size() && ok; ++i) {
                    g_save_file = static_cast<int>(i + 1);
                    parts.next(shares[i].adjust);
                    Image one = apply_adjustments(jobs[i].page->raw, jobs[i].adj, 1.0);  // one at a time
                    failed_path = targets[i];
                    parts.next(shares[i].write);
                    ok = write_document(targets[i], f, {&one}, opt, err, &code, &needed, &free_mb);
                    if (ok) ++count;
                }
            }
            if (!ok) result->problem = code == ERROR_NOT_ENOUGH_MEMORY ? problem_save_memory(needed)
                                                                        : problem_save(code, failed_path, needed, free_mb, err);
        } catch (const std::bad_alloc&) {
            ok = false;
            result->problem = problem_save_memory(0);
        } catch (const std::exception& e) {
            ok = false;
            result->problem = problem_unexpected("while saving", e.what());
        } catch (...) {
            ok = false;
            result->problem = problem_unexpected("while saving", "unknown error");
        }
        if (ok) logw("INFO", L"saved " + std::to_wstring(count) + L" scan(s) to " +
                              (targets.size() == 1 ? path : targets.front() + L" ... " + file_name_of(targets.back())));
        else logw("ERROR", L"saving to " + failed_path + L" failed (Windows error " + std::to_wstring(code) + L"): " + err);
        if (!ok && count > 0 && targets.size() > 1)
            result->problem.what += L" The first " + std::to_wstring(count) + L" file(s) were saved.";
        result->ok = ok;
        if (ok) parts.finish();
        progress_bind(nullptr);
        if (targets.size() == 1) result->message = L"Saved " + file_name_of(path);
        else result->message = L"Saved " + std::to_wstring(targets.size()) + L" files: " + file_name_of(targets.front()) +
                               L" to " + file_name_of(targets.back());
        if (!PostMessageW(g_main, WM_SAVE_DONE, 0, reinterpret_cast<LPARAM>(result))) delete result;
    }).detach();
}

void save_pages(bool all)
{
    if (g_pages.empty() || g_saving) return;
    LOG_UI("clicked '%s'", all ? "Save all" : "Save scan");
    g_ui.close_popover();
    g_last_save_all = all;
    std::vector<std::shared_ptr<Page>> pages;
    if (all) {
        pages = g_pages;
    } else {
        int i = g_selected >= 0 && g_selected < static_cast<int>(g_pages.size()) ? g_selected
                                                                                   : static_cast<int>(g_pages.size()) - 1;
        pages.push_back(g_pages[static_cast<size_t>(i)]);
    }
    OutFormat f = ui_format();
    std::wstring path;
    if (!ask_save_path(f, timestamp_name(), path, pages.size() > 1 && !format_multipage(f))) return;

    // One file per scan: the dialog can't ask about the numbered names, so ask here.
    const std::vector<std::wstring> targets = save_targets(path, f, pages.size());
    if (targets.size() > 1) {
        size_t existing = 0;
        std::wstring first;
        for (auto& t : targets)
            if (GetFileAttributesW(t.c_str()) != INVALID_FILE_ATTRIBUTES) {
                if (existing++ == 0) first = file_name_of(t);
            }
        if (existing > 0) {
            std::wstring msg = existing == 1 ? first + L" already exists in that folder."
                                             : std::to_wstring(existing) + L" of the files (" + first +
                                                   L" and others) already exist in that folder.";
            g_ui.alert(L"Replace existing files?", msg + L" Each scan is saved as its own numbered file.",
                       {L"Cancel", L"Replace"}, [pages, f, path](int b) { if (b == 1) launch_save(pages, f, path); },
                       0, 0);
            redraw();
            return;
        }
    }
    launch_save(std::move(pages), f, path);
}

// ---------------------------------------------------------- elevation

void run_access_setup(bool remove)
{
    if (g_setup_running) return;
    g_setup_running = true;
    set_status(remove ? L"Removing scanner access" : L"Approve the Windows prompt to continue");
    std::thread([remove]() {
        wchar_t tmp[MAX_PATH] = {};
        GetTempPathW(MAX_PATH, tmp);
        std::wstring result_file = std::wstring(tmp) + L"lide50scan_setup_result.txt";
        DeleteFileW(result_file.c_str());
        std::wstring exe = exe_path();
        std::wstring params = std::wstring(remove ? L"--disable-access" : L"--enable-access") + L" \"" + result_file + L"\"";
        SHELLEXECUTEINFOW sei{};
        sei.cbSize = sizeof(sei);
        sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
        sei.lpVerb = L"runas";
        sei.lpFile = exe.c_str();
        sei.lpParameters = params.c_str();
        sei.nShow = SW_HIDE;
        LOG_INFO("asking Windows for administrator permission to %s scanner access", remove ? "remove" : "set up");
        auto* result = new TaskResult();
        std::wstring msg;
        if (!ShellExecuteExW(&sei)) {
            DWORD e = GetLastError();
            result->problem = e == ERROR_CANCELLED ? problem_setup_cancelled() : problem_setup_not_started(e);
        } else if (!sei.hProcess) {
            // Windows ran it without giving a handle; check the result by looking at the scanner
            Sleep(3000);
            result->ok = usb_detect_lide50().state == UsbAccessState::Ready || remove;
            result->message = L"Done.";
            if (!result->ok) result->problem = problem_setup_timeout();
        } else {
            DWORD wait = WaitForSingleObject(sei.hProcess, 120000);
            DWORD code = 1;
            if (wait == WAIT_OBJECT_0) GetExitCodeProcess(sei.hProcess, &code);
            CloseHandle(sei.hProcess);
            FILE* f = _wfopen(result_file.c_str(), L"rt, ccs=UTF-16LE");
            if (f) {
                wchar_t line[1024];
                while (fgetws(line, 1024, f)) msg += line;
                fclose(f);
                DeleteFileW(result_file.c_str());
            }
            if (wait != WAIT_OBJECT_0) {
                result->problem = problem_setup_timeout();
            } else if (code == 0) {
                result->ok = true;
                result->message = msg.empty() ? L"Done." : msg;
            } else {
                result->problem = problem_setup_failed(msg.empty() ? L"The setup step ended with code " +
                                                                         std::to_wstring(code) + L"."
                                                                   : msg);
            }
        }
        if (!PostMessageW(g_main, WM_SETUP_DONE, 0, reinterpret_cast<LPARAM>(result))) delete result;
    }).detach();
}

// Runs with administrator rights. The result text goes to a file in the starting user's
// temporary folder, which other programs can write to, so it is only ever created as a
// brand-new ordinary file: never an existing file, and never through a link.
int run_elevated_helper(bool remove, const std::wstring& result_file)
{
    std::wstring msg;
    bool ok = remove ? usb_unbind_winusb(msg) : usb_bind_winusb(msg);
    HANDLE h = CreateFileW(result_file.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_NEW,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        LOG_WARN("elevated helper: the result file could not be created (Windows error %lu); the app will "
                 "use the exit code only", static_cast<unsigned long>(GetLastError()));
    } else {
        // UTF-16 with a byte-order mark; line ends as the reader's text mode expects
        std::wstring out = L"\xFEFF";
        for (wchar_t c : msg) {
            if (c == L'\n') out += L'\r';
            out += c;
        }
        DWORD written = 0;
        WriteFile(h, out.data(), static_cast<DWORD>(out.size() * sizeof(wchar_t)), &written, nullptr);
        CloseHandle(h);
    }
    return ok ? 0 : 1;
}

// ------------------------------------------------------------- actions

void delete_selected_page()
{
    if (!selected_page() || g_saving) return;
    LOG_UI("deleted scan %d", g_pages[static_cast<size_t>(g_selected)]->number);
    g_ui.forget("card." + std::to_string(g_pages[static_cast<size_t>(g_selected)]->number));
    g_pages[static_cast<size_t>(g_selected)]->gi_display.release();
    g_pages[static_cast<size_t>(g_selected)]->gi_thumb.release();
    g_pages.erase(g_pages.begin() + g_selected);
    if (g_pages.empty()) {
        g_selected = -1;
        show_glass();
    } else {
        show_page(std::min(g_selected, static_cast<int>(g_pages.size()) - 1));
    }
}

void move_selected_page(int dir)
{
    if (!selected_page() || g_saving) return;
    int j = g_selected + dir;
    if (j < 0 || j >= static_cast<int>(g_pages.size())) return;
    std::swap(g_pages[static_cast<size_t>(g_selected)], g_pages[static_cast<size_t>(j)]);
    LOG_UI("moved scan %s", dir < 0 ? "up" : "down");
    show_page(j);
}

void set_theme(bool dark)
{
    g_dark = dark;
    ini_set(L"theme", dark ? 2 : 1);
    LOG_UI("theme changed to %s", dark ? "dark" : "light");
    apply_title_bar_theme();
    redraw();
}

void show_about()
{
    g_ui.alert(L"LiDE50 Scan 1.5",
               L"Portable scanning for the Canon CanoScan LiDE 50 on 64-bit Windows. The scanner driver is built "
               L"in and talks to the scanner through Windows' own WinUSB driver, so nothing else needs installing.\n\n"
               L"Developed by iFloofie: github.com/ifloofie/LiDE50-scanner\n\n"
               L"Built on the SANE genesys backend (GPL-2.0-or-later), libusb (LGPL-2.1), miniz (MIT) and "
               L"stb_image_write (public domain).\n\n"
               L"Copyright (C) 2026 iFloofie and the LiDE50 Scan contributors, and the authors of the projects above. "
               L"LiDE50 Scan is free software under the GNU General Public License, version 2 or later: you "
               L"may share and change it under that licence. It comes with ABSOLUTELY NO WARRANTY. See the "
               L"COPYING file for details.\n\n"
               L"Canon and CanoScan are trademarks of Canon Inc.; this app is not affiliated with Canon.",
               {L"OK"}, nullptr);
}

// The troubleshooting guide: Troubleshooting.html from the download, next to the exe, or
// the same guide on GitHub when only the exe was copied somewhere.
void open_guide()
{
    const std::wstring local = exe_dir() + L"\\Troubleshooting.html";
    const bool here = GetFileAttributesW(local.c_str()) != INVALID_FILE_ATTRIBUTES;
    const std::wstring target = here ? local : std::wstring(kGuideUrl);
    LOG_UI("opening the troubleshooting guide (%s)", here ? "next to the app" : "on GitHub");
    auto r = reinterpret_cast<INT_PTR>(ShellExecuteW(g_main, L"open", target.c_str(), nullptr, nullptr, SW_SHOWNORMAL));
    if (r <= 32) {
        LOG_WARN("could not open the troubleshooting guide (ShellExecute %lld)", static_cast<long long>(r));
        g_ui.alert(L"Troubleshooting guide",
                   L"The guide couldn't be opened here. It's also on the web:\n" + std::wstring(kGuideUrl) +
                       L"\n\nThe ⋯ menu's Help items cover the most common problems too.",
                   {L"OK"}, nullptr);
    }
}

void open_more_menu(const RectF& anchor)
{
    std::vector<Ui::MenuItem> m;
    bool has = !g_pages.empty() && !g_saving;
    m.push_back({L"Save all scans", Icon::Save, true, has, [] { save_pages(true); }});
    m.push_back({L"Clear all scans", Icon::Trash, true, has, [] {
                     g_ui.alert(L"Clear all scans?", L"Scans you haven't saved will be lost.",
                                {L"Keep them", L"Clear all"}, [](int b) {
                                    if (b != 1) return;
                                    if (g_saving) {
                                        g_ui.toast(L"Still saving. Clear the scans when it's done.", 2);
                                        return;
                                    }
                                    LOG_UI("cleared all scans");
                                    for (auto& pg : g_pages) g_ui.forget("card." + std::to_string(pg->number));
                                    // free the GPU copies here, on the window's thread
                                    for (auto& pg : g_pages) { pg->gi_display.release(); pg->gi_thumb.release(); }
                                    g_pages.clear();
                                    g_selected = -1;
                                    show_glass();
                                }, 0, 0);
                 }});
    m.push_back({L"", Icon::Check, false, false, nullptr, true});
    m.push_back({g_motion ? L"Turn off background motion" : L"Turn on background motion", Icon::Layers, true, true, [] {
                     g_motion = !g_motion;
                     ini_set(L"motion", g_motion ? 1 : 0);
                     LOG_UI("background motion %s", g_motion ? "on" : "off");
                 }});
    m.push_back({L"", Icon::Check, false, false, nullptr, true});
    m.push_back({L"Enable scanner access", Icon::Shield, true, !g_simulate && !g_setup_running,
                 [] { run_access_setup(false); }});
    m.push_back({L"Remove scanner access", Icon::Plug, true, !g_simulate && !g_setup_running, [] {
                     g_ui.alert(L"Remove scanner access?",
                                L"Windows will treat the LiDE 50 as an unknown device again until you set up access.",
                                {L"Cancel", L"Remove"}, [](int b) { if (b == 1) run_access_setup(true); }, 0, 0);
                 }});
    m.push_back({L"Manual setup steps", Icon::Doc, true, true,
                 [] { g_ui.alert(L"Manual setup", usb_manual_setup_instructions(), {L"OK"}, nullptr); }});
    m.push_back({g_lide60 ? L"Use LiDE 50 settings (standard)" : L"Try LiDE 60 settings", Icon::Wand, true,
                 !g_engine.busy() && !g_engine.parking(), [] {
                     if (g_lide60) set_lide60_profile(false);
                     else ask_lide60_profile();
                 }});
    m.push_back({L"", Icon::Check, false, false, nullptr, true});
    m.push_back({L"Troubleshooting guide", Icon::Doc, true, true, [] { open_guide(); }});
    m.push_back({L"Help: scanner not found", Icon::Wand, true, true, [] { show_problem(help_not_found()); }});
    m.push_back({L"Help: colours look wrong", Icon::Wand, true, true, [] { show_problem(help_colours()); }});
    m.push_back({L"Help: noise or stretched scans", Icon::Wand, true, true,
                 [] { show_problem(help_noise_stretched(g_lide60)); }});
    m.push_back({L"Help: the app closes", Icon::Wand, true, true, [] { show_problem(help_crashes()); }});
    m.push_back({L"Copy a problem report", Icon::Doc, true, true, [] {
                     copy_problem_report(g_scanner_problem.empty() ? nullptr : &g_scanner_problem);
                 }});
    m.push_back({L"", Icon::Check, false, false, nullptr, true});
    m.push_back({L"Open the log file", Icon::Doc, true, true, [] {
                     ShellExecuteW(g_main, L"open", system_file(L"notepad.exe").c_str(),
                                   (L"\"" + log_path() + L"\"").c_str(), nullptr, SW_SHOWNORMAL);
                 }});
    m.push_back({L"Show the log in its folder", Icon::Layers, true, true, [] {
                     std::wstring args = L"/select,\"" + log_path() + L"\"";
                     ShellExecuteW(g_main, L"open", windows_file(L"explorer.exe").c_str(), args.c_str(), nullptr,
                                   SW_SHOWNORMAL);
                 }});
    m.push_back({L"Open the settings folder", Icon::Layers, true, true, [] {
                     ShellExecuteW(g_main, L"open", g_data_dir.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
                 }});
    m.push_back({L"", Icon::Check, false, false, nullptr, true});
    m.push_back({L"About LiDE50 Scan", Icon::Scan, true, true, [] { show_about(); }});
    g_ui.menu("more", anchor, std::move(m));
}

// --------------------------------------------------------------- engine

void on_engine_event(EngineEvent e, const std::string& text)
{
    static const char* names[] = {"Connected", "ConnectFailed", "ScanStarted", "ScanFinished",
                                  "ScanFailed", "ScanCancelled", "ButtonPressed", "Status",
                                  "Parking", "Idle", "Warning", "EngineStopped"};
    const int ei = static_cast<int>(e);
    const int name_count = static_cast<int>(sizeof(names) / sizeof(names[0]));
    logf(e == EngineEvent::ScanFailed || e == EngineEvent::ConnectFailed ? "WARN" : "UI", "event %s%s%s",
         (ei >= 0 && ei < name_count) ? names[ei] : "?", text.empty() ? "" : ": ", text.c_str());
    switch (e) {
        case EngineEvent::Connected:
            g_scanner_name = widen(text);
            set_scanner_state(ScannerUi::Ready, L"Ready");
            g_status.clear();
            g_sel.r = std::min(g_sel.r, g_engine.bed_width_mm());
            g_sel.b = std::min(g_sel.b, g_engine.bed_height_mm());
            if (g_area_idx == kAreaGlass || g_area_idx == kAreaCustom) apply_area_preset(kAreaGlass);
            else apply_area_preset(g_area_idx);
            break;
        case EngineEvent::ConnectFailed: {
            Problem p = g_engine.take_problem();
            if (p.empty()) p = problem_open_failed(0, text);
            g_scanner_problem = p;
            g_status.clear();
            set_scanner_state(p.fix == FixAction::EnableAccess && !g_simulate ? ScannerUi::NeedsSetup
                                                                              : ScannerUi::Error,
                              p.title);
            break;
        }
        case EngineEvent::Status:
            g_status = widen(text);
            redraw();
            break;
        case EngineEvent::ScanStarted:
            redraw();
            break;
        case EngineEvent::ScanFinished: {
            KillTimer(g_main, TIMER_LIVE);
            Image img = g_engine.take_result();
            g_status.clear();
            if (g_live_preview) {
                LOG_INFO("preview received: %d x %d px", img.width, img.height);
                g_preview = std::move(img);
                g_preview_area = {g_live_req.tl_x, g_live_req.tl_y, g_live_req.br_x, g_live_req.br_y};
                g_have_preview = true;
                g_preview_display_valid = false;
                ++g_preview_version;
                g_view = View::Glass;
                g_ui.toast(L"Preview ready. Drag on the glass to choose what to scan.", 1);
            } else {
                auto p = std::make_shared<Page>();
                p->raw = std::move(img);
                p->adj = g_default_adj;
                p->number = ++g_page_counter;
                p->born = g_ui.time;
                if (p->raw.channels == 1 && !p->adj.black_white) p->adj.grayscale = true;
                LOG_INFO("scan %d added: %d x %d px, %d channel(s), %d dpi", p->number, p->raw.width, p->raw.height,
                         p->raw.channels, p->raw.dpi);
                g_pages.push_back(std::move(p));
                show_page(static_cast<int>(g_pages.size()) - 1);
                g_list_target = 1e9f; // scroll the list to the new scan
                std::wstring s = L"Scan " + std::to_wstring(g_page_counter) + L" finished";
                if (!text.empty()) s += L" (" + widen(text) + L")";
                g_ui.toast(s, 1);
            }
            g_live = Image();
            g_gi_live.release();
            redraw();
            break;
        }
        case EngineEvent::ScanFailed: {
            KillTimer(g_main, TIMER_LIVE);
            g_live = Image();
            g_gi_live.release();
            if (g_view == View::Scanning) g_view = g_pages.empty() ? View::Glass : View::Page;
            if (g_view == View::Page && !selected_page()) g_view = View::Glass;
            g_status.clear();
            Problem p = g_engine.take_problem();
            if (p.empty()) p = problem_unexpected("during the scan", text);
            // "not connected" while a connection problem is known: show the real reason
            if (p.code == "USB-NOT-FOUND" && !g_scanner_problem.empty()) p = g_scanner_problem;
            show_problem(p, [] { retry_last_scan(); });
            if (!g_engine.connected()) {
                set_scanner_state(ScannerUi::Connecting, L"Reconnecting");
                g_usb_state = UsbAccessState::NotConnected;  // reconnect on the next check
                SetTimer(g_main, TIMER_USBCHECK, 1500, nullptr);
            }
            redraw();
            break;
        }
        case EngineEvent::Warning: {
            Problem p = g_engine.take_problem();
            if (!p.empty()) show_problem(p, [] { retry_last_scan(); });
            break;
        }
        case EngineEvent::EngineStopped: {
            KillTimer(g_main, TIMER_LIVE);
            g_live = Image();
            g_gi_live.release();
            if (g_view == View::Scanning) g_view = g_pages.empty() ? View::Glass : View::Page;
            if (g_view == View::Page && !selected_page()) g_view = View::Glass;
            g_status.clear();
            Problem p = g_engine.take_problem();
            if (p.empty()) p = problem_engine_stopped(text);
            g_scanner_problem = p;
            set_scanner_state(ScannerUi::Error, p.title);
            show_problem(p);
            redraw();
            break;
        }
        case EngineEvent::ScanCancelled:
            KillTimer(g_main, TIMER_LIVE);
            g_live = Image();
            g_gi_live.release();
            if (g_view == View::Scanning) g_view = selected_page() ? View::Page : View::Glass;
            if (g_view == View::Page && !selected_page()) g_view = View::Glass;
            g_status.clear();
            g_ui.toast(L"Scan cancelled", 2);
            redraw();
            break;
        case EngineEvent::Parking:
            g_status = L"Returning the scan head";
            redraw();
            break;
        case EngineEvent::Idle:
            g_status.clear();
            if (!g_engine.connected() && g_engine.thread_alive()) {
                // the connection was closed after a USB error: reconnect shortly
                set_scanner_state(ScannerUi::Connecting, L"Reconnecting");
                g_usb_state = UsbAccessState::NotConnected;
                SetTimer(g_main, TIMER_USBCHECK, 1500, nullptr);
            }
            redraw();
            break;
        case EngineEvent::ButtonPressed:
            if (!g_engine.busy() && g_engine.connected() && !g_ui.modal_open()) {
                g_ui.toast(L"Scanner button pressed", 0);
                start_scan(false);
            }
            break;
    }
}

// ================================================================= drawing

Ui& ui = g_ui;
Gfx& gx = g_gfx;

// ---------------------------------------------------------------- canvas

struct Geo { float x, y, s; }; // screen = x + mm * s

Geo glass_geo(const RectF& area)
{
    float bw = static_cast<float>(g_engine.bed_width_mm()), bh = static_cast<float>(g_engine.bed_height_mm());
    float m = 46.0f;
    float s = std::max(0.05f, std::min((area.w - 2 * m) / bw, (area.h - 2 * m - 30.0f) / bh));
    return {area.cx() - bw * s * 0.5f, area.y + (area.h - 30.0f) * 0.5f - bh * s * 0.5f, s};
}

enum Hit { HIT_NONE = 0, HIT_L = 1, HIT_T = 2, HIT_R = 4, HIT_B = 8, HIT_MOVE = 16 };

int hit_selection(const Geo& g, float px, float py)
{
    float l = g.x + static_cast<float>(g_sel.l) * g.s, r = g.x + static_cast<float>(g_sel.r) * g.s;
    float t = g.y + static_cast<float>(g_sel.t) * g.s, b = g.y + static_cast<float>(g_sel.b) * g.s;
    float tol = 8.0f;
    int h = 0;
    bool in_y = py >= t - tol && py <= b + tol, in_x = px >= l - tol && px <= r + tol;
    if (in_y && std::fabs(px - l) <= tol) h |= HIT_L;
    if (in_y && std::fabs(px - r) <= tol) h |= HIT_R;
    if (in_x && std::fabs(py - t) <= tol) h |= HIT_T;
    if (in_x && std::fabs(py - b) <= tol) h |= HIT_B;
    if (!h && px > l && px < r && py > t && py < b) h = HIT_MOVE;
    return h;
}

void info_pill(const RectF& area, const std::wstring& text)
{
    float tw = std::min(gx.text_width(text, 12.5f, 500), area.w - 60.0f);
    RectF r{area.cx() - tw * 0.5f - 18.0f, area.b() - 44.0f, tw + 36.0f, 32.0f};
    ui.glass(r, 16.0f, 0.8f, true);
    gx.text(text, r, 12.5f, 500, ui.t.text2, Align::Center, Align::Center);
}

void scan_glow(const RectF& img, float y)
{
    // the scan head: a bright line with a soft trail of light above it
    float trail = std::min(70.0f, y - img.y);
    if (trail > 1.0f)
        gx.fill_rrect_vgrad(RectF{img.x, y - trail, img.w, trail}, 0, ui.t.accent.with_a(0.0f), ui.t.accent.with_a(0.22f));
    gx.fill_rrect(RectF{img.x - 4.0f, y - 2.0f, img.w + 8.0f, 4.0f}, 2.0f, ui.t.accent.with_a(0.45f));
    gx.fill_rrect(RectF{img.x - 2.0f, y - 1.0f, img.w + 4.0f, 2.0f}, 1.0f, Color::hex(0xFFFFFF, 0.95f));
}

// uploads newly scanned rows of the live image to the GPU
void sync_live_bitmap()
{
    if (g_live.empty()) return;
    if (!g_gi_live.bmp || g_gi_live.device_gen != gx.device_generation()) {
        gx.update_image(g_gi_live, g_live, g_live_gen);
        g_live_rows_uploaded = g_live_rows_done;
    } else if (g_live_rows_uploaded < g_live_rows_done) {
        gx.update_image_rows(g_gi_live, g_live, g_live_rows_uploaded, g_live_rows_done);
        g_live_rows_uploaded = g_live_rows_done;
    }
}

void draw_glass_view(const RectF& area, float vis)
{
    Geo g = glass_geo(area);
    float bw = static_cast<float>(g_engine.bed_width_mm()), bh = static_cast<float>(g_engine.bed_height_mm());
    RectF bed{g.x, g.y, bw * g.s, bh * g.s};
    RectF body = bed.inset(-18.0f);
    body.h += 10.0f;

    // scanner body
    gx.shadow(body, 22.0f, 26.0f, ui.t.shadow.alpha(1.2f), 12.0f);
    gx.fill_rrect_vgrad(body, 22.0f, lerp(ui.t.scanner_body, Color::hex(0xFFFFFF), 0.10f), ui.t.scanner_body);
    gx.stroke_rrect_vgrad(body.inset(0.75f), 21.0f, Color::hex(0xFFFFFF, 0.22f), Color::hex(0xFFFFFF, 0.02f), 1.2f);
    bool on = g_engine.connected();
    float pulse = g_engine.busy() ? 0.5f + 0.5f * std::sin(static_cast<float>(ui.time) * 5.0f) : 1.0f;
    gx.fill_ellipse(body.cx(), body.b() - 8.0f, 2.6f, 2.6f,
                    on ? ui.t.success.alpha(0.5f + 0.5f * pulse) : Color::hex(0x777777, 0.6f));

    // glass
    gx.fill_rrect(bed, 6.0f, ui.t.scanner_glass);
    const bool busy = g_engine.busy();
    const bool live_preview = busy && g_live_preview && !g_live.empty();
    if (live_preview) {
        const ScanRequest& r = g_live_req;
        RectF dst{g.x + static_cast<float>(r.tl_x) * g.s, g.y + static_cast<float>(r.tl_y) * g.s,
                  static_cast<float>(r.br_x - r.tl_x) * g.s, static_cast<float>(r.br_y - r.tl_y) * g.s};
        float frac = static_cast<float>(g_live_rows_done) / std::max(1, g_live.height);
        RectF part = dst;
        part.h = dst.h * frac;
        if (g_live_rows_done > 0) {
            sync_live_bitmap();
            RectF src{0, 0, static_cast<float>(g_live.width), static_cast<float>(g_live_rows_done)};
            gx.draw_image(g_gi_live, part, 1.0f, 0.0f, &src);
        }
        scan_glow(dst, part.b());
        ui.request_frame();
    } else if (g_have_preview) {
        if (!g_preview_display_valid || g_preview_display_adj != g_default_adj) {
            Adjustments a = g_default_adj;
            a.rotation = 0;
            a.flip_h = false;
            g_preview_display = apply_adjustments(g_preview, a, 1.0);
            g_preview_display_adj = g_default_adj;
            g_preview_display_valid = true;
            ++g_preview_version;
        }
        gx.update_image(g_gi_preview, g_preview_display, g_preview_version);
        RectF dst{g.x + static_cast<float>(g_preview_area.l) * g.s, g.y + static_cast<float>(g_preview_area.t) * g.s,
                  static_cast<float>(g_preview_area.r - g_preview_area.l) * g.s,
                  static_cast<float>(g_preview_area.b - g_preview_area.t) * g.s};
        gx.draw_image(g_gi_preview, dst, 1.0f, 5.0f);
    } else {
        std::wstring t = g_engine.connected()
                             ? L"Place your page face down in the blue corner,\nthen press Preview."
                             : L"The scanner glass shows up here\nonce the LiDE 50 is connected.";
        gx.text(t, bed.inset(20.0f), 14.0f, 500, ui.t.text2.alpha(0.9f), Align::Center, Align::Center, true);
    }
    // glass reflection
    gx.fill_rrect_vgrad(RectF{bed.x, bed.y, bed.w, bed.h * 0.35f}, 6.0f, Color::hex(0xFFFFFF, 0.10f),
                        Color::hex(0xFFFFFF, 0.0f));
    gx.stroke_rrect(bed, 6.0f, Color::hex(0x000000, 0.25f), 1.0f);

    // alignment corner
    gx.line(bed.x + 3, bed.y + 3, bed.x + 22, bed.y + 3, ui.t.accent, 3.0f);
    gx.line(bed.x + 3, bed.y + 3, bed.x + 3, bed.y + 22, ui.t.accent, 3.0f);

    // selection
    if (!live_preview) {
        float l = g.x + static_cast<float>(g_sel.l) * g.s, t = g.y + static_cast<float>(g_sel.t) * g.s;
        float r = g.x + static_cast<float>(g_sel.r) * g.s, b = g.y + static_cast<float>(g_sel.b) * g.s;
        bool whole = g_sel.l <= 0.01 && g_sel.t <= 0.01 && g_sel.r >= bw - 0.01 && g_sel.b >= bh - 0.01;
        float wa = ui.anim("sel.whole", whole ? 0.0f : 1.0f, 12.0f);
        if (wa > 0.01f) {
            Color d = ui.t.dim.with_a(0.42f * wa);
            gx.fill_rect(RectF{bed.x, bed.y, bed.w, t - bed.y}, d);
            gx.fill_rect(RectF{bed.x, b, bed.w, bed.b() - b}, d);
            gx.fill_rect(RectF{bed.x, t, l - bed.x, b - t}, d);
            gx.fill_rect(RectF{r, t, bed.r() - r, b - t}, d);
        }
        RectF sr{l, t, r - l, b - t};
        gx.stroke_rrect(sr.inset(-1.0f), 4.0f, Color::hex(0xFFFFFF, 0.8f), 3.0f);
        gx.stroke_rrect(sr.inset(-1.0f), 4.0f, ui.t.accent, 1.8f);
        float hx[3] = {l, (l + r) * 0.5f, r}, hy[3] = {t, (t + b) * 0.5f, b};
        int hover_hit = ((!busy || g_engine.parking()) && ui.mouse_inside && area.contains(ui.mx, ui.my) && !ui.modal_open() &&
                         !ui.popover_open())
                            ? (g_drag_mode ? g_drag_mode : hit_selection(g, ui.mx, ui.my))
                            : 0;
        for (int xi = 0; xi < 3; ++xi)
            for (int yi = 0; yi < 3; ++yi) {
                if (xi == 1 && yi == 1) continue;
                int code = (xi == 0 ? HIT_L : xi == 2 ? HIT_R : 0) | (yi == 0 ? HIT_T : yi == 2 ? HIT_B : 0);
                bool hot = hover_hit && (hover_hit & code) == code && hover_hit != HIT_MOVE;
                float hv = ui.anim("h" + std::to_string(code), hot ? 1.0f : 0.0f, 18.0f);
                float rad = 5.0f + 2.5f * hv;
                gx.shadow(RectF{hx[xi] - rad, hy[yi] - rad, rad * 2, rad * 2}, rad, 3.0f, ui.t.shadow.alpha(0.8f), 1.0f);
                gx.fill_ellipse(hx[xi], hy[yi], rad, rad, Color::hex(0xFFFFFF));
                gx.stroke_ellipse(hx[xi], hy[yi], rad - 1.0f, rad - 1.0f, ui.t.accent, 1.6f);
            }
    }

    std::wstring info;
    if (live_preview) {
        int pct = g_live_lines_total > 0 ? g_live_lines_done * 100 / g_live_lines_total : 0;
        info = L"Previewing the glass, " + std::to_wstring(pct) + L"%";
    } else if (busy && g_engine.parking()) {
        info = L"Returning the scan head to the start. You can choose the next area now.";
    } else if (busy) {
        info = L"Warming up the lamp and calibrating";
    } else {
        wchar_t buf[160];
        swprintf(buf, 160, L"Scan area %.0f × %.0f mm. Drag on the glass to choose what to scan.",
                 g_sel.r - g_sel.l, g_sel.b - g_sel.t);
        info = buf;
    }
    info_pill(area, info);

    // interaction
    if (vis > 0.99f && (!busy || g_engine.parking())) {
        int h = hit_selection(g, ui.mx, ui.my);
        // a selection that covers the whole glass can't be moved, so dragging
        // inside it draws a new area instead
        bool whole_glass = g_sel.l <= 0.5 && g_sel.t <= 0.5 && g_sel.r >= bw - 0.5 && g_sel.b >= bh - 0.5;
        if (whole_glass && h == HIT_MOVE) h = HIT_NONE;
        if (ui.press("canvas.glass", area)) {
            g_drag_mode = h;
            if (!g_drag_mode) {
                double mx = std::clamp((ui.mx - g.x) / g.s, 0.0f, bw);
                double my = std::clamp((ui.my - g.y) / g.s, 0.0f, bh);
                g_sel = {mx, my, mx, my};
                g_drag_mode = HIT_R | HIT_B;
            }
            g_drag_orig = g_sel;
            g_drag_x = ui.mx;
            g_drag_y = ui.my;
        }
        int show = ui.dragging("canvas.glass") ? g_drag_mode : (ui.hover("canvas.glass", area) ? h : -1);
        if (show >= 0) {
            if (show == HIT_MOVE) ui.set_cursor(IDC_SIZEALL);
            else if (show == (HIT_L | HIT_T) || show == (HIT_R | HIT_B)) ui.set_cursor(IDC_SIZENWSE);
            else if (show == (HIT_R | HIT_T) || show == (HIT_L | HIT_B)) ui.set_cursor(IDC_SIZENESW);
            else if (show & (HIT_L | HIT_R)) ui.set_cursor(IDC_SIZEWE);
            else if (show & (HIT_T | HIT_B)) ui.set_cursor(IDC_SIZENS);
            else ui.set_cursor(IDC_CROSS);
        }
        if (ui.dragging("canvas.glass")) {
            double dx = (ui.mx - g_drag_x) / g.s, dy = (ui.my - g_drag_y) / g.s;
            RectMM s = g_drag_orig;
            if (g_drag_mode == HIT_MOVE) {
                double w = s.r - s.l, hh = s.b - s.t;
                s.l = std::clamp(s.l + dx, 0.0, bw - w);
                s.t = std::clamp(s.t + dy, 0.0, bh - hh);
                s.r = s.l + w;
                s.b = s.t + hh;
            } else {
                if (g_drag_mode & HIT_L) s.l = std::clamp(s.l + dx, 0.0, static_cast<double>(bw));
                if (g_drag_mode & HIT_R) s.r = std::clamp(s.r + dx, 0.0, static_cast<double>(bw));
                if (g_drag_mode & HIT_T) s.t = std::clamp(s.t + dy, 0.0, static_cast<double>(bh));
                if (g_drag_mode & HIT_B) s.b = std::clamp(s.b + dy, 0.0, static_cast<double>(bh));
            }
            g_sel = s;
            g_area_idx = kAreaCustom;
        } else if (g_drag_mode && ui.released) {
            if (g_sel.l > g_sel.r) std::swap(g_sel.l, g_sel.r);
            if (g_sel.t > g_sel.b) std::swap(g_sel.t, g_sel.b);
            if (g_sel.r - g_sel.l < 5 || g_sel.b - g_sel.t < 5) {
                g_sel = {0, 0, bw, bh};
                g_area_idx = kAreaGlass;
            }
            LOG_UI("scan area set to %.1f,%.1f - %.1f,%.1f mm", g_sel.l, g_sel.t, g_sel.r, g_sel.b);
            g_drag_mode = 0;
        }
    }
}

void image_layout(const RectF& area, float iw, float ih, RectF& dst, float& scale)
{
    float m = 34.0f;
    float fit = std::max(0.01f, std::min((area.w - 2 * m) / iw, (area.h - 2 * m - 40.0f) / ih));
    scale = g_zoom > 0 ? g_zoom : fit;
    float w = iw * scale, h = ih * scale;
    dst = {area.cx() - w * 0.5f + g_pan_x, area.y + (area.h - 40.0f) * 0.5f - h * 0.5f + g_pan_y, w, h};
}

void draw_page_view(const RectF& area, float vis)
{
    Page* p = selected_page();
    if (!p) return;
    ensure_page_display(*p);
    gx.update_image(p->gi_display, p->display, (static_cast<std::uint64_t>(p->number) << 32) | p->version);
    RectF dst;
    float scale;
    image_layout(area, static_cast<float>(p->display.width), static_cast<float>(p->display.height), dst, scale);
    ui.push_clip(area);
    gx.shadow(dst, 10.0f, 24.0f, ui.t.shadow.alpha(1.1f), 10.0f);
    gx.draw_image(p->gi_display, dst, 1.0f, 10.0f, nullptr, scale < 2.5f);
    gx.stroke_rrect(dst.inset(0.5f), 10.0f, ui.t.border, 1.0f);
    ui.pop_clip();

    int fw = p->raw.width, fh = p->raw.height;
    if (p->adj.rotation % 180 != 0) std::swap(fw, fh);
    const wchar_t* mode = p->adj.black_white ? L"black & white" : (p->adj.grayscale || p->raw.channels == 1) ? L"grayscale" : L"color";
    wchar_t buf[200];
    swprintf(buf, 200, L"Scan %d, %d × %d pixels at %d dpi in %ls. Scroll to zoom, double-click to fit.",
             p->number, fw, fh, p->raw.dpi, mode);
    info_pill(area, buf);

    if (vis > 0.99f) {
        if (ui.hover("canvas.page", area)) {
            ui.set_cursor(ui.dragging("canvas.page") ? IDC_SIZEALL : IDC_HAND);
            if (ui.wheel != 0) {
                float ns = std::clamp(scale * (ui.wheel > 0 ? 1.25f : 0.8f), 0.02f, 16.0f);
                float ix = (ui.mx - dst.x) / scale, iy = (ui.my - dst.y) / scale;
                g_zoom = ns;
                float nw = p->display.width * ns, nh = p->display.height * ns;
                g_pan_x = ui.mx - ix * ns - (area.cx() - nw * 0.5f);
                g_pan_y = ui.my - iy * ns - (area.y + (area.h - 40.0f) * 0.5f - nh * 0.5f);
                ui.wheel = 0;
            }
            if (ui.dbl) { g_zoom = 0; g_pan_x = g_pan_y = 0; }
        }
        if (ui.press("canvas.page", area)) { g_drag_x = ui.mx; g_drag_y = ui.my; }
        if (ui.dragging("canvas.page")) {
            g_pan_x += ui.mx - g_drag_x;
            g_pan_y += ui.my - g_drag_y;
            g_drag_x = ui.mx;
            g_drag_y = ui.my;
        }
    }
}

void draw_scanning_view(const RectF& area)
{
    int pct = g_live_lines_total > 0 ? g_live_lines_done * 100 / g_live_lines_total : 0;
    if (!g_live.empty()) {
        RectF dst;
        float scale;
        float sz = g_zoom;
        float px = g_pan_x, py = g_pan_y;
        g_zoom = 0; g_pan_x = g_pan_y = 0;
        image_layout(area, static_cast<float>(g_live.width), static_cast<float>(g_live.height), dst, scale);
        g_zoom = sz; g_pan_x = px; g_pan_y = py;
        gx.shadow(dst, 10.0f, 24.0f, ui.t.shadow.alpha(1.1f), 10.0f);
        gx.fill_rrect(dst, 10.0f, ui.t.glass_strong);
        float frac = static_cast<float>(g_live_rows_done) / std::max(1, g_live.height);
        if (g_live_rows_done > 0) {
            sync_live_bitmap();
            RectF part = dst;
            part.h = dst.h * frac;
            RectF src{0, 0, static_cast<float>(g_live.width), static_cast<float>(g_live_rows_done)};
            gx.draw_image(g_gi_live, part, 1.0f, 0.0f, &src);
        }
        gx.stroke_rrect(dst.inset(0.5f), 10.0f, ui.t.border, 1.0f);
        scan_glow(dst, dst.y + dst.h * frac);
    } else {
        // warming up: a calm breathing glass sheet
        float br = 0.5f + 0.5f * std::sin(static_cast<float>(ui.time) * 2.4f);
        RectF r{area.cx() - 140.0f, area.cy() - 110.0f, 280.0f, 180.0f};
        ui.glass(r, 22.0f, 1.0f, true);
        gx.fill_rrect(r.inset(30.0f, 70.0f), 4.0f, ui.t.accent.alpha(0.25f + 0.35f * br));
        gx.text(L"Warming up the lamp", RectF{r.x, r.b() + 12.0f, r.w, 24.0f}, 14.0f, 600, ui.t.text, Align::Center);
    }
    wchar_t buf[120];
    if (g_live.empty()) swprintf(buf, 120, L"Calibrating for %d dpi. This takes a few seconds.", g_live_req.dpi);
    else swprintf(buf, 120, L"Scanning at %d dpi, %d%%. Press Esc to cancel.", g_live_req.dpi, pct);
    info_pill(area, buf);
    ui.request_frame();
}

void draw_canvas(const RectF& area)
{
    float vg = ui.anim("view.glass", g_view == View::Glass ? 1.0f : 0.0f, 10.0f);
    float vp = ui.anim("view.page", g_view == View::Page ? 1.0f : 0.0f, 10.0f);
    float vs = ui.anim("view.scan", g_view == View::Scanning ? 1.0f : 0.0f, 10.0f);
    auto layer = [&](float v, auto&& fn) {
        if (v < 0.01f) return;
        float s = 0.97f + 0.03f * v;
        gx.push_opacity(v);
        gx.set_transform(D2D1::Matrix3x2F::Scale(s, s, D2D1::Point2F(area.cx(), area.cy())));
        fn();
        gx.reset_transform();
        gx.pop_opacity();
    };
    layer(vg, [&] { draw_glass_view(area, vg); });
    layer(vp, [&] { draw_page_view(area, vp); });
    layer(vs, [&] { draw_scanning_view(area); });
}

// --------------------------------------------------------------- sidebar

float g_y;          // layout cursor
float g_x0, g_w;    // content column

// ------------------------------------------------------------- saving progress

// Read once per frame, so the bars in the sidebar and over the canvas always agree.
float g_save_frac_shown = 0.0f;
int g_save_file_shown = 1;

void update_save_shown()
{
    g_save_frac_shown = ui.anim("save.frac", static_cast<float>(g_save_progress.fraction()), 10.0f);
    g_save_file_shown = g_save_file.load();
}

// What the save is doing, for the bars: "Saving 47%", "Saving file 2 of 3 · 47%",
// "Saving 3 scans · 47%".
std::wstring save_label(int pct, bool with_pct = true)
{
    std::wstring s = L"Saving";
    if (g_save_files > 1)
        s += L" file " + std::to_wstring(std::clamp(g_save_file_shown, 1, g_save_files)) + L" of " +
             std::to_wstring(g_save_files);
    else if (g_save_scans > 1)
        s += L" " + std::to_wstring(g_save_scans) + L" scans";
    if (with_pct) s += (g_save_files > 1 || g_save_scans > 1 ? L" \u00B7 " : L" ") + std::to_wstring(pct) + L"%";
    return s;
}

// A filled pill like the scan progress in the toolbar.
void draw_progress_pill(const RectF& pc, float frac, const std::wstring& label, bool failed)
{
    const float rad = pc.h * 0.5f;
    gx.fill_rrect(pc, rad, ui.t.track);
    if (frac > 0.005f) {
        RectF fill{pc.x, pc.y, std::max(pc.h, pc.w * frac), pc.h};
        if (failed) gx.fill_rrect(fill, rad, ui.t.danger);
        else gx.fill_rrect_hgrad(fill, rad, ui.t.accent, ui.t.accent2);
        gx.fill_rrect_vgrad(RectF{fill.x, fill.y, fill.w, fill.h * 0.55f}, rad, Color::hex(0xFFFFFF, 0.35f),
                            Color::hex(0xFFFFFF, 0.0f));
    }
    if (!failed) {
        float sx = pc.x + std::fmod(static_cast<float>(ui.time) * 160.0f, pc.w + 120.0f) - 60.0f;
        gx.fill_rrect_radial(pc, rad, sx, pc.cy(), 70.0f, Color::hex(0xFFFFFF, 0.28f), Color::hex(0xFFFFFF, 0.0f));
    }
    gx.stroke_rrect_vgrad(pc.inset(0.6f), rad, ui.t.rim_top, ui.t.rim_bottom, 1.0f);
    if (!label.empty()) {
        Color lc = frac > 0.5f ? ui.t.on_accent : ui.t.text;
        gx.text(label, pc, 13.0f, 600, lc, Align::Center, Align::Center);
    }
}

// The floating "Saving" capsule over the bottom of the canvas, where the "Saved" message
// appears afterwards. It's there whatever part of the sidebar is in view.
void draw_save_hud(const RectF& canvas)
{
    // goes quickly once done: the "Saved" message takes its place
    float a = ui.anim("save.hud", g_saving ? 1.0f : 0.0f, g_saving ? 10.0f : 14.0f);
    if (a < 0.01f) return;
    ui.request_frame();
    const float frac = (g_saving || g_save_failed) ? g_save_frac_shown : 1.0f;
    const int pct = static_cast<int>(frac * 100.0f + 0.5f);
    const float w = std::min(360.0f, canvas.w - 40.0f), h = 58.0f;
    RectF r{canvas.cx() - w * 0.5f, gx.height() - 116.0f - h + 14.0f * (1.0f - a), w, h};
    gx.push_opacity(a * a);
    ui.glass_overlay(r, 20.0f, 1.2f);
    RectF ic{r.x + 16.0f, r.y + 13.0f, 20.0f, 20.0f};
    gx.icon(Icon::Save, ic, g_save_failed ? ui.t.danger : ui.t.accent, 1.8f);
    std::wstring label = g_saving ? save_label(pct, false) : g_save_failed ? std::wstring(L"Not saved")
                                                                           : std::wstring(L"Saved");
    gx.text(label, RectF{ic.r() + 10.0f, r.y + 10.0f, w - 120.0f, 26.0f}, 13.5f, 600, ui.t.text, Align::Start,
            Align::Center);
    gx.text(std::to_wstring(pct) + L"%", RectF{r.r() - 76.0f, r.y + 10.0f, 60.0f, 26.0f}, 13.5f, 700,
            g_save_failed ? ui.t.danger : ui.t.accent, Align::End, Align::Center);
    draw_progress_pill(RectF{r.x + 16.0f, r.y + 40.0f, w - 32.0f, 8.0f}, frac, L"", g_save_failed);
    gx.pop_opacity();
}

// The progress on the app's taskbar button, so it shows while the window is minimized.
ITaskbarList3* g_taskbar = nullptr;
bool g_taskbar_tried = false;
int g_taskbar_shown = -2;   // last value sent: -1 off, 0..1000 progress, 1001 error

void taskbar_progress(int value)
{
    if (value == g_taskbar_shown) return;
    if (!g_taskbar && !g_taskbar_tried) {
        g_taskbar_tried = true;
        if (FAILED(CoCreateInstance(CLSID_TaskbarList, nullptr, CLSCTX_INPROC_SERVER, IID_ITaskbarList3,
                                    reinterpret_cast<void**>(&g_taskbar))) ||
            !g_taskbar || FAILED(g_taskbar->HrInit())) {
            if (g_taskbar) g_taskbar->Release();
            g_taskbar = nullptr;
            LOG_INFO("taskbar progress isn't available");
        }
    }
    g_taskbar_shown = value;
    if (!g_taskbar || !g_main) return;
    if (value < 0) {
        g_taskbar->SetProgressState(g_main, TBPF_NOPROGRESS);
    } else if (value > 1000) {
        g_taskbar->SetProgressState(g_main, TBPF_ERROR);
        g_taskbar->SetProgressValue(g_main, 1000, 1000);
    } else {
        g_taskbar->SetProgressState(g_main, TBPF_NORMAL);
        g_taskbar->SetProgressValue(g_main, static_cast<ULONGLONG>(value), 1000);
    }
}

void section_title(const std::wstring& title, const std::wstring& right = L"")
{
    g_y += 10.0f;
    gx.text(title, RectF{g_x0 + 2.0f, g_y, g_w, 22.0f}, 15.0f, 600, ui.t.text, Align::Start, Align::Center);
    if (!right.empty())
        gx.text(right, RectF{g_x0, g_y, g_w - 2.0f, 22.0f}, 12.0f, 500, ui.t.text2, Align::End, Align::Center);
    g_y += 30.0f;
}

void labeled_dropdown(const std::string& id, const std::wstring& label, const std::vector<std::wstring>& items,
                      int sel, std::function<void(int)> pick, bool enabled = true)
{
    gx.text(label, RectF{g_x0 + 2.0f, g_y, 100.0f, 34.0f}, 13.0f, 400, enabled ? ui.t.text : ui.t.text3, Align::Start,
            Align::Center);
    ui.dropdown(id, RectF{g_x0 + 104.0f, g_y, g_w - 104.0f, 34.0f}, items, sel, std::move(pick), enabled);
    g_y += 42.0f;
}

void adjustments_changed()
{
    if (!selected_page()) g_preview_display_valid = false;
    redraw();
}

void draw_sidebar(const RectF& panel)
{
    ui.glass(panel, 28.0f, 1.3f, false, 0.25f);
    RectF view = panel.inset(0.0f, 14.0f);
    float max_scroll = std::max(0.0f, g_side_content - view.h);
    if (ui.mouse_inside && panel.contains(ui.mx, ui.my) && ui.wheel != 0 && !ui.modal_open() && !ui.popover_open()) {
        g_side_target -= ui.wheel * 70.0f;
        g_side_scroll_time = ui.time;
        ui.wheel = 0;
    }
    g_side_target = std::clamp(g_side_target, 0.0f, max_scroll);
    g_side_scroll = ui.anim("side.scroll", g_side_target, 16.0f);

    ui.push_clip(view);
    g_x0 = panel.x + 18.0f;
    g_w = panel.w - 36.0f;
    g_y = view.y + 6.0f - g_side_scroll;
    const float y_start = g_y;

    // ---- header: app identity + scanner status
    RectF badge{g_x0, g_y, 40.0f, 40.0f};
    gx.shadow(badge, 12.0f, 8.0f, ui.t.accent.alpha(0.35f), 3.0f);
    gx.fill_rrect_hgrad(badge, 12.0f, ui.t.accent, ui.t.accent2);
    gx.fill_rrect_vgrad(RectF{badge.x, badge.y, badge.w, 22.0f}, 12.0f, Color::hex(0xFFFFFF, 0.35f), Color::hex(0xFFFFFF, 0.0f));
    gx.icon(Icon::Scan, badge.inset(9.0f), Color::hex(0xFFFFFF), 1.8f);
    gx.text(L"LiDE50 Scan", RectF{g_x0 + 52.0f, g_y - 1.0f, g_w - 52.0f, 22.0f}, 18.0f, 700, ui.t.text, Align::Start,
            Align::Center);
    Color dot = ui.t.text3;
    bool pulse = false;
    switch (g_scanner_ui) {
        case ScannerUi::Ready: dot = g_engine.busy() ? ui.t.accent : ui.t.success; pulse = g_engine.busy(); break;
        case ScannerUi::NeedsSetup: dot = ui.t.warning; break;
        case ScannerUi::Connecting: case ScannerUi::Searching: dot = ui.t.accent; pulse = true; break;
        case ScannerUi::Error: dot = ui.t.danger; break;
        default: break;
    }
    std::wstring status = g_scanner_detail;
    if (g_scanner_ui == ScannerUi::Ready) {
        status = g_simulate ? L"Ready (simulated scanner)" : g_fake_usb ? L"Ready (test device)" : L"Canon LiDE 50 ready";
        if (g_engine.busy()) status = g_status.empty() ? L"Working" : g_status;
        else if (!g_status.empty()) status = g_status;
    }
    float pa = pulse ? 0.45f + 0.55f * (0.5f + 0.5f * std::sin(static_cast<float>(ui.time) * 4.0f)) : 1.0f;
    if (pulse) ui.request_frame();
    gx.fill_ellipse(g_x0 + 56.0f, g_y + 30.0f, 4.0f, 4.0f, dot.alpha(pa));
    gx.text(status, RectF{g_x0 + 66.0f, g_y + 21.0f, g_w - 66.0f, 18.0f}, 12.5f, 500, ui.t.text2, Align::Start,
            Align::Center);
    g_y += 52.0f;

    if (g_scanner_ui == ScannerUi::NeedsSetup || g_scanner_ui == ScannerUi::NotFound ||
        g_scanner_ui == ScannerUi::Error) {
        const Problem& sp = g_scanner_problem;
        std::wstring msg = !sp.empty() && g_scanner_ui != ScannerUi::NotFound ? sp.what
                           : g_scanner_ui == ScannerUi::NeedsSetup
                               ? L"Windows needs your permission once so LiDE50 Scan can talk to the scanner."
                           : g_scanner_ui == ScannerUi::NotFound
                               ? L"Connect the scanner with its USB cable. It's powered over USB, so there's no power cable."
                               : std::wstring(L"The scanner couldn't be opened.");
        const bool enable = g_scanner_ui == ScannerUi::NeedsSetup && !g_simulate;
        const bool help = !sp.empty();
        float th = gx.text_height(msg, 12.5f, 400, g_w - 28.0f);
        float gh = th + 28.0f + (enable ? 46.0f : 0.0f) + (help ? 42.0f : 0.0f);
        RectF grp{g_x0, g_y, g_w, gh};
        ui.group(grp, 14.0f);
        gx.text(msg, RectF{grp.x + 14.0f, grp.y + 14.0f, g_w - 28.0f, th + 2.0f}, 12.5f, 400, ui.t.text2,
                Align::Start, Align::Start, true);
        float by = grp.y + 14.0f + th + 10.0f;
        if (enable) {
            std::wstring label = g_setup_running ? L"Waiting for Windows"
                                 : (!sp.empty() && sp.fix == FixAction::EnableAccess && !sp.fix_label.empty())
                                     ? sp.fix_label
                                     : std::wstring(L"Enable scanner access");
            if (ui.button("enable", RectF{grp.x + 14.0f, by, g_w - 28.0f, 36.0f}, label, Icon::Shield, true,
                          ButtonStyle::Primary, !g_setup_running)) {
                LOG_UI("clicked 'Enable scanner access'");
                ui.defer([] { run_access_setup(false); });
            }
            by += 46.0f;
        }
        if (help) {
            if (ui.button("problem.help", RectF{grp.x + 14.0f, by, g_w - 28.0f, 32.0f}, L"What to try", Icon::Wand,
                          true, ButtonStyle::Glass)) {
                LOG_UI("clicked 'What to try' for %s", sp.code.c_str());
                ui.defer([] {
                    show_problem(g_scanner_problem, [] {
                        g_usb_state = UsbAccessState::NotConnected;
                        check_scanner();
                    });
                });
            }
        }
        g_y += gh + 8.0f;
    }

    // ---- scan settings
    section_title(L"Scan");
    {
        int sel = mode_of(current_adj(), selected_page() ? selected_page()->raw.channels : 3);
        if (ui.segmented("mode", RectF{g_x0, g_y, g_w, 34.0f}, {L"Color", L"Grayscale", L"Black & white"}, sel)) {
            Adjustments& a = current_adj();
            a.grayscale = sel == 1;
            a.black_white = sel == 2;
            if (!selected_page()) ini_set(L"mode", sel);
            LOG_UI("color mode set to %d", sel);
            adjustments_changed();
        }
        g_y += 44.0f;
    }
    {
        std::vector<std::wstring> res;
        for (int r : kResolutions) {
            std::wstring s = std::to_wstring(r) + L" dpi";
            if (r == 75) s += L", screen";
            if (r == 300) s += L", documents";
            if (r == 600) s += L", photos";
            if (r == 2400) s += L", slowest";
            res.push_back(s);
        }
        labeled_dropdown("dpi", L"Resolution", res, g_dpi_idx, [](int i) {
            g_dpi_idx = i;
            ini_set(L"dpi", kResolutions[i]);
            LOG_UI("resolution set to %d dpi", kResolutions[i]);
        });
        std::vector<std::wstring> areas;
        for (auto& a : kAreas) areas.push_back(a.name);
        labeled_dropdown("area", L"Area", areas, g_area_idx, [](int i) {
            LOG_UI("scan area preset %d", i);
            if (i != kAreaCustom) apply_area_preset(i);
            else g_area_idx = i;
            show_glass();
        });
    }
    if (ui.button("detect", RectF{g_x0, g_y, g_w, 34.0f}, L"Find the page on the preview", Icon::Wand, true,
                  ButtonStyle::Glass, g_have_preview && (!g_engine.busy() || g_engine.parking()),
                  L"Sets the scan area to what's on the glass")) {
        int x, y, w, h;
        if (detect_content(g_preview, x, y, w, h)) {
            double mmpp = 25.4 / std::max(1, g_preview.dpi);
            g_sel = {g_preview_area.l + x * mmpp, g_preview_area.t + y * mmpp, g_preview_area.l + (x + w) * mmpp,
                     g_preview_area.t + (y + h) * mmpp};
            g_area_idx = kAreaCustom;
            show_glass();
            ui.toast(L"Scan area set to the page on the glass", 1);
            LOG_UI("auto-detected page: %.1f,%.1f - %.1f,%.1f mm", g_sel.l, g_sel.t, g_sel.r, g_sel.b);
        } else {
            ui.toast(L"No page found on the preview. Drag on the glass instead.", 2);
        }
    }
    g_y += 42.0f;
    {
        double w = g_sel.r - g_sel.l, h = g_sel.b - g_sel.t;
        int dpi = ui_dpi();
        long long pw = static_cast<long long>(w / 25.4 * dpi), ph = static_cast<long long>(h / 25.4 * dpi);
        double mb = pw * ph * (next_scan_mode() == ColorMode::Color ? 3 : 1) / 1048576.0;
        wchar_t buf[200];
        swprintf(buf, 200, L"%.0f × %.0f mm at %d dpi gives %lld × %lld pixels, about %.0f MB.", w, h, dpi,
                 pw, ph, std::max(1.0, mb));
        float th = gx.text_height(buf, 12.0f, 400, g_w - 4.0f);
        gx.text(buf, RectF{g_x0 + 2.0f, g_y, g_w - 4.0f, th + 2.0f}, 12.0f, 400, ui.t.text2, Align::Start, Align::Start,
                true);
        g_y += th + 10.0f;
    }

    // ---- adjustments
    Page* page = selected_page();
    section_title(L"Adjust", page ? L"Scan " + std::to_wstring(page->number) : L"Next scan");
    {
        Adjustments& a = current_adj();
        bool bw = a.black_white;
        bool color = !a.grayscale && !a.black_white && (!page || page->raw.channels == 3);
        auto num = [](int v, bool sign) {
            wchar_t b[16];
            swprintf(b, 16, sign ? L"%+d" : L"%d", v);
            return std::wstring(b);
        };
        RectF row{g_x0 + 2.0f, g_y, g_w - 4.0f, 44.0f};
        bool ch = false;
        ch |= ui.slider("brightness", row, L"Brightness", a.brightness, -100, 100, 0, num(a.brightness, true), true, true);
        row.y += 50.0f;
        ch |= ui.slider("contrast", row, L"Contrast", a.contrast, -100, 100, 0, num(a.contrast, true), true, true);
        row.y += 50.0f;
        ch |= ui.slider("saturation", row, L"Saturation", a.saturation, -100, 100, 0, num(a.saturation, true), color, true);
        row.y += 50.0f;
        wchar_t gb[16];
        swprintf(gb, 16, L"%.2f", a.gamma / 100.0);
        ch |= ui.slider("gamma", row, L"Midtones", a.gamma, 30, 300, 100, gb);
        row.y += 50.0f;
        ch |= ui.slider("sharpness", row, L"Sharpness", a.sharpness, 0, 100, 0, num(a.sharpness, false));
        row.y += 50.0f;
        ch |= ui.slider("denoise", row, L"Noise reduction", a.denoise, 0, 100, 0, num(a.denoise, false));
        row.y += 50.0f;
        ch |= ui.slider("threshold", row, L"Black & white threshold", a.threshold, 1, 254, 128, num(a.threshold, false), bw);
        row.y += 54.0f;
        g_y = row.y;
        if (ch) adjustments_changed();

        RectF grp{g_x0, g_y, g_w, 88.0f};
        ui.group(grp, 14.0f);
        if (ui.toggle("autolevels", RectF{grp.x + 14.0f, grp.y + 2.0f, grp.w - 26.0f, 42.0f}, L"Auto levels", a.auto_levels)) {
            LOG_UI("auto levels %s", a.auto_levels ? "on" : "off");
            adjustments_changed();
        }
        gx.line(grp.x + 14.0f, grp.y + 44.0f, grp.r() - 14.0f, grp.y + 44.0f, ui.t.border, 1.0f, false);
        if (ui.toggle("invert", RectF{grp.x + 14.0f, grp.y + 44.0f, grp.w - 26.0f, 42.0f}, L"Invert colors", a.invert)) {
            LOG_UI("invert %s", a.invert ? "on" : "off");
            adjustments_changed();
        }
        g_y += 98.0f;

        float bx = g_x0;
        if (ui.icon_button("rotl", RectF{bx, g_y, 38.0f, 38.0f}, Icon::RotateLeft, L"Rotate left")) {
            a.rotation = (a.rotation + 270) % 360; g_zoom = 0; g_pan_x = g_pan_y = 0; LOG_UI("rotate left"); adjustments_changed();
        }
        if (ui.icon_button("rotr", RectF{bx + 46.0f, g_y, 38.0f, 38.0f}, Icon::RotateRight, L"Rotate right")) {
            a.rotation = (a.rotation + 90) % 360; g_zoom = 0; g_pan_x = g_pan_y = 0; LOG_UI("rotate right"); adjustments_changed();
        }
        if (ui.icon_button("mirror", RectF{bx + 92.0f, g_y, 38.0f, 38.0f}, Icon::Mirror, L"Mirror")) {
            a.flip_h = !a.flip_h; LOG_UI("mirror"); adjustments_changed();
        }
        if (ui.button("reset", RectF{g_x0 + g_w - 156.0f, g_y + 2.0f, 66.0f, 34.0f}, L"Reset", Icon::Reset, false,
                      ButtonStyle::Plain, true, L"Undo all adjustments")) {
            Adjustments fresh;
            fresh.grayscale = a.grayscale;
            fresh.black_white = a.black_white;
            a = fresh;
            LOG_UI("adjustments reset");
            adjustments_changed();
        }
        if (ui.button("applyall", RectF{g_x0 + g_w - 88.0f, g_y + 2.0f, 88.0f, 34.0f}, L"Apply to all", Icon::Layers,
                      false, ButtonStyle::Plain, page && g_pages.size() > 1, L"Use these adjustments on every scan")) {
            for (auto& pg : g_pages) {
                Adjustments na = page->adj;
                if (pg->raw.channels == 1) na.grayscale = na.grayscale || !na.black_white;
                pg->adj = na;
            }
            LOG_UI("adjustments applied to all scans");
            ui.toast(L"Adjustments applied to all scans", 1);
        }
        g_y += 50.0f;
    }

    // ---- saving
    section_title(L"Save");
    labeled_dropdown("format", L"File type", kFormatNames, g_format_idx, [](int i) {
        g_format_idx = i;
        ini_set(L"format", i);
        LOG_UI("file type set to %ls", kFormatNames[static_cast<size_t>(i)].c_str());
    });
    {
        OutFormat f = ui_format();
        bool q = f == OutFormat::JPEG || f == OutFormat::DOCX || (f == OutFormat::PDF && !g_lossless);
        int qv = g_quality;
        if (ui.slider("quality", RectF{g_x0 + 2.0f, g_y, g_w - 4.0f, 44.0f}, L"Image quality", qv, 30, 100, 90,
                      std::to_wstring(qv), q)) {
            g_quality = qv;
            ini_set(L"jpeg_quality", qv);
        }
        g_y += 52.0f;
        if (f == OutFormat::PDF) {
            RectF grp{g_x0, g_y, g_w, 46.0f};
            ui.group(grp, 14.0f);
            bool l = g_lossless;
            if (ui.toggle("lossless", RectF{grp.x + 14.0f, grp.y + 2.0f, grp.w - 26.0f, 42.0f}, L"Lossless PDF, larger file", l)) {
                g_lossless = l;
                ini_set(L"lossless", l ? 1 : 0);
                LOG_UI("lossless PDF %s", l ? "on" : "off");
            }
            g_y += 56.0f;
        }
        bool can = !g_pages.empty() && !g_saving;
        float bw = (g_w - 10.0f) * 0.5f;
        if (g_saving) {
            // while saving, the two buttons make way for the progress
            const float frac = g_save_frac_shown;
            draw_progress_pill(RectF{g_x0, g_y, g_w, 40.0f}, frac,
                               save_label(static_cast<int>(frac * 100.0f + 0.5f)), false);
            ui.request_frame();
            g_y += 52.0f;
        } else {
        if (ui.button("savepage", RectF{g_x0, g_y, bw, 40.0f}, L"Save scan", Icon::Save, true, ButtonStyle::Primary, can,
                      L"Ctrl+S"))
            ui.defer([] { save_pages(false); });
        if (ui.button("saveall", RectF{g_x0 + bw + 10.0f, g_y, bw, 40.0f},
                      format_multipage(f) ? L"Save all as one" : L"Save all", Icon::Layers, false, ButtonStyle::Glass,
                      can, L"Ctrl+Shift+S"))
            ui.defer([] { save_pages(true); });
        g_y += 52.0f;
        }
    }

    g_side_content = g_y - y_start + 16.0f;
    ui.pop_clip();

    // scroll indicator
    if (max_scroll > 1.0f) {
        bool show = (ui.time - g_side_scroll_time < 1.2) || (panel.contains(ui.mx, ui.my) && ui.mouse_inside);
        float a = ui.anim("side.ind", show ? 1.0f : 0.0f, 8.0f);
        if (ui.time - g_side_scroll_time < 1.3) ui.request_frame();
        float th = std::max(30.0f, view.h * view.h / g_side_content);
        float ty = view.y + (view.h - th) * (g_side_scroll / max_scroll);
        gx.fill_rrect(RectF{panel.r() - 8.0f, ty, 4.0f, th}, 2.0f, ui.t.text.alpha(0.25f * a));
    }
}

// --------------------------------------------------------------- toolbar

void draw_toolbar(const RectF& center)
{
    const bool busy = g_engine.busy();
    const bool ready = g_engine.connected() && !busy;
    float b = ui.anim("tb.busy", busy ? 1.0f : 0.0f, 12.0f);
    const float h = 56.0f, pad = 8.0f, gap = 8.0f, ib = 40.0f;
    float left_w = lerpf(120.0f + gap + 132.0f, 250.0f + gap + 108.0f, b);
    float right_w = 4 * ib + 3 * 6.0f;
    float w = pad + left_w + 18.0f + right_w + pad;
    RectF bar{center.cx() - w * 0.5f, center.y, w, h};
    ui.glass(bar, h * 0.5f, 1.2f, false, 0.5f);

    float x = bar.x + pad, y = bar.y + pad, bh = h - 2 * pad;
    if (b < 0.99f) {
        float fade = (1.0f - b) * (1.0f - b);
        gx.push_opacity(fade);
        if (ui.button("tb.preview", RectF{x, y, 120.0f, bh}, L"Preview", Icon::Preview, true, ButtonStyle::Glass,
                      ready && b < 0.5f, L"Quick look at the whole glass (F5)"))
            ui.defer([] { start_scan(true); });
        if (ui.button("tb.scan", RectF{x + 120.0f + gap, y, 132.0f, bh}, L"Scan", Icon::Scan, true,
                      ButtonStyle::Primary, ready && b < 0.5f, L"Scan the selected area (F6)"))
            ui.defer([] { start_scan(false); });
        gx.pop_opacity();
    }
    if (b > 0.01f) {
        gx.push_opacity(b * b);
        RectF pc{x, y, 250.0f, bh};
        gx.fill_rrect(pc, bh * 0.5f, ui.t.track);
        const bool parking = g_engine.parking();
        float frac = parking ? 1.0f
                     : g_live_lines_total > 0 ? static_cast<float>(g_live_lines_done) / g_live_lines_total : 0.0f;
        float fa = ui.anim("tb.prog", frac, 8.0f);
        if ((parking || g_live_lines_total > 0) && fa > 0.005f) {
            RectF fill{pc.x, pc.y, std::max(bh, pc.w * fa), pc.h};
            gx.fill_rrect_hgrad(fill, bh * 0.5f, ui.t.accent, ui.t.accent2);
            gx.fill_rrect_vgrad(RectF{fill.x, fill.y, fill.w, fill.h * 0.55f}, bh * 0.5f, Color::hex(0xFFFFFF, 0.35f),
                                Color::hex(0xFFFFFF, 0.0f));
        }
        float sx = pc.x + std::fmod(static_cast<float>(ui.time) * 160.0f, pc.w + 120.0f) - 60.0f;
        gx.fill_rrect_radial(pc, bh * 0.5f, sx, pc.cy(), 70.0f, Color::hex(0xFFFFFF, 0.28f), Color::hex(0xFFFFFF, 0.0f));
        gx.stroke_rrect_vgrad(pc.inset(0.6f), bh * 0.5f, ui.t.rim_top, ui.t.rim_bottom, 1.0f);
        std::wstring label;
        int pct = static_cast<int>(frac * 100.0f + 0.5f);
        if (parking) label = L"Returning scan head";
        else if (g_live_lines_total <= 0) label = L"Calibrating";
        else label = (g_live_preview ? L"Previewing " : L"Scanning ") + std::to_wstring(pct) + L"%";
        Color lc = ((parking || g_live_lines_total > 0) && fa > 0.5f) ? ui.t.on_accent : ui.t.text;
        gx.text(label, pc, 13.0f, 600, lc, Align::Center, Align::Center);
        if (ui.button("tb.cancel", RectF{x + 250.0f + gap, y, 108.0f, bh}, L"Cancel", Icon::Cancel, true,
                      ButtonStyle::Glass, busy && !parking && b > 0.5f, L"Stop the scan (Esc)")) {
            g_engine.cancel();
            set_status(L"Cancelling");
            LOG_UI("clicked 'Cancel'");
        }
        gx.pop_opacity();
        ui.request_frame();
    }
    float dx = x + left_w + 9.0f;
    gx.line(dx, bar.y + 14.0f, dx, bar.b() - 14.0f, ui.t.border, 1.0f, false);
    float ix = dx + 9.0f;
    RectF r1{ix, y, ib, bh}, r2{ix + ib + 6.0f, y, ib, bh}, r3{ix + 2 * (ib + 6.0f), y, ib, bh}, r4{ix + 3 * (ib + 6.0f), y, ib, bh};
    if (ui.icon_button("tb.glass", r1, Icon::Glass, L"Show the scanner glass (F4)",
                       g_view != View::Glass && (!busy || g_engine.parking()), false)) {
        LOG_UI("clicked 'Show glass'");
        show_glass();
    }
    if (ui.icon_button("tb.fit", r2, Icon::Fit, L"Fit to window", g_view == View::Page, false)) {
        g_zoom = 0;
        g_pan_x = g_pan_y = 0;
    }
    if (ui.icon_button("tb.theme", r3, g_dark ? Icon::Sun : Icon::Moon, g_dark ? L"Light mode" : L"Dark mode", true, false))
        set_theme(!g_dark);
    if (ui.icon_button("tb.more", r4, Icon::More, L"More", true, false)) {
        RectF anchor = r4;
        ui.defer([anchor] { open_more_menu(anchor); });
    }
}

// ------------------------------------------------------------ scans list

void draw_scans(const RectF& panel)
{
    ui.glass(panel, 28.0f, 1.3f, false, 0.25f);
    gx.text(L"Scans", RectF{panel.x + 20.0f, panel.y + 16.0f, 120.0f, 26.0f}, 16.0f, 700, ui.t.text, Align::Start,
            Align::Center);
    if (!g_pages.empty()) {
        std::wstring n = std::to_wstring(g_pages.size());
        float nw = std::max(24.0f, gx.text_width(n, 12.0f, 600) + 14.0f);
        RectF badge{panel.r() - 20.0f - nw, panel.y + 18.0f, nw, 22.0f};
        gx.fill_rrect(badge, 11.0f, ui.t.accent.alpha(0.16f));
        gx.text(n, badge, 12.0f, 700, ui.t.accent, Align::Center, Align::Center);
    }
    RectF view{panel.x, panel.y + 52.0f, panel.w, panel.h - 52.0f - 64.0f};
    float max_scroll = std::max(0.0f, g_list_content - view.h);
    if (ui.mouse_inside && view.contains(ui.mx, ui.my) && ui.wheel != 0 && !ui.modal_open() && !ui.popover_open()) {
        g_list_target -= ui.wheel * 80.0f;
        g_list_scroll_time = ui.time;
        ui.wheel = 0;
    }
    if (g_list_target < 1e8f) g_list_target = std::clamp(g_list_target, 0.0f, max_scroll);
    g_list_scroll = ui.anim("list.scroll", std::min(g_list_target, max_scroll), 14.0f);

    if (g_pages.empty()) {
        RectF ic{panel.cx() - 22.0f, view.y + view.h * 0.32f, 44.0f, 44.0f};
        gx.icon(Icon::Layers, ic, ui.t.text3, 1.5f);
        gx.text(L"Finished scans show up here.", RectF{panel.x + 20.0f, ic.b() + 10.0f, panel.w - 40.0f, 40.0f}, 12.5f,
                500, ui.t.text2, Align::Center, Align::Start, true);
    }

    ui.push_clip(view);
    float y = view.y + 4.0f - g_list_scroll;
    const float cw = panel.w - 32.0f;
    for (size_t i = 0; i < g_pages.size(); ++i) {
        Page& p = *g_pages[i];
        ensure_page_display(p);
        float iw = static_cast<float>(p.thumb.width), ih = static_cast<float>(p.thumb.height);
        float s = std::min((cw - 16.0f) / iw, 190.0f / ih);
        float tw = iw * s, th = ih * s;
        RectF card{panel.x + 16.0f, y, cw, th + 16.0f + 30.0f};
        std::string id = "card." + std::to_string(p.number);
        bool h = ui.hover(id, card);
        if (h) ui.set_cursor(IDC_HAND);
        ui.press(id, card);
        bool sel = g_view == View::Page && static_cast<int>(i) == g_selected;
        if (ui.is_active(id) && ui.released && h) {
            LOG_UI("selected scan %d", p.number);
            show_page(static_cast<int>(i));
        }
        float hv = ui.anim(id + ".h", h ? 1.0f : 0.0f, 14.0f);
        float sv = ui.anim(id + ".s", sel ? 1.0f : 0.0f, 14.0f);
        // new scans land in the list with a small spring
        if (!ui.has_spring(id + ".land") && ui.time - p.born < 1.0) ui.set_spring(id + ".land", 0.0f);
        float land = ui.spring(id + ".land", 1.0f, 170.0f, 13.0f);
        RectF cr = card.scaled_about_center((0.82f + 0.18f * land) * (1.0f + 0.015f * hv));
        gx.push_opacity(std::clamp(land * 1.3f, 0.0f, 1.0f));
        if (sv > 0.01f) gx.shadow(cr, 16.0f, 10.0f, ui.t.accent.alpha(0.35f * sv), 2.0f);
        ui.glass(cr, 16.0f, 0.4f + 0.5f * hv, true, hv);
        RectF img{cr.cx() - tw * 0.5f, cr.y + 8.0f, tw, th};
        gx.update_image(p.gi_thumb, p.thumb, (static_cast<std::uint64_t>(p.number) << 32) | p.version);
        gx.draw_image(p.gi_thumb, img, 1.0f, 10.0f);
        gx.stroke_rrect(img.inset(0.5f), 10.0f, ui.t.border, 1.0f);
        gx.text(L"Scan " + std::to_wstring(p.number), RectF{cr.x + 12.0f, img.b() + 4.0f, cr.w * 0.5f, 24.0f}, 12.5f, 600,
                ui.t.text, Align::Start, Align::Center);
        gx.text(std::to_wstring(p.raw.dpi) + L" dpi", RectF{cr.cx(), img.b() + 4.0f, cr.w * 0.5f - 12.0f, 24.0f}, 11.5f,
                500, ui.t.text2, Align::End, Align::Center);
        if (sv > 0.01f) gx.stroke_rrect(cr.inset(-1.5f), 17.5f, ui.t.accent.alpha(sv), 2.5f);
        gx.pop_opacity();
        y += card.h + 12.0f;
    }
    g_list_content = y + g_list_scroll - view.y + 4.0f;
    ui.pop_clip();
    if (g_list_target > 1e8f) g_list_target = std::max(0.0f, g_list_content - view.h);

    bool has = selected_page() != nullptr && !g_saving;
    float by = panel.b() - 54.0f, bw = 40.0f;
    float bx = panel.cx() - (3 * bw + 2 * 10.0f) * 0.5f;
    if (ui.icon_button("list.up", RectF{bx, by, bw, bw}, Icon::Up, L"Move up", has && g_selected > 0))
        move_selected_page(-1);
    if (ui.icon_button("list.down", RectF{bx + bw + 10.0f, by, bw, bw}, Icon::Down, L"Move down",
                       has && g_selected + 1 < static_cast<int>(g_pages.size())))
        move_selected_page(1);
    if (ui.icon_button("list.del", RectF{bx + 2 * (bw + 10.0f), by, bw, bw}, Icon::Trash, L"Delete scan (Del)", has))
        delete_selected_page();
}

// ----------------------------------------------------------------- frame

void render_frame();

// Draws one frame. An error while drawing (for example running out of memory while
// preparing a very large scan for the screen) is reported instead of closing the app.
void render()
{
    if (g_rendering) return;
    g_rendering = true;
    if (!gx.begin()) {
        g_rendering = false;
        static double last_warn = -100;
        if (now_seconds() - last_warn > 30) {
            last_warn = now_seconds();
            LOG_WARN("drawing: Direct2D could not start a frame; retrying");
        }
        return;
    }
    std::string failure;
    bool oom = false;
    try {
        render_frame();
    } catch (const std::bad_alloc&) {
        failure = "out of memory";
        oom = true;
    } catch (const std::exception& e) {
        failure = e.what();
    } catch (...) {
        failure = "unknown error";
    }
    if (!failure.empty()) {
        // finish the frame cleanly so the next one can start
        try {
            ui.end_frame();
        } catch (...) {
        }
        gx.end();
        g_rendering = false;
        static double last_report = -100;
        if (now_seconds() - last_report > 10) {
            last_report = now_seconds();
            LOG_ERROR("drawing failed: %s", failure.c_str());
            Problem p = oom ? problem_not_enough_memory(0, 0, false)
                            : problem_unexpected("while drawing the window", failure);
            if (oom) {
                p.what = L"There isn't enough memory to show the scan on screen. Your scans are still here.";
            }
            show_problem(p);
        }
        ui.take_deferred();
        return;
    }
    gx.end();
    g_rendering = false;

    for (auto& fn : ui.take_deferred()) {
        try {
            fn();
        } catch (const std::bad_alloc&) {
            LOG_ERROR("action failed: out of memory");
            show_problem(problem_not_enough_memory(0, 0, false));
        } catch (const std::exception& e) {
            LOG_ERROR("action failed: %s", e.what());
            show_problem(problem_unexpected("while doing that", e.what()));
        }
    }
    // 60 fps while something animates, 30 fps when only the background drifts
    UINT interval = ui.wants_frame() ? 15 : ui.wants_slow_frame() ? 33 : 0;
    static UINT current = 0;
    if (interval != current) {
        if (interval) SetTimer(g_main, TIMER_FRAME, interval, nullptr);
        else KillTimer(g_main, TIMER_FRAME);
        current = interval;
    }
}

void render_frame()
{
    ui.begin_frame(now_seconds());
    float th = ui.anim("theme", g_dark ? 1.0f : 0.0f, 7.0f);
    ui.t = mix(theme_light(), theme_dark(), th);

    const float W = gx.width(), H = gx.height(), M = 14.0f;
    ui.background(RectF{0, 0, W, H}, g_motion && g_active && !IsIconic(g_main));
    float side_w = std::clamp(W * 0.25f, 300.0f, 340.0f);
    float list_w = std::clamp(W * 0.15f, 180.0f, 220.0f);
    RectF side{M, M, side_w, H - 2 * M};
    RectF scans{W - M - list_w, M, list_w, H - 2 * M};
    RectF center{side.r() + M, M, scans.x - M - (side.r() + M), H - 2 * M};
    RectF canvas{center.x, center.y + 64.0f, center.w, center.h - 64.0f};
    ui.toast_cx = canvas.cx();

    update_save_shown();
    draw_canvas(canvas);
    draw_sidebar(side);
    draw_scans(scans);
    draw_toolbar(center);
    draw_save_hud(canvas);
    if (g_saving) taskbar_progress(static_cast<int>(g_save_progress.fraction() * 1000.0));
    else if (g_taskbar_shown == 1001 && !ui.modal_open()) taskbar_progress(-1);   // the error was read

    ui.end_frame();
}

// ----------------------------------------------------------------- window

float dpi_for(HWND hwnd)
{
    using Fn = UINT(WINAPI*)(HWND);
    static Fn fn = reinterpret_cast<Fn>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "GetDpiForWindow"));
    if (fn) return static_cast<float>(fn(hwnd));
    HDC dc = GetDC(nullptr);
    float d = static_cast<float>(GetDeviceCaps(dc, LOGPIXELSX));
    ReleaseDC(nullptr, dc);
    return d;
}

void set_mouse(LPARAM lp)
{
    ui.mx = GET_X_LPARAM(lp) * 96.0f / g_dpi;
    ui.my = GET_Y_LPARAM(lp) * 96.0f / g_dpi;
}

LRESULT main_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp);

// Exceptions must never pass through Windows' message dispatch (that ends the process),
// so every message is handled inside a guard.
LRESULT CALLBACK main_proc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    Problem failure;
    try {
        return main_proc_impl(hwnd, msg, wp, lp);
    } catch (const std::bad_alloc&) {
        LOG_ERROR("window message 0x%04x: out of memory", msg);
        try { failure = problem_not_enough_memory(0, 0, false); } catch (...) {}
    } catch (const std::exception& e) {
        LOG_ERROR("window message 0x%04x failed: %s", msg, e.what());
        log_stack_trace("stack at the time of the error:");
        try { failure = problem_unexpected("in the window", e.what()); } catch (...) {}
    } catch (...) {
        LOG_ERROR("window message 0x%04x failed with an unknown error", msg);
        try { failure = problem_unexpected("in the window", "unknown error"); } catch (...) {}
    }
    g_rendering = false;
    // showing the message can fail too (it needs memory); that must stay inside this function
    try {
        if (g_main) show_problem(failure);
    } catch (...) {
        LOG_ERROR("could not show the error message");
    }
    return msg == WM_CREATE ? -1 : 0;
}

LRESULT main_proc_impl(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
        case WM_CREATE: {
            g_main = hwnd;
            g_dpi = dpi_for(hwnd);
            if (!gx.init(hwnd)) {
                LOG_ERROR("Direct2D could not start");
                return -1;
            }
            gx.set_dpi(g_dpi);
            RECT rc;
            GetClientRect(hwnd, &rc);
            gx.resize(static_cast<UINT>(rc.right), static_cast<UINT>(rc.bottom));
            apply_title_bar_theme();
            DEV_BROADCAST_DEVICEINTERFACE_W filter{};
            filter.dbcc_size = sizeof(filter);
            filter.dbcc_devicetype = DBT_DEVTYP_DEVICEINTERFACE;
            filter.dbcc_classguid = GUID_DEVINTERFACE_USB_DEVICE;
            RegisterDeviceNotificationW(hwnd, &filter, DEVICE_NOTIFY_WINDOW_HANDLE);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_ACTIVATEAPP:
            g_active = wp != FALSE;
            redraw();
            return 0;
        case WM_PAINT:
            render();
            ValidateRect(hwnd, nullptr);
            return 0;
        case WM_SIZE:
            gx.resize(LOWORD(lp), HIWORD(lp));
            render();
            return 0;
        case WM_DPICHANGED: {
            g_dpi = static_cast<float>(HIWORD(wp));
            gx.set_dpi(g_dpi);
            auto* r = reinterpret_cast<RECT*>(lp);
            SetWindowPos(hwnd, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            return 0;
        }
        case WM_GETMINMAXINFO: {
            auto* mmi = reinterpret_cast<MINMAXINFO*>(lp);
            mmi->ptMinTrackSize = {static_cast<LONG>(1060 * g_dpi / 96), static_cast<LONG>(660 * g_dpi / 96)};
            return 0;
        }
        case WM_MOUSEMOVE: {
            set_mouse(lp);
            if (!ui.mouse_inside) {
                ui.mouse_inside = true;
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, hwnd, 0};
                TrackMouseEvent(&tme);
            }
            redraw();
            return 0;
        }
        case WM_MOUSELEAVE:
            if (!ui.down) ui.mouse_inside = false;
            redraw();
            return 0;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
            set_mouse(lp);
            ui.mouse_inside = true;
            ui.down = true;
            ui.pressed = true;
            if (msg == WM_LBUTTONDBLCLK) ui.dbl = true;
            SetCapture(hwnd);
            // handle the press right away at the press position, so a quick
            // press-drag-release is never collapsed into a single frame
            frame_now();
            return 0;
        case WM_LBUTTONUP:
            set_mouse(lp);
            if (ui.down) frame_now();  // let any drag reach the release position first
            ui.down = false;
            ui.released = true;
            ReleaseCapture();
            frame_now();
            return 0;
        case WM_MOUSEWHEEL: {
            POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};
            ScreenToClient(hwnd, &pt);
            ui.mx = pt.x * 96.0f / g_dpi;
            ui.my = pt.y * 96.0f / g_dpi;
            ui.wheel += GET_WHEEL_DELTA_WPARAM(wp) / static_cast<float>(WHEEL_DELTA);
            redraw();
            return 0;
        }
        case WM_KEYDOWN:
            ui.key = static_cast<int>(wp);
            if (!ui.modal_open() && !ui.popover_open()) {
                if (wp == VK_ESCAPE && g_engine.busy() && !g_engine.parking()) {
                    g_engine.cancel();
                    set_status(L"Cancelling");
                    LOG_UI("pressed Esc to cancel");
                }
                if (wp == VK_DELETE) delete_selected_page();
            }
            redraw();
            return 0;
        case WM_SETCURSOR:
            if (LOWORD(lp) == HTCLIENT) {
                SetCursor(LoadCursor(nullptr, ui.cursor()));
                return TRUE;
            }
            break;
        case WM_COMMAND:
            // keyboard shortcuts wait while an alert or a menu is open
            if (ui.modal_open() || ui.popover_open()) return 0;
            switch (LOWORD(wp)) {
                case ID_PREVIEW: start_scan(true); break;
                case ID_SCAN: start_scan(false); break;
                case ID_SAVE_PAGE: save_pages(false); break;
                case ID_SAVE_ALL: save_pages(true); break;
                case ID_SHOWGLASS: if (!g_engine.busy() || g_engine.parking()) show_glass(); break;
            }
            return 0;
        case WM_TIMER:
            if (wp == TIMER_FRAME) {
                redraw();
            } else if (wp == TIMER_LIVE) {
                update_live();
                redraw();
            } else if (wp == TIMER_USBCHECK) {
                KillTimer(hwnd, TIMER_USBCHECK);
                check_scanner();
            }
            return 0;
        case WM_DEVICECHANGE:
            if (wp == DBT_DEVICEARRIVAL || wp == DBT_DEVICEREMOVECOMPLETE || wp == DBT_DEVNODES_CHANGED) {
                if (wp != DBT_DEVNODES_CHANGED)
                    LOG_INFO("Windows reported a USB device %s", wp == DBT_DEVICEARRIVAL ? "being plugged in" : "being removed");
                SetTimer(hwnd, TIMER_USBCHECK, 800, nullptr);
            }
            return TRUE;
        case WM_SETTINGCHANGE:
            if (lp && wcscmp(reinterpret_cast<const wchar_t*>(lp), L"ImmersiveColorSet") == 0 &&
                ini_int(L"theme", 0) == 0) {
                g_dark = system_prefers_dark();
                apply_title_bar_theme();
                redraw();
            }
            return 0;
        case WM_ENGINE: {
            std::unique_ptr<std::string> text(reinterpret_cast<std::string*>(lp));
            on_engine_event(static_cast<EngineEvent>(wp), *text);
            redraw();
            return 0;
        }
        case WM_SETUP_DONE: {
            std::unique_ptr<TaskResult> r(reinterpret_cast<TaskResult*>(lp));
            g_setup_running = false;
            g_status.clear();
            logw(r->ok ? "INFO" : "WARN", L"scanner access setup result: " + (r->ok ? r->message : r->problem.title));
            if (r->ok) {
                ui.alert(L"Scanner access is set up", r->message, {L"OK"}, nullptr);
            } else {
                Problem pr = r->problem;
                // the manual steps belong with the failure message
                if (pr.code == "SETUP-FAILED") pr.details += L"\n\n" + usb_manual_setup_instructions();
                show_problem(pr);
            }
            g_usb_state = UsbAccessState::NotConnected;  // force a reconnect
            check_scanner();
            redraw();
            return 0;
        }
        case WM_SAVE_DONE: {
            std::unique_ptr<TaskResult> r(reinterpret_cast<TaskResult*>(lp));
            g_saving = false;
            g_save_failed = !r->ok;
            g_status.clear();
            taskbar_progress(r->ok ? -1 : 1001);
            if (r->ok) ui.toast(r->message, 1);
            else show_problem(r->problem, [] { save_pages(g_last_save_all); });
            redraw();
            return 0;
        }
        case WM_CLOSE:
            if (g_saving) {
                // the save thread is still reading the scans; closing now would lose the file
                ui.toast(L"Still saving. LiDE50 Scan closes when you try again after it's done.", 2);
                redraw();
                return 0;
            }
            if (!g_force_close && !g_pages.empty()) {
                ui.alert(L"Close LiDE50 Scan?", L"Scans you haven't saved will be lost.", {L"Keep working", L"Close"},
                         [](int b) {
                             if (b == 1) {
                                 g_force_close = true;
                                 PostMessageW(g_main, WM_CLOSE, 0, 0);
                             }
                         }, 0, 0);
                redraw();
                return 0;
            }
            if (g_engine.busy()) g_engine.cancel();
            {
                WINDOWPLACEMENT wpl{};
                wpl.length = sizeof(wpl);
                GetWindowPlacement(hwnd, &wpl);
                ini_set(L"maximized", wpl.showCmd == SW_SHOWMAXIMIZED);
            }
            DestroyWindow(hwnd);
            return 0;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

} // namespace

int WINAPI wWinMain(HINSTANCE inst, HINSTANCE, PWSTR, int show)
{
    // before anything else can load a DLL: Windows' DLLs come from System32 only
    sysdll_restrict_search();
    g_inst = inst;
    QueryPerformanceFrequency(&g_qpf);
    QueryPerformanceCounter(&g_qp0);

    int argc = 0;
    wchar_t** argv = CommandLineToArgvW(GetCommandLineW(), &argc);
    for (int i = 1; i < argc; ++i) {
        std::wstring a = argv[i];
        if ((a == L"--enable-access" || a == L"--disable-access") && i + 1 < argc) {
            std::wstring fallback;
            PWSTR p = nullptr;
            if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &p))) fallback = std::wstring(p) + L"\\LiDE50Scan";
            CoTaskMemFree(p);
            log_open(exe_dir(), fallback);
            install_crash_handlers();
            LOG_INFO("elevated helper: %s scanner access", a == L"--disable-access" ? "removing" : "setting up");
            int rc = run_elevated_helper(a == L"--disable-access", argv[i + 1]);
            LOG_INFO("elevated helper finished with code %d", rc);
            return rc;
        }
        if (a == L"--simulate") g_simulate = true;
        if (a == L"--log") g_log = true;
        if (a == L"--fake-usb") g_fake_usb = true;
    }
    LocalFree(argv);

    std::wstring dir = exe_dir();
    if (dir_writable(dir)) {
        g_data_dir = dir + L"\\LiDE50Scan-data";
    } else {
        PWSTR p = nullptr;
        if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_LocalAppData, 0, nullptr, &p))) g_data_dir = std::wstring(p) + L"\\LiDE50Scan";
        CoTaskMemFree(p);
    }
    CreateDirectoryW(g_data_dir.c_str(), nullptr);
    g_settings_writable = dir_writable(g_data_dir);
    g_ini = g_data_dir + L"\\settings.ini";

    if (!GetStdHandle(STD_ERROR_HANDLE) || GetStdHandle(STD_ERROR_HANDLE) == INVALID_HANDLE_VALUE) {
        freopen("NUL", "w", stdout);
        freopen("NUL", "w", stderr);
    }
    log_open(dir, g_data_dir);
    // a crash marker left by the previous run: read it, then remove it
    const std::wstring crash_marker = g_data_dir + L"\\last_crash.txt";
    std::wstring previous_crash_when, previous_crash_what;
    bool previous_crash = false;
    if (FILE* cf = _wfopen(crash_marker.c_str(), L"rb")) {
        char buf[700] = {};
        size_t n = fread(buf, 1, sizeof(buf) - 1, cf);
        fclose(cf);
        std::string t(buf, n);
        size_t nl = t.find('\n');
        previous_crash_when = widen(t.substr(0, nl));
        if (nl != std::string::npos) previous_crash_what = widen(t.substr(nl + 1));
        while (!previous_crash_what.empty() && (previous_crash_what.back() == L'\n' || previous_crash_what.back() == L'\r'))
            previous_crash_what.pop_back();
        previous_crash = true;
        DeleteFileW(crash_marker.c_str());
    }
    log_set_crash_marker(crash_marker);
    install_crash_handlers();
    log_system_info(g_data_dir, GetCommandLineW());
    if (previous_crash) logw("WARN", L"the previous run crashed on " + previous_crash_when + L": " + previous_crash_what);
    if (!g_settings_writable) logw("WARN", L"the settings folder can't be written: " + g_data_dir);
    if (g_log) lide50_set_usb_trace(1);
    if (g_fake_usb) g_simulate = false;

    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    int theme = ini_int(L"theme", 0);  // 0 = follow Windows, 1 = light, 2 = dark
    g_dark = theme == 2 || (theme == 0 && system_prefers_dark());
    g_motion = ini_int(L"motion", 1) != 0;
    g_lide60 = ini_int(L"profile", 0) == 1;
    BOOL anims = TRUE;
    SystemParametersInfoW(SPI_GETCLIENTAREAANIMATION, 0, &anims, 0);
    g_ui.reduce_motion = !anims;
    int mode = std::clamp(ini_int(L"mode", 0), 0, 2);
    g_default_adj.grayscale = mode == 1;
    g_default_adj.black_white = mode == 2;
    int dpi = ini_int(L"dpi", 300);
    for (int i = 0; i < kResCount; ++i) if (kResolutions[i] == dpi) g_dpi_idx = i;
    g_area_idx = ini_int(L"area", kAreaGlass);
    if (g_area_idx == kAreaCustom || g_area_idx < 0 || g_area_idx >= kAreaCount) g_area_idx = kAreaGlass;
    g_sel = {0, 0, 216, 297};
    g_format_idx = std::clamp(ini_int(L"format", 0), 0, 5);
    g_quality = std::clamp(ini_int(L"jpeg_quality", 90), 30, 100);
    g_lossless = ini_int(L"lossless", 0) != 0;
    LOG_INFO("appearance: %s theme, background motion %s, system animations %s", g_dark ? "dark" : "light",
             g_motion ? "on" : "off", anims ? "on" : "off");

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_DBLCLKS;
    wc.hInstance = inst;
    wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.lpfnWndProc = main_proc;
    wc.lpszClassName = kMainClass;
    wc.hbrBackground = nullptr;
    wc.hIcon = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON),
                                             GetSystemMetrics(SM_CYICON), LR_DEFAULTCOLOR));
    wc.hIconSm = static_cast<HICON>(LoadImageW(inst, MAKEINTRESOURCEW(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON),
                                               GetSystemMetrics(SM_CYSMICON), LR_DEFAULTCOLOR));
    RegisterClassExW(&wc);

    std::wstring title = L"LiDE50 Scan";
    if (g_simulate) title += L"  (simulation, no scanner needed)";
    if (g_log) title += L"  (detailed log on)";
    if (g_fake_usb) title += L"  (fake USB test device)";
    HDC sdc = GetDC(nullptr);
    float sdpi = static_cast<float>(GetDeviceCaps(sdc, LOGPIXELSX));
    ReleaseDC(nullptr, sdc);
    HWND hwnd = CreateWindowExW(0, kMainClass, title.c_str(), WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT,
                                static_cast<int>(1360 * sdpi / 96), static_cast<int>(880 * sdpi / 96), nullptr,
                                nullptr, inst, nullptr);
    if (!hwnd) {
        MessageBoxW(nullptr, L"LiDE50 Scan could not create its window (Direct2D unavailable).", kAppName, MB_ICONERROR);
        return 1;
    }
    ShowWindow(hwnd, ini_int(L"maximized", 0) ? SW_SHOWMAXIMIZED : show);
    UpdateWindow(hwnd);
    LOG_INFO("main window created (%.0f dpi)", g_dpi);

    ACCEL acc[] = {
        {FCONTROL | FVIRTKEY, 'S', ID_SAVE_PAGE},
        {FCONTROL | FSHIFT | FVIRTKEY, 'S', ID_SAVE_ALL},
        {FVIRTKEY, VK_F5, ID_PREVIEW},
        {FVIRTKEY, VK_F6, ID_SCAN},
        {FVIRTKEY, VK_F4, ID_SHOWGLASS},
    };
    g_accel = CreateAcceleratorTableW(acc, static_cast<int>(sizeof(acc) / sizeof(acc[0])));

    // Driver detail: 4 = steps, calibration results, warnings and errors (default);
    // 7 = every register access and USB transfer (start with --log).
    g_engine.set_profile(g_lide60 ? LIDE50_PROFILE_LIDE60 : LIDE50_PROFILE_LIDE50);
    LOG_INFO("scanner profile: %s", g_lide60 ? "LiDE 60" : "LiDE 50 (standard)");
    g_engine.start(g_data_dir, g_simulate, g_fake_usb, g_log ? 7 : 4, [](EngineEvent e, const std::string& text) {
        auto* copy = new std::string(text);
        if (!g_main || !PostMessageW(g_main, WM_ENGINE, static_cast<WPARAM>(e), reinterpret_cast<LPARAM>(copy)))
            delete copy;
    });
    check_scanner();
    if (previous_crash) {
        // attach the crash report from the log, so "Copy details" always includes it
        std::wstring report = previous_crash_what;
        std::string tail = log_tail(512 * 1024);
        size_t a = tail.rfind("==================== CRASH");
        if (a != std::string::npos) {
            size_t line_start = tail.rfind('\n', a);
            line_start = line_start == std::string::npos ? 0 : line_start + 1;
            size_t b = tail.find("===============================================", a + 10);
            size_t end = b == std::string::npos ? std::min(tail.size(), a + 8000) : tail.find('\n', b);
            if (end == std::string::npos) end = tail.size();
            report += L"\n\nCrash report from the log:\n" + widen(tail.substr(line_start, end - line_start));
        }
        show_problem(problem_previous_crash(previous_crash_when, report));
    }
    if (!g_settings_writable)
        g_ui.toast(L"Settings and calibration can't be saved: Windows doesn't allow writing to the settings folder.", 2);

    MSG m;
    while (GetMessageW(&m, nullptr, 0, 0) > 0) {
        if (TranslateAcceleratorW(g_main, g_accel, &m)) continue;
        TranslateMessage(&m);
        DispatchMessageW(&m);
    }
    LOG_INFO("main window closed, shutting down");
    g_engine.stop();
    gx.shutdown();
    LOG_INFO("LiDE50 Scan exited normally");
    return 0;
}
