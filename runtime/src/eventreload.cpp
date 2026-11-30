// eventreload.cpp — ThreeKingdoms-Coop#1: the 3rd/4th human's event state survives a reload.
//
// ============================================================================================
// THE BUG
//
// A manual battle is a full save and reload. The four-human log tw3k_coop_test-host_20261008-200406
// shows it twice: CCQ_PENDING_BATTLE_PLAYER_READY_TO_SAVE_GAME on every seat, the event manager
// destroyed, the battle, HUMAN_FACTIONS LOAD with NEW faction pointers, a fresh manager. The engine
// saves the event log verbatim but READ/DISMISSED and the collection cursor only for two humans, so
// everything seats 2+ had was in the DLL (eventcursor's side cursor, eventdismiss's table) and the
// lifetime hooks cleared it. After every battle and every load the 3rd/4th player collected the
// whole retained log again with nothing marked: "after every manual battle, all the events from the
// previous turns reappear".
//
// ============================================================================================
// THE FIX — two prologue hooks and a deferred apply
//
//   FUN_1414DBB10  the saver    before it writes, snapshot seats 2+ by faction ID with a hash of
//                               the log words it is about to write.
//   FUN_14147C9B0  the loader   after it returns, hash the words it restored. A snapshot with the
//                               same words means this process is reloading its own save (the
//                               battle round trip): arm a RESTORE. Otherwise (a save from disk,
//                               tester's decision 2026-11-30: no new save storage) arm a FLOOR: seats
//                               2+ treat everything before the current turn as seen. Entries that
//                               still require a response are never hidden by it (eventdismiss).
//   eventReloadPoll             the next campaign-thread hook on the LIVE manager (collection,
//                               cursor write, read/dismiss handler) applies what is armed, after the
//                               lifetime resets have run and before anything reads the tables.
//
// ★ Not lockstep state, same as both tables it fills: only the local feed and the UI leaves read it.
// ★ The words, not the generation, identify the save. The loader reads +0x260 back from the stream
//   (0x14147D51A) and so overwrites a definition remap's increment; a remap rewrites words.
// ============================================================================================

#include "tw3k.h"
#include "offsets.h"
#include "eventreload.h"
#include <atomic>
#include <stdlib.h>   // qsort. Not <algorithm> or <cstdlib>: both drag in <math.h>, and the audit
                      // of release log formats reads its `logf(float)` as a non-literal log call.

// FUN_1414DBB10(mgr, stream). 15 bytes, 6 whole instructions, none relative.
//   48 89 5C 24 10  MOV [RSP+0x10],RBX     48 89 4C 24 08  MOV [RSP+8],RCX
//   55 PUSH RBP    56 PUSH RSI    57 PUSH RDI    41 54 PUSH R12
static constexpr uintptr_t RVA_EVENT_SAVER = 0x014DBB10;
static const uint8_t EXPECT_EVENT_SAVER[] = {
    0x48,0x89,0x5C,0x24,0x10, 0x48,0x89,0x4C,0x24,0x08, 0x55, 0x56, 0x57, 0x41,0x54
};
// FUN_14147C9B0(mgr, owner, stream) -> mgr. 15 bytes: the three argument spills, none relative.
//   4C 89 44 24 18  MOV [RSP+0x18],R8      48 89 54 24 10  MOV [RSP+0x10],RDX
//   48 89 4C 24 08  MOV [RSP+8],RCX
static constexpr uintptr_t RVA_EVENT_LOADER = 0x0147C9B0;
static const uint8_t EXPECT_EVENT_LOADER[] = {
    0x4C,0x89,0x44,0x24,0x18, 0x48,0x89,0x54,0x24,0x10, 0x48,0x89,0x4C,0x24,0x08
};
static constexpr size_t OFF_EVMGR_CHUNKS = 0x28;   // -> u16* per 0x7F8-word chunk
static constexpr size_t OFF_FACTION_ID = 0x08;     // what HUMAN_FACTIONS saves

using SaverFn  = void (*)(uintptr_t mgr, uintptr_t stream);
using LoaderFn = uintptr_t (*)(uintptr_t mgr, uintptr_t owner, uintptr_t stream, uintptr_t r9);
static Detour g_saverDetour, g_loaderDetour;
static SaverFn  g_origSaver = nullptr;
static LoaderFn g_origLoader = nullptr;

