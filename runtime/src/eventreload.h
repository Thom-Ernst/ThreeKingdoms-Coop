#pragma once
// ThreeKingdoms-Coop#1: the 3rd/4th human's event state survives a reload. Pure bookkeeping, no
// engine access, so the offline test compiles exactly this. eventreload.cpp owns the hooks.
//
// The engine saves the event log verbatim but keeps READ/DISMISSED and a collection cursor for two
// humans only. Everything seats 2+ have (eventcursor's side cursor, eventdismiss's table) lives
// in the DLL. A manual battle is a full save and reload, so without this, every battle and every
// load cleared it and the whole retained log came back for the 3rd/4th player.
//
//   * Saver FUN_1414DBB10 runs -> snapshot seats 2+, keyed by faction ID (the pointers change on
//     load) and by a hash of the log words it is about to write.
//   * Loader FUN_14147C9B0 returns -> hash what it restored. If a snapshot has the same words, the
//     same save is being reloaded in this process (the battle round trip): restore it. Otherwise
//     (a save from disk) fall back: seats 2+ treat everything before the current turn as seen.
//
// ★ The words, not the generation, prove which save this is. The loader reads `+0x260` back from
// the stream (0x14147D51A), so it overwrites the increment a definition remap makes. A remap
// rewrites log words, though, so it changes the hash, and the stale snapshot is not used.
#include <cstdint>
#include <cstddef>
#include "eventdismiss.h"

namespace eventreload {

// The log is chunked: `mgr+0x20/+0x24/+0x28` is a {cap, count, data} vector of chunk pointers,
// 0x7F8 u16 words each, and `+0x30` is how many words the LAST chunk holds (FUN_14149F970, the
// erase, loops chunks until the index reaches `+0x24`). Length = (count - 1) * 0x7F8 + fill.
// ★ Measured live 2026-11-30 on test-host: cap=4 count=3 fill=0x62E. Reading `+0x24` as the last
// INDEX instead (the first version of this file) overcounted by a chunk and hashed past the vector.
// ⚠ `+0x30` alone is NOT the length. Before this file, eventcursor bounded the cursor with it,
// so a 3rd human's cursor past 2040 words read as out of range and was reset to 0: a rescan of
// the whole log on every collection, late in every campaign.
constexpr uint32_t kChunkWords = 0x7F8;
constexpr uint32_t kMaxWords = 0x7F8u * 4096u;   // ~8.3M words; past it the layout is not a log
inline bool logWords(uint32_t chunks, uint32_t lastFill, uint32_t& out)
{
    if (lastFill > kChunkWords || chunks > kMaxWords / kChunkWords) return false;
    if (chunks == 0) { out = 0; return lastFill == 0; }   // no chunk cannot hold words
    out = (chunks - 1) * kChunkWords + lastFill;
    return true;
}

// A watermark (cursor or floor) into the log after FUN_14149F970 removes [start, start+len) and
// shifts everything after it down. Inside the removed run it lands on `start`, where the next
// surviving event now sits.
inline uint32_t afterErase(uint32_t v, uint32_t start, uint32_t len)
{
    const uint64_t end = uint64_t(start) + len;
    if (uint64_t(v) >= end) return v - len;
    if (v > start) return start;
    return v;
}

// FNV-1a 64 over the log words. Only equality against a snapshot matters.
struct Hash {
    uint64_t h = 1469598103934665603ull;
    void add(const void* p, size_t n) {
        const uint8_t* b = (const uint8_t*)p;
        for (size_t i = 0; i < n; ++i) { h ^= b[i]; h *= 1099511628211ull; }
    }
};

constexpr uint32_t kSeatsMax = 4;   // eventcursor's CURSOR_SLOTS_MAX
constexpr uint32_t kFirstSideSeat = 2;

// One 3rd/4th human, by faction ID (`faction+8`, what HUMAN_FACTIONS itself saves).
struct Seat {
    uint32_t id = 0;
    bool hasCursor = false, hasFloor = false;
    uint32_t cursor = 0, floor = 0;
};
struct Mark { uint32_t id; uint32_t index; uint32_t flags; };

struct Snapshot {
    bool used = false;
    uint64_t hash = 0;
    uint32_t words = 0;      // the log length the hash covers
    uint32_t seats = 0;
    Seat seat[kSeatsMax] = {};
    size_t marks = 0;
    Mark mark[eventdismiss::maxEntries] = {};

    Seat* seatFor(uint32_t id) {
        for (uint32_t i = 0; i < seats; ++i) if (seat[i].id == id) return &seat[i];
        if (seats >= kSeatsMax || !id) return nullptr;
        seat[seats] = Seat{};
        seat[seats].id = id;
        return &seat[seats++];
    }
    void clear() { used = false; hash = 0; words = 0; seats = 0; marks = 0; }
};

// The saves of one process: a battle save, the autosave before it. Two is enough to tell a reload
// of the battle save apart from the autosave; matched by content, so the order does not matter.
constexpr size_t kRing = 2;
struct Ring {
    Snapshot slot[kRing];
    size_t next = 0;
    // Where a new snapshot goes: over one with the same content, else the oldest.
    Snapshot& claim(uint64_t hash, uint32_t words) {
        for (auto& s : slot) if (s.used && s.hash == hash && s.words == words) { s.clear(); return s; }
        Snapshot& s = slot[next];
        next = (next + 1) % kRing;
        s.clear();
        return s;
    }
    const Snapshot* find(uint64_t hash, uint32_t words) const {
        for (auto& s : slot) if (s.used && s.hash == hash && s.words == words) return &s;
        return nullptr;
    }
    void reset() { for (auto& s : slot) s.clear(); next = 0; }
};

// What the loader leaves for the first campaign-thread hook to apply to the live manager.
struct Pending {
    bool armed = false;
    bool fromSnapshot = false;
    uint64_t hash = 0;       // of the first `words` words the loader restored
    uint32_t words = 0;
    Snapshot snap;           // a copy: the ring may be overwritten by an autosave before it applies
};

}
