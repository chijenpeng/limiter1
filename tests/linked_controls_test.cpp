// Randomised interleavings of the linked-control coupling (Source/dsp/LinkedControls.h): the audio
// thread (one block at a time), the message thread (taking a posted value, setting the parameter and
// reporting it as landed, each step after any delay) and a host that moves the controls. Fixed seeds,
// raw engine output only (no std::*_distribution), so every platform runs the same interleavings.
//
// Invariants, checked in every block against a model of what the host did:
//  - the effective values are the ones the coupling rules give: a control the host moved is followed at
//    once, its partner moves by the same amount (clamped), nothing else moves anything;
//  - the coupling never echoes: a control the host drives is never posted or written by the coupling;
//  - once the host stops and the message thread has caught up, the parameters show the effective
//    values and nothing moves any more, however late the writes came.
// The same file compiles against the engine it was written for (default) and, with LINK_OLD, against an
// engine that reports writes as flags and trusts the message thread to deliver them within a timeout.
#ifndef LINK_HEADER
 #define LINK_HEADER "../Source/dsp/LinkedControls.h"
#endif
#ifndef LINK_NS
 #define LINK_NS limiter1
#endif
#define LINK_PRODUCT 1
#ifndef LINK_RUNS
 #define LINK_RUNS 700
#endif
#include LINK_HEADER

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <random>
#include <string>

