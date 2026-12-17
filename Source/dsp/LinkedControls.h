// Threshold and Ceiling with the Link coupling: while the link is on,
// moving either control moves the other by the same amount in its own units. The host's
// parameters hold the values that were requested; the limiter gets the effective ones. When the
// coupling moves a control, its value is posted to the message thread, which writes it to the
// parameter, so the host, the editor and a saved state agree. Turning the link on or off takes the
// pair as it stands as the baseline, so it never jumps. Pure arithmetic and atomics, no JUCE, no
// allocation, no lock: it runs on the audio thread.
//
// The one thing that must be exact is telling our own write apart from a move by the host or the
// user, however late it arrives: reading it as a move would couple it back into the partner. So a
// control has at most one write in flight, and the message thread names it before it touches the
// parameter (LinkMailbox). A value that shows up while that write is in flight and equals it is
// ours, whatever happened in between; any other value is somebody else's and is followed at once.
// There is no timeout: nothing here depends on how many blocks run before the message thread does.
#pragma once

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>

namespace limiter1
{
/** The hand-over for one parameter the coupling writes, between the audio thread and the message
    thread. A token names a value to write (epoch, sequence and the value, normalised 0..1);
    0 is none. */
class LinkMailbox
{
public:
    static std::uint64_t token (std::uint32_t epoch, std::uint32_t sequence, float value) noexcept
    {
        std::uint32_t bits;
        std::memcpy (&bits, &value, sizeof bits);
        return (std::uint64_t) (epoch & 0xffffu) << 48 | (std::uint64_t) (sequence & 0xffffu) << 32 | bits;
    }
    static float valueOf (std::uint64_t t) noexcept
    {
        const auto bits = (std::uint32_t) (t & 0xffffffffu);
        float value;
        std::memcpy (&value, &bits, sizeof value);
        return value;
    }
    static std::uint32_t epochOf (std::uint64_t t) noexcept { return (std::uint32_t) (t >> 48); }

    //== Message thread ===========================================================
    /** Starts writing the posted value if no write is in flight and the post is current: names
        it in `written`, and the caller then sets the parameter and calls endWrite(). A post
        from before `epoch` (or any post while `held`) is dropped. */
    bool beginWrite (std::uint32_t epoch, bool held, std::uint64_t& writing) noexcept
    {
        const auto w = written.load (std::memory_order_acquire);
        if (w != 0 && acked.load (std::memory_order_acquire) != w)
            return false;   // one write at a time: the audio thread triggers again when it has seen it
        auto p = post.load (std::memory_order_acquire);
        if (p == 0 || p == w)
            return false;
        if (held || epochOf (p) != (epoch & 0xffffu))
        {
            post.compare_exchange_strong (p, 0, std::memory_order_acq_rel);
            return false;
        }
        written.store (p, std::memory_order_release);
        // The name is visible before any change of the parameter is.
        std::atomic_thread_fence (std::memory_order_seq_cst);
        writing = p;
        return true;
    }
    /** After the parameter was set. */
    void endWrite (std::uint64_t writing) noexcept { landed.store (writing, std::memory_order_release); }

    /** beginWrite(), set (called with the normalised value), endWrite(). */
    template <class Set>
    void flush (std::uint32_t epoch, bool held, Set&& set)
    {
        std::uint64_t writing = 0;
        if (beginWrite (epoch, held, writing))
        {
            set (valueOf (writing));
            endWrite (writing);
        }
    }

    //== Audio thread =============================================================
    std::atomic<std::uint64_t> post { 0 };      // audio -> message: the value to write, latest only
    std::atomic<std::uint64_t> written { 0 };   // message -> audio: the post being (or last) written
    std::atomic<std::uint64_t> landed { 0 };    // message -> audio: set once the parameter holds it
    std::atomic<std::uint64_t> acked { 0 };     // audio -> message: `written` has been seen
};

class LinkedPair
{
public:
    struct Range
    {
        float low = 0.0f, high = 1.0f;
    };

    struct Result
    {
        float a, b;     // effective values for the module
        bool trigger;   // the message thread has something to write: run it
    };

