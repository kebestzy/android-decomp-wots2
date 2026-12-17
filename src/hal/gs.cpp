#define GL_GLEXT_PROTOTYPES
#include "hal/gs.h"
#include "hal/alpha_opaque.h"
#include <SDL2/SDL.h>
#ifdef __ANDROID__
// Native OpenGL ES 3.0, no desktop-GL shim: the renderer is shader-based
// (VBO/VAO + GLSL), so the port is the shader dialect (compile() below),
// the ES context attributes in init(), and the few desktop-only calls.
#include <GLES3/gl3.h>
#include <GLES3/gl3ext.h>
#else
#include <SDL2/SDL_opengl.h>
#endif
#include "hal/gl_loader.h"
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <set>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>
#include <cstring>
#include <algorithm>
#include <chrono>
#ifdef __ANDROID__
#include <sched.h>
// ADPF performance-hint reporting lives in the Android glue; end_frame
// hands it the CPU work of each presented picture (logic share + play,
// swap/vsync wait excluded).  See android_glue.cpp.
extern "C" void wots2_android_report_work(double workMs);
#endif

// ── How a frame gets to the screen ─────────────────────────────────────────
// The game draws in immediate mode into a 640 × 448 frame, thirty times a
// second.  Here every draw is first *recorded* (a list of commands with their
// vertices, in the game's own coordinates) and the list is *played* when the
// frame ends.  Played as it is into a 640 × 448 frame that is the picture
// there always was.  But the same list can be played
//   - into a frame of any size (more lines: sharper),
//   - into a wider frame, the 3D view opened out to the sides and the game's
//     640-wide screen in the middle of it,
//   - and more than once: between two frames of the game, with every vertex
//     and view matrix part of the way from the frame before (a draw is paired
//     with the same draw of the frame before; whatever jumped or has no pair
//     is drawn where it now is) — a higher frame rate without the game
//     running any faster.
// hal::gs::Video holds the three choices; mods set them.

static SDL_Window*   s_window   = nullptr;
static SDL_GLContext s_gl_ctx   = nullptr;
static int           s_width    = 640;      // the game's screen
static int           s_height   = 448;
static int           s_fps      = 30;
static int           s_frame    = 0;

static hal::gs::Video s_video;
static int   s_physW = 640, s_physH = 448;  // the frame that is drawn into
static float s_lw = 640.0f, s_xoff = 0.0f;  // its width in the game's pixels; the game's screen starts at s_xoff

static GLuint s_program = 0, s_vao = 0, s_vbo = 0, s_white = 0;
// Beta 4 present quad: the finished frame to the window as one
// fullscreen triangle sampling s_fboTex, instead of
// glBlitFramebuffer(..., GL_LINEAR) -- the blit phase measured
// 1.7-2.2 ms of every picture at 1.75x in the Beta 3 log
// (gpuBlit), a tenth of the 30 fps budget, for a pure upscale.
// Same LINEAR filtering, same destination rect (aspect bars
// included), same flip (the blit read the FBO top-down; the quad's
// UVs do the same).  Kill switch: WOTS2_NO_PRESENT_QUAD or
// hal::gs::set_present_quad(false) (Diagnostik) restores the blit.
static GLuint s_programPresent = 0, s_vaoPresent = 0;
#ifdef __ANDROID__
static bool s_presentQuadOn = true;
#else
static bool s_presentQuadOn = false;
#endif
static GLuint s_lastFbo = 0, s_lastTex = 0;   // the frame shown last (the PS2's other buffer): read_frame
// Beta 1 (lever bugyosyo §2.4): the copy into s_lastFbo is lazy.  Its only
// reader is read_frame() (the Mono effect in hle.cpp; grab_frame copies the
// frame being played, not this), and read_frame is only ever called while
// recording, when s_fbo still holds the last played frame untouched.  So
// end_frame just marks it dirty and the blit happens on the first
// read_frame that actually asks — most frames never pay the full-screen
// copy.  Image-identical: same source, same size (size_frame only runs
// inside end_frame, before play), same NEAREST blit.
static bool   s_lastDirty = false;
static GLuint s_fbo = 0, s_fboTex = 0;   // the frame the game's draws are played into
static GLuint s_grabTex = 0;
static GLuint s_distTex = 0;            // the frame's second colour buffer, distances (R32F): the modern lighting's
static int    s_distW = 0, s_distH = 0;
static int    s_allocW = 0, s_allocH = 0, s_grabW = 0, s_grabH = 0;
static GLint  s_uScreen = -1, s_uAlphaRef = -1, s_uDepth = -1, s_uXoff = -1, s_uUvRect = -1;
// Batched 2D (0.6): depth and the UV-rect clamp as per-vertex attributes,
// so a run of 2D draws whose z / clamp differ still goes out as one draw.
static GLuint s_program2dBatch = 0, s_vao2dBatch = 0;
static GLint  s_uScreenB = -1, s_uXoffB = -1, s_uAlphaRefB = -1;
// Instanced 2D (0.6-claude, Claude report #5 suggestion 3): a mass run of
// same-prim 4-vertex quads (the EyeCatch pond grid: 64x48 cells) goes out
// as ONE glDrawArraysInstanced instead of 0.6's expanded-geometry batch.
// Instance attributes carry the quad's four corners exactly (pos, uv,
// colour per corner, plus depth and the UV-rect clamp), and a 6-vertex
// base strip/fan sequence picks the corner per vertex, so the triangles,
// their order and the interpolation are the recorded ones byte for byte.
static GLuint s_program2dInst = 0, s_vao2dInst = 0;
static GLuint s_vbo2dInstStrip = 0, s_vbo2dInstFan = 0;
static GLint  s_uScreenI = -1, s_uXoffI = -1, s_uAlphaRefI = -1;
static const u32 kNoZ = 0xFFFFFFFFu;
static float  s_alphaRef = 0.0f;

struct Vertex { float x, y, u, v, r, g, b, a; };
struct Vertex2dBatch { float x, y, u, v, r, g, b, a, depth, rect[4]; };
struct Vertex2dInst { float pos[4][2]; float uv[4][2]; float col[4][4]; float depth; float rect[4]; };

static const char* kVertexShader = R"(#version 330 core
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aUv;
layout(location = 2) in vec4 aColor;
uniform vec2 uScreen;
uniform float uXoff;
out vec2 vUv;
out vec4 vColor;
void main() {
    vUv = aUv;
    vColor = aColor;
    // y grows downwards in the frame; row 0 of the framebuffer is the top line.
    gl_Position = vec4((aPos.x + uXoff) / uScreen.x * 2.0 - 1.0, aPos.y / uScreen.y * 2.0 - 1.0, 0.0, 1.0);
}
)";

static const char* kFragmentShader = R"(#version 330 core
in vec2 vUv;
in vec4 vColor;
uniform sampler2D uTex;
uniform float uAlphaRef;
uniform float uDepth;
uniform vec4 uUvRect;
out vec4 oColor;
void main() {
    vec4 c = texture(uTex, clamp(vUv, uUvRect.xy, uUvRect.zw)) * vColor;
    if (c.a < uAlphaRef) discard;
    oColor = clamp(c, 0.0, 1.0);
    gl_FragDepth = uDepth;
}
)";

static const char* kVertexShaderPresent = R"(#version 330 core
out vec2 vUv;
void main() {
    // One triangle covering the viewport; vUv (0,0) is the FBO's
    // bottom-left texel corner, (1,1) its top-right -- the blit it
    // replaces read (0, physH) -> (physW, 0), i.e. flipped the
    // frame upright on the window, and so does this.
    vec2 p = vec2(float((gl_VertexID << 1) & 2), float(gl_VertexID & 2));
    vUv = vec2(p.x, 1.0 - p.y);
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
static const char* kFragmentShaderPresent = R"(#version 330 core
in vec2 vUv;
uniform sampler2D uTex;
out vec4 oColor;
void main() { oColor = texture(uTex, vUv); }
)";
static const char* kVertexShader2dBatch = R"(#version 330 core
layout(location = 0) in vec2 aPos;
layout(location = 1) in vec2 aUv;
layout(location = 2) in vec4 aColor;
layout(location = 3) in float aDepth;
layout(location = 4) in vec4 aUvRect;
uniform vec2 uScreen;
uniform float uXoff;
out vec2 vUv;
out vec4 vColor;
out float vDepth;
out vec4 vUvRect;
void main() {
    vUv = aUv;
    vColor = aColor;
    vDepth = aDepth;
    vUvRect = aUvRect;
    gl_Position = vec4((aPos.x + uXoff) / uScreen.x * 2.0 - 1.0, aPos.y / uScreen.y * 2.0 - 1.0, 0.0, 1.0);
}
)";

static const char* kFragmentShader2dBatch = R"(#version 330 core
in vec2 vUv;
in vec4 vColor;
in float vDepth;
in vec4 vUvRect;
uniform sampler2D uTex;
uniform float uAlphaRef;
out vec4 oColor;
void main() {
    vec4 c = texture(uTex, clamp(vUv, vUvRect.xy, vUvRect.zw)) * vColor;
    if (c.a < uAlphaRef) discard;
    oColor = clamp(c, 0.0, 1.0);
    gl_FragDepth = vDepth;
}
)";

static const char* kVertexShader2dInst = R"(#version 330 core
layout(location = 0) in float aCorner;
layout(location = 1) in vec4 iPosA;
layout(location = 2) in vec4 iPosB;
layout(location = 3) in vec4 iUvA;
layout(location = 4) in vec4 iUvB;
layout(location = 5) in vec4 iCol0;
layout(location = 6) in vec4 iCol1;
layout(location = 7) in vec4 iCol2;
layout(location = 8) in vec4 iCol3;
layout(location = 9) in float iDepth;
layout(location = 10) in vec4 iUvRect;
uniform vec2 uScreen;
uniform float uXoff;
out vec2 vUv;
out vec4 vColor;
out float vDepth;
out vec4 vUvRect;
void main() {
    int k = int(aCorner + 0.5);
    vec2 pos = k == 0 ? iPosA.xy : k == 1 ? iPosA.zw : k == 2 ? iPosB.xy : iPosB.zw;
    vUv = k == 0 ? iUvA.xy : k == 1 ? iUvA.zw : k == 2 ? iUvB.xy : iUvB.zw;
    vColor = k == 0 ? iCol0 : k == 1 ? iCol1 : k == 2 ? iCol2 : iCol3;
    vDepth = iDepth;
    vUvRect = iUvRect;
    gl_Position = vec4((pos.x + uXoff) / uScreen.x * 2.0 - 1.0, pos.y / uScreen.y * 2.0 - 1.0, 0.0, 1.0);
}
)";

// The 3D fragment stage adds the PS2's depth fog: the colour goes toward the
// fog colour by a coefficient A + B / depth (1 = clear), and what lies beyond
// the far distance is not drawn (the game fades it out over the last 4 units).
static const char* kFragmentShader3d = R"(#version 330 core
in vec2 vUv;
in vec4 vColor;
in float vDepth;
in vec3 vWorld;
uniform sampler2D uTex;
uniform float uAlphaRef;
uniform vec4 uFog;          // A, B, far distance, on
uniform vec3 uFogColor;
// Modern lighting (hal::gs::Lighting): 0 none, 2 the map, 3 a model, 4 the
// wind's dust (its colour is the light: shadowed by the sun's shadows, lit by
// lanterns).
uniform int uKind;
// A cut-out texture in the pass that writes depth: 1 = the filtered alpha
// only says where it is cut, and what is left is drawn opaque; 2 = then only
// the soft fringe outside that, blended, writing no depth.
uniform int uCutout;
uniform mat4 uShadowMat;
uniform sampler2DShadow uShadow;
uniform vec4 uShadowParams; // strength, on, texel, share on models
uniform int uLights;
// Bump mapping (a prototype): the map's textures read as heights by their
// brightness; xyz = towards the sun (its strength in w), uBump.x = strength.
uniform vec4 uSunDir;
uniform vec4 uBump;
// Un-baking (a prototype): the map relit instead of its painted-in light.
// x = how much (0 baked … 1 relit), y = exposure, z = how much of the sun a
// shadow takes (the shadow strength: its default 0.55 = all); the map's
// ambient and sun.
uniform vec4 uUnbake;
uniform vec3 uAmbient;
uniform vec3 uSunCol;
uniform vec3 uEye;
uniform vec4 uLightPos[16]; // xyz, radius
uniform vec3 uLightCol[16];
// Lantern shadows: the first uLShadowN of the lights have a shadow map each
// (layers of uLShadow), seen from the lantern through uLShadowMat[i].
uniform sampler2DArrayShadow uLShadow;
// Rain: x how hard it rains, y how wet things are, z seconds (for ripples).
// uRainMask is the map seen from straight above (through uRainMat): what is
// under something stays dry.
uniform vec4 uRain;
uniform mat4 uRainMat;
uniform sampler2DShadow uRainMask;
uniform mat4 uLShadowMat[4];
uniform int uLShadowN;
layout(location = 0) out vec4 oColor;
// (While the modern lighting's occlusion is on: the distance from the eye,
// which — unlike the depth buffer — no depth bias has moved.)
layout(location = 1) out vec4 oDist;
// (A model is given more leeway than the map: drivers differ in how far the
// casters' depth offset reaches, and a character darkening its own body in
// stripes is worse than one that casts no shadow on itself.)
// How much brighter (> 1) or darker the bumps make a pixel of the map.  The
// map's lighting is baked into its colours, so the bumps only nudge it: the
// light a bumped surface would get from the sun and from the sky above, over
// what the flat one gets.  No normals on the map: the face's own comes from
// the screen-space derivatives of its world position, its tangents from
// those of the texture coordinates (a cotangent frame).
float bump_light(vec2 uv) {
    vec3 dp1 = dFdx(vWorld), dp2 = dFdy(vWorld);
    vec2 duv1 = dFdx(uv), duv2 = dFdy(uv);
    vec3 n = normalize(cross(dp1, dp2));
    if (dot(n, n) < 0.5) return 1.0;
    vec3 dp2perp = cross(dp2, n), dp1perp = cross(n, dp1);
    vec3 T = dp2perp * duv1.x + dp1perp * duv2.x;
    vec3 B = dp2perp * duv1.y + dp1perp * duv2.y;
    float invmax = inversesqrt(max(dot(T, T), dot(B, B)));
    if (isinf(invmax) || isnan(invmax)) return 1.0;
    T *= invmax;
    B *= invmax;
    // Height = brightness; its slope from the texels round this one.
    vec2 texel = 1.5 / vec2(textureSize(uTex, 0));     // (one texel apart: gritty)
    const vec3 lum = vec3(0.3, 0.59, 0.11);
    float hl = dot(texture(uTex, uv - vec2(texel.x, 0.0)).rgb, lum);
    float hr = dot(texture(uTex, uv + vec2(texel.x, 0.0)).rgb, lum);
    float hd = dot(texture(uTex, uv - vec2(0.0, texel.y)).rgb, lum);
    float hu = dot(texture(uTex, uv + vec2(0.0, texel.y)).rgb, lum);
    vec2 slope = vec2(hr - hl, hu - hd) * uBump.y / 1.5;
    vec3 nb = normalize(n - (T * slope.x + B * slope.y));
    vec3 L = normalize(uSunDir.xyz);
    vec3 up = vec3(0.0, 1.0, 0.0);
    float d = (max(dot(nb, L), 0.0) - max(dot(n, L), 0.0)) * uSunDir.w
            + (dot(nb, up) - dot(n, up)) * 0.35;
    return clamp(1.0 + d * uBump.x, 0.55, 1.45);
}
// How much of lantern i reaches p (1 = all): perspective, so divided by w.
float lantern_lit(int i, vec3 p, vec3 n) {
    if (i >= uLShadowN)
        return 1.0;
    vec4 c = uLShadowMat[i] * vec4(p + n * 0.04, 1.0);
    if (c.w <= 0.05)
        return 1.0;
    vec3 q = c.xyz / c.w * 0.5 + 0.5;
    if (q.x <= 0.0 || q.x >= 1.0 || q.y <= 0.0 || q.y >= 1.0 || q.z >= 1.0)
        return 1.0;
    // Soft: a disc of 16 samples, wider the further from the lantern (a
    // lantern is no point: its shadows spread as they go).
    float far_ = length(p - uLightPos[i].xyz) / uLightPos[i].w;
    float spread = (3.0 + 9.0 * clamp(far_, 0.0, 1.0)) / 1024.0;
    float lit = 0.0;
    for (int k = 0; k < 16; k++) {
        float ang = float(k) * 2.39996, rad = sqrt((float(k) + 0.5) / 16.0);
        lit += texture(uLShadow, vec4(q.xy + vec2(cos(ang), sin(ang)) * rad * spread, float(i), q.z - 0.0015));
    }
    return lit / 16.0;
}
// 1 where nothing is overhead (the rain reaches it), 0 under a roof.  A
// point is looked up a little out from its face, so walls count as open.
float rain_open(vec3 p, vec3 n) {
    vec3 q = (uRainMat * vec4(p + n * 0.35 + vec3(0.0, 0.05, 0.0), 1.0)).xyz * 0.5 + 0.5;
    if (q.x <= 0.0 || q.x >= 1.0 || q.y <= 0.0 || q.y >= 1.0)
        return 1.0;
    float open = 0.0;
    for (int a = -1; a <= 1; a++)
        for (int b = -1; b <= 1; b++)
            open += texture(uRainMask, vec3(q.xy + vec2(a, b) / 1024.0, q.z - 0.002));
    return open / 9.0;
}
float hash2(vec2 p) { return fract(sin(dot(p, vec2(127.1, 311.7))) * 43758.5453); }
float noise2(vec2 p) {
    vec2 i = floor(p), f = fract(p);
    f = f * f * (3.0 - 2.0 * f);
    return mix(mix(hash2(i), hash2(i + vec2(1, 0)), f.x), mix(hash2(i + vec2(0, 1)), hash2(i + vec2(1, 1)), f.x), f.y);
}
// Rings where drops land: two layers of cells (turned and shifted from each
// other so no grid shows), each cell a drop now and then at a random place,
// rate and size, its ring reaching into the cells round it — so rings cross.
float ripples(vec2 w) {
    float sum = 0.0;
    for (int layer = 0; layer < 2; layer++) {
        float ang = layer == 0 ? 0.0 : 0.83;
        vec2 p = mat2(cos(ang), -sin(ang), sin(ang), cos(ang)) * w * (layer == 0 ? 4.1 : 3.3)
               + (layer == 0 ? vec2(0.0) : vec2(17.3, 5.1));
        vec2 base = floor(p);
        for (int i = -1; i <= 1; i++)
            for (int j = -1; j <= 1; j++) {
                vec2 cell = base + vec2(i, j);
                float h = hash2(cell + float(layer) * 41.0);
                float rate = 0.7 + 0.9 * hash2(cell + 9.2);
                float t = uRain.z * rate + h * 13.0;
                float drop = mod(floor(t), 97.0);      // (kept small: sin() of large numbers is coarse on some GPUs)
                float phase = fract(t);
                // (each fall of this cell lands somewhere else, and some not at all)
                float k = hash2(cell + drop * 1.37);
                if (k < 0.35) continue;
                vec2 centre = cell + vec2(hash2(cell + drop * 2.11 + 3.1), hash2(cell + drop * 3.7 + 7.7));
                float size = 0.5 + 0.9 * k;
                float r = phase * size;
                float d = length(p - centre);
                float width = 0.04 + 0.06 * phase;
                float wob = 0.03 * (noise2(p * 9.0 + drop) - 0.5);
                sum += (1.0 - smoothstep(0.0, width, abs(d + wob - r))) * (1.0 - phase) * (1.0 - phase) * (0.6 + 0.6 * k);
            }
    }
    return min(sum, 1.2);
}
// The ground's texture pushed about a little (uBump.w = how far, in tenths of
// a unit … roughly): rows of paving and planks no longer run dead straight to
// the vanishing point.  The push is a smooth noise in the world, carried into
// the texture's own space through the screen derivatives, so it is seamless
// from one triangle to the next and the same on every texture whatever its
// tiling.  Only on what faces up.
vec2 ground_warp(vec2 uv) {
    vec3 dx = dFdx(vWorld), dy = dFdy(vWorld);
    mat2 A = mat2(dx.xz, dy.xz);
    mat2 B = mat2(dFdx(uv), dFdy(uv));
    vec3 n = cross(dx, dy);
    float d = determinant(A);
    if (abs(n.y) < 0.75 * length(n) || abs(d) < 1e-12)
        return uv;
    vec2 p = vWorld.xz;
    vec2 w = vec2(noise2(p * 0.4), noise2(p * 0.4 + vec2(31.7, 12.3))) - 0.5
           + 0.5 * (vec2(noise2(p * 1.1 + vec2(5.1, 7.9)), noise2(p * 1.1 + vec2(19.4, 3.3))) - 0.5);
    return uv + B * inverse(A) * (w * 0.25 * uBump.w);
}
// Wet: darker, and on flat ground puddles that take the sky and the sun.
vec3 wet_look(vec3 c, vec3 n, float sh, bool model) {
    float open = rain_open(vWorld, n);
    float up = clamp(n.y, 0.0, 1.0);
    float wet = uRain.y * open * mix(model ? 0.5 : 0.55, 1.0, up);
    if (wet <= 0.001)
        return c;
    c *= mix(1.0, 0.6, wet);
    if (model)
        return c;
    // Puddles where flat ground dips (noise), with rings where drops fall.
    float puddle = smoothstep(0.45, 0.7, noise2(vWorld.xz * 0.6)) * smoothstep(0.85, 0.97, up) * wet;
    vec3 v = normalize(uEye - vWorld);
    float ring = uRain.x > 0.01 ? ripples(vWorld.xz) * uRain.x : 0.0;
    vec3 nn = normalize(n + vec3(ring * 0.15, 0.0, ring * 0.15));
    float fresnel = 0.04 + 0.96 * pow(1.0 - clamp(dot(v, nn), 0.0, 1.0), 5.0);
    vec3 sky = uFogColor;
    vec3 L = normalize(uSunDir.xyz);
    float spec = pow(max(dot(reflect(-v, nn), L), 0.0), 60.0) * (1.0 - sh) * (1.0 - uRain.x * 0.7);
    float sheen = max(puddle, wet * up * 0.25);
    return mix(c, sky * 0.9, fresnel * sheen * 0.85) + uSunCol * spec * sheen * 0.8 + vec3(ring * puddle * 0.08);
}
float in_shadow(vec3 p, float bias) {
    vec3 q = (uShadowMat * vec4(p, 1.0)).xyz * 0.5 + 0.5;
    if (q.x <= 0.0 || q.x >= 1.0 || q.y <= 0.0 || q.y >= 1.0 || q.z >= 1.0)
        return 0.0;
    float edge = clamp(min(min(q.x, 1.0 - q.x), min(q.y, 1.0 - q.y)) * 12.0, 0.0, 1.0);
    float lit = 0.0;
    for (int i = -1; i <= 1; i++)
        for (int j = -1; j <= 1; j++)
            lit += texture(uShadow, vec3(q.xy + vec2(i, j) * uShadowParams.z, q.z - bias));
    return (1.0 - lit / 9.0) * edge;
}
void main() {
    // (Before any discard: derivatives need every pixel of the quad.)
    vec2 uv = uKind == 2 && uBump.w > 0.0 ? ground_warp(vUv) : vUv;
    float bumped = uKind == 2 && uBump.x > 0.0 ? bump_light(uv) : 1.0;
    if (uKind == 3 && uBump.x > 0.0 && uBump.z > 0.0) {
        // Characters: much less on skin (faces, hands) — painted features
        // read as dents.  Skin by its colour (YCbCr's usual ranges).
        vec3 s = texture(uTex, vUv).rgb;
        float cb = -0.1687 * s.r - 0.3313 * s.g + 0.5 * s.b + 0.5;
        float cr = 0.5 * s.r - 0.4187 * s.g - 0.0813 * s.b + 0.5;
        float skin = smoothstep(0.28, 0.33, cb) * (1.0 - smoothstep(0.49, 0.54, cb)) *
                     smoothstep(0.51, 0.55, cr) * (1.0 - smoothstep(0.67, 0.71, cr)) * step(0.12, s.r);
        bumped = 1.0 + (bump_light(vUv) - 1.0) * uBump.z * (1.0 - 0.8 * skin);
    }
    vec4 t = texture(uTex, uv);
    vec4 c = t * vColor;
    if (c.a < uAlphaRef) discard;
    if (uCutout == 1) c.a = vColor.a;
    else if (uCutout == 2 && t.a >= 0.5) discard;
    c = clamp(c, 0.0, 1.0);
    if (uKind == 0) {
        // The classic picture (modern lighting off, the Android default):
        // fog and out.  Everything below is lighting/weather work that
        // used to run its branch tree — derivative normal included — on
        // every fragment of every map/model draw.
        if (uFog.w > 0.5) {
            if (vDepth > uFog.z) discard;
            float clear = clamp(uFog.x + uFog.y / max(vDepth, 0.001), 0.0, 1.0);
            c.rgb = mix(uFogColor, c.rgb, clear);
            c.a *= clamp((uFog.z - vDepth) / 4.0, 0.0, 1.0) > 0.0 ? 1.0 : 0.0;
        }
        oColor = c;
        oDist = vec4(vDepth, vDepth, vDepth, 1.0);
        return;
    }
    if (uKind == 1 && uRain.x > 0.0) {
        // Overcast: the sky goes grey.
        float l = dot(c.rgb, vec3(0.3, 0.59, 0.11));
        c.rgb = mix(c.rgb, vec3(l * 0.8 + 0.08), 0.75 * uRain.x);
    }
    if (uKind == 5 && rain_open(vWorld, vec3(0.0)) < 0.5)
        discard;                    // (no rain under a roof)
    if (uKind == 4 || uKind == 5) {
        // Dust shows by the light it catches: in a shadow it is dim, by a
        // lantern it glows.  Rain (5) the more so: water is clear, it is the
        // light in it that one sees — faint in shade, bright by a lantern.
        float sh = uShadowParams.y > 0.5 ? in_shadow(vWorld, 0.003) : 0.0;
        bool rain = uKind == 5;
        c.rgb *= rain ? 0.55 * (1.0 - 0.85 * sh) : 1.0 - 0.75 * sh;
        for (int i = 0; i < uLights; i++) {
            vec3 d = vWorld - uLightPos[i].xyz;
            float a = clamp(1.0 - dot(d, d) / (uLightPos[i].w * uLightPos[i].w), 0.0, 1.0);
            vec3 add = uLightCol[i] * a * a * (rain ? 2.4 : 0.8) * lantern_lit(i, vWorld, vec3(0.0));
            c.rgb += add;
            if (rain)
                c.a = min(1.0, c.a + dot(add, vec3(0.3, 0.59, 0.11)) * 0.6);    // (lit drops show)
        }
        c.rgb = clamp(c.rgb, 0.0, 1.0);
    } else if (uKind >= 2) {
        vec3 faceN = normalize(cross(dFdx(vWorld), dFdy(vWorld)));
        if (dot(faceN, uEye - vWorld) < 0.0) faceN = -faceN;   // (the side that is seen)
        c.rgb *= bumped;
        float sh = uShadowParams.y > 0.5 ? in_shadow(vWorld, uKind == 3 ? 0.004 : 0.0008) : 0.0;
        if (uShadowParams.y > 0.5) {
            float lum = dot(c.rgb, vec3(0.3, 0.59, 0.11));
            float k = uShadowParams.x * smoothstep(0.03, 0.3, lum) * (uKind == 3 ? uShadowParams.w : 1.0);
            c.rgb *= 1.0 - k * sh;
        }
        if (uKind == 2 && uUnbake.x > 0.0) {
            // The vertex colour without its brightness: the surface's own tint.
            float top = max(vColor.r, max(vColor.g, vColor.b));
            vec3 tint = vColor.rgb / max(top, 0.04);
            float ndl = max(dot(faceN, normalize(uSunDir.xyz)), 0.0);
            vec3 light = uAmbient + uSunCol * ndl * (1.0 - sh * uUnbake.z);
            vec3 relit = clamp(t.rgb * tint * light * uUnbake.y, 0.0, 1.0) * bumped;
            c.rgb = mix(c.rgb, relit, uUnbake.x);
        }
        if (uRain.y > 0.0)
            c.rgb = wet_look(c.rgb, faceN, sh, uKind == 3);
        c.rgb *= 1.0 - 0.18 * uRain.x;          // (overcast)
        if (uKind == 2) {
            // A lantern's pool of light is mostly painted into the map: a
            // shadow takes away a share of what is there (most near the
            // lantern, none at the edge of its reach), as well as the light
            // added here.
            float dark = 0.0;
            for (int i = 0; i < uLights; i++) {
                vec3 d = vWorld - uLightPos[i].xyz;
                float a = clamp(1.0 - dot(d, d) / (uLightPos[i].w * uLightPos[i].w), 0.0, 1.0);
                float lit = lantern_lit(i, vWorld, faceN);
                c.rgb += t.rgb * uLightCol[i] * a * a * lit;
                if (i < uLShadowN) {
                    // Fading with the distance from the lantern: gone a
                    // quarter beyond the light's reach (its painted pool is a
                    // little wider than the light added).
                    float r = uLightPos[i].w * 1.25;
                    dark = max(dark, (1.0 - lit) * clamp(1.0 - dot(d, d) / (r * r), 0.0, 1.0));
                }
            }
            c.rgb *= 1.0 - 0.6 * dark;
        }
        else if (uKind == 3)
            // Characters and things: the lanterns with shadows light them too,
            // most on the side that faces the lantern (wrapped, so the flat
            // faces of the derivative normal do not show).
            for (int i = 0; i < uLShadowN && i < uLights; i++) {
                vec3 d = vWorld - uLightPos[i].xyz;
                float a = clamp(1.0 - dot(d, d) / (uLightPos[i].w * uLightPos[i].w), 0.0, 1.0);
                float facing = 0.5 + 0.5 * dot(faceN, normalize(-d));
                c.rgb += t.rgb * uLightCol[i] * a * a * facing * 0.6 * lantern_lit(i, vWorld, faceN);
            }
        c.rgb = clamp(c.rgb, 0.0, 1.0);
    }
    if (uFog.w > 0.5) {
        if (vDepth > uFog.z) discard;
        float clear = clamp(uFog.x + uFog.y / max(vDepth, 0.001), 0.0, 1.0);
        c.rgb = mix(uFogColor, c.rgb, clear);
        c.a *= clamp((uFog.z - vDepth) / 4.0, 0.0, 1.0) > 0.0 ? 1.0 : 0.0;
    }
    oColor = c;
    // (Alpha 1: blending applies to this buffer too, and the game's usual
    // src-alpha blend then stores the distance as it is.  With the distance
    // as alpha it stored vDepth² + what was there × (1 − vDepth): garbage, and
    // the ambient occlusion found nothing to darken.)
    oDist = vec4(vDepth, vDepth, vDepth, 1.0);
}
)";

// The classic (uKind == 0) picture with no discard at all, for draws
// proven fully opaque (Beta 2, hal/alpha_opaque.h): every texel alpha
// 255 and every vertex alpha >= 1, so the alpha-ref discard above can
// never fire and Normal blending is the identity; the caller also
// proves the fog-far discard cannot fire (fog off, or the mesh box
// nearer than the fog far) and disables blending, which is what lets
// Adreno's early-z / hidden-surface removal engage on the map/model
// draws that dominate the heavy scenes.  The arithmetic is the classic
// branch of kFragmentShader3d verbatim: clamp, fog mix, oDist.
static const char* kFragmentShader3dFast = R"(#version 330 core
in vec2 vUv;
in vec4 vColor;
in float vDepth;
in vec3 vWorld;
uniform sampler2D uTex;
uniform vec4 uFog;          // A, B, far distance, on
uniform vec3 uFogColor;
layout(location = 0) out vec4 oColor;
layout(location = 1) out vec4 oDist;
void main() {
    vec4 c = clamp(texture(uTex, vUv) * vColor, 0.0, 1.0);
    if (uFog.w > 0.5) {
        float clear = clamp(uFog.x + uFog.y / max(vDepth, 0.001), 0.0, 1.0);
        c.rgb = mix(uFogColor, c.rgb, clear);
    }
    oColor = c;
    oDist = vec4(vDepth, vDepth, vDepth, 1.0);
}
)";

// DrawDepth-only fragment shader (Beta 5): a world effect always draws
// through the classic branch of kFragmentShader3d with uKind == 0,
// uCutout == 0 and fog off (state_3d(identity) + overlay(true) in
// play()), so this is that branch verbatim with the three constants
// folded -- same texture fetch, same discard against the same
// uAlphaRef (0.02), same clamp, same oDist.  What it drops is the
// lighting/weather branch tree and its uniforms/samplers, whose
// register pressure every overdrawn blood puff and additive trail
// fragment was paying for.  0 if linking failed: play() then uses
// s_program3d exactly as before.  Kill switch: WOTS2_NO_FXSHADER.
static const char* kFragmentShaderFx = R"(#version 330 core
in vec2 vUv;
in vec4 vColor;
in float vDepth;
in vec3 vWorld;
uniform sampler2D uTex;
uniform float uAlphaRef;
layout(location = 0) out vec4 oColor;
layout(location = 1) out vec4 oDist;
void main() {
    vec4 c = texture(uTex, vUv) * vColor;
    if (c.a < uAlphaRef) discard;
    oColor = clamp(c, 0.0, 1.0);
    oDist = vec4(vDepth, vDepth, vDepth, 1.0);
}
)";

// 3D program: positions through a matrix.
static GLuint s_program3d = 0, s_vao3d = 0, s_vbo3d = 0, s_depth = 0;
static GLuint s_programSkin = 0, s_boneUbo = 0;
// Proven-opaque variants (same vertex shaders, kFragmentShader3dFast);
// 0 if linking failed, which disables the lever.
static GLuint s_program3dFast = 0, s_programSkinFast = 0;
// DrawDepth variant (kVertexShader3d + kFragmentShaderFx); 0 = fallback.
static GLuint s_programFx = 0;
// Uniform locations of the two programs that share the 3D fragment shader
// (plain and skinned); view/lighting uniforms are uploaded lazily to
// whichever of them a view actually draws with.
struct FsLocs {
    GLint mvp = -1, alphaRef = -1, fog = -1, fogColor = -1, xscale = -1;
    GLint kind = -1, cutout = -1, shadowMat = -1, shadowParams = -1, sunDir = -1;
    GLint bump = -1, unbake = -1, ambient = -1, sunCol = -1, eye = -1;
    GLint lights = -1, lightPos = -1, lightCol = -1;
    GLint lShadow = -1, lShadowMat = -1, lShadowN = -1;
    GLint rain = -1, rainMat = -1, rainMask = -1;
    // skinning only
    GLint boneCount = -1, skinTextured = -1, skinAmbient = -1, skinTint = -1;
    GLint skinDir = -1, skinColour = -1;
    int cutoutSet = -1;        // last uCutout uploaded to this program
    float alphaRefSet = -1.0f; // last uAlphaRef uploaded
    bool viewDirty = true, lightDirty = true;
};
static FsLocs s_locs3d, s_locsSkin, s_locs3dFast, s_locsSkinFast, s_locsFx;
static float  s_fog[4] = {0, 0, 0, 0}, s_fogColor[3] = {0, 0, 0};
struct Vertex3 { float x, y, z, u, v, r, g, b, a; };

static const char* kVertexShader3d = R"(#version 330 core
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUv;
layout(location = 2) in vec4 aColor;
uniform mat4 uMvp;
uniform float uXScale;      // a wider picture: the same view, more of it to the sides
out vec2 vUv;
out vec4 vColor;
out float vDepth;
out vec3 vWorld;
void main() {
    vUv = aUv;
    vColor = aColor;
    vWorld = aPos;
    gl_Position = uMvp * vec4(aPos, 1.0);
    vDepth = gl_Position.w;             // distance in front of the viewer
    gl_Position.x *= uXScale;
    gl_Position.y = -gl_Position.y;     // row 0 of the frame is the top line
}
)";


// GPU skinning: the same blend + lighting bake model.cpp does on the CPU,
// in the vertex shader.  Bones are row-vector matrices uploaded as-is;
// read as GLSL (column-major) matrices they are transposed, so
// bone * vec4(p, w) is p x R + T*w.  Colour: lit bytes clamped to 255,
// then unpacked as draw_mesh does (textured: /128, else /255; alpha /128).
static const char* kVertexShaderSkin = R"(#version 330 core
layout(location = 0) in vec4 aP1;      // local position, weight
layout(location = 1) in vec4 aP2;
layout(location = 2) in vec2 aUv;
layout(location = 3) in vec4 aColor;   // raw bytes 0..255
layout(location = 4) in vec3 aNormal;  // in bone 1's space; zero = none
layout(location = 5) in ivec2 aBones;
layout(std140) uniform Bones { mat4 uBones[56]; };
uniform mat4 uMvp;
uniform float uXScale;
uniform int uBoneCount;
uniform int uSkinTextured;
uniform vec3 uSkinAmbient;
uniform vec3 uSkinTint;
uniform vec3 uSkinDir[3];
uniform vec3 uSkinColour[3];
out vec2 vUv;
out vec4 vColor;
out float vDepth;
out vec3 vWorld;
void main() {
    vec3 p = vec3(0.0);
    if (aBones.x >= 0 && aBones.x < uBoneCount)
        p += (uBones[aBones.x] * aP1).xyz;
    if (aBones.y >= 0 && aBones.y < uBoneCount)
        p += (uBones[aBones.y] * aP2).xyz;
    vec3 rgb = aColor.rgb;
    if (aNormal != vec3(0.0) && aBones.x >= 0 && aBones.x < uBoneCount) {
        vec3 n = (uBones[aBones.x] * vec4(aNormal, 0.0)).xyz;
        float len = length(n);
        vec3 lit = uSkinAmbient;
        if (len > 0.0) {
            n /= len;
            for (int i = 0; i < 3; i++) {
                float facing = dot(n, uSkinDir[i]);
                if (facing > 0.0)
                    lit += facing * uSkinColour[i];
            }
        }
        rgb = clamp(rgb * lit * uSkinTint, 0.0, 255.0);
    }
    vUv = aUv;
    vColor = vec4(rgb / (uSkinTextured != 0 ? 128.0 : 255.0), aColor.a / 128.0);
    vWorld = p;
    gl_Position = uMvp * vec4(p, 1.0);
    vDepth = gl_Position.w;
    gl_Position.x *= uXScale;
    gl_Position.y = -gl_Position.y;
}
)";

