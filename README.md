# cube_bathymetry

A ROS implementation of the [Combined Uncertainty and Bathymetric Estimator](https://ccom.unh.edu/theme/data-processing/cube) algorithm, also known as CUBE.

It is based on Brian Calder's original c code found [here](https://bitbucket.org/ccomjhc/cube) as well as Eric Younkin's Python port found [here](https://github.com/noaa-ocs-hydrography/bathycube).

## Nodes

| Node | Subscribes | Publishes | Purpose |
|---|---|---|---|
| `detections_to_pointcloud` | `detections` (`marine_acoustic_msgs/SonarDetections`), `odom` (`nav_msgs/Odometry`) | `soundings` (`sensor_msgs/PointCloud2`) | Turns each beam detection into a sounding in the **sonar frame** (x/y/z from travel-time + beam angles) and attaches **per-sounding TPU** (`vertical_uncertainty`, `horizontal_uncertainty`) computed by `cube::ErrorModel`. Lifecycle node. |
| `cube_bathymetry_node` | `soundings` (`sensor_msgs/PointCloud2`) | `grid` (`grid_map_msgs/GridMap`, layers `elevation` + `uncertainty`; `elevation` is the seabed's **WGS84 ellipsoid height in metres, positive up** (a seabed lies below the water surface's ellipsoid height, so it is negative only where that surface is near or below the ellipsoid), see *The `grid` `elevation` convention* below; note the OPPOSITE convention to `soundings` below — `uncertainty` is a 95 % (1.96 sigma) confidence half-width in **metres**, not a variance) | Transforms soundings into `map_frame` via TF, runs the live CUBE estimator, and emits the gridded surface consumed by CAMP / rviz. Lifecycle node. Service `~/reset` (`std_srvs/Trigger`) starts a fresh session in RAM, see *Starting a fresh sheet without restarting*. |
| `coverage_assessment_node` (package `coverage_assessment`) | one or more CUBE `grid` topics (`grid_topics`), `survey_area` (`marine_interfaces/SurveyArea`, transient_local), TF | `coverage_assessment` (`marine_interfaces/CoverageAssessment`, one per area, transient_local), `coverage_grid` (`grid_map_msgs/GridMap`, layer `meets_standard`, transient_local) | Scores how much of each target polygon the sources' grids cover and how much of that meets the area's survey standard, with credit per source. Keeps the union over time of every source's `grid`, so the 200 m window does not matter. Lifecycle node; service `~/reset` (`std_srvs/Trigger`) empties the unions; see *Coverage assessment* below and `coverage_assessment/README.md`. |
| `bag_to_geotiff` | (offline, reads a bag) | GeoTIFF on disk | Offline gridding tool. Reads pre-projected soundings (`-t /soundings`) or, with `-d /detections`, projects raw `SonarDetections` to soundings in-process via the same `DetectionsProjector` the node uses — no live graph, full CPU speed, deterministic. The `-d` path needs the projector frames to match the bag's (namespaced) frames; override with `--base-link-frame` / `--level-frame` / `--tide-frame` (see *Configuring frames per platform* below), or the grid comes out empty (a one-line warning is printed). |

`soundings` carries eight `float32` fields per point (`point_step` 32), in
order: `x`, `y`, `z`, `intensity`, `vertical_uncertainty`,
`horizontal_uncertainty`, `beam_angle`, `frequency`. `frequency` is the ping's
`PingInfo.frequency` in Hz, the same value on every point of a cloud; the live
node reads it to build the ping's pulse-mode key (cube_bathymetry#172). It was
added after `beam_angle`, so a consumer reading by field name is unaffected,
and a cloud from an older `detections_to_pointcloud` (seven fields,
`point_step` 28) still decodes; its pings key as `?kHz` and get the per-mode
table's fallback.

**Read the two uncertainty fields carefully: despite the names, they are
VARIANCES in m², at one sigma, with no confidence-interval scaling applied** —
`cube::Sounding::vertical_error` / `horizontal_error` verbatim (see
`include/cube_bathymetry/sounding.h`). A consumer that treats
`vertical_uncertainty` as a σ in metres reads the wrong number, and in either
direction: a variance and its own square root agree only at 1 m². Below that
the raw value is the smaller of the two and the band is understated (0.25 m²
read as 0.25 m against a true σ of 0.5 m); above it the raw value is larger
and the band is overstated (4 m² — what the default `Vessel::gps_drms` of 2 m
contributes to `horizontal_error` on its own — read as 4 m against a true σ of
2 m). Take the square root. Any 95%/99% figure is produced downstream by
scaling that square root. `vertical_uncertainty` is a one-dimensional error about depth;
`horizontal_uncertainty` is radial (drms-derived), so its square root is a radius
in the horizontal plane rather than an error along a single axis. `beam_angle` is
the beam's incidence angle relative to nadir, in radians. `intensity` is the
per-beam acoustic backscatter copied from `SonarDetections.intensities` — usually
uncalibrated, but reflectivity in dB for the Kongsberg M3 (via `kongsberg_em_bridge`);
it is `NaN` when the source omits intensities. The positions are in the detections'
own frame (`header.frame_id`); `cube_bathymetry_node` georeferences them with a TF
lookup `map_frame ← header.frame_id` at the ping stamp. Consumers read fields **by
name** (`cube_bathymetry_node` and `bag_to_geotiff` both use named PointCloud2
iterators), so the field order is not load-bearing.

## The `grid` `elevation` convention

`elevation` is the **WGS84 ellipsoid height of the seabed in metres, positive up**.
It is not a depth below the water surface and it is not map-frame z (`map` is a
tangent plane at the datum). A seabed is therefore **below the water surface's
ellipsoid height**, and whether that makes `elevation` negative depends on where the
surface sits relative to the ellipsoid. Near sea level it is negative, shifted by the
geoid separation (tens of metres; about 28 m at the UNH pier). On a lake whose
surface is above the ellipsoid it is positive: Lake Massabesic's full pool is
+48.88 m ellipsoidal, so a seabed 10 m deep is at about +38.9 m. Do not read the
sign as "depth". This is not a new convention, only newly stated for this message: the node takes each sounding's height from the
ECEF -> geodetic conversion of its `earth`-frame position (`GeoSounding` keeps
`point[2]`, `grid_projection.cpp` copies it into the layer unchanged), stored depths
are WGS84 ellipsoidal heights (uma ADR-0002 §D4, see *Depth-adaptive multi-level
stores* below), and `ssp_ray_tracer.h` documents the same quantity as "an
elevation, positive up". `test_publish_equivalence` pins it
(`ElevationIsEllipsoidHeightPositiveUp`).

`uncertainty` is the 95 % confidence half-width, `1.96 sigma` in metres
(`stddev_to_confidence_interval_scale` in `parameters.h`).

**Depth below the water surface** is `h_surface - elevation`, where `h_surface` is
the ellipsoid height of the water surface, positive for a seabed below it.
`h_surface` must be an ellipsoid height too: do not subtract the `z` of a `map`
frame. The `map -> map_tide` transform carries only a z translation, which is the
boat's average odometry z, a tangent-plane coordinate at the boat's position. Read
as an ellipsoid height it is low by about `d^2 / 2R`, with `d` the boat's horizontal
distance from its map origin and `R` the earth radius: about 8 cm at 1 km, 0.3 m at
2 km and 2 m at 5 km. Fine near the first fix, wrong at long range; a consumer that
needs better must bound `d` or model the surface.

## The `grid` window (`cube_bathymetry_node`)

`grid` is not the whole sheet. It is a window of resident tiles around a centre,
projected into `map_frame` at publish time (`publishCaGrid`). The message's extent
is the bounding box of the finite cells of the selected tiles (`geoGridsToGridMap`),
so an empty area costs nothing and a surveyed one costs its cells (`elevation` and
`uncertainty`, 4 bytes each per cell).

| Parameter | Type / default | When read | What it does |
|---|---|---|---|
| `ca_window_radius_m` | double, **`200.0`** | configure | Tiles whose centre is within this of the window centre, plus one tile span of margin, are projected (ADR-0001). |
| `base_link_frame` | string, **`base_link`** | configure | The vessel frame the window is centred on (`earth <- base_link_frame`), unless `window_frame` is set. |
| `window_frame` | string, **empty** | configure | When set, the window is centred on this frame instead (same lookup and fallbacks: the last known centre through a TF gap, the full resident set before the first fix). A set frame that never resolves (a typo, or its broadcaster not running) keeps publishing the full resident set, with an ERROR every 5 s that says so. A **static** frame gives a **fixed** window: one node fusing several vessels' soundings (the four-boat demo) publishes the whole area from a frame at its centre, with `ca_window_radius_m` covering it, instead of following one hull. Empty keeps the vessel-centred window. |
| `grid_publish_interval` | double seconds, **`5.0`** (was a constant) | configure; a non-finite, non-positive, sub-millisecond or huge value falls back to the default with a WARN, and `ros2 param get` shows the value in use | Least time, in message stamps, between two `grid` publishes. The publish is driven by the soundings stream, not a timer: the first cloud folded in whose stamp is more than the interval after the last publish's stamp publishes. So `grid` publishes at a cadence, in message stamps, of the interval plus at most one ping period (0.5 s plus 0.05 s at 20 Hz pings for the demo), **only while** clouds keep arriving (no cloud, no publish: the last window stays the latest), each due publish succeeds (one skipped for a TF miss still advances the stamp, so the next comes an interval later) and stamps increase (a cloud stamped in the future, or a jump backward, stops publishing until stamps pass the last publish's again). |

The coherence WARN on `max_resident_tiles` applies to the window around either
centre: the budget must cover the tiles of radius plus one span, or a window tile
can be evicted (only with a `draft_dir`; without one tiles stay resident). Covering the
window is not enough on its own for a fixed window: eviction ranks tiles by activity across
the whole sheet, so boats surveying outside the window can still push the window's own
quieter tiles out of RAM.

**Do not set `window_frame` on a node whose `grid` feeds collision avoidance for one
hull.** The window then stays on that frame while the hull leaves it, and nothing warns:
a valid frame is a valid setting. `configure` logs the centre in use
(`grid window: 200 m around base_link (base_link_frame: follows the vessel), ...`);
check that line in a vessel's launch log.

## Soundings ingest (`cube_bathymetry_node`)