    /** `step` is the parameter's resolution as a fraction of its range: a value posted is
        rounded to it, so what the module uses is what the parameter will hold. */
    void setRanges (Range first, Range second, float step) noexcept
    {
        a.configure (first, step);
        b.configure (second, step);
    }
    void setMailboxes (LinkMailbox* first, LinkMailbox* second) noexcept
    {
        a.box = first;
        b.box = second;
    }

    /** The pair as it stands is the baseline: nothing moves, nothing is waiting to be written. */
    void reset (float first, float second, bool linked) noexcept
    {
        a.reset (first);
        b.reset (second);
        wasLinked = linked;
    }

    /** Call before the parameters are read for update(): a write that reports itself landed
        must then show in them. */
    void sample() noexcept
    {
        a.sample();
        b.sample();
    }

    /** Once per block with the parameters' current values. `epoch` changes whenever the message
        thread sets several controls at once: posts from before it are never written. */
    Result update (float first, float second, bool linked, std::uint32_t epoch = 0) noexcept
    {
        a.epoch = b.epoch = epoch;
        std::atomic_thread_fence (std::memory_order_seq_cst);   // parameters read, now what the message thread named
        const bool aMoved = a.observe (first);
        const bool bMoved = b.observe (second);
        const bool relinked = linked != wasLinked;
        wasLinked = linked;

        if (relinked || ! linked || (aMoved && bMoved))
        {
            // Not coupled: the pair as it stands is the baseline, so a Link change never jumps
            // and a pair changed at once (a preset, two automation lanes) is taken as it is.
            aMoved ? a.follow() : a.keep();
            bMoved ? b.follow() : b.keep();
        }
        else if (aMoved)
        {
            const float move = a.requested - a.previous;
            a.follow();
            b.couple (move);
        }
        else if (bMoved)
        {
            const float move = b.requested - b.previous;
            b.follow();
            a.couple (move);
        }
        const bool triggerA = a.service(), triggerB = b.service();
        return { a.effective, b.effective, triggerA || triggerB };
    }

private:
    struct Control
    {
        float low = 0.0f, high = 1.0f, quantum = 1.0e-4f, tolerance = 6.0e-5f;
        LinkMailbox* box = nullptr;
        float requested = 0.0f, effective = 0.0f;
        float ideal = 0.0f;                       // effective before it was rounded to the step: moves add up exactly
        float previous = 0.0f;                    // the value the parameter showed when it last settled
        float echoed = std::nanf ("");            // the last write of ours that came back
        bool dirty = false;                       // effective is not (known to be) what the parameter shows
        std::uint64_t posted = 0;                 // the post waiting for, or last given to, the message thread
        std::uint64_t handled = 0;                // the last write of ours that was seen
        std::uint64_t landedSeen = 0;             // `landed` as it was before the parameter was read
        std::uint64_t triggered = 0;              // the post the message thread was last asked to write
        std::uint32_t sequence = 0, epoch = 0;

        void configure (Range range, float step) noexcept
        {
            low = range.low;
            high = range.high;
            quantum = std::max (1.0e-9f, step * (high - low));
            tolerance = 0.6f * quantum;
        }

        bool near (float x, float y) const noexcept { return std::abs (x - y) <= tolerance; }
        float fromNormalised (float n) const noexcept { return low + n * (high - low); }

        void reset (float value) noexcept
        {
            requested = effective = ideal = previous = value;
            echoed = std::nanf ("");
            dirty = false;
            posted = triggered = 0;
            box->post.store (0, std::memory_order_release);
            handled = box->written.load (std::memory_order_acquire);
            box->acked.store (handled, std::memory_order_release);
        }

        void sample() noexcept { landedSeen = box->landed.load (std::memory_order_acquire); }

        /** Records the parameter's value; true when somebody else (the host, the user) moved it. */
        bool observe (float value) noexcept
        {
            requested = value;
            const auto w = box->written.load (std::memory_order_acquire);
            if (w != 0 && w != handled)
            {
                // A write of ours is in flight.
                if (near (value, fromNormalised (LinkMailbox::valueOf (w))))
                {
                    // Our own, however late it is and whatever happened since.
                    resolve (w);
                    echoed = fromNormalised (LinkMailbox::valueOf (w));
                    previous = value;
                    if (! near (echoed, effective))
                        dirty = true;   // the value moved on since, or somebody else's was overwritten: send what is wanted
                    return false;
                }
                if (landedSeen == w)
                {
                    // It was set, and the parameter has been changed since: what it showed
                    // before that change was our value.
                    resolve (w);
                    previous = fromNormalised (LinkMailbox::valueOf (w));
                }
                else if (near (value, previous))
                    return false;                // not set yet
                // else changed by somebody else before our write landed: followed below, and
                // our write stays in flight until it shows
            }
            return ! near (value, previous);
        }