namespace
{
#ifndef LINK_OLD_PRODUCT
using Pair = LINK_NS::LinkedPair;
#endif

struct Cfg
{
    float low[2], high[2], step;   // step: the parameters' resolution as a fraction of the range
    float quantum (int c) const { return step * (high[c] - low[c]); }
    float snap (int c, float v) const
    {
        const float s = low[c] + std::round ((v - low[c]) / quantum (c)) * quantum (c);
        return std::min (std::max (s, low[c]), high[c]);
    }
};

#ifdef LINK_OLD
// The engine as it was: the pair reports a write as a flag, the message thread takes the newest value.
#ifdef LINK_OLD_PRODUCT
using OldPair = LINK_NS::LinkedControls;
#else
using OldPair = Pair;
#endif
struct Engine
{
    OldPair pair;
    float pending[2] {};
    bool has[2] { false, false }, everPosted[2] { false, false };
#ifdef LINK_OLD_PRODUCT
    void setup (const Cfg& c) { pair.setRange (c.low[0], c.high[0]); }
    void block (float a, float b, bool l, float& ea, float& eb)
    {
        const auto r = pair.update (a, b, l);
        ea = r.thresholdDb;
        eb = r.ceilingDb;
        if (r.writeThreshold) { pending[0] = r.thresholdDb; has[0] = everPosted[0] = true; }
        if (r.writeCeiling) { pending[1] = r.ceilingDb; has[1] = everPosted[1] = true; }
    }
#else
    void setup (const Cfg& c) { pair.setRanges ({ c.low[0], c.high[0] }, { c.low[1], c.high[1] }, c.step); }
    void block (float a, float b, bool l, float& ea, float& eb)
    {
        const auto r = pair.update (a, b, l);
        ea = r.a;
        eb = r.b;
        if (r.writeA) { pending[0] = r.a; has[0] = everPosted[0] = true; }
        if (r.writeB) { pending[1] = r.b; has[1] = everPosted[1] = true; }
    }
#endif
    void reset (float a, float b, bool l) { pair.reset (a, b, l); }
    void sample() {}
    bool begin (int c, float& value)
    {
        if (! has[c])
            return false;
        value = pending[c];
        has[c] = false;
        return true;
    }
    void land (int) {}
    bool busy() const { return has[0] || has[1]; }
};
#else
struct Engine
{
    LINK_NS::LinkMailbox box[2];
    Pair pair;
    Cfg cfg {};
    std::uint64_t writing[2] {};
    bool everPosted[2] { false, false };
    void setup (const Cfg& c)
    {
        cfg = c;
        pair.setRanges ({ c.low[0], c.high[0] }, { c.low[1], c.high[1] }, c.step);
        pair.setMailboxes (&box[0], &box[1]);
    }
    void reset (float a, float b, bool l) { pair.reset (a, b, l); }
    void sample() { pair.sample(); }
    void block (float a, float b, bool l, float& ea, float& eb)
    {
        const auto r = pair.update (a, b, l, 0);
        ea = r.a;
        eb = r.b;
        for (int c = 0; c < 2; ++c)
            if (box[c].post.load() != 0)
                everPosted[c] = true;
    }
    bool begin (int c, float& value)
    {
        std::uint64_t w = 0;
        if (! box[c].beginWrite (0, false, w))
            return false;
        writing[c] = w;
        value = cfg.low[c] + LINK_NS::LinkMailbox::valueOf (w) * (cfg.high[c] - cfg.low[c]);
        return true;
    }
    void land (int c) { box[c].endWrite (writing[c]); }
    bool busy() const
    {
        for (int c = 0; c < 2; ++c)
            if (box[c].post.load() != box[c].written.load() && box[c].post.load() != 0)
                return true;
        return false;
    }
};
#endif

enum class Kind { hostDrivesA, hostDrivesEither, chaos };

struct Outcome
{
    bool ok = true;
    std::string what;
    void fail (const std::string& message)
    {
        if (ok)
            what = message;
        ok = false;
    }
};

Outcome runScenario (const Cfg& cfg, Kind kind, std::uint64_t seed, int blocks, unsigned delay, unsigned hostEvery, bool toggleLink)
{
    Outcome out;
    std::mt19937_64 rng (seed);
    const auto roll = [&] (unsigned n) { return (unsigned) (rng() % n); };

    Engine eng;
    eng.setup (cfg);
    float raw[2] = { cfg.snap (0, -6.0f), cfg.snap (1, -1.0f) };
    int state[2] = { 0, 0 };          // message thread, per control: 0 idle, 1 named the write, 2 set the parameter
    float writeValue[2] = { 0, 0 };
    bool linked = true;
    eng.reset (raw[0], raw[1], linked);
    // The model of what the coupling rules give.
    float ideal[2] = { raw[0], raw[1] }, eff[2] = { raw[0], raw[1] };
    bool refLinked = true;

    int ramp = 0, rampDirection = 1, rampControl = 0;
    const auto hostSet = [&] (int c, float v, bool (&moved)[2], float (&before)[2], float (&target)[2])
    {
        v = cfg.snap (c, v);
        if (std::abs (v - raw[c]) < 2.5f * cfg.quantum (c))
            return;
        if (! moved[c])
            before[c] = raw[c];
        moved[c] = true;
        target[c] = v;
        raw[c] = v;
    };
    const auto advance = [&] (int c)
    {
        if (state[c] == 0)
        {
            float v = 0.0f;
            if (eng.begin (c, v))
            {
                writeValue[c] = cfg.snap (c, v);
                state[c] = 1;
            }
        }
        else if (state[c] == 1)
        {
            raw[c] = writeValue[c];
            state[c] = 2;
        }
        else
        {
            eng.land (c);
            state[c] = 0;
        }
    };

    const auto oneBlock = [&] (bool hostActive)
    {
        for (int c = 0; c < 2; ++c)
            if (roll (delay) == 0)
                advance (c);
        if (kind == Kind::chaos)
            for (int c = 0; c < 2; ++c)   // the parameter is set between a write being named and landing
                if (hostActive && roll (60) == 0)
                    raw[c] = cfg.snap (c, cfg.low[c] + (float) roll (1001) / 1000.0f * (cfg.high[c] - cfg.low[c]));

        bool moved[2] = { false, false };
        float before[2] = { 0, 0 }, target[2] = { 0, 0 };
        if (hostActive && (ramp > 0 || roll (hostEvery) == 0))
        {
            if (ramp == 0 && roll (4) == 0)
            {
                ramp = 5 + (int) roll (80);
                rampDirection = roll (2) ? 1 : -1;
                rampControl = kind == Kind::hostDrivesA ? 0 : (int) roll (2);
            }
            const int c = ramp > 0 ? rampControl : (kind == Kind::hostDrivesA ? 0 : (int) roll (2));
            const bool allowed = kind == Kind::chaos || state[c] == 0;
            if (allowed)
            {
                float v;
                if (ramp > 0)
                    v = raw[c] + (float) rampDirection * (float) (3 + roll (30)) * cfg.quantum (c);
                else if (roll (3) == 0)
                    v = cfg.low[c] + (float) roll (1001) / 1000.0f * (cfg.high[c] - cfg.low[c]);
                else
                {
                    const float sign = roll (2) ? 1.0f : -1.0f;   // named locals: the order of the draws is the same on every compiler
                    const unsigned steps = 3 + roll (60);
                    v = raw[c] + sign * (float) steps * cfg.quantum (c);
                }
                hostSet (c, v, moved, before, target);
                if (kind != Kind::hostDrivesA && roll (8) == 0 && (kind == Kind::chaos || state[1 - c] == 0))
                    hostSet (1 - c, cfg.low[1 - c] + (float) roll (1001) / 1000.0f * (cfg.high[1 - c] - cfg.low[1 - c]), moved, before, target);
            }
            if (ramp > 0)
                --ramp;
        }
        if (hostActive && toggleLink && roll (300) == 0)
            linked = ! linked;

        // The audio thread.
        eng.sample();
        float ea = 0.0f, eb = 0.0f;
        eng.block (raw[0], raw[1], linked, ea, eb);

        if (kind == Kind::chaos)
            return;
        // The model: what the rules give for what the host did.
        const bool relinked = linked != refLinked;
        refLinked = linked;
        const auto follow = [&] (int c) { eff[c] = ideal[c] = target[c]; };
        const auto couple = [&] (int c, float move)
        {
            ideal[c] = std::min (std::max (ideal[c] + move, cfg.low[c]), cfg.high[c]);
            eff[c] = cfg.snap (c, ideal[c]);
        };
        if (relinked || ! linked || (moved[0] && moved[1]))
        {
            for (int c = 0; c < 2; ++c)
                if (moved[c])
                    follow (c);
        }
        else if (moved[0] || moved[1])
        {
            const int c = moved[0] ? 0 : 1;
            const float move = target[c] - before[c];
            follow (c);
            couple (1 - c, move);
        }
        const float got[2] = { ea, eb };
        for (int c = 0; c < 2; ++c)
            if (std::abs (got[c] - eff[c]) > 1.2f * cfg.quantum (c))
                out.fail ("block: effective " + std::string (c ? "B " : "A ") + std::to_string (got[c]) + " but the rules give " + std::to_string (eff[c])
                          + " (host-driven control or partner out of step)");
        if (kind == Kind::hostDrivesA && eng.everPosted[0])
            out.fail ("the coupling posted a write for the control the host drives (echo)");
    };

    for (int b = 0; b < blocks && out.ok; ++b)
        oneBlock (true);

    // The host stops. The message thread catches up, however late.
    for (int step = 0; step < 100000 && out.ok; ++step)
    {
        for (int c = 0; c < 2; ++c)
            advance (c);
        oneBlock (false);
        if (state[0] == 0 && state[1] == 0 && ! eng.busy() && step > 8)
            break;
    }
    const float settled[2] = { raw[0], raw[1] };
    for (int b = 0; b < 400 && out.ok; ++b)
    {
        for (int c = 0; c < 2; ++c)
            advance (c);
        oneBlock (false);
    }
    for (int c = 0; c < 2 && out.ok; ++c)
        if (std::abs (raw[c] - settled[c]) > 0.5f * cfg.quantum (c))
            out.fail (std::string ("after the host stopped, the ") + (c ? "B" : "A") + " parameter went on moving: " + std::to_string (settled[c]) + " -> " + std::to_string (raw[c]));
    if (kind != Kind::chaos)
        for (int c = 0; c < 2 && out.ok; ++c)
            if (std::abs (raw[c] - eff[c]) > 1.2f * cfg.quantum (c))
                out.fail (std::string ("at rest the ") + (c ? "B" : "A") + " parameter shows " + std::to_string (raw[c]) + ", the effective value is " + std::to_string (eff[c]));
    return out;
}
} // namespace

