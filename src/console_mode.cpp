#include "console_mode.h"

#include <algorithm>
#include <cstring>
#include <set>
#include <vector>

#include "app.h"
#include "config.h"
#include "github.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>
#include <winsvc.h>
#endif

namespace sanctum {

static bool g_shell_boot = false;
static ConsoleStats g_stats{};

bool console_mode_is_shell_boot() { return g_shell_boot; }
ConsoleStats console_mode_stats() { return g_stats; }

#ifdef _WIN32

struct ProcPowerThrottling {
    ULONG Version;
    ULONG ControlMask;
    ULONG StateMask;
};
using SetProcInfoFn = BOOL (WINAPI *)(HANDLE, int, LPVOID, DWORD);
static SetProcInfoFn set_proc_info_fn() {
    static SetProcInfoFn fn = (SetProcInfoFn)(void *)GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "SetProcessInformation");
    return fn;
}

static void set_eco_qos(HANDLE proc, bool enable_eco) {
    auto fn = set_proc_info_fn();
    if (!fn || !proc) return;
    ProcPowerThrottling st{1, 0x1u, enable_eco ? 0x1u : 0u};
    fn(proc, 4, &st, sizeof st);
}

static std::wstring to_wide(const std::string &s) {
    if (s.empty()) return {};
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    std::wstring w(n > 0 ? n - 1 : 0, L'\0');
    if (n > 0) MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

static std::string to_utf8(const wchar_t *w) {
    if (!w || !*w) return {};
    int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
    std::string s(n > 0 ? n - 1 : 0, '\0');
    if (n > 0) WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
    return s;
}

static std::wstring self_exe_path_w() {
    wchar_t buf[MAX_PATH * 2]{};
    DWORD n = GetModuleFileNameW(nullptr, buf, (DWORD)(sizeof(buf) / sizeof(buf[0])));
    return n > 0 ? std::wstring(buf, n) : std::wstring();
}

static std::wstring quote_w(const std::wstring &s) {
    if (!s.empty() && s.find_first_of(L" \t\"") == std::wstring::npos) return s;
    std::wstring out = L"\"";
    for (wchar_t c : s) {
        if (c == L'"') out += L"\\\"";
        else out += c;
    }
    out += L'"';
    return out;
}

static bool file_exists_w(const std::wstring &p) {
    DWORD a = GetFileAttributesW(p.c_str());
    return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}

static DWORD current_session_id() {
    DWORD sid = 0;
    ProcessIdToSessionId(GetCurrentProcessId(), &sid);
    return sid;
}

static bool is_explorer_shell_active() {
    // Check for the actual Desktop/Taskbar shell window (Shell_TrayWnd), NOT merely any explorer.exe process —
    // a background COM or File Explorer folder process can stay alive with NO desktop or taskbar!
    return FindWindowW(L"Shell_TrayWnd", nullptr) != nullptr;
}

static void set_shell_chrome_visible(bool show) {
    int cmd = show ? SW_SHOW : SW_HIDE;
    if (HWND h = FindWindowW(L"Shell_TrayWnd", nullptr)) ShowWindow(h, cmd);
    HWND sec = nullptr;
    while ((sec = FindWindowExW(nullptr, sec, L"Shell_SecondaryTrayWnd", nullptr)) != nullptr)
        ShowWindow(sec, cmd);
    if (HWND prog = FindWindowW(L"Progman", nullptr)) {
        if (HWND def = FindWindowExW(prog, nullptr, L"SHELLDLL_DefView", nullptr))
            ShowWindow(def, cmd);
    }
    HWND ww = nullptr;
    while ((ww = FindWindowExW(nullptr, ww, L"WorkerW", nullptr)) != nullptr) {
        if (HWND def = FindWindowExW(ww, nullptr, L"SHELLDLL_DefView", nullptr))
            ShowWindow(def, cmd);
    }
}

static void start_explorer_clean() {
    if (is_explorer_shell_active()) {
        set_shell_chrome_visible(true);
        return;
    }
    wchar_t win_dir[MAX_PATH]{};
    GetWindowsDirectoryW(win_dir, MAX_PATH);
    std::wstring exp = std::wstring(win_dir) + L"\\explorer.exe";
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    std::wstring cmd = quote_w(exp);
    if (CreateProcessW(exp.c_str(), cmd.data(), nullptr, nullptr, FALSE, 0, nullptr, win_dir, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    } else {
        ShellExecuteW(nullptr, L"open", exp.c_str(), nullptr, win_dir, SW_SHOWNORMAL);
    }
    // Wait up to 2.5s for Shell_TrayWnd to initialize, then ensure taskbar & desktop chrome are visible
    for (int i = 0; i < 25; ++i) {
        if (is_explorer_shell_active()) break;
        Sleep(100);
    }
    set_shell_chrome_visible(true);
}

// Curated list of non-gaming Windows background services safe to pause during a Console Mode session.
// NEVER touches Audio, Network/Wi-Fi, Bluetooth/HID/Controllers, GPU/Display, Defender/Anti-Cheat, UAC, or RPC.
static const wchar_t *const kTrimServices[] = {
    L"WSearch",      // Windows Search Indexer (disk + CPU spikes)
    L"SysMain",      // Superfetch / SysMain (background disk thrashing)
    L"DiagTrack",    // Connected User Experiences & Telemetry
    L"Spooler",      // Print Spooler
    L"DusmSvc",      // Data Usage
    L"MapsBroker",   // Downloaded Maps Manager
    L"WerSvc",       // Windows Error Reporting
    L"Fax",          // Fax
    L"RetailDemo",   // Retail Demo
    L"wisvc",        // Windows Insider Service
    L"PcaSvc",       // Program Compatibility Assistant
    L"DoSvc",        // Delivery Optimization (background Windows Update P2P uploads/downloads)
};

static int run_services_pause_helper(const std::wstring &state_path) {
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return 1;
    std::string paused;
    for (const wchar_t *name : kTrimServices) {
        SC_HANDLE svc = OpenServiceW(scm, name, SERVICE_QUERY_STATUS | SERVICE_STOP);
        if (!svc) continue;
        SERVICE_STATUS_PROCESS ssp{};
        DWORD need = 0;
        if (QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, (LPBYTE)&ssp, sizeof ssp, &need) &&
            ssp.dwCurrentState == SERVICE_RUNNING) {
            SERVICE_STATUS st{};
            if (ControlService(svc, SERVICE_CONTROL_STOP, &st)) {
                for (int tries = 0; tries < 20; ++tries) {
                    if (!QueryServiceStatusEx(svc, SC_STATUS_PROCESS_INFO, (LPBYTE)&ssp, sizeof ssp, &need) ||
                        ssp.dwCurrentState == SERVICE_STOPPED)
                        break;
                    Sleep(100);
                }
                paused += to_utf8(name) + "\n";
            }
        }
        CloseServiceHandle(svc);
    }
    CloseServiceHandle(scm);
    HANDLE hf = CreateFileW(state_path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf != INVALID_HANDLE_VALUE) {
        DWORD wr = 0;
        if (!paused.empty()) WriteFile(hf, paused.data(), (DWORD)paused.size(), &wr, nullptr);
        CloseHandle(hf);
    }
    return 0;
}

static int run_services_restore_helper(const std::wstring &state_path) {
    HANDLE hf = CreateFileW(state_path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hf == INVALID_HANDLE_VALUE) return 0;
    char buf[4096]{};
    DWORD rd = 0;
    ReadFile(hf, buf, sizeof(buf) - 1, &rd, nullptr);
    CloseHandle(hf);
    std::string all(buf, rd);
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (scm) {
        size_t at = 0;
        while (at < all.size()) {
            size_t end = all.find('\n', at);
            if (end == std::string::npos) end = all.size();
            std::string name = all.substr(at, end - at);
            at = end + 1;
            while (!name.empty() && (name.back() == '\r' || name.back() == ' ')) name.pop_back();
            if (name.empty()) continue;
            SC_HANDLE svc = OpenServiceW(scm, to_wide(name).c_str(), SERVICE_START | SERVICE_QUERY_STATUS);
            if (svc) {
                StartServiceW(svc, 0, nullptr);
                CloseServiceHandle(svc);
            }
        }
        CloseServiceHandle(scm);
    }
    DeleteFileW(state_path.c_str());
    return 0;
}

static int run_watchdog_helper(DWORD parent_pid, const std::wstring &clean_sentinel) {
    HANDLE hp = OpenProcess(SYNCHRONIZE, FALSE, parent_pid);
    if (hp) {
        WaitForSingleObject(hp, INFINITE);
        CloseHandle(hp);
    }
    // Small grace window so clean exit can finish writing clean_sentinel / restoring Explorer
    Sleep(250);
    if (file_exists_w(clean_sentinel)) {
        DeleteFileW(clean_sentinel.c_str());
        return 0;
    }
    // Parent crashed or was force-killed while Console Mode was active: recover Windows Desktop immediately!
    if (!is_explorer_shell_active()) start_explorer_clean();
    set_shell_chrome_visible(true);
    return 0;
}

int console_mode_handle_cli(int argc, char **argv) {
    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--console-shell") == 0) {
            g_shell_boot = true;
        } else if (strcmp(argv[i], "--console-watchdog") == 0 && i + 2 < argc) {
            DWORD pid = (DWORD)strtoul(argv[i + 1], nullptr, 10);
            return run_watchdog_helper(pid, to_wide(argv[i + 2]));
        } else if (strcmp(argv[i], "--console-services-pause") == 0 && i + 1 < argc) {
            return run_services_pause_helper(to_wide(argv[i + 1]));
        } else if (strcmp(argv[i], "--console-services-restore") == 0 && i + 1 < argc) {
            return run_services_restore_helper(to_wide(argv[i + 1]));
        }
    }
    return -1;
}

