#include "launch.h"

#include <algorithm>
#include <atomic>
#include <cstring>
#include <ctime>
#include <map>
#include <mutex>
#include <set>
#include <vector>

#include "app.h"
#include "config.h"
#include "console_mode.h"
#include "discord_rpc.h"
#include "hud.h"
#include "input.h"
#include "overlay.h"
#include "perf.h"
#include "platform.h"
#include "port_settings.h"
#include "sound.h"
#include "sync.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>
#else
#include <cstdio>
#include <cstdlib>
#include <signal.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace sanctum {

// ---- each port's start profile, as its own launcher starts the game
//   {dir}  the copy's folder        {ver}  its version        {gpu}  NVIDIA / AMD / Intel
struct Profile {
    const char *id;
    std::vector<const char *> args;          // after the program
    std::vector<const char *> env;           // NAME=value, set only if the player has not set it; "!NAME=value"
                                             // always (from Sanctum a game starts directly, never on its start screen)
    std::vector<const char *> ready;         // relative paths that must exist to Play
    std::vector<const char *> make_dirs;     // created before the start
    const char *log;                         // the game's log, relative
    const char *profile_env;                 // the environment variable naming the player profile, or nullptr
};

static const Profile kProfiles[] = {
    // MKW-THWOMP: the start screen is inside mkw.exe; --play goes straight in. mkwgame.dll is the game the first
    // setup builds from the player's files (runtime/core/boot/main.c want_launcher)
    {"mkw-thwomp", {"--play"}, {"!MKW_NO_LAUNCHER=1"}, {"mkw.exe", "mkwgame.dll"}, {}, "logs\\mkw.log", "MKW_PLAYER"},
    // MasterSword: the dump beside the program, passed explicitly (MasterSwordLauncher.py launch_game)
    {"mastersword", {"{dir}\\image.bin", "--romfs", "{dir}\\romfs", "--user", "{dir}\\user"},
     {"MasterSword_GPU_NAME={gpu}"}, {"mastersword.exe", "image.bin", "romfs"}, {"user"}, "hookshot_log.txt", nullptr},
    // TotK: totk.exe from its folder, with exefs and romfs beside it (launcher/totk_launcher.cpp launch_game)
    {"totk", {}, {}, {"totk.exe", "exefs", "romfs"}, {}, "logs\\totk.log", nullptr},
    // the universal-tool ports: the program the first setup built, from its folder (MTFLauncher.py launch_game)
    // NS2_SHOW_LAUNCHER=0: the universal runtime's own start screen (runtime/ui/launcher) is skipped; the environment
    // wins over <game>.ini (runtime/cfg.c)
    {"slowseparation", {}, {"!NS2_SHOW_LAUNCHER=0"}, {"ff.exe"}, {}, "logs\\ff.log", nullptr},
    {"shadowracket", {}, {"!NS2_SHOW_LAUNCHER=0", "!MTF_SHOW_LAUNCHER=0"}, {"mtf.exe"}, {}, "logs\\mtf.log", nullptr},
    // DKB: dkb.exe (Pure-Rust 0.3.0 packs to romfs_packed\romfs.bin; older builds used romfs\romfs.bin)
    {"dkb-bananas", {}, {"DKB_GPU_NAME={gpu}", "!NS2_SHOW_LAUNCHER=0", "!DKB_SHOW_LAUNCHER=0"}, {"dkb.exe"}, {}, "logs\\dkb.log", nullptr},
    {"wonderbloom", {}, {"!NS2_SHOW_LAUNCHER=0"}, {"smbw.exe"}, {}, "logs\\smbw.log", nullptr},
    {"yatmb", {}, {"!NS2_SHOW_LAUNCHER=0", "!YATMB_SHOW_LAUNCHER=0"}, {"yatmb.exe"}, {}, "logs\\yatmb.log", nullptr},
    {"orbit", {}, {"!NS2_SHOW_LAUNCHER=0"}, {"orbitals.exe"}, {}, "logs\\orbitals.log", nullptr},
    {"sunhound", {}, {"!NS2_SHOW_LAUNCHER=0"}, {"starfox.exe"}, {}, "logs\\starfox.log", nullptr},
    {"byeguide", {}, {"!NS2_SHOW_LAUNCHER=0"}, {"welcometour.exe"}, {}, "logs\\welcometour.log", nullptr},
    {"skywardtears", {}, {"!NS2_SHOW_LAUNCHER=0", "!TOTK_SHOW_LAUNCHER=0"}, {"totk.exe"}, {}, "logs\\totk.log", nullptr},
    {"wildwinds", {}, {"!NS2_SHOW_LAUNCHER=0"}, {"botw.exe"}, {}, "logs\\botw.log", nullptr},
    {"smpj-dicebreaker", {}, {"!NS2_SHOW_LAUNCHER=0", "!SMPJ_SHOW_LAUNCHER=0"}, {"smpj.exe"}, {}, "logs\\smpj.log", nullptr},
};

static const Profile *profile_of(const Port &p) {
    for (const Profile &pr : kProfiles)
        if (!strcmp(pr.id, p.id)) return &pr;
    return nullptr;
}

static std::string port_log_rel(const Port &p) {
    if (!p.log_rel.empty()) return pnorm(p.log_rel);
    if (const Profile *pr = profile_of(p); pr && pr->log) return pnorm(pr->log);
    if (!p.custom && p.exe && p.exe[0]) {
        std::string stem = p.exe;
        if (stem.size() > 4 && SDL_strcasecmp(stem.c_str() + stem.size() - 4, ".exe") == 0)
            stem.resize(stem.size() - 4);
        if (!stem.empty()) return std::string("logs") + SANCTUM_SEP + stem + ".log";
    }
    return {};
}

static bool exists(const std::string &p) { return SDL_GetPathInfo(p.c_str(), nullptr); }

std::string missing_for_play(const Port &p, const Install &in) {
#ifndef _WIN32
    return port_executable_path(p, in.dir, false).empty() ? (p.exe ? p.exe : "game") : "";
#else
    const Profile *pr = profile_of(p);
    if (!pr) return exists(in.dir + "\\" + p.exe) ? "" : p.exe;
    // MasterSword 0.3.0+ uses organized data\image.bin (with in-place .nup or romfs) and launches MasterSword.exe directly.
    if (!strcmp(p.id, "mastersword") && exists(in.dir + "\\" + p.exe) && exists(in.dir + "\\data\\image.bin"))
        return "";
    std::string miss;
    for (const char *f : pr->ready)
        if (!exists(in.dir + "\\" + f)) miss += (miss.empty() ? "" : ", ") + std::string(f);
    return miss;
#endif
}

bool can_play(const Port &p, const Install &in) { return missing_for_play(p, in).empty(); }

static std::string gpu_vendor() {
    static std::string v;
    if (!v.empty()) return v;
    v = "Other";
#ifdef _WIN32
    DISPLAY_DEVICEW d{};
    d.cb = sizeof d;
    for (DWORD i = 0; EnumDisplayDevicesW(nullptr, i, &d, 0); ++i) {
        if (!(d.StateFlags & DISPLAY_DEVICE_PRIMARY_DEVICE)) continue;
        std::wstring s = d.DeviceString;
        if (s.find(L"NVIDIA") != std::wstring::npos) v = "NVIDIA";
        else if (s.find(L"AMD") != std::wstring::npos || s.find(L"Radeon") != std::wstring::npos) v = "AMD";
        else if (s.find(L"Intel") != std::wstring::npos) v = "Intel";
        break;
    }
#else
    for (int c = 0; c < 4; ++c) {
        char p[64];
        SDL_snprintf(p, sizeof p, "/sys/class/drm/card%d/device/vendor", c);
        size_t n = 0;
        if (char *d = (char *)SDL_LoadFile(p, &n)) {
            std::string s(d, n);
            SDL_free(d);
            if (s.find("0x10de") != std::string::npos) { v = "NVIDIA"; break; }
            if (s.find("0x1002") != std::string::npos) { v = "AMD"; break; }
            if (s.find("0x8086") != std::string::npos) { v = "Intel"; break; }
        }
    }
#endif
    return v;
}

static std::string expand(const char *t, const Install &in) {
    std::string s = t;
    auto rep = [&](const char *k, const std::string &v) {
        for (size_t at; (at = s.find(k)) != std::string::npos;) s.replace(at, strlen(k), v);
    };
    rep("{dir}", in.dir);
    rep("{ver}", in.version);
    rep("{gpu}", gpu_vendor());
    return s;
}

// ---- the running game
#ifdef _WIN32
static HANDLE g_proc = nullptr;
static DWORD g_pid = 0;
#else
static pid_t g_pid = 0;
#endif
static int g_port = -1;
static Install g_in;
static Uint64 g_started;
static bool g_starting;   // started, its window not up yet: Sanctum shows Starting and keeps the foreground
static bool g_suspended = false;
static bool g_overlay_paused = false;   // soft-frozen while Quick Overlay / Sanctum is in front (blocks background pad bleed)
static bool g_tree_frozen = false;      // exact 1-to-1 balance guard for NtSuspendProcess / NtResumeProcess
static Uint64 g_overlay_pause_at = 0;
static Uint64 g_suspend_at = 0;
static Uint64 g_suspended_ms = 0;
static std::map<int, LastRun> g_last;

#ifdef _WIN32
using NtProcFn = LONG (NTAPI *)(HANDLE);
static NtProcFn nt_suspend_fn() {
    static NtProcFn fn = (NtProcFn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtSuspendProcess");
    return fn;
}
static NtProcFn nt_resume_fn() {
    static NtProcFn fn = (NtProcFn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtResumeProcess");
    return fn;
}

static std::wstring utf8_w(const std::string &s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, nullptr, 0);
    if (n <= 0) return {};
    std::wstring w(n - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.c_str(), -1, w.data(), n);
    return w;
}

static std::wstring quote_arg_w(const std::wstring &s) {
    if (!s.empty() && s.find_first_of(L" \t\"") == std::wstring::npos) return s;
    std::wstring out = L"\"";
    for (size_t i = 0; i < s.size(); ++i) {
        size_t bs = 0;
        while (i < s.size() && s[i] == L'\\') ++bs, ++i;
        if (i == s.size()) { out.append(bs * 2, L'\\'); break; }
        if (s[i] == L'"') { out.append(bs * 2 + 1, L'\\'); out += L'"'; }
        else { out.append(bs, L'\\'); out += s[i]; }
    }
    out += L'"';
    return out;
}
#endif

// the last-run check runs on a worker (THWOMP's checker is a Python start, about a second)
static std::mutex g_lock;
static std::vector<std::pair<int, LastRun>> g_judged;

static std::vector<std::string> split_args(const std::string &s) {
    std::vector<std::string> out;
    std::string cur;
    bool in_q = false;
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '"') { in_q = !in_q; continue; }
        if (!in_q && (c == ' ' || c == '\t')) {
            if (!cur.empty()) out.push_back(cur), cur.clear();
            continue;
        }
        cur += c;
    }
    if (!cur.empty()) out.push_back(cur);
    return out;
}

