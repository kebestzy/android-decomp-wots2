#include "native/sprites.h"
#include "hal/gs.h"
#include "native/texture_pack.h"

#include <cstdio>
#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>

namespace {

// GS local-memory layout tables.  A page is 8192 bytes; 32-bit pixels are
// stored in 8×8 blocks, 8-bit in 16×16 blocks, 4-bit in 32×16 blocks.
const u8 kBlock32[4][8] = {
    {0, 1, 4, 5, 16, 17, 20, 21}, {2, 3, 6, 7, 18, 19, 22, 23},
    {8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
const u8 kColumn32[8][8] = {
    {0, 1, 4, 5, 8, 9, 12, 13}, {2, 3, 6, 7, 10, 11, 14, 15},
    {16, 17, 20, 21, 24, 25, 28, 29}, {18, 19, 22, 23, 26, 27, 30, 31},
    {32, 33, 36, 37, 40, 41, 44, 45}, {34, 35, 38, 39, 42, 43, 46, 47},
    {48, 49, 52, 53, 56, 57, 60, 61}, {50, 51, 54, 55, 58, 59, 62, 63}};
const u8 kBlock4[8][4] = {
    {0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15},
    {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};

// Position of pixel (x, y) inside its block, counted in pixels of that format.
// `unit` is 4 for 8-bit (16-wide blocks) and 8 for 4-bit (32-wide blocks).
u32 column_index(u32 x, u32 y, u32 unit) {
    u32 column = y / 4, row = y % 4;
    u32 group = (x % 8) / 2;
    if ((row >= 2) != (column % 2 == 1))
        group = (group + 2) % 4;
    return column * unit * 16 + group * unit * 4 + (x % 2) * unit + (row % 2) * unit * 2
         + (x / 8) * 2 + row / 2;
}

u16 rd16(const u8* p) { return (u16)(p[0] | p[1] << 8); }
u32 rd32(const u8* p) { return (u32)p[0] | (u32)p[1] << 8 | (u32)p[2] << 16 | (u32)p[3] << 24; }

// GS alpha (0x80 opaque) to 8-bit: min(255, a * 255 / 128), tabulated so
// palette/direct expansion never divides per pixel (Beta 3).  Note the
// class boundaries this creates: 0 -> 0, 1..127 -> 1..253 (between),
// 128..255 -> 255 -- which is what lets the alpha class be proven from
// the raw palette alpha (expand_indexed / expand_direct below).
const u8* alpha_scale_table() {
    static u8 table[256];
    static const bool init = [] {
        for (int i = 0; i < 256; i++) {
            const u32 a = (u32)i * 255u / 128u;
            table[i] = (u8)(a > 255 ? 255 : a);
        }
        return true;
    }();
    (void)init;
    return table;
}

using TexClass = hal::gs::alpha::TexClass;

// The game uploads indexed pixel data as a 32-bit image and then samples it
// in the indexed format, so the file's bytes are in 32-bit block order.
// Rebuild GS memory as that upload leaves it.
// The image is `w` pixels wide — half the width of the indexed texture it
// becomes, which for small textures is less than the buffer width.
std::vector<u8> gs_memory_from_ct32(const u8* data, size_t size, u32 uploadBw, u32 w) {
    if (w == 0) w = uploadBw * 64;
    u32 h = (u32)(size / 4 / w);
    // Whole pages: a pixel's address depends on its page and block, not on
    // how many bytes came before it (an image 96 × 40 in a buffer two pages
    // wide reaches into the second row of pages).
    const size_t pages = ((size_t)(h + 31) / 32) * (uploadBw ? uploadBw : 1);
    std::vector<u8> mem(std::max((size_t)w * h * 4 + 8192, pages * 8192), 0);
    // Beta 3: same address for every pixel as the per-pixel formula
    // ((y/32)*uploadBw + x/64)*8192 + kBlock32[(y/8)%4][(x/8)%8]*256
    // + kColumn32[y%8][x%8]*4, with the row terms hoisted and the inner
    // loop over one aligned 8-pixel group, inside which x/64 and
    // (x/8)%8 are constant and x%8 is the group offset.  The bounds
    // check is hoisted per group (column offsets are at most 63*4);
    // a group straddling the end falls back to the per-pixel check.
    for (u32 y = 0; y < h; y++) {
        const u8* srcRow = data + (size_t)y * w * 4;
        const size_t pageRow = (size_t)(y >> 5) * uploadBw * 8192;
        const u8* blockRow = kBlock32[(y >> 3) & 3];
        const u8* colRow = kColumn32[y & 7];
        for (u32 gx = 0; gx < w; gx += 8) {
            const size_t group = pageRow + (size_t)(gx >> 6) * 8192
                               + (size_t)blockRow[(gx >> 3) & 7] * 256;
            const u32 count = std::min(8u, w - gx);
            if (group + 63 * 4 + 4 <= mem.size()) {
                for (u32 dx = 0; dx < count; dx++) {
                    u32 v;
                    memcpy(&v, srcRow + (size_t)(gx + dx) * 4, 4);
                    memcpy(&mem[group + (size_t)colRow[dx] * 4], &v, 4);
                }
            } else {
                for (u32 dx = 0; dx < count; dx++) {
                    const size_t addr = group + (size_t)colRow[dx] * 4;
                    if (addr + 4 <= mem.size())
                        memcpy(&mem[addr], srcRow + (size_t)(gx + dx) * 4, 4);
                }
            }
        }
    }
    return mem;
}

// PCSX2's hash of a texture (GSTextureCache's HashTextureLevel): XXH3-64
// over the 256-byte GS blocks the texture covers, in its own format, block
// row by block row — the raw bytes, as the upload left them.  `mem` starts
// at the texture's base; `pagesPerRow` is how the decoder above lays out
// pages.  A texture smaller than a block is hashed as its texels instead
// (indices one byte each, 32-bit colour four), row by row.
// Beta 3: takes a view (pointer + size) instead of a vector so callers
// no longer copy the whole GS memory just to slice it at memStart, and
// gathers blocks with memcpy instead of a per-byte push_back.  The byte
// stream hashed is unchanged (zero past the end of mem).
u64 pack_hash(const u8* mem, size_t memSize, int psm, int log2w, int log2h, u32 pagesPerRow,
              const std::vector<u8>& texels) {
    const int w = 1 << log2w, h = 1 << log2h;
    const int bw = psm == 0x14 ? 32 : psm == 0x13 ? 16 : 8, bh = psm == 0x00 ? 8 : 16;
    if (w < bw || h < bh)
        return texture_pack::hash(texels.data(), texels.size());
    std::vector<u8> blocks((size_t)(w / bw) * (size_t)(h / bh) * 256);
    u8* dst = blocks.data();
    for (int by = 0; by < h / bh; by++)
        for (int bx = 0; bx < w / bw; bx++) {
            size_t addr;
            if (psm == 0x13)        // 128 × 64 pages
                addr = ((size_t)(by * 16 / 64) * pagesPerRow + (size_t)(bx * 16 / 128)) * 8192 + kBlock32[by % 4][bx % 8] * 256;
            else if (psm == 0x14)   // 128 × 128 pages
                addr = ((size_t)(by * 16 / 128) * pagesPerRow + (size_t)(bx * 32 / 128)) * 8192 + kBlock4[by % 8][bx % 4] * 256;
            else                    // 32-bit: 64 × 32 pages
                addr = ((size_t)(by * 8 / 32) * pagesPerRow + (size_t)(bx * 8 / 64)) * 8192 + kBlock32[by % 4][bx % 8] * 256;
            if (addr + 256 <= memSize) {
                memcpy(dst, mem + addr, 256);
            } else {
                memset(dst, 0, 256);
                if (addr < memSize)
                    memcpy(dst, mem + addr, memSize - addr);
            }
            dst += 256;
        }
    return texture_pack::hash(blocks.data(), blocks.size());
}

// A cut-out texture (every texel either clear or opaque) is given the
// colour of its opaque neighbours in the clear texels next to them.  Drawn
// with smooth filtering, an edge pixel mixes the two; the colour hidden under
// the clear texels is whatever the artist left there (the grass of the
// magistrate's yard: a paler green), which showed as a dotted fringe.  Only
// pixels that mix in a clear texel change.
// Beta 3: the caller has already proven the texture is a cut-out (some
// alpha 0, some 255, none between -- expand_indexed/expand_direct), so
// the classification scan the old version did here is gone, and the
// four full-image passes become a frontier walk: pass p of the old code
// filled exactly the clear texels with a filled neighbour at the start
// of the pass, averaging the filled neighbours' colours.  The frontier
// holds exactly that set (initially clear texels next to opaque ones;
// then clear texels next to the ones just filled -- a clear texel next
// to an older filled texel was already queued and filled in an earlier
// pass), frontier texels are only marked filled after the whole pass
// is averaged, and averages read only filled (state 1) neighbours, so
// every written byte is the old code's.  `filledIn`, when given, is
// alpha != 0 per texel from the expansion loop, sparing the alpha scan.
// The old four-pass scan, kept for noisy cut-outs (grass/leaves alpha
// where the frontier is a large fraction of the image and a sequential
// scan beats a node list -- measured on host: frontier 21 ms vs scan
// 13 ms at 512x512 random alpha; the frontier wins by a wide margin on
// sprite-shaped alpha, where it is only the perimeter).  `state` is
// 1 = filled, anything else clear; passes average filled neighbours
// from the pass-start snapshot exactly as the original code did, with
// the interior loop free of bounds checks.
void bleed_pass_scan(u8* rgba, int w, int h, std::vector<u8>& state) {
    const size_t n = (size_t)w * h;
    for (size_t i = 0; i < n; i++)
        state[i] = state[i] == 1;
    std::vector<u8> next(n);
    const int off[8] = {-w - 1, -w, -w + 1, -1, 1, w - 1, w, w + 1};
    for (int pass = 0; pass < 4; pass++) {
        next = state;
        bool any = false;
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                const size_t i = (size_t)y * w + x;
                if (state[i]) continue;
                u32 sum[3] = {0, 0, 0}, k = 0;
                if (x > 0 && y > 0 && x + 1 < w && y + 1 < h) {
                    for (int o : off) {
                        const size_t j = i + o;
                        if (!state[j]) continue;
                        sum[0] += rgba[j * 4]; sum[1] += rgba[j * 4 + 1]; sum[2] += rgba[j * 4 + 2];
                        k++;
                    }
                } else {
                    for (int dy = -1; dy <= 1; dy++)
                        for (int dx = -1; dx <= 1; dx++) {
                            const int xx = x + dx, yy = y + dy;
                            if ((dx | dy) == 0 || xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
                            const size_t j = (size_t)yy * w + xx;
                            if (!state[j]) continue;
                            sum[0] += rgba[j * 4]; sum[1] += rgba[j * 4 + 1]; sum[2] += rgba[j * 4 + 2];
                            k++;
                        }
                }
                if (!k) continue;
                rgba[i * 4] = (u8)(sum[0] / k);
                rgba[i * 4 + 1] = (u8)(sum[1] / k);
                rgba[i * 4 + 2] = (u8)(sum[2] / k);
                next[i] = 1;
                any = true;
            }
        state.swap(next);
        if (!any) break;
    }
}

void bleed_cutout(u8* rgba, int w, int h, const u8* filledIn) {
    const size_t n = (size_t)w * h;
    if (n == 0 || w <= 0 || h <= 0)
        return;
    // 0 = clear, 1 = filled, 2/3 = queued in the current/next frontier.
    std::vector<u8> state(n);
    size_t clear = 0;
    if (filledIn) {
        for (size_t i = 0; i < n; i++) {
            state[i] = filledIn[i] ? 1 : 0;
            clear += state[i] == 0;
        }
    } else {
        for (size_t i = 0; i < n; i++) {
            state[i] = rgba[i * 4 + 3] != 0 ? 1 : 0;
            clear += state[i] == 0;
        }
    }
    struct Node { int x, y; };
    std::vector<Node> frontier, next;
    frontier.reserve(std::min<size_t>(n, 4096));
    const int off[8] = {-w - 1, -w, -w + 1, -1, 1, w - 1, w, w + 1};
    const auto any_filled_neighbour = [&](int x, int y, size_t i) {
        if (x > 0 && y > 0 && x + 1 < w && y + 1 < h) {
            for (int o : off)
                if (state[i + o] == 1)
                    return true;
            return false;
        }
        for (int dy = -1; dy <= 1; dy++) {
            const int yy = y + dy;
            if (yy < 0 || yy >= h) continue;
            for (int dx = -1; dx <= 1; dx++) {
                const int xx = x + dx;
                if ((dx | dy) == 0 || xx < 0 || xx >= w) continue;
                if (state[(size_t)yy * w + xx] == 1)
                    return true;
            }
        }
        return false;
    };
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            const size_t i = (size_t)y * w + x;
            if (state[i] == 0 && any_filled_neighbour(x, y, i)) {
                state[i] = 2;
                frontier.push_back({x, y});
                if (frontier.size() > n / 8) {
                    // Noisy alpha: abort the frontier build early and
                    // take the sequential scan instead of paying both.
                    bleed_pass_scan(rgba, w, h, state);
                    return;
                }
            }
        }
    u8 queued = 2, queueNext = 3;
    (void)queued;
    for (int pass = 0; pass < 4 && !frontier.empty(); pass++) {
        for (const Node& node : frontier) {
            const size_t i = (size_t)node.y * w + node.x;
            u32 sum[3] = {0, 0, 0}, k = 0;
            if (node.x > 0 && node.y > 0 && node.x + 1 < w && node.y + 1 < h) {
                for (int o : off) {
                    const size_t j = i + o;
                    if (state[j] != 1) continue;
                    sum[0] += rgba[j * 4]; sum[1] += rgba[j * 4 + 1]; sum[2] += rgba[j * 4 + 2];
                    k++;
                }
            } else {
                for (int dy = -1; dy <= 1; dy++) {
                    const int yy = node.y + dy;
                    if (yy < 0 || yy >= h) continue;
                    for (int dx = -1; dx <= 1; dx++) {
                        const int xx = node.x + dx;
                        if ((dx | dy) == 0 || xx < 0 || xx >= w) continue;
                        const size_t j = (size_t)yy * w + xx;
                        if (state[j] != 1) continue;
                        sum[0] += rgba[j * 4]; sum[1] += rgba[j * 4 + 1]; sum[2] += rgba[j * 4 + 2];
                        k++;
                    }
                }
            }
            // k >= 1: a frontier texel was queued next to a filled one,
            // and filled texels stay filled.
            rgba[i * 4] = (u8)(sum[0] / k);
            rgba[i * 4 + 1] = (u8)(sum[1] / k);
            rgba[i * 4 + 2] = (u8)(sum[2] / k);
        }
        clear -= frontier.size();
        for (const Node& node : frontier)
            state[(size_t)node.y * w + node.x] = 1;
        next.clear();
        if (pass == 3 || clear == 0)
            break;
        for (const Node& node : frontier)
            for (int dy = -1; dy <= 1; dy++) {
                const int yy = node.y + dy;
                if (yy < 0 || yy >= h) continue;
                for (int dx = -1; dx <= 1; dx++) {
                    const int xx = node.x + dx;
                    if ((dx | dy) == 0 || xx < 0 || xx >= w) continue;
                    const size_t j = (size_t)yy * w + xx;
                    if (state[j] == 0) {
                        state[j] = queueNext;
                        next.push_back({xx, yy});
                    }
                }
            }
        frontier.swap(next);
        std::swap(queued, queueNext);
    }
}

// Decode indexed pixels out of GS memory (Sheet::load).  Beta 3: split
// per format (no per-pixel psm branch), page/block address hoisted per
// block, in-block position from a table built from column_index itself,
// bounds check hoisted per block (a block is 256 bytes; column_index
// stays inside it).  Every index written is the old per-pixel formula's:
//   0x13: addr = ((y/64)*readPpr + x/128)*8192
//              + kBlock32[(y/16)%4][(x/16)%8]*256 + column_index(x%16,y%16,4)
//   0x14: nib  = ((y/128)*readPpr + x/128)*16384
//              + kBlock4[(y/16)%8][(x/32)%4]*512 + column_index(x%32,y%16,8)
// (block origins are multiples of the block size, so the hoisted terms
// are the per-pixel terms).  Other formats decode as all zero, as before.
void decode_indices(const u8* mem, size_t memSize, int psm, int w, int h,
                    u32 readPpr, u8* out) {
    const size_t n = (size_t)w * h;
    if (psm == 0x13) {
        static const u8 (*col)[16] = [] {
            static u8 table[16][16];
            for (int y = 0; y < 16; y++)
                for (int x = 0; x < 16; x++)
                    table[y][x] = (u8)column_index((u32)x, (u32)y, 4);
            return table;
        }();
        for (int by = 0; by < h; by += 16)
            for (int bx = 0; bx < w; bx += 16) {
                const size_t base = ((size_t)(by >> 6) * readPpr + (size_t)(bx >> 7)) * 8192
                                  + (size_t)kBlock32[(by >> 4) & 3][(bx >> 4) & 7] * 256;
                const int bh = std::min(16, h - by), bw = std::min(16, w - bx);
                if (base + 256 <= memSize) {
                    const u8* block = mem + base;
                    for (int yy = 0; yy < bh; yy++) {
                        u8* dst = out + (size_t)(by + yy) * w + bx;
                        const u8* row = col[yy];
                        for (int xx = 0; xx < bw; xx++)
                            dst[xx] = block[row[xx]];
                    }
                } else {
                    for (int yy = 0; yy < bh; yy++) {
                        u8* dst = out + (size_t)(by + yy) * w + bx;
                        const u8* row = col[yy];
                        for (int xx = 0; xx < bw; xx++) {
                            const size_t addr = base + row[xx];
                            dst[xx] = addr < memSize ? mem[addr] : 0;
                        }
                    }
                }
            }
    } else if (psm == 0x14) {
        struct Nib { u16 byteOff; u8 shift; };
        static const Nib (*col)[32] = [] {
            static Nib table[16][32];
            for (int y = 0; y < 16; y++)
                for (int x = 0; x < 32; x++) {
                    const u32 nib = column_index((u32)x, (u32)y, 8);
                    table[y][x] = {(u16)(nib >> 1), (u8)((nib & 1) * 4)};
                }
            return table;
        }();
        for (int by = 0; by < h; by += 16)
            for (int bx = 0; bx < w; bx += 32) {
                // Nibble base is a multiple of 512, so byte base is exact.
                const size_t base = (((size_t)(by >> 7) * readPpr + (size_t)(bx >> 7)) * 16384
                                   + (size_t)kBlock4[(by >> 4) & 7][(bx >> 5) & 3] * 512) / 2;
                const int bh = std::min(16, h - by), bw = std::min(32, w - bx);
                if (base + 256 <= memSize) {
                    const u8* block = mem + base;
                    for (int yy = 0; yy < bh; yy++) {
                        u8* dst = out + (size_t)(by + yy) * w + bx;
                        const Nib* row = col[yy];
                        for (int xx = 0; xx < bw; xx++)
                            dst[xx] = (u8)((block[row[xx].byteOff] >> row[xx].shift) & 0x0F);
                    }
                } else {
                    for (int yy = 0; yy < bh; yy++) {
                        u8* dst = out + (size_t)(by + yy) * w + bx;
                        const Nib* row = col[yy];
                        for (int xx = 0; xx < bw; xx++) {
                            const size_t addr = base + row[xx].byteOff;
                            dst[xx] = addr < memSize
                                ? (u8)((mem[addr] >> row[xx].shift) & 0x0F) : 0;
                        }
                    }
                }
            }
    } else {
        memset(out, 0, n);
    }
}

// One expanded texture plus its proven alpha class.  The class is what
// classify_texture_alpha would find scanning the expanded pixels
// (fullyOpaque: every alpha 255; cutout: some 0, some 255, none
// between), derived without that scan; create_texture's known-class
// overload then skips re-scanning, and bleed runs only for cut-outs
// (the old bleed's own scan returned early for everything else, and
// for all-clear/all-opaque, which are not cut-outs either).
struct Expanded {
    std::vector<u32> rgba;
    TexClass cls;
};

// Indexed expansion through a u32 palette LUT (final RGBA, alpha already
// scaled).  Class proof: an expanded texel's alpha is its palette
// entry's alpha, so the class depends only on which palette alpha
// classes (clear / opaque / between) occur among used indices.  The
// palette summary settles all-opaque and all-clear palettes with no
// index scan at all; otherwise indices are scanned with early exit --
// a used between entry settles "neither" at once, and with no between
// entries in the palette, seeing both clear and opaque settles
// "cutout".  Only a palette whose used entries are single-class scans
// to the end, and that scan is a sequential byte walk.
Expanded expand_indexed(const u8* indices, size_t n, const u32* palette,
                        size_t entries, int w, int h) {
    Expanded out;
    out.rgba.resize(n);
    if (n == 0)
        return out;
    u8 palClass[256];   // 0 clear, 1 opaque, 2 between (final alpha)
    bool palClear = false, palOpaque = false, palBetween = false;
    for (size_t i = 0; i < entries; i++) {
        const u32 a = palette[i] >> 24;
        palClass[i] = a == 0 ? 0 : a == 255 ? 1 : 2;
        palClear |= a == 0;
        palOpaque |= a == 255;
        palBetween |= a != 0 && a != 255;
    }
    const size_t mask = entries - 1;
    bool clear = false, opaque = false, between = false;
    if (!palClear && !palBetween) {
        opaque = true;
    } else if (!palOpaque && !palBetween) {
        clear = true;
    } else {
        for (size_t i = 0; i < n; i++) {
            const u8 c = palClass[indices[i] & mask];
            if (c == 2) { between = true; break; }
            clear |= c == 0;
            opaque |= c == 1;
            if (clear && opaque && !palBetween)
                break;
        }
    }
    out.cls.fullyOpaque = opaque && !clear && !between;
    out.cls.cutout = opaque && clear && !between;
    u32* dst = out.rgba.data();
    if (out.cls.cutout) {
        // Also record alpha != 0 per texel so bleed skips its alpha scan.
        std::vector<u8> filled(n);
        for (size_t i = 0; i < n; i++) {
            const size_t idx = indices[i] & mask;
            dst[i] = palette[idx];
            filled[i] = palClass[idx] != 0;
        }
        if (n == (size_t)w * h)   // load() guarantees this; bleed needs it
            bleed_cutout((u8*)dst, w, h, filled.data());
    } else {
        for (size_t i = 0; i < n; i++)
            dst[i] = palette[indices[i] & mask];
    }
    return out;
}

// 32-bit direct expansion: copy, scale alpha through the table, and
// classify in the same pass.  Raw alpha a maps to 0 (a == 0), 255
// (a >= 128) or between (1..127) -- see alpha_scale_table -- so the
// class tracked on raw alpha is the expanded pixels' class.
Expanded expand_direct(const u8* direct, int w, int h) {
    Expanded out;
    const size_t n = (size_t)w * h;
    out.rgba.resize(n);
    if (n == 0)
        return out;
    memcpy(out.rgba.data(), direct, n * 4);
    const u8* scale = alpha_scale_table();
    bool clear = false, opaque = false, between = false;
    u32* px = out.rgba.data();
    for (size_t i = 0; i < n; i++) {
        const u32 v = px[i];
        const u32 a = v >> 24;
        clear |= a == 0;
        opaque |= a >= 128;
        between |= a != 0 && a < 128;
        px[i] = (v & 0x00FFFFFFu) | ((u32)scale[a] << 24);
    }
    out.cls.fullyOpaque = opaque && !clear && !between;
    out.cls.cutout = opaque && clear && !between;
    if (out.cls.cutout)
        bleed_cutout((u8*)px, w, h, nullptr);
    return out;
}

// ── Beta 3 texture-expansion budget ────────────────────────────────────
// texture_for used to expand + bleed + upload every new texture inside
// whichever logic frame first drew it; on a map transition with many
// NPC spawns that stacked into one logic stall.  Now large expansions
// are budgeted per presented frame (default 6 ms / 2 MB of RGBA,
// WOTS2_TEX_BUDGET_MS overrides the ms, WOTS2_NO_TEX_BUDGET disables):
// over budget, texture_for returns a 1x1 transparent placeholder whose
// GL id is final, and the real pixels are filled into that same id by
// pump_pending() in end_frame, before play.
//
// Why this cannot leave a permanently wrong picture, from the callers:
// model batches (fixed map batches and the skin cache in model.cpp)
// cache the texture id -- and the grey-vs-textured vertex colour from
// tex != 0 -- until the sheet generation changes, so returning 0 or a
// shared white texture, or bumping Sheet::generation on completion
// (which would rebuild every batch of the sheet on each completion
// frame), are both wrong; a stable id filled in place needs neither.
// Alpha class and mipmaps are looked up by id at play time in gs.cpp,
// and placeholders are excluded from both until filled, so the fill
// reclassifies exactly.  2D callers pass tex_w/tex_h themselves and 3D
// UVs are normalised, so the 1x1 size is never observed.  The queue
// holds its own copies of indices/palette (or direct pixels), so sheet
// load/release cannot dangle it; a placeholder destroyed while queued
// is dropped by the pump via hal::gs::texture_pending (ids recycle
// only after the end-of-frame deletion, and the pump runs before it).
// Small textures (<= 16K texels: HUD/sprites) always expand at once,
// the first large expansion of a frame always runs, and the pump fills
// at least one queued texture per frame in which logic expanded no
// large one -- so the queue always drains.  Transient cost: a deferred
// texture is invisible (alpha 0) for the frames until its fill.
struct PendingTex {
    u32 tex = 0;
    int w = 0, h = 0;
    bool direct = false;
    std::vector<u8> data;      // indices, or direct RGBA when direct
    u32 palette[256] = {};     // final RGBA LUT (indexed only)
    size_t entries = 0;
};
std::deque<PendingTex> s_pending;
struct TexBudget {
    int frame = -1;
    double spentMs = 0;
    size_t spentBytes = 0;
    int large = 0;             // large expansions charged this frame
};
TexBudget s_texBudget;
constexpr size_t kTexSmallPixels = 16384;
constexpr size_t kTexBudgetBytes = 768u << 10;  // Beta 7: 1.5MB->768KB

double tex_now_ms() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}
bool tex_budget_enabled() {
    static const bool on = getenv("WOTS2_NO_TEX_BUDGET") == nullptr;
    return on;
}
double tex_budget_ms() {
    static const double ms = [] {
        const char* e = getenv("WOTS2_TEX_BUDGET_MS");
        const double v = e ? atof(e) : 2.5;  // Beta 7: 4ms->2.5ms
        return v < 1.0 ? 1.0 : v > 33.0 ? 33.0 : v;
    }();
    return ms;
}
void tex_budget_frame() {
    const int frame = hal::gs::frame_count();
    if (s_texBudget.frame != frame) {
        s_texBudget = TexBudget{};
        s_texBudget.frame = frame;
    }
}
bool tex_should_defer(size_t pixels) {
    if (!tex_budget_enabled())
        return false;
    // Beta 4: small textures used to bypass the budget entirely, so
    // a transition frame asking for dozens of them (UI sheets, item
    // icons, sword/object textures) stacked unbounded expansion
    // into one logic frame -- one of the subsets that never
    // deferred while the stall stayed.  They still expand at once
    // normally; only when this frame has already spent twice the
    // budget do mid-size ones queue like large ones.  Tiny ones
    // (<= 4K texels) always expand: HUD text must not pop in.
    if (pixels <= kTexSmallPixels) {
        if (pixels <= 4096)
            return false;
        tex_budget_frame();
        return s_texBudget.spentMs >= tex_budget_ms();  // Beta 7: mid-size ikut antre lebih awal
    }
    tex_budget_frame();
    while (!s_pending.empty() && !hal::gs::texture_pending(s_pending.front().tex))
        s_pending.pop_front();   // destroyed while queued (sheet released)
    if (!s_pending.empty())
        return true;           // FIFO: older placeholders fill first
    if (s_texBudget.large == 0)
        return false;          // first large expansion always runs
    return s_texBudget.spentMs >= tex_budget_ms()
        || s_texBudget.spentBytes >= kTexBudgetBytes;
}
void tex_budget_charge(size_t pixels, size_t bytes, double ms) {
    tex_budget_frame();
    s_texBudget.spentMs += ms;
    s_texBudget.spentBytes += bytes;
    if (pixels > kTexSmallPixels)
        s_texBudget.large++;
}
void pump_pending() {
    tex_budget_frame();
    int filled = 0;
    while (!s_pending.empty()) {
        PendingTex& p = s_pending.front();
        if (!hal::gs::texture_pending(p.tex)) {
            s_pending.pop_front();   // destroyed while queued
            continue;
        }
        const size_t pixels = (size_t)p.w * p.h, bytes = pixels * 4;
        // Beta 4: progress means the first fill of this pump (the
        // old large==0 test let a queue of only small textures --
        // newly deferrable -- drain whole in one frame).
        const bool progress = filled == 0 && s_texBudget.large == 0;
        if (!progress && (s_texBudget.spentMs >= tex_budget_ms()
                          || s_texBudget.spentBytes >= kTexBudgetBytes))
            break;
        const double t0 = tex_now_ms();
        Expanded e = p.direct
            ? expand_direct(p.data.data(), p.w, p.h)
            : expand_indexed(p.data.data(), pixels, p.palette, p.entries, p.w, p.h);
        hal::gs::upload_texture(p.tex, (const u8*)e.rgba.data(), p.w, p.h, e.cls);
        const double ms = tex_now_ms() - t0;
        tex_budget_charge(pixels, bytes, ms);
        hal::gs::note_tex_expansion(bytes, ms, false);
        filled++;
        s_pending.pop_front();
    }
}
u32 defer_texture(PendingTex&& p) {
    hal::gs::set_tex_pump_hook(&pump_pending);
    p.tex = hal::gs::create_texture_placeholder();
    const u32 tex = p.tex;
    s_pending.push_back(std::move(p));
    hal::gs::note_tex_expansion(0, 0, true);
    return tex;
}

}  // namespace

namespace sprites {

bool Sheet::load(const std::vector<u8>& blob) {
    release();              // GL textures of a previous load, if any
    generation++;
    rects.clear();
    textures.clear();
    if (blob.size() < 0x40)
        return false;

    size_t base = 0;
    if (memcmp(&blob[8], "BPMFile", 7) == 0) {
        u32 count = rd32(&blob[4]);
        if (0x10 + (size_t)count * 0x20 > blob.size())
            return false;
        for (u32 i = 0; i < count; i++) {
            const u8* r = &blob[0x10 + i * 0x20];
            rects.push_back({(s16)rd16(r + 8), (s16)rd16(r + 10), (s16)rd16(r + 12),
                             (s16)rd16(r + 14), r[0x18], r[0x19]});
        }
        base = 0x10 + (size_t)count * 0x20;
    }

    // Texture descriptors; their data offsets are relative to the first one.
    const size_t origin = base;
    const u8* prevPixels = nullptr;
    size_t prevSize = 0;
    u32 prevBw = 0, prevW = 0, prevMemBw = 0;
    size_t prevStart = 0;
    for (;;) {
        if (base + 0x30 > blob.size())
            return false;
        const u8* d = &blob[base];
        Texture t;
        t.psm = d[2];
        t.width = 1 << rd16(d + 8);
        t.height = 1 << rd16(d + 10);
        u32 pixSize = rd32(d + 0x14), pixOff = rd32(d + 0x18);
        u32 clutSize = rd32(d + 0x20), clutOff = rd32(d + 0x24);
        u32 remaining = rd16(d + 0x28);
        u32 uploadBw = rd16(d + 0x2E);
        // Width of the 32-bit image that is uploaded: normally half the
        // texture's width, less when the picture does not fill the texture.
        u32 uploadW = rd16(d + 0x10);
        // Pages per row when the texture is *read*: its own buffer width
        // (TEX0's TBW, +0x06, in 64 texels) over the indexed page's 128.  It
        // need not be the upload's: a 4-bit 128 × 256 texture is uploaded as
        // a 32-bit image two pages wide but read one page wide, two down —
        // taking the upload's width put its lower half on a page that is not
        // there (black wall panels, scrambled clothes).
        const u32 tbw = rd16(d + 6);

        const u8* pixels = &blob[0] + origin + pixOff;
        // The buffer width the pixels were uploaded with, and where in that
        // upload this texture starts.
        u32 memBw = uploadBw;
        size_t memStart = 0;
        if (pixSize == 0) {
            // No pixels of its own: it lies inside the previous descriptor's
            // upload, from GS block +0x2A on (256 bytes each), and is read in
            // its own format and buffer width.
            pixels = prevPixels;
            pixSize = (u32)prevSize;
            memBw = prevMemBw;
            memStart = prevStart + (size_t)rd16(d + 0x2A) * 256;
            if (!uploadBw) uploadBw = prevBw;
            uploadW = prevW;
        }
        // The size field can overstate what is there (4-bit sheets), so clamp.
        if (origin + clutOff < blob.size()) {
            size_t avail = blob.size() - (origin + clutOff);
            size_t take = clutSize < avail ? clutSize : avail;
            t.clutRaw.assign(&blob[origin + clutOff], &blob[origin + clutOff] + take);
        }

        const u32 readPpr = (t.psm == 0x13 || t.psm == 0x14) && tbw >= 2 && tbw * 64 >= (u32)t.width
                          ? tbw / 2 : uploadBw;
        if (pixels && t.psm == 0x00) {
            // 32-bit colour, no palette: the bytes are the pixels.
            u32 w = uploadW ? uploadW : (u32)t.width;
            u32 h = (u32)(pixSize / 4 / (w ? w : 1));
            t.indices.clear();
            t.direct.assign((size_t)t.width * t.height * 4, 0);
            for (u32 y = 0; y < h && y < (u32)t.height; y++)
                if (pixels + ((size_t)y + 1) * w * 4 <= &blob[0] + blob.size())
                    memcpy(&t.direct[(size_t)y * t.width * 4], pixels + (size_t)y * w * 4,
                           (size_t)(w < (u32)t.width ? w : (u32)t.width) * 4);
            if (texture_pack::active() && memBw && pixels + pixSize <= &blob[0] + blob.size()) {
                std::vector<u8> whole = gs_memory_from_ct32(pixels, pixSize, memBw, w);
                const size_t off = memStart < whole.size() ? memStart : whole.size();
                t.packHash = pack_hash(whole.data() + off, whole.size() - off,
                                       0x00, rd16(d + 8), rd16(d + 10), memBw, t.direct);
                t.packBits = (u32)rd16(d + 8) << 6 | (u32)rd16(d + 10) << 10;
                t.packHashed = true;
            }
        } else if (pixels && t.psm == 0x1B) {
            // 8-bit indices in the high byte of 32-bit pixels: uploaded in
            // that format, so the file holds them in plain row order.
            size_t count = (size_t)t.width * t.height;
            if (pixels + count <= &blob[0] + blob.size())
                t.indices.assign(pixels, pixels + count);
        } else if (pixels && t.psm == 0x13 && uploadW && uploadW * rd16(d + 0x12) == pixSize
                   && pixels + pixSize <= &blob[0] + blob.size()) {
            // Uploaded as it is: a rectangle of 8-bit pixels in row order.
            const u32 uploadH = rd16(d + 0x12);
            t.indices.assign((size_t)t.width * t.height, 0);
            for (u32 y = 0; y < uploadH && y < (u32)t.height; y++)
                memcpy(&t.indices[(size_t)y * t.width], pixels + (size_t)y * uploadW,
                       uploadW < (u32)t.width ? uploadW : (u32)t.width);
        } else if (pixels && pixels + pixSize <= &blob[0] + blob.size() && uploadBw) {
            std::vector<u8> whole = gs_memory_from_ct32(pixels, pixSize, memBw, uploadW ? uploadW : (u32)t.width / 2);
            const size_t off = memStart < whole.size() ? memStart : whole.size();
            const u8* mem = whole.data() + off;
            const size_t memSize = whole.size() - off;
            t.indices.resize((size_t)t.width * t.height);
            // 8-bit: 128×64 pages, 16×16 blocks (same block order as
            // 32-bit); 4-bit: 128×128 pages, 32×16 blocks, in nibbles.
            decode_indices(mem, memSize, t.psm, t.width, t.height, readPpr,
                           t.indices.data());
            if (texture_pack::active()) {
                t.packHash = pack_hash(mem, memSize, t.psm, rd16(d + 8), rd16(d + 10), readPpr, t.indices);
                t.packBits = (u32)t.psm | (u32)rd16(d + 8) << 6 | (u32)rd16(d + 10) << 10;
                t.packHashed = true;
            }
        } else if (pixels && t.psm == 0x13 && pixSize >= (u32)(t.width * t.height)) {
            t.indices.assign(pixels, pixels + (size_t)t.width * t.height);
        }

        prevPixels = pixels;
        prevSize = pixSize;
        prevBw = uploadBw;
        prevW = uploadW;
        prevMemBw = memBw;
        prevStart = memStart;
        textures.push_back(std::move(t));
        if (remaining < 2)
            break;
        base += 0x30;
    }
    return true;
}

u32 Sheet::texture_for(const Rect& rect) {
    if (rect.texture >= textures.size())
        return 0;
    Texture& t = textures[rect.texture];
    // (Cached by palette and by whether the texture pack is on, so that
    // switching it — F9 — finds both kinds ready.)
    const int packOn = texture_pack::enabled() ? 0x10000 : 0;
    if (!t.direct.empty()) {
        auto it = t.glTextures.find(packOn);
        if (it != t.glTextures.end())
            return it->second;
        if (t.packHashed)
            if (u32 tex = texture_pack::find(t.packHash, 0, t.packBits))
                return t.glTextures[packOn] = tex;
        const size_t pixels = (size_t)t.width * t.height, bytes = pixels * 4;
        if (tex_should_defer(pixels)) {
            PendingTex p;
            p.w = t.width; p.h = t.height; p.direct = true; p.data = t.direct;
            return t.glTextures[packOn] = defer_texture(std::move(p));
        }
        const double t0 = tex_now_ms();
        Expanded e = expand_direct(t.direct.data(), t.width, t.height);
        const u32 tex = hal::gs::create_texture((const u8*)e.rgba.data(),
                                                t.width, t.height, e.cls);
        const double ms = tex_now_ms() - t0;
        tex_budget_charge(pixels, bytes, ms);
        hal::gs::note_tex_expansion(bytes, ms, false);
        return t.glTextures[packOn] = tex;
    }
    if (t.indices.empty())
        return 0;

    const bool eightBit = t.psm == 0x13 || t.psm == 0x1B;
    const int clut = eightBit ? rect.clutOffset / 4 : rect.clutOffset;
    const int key = clut | packOn;
    auto it = t.glTextures.find(key);
    if (it != t.glTextures.end())
        return it->second;

    const size_t entries = eightBit ? 256 : 16;
    const size_t clutBytes = entries * 4;
    if ((size_t)(clut + 1) * clutBytes > t.clutRaw.size()) {
        fprintf(stderr, "[sprites] palette %d out of range\n", clut);
        return t.glTextures[key] = 0;
    }
    u8 palette[256][4];
    const u8* raw = &t.clutRaw[(size_t)clut * clutBytes];
    for (size_t i = 0; i < entries; i++) {
        // 8-bit palettes use the GS CSM1 order: entries 8–15 and 16–23 of
        // every 32 are swapped.
        size_t src = i;
        if (eightBit) {
            if ((i & 0x18) == 0x08) src = i + 8;
            else if ((i & 0x18) == 0x10) src = i - 8;
        }
        memcpy(palette[i], raw + src * 4, 4);
    }
    // A texture pack's replacement: named by the palette as the GS holds it
    // (index order, its own alpha).
    if (t.packHashed && t.psm != 0x1B)
        if (u32 tex = texture_pack::find(t.packHash, texture_pack::hash(palette, entries * 4), t.packBits)) {
            // A cut-out in the game is one in the pack too.
            bool used[256] = {}, clear = false, opaque = false, between = false;
            for (u8 i : t.indices) used[i & (entries - 1)] = true;
            for (size_t i = 0; i < entries; i++)
                if (used[i]) {
                    clear |= palette[i][3] == 0;
                    opaque |= palette[i][3] >= 0x80;
                    between |= palette[i][3] != 0 && palette[i][3] < 0x80;
                }
            hal::gs::set_cutout(tex, clear && opaque && !between);
            return t.glTextures[key] = tex;
        }
    // Final RGBA palette as a u32 LUT (alpha scaled through the table:
    // GS alpha 0x80 is opaque).  Expansion is one LUT load + u32 store
    // per texel, and the alpha class comes from palette + used indices
    // (expand_indexed), so create_texture does not rescan the pixels.
    const u8* scale = alpha_scale_table();
    u32 palette32[256];
    for (size_t i = 0; i < entries; i++) {
        const u8 px[4] = {palette[i][0], palette[i][1], palette[i][2],
                          scale[palette[i][3]]};
        memcpy(&palette32[i], px, 4);
    }
    const size_t pixels = (size_t)t.width * t.height, bytes = pixels * 4;
    if (tex_should_defer(pixels)) {
        PendingTex p;
        p.w = t.width; p.h = t.height; p.data = t.indices; p.entries = entries;
        memcpy(p.palette, palette32, entries * sizeof(u32));
        return t.glTextures[key] = defer_texture(std::move(p));
    }
    const double t0 = tex_now_ms();
    Expanded e = expand_indexed(t.indices.data(), t.indices.size(), palette32,
                                entries, t.width, t.height);
    const u32 tex = hal::gs::create_texture((const u8*)e.rgba.data(),
                                            t.width, t.height, e.cls);
    const double ms = tex_now_ms() - t0;
    tex_budget_charge(pixels, bytes, ms);
    hal::gs::note_tex_expansion(bytes, ms, false);
    t.glTextures[key] = tex;
    return tex;
}

void Sheet::release() {
    generation++;
    for (Texture& t : textures) {
        for (auto& [clut, tex] : t.glTextures)
            if (tex && !texture_pack::owns(tex)) hal::gs::destroy_texture(tex);
        t.glTextures.clear();
    }
}

}  // namespace sprites
