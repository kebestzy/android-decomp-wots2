// Host test for the Beta 1 fast-DRS state machine (drs_logic.h).
// Build: g++ -std=c++17 -I android/app/src/main/cpp tools/test_drs.cpp -o /tmp/test_drs
#include "drs_logic.h"

#include <cstdio>

static int failures = 0;
#define CHECK(cond, name) do { \
    if (!(cond)) { printf("FAIL %s\n", name); failures++; } \
    else printf("ok   %s\n", name); \
} while (0)

// Feed `frames` ticks at 33.3ms spacing starting at t; returns last action
// and advances t.  frameMs/gpu follow ema unless overridden.
static int feed(drs::State& st, double& t, int frames, double ema,
                bool gameplay = true, double logic = 5.0, double budget = 33.333) {
    int action = 0;
    for (int i = 0; i < frames; i++) {
        t += budget;
        int a = drs::update(st, t, ema, budget, ema, gameplay, logic, budget);
        if (a != 0) action = a;
    }
    return action;
}

int main() {
    using namespace drs;
    CHECK(snap_index(1.25f) == 3, "snap 1.25 tetap 1.25");
    CHECK(snap_index(0.75f) == 0, "snap 0.75 -> 1.0 (floor)");
    CHECK(snap_index(2.5f) == 6, "snap 2.5 -> 2.0");
    CHECK(snap_index(1.1f) == 1, "snap 1.1");

    // Turun cepat: EMA 34 sustained 0.3 dtk -> satu langkah 1.25->1.15.
    {
        State st; st.reset(1.25f, 0);
        double t = 1000;  // grace lewat
        int a = feed(st, t, 20, 34.0);
        CHECK(a == -1 && st.effIdx == 2, "turun satu langkah cepat");
        // Cooldown: langsung sesudahnya tidak turun lagi walau masih berat.
        int a2 = feed(st, t, 10, 34.0);
        CHECK(a2 == 0 && st.effIdx == 2, "cooldown turun menahan");
        // Setelah cooldown + sustained, turun lagi.
        int a3 = feed(st, t, 40, 34.0);
        CHECK(a3 == -1 && st.effIdx == 1, "turun lagi setelah cooldown");
    }
    // Darurat: EMA 60 (api hatake) -> dua langkah.
    {
        State st; st.reset(1.25f, 0);
        double t = 1000;
        int a = feed(st, t, 30, 60.0);
        CHECK(a == -2 && st.effIdx == 1, "darurat dua langkah");
    }
    // Floor: tidak pernah di bawah 1.0.
    {
        State st; st.reset(1.10f, 0);
        double t = 1000;
        feed(st, t, 200, 60.0);
        CHECK(st.effIdx == 0, "floor 1.0 tidak ditembus");
    }
    // Naik sabar + prediktif: di 1.15 EMA 20 -> prediksi 1.25: 20*1.18=23.6<28 ok,
    // tapi hanya setelah sustained 4 dtk + cooldown naik 5 dtk.
    {
        State st; st.reset(1.25f, 0);
        st.effIdx = 2; st.lastChangeMs = 0; st.graceUntilMs = 0;
        double t = 0;
        int early = feed(st, t, 60, 20.0);   // ~2 dtk: belum
        CHECK(early == 0 && st.effIdx == 2, "naik tidak terburu-buru");
        int a = feed(st, t, 200, 20.0);
        CHECK(a == 1 && st.effIdx == 3, "naik setelah sustained+cooldown");
    }
    // Anti-osilasi: di 1.10 EMA 24 (di atas ambang naik 23) tidak naik;
    // EMA 22.5 prediksi ke 1.15 = 24.6 <28 boleh, tapi ke 1.25 dari 1.15
    // EMA 24.5 prediksi 29 >28 ditolak walau sustained lama.
    {
        State st; st.reset(1.25f, 0);
        st.effIdx = 2; st.lastChangeMs = -100000; st.graceUntilMs = 0;
        double t = 0;
        int a = feed(st, t, 400, 24.5);
        CHECK(a == 0 && st.effIdx == 2, "prediksi menolak naik osilasi");
    }
    // Grace + hitch logic + bukan gameplay: tidak ada keputusan.
    {
        State st; st.reset(1.25f, 0);  // grace 1 dtk
        double t = 0;
        int a = feed(st, t, 20, 60.0);
        CHECK(a == 0 && st.effIdx == 3, "grace menahan keputusan");
        State st2; st2.reset(1.25f, 0); st2.graceUntilMs = 0;
        double t2 = 0;
        int b = feed(st2, t2, 30, 60.0, true, 90.0);  // logic hitch
        CHECK(b == 0, "hitch logic bukan alasan turun");
        State st3; st3.reset(1.25f, 0); st3.graceUntilMs = 0;
        double t3 = 0;
        int c = feed(st3, t3, 30, 60.0, false);       // menu
        CHECK(c == 0, "menu tidak memicu DRS");
    }
    // Missed-deadline: EMA gpu rendah tapi frame interval 45ms terus
    // (>=3 dari 5 miss) -> turun.
    {
        State st; st.reset(1.25f, 0); st.graceUntilMs = 0; st.lastChangeMs = -10000;
        double t = 0; int a = 0;
        for (int i = 0; i < 30; i++) {
            t += 45.0;
            int r = update(st, t, 20.0, 45.0, 20.0, true, 5.0, 33.333);
            if (r) a = r;
        }
        CHECK(a == -1, "missed-deadline memicu turun");
    }
    printf(failures ? "FAILURES %d\n" : "ALL PASS\n", failures);
    return failures ? 1 : 0;
}
