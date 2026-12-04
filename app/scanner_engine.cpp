// LiDE50 Scan - scanner engine implementation.
// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 the LiDE50 Scan contributors
#include "scanner_engine.h"

#include <windows.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <vector>

#include "../core/include/sane/sane.h"
#include "../core/include/sane/saneopts.h"

#include "log.h"
#include "../core/include/lide50_diag.h"
#include <process.h>


extern "C" {
void lide50_enable_simulation(void);
SANE_Status sane_genesys_init(SANE_Int* version_code, SANE_Auth_Callback authorize);
void sane_genesys_exit(void);
SANE_Status sane_genesys_get_devices(const SANE_Device*** device_list, SANE_Bool local_only);
SANE_Status sane_genesys_open(SANE_String_Const devicename, SANE_Handle* handle);
void sane_genesys_close(SANE_Handle handle);
const SANE_Option_Descriptor* sane_genesys_get_option_descriptor(SANE_Handle handle, SANE_Int option);
SANE_Status sane_genesys_control_option(SANE_Handle handle, SANE_Int option, SANE_Action action,
                                        void* value, SANE_Int* info);
SANE_Status sane_genesys_get_parameters(SANE_Handle handle, SANE_Parameters* params);
SANE_Status sane_genesys_start(SANE_Handle handle);
SANE_Status sane_genesys_read(SANE_Handle handle, SANE_Byte* data, SANE_Int max_length, SANE_Int* length);
void sane_genesys_cancel(SANE_Handle handle);
}

namespace {

std::string status_text(SANE_Status s)
{
    switch (s) {
        case SANE_STATUS_GOOD: return "OK";
        case SANE_STATUS_UNSUPPORTED: return "operation not supported";
        case SANE_STATUS_CANCELLED: return "cancelled";
        case SANE_STATUS_DEVICE_BUSY: return "the scanner is busy or in use by another program";
        case SANE_STATUS_INVAL: return "invalid argument";
        case SANE_STATUS_EOF: return "end of data";
        case SANE_STATUS_JAMMED: return "the sensor saw almost no light during calibration";
        case SANE_STATUS_NO_DOCS: return "no document";
        case SANE_STATUS_COVER_OPEN: return "scanner cover is open";
        case SANE_STATUS_IO_ERROR: return "USB communication error (try unplugging and reconnecting the scanner)";
        case SANE_STATUS_NO_MEM: return "out of memory";
        case SANE_STATUS_ACCESS_DENIED:
            return "Windows has not given this app access to the scanner yet. "
                   "Use \"Enable scanner access\" (one-time setup).";
        default: return "unknown error";
    }
}

inline double to_mm(SANE_Word w) { return SANE_UNFIX(w); }

// Synthetic "document" used only in simulation mode, so the UI can be
// exercised without hardware. Coordinates are in millimetres on the bed.
void sim_pixel(double x, double y, std::uint8_t* rgb)
{
    int r = 248, g = 246, b = 240; // paper
    if (x < 6 || x > 210 || y < 6 || y > 291) { r = 236; g = 236; b = 233; } // white lid
    else if (y > 20 && y < 34 && x > 20 && x < 196) {                       // title bar
        r = 30; g = 60; b = 140;
    } else if (y > 44 && y < 104 && x > 20 && x < 196) {                   // color bars
        int bar = static_cast<int>((x - 20) / 22);
        static const int c[8][3] = {{230,40,40},{240,140,30},{240,220,40},{60,170,70},
                                    {40,170,200},{40,70,200},{140,60,180},{30,30,30}};
        bar = std::min(bar, 7);
        r = c[bar][0]; g = c[bar][1]; b = c[bar][2];
    } else if (y > 112 && y < 128 && x > 20 && x < 196) {                  // gray ramp
        int v = static_cast<int>((x - 20) / 176.0 * 255.0);
        r = g = b = v;
    } else if (y > 140 && y < 260 && x > 20 && x < 196) {
        double cx = 150, cy = 200;
        double d = std::hypot(x - cx, y - cy);
        if (d < 34) {                                                       // photo-like disc
            double t = d / 34.0;
            r = static_cast<int>(250 - 120 * t); g = static_cast<int>(180 - 60 * t);
            b = static_cast<int>(90 + 100 * t);
        } else if (x < 112) {                                               // "text" lines
            int line = static_cast<int>((y - 140) / 6.0);
            double ly = std::fmod(y - 140, 6.0);
            double len = 70 + 18 * std::sin(line * 1.7);
            if (ly > 1.5 && ly < 4.0 && x < 24 + len) {
                int word = static_cast<int>((x - 20) * 1.3) % 13;
                if (word < 10) { r = g = b = 25; }
            }
        }
    }
    rgb[0] = static_cast<std::uint8_t>(std::clamp(r, 0, 255));
    rgb[1] = static_cast<std::uint8_t>(std::clamp(g, 0, 255));
    rgb[2] = static_cast<std::uint8_t>(std::clamp(b, 0, 255));
}

} // namespace

ScannerEngine::ScannerEngine() = default;

ScannerEngine::~ScannerEngine() { stop(); }