static GLuint compile(GLenum type, const char* src) {
    GLuint sh = glCreateShader(type);
#ifdef __ANDROID__
    // GLSL 330 core -> GLSL ES 3.00.  The shaders use nothing ES 3.0 lacks
    // (gl_FragDepth, derivatives, textureSize, shadow samplers are core),
    // but ES fragment shaders have no default float precision and the
    // shadow sampler types need an explicit precision.
    std::string es = src;
    const std::string desktop = "#version 330 core\n";
    if (es.compare(0, desktop.size(), desktop) == 0)
        es.replace(0, desktop.size(),
                   "#version 300 es\n"
                   "precision highp float;\n"
                   "precision highp int;\n"
                   "precision lowp sampler2DShadow;\n"
                   "precision lowp sampler2DArrayShadow;\n");
    // The shadow depth-only fragment shader declares no output; some ES
    // drivers refuse that.  Draw buffers are GL_NONE there, so a dummy
    // output that is never written is discarded anyway.
    if (type == GL_FRAGMENT_SHADER && es.find("out vec4") == std::string::npos)
        es.insert(es.find("void main"), "out vec4 wots2_dummy_out;\n");
    const char* esSrc = es.c_str();
    glShaderSource(sh, 1, &esSrc, nullptr);
#else
    glShaderSource(sh, 1, &src, nullptr);
#endif
    glCompileShader(sh);
    GLint ok = 0;
    glGetShaderiv(sh, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetShaderInfoLog(sh, sizeof(log), nullptr, log);
        fprintf(stderr, "[GS] shader error: %s\n", log);
    }
    return sh;
}

// GS colour (0x80 = 1.0) → float.
// GS colours.  A textured pixel is texel × colour with 0x80 meaning 1.0; an
// untextured one takes its RGB as it is (0xFF = full).  Alpha is 0x80 = 1.0
// either way.
static void unpack(u32 rgba, float out[4], bool textured = true) {
    const float scale = textured ? 128.0f : 255.0f;
    out[0] = (rgba & 0xFF) / scale;
    out[1] = ((rgba >> 8) & 0xFF) / scale;
    out[2] = ((rgba >> 16) & 0xFF) / scale;
    out[3] = ((rgba >> 24) & 0xFF) / 128.0f;
}


// ── The recorded frame ─────────────────────────────────────────────────────
enum class Op : u8 { FrameBegin, Clear, Blend, AlphaRef, Draw2D, DrawDepth, Begin3D, End3D, Mesh,
                     Fog, Bias, Overlay, Grab, TargetBegin, TargetEnd, Post };
enum : u8 { kHasZ = 1, kUvRect = 2, kFrameTex = 4, kSpan = 8 };
struct Cmd {
    Op  op;
    u8  prim = 0, flags = 0;
    bool lerp = false, lerpUv = false;  // (played in between) its vertices go part of the way from `match`
    u32 tex = 0, z = 0, first = 0;
    int count = 0, i = 0;
    int owner = -1;                     // a mesh: its Begin3D
    int match = -1;                     // the same draw in the frame before
    u32 who = 0;                        // Begin3D / Mesh: whose view it is (begin_3d's `who`; 0 = not said)
    float f[16] = {};                   // Begin3D: its matrix; Mesh: its box, lo xyz then hi xyz
    // Mesh performance paths: 0 = vertices in the frame pool, 1 = static
    // cached VAO (map), 2 = GPU-skinned cached VAO (i = pose index).
    u8 meshKind = 0;
    unsigned long long cacheKey = 0;
    const void* src = nullptr;          // cached kinds: local verts, to re-upload if evicted
};
// The world's view, sun and point lights of a frame (set_world), for the
// modern lighting.
struct WorldView {
    bool set = false;
    bool ambience = false, indoors = false, night = false;
    int day = 0, period = 0;
    std::vector<float> drips;           // n × {x, eave y, z, ground y}
    float wind[3] = {}, focus[3] = {};
    float ambient[3] = {1, 1, 1};
    float view[16], proj[16], sun[3], sunColour[3];
    std::vector<float> lights;          // n × {x, y, z, radius, r, g, b, 0}
};
struct SkinPose {
    float bones[56][16] = {};
    int boneCount = 0;
    hal::gs::SkinLight light = {};
    const float* posePtr = nullptr;     // dedup within a frame
};
struct Frame {
    std::vector<Cmd> cmds;
    std::vector<Vertex> v2;
    std::vector<Vertex3> v3;
    std::vector<SkinPose> skins;
    std::unordered_map<u64, std::vector<u32>> index;    // draws by what they are, in order
    WorldView world;
    int number = 0;                     // which game frame (for the dust's clock)
    void clear() {
        cmds.clear(); v2.clear(); v3.clear(); skins.clear(); index.clear();
        world.set = world.ambience = false;
        world.lights.clear();
        world.drips.clear();
    }
};
static Frame s_cur, s_prev;
static std::vector<u32> s_dead;         // textures to delete once the frame has been played
// The textures handed out and not yet given back.  A texture given back twice
// would delete whatever has been made under its number since (GL reuses
// them) — a map's wall, say, drawn black from then on; and a draw with one
// given back draws black.  Both are refused and told once.
static std::set<u32> s_live;
// Textures whose every texel is either clear or opaque (grass, leaves,
// fences).  Drawn with smooth filtering their edges come out part clear; blended
// there while writing depth, an edge took the colour of whatever had been drawn
// before it — often the clear colour, the fence behind not yet drawn — and
// kept it, since what lay behind could no longer draw there: a pale outline
// round every blade of grass (user's report, the magistrate's yard).
static std::set<u32> s_cutout;
// Textures whose every texel alpha is 255 (Beta 2): with vertex alpha
// >= 1 as well, the draw is proven opaque and may skip blend + discard
// (hal/alpha_opaque.h).  Filled by create_texture's alpha scan; a
// compressed (texture-pack) texture is never in here -- its alpha is
// not scanned, so it keeps the old path.
static std::set<u32> s_texOpaque;
// Beta 3: placeholder textures awaiting their real pixels under the
// sprite expansion budget (create_texture_placeholder).  Membership
// blocks mip generation (a chain built from the 1x1 placeholder would
// be stale after the fill) and is the liveness proof a queued fill
// checks before uploading into the id.
static std::set<u32> s_texPending;
static void (*s_texPumpHook)() = nullptr;
static bool s_overlayOn = false;
static void check_live(u32 tex, const char* what) {
    static std::set<u32> told;
    if (tex != 0 && !s_live.count(tex) && told.insert(tex).second)
        fprintf(stderr, "[GS] %s texture %u, which was given back (frame %d)\n", what, tex, s_frame);
}

// What the recording side knows of the state that outlives a frame (a list
// starts by putting it back, so that it can be played twice).
static float s_recClear[4] = {0, 0, 0, 1};
static int   s_recBlend = 0, s_recAlphaRef = 0;
static float s_recFog[4] = {0, 0, 0, 0}, s_recFogColor[3] = {0, 0, 0}, s_recFogBeforeTarget = 0;
static u32   s_recZ = kNoZ;
static bool  s_recWide = false;
static int   s_recOwner = -1;
static u32   s_recWho = 0;

static GLuint s_targetFbo = 0, s_targetTex = 0, s_targetDepth = 0;
static int s_targetSize = 0;
static float s_fogBeforeTarget = 0.0f;
static bool s_inTarget = false;


// ── Performance paths (Android SD680 arc, re-applied) ───────────────────────
// The bottleneck on the phone is CPU draw submission (~1000+ draws/frame):
// every draw used to re-upload its vertices into one shared VBO (a
// glBufferData orphan per draw, with the GPU still reading the previous
// contents) and re-issue the same texture/program/uniform state.  What
// helps, proven on device in the November arc:
//   - static map batches and skinned character batches live in persistent
//     VAO/VBOs, uploaded once (below);
//   - dynamic draws get a FRESH VBO per draw (gen+upload+draw+delete),
//     never glBufferSubData appends into a buffer with GPU reads pending
//     (that was a catastrophic regression on Adreno);
//   - redundant GL state changes are cached and skipped.
// [stats] instrumentation (bottom) measures logic/play/swap/gpu so the
// next phone log decides, instead of guessing.
struct MeshCacheEntry {
    GLuint vao = 0, vbo = 0;
    int count = 0;
    u32 tex = 0;
    bool vertOpaque = false;   // every vertex alpha >= 1 (Beta 2, scanned at upload)
    const void* src = nullptr;
    size_t bytes = 0;
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    int lastUse = 0;
};
static std::unordered_map<unsigned long long, MeshCacheEntry> s_staticCache, s_skinCache;
static size_t s_staticBytes = 0, s_skinBytes = 0;
static bool perf_env(const char* name) { return getenv(name) != nullptr; }

// [stats] accumulators, printed every ~5 s (see stats_tick).
struct Stats {
    double windowStart = 0;
    int frames = 0, pictures = 0;
    long draws = 0, culled = 0, verts = 0;
    long kindDraws[4] = {};            // map, model, sky, other
    double logicMs = 0, playMs = 0, swapMs = 0, gpuMs = 0;
    int gpuSamples = 0;
    long bufUploads = 0;
    double bufKB = 0;
    long staticHits = 0, skinHits = 0, skinDraws = 0;
    double staticSavedKB = 0;
    long draws2d = 0, glDraws2d = 0;   // recorded 2D cmds vs GL draws issued
    long break2d[4] = {};              // why a 2D run ended: tex, prim, z-presence, other op/state
    long instQuads = 0, instDraws = 0; // 0.6-claude: quads sent instanced vs instanced GL draws
    long fxCmds = 0, fxDraws = 0;     // 0.8: recorded DrawDepth (world-effect) cmds vs GL draws issued
    // Beta 5: why an fx run ended (the first cmd that could not join it):
    // texture, blend change, alphaRef change, other op/residual, lines
    // mismatch.  A run ended by the end of the list counts nothing, as
    // 2dbrk.  fxSkip = expanded primitives (triangles/line segments)
    // provably invisible and not drawn (exact-zero alpha, exact
    // degenerate triangle, bbox wholly offscreen).
    long fxBreak[5] = {};
    long fxSkip = 0;
    // Map draws by fragment-cost category (0.5, the Kakinuma gate anomaly):
    // 0 opaque, 1 cut-out (alpha discard + blended fringe, verts counted
    // twice for the two passes), 2 blended overlay (deferred group).
    long mapCatDraws[3] = {};
    long mapCatVerts[3] = {};
    // Beta 2 blend/discard lever: Mesh draws in the candidate category
    // (not overlay/cutout, Normal blend, classic kind, not in target)
    // vs the subset proven opaque and actually drawn blend-off with the
    // no-discard program; fogBlock = proven subset the fog-far gate
    // held back.  blendOff=<fast>/<category> in [stats].
    long blendOffDraws = 0, blendOffVerts = 0;
    long opaqueCatDraws = 0, opaqueCatVerts = 0;
    long fogBlockDraws = 0;
    // Beta 1 fase 1 instrumentasi: distribusi, bukan cuma rata-rata.
    std::vector<double> frameMsHist, gpuMsHist;
    long missedDeadline = 0;   // frame interval > 40 ms (30 fps) / > 20 (60)
    long texSwitch = 0, progSwitch = 0;
    double gpuPlayMs = 0, gpuBlitMs = 0; int gpuPhaseSamples = 0;
    long reallocs = 0; double reallocMs = 0, reallocMaxMs = 0;
    // Beta 3: sprite texture expansions in the window (count, RGBA KB,
    // CPU+upload ms) and how many the per-frame budget deferred.  This
    // is what proves or clears texture expansion as the stall suspect
    // (amakaze_chou ft max 1559 ms, logic-side, Beta 2 log).
    long texNew = 0, texDeferred = 0;
    double texKB = 0, texMs = 0;
    // Beta 4: attribute the rest of a stall window and count the new
    // levers.  arc = archive reads (count/KB/ms + decompressed-cache
    // hits), presQ/presB = present quad vs blit pictures, boOvl/boCut/
    // boDef = blend-off draws the Beta 4 subsets added (overlay Mesh,
    // cut-out first pass, deferred map overlay), mipGen/mipDef =
    // mip chains generated vs deferred by the byte budget, and the
    // per-window phase maxima (logic/pump/dead-texture deletion) so a
    // >200 ms frame names its phase instead of hiding in an average.
    long arcReads = 0, arcHits = 0;
    double arcKB = 0, arcMs = 0;
    long presQuad = 0, presBlit = 0;
    long boOvl = 0, boCut = 0, boDef = 0;
    long mipGen = 0, mipDef = 0;
    double logicMaxMs = 0, pumpMs = 0, pumpMaxMs = 0, deadMs = 0, deadMaxMs = 0;
    long deadTex = 0;
    long flashGuard = 0;  // Beta 6: empty transition frames held black
};
static Stats s_stats;
// Per-map perf summary (0.7, Claude report #6 suggestion 3): every
// gameplay [stats] window (draws >= 300) is filed under the current
// map, so the log itself names the worst location instead of needing
// a manual sweep.  A [perf] line is printed for any slow window
// (fps < 28) as it happens, a summary line when the map changes, and
// all maps at shutdown.  Windows spanning a transition file under
// the map current at tick time — close enough for locating trouble.
struct PerfAgg {
    std::vector<double> fps, gpu;
    double mapDrawsMax = 0;
    int slow = 0;
};
static std::map<std::string, PerfAgg> s_perfByMap;
static std::string s_mapName;
static int s_mapMergeBefore = 0, s_mapMergeAfter = 0;
static double perf_median(std::vector<double> v) {
    if (v.empty()) return -1.0;
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}
static void perf_summary_line(const std::string& name, const PerfAgg& a) {
    if (a.fps.empty())
        return;
    printf("[perf] summary map=%s windows=%zu fpsMin=%.1f fpsMed=%.1f "
           "gpuMed=%.1fms gpuMax=%.1fms mapDrawsMax=%.0f slowWindows=%d\n",
           name.c_str(), a.fps.size(),
           *std::min_element(a.fps.begin(), a.fps.end()), perf_median(a.fps),
           perf_median(a.gpu),
           a.gpu.empty() ? -1.0 : *std::max_element(a.gpu.begin(), a.gpu.end()),
           a.mapDrawsMax, a.slow);
    fflush(stdout);
}
static void perf_summary_all() {
    for (const auto& kv : s_perfByMap)
        perf_summary_line(kv.first, kv.second);
}
// Rolling GPU cost for the Android dynamic-resolution safety net, and a
// resident-texture audit (0.4): how much RGBA8 texture memory is live, so
// the ASTC question can be answered from the phone log instead of guessed.
static double s_gpuEmaMs = -1.0;
static double s_gpuEmaFastMs = -1.0, s_lastGpuMs = -1.0;
static hal::gs::FramePerf s_framePerf;
static void (*s_frameBeginHook)() = nullptr;
static double s_mapChangedMs = 0;
static std::unordered_map<u32, size_t> s_texBytes;
static size_t s_texResident = 0, s_texLargest = 0;
// Mipmaps (0.5): game textures uploaded RGBA8 with no mip chain, so a map
// texture minified 8-16x at 448-560 lines thrashes the texture cache —
// the prime suspect for scene-specific GPU blowouts (Kakinuma gate,
// map9: gpu 50-73 ms at draw counts other maps do in ~23 ms).  Generated
// lazily on a texture's first 3D draw, so 2D/HUD sheets never get them
// and stay sharp; max level capped so sub-rect bleeding inside a sheet
// stays bounded.  Toggleable live for A/B (gear menu).
#ifdef __ANDROID__
static bool s_mipmapOn = true;
#else
static bool s_mipmapOn = false;
#endif
static std::unordered_map<u32, std::pair<int, int>> s_texSize;
static std::set<u32> s_mipTex;
static int s_recentDraws = 0, s_playDraws = 0, s_playVerts = 0, s_playFx = 0;
static double stats_now() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}
static bool stats_enabled() {
#ifdef __ANDROID__
    return true;
#else
    static const bool on = perf_env("WOTS2_STATS");
    return on;
#endif
}
static void stats_buf(size_t bytes) {
    s_stats.bufUploads++;
    s_stats.bufKB += (double)bytes / 1024.0;
}

// Cached GL state.  Reset to "unknown" whenever code outside these helpers
// may have changed it (lighting/post passes, present, editor overlay).
static GLuint s_stateProg = 0, s_stateVao = 0, s_stateTex = 0;
static int s_stateDepthMask = -1, s_stateDepthTest = -1, s_stateBlendMode = -1;
static bool s_stateBlendOn = true;
static int s_stateBias = -999;
static std::unordered_map<u32, int> s_texWrap;   // tex -> wrap mode last set
static void state_reset() {
    s_stateProg = s_stateVao = s_stateTex = 0;
    s_stateDepthMask = s_stateDepthTest = s_stateBlendMode = -1;
    s_stateBias = -999;
    s_locs3d.cutoutSet = s_locsSkin.cutoutSet = -1;
    s_locs3dFast.cutoutSet = s_locsSkinFast.cutoutSet = -1;
    s_locsFx.cutoutSet = -1;
    s_locs3d.alphaRefSet = s_locsSkin.alphaRefSet = -1.0f;
    s_locs3dFast.alphaRefSet = s_locsSkinFast.alphaRefSet = -1.0f;
    s_locsFx.alphaRefSet = -1.0f;
}
static void use_program(GLuint prog) {
    if (s_stateProg != prog) {
        s_stats.progSwitch++;
        glUseProgram(prog);
        s_stateProg = prog;
    }
}
static void bind_vao(GLuint vao) {
    if (s_stateVao != vao) {
        glBindVertexArray(vao);
        s_stateVao = vao;
    }
}
static void bind_tex(u32 tex) {
    if (s_stateTex != tex) {
        s_stats.texSwitch++;
        glBindTexture(GL_TEXTURE_2D, tex);
        s_stateTex = tex;
    }
}
static void set_wrap(u32 tex, GLenum mode) {
    if (tex == s_white)
        return;
    auto it = s_texWrap.find(tex);
    if (it != s_texWrap.end() && it->second == (int)mode)
        return;
    bind_tex(tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, (GLint)mode);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, (GLint)mode);
    s_texWrap[tex] = (int)mode;
}
static void set_depth_mask(bool on) {
    if (s_stateDepthMask != (int)on) {
        glDepthMask(on ? GL_TRUE : GL_FALSE);
        s_stateDepthMask = (int)on;
    }
}
static void set_depth_test(bool on) {
    if (s_stateDepthTest != (int)on) {
        if (on) glEnable(GL_DEPTH_TEST); else glDisable(GL_DEPTH_TEST);
        s_stateDepthTest = (int)on;
    }
}

// Evict oldest entries (not used in the current/previous frame, so a
// recorded frame can never reference a deleted VAO) until under the cap.
// One sorted pass down to 90% of the cap (0.8): the old one-at-a-time
// full scan was quadratic when a map load inserted hundreds of batches
// into a full cache — part of the transition hitch, though the load
// itself (file decode, texture upload, NPC spawn in src/game) dominates.
static void cache_evict(std::unordered_map<unsigned long long, MeshCacheEntry>& cache,
                        size_t& total, size_t cap, size_t maxEntries) {
    if (total <= cap && cache.size() <= maxEntries)
        return;
    std::vector<std::pair<int, unsigned long long>> cand;
    cand.reserve(cache.size());
    for (const auto& kv : cache)
        if (kv.second.lastUse < s_frame - 1)
            cand.emplace_back(kv.second.lastUse, kv.first);
    std::sort(cand.begin(), cand.end());
    const size_t byteTarget = cap - cap / 10;
    const size_t entryTarget = maxEntries - maxEntries / 10;
    for (const auto& c : cand) {
        if (total <= byteTarget && cache.size() <= entryTarget)
            break;
        auto it = cache.find(c.second);
        if (it == cache.end())
            continue;
        glDeleteVertexArrays(1, &it->second.vao);
        glDeleteBuffers(1, &it->second.vbo);
        total -= it->second.bytes;
        cache.erase(it);
    }
}

// Upload (or reuse) a static batch.  At record time (upload=true) the
// caller's verts are alive and a mismatch re-uploads.  At play time
// (upload=false) Cmd.src is NEVER dereferenced (Beta 1, §2.2.5): the batch
// it pointed into may have been rebuilt or cleared after the cmd was
// recorded (fixedBatches rebuild, g_skinModels.clear() past 256 models,
// the previous frame's cmds played in between), so play only reuses the
// cache entry the record-time call made.  That entry cannot have been
// evicted in between: cache_evict only takes lastUse < s_frame - 1 and
// record/play of a cmd span at most the current and previous frame.
// A missing entry at play returns nullptr and the draw is skipped rather
// than reading freed memory.  Callers clamp the draw count to e->count.
static MeshCacheEntry* ensure_static(unsigned long long key, u32 tex,
                                     const hal::gs::Vtx3* verts, int count,
                                     bool upload = true) {
    auto it = s_staticCache.find(key);
    if (!upload) {
        if (it == s_staticCache.end())
            return nullptr;
        it->second.lastUse = s_frame;
        return &it->second;
    }
    if (it != s_staticCache.end() && it->second.src == verts && it->second.count == count &&
        it->second.tex == tex) {
        it->second.lastUse = s_frame;
        return &it->second;
    }
    MeshCacheEntry e;
    e.count = count;
    e.tex = tex;
    e.src = verts;
    e.bytes = (size_t)count * sizeof(Vertex3);
    e.lastUse = s_frame;
    std::vector<Vertex3> conv((size_t)count);
    e.vertOpaque = count > 0;
    for (int i = 0; i < count; i++) {
        float c[4];
        unpack(verts[i].rgba, c, tex != 0);
        e.vertOpaque = e.vertOpaque && hal::gs::alpha::vertex_alpha_full(verts[i].rgba);
        conv[(size_t)i] = {verts[i].x, verts[i].y, verts[i].z, verts[i].u, verts[i].v,
                           c[0], c[1], c[2], c[3]};
        const float pp[3] = {verts[i].x, verts[i].y, verts[i].z};
        for (int k = 0; k < 3; k++) {
            e.lo[k] = pp[k] < e.lo[k] ? pp[k] : e.lo[k];
            e.hi[k] = pp[k] > e.hi[k] ? pp[k] : e.hi[k];
        }
    }
    glGenVertexArrays(1, &e.vao);
    glBindVertexArray(e.vao);
    s_stateVao = e.vao;
    glGenBuffers(1, &e.vbo);
    glBindBuffer(GL_ARRAY_BUFFER, e.vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)e.bytes, conv.data(), GL_STATIC_DRAW);
    stats_buf(e.bytes);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex3), (void*)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex3), (void*)(3 * sizeof(float)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex3), (void*)(5 * sizeof(float)));
    if (it != s_staticCache.end()) {
        glDeleteVertexArrays(1, &it->second.vao);
        glDeleteBuffers(1, &it->second.vbo);
        s_staticBytes -= it->second.bytes;
        it->second = e;
    } else {
        it = s_staticCache.emplace(key, e).first;
    }
    s_staticBytes += e.bytes;
    cache_evict(s_staticCache, s_staticBytes, 32u << 20, 4096);
    auto again = s_staticCache.find(key);
    return again == s_staticCache.end() ? nullptr : &again->second;
}

static MeshCacheEntry* ensure_skin(unsigned long long key, u32 tex,
                                   const hal::gs::SkinVtx* verts, int count,
                                   bool upload = true) {
    auto it = s_skinCache.find(key);
    if (!upload) {          // play time: never dereference Cmd.src (above)
        if (it == s_skinCache.end())
            return nullptr;
        it->second.lastUse = s_frame;
        return &it->second;
    }
    if (it != s_skinCache.end() && it->second.src == verts && it->second.count == count &&
        it->second.tex == tex) {
        it->second.lastUse = s_frame;
        return &it->second;
    }
    MeshCacheEntry e;
    e.count = count;
    e.tex = tex;
    e.src = verts;
    e.bytes = (size_t)count * sizeof(hal::gs::SkinVtx);
    e.lastUse = s_frame;
    e.vertOpaque = count > 0;
    for (int i = 0; i < count && e.vertOpaque; i++)
        e.vertOpaque = hal::gs::alpha::vertex_alpha_full(verts[i].rgba);
    glGenVertexArrays(1, &e.vao);
    glBindVertexArray(e.vao);
    s_stateVao = e.vao;
    glGenBuffers(1, &e.vbo);
    glBindBuffer(GL_ARRAY_BUFFER, e.vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)e.bytes, verts, GL_STATIC_DRAW);
    stats_buf(e.bytes);
    const GLsizei stride = (GLsizei)sizeof(hal::gs::SkinVtx);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 4, GL_FLOAT, GL_FALSE, stride, (void*)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 4, GL_FLOAT, GL_FALSE, stride, (void*)(4 * sizeof(float)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 2, GL_FLOAT, GL_FALSE, stride, (void*)(8 * sizeof(float)));
    glEnableVertexAttribArray(3);
    glVertexAttribPointer(3, 4, GL_UNSIGNED_BYTE, GL_FALSE, stride, (void*)(10 * sizeof(float)));
    glEnableVertexAttribArray(4);
    glVertexAttribPointer(4, 3, GL_FLOAT, GL_FALSE, stride, (void*)(11 * sizeof(float)));
    glEnableVertexAttribArray(5);
    glVertexAttribIPointer(5, 2, GL_INT, stride, (void*)(14 * sizeof(float)));
    if (it != s_skinCache.end()) {
        glDeleteVertexArrays(1, &it->second.vao);
        glDeleteBuffers(1, &it->second.vbo);
        s_skinBytes -= it->second.bytes;
        it->second = e;
    } else {
        it = s_skinCache.emplace(key, e).first;
    }
    s_skinBytes += e.bytes;
    cache_evict(s_skinCache, s_skinBytes, 16u << 20, 4096);
    auto again = s_skinCache.find(key);
    return again == s_skinCache.end() ? nullptr : &again->second;
}

// A fresh VBO for one dynamic draw: gen + upload + draw + delete.  The
// caller draws (twice for a cut-out fringe) between make and drop.
static void attribs3() {
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex3), (void*)0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex3), (void*)(3 * sizeof(float)));
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex3), (void*)(5 * sizeof(float)));
}
static GLuint fresh_vbo3(const Vertex3* v, int count) {
    bind_vao(s_vao3d);
    GLuint buf = 0;
    glGenBuffers(1, &buf);
    glBindBuffer(GL_ARRAY_BUFFER, buf);
    const size_t bytes = (size_t)count * sizeof(Vertex3);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)bytes, v, GL_STREAM_DRAW);
    stats_buf(bytes);
    attribs3();
    return buf;
}
static GLuint fresh_vbo2(const Vertex* v, int count) {
    bind_vao(s_vao);
    GLuint buf = 0;
    glGenBuffers(1, &buf);
    glBindBuffer(GL_ARRAY_BUFFER, buf);
    const size_t bytes = (size_t)count * sizeof(Vertex);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)bytes, v, GL_STREAM_DRAW);
    stats_buf(bytes);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)(2 * sizeof(float)));
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)(4 * sizeof(float)));
    return buf;
}
static GLuint fresh_vbo2batch(const Vertex2dBatch* v, int count) {
    bind_vao(s_vao2dBatch);
    GLuint buf = 0;
    glGenBuffers(1, &buf);
    glBindBuffer(GL_ARRAY_BUFFER, buf);
    const size_t bytes = (size_t)count * sizeof(Vertex2dBatch);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)bytes, v, GL_STREAM_DRAW);
    stats_buf(bytes);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex2dBatch), (void*)0);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex2dBatch), (void*)(2 * sizeof(float)));
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex2dBatch), (void*)(4 * sizeof(float)));
    glVertexAttribPointer(3, 1, GL_FLOAT, GL_FALSE, sizeof(Vertex2dBatch), (void*)(8 * sizeof(float)));
    glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex2dBatch), (void*)(9 * sizeof(float)));
    return buf;
}
// One fresh instance buffer for a mass quad run (0.6-claude): base corner
// sequence (strip or fan, persistent) at location 0, per-instance quad
// attributes at 1..10 with divisor 1.  One upload per run, never repeated
// glBufferSubData appends.
static GLuint fresh_vbo2inst(const Vertex2dInst* v, int count, bool fan) {
    bind_vao(s_vao2dInst);
    glBindBuffer(GL_ARRAY_BUFFER, fan ? s_vbo2dInstFan : s_vbo2dInstStrip);
    glVertexAttribPointer(0, 1, GL_FLOAT, GL_FALSE, sizeof(float), (void*)0);
    glVertexAttribDivisor(0, 0);
    GLuint buf = 0;
    glGenBuffers(1, &buf);
    glBindBuffer(GL_ARRAY_BUFFER, buf);
    const size_t bytes = (size_t)count * sizeof(Vertex2dInst);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)bytes, v, GL_STREAM_DRAW);
    stats_buf(bytes);
    const GLsizei stride = (GLsizei)sizeof(Vertex2dInst);
    const int sizes[10] = {4, 4, 4, 4, 4, 4, 4, 4, 1, 4};
    size_t off = 0;
    for (int i = 0; i < 10; i++) {
        glVertexAttribPointer((GLuint)(1 + i), sizes[i], GL_FLOAT, GL_FALSE, stride, (void*)off);
        glVertexAttribDivisor((GLuint)(1 + i), 1);
        off += (size_t)sizes[i] * sizeof(float);
    }
    return buf;
}
static void drop_fresh(GLuint buf) { glDeleteBuffers(1, &buf); }

static Cmd& push(Op op) {
    s_cur.cmds.emplace_back();
    s_cur.cmds.back().op = op;
    return s_cur.cmds.back();
}
static GLenum gl_prim(u8 prim) {
    using hal::gs::Prim;
    return (Prim)prim == Prim::Lines ? GL_LINES : (Prim)prim == Prim::Triangles ? GL_TRIANGLES
         : (Prim)prim == Prim::TriangleFan ? GL_TRIANGLE_FAN : GL_TRIANGLE_STRIP;
}
static void apply_blend(int mode) {
    if (s_stateBlendMode == mode && s_stateBlendOn)
        return;
    if (!s_stateBlendOn) {
        glEnable(GL_BLEND);
        s_stateBlendOn = true;
    }
    s_stateBlendMode = mode;
    using hal::gs::Blend;
    switch ((Blend)mode) {
    case Blend::Normal:
        glBlendEquation(GL_FUNC_ADD);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
        break;
    case Blend::Additive:
        glBlendEquation(GL_FUNC_ADD);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE);
        break;
    case Blend::Subtractive:
        glBlendEquation(GL_FUNC_REVERSE_SUBTRACT);
        glBlendFunc(GL_SRC_ALPHA, GL_ONE);
        break;
    }
}
// Beta 2 proven-opaque lever: blend off for one draw (or a run of
// them -- the state stays off across consecutive fast draws and is
// restored by blend_restore() before anything that blends: a non-fast
// Mesh, the deferred overlay flush, state_2d).  The recorded blend
// mode is untouched, so restoring is just re-enabling; apply_blend
// also re-enables when a Blend op arrives while off.  Never used
// inside the target texture, where blend is off by design.
// Kill switch: WOTS2_NO_BLENDOFF (read lazily, so the Android glue can
// setenv it before the game starts) or hal::gs::set_blend_off(false)
// (settings debug_no_blendoff, live).
static bool s_blendOffOn = true;
static bool blend_off_enabled() {
    static const bool envOff = getenv("WOTS2_NO_BLENDOFF") != nullptr;
    return s_blendOffOn && !envOff;
}
static void blend_off() {
    if (s_stateBlendOn) {
        glDisable(GL_BLEND);
        s_stateBlendOn = false;
    }
}
static void blend_restore() {
    if (!s_stateBlendOn) {
        glEnable(GL_BLEND);
        s_stateBlendOn = true;
    }
}
static void set_filter(GLuint tex) {
    glBindTexture(GL_TEXTURE_2D, tex);
    s_stateTex = tex;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    s_texWrap[tex] = GL_CLAMP_TO_EDGE;
}
// Generate a capped mip chain for a texture about to be drawn in 3D
// (first use only).  Own frame/target textures and small textures are
// left alone; a texture only ever drawn in 2D never reaches here.
// Mip generation budget (0.7): on a map's first frames every texture
// is new, so lazy generation fired for all of them in one play — a
// GPU hitch stacked on the loading transition.  Cap generations per
// played picture; the rest stay LINEAR for a frame or two and are
// retried on their next draw.  Kill switch: WOTS2_NO_MIP_BUDGET.
static int s_mipBudget = 1 << 30;
// Beta 4: the count budget alone let 24 chains of up to 1024x1024
// generate in one transition picture (gpuP95 45 ms in the Beta 3
// amakaze stall window).  A texel budget spreads the same work over
// a few pictures; textures waiting stay LINEAR, exactly as the
// count budget already left them.  At least one chain a picture
// always generates, so the queue drains.
static long s_mipTexelBudget = 1L << 40;
static int s_mipGenThisPlay = 0;
// Anisotropic filtering for mipmapped 3D textures (Beta 1, §2.4 lever):
// grazing map surfaces (the bugyosyo gate road/walls) are exactly where
// aniso helps texture-cache behaviour, but its cost on Adreno 610 is
// unmeasured — so it is OFF by default.  WOTS2_ANISO=<level> (desktop A/B)
// or hal::gs::set_anisotropy() (the Android glue, once wired to a setting)
// turns it on; the level is clamped to the GPU's maximum.  Compressed
// texture-pack textures keep their own chain and are not touched here.
static float s_anisoLevel = [] {
    const char* e = getenv("WOTS2_ANISO");
    return e ? (float)atof(e) : 1.0f;
}();
static std::set<u32> s_anisoTex;    // textures the level was applied to
static void apply_aniso(u32 tex) {
    if (s_anisoLevel <= 1.0f || s_anisoTex.count(tex))
        return;
    static float maxAniso = -1.0f;
    if (maxAniso < 0.0f) {
        maxAniso = 1.0f;
        // GL_EXT_texture_filter_anisotropic (core-ish on Adreno/Mesa):
        // 0x84FF = MAX_TEXTURE_MAX_ANISOTROPY_EXT.  Querying an unknown
        // enum is a GL error, not a crash, and leaves maxAniso at 1.
        GLfloat v = 1.0f;
        glGetFloatv(0x84FF, &v);
        if (v > 1.0f)
            maxAniso = v;
        printf("[GS] anisotropy: requested %.1fx, GPU max %.1fx\n",
               (double)s_anisoLevel, (double)maxAniso);
        fflush(stdout);
    }
    const float level = s_anisoLevel > maxAniso ? maxAniso : s_anisoLevel;
    if (level <= 1.0f)
        return;
    bind_tex(tex);
    glTexParameterf(GL_TEXTURE_2D, 0x84FE, level);  // TEXTURE_MAX_ANISOTROPY_EXT
    s_anisoTex.insert(tex);
}
static void maybe_mipmap(u32 tex) {
    if (!s_mipmapOn || tex == 0 || tex == s_white || tex == s_grabTex ||
        tex == s_targetTex || s_texPending.count(tex))
        return;   // Beta 3: no mip chain from a placeholder's pixels
    if (s_mipTex.count(tex)) {
        apply_aniso(tex);   // (level may have been turned on after the chain)
        return;
    }
    // Budget leak fixed (Beta 1): eligibility is checked BEFORE spending
    // budget — a small/unknown texture used to burn one of the 24 slots
    // and make a big map texture wait a picture for its chain.
    auto it = s_texSize.find(tex);
    if (it == s_texSize.end())
        return;
    const int w = it->second.first, h = it->second.second;
    if (w < 16 || h < 16)
        return;
    if (s_mipBudget <= 0) {
        s_stats.mipDef++;  // Beta 7: chain budget habis tercatat
        return;
    }
    if (s_mipGenThisPlay > 0 && (long)w * (long)h > s_mipTexelBudget) {
        s_stats.mipDef++;
        return;
    }
    s_mipBudget--;
    s_mipTexelBudget -= (long)w * (long)h;
    s_mipGenThisPlay++;
    s_stats.mipGen++;
    bind_tex(tex);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, 4);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR_MIPMAP_LINEAR);
    glGenerateMipmap(GL_TEXTURE_2D);
    apply_aniso(tex);
    s_mipTex.insert(tex);
    // Resident accounting: levels 1..4 add roughly a third.
    size_t extra = 0;
    for (int l = 1; l <= 4; l++) {
        const int lw = w >> l, lh = h >> l;
        if (lw < 1 || lh < 1)
            break;
        extra += (size_t)lw * (size_t)lh * 4;
    }
    if (auto b = s_texBytes.find(tex); b != s_texBytes.end()) {
        b->second += extra;
        s_texResident += extra;
    }
}

