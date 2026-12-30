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

// Implementation notes:
// On macOS, calling AudioUnitInitialize will internally call AudioObjectGetPropertyData, which
// takes a mutex.
// This same mutex is taken on the audio thread, before calling the audio device's IO callback.
// This is a property of the CoreAudio implementation - we can't remove or interact directly
// with these locks in JUCE.
//
// AudioProcessor instances expect that their callback lock will be taken before calling
// processBlock or processBlockBypassed.
// This means that, to avoid deadlocks, we *always* need to make sure that the CoreAudio mutex
// is locked before taking the callback lock.
// Given that we can't interact with the CoreAudio mutex directly, on the main thread we can't
// call any function that might internally interact with CoreAudio while the callback lock is
// taken.
// In particular, be careful not to call `prepareToPlay` on a hosted AudioUnit from the main
// thread while the callback lock is taken.
// The graph implementation currently makes sure to call prepareToPlay on the main thread,
// without taking the graph's callback lock.

namespace juce
{

/*  Provides a comparison function for various types that have an associated NodeID,
    for use with equal_range, lower_bound etc.
*/
class ImplicitNode
{
public:
    using Node           = AudioProcessorGraph::Node;
    using NodeID         = AudioProcessorGraph::NodeID;
    using NodeAndChannel = AudioProcessorGraph::NodeAndChannel;

    ImplicitNode (NodeID x) : node (x) {}
    ImplicitNode (NodeAndChannel x) : ImplicitNode (x.nodeID) {}
    ImplicitNode (const Node* x) : ImplicitNode (x->nodeID) {}
    ImplicitNode (const std::pair<const NodeAndChannel, std::set<NodeAndChannel>>& x) : ImplicitNode (x.first) {}

    /*  This is the comparison function. */
    static bool compare (ImplicitNode a, ImplicitNode b) { return a.node < b.node; }

private:
    NodeID node;
};

//==============================================================================
/*  A copyable type holding all the nodes, and allowing fast lookup by id. */
class Nodes
{
public:
    using Node           = AudioProcessorGraph::Node;
    using NodeID         = AudioProcessorGraph::NodeID;

    const ReferenceCountedArray<Node>& getNodes() const { return array; }

    Node::Ptr getNodeForId (NodeID nodeID) const
    {
        const auto iter = std::lower_bound (array.begin(), array.end(), nodeID, ImplicitNode::compare);
        return iter != array.end() && (*iter)->nodeID == nodeID ? *iter : nullptr;
    }

    Node::Ptr addNode (std::unique_ptr<AudioProcessor> newProcessor, const NodeID nodeID)
    {
        if (newProcessor == nullptr)
        {
            // Cannot add a null audio processor!
            jassertfalse;
            return {};
        }

        if (std::any_of (array.begin(),
                         array.end(),
                         [&] (auto* n) { return n->getProcessor() == newProcessor.get(); }))
        {
            // This audio processor has already been added to the graph!
            jassertfalse;
            return {};
        }

        const auto iter = std::lower_bound (array.begin(), array.end(), nodeID, ImplicitNode::compare);

        if (iter != array.end() && (*iter)->nodeID == nodeID)
        {
            // This nodeID has already been used for a node in the graph!
            jassertfalse;
            return {};
        }

        return array.insert ((int) std::distance (array.begin(), iter),
                             new Node { nodeID, std::move (newProcessor) });
    }

    Node::Ptr removeNode (NodeID nodeID)
    {
        const auto iter = std::lower_bound (array.begin(), array.end(), nodeID, ImplicitNode::compare);
        return iter != array.end() && (*iter)->nodeID == nodeID
             ? array.removeAndReturn ((int) std::distance (array.begin(), iter))
             : nullptr;
    }

    bool operator== (const Nodes& other) const { return array == other.array; }
    bool operator!= (const Nodes& other) const { return array != other.array; }

private:
    ReferenceCountedArray<Node> array;
};

//==============================================================================
/*  A value type holding a full set of graph connections. */
class Connections
{
public:
    using Node           = AudioProcessorGraph::Node;
    using NodeID         = AudioProcessorGraph::NodeID;
    using Connection     = AudioProcessorGraph::Connection;
    using NodeAndChannel = AudioProcessorGraph::NodeAndChannel;

private:
    static auto equalRange (const std::set<NodeAndChannel>& pins, const NodeID node)
    {
        return std::equal_range (pins.cbegin(), pins.cend(), node, ImplicitNode::compare);
    }

    using Map = std::map<NodeAndChannel, std::set<NodeAndChannel>>;

public:
    static constexpr auto midiChannelIndex = AudioProcessorGraph::midiChannelIndex;

    bool addConnection (const Nodes& n, const Connection& c)
    {
        if (! canConnect (n, c))
            return false;

        sourcesForDestination[c.destination].insert (c.source);
        jassert (isConnected (c));
        return true;
    }

    bool removeConnection (const Connection& c)
    {
        const auto iter = sourcesForDestination.find (c.destination);
        return iter != sourcesForDestination.cend() && iter->second.erase (c.source) == 1;
    }

    bool removeIllegalConnections (const Nodes& n)
    {
        auto anyRemoved = false;

        for (auto& dest : sourcesForDestination)
        {
            const auto initialSize = dest.second.size();
            dest.second = removeIllegalConnections (n, std::move (dest.second), dest.first);
            anyRemoved |= (dest.second.size() != initialSize);
        }

        return anyRemoved;
    }

    bool disconnectNode (NodeID n)
    {
        const auto matchingDestinations = getMatchingDestinations (n);
        auto result = matchingDestinations.first != matchingDestinations.second;
        sourcesForDestination.erase (matchingDestinations.first, matchingDestinations.second);

        for (auto& pair : sourcesForDestination)
        {
            const auto range = equalRange (pair.second, n);
            result |= range.first != range.second;
            pair.second.erase (range.first, range.second);
        }

        return result;
    }

    static bool isConnectionLegal (const Nodes& n, Connection c)
    {
        const auto source = n.getNodeForId (c.source     .nodeID);
        const auto dest   = n.getNodeForId (c.destination.nodeID);

        const auto sourceChannel = c.source     .channelIndex;
        const auto destChannel   = c.destination.channelIndex;

        const auto sourceIsMIDI = AudioProcessorGraph::midiChannelIndex == sourceChannel;
        const auto destIsMIDI   = AudioProcessorGraph::midiChannelIndex == destChannel;

        return sourceChannel >= 0
            && destChannel >= 0
            && source != dest
            && sourceIsMIDI == destIsMIDI
            && source != nullptr
            && (sourceIsMIDI
                    ? source->getProcessor()->producesMidi()
                    : sourceChannel < source->getProcessor()->getTotalNumOutputChannels())
            && dest != nullptr
            && (destIsMIDI
                    ? dest->getProcessor()->acceptsMidi()
                    : destChannel < dest->getProcessor()->getTotalNumInputChannels());
    }

    bool canConnect (const Nodes& n, Connection c) const
    {
        return isConnectionLegal (n, c) && ! isConnected (c);
    }

    bool isConnected (Connection c) const
    {
        const auto iter = sourcesForDestination.find (c.destination);

        return iter != sourcesForDestination.cend()
               && iter->second.find (c.source) != iter->second.cend();
    }

    bool isConnected (NodeID srcID, NodeID destID) const
    {
        const auto matchingDestinations = getMatchingDestinations (destID);

        return std::any_of (matchingDestinations.first, matchingDestinations.second, [srcID] (const auto& pair)
        {
            const auto [begin, end] = equalRange (pair.second, srcID);
            return begin != end;
        });
    }

    std::set<NodeID> getSourceNodesForDestination (NodeID destID) const
    {
        const auto matchingDestinations = getMatchingDestinations (destID);

        std::set<NodeID> result;
        std::for_each (matchingDestinations.first, matchingDestinations.second, [&] (const auto& pair)
        {
            for (const auto& source : pair.second)
                result.insert (source.nodeID);
        });
        return result;
    }

    std::set<NodeAndChannel> getSourcesForDestination (const NodeAndChannel& p) const
    {
        const auto iter = sourcesForDestination.find (p);
        return iter != sourcesForDestination.cend() ? iter->second : std::set<NodeAndChannel>{};
    }

    std::vector<Connection> getConnections() const
    {
        std::vector<Connection> result;

        for (auto& pair : sourcesForDestination)
            for (const auto& source : pair.second)
                result.emplace_back (source, pair.first);

        std::sort (result.begin(), result.end());
        result.erase (std::unique (result.begin(), result.end()), result.end());
        return result;
    }

    /*  Those to render: without the inputs of nodes that have them left out (see Node::setInputsLeftOut()) */
    Connections getRendered (const Nodes& n) const
    {
        auto result = *this;

        for (auto iter = result.sourcesForDestination.begin(); iter != result.sourcesForDestination.end();)
        {
            const auto node = n.getNodeForId (iter->first.nodeID);
            iter = node != nullptr && node->areInputsLeftOut() ? result.sourcesForDestination.erase (iter) : std::next (iter);
        }

        return result;
    }

    bool isAnInputTo (NodeID source, NodeID dest) const
    {
        return getConnectedRecursive (source, dest, {}).found;
    }

    bool operator== (const Connections& other) const { return sourcesForDestination == other.sourcesForDestination; }
    bool operator!= (const Connections& other) const { return sourcesForDestination != other.sourcesForDestination; }

    class DestinationsForSources
    {
    public:
        explicit DestinationsForSources (Map m) : map (std::move (m)) {}

        bool isSourceConnectedToDestinationNodeIgnoringChannel (const NodeAndChannel& source, NodeID dest, int channel) const
        {
            if (const auto destIter = map.find (source); destIter != map.cend())
            {
                const auto [begin, end] = equalRange (destIter->second, dest);
                return std::any_of (begin, end, [&] (const NodeAndChannel& nodeAndChannel)
                {
                    return nodeAndChannel != NodeAndChannel { dest, channel };
                });
            }

            return false;
        }

    private:
        Map map;
    };

    /*  Reverses the graph, to allow fast lookup by source.
        This is expensive, don't call this more than necessary!
    */
    auto getDestinationsForSources() const
    {
        Map destinationsForSources;

        for (const auto& [destination, sources] : sourcesForDestination)
            for (const auto& source : sources)
                destinationsForSources[source].insert (destination);

        return DestinationsForSources (std::move (destinationsForSources));
    }

private:
    struct SearchState
    {
        std::set<NodeID> visited;
        bool found = false;
    };

    SearchState getConnectedRecursive (NodeID source, NodeID dest, SearchState state) const
    {
        state.visited.insert (dest);

        for (const auto& s : getSourceNodesForDestination (dest))
        {
            if (state.found || s == source)
                return { std::move (state.visited), true };

            if (state.visited.find (s) == state.visited.cend())
                state = getConnectedRecursive (source, s, std::move (state));
        }

        return state;
    }

    static std::set<NodeAndChannel> removeIllegalConnections (const Nodes& nodes,
                                                              std::set<NodeAndChannel> sources,
                                                              NodeAndChannel destination)
    {
        for (auto source = sources.cbegin(); source != sources.cend();)
        {
            if (! isConnectionLegal (nodes, { *source, destination }))
                source = sources.erase (source);
            else
                ++source;
        }

        return sources;
    }

    std::pair<Map::const_iterator, Map::const_iterator> getMatchingDestinations (NodeID destID) const
    {
        return std::equal_range (sourcesForDestination.cbegin(), sourcesForDestination.cend(), destID, ImplicitNode::compare);
    }

    Map sourcesForDestination;
};

//==============================================================================
/*  Settings used to prepare a node for playback. */
struct PrepareSettings
{
    using ProcessingPrecision = AudioProcessorGraph::ProcessingPrecision;

    ProcessingPrecision precision = ProcessingPrecision::singlePrecision;
    double sampleRate             = 0.0;
    int blockSize                 = 0;

    auto tie() const noexcept { return std::tie (precision, sampleRate, blockSize); }

    bool operator== (const PrepareSettings& other) const { return tie() == other.tie(); }
    bool operator!= (const PrepareSettings& other) const { return tie() != other.tie(); }
};

//==============================================================================
/*  Keeps track of the PrepareSettings applied to each node. */
class NodeStates
{
public:
    using Node           = AudioProcessorGraph::Node;
    using NodeID         = AudioProcessorGraph::NodeID;

    /*  Called from prepareToPlay and releaseResources with the PrepareSettings that should be
        used next time the graph is rebuilt.
    */
    void setState (std::optional<PrepareSettings> newSettings)
    {
        const std::lock_guard<std::mutex> lock (mutex);
        next = newSettings;
    }

    /*  Call from the audio thread only. */
    std::optional<PrepareSettings> getLastRequestedSettings() const { return next; }

    /*  Call from the main thread only!

        Called after updating the graph topology to prepare any currently-unprepared nodes.

        To ensure that all nodes are initialised with the same sample rate, buffer size, etc. as
        the enclosing graph, we must ensure that any operation that uses these details (preparing
        individual nodes) is synchronized with prepare-to-play and release-resources on the
        enclosing graph.

        If the new PrepareSettings are different to the last-seen settings, all nodes will
        be prepared/unprepared as necessary. If the PrepareSettings have not changed, then only
        new nodes will be prepared/unprepared.

        Returns the settings that were applied to the nodes.
    */
    std::optional<PrepareSettings> applySettings (const Nodes& n)
    {
        const auto settingsChanged = [this]
        {
            const std::lock_guard<std::mutex> lock (mutex);
            const auto result = current != next;
            current = next;
            return result;
        }();

        // It may look like releaseResources and prepareToPlay could race with calls to processBlock
        // here, because applySettings is called from the main thread, processBlock is called from
        // the audio thread (normally), and there's no explicit mutex ensuring that the calls don't
        // overlap.
        // However, it is part of the AudioProcessor contract that users shall not call
        // processBlock, prepareToPlay, and/or releaseResources concurrently. That is, there's an
        // implied mutex synchronising these functions on each AudioProcessor.
        //
        // Inside processBlock, we always ensure that the current RenderSequence's PrepareSettings
        // match the graph's settings before attempting to call processBlock on any of the graph
        // nodes; as a result, it's impossible to start calling processBlock on a node on the audio
        // thread while a render sequence rebuild (including prepareToPlay/releaseResources calls)
        // is already in progress here.
        //
        // Due to the implied mutex between prepareToPlay/releaseResources/processBlock, it's also
        // impossible to receive new PrepareSettings and to start a new RenderSequence rebuild while
        // a processBlock call is in progress.

        if (settingsChanged)
        {
            for (const auto& node : n.getNodes())
                node->getProcessor()->releaseResources();

            preparedNodes.clear();
        }

        if (current.has_value())
        {
            for (const auto& node : n.getNodes())
            {
                if (preparedNodes.find (node->nodeID) != preparedNodes.cend())
                    continue;

                preparedNodes.insert (node->nodeID);

                auto* nodeProcessor = node->getProcessor();
                const auto precision = nodeProcessor->supportsDoublePrecisionProcessing()
                                     ? current->precision
                                     : AudioProcessor::singlePrecision;

                nodeProcessor->setProcessingPrecision (precision);
                nodeProcessor->setRateAndBufferSizeDetails (current->sampleRate, current->blockSize);
                nodeProcessor->prepareToPlay               (current->sampleRate, current->blockSize);
            }
        }

        return current;
    }

    /*  Call from the main thread to indicate that a node has been removed from the graph.
    */
    void removeNode (const NodeID n)
    {
        preparedNodes.erase (n);
    }

    /*  Call from the main thread to indicate that all nodes have been removed from the graph.
    */
    void clear()
    {
        preparedNodes.clear();
    }

private:
    std::mutex mutex;
    std::set<NodeID> preparedNodes;
    std::optional<PrepareSettings> current, next;
};

//==============================================================================
/*  What the audio thread last decided about rendering in parallel, for getParallelInfo() */
struct GraphParallelState
{
    std::atomic<bool> renderingInParallel { false };
    std::atomic<float> expectedLoad { 0.0f }, criticalPath { 0.0f };
    std::atomic<float> measuredLoad { 0.0f }, measuredCriticalPath { 0.0f };
};

/*  How the graph wants this block rendered, from the audio thread's view of its settings */
struct GraphParallelRequest
{
    AudioGraphWorkers* workers = nullptr;
    AudioProcessorGraph::ParallelMode mode = AudioProcessorGraph::ParallelMode::off;
    double sampleRate = 0.0;
    GraphParallelState* state = nullptr;
};

//==============================================================================
/*  What a render op reads and writes: the graph's audio and MIDI buffers, by index, and the
    graph's outputs. The graph's inputs are only read while it renders, so they aren't listed.
*/
struct GraphOpAccess
{
    static int64 audio (int index) noexcept  { return (int64) index; }
    static int64 midi (int index) noexcept   { return ((int64) 1 << 32) | (int64) index; }
    static constexpr int64 audioOut = (int64) 2 << 32;
    static constexpr int64 midiOut  = (int64) 3 << 32;

    std::vector<int64> reads, writes;
};

//==============================================================================
template <typename FloatType>
struct GraphRenderSequence
{
    using Node = AudioProcessorGraph::Node;

    struct GlobalIO
    {
        AudioBuffer<FloatType>& audioIn;
        AudioBuffer<FloatType>& audioOut;
        MidiBuffer& midiIn;
        MidiBuffer& midiOut;
    };