// ---- Session state for active Console Mode
static bool g_watchdog_spawned = false;
static std::string g_clean_sentinel;
static std::string g_services_state;
struct ThrottledProc {
    DWORD pid;
    DWORD orig_prio;
};
static std::vector<ThrottledProc> g_throttled;

static std::string sentinel_path() { return local_dir() + "console_exit_clean.flag"; }
static std::string services_state_path() { return local_dir() + "console_paused_services.txt"; }

static void mark_clean_exit_sentinel(bool clean) {
    std::string p = sentinel_path();
    g_clean_sentinel = p;
    if (clean) {
        const char *msg = "ok\n";
        SDL_SaveFile(p.c_str(), msg, 3);
    } else {
        SDL_RemovePath(p.c_str());
    }
}

static void spawn_watchdog_once() {
    if (g_watchdog_spawned || demo_mode() || getenv("SANCTUM_SHOT")) return;
    mark_clean_exit_sentinel(false);
    std::wstring self = self_exe_path_w();
    if (self.empty()) return;
    std::wstring cmd = quote_w(self) + L" --console-watchdog " + std::to_wstring(GetCurrentProcessId()) +
                       L" " + quote_w(to_wide(g_clean_sentinel));
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(self.c_str(), cmd.data(), nullptr, nullptr, FALSE,
                       CREATE_NO_WINDOW | DETACHED_PROCESS, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        g_watchdog_spawned = true;
        sanctum_log("console: crash-safe desktop recovery watchdog armed");
    }
}