// The shape and size of the frame to draw into, from what was asked for and
// the window; its buffers are made again when they change.
static void size_frame() {
    int winW = 0, winH = 0;
    SDL_GL_GetDrawableSize(s_window, &winW, &winH);
    if (winW < 1 || winH < 1)
        winW = s_width * 2, winH = s_width * 2 * 3 / 4;
    float aspect = 4.0f / 3.0f;
    if (s_video.aspect > 0.0f)
        aspect = s_video.aspect;
    else if (s_video.aspect < 0.0f)
        aspect = (float)winW / (float)winH;
    aspect = aspect < 4.0f / 3.0f ? 4.0f / 3.0f : aspect > 3.6f ? 3.6f : aspect;
    s_lw = (float)s_width * aspect / (4.0f / 3.0f);
    s_xoff = (s_lw - (float)s_width) / 2.0f;
    int h = s_video.height;
    if (h <= 0) {
        h = winH;
        if (s_video.aspect > 0.0f && (float)winW / aspect < (float)h)
            h = (int)((float)winW / aspect);
    }
    h = h < 224 ? 224 : h > 4320 ? 4320 : h;
    // (Without a shape asked for, the frame keeps the PS2's: 640 × 448, shown as 4:3.)
    int w = s_video.aspect == 0.0f ? (int)lroundf((float)h * (float)s_width / (float)s_height)
                                   : (int)lroundf((float)h * aspect);
    if (w == s_allocW && h == s_allocH)
        return;
    const double reallocT0 = stats_now();
    s_physW = s_allocW = w;
    s_physH = s_allocH = h;
    glBindTexture(GL_TEXTURE_2D, s_fboTex);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindTexture(GL_TEXTURE_2D, s_depth);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, w, h, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
    if (s_distTex != 0) {
        s_distW = w;
        s_distH = h;
        glBindTexture(GL_TEXTURE_2D, s_distTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, w, h, 0, GL_RED, GL_FLOAT, nullptr);
    }
    if (s_lastTex != 0) {
        glBindTexture(GL_TEXTURE_2D, s_lastTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    }
    const double reallocMs = stats_now() - reallocT0;
    s_stats.reallocs++;
    s_stats.reallocMs += reallocMs;
    if (reallocMs > s_stats.reallocMaxMs) s_stats.reallocMaxMs = reallocMs;
    if (s_frame > 0)
        printf("[fbo] realloc %d x %d in %.2f ms (frame %d)\n", w, h, reallocMs, s_frame);
}

// ── Modern lighting (hal::gs::Lighting) ──────────────────────────────────
// None of it is the PS2's.  It is played on top of the recorded frame, and
// only in a frame that says where the world's camera, sun and lights are
// (set_world, from the map's draw):
//   - before the list is played, everything drawn as a Model (characters,
//     swords, objects) is drawn once more, depth only, as seen from the sun:
//     a shadow map over the middle of the view.  The map and the models then
//     look it up per pixel and darken where it is in shadow — less where the
//     baked lighting has made them dark already;
//   - the map's point lights add a pool of light round them on the map;
//   - when the world is drawn (world_post), ambient occlusion is worked out
//     from the depth buffer (normals from the depths round a pixel, twelve
//     samples in a disc: McGuire's "scalable ambient obscurance"), bright
//     pixels are blurred into a glow, and a grade is laid over the picture.
static hal::gs::Lighting s_light;      // what is drawn with: the settings, the mood of the moment applied
static hal::gs::Lighting s_base;       // the settings as set (what lighting() answers)
static bool  s_litFrame = false;        // this play: the world's lights are known

static GLuint s_rainFbo = 0, s_rainTex = 0;
static float s_rain = 0.0f, s_wet = 0.0f;   // the weather now
static double s_weatherClock = -1.0;
static GLuint s_lanternFbo = 0, s_lanternTex = 0;

static GLuint s_programShadow = 0, s_shadowFbo = 0, s_shadowTex = 0, s_noShadowTex = 0;
static GLint s_uShadowMvp = -1;
static int s_shadowAlloc = 0;
static GLuint s_emptyVao = 0, s_pAo = 0, s_pBright = 0, s_pBlur = 0, s_pComp = 0, s_pRays = 0;
static GLuint s_postFbo = 0, s_postTex = 0, s_aoFbo = 0, s_aoTex = 0, s_bloomFbo[2] = {}, s_bloomTex[2] = {};
static GLuint s_raysFbo = 0, s_raysTex = 0;
static int s_postW = 0, s_postH = 0;
static bool s_writeDist = false;        // this play: 3D views of the world write it
static bool s_viewDist = false;         // the 3D view being played writes distances
static void dist_buffers(bool on) {
    static const GLenum both[2] = {GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1};
    if (s_writeDist && !s_inTarget)
        glDrawBuffers(on ? 2 : 1, both);
}

static const char* kShadowVs = R"(#version 330 core
layout(location = 0) in vec3 aPos;
layout(location = 1) in vec2 aUv;
uniform mat4 uMvp;
out vec2 vUv;
void main() { vUv = aUv; gl_Position = uMvp * vec4(aPos, 1.0); }
)";
static const char* kShadowFs = R"(#version 330 core
in vec2 vUv;
uniform sampler2D uTex;
void main() { if (texture(uTex, vUv).a < 0.5) discard; }
)";
static const char* kScreenVs = R"(#version 330 core
out vec2 vUv;
void main() {
    vec2 p = vec2((gl_VertexID << 1) & 2, gl_VertexID & 2);
    vUv = p;
    gl_Position = vec4(p * 2.0 - 1.0, 0.0, 1.0);
}
)";
// (Depth → distance: the depth buffer holds (ndc + 1) / 2 of a projection
// whose clip z = z·A + B and clip w = −z.)
static const char* kAoFs = R"(#version 330 core
in vec2 vUv;
out vec4 o;
uniform sampler2D uDistT;   // distance from the eye (huge: nothing of the world)
uniform vec4 uProj;         // proj[0], proj[5]
uniform float uXScale;
uniform vec3 uAo;           // radius, strength, the frame's height in pixels
uniform vec2 uTexel;        // a pixel of the frame
float dist(vec2 uv) { return texture(uDistT, uv).r; }
vec3 at(vec2 uv, float z) { return vec3((uv.x * 2.0 - 1.0) / uXScale * z / uProj.x, (uv.y * 2.0 - 1.0) * z / uProj.y, -z); }
vec3 view(vec2 uv) { return at(uv, dist(uv)); }
void main() {
    // (This pass is half the frame's size: a pixel's centre lies on the border
    // of two of the distance buffer's, and nearest sampling flipped between
    // them — rows and columns where the normal collapsed and a flat floor
    // shaded itself in stripes.  Work from a whole texel's centre.)
    vec2 c = (floor(vUv / uTexel) + 0.5) * uTexel;
    if (dist(c) > 1e8) { o = vec4(1.0); return; }
    vec3 P = view(c);
    vec3 x1 = view(c + vec2(uTexel.x, 0.0)) - P, x2 = P - view(c - vec2(uTexel.x, 0.0));
    vec3 y1 = view(c + vec2(0.0, uTexel.y)) - P, y2 = P - view(c - vec2(0.0, uTexel.y));
    vec3 N = normalize(cross(abs(x1.z) < abs(x2.z) ? x1 : x2, abs(y1.z) < abs(y2.z) ? y1 : y2));
    if (dot(N, P) > 0.0) N = -N;
    float r = uAo.x, z = -P.z;
    float px = min(r * uProj.y / z * 0.5 * uAo.z, uAo.z * 0.1);
    if (px < 1.5) { o = vec4(1.0); return; }
    float noise = fract(52.9829189 * fract(dot(gl_FragCoord.xy, vec2(0.06711056, 0.00583715))));
    // Alchemy AO (McGuire et al. 2011): each sample counts by how far it rises
    // above the surface's plane, over its distance squared, fading out at the
    // radius; a bias by distance keeps a flat floor from shading itself.
    const int n = 16;
    float sum = 0.0;
    for (int i = 0; i < n; i++) {
        float a = (float(i) + 0.5) / float(n);
        float angle = a * 6.2831853 * 7.0 + noise * 6.2831853;
        vec2 uv = (floor((c + vec2(cos(angle), sin(angle)) * (a * px) * uTexel) / uTexel) + 0.5) * uTexel;
        float dq = dist(uv);
        if (dq > 1e8) continue;
        vec3 v = at(uv, dq) - P;
        float vv = dot(v, v);
        if (vv > r * r) continue;
        float fall = 1.0 - vv / (r * r);
        sum += max(dot(v, N) - 0.004 * z, 0.0) / (vv + 0.002 * r * r) * fall;
    }
    // Strength scales the darkening (0 none, 1 as meant, 2 twice as much).
    float dark = clamp(sum * 2.0 * r / float(n), 0.0, 1.0) * 0.8;
    o = vec4(max(1.0 - dark * max(uAo.y, 0.0), 0.15));
}
)";
static const char* kBrightFs = R"(#version 330 core
in vec2 vUv;
out vec4 o;
uniform sampler2D uColor, uDepthT;
uniform vec2 uTexel;
uniform float uThreshold;
void main() {
    // (Only what is in the world glows: the sky, at the far plane, would
    // turn white.)
    if (texture(uDepthT, vUv).r >= 0.9999) { o = vec4(0.0, 0.0, 0.0, 1.0); return; }
    vec3 c = (texture(uColor, vUv + vec2(-0.5, -0.5) * uTexel).rgb + texture(uColor, vUv + vec2(0.5, -0.5) * uTexel).rgb +
              texture(uColor, vUv + vec2(-0.5, 0.5) * uTexel).rgb + texture(uColor, vUv + vec2(0.5, 0.5) * uTexel).rgb) * 0.25;
    float l = max(c.r, max(c.g, c.b));
    o = vec4(c * smoothstep(uThreshold, uThreshold + 0.18, l), 1.0);
}
)";
// God rays: from each pixel towards the sun on the screen, what is sky and
// bright along the way, fading step by step (half size).
static const char* kRaysFs = R"(#version 330 core
in vec2 vUv;
out vec4 o;
uniform sampler2D uColor, uDepthT;
uniform vec2 uSun;
uniform vec4 uRay;          // reach, decay, strength, the frame's width / height
void main() {
    const int n = 48;
    vec2 step_ = (vUv - uSun) * uRay.x / float(n);
    vec2 uv = vUv;
    float fall = 1.0;
    vec3 sum = vec3(0.0);
    for (int i = 0; i < n; i++) {
        uv -= step_;
        if (uv.x < 0.0 || uv.x > 1.0 || uv.y < 0.0 || uv.y > 1.0)
            break;
        float sky = step(1e8, texture(uDepthT, uv).r);     // (the distance buffer: the sky writes none)
        vec3 c = texture(uColor, uv).rgb;
        float bright = max(dot(c, vec3(0.3, 0.59, 0.11)) - 0.6, 0.0);
        sum += c * sky * bright * fall;
        fall *= uRay.y;
    }
    vec2 q = vUv - uSun;
    q.x *= uRay.w;
    // (Shafts show over what stands against the sky; on the sky itself they
    // would only wash it out.)
    float skyHere = step(1e8, texture(uDepthT, vUv).r);
    o = vec4(sum / float(n) * uRay.z * 7.0 * mix(1.0, 0.25, skyHere) * (1.0 - smoothstep(0.0, 1.0, length(q))), 1.0);
}
)";

static const char* kBlurFs = R"(#version 330 core
in vec2 vUv;
out vec4 o;
uniform sampler2D uColor;
uniform vec2 uStep;
void main() {
    const float w[5] = float[](0.227027, 0.1945946, 0.1216216, 0.054054, 0.016216);
    vec3 c = texture(uColor, vUv).rgb * w[0];
    for (int i = 1; i < 5; i++)
        c += (texture(uColor, vUv + uStep * float(i)).rgb + texture(uColor, vUv - uStep * float(i)).rgb) * w[i];
    o = vec4(c, 1.0);
}
)";
static const char* kCompFs = R"(#version 330 core
in vec2 vUv;
out vec4 o;
uniform sampler2D uColor, uAoT, uBloom, uDistT;
uniform vec2 uAoTexel;
uniform vec4 uOn;           // ao, bloom strength, grade, the frame's width / height
uniform vec4 uGrade;        // contrast, saturation, warmth, vignette
uniform float uBright;      // the mood's brightness
uniform float uAoView;      // (debug, WOTS2_AO_VIEW: the occlusion alone)
uniform vec4 uDof;          // strength (0 off), focus distance (0: the middle's), the frame's height
uniform sampler2D uRays;
uniform vec3 uRaysOn;       // the sun's colour × strength (0: none)
// Depth of field (photo mode): a disc of samples as wide as how far this
// pixel is from the distance in focus; a sample nearer than the focus is
// let spread over what is behind it, one behind is not let bleed forward.
vec3 dof(vec3 c, float z) {
    float focus = uDof.y > 0.0 ? uDof.y : texture(uDistT, vec2(0.5)).r;
    focus = min(focus, 300.0);
    float radius = clamp(abs(z - focus) / max(focus, 0.5), 0.0, 1.0) * uDof.x * uDof.z * 0.012;
    if (radius < 0.5)
        return c;
    vec2 px = 1.0 / vec2(textureSize(uColor, 0));
    vec3 sum = c;
    float weight = 1.0;
    for (int i = 0; i < 24; i++) {
        float a = float(i) * 2.39996, r = sqrt((float(i) + 0.5) / 24.0) * radius;
        vec2 uv = vUv + vec2(cos(a), sin(a)) * r * px;
        float zs = texture(uDistT, uv).r;
        float w = zs < z ? clamp(abs(zs - focus) / max(focus, 0.5) * uDof.x * uDof.z * 0.012 / max(r, 1.0), 0.0, 1.0)
                         : 1.0;
        sum += texture(uColor, uv).rgb * w;
        weight += w;
    }
    return sum / weight;
}
void main() {
    vec4 frame = texture(uColor, vUv);
    vec3 c = frame.rgb;
    float z = texture(uDistT, vUv).r;
    if (uAoView > 1.5) { o = vec4(z > 1e8 ? vec3(1.0, 0.0, 1.0) : vec3(fract(z / 10.0)), 1.0); return; }
    if (uDof.x > 0.0)
        c = dof(c, min(z, 1e4));
    if (uOn.x > 0.5 && z < 1e8) {
        // (The occlusion was made at half size and is noisy: a blur that
        // keeps to surfaces at about the same distance.)
        float sum = 0.0, weight = 0.0;
        for (int i = 0; i < 4; i++)
            for (int j = 0; j < 4; j++) {
                vec2 uv = vUv + (vec2(i, j) - 1.5) * uAoTexel;
                float w = max(0.0, 1.0 - abs(texture(uDistT, uv).r - z) / (0.04 * z + 0.05));
                sum += texture(uAoT, uv).r * w;
                weight += w;
            }
        float ao = weight > 0.001 ? sum / weight : texture(uAoT, vUv).r;
        c *= ao;
        if (uAoView > 0.5) { o = vec4(vec3(ao), 1.0); return; }
    }
    c *= uBright;
    c += texture(uBloom, vUv).rgb * uOn.y;
    if (uRaysOn.x + uRaysOn.y + uRaysOn.z > 0.0)
        c += texture(uRays, vUv).rgb * uRaysOn;
    if (uOn.z > 0.5) {
        c = clamp(c, 0.0, 1.0);
        float l = dot(c, vec3(0.2126, 0.7152, 0.0722));
        c = mix(vec3(l), c, uGrade.y);
        c = clamp(c, 0.0, 1.0);
        c = mix(c, c * c * (3.0 - 2.0 * c), uGrade.x);
        c *= vec3(1.0 + 0.08 * uGrade.z, 1.0 + 0.02 * uGrade.z, 1.0 - 0.08 * uGrade.z);
        vec2 q = vUv - 0.5;
        q.x *= uOn.w / 1.7778;
        c *= 1.0 - uGrade.w * smoothstep(0.15, 0.75, dot(q, q) * 2.2);
    }
    o = vec4(clamp(c, 0.0, 1.0), frame.a);
}
)";

static GLuint link_program(const char* vsSrc, const char* fsSrc) {
    GLuint vs = compile(GL_VERTEX_SHADER, vsSrc), fs = compile(GL_FRAGMENT_SHADER, fsSrc);
    GLuint p = glCreateProgram();
    glAttachShader(p, vs);
    glAttachShader(p, fs);
    glLinkProgram(p);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint ok = 0;
    glGetProgramiv(p, GL_LINK_STATUS, &ok);
    if (!ok) {
        char log[512];
        glGetProgramInfoLog(p, sizeof log, nullptr, log);
        fprintf(stderr, "[GS] link error: %s\n", log);
    }
    return p;
}
static GLuint colour_target(GLuint& fbo, GLuint& tex, int w, int h, GLenum format) {
    if (fbo == 0) {
        glGenFramebuffers(1, &fbo);
        glGenTextures(1, &tex);
        set_filter(tex);
    }
    glBindTexture(GL_TEXTURE_2D, tex);
    glTexImage2D(GL_TEXTURE_2D, 0, format, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, tex, 0);
    return fbo;
}
static bool s_lightingHeld = false;     // F3
static bool lighting_wanted() {
    return !s_lightingHeld && (s_light.shadows || s_light.ao || s_light.lanterns || s_light.bloom > 0.0f || s_light.grade ||
                               s_light.dof > 0.0f || s_light.weather != 1 || s_light.godRays > 0.0f);
}
static void lighting_init() {
    if (s_programShadow != 0)
        return;
    s_programShadow = link_program(kShadowVs, kShadowFs);
    glUseProgram(s_programShadow);
    s_uShadowMvp = glGetUniformLocation(s_programShadow, "uMvp");
    glUniform1i(glGetUniformLocation(s_programShadow, "uTex"), 0);
    s_pAo = link_program(kScreenVs, kAoFs);
    s_pBright = link_program(kScreenVs, kBrightFs);
    s_pBlur = link_program(kScreenVs, kBlurFs);
    s_pComp = link_program(kScreenVs, kCompFs);
    s_pRays = link_program(kScreenVs, kRaysFs);
    glUseProgram(s_pRays);
    glUniform1i(glGetUniformLocation(s_pRays, "uColor"), 0);
    glUniform1i(glGetUniformLocation(s_pRays, "uDepthT"), 1);
    glUseProgram(s_pComp);
    glUniform1i(glGetUniformLocation(s_pComp, "uRays"), 4);
    glUniform1i(glGetUniformLocation(s_pComp, "uColor"), 0);
    glUniform1i(glGetUniformLocation(s_pComp, "uAoT"), 1);
    glUniform1i(glGetUniformLocation(s_pComp, "uBloom"), 2);
    glUniform1i(glGetUniformLocation(s_pComp, "uDistT"), 3);
    glGenVertexArrays(1, &s_emptyVao);
    glUseProgram(s_program);
}

// The sun's view: a box `reach` each way round a point ahead of the camera,
// `deep` along the light; its middle moves in whole texels so that the
// shadows' edges do not crawl as the camera moves.
static void shadow_matrix(const WorldView& w, float* m) {
    const float* v = w.view;
    const float ax[3] = {v[0], v[4], v[8]}, ay[3] = {v[1], v[5], v[9]}, az[3] = {v[2], v[6], v[10]};
    float eye[3], C[3];
    for (int k = 0; k < 3; k++)
        eye[k] = -(v[12] * ax[k] + v[13] * ay[k] + v[14] * az[k]);
    const float e = s_light.shadowReach, deep = 60.0f;
    for (int k = 0; k < 3; k++)
        C[k] = eye[k] - az[k] * e * 0.7f;
    float L[3] = {w.sun[0], w.sun[1], w.sun[2]};
    float len = sqrtf(L[0] * L[0] + L[1] * L[1] + L[2] * L[2]);
    if (len < 0.001f) { L[0] = 0.3f; L[1] = 1.0f; L[2] = 0.2f; len = sqrtf(1.13f); }
    for (float& x : L) x /= len;
    if (L[1] < 0.3f) {      // never so low that the shadows run off to the horizon
        L[1] = 0.3f;
        len = sqrtf(L[0] * L[0] + L[1] * L[1] + L[2] * L[2]);
        for (float& x : L) x /= len;
    }
    const float F[3] = {-L[0], -L[1], -L[2]};
    float R[3] = {F[2], 0.0f, -F[0]};
    len = sqrtf(R[0] * R[0] + R[2] * R[2]);
    if (len < 0.001f) { R[0] = 1.0f; R[2] = 0.0f; len = 1.0f; }
    for (float& x : R) x /= len;
    const float U[3] = {F[1] * R[2] - F[2] * R[1], F[2] * R[0] - F[0] * R[2], F[0] * R[1] - F[1] * R[0]};
    const auto dot = [](const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    const float texel = 2.0f * e / (float)s_light.shadowSize;
    const float cx = floorf(dot(C, R) / texel) * texel, cy = floorf(dot(C, U) / texel) * texel;
    const float out[16] = {R[0] / e, U[0] / e, F[0] / deep, 0,  R[1] / e, U[1] / e, F[1] / deep, 0,
                           R[2] / e, U[2] / e, F[2] / deep, 0,  -cx / e, -cy / e, -dot(C, F) / deep, 1};
    memcpy(m, out, sizeof out);
}

static const Vertex3* verts3(const Frame& f, const Cmd& c, const Frame* before, float t);

static bool box_outside(const float* lo, const float* hi, const float* m, float xscale);
static void mesh_box(const Cmd& c, const Frame* before, float* lo, float* hi);
static void shadow_pass(const Frame& f, const Frame* before, float t, const float* m) {
    const int size = s_light.shadowSize;
    if (s_shadowFbo == 0) {
        glGenFramebuffers(1, &s_shadowFbo);
        glGenTextures(1, &s_shadowTex);
    }
    if (s_shadowAlloc != size) {
        s_shadowAlloc = size;
        glBindTexture(GL_TEXTURE_2D, s_shadowTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, size, size, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        glBindFramebuffer(GL_FRAMEBUFFER, s_shadowFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, s_shadowTex, 0);
        { const GLenum none = GL_NONE; glDrawBuffers(1, &none); }
        glReadBuffer(GL_NONE);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, s_shadowFbo);
    glViewport(0, 0, size, size);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDepthMask(GL_TRUE);
    glClear(GL_DEPTH_BUFFER_BIT);
    glDisable(GL_BLEND);
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(1.5f, 4.0f);
    glUseProgram(s_programShadow);
    glUniformMatrix4fv(s_uShadowMvp, 1, GL_FALSE, m);
    glBindVertexArray(s_vao3d);
    glBindBuffer(GL_ARRAY_BUFFER, s_vbo3d);
    attribs3();     // fresh-VBO draws repointed s_vao3d's attribs
    bool inTarget = false;
    int kind = 0;
    for (const Cmd& c : f.cmds) {
        if (c.op == Op::TargetBegin) inTarget = true;
        else if (c.op == Op::TargetEnd) inTarget = false;
        else if (c.op == Op::Begin3D) kind = c.i;
        else if (c.op == Op::End3D) kind = 0;
        else if (c.op == Op::Mesh && c.meshKind != 2 &&
                 (kind == (int)hal::gs::View::Model || (s_light.mapShadows && kind == (int)hal::gs::View::Map))
                 && !inTarget && c.count > 0) {
            // (Skinned meshes are skipped here: no character shadows from
            // the modern lighting, as in the November arc.)
            static const bool off = getenv("WOTS2_NO_CULL") != nullptr;
            float lo[3], hi[3];
            mesh_box(c, before, lo, hi);
            if (!off && lo[0] <= hi[0] && box_outside(lo, hi, m, 1.0f))
                continue;           // (outside the shadow's box)
            glBindTexture(GL_TEXTURE_2D, c.tex);
            int drawCount = c.count;
            if (c.meshKind == 1) {
                MeshCacheEntry* e = ensure_static(c.cacheKey, c.tex,
                                                  (const hal::gs::Vtx3*)c.src, c.count, false);
                if (!e) continue;
                if (e->count < drawCount) drawCount = e->count;
                glBindVertexArray(e->vao);
            } else {
                const Vertex3* v = verts3(f, c, before, t);
                glBindVertexArray(s_vao3d);
                glBindBuffer(GL_ARRAY_BUFFER, s_vbo3d);
                glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)c.count * sizeof(Vertex3)), v, GL_STREAM_DRAW);
                stats_buf((size_t)c.count * sizeof(Vertex3));
            }
            glDrawArrays(gl_prim(c.prim), 0, drawCount);
        }
    }
    glDisable(GL_POLYGON_OFFSET_FILL);
    glDepthFunc(GL_LEQUAL);
    glEnable(GL_BLEND);
}

// ── Lantern shadows ────────────────────────────────────────────────────────
// For up to four of the map's lanterns near the player: a 1024² depth map of
// the characters and things seen from the lantern, looking at the player
// (a 110° view: where the player is, is where they show).  Row-vector, like
// the rest; perspective, so the shader divides by w.
static void lantern_matrix(const float* light, const float* focus, float* m) {
    const float E[3] = {light[0], light[1], light[2]};
    float D[3] = {focus[0] - E[0], focus[1] + 1.0f - E[1], focus[2] - E[2]};
    float len = sqrtf(D[0] * D[0] + D[1] * D[1] + D[2] * D[2]);
    if (len < 0.01f) { D[0] = 0; D[1] = -1; D[2] = 0; len = 1; }
    for (float& x : D) x /= len;
    float R[3] = {D[2], 0.0f, -D[0]};
    len = sqrtf(R[0] * R[0] + R[2] * R[2]);
    if (len < 0.01f) { R[0] = 1; R[2] = 0; len = 1; }
    for (float& x : R) x /= len;
    const float U[3] = {R[1] * D[2] - R[2] * D[1], R[2] * D[0] - R[0] * D[2], R[0] * D[1] - R[1] * D[0]};
    const float f = 1.0f / tanf(55.0f * 3.14159265f / 180.0f);
    const float n = 0.1f, reach = light[3] * 2.0f + 6.0f;
    const float A = (reach + n) / (reach - n), B = -2.0f * reach * n / (reach - n);
    const auto dot = [](const float* a, const float* b) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; };
    const float out[16] = {f * R[0], f * U[0], A * D[0], D[0],  f * R[1], f * U[1], A * D[1], D[1],
                           f * R[2], f * U[2], A * D[2], D[2],
                           -f * dot(E, R), -f * dot(E, U), -A * dot(E, D) + B, -dot(E, D)};
    memcpy(m, out, sizeof out);
}
static void lantern_pass(const Frame& f, const Frame* before, float t, const float* ms, int count) {
    if (s_lanternFbo == 0) {
        glGenFramebuffers(1, &s_lanternFbo);
        glGenTextures(1, &s_lanternTex);
        glBindTexture(GL_TEXTURE_2D_ARRAY, s_lanternTex);
        glTexImage3D(GL_TEXTURE_2D_ARRAY, 0, GL_DEPTH_COMPONENT24, 1024, 1024, 4, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT,
                     nullptr);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        glTexParameteri(GL_TEXTURE_2D_ARRAY, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, s_lanternFbo);
    { const GLenum none = GL_NONE; glDrawBuffers(1, &none); }
    glReadBuffer(GL_NONE);
    glViewport(0, 0, 1024, 1024);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDepthMask(GL_TRUE);
    glDisable(GL_BLEND);
    glEnable(GL_POLYGON_OFFSET_FILL);
    glPolygonOffset(2.0f, 4.0f);
    glUseProgram(s_programShadow);
    glBindVertexArray(s_vao3d);
    glBindBuffer(GL_ARRAY_BUFFER, s_vbo3d);
    attribs3();
    for (int layer = 0; layer < count; layer++) {
        const float* m = ms + layer * 16;
        glFramebufferTextureLayer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, s_lanternTex, 0, layer);
        glClear(GL_DEPTH_BUFFER_BIT);
        glUniformMatrix4fv(s_uShadowMvp, 1, GL_FALSE, m);
        bool inTarget = false;
        int kind = 0;
        for (const Cmd& c : f.cmds) {
            if (c.op == Op::TargetBegin) inTarget = true;
            else if (c.op == Op::TargetEnd) inTarget = false;
            else if (c.op == Op::Begin3D) kind = c.i;
            else if (c.op == Op::End3D) kind = 0;
            else if (c.op == Op::Mesh && c.meshKind != 2 && kind == (int)hal::gs::View::Model && !inTarget && c.count > 0) {
                float lo[3], hi[3];
                mesh_box(c, before, lo, hi);
                if (lo[0] <= hi[0] && box_outside(lo, hi, m, 1.0f))
                    continue;
                const Vertex3* v = verts3(f, c, before, t);
                glBindTexture(GL_TEXTURE_2D, c.tex);
                glBindVertexArray(s_vao3d);
                glBindBuffer(GL_ARRAY_BUFFER, s_vbo3d);
                glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)c.count * sizeof(Vertex3)), v, GL_STREAM_DRAW);
                stats_buf((size_t)c.count * sizeof(Vertex3));
                glDrawArrays(gl_prim(c.prim), 0, c.count);
            }
        }
    }
    glDisable(GL_POLYGON_OFFSET_FILL);
    glDepthFunc(GL_LEQUAL);
    glEnable(GL_BLEND);
}

// ── Weather ────────────────────────────────────────────────────────────────
// The game has none: rain is ours.  By itself (weather 0) each period of
// each day rolls for rain; it eases in and out over seconds, and things stay
// wet (and the eaves drip) a while after it stops.
static float s_rainTarget = 0.0f;
static void weather_step(const Frame& f, float t) {
    const double clock = (double)f.number - 1.0 + (double)t;
    float dt = s_weatherClock < 0.0 ? 0.0f : (float)((clock - s_weatherClock) / 30.0);
    s_weatherClock = clock;
    dt = dt < 0.0f ? 0.0f : dt > 0.2f ? 0.2f : dt;
    if (!f.world.ambience)
        return;
    float target = 0.0f;
    if (s_light.weather == 2) {
        target = s_light.rainAmount;
    } else if (s_light.weather == 0) {
        u32 h = (u32)(f.world.day * 5 + f.world.period) * 2654435761u + 0x9E3779B9u;
        h ^= h >> 15; h *= 2246822519u; h ^= h >> 13;
        if ((float)(h % 1000) < s_light.rainChance * 1000.0f)
            target = s_light.rainAmount * (0.55f + 0.45f * (float)((h >> 10) % 100) / 100.0f);
    }
    s_rainTarget = target;
    s_rain += (target - s_rain) * (dt / 8.0f > 1.0f ? 1.0f : dt / 8.0f);
    const float tau = s_rain > s_wet ? 20.0f : 60.0f;
    s_wet += (s_rain - s_wet) * (dt / tau > 1.0f ? 1.0f : dt / tau);
    if (s_rain < 0.001f) s_rain = 0.0f;
    if (s_wet < 0.001f) s_wet = 0.0f;
}
// ── Moods ──────────────────────────────────────────────────────────────────
// The look by place, time of day and weather (Lighting::mood): the main
// settings are the day out of doors; indoors, dawn (early morning), evening
// and night (late night) replace them, eased in over a couple of seconds, and
// the rain is laid over whichever by how hard it rains.
static hal::gs::Mood s_moodNow;
static bool s_moodSet = false;
static double s_moodClock = -1.0;
static const char* s_moodName = "day";
static hal::gs::Mood mood_of(const hal::gs::Lighting& l) {
    hal::gs::Mood m;
    m.brightness = 1.0f;
    m.contrast = l.contrast; m.saturation = l.saturation; m.warmth = l.warmth; m.vignette = l.vignette;
    m.bloom = l.bloom; m.ao = l.aoStrength; m.shadow = l.shadowStrength; m.godRays = l.godRays; m.dust = l.dust;
    return m;
}
static hal::gs::Mood mood_mix(const hal::gs::Mood& a, const hal::gs::Mood& b, float t) {
    hal::gs::Mood m;
    const float* pa = &a.brightness;
    const float* pb = &b.brightness;
    float* pm = &m.brightness;
    for (int i = 0; i < 10; i++)
        pm[i] = pa[i] + (pb[i] - pa[i]) * t;
    return m;
}
static void apply_mood() {
    if (!s_base.moods || !s_moodSet)
        return;
    s_light.contrast = s_moodNow.contrast;
    s_light.saturation = s_moodNow.saturation;
    s_light.warmth = s_moodNow.warmth;
    s_light.vignette = s_moodNow.vignette;
    s_light.bloom = s_moodNow.bloom;
    s_light.aoStrength = s_moodNow.ao;
    s_light.shadowStrength = s_moodNow.shadow;
    s_light.godRays = s_moodNow.godRays;
    s_light.dust = s_moodNow.dust;
}
static void mood_step(const Frame& f, float t) {
    const double clock = (double)f.number - 1.0 + (double)t;
    float dt = s_moodClock < 0.0 ? 1.0f : (float)((clock - s_moodClock) / 30.0);
    s_moodClock = clock;
    s_light = s_base;
    if (!s_base.moods || !f.world.ambience) {
        s_moodSet = false;
        s_moodName = "day";
        return;
    }
    hal::gs::Mood target = mood_of(s_base);
    s_moodName = "day";
    const int p = f.world.period;
    if (f.world.indoors) {
        target = s_base.mood[hal::gs::kMoodIndoors];
        s_moodName = "indoors";
    } else if (p == 0) {
        target = s_base.mood[hal::gs::kMoodDawn];
        s_moodName = "dawn";
    } else if (p == 3) {
        target = s_base.mood[hal::gs::kMoodEvening];
        s_moodName = "evening";
    } else if (p >= 4) {
        target = s_base.mood[hal::gs::kMoodNight];
        s_moodName = "night";
    }
    if (!f.world.indoors && s_rain > 0.0f)
        target = mood_mix(target, s_base.mood[hal::gs::kMoodRain], s_rain / (s_base.rainAmount > 0.1f ? s_base.rainAmount : 1.0f) > 1.0f
                                                                    ? 1.0f : s_rain / (s_base.rainAmount > 0.1f ? s_base.rainAmount : 1.0f));
    if (!s_moodSet) {
        s_moodNow = target;
        s_moodSet = true;
    } else {
        const float k = dt / 2.0f;
        s_moodNow = mood_mix(s_moodNow, target, k < 0.0f ? 0.0f : k > 1.0f ? 1.0f : k);
    }
    apply_mood();
}

// The map from straight above, 48 units round the player: what is under
// something stays dry.  Row-vector; depth = how far below 40 above the player.
static void rain_matrix(const float* focus, float* m) {
    const float E = 24.0f, H = 80.0f, top = focus[1] + 40.0f;
    const float out[16] = {1.0f / E, 0, 0, 0,  0, 0, -2.0f / H, 0,  0, 1.0f / E, 0, 0,
                           -focus[0] / E, -focus[2] / E, 2.0f * top / H - 1.0f, 1};
    memcpy(m, out, sizeof out);
}
static void rain_mask_pass(const Frame& f, const Frame* before, float t, const float* m) {
    if (s_rainFbo == 0) {
        glGenFramebuffers(1, &s_rainFbo);
        glGenTextures(1, &s_rainTex);
        glBindTexture(GL_TEXTURE_2D, s_rainTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, 1024, 1024, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        glBindFramebuffer(GL_FRAMEBUFFER, s_rainFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, s_rainTex, 0);
        { const GLenum none = GL_NONE; glDrawBuffers(1, &none); }
        glReadBuffer(GL_NONE);
    }
    glBindFramebuffer(GL_FRAMEBUFFER, s_rainFbo);
    glViewport(0, 0, 1024, 1024);
    glEnable(GL_DEPTH_TEST);
    glDepthFunc(GL_LESS);
    glDepthMask(GL_TRUE);
    glClear(GL_DEPTH_BUFFER_BIT);
    glDisable(GL_BLEND);
    glUseProgram(s_programShadow);
    glUniformMatrix4fv(s_uShadowMvp, 1, GL_FALSE, m);
    glBindVertexArray(s_vao3d);
    glBindBuffer(GL_ARRAY_BUFFER, s_vbo3d);
    attribs3();
    int kind = 0;
    bool inTarget = false;
    for (const Cmd& c : f.cmds) {
        if (c.op == Op::TargetBegin) inTarget = true;
        else if (c.op == Op::TargetEnd) inTarget = false;
        else if (c.op == Op::Begin3D) kind = c.i;
        else if (c.op == Op::End3D) kind = 0;
        else if (c.op == Op::Mesh && c.meshKind != 2 && kind == (int)hal::gs::View::Map && !inTarget && c.count > 0) {
            float lo[3], hi[3];
            mesh_box(c, before, lo, hi);
            if (lo[0] <= hi[0] && box_outside(lo, hi, m, 1.0f))
                continue;
            glBindTexture(GL_TEXTURE_2D, c.tex);
            int drawCount = c.count;
            if (c.meshKind == 1) {
                MeshCacheEntry* e = ensure_static(c.cacheKey, c.tex,
                                                  (const hal::gs::Vtx3*)c.src, c.count, false);
                if (!e) continue;
                if (e->count < drawCount) drawCount = e->count;
                glBindVertexArray(e->vao);
            } else {
                const Vertex3* v = verts3(f, c, before, t);
                glBindVertexArray(s_vao3d);
                glBindBuffer(GL_ARRAY_BUFFER, s_vbo3d);
                glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)((size_t)c.count * sizeof(Vertex3)), v, GL_STREAM_DRAW);
                stats_buf((size_t)c.count * sizeof(Vertex3));
            }
            glDrawArrays(gl_prim(c.prim), 0, drawCount);
        }
    }
    glDepthFunc(GL_LEQUAL);
    glEnable(GL_BLEND);
}