void ScannerEngine::start(const std::wstring& data_dir, bool simulate, bool fake_usb, int driver_log_level,
                          Callback cb)
{
    cb_ = std::move(cb);
    simulate_ = simulate;
    fake_usb_ = fake_usb;

    // The driver keeps its calibration cache in %HOME%\.sane
    std::wstring sane_dir = data_dir + L"\\.sane";
    CreateDirectoryW(data_dir.c_str(), nullptr);
    CreateDirectoryW(sane_dir.c_str(), nullptr);
    // The driver opens it with narrow-character file functions, so the path must survive the
    // conversion to the system code page. If the app's folder has characters outside it (and
    // no short 8.3 name), use the per-user data folder, then the temporary folder.
    auto narrow_path = [](const std::wstring& dir, std::string& out) {
        wchar_t shortp[MAX_PATH] = {};
        std::wstring use = dir;
        DWORD sn = GetShortPathNameW(dir.c_str(), shortp, MAX_PATH);
        if (sn > 0 && sn < MAX_PATH) use = shortp;
        char narrow[MAX_PATH * 2] = {};
        BOOL lossy = FALSE;
        int n = WideCharToMultiByte(CP_ACP, WC_NO_BEST_FIT_CHARS, use.c_str(), -1, narrow, sizeof(narrow), nullptr,
                                    &lossy);
        if (n <= 0 || lossy) return false;
        out = narrow;
        return true;
    };
    std::string home;
    bool home_ok = narrow_path(data_dir, home);
    if (!home_ok) {
        std::vector<std::wstring> fallbacks;
        wchar_t buf[MAX_PATH] = {};
        DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", buf, MAX_PATH);
        if (n > 0 && n < MAX_PATH) fallbacks.push_back(std::wstring(buf) + L"\\LiDE50Scan");
        n = GetTempPathW(MAX_PATH, buf);
        if (n > 0 && n < MAX_PATH) fallbacks.push_back(std::wstring(buf) + L"LiDE50Scan");
        for (const auto& dir : fallbacks) {
            CreateDirectoryW(dir.c_str(), nullptr);
            CreateDirectoryW((dir + L"\\.sane").c_str(), nullptr);
            if (narrow_path(dir, home)) {
                home_ok = true;
                logw("WARN", L"engine: the settings folder's name can't be used by the driver; the calibration "
                             L"cache is kept in " + dir);
                break;
            }
        }
    }
    if (home_ok) {
        std::string env = std::string("HOME=") + home;
        _putenv(env.c_str());
        LOG_INFO("engine: calibration cache folder %s\\.sane", home.c_str());
    } else {
        _putenv("HOME=");
        LOG_WARN("engine: no usable folder for the calibration cache; the scanner calibrates before every scan");
    }

    // driver trace level: 4 = info, 5 = every driver function, 6 = every register access,
    // 7 = every data block
    std::string lvl = "SANE_DEBUG_GENESYS=" + std::to_string(driver_log_level);
    _putenv(lvl.c_str());
    _putenv(fake_usb ? "LIDE50_FAKE_USB=1" : "LIDE50_FAKE_USB=");
    LOG_INFO("engine: driver log level %d%s%s", driver_log_level, simulate ? ", SIMULATION mode" : "",
             fake_usb ? ", FAKE USB DEVICE test mode" : "");

    // A dedicated thread with a large stack runs all driver code.
    thread_ = reinterpret_cast<HANDLE>(_beginthreadex(
        nullptr, 64u * 1024u * 1024u,
        [](void* self) -> unsigned {
            static_cast<ScannerEngine*>(self)->thread_entry();
            return 0;
        },
        this, STACK_SIZE_PARAM_IS_A_RESERVATION, nullptr));
    if (!thread_) {
        LOG_ERROR("engine: could not start the scanner thread (errno %d)", errno);
        post_problem(EngineEvent::EngineStopped,
                     problem_engine_stopped("the scanner thread could not be started (errno " +
                                            std::to_string(errno) + ")"));
    }
}

void ScannerEngine::post_problem(EngineEvent e, Problem p, const std::string& text)
{
    logf(p.warning ? "WARN" : "ERROR", "problem %s: %s", p.code.c_str(), to_utf8(p.title).c_str());
    if (!p.details.empty()) logw(p.warning ? "WARN" : "ERROR", L"  details: " + p.details);
    {
        std::lock_guard<std::mutex> lock(problems_mutex_);
        problems_.push_back(std::move(p));
    }
    if (cb_) cb_(e, text);
}

Problem ScannerEngine::take_problem()
{
    std::lock_guard<std::mutex> lock(problems_mutex_);
    if (problems_.empty()) return {};
    Problem p = std::move(problems_.front());
    problems_.pop_front();
    return p;
}

void ScannerEngine::thread_entry()
{
    prepare_thread_for_crash_logging("scanner engine");
    thread_alive_ = true;
    std::string failure;
    try {
        thread_main();
    } catch (const std::exception& e) {
        failure = e.what();
        LOG_ERROR("engine: unexpected error ended the scanner thread: %s", e.what());
        log_stack_trace("engine thread stack:");
    } catch (...) {
        failure = "unknown error";
        LOG_ERROR("engine: unexpected unknown error ended the scanner thread");
    }
    thread_alive_ = false;
    connected_ = false;
    busy_ = false;
    parking_ = false;
    {
        std::lock_guard<std::mutex> lock(progress_.mutex);
        progress_.active = false;
    }
    if (!failure.empty()) post_problem(EngineEvent::EngineStopped, problem_engine_stopped(failure));
    LOG_INFO("engine: scanner thread finished");
}

void ScannerEngine::stop()
{
    if (!thread_) return;
    LOG_INFO("engine: stopping");
    cancel_requested_ = true;
    {
        std::lock_guard<std::mutex> lock(queue_mutex_);
        queue_.clear();
        queue_.push_back({Cmd::Quit, {}});
    }
    queue_cv_.notify_all();
    // Calibration can't be interrupted and the scan head has to travel home, so this can
    // take a while after a long scan. The thread uses this object: never tear it down while
    // the thread is still running.
    if (WaitForSingleObject(thread_, 15000) == WAIT_TIMEOUT) {
        LOG_WARN("engine: the scanner is still finishing (returning the scan head); waiting up to 75 s more");
        if (WaitForSingleObject(thread_, 75000) == WAIT_TIMEOUT) {
            LOG_ERROR("engine: scanner thread did not stop within 90 s; ending the program now");
            LOG_INFO("LiDE50 Scan exited (scanner thread stopped by force)");
            TerminateProcess(GetCurrentProcess(), 0);
        }
    }
    CloseHandle(thread_);
    thread_ = nullptr;
}