    struct Context
    {
        GlobalIO globalIO;
        AudioPlayHead* audioPlayHead;
        int numSamples;
        double sampleRate;   // the graph's, as it was prepared
    };

    void perform (AudioBuffer<FloatType>& buffer, MidiBuffer& midiMessages, AudioPlayHead* audioPlayHead,
                  const GraphParallelRequest* parallel = nullptr)
    {
        auto numSamples = buffer.getNumSamples();
        auto maxSamples = renderingBuffer.getNumSamples();

        if (numSamples > maxSamples)
        {
            // Being asked to render more samples than our buffers have, so divide the buffer into chunks
            int chunkStartSample = 0;
            while (chunkStartSample < numSamples)
            {
                auto chunkSize = jmin (maxSamples, numSamples - chunkStartSample);

                AudioBuffer<FloatType> audioChunk (buffer.getArrayOfWritePointers(), buffer.getNumChannels(), chunkStartSample, chunkSize);
                midiChunk.clear();
                midiChunk.addEvents (midiMessages, chunkStartSample, chunkSize, -chunkStartSample);

                // Splitting up the buffer like this will cause the play head and host time to be
                // invalid for all but the first chunk...
                perform (audioChunk, midiChunk, audioPlayHead, parallel);

                chunkStartSample += maxSamples;
            }

            return;
        }

        // In the memory prepareBuffers() reserved, so nothing is allocated on the audio thread
        currentAudioOutputBuffer.setSize (jmax (1, buffer.getNumChannels()), numSamples, false, false, true);
        currentAudioOutputBuffer.clear();
        currentMidiOutputBuffer.clear();

        {
            const Context context { { buffer,
                                      currentAudioOutputBuffer,
                                      midiMessages,
                                      currentMidiOutputBuffer },
                                    audioPlayHead,
                                    numSamples,
                                    preparedSampleRate };

            if (! renderInParallel (context, parallel))
                for (const auto& op : renderOps)
                    op->process (context);
        }

        for (int i = 0; i < buffer.getNumChannels(); ++i)
            buffer.copyFrom (i, 0, currentAudioOutputBuffer, i, 0, numSamples);

        midiMessages.clear();
        midiMessages.addEvents (currentMidiOutputBuffer, 0, buffer.getNumSamples(), 0);
    }

    JUCE_BEGIN_IGNORE_WARNINGS_MSVC (4661)

    void addClearChannelOp (int index)
    {
        struct ClearOp final : public RenderOp
        {
            explicit ClearOp (int indexIn) : index (indexIn) {}

            void prepare (FloatType* const* renderBuffer, MidiBuffer*) override
            {
                channelBuffer = renderBuffer[index];
            }

            void process (const Context& c) override
            {
                FloatVectorOperations::clear (channelBuffer, c.numSamples);
            }

            void getAccess (GraphOpAccess& a) const override
            {
                a.writes.push_back (GraphOpAccess::audio (index));
            }

            FloatType* channelBuffer = nullptr;
            int index = 0;
        };

        renderOps.push_back (std::make_unique<ClearOp> (index));
    }

    void addCopyChannelOp (int srcIndex, int dstIndex)
    {
        struct CopyOp final : public RenderOp
        {
            explicit CopyOp (int fromIn, int toIn) : from (fromIn), to (toIn) {}

            void prepare (FloatType* const* renderBuffer, MidiBuffer*) override
            {
                fromBuffer = renderBuffer[from];
                toBuffer = renderBuffer[to];
            }

            void process (const Context& c) override
            {
                FloatVectorOperations::copy (toBuffer, fromBuffer, c.numSamples);
            }

            void getAccess (GraphOpAccess& a) const override
            {
                a.reads.push_back (GraphOpAccess::audio (from));
                a.writes.push_back (GraphOpAccess::audio (to));
            }

            FloatType* fromBuffer = nullptr;
            FloatType* toBuffer = nullptr;
            int from = 0, to = 0;
        };

        renderOps.push_back (std::make_unique<CopyOp> (srcIndex, dstIndex));
    }

    void addAddChannelOp (int srcIndex, int dstIndex)
    {
        struct AddOp final : public RenderOp
        {
            explicit AddOp (int fromIn, int toIn) : from (fromIn), to (toIn) {}

            void prepare (FloatType* const* renderBuffer, MidiBuffer*) override
            {
                fromBuffer = renderBuffer[from];
                toBuffer = renderBuffer[to];
            }

            void process (const Context& c) override
            {
                FloatVectorOperations::add (toBuffer, fromBuffer, c.numSamples);
            }

            void getAccess (GraphOpAccess& a) const override
            {
                a.reads.push_back (GraphOpAccess::audio (from));
                a.reads.push_back (GraphOpAccess::audio (to));
                a.writes.push_back (GraphOpAccess::audio (to));
            }

            FloatType* fromBuffer = nullptr;
            FloatType* toBuffer = nullptr;
            int from = 0, to = 0;
        };

        renderOps.push_back (std::make_unique<AddOp> (srcIndex, dstIndex));
    }

    JUCE_END_IGNORE_WARNINGS_MSVC

    void addClearMidiBufferOp (int index)
    {
        struct ClearOp final : public RenderOp
        {
            explicit ClearOp (int indexIn) : index (indexIn) {}

            void prepare (FloatType* const*, MidiBuffer* buffers) override
            {
                channelBuffer = buffers + index;
            }

            void process (const Context&) override
            {
                channelBuffer->clear();
            }

            void getAccess (GraphOpAccess& a) const override
            {
                a.writes.push_back (GraphOpAccess::midi (index));
            }

            MidiBuffer* channelBuffer = nullptr;
            int index = 0;
        };

        renderOps.push_back (std::make_unique<ClearOp> (index));
    }

    void addCopyMidiBufferOp (int srcIndex, int dstIndex)
    {
        struct CopyOp final : public RenderOp
        {
            explicit CopyOp (int fromIn, int toIn) : from (fromIn), to (toIn) {}

            void prepare (FloatType* const*, MidiBuffer* buffers) override
            {
                fromBuffer = buffers + from;
                toBuffer = buffers + to;
            }

            void process (const Context&) override
            {
                *toBuffer = *fromBuffer;
            }

            void getAccess (GraphOpAccess& a) const override
            {
                a.reads.push_back (GraphOpAccess::midi (from));
                a.writes.push_back (GraphOpAccess::midi (to));
            }

            MidiBuffer* fromBuffer = nullptr;
            MidiBuffer* toBuffer = nullptr;
            int from = 0, to = 0;
        };

        renderOps.push_back (std::make_unique<CopyOp> (srcIndex, dstIndex));
    }

    void addAddMidiBufferOp (int srcIndex, int dstIndex)
    {
        struct AddOp final : public RenderOp
        {
            explicit AddOp (int fromIn, int toIn) : from (fromIn), to (toIn) {}

            void prepare (FloatType* const*, MidiBuffer* buffers) override
            {
                fromBuffer = buffers + from;
                toBuffer = buffers + to;
            }

            void process (const Context& c) override
            {
                toBuffer->addEvents (*fromBuffer, 0, c.numSamples, 0);
            }

            void getAccess (GraphOpAccess& a) const override
            {
                a.reads.push_back (GraphOpAccess::midi (from));
                a.reads.push_back (GraphOpAccess::midi (to));
                a.writes.push_back (GraphOpAccess::midi (to));
            }

            MidiBuffer* fromBuffer = nullptr;
            MidiBuffer* toBuffer = nullptr;
            int from = 0, to = 0;
        };

        renderOps.push_back (std::make_unique<AddOp> (srcIndex, dstIndex));
    }

    // For the connection it delays
    void addDelayChannelOp (int chan, int delaySize, const AudioProcessorGraph::Connection& connection)
    {
        auto op = std::make_unique<DelayChannelOp> (chan, delaySize);
        delayOps.emplace_back (connection, op.get());
        renderOps.push_back (std::move (op));
    }

    /*  Carries on from what the sequence this one replaces was holding back, for each connection
        that's still delayed by as much, so that a change elsewhere in the graph doesn't leave a gap in
        it. The audio thread's, between blocks: nothing's allocated.
    */
    void takeDelaysFrom (GraphRenderSequence& previous) noexcept
    {
        auto old = previous.delayOps.begin();

        for (auto& [connection, op] : delayOps)
        {
            while (old != previous.delayOps.end() && old->first < connection)
                ++old;

            if (old == previous.delayOps.end())
                break;

            if (old->first == connection && old->second->buffer.size() == op->buffer.size())
            {
                std::swap (old->second->buffer, op->buffer);
                std::swap (old->second->readIndex, op->readIndex);
                std::swap (old->second->writeIndex, op->writeIndex);
            }
        }
    }

    void addProcessOp (const Node::Ptr& node,
                       const Array<int>& audioChannelsUsed,
                       int totalNumChans,
                       int midiBuffer)
    {
        auto op = [&]() -> std::unique_ptr<NodeOp>
        {
            if (auto* ioNode = dynamic_cast<const AudioProcessorGraph::AudioGraphIOProcessor*> (node->getProcessor()))
            {
                switch (ioNode->getType())
                {
                    case AudioProcessorGraph::AudioGraphIOProcessor::audioInputNode:
                        return std::make_unique<AudioInOp> (node, audioChannelsUsed, totalNumChans, midiBuffer);

                    case AudioProcessorGraph::AudioGraphIOProcessor::audioOutputNode:
                        return std::make_unique<AudioOutOp> (node, audioChannelsUsed, totalNumChans, midiBuffer);

                    case AudioProcessorGraph::AudioGraphIOProcessor::midiInputNode:
                        return std::make_unique<MidiInOp> (node, audioChannelsUsed, totalNumChans, midiBuffer);

                    case AudioProcessorGraph::AudioGraphIOProcessor::midiOutputNode:
                        return std::make_unique<MidiOutOp> (node, audioChannelsUsed, totalNumChans, midiBuffer);
                }
            }

            return std::make_unique<ProcessOp> (node,
                                                audioChannelsUsed,
                                                totalNumChans,
                                                midiBuffer);
        }();

        renderOps.push_back (std::move (op));
    }

    // numGraphChannels: as many as the graph has in or out, which the buffers it's given have
    void prepareBuffers (int blockSize, double sampleRate, int numGraphChannels)
    {
        preparedSampleRate = sampleRate;

        renderingBuffer.setSize (numBuffersNeeded + 1, blockSize);
        renderingBuffer.clear();
        currentAudioOutputBuffer.setSize (jmax (numBuffersNeeded + 1, numGraphChannels), blockSize);
        currentAudioOutputBuffer.clear();

        currentMidiOutputBuffer.clear();
        currentMidiOutputBuffer.ensureSize (1024);

        midiBuffers.clearQuick();
        midiBuffers.resize (numMidiBuffersNeeded);

        const int defaultMIDIBufferSize = 512;

        midiChunk.ensureSize (defaultMIDIBufferSize);

        for (auto&& m : midiBuffers)
            m.ensureSize (defaultMIDIBufferSize);

        std::sort (delayOps.begin(), delayOps.end(), [] (const auto& a, const auto& b) { return a.first < b.first; });

        for (const auto& op : renderOps)
            op->prepare (renderingBuffer.getArrayOfWritePointers(), midiBuffers.data());
    }


    int numBuffersNeeded = 0, numMidiBuffersNeeded = 0;
    double preparedSampleRate = 0.0;

    AudioBuffer<FloatType> renderingBuffer, currentAudioOutputBuffer;

    MidiBuffer currentMidiOutputBuffer;

    Array<MidiBuffer> midiBuffers;
    MidiBuffer midiChunk;

private:
    //==============================================================================
    struct NodeOp;

    struct RenderOp
    {
        virtual ~RenderOp() = default;
        virtual void prepare (FloatType* const*, MidiBuffer*) = 0;
        virtual void process (const Context&) = 0;

        // What it reads and writes, from which the ops that must run before it are found when
        // rendering in parallel (see GraphParallelPlan)
        virtual void getAccess (GraphOpAccess&) const = 0;

        // The node it processes, if it processes one
        virtual NodeOp* asNodeOp() noexcept   { return nullptr; }
    };

    struct NodeOp : public RenderOp
    {
        NodeOp (const Node::Ptr& n,
                const Array<int>& audioChannelsUsed,
                int totalNumChans,
                int midiBufferIndex)
            : node (n),
              processor (*n->getProcessor()),
              audioChannelsToUse (audioChannelsUsed),
              audioChannels ((size_t) jmax (1, totalNumChans), nullptr),
              midiBufferToUse (midiBufferIndex),
              usesMidi (processor.acceptsMidi() || processor.producesMidi()),
              wasSuspended (processor.isSuspended())
        {
            while (audioChannelsToUse.size() < (int) audioChannels.size())
                audioChannelsToUse.add (0);

            releases.ensureSize (1024);

            // Silence for a muted node's input-only channels, which are its sources' buffers
            // (see processMuted())
            mutedChannels.resize (audioChannels.size(), nullptr);

            if (const auto blockSize = processor.getBlockSize(); blockSize > 0)
                silentInputs.setSize ((int) audioChannels.size(), blockSize);
        }

        void prepare (FloatType* const* renderBuffer, MidiBuffer* buffers) final
        {
            for (size_t i = 0; i < audioChannels.size(); ++i)
                audioChannels[i] = renderBuffer[audioChannelsToUse.getUnchecked ((int) i)];

            midiBuffer = buffers + midiBufferToUse;

            // Room for the releases a suspended node adds (see releaseNotesFirst()), so swapping with
            // the spare buffer never leaves either too small to use without allocating
            midiBuffer->ensureSize (1024);
        }

        // Timed, for the node's load (see Node::getProcessingLoad()) and for deciding whether to
        // render in parallel
        void process (const Context& c) final
        {
            const auto start = Time::getHighResolutionTicks();
            const auto active = processNode (c);
            lastActive = active;
            const auto end = Time::getHighResolutionTicks();
            const auto seconds = Time::highResolutionTicksToSeconds (end - start);
            lastTiming = { node->nodeID, start, end, Thread::getCurrentThreadId() };

            // The graph's sample rate, not the processor's, which the message thread sets again
            // on the graph's I/O nodes as it rebuilds
            if (c.sampleRate <= 0.0 || c.numSamples <= 0)
                return;

            const auto blockSeconds = c.numSamples / c.sampleRate;
            lastLoad = (float) (seconds / blockSeconds);
            node->updateProcessingLoad (lastLoad, blockSeconds, active);
        }

        void getAccess (GraphOpAccess& a) const override
        {
            const auto numOuts = processor.getTotalNumOutputChannels();

            for (size_t i = 0; i < audioChannels.size(); ++i)
            {
                const auto index = audioChannelsToUse[(int) i];

                // Buffer 0 is the shared silence, which no node writes
                if (index == 0)
                    continue;

                a.reads.push_back (GraphOpAccess::audio (index));

                if ((int) i < numOuts)
                    a.writes.push_back (GraphOpAccess::audio (index));
            }

            a.reads.push_back (GraphOpAccess::midi (midiBufferToUse));
            a.writes.push_back (GraphOpAccess::midi (midiBufferToUse));
            getGlobalAccess (a);
        }

        // The graph's outputs, for the ops that write to them
        virtual void getGlobalAccess (GraphOpAccess&) const {}

        // Whether it's one of the plug-ins, rather than one of the graph's I/O nodes
        virtual bool isPluginOp() const noexcept   { return false; }

        NodeOp* asNodeOp() noexcept override   { return this; }

        const Node& getNode() const noexcept   { return *node; }

        // Its load in its last block, as a fraction of the block's duration, and whether it
        // processed in earnest then. Each block's tasks finish before the next block's plan is made
        float lastLoad = 0.0f;
        bool lastActive = true;

        // When it last processed, and where (see AudioProcessorGraph::getLastBlockTimings())
        AudioProcessorGraph::NodeTiming lastTiming;

        // Whether it processed in earnest: not suspended, bypassed or muted
        bool processNode (const Context& c)
        {
            processor.setPlayHead (c.audioPlayHead);

            auto numAudioChannels = [this]
            {
                if (const auto* proc = node->getProcessor())
                    if (proc->getTotalNumInputChannels() == 0 && proc->getTotalNumOutputChannels() == 0)
                        return 0;

                return (int) audioChannels.size();
            }();

            AudioBuffer<FloatType> buffer { audioChannels.data(), numAudioChannels, c.numSamples };

            if (processor.isSuspended())
            {
                // The node's MIDI buffer holds the events routed to it, which would otherwise pass
                // through a suspended node unprocessed. Only note releases pass, so the nodes after
                // it aren't left holding notes that started before it was suspended
                clearOutputs (buffer);

                if (usesMidi)
                {
                    addInputWhileSuspended (c.globalIO, *midiBuffer, c.numSamples);
                    keepOnlyReleases (*midiBuffer);
                }

                wasSuspended = true;
                wasOutputMuted = false;
                return false;
            }

            {
                // Notes it was playing when suspended never got their releases
                if (std::exchange (wasSuspended, false) && processor.acceptsMidi())
                    releaseNotesFirst (*midiBuffer);

                const auto bypass = node->isBypassedByGraph();

                // Ringing out in silence: no audio or new notes in, and nothing out but releases, so
                // its tails decay to nothing. Notes it's holding, e.g. with the sustain pedal, are
                // released as it starts, so they don't keep feeding its tails
                const auto outputMuted = node->isOutputMuted();

                if (outputMuted)
                {
                    if (usesMidi)
                        keepOnlyReleases (*midiBuffer);

                    if (! std::exchange (wasOutputMuted, true) && processor.acceptsMidi())
                        releaseNotesFirst (*midiBuffer);

                    processMuted (c, bypass, buffer);

                    if (usesMidi)
                        keepOnlyReleases (*midiBuffer);

                    return false;
                }

                wasOutputMuted = false;
                processWithBuffer (c.globalIO, bypass, buffer, *midiBuffer);
                return ! bypass;
            }
        }