int main()
{
    struct Setup
    {
        const char* name;
        Cfg cfg;
    };
#ifdef LINK_PRODUCT
    const Setup setups[] = { { "equal ranges, 0.1 dB step", { { -30.0f, -30.0f }, { 0.0f, 0.0f }, 0.1f / 30.0f } } };
#else
    const Setup setups[] = { { "different ranges, 0.0001 step", { { -30.0f, -20.0f }, { 0.0f, 0.0f }, 1.0e-4f } } };
#endif
    const unsigned delays[] = { 1, 2, 7, 50, 400, 3000, 100000 };
    const unsigned hostEvery[] = { 1, 2, 5, 20, 200 };
    int failures = 0, runs = 0;
    long long byKind[3] = { 0, 0, 0 };
    std::string firstFailure[3];
    for (const auto& setup : setups)
        for (int k = 0; k < 3; ++k)
            for (int i = 0; i < LINK_RUNS; ++i)
            {
                const auto kind = (Kind) k;
                const std::uint64_t seed = 1000003ull * (std::uint64_t) (k + 1) + (std::uint64_t) i * 7919ull;
                const auto delay = delays[i % 7];
                const auto every = hostEvery[(i / 7) % 5];
                const bool toggle = (i / 35) % 2 == 1;
                const auto result = runScenario (setup.cfg, kind, seed, 3000, delay, every, toggle);
                ++runs;
                if (! result.ok)
                {
                    ++failures;
                    ++byKind[k];
                    if (firstFailure[k].empty())
                        firstFailure[k] = std::string ("seed ") + std::to_string (seed) + ", write delay 1 in " + std::to_string (delay) + " blocks, host event 1 in "
                                          + std::to_string (every) + (toggle ? ", Link toggled" : "") + ": " + result.what;
                }
            }
    static const char* names[3] = { "host drives A", "host drives either", "chaos (host and our write race)" };
    for (int k = 0; k < 3; ++k)
        std::printf ("%-34s %lld failing of %d%s%s\n", names[k], byKind[k], LINK_RUNS, firstFailure[k].empty() ? "" : "\n    first: ", firstFailure[k].c_str());
    std::printf ("linked pair test: %d of %d scenarios failed\n", failures, runs);
    return failures == 0 ? 0 : 1;
}
