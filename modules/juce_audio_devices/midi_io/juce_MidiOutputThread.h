/*
  ==============================================================================

   This file is part of the JUCE framework.
   Copyright (c) Raw Material Software Limited

   JUCE is an open source framework subject to commercial or open source
   licensing.

   By downloading, installing, or using the JUCE framework, or combining the
   JUCE framework with any other source code, object code, content or any other
   copyrightable work, you agree to the terms of the JUCE End User Licence
   Agreement, and all incorporated terms including the JUCE Privacy Policy and
   the JUCE Website Terms of Service, as applicable, which will bind you. If you
   do not agree to the terms of these agreements, we will not license the JUCE
   framework to you, and you must discontinue the installation or download
   process and cease use of the JUCE framework.

   JUCE End User Licence Agreement: https://juce.com/legal/juce-8-licence/
   JUCE Privacy Policy: https://juce.com/juce-privacy-policy
   JUCE Website Terms of Service: https://juce.com/juce-website-terms-of-service/

   Or:

   You may also use this code under the terms of the AGPLv3:
   https://www.gnu.org/licenses/agpl-3.0.en.html

   THE JUCE FRAMEWORK IS PROVIDED "AS IS" WITHOUT ANY WARRANTY, AND ALL
   WARRANTIES, WHETHER EXPRESSED OR IMPLIED, INCLUDING WARRANTY OF
   MERCHANTABILITY OR FITNESS FOR A PARTICULAR PURPOSE, ARE DISCLAIMED.

  ==============================================================================
*/

#if JUCE_MAC || JUCE_IOS
 #include <mach/mach.h>
 #include <mach/semaphore.h>
#endif

namespace juce
{

/**
    @internal

    Sends MIDI messages at the times they're due, on a thread of its own.

    addEvent() doesn't take a lock the thread holds, allocate, or wait, so the audio thread can call
    it: messages go through a FIFO of a fixed size, as raw bytes. One that doesn't fit is dropped.

    @tags{Audio}
*/
class MidiOutputThread final : private Thread
{
public:
    using OutputCallback = std::function<void (const MidiMessage&)>;

    explicit MidiOutputThread (OutputCallback&& c)
        : Thread (SystemStats::getJUCEVersion() + ": MIDI Out"),
          outputCallback (std::move (c))
    {
        jassert (outputCallback != nullptr);
    }

    ~MidiOutputThread() override   { stop(); }

    void start()
    {
        if (isRunning())
            return;

        bytes.resize ((size_t) fifo.getTotalSize());

        // From before it was stopped. Here rather than on the thread, which could be after the first
        // new one is added
        pending.clear();
        fifo.finishedRead (fifo.getNumReady());
        clearRequested = false;

        running = true;
        startThread (Priority::high);
    }

    /** What's still waiting isn't sent. */
    void stop()
    {
        running = false;
        signalThreadShouldExit();
        wake.signal();
        stopThread (-1);
    }

    bool isRunning() const noexcept   { return running; }

    void clearAllPendingMessages() noexcept
    {
        clearRequested = true;
        wake.signal();
    }

    /** To be sent at a time as Time::getMillisecondCounterHiRes() counts it. Returns false if there
        was no room for it. */
    bool addEvent (const uint8* data, int numBytes, double time) noexcept
    {
        // You've got to call start() for this to actually work.
        jassert (isRunning());

        if (numBytes <= 0 || ! isRunning())
            return false;

        {
            // Only between threads that add messages at once: the one sending them never takes it
            const SpinLock::ScopedLockType lock { writers };
            const Header header { time, numBytes };
            const auto total = (int) sizeof (header) + numBytes;

            if (fifo.getFreeSpace() < total)
                return false;

            const auto scope = fifo.write (total);
            const auto put = [&] (int index, int offset, int num)
            {
                // From the header, then from the message
                for (int i = 0; i < num; ++i)
                {
                    const auto at = offset + i;
                    bytes[(size_t) (index + i)] = at < (int) sizeof (header) ? reinterpret_cast<const uint8*> (&header)[at]
                                                                             : data[at - (int) sizeof (header)];
                }
            };

            put (scope.startIndex1, 0, scope.blockSize1);
            put (scope.startIndex2, scope.blockSize1, scope.blockSize2);
        }

        wake.signal();
        return true;
    }

private:
    struct Header
    {
        double time;
        int numBytes;
    };

   #if JUCE_MAC || JUCE_IOS
    // Signalling one doesn't take a lock in user space, so the audio thread can do it
    class Semaphore
    {
    public:
        Semaphore()   { semaphore_create (mach_task_self(), &semaphore, SYNC_POLICY_FIFO, 0); }
        ~Semaphore()  { semaphore_destroy (mach_task_self(), semaphore); }

        void signal() noexcept   { semaphore_signal (semaphore); }
        void wait() noexcept     { semaphore_wait (semaphore); }

        void wait (double ms) noexcept
        {
            const auto ns = (int64) (ms * 1.0e6);
            semaphore_timedwait (semaphore, { (unsigned int) (ns / 1000000000), (clock_res_t) (ns % 1000000000) });
        }

    private:
        semaphore_t semaphore {};
    };
   #else
    class Semaphore
    {
    public:
        void signal() noexcept          { event.signal(); }
        void wait() noexcept            { event.wait (-1.0); }
        void wait (double ms) noexcept  { event.wait (ms); }

    private:
        WaitableEvent event;
    };
   #endif

    void copyOut (void* dest, int num)
    {
        const auto scope = fifo.read (num);
        auto* d = static_cast<uint8*> (dest);
        std::copy_n (bytes.data() + scope.startIndex1, scope.blockSize1, d);
        std::copy_n (bytes.data() + scope.startIndex2, scope.blockSize2, d + scope.blockSize1);
    }

    void takeNewMessages()
    {
        while (fifo.getNumReady() > 0)
        {
            Header header;
            copyOut (&header, (int) sizeof (header));
            incoming.resize ((size_t) header.numBytes);
            copyOut (incoming.data(), header.numBytes);
            pending.emplace (header.time, MidiMessage { incoming.data(), header.numBytes, header.time });
        }
    }

    void run() override
    {
        while (! threadShouldExit())
        {
            takeNewMessages();

            if (clearRequested.exchange (false))
                pending.clear();

            if (pending.empty())
            {
                wake.wait();
                continue;
            }

            const auto next = pending.begin();
            const auto remaining = next->first - Time::getMillisecondCounterHiRes();

            // Woken early if there's another message, which may be due before this one. The last
            // moments are waited out without sleeping, which could take too long
            if (remaining > 2.0)
            {
                wake.wait (remaining - 1.5);
                continue;
            }

            if (remaining > 0.0)
            {
                Thread::yield();
                continue;
            }

            if (remaining > -200.0)
                outputCallback (next->second);

            pending.erase (next);
        }
    }

    static constexpr int capacity = 1 << 17;

    AbstractFifo fifo { capacity };
    std::vector<uint8> bytes, incoming;
    SpinLock writers;
    Semaphore wake;
    std::atomic<bool> running { false }, clearRequested { false };
    std::multimap<double, MidiMessage> pending;   // those due at the same time stay in order
    OutputCallback outputCallback;
};

} // namespace juce
