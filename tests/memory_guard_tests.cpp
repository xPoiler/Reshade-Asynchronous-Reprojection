// The video memory guard (src/presenter/memory_guard.hpp) driven with readings: its steps, its return, and the retry when
// reprojection is turned off and on again (dev/PLAN_vram_retry.md).
#include "presenter/memory_guard.hpp"
#include <cstdio>

static int failures = 0;
#define EXPECT(cond, msg) do { if (!(cond)) { ++failures; std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, msg); } } while (0)

namespace {
// (a reading at time t: own MB of a 1000 MB budget)
fw::GuardReading at(double t, double own) { return fw::GuardReading{t, own, 1000.0, "presenter"}; }
// (stepped all the way aside: readings past 98% every 5 s; each step frees 100 MB, measured 2 s after it)
void step_aside(fw::MemoryGuard& g, double& t) {
    double own = 990;
    while (g.level < 3) {
        g.update(at(t, own), t);
        t += 2.5; own -= 100;  // (the step's textures gone)
        g.update(at(t, own), t);
        own += 100; t += 2.5;  // (the game takes the room again)
    }
}
}  // namespace

int main() {
    {  // on by default
        fw::MemoryGuard g;
        EXPECT(g.retry_on_toggle, "the retry on by default");
    }
    {  // the steps as before: one level each 4 s or more past 98%
        fw::MemoryGuard g;
        double t = 0;
        EXPECT(g.update(at(t, 990), t) && g.level == 1, "past 98%: the reticle layers let go of");
        EXPECT(!g.update(at(t + 1, 990), t + 1) && g.level == 1, "within 4 s: no second step");
        step_aside(g, t);
        EXPECT(g.level == 3, "stepped aside");
    }
    {  // the key off: turning reprojection back on changes nothing
        fw::MemoryGuard g;
        g.retry_on_toggle = false;
        double t = 0;
        step_aside(g, t);
        EXPECT(!g.retry(t) && g.level == 3, "key off: still aside");
        EXPECT(!g.retrying(t), "key off: no retry window");
    }
    {  // the key on, nothing held back: nothing to retry
        fw::MemoryGuard g;
        g.retry_on_toggle = true;
        EXPECT(!g.retry(0) && g.level == 0, "nothing held back: no retry");
    }
    {  // retry with room: everything back at once, stays back, the wait from 5 s again
        fw::MemoryGuard g;
        g.retry_on_toggle = true;
        double t = 0;
        step_aside(g, t);
        g.hold = 20.0;  // (backed off after earlier shortages)
        EXPECT(g.retry(t) && g.level == 0, "retry: everything back at once");
        EXPECT(g.retrying(t + 1), "checked again for a while");
        EXPECT(!g.update(at(t + 1, 600), t + 1) && g.level == 0, "room: stays back");
        EXPECT(!g.update(at(t + 11, 600), t + 11) && g.level == 0 && !g.retrying(t + 11), "window over: still back");
        EXPECT(g.hold == 5.0, "the wait from 5 s again");
    }
    {  // retry still short: straight back where it was in one step, its wait as before
        fw::MemoryGuard g;
        g.retry_on_toggle = true;
        double t = 0;
        step_aside(g, t);
        g.hold = 20.0;
        const double freed3 = g.freed_mb[3];
        EXPECT(g.retry(t) && g.level == 0, "retry: everything back");
        EXPECT(g.update(at(t + 0.5, 990), t + 0.5) && g.level == 3, "still past 98%: back aside in one step");
        EXPECT(g.hold == 20.0, "its wait as before the retry");
        EXPECT(g.freed_mb[3] == freed3 && !g.measuring, "the measured frees kept");
        EXPECT(!g.retrying(t + 0.5), "the retry over");
    }
    {  // retry, short only after the window: the usual one step at a time
        fw::MemoryGuard g;
        g.retry_on_toggle = true;
        double t = 0;
        step_aside(g, t);
        EXPECT(g.retry(t), "retry");
        g.update(at(t + 5, 600), t + 5);
        EXPECT(g.update(at(t + 12, 990), t + 12) && g.level == 1, "after the window: one level, as always");
    }
    {  // a second retry from a lower level brings back what that level held
        fw::MemoryGuard g;
        g.retry_on_toggle = true;
        double t = 0;
        g.update(at(t, 990), t);  // (level 1)
        EXPECT(g.retry(t + 1) && g.level == 0, "level 1: back");
        EXPECT(g.update(at(t + 1.5, 985), t + 1.5) && g.level == 1, "still short: level 1 again, not further");
    }
    {  // the automatic return still works as before
        fw::MemoryGuard g;
        double t = 0;
        step_aside(g, t);
        double now = t + 1;
        g.update(at(now, 500), now);
        now += 6;
        EXPECT(g.update(at(now, 500), now) && g.level == 0, "room for 5 s: everything back by itself");
    }
    if (failures) { std::printf("%d failure(s)\n", failures); return 1; }
    std::printf("memory guard: all passed\n");
    return 0;
}