static bool stop_explorer_gracefully() {
    if (!is_explorer_shell_active()) return true;
    // Official Shell graceful shutdown message (WM_USER + 436 = 0x05B4):
    // exits the Explorer desktop shell cleanly without triggering Winlogon's automatic crash restart!
    if (HWND hTray = FindWindowW(L"Shell_TrayWnd", nullptr)) {
        PostMessageW(hTray, 0x05B4, 0, 0);
        for (int i = 0; i < 20; ++i) {
            if (!is_explorer_shell_active()) return true;
            Sleep(75);
        }
    }
    return !is_explorer_shell_active();
}

static bool w_starts_with_ci(const wchar_t *s, const wchar_t *pref) {
    size_t n = wcslen(pref);
    return _wcsnicmp(s, pref, n) == 0;
}

static bool is_clutter_exe(const wchar_t *exe) {
    static const wchar_t *const kClutter[] = {
        L"Widgets.exe", L"WidgetService.exe", L"SearchHost.exe", L"StartMenuExperienceHost.exe",
        L"PhoneExperienceHost.exe", L"YourPhone.exe", L"Copilot.exe", L"GameBar.exe",
        L"GameBarPresenceWriter.exe", L"CrossDeviceResume.exe", L"TextInputHost.exe",
        L"TabTip.exe", L"Microsoft.Photos.exe",
    };
    for (const wchar_t *c : kClutter)
        if (_wcsicmp(exe, c) == 0) return true;
    return false;
}

