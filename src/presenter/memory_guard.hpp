#pragma once
// Video memory guard (moved from main.cpp 2026-11-29 unchanged, so that tests/memory_guard_tests.cpp drives it with readings;
// dev/PLAN_vram_retry.md). Windows gives the presenter a budget of the GPU's memory, which shrinks as the game takes more;
// past it, the presenter's textures are moved out to system memory and every pass - and the game with them - slows down
// tenfold (Enshrouded on an 8 GB card at 4K output: 16 -> 0.3 game frames taken in per second, the game at 10 fps).
// Close to the budget the parts that can go are let go of, a step every few seconds: 1 the sight reticle layers, 2 the
// background memory, 3 XPAR steps aside (nothing drawn: the game as it is, as with reprojection off - its textures,
// untouched, are the first Windows moves out) - only past 98% of the budget, an edge case (92% until 2026-10-21). Back once
// what the presenter uses now and what the steps freed (measured at the reading after each) fit within 90% of the budget
// again, for 5 s - every step that fits at once (until 2026-10-21: 80%, 20 s and one step at a time - a minute or more after
// the game had freed the memory). When it has to step up again within 30 s of coming back it waits longer: 10, 20, 30 s;
// 5 s again after two quiet minutes (the user, 2026-10-21). The HUD and the warp itself are never cut down: what is shown
// is as good as before, or the game as it is.
// (Until 2026-10-20 it waited for the use at the time of the step to fit: Cyberpunk on one 8 GB card at 4K let its memory
// go at 1182 MB, then used 589 once the upscaler-output copies went - and the memory never came back: the screen's edge
// and what the gun uncovers guessed for the rest of the session, as if the memory reset.)
// Reprojection turned off and on again while something is let go of (retry - on by default since 2026-11-29, VramRetryOnToggle=0 off;
// the user: the timer did not care, the memory had cleared and XPAR still waited): everything back at once and checked again
// for 10 s - still past 98% in that time: straight back to where it was in one step (one level each 4 s stuttered the game
// for ~12 s), its wait as before; no shortage in it: it stays back, the wait from 5 s again.
#include <algorithm>

namespace fw {

struct GuardReading {
    double polled = -1;     // (the reading's time - a new one each poll)
    double own_mb = 0;      // the presenter's use
    double budget_mb = 0;   // ...and its budget
    const char* who = "presenter";
};

struct MemoryGuard {
    int level = 0;
    double changed = -1e9, roomy_since = -1, polled = -1, recovered = -1e9, hold = 5.0;
    double before_mb[4] = {}, freed_mb[4] = {};  // (the use when it stepped up to each level, and what that step freed)
    bool measuring = false;
    // (the retry - see above)
    bool retry_on_toggle = true;
    int retry_level = 0;
    double retry_until = -1, retry_hold = 5.0;
    static constexpr double kRetryWindow = 10.0;
    void (*log)(const char* format, ...) = nullptr;

    static const char* what(int level) {
        return level == 1 ? "the sight reticle layers" : level == 2 ? "the background memory" : "XPAR itself (stepped aside, the game as it is)";
    }
    bool retrying(double now) const { return retry_until > now; }
    // (reprojection turned back on: true when the level changed - everything back)
    bool retry(double now) {
        if (!retry_on_toggle || level == 0) return false;
        retry_level = level; retry_hold = hold;
        if (log) log("video memory: reprojection turned back on - everything back (was: %s let go of), checked again for %.0f s", what(level), kRetryWindow);
        level = 0; changed = now; roomy_since = -1; measuring = false;
        retry_until = now + kRetryWindow;
        return true;
    }
    // (on every new reading; true when the level changed)
    bool update(const GuardReading& v, double now) {
        if (v.polled == polled || v.budget_mb <= 0) return false;
        polled = v.polled;
        if (retry_until >= 0) {
            if (now < retry_until && v.own_mb > 0.98 * v.budget_mb) {
                // (still short: back where it was, in one step - its measured frees kept)
                level = retry_level; hold = retry_hold; changed = now; roomy_since = -1; measuring = false; retry_until = -1;
                if (log) log("video memory still short after the retry: %s %.0f MB of a %.0f MB budget - %s let go of again", v.who, v.own_mb, v.budget_mb, what(level));
                return true;
            }
            if (now >= retry_until) {
                retry_until = -1; hold = 5.0;
                if (log) log("video memory: room after the retry (%s %.0f MB of a %.0f MB budget) - stays back", v.who, v.own_mb, v.budget_mb);
            }
        }
        if (measuring && level > 0 && now - changed >= 2.0) {  // (the step's textures retired by now)
            freed_mb[level] = std::max(0.0, before_mb[level] - v.own_mb);
            measuring = false;
        }
        if (now - recovered > 120.0 && now - changed > 120.0) hold = 5.0;  // (quiet for two minutes: back after 5 s again)
        if (v.own_mb > 0.98 * v.budget_mb && level < 3 && now - changed >= 4.0) {
            if (now - recovered < 30.0) hold = std::min(hold * 2.0, 30.0);  // (5, 10, 20, 30 s)
            before_mb[++level] = v.own_mb; freed_mb[level] = 0; measuring = true; changed = now; roomy_since = -1;
            if (log) log("video memory short: %s %.0f MB of a %.0f MB budget - %s let go of", v.who, v.own_mb, v.budget_mb, what(level));
            return true;
        }
        if (level > 0 && !measuring && v.own_mb + freed_mb[level] < 0.9 * v.budget_mb) {
            if (roomy_since < 0) roomy_since = now;
            if (now - roomy_since >= hold) {
                // (every step whose memory fits too, at once)
                double back = 0;
                while (level > 0 && v.own_mb + back + freed_mb[level] < 0.9 * v.budget_mb) {
                    back += freed_mb[level];
                    if (log) log("video memory: room again (%.0f MB used + %.0f MB freed, a %.0f MB budget) - %s back", v.own_mb, back, v.budget_mb, what(level));
                    --level;
                }
                changed = recovered = now; roomy_since = -1;
                return true;
            }
        } else roomy_since = -1;
        return false;
    }
};

}  // namespace fw
