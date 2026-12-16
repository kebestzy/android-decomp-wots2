// Host test for Beta 4 archive decompression
// (decomp_wots2/include/native/decompress.h) against the old
// per-byte reference implementations copied below.
// Build: g++ -std=c++17 -I decomp_wots2/include tools/test_decompress.cpp -o /tmp/test_decompress
#include "native/decompress.h"
#include <cstdio>
#include <random>
#include <vector>
static int failures = 0;
#define CHECK(cond, name) do { if (!(cond)) { printf("FAIL %s\n", name); failures++; } else printf("ok   %s\n", name); } while (0)
using namespace archive_decompress;
// Old reference (pre-Beta-4 archive.cpp), verbatim semantics.
static void lzss_ref(const std::vector<u8>& src, std::vector<u8>& out, u32 size) {
    u8 window[4096] = {}; u32 wpos = 0xFEE, ip = 0, flags = 0;
    out.clear(); out.reserve(size);
    while (out.size() < size) {
        flags >>= 1;
        if (!(flags & 0x100)) { if (ip >= src.size()) break; flags = src[ip++] | 0xFF00; }
        if (flags & 1) {
            if (ip >= src.size()) break;
            u8 c = src[ip++]; out.push_back(c); window[wpos] = c; wpos = (wpos + 1) & 0xFFF;
        } else {
            if (ip + 1 >= src.size()) break;
            u8 lo = src[ip], hi = src[ip + 1]; ip += 2;
            u32 pos = lo | ((hi & 0xF0) << 4); u32 len = (hi & 0x0F) + 3;
            for (u32 i = 0; i < len; i++) {
                u8 c = window[(pos + i) & 0xFFF]; out.push_back(c);
                window[wpos] = c; wpos = (wpos + 1) & 0xFFF;
            }
        }
    }
    out.resize(size);
}
static bool lzo_ref(const std::vector<u8>& src, std::vector<u8>& out, u32 size) {
    out.clear(); out.reserve(size + 16);
    size_t ip = 0; const size_t n = src.size();
    auto copy_match = [&](size_t dist, size_t len) {
        if (dist == 0 || dist > out.size()) return false;
        size_t start = out.size() - dist;
        for (size_t i = 0; i < len; i++) out.push_back(out[start + i]);
        return true;
    };
    auto literals = [&](size_t count) {
        if (ip + count > n) return false;
        out.insert(out.end(), src.begin() + ip, src.begin() + ip + count);
        ip += count; return true;
    };
    auto extended = [&](size_t t, size_t base) {
        while (ip < n && src[ip] == 0) { t += 255; ip++; }
        t += base + src[ip++]; return t;
    };
    enum State { Start, FirstLiteralRun, Match, MatchDone, MatchNext } state = Start;
    size_t t = src[ip];
    if (t > 17) { ip++; t -= 17; if (t < 4) state = MatchNext;
        else { if (!literals(t)) return false; state = FirstLiteralRun; } }
    for (;;) {
        if (ip >= n) return false;
        switch (state) {
        case Start: t = src[ip++]; if (t >= 16) { state = Match; break; }
            if (t == 0) t = extended(t, 15);
            if (!literals(t + 3)) return false; state = FirstLiteralRun; break;
        case FirstLiteralRun: t = src[ip++]; if (t >= 16) { state = Match; break; }
            if (!copy_match(1 + 0x800 + (t >> 2) + ((size_t)src[ip] << 2), 3)) return false;
            ip++; state = MatchDone; break;
        case Match:
            if (t >= 64) { size_t dist = 1 + ((t >> 2) & 7) + ((size_t)src[ip++] << 3);
                if (!copy_match(dist, (t >> 5) - 1 + 2)) return false; }
            else if (t >= 32) { t &= 31; if (t == 0) t = extended(t, 31);
                size_t dist = 1 + (src[ip] >> 2) + ((size_t)src[ip + 1] << 6); ip += 2;
                if (!copy_match(dist, t + 2)) return false; }
            else if (t >= 16) { size_t dist = (t & 8) << 11; t &= 7;
                if (t == 0) t = extended(t, 7);
                dist += (src[ip] >> 2) + ((size_t)src[ip + 1] << 6); ip += 2;
                if (dist == 0) return out.size() == size;
                if (!copy_match(dist + 0x4000, t + 2)) return false; }
            else { size_t dist = 1 + (t >> 2) + ((size_t)src[ip++] << 2);
                if (!copy_match(dist, 2)) return false; }
            state = MatchDone; break;
        case MatchDone: t = src[ip - 2] & 3; state = t ? MatchNext : Start; break;
        case MatchNext: if (!literals(t)) return false; t = src[ip++]; state = Match; break;
        }
    }
}
// Literal-only LZSS compressor (flag byte 0xFF per 8 literals).
static std::vector<u8> lzss_literals(const std::vector<u8>& data) {
    std::vector<u8> s;
    for (size_t i = 0; i < data.size(); i += 8) {
        s.push_back(0xFF);
        for (size_t j = i; j < data.size() && j < i + 8; j++) s.push_back(data[j]);
    }
    return s;
}
int main() {
    std::mt19937 rng(12345);
    // LZSS valid literal stream round-trips and matches reference.
    {
        std::vector<u8> data(100000);
        for (auto& b : data) b = (u8)rng();
        auto stream = lzss_literals(data);
        std::vector<u8> a, b;
        lzss(stream, a, (u32)data.size()); lzss_ref(stream, b, (u32)data.size());
        CHECK(a == data && a == b, "LZSS literal 100KB round-trip = reference");
    }
    // LZSS match stream: flag 0, match at window pos 0xFEE len 18, etc.
    {
        std::vector<u8> stream = {0x01, 'A', 0xEE, 0xFF, 0xEE, 0x0F};
        std::vector<u8> a, b;
        lzss(stream, a, 40); lzss_ref(stream, b, 40);
        CHECK(a == b && a[0] == 'A' && a[1] == 'A', "LZSS match overlap = reference");
    }
    // LZSS truncated stream zero-pads like reference.
    {
        std::vector<u8> stream = {0xFF, 1, 2, 3};
        std::vector<u8> a, b;
        lzss(stream, a, 64); lzss_ref(stream, b, 64);
        CHECK(a == b && a.size() == 64, "LZSS truncated zero-pad = reference");
    }
    // LZO literal stream + EOS.
    {
        std::vector<u8> data(20);
        for (int i = 0; i < 20; i++) data[i] = (u8)(i * 7 + 1);
        std::vector<u8> stream; stream.push_back(17 + 20);
        stream.insert(stream.end(), data.begin(), data.end());
        stream.push_back(17); stream.push_back(0); stream.push_back(0);
        std::vector<u8> a, b;
        bool oka = lzo1x(stream, a, 20), okb = lzo_ref(stream, b, 20);
        CHECK(oka && okb && a == data && a == b, "LZO literal+EOS = reference");
    }
    // Fuzz: random streams, both must agree (success+bytes, or failure).
    {
        int agree = 0, total = 0;
        for (int trial = 0; trial < 4000; trial++) {
            size_t n = 1 + rng() % 200;
            std::vector<u8> stream(n);
            for (auto& b : stream) b = (u8)rng();
            u32 size = rng() % 500;
            std::vector<u8> a, b;
            bool oka = lzo1x(stream, a, size), okb = lzo_ref(stream, b, size);
            total++;
            if (oka == okb && (!oka || a == b)) agree++;
            std::vector<u8> c, d;
            lzss(stream, c, size); lzss_ref(stream, d, size);
            if (c == d) agree++; total++;
        }
        CHECK(agree == total, "fuzz 4000 stream acak LZSS+LZO = reference");
        printf("fuzz agree %d/%d\n", agree, total);
    }
    printf(failures ? "RESULT: %d FAILURES\n" : "RESULT: ALL PASS\n", failures);
    return failures ? 1 : 0;
}