static bool is_protected_exe(const wchar_t *exe) {
    static const wchar_t *const kExact[] = {
        L"SteelTemple-Sanctum.exe", L"explorer.exe", L"dwm.exe", L"csrss.exe", L"winlogon.exe",
        L"services.exe", L"lsass.exe", L"svchost.exe", L"audiodg.exe", L"sihost.exe", L"ctfmon.exe",
        L"taskhostw.exe", L"RuntimeBroker.exe", L"conhost.exe", L"cmd.exe", L"powershell.exe",
        L"pwsh.exe", L"Taskmgr.exe", L"ApplicationFrameHost.exe", L"ShellExperienceHost.exe",
        L"SecurityHealthSystray.exe", L"MsMpEng.exe", L"NisSrv.exe", L"fontdrvhost.exe",
        L"System", L"Registry", L"smss.exe", L"wininit.exe", L"spoolsv.exe",
    };
    for (const wchar_t *k : kExact)
        if (_wcsicmp(exe, k) == 0) return true;
    // Never throttle GPU drivers, overlays, controller tools, stores, Discord, emulators, or dev tools
    static const wchar_t *const kPref[] = {
        L"nv", L"amd", L"radeon", L"igfx", L"intel", L"rtss", L"msiafterburner", L"steam",
        L"discord", L"ds4", L"dualsense", L"hidhide", L"obs", L"brontide", L"eden", L"ryujinx",
        L"yuzu", L"dolphin", L"rpcs3", L"pcsx2", L"retroarch", L"antigravity", L"code",
        L"easyanticheat", L"beservice", L"vgk", L"vgc",
    };
    for (const wchar_t *p : kPref)
        if (w_starts_with_ci(exe, p)) return true;
    return false;
}

static std::set<DWORD> collect_tree(DWORD root_pid) {
    std::set<DWORD> pids;
    if (!root_pid) return pids;
    pids.insert(root_pid);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return pids;
    std::vector<std::pair<DWORD, DWORD>> edges;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof pe;
    if (Process32FirstW(snap, &pe)) {
        do { edges.push_back({pe.th32ProcessID, pe.th32ParentProcessID}); } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    bool added = true;
    while (added) {
        added = false;
        for (const auto &[pid, ppid] : edges)
            if (pids.count(ppid) && pids.insert(pid).second) added = true;
    }
    return pids;
}

static void trim_user_background(DWORD active_game_pid) {
    DWORD my_pid = GetCurrentProcessId();
    DWORD my_sid = current_session_id();
    std::set<DWORD> protected_pids = collect_tree(active_game_pid);
    protected_pids.insert(my_pid);
    std::set<DWORD> already_throttled;
    for (const auto &tp : g_throttled) already_throttled.insert(tp.pid);

    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof pe;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ProcessID <= 4 || protected_pids.count(pe.th32ProcessID)) continue;
            DWORD sid = 0;
            if (!ProcessIdToSessionId(pe.th32ProcessID, &sid) || sid != my_sid) continue;

            if (is_clutter_exe(pe.szExeFile)) {
                if (HANDLE hp = OpenProcess(PROCESS_TERMINATE, FALSE, pe.th32ProcessID)) {
                    if (TerminateProcess(hp, 0)) g_stats.clutter_closed++;
                    CloseHandle(hp);
                }
                continue;
            }
            if (already_throttled.count(pe.th32ProcessID) || is_protected_exe(pe.szExeFile)) continue;
            if (HANDLE hp = OpenProcess(PROCESS_SET_INFORMATION | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pe.th32ProcessID)) {
                DWORD orig = GetPriorityClass(hp);
                if (orig == NORMAL_PRIORITY_CLASS) {
                    if (SetPriorityClass(hp, BELOW_NORMAL_PRIORITY_CLASS)) {
                        set_eco_qos(hp, true);
                        g_throttled.push_back({pe.th32ProcessID, orig});
                        g_stats.apps_throttled = (int)g_throttled.size();
                    }
                }
                CloseHandle(hp);
            }
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
}

static void restore_throttled_background() {
    for (const auto &tp : g_throttled) {
        if (HANDLE hp = OpenProcess(PROCESS_SET_INFORMATION, FALSE, tp.pid)) {
            set_eco_qos(hp, false);
            SetPriorityClass(hp, tp.orig_prio ? tp.orig_prio : NORMAL_PRIORITY_CLASS);
            CloseHandle(hp);
        }
    }
    g_throttled.clear();
    g_stats.apps_throttled = 0;
}

static int run_elevated_service_op(HWND hwnd, const wchar_t *flag, const std::string &state_file) {
    std::wstring self = self_exe_path_w();
    if (self.empty()) return 0;
    std::wstring params = std::wstring(flag) + L" " + quote_w(to_wide(state_file));
    SHELLEXECUTEINFOW sei{};
    sei.cbSize = sizeof sei;
    sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
    sei.hwnd = hwnd;
    sei.lpVerb = L"runas";
    sei.lpFile = self.c_str();
    sei.lpParameters = params.c_str();
    sei.nShow = SW_HIDE;
    if (!ShellExecuteExW(&sei)) return -1;
    if (sei.hProcess) {
        WaitForSingleObject(sei.hProcess, 15000);
        CloseHandle(sei.hProcess);
    }
    size_t n = 0;
    int count = 0;
    if (char *d = (char *)SDL_LoadFile(state_file.c_str(), &n)) {
        for (size_t i = 0; i < n; ++i) if (d[i] == '\n') ++count;
        SDL_free(d);
    }
    return count;
}