static void apply_custom_env(SDL_Environment *env, const std::string &spec) {
    if (spec.empty()) return;
    size_t at = 0;
    while (at < spec.size()) {
        size_t end = spec.find_first_of(";\n", at);
        if (end == std::string::npos) end = spec.size();
        std::string tok = spec.substr(at, end - at);
        at = end + 1;
        size_t a = tok.find_first_not_of(" \t\r"), b = tok.find_last_not_of(" \t\r");
        if (a == std::string::npos) continue;
        tok = tok.substr(a, b - a + 1);
        size_t eq = tok.find('=');
        if (eq == std::string::npos || eq == 0) continue;
        std::string k = tok.substr(0, eq), v = tok.substr(eq + 1);
        SDL_SetEnvironmentVariable(env, k.c_str(), v.c_str(), true);
    }
}

std::string port_save_dir(const Port &p, const Install &in) {
    if (!strcmp(p.id, "mastersword")) {
        if (exists(in.dir + SANCTUM_SEP "user" SANCTUM_SEP "save")) return in.dir + SANCTUM_SEP "user" SANCTUM_SEP "save";
        if (exists(in.dir + SANCTUM_SEP "user")) return in.dir + SANCTUM_SEP "user";
        return {};
    }
    for (const char *rel : {"profile", "saves", "save", "user" SANCTUM_SEP "save"})
        if (exists(in.dir + SANCTUM_SEP + rel)) return in.dir + SANCTUM_SEP + rel;
    return {};
}

#ifdef _WIN32
static HWND hwnd_of(SDL_Window *w) {
    return (HWND)SDL_GetPointerProperty(SDL_GetWindowProperties(w), SDL_PROP_WINDOW_WIN32_HWND_POINTER, nullptr);
}

bool launch(SDL_Window *w, int port_i, const Install &in, bool own_launcher) {
    if (g_proc) { sound_play(SFX_ERROR); toast("A game is already running"); return false; }
    if (demo_mode()) { sound_play(SFX_ERROR); toast("Demo mode: games don't start"); return false; }
    const Port &p = ports()[port_i];
    const Profile *pr = profile_of(p);
    bool play = !own_launcher && can_play(p, in);
    if (!play && !p.launcher) { sound_play(SFX_ERROR); toast(std::string(p.name) + " is missing " + missing_for_play(p, in)); return false; }

    std::string exe = in.dir + "\\" + (play ? p.exe : p.launcher);
    std::string cwd = in.dir;
    std::vector<std::string> argv{exe};
    auto ends_ci = [](const std::string &s, const char *suf) {
        size_t sl = SDL_strlen(suf);
        return s.size() >= sl && SDL_strcasecmp(s.c_str() + s.size() - sl, suf) == 0;
    };
    // Resolve legacy or direct .lnk custom shortcuts cleanly so CreateProcessW never fails with Win32 error 193
    if (ends_ci(exe, ".lnk")) {
        ShortcutInfo sc;
        if (!resolve_shortcut(exe, sc) || sc.target.empty()) {
            sound_play(SFX_ERROR);
            toast("Could not resolve shortcut target for " + std::string(p.title), 4);
            return false;
        }
        exe = sc.target;
        if (!sc.working_dir.empty() && exists(sc.working_dir)) {
            cwd = sc.working_dir;
        } else {
            size_t sl = exe.find_last_of("\\/");
            if (sl != std::string::npos) cwd = exe.substr(0, sl);
        }
        argv = {exe};
        if (!sc.args.empty())
            for (auto &a : split_args(sc.args)) argv.push_back(std::move(a));
    }
    if (play && pr) {
        // MasterSword 0.3.0+ (data\image.bin) finds its own image/romfs/profile beside MasterSword.exe without legacy CLI flags.
        bool ms_organized = !strcmp(p.id, "mastersword") && exists(in.dir + "\\data\\image.bin");
        if (!ms_organized)
            for (const char *a : pr->args) argv.push_back(expand(a, in));
    }
    std::vector<std::string> steam_env_kv;
    if (play) {
        auto it = cfg().launch_args.find(p.id);
        if (it != cfg().launch_args.end() && !it->second.empty()) {
            auto toks = split_args(it->second);
            // Support Steam-style "KEY=VAL %command% -dx12 -fullscreen" as well as plain "-dx12 -fullscreen"
            size_t cmd_pos = toks.size();
            for (size_t i = 0; i < toks.size(); ++i)
                if (SDL_strcasecmp(toks[i].c_str(), "%command%") == 0) { cmd_pos = i; break; }
            if (cmd_pos < toks.size()) {
                for (size_t i = 0; i < cmd_pos; ++i)
                    if (toks[i].find('=') != std::string::npos) steam_env_kv.push_back(toks[i]);
                for (size_t i = cmd_pos + 1; i < toks.size(); ++i) argv.push_back(toks[i]);
            } else {
                for (auto &extra : toks) argv.push_back(std::move(extra));
            }
        }
    }
    // Support .bat / .cmd scripts cleanly through cmd.exe /c
    bool is_batch = ends_ci(exe, ".bat") || ends_ci(exe, ".cmd");
    if (is_batch) {
        const char *cs = getenv("COMSPEC");
        std::string cmd_exe = (cs && *cs) ? std::string(cs) : std::string("C:\\Windows\\System32\\cmd.exe");
        std::vector<std::string> wrapped = {cmd_exe, "/c"};
        for (auto &a : argv) wrapped.push_back(std::move(a));
        exe = cmd_exe;
        argv = std::move(wrapped);
    }

    // the environment: Sanctum's own, plus what the port's launcher would add (never over the player's own values)
    SDL_Environment *env = SDL_CreateEnvironment(true);
    if (play && pr) {
        for (const char *d : pr->make_dirs) SDL_CreateDirectory((in.dir + "\\" + d).c_str());
        for (const char *e : pr->env) {
            bool force = e[0] == '!';
            std::string kv = expand(force ? e + 1 : e, in);
            size_t eq = kv.find('=');
            if (eq == std::string::npos || kv.substr(eq + 1) == "Other") continue;
            SDL_SetEnvironmentVariable(env, kv.substr(0, eq).c_str(), kv.substr(eq + 1).c_str(), force);
        }
        if (pr->profile_env && !cfg().profile.empty())
            SDL_SetEnvironmentVariable(env, pr->profile_env, cfg().profile.c_str(), false);
        // MasterSword creates its window before loading mastersword_options.ini: forward fullscreen=1 via HOS_FULLSCREEN
        // so it opens directly into borderless fullscreen instead of flashing a white-titlebar window while shaders load.
        if (!strcmp(p.id, "mastersword")) {
            Ini ms_ini;
            std::string fs;
            if (ms_ini.load(in.dir + "\\mastersword_options.ini") && ms_ini.get("fullscreen", fs) && fs == "1")
                SDL_SetEnvironmentVariable(env, "HOS_FULLSCREEN", "1", false);
        }
    } else if (play && !pr && !p.custom && p.launcher) {
        // Dynamically catalogued Universal-NS2 port: skip its own launcher on direct Play
        SDL_SetEnvironmentVariable(env, "NS2_SHOW_LAUNCHER", "0", true);
    }
    if (play) {
        auto it = cfg().launch_env.find(p.id);
        if (it != cfg().launch_env.end() && !it->second.empty()) apply_custom_env(env, it->second);
        for (const std::string &kv : steam_env_kv) apply_custom_env(env, kv);
    }

    // Build UTF-16 command line & environment block and launch with CREATE_NO_WINDOW so console-subsystem games
    // (totk/ff/mtf/dkb/smbw/yatmb) never pop up a blank black terminal window beside/before the game window.
    std::wstring cmd;
    for (size_t i = 0; i < argv.size(); ++i) {
        if (i) cmd += L' ';
        cmd += quote_arg_w(utf8_w(argv[i]));
    }
    std::vector<std::wstring> env_list;
    if (char **vars = SDL_GetEnvironmentVariables(env)) {
        for (int i = 0; vars[i]; ++i) {
            std::wstring we = utf8_w(vars[i]);
            if (!we.empty()) env_list.push_back(std::move(we));
        }
        SDL_free(vars);
    }
    SDL_DestroyEnvironment(env);
    std::sort(env_list.begin(), env_list.end(), [](const std::wstring &a, const std::wstring &b) {
        size_t ea = a.find(L'='), eb = b.find(L'=');
        std::wstring ka = a.substr(0, ea), kb = b.substr(0, eb);
        return _wcsicmp(ka.c_str(), kb.c_str()) < 0;
    });
    std::vector<wchar_t> env_block;
    for (const auto &we : env_list) {
        env_block.insert(env_block.end(), we.begin(), we.end());
        env_block.push_back(L'\0');
    }
    if (!env_block.empty()) env_block.push_back(L'\0');

    // Console-subsystem SteelTemple ports and batch wrappers use CREATE_NO_WINDOW + NUL stdio so no blank terminal pops up.
    // Commercial custom PC games (UE5, RE Engine, Steamworks, DRM/anti-cheat) launch with clean Explorer-standard flags.
    bool hide_console = !p.custom || is_batch;
    HANDLE nul = nullptr;
    STARTUPINFOW si{};
    si.cb = sizeof si;
    if (hide_console) {
        SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
        nul = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE,
                          &sa, OPEN_EXISTING, 0, nullptr);
        si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = si.hStdOutput = nul ? nul : INVALID_HANDLE_VALUE;
        // MasterSword (host/hos_main.c) only opens & rotates hookshot_log.txt when STD_ERROR_HANDLE is invalid/unknown;
        // passing NUL (FILE_TYPE_CHAR) makes it discard all logs into NUL instead of writing hookshot_log.txt.
        si.hStdError = (std::strcmp(p.id, "mastersword") == 0) ? INVALID_HANDLE_VALUE : (nul ? nul : INVALID_HANDLE_VALUE);
    }
    PROCESS_INFORMATION pi{};
    std::wstring exe_w = utf8_w(exe), cwd_w = utf8_w(cwd);
    DWORD flags = (hide_console ? CREATE_NO_WINDOW : 0) | (env_block.empty() ? 0 : CREATE_UNICODE_ENVIRONMENT);
    BOOL ok = CreateProcessW(exe_w.c_str(), cmd.data(), nullptr, nullptr, hide_console ? TRUE : FALSE, flags,
                             env_block.empty() ? nullptr : (LPVOID)env_block.data(), cwd_w.c_str(), &si, &pi);
    if (nul) CloseHandle(nul);
    if (!ok) {
        DWORD err = GetLastError();
        // Fallback to ShellExecuteExW for games requiring administrator elevation (Win32 error 740: RUNASADMIN compat
        // flag or requireAdministrator manifest) or shell-handled executables/shortcuts (193 / 1155).
        if (err == ERROR_ELEVATION_REQUIRED || err == ERROR_BAD_EXE_FORMAT || err == ERROR_NO_ASSOCIATION) {
            std::wstring params_w;
            for (size_t i = 1; i < argv.size(); ++i) {
                if (!params_w.empty()) params_w += L' ';
                params_w += quote_arg_w(utf8_w(argv[i]));
            }
            SHELLEXECUTEINFOW sei{};
            sei.cbSize = sizeof sei;
            sei.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC | SEE_MASK_FLAG_NO_UI;
            sei.hwnd = hwnd_of(w);
            sei.lpVerb = (err == ERROR_ELEVATION_REQUIRED) ? L"runas" : nullptr;
            sei.lpFile = exe_w.c_str();
            sei.lpParameters = params_w.empty() ? nullptr : params_w.c_str();
            sei.lpDirectory = cwd_w.c_str();
            sei.nShow = SW_SHOWNORMAL;
            if (ShellExecuteExW(&sei)) {
                ok = TRUE;
                pi.hProcess = sei.hProcess;
                pi.hThread = nullptr;
                pi.dwProcessId = sei.hProcess ? GetProcessId(sei.hProcess) : 0;
                sanctum_log("launch: %s started via ShellExecuteExW (orig err=%lu, verb=%s, pid=%lu)",
                            p.id, (unsigned long)err, err == ERROR_ELEVATION_REQUIRED ? "runas" : "open",
                            (unsigned long)pi.dwProcessId);
            } else {
                err = GetLastError();
            }
        }
        if (!ok) {
            sound_play(SFX_ERROR);
            if (err == ERROR_CANCELLED)
                toast("Launch cancelled (administrator permission required)", 4);
            else
                toast(std::string("Could not start ") + p.title + " (Win32 error " + std::to_string(err) + ")", 4);
            return false;
        }
    }
    if (pi.hThread) CloseHandle(pi.hThread);
    if (!pi.hProcess) {
        // Shell handed off without a trackable handle (e.g. already-running single-instance launcher)
        sound_play(SFX_LAUNCH);
        toast("Started " + std::string(p.title), 3);
        return true;
    }
    g_proc = pi.hProcess;
    g_pid = pi.dwProcessId;
    sanctum_log("launch: %s pid=%lu exe=%s", p.id, (unsigned long)g_pid, exe.c_str());
    g_port = port_i, g_in = in, g_started = SDL_GetTicks();
    g_suspended = false, g_overlay_paused = false, g_tree_frozen = false, g_overlay_pause_at = 0;
    g_suspend_at = 0, g_suspended_ms = 0;
    g_last.erase(port_i);
    hud_reset();
    perf_boost_game_start(g_proc, g_pid);
    console_mode_on_game_start((unsigned long)g_pid);
    if (play) {
        auto hzit = cfg().refresh_hz.find(p.id);
        if (hzit != cfg().refresh_hz.end() && hzit->second > 0) {
            if (display_refresh_override_push((void *)hwnd_of(w), hzit->second))
                sanctum_log("launch: switched display to %d Hz for %s", hzit->second, p.id);
            else
                sanctum_log("launch: display refresh override %d Hz unavailable on current desktop", hzit->second);
        }
    }
    // Sanctum stays in front (its Starting screen) until the game's window is up, then hands it the foreground.
    if (g_pid) AllowSetForegroundWindow(g_pid);
    g_starting = true;
    sound_play(SFX_LAUNCH);
    discord_rpc_set_activity(std::string("Playing ") + p.title, p.custom ? "via SteelTemple Sanctum" : (std::string("SteelTemple ") + p.name));
    (void)w;
    return true;
}

