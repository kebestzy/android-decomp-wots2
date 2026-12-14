// Fast DRS state machine (Beta 1, WOTS_STABLE_RANCANGAN.md §3).
// Pure logic, no Android/GL deps, so tools/test_drs.cpp can host-test it.
//
// Prinsip: turun cepat, naik sabar dan prediktif.  Tangga halus keputusan
// user: 1.0 / 1.10 / 1.15 / 1.25 / 1.5 / 1.75 / 2.0, sama di UI dan DRS.
// Floor 1.0x (di bawah itu burik), ceiling = pilihan user.
#pragma once

#include <cmath>

namespace drs {

inline constexpr float kSteps[] = {1.0f, 1.10f, 1.15f, 1.25f, 1.5f, 1.75f, 2.0f};
inline constexpr int kStepCount = 7;

// Nearest ladder step (setting lama 0.75 -> 1.0, 2.5 -> 2.0, 1.25 tetap).
inline int snap_index(float mult) {
    int best = 0;
    for (int i = 1; i < kStepCount; i++)
        if (std::fabs(kSteps[i] - mult) < std::fabs(kSteps[best] - mult))
            best = i;
    return best;
}

struct State {
    int ceilIdx = 0;
    int effIdx = 0;
    double lastChangeMs = -1e18;
    double highSinceMs = 0;   // 0 = not currently over budget
    double lowSinceMs = 0;    // 0 = not currently with headroom
    double graceUntilMs = 0;  // no decisions before this (map/settings)
    int missRing[5] = {};
    int missPos = 0;
    int missFilled = 0;

    void reset(float ceilingMult, double nowMs) {
        ceilIdx = snap_index(ceilingMult);
        effIdx = ceilIdx;
        lastChangeMs = nowMs;
        highSinceMs = lowSinceMs = 0;
        graceUntilMs = nowMs + 1000.0;
        missPos = missFilled = 0;
        for (int& m : missRing) m = 0;
    }
    float eff_mult() const { return kSteps[effIdx]; }
    float ceil_mult() const { return kSteps[ceilIdx]; }
};

// One decision tick per frame (called at end_frame begin with the last
// completed frame's numbers).  Returns steps moved: -2/-1 down, +1 up, 0
// hold.  budgetMs = 1000/fps target (33.3 at 30, 16.7 at 60 interp).
inline int update(State& st, double nowMs, double emaFastMs, double frameMs,
                  double gpuMs, bool gameplay, double logicMs, double budgetMs) {
    if (emaFastMs < 0 || budgetMs <= 0)
        return 0;
    // Missed-deadline ring (last 5 frames), updated even in grace so the
    // signal is warm when grace ends.
    const bool missed = frameMs > budgetMs * 1.2 || gpuMs > budgetMs;
    st.missRing[st.missPos] = missed ? 1 : 0;
    st.missPos = (st.missPos + 1) % 5;
    if (st.missFilled < 5) st.missFilled++;
    int misses = 0;
    for (int i = 0; i < st.missFilled; i++) misses += st.missRing[i];

    // Pengecualian: 1 dtk setelah ganti map/settings, hitch logic, atau
    // bukan gameplay (menu/title) — bukan alasan mengubah resolusi.
    if (nowMs < st.graceUntilMs || logicMs > 15.0 || !gameplay) {
        st.highSinceMs = 0;
        st.lowSinceMs = 0;
        return 0;
    }

    const double downEma = budgetMs * 0.95;        // ~31.7 ms @30fps
    const double emergencyEma = budgetMs * 1.35;   // ~45 ms @30fps
    const double upEma = budgetMs * 0.69;          // ~23 ms @30fps
    const double predictCap = budgetMs * 0.84;     // ~28 ms @30fps
    const bool over = emaFastMs > downEma || misses >= 3;
    const bool emergency = emaFastMs > emergencyEma ||
                           (frameMs > budgetMs * 1.67 && misses >= 3);  // fps<20ish

    if (over && st.effIdx > 0) {
        st.lowSinceMs = 0;
        if (st.highSinceMs == 0)
            st.highSinceMs = nowMs;
        const double sustained = nowMs - st.highSinceMs;
        const bool cooled = nowMs - st.lastChangeMs >= 1200.0;
        if (emergency && sustained >= 500.0) {
            const int steps = st.effIdx >= 2 ? 2 : 1;
            st.effIdx -= steps;
            st.lastChangeMs = nowMs;
            st.highSinceMs = 0;
            return -steps;
        }
        if (!emergency && sustained >= 300.0 && cooled) {
            st.effIdx -= 1;
            st.lastChangeMs = nowMs;
            st.highSinceMs = 0;
            return -1;
        }
        return 0;
    }
    st.highSinceMs = 0;

    if (emaFastMs < upEma && st.effIdx < st.ceilIdx) {
        if (st.lowSinceMs == 0)
            st.lowSinceMs = nowMs;
        const double sustained = nowMs - st.lowSinceMs;
        const bool cooled = nowMs - st.lastChangeMs >= 5000.0;
        // Prediksi rasio piksel: naik hanya bila langkah berikut
        // diprediksi tetap di bawah cap — membunuh osilasi 1.25<->1.10.
        const double ratio = (double)kSteps[st.effIdx + 1] / (double)kSteps[st.effIdx];
        const bool predictedOk = emaFastMs * ratio * ratio < predictCap;
        if (sustained >= 4000.0 && cooled && predictedOk) {
            st.effIdx += 1;
            st.lastChangeMs = nowMs;
            st.lowSinceMs = 0;
            return 1;
        }
        return 0;
    }
    st.lowSinceMs = 0;
    return 0;
}

}  // namespace drs
