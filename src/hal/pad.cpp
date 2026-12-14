#include "hal/pad.h"
#include "hal/pad_filter.h"
#include <SDL2/SDL.h>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <sys/stat.h>
#include <vector>
#include "hal/gs.h"

// Current button state per port (PS2 convention: 0 = pressed)
static u16 s_buttons[2] = { 0xFFFF, 0xFFFF };
static u8  s_lx[2] = { 128, 128 }, s_ly[2] = { 128, 128 };
static u8  s_rx[2] = { 128, 128 }, s_ry[2] = { 128, 128 };

// Keyboard → PS2 button map (port 0)
struct KeyMap { SDL_Keycode key; hal::pad::Button btn; };
static constexpr KeyMap KEY_MAP[] = {
    { SDLK_RETURN,    hal::pad::START    },
    { SDLK_RSHIFT,    hal::pad::SELECT   },
    { SDLK_UP,        hal::pad::UP       },
    { SDLK_DOWN,      hal::pad::DOWN     },
    { SDLK_LEFT,      hal::pad::LEFT     },
    { SDLK_RIGHT,     hal::pad::RIGHT    },
    { SDLK_z,         hal::pad::CROSS    },
    { SDLK_x,         hal::pad::CIRCLE   },
    { SDLK_a,         hal::pad::SQUARE   },
    { SDLK_s,         hal::pad::TRIANGLE },
    { SDLK_q,         hal::pad::L1       },
    { SDLK_w,         hal::pad::R1       },
    { SDLK_e,         hal::pad::L2       },
    { SDLK_r,         hal::pad::R2       },
    { SDLK_c,         hal::pad::L3       },     // (L3: sprint, with the sword away)
    { SDLK_v,         hal::pad::R3       },     // (R3: the camera back behind)
};

// Debug aid: the left stick held at (x, y) for the next two polls.
static u8  s_debugStick[2] = {0x80, 0x80};
static int s_debugStickFrames = 0;
namespace hal::pad {
void debug_stick(u8 x, u8 y) {
    s_debugStick[0] = x;
    s_debugStick[1] = y;
    s_debugStickFrames = 2;
}
}  // namespace hal::pad

// Debug aid: WOTS2_INPUT="350:start,420:down,450:cross" presses each button
// for three frames starting at the given frame; "600-700:up" holds one down
// over a range of frames.
struct ScriptedPress { int frame, end; hal::pad::Button btn; };
static std::vector<ScriptedPress> s_script;

static void load_script() {
    const char* e = getenv("WOTS2_INPUT");
    if (!e)
        return;
    static const struct { const char* name; hal::pad::Button btn; } kNames[] = {
        {"start", hal::pad::START}, {"select", hal::pad::SELECT}, {"up", hal::pad::UP},
        {"down", hal::pad::DOWN}, {"left", hal::pad::LEFT}, {"right", hal::pad::RIGHT},
        {"cross", hal::pad::CROSS}, {"circle", hal::pad::CIRCLE}, {"square", hal::pad::SQUARE},
        {"triangle", hal::pad::TRIANGLE}, {"l1", hal::pad::L1}, {"r1", hal::pad::R1},
        {"l2", hal::pad::L2}, {"r2", hal::pad::R2}, {"l3", hal::pad::L3}, {"r3", hal::pad::R3},
    };
    std::string spec = e;
    if (spec.size() > 1 && spec[0] == '@') {            // "@file": the list is in a file (a long run's does not fit the environment)
        std::string text;
        if (FILE* f = fopen(spec.c_str() + 1, "rb")) {
            char buf[4096];
            for (size_t n; (n = fread(buf, 1, sizeof buf, f)) > 0;)
                text.append(buf, n);
            fclose(f);
        }
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r'))
            text.pop_back();
        spec = text;
    }
    size_t pos = 0;
    while (pos < spec.size()) {
        size_t end = spec.find(',', pos);
        if (end == std::string::npos) end = spec.size();
        std::string item = spec.substr(pos, end - pos);
        size_t colon = item.find(':');
        if (colon != std::string::npos)
            for (const auto& n : kNames)
                if (item.substr(colon + 1) == n.name) {
                    const int from = atoi(item.c_str());
                    const size_t dash = item.find('-');
                    const int to = dash != std::string::npos && dash < colon ? atoi(item.c_str() + dash + 1) + 1 : from + 3;
                    s_script.push_back({from, to, n.btn});
                }
        pos = end + 1;
    }
}