// ---- the foreground, handed over and taken back
// Collect root_pid plus any descendant PIDs (needed for PyInstaller --onefile launchers and game bootstrappers
// where a child process owns the visible window).
static std::set<DWORD> collect_process_tree(DWORD root_pid) {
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

struct Find {
    const std::set<DWORD> *pids;
    HWND found;
    DWORD found_pid;
};
static BOOL CALLBACK find_window(HWND h, LPARAM lp) {
    Find *f = (Find *)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (!f->pids || !f->pids->count(pid) || !IsWindowVisible(h) || GetWindow(h, GW_OWNER)) return TRUE;
    if (GetWindowLongW(h, GWL_EXSTYLE) & WS_EX_TOOLWINDOW) return TRUE;
    wchar_t cls[64];
    if (GetClassNameW(h, cls, 64) &&
        (!wcscmp(cls, L"ConsoleWindowClass") || !wcscmp(cls, L"PseudoConsoleWindow") ||
         !wcscmp(cls, L"CASCADIA_HOSTING_WINDOW_CLASS")))
        return TRUE;   // a console or Windows Terminal beside the game is not the game
    if (!IsIconic(h)) {
        RECT r;
        if (!GetWindowRect(h, &r) || r.right - r.left < 160 || r.bottom - r.top < 120) return TRUE;   // a real window
    }
    f->found = h;
    f->found_pid = pid;
    return FALSE;
}

// Non-blocking foreground handoff to a game window (never calls synchronous BringWindowToTop/SetFocus across
// processes, so a game initializing Vulkan/shaders before pumping messages never freezes Sanctum).
static void handoff_to_game(HWND h, const std::set<DWORD> &pids, bool restoring = false) {
    for (DWORD pid : pids) AllowSetForegroundWindow(pid);
    if (!h) return;
    if (IsIconic(h) || restoring) ShowWindowAsync(h, IsZoomed(h) ? SW_SHOWMAXIMIZED : SW_RESTORE);
    SetForegroundWindow(h);
    SetWindowPos(h, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_ASYNCWINDOWPOS);
}

// Windows lets only the foreground process give the foreground away; when Sanctum is not it (coming back from a
// game), a tap of Alt lifts that lock for the next call, the usual way for a program the player is returning to.
static void bring_to_front(HWND h, bool unlock, bool keep_topmost = false) {
    if (!h) return;
    if (IsIconic(h)) ShowWindow(h, SW_RESTORE);
    else ShowWindow(h, SW_SHOW);
    if (unlock) {
        INPUT in[2] = {};
        in[0].type = in[1].type = INPUT_KEYBOARD;
        in[0].ki.wVk = in[1].ki.wVk = VK_MENU;
        in[1].ki.dwFlags = KEYEVENTF_KEYUP;
        SendInput(2, in, sizeof(INPUT));
    }
    if (keep_topmost) {
        SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
    }
    SetForegroundWindow(h);
    BringWindowToTop(h);
    if (!keep_topmost && GetForegroundWindow() != h) {
        // Fallback when Windows' foreground lock resists over a borderless fullscreen Vulkan/DXGI/elevated game:
        // SwitchToThisWindow + brief TOPMOST -> NOTOPMOST pulse (never cross-process AttachThreadInput).
        SwitchToThisWindow(h, TRUE);
        SetWindowPos(h, HWND_TOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetWindowPos(h, HWND_NOTOPMOST, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_SHOWWINDOW);
        SetForegroundWindow(h);
        BringWindowToTop(h);
    }
    SetFocus(h);
}

static Uint64 g_reclaim_until = 0;
static Uint64 g_reclaim_next = 0;

// Find a live child process spawned by an exiting bootstrapper/stub executable (e.g. Unreal BootstrapPackagedGame).
static DWORD find_live_child_game(DWORD parent_pid) {
    if (!parent_pid) return 0;
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) return 0;
    PROCESSENTRY32W pe{};
    pe.dwSize = sizeof pe;
    DWORD best = 0;
    if (Process32FirstW(snap, &pe)) {
        do {
            if (pe.th32ParentProcessID != parent_pid || pe.th32ProcessID == parent_pid) continue;
            if (_wcsicmp(pe.szExeFile, L"conhost.exe") == 0 || _wcsicmp(pe.szExeFile, L"CrashReport.exe") == 0 ||
                _wcsicmp(pe.szExeFile, L"CrashReportClient.exe") == 0 || _wcsicmp(pe.szExeFile, L"WerFault.exe") == 0)
                continue;
            best = pe.th32ProcessID;
            break;
        } while (Process32NextW(snap, &pe));
    }
    CloseHandle(snap);
    return best;
}

bool launch_starting() { return g_proc && g_starting; }
std::string launch_starting_title() { return g_port >= 0 ? ports()[g_port].title : ""; }

bool game_running() { return g_proc != nullptr; }
bool game_suspended() { return g_proc != nullptr && g_suspended; }
bool game_frozen() { return g_proc != nullptr && g_tree_frozen; }
int running_port() { return g_proc ? g_port : -1; }
double running_seconds() {
    if (!g_proc) return 0;
    Uint64 now = SDL_GetTicks();
    Uint64 paused = g_suspended_ms + (g_suspended && now > g_suspend_at ? (now - g_suspend_at) : 0);
    Uint64 active = now > g_started + paused ? (now - g_started - paused) : 0;
    return active / 1000.0;
}

static BOOL CALLBACK post_close_cb(HWND h, LPARAM lp) {
    const auto *pids = (const std::set<DWORD> *)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pids && pids->count(pid) && IsWindowVisible(h) && !GetWindow(h, GW_OWNER))
        PostMessageW(h, WM_CLOSE, 0, 0);
    return TRUE;
}

static BOOL CALLBACK minimize_game_cb(HWND h, LPARAM lp) {
    const auto *pids = (const std::set<DWORD> *)lp;
    DWORD pid = 0;
    GetWindowThreadProcessId(h, &pid);
    if (pids && pids->count(pid) && IsWindowVisible(h) && !GetWindow(h, GW_OWNER))
        ShowWindowAsync(h, SW_MINIMIZE);
    return TRUE;
}

static bool suspend_resume_tree(bool do_suspend) {
    NtProcFn fn = do_suspend ? nt_suspend_fn() : nt_resume_fn();
    if (!fn || !g_proc) return false;
    std::set<DWORD> pids = collect_process_tree(g_pid);
    bool ok = (fn(g_proc) == 0);
    for (DWORD pid : pids) {
        if (pid == g_pid) continue;
        if (HANDLE ch = OpenProcess(PROCESS_SUSPEND_RESUME, FALSE, pid)) {
            fn(ch);
            CloseHandle(ch);
        }
    }
    return ok;
}

static bool set_tree_frozen(bool freeze) {
    if (!g_proc) { g_tree_frozen = false; return false; }
    if (freeze == g_tree_frozen) return true;   // idempotent: never double-suspend or double-resume
    if (!suspend_resume_tree(freeze)) return false;
    g_tree_frozen = freeze;
    return true;
}