// The modern-lighting uniforms for this play, computed once in
// lighting_begin and uploaded lazily to whichever 3D program (plain or
// skinned) a view actually draws with.
struct LitUniforms {
    float rain[4] = {}, rainMat[16] = {};
    float shadowParams[4] = {}, shadowMat[16] = {}, sunDir[4] = {}, bump[4] = {}, unbake[4] = {};
    float ambient[3] = {}, sunCol[3] = {}, eye[3] = {};
    float lShadowMat[4 * 16] = {};
    int lShadowN = 0, lights = 0;
    float lightPos[16][4] = {}, lightCol[16][3] = {};
};
static LitUniforms s_litU;
static void ensure_lighting(FsLocs& L) {
    if (!L.lightDirty)
        return;
    L.lightDirty = false;
    if (!s_litFrame)
        return;
    glUniform4fv(L.rain, 1, s_litU.rain);
    glUniformMatrix4fv(L.rainMat, 1, GL_FALSE, s_litU.rainMat);
    glUniform4fv(L.shadowParams, 1, s_litU.shadowParams);
    glUniformMatrix4fv(L.shadowMat, 1, GL_FALSE, s_litU.shadowMat);
    glUniform4fv(L.sunDir, 1, s_litU.sunDir);
    glUniform4fv(L.bump, 1, s_litU.bump);
    glUniform4fv(L.unbake, 1, s_litU.unbake);
    glUniform3fv(L.ambient, 1, s_litU.ambient);
    glUniform3fv(L.sunCol, 1, s_litU.sunCol);
    glUniform3fv(L.eye, 1, s_litU.eye);
    if (s_litU.lShadowN > 0)
        glUniformMatrix4fv(L.lShadowMat, s_litU.lShadowN, GL_FALSE, s_litU.lShadowMat);
    glUniform1i(L.lShadowN, s_litU.lShadowN);
    if (s_litU.lights > 0) {
        glUniform4fv(L.lightPos, s_litU.lights, &s_litU.lightPos[0][0]);
        glUniform3fv(L.lightCol, s_litU.lights, &s_litU.lightCol[0][0]);
    }
    glUniform1i(L.lights, s_litU.lights);
}

// Before a list is played: the shadow map, and what the 3D program needs to
// know of the world's lights.
static void lighting_begin(const Frame& f, const Frame* before, float t) {
    weather_step(f, t);
    mood_step(f, t);
    s_litFrame = f.world.set && lighting_wanted();
    s_writeDist = false;
    if (!s_litFrame)
        return;
    lighting_init();
    if (s_light.ao || s_light.dof > 0.0f || s_light.godRays > 0.0f) {
        // The distance buffer: made on first use, the frame's size, beside
        // the colour (it is cleared with the frame and written by the
        // world's 3D views only — see dist_buffers).
        if (s_distTex == 0) {
            glGenTextures(1, &s_distTex);
            glBindTexture(GL_TEXTURE_2D, s_distTex);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
            glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        }
        if (s_distW != s_physW || s_distH != s_physH) {
            s_distW = s_physW;
            s_distH = s_physH;
            glBindTexture(GL_TEXTURE_2D, s_distTex);
            glTexImage2D(GL_TEXTURE_2D, 0, GL_R32F, s_distW, s_distH, 0, GL_RED, GL_FLOAT, nullptr);
            glBindFramebuffer(GL_FRAMEBUFFER, s_fbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, s_distTex, 0);
        }
        s_writeDist = true;
    }
    float m[16] = {};
    const bool shadows = s_light.shadows && s_light.shadowStrength > 0.0f;
    if (shadows) {
        shadow_matrix(f.world, m);
        shadow_pass(f, before, t, m);
    }
    const bool outdoors = f.world.ambience && !f.world.indoors;
    const float rain = outdoors ? s_rain : 0.0f, wet = outdoors ? s_wet : 0.0f;
    float rainMat[16] = {};
    if (rain > 0.0f || wet > 0.0f) {
        rain_matrix(f.world.focus, rainMat);
        rain_mask_pass(f, before, t, rainMat);
    }
    s_litU = LitUniforms{};
    s_litU.rain[0] = rain; s_litU.rain[1] = wet;
    s_litU.rain[2] = (float)(s_weatherClock / 30.0);
    memcpy(s_litU.rainMat, rainMat, sizeof rainMat);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, s_rainTex);
    glActiveTexture(GL_TEXTURE0);
    const float sun = (f.world.sunColour[0] * 0.3f + f.world.sunColour[1] * 0.59f + f.world.sunColour[2] * 0.11f) *
                      (1.0f - 0.7f * rain);         // (overcast: the sun's shadows fade)
    s_litU.shadowParams[0] = s_light.shadowStrength * (sun > 1.0f ? 1.0f : sun < 0.0f ? 0.0f : sun);
    s_litU.shadowParams[1] = shadows ? 1.0f : 0.0f;
    s_litU.shadowParams[2] = 1.0f / (float)s_light.shadowSize;
    s_litU.shadowParams[3] = s_light.modelShadow;
    memcpy(s_litU.shadowMat, m, sizeof m);
    s_litU.sunDir[0] = f.world.sun[0]; s_litU.sunDir[1] = f.world.sun[1];
    s_litU.sunDir[2] = f.world.sun[2];
    s_litU.sunDir[3] = sun > 1.0f ? 1.0f : sun < 0.0f ? 0.0f : sun;
    s_litU.bump[0] = s_light.bump; s_litU.bump[1] = s_light.bumpDepth;
    s_litU.bump[2] = s_light.characterBump; s_litU.bump[3] = s_light.groundWarp;
    {
        // Only by day and out of doors: a night map's painted light holds its
        // lanterns' pools (relit, the night went flat and bright — its light
        // numbers are the day's), and interiors have no sun to speak of.
        const float share = f.world.ambience && !f.world.indoors && !f.world.night ? 1.0f : 0.0f;
        const float block = s_light.shadowStrength / 0.55f;
        s_litU.unbake[0] = s_light.unbake * share;
        s_litU.unbake[1] = s_light.unbakeExposure;
        s_litU.unbake[2] = block > 1.0f ? 1.0f : block;
    }
    memcpy(s_litU.ambient, f.world.ambient, sizeof s_litU.ambient);
    memcpy(s_litU.sunCol, f.world.sunColour, sizeof s_litU.sunCol);
    {
        const float* v = f.world.view;
        for (int k = 0; k < 3; k++)
            s_litU.eye[k] = -(v[12] * v[k * 4] + v[13] * v[k * 4 + 1] + v[14] * v[k * 4 + 2]);
    }
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, shadows ? s_shadowTex : s_noShadowTex);
    glActiveTexture(GL_TEXTURE0);
    // The sixteen point lights nearest the middle of the view.
    int n = 0;
    if (s_light.lanterns) {
        const float* v = f.world.view;
        float centre[3];
        for (int k = 0; k < 3; k++)
            centre[k] = -(v[12] * v[k * 4] + v[13] * v[k * 4 + 1] + v[14] * v[k * 4 + 2]) - v[k * 4 + 2] * 8.0f;
        std::vector<std::pair<float, int>> nearest;
        const int count = (int)(f.world.lights.size() / 8);
        for (int i = 0; i < count; i++) {
            const float* l = &f.world.lights[(size_t)i * 8];
            const float d[3] = {l[0] - centre[0], l[1] - centre[1], l[2] - centre[2]};
            nearest.push_back({d[0] * d[0] + d[1] * d[1] + d[2] * d[2], i});
        }
        std::sort(nearest.begin(), nearest.end());
        // The ones that get shadows first: the map's own lanterns (radius 5;
        // an effect's flash is 3) that reach the player.
        int shadowed = 0;
        if (s_light.lanternShadows && f.world.ambience) {
            std::stable_partition(nearest.begin(), nearest.end(), [&](const std::pair<float, int>& e) {
                const float* l = &f.world.lights[(size_t)e.second * 8];
                const float dx = l[0] - f.world.focus[0], dy = l[1] - f.world.focus[1], dz = l[2] - f.world.focus[2];
                const float reach = l[3] * s_light.lanternRadius / 5.0f + 2.0f;
                return l[3] >= 4.0f && dx * dx + dy * dy + dz * dz < reach * reach;
            });
            for (const auto& e : nearest) {
                const float* l = &f.world.lights[(size_t)e.second * 8];
                const float dx = l[0] - f.world.focus[0], dy = l[1] - f.world.focus[1], dz = l[2] - f.world.focus[2];
                const float reach = l[3] * s_light.lanternRadius / 5.0f + 2.0f;
                if (shadowed < 4 && shadowed < 16 && l[3] >= 4.0f && dx * dx + dy * dy + dz * dz < reach * reach)
                    shadowed++;
                else
                    break;
            }
        }
        if (shadowed > 0) {
            float ms[4 * 16];
            for (int i = 0; i < shadowed; i++)
                lantern_matrix(&f.world.lights[(size_t)nearest[(size_t)i].second * 8], f.world.focus, ms + i * 16);
            lantern_pass(f, before, t, ms, shadowed);
            memcpy(s_litU.lShadowMat, ms, sizeof(float) * 16 * (size_t)shadowed);
            glActiveTexture(GL_TEXTURE2);
            glBindTexture(GL_TEXTURE_2D_ARRAY, s_lanternTex);
            glActiveTexture(GL_TEXTURE0);
        }
        s_litU.lShadowN = shadowed;
        for (; n < 16 && n < (int)nearest.size(); n++) {
            const float* l = &f.world.lights[(size_t)nearest[(size_t)n].second * 8];
            s_litU.lightPos[n][0] = l[0]; s_litU.lightPos[n][1] = l[1]; s_litU.lightPos[n][2] = l[2];
            s_litU.lightPos[n][3] = l[3] * s_light.lanternRadius / 5.0f;
            for (int k = 0; k < 3; k++)
                s_litU.lightCol[n][k] = l[4 + k] * s_light.lanternStrength;
        }
    }
    s_litU.lights = n;
    s_locs3d.lightDirty = s_locsSkin.lightDirty = true;
    s_locs3dFast.lightDirty = s_locsSkinFast.lightDirty = true;
    s_locsFx.lightDirty = true;   // (no lighting uniforms: uploads land on -1)
}

// The world is drawn: occlusion, glow and grade, through a copy.
// ── Wind and dust (Lighting::dust) ─────────────────────────────────────────
// The game has wind — a gust that builds and dies away every second or two
// (World+0x80), which swings hair and cloth and drifts chimney smoke — but
// nothing in the air shows it.  Here: motes drifting round the player, and
// when a gust blows, dust swept along the ground with it.  Simulated as the
// pictures are shown (so smooth at any rate), drawn after the world's 3D with
// the map's own view (in-betweens included), depth-tested, writing nothing.
static inline float mix(float a, float b, float t);
static void state_3d(const float* mvp, float xscale, int kind);
static void state_2d();
static void overlay(bool on);
struct Mote { float p[3], v[3], age, life, size, seed; int kind; };
static std::vector<Mote> s_motes;
static GLuint s_dotTex = 0;
static double s_dustClock = -1.0;
static bool s_frozen = false;       // photo mode: the game is held still
static std::string s_picturePath;   // photo mode: a picture asked for
static u32 s_dustRand = 12345;
static float frand(float a, float b) {
    s_dustRand = s_dustRand * 1664525u + 1013904223u;
    return a + (b - a) * (float)(s_dustRand >> 8) / 16777216.0f;
}
static void ensure_dot() {
    if (s_dotTex == 0) {        // a soft round dot
        std::vector<u8> px(32 * 32 * 4);
        for (int y = 0; y < 32; y++)
            for (int x = 0; x < 32; x++) {
                const float dx = (x + 0.5f) / 16.0f - 1.0f, dy = (y + 0.5f) / 16.0f - 1.0f;
                const float r = sqrtf(dx * dx + dy * dy);
                const float a = r >= 1.0f ? 0.0f : (1.0f - r) * (1.0f - r);
                u8* q = &px[(size_t)(y * 32 + x) * 4];
                q[0] = q[1] = q[2] = 255;
                q[3] = (u8)(a * 255.0f);
            }
        glGenTextures(1, &s_dotTex);
        set_filter(s_dotTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 32, 32, 0, GL_RGBA, GL_UNSIGNED_BYTE, px.data());
    }
}
static void dust_pass(const Frame& f, const Frame* before, float t) {
    const WorldView& w = f.world;
    if (s_light.dust <= 0.0f || !w.ambience)
        return;
    // The map's view, as the map was drawn with it.
    int at = -1;
    for (size_t i = 0; i < f.cmds.size(); i++)
        if (f.cmds[i].op == Op::Begin3D && f.cmds[i].i == (int)hal::gs::View::Map) { at = (int)i; break; }
    if (at < 0)
        return;
    const Cmd& view = f.cmds[(size_t)at];
    float m[16];
    memcpy(m, view.f, sizeof m);
    if (before != nullptr && view.match >= 0)
        for (int k = 0; k < 16; k++)
            m[k] = mix(before->cmds[(size_t)view.match].f[k], m[k], t);
    // The clock: game frames (30 a second), with the in-between's share.
    const double clock = (double)f.number - 1.0 + (double)t;
    float dt = s_dustClock < 0.0 || s_frozen ? 0.0f : (float)((clock - s_dustClock) / 30.0);
    s_dustClock = clock;
    dt = dt < 0.0f ? 0.0f : dt > 0.1f ? 0.1f : dt;

    // The wind: the game's gust along x (up to 0.1 × the map's wind gain).
    const float gust = fabsf(w.wind[0]) / 0.05f;
    const float s = gust > 2.0f ? 2.0f : gust;
    const float dir = w.wind[0] < 0.0f ? -1.0f : 1.0f;
    const float R = 9.0f;
    const float* c = w.focus;
    int motes = 0, sweeps = 0;
    for (const Mote& p : s_motes) (p.kind == 0 ? motes : sweeps)++;
    // (No dust in the rain, and little while the ground is wet.)
    const float dry = w.indoors ? 1.0f : (1.0f - s_rain) * (1.0f - 0.8f * s_wet);
    const int wantMotes = (int)((w.indoors ? 40.0f : 90.0f) * s_light.dust * dry);
    const float sweepShare = w.indoors ? 0.0f : (s - 0.25f) / 0.75f;
    const int wantSweeps = (int)(110.0f * s_light.dust * dry * (sweepShare < 0 ? 0 : sweepShare > 1 ? 1 : sweepShare));
    for (; motes < wantMotes; motes++) {
        Mote p{};
        p.kind = 0;
        p.p[0] = c[0] + frand(-R, R); p.p[1] = c[1] + frand(0.2f, 3.2f); p.p[2] = c[2] + frand(-R, R);
        p.life = frand(5.0f, 9.0f);
        p.size = frand(0.035f, 0.06f);
        p.seed = frand(0.0f, 100.0f);
        s_motes.push_back(p);
    }
    // Gust dust comes in from upwind, a few a frame.
    int budget = (int)(dt * 60.0f * s_light.dust * (1.0f + s)) + 1;
    for (; sweeps < wantSweeps && budget > 0; sweeps++, budget--) {
        Mote p{};
        p.kind = 1;
        p.p[0] = c[0] - dir * frand(0.3f, 1.0f) * R; p.p[1] = c[1] + frand(0.0f, 0.35f); p.p[2] = c[2] + frand(-R, R);
        const float speed = (2.5f + 3.0f * s) * frand(0.7f, 1.3f);
        p.v[0] = dir * speed; p.v[1] = frand(0.05f, 0.25f); p.v[2] = frand(-0.4f, 0.4f);
        p.life = frand(1.2f, 2.5f);
        p.size = frand(0.3f, 0.8f);
        p.seed = frand(0.0f, 100.0f);
        s_motes.push_back(p);
    }
    for (Mote& p : s_motes) {
        p.age += dt;
        if (p.kind == 0) {
            const float a = p.age, k = p.seed;
            p.v[0] = dir * (0.15f + 0.8f * s) + sinf(a * 1.3f + k) * 0.08f;
            p.v[1] = sinf(a * 0.9f + k * 2.0f) * 0.05f;
            p.v[2] = cosf(a * 1.1f + k) * 0.08f;
        } else {
            const float drag = 1.0f - 0.3f * dt;
            for (float& x : p.v) x *= drag;
            p.size += dt * 0.25f;
        }
        for (int i = 0; i < 3; i++) p.p[i] += p.v[i] * dt;
    }
    s_motes.erase(std::remove_if(s_motes.begin(), s_motes.end(), [&](const Mote& p) {
        const float dx = p.p[0] - c[0], dz = p.p[2] - c[2];
        return p.age > p.life || dx * dx + dz * dz > R * R * 2.0f || fabsf(p.p[1] - c[1]) > 6.0f;
    }), s_motes.end());
    if (s_motes.empty())
        return;

    ensure_dot();
    const float* v = w.view;
    const float right[3] = {v[0], v[4], v[8]}, up[3] = {v[1], v[5], v[9]};
    float eye[3];           // (translation in the last row: row-vector convention)
    for (int k = 0; k < 3; k++)
        eye[k] = -(v[12] * v[k * 4] + v[13] * v[k * 4 + 1] + v[14] * v[k * 4 + 2]);
    const float lum = w.sunColour[0] * 0.3f + w.sunColour[1] * 0.59f + w.sunColour[2] * 0.11f;
    const float light = 0.35f + 0.65f * (lum > 1.0f ? 1.0f : lum < 0.0f ? 0.0f : lum);
    std::vector<Vertex3> q;
    q.reserve(s_motes.size() * 6);
    for (const Mote& p : s_motes) {
        const float in = p.age / (p.life * 0.15f), out = (p.life - p.age) / (p.life * 0.3f);
        float env = in < out ? in : out;
        env = env > 1.0f ? 1.0f : env;
        float r, g, b, a;
        if (p.kind == 0) {
            // Close to the eye a mote would be a snowflake: gone within 3 units.
            const float dx = p.p[0] - eye[0], dy = p.p[1] - eye[1], dz = p.p[2] - eye[2];
            const float closeness = (sqrtf(dx * dx + dy * dy + dz * dz) - 1.5f) / 1.5f;
            env *= closeness < 0.0f ? 0.0f : closeness > 1.0f ? 1.0f : closeness;
            r = 1.1f; g = 0.98f; b = 0.8f; a = 0.6f;
        }
        else             { r = 0.82f; g = 0.76f; b = 0.66f; a = 0.18f; }
        r *= light; g *= light; b *= light; a *= env;
        const float h = p.size;
        float corner[4][3];
        for (int k = 0; k < 3; k++) {
            corner[0][k] = p.p[k] + (-right[k] - up[k]) * h;
            corner[1][k] = p.p[k] + ( right[k] - up[k]) * h;
            corner[2][k] = p.p[k] + ( right[k] + up[k]) * h;
            corner[3][k] = p.p[k] + (-right[k] + up[k]) * h;
        }
        const float uv[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
        for (int idx : {0, 1, 2, 0, 2, 3})
            q.push_back({corner[idx][0], corner[idx][1], corner[idx][2], uv[idx][0], uv[idx][1], r, g, b, a});
    }
    state_3d(m, (float)s_width / s_lw, 4);
    overlay(true);
    glBindTexture(GL_TEXTURE_2D, s_dotTex);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(q.size() * sizeof(Vertex3)), q.data(), GL_STREAM_DRAW);
    glDrawArrays(GL_TRIANGLES, 0, (GLsizei)q.size());
    overlay(false);
    state_2d();
}

// ── Rain, drips and the lanterns' moths ────────────────────────────────────
// Drawn like the dust (the map's own view, in-betweens included): rain
// streaks round the eye, slanted by the game's wind, that a roof keeps off
// (kind 5: the shader drops what is under something); splashes where they
// land; drops falling from the eaves (the game side finds those: a roofed
// cell beside an open one); and at night, when it is dry, moths flitting
// round the map's lanterns near the player.
struct Drop { float p[3], v[3], age, life, ground; int kind; };   // 0 streak, 1 splash, 2 drip
static std::vector<Drop> s_drops;
static double s_rainClock = -1.0;
static std::vector<float> s_dripTimers;
static void quad_facing(std::vector<Vertex3>& q, const float* p, const float* ax, const float* ay, float r, float g,
                        float b, float a) {
    float c[4][3];
    for (int k = 0; k < 3; k++) {
        c[0][k] = p[k] - ax[k] - ay[k];
        c[1][k] = p[k] + ax[k] - ay[k];
        c[2][k] = p[k] + ax[k] + ay[k];
        c[3][k] = p[k] - ax[k] + ay[k];
    }
    const float uv[4][2] = {{0, 0}, {1, 0}, {1, 1}, {0, 1}};
    for (int i : {0, 1, 2, 0, 2, 3})
        q.push_back({c[i][0], c[i][1], c[i][2], uv[i][0], uv[i][1], r, g, b, a});
}
static void rain_pass(const Frame& f, const Frame* before, float t) {
    const WorldView& w = f.world;
    if (!w.ambience || w.indoors)
        return;
    const bool moths = w.night && s_rain < 0.05f && s_light.lanterns;
    if (s_rain <= 0.0f && s_wet <= 0.05f && !moths)
        return;
    int at = -1;
    for (size_t i = 0; i < f.cmds.size(); i++)
        if (f.cmds[i].op == Op::Begin3D && f.cmds[i].i == (int)hal::gs::View::Map) { at = (int)i; break; }
    if (at < 0)
        return;
    const Cmd& view = f.cmds[(size_t)at];
    float m[16];
    memcpy(m, view.f, sizeof m);
    if (before != nullptr && view.match >= 0)
        for (int k = 0; k < 16; k++)
            m[k] = mix(before->cmds[(size_t)view.match].f[k], m[k], t);
    const double clock = (double)f.number - 1.0 + (double)t;
    float dt = s_rainClock < 0.0 || s_frozen ? 0.0f : (float)((clock - s_rainClock) / 30.0);
    s_rainClock = clock;
    dt = dt < 0.0f ? 0.0f : dt > 0.1f ? 0.1f : dt;
    const float seconds = (float)(clock / 30.0);
    const float* v = w.view;
    float eye[3];
    for (int k = 0; k < 3; k++)
        eye[k] = -(v[12] * v[k * 4] + v[13] * v[k * 4 + 1] + v[14] * v[k * 4 + 2]);
    const float right[3] = {v[0], v[4], v[8]}, up[3] = {v[1], v[5], v[9]}, back[3] = {v[2], v[6], v[10]};
    const float ground = w.focus[1];
    const float wind = w.wind[0] / 0.05f;

    // Streaks: kept up to the rain's count round the eye.
    int streaks = 0;
    for (const Drop& d : s_drops) streaks += d.kind == 0;
    const int want = (int)(900.0f * s_rain);
    for (; streaks < want; streaks++) {
        Drop d{};
        d.kind = 0;
        d.p[0] = eye[0] + frand(-11.0f, 11.0f);
        d.p[2] = eye[2] + frand(-11.0f, 11.0f);
        d.p[1] = ground + frand(0.0f, 9.0f);
        d.v[0] = 1.2f * wind + frand(-0.2f, 0.2f);
        d.v[1] = -frand(8.5f, 10.5f);
        d.v[2] = frand(-0.2f, 0.2f);
        d.life = 10.0f;
        d.ground = ground;
        s_drops.push_back(d);
    }
    // Splashes on open ground besides those of the streaks that come near.
    for (int k = (int)(dt * 120.0f * s_rain) + (frand(0, 1) < dt * 120.0f * s_rain - (int)(dt * 120.0f * s_rain) ? 1 : 0);
         k > 0; k--) {
        Drop d{};
        d.kind = 1;
        d.p[0] = w.focus[0] + frand(-9.0f, 9.0f);
        d.p[2] = w.focus[2] + frand(-9.0f, 9.0f);
        d.p[1] = ground + 0.02f;
        d.life = 0.3f;
        s_drops.push_back(d);
    }
    // Drips from the eaves, while things are wet.
    const size_t eaves = w.drips.size() / 4;
    s_dripTimers.resize(eaves, 0.0f);
    if (s_wet > 0.15f)
        for (size_t i = 0; i < eaves; i++) {
            s_dripTimers[i] -= dt;
            if (s_dripTimers[i] > 0.0f)
                continue;
            s_dripTimers[i] = frand(0.4f, 1.6f) / (0.3f + s_wet);
            const float* e = &w.drips[i * 4];
            Drop d{};
            d.kind = 2;
            d.p[0] = e[0] + frand(-0.2f, 0.2f);
            d.p[1] = e[1];
            d.p[2] = e[2] + frand(-0.2f, 0.2f);
            d.ground = e[3];
            d.life = 3.0f;
            s_drops.push_back(d);
        }
    std::vector<Drop> born;
    for (Drop& d : s_drops) {
        d.age += dt;
        if (d.kind == 2)
            d.v[1] -= 9.8f * dt;
        if (d.kind != 1)
            for (int k = 0; k < 3; k++)
                d.p[k] += d.v[k] * dt;
        if (d.kind != 1 && d.p[1] <= d.ground) {
            if (d.kind == 2 || frand(0, 1) < 0.25f) {
                Drop s{};
                s.kind = 1;
                s.p[0] = d.p[0]; s.p[1] = d.ground + 0.02f; s.p[2] = d.p[2];
                s.life = 0.3f;
                born.push_back(s);
            }
            d.age = d.life + 1.0f;
        }
        if (d.kind == 0) {
            const float dx = d.p[0] - eye[0], dz = d.p[2] - eye[2];
            if (dx * dx + dz * dz > 13.0f * 13.0f)
                d.age = d.life + 1.0f;
        }
    }
    s_drops.erase(std::remove_if(s_drops.begin(), s_drops.end(), [](const Drop& d) { return d.age > d.life; }),
                  s_drops.end());
    s_drops.insert(s_drops.end(), born.begin(), born.end());
    if ((int)s_drops.size() > 3000)
        s_drops.erase(s_drops.begin(), s_drops.begin() + ((long)s_drops.size() - 3000));

    const float lum = w.sunColour[0] * 0.3f + w.sunColour[1] * 0.59f + w.sunColour[2] * 0.11f;
    const float light = (0.45f + 0.55f * (lum > 1.0f ? 1.0f : lum < 0.0f ? 0.0f : lum)) * (w.night ? 0.5f : 1.0f);
    std::vector<Vertex3> open, covered;     // (kind 5: hidden under roofs; kind 4: not)
    for (const Drop& d : s_drops) {
        if (d.kind == 0 || d.kind == 2) {
            // A thin quad along the fall, turned to the eye about that line.
            float len = sqrtf(d.v[0] * d.v[0] + d.v[1] * d.v[1] + d.v[2] * d.v[2]);
            if (len < 0.001f) len = 0.001f;
            const float stretch = d.kind == 0 ? 0.36f : 0.05f + 0.02f * len;
            const float ax[3] = {d.v[0] / len * stretch, d.v[1] / len * stretch, d.v[2] / len * stretch};
            const float to[3] = {eye[0] - d.p[0], eye[1] - d.p[1], eye[2] - d.p[2]};
            float side[3] = {ax[1] * to[2] - ax[2] * to[1], ax[2] * to[0] - ax[0] * to[2], ax[0] * to[1] - ax[1] * to[0]};
            const float sl = sqrtf(side[0] * side[0] + side[1] * side[1] + side[2] * side[2]);
            // Near the eye a streak would be a rope: thinner and fainter within
            // 3 units, gone within 0.8 (a real drop that close is a blur).
            const float dist = sqrtf(to[0] * to[0] + to[1] * to[1] + to[2] * to[2]);
            const float nearK = d.kind == 0 ? std::min(1.0f, std::max(0.0f, (dist - 0.8f) / 2.2f)) : 1.0f;
            if (nearK <= 0.0f)
                continue;
            const float width = d.kind == 0 ? 0.004f + 0.008f * nearK : 0.014f;
            for (float& x : side) x = sl > 0 ? x / sl * width : 0.0f;
            if (d.kind == 0)
                quad_facing(open, d.p, side, ax, 0.8f * light, 0.85f * light, 0.9f * light,
                            (0.3f * s_rain + 0.2f) * (0.35f + 0.65f * nearK));
            else
                quad_facing(covered, d.p, side, ax, 0.8f * light, 0.85f * light, 0.9f * light, 0.55f);
        } else {
            // A splash: a little flat ring, growing and fading.
            const float k = d.age / d.life, r = 0.03f + 0.12f * k;
            const float ax[3] = {r, 0, 0}, az[3] = {0, 0, r};
            quad_facing(open, d.p, ax, az, 0.85f * light, 0.9f * light, 0.95f * light, 0.35f * (1.0f - k));
        }
    }
    if (moths) {
        // A few moths round each of the map's lanterns near the player.
        const int count = (int)(w.lights.size() / 8);
        int lanterns = 0;
        for (int i = 0; i < count && lanterns < 8; i++) {
            const float* l = &w.lights[(size_t)i * 8];
            const float dx = l[0] - w.focus[0], dz = l[2] - w.focus[2];
            if (l[3] < 4.0f || dx * dx + dz * dz > 18.0f * 18.0f)
                continue;
            lanterns++;
            for (int k = 0; k < 7; k++) {
                const float s = (float)(i * 31 + k * 7);
                const float a = seconds * (1.3f + 0.37f * (float)k) + s;
                // (The light sits inside the lantern's body: they keep round
                // and above its lit top, out of the box.)
                const float r = 0.45f + 0.22f * sinf(s * 1.7f) + 0.1f * sinf(seconds * 3.1f + s);
                const float p[3] = {l[0] + cosf(a) * r + 0.06f * sinf(seconds * 17.0f + s),
                                    l[1] + 0.1f + 0.3f * sinf(seconds * (2.1f + 0.3f * (float)k) + s * 2.0f) +
                                        0.06f * sinf(seconds * 23.0f + s),
                                    l[2] + sinf(a * 1.13f) * r + 0.06f * cosf(seconds * 19.0f + s)};
                const float h = 0.038f;
                const float ax[3] = {right[0] * h, right[1] * h, right[2] * h}, ay[3] = {up[0] * h, up[1] * h, up[2] * h};
                quad_facing(covered, p, ax, ay, 1.0f, 0.95f, 0.75f, 1.0f);
            }
        }
    }
    (void)back;
    if (open.empty() && covered.empty())
        return;
    ensure_dot();
    glBindTexture(GL_TEXTURE_2D, s_dotTex);
    for (int pass = 0; pass < 2; pass++) {
        const std::vector<Vertex3>& q = pass == 0 ? open : covered;
        if (q.empty())
            continue;
        state_3d(m, (float)s_width / s_lw, pass == 0 ? 5 : 4);
        overlay(true);
        glBindTexture(GL_TEXTURE_2D, s_dotTex);
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(q.size() * sizeof(Vertex3)), q.data(), GL_STREAM_DRAW);
        glDrawArrays(GL_TRIANGLES, 0, (GLsizei)q.size());
        overlay(false);
    }
    state_2d();
}

static void post_pass(const Frame& f) {
    if (!(s_light.ao || s_light.bloom > 0.0f || s_light.grade || s_light.dof > 0.0f || s_light.godRays > 0.0f))
        return;
    const int W = s_physW, H = s_physH, hw = (W + 1) / 2, hh = (H + 1) / 2;
    if (s_postW != W || s_postH != H) {
        s_postW = W;
        s_postH = H;
        colour_target(s_postFbo, s_postTex, W, H, GL_RGBA8);
        colour_target(s_aoFbo, s_aoTex, hw, hh, GL_RGBA8);
        colour_target(s_bloomFbo[0], s_bloomTex[0], hw, hh, GL_RGBA8);
        colour_target(s_bloomFbo[1], s_bloomTex[1], hw, hh, GL_RGBA8);
        colour_target(s_raysFbo, s_raysTex, hw, hh, GL_RGBA8);
    }
    const float* p = f.world.proj;
    const float proj[4] = {p[0], p[5], p[10], p[14]};
    const float xscale = (float)s_width / s_lw;
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_POLYGON_OFFSET_FILL);
    glBindVertexArray(s_emptyVao);
    if (s_light.ao) {
        glBindFramebuffer(GL_FRAMEBUFFER, s_aoFbo);
        glViewport(0, 0, hw, hh);
        glUseProgram(s_pAo);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, s_distTex);
        glUniform1i(glGetUniformLocation(s_pAo, "uDistT"), 0);
        glUniform4fv(glGetUniformLocation(s_pAo, "uProj"), 1, proj);
        glUniform1f(glGetUniformLocation(s_pAo, "uXScale"), xscale);
        glUniform3f(glGetUniformLocation(s_pAo, "uAo"), s_light.aoRadius, s_light.aoStrength, (float)H);
        glUniform2f(glGetUniformLocation(s_pAo, "uTexel"), 1.0f / (float)W, 1.0f / (float)H);
        glDrawArrays(GL_TRIANGLES, 0, 3);
    }
    if (s_light.bloom > 0.0f) {
        glViewport(0, 0, hw, hh);
        glBindFramebuffer(GL_FRAMEBUFFER, s_bloomFbo[0]);
        glUseProgram(s_pBright);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, s_fboTex);
        glUniform1i(glGetUniformLocation(s_pBright, "uColor"), 0);
        glUniform1i(glGetUniformLocation(s_pBright, "uDepthT"), 1);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, s_depth);
        glActiveTexture(GL_TEXTURE0);
        glUniform2f(glGetUniformLocation(s_pBright, "uTexel"), 1.0f / (float)W, 1.0f / (float)H);
        glUniform1f(glGetUniformLocation(s_pBright, "uThreshold"), s_light.bloomThreshold);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        glUseProgram(s_pBlur);
        glUniform1i(glGetUniformLocation(s_pBlur, "uColor"), 0);
        const GLint step = glGetUniformLocation(s_pBlur, "uStep");
        const float scale = (float)H / 448.0f;          // the same glow at any size
        for (int pass = 0; pass < 2; pass++) {
            const float k = (pass + 1) * scale;
            glBindFramebuffer(GL_FRAMEBUFFER, s_bloomFbo[1]);
            glBindTexture(GL_TEXTURE_2D, s_bloomTex[0]);
            glUniform2f(step, k / (float)hw, 0.0f);
            glDrawArrays(GL_TRIANGLES, 0, 3);
            glBindFramebuffer(GL_FRAMEBUFFER, s_bloomFbo[0]);
            glBindTexture(GL_TEXTURE_2D, s_bloomTex[1]);
            glUniform2f(step, 0.0f, k / (float)hh);
            glDrawArrays(GL_TRIANGLES, 0, 3);
        }
    }
    // God rays: where the sun is on the screen (the vertex shader's narrowing
    // for a wide picture included); none when it is behind, in the rain, faint
    // at night.
    float raysOn[3] = {0.0f, 0.0f, 0.0f};
    if (s_light.godRays > 0.0f && f.world.set) {
        const float* v = f.world.view;
        float eye[3];
        for (int k = 0; k < 3; k++)
            eye[k] = -(v[12] * v[k * 4] + v[13] * v[k * 4 + 1] + v[14] * v[k * 4 + 2]);
        float L[3] = {f.world.sun[0], f.world.sun[1], f.world.sun[2]};
        const float ll = sqrtf(L[0] * L[0] + L[1] * L[1] + L[2] * L[2]);
        const float P[4] = {eye[0] + L[0] / (ll > 0 ? ll : 1) * 300.0f, eye[1] + L[1] / (ll > 0 ? ll : 1) * 300.0f,
                            eye[2] + L[2] / (ll > 0 ? ll : 1) * 300.0f, 1.0f};
        float vp[4] = {0, 0, 0, 0}, clip[4] = {0, 0, 0, 0};
        for (int j = 0; j < 4; j++)
            for (int i = 0; i < 4; i++)
                vp[j] += P[i] * f.world.view[i * 4 + j];
        for (int j = 0; j < 4; j++)
            for (int i = 0; i < 4; i++)
                clip[j] += vp[i] * f.world.proj[i * 4 + j];
        if (clip[3] > 0.1f) {
            const float sx = clip[0] / clip[3] * xscale, sy = clip[1] / clip[3];
            const float off = sqrtf(sx * sx + sy * sy);
            const float seen = off < 1.0f ? 1.0f : off > 2.0f ? 0.0f : 2.0f - off;   // fading as it leaves the screen
            const float k = s_light.godRays * seen * (1.0f - s_rain) * (f.world.night ? 0.3f : 1.0f);
            if (k > 0.001f) {
                glBindFramebuffer(GL_FRAMEBUFFER, s_raysFbo);
                glViewport(0, 0, hw, hh);
                glUseProgram(s_pRays);
                glActiveTexture(GL_TEXTURE1);
                glBindTexture(GL_TEXTURE_2D, s_distTex);
                glActiveTexture(GL_TEXTURE0);
                glBindTexture(GL_TEXTURE_2D, s_fboTex);
                glUniform2f(glGetUniformLocation(s_pRays, "uSun"), sx * 0.5f + 0.5f, sy * 0.5f + 0.5f);
                glUniform4f(glGetUniformLocation(s_pRays, "uRay"), 0.85f, 0.965f, 1.0f, (float)W / (float)H);
                glDrawArrays(GL_TRIANGLES, 0, 3);
                for (int c = 0; c < 3; c++)
                    raysOn[c] = k * (0.6f + 0.4f * f.world.sunColour[c]);
            }
        }
    }
    glBindFramebuffer(GL_FRAMEBUFFER, s_postFbo);
    glViewport(0, 0, W, H);
    glUseProgram(s_pComp);
    glActiveTexture(GL_TEXTURE4);
    glBindTexture(GL_TEXTURE_2D, s_raysTex);
    glUniform3fv(glGetUniformLocation(s_pComp, "uRaysOn"), 1, raysOn);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, s_fboTex);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, s_aoTex);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(GL_TEXTURE_2D, s_bloomTex[0]);
    glActiveTexture(GL_TEXTURE3);
    glBindTexture(GL_TEXTURE_2D, s_writeDist ? s_distTex : s_depth);
    glUniform2f(glGetUniformLocation(s_pComp, "uAoTexel"), 1.0f / (float)hw, 1.0f / (float)hh);
    glUniform4f(glGetUniformLocation(s_pComp, "uOn"), s_light.ao ? 1.0f : 0.0f, s_light.bloom,
                s_light.grade ? 1.0f : 0.0f, (float)W / (float)H);
    glUniform4f(glGetUniformLocation(s_pComp, "uGrade"), s_light.contrast, s_light.saturation, s_light.warmth,
                s_light.vignette);
    glUniform1f(glGetUniformLocation(s_pComp, "uBright"), s_base.moods && s_moodSet ? s_moodNow.brightness : 1.0f);
    static const bool aoView = getenv("WOTS2_AO_VIEW") != nullptr;
    glUniform1f(glGetUniformLocation(s_pComp, "uAoView"), aoView ? (float)atoi(getenv("WOTS2_AO_VIEW")) : 0.0f);
    glUniform4f(glGetUniformLocation(s_pComp, "uDof"), s_writeDist ? s_light.dof : 0.0f, s_light.dofFocus, (float)H, 0.0f);
    glDrawArrays(GL_TRIANGLES, 0, 3);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, s_shadowTex != 0 ? s_shadowTex : s_noShadowTex);
    glActiveTexture(GL_TEXTURE0);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s_postFbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s_fbo);
    glBlitFramebuffer(0, 0, W, H, 0, 0, W, H, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, s_fbo);
    glEnable(GL_BLEND);
}