// Game controllers (SDL's "game controller" layout, so any pad SDL knows is a
// DualShock here: the buttons by their place, not their letters).  Up to
// two; opened as they are plugged in.
static SDL_GameController* s_pads[2] = {nullptr, nullptr};
static std::string s_padName[2], s_padGuid[2];
static bool s_padGeneric[2] = {false, false};   // opened via the fallback below
static int s_scanTimer = 0;

static std::string guid_string(SDL_JoystickGUID guid) {
    char buf[64] = {};
    SDL_GUIDToString(guid, buf, sizeof buf);
    return buf;
}

// ── Saved mappings (Beta 1, §6) ──────────────────────────────────────────
// pad_mappings.txt holds one SDL_GameControllerAddMapping string per line
// ("guid,name,a:b0,b:b1,...,platform:Android,").  The remap UI
// (GamepadUi.java) writes it in the app files dir, which is the process
// cwd on Android (the glue chdirs there); WOTS2_PAD_MAPPINGS overrides the
// path, and the parent of WOTS2_CARD is tried as a fallback.  The file is
// re-read when it changes, so a remap saved from the in-game gear menu
// applies without restarting: open pads are closed and rescanned under
// the new mapping.
static std::string s_mapPath;
static long long s_mapStamp = -1;   // mtime<<20 | size, -1 = never loaded
// Parsed user mappings.  A "# wots2-remap-name: <device name>" comment
// before a mapping line (written by GamepadUi.java) lets scan_controllers
// re-register that mapping under the GUID SDL actually reports for a
// device of that name — the Java side cannot reproduce SDL's GUID
// exactly (CRC of the descriptor, axis-mask bits, HIDAPI vs InputDevice
// paths all differ), so the name is the reliable join key.
struct UserMapping { std::string name; std::string mapping; };
static std::vector<UserMapping> s_userMappings;
static std::set<std::string> s_userApplied;   // guid+name already registered

static std::vector<std::string> mapping_candidates() {
    std::vector<std::string> out;
    if (const char* e = getenv("WOTS2_PAD_MAPPINGS"))
        out.emplace_back(e);
    out.emplace_back("pad_mappings.txt");
    if (const char* card = getenv("WOTS2_CARD")) {
        std::string dir = card;
        const size_t slash = dir.find_last_of('/');
        if (slash != std::string::npos)
            out.push_back(dir.substr(0, slash) + "/pad_mappings.txt");
    }
    return out;
}
static long long file_stamp(const std::string& path) {
    struct stat st {};
    if (stat(path.c_str(), &st) != 0)
        return -1;
    return ((long long)st.st_mtime << 20) | (long long)(st.st_size & 0xFFFFF);
}
// Returns true when a (new or changed) file was loaded.
static bool load_pad_mappings(bool force) {
    for (const std::string& path : mapping_candidates()) {
        const long long stamp = file_stamp(path);
        if (stamp < 0)
            continue;
        if (!force && path == s_mapPath && stamp == s_mapStamp)
            return false;
        FILE* f = fopen(path.c_str(), "rb");
        if (!f)
            continue;
        int added = 0, failed = 0;
        std::string pendingName;
        s_userMappings.clear();
        s_userApplied.clear();
        char line[1024];
        while (fgets(line, sizeof line, f)) {
            std::string m = line;
            while (!m.empty() && (m.back() == '\n' || m.back() == '\r' ||
                                  m.back() == ' ' || m.back() == '\t'))
                m.pop_back();
            const size_t first = m.find_first_not_of(" \t");
            if (first == std::string::npos)
                continue;
            if (m[first] == '#') {
                // "# wots2-rumble-mode: N" (GamepadUi): routing without a
                // glue/settings change; reloaded live with the file.
                const std::string rtag = "# wots2-rumble-mode:";
                if (m.compare(first, rtag.size(), rtag) == 0) {
                    const int mode = atoi(m.c_str() + first + rtag.size());
                    if (mode != hal::pad::rumble_mode())
                        hal::pad::set_rumble_mode(mode);
                    continue;
                }
                const std::string tag = "# wots2-remap-name:";
                if (m.compare(first, tag.size(), tag) == 0) {
                    pendingName = m.substr(first + tag.size());
                    const size_t b = pendingName.find_first_not_of(" \t");
                    pendingName = b == std::string::npos ? "" : pendingName.substr(b);
                }
                continue;
            }
            const std::string mapping = m.substr(first);
            // A remap saved before the Beta 2 filter existed can name a
            // non-gamepad (the Beta 1 remap UI offered uinput-fpc, the
            // fingerprint sensor, as the first "pad").  Never register
            // it: the device filter in scan_controllers would refuse to
            // open it anyway, and this keeps SDL's mapping table clean.
            char rejectToken[32] = {};
            if (!pendingName.empty() &&
                hal::padfilter::name_reject_token(pendingName.c_str(),
                                                  rejectToken,
                                                  sizeof rejectToken)) {
                printf("[PAD] ignored saved remap for non-gamepad device: "
                       "%s (token %s)\n", pendingName.c_str(), rejectToken);
                fflush(stdout);
                pendingName.clear();
                continue;
            }
            s_userMappings.push_back({pendingName, mapping});
            pendingName.clear();
            if (SDL_GameControllerAddMapping(mapping.c_str()) < 0)
                failed++;
            else
                added++;
        }
        fclose(f);
        s_mapPath = path;
        s_mapStamp = stamp;
        printf("[PAD] mappings: %d loaded, %d rejected (%s)\n", added, failed, path.c_str());
        fflush(stdout);
        return true;
    }
    return false;
}