void close_game(bool force) {
    if (!g_proc) return;
    std::set<DWORD> pids = collect_process_tree(g_pid);
    if (force || g_starting) {
        g_suspended = false;
        g_overlay_paused = false;
        g_tree_frozen = false;
        for (DWORD pid : pids) {
            if (pid == g_pid) continue;
            if (HANDLE ch = OpenProcess(PROCESS_TERMINATE, FALSE, pid)) {
                TerminateProcess(ch, 1);
                CloseHandle(ch);
            }
        }
        TerminateProcess(g_proc, 1);
        return;
    }
    // Resume first if paused/suspended so the game can process WM_CLOSE and save cleanly
    if (g_tree_frozen) {
        set_tree_frozen(false);
        g_suspended = false;
        g_overlay_paused = false;
        SDL_Delay(40);
    }
    Find f{&pids, nullptr, 0};
    if (!pids.empty()) EnumWindows(find_window, (LPARAM)&f);
    if (f.found) EnumWindows(post_close_cb, (LPARAM)&pids);
    else TerminateProcess(g_proc, 1);
}

static void park_sanctum_window(SDL_Window *w) {
    if (!w) return;
    // In Console Mode (explorer.exe stopped), SW_MINIMIZE shrinks a window to a tiny non-Explorer bottom-left stub
    // and breaks clean restore; hiding the window parks Sanctum cleanly at 0% GPU/CPU and restores 100% reliably.
    if (console_mode_stats().active || console_mode_is_shell_boot()) {
        SDL_HideWindow(w);
    } else {
        SDL_MinimizeWindow(w);
        if (HWND sw = hwnd_of(w); sw && !IsIconic(sw)) ShowWindowAsync(sw, SW_MINIMIZE);
    }
}

static void restore_sanctum_window(SDL_Window *w, bool unlock) {
    if (!w) return;
    HWND sw = hwnd_of(w);
    SDL_ShowWindow(w);
    SDL_RestoreWindow(w);
    if (sw) {
        if (IsIconic(sw)) ShowWindow(sw, SW_RESTORE);
        ShowWindow(sw, SW_SHOW);
    }
    bool want_fs = (cfg().fullscreen || console_mode_stats().active || console_mode_is_shell_boot()) && !getenv("SANCTUM_WINDOWED");
    if (want_fs) {
        // Force SDL3 to re-apply borderless fullscreen cleanly even if its cached flag stayed set while minimized/hidden
        SDL_SetWindowFullscreen(w, false);
        SDL_SetWindowFullscreen(w, true);
        if (sw) {
            int mx = 0, my = 0, mw = 1280, mh = 720;
            if (monitor_rect_for_hwnd(sw, mx, my, mw, mh)) {
                SetWindowPos(sw, HWND_TOPMOST, mx, my, mw, mh, SWP_SHOWWINDOW);
                SetWindowPos(sw, HWND_NOTOPMOST, mx, my, mw, mh, SWP_SHOWWINDOW);
            }
        }
    }
    bring_to_front(sw, unlock);
    SDL_RaiseWindow(w);
}

bool sanctum_parked_behind_game(SDL_Window *w) {
    if (!g_proc || g_starting || g_suspended || !w) return false;
    SDL_WindowFlags fl = SDL_GetWindowFlags(w);
    if ((fl & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN)) != 0) return true;
    HWND sw = hwnd_of(w);
    return sw && (IsIconic(sw) || !IsWindowVisible(sw));
}

void launch_wake_sanctum(SDL_Window *w) {
    perf_sanctum_foreground(true);
    if (!w) return;
    sound_set_paused(false);
    restore_sanctum_window(w, true);
}

void launch_wake_hwnd(void *hwnd, bool keep_topmost) {
    if (hwnd) bring_to_front((HWND)hwnd, true, keep_topmost);
}

void *launch_game_hwnd() {
    if (!g_proc || !g_pid) return nullptr;
    std::set<DWORD> pids = collect_process_tree(g_pid);
    Find f{&pids, nullptr, 0};
    if (!pids.empty()) EnumWindows(find_window, (LPARAM)&f);
    return (void *)f.found;
}

void *launch_game_proc() { return (void *)g_proc; }
unsigned long launch_game_pid() { return (unsigned long)g_pid; }
std::string launch_game_log_path() {
    if (!g_proc || g_port < 0 || g_port >= (int)ports().size()) return {};
    std::string rel = port_log_rel(ports()[g_port]);
    return rel.empty() ? std::string() : (g_in.dir + "\\" + rel);
}

void launch_overlay_pause(bool pause) {
    if (!g_proc || g_starting) return;
    if (pause) {
        if (g_suspended || g_overlay_paused) return;
        if (set_tree_frozen(true)) {
            g_overlay_paused = true;
            g_overlay_pause_at = SDL_GetTicks();
            if (g_port >= 0 && g_port < (int)ports().size())
                sanctum_log("launch: paused %s pid=%lu for Quick Overlay", ports()[g_port].id, (unsigned long)g_pid);
        }
    } else if (g_overlay_paused && !g_suspended) {
        input_wait_buttons_released(650);
        set_tree_frozen(false);
        g_overlay_paused = false;
        if (g_port >= 0 && g_port < (int)ports().size())
            sanctum_log("launch: unpaused %s pid=%lu after Quick Overlay", ports()[g_port].id, (unsigned long)g_pid);
    }
}

bool suspend_game(SDL_Window *w) {
    if (!g_proc || g_starting) return false;
    if (g_suspended) { launch_wake_sanctum(w); return true; }
    // Wait until controller/keyboard buttons are released before briefly unfreezing for DWM minimize
    input_wait_buttons_released(650);
    if (g_tree_frozen) set_tree_frozen(false);
    std::set<DWORD> pids = collect_process_tree(g_pid);
    if (!pids.empty()) EnumWindows(minimize_game_cb, (LPARAM)&pids);
    SDL_Delay(50);   // let DWM complete the minimize while the game window can still respond
    if (!set_tree_frozen(true)) return false;
    g_suspended = true;
    g_overlay_paused = false;
    g_suspend_at = SDL_GetTicks();
    perf_boost_game_stop();   // release 1 ms timer & High Performance power plan while suspended
    display_refresh_override_pop();
    if (g_port >= 0 && g_port < (int)ports().size()) {
        const Port &p = ports()[g_port];
        discord_rpc_set_activity(std::string("Suspended  ·  ") + p.title, "Quick Resume in Sanctum");
        sanctum_log("launch: suspended %s pid=%lu", p.id, (unsigned long)g_pid);
    }
    launch_wake_sanctum(w);
    return true;
}

bool resume_game(SDL_Window *w) {
    if (!g_proc) return false;
    // Wait until the user lifts off A / B / Guide / Enter before unfreezing & handing focus back to the game,
    // so the button that triggered Quick Resume / Resume never bleeds into the game.
    input_wait_buttons_released(650);
    if (g_tree_frozen) {
        bool was_suspended = g_suspended;
        set_tree_frozen(false);
        if (was_suspended) {
            Uint64 now = SDL_GetTicks();
            if (now > g_suspend_at) g_suspended_ms += now - g_suspend_at;
        }
        g_suspended = false;
        g_overlay_paused = false;
        if (g_port >= 0 && g_port < (int)ports().size()) {
            const Port &p = ports()[g_port];
            if (was_suspended)
                discord_rpc_set_activity(std::string("Playing ") + p.title, p.custom ? "via SteelTemple Sanctum" : (std::string("SteelTemple ") + p.name));
            sanctum_log("launch: resumed %s pid=%lu", p.id, (unsigned long)g_pid);
        }
        SDL_Delay(40);
    }
    perf_boost_game_start(g_proc, g_pid);
    if (g_port >= 0 && g_port < (int)ports().size()) {
        auto hzit = cfg().refresh_hz.find(ports()[g_port].id);
        if (hzit != cfg().refresh_hz.end() && hzit->second > 0)
            display_refresh_override_push((void *)hwnd_of(w), hzit->second);
    }
    std::set<DWORD> pids = collect_process_tree(g_pid);
    Find f{&pids, nullptr, 0};
    if (!pids.empty()) EnumWindows(find_window, (LPARAM)&f);
    handoff_to_game(f.found, pids, true);
    park_sanctum_window(w);
    perf_sanctum_foreground(false);
    sound_set_paused(true);
    return f.found != nullptr;
}

void launch_on_shutdown() {
    display_refresh_override_pop();
    if (g_proc && g_tree_frozen) {
        set_tree_frozen(false);
        g_suspended = false;
        g_overlay_paused = false;
    }
}
#else  // Linux / POSIX game process lifecycle

