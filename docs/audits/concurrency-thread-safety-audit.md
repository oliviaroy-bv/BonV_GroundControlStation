# BonV GroundStation concurrency, thread-safety and responsiveness audit

**Audited revision** — `main` at `48d4a8e`, including the pre-existing working-tree edits. Static review performed on 2026-11-30. Line references describe that working tree.

## Executive summary

The active application has a mostly single-owner Qt design. The GUI event loop also receives MAVLink, runs connection and freshness deadlines, handles commands and mission/parameter state, and polls the joystick. That ownership simplifies synchronization, and the parameter and mission implementations use meaningful generation, source and timeout checks. It also makes event-loop latency a flight-operations concern. Moving a decoder, file writer or raster tool off-thread does little for responsiveness if the GUI waits for it synchronously.

The audit identifies **3 critical, 6 high, 7 medium and 1 low findings**. The critical issues are a real cross-thread recording state and lifetime race, command admission based on a connection flag whose expiry depends on the GUI event loop, and TCP shutdown that can drain queued traffic after logical disconnection. The code establishes those mechanisms. A resulting crash, delayed actuator command at a particular receiver, or flight incident was outside this audit's evidence.

Address the critical items and the high-priority receive and shutdown paths before further live testing that depends on responsive GCS commands or link supervision. Use loopback and simulator fault injection first. This report makes no determination of the aircraft's independent fail-safe behavior.

## Architecture and thread map

