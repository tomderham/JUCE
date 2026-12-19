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
 #include <mach/thread_policy.h>
 #include <sys/sysctl.h>
#endif

#if JUCE_INTEL
 #include <immintrin.h>
#endif

namespace juce
{

namespace AudioGraphWorkersDetail
{
    // A hint to the core that this thread is spinning, so a hyperthread sharing it runs, and it
    // draws less power
    static inline void pause() noexcept
    {
       #if JUCE_INTEL
        _mm_pause();
       #elif JUCE_ARM && (JUCE_CLANG || JUCE_GCC)
        __asm__ __volatile__ ("yield");
       #endif
    }

   #if JUCE_MAC || JUCE_IOS
    // Signalling one doesn't take a lock in user space, so the audio thread can do it
    class Semaphore
    {
    public:
        Semaphore()   { semaphore_create (mach_task_self(), &semaphore, SYNC_POLICY_FIFO, 0); }
        ~Semaphore()  { semaphore_destroy (mach_task_self(), semaphore); }

        void signal() noexcept  { semaphore_signal (semaphore); }
        void wait() noexcept    { semaphore_wait (semaphore); }

    private:
        semaphore_t semaphore {};
    };

    // The workers' real-time scheduling, set again when the device's block changes. As JUCE's
    // Thread::startRealtimeThread() sets it, with the block's duration as the processing time
    static void setRealtimeScheduling (double blockMs)
    {
        const auto ticks = (uint32_t) Time::secondsToHighResolutionTicks (jlimit (0.5, 50.0, blockMs) / 1000.0);

        thread_time_constraint_policy_data_t policy;
        policy.period = 0;
        policy.computation = ticks;
        policy.constraint = ticks;
        policy.preemptible = true;

        thread_policy_set (pthread_mach_thread_np (pthread_self()),
                           THREAD_TIME_CONSTRAINT_POLICY,
                           (thread_policy_t) &policy,
                           THREAD_TIME_CONSTRAINT_POLICY_COUNT);
    }
   #else
    class Semaphore
    {
    public:
        void signal() noexcept
        {
            {
                const std::scoped_lock lock { mutex };
                ++count;
            }

            condition.notify_one();
        }

        void wait() noexcept
        {
            std::unique_lock lock { mutex };
            condition.wait (lock, [this] { return count > 0; });
            --count;
        }

    private:
        std::mutex mutex;
        std::condition_variable condition;
        int count = 0;
    };

    static void setRealtimeScheduling (double) {}
   #endif

    /*  The tasks ready to run, in one block. Each task is pushed at most once a block, so there's a
        slot for every task and it never wraps. Where to take from next is tagged with the block's
        number, so a thread still looking from an earlier block can't take from this one's.
    */
    class ReadyQueue
    {
    public:
        ReadyQueue() : slots (new std::atomic<int32> [AudioGraphWorkers::maxTasks])
        {
            for (int i = 0; i < AudioGraphWorkers::maxTasks; ++i)
                slots[(size_t) i].store (-1, std::memory_order_relaxed);
        }

        // The rendering thread, before it publishes the block
        void reset (uint32 block) noexcept
        {
            const auto used = jmin ((uint32) AudioGraphWorkers::maxTasks, writeIndex.load (std::memory_order_relaxed));

            for (uint32 i = 0; i < used; ++i)
                slots[i].store (-1, std::memory_order_relaxed);

            writeIndex.store (0, std::memory_order_relaxed);
            readPosition.store ((uint64) block << 32, std::memory_order_release);
        }

        void push (int task) noexcept
        {
            const auto index = writeIndex.fetch_add (1, std::memory_order_acq_rel);
            jassert (index < (uint32) AudioGraphWorkers::maxTasks);
            slots[index].store ((int32) task, std::memory_order_release);
        }