// A pad SDL has no mapping for used to be dropped silently (§6: cheap
// Bluetooth pads Android recognises but SDL's database does not).  Give it
// a positional mapping instead — buttons/axes in the order Android and
// most generic pads report them (A,B,X,Y,L1,R1,L2,R2,Select,Start,L3,R3;
// axes LX,LY,RX,RY; hat = d-pad) — and open it as a normal controller, so
// rumble and the DualShock layout work unchanged.  A saved user mapping
// (loaded above) always wins: this only runs while SDL still does not
// know the device.  Best-effort by construction; the [PAD] log line says
// so, and the remap UI is the fix when the order differs.
static std::set<std::string> s_genericTried;
static bool try_generic_mapping(int index) {
    const std::string guid = guid_string(SDL_JoystickGetDeviceGUID(index));
    if (!s_genericTried.insert(guid).second)
        return false;               // already tried (and it did not take)
    SDL_Joystick* joy = SDL_JoystickOpen(index);
    if (!joy)
        return false;
    const int buttons = SDL_JoystickNumButtons(joy);
    const int axes = SDL_JoystickNumAxes(joy);
    const int hats = SDL_JoystickNumHats(joy);
    SDL_JoystickClose(joy);
    if (buttons < 4 || axes < 2)
        return false;               // not pad-shaped; leave it alone
    std::string name = SDL_JoystickNameForIndex(index) ? SDL_JoystickNameForIndex(index) : "Generic Pad";
    for (char& c : name)
        if (c == ',' || c == '\n' || c == '\r')
            c = ' ';
    std::string m = guid + "," + name + ",";
#ifdef __ANDROID__
    // SDL's Android driver already reports buttons in controller-enum
    // order (keycode_to_SDL in SDL_sysjoystick.c: A=0 B=1 X=2 Y=3 BACK=4
    // GUIDE=5 START=6 LSTICK=7 RSTICK=8 L1=9 R1=10 DPAD=11..14 L2=15
    // R2=16; the hat is folded into the d-pad buttons), and axes sorted
    // X,Y,RX,RY,(triggers).  So the fallback is that identity mapping —
    // a pad Android understands positionally just works, and only pads
    // with swapped axes/buttons need the remap UI.
    m += "a:b0,b:b1,x:b2,y:b3,back:b4,start:b6,leftstick:b7,rightstick:b8,"
         "leftshoulder:b9,rightshoulder:b10,dpup:b11,dpdown:b12,dpleft:b13,dpright:b14,";
    if (axes >= 6)
        m += "lefttrigger:a4,righttrigger:a5,";
    else
        m += "lefttrigger:b15,righttrigger:b16,";
    (void)buttons; (void)hats;
#else
    static const char* kBtn[] = {"a", "b", "x", "y", "leftshoulder", "rightshoulder",
                                 "lefttrigger", "righttrigger", "back", "start",
                                 "leftstick", "rightstick"};
    for (int b = 0; b < buttons && b < 12; b++)
        m += std::string(kBtn[b]) + ":b" + std::to_string(b) + ",";
    if (hats > 0)
        m += "dpup:h0.1,dpdown:h0.4,dpleft:h0.8,dpright:h0.2,";
#endif
    static const char* kAxis[] = {"leftx", "lefty", "rightx", "righty"};
    for (int a = 0; a < axes && a < 4; a++)
        m += std::string(kAxis[a]) + ":a" + std::to_string(a) + ",";
    m += "platform:";
    m += SDL_GetPlatform();
    m += ",";
    if (SDL_GameControllerAddMapping(m.c_str()) < 0) {
        printf("[PAD] generic fallback: mapping rejected for %s (%s)\n",
               name.c_str(), guid.c_str());
        fflush(stdout);
        return false;
    }
    printf("[PAD] generic fallback: %s (%s) %d buttons %d axes %d hats, positional mapping\n",
           name.c_str(), guid.c_str(), buttons, axes, hats);
    fflush(stdout);
    return SDL_IsGameController(index) == SDL_TRUE;
}

