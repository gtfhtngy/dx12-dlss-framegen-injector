// test_cortex.cpp - Cortex 1.1.9: GPU quality statistics (brain::Quality) and E.Z.D.A. scheduling (ezda::Decide + Governor::Calm) on a simulated game. Pure C++, no GPU.
#include "../src/ezda.h"
#include "../src/brain.h"
#include <cstdio>
#include <cstdlib>
#include <vector>
#include <deque>
#include <cstring>
#include <cmath>
#include <algorithm>

static int fails = 0, oks = 0;
#define CHECK(c) do { if (c) oks++; else { fails++; printf("  FAIL line %d: %s\n", __LINE__, #c); } } while (0)
struct Rng { uint64_t s; explicit Rng(uint64_t x) : s(x) {} uint32_t next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (uint32_t)(s >> 11); } double u() { return (next() & 0xFFFFFF) / 16777216.0; } };

// ---------------------------------------------------------------- Quality
static void FillBins(uint32_t* bins, const uint32_t* addPerFrame, int frames, Rng& r) {          // what the shader does: every group adds into one of 16 bins
    for (int f = 0; f < frames; f++) for (int k = 0; k < 8; k++) { uint32_t left = addPerFrame[k]; for (int b = 0; b < brain::kQBins; b++) { const uint32_t part = b == brain::kQBins - 1 ? left : (uint32_t)(r.next() % (left / (brain::kQBins - b) * 2 + 1)); const uint32_t t = part > left ? left : part; bins[b * 8 + k] += t; left -= t; } }
}
static void TestQuality() {
    printf("== Quality: baseline, fractions, EMA, wrap-around, garbage\n");
    Rng r(7); brain::Quality q; uint32_t bins[brain::kQBins * 8] = {};
    CHECK(!q.Feed(bins)); CHECK(q.havePrev); CHECK(!q.Ready());                                       // the first snapshot is only the baseline
    const uint32_t perFrame[8] = { 2073600, 41472, 2073, 20736, 62208, 4147, 10368, 1555200 };       // 1080p: 2 % no-MV, 0.1 % unfilled, 1 % dilated, 3 % faded, 0.2 % gone, 0.5 % rejected, 75 % reprojected
    for (int i = 0; i < 40; i++) { FillBins(bins, perFrame, 1, r); CHECK(q.Feed(bins)); }
    CHECK(q.Ready()); CHECK(q.lastTotal == 2073600);
    CHECK(fabsf(q.ema[brain::QS_HOLE] - 0.02f) < 1e-3f); CHECK(fabsf(q.ema[brain::QS_UNFILL] - 0.001f) < 1e-4f); CHECK(fabsf(q.ema[brain::QS_DIL] - 0.01f) < 1e-3f);
    CHECK(fabsf(q.ema[brain::QS_FADED] - 0.03f) < 1e-3f); CHECK(fabsf(q.ema[brain::QS_KILL] - 0.002f) < 1e-4f); CHECK(fabsf(q.ema[brain::QS_REJ] - 0.005f) < 1e-3f); CHECK(fabsf(q.ema[brain::QS_REPROJ] - 0.75f) < 1e-3f);
    CHECK(fabsf(q.Lost() - 0.003f) < 2e-4f);
    // two frames between two snapshots (a skipped readback) give the SAME fractions
    brain::Quality q2; uint32_t b2[brain::kQBins * 8] = {}; q2.Feed(b2); FillBins(b2, perFrame, 2, r); CHECK(q2.Feed(b2)); CHECK(fabsf(q2.ema[brain::QS_HOLE] - 0.02f) < 1e-3f);
    // EMA follows a change (camera starts to move: many more faded pixels)
    const uint32_t busy[8] = { 2073600, 41472, 2073, 20736, 400000, 40000, 10368, 1555200 };
    for (int i = 0; i < 100; i++) { FillBins(bins, busy, 1, r); q.Feed(bins); }
    CHECK(q.ema[brain::QS_FADED] > 0.17f && q.ema[brain::QS_FADED] < 0.20f); CHECK(q.Lost() > 0.019f);
    // wrap-around of the 32-bit counters: start near 2^32, cross it
    brain::Quality q3; uint32_t b3[brain::kQBins * 8] = {}; for (int k = 0; k < 8; k++) b3[k] = 0xFFFFF000u; q3.Feed(b3);
    for (int i = 0; i < 10; i++) { FillBins(b3, perFrame, 1, r); CHECK(q3.Feed(b3)); }
    CHECK(fabsf(q3.ema[brain::QS_HOLE] - 0.02f) < 1e-3f); CHECK(q3.lastTotal == 2073600);
    // garbage / reset / no frame: ignored, state intact
    brain::Quality q4; uint32_t b4[brain::kQBins * 8] = {}; q4.Feed(b4); FillBins(b4, perFrame, 1, r); q4.Feed(b4); const float keep = q4.ema[brain::QS_HOLE];
    CHECK(!q4.Feed(b4));                                                                               // identical snapshot = no frame in between
    uint32_t zero[brain::kQBins * 8] = {}; CHECK(!q4.Feed(zero)); CHECK(q4.ema[brain::QS_HOLE] == keep);   // counters went back to 0 (device reset): delta is huge -> ignored
    uint32_t tiny[brain::kQBins * 8] = {}; q4.Reset(); q4.Feed(tiny); tiny[0] = 10; CHECK(!q4.Feed(tiny));   // fewer than 64 pixels: ignored
    // Brain::Publish carries the numbers to the overlay
    brain::Brain b; b.q = q; brain::Snapshot sn; b.Publish(sn); CHECK(sn.qReady == 1); CHECK(fabsf(sn.qFaded - q.ema[brain::QS_FADED]) < 1e-6f); CHECK(fabsf(sn.qLost - q.Lost()) < 1e-6f);
    // the quality signal is a measurement: it never changes what the brain outputs
    brain::Brain a, c; a.enabled = c.enabled = true; c.q = q; brain::Sense s; s.frame = 1; s.zA = 0; s.zB = 0.1f; const float id[16] = { 1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1 }; memcpy(s.c2p, id, sizeof id);
    for (int f = 1; f < 300; f++) { s.frame = f; auto oa = a.Step(s), oc = c.Step(s); CHECK(oa.f0 == oc.f0 && oa.f1 == oc.f1); }
}