        // A task of this block, or -1 if none is ready
        int pop (uint32 block) noexcept
        {
            auto position = readPosition.load (std::memory_order_acquire);

            for (;;)
            {
                if ((uint32) (position >> 32) != block)
                    return -1;

                const auto index = (uint32) position;

                if (index >= writeIndex.load (std::memory_order_acquire))
                    return -1;

                // Claimed by a push that hasn't stored its task yet: it's about to
                auto task = slots[index].load (std::memory_order_acquire);

                while (task < 0)
                {
                    pause();

                    if (readPosition.load (std::memory_order_acquire) != position)
                        break;

                    task = slots[index].load (std::memory_order_acquire);
                }

                if (task >= 0 && readPosition.compare_exchange_weak (position, position + 1,
                                                                     std::memory_order_acq_rel,
                                                                     std::memory_order_acquire))
                    return task;

                if (task < 0)
                    position = readPosition.load (std::memory_order_acquire);
            }
        }

        bool hasWork (uint32 block) const noexcept
        {
            const auto position = readPosition.load (std::memory_order_acquire);
            return (uint32) (position >> 32) == block
                && (uint32) position < writeIndex.load (std::memory_order_acquire);
        }

    private:
        std::unique_ptr<std::atomic<int32>[]> slots;
        std::atomic<uint32> writeIndex { 0 };
        std::atomic<uint64> readPosition { 0 };
    };
} // namespace AudioGraphWorkersDetail

//==============================================================================
class AudioGraphWorkers::Pimpl
{
public:
    explicit Pimpl (int numWorkersIn)
        : pending (new std::atomic<uint32> [maxTasks])
    {
        for (int i = 0; i < maxTasks; ++i)
            pending[(size_t) i].store (0, std::memory_order_relaxed);

        for (int i = 0; i < jmax (0, numWorkersIn); ++i)
            workers.push_back (std::make_unique<Worker> (*this, i));

        for (auto& w : workers)
            w->startRealtimeThread (Thread::RealtimeOptions{}.withApproximateAudioProcessingTime (512, 48000.0));
    }

    ~Pimpl()
    {
        for (auto& w : workers)
            w->signalThreadShouldExit();

        for (size_t i = 0; i < workers.size(); ++i)
            wakeUp.signal();

        for (auto& w : workers)
            w->stopThread (-1);
    }

    int getNumWorkers() const noexcept  { return (int) workers.size(); }

    void setDeviceDetails (const AudioWorkgroup& workgroup, double sampleRate, int blockSize)
    {
        {
            const SpinLock::ScopedLockType lock { detailsLock };
            deviceWorkgroup = workgroup;
            blockMs = sampleRate > 0.0 && blockSize > 0 ? 1000.0 * blockSize / sampleRate : 10.0;
        }

        detailsVersion.fetch_add (1, std::memory_order_release);

        // The sleeping workers take them up now, rather than on the first block that needs them,
        // where joining the workgroup and setting their scheduling would be in the way
        while (claimSleeper())
        {
            lastSignalTicks.store (Time::getHighResolutionTicks(), std::memory_order_relaxed);
            wakeUp.signal();
        }
    }

    bool run (const TaskGraph& graph, int maxHelpers) noexcept
    {
        if (graph.numTasks <= 0)
            return true;

        if (graph.numTasks > maxTasks)
            return false;

        const auto block = ++blockNumber;

        for (int t = 0; t < graph.numTasks; ++t)
            pending[(size_t) t].store (graph.numPredecessors[t], std::memory_order_relaxed);

        remaining.store ((uint32) graph.numTasks, std::memory_order_relaxed);
        currentGraph = &graph;
        helpersAllowed = jlimit (0, (int) workers.size(), maxHelpers);

        pinnedQueue.reset (block);
        readyQueue.reset (block);   // publishes the block to the workers, with the above
        currentBlock.store (block, std::memory_order_release);

        int numPinnedRoots = 0, numOtherRoots = 0;

        for (int i = 0; i < graph.numRoots; ++i)
        {
            const auto root = (int) graph.roots[i];
            const auto pinnedRoot = graph.pinned[root] != 0;
            (pinnedRoot ? pinnedQueue : readyQueue).push (root);
            ++(pinnedRoot ? numPinnedRoots : numOtherRoots);
        }

        // A helper for each root this thread won't take itself: it takes a pinned one first, if
        // there is one. The tasks the roots free wake more as they're freed
        wakeHelpers (numPinnedRoots > 0 ? numOtherRoots : numOtherRoots - 1);

        // The rendering thread takes its share too, and is the only one to run pinned tasks
        for (;;)
        {
            auto task = pinnedQueue.pop (block);

            if (task < 0)
                task = readyQueue.pop (block);

            if (task >= 0)
            {
                runFrom (task, true, block);
                continue;
            }

            if (remaining.load (std::memory_order_acquire) == 0)
                break;

            AudioGraphWorkersDetail::pause();
        }

        // Each block's numbers, from the rendering thread only, so plain adds will do
        stats.parallelBlocks.fetch_add (1, std::memory_order_relaxed);
        stats.tasksTotal.fetch_add ((uint64) graph.numTasks, std::memory_order_relaxed);
        return true;
    }