void ScannerEngine::connect()
{
    std::lock_guard<std::mutex> lock(queue_mutex_);
    queue_.push_back({Cmd::Connect, {}});
    queue_cv_.notify_all();
}

void ScannerEngine::disconnect()
{
    connected_ = false; // reflect immediately in the UI
    std::lock_guard<std::mutex> lock(queue_mutex_);
    queue_.push_back({Cmd::Disconnect, {}});
    queue_cv_.notify_all();
}

void ScannerEngine::scan(const ScanRequest& req)
{
    cancel_requested_ = false;
    busy_ = true;
    std::lock_guard<std::mutex> lock(queue_mutex_);
    queue_.push_back({Cmd::Scan, req});
    queue_cv_.notify_all();
}

Image ScannerEngine::take_result()
{
    std::lock_guard<std::mutex> lock(result_mutex_);
    Image out = std::move(result_);
    result_ = Image();
    return out;
}

void ScannerEngine::thread_main()
{
    for (;;) {
        Job job;
        {
            std::unique_lock<std::mutex> lock(queue_mutex_);
            bool got = queue_cv_.wait_for(lock, std::chrono::milliseconds(250),
                                          [this] { return !queue_.empty(); });
            if (!got) {
                lock.unlock();
                if (connected_ && poll_buttons_ && !simulate_) guarded("button check", [this] { poll_buttons(); });
                continue;
            }
            job = queue_.front();
            queue_.pop_front();
        }
        if (job.cmd == Cmd::Quit) break;
        if (job.cmd == Cmd::Connect) {
            LOG_INFO("engine: connect requested");
            std::string why;
            if (!guarded("connect", [this] { do_connect(); }, &why))
                post_problem(EngineEvent::ConnectFailed, problem_unexpected("while connecting to the scanner", why));
        }
        if (job.cmd == Cmd::Disconnect) {
            LOG_INFO("engine: disconnect requested (scanner unplugged)");
            guarded("disconnect", [this] {
                do_close();
                if (sane_inited_) { sane_genesys_exit(); sane_inited_ = false; }
            });
        }
        if (job.cmd == Cmd::Scan) {
            const ScanRequest& r = job.req;
            LOG_INFO("engine: %s requested: %d dpi, %s, area %.1f,%.1f - %.1f,%.1f mm",
                     r.preview ? "PREVIEW" : "SCAN", r.dpi,
                     r.mode == ColorMode::Color ? "color" : (r.mode == ColorMode::Gray ? "grayscale" : "black & white"),
                     r.tl_x, r.tl_y, r.br_x, r.br_y);
            std::string why;
            bool out_of_memory = false;
            bool ok = guarded("scan", [this, &job] { do_scan(job.req); }, &why, &out_of_memory);
            if (!ok) {
                {
                    std::lock_guard<std::mutex> lock(progress_.mutex);
                    progress_.active = false;
                    // give the memory back straight away
                    progress_.image = Image();
                }
                if (handle_) guarded("cancel after error", [this] { sane_genesys_cancel(static_cast<SANE_Handle>(handle_)); });
                bool was_parking = parking_.exchange(false);
                busy_ = false;
                if (was_parking) {
                    // the image was already delivered; only the head return failed
                    cb_(EngineEvent::Idle, "");
                } else {
                    post_problem(EngineEvent::ScanFailed,
                                 out_of_memory ? problem_not_enough_memory(0, 0, false)
                                               : problem_unexpected("during the scan", why));
                }
            }
            parking_ = false;
            busy_ = false;
            // some results are reported before the busy flag clears: make the window draw
            // once more now that the scanner is free
            cb_(EngineEvent::Status, "");
        }
    }
    LOG_INFO("engine: shutting down driver");
    guarded("shutdown", [this] {
        do_close();
        if (sane_inited_) { sane_genesys_exit(); sane_inited_ = false; }
    });
}

template <class F>
bool ScannerEngine::guarded(const char* what, F&& fn, std::string* why, bool* out_of_memory)
{
    try {
        fn();
        return true;
    } catch (const std::bad_alloc&) {
        LOG_ERROR("engine: out of memory during %s", what);
        if (why) *why = "out of memory";
        if (out_of_memory) *out_of_memory = true;
        return false;  // no stack trace: it would need memory too
    } catch (const std::exception& e) {
        LOG_ERROR("engine: error during %s: %s", what, e.what());
        if (why) *why = e.what();
    } catch (...) {
        LOG_ERROR("engine: unknown error during %s", what);
        if (why) *why = "unknown error";
    }
    log_stack_trace("stack at the time of the error:");
    return false;
}

void ScannerEngine::do_close()
{
    if (handle_) {
        LOG_INFO("engine: closing scanner (lamp off, head parked, calibration saved)");
        sane_genesys_close(static_cast<SANE_Handle>(handle_));
        handle_ = nullptr;
        LOG_INFO("engine: scanner closed");
    }
    connected_ = false;
}