// ── Playing a list ─────────────────────────────────────────────────────────
static std::vector<Vertex> s_tmp2;
static std::vector<Vertex3> s_tmp3;

static inline float mix(float a, float b, float t) { return a + (b - a) * t; }

// A draw's vertices: its own, or (in between) part of the way from the
// matching draw of the frame before; then moved for a wider picture.
static const Vertex* verts2(const Frame& f, const Cmd& c, const Frame* before, float t) {
    const Vertex* v = f.v2.data() + c.first;
    const bool between = before != nullptr && c.lerp;
    const bool wide = s_xoff > 0.0f && (c.flags & (kSpan | kFrameTex)) != 0;
    if (!between && !wide)
        return v;
    s_tmp2.assign(v, v + c.count);
    if (between) {
        const Vertex* a = before->v2.data() + before->cmds[(size_t)c.match].first;
        for (int i = 0; i < c.count; i++) {
            Vertex& o = s_tmp2[(size_t)i];
            o.x = mix(a[i].x, o.x, t); o.y = mix(a[i].y, o.y, t);
            o.r = mix(a[i].r, o.r, t); o.g = mix(a[i].g, o.g, t);
            o.b = mix(a[i].b, o.b, t); o.a = mix(a[i].a, o.a, t);
        }
    }
    if (wide)
        for (Vertex& o : s_tmp2) {
            // (The frame as a texture: its texels are the whole, wider frame.)
            if (c.flags & kFrameTex)
                o.u = (o.u * (float)s_width + s_xoff) / s_lw;
            if (c.flags & kSpan) {
                const float push = o.x <= 0.5f ? -s_xoff : o.x >= (float)s_width - 0.5f ? s_xoff : 0.0f;
                o.x += push;
                if (c.flags & kFrameTex)
                    o.u += push / s_lw;
            }
        }
    return s_tmp2.data();
}
static const Vertex3* verts3(const Frame& f, const Cmd& c, const Frame* before, float t) {
    const Vertex3* v = f.v3.data() + c.first;
    const bool between = before != nullptr && c.lerp;
    if (!between && c.op != Op::DrawDepth)
        return v;
    s_tmp3.assign(v, v + c.count);
    if (between) {
        const Vertex3* a = before->v3.data() + before->cmds[(size_t)c.match].first;
        for (int i = 0; i < c.count; i++) {
            Vertex3& o = s_tmp3[(size_t)i];
            o.x = mix(a[i].x, o.x, t); o.y = mix(a[i].y, o.y, t); o.z = mix(a[i].z, o.z, t);
            if (c.lerpUv) { o.u = mix(a[i].u, o.u, t); o.v = mix(a[i].v, o.v, t); }
            o.r = mix(a[i].r, o.r, t); o.g = mix(a[i].g, o.g, t);
            o.b = mix(a[i].b, o.b, t); o.a = mix(a[i].a, o.a, t);
        }
    }
    if (c.op == Op::DrawDepth)
        for (Vertex3& o : s_tmp3) {     // screen positions → clip space (the 3D vertex shader turns y over)
            float x = o.x;
            if (s_xoff > 0.0f) {
                if (c.flags & kFrameTex)
                    o.u = (o.u * (float)s_width + s_xoff) / s_lw;
                if (c.flags & kSpan) {
                    const float push = x <= 0.5f ? -s_xoff : x >= (float)s_width - 0.5f ? s_xoff : 0.0f;
                    x += push;
                    if (c.flags & kFrameTex)
                        o.u += push / s_lw;
                }
            }
            o.x = (x + s_xoff) / s_lw * 2.0f - 1.0f;
            o.y = 1.0f - o.y / (float)s_height * 2.0f;
        }
    return s_tmp3.data();
}

// The current 3D view's uniforms, uploaded lazily to whichever program
// (plain or skinned) first draws in the view.
static float s_viewMvp[16] = {}, s_viewXScale = 1.0f, s_viewFog[4] = {}, s_viewFogColor[3] = {};
static int s_viewKind = 0;
static float s_alphaRef3dVal = 0.5f;
static void state_3d(const float* mvp, float xscale, int kind = 0) {
    s_viewDist = kind == (int)hal::gs::View::Map || kind == (int)hal::gs::View::Model;
    dist_buffers(s_viewDist);
    memcpy(s_viewMvp, mvp, sizeof s_viewMvp);
    s_viewXScale = xscale;
    s_viewKind = s_litFrame && !s_inTarget ? kind : 0;
    memcpy(s_viewFog, s_fog, sizeof s_viewFog);
    memcpy(s_viewFogColor, s_fogColor, sizeof s_viewFogColor);
    s_alphaRef3dVal = 0.5f;
    s_locs3d.viewDirty = s_locsSkin.viewDirty = true;
    s_locs3dFast.viewDirty = s_locsSkinFast.viewDirty = true;
    s_locsFx.viewDirty = true;
    set_depth_test(true);
    glDepthFunc(GL_LEQUAL);
    set_depth_mask(true);
    // (One depth buffer for the whole frame, cleared when it begins:
    // everything hides and is hidden by everything else, whoever draws it.)
}
// Make `prog` current with the view + lighting uniforms it is missing.
// Returns its locations.
static FsLocs& ensure_prog3d(GLuint prog, FsLocs& L) {
    use_program(prog);
    if (L.viewDirty) {
        L.viewDirty = false;
        glUniform1i(L.kind, s_viewKind);
        // row-major, row-vector = column-major, column-vector
        glUniformMatrix4fv(L.mvp, 1, GL_FALSE, s_viewMvp);
        glUniform1f(L.xscale, s_viewXScale);
        glUniform4fv(L.fog, 1, s_viewFog);
        glUniform3fv(L.fogColor, 1, s_viewFogColor);
    }
    ensure_lighting(L);
    if (L.alphaRefSet != s_alphaRef3dVal) {
        glUniform1f(L.alphaRef, s_alphaRef3dVal);
        L.alphaRefSet = s_alphaRef3dVal;
    }
    return L;
}
static void set_cutout(FsLocs& L, int v) {
    if (L.cutoutSet != v) {
        glUniform1i(L.cutout, v);
        L.cutoutSet = v;
    }
}
static void bias(int steps) {
    if (s_stateBias == steps)
        return;
    s_stateBias = steps;
    if (steps == 0) {
        glDisable(GL_POLYGON_OFFSET_FILL);
    } else {
        glEnable(GL_POLYGON_OFFSET_FILL);
        glPolygonOffset((float)steps * 0.15f, (float)steps * 2.0f);
    }
}
static void overlay(bool on) {
    s_overlayOn = on;
    dist_buffers(s_viewDist && !on);    // (a blended overlay hides nothing: no distance)
    set_depth_mask(!on);
    s_alphaRef3dVal = on ? 0.02f : 0.5f;
    if (on && !s_inTarget)
        blend_restore();   // an overlay blends, whatever a fast draw left
}
static void state_2d() {
    s_viewDist = false;
    bias(0);
    overlay(false);
    if (!s_inTarget)
        blend_restore();   // 2D blends; only the target draws unblended
    set_depth_test(false);
    use_program(s_program);
    bind_vao(s_vao);
}

// Plays a frame's list into the frame buffer.  With `before` and t < 1: the
// picture part of the way (t) from the frame before to this one.
// ── Culling ─────────────────────────────────────────────────────────────────
// Everything 3D is recorded whole (so the in-between pictures pair the same
// draws whatever is in view) and culled as it is played: a mesh whose box —
// its own, and the frame before's when it is drawn part of the way from that
// — lies wholly outside one side of the view, or (map and models, with fog)
// further than the fog's end, is not drawn.  The view is the one the vertex
// shader uses, the widescreen narrowing included.  WOTS2_NO_CULL=1 draws all.
static float s_playMvp[16], s_playXScale = 1.0f, s_playEye[3];
static int s_playKind = 0;
static bool s_playEyeSet = false;
static int s_culled = 0, s_drawn = 0;
static bool box_outside(const float* lo, const float* hi, const float* m, float xscale) {
    int out[6] = {};
    for (int i = 0; i < 8; i++) {
        const float p[3] = {i & 1 ? hi[0] : lo[0], i & 2 ? hi[1] : lo[1], i & 4 ? hi[2] : lo[2]};
        float c[4];
        for (int j = 0; j < 4; j++)
            c[j] = p[0] * m[j] + p[1] * m[4 + j] + p[2] * m[8 + j] + m[12 + j];
        c[0] *= xscale;
        out[0] += c[0] < -c[3];
        out[1] += c[0] > c[3];
        out[2] += c[1] < -c[3];
        out[3] += c[1] > c[3];
        out[4] += c[2] < -c[3];
        out[5] += c[2] > c[3];
    }
    for (int k = 0; k < 6; k++)
        if (out[k] == 8)
            return true;
    return false;
}
static void mesh_box(const Cmd& c, const Frame* before, float* lo, float* hi) {
    memcpy(lo, c.f, 3 * sizeof(float));
    memcpy(hi, c.f + 3, 3 * sizeof(float));
    if (before != nullptr && c.lerp && c.match >= 0) {
        const float* o = before->cmds[(size_t)c.match].f;
        for (int k = 0; k < 3; k++) {
            lo[k] = o[k] < lo[k] ? o[k] : lo[k];
            hi[k] = o[3 + k] > hi[k] ? o[3 + k] : hi[k];
        }
    }
}
static bool culled(const Cmd& c, const Frame* before) {
    static const bool off = getenv("WOTS2_NO_CULL") != nullptr;
    if (off || c.count == 0)
        return false;
    float lo[3], hi[3];
    mesh_box(c, before, lo, hi);
    if (lo[0] > hi[0])
        return false;
    if (box_outside(lo, hi, s_playMvp, s_playXScale))
        return true;
    if (s_fog[3] > 0.5f && s_playEyeSet &&
        (s_playKind == (int)hal::gs::View::Map || s_playKind == (int)hal::gs::View::Model)) {
        float d2 = 0.0f;                // the box's nearest point to the eye
        for (int k = 0; k < 3; k++) {
            const float e = s_playEye[k], v = e < lo[k] ? lo[k] - e : e > hi[k] ? e - hi[k] : 0.0f;
            d2 += v * v;
        }
        const float fogEnd = s_fog[2] + 2.0f;
        if (d2 > fogEnd * fogEnd)
            return true;
    }
    return false;
}


// Upload a skinned draw's pose (bones UBO + light uniforms), once per pose
// per play and program (the proven-opaque skin program has its own
// uniform locations, so the same pose drawn through both uploads twice).
// Between pictures the pose is lerped from the matching draw of
// the frame before, like the vertices used to be.
static long long s_lastSkinPose = -1;
static long long s_lastSkinUboPose = -1;   // Beta 4: UBO content key (no program)
static void upload_skin_pose(const Frame& f, const Cmd& c, const Frame* before, float t,
                             FsLocs& L, bool fast) {
    const long long key = ((long long)c.i << 2) | (before != nullptr && c.lerp ? 2 : 0) |
                          (fast ? 1 : 0);
    if (key == s_lastSkinPose)
        return;
    s_lastSkinPose = key;
    // Beta 4: the bone UBO content is the same for the fast and the
    // discard program (one binding point), so a pose drawn through
    // both uploads its 3.5 KB once, not twice; only the per-program
    // light uniforms below are re-sent on a program switch.
    const long long uboKey = ((long long)c.i << 1) | (before != nullptr && c.lerp ? 1 : 0);
    const bool uploadUbo = uboKey != s_lastSkinUboPose;
    s_lastSkinUboPose = uboKey;
    const SkinPose& pose = f.skins[(size_t)c.i];
    static float bones[56][16];
    hal::gs::SkinLight light = pose.light;
    if (before != nullptr && c.lerp && c.match >= 0) {
        const Cmd& o = before->cmds[(size_t)c.match];
        if (o.meshKind == 2 && o.i >= 0 && o.i < (int)before->skins.size()) {
            const SkinPose& a = before->skins[(size_t)o.i];
            for (int i = 0; i < 56; i++)
                for (int k = 0; k < 16; k++)
                    bones[i][k] = mix(a.bones[i][k], pose.bones[i][k], t);
            for (int i = 0; i < 3; i++) {
                for (int k = 0; k < 3; k++) {
                    light.dir[i][k] = mix(a.light.dir[i][k], light.dir[i][k], t);
                    light.colour[i][k] = mix(a.light.colour[i][k], light.colour[i][k], t);
                }
                light.ambient[i] = mix(a.light.ambient[i], light.ambient[i], t);
                light.tint[i] = mix(a.light.tint[i], light.tint[i], t);
            }
        } else {
            memcpy(bones, pose.bones, sizeof bones);
        }
    } else {
        memcpy(bones, pose.bones, sizeof bones);
    }
    if (uploadUbo) {
        glBindBuffer(GL_UNIFORM_BUFFER, s_boneUbo);
        glBufferData(GL_UNIFORM_BUFFER, sizeof bones, bones, GL_STREAM_DRAW);
        stats_buf(sizeof bones);
        glBindBufferBase(GL_UNIFORM_BUFFER, 0, s_boneUbo);
    }
    glUniform1i(L.boneCount, pose.boneCount);
    glUniform3fv(L.skinAmbient, 1, light.ambient);
    glUniform3fv(L.skinTint, 1, light.tint);
    glUniform3fv(L.skinDir, 3, &light.dir[0][0]);
    glUniform3fv(L.skinColour, 3, &light.colour[0][0]);
}
static void stats_draw(int kind, int count) {
    s_stats.draws++;
    s_playDraws++;
    s_playVerts += count;
    s_stats.verts += count;
    // kind: View enum (Other=0, Sky=1, Map=2, Model=3) -> map/model/sky/other
    const int slot = kind == (int)hal::gs::View::Map ? 0
                   : kind == (int)hal::gs::View::Model ? 1
                   : kind == (int)hal::gs::View::Sky ? 2 : 3;
    s_stats.kindDraws[slot]++;
}

