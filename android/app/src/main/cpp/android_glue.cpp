// Android glue: SDL_main entry, settings, logging, touch injection, rumble.
//
// The upstream game (decomp_wots2) is not forked here: SDL_main hands
// wots2_main() the extracted game-data directory as argv[1] (so the upstream
// launcher uses it directly: no desktop file picker, no re-exec), settings
// from the corner menu are applied through hal::gs::set_video /
// set_lighting / hal::spu2::set_master_volume on the game thread (the pad
// poll hook), and touch state is merged into port 0 by hal::pad::poll().
#include <SDL2/SDL.h>
#include <jni.h>
#include <android/log.h>

#include <atomic>
#include <chrono>
#include <cstdarg>
#include <cerrno>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <unistd.h>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/resource.h>
#include <sched.h>
#include <time.h>
#include <dlfcn.h>
#include <sys/syscall.h>
#include <android/api-level.h>

#include "hal/gs.h"
#include "drs_logic.h"
#include "hal/pad.h"
#include "hal/spu2.h"

// Upstream main() renamed by -Dmain=wots2_main; the macro rename drops
// main's special extern "C" linkage, so this is a plain C++ symbol.
int wots2_main(int argc, char* argv[]);

// ── Early guest-region reservation ──────────────────────────────────────────
// The game maps PS2 memory at its real addresses (RAM 0x00100000, dummy EE
// registers 0x10000000, GS registers 0x12000000, scratchpad 0x70000000).
// In 0.1 that mapping happened in guest::init(), long after the launcher,
// HWUI and the Adreno driver had grown mappings in the same process, and
// 0x10000000 was already occupied: Play exited rc=1 before the first frame.
//
// Fix, in layers (never MAP_FIXED over a live mapping — it could be the
// ART heap):
//  1. GameActivity runs in its own ":game" process (manifest), so no
//     launcher/extraction/HWUI mappings precede the game.
//  2. The regions are reserved here, in a library constructor, the moment
//     libwots2 is loaded — before SDL creates its surface/EGL context and
//     before Adreno allocates anything for the game.  MAP_FIXED_NOREPLACE
//     only: if an address is already taken we log who owns it (from
//     /proc/self/maps) and leave it alone.
//  3. guest::init() reuses these reservations; the dummy/scratchpad pages
//     are optional on Android because their only accesses are redirected
//     to native storage (app.cpp, mt_random.h, sprite_draw.cpp).  Main RAM
//     stays mandatory.
// Diagnostics are buffered (logging is not set up yet at load time) and
// flushed into wots2.log by SDL_main; they also go to logcat immediately.
namespace {

struct GuestRegion {
    unsigned base;
    unsigned size;
    const char* name;
    bool reserved;
    int err;
};
GuestRegion g_guestRegions[] = {
    {0x00100000, 0x01F00000, "main RAM", false, 0},
    {0x10000000, 0x00010000, "EE timers/INTC/DMAC", false, 0},
    {0x12000000, 0x00010000, "GS privileged registers", false, 0},
    {0x70000000, 0x00004000, "scratchpad", false, 0},
};
char g_earlyLog[16384];
size_t g_earlyLogLen = 0;

void early_log(const char* fmt, ...) {
    char line[640];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    __android_log_print(ANDROID_LOG_INFO, "WOTS2", "%s", line);
    const size_t n = strlen(line);
    if (g_earlyLogLen + n + 2 < sizeof g_earlyLog) {
        memcpy(g_earlyLog + g_earlyLogLen, line, n);
        g_earlyLogLen += n;
        g_earlyLog[g_earlyLogLen++] = '\n';
        g_earlyLog[g_earlyLogLen] = '\0';
    }
}

void log_maps_early(const char* stage) {
    FILE* f = fopen("/proc/self/maps", "r");
    if (!f) {
        early_log("[guest-maps] %s: cannot open /proc/self/maps: %s",
                  stage, strerror(errno));
        return;
    }
    struct Line { unsigned long long lo, hi; char text[320]; };
    static Line lines[1024];
    int count = 0;
    char buf[512];
    while (count < 1024 && fgets(buf, sizeof buf, f)) {
        Line& line = lines[count];
        if (sscanf(buf, "%llx-%llx", &line.lo, &line.hi) != 2)
            continue;
        buf[strcspn(buf, "\n")] = '\0';
        snprintf(line.text, sizeof line.text, "%s", buf);
        count++;
    }
    fclose(f);
    for (const GuestRegion& r : g_guestRegions) {
        const unsigned long long lo = r.base, hi = (unsigned long long)r.base + r.size;
        bool any = false;
        const Line* below = nullptr;
        const Line* above = nullptr;
        for (int i = 0; i < count; i++) {
            const Line& line = lines[i];
            if (line.lo < hi && lo < line.hi) {
                early_log("[guest-maps] %s: %s %#x-%#llx OVERLAP: %s",
                          stage, r.name, r.base, hi, line.text);
                any = true;
            } else if (line.hi <= lo && (!below || line.hi > below->hi)) {
                below = &line;
            } else if (line.lo >= hi && (!above || line.lo < above->lo)) {
                above = &line;
            }
        }
        if (!any)
            early_log("[guest-maps] %s: %s %#x-%#llx free (below: %s | above: %s)",
                      stage, r.name, r.base, hi,
                      below ? below->text : "-", above ? above->text : "-");
    }
}

void reserve_guest_regions(const char* stage) {
    bool allReserved = true;
    for (const GuestRegion& r : g_guestRegions)
        allReserved = allReserved && r.reserved;
    if (allReserved)
        return;
    log_maps_early(stage);
    for (GuestRegion& r : g_guestRegions) {
        if (r.reserved)
            continue;
        void* want = reinterpret_cast<void*>(static_cast<uintptr_t>(r.base));
        void* got = mmap(want, r.size, PROT_READ | PROT_WRITE,
                         MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE, -1, 0);
        if (got == want) {
            r.reserved = true;
            r.err = 0;
            early_log("[guest-reserve] %s: %s %#x+%#x reserved OK",
                      stage, r.name, r.base, r.size);
        } else {
            r.err = (got == MAP_FAILED) ? errno : EEXIST;
            early_log("[guest-reserve] %s: %s %#x+%#x NOT reserved: errno=%d (%s)%s",
                      stage, r.name, r.base, r.size, r.err, strerror(r.err),
                      r.base == 0x00100000
                          ? " -- main RAM is mandatory, boot will fail"
                          : " -- optional on Android, continuing without it");
            if (got != MAP_FAILED)
                munmap(got, r.size);  // hint landed elsewhere; not ours to keep
        }
    }
}

// Runs at dlopen, before JNI_OnLoad and before SDLActivity creates the
// surface/EGL context.  Plain libc only: no C++ statics from other TUs.
__attribute__((constructor(101))) void reserve_guest_regions_at_load() {
    reserve_guest_regions("library load");
}

}  // namespace

