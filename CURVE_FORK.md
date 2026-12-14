# JUCE for Curve (unofficial fork)

This is an **unofficial fork** of [JUCE](https://github.com/juce-framework/JUCE), maintained for [Curve](https://github.com/tomderham/curve). It is not affiliated with or endorsed by Raw Material Software Limited (JUCE).

## Branch `curve/8.0.16`
Upstream tag [`8.0.18-security`](https://github.com/juce-framework/JUCE/tree/8.0.18-security), plus fixes cherry-picked from JUCE 9.0.4 and later upstream `develop` commits that are relevant to Curve on macOS: an audio plug-in host using VST3 and AU, CoreMIDI, network downloads and modal dialogs. Fixes for other platforms and new features are not included, and neither is JUCE 9's CoreAudio rewrite. The branch began on `8.0.16-security` and was rebased onto `8.0.18-security` on 2026-12-12; its name is unchanged so that existing checkouts keep following it.

Each commit is a cherry-pick of the upstream commit listed below, which its commit message records as `(cherry picked from commit …)`, apart from the Curve-specific commits listed under [Curve-specific fixes](#curve-specific-fixes).

| Upstream commit | Change |
|---|---|
| `79c98faddd` | CoreMIDI: Create a single client per application |
| `3fa28d0a14` | VST3 Host: Set host context on the factory before matching class indices |
| `a18ae60e46` | VST3 Host: Avoid updating client with single-precision param values after receiving a double-precision performEdit call |
| `08c66825ff` | XmlDocument: Avoid inifinite loop when parsing document with a malformed header |
| `1c66556aed` | Network (macOS): Fix bug where cancel() wouldn't interrupt a connection that was still starting |
| `08ae49ec10` | Network (macOS): Fix bug where cancel() wouldn't interrupt a blocking read |
| `5fc8d3485d` | ModalComponentManager (macOS): Raise modal windows to the modal window level |
| `44632f19ec` | ModalComponentManager (macOS): Avoid sending mouse clicks to child views blocked by modal components |
| `3ac433b3fd` | ObjCClass: Stop disposing of the allocated class pairs |
| `8be8d27de5` | Timer: Don't post a message if the thread should be exiting |
| `23d329bb02` | Timer: Synchronously stop the TimerThread when shutting down |
| `f5b3b01f41` | Timer: Prevent data race |
| `c59fd49324` | MessageManager (macOS): Avoid posting to the system queue during shutdown |
| `5912be57d4` | TableListBox: Fix potential crash in destructor |
| `1ffaca0c60` | Thread (macOS): Fix a failed realtime start leaving the thread running |
| `3d9fde8db0` | MemoryBlock: Prevent calling memcmp with a nullptr |
| `3ac805ae41` | OutputStream: Prevent calling strlen with a nullptr |
| `1c4d38c48d` | MemoryBlock: Prevent leaving a MemoryBlock in an inconsistent state |
| `90db407245` | VST3 Host: Avoid calling checkSizeConstraint on non-resizable views (upstream `develop`, after 9.0.4) |
| `4d458dbb9a` | MIDI (Apple): Avoid constructing synthetic endpoints for devices already discovered through the system UMP endpoint manager |
| `27f89b5dd3` | macOS: Fix a bug dismissing modal alerts |
| `6975e67eac` | String: Fix a bug when comparing multi-byte characters |
| `94410931f4` | XmlDocument: Fix double expansion of escaped references inside entity markup |
| `bf695ff985` | RectangleList: Avoid infinite loops when consolidating floating-point lists |
| `28432d8ed3` | Component: Retarget mouse events to the nearest surviving ancestor when the original target is deleted before delivery |
| `c530fa62ab` | AudioDeviceManager: Fix a hang when a device reports a zero buffer size |
| `e77f6a4128` | AudioDeviceSelectorComponent: Fix a bug where refreshing the sample-rate or buffer-size menu reapplied those settings |
| `2408280967` | LV2 Host: Fix some issues with worker callbacks and plugin lifetimes |
| `bb0495d368` | LV2 Host: Tidy up destructors and ensure that scale points are freed |
| `ef3dd872d7` | AiffAudioFormat: Fix reading invalid files with no valid sample data |
| `18ed0eb3f0` | MessageManagerLock: Mark nodiscard |
| `f5dd604b58` | LV2: Hold MessageManagerLock during destruction of LV2 processor |
| `1664bf9970` | VST3 Host: Avoid trimming plugin class names |
| `44bbf2a7d1` | CoreAudioFormat: Avoid quadratic time when reading a file's channel layout |
| `fc9b43794c` | String: Fix construction from more than INT_MAX characters |
| `fdef433f85` | XmlDocument: Fix out-of-bounds read after a truncated character reference |
| `ca1ca3931c` | FLAC: Fix reads returning silence when a frame ends before the requested position |

### Changes to the upstream code
- **Timer: Synchronously stop the TimerThread when shutting down:** JUCE 9's `stopThread()`, which waits indefinitely, became `stopThread (-1)`, its JUCE 8 equivalent. (2026-10-15)
- **String: Fix a bug when comparing multi-byte characters:** the jassert it brings into `CharacterFunctions::compareUpTo()` was resolved as upstream has it. (2026-11-22)
- **LV2 Host: Tidy up destructors and ensure that scale points are freed:** it includes `FunctionPointerDestructor` from `juce_core/detail`, where JUCE 9 moved it from `juce_graphics/fonts` in `712399e13e` (Add OpusAudioFormat, not backported). A Curve commit before it makes the same move. (2026-12-12)
- **FLAC: Fix reads returning silence when a frame ends before the requested position:** JUCE 8 qualifies the libFLAC types with `FlacNamespace::`, which the seek call keeps. (2026-12-12)

Apart from that, the cherry-picked commits are unchanged.

### Curve-specific fixes
These commits are not from upstream.

- **ModalComponentManager (macOS): Don't lower popup menus when raising modal windows:** `5fc8d3485d` moves the frontmost modal window to the modal panel level. Popup menus are modal and sit above that level, so each open submenu dropped behind its parent menu, which is visible when the two overlap. A window now keeps its level if that level is already higher. As of 2026-10-30, upstream `develop` still has the original behaviour; drop this commit if upstream fixes it.
- **VST3 Host: Only send setContentScaleFactor when the scale changes:** the host window sends the scale before and after attaching the view, and some plug-ins mishandle the repeat. As of 2026-10-30, upstream `develop` still sends the repeat; drop this commit if upstream fixes it.
- **AU Host: Allow auxiliary output buses to be disabled:** `isBusesLayoutSupported` rejected every disabled bus, so the Enabled toggle in a host's I/O configuration could never switch off the extra outputs of a multi-output instrument. A disabled output bus other than the main one now keeps the AU's stream format and is not rendered. As of 2026-10-30, upstream `develop` still rejects disabled buses; drop this change if upstream fixes it.
- **VST3 Host: Give inactive buses scratch buffers instead of nullptrs:** `HostBufferMapper` reported an inactive bus's full channel count but passed a nullptr for each channel, so a plug-in that writes to every bus without checking whether it is active crashed in its process call, e.g. an instrument with its main output disabled. Inactive buses now get scratch channels, sized in `prepare()` and cleared every block, and are still flagged as silent. Upstream's `HostBufferMapper` test expected the nullptrs and now expects silent scratch channels. As of 2026-11-05, upstream `develop` still passes nullptrs; drop this change if upstream fixes it.

- **AudioProcessorGraph: Don't pass MIDI through a suspended node:** a suspended node's audio was cleared but its MIDI buffer, which holds the events routed to it, passed on unprocessed. A host that suspends a node to mute it, as Curve does, couldn't stop MIDI going through it. Only note releases pass now, including those from the MIDI inputs when the MIDI Input node is suspended, so the nodes after it aren't left holding notes, and a node that takes MIDI and resumes first gets sustain off, all notes off and all sound off on every channel. Nodes without MIDI are left alone. It also adds `Node::setOutputMuted()`, which keeps a node processing, on silence and with only note releases for MIDI, releases the notes it's holding as it starts, and passes on nothing but note releases, so a host can let a muted node's tails ring out to nothing before suspending it, as Curve does. As of 2026-11-22, upstream `develop` still passes the MIDI through; drop this change if upstream fixes it.
- **AU Host: Implement reset():** `AudioProcessor::reset()` did nothing for an AU, so a host could only clear its tails and voices with `releaseResources()` and `prepareToPlay()`, which uninitialise and initialise it. It now resets the AU's buses and global scope, as `releaseResources()` does, under the callback lock as VST3's `reset()` is. As of 2026-11-22, upstream `develop` still has no `reset()` for AUs; drop this change if upstream adds one.
- **AU Host: Don't hold the instance lock while waiting for the message thread to dispose of an AU:** deleting an AU instance off the message thread took its lock, posted the dispose to the message thread and waited. If the message thread was already handling an event for that AU that needs the lock, such as a preset change that a plug-in posts as it loads, the two threads deadlocked. A plug-in scanner worker deletes each instance on its IPC thread, so the scan hung until it was killed and the plug-in was blacklisted. The lock is now taken on the message thread, around the dispose. As of 2026-11-22, upstream `develop` still holds the lock while waiting; drop this change if upstream fixes it.
- **AU Host: Free an AU's Cocoa view before the AU can be disposed:** deleting an AU's editor detached its NSView, which autoreleases it, so the view was only freed when the caller's autorelease pool drained. A host that deletes the editor and then the AU in the same message, as on a preset change or when deleting a node with its window open, disposed of the AU while its view was still alive. Some plug-ins' views then crashed or were over-released as they were freed. The editor's destructor now drains a pool of its own. As of 2026-11-27, upstream `develop` still has no pool there; drop this change if upstream adds one.
- **AudioProcessorGraph: Clear only a suspended or muted node's own outputs:** a suspended node's whole buffer was cleared, and Curve's muted nodes were cleared before and after processing. Channels beyond a node's outputs, which it only reads, are its sources' buffers, which other nodes read too, so a node with no outputs, such as a meter, connected beside others from the same source, silenced what those after it got. Only the node's outputs are cleared now, and a muted node is processed with its input-only channels in a silent buffer of its own. Upstream clears the whole buffer of a suspended node; as of 2026-11-27, `develop` still does; drop the suspended part of this change if upstream fixes it.
- **AudioProcessorGraph: Let a node be bypassed by the graph even if its processor has a bypass parameter:** a node whose processor reports a bypass parameter was only ever bypassed through it, and some processors report one but don't act on it, so bypassing them did nothing. `Node::setUsesHostBypass()` makes the graph bypass the node itself, as it does one without a bypass parameter, crossfaded as above, and leaves the parameter alone. It passes the input through with `AudioProcessor`'s own `processBlockBypassed()`, not the processor's: a hosted AU's sets the AU's bypass property and renders it, which a plug-in that ignores that property goes on processing. Off by default, so nothing changes unless a host asks for it. Upstream has no such option; this is a Curve feature rather than a fix, so keep it when updating.
- **AudioProcessorGraph: Give a node a cleared buffer for an input whose source has gone:** an input connected to a source channel that no longer exists, e.g. the audio input node's once the device has fewer inputs, was given the shared read-only empty buffer. A node processing in place wrote its output into it, and it, and every other node given that buffer, read that back as its input the next block, so the node fed back on itself. The node now gets a cleared buffer of its own, as an unconnected input does, unless it won't write to it. The MIDI buffer given for a MIDI source that has gone is now cleared too. As of 2026-11-27, upstream `develop` still uses the read-only empty buffer; drop this change if upstream fixes it.
- **BufferingAudioSource: Don't hold the callback lock while reading from the source:** the background thread read each chunk, from disk and decoding it, while holding the lock that the audio thread takes in `getNextAudioBlock()`, so a slow read or decode held up the audio callback, and could make it drop out. Each chunk is now read into a buffer of its own, without the lock, and only copied into the shared buffer under it. As of 2026-11-27, upstream `develop` still reads under the lock; drop this change if upstream fixes it.
- **AudioTransportSource: Don't wait for a block that won't come when stopping:** `stop()` waited up to a second for the audio thread to render the faded-out last block, even when no blocks were being rendered, e.g. with the audio device stopped or the source's processor not being run, so the message thread froze for that long. It now stops waiting at once when the source isn't prepared, and after 250 ms without a block, marking it stopped under the callback lock so a later block is silent. As of 2026-11-28, upstream `develop` still waits; drop this change if upstream fixes it.
- **AudioProcessorGraph: Crossfade bypass for nodes without a bypass parameter:** bypassing such a node switched in one block from its processed output to its input passed through, which clicks whenever the two differ, e.g. an EQ with a bass boost. Over 15 ms it now fades between them, on the node's output channels only, processing the node meanwhile, and fades back from wherever it had got to if switched back during the fade. A block larger than the node was prepared for still switches straight away. Nodes with a bypass parameter are left to the plug-in, as before. Upstream has no crossfade; this is a Curve feature rather than a fix, so keep it when updating.
- **FlacAudioFormat: Leave the stream with the caller when the writer can't start:** `createWriterFor()` takes the stream by reference and should leave it with the caller when it returns nullptr, but a FLAC writer whose encoder couldn't start deleted it, so the caller's stream was gone. The writer now hands the stream back. Upstream fixed the same bug for Ogg Vorbis in `eedfa2e26e`; as of 2026-12-12, `develop` still deletes the stream for FLAC; drop this change if upstream fixes it.
- **AudioProcessor: Make the suspended flag atomic:** `suspendProcessing()` sets it on the message thread, under the callback lock, but `isSuspended()` is read without the lock where the processor renders, e.g. by `AudioProcessorGraph` as it renders each node, which is a data race. It's now a `std::atomic<bool>`, so it can also be read from several rendering threads (see parallel rendering below). As of 2026-12-13, upstream `develop` still has a plain `bool`; drop this change if upstream fixes it.
- **AudioProcessorGraph: Copy back only a single-precision node's outputs in a double-precision graph:** such a node is processed in a single-precision copy of its buffer, and every channel was copied back afterwards, including channels beyond its outputs, which it only reads. Those are its sources' buffers, which other nodes read too, so they were rounded to single precision, and what the nodes after it got depended on the order the graph rendered them in. Only the node's outputs are copied back now. As of 2026-12-13, upstream `develop` still copies back every channel; drop this change if upstream fixes it.

## Updating
When JUCE publishes a new 8.x tag, rebase this branch onto it, and drop any commit that the tag already contains.

## Licence
Unchanged from JUCE: dual-licensed under the AGPLv3 or the JUCE commercial licence (see [LICENSE.md](LICENSE.md)). Copyright notices in the source files are unchanged.
