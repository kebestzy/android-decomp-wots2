// Host test for the Beta 2 proven-opaque classification
// (decomp_wots2/include/hal/alpha_opaque.h): texture alpha scan,
// vertex alpha threshold, fog-far box test, and the full fast gate.
// Build: g++ -std=c++17 -I decomp_wots2/include tools/test_alpha_opaque.cpp -o /tmp/test_alpha_opaque
#include "hal/alpha_opaque.h"

#include <cmath>
#include <cstdio>
#include <vector>

static int failures = 0;
#define CHECK(cond, name) do { \
    if (!(cond)) { printf("FAIL %s\n", name); failures++; } \
    else printf("ok   %s\n", name); \
} while (0)

using namespace hal::gs::alpha;

static std::vector<std::uint8_t> image(std::initializer_list<int> alphas) {
    std::vector<std::uint8_t> rgba;
    for (int a : alphas) {
        rgba.push_back(10); rgba.push_back(20); rgba.push_back(30);
        rgba.push_back((std::uint8_t)a);
    }
    return rgba;
}

int main() {
    // Texture classification.
    {
        auto img = image({255, 255, 255, 255});
        TexClass c = classify_texture_alpha(img.data(), 4);
        CHECK(c.fullyOpaque && !c.cutout, "semua alpha 255 -> fullyOpaque");
    }
    {
        auto img = image({255, 0, 255, 0});
        TexClass c = classify_texture_alpha(img.data(), 4);
        CHECK(!c.fullyOpaque && c.cutout, "0/255 campur -> cutout");
    }
    {
        auto img = image({255, 255, 128, 255});
        TexClass c = classify_texture_alpha(img.data(), 4);
        CHECK(!c.fullyOpaque && !c.cutout, "alpha tengah -> bukan keduanya");
    }
    {
        // Between alpha after clear+opaque still kills cutout.
        auto img = image({0, 255, 254});
        TexClass c = classify_texture_alpha(img.data(), 3);
        CHECK(!c.fullyOpaque && !c.cutout, "0/255/254 -> bukan cutout");
    }
    {
        auto img = image({0, 0, 0});
        TexClass c = classify_texture_alpha(img.data(), 3);
        CHECK(!c.fullyOpaque && !c.cutout, "semua clear -> bukan keduanya");
    }
    {
        TexClass c = classify_texture_alpha(nullptr, 100);
        CHECK(!c.fullyOpaque && !c.cutout, "nullptr (FBO) -> unknown");
        auto img = image({255});
        c = classify_texture_alpha(img.data(), 0);
        CHECK(!c.fullyOpaque && !c.cutout, "0 piksel -> unknown");
        c = classify_texture_alpha(img.data(), 1);
        CHECK(c.fullyOpaque, "1 piksel 255 -> fullyOpaque (s_white)");
    }
    {
        // One clear texel at the very end of a large opaque image.
        std::vector<std::uint8_t> img(256 * 256 * 4, 255);
        img[img.size() - 1] = 0;
        TexClass c = classify_texture_alpha(img.data(), 256 * 256);
        CHECK(!c.fullyOpaque && c.cutout, "satu clear di akhir -> cutout, bukan opaque");
    }

    // Vertex alpha threshold: GS byte/128, 0x80 == 1.0.
    CHECK(!vertex_alpha_full(0x7F808080u), "vertex alpha 0x7f < 1.0");
    CHECK(vertex_alpha_full(0x80808080u), "vertex alpha 0x80 == 1.0");
    CHECK(vertex_alpha_full(0xFF909090u), "vertex alpha 0xff (untextured skin) >= 1.0");
    CHECK(!vertex_alpha_full(0x00808080u), "vertex alpha 0");
    CHECK(!vertex_alpha_full_f(0.999f), "float alpha 0.999 < 1.0");
    CHECK(vertex_alpha_full_f(1.0f), "float alpha 1.0");
    CHECK(vertex_alpha_full_f(1.992f), "float alpha 255/128");
    CHECK(!vertex_alpha_full_f(std::nanf("")), "float alpha NaN -> jalur lama");

    // Fog-far box test.
    {
        const float eye[3] = {0, 0, 0};
        const float lo[3] = {-1, -1, -10}, hi[3] = {1, 1, -5};
        CHECK(box_before_fog_far(eye, lo, hi, 50.0f), "box dekat < fog far");
        CHECK(!box_before_fog_far(eye, lo, hi, 10.0f), "sudut terjauh lewat fog far");
        const float lo2[3] = {-1, -1, -60}, hi2[3] = {1, 1, -55};
        CHECK(!box_before_fog_far(eye, lo2, hi2, 50.0f), "box seluruhnya di balik fog far");
        const float lo3[3] = {-1, -1, -51}, hi3[3] = {1, 1, -49};
        CHECK(!box_before_fog_far(eye, lo3, hi3, 50.0f), "box menyentuh fog far -> jalur lama");
        // Eye inside the box: farthest corner decides.
        const float lo4[3] = {-30, -2, -30}, hi4[3] = {30, 2, 30};
        CHECK(box_before_fog_far(eye, lo4, hi4, 50.0f), "eye di dalam box, sudut < far");
        CHECK(!box_before_fog_far(eye, lo4, hi4, 40.0f), "eye di dalam box, sudut > far");
        // Invalid inputs keep the old path.
        const float badLo[3] = {1e30f, 1e30f, 1e30f}, badHi[3] = {-1e30f, -1e30f, -1e30f};
        CHECK(!box_before_fog_far(eye, badLo, badHi, 50.0f), "box sentinel invalid");
        CHECK(!box_before_fog_far(eye, lo, hi, 0.0f), "far 0");
        CHECK(!box_before_fog_far(eye, lo, hi, -5.0f), "far negatif");
        CHECK(!box_before_fog_far(eye, lo, hi, std::nanf("")), "far NaN");
    }

    // The full gate: every condition is load-bearing.
    {
        FastGate g;
        g.enabled = g.texOpaque = g.vertOpaque = g.blendNormal = g.classicKind = g.fogOk = true;
        CHECK(fast_opaque_eligible(g), "gate lengkap -> fast");
        FastGate h = g; h.enabled = false;
        CHECK(!fast_opaque_eligible(h), "kill switch mati -> lama");
        h = g; h.texOpaque = false;
        CHECK(!fast_opaque_eligible(h), "tekstur tidak terbukti opaque -> lama");
        h = g; h.vertOpaque = false;
        CHECK(!fast_opaque_eligible(h), "vertex alpha < 1 -> lama");
        h = g; h.cutout = true;
        CHECK(!fast_opaque_eligible(h), "cutout -> lama (fringe dua pass)");
        h = g; h.overlay = true;
        CHECK(fast_opaque_eligible(h), "overlay terbukti opaque -> fast (Beta 4)");
        h = g; h.blendNormal = false;
        CHECK(!fast_opaque_eligible(h), "blend additive/subtractive -> lama");
        h = g; h.inTarget = true;
        CHECK(!fast_opaque_eligible(h), "target texture -> lama");
        h = g; h.classicKind = false;
        CHECK(!fast_opaque_eligible(h), "modern lighting -> lama");
        h = g; h.fogOk = false;
        CHECK(!fast_opaque_eligible(h), "fog far bisa discard -> lama");
    }

    // Cut-out first pass blend-off gate (Beta 4).
    {
        CutoutGate g;
        g.enabled = g.vertOpaque = g.blendNormal = g.classicKind = true;
        CHECK(cutout_pass1_blend_off(g), "cutout pass1 gate lengkap -> blend off");
        CutoutGate h = g; h.enabled = false;
        CHECK(!cutout_pass1_blend_off(h), "cutout pass1 kill switch -> lama");
        h = g; h.vertOpaque = false;
        CHECK(!cutout_pass1_blend_off(h), "cutout pass1 vertex alpha < 1 -> lama");
        h = g; h.blendNormal = false;
        CHECK(!cutout_pass1_blend_off(h), "cutout pass1 blend bukan Normal -> lama");
        h = g; h.inTarget = true;
        CHECK(!cutout_pass1_blend_off(h), "cutout pass1 target -> lama");
        h = g; h.classicKind = false;
        CHECK(!cutout_pass1_blend_off(h), "cutout pass1 modern lighting -> lama");
    }

    printf(failures ? "RESULT: %d FAILURES\n" : "RESULT: ALL PASS\n", failures);
    return failures ? 1 : 0;
}