        virtual void processWithBuffer (const GlobalIO&, bool bypass, AudioBuffer<FloatType>& audio, MidiBuffer& midi) = 0;

        // Only the node's own outputs. Its other channels, those beyond its outputs, which it only
        // reads, are its sources' buffers, which nodes after it may read too: e.g. a node with no
        // outputs, connected beside others from the same source, would otherwise wipe what they get
        void clearOutputs (AudioBuffer<FloatType>& buffer) const
        {
            const auto numOuts = jmin (buffer.getNumChannels(), processor.getTotalNumOutputChannels());

            for (int ch = 0; ch < numOuts; ++ch)
                buffer.clear (ch, 0, buffer.getNumSamples());
        }

        // Muted, ringing out: processed on silence, which is its own outputs cleared and, for the
        // channels it only reads, a silent buffer of its own rather than its sources' buffers, then
        // passing on nothing
        void processMuted (const Context& c, bool bypass, AudioBuffer<FloatType>& buffer)
        {
            const auto numChannels = buffer.getNumChannels();
            const auto numSamples = buffer.getNumSamples();
            const auto numOuts = jmin (numChannels, processor.getTotalNumOutputChannels());

            if (numSamples <= silentInputs.getNumSamples() && numChannels <= silentInputs.getNumChannels()
                && numChannels <= (int) mutedChannels.size())
            {
                for (int ch = 0; ch < numChannels; ++ch)
                    mutedChannels[(size_t) ch] = ch < numOuts ? buffer.getWritePointer (ch) : silentInputs.getWritePointer (ch);

                AudioBuffer<FloatType> silent { mutedChannels.data(), numChannels, numSamples };
                silent.clear();
                processWithBuffer (c.globalIO, bypass, silent, *midiBuffer);
            }

            clearOutputs (buffer);
        }

        // While suspended, the events a node would have passed on that come from outside the graph,
        // so their releases still pass (see MidiInOp)
        virtual void addInputWhileSuspended (const GlobalIO&, MidiBuffer&, int /*numSamples*/) {}

        // Note-offs, all notes off, all sound off and sustain off. From the raw bytes, so as not to
        // allocate on the audio thread
        void keepOnlyReleases (MidiBuffer& midi)
        {
            releases.clear();

            for (const auto event : midi)
            {
                const auto* d = event.data;
                const auto status = event.numBytes > 0 ? (d[0] & 0xf0) : 0;

                const bool isRelease = (status == 0x80 && event.numBytes >= 3)
                                    || (status == 0x90 && event.numBytes >= 3 && d[2] == 0)
                                    || (status == 0xb0 && event.numBytes >= 3
                                        && (d[1] == 123 || d[1] == 120 || (d[1] == 64 && d[2] < 64)));

                if (isRelease)
                    releases.addEvent (d, event.numBytes, event.samplePosition);
            }

            midi.swapWith (releases);
        }

        // Sustain off, all notes off and all sound off on every channel, before the block's own
        // events, so a note starting at its first sample still plays
        void releaseNotesFirst (MidiBuffer& midi)
        {
            releases.clear();

            for (int channel = 1; channel <= 16; ++channel)
            {
                releases.addEvent (MidiMessage::controllerEvent (channel, 64, 0), 0);
                releases.addEvent (MidiMessage::allNotesOff (channel), 0);
                releases.addEvent (MidiMessage::allSoundOff (channel), 0);
            }

            releases.addEvents (midi, 0, -1, 0);
            midi.swapWith (releases);
        }

        const Node::Ptr node;
        AudioProcessor& processor;
        MidiBuffer* midiBuffer = nullptr;

        Array<int> audioChannelsToUse;
        std::vector<FloatType*> audioChannels;
        std::vector<FloatType*> mutedChannels;
        AudioBuffer<FloatType> silentInputs;
        const int midiBufferToUse;

        const bool usesMidi;   // a node with no MIDI leaves its MIDI buffer alone
        bool wasSuspended, wasOutputMuted = false;
        MidiBuffer releases;
    };

    struct ProcessOp final : public NodeOp
    {
        ProcessOp (const Node::Ptr& n,
                   const Array<int>& audioChannelsUsed,
                   int totalNumChans,
                   int midiBufferIndex)
            : NodeOp (n, audioChannelsUsed, totalNumChans, midiBufferIndex),
              bypassMix (n->isBypassedByGraph() ? 1.0f : 0.0f),
              tapSampleRate (n->getProcessor()->getSampleRate())
        {
            // Room to crossfade a block as large as the processor was prepared for
            const auto blockSize = this->processor.getBlockSize();
            const auto sampleRate = this->processor.getSampleRate();

            if (blockSize > 0 && sampleRate > 0.0)
            {
                dryBuffer.setSize (jmax (1, totalNumChans), blockSize);
                bypassFadeStep = (float) (1.0 / jmax (1.0, sampleRate * bypassFadeSeconds));

                // A node in single precision in a graph in double converts through a buffer of
                // its own, not one shared by all such nodes, so that two can process at once
                // (see AudioProcessorGraph::setParallelProcessing())
                if (std::is_same_v<FloatType, double> && ! this->processor.isUsingDoublePrecision())
                    temporaryBuffer.setSize (jmax (1, totalNumChans), blockSize);
            }
        }

        bool isPluginOp() const noexcept override   { return true; }

        void processWithBuffer (const GlobalIO&, bool bypass, AudioBuffer<FloatType>& audio, MidiBuffer& midi) final
        {
            // Bypassed by the graph and faded out, it isn't waited for: the message thread can hold its
            // lock for long meanwhile, e.g. resetting it before it's switched back on, which for some
            // plug-ins takes tens of milliseconds. The input passes through, as it does bypassed
            const ScopedTryLock tryLock { this->processor.getCallbackLock(), false };

            if (bypass && exactlyEqual (bypassMix, 1.0f))
            {
                if (! tryLock.retryLock())
                {
                    this->processor.AudioProcessor::processBlockBypassed (audio, midi);
                    return;
                }
            }

            // Recursive, so held twice if it's been taken above
            const ScopedLock lock { this->processor.getCallbackLock() };

            // Suspended since it was looked at (see processNode()): whoever did so may already have
            // released its resources
            if (this->processor.isSuspended())
            {
                this->clearOutputs (audio);

                if (this->usesMidi)
                    this->keepOnlyReleases (midi);

                return;
            }

            // Under the lock, which Node::setTap() takes, so a tap taken away isn't called again.
            // Not while muted, when what it's given is silence and what it puts out isn't heard
            auto* tap = this->node->isOutputMuted() ? nullptr : this->node->getTap();
            const auto numChannels = audio.getNumChannels();

            if (tap != nullptr)
                tap->nodeInput (audio, jmin (numChannels, this->processor.getTotalNumInputChannels()), tapSampleRate);

            processLocked (bypass, audio, midi);

            if (tap != nullptr)
                tap->nodeOutput (audio, jmin (numChannels, this->processor.getTotalNumOutputChannels()), tapSampleRate);
        }

        void processLocked (bool bypass, AudioBuffer<FloatType>& audio, MidiBuffer& midi)
        {
            const auto target = bypass ? 1.0f : 0.0f;
            const auto numSamples = audio.getNumSamples();
            const auto numChannels = audio.getNumChannels();

            // Bypass switched without a bypass parameter, which a plug-in would smooth itself. Fades
            // between the processed audio and the input passed through as processBlockBypassed()
            // passes it, rather than stepping from one to the other, which clicks. If the block is
            // too large to fade, it switches straight away
            if (exactlyEqual (bypassMix, target) || bypassFadeStep <= 0.0f
                || numSamples > dryBuffer.getNumSamples() || numChannels > dryBuffer.getNumChannels())
            {
                bypassMix = target;
                callProcess (bypass, audio, midi);
                return;
            }

            // Only its outputs: channels beyond them it only reads, and may be shared with other nodes
            const auto numInputs = jmin (numChannels, this->processor.getTotalNumInputChannels());
            const auto numOutputs = jmin (numChannels, this->processor.getTotalNumOutputChannels());

            for (int ch = 0; ch < numOutputs; ++ch)
            {
                if (ch < numInputs)
                    dryBuffer.copyFrom (ch, 0, audio, ch, 0, numSamples);
                else
                    dryBuffer.clear (ch, 0, numSamples);
            }

            callProcess (false, audio, midi);

            auto mix = bypassMix;

            for (int i = 0; i < numSamples; ++i)
            {
                mix = mix < target ? jmin (target, mix + bypassFadeStep)
                                   : jmax (target, mix - bypassFadeStep);

                for (int ch = 0; ch < numOutputs; ++ch)
                {
                    auto* out = audio.getWritePointer (ch);
                    const auto dry = dryBuffer.getReadPointer (ch)[i];
                    out[i] = out[i] + (FloatType) mix * (dry - out[i]);
                }
            }

            bypassMix = mix;
        }

        void callProcess (bool bypass, AudioBuffer<float>& buffer, MidiBuffer& midi)
        {
            if (this->processor.isUsingDoublePrecision())
            {
                // The graph is processing in single-precision, but this node is expecting a
                // double-precision buffer. If the graph is using single-precision, it
                // should also have set its internal nodes to use single-precision
                // during prepareToPlay(). You should avoid calling setProcessingPrecision()
                // directly on processors within an AudioProcessorGraph.
                jassertfalse;
                buffer.clear();
                midi.clear();
            }
            else
            {
                processImpl (bypass, this->node->usesHostBypass(), this->processor, buffer, midi);
            }
        }

        void callProcess (bool bypass, AudioBuffer<double>& buffer, MidiBuffer& midi)
        {
            if (this->processor.isUsingDoublePrecision())
            {
                processImpl (bypass, this->node->usesHostBypass(), this->processor, buffer, midi);
            }
            else
            {
                // This branch will be taken if the graph is configured for double-precision but
                // this node only supports single-precision.
                temporaryBuffer.makeCopyOf (buffer, true);
                processImpl (bypass, this->node->usesHostBypass(), this->processor, temporaryBuffer, midi);

                // Back into its outputs only: channels beyond them it only reads, and may be another
                // node's, which a copy rounded to single precision would change
                const auto numSamples = buffer.getNumSamples();
                const auto numOutputs = jmin (buffer.getNumChannels(),
                                              temporaryBuffer.getNumChannels(),
                                              this->processor.getTotalNumOutputChannels());

                for (int ch = 0; ch < numOutputs; ++ch)
                {
                    if (temporaryBuffer.hasBeenCleared())
                    {
                        buffer.clear (ch, 0, numSamples);
                    }
                    else
                    {
                        const auto* source = temporaryBuffer.getReadPointer (ch);
                        std::copy (source, source + numSamples, buffer.getWritePointer (ch));
                    }
                }
            }
        }

        // Bypassed by the graph for a node set to use its bypass (see Node::setUsesHostBypass()):
        // AudioProcessor's own processBlockBypassed(), which passes the input through, not the
        // processor's. A hosted plug-in's can hand bypassing back to the plug-in, e.g. an AU's
        // sets its bypass property and renders it, which a plug-in that ignores that keeps processing
        template <typename Value>
        static void processImpl (bool bypass, bool passThrough, AudioProcessor& p, AudioBuffer<Value>& audio, MidiBuffer& midi)
        {
            if (bypass && passThrough)
                p.AudioProcessor::processBlockBypassed (audio, midi);
            else if (bypass)
                p.processBlockBypassed (audio, midi);
            else
                p.processBlock (audio, midi);
        }

        AudioBuffer<float> temporaryBuffer;

        // How far the output has faded from processed (0) to bypassed (1)
        static constexpr double bypassFadeSeconds = 0.015;
        AudioBuffer<FloatType> dryBuffer;
        float bypassMix = 0.0f, bypassFadeStep = 0.0f;

        // What it was prepared at. The ops are built again whenever the graph is prepared, so a
        // tap is told of a new rate from the first block played at it
        const double tapSampleRate;
    };

    struct MidiInOp final : public NodeOp
    {
        using NodeOp::NodeOp;

        void processWithBuffer (const GlobalIO& g, bool bypass, AudioBuffer<FloatType>& audio, MidiBuffer& midi) final
        {
            if (! bypass)
                midi.addEvents (g.midiIn, 0, audio.getNumSamples(), 0);
        }

        // Releases from the MIDI inputs still pass while suspended, so the nodes after it aren't
        // left holding notes played before
        void addInputWhileSuspended (const GlobalIO& g, MidiBuffer& midi, int numSamples) override
        {
            midi.addEvents (g.midiIn, 0, numSamples, 0);
        }
    };

    struct MidiOutOp final : public NodeOp
    {
        using NodeOp::NodeOp;

        void processWithBuffer (const GlobalIO& g, bool bypass, AudioBuffer<FloatType>& audio, MidiBuffer& midi) final
        {
            if (! bypass)
                g.midiOut.addEvents (midi, 0, audio.getNumSamples(), 0);
        }

        void getGlobalAccess (GraphOpAccess& a) const override
        {
            a.reads.push_back (GraphOpAccess::midiOut);
            a.writes.push_back (GraphOpAccess::midiOut);
        }
    };

    struct AudioInOp final : public NodeOp
    {
        using NodeOp::NodeOp;

        void processWithBuffer (const GlobalIO& g, bool bypass, AudioBuffer<FloatType>& audio, MidiBuffer&) final
        {
            if (bypass)
                return;

            const auto numAvailable = jmin (g.audioIn.getNumChannels(), audio.getNumChannels());

            for (int i = numAvailable; --i >= 0;)
                audio.copyFrom (i, 0, g.audioIn, i, 0, audio.getNumSamples());

            // Channels the graph has but wasn't given: silent, not what the buffers were last used for
            for (int i = numAvailable; i < audio.getNumChannels(); ++i)
                audio.clear (i, 0, audio.getNumSamples());
        }
    };

    struct AudioOutOp final : public NodeOp
    {
        using NodeOp::NodeOp;

        void processWithBuffer (const GlobalIO& g, bool bypass, AudioBuffer<FloatType>& audio, MidiBuffer&) final
        {
            if (bypass)
                return;

            for (int i = jmin (g.audioOut.getNumChannels(), audio.getNumChannels()); --i >= 0;)
                g.audioOut.addFrom (i, 0, audio, i, 0, audio.getNumSamples());
        }

        void getGlobalAccess (GraphOpAccess& a) const override
        {
            a.reads.push_back (GraphOpAccess::audioOut);
            a.writes.push_back (GraphOpAccess::audioOut);
        }
    };

    struct DelayChannelOp final : public RenderOp
    {
        DelayChannelOp (int chan, int delaySize)
            : buffer ((size_t) (delaySize + 1), (FloatType) 0),
              channel (chan),
              writeIndex (delaySize)
        {
        }

        void prepare (FloatType* const* renderBuffer, MidiBuffer*) override
        {
            channelBuffer = renderBuffer[channel];
        }

        void process (const Context& c) override
        {
            auto* data = channelBuffer;

            for (int i = c.numSamples; --i >= 0;)
            {
                buffer[(size_t) writeIndex] = *data;
                *data++ = buffer[(size_t) readIndex];

                if (++readIndex  >= (int) buffer.size()) readIndex = 0;
                if (++writeIndex >= (int) buffer.size()) writeIndex = 0;
            }
        }

        void getAccess (GraphOpAccess& a) const override
        {
            a.reads.push_back (GraphOpAccess::audio (channel));
            a.writes.push_back (GraphOpAccess::audio (channel));
        }

        std::vector<FloatType> buffer;
        FloatType* channelBuffer = nullptr;
        const int channel;
        int readIndex = 0, writeIndex;
    };

    std::vector<std::unique_ptr<RenderOp>> renderOps;
    std::vector<std::pair<AudioProcessorGraph::Connection, DelayChannelOp*>> delayOps;     // sorted by prepareBuffers()

public:
    //==============================================================================
    /*  Rendering in parallel (see AudioProcessorGraph::setParallelProcessing()).

        The ops run in the order the builder made them when rendering on one thread. To run them
        on several, each op is given the ops that must run before it: those that last wrote what
        it reads, and those that last wrote or since read what it writes. Every buffer then sees
        its ops in the same order as on one thread, so the output is the same, bit for bit, and
        sources added together into one input are added in the same order.

        Most ops are small (copies, clears, adds), so they're grouped into tasks, which is what
        one thread runs at a time: a chain of ops each with only the next after it, and an op
        that's only a step towards one task (a clear, a copy) joins that task. A task's ops run in
        their order on one thread.

        Needs the sequence built without reusing buffers, so branches don't share any.
    */
    struct ParallelPlan
    {
        std::vector<RenderOp*> taskOps;         // each task's ops, in the order they'd render on one thread
        std::vector<uint32> taskOpStarts;       // per task, and one past the last
        std::vector<NodeOp*> taskPlugins;       // each task's plug-in ops, whose loads it adds up
        std::vector<uint32> taskPluginStarts;
        std::vector<uint32> numPredecessors, successorStarts, successors, roots;
        int width = 0;                          // the most tasks that can run at once