// ---------------------------------------------------------------- E.Z.D.A. policy
static void TestDecide() {
    printf("== E.Z.D.A. Decide: every rule\n");
    ezda::Policy p; ezda::Inputs in; ezda::Verdict v;
    v = ezda::Decide(p, in); CHECK(!v.run);                                                            // nothing waiting
    in.pendBytes = 1 << 20; in.ageMs = 1000; in.calmFrames = 500; in.sinceFrameMs = 0; v = ezda::Decide(p, in); CHECK(!v.run);   // too young, even when calm: collect a little first
    in.ageMs = 9000; in.calmFrames = 10; v = ezda::Decide(p, in); CHECK(!v.run);                       // old enough but a busy stretch: wait
    in.calmFrames = 45; v = ezda::Decide(p, in); CHECK(v.run && v.why == ezda::R_CALM && v.budget == p.sliceBytes);
    in.calmFrames = 0; in.sinceFrameMs = 2000; v = ezda::Decide(p, in); CHECK(v.run && v.why == ezda::R_IDLE && v.budget == (size_t)-1);   // loading screen / alt-tab: everything now
    in.sinceFrameMs = ~0ull; v = ezda::Decide(p, in); CHECK(v.run && v.why == ezda::R_IDLE);          // no frame ever (still starting up)
    in.sinceFrameMs = 0; in.ageMs = 61000; v = ezda::Decide(p, in); CHECK(v.run && v.why == ezda::R_DEADLINE && v.budget == (size_t)-1);  // hard maximum, busy or not
    in.ageMs = 100; in.pendBytes = 60u << 20; v = ezda::Decide(p, in); CHECK(v.run && v.why == ezda::R_MEMORY);   // too much RAM waiting, even when young
}

