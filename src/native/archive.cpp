#include "native/archive.h"
#include "native/decompress.h"
#include "native/guest.h"
#include "hal/gs.h"

#include <chrono>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <list>
#include <mutex>
#include <unordered_map>

namespace {

struct Entry { u32 hash, offset, size, flags, storedEnd, nameLen; };

FILE* g_file = nullptr;
u32 g_dataStart = 0;
std::vector<Entry> g_entries;
std::string g_prefix = "Us/";

constexpr u32 kPathTable = 0x2D1AF0;
constexpr u32 kPathCount = 141;

u32 be32(const u8* p) { return (u32)p[0] << 24 | (u32)p[1] << 16 | (u32)p[2] << 8 | p[3]; }

// 0x141530: uppercase, '/' -> '\\', h = c + h * 19 with signed chars.
u32 name_hash(const std::string& path) {
    u32 h = 0;
    for (char raw : path) {
        char c = (char)toupper((unsigned char)raw);
        if (c == '/')
            c = '\\';
        h = (u32)(s32)(signed char)c + h * 19;
    }
    return h;
}

bool starts_with_nocase(const std::string& s, const char* prefix) {
    size_t n = strlen(prefix);
    if (s.size() < n)
        return false;
    for (size_t i = 0; i < n; i++)
        if (toupper((unsigned char)s[i]) != toupper((unsigned char)prefix[i]))
            return false;
    return true;
}

}  // namespace

namespace archive {

bool open(const char* volume_path) {
    g_file = fopen(volume_path, "rb");
    if (!g_file) {
        fprintf(stderr, "[archive] cannot open %s\n", volume_path);
        return false;
    }
    u8 header[20];
    if (fread(header, 1, 20, g_file) != 20 || memcmp(header, "\xFA\xDE\xBA\xBE", 4) != 0) {
        fprintf(stderr, "[archive] %s is not a FADEBABE archive\n", volume_path);
        return false;
    }
    u32 count = be32(header + 4);
    g_dataStart = be32(header + 12);
    std::vector<u8> raw(count * 24);
    if (fread(raw.data(), 1, raw.size(), g_file) != raw.size())
        return false;
    g_entries.resize(count);
    for (u32 i = 0; i < count; i++) {
        const u8* p = &raw[i * 24];
        g_entries[i] = {be32(p), be32(p + 4), be32(p + 8), be32(p + 12), be32(p + 16), be32(p + 20)};
    }
    printf("[archive] %u entries\n", count);
    return true;
}

void set_prefix(const char* prefix) { g_prefix = prefix; }

static std::vector<std::string> g_overlays;
void add_overlay(const char* dir) {
    for (const std::string& d : g_overlays)
        if (d == dir)
            return;
    g_overlays.push_back(dir);
}

std::string full_path(const std::string& path) {
    std::string full = path;
    if (!starts_with_nocase(full, "Common/") && !starts_with_nocase(full, g_prefix.c_str()))
        full = g_prefix + full;
    for (char& c : full)
        if (c == '\\') c = '/';
    return full;
}

static std::string with_prefix(const std::string& path) {
    std::string full = path;
    if (!starts_with_nocase(full, "Common/") && !starts_with_nocase(full, g_prefix.c_str()))
        full = g_prefix + full;
    return full;
}

static bool read_overlays(const std::string& full, std::vector<u8>& out) {
    for (auto dir = g_overlays.rbegin(); dir != g_overlays.rend(); ++dir) {
        std::string name = full, low;
        for (char& c : name)
            if (c == '\\') c = '/';
        for (char c : name) low += (char)tolower((unsigned char)c);
        for (const std::string& tried : {*dir + "/" + name, *dir + "/" + low})
            if (FILE* f = fopen(tried.c_str(), "rb")) {
                fseek(f, 0, SEEK_END);
                const long size = ftell(f);
                fseek(f, 0, SEEK_SET);
                out.resize(size > 0 ? (size_t)size : 0);
                const bool ok = fread(out.data(), 1, out.size(), f) == out.size();
                fclose(f);
                if (ok)
                    return true;
            }
    }
    return false;
}

bool read_overlay(const std::string& path, std::vector<u8>& out) {
    return read_overlays(with_prefix(path), out);
}

bool read(const std::string& path, std::vector<u8>& out) {
    // Beta 4: every read is timed into [stats]/[stall] (arc=), and
    // decompressed files are kept in a small LRU cache.  The Beta 3
    // stall windows (10, across 6 maps) had texMs far below ftMax
    // and logic averages that only make sense with seconds of
    // synchronous work in a few frames; archive reads (scripts,
    // placement, sprite sheets, motions -- decompressed from
    // scratch on every ask, per-byte before Beta 4) were the one
    // load path with no timer and no cache at all.  Files in
    // VOLUME.DAT never change, so a cached copy is the same bytes;
    // overlay (mod) files still win and are never cached.
    // Kill switch: WOTS2_NO_ARCHIVE_CACHE.
    static std::mutex mutex;   // shared FILE* + cache (chara workers)
    std::lock_guard<std::mutex> lock(mutex);
    const auto t0 = std::chrono::steady_clock::now();
    const auto done = [&](bool ok, bool hit) {
        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - t0).count();
        hal::gs::note_archive(ok ? out.size() : 0, ms, hit);
        return ok;
    };
    const std::string full = with_prefix(path);
    if (read_overlays(full, out))
        return done(true, false);