void ScannerEngine::do_connect()
{
    do_close();
    if (sane_inited_) { sane_genesys_exit(); sane_inited_ = false; }

    if (simulate_) {
        lide50_enable_simulation();
    }

    lide50_diag_reset_scan();
    lide50_set_profile(profile_);
    SANE_Int version = 0;
    LOG_INFO("engine: starting driver (sane_init) with the %s profile",
             lide50_get_profile() == LIDE50_PROFILE_LIDE60 ? "LiDE 60" : "LiDE 50");
    SANE_Status st = sane_genesys_init(&version, nullptr);
    LOG_INFO("engine: sane_init -> %s", status_text(st).c_str());
    if (st != SANE_STATUS_GOOD) {
        post_problem(EngineEvent::ConnectFailed, problem_open_failed(st, lide50_diag_last_error()));
        return;
    }
    sane_inited_ = true;

    const SANE_Device** list = nullptr;
    st = sane_genesys_get_devices(&list, SANE_TRUE);
    LOG_INFO("engine: sane_get_devices -> %s, %s", status_text(st).c_str(),
             (list && list[0] && list[0]->name) ? list[0]->name : "no scanner found");
    if (st != SANE_STATUS_GOOD || !list || !list[0] || !list[0]->name) {
        post_problem(EngineEvent::ConnectFailed, problem_not_connected());
        return;
    }
    std::string name = list[0]->name;
    SANE_Handle h = nullptr;
    LOG_INFO("engine: opening %s", name.c_str());
    st = sane_genesys_open(name.c_str(), &h);
    LOG_INFO("engine: sane_open -> %s", status_text(st).c_str());
    if (st != SANE_STATUS_GOOD || !h) {
        post_problem(EngineEvent::ConnectFailed, problem_open_failed(st, lide50_diag_last_error()));
        return;
    }
    handle_ = h;
    connected_ = true;
    button_fail_count_ = 0;
    poll_buttons_ = true;

    // bed size from the geometry ranges
    int brx = find_option(SANE_NAME_SCAN_BR_X);
    int bry = find_option(SANE_NAME_SCAN_BR_Y);
    if (brx > 0) {
        auto* d = sane_genesys_get_option_descriptor(h, brx);
        if (d && d->constraint_type == SANE_CONSTRAINT_RANGE) bed_w_ = to_mm(d->constraint.range->max);
    }
    if (bry > 0) {
        auto* d = sane_genesys_get_option_descriptor(h, bry);
        if (d && d->constraint_type == SANE_CONSTRAINT_RANGE) bed_h_ = to_mm(d->constraint.range->max);
    }
    if (!(bed_w_.load() > 50 && bed_w_.load() < 400)) bed_w_ = 216.0;
    if (!(bed_h_.load() > 50 && bed_h_.load() < 500)) bed_h_ = 297.0;
    std::string label = std::string(list[0]->vendor ? list[0]->vendor : "Canon") + " " +
                        (list[0]->model ? list[0]->model : "LiDE 50");
    if (label.find("LiDE") != std::string::npos) label = "Canon CanoScan LiDE 50";
    if (lide50_get_profile() == LIDE50_PROFILE_LIDE60) label += " (LiDE 60 settings)";
    if (simulate_) label += " (simulated)";
    if (fake_usb_) label += " (fake USB test device)";
    LOG_INFO("engine: connected to %s, glass %.1f x %.1f mm", label.c_str(), bed_w_.load(), bed_h_.load());
    log_options();
    cb_(EngineEvent::Connected, label);
}

int ScannerEngine::find_option(const char* name)
{
    if (!handle_) return -1;
    auto h = static_cast<SANE_Handle>(handle_);
    SANE_Int count = 0;
    if (sane_genesys_control_option(h, 0, SANE_ACTION_GET_VALUE, &count, nullptr) != SANE_STATUS_GOOD)
        return -1;
    for (int i = 1; i < count; ++i) {
        auto* d = sane_genesys_get_option_descriptor(h, i);
        if (d && d->name && std::strcmp(d->name, name) == 0) return i;
    }
    return -1;
}

bool ScannerEngine::set_option(const char* name, const void* value, int* status_out)
{
    if (status_out) *status_out = SANE_STATUS_INVAL;
    int idx = find_option(name);
    if (idx < 0) {
        LOG_WARN("engine: option '%s' does not exist", name);
        return false;
    }
    auto h = static_cast<SANE_Handle>(handle_);
    auto* d = sane_genesys_get_option_descriptor(h, idx);
    if (!d || !SANE_OPTION_IS_ACTIVE(d->cap) || !SANE_OPTION_IS_SETTABLE(d->cap)) {
        LOG_WARN("engine: option '%s' is not settable right now", name);
        return false;
    }
    size_t need = d->type == SANE_TYPE_STRING ? std::strlen(static_cast<const char*>(value)) + 1 : sizeof(SANE_Word);
    std::vector<char> buf(std::max<size_t>({static_cast<size_t>(std::max<SANE_Int>(0, d->size)), need, 64}));
    std::memcpy(buf.data(), value, need);
    std::string shown;
    if (d->type == SANE_TYPE_STRING) shown = static_cast<const char*>(value);
    else if (d->type == SANE_TYPE_FIXED) shown = std::to_string(SANE_UNFIX(*static_cast<const SANE_Word*>(value)));
    else shown = std::to_string(*static_cast<const SANE_Word*>(value));
    SANE_Int info = 0;
    SANE_Status st = sane_genesys_control_option(h, idx, SANE_ACTION_SET_VALUE, buf.data(), &info);
    std::string now;
    if (d->type == SANE_TYPE_STRING) now = buf.data();
    else if (d->type == SANE_TYPE_FIXED) now = std::to_string(SANE_UNFIX(*reinterpret_cast<SANE_Word*>(buf.data())));
    else now = std::to_string(*reinterpret_cast<SANE_Word*>(buf.data()));
    if (st == SANE_STATUS_GOOD)
        LOG_INFO("engine: set %s = %s%s", name, shown.c_str(),
                 (info & SANE_INFO_INEXACT) ? (" (scanner adjusted it to " + now + ")").c_str() : "");
    else
        LOG_WARN("engine: setting %s = %s failed: %s", name, shown.c_str(), status_text(st).c_str());
    if (status_out) *status_out = st;
    return st == SANE_STATUS_GOOD;
}