    Stats getStats() const noexcept
    {
        Stats s;
        s.parallelBlocks = stats.parallelBlocks.load (std::memory_order_relaxed);
        s.tasksOnWorkers = stats.tasksOnWorkers.load (std::memory_order_relaxed);
        s.tasksTotal = stats.tasksTotal.load (std::memory_order_relaxed);
        s.wakes = stats.wakes.load (std::memory_order_relaxed);
        s.maxWakeMicroseconds = stats.maxWakeMicroseconds.load (std::memory_order_relaxed);

        const auto totalUs = stats.totalWakeMicroseconds.load (std::memory_order_relaxed);
        s.meanWakeMicroseconds = s.wakes > 0 ? (double) totalUs / (double) s.wakes : 0.0;

        for (auto& w : workers)
            s.workersInWorkgroup += w->isInWorkgroup() ? 1 : 0;

        return s;
    }

    void resetStats() noexcept
    {
        stats.parallelBlocks.store (0, std::memory_order_relaxed);
        stats.tasksOnWorkers.store (0, std::memory_order_relaxed);
        stats.tasksTotal.store (0, std::memory_order_relaxed);
        stats.wakes.store (0, std::memory_order_relaxed);
        stats.maxWakeMicroseconds.store (0, std::memory_order_relaxed);
        stats.totalWakeMicroseconds.store (0, std::memory_order_relaxed);
    }

private:
    //==============================================================================
    class Worker final : public Thread
    {
    public:
        Worker (Pimpl& o, int index) : Thread ("Audio Graph Worker " + String (index + 1)), owner (o) {}

        void run() override
        {
            while (! threadShouldExit())
            {
                takeUpDeviceDetails();

                const auto block = owner.currentBlock.load (std::memory_order_acquire);
                const auto task = owner.readyQueue.pop (block);

                if (task >= 0)
                {
                    spinStart = 0;

                    // Per run, as a plug-in could change it
                    const ScopedNoDenormals noDenormals;

                   #if JUCE_MAC || JUCE_IOS
                    JUCE_AUTORELEASEPOOL
                   #endif
                    {
                        owner.runFrom (task, false, block);
                    }

                    continue;
                }

                // Nothing to take: spin a moment, for the tasks a join is about to free, then sleep.
                // Not once the block is done: nothing comes until the next one, which wakes the
                // workers it wants, and spinning at the end of every block costs a few percent of
                // a core even when the graph is idle
                const auto now = Time::getHighResolutionTicks();

                if (spinStart == 0)
                    spinStart = now;

                if (owner.remaining.load (std::memory_order_acquire) != 0
                    && Time::highResolutionTicksToSeconds (now - spinStart) < spinSeconds)
                {
                    AudioGraphWorkersDetail::pause();
                    continue;
                }

                spinStart = 0;
                owner.sleepers.fetch_add (1, std::memory_order_seq_cst);
                std::atomic_thread_fence (std::memory_order_seq_cst);

                // Work published after this looked, but before it counted itself as sleeping,
                // would otherwise wait for the next wake
                const auto latest = owner.currentBlock.load (std::memory_order_seq_cst);

                // Counted out again by whoever wakes a sleeper, so each sleeper is signalled once at
                // most. If one has already been claimed, its signal is on its way: this takes it
                if ((owner.readyQueue.hasWork (latest) || threadShouldExit()) && owner.claimSleeper())
                    continue;

                owner.wakeUp.wait();
                owner.noteWake();
            }

            workgroupToken = WorkgroupToken{};
        }

