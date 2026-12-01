# Plan (part 3 of 5): Field import: cube_bathymetry (2026-10-23), grid window, soundings queue, ingest report, publish thread, coverage reset gate and drying rule

## Issue

https://github.com/rolker/cube_bathymetry/issues/188  (Part of #188; parts 1 and 2 are merged as #190 and #191; follow-ups live in #189)

## Context

Part 3 is field commit `7913170` (`publish_thread`, 2026-10-22, 8 files, +1422 -48: `coalescing_worker.h`, `grid_projection.*`, `cube_bathymetry_node.hpp`, `test_grid_window.cpp`, new `test_publish_worker.cpp`, README, CMakeLists). It was written fast for the demo and has had no review. `cube_bathymetry` runs on vessels and its `grid` output is the collision-avoidance window; this commit adds a second thread to it. Parts 4 (`31aea50`, `f874ba2`) and 5 (`fef36ef`, `ff47b98`) follow. Settled: `git merge --no-ff 7913170` (hash kept), one pull request to `jazzy` saying `Part of #188`, records ride in it, follow-ups one logical change per commit, not patched for Rolling.

What the commit does: after the window selection and the per-tile snapshots (`snapshotTile`, on the ingest thread, because `GeoGrid::values()` flushes CUBE's median queues), the projection, GridMap fill, `toMessage` and the send of `grid` and `~/tiles` run in `runGridPublishJob`, on a `CoalescingWorker` thread when `publish_thread` is true (one waiting job, newer merged into it) or inline when false. The quantized `~/coverage_tiles` push, the tracker and catalog bookkeeping stay on the ingest thread. Phases `ca_grid` and `tiles` are replaced by `snapshot`, `coverage_push`, `handoff` (ingest thread) and `ca_build_send`, `tiles_build_send`, `worker_wait` (worker or inline); counters `grid_jobs_merged`, `grid_jobs_dropped`.

## Approach

How to fetch: the field clone is `/tmp/claude-1000/-home-roland-project11/42151452-c5e7-474d-8f77-e1082cca8d23/scratchpad/import/cube_bathymetry.git` (ref `gitcloud/jazzy`). In the worktree: `git fetch <that path> refs/remotes/gitcloud/jazzy:refs/tmp/field`, `git merge --no-ff 7913170`, `git update-ref -d refs/tmp/field`. No remote is added. If the clone is gone, re-create it as part 2's plan says.

1. **Merge.** Trial `git merge-tree --write-tree HEAD 7913170` (HEAD `2b193d3`, merge base `e73ad6a`): THREE files conflict (`README.md`, `cube_bathymetry_node.hpp`, `test_grid_window.cpp`); `CMakeLists.txt` auto-merges, and `coalescing_worker.h`, `grid_projection.*` and `test_publish_worker.cpp` were not touched by parts 1 and 2. Keep both sides in each, intended resolution:
   - `cube_bathymetry/src/cube_bathymetry_node.hpp`, two small include hunks: (a) HEAD `build_fingerprint.h` against field `coalescing_worker.h`: keep both, in include order (`build_fingerprint.h`, `coalescing_worker.h`); (b) HEAD `<cstdint>`, `<functional>` against field `<cstdarg>`, `<cstdio>`, `<cstring>`, `<iostream>`: keep all six, alphabetical. The body auto-merges (the worker edits `publishBounded`, `adoptSession`, `on_deactivate`, `releaseConfiguredEntities`, `on_configure`; parts 1 and 2 edited `pingCallback`, the subscription, the timers); the implementer re-reads the auto-merged regions, see (3).
   - `cube_bathymetry/test/test_grid_window.cpp`, three hunks, all "both sides added": (a) includes near line 38: keep both; (b) at about line 740 HEAD's `DroppedCloudsShowInTheIngestReport` against the field's `TheIngestReportIsLogged` and its `namespace {` opening: keep both tests, HEAD's first, the shared test-body lines (publisher wait loop) belong to whichever test is last, so the implementer must re-split the shared tail by hand and confirm each test has its own publisher setup; (c) about line 914 the same split continued. Result must compile and keep the file's test count = part 2's 23 plus the field's new tests; check the field's anonymous `namespace` is closed and does not swallow part 2's `TEST_F`s.
   - `README.md`, one hunk (about lines 193 to 264): HEAD's reviewed wording of the report bullets (callback busy and executor stalls, the rmw bullet, per source, the clock sentences) against the field's older bullets plus its new text. Keep HEAD's bullets (the reviewed ones), replace HEAD's `after ||` bullet by the field's phase list (thread-by-thread), keep HEAD's sentence "`callback busy` includes `publish` and `evict`", then the field's new section `### The grid publish worker (publish_thread)` with its table row. The table row stays under the table (no blank line). Fix the default wording after the owner's decision (4).
   - `cube_bathymetry/CMakeLists.txt` merges clean (`test_publish_worker` after `test_ingest_stats`); confirm.
   - Remove markers (`grep -n '^<<<<<<<\|^=======\|^>>>>>>>'`), then `git diff HEAD --stat` must equal the field commit's file list with no extra files.
2. **IngestStats and PhaseTimings after this commit (answer in the follow-ups, with code references).**
   - `IngestStats::record`, `recordDropped`, `recordCallbackDuration` and `take` all stay on the executor thread (`soundingsCallback`, `pingCallback`, the report timer); the worker calls none of them (`runGridPublishJob` touches only `phase_timings_`, `last_ca_log_ns_`, `last_publish_error_log_ns_`). Confirm by grep over `runGridPublishJob`. This keeps part 2's single-thread rule true; record it as a comment on `IngestStats`.
   - `PhaseTimings` is now fed from two threads (the worker's `worker_wait`, `ca_build_send`, `tiles_build_send`) and drained by `logIngestReport` with two lock takes (`takeDurations`, then `takeCounters`; also in `on_activate`). A worker `add` or `count` between the two puts a phase and its counter in different windows. Follow-up commit: one `PhaseTimings::take()` returning both under one lock, used at both sites; test in `test_ingest_stats.cpp`.
   - `ingestWindowIsIdle` treats any phase not in `timer_phases_` as traffic: a job that finishes after the last cloud of a window prints a report line with no clouds. Decide: harmless noise, or leave worker phases out of the idle test (the worker only runs after a cloud, so cloud count and `grid_jobs_*` already cover it).
   - What the report line names: `publish` (whole cycle on the ingest thread, includes `snapshot`, `coverage_push`, `handoff`), `evict`, timers on the ingest thread; `ca_build_send`, `tiles_build_send`, `worker_wait` on the worker (or inline). README text and the `callback busy includes publish and evict` sentence must say which is which, and that worker phases do not add to `callback busy`.
   - Intra-process delivery leaves the rmw fields (`publication_sequence_number`, `received_timestamp`) uninitialised: `soundingsCallback` reads them unconditionally. The worker does not change the subscription, but it is the first part where composing the node (intra-process) is plausible. Follow-up commit: check `info.from_intra_process()` and skip the rmw-derived samples (no sequence, no queue wait) or state in the README that the node must not be composed with intra-process comms. Test: a `rclcpp::MessageInfo` with `from_intra_process` set.
   - Stale-cloud guard (part 1): `pingCallback`, `lookupForPing`, `decidePingTransform` are unchanged by the field commit. The worker never calls tf (`map_from_earth` is computed by `currentMapFromEarth` on the ingest thread in `publishBounded` and copied into the job) and never touches the sheet, tracker, catalog or `GeoMapSheet::lastUpdateTime` (read as `sheetStampNs()` on the ingest thread). Verify by reading `runGridPublishJob`, `snapshotsToGridMap` (no statics, no globals) and `mergeGridPublishJobs`.
3. **Thread safety of the worker: questions the implementer and both reviewers answer with `file:line`, not from the commit message.**
   - What does the worker read and write? Job members only; `phase_timings_` (mutex), two atomics, `job.logger` (copy), the two publisher `shared_ptr` copies. Is `GridPublishJob`'s `snapshot` truly immutable after `snapshotTile` (it is `shared_ptr<const>`; does anything hold a non-const alias)?
   - `throttleDue`: the compare-exchange loses to a concurrent caller and then logs nothing; acceptable? It also replaces `RCLCPP_INFO_STREAM_THROTTLE` on the node clock with the steady clock (a behaviour change under `use_sim_time`, small, to state in the PR).
   - Publishers from two threads: `grid_publisher_` and `tiles_publisher_` are published only by the worker when `publish_thread` is true and only inline otherwise; `~/coverage_tiles`, the catalog and the sonar tile publisher stay on the executor. Confirm no publisher has both threads as publishers, and what rclcpp guarantees if one did (publish is not documented as safe against a concurrent deactivate of a `LifecyclePublisher`).
   - Deactivate: `on_deactivate` calls `quiescePublishWorker()` first (drops the waiting job, waits for the running one) and only then the base class deactivates the publishers. Can the executor thread submit between `quiesce()` and the base call (it is the executor thread itself, so no)? Can a publish timer or a late `pingCallback` run in INACTIVE and submit (`pingCallback` returns when not ACTIVE; `publishBounded` callers)? A job that was running when deactivate began still publishes on a still-active publisher, which is intended; is a job that publishes after `quiesce` returned possible?
   - Cleanup and shutdown: `releaseConfiguredEntities()` resets `publish_worker_` (joins) before `grid_publisher_.reset()`; `on_shutdown` from ACTIVE goes only through it (no `on_deactivate`): does the join wait for a running job to finish a 5 MB send, and for how long can that hold shutdown? Does a failed `on_configure` (ScopeExit calls only `clearBackscatterAndGainState`) leave the worker thread running until the next configure or the destructor? Is a retry's `publish_worker_.reset()` before `make_unique` enough?
   - Reset services: `adoptSession` calls `quiescePublishWorker()` before the swap; is that on the executor thread, and does the reset path that takes the `FreshSession` ever reach the sheet from the worker? Is the prime (a blocking disk read) still safe, with the worker idle?
   - Destruction order: `~CubeBathymetry` resets the worker; `publish_worker_` is declared after `phase_timings_` and the atomics; any member the job runner uses declared after it? Is `this` captured in the worker's lambda valid at every stop (`CoalescingWorker::stop` joins; `~CoalescingWorker` calls `stop`)?
   - `CoalescingWorker`: `quiesce` while `stopping_`; `submit` after `stop` counts a drop and returns false (the caller then reads that as "not merged"; fine); `catch (...)` hides a failure unseen except for the `failed_` counter, which nothing reports: print it in the ingest report or log once.
   - Under load: at most the running job, the waiting job and the ingest thread's snapshots are alive; bound the memory (12 bytes per finite cell, four tiles at demo size is about 10 MB per job).
   - ThreadSanitizer: see (5); the commit says two races inside uninstrumented libtf2; confirm those are `pingCallback`'s lookup against the TF listener thread, as on part 1's code, and not new.
4. **Owner decision at the plan checkpoint: the default of `publish_thread`.**
   - Option A, default `true` (as the field machines run): the field commit and the demo's `demo_params.yaml` (`publish_thread: true`, `soundings_queue_depth: 200`) agree; the code path that runs on the vessels is the one the demo exercised for 65 h. Every deployment, including ones whose launch files never heard of the parameter, gets a second thread and the new lifecycle paths on the grid that avoids collisions, from the first run after the merge, and the demo report says it did not prevent loss at large grids (30,916 soundings lost once a publish took about 0.5 s; the snapshot, about 280 ms, and the coverage push, about 240 ms, stay on the ingest thread).
   - Option B, default `false`: the old single-thread behaviour (bit-identical messages per the commit's test) remains the default; a launch file or parameter file that wants the thread sets `publish_thread: true`. The demo already sets it explicitly, so nothing in the demo changes. Costs: whoever relied on the field default must add one line.
   - What I found about boat launch files: the field `unh_marine_simulation` sets `publish_thread: true` and `soundings_queue_depth: 200` in `marine_simulation/config/demo_params.yaml` (line 150) and asserts it in `test_demo_boats_launch.py:844`. `~/project11/rolling` (and the scratch clones of camp, unh_marine_autonomy, unh_marine_navigation) carry no other `publish_thread` setting; the boats' own configuration (bizzyboat, izzyboat) is not in any checkout I could search, so I cannot say whether they set it. The owner knows; if the boats do not set it, option A silently turns the thread on for them.
   - Recommendation: B, default `false`, with the demo (already explicit) and any boat that wants it setting `true`. Reasons: the thread did not fix the problem it was written for; it adds lifecycle and threading risk to vessel code with no field evidence on water beyond the demo; the part 1 default change (queue depth 100) is already a behaviour change for every deployment in this series; switching a default later is a one-line change and merging first with `false` costs nothing. If the owner wants A, the review answers in (3) must all be settled and the TSAN run clean. The README, `thread_desc.description` and the `declareOnce` default change with the decision (one commit: "publish_thread defaults to false", test `PublishThreadDefaultsAndIsReadOnly` updated).
5. **Follow-up commits** (one change each; the review may add more): `PhaseTimings::take()` (2); the intra-process guard (2); idle-window rule for worker phases if chosen (2); the `publish_thread` default if B (4); report `failed_` and the dropped jobs if the review finds them hidden; defects the review finds, with tests.
6. **Records and pull request.** `plan.md` and `progress.md` ride in the pull request, which targets `jazzy`, says `Part of #188`, lists `7913170`, the three conflict resolutions, the follow-up commits and a level-2 `## Decision summary` with the `publish_thread` choice.

## Files to Change

| File | Change |
|---|---|
| `cube_bathymetry/include/cube_bathymetry/coalescing_worker.h`, `grid_projection.h`, `cube_bathymetry/src/grid_projection.cpp`, `cube_bathymetry/test/test_publish_worker.cpp` | new or changed by the merge, unchanged unless the review finds a defect |
| `cube_bathymetry/src/cube_bathymetry_node.hpp` | merge (includes conflict, worker, job, `publishBounded` split, lifecycle quiesce points); follow-ups: one `take()`, intra-process guard, default |
| `cube_bathymetry/include/cube_bathymetry/ingest_stats.h`, `cube_bathymetry/src/ingest_stats.cpp`, `cube_bathymetry/test/test_ingest_stats.cpp` | follow-up: `PhaseTimings::take()`, idle rule, intra-process guard, tests |
| `cube_bathymetry/test/test_grid_window.cpp` | merge (three conflict hunks); follow-up tests |
| `README.md` | merge (report bullets, worker section); wording for the owner's decision and the guard |
| `cube_bathymetry/CMakeLists.txt` | merge, clean (`test_publish_worker`) |
| `.agent/work-plans/issue-188/` | this plan and progress records |

## Prior Art

Nothing new is built. The field commit's `CoalescingWorker` is a single-slot latest-wins hand-off (a mailbox) with a dedicated thread, the pattern the standard library gives (`std::thread`, mutex, condition variable); the alternative of a second callback group on a `MultiThreadedExecutor` was rejected by the commit (the callback-group audit in `test_node_lifecycle` pins one default group) and is not revisited. Taken: the field code as written. Rejected: cherry-picking, patching for Rolling, moving `values()` to the worker (it mutates CUBE's queues). Part 2's `IngestStats` and `PhaseTimings` are reused.

## Serves

Goals file: none registered for the project. In practice the vessel `grid` collision-avoidance window (never publish a grid of an inactive node or an old session; do not lose soundings); design document: none.

## Design Picture

No change to a design document (the project has none). The README carries the threading description and is checked in step 1.

## Principles Self-Check

| Principle | Consideration |
|---|---|
| Only what's needed | Follow-ups are the three the part 2 notes ask for plus review findings; larger redesigns (a status topic for the worker's failures, moving the snapshot off the ingest thread) go to #189 or new issues. |
| Keep one current design | README, `thread_desc`, the `IngestStats` and `PhaseTimings` header comments are edited with the code. |
| A change is not done until its consequences are updated | Default decision touches the parameter, README, the lifecycle test and the PR text together. |
| Review of vessel code | Every safety question in (3) is answered with a code reference by implementer and reviewers; the commit message is not evidence. |

## ADR Compliance

| ADR | Triggered | How addressed |
|---|---|---|
| ADR-0013 progress entries | Yes | `## Plan Authored` entry; later entries per phase. |
| ADR-0002 worktree isolation | Yes | Work stays in the issue worktree; the temporary ref is deleted. |

## Consequences

| If we change... | Also update... | Included in plan? |
|---|---|---|
| `publish_thread` default | README row, parameter description, `test_grid_window` default test, demo `demo_params.yaml` (already explicit) | Yes (README, code, test); the demo file is another repository, noted in the PR |
| `PhaseTimings` drain | `logIngestReport`, `on_activate`, `test_ingest_stats` | Yes |
| report phase names | README phase list; parts 4 and 5 do not read them | Yes |

## Verification

Jazzy cannot be built on this machine (Ubuntu 26.04, ROS 2 Rolling only); CI's Jazzy job on the pull request is the Jazzy check, and `jazzy` has no branch protection, so the host checks CI before merging (CI state noted in `port-handoff.md` if merged with `--no-wait`).
- Rolling, in `<package_worktree>/sensors_ws/build/cube_bathymetry` after `source <package_worktree>/env.sh`: `make -j4 cube_bathymetry_node test_node_lifecycle test_ingest_stats test_publish_worker test_grid_window`. `test_grid_window` builds on Rolling only with `(*helper_)` in the `StaticTransformBroadcaster` construction: do it on a scratchpad copy, build, run with `ROS_DOMAIN_ID=87`, restore the file, never commit it. Run `test_publish_worker`, `test_ingest_stats`, `ROS_DOMAIN_ID=87 ./test_node_lifecycle`. Run `ament_uncrustify` and `ament_cpplint` on touched files.
- ThreadSanitizer: a separate scratch build directory (never the real `sensors_ws/build`): `colcon`-free, `cmake -S <package_worktree>/sensors_ws/src/cube_bathymetry/cube_bathymetry -B <scratchpad>/tsan -DCMAKE_BUILD_TYPE=RelWithDebInfo -DCMAKE_CXX_FLAGS="-fsanitize=thread -g -O1" -DCMAKE_EXE_LINKER_FLAGS=-fsanitize=thread` with the same environment; build `test_publish_worker` (its link target is `cube_bathymetry_node_link`, so the package's libraries are instrumented too) and run it under `setarch -R` (the commit does) with `TSAN_OPTIONS=halt_on_error=0`; then `test_grid_window` (scratch copy) the same way, expecting at most the two reports inside `libtf2`. Suppress libtf2 by a suppressions file only after reading each report; any report naming `CoalescingWorker`, `runGridPublishJob`, `PhaseTimings` or a snapshot is a finding. Remove the scratch build directory afterwards.
- Not covered by any of this: Jazzy compile, a real rmw, a multi-hour run with a growing grid.

## Out of Scope (goes to #189)

Moving the snapshot or the coverage push off the ingest thread (the demo's remaining stall); a status topic or diagnostics message for worker failures; making `IngestStats` thread-safe; unbounded source and publisher maps (already there); a thread pool or per-tile jobs; the Rolling port of `test_grid_window`.

## Open Questions

- Owner, at this checkpoint: `publish_thread` default `true` (A) or `false` (B)? Recommended: B.
- Owner: do the boats (bizzyboat, izzyboat) set `publish_thread` in their own parameter files? Not visible from any checkout.
- Owner: is a worker phase alone in a window worth an INFO line (item 2), or silent as before?

## Estimated Scope

Single pull request: the field commit with three small conflicts, about three follow-up commits (take, intra-process guard, default), plus review findings.