| Execution context | Ownership and communication |
| --- | --- |
| Qt application / GUI thread | `main` constructs the QML engine, backend, tile cache, and vehicle manager here. The vehicle manager creates one active `Vehicle`, which owns its MAVLink, parameter manager and Video. QML invokables and timer callbacks enter these objects on their owning thread. [Startup](../../app/main.cpp#L212), [VehicleManager](../../core/vehicle/VehicleManager.cpp#L4), [vehicle wiring](../../core/vehicle/Vehicle.cpp#L25). |
| Active MAVLink link and protocol processing | The active Serial, TCP or UDP link is a child of MAVLink, with its port/socket and timers owned in the same context. `readyRead` enters `readData` inline through same-thread connections. Parsing, selected heartbeat, vehicle signals, inspection, forwarding, link metrics, parameter and mission processing, and active VPS tunnel handling share the GUI loop. Qt DNS/network internals can run asynchronously. [Link wiring](../../comms/mavlink/Mavlink.cpp#L3551), [receive chain](../../comms/mavlink/Mavlink.cpp#L1947), [VPS handling](../../comms/mavlink/Mavlink.cpp#L756). |
| MAVLink log workers | Two `BufferedLogWriter` instances per MAVLink object each start a dedicated `QThread`. A moved context consumes a shared byte buffer. Appends are coalesced behind a mutex. Open, stop and final join synchronously involve the owner. [Writer implementation](../../comms/mavlink/Mavlink.cpp#L166). |
| QtConcurrent pool | Serial enumeration and parameter file import, export and comparison use value captures and `QFutureWatcher` to deliver results back to the owner. The parameter controller revalidates revision and source. No dedicated pool was found on these paths. [Serial refresh](../../comms/mavlink/Mavlink.cpp#L637), [controller completion](../../core/parameters/ParameterConfigurationController.cpp#L182), [jobs](../../core/parameters/ParameterConfigurationController.cpp#L261). |
| GStreamer and Qt rendering | GStreamer schedules pipeline streaming callbacks. The appsink receives and copies an image, feeds the recording pipeline when enabled and queues a GUI notification. Qt reads a mutex-protected image for painting. Pipeline control, bus polling, GUI notification and screen capture start on the GUI thread. The two video views in FlyView share the active vehicle's Video object. [Video setup](../../core/video/Video.cpp#L265), [sample callback](../../core/video/Video.cpp#L825), [paint](../../core/video/VideoItem.cpp#L45), [screen recorder](../../app/ScreenRecorder.cpp#L79), [primary view](../../ui/qml/core/FlyView.qml#L1570), [popped view](../../ui/qml/core/FlyView.qml#L5203). |
| Qt WebEngine, maps and positioning | MapLibre runs in the WebEngine renderer. Qt-side position, readiness, dispatch and request completion use the GUI context. The dispatcher bounds commands and trail batches, tracks generations and limits in-flight JavaScript dispatch. App-owned tile caching, model construction and some file/terrain work execute outside the renderer, on the GUI thread. [QML bridge](../../ui/qml/map/FlyMap.qml#L93), [position source and view](../../ui/qml/map/FlyMap.qml#L696), [dispatch limits](../../ui/qml/map/MapDispatch.js#L12), [scheme handler](../../core/map/TileCacheSchemeHandler.cpp#L16). |
| Optional raster subprocess and separate integrations | The GDAL-enabled raster path intends to start a separate process, with the GUI waiting on it. The standalone payload client has a moved worker and blocking shutdown, but its source is outside the root application target. The active VPS path is the MAVLink tunnel handler, which uses the included parser. [Raster path](../../core/map/RasterOverlayManager.cpp#L73), [root integration sources](../../CMakeLists.txt#L136), [standalone payload client](../../integrations/payload_control/MavlinkStatusClient.cpp#L250). |

### Scope of the active topology

The checkout has one selected autopilot per MAVLink session and a link replacement path. Multiple configured endpoints in the UI do not create multiple live transport workers. No active `LinkRegistry` or concurrently managed vehicle list was found in this build. The active computational integration includes the SkyRouteX path planner and waypoint writer, SRTM sampling and 3D terrain imagery/geometry. Swarm coordination, trajectory prediction, Hungarian assignment and ORCA collision avoidance were not found in the root application path. “Air Orca” is an aircraft model label here. Standalone integration trees and plans are not evidence of operational swarm behavior. [Vehicle ownership](../../core/vehicle/VehicleManager.cpp#L4), [transport replacement](../../comms/mavlink/Mavlink.cpp#L3551), [compiled integrations](../../CMakeLists.txt#L136), [aircraft lookup](../../core/mission/MissionFileWriter.cpp#L22).

## Risk summary

| Severity | ID | Component | Operational risk |
| --- | --- | --- | --- |
| Critical | C01 | Video recording | Cross-thread recorder access can crash or stall the GCS during ordinary stop or teardown. |
| Critical | C02 | Command admission | Input or a scheduled write can be serviced before overdue heartbeat expiry and use stale connection state. |
| Critical | C03 | TCP shutdown and backpressure | Pending vehicle commands can drain after the GCS reports a logical disconnect. |
| High | H01 | MAVLink receive | Unbudgeted receive and inline observers can delay timers, command input and state presentation. |
| High | H02 | Telemetry and controller logs | Slow I/O can stall connect, disconnect and shutdown or exhaust memory. |
| High | H03 | RTSP stop/restart | Synchronous finalization can hold the GUI for seconds and stale frame callbacks can change stream state. |
| High | H04 | Command acknowledgements | Foreign or delayed ACKs can be consumed as the outcome of a different pending command. |
| High | H05 | 3D terrain | Nested event loops allow an older load to resume after cancellation or replacement. |
| High | H06 | GeoTIFF import | With the optional worker available, import can block flight-related GUI work for roughly two minutes. |
| Medium | M01 | Tile cache | Per-tile filesystem commits, full scans and eviction can induce latency under map load. |
| Medium | M02 | Map prefetch | Overlapping runs mutate shared counters, schedules and status from stale replies. |
| Medium | M03 | Mission planning | Synchronous planning, terrain sampling and file handling can delay command and telemetry work. |
| Medium | M04 | Screen recording | GUI capture and copies compete with joystick, telemetry and visual updates. |
| Medium | M05 | Diagnostic logging | A process-wide mutex covers synchronous writes and flushes, coupling media/network diagnostics to GUI latency. |
| Medium | M06 | UDP listener | A non-heartbeat sender can monopolize an attempt, and sender replacement can prevent recovery. |
| Medium | M07 | Parameter and diagnostics presentation | High-rate synchronous notification and model work amplifies GUI load. |
| Low | L01 | Future multi-link expansion | Shared MAVLink channel state would break independent parsing if additional instances were enabled. |

## Detailed findings

### C01 — Critical — Video recording state and lifetime cross threads

**Evidence, execution and trigger.** GStreamer invokes `handleNewSample` on a streaming thread. It reads `recordingState` and calls `pushRecordingFrame`, which reads `recordingAppSrc` and advances `recordingFrameIndex`. GUI start/stop replaces or unreferences the source and resets state/counter. The frame mutex only protects the image and notification flag, and its use around one read of `recordingState` provides no ordering with the GUI writer. `Video::stop` stops the recorder before it stops the producer pipeline. The callback can pass its pointer check while stop clears or unreferences the source, and recording uses `block=true`. [Callback and handoff](../../core/video/Video.cpp#L825), [state setter](../../core/video/Video.cpp#L470), [stop ordering](../../core/video/Video.cpp#L283), [recording pipeline and teardown](../../core/video/Video.cpp#L614), [recorder push](../../core/video/Video.cpp#L668).

**Assessment and impact.** Confirmed unsynchronized conflicting accesses. Invalid pointer use, blocked delivery and process failure are credible outcomes during recording, error recovery or exit. The exact interleaving and crash frequency need runtime confirmation. Losing the GCS here can remove monitoring and operator control. The video pipeline is not itself issuing flight commands.

**Direction and regression.** Give recording source, state and frame index one owner. Transfer frames via a bounded handoff and stop admission before EOS, join or release. Repeatedly start/stop, change stream and close during induced encoder or disk congestion. Run with supported memory/race instrumentation and verify loopback MAVLink deadlines concurrently.

### C02 — Critical — Command admission can use expired connection state

**Evidence, execution and trigger.** Heartbeat expiry advances in a GUI timer and on entry to `readData`. Common send paths, including manual control and command-long, check the stored connection state without evaluating heartbeat age at admission. Even `liveConnectionError` checks the flag and transport connectivity only. A GUI stall or long callback can delay expiry. At the return to the event loop a joystick tick, click or other due operation may execute before the overdue heartbeat timer. The joystick timer also sends RC override and shares this event loop. [Admission](../../comms/mavlink/Mavlink.cpp#L935), [manual control](../../comms/mavlink/Mavlink.cpp#L1349), [command-long](../../comms/mavlink/Mavlink.cpp#L2577), [deadline](../../comms/mavlink/Mavlink.cpp#L2041), [joystick send](../../app/JoystickController.cpp#L999).

**Assessment and impact.** Confirmed missing check on these send paths. Dispatch order and transport acceptance are conditional. A transport can remain open after loss of fresh heartbeat, so a command can reach the old session or be queued after supervision should have expired. A stalled GUI also delays any operator action that would normally release joystick control. Receiver-side failsafe and transport delivery require separate validation.

**Direction and regression.** Enforce freshness and connection generation at the final command admission point, with an explicit policy for operations intended to remain available under degraded telemetry. Use a fake clock, advance past the deadline without servicing the timer, invoke each command class and assert the wire result. Add simulated busy-GUI tests around joystick disable and reconnect.

### C03 — Critical — Logical disconnect does not cancel queued TCP output

**Evidence, execution and trigger.** `sendMavlinkMessage` treats a full `write()` as success. The TCP transport uses Qt's buffered socket without an application-level queued-byte limit or send deadline. `disconnectFromVehicle` ends the session, emits disconnected lifecycle notifications, then calls the link's `disconnectLink`, which uses `disconnectFromHost`. Qt drains pending outbound bytes on that path. Under a stalled or slow reader, the OS and Qt buffers can contain valid older commands. `sendManualControl` also returns true after calling the sender even if that sender reports failure. [Transport writes and close](../../comms/transport/tcp/TcpLink.cpp#L45), [session disconnect](../../comms/mavlink/Mavlink.cpp#L630), [write admission](../../comms/mavlink/Mavlink.cpp#L2642), [manual control](../../comms/mavlink/Mavlink.cpp#L1349), [Qt socket contract](https://doc.qt.io/qt-6/qabstractsocket.html#disconnectFromHost).

**Assessment and impact.** Confirmed mismatch between logical cancellation and TCP buffer behavior. Delivery of a specific command after disconnect is conditional on backlog, socket survival and the receiver. Bytes already accepted by the OS cannot generally be recalled, so even an immediate abort has a defined limit.

**Direction and regression.** Bound backlog and explicitly handle freshness and failure at the transport boundary. Separate normal drain from immediate discard where the operator expects invalidation. Report queued, sent and confirmed states accurately. On loopback, hold the receiver, build a write backlog, disconnect or replace the link, then release the receiver and measure which complete messages arrive and when.

### H01 — High — MAVLink receive has no per-turn work budget

**Evidence, execution and trigger.** Serial/TCP read available input in one call. UDP drains datagrams until its socket queue is empty. MAVLink parses the resulting byte array in one GUI turn and, on accepted frames, performs logging and immediate observer/handler work for vehicle, inspector, forwarding, quality, ping, parameters, RC, VPS, terrain and mission. The raw-frame window and recent packet list are bounded. They do not bound the time spent in a receive callback. Large bursts, a persistently busy producer, or combined traffic and diagnostic work expose the path. [Transport drain](../../comms/transport/udp/UdpLink.cpp#L75), [MAVLink processing](../../comms/mavlink/Mavlink.cpp#L1947), [vehicle receiver wiring](../../core/vehicle/Vehicle.cpp#L28), [inspector attachment](../../core/mavlink/MavlinkInspectorController.cpp#L522).

**Assessment and impact.** Confirmed unbudgeted work on the sensitive event loop. Starvation duration is unmeasured. Heartbeat deadlines, fresh-state transitions, UI input, joystick polling, parameter pacing and mission retry timers can all run late.

**Direction and regression.** Establish byte/time budgets, yield across turns, preserve frame ordering and document overload/drop policy. Coalesce presentation updates without starving protocol handling. Replay recorded and synthetic bursts while measuring event-loop delay, receive-to-display age and command scheduling latency with diagnostics enabled and disabled.

### H02 — High — Log buffering can stall session lifecycle or grow without bound

**Evidence, execution and trigger.** Two writers append into unbounded `QByteArray` buffers. Start and stop use `BlockingQueuedConnection` for open and drain/flush/close. A heartbeat can call start inline and disconnect calls stop before UI notification. Writer destruction performs `quit()` and unbounded `wait()`. Disk latency, a saturated writer or a hanging storage path can exceed the output rate or hold the worker. The swap lock does not cover worker disk I/O, which is a useful existing boundary. [Writer](../../comms/mavlink/Mavlink.cpp#L166), [heartbeat initialization](../../comms/mavlink/Mavlink.cpp#L2124), [disconnect ordering](../../comms/mavlink/Mavlink.cpp#L2137).

**Assessment and impact.** Confirmed blocking waits and uncapped buffering. The stall length, memory pressure and shutdown behavior require fault injection. No lock-cycle deadlock was established. Logging failures or slow storage can impair link supervision, reconnection and application exit.

**Direction and regression.** Bound pending bytes, expose drops/errors, publish lifecycle changes without awaiting the writer and give finalization a tested timeout. Keep file creation, use and destruction owned by the writer context. Inject a paused, slow and failing sink, then verify queue limits, disconnect latency and bounded application exit.

### H03 — High — RTSP finalization blocks the GUI and queued frames outlive a stream

**Evidence, execution and trigger.** Video calls `gst_bus_timed_pop_filtered` with a five-second budget in GUI-side recording teardown and uses synchronous pipeline state changes for stop/restart. A queued image callback clears the pending flag and sets `streaming` true without checking a stream generation. An old callback posted before stop or restart can run after that operation returns while the Video object is still alive. GStreamer NULL and QObject receiver destruction provide useful lifetime boundaries, but neither invalidates the callback for a live object representing a new stream. [Stop/restart](../../core/video/Video.cpp#L283), [pipeline shutdown](../../core/video/Video.cpp#L585), [EOS wait](../../core/video/Video.cpp#L628), [queued update](../../core/video/Video.cpp#L887).

**Assessment and impact.** Confirmed synchronous wait and missing callback invalidation. Exact hardware/plugin delays are unmeasured. GUI control and MAVLink work can stall. Camera status can incorrectly return to connected or briefly show an old frame.

**Direction and regression.** Use asynchronous EOS/bus completion and an explicit stopping state, with stream generation on frame notifications. Test rapid start/stop/restart, a blocked encoder, RTSP loss and queued frames while closing. Assert no old notification restores streaming and measure joystick/heartbeat jitter.

### H04 — High — ACK matching is weaker than mission and parameter source matching

**Evidence, execution and trigger.** `handleMissionMessage` applies `missionMessageMatchesTransfer` to mission protocol IDs, excluding `COMMAND_ACK`. Its ACK path matches pending motor entries by command ID and servo ACKs by FIFO position. Matching occurs before checking whether the result is in progress. Receive forwards parsed foreign frames to this path, and multiple components, duplicates or a delayed ACK after a new command can exercise it. [Receive routing](../../comms/mavlink/Mavlink.cpp#L1995), [mission source gate](../../comms/mavlink/Mavlink.cpp#L3190), [ACK handling](../../comms/mavlink/Mavlink.cpp#L3366), [servo registration](../../comms/mavlink/Mavlink.cpp#L1343).

**Assessment and impact.** Confirmed correlation gaps within the GUI thread. A foreign, interim or delayed ACK can consume an entry and misattribute a rejection or hide a later terminal reply. Stronger attribution cannot create a wire transaction ID where the protocol provides none. This is a command outcome finding, with no claim of new command transmission from the ACK.

**Direction and regression.** Match selected source, target where present, connection generation and outstanding request policy. Serialize ambiguous commands and retain pending entries for interim replies. Loopback tests should cover foreign component/system, interim-to-terminal, duplicate, reversed and late-across-reconnect ACK sequences.

### H05 — High — Offline terrain downloads reenter an unfinished region load

**Evidence, execution and trigger.** The QML 3D map calls `loadRegion` synchronously. With auto-download enabled it loops over missing DEM tiles, each entering a nested `QEventLoop` with a ten-second timeout. GUI events can run while the outer invocation remains on the stack. `cancel()` stops imagery work and changes presentation state, with no generation check in the synchronous DEM loop before it resumes and publishes its region. Cached file work, elevation sampling and model rebuild also run inline. [QML entry](../../ui/qml/map/OfflineTerrainMap.qml#L120), [default](../../integrations/Offline-3DMaps/src/terrainmanager.h#L131), [cancel and region load](../../integrations/Offline-3DMaps/src/terrainmanager.cpp#L213), [DEM download](../../integrations/Offline-3DMaps/src/srtmdownloader.cpp#L17), [model rebuild](../../integrations/Offline-3DMaps/src/terrainmanager.cpp#L339).

**Assessment and impact.** Confirmed nested event processing and absence of invocation invalidation. Replacing or cancelling a region while downloads are pending can allow an older invocation to publish later. Whether dismissal also destroys an active receiver while its call is on stack needs runtime verification. This is a stale terrain presentation and responsiveness risk.

**Direction and regression.** Make downloads asynchronous with one request generation and bounded concurrency. Move bulk sampling off the GUI where measured and apply only the newest results. Stub dependencies so load A pauses, start B or cancel, complete A and assert no old model mutation. Add view-close and delayed-reply coverage.

### H06 — High — Optional GeoTIFF process waits block the GUI

**Evidence, execution and trigger.** The file dialog directly invokes the manager. The GDAL branch waits up to 5 s for start and 120 s for completion, then may wait another 3 s after killing the process. Capturing diagnostics and parsing results also happen in the caller. The audited build cache shows GDAL unavailable. The worker source referenced in root CMake was absent in this checkout. A GDAL deployment with the worker would be needed to reach the long wait. [QML entry](../../ui/qml/settings/SettingsWindow.qml#L106), [worker waits](../../core/map/RasterOverlayManager.cpp#L73), [build target](../../CMakeLists.txt#L392).

**Assessment and impact.** Confirmed blocking code in a conditional path. In that configuration an import can stop MAVLink receive, timers, display and operator input during the waits. This does not establish a freeze in the currently cached build.

**Direction and regression.** Track a persistent asynchronous process with generation, bounded output and timeout/cancel signals. A stub worker that hangs, crashes, floods stderr or completes after cancellation should leave GUI and link watchdogs responsive and prevent stale imports.

### M01 — Medium — Tile cache does filesystem work and full scans per successful tile

**Evidence, execution and trigger.** The GUI-owned cache does synchronous cache reads. Each cacheable network completion writes and commits the tile and MIME sidecar, rescans the whole directory, and conditionally collects, sorts and removes entries. A cold pan or prefetch with an already large cache repeatedly performs this work. [Cache hit and store](../../core/map/TileCacheManager.cpp#L123), [reply](../../core/map/TileCacheManager.cpp#L169), [scan and eviction](../../core/map/TileCacheManager.cpp#L217).

**Assessment and impact.** Confirmed synchronous per-tile work. Latency depends on tile rate, file count and storage. It competes with Qt-side flight processing even though MapLibre renders elsewhere.

**Direction and regression.** Keep incremental accounting, batch eviction and move bounded disk tasks off the GUI if profiling supports it. Measure loopback event latency during cold rendering and cache eviction with tens of thousands of entries and simulated slow storage.

### M02 — Medium — Prefetch callbacks can operate on a newer run

**Evidence, execution and trigger.** Each request resets shared counters and URL state. Pending style, TileJSON and tile replies have no prefetch generation. A prior tile completion can decrement the new in-flight count, increment completed and schedule or finish the new run. Repeated invocations while the first is in flight or changes in offline state expose the issue. GUI affinity makes this an ordering defect. [Prefetch entry](../../core/map/TileCacheManager.cpp#L269), [style chain](../../core/map/TileCacheManager.cpp#L291), [tile scheduler](../../core/map/TileCacheManager.cpp#L394), [Settings trigger](../../ui/qml/settings/SettingsWindow.qml#L1087).

**Assessment and impact.** Confirmed missing request identity. Incorrect completion and extra concurrent downloads are possible. This primarily affects offline map availability and workload.

**Direction and regression.** Use a per-run token and cancellation, or enforce one active run in the service. Delay A's style and tile replies until after B starts, then assert B's counters, concurrency bound and status are unaffected.

### M03 — Medium — Mission planning and terrain sampling run synchronously on sensitive paths

**Evidence, execution and trigger.** QML mission generation calls `MissionFileWriter::generateMission`, which invokes the path planner for outbound and optional return legs. The corridor planner iterates stations and pairs of offsets. Mavlink also assembles terrain profiles and calls `TerrainProvider::queryPath` on mission changes or receive completion, with cold DEM data loaded from disk. QML WPL import and converter calls enter on the GUI thread. Large routes, cold cache and repeated model changes increase load. [Planner entry](../../ui/qml/panels/MissionBuilderPanel.qml#L134), [generation](../../core/mission/MissionFileWriter.cpp#L182), [corridor loops](../../integrations/SkyRouteX_New/src/path_planner.cpp#L554), [mission receive completion](../../comms/mavlink/Mavlink.cpp#L3329), [profile query](../../comms/mavlink/Mavlink.cpp#L3804), [WPL entry](../../ui/qml/core/FlyView.qml#L736).

**Assessment and impact.** Confirmed synchronous execution. Worst-case time and acceptable workload are unmeasured. Pending mission UI, live telemetry and operator command latency share the impact.

**Direction and regression.** Measure actual route sizes, set workload budgets and hand immutable input to cancellable jobs when needed. Apply results against mission revision/connection generation. Exercise maximum supported routes with cold DEM data while measuring loopback jitter and replacing the plan mid-operation.

### M04 — Medium — Screen recorder capture and memory copies compete with command work

**Evidence, execution and trigger.** A GUI timer calls screen capture and frame conversion, then allocates and copies data into GStreamer buffers. The recorder uses asynchronous finalization and a bounded downstream queue. The capture and push still run on the GUI and the appsrc configuration should be verified under backpressure independently of the downstream queue. Large or multiple displays and concurrent RTSP decoding increase work. [Capture timer](../../app/ScreenRecorder.cpp#L79), [capture](../../app/ScreenRecorder.cpp#L190), [screen grab](../../app/ScreenRecorder.cpp#L311), [pipeline and buffer copies](../../app/ScreenRecorder.cpp#L374).

**Assessment and impact.** Confirmed GUI-side work. Capture time, queue growth and encoder behavior require profiling. Joystick sampling, telemetry display and map rendering can become uneven.

**Direction and regression.** Keep the screen operation in its required Qt context, budget capture rate and resolution and bound/drop handoff work. Stress high-resolution capture with a stalled encoder and RTSP active, recording peak memory and GUI/connection deadline jitter.

### M05 — Medium — Global logging lock covers synchronous I/O

**Evidence, execution and trigger.** The custom Qt handler serializes writes and flushes of `runtime.log` under `runtimeLogMutex`, with terminal writes and flushes also on the caller thread. A GStreamer callback logs from its streaming context. Map network errors and application lifecycle logs enter the handler on their producer paths. Large log volumes, an unavailable or slow sink, or a blocked console reader promote interference. [Runtime handler](../../app/main.cpp#L113), [streaming-thread log](../../core/video/Video.cpp#L860), [map network error path](../../core/map/TileCacheManager.cpp#L185).

**Assessment and impact.** Confirmed shared lock around disk I/O. Cross-thread contention and synchronous terminal latency are credible. No lock inversion was identified.

**Direction and regression.** Rate-limit noisy sources and route disk/terminal output through a bounded nonblocking handoff with loss accounting. Induce a slow sink while generating messages from multiple contexts and verify command and heartbeat latency stay within a defined budget.

### M06 — Medium — UDP Listen binds the session to the first nonempty datagram

**Evidence, execution and trigger.** The listener stores sender IP and port before MAVLink validation, then ignores other senders until it is explicitly closed. The selected heartbeat is checked later. Heartbeat expiry normally permits recovery on an open link, but a sender that restarts with a new source port remains filtered. [Listener selection and reset](../../comms/transport/udp/UdpLink.cpp#L52), [MAVLink heartbeat validation](../../comms/mavlink/Mavlink.cpp#L2086), [expiry](../../comms/mavlink/Mavlink.cpp#L2056).

**Assessment and impact.** Confirmed ordering and reconnect limitation, without a data race. A benign unrelated datagram or changed sender port can prevent establishment or automatic recovery. The intended peer isolation should be retained.

**Direction and regression.** Associate the listen peer only after qualifying source validation and define whether re-association requires an explicit operator action or a timed session boundary. Test unrelated traffic arriving first, a valid competing sender while connected and a session timeout followed by sender restart.

### M07 — Medium — Parameter publication and diagnostics amplify GUI work

**Evidence, execution and trigger.** Parameter synchronization publishes snapshot/readiness, then emits per-record updates synchronously for a complete table. Parameter callbacks and QML subscriptions can process those notifications inline. Inspector frame ingestion occurs per accepted frame and refreshes its GUI model at 100 ms. The frame history and tracked stream counts are capped. The console caps history at 200 entries and sends chunks synchronously. The amplification is most relevant with a large parameter table, inspector open and high telemetry rates. [Parameter publication](../../core/parameters/ParameterManager.cpp#L470), [parameter page observers](../../ui/qml/settings/FullParameterListPage.qml#L395), [inspector cap and refresh timer](../../core/mavlink/MavlinkInspectorController.cpp#L13), [frame ingestion](../../core/mavlink/MavlinkInspectorController.cpp#L140), [console writes and history](../../core/mavlink/MavlinkConsoleController.cpp#L181).

**Assessment and impact.** Confirmed synchronous notification and model work. A harmful latency spike needs measurement. Changing notification strategy must preserve the authoritative snapshot and write acknowledgement semantics.

**Direction and regression.** Profile and coalesce model-facing events by revision or visible scope while keeping protocol notifications precise. Exercise a maximum parameter table, rapidly changed values and simultaneous inspector traffic, measuring event-loop stalls and checking that confirmations still match the confirmed record.

### L01 — Low — Channel state prevents independent future parser instances

**Evidence, execution and trigger.** The active MAVLink class parses and resets using `MAVLINK_COMM_0`. The vendor helper obtains shared per-channel status and receive buffers internally. Passing an instance result-status structure does not isolate the parser's state. The current root manager constructs one active instance. The trigger would be interleaved frames through multiple instances of this class or resets concurrently touching the same channel. [Parser call](../../comms/mavlink/Mavlink.cpp#L1969), [link reset](../../comms/mavlink/Mavlink.cpp#L3571), [vendor parser storage](../../integrations/mavlink_provider/c_library_v2/mavlink_helpers.h#L27), [active vehicle construction](../../core/vehicle/VehicleManager.cpp#L4).

**Assessment and impact.** Confirmed shared-channel assumption. No production multi-instance race was established. If extended, state can bleed between streams or become a data race when moved to separate threads.

**Direction and regression.** Before activating multiple instances, give each stateful RX parser and TX sequence an independent owner. Interleave partial frames and resets across two synthetic streams and verify both decode without cross-contamination.

## Blocking operations and workload interference

| Call path | Sensitive context | Behavior |
| --- | --- | --- |
| QML raster import → `QProcess` | GUI | Optional process still blocks its caller. See H06. |
| Heartbeat or disconnect → log open/drain/stop | GUI waiting on dedicated worker | Storage latency crosses the worker boundary synchronously. See H02. |
| Camera stop/restart → EOS/NULL | GUI and GStreamer pipelines | Five-second EOS wait and plugin-dependent transition time. See C01 and H03. |
| Console/runtime log → file and stderr | Calling thread | Synchronous output and process-global file serialization. See M05. |
| Map request → tile file I/O, scanning and eviction | GUI | HTTP completion is asynchronous, disk processing is synchronous. See M01. |
| 3D terrain → network wait, DEM read and mesh/model work | GUI | Nested event handling permits reentry. CPU and disk work after the wait remain inline. See H05. |
| Mission import, generation or profile rebuild | GUI, including MAVLink receive | File operations and substantial computation in the caller. See M03. |
| Decode, render and simultaneous screen recording | GStreamer streaming, Qt render and GUI contexts | Latest-frame notification coalescing and small playback queues limit backlog. Decoding/encoding, image copies and GUI capture still compete for CPU and memory bandwidth. See C01 and M04. |

TCP open is asynchronous through `connectToHost` and a timer. UDP DNS is asynchronous and disconnect requests cancel pending lookups. Serial open/configuration and TX flush are performed on the owning thread. This audit found no blocking socket connect in the active TCP/UDP implementation, and no demonstrated deadlock involving mission/parameter locks. The standalone payload client's blocking connect and blocking queued shutdown are outside the active target. [TCP connect](../../comms/transport/tcp/TcpLink.cpp#L24), [UDP connect](../../comms/transport/udp/UdpLink.cpp#L14), [serial](../../comms/transport/serial/SerialLink.cpp#L15), [standalone payload teardown](../../integrations/payload_control/MavlinkStatusClient.cpp#L258).

## Data ownership and synchronization

- **Vehicle, MAVLink, missions and parameters.** These are owner-thread state, not lock-protected shared services. Direct callbacks can reenter them. The receive path rechecks transport/lifecycle generation around external signals. Mission handling uses transfer state and source checks. Parameter recovery and writes cap queues/retries, bind work to source/generation and validate authoritative readback. Wire protocols still lack perfect per-request causality for delayed same-source responses. A broad conversion to worker threads would invalidate today's ordering assumptions. [Receive guards](../../comms/mavlink/Mavlink.cpp#L1947), [mission match](../../comms/mavlink/Mavlink.cpp#L3105), [parameter readback and guards](../../core/parameters/ParameterManager.cpp#L371), [write pacing](../../core/parameters/ParameterManager.cpp#L694).
- **Telemetry, ping and VPS.** Vehicle freshness is checked by timer and on reception for relevant data. Quality separates ping and other metrics, using bounded timing state. The application routes VPS tunnel traffic through the same selected link and checks its expected reporting system/component. VPS connectivity is latched by a valid status and cleared on MAVLink teardown. A separately measured freshness deadline for VPS status was not established in this pass. [Vehicle expiry](../../core/vehicle/Vehicle.cpp#L77), [quality and ping](../../comms/mavlink/Mavlink.cpp#L2200), [VPS receive/send](../../comms/mavlink/Mavlink.cpp#L744).
- **Video and screen capture.** Image data crossing from GStreamer to Qt is copied and guarded by a mutex. GUI frame notification is coalesced, and no clear wrong-thread QML model mutation was found on that handoff. Recorder flags, source and counters do not share that protection. Screen recording has a separate capture path. [Frame snapshot](../../core/video/Video.cpp#L229), [producer handoff](../../core/video/Video.cpp#L879), [screen recorder](../../app/ScreenRecorder.cpp#L190).
- **Background tasks.** Parameter jobs operate on captured values and publish via the watcher. Serial enumeration follows a single-flight guard. The worker pool may contend for CPU with media and map activity, but no demonstrated pool starvation was established. [Serial refresh](../../comms/mavlink/Mavlink.cpp#L637), [parameter controller](../../core/parameters/ParameterConfigurationController.cpp#L182).

## Lifecycle and shutdown

- **MAVLink.** Replacement disconnects the old link's observers, invalidates generations and uses `deleteLater`. Explicit and heartbeat-driven disconnect revoke parameter readiness, cancel mission/motor work and clear stored ACKs and VPS state. Log finalization can still delay the transition, and TCP may still drain queued data. [Disconnect transition](../../comms/mavlink/Mavlink.cpp#L2137), [link replacement](../../comms/mavlink/Mavlink.cpp#L3551).
- **Video and external work.** QObject receiver lifetime protects undelivered events after destruction, while a live reused Video instance needs its own stream token. The raster wait and log writer joins need separate hung-resource tests. WebEngine tile callbacks guard the request job using `QPointer`. This protects late replies to destroyed jobs while the cache service is alive. [Video queued callback](../../core/video/Video.cpp#L897), [tile callback](../../core/map/TileCacheSchemeHandler.cpp#L66).
- **Application lifetime.** The QML engine is declared before several stack objects exposed as context properties. Those backend objects therefore begin destruction before engine teardown on return from `app.exec()`. Several connections and Qt weak references mitigate that arrangement. The audit did not establish an exit use-after-free from the order alone. Test window destruction with an in-flight WebEngine reply, active recording, an open log and a pending parameter write. [Startup declaration order and context registration](../../app/main.cpp#L212), [application exit](../../app/main.cpp#L286).

## Existing coverage and gaps

- MAVLink tests cover selected-source heartbeat expiry and recovery, stale generation callbacks, transport replacement, mission and parameter traffic, and real QML editor transaction integration. Parameter tests exercise reentrancy, stale writes, paced retries, timeout and cancellation. These establish functional state sequencing in their harnesses. They do not measure deadlines under combined video, logging, map and transport load. [MAVLink tests](../../tests/MavlinkTest.cpp#L962), [parameter write tests](../../tests/ParameterManagerTest.cpp#L780).
- Video tests currently cover the RTSP property and starting without a URL. They do not exercise a live GStreamer callback concurrent with recording stop/restart, slow storage, EOS timeout or object destruction. VehicleManager tests establish one active vehicle and ownership. They do not establish safety for concurrent instances. [Video tests](../../tests/VideoTest.cpp#L7), [vehicle manager tests](../../tests/VehicleManagerTest.cpp#L10).
- Map QML tests cover readiness generations, dispatch and camera ownership. They do not cover C++ cache contention, prefetch overlap or nested SRTM cancellation. Add fake servers, blocked writers and optional feature stubs. [Map dispatch tests](../../tests/qml/tst_MapDispatch.qml), [readiness tests](../../tests/qml/tst_MapReadiness.qml), [camera policy](../../tests/qml/tst_VehicleCameraPolicy.qml).
- A combined, repeatable stress fixture should record GUI scheduling delay, telemetry age, heartbeat transition latency, command admission-to-write delay, transmit backlog, frame drops and shutdown duration. Set acceptance budgets from the supported operating requirements and simulator results before using hardware as a test oracle.

## Recommended remediation roadmap

1. **Protect command and recording lifecycles.** Fix recorder ownership and cancellation. Make command admission and queued transmission generation- and deadline-aware. Resolve command ACK source and interim-result handling. Prove these on loopback with injected event order and pressure.
2. **Bound stalls in the shared event loop.** Add receive work budgets, nonblocking log lifecycle and media teardown. Address nested terrain processing and optional raster waits. Do not relocate Qt objects or timers without an affinity and shutdown contract.
3. **Reduce interference based on measured budgets.** Batch map cache maintenance and UI updates, cap capture/encode handoffs, and isolate synchronous planning or file work when profiling justifies it. Add queue depth, age and drop counters so overload is observable.
4. **Validate extended topologies before enabling them.** Isolate MAVLink state per transport and specify vehicle association, ACK ordering and recovery before adding active concurrent links or swarm workloads.

## Immediate action list

1. **C01, recorder ownership.** Eliminate the pointer and state race before recording during live operation or shutdown testing.
2. **C02 and C03, command and transport lifetime.** Test the stale admission window and explicit cancellation against a stopped peer before relying on the GCS for time-sensitive commands.
3. **H01 and H02, shared-loop starvation.** Bound receive processing and remove synchronous log wait dependencies from link lifecycle transitions.
4. **H03 and H04, stream and command results.** Make video stop/restart generation-safe and establish source-correct ACK behavior for motor and servo operations.
5. **H05 and H06, terrain and raster operations.** Verify cancellation and isolate file/download work before exercising these tools alongside simulated flight traffic.

## Audit limitations

This was a static review of the application execution graph and the code paths cited above. Primary coverage included application startup and QObject ownership, transports and MAVLink, vehicle state, parameter and mission lifecycles, active VPS, inspector/console/forwarding, video/recording, map dispatch and location, map cache and the active terrain/planning integrations. Review of secondary UI bindings, platform SDK internals, GStreamer plugins/drivers, WebEngine internals, third-party algorithms and inactive standalone integration trees was selective. The audit did not inspect radio failover from another branch, firmware failsafes, every QML event handler, or late callbacks in all third-party libraries.

No application builds, tests, profiling tools, hardware or simulator operations were run for the audit. Existing tests were inspected as source evidence. There are no measured worst-case latencies, reproduced crashes, demonstrated use-after-free traces or deadlock captures. The GDAL worker path was assessed conditionally from source. All severity classifications express code-level exposure and potential operational impact under the stated triggers.
