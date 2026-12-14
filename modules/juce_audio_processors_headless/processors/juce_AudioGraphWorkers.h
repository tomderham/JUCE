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

namespace juce
{

//==============================================================================
/**
    Threads that help an AudioProcessorGraph render its nodes in parallel.

    Give them to a graph with AudioProcessorGraph::setParallelProcessing(). While a block renders,
    the thread rendering it and the workers each take the next node whose inputs are ready, so
    nodes on different branches run at the same time. The output is the same as rendering on
    one thread, bit for bit.

    One set can be shared by several graphs, as long as they don't render at the same time, e.g.
    two graphs rendered one after the other in the same device callback.

    Create it, set its details and destroy it on the message thread. It must outlive every graph
    it's given to, or be taken from them first.

    @tags{Audio}
*/
class JUCE_API  AudioGraphWorkers
{
public:
    /** Starts the workers: by default, one fewer than the machine's performance cores, at most 3. */
    explicit AudioGraphWorkers (int numWorkers = getDefaultNumWorkers());

    /** Stops the workers. */
    ~AudioGraphWorkers();

    /** One fewer than the machine's performance cores (its physical cores, where they're all
        alike, as on Intel Macs), at most 3.
    */
    static int getDefaultNumWorkers();

    /** The cores the workers are counted from. With preferPerformanceCores, the performance cores
        where the machine reports them, otherwise all the physical cores. Hyperthreads aren't
        counted: two threads of DSP on one core's hyperthreads share its execution units.
    */
    static int getNumCoresForWorkers (bool preferPerformanceCores);

    /** How many workers there are. */
    int getNumWorkers() const noexcept;

    /** The device's workgroup, which the workers join, so the system counts them towards the
        device's deadline and keeps them on fast cores, and its block, for their real-time
        scheduling. Call from the message thread when the device starts or changes. The workers
        take it up the next time they're woken.
    */
    void setDeviceDetails (const AudioWorkgroup& workgroup, double sampleRate, int blockSize);

    //==============================================================================
    /** Counts of what the workers have done, for diagnostics. */
    struct Stats
    {
        uint64 parallelBlocks = 0;    // blocks rendered with the workers
        uint64 tasksOnWorkers = 0;    // tasks the workers ran, rather than the rendering thread
        uint64 tasksTotal = 0;
        uint64 wakes = 0;             // times a sleeping worker was woken
        uint32 maxWakeMicroseconds = 0;
        double meanWakeMicroseconds = 0.0;
        int workersInWorkgroup = 0;   // workers that joined the device's workgroup
    };

    /** Counts since the last resetStats(). Any thread. */
    Stats getStats() const noexcept;

    /** Starts the counts again. Any thread. */
    void resetStats() noexcept;

    //==============================================================================
    /** @internal

        One block's work: tasks, each to run after the tasks before it in the graph have finished.
    */
    struct TaskGraph
    {
        int numTasks = 0;
        const uint32* numPredecessors = nullptr;   // per task
        const uint32* successorStarts = nullptr;   // per task, and one past the last
        const uint32* successors = nullptr;
        const uint32* roots = nullptr;             // the tasks with no predecessors, most urgent first
        int numRoots = 0;
        const float* priority = nullptr;           // per task: of several ready, the highest goes first
        const uint8* pinned = nullptr;             // per task: run only on the thread calling run()
        void (*runTask) (void* context, int task) = nullptr;
        void* context = nullptr;
    };

    /** @internal

        Runs every task, on the calling thread and up to maxHelpers workers, and returns once
        they've all finished. Call from the audio thread. Returns false, having run nothing, if
        there are more tasks than it has room for (maxTasks).
    */
    bool run (const TaskGraph& graph, int maxHelpers) noexcept;

    /** @internal */
    static constexpr int maxTasks = 1024;

private:
    class Pimpl;
    std::unique_ptr<Pimpl> pimpl;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (AudioGraphWorkers)
};

} // namespace juce
