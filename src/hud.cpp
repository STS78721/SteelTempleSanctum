#include "hud.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <set>
#include <vector>

#include "app.h"
#include "draw.h"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#define PSAPI_VERSION 2
#include <windows.h>
#include <evntcons.h>
#include <evntrace.h>
#include <psapi.h>
#include <tlhelp32.h>
#endif

namespace sanctum {

static HudMetrics g_hud{};
static double g_last_sample = -10.0;

#ifdef _WIN32
static ULONGLONG g_prev_idle = 0, g_prev_kern = 0, g_prev_user = 0;
static bool g_cpu_seeded = false;

// ---- Real-time Zero-Inject ETW Present-Event FPS Counter (works on DX12, DX11, DX9, Vulkan, OpenGL & elevated games)
static const GUID kGuidDxgi    = {0xCA11C036, 0x0102, 0x4A2D, {0xA6, 0xAD, 0xF0, 0x3C, 0xFE, 0xD5, 0xD3, 0xC9}};
static const GUID kGuidD3d9    = {0x783ACA0A, 0x790E, 0x4D7F, {0x84, 0x51, 0xAA, 0x85, 0x05, 0x11, 0xC6, 0xB9}};
static const GUID kGuidDxgKrnl = {0x802EC45A, 0x1E99, 0x4B83, {0x99, 0x20, 0x87, 0xC9, 0x82, 0x77, 0xBA, 0x9D}};
static const wchar_t *kEtwSessionName = L"SanctumFpsTrace";

static std::mutex g_etw_lock;
static std::set<DWORD> g_etw_pids;
static std::deque<LONGLONG> g_etw_stamps;   // QPC timestamps of Presents for tracked PIDs
static LONGLONG g_etw_qpc_freq = 0;
static std::atomic<bool> g_etw_running{false};
static std::atomic<bool> g_etw_active{false};
static std::atomic<bool> g_etw_failed{false};
static DWORD g_etw_root_pid = 0;
static double g_etw_pid_refresh = -10.0;
static TRACEHANDLE g_etw_sess = 0;
static TRACEHANDLE g_etw_cons = INVALID_PROCESSTRACE_HANDLE;
static HANDLE g_etw_thread = nullptr;

static std::set<DWORD> collect_pid_tree(DWORD root_pid) {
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

static void WINAPI etw_event_cb(PEVENT_RECORD rec) {
    if (!rec || !g_etw_running.load()) return;
    const GUID &prov = rec->EventHeader.ProviderId;
    USHORT id = rec->EventHeader.EventDescriptor.Id;
    bool is_present = false;
    if (IsEqualGUID(prov, kGuidDxgi)) {
        // 42 = Present_Start, 55 = PresentMultiplaneOverlay_Start
        is_present = (id == 42 || id == 55);
    } else if (IsEqualGUID(prov, kGuidD3d9)) {
        // 1 = Present_Start
        is_present = (id == 1);
    } else if (IsEqualGUID(prov, kGuidDxgKrnl)) {
        // 184 = Present_Info (Vulkan/OpenGL/DXGK present path)
        is_present = (id == 184);
    }
    if (!is_present) return;

    DWORD pid = rec->EventHeader.ProcessId;
    LONGLONG ts = rec->EventHeader.TimeStamp.QuadPart;
    std::lock_guard<std::mutex> l(g_etw_lock);
    if (!g_etw_pids.count(pid)) return;
    // Deduplicate when both DXGI and DxgKrnl fire for the exact same Present (< 0.8 ms apart)
    if (!g_etw_stamps.empty() && g_etw_qpc_freq > 0) {
        LONGLONG min_gap = g_etw_qpc_freq / 1250;
        if (ts >= g_etw_stamps.back() && (ts - g_etw_stamps.back()) < min_gap) return;
    }
    g_etw_stamps.push_back(ts);
    if (g_etw_qpc_freq > 0) {
        LONGLONG cutoff = ts - g_etw_qpc_freq * 2;
        while (g_etw_stamps.size() > 600 || (!g_etw_stamps.empty() && g_etw_stamps.front() < cutoff))
            g_etw_stamps.pop_front();
    }
}

static DWORD WINAPI etw_thread_fn(LPVOID) {
    if (g_etw_qpc_freq == 0) {
        LARGE_INTEGER f{};
        QueryPerformanceFrequency(&f);
        g_etw_qpc_freq = f.QuadPart > 0 ? f.QuadPart : 10000000LL;
    }
    const size_t name_bytes = (wcslen(kEtwSessionName) + 1) * sizeof(wchar_t);
    const size_t prop_sz = sizeof(EVENT_TRACE_PROPERTIES) + name_bytes + 64;
    std::vector<unsigned char> buf(prop_sz, 0);
    auto init_props = [&]() -> EVENT_TRACE_PROPERTIES * {
        memset(buf.data(), 0, buf.size());
        auto *p = (EVENT_TRACE_PROPERTIES *)buf.data();
        p->Wnode.BufferSize = (ULONG)buf.size();
        p->Wnode.Flags = WNODE_FLAG_TRACED_GUID;
        p->Wnode.ClientContext = 1;   // QPC timestamps
        p->LogFileMode = EVENT_TRACE_REAL_TIME_MODE;
        p->BufferSize = 64;
        p->MinimumBuffers = 4;
        p->MaximumBuffers = 16;
        p->FlushTimer = 1;
        p->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        memcpy(buf.data() + p->LoggerNameOffset, kEtwSessionName, name_bytes);
        return p;
    };

    // Stop any stale session from an earlier crashed run
    ControlTraceW(0, kEtwSessionName, init_props(), EVENT_TRACE_CONTROL_STOP);

    TRACEHANDLE sh = 0;
    ULONG st = StartTraceW(&sh, kEtwSessionName, init_props());
    if (st != ERROR_SUCCESS) {
        sanctum_log("hud: ETW StartTraceW unavailable (err=%lu), using fallback FPS", (unsigned long)st);
        g_etw_failed = true;
        g_etw_running = false;
        return 0;
    }
    g_etw_sess = sh;
    EnableTraceEx2(sh, &kGuidDxgi, EVENT_CONTROL_CODE_ENABLE_PROVIDER, TRACE_LEVEL_VERBOSE, 0xFFFFFFFFFFFFFFFFULL, 0, 0, nullptr);
    EnableTraceEx2(sh, &kGuidD3d9, EVENT_CONTROL_CODE_ENABLE_PROVIDER, TRACE_LEVEL_VERBOSE, 0xFFFFFFFFFFFFFFFFULL, 0, 0, nullptr);
    EnableTraceEx2(sh, &kGuidDxgKrnl, EVENT_CONTROL_CODE_ENABLE_PROVIDER, TRACE_LEVEL_VERBOSE, 0x41ULL, 0, 0, nullptr);

    EVENT_TRACE_LOGFILEW lf{};
    lf.LoggerName = (LPWSTR)kEtwSessionName;
    lf.ProcessTraceMode = PROCESS_TRACE_MODE_REAL_TIME | PROCESS_TRACE_MODE_EVENT_RECORD;
    lf.EventRecordCallback = etw_event_cb;
    TRACEHANDLE ch = OpenTraceW(&lf);
    if (ch == INVALID_PROCESSTRACE_HANDLE) {
        ControlTraceW(sh, kEtwSessionName, init_props(), EVENT_TRACE_CONTROL_STOP);
        g_etw_sess = 0;
        g_etw_failed = true;
        g_etw_running = false;
        return 0;
    }
    g_etw_cons = ch;
    g_etw_active = true;
    sanctum_log("hud: ETW Present FPS session active (DXGI + D3D9 + DxgKrnl)");
    ProcessTrace(&ch, 1, nullptr, nullptr);
    CloseTrace(ch);
    g_etw_cons = INVALID_PROCESSTRACE_HANDLE;
    ControlTraceW(sh, kEtwSessionName, init_props(), EVENT_TRACE_CONTROL_STOP);
    g_etw_sess = 0;
    g_etw_active = false;
    g_etw_running = false;
    return 0;
}

static void etw_stop() {
    g_etw_running = false;
    if (g_etw_cons != INVALID_PROCESSTRACE_HANDLE) {
        CloseTrace(g_etw_cons);
        g_etw_cons = INVALID_PROCESSTRACE_HANDLE;
    }
    if (g_etw_sess) {
        const size_t name_bytes = (wcslen(kEtwSessionName) + 1) * sizeof(wchar_t);
        std::vector<unsigned char> buf(sizeof(EVENT_TRACE_PROPERTIES) + name_bytes + 64, 0);
        auto *p = (EVENT_TRACE_PROPERTIES *)buf.data();
        p->Wnode.BufferSize = (ULONG)buf.size();
        p->LoggerNameOffset = sizeof(EVENT_TRACE_PROPERTIES);
        memcpy(buf.data() + p->LoggerNameOffset, kEtwSessionName, name_bytes);
        ControlTraceW(g_etw_sess, kEtwSessionName, p, EVENT_TRACE_CONTROL_STOP);
        g_etw_sess = 0;
    }
    if (g_etw_thread) {
        WaitForSingleObject(g_etw_thread, 1500);
        CloseHandle(g_etw_thread);
        g_etw_thread = nullptr;
    }
    std::lock_guard<std::mutex> l(g_etw_lock);
    g_etw_pids.clear();
    g_etw_stamps.clear();
    g_etw_root_pid = 0;
}

static void etw_ensure_started(DWORD root_pid, double now) {
    if (!root_pid || g_etw_failed.load()) return;
    if (root_pid != g_etw_root_pid || now - g_etw_pid_refresh >= 1.5) {
        g_etw_root_pid = root_pid;
        g_etw_pid_refresh = now;
        std::set<DWORD> tree = collect_pid_tree(root_pid);
        std::lock_guard<std::mutex> l(g_etw_lock);
        g_etw_pids = std::move(tree);
    }
    if (!g_etw_running.exchange(true)) {
        if (g_etw_thread) { CloseHandle(g_etw_thread); g_etw_thread = nullptr; }
        g_etw_thread = CreateThread(nullptr, 0, etw_thread_fn, nullptr, 0, nullptr);
        if (!g_etw_thread) g_etw_running = false;
    }
}

static bool sample_etw_fps(float &fps_out) {
    if (!g_etw_active.load() || g_etw_qpc_freq <= 0) return false;
    LARGE_INTEGER now_qpc{};
    QueryPerformanceCounter(&now_qpc);
    // Use 1.5s window to tolerate ETW's 1-second real-time buffer flush cadence smoothly
    LONGLONG win_start = now_qpc.QuadPart - (g_etw_qpc_freq * 3) / 2;
    std::lock_guard<std::mutex> l(g_etw_lock);
    int cnt = 0;
    LONGLONG first = 0, last = 0;
    for (LONGLONG ts : g_etw_stamps) {
        if (ts >= win_start) {
            if (cnt == 0) first = ts;
            last = ts;
            ++cnt;
        }
    }
    if (cnt < 2) return false;
    double span = (double)(last - first) / (double)g_etw_qpc_freq;
    if (span >= 0.15) {
        float f = (float)((double)(cnt - 1) / span);
        if (f >= 1.0f && f <= 1000.0f) {
            fps_out = f;
            return true;
        }
    }
    return false;
}

// Fallback WorkingSet RAM reader via NtQuerySystemInformation (works even on elevated/RUNASADMIN game PIDs!)
static float query_pid_tree_ram_gb(DWORD root_pid) {
    if (!root_pid) return 0.0f;
    using NtQsiFn = LONG (WINAPI *)(ULONG, PVOID, ULONG, PULONG);
    static NtQsiFn fn = (NtQsiFn)(void *)GetProcAddress(GetModuleHandleW(L"ntdll.dll"), "NtQuerySystemInformation");
    if (!fn) return 0.0f;
    std::set<DWORD> pids = collect_pid_tree(root_pid);
    ULONG sz = 256 * 1024;
    std::vector<unsigned char> buf(sz);
    LONG st = 0;
    for (int tries = 0; tries < 5; ++tries) {
        ULONG ret = 0;
        st = fn(5 /* SystemProcessInformation */, buf.data(), sz, &ret);
        if (st == (LONG)0xC0000004L /* STATUS_INFO_LENGTH_MISMATCH */) {
            sz = std::max(sz * 2, ret + 65536);
            buf.resize(sz);
            continue;
        }
        break;
    }
    if (st != 0) return 0.0f;
    // x64 SYSTEM_PROCESS_INFORMATION offsets: NextEntryOffset=0 (ULONG), UniqueProcessId=80 (HANDLE/uintptr), WorkingSetSize=152 (SIZE_T)
    SIZE_T total_ws = 0;
    size_t off = 0;
    while (off + 160 <= buf.size()) {
        ULONG next = *(const ULONG *)(buf.data() + off);
        uintptr_t pid = *(const uintptr_t *)(buf.data() + off + 80);
        SIZE_T ws = *(const SIZE_T *)(buf.data() + off + 152);
        if (pids.count((DWORD)pid)) total_ws += ws;
        if (next == 0) break;
        off += next;
    }
    return (float)((double)total_ws / (1024.0 * 1024.0 * 1024.0));
}

// DWM timing struct (subset matching DWM_TIMING_INFO from dwmapi.h without linking dwmapi)
#pragma pack(push, 1)
struct DwmTimingMin {
    UINT32 cbSize;
    UINT32 rateRefreshNum, rateRefreshDen;
    UINT64 qpcRefreshPeriod;
    UINT32 rateComposeNum, rateComposeDen;
    UINT64 qpcVBlank;
    UINT64 cRefresh;
    UINT32 cDXRefresh;
    UINT64 qpcCompose;
    UINT64 cFrame;
    UINT32 cDXPresent;
    UINT64 cRefreshFrame;
    UINT64 cFrameSubmitted;
    UINT32 cDXPresentSubmitted;
    UINT64 cFrameConfirmed;
    UINT32 cDXPresentConfirmed;
    UINT64 cRefreshConfirmed;
    UINT32 cDXRefreshConfirmed;
    UINT64 cFramesLate;
    UINT32 cFramesOutstanding;
    UINT64 cFrameDisplayed;
    UINT64 qpcFrameDisplayed;
    UINT64 cRefreshFrameDisplayed;
    UINT64 cFrameComplete;
    UINT64 qpcFrameComplete;
    UINT64 cFramePending;
    UINT64 qpcFramePending;
    UINT64 cFramesDisplayed;
    UINT64 cFramesComplete;
    UINT64 cFramesPending;
    UINT64 cFramesAvailable;
    UINT64 cFramesDropped;
    UINT64 cFramesMissed;
    UINT64 cRefreshNextDisplayed;
    UINT64 cRefreshNextPresented;
    UINT64 cRefreshesDisplayed;
    UINT64 cRefreshesPresented;
    UINT64 cRefreshStarted;
    UINT64 cPixelsReceived;
    UINT64 cPixelsDrawn;
    UINT64 cBuffersEmpty;
};
#pragma pack(pop)

static UINT64 g_prev_dwm_frames = 0;
static double g_prev_dwm_t = 0.0;

// Dynamic PDH loader for zero-admin GPU 3D engine utilization (works across NVIDIA, AMD, and Intel on Win10/11)
struct PdhState {
    bool tried = false;
    bool ok = false;
    HMODULE mod = nullptr;
    HANDLE query = nullptr;
    HANDLE counter = nullptr;
    using OpenFn = LONG (WINAPI *)(LPCWSTR, DWORD_PTR, HANDLE *);
    using AddFn = LONG (WINAPI *)(HANDLE, LPCWSTR, DWORD_PTR, HANDLE *);
    using CollectFn = LONG (WINAPI *)(HANDLE);
    using GetArrFn = LONG (WINAPI *)(HANDLE, DWORD, LPDWORD, LPDWORD, void *);
    using CloseFn = LONG (WINAPI *)(HANDLE);
    OpenFn open_fn = nullptr;
    AddFn add_fn = nullptr;
    CollectFn collect_fn = nullptr;
    GetArrFn get_arr_fn = nullptr;
    CloseFn close_fn = nullptr;
};
static PdhState g_pdh{};

struct PdhFmtCounterVal {
    DWORD status;
    union {
        LONG lval;
        double dval;
        LONGLONG llval;
    };
};

struct PdhFmtCounterItemW {
    LPWSTR name;
    PdhFmtCounterVal value;
};

static int sample_gpu_pdh() {
    if (!g_pdh.tried) {
        g_pdh.tried = true;
        g_pdh.mod = LoadLibraryW(L"pdh.dll");
        if (g_pdh.mod) {
            g_pdh.open_fn = (PdhState::OpenFn)(void *)GetProcAddress(g_pdh.mod, "PdhOpenQueryW");
            g_pdh.add_fn = (PdhState::AddFn)(void *)GetProcAddress(g_pdh.mod, "PdhAddEnglishCounterW");
            g_pdh.collect_fn = (PdhState::CollectFn)(void *)GetProcAddress(g_pdh.mod, "PdhCollectQueryData");
            g_pdh.get_arr_fn = (PdhState::GetArrFn)(void *)GetProcAddress(g_pdh.mod, "PdhGetFormattedCounterArrayW");
            g_pdh.close_fn = (PdhState::CloseFn)(void *)GetProcAddress(g_pdh.mod, "PdhCloseQuery");
            if (g_pdh.open_fn && g_pdh.add_fn && g_pdh.collect_fn && g_pdh.get_arr_fn &&
                g_pdh.open_fn(nullptr, 0, &g_pdh.query) == 0 &&
                g_pdh.add_fn(g_pdh.query, L"\\GPU Engine(*engtype_3D)\\Utilization Percentage", 0, &g_pdh.counter) == 0) {
                g_pdh.collect_fn(g_pdh.query);
                g_pdh.ok = true;
            }
        }
    }
    if (!g_pdh.ok) return -1;
    if (g_pdh.collect_fn(g_pdh.query) != 0) return -1;
    DWORD buf_sz = 0, cnt = 0;
    g_pdh.get_arr_fn(g_pdh.counter, 0x00000200u, &buf_sz, &cnt, nullptr);
    if (buf_sz == 0 || cnt == 0) return -1;
    std::vector<unsigned char> buf(buf_sz);
    if (g_pdh.get_arr_fn(g_pdh.counter, 0x00000200u, &buf_sz, &cnt, buf.data()) != 0) return -1;
    const auto *items = (const PdhFmtCounterItemW *)buf.data();
    double sum = 0.0;
    int valid = 0;
    for (DWORD i = 0; i < cnt; ++i) {
        if (items[i].value.status == 0 && items[i].value.dval >= 0.0 && items[i].value.dval <= 100.0) {
            sum += items[i].value.dval;
            ++valid;
        }
    }
    if (valid == 0) return -1;
    return SDL_clamp((int)(sum + 0.5), 0, 100);
}

static bool parse_fps_from_text(const std::string &s, float &fps_out) {
    std::string low = s;
    for (char &c : low) c = (char)SDL_tolower((unsigned char)c);
    size_t at = low.rfind(" fps");
    while (at != std::string::npos) {
        size_t p = at;
        while (p > 0 && low[p - 1] == ' ') --p;
        size_t end = p;
        while (p > 0 && (SDL_isdigit((unsigned char)low[p - 1]) || low[p - 1] == '.')) --p;
        if (end > p) {
            float v = (float)atof(low.substr(p, end - p).c_str());
            if (v >= 1.0f && v <= 500.0f) {
                fps_out = v;
                return true;
            }
        }
        at = (p > 0) ? low.rfind(" fps", p - 1) : std::string::npos;
    }
    return false;
}

static bool sample_log_fps(const std::string &log_path, float &fps_out) {
    if (log_path.empty()) return false;
    SDL_PathInfo pi{};
    if (!SDL_GetPathInfo(log_path.c_str(), &pi) || pi.type != SDL_PATHTYPE_FILE || pi.size == 0) return false;
    SDL_Time cur_ns = 0;
    if (SDL_GetCurrentTime(&cur_ns) && cur_ns > pi.modify_time && (cur_ns - pi.modify_time) > 12000000000LL)
        return false;

    int wn = MultiByteToWideChar(CP_UTF8, 0, log_path.c_str(), -1, nullptr, 0);
    if (wn <= 0) return false;
    std::wstring w(wn - 1, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, log_path.c_str(), -1, w.data(), wn);
    HANDLE h = CreateFileW(w.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                           nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) return false;
    LARGE_INTEGER sz{};
    std::string chunk;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart > 0) {
        LONGLONG take = sz.QuadPart > 4096 ? 4096 : sz.QuadPart;
        LARGE_INTEGER off{};
        off.QuadPart = sz.QuadPart - take;
        if (SetFilePointerEx(h, off, nullptr, FILE_BEGIN)) {
            chunk.resize((size_t)take);
            DWORD got = 0;
            if (ReadFile(h, chunk.data(), (DWORD)take, &got, nullptr)) chunk.resize(got);
            else chunk.clear();
        }
    }
    CloseHandle(h);
    return !chunk.empty() && parse_fps_from_text(chunk, fps_out);
}
#endif

void hud_reset() {
    g_hud = {};
    g_last_sample = -10.0;
#ifdef _WIN32
    etw_stop();
    g_cpu_seeded = false;
    g_prev_dwm_frames = 0;
    g_prev_dwm_t = 0.0;
#endif
}

void hud_sample(void *game_proc, unsigned long game_pid, void *game_hwnd, const std::string &log_path,
                double now, bool detailed) {
    if (now - g_last_sample < 0.5) return;
    g_last_sample = now;

#ifdef _WIN32
    if (game_pid) etw_ensure_started((DWORD)game_pid, now);

    if (detailed) {
        // 1. Overall CPU %
        FILETIME ft_i{}, ft_k{}, ft_u{};
        if (GetSystemTimes(&ft_i, &ft_k, &ft_u)) {
            auto u64 = [](const FILETIME &f) { return ((ULONGLONG)f.dwHighDateTime << 32) | f.dwLowDateTime; };
            ULONGLONG ci = u64(ft_i), ck = u64(ft_k), cu = u64(ft_u);
            if (g_cpu_seeded) {
                ULONGLONG di = ci - g_prev_idle;
                ULONGLONG dt = (ck - g_prev_kern) + (cu - g_prev_user);
                if (dt > 0) {
                    int pct = (int)((dt > di ? (dt - di) * 100ULL : 0ULL) / dt);
                    g_hud.cpu_pct = SDL_clamp(pct, 0, 100);
                }
            }
            g_prev_idle = ci, g_prev_kern = ck, g_prev_user = cu;
            g_cpu_seeded = true;
        }

        // 2. Game process tree Working Set RAM (GB) — works on elevated RUNASADMIN games via NtQuerySystemInformation
        float ram = query_pid_tree_ram_gb((DWORD)game_pid);
        if (ram <= 0.01f && game_proc) {
            PROCESS_MEMORY_COUNTERS pmc{};
            pmc.cb = sizeof pmc;
            if (GetProcessMemoryInfo((HANDLE)game_proc, &pmc, sizeof pmc))
                ram = (float)((double)pmc.WorkingSetSize / (1024.0 * 1024.0 * 1024.0));
        }
        if (ram > 0.01f) g_hud.ram_gb = ram;

        // 3. GPU 3D engine % (zero-admin PDH multi-instance sum)
        int gp = sample_gpu_pdh();
        if (gp >= 0) g_hud.gpu_pct = gp;
    }

    // 4. Zero-inject FPS: Tier 1 ETW DXGI/D3D9/DxgKrnl Present -> Tier 2 window title -> Tier 3 live port log -> Tier 4 DWM
    float fps = 0.0f;
    bool got_fps = sample_etw_fps(fps);
    if (!got_fps && game_hwnd) {
        wchar_t title[256]{};
        if (GetWindowTextW((HWND)game_hwnd, title, 256) > 0) {
            int u = WideCharToMultiByte(CP_UTF8, 0, title, -1, nullptr, 0, nullptr, nullptr);
            if (u > 1) {
                std::string ts((size_t)(u - 1), '\0');
                WideCharToMultiByte(CP_UTF8, 0, title, -1, ts.data(), u, nullptr, nullptr);
                got_fps = parse_fps_from_text(ts, fps);
            }
        }
    }
    if (!got_fps) got_fps = sample_log_fps(log_path, fps);
    if (!got_fps) {
        using DwmTimingFn = HRESULT (WINAPI *)(HWND, DwmTimingMin *);
        static DwmTimingFn dwm_timing = []() -> DwmTimingFn {
            HMODULE m = LoadLibraryW(L"dwmapi.dll");
            return m ? (DwmTimingFn)(void *)GetProcAddress(m, "DwmGetCompositionTimingInfo") : nullptr;
        }();
        DwmTimingMin dti{};
        dti.cbSize = sizeof dti;
        if (dwm_timing && SUCCEEDED(dwm_timing(nullptr, &dti))) {
            UINT64 cur_f = dti.cFrame ? dti.cFrame : dti.cFramesDisplayed;
            if (g_prev_dwm_t > 0.0 && now > g_prev_dwm_t && cur_f >= g_prev_dwm_frames) {
                double dt = now - g_prev_dwm_t;
                float est = (float)((double)(cur_f - g_prev_dwm_frames) / dt);
                float max_hz = dti.rateRefreshDen > 0 ? (float)dti.rateRefreshNum / (float)dti.rateRefreshDen : 240.0f;
                if (est >= 5.0f && est <= max_hz + 5.0f) {
                    fps = std::min(est, max_hz);
                    got_fps = true;
                }
            }
            g_prev_dwm_frames = cur_f;
            g_prev_dwm_t = now;
        }
    }
    if (got_fps) {
        g_hud.fps = g_hud.has_fps ? (g_hud.fps * 0.45f + fps * 0.55f) : fps;
        g_hud.has_fps = true;
    }

    // 5. Handheld / laptop battery
    int bp = -1;
    bool bc = false;
    if (system_battery_info(&bp, &bc) && bp >= 0) {
        g_hud.bat_pct = bp;
        g_hud.bat_chg = bc;
    } else {
        g_hud.bat_pct = -1;
    }
    g_hud.valid = true;
#else
    (void)game_proc; (void)game_pid; (void)game_hwnd; (void)log_path;
#endif
}

const HudMetrics &hud_metrics() { return g_hud; }

}  // namespace sanctum
