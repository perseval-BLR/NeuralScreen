// native/fg_pace.h driven by source cadences (tests/test_fg_cadence.py builds
// it): when each slot starts, against when its picture arrived.
#include <cmath>
#include <cstdio>
#include <vector>
#include "../native/fg_pace.h"

static int failures = 0;
static void check(bool ok, const char *name, const char *what)
{
    if (!ok) { std::printf("FAIL: %s: %s\n", name, what); ++failures; }
}

// The presenter's own order: a slot is planned when the one before has ended
// or was cut by a picture that could not wait for it.
static void run(const char *name, const std::vector<double> &gaps, double max_spread,
                double max_wait_ms, unsigned max_cut)
{
    ns_fg_pace::Cadence cadence;
    double arrival = 1.0, free_at = 0.0, last_start = 0.0;
    double sum = 0.0, sq = 0.0, worst = 0.0;
    unsigned n = 0, cut = 0;
    for (unsigned i = 0; i < 240; ++i)
    {
        const double gap = gaps[i % gaps.size()];
        arrival += gap;
        const double mean = cadence.Add(gap);
        if (free_at > 0.0 && !ns_fg_pace::MayFinish(arrival, free_at, mean))
        {
            if (i > 20) ++cut;   // the first few teach the average
            free_at = 0.0;
        }
        const auto slot = ns_fg_pace::Plan(arrival, free_at, arrival, mean, 3);
        if (i > 20)
        {
            const double d = (slot.start - last_start) * 1000.0;
            sum += d; sq += d * d; ++n;
            worst = std::fmax(worst, (slot.start - arrival) * 1000.0);
        }
        last_start = slot.start;
        free_at = slot.end;
    }
    const double mean = sum / n, spread = std::sqrt(std::fmax(0.0, sq / n - mean * mean));
    std::printf("%s: a slot every %.2f ms, spread %.2f, waits up to %.1f ms, %u cut\n",
                name, mean, spread, worst, cut);
    check(spread <= max_spread, name, "the slots are not evenly spaced");
    check(worst <= max_wait_ms, name, "a picture waited too long");
    check(cut <= max_cut, name, "slots were cut short");
}

int main()
{
    run("even 60 fps", {1 / 60.0}, 0.01, 0.1, 0);
    run("film on a 60 Hz clock", {0.05, 1 / 30.0}, 1.5, 10.0, 0);
    run("film on a 144 Hz clock", {6 / 144.0}, 0.01, 0.1, 0);
    run("40 fps on a 60 Hz clock", {1 / 60.0, 1 / 30.0}, 1.5, 9.0, 0);
    // One long frame is a stutter, and the average stays; two are a new rate.
    ns_fg_pace::Cadence c;
    for (int i = 0; i < 20; ++i) c.Add(1 / 60.0);
    const double stutter = c.Add(0.05);
    check(std::fabs(stutter - 1 / 60.0) < 0.001, "stutter", "one long frame changed the step");
    const double slower = c.Add(0.05);
    check(std::fabs(slower - 0.05) < 0.001, "new rate", "the step did not follow a slower source");
    // A steady rate that turns into an uneven one is learnt too.
    ns_fg_pace::Cadence u;
    double last = 0.0;
    for (int i = 0; i < 20; ++i) u.Add(1 / 60.0);
    for (int i = 0; i < 40; ++i) last = u.Add(i % 2 ? 1 / 60.0 : 1 / 30.0);
    check(std::fabs(last - 0.025) < 0.002, "uneven", "60 fps turning into 40 was not learnt");
    return failures ? 1 : 0;
}