static SRWLOCK g_lock = SRWLOCK_INIT;
static eventreload::Ring g_ring;
static eventreload::Pending g_pending;
static std::atomic<bool> g_armed{false};     // the poll's lock-free early out
static std::atomic<bool> g_enabled{false};
static long g_snapshots = 0, g_snapEmpty = 0, g_snapFailed = 0;
static long g_armedRestore = 0, g_armedFloor = 0;
static long g_restored = 0, g_floored = 0, g_prefixMismatch = 0, g_noSideSeats = 0;
static long g_marksRestored = 0, g_marksDropped = 0;

static bool factionId(uintptr_t faction, uint32_t& id) { return readAt(faction + OFF_FACTION_ID, id) && id; }

// FNV over the first `words` words of the log, chunk by chunk.
static bool hashLog(uintptr_t mgr, uint32_t words, uint64_t& out)
{
    uintptr_t chunks = 0;
    if (!readAt(mgr + OFF_EVMGR_CHUNKS, chunks) || !chunks) return false;
    eventreload::Hash h;
    uint16_t buf[eventreload::kChunkWords];
    uint32_t done = 0;
    for (uint32_t c = 0; done < words; ++c) {
        uintptr_t p = 0;
        if (!readAt(chunks + (uintptr_t)c * 8, p) || !p) return false;
        const uint32_t left = words - done;
        const uint32_t n = left < eventreload::kChunkWords ? left : eventreload::kChunkWords;
        if (!safeRead((void*)p, buf, (size_t)n * 2)) return false;
        h.add(buf, (size_t)n * 2);
        done += n;
    }
    out = h.h;
    return true;
}

// ------------------------------------------------------------------ the saver: snapshot

static eventdismiss::Entry g_exportBuf[eventdismiss::maxEntries];   // saver thread only

static void takeSnapshot(uintptr_t mgr)
{
    uintptr_t fac[eventreload::kSeatsMax] = {};
    uint32_t cur[eventreload::kSeatsMax] = {};
    eventdismiss::Floor floors[eventdismiss::maxFloors] = {};
    size_t nFloors = 0;
    const size_t nCursors = eventCursorExport(mgr, fac, cur, eventreload::kSeatsMax);
    const size_t nEntries = eventDismissExport(mgr, g_exportBuf, eventdismiss::maxEntries, floors, nFloors);
    if (nCursors == 0 && nEntries == 0 && nFloors == 0) { ++g_snapEmpty; return; }   // nothing for seats 2+

    uint32_t words = 0; uint64_t hash = 0;
    if (!eventLogWords(mgr, words) || !hashLog(mgr, words, hash)) { ++g_snapFailed; return; }

    AcquireSRWLockExclusive(&g_lock);
    eventreload::Snapshot& s = g_ring.claim(hash, words);
    s.hash = hash; s.words = words;
    uint32_t id = 0;
    for (size_t i = 0; i < nCursors; ++i)
        if (factionId(fac[i], id))
            if (auto* seat = s.seatFor(id)) { seat->hasCursor = true; seat->cursor = cur[i]; }
    for (size_t i = 0; i < nFloors; ++i)
        if (factionId(floors[i].faction, id))
            if (auto* seat = s.seatFor(id)) { seat->hasFloor = true; seat->floor = floors[i].index; }
    // The table is sorted by faction pointer, so consecutive entries share a faction; look its id up
    // once per run rather than once per entry.
    uintptr_t lastFaction = 0; uint32_t lastId = 0;
    for (size_t i = 0; i < nEntries; ++i) {
        if (g_exportBuf[i].faction != lastFaction) {
            lastFaction = g_exportBuf[i].faction;
            if (!factionId(lastFaction, lastId)) lastId = 0;
        }
        if (lastId) s.mark[s.marks++] = eventreload::Mark{ lastId, g_exportBuf[i].index, g_exportBuf[i].flags };
    }
    s.used = true;
    const size_t seats = s.seats, marks = s.marks;
    ReleaseSRWLockExclusive(&g_lock);
    ++g_snapshots;
    diagLogf("EVENT RELOAD: save snapshot #%ld, %u log words, hash %016llX: %zu seat(s) 2+, %zu mark(s)",
             g_snapshots, words, (unsigned long long)hash, seats, marks);
}

static void saverHook(uintptr_t mgr, uintptr_t stream)
{
    if (g_enabled.load(std::memory_order_relaxed) && mgr) takeSnapshot(mgr);
    g_origSaver(mgr, stream);
}

// ------------------------------------------------------------------ the loader: arm