        void resolve (std::uint64_t w) noexcept
        {
            handled = w;
            triggered = 0;   // a post that waited for this may go now
            box->acked.store (w, std::memory_order_release);
        }

        /** Somebody else set the parameter: that is the value from here on. */
        void follow() noexcept
        {
            effective = ideal = previous = requested;
            echoed = std::nanf ("");
            dirty = false;
            if (posted != 0)
            {
                box->post.store (0, std::memory_order_release);   // never overwrite what they set
                posted = 0;
            }
        }

        /** Not moved by anybody: a value of ours that is on its way stays. */
        void keep() noexcept
        {
            if (! dirty)
                effective = previous = requested;
        }

        void post (float value) noexcept
        {
            sequence = sequence % 0xffffu + 1u;
            posted = LinkMailbox::token (epoch, sequence, (value - low) / (high - low));
            box->post.store (posted, std::memory_order_release);
        }

        /** Moves the effective value by `move`; it is posted when it changes. */
        void couple (float move) noexcept
        {
            const float exact = std::clamp (ideal + move, low, high);
            const float next = std::clamp (low + std::round ((exact - low) / quantum) * quantum, low, high);
            ideal = exact;
            if (std::abs (next - effective) <= 0.25f * quantum)
                return;
            effective = next;
            dirty = true;
            post (next);
        }

        /** Keeps a value that the parameter does not show on its way to it; true when the
            message thread should run. */
        bool service() noexcept
        {
            if (! dirty)
                return false;
            const auto w = box->written.load (std::memory_order_acquire);
            const bool inFlight = w != 0 && w != handled;
            if (! inFlight && (near (requested, effective) || near (echoed, effective)))
            {
                dirty = false;
                return false;
            }
            if (! inFlight && (posted == 0 || posted == handled))
                post (effective);   // what was written is not the value any more (or was overwritten): send it again
            if (inFlight || posted == triggered)
                return false;
            triggered = posted;
            return true;
        }
    };

    Control a, b;
    bool wasLinked = false;
};

/** Threshold and Ceiling as one product sees them: two controls with the same range. The audio
    thread calls sample(), reads the parameters, calls update(); the message thread calls flush()
    from its AsyncUpdater. invalidate() (message thread) drops what was posted before a state was
    restored. */
class LinkedControls
{
public:
    struct Result
    {
        float thresholdDb, ceilingDb;   // effective values for the limiter
        bool trigger;                   // the message thread has something to write: run it
    };

    /** Both controls range over low..high in steps of `stepDb`. */
    void setRange (float low, float high, float stepDb = 0.1f) noexcept
    {
        pair.setRanges ({ low, high }, { low, high }, stepDb / (high - low));
        pair.setMailboxes (&box[0], &box[1]);
    }
    void reset (float thresholdDb, float ceilingDb, bool linked) noexcept { pair.reset (thresholdDb, ceilingDb, linked); }
    void sample() noexcept { pair.sample(); }
    Result update (float thresholdDb, float ceilingDb, bool linked) noexcept
    {
        const auto r = pair.update (thresholdDb, ceilingDb, linked, epoch.load (std::memory_order_acquire));
        return { r.a, r.b, r.trigger };
    }
    void invalidate() noexcept { epoch.fetch_add (1, std::memory_order_acq_rel); }

    /** Message thread: sets each parameter whose value is waiting (normalised 0..1). */
    template <class SetThreshold, class SetCeiling>
    void flush (SetThreshold&& setThreshold, SetCeiling&& setCeiling)
    {
        const auto e = epoch.load (std::memory_order_acquire);
        box[0].flush (e, false, setThreshold);
        box[1].flush (e, false, setCeiling);
    }

private:
    LinkMailbox box[2];
    LinkedPair pair;
    std::atomic<std::uint32_t> epoch { 1 };
};
} // namespace limiter1
