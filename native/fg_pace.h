#pragma once
// When Frame Generation shows each picture (#203) - the arithmetic only, so a
// test can drive it without a GPU (tests/test_fg_pace.py).
//
// The presenter used to space the generated frames by the LAST gap of the
// source and to drop what was left of them the moment a newer picture came.
// A film is not that regular: a player on a 60 Hz clock shows 24 fps as 50 and
// 33 ms in turn, so every other slot was planned too long and cut short, and
// the rest played too fast and stood still.
//
// Here the step comes from the source's average gap, and a slot starts where
// the one before it ends. A picture that comes early waits for that end, for
// at most kSlack of a gap: the wait evens the cadence out, and past it the
// source really is faster and the old slot gives way.
#include <algorithm>
#include <cstddef>

namespace ns_fg_pace {

constexpr double kMinGap = 0.004, kMaxGap = 0.05;
// How much of a gap a picture may wait for the slot before it: a fifth for the
// 50/33 ms of a film, and as much again for the compositor's own timing.
constexpr double kSlack = 0.5;
// A gap this far from the average is a new rate, not a wobble of the old one.
constexpr double kNewRate = 1.6;
// The part of the wait given back in each slot, so that an average a little
// too long cannot build the wait up to the limit.
constexpr double kGiveBack = 0.1;

// The average of the source's last gaps. An even number of them, so a cadence
// of two different gaps averages to the same value on every frame.
class Cadence
{
public:
    double Add(double gap)
    {
        gap = std::clamp(gap, kMinGap, 2.0 * kMaxGap);
        if (n_ >= kLearn)
        {
            const double mean = Mean();
            // Twice within a few pictures: one stutter is not a new rate. Not
            // twice in a row - 40 fps on a 60 Hz clock is 17 and 33 ms in turn.
            const bool off = gap > mean * kNewRate || gap * kNewRate < mean;
            if (off && calm_ >= kLearn) { calm_ = 0; return Clamped(mean); }
            if (off) { n_ = 0; at_ = 0; }
        }
        ++calm_;
        gaps_[at_] = gap;
        at_ = (at_ + 1) % kGaps;
        n_ = (std::min)(n_ + 1, kGaps);
        return Clamped(Mean());
    }
    void Reset() { n_ = at_ = 0; calm_ = kLearn; }

private:
    static constexpr size_t kGaps = 8, kLearn = 4;
    static double Clamped(double gap) { return std::clamp(gap, kMinGap, kMaxGap); }
    double Mean() const
    {
        double sum = 0.0;
        for (size_t i = 0; i < n_; ++i) sum += gaps_[i];
        return sum / static_cast<double>(n_);
    }
    double gaps_[kGaps] = {};
    size_t n_ = 0, at_ = 0;
    size_t calm_ = kLearn;   // pictures since the last gap that did not fit
};

struct Slot { double start, step, end; };

// `arrival` is when the picture was ready, `free` when the slot before it ends
// (0: there is none), `now` the present time, all in seconds of one clock.
inline Slot Plan(double arrival, double free, double now, double gap, unsigned generated)
{
    const double start = (std::max)(now, (std::min)(free, arrival + kSlack * gap));
    const double length = gap - kGiveBack * (std::max)(0.0, start - arrival);
    return {start, length / (generated + 1), start + length};
}

// A newer picture is here: may the slot being shown play to its end?
inline bool MayFinish(double newer_arrival, double end, double gap)
{
    return end - newer_arrival <= kSlack * gap;
}

} // namespace ns_fg_pace