static void armPending(uintptr_t mgr)
{
    uint32_t words = 0; uint64_t hash = 0;
    const bool hashed = eventLogWords(mgr, words) && hashLog(mgr, words, hash);
    AcquireSRWLockExclusive(&g_lock);
    g_pending.armed = true;
    g_pending.words = hashed ? words : 0;   // 0: no prefix to verify, so only the floor can apply
    g_pending.hash = hashed ? hash : 0;
    const eventreload::Snapshot* s = hashed ? g_ring.find(hash, words) : nullptr;
    g_pending.fromSnapshot = s != nullptr;
    if (s) g_pending.snap = *s; else g_pending.snap.clear();
    g_armed.store(true, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_lock);
    if (s) ++g_armedRestore; else ++g_armedFloor;
    diagLogf("EVENT RELOAD: load of %u log words, hash %016llX -> %s", words, (unsigned long long)hash,
             s ? "this process saved it: RESTORE armed" : "no matching save in this process: FLOOR armed");
}

static uintptr_t loaderHook(uintptr_t mgr, uintptr_t owner, uintptr_t stream, uintptr_t r9)
{
    const uintptr_t r = g_origLoader(mgr, owner, stream, r9);
    if (g_enabled.load(std::memory_order_relaxed) && mgr) armPending(mgr);
    return r;
}

// ------------------------------------------------------------------ the apply

struct SideSeat { uintptr_t faction; uint32_t id; };

// Registry seats 2+ of the live manager, by membership. The count may still be clamped to 2 here
// (the hold re-raises it later), so walk the array to the cap with the count hold's own test.
static size_t sideSeats(uintptr_t mgr, uintptr_t model, SideSeat* out)
{
    uint32_t cap = 0; uintptr_t data = 0;
    if (!readAt(mgr + OFF_EVMGR_HF_CAP, cap) || !readAt(mgr + OFF_EVMGR_HF_PTR, data) || !data) return 0;
    size_t n = 0;
    for (uint32_t i = 0; i < cap && i < eventreload::kSeatsMax; ++i) {
        uintptr_t fac = 0; uint32_t id = 0;
        if (!readAt(data + (uintptr_t)i * 8, fac) || !eventCursorIsHuman(model, fac)) break;
        if (i >= eventreload::kFirstSideSeat && factionId(fac, id)) out[n++] = SideSeat{ fac, id };
    }
    return n;
}

static eventdismiss::Entry g_adoptBuf[eventdismiss::maxEntries];   // under g_lock

static void applyPending(uintptr_t mgr, uintptr_t model)
{
    SideSeat seats[eventreload::kSeatsMax] = {};
    const size_t nSeats = sideSeats(mgr, model, seats);
    if (nSeats == 0) { ++g_noSideSeats; return; }   // two humans: nothing of ours to restore

    uint32_t words = 0;
    const bool haveWords = eventLogWords(mgr, words);
    bool prefixOk = false;
    if (g_pending.fromSnapshot && haveWords && g_pending.words && words >= g_pending.words) {
        uint64_t h = 0;
        prefixOk = hashLog(mgr, g_pending.words, h) && h == g_pending.hash;
    }
    if (g_pending.fromSnapshot && !prefixOk) ++g_prefixMismatch;

    uint32_t latest = 0;
    const bool haveLatest = eventLatestIndex(mgr, latest) && haveWords && latest <= words;
    eventdismiss::Floor floors[eventdismiss::maxFloors] = {};
    size_t nFloors = 0, nMarks = 0, dropped = 0;
    unsigned restoredSeats = 0, flooredSeats = 0;

    for (size_t i = 0; i < nSeats; ++i) {
        const eventreload::Seat* saved = nullptr;
        if (prefixOk)
            for (uint32_t k = 0; k < g_pending.snap.seats; ++k)
                if (g_pending.snap.seat[k].id == seats[i].id) saved = &g_pending.snap.seat[k];
        if (saved) {
            if (saved->hasCursor && saved->cursor <= words) eventCursorAdopt(mgr, seats[i].faction, saved->cursor);
            if (saved->hasFloor && saved->floor <= words && nFloors < eventdismiss::maxFloors)
                floors[nFloors++] = eventdismiss::Floor{ seats[i].faction, saved->floor };
            ++restoredSeats;
        } else if (haveLatest) {
            // Nothing saved for this seat in this process: everything before this turn is seen.
            eventCursorAdopt(mgr, seats[i].faction, latest);
            if (nFloors < eventdismiss::maxFloors) floors[nFloors++] = eventdismiss::Floor{ seats[i].faction, latest };
            ++flooredSeats;
        }
    }
    if (prefixOk) {
        for (size_t m = 0; m < g_pending.snap.marks; ++m) {
            const eventreload::Mark& mk = g_pending.snap.mark[m];
            uintptr_t fac = 0;
            for (size_t i = 0; i < nSeats; ++i) if (seats[i].id == mk.id) fac = seats[i].faction;
            if (!fac || mk.index >= g_pending.words) { ++dropped; continue; }
            g_adoptBuf[nMarks++] = eventdismiss::Entry{ fac, mk.index, mk.flags };
        }
        // Sorted, so Table::put appends instead of shifting the whole table per entry.
        qsort(g_adoptBuf, nMarks, sizeof(g_adoptBuf[0]), [](const void* pa, const void* pb) -> int {
            const auto& a = *(const eventdismiss::Entry*)pa;
            const auto& b = *(const eventdismiss::Entry*)pb;
            if (a.faction != b.faction) return a.faction < b.faction ? -1 : 1;
            return a.index < b.index ? -1 : (a.index > b.index ? 1 : 0);
        });
    }
    const size_t kept = eventDismissAdopt(mgr, g_adoptBuf, nMarks, floors, nFloors);
    g_marksRestored += (long)kept;
    g_marksDropped += (long)(dropped + (nMarks - kept));
    if (restoredSeats) ++g_restored;
    if (flooredSeats) ++g_floored;
    diagLogf("EVENT RELOAD: applied to manager %016llX: %u seat(s) restored, %u floored at %u, "
             "%zu mark(s) restored, %zu dropped%s", (unsigned long long)mgr, restoredSeats, flooredSeats,
             latest, kept, dropped + (nMarks - kept),
             g_pending.fromSnapshot && !prefixOk ? " (the saved log no longer matches: floor instead)" : "");
}