static void close_pad(int port, const char* why) {
    if (!s_pads[port])
        return;
    printf("[PAD] port %d disconnected: %s (%s)%s [%s]\n", port,
           s_padName[port].c_str(), s_padGuid[port].c_str(),
           s_padGeneric[port] ? " generic" : "", why);
    fflush(stdout);
    SDL_GameControllerClose(s_pads[port]);
    s_pads[port] = nullptr;
    s_padName[port].clear();
    s_padGuid[port].clear();
    s_padGeneric[port] = false;
}

// ── Non-gamepad filter (Beta 2) ──────────────────────────────────────────
// SDL's Android driver registers anything with SOURCE_DPAD / joystick
// class as a joystick, and SDL then invents a game-controller mapping for
// anything with a face-button bit — so the Xiaomi fingerprint sensor
// "uinput-fpc" (1 button, 0 axes) took port 0 in Beta 1 and the real
// GameSir/Xbox pad landed on port 1, which the game never reads.  Every
// candidate is classified by hal/pad_filter.h (name tokens + SDL
// capability + the Android GUID button/axis masks) before a user remap,
// the generic fallback, or a port is considered.  Verdicts are cached by
// GUID+name: capability does not change for a device, and an ignored
// device is logged once instead of every scan.
struct Probe {
    hal::padfilter::Verdict verdict;
    int buttons = 0, axes = 0, hats = 0;
};
static std::map<std::string, Probe> s_probeCache;

static Probe probe_device(int index, const std::string& guid,
                          const char* name) {
    const std::string key = guid + "|" + (name ? name : "");
    const auto cached = s_probeCache.find(key);
    if (cached != s_probeCache.end())
        return cached->second;
    hal::padfilter::Info info;
    info.name = name ? name : "";
    if (SDL_Joystick* joy = SDL_JoystickOpen(index)) {
        info.buttons = SDL_JoystickNumButtons(joy);
        info.axes = SDL_JoystickNumAxes(joy);
        info.hats = SDL_JoystickNumHats(joy);
        SDL_JoystickClose(joy);
    }
#ifdef __ANDROID__
    // Android GUID layout (SDL_sysjoystick.c): the last four bytes are
    // the capability bits SDL itself uses to invent mappings,
    // guid16[6] = button_mask, guid16[7] = axis_mask.
    const SDL_JoystickGUID raw = SDL_JoystickGetDeviceGUID(index);
    info.buttonMask = raw.data[12] | (raw.data[13] << 8);
    info.axisMask = raw.data[14] | (raw.data[15] << 8);
#endif
    Probe probe;
    probe.verdict = hal::padfilter::classify(info);
    probe.buttons = info.buttons;
    probe.axes = info.axes;
    probe.hats = info.hats;
    if (!probe.verdict.accept) {
        printf("[PAD] ignored: %s (%s) vendor=%04x product=%04x "
               "buttons=%d axes=%d hats=%d buttonMask=%04x axisMask=%04x "
               "-- %s%s%s%s\n",
               info.name, guid.c_str(),
               SDL_JoystickGetDeviceVendor(index),
               SDL_JoystickGetDeviceProduct(index),
               info.buttons, info.axes, info.hats,
               info.buttonMask < 0 ? 0 : info.buttonMask,
               info.axisMask < 0 ? 0 : info.axisMask,
               probe.verdict.reason,
               probe.verdict.token[0] ? " (token " : "",
               probe.verdict.token[0] ? probe.verdict.token : "",
               probe.verdict.token[0] ? ")" : "");
        fflush(stdout);
    }
    s_probeCache[key] = probe;
    return probe;
}

