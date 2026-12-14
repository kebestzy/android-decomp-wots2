// Host test untuk saringan gamepad (hal/pad_filter.h, Beta 2).
// Build: g++ -std=c++17 -I decomp_wots2/include tools/test_pad_filter.cpp -o /tmp/test_pad_filter
//
// Contoh capability diambil dari GUID log Beta 1 user
// (logs/user-beta1-log.txt): 4 byte terakhir GUID Android SDL adalah
// button_mask + axis_mask little-endian.
//   uinput-fpc          0500dc75660600008808000001000000 -> mask 0x0001/0x0000
//   Xbox One S (GameSir) 050060405e040000e0020000ff7f3f00 -> mask 0x7fff/0x003f
#include "hal/pad_filter.h"

#include <cstdio>

static int failures = 0;
#define CHECK(cond, name) do { \
    if (!(cond)) { printf("FAIL %s\n", name); failures++; } \
    else printf("ok   %s\n", name); \
} while (0)

using hal::padfilter::Info;
using hal::padfilter::classify;

static void expect(const Info& info, bool accept, const char* name) {
    const auto v = classify(info);
    printf("     %-28s -> %s (%s%s%s)\n", info.name,
           v.accept ? "TERIMA" : "TOLAK ", v.reason,
           v.token[0] ? ", token=" : "", v.token);
    CHECK(v.accept == accept, name);
}

int main() {
    // ── Yang harus ditolak ──────────────────────────────────────────────
    // Bug aslinya: 1 tombol (DPAD_CENTER), 0 axis, 0 hat.
    expect({"uinput-fpc", 1, 0, 0, 0x0001, 0x0000}, false,
           "uinput-fpc ditolak");
    // Nama fingerprint lain, capability dibuat seolah pad supaya yang
    // bekerja benar-benar saringan nama, bukan capability.
    expect({"Goodix Fingerprint", 15, 6, 0, 0x7fff, 0x003f}, false,
           "fingerprint vendor lain ditolak dari nama");
    expect({"uinput-goodix", 15, 6, 0, 0x7fff, 0x003f}, false,
           "uinput-* ditolak dari nama");
    // Sensor gerak SDL: 3 axis, 0 tombol.
    expect({"Android Accelerometer", 0, 3, 0, 0, 0}, false,
           "accelerometer ditolak");
    expect({"Motion Sensor", 0, 3, 0, -1, -1}, false,
           "sensor generik ditolak");
    // Keyboard: nama, dan juga capability bila namanya tidak dikenal.
    expect({"Bluetooth Keyboard", 15, 0, 0, 0x7c01, 0}, false,
           "keyboard bluetooth ditolak");
    expect({"Virtual Keyboard", 1, 0, 0, 0x0001, 0}, false,
           "keyboard virtual ditolak");
    expect({"Logitech K380", 15, 0, 0, 0x7c01, 0}, false,
           "keyboard nama netral ditolak dari capability");
    expect({"USB Mouse", 5, 2, 0, -1, -1}, false,
           "mouse ditolak");
    // Remote TV: center + d-pad + back/menu, tanpa axis.  SDL memang
    // sengaja menerimanya sebagai joystick (hint TV remote), game ini
    // tidak boleh memberinya port.
    expect({"Android TV Remote", 15, 0, 0, 0x7c51, 0}, false,
           "remote TV ditolak dari capability");
    // Device misterius 1 axis 2 tombol: bukan pad.
    expect({"USB Receiver", 2, 1, 0, -1, -1}, false,
           "receiver 1 axis ditolak");

    // ── Yang harus diterima ─────────────────────────────────────────────
    // GameSir user: mapping Xbox One S ada di DB SDL, jadi begitu lolos
    // saringan ia langsung jalan di port 0 tanpa remap.
    expect({"Xbox One S Controller", 15, 6, 0, 0x7fff, 0x003f}, true,
           "Xbox One S (GameSir) diterima");
    // DualShock 4 di Android: "Wireless Controller", 6 axis.
    expect({"Wireless Controller", 17, 6, 0, 0x7fff, 0x003f}, true,
           "DualShock diterima");
    expect({"Sony Interactive Entertainment Wireless Controller",
            17, 6, 0, 0x7fff, 0x003f}, true,
           "DualSense diterima");
    // Pad generik murah tanpa mapping DB: capability saja yang bicara,
    // generic fallback positional yang sudah ada yang menanganinya.
    expect({"Bluetooth Gamepad", 13, 4, 0, 0x3fff, 0x000f}, true,
           "pad generik bluetooth diterima");
    expect({"USB Gamepad", 12, 4, 1, -1, -1}, true,
           "pad generik USB diterima");
    expect({"GameSir-T4 Pro", 15, 6, 0, 0x7fff, 0x003f}, true,
           "GameSir nama asli diterima");
    // Pad retro d-pad saja (tanpa stick): wajah + d-pad lengkap.
    expect({"8BitDo Zero 2 gamepad", 15, 0, 0, 0x7f3f, 0}, true,
           "pad retro d-pad saja diterima");
    // Satu stick + tombol cukup (pad mini).
    expect({"Mini Pad", 6, 2, 0, 0x003f, 0x0003}, true,
           "pad satu stick diterima");
    // Nama kosong: capability yang memutuskan.
    expect({"", 15, 6, 0, 0x7fff, 0x003f}, true,
           "nama kosong capability pad diterima");

    printf(failures ? "FAILURES %d\n" : "ALL PASS\n", failures);
    return failures ? 1 : 0;
}