bool launch(SDL_Window *w, int port_i, const Install &in, bool own_launcher) {
    if (g_pid > 0) { sound_play(SFX_ERROR); toast("A game is already running"); return false; }
    if (demo_mode()) { sound_play(SFX_ERROR); toast("Demo mode: games don't start"); return false; }
    const Port &p = ports()[port_i];
    const Profile *pr = profile_of(p);
    bool play = !own_launcher && can_play(p, in);
    std::string exe = port_executable_path(p, in.dir, !play);
    if (exe.empty()) exe = port_executable_path(p, in.dir, false);
    if (exe.empty()) {
        sound_play(SFX_ERROR);
        toast(std::string("Could not find executable for ") + p.title, 4);
        return false;
    }
    std::string cwd = in.dir;
    std::vector<std::string> argv{exe};
    auto ends_ci = [](const std::string &s, const char *suf) {
        size_t sl = SDL_strlen(suf);
        return s.size() >= sl && SDL_strcasecmp(s.c_str() + s.size() - sl, suf) == 0;
    };
    if (ends_ci(exe, ".desktop")) {
        ShortcutInfo sc;
        if (!resolve_shortcut(exe, sc) || sc.target.empty()) {
            sound_play(SFX_ERROR);
            toast("Could not resolve shortcut target for " + std::string(p.title), 4);
            return false;
        }
        exe = sc.target;
        if (!sc.working_dir.empty() && exists(sc.working_dir)) cwd = sc.working_dir;
        argv = {exe};
        if (!sc.args.empty())
            for (auto &a : split_args(sc.args)) argv.push_back(std::move(a));
    }
    bool is_appimage = ends_ci(exe, ".appimage");
    if (is_appimage) chmod(exe.c_str(), 0755);
    if (play && pr && !is_appimage) {
        bool ms_organized = !strcmp(p.id, "mastersword") && exists(in.dir + "/data/image.bin");
        if (!ms_organized)
            for (const char *a : pr->args) argv.push_back(pnorm(expand(a, in)));
    }
    std::vector<std::string> steam_env_kv;
    if (play) {
        auto it = cfg().launch_args.find(p.id);
        if (it != cfg().launch_args.end() && !it->second.empty()) {
            auto toks = split_args(it->second);
            size_t cmd_pos = toks.size();
            for (size_t i = 0; i < toks.size(); ++i)
                if (SDL_strcasecmp(toks[i].c_str(), "%command%") == 0) { cmd_pos = i; break; }
            if (cmd_pos < toks.size()) {
                for (size_t i = 0; i < cmd_pos; ++i)
                    if (toks[i].find('=') != std::string::npos) steam_env_kv.push_back(toks[i]);
                for (size_t i = cmd_pos + 1; i < toks.size(); ++i) argv.push_back(toks[i]);
            } else {
                for (auto &extra : toks) argv.push_back(std::move(extra));
            }
        }
    }
    SDL_Environment *env = SDL_CreateEnvironment(true);
    if (play && pr) {
        for (const char *d : pr->make_dirs) SDL_CreateDirectory((in.dir + "/" + d).c_str());
        for (const char *e : pr->env) {
            bool force = e[0] == '!';
            std::string kv = expand(force ? e + 1 : e, in);
            size_t eq = kv.find('=');
            if (eq == std::string::npos || kv.substr(eq + 1) == "Other") continue;
            SDL_SetEnvironmentVariable(env, kv.substr(0, eq).c_str(), kv.substr(eq + 1).c_str(), force);
        }
        if (pr->profile_env && !cfg().profile.empty())
            SDL_SetEnvironmentVariable(env, pr->profile_env, cfg().profile.c_str(), false);
    } else if (play && !pr && !p.custom && p.launcher) {
        SDL_SetEnvironmentVariable(env, "NS2_SHOW_LAUNCHER", "0", true);
    }
    if (play) {
        auto it = cfg().launch_env.find(p.id);
        if (it != cfg().launch_env.end() && !it->second.empty()) apply_custom_env(env, it->second);
        for (const std::string &kv : steam_env_kv) apply_custom_env(env, kv);
    }
    std::vector<std::string> env_strs;
    if (char **vars = SDL_GetEnvironmentVariables(env)) {
        for (int i = 0; vars[i]; ++i) env_strs.push_back(vars[i]);
        SDL_free(vars);
    }
    SDL_DestroyEnvironment(env);

    pid_t pid = fork();
    if (pid < 0) {
        sound_play(SFX_ERROR);
        toast(std::string("Could not start ") + p.title, 4);
        return false;
    }
    if (pid == 0) {
        setsid();
        if (!cwd.empty()) (void)chdir(cwd.c_str());
        for (const auto &kv : env_strs) {
            size_t eq = kv.find('=');
            if (eq != std::string::npos && eq > 0)
                setenv(kv.substr(0, eq).c_str(), kv.substr(eq + 1).c_str(), 1);
        }
        std::vector<char *> cargv;
        for (auto &a : argv) cargv.push_back(a.data());
        cargv.push_back(nullptr);
        execvp(cargv[0], cargv.data());
        _exit(127);
    }
    g_pid = pid;
    g_port = port_i;
    g_in = in;
    g_started = SDL_GetTicks();
    g_suspended = false;
    g_overlay_paused = false;
    g_tree_frozen = false;
    g_overlay_pause_at = 0;
    g_suspend_at = 0;
    g_suspended_ms = 0;
    g_last.erase(port_i);
    hud_reset();
    g_starting = false;
    sound_play(SFX_LAUNCH);
    sound_set_paused(true);
    if (w) SDL_MinimizeWindow(w);
    discord_rpc_set_activity(std::string("Playing ") + p.title, p.custom ? "via SteelTemple Sanctum" : (std::string("SteelTemple ") + p.name));
    sanctum_log("launch: %s pid=%ld exe=%s", p.id, (long)g_pid, exe.c_str());
    return true;
}

bool launch_starting() { return g_pid > 0 && g_starting; }
std::string launch_starting_title() { return g_port >= 0 ? ports()[g_port].title : ""; }
bool game_running() { return g_pid > 0; }
bool game_suspended() { return g_pid > 0 && g_suspended; }
bool game_frozen() { return g_pid > 0 && g_tree_frozen; }
int running_port() { return g_pid > 0 ? g_port : -1; }
double running_seconds() {
    if (g_pid <= 0) return 0;
    Uint64 now = SDL_GetTicks();
    Uint64 paused = g_suspended_ms + (g_suspended && now > g_suspend_at ? (now - g_suspend_at) : 0);
    Uint64 active = now > g_started + paused ? (now - g_started - paused) : 0;
    return active / 1000.0;
}
void close_game(bool force) {
    if (g_pid <= 0) return;
    if (g_tree_frozen) { kill(-g_pid, SIGCONT); g_tree_frozen = false; g_suspended = false; g_overlay_paused = false; }
    kill(-g_pid, force ? SIGKILL : SIGTERM);
}
bool sanctum_parked_behind_game(SDL_Window *w) {
    if (g_pid <= 0 || g_suspended || !w) return false;
    return (SDL_GetWindowFlags(w) & (SDL_WINDOW_MINIMIZED | SDL_WINDOW_HIDDEN)) != 0;
}
void launch_wake_sanctum(SDL_Window *w) {
    sound_set_paused(false);
    if (w) { SDL_ShowWindow(w); SDL_RestoreWindow(w); SDL_RaiseWindow(w); }
}
void launch_wake_hwnd(void *, bool) {}
void *launch_game_hwnd() { return nullptr; }
void *launch_game_proc() { return nullptr; }
unsigned long launch_game_pid() { return g_pid > 0 ? (unsigned long)g_pid : 0; }
std::string launch_game_log_path() {
    if (g_pid <= 0 || g_port < 0 || g_port >= (int)ports().size()) return {};
    std::string rel = port_log_rel(ports()[g_port]);
    return rel.empty() ? std::string() : (g_in.dir + "/" + rel);
}
void launch_overlay_pause(bool pause) {
    if (g_pid <= 0) return;
    if (pause && !g_tree_frozen) { kill(-g_pid, SIGSTOP); g_tree_frozen = true; g_overlay_paused = true; }
    else if (!pause && g_overlay_paused && !g_suspended && g_tree_frozen) {
        kill(-g_pid, SIGCONT); g_tree_frozen = false; g_overlay_paused = false;
    }
}
bool suspend_game(SDL_Window *w) {
    if (g_pid <= 0) return false;
    if (!g_tree_frozen) { kill(-g_pid, SIGSTOP); g_tree_frozen = true; }
    g_suspended = true;
    g_overlay_paused = false;
    g_suspend_at = SDL_GetTicks();
    launch_wake_sanctum(w);
    return true;
}
bool resume_game(SDL_Window *w) {
    if (g_pid <= 0) return false;
    if (g_tree_frozen) {
        kill(-g_pid, SIGCONT);
        g_tree_frozen = false;
        if (g_suspended) {
            Uint64 now = SDL_GetTicks();
            if (now > g_suspend_at) g_suspended_ms += now - g_suspend_at;
        }
        g_suspended = false;
        g_overlay_paused = false;
    }
    sound_set_paused(true);
    if (w) SDL_MinimizeWindow(w);
    return true;
}
void launch_on_shutdown() {
    if (g_pid > 0 && g_tree_frozen) {
        kill(-g_pid, SIGCONT);
        g_tree_frozen = false;
        g_suspended = false;
        g_overlay_paused = false;
    }
}
#endif

// ---- play time (per profile: "p<idx>:<port_id>=<seconds>|<last_played>|<sessions>")
struct PlayStat {
    long long seconds = 0;
    long long last = 0;
    int sessions = 0;
};
static std::map<std::string, PlayStat> g_time;
static std::string playtime_path() { return config_dir() + "playtime.ini"; }

static std::string play_key(int port, int profile_idx = -1) {
    int pi = profile_idx < 0 ? cfg().active_profile : profile_idx;
    if (pi < 0) pi = 0;
    return "p" + std::to_string(pi) + ":" + std::string(ports()[port].id);
}

void playtime_load() {
    size_t n = 0;
    char *d = (char *)SDL_LoadFile(playtime_path().c_str(), &n);
    if (!d) return;
    std::string all(d, n);
    SDL_free(d);
    size_t at = 0;
    while (at < all.size()) {
        size_t end = all.find('\n', at);
        if (end == std::string::npos) end = all.size();
        std::string l = all.substr(at, end - at);
        at = end + 1;
        if (!l.empty() && l.back() == '\r') l.pop_back();
        if (l.empty() || l[0] == '#') continue;
        size_t eq = l.find('=');
        if (eq == std::string::npos) continue;
        std::string k = l.substr(0, eq), rest = l.substr(eq + 1);
        // Backwards compatibility: legacy "<port_id>=<secs>|<last>" maps to Profile 0 ("p0:<port_id>")
        if (k.find(':') == std::string::npos) k = "p0:" + k;
        size_t b1 = rest.find('|');
        if (b1 == std::string::npos) continue;
        size_t b2 = rest.find('|', b1 + 1);
        PlayStat st;
        st.seconds = atoll(rest.substr(0, b1).c_str());
        st.last = atoll((b2 == std::string::npos ? rest.substr(b1 + 1) : rest.substr(b1 + 1, b2 - b1 - 1)).c_str());
        st.sessions = b2 == std::string::npos ? (st.last > 0 ? 1 : 0) : atoi(rest.substr(b2 + 1).c_str());
        if (st.last > 0 && st.sessions <= 0) st.sessions = 1;
        // If both legacy and p0: exist, keep the richer record
        auto &dst = g_time[k];
        if (st.seconds >= dst.seconds) dst = st;
    }
}

static void playtime_add(int port, long long secs) {
    auto &t = g_time[play_key(port)];
    t.seconds += secs;
    t.last = (long long)time(nullptr);
    t.sessions += 1;
    std::string s = "# SteelTemple Sanctum: time played per profile and port (p<profile>:<id>=seconds|last|sessions)\n";
    for (auto &e : g_time)
        s += e.first + "=" + std::to_string(e.second.seconds) + "|" + std::to_string(e.second.last) + "|" +
             std::to_string(e.second.sessions) + "\n";
    std::string tmp = playtime_path() + ".tmp";
    if (SDL_SaveFile(tmp.c_str(), s.data(), s.size())) SDL_RenamePath(tmp.c_str(), playtime_path().c_str());
}

long long played_seconds(int port) {
    if (port < 0 || port >= (int)ports().size()) return 0;
    auto it = g_time.find(play_key(port));
    return it == g_time.end() ? 0 : it->second.seconds;
}
long long last_played(int port) {
    if (port < 0 || port >= (int)ports().size()) return 0;
    auto it = g_time.find(play_key(port));
    return it == g_time.end() ? 0 : it->second.last;
}
int played_sessions(int port) {
    if (port < 0 || port >= (int)ports().size()) return 0;
    auto it = g_time.find(play_key(port));
    return it == g_time.end() ? 0 : it->second.sessions;
}