static void scan_controllers() {
    // A scripted run (debug) is steered by its script alone: a controller
    // that happens to be plugged in — and in somebody's hands — stays out.
    static const bool scripted = getenv("WOTS2_INPUT") || getenv("WOTS2_TOUR") || getenv("WOTS2_EXIT_FRAME");
    if (scripted)
        return;
    if (load_pad_mappings(false)) {
        // A remap was saved: reopen under the new mapping.  The generic
        // fallback may also be retried now that a user mapping exists.
        s_genericTried.clear();
        close_pad(0, "mapping changed");
        close_pad(1, "mapping changed");
    }
    for (int port = 0; port < 2; port++)
        if (s_pads[port] && !SDL_GameControllerGetAttached(s_pads[port]))
            close_pad(port, "detached");
    // Player 1 is always port 0: if the port 0 pad went away, the
    // remaining real pad takes its place instead of staying on port 1,
    // which the game never reads.
    if (!s_pads[0] && s_pads[1]) {
        s_pads[0] = s_pads[1];
        s_padName[0] = s_padName[1];
        s_padGuid[0] = s_padGuid[1];
        s_padGeneric[0] = s_padGeneric[1];
        s_pads[1] = nullptr;
        s_padName[1].clear();
        s_padGuid[1].clear();
        s_padGeneric[1] = false;
        printf("[PAD] port 1 -> port 0: %s (%s) (player 1)\n",
               s_padName[0].c_str(), s_padGuid[0].c_str());
        fflush(stdout);
    }
    if (s_pads[0] && s_pads[1])
        return;
    for (int i = 0; i < SDL_NumJoysticks(); i++) {
        const SDL_JoystickID id = SDL_JoystickGetDeviceInstanceID(i);
        bool open = false;
        for (SDL_GameController* pad : s_pads)
            if (pad && SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(pad)) == id)
                open = true;
        if (open)
            continue;
        // Non-gamepads (fingerprint/sensor/keyboard/virtual) never get
        // a port, a user remap, or the generic fallback.  This runs
        // before SDL_IsGameController is trusted, because SDL invents
        // mappings for such devices on Android (see pad_filter.h).
        const char* jname = SDL_JoystickNameForIndex(i);
        const std::string guid = guid_string(SDL_JoystickGetDeviceGUID(i));
        if (!probe_device(i, guid, jname).verdict.accept)
            continue;
        // A saved remap for a device of this name, re-registered under
        // the GUID SDL reports here (see s_userMappings).
        if (!s_userMappings.empty()) {
            for (const UserMapping& um : s_userMappings) {
                if (um.name.empty() || !jname || um.name != jname)
                    continue;
                if (!s_userApplied.insert(guid + "|" + um.name).second)
                    continue;
                const size_t comma = um.mapping.find(',');
                if (comma == std::string::npos)
                    continue;
                const std::string m = guid + um.mapping.substr(comma);
                if (SDL_GameControllerAddMapping(m.c_str()) >= 0)
                    printf("[PAD] user remap applied: %s (%s)\n", jname, guid.c_str());
                fflush(stdout);
            }
        }
        bool generic = false;
        if (!SDL_IsGameController(i)) {
            if (!try_generic_mapping(i))
                continue;
            generic = true;
        }
        for (int port = 0; port < 2; port++)
            if (!s_pads[port]) {
                s_pads[port] = SDL_GameControllerOpen(i);
                if (s_pads[port]) {
                    s_padName[port] = SDL_GameControllerName(s_pads[port])
                                          ? SDL_GameControllerName(s_pads[port]) : "?";
                    s_padGuid[port] = guid_string(SDL_JoystickGetDeviceGUID(i));
                    s_padGeneric[port] = generic;
                    printf("[PAD] port %d connected: %s (%s)%s\n", port,
                           s_padName[port].c_str(), s_padGuid[port].c_str(),
                           generic ? " generic-fallback" : "");
                    fflush(stdout);
                }
                break;
            }
    }
}

