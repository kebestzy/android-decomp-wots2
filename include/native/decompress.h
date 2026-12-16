#pragma once
#include "hal/ps2_types.h"
#include <cstring>
#include <vector>

// Archive decompression (Beta 4: moved out of archive.cpp so it can
// be host-tested, and rewritten from per-byte push_back to
// pre-sized indexed writes -- the old form ran inside whichever
// logic frame first asked for a file, untimed and unbudgeted, on
// every map transition).  Byte-identical output for every stream
// the old code accepted; invalid streams still fail (LZO) or
// zero-pad to the declared size (LZSS), exactly as before.
namespace archive_decompress {

// 0x1420B0: Okumura LZSS, 4 KB zero-filled window, write position 0xFEE.
inline void lzss(const std::vector<u8>& src, std::vector<u8>& out, u32 size) {
    u8 window[4096] = {};
    u32 wpos = 0xFEE, ip = 0, flags = 0;
    out.assign(size, 0);
    u32 op = 0;
    while (op < size) {
        flags >>= 1;
        if (!(flags & 0x100)) {
            if (ip >= src.size()) break;
            flags = src[ip++] | 0xFF00;
        }
        if (flags & 1) {
            if (ip >= src.size()) break;
            u8 c = src[ip++];
            out[op++] = c;
            window[wpos] = c;
            wpos = (wpos + 1) & 0xFFF;
        } else {
            if (ip + 1 >= src.size()) break;
            u8 lo = src[ip], hi = src[ip + 1];
            ip += 2;
            u32 pos = lo | ((hi & 0xF0) << 4);
            u32 len = (hi & 0x0F) + 3;
            for (u32 i = 0; i < len && op < size; i++) {
                u8 c = window[(pos + i) & 0xFFF];
                out[op++] = c;
                window[wpos] = c;
                wpos = (wpos + 1) & 0xFFF;
            }
        }
    }
}

// 0x142430: LZO1X.
inline bool lzo1x(const std::vector<u8>& src, std::vector<u8>& out, u32 size) {
    out.assign(size, 0);
    size_t op = 0;
    size_t ip = 0;
    const size_t n = src.size();
    if (n == 0)
        return size == 0;

    auto copy_match = [&](size_t dist, size_t len) {
        if (dist == 0 || dist > op || op + len > size)
            return false;
        size_t start = op - dist;
        // Overlapping matches repeat with period dist; a byte loop
        // is the semantics, memcpy only when it cannot overlap.
        if (dist >= len)
            memcpy(&out[op], &out[start], len);
        else
            for (size_t i = 0; i < len; i++)
                out[op + i] = out[start + i];
        op += len;
        return true;
    };
    auto literals = [&](size_t count) {
        if (ip + count > n || op + count > size)
            return false;
        memcpy(&out[op], &src[ip], count);
        ip += count;
        op += count;
        return true;
    };
    auto extended = [&](size_t t, size_t base) {
        while (ip < n && src[ip] == 0) { t += 255; ip++; }
        t += base + src[ip++];
        return t;
    };

    enum State { Start, FirstLiteralRun, Match, MatchDone, MatchNext } state = Start;
    size_t t = src[ip];
    if (t > 17) {
        ip++;
        t -= 17;
        if (t < 4) {
            state = MatchNext;
        } else {
            if (!literals(t)) return false;
            state = FirstLiteralRun;
        }
    }

    for (;;) {
        if (ip >= n)
            return false;
        switch (state) {
        case Start:
            t = src[ip++];
            if (t >= 16) { state = Match; break; }
            if (t == 0) t = extended(t, 15);
            if (!literals(t + 3)) return false;
            state = FirstLiteralRun;
            break;

        case FirstLiteralRun:
            t = src[ip++];
            if (t >= 16) { state = Match; break; }
            if (!copy_match(1 + 0x800 + (t >> 2) + ((size_t)src[ip] << 2), 3)) return false;
            ip++;
            state = MatchDone;
            break;

        case Match:
            if (t >= 64) {
                size_t dist = 1 + ((t >> 2) & 7) + ((size_t)src[ip++] << 3);
                if (!copy_match(dist, (t >> 5) - 1 + 2)) return false;
            } else if (t >= 32) {
                t &= 31;
                if (t == 0) t = extended(t, 31);
                size_t dist = 1 + (src[ip] >> 2) + ((size_t)src[ip + 1] << 6);
                ip += 2;
                if (!copy_match(dist, t + 2)) return false;
            } else if (t >= 16) {
                size_t dist = (t & 8) << 11;
                t &= 7;
                if (t == 0) t = extended(t, 7);
                dist += (src[ip] >> 2) + ((size_t)src[ip + 1] << 6);
                ip += 2;
                if (dist == 0)                       // end-of-stream marker
                    return op == size;
                if (!copy_match(dist + 0x4000, t + 2)) return false;
            } else {
                size_t dist = 1 + (t >> 2) + ((size_t)src[ip++] << 2);
                if (!copy_match(dist, 2)) return false;
            }
            state = MatchDone;
            break;

        case MatchDone:
            t = src[ip - 2] & 3;
            state = t ? MatchNext : Start;
            break;

        case MatchNext:
            if (!literals(t)) return false;
            t = src[ip++];
            state = Match;
            break;
        }
    }
}

}  // namespace archive_decompress