| Parameter | Type / default | When read | What it does |
|---|---|---|---|
| `soundings_queue_depth` | int, **`100`** (was SensorDataQoS's 5) | configure; `read_only`; outside `[1, 10000]` falls back to the default with a WARN | Depth of the `soundings` subscription queue (`KEEP_LAST`, **best effort**). Clouds that arrive while the node's executor is busy wait here; once it is full the oldest is overwritten, silently. 100 is 2 to 5 s of one 20 to 50 Hz sonar. The four-boat demo (~35 clouds/s into one node) sets 200, about 5.7 s. |
| `ingest_report_interval` | double seconds, **`30.0`** | configure; falls back like the other intervals | Cadence of the drop/lag report below (a wall timer, while `active`). |

The subscription stays best effort on purpose: `detections_to_pointcloud` publishes best
effort (`SensorDataQoS`), and a reliable reader does not match a best-effort writer at all.

**A cloud older than the transform history is dropped, not misplaced.** Each cloud is
placed with `earth <- frame` at its own stamp; when that lookup extrapolates, the node
uses the latest transform instead (a pose source slower than the sonar, #36). That
fallback is kept only for a stamp **newer** than the latest transform. A cloud stamped
**before the oldest sample** that any dynamic transform in its chain still holds has no
pose: tf2 keeps each transform for the buffer's length (tf2's default, 10 s) behind that
transform's own newest sample, so with transforms at different rates a cloud can be
outside one transform's history while still inside another's. The node decides per
transform (tf2 reports which side the stamp missed), not from the age against the latest
common time. A pose sample that the tf listener adds while a cloud is being decided
(the stamp was newer than the pose a moment ago and is inside the history now) is not
mistaken for an old cloud: the lookup at the stamp is tried once more and used if it
succeeds. Such a cloud waited too long (a deep queue behind a long stall), or predates
the first pose received at start-up (tf2 cannot tell the two apart; neither has a pose).
**Clock skew** gives the same result: if the sonar host's clock runs behind the pose
host's by more than the buffer's length, every cloud is stamped before the pose history
and every cloud is dropped, where the old fallback placed them with the latest pose. A
steady WARN with a constant "s before the latest transform" points at time sync.
The latest pose would put it where the vessel is now, with today's heading and attitude,
and those soundings would stay in the sheet, the draft store and `grid` until a reset, so
it is **dropped and counted**: a WARN, throttled to one per 5 s, names how far behind the
latest transform the cloud was, the buffer's length and the number dropped since the node
started. At start-up this drops only the clouds stamped before the pose source's first
sample. A chain of static transforms never extrapolates, so it is never dropped; a static
sensor mount under a dynamic vessel pose is decided by the vessel pose.

Every `ingest_report_interval` the node logs one `Soundings ingest over ...` line (WARN when
clouds were missing by publisher sequence, dropped by the node, or estimated missing from stamp
gaps on a source without sequence numbers; INFO otherwise, also when the executor stalled
and nothing was lost: stalls are counted in the line). No
line is printed for a window in which no cloud arrived and only the periodic timers ran
(`save`, `catalog`, `refresh_drain`, `disk_serve`), or the tail of a grid job on the publish
worker (`worker_wait`, `ca_build_send`, `tiles_build_send`, which can finish just after the
window's last cloud): an idle node is silent, and the line comes back with the first cloud.

- **missing by publisher seq**: exact. The clouds a publisher numbered that this subscription
  never took, lost on the wire or overwritten in the queue. It needs an rmw that fills
  `publication_sequence_number` (Fast DDS does; otherwise `n/a`), and it cannot see clouds
  published before the first one taken. A publisher numbers every cloud it sends, whatever its
  `frame_id`, so when one publisher carries several sources (a bag replay publishes every boat
  through one publisher) a gap is counted under the source of the cloud that revealed it.
- **dropped by the node**: exact. Whole clouds the node took (so they count as received, not
  missing) and then dropped: older than the transform history (the guard above), no
  transform `earth <- frame` at all, or unreadable (a missing field). Per source, by reason,
  and the line is a WARN. Not counted: soundings dropped one by one inside a cloud that is
  otherwise ingested (non-finite position or uncertainty; their own throttled WARN gives the
  count), and clouds that arrive while the node is not `active` (not recorded at all).
- **est. missing by stamp gaps**: a heuristic. Header-stamp intervals longer than 1.8 times
  the upper quartile of the source's recent intervals, and the clouds they imply at the mean
  time per cloud, at least one per gap (the mean leaves out intervals over 1.8 times the upper
  quartile, such as a pause taken in before the period was known). A sonar that paused, or the
  gap between two survey lines, looks the same, so for a source with sequence numbers (exact)
  it is printed but does not make the line a WARN.
  What it can tell: a hole in a steady cadence, including a multi-ping or dual-swath sonar's
  short, long, short, long pattern (the long interval is the reference, so a whole lost pair
  shows, a single lost cloud of a pair does not). When half or more of the last 16 intervals
  are gaps, the source has a new cadence (a slower ping rate after a range or mode change, or a
  multi-ping pattern that started later): the period is re-learned (`period re-learned` on the
  source) after at most 8 false gaps, once. A regular pattern whose long interval comes less
  often is never re-learned: fewer than one of every three intervals (three short and one long,
  or rarer), or, when the pattern starts after another cadence was learned, fewer than one of
  every two (two short and one long, or rarer). Each long interval is then a gap (they stay
  under 8 of the last 16, and a gap is not taken as a period sample, so the upper quartile
  never reaches them), and a source WITHOUT sequence numbers WARNs every window. The boats'
  sonars number their clouds (Fast DDS), so there it only prints. What it cannot tell: a lost cloud from one never
  produced; a quarter or more of the clouds lost at random, which is under-counted (the gaps
  reach 8 of 16 by chance and are re-learned as the cadence: simulated at 10 Hz, 30 % loss is
  estimated at about half the clouds lost and 40 % at about a quarter, though the line still
  WARNs nearly every window without sequence numbers); a single lost cloud when the stamps
  jitter (its interval is 2 periods against a cut of 1.8: simulated at 10 Hz, one lost cloud is
  always seen at a jitter of 0.05 of the period, about 4 times in 5 at 0.1 and under half the
  time at 0.2; two or more lost together are seen); and,
  for about 48 intervals after the ping rate speeds up, a hole shorter than 1.8 old periods.
  Only sequence numbers count those.
- **queue wait**: from middleware receipt to the callback, which is the backlog in time;
  `~N of depth D queued` is the worst wait times the arrival rate.
- **callback busy**, and the **longest gap between callbacks** (a stalled executor, or simply
  no traffic: read it with the message count) with the number of **executor stalls**: gaps over
  0.5 s whose ending cloud had waited in the queue for more than half the gap, or for more than
  0.5 s itself (a stall that overflowed the queue leaves only the newest clouds), so the
  executor, not the traffic, made the gap. A sonar slower than 2 Hz or a paused one is not a stall.
- what the rmw gives decides what can be measured. Fast DDS and `rmw_zenoh` give the time the
  middleware received the cloud, on the system clock, and a publication sequence number: queue
  wait, stalls and exact loss are all measured (the boats run Fast DDS). Cyclone DDS gives the
  time the node took the cloud instead, and no sequence number: the queue wait reads about 0,
  no stall is detected, and `missing by publisher seq` is `n/a`, which leaves the stamp
  heuristic. Were an rmw to give no time at all (0), every gap over 0.5 s would count as a
  stall.
- per source (`frame_id`): count, sequence and stamp gaps, the period (mean time per cloud),
  the longest interval, the clouds dropped by reason (when any), and the age
  (`now - header.stamp`, node clock). The age compares this host's clock with the sonar
  host's: a steady age that does not follow the queue wait is the offset between the two
  clocks (time sync), not backlog. No offset between hosts enters the queue wait or the
  callback gaps: the wait is on this host's system clock (the rmw's receive time is). A step
  back of that clock between receipt and callback reads as no wait; a step forward there adds
  the step to that cloud's wait, so for that window the queue wait max and `~N of depth` read
  the step, and when that callback gap is over 0.5 s (a sonar at 2 Hz or slower, or the first
  cloud after a pause) it counts as one executor stall. The callback gaps and the
  report window are on this host's steady clock, which a clock step does not move.
- after `||`, the publish side, each phase with its count, mean and maximum. On the soundings
  (executor) thread: `publish` (the whole cycle the thread was held for), within it
  `snapshot` (copying the window's and the changed tiles' values out of the sheet, which
  runs CUBE's deferred median-queue flush) and `coverage_push` (the quantized
  `~/coverage_tiles` push), and `handoff` (passing the cycle's `grid` and `~/tiles` parts to
  the worker, one sum per cycle); `evict`; and the
  `save`, `catalog`, `refresh_drain` and `disk_serve` timers. On the publish worker (or
  inline, with `publish_thread` false): `ca_build_send` (project, fill, convert and send
  `grid`) and `tiles_build_send` (the `~/tiles` GridMaps). With the worker only:
  `worker_wait` (from the cycle's first hand-off to the start of the job that carries it;
  inline there is no hand-off and it is not recorded).
  Counters: `grid_jobs_merged` (a cycle folded into one still waiting; a cycle's `~/tiles`
  part joining its own `grid` part is not counted, but the next cycle's `grid` part joining
  a waiting `~/tiles`-only part is, so a merge does not by itself mean a `grid` was
  superseded) and
  `grid_jobs_dropped` (a waiting cycle dropped by a reset).
  `callback busy` includes `publish` and `evict`, which run at the end of the soundings
  callback; with the worker the worker's phases do not add to it, inline they are part of
  `publish`.

### The grid publish worker (`publish_thread`)

| Parameter | Type / default | When read | What it does |
|---|---|---|---|
| `publish_thread` | bool, **`true`** | configure; `read_only` | Build and send the `grid` and `~/tiles` GridMaps on a worker thread instead of on the soundings thread. `false` is the old single-threaded path, with the same messages. The default is on, as the field machines run it, so every deployment that does not set it gets the thread. |

A publish cycle is split in two. On the soundings thread, where everything that reads or
changes the sheet runs: the window selection, one **snapshot** per tile (the finite cells of
`GeoGrid::values()`, taken once per tile even when it is both in the window and changed),
and the quantized coverage push with its tracker and catalog bookkeeping. On the worker:
projecting the snapshots into the `map` frame, filling the GridMap, converting and sending
it. The cycle hands its `grid` over as soon as the window is snapshotted, before the coverage
push, and its `~/tiles` after the push, so the collision-avoidance window does not wait for
the push; inline, `grid` is sent at that point too, as before the worker. An error in the
push that ends the spin is the exception: `spinUntilStopped` stops the worker on its way
out, so a `grid` part still waiting behind an earlier job is dropped, where inline it was
already sent. The `~/tiles` part waits behind the `grid` part or joins it while it waits,
so as long as no newer cycle merges into a waiting job, the messages on each topic and
their order are those of the inline path. When one does (below), the older `grid` is
superseded and never sent, and a tile changed in both cycles is sent once, in its newest
state.
The worker reads only the snapshots it was handed, which nothing else changes, so it
needs no lock on the sheet; every ROS callback stays in the node's one default callback
group on the `SingleThreadedExecutor`. At most one cycle waits for the worker: a newer one
replaces its `grid` and adds its tiles (newest per tile), so the worker never falls behind
and no tile's latest state is lost.

What runs on which thread:

| Thread | Runs | Publishes |
|---|---|---|
| executor (soundings) | every ROS callback: the soundings callback and CUBE's ingest, the window selection, the snapshots, the quantized coverage push with the tracker and catalog bookkeeping, eviction, the timers, the services, the lifecycle transitions | `~/coverage_tiles` and `~/coverage_catalog`; `grid` and `~/tiles` too with `publish_thread` false |
| publish worker (`publish_thread` true) | the GridMap projection, fill, conversion and send, from the job's snapshots only | `grid` and `~/tiles`, and nothing else publishes them |
| tf listener | `/tf` and `/tf_static` into the tf buffer (as before) | nothing |

The worker writes only the job it was handed, the publish phase timings (under their mutex)
and two log throttles (atomics). It never reads the sheet, the tracker, the catalog, the tf
buffer or the ingest statistics. At most two jobs are alive at once, the running and the
waiting one, each about 12 bytes per finite cell (about 10 MB at demo size).

What it does not fix: in the four-boat demo ingest still stalled and soundings were lost at
large grids (30,916 soundings once a publish cycle took about 0.5 s), because the snapshot
(about 280 ms there) and the coverage push (about 240 ms) stay on the soundings thread. The
thread takes the GridMap build and send off that thread, nothing more.

The worker and the lifecycle (each case has a test that holds a job running and a second
waiting across it, `PublishInFlight` in `test_grid_window`):

- **deactivate** drains the worker: the running job and the waiting one are built and sent
  before the transition returns, while the publishers are still active, so the last cycle's
  `~/tiles` are not lost. It waits for at most those two jobs (no new one can be submitted:
  the transition runs on the executor, which is the only thread that submits). Nothing is
  published after it.
- **`~/reset`** waits for the running job and drops the waiting one (it was built from the
  sheet being replaced, counted as `grid_jobs_dropped`): no grid of the old session goes out
  after the reset returns.
- **cleanup**, **shutdown** (from any state, also from ACTIVE, which does not pass through
  deactivate) and the **destructor** stop the worker: the running job is waited for, the
  waiting one dropped, the thread joined, before the publishers are released.
- **SIGINT/SIGTERM** (a terminal Ctrl-C, `ros2 launch` stopping) makes no transition:
  `spinUntilStopped` stops the worker as soon as the executor has returned, before the final
  tile flush. A job already running when the signal shut the context down may still send on
  it, which rclcpp ignores.
- A **configure that fails** after creating the worker leaves an idle thread that nothing can
  feed (jobs are submitted only while ACTIVE) until the next configure replaces it, a
  shutdown or the destructor.

An error while building or sending is caught on the worker and logged as an ERROR at most
every 5 s; the "Published CA grid" INFO comes at most every 10 s. Both throttles are on the
steady clock, not the node clock, so under `use_sim_time` they follow wall time.

Measured on a demo-sized window (`test_publish_worker`, `PublishSplit.StepTimings` with
`CUBE_PUBLISH_BENCH_CELLS=500000 CUBE_PUBLISH_BENCH_CELL=2`: 4 tiles, 836 k finite cells,
a 5.3 MB message): the snapshot holds the soundings thread for about 75 ms once the median
queues are flushed (200 ms on the first cycle after a large batch), and the quantized push
reads about 18 ms per changed tile; the worker spends about 37 ms projecting and 7 ms
converting and serialising, plus the send. The snapshot is CUBE's own extraction and stays on
the soundings thread; the worker removes the rest, and the de-duplicated snapshot removes the
second `values()` the old path took for every changed tile.

## Starting a fresh sheet without restarting

A running node can start a new live session in two ways, and
`scripts/reset_cube_nodes.sh` (installed to `lib/cube_bathymetry`) picks the right one
for each node:

| Way | What it does | `ros2` calls |
|---|---|---|
| the `~/reset` service (`std_srvs/Trigger`) | replaces the session state in RAM; the node keeps its lifecycle state; **no tile is written to disk** (loading a prior store can rename a legacy `survey/` directory in it to `processed/`, exactly as `configure` does) | 1 `service call` per node, plus 1 `service list` for all of them |
| the lifecycle walk | `deactivate` -> `cleanup` -> `configure` -> `activate` | about 17 per CUBE node, about 14 per consumer |

The time goes into the `ros2` command-line start-up (3 to 8 s per call under load), not
into the transitions, which is why the service path is faster: four boats and the
assessor take 6 calls instead of about 80. Measured on the four-boat simulation on
2026-10-13 (the full stack running on one host), two back-to-back resets took 19.2 s and
17.7 s (about 3 s per call), where the walk took 318 to 324 s.

```bash
# the common case: services where the nodes have them, the walk where they do not
ros2 run cube_bathymetry reset_cube_nodes.sh --consumer /coverage_assessment \
  /boat1/cube_bathymetry /boat2/cube_bathymetry /boat3/cube_bathymetry /boat4/cube_bathymetry

# or one node by hand
ros2 service call /boat1/cube_bathymetry/reset std_srvs/srv/Trigger '{}'
```

### The `~/reset` services

| Node | Service | Answers in | Refuses (`success: false`, nothing changed) when |
|---|---|---|---|
| `cube_bathymetry_node` | `~/reset`, e.g. `/boat1/cube_bathymetry/reset` | `inactive`, `active` | the node was configured with a `draft_dir`; or the running session primed prior tiles and the rebuild primes none (the prior directory is missing, unmounted, empty or of the wrong level); or the prior cannot be loaded; or nothing is configured |
| `coverage_assessment_node` | `~/reset`, e.g. `/coverage_assessment/reset` | `inactive`, `active` | the map frame has moved since the raster georeference was captured; or nothing is configured |

A service exists only while its node is configured (it is created last in `configure` and
released with the other entities), so a missing service means an unconfigured or finalized
node, or an older binary. The response says what was reset, for example
`3 tile(s) dropped from RAM; prior_store_dir unset; node is active; no tile written to disk (loading a prior store renames a legacy survey/ directory, as configure does)`;
an `inactive` node is reset too, and the message says it publishes no `grid` until it is
activated (`reset_cube_nodes.sh` then activates it, see below).

**`cube_bathymetry_node`.** It builds the new session aside and swaps it in only when
complete, so a failure (the response says why) leaves the running session untouched. The
new session has the same sheet-level settings as the old one (`capture_spacing_scale`, the
backscatter curve that arrived on `sonar_info`, which is not redelivered, and a per-pulse-mode
table with its fallback) and re-reads
`prior_store_dir`, so the blunder gate is active from the first ping. The per-mode
resolver is kept too, by design: its SonarInfo history is not redelivered either. So are
its counters, so the per-mode report logged at `cleanup` covers every ping since the
`configure`, before and after any reset, and says so. A prior that cannot be
loaded **fails the reset** (the running session, which has the gate, is kept and the response
says why), whereas a `configure` only warns and runs ungated: replacing a gated session
with an ungated one is worse than keeping the old one. The same holds for a prior that
loads **without error but primes nothing** (the directory is missing or unmounted, empty,
or holds only tiles of another level): the node remembers how many prior tiles the running
session primed, and when that is more than zero and the rebuild primes none, the reset
is refused and the running session kept. A node whose prior never primed anything (an
unset `prior_store_dir`, or one that was already empty at `configure`) has no gate to lose
and is reset as usual. Like `configure`, it
starts a new sheet and tile catalog and clears the evicted-tile markers, the disk-serve
queue, the refresh tracker, the saving ledger and the publish cursor. Publishers,
subscriptions, timers and parameters are not touched. The prime is a whole-store disk read
that **blocks the node's executor while it runs**, with the node active (a `configure` does
not): pings that arrive meanwhile are dropped once `soundings_queue_depth` are queued (the
subscription is best-effort, default depth 100). That is one reason not to reset underway. Two more: a reset while
the node is `active` makes the next collision-avoidance `grid` window hold only the new
session's cells, and unknown cells in the window are `NaN`, which the costmap treats as
lethal (`unsurveyed_is_lethal`) around the vessel; and the **peak RAM** is the old sheet, plus
the whole prior store, plus the new sheet, all at once. With `draft_dir` empty, the only case
the service serves, the old sheet never evicts, so it is at its largest exactly when a reset
is wanted. (The old sheet is not dropped first, because a failed build must leave it
intact; running out of memory while loading the prior fails the reset and keeps the old
session.)

**On a boat with `draft_dir` set, the service does not help.** It refuses, because the saved
tiles would reload (the sheet would not be fresh) and dropping the unsaved ones would break
"persist before drop". Real-boat configurations are of this kind
(`bizzyboat_project11/config/bizzyboat.yaml` sets `draft_dir: /home/field/data/world/depths`),
so the 2026-08-27 operator request to start a new live session on a boat stays open
until the on-disk session work in rolker/unh_marine_autonomy#391 lands. The service serves
the simulation and the demo (no `draft_dir`) and boats run without persistence (which never
evict, so RAM grows).

**`coverage_assessment_node`.** It empties every source's union (and a grid it kept because
its frame could not be resolved: otherwise the old cells would come back on the next tick),
clears the `max_held_cells` latch, and (when active, with the areas projected) publishes the
emptied `coverage_assessment` and `coverage_grid` itself, so the zero shows at once and the
old run's coverage does not stay latched on either topic; the next tick publishes again. It keeps the survey areas and their projections, the subscriptions, TF, **the raster
georeference**, and the counters, which stay cumulative. Because it keeps the georeference
it refuses when the map frame has moved: that state needs the lifecycle walk, which captures
the georeference again, and the script falls back to the walk for that consumer. An inactive node
publishes the emptied result when it is next activated, which the script does right after
the reset. A node whose areas are not yet projected publishes nothing at reset time; until its
first tick that can assess, the old messages stay latched. A grid stamped before the reset
(one the CUBE published before its own reset, still queued for the assessor) is ignored
until the source sends one stamped after it, so the assessor must be reset **after** the
CUBE nodes; see `coverage_assessment/README.md`, *Starting a fresh assessment between runs*.

### The script

`reset_cube_nodes.sh [--allow-persistence] [--consumer NODE]... NODE...`. Name each node
once: a node given twice, or as both a CUBE node and a `--consumer` (`/a/b`, `a/b` and
`/a/b/` are the same node), is refused before anything is touched. In order:

1. **classifies** every node with one `ros2 service list -t`: a node that lists
   `<node>/reset [std_srvs/srv/Trigger]` is reset by service, any other node takes the walk
   (a `/reset` of another type is not called: a `Trigger` request to it would hang the
   client or mean something else). An empty or failed
   list is retried and then stops the script before any change; it is never read as "no
   node has a service". `--allow-persistence` sends every CUBE node down the walk;
2. **checks everything that can refuse**, before the first service call: every walk-class
   node and `--consumer` must answer and be in a state the script can walk (`active`,
   `inactive` or `unconfigured`; a mistyped name or a finalized node stops the run here),
   and a walk-class CUBE node with a `draft_dir` is refused (see below). These checks
   change nothing, with one exception: a walk-class CUBE node that was never configured is
   configured and cleaned up to read its `draft_dir`, and if that probe fails part way the
   node can be left `inactive`;
3. **resets the CUBE nodes that have the service**, in the order given. The service
   refuses inside the node, so a boat with a `draft_dir` is found when the script reaches
   it: boats before it are already reset (a reset only replaces RAM state, so this
   costs nothing), the script stops at the first refusal, prints which nodes were reset and
   which refused, touches nothing after it and exits 1. Re-running is safe;
4. walks the other CUBE nodes to `unconfigured`;
5. resets each `--consumer`, by service or by the walk (`unconfigured` and back to
   `active`). A consumer whose service refuses (the map frame moved) falls back to the walk,
   after printing the reason;
6. configures and activates the walked CUBE nodes, and prints the states of the walked
   nodes. A service node is reported by its own response, with no extra call.

A node whose service answers `inactive` (configured but not activated, as a failed run
can leave it) was reset but would publish nothing, so the script **activates it right after
its reset**, names it, and ends with `reset done; activated after the reset (they were
inactive): <nodes>`. That makes the command converge: a node that a failed walk or a failed
probe left `inactive` is configured, so it serves `~/reset`, and re-running the same command
resets it and activates it. If the activation fails, the script fails (exit 1) with the
state listing and the re-run hint.