static void pause_services_if_requested(SDL_Window *win) {
    if (!cfg().console_extreme_trim || demo_mode() || getenv("SANCTUM_SHOT")) return;
    if (g_stats.services_paused > 0) return;
    g_services_state = services_state_path();
    HWND hw = win ? (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(win), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr) : nullptr;
    int n = run_elevated_service_op(hw, L"--console-services-pause", g_services_state);
    if (n >= 0) {
        g_stats.services_paused = n;
        sanctum_log("console: paused %d non-gaming Windows services", n);
    } else {
        sanctum_log("console: Extreme Service Trim UAC declined or failed");
    }
}

static void restore_services_if_paused() {
    std::string sp = g_services_state.empty() ? services_state_path() : g_services_state;
    if (!SDL_GetPathInfo(sp.c_str(), nullptr)) {
        g_stats.services_paused = 0;
        return;
    }
    run_elevated_service_op(nullptr, L"--console-services-restore", sp);
    g_stats.services_paused = 0;
    sanctum_log("console: restored paused Windows services");
}

void console_mode_enter(SDL_Window *win) {
    if (demo_mode() || getenv("SANCTUM_SHOT")) return;
    if (g_stats.active) return;
    g_stats.active = true;
    g_stats.shell_boot_mode = g_shell_boot;
    g_stats.clutter_closed = 0;
    spawn_watchdog_once();

    // Ensure fullscreen console presentation
    if (win && !getenv("SANCTUM_WINDOWED")) SDL_SetWindowFullscreen(win, true);

    // Hide taskbar & desktop icons immediately, then optionally stop explorer.exe cleanly
    set_shell_chrome_visible(false);
    g_stats.taskbar_hidden = true;
    if (cfg().console_kill_explorer || g_shell_boot) {
        g_stats.explorer_stopped = stop_explorer_gracefully();
    } else {
        g_stats.explorer_stopped = false;
    }

    if (cfg().console_quiet_apps) trim_user_background(0);
    if (cfg().console_extreme_trim) pause_services_if_requested(win);
    sanctum_log("console: entered (%s)", console_mode_summary().c_str());
}

void console_mode_exit(bool restore_explorer) {
    if (!g_stats.active && !g_shell_boot) return;
    restore_throttled_background();
    restore_services_if_paused();
    if (restore_explorer) {
        mark_clean_exit_sentinel(true);
        start_explorer_clean();
        set_shell_chrome_visible(true);
    }
    g_stats.active = false;
    g_stats.explorer_stopped = false;
    g_stats.taskbar_hidden = false;
    g_stats.clutter_closed = 0;
    sanctum_log("console: exited (restore_explorer=%d)", (int)restore_explorer);
}

void console_mode_init(SDL_Window *win) {
    if (demo_mode() || getenv("SANCTUM_SHOT")) return;
    // Recover any services left paused by a previous abrupt power-off if Console Mode is now off
    if (!cfg().console_mode && !g_shell_boot) {
        std::string sp = services_state_path();
        if (SDL_GetPathInfo(sp.c_str(), nullptr)) restore_services_if_paused();
        return;
    }
    console_mode_enter(win);
}

void console_mode_on_game_start(unsigned long game_pid) {
    if (!g_stats.active || demo_mode()) return;
    if (cfg().console_quiet_apps) trim_user_background((DWORD)game_pid);
}

void console_mode_on_game_exit() {
    if (!g_stats.active || demo_mode()) return;
    // Re-ensure shell chrome stays hidden if anything poked Explorer while the game ran
    set_shell_chrome_visible(false);
}

void console_mode_shutdown() {
    if (g_stats.active || g_shell_boot) console_mode_exit(true);
    else if (g_watchdog_spawned) mark_clean_exit_sentinel(true);
}