        // The audio thread's, each block. Tasks are numbered in an order they can run in
        std::vector<float> expected, priority, measured, measuredAfter;
        std::vector<uint8> pinned;
        std::vector<uint32> rootOrder;
        AudioGraphWorkers::TaskGraph taskGraph;
    };

    void buildParallelPlan()
    {
        const auto numOps = (int) renderOps.size();
        std::vector<std::vector<int>> preds ((size_t) numOps), succs ((size_t) numOps);

        // Each op's predecessors, from what it reads and writes
        {
            struct Resource
            {
                int lastWriter = -1;
                std::vector<int> readersSince;
            };

            std::unordered_map<int64, Resource> resources;
            GraphOpAccess access;

            for (int j = 0; j < numOps; ++j)
            {
                access.reads.clear();
                access.writes.clear();
                renderOps[(size_t) j]->getAccess (access);

                auto& p = preds[(size_t) j];

                for (const auto r : access.reads)
                    if (const auto it = resources.find (r); it != resources.end() && it->second.lastWriter >= 0)
                        p.push_back (it->second.lastWriter);

                for (const auto w : access.writes)
                {
                    const auto& resource = resources[w];

                    if (resource.lastWriter >= 0)
                        p.push_back (resource.lastWriter);

                    p.insert (p.end(), resource.readersSince.begin(), resource.readersSince.end());
                }

                std::sort (p.begin(), p.end());
                p.erase (std::unique (p.begin(), p.end()), p.end());
                p.erase (std::remove (p.begin(), p.end(), j), p.end());

                for (const auto i : p)
                    succs[(size_t) i].push_back (j);

                for (const auto r : access.reads)
                    if (std::find (access.writes.begin(), access.writes.end(), r) == access.writes.end())
                        resources[r].readersSince.push_back (j);

                for (const auto w : access.writes)
                {
                    auto& resource = resources[w];
                    resource.lastWriter = j;
                    resource.readersSince.clear();
                }
            }
        }

        // Group the ops into tasks
        std::vector<int> group ((size_t) numOps);
        std::iota (group.begin(), group.end(), 0);

        const auto find = [&group] (int x)
        {
            while (group[(size_t) x] != x)
            {
                group[(size_t) x] = group[(size_t) group[(size_t) x]];
                x = group[(size_t) x];
            }

            return x;
        };

        const auto unite = [&] (int a, int b)
        {
            a = find (a);
            b = find (b);

            if (a != b)
                group[(size_t) jmax (a, b)] = jmin (a, b);
        };

        // A chain: an op whose only predecessor has it as its only successor
        for (int j = 0; j < numOps; ++j)
            if (preds[(size_t) j].size() == 1 && succs[(size_t) preds[(size_t) j].front()].size() == 1)
                unite (j, preds[(size_t) j].front());

        // A group with no plug-in in it, which is only a step towards one other group, joins that
        // group. Nothing else waits for it, so nothing is held up by its waiting for the other
        // group's predecessors too
        for (bool changed = true; changed;)
        {
            changed = false;
            std::vector<bool> hasPlugin ((size_t) numOps, false);
            std::vector<std::set<int>> groupSuccs ((size_t) numOps);

            for (int j = 0; j < numOps; ++j)
            {
                const auto g = find (j);

                if (auto* nodeOp = renderOps[(size_t) j]->asNodeOp(); nodeOp != nullptr && nodeOp->isPluginOp())
                    hasPlugin[(size_t) g] = true;

                for (const auto k : succs[(size_t) j])
                    if (const auto h = find (k); h != g)
                        groupSuccs[(size_t) g].insert (h);
            }

            // Every such group in one pass. A group's successors only change as groups merge,
            // which find() follows, and a group joining its only successor can't make a cycle
            for (int g = 0; g < numOps; ++g)
            {
                if (find (g) != g || hasPlugin[(size_t) g] || groupSuccs[(size_t) g].size() != 1)
                    continue;

                const auto target = find (*groupSuccs[(size_t) g].begin());

                if (target == g)
                    continue;

                unite (g, target);
                changed = true;
            }
        }

        // The groups' edges, then their order: each after all its predecessors
        std::map<int, int> groupIndex;

        for (int j = 0; j < numOps; ++j)
            groupIndex.emplace (find (j), 0);

        const auto numTasks = (int) groupIndex.size();
        std::vector<int> groupRoots;

        for (auto& [root, index] : groupIndex)
        {
            index = (int) groupRoots.size();
            groupRoots.push_back (root);
        }

        std::vector<std::set<int>> taskSuccs ((size_t) numTasks), taskPreds ((size_t) numTasks);

        for (int j = 0; j < numOps; ++j)
        {
            const auto a = groupIndex[find (j)];

            for (const auto k : succs[(size_t) j])
            {
                const auto b = groupIndex[find (k)];

                if (a != b)
                {
                    taskSuccs[(size_t) a].insert (b);
                    taskPreds[(size_t) b].insert (a);
                }
            }
        }

        std::vector<int> order, waiting ((size_t) numTasks);
        std::vector<int> level ((size_t) numTasks, 0);
        order.reserve ((size_t) numTasks);

        for (int t = 0; t < numTasks; ++t)
        {
            waiting[(size_t) t] = (int) taskPreds[(size_t) t].size();

            if (waiting[(size_t) t] == 0)
                order.push_back (t);
        }

        for (size_t i = 0; i < order.size(); ++i)
        {
            for (const auto succ : taskSuccs[(size_t) order[i]])
            {
                level[(size_t) succ] = jmax (level[(size_t) succ], level[(size_t) order[i]] + 1);

                if (--waiting[(size_t) succ] == 0)
                    order.push_back (succ);
            }
        }

        if ((int) order.size() != numTasks)
        {
            jassertfalse;   // the ops can't have a cycle, as each depends only on earlier ones
            return;
        }

        std::vector<int> taskNumber ((size_t) numTasks);

        for (int i = 0; i < numTasks; ++i)
            taskNumber[(size_t) order[(size_t) i]] = i;

        auto newPlan = std::make_unique<ParallelPlan>();
        auto& p = *newPlan;

        std::vector<std::vector<int>> opsOfTask ((size_t) numTasks);

        for (int j = 0; j < numOps; ++j)
            opsOfTask[(size_t) taskNumber[(size_t) groupIndex[find (j)]]].push_back (j);

        std::map<int, int> perLevel;

        for (int i = 0; i < numTasks; ++i)
        {
            const auto t = order[(size_t) i];

            p.taskOpStarts.push_back ((uint32) p.taskOps.size());
            p.taskPluginStarts.push_back ((uint32) p.taskPlugins.size());

            for (const auto j : opsOfTask[(size_t) i])
            {
                auto* op = renderOps[(size_t) j].get();
                p.taskOps.push_back (op);

                if (auto* nodeOp = op->asNodeOp(); nodeOp != nullptr && nodeOp->isPluginOp())
                    p.taskPlugins.push_back (nodeOp);
            }

            p.numPredecessors.push_back ((uint32) taskPreds[(size_t) t].size());
            p.successorStarts.push_back ((uint32) p.successors.size());

            std::vector<uint32> numbered;

            for (const auto succ : taskSuccs[(size_t) t])
                numbered.push_back ((uint32) taskNumber[(size_t) succ]);

            std::sort (numbered.begin(), numbered.end());
            p.successors.insert (p.successors.end(), numbered.begin(), numbered.end());

            if (taskPreds[(size_t) t].empty())
                p.roots.push_back ((uint32) i);

            p.width = jmax (p.width, ++perLevel[level[(size_t) t]]);
        }

        p.taskOpStarts.push_back ((uint32) p.taskOps.size());
        p.taskPluginStarts.push_back ((uint32) p.taskPlugins.size());
        p.successorStarts.push_back ((uint32) p.successors.size());

        p.expected.resize ((size_t) numTasks, 0.0f);
        p.priority.resize ((size_t) numTasks, 0.0f);
        p.measured.resize ((size_t) numTasks, 0.0f);
        p.measuredAfter.resize ((size_t) numTasks, 0.0f);
        p.pinned.resize ((size_t) numTasks, 0);
        p.rootOrder = p.roots;

        auto& g = p.taskGraph;
        g.numTasks = numTasks;
        g.numPredecessors = p.numPredecessors.data();
        g.successorStarts = p.successorStarts.data();
        g.successors = p.successors.data();
        g.roots = p.rootOrder.data();
        g.numRoots = (int) p.rootOrder.size();
        g.priority = p.priority.data();
        g.pinned = p.pinned.data();
        g.runTask = [] (void* context, int task)
        {
            auto& self = *static_cast<GraphRenderSequence*> (context);
            const auto& plan = *self.parallelPlan;

            for (auto i = plan.taskOpStarts[(size_t) task]; i < plan.taskOpStarts[(size_t) task + 1]; ++i)
                plan.taskOps[i]->process (*self.currentContext);
        };
        g.context = this;

        parallelPlan = std::move (newPlan);
    }

    struct PlanSize
    {
        int numOps = 0, numTasks = 0, width = 0;
    };

    int getTimings (AudioProcessorGraph::NodeTiming* dest, int maxNumTimings) const noexcept
    {
        int num = 0;

        for (const auto& op : renderOps)
            if (auto* nodeOp = op->asNodeOp(); nodeOp != nullptr && nodeOp->lastTiming.endTicks != 0 && num < maxNumTimings)
                dest[num++] = nodeOp->lastTiming;

        return num;
    }

    PlanSize getPlanSize() const
    {
        if (parallelPlan == nullptr)
            return { (int) renderOps.size(), 0, 0 };

        return { (int) renderOps.size(), parallelPlan->taskGraph.numTasks, parallelPlan->width };
    }

    // Whether to render this block on the workers too. Only while the graph's load is high and
    // spreading it helps; quick to start, as a node unbypassed or an instrument played can raise
    // the load at once, and slow to stop, so it doesn't go back and forth
    bool chooseParallel (const GraphParallelRequest& request, int numSamples)
    {
        auto& p = *parallelPlan;
        const auto numTasks = p.taskGraph.numTasks;

        float expectedTotal = 0.0f, measuredTotal = 0.0f, averageTotal = 0.0f;
        float pinnedExpected = 0.0f, pinnedAverage = 0.0f;   // all on the rendering thread, one after another

        for (int t = 0; t < numTasks; ++t)
        {
            float expected = 0.0f, average = 0.0f;
            uint8 pinned = 0;

            for (auto i = p.taskPluginStarts[(size_t) t]; i < p.taskPluginStarts[(size_t) t + 1]; ++i)
            {
                auto* op = p.taskPlugins[i];
                const auto& node = op->getNode();
                const auto load = node.getProcessingLoad();

                // What it's expected to take: while it's processing in earnest, what it takes
                // when busy, so an instrument waiting for notes counts as it will when played.
                // Whether it is, as of its last block: the processor's suspended flag belongs to
                // the message thread
                auto nodeExpected = op->lastActive ? jmax (load.busy, load.average) : load.average;

                // Just added: its average is still rising from nothing, and effects tend to process
                // in full at first, silent or not. Counted as nothing, a large graph just loaded
                // would render on one thread when it takes the most
                if (op->lastActive && node.isLoadStillUnknown())
                    nodeExpected = jmax (nodeExpected, op->lastLoad, unknownLoad);

                expected += nodeExpected;
                average += load.average;
                measuredTotal += op->lastLoad;
                pinned |= node.runsOnRenderingThread() ? 1 : 0;
            }

            p.expected[(size_t) t] = expected;
            p.measured[(size_t) t] = average;
            p.pinned[(size_t) t] = pinned;
            expectedTotal += expected;
            averageTotal += average;

            if (pinned != 0)
            {
                pinnedExpected += expected;
                pinnedAverage += average;
            }
        }

        // Each task's priority: its load and the longest chain after it, so the longest chain
        // starts first. And the longest chain as measured, on average, to show
        float criticalPath = 0.0f, measuredCriticalPath = 0.0f;

        for (int t = numTasks; --t >= 0;)
        {
            float after = 0.0f, measuredAfter = 0.0f;

            for (auto i = p.successorStarts[(size_t) t]; i < p.successorStarts[(size_t) t + 1]; ++i)
            {
                after = jmax (after, p.priority[p.successors[i]]);
                measuredAfter = jmax (measuredAfter, p.measuredAfter[p.successors[i]]);
            }

            p.priority[(size_t) t] = p.expected[(size_t) t] + after;
            p.measuredAfter[(size_t) t] = p.measured[(size_t) t] + measuredAfter;
            criticalPath = jmax (criticalPath, p.priority[(size_t) t]);
            measuredCriticalPath = jmax (measuredCriticalPath, p.measuredAfter[(size_t) t]);
        }

        // The pinned tasks take turns on the rendering thread, so together they're a chain too:
        // with every branch's plug-ins excluded, rendering in parallel wouldn't help
        criticalPath = jmax (criticalPath, pinnedExpected);
        measuredCriticalPath = jmax (measuredCriticalPath, pinnedAverage);

        // The roots, most urgent first
        for (size_t i = 1; i < p.rootOrder.size(); ++i)
        {
            const auto root = p.rootOrder[i];
            auto j = i;

            for (; j > 0 && p.priority[p.rootOrder[j - 1]] < p.priority[root]; --j)
                p.rootOrder[j] = p.rootOrder[j - 1];

            p.rootOrder[j] = root;
        }

        const auto blockSeconds = request.sampleRate > 0.0 ? numSamples / request.sampleRate : 0.0;

        if (blockSeconds <= 0.0)
            return false;

        // The highest load measured over the last 2 to 4 seconds
        windowPeak = jmax (windowPeak, measuredTotal);
        windowSeconds += blockSeconds;

        if (windowSeconds >= 2.0)
        {
            lastWindowPeak = std::exchange (windowPeak, 0.0f);
            windowSeconds = 0.0;
        }

        const auto load = jmax (expectedTotal, windowPeak, lastWindowPeak);

        // Waking the workers takes some tens of microseconds
        const auto wakeCost = (float) (40.0e-6 / blockSeconds);
        const auto helps = criticalPath + wakeCost < 0.8f * expectedTotal;

        if (request.mode == AudioProcessorGraph::ParallelMode::always)
        {
            inParallel = true;
        }
        else if (! inParallel)
        {
            if (load > 0.45f && helps)
            {
                inParallel = true;
                secondsNotNeeded = 0.0;
            }
        }
        else if (load < 0.30f || ! helps)
        {
            secondsNotNeeded += blockSeconds;

            if (secondsNotNeeded >= 10.0)
                inParallel = false;
        }
        else
        {
            secondsNotNeeded = 0.0;
        }

        if (request.state != nullptr)
        {
            request.state->expectedLoad.store (expectedTotal, std::memory_order_relaxed);
            request.state->criticalPath.store (criticalPath, std::memory_order_relaxed);
            request.state->measuredLoad.store (averageTotal, std::memory_order_relaxed);
            request.state->measuredCriticalPath.store (measuredCriticalPath, std::memory_order_relaxed);
            request.state->renderingInParallel.store (inParallel, std::memory_order_relaxed);
        }

        return inParallel;
    }

    bool renderInParallel (const Context& context, const GraphParallelRequest* request)
    {
        if (request == nullptr || parallelPlan == nullptr || request->workers == nullptr
            || request->mode == AudioProcessorGraph::ParallelMode::off)
        {
            if (request != nullptr && request->state != nullptr)
                request->state->renderingInParallel.store (false, std::memory_order_relaxed);

            return false;
        }

        if (! chooseParallel (*request, context.numSamples))
            return false;

        currentContext = &context;
        const auto helpers = jmax (1, parallelPlan->width - 1);
        const auto rendered = request->workers->run (parallelPlan->taskGraph, helpers);
        currentContext = nullptr;

        // Too many tasks for the workers: rendered on this thread after all
        if (! rendered && request->state != nullptr)
            request->state->renderingInParallel.store (false, std::memory_order_relaxed);

        return rendered;
    }

    std::unique_ptr<ParallelPlan> parallelPlan;
    const Context* currentContext = nullptr;    // while the workers render a block

    // The audio thread's
    bool inParallel = false;
    double secondsNotNeeded = 0.0, windowSeconds = 0.0;

    // What a plug-in just added is expected to take, as a fraction of the block, until it's known:
    // enough that ten or more of them render in parallel from their first block
    static constexpr float unknownLoad = 0.05f;

    float windowPeak = 0.0f, lastWindowPeak = 0.0f;
};

//==============================================================================
struct SequenceAndLatency
{
    using RenderSequenceVariant = std::variant<GraphRenderSequence<float>,
                                               GraphRenderSequence<double>>;

    RenderSequenceVariant sequence;
    int latencySamples = 0;
    int livePathLatencySamples = 0;     // the same if there are no live paths
};

//==============================================================================
class RenderSequenceBuilder
{
public:
    using Node           = AudioProcessorGraph::Node;
    using NodeID         = AudioProcessorGraph::NodeID;
    using Connection     = AudioProcessorGraph::Connection;
    using NodeAndChannel = AudioProcessorGraph::NodeAndChannel;

    static constexpr auto midiChannelIndex = AudioProcessorGraph::midiChannelIndex;

