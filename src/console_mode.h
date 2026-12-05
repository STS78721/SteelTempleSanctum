// Sanctum Console Mode: turns Windows into a lightweight, distraction-free gaming console shell while Sanctum runs,
// with 100% automatic restoration on exit and a crash-proof native watchdog so you can never get stranded on a blank screen.
//
// All Console Mode toggles default to OFF on clean installs (opt-in only).
#pragma once
#include <SDL3/SDL.h>

#include <string>

namespace sanctum {

struct ConsoleStats {
    bool active = false;
    bool shell_boot_mode = false;      // launched via --console-shell (HKCU Winlogon Shell)
    bool explorer_stopped = false;     // explorer.exe was stopped by Console Mode (or not running in shell mode)
    bool taskbar_hidden = false;       // taskbar / desktop chrome hidden
    int clutter_closed = 0;            // Windows shell clutter processes closed (Widgets, SearchHost, Copilot, etc.)
    int apps_throttled = 0;            // non-gaming background apps dropped to EcoQoS + BelowNormal
    int services_paused = 0;           // non-gaming Windows services temporarily paused (Admin Extreme Trim)
};

// Early CLI dispatcher called at the very start of main() BEFORE SDL_Init:
// handles --console-watchdog <pid>, --console-services-pause <state>, --console-services-restore <state>,
// and detects --console-shell. Returns >= 0 if this invocation was a helper mode that should exit immediately;
// returns -1 for normal Sanctum startup.
int console_mode_handle_cli(int argc, char **argv);

// True if this Sanctum instance was launched with --console-shell (booted straight into Sanctum).
bool console_mode_is_shell_boot();

// Initialize Console Mode on startup (activates automatically if cfg().console_mode || --console-shell).
void console_mode_init(SDL_Window *win);

// Live toggle enter/exit (safe to call from System Settings at any time).
void console_mode_enter(SDL_Window *win);
void console_mode_exit(bool restore_explorer = true);

// Refresh background EcoQoS throttling when a game starts (protects game_pid and its children).
void console_mode_on_game_start(unsigned long game_pid);
void console_mode_on_game_exit();

// Shutdown hook (called on Sanctum exit): restores taskbar/Explorer, throttled apps, and any paused services.
void console_mode_shutdown();

// Current live status for System Settings & Power menu.
ConsoleStats console_mode_stats();
std::string console_mode_summary();

// Per-user HKCU Winlogon Shell registration (NEVER modifies HKLM; writes Restore-Windows-Desktop.bat beside Sanctum).
bool console_shell_is_enabled();
bool console_shell_set_enabled(bool on);

// Power actions from Console Mode Power menu (disarms watchdog so Windows shuts down / restarts cleanly).
bool console_power_restart();
bool console_power_shutdown();

}  // namespace sanctum