    static const bool cacheOn = getenv("WOTS2_NO_ARCHIVE_CACHE") == nullptr;
    struct Cached { std::vector<u8> data; std::list<std::string>::iterator lru; };
    static std::unordered_map<std::string, Cached> cache;
    static std::list<std::string> lru;   // oldest first
    static size_t cacheBytes = 0;
    constexpr size_t kCacheMaxBytes = 80u << 20;  // Beta 6: 48->80MB
    constexpr size_t kCacheMaxEntry = 12u << 20;  // Beta 6: 8->12MB
    if (cacheOn) {
        auto it = cache.find(full);
        if (it != cache.end()) {
            lru.erase(it->second.lru);
            lru.push_back(full);
            it->second.lru = std::prev(lru.end());
            out = it->second.data;
            return done(true, true);
        }
    }

    u32 hash = name_hash(full);
    const Entry* e = nullptr;
    for (const Entry& cand : g_entries)
        if (cand.hash == hash) { e = &cand; break; }
    if (!e || !g_file) {
        fprintf(stderr, "[archive] not found: %s\n", full.c_str());
        return done(false, false);
    }

    std::vector<u8> stored(e->storedEnd - e->offset);
    fseek(g_file, (long)g_dataStart + e->offset, SEEK_SET);
    if (fread(stored.data(), 1, stored.size(), g_file) != stored.size())
        return done(false, false);

    if (e->flags & 2) {
        if (!archive_decompress::lzo1x(stored, out, e->size)) {
            fprintf(stderr, "[archive] LZO error in %s\n", full.c_str());
            return done(false, false);
        }
    } else if (e->flags & 4) {
        archive_decompress::lzss(stored, out, e->size);
    } else {
        stored.resize(e->size);
        out.swap(stored);
    }
    if (cacheOn && out.size() <= kCacheMaxEntry) {
        Cached c;
        c.data = out;
        lru.push_back(full);
        c.lru = std::prev(lru.end());
        cacheBytes += c.data.size();
        cache.emplace(full, std::move(c));
        while (cacheBytes > kCacheMaxBytes && lru.size() > 1) {
            auto victim = cache.find(lru.front());
            if (victim == cache.end()) { lru.pop_front(); continue; }
            cacheBytes -= victim->second.data.size();
            cache.erase(victim);
            lru.pop_front();
        }
    }
    return done(true, false);
}

const char* asset_path(u32 id) {
    if (id >= kPathCount)
        return nullptr;
    return guest::ptr<const char>(guest::ptr<u32>(kPathTable)[id]);
}

bool read_asset(u32 id, std::vector<u8>& out) {
    const char* path = asset_path(id);
    if (!path) {
        fprintf(stderr, "[archive] bad asset id %#x\n", id);
        return false;
    }
    return read(path, out);
}

}  // namespace archive