void ScannerEngine::log_options()
{
    auto h = static_cast<SANE_Handle>(handle_);
    SANE_Int count = 0;
    if (sane_genesys_control_option(h, 0, SANE_ACTION_GET_VALUE, &count, nullptr) != SANE_STATUS_GOOD) return;
    LOG_INFO("engine: driver offers %d options", count - 1);
    for (int i = 1; i < count; ++i) {
        auto* d = sane_genesys_get_option_descriptor(h, i);
        if (!d || !d->name || d->type == SANE_TYPE_GROUP) continue;
        std::string c;
        if (d->constraint_type == SANE_CONSTRAINT_WORD_LIST && d->constraint.word_list) {
            for (int k = 1; k <= d->constraint.word_list[0]; ++k)
                c += (k > 1 ? "," : "") + std::to_string(d->constraint.word_list[k]);
        } else if (d->constraint_type == SANE_CONSTRAINT_RANGE && d->constraint.range) {
            char b[96];
            if (d->type == SANE_TYPE_FIXED)
                std::snprintf(b, sizeof(b), "%.2f..%.2f", SANE_UNFIX(d->constraint.range->min), SANE_UNFIX(d->constraint.range->max));
            else
                std::snprintf(b, sizeof(b), "%d..%d", d->constraint.range->min, d->constraint.range->max);
            c = b;
        } else if (d->constraint_type == SANE_CONSTRAINT_STRING_LIST && d->constraint.string_list) {
            for (int k = 0; d->constraint.string_list[k]; ++k) c += (k ? "," : "") + std::string(d->constraint.string_list[k]);
        }
        LOG_INFO("engine:   option %-22s %s%s", d->name, c.c_str(), SANE_OPTION_IS_ACTIVE(d->cap) ? "" : " (inactive)");
    }
}

extern "C" int sanei_debug_genesys; // driver trace level

void ScannerEngine::poll_buttons()
{
    // Button checks run 4 times a second; keep them out of the log unless
    // something goes wrong (errors are still logged).
    struct QuietDriver {
        int saved = sanei_debug_genesys;
        QuietDriver() { if (sanei_debug_genesys > 3) sanei_debug_genesys = 3; }
        ~QuietDriver() { sanei_debug_genesys = saved; }
    } quiet;
    static const char* names[] = {"scan", "copy", "file", "email"};
    auto h = static_cast<SANE_Handle>(handle_);
    for (const char* n : names) {
        int idx = find_option(n);
        if (idx < 0) continue;
        SANE_Bool v = SANE_FALSE;
        SANE_Status st = sane_genesys_control_option(h, idx, SANE_ACTION_GET_VALUE, &v, nullptr);
        if (st != SANE_STATUS_GOOD) {
            LOG_WARN("engine: reading scanner button '%s' failed: %s", n, status_text(st).c_str());
            if (++button_fail_count_ > 3) {
                poll_buttons_ = false;
                LOG_WARN("engine: scanner buttons disabled after repeated read errors");
            }
            return;
        }
        if (v) {
            LOG_INFO("engine: scanner button '%s' pressed", n);
            cb_(EngineEvent::ButtonPressed, n);
            return;
        }
    }
}

namespace {

// Free memory the scan may use: the commit limit left (RAM plus page file).
double available_memory_mb(double* physical_mb)
{
    MEMORYSTATUSEX ms{};
    ms.dwLength = sizeof(ms);
    if (!GlobalMemoryStatusEx(&ms)) return -1;
    if (physical_mb) *physical_mb = ms.ullAvailPhys / 1048576.0;
    return std::min(ms.ullAvailPageFile, ms.ullAvailVirtual) / 1048576.0;
}

} // namespace

// Looks for results that are almost certainly not what was on the glass.
void ScannerEngine::check_scan_quality(const Image& img, bool color)
{
    if (img.empty()) return;
    const Lide50CalibReport& cal = *lide50_diag_calib();
    if (cal.ran && cal.led_result == LIDE50_LED_UNSETTLED && !simulate_) {
        post_problem(EngineEvent::Warning, warning_led_unsettled(cal));
        return;
    }
    // sample up to ~250,000 pixels
    const int c = img.channels;
    const long long px = static_cast<long long>(img.width) * img.height;
    const int step = std::max(1, static_cast<int>(std::sqrt(static_cast<double>(px) / 250000.0)));
    double sum[3] = {0, 0, 0}, sq = 0;
    long long n = 0;
    for (int y = 0; y < img.height; y += step) {
        const std::uint8_t* row = img.row(y);
        for (int x = 0; x < img.width; x += step) {
            double lum = 0;
            for (int k = 0; k < c; ++k) {
                sum[k] += row[x * c + k];
                lum += row[x * c + k];
            }
            lum /= c;
            sq += lum * lum;
            ++n;
        }
    }
    if (n == 0) return;
    double m[3] = {sum[0] / n, c == 3 ? sum[1] / n : sum[0] / n, c == 3 ? sum[2] / n : sum[0] / n};
    double mean = (m[0] + m[1] + m[2]) / 3.0;
    double sd = std::sqrt(std::max(0.0, sq / n - mean * mean));
    LOG_INFO("engine: image check: average R %.1f G %.1f B %.1f, spread %.1f", m[0], m[1], m[2], sd);
    if (mean < 12 && sd < 6) {
        post_problem(EngineEvent::Warning, warning_blank(true, mean));
        return;
    }
    if (color && c == 3) {
        int hi = 0;
        for (int k = 1; k < 3; ++k) if (m[k] > m[hi]) hi = k;
        bool others_low = true;
        for (int k = 0; k < 3; ++k) if (k != hi && m[k] > 0.25 * m[hi]) others_low = false;
        if (m[hi] > 60 && others_low) post_problem(EngineEvent::Warning, warning_one_colour(hi, m));
    }
}

