#pragma once
// Proven-opaque classification for the Beta 2 blend/discard lever
// (gs.cpp play(), Op::Mesh).  Pure logic, no GL, host-tested by
// tools/test_alpha_opaque.cpp.
//
// Why this is image-identical (classic uKind==0 path, the Android
// default with modern lighting off):
//   fragment colour c = clamp(texel * vColor, 0, 1), then fog mixes
//   c.rgb toward the fog colour and c.a is multiplied by 1 while
//   vDepth < fog far (the far discard is the only other alpha effect).
//   If every texel alpha is 255 (filtered/mipmapped alpha of a constant
//   1.0 texture is 1.0 at every level) and every vertex alpha is >= 1.0
//   (GS byte >= 0x80, since alpha = byte/128; interpolation is a convex
//   combination, so the fragment's vColor.a is >= 1.0 too), then
//   c.a == 1.0 for every fragment: the alpha-ref discard
//   (c.a < 0.5) can never fire, and Normal blending
//   (SRC_ALPHA, ONE_MINUS_SRC_ALPHA) is src*1 + dst*0 = src, alpha
//   included.  So for that subset blend can be disabled and a fragment
//   program without any discard produces the same picture -- provided
//   the fog-far discard also cannot fire, i.e. fog is off or the whole
//   mesh box lies nearer than the fog far distance (box_before_fog_far;
//   clip w = -z_view <= Euclidean distance from the eye for the map /
//   model view-projection, and every fragment's world point lies in the
//   box, which is convex).
#include <cstddef>
#include <cstdint>

namespace hal::gs::alpha {

struct TexClass {
    bool fullyOpaque = false;  // every texel alpha == 255
    bool cutout = false;       // some alpha 0, some 255, none between
};

// Classify an RGBA8 image by its alpha channel only.  rgba may be
// nullptr (an FBO/target texture: contents unknown) and pixelCount may
// be 0; both classify as neither, so the draw keeps the old path.
inline TexClass classify_texture_alpha(const std::uint8_t* rgba, std::size_t pixelCount) {
    TexClass out;
    if (rgba == nullptr || pixelCount == 0)
        return out;
    bool clear = false, opaque = false;
    for (std::size_t i = 0; i < pixelCount; i++) {
        const std::uint8_t a = rgba[i * 4 + 3];
        if (a == 255) {
            opaque = true;
        } else if (a == 0) {
            clear = true;
        } else {
            // A between alpha kills both classes; nothing later in the
            // image can revive either, so stop scanning.
            return TexClass{};
        }
    }
    out.fullyOpaque = opaque && !clear;
    out.cutout = opaque && clear;
    return out;
}

// GS vertex alpha: byte/128, so 0x80 is exactly 1.0 and anything above
// clamps to 1.0 in the fragment shader.
inline bool vertex_alpha_full(std::uint32_t rgba) { return (rgba >> 24) >= 0x80u; }

// Dynamic (frame-pool) vertices carry float alpha already unpacked the
// same way.  NaN fails the comparison and keeps the old path.
inline bool vertex_alpha_full_f(float a) { return a >= 1.0f; }

// True when every point of the axis-aligned box is nearer the eye than
// the fog far distance, with a small margin for float error in the
// eye/box/mvp chain.  The farthest point of a box from an external (or
// internal) point is always a corner, so checking the 8 corners is
// exact.  An invalid box (lo > hi, the unset sentinel) or a
// non-positive far distance returns false: keep the old path.
inline bool box_before_fog_far(const float eye[3], const float lo[3], const float hi[3],
                               float farDepth) {
    if (!(farDepth > 0.0f))
        return false;
    for (int k = 0; k < 3; k++)
        if (!(lo[k] <= hi[k]))
            return false;
    const float margin = farDepth * 0.001f > 0.01f ? farDepth * 0.001f : 0.01f;
    const float limit = farDepth - margin;
    if (!(limit > 0.0f))
        return false;
    const double limit2 = (double)limit * (double)limit;
    for (int i = 0; i < 8; i++) {
        double d2 = 0.0;
        for (int k = 0; k < 3; k++) {
            const double d = (double)(i & (1 << k) ? hi[k] : lo[k]) - (double)eye[k];
            d2 += d * d;
        }
        if (!(d2 < limit2))
            return false;
    }
    return true;
}

// The whole gate for one Mesh draw, in one place so the host test can
// pin every condition.  fogOk means "the fog-far discard cannot fire"
// (fog off, or box_before_fog_far for a map/model view).
struct FastGate {
    bool enabled = false;      // lever on (kill switch / setting)
    bool texOpaque = false;    // classify_texture_alpha().fullyOpaque
    bool vertOpaque = false;   // every vertex alpha >= 1.0
    bool cutout = false;       // cut-out texture (two-pass fringe)
    bool overlay = false;      // blended overlay group (no depth write).
                               // Beta 4: no longer blocks the lever -- the
                               // overlay state only lowers the alpha ref
                               // (0.02, still unreachable at c.a == 1) and
                               // turns the depth mask off, which blend_off
                               // does not touch; blending at alpha 1 is
                               // the identity either way, and the draw
                               // order / depth state are unchanged.
    bool blendNormal = false;  // recorded blend is Normal
    bool inTarget = false;     // drawing into the square target texture
    bool classicKind = false;  // shader uKind == 0 (no modern lighting)
    bool fogOk = false;
};

inline bool fast_opaque_eligible(const FastGate& g) {
    return g.enabled && g.texOpaque && g.vertOpaque && !g.cutout &&
           g.blendNormal && !g.inTarget && g.classicKind && g.fogOk;
}

// Beta 4: the cut-out first pass (uCutout == 1) may also go out
// blend-off, keeping its discard program.  Proof (classic path): the
// discard runs on c.a = t.a * vColor.a against alphaRef 0.5, then
// uCutout == 1 rewrites c.a = vColor.a; with every vertex alpha >= 1
// the survivors all have c.a >= 1 (clamped to 1), so Normal blending
// is the identity for exactly the fragments that survive, and the
// discarded ones write nothing either way.  The fog-far discard stays
// in the (discard) program, so fog needs no gate here.  The fringe
// second pass (uCutout == 2) still blends: mip-filtered edge alpha is
// genuinely between 0 and 1 there.
struct CutoutGate {
    bool enabled = false;
    bool vertOpaque = false;
    bool blendNormal = false;
    bool inTarget = false;
    bool classicKind = false;
};
inline bool cutout_pass1_blend_off(const CutoutGate& g) {
    return g.enabled && g.vertOpaque && g.blendNormal && !g.inTarget &&
           g.classicKind;
}

}  // namespace hal::gs::alpha