std::string played_duration_short(int port) {
    long long s = played_seconds(port), when = last_played(port);
    if (!when && s <= 0) return "Not played yet";
    if (s < 60) return "< 1 min";
    if (s < 3600) return std::to_string(s / 60) + " min";
    return std::to_string(s / 3600) + " h " + std::to_string((s % 3600) / 60) + " min";
}

std::string last_played_short(int port) {
    long long when = last_played(port);
    if (!when) return "Never";
    long long days = ((long long)time(nullptr) - when) / 86400;
    if (days <= 0) return "Today";
    if (days == 1) return "Yesterday";
    return std::to_string(days) + " days ago";
}

std::string played_text(int port) {
    long long s = played_seconds(port), when = last_played(port);
    if (!when) return {};
    std::string t = "Played ";
    if (s < 60) t += "a moment";
    else if (s < 3600) t += std::to_string(s / 60) + " min";
    else t += std::to_string(s / 3600) + " h " + std::to_string((s % 3600) / 60) + " min";
    long long days = ((long long)time(nullptr) - when) / 86400;
    t += days <= 0 ? "  ·  last today" : days == 1 ? "  ·  last yesterday" : "  ·  last " + std::to_string(days) + " days ago";
    return t;
}

// ---- judging a run & last-session performance telemetry
static std::string tail(const std::string &path, size_t bytes) {
#ifdef _WIN32
    int wn = MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, nullptr, 0);
    if (wn <= 0) return {};
    std::wstring w(wn - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, path.c_str(), -1, w.data(), wn);
    HANDLE h = CreateFileW(w.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return {};
    LARGE_INTEGER sz{};
    std::string out;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0) {
        LONGLONG take = sz.QuadPart > (LONGLONG)bytes ? (LONGLONG)bytes : sz.QuadPart;
        LARGE_INTEGER off{};
        off.QuadPart = sz.QuadPart - take;
        if (SetFilePointerEx(h, off, nullptr, FILE_BEGIN)) {
            out.resize((size_t)take);
            DWORD got = 0;
            if (ReadFile(h, out.data(), (DWORD)take, &got, nullptr)) out.resize(got);
            else out.clear();
        }
    }
    CloseHandle(h);
    return out;
#else
    FILE *f = fopen(path.c_str(), "rb");
    if (!f) return {};
    fseeko(f, 0, SEEK_END);
    off_t sz = ftello(f);
    std::string out;
    if (sz > 0) {
        off_t take = sz > (off_t)bytes ? (off_t)bytes : sz;
        fseeko(f, sz - take, SEEK_SET);
        out.resize((size_t)take);
        size_t got = fread(out.data(), 1, (size_t)take, f);
        out.resize(got);
    }
    fclose(f);
    return out;
#endif
}

struct PerfCache {
    Uint64 size = 0;
    SDL_Time mtime = 0;
    PerfSummary sum;
};
static std::map<std::string, PerfCache> g_perf_cache;
static std::map<std::string, std::vector<PerfPoint>> g_perf_hist;
static std::string perf_history_path() { return config_dir() + "perf_history.ini"; }

void perf_history_load() {
    g_perf_hist.clear();
    size_t n = 0;
    char *d = (char *)SDL_LoadFile(perf_history_path().c_str(), &n);
    if (!d) return;
    std::string all(d, n);
    SDL_free(d);
    size_t at = 0;
    while (at < all.size()) {
        size_t end = all.find('\n', at);
        if (end == std::string::npos) end = all.size();
        std::string l = all.substr(at, end - at);
        at = end + 1;
        if (!l.empty() && l.back() == '\r') l.pop_back();
        size_t eq = l.find('=');
        if (eq == std::string::npos || l[0] == '#') continue;
        std::string id = l.substr(0, eq), rest = l.substr(eq + 1);
        auto &vec = g_perf_hist[id];
        size_t p = 0;
        while (p < rest.size()) {
            size_t cm = rest.find(',', p);
            if (cm == std::string::npos) cm = rest.size();
            std::string tok = rest.substr(p, cm - p);
            p = cm + 1;
            long long ts = 0;
            float avg = 0, lo = 0;
            if (sscanf(tok.c_str(), "%lld:%f:%f", &ts, &avg, &lo) >= 2 && avg > 0.5f && avg < 1000.0f) {
                vec.push_back({ts, avg, lo});
            }
        }
        if (vec.size() > 12) vec.erase(vec.begin(), vec.end() - 12);
    }
}

static void perf_history_record(const char *port_id, long long mtime_sec, float avg_fps, float low1_fps) {
    if (demo_mode() || !port_id || !port_id[0] || avg_fps <= 0.5f) return;
    auto &vec = g_perf_hist[port_id];
    if (!vec.empty() && vec.back().ts == mtime_sec) return;
    vec.push_back({mtime_sec, avg_fps, low1_fps});
    if (vec.size() > 12) vec.erase(vec.begin(), vec.end() - 12);
    std::string s = "# SteelTemple Sanctum: per-port session FPS history (ts:avg_fps:low1_fps)\n";
    for (const auto &e : g_perf_hist) {
        if (e.second.empty()) continue;
        s += e.first + "=";
        for (size_t i = 0; i < e.second.size(); ++i) {
            char buf[64];
            SDL_snprintf(buf, sizeof buf, "%s%lld:%.1f:%.1f", i ? "," : "", e.second[i].ts, e.second[i].avg_fps, e.second[i].low1_fps);
            s += buf;
        }
        s += "\n";
    }
    std::string tmp = perf_history_path() + ".tmp";
    if (SDL_SaveFile(tmp.c_str(), s.data(), s.size())) SDL_RenamePath(tmp.c_str(), perf_history_path().c_str());
}

std::vector<PerfPoint> port_perf_history(const char *port_id) {
    if (!port_id) return {};
    auto it = g_perf_hist.find(port_id);
    return it == g_perf_hist.end() ? std::vector<PerfPoint>{} : it->second;
}

PerfSummary port_last_perf(const Port &p, const Install &in) {
    std::string rel = port_log_rel(p);
    if (rel.empty()) return {};
    std::string path = in.dir + SANCTUM_SEP + rel;
    SDL_PathInfo pi{};
    if (!SDL_GetPathInfo(path.c_str(), &pi) || pi.type != SDL_PATHTYPE_FILE || pi.size == 0) return {};
    auto it = g_perf_cache.find(path);
    if (it != g_perf_cache.end() && it->second.size == pi.size && it->second.mtime == pi.modify_time)
        return it->second.sum;

    PerfSummary ps{};
    std::string t = tail(path, 24576);
    size_t at = 0;
    while (at < t.size()) {
        size_t end = t.find('\n', at);
        if (end == std::string::npos) end = t.size();
        std::string l = t.substr(at, end - at);
        at = end + 1;
        // Parse "[host] frametime: exit: 967 frames in 16.3 s, mean 59.4 fps, 1% low 52.6 fps, ..."
        if (size_t fp = l.find("frametime: exit:"); fp != std::string::npos) {
            const char *s = l.c_str() + fp;
            if (const char *m = strstr(s, "mean ")) {
                float avg = (float)atof(m + 5);
                if (avg > 0.5f && avg < 1000.0f) {
                    ps.avg_fps = avg;
                    ps.valid = true;
                    ps.low1_fps = 0.0f;
                    ps.frames = atoi(s + 16);
                    if (const char *lo = strstr(m, "1% low ")) ps.low1_fps = (float)atof(lo + 7);
                }
            }
        } else if (size_t vp = l.find("presents, "); vp != std::string::npos) {
            // MasterSword periodic/final summary: "vk: 3240 presents, 54.9 fps;"
            float avg = (float)atof(l.c_str() + vp + 10);
            if (avg > 0.5f && avg < 1000.0f) {
                ps.avg_fps = avg;
                ps.valid = true;
                ps.low1_fps = 0.0f;
            }
        }
        // Optional error counters on boot/summary lines
        if (size_t ve = l.find("validation errors "); ve != std::string::npos)
            ps.val_errs = atoi(l.c_str() + ve + 18);
        if (size_t se = l.find("shader failures "); se != std::string::npos)
            ps.shader_errs = atoi(l.c_str() + se + 16);
    }
    if (ps.valid) {
        char buf[80];
        if (ps.low1_fps > 0.1f)
            SDL_snprintf(buf, sizeof buf, "%.1f fps  ·  1%% low %.1f", ps.avg_fps, ps.low1_fps);
        else
            SDL_snprintf(buf, sizeof buf, "%.1f fps avg", ps.avg_fps);
        ps.text = buf;
        perf_history_record(p.id, (long long)(pi.modify_time / 1000000000LL), ps.avg_fps, ps.low1_fps);
    }
    g_perf_cache[path] = {pi.size, pi.modify_time, ps};
    return ps;
}

// ---- async headless shader pre-warm (<exe> --prepare-shaders, zero console window, live pipe progress)
static std::atomic<bool> g_warming{false};
static std::atomic<bool> g_warm_cancel{false};
static std::mutex g_warm_lock;
static WarmState g_warm_state;
#ifdef _WIN32
static HANDLE g_warm_job = nullptr;
#else
static pid_t g_warm_pid = 0;
#endif
static std::string g_warm_toast;
static bool g_warm_ok = false;

struct WarmJob {
    int port;
    std::string name, exe, dir;
};

