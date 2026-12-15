// SteelTemple Sanctum: the shared state every screen draws from and acts on.
//
// Layout: the whole UI is laid out on a 1280x720 canvas (the Switch 2 home menu's proportions) and drawn scaled and
// centred into the window, so it looks the same in a window, maximised or fullscreen. Every screen is drawn with the
// ImGui background draw list (no ImGui windows): focus, input and hit-testing are Sanctum's own, so the controller,
// keyboard and mouse all go through one path (input.h).
#pragma once
#include <string>
#include <vector>

#include "imgui.h"

namespace sanctum {

#ifdef _WIN32
#define SANCTUM_SEP "\\"
#define SANCTUM_SEP_C '\\'
#else
#define SANCTUM_SEP "/"
#define SANCTUM_SEP_C '/'
#endif

inline std::string pnorm(std::string s) {
#ifndef _WIN32
    for (char &c : s) if (c == '\\') c = '/';
#endif
    return s;
}

inline std::string pjoin(const std::string &a, const std::string &b) {
    if (a.empty()) return pnorm(b);
    if (b.empty()) return pnorm(a);
    std::string aa = pnorm(a), bb = pnorm(b);
    if (aa.back() == '\\' || aa.back() == '/') return aa + bb;
    return aa + SANCTUM_SEP + bb;
}

// ---- input: every device becomes these
enum Nav { NAV_NONE, NAV_LEFT, NAV_RIGHT, NAV_UP, NAV_DOWN, NAV_A, NAV_B, NAV_X, NAV_Y, NAV_L, NAV_R, NAV_PLUS, NAV_MINUS, NAV_HOME };

// What the connected pad's face buttons look like, for the button hints.
enum PadStyle { PAD_KEYBOARD, PAD_XBOX, PAD_NINTENDO, PAD_PLAYSTATION, PAD_GENERIC };

enum Screen { SCR_HOME, SCR_GAME, SCR_SETTINGS, SCR_FOLDER, SCR_CONTROLLERS, SCR_SOON, SCR_PORTS, SCR_DOWNLOADS, SCR_NEWS, SCR_PORT_SETTINGS, SCR_PROFILE, SCR_MODS, SCR_ALBUM, SCR_LIBRARY };
enum FolderFor { FOLDER_COVERS, FOLDER_LIBRARY, FOLDER_ADD_PORT, FOLDER_SCREENSHOTS, FOLDER_SAVE_SYNC };

struct Toast {
    std::string text;
    double until = 0, start = 0;
};

struct App {
    Screen screen = SCR_HOME;
    std::vector<Screen> back;   // B returns along this
    double now = 0;              // seconds since start
    float dt = 0;
    bool quit = false;

    // the canvas: canvas point (x, y) is drawn at origin + (x, y) * scale
    float scale = 1, ox = 0, oy = 0;
    double trans_t = -10;        // time of last screen switch, for smooth fade/glide transition
    int trans_dir = 0;           // +1 forward, -1 back

    // input this frame
    Nav nav = NAV_NONE;          // one action per frame (repeat for held directions is in input.cpp)
    bool mouse_moved = false, clicked = false;
    ImVec2 mouse;                // in canvas points
    PadStyle pad = PAD_KEYBOARD;
    std::string pad_name;        // the last pad used, for the hint bar
    // text entry (the on-screen keyboard is open): typed text and editing keys from a physical keyboard, this frame;
    // letter keys then type instead of moving or acting
    bool text_entry = false;
    std::string typed;
    bool key_back = false, key_enter = false, key_escape = false;

    // selection kept across screens
    int game = 0;                // the port the game page shows
    std::string soon_title;      // SCR_SOON's heading
    Toast toast;

    ImFont *font = nullptr;      // one face, loaded large; drawn at any size
    struct SDL_Window *window = nullptr;
};

App &app();
void go(Screen s, bool silent = false);               // open a screen (remembers the way back)
void go_back(bool silent = false);
void toast(const std::string &text, double seconds = 2.6);
void set_fullscreen(bool on);    // applies and remembers it (Settings > Display, F11, Alt+Enter)
void apply_display(const std::string &display_name); // moves window to the chosen monitor/TV (empty = primary)
// a line in the file SANCTUM_LOG names (debugging; nothing is written without it). Safe from any thread.
void sanctum_log(const char *fmt, ...);
// SANCTUM_DEMO=1: screenshots for the README. No folders of this PC on screen, no cover art, nothing saved,
// no game started.
bool demo_mode();
std::string shown_path(const std::string &real, const char *port_title = nullptr);

// canvas -> window
inline ImVec2 P(float x, float y) { App &a = app(); return ImVec2(a.ox + x * a.scale, a.oy + y * a.scale); }
inline float S(float v) { return v * app().scale; }
// the mouse is over the canvas rectangle (x, y, w, h)
bool hover(float x, float y, float w, float h);

// screens: each handles app().nav / mouse for itself, then draws
void home_frame();
void library_open();          // Show more: full grid of installed ports, custom PC games & Add custom game
void library_frame();
void game_frame();
void settings_frame();
void folder_frame();
void controllers_frame();
void soon_frame();
void ports_frame();       // Get ports
void downloads_frame();   // the downloads queue
void news_frame();        // Releases & news
void port_settings_frame();   // a port's own settings (port_settings.cpp)
void profile_open();          // the player's profile: icon, colour, name, play activity (profile.cpp)
void profile_frame();
void mods_open(int port = -1);// per-port mod manager (mods.cpp)
void mods_frame();
void album_init(struct SDL_Renderer *r);
void album_open();            // Switch-style screenshots Album (album.cpp)
void album_frame();
void album_poll();
// Captures a screenshot of target_hwnd (or active monitor) into Sanctum's Album folder; returns saved PNG path or ""
std::string album_take_screenshot(void *target_hwnd, int port_idx = -1, bool allow_print_window = true);

// the controller folder picker; X sets the cover-art folder or the folder new ports install into
void folder_open(const std::string &start, FolderFor what = FOLDER_COVERS);
void game_show_release(int port, const std::string &tag);   // a port's page, on its release notes
void game_show_overview(int port);                          // a port's page, at the top (back from playing)
void game_open_tab(int port, int tab);                      // open a port's page directly on a specific tab
void get_ports_select(int port);                             // Get ports with this port ticked
int ports_update_all();                                     // queue updates for every installed port with an update; returns count

}  // namespace sanctum
