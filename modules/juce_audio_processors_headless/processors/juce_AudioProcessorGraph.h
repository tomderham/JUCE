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
    A type of AudioProcessor which plays back a graph of other AudioProcessors.

    Use one of these objects if you want to wire-up a set of AudioProcessors
    and play back the result.

    Processors can be added to the graph as "nodes" using addNode(), and once
    added, you can connect any of their input or output channels to other
    nodes using addConnection().

    To play back a graph through an audio device, you might want to use an
    AudioProcessorPlayer object.

    @tags{Audio}
*/
class JUCE_API  AudioProcessorGraph   : public AudioProcessor,
                                        public ChangeBroadcaster
{
public:
    //==============================================================================
    /** Creates an empty graph. */
    AudioProcessorGraph();

    /** Destructor.
        Any processor objects that have been added to the graph will also be deleted.
    */
    ~AudioProcessorGraph() override;

    /** Each node in the graph has a UID of this type. */
    struct NodeID
    {
        constexpr NodeID() = default;
        explicit constexpr NodeID (uint32 i) : uid (i) {}

        uint32 uid = 0;

        constexpr bool operator== (const NodeID& other) const noexcept    { return uid == other.uid; }
        constexpr bool operator!= (const NodeID& other) const noexcept    { return uid != other.uid; }
        constexpr bool operator<  (const NodeID& other) const noexcept    { return uid <  other.uid; }
    };

    //==============================================================================
    /** A special index that represents the midi channel of a node.

        This is used as a channel index value if you want to refer to the midi input
        or output instead of an audio channel.
    */
    enum { midiChannelIndex = 0x1000 };

    //==============================================================================
    /**
        Represents an input or output channel of a node in an AudioProcessorGraph.
    */
    class NodeAndChannel
    {
        constexpr auto tie() const { return std::tie (nodeID, channelIndex); }

    public:
        NodeID nodeID;
        int channelIndex;

        constexpr bool isMIDI() const noexcept                                    { return channelIndex == midiChannelIndex; }

        constexpr bool operator== (const NodeAndChannel& other) const noexcept    { return tie() == other.tie(); }
        constexpr bool operator!= (const NodeAndChannel& other) const noexcept    { return tie() != other.tie(); }
        constexpr bool operator<  (const NodeAndChannel& other) const noexcept    { return tie() <  other.tie(); }
    };

    //==============================================================================
    /** Sees a node's audio as the graph processes it, e.g. to show its spectrum. Set with
        Node::setTap().

        Called on whichever thread renders the node, under its processor's callback lock, so it
        must not block or allocate. It's called only while the node processes in earnest: not
        while it's suspended, nor while its output is muted. The input is called before the node
        processes, with the buffer's first numChannels channels as its inputs; the output after it
        has, and after any bypass crossfade, with its first numChannels as its outputs.

        The sample rate is the one the node is playing at, given with each block so a tap never
        mixes samples from before and after the graph is prepared at another rate.

        A graph that processes in double precision, as AudioProcessorPlayer can have it do, passes
        double buffers, for nodes in single precision too. A tap has to take both: one that only
        took float would be silent in such a graph.
    */
    struct JUCE_API  NodeTap
    {
        virtual ~NodeTap() = default;

        virtual void nodeInput  (const AudioBuffer<float>&,  int numChannels, double sampleRate) noexcept = 0;
        virtual void nodeOutput (const AudioBuffer<float>&,  int numChannels, double sampleRate) noexcept = 0;
        virtual void nodeInput  (const AudioBuffer<double>&, int numChannels, double sampleRate) noexcept = 0;
        virtual void nodeOutput (const AudioBuffer<double>&, int numChannels, double sampleRate) noexcept = 0;
    };

    //==============================================================================
    /** Represents one of the nodes, or processors, in an AudioProcessorGraph.

        To create a node, call AudioProcessorGraph::addNode().
    */
    class JUCE_API  Node   : public ReferenceCountedObject
    {
    public:
        //==============================================================================
        /** The ID number assigned to this node.
            This is assigned by the graph that owns it, and can't be changed.
        */
        const NodeID nodeID;

        /** The actual processor object that this node represents. */
        AudioProcessor* getProcessor() const noexcept           { return processor.get(); }

        /** A set of user-definable properties that are associated with this node.

            This can be used to attach values to the node for whatever purpose seems
            useful. For example, you might store an x and y position if your application
            is displaying the nodes on-screen.
        */
        NamedValueSet properties;

        //==============================================================================
        /** Returns if the node is bypassed or not. */
        bool isBypassed() const noexcept
        {
            if (processor != nullptr && ! hostBypass)
            {
                if (auto* bypassParam = processor->getBypassParameter())
                    return ! approximatelyEqual (bypassParam->getValue(), 0.0f);
            }

            return bypassed;
        }

        /** Tell this node to bypass processing. */
        void setBypassed (bool shouldBeBypassed) noexcept
        {
            if (processor != nullptr && ! hostBypass)
            {
                if (auto* bypassParam = processor->getBypassParameter())
                    bypassParam->setValueNotifyingHost (shouldBeBypassed ? 1.0f : 0.0f);
            }

            bypassed = shouldBeBypassed;
        }

        /** Bypasses the node in the graph, as for a processor without a bypass parameter, even if
            it has one: for a processor whose bypass parameter doesn't bypass it. Its bypass
            parameter is then left as it is. Call setBypassed() again after changing this. */
        void setUsesHostBypass (bool shouldUseHostBypass) noexcept  { hostBypass = shouldUseHostBypass; }
        bool usesHostBypass() const noexcept                        { return hostBypass; }

        /** Whether the graph does the bypassing, rather than the processor's bypass parameter */
        bool isBypassedByGraph() const noexcept
        {
            return bypassed && (hostBypass || processor == nullptr || processor->getBypassParameter() == nullptr);
        }

        //==============================================================================
        /** A convenient typedef for referring to a pointer to a node object. */
        using Ptr = ReferenceCountedObjectPtr<Node>;

        /** @internal

            Returns true if setBypassed (true) was called on this node.
            This behaviour is different from isBypassed(), which may additionally return true if
            the node has a bypass parameter that is not set to 0.
        */
        bool userRequestedBypass() const { return bypassed; }

        /** Keeps processing the node, but passes on nothing from it apart from note releases, and
            gives it no MIDI apart from note releases, so a node being muted can ring out in
            silence before it's suspended. Can be called from any thread. Not for the graph's
            I/O nodes, which pass to the device as they're processed.
        */
        void setOutputMuted (bool shouldBeMuted) noexcept   { outputMuted = shouldBeMuted; }
        bool isOutputMuted() const noexcept                 { return outputMuted; }

        /** Gives the node a tap that sees its audio as it's processed (see NodeTap), or takes it
            away with nullptr. The node doesn't own it. Kept when the graph is rebuilt.

            Not from a thread that renders the graph: it waits for the node to finish any block
            it's processing, so once it returns the previous tap won't be called again and can
            be deleted.
        */
        void setTap (NodeTap* newTap);
        NodeTap* getTap() const noexcept                    { return tap.load (std::memory_order_acquire); }

        //==============================================================================
        /** How long the node takes to process, as a fraction of the block's duration: 1.0 takes
            the whole block.
        */
        struct ProcessingLoad
        {
            float average = 0.0f;   // over about the last 300 ms
            float peak = 0.0f;      // the highest lately, falling over about a second
            float busy = 0.0f;      // the highest average while it's been processing in earnest,
                                    // halving each minute: an instrument's load while it's played,
                                    // even while it waits for notes. Not one slow block's
        };

        /** The node's load, measured as it renders. Any thread. */
        ProcessingLoad getProcessingLoad() const noexcept
        {
            return { loadAverage.load (std::memory_order_relaxed),
                     loadPeak.load (std::memory_order_relaxed),
                     loadBusy.load (std::memory_order_relaxed) };
        }

        /** Raises the node's busy load to at least this, e.g. to what the same plug-in was
            measured at before, so its first notes after loading are counted before it's played.
            Any thread.
        */
        void setBusyLoadHint (float busyLoad) noexcept
        {
            // Compared and exchanged, as the rendering thread updates it too
            auto current = loadBusy.load (std::memory_order_relaxed);

            while (busyLoad > current && ! loadBusy.compare_exchange_weak (current, busyLoad, std::memory_order_relaxed)) {}
        }

        /** Keeps the node on the thread rendering the graph, when the graph renders in parallel
            (see AudioProcessorGraph::setParallelProcessing()), so it never runs at the same time
            as another node kept there. For processors that share state with others. Any thread;
            takes effect from the next block.
        */
        void setRunsOnRenderingThread (bool shouldRunOnRenderingThread) noexcept   { renderingThreadOnly = shouldRunOnRenderingThread; }
        bool runsOnRenderingThread() const noexcept                                 { return renderingThreadOnly; }

        /** Renders the graph as if nothing were connected to the node's inputs, though they stay
            connected, for a node that uses its connections for something else, e.g. to say which
            nodes it measures. Its outputs can then be connected back to them in a loop without the
            loop being broken somewhere else, which silences the connection it's broken at. Takes
            effect when the graph is next rebuilt.
        */
        void setInputsLeftOut (bool shouldBeLeftOut) noexcept   { inputsLeftOut = shouldBeLeftOut; }
        bool areInputsLeftOut() const noexcept                  { return inputsLeftOut; }

        /** In a graph that puts live paths first (see AudioProcessorGraph::setLivePathsFirst()), has
            live paths wait for what comes out of this node, though it isn't live itself. Message
            thread; takes effect when the graph is next rebuilt.
        */
        void setLivePathsWait (bool shouldWait) noexcept        { livePathsWait = shouldWait; }
        bool doLivePathsWait() const noexcept                   { return livePathsWait; }

        /** Has the paths from this node be live, as those from the graph's audio input are, for a node
            that brings live sound in another way. Message thread; takes effect when the graph is next
            rebuilt.
        */
        void setLiveSource (bool shouldBeLiveSource) noexcept   { liveSource = shouldBeLiveSource; }
        bool isLiveSource() const noexcept                      { return liveSource; }

        /** Whether the node was on a live path when the graph was last rebuilt. Message thread. */
        bool isOnLivePath() const noexcept                      { return onLivePath; }

        /** @internal */
        void setOnLivePath (bool isLive) noexcept               { onLivePath = isLive; }

        /** The latency the graph allows for: the processor's, or none while the graph bypasses the
            node, as it then passes its input straight through. Bypassing it doesn't rebuild the
            graph, which only then allows for the change: rebuild it once the bypass has faded.
        */
        int getLatencyInGraph() const                           { return isBypassedByGraph() ? 0 : processor->getLatencySamples(); }

        /** How late the sound is that reaches a node, once its inputs are lined up. */
        struct InputLatency
        {
            int longest = 0;
            std::optional<int> live;    // what's live in it, if anything is (see AudioProcessorGraph::setLivePathsFirst())
        };

        /** As it was when the graph was last rebuilt. Message thread. */
        InputLatency getInputLatency() const noexcept           { return inputLatency; }

        /** @internal */
        void setInputLatency (InputLatency newLatency) noexcept { inputLatency = newLatency; }

        /** @internal

            The graph, after processing the node: its load this block, the block's duration, and
            whether it processed in earnest (not suspended, bypassed or muted). From one thread
            at a time.
        */
        void updateProcessingLoad (float load, double blockSeconds, bool processedInEarnest) noexcept
        {
            if (! exactlyEqual (blockSeconds, lastBlockSeconds))
            {
                lastBlockSeconds = blockSeconds;
                averageFactor = (float) (1.0 - std::exp (-blockSeconds / 0.3));
                peakDecay = (float) std::exp (-blockSeconds / 1.0);
                busyDecay = (float) std::exp2 (-blockSeconds / 60.0);
            }

            secondsMeasured += blockSeconds;

            const auto average = loadAverage.load (std::memory_order_relaxed);
            const auto newAverage = average + averageFactor * (load - average);
            loadAverage.store (newAverage, std::memory_order_relaxed);
            loadPeak.store (jmax (load, loadPeak.load (std::memory_order_relaxed) * peakDecay), std::memory_order_relaxed);

            // The busy load holds the highest average, not the highest block: one slow block, e.g.
            // the thread being held up or a page fault, would otherwise count a light plug-in as
            // heavy for minutes, and keep a graph rendering in parallel that has no need to.
            // Compared and exchanged, so a hint given meanwhile (setBusyLoadHint()) isn't lost
            if (processedInEarnest)
            {
                auto current = loadBusy.load (std::memory_order_relaxed);

                while (! loadBusy.compare_exchange_weak (current, jmax (newAverage, current * busyDecay), std::memory_order_relaxed)) {}
            }
        }

        /** @internal

            Whether it's processed for too short a time for its average load to have risen to what
            it takes. For the thread rendering the graph, between blocks.
        */
        bool isLoadStillUnknown() const noexcept                { return secondsMeasured < 0.5; }

        /** @internal

            To create a new node, use AudioProcessorGraph::addNode.
        */
        Node (NodeID n, std::unique_ptr<AudioProcessor> p) noexcept
            : nodeID (n), processor (std::move (p))
        {
            jassert (processor != nullptr);
        }

    private:
        //==============================================================================
        std::unique_ptr<AudioProcessor> processor;
        std::atomic<bool> bypassed { false }, outputMuted { false }, hostBypass { false }, renderingThreadOnly { false }, inputsLeftOut { false };
        bool livePathsWait = false, liveSource = false, onLivePath = false;    // the message thread's
        InputLatency inputLatency;                                              // and this
        std::atomic<float> loadAverage { 0.0f }, loadPeak { 0.0f }, loadBusy { 0.0f };
        std::atomic<NodeTap*> tap { nullptr };

        // The thread processing the node's
        double lastBlockSeconds = 0.0, secondsMeasured = 0.0;
        float averageFactor = 1.0f, peakDecay = 0.0f, busyDecay = 0.0f;

        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (Node)
    };

    //==============================================================================
    /** Represents a connection between two channels of two nodes in an AudioProcessorGraph.

        To create a connection, use AudioProcessorGraph::addConnection().
    */
    struct JUCE_API  Connection
    {
        //==============================================================================
        constexpr Connection() = default;
        constexpr Connection (NodeAndChannel sourceIn, NodeAndChannel destinationIn) noexcept
            : source (sourceIn), destination (destinationIn) {}

        constexpr Connection (const Connection&) = default;
        constexpr Connection& operator= (const Connection&) = default;

        constexpr bool operator== (const Connection& other) const noexcept
        {
            return source == other.source && destination == other.destination;
        }

        constexpr bool operator!= (const Connection& other) const noexcept
        {
            return ! operator== (other);
        }

        constexpr bool operator<  (const Connection& other) const noexcept
        {
            const auto tie = [] (auto& x)
            {
                return std::tie (x.source.nodeID,
                                 x.destination.nodeID,
                                 x.source.channelIndex,
                                 x.destination.channelIndex);
            };
            return tie (*this) < tie (other);
        }

        //==============================================================================
        /** The channel and node which is the input source for this connection. */
        NodeAndChannel source { {}, 0 };

        /** The channel and node which is the input source for this connection. */
        NodeAndChannel destination { {}, 0 };
    };

    //==============================================================================
    /** Indicates how the graph should be updated after a change.

        If you need to make lots of changes to a graph (e.g. lots of separate calls
        to addNode, addConnection etc.) you can avoid rebuilding the graph on each
        change by using the async update kind.
    */
    enum class UpdateKind
    {
        sync,   ///< Graph should be rebuilt immediately after modification.
        async,  ///< Graph rebuild should be delayed. If you make several changes to the graph
                ///< inside the same call stack, these changes will be applied in one go.
        none    ///< Graph should not be rebuilt automatically. Use rebuild() to trigger a graph
                ///< rebuild.
    };

    //==============================================================================
    /** Deletes all nodes and connections from this graph.
        Any processor objects in the graph will be deleted.
    */
    void clear (UpdateKind = UpdateKind::sync);

    /** Returns the array of nodes in the graph. */
    const ReferenceCountedArray<Node>& getNodes() const noexcept;

    /** Returns the number of nodes in the graph. */
    int getNumNodes() const noexcept                                { return getNodes().size(); }

    /** Returns a pointer to one of the nodes in the graph.
        This will return nullptr if the index is out of range.
        @see getNodeForId
    */
    Node::Ptr getNode (int index) const noexcept                    { return getNodes()[index]; }

    /** Searches the graph for a node with the given ID number and returns it.
        If no such node was found, this returns nullptr.
        @see getNode
    */
    Node* getNodeForId (NodeID) const;

    /** Adds a node to the graph.

        This creates a new node in the graph, for the specified processor. Once you have
        added a processor to the graph, the graph owns it and will delete it later when
        it is no longer needed.

        The optional nodeId parameter lets you specify a unique ID to use for the node.
        If the value is already in use, this method will fail and return an empty node.

        If this succeeds, it returns a pointer to the newly-created node.
    */
    Node::Ptr addNode (std::unique_ptr<AudioProcessor> newProcessor, std::optional<NodeID> nodeId = std::nullopt, UpdateKind = UpdateKind::sync);

    /** Deletes a node within the graph which has the specified ID.
        This will also delete any connections that are attached to this node.
    */
    Node::Ptr removeNode (NodeID, UpdateKind = UpdateKind::sync);

    /** Deletes a node within the graph.
        This will also delete any connections that are attached to this node.
    */
    Node::Ptr removeNode (Node*, UpdateKind = UpdateKind::sync);

    /** Returns the list of connections in the graph. */
    std::vector<Connection> getConnections() const;

    /** Returns true if the given connection exists. */
    bool isConnected (const Connection&) const noexcept;

    /** Returns true if there is a direct connection between any of the channels of
        two specified nodes.
    */
    bool isConnected (NodeID possibleSourceNodeID, NodeID possibleDestNodeID) const noexcept;

    /** Does a recursive check to see if there's a direct or indirect series of connections
        between these two nodes.
    */
    bool isAnInputTo (const Node& source, const Node& destination) const noexcept;

    /** Does a recursive check to see if there's a direct or indirect series of connections
        between these two nodes.
    */
    bool isAnInputTo (NodeID source, NodeID destination) const noexcept;

    /** Returns true if it would be legal to connect the specified points. */
    bool canConnect (const Connection&) const;

    /** Attempts to connect two specified channels of two nodes.

        If this isn't allowed (e.g. because you're trying to connect a midi channel
        to an audio one or other such nonsense), then it'll return false.
    */
    bool addConnection (const Connection&, UpdateKind = UpdateKind::sync);

    /** Deletes the given connection. */
    bool removeConnection (const Connection&, UpdateKind = UpdateKind::sync);

    /** Removes all connections from the specified node. */
    bool disconnectNode (NodeID, UpdateKind = UpdateKind::sync);

    /** Returns true if the given connection's channel numbers map on to valid
        channels at each end.
        Even if a connection is valid when created, its status could change if
        a node changes its channel config.
    */
    bool isConnectionLegal (const Connection&) const;

    /** Performs a sanity checks of all the connections.

        This might be useful if some of the processors are doing things like changing
        their channel counts, which could render some connections obsolete.
    */
    bool removeIllegalConnections (UpdateKind = UpdateKind::sync);

    /** Rebuilds the graph if necessary.

        This function will only ever rebuild the graph on the main thread. If this function is
        called from another thread, the rebuild request will be dispatched asynchronously to the
        main thread.
    */
    void rebuild();

    //==============================================================================
    /** A special type of AudioProcessor that can live inside an AudioProcessorGraph
        in order to use the audio that comes into and out of the graph itself.

        If you create an AudioGraphIOProcessor in "input" mode, it will act as a
        node in the graph which delivers the audio that is coming into the parent
        graph. This allows you to stream the data to other nodes and process the
        incoming audio.

        Likewise, one of these in "output" mode can be sent data which it will add to
        the sum of data being sent to the graph's output.

        @see AudioProcessorGraph
    */
    class JUCE_API  AudioGraphIOProcessor     : public AudioPluginInstance
    {
    public:
        /** Specifies the mode in which this processor will operate.
        */
        enum IODeviceType
        {
            audioInputNode,     /**< In this mode, the processor has output channels
                                     representing all the audio input channels that are
                                     coming into its parent audio graph. */
            audioOutputNode,    /**< In this mode, the processor has input channels
                                     representing all the audio output channels that are
                                     going out of its parent audio graph. */
            midiInputNode,      /**< In this mode, the processor has a midi output which
                                     delivers the same midi data that is arriving at its
                                     parent graph. */
            midiOutputNode      /**< In this mode, the processor has a midi input and
                                     any data sent to it will be passed out of the parent
                                     graph. */
        };

        //==============================================================================
        /** Returns the mode of this processor. */
        IODeviceType getType() const noexcept                       { return type; }

        /** Returns the parent graph to which this processor belongs, or nullptr if it
            hasn't yet been added to one. */
        AudioProcessorGraph* getParentGraph() const noexcept        { return graph; }

        /** True if this is an audio or midi input. */
        bool isInput() const noexcept;
        /** True if this is an audio or midi output. */
        bool isOutput() const noexcept;

        //==============================================================================
        AudioGraphIOProcessor (IODeviceType);
        ~AudioGraphIOProcessor() override;

        const String getName() const override;
        void fillInPluginDescription (PluginDescription&) const override;
        void prepareToPlay (double newSampleRate, int estimatedSamplesPerBlock) override;
        void releaseResources() override;
        void processBlock (AudioBuffer<float>& , MidiBuffer&) override;
        void processBlock (AudioBuffer<double>&, MidiBuffer&) override;
        bool supportsDoublePrecisionProcessing() const override;

        double getTailLengthSeconds() const override;
        bool acceptsMidi() const override;
        bool producesMidi() const override;

        bool hasEditor() const override;
        AudioProcessorEditor* createEditor() override;

        int getNumPrograms() override;
        int getCurrentProgram() override;
        void setCurrentProgram (int) override;
        const String getProgramName (int) override;
        void changeProgramName (int, const String&) override;

        void getStateInformation (juce::MemoryBlock& destData) override;
        void setStateInformation (const void* data, int sizeInBytes) override;

        /** @internal */
        void setParentGraph (AudioProcessorGraph*);

    private:
        const IODeviceType type;
        AudioProcessorGraph* graph = nullptr;

        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (AudioGraphIOProcessor)
    };

    //==============================================================================
    /** Whether the graph renders its nodes on several threads. */
    enum class ParallelMode
    {
        off,        // on the thread calling processBlock() only, as it always has
        automatic,  // on the workers too, while the graph's load is high and spreading it helps
        always      // on the workers too, whatever the load: for testing
    };

    /** Renders the graph's nodes on these workers as well as the thread calling processBlock(),
        in the mode given. Nodes on different branches run at the same time; the output is the
        same, bit for bit, as rendering on one thread.

        Turning it on or off rebuilds the graph's render sequence, as rendering in parallel needs
        each node's outputs in buffers of their own. The workers must outlive the graph, or be
        taken from it with setParallelProcessing (nullptr, ParallelMode::off) while it isn't
        rendering. Call from the message thread.
    */
    void setParallelProcessing (AudioGraphWorkers* workers, ParallelMode mode);

    /** Keeps the latency of other sounds, e.g. a backing track, off what's played live. Where paths
        meet, the graph delays the earlier ones to line them all up. With this on, a live path is
        delayed only to line up with other live ones, and the rest are lined up with those and with
        each other as usual, as far as they can be without holding a live one back.

        A path is live if it comes from the graph's audio input, from a node set as a live source (see
        Node::setLiveSource()), or from the graph's MIDI input by way of a node with nothing connected
        to its audio inputs, such as an instrument. A node isn't on a live
        path for having one connected to its sidechain, as it doesn't pass that on. A node can have
        live paths wait for it all the same: see Node::setLivePathsWait().

        Off by default. Call from the message thread.
    */
    void setLivePathsFirst (bool shouldPutLivePathsFirst);

    /** The latency of the live paths, for a graph that puts them first, as getLatencySamples() is the
        longest of any path. The same as that if there are none. Listeners are told that the latency
        changed when either does. Message thread.
    */
    int getLivePathLatencySamples() const;

    /** The current render sequence's tasks, for diagnostics and tests. */
    struct ParallelInfo
    {
        int numOps = 0;              // render ops, which nodes and the copies between them make
        int numTasks = 0;            // the ops, grouped into what one thread runs at a time
        int width = 0;               // the most tasks that can run at once
        bool renderingInParallel = false;
        // What the parallel mode plans with, as fractions of the block: all the nodes' loads
        // together, each a node's busy peak while it's active, and the longest chain's, the
        // least rendering in parallel can take. Deliberately high, so it goes parallel in time
        float expectedLoad = 0.0f;
        float criticalPath = 0.0f;

        // The same as measured: each node's average load
        float measuredLoad = 0.0f;
        float measuredCriticalPath = 0.0f;
    };

    /** What the last render sequence built, and what the audio thread last decided. */
    ParallelInfo getParallelInfo() const;

    /** When a node was processed in the last block, and on which thread. */
    struct NodeTiming
    {
        NodeID nodeID;
        int64 startTicks = 0, endTicks = 0;     // see Time::getHighResolutionTicks()
        Thread::ThreadID threadID = nullptr;    // the thread rendering the graph, or a worker
    };

    /** Copies when each node was processed in the last block to dest, at most maxNumTimings of them,
        and returns how many, e.g. to find what made a block late. Nodes not processed since the
        graph was last rebuilt are left out. Doesn't allocate or lock. Call from the thread that
        calls processBlock(), between blocks.
    */
    int getLastBlockTimings (NodeTiming* dest, int maxNumTimings) const noexcept;

    //==============================================================================
    const String getName() const override;
    void prepareToPlay (double, int) override;
    void releaseResources() override;
    void processBlock (AudioBuffer<float>&,  MidiBuffer&) override;
    void processBlock (AudioBuffer<double>&, MidiBuffer&) override;
    bool supportsDoublePrecisionProcessing() const override;

    void reset() override;
    void setNonRealtime (bool) noexcept override;

    double getTailLengthSeconds() const override;
    bool acceptsMidi() const override;
    bool producesMidi() const override;

    bool hasEditor() const override                         { return false; }
    AudioProcessorEditor* createEditor() override           { return nullptr; }
    int getNumPrograms() override                           { return 0; }
    int getCurrentProgram() override                        { return 0; }
    void setCurrentProgram (int) override                   { }
    const String getProgramName (int) override              { return {}; }
    void changeProgramName (int, const String&) override    { }
    void getStateInformation (juce::MemoryBlock&) override;
    void setStateInformation (const void* data, int sizeInBytes) override;

private:
    class Pimpl;
    std::unique_ptr<Pimpl> pimpl;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (AudioProcessorGraph)
};

} // namespace juce