        bool isInWorkgroup() const noexcept  { return inWorkgroup.load (std::memory_order_relaxed); }

    private:
        void takeUpDeviceDetails()
        {
            const auto version = owner.detailsVersion.load (std::memory_order_acquire);

            if (version == seenDetailsVersion)
                return;

            AudioWorkgroup workgroup;
            double workerBlockMs = 10.0;

            {
                // A real-time thread doesn't wait on the message thread: if it holds the lock, the
                // details are taken up next time round
                const SpinLock::ScopedTryLockType lock { owner.detailsLock };

                if (! lock.isLocked())
                    return;

                workgroup = owner.deviceWorkgroup;
                workerBlockMs = owner.blockMs;
            }

            seenDetailsVersion = version;

            AudioGraphWorkersDetail::setRealtimeScheduling (workerBlockMs);

            // Leaves the last device's workgroup, if any, before joining this one
            workgroupToken = WorkgroupToken{};

            if (workgroup)
                workgroup.join (workgroupToken);

            inWorkgroup.store (workgroupToken.getTokenProvider() != nullptr, std::memory_order_relaxed);
        }

        static constexpr double spinSeconds = 30.0e-6;

        Pimpl& owner;
        WorkgroupToken workgroupToken;
        std::atomic<bool> inWorkgroup { false };
        uint32 seenDetailsVersion = 0;
        int64 spinStart = 0;
    };

    //==============================================================================
    // Runs the task, then whichever of the tasks it frees is most urgent, and so on, handing the
    // others it frees to the queues
    void runFrom (int task, bool onRenderingThread, uint32 block) noexcept
    {
        const auto& graph = *currentGraph;
        ignoreUnused (block);

        while (task >= 0)
        {
            graph.runTask (graph.context, task);

            if (! onRenderingThread)
                stats.tasksOnWorkers.fetch_add (1, std::memory_order_relaxed);

            int next = -1, numPushed = 0;

            for (auto i = graph.successorStarts[task]; i < graph.successorStarts[task + 1]; ++i)
            {
                const auto successor = (int) graph.successors[i];

                if (pending[(size_t) successor].fetch_sub (1, std::memory_order_acq_rel) != 1)
                    continue;

                if (graph.pinned[successor] != 0)
                {
                    if (onRenderingThread && next < 0)
                    {
                        next = successor;
                    }
                    else
                    {
                        pinnedQueue.push (successor);
                    }

                    continue;
                }

                if (next < 0)
                {
                    next = successor;
                }
                else if (graph.pinned[next] == 0 && graph.priority[successor] > graph.priority[next])
                {
                    readyQueue.push (next);
                    ++numPushed;
                    next = successor;
                }
                else
                {
                    readyQueue.push (successor);
                    ++numPushed;
                }
            }

            wakeHelpers (numPushed);

            // The last this thread touches of the task. The task it goes on to keeps the count
            // above zero, so the block can't end, and the graph go away, while it runs
            remaining.fetch_sub (1, std::memory_order_acq_rel);
            task = next;
        }
    }

    // Wakes up to this many sleeping workers, while fewer than the block allows are awake. Not
    // a budget for the block: a worker that went back to sleep while the graph was one chain can
    // be woken again when it branches
    void wakeHelpers (int wanted) noexcept
    {
        if (wanted <= 0)
            return;

        // Pairs with the worker's fence after it counts itself as sleeping: either it sees the
        // work just published, or this sees it sleeping
        std::atomic_thread_fence (std::memory_order_seq_cst);

        for (int i = 0; i < wanted; ++i)
        {
            const auto awake = (int) workers.size() - sleepers.load (std::memory_order_seq_cst);

            if (awake >= helpersAllowed || ! claimSleeper())
                return;

            lastSignalTicks.store (Time::getHighResolutionTicks(), std::memory_order_relaxed);
            wakeUp.signal();
        }
    }