// A stick as the two bytes a DualShock 2 gives (0x80 = centred).  A modern
// stick moves in a circle: pushed home on a diagonal each axis reads only
// 71 %, short of the 75 % the game takes for "run" (it tests the axes one by
// one, 0x1C76B0), where the PS2's stick reads nearly full on both.  So the
// circle is stretched toward the square, by up to 1.3.
static void stick_bytes(SDL_GameController* pad, SDL_GameControllerAxis ax, SDL_GameControllerAxis ay, u8* bx, u8* by) {
    float x = SDL_GameControllerGetAxis(pad, ax) / 32767.0f, y = SDL_GameControllerGetAxis(pad, ay) / 32767.0f;
    const float len = sqrtf(x * x + y * y);
    *bx = *by = 0x80;
    if (len < 0.21f)                    // a worn stick does not rest at the centre
        return;
    const float most = fabsf(x) > fabsf(y) ? fabsf(x) : fabsf(y);
    float gain = len / most;
    if (gain > 1.3f) gain = 1.3f;
    x *= gain; y *= gain;
    x = x < -1.0f ? -1.0f : x > 1.0f ? 1.0f : x;
    y = y < -1.0f ? -1.0f : y > 1.0f ? 1.0f : y;
    *bx = (u8)(0x80 + (int)lroundf(x * 127.0f));
    *by = (u8)(0x80 + (int)lroundf(y * 127.0f));
}

#ifdef __ANDROID__
// Implemented in the Android glue: vibrate the phone (no gamepad attached).
extern "C" void wots2_android_rumble(bool small, int big);
static std::atomic<u16> s_touchMask{0};
static std::atomic<u32> s_touchSticks{0x80808080u};   // lx, ly, rx, ry packed
static void (*s_androidHook)() = nullptr;
namespace hal::pad {
void set_touch(u16 pressedMask, u8 lx, u8 ly, u8 rx, u8 ry) {
    s_touchMask.store(pressedMask, std::memory_order_relaxed);
    s_touchSticks.store((u32)lx | ((u32)ly << 8) | ((u32)rx << 16) | ((u32)ry << 24),
                        std::memory_order_relaxed);
}
void set_android_frame_hook(void (*fn)()) { s_androidHook = fn; }
}  // namespace hal::pad
#endif