static void play(const Frame& f, const Frame* before, float t) {
    s_playDraws = 0;
    s_playVerts = 0;
    s_playFx = 0;
    {
        static const int mipBudget = getenv("WOTS2_NO_MIP_BUDGET") ? (1 << 30) : 3;  // Beta 7: per jumlah chain
        s_mipBudget = mipBudget;
        s_mipTexelBudget = getenv("WOTS2_NO_MIP_BUDGET") ? (1L << 40) : (256L << 10);  // Beta 7: 1M->256K texel
        s_mipGenThisPlay = 0;
    }
    // Beta 6 fade hitam: a cutscene/map transition can present a frame
    // where the scene is not drawn yet (no Mesh, only a handful of 2D)
    // but the recorded clear colour is the map's bright sky/fog colour
    // -- one bright flash before the fade/cutscene covers it.  Hold
    // such near-empty frames black instead: loading text/HUD 2D still
    // draws over black, a real scene (any Mesh, or a full 2D screen)
    // is untouched, and the game's own fade wipe is unchanged.
    // Kill switch: WOTS2_NO_FLASH_GUARD.
    bool flashGuard = false;
    {
        static const bool noGuard = getenv("WOTS2_NO_FLASH_GUARD") != nullptr;
        if (!noGuard) {
            int mesh = 0, draw2d = 0;
            float lum = 0;
            for (const Cmd& c : f.cmds) {
                if (c.op == Op::Mesh) mesh++;
                else if (c.op == Op::Draw2D) draw2d++;
                else if (c.op == Op::FrameBegin || c.op == Op::Clear)
                    lum = 0.2126f * c.f[0] + 0.7152f * c.f[1] + 0.0722f * c.f[2];
            }
            flashGuard = mesh == 0 && draw2d < 64 && lum > 0.35f;
            if (flashGuard)
                s_stats.flashGuard++;
        }
    }
    s_playEyeSet = f.world.set;
    if (f.world.set) {
        const float* v = f.world.view;
        for (int k = 0; k < 3; k++)
            s_playEye[k] = -(v[12] * v[k * 4] + v[13] * v[k * 4 + 1] + v[14] * v[k * 4 + 2]);
    }
    static const float kIdentity[16] = {1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1};
    static const float kNoFog[4] = {0, 0, 0, 0};
    const bool scaled = s_physH != s_height;
    lighting_begin(f, before, t);
    state_reset();          // lighting/shadow passes changed GL state freely
    s_lastSkinPose = -1;
    s_lastSkinUboPose = -1;
    glBindFramebuffer(GL_FRAMEBUFFER, s_fbo);
    glViewport(0, 0, s_physW, s_physH);
    state_2d();
    glUniform2f(s_uScreen, s_lw, (float)s_height);
    glUniform1f(s_uXoff, s_xoff);
    glUniform4f(s_uUvRect, -1e9f, -1e9f, 1e9f, 1e9f);
    #ifdef __ANDROID__
            glLineWidth(1.0f);   // ES guarantees only width 1
#else
            glLineWidth(scaled ? (float)s_physH / (float)s_height : 1.0f);
#endif
    s_inTarget = false;
    // The map's second group of meshes (blended, writing no depth: lattices,
    // grass, decals) is drawn after the characters and things, still tested
    // against depth — drawn where it came, a character behind a lattice was
    // drawn later over it (user's report: the monk at Gen'an's).
    struct Deferred { const Cmd* c; int bias, blend; float mvp[16]; float xscale; float fog[4], fogColor[3]; };
    int curBlend = -1;
    int curAlphaRef = (int)lroundf(s_alphaRef * 128.0f);
    // Beta 5: GL is still in the DrawDepth configuration (identity view,
    // fog off, overlay on, fx program current or one use_program away)
    // from the previous fx run, so the next one skips the
    // state_2d()/state_3d() round trip between runs.  Set only when the
    // next non-state op is another DrawDepth; see Op::DrawDepth.
    bool fxStateLive = false;
    std::vector<Deferred> deferred;
    int curBias = 0;
    const auto flush = [&]() {
        if (s_inTarget)
            return;
        blend_restore();   // deferred overlay / 2D / fx / post all blend
        if (deferred.empty())
            return;
        float fog[4], fogColor[3];
        memcpy(fog, s_fog, sizeof fog);
        memcpy(fogColor, s_fogColor, sizeof fogColor);
        for (const Deferred& d : deferred) {
            memcpy(s_fog, d.fog, sizeof s_fog);              // (the map's fog, not whatever came after)
            memcpy(s_fogColor, d.fogColor, sizeof s_fogColor);
            state_3d(d.mvp, d.xscale, (int)hal::gs::View::Map);
            if (d.blend >= 0)
                apply_blend(d.blend);               // (as the map drew it)
            bias(d.bias);
            overlay(true);
            // Beta 4: a deferred overlay draw proven opaque (texture
            // alpha all 255, vertex alpha all >= 1, Normal blend)
            // blends as the identity, so it goes out blend-off with
            // its discard program and depth-mask-off state unchanged
            // (hal/alpha_opaque.h).  The fog-far discard stays live.
            bool vertOpaque = false;
            MeshCacheEntry* entry = nullptr;
            const Vertex3* dynVerts = nullptr;
            if (d.c->meshKind == 1) {
                entry = ensure_static(d.c->cacheKey, d.c->tex,
                                      (const hal::gs::Vtx3*)d.c->src, d.c->count, false);
                if (!entry) continue;
                vertOpaque = entry->vertOpaque;
            } else {
                dynVerts = verts3(f, *d.c, before, t);
                vertOpaque = d.c->count > 0;
                for (int i = 0; i < d.c->count && vertOpaque; i++)
                    vertOpaque = hal::gs::alpha::vertex_alpha_full_f(dynVerts[i].a);
            }
            const bool boDef = blend_off_enabled() && s_viewKind == 0 &&
                               d.blend == (int)hal::gs::Blend::Normal &&
                               s_texOpaque.count(d.c->tex) != 0 && vertOpaque;
            if (boDef) {
                blend_off();
                s_stats.boDef++;
            }
            FsLocs& L = ensure_prog3d(s_program3d, s_locs3d);
            maybe_mipmap(d.c->tex);
            bind_tex(d.c->tex);
            set_cutout(L, 0);
            set_wrap(d.c->tex, GL_REPEAT);
            if (entry) {
                s_stats.staticHits++;
                s_stats.staticSavedKB += (double)entry->bytes / 1024.0;
                bind_vao(entry->vao);
                glDrawArrays(gl_prim(d.c->prim), 0,
                             entry->count < d.c->count ? entry->count : d.c->count);
            } else {
                GLuint buf = fresh_vbo3(dynVerts, d.c->count);
                glDrawArrays(gl_prim(d.c->prim), 0, d.c->count);
                drop_fresh(buf);
            }
            if (boDef)
                blend_restore();
            stats_draw((int)hal::gs::View::Map, d.c->count);
            s_stats.mapCatDraws[2]++;
            s_stats.mapCatVerts[2] += d.c->count;
        }
        deferred.clear();
        if (curBlend >= 0)
            apply_blend(curBlend);
        memcpy(s_fog, fog, sizeof fog);
        memcpy(s_fogColor, fogColor, sizeof fogColor);
        overlay(false);
        bias(0);
        state_2d();
    };
    for (size_t ci = 0; ci < f.cmds.size(); ci++) {
        const Cmd& c = f.cmds[ci];
        if ((c.op == Op::Draw2D || c.op == Op::DrawDepth || c.op == Op::Post) && !s_inTarget) {
            if (!deferred.empty())
                fxStateLive = false;   // the flush ends in state_2d()
            flush();
        }
        switch (c.op) {
        case Op::FrameBegin:
            if (flashGuard) glClearColor(0.f, 0.f, 0.f, 1.f);
            else glClearColor(c.f[0], c.f[1], c.f[2], c.f[3]);
            set_depth_mask(true);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            if (s_writeDist && !s_inTarget) {
                static const float kNothing[4] = {1e9f, 1e9f, 1e9f, 1e9f};
                dist_buffers(true);
                glClearBufferfv(GL_COLOR, 1, kNothing);
                dist_buffers(false);
            }
            break;
        case Op::Clear:
            if (flashGuard) glClearColor(0.f, 0.f, 0.f, 1.f);
            else glClearColor(c.f[0], c.f[1], c.f[2], c.f[3]);
            glClear(GL_COLOR_BUFFER_BIT);
            break;
        case Op::Blend:
            curBlend = c.i;
            apply_blend(c.i);
            break;
        case Op::AlphaRef:
            curAlphaRef = c.i;
            s_alphaRef = (float)c.i / 128.0f;
            use_program(s_program);
            glUniform1f(s_uAlphaRef, s_alphaRef);
            break;
        case Op::Fog:
            memcpy(s_fog, c.f, sizeof(s_fog));
            memcpy(s_fogColor, c.f + 4, sizeof(s_fogColor));
            break;
        case Op::Draw2D: {
            // Batching (0.3-claude, reworked 0.6 for the day-transition
            // EyeCatch): consecutive recorded 2D draws go out as ONE fresh
            // VBO + one glDrawArrays, in the recorded order — nothing is
            // reordered or sorted, 2D order is layering/blending order.
            // The 0.5 log showed the cutscene at 3084 draws -> 3084 GL
            // draws, play 206-305 ms: those quads arrive as 4-vertex
            // TriangleStrips (GsDevice_DrawPrim's sprite path, hle.cpp),
            // each preceded by its own Blend op (set_blend per sprite)
            // and carrying its own set_z — three separate reasons the old
            // identical-state run broke on every single quad.  So now:
            //   - Blend/AlphaRef ops that re-set the CURRENT state are
            //     stepped over (they change nothing);
            //   - strips/fans are expanded to triangles while gathering
            //     (same triangles, same order, same winding parity);
            //   - depth and the UV-rect clamp ride as per-vertex
            //     attributes (s_program2dBatch), so differing z/clamp no
            //     longer breaks a run.  Presence of z must still match:
            //     depth-test on/off cannot vary inside one GL draw.
            // Texture must still match.  A lone draw keeps the old path
            // byte for byte.  One upload per run — never repeated
            // glBufferSubData appends into a buffer with GPU reads
            // pending (the Adreno regression of the November arc).
            // Kill switch: WOTS2_NO_BATCH2D.
            static const bool noBatch = getenv("WOTS2_NO_BATCH2D") != nullptr;
            const auto is_lines = [](const Cmd& d) {
                return (hal::gs::Prim)d.prim == hal::gs::Prim::Lines;
            };
            const auto expanded = [&](const Cmd& d) -> int {
                if (is_lines(d) || (hal::gs::Prim)d.prim == hal::gs::Prim::Triangles)
                    return d.count;
                return d.count >= 3 ? (d.count - 2) * 3 : 0;   // strip/fan
            };
            size_t batchEnd = ci + 1;
            int batchCmds = 1, batchVerts = c.count, batchExpanded = expanded(c);
            if (!noBatch && c.count > 0) {
                for (size_t j = ci + 1; j < f.cmds.size(); j++) {
                    const Cmd& b = f.cmds[j];
                    if (b.op == Op::Blend && curBlend >= 0 && b.i == curBlend)
                        continue;                    // re-sets current state
                    if (b.op == Op::AlphaRef && b.i == curAlphaRef)
                        continue;
                    if (b.op != Op::Draw2D) { s_stats.break2d[3]++; break; }
                    if (b.tex != c.tex) { s_stats.break2d[0]++; break; }
                    if (is_lines(b) != is_lines(c)) { s_stats.break2d[1]++; break; }
                    if (((b.flags ^ c.flags) & kHasZ) != 0) { s_stats.break2d[2]++; break; }
                    if (b.count <= 0 || expanded(b) <= 0) { s_stats.break2d[3]++; break; }
                    if (batchExpanded + expanded(b) > 262144) { s_stats.break2d[3]++; break; }
                    batchExpanded += expanded(b);
                    batchVerts += b.count;
                    batchCmds++;
                    batchEnd = j + 1;
                }
            }
            s_stats.draws2d += (long)batchCmds;
            s_stats.glDraws2d += 1;
            if (batchCmds == 1) {
                use_program(s_program);
                bind_tex(c.tex);
                GLuint freshBuf = fresh_vbo2(verts2(f, c, before, t), c.count);
                const bool rect = scaled && (c.flags & kUvRect) != 0;
                if (rect) {
                    float lo[2] = {c.f[0] + c.f[4], c.f[1] + c.f[5]}, hi[2] = {c.f[2] - c.f[4], c.f[3] - c.f[5]};
                    for (int k = 0; k < 2; k++)
                        if (lo[k] > hi[k])
                            lo[k] = hi[k] = (c.f[k] + c.f[k + 2]) / 2.0f;
                    glUniform4f(s_uUvRect, lo[0], lo[1], hi[0], hi[1]);
                }
                if (c.flags & kHasZ) {
                    set_depth_test(true);
                    glDepthFunc(GL_LEQUAL);
                    set_depth_mask(true);
                    glUniform1f(s_uDepth, (float)((double)(0xFFFFFFu - (c.z & 0xFFFFFFu)) / 16777215.0));
                }
                glDrawArrays(gl_prim(c.prim), 0, c.count);
                stats_draw((int)hal::gs::View::Other, c.count);
                drop_fresh(freshBuf);
                if (c.flags & kHasZ)
                    set_depth_test(false);
                if (rect)
                    glUniform4f(s_uUvRect, -1e9f, -1e9f, 1e9f, 1e9f);
                break;
            }
            // Instanced path (0.6-claude): a mass run (>= 64) of same-prim
            // 4-vertex quads — the EyeCatch pond grid is 3072 of them —
            // goes out as one instanced draw.  Anything else (lines,
            // mixed prims, non-quad counts) keeps the geometry batch
            // below.  Kill switch: WOTS2_NO_INST2D (falls back to the
            // 0.6 geometry batch, same picture).
            static const bool noInst = getenv("WOTS2_NO_INST2D") != nullptr;
            const hal::gs::Prim runPrim = (hal::gs::Prim)c.prim;
            bool instOk = !noInst && s_program2dInst != 0 && batchCmds >= 64 &&
                          (runPrim == hal::gs::Prim::TriangleStrip ||
                           runPrim == hal::gs::Prim::TriangleFan);
            if (instOk) {
                for (size_t k = ci; k < batchEnd && instOk; k++) {
                    const Cmd& d = f.cmds[k];
                    if (d.op == Op::Draw2D &&
                        ((hal::gs::Prim)d.prim != runPrim || d.count != 4))
                        instOk = false;
                }
            }
            if (instOk) {
                static std::vector<Vertex2dInst> insts;
                insts.clear();
                insts.reserve((size_t)batchCmds);
                for (size_t k = ci; k < batchEnd; k++) {
                    const Cmd& d = f.cmds[k];
                    if (d.op != Op::Draw2D)
                        continue;
                    const Vertex* v = verts2(f, d, before, t);
                    Vertex2dInst in{};
                    for (int q = 0; q < 4; q++) {
                        in.pos[q][0] = v[q].x; in.pos[q][1] = v[q].y;
                        in.uv[q][0] = v[q].u;  in.uv[q][1] = v[q].v;
                        in.col[q][0] = v[q].r; in.col[q][1] = v[q].g;
                        in.col[q][2] = v[q].b; in.col[q][3] = v[q].a;
                    }
                    in.depth = (d.flags & kHasZ)
                        ? (float)((double)(0xFFFFFFu - (d.z & 0xFFFFFFu)) / 16777215.0)
                        : 0.0f;
                    in.rect[0] = -1e9f; in.rect[1] = -1e9f;
                    in.rect[2] = 1e9f;  in.rect[3] = 1e9f;
                    if (scaled && (d.flags & kUvRect)) {
                        in.rect[0] = d.f[0] + d.f[4]; in.rect[1] = d.f[1] + d.f[5];
                        in.rect[2] = d.f[2] - d.f[4]; in.rect[3] = d.f[3] - d.f[5];
                        for (int q = 0; q < 2; q++)
                            if (in.rect[q] > in.rect[q + 2])
                                in.rect[q] = in.rect[q + 2] = (d.f[q] + d.f[q + 2]) / 2.0f;
                    }
                    insts.push_back(in);
                }
                use_program(s_program2dInst);
                glUniform2f(s_uScreenI, s_lw, (float)s_height);
                glUniform1f(s_uXoffI, s_xoff);
                glUniform1f(s_uAlphaRefI, s_alphaRef);
                bind_tex(c.tex);
                GLuint freshBuf = fresh_vbo2inst(insts.data(), (int)insts.size(),
                                                 runPrim == hal::gs::Prim::TriangleFan);
                if (c.flags & kHasZ) {
                    set_depth_test(true);
                    glDepthFunc(GL_LEQUAL);
                    set_depth_mask(true);
                }
                glDrawArraysInstanced(GL_TRIANGLES, 0, 6, (GLsizei)insts.size());
                stats_draw((int)hal::gs::View::Other, batchVerts);
                s_stats.instQuads += (long)insts.size();
                s_stats.instDraws += 1;
                drop_fresh(freshBuf);
                if (c.flags & kHasZ)
                    set_depth_test(false);
                ci = batchEnd - 1;
                break;
            }
            // Gather the run expanded to triangles (lines stay lines),
            // each vertex carrying its draw's depth and UV-rect clamp.
            static std::vector<Vertex2dBatch> gathered;
            gathered.clear();
            gathered.reserve((size_t)batchExpanded);
            for (size_t k = ci; k < batchEnd; k++) {
                const Cmd& d = f.cmds[k];
                if (d.op != Op::Draw2D)
                    continue;                        // stepped-over state op
                const Vertex* v = verts2(f, d, before, t);
                const float depth = (d.flags & kHasZ)
                    ? (float)((double)(0xFFFFFFu - (d.z & 0xFFFFFFu)) / 16777215.0)
                    : 0.0f;
                float rect[4] = {-1e9f, -1e9f, 1e9f, 1e9f};
                if (scaled && (d.flags & kUvRect)) {
                    rect[0] = d.f[0] + d.f[4]; rect[1] = d.f[1] + d.f[5];
                    rect[2] = d.f[2] - d.f[4]; rect[3] = d.f[3] - d.f[5];
                    for (int q = 0; q < 2; q++)
                        if (rect[q] > rect[q + 2])
                            rect[q] = rect[q + 2] = (d.f[q] + d.f[q + 2]) / 2.0f;
                }
                const auto push_v = [&](const Vertex& in) {
                    gathered.push_back({in.x, in.y, in.u, in.v, in.r, in.g, in.b, in.a,
                                        depth, {rect[0], rect[1], rect[2], rect[3]}});
                };
                const hal::gs::Prim prim = (hal::gs::Prim)d.prim;
                if (prim == hal::gs::Prim::TriangleStrip) {
                    for (int i = 0; i + 2 < d.count; i++) {
                        // GL strip winding alternates; keep it exact.
                        if (i % 2 == 0) { push_v(v[i]); push_v(v[i + 1]); push_v(v[i + 2]); }
                        else            { push_v(v[i + 1]); push_v(v[i]); push_v(v[i + 2]); }
                    }
                } else if (prim == hal::gs::Prim::TriangleFan) {
                    for (int i = 1; i + 1 < d.count; i++) {
                        push_v(v[0]); push_v(v[i]); push_v(v[i + 1]);
                    }
                } else {
                    for (int i = 0; i < d.count; i++)
                        push_v(v[i]);
                }
            }
            use_program(s_program2dBatch);
            glUniform2f(s_uScreenB, s_lw, (float)s_height);
            glUniform1f(s_uXoffB, s_xoff);
            glUniform1f(s_uAlphaRefB, s_alphaRef);
            bind_tex(c.tex);
            GLuint freshBuf = fresh_vbo2batch(gathered.data(), (int)gathered.size());
            if (c.flags & kHasZ) {
                set_depth_test(true);
                glDepthFunc(GL_LEQUAL);
                set_depth_mask(true);
            }
            glDrawArrays(is_lines(c) ? GL_LINES : GL_TRIANGLES, 0, (GLsizei)gathered.size());
            stats_draw((int)hal::gs::View::Other, batchVerts);
            drop_fresh(freshBuf);
            if (c.flags & kHasZ)
                set_depth_test(false);
            ci = batchEnd - 1;   // the for loop steps past the batch
            break;
        }
        case Op::DrawDepth: {
            // World effects (0.8, the hatake fire): a flame particle is
            // one 4-vertex TriangleStrip projected by the game itself
            // (Particle_DrawSquare -> DrawProjected -> draw_prim_depth),
            // ~460 of them a frame in the Gen'an cutscene, each formerly
            // its own fresh VBO + draw (play 21-26 ms, kinds other ~490).
            // Consecutive DrawDepth cmds with the same texture and blend
            // now go out as ONE fresh VBO + one draw, strips/fans expanded
            // to triangles in recorded order — nothing reordered, so the
            // additive/normal layering is exactly as recorded.  Blend ops
            // that re-set the current mode are stepped over; a real blend
            // change (Fx_SetBlend only records on change) ends the run.
            // Effect textures also get the lazy capped mip chain map
            // textures get (they never reached maybe_mipmap before: this
            // path is neither Mesh nor 2D), so minified flame sprites stop
            // thrashing the texture cache.  Kill switches:
            // WOTS2_NO_FXBATCH, WOTS2_NO_FXMIP.
            //
            // Beta 5 (the hit/kill burst: fx=47, gpu 43.3 ms at 2.0x, fx
            // merge ratio only ~2.7 in combat):
            //  - fxbrk counters name what ends each run (t/b/a/o/l), so
            //    the next log says whether texture, blend, alphaRef,
            //    another op or lines is the splitter worth attacking.
            //  - No state_2d() between fx runs: when the next non-state
            //    op is another DrawDepth the identity view / fog-off /
            //    overlay / fx program stay live across the intervening
            //    Blend/AlphaRef/Fog/Bias/Overlay ops (each still executes
            //    exactly as recorded; fx_setup re-applies overlay(true)
            //    and ensure_prog3d switches the program back after an
            //    AlphaRef op).  Kept only while polygon-offset bias is
            //    0: state_2d() used to zero it after every run, so a
            //    nonzero bias must still be zeroed there, while a Bias
            //    op between runs sets it for the next run either way.
            //    Kill switch: WOTS2_NO_FXSTATE.
            //  - Provably invisible primitives are not gathered/drawn
            //    (fxSkip): every vertex alpha exactly 0 (interpolated
            //    alpha is 0, the 0.02 discard already dropped every
            //    fragment, and all three blend modes are the identity
            //    at src alpha 0), an exactly degenerate triangle
            //    (cross == 0 in clip space: no fragments), or a bbox
            //    wholly outside the clip volume (2 logical pixels of
            //    margin in x/y; z strict).  Lines get no degenerate
            //    test: a zero-length line may rasterize a point.
            //    Non-finite coordinates are never skipped on geometry.
            //    Kill switch: WOTS2_NO_FXSKIP.
            //  - The fx fragment shader (kFragmentShaderFx) is the
            //    classic branch with kind/cutout/fog folded off.
            // A fresh VBO per run stays: a persistent/ring buffer means
            // orphan-per-draw or glBufferSubData appends into a buffer
            // with GPU reads pending, both proven catastrophic on this
            // Adreno in the November arc (see the perf-paths note).
            static const bool noFxBatch = getenv("WOTS2_NO_FXBATCH") != nullptr;
            static const bool noFxMip = getenv("WOTS2_NO_FXMIP") != nullptr;
            static const bool noFxSkip = getenv("WOTS2_NO_FXSKIP") != nullptr;
            static const bool noFxState = getenv("WOTS2_NO_FXSTATE") != nullptr;
            static const bool noFxShader = getenv("WOTS2_NO_FXSHADER") != nullptr;
            const auto fx_lines = [](const Cmd& d) {
                return (hal::gs::Prim)d.prim == hal::gs::Prim::Lines;
            };
            const auto fx_expanded = [&](const Cmd& d) -> int {
                if (fx_lines(d) || (hal::gs::Prim)d.prim == hal::gs::Prim::Triangles)
                    return d.count;
                return d.count >= 3 ? (d.count - 2) * 3 : 0;   // strip/fan
            };
            // Skip predicates on verts3() output: x/y already clip space
            // (w = 1 under the identity view; the shader's y flip keeps
            // the bounds symmetric), z the recorded depth, a the lerped
            // vertex alpha.
            const float fxMarginX = 4.0f / s_lw;                 // 2 logical px
            const float fxMarginY = 4.0f / (float)s_height;
            const auto fx_bbox_out = [&](float minX, float maxX, float minY,
                                         float maxY, float minZ, float maxZ) {
                return maxX < -1.0f - fxMarginX || minX > 1.0f + fxMarginX ||
                       maxY < -1.0f - fxMarginY || minY > 1.0f + fxMarginY ||
                       maxZ < -1.0f || minZ > 1.0f;
            };
            const auto fx_finite = [](const Vertex3& p) {
                return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
            };
            const auto fx_tri_skip = [&](const Vertex3& p, const Vertex3& q,
                                         const Vertex3& r) {
                if (noFxSkip)
                    return false;
                if (p.a == 0.0f && q.a == 0.0f && r.a == 0.0f)
                    return true;
                if (!fx_finite(p) || !fx_finite(q) || !fx_finite(r))
                    return false;
                if (fx_bbox_out(fminf(p.x, fminf(q.x, r.x)), fmaxf(p.x, fmaxf(q.x, r.x)),
                                fminf(p.y, fminf(q.y, r.y)), fmaxf(p.y, fmaxf(q.y, r.y)),
                                fminf(p.z, fminf(q.z, r.z)), fmaxf(p.z, fmaxf(q.z, r.z))))
                    return true;
                const float cross = (q.x - p.x) * (r.y - p.y) -
                                    (q.y - p.y) * (r.x - p.x);
                return cross == 0.0f;
            };
            const auto fx_seg_skip = [&](const Vertex3& p, const Vertex3& q) {
                if (noFxSkip)
                    return false;
                if (p.a == 0.0f && q.a == 0.0f)
                    return true;
                if (!fx_finite(p) || !fx_finite(q))
                    return false;
                return fx_bbox_out(fminf(p.x, q.x), fmaxf(p.x, q.x),
                                   fminf(p.y, q.y), fmaxf(p.y, q.y),
                                   fminf(p.z, q.z), fmaxf(p.z, q.z));
            };
            size_t fxEnd = ci + 1;
            int fxCmds = 1, fxVerts = c.count, fxExpanded = fx_expanded(c);
            if (!noFxBatch && c.count > 0 && fxExpanded > 0) {
                for (size_t j = ci + 1; j < f.cmds.size(); j++) {
                    const Cmd& b = f.cmds[j];
                    if (b.op == Op::Blend) {
                        if (curBlend >= 0 && b.i == curBlend)
                            continue;                // re-sets current state
                        s_stats.fxBreak[1]++;
                        break;
                    }
                    if (b.op == Op::AlphaRef) {
                        if (b.i == curAlphaRef)
                            continue;
                        s_stats.fxBreak[2]++;
                        break;
                    }
                    if (b.op != Op::DrawDepth) { s_stats.fxBreak[3]++; break; }
                    if (b.tex != c.tex) { s_stats.fxBreak[0]++; break; }
                    if (fx_lines(b) != fx_lines(c)) { s_stats.fxBreak[4]++; break; }
                    if (b.count <= 0 || fx_expanded(b) <= 0 ||
                        fxExpanded + fx_expanded(b) > 262144) {
                        s_stats.fxBreak[3]++;
                        break;
                    }
                    fxExpanded += fx_expanded(b);
                    fxVerts += b.count;
                    fxCmds++;
                    fxEnd = j + 1;
                }
            }
            s_stats.fxCmds += (long)fxCmds;
            s_playFx += fxCmds;
            // Enter (or stay in) the fx configuration.  On a kept state
            // the view uniforms are already the identity/fog-off ones
            // and viewDirty is false, so ensure_prog3d only switches
            // the program back if an AlphaRef op took it; overlay(true)
            // restores depth-mask-off/alphaRef 0.02 after an intervening
            // Overlay op.  maybe_mipmap/bind/wrap run even for a fully
            // skipped run, preserving their side effects for later draws
            // of the same texture.
            const bool reuseFx = fxStateLive && !noFxState;
            const auto fx_setup = [&]() {
                if (!reuseFx) {
                    state_3d(kIdentity, 1.0f);
                    memcpy(s_viewFog, kNoFog, sizeof s_viewFog);
                    s_locs3d.viewDirty = s_locsSkin.viewDirty = true;
                    s_locs3dFast.viewDirty = s_locsSkinFast.viewDirty = true;
                    s_locsFx.viewDirty = true;
                }
                overlay(true);
                FsLocs& L = (!noFxShader && s_programFx != 0)
                    ? ensure_prog3d(s_programFx, s_locsFx)
                    : ensure_prog3d(s_program3d, s_locs3d);
                set_cutout(L, 0);
                if (!noFxMip)
                    maybe_mipmap(c.tex);
                bind_tex(c.tex);
                set_wrap(c.tex, GL_CLAMP_TO_EDGE);
            };
            // Leave the fx configuration live only if another DrawDepth
            // follows the intervening state ops; anything else gets the
            // old state_2d() before it, so no fx state leaks onwards.
            const auto fx_finish = [&](size_t after) {
                bool keep = false;
                if (!noFxState && s_stateBias == 0) {
                    for (size_t j = after; j < f.cmds.size(); j++) {
                        const Op op = f.cmds[j].op;
                        if (op == Op::Blend || op == Op::AlphaRef ||
                            op == Op::Fog || op == Op::Bias || op == Op::Overlay)
                            continue;
                        keep = op == Op::DrawDepth;
                        break;
                    }
                }
                if (keep) {
                    fxStateLive = true;
                } else {
                    fxStateLive = false;
                    state_2d();
                }
            };
            if (fxCmds == 1) {
                const Vertex3* v = verts3(f, c, before, t);
                // A lone cmd keeps its old draw byte for byte unless
                // every expanded primitive is provably invisible.
                int prims = 0;
                bool allSkip = !noFxSkip && c.count > 0;
                if (allSkip) {
                    const hal::gs::Prim prim = (hal::gs::Prim)c.prim;
                    if (prim == hal::gs::Prim::Lines) {
                        for (int i = 0; i + 1 < c.count; i += 2) {
                            prims++;
                            if (!fx_seg_skip(v[i], v[i + 1]))
                                allSkip = false;
                        }
                    } else if (prim == hal::gs::Prim::TriangleStrip) {
                        for (int i = 0; i + 2 < c.count; i++) {
                            prims++;
                            const bool skip = (i % 2 == 0)
                                ? fx_tri_skip(v[i], v[i + 1], v[i + 2])
                                : fx_tri_skip(v[i + 1], v[i], v[i + 2]);
                            if (!skip)
                                allSkip = false;
                        }
                    } else if (prim == hal::gs::Prim::TriangleFan) {
                        for (int i = 1; i + 1 < c.count; i++) {
                            prims++;
                            if (!fx_tri_skip(v[0], v[i], v[i + 1]))
                                allSkip = false;
                        }
                    } else {   // Triangles
                        for (int i = 0; i + 2 < c.count; i += 3) {
                            prims++;
                            if (!fx_tri_skip(v[i], v[i + 1], v[i + 2]))
                                allSkip = false;
                        }
                    }
                    if (prims == 0)
                        allSkip = false;
                }
                fx_setup();
                if (allSkip) {
                    s_stats.fxSkip += (long)prims;
                } else {
                    GLuint buf = fresh_vbo3(v, c.count);
                    glDrawArrays(gl_prim(c.prim), 0, c.count);
                    s_stats.fxDraws += 1;
                    stats_draw((int)hal::gs::View::Other, c.count);
                    drop_fresh(buf);
                }
                fx_finish(ci + 1);
                break;
            }
            // Gather the run expanded to triangles (lines stay lines),
            // dropping provably invisible primitives.  verts3() applies
            // each cmd's own screen->clip transform (and frame-tex/span
            // UV fixups) into s_tmp3, so copy per cmd.
            static std::vector<Vertex3> fxGathered;
            fxGathered.clear();
            fxGathered.reserve((size_t)fxExpanded);
            for (size_t k = ci; k < fxEnd; k++) {
                const Cmd& d = f.cmds[k];
                if (d.op != Op::DrawDepth)
                    continue;                        // stepped-over state op
                const Vertex3* v = verts3(f, d, before, t);
                const hal::gs::Prim prim = (hal::gs::Prim)d.prim;
                if (prim == hal::gs::Prim::TriangleStrip) {
                    for (int i = 0; i + 2 < d.count; i++) {
                        // GL strip winding alternates; keep it exact.
                        const Vertex3& p = (i % 2 == 0) ? v[i] : v[i + 1];
                        const Vertex3& q = (i % 2 == 0) ? v[i + 1] : v[i];
                        if (fx_tri_skip(p, q, v[i + 2])) {
                            s_stats.fxSkip++;
                            continue;
                        }
                        fxGathered.push_back(p);
                        fxGathered.push_back(q);
                        fxGathered.push_back(v[i + 2]);
                    }
                } else if (prim == hal::gs::Prim::TriangleFan) {
                    for (int i = 1; i + 1 < d.count; i++) {
                        if (fx_tri_skip(v[0], v[i], v[i + 1])) {
                            s_stats.fxSkip++;
                            continue;
                        }
                        fxGathered.push_back(v[0]);
                        fxGathered.push_back(v[i]);
                        fxGathered.push_back(v[i + 1]);
                    }
                } else if (prim == hal::gs::Prim::Lines) {
                    int i = 0;
                    for (; i + 1 < d.count; i += 2) {
                        if (fx_seg_skip(v[i], v[i + 1])) {
                            s_stats.fxSkip++;
                            continue;
                        }
                        fxGathered.push_back(v[i]);
                        fxGathered.push_back(v[i + 1]);
                    }
                    if (i < d.count)
                        fxGathered.push_back(v[i]);   // trailing vertex: GL ignores it
                } else {   // Triangles
                    int i = 0;
                    for (; i + 2 < d.count; i += 3) {
                        if (fx_tri_skip(v[i], v[i + 1], v[i + 2])) {
                            s_stats.fxSkip++;
                            continue;
                        }
                        fxGathered.push_back(v[i]);
                        fxGathered.push_back(v[i + 1]);
                        fxGathered.push_back(v[i + 2]);
                    }
                    for (; i < d.count; i++)
                        fxGathered.push_back(v[i]);   // remainder: GL ignores it
                }
            }
            fx_setup();
            if (!fxGathered.empty()) {
                GLuint buf = fresh_vbo3(fxGathered.data(), (int)fxGathered.size());
                glDrawArrays(fx_lines(c) ? GL_LINES : GL_TRIANGLES, 0,
                             (GLsizei)fxGathered.size());
                s_stats.fxDraws += 1;
                stats_draw((int)hal::gs::View::Other, fxVerts);
                drop_fresh(buf);
            }
            fx_finish(fxEnd);
            ci = fxEnd - 1;   // the for loop steps past the batch
            break;
        }
        case Op::Begin3D: {
            float m[16];
            memcpy(m, c.f, sizeof(m));
            if (before != nullptr && c.match >= 0) {
                const float* a = before->cmds[(size_t)c.match].f;
                for (int k = 0; k < 16; k++)
                    m[k] = mix(a[k], m[k], t);
            }
            memcpy(s_playMvp, m, sizeof m);
            s_playXScale = s_inTarget ? 1.0f : (float)s_width / s_lw;
            s_playKind = c.i;
            state_3d(m, s_playXScale, c.i);
            break;
        }
        case Op::Mesh: {
            if (culled(c, before)) {
                s_culled++;
                s_stats.culled++;
                break;
            }
            s_drawn++;
            static const bool noDefer = getenv("WOTS2_NO_DEFER") != nullptr;     // (debug: the old order)
            if (s_overlayOn && s_playKind == (int)hal::gs::View::Map && !s_inTarget && !noDefer) {
                Deferred d{&c, curBias, curBlend, {}, s_playXScale, {}, {}};
                memcpy(d.mvp, s_playMvp, sizeof d.mvp);
                memcpy(d.fog, s_fog, sizeof d.fog);
                memcpy(d.fogColor, s_fogColor, sizeof d.fogColor);
                deferred.push_back(d);
                break;
            }
            const bool cutout = !s_overlayOn && s_cutout.count(c.tex);
            if (s_playKind == (int)hal::gs::View::Map && !s_inTarget) {
                const int cat = cutout ? 1 : 0;
                s_stats.mapCatDraws[cat]++;
                s_stats.mapCatVerts[cat] += cutout ? 2L * c.count : c.count;
            }
            maybe_mipmap(c.tex);
            GLuint freshBuf = 0;
            int drawCount = c.count;
            FsLocs* Lp = nullptr;
            bool vertOpaque = false;
            MeshCacheEntry* entry = nullptr;
            const Vertex3* dynVerts = nullptr;
            if (c.meshKind == 2) {
                // GPU-skinned: persistent local verts, pose in the UBO.
                entry = ensure_skin(c.cacheKey, c.tex,
                                    (const hal::gs::SkinVtx*)c.src, c.count, false);
                if (!entry)
                    break;
                if (entry->count < drawCount) drawCount = entry->count;
                s_stats.skinHits++;
                s_stats.skinDraws++;
                vertOpaque = entry->vertOpaque;
            } else if (c.meshKind == 1) {
                entry = ensure_static(c.cacheKey, c.tex,
                                      (const hal::gs::Vtx3*)c.src, c.count, false);
                if (!entry)
                    break;
                if (entry->count < drawCount) drawCount = entry->count;
                s_stats.staticHits++;
                s_stats.staticSavedKB += (double)entry->bytes / 1024.0;
                vertOpaque = entry->vertOpaque;
            } else {
                dynVerts = verts3(f, c, before, t);
                vertOpaque = c.count > 0;
                for (int i = 0; i < c.count && vertOpaque; i++)
                    vertOpaque = hal::gs::alpha::vertex_alpha_full_f(dynVerts[i].a);
            }
            // Beta 2 proven-opaque lever (hal/alpha_opaque.h for the
            // proof): texture alpha all 255 (scanned at upload) and
            // vertex alpha all >= 1 (scanned at cache upload, or just
            // above for a dynamic draw, lerped verts included) make the
            // alpha discard unreachable and Normal blending the
            // identity, so the draw goes out blend-off through the
            // no-discard program -- early-z/HSR territory on Adreno.
            // The fog-far discard must also be unreachable: fog off, or
            // (map/model world box) the whole box nearer than fog far.
            const bool category = !cutout && !s_inTarget &&
                                  curBlend == (int)hal::gs::Blend::Normal &&
                                  s_viewKind == 0;
            bool fogOk = s_viewFog[3] <= 0.5f;
            if (!fogOk && s_playEyeSet &&
                (s_playKind == (int)hal::gs::View::Map ||
                 s_playKind == (int)hal::gs::View::Model)) {
                float lo[3], hi[3];
                mesh_box(c, before, lo, hi);
                fogOk = hal::gs::alpha::box_before_fog_far(s_playEye, lo, hi, s_viewFog[2]);
                if (fogOk && before != nullptr && t < 1.0f) {
                    // A picture in between: the view matrix is lerped, so
                    // its eye lies between the two frames' eyes.  Distance
                    // to the box is convex in the eye, so checking the
                    // other endpoint too bounds the whole segment.
                    if (!before->world.set) {
                        fogOk = false;
                    } else {
                        const float* v = before->world.view;
                        float eyeBefore[3];
                        for (int k = 0; k < 3; k++)
                            eyeBefore[k] = -(v[12] * v[k * 4] + v[13] * v[k * 4 + 1] +
                                             v[14] * v[k * 4 + 2]);
                        fogOk = hal::gs::alpha::box_before_fog_far(eyeBefore, lo, hi,
                                                                   s_viewFog[2]);
                    }
                }
            }
            hal::gs::alpha::FastGate gate;
            gate.enabled = blend_off_enabled() &&
                           (c.meshKind == 2 ? s_programSkinFast : s_program3dFast) != 0;
            gate.texOpaque = s_texOpaque.count(c.tex) != 0;
            gate.vertOpaque = vertOpaque;
            gate.cutout = cutout;
            gate.overlay = s_overlayOn;
            gate.blendNormal = curBlend == (int)hal::gs::Blend::Normal;
            gate.inTarget = s_inTarget;
            gate.classicKind = s_viewKind == 0;
            gate.fogOk = fogOk;
            const bool fast = hal::gs::alpha::fast_opaque_eligible(gate);
            if (category) {
                s_stats.opaqueCatDraws++;
                s_stats.opaqueCatVerts += drawCount;
                if (fast) {
                    s_stats.blendOffDraws++;
                    s_stats.blendOffVerts += drawCount;
                    if (s_overlayOn)
                        s_stats.boOvl++;
                } else if (gate.texOpaque && gate.vertOpaque && !fogOk) {
                    s_stats.fogBlockDraws++;
                }
            }
            // Beta 4: cut-out first pass blend-off (discard program
            // kept; proof in hal/alpha_opaque.h).  The fringe pass
            // below re-enables blending via overlay(true).
            hal::gs::alpha::CutoutGate cg;
            cg.enabled = blend_off_enabled();
            cg.vertOpaque = vertOpaque;
            cg.blendNormal = curBlend == (int)hal::gs::Blend::Normal;
            cg.inTarget = s_inTarget;
            cg.classicKind = s_viewKind == 0;
            const bool cutBo = cutout && hal::gs::alpha::cutout_pass1_blend_off(cg);
            if (cutBo)
                s_stats.boCut++;
            if (fast || cutBo)
                blend_off();
            else if (!s_inTarget)
                blend_restore();
            if (c.meshKind == 2) {
                Lp = fast ? &ensure_prog3d(s_programSkinFast, s_locsSkinFast)
                          : &ensure_prog3d(s_programSkin, s_locsSkin);
                upload_skin_pose(f, c, before, t, *Lp, fast);
                glUniform1i(Lp->skinTextured, c.tex != s_white ? 1 : 0);
                bind_vao(entry->vao);
            } else if (c.meshKind == 1) {
                Lp = fast ? &ensure_prog3d(s_program3dFast, s_locs3dFast)
                          : &ensure_prog3d(s_program3d, s_locs3d);
                bind_vao(entry->vao);
            } else {
                Lp = fast ? &ensure_prog3d(s_program3dFast, s_locs3dFast)
                          : &ensure_prog3d(s_program3d, s_locs3d);
                freshBuf = fresh_vbo3(dynVerts, c.count);
            }
            bind_tex(c.tex);
            set_wrap(c.tex, GL_REPEAT);     // model textures tile
            set_cutout(*Lp, cutout ? 1 : 0);
            glDrawArrays(gl_prim(c.prim), 0, drawCount);
            stats_draw(s_playKind, c.count);
            if (cutout) {
                // The fringe: blended over what is there now, hiding nothing —
                // whatever lies behind and comes later simply draws over it.
                set_cutout(*Lp, 2);
                overlay(true);
                ensure_prog3d(c.meshKind == 2 ? s_programSkin : s_program3d, *Lp);
                glDrawArrays(gl_prim(c.prim), 0, drawCount);
                stats_draw(s_playKind, c.count);
                overlay(false);
                set_cutout(*Lp, 0);
            }
            if (freshBuf)
                drop_fresh(freshBuf);
            break;
        }
        case Op::End3D:
            state_2d();
            break;
        case Op::Bias:
            curBias = c.i;
            bias(c.i);
            break;
        case Op::Overlay:
            overlay(c.i != 0);
            break;
        case Op::Grab:
            bind_tex(s_grabTex);
            if (s_grabW != s_physW || s_grabH != s_physH) {
                s_grabW = s_physW;
                s_grabH = s_physH;
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB8, s_grabW, s_grabH, 0, GL_RGB, GL_UNSIGNED_BYTE, nullptr);
            }
            glCopyTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 0, 0, s_physW, s_physH);
            break;
        case Op::TargetBegin:
            if (s_targetSize != c.i) {
                s_targetSize = c.i;
                set_filter(s_targetTex);
                glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, c.i, c.i, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
                glBindFramebuffer(GL_FRAMEBUFFER, s_targetFbo);
                glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_targetTex, 0);
                glBindRenderbuffer(GL_RENDERBUFFER, s_targetDepth);
                glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, c.i, c.i);
                glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, s_targetDepth);
            }
            glBindFramebuffer(GL_FRAMEBUFFER, s_targetFbo);
            glViewport(0, 0, c.i, c.i);
            set_depth_mask(true);
            glClearColor(0.f, 0.f, 0.f, 0.f);
            glClear(GL_COLOR_BUFFER_BIT | GL_DEPTH_BUFFER_BIT);
            glDisable(GL_BLEND);
            s_stateBlendOn = false;
            s_stateBlendMode = -1;
            s_fogBeforeTarget = s_fog[3];
            s_fog[3] = 0.0f;
            s_inTarget = true;
            break;
        case Op::Post:
            if (s_litFrame && !s_inTarget) {
                dust_pass(f, before, t);
                rain_pass(f, before, t);
                post_pass(f);
                state_reset();
                state_2d();
            }
            break;
        case Op::TargetEnd:
            s_fog[3] = s_fogBeforeTarget;
            glEnable(GL_BLEND);
            s_stateBlendOn = true;
            s_stateBlendMode = -1;
            glBindFramebuffer(GL_FRAMEBUFFER, s_fbo);
            glViewport(0, 0, s_physW, s_physH);
            s_inTarget = false;
            break;
        }
    }
    flush();
    s_recentDraws = s_playDraws;
    state_2d();
}

// ── Pairing a frame's draws with those of the frame before ─────────────────
// (A mesh is paired only with one of the same thing: two townspeople of one
// model have meshes alike in every other way, and when they swapped places
// in the order of drawing, the picture in between showed a ghost of one
// halfway to the other.)
static u64 key_of(const Cmd& c) {
    return ((u64)c.op << 56) ^ ((u64)c.prim << 48) ^ ((u64)(u32)c.count << 20) ^ (u64)c.tex * 0x9E3779B97F4A7C15ull ^
           (u64)c.who * 0xC2B2AE3D27D4EB4Full ^ (u64)c.cacheKey * 0x165667919E3779F9ull ^
           ((u64)c.meshKind << 8);
}
static bool has_verts(Op op) { return op == Op::Draw2D || op == Op::DrawDepth || op == Op::Mesh; }
static void index_frame(Frame& f) {
    f.index.clear();
    for (size_t i = 0; i < f.cmds.size(); i++)
        if (has_verts(f.cmds[i].op))
            f.index[key_of(f.cmds[i])].push_back((u32)i);
}
// Where a vertex comes out on the screen (−1 … 1), row-vector convention.
static bool project(const float* m, const Vertex3& v, float* out) {
    const float w = v.x * m[3] + v.y * m[7] + v.z * m[11] + m[15];
    if (w < 0.05f)
        return false;
    out[0] = (v.x * m[0] + v.y * m[4] + v.z * m[8] + m[12]) / w;
    out[1] = (v.x * m[1] + v.y * m[5] + v.z * m[9] + m[13]) / w;
    return true;
}
// Where the eye of a world → view matrix is (translation in the last row or
// the last column, whichever it has), and the angle between two of them.
static void eye_of(const float* m, float* eye) {
    const bool rows = fabsf(m[3]) + fabsf(m[7]) + fabsf(m[11]) < 1e-6f;
    const float t[3] = {rows ? m[12] : m[3], rows ? m[13] : m[7], rows ? m[14] : m[11]};
    for (int j = 0; j < 3; j++)
        eye[j] = rows ? -(t[0] * m[j * 4] + t[1] * m[j * 4 + 1] + t[2] * m[j * 4 + 2])
                      : -(t[0] * m[j] + t[1] * m[4 + j] + t[2] * m[8 + j]);
}
// Did the camera cut between two world frames?  An ease or a swing of the
// right stick moves the eye a few tenths and turns the view a few degrees in
// a thirtieth of a second; a cut moves it metres or turns it round.
static bool camera_cut(const WorldView& a, const WorldView& b) {
    float ea[3], eb[3];
    eye_of(a.view, ea);
    eye_of(b.view, eb);
    const float dx = ea[0] - eb[0], dy = ea[1] - eb[1], dz = ea[2] - eb[2];
    float tr = 0.0f;                    // trace(Ra Rbᵀ) = 1 + 2 cos(angle)
    for (int i = 0; i < 3; i++)
        for (int j = 0; j < 3; j++)
            tr += a.view[i * 4 + j] * b.view[i * 4 + j];
    const bool cut = dx * dx + dy * dy + dz * dz > 1.5f * 1.5f || (tr - 1.0f) / 2.0f < 0.866f;     // cos 30°
    static const bool trace = getenv("WOTS2_TRACE_PAIR") != nullptr;
    if (trace)
        printf("[pair] camera: eye moved %.2f, turned %.1f degrees%s\n", sqrtf(dx * dx + dy * dy + dz * dz),
               acosf(fminf(1.0f, fmaxf(-1.0f, (tr - 1.0f) / 2.0f))) * 57.29578f, cut ? " -> CUT" : "");
    return cut;
}

static void pair_frames(Frame& f, const Frame& p) {
    const float kJump2D = 100.0f;       // game pixels in a thirtieth of a second: further is a jump, not a move
    const float kJump3D = 0.35f;        // of half the screen
    std::unordered_map<u64, u32> seen;
    for (Cmd& c : f.cmds) {
        c.match = -1;
        c.lerp = c.lerpUv = false;
        if (!has_verts(c.op))
            continue;
        const u64 key = key_of(c);
        const auto it = p.index.find(key);
        const u32 nth = seen[key]++;
        if (it == p.index.end() || nth >= it->second.size())
            continue;
        c.match = (int)it->second[nth];
        const Cmd& o = p.cmds[(size_t)c.match];
        if (c.meshKind != 0) {
            // Static: same verts, nothing to lerp.  Skinned: the pose lerps
            // (decided per view below); local verts are identical by key.
            continue;
        }
        if (c.op == Op::Draw2D) {
            if ((c.flags & kHasZ) != (o.flags & kHasZ))
                continue;
            const Vertex* a = p.v2.data() + o.first;
            const Vertex* b = f.v2.data() + c.first;
            bool ok = true;
            for (int i = 0; i < c.count && ok; i++)
                ok = a[i].u == b[i].u && a[i].v == b[i].v && fabsf(a[i].x - b[i].x) <= kJump2D &&
                     fabsf(a[i].y - b[i].y) <= kJump2D;
            c.lerp = ok;
        } else if (c.op == Op::DrawDepth) {
            const Vertex3* a = p.v3.data() + o.first;
            const Vertex3* b = f.v3.data() + c.first;
            bool ok = true;
            for (int i = 0; i < c.count && ok; i++)
                ok = a[i].u == b[i].u && a[i].v == b[i].v && fabsf(a[i].x - b[i].x) <= kJump2D &&
                     fabsf(a[i].y - b[i].y) <= kJump2D;
            c.lerp = ok;
        }
    }
    // 3D: a view (Begin3D … End3D) with the meshes drawn under it is one
    // thing.  It moves smoothly if its meshes come out near where the frame
    // before had them; a cut of the camera or another character in its place
    // does not, and is drawn where it now is.
    // In the world that is asked of the camera and of the world (the user
    // found turning the camera jumpy: the map's meshes near the eye sweep
    // across the screen as it swings round the player, and a quarter of them
    // "jumping" had the whole map drawn without in-betweens, by fits and
    // starts, while the characters and the sky moved smoothly): a camera cut
    // stops every view; else the sky and the map always move, and a
    // character or a thing only if its meshes moved less than a unit.
    const bool world = f.world.set && p.world.set;
    const bool cut = world && camera_cut(f.world, p.world);
    const float kJumpWorld = 1.0f;
    for (size_t b = 0; b < f.cmds.size(); b++) {
        if (f.cmds[b].op != Op::Begin3D)
            continue;
        int owner = -1;
        size_t end = b + 1;
        for (; end < f.cmds.size() && f.cmds[end].op != Op::End3D && f.cmds[end].op != Op::Begin3D; end++)
            if (owner < 0 && f.cmds[end].op == Op::Mesh && f.cmds[end].match >= 0)
                owner = p.cmds[(size_t)f.cmds[end].match].owner;
        if (owner < 0)
            continue;
        const float* ma = p.cmds[(size_t)owner].f;
        const float* mb = f.cmds[b].f;
        int tested = 0, failed = 0;
        for (size_t j = b + 1; j < end; j++) {
            Cmd& c = f.cmds[j];
            if (c.op != Op::Mesh || c.match < 0 || p.cmds[(size_t)c.match].owner != owner || c.count == 0)
                continue;
            const Vertex3* a = p.v3.data() + p.cmds[(size_t)c.match].first;
            const Vertex3* v = f.v3.data() + c.first;
            bool ok = true, uv = true;
            const int picks[3] = {0, c.count / 2, c.count - 1};
            const int kind = f.cmds[b].i;
            if (c.meshKind != 0) {
                // Cached kinds: no pool verts to test.  A skinned mesh lerps
                // its pose if its box centre moved less than a unit (the
                // same jump test, on the box); a static mesh never lerps.
                if (c.meshKind == 2) {
                    ok = !cut;
                    if (ok && world && kind != (int)hal::gs::View::Sky && kind != (int)hal::gs::View::Map)
                        for (int k = 0; k < 3 && ok; k++) {
                            const float ca = (p.cmds[(size_t)c.match].f[k] + p.cmds[(size_t)c.match].f[3 + k]) * 0.5f;
                            const float cb = (c.f[k] + c.f[3 + k]) * 0.5f;
                            ok = fabsf(ca - cb) <= kJumpWorld;
                        }
                } else {
                    ok = false;
                }
                uv = true;
            } else if (world) {
                ok = !cut;
                if (ok && kind != (int)hal::gs::View::Sky && kind != (int)hal::gs::View::Map)
                    for (int k = 0; k < 3 && ok; k++) {
                        const Vertex3& pa = a[picks[k]];
                        const Vertex3& pb = v[picks[k]];
                        ok = fabsf(pa.x - pb.x) <= kJumpWorld && fabsf(pa.y - pb.y) <= kJumpWorld &&
                             fabsf(pa.z - pb.z) <= kJumpWorld;
                    }
            } else {
                for (int k = 0; k < 3 && ok; k++) {
                    float sa[2], sb[2];
                    if (project(ma, a[picks[k]], sa) && project(mb, v[picks[k]], sb))
                        ok = fabsf(sa[0] - sb[0]) <= kJump3D && fabsf(sa[1] - sb[1]) <= kJump3D;
                }
            }
            for (int i = 0; c.meshKind == 0 && i < c.count && uv; i++)
                uv = fabsf(a[i].u - v[i].u) <= 0.5f && fabsf(a[i].v - v[i].v) <= 0.5f;
            tested++;
            failed += !ok;
            c.lerp = ok;
            c.lerpUv = uv;
        }
        static const bool tracePair = getenv("WOTS2_TRACE_PAIR") != nullptr;
        if (tracePair)
            printf("[pair] view kind %d: %d meshes, %d moved too far%s\n", f.cmds[b].i, tested, failed,
                   tested == 0 || failed * 4 > tested ? " -> CUT" : "");
        if (tested == 0 || failed * 4 > tested) {
            for (size_t j = b + 1; j < end; j++)
                f.cmds[j].lerp = false;
        } else {
            f.cmds[b].match = owner;
        }
    }
    // (A mesh left with a pair under another view, or under none, stays put.)
    for (size_t b = 0, view = (size_t)-1; b < f.cmds.size(); b++) {
        Cmd& c = f.cmds[b];
        if (c.op == Op::Begin3D)
            view = b;
        else if (c.op == Op::Mesh && c.lerp &&
                 (view == (size_t)-1 || f.cmds[view].match < 0 || p.cmds[(size_t)c.match].owner != f.cmds[view].match))
            c.lerp = false;
    }
}

namespace hal::gs {

static void apply_window() {
    if (s_window == nullptr)
        return;
#ifdef __ANDROID__
    // SDLActivity owns the surface (fullscreen landscape); only the swap
    // interval is ours to set.
    SDL_GL_SetSwapInterval(getenv("WOTS2_FAST") || !s_video.vsync ? 0 : 1);
    return;
#endif
    const bool full = (SDL_GetWindowFlags(s_window) & SDL_WINDOW_FULLSCREEN_DESKTOP) != 0;
    if (full != s_video.fullscreen)
        SDL_SetWindowFullscreen(s_window, s_video.fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0);
    if (!s_video.fullscreen && s_video.windowWidth > 0 && s_video.windowHeight > 0) {
        SDL_SetWindowSize(s_window, s_video.windowWidth, s_video.windowHeight);
        SDL_SetWindowPosition(s_window, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED);
    }
    // Debug: WOTS2_FAST=1 runs as fast as it can (scripted test runs).
    SDL_GL_SetSwapInterval(getenv("WOTS2_FAST") || !s_video.vsync ? 0 : 1);
}
void set_video(const Video& video) {
    s_video = video;
    apply_window();
}
void save_picture(const char* path) { s_picturePath = path; }
void set_frozen(bool frozen) { s_frozen = frozen; }
void set_rate(int fps, bool vsync) {
    s_video.fps = fps;
    s_video.vsync = vsync;
    if (s_window != nullptr)
        SDL_GL_SetSwapInterval(getenv("WOTS2_FAST") || !vsync ? 0 : 1);
}
Video video() { return s_video; }
void toggle_fullscreen() {
    s_video.fullscreen = !s_video.fullscreen;
    apply_window();
}
float wide_margin() { return s_xoff; }
void set_full_width() { s_recWide = true; }

void init(int width, int height, const char* title) {
    s_width  = width;
    s_height = height;

    SDL_Init(SDL_INIT_VIDEO);
#ifdef __ANDROID__
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 0);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_ES);
#else
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
#endif
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 24);

    // The PS2's 640×448 frame is shown at 4:3, so the window is 2× wide and
    // slightly more than 2× tall.
    s_window = SDL_CreateWindow(title,
        SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
        width * 2, width * 2 * 3 / 4,
#ifdef __ANDROID__
        SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN | SDL_WINDOW_FULLSCREEN_DESKTOP);
#else
        SDL_WINDOW_OPENGL | SDL_WINDOW_SHOWN | SDL_WINDOW_RESIZABLE);
#endif

    s_gl_ctx = SDL_GL_CreateContext(s_window);
    if (s_gl_ctx == nullptr || !wots2_gl_load()) {
        fprintf(stderr, "[gs] no OpenGL"
#ifdef __ANDROID__
                        " ES 3.0"
#else
                        " 3.3"
#endif
                        ": %s\n", SDL_GetError());
        SDL_ShowSimpleMessageBox(SDL_MESSAGEBOX_ERROR, "Way of the Samurai 2",
#ifdef __ANDROID__
                                 "This needs a graphics driver with OpenGL ES 3.0.", nullptr);
#else
                                 "This needs a graphics driver with OpenGL 3.3.", nullptr);