    // Counts one sleeping worker out, for whoever then signals it (or, if it's the worker itself
    // backing out, for no signal). False if none is left to claim
    bool claimSleeper() noexcept
    {
        auto count = sleepers.load (std::memory_order_seq_cst);

        while (count > 0)
            if (sleepers.compare_exchange_weak (count, count - 1, std::memory_order_seq_cst))
                return true;

        return false;
    }

    void noteWake() noexcept
    {
        const auto signalled = lastSignalTicks.load (std::memory_order_relaxed);

        if (signalled == 0)
            return;

        const auto us = (uint32) jlimit (0.0, 1.0e6, Time::highResolutionTicksToSeconds (Time::getHighResolutionTicks() - signalled) * 1.0e6);

        stats.wakes.fetch_add (1, std::memory_order_relaxed);
        stats.totalWakeMicroseconds.fetch_add (us, std::memory_order_relaxed);

        auto previous = stats.maxWakeMicroseconds.load (std::memory_order_relaxed);

        while (us > previous && ! stats.maxWakeMicroseconds.compare_exchange_weak (previous, us, std::memory_order_relaxed)) {}
    }

    //==============================================================================
    std::vector<std::unique_ptr<Worker>> workers;
    AudioGraphWorkersDetail::Semaphore wakeUp;
    AudioGraphWorkersDetail::ReadyQueue readyQueue, pinnedQueue;
    std::unique_ptr<std::atomic<uint32>[]> pending;
    std::atomic<uint32> remaining { 0 }, currentBlock { 0 };
    std::atomic<int> sleepers { 0 };   // asleep, or about to be, and not yet claimed to wake
    std::atomic<int64> lastSignalTicks { 0 };
    const TaskGraph* currentGraph = nullptr;   // set before each block is published
    int helpersAllowed = 0;
    uint32 blockNumber = 0;                    // the rendering thread's

    SpinLock detailsLock;
    AudioWorkgroup deviceWorkgroup;
    double blockMs = 10.0;
    std::atomic<uint32> detailsVersion { 1 };

    struct
    {
        std::atomic<uint64> parallelBlocks { 0 }, tasksOnWorkers { 0 }, tasksTotal { 0 }, wakes { 0 }, totalWakeMicroseconds { 0 };
        std::atomic<uint32> maxWakeMicroseconds { 0 };
    } stats;
};

//==============================================================================
AudioGraphWorkers::AudioGraphWorkers (int numWorkers) : pimpl (std::make_unique<Pimpl> (numWorkers)) {}
AudioGraphWorkers::~AudioGraphWorkers() = default;

int AudioGraphWorkers::getNumWorkers() const noexcept  { return pimpl->getNumWorkers(); }

void AudioGraphWorkers::setDeviceDetails (const AudioWorkgroup& workgroup, double sampleRate, int blockSize)
{
    pimpl->setDeviceDetails (workgroup, sampleRate, blockSize);
}

AudioGraphWorkers::Stats AudioGraphWorkers::getStats() const noexcept  { return pimpl->getStats(); }
void AudioGraphWorkers::resetStats() noexcept                         { pimpl->resetStats(); }

bool AudioGraphWorkers::run (const TaskGraph& graph, int maxHelpers) noexcept
{
    return pimpl->run (graph, maxHelpers);
}

int AudioGraphWorkers::getNumCoresForWorkers (bool preferPerformanceCores)
{
   #if JUCE_MAC || JUCE_IOS
    const auto read = [] (const char* name)
    {
        int value = 0;
        size_t size = sizeof (value);
        return sysctlbyname (name, &value, &size, nullptr, 0) == 0 ? value : 0;
    };

    if (preferPerformanceCores)
        if (const auto performance = read ("hw.perflevel0.physicalcpu"); performance > 0)
            return performance;

    if (const auto physical = read ("hw.physicalcpu"); physical > 0)
        return physical;
   #else
    ignoreUnused (preferPerformanceCores);
   #endif

    return jmax (1, SystemStats::getNumPhysicalCpus());
}

int AudioGraphWorkers::getDefaultNumWorkers()
{
    return jlimit (0, 3, getNumCoresForWorkers (true) - 1);
}

} // namespace juce
