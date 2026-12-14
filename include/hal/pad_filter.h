#pragma once
// Saringan "ini gamepad asli atau bukan" (Beta 2, fix uinput-fpc).
//
// Bug Beta 1: sensor fingerprint Xiaomi "uinput-fpc" menempati port 0 dan
// GameSir (terbaca "Xbox One S Controller") terlempar ke port 1, padahal
// game hanya membaca port 0.  Rantai penyebabnya, semua di SDL Android:
//   1. SDLControllerManager.isDeviceSDLJoystick() menerima SOURCE_DPAD,
//      jadi perangkat navigasi fingerprint terdaftar sebagai joystick.
//   2. GUID Android SDL membawa capability bits di 4 byte terakhir
//      (guid16[6] = button_mask, guid16[7] = axis_mask).  uinput-fpc:
//      button_mask 0x0001 (DPAD_CENTER -> tombol A), axis_mask 0.
//   3. SDL_CreateMappingForAndroidController() mengarang mapping untuk
//      device apa pun yang punya bit tombol wajah, jadi
//      SDL_IsGameController(uinput-fpc) == true dan pad.cpp membukanya
//      sebagai controller port 0.  IsGameController karena itu BUKAN
//      sinyal yang bisa dipercaya di Android dan tidak dipakai di sini.
//
// Filter ini murni (tanpa SDL/Android) supaya tools/test_pad_filter.cpp
// bisa host-test, pola yang sama dengan drs_logic.h.  Sinyal yang dipakai
// umum, bukan hardcode satu nama:
//   - nama: token sensor/fingerprint/keyboard/mouse/virtual-input;
//   - capability SDL: jumlah tombol/axis/hat;
//   - GUID capability bits Android: button_mask (bit wajah 0-3, d-pad
//     11-14, sama dengan urutan SDL_CONTROLLER_BUTTON_*).
// Vendor/product hanya untuk log diagnosis: pad generik murah sering
// vendor 0, dan bus GUID di jalur InputDevice Android selalu Bluetooth,
// jadi keduanya tidak dijadikan alasan tolak.

#include <cctype>
#include <cstring>
#include <string>

namespace hal::padfilter {

struct Info {
    const char* name = "";  // nama SDL/Android, boleh kosong
    int buttons = 0;        // SDL_JoystickNumButtons (indeks tertinggi + 1)
    int axes = 0;           // SDL_JoystickNumAxes
    int hats = 0;           // SDL_JoystickNumHats
    int buttonMask = -1;    // GUID Android guid16[6], -1 = tidak diketahui
    int axisMask = -1;      // GUID Android guid16[7], -1 = tidak diketahui
};

struct Verdict {
    bool accept = false;
    const char* reason = "";  // alasan singkat untuk log [PAD]
    char token[32] = {};      // token nama yang cocok, bila ada
};

// Token nama yang tidak pernah gamepad, walau device-nya mengekspos axis
// (accelerometer punya 3 axis) atau tombol wajah (fingerprint = DPAD_CENTER).
// Dicocokkan per token (nama dipecah di non-alfanumerik) supaya misalnya
// "Pen" di tengah kata lain tidak ikut kena; bentuk gabungan yang umum
// (fingerprint, uinput-*, touchpad) dicocokkan sebagai substring.
inline const char* name_reject_token(const char* name, char* out, size_t outSize) {
    static const char* kSubstrings[] = {
        "fingerprint", "uinput", "accelerometer", "gyroscope",
        "touchpad", "touchscreen", "keyboard",
    };
    static const char* kTokens[] = {
        "fpc", "sensor", "gyro", "mouse", "stylus", "keypad",
        "goodix",  // vendor fingerprint; pad tidak memakai nama ini
    };
    if (!name)
        return nullptr;
    std::string lower;
    for (const char* p = name; *p; p++)
        lower += (char)std::tolower((unsigned char)*p);
    const auto hit = [&](const char* token) {
        if (out && outSize) {
            std::strncpy(out, token, outSize - 1);
            out[outSize - 1] = '\0';
        }
        return token;
    };
    for (const char* s : kSubstrings)
        if (lower.find(s) != std::string::npos)
            return hit(s);
    size_t pos = 0;
    while (pos < lower.size()) {
        while (pos < lower.size() && !std::isalnum((unsigned char)lower[pos]))
            pos++;
        size_t end = pos;
        while (end < lower.size() && std::isalnum((unsigned char)lower[end]))
            end++;
        if (end > pos) {
            const std::string token = lower.substr(pos, end - pos);
            for (const char* t : kTokens)
                if (token == t)
                    return hit(t);
        }
        pos = end;
    }
    return nullptr;
}

inline int popcount(int v) {
    int n = 0;
    for (unsigned u = (unsigned)v; u; u >>= 1)
        n += (int)(u & 1u);
    return n;
}

inline Verdict classify(const Info& info) {
    Verdict v;
    if (name_reject_token(info.name, v.token, sizeof v.token)) {
        v.reason = "nama perangkat sensor/keyboard/virtual, bukan gamepad";
        return v;
    }
    if (info.axes == 0 && info.hats == 0) {
        // Tanpa stick dan tanpa hat: hanya pad retro d-pad-saja yang
        // masih masuk akal, dan itu punya tombol wajah + d-pad lengkap.
        // Fingerprint (1 tombol wajah, tanpa d-pad) dan remote TV
        // (1 tombol wajah/center + d-pad) gugur di sini walau namanya
        // tidak dikenal.
        if (info.buttonMask >= 0) {
            const int face = popcount(info.buttonMask & 0x000F);
            const int dpad = popcount(info.buttonMask & 0x7800);
            const int total = popcount(info.buttonMask & 0xFFFF);
            if (face >= 2 && dpad >= 2 && total >= 6) {
                v.accept = true;
                v.reason = "pad d-pad saja (tombol wajah + d-pad lengkap)";
            } else {
                v.reason = "tanpa axis/hat dan tombol tidak seperti gamepad";
            }
            return v;
        }
        // Di luar Android GUID tidak membawa mask; tombol yang banyak
        // adalah satu-satunya sinyal yang tersisa.
        if (info.buttons >= 8) {
            v.accept = true;
            v.reason = "pad d-pad saja (banyak tombol, tanpa axis/hat)";
        } else {
            v.reason = "tanpa axis/hat dan tombol terlalu sedikit";
        }
        return v;
    }
    if (info.buttons == 0) {
        // Punya axis tapi tidak ada tombol sama sekali: sensor gerak.
        v.reason = "axis tanpa tombol (sensor gerak)";
        return v;
    }
    if (info.axes < 2 && info.hats < 1) {
        v.reason = "axis terlalu sedikit untuk stick gamepad";
        return v;
    }
    if (info.buttons < 4) {
        // Ambang yang sama dengan generic fallback yang sudah ada.
        v.reason = "tombol terlalu sedikit untuk gamepad";
        return v;
    }
    v.accept = true;
    v.reason = "capability seperti gamepad";
    return v;
}

}  // namespace hal::padfilter