static void warm_parse_line(const std::string &line, std::string &summary_out) {
    // Phase 1: "gfx_shader: prepare: 4200 of 18240 pairs, 310 translated, 5012 ms"
    if (size_t at = line.find("gfx_shader: prepare:"); at != std::string::npos) {
        long long d = 0, tot = 0;
        if (sscanf(line.c_str() + at + 20, " %lld of %lld pairs", &d, &tot) == 2 && tot > 0) {
            int pct = (int)std::min(100LL, std::max(0LL, d * 100 / tot));
            char buf[96];
            SDL_snprintf(buf, sizeof buf, "Translating shaders  %d%% (%lld / %lld)", pct, d, tot);
            std::lock_guard<std::mutex> l(g_warm_lock);
            g_warm_state.stage = 1;
            g_warm_state.done = d;
            g_warm_state.total = tot;
            g_warm_state.label = buf;
            return;
        }
    }
    // Transition from translation to driver pipeline build
    if (size_t at = line.find("gfx_shader: prepared "); at != std::string::npos) {
        long long u = atoll(line.c_str() + at + 21);
        std::lock_guard<std::mutex> l(g_warm_lock);
        g_warm_state.stage = 2;
        g_warm_state.done = 0;
        g_warm_state.total = u > 0 ? u : 0;
        g_warm_state.label = "Building driver pipelines...";
        return;
    }
    // Phase 2: "stage library prebuild preparation progress: 8000 of 24000 variants"
    if (size_t at = line.find("stage library prebuild preparation progress:"); at != std::string::npos) {
        long long d = 0, tot = 0;
        if (sscanf(line.c_str() + at + 44, " %lld of %lld variants", &d, &tot) == 2 && tot > 0) {
            int pct = (int)std::min(100LL, std::max(0LL, d * 100 / tot));
            char buf[96];
            SDL_snprintf(buf, sizeof buf, "Building pipelines  %d%% (%lld / %lld)", pct, d, tot);
            std::lock_guard<std::mutex> l(g_warm_lock);
            g_warm_state.stage = 2;
            g_warm_state.done = d;
            g_warm_state.total = tot;
            g_warm_state.label = buf;
            return;
        }
    }
    // Final summary: "prepare-shaders: 255 variants built into the driver cache on 24 threads in 101 ms"
    if (size_t at = line.find("prepare-shaders:"); at != std::string::npos) {
        std::string s = line.substr(at + 16);
        while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
        while (!s.empty() && (s.back() == '\r' || s.back() == ' ')) s.pop_back();
        if (!s.empty()) summary_out = s;
    }
}

static int warm_worker(void *vp) {
    auto *j = (WarmJob *)vp;
#ifdef _WIN32
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rpipe = nullptr, wpipe = nullptr, nul_in = nullptr;
    if (!CreatePipe(&rpipe, &wpipe, &sa, 0)) {
        std::lock_guard<std::mutex> l(g_warm_lock);
        g_warm_state = {};
        g_warm_ok = false;
        g_warm_toast = j->name + ": could not start shader pre-warm";
        g_warming.store(false);
        delete j;
        return 0;
    }
    SetHandleInformation(rpipe, HANDLE_FLAG_INHERIT, 0);
    nul_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);

    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nul_in ? nul_in : INVALID_HANDLE_VALUE;
    si.hStdOutput = wpipe;
    si.hStdError = wpipe;

    std::wstring cmd = quote_arg_w(utf8_w(j->exe)) + L" --prepare-shaders";
    std::wstring cwd = utf8_w(j->dir);
    PROCESS_INFORMATION pi{};
    // CREATE_NO_WINDOW ensures neither the game exe nor any child ns2_xlate processes open a console window
    BOOL ok = CreateProcessW(utf8_w(j->exe).c_str(), cmd.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW | CREATE_SUSPENDED, nullptr, cwd.c_str(), &si, &pi);
    CloseHandle(wpipe);
    if (nul_in) CloseHandle(nul_in);

    DWORD code = 1;
    std::string summary;
    if (ok) {
        // Bind process tree to a Job Object so cancellation or Sanctum exit cleanly terminates all translator workers
        HANDLE job = CreateJobObjectW(nullptr, nullptr);
        if (job) {
            JOBOBJECT_EXTENDED_LIMIT_INFORMATION jli{};
            jli.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
            SetInformationJobObject(job, JobObjectExtendedLimitInformation, &jli, sizeof jli);
            AssignProcessToJobObject(job, pi.hProcess);
            std::lock_guard<std::mutex> l(g_warm_lock);
            g_warm_job = job;
        }
        ResumeThread(pi.hThread);
        CloseHandle(pi.hThread);

        std::string pending;
        char buf[1024];
        DWORD got = 0;
        while (ReadFile(rpipe, buf, sizeof buf, &got, nullptr) && got > 0) {
            pending.append(buf, got);
            size_t nl;
            while ((nl = pending.find('\n')) != std::string::npos) {
                warm_parse_line(pending.substr(0, nl), summary);
                pending.erase(0, nl + 1);
            }
        }
        if (!pending.empty()) warm_parse_line(pending, summary);
        WaitForSingleObject(pi.hProcess, INFINITE);
        GetExitCodeProcess(pi.hProcess, &code);
        CloseHandle(pi.hProcess);

        HANDLE close_job = nullptr;
        {
            std::lock_guard<std::mutex> l(g_warm_lock);
            close_job = g_warm_job;
            g_warm_job = nullptr;
        }
        if (close_job) CloseHandle(close_job);
    }
    CloseHandle(rpipe);

    bool cancelled = g_warm_cancel.load();
    {
        std::lock_guard<std::mutex> l(g_warm_lock);
        g_warm_state = {};
        if (cancelled) {
            g_warm_ok = false;
            g_warm_toast = j->name + ": shader pre-warm cancelled";
        } else if (ok && code == 0) {
            g_warm_ok = true;
            g_warm_toast = summary.empty() ? (j->name + ": shaders pre-warmed cleanly")
                                           : (j->name + ": " + summary);
        } else {
            g_warm_ok = false;
            g_warm_toast = j->name + ": shader pre-warm failed (code " + std::to_string(code) + ")";
        }
    }
    g_warming.store(false);
    g_warm_cancel.store(false);
    delete j;
    return 0;
#else
    int fds[2];
    if (pipe(fds) != 0) {
        std::lock_guard<std::mutex> l(g_warm_lock);
        g_warm_state = {};
        g_warm_ok = false;
        g_warm_toast = j->name + ": could not start shader pre-warm";
        g_warming.store(false);
        delete j;
        return 0;
    }
    pid_t pid = fork();
    if (pid == 0) {
        setsid();
        close(fds[0]);
        dup2(fds[1], 1);
        dup2(fds[1], 2);
        close(fds[1]);
        (void)chdir(j->dir.c_str());
        char *argv[] = {j->exe.data(), const_cast<char *>("--prepare-shaders"), nullptr};
        execv(j->exe.c_str(), argv);
        _exit(127);
    }
    close(fds[1]);
    int code = 1;
    std::string summary;
    if (pid > 0) {
        { std::lock_guard<std::mutex> l(g_warm_lock); g_warm_pid = pid; }
        std::string pending;
        char buf[1024];
        ssize_t got = 0;
        while ((got = read(fds[0], buf, sizeof buf)) > 0) {
            pending.append(buf, (size_t)got);
            size_t nl;
            while ((nl = pending.find('\n')) != std::string::npos) {
                warm_parse_line(pending.substr(0, nl), summary);
                pending.erase(0, nl + 1);
            }
        }
        if (!pending.empty()) warm_parse_line(pending, summary);
        int st = 0;
        waitpid(pid, &st, 0);
        if (WIFEXITED(st)) code = WEXITSTATUS(st);
        { std::lock_guard<std::mutex> l(g_warm_lock); g_warm_pid = 0; }
    }
    close(fds[0]);
    bool cancelled = g_warm_cancel.load();
    {
        std::lock_guard<std::mutex> l(g_warm_lock);
        g_warm_state = {};
        if (cancelled) { g_warm_ok = false; g_warm_toast = j->name + ": shader pre-warm cancelled"; }
        else if (pid > 0 && code == 0) {
            g_warm_ok = true;
            g_warm_toast = summary.empty() ? (j->name + ": shaders pre-warmed cleanly") : (j->name + ": " + summary);
        } else {
            g_warm_ok = false;
            g_warm_toast = j->name + ": shader pre-warm failed (code " + std::to_string(code) + ")";
        }
    }
    g_warming.store(false);
    g_warm_cancel.store(false);
    delete j;
    return 0;
#endif
}

bool shaders_warming() { return g_warming.load(); }

WarmState shader_warm_state() {
    std::lock_guard<std::mutex> l(g_warm_lock);
    return g_warm_state;
}

void cancel_prepare_shaders() {
    if (!g_warming.load()) return;
    g_warm_cancel.store(true);
#ifdef _WIN32
    HANDLE job = nullptr;
    {
        std::lock_guard<std::mutex> l(g_warm_lock);
        job = g_warm_job;
        g_warm_job = nullptr;
        g_warm_state.label = "Cancelling...";
    }
    if (job) {
        TerminateJobObject(job, 1);
        CloseHandle(job);
    }
#else
    pid_t pid = 0;
    {
        std::lock_guard<std::mutex> l(g_warm_lock);
        pid = g_warm_pid;
        g_warm_state.label = "Cancelling...";
    }
    if (pid > 0) kill(-pid, SIGKILL);
#endif
}

bool launch_prepare_shaders(int port_i, const Install &in) {
    if (port_i < 0 || port_i >= (int)ports().size()) return false;
    if (game_running()) { sound_play(SFX_ERROR); toast("Close the game first"); return false; }
    if (g_warming.exchange(true)) { sound_play(SFX_ERROR); toast("Shader pre-warm is already running"); return false; }
    const Port &p = ports()[port_i];
    std::string exe = port_executable_path(p, in.dir, false);
    if (exe.empty() || !exists(exe)) { g_warming.store(false); sound_play(SFX_ERROR); toast("Game executable not found"); return false; }
    g_warm_cancel.store(false);
    {
        std::lock_guard<std::mutex> l(g_warm_lock);
        g_warm_state = {true, port_i, 1, 0, 0, "Preparing shaders..."};
    }
    auto *j = new WarmJob{port_i, p.name, exe, in.dir};
    SDL_Thread *t = SDL_CreateThread(warm_worker, "prewarm", j);
    if (!t) {
        delete j;
        { std::lock_guard<std::mutex> l(g_warm_lock); g_warm_state = {}; }
        g_warming.store(false);
        sound_play(SFX_ERROR);
        return false;
    }
    SDL_DetachThread(t);
    sound_play(SFX_OK);
    toast(std::string("Pre-warming shaders for ") + p.name + " in the background...", 3.5);
    return true;
}