// A simulated game: 60 fps with random spikes and busy stretches, loading screens, pipelines arriving in bursts. The cache thread polls every 250 ms like the real one.
struct Sim { double tickMs = 0; uint64_t lastFrame = 0; int calm = 0; std::deque<std::pair<double, size_t>> q; size_t pendBytes() const { size_t b = 0; for (auto& e : q) b += e.second; return b; } };
static void TestSimulation() {
    printf("== E.Z.D.A. on a simulated game (20 min, spikes, busy scenes, loading screens, pipeline bursts)\n");
    for (int variant = 0; variant < 3; variant++) {
        Rng r(1000 + variant); ezda::Policy pol; Sim s; brain::Governor g; g.enabled = true;
        double maxAge = 0; long runs[ezda::R_COUNT] = {}; long calmRunsInSpike = 0, legacyRunsInSpike = 0, legacyRuns = 0, frames = 0; size_t maxPend = 0, flushedTotal = 0, arrivedTotal = 0;
        const double totalMs = 20 * 60 * 1000.0; double nextPoll = 250, nextLegacy = 15000; double loadingUntil = -1, busyUntil = -1; int sinceSpike = 99; double ema = 16.7;
        for (double t = 0; t < totalMs;) {
            // ---- one game frame (or nothing while "loading")
            double dt = 16.7;
            if (t < loadingUntil) { t += 100; }                                                          // loading screen: no frames presented
            else {
                if (t > busyUntil && r.u() < 0.0004) busyUntil = t + 3000 + r.u() * 6000, dt = 16.7; // a busy scene starts
                dt = t < busyUntil ? 24.0 + r.u() * 6.0 : 16.7 + r.u() * 0.4;
                const bool spike = r.u() < 0.01; if (spike) dt *= 2.2;
                ema += 0.05 * (dt - ema); g.Frame((int)frames, dt, ema); frames++;
                if (spike) sinceSpike = 0; else sinceSpike++;
                s.calm = g.Calm() ? s.calm + 1 : 0; s.lastFrame = (uint64_t)t + 1;
                t += dt;
                if (r.u() < 0.00015) loadingUntil = t + 4000 + r.u() * 8000;
            }
            if (r.u() < 0.0009) { const int n = 1 + r.next() % 20; for (int i = 0; i < n; i++) { const size_t sz = 60000 + r.next() % 900000; s.q.emplace_back(t, sz); arrivedTotal += sz; } }   // a burst of new pipelines
            // ---- the cache thread
            while (t >= nextPoll) {
                nextPoll += 250;
                for (int slice = 0; slice < 64; slice++) {
                    ezda::Inputs in; in.pendBytes = s.pendBytes(); in.ageMs = s.q.empty() ? 0 : (uint64_t)(nextPoll - s.q.front().first); in.calmFrames = s.calm; in.sinceFrameMs = s.lastFrame ? (uint64_t)(nextPoll) - s.lastFrame : ~0ull;
                    if (variant == 1) in.calmFrames = 0;                                                  // variant 1: the game is NEVER calm: only idle / deadline / memory may fire
                    ezda::Verdict v = ezda::Decide(pol, in); if (!v.run) break;
                    runs[v.why]++; if (v.why == ezda::R_CALM && sinceSpike < 3) calmRunsInSpike++;
                    size_t acc = 0; while (!s.q.empty() && (acc == 0 || acc + s.q.front().second <= v.budget)) { maxAge = std::max(maxAge, nextPoll - s.q.front().first); acc += s.q.front().second; s.q.pop_front(); }
                    flushedTotal += acc; if (v.budget == (size_t)-1) break; if (s.calm < pol.calmNeed) break;
                }
                maxPend = std::max(maxPend, s.pendBytes());
                if (nextPoll >= nextLegacy) { nextLegacy += 15000; if (!s.q.empty()) { legacyRuns++; if (sinceSpike < 3) legacyRunsInSpike++; } }   // what the old fixed cadence would have done at the same moments (the queue is not touched)
            }
        }
        printf("  variant %d%s: arrived %.0f MB, flushed %.0f MB | max wait %.1f s | max waiting %.1f MB | runs calm %ld idle %ld deadline %ld memory %ld | slices landing within 3 frames of a spike: %ld (old cadence: %ld of %ld)\n",
            variant, variant == 1 ? " (never calm)" : "", arrivedTotal / 1048576.0, flushedTotal / 1048576.0, maxAge / 1000.0, maxPend / 1048576.0, runs[ezda::R_CALM], runs[ezda::R_IDLE], runs[ezda::R_DEADLINE], runs[ezda::R_MEMORY], calmRunsInSpike, legacyRunsInSpike, legacyRuns);
        CHECK(maxAge <= pol.hardMaxMs + 500.0);                                                           // nobody waits longer than the hard maximum (+ one poll)
        CHECK(flushedTotal + s.pendBytes() == arrivedTotal);                                              // nothing lost, nothing flushed twice
        CHECK(maxPend < 80u << 20);                                                                       // memory stays bounded
        CHECK(calmRunsInSpike == 0 || variant != 1);                                                      // never-calm game: no calm slices at all
        if (variant == 1) CHECK(runs[ezda::R_CALM] == 0);
        if (variant != 1) CHECK(runs[ezda::R_CALM] + runs[ezda::R_IDLE] > 0);
    }
}
static void TestCalm() {
    printf("== Governor::Calm\n");
    brain::Governor g; Rng r(3); double ema = 16.7; int calmFrames = 0;
    for (int f = 0; f < 2000; f++) { const double dt = 16.7 + r.u() * 0.3; ema += 0.05 * (dt - ema); g.Frame(f, dt, ema); if (g.Calm()) calmFrames++; }
    CHECK(calmFrames > 1800);                                                                             // a steady game is calm almost all the time
    g.Frame(2001, 60.0, ema); CHECK(!g.Calm());                                                          // a spike frame is not calm
    for (int f = 2002; f < 2400; f++) { const double dt = 45.0 + r.u() * 15.0; ema += 0.05 * (dt - ema); g.Frame(f, dt, ema); }
    CHECK(!g.Calm());                                                                                     // a long heavy stretch (3x the best frame time) is not calm either
    brain::Governor off; off.enabled = false; for (int f = 0; f < 200; f++) off.Frame(f, 16.7, 16.7); CHECK(off.Calm());   // Calm() does not depend on the load governor switch (E.Z.D.A. has its own)
}
int main() {
    TestQuality(); TestDecide(); TestSimulation(); TestCalm();
    printf("test_cortex: %d checks ok, %d failed\n", oks, fails);
    return fails ? 1 : 0;
}