namespace hal::pad {

void init() {
    SDL_InitSubSystem(SDL_INIT_GAMECONTROLLER);
    load_pad_mappings(true);    // saved remaps win over the generic fallback
    if (const char* e = getenv("WOTS2_RUMBLE_MODE"))
        set_rumble_mode(atoi(e));
    load_script();
}
void shutdown() {
    close_pad(0, "shutdown");
    close_pad(1, "shutdown");
    SDL_QuitSubSystem(SDL_INIT_GAMECONTROLLER);
}

static bool s_blocked = false;

void poll() {
    if (s_scanTimer-- <= 0) {
        s_scanTimer = 60;
        scan_controllers();
    }
    const u8* keys = SDL_GetKeyboardState(nullptr);
    u16 pressed = 0xFFFF;
    for (const auto& km : KEY_MAP) {
        SDL_Scancode sc = SDL_GetScancodeFromKey(km.key);
        if (keys[sc])
            pressed &= ~static_cast<u16>(km.btn);  // 0 = pressed
    }
    int frame = hal::gs::frame_count();
    for (const auto& sp : s_script)
        if (frame >= sp.frame && frame < sp.end)
            pressed &= ~static_cast<u16>(sp.btn);
    s_buttons[0] = pressed;
    s_buttons[1] = 0xFFFF;

    // The sticks from the keyboard: T / G / F / H tilt the left one part of
    // the way (all the way with Left Shift), J / L and I / K push the right.
    for (int port = 0; port < 2; port++)
        s_lx[port] = s_ly[port] = s_rx[port] = s_ry[port] = 0x80;
    const int tilt = keys[SDL_SCANCODE_LSHIFT] ? 0x7F : 0x48;
    if (keys[SDL_SCANCODE_F]) s_lx[0] = (u8)(0x80 - tilt);
    if (keys[SDL_SCANCODE_H]) s_lx[0] = (u8)(0x80 + tilt);
    if (keys[SDL_SCANCODE_T]) s_ly[0] = (u8)(0x80 - tilt);
    if (keys[SDL_SCANCODE_G]) s_ly[0] = (u8)(0x80 + tilt);
    if (keys[SDL_SCANCODE_J]) s_rx[0] = 0x00;
    if (keys[SDL_SCANCODE_L]) s_rx[0] = 0xFF;
    if (keys[SDL_SCANCODE_I]) s_ry[0] = 0x00;
    if (keys[SDL_SCANCODE_K]) s_ry[0] = 0xFF;
    // Debug: WOTS2_LSTICK="x,y" (0–255) holds the left stick somewhere.
    // ("from:x,y" only from that frame on.)
    // ("from:x,y;from:x,y…": a step at each; the last one begun holds.)
    if (const char* fixed = getenv("WOTS2_LSTICK")) {
        bool any = false;
        int hx = 0x80, hy = 0x80;
        for (const char* p = fixed; p && *p; ) {
            int from = 0, fx = 0x80, fy = 0x80;
            if (strchr(fixed, ':'))
                sscanf(p, "%d:%d,%d", &from, &fx, &fy);
            else
                sscanf(p, "%d,%d", &fx, &fy);
            if (frame >= from) { hx = fx; hy = fy; any = true; }
            p = strchr(p, ';');
            if (p) p++;
        }
        if (any) {
            s_lx[0] = (u8)hx;
            s_ly[0] = (u8)hy;
        }
    }

    // Debug: WOTS2_RSTICK="from-to:x,y" holds the right stick over those frames.
    if (const char* r = getenv("WOTS2_RSTICK")) {
        int from = 0, to = 0, fx = 0x80, fy = 0x80;
        if (sscanf(r, "%d-%d:%d,%d", &from, &to, &fx, &fy) == 4 && frame >= from && frame <= to) {
            s_rx[0] = (u8)fx;
            s_ry[0] = (u8)fy;
        }
    }

    // Debug: a stick position some hook asked for (see debug_stick).
    if (s_debugStickFrames > 0) {
        s_debugStickFrames--;
        s_lx[0] = s_debugStick[0];
        s_ly[0] = s_debugStick[1];
    }

    static constexpr struct { SDL_GameControllerButton from; Button to; } kButtons[] = {
        {SDL_CONTROLLER_BUTTON_A, CROSS}, {SDL_CONTROLLER_BUTTON_B, CIRCLE},
        {SDL_CONTROLLER_BUTTON_X, SQUARE}, {SDL_CONTROLLER_BUTTON_Y, TRIANGLE},
        {SDL_CONTROLLER_BUTTON_BACK, SELECT}, {SDL_CONTROLLER_BUTTON_START, START},
        {SDL_CONTROLLER_BUTTON_LEFTSTICK, L3}, {SDL_CONTROLLER_BUTTON_RIGHTSTICK, R3},
        {SDL_CONTROLLER_BUTTON_LEFTSHOULDER, L1}, {SDL_CONTROLLER_BUTTON_RIGHTSHOULDER, R1},
        {SDL_CONTROLLER_BUTTON_DPAD_UP, UP}, {SDL_CONTROLLER_BUTTON_DPAD_DOWN, DOWN},
        {SDL_CONTROLLER_BUTTON_DPAD_LEFT, LEFT}, {SDL_CONTROLLER_BUTTON_DPAD_RIGHT, RIGHT},
    };
    // Stick priority, whole-stick (Beta 1, §6.7): per stick, a deflected
    // gamepad stick wins as a unit over touch and keyboard; else a
    // deflected touch stick wins as a unit over keyboard; else the
    // keyboard/debug value above stands.  The old per-axis merge could
    // mix lx from touch with ly from the pad.  Buttons still OR together,
    // so the overlay can always press a button.
    u8 padStick[2][4] = {{0x80, 0x80, 0x80, 0x80}, {0x80, 0x80, 0x80, 0x80}};
    for (int port = 0; port < 2; port++) {
        SDL_GameController* pad = s_pads[port];
        if (!pad)
            continue;
        for (const auto& b : kButtons)
            if (SDL_GameControllerGetButton(pad, b.from))
                s_buttons[port] &= ~static_cast<u16>(b.to);
        if (SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 12000)
            s_buttons[port] &= ~static_cast<u16>(L2);
        if (SDL_GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 12000)
            s_buttons[port] &= ~static_cast<u16>(R2);
        stick_bytes(pad, SDL_CONTROLLER_AXIS_LEFTX, SDL_CONTROLLER_AXIS_LEFTY,
                    &padStick[port][0], &padStick[port][1]);
        stick_bytes(pad, SDL_CONTROLLER_AXIS_RIGHTX, SDL_CONTROLLER_AXIS_RIGHTY,
                    &padStick[port][2], &padStick[port][3]);
    }
    const auto deflected = [](u8 x, u8 y) { return x != 0x80 || y != 0x80; };
    // Port 1: gamepad only.
    if (deflected(padStick[1][0], padStick[1][1])) {
        s_lx[1] = padStick[1][0];
        s_ly[1] = padStick[1][1];
    }
    if (deflected(padStick[1][2], padStick[1][3])) {
        s_rx[1] = padStick[1][2];
        s_ry[1] = padStick[1][3];
    }
#ifdef __ANDROID__
    {
        const u16 mask = s_touchMask.load(std::memory_order_relaxed);
        s_buttons[0] &= (u16)~mask;
        const u32 st = s_touchSticks.load(std::memory_order_relaxed);
        const u8 tx[4] = {(u8)st, (u8)(st >> 8), (u8)(st >> 16), (u8)(st >> 24)};
        if (deflected(tx[0], tx[1])) {
            s_lx[0] = tx[0];
            s_ly[0] = tx[1];
        }
        if (deflected(tx[2], tx[3])) {
            s_rx[0] = tx[2];
            s_ry[0] = tx[3];
        }
    }
#endif
    // Port 0 gamepad last: it outranks touch and keyboard as a unit.
    if (deflected(padStick[0][0], padStick[0][1])) {
        s_lx[0] = padStick[0][0];
        s_ly[0] = padStick[0][1];
    }
    if (deflected(padStick[0][2], padStick[0][3])) {
        s_rx[0] = padStick[0][2];
        s_ry[0] = padStick[0][3];
    }
#ifdef __ANDROID__
    if (s_androidHook)
        s_androidHook();
#endif
    if (s_blocked)
        for (int port = 0; port < 2; port++) {
            s_buttons[port] = 0xFFFF;
            s_lx[port] = s_ly[port] = s_rx[port] = s_ry[port] = 0x80;
        }
}

void set_blocked(bool blocked) { s_blocked = blocked; }

u16 get_buttons(u32 port) { return port < 2 ? s_buttons[port] : 0xFFFF; }
u8  get_left_x(u32 port)  { return port < 2 ? s_lx[port] : 128; }
u8  get_left_y(u32 port)  { return port < 2 ? s_ly[port] : 128; }
u8  get_right_x(u32 port) { return port < 2 ? s_rx[port] : 128; }
u8  get_right_y(u32 port) { return port < 2 ? s_ry[port] : 128; }

bool connected(u32 port) { return port == 0 || (port < 2 && s_pads[port] != nullptr); }
bool gamepad_connected(u32 port) { return port < 2 && s_pads[port] != nullptr; }
const char* gamepad_name(u32 port) {
    return port < 2 && s_pads[port] ? s_padName[port].c_str() : "";
}

// Rumble routing (Beta 1, §6.6): 0 = off, 1 = gamepad only, 2 = phone
// only, 3 = legacy auto (pad when connected, else phone) — the default,
// so behaviour is unchanged until the glue wires a setting to it.  The
// old code could not turn gamepad rumble off at all: the vibration
// setting only gated the phone path in the glue.
static std::atomic<int> s_rumbleMode{3};
void set_rumble_mode(int mode) {
    if (mode < 0 || mode > 3)
        mode = 3;
    const int was = s_rumbleMode.exchange(mode);
    if (mode == 0 && was != 0) {
        for (SDL_GameController* pad : s_pads)
            if (pad)
                SDL_GameControllerRumble(pad, 0, 0, 0);
#ifdef __ANDROID__
        wots2_android_rumble(false, 0);
#endif
    }
    printf("[PAD] rumble mode %d (0 off, 1 gamepad, 2 phone, 3 auto)\n", mode);
    fflush(stdout);
}
int rumble_mode() { return s_rumbleMode.load(); }

void rumble(u32 port, bool small, u8 big) {
    const int mode = s_rumbleMode.load();
    if (mode == 0)
        return;
    const bool wantPad = mode == 1 || (mode == 3 && port < 2 && s_pads[port]);
    const bool wantPhone = mode == 2 || (mode == 3 && port == 0 && !s_pads[0]);
    if (wantPad && port < 2 && s_pads[port])
        SDL_GameControllerRumble(s_pads[port], (Uint16)(big * 257),
                                small ? 0xFFFF : 0, small || big ? 250 : 0);
#ifdef __ANDROID__
    if (wantPhone && port == 0)
        wots2_android_rumble(small, big);
#endif
}

}  // namespace hal::pad