extern "C" bool wots2_android_guest_reserved(unsigned int base, unsigned int size) {
    for (const GuestRegion& r : g_guestRegions)
        if (r.base == base && r.size == size)
            return r.reserved;
    return false;
}

namespace {

struct Settings {
    float resMult = 1.0f;   // SD680 default: 1.0x = 448 lines
    int fps = 30;
    bool widescreen = true;
    bool lighting = false;  // modern lighting off by default on SD680
    int volume = 50;
    bool drs = false;     // dynamic resolution: opt-in since 0.5 (fixed is sharper)
    bool drsIndicator = true;  // Beta 3: chip saat DRS berubah (default nyala di beta)
    bool mipmap = true;   // mipmaps for 3D textures (0.5)
    bool debugNoCull = false;  // fase 1 A/B kill-switch dari settings
    bool debugNoBlendOff = false;  // Beta 2 A/B: matikan lever blend-off opaque terbukti
    bool debugNoTexBudget = false; // Beta 3 A/B: matikan budget ekspansi tekstur
    bool debugNoPresentQuad = false; // Beta 4 A/B: present blit lama, bukan quad
    int debugMapTile = 0;      // 0 = default (32), else 16/32/64
    int rumblePad = 1;         // 0 mati, 1 gamepad, 2 HP
};

std::atomic<bool> g_settingsPending{false};
std::atomic<bool> g_pauseRequested{false};  // 1.0: jeda saat pengaturan/editor
Settings g_settings;
std::atomic<bool> g_vibration{true};
std::string g_filesDir;
int g_logFd = -1;

// ── Logging: stdout/stderr -> wots2.log + logcat ───────────────────────────
void log_pump(int readFd) {
    std::string line;
    char buf[1024];
    for (;;) {
        ssize_t n = read(readFd, buf, sizeof buf);
        if (n <= 0) break;
        if (g_logFd >= 0) {
            ssize_t ignored = write(g_logFd, buf, (size_t)n);
            (void)ignored;
        }
        for (ssize_t i = 0; i < n; i++) {
            if (buf[i] == '\n') {
                if (!line.empty())
                    __android_log_print(ANDROID_LOG_INFO, "WOTS2", "%s", line.c_str());
                line.clear();
            } else if (line.size() < 900) {
                line += buf[i];
            }
        }
    }
}

void setup_logging(const std::string& filesDir) {
    const std::string path = filesDir + "/wots2.log";
    g_logFd = open(path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
    int pipeFds[2];
    if (pipe(pipeFds) != 0) return;
    dup2(pipeFds[1], STDOUT_FILENO);
    dup2(pipeFds[1], STDERR_FILENO);
    close(pipeFds[1]);
    setvbuf(stdout, nullptr, _IOLBF, 0);
    setvbuf(stderr, nullptr, _IOLBF, 0);
    std::thread(log_pump, pipeFds[0]).detach();
}

// Last words on a crash, into the log file, then die the normal way so
// Android still produces its tombstone.
void crash_handler(int sig, siginfo_t* info, void*) {
    if (g_logFd >= 0) {
        char msg[160];
        int n = snprintf(msg, sizeof msg,
                         "\n[android] FATAL signal %d (%s) fault_addr=%p\n",
                         sig, strsignal(sig), info ? info->si_addr : nullptr);
        if (n > 0) {
            ssize_t ignored = write(g_logFd, msg, (size_t)n);
            (void)ignored;
            fsync(g_logFd);
        }
    }
    signal(sig, SIG_DFL);
    raise(sig);
}

void install_crash_handler() {
    struct sigaction sa {};
    sa.sa_sigaction = crash_handler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    for (int sig : {SIGSEGV, SIGABRT, SIGBUS, SIGILL, SIGFPE})
        sigaction(sig, &sa, nullptr);
}

// ── Settings ────────────────────────────────────────────────────────────────
Settings read_settings_file(const std::string& filesDir) {
    Settings s;
    FILE* f = fopen((filesDir + "/settings.txt").c_str(), "r");
    if (!f) return s;
    char line[256];
    while (fgets(line, sizeof line, f)) {
        char key[64] = {};
        char val[64] = {};
        if (sscanf(line, "%63[^=]=%63s", key, val) != 2) continue;
        if (!strcmp(key, "res_mult")) s.resMult = (float)atof(val);
        else if (!strcmp(key, "fps")) s.fps = atoi(val);
        else if (!strcmp(key, "widescreen")) s.widescreen = atoi(val) != 0;
        else if (!strcmp(key, "lighting")) s.lighting = atoi(val) != 0;
        else if (!strcmp(key, "volume")) s.volume = atoi(val);
        else if (!strcmp(key, "vibration")) g_vibration.store(atoi(val) != 0);
        else if (!strcmp(key, "drs")) s.drs = atoi(val) != 0;
        else if (!strcmp(key, "drs_indicator")) s.drsIndicator = atoi(val) != 0;
        else if (!strcmp(key, "mipmap")) s.mipmap = atoi(val) != 0;
        else if (!strcmp(key, "debug_no_cull")) s.debugNoCull = atoi(val) != 0;
        else if (!strcmp(key, "debug_no_blendoff")) s.debugNoBlendOff = atoi(val) != 0;
        else if (!strcmp(key, "debug_no_texbudget")) s.debugNoTexBudget = atoi(val) != 0;
        else if (!strcmp(key, "debug_no_presentquad")) s.debugNoPresentQuad = atoi(val) != 0;
        else if (!strcmp(key, "debug_map_tile")) s.debugMapTile = atoi(val);
        else if (!strcmp(key, "rumble_pad")) s.rumblePad = atoi(val);
    }
    fclose(f);
    return s;
}

// ── ADPF performance hint session (0.3-claude, Claude report item 2) ──────
// APerformanceHint is API 33+; minSdk is 24, so everything is dlopen/dlsym
// from libandroid.so and a no-op (logged once) where unavailable.  The
// user's device is API 33.  One session for the game thread: logic and
// render are the same SDL_main thread (play/end_frame run there; the SDL
// audio thread is separate and deliberately not in the session, like it
// is not pinned to the big cores).  All calls happen on the game thread:
// creation/report from gs.cpp's end_frame via wots2_android_report_work,
// target updates from apply_settings_now (pad-poll frame hook).
// Reported work = logic share + play per presented picture, swap/vsync
// wait excluded (see gs.cpp).  Target follows the FPS setting:
// 33.3 ms at 30, 16.7 ms at 60 interpolation.
struct APerformanceHintManager;
struct APerformanceHintSession;
using PerfGetManager = APerformanceHintManager* (*)();
using PerfCreateSession = APerformanceHintSession* (*)(APerformanceHintManager*,
                                                       const int32_t*, size_t, int64_t);
using PerfUpdateTarget = int (*)(APerformanceHintSession*, int64_t);
using PerfReport = int (*)(APerformanceHintSession*, int64_t);
using PerfClose = void (*)(APerformanceHintSession*);
using PerfPreferredRate = int64_t (*)(APerformanceHintManager*);

APerformanceHintSession* g_perfSession = nullptr;
PerfUpdateTarget g_perfUpdate = nullptr;
PerfReport g_perfReport = nullptr;
PerfClose g_perfClose = nullptr;
int g_perfState = 0;              // 0 untried, 1 session live, -1 unavailable
int64_t g_perfTargetNs = 33333333;
bool g_perfReportErrorLogged = false;

void perf_hint_close();
void perf_hint_set_target(int fps) {
    const int64_t target = fps >= 60 ? 16666667 : 33333333;
    if (target == g_perfTargetNs)
        return;
    g_perfTargetNs = target;
    if (g_perfSession && g_perfUpdate) {
        const int rc = g_perfUpdate(g_perfSession, target);
        printf("[android] perf hint: target updated to %.1f ms (rc=%d)\n",
               target / 1.0e6, rc);
        fflush(stdout);
    } else if (g_perfSession && !g_perfUpdate) {
        // No updateTargetWorkDuration on this libandroid: close and let
        // the next report recreate the session at the new target.
        printf("[android] perf hint: no updateTarget symbol; session will "
               "recreate at %.1f ms\n", target / 1.0e6);
        fflush(stdout);
        perf_hint_close();
    }
}

void perf_hint_close() {
    if (g_perfSession && g_perfClose) {
        g_perfClose(g_perfSession);
        g_perfSession = nullptr;
        g_perfState = 0;
        printf("[android] perf hint: session closed\n");
        fflush(stdout);
    }
}

}  // namespace

extern "C" void wots2_android_report_work(double workMs) {
    if (g_perfState < 0)
        return;
    if (g_perfState == 0) {
        g_perfState = -1;   // until proven live below; log once either way
        void* lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        auto sym = [&](const char* name) {
            return lib ? dlsym(lib, name) : nullptr;
        };
        auto getManager = (PerfGetManager)sym("APerformanceHint_getManager");
        auto create = (PerfCreateSession)sym("APerformanceHint_createSession");
        g_perfUpdate = (PerfUpdateTarget)sym("APerformanceHint_updateTargetWorkDuration");
        g_perfReport = (PerfReport)sym("APerformanceHint_reportActualWorkDuration");
        g_perfClose = (PerfClose)sym("APerformanceHint_closeSession");
        auto preferred = (PerfPreferredRate)sym("APerformanceHint_getPreferredUpdateRateNanos");
        // 0.4: every symbol is optional on its own.  0.3-claude required
        // ALL of them before even trying createSession, so one absent
        // symbol (or a vendor libandroid that stubs one) silently killed
        // ADPF with a log that named neither the symbol nor the step.
        // Required to run a session: getManager + createSession +
        // reportActualWorkDuration + closeSession.  updateTarget and
        // getPreferredUpdateRate are nice-to-have (target changes then
        // recreate the session, see perf_hint_set_target).
        APerformanceHintManager* manager = getManager ? getManager() : nullptr;
        const int32_t tid = (int32_t)syscall(SYS_gettid);
        const bool canCreate = manager && create && g_perfReport && g_perfClose;
        if (canCreate)
            g_perfSession = create(manager, &tid, 1, g_perfTargetNs);
        if (canCreate && !g_perfSession) {
            // The HAL itself refused (this is what MIUI's own
            // "perf_hint: Session creation failed" noise hints at on this
            // device).  One retry with a 0 target (session without the
            // work-duration API) distinguishes "no ADPF on this HAL" from
            // "target rejected"; if that also fails, ADPF is genuinely
            // unavailable here and the log says so exactly.
            printf("[android] perf hint: createSession(target %.1f ms) returned null "
                   "(preferred rate %lld ns); retrying with target 0\n",
                   g_perfTargetNs / 1.0e6,
                   preferred && manager ? (long long)preferred(manager) : -1LL);
            g_perfSession = create(manager, &tid, 1, 0);
            if (g_perfSession)
                printf("[android] perf hint: session created with target 0 "
                       "(work-duration target rejected by HAL)\n");
        }
        if (g_perfSession) {
            g_perfState = 1;
            printf("[android] perf hint: session created (ADPF, api %d, game tid %d, "
                   "target %.1f ms, preferred update rate %lld ns)\n",
                   android_get_device_api_level(), tid, g_perfTargetNs / 1.0e6,
                   preferred && manager ? (long long)preferred(manager) : -1LL);
        } else {
            printf("[android] perf hint: unavailable (api %d, libandroid %s, "
                   "getManager %s, manager %s, createSession %s, "
                   "updateTarget %s, report %s, close %s, preferredRate %s, "
                   "session %s) -- continuing without ADPF\n",
                   android_get_device_api_level(), lib ? "loaded" : dlerror(),
                   getManager ? "ok" : "missing", manager ? "ok" : "null",
                   create ? "ok" : "missing",
                   g_perfUpdate ? "ok" : "missing",
                   g_perfReport ? "ok" : "missing",
                   g_perfClose ? "ok" : "missing",
                   preferred ? "ok" : "missing",
                   canCreate ? "createSession returned null (HAL refused)"
                             : "not attempted (symbol above missing)");
        }
        fflush(stdout);
        if (!g_perfSession)
            return;
    }
    int64_t workNs = (int64_t)(workMs * 1.0e6);
    if (workNs < 1)
        workNs = 1;
    const int rc = g_perfReport(g_perfSession, workNs);
    if (rc != 0 && !g_perfReportErrorLogged) {
        g_perfReportErrorLogged = true;
        printf("[android] perf hint: reportActualWorkDuration rc=%d (logged once)\n", rc);
        fflush(stdout);
    }
}

namespace {

// Dynamic resolution cepat (Beta 3, rancangan §3): state machine murni di
// drs_logic.h (host-tested), keputusan+apply di awal end_frame lewat hook
// gs — bukan lagi di pad poll tengah recording.  Tangga halus keputusan
// user 1.0/1.10/1.15/1.25/1.5/1.75/2.0, floor 1.0, ceiling pilihan user,
// opt-in.  Turun sustained 0.3 dtk, darurat dua langkah, naik sabar 4 dtk
// + prediksi rasio piksel.
drs::State g_drs;
bool g_drsInit = false;
double now_ms() {
    // Same clock as gs stats_now() so mapChangedMs comparisons line up.
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}
void drs_indicator(float mult);  // defined with the rumble JNI below

void apply_settings_now(const Settings& s) {
    perf_hint_set_target(s.fps);
    hal::gs::Video v = hal::gs::video();
    // Ceiling selalu di-snap ke tangga baru (0.75 lama -> 1.0, 2.5 -> 2.0,
    // 1.25 user tetap 1.25); DRS hanya boleh di bawah ceiling.
    float mult = drs::kSteps[drs::snap_index(s.resMult)];
    if (s.drs && g_drsInit)
        mult = g_drs.eff_mult();
    v.height = (int)lroundf(448.0f * mult);
    v.aspect = s.widescreen ? -1.0f : 0.0f;  // -1: the window's shape
    v.hudEdges = s.widescreen;
    v.fps = s.fps >= 60 ? 60 : 0;            // 0: the game's own 30
    v.vsync = true;
    v.fullscreen = false;
    v.windowWidth = 0;
    v.windowHeight = 0;
    hal::gs::set_video(v);

    hal::gs::Lighting l;  // all off: the PS2 picture
    if (s.lighting) {
        // A light version of the upstream lighting mod, sized for Adreno 610.
        l.shadows = true;
        l.mapShadows = false;
        l.shadowSize = 1024;
        l.shadowStrength = 0.55f;
        l.modelShadow = 0.475f;
        l.groundLight = 1.0f;
        l.ao = true;
        l.aoStrength = 1.0f;
        l.lanterns = true;
        l.lanternStrength = 0.8f;
        l.bloom = 0.35f;
        l.bloomThreshold = 0.915f;
        l.grade = true;
        l.weather = 1;  // always clear
    }
    hal::gs::set_lighting(l);
    hal::gs::set_mipmap(s.mipmap);
    hal::gs::set_blend_off(!s.debugNoBlendOff);
    hal::gs::set_present_quad(!s.debugNoPresentQuad);
    hal::spu2::set_master_volume(s.volume / 100.0f);
    hal::pad::set_rumble_mode(s.rumblePad);
    printf("[android] settings applied: %.2fx (%d lines) fps=%d widescreen=%d lighting=%d volume=%d drs=%d mip=%d\n",
           mult, v.height, s.fps, (int)s.widescreen, (int)s.lighting, s.volume,
           (int)s.drs, (int)s.mipmap);
    if (s.drs && mult <= 1.01f)
        printf("[drs] peringatan: ceiling 1.0x, DRS tidak punya ruang turun\n");
    fflush(stdout);
}

// Pin the game thread to the performance cores (SD680: 4x Cortex-A73
// @2.4 GHz = cpu4-7, plus 4x Cortex-A53; pinning to all four A73s is
// correct — core= spread across 4,5,6,7 in [stats] is the mask working).
// Detected from cpuinfo_max_freq, not hardcoded; audio/IO threads were
// created before the first pad poll and stay on the little cores.
void pin_game_thread_once() {
    static bool done = false;
    if (done)
        return;
    done = true;
    long freq[64] = {};
    long best = 0;
    int cpus = 0;
    for (int i = 0; i < 64; i++) {
        char path[128];
        snprintf(path, sizeof path,
                 "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
        FILE* f = fopen(path, "r");
        if (!f)
            break;
        if (fscanf(f, "%ld", &freq[i]) != 1)
            freq[i] = 0;
        fclose(f);
        cpus = i + 1;
        if (freq[i] > best)
            best = freq[i];
    }
    if (cpus == 0 || best == 0) {
        printf("[android] core pinning: no cpufreq info, leaving affinity\n");
        return;
    }
    cpu_set_t set;
    CPU_ZERO(&set);
    char list[128] = {};
    size_t at = 0;
    int topCore = -1;
    for (int i = 0; i < cpus; i++)
        if (freq[i] == best) {
            CPU_SET(i, &set);
            topCore = i;
            at += (size_t)snprintf(list + at, sizeof list - at, "%s%d", at ? "," : "", i);
        }
    // Verified, not assumed (0.3-claude, Claude report item 3): this runs
    // on the game thread at the first pad poll — during the first frame's
    // logic, before the first end_frame/play — and after SDL audio/GL
    // threads already exist, so they do not inherit the mask.  Pinning
    // earlier (SDL_main entry) would pin every thread created afterwards,
    // audio included.  If the full big-core mask is refused (cpuset),
    // fall back to the single top core, then read the mask back and log
    // what actually stuck; [stats] core= proves it per window.
    int rc = sched_setaffinity(0, sizeof set, &set);
    const int firstErrno = rc ? errno : 0;
    bool fellBack = false;
    if (rc != 0 && topCore >= 0) {
        cpu_set_t one;
        CPU_ZERO(&one);
        CPU_SET(topCore, &one);
        if (sched_setaffinity(0, sizeof one, &one) == 0) {
            rc = 0;
            fellBack = true;
        }
    }
    cpu_set_t got;
    CPU_ZERO(&got);
    char gotList[128] = {};
    size_t gat = 0;
    if (sched_getaffinity(0, sizeof got, &got) == 0)
        for (int i = 0; i < cpus; i++)
            if (CPU_ISSET(i, &got))
                gat += (size_t)snprintf(gotList + gat, sizeof gotList - gat,
                                        "%s%d", gat ? "," : "", i);
    const int prio = setpriority(PRIO_PROCESS, 0, -4);
    printf("[android] core pinning: game thread (tid %d) -> cpu %s (%ld kHz, %d cpus), "
           "affinity rc=%d errno=%d%s, mask now %s, running on cpu %d, "
           "setpriority rc=%d\n",
           (int)syscall(SYS_gettid), list, best, cpus, rc, firstErrno,
           fellBack ? " (fell back to single top core)" : "",
           gotList[0] ? gotList : "?", sched_getcpu(), prio);
    fflush(stdout);
}

// Pad poll hook: only core pinning now.  Settings + DRS moved to the
// end_frame-begin hook (Beta 3) so GL work never lands mid-recording.
void frame_hook() {
    pin_game_thread_once();
}

// Awal end_frame(), sebelum size_frame(): terapkan settings pending,
// lalu satu tick DRS dari angka frame terakhir yang selesai.
void frame_begin_hook() {
    // 1.0 jeda pengaturan: berhenti di batas frame ini (logic frame ini
    // sudah selesai, gambarnya belum dipresent) sampai panel/editor
    // ditutup. Audio device ikut jeda jadi BGM/SE tidak jalan sendiri;
    // input dibaca state-based oleh pad poll, dan antrean event tombol
    // dibuang saat lanjut supaya tekanan selama jeda tidak meledak.
    // end_frame sendiri mengoreksi t0 setelah jeda panjang (tidak ada
    // catch-up burst), dan DRS diberi grace 1 dtk supaya interval jeda
    // tidak terbaca frame drop.
    if (g_pauseRequested.load()) {
        const double pauseStart = now_ms();
        hal::spu2::set_paused(true);
        printf("[pause] game jeda (pengaturan/editor terbuka)\n");
        fflush(stdout);
        while (g_pauseRequested.load())
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
        hal::spu2::set_paused(false);
        SDL_FlushEvent(SDL_KEYDOWN);
        SDL_FlushEvent(SDL_KEYUP);
        SDL_FlushEvent(SDL_CONTROLLERBUTTONDOWN);
        SDL_FlushEvent(SDL_CONTROLLERBUTTONUP);
        SDL_FlushEvent(SDL_JOYBUTTONDOWN);
        SDL_FlushEvent(SDL_JOYBUTTONUP);
        if (g_drsInit) {
            g_drs.graceUntilMs = now_ms() + 1000.0;
            g_drs.highSinceMs = 0;
            g_drs.lowSinceMs = 0;
        }
        printf("[pause] game lanjut setelah %.1f dtk\n",
               (now_ms() - pauseStart) / 1000.0);
        fflush(stdout);
    }
    const double now = now_ms();
    if (g_settingsPending.exchange(false)) {
        g_drs.reset(g_settings.resMult, now);
        g_drsInit = true;
        apply_settings_now(g_settings);
        return;
    }
    if (!g_settings.drs || !g_drsInit)
        return;
    const hal::gs::FramePerf fp = hal::gs::frame_perf();
    // Ganti map: grace 1 dtk (hitch load bukan alasan turun resolusi).
    static double lastMapChange = 0;
    if (fp.mapChangedMs != lastMapChange) {
        lastMapChange = fp.mapChangedMs;
        if (fp.mapChangedMs > 0 && g_drs.graceUntilMs < fp.mapChangedMs + 1000.0)
            g_drs.graceUntilMs = fp.mapChangedMs + 1000.0;
    }
    // Gate gameplay diperluas: setelah fx batching api 460 partikel
    // terbaca ~1 draw, jadi cmds/verts/fxCmds ikut dihitung.
    const bool gameplay = fp.draws >= 300 || fp.cmds >= 300 ||
                          fp.verts >= 30000 || fp.fxCmds >= 50;
    const double budget = g_settings.fps >= 60 ? 1000.0 / 60.0 : 1000.0 / 30.0;
    const float before = g_drs.eff_mult();
    const int moved = drs::update(g_drs, now, fp.gpuEmaFastMs, fp.frameMs,
                                  fp.gpuMs, gameplay, fp.logicMs, budget);
    if (moved != 0) {
        printf("[drs] %.2fx -> %.2fx (%+d langkah) emaFast=%.1fms gpu=%.1fms "
               "frame=%.1fms draws=%d cmds=%d verts=%d fx=%d logic=%.1fms "
               "ceiling=%.2fx budget=%.1fms\n",
               before, g_drs.eff_mult(), moved, fp.gpuEmaFastMs, fp.gpuMs,
               fp.frameMs, fp.draws, fp.cmds, fp.verts, fp.fxCmds,
               fp.logicMs, g_drs.ceil_mult(), budget);
        fflush(stdout);
        apply_settings_now(g_settings);
        if (g_settings.drsIndicator)
            drs_indicator(g_drs.eff_mult());
    }
}

// ── Rumble: game -> phone vibrator (via Java) ──────────────────────────────
JavaVM* g_vm = nullptr;
jclass g_bridgeClass = nullptr;
jmethodID g_onRumble = nullptr;
jmethodID g_onDrsIndicator = nullptr;

}  // namespace

namespace {
void drs_indicator(float mult) {
    if (!g_vm || !g_onDrsIndicator) return;
    JNIEnv* env = nullptr;
    bool attached = false;
    if (g_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
        if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
        attached = true;
    }
    env->CallStaticVoidMethod(g_bridgeClass, g_onDrsIndicator, (jfloat)mult);
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (attached) g_vm->DetachCurrentThread();
}
}  // namespace

extern "C" void wots2_android_rumble(bool small, int big) {
    if (!g_vibration.load() || !g_vm || !g_onRumble) return;
    // The game sends this every frame; only forward changes / refreshes.
    static int lastKey = -1;
    static struct timespec lastSent {};
    const int key = (small ? 256 : 0) + big;
    struct timespec now {};
    clock_gettime(CLOCK_MONOTONIC, &now);
    const long ms = (now.tv_sec - lastSent.tv_sec) * 1000 +
                    (now.tv_nsec - lastSent.tv_nsec) / 1000000;
    if (key == lastKey && (key == 0 || ms < 200)) return;
    lastKey = key;
    lastSent = now;

    JNIEnv* env = nullptr;
    bool attached = false;
    if (g_vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK) {
        if (g_vm->AttachCurrentThread(&env, nullptr) != JNI_OK) return;
        attached = true;
    }
    env->CallStaticVoidMethod(g_bridgeClass, g_onRumble,
                              small ? JNI_TRUE : JNI_FALSE, (jint)big);
    if (env->ExceptionCheck()) env->ExceptionClear();
    if (attached) g_vm->DetachCurrentThread();
}

extern "C" JNIEXPORT jint JNICALL JNI_OnLoad(JavaVM* vm, void*) {
    // Second chance for any region the constructor could not take (the
    // constructor normally already did this; a no-op when all reserved).
    reserve_guest_regions("JNI_OnLoad");
    g_vm = vm;
    JNIEnv* env = nullptr;
    if (vm->GetEnv(reinterpret_cast<void**>(&env), JNI_VERSION_1_6) != JNI_OK)
        return JNI_ERR;
    jclass cls = env->FindClass("com/zuher/wots2/NativeBridge");
    if (cls) {
        g_bridgeClass = (jclass)env->NewGlobalRef(cls);
        g_onRumble = env->GetStaticMethodID(cls, "onRumble", "(ZI)V");
        g_onDrsIndicator = env->GetStaticMethodID(cls, "onDrsIndicator", "(F)V");
    }
    return JNI_VERSION_1_6;
}

extern "C" {

// com.zuher.wots2.NativeBridge
JNIEXPORT void JNICALL
Java_com_zuher_wots2_NativeBridge_nativeSetTouch(JNIEnv*, jclass, jint mask,
                                                 jint lx, jint ly, jint rx, jint ry) {
    hal::pad::set_touch((u16)mask, (u8)lx, (u8)ly, (u8)rx, (u8)ry);
}

JNIEXPORT void JNICALL
Java_com_zuher_wots2_NativeBridge_nativeApplySettings(JNIEnv*, jclass, jfloat resMult,
                                                      jint fps, jboolean widescreen,
                                                      jboolean lighting, jint volume,
                                                      jboolean vibration, jboolean drs,
                                                      jboolean mipmap, jboolean drsIndicator,
                                                      jboolean debugNoCull, jint debugMapTile, jint rumblePad) {
    g_settings.resMult = resMult;
    g_settings.fps = fps;
    g_settings.widescreen = widescreen == JNI_TRUE;
    g_settings.lighting = lighting == JNI_TRUE;
    g_settings.volume = volume;
    g_vibration.store(vibration == JNI_TRUE);
    g_settings.drs = drs == JNI_TRUE;
    g_settings.mipmap = mipmap == JNI_TRUE;
    g_settings.drsIndicator = drsIndicator == JNI_TRUE;
    g_settings.debugNoCull = debugNoCull == JNI_TRUE;
    g_settings.debugMapTile = debugMapTile;
    g_settings.rumblePad = rumblePad;
    g_settingsPending.store(true);
}

JNIEXPORT jint JNICALL
Java_com_zuher_wots2_NativeBridge_nativeFrameCount(JNIEnv*, jclass) {
    return (jint)hal::gs::frame_count();
}

JNIEXPORT void JNICALL
Java_com_zuher_wots2_NativeBridge_nativeSetPaused(JNIEnv*, jclass, jboolean paused) {
    g_pauseRequested.store(paused == JNI_TRUE);
}

}  // extern "C"

// SDLActivity entry point.  argv[1] = extracted game data dir,
// argv[2] = app files dir (settings, log, saves live there).
extern "C" int SDL_main(int argc, char* argv[]) {
    std::string dataDir = argc > 1 ? argv[1] : "";
    g_filesDir = argc > 2 ? argv[2] : dataDir;

    setup_logging(g_filesDir);
    install_crash_handler();

    time_t t = time(nullptr);
    char when[64] = {};
    strftime(when, sizeof when, "%Y-%m-%d %H:%M:%S", localtime(&t));
    printf("\n===== WOTS2 Android Beta 5 start %s =====\n", when);
    printf("[android] data=%s files=%s\n", dataDir.c_str(), g_filesDir.c_str());
    // Guest-region reservation diagnostics from library load (see above):
    // which guest addresses were free/occupied, and by what.
    if (g_earlyLogLen > 0)
        printf("[android] early guest reservation log:\n%s", g_earlyLog);
    fflush(stdout);

    g_settings = read_settings_file(g_filesDir);
    printf("[android] settings: %.2fx fps=%d widescreen=%d lighting=%d volume=%d vibration=%d drs=%d mip=%d\n",
           g_settings.resMult, g_settings.fps, (int)g_settings.widescreen,
           (int)g_settings.lighting, g_settings.volume, (int)g_vibration.load(),
           (int)g_settings.drs, (int)g_settings.mipmap);

    // Upstream knobs: no dlopen'd mods on Android (settings are applied
    // directly), movies skipped (no decoder in this build), saves in the
    // app files dir, starting volume from settings.
    // Beta 5 GC audit: the game never reads the accelerometer; stop SDL
    // from exposing it as a joystick (the Java side no longer registers
    // the sensor either).  Must precede SDL_Init.
    setenv("SDL_HINT_ACCELEROMETER_AS_JOYSTICK", "0", 1);
    setenv("WOTS2_MODS", "0", 1);
    setenv("WOTS2_MOVIES", "0", 1);
    setenv("WOTS2_CARD", (g_filesDir + "/wots2_card").c_str(), 1);
    char vol[16];
    snprintf(vol, sizeof vol, "%d", g_settings.volume);
    setenv("WOTS2_VOLUME", vol, 1);
    if (chdir(g_filesDir.c_str()) != 0)
        printf("[android] chdir(%s) failed: %s\n", g_filesDir.c_str(), strerror(errno));

    // Fase 1 A/B kill-switch dari settings (env dibaca sekali oleh
    // gs/model, jadi berlaku sejak game start berikutnya).
    if (g_settings.debugNoCull) {
        setenv("WOTS2_NO_CULL", "1", 1);
        printf("[android] debug A/B: WOTS2_NO_CULL=1\n");
    }
    if (g_settings.debugNoTexBudget) {
        setenv("WOTS2_NO_TEX_BUDGET", "1", 1);
        printf("[android] debug A/B: WOTS2_NO_TEX_BUDGET=1\n");
    }
    if (g_settings.debugMapTile > 0) {
        char tile[16];
        snprintf(tile, sizeof tile, "%d", g_settings.debugMapTile);
        setenv("WOTS2_MAP_TILE", tile, 1);
        printf("[android] debug A/B: WOTS2_MAP_TILE=%s\n", tile);
    }
    hal::pad::set_android_frame_hook(frame_hook);
    hal::gs::set_frame_begin_hook(frame_begin_hook);
    g_settingsPending.store(true);  // applied at the first end_frame

    char* gameArgv[3] = {argv[0], const_cast<char*>(dataDir.c_str()), nullptr};
    const int rc = wots2_main(2, gameArgv);
    perf_hint_close();
    printf("[android] game exited rc=%d\n", rc);
    fflush(stdout);
    return rc;
}