std::string console_mode_summary() {
    if (!g_stats.active) return "Inactive  ·  Standard Windows desktop";
    std::string s = g_stats.shell_boot_mode ? "Console Shell active" : "Active";
    s += g_stats.explorer_stopped ? "  ·  Explorer stopped" : "  ·  Taskbar hidden";
    if (g_stats.clutter_closed > 0) s += "  ·  " + std::to_string(g_stats.clutter_closed) + " clutter closed";
    if (g_stats.apps_throttled > 0) s += "  ·  " + std::to_string(g_stats.apps_throttled) + " apps EcoQoS";
    if (g_stats.services_paused > 0) s += "  ·  " + std::to_string(g_stats.services_paused) + " services paused";
    return s;
}

static const wchar_t *kWinlogonKey = L"Software\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon";

bool console_shell_is_enabled() {
    wchar_t buf[1024]{};
    DWORD sz = sizeof buf;
    if (RegGetValueW(HKEY_CURRENT_USER, kWinlogonKey, L"Shell", RRF_RT_REG_SZ, nullptr, buf, &sz) != ERROR_SUCCESS)
        return false;
    std::wstring s(buf);
    for (wchar_t &c : s) if (c >= L'A' && c <= L'Z') c += L'a' - L'A';
    return s.find(L"steeltemple-sanctum.exe") != std::wstring::npos;
}

static void write_rescue_script() {
    std::wstring self = self_exe_path_w();
    size_t sl = self.find_last_of(L"\\/");
    if (sl == std::wstring::npos) return;
    std::string bat = to_utf8(self.substr(0, sl).c_str()) + "\\Restore-Windows-Desktop.bat";
    const char *body =
        "@echo off\r\n"
        "echo Restoring standard Windows Desktop shell for current user...\r\n"
        "reg delete \"HKCU\\Software\\Microsoft\\Windows NT\\CurrentVersion\\Winlogon\" /v Shell /f >nul 2>&1\r\n"
        "start \"\" \"%SystemRoot%\\explorer.exe\"\r\n"
        "echo Done! Standard Windows Desktop has been restored.\r\n"
        "timeout /t 2 >nul\r\n";
    SDL_SaveFile(bat.c_str(), body, SDL_strlen(body));
}

bool console_shell_set_enabled(bool on) {
    if (on) {
        std::wstring self = self_exe_path_w();
        if (self.empty()) return false;
        std::wstring val = quote_w(self) + L" --console-shell";
        LONG r = RegSetKeyValueW(HKEY_CURRENT_USER, kWinlogonKey, L"Shell", REG_SZ,
                                 val.c_str(), (DWORD)((val.size() + 1) * sizeof(wchar_t)));
        if (r != ERROR_SUCCESS) return false;
        write_rescue_script();
        sanctum_log("console: enabled HKCU Winlogon Console Shell (%s)", to_utf8(val.c_str()).c_str());
        return true;
    } else {
        LONG r = RegDeleteKeyValueW(HKEY_CURRENT_USER, kWinlogonKey, L"Shell");
        sanctum_log("console: disabled HKCU Winlogon Console Shell (res=%ld)", (long)r);
        return r == ERROR_SUCCESS || r == ERROR_FILE_NOT_FOUND;
    }
}

static bool run_shutdown_cmd(const wchar_t *args) {
    // Disarm Explorer watchdog so shutdown/restart doesn't pop up explorer.exe mid-reboot
    mark_clean_exit_sentinel(true);
    restore_throttled_background();
    restore_services_if_paused();
    wchar_t sys[MAX_PATH]{};
    GetSystemDirectoryW(sys, MAX_PATH);
    std::wstring exe = std::wstring(sys) + L"\\shutdown.exe";
    std::wstring cmd = quote_w(exe) + L" " + args;
    STARTUPINFOW si{};
    si.cb = sizeof si;
    PROCESS_INFORMATION pi{};
    if (CreateProcessW(exe.c_str(), cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) {
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
        return true;
    }
    return false;
}

bool console_power_restart() { return run_shutdown_cmd(L"/r /t 0"); }
bool console_power_shutdown() { return run_shutdown_cmd(L"/s /t 0"); }

#else
int console_mode_handle_cli(int, char **) { return -1; }
void console_mode_init(SDL_Window *) {}
void console_mode_enter(SDL_Window *) {}
void console_mode_exit(bool) {}
void console_mode_on_game_start(unsigned long) {}
void console_mode_on_game_exit() {}
void console_mode_shutdown() {}
std::string console_mode_summary() { return "Unavailable on this platform"; }
bool console_shell_is_enabled() { return false; }
bool console_shell_set_enabled(bool) { return false; }
bool console_power_restart() { return false; }
bool console_power_shutdown() { return false; }
#endif

}  // namespace sanctum