    // With reuseBuffers false, every buffer belongs to one node's output, or one copy, for the
    // whole block, as rendering in parallel needs: a buffer freed by one branch and taken by
    // another would make the second wait for the first
    template <typename FloatType>
    static SequenceAndLatency build (const Nodes& n, const Connections& c, bool reuseBuffers, bool livePathsFirst)
    {
        GraphRenderSequence<FloatType> sequence;
        const RenderSequenceBuilder builder (n, c, sequence, reuseBuffers, livePathsFirst);
        return { std::move (sequence), builder.totalLatency, builder.livePathLatency.value_or (builder.totalLatency) };
    }

private:
    //==============================================================================
    const Array<Node*> orderedNodes;
    const bool reuseBuffers, livePathsFirst;

    struct AssignedBuffer
    {
        NodeAndChannel channel;

        static constexpr AssignedBuffer createReadOnlyEmpty() noexcept    { return { { zeroNodeID, 0 } }; }
        static constexpr AssignedBuffer createFree() noexcept             { return { { freeNodeID, 0 } }; }

        constexpr bool isReadOnlyEmpty() const noexcept                   { return channel.nodeID == zeroNodeID; }
        constexpr bool isFree() const noexcept                            { return channel.nodeID == freeNodeID; }
        constexpr bool isAssigned() const noexcept                        { return ! (isReadOnlyEmpty() || isFree()); }

        constexpr void setFree() noexcept                                 { channel = { freeNodeID, 0 }; }
        constexpr void setAssignedToNonExistentNode() noexcept            { channel = { anonNodeID, 0 }; }

    private:
        constexpr static inline NodeID anonNodeID { 0x7ffffffd };
        constexpr static inline NodeID zeroNodeID { 0x7ffffffe };
        constexpr static inline NodeID freeNodeID { 0x7fffffff };
    };

    Array<AssignedBuffer> audioBuffers, midiBuffers;

    enum { readOnlyEmptyBufferIndex = 0 };

    // How late what comes out of a node is: at most, and what's live in it, if anything is (see
    // AudioProcessorGraph::setLivePathsFirst()). They differ once a live path has met a later one
    // that it didn't wait for
    struct NodeDelay
    {
        int total = 0;
        std::optional<int> live;
    };

    std::unordered_map<uint32, NodeDelay> delays;
    int totalLatency = 0;
    std::optional<int> livePathLatency;

    NodeDelay getNodeDelay (NodeID nodeID) const noexcept
    {
        const auto iter = delays.find (nodeID.uid);
        return iter != delays.end() ? iter->second : NodeDelay{};
    }

    // How late a node's inputs are once they're lined up, and how much each is delayed for that
    struct InputAlignment
    {
        NodeDelay lined;

        int getDelayFor (const NodeDelay& source) const noexcept
        {
            return source.live.has_value() ? *lined.live - *source.live : lined.total - source.total;
        }
    };

    InputAlignment getInputAlignment (const Connections& c, NodeID nodeID) const
    {
        const auto sources = c.getSourceNodesForDestination (nodeID);
        InputAlignment result;

        // Live ones with each other
        for (const auto& source : sources)
            if (const auto live = getNodeDelay (source).live)
                result.lined.live = jmax (result.lined.live.value_or (0), *live);

        // Then the rest with those, and with whatever else is in them, and each other
        for (const auto& source : sources)
        {
            const auto delay = getNodeDelay (source);
            result.lined.total = jmax (result.lined.total,
                                       delay.total + (delay.live.has_value() ? result.getDelayFor (delay) : 0));
        }

        return result;
    }

    static bool isSidechain (const AudioProcessor& processor, int inputChannel)
    {
        int busIndex = 0;
        processor.getOffsetInBusBufferForAbsoluteChannelIndex (true, inputChannel, busIndex);

        // By its name, as other inputs past the first can be ones the node passes on, e.g. a mixer's
        const auto* bus = busIndex > 0 ? processor.getBus (true, busIndex) : nullptr;
        return bus != nullptr && bus->getName().removeCharacters (" -_").containsIgnoreCase ("sidechain");
    }

    bool isOnLivePath (const Connections& c, const Node& node) const
    {
        if (! livePathsFirst)
            return false;

        using IO = AudioProcessorGraph::AudioGraphIOProcessor;
        if (node.isLiveSource())
            return true;

        const auto& processor = *node.getProcessor();

        if (const auto* io = dynamic_cast<const IO*> (&processor))
            if (io->getType() == IO::audioInputNode || io->getType() == IO::midiInputNode)
                return true;

        const auto hasLiveSource = [&] (const auto& sources)
        {
            return std::any_of (sources.begin(), sources.end(), [&] (const auto& s) { return getNodeDelay (s.nodeID).live.has_value(); });
        };

        bool hasAudioSource = false;

        for (int ch = 0; ch < processor.getTotalNumInputChannels(); ++ch)
        {
            const auto sources = c.getSourcesForDestination ({ node.nodeID, ch });

            if (sources.empty() || isSidechain (processor, ch))
                continue;

            if (hasLiveSource (sources))
                return true;

            hasAudioSource = true;
        }

        // MIDI plays an instrument, but only controls what sound goes through
        return ! hasAudioSource && hasLiveSource (c.getSourcesForDestination ({ node.nodeID, midiChannelIndex }));
    }

    //==============================================================================
    void getAllParentsOfNode (const NodeID& child,
                              std::set<NodeID>& parents,
                              const std::map<NodeID, std::set<NodeID>>& otherParents,
                              const Connections& c)
    {
        for (const auto& parentNode : c.getSourceNodesForDestination (child))
        {
            if (parentNode == child)
                continue;

            if (parents.insert (parentNode).second)
            {
                const auto parentParents = otherParents.find (parentNode);

                if (parentParents != otherParents.end())
                {
                    parents.insert (parentParents->second.begin(), parentParents->second.end());
                    continue;
                }

                getAllParentsOfNode (parentNode, parents, otherParents, c);
            }
        }
    }

    Array<Node*> createOrderedNodeList (const Nodes& n, const Connections& c)
    {
        Array<Node*> result;

        std::map<NodeID, std::set<NodeID>> nodeParents;

        for (auto& node : n.getNodes())
        {
            const auto nodeID = node->nodeID;
            int insertionIndex = 0;

            for (; insertionIndex < result.size(); ++insertionIndex)
            {
                auto& parents = nodeParents[result.getUnchecked (insertionIndex)->nodeID];

                if (parents.find (nodeID) != parents.end())
                    break;
            }

            result.insert (insertionIndex, node);
            getAllParentsOfNode (nodeID, nodeParents[node->nodeID], nodeParents, c);
        }

        return result;
    }

    //==============================================================================
    template <typename RenderSequence>
    int findBufferForInputAudioChannel (const Connections& c,
                                        const Connections::DestinationsForSources& reversed,
                                        RenderSequence& sequence,
                                        Node& node,
                                        const int inputChan,
                                        const int ourRenderingIndex,
                                        const InputAlignment& alignment)
    {
        auto& processor = *node.getProcessor();
        auto numOuts = processor.getTotalNumOutputChannels();

        auto sources = c.getSourcesForDestination ({ node.nodeID, inputChan });

        // Handle an unconnected input channel...
        if (sources.empty())
        {
            if (inputChan >= numOuts)
                return getSilentInputBuffer (sequence);

            auto index = getFreeBuffer (audioBuffers);
            sequence.addClearChannelOp (index);
            return index;
        }

        // Handle an input from a single source.
        if (sources.size() == 1)
        {
            // channel with a straightforward single input
            auto src = *sources.begin();

            int bufIndex = getBufferContaining (src);

            if (bufIndex < 0)
            {
                // Not found: a feedback loop, or a source channel that no longer exists, e.g. the
                // audio input node's once the device has fewer inputs. The read-only empty buffer
                // will do only if the node won't write to it: one processing in place writes its
                // output there, which every node given it then reads, its own next block included.
                // Otherwise a cleared buffer of its own, as for an unconnected input
                if (inputChan >= numOuts)
                    return getSilentInputBuffer (sequence);

                bufIndex = getFreeBuffer (audioBuffers);
                sequence.addClearChannelOp (bufIndex);
                return bufIndex;
            }

            const auto delayNeeded = alignment.getDelayFor (getNodeDelay (src.nodeID));
            const auto needsDelay = delayNeeded > 0;

            if ((inputChan < numOuts || needsDelay)
                && isBufferNeededLater (reversed, ourRenderingIndex, inputChan, src))
            {
                // We can't modify this channel because it's needed later by another node,
                // so we need to use a copy of it.
                // If the input channel index matches any output channel index, this implies that
                // the output would overwrite the content of the input buffer.
                // If the input needs to be delayed by some amount, this will modify the buffer
                // in-place which will produce the wrong delay if a subsequent input needs a
                // different delay value.
                auto newFreeBuffer = getFreeBuffer (audioBuffers);
                sequence.addCopyChannelOp (bufIndex, newFreeBuffer);
                bufIndex = newFreeBuffer;
            }

            if (needsDelay)
                sequence.addDelayChannelOp (bufIndex, delayNeeded, { src, { node.nodeID, inputChan } });

            return bufIndex;
        }

        // Handle a mix of several outputs coming into this input.
        int reusableInputIndex = -1;
        int bufIndex = -1;

        {
            auto i = 0;
            for (const auto& src : sources)
            {
                auto sourceBufIndex = getBufferContaining (src);

                if (sourceBufIndex >= 0 && ! isBufferNeededLater (reversed, ourRenderingIndex, inputChan, src))
                {
                    // we've found one of our input chans that can be re-used
                    reusableInputIndex = i;
                    bufIndex = sourceBufIndex;

                    const auto delayNeeded = alignment.getDelayFor (getNodeDelay (src.nodeID));

                    if (delayNeeded > 0)
                        sequence.addDelayChannelOp (bufIndex, delayNeeded, { src, { node.nodeID, inputChan } });

                    break;
                }

                ++i;
            }
        }

        if (reusableInputIndex < 0)
        {
            // can't re-use any of our input chans, so get a new one and copy everything into it
            bufIndex = getFreeBuffer (audioBuffers);
            jassert (bufIndex != 0);

            audioBuffers.getReference (bufIndex).setAssignedToNonExistentNode();

            auto srcIndex = getBufferContaining (*sources.begin());

            if (srcIndex < 0)
                sequence.addClearChannelOp (bufIndex);  // if not found, this is probably a feedback loop
            else
                sequence.addCopyChannelOp (srcIndex, bufIndex);

            reusableInputIndex = 0;
            const auto delayNeeded = alignment.getDelayFor (getNodeDelay (sources.begin()->nodeID));

            if (delayNeeded > 0)
                sequence.addDelayChannelOp (bufIndex, delayNeeded, { *sources.begin(), { node.nodeID, inputChan } });
        }

        {
            auto i = 0;
            for (const auto& src : sources)
            {
                if (i != reusableInputIndex)
                {
                    int srcIndex = getBufferContaining (src);

                    if (srcIndex >= 0)
                    {
                        const auto delayNeeded = alignment.getDelayFor (getNodeDelay (src.nodeID));

                        if (delayNeeded > 0)
                        {
                            if (! isBufferNeededLater (reversed, ourRenderingIndex, inputChan, src))
                            {
                                sequence.addDelayChannelOp (srcIndex, delayNeeded, { src, { node.nodeID, inputChan } });
                            }
                            else // buffer is reused elsewhere, can't be delayed
                            {
                                auto bufferToDelay = getFreeBuffer (audioBuffers);
                                sequence.addCopyChannelOp (srcIndex, bufferToDelay);
                                sequence.addDelayChannelOp (bufferToDelay, delayNeeded, { src, { node.nodeID, inputChan } });
                                srcIndex = bufferToDelay;
                            }
                        }

                        sequence.addAddChannelOp (srcIndex, bufIndex);
                    }
                }

                ++i;
            }
        }

        return bufIndex;
    }

    template <typename RenderSequence>
    int findBufferForInputMidiChannel (const Connections& c,
                                       const Connections::DestinationsForSources& reversed,
                                       RenderSequence& sequence,
                                       Node& node,
                                       int ourRenderingIndex)
    {
        auto& processor = *node.getProcessor();
        auto sources = c.getSourcesForDestination ({ node.nodeID, midiChannelIndex });

        // no midi inputs
        if (sources.empty())
        {
            auto midiBufferToUse = getFreeBuffer (midiBuffers); // need to pick a buffer even if the processor doesn't use midi

            if (processor.acceptsMidi() || processor.producesMidi())
                sequence.addClearMidiBufferOp (midiBufferToUse);

            return midiBufferToUse;
        }

        // one midi input
        if (sources.size() == 1)
        {
            auto src = *sources.begin();
            auto midiBufferToUse = getBufferContaining (src);

            if (midiBufferToUse >= 0)
            {
                if (isBufferNeededLater (reversed, ourRenderingIndex, midiChannelIndex, src))
                {
                    // can't mess up this channel because it's needed later by another node, so we
                    // need to use a copy of it
                    auto newFreeBuffer = getFreeBuffer (midiBuffers);
                    sequence.addCopyMidiBufferOp (midiBufferToUse, newFreeBuffer);
                    midiBufferToUse = newFreeBuffer;
                }
            }
            else
            {
                // probably a feedback loop, so just use an empty one, cleared, as a free buffer
                // can hold another node's events
                midiBufferToUse = getFreeBuffer (midiBuffers); // need to pick a buffer even if the processor doesn't use midi

                if (processor.acceptsMidi() || processor.producesMidi())
                    sequence.addClearMidiBufferOp (midiBufferToUse);
            }

            return midiBufferToUse;
        }

        // multiple midi inputs
        int midiBufferToUse = -1;
        int reusableInputIndex = -1;

        {
            auto i = 0;
            for (const auto& src : sources)
            {
                auto sourceBufIndex = getBufferContaining (src);

                if (sourceBufIndex >= 0
                    && ! isBufferNeededLater (reversed, ourRenderingIndex, midiChannelIndex, src))
                {
                    // we've found one of our input buffers that can be re-used
                    reusableInputIndex = i;
                    midiBufferToUse = sourceBufIndex;
                    break;
                }

                ++i;
            }
        }

        if (reusableInputIndex < 0)
        {
            // can't re-use any of our input buffers, so get a new one and copy everything into it
            midiBufferToUse = getFreeBuffer (midiBuffers);
            jassert (midiBufferToUse >= 0);

            auto srcIndex = getBufferContaining (*sources.begin());

            if (srcIndex >= 0)
                sequence.addCopyMidiBufferOp (srcIndex, midiBufferToUse);
            else
                sequence.addClearMidiBufferOp (midiBufferToUse);

            reusableInputIndex = 0;
        }

        {
            auto i = 0;
            for (const auto& src : sources)
            {
                if (i != reusableInputIndex)
                {
                    auto srcIndex = getBufferContaining (src);

                    if (srcIndex >= 0)
                        sequence.addAddMidiBufferOp (srcIndex, midiBufferToUse);
                }

                ++i;
            }
        }

        return midiBufferToUse;
    }

    template <typename RenderSequence>
    void createRenderingOpsForNode (const Connections& c,
                                    const Connections::DestinationsForSources& reversed,
                                    RenderSequence& sequence,
                                    Node& node,
                                    const int ourRenderingIndex)
    {
        auto& processor = *node.getProcessor();
        auto numIns  = processor.getTotalNumInputChannels();
        auto numOuts = processor.getTotalNumOutputChannels();
        auto totalChans = jmax (numIns, numOuts);

        Array<int> audioChannelsToUse;
        const auto alignment = getInputAlignment (c, node.nodeID);

        for (int inputChan = 0; inputChan < numIns; ++inputChan)
        {
            // get a list of all the inputs to this node
            auto index = findBufferForInputAudioChannel (c,
                                                         reversed,
                                                         sequence,
                                                         node,
                                                         inputChan,
                                                         ourRenderingIndex,
                                                         alignment);
            jassert (index >= 0);

            audioChannelsToUse.add (index);

            if (inputChan < numOuts)
                audioBuffers.getReference (index).channel = { node.nodeID, inputChan };
        }

        for (int outputChan = numIns; outputChan < numOuts; ++outputChan)
        {
            auto index = getFreeBuffer (audioBuffers);
            jassert (index != 0);
            audioChannelsToUse.add (index);

            audioBuffers.getReference (index).channel = { node.nodeID, outputChan };
        }

        auto midiBufferToUse = findBufferForInputMidiChannel (c, reversed, sequence, node, ourRenderingIndex);

        if (processor.producesMidi())
            midiBuffers.getReference (midiBufferToUse).channel = { node.nodeID, midiChannelIndex };

        const auto latency = node.getLatencyInGraph();
        const auto isLive = isOnLivePath (c, node);
        node.setOnLivePath (isLive);
        node.setInputLatency ({ alignment.lined.total, alignment.lined.live });

        NodeDelay delay;
        delay.total = alignment.lined.total + latency;

        if (livePathsFirst && node.doLivePathsWait())
            delay.live = delay.total;
        else if (isLive)
            delay.live = alignment.lined.live.value_or (0) + latency;

        delays[node.nodeID.uid] = delay;

        if (numOuts == 0)
        {
            totalLatency = jmax (totalLatency, delay.total);

            if (delay.live.has_value())
                livePathLatency = jmax (livePathLatency.value_or (0), *delay.live);
        }

        sequence.addProcessOp (node, audioChannelsToUse, totalChans, midiBufferToUse);
    }