void ScannerEngine::do_scan(const ScanRequest& req)
{
    if (!connected_) {
        do_connect();
        if (!connected_) {
            // do_connect() already reported why; tell the UI the scan didn't happen
            post_problem(EngineEvent::ScanFailed, problem_not_connected());
            return;
        }
    }
    auto h = static_cast<SANE_Handle>(handle_);
    lide50_diag_reset_scan();

    // test hook for the crash reporter: LIDE50_CRASH_TEST=1 (only with --simulate or --fake-usb)
    if (const char* ct = (simulate_ || fake_usb_) ? std::getenv("LIDE50_CRASH_TEST") : nullptr) {
        if (*ct == '1') {
            LOG_WARN("engine: LIDE50_CRASH_TEST set - crashing on purpose");
            *static_cast<volatile int*>(nullptr) = 1;
        }
    }

    // The LiDE 50 has no hardware black & white mode worth using; scan gray
    // and threshold on the PC so the threshold can be adjusted afterwards.
    const char* mode = req.mode == ColorMode::Color ? SANE_VALUE_SCAN_MODE_COLOR
                                                    : SANE_VALUE_SCAN_MODE_GRAY;
    SANE_Word depth = 8;
    SANE_Word dpi = req.dpi;
    const double bed_w = bed_w_.load(), bed_h = bed_h_.load();
    double tl_x = std::clamp(req.tl_x, 0.0, bed_w - 1.0), tl_y = std::clamp(req.tl_y, 0.0, bed_h - 1.0);
    double br_x = std::clamp(req.br_x, tl_x + 1.0, bed_w), br_y = std::clamp(req.br_y, tl_y + 1.0, bed_h);
    SANE_Word tlx = SANE_FIX(tl_x), tly = SANE_FIX(tl_y), brx = SANE_FIX(br_x), bry = SANE_FIX(br_y);
    SANE_Bool preview = SANE_FALSE; // full-quality preview; resolution is already low

    // memory check before anything moves
    {
        double w_px = (br_x - tl_x) / 25.4 * req.dpi, h_px = (br_y - tl_y) / 25.4 * req.dpi;
        double need_mb = w_px * h_px * (req.mode == ColorMode::Color ? 3 : 1) / 1048576.0 * 1.15 + 64;
        double phys = 0, avail = available_memory_mb(&phys);
        LOG_INFO("engine: scan needs about %.0f MB; %.0f MB available (%.0f MB of it free RAM)", need_mb, avail, phys);
        if (avail > 0 && need_mb > avail) {
            post_problem(EngineEvent::ScanFailed, problem_not_enough_memory(need_mb, avail, true));
            return;
        }
    }

    // settings that change what is scanned must be accepted, or the result would be wrong
    struct Opt { const char* name; const void* value; bool required; };
    const Opt opts[] = {
        {SANE_NAME_SCAN_MODE, mode, true},
        {SANE_NAME_BIT_DEPTH, &depth, true},
        {SANE_NAME_SCAN_RESOLUTION, &dpi, true},
        {SANE_NAME_PREVIEW, &preview, false},
        // order matters: set bottom-right first so top-left is always valid
        {SANE_NAME_SCAN_BR_X, &brx, true},
        {SANE_NAME_SCAN_BR_Y, &bry, true},
        {SANE_NAME_SCAN_TL_X, &tlx, true},
        {SANE_NAME_SCAN_TL_Y, &tly, true},
    };
    for (const Opt& o : opts) {
        int ost = 0;
        if (!set_option(o.name, o.value, &ost) && o.required) {
            post_problem(EngineEvent::ScanFailed, problem_scan_settings(o.name, ost));
            return;
        }
    }
    // in gray mode use all three lamp colours (white light), never a single colour filter
    if (req.mode != ColorMode::Color) {
        int fi = find_option("color-filter");
        auto* fd = fi > 0 ? sane_genesys_get_option_descriptor(h, fi) : nullptr;
        if (fd && SANE_OPTION_IS_ACTIVE(fd->cap) && fd->constraint_type == SANE_CONSTRAINT_STRING_LIST &&
            fd->constraint.string_list) {
            for (int k = 0; fd->constraint.string_list[k]; ++k)
                if (std::strcmp(fd->constraint.string_list[k], "None") == 0) {
                    set_option("color-filter", "None");
                    break;
                }
        }
    }

    cb_(EngineEvent::Status, req.preview ? "Warming up lamp and calibrating for preview..."
                                         : "Warming up lamp and calibrating...");
    LOG_INFO("engine: starting scan (sane_start: lamp warm-up, calibration, head positioning)");
    auto t_start = std::chrono::steady_clock::now();
    SANE_Status st = sane_genesys_start(h);
    auto ms_since = [](std::chrono::steady_clock::time_point t) {
        return static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(
                                          std::chrono::steady_clock::now() - t).count());
    };
    LOG_INFO("engine: sane_start -> %s after %lld ms", status_text(st).c_str(), ms_since(t_start));
    {
        const Lide50CalibReport& c = *lide50_diag_calib();
        if (c.ran)
            LOG_INFO("engine: calibration: LED %s after %d tries, brightness %u/%u/%u (target %u), exposure "
                     "%u/%u/%u, white strip %u/%u/%u%s%s%s",
                     c.led_result == LIDE50_LED_OK ? "settled" : c.led_result == LIDE50_LED_UNSETTLED ? "DID NOT SETTLE" : "not run",
                     c.led_tries, c.led_average[0], c.led_average[1], c.led_average[2], c.led_target,
                     c.led_exposure[0], c.led_exposure[1], c.led_exposure[2], c.white_level[0], c.white_level[1],
                     c.white_level[2],
                     c.led_limit_channel == 0 ? ", the red LED is weak (at its longest exposure; compensated)"
                     : c.led_limit_channel == 1 ? ", the green LED is weak (at its longest exposure; compensated)"
                     : c.led_limit_channel == 2 ? ", the blue LED is weak (at its longest exposure; compensated)" : "",
                     c.reset_bad_exposure ? ", reset an out-of-range exposure" : "",
                     c.cache_rejected ? ", ignored an invalid cached calibration" : "");
    }
    if (st != SANE_STATUS_GOOD) {
        std::string drv = lide50_diag_last_error();
        guarded("cancel after failed start", [h] { sane_genesys_cancel(h); });
        if (st == SANE_STATUS_IO_ERROR || st == SANE_STATUS_ACCESS_DENIED) do_close();
        busy_ = false;
        if (st == SANE_STATUS_CANCELLED) {
            cb_(EngineEvent::ScanCancelled, "");
            return;
        }
        post_problem(EngineEvent::ScanFailed, problem_scan_start(st, drv, *lide50_diag_calib()));
        return;
    }
    SANE_Parameters p{};
    SANE_Status pst = sane_genesys_get_parameters(h, &p);
    LOG_INFO("engine: parameters (%s): format %d (%s), %d pixels x %d lines, %d bytes/line, depth %d",
             status_text(pst).c_str(), p.format, p.format == SANE_FRAME_RGB ? "RGB" : (p.format == SANE_FRAME_GRAY ? "gray" : "other"),
             p.pixels_per_line, p.lines, p.bytes_per_line, p.depth);
    if (pst != SANE_STATUS_GOOD || p.pixels_per_line <= 0 || p.pixels_per_line > 100000 || p.bytes_per_line <= 0 ||
        p.lines > 200000 || p.depth != 8 || (p.format != SANE_FRAME_RGB && p.format != SANE_FRAME_GRAY) ||
        p.bytes_per_line != p.pixels_per_line * (p.format == SANE_FRAME_RGB ? 3 : 1)) {
        guarded("cancel after bad parameters", [h] { sane_genesys_cancel(h); });
        char d[200];
        std::snprintf(d, sizeof(d), "status %s, format %d, %d pixels x %d lines, %d bytes per line, depth %d",
                      status_text(pst).c_str(), p.format, p.pixels_per_line, p.lines, p.bytes_per_line, p.depth);
        post_problem(EngineEvent::ScanFailed, problem_bad_image_format(d));
        return;
    }
    const int channels = p.format == SANE_FRAME_RGB ? 3 : 1;
    const int width = p.pixels_per_line;
    const int bpl = p.bytes_per_line;
    int expected = p.lines > 0 ? p.lines : 1000;

    {
        std::lock_guard<std::mutex> lock(progress_.mutex);
        progress_.image = Image();
        try {
            progress_.image.alloc(width, expected, channels);
        } catch (const std::bad_alloc&) {
            progress_.image = Image();
            guarded("cancel after out of memory", [h] { sane_genesys_cancel(h); });
            double phys = 0, avail = available_memory_mb(&phys);
            post_problem(EngineEvent::ScanFailed,
                         problem_not_enough_memory(static_cast<double>(width) * expected * channels / 1048576.0,
                                                   avail, true));
            return;
        }
        progress_.image.dpi = req.dpi;
        std::fill(progress_.image.data.begin(), progress_.image.data.end(), 255);
        progress_.lines_done = 0;
        progress_.lines_total = p.lines > 0 ? p.lines : 0;
        progress_.active = true;
        progress_.request = req;
    }
    cb_(EngineEvent::ScanStarted, "");
    cb_(EngineEvent::Status, req.preview ? "Previewing..." : "Scanning...");

    std::vector<std::uint8_t> line(static_cast<size_t>(bpl));
    std::vector<std::uint8_t> chunk(256 * 1024);
    size_t line_fill = 0;
    int lines = 0;
    bool cancelled = false;
    bool out_of_memory = false;
    std::string error;
    std::string driver_error;
    SANE_Status read_status = SANE_STATUS_GOOD;
    const double mm_per_px = 25.4 / req.dpi;
    auto sim_last = std::chrono::steady_clock::now();
    int sim_lines_paced = 0;

    auto t_read = std::chrono::steady_clock::now();
    unsigned long long total_bytes = 0;
    int next_report = 10;
    bool delivered = false;   // image handed to the UI before the head finished parking

    // Hands the finished image to the UI (moved, not copied: a 2400 dpi scan is over 1 GB).
    auto deliver = [&](const std::string& note) {
        Image out;
        {
            std::lock_guard<std::mutex> lock(progress_.mutex);
            out = std::move(progress_.image);
            progress_.image = Image();
            progress_.active = false;
        }
        out.height = std::min(out.height, lines);
        out.data.resize(static_cast<size_t>(out.height) * out.stride());
        out.data.shrink_to_fit();
        out.dpi = req.dpi;
        const int ow = out.width, oh = out.height;
        {
            std::lock_guard<std::mutex> lock(result_mutex_);
            result_ = std::move(out);
        }
        LOG_INFO("engine: scan complete: %d x %d pixels", ow, oh);
        cb_(EngineEvent::ScanFinished, note);
    };
    // a small copy of every n-th row, for the quality check (the full image goes to the UI)
    auto sample_rows = [&](int nlines) -> Image {
        Image sample;
        std::lock_guard<std::mutex> lock(progress_.mutex);
        const Image& src = progress_.image;
        const int hgt = std::min(src.height, nlines);
        if (src.empty() || hgt <= 0) return sample;
        const int step = std::max(1, hgt / 300);
        try {
            sample.alloc(src.width, (hgt + step - 1) / step, src.channels);
        } catch (const std::bad_alloc&) {
            return Image();
        }
        for (int y = 0, sy = 0; sy < sample.height && y < hgt; y += step, ++sy)
            std::memcpy(sample.row(sy), src.row(y), sample.stride());
        return sample;
    };

    LOG_INFO("engine: reading image data");
    for (;;) {
        if (cancel_requested_ && !delivered) {
            LOG_INFO("engine: cancel requested by user after %d lines", lines);
            cancelled = true;
            break;
        }
        SANE_Int got = 0;
        st = sane_genesys_read(h, chunk.data(), static_cast<SANE_Int>(chunk.size()), &got);
        if (st == SANE_STATUS_EOF) {
            LOG_INFO("engine: end of image data");
            break;
        }
        if (st != SANE_STATUS_GOOD) {
            read_status = st;
            error = status_text(st);
            driver_error = lide50_diag_last_error();
            LOG_ERROR("engine: sane_read failed after %d lines: %s (%s)", lines, error.c_str(), driver_error.c_str());
            break;
        }
        if (got < 0 || got > static_cast<SANE_Int>(chunk.size())) {
            error = "invalid data length from driver";
            read_status = SANE_STATUS_INVAL;
            LOG_ERROR("engine: driver returned an invalid length %d", got);
            break;
        }
        total_bytes += static_cast<unsigned long long>(got);
        if (p.lines > 0 && lines * 100 / p.lines >= next_report) {
            LOG_INFO("engine: %d%% (%d of %d lines, %.1f MB, %lld ms)", lines * 100 / p.lines, lines, p.lines,
                     total_bytes / 1048576.0, ms_since(t_read));
            while (next_report <= lines * 100 / p.lines) next_report += 10;
        }
        size_t off = 0;
        while (off < static_cast<size_t>(got)) {
            size_t n = std::min(static_cast<size_t>(got) - off, static_cast<size_t>(bpl) - line_fill);
            std::memcpy(line.data() + line_fill, chunk.data() + off, n);
            line_fill += n;
            off += n;
            if (line_fill == static_cast<size_t>(bpl)) {
                line_fill = 0;
                if (delivered) continue;  // data after the last line (should not happen); ignore it
                if (simulate_) {
                    // replace the virtual device's blank output with a test pattern
                    double y = req.tl_y + lines * mm_per_px;
                    for (int x = 0; x < width; ++x) {
                        std::uint8_t rgb[3];
                        sim_pixel(req.tl_x + x * mm_per_px, y, rgb);
                        if (channels == 3) std::memcpy(&line[x * 3], rgb, 3);
                        else line[x] = static_cast<std::uint8_t>((rgb[0] * 77 + rgb[1] * 150 + rgb[2] * 29) >> 8);
                    }
                }
                std::lock_guard<std::mutex> lock(progress_.mutex);
                Image& img = progress_.image;
                if (lines >= img.height) {
                    // the driver didn't say how many lines there are: grow the image
                    int nh = std::max(img.height * 2, 64);
                    try {
                        img.data.resize(static_cast<size_t>(nh) * img.stride(), 255);
                    } catch (const std::bad_alloc&) {
                        out_of_memory = true;
                        break;
                    }
                    img.height = nh;
                }
                std::memcpy(img.row(lines), line.data(), img.stride());
                ++lines;
                progress_.lines_done = lines;
            }
        }
        if (out_of_memory) {
            LOG_ERROR("engine: out of memory after %d lines", lines);
            break;
        }
        if (!delivered && p.lines > 0 && lines >= p.lines) {
            // All image lines are in. The driver's next read returns the scan head to the
            // start of the glass (several seconds after a full-length scan) and then reports
            // the end of data, so show the image now and park the head afterwards.
            LOG_INFO("engine: all %d lines received in %lld ms; returning the scan head", lines, ms_since(t_start));
            delivered = true;
            parking_ = true;
            Image sample = sample_rows(lines);
            deliver("");
            check_scan_quality(sample, req.mode == ColorMode::Color);
            cb_(EngineEvent::Parking, "Returning the scan head");
            if (simulate_ || fake_usb_) {
                // test hook: LIDE50_TEST_PARK_MS imitates the real head-return time
                if (const char* e = std::getenv("LIDE50_TEST_PARK_MS"))
                    std::this_thread::sleep_for(std::chrono::milliseconds(std::atoi(e)));
            }
            continue;
        }
        if (simulate_) {
            // pace the virtual scan (~2 ms per line) so the live view can be tested
            auto target = sim_last + std::chrono::milliseconds(2 * std::max(0, lines - sim_lines_paced));
            std::this_thread::sleep_until(target);
            sim_lines_paced = lines;
            sim_last = std::chrono::steady_clock::now();
        }
    }
    LOG_INFO("engine: finishing scan (sane_cancel: parking head)");
    guarded("finish scan", [h] { sane_genesys_cancel(h); });
    LOG_INFO("engine: received %d lines, %llu bytes in %lld ms", lines, total_bytes, ms_since(t_start));

    if (delivered) {
        // The image already went to the UI; only the head return was left.
        parking_ = false;
        if (!error.empty()) {
            LOG_WARN("engine: returning the scan head reported an error (the image is complete): %s",
                     error.c_str());
            if (read_status == SANE_STATUS_IO_ERROR) do_close();
            post_problem(EngineEvent::Warning, warning_head_return(read_status, driver_error));
        } else {
            LOG_INFO("engine: scan head parked, ready");
        }
        busy_ = false;
        cb_(EngineEvent::Idle, "");
        return;
    }

    if (cancelled) {
        {
            std::lock_guard<std::mutex> lock(progress_.mutex);
            progress_.active = false;
            progress_.image = Image();
        }
        busy_ = false;
        cb_(EngineEvent::ScanCancelled, "");
        return;
    }
    if (out_of_memory) {
        {
            std::lock_guard<std::mutex> lock(progress_.mutex);
            progress_.active = false;
            progress_.image = Image();
        }
        busy_ = false;
        double phys = 0, avail = available_memory_mb(&phys);
        post_problem(EngineEvent::ScanFailed, problem_not_enough_memory(0, avail, false));
        return;
    }
    if (!error.empty() && lines == 0) {
        {
            std::lock_guard<std::mutex> lock(progress_.mutex);
            progress_.active = false;
            progress_.image = Image();
        }
        busy_ = false;
        if (read_status == SANE_STATUS_IO_ERROR) do_close();
        post_problem(EngineEvent::ScanFailed, problem_scan_read(read_status, driver_error, 0, p.lines));
        return;
    }
    // a scan that ended early (or a driver that didn't announce the line count) keeps what arrived
    Image sample = sample_rows(lines);
    busy_ = false;
    deliver(error.empty() ? "" : "ended early");
    if (!error.empty()) {
        if (read_status == SANE_STATUS_IO_ERROR) do_close();
        Problem pr = problem_scan_read(read_status, driver_error, lines, p.lines);
        pr.warning = true;
        pr.what += L" The part that was scanned has been kept.";
        post_problem(EngineEvent::Warning, std::move(pr));
    } else {
        check_scan_quality(sample, req.mode == ColorMode::Color);
    }
    cb_(EngineEvent::Idle, "");
}