#endif
        exit(1);
    }
    apply_window();

    GLuint vs = compile(GL_VERTEX_SHADER, kVertexShader);
    GLuint fs = compile(GL_FRAGMENT_SHADER, kFragmentShader);
    s_program = glCreateProgram();
    glAttachShader(s_program, vs);
    glAttachShader(s_program, fs);
    glLinkProgram(s_program);
    glDeleteShader(vs);
    glDeleteShader(fs);
    glUseProgram(s_program);
    s_uScreen   = glGetUniformLocation(s_program, "uScreen");
    s_uXoff     = glGetUniformLocation(s_program, "uXoff");
    s_uUvRect   = glGetUniformLocation(s_program, "uUvRect");
    s_uAlphaRef = glGetUniformLocation(s_program, "uAlphaRef");
    s_uDepth = glGetUniformLocation(s_program, "uDepth");
    glUniform1i(glGetUniformLocation(s_program, "uTex"), 0);
    glUniform2f(s_uScreen, (float)width, (float)height);

    {
        GLuint vsb = compile(GL_VERTEX_SHADER, kVertexShader2dBatch);
        GLuint fsb = compile(GL_FRAGMENT_SHADER, kFragmentShader2dBatch);
        s_program2dBatch = glCreateProgram();
        glAttachShader(s_program2dBatch, vsb);
        glAttachShader(s_program2dBatch, fsb);
        glLinkProgram(s_program2dBatch);
        glDeleteShader(vsb);
        glDeleteShader(fsb);
        GLint ok = 0;
        glGetProgramiv(s_program2dBatch, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[512];
            glGetProgramInfoLog(s_program2dBatch, sizeof log, nullptr, log);
            fprintf(stderr, "[GS] 2d batch program link error: %s\n", log);
        }
        glUseProgram(s_program2dBatch);
        s_uScreenB = glGetUniformLocation(s_program2dBatch, "uScreen");
        s_uXoffB = glGetUniformLocation(s_program2dBatch, "uXoff");
        s_uAlphaRefB = glGetUniformLocation(s_program2dBatch, "uAlphaRef");
        glUniform1i(glGetUniformLocation(s_program2dBatch, "uTex"), 0);
        glGenVertexArrays(1, &s_vao2dBatch);
        glBindVertexArray(s_vao2dBatch);
        for (int i = 0; i < 5; i++)
            glEnableVertexAttribArray((GLuint)i);
        glUseProgram(s_program);
    }
    {
        // Instanced 2D (0.6-claude): same fragment stage as the batch
        // program; base corner sequences for strip (0,1,2, 2,1,3 — the
        // expanded strip triangles, winding parity kept) and fan
        // (0,1,2, 0,2,3).
        GLuint vsi = compile(GL_VERTEX_SHADER, kVertexShader2dInst);
        GLuint fsi = compile(GL_FRAGMENT_SHADER, kFragmentShader2dBatch);
        s_program2dInst = glCreateProgram();
        glAttachShader(s_program2dInst, vsi);
        glAttachShader(s_program2dInst, fsi);
        glLinkProgram(s_program2dInst);
        glDeleteShader(vsi);
        glDeleteShader(fsi);
        GLint ok = 0;
        glGetProgramiv(s_program2dInst, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[512];
            glGetProgramInfoLog(s_program2dInst, sizeof log, nullptr, log);
            fprintf(stderr, "[GS] 2d instanced program link error: %s\n", log);
            s_program2dInst = 0;   // play side falls back to geometry batch
        } else {
            glUseProgram(s_program2dInst);
            s_uScreenI = glGetUniformLocation(s_program2dInst, "uScreen");
            s_uXoffI = glGetUniformLocation(s_program2dInst, "uXoff");
            s_uAlphaRefI = glGetUniformLocation(s_program2dInst, "uAlphaRef");
            glUniform1i(glGetUniformLocation(s_program2dInst, "uTex"), 0);
            glGenVertexArrays(1, &s_vao2dInst);
            glBindVertexArray(s_vao2dInst);
            for (int i = 0; i < 11; i++)
                glEnableVertexAttribArray((GLuint)i);
            static const float kStripSeq[6] = {0, 1, 2, 2, 1, 3};
            static const float kFanSeq[6] = {0, 1, 2, 0, 2, 3};
            glGenBuffers(1, &s_vbo2dInstStrip);
            glBindBuffer(GL_ARRAY_BUFFER, s_vbo2dInstStrip);
            glBufferData(GL_ARRAY_BUFFER, sizeof kStripSeq, kStripSeq, GL_STATIC_DRAW);
            glGenBuffers(1, &s_vbo2dInstFan);
            glBindBuffer(GL_ARRAY_BUFFER, s_vbo2dInstFan);
            glBufferData(GL_ARRAY_BUFFER, sizeof kFanSeq, kFanSeq, GL_STATIC_DRAW);
            glUseProgram(s_program);
        }
    }

    {
        GLuint vsp = compile(GL_VERTEX_SHADER, kVertexShaderPresent);
        GLuint fsp = compile(GL_FRAGMENT_SHADER, kFragmentShaderPresent);
        s_programPresent = glCreateProgram();
        glAttachShader(s_programPresent, vsp);
        glAttachShader(s_programPresent, fsp);
        glLinkProgram(s_programPresent);
        glDeleteShader(vsp);
        glDeleteShader(fsp);
        GLint ok = 0;
        glGetProgramiv(s_programPresent, GL_LINK_STATUS, &ok);
        if (!ok) {
            char log[512];
            glGetProgramInfoLog(s_programPresent, sizeof log, nullptr, log);
            fprintf(stderr, "[GS] present program link error: %s\n", log);
            s_programPresent = 0;   // present() falls back to the blit
        } else {
            glUseProgram(s_programPresent);
            glUniform1i(glGetUniformLocation(s_programPresent, "uTex"), 0);
            glGenVertexArrays(1, &s_vaoPresent);
            glUseProgram(s_program);
        }
    }

    glGenVertexArrays(1, &s_vao);
    glBindVertexArray(s_vao);
    glGenBuffers(1, &s_vbo);
    glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)(2 * sizeof(float)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)(4 * sizeof(float)));

    const u8 white[4] = {255, 255, 255, 255};
    s_white = create_texture(white, 1, 1);

    // By default the frame is the PS2's and the finished frame is scaled to
    // the window, as a TV would (size_frame gives it its storage).
    s_fboTex = create_texture(nullptr, width, height);
    glGenFramebuffers(1, &s_fbo);
    glBindFramebuffer(GL_FRAMEBUFFER, s_fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_fboTex, 0);
    // (The depth buffer is a texture: the modern lighting reads it.)
    glGenTextures(1, &s_depth);
    glBindTexture(GL_TEXTURE_2D, s_depth);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, width, height, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, nullptr);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_TEXTURE_2D, s_depth, 0);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE)
        fprintf(stderr, "[GS] framebuffer incomplete\n");
    s_allocW = width;
    s_allocH = height;

    GLuint vs3 = compile(GL_VERTEX_SHADER, kVertexShader3d);
    GLuint fs3 = compile(GL_FRAGMENT_SHADER, kFragmentShader3d);
    s_program3d = glCreateProgram();
    glAttachShader(s_program3d, vs3);
    glAttachShader(s_program3d, fs3);
    glLinkProgram(s_program3d);
    glDeleteShader(vs3);
    glDeleteShader(fs3);
    {
        const auto get_locs = [](GLuint prog, FsLocs& L, bool skin) {
            glUseProgram(prog);
            L.mvp = glGetUniformLocation(prog, "uMvp");
            L.xscale = glGetUniformLocation(prog, "uXScale");
            L.alphaRef = glGetUniformLocation(prog, "uAlphaRef");
            L.fog = glGetUniformLocation(prog, "uFog");
            L.fogColor = glGetUniformLocation(prog, "uFogColor");
            glUniform1i(glGetUniformLocation(prog, "uTex"), 0);
            glUniform1f(L.xscale, 1.0f);
            L.kind = glGetUniformLocation(prog, "uKind");
            L.cutout = glGetUniformLocation(prog, "uCutout");
            L.shadowMat = glGetUniformLocation(prog, "uShadowMat");
            L.shadowParams = glGetUniformLocation(prog, "uShadowParams");
            L.sunDir = glGetUniformLocation(prog, "uSunDir");
            L.bump = glGetUniformLocation(prog, "uBump");
            L.unbake = glGetUniformLocation(prog, "uUnbake");
            L.lShadow = glGetUniformLocation(prog, "uLShadow");
            L.lShadowMat = glGetUniformLocation(prog, "uLShadowMat");
            L.lShadowN = glGetUniformLocation(prog, "uLShadowN");
            L.rain = glGetUniformLocation(prog, "uRain");
            L.rainMat = glGetUniformLocation(prog, "uRainMat");
            L.rainMask = glGetUniformLocation(prog, "uRainMask");
            glUniform1i(L.rainMask, 3);        // (its own unit)
            glUniform1i(L.lShadow, 2);         // (its own unit, always: a 2D-array shadow sampler)
            glUniform1i(L.lShadowN, 0);
            L.ambient = glGetUniformLocation(prog, "uAmbient");
            L.sunCol = glGetUniformLocation(prog, "uSunCol");
            L.eye = glGetUniformLocation(prog, "uEye");
            L.lights = glGetUniformLocation(prog, "uLights");
            L.lightPos = glGetUniformLocation(prog, "uLightPos");
            L.lightCol = glGetUniformLocation(prog, "uLightCol");
            glUniform1i(glGetUniformLocation(prog, "uShadow"), 1);
            glUniform1i(L.kind, 0);
            glUniform1i(L.lights, 0);
            if (skin) {
                L.boneCount = glGetUniformLocation(prog, "uBoneCount");
                L.skinTextured = glGetUniformLocation(prog, "uSkinTextured");
                L.skinAmbient = glGetUniformLocation(prog, "uSkinAmbient");
                L.skinTint = glGetUniformLocation(prog, "uSkinTint");
                L.skinDir = glGetUniformLocation(prog, "uSkinDir");
                L.skinColour = glGetUniformLocation(prog, "uSkinColour");
                const GLuint block = glGetUniformBlockIndex(prog, "Bones");
                if (block != GL_INVALID_INDEX)
                    glUniformBlockBinding(prog, block, 0);
            }
        };
        get_locs(s_program3d, s_locs3d, false);
        // The skinned program: skinning vertex shader, same fragment shader.
        GLuint vskin = compile(GL_VERTEX_SHADER, kVertexShaderSkin);
        GLuint fskin = compile(GL_FRAGMENT_SHADER, kFragmentShader3d);
        s_programSkin = glCreateProgram();
        glAttachShader(s_programSkin, vskin);
        glAttachShader(s_programSkin, fskin);
        glLinkProgram(s_programSkin);
        glDeleteShader(vskin);
        glDeleteShader(fskin);
        {
            GLint ok = 0;
            glGetProgramiv(s_programSkin, GL_LINK_STATUS, &ok);
            if (!ok) {
                char log[512];
                glGetProgramInfoLog(s_programSkin, sizeof log, nullptr, log);
                fprintf(stderr, "[GS] skin program link error: %s\n", log);
            }
        }
        get_locs(s_programSkin, s_locsSkin, true);
        // The proven-opaque variants (Beta 2): same vertex shaders, the
        // no-discard classic fragment shader.  A link failure leaves the
        // program 0 and the lever off for that path -- the old program
        // draws everything, exactly as before.
        const auto make_variant = [&get_locs](const char* vsSrc, const char* fsSrc,
                                              bool skin, FsLocs& L, const char* what) {
            GLuint vs = compile(GL_VERTEX_SHADER, vsSrc);
            GLuint fs = compile(GL_FRAGMENT_SHADER, fsSrc);
            GLuint prog = glCreateProgram();
            glAttachShader(prog, vs);
            glAttachShader(prog, fs);
            glLinkProgram(prog);
            glDeleteShader(vs);
            glDeleteShader(fs);
            GLint ok = 0;
            glGetProgramiv(prog, GL_LINK_STATUS, &ok);
            if (!ok) {
                char log[512];
                glGetProgramInfoLog(prog, sizeof log, nullptr, log);
                fprintf(stderr, "[GS] %s program link error: %s\n", what, log);
                glDeleteProgram(prog);
                return (GLuint)0;
            }
            get_locs(prog, L, skin);
            return prog;
        };
        s_program3dFast = make_variant(kVertexShader3d, kFragmentShader3dFast,
                                       false, s_locs3dFast, "fast 3d");
        s_programSkinFast = make_variant(kVertexShaderSkin, kFragmentShader3dFast,
                                         true, s_locsSkinFast, "fast skin");
        // Beta 5 DrawDepth program; a link failure leaves it 0 and
        // play() falls back to s_program3d for effects.
        s_programFx = make_variant(kVertexShader3d, kFragmentShaderFx,
                                   false, s_locsFx, "fx");
        glGenBuffers(1, &s_boneUbo);
        glBindBuffer(GL_UNIFORM_BUFFER, s_boneUbo);
        glBufferData(GL_UNIFORM_BUFFER, 56 * 16 * sizeof(float), nullptr, GL_STREAM_DRAW);
        glBindBufferBase(GL_UNIFORM_BUFFER, 0, s_boneUbo);
    }
    // (Unit 1 always holds a depth texture that compares, as the shadow
    // sampler wants, even when nothing is in shadow.)
    {
        const u32 one = 0xFFFFFFFFu;
        glGenTextures(1, &s_noShadowTex);
        glBindTexture(GL_TEXTURE_2D, s_noShadowTex);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_DEPTH_COMPONENT24, 1, 1, 0, GL_DEPTH_COMPONENT, GL_UNSIGNED_INT, &one);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_MODE, GL_COMPARE_REF_TO_TEXTURE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_COMPARE_FUNC, GL_LEQUAL);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, s_noShadowTex);
        glActiveTexture(GL_TEXTURE0);
    }
    glGenVertexArrays(1, &s_vao3d);
    glBindVertexArray(s_vao3d);
    glGenBuffers(1, &s_vbo3d);
    glBindBuffer(GL_ARRAY_BUFFER, s_vbo3d);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex3), (void*)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(Vertex3), (void*)(3 * sizeof(float)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex3), (void*)(5 * sizeof(float)));
    glBindVertexArray(s_vao);
    glBindBuffer(GL_ARRAY_BUFFER, s_vbo);
    glUseProgram(s_program);

    glEnable(GL_BLEND);
    apply_blend(0);
    glClearColor(0.f, 0.f, 0.f, 1.f);

    printf("[GS] init %dx%d\n", width, height);
    printf("[GS] GL_VERSION=%s GL_RENDERER=%s\n",
           (const char*)glGetString(GL_VERSION), (const char*)glGetString(GL_RENDERER));
#ifdef __ANDROID__
    {
        GLint n = 0;
        glGetIntegerv(GL_NUM_EXTENSIONS, &n);
        std::string exts;
        for (GLint i = 0; i < n; i++) {
            const char* e = (const char*)glGetStringi(GL_EXTENSIONS, (GLuint)i);
            if (e && (strstr(e, "color_buffer") || strstr(e, "s3tc") || strstr(e, "S3TC") ||
                      strstr(e, "texture_compression") || strstr(e, "anisotropic"))) {
                exts += e;
                exts += ' ';
            }
        }
        printf("[GS] relevant extensions: %s\n", exts.empty() ? "(none)" : exts.c_str());
    }
#endif
}

void shutdown() {
    perf_summary_all();
    SDL_GL_DeleteContext(s_gl_ctx);
    SDL_DestroyWindow(s_window);
    SDL_Quit();
}

// A new list, opening with the state the last one left.
static int s_recNumber = 0;
void begin_frame() {
    s_cur.clear();
    s_cur.number = ++s_recNumber;
    memcpy(push(Op::FrameBegin).f, s_recClear, sizeof(s_recClear));
    push(Op::Blend).i = s_recBlend;
    push(Op::AlphaRef).i = s_recAlphaRef;
    Cmd& fog = push(Op::Fog);
    memcpy(fog.f, s_recFog, sizeof(s_recFog));
    memcpy(fog.f + 4, s_recFogColor, sizeof(s_recFogColor));
    s_recOwner = -1;
}

// A PNG without compression (stored deflate blocks): no image library needed.
static u32 crc32_of(const u8* p, size_t n, u32 crc = 0) {
    static u32 table[256];
    if (table[1] == 0)
        for (u32 i = 0; i < 256; i++) {
            u32 c = i;
            for (int k = 0; k < 8; k++) c = c & 1 ? 0xEDB88320u ^ (c >> 1) : c >> 1;
            table[i] = c;
        }
    crc = ~crc;
    for (size_t i = 0; i < n; i++) crc = table[(crc ^ p[i]) & 0xFF] ^ (crc >> 8);
    return ~crc;
}
static bool write_png(const char* path, const u8* rgb, int w, int h) {
    std::vector<u8> raw;
    raw.reserve((size_t)(w * 3 + 1) * h);
    for (int y = 0; y < h; y++) {
        raw.push_back(0);
        raw.insert(raw.end(), rgb + (size_t)y * w * 3, rgb + (size_t)(y + 1) * w * 3);
    }
    std::vector<u8> z = {0x78, 0x01};
    u32 a = 1, b = 0;
    for (u8 v : raw) { a = (a + v) % 65521; b = (b + a) % 65521; }
    for (size_t at = 0; at < raw.size() || at == 0; ) {
        const size_t n = std::min<size_t>(65535, raw.size() - at);
        z.push_back(at + n >= raw.size() ? 1 : 0);
        z.push_back((u8)n); z.push_back((u8)(n >> 8));
        z.push_back((u8)~n); z.push_back((u8)(~n >> 8));
        z.insert(z.end(), raw.begin() + (long)at, raw.begin() + (long)(at + n));
        at += n;
        if (n == 0) break;
    }
    const u32 adler = b << 16 | a;
    for (int k = 3; k >= 0; k--) z.push_back((u8)(adler >> (k * 8)));
    FILE* f = fopen(path, "wb");
    if (f == nullptr)
        return false;
    const auto be = [](u8* o, u32 v) { o[0] = (u8)(v >> 24); o[1] = (u8)(v >> 16); o[2] = (u8)(v >> 8); o[3] = (u8)v; };
    const auto chunk = [&](const char* type, const u8* data, size_t n) {
        u8 head[8];
        be(head, (u32)n);
        memcpy(head + 4, type, 4);
        fwrite(head, 1, 8, f);
        if (n) fwrite(data, 1, n, f);
        u8 crc[4];
        be(crc, crc32_of(data, n, crc32_of(head + 4, 4)));
        fwrite(crc, 1, 4, f);
    };
    static const u8 sig[8] = {0x89, 'P', 'N', 'G', 0x0D, 0x0A, 0x1A, 0x0A};
    fwrite(sig, 1, 8, f);
    u8 ihdr[13];
    be(ihdr, (u32)w);
    be(ihdr + 4, (u32)h);
    ihdr[8] = 8; ihdr[9] = 2; ihdr[10] = ihdr[11] = ihdr[12] = 0;
    chunk("IHDR", ihdr, 13);
    chunk("IDAT", z.data(), z.size());
    chunk("IEND", nullptr, 0);
    return fclose(f) == 0;
}
// glReadPixels(GL_RGB) is not guaranteed in ES 3.0 (only RGBA is), so on
// Android read RGBA and drop the alpha.
static void read_rgb(int w, int h, u8* rgb) {
#ifdef __ANDROID__
    std::vector<u8> rgba((size_t)w * h * 4);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());
    for (size_t i = 0, n = (size_t)w * h; i < n; i++) {
        rgb[i * 3 + 0] = rgba[i * 4 + 0];
        rgb[i * 3 + 1] = rgba[i * 4 + 1];
        rgb[i * 3 + 2] = rgba[i * 4 + 2];
    }
#else
    glReadPixels(0, 0, w, h, GL_RGB, GL_UNSIGNED_BYTE, rgb);
#endif
}
static void write_shot(const char* name) {
    const int w = s_physW, h = s_physH;
    std::vector<u8> px((size_t)w * h * 3);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s_fbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    read_rgb(w, h, px.data());
    const char* dir = getenv("WOTS2_SHOT_DIR");
    char path[512];
    snprintf(path, sizeof(path), "%s/%s.ppm", dir ? dir : ".", name);
    if (FILE* f = fopen(path, "wb")) {
        // The frame is drawn with y down, so its rows are already top-first.
        fprintf(f, "P6\n%d %d\n255\n", w, h);
        fwrite(px.data(), 1, px.size(), f);
        fclose(f);
        printf("[GS] wrote %s\n", path);
    }
}

// Debug aid: WOTS2_SHOTS="120,300" writes those frames to WOTS2_SHOT_DIR (default
// ".") as shot_NNNNN.ppm, and WOTS2_EXIT_FRAME=N quits after frame N.
// (WOTS2_SHOT_BETWEEN=1: also the pictures shown in between, shot_NNNNN_k.)
static std::set<int> s_shots;
static int s_exitFrame = -1;
static void parse_frame_hooks() {
    static bool parsed = false;
    if (parsed)
        return;
    parsed = true;
    if (const char* e = getenv("WOTS2_SHOTS"))
        for (const char* p = e; *p; ) {
            s_shots.insert(atoi(p));
            while (*p && *p != ',') p++;
            if (*p) p++;
        }
    if (const char* e = getenv("WOTS2_EXIT_FRAME"))
        s_exitFrame = atoi(e);
}
static void debug_frame_hooks() {
    static const bool traceCull = getenv("WOTS2_TRACE_CULL") != nullptr;
    if (traceCull && s_drawn + s_culled > 0) {
        printf("[cull] frame %d: %d meshes drawn, %d culled\n", s_frame, s_drawn, s_culled);
        fflush(stdout);
    }
    s_drawn = s_culled = 0;
    if (!s_picturePath.empty()) {       // photo mode: the frame without the overlay
        const int w = s_physW, h = s_physH;
        std::vector<u8> px((size_t)w * h * 3);
        glBindFramebuffer(GL_READ_FRAMEBUFFER, s_fbo);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        read_rgb(w, h, px.data());
        printf("[photo] %s %s\n", write_png(s_picturePath.c_str(), px.data(), w, h) ? "saved" : "could not write",
               s_picturePath.c_str());
        fflush(stdout);
        s_picturePath.clear();
    }
    parse_frame_hooks();
    if (s_shots.count(s_frame)) {
        char name[64];
        snprintf(name, sizeof(name), "shot_%05d", s_frame);
        write_shot(name);
    }
    if (s_exitFrame >= 0 && s_frame >= s_exitFrame) {
        printf("[GS] exit at frame %d\n", s_frame);
        exit(0);
    }
}

static void (*s_overlay)() = nullptr;
static int s_presentRect[4] = {0, 0, 640, 448};

// The finished frame to the window: stretched over it as a TV would, or —
// when a shape was asked for — at that shape with black round it.
static void present() {
    int w, h;
    SDL_GL_GetDrawableSize(s_window, &w, &h);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, s_fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, 0);
    int x0 = 0, y0 = 0, x1 = w, y1 = h;
    if (s_video.aspect != 0.0f) {
        const float aspect = s_lw / (float)s_width * 4.0f / 3.0f;
        int fw = w, fh = (int)lroundf((float)w / aspect);
        if (fh > h) {
            fh = h;
            fw = (int)lroundf((float)h * aspect);
        }
        x0 = (w - fw) / 2; y0 = (h - fh) / 2; x1 = x0 + fw; y1 = y0 + fh;
        if (fw != w || fh != h) {
            glClearColor(0.f, 0.f, 0.f, 1.f);
            glClear(GL_COLOR_BUFFER_BIT);
        }
    }
    static const bool noPresentQuad = getenv("WOTS2_NO_PRESENT_QUAD") != nullptr;
    if (s_presentQuadOn && !noPresentQuad && s_programPresent != 0) {
        // Beta 4 quad present (see s_programPresent).  State is set
        // explicitly and the caches invalidated: play() state_reset()s
        // before the next picture anyway, and the overlay callback
        // below binds what it needs.
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(x0, y0, x1 - x0, y1 - y0);
        glDisable(GL_BLEND);
        glDisable(GL_DEPTH_TEST);
        glDisable(GL_SCISSOR_TEST);
        glDisable(GL_POLYGON_OFFSET_FILL);
        glDepthMask(GL_FALSE);
        glUseProgram(s_programPresent);
        glBindVertexArray(s_vaoPresent);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, s_fboTex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glDrawArrays(GL_TRIANGLES, 0, 3);
        s_stats.presQuad++;
        state_reset();
        s_stateBlendOn = false;
        s_stateBlendMode = -1;
    } else {
        glBlitFramebuffer(0, s_physH, s_physW, 0, x0, y0, x1, y1, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        s_stats.presBlit++;
    }
    s_presentRect[0] = x0; s_presentRect[1] = y0; s_presentRect[2] = x1; s_presentRect[3] = y1;
    if (s_overlay != nullptr) {
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, w, h);
        s_overlay();
        glBindFramebuffer(GL_FRAMEBUFFER, s_fbo);
    }
    SDL_GL_SwapWindow(s_window);
}


// GPU time via timestamp queries (EXT_disjoint_timer_query on ES, core on
// desktop GL).  A disjoint event invalidates every interval in flight:
// check it once per frame before reading any result, range-check the
// interval, and report gpu=-1 when the driver has no timer — never a
// garbage number.
namespace {
typedef void (*PFN_glGenQueriesEXT)(GLsizei, GLuint*);
typedef void (*PFN_glDeleteQueriesEXT)(GLsizei, const GLuint*);
typedef void (*PFN_glQueryCounterEXT)(GLuint, GLenum);
typedef void (*PFN_glGetQueryObjectivEXT)(GLuint, GLenum, GLint*);
typedef void (*PFN_glGetQueryObjectui64vEXT)(GLuint, GLenum, unsigned long long*);
PFN_glGenQueriesEXT pGenQueries = nullptr;
PFN_glDeleteQueriesEXT pDeleteQueries = nullptr;
PFN_glQueryCounterEXT pQueryCounter = nullptr;
PFN_glGetQueryObjectivEXT pGetQueryObjectiv = nullptr;
PFN_glGetQueryObjectui64vEXT pGetQueryObjectui64v = nullptr;
bool s_gpuTimerTried = false, s_gpuTimerOk = false;
struct GpuSlot { GLuint q[3] = {0, 0, 0}; bool pending = false; };
GpuSlot s_gpuRing[8];
int s_gpuHead = 0;      // next slot to issue into
void gpu_timer_init() {
    if (s_gpuTimerTried)
        return;
    s_gpuTimerTried = true;
    const auto load = [](const char* ext, const char* core) {
        void* f = SDL_GL_GetProcAddress(ext);
        return f ? f : SDL_GL_GetProcAddress(core);
    };
    pGenQueries = (PFN_glGenQueriesEXT)load("glGenQueriesEXT", "glGenQueries");
    pDeleteQueries = (PFN_glDeleteQueriesEXT)load("glDeleteQueriesEXT", "glDeleteQueries");
    pQueryCounter = (PFN_glQueryCounterEXT)load("glQueryCounterEXT", "glQueryCounter");
    pGetQueryObjectiv = (PFN_glGetQueryObjectivEXT)load("glGetQueryObjectivEXT", "glGetQueryObjectiv");
    pGetQueryObjectui64v = (PFN_glGetQueryObjectui64vEXT)load("glGetQueryObjectui64vEXT", "glGetQueryObjectui64v");
    if (!pGenQueries || !pQueryCounter || !pGetQueryObjectiv || !pGetQueryObjectui64v) {
        printf("[stats] gpu timer unavailable (no disjoint timer query)\n");
        return;
    }
    for (GpuSlot& slot : s_gpuRing)
        pGenQueries(3, slot.q);
    s_gpuTimerOk = true;
}
void gpu_timer_begin() {
    gpu_timer_init();
    if (!s_gpuTimerOk)
        return;
    GpuSlot& slot = s_gpuRing[s_gpuHead];
    if (slot.pending)
        return;                 // ring full: skip this frame's sample
    pQueryCounter(slot.q[0], 0x8E28 /* GL_TIMESTAMP_EXT */);
}
void gpu_timer_mid() {
    if (!s_gpuTimerOk)
        return;
    GpuSlot& slot = s_gpuRing[s_gpuHead];
    if (slot.pending)
        return;
    pQueryCounter(slot.q[1], 0x8E28 /* GL_TIMESTAMP_EXT */);
}
void gpu_timer_end() {
    if (!s_gpuTimerOk)
        return;
    GpuSlot& slot = s_gpuRing[s_gpuHead];
    if (slot.pending)
        return;
    pQueryCounter(slot.q[2], 0x8E28 /* GL_TIMESTAMP_EXT */);
    slot.pending = true;
    s_gpuHead = (s_gpuHead + 1) % 8;
}
void gpu_timer_collect() {
    if (!s_gpuTimerOk)
        return;
    GLint disjoint = 0;
    glGetIntegerv(0x8FBB /* GL_GPU_DISJOINT_EXT */, &disjoint);
    for (GpuSlot& slot : s_gpuRing) {
        if (!slot.pending)
            continue;
        GLint avail = 0;
        pGetQueryObjectiv(slot.q[2], 0x8867 /* GL_QUERY_RESULT_AVAILABLE_EXT */, &avail);
        if (!avail)
            continue;
        slot.pending = false;
        if (disjoint)
            continue;           // interval invalidated by a disjoint event
        unsigned long long t0 = 0, t1 = 0, t2 = 0;
        pGetQueryObjectui64v(slot.q[0], 0x8866 /* GL_QUERY_RESULT_EXT */, &t0);
        pGetQueryObjectui64v(slot.q[1], 0x8866 /* GL_QUERY_RESULT_EXT */, &t1);
        pGetQueryObjectui64v(slot.q[2], 0x8866 /* GL_QUERY_RESULT_EXT */, &t2);
        const double ms = (double)(t2 - t0) / 1.0e6;   // unsigned: modular diff
        const double playMs = (double)(t1 - t0) / 1.0e6;
        if (ms >= 0.0 && ms <= 1000.0) {
            s_stats.gpuMs += ms;
            s_stats.gpuSamples++;
            if (s_stats.gpuMsHist.size() < 4096) s_stats.gpuMsHist.push_back(ms);
            if (playMs >= 0.0 && playMs <= ms) {
                s_stats.gpuPlayMs += playMs;
                s_stats.gpuBlitMs += ms - playMs;
                s_stats.gpuPhaseSamples++;
            }
            s_lastGpuMs = ms;
            s_gpuEmaMs = s_gpuEmaMs < 0 ? ms : s_gpuEmaMs * 0.92 + ms * 0.08;
            s_gpuEmaFastMs = s_gpuEmaFastMs < 0 ? ms : s_gpuEmaFastMs * 0.75 + ms * 0.25;
        }
    }
}
double s_logicStart = 0;
void stats_tick() {
    if (!stats_enabled())
        return;
    const double now = stats_now();
    if (s_stats.windowStart == 0) {
        s_stats.windowStart = now;
        return;
    }
    const double elapsed = now - s_stats.windowStart;
    if (elapsed < 5000.0 || s_stats.frames == 0)
        return;
    const double f = (double)s_stats.frames;
    int core = -1;
#ifdef __ANDROID__
    core = sched_getcpu();
#endif
    const auto pct = [](std::vector<double> v, double q) {
        if (v.empty()) return -1.0;
        std::sort(v.begin(), v.end());
        return v[std::min(v.size() - 1, (size_t)(q * (double)v.size()))];
    };
    const double ftP50 = pct(s_stats.frameMsHist, 0.50);
    const double ftP95 = pct(s_stats.frameMsHist, 0.95);
    const double ftMax = pct(s_stats.frameMsHist, 1.0);
    const double gpuP95 = pct(s_stats.gpuMsHist, 0.95);
    printf("[stats] fps=%.1f frames=%d draws=%.0f culled=%.0f verts=%.0f "
           "logic=%.1fms play=%.1fms swap=%.1fms gpu=%.1fms core=%d "
           "buf=%.0f/%.0fKB kinds map=%.0f model=%.0f sky=%.0f other=%.0f "
           "staticHit=%.0f staticSaved=%.0fKB skinHit=%.0f skinDraws=%.0f "
           "2d=%.0f->%.0f res=%dx%d tex=%.1fMB/%zu largest=%.0fKB "
           "mapcat op=%.0f/%.0fk cut=%.0f/%.0fk bl=%.0f/%.0fk mip=%d/%zu "
           "2dbrk t=%.0f p=%.0f z=%.0f o=%.0f inst=%.0f->%.0f "
           "mapmerge=%d->%d fx=%.0f->%.0f "
           "fxbrk t=%.0f b=%.0f a=%.0f o=%.0f l=%.0f fxSkip=%.0f "
           "blendOff=%.0f/%.0f blendOffV=%.0f/%.0fk fogBlock=%.0f "
           "ft p50=%.1f p95=%.1f max=%.1f miss=%ld gpuP95=%.1f "
           "gpuPlay=%.1f gpuBlit=%.1f sw tex=%.0f prog=%.0f "
           "realloc=%ld/%.1fms texNew=%ld/%.0fKB texMs=%.1f texDef=%ld "
           "arc=%ld/%.0fKB/%.1fms arcHit=%ld pres=%ldq/%ldb "
           "boOvl=%.0f boCut=%.0f boDef=%.0f mipGen=%ld mipDef=%ld "
           "ph logicMax=%.1f pump=%.1f/%.1f dead=%ld/%.1f/%.1f flash=%ld\n",
           s_stats.pictures * 1000.0 / elapsed, s_stats.frames,
           s_stats.draws / f, s_stats.culled / f, s_stats.verts / f,
           s_stats.logicMs / f, s_stats.playMs / f, s_stats.swapMs / f,
           s_stats.gpuSamples ? s_stats.gpuMs / s_stats.gpuSamples : -1.0, core,
           s_stats.bufUploads / f, s_stats.bufKB / f,
           s_stats.kindDraws[0] / f, s_stats.kindDraws[1] / f,
           s_stats.kindDraws[2] / f, s_stats.kindDraws[3] / f,
           s_stats.staticHits / f, s_stats.staticSavedKB / f,
           s_stats.skinHits / f, s_stats.skinDraws / f,
           s_stats.draws2d / f, s_stats.glDraws2d / f, s_physW, s_physH,
           (double)s_texResident / 1048576.0, s_texBytes.size(),
           (double)s_texLargest / 1024.0,
           s_stats.mapCatDraws[0] / f, s_stats.mapCatVerts[0] / f / 1024.0,
           s_stats.mapCatDraws[1] / f, s_stats.mapCatVerts[1] / f / 1024.0,
           s_stats.mapCatDraws[2] / f, s_stats.mapCatVerts[2] / f / 1024.0,
           (int)s_mipmapOn, s_mipTex.size(),
           s_stats.break2d[0] / f, s_stats.break2d[1] / f,
           s_stats.break2d[2] / f, s_stats.break2d[3] / f,
           s_stats.instQuads / f, s_stats.instDraws / f,
           s_mapMergeBefore, s_mapMergeAfter,
           s_stats.fxCmds / f, s_stats.fxDraws / f,
           s_stats.fxBreak[0] / f, s_stats.fxBreak[1] / f,
           s_stats.fxBreak[2] / f, s_stats.fxBreak[3] / f,
           s_stats.fxBreak[4] / f, s_stats.fxSkip / f,
           s_stats.blendOffDraws / f, s_stats.opaqueCatDraws / f,
           s_stats.blendOffVerts / f / 1024.0, s_stats.opaqueCatVerts / f / 1024.0,
           s_stats.fogBlockDraws / f,
           ftP50, ftP95, ftMax, s_stats.missedDeadline, gpuP95,
           s_stats.gpuPhaseSamples ? s_stats.gpuPlayMs / s_stats.gpuPhaseSamples : -1.0,
           s_stats.gpuPhaseSamples ? s_stats.gpuBlitMs / s_stats.gpuPhaseSamples : -1.0,
           s_stats.texSwitch / f, s_stats.progSwitch / f,
           s_stats.reallocs, s_stats.reallocMaxMs,
           s_stats.texNew, s_stats.texKB, s_stats.texMs, s_stats.texDeferred,
           s_stats.arcReads, s_stats.arcKB, s_stats.arcMs, s_stats.arcHits,
           s_stats.presQuad, s_stats.presBlit,
           s_stats.boOvl / f, s_stats.boCut / f, s_stats.boDef / f,
           s_stats.mipGen, s_stats.mipDef,
           s_stats.logicMaxMs, s_stats.pumpMs, s_stats.pumpMaxMs,
           s_stats.deadTex, s_stats.deadMs, s_stats.deadMaxMs, s_stats.flashGuard);
    fflush(stdout);
    // Beta 3 stall alert: one line per window whose worst frame interval
    // exceeded 200 ms, naming the map and the window's logic/play/gpu
    // averages plus the texture-expansion totals, so the next phone log
    // attributes the stall instead of leaving it a suspect.  (miss= is
    // the missed-deadline count, as in [stats].)
    if (ftMax > 200.0) {
        printf("[stall] map=%s ftMax=%.1f logic=%.1f play=%.1f gpu=%.1f "
               "tex=%ld/%.0fKB/%.1fms texDef=%ld miss=%ld frames=%d "
               "arc=%ld/%.0fKB/%.1fms arcHit=%ld logicMax=%.1f "
               "pump=%.1f/%.1f dead=%ld/%.1f/%.1f mipGen=%ld mipDef=%ld\n",
               s_mapName.empty() ? "-" : s_mapName.c_str(), ftMax,
               s_stats.logicMs / f, s_stats.playMs / f,
               s_stats.gpuSamples ? s_stats.gpuMs / s_stats.gpuSamples : -1.0,
               s_stats.texNew, s_stats.texKB, s_stats.texMs,
               s_stats.texDeferred, s_stats.missedDeadline, s_stats.frames,
               s_stats.arcReads, s_stats.arcKB, s_stats.arcMs, s_stats.arcHits,
               s_stats.logicMaxMs, s_stats.pumpMs, s_stats.pumpMaxMs,
               s_stats.deadTex, s_stats.deadMs, s_stats.deadMaxMs,
               s_stats.mipGen, s_stats.mipDef);
        fflush(stdout);
    }
    // File the window under the current map + slow-window alert.
    {
        const double fps = s_stats.pictures * 1000.0 / elapsed;
        const double draws = s_stats.draws / f;
        const double gpu = s_stats.gpuSamples ? s_stats.gpuMs / s_stats.gpuSamples : -1.0;
        const double mapDraws = s_stats.kindDraws[0] / f;
        if (draws >= 300.0 && !s_mapName.empty()) {
            PerfAgg& a = s_perfByMap[s_mapName];
            if (a.fps.size() < 4096) {
                a.fps.push_back(fps);
                if (gpu >= 0)
                    a.gpu.push_back(gpu);
            }
            if (mapDraws > a.mapDrawsMax)
                a.mapDrawsMax = mapDraws;
            if (fps < 28.0) {
                a.slow++;
                printf("[perf] slow window map=%s fps=%.1f gpu=%.1fms play=%.1fms "
                       "logic=%.1fms draws=%.0f mapDraws=%.0f mapcat op=%.0f cut=%.0f bl=%.0f "
                       "res=%dx%d fx=%.0f miss=%ld\n",
                       s_mapName.c_str(), fps, gpu, s_stats.playMs / f,
                       s_stats.logicMs / f, draws, mapDraws,
                       s_stats.mapCatDraws[0] / f, s_stats.mapCatDraws[1] / f,
                       s_stats.mapCatDraws[2] / f, s_physW, s_physH,
                       s_stats.fxCmds / f, s_stats.missedDeadline);
                fflush(stdout);
            }
        }
    }
    s_stats = Stats{};
    s_stats.windowStart = now;
}
}  // namespace