    //==============================================================================
    // Silence for a channel the node only reads. The shared read-only buffer, unless buffers
    // aren't reused: then one of its own, cleared each block, so a node that writes to what it
    // should only read, running at the same time as others, can't spoil their silence
    template <typename RenderSequence>
    int getSilentInputBuffer (RenderSequence& sequence)
    {
        if (reuseBuffers)
            return readOnlyEmptyBufferIndex;

        const auto index = getFreeBuffer (audioBuffers);
        sequence.addClearChannelOp (index);
        return index;
    }

    int getFreeBuffer (Array<AssignedBuffer>& buffers) const
    {
        // A new one each time, held by no node's output yet, so it's never handed out again
        if (! reuseBuffers)
        {
            buffers.add (AssignedBuffer::createFree());
            buffers.getReference (buffers.size() - 1).setAssignedToNonExistentNode();
            return buffers.size() - 1;
        }

        for (int i = 1; i < buffers.size(); ++i)
            if (buffers.getReference (i).isFree())
                return i;

        buffers.add (AssignedBuffer::createFree());
        return buffers.size() - 1;
    }

    int getBufferContaining (NodeAndChannel output) const noexcept
    {
        int i = 0;

        for (auto& b : output.isMIDI() ? midiBuffers : audioBuffers)
        {
            if (b.channel == output)
                return i;

            ++i;
        }

        return -1;
    }

    void markAnyUnusedBuffersAsFree (const Connections::DestinationsForSources& c,
                                     Array<AssignedBuffer>& buffers,
                                     const int stepIndex)
    {
        for (auto& b : buffers)
            if (b.isAssigned() && ! isBufferNeededLater (c, stepIndex, -1, b.channel))
                b.setFree();
    }

    bool isBufferNeededLater (const Connections::DestinationsForSources& c,
                              const int stepIndexToSearchFrom,
                              const int inputChannelOfIndexToIgnore,
                              const NodeAndChannel output) const
    {
        if (orderedNodes.size() <= stepIndexToSearchFrom)
            return false;

        if (c.isSourceConnectedToDestinationNodeIgnoringChannel (output,
                                                                 orderedNodes.getUnchecked (stepIndexToSearchFrom)->nodeID,
                                                                 inputChannelOfIndexToIgnore))
        {
            return true;
        }

        return std::any_of (orderedNodes.begin() + stepIndexToSearchFrom + 1, orderedNodes.end(), [&] (const auto* node)
        {
            return c.isSourceConnectedToDestinationNodeIgnoringChannel (output, node->nodeID, -1);
        });
    }

    template <typename RenderSequence>
    RenderSequenceBuilder (const Nodes& n, const Connections& c, RenderSequence& sequence, bool reuse, bool liveFirst)
        : orderedNodes (createOrderedNodeList (n, c)), reuseBuffers (reuse), livePathsFirst (liveFirst)
    {
        audioBuffers.add (AssignedBuffer::createReadOnlyEmpty()); // first buffer is read-only zeros
        midiBuffers .add (AssignedBuffer::createReadOnlyEmpty());

        const auto reversed = c.getDestinationsForSources();

        for (int i = 0; i < orderedNodes.size(); ++i)
        {
            createRenderingOpsForNode (c, reversed, sequence, *orderedNodes.getUnchecked (i), i);

            if (reuseBuffers)
            {
                markAnyUnusedBuffersAsFree (reversed, audioBuffers, i);
                markAnyUnusedBuffersAsFree (reversed, midiBuffers, i);
            }
        }

        sequence.numBuffersNeeded = audioBuffers.size();
        sequence.numMidiBuffersNeeded = midiBuffers.size();
    }
};

//==============================================================================
/*  A full graph of audio processors, ready to process at a particular sample rate, block size,
    and precision.

    Instances of this class will be created on the main thread, and then passed over to the audio
    thread for processing.
*/
class RenderSequence
{
public:
    using AudioGraphIOProcessor = AudioProcessorGraph::AudioGraphIOProcessor;

    // With parallel, ready to render on workers too (see AudioProcessorGraph::setParallelProcessing())
    RenderSequence (const PrepareSettings s, const Nodes& n, const Connections& c, bool parallel, bool livePathsFirst, int numGraphChannels)
        : RenderSequence (s, parallel, livePathsFirst, n, c, numGraphChannels)
    {
    }

    template <typename FloatType>
    void process (AudioBuffer<FloatType>& audio, MidiBuffer& midi, AudioPlayHead* playHead,
                  const GraphParallelRequest* parallel = nullptr)
    {
        if (auto* s = std::get_if<GraphRenderSequence<FloatType>> (&sequence.sequence))
            s->perform (audio, midi, playHead, parallel);
        else
            jassertfalse; // Not prepared for this audio format!
    }

    auto getPlanSize() const
    {
        typename GraphRenderSequence<float>::PlanSize size;
        visitRenderSequence (*this, [&] (const auto& seq) { size = { seq.getPlanSize().numOps, seq.getPlanSize().numTasks, seq.getPlanSize().width }; });
        return size;
    }

    int getTimings (AudioProcessorGraph::NodeTiming* dest, int maxNumTimings) const noexcept
    {
        int num = 0;
        visitRenderSequence (*this, [&] (const auto& seq) { num = seq.getTimings (dest, maxNumTimings); });
        return num;
    }

    // See GraphRenderSequence::takeDelaysFrom()
    void takeDelaysFrom (RenderSequence& previous) noexcept
    {
        if (settings != previous.settings)
            return;

        visitRenderSequence (*this, [&] (auto& seq)
        {
            if (auto* old = std::get_if<std::decay_t<decltype (seq)>> (&previous.sequence.sequence))
                seq.takeDelaysFrom (*old);
        });
    }

    int getLatencySamples() const { return sequence.latencySamples; }
    int getLivePathLatencySamples() const { return sequence.livePathLatencySamples; }
    PrepareSettings getSettings() const { return settings; }

private:
    template <typename This, typename Callback>
    static void visitRenderSequence (This& t, Callback&& callback)
    {
        if (auto* sequence = std::get_if<GraphRenderSequence<float>>  (&t.sequence.sequence)) return callback (*sequence);
        if (auto* sequence = std::get_if<GraphRenderSequence<double>> (&t.sequence.sequence)) return callback (*sequence);
        jassertfalse;
    }

    RenderSequence (const PrepareSettings s, bool parallel, bool livePathsFirst, const Nodes& n, const Connections& c, int numGraphChannels)
        : RenderSequence (s,
                          s.precision == AudioProcessor::ProcessingPrecision::singlePrecision
                              ? RenderSequenceBuilder::build<float>  (n, c, ! parallel, livePathsFirst)
                              : RenderSequenceBuilder::build<double> (n, c, ! parallel, livePathsFirst),
                          parallel,
                          numGraphChannels)
    {
    }

    RenderSequence (const PrepareSettings s, SequenceAndLatency&& built, bool parallel, int numGraphChannels)
        : settings (s), sequence (std::move (built))
    {
        // The plan after the sequence is in its place, as its tasks point back to it
        visitRenderSequence (*this, [&] (auto& seq)
        {
            seq.prepareBuffers (settings.blockSize, settings.sampleRate, numGraphChannels);

            if (parallel)
                seq.buildParallelPlan();
        });
    }

    PrepareSettings settings;
    SequenceAndLatency sequence;
};

//==============================================================================
/*  Holds information about the properties of a graph node at the point it was prepared.

    If the bus layout or latency of a given node changes, the graph should be rebuilt so
    that channel connections are ordered correctly, and the graph's internal delay lines have
    the correct delay.
*/
class NodeAttributes
{
    auto tie() const { return std::tie (layout, latencySamples, livePathsWait, liveSource); }

public:
    AudioProcessor::BusesLayout layout;
    int latencySamples = 0;
    bool livePathsWait = false, liveSource = false;

    bool operator== (const NodeAttributes& other) const { return tie() == other.tie(); }
    bool operator!= (const NodeAttributes& other) const { return tie() != other.tie(); }
};

//==============================================================================
/*  Holds information about a particular graph configuration, without sharing ownership of any
    graph nodes. Can be checked for equality with other RenderSequenceSignature instances to see
    whether two graph configurations match.
*/
class RenderSequenceSignature
{
    auto tie() const { return std::tie (settings, connections, nodes); }

public:
    RenderSequenceSignature (const PrepareSettings s, const Nodes& n, const Connections& c)
        : settings (s), connections (c), nodes (getNodeMap (n)) {}

    bool operator== (const RenderSequenceSignature& other) const { return tie() == other.tie(); }
    bool operator!= (const RenderSequenceSignature& other) const { return tie() != other.tie(); }

private:
    using NodeMap = std::map<AudioProcessorGraph::NodeID, NodeAttributes>;

    static NodeMap getNodeMap (const Nodes& n)
    {
        const auto& nodeRefs = n.getNodes();
        NodeMap result;

        for (const auto& node : nodeRefs)
        {
            auto* proc = node->getProcessor();
            result.emplace (node->nodeID,
                            NodeAttributes { proc->getBusesLayout(),
                                             node->getLatencyInGraph(),
                                             node->doLivePathsWait(),
                                             node->isLiveSource() });
        }

        return result;
    }

    PrepareSettings settings;
    Connections connections;
    NodeMap nodes;
};

//==============================================================================
/*  Facilitates wait-free render-sequence updates.

    Topology updates always happen on the main thread (or synchronised with the main thread).
    After updating the graph, the 'baked' graph is passed to RenderSequenceExchange::set.
    At the top of the audio callback, RenderSequenceExchange::updateAudioThreadState will
    attempt to install the most-recently-baked graph, if there's one waiting.
*/
class RenderSequenceExchange final : private Timer
{
public:
    RenderSequenceExchange()
    {
        startTimer (500);
    }

    ~RenderSequenceExchange() override
    {
        stopTimer();
    }

    void set (std::unique_ptr<RenderSequence>&& next)
    {
        const SpinLock::ScopedLockType lock (mutex);
        // Once there's been none, the graph has stopped, and what it held back is out of date
        wasStopped = wasStopped || next == nullptr;
        mainThreadState = std::move (next);
        isNew = true;
    }

    /*  Call from the audio thread only. */
    void updateAudioThreadState()
    {
        const SpinLock::ScopedTryLockType lock (mutex);

        if (lock.isLocked() && isNew)
        {
            // Swap pointers rather than assigning to avoid calling delete here
            std::swap (mainThreadState, audioThreadState);
            isNew = false;

            if (audioThreadState != nullptr && mainThreadState != nullptr && ! wasStopped)
                audioThreadState->takeDelaysFrom (*mainThreadState);

            wasStopped = false;
        }
    }

    /*  Call from the audio thread only. */
    RenderSequence* getAudioThreadState() const { return audioThreadState.get(); }

private:
    void timerCallback() override
    {
        const SpinLock::ScopedLockType lock (mutex);

        if (! isNew)
            mainThreadState.reset();
    }

    SpinLock mutex;
    std::unique_ptr<RenderSequence> mainThreadState, audioThreadState;
    bool isNew = false, wasStopped = false;
};

//==============================================================================
class AudioProcessorGraph::Pimpl
{
public:
    explicit Pimpl (AudioProcessorGraph& o) : owner (&o) {}

    const auto& getNodes() const { return nodes.getNodes(); }

    void clear (UpdateKind updateKind)
    {
        if (getNodes().isEmpty())
            return;

        nodes = Nodes{};
        connections = Connections{};
        nodeStates.clear();
        topologyChanged (updateKind);
    }

    auto getNodeForId (NodeID nodeID) const
    {
        return nodes.getNodeForId (nodeID);
    }

    Node::Ptr addNode (std::unique_ptr<AudioProcessor> newProcessor,
                       std::optional<NodeID> nodeID,
                       UpdateKind updateKind)
    {
        if (newProcessor.get() == owner)
        {
            jassertfalse;
            return nullptr;
        }

        const auto idToUse = nodeID.value_or (NodeID { lastNodeID.uid + 1 });

        auto added = nodes.addNode (std::move (newProcessor), idToUse);

        if (added == nullptr)
            return nullptr;

        if (lastNodeID < idToUse)
            lastNodeID = idToUse;

        setParentGraph (added->getProcessor());

        topologyChanged (updateKind);
        return added;
    }

    Node::Ptr removeNode (NodeID nodeID, UpdateKind updateKind)
    {
        connections.disconnectNode (nodeID);
        auto result = nodes.removeNode (nodeID);
        nodeStates.removeNode (nodeID);
        topologyChanged (updateKind);
        return result;
    }

    std::vector<Connection> getConnections() const
    {
        return connections.getConnections();
    }

    bool isConnected (const Connection& c) const
    {
        return connections.isConnected (c);
    }

    bool isConnected (NodeID srcID, NodeID destID) const
    {
        return connections.isConnected (srcID, destID);
    }

    bool isAnInputTo (const Node& src, const Node& dst) const
    {
        return isAnInputTo (src.nodeID, dst.nodeID);
    }

    bool isAnInputTo (NodeID src, NodeID dst) const
    {
        return connections.isAnInputTo (src, dst);
    }

    bool canConnect (const Connection& c) const
    {
        return connections.canConnect (nodes, c);
    }

    bool addConnection (const Connection& c, UpdateKind updateKind)
    {
        if (! connections.addConnection (nodes, c))
            return false;

        jassert (isConnected (c));
        topologyChanged (updateKind);
        return true;
    }

    bool removeConnection (const Connection& c, UpdateKind updateKind)
    {
        if (! connections.removeConnection (c))
            return false;

        topologyChanged (updateKind);
        return true;
    }

    bool disconnectNode (NodeID nodeID, UpdateKind updateKind)
    {
        if (! connections.disconnectNode (nodeID))
            return false;

        topologyChanged (updateKind);
        return true;
    }

    bool isConnectionLegal (const Connection& c) const
    {
        return connections.isConnectionLegal (nodes, c);
    }

    bool removeIllegalConnections (UpdateKind updateKind)
    {
        const auto result = connections.removeIllegalConnections (nodes);
        topologyChanged (updateKind);
        return result;
    }

    //==============================================================================
    void prepareToPlay (double sampleRate, int estimatedSamplesPerBlock)
    {
        owner->setRateAndBufferSizeDetails (sampleRate, estimatedSamplesPerBlock);

        PrepareSettings settings;
        settings.precision  = owner->getProcessingPrecision();
        settings.sampleRate = sampleRate;
        settings.blockSize  = estimatedSamplesPerBlock;

        nodeStates.setState (settings);

        topologyChanged (RebuildKind::immediate);
    }

    void releaseResources()
    {
        nodeStates.setState (nullopt);
        topologyChanged (RebuildKind::immediate);
    }

    void rebuild (UpdateKind updateKind)
    {
        rebuild (getRebuildKind (updateKind));
    }

    void reset()
    {
        for (auto* n : getNodes())
            n->getProcessor()->reset();
    }

    void setNonRealtime (bool isProcessingNonRealtime)
    {
        for (auto* n : getNodes())
            n->getProcessor()->setNonRealtime (isProcessingNonRealtime);
    }

    template <typename Value>
    void processBlock (AudioBuffer<Value>& audio, MidiBuffer& midi, AudioPlayHead* playHead)
    {
        renderSequenceExchange.updateAudioThreadState();

        if (renderSequenceExchange.getAudioThreadState() == nullptr && MessageManager::getInstance()->isThisTheMessageThread())
            handleAsyncUpdate();

        if (owner->isNonRealtime())
        {
            while (renderSequenceExchange.getAudioThreadState() == nullptr)
            {
                Thread::sleep (1);
                renderSequenceExchange.updateAudioThreadState();
            }
        }

        auto* state = renderSequenceExchange.getAudioThreadState();

        // Only process if the graph has the correct blockSize, sampleRate etc.
        if (state != nullptr && state->getSettings() == nodeStates.getLastRequestedSettings())
        {
            const GraphParallelRequest request { parallelWorkers.load (std::memory_order_acquire),
                                                 parallelMode.load (std::memory_order_relaxed),
                                                 state->getSettings().sampleRate,
                                                 &parallelState };
            state->process (audio, midi, playHead, &request);
        }
        else
        {
            audio.clear();
            midi.clear();
        }
    }

    /*  Call from the audio thread only. */
    auto* getAudioThreadState() const { return renderSequenceExchange.getAudioThreadState(); }

private:
    enum class RebuildKind
    {
        none,                   // no rebuild
        async,                  // always async on main thread
        syncIfMainThread,       // sync if the rebuild request is on the main thread, async otherwise
        immediate,              // synchronous regardless of the thread making the rebuild request
    };

    static RebuildKind getRebuildKind (UpdateKind kind)
    {
        switch (kind)
        {
            case UpdateKind::async:
                return RebuildKind::async;

            case UpdateKind::sync:
                return RebuildKind::syncIfMainThread;

            case UpdateKind::none:
                return RebuildKind::none;
        }

        jassertfalse;
        return RebuildKind::syncIfMainThread;
    }

    void setParentGraph (AudioProcessor* p) const
    {
        if (auto* ioProc = dynamic_cast<AudioGraphIOProcessor*> (p))
            ioProc->setParentGraph (owner);
    }

    void topologyChanged (UpdateKind kind)
    {
        topologyChanged (getRebuildKind (kind));
    }

    void topologyChanged (RebuildKind kind)
    {
        owner->sendChangeMessage();
        rebuild (kind);
    }