// THWOMP's checker: one line, "clean" / "known <issue>" / "fixed <issue> <tag>" / "crash" / nothing
static bool port_checker(const Install &in, LastRun &r) {
#ifndef _WIN32
    (void)in; (void)r;
    return false;
#else
    std::string py = in.dir + "\\setup\\python\\python.exe", script = in.dir + "\\setup\\src\\tools\\prepare\\lastrun.py";
    if (!exists(py) || !exists(script)) return false;
    std::string ver = in.version.empty() ? "0" : in.version;
    SECURITY_ATTRIBUTES sa{sizeof sa, nullptr, TRUE};
    HANDLE rpipe = nullptr, wpipe = nullptr, nul_h = nullptr;
    if (!CreatePipe(&rpipe, &wpipe, &sa, 0)) return false;
    SetHandleInformation(rpipe, HANDLE_FLAG_INHERIT, 0);
    nul_h = CreateFileW(L"NUL", GENERIC_READ | GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE, &sa, OPEN_EXISTING, 0, nullptr);
    STARTUPINFOW si{};
    si.cb = sizeof si;
    si.dwFlags = STARTF_USESTDHANDLES | STARTF_USESHOWWINDOW;
    si.wShowWindow = SW_HIDE;
    si.hStdInput = nul_h ? nul_h : INVALID_HANDLE_VALUE;
    si.hStdOutput = wpipe;
    si.hStdError = nul_h ? nul_h : INVALID_HANDLE_VALUE;
    std::wstring cmd = quote_arg_w(utf8_w(py)) + L" -I " + quote_arg_w(utf8_w(script)) +
                       L" --game " + quote_arg_w(utf8_w(in.dir)) + L" --version " + quote_arg_w(utf8_w(ver));
    PROCESS_INFORMATION pi{};
    BOOL ok = CreateProcessW(utf8_w(py).c_str(), cmd.data(), nullptr, nullptr, TRUE,
                             CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(wpipe);
    if (nul_h) CloseHandle(nul_h);
    std::string line;
    if (ok) {
        char buf[512];
        DWORD got = 0;
        while (ReadFile(rpipe, buf, sizeof buf, &got, nullptr) && got > 0) line.append(buf, got);
        WaitForSingleObject(pi.hProcess, 5000);
        CloseHandle(pi.hThread);
        CloseHandle(pi.hProcess);
    }
    CloseHandle(rpipe);
    if (!ok) return false;
    line = line.substr(0, line.find_first_of("\r\n"));
    if (line.empty()) return false;
    if (line == "clean") r.verdict = RUN_CLEAN;
    else if (line == "crash") r.verdict = RUN_CRASH;
    else if (line.rfind("known ", 0) == 0) r.verdict = RUN_KNOWN, r.issue = line.substr(6);
    else if (line.rfind("fixed ", 0) == 0) {
        r.verdict = RUN_FIXED;
        std::string rest = line.substr(6);
        size_t sp = rest.find(' ');
        r.issue = rest.substr(0, sp);
        if (sp != std::string::npos) r.fixed_in = rest.substr(sp + 1);
    } else return false;
    return true;
#endif
}

// any port: the exit code, and the last error the log names
static void judge_generic(int code, LastRun &r) {
    std::string t = r.log.empty() ? std::string() : tail(r.log, 16384);
    std::string last_err;
    size_t at = 0;
    while (at < t.size()) {
        size_t end = t.find('\n', at);
        if (end == std::string::npos) end = t.size();
        std::string l = t.substr(at, end - at), low;
        at = end + 1;
        for (char c : l) low += (char)SDL_tolower((unsigned char)c);
        for (const char *w : {"fatal", "panic", "unhandled", "exception", "assert", "access violation", "device lost", "crash"})
            if (low.find(w) != std::string::npos) { last_err = l; break; }
    }
    while (!last_err.empty() && (last_err.back() == '\r' || last_err.back() == ' ')) last_err.pop_back();
    if (r.seconds < 6 && code != 0) r.verdict = RUN_NO_START;
    else if (code != 0 || !last_err.empty()) r.verdict = RUN_CRASH;
    else r.verdict = RUN_CLEAN;
    if (code != 0) r.detail = "Exit code " + std::to_string(code);
    if (!last_err.empty()) r.detail += (r.detail.empty() ? "" : "  ·  ") + last_err.substr(0, 160);
}

struct JudgeJob {
    int port, code;
    Install in;
    LastRun r;
};

static int judge_worker(void *p) {
    JudgeJob *j = (JudgeJob *)p;
    if (!port_checker(j->in, j->r)) judge_generic(j->code, j->r);
    else if (j->code != 0 && j->r.verdict == RUN_CLEAN) j->r.detail = "Exit code " + std::to_string(j->code);
    std::lock_guard<std::mutex> l(g_lock);
    g_judged.push_back({j->port, j->r});
    delete j;
    return 0;
}

void launch_poll(SDL_Window *w) {
    {
        std::string wt;
        bool wok = false;
        {
            std::lock_guard<std::mutex> l(g_warm_lock);
            if (!g_warm_toast.empty()) { wt = std::move(g_warm_toast); g_warm_toast.clear(); wok = g_warm_ok; }
        }
        if (!wt.empty()) {
            sound_play(wok ? SFX_TOGGLE_ON : SFX_ERROR);
            toast(wt, 4);
        }
    }
    {
        std::lock_guard<std::mutex> l(g_lock);
        for (auto &j : g_judged) {
            g_last[j.first] = j.second;
            const char *name = ports()[j.first].name;
            switch (j.second.verdict) {
            case RUN_CRASH: toast(std::string(name) + " stopped with an error: see its page", 4); break;
            case RUN_NO_START: toast(std::string(name) + " could not start: see its page", 4); break;
            case RUN_KNOWN: case RUN_FIXED: toast(std::string(name) + " hit a known problem: see its page", 4); break;
            default: break;
            }
        }
        g_judged.clear();
    }
#ifdef _WIN32
    if (!g_proc) {
        // Post-exit focus guard: DWM/Explorer/RE Engine can briefly steal foreground or leave Sanctum hidden/iconic
        // ~150-800ms after a DX12/elevated game exits. Re-assert for up to 2.5s until Sanctum visibly holds foreground.
        if (g_reclaim_until) {
            Uint64 now = SDL_GetTicks();
            HWND sw = hwnd_of(w);
            bool ok_now = sw && IsWindowVisible(sw) && !IsIconic(sw) && GetForegroundWindow() == sw;
            if (now >= g_reclaim_until || (ok_now && now > g_reclaim_until - 1700)) {
                g_reclaim_until = 0;
            } else if (now >= g_reclaim_next) {
                g_reclaim_next = now + 200;
                if (!ok_now) restore_sanctum_window(w, true);
            }
        }
        return;
    }
    DWORD wait_r = WaitForSingleObject(g_proc, 0);
    if (wait_r != WAIT_OBJECT_0) {
        if (g_starting) {
            // the game's window is up (including child processes of PyInstaller launchers / game bootstrappers):
            // hand foreground asynchronously and minimize Sanctum right away.
            std::set<DWORD> pids = collect_process_tree(g_pid);
            Find f{&pids, nullptr, 0};
            if (!pids.empty()) EnumWindows(find_window, (LPARAM)&f);
            if (f.found || SDL_GetTicks() - g_started > 120000) {
                sanctum_log("launch: handoff pid=%lu (win pid=%lu) hwnd=%p after %.2fs",
                            (unsigned long)g_pid, (unsigned long)f.found_pid, (void *)f.found, running_seconds());
                g_starting = false;
                input_wait_buttons_released(300);
                handoff_to_game(f.found, pids, false);
                park_sanctum_window(w);
                perf_sanctum_foreground(false);
                sound_set_paused(true);
            }
        } else if (g_overlay_paused && !g_suspended && !overlay_is_open() && SDL_GetTicks() - g_overlay_pause_at > 600) {
            // If the player Alt-Tabbed or clicked straight back into the game window while soft-paused, auto-resume cleanly
            if (HWND fg = GetForegroundWindow()) {
                DWORD fg_pid = 0;
                GetWindowThreadProcessId(fg, &fg_pid);
                if (fg_pid && collect_process_tree(g_pid).count(fg_pid)) {
                    launch_overlay_pause(false);
                    perf_sanctum_foreground(false);
                    sound_set_paused(true);
                }
            }
        }
        return;
    }
    DWORD exit_dw = 0;
    GetExitCodeProcess(g_proc, &exit_dw);
    int code = (int)exit_dw;
    // If a bootstrapper/stub exe (e.g. Unreal BootstrapPackagedGame / launcher) exited cleanly within 30s after
    // spawning the real game child process, adopt the child handle instead of returning to Sanctum prematurely.
    if (code == 0 && running_seconds() < 30.0 && g_pid) {
        if (DWORD child_pid = find_live_child_game(g_pid)) {
            HANDLE ch = OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, child_pid);
            if (ch) {
                sanctum_log("launch: bootstrapper pid=%lu exited -> adopting child game pid=%lu",
                            (unsigned long)g_pid, (unsigned long)child_pid);
                CloseHandle(g_proc);
                g_proc = ch;
                g_pid = child_pid;
                console_mode_on_game_start((unsigned long)g_pid);
                return;
            }
        }
    }
    sanctum_log("launch: exited pid=%lu code=%d after %.2fs", (unsigned long)g_pid, code, running_seconds());
    int secs = (int)running_seconds();
    CloseHandle(g_proc);
    g_proc = nullptr;
    g_pid = 0;
#else
    if (g_pid <= 0) return;
    int st = 0;
    pid_t wr = waitpid(g_pid, &st, WNOHANG);
    if (wr == 0) return;
    int code = WIFEXITED(st) ? WEXITSTATUS(st) : (WIFSIGNALED(st) ? (128 + WTERMSIG(st)) : 1);
    sanctum_log("launch: exited pid=%ld code=%d after %.2fs", (long)g_pid, code, running_seconds());
    int secs = (int)running_seconds();
    g_pid = 0;
#endif
    g_suspended = false;
    g_overlay_paused = false;
    g_tree_frozen = false;
    hud_reset();
    perf_boost_game_stop();
    console_mode_on_game_exit();
    display_refresh_override_pop();
    bool was_starting = g_starting;
    g_starting = false;
    if (secs >= 10) playtime_add(g_port, secs);
    if (secs >= 5) sync_push_async(g_port, g_in);
    else sync_invalidate(g_port >= 0 && g_port < (int)ports().size() ? ports()[g_port].id : nullptr);
    // back in front: visibly restored, borderless fullscreen re-applied, and given foreground
    sound_set_paused(false);
    discord_rpc_set_activity("Browsing library", "SteelTemple Sanctum");
#ifdef _WIN32
    restore_sanctum_window(w, !was_starting);
    g_reclaim_until = SDL_GetTicks() + 2500;
    g_reclaim_next = SDL_GetTicks() + 200;
#else
    (void)was_starting;
    launch_wake_sanctum(w);
#endif
    // back on the game's page, its last run being judged
    overlay_on_game_exit();
    game_show_overview(g_port);
    std::string lrel = port_log_rel(ports()[g_port]);
    auto *j = new JudgeJob{g_port, code, g_in, {}};
    j->r.seconds = secs;
    if (!lrel.empty()) j->r.log = g_in.dir + SANCTUM_SEP + lrel;
    if (!exists(j->r.log)) j->r.log.clear();
    SDL_Thread *t = SDL_CreateThread(judge_worker, "lastrun", j);
    if (t) SDL_DetachThread(t);
    else delete j;
    g_port = -1;
}

bool last_run(int port, LastRun &out) {
    auto it = g_last.find(port);
    if (it == g_last.end()) return false;
    out = it->second;
    return true;
}
void last_run_clear(int port) { g_last.erase(port); }

}  // namespace sanctum
