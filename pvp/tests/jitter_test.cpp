// Offline test of the guest's jitter buffer (cut out of PvpCombat.cpp by
// jitter_test.sh, so the tested code is the shipped code). The clock is
// simulated: frames leave a "host" 60 times a second and arrive after a
// delay drawn from a line model; the guest ticks 60 times a second.
#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <vector>

static uint64_t g_now = 1000000;
namespace pvp { uint64_t NowMs() { return g_now; } }
static int64_t g_clockOffset = 0;
static bool g_haveOffset = false;
static const int GUEST_DELAY_MIN_MS = 40, GUEST_DELAY_MAX_MS = 400, GUEST_DELAY_START_MS = 100;
static const int GUEST_DELAY_MARGIN_MS = 22;
#include "jitter_section.inc"

static int failures = 0;
#define CHECK(c, what) do { if (c) std::printf("  ok: %s\n", what); else { std::printf("  FAILED: %s\n", what); ++failures; } } while (0)

struct Result { double buffer, late, maxStep, minStep; };

// trip(t) = one-way delay in ms of the frame sent at host time t.
template <class Trip> Result Run(int64_t clockDiff, int seconds, Trip trip, int measureFromS)
{
    g_arrivals.clear(); g_haveOffset = false; g_clockOffset = 0; g_lag = g_lagTarget = 0;
    g_bufferMs = GUEST_DELAY_START_MS; g_spreadMs = 0; g_lagUpdated = g_lagMeasured = 0;
    struct Fr { uint64_t arrive, hostMs; };
    std::vector<Fr> inFlight;
    uint64_t hostStart = 5000000, localStart = (uint64_t)((int64_t)hostStart + clockDiff);
    double nextSend = 0;
    int late = 0, shown = 0;
    int64_t lastShow = 0; double maxStep = 0, minStep = 1e9;
    std::deque<uint64_t> queue; // host times received, in order
    uint64_t lastArr = 0;
    for (int ms = 0; ms < seconds * 1000; ++ms)
    {
        g_now = localStart + ms;
        uint64_t hostNow = hostStart + ms;
        if (ms >= nextSend)
        {
            nextSend += 1000.0 / 60.0;
            uint64_t arr = g_now + (uint64_t)trip(ms);
            if (arr < lastArr) arr = lastArr; // one ordered stream: nothing overtakes
            lastArr = arr;
            inFlight.push_back(Fr{ arr, hostNow });
        }
        if (ms % 17 != 0) continue; // the guest's own tick
        size_t k = 0;
        while (k < inFlight.size() && inFlight[k].arrive <= g_now) { GuestSeeHostTime(inFlight[k].hostMs); queue.push_back(inFlight[k].hostMs); ++k; }
        inFlight.erase(inFlight.begin(), inFlight.begin() + k);
        if (!g_haveOffset) continue;
        int64_t show = GuestShowTime(g_now);
        if (lastShow && ms > measureFromS * 1000) { double step = (double)(show - lastShow); maxStep = std::max(maxStep, step); minStep = std::min(minStep, step); }
        lastShow = show;
        while (!queue.empty() && (int64_t)queue.front() <= show) queue.pop_front();
        // "Late" = the moment we want to show is newer than anything that has arrived:
        // the picture would freeze.
        if (ms > measureFromS * 1000)
        {
            ++shown;
            bool haveNewer = !queue.empty();
            int64_t newest = haveNewer ? (int64_t)queue.back() : 0;
            if (!haveNewer || newest < show) { if (!inFlight.empty() || haveNewer) ++late; }
        }
    }
    Result r;
    r.buffer = g_bufferMs; r.late = shown ? 100.0 * late / shown : 0; r.maxStep = maxStep; r.minStep = minStep;
    return r;
}

int main()
{
    std::srand(12345);
    std::printf("1) one PC: trips of 0-2 ms, clocks 3 hours apart\n");
    {
        Result r = Run(3 * 3600 * 1000, 30, [](int) { return std::rand() % 3; }, 10);
        std::printf("     buffer %.0f ms, frozen ticks %.2f %%, picture advances %.0f-%.0f ms per 17 ms tick\n", r.buffer, r.late, r.minStep, r.maxStep);
        CHECK(r.buffer >= 40 && r.buffer <= 70, "buffer settles at 40-70 ms (was a fixed 150)");
        CHECK(r.late < 1.0, "under 1 % of ticks have nothing new to show");
        CHECK(r.minStep >= 8 && r.maxStep <= 27, "playback speed stays within its limits (no jumps)");
    }
    std::printf("2) a good line: 30 ms +- 8 ms\n");
    {
        Result r = Run(-777777, 30, [](int) { return 22 + std::rand() % 17; }, 10);
        std::printf("     buffer %.0f ms, frozen ticks %.2f %%\n", r.buffer, r.late);
        CHECK(r.buffer >= 40 && r.buffer <= 80, "buffer 40-80 ms");
        CHECK(r.late < 1.5, "under 1.5 % frozen ticks");
    }
    std::printf("3) a bad line: 80 ms +- 60 ms with a 300 ms stall every 5 s\n");
    {
        Result r = Run(123456, 40, [](int ms) { return 20 + std::rand() % 121 + ((ms % 5000) < 20 ? 300 : 0); }, 15);
        std::printf("     buffer %.0f ms, frozen ticks %.2f %%\n", r.buffer, r.late);
        CHECK(r.buffer >= 120 && r.buffer <= 400, "buffer grows to cover the jitter");
        CHECK(r.late < 5.0, "under 5 % frozen ticks");
    }
    std::printf("4) the route gets 100 ms slower after 15 s (the old all-time minimum never recovered)\n");
    {
        Result r = Run(0, 45, [](int ms) { return (ms < 15000 ? 20 : 120) + std::rand() % 10; }, 30);
        std::printf("     buffer %.0f ms, frozen ticks %.2f %%\n", r.buffer, r.late);
        CHECK(r.buffer <= 80, "buffer is back to a small one 15 s after the change");
        CHECK(r.late < 1.5, "under 1.5 % frozen ticks");
    }
    std::printf("5) the guest's clock runs 200 ppm fast (12 ms a minute)\n");
    {
        Result r = Run(0, 120, [](int ms) { return 20 + std::rand() % 6 + ms / 5000; }, 60);
        std::printf("     buffer %.0f ms, frozen ticks %.2f %%\n", r.buffer, r.late);
        CHECK(r.buffer <= 80, "drift doesn't inflate the buffer");
        CHECK(r.late < 1.5, "under 1.5 % frozen ticks");
    }
    std::printf("\n%s (%d failure%s)\n", failures ? "FAILED" : "ALL PASSED", failures, failures == 1 ? "" : "s");
    return failures ? 1 : 0;
}