    void rebuild (RebuildKind kind)
    {
        if (kind == RebuildKind::none)
            return;

        const auto immediate = kind == RebuildKind::immediate
                               || (kind == RebuildKind::syncIfMainThread
                                   && MessageManager::getInstance()->isThisTheMessageThread());

        if (immediate)
        {
            updater.cancelPendingUpdate();
            handleAsyncUpdate();
        }
        else
        {
            updater.triggerAsyncUpdate();
        }
    }

    void handleAsyncUpdate()
    {
        if (const auto newSettings = nodeStates.applySettings (nodes))
        {
            for (const auto node : nodes.getNodes())
                setParentGraph (node->getProcessor());

            const auto rendered = connections.getRendered (nodes);
            const RenderSequenceSignature newSignature (*newSettings, nodes, rendered);

            if (std::exchange (lastBuiltSequence, newSignature) != newSignature)
            {
                auto sequence = std::make_unique<RenderSequence> (*newSettings, nodes, rendered, buildForParallel, livePathsFirst,
                                                                  jmax (owner->getTotalNumInputChannels(), owner->getTotalNumOutputChannels()));

                // Told either way, as setLatencySamples() says so only if the longest changed
                const auto newLive = sequence->getLivePathLatencySamples();
                const auto onlyLiveChanged = std::exchange (livePathLatency, newLive) != newLive
                                             && owner->getLatencySamples() == sequence->getLatencySamples();
                owner->setLatencySamples (sequence->getLatencySamples());

                if (onlyLiveChanged)
                    owner->updateHostDisplay (AudioProcessorListener::ChangeDetails().withLatencyChanged (true));

                const auto size = sequence->getPlanSize();
                builtOps = size.numOps;
                builtTasks = size.numTasks;
                builtWidth = size.width;
                renderSequenceExchange.set (std::move (sequence));
            }
        }
        else
        {
            lastBuiltSequence.reset();
            renderSequenceExchange.set (nullptr);
        }
    }

public:
    void setParallelProcessing (AudioGraphWorkers* workers, ParallelMode mode)
    {
        const auto wanted = workers != nullptr && mode != ParallelMode::off;

        parallelWorkers.store (workers, std::memory_order_release);
        parallelMode.store (mode, std::memory_order_relaxed);

        if (std::exchange (buildForParallel, wanted) != wanted)
        {
            lastBuiltSequence.reset();
            rebuild (RebuildKind::syncIfMainThread);
        }
    }

    void setLivePathsFirst (bool shouldPutLivePathsFirst)
    {
        if (std::exchange (livePathsFirst, shouldPutLivePathsFirst) != shouldPutLivePathsFirst)
        {
            lastBuiltSequence.reset();
            rebuild (RebuildKind::syncIfMainThread);
        }
    }

    int getLivePathLatencySamples() const noexcept    { return livePathLatency; }

    int getLastBlockTimings (NodeTiming* dest, int maxNumTimings) const noexcept
    {
        const auto* state = renderSequenceExchange.getAudioThreadState();
        return state != nullptr ? state->getTimings (dest, maxNumTimings) : 0;
    }

    ParallelInfo getParallelInfo() const
    {
        ParallelInfo info;
        info.numOps = builtOps;
        info.numTasks = builtTasks;
        info.width = builtWidth;
        info.renderingInParallel = parallelState.renderingInParallel.load (std::memory_order_relaxed);
        info.expectedLoad = parallelState.expectedLoad.load (std::memory_order_relaxed);
        info.criticalPath = parallelState.criticalPath.load (std::memory_order_relaxed);
        info.measuredLoad = parallelState.measuredLoad.load (std::memory_order_relaxed);
        info.measuredCriticalPath = parallelState.measuredCriticalPath.load (std::memory_order_relaxed);
        return info;
    }

private:
    std::atomic<AudioGraphWorkers*> parallelWorkers { nullptr };
    std::atomic<ParallelMode> parallelMode { ParallelMode::off };
    GraphParallelState parallelState;
    bool buildForParallel = false;                  // the message thread's
    int builtOps = 0, builtTasks = 0, builtWidth = 0;
    bool livePathsFirst = false;
    int livePathLatency = 0;

    AudioProcessorGraph* owner = nullptr;
    Nodes nodes;
    Connections connections;
    NodeStates nodeStates;
    RenderSequenceExchange renderSequenceExchange;
    NodeID lastNodeID;
    std::optional<RenderSequenceSignature> lastBuiltSequence;
    LockingAsyncUpdater updater { [this] { handleAsyncUpdate(); } };
};

//==============================================================================
AudioProcessorGraph::AudioProcessorGraph() : pimpl (std::make_unique<Pimpl> (*this)) {}
AudioProcessorGraph::~AudioProcessorGraph() = default;

const String AudioProcessorGraph::getName() const                   { return "Audio Graph"; }
bool AudioProcessorGraph::supportsDoublePrecisionProcessing() const { return true; }
double AudioProcessorGraph::getTailLengthSeconds() const            { return 0; }
bool AudioProcessorGraph::acceptsMidi() const                       { return true; }
bool AudioProcessorGraph::producesMidi() const                      { return true; }
void AudioProcessorGraph::getStateInformation (MemoryBlock&)        {}
void AudioProcessorGraph::setStateInformation (const void*, int)    {}

void AudioProcessorGraph::Node::setTap (NodeTap* newTap)
{
    tap.store (newTap, std::memory_order_release);

    // The node reads its tap under this lock as it processes (see ProcessOp), so once it's
    // taken, a block that read the previous tap has finished with it
    const ScopedLock lock { processor->getCallbackLock() };
}

void AudioProcessorGraph::processBlock (AudioBuffer<float>&  audio, MidiBuffer& midi)                       { return pimpl->processBlock (audio, midi, getPlayHead()); }
void AudioProcessorGraph::processBlock (AudioBuffer<double>& audio, MidiBuffer& midi)                       { return pimpl->processBlock (audio, midi, getPlayHead()); }
std::vector<AudioProcessorGraph::Connection> AudioProcessorGraph::getConnections() const                    { return pimpl->getConnections(); }
bool AudioProcessorGraph::addConnection (const Connection& c, UpdateKind updateKind)                        { return pimpl->addConnection (c, updateKind); }
bool AudioProcessorGraph::removeConnection (const Connection& c, UpdateKind updateKind)                     { return pimpl->removeConnection (c, updateKind); }
void AudioProcessorGraph::prepareToPlay (double sampleRate, int estimatedSamplesPerBlock)                   { return pimpl->prepareToPlay (sampleRate, estimatedSamplesPerBlock); }
void AudioProcessorGraph::clear (UpdateKind updateKind)                                                     { return pimpl->clear (updateKind); }
const ReferenceCountedArray<AudioProcessorGraph::Node>& AudioProcessorGraph::getNodes() const noexcept      { return pimpl->getNodes(); }
AudioProcessorGraph::Node* AudioProcessorGraph::getNodeForId (NodeID x) const                               { return pimpl->getNodeForId (x).get(); }
bool AudioProcessorGraph::disconnectNode (NodeID nodeID, UpdateKind updateKind)                             { return pimpl->disconnectNode (nodeID, updateKind); }
void AudioProcessorGraph::releaseResources()                                                                { return pimpl->releaseResources(); }
bool AudioProcessorGraph::removeIllegalConnections (UpdateKind updateKind)                                  { return pimpl->removeIllegalConnections (updateKind); }
void AudioProcessorGraph::rebuild()                                                                         { return pimpl->rebuild (UpdateKind::sync); }
void AudioProcessorGraph::setParallelProcessing (AudioGraphWorkers* w, ParallelMode m)                      { pimpl->setParallelProcessing (w, m); }
void AudioProcessorGraph::setLivePathsFirst (bool first)                                                    { pimpl->setLivePathsFirst (first); }
int AudioProcessorGraph::getLivePathLatencySamples() const                                                  { return pimpl->getLivePathLatencySamples(); }
AudioProcessorGraph::ParallelInfo AudioProcessorGraph::getParallelInfo() const                              { return pimpl->getParallelInfo(); }
int AudioProcessorGraph::getLastBlockTimings (NodeTiming* d, int n) const noexcept                          { return pimpl->getLastBlockTimings (d, n); }
void AudioProcessorGraph::reset()                                                                           { return pimpl->reset(); }
bool AudioProcessorGraph::canConnect (const Connection& c) const                                            { return pimpl->canConnect (c); }
bool AudioProcessorGraph::isConnected (const Connection& c) const noexcept                                  { return pimpl->isConnected (c); }
bool AudioProcessorGraph::isConnected (NodeID a, NodeID b) const noexcept                                   { return pimpl->isConnected (a, b); }
bool AudioProcessorGraph::isConnectionLegal (const Connection& c) const                                     { return pimpl->isConnectionLegal (c); }
bool AudioProcessorGraph::isAnInputTo (const Node& source, const Node& destination) const noexcept          { return pimpl->isAnInputTo (source, destination); }
bool AudioProcessorGraph::isAnInputTo (NodeID source, NodeID destination) const noexcept                    { return pimpl->isAnInputTo (source, destination); }

AudioProcessorGraph::Node::Ptr AudioProcessorGraph::addNode (std::unique_ptr<AudioProcessor> newProcessor,
                                                             std::optional<NodeID> nodeId,
                                                             UpdateKind updateKind)
{
    return pimpl->addNode (std::move (newProcessor), nodeId, updateKind);
}

void AudioProcessorGraph::setNonRealtime (bool isProcessingNonRealtime) noexcept
{
    AudioProcessor::setNonRealtime (isProcessingNonRealtime);
    pimpl->setNonRealtime (isProcessingNonRealtime);
}

AudioProcessorGraph::Node::Ptr AudioProcessorGraph::removeNode (NodeID nodeID, UpdateKind updateKind)
{
    return pimpl->removeNode (nodeID, updateKind);
}

AudioProcessorGraph::Node::Ptr AudioProcessorGraph::removeNode (Node* node, UpdateKind updateKind)
{
    if (node != nullptr)
        return removeNode (node->nodeID, updateKind);

    jassertfalse;
    return {};
}

//==============================================================================
AudioProcessorGraph::AudioGraphIOProcessor::AudioGraphIOProcessor (const IODeviceType deviceType)
    : type (deviceType)
{
}

AudioProcessorGraph::AudioGraphIOProcessor::~AudioGraphIOProcessor() = default;

const String AudioProcessorGraph::AudioGraphIOProcessor::getName() const
{
    switch (type)
    {
        case audioOutputNode:   return "Audio Output";
        case audioInputNode:    return "Audio Input";
        case midiOutputNode:    return "MIDI Output";
        case midiInputNode:     return "MIDI Input";
        default:                break;
    }

    return {};
}

void AudioProcessorGraph::AudioGraphIOProcessor::fillInPluginDescription (PluginDescription& d) const
{
    d.name = getName();
    d.category = "I/O devices";
    d.pluginFormatName = "Internal";
    d.manufacturerName = "JUCE";
    d.version = "1.0";
    d.isInstrument = false;

    d.deprecatedUid = d.uniqueId = d.name.hashCode();

    d.numInputChannels = getTotalNumInputChannels();

    if (type == audioOutputNode && graph != nullptr)
        d.numInputChannels = graph->getTotalNumInputChannels();

    d.numOutputChannels = getTotalNumOutputChannels();

    if (type == audioInputNode && graph != nullptr)
        d.numOutputChannels = graph->getTotalNumOutputChannels();
}

void AudioProcessorGraph::AudioGraphIOProcessor::prepareToPlay (double, int)
{
    jassert (graph != nullptr);
}

void AudioProcessorGraph::AudioGraphIOProcessor::releaseResources()
{
}

bool AudioProcessorGraph::AudioGraphIOProcessor::supportsDoublePrecisionProcessing() const
{
    return true;
}

void AudioProcessorGraph::AudioGraphIOProcessor::processBlock (AudioBuffer<float>&, MidiBuffer&)
{
    // The graph should never call this!
    jassertfalse;
}

void AudioProcessorGraph::AudioGraphIOProcessor::processBlock (AudioBuffer<double>&, MidiBuffer&)
{
    // The graph should never call this!
    jassertfalse;
}

double AudioProcessorGraph::AudioGraphIOProcessor::getTailLengthSeconds() const
{
    return 0;
}

bool AudioProcessorGraph::AudioGraphIOProcessor::acceptsMidi() const
{
    return type == midiOutputNode;
}

bool AudioProcessorGraph::AudioGraphIOProcessor::producesMidi() const
{
    return type == midiInputNode;
}

bool AudioProcessorGraph::AudioGraphIOProcessor::isInput() const noexcept           { return type == audioInputNode  || type == midiInputNode; }
bool AudioProcessorGraph::AudioGraphIOProcessor::isOutput() const noexcept          { return type == audioOutputNode || type == midiOutputNode; }

bool AudioProcessorGraph::AudioGraphIOProcessor::hasEditor() const                  { return false; }
AudioProcessorEditor* AudioProcessorGraph::AudioGraphIOProcessor::createEditor()    { return nullptr; }

int AudioProcessorGraph::AudioGraphIOProcessor::getNumPrograms()                    { return 0; }
int AudioProcessorGraph::AudioGraphIOProcessor::getCurrentProgram()                 { return 0; }
void AudioProcessorGraph::AudioGraphIOProcessor::setCurrentProgram (int)            { }

const String AudioProcessorGraph::AudioGraphIOProcessor::getProgramName (int)       { return {}; }
void AudioProcessorGraph::AudioGraphIOProcessor::changeProgramName (int, const String&) {}

void AudioProcessorGraph::AudioGraphIOProcessor::getStateInformation (MemoryBlock&)     {}
void AudioProcessorGraph::AudioGraphIOProcessor::setStateInformation (const void*, int) {}

void AudioProcessorGraph::AudioGraphIOProcessor::setParentGraph (AudioProcessorGraph* const newGraph)
{
    graph = newGraph;

    if (graph == nullptr)
        return;

    setPlayConfigDetails (type == audioOutputNode ? newGraph->getTotalNumOutputChannels() : 0,
                          type == audioInputNode  ? newGraph->getTotalNumInputChannels()  : 0,
                          getSampleRate(),
                          getBlockSize());

    updateHostDisplay();
}

//==============================================================================
//==============================================================================
#if JUCE_UNIT_TESTS

class AudioProcessorGraphTests final : public UnitTest
{
public:
    AudioProcessorGraphTests()
        : UnitTest ("AudioProcessorGraph", UnitTestCategories::audioProcessors) {}

