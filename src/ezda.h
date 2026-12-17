// ezda.h - E.Z.D.A. (Elastic Zero-stall Dispatch & Archive), part of Cortex. Pure C++ (no Windows) so tests/test_ezda.cpp can drive it on any machine.
//
// The injector keeps every pipeline the game compiled in a cache (psocache.inc). New pipelines are packed (SNLZ) and appended to the cache file by a background thread.
// Until 1.1.8 that thread woke up every 15 s and did ALL the pending work at once - a burst of CPU (packing) and disk writes that can land in the middle of a busy scene.
// E.Z.D.A. decides WHEN that work runs and in what size:
//   * in slices, while the game is calm (frame time steady, no spike)            -> the burst is cut into small pieces that fit between frames
//   * all at once, right away, when the game is not presenting frames (loading screen, menu, alt-tab) -> the CPU is free anyway
//   * always on a hard deadline (hardMaxMs) and when too much memory is waiting (bigBytes) -> nothing is delayed forever; a crash loses at most hardMaxMs of new pipelines
// It changes only the timing of the injector's own housekeeping. Nothing that the game sees, no setting, no frame generation parameter.
#pragma once
#include <cstdint>
#include <cstddef>
#include <atomic>

namespace ezda {

enum Reason { R_NONE = 0, R_CALM, R_IDLE, R_DEADLINE, R_MEMORY, R_COUNT };
static const char* const kReasonName[R_COUNT] = { "-", "calm", "idle", "deadline", "memory" };

struct Policy {
    uint64_t minAgeMs = 8000;        // collect a little first (fewer, bigger appends) - unless memory / deadline say otherwise
    uint64_t hardMaxMs = 60000;      // the oldest new pipeline never waits longer than this
    uint64_t idleMs = 1500;          // no frame presented for this long = the game is loading / paused / in the background
    size_t   bigBytes = 48u << 20;   // this much raw data waiting = flush now
    size_t   sliceBytes = 3u << 20;  // raw bytes per slice while only "calm" is the reason (roughly 10-25 ms of packing)
    int      calmNeed = 45;          // consecutive calm frames before a slice may start
};

struct Inputs {
    uint64_t ageMs = 0;              // age of the oldest pending pipeline
    size_t   pendBytes = 0;          // raw bytes waiting
    int      calmFrames = 0;         // consecutive calm frames (published by the render thread)
    uint64_t sinceFrameMs = ~0ull;   // time since the last presented frame (~0 = never)
};

struct Verdict { bool run = false; Reason why = R_NONE; size_t budget = 0; };   // budget = raw bytes this slice may take (SIZE_MAX = everything)

static inline Verdict Decide(const Policy& p, const Inputs& in) {
    Verdict v; const size_t ALL = (size_t)-1;
    if (in.pendBytes == 0) return v;
    if (in.ageMs >= p.hardMaxMs)      { v.run = true; v.why = R_DEADLINE; v.budget = ALL; return v; }
    if (in.pendBytes >= p.bigBytes)   { v.run = true; v.why = R_MEMORY;   v.budget = ALL; return v; }
    if (in.ageMs < p.minAgeMs) return v;
    if (in.sinceFrameMs >= p.idleMs)  { v.run = true; v.why = R_IDLE;     v.budget = ALL; return v; }
    if (in.calmFrames >= p.calmNeed)  { v.run = true; v.why = R_CALM;     v.budget = p.sliceBytes; return v; }
    return v;
}

// Shared state (C++17 inline variables: one copy in the whole program). Written by the render thread / the pipeline-cache code, read by the cache thread and the log / overlay.
inline std::atomic<size_t>   pendBytes{ 0 };      // raw bytes of new pipelines waiting for the appender
inline std::atomic<uint64_t> pendSince{ 0 };      // tick (ms) when the oldest of them arrived (0 = none waiting)
inline std::atomic<int>      calm{ 0 };           // consecutive calm frames (published by the render thread)
inline std::atomic<uint64_t> frameTick{ 0 };      // tick of the last presented frame (0 = none yet)
inline std::atomic<long>     runs[R_COUNT];       // wake-ups that did work, by reason
inline std::atomic<long>     slices{ 0 }, legacy{ 0 };   // slices flushed by the policy / flushes done by the old fixed cadence
inline std::atomic<uint64_t> storeUs{ 0 }, storeMaxUs{ 0 };   // cost of PsoStore() on the game thread (sum, max in microseconds)
inline std::atomic<long>     storeN{ 0 };

}   // namespace ezda