static int s_refresh = 60;
// How many pictures to show for one frame of the game.
static int pictures_per_frame() {
    if (s_video.fps == 0 || (getenv("WOTS2_FAST") && !getenv("WOTS2_SHOT_BETWEEN")))
        return 1;
    const int rate = s_fps > 0 ? s_fps : 30;
    int refresh = 60;
    SDL_DisplayMode mode;
    if (SDL_GetWindowDisplayMode(s_window, &mode) == 0 && mode.refresh_rate > 0)
        refresh = mode.refresh_rate;
    // (At the display's rate the pictures in between are timed by the clock,
    // see end_frame: this is then the most there can be.)
    int n = s_video.fps < 0 ? (refresh + rate - 1) / rate : (s_video.fps + rate / 2) / rate;
    // (Waiting for the display more often than it refreshes would slow the game down.)
    if (s_video.fps > 0 && s_video.vsync && n * rate > refresh + 1)
        n = refresh / rate;
    s_refresh = refresh;
    return n < 1 ? 1 : n > 16 ? 16 : n;
}

static int rate_of_game() { return s_fps > 0 ? s_fps : 30; }

void end_frame() {
    if (s_frameBeginHook)
        s_frameBeginHook();   // Beta 1: DRS/settings apply, before size_frame
    static double t0 = 0.0;             // when the frame before was shown (ms)
    static double lastEndStart = 0.0;
    {
        const double startNow = stats_now();
        const double interval = lastEndStart > 0 ? startNow - lastEndStart : 0;
        lastEndStart = startNow;
        if (interval > 0 && interval < 5000.0) {
            if (s_stats.frameMsHist.size() < 4096)
                s_stats.frameMsHist.push_back(interval);
            const double deadline = (s_video.fps >= 60) ? 20.0 : 40.0;
            if (interval > deadline)
                s_stats.missedDeadline++;
        }
        s_framePerf.frameMs = interval;
        s_framePerf.nowMs = startNow;
    }
    const double period = 1000.0 / (double)(s_fps > 0 ? s_fps : 30);
    const auto now = []() { return (double)SDL_GetPerformanceCounter() * 1000.0 / (double)SDL_GetPerformanceFrequency(); };
    const auto wait_until = [&](double when) {
        if (getenv("WOTS2_FAST"))
            return;
        const double left = when - now();
        if (left >= 1.0)
            SDL_Delay((Uint32)left);
    };
    double logicMsFrame = 0;
    if (s_logicStart > 0)
        logicMsFrame = stats_now() - s_logicStart;
    if (stats_enabled()) {
        s_stats.logicMs += logicMsFrame;
        if (logicMsFrame > s_stats.logicMaxMs)
            s_stats.logicMaxMs = logicMsFrame;
    }
    s_framePerf.logicMs = logicMsFrame;
    s_framePerf.cmds = (int)s_cur.cmds.size();
    // Beta 3: fill deferred texture placeholders (budgeted in sprites)
    // before play, so a texture deferred this frame can still land in
    // the picture being presented; the work is charged to texMs, not
    // to logic or play.
    if (s_texPumpHook) {
        const double pumpT0 = stats_now();
        s_texPumpHook();
        const double pumpMs = stats_now() - pumpT0;
        s_stats.pumpMs += pumpMs;
        if (pumpMs > s_stats.pumpMaxMs)
            s_stats.pumpMaxMs = pumpMs;
    }
    size_frame();
    const int n = pictures_per_frame();
    double lastPlayMs = 0;
    const auto timed_play = [&](const Frame* before, float t) {
        const double a = stats_now();
        play(s_cur, before, t);
        lastPlayMs = stats_now() - a;
        s_stats.playMs += lastPlayMs;
    };
    const auto timed_present = [&]() {
#ifdef __ANDROID__
        // ADPF: report this picture's CPU work — its play plus an equal
        // share of the game frame's logic — BEFORE present(), so the
        // swap/vsync wait inside present() is never reported as work
        // (that would teach the scheduler the wrong thing).  At 30 fps
        // n=1 and this is logic+play once per frame; at 60 fps
        // interpolation each of the two pictures reports play + logic/2
        // against the 16.7 ms target the glue set.
        wots2_android_report_work(lastPlayMs + logicMsFrame / (double)n);
#endif
        const double a = stats_now();
        present();
        s_stats.swapMs += stats_now() - a;
        s_stats.pictures++;
    };
    if (stats_enabled())
        gpu_timer_begin();
    if (n > 1 && !s_prev.cmds.empty() && !s_cur.cmds.empty()) {
        pair_frames(s_cur, s_prev);
        // Following the display, a picture in between is made for the moment
        // it is drawn at (displays do not all refresh a whole number of times
        // in a thirtieth of a second); at a rate asked for, at even steps.
        const bool timed = s_video.fps < 0 && s_video.vsync && !getenv("WOTS2_FAST");
        for (int k = 1; k < n; k++) {
            float t = (float)k / (float)n;
            if (timed) {
                t = (float)((now() - t0) / period);
                if (t >= 1.0f - 0.5f * (float)rate_of_game() / (float)s_refresh)
                    break;
                t = t < 0.0f ? 0.0f : t;
            }
            timed_play(&s_prev, t);
            if (getenv("WOTS2_SHOT_BETWEEN")) {
                parse_frame_hooks();
                if (s_shots.count(s_frame)) {
                    char name[64];
                    snprintf(name, sizeof(name), "shot_%05d_%d", s_frame, k);
                    write_shot(name);
                }
            }
            timed_present();
            wait_until(t0 + period * (double)k / (double)n);
        }
    }
    timed_play(nullptr, 1.0f);
    debug_frame_hooks();
    s_frame++;

    // Keep the finished frame: the next one is begun before the game's
    // update runs, and an effect may ask for "the picture on the screen".
    // (Lazily: see s_lastDirty — the copy is made by read_frame if asked.
    // Note the gpuBlit timer phase now measures present() alone, which is
    // the point: the copy's cost is gone from the steady state.)
    s_lastDirty = true;

    if (stats_enabled())
        gpu_timer_mid();
    timed_present();
    if (stats_enabled()) {
        gpu_timer_end();
        gpu_timer_collect();
        s_stats.frames++;
    }
    s_framePerf.gpuMs = s_lastGpuMs;
    s_framePerf.gpuEmaFastMs = s_gpuEmaFastMs;
    s_framePerf.draws = s_recentDraws;
    s_framePerf.verts = s_playVerts;
    s_framePerf.fxCmds = s_playFx;
    s_framePerf.mapChangedMs = s_mapChangedMs;
    // The game logic is tied to its frame rate (30 fps NTSC, 25 PAL).
    wait_until(t0 + period);
    t0 += period;
    if (now() - t0 > period)            // fell behind (loading): start counting again
        t0 = now();

    {
        // Beta 4: dead-texture deletion is timed (an eviction burst
        // can land dozens of glDeleteTextures in one frame, outside
        // logic/play/swap) and spread: at most 24 a frame, the rest
        // next frame.  Ids in s_dead are already out of s_live and
        // every classification set, and cannot be recycled until
        // actually deleted, so holding them a frame is invisible.
        static const bool noDeadBudget = getenv("WOTS2_NO_DEAD_BUDGET") != nullptr;
        const double deadT0 = stats_now();
        size_t n = s_dead.size();
        if (!noDeadBudget && n > 24)
            n = 24;
        for (size_t i = 0; i < n; i++) {
            GLuint t = s_dead[i];
            glDeleteTextures(1, &t);
        }
        s_stats.deadTex += (long)n;
        s_dead.erase(s_dead.begin(), s_dead.begin() + (long)n);
        const double deadMs = stats_now() - deadT0;
        s_stats.deadMs += deadMs;
        if (deadMs > s_stats.deadMaxMs)
            s_stats.deadMaxMs = deadMs;
    }
    if (n > 1) {
        index_frame(s_cur);
        std::swap(s_prev, s_cur);
    } else {
        s_prev.clear();
    }
    // (A frame ended without another begun is shown again as it is.)
    s_cur.clear();
    s_logicStart = stats_now();
    stats_tick();
}

void set_frame_rate(int fps) { s_fps = fps; }

void clear(u32 rgba) {
    unpack(rgba, s_recClear, false);
    s_recClear[3] = 1.0f;
    memcpy(push(Op::Clear).f, s_recClear, sizeof(s_recClear));
}

void set_blend(Blend mode) {
    s_recBlend = (int)mode;
    push(Op::Blend).i = (int)mode;
}

void set_z(u32 z) { s_recZ = z; }

void set_alpha_ref(int ref) {
    s_recAlphaRef = ref;
    push(Op::AlphaRef).i = ref;
}

namespace {
// Shared upload for create_texture / upload_texture: (re)define level 0
// of a live texture id and refresh every per-texture record (size,
// resident bytes, alpha class).  A mip chain, if one was generated, is
// dropped back to LINEAR so stale levels are never sampled; the next
// 3D draw regenerates it under the mip budget.
void upload_level0(u32 tex, const u8* rgba, int width, int height,
                   const hal::gs::alpha::TexClass& cls) {
    // Bind unconditionally (like set_filter): post/lighting passes bind
    // textures behind the s_stateTex cache, and the pump runs before
    // play's state_reset, so bind_tex could skip a needed bind and the
    // upload would land in whatever texture is actually bound.
    glBindTexture(GL_TEXTURE_2D, tex);
    s_stateTex = tex;
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, width, height, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    if (s_mipTex.erase(tex))
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    if (auto it = s_texBytes.find(tex); it != s_texBytes.end()) {
        s_texResident -= it->second;
        s_texBytes.erase(it);
    }
    if (width > 0 && height > 0) {
        const size_t bytes = (size_t)width * (size_t)height * 4;
        s_texBytes[tex] = bytes;
        s_texResident += bytes;
        if (bytes > s_texLargest) s_texLargest = bytes;
        if (rgba)
            s_texSize[tex] = {width, height};
        else
            s_texSize.erase(tex);
    } else {
        s_texSize.erase(tex);
    }
    if (cls.cutout)
        s_cutout.insert(tex);
    else
        s_cutout.erase(tex);
    if (cls.fullyOpaque)
        s_texOpaque.insert(tex);
    else
        s_texOpaque.erase(tex);
}
}  // namespace

u32 create_texture(const u8* rgba, int width, int height, const alpha::TexClass& known) {
    GLuint tex = 0;
    glGenTextures(1, &tex);
    set_filter(tex);
    s_live.insert(tex);
    upload_level0(tex, rgba, width, height, known);
    return tex;
}

u32 create_texture(const u8* rgba, int width, int height) {
    // One alpha scan at upload classifies the texture for both the
    // cut-out two-pass and the Beta 2 proven-opaque lever.  Textures
    // are never mutated after this (only mipmaps are generated from
    // them, and a constant alpha stays constant; the Beta 3 placeholder
    // fill is the one exception, and it reclassifies), so the class
    // holds for the texture's whole life.  Callers that already know
    // the class use the overload above and skip this scan.
    const hal::gs::alpha::TexClass cls = hal::gs::alpha::classify_texture_alpha(
        rgba, (width > 0 && height > 0) ? (size_t)width * (size_t)height : 0);
    return create_texture(rgba, width, height, cls);
}

u32 create_texture_placeholder() {
    // 1x1 transparent: sampled anywhere it is invisible (alpha 0 is
    // discarded in 3D and blends to nothing in 2D), and UVs are
    // normalised / scaled by the caller's tex_w/tex_h, so the real
    // size only matters once upload_texture fills this same id.
    static const u8 clear[4] = {0, 0, 0, 0};
    const u32 tex = create_texture(clear, 1, 1, alpha::TexClass{});
    s_texPending.insert(tex);
    return tex;
}

bool texture_pending(u32 tex) { return s_texPending.count(tex) != 0; }

void upload_texture(u32 tex, const u8* rgba, int width, int height,
                    const alpha::TexClass& known) {
    if (!s_live.count(tex))
        return;   // given back while queued: never upload into a dead id
    s_texPending.erase(tex);
    upload_level0(tex, rgba, width, height, known);
}

void set_tex_pump_hook(void (*hook)()) { s_texPumpHook = hook; }

void note_archive(size_t bytes, double ms, bool cacheHit) {
    s_stats.arcReads++;
    s_stats.arcKB += (double)bytes / 1024.0;
    s_stats.arcMs += ms;
    if (cacheHit)
        s_stats.arcHits++;
}

void note_tex_expansion(size_t bytes, double ms, bool deferred) {
    if (deferred) {
        s_stats.texDeferred++;
        return;
    }
    s_stats.texNew++;
    s_stats.texKB += (double)bytes / 1024.0;
    s_stats.texMs += ms;
}

void set_cutout(u32 tex, bool on) {
    if (on) {
        s_cutout.insert(tex);
        s_texOpaque.erase(tex);   // a cut-out is by definition not opaque
    } else {
        s_cutout.erase(tex);
    }
}

u32 create_texture_compressed(Compressed format, const Level* levels, int count) {
#ifdef __ANDROID__
    // HD texture packs are DXT; Adreno has no S3TC.  Without the extension
    // glCompressedTexImage2D would leave an incomplete (black) texture, so
    // hand back a plain white one and say so once.
    static int s_s3tc = -1;
    if (s_s3tc < 0) {
        s_s3tc = 0;
        GLint n = 0;
        glGetIntegerv(GL_NUM_EXTENSIONS, &n);
        for (GLint i = 0; i < n; i++) {
            const char* e = (const char*)glGetStringi(GL_EXTENSIONS, (GLuint)i);
            if (e && strstr(e, "GL_EXT_texture_compression_s3tc")) s_s3tc = 1;
        }
        if (!s_s3tc)
            printf("[GS] no S3TC on this GPU: HD texture packs will show white\n");
    }
    if (!s_s3tc) {
        const u8 white[4] = {255, 255, 255, 255};
        return create_texture(white, 1, 1);
    }
#endif
    const GLenum gl = format == Compressed::DXT1 ? 0x83F1      // GL_COMPRESSED_RGBA_S3TC_DXT1_EXT
                    : format == Compressed::DXT3 ? 0x83F2      // …DXT3
                    : 0x83F3;                                  // …DXT5
    GLuint tex = 0;
    glGenTextures(1, &tex);
    glBindTexture(GL_TEXTURE_2D, tex);
    for (int i = 0; i < count; i++)
        glCompressedTexImage2D(GL_TEXTURE_2D, i, gl, levels[i].width, levels[i].height, 0, (GLsizei)levels[i].size,
                               levels[i].data);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAX_LEVEL, count - 1);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, count > 1 ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    s_live.insert(tex);
    return tex;
}

u32 grab_frame() {
    if (s_grabTex == 0) {
        glGenTextures(1, &s_grabTex);
        set_filter(s_grabTex);
    }
    push(Op::Grab);
    return s_grabTex;
}

// (At the game's own size whatever the frame's: what asks works on 640 × 448.)
void read_frame(std::vector<u8>& rgba) {
    rgba.assign((size_t)s_width * s_height * 4, 0);
    GLint was = 0;
    glGetIntegerv(GL_READ_FRAMEBUFFER_BINDING, &was);
    if (s_lastDirty) {
        // The deferred copy (see s_lastDirty): s_fbo still holds the last
        // played frame, at s_physW × s_physH, exactly as end_frame left it.
        if (s_lastFbo == 0) {
            s_lastTex = create_texture(nullptr, s_physW, s_physH);
            glGenFramebuffers(1, &s_lastFbo);
            glBindFramebuffer(GL_FRAMEBUFFER, s_lastFbo);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, s_lastTex, 0);
        }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, s_fbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, s_lastFbo);
        glBlitFramebuffer(0, 0, s_physW, s_physH, 0, 0, s_physW, s_physH, GL_COLOR_BUFFER_BIT, GL_NEAREST);
        s_lastDirty = false;
    }
    if (s_lastFbo == 0)
        return;
    static GLuint small = 0, smallTex = 0;
    GLuint from = s_lastFbo;
    if (s_physW != s_width || s_physH != s_height) {
        if (small == 0) {
            smallTex = create_texture(nullptr, s_width, s_height);
            glGenFramebuffers(1, &small);
            glBindFramebuffer(GL_FRAMEBUFFER, small);
            glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, smallTex, 0);
        }
        glBindFramebuffer(GL_READ_FRAMEBUFFER, s_lastFbo);
        glBindFramebuffer(GL_DRAW_FRAMEBUFFER, small);
        glBlitFramebuffer(0, 0, s_physW, s_physH, 0, 0, s_width, s_height, GL_COLOR_BUFFER_BIT, GL_LINEAR);
        from = small;
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, from);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);
    glReadPixels(0, 0, s_width, s_height, GL_RGBA, GL_UNSIGNED_BYTE, rgba.data());     // drawn y down: top row first already
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)was);
}

void begin_target(int size) {
    if (s_targetFbo == 0) {
        glGenFramebuffers(1, &s_targetFbo);
        glGenTextures(1, &s_targetTex);
        glGenRenderbuffers(1, &s_targetDepth);
    }
    push(Op::TargetBegin).i = size;
    s_recClear[0] = s_recClear[1] = s_recClear[2] = s_recClear[3] = 0.0f;
    s_recFogBeforeTarget = s_recFog[3];
    s_recFog[3] = 0.0f;
}

u32 end_target() {
    push(Op::TargetEnd);
    s_recFog[3] = s_recFogBeforeTarget;
    return s_targetTex;
}

void destroy_texture(u32 tex) {
    if (tex == 0)
        return;
    if (s_live.erase(tex) == 0) {
        check_live(tex, "asked to give back again");
        return;
    }
    s_cutout.erase(tex);
    s_texOpaque.erase(tex);
    s_texPending.erase(tex);   // Beta 3: a queued fill must drop this id
    s_texWrap.erase(tex);
    s_texSize.erase(tex);
    s_mipTex.erase(tex);
    s_anisoTex.erase(tex);
    if (auto it = s_texBytes.find(tex); it != s_texBytes.end()) {
        s_texResident -= it->second;
        s_texBytes.erase(it);
    }
    s_dead.push_back(tex);
}

// A 2D draw of `count` vertices just added to the list's pool.
static bool own_texture(u32 tex) { return tex == s_white || tex == s_grabTex || tex == s_targetTex; }
static Cmd& push_2d(GLuint tex, Prim prim, u32 first, int count) {
    if (!own_texture(tex))
        check_live(tex, "a draw with");
    Cmd& c = push(Op::Draw2D);
    c.tex = tex;
    c.prim = (u8)prim;
    c.first = first;
    c.count = count;
    if (s_recZ != kNoZ) {
        c.flags |= kHasZ;
        c.z = s_recZ;
        s_recZ = kNoZ;
    }
    if (tex == s_grabTex && s_grabTex != 0)
        c.flags |= kFrameTex;
    float lo = 1e9f, hi = -1e9f;
    for (int i = 0; i < count; i++) {
        const float x = s_cur.v2[(size_t)first + (size_t)i].x;
        lo = x < lo ? x : lo;
        hi = x > hi ? x : hi;
    }
    if (lo <= 0.5f && hi >= (float)s_width - 0.5f && (tex == s_white || (c.flags & kFrameTex) || s_recWide))
        c.flags |= kSpan;
    s_recWide = false;
    return c;
}

static void draw_quad(GLuint tex, float x, float y, float w, float h,
                      float u0, float v0, float u1, float v1, u32 rgba, float texelU, float texelV) {
    float c[4];
    unpack(rgba, c, tex != s_white);
    const Vertex verts[6] = {
        {x,     y,     u0, v0, c[0], c[1], c[2], c[3]},
        {x + w, y,     u1, v0, c[0], c[1], c[2], c[3]},
        {x + w, y + h, u1, v1, c[0], c[1], c[2], c[3]},
        {x,     y,     u0, v0, c[0], c[1], c[2], c[3]},
        {x + w, y + h, u1, v1, c[0], c[1], c[2], c[3]},
        {x,     y + h, u0, v1, c[0], c[1], c[2], c[3]},
    };
    const u32 first = (u32)s_cur.v2.size();
    s_cur.v2.insert(s_cur.v2.end(), verts, verts + 6);
    Cmd& cmd = push_2d(tex, Prim::Triangles, first, 6);
    if (tex != s_white && !(cmd.flags & kFrameTex)) {
        cmd.flags |= kUvRect;
        cmd.f[0] = u0 < u1 ? u0 : u1; cmd.f[1] = v0 < v1 ? v0 : v1;
        cmd.f[2] = u0 < u1 ? u1 : u0; cmd.f[3] = v0 < v1 ? v1 : v0;
        cmd.f[4] = texelU / 2.0f;
        cmd.f[5] = texelV / 2.0f;
    }
}

void draw_sprite(u32 tex, int tex_w, int tex_h,
                 float x, float y, float w, float h,
                 float u0, float v0, float u1, float v1, u32 rgba) {
    draw_quad(tex, x, y, w, h, u0 / tex_w, v0 / tex_h, u1 / tex_w, v1 / tex_h, rgba, 1.0f / tex_w, 1.0f / tex_h);
}

void fill_rect(float x, float y, float w, float h, u32 rgba) {
    draw_quad(s_white, x, y, w, h, 0, 0, 1, 1, rgba, 0, 0);
}

void draw_prim(u32 tex, int tex_w, int tex_h, Prim prim, const Vtx* verts, int count) {
    const u32 first = (u32)s_cur.v2.size();
    for (int i = 0; i < count; i++) {
        float c[4];
        unpack(verts[i].rgba, c, tex != 0);
        s_cur.v2.push_back({verts[i].x, verts[i].y,
                            tex ? verts[i].u / tex_w : 0.0f, tex ? verts[i].v / tex_h : 0.0f,
                            c[0], c[1], c[2], c[3]});
    }
    push_2d(tex ? tex : s_white, prim, first, count);
}

void begin_3d(const float* mvp, View kind, u32 who) {
    s_recOwner = (int)s_cur.cmds.size();
    s_recWho = who;
    Cmd& c = push(Op::Begin3D);
    memcpy(c.f, mvp, 16 * sizeof(float));
    c.i = (int)kind;
    c.who = who;
}

void set_lighting(const Lighting& lighting) {
    s_base = lighting;
#ifdef __ANDROID__
    // The distance buffer is R32F: rendering into it needs
    // EXT_color_buffer_float.  Without it the frame FBO would go
    // incomplete, so AO / depth of field / god rays stay off instead.
    if (s_window != nullptr && (s_base.ao || s_base.dof > 0.0f || s_base.godRays > 0.0f)) {
        static int s_floatFb = -1;
        if (s_floatFb < 0) {
            s_floatFb = 0;
            GLint n = 0;
            glGetIntegerv(GL_NUM_EXTENSIONS, &n);
            for (GLint i = 0; i < n; i++) {
                const char* e = (const char*)glGetStringi(GL_EXTENSIONS, (GLuint)i);
                if (e && strstr(e, "GL_EXT_color_buffer_float")) s_floatFb = 1;
            }
            if (!s_floatFb)
                printf("[GS] no EXT_color_buffer_float: AO/DOF/god rays off\n");
        }
        if (!s_floatFb) { s_base.ao = false; s_base.dof = 0.0f; s_base.godRays = 0.0f; }
    }
#endif
    s_base.shadowSize = s_base.shadowSize < 256 ? 256 : s_base.shadowSize > 8192 ? 8192 : s_base.shadowSize;
    s_base.shadowReach = s_base.shadowReach < 2.0f ? 2.0f : s_base.shadowReach;
    s_base.aoRadius = s_base.aoRadius < 0.05f ? 0.05f : s_base.aoRadius;
    s_light = s_base;
    apply_mood();
}
Lighting lighting() { return s_base; }
const char* mood_now() { return s_moodName; }
// (Only in a frame of the world: elsewhere — the character setup's preview —
// the game's own shadow stays.)
float rain_now() { return s_rain; }
float wet_now() { return s_wet; }
bool real_shadows() { return !s_lightingHeld && s_light.shadows && s_light.shadowStrength > 0.0f && s_cur.world.set; }
bool lighting_held() { return s_lightingHeld; }
float ground_light() { return s_lightingHeld ? 0.0f : s_base.groundLight; }
bool toggle_lighting() {
    s_lightingHeld = !s_lightingHeld;
    return !s_lightingHeld;
}
void set_world(const float* view, const float* proj, const float* sunDir, const float* sunColour,
               const float* lights, int n, const float* ambient) {
    WorldView& w = s_cur.world;
    if (ambient != nullptr)
        memcpy(w.ambient, ambient, sizeof w.ambient);
    w.set = true;
    memcpy(w.view, view, sizeof w.view);
    memcpy(w.proj, proj, sizeof w.proj);
    memcpy(w.sun, sunDir, sizeof w.sun);
    memcpy(w.sunColour, sunColour, sizeof w.sunColour);
    w.lights.assign(lights, lights + (size_t)(n > 0 ? n : 0) * 8);
}
void world_post() { push(Op::Post); }
void set_drips(const float* points, int n) { s_cur.world.drips.assign(points, points + (size_t)(n > 0 ? n : 0) * 4); }
void set_ambience(const float* wind, const float* focus, bool indoors, bool night, int day, int period) {
    WorldView& w = s_cur.world;
    w.ambience = true;
    w.indoors = indoors;
    w.night = night;
    w.day = day;
    w.period = period;
    memcpy(w.wind, wind, sizeof w.wind);
    memcpy(w.focus, focus, sizeof w.focus);
}

// The game's fog numbers (GsDevice_SetFogParams 0x12E9D0): the coefficient
// runs from `clearAt` / 256 at depth `nearDepth` to `fogAt` / 256 at
// `farDepth`, where drawing stops.  on = false: no fog (the viewers).
void set_fog(bool on, float fogAt, float clearAt, float nearDepth, float farDepth, u32 rgb) {
    s_recFog[3] = on ? 1.0f : 0.0f;
    if (on && farDepth > nearDepth) {
        const float a = (fogAt + clearAt + ((fogAt - clearAt) * (farDepth + nearDepth)) / (farDepth - nearDepth)) / 2.0f;
        const float b = (farDepth * nearDepth * (clearAt - fogAt)) / (farDepth - nearDepth);
        s_recFog[0] = a / 256.0f;
        s_recFog[1] = b / 256.0f;
        s_recFog[2] = farDepth;
    }
    s_recFogColor[0] = (rgb & 0xFF) / 255.0f;
    s_recFogColor[1] = ((rgb >> 8) & 0xFF) / 255.0f;
    s_recFogColor[2] = ((rgb >> 16) & 0xFF) / 255.0f;
    Cmd& fog = push(Op::Fog);
    memcpy(fog.f, s_recFog, sizeof(s_recFog));
    memcpy(fog.f + 4, s_recFogColor, sizeof(s_recFogColor));
}

void set_depth_bias(int steps) { push(Op::Bias).i = steps; }
void set_overlay(bool on)      { push(Op::Overlay).i = on; }

void draw_mesh(u32 tex, const Vtx3* verts, int count, Prim prim) {
    const u32 first = (u32)s_cur.v3.size();
    s_cur.v3.resize((size_t)first + (size_t)count);
    Vertex3* out = s_cur.v3.data() + first;
    float lo[3] = {1e30f, 1e30f, 1e30f}, hi[3] = {-1e30f, -1e30f, -1e30f};
    for (int i = 0; i < count; i++) {
        float c[4];
        unpack(verts[i].rgba, c, tex != 0);
        out[i] = {verts[i].x, verts[i].y, verts[i].z, verts[i].u, verts[i].v, c[0], c[1], c[2], c[3]};
        const float p[3] = {verts[i].x, verts[i].y, verts[i].z};
        for (int k = 0; k < 3; k++) {
            lo[k] = p[k] < lo[k] ? p[k] : lo[k];
            hi[k] = p[k] > hi[k] ? p[k] : hi[k];
        }
    }
    if (!own_texture(tex))
        check_live(tex, "a 3D draw with");
    Cmd& c = push(Op::Mesh);
    memcpy(c.f, lo, sizeof lo);
    memcpy(c.f + 3, hi, sizeof hi);
    c.tex = tex ? tex : s_white;
    c.prim = (u8)prim;
    c.first = first;
    c.count = count;
    c.owner = s_recOwner;
    c.who = s_recWho;
}


void draw_mesh_cached(u32 tex, const Vtx3* verts, int count, Prim prim, unsigned long long cacheKey) {
    MeshCacheEntry* e = ensure_static(cacheKey, tex, verts, count);
    if (!own_texture(tex))
        check_live(tex, "a 3D draw with");
    Cmd& c = push(Op::Mesh);
    if (e) {
        memcpy(c.f, e->lo, sizeof e->lo);
        memcpy(c.f + 3, e->hi, sizeof e->hi);
    } else {
        c.f[0] = 1e30f;   // no box: never culled (upload failed; drawn fresh)
        c.f[3] = -1e30f;
    }
    c.tex = tex ? tex : s_white;
    c.prim = (u8)prim;
    c.count = count;
    c.owner = s_recOwner;
    c.who = s_recWho;
    c.meshKind = 1;
    c.cacheKey = cacheKey;
    c.src = verts;
}

void draw_mesh_skinned(u32 tex, const SkinVtx* verts, int count, Prim prim,
                       unsigned long long cacheKey, const float* pose, int boneCount,
                       const SkinLight& light, const float* boxLo, const float* boxHi) {
    ensure_skin(cacheKey, tex, verts, count);
    if (!own_texture(tex))
        check_live(tex, "a 3D draw with");
    // One pose copy per model draw, shared by its batches.
    int poseIndex = -1;
    if (!s_cur.skins.empty() && s_cur.skins.back().posePtr == pose &&
        s_cur.skins.back().boneCount == boneCount &&
        // The same address can be reused for a different pose within a
        // frame (stack arrays, freed vectors): verify the contents.
        memcmp(s_cur.skins.back().bones, pose, (size_t)boneCount * 64) == 0 &&
        memcmp(&s_cur.skins.back().light, &light, sizeof light) == 0)
        poseIndex = (int)s_cur.skins.size() - 1;
    if (poseIndex < 0) {
        SkinPose sp;
        sp.boneCount = boneCount < 56 ? boneCount : 56;
        sp.posePtr = pose;
        sp.light = light;
        for (int i = 0; i < sp.boneCount; i++)
            memcpy(sp.bones[i], pose + (size_t)i * 16, 64);
        s_cur.skins.push_back(sp);
        poseIndex = (int)s_cur.skins.size() - 1;
    }
    Cmd& c = push(Op::Mesh);
    memcpy(c.f, boxLo, 3 * sizeof(float));
    memcpy(c.f + 3, boxHi, 3 * sizeof(float));
    c.tex = tex ? tex : s_white;
    c.prim = (u8)prim;
    c.count = count;
    c.i = poseIndex;
    c.owner = s_recOwner;
    c.who = s_recWho;
    c.meshKind = 2;
    c.cacheKey = cacheKey;
    c.src = verts;
}

// (Kept as the game gave them — screen positions with a depth each — and
// turned into clip space when played.)
void draw_prim_depth(u32 tex, int tex_w, int tex_h, Prim prim, const Vtx* verts, const float* depth, int count) {
    const u32 first = (u32)s_cur.v3.size();
    float lo = 1e9f, hi = -1e9f;
    for (int i = 0; i < count; i++) {
        float c[4];
        unpack(verts[i].rgba, c, tex != 0);
        s_cur.v3.push_back({verts[i].x, verts[i].y, depth[i],
                            tex ? verts[i].u / tex_w : 0.0f, tex ? verts[i].v / tex_h : 0.0f, c[0], c[1], c[2], c[3]});
        lo = verts[i].x < lo ? verts[i].x : lo;
        hi = verts[i].x > hi ? verts[i].x : hi;
    }
    if (!own_texture(tex))
        check_live(tex, "a world draw with");
    Cmd& c = push(Op::DrawDepth);
    c.tex = tex ? tex : s_white;
    c.prim = (u8)prim;
    c.first = first;
    c.count = count;
    if (tex == s_grabTex && s_grabTex != 0)
        c.flags |= kFrameTex;
    if (lo <= 0.5f && hi >= (float)s_width - 0.5f && (tex == 0 || (c.flags & kFrameTex) || s_recWide))
        c.flags |= kSpan;
    s_recWide = false;
}

void end_3d() {
    push(Op::End3D);
    s_recOwner = -1;
    s_recWho = 0;
}

int frame_count()   { return s_frame;  }
double recent_gpu_ms() { return s_gpuEmaMs; }
int recent_draws() { return s_recentDraws; }
void set_present_quad(bool on) { s_presentQuadOn = on; }

void set_blend_off(bool on) {
    // Live A/B for the proven-opaque lever; takes effect at the next
    // played picture.  WOTS2_NO_BLENDOFF still wins over this.
    if (on != s_blendOffOn)
        printf("[GS] proven-opaque blend-off %s\n", on ? "on" : "off (A/B)");
    s_blendOffOn = on;
    fflush(stdout);
}
void set_mipmap(bool on) {
    if (on == s_mipmapOn)
        return;
    s_mipmapOn = on;
    // Live A/B: textures that already have a chain just change filter;
    // turning it back on re-mipmaps lazily at each texture's next 3D draw
    // (the chain is still there, maybe_mipmap only re-enables the filter
    // via the set membership check below).
    for (u32 tex : s_mipTex) {
        glBindTexture(GL_TEXTURE_2D, tex);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER,
                        on ? GL_LINEAR_MIPMAP_LINEAR : GL_LINEAR);
    }
    s_stateTex = 0;
    printf("[GS] mipmap %s (%zu textures with chains)\n", on ? "on" : "off",
           s_mipTex.size());
    fflush(stdout);
}
void set_anisotropy(float level) {
    // 1 = off (the default; cost on Adreno 610 unmeasured, see apply_aniso).
    // Applies lazily at each mipmapped texture's next 3D draw; turning it
    // back to 1 does not undo textures already set (restart to A/B cleanly).
    if (level < 1.0f)
        level = 1.0f;
    if (level == s_anisoLevel)
        return;
    s_anisoLevel = level;
    printf("[GS] anisotropy level %.1fx (applies at next 3D draw per texture)\n",
           (double)level);
    fflush(stdout);
}

// Current map identity for the per-map perf summary (0.7).  Called by
// the map loader; a change flushes the previous map's summary line.
void set_map_name(const char* path) {
    const std::string name = path ? path : "";
    if (name == s_mapName)
        return;
    if (!s_mapName.empty()) {
        const auto it = s_perfByMap.find(s_mapName);
        if (it != s_perfByMap.end())
            perf_summary_line(it->first, it->second);
    }
    s_mapName = name;
    s_mapChangedMs = stats_now();
}
FramePerf frame_perf() { return s_framePerf; }
void set_frame_begin_hook(void (*hook)()) { s_frameBeginHook = hook; }
// Static-map batch counts before/after the supertile merge (0.7),
// reported by the model builder; shown in [stats] as mapmerge=a->b.
void note_map_merge(int before, int after) {
    s_mapMergeBefore = before;
    s_mapMergeAfter = after;
}

SDL_Window* window() { return s_window; }
void* gl_context() { return s_gl_ctx; }
void set_overlay(void (*draw)()) { s_overlay = draw; }
void present_rect(int out[4]) { memcpy(out, s_presentRect, sizeof s_presentRect); }
float clip_x_scale() { return (float)s_width / s_lw; }
int screen_width()  { return s_width;  }
int screen_height() { return s_height; }

}  // namespace hal::gs