    void runTest() override
    {
        const ScopedJuceInitialiser_GUI scope;

        const auto midiChannel = AudioProcessorGraph::midiChannelIndex;

        beginTest ("isConnected returns true when two nodes are connected");
        {
            AudioProcessorGraph graph;
            const auto nodeA = graph.addNode (BasicProcessor::make ({}, MidiIn::no, MidiOut::yes))->nodeID;
            const auto nodeB = graph.addNode (BasicProcessor::make ({}, MidiIn::yes, MidiOut::no))->nodeID;

            expect (graph.canConnect ({ { nodeA, midiChannel }, { nodeB, midiChannel } }));
            expect (! graph.canConnect ({ { nodeB, midiChannel }, { nodeA, midiChannel } }));
            expect (! graph.canConnect ({ { nodeA, midiChannel }, { nodeA, midiChannel } }));
            expect (! graph.canConnect ({ { nodeB, midiChannel }, { nodeB, midiChannel } }));

            expect (graph.getConnections().empty());
            expect (! graph.isConnected ({ { nodeA, midiChannel }, { nodeB, midiChannel } }));
            expect (! graph.isConnected (nodeA, nodeB));

            expect (graph.addConnection ({ { nodeA, midiChannel }, { nodeB, midiChannel } }));

            expect (graph.getConnections().size() == 1);
            expect (graph.isConnected ({ { nodeA, midiChannel }, { nodeB, midiChannel } }));
            expect (graph.isConnected (nodeA, nodeB));

            expect (graph.disconnectNode (nodeA));

            expect (graph.getConnections().empty());
            expect (! graph.isConnected ({ { nodeA, midiChannel }, { nodeB, midiChannel } }));
            expect (! graph.isConnected (nodeA, nodeB));
        }

        beginTest ("graph lookups work with a large number of connections");
        {
            AudioProcessorGraph graph;

            std::vector<AudioProcessorGraph::NodeID> nodeIDs;

            constexpr auto numNodes = 100;

            for (auto i = 0; i < numNodes; ++i)
            {
                nodeIDs.push_back (graph.addNode (BasicProcessor::make (BasicProcessor::getStereoProperties(),
                                                                        MidiIn::yes,
                                                                        MidiOut::yes))->nodeID);
            }

            for (auto it = nodeIDs.begin(); it != std::prev (nodeIDs.end()); ++it)
            {
                expect (graph.addConnection ({ { it[0], 0 }, { it[1], 0 } }));
                expect (graph.addConnection ({ { it[0], 1 }, { it[1], 1 } }));
            }

            // Check whether isConnected reports correct results when called
            // with both connections and nodes
            for (auto it = nodeIDs.begin(); it != std::prev (nodeIDs.end()); ++it)
            {
                expect (graph.isConnected ({ { it[0], 0 }, { it[1], 0 } }));
                expect (graph.isConnected ({ { it[0], 1 }, { it[1], 1 } }));
                expect (graph.isConnected (it[0], it[1]));
            }

            const auto& nodes = graph.getNodes();

            expect (! graph.isAnInputTo (*nodes[0], *nodes[0]));

            // Check whether isAnInputTo behaves correctly for a non-cyclic graph
            for (auto it = std::next (nodes.begin()); it != std::prev (nodes.end()); ++it)
            {
                expect (! graph.isAnInputTo (**it, **it));

                expect (graph.isAnInputTo (*nodes[0], **it));
                expect (! graph.isAnInputTo (**it, *nodes[0]));

                expect (graph.isAnInputTo (**it, *nodes[nodes.size() - 1]));
                expect (! graph.isAnInputTo (*nodes[nodes.size() - 1], **it));
            }

            // Make the graph cyclic
            graph.addConnection ({ { nodeIDs.back(), 0 }, { nodeIDs.front(), 0 } });
            graph.addConnection ({ { nodeIDs.back(), 1 }, { nodeIDs.front(), 1 } });

            // Check whether isAnInputTo behaves correctly for a cyclic graph
            for (const auto* node : graph.getNodes())
            {
                expect (graph.isAnInputTo (*node, *node));

                expect (graph.isAnInputTo (*nodes[0], *node));
                expect (graph.isAnInputTo (*node, *nodes[0]));

                expect (graph.isAnInputTo (*node, *nodes[nodes.size() - 1]));
                expect (graph.isAnInputTo (*nodes[nodes.size() - 1], *node));
            }
        }

        beginTest ("rebuilding the graph recalculates overall latency");
        {
            AudioProcessorGraph graph;

            const auto nodeA = graph.addNode (BasicProcessor::make (BasicProcessor::getStereoProperties(), MidiIn::no, MidiOut::no))->nodeID;
            const auto nodeB = graph.addNode (BasicProcessor::make (BasicProcessor::getStereoProperties(), MidiIn::no, MidiOut::no))->nodeID;
            const auto final = graph.addNode (BasicProcessor::make (BasicProcessor::getInputOnlyProperties(), MidiIn::no, MidiOut::no))->nodeID;

            expect (graph.addConnection ({ { nodeA, 0 }, { nodeB, 0 } }));
            expect (graph.addConnection ({ { nodeA, 1 }, { nodeB, 1 } }));
            expect (graph.addConnection ({ { nodeB, 0 }, { final, 0 } }));
            expect (graph.addConnection ({ { nodeB, 1 }, { final, 1 } }));

            expect (graph.getLatencySamples() == 0);

            // Graph isn't built, latency is 0 if prepareToPlay hasn't been called yet
            const auto nodeALatency = 100;
            graph.getNodeForId (nodeA)->getProcessor()->setLatencySamples (nodeALatency);
            graph.rebuild();
            expect (graph.getLatencySamples() == 0);

            graph.prepareToPlay (44100, 512);

            expect (graph.getLatencySamples() == nodeALatency);

            const auto nodeBLatency = 200;
            graph.getNodeForId (nodeB)->getProcessor()->setLatencySamples (nodeBLatency);
            graph.rebuild();
            expect (graph.getLatencySamples() == nodeALatency + nodeBLatency);

            const auto finalLatency = 300;
            graph.getNodeForId (final)->getProcessor()->setLatencySamples (finalLatency);
            graph.rebuild();
            expect (graph.getLatencySamples() == nodeALatency + nodeBLatency + finalLatency);
        }

        beginTest ("nodes use double precision if supported");
        {
            AudioProcessorGraph graph;
            constexpr auto blockSize = 512;
            AudioBuffer<float>  bufferFloat  (2, blockSize);
            AudioBuffer<double> bufferDouble (2, blockSize);
            MidiBuffer midi;

            auto processorOwner = BasicProcessor::make (BasicProcessor::getStereoProperties(), MidiIn::no, MidiOut::no);
            auto* processor = processorOwner.get();
            graph.addNode (std::move (processorOwner));

            // Process in single-precision
            {
                graph.setProcessingPrecision (AudioProcessor::singlePrecision);
                graph.prepareToPlay (44100.0, blockSize);

                graph.processBlock (bufferFloat, midi);
                expect (processor->getProcessingPrecision() == AudioProcessor::singlePrecision);
                expect (processor->getLastBlockPrecision() == AudioProcessor::singlePrecision);

                graph.releaseResources();
            }

            // Process in double-precision
            {
                graph.setProcessingPrecision (AudioProcessor::doublePrecision);
                graph.prepareToPlay (44100.0, blockSize);

                graph.processBlock (bufferDouble, midi);
                expect (processor->getProcessingPrecision() == AudioProcessor::doublePrecision);
                expect (processor->getLastBlockPrecision() == AudioProcessor::doublePrecision);

                graph.releaseResources();
            }

            // Process in double-precision when node only supports single-precision
            {
                processor->setSupportsDoublePrecisionProcessing (false);

                graph.setProcessingPrecision (AudioProcessor::doublePrecision);
                graph.prepareToPlay (44100.0, blockSize);

                graph.processBlock (bufferDouble, midi);
                expect (processor->getProcessingPrecision() == AudioProcessor::singlePrecision);
                expect (processor->getLastBlockPrecision() == AudioProcessor::singlePrecision);

                graph.releaseResources();
            }

            // It's not possible for the node to *only* support double-precision.
            // It's also not possible to prepare the graph in single-precision mode, and then
            // to set an individual node into double-precision mode. This would require calling
            // prepareToPlay() on an individual node after preparing the graph as a whole, which is
            // not a supported usage pattern.
        }

        beginTest ("When a delayed channel is used as an input to multiple nodes, the delay is applied appropriately for each node");
        {
            AudioProcessorGraph graph;
            graph.setBusesLayout ({ { AudioChannelSet::stereo() }, { AudioChannelSet::mono() } });

            const auto nodeA = graph.addNode (BasicProcessor::make (BasicProcessor::getStereoInMonoOut(), MidiIn::no, MidiOut::no));
            const auto nodeB = graph.addNode (BasicProcessor::make (BasicProcessor::getStereoInMonoOut(), MidiIn::no, MidiOut::no));
            const auto nodeC = graph.addNode (BasicProcessor::make (BasicProcessor::getStereoInMonoOut(), MidiIn::no, MidiOut::no));
            const auto input = graph.addNode (std::make_unique<AudioProcessorGraph::AudioGraphIOProcessor> (AudioProcessorGraph::AudioGraphIOProcessor::IODeviceType::audioInputNode));
            const auto output = graph.addNode (std::make_unique<AudioProcessorGraph::AudioGraphIOProcessor> (AudioProcessorGraph::AudioGraphIOProcessor::IODeviceType::audioOutputNode));

            constexpr auto latencySamples = 2;
            nodeA->getProcessor()->setLatencySamples (latencySamples);

            // [input 0    1]   0 and 1 denote input/output channels
            //        |    |
            //        |    |
            // [nodeA 0 1] |    nodeA has latency applied
            //        |   /|
            //        |  / |
            // [nodeB 0 1] |    each node sums all input channels onto the first output channel
            //        |   /
            //        |  /
            // [nodeC 0 1]
            //        |
            //        |
            //   [out 0]

            expect (graph.addConnection ({ { input->nodeID, 0}, { nodeA->nodeID, 0} }));
            expect (graph.addConnection ({ { input->nodeID, 1}, { nodeB->nodeID, 1} }));
            expect (graph.addConnection ({ { input->nodeID, 1}, { nodeC->nodeID, 1} }));

            expect (graph.addConnection ({ { nodeA->nodeID, 0}, { nodeB->nodeID, 0} }));
            expect (graph.addConnection ({ { nodeB->nodeID, 0}, { nodeC->nodeID, 0} }));

            expect (graph.addConnection ({ { nodeC->nodeID, 0}, { output->nodeID, 0} }));

            graph.rebuild();

            constexpr auto blockSize = 128;
            graph.prepareToPlay (44100.0, blockSize);
            expect (graph.getLatencySamples() == latencySamples);

            AudioBuffer<float> audio (2, blockSize);
            audio.clear();
            audio.setSample (1, 0, 1.0f);

            MidiBuffer midi;
            graph.processBlock (audio, midi);

            // The impulse should arrive at nodes B and C simultaneously, so the end result should
            // be a double-amplitude impulse with the latency of node A applied

            for (auto i = 0; i < blockSize; ++i)
            {
                const auto expected = i == latencySamples ? 2.0f : 0.0f;
                expect (exactlyEqual (audio.getSample (0, i), expected));
            }
        }

        beginTest ("bypassing a node without a bypass parameter crossfades rather than stepping");
        {
            AudioProcessorGraph graph;
            graph.setBusesLayout ({ { AudioChannelSet::stereo() }, { AudioChannelSet::stereo() } });

            // Sums its inputs onto its first output: with 1 on both inputs, 2 processed and 1 bypassed
            const auto node = graph.addNode (BasicProcessor::make (BasicProcessor::getStereoProperties(), MidiIn::no, MidiOut::no));
            const auto input = graph.addNode (std::make_unique<AudioProcessorGraph::AudioGraphIOProcessor> (AudioProcessorGraph::AudioGraphIOProcessor::IODeviceType::audioInputNode));
            const auto output = graph.addNode (std::make_unique<AudioProcessorGraph::AudioGraphIOProcessor> (AudioProcessorGraph::AudioGraphIOProcessor::IODeviceType::audioOutputNode));

            for (int ch = 0; ch < 2; ++ch)
            {
                expect (graph.addConnection ({ { input->nodeID, ch }, { node->nodeID, ch } }));
                expect (graph.addConnection ({ { node->nodeID, ch }, { output->nodeID, ch } }));
            }

            constexpr auto sampleRate = 44100.0;
            constexpr auto blockSize = 128;
            graph.prepareToPlay (sampleRate, blockSize);

            AudioBuffer<float> audio (2, blockSize);
            MidiBuffer midi;

            // The first output over the given number of blocks
            const auto render = [&] (int numBlocks)
            {
                std::vector<float> out;

                for (int b = 0; b < numBlocks; ++b)
                {
                    for (int ch = 0; ch < 2; ++ch)
                        FloatVectorOperations::fill (audio.getWritePointer (ch), 1.0f, blockSize);

                    graph.processBlock (audio, midi);
                    out.insert (out.end(), audio.getReadPointer (0), audio.getReadPointer (0) + blockSize);
                }

                return out;
            };

            const auto fadeSamples = (int) (sampleRate * 0.015);
            const auto maxStep = 1.0f / (float) fadeSamples + 1.0e-5f;

            const auto expectFade = [&] (const std::vector<float>& out, float from, float to)
            {
                auto previous = from;

                for (auto sample : out)
                {
                    expect (std::abs (sample - previous) <= maxStep);
                    previous = sample;
                }

                expectWithinAbsoluteError (out.back(), to, 1.0e-5f);
            };

            expect (exactlyEqual (render (1).back(), 2.0f));

            node->setBypassed (true);
            expectFade (render (fadeSamples / blockSize + 2), 2.0f, 1.0f);

            node->setBypassed (false);
            expectFade (render (fadeSamples / blockSize + 2), 1.0f, 2.0f);

            // Switched back partway through, it fades back from where it had got to
            node->setBypassed (true);
            const auto partway = render (1);
            node->setBypassed (false);
            const auto back = render (fadeSamples / blockSize + 2);
            expect (std::abs (back.front() - partway.back()) <= maxStep);
            expectFade (back, partway.back(), 2.0f);
        }

        beginTest ("graph can be prepared and unprepared from a background thread");
        {
            using UK = AudioProcessorGraph::UpdateKind;
            AudioProcessorGraph graph;
            auto nodeA = BasicProcessor::make ({}, MidiIn::no, MidiOut::yes);
            auto nodeB = BasicProcessor::make ({}, MidiIn::yes, MidiOut::no);

            auto* ptrA = nodeA.get();
            auto* ptrB = nodeB.get();

            const auto idA = graph.addNode (std::move (nodeA), {}, UK::none)->nodeID;
            const auto idB = graph.addNode (std::move (nodeB), {}, UK::none)->nodeID;
            expect (graph.addConnection ({ { idA, midiChannel }, { idB, midiChannel } }, UK::none));

            expect (! ptrA->isPrepared());
            expect (! ptrB->isPrepared());

            std::ignore = std::async (std::launch::async, [&]
            {
                expect (! ptrA->isPrepared());
                expect (! ptrB->isPrepared());

                graph.prepareToPlay (44100, 512);

                expect (ptrA->isPrepared());
                expect (ptrB->isPrepared());

                graph.releaseResources();

                expect (! ptrA->isPrepared());
                expect (! ptrB->isPrepared());
            });
        }

        beginTest ("large render sequence can be built");
        {
            AudioProcessorGraph graph;

            std::vector<AudioProcessorGraph::NodeID> nodeIDs;

            constexpr auto numNodes = 1000;
            constexpr auto numChannels = 100;

            for (auto i = 0; i < numNodes; ++i)
            {
                nodeIDs.push_back (graph.addNode (BasicProcessor::make (BasicProcessor::getMultichannelProperties (numChannels),
                                                                        MidiIn::yes,
                                                                        MidiOut::yes))->nodeID);
            }

            for (auto it = nodeIDs.begin(); it != std::prev (nodeIDs.end()); ++it)
                for (auto channel = 0; channel < numChannels; ++channel)
                    expect (graph.addConnection ({ { it[0], channel }, { it[1], channel } }));

            const auto b = std::chrono::steady_clock::now();
            graph.prepareToPlay (44100.0, 512);
            const auto e = std::chrono::steady_clock::now();
            const auto duration = std::chrono::duration_cast<std::chrono::milliseconds> (e - b).count();

            // No test here, but older versions of the graph would take forever to complete building
            // this graph, so we just want to make sure that we finish the test without timing out.
            logMessage ("render sequence built in " + String (duration) + " ms");
        }
    }

private:
    enum class MidiIn  { no, yes };
    enum class MidiOut { no, yes };

    class BasicProcessor final : public AudioProcessor
    {
    public:
        explicit BasicProcessor (const BusesProperties& layout, MidiIn mIn, MidiOut mOut)
            : AudioProcessor (layout), midiIn (mIn), midiOut (mOut) {}

        const String getName() const override                         { return "Basic Processor"; }
        double getTailLengthSeconds() const override                  { return {}; }
        bool acceptsMidi() const override                             { return midiIn  == MidiIn ::yes; }
        bool producesMidi() const override                            { return midiOut == MidiOut::yes; }
        AudioProcessorEditor* createEditor() override                 { return {}; }
        bool hasEditor() const override                               { return {}; }
        int getNumPrograms() override                                 { return 1; }
        int getCurrentProgram() override                              { return {}; }
        void setCurrentProgram (int) override                         {}
        const String getProgramName (int) override                    { return {}; }
        void changeProgramName (int, const String&) override          {}
        void getStateInformation (MemoryBlock&) override              {}
        void setStateInformation (const void*, int) override          {}
        void prepareToPlay (double, int) override                     { prepared = true; }
        void releaseResources() override                              { prepared = false; }
        bool supportsDoublePrecisionProcessing() const override       { return doublePrecisionSupported; }
        bool isMidiEffect() const override                            { return {}; }
        void reset() override                                         {}
        void setNonRealtime (bool) noexcept override                  {}

        void processBlock (AudioBuffer<float>& audio, MidiBuffer&) override
        {
            blockPrecision = singlePrecision;

            for (auto i = 1; i < audio.getNumChannels(); ++i)
                audio.addFrom (0, 0, audio.getReadPointer (i), audio.getNumSamples());
        }

        void processBlock (AudioBuffer<double>& audio, MidiBuffer&) override
        {
            blockPrecision = doublePrecision;

            for (auto i = 1; i < audio.getNumChannels(); ++i)
                audio.addFrom (0, 0, audio.getReadPointer (i), audio.getNumSamples());
        }

        static std::unique_ptr<BasicProcessor> make (const BusesProperties& layout,
                                                     MidiIn midiIn,
                                                     MidiOut midiOut)
        {
            return std::make_unique<BasicProcessor> (layout, midiIn, midiOut);
        }

        static BusesProperties getInputOnlyProperties()
        {
            return BusesProperties().withInput  ("in", AudioChannelSet::stereo());
        }

        static BusesProperties getStereoProperties()
        {
            return BusesProperties().withInput  ("in",  AudioChannelSet::stereo())
                                    .withOutput ("out", AudioChannelSet::stereo());
        }

        static BusesProperties getStereoInMonoOut()
        {
            return BusesProperties().withInput  ("in",  AudioChannelSet::stereo())
                                    .withOutput ("out", AudioChannelSet::mono());
        }

        static BusesProperties getMultichannelProperties (int numChannels)
        {
            return BusesProperties().withInput  ("in",  AudioChannelSet::discreteChannels (numChannels))
                                    .withOutput ("out", AudioChannelSet::discreteChannels (numChannels));
        }

        void setSupportsDoublePrecisionProcessing (bool x) { doublePrecisionSupported = x; }

        ProcessingPrecision getLastBlockPrecision() const { return blockPrecision; }

        bool isPrepared() const { return prepared; }

    private:
        MidiIn midiIn;
        MidiOut midiOut;
        ProcessingPrecision blockPrecision = ProcessingPrecision (-1); // initially invalid
        bool doublePrecisionSupported = true;
        bool prepared = false;
    };
};

static AudioProcessorGraphTests audioProcessorGraphTests;

#endif

} // namespace juce