Exit status: 0 reset done, every node active; 1 a transition, read or service call failed,
or a CUBE node refused (a consumer that refuses is walked instead, step 5); 2 usage.

**Ordering, honestly.** The walk quiesced every CUBE node before the consumer was reset,
so no `grid` crossed the reset in either direction. With services the CUBE nodes keep
publishing. A `grid` that an old sheet published just before its reset, and that is still
queued in the assessor's subscription (reliable, depth 10, at most about one per node per
5 s), would be folded into the emptied union and stay, because unions only grow. In the
other direction, cells a reset CUBE node accumulates before the assessor is reset are wiped
from the union and come back only through that node's next 200 m window (about 5 s later),
so cells outside the window are lost. Both windows are the gap between the CUBE call and the
consumer call. The script resets the consumer only after every CUBE node has answered, which
bounds the first, and relies on the boats **not being underway**, which makes the second
harmless. A guard on the assessor against the first is possible (it would drop grids stamped
before its reset) but is not made: the `grid` stamp is the stamp of the latest ping that
changed a tile, so the guard would need the sonar stamps and the assessor's clock to share a
time base across hosts, and it does nothing for the second. A consumer that takes the walk is
immune: its subscription is destroyed.

**Time bounds and retries.** Every `ros2` call is bounded by `timeout --foreground` (so
Ctrl-C still reaches `ros2`): `RESET_CUBE_GET_TIMEOUT` (default 30 s) for reads,
`RESET_CUBE_SET_TIMEOUT` (default 300 s) for transitions, and `RESET_CUBE_CALL_TIMEOUT`
for a service call, because the reset reads the prior store from disk. The call timeout
defaults to the transition timeout, so a prior store that a `configure` can load within
its bound is not failed by the service path. A
read (`ros2 service list`, `ros2 lifecycle get`, `ros2 param get`) that fails or times out is
retried, 3 attempts in all (`RESET_CUBE_GET_TRIES`) with a 2 s pause
(`RESET_CUBE_RETRY_PAUSE`); only when every attempt fails does it fail the script, and the
preflight reads do that before anything has changed. A service call that fails fast (the
CLI exits non-zero, or answers with no `Trigger` response) is retried too, with its own
budget of 2 attempts (`RESET_CUBE_CALL_TRIES`): a reset only replaces RAM state, so
repeating it is harmless. A call that **times out is not retried**: its request is still
queued in the node, and a second one would run a second whole-store prior load behind it
with the executor blocked again. The script stops, names the node and says it may or may not have been reset
(the first node's timeout does not read "nothing was changed").
Whether a node has the service is decided only by the classification, never by the outcome
of a call, so a slow node is never walked after it already reset. A transition is never retried: a repeated configure or cleanup is not the
same operation as the one that failed. The script ignores SIGHUP and SIGPIPE so a dropped
ssh session cannot kill it between the quiesce and the bring-up; run it under `tmux` or
`nohup` anyway if the link is unreliable, because a script killed midway leaves walked boats
without `grid` until it is run again.

### The lifecycle walk

The sheet is also rebuilt on every `configure`, so any node can start a new survey by being
walked through `deactivate` -> `cleanup` -> `configure` -> `activate`, by hand (`ros2
lifecycle set <node> deactivate`, `cleanup`, `configure`, `activate`) or by the script. It
is the fallback for a node without the service (an older binary, a node that was never
configured), the way to reload `draft_dir` deliberately (`--allow-persistence`), and the
only way to recover an assessor whose map frame moved. The script stops at the first failed
transition and names the node and the transition. After the first change, a failure also
prints the state of every walked node and says to re-run; running it again is safe (a node
that is already reset is simply reset or cycled again) and recovers a node the failure left
`inactive`: it is configured, so the re-run resets it by service and activates it. The preflight warns for every walked
CUBE node that is not `active` (an earlier run may have stopped part way), and a failing
probe of a never-configured node is reported as a failed probe, not as a failed reset. A
node that was never configured has no readable `draft_dir` yet (parameters are declared at
configure), so once every other check has passed the script configures it, reads the
parameters and puts it back to `unconfigured`, one node at a time; a refusal at that point
has still reset nothing. If a transition or a read fails during that probe, the node may be
left `inactive` (configured); the script says so. A configured node serves `~/reset`, so
re-running the same command resets it by service and activates it.

**Do not run it underway.** On the walk, between the quiesce and the bring-up the walked
boats publish no `grid`, which is the collision-avoidance grid, and each `ros2` call takes
seconds, so the gap is not short. A service reset blocks the node's executor for as long as
the prior store takes to read, and the ordering note above assumes stationary boats.

**What a fresh sheet is.** The service and `configure` both build a new `GeoMapSheet` and
reset the tile catalog, the sub-window refresh tracker, the evicted-tile markers, the
disk-serve queue and the publish cursor (last publish time, cached `map <- earth`
transform and vessel fix). The walk's `cleanup` also releases the publishers,
subscriptions and the TF listener and buffer, so nothing of the old configuration keeps
running. With `draft_dir` and `prior_store_dir` empty, the first `grid` after the reset
contains none of the previous window's cells (`test_node_lifecycle`). Both paths run the same
two functions (`buildSession` and `adoptSession`), and `test_node_lifecycle` checks the
same list of session fields after each, so a field one path forgets fails in both.

**What is not cleared.**

- **Saved tiles when `draft_dir` is set.** `deactivate` and `cleanup` flush the
  dirty tiles to `<draft_dir>/draft/`, and `configure` reloads everything saved
  there (and under `processed/`) into the new sheet. That is deliberate (ADR-0001: never
  lose survey data), and it means the sheet is **not** fresh. The live tile store is a
  derived product for the live view, not the record: the raw bags and offline
  processing are the authoritative path, which supersedes the ADR's wording that the store
  is the product of record. How a session is identified on disk is rolker/unh_marine_autonomy#391.
  The service and the script refuse when `draft_dir` is set. For a fresh sheet that keeps
  persistence and eviction on, point `draft_dir` at a NEW, empty directory
  (`ros2 param set <node> draft_dir /path/to/new/empty/dir`; it is writable, and the
  next `configure` reads it) and run the script with `--allow-persistence`: `cleanup`
  flushes the old sheet to the old directory, and `configure` finds nothing to reload
  in the new one. Do **not** set it to `''`. An empty `draft_dir` means no persistence
  and no eviction, so the new sheet's RAM grows without bound on a long survey, and
  `cleanup` flushes against the directory the node was *configured with*, not the
  value set afterwards, so it can still write to (and be refused by) the old one. (The
  service likewise judges the directory the node was configured with, so clearing the
  parameter does not unlock it.)
  Nothing on disk is ever deleted by a reset. If the final flush fails (disk full,
  permissions), `cleanup` fails and the node stays `inactive` with its sheet, rather
  than discard tiles that were never written; fix the cause and run the script again. While the cleanup
  is refused the save timer is stopped and nothing retries the write: the tiles stay in
  RAM until cleanup is requested again. A `shutdown` transition (from `unconfigured`,
  `inactive` or `active`) makes one last attempt to write them and then completes
  whether or not it succeeded, releasing the node's timers, subscriptions and
  publishers as cleanup does. A process stopped with SIGINT or SIGTERM (Ctrl-C, or
  `ros2 launch` stopping its nodes) makes the same last attempt after it stops
  spinning, and logs `Stopping: wrote the N tile(s)...` (or, on failure, how many
  were lost). Only a hard stop (SIGKILL, a crash, power loss) loses whatever the
  periodic save has not written; `ros2 launch` sends SIGKILL to a node that has not
  exited after its SIGINT and SIGTERM timeouts, so a flush slower than that is cut off.
  Tile writes are not atomic yet: a stop that lands mid-write can leave that tile
  file damaged, not just unsaved.
- **Nothing is saved when `draft_dir` is empty.** That is what makes the sheet fresh,
  and it also means the reset **permanently discards the in-RAM survey**: the old
  window exists nowhere afterwards. Save or export what you want to keep first. With
  an empty `draft_dir` the node also never evicts cold tiles, so RAM grows for as long
  as the survey runs.
- **`prior_store_dir`.** It seeds a predicted surface for the blunder gate, not
  coverage, and is read again on every configure and on every `~/reset`. The script only
  prints a note for a walked node; a reset by service reports what was primed in its
  response.

**Parameters between cycles.** Parameters are declared once and survive `cleanup`,
so the value a `configure` reads is the one set last, whether by launch file or by
`ros2 param set` between cycles. `read_only` parameters keep refusing runtime sets,
so a wrong `capture_spacing_scale` or `publish_dirty_subwindow` cannot be corrected
by a reset: it takes a restart of the node with the right launch value. The service reads
no parameter again: it re-applies the values the last `configure` read.

**Event and demo configurations.** Some project11 configurations set `draft_dir` for
the CUBE node: `bizzyboat_project11/config/bizzyboat.yaml` sets
`draft_dir: /home/field/data/world/depths` under `/**/cube_bathymetry`, and
`bizzyboat_sim_core_launch.py` layers that file, so a launch that loads it will
reload the saved tiles on every walked reset and refuse the service. A demo that wants a
fresh sheet between runs must leave `draft_dir` empty for the CUBE nodes (the refusal tells
you when it is not), which is fine for a short demo but never evicts, or give each run a
new empty `draft_dir` and use `--allow-persistence`, as described above.

## Live coverage stream parameters (`cube_bathymetry_node`)

`~/coverage_tiles` is the live seafloor-coverage view the shore operator sees,
and it goes over a rate-limited link — 1,500,000 B/s on BizzyBoat's VPN, shared
with telemetry, costmap, video and TF. A whole tile is 960x960 cells x 3 bands =
**3,686,400 B** of payload, so these three parameters decide whether coverage is
a rounding error on that link or the thing that takes it down. It took it down on
2026-08-25 (cube_bathymetry#112, ADR-0001 addendums 1 and 2).

| Parameter | Type / default | When read | What it does |
|---|---|---|---|
| `publish_dirty_subwindow` | bool, **`true`** | configure (`read_only`; a runtime set is REFUSED, not silently ignored) | Send only each tile's dirty sub-window as a patch, instead of the whole tile. Measured on the 2026-08-25 Appledore bags: the coverage stream costs 56.0 kB/s on transit and 85.7 kB/s on station as whole tiles, against 11.2 and 9.1 kB/s as patches with the default refresh — 80% and 89% less. Peak single message falls from 1,120,845 B to 172,040 B compressed. `false` reproduces the whole-tile stream byte for byte. |
| `subwindow_refresh_interval` | double seconds, **`60.0`** | **runtime** (validated and applied to the live tracker) | How long a patched tile may go without being re-sent WHOLE. This is what makes patching safe: the live push is best-effort and a lost patch is not discoverable by the consumer, so a periodic whole re-send bounds the gap without depending on the consumer noticing anything. `0` disables the heal — only safe against a consumer that tracks patch possession itself. Measured cost: 300 s -> 7.9/3.5 kB/s, 60 s -> 11.2/9.1, 30 s -> 15.2/16.1 (transit/station). |
| `subwindow_refresh_tiles_per_cycle` | int, **`2`**, refused above `8` | **runtime** (same path) | Whole tiles re-sent per 5 s drain tick to clear outstanding patch debt, over and above the tiles that changed. Bounds the heal so it cannot become the burst it exists to prevent: at ~183 kB compressed per whole tile, `8` is already ~293 kB/s of the operator's link. `0` disables the quiet-tile drain, which leaves a tile the vessel has moved off unhealed. |

**The heal latency is a target under load, not a bound.** The drain clears at
most `subwindow_refresh_tiles_per_cycle` tiles per tick — 24 per minute at the
defaults — so a line-end turn that quiets more tiles than that at once heals
them oldest-first over longer than `subwindow_refresh_interval`. A throttled
WARN says so when it happens. Sustained saturation is worse than not
sub-windowing at all: the drain's own ceiling (~73 kB/s) exceeds the 56.0 kB/s
transit stream it replaces.

**Consumer contract.** A consumer must (a) apply the band data at
`window_row`/`window_col` rather than over the whole tile, and (b) dequantize
per message — the backscatter band's scale/offset is auto-ranged over the
window, so it varies between patches (uma ADR-0008 D1). It need NOT track patch
possession: the catalog version is bumped only on a whole send, so a consumer
that keys possession on either rule converges. Both in-tree consumers are
correct today — CAMP's `SonarLiveTile::applyPatch` and `marine_web_view`'s
`coverage_renderer` — and they use opposite possession rules, which is why the
producer, not the consumer, carries the guarantee.

**Not solved here.** This bounds the typical message, not the worst one. A
diagonal survey line's dirty bounding box still degrades toward the full tile;
fixed-size chunking is what cube_bathymetry#112 actually asks for and it
remains open.

## Coverage assessment (`coverage_assessment`)

The `coverage_assessment` package, next to this one, scores target areas against a
survey standard from one or more `grid` topics. Design, rules, frames and the
water-surface assumption are in [`coverage_assessment/README.md`](coverage_assessment/README.md);
every parameter is `read_only` (set it from YAML or a launch file):

| Parameter | Default | Meaning |
|---|---|---|
| `grid_topics` | `[]` (required) | One CUBE `grid` topic per source; the order defines `sources` in every message. Empty or duplicated fails configure. |
| `source_names` | `[]` | Per-source label; an empty entry or list falls back to the topic. Same length as `grid_topics` or empty. |
| `survey_area_topic` | `survey_area` | `SurveyArea` input (transient_local). |
| `assessment_period` | `1.0` s | Timer period. |
| `cell_size` | `1.0` m | Assessment lattice; should equal this node's `cell_size`. |
| `map_frame` | `map` | Frame of the assessment raster and of both outputs; sources in other frames are transformed into it. |
| `water_surface_frame` | `map_tide` | One boat's tide frame (e.g. `boat1/map_tide`); applied to every source. |
| `water_surface_boat_frame` | `base_link` | That boat's base frame, for the distance bound. |
| `water_surface_max_boat_distance` | `1500.0` m | Beyond this, scoring is skipped with a WARN. |
| `water_surface_max_age` | `30.0` s | Older than this, the tide (or the tide boat's frame) is refused and scoring is skipped with a WARN. |
| `max_raster_cells` | `1000000` | Per-area raster cap. |
| `max_pass_cell_checks` | `16000000` | Work budget of one pass: the bounding-box cells of all held areas times the number of sources; an area that would exceed it is refused with an ERROR. |
| `max_held_cells` | `100000000` | Most cells held for all sources together (about 800 MB); once over it nothing more is folded in and nothing is published, with an ERROR, until reset (the `~/reset` service, or the lifecycle walk). |
| `max_area_vertices` | `10000` | Most vertices in one area polygon; a definition with more is refused on arrival with an ERROR. |
| `max_areas` | `20` | Most areas held at once (1 to 100); a new id beyond it is refused with an ERROR. |

Because it keeps a union over time, a CUBE reset must also reset the assessor: pass it
to `reset_cube_nodes.sh` as `--consumer` (see *Starting a fresh sheet without restarting*),
or call its `~/reset` service (`std_srvs/Trigger`, e.g. `/coverage_assessment/reset`), which
empties the unions and keeps the areas, the raster georeference and the counters, and
refuses when the map frame has moved.

## Exported libraries for other repos

Most of this package's CMake targets exist to keep the node's own dependencies
apart. One is deliberately a cross-repo contract:

| Target | Header | Consumers | Notes |
|---|---|---|---|
| `cube_bathymetry::cube_bathymetry_ssp_ray_tracer` | `cube_bathymetry/ssp_ray_tracer.h` | `unh_marine_autonomy#300` (sound-speed inversion, phase 2), `marine_perception_tools#28` (CUBE lab re-projection) | Forward constant-gradient SSP ray tracer (#126). Depends on nothing beyond the standard library (plus libm, propagated on the target) — no ROS, no GDAL, no message types — so a consumer *links* this target alone. Note the isolation is link-level: `find_package(cube_bathymetry)` still resolves this package's full dependency set at configure time. Built position-independent so it drops into shared libraries and Python extension modules. |

The ray tracer's sign, unit, and status conventions are the contract both
consumers build on and are documented in the header itself, not here — read
`ssp_ray_tracer.h` before wiring it up, in particular the positive-down depth
convention (opposite in sign to `Sounding::depth`) and the fact that no sea
surface is modelled.

## Offline store import & rebuild

Two offline tools replay a detections bag through CUBE and write a
`marine_bathymetry_store` (and optional `marine_mbes_backscatter_store`). Both
share `bag_to_geotiff`'s projection pipeline and write the **`processed`** layer
(the store's on-disk layers are `processed/`, `draft/`, `reference/` and
`chart/` — uma ADR-0010 D8 re-split the fused survey layer into `processed` +
`draft`, and a legacy `survey/` auto-migrates to `processed/` on load; the
off-boat re-run is authoritative).

| Tool | RAM | Output | Use when |
|---|---|---|---|
| `import_bag` | bounded by `--max-resident-tiles` (persist-then-drop eviction, #92); with `--depth-adaptive` the budget is the **store-wide total across levels** (#143) | lossless, but a tile evicted mid-disambiguation has a slightly re-derived depth **uncertainty** (depth value faithful) | streaming / very large surveys where RAM is the constraint |
| `batch_regen_bag` | bounded by one tile's soundings | **bit-exact** vs a whole-survey-in-RAM build (depth, uncertainty, and backscatter); with `--level-plan`, bit-exact vs `import_bag --depth-adaptive` | the authoritative off-boat product |

Both tools take `--capture-spacing-scale <k>` (default 0.71): the node capture
distance is `max(0.05 × |depth|, k × node spacing)`. CUBE's fixed 0.5 m floor
(`Capture_Distance_Minimum`) is gone (#143) — the spacing term replaces it, so a
fixed-level run at level 10 now gathers within 0.71 m instead of 0.5 m below
~14 m of water, and deeper the depth term dominates as before. (0.71 m, not
0.64 m: `Parameters::distance_scale` takes the **requested** cell size, which is
`-r 1.0` by default, so `k × spacing` is 0.71 m on a default fixed-level run.
The depth-adaptive sheets are built at each level's nominal cell
(`requestedCellSizeFor`), so a level-10 sheet there gathers within
0.71 × ~0.906 = 0.64 m.) The live node
applies the same gate at its fixed level and takes the same multiplier as the
ROS parameter `capture_spacing_scale` (default 0.71), so a deployment can pin
it — to `0.5 / cell_size` to reproduce the pre-#143 gate exactly, say — without
rebuilding. That parameter is **`read_only`**: it is read once at `configure`
and pushed into the map sheet there, so set it from the launch file or a YAML
overrides file — a runtime `ros2 param set capture_spacing_scale` is rejected
rather than silently ignored (a set that "succeeded" while the sheet kept the
old gate would be worse than a refusal).

### Depth-adaptive multi-level stores (`--depth-adaptive`, #143)

`import_bag --depth-adaptive` writes a store whose native tiles sit at
different GGGS levels depending on the water: shallow ground gets fine tiles,
deep ground coarse ones, and **coarse parent tiles stay estimated in full under
their children** — the parent is the LOD level above them and the native tile
for the unrefined remainder. The decisions are recorded in the
[ADR-0002 amendment](cube_bathymetry/docs/decisions/0002-dirty-tile-footprint-math.md);
in short:

- A **recon pass** over the bags counts every sounding into a fine count grid
  (`--count-level`, default = the ladder's finest level, 14) and spills the
  projected soundings to scratch as **one chronological file** (`--scratch-dir`,
  default beside the `-o` store, never `/tmp`; ~64 B per sounding). Free space
  is checked before the pass starts, budgeting that spill plus an allowance of
  the same size for the count-tile spill below — an allowance, not a bound: the
  count term follows the ground covered, which nothing knows up front. The
  count grid is bounded too: `--count-resident-tiles`
  (default 256, ~460 MB of level-14 tiles) caps what stays in RAM and colder
  tiles go to the same scratch directory as UInt16 GeoTIFFs, reloaded on demand;
  the plan report states the resident peak. One recon structure is **not**
  bounded by that budget: the per-level-14-grid decision-depth histograms, which
  are all needed when the plan reads each grid's percentile and so are never
  spilled. They are a small term beside the count tiles (≤ ~50 kB per grid
  against a count tile's 1.8 MB — roughly 17 MB/km² against ~630 MB/km²) but
  they grow with the ground covered, so the recon reports their resident size
  next to the count grid's rather than letting the bounded-RAM claim cover them
  silently.
- Each tile's level is the **coarser** of what the depth *requires* (the
  uma#369 ladder: cell = `--depth-adaptive-scale` × depth, clamped to
  `--depth-adaptive-coarsest`..`--depth-adaptive-finest`, default 8..14, and
  the finest level must be ≤ 14, the survey index's footprint level) and what
  the data *achieves* (Calder's level of aggregation: the finest spacing at
  which each node still gathers `--min-obs-per-node` soundings, inflated by
  `--blunder-allowance`). Where the depth requires finer than the data achieves
  the plan reports a **coverage deficit**.
- Both decisions read a **percentile**, not an extremum, so one flier cannot
  drive a tile's level:
  - `--decision-depth-percentile <p>` (default 2) is the percentile of a
    level-14 grid's *shallowest* soundings that sets its depth — the flier
    guard on the depth side. What is measured is the **water depth under the
    transducer** (`-|sonar_relative_position.z|`, negative-down), *not* the
    sounding's stored depth: stored depths are WGS84 ellipsoidal heights
    (uma ADR-0002 §D4) and the geoid runs tens of metres from the ellipsoid
    (~28 m at the UNH pier), while the ladder's argument is a footprint
    argument — a beam's footprint scales with its range below the transducer.
    Feeding the ellipsoidal height would coarsen every tile by one to two
    levels. Transducer draft is deliberately ignored: sub-metre, against a
    ladder whose levels are a factor of two apart.
    The recon holds a **depth histogram** per grid
    (0.25 m bins, sparse), so the percentile is honoured at survey density —
    a level-14 grid of a real survey line holds ~200 k soundings and its
    water-column fliers run to many hundreds. The answer is the shallow edge
    of the bin the rank falls in: under a bin-width shallower than the true
    percentile, never deeper. Any **0 < p ≤ 100** is accepted; 0 is rejected
    (it would make a single flier the decision depth).
  - `--achieved-percentile <p>` (default 95) is the percentile of the level of
    aggregation across a tile that sets its achieved level, so a few
    under-covered nodes do not coarsen the whole tile. It votes over the
    tile's **occupied** count cells only — a cell the survey never ensonified
    says nothing about the resolution the surveyed part supports, whereas a
    gap *between* lines does (the occupied cells around it see the gap in
    their boxes). It is a **conservative tail** statistic, which is what
    Calder's 0.95–0.99 range is for: the answer is the level that 95 % of the
    surveyed ground reaches *or beats*, not the level the typical node
    reaches.
    That tail is why a dense survey still reports a coarse achieved level, and
    the number is not a symptom. On the 2026-06-09 UNH pier bag (12.1 M
    soundings over 0.0085 km², ~1,400 soundings/m², ~4.6 per level-14 cell)
    the level-of-aggregation histogram over tile `10/17801/13988`'s 764 k
    occupied cells is: 37 % reach level 14 outright (λ = 0), a further 54 %
    reach level 12 (λ = 1) — 91 % of the ground at level 12 or finer — and the
    remaining 9 % runs out to λ = 43 over the thin fringe of the swath and the
    gaps between lines. p50/p75/p90 are all level 12; **p95 is level 11** and
    p99 level 10. The neighbouring tile `10/17801/13989` is thinner (3.3
    soundings per occupied cell against 7.8) and reaches 93.4 % at level 11,
    just short of the rank, so its p95 lands at level 10. Raising
    `--achieved-percentile` toward 50 would report the modal level 12 — and
    would store a tile whose outer tenth has no estimator support. The default
    stays conservative; what the report calls a coverage deficit here is
    real thin coverage at the swath edges, not a mis-measurement.
- `--level-plan-out <file>` is **recon only**: it writes the plan and prints
  its report — per level, the tile count, the **surveyed ground** those tiles
  cover and the surveyed ground for which they are the finest tile
  (`native`), and the storage (dense and at the observed ~2.4 MB/tile fill);
  then the estimate-count multiplier that parents-alive costs, the coverage
  deficit, and the ground stored coarser than level 10 (resolution lost
  against today's stores in >36 m water; inherent to the pinned ladder).
  Every area is ground the survey ensonified, measured from the count grid's
  occupied cells — not a tile footprint, which for a level-8 parent over one
  survey line is three orders of magnitude larger — and the coarser-than-10
  line counts only ground whose *finest* tile is coarser than 10, so
  parents-alive tiles over ground that also has a level-10 tile do not
  register as lost resolution. Then it exits, so the operator can approve before a multi-hour
  import. `--level-plan <file>` reuses that plan for the import;
  `--count-grid-out <dir>` persists the count grid (mergeable into a later run).
- Phase two replays the spill front to back — arrival order, the order the
  fixed-level path saw the pings, which is what makes the byte-identity below
  hold — into **one CUBE accumulator per level**;
  `--max-resident-tiles` is the store-wide total, evicted coldest-first across
  levels. Every import writes `build_fingerprint.json`
  ([ADR-0003 amendment](cube_bathymetry/docs/decisions/0003-staleness-fingerprint.md)).
- A later import at other levels is **additive**, like any other import: a
  re-import over covered ground under a different policy leaves the earlier
  finer tiles in place, and a fine-LOD reader prefers them.
- With the policy pinned to one level the depth-adaptive path is
  **byte-identical** to the fixed path (`test_mixed_level_import`).
- The two-phase path is also exercised **end to end on a real bag**
  (`test_real_bag_smoke`): the recon's reported numbers, byte-identity between
  `import_bag --depth-adaptive` and `batch_regen_bag --level-plan` on real
  soundings, and the three documented failure outcomes with a fault injected —
  a truncated spill and a failed `finalize()` both abort through
  `abortDirtyReplay` (exit 1, "NOT empty and NOT complete"), while an
  unwritable `build_fingerprint.json` over a store that IS complete is exit 2
  and says so. A per-pulse-mode table run over the excerpt (it records no
  SonarInfo) is exit 4 with the fingerprint kind `table-unresolved`. The same
  table on a `--level-plan-out` preflight also exits 4 and says it resolved
  nothing; that preflight writes no fingerprint. A full table run with an
  unwritable fingerprint keeps exit 2. Every other test drives the library directly, so nothing else
  reaches `import_bag`'s `main()` past argument validation. It runs against a
  3,000-ping excerpt of the 2026-06-09 UNH pier M3 bag, which is **survey data
  referenced by path**, not a committed fixture (18 MB); it lives beside its
  source bag in the archive and `scripts/make_bag_excerpt.py` rebuilds it.
  Point `CUBE_REAL_BAG_EXCERPT` elsewhere to override the path. Where the
  excerpt is unreachable — a CI container, a host with no archive mount —
  every case **SKIPS with the reason printed, and never passes**;
  `.agents/ci_local_extra.sh` re-states that skip as its own CI line so a run
  that never exercised the path cannot read as a green one.
- `--bs-store` is **refused** on both mixed-level paths (`import_bag
  --depth-adaptive` and `batch_regen_bag --level-plan`) for now.
  `marine_mbes_backscatter_store` is single-level by construction ("All tiles
  live at a single GGGS level"; `loadTile(path, level)` rejects a tile written
  at another level), while every level is handed the same store root — so a
  mixed-level run would write a backscatter store nothing can load. The
  per-level layout is
  [uma#383](https://github.com/rolker/unh_marine_autonomy/issues/383); the PR
  that consumes it lifts the refusal. Mixed-level backscatter is gated on that
  work, not abandoned: take backscatter from a separate fixed-level run
  meanwhile.

`batch_regen_bag --level-plan <file>` rebuilds a depth-adaptive store from the
same plan (each tile gathered at its own level), and its `--index-db` dry run
then rolls the dirty set up to the emitted tile at every plan level. The plan
records the `--capture-spacing-scale` its import ran with, so the rebuild uses
that gate by default and **refuses** an explicit value that disagrees —
otherwise "bit-exact vs `import_bag --depth-adaptive`" would hold only when the
two runs happened to share a CLI default. `import_bag --level-plan` applies the
same rule.

`batch_regen` scatters each projected sounding to a per-tile bucket on disk, then
gathers each tile in a single unbounded pass (no eviction) — so no tile is ever
evicted mid-disambiguation. Its scratch scatter directory is cleaned up at the end.

### Incremental regen: dirty-tile query (`--index-db`, dry-run)

`batch_regen_bag --index-db <survey_index.db> <bag> [<bag> ...]` runs a **dry-run**
that reports which store tiles a tile-scoped incremental rebuild *would* touch for
the given bags — it builds nothing and does not need `-o` or `-d`. This is the
query half of the incremental-regen work (cube_bathymetry#111, PR1; the rebuild +
atomic swap land in PR2).

Using the `marine_survey_index` sidecar (`survey_index.db`, unh_marine_autonomy#259),
it takes the L14 tile footprint the new bags ensonified, expands it by a one-tile
conservative margin, rolls it up to the store's tiles via the GGGS parent
hierarchy (the fixed store level, or with `--level-plan` every emitted level of
the plan), and lists each dirty tile with the bags + pass intervals that
contribute to it (see [`cube_bathymetry/docs/decisions/0002-dirty-tile-footprint-math.md`](cube_bathymetry/docs/decisions/0002-dirty-tile-footprint-math.md)).
Output is a human-readable summary plus a machine-parseable `DIRTY_TILES_JSON:`
line. **Machine contract:** the `DIRTY_TILES_JSON:` line is authoritative and is
emitted only on a successful query that found an indexed footprint; its *absence*
means "fall back to full regen" (index absent, unopenable, not a valid index, or
an *index miss* — an empty dirty set for a non-empty bag list, which cannot be
told apart from a bag that was never indexed, since bag paths are matched
exactly). All of those cases still exit 0 — a missing soft dependency is not a
failure — so a consumer must key off the marker line, not the exit code. Each
case prints a `note:` on stderr saying a real run falls back to full regen (the
index is a **soft** dependency). Without `--index-db`, the full-regen path is
unchanged.

The JSON's top-level level field follows the mode: a fixed-level run emits
`"store_level": <L>`, and a `--level-plan` run emits `"store_levels": [<L>, …]`,
the plan's emitted level set. A plan-driven dirty set carries **mixed** per-tile
`"level"`s, so there is no single store level to report, and emitting one
derived from `-r` would have a consumer rebuild at the wrong level.

### Seed precedence (`--reference-store`)

On the first touch of each tile, both tools seed it with a two-rung precedence:

1. **survey** — a `survey/` tile already in the output store (a pre-existing store,
   or a tile written earlier this run) is warm-started as measured CUBE data
   (settled depth **and** its backscatter Welford, restored losslessly).
2. **prior (`reference/` + `chart/`)** — else, if `--reference-store <dir>` is
   given, a prior tile primes the **predicted surface only**: it turns CUBE's
   blunder-rejection gate on so false-deep detections are dropped, but is **never
   settled** as measured data and seeds **no** backscatter. The store's **both**
   prior layers are consulted, in `SourceLayer` priority order — `chart/` primes
   first, then `reference/` **overwrites** where the two overlap a cell:
   - **`chart/`** (charted-waters gate, #119) — official chart products live in the
     `Chart` layer, which the gate previously never consulted, so charted-waters
     imports ran ungated. Only an **exact survey-level** chart tile is primed;
     there is **no** cross-level fallback for chart (coarse-chart resampling is
     deferred).
   - **`reference/`** (prior/contour) — a reference tile at the exact survey GGGS
     level gates cell-for-cell; a **coarser** reference tile (a multi-level prior,
     e.g. ENC exports at L5/L7/L8 under an L10 survey) is picked up by a level-walk
     fallback (#115) that resamples the finest available coarser tile's shallow
     prior onto the fine survey cells — coarse ENC generalization is shoal-biased,
     the conservative direction for a false-deep gate. The fallback logs the
     reference level it used, so the import is auditable.

   (Replaces the pre-#96 `--prior` flag, which loaded the whole prior into RAM up
   front and defeated eviction.)
3. else **blank**.

### Backscatter fidelity

The co-estimated per-cell backscatter is stored as a 3-band Welford sufficient
statistic `{mean, standard_error, sample_sd}` (uma#248), so the estimate
reconstructs losslessly on an off-boat re-run: a single-beam cell is the `n = 1`
sentinel (`sample_sd = 0`, finite mean), and a multi-beam cell round-trips
`n`/mean/variance exactly. The per-beam angular-response (and tier-2 TL)
correction defaults to **auto** (#102): a valid curve published in
`marine_interfaces/SonarInfo` beside the sonar stream (or recorded in the bag)
enables it, with TL provenance validated (uma#268) — no curve means values
stay uncorrected, exactly the pre-SonarInfo behavior. Pass
`--backscatter-correction none` to hard-disable, or
`--backscatter-correction empirical --backscatter-curve <csv>` (node:
`backscatter_curve_file`) to override the published curve with an explicit
CSV (e.g. reprocessing with a better curve; `--sonar-info-topic` overrides
the scanned topic, default = the detections topic's sibling `sonar_info`).
An explicit file (curve or table) that is not a regular file (a FIFO, a
device, a directory) or cannot be opened for reading is refused before it is
read: `import_bag` and `batch_regen` exit with an error, the node fails
configure. A missing file is still the loud "EMPTY curve" warning.
See
`docs/decisions/0007-mbes-backscatter-store-addendum-phase-b-transition.md`.

**Per-pulse-mode tables (#172).** When the explicit file is a table written by
`derive_angular_response.py --by-mode` (first line
`# format: angular-response-table v1`, see *Per-mode tables* below), each ping
is corrected by its own mode's entry instead of one curve: `import_bag` reads
the SonarInfo topic in the main pass and the live node keeps the SonarInfo
history (a same-stamp re-delivery deduplicated, and bounded to 60 s behind the newest ping plus the
state in force at that cut, at most 4096 states; a ping more than 60 s behind
the newest one means time went backwards — a sim restart, a looped bag — and
re-anchors that window on itself; unless the new run's SonarInfo already
arrived behind the window, every stored state is dropped, so a new run's pings
before its first SonarInfo get no mode rather than the old run's; a ping
delivered more than 60 s late is read the same way, an accepted cost: the
pings after it stay unresolved until the next SonarInfo or heartbeat), and a ping's mode is the latest SonarInfo at or before its stamp plus
the ping's frequency (`ping_info.frequency` offline; the `frequency` field
`detections_to_pointcloud` now writes on every point, live — a cloud from an
older `detections_to_pointcloud` has no such field, so its pings key as
`?kHz`, match no entry and get the fallback). Two settings
decide what a ping the table cannot correct gets — no SonarInfo yet, a mode
with no entry or no measured offset, an entry under the ping floor, or a beam
in an angle bin the table could not weight, at or beyond 90°, more than half
a bin width beyond the outermost angle bin the table wrote (or short of the
nadir-most one; a gap between written bins is interpolated), or with no
finite angle or range: `--backscatter-mode-fallback
identity|exclude` (node: `backscatter_mode_fallback`; default `identity`
records the beam uncorrected, `exclude` drops its backscatter and keeps its
depth; **for a mode-switching sonar `exclude` is the safe choice**: an
`identity` beam is raw intensity, 10 to 17 dB off the reference mode's level,
and it is averaged into the same cells as the table-corrected beams, so every
uncorrected mode puts its own step back into the mosaic) and
`--backscatter-mode-min-pings <N>` (node:
`backscatter_mode_min_pings`; default 0 keeps every entry, a floor treats a
rarer mode's entry as absent). The pass ends with a per-mode count of
resolved pings and every unresolved reason, per ping, and the beams of
resolved pings the table still could not correct, per mode and reason (counted
as they are handed to the estimator); the SonarInfo-declared TVG
state is compared with what the table recorded per mode (a mismatch is warned
once per mode and counted; a resolved entry is applied as is, and the warning
says so when the entry was not applied at all). The build fingerprint
records the correction (mode, curve/table SHA-256, fallback, floor) and the
gain-state declaration (reference state and canonical digest, #176). A table
that does not load is an error (`import_bag`) or a failed configure (node),
never a silent identity; `batch_regen_bag` refuses a table, since it reads no
SonarInfo (an incidence table, #173, is refused for a second reason). A table that loads but corrects NOTHING — not one ping resolved to
an entry, the usual causes being a wrong `--sonar-info-topic`, no SonarInfo in
the bags, or clouds without `frequency` — is loud too: `import_bag` prints an
error with the reason counts, still writes the store and the fingerprint but
with `kind` `table-unresolved` (so no staleness check takes it for a
table-corrected store), and exits 4. Exit 4 means a table was given and no
ping resolved a pulse mode; on a full run the store and its
`table-unresolved` fingerprint were still written. A run that failed (1) or
could not write the fingerprint (2) keeps its code. A `--level-plan-out`
preflight, which writes neither, exits 4 too, so `preflight && import` stops
on a wrong topic before the import starts. The live node warns at the first
unresolved cloud after each configure, with the count and the reasons so far,
at most once a minute while nothing has resolved; once clouds do resolve, an
unresolved one is the normal case (a rare mode, the ping floor) and each
reason is warned about once per configuration.

An unrecorded receiver-gain step is handled by a declaration, not by splitting
data: see *Gain-state declaration* below (`--backscatter-gain-declaration`,
node parameter `backscatter_gain_declaration`, derive `--gain-declaration`).

### Deriving a curve (`derive_angular_response.py`)

`ros2 run cube_bathymetry derive_angular_response.py` bins each beam's
intensity by `|rx_angle|` over one or more bags and writes the curve CSV that
`--backscatter-curve` (and the SonarInfo curve delivery) consumes. With
`--remove-tl` (tier-2, #87) each beam's two-way transmission loss
`40 log10(R) + 2 alpha R` is added back before binning, so the residual curve
transfers across depths, and alpha is written into the header for the
estimator to apply verbatim.

```bash
# fresh water (a lake): alpha from the full Francois-Garrison model at S = 0
derive_angular_response.py <bags...> -t <detections topic> -o curve.csv \
    --remove-tl --water-temp-c 24

# salt water: give the salinity too (pH defaults to 8.0)
derive_angular_response.py <bags...> -t <detections topic> -o curve.csv \
    --remove-tl --water-temp-c 15.5 --salinity 31

# or a path-averaged alpha worked out from the site's casts
derive_angular_response.py <bags...> -t <detections topic> -o curve.csv \
    --remove-tl --absorption-db-per-m 0.130

# only the pings inside a site box, from bags that also hold transit
derive_angular_response.py <bags...> -t <detections topic> -o curve.csv \
    --box 42.95 -70.65 43.00 -70.58 --remove-tl --water-temp-c 15.5 --salinity 31
```

**Choosing the absorption (#170).** alpha matters at multibeam frequencies: at
500 kHz fresh water at 24 C gives 0.049 dB/m, while the Isles of Shoals water
in August 2026 (about 31 psu, 11 to 20 C) gave 0.12 to 0.14 dB/m. Using the
freshwater value there under-compensates the two-way loss by about 3 dB at
20 m slant range, so the swath edges in deeper water render dark. Salinity is
the dominant term in salt water; temperature is second order.

- `--salinity` (psu, default 0 = fresh water), `--ph` (default 8.0, no effect
  in fresh water), `--water-temp-c` and `--depth-m` feed the full
  Francois-Garrison (1982) model: boric acid, MgSO4 and pure water. At
  salinity 0 it gives exactly the freshwater value earlier versions computed,
  so an existing freshwater invocation writes the same data rows. The
  frequency is the median per-ping `ping_info.frequency` (Hz); a median
  outside 1 kHz to 2 MHz stops the run, since it is a unit slip (a frequency
  stored in kHz) that would give a near-zero alpha.
- Take temperature and salinity from CTD or sound-speed casts at the site,
  not from the boat's surface temperature alone. In a stratified water column
  work out a path-averaged alpha over the depths surveyed and pass it with
  `--absorption-db-per-m`. The override needs `--remove-tl` and cannot be
  combined with `--salinity`, `--ph` or `--depth-m`; `--water-temp-c` is then
  optional and only recorded.
- Derive a curve for each site from that site's own bags, and use `--box` when
  those bags also cover transit or another site. A freshwater curve applied to
  a salt-water survey carries the wrong alpha in its header, and the estimator
  applies whatever alpha the header says.

**`--box LATMIN LONMIN LATMAX LONMAX`** (WGS84 degrees) keeps only pings whose
sensor position is inside the box. Positions come from the bags' own TF tree,
the way `import_bag` georeferences:

- All the bags on the command line are read as one time-ordered stream into
  one TF buffer, so split files work whether they are given together or in any
  order, and a `/tf_static` recorded only in the first split still applies to
  the rest. A bag that holds only TF (no detections topic) may be given beside
  the detections bags to position their pings; at least one bag must carry the
  detections topic. Without `--box` every bag must carry it.
- `/tf` and `/tf_static` from every namespace go into that one buffer. In a
  bag that records several vehicles their TF trees share it, so their frame
  names must not collide (`import_bag` has the same limitation).
- Each ping waits until every dynamic link of `earth -> ... -> <detections
  frame>` is 3 s past its stamp, so the transforms on both sides of it have
  been read for each link, and `earth -> <detections frame>` is then looked up
  exactly at the ping stamp, interpolated between them. A slow link (say
  `earth -> map` at 0.1 Hz beside a 10 Hz `map -> base_link`) holds the ping
  until its next transform arrives; `import_bag` waits only for the newest
  transform of any frame, so there a link slower than one transform every 3 s
  loses pings. A ping is released anyway once the newest transform of a link
  of its own chain is 57 s past it (that link is then about to drop it from
  the 60 s buffer), so every dynamic link must publish at least about once a
  minute; another frame whose clock runs ahead does not release it early. If
  every link of a chain stops publishing for good, its pings wait until the
  bags end and, because pings leave in stamp order, hold back later pings of
  other chains with them (one sonar topic means one chain, so this costs
  nothing in practice). A ping whose frame is not yet connected to `earth` waits only for
  the newest transform of any frame, as in `import_bag`. There is no
  fallback to the latest transform. Waiting pings leave in stamp order, so one
  ping with a bad future stamp does not hold back the rest. Pings still
  waiting when the bags end are looked up against what was read.
- The TF stream's progress is the newest accepted dynamic transform stamp, and
  never later than the time the bag recorded that transform plus its frame's
  clock offset, so a transform stamped further ahead of its recording time
  than its frame usually is does not release pings early. A frame's offset is
  the stamp minus the bag time of its first accepted transform, so a recorder
  whose clock lags or leads the publisher's (relayed topics, unsynchronised
  hosts) works as if the clocks agreed. Only a transform within 1 h of its
  bag time, either way, can set a frame's offset; one further off before the
  frame has an offset (a glitch, such as a stamp from a node whose clock was
  not set yet) is left out, and the offset is taken from the next transform
  within the bound. A publisher whose clock is more than 1 h off the
  recorder's (a relay recording in local time instead of UTC, a replay
  re-recorded without `--use-sim-time`) therefore never gets an offset: all
  its transforms are counted in the rejection warning and every ping on that
  chain drops. Fix the clocks or re-record; the script does not guess.
  Transforms tf2 would reject (NaN, zero quaternion, bad frame names, more
  than 60 s older than the newest of their frame), dynamic transforms with an
  unset (zero) stamp, those more than 1 h off their bag time before their
  frame has an offset, and transforms whose stamp jumps more than 60 s
  further ahead of the bag time than their frame's offset (which would push
  the real ones out of the buffer) are left out; a warning counts them
  instead of tf2 printing a line for each. A transform left out moves no
  frontier, so it costs no pings of another frame.
- The ECEF position of the sensor is converted to latitude/longitude.
- Pings waiting for the TF stream are held in memory, about 13 bytes per beam
  (7 KB for a 512-beam ping). Normally that is the last few seconds of pings,
  or the publishing interval of the slowest link in the chain (at most about
  a minute); the report prints the most that waited at once. A run whose bags have no
  `/tf` topic at all is refused before reading, since every ping would wait
  until the end.

The run prints how many pings were kept and how many were dropped, by reason:
outside the box, no earth transform for their frame, a stamp outside the
earth TF coverage (before the first earth transform, after the last, or in a
gap longer than the 60 s buffer), an unset (zero) header stamp, which tf2
would otherwise read as "the latest transform", or one more than 1 h ahead of
the TF stream (a clock glitch), or an earth transform that is
not a geocentric position (more than 50 km from the ellipsoid, such as a local
map frame named `earth`). A box with no pings in it is an error. A box
across the antimeridian is not supported.

Any run (with or without `--box`) whose nadir reference bin has fewer than 200
samples, or which has fewer than three bins with 200, prints a "thin curve"
warning and still writes the curve; cube_lab's self-calibration refuses such a
curve. With `--box` it usually means the box keeps too few pings.

A message that will not deserialize (a damaged bag) is skipped, and the run
ends with a warning counting the skipped messages per topic.

Give each bag once. The same bag given twice (however the path is spelled,
including a bag directory and a storage file inside it) is refused, since every
ping in it would be counted twice. Bags that only overlap in time (a re-cut of
part of a recording beside the original) are not detected: pings recorded in
both are counted once per bag, so leave the duplicate out.

The CSV is written to a temp file beside `-o` and renamed over it, so a failed
run leaves an existing curve untouched. A symlinked `-o` is written through to
its target (the link stays), and `-o /dev/stdout` or another device or pipe is
written directly. An existing writable file in a directory where no temp file
can be created (a read-only directory) is written in place, with a warning
that a failure part-way would leave it truncated; a new file there is refused
with an error naming the directory.

**Header provenance.** Every line above the CSV column row is a
`# key: value` comment. The loader (and the marine_tools SonarInfo mirror)
reads only `tl_removed` and `absorption_db_per_m` and ignores the rest:

| Key | Written | Meaning |
|---|---|---|
| `tl_removed` | always | `true` for a tier-2 curve |
| `absorption_db_per_m` | tier-2 | the alpha the estimator applies |
| `absorption_source` | tier-2 | `computed` (Francois-Garrison) or `override` |
| `water_temp_c` | tier-2, when known | temperature used or recorded |
| `salinity_psu`, `ph`, `depth_m`, `frequency_khz` | computed alpha | the model inputs (frequency = median per-ping `ping_info.frequency`) |
| `tl_model` | tier-2 | the TL formula |
| `box` | with `--box` | `LATMIN LONMIN LATMAX LONMAX` |
| `source_bags` | always | comma-separated basenames of the input bags |

A per-mode table (`--by-mode`, below) has its own header, after the
`# format: angular-response-table v1` line. The C++ table loader
(`backscatter_table.h`) reads the keys marked *read*; the rest are the
record of how the table was made:

| Key | Loader | Meaning |
|---|---|---|
| `reference_mode`, `reference_mode_source` | read (required) / record | the mode every offset is measured against, and whether it was requested or chosen |
| `range_ref_m`, `range_ref_source` | read (required, > 0) / record | R0 in metres, and how it was chosen |
| `range_node_spacing_decades` | read | range-term node spacing in `log10(R / R0)` |
| `range_angle_groups_deg` | read | every range-term group, `lo-hi` comma-separated; the loader creates each declared group per mode, an unfitted one as a zero term |
| `range_term_lookup`, `offset_meaning`, `empty_fields` | record | the apply rule, the offset's meaning and the empty-field cases, stated once more in the file |
| `angle_bin_width_deg`, `specular_exclusion_deg` | read | the angle binning and the specular band left out of the range fit; without `angle_bin_width_deg` a beam beyond the outermost written bin cannot be told from one inside it, so a table with more than one bin per mode loads with a warning |
| `key_spec` | record | where the mode-key spec and its shared vectors live |
| `adjacency_window_s`, `misfit_threshold_db`, `absorption` | record | the switch window, the misfit flag threshold, and that absorption is carried by the range term |
| `box`, `source_bags` | record / read (reports) | the `--box`, and the input bags |
| `mode_summary` | read (`pings=`, `beams=`) | one line per mode: counts, declared TVG, offset, anchoring, misfit; `pings=` is required (the ping floor reads it) and a mode has at most one |
| `range_term` | record | one line per mode and group: fitted with its node count and span, or the zero reason |

### Per-mode tables (`--by-mode`, #172)

A sonar that switches pulse modes (the Kongsberg M3 has five) produces
backscatter levels 10 to 17 dB apart between modes, and its own range gain
differs per mode. One `|angle|` curve cannot remove that. `--by-mode` derives a
table with one entry per pulse mode instead:

```bash
derive_angular_response.py <bags...> -t /bizzy/sensors/m3/detections \
    -o m3_mode_table.csv --by-mode --box 42.976 -70.628 43.002 -70.596 \
    --diagnostics-out m3_mode_table_diagnostics.json
```

**Iterating on the fit.** `--accumulation-cache <file>` writes the accumulated
per-mode statistics (a pickle) after the bag pass and, when the file already
exists, skips the bag pass and refits from it, so a 35-minute accumulation is
read in seconds while the fit settings (reference mode, R0, misfit threshold,
node spacing) are explored. The cache records what the accumulation depends
on and refuses to be reused with anything else: the bags by real path and
every bag file's size and mtime (a replaced bag or a same-named bag of another
campaign does not match), the topics, box, bin width, specular exclusion,
adjacency window (the switch events are accumulated with it) and angle edges,
plus the accumulation code version and cell grid. A cache hit reprints the
bag-pass reports (dropped pings, corrupt messages). A cache that cannot be
written is a warning, the table is still derived. It is a local cache for
this script on this host, not an interchange format: a pickle runs code when
loaded, so the script loads only a regular file owned by the current user that
nobody else can write, and refuses anything else.

**Applying the table.** Pass it where a curve goes:

```bash
import_bag -o store -d /bizzy/sensors/m3/detections --bs-store bs_store \
    --backscatter-correction empirical --backscatter-curve m3_mode_table.csv \
    --backscatter-mode-fallback exclude <bags...>
```

The C++ loader (`backscatter_table.h`) reads a table whole or refuses it, the
resolver (`backscatter_mode.h`) turns each ping's SonarInfo + frequency into
the mode key and a table entry, and the estimator corrects every beam of the
ping by that entry at record time (`Sounding::correction_idx`, see
*Backscatter fidelity* above for the fallback and floor settings). The
single-curve loader and the marine_tools SonarInfo mirror still read a table
as an empty curve (letter-first keys), so an older binary reports it as an
unparseable curve rather than reading rows out of it.

**Mode attribution.** Detections, `marine_interfaces/SonarInfo`
(`--sonar-info-topic`, default the detections topic's sibling `sonar_info`) and,
with `--box`, TF are read in one time-ordered pass over every bag. A ping uses
the latest SonarInfo whose stamp is at or before the ping stamp; a SonarInfo
recorded up to 1 s after the first ping it describes is still seen (with
`--box`, the TF guard gives more). Pings before the first SonarInfo get no mode
and are counted. The declared TVG state (`tvg_model`,
`tvg_absorption_db_per_km`) is recorded per mode, never used in the maths; a
mode seen under two states is written `MIXED` with a warning.

**Mode key** (the spec the C++ `canonicalModeKey` matches, vectors in
`test/data/mode_keys.json`): `<TYPE>_<pulse_us>us_<bw_Hz>Hz` per transmit
sector, sectors joined with `+`, then `_<freq_kHz>kHz` from the ping's own
`ping_info.frequency`, e.g. `FMU_1000us_24000Hz_500kHz`. TYPE is `CW`, `FMU`,
`FMD` from `tx_signal_types`, or `UNK` (also for an empty array: never assume
CW). Numbers are the float32 message values widened to double, rounded to 3
significant figures with C `%.2e` and written as plain decimals (`0.45us`,
`24000Hz`). A NaN, infinite, non-positive (tested before rounding) or missing
value is `?`. Keys always start with a letter, which is what keeps the old
loaders from parsing table rows. `SonarDetections` has no beam-to-sector map,
so a multi-sector ping gets one key; transmit power and receiver gain settings
are not in the key.

**Model.** Per mode, `L(theta, R) = A(theta) + r_g(log10(R / R0))`, R the
slant range `twtt * c / 2` and `g` the angle group `|theta|` falls in:

- `r_g`, the range term, is fitted per **angle group** of `|theta|`
  (`--range-angle-edges`, default `30,50`: groups 10-30, 30-50 and 50-90 deg,
  the first starting at the specular exclusion; `none` fits one term per mode;
  an edge snaps up to the next angle-bin boundary and the snapped bounds are
  what the table writes). One term per mode was not enough on the M3: the
  Appledore fit left 5-13 dB of range-dependent residual in the 10-30 deg beams
  while the pooled residual was under 1 dB, so the sonar's residual range
  dependence differs between inner and outer beams. A sonar whose range term
  is separable gets the same `r_g` in every group, within noise. Each `r_g` is
  fitted at nodes every quarter decade of `log10(R / R0)` and is linear between
  nodes, clamped beyond the end nodes; it is 0 at R0. It is measured, not
  modelled, so it carries whatever range gain the sonar applied, absorption
  included (no `--remove-tl`: that combination is refused). It is fitted
  jointly with one intercept per SIGNED 2-degree angle bin of the group,
  leaving out the specular band (`--specular-exclusion-deg`, default 10); every
  bin belongs to exactly one group, so the joint fit separates exactly into one
  fit per group. The node grid covers the group's populated ranges, but an END
  node carrying fewer beams than the larger of 200 and 0.1 % of the group's is
  trimmed, repeatedly: such a node describes the mode's rare excursions outside its
  operating range, typically junk detections, and on Appledore one of them
  held the 20 µs mode's R0 node (6e3 of 1e8 beams, 60 dB off) and anchored the
  whole term. Beams beyond the kept span do not shape the fit or the misfit;
  they are corrected with the clamped end value at apply time and enter the
  angular intercepts `A` the same way, and their count is written per group
  (`out_of_span`). `r_g` is 0 at R0 when R0 lies
  inside the span, else at the nearest end node. The node spacing is
  `--range-node-spacing-decades` (default 0.25; the misfit bins are half of
  it). Finer nodes follow finer structure at the cost of support per node; on
  Appledore eighth-decade nodes did not lower the misfit, because what remains
  there is step-like (see the diagnostics), so the default stays a quarter
  decade. On a flat bottom angle and range are confounded
  (R = h / cos(theta)), so only depth change within an angle bin identifies
  `r_g`; signed bins keep a cross-track slope (shorter range with smaller
  incidence on the up-slope side) out of it. A group with under 200
  non-specular samples, or whose pooled within-bin spread of log10 R is under
  0.03 decade, gets no range term (zero) and the reason is written per group.
- `A`, per `|angle|` bin including the specular bins, is the bin mean of
  `L - r_g` with the bin's own group's term (specular bins use the first
  group's), the mode's level at R0, with its sample variance and n. R0 is the
  reference mode's median slant range unless `--range-ref-m` sets it. A mode
  whose ranges never reach R0 has each `r_g` anchored at that group's nearest
  node, so the between-group anchor differences sit in `A` (and in
  `db_relative_to_nadir`) and the between-mode difference in the offset; the
  correction stays consistent, but such a mode's angle curve is not a pure
  angular response.
- **Offset.** At every mode switch the non-specular beams of the old mode's
  pings within `--adjacency-window-s` (default 2 s) before the switch and of the
  new mode's pings within it after, each corrected by its own mode's
  `db_relative_to_nadir` and range term, give one difference: the level the
  new mode reads above the old one on their nadir-referred, R0-referred scale.
  A gap wider than the window discards the switch.
  Per mode pair the mean and standard error are taken (pairs with fewer than 3
  switches are not used), then chained to `--reference-mode` (default
  `FMU_1000us_24000Hz_500kHz`, the M3's 1 ms / 24 kHz FM-up mode) by weighted
  least squares. A mode with no switch path to the reference is written
  `offset_anchored=false` and no offset (empty columns; the table must not be
  applied to it). When the reference mode is absent the
  most-sampled mode is used and the run warns that the offsets are not
  comparable with tables from other campaigns.
- **Known bias.** The switch happens because the depth changed, so the
  shallower mode always sees the shallower patch of seabed. Where the seabed
  type follows depth (rocky highs), that does not cancel. Errors in `r` also
  enter through the range difference between the two sides. The run reports
  the offset from up-switches and from down-switches separately and warns when
  they differ by more than 1 dB and 3 standard errors.

**Diagnostics** (stdout, and all of it in `--diagnostics-out` JSON): per mode
the pings, beams, median range, offset and its SE, the range-term nodes per
group, and the misfit: the mean residual after the fit per eighth-decade bin of
`log10(R / R0)`, pooled, per range-term angle group and per **half** group,
over bins holding at least 200 beams and at least 0.1 % of the group's fitted
beams (a 20 dB residual on 0.001 % of the beams is noise, not structure). The
halves matter: the per-bin intercepts
make a group's pooled residual near zero even when its inner and outer bins
still differ in range dependence, so a group is split in two to show that.
A mode whose largest binned residual exceeds `--misfit-threshold-db` (default
1.5) is flagged: the model leaves structure there (a step inside a quarter
decade, or a range dependence that still changes with angle inside a group;
narrower groups via `--range-angle-edges` are the remedy for the latter). The
same cells fitted with one scalar slope per decade per group are reported
beside it for comparison. Per mode pair: switch counts by direction,
means, SEs and their agreement, and the switches discarded (gap, no beams, out
of order).

**Table format** `angular-response-table v1`: one CSV, first line
`# format: angular-response-table v1`, then `# key: value` comments (reference
mode and its source, `range_ref_m` and its source, node spacing, angle bin
width, specular exclusion, window, misfit threshold, absorption handling, box,
source bags, and one `mode_summary` and `range_term` line per mode), then the
column line and rows (below). The C++ side treats any file whose first
non-blank line (a UTF-8 byte-order mark ignored) starts with
`# format: angular-response-table` as a table, and loads only `v1`: another
version is an error, never handed to the single-curve loader as an empty
curve. Then:

```
mode,term,x,angle_lo_deg,angle_hi_deg,value_db,n,var_db2,db_relative_to_nadir,se_db,offset_db_vs_ref,offset_se_db,offset_anchored,declared_tvg_model,declared_tvg_absorption_db_per_km
```

| `term` | `x` | `angle_lo_deg`, `angle_hi_deg` | `value_db` | other columns |
|---|---|---|---|---|
| `angle` | absolute angle bin centre, deg | empty | `A`, dB at R0 | `n`, `var_db2` (sample variance, empty when n < 2), `db_relative_to_nadir` (`A` minus the nadir-most bin), `se_db` |
| `range` | node, `log10(R / R0)` | the group's `|angle|` bounds, deg | `r_g`, dB | `n` (node support), `se_db` |

Columns that do not apply to a row are empty. The last five columns are per mode
and repeat on every row of it. The header carries the groups once
(`# range_angle_groups_deg: 10-30,30-50,50-90`), one `# range_term:` line per
mode AND group (fitted with its node count, or the zero reason), the lookup
rule (`# range_term_lookup:`) and what the offset means (`# offset_meaning:`).

**Applying it** (what the C++ loader, `backscatter_table.h`, implements;
stated here so the format is the contract): a
beam of mode `m` at `|angle|` and slant range R uses the `range` rows of `m`
whose `angle_lo_deg <= |angle| < angle_hi_deg`, interpolated linearly in
`log10(R / R0)` between nodes and clamped beyond the end nodes; below the first
`angle_lo_deg` (the specular band) it uses the first group; a mode or group
with no `range` rows has a zero term. The groups are the ones
`# range_angle_groups_deg` declares, not the ones that happen to have rows: the
writer omits the rows of a group it did not fit, so the C++ loader creates
every declared group for every mode (an unfitted one as a zero term), and the
specular band takes the first DECLARED group. Only a table without that header
line falls back to the groups its rows name. The corrected value is
`raw - db_relative_to_nadir - r_g - offset_db_vs_ref`, which puts every mode on
the reference mode's nadir level at R0. The `var_db2` column was written so
a beam could be weighted by `1 / var_db2` of its angle bin; the estimator does
NOT apply that weight yet (every corrected beam enters the cell's Welford
mean with weight 1, see the ADR-0007 per-mode addendum, "Not done here") and
uses the column only to tell an unweighable bin. The cases the loader must handle are all
written as EMPTY fields rather than plausible numbers: a mode with
`offset_anchored=false` has no measured offset (both offset columns empty) and
**must not be corrected by this table** (it is the fallback policy's case, or a
loud failure, never a zero offset); an angle bin whose `var_db2` is empty
(`n < 2`, or a variance under 0.0005 dB² that would print as 0.000) cannot be
weighted, so a beam in it is uncorrectable in the same way, and a loader never
divides by a zero variance; `se_db` is empty wherever it is not finite, on
angle and range rows alike; columns that do not apply to a row are empty; and
`declared_tvg_absorption_db_per_km` is `nan` for a `MIXED` or undeclared
state (the only `nan` the table writes). `x` is written with 10 significant digits, so any
bin width or node spacing round-trips; a loader matches nodes by value and
angle bins by centre, never by re-deriving them from the header. The header
states these rules once more (`# empty_fields:`, `# offset_meaning:`).

**Decisions carried in the format (2026-11-02).** Rare modes keep their table
entries however few pings they have (on Appledore the 10 ms and 5 ms FM modes
had 530 and 169 pings against hundreds of thousands); their `n`, `se_db` and
`offset_se_db` are the quality record, and what the estimator does with a
ping whose mode has no entry at all is its fallback policy
(`--backscatter-mode-fallback`, and `--backscatter-mode-min-pings` to treat a
thin entry as absent), not a derive-time cut. The variance column stays
although on the M3 it is nearly flat (105-145 dB^2, a 10-12 dB per-beam
scatter in every bin of every main mode), because a sonar whose scatter does
vary with angle needs the weights, and the format must not change when one
turns up; the estimator applying them is the follow-up named in the ADR-0007
addendum.

### Gain-state declaration (`--backscatter-gain-declaration`, #176)

A sonar's receiver gain can step without the sonar saying so. On Appledore the
M3 stepped to a level 23 dB lower between 2026-08-26T20:17:30Z and the end of
2026-08-28, uniformly over its modes (measured from 528 overlapping 10 m cells:
CW 20/50 us +23.0 dB, 1 ms FM +22.7 dB, within the quoted spread). `SonarInfo`
carries no gain, so neither the mode table (#172) nor anything else in the
pipeline can see it; a table derived across the step is fitted over two gain
states, and every import across it puts a 23 dB seam in the mosaic.
Source-side capture is rolker/marine_tools#97 (not built here). Until then the
operator **declares** the steps.

**What is declared.** A reference gain state (a free label, `pre_step`) and the
deviations from it, as half-open UTC intervals `[start, end)` with an additive
dB offset: the value **ADDED to the reported level to reach the reference
state**. A segment where the sonar read 23 dB low is therefore `+23.0`
(reported 40 dB becomes 63 dB), and a ping in no segment is AT the reference,
offset zero, not unknown. Every run prints how many pings fell in each segment
and how many fell in none, so a mistyped stamp shows as a wrong count (and a
segment no ping fell in is warned about).

```
# format: gain-state-declaration v1
# reference_state: pre_step
# sonar: <free text, optional, not hashed>
# sign: offset_db is ADDED to the reported level to reach the reference state
segment,start_utc,end_utc,offset_db,provenance,provenance_note
gain_step,2026-01-02T03:04:05Z,2026-01-03T00:00:00Z,23.0,measured,<how the offset was obtained>
```

Each rule below is a rejecting load error that names the file, the line and
the reason; the declaration is read whole or not at all:

- `# format:` is the first non-blank line and the version is exactly `v1`;
  `# reference_state:` appears once, non-empty, `[A-Za-z0-9_.-]+`. A second
  `# format:` or `# reference_state:` line anywhere after the column line is
  refused too (it would otherwise read as a comment and a conflicting label
  would load); any other comment after the column line is fine.
- Timestamps are `YYYY-MM-DDTHH:MM:SS[.fff...]Z`, UTC only (a numeric offset
  or a missing `Z` is refused), to nanoseconds. `end_utc` is explicit and
  exclusive, so "the end of 2026-08-28" is written `2026-08-29T00:00:00Z`;
  `start_utc` is before `end_utc`.
- Segments are given in any order but must not overlap (`a.end > b.start`);
  touching (`a.end == b.start`) is fine and gaps mean the reference state.
- `offset_db` is a plain decimal (`[+-]digits[.digits][e[+-]digits]`: no hex, no
  `inf`/`nan`, no separators; a literal that overflows, underflows or is
  subnormal is refused), finite, and at most 60 dB in magnitude (a typo guard).
  Both loaders parse and format locale-independently, and the canonical form
  writes it `%.6f` with `-0.000000` as `0.000000`. **The offset the tools
  apply is that same 6-decimal value**, not the unrounded literal, so
  `0.0000004` and `-0` apply as `0` exactly as they hash; `0.0`
  is allowed, an explicit "reference here". Segment ids are unique,
  `[A-Za-z0-9_.-]+`.
- `provenance` is one of `settings_file`, `measured`, `operator_reported` and
  `provenance_note` is non-empty, on every segment: how the number was
  obtained is not optional.
- No quoting: a field may not contain a comma, a quote or a newline. At most
  64 KiB, a regular file.
- Zero segments is legal (it declares only the reference state) and loads with
  a warning.

The declaration is **campaign configuration**: this repository ships the
schema, the loaders and a test fixture (`test/data/gain_declaration_v1.csv`),
never a campaign's file. The Appledore file belongs with the campaign or
platform metadata.

**What it does.** The offset is added to the raw intensity of every ping in a
segment, before the mode table or any curve, whatever the ping's pulse mode and
whether or not a table, a curve or a resolved mode exists
(`--backscatter-correction none` is shifted too; an `exclude`d ping stays excluded; a NaN
intensity stays NaN). It is a receiver calibration, independent of the mode
table, and it is baked into `Sounding::intensity` before the recon spill and
the bucket write, so nothing downstream applies it twice and no persisted
record format changes. Four consumers read it:

| Tool | Option | Notes |
|---|---|---|
| `import_bag` | `--backscatter-gain-declaration <file>` | loaded before any bag is read; the per-segment counts print after the pass; recorded in the build fingerprint |
| `batch_regen_bag` | `--backscatter-gain-declaration <file>` | same shift at the same point, so a regen never rebuilds tiles uncorrected inside a corrected store; bit-exact with `import_bag` on the `none` and single-curve paths. It still refuses a per-mode table (no SonarInfo source), so **table + declaration parity with `import_bag` is not available** until it reads SonarInfo |
| `cube_bathymetry_node` | parameter `backscatter_gain_declaration` (string, default empty) | read at `configure` only: a mid-run edit would split one store across two declarations undetected, so reconfigure is the explicit act and a runtime `ros2 param set` while configured is rejected (clean the node up, set it, configure again). The curve or table the node applies (`backscatter_curve_file`, a single curve or a per-mode table) is checked against it at configure exactly as `import_bag` does: a mismatch, a pre-#176 file with a declaration, a file fitted under a declaration with none set, a per-mode table handed as the declaration, or a declaration handed as `backscatter_curve_file` fails the configure; the check is skipped under `backscatter_angle_correction=none`, where no curve is applied. A curve that arrives by `SonarInfo` (no explicit file, any correcting mode) records no gain state, so it is only **warned** about, never refused. A failed configure leaves no table, resolver or declaration behind. It survives `~/reset`, and its counts are logged at cleanup. A load error fails the configure. The live node writes no fingerprint, so a node resuming from a store built under another declaration is **not** detected |
| `derive_angular_response.py` | `--gain-declaration <file>` (single curve and `--by-mode`) | each ping's offset is added to its intensities before binning, so one curve or table comes out in the reference state from data on both sides of the step |

**The per-segment counts are per-tool diagnostics, each counting the pings that
tool applied the shift to.** `import_bag` and `batch_regen_bag` count pings that
reached the shift after georeferencing (a ping with no earth transform is
dropped first), the node counts non-empty clouds, and the derive tool counts the
pings it used: with `--box` a ping outside the box is not counted, so a segment
that covers only transit reads 0 pings there, and the derive tool says that
instead of calling the stamps wrong. The derive tool also warns about a segment
whose pings fed no beam into the fit (no `SonarInfo`, or no usable beams there),
which would otherwise read as healthy because its ping count is above zero. The `0 pings` warning is therefore a
prompt to look, decisive only for a run over the whole bag.

**A curve or table must be fitted under the declaration it is applied with.**
A curve fitted in the reference state and applied to un-shifted post-step pings
is wrong by the step, and one fitted across the step is invalid. The derive
tool therefore writes `# gain_reference_state:` and `# gain_declaration_sha256:`
(plus `# gain_declaration_source:`, a per-segment summary and the undeclared
ping count) into the per-mode table and the single-curve CSV when it is given a
declaration. `import_bag` and `batch_regen` refuse, before any message is read, a
curve or table whose recorded digest or reference state differs from the
declaration supplied, one that records none while a declaration is supplied,
and one that records a declaration while none is supplied. The record is both
lines or neither, each once and with a value: a file with one of
`# gain_declaration_sha256:` / `# gain_reference_state:` without the other, an
empty one, or a repeated one is refused by the curve and table loaders, and
`import_bag`, `batch_regen_bag` (when it applies the curve) and the node fail
with an error naming the file and the reason, never degrading to an uncorrected
run (the plain missing or unparseable curve file still only warns). A declaration handed to
`--backscatter-curve` (and the converse) is refused naming the flag. Files written before
#176 carry no keys, so with a declaration they are refused and with none they
load as before. The `auto` curve (`SonarInfo`-delivered, `import_bag`) has no
header: a declaration with `auto` prints a loud warning that the curve's gain
state is unknown (the node warns the same for every correcting mode that has no
explicit curve file). **Per-mode tables derived across a step (candidate D inputs)
must be re-derived with `--gain-declaration`.** A season that never crossed a
step re-derives with, or imports with, a zero-segment declaration; that still
changes the fingerprint through the reference label, which is intended: that
store is in a named reference state.

**The digest is of a canonical form**, not of the file bytes: the format
version, the reference state, and each segment's start and end (integer
nanoseconds) and `offset_db` (`%.6f`) in sorted order. Ids, provenance, notes,
`# sonar:`, comments, whitespace and field order are not in it, so rewording a
note does not make every store and table stale; anything that changes the
correction does. Both loaders compute it, and `test/data/gain_declaration_vectors.json`
pins the timestamp parse, the canonical text, the digest and the
rejected files for both.

**The fingerprint.** `build_fingerprint.json` is now schema 3 and carries
`"gain_declaration": {"reference_state", "sha256", "source"}` or `null`
(ADR-0003 addendum). Every store built before #176 therefore reads stale. A
declaration against none, or a different reference state or digest, is stale;
`source` is informational. `batch_regen_bag` writes no fingerprint, but checks
the one in the `-o` store (not `--reference-store`, which only seeds the
predicted depth surface and carries no backscatter):

| Declaration given | `-o` fingerprint | Outcome |
|---|---|---|
| yes | same reference state and digest | proceed |
| yes | different | refuse, both values named |
| yes | `gain_declaration: null` | refuse (the store was built uncorrected) |
| yes | older schema | refuse (its gain state is unknowable) |
| yes | no fingerprint file | proceed, with a warning (nothing to compare) |
| no | records a declaration | refuse (would rebuild tiles uncorrected inside a corrected store) |
| no | `null`, older schema, or no file | proceed |

A fingerprint that exists but cannot be read is refused either way.

Re-importing Appledore with the new tooling is an operator step after the
merge: write the declaration (campaign configuration), re-derive the per-mode
table with `--gain-declaration`, and re-run `import_bag` with both.

### Slope-aware incidence correction (`--backscatter-angle-basis incidence`, #173)

Everything above corrects a beam by the sonar-frame receive angle `|rx_angle|`.
On a sloping seabed the angle the seabed sees, the incidence against its local
normal, differs from that by up to the slope, so an upslope and a downslope pass
over the same ground come out at different levels. The slope run puts the
correction on the incidence angle. It makes the slope term measurable; it does
not claim that slope explains any particular artefact in a mosaic.

**Two layers, never mixed.** The ordinary import is unchanged and always exists:
it writes the depths and the beam-angle backscatter layer (corrected for
everything except slope). The slope run is a separate run that re-reads the
bags, takes the slope from the finished depth store and publishes only a
slope-corrected backscatter store of its own. It writes no depths, and it can be
re-run on its own. (Decisions 12 to 14 of the work plan; ADR-0007 incidence
addendum.)

```bash
# 1. the ordinary import: depths and the beam-angle layer, as always
import_bag -o depth_store --bs-store beam_bs -d <detections_topic> <bag> [<bag> ...]
# 2. the slope run: a separate backscatter store, slopes read from depth_store
import_bag --backscatter-angle-basis incidence --slope-surface depth_store \
  --bs-store slope_bs --backscatter-correction empirical \
  --backscatter-curve incidence_table.csv -d <detections_topic> <bag> [<bag> ...]
```

| Flag | Meaning |
|---|---|
| `--backscatter-angle-basis beam\|incidence` | The angle the correction is indexed by. Default `beam`: every output is exactly what it was before #173. `incidence` is the slope run |
| `--slope-surface <bathy store>` | The finished depth store the slopes are read from: its `processed` layer, and `draft`, each if it holds at least one tile. Never `reference`, `chart` or `overviews/`. Required with `incidence`, refused without it. A mistyped path, or a store with no tiles, is an error before any bag is read |
| `--slope-baseline-deg <deg>` | The angle the differencing baseline subtends at the sonar, in (0, 30]; default 5. **Provisional**: the default has not been measured on real data |
| `--bs-store <dir>` | Required with `incidence`: the one thing a slope run publishes |
| `--beam-ledger-out <file>` | Write the incidence each beam was given to this file (see *Fitting an incidence table*). Slope runs only; made atomically and only by a run that publishes; an unwritable path is refused before any bag is read |
| `--scratch-dir <dir>` | For a slope run, the directory its unique scratch directory is made in (default: the parent of `--bs-store`). Allowed without `--depth-adaptive` only here |

A slope run refuses `-o` (it writes no depths), `--depth-adaptive` (it is
fixed-level, like the ordinary import it follows) and `-l` (a ping limit would
publish tiles built from incomplete contributors), and `--slope-baseline-deg`
outside (0, 30]. `--slope-surface` and `--slope-baseline-deg` without
`--backscatter-angle-basis incidence` are refused too. Two bags with the same
directory name, or one bag given twice, are refused (contributor identity is the
name).

**The angle.** `incidence = acos(dot(-beam, normal))`. The beam is the unit
vector from the sensor to the touchdown in the local east-north-up frame, a
straight ray (the projector traces no refraction), built from the same offset
the georeferencing computes, so it carries the vessel attitude and the sonar
mounting. The normal is the seabed normal at the touchdown from
`marine_backscatter::seabed::seabedNormal` over the `--slope-surface` store
(central differences; only height differences enter, so a datum offset cancels),
or the vertical where the surface has no usable stencil. A beam stamped with the
vertical normal carries the earth-frame angle from vertical, which includes the
vessel's attitude. It is counted per reason (missing cell, incomplete stencil at a
survey edge, a layer or level seam inside the stencil, ...), and is never
reported as slope-corrected. An incidence at or beyond 90 deg (the back of a
slope) is stamped as it is and goes to the table's "at or beyond 90 deg"
fallback; it is counted under its own line.

**The baseline** is an angle, so it grows with range: the full baseline is
`slant range x --slope-baseline-deg`, the probes sit at plus and minus half of it,
and the module floors that half at one native cell of the surface. The pass
report gives the percentiles of the full baseline actually used, the fraction of
beams at the floor, and a histogram of the surface slope in degrees. In shallow
water the floor decides: on a 0.9 m grid the floor, 1.8 m across, is about 10 deg
at 10 m of range, so there a finer depth level improves the slope and a wider
angle does not.

**The correction** is `none` (`--backscatter-correction none`), or a per-mode
**incidence table**. An incidence table has its own first line,
`# format: angular-response-table v2`, plus three records, each required exactly
once: `# angle_basis: incidence`, `# slope_baseline_deg: <deg>` (in (0, 30]) and
`# slope_layers: <layers>`. Everything else is the v1 table. A binary built
before #173 refuses it (it does not know the format line) instead of applying it
to the beam angle; a v1 table may not carry the records. A table is only valid on
the basis it was fitted on, in both directions: `import_bag` refuses an
incidence table on a beam run and a beam table on an incidence run, naming the
table and the basis. `batch_regen_bag` refuses every per-mode table (it reads no
SonarInfo), an incidence one for a second reason; the live node refuses an
incidence table at `configure` and has no incidence mode. The legacy single
curve has no incidence form, and a curve delivered by SonarInfo is a beam-angle
curve: both are refused on an incidence run, including under the default
`--backscatter-correction auto` (pass `none` or a table). A table whose recorded slope
baseline or layers differ from the run's is refused (a table fitted on another
baseline is a different angle, and a store holds one set of inputs).

**Order.** For each ping the beams are georeferenced, shifted by the gain
declaration if there is one, stamped with their incidence, and only then
counted against the table, so "at or beyond 90 deg", "beyond the outermost bin"
and the correctable counts describe the angle that is applied (a test fails if
the stamping moves after the accounting). Exit 4 (a table was given and no ping
resolved a pulse mode) is taken from the resolver report.

**What a slope run leaves, and how it is published.** The run estimates in
memory into a fresh scratch depth store and a fresh scratch backscatter store
inside one scratch directory (`slope-run-XXXXXX`, unique to the run, removed on
every exit path; the per-tile intensity spill lands there too). Fresh stores mean
no warm start from any earlier tile. The in-memory depth exists only to
attribute beams to hypotheses; the depths are the ordinary import's and are not
compared (the two estimates can differ slightly where the ordinary run
warm-started from earlier tiles). Nothing reaches `--bs-store` after a fatal read
or I/O error, a failed finalize, a refusal, or exit 4. The scratch directories of
a run that was killed are named at the start of the next run and can be deleted;
they never block it.

Every run that writes a backscatter store (an ordinary `import_bag`,
`batch_regen_bag`, a slope run) takes a non-blocking exclusive lock on
`<bs-store>/.slope-run.lock` for its whole life, before it looks for
`derived_tiles.json`, so a slope run and a beam run cannot start on the same
empty store: the second is refused at once. Two beam runs into one store are
serialized the same way (the second is refused), and a `batch_regen_bag` dry
run (`--index-db`) takes no lock. The reference-store digest is taken when the
run starts and is not re-checked at the end.

`--bs-store` must be empty or already a slope-run store; a beam-angle backscatter
store is refused, and so is the reverse: an ordinary `import_bag` and
`batch_regen_bag` refuse a store that holds `derived_tiles.json`. The store
carries `derived_tiles.json` instead of a `build_fingerprint.json` (ADR-0003
amendment note): the run writes no fingerprint, and the fingerprint of an
ordinary run is unchanged byte for byte.

`derived_tiles.json` records what the slope-corrected layer was derived from, so
that it can be told stale (a tool that compares it with the present depth store
is later work). The slope-corrected layer is a derived product regenerated per
tile:

- **Store-level `inputs`**, the same for every tile: the angle basis, the baseline
  angle, the surface layers, the correction (`none` or `table:<sha256 of the
  table>`), the gain declaration's digest and reference state, the table fallback and
  ping floor, `--iho-order`, the capture spacing scale, the identity of the `--reference-store`
  prior (`sha256:` of the sorted content hashes of its `reference/` and `chart/`
  tiles, so it does not depend on where the store lives; empty without one),
  and the store level. A run whose inputs differ is refused before any bag is read, naming the
  first difference: one store holds one correction. A new table means a new
  store directory, or deleting the old one. `registry.json` is installed by the
  first publish only; later runs leave it as it is.
- **Per tile**: the contributing bags (directory name and the SHA-256 of the
  bag's `metadata.yaml`, so a copy of a bag on another disk is the same bag and
  two different bags of one name are told apart), the content SHA-256 of every
  depth tile, at any level, in the listed surface layers whose extent intersects
  the tile grown by `stencil_margin_m`, that margin (the largest half-baseline
  the run used, plus the largest sounding influence radius, plus twice the
  coarsest surface cell), the number of pings the run dropped for want of an earth
  transform (`dropped_georef_pings`, run-wide; an ordinary import tolerates such
  pings too, this makes the count visible later), the time written and the code
  version. The surface tiles are hashed before the run reads them and re-hashed
  just before the publish: a tile that changed during the run fails the run
  before the commit point.
- A slope run always rebuilds every tile it touches. It **refuses to rebuild a
  tile whose recorded contributors are not all among the bags it was given**, at
  the first batch that reaches the tile and before anything is published, naming
  the tile and the missing bags. A run that adds a bag succeeds when it is given
  all the recorded ones. A bag is attributed to every tile its batch can reach (the
  bounding box of the soundings grown by their influence radius), so at tile
  edges this can over-attribute, which costs at most an extra refusal and never a
  missed contributor.
- A tile the run reached but left with no cells is deleted from the store and its
  entry dropped, since its old content is stale.

The publish is crash-safe and takes an exclusive `flock` on
`<bs-store>/.slope-run.lock` for the whole run (a second run is refused at once,
not queued). It copies the tiles to `<bs-store>/survey/.incoming-<run>/` and
fsyncs them, writes the new manifest as `derived_tiles.json.pending` (**its
existence is the commit point**), renames the tiles over their final names and
deletes the stale ones, then renames the manifest into place. The next slope
run, before anything else, completes a publish that had committed from the
pending manifest (no bags needed) or deletes the incoming directory of one that
had not, and says which.

**Exit codes of a slope run.** 0: published. 1: refused or failed; nothing was
published (this includes a run in which no cell had finite backscatter, and a
run in which a tile reload, a seed or an intensity-spill restore failed, since
some tile would then hold a partial population). 4: a table was given and
no ping resolved a pulse mode; nothing was published. A bad request exits through
`usage()`.

**Cost.** The sampler is the expensive part: one normal is five height lookups.
`test_slope_incidence` measures it over a 2 x 2 tile processed store through
`BathyDem`: about 32 us per beam on the development workstation with another
build running (24 % of baselines at the floor), so on the order of half an hour
per 60 million beams. Measure on your own data before a long run.

**Fitting an incidence table (`--beam-ledger-out`, `derive_angular_response.py`).**
A table is fitted on exactly the angles the importer applies, never on angles
recomputed elsewhere. Run a slope run with `--backscatter-correction none` and
`--beam-ledger-out ledger.bin`; it writes, atomically and only when it publishes,
a binary file (format in `beam_ledger.h`, little-endian): a JSON header with the
run's store inputs and the identity of each bag, then per ping its stamp and bag
and, for each beam that survived the projector's range gate, the beam's index in
the ping's detection arrays, its incidence in 0.01 deg (`-32768` = none) and how
the angle was obtained (`0` the seabed normal; `1` to `6` the vertical, by
marine_backscatter's fallback reason; `7` no beam vector; `8` invalid angle).
Then:

```bash
derive_angular_response.py <bag> ... -t <topic> -o table_incidence.csv --by-mode \
  --angle-basis incidence --beam-ledger ledger.bin[,other_ledger.bin]
```

| Flag | Meaning |
|---|---|
| `--angle-basis beam\|incidence` | `beam` (default) is the tool as it was. `incidence` bins by the ledger's angle, keeping the sign of `rx_angles` as the port/starboard side, and writes `# format: angular-response-table v2` with `# angle_basis`, `# slope_baseline_deg`, `# slope_layers` (from the ledger) and `# angle_source` (the ledgers' SHA-256). Needs `--by-mode` and `--beam-ledger`; refused with `--accumulation-cache` |
| `--beam-ledger FILE[,FILE...]` | The ledger(s) covering the bags given. Several must agree on baseline, layers and level |

A beam absent from the ledger, and a beam the ledger marks as having no seabed
surface (the importer gave it the vertical angle, which is not slope-corrected), is
left out of the fit and counted; a ping absent from the ledger is dropped and
counted. The report gives the beams with a surface, those without, and the mean
incidence minus `|rx_angle|` per bin. The tool refuses a ledger that does not cover
every bag given, a bag whose `metadata.yaml` hash differs from the ledger's, and a
ledger made under another gain declaration than `--gain-declaration` (or with one
when none is given).

**Limits.** The surface-tile extent test does not wrap at the antimeridian
(longitude +-180), so a site there would miss depth tiles on the other side in
`depth_tiles`. A refusal for missing contributors names the bags of the
conservative reach of each batch, so near a tile edge it can name a bag that
contributed no cell. The default baseline angle is provisional, and
the default angle basis stays `beam` until an upslope and downslope comparison on
real data shows the correction helps.

### Recipe: from bags to a backscatter map

The whole chain, in order. Every flag below is one the tools take (see the sections
above and each tool's `-h`); paths and the box are placeholders. `$BAGS` stands for
the detections bag directories, `$TOPIC` for the SonarDetections topic. Use a fresh
output directory for every import: importing again over the tiles of an earlier
import double-counts their soundings.

```bash
# 0. If the sonar's receiver gain changed without a record, write the gain-state
#    declaration (see "Gain-state declaration") and pass it to every derive and import
#    below with the same file.
GAIN="--backscatter-gain-declaration gain.csv"          # leave out if there is none

# 1. Depths, and the uncorrected backscatter. The depth store is the surface the slope
#    run reads, so it is made first and left alone afterwards.
import_bag -o depths --bs-store raw_bs -d $TOPIC --backscatter-correction none $GAIN $BAGS

# 2. Fit the sonar-frame (beam angle) table, one entry per pulse mode.
derive_angular_response.py $BAGS -t $TOPIC -o table_beam.csv --by-mode \
  --gain-declaration gain.csv --box LATMIN LONMIN LATMAX LONMAX

# 3. The beam-angle map layer: the same bags again, corrected by that table.
import_bag -o depths_beam --bs-store beam_bs -d $TOPIC --backscatter-correction empirical \
  --backscatter-curve table_beam.csv --backscatter-mode-fallback exclude $GAIN $BAGS

# 4. The slope run without a correction, writing the beam ledger (the incidence each
#    beam was given). It publishes a throwaway backscatter store.
import_bag --backscatter-angle-basis incidence --slope-surface depths \
  --bs-store ledger_bs --backscatter-correction none --beam-ledger-out ledger.bin \
  -d $TOPIC $GAIN $BAGS

# 5. Fit the incidence table on exactly those angles.
derive_angular_response.py $BAGS -t $TOPIC -o table_incidence.csv --by-mode \
  --angle-basis incidence --beam-ledger ledger.bin --gain-declaration gain.csv \
  --box LATMIN LONMIN LATMAX LONMAX

# 6. The slope-corrected map layer: a slope run with that table, into its own store.
import_bag --backscatter-angle-basis incidence --slope-surface depths \
  --bs-store slope_bs --backscatter-correction empirical \
  --backscatter-curve table_incidence.csv --backscatter-mode-fallback exclude \
  -d $TOPIC $GAIN $BAGS

# 7. One GeoTIFF per layer (marine_tiled_raster_store, unh_marine_autonomy). The layer
#    directory is <store>/survey; --box is LATMIN LONMIN LATMAX LONMAX in degrees.
ros2 run marine_tiled_raster_store export_geotiff beam_bs/survey \
  --box LATMIN LONMIN LATMAX LONMAX -o beam_angle.tif
ros2 run marine_tiled_raster_store export_geotiff slope_bs/survey \
  --box LATMIN LONMIN LATMAX LONMAX -o slope_corrected.tif
```

Notes, each from the tool that states it:

- `--box` on `derive_angular_response.py` keeps the pings inside the box (it needs the
  vehicle's `/tf` in the bags); the box is recorded in the table. Leave it out to fit on
  every ping. A bag set that crosses a gain step is fitted per declaration, not split.
- `--angle-basis incidence` needs `--by-mode` and a ledger made from the same bags (name
  and `metadata.yaml` hash) under the same gain declaration; otherwise the tool refuses.
  The incidence table records the slope baseline and layers of the ledger, and
  `import_bag` refuses it on a run whose `--slope-baseline-deg` or surface layers differ.
- The slope run's `--bs-store` holds one correction: step 4 and step 6 use different
  stores for that reason, and a new table needs a new store directory.
- `export_geotiff` mosaics one level (default: the finest level holding a native tile in
  the box) into a north-up EPSG:4326 Float32 GeoTIFF that keeps the tile's bands (a
  backscatter tile is mean, standard error and sample sd, band 1 the mean), reads the store
  and never writes into it, and refuses a box larger than `--max-pixels` (default
  250,000,000 per band). It exits 0 when written, 1 when refused or failed, 2 on a usage
  error. Its options are in the marine_tiled_raster_store README, "Whole-area GeoTIFF
  export".
- Example only, not a default: a season on one survey area would pass its own gain
  declaration, the box around the survey and, for the slope run, a depth store built from
  the same bags.

## Live prior-gate prime (`prior_store_dir`)

`cube_bathymetry_node` accepts an optional **`prior_store_dir`** parameter (empty
by default = off, the pre-#91 behaviour). When set, on `on_configure` the node
loads that `marine_bathymetry_store` and primes CUBE's **predicted surface** from
its prior layers — the *live* equivalent of the offline `--reference-store` gate
above, sharing the same `primeFromPriorLayers` semantics:

- **Predicted-only** (never settled) — the prior turns the blunder-rejection gate
  on so false-deep detections are dropped live, but seeds no measured depth and no
  backscatter (cube#89, ADR-0008). As a side-effect a primed predicted surface
  also activates **live slope-corrected depth** (#59) — this parameter is what
  turns that on afloat.
- **`chart/` first, `reference/` overwrites** where both layers cover a cell — the
  store's `SourceLayer` priority order.
- **Exact survey level only** — unlike the offline `reference/` path there is **no**
  cross-level (#115) fallback here; a coarser multi-level prior tile is counted as
  level-mismatched and skipped.
- Runs **before** the `draft_dir` warm-start, so an already-surveyed cell keeps its
  finer draft-derived predicted depth (the draft prime overwrites the prior).
- **Budget-bounded** like the draft prime (`max_resident_tiles`): the whole prior
  store is loaded into RAM at configure *before* `trimResidentToBudget` bounds it,
  so a very large prior spikes RAM transiently — prefer a **region-scoped**
  `prior_store_dir`. Evicted prior-primed tiles are predicted-only and **not
  reloadable on revisit**, so they silently lose their gate until evict/revisit
  re-priming lands (deferred, #118).
- **Fail-safe** — a missing / unreadable / empty / all-level-mismatched prior logs
  a warning and the node continues **ungated**; a misconfigured prior never takes
  down live perception.

## Data flow & pose sourcing (design: #31)

The package faithfully ports Calder's CUBE *algorithm* but originally diverged
from his *data flow*. Issue
[#31](https://github.com/rolker/cube_bathymetry/issues/31) refactored it onto a
**single, coherent pose authority** so that the pose used to *place* a sounding
and the pose used to compute its *error budget* can never disagree.

**The defect that motivated it:** the old `detections_to_pointcloud` computed TPU
from its own `mru_transform::NavigationSensors` instance (topic subscriptions,
"latest message within 1 s"), while soundings were *placed* downstream by the TF
tree. Two pose mechanisms with different timing — a sounding could be placed
correctly while its uncertainty was computed from stale or `NaN` attitude. The
placement and the uncertainty disagreed about where the boat was.

**The fix (PR [#33](https://github.com/rolker/cube_bathymetry/pull/33)):**
`detections_to_pointcloud` now draws pose from the **same TF** that places the
soundings, plus two genuinely-non-pose scalars. What `cube::ErrorModel` actually
consumes, and where each input now comes from:

| Error-model input | Source |
|---|---|
| `roll`, `pitch` (dominant per-beam term) | TF: `level_frame ← base_link_frame` at the ping stamp (interpolated to the exact time, not "latest within 1 s"). **Pitch is negated at the producer** (#144): `tf2::getEulerYPR` returns bow-down-positive pitch in FLU, while `cube::Platform` keeps Calder's bow-up-positive convention. Roll needs no flip — a right-handed rotation about +x already lifts port, which is Calder's sense |
| `heave` | TF: `tide_frame ← base_link_frame` at the ping stamp, **negated** (#144): the transform's `z` is the boat above the tide-corrected surface (REP-103, +up), while `cube::Platform::heave` is Calder's +down. Enters the budget only squared, so the sign is numerically inert and it defaults to `0` if the transform is absent |
| `vessel_speed` (SOG) | `/odom` twist (`hypot(linear.x, linear.y)`), cached |
| `surf_sspeed`, `mean_speed` | `SonarDetections.ping_info.sound_speed` |
| ~~`latitude`, `longitude`, `heading`~~ | **removed** (#32) — Calder used them for *georeferencing*, a job that moved to TF in the ROS port, so they were orphaned: written by the node, read by no consumer |

**The grid stays ellipsoid-referenced** (`map`). The seabed's ellipsoid height is
tide-independent, so it is the stable representation; chart-datum reduction is a
purely spatial transform applied downstream on demand. This deliberately keeps
the (currently costmap-grade, not hydro-grade — see
[unh_echoboats_project11#138](https://github.com/rolker/unh_echoboats_project11/issues/138))
tide/datum chain *out of* the bathymetry critical path.

Remaining design step (open in #31): converge `cube_bathymetry_node` and
`bag_to_geotiff` onto the same mapsheet path so the offline placeholder TPU
disappears (the other half of
[#30](https://github.com/rolker/cube_bathymetry/issues/30)).

## Divergences from Calder's CUBE

This package is a faithful port of Brian Calder's CUBE algorithm (vendored under
`original_cube/`), but it differs from the reference in a few deliberate ways —
the ellipsoid-referencing tide decision above among them. Where and why the port
diverges on purpose (datum-aware tide terms, parameterized device errors, the
unported IHO f(z) model, `CONF_99PC`, and the nomination-uncertainty choice) is
documented in
[`cube_bathymetry/docs/divergences_from_calder.md`](cube_bathymetry/docs/divergences_from_calder.md),
the deliverable of [#30](https://github.com/rolker/cube_bathymetry/issues/30).

## Projection diagnostics (what the warnings mean)

`detections_to_pointcloud` emits these throttled; `import_bag`, `batch_regen_bag`
and `bag_to_geotiff` fold the same counts into their end-of-run summary line and
warn once when either is non-zero.

| Signal | What it means | What to do |
|---|---|---|
| `N of M beams took the generic device across-track beamwidth` | The ping reported no usable per-beam `rx_beamwidths` for those beams (absent, too short, or non-finite / non-positive / ≥ π rad), so the **angular** part of the uncertainty budget came from `Device::across_track_beamwidth` — a hardcoded generic value belonging to no particular sonar. The soundings are still produced and are still used. | Nothing operationally, but read the uncertainty as approximate. **Today this is 100% of M3 beams**: `kongsberg_em_bridge` deliberately leaves `rx_beamwidths` empty, so every M3 sounding's angular term is the generic 2°. Tracked in [`marine_tools#82`](https://github.com/rolker/marine_tools/issues/82); the reasoning is in [`divergences_from_calder.md`](cube_bathymetry/docs/divergences_from_calder.md). |
| `N of M beams reported no usable receive angle` | `rx_angles` was absent, shorter than the beam count, or non-finite for those beams. The beam angle is deliberately `NaN` rather than `0` (which would be a nadir beam that was never measured), so the sounding's position and uncertainty are `NaN` and the range gate drops it. | A driver/message problem, **not** a frame or range-gate problem. If this equals the beam count, the run produces no soundings at all and the summary says so explicitly instead of pointing at the frame overrides. |

## Configuring frames per platform (REQUIRED)

`detections_to_pointcloud`'s frame parameters default to the **unprefixed**
`mru_transform` names. These defaults are a fallback for a single-vehicle,
un-namespaced graph — **any namespaced deployment (a real boat, or the
simulator) MUST override them**, or the attitude TF lookup misses and no usable
grid is produced. The failure is not silent: `detections_to_pointcloud` logs a
throttled warning when the attitude TF is missing, and `cube_bathymetry_node`
warns when it drops non-finite soundings — but the headline symptom is an empty
grid in CAMP/rviz, so the warnings are easy to miss.

| Param | Default | Set it to (namespaced example) |
|---|---|---|
| `base_link_frame` | `base_link` | `<ns>/base_link` |
| `level_frame` | `base_link_north_up` | `<ns>/base_link_north_up` |
| `tide_frame` | `map_tide` | `<ns>/map_tide` |
| `cube_bathymetry_node`'s `map_frame` | `map` | `<ns>/map` |

…and remap `odom`. The node is normally launched in a sensor **sub**-namespace
(e.g. `<ns>/sensors/mbes`), where a relative `odom` resolves to
`/<ns>/sensors/mbes/odom`; remap `odom → /<ns>/odom` to reach the platform's
odometry. (Only if the node runs directly under `/<ns>` does the namespace
alone resolve it, with no remap needed.)

Live boat wiring is in
[unh_echoboats_project11#226](https://github.com/rolker/unh_echoboats_project11/pull/226)
(`bizzyboat.yaml` frame params + `perception_launch.py` odom remap).

> **Note for the simulator:** the sim launch
> (`unh_marine_simulation`/`marine_simulation/launch/sim_robot_launch.py`)
> predates this refactor. It still sets the now-dead
> `sensors.default.topics.{orientation,velocity}` params (consumed only by the
> retired `NavigationSensors` path) and does **not** set the new frame params,
> so under a namespace such as `ben/` the attitude TF lookup misses. See the
> failure mode below.

## Failure modes: active node, soundings flowing, but no usable grid

If `cube_bathymetry_node` is lifecycle-**active** and `soundings` is publishing
but nothing useful reaches CAMP/rviz, there are **two distinct symptoms** with
different causes — check which one you have first.

### A. `grid` publishes no messages at all

The placement TF (`map_frame ← soundings frame_id`) never resolves at the ping
stamps, so no soundings are added, `gridBounds()` stays `NaN`, and
`publishGrid()` early-returns every time. A `ros2 topic hz /…/grid` shows zero.

This was the BizzyBoat symptom in
[#36](https://github.com/rolker/cube_bathymetry/issues/36): the `map ← sensor`
chain includes the position-driven `map` transform, which updated ~1 Hz against
9 Hz pings, so an exact-stamp lookup routinely extrapolated and the ping was
dropped. The placement lookup now falls back to the latest available transform
(`lookupAtOrLatest`), so this no longer blanks the grid.

### B. `grid` publishes, but the cells are all-`NaN` / empty

Messages arrive (roughly every 5 s once any tiles exist) but carry no usable
depth — the grid renders empty. This is **`NaN` uncertainty poisoning**:

1. The attitude TF (`level_frame ← base_link_frame`) lookup throws — usually
   because the frame-name params above were not set for the namespace — so
   `detections_to_pointcloud` sets `roll`/`pitch` to `NaN`
   (or `vessel_speed` is `NaN` because `odom` is missing/mis-resolved).
2. `cube::ErrorModel` propagates that into `NaN` `vertical_uncertainty` /
   `horizontal_uncertainty`. **The sounding x/y/z stay valid** (pure geometry),
   so the cloud looks healthy in rviz — only the uncertainty fields are bad.
3. A `NaN` uncertainty becomes a `NaN` CUBE variance → a `NaN` cell estimate,
   so the cell drops out of the published grid.

`cube_bathymetry_node` now guards against (B): it drops non-finite soundings
before they reach the estimator (and `Grid::insert` rejects them defensively),
logging a throttled count that names the offending frame — so a future
occurrence is diagnosable rather than a silently empty grid. The real fix is
still to set the frame params / `odom` remap above so the uncertainty is valid.

This is the diagnosis for the empty-grid symptom seen both in the simulator and
on BizzyBoat (gabby, 2026-06-09 —
[#36](https://github.com/rolker/cube_bathymetry/issues/36)). The first checks are
therefore: confirm the frame params are set for the namespace, and inspect the
`soundings` cloud's uncertainty fields for `NaN` (the x/y/z passing visual
inspection does **not** rule this out).