void eventReloadPoll(uintptr_t mgr)
{
    if (!g_armed.load(std::memory_order_acquire) || !mgr) return;
    uintptr_t model = 0;
    // Only the live campaign's manager; the loader may have filled one that is then replaced.
    if (eventCursorLiveManager(&model) != mgr || !model) return;
    AcquireSRWLockExclusive(&g_lock);
    if (g_pending.armed) {
        applyPending(mgr, model);
        g_pending.armed = false;
        g_pending.snap.clear();
    }
    g_armed.store(false, std::memory_order_release);
    ReleaseSRWLockExclusive(&g_lock);
}

// ------------------------------------------------------------------ install

bool installEventReloadHooks()
{
    // The loader first: with no snapshot it arms a floor, which only ever hides less than vanilla
    // shows. The saver last, so a snapshot is never taken that nothing could restore.
    if (!detourInstall(g_loaderDetour, g_base + RVA_EVENT_LOADER, sizeof(EXPECT_EVENT_LOADER),
                       EXPECT_EVENT_LOADER, (uintptr_t)&loaderHook, (void**)&g_origLoader,
                       "event reload loader"))
        return false;
    if (!detourInstall(g_saverDetour, g_base + RVA_EVENT_SAVER, sizeof(EXPECT_EVENT_SAVER),
                       EXPECT_EVENT_SAVER, (uintptr_t)&saverHook, (void**)&g_origSaver,
                       "event reload saver")) {
        detourRemove(g_loaderDetour, "event reload loader");
        return false;
    }
    g_enabled.store(true);
    return true;
}

void removeEventReloadHooks()
{
    g_enabled.store(false);
    detourRemove(g_saverDetour, "event reload saver");
    detourRemove(g_loaderDetour, "event reload loader");
    AcquireSRWLockExclusive(&g_lock);
    g_pending.armed = false;
    g_armed.store(false);
    g_ring.reset();
    ReleaseSRWLockExclusive(&g_lock);
}

#ifndef TW3K_RELEASE
void reportEventReload()
{
    logf("---- EVENT RELOAD (ThreeKingdoms-Coop#1: seats 2+ across a battle or a load) ----");
    if (!g_saverDetour.active || !g_loaderDetour.active) {
        logf("  NOT installed on this machine — a 3rd/4th player's events return after every battle.");
        return;
    }
    logf("  snapshots=%ld (empty=%ld failed=%ld) | loads: restore armed=%ld floor armed=%ld pending=%s",
         g_snapshots, g_snapEmpty, g_snapFailed, g_armedRestore, g_armedFloor,
         g_armed.load() ? "YES" : "no");
    logf("  applied: restored=%ld floored=%ld prefix mismatch=%ld two-human=%ld | marks restored=%ld dropped=%ld",
         g_restored, g_floored, g_prefixMismatch, g_noSideSeats, g_marksRestored, g_marksDropped);
}
#endif
