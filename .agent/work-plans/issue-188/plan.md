# Plan: Field import: cube_bathymetry (2026-10-23), grid window, soundings queue, ingest report, publish thread, coverage reset gate and drying rule

## Issue

https://github.com/rolker/cube_bathymetry/issues/188

## Context

Eight commits on the field server's `jazzy` (`7f2fbdd` to `ff47b98`) are not on GitHub `jazzy` (`5da5db9`). They were written fast for the Ocean Discovery Day demo; `cube_bathymetry` runs on vessels and its `grid` output is the collision-avoidance window. The issue is delivered in FIVE pull requests, each a prefix of the field branch merged with GitHub `jazzy` (hashes kept; a merge, not a cherry-pick; merged with a merge commit, which `merge_pr.sh` does by default). Owner's settled decisions (2026-11-30): five parts, parts 1 and 2 together, the queue-depth default decided at part 1's publish checkpoint.

| Part | Field commits | Merge command | Known conflict on `jazzy` |
|---|---|---|---|
| 1 | `7f2fbdd` (`window_frame`, `grid_publish_interval`), `6f2f48a` (`soundings_queue_depth`) | `git merge --no-ff 6f2f48a` | `cube_bathymetry_node.hpp` members hunk |
| 2 | `e73ad6a` (ingest report) | `git merge --no-ff e73ad6a` | `cube_bathymetry/CMakeLists.txt` test block |
| 3 | `7913170` (publish worker thread) | `git merge --no-ff 7913170` | `cube_bathymetry_node.hpp` includes hunk |
| 4 | `31aea50`, `f874ba2` (coverage_assessment reset gate) | `git merge --no-ff f874ba2` | none |
| 5 | `fef36ef`, `ff47b98` (drying rule) | `git merge --no-ff ff47b98` | none |

Later runs tick the parts off in `progress.md`. This plan details part 1 only; parts 2 to 5 get a plan section when their turn comes.

## Approach (part 1)

How to fetch: the field commits are in the scratch bare clone `/tmp/claude-1000/-home-roland-project11/42151452-c5e7-474d-8f77-e1082cca8d23/scratchpad/import/cube_bathymetry.git` (ref `gitcloud/jazzy`), which does not serve raw hashes. In the project clone: `git fetch <that path> refs/remotes/gitcloud/jazzy:refs/tmp/field`, merge by hash, `git update-ref -d refs/tmp/field`. No remote is added. (If the scratchpad has been cleaned, the same commits are on the field server; see the `gitcloud-field-server` note.)

1. **Merge** `git merge --no-ff 6f2f48a` into `feature/issue-188` (brings `7f2fbdd` too). Trial merge done in this phase (`git merge-tree --write-tree HEAD 6f2f48a`): README.md and `cube_bathymetry/CMakeLists.txt` auto-merge; ONE conflict, `cube_bathymetry/src/cube_bathymetry_node.hpp`, one hunk, just before `releaseConfiguredEntities()`.
2. **Resolution, keep both.** In the hunk, HEAD's side is `class ScopeExit { ... };` plus `void clearBackscatterAndGainState() { ...body... ` (the closing brace `}` after the markers is shared) and the field's side is the queue-depth constants plus `usableQueueDepthOrDefault()`. Result, in this order:
   - `/// Runs a callable when it goes out of scope ...` and the whole `class ScopeExit` (unchanged);
   - the whole `clearBackscatterAndGainState()` with its own closing `}` (unchanged);
   - a blank line;
   - `/// Soundings queue depth: default and the accepted range ...`, `kDefaultSoundingsQueueDepth = 100`, `kMaxSoundingsQueueDepth = 10000`, then `usableQueueDepthOrDefault()` ending in its closing `}`;
   - then the existing blank line and `/// Release everything on_configure and on_activate created ...`.
   Remove the three marker lines (`<<<<<<< HEAD`, `=======`, `>>>>>>> 6f2f48a`) and add the `}` that the HEAD side lost to the shared brace. Check: no marker left (`grep -n '^<<<<<<<\|^=======\|^>>>>>>>'`), each function has one closing brace, `<cinttypes>` (for `PRId64`) is already included at line 29.
3. **Lifecycle reading of the auto-merged rest of the node file (done on the merge-tree result; confirm again after the real merge).** The field code sits in the right step:
   - `window_frame` and `grid_publish_interval` are declared in `on_configure` beside `ca_window_radius_m` (`declareOnce`, so a reconfigure does not redeclare); `grid_publish_interval` goes through `usableIntervalOrDefault`, which `set_parameter`s the fallback (declared before the set-parameters callback is registered, so no re-entry). Read once at configure; they are not read_only, so a runtime set is accepted but not applied until the next configure (the same as `ca_window_radius_m`); the checklist asks whether to say that in the README.
   - `soundings_queue_depth` is declared (`read_only`, `declareOnce`) and the subscription created in `on_configure` (merged line ~737), before the "registered last" parameters callback and the `~/reset` service. `releaseConfiguredEntities()` already does `ping_subscription_.reset()` (line ~1088), so cleanup, shutdown and reconfigure drop it and a reconfigure builds a fresh one. `pingCallback` returns unless the node is ACTIVE.
   - Failed configure: GitHub's `ScopeExit` clears only the backscatter and gain-state members. A subscription created before a later throw stays until the next configure replaces it or cleanup resets it, exactly like the existing `tile_request_subscription_`; it is state-gated, so harmless. Not a defect of this import, no change.
   - `soundings_queue_depth_` (member, merged line ~1157) is declared after the constant it initialises from; a `static constexpr` member in a class body is usable there. Nothing resets it on cleanup; it is rewritten at each configure.
4. **Check the README** after the auto-merge (60 GitHub commits touched it): the `grid` window section (four parameters), the "Soundings ingest" table and the reset paragraph must read correctly and not have been duplicated or split by GitHub's edits. Read the merged region, not the diff.
5. **Review the two field commits** against the checklists below; defects get small follow-up commits with tests, larger improvements become proposed issues for the owner. Keep hardening proportionate to real inputs (a sonar's ping rate, a few boats, parameters set in a launch file; no adversarial input).
6. **Queue-depth decision**: implement `6f2f48a` as written (default 100). The alternative is kept ready as a one-line follow-up commit, below. Do not pick.
7. **Pull request** (opened by the host at publish): targets `jazzy`, body says `Part of #188`, lists `7f2fbdd`, `6f2f48a` and the conflict resolution, has a level-2 `## Decision summary` heading holding the queue-depth question with the evidence below. The `.agent/work-plans/issue-188/` records ride in it. Merge with a merge commit.

## THE OWNER'S DECISION: soundings_queue_depth default, 5 or 100

`6f2f48a` changes the depth of the soundings subscription from 5 (`SensorDataQoS`) to 100 for every deployment. Evidence:

**What the field says.**
- Commit message: one executor thread runs everything, so every cloud beyond the fifth that arrives while it is busy is overwritten without a trace. In the four-boat demo (~35 clouds/s into one node) depth 5 is 0.14 s, shorter than a 0.5 s fused-grid publish of a 5.4 MB GridMap, "pings went missing from the map as the grid grew". The message calls 100 "2 to 5 s of one 20 to 50 Hz sonar, a few MB at most even at 1024 beams per cloud"; the demo sets 200 (~5.7 s). It also claims "deeper does not add latency while the node keeps up; under sustained overload it bounds how stale the cloud being folded in is".
- Demo report (`unh_marine_simulation`, `marine_simulation/doc/ocean_discovery_day_2026.md`, finding 1): run with `soundings_queue_depth: 200` AND `publish_thread: true`, grid published every 0.5 s. Losses began once a publish took about as long as the interval (80 to 95 percent coverage at 2 m cells, 483 to 507 ms per publish). Soundings then waited about 5 s in the queue, ingest fell from 40/s to 8 to 27/s, and 30,916 soundings (2.4 percent of the event hours) were lost, detected by publisher sequence gaps. Unattended (8.07 M soundings, resets at 70 percent): none lost. Read: depth 200 absorbed ordinary stalls, but it did not prevent loss under sustained overload; it only delayed it and made the cloud being folded in about 5 s old. The report's fixes are about the publish cost (dirty-subwindow publish, scaling the interval), not about depth. No run at depth 5 is in the report; the loss at depth 5 is argued from rates, not measured.

**Staleness (depth / rate when the queue is full) and memory.** Assumptions: one subscription per node; `soundings` is `PointCloud2` with 8 float32 fields, `point_step` 32 B (`detections_to_pointcloud.cpp`), so a cloud is `beams x 32 B` plus a small header; beam counts 256, 512, 1024; DDS holds one sample per queue slot (worst case, a full queue).

| Ping rate | Depth 5 | Depth 100 | Depth 200 (demo) |
|---|---|---|---|
| 50 Hz | 0.1 s | 2 s | 4 s |
| 10 Hz (demo boat; a typical survey MBES) | 0.5 s | 10 s | 20 s |
| 4 clouds merged, ~40/s (demo node) | 0.13 s | 2.5 s | 5 s |
| 2 Hz (slow or deep-water sonar) | 2.5 s | 50 s | 100 s |

| Beams per cloud | Cloud | Depth 5 | Depth 100 | Depth 10000 (the cap) |
|---|---|---|---|---|
| 256 | 8 KiB | 40 KiB | 0.8 MiB | 80 MiB |
| 512 | 16 KiB | 80 KiB | 1.6 MiB | 160 MiB |
| 1024 | 32 KiB | 160 KiB | 3.1 MiB | 313 MiB |

So memory at 100 is a few MiB and does not matter. Staleness matters in two ways, both only under sustained overload, because while the node keeps up the queue is nearly empty and depth changes nothing:
- At low ping rates the commit's "2 to 5 s" does not hold; it scales as 100 / rate, so a 2 Hz sonar queues up to 50 s.
- `lookupAtOrLatest` (`cube_bathymetry_node.hpp`, merged line ~2894) looks up the transform at the cloud's stamp and, on `tf2::ExtrapolationException`, falls back to the latest transform. The node's `tf2_ros::Buffer` is built with the default 10 s cache (line ~521). A cloud older than that cache (depth 100 at 10 Hz or less, depth 200 at under 20 Hz) is placed with the vessel's CURRENT pose, so its position is off by what the boat moved during the wait (about 2 m per second of wait at 2 m/s). This is my reading of the code, not a measured effect; the demo ran at depth 200 with a 5 s wait, inside the cache. Depth 5 never gets near it (it drops instead).
- The two failure modes: depth 5 drops soundings during a stall, leaving gaps in the map (silent, visible only to a sequence-gap report such as part 2's); depth 100 keeps them, folded in late, possibly slightly misplaced at low ping rates. For CUBE, gaps are thinned coverage; misplaced soundings are wrong depths. Neither touches the `grid` window's timeliness while the node keeps up.

**Which boats.** Per the demo report: bizzyboat and izzyboat launch `cube_bathymetry`; the four-boat demo ran one node fusing all boats. Other users of the node (for example the survey boats' own launch files) are not visible from this repository; the owner knows them. A deployment that does not set the parameter changes behaviour with option B.

**The two options as code.**
- Option B, as imported: `static constexpr std::int64_t kDefaultSoundingsQueueDepth = 100;`
- Option A, keep 5 with the parameter available (the one-line follow-up commit, made only if the owner asks): `kDefaultSoundingsQueueDepth = 5;`. Because other text states the default, the follow-up commit also edits: the descriptor text "Default 100 (2-5 s of a 20-50 Hz sonar)" in `on_configure`, the long comment above it, the README "Soundings ingest" row (`**100** (was SensorDataQoS's 5)`) and the reset paragraph ("default depth 100"), and in `test_grid_window.cpp` the test `SoundingsQueueDepthDefaultsTo100` (rename, expect 5) and the `SoundingsQueueDepthFallback` expectations (the fallback depth is the default, so 5). Demo and launch files set 200 explicitly and are unaffected. The part 2 report reads `soundings_queue_depth_`, so it follows either choice.
- A middle value is possible (the demo's need was ~4 boats x 10 Hz x 5 s = 200 explicitly set, so a per-launch override already serves the demo); not recommended without the owner asking.

## Review checklists (read both diffs; `.notes/gitcloud-inventory.md` section "cube_bathymetry", themes B1 and B2, is a lead, not verified fact)

`7f2fbdd` (B1, +429/-15, window_frame and grid_publish_interval):
- Defaults keep today's behaviour: empty `window_frame` selects `base_link_frame`; interval 5.0 s equals the old constant. Confirm in the diff and in the tests, not from the message.
- `window_frame` set to a frame that never appears on TF: the warnings name the frame; the full-resident-set fallback before any fix (bounded by eviction) is the same as today. Is the WARN throttled?
- The window must be inside the resident budget: README says the coherence WARN on `max_resident_tiles` applies "around either centre"; check the code does it for the centre frame, and that a large fixed window (whole survey) with `max_resident_tiles` 64 does not silently evict window tiles with a `draft_dir`.
- `grid_publish_interval` is compared in message stamps: a stamp that goes backwards (bag replay loop, sim clock restart, a reset) stops publishes until it catches up; `last_grid_publish_time_` is cleared on reset (line ~2429). Is a backwards jump handled or documented? A short interval (the validator's minimum, `kMinTimerIntervalSeconds`) makes every cloud publish the whole window: check the limits are sane for a vessel.
- Parameters are not `read_only` but are read only at configure: a runtime set is accepted and ignored. Either make them read_only or say so in the README.
- `lookupVesselLatLon(frame, ...)` still uses `get_clock()->now()` and `lookupAtOrLatest`; the renamed warnings; any caller left on the old signature.
- Test `test_grid_window.cpp` (359 lines): static frames through `tf2_ros::StaticTransformBroadcaster` (lines ~58 and ~205 in the field file; a Rolling-port risk, not a Jazzy one), timing by sleeps (flaky on a loaded CI container?), `CUBE_ISOLATED_TEST_ENV` domain 87 shared with `test_node_lifecycle`: do the two run in parallel under colcon and collide? (`ROS_DOMAIN_ID` is shared; the lifecycle test and this one both use 87.)
- README: the four parameters in the `grid` window section match the code defaults.

`6f2f48a` (B2, +107/-5, soundings_queue_depth):
- The depth is applied through `SensorDataQoS().keep_last(n)`: best effort, volatile, keep last (the test reads the middleware's actual QoS, not the parameter).
- Range [1, 10000] with a WARN fallback to the default; a read_only parameter keeps showing the raw value while the depth in use is the default (documented in code; the WARN names it). Is 10000 a sensible cap (313 MiB at 1024 beams per cloud, table above), or should the cap be lower? Proportionate answer: leave it unless the owner wants a lower one.
- Fallback test values: 0, -1, 10001, 1e9; the int64 to size_t cast only after the range check.
- README table and reset paragraph agree with the code; the comment's "a few MB" claim agrees with the memory table above (it does).
- Interaction with part 2 and 3: none in this part.

## Files to Change (part 1)

| File | Change |
|---|---|
| `cube_bathymetry/src/cube_bathymetry_node.hpp` | merge of both commits; conflict resolution above |
| `cube_bathymetry/CMakeLists.txt` | `test_grid_window` target (auto-merged) |
| `cube_bathymetry/test/test_grid_window.cpp` | new, 13 tests |
| `README.md` | `grid` window section, soundings ingest section, reset paragraph |
| `.agent/work-plans/issue-188/` | plan and progress records |
| follow-ups | small commits with tests for review defects |

## Verification

Jazzy cannot be built on this machine (Ubuntu 26.04, ROS 2 Rolling only), so Jazzy CI on the pull request is the build and test gate. A Rolling build of a `jazzy`-based branch is not a meaningful gate (the issue review: `rolling` carries port fixes `jazzy` lacks, so a result would pass or fail for unrelated reasons). This phase made no build.
What CI runs for a pull request to `jazzy` (`.github/workflows/ci.yml`): one job, `industrial_ci` on ubuntu-24.04, ROS Jazzy, in a prebaked dependency container from GHCR; it clones `upstream.repos`, builds the upstream workspace (with ccache) and this package, then `colcon test`, which includes every `ament_add_gtest` and pytest of the package and the ament lint tests (the package has `ament_lint_auto` and `ament_lint_common` as test dependencies and calls `ament_lint_auto_find_test_dependencies()`; I did not verify which linters are active or their exclusions). Recent runs on this repository took about 10 to 13 minutes (pull_request runs of 2026-11-23 and 2026-11-24). It does NOT check: a Rolling build, a real DDS graph beyond the isolated localhost test domain, behaviour on a vessel, timing under load, thread sanitizers, `pre-commit` (the repository has no `.pre-commit-config.yaml`), or the docs' accuracy. The new test `test_grid_window.cpp` needs ROS (it links `cube_bathymetry_node_link`, creates nodes and a DDS graph), so it cannot be compiled standalone; no part 1 test is ROS-free. (Part 2's `test_ingest_stats.cpp` is described as ROS-free; check then.)

## Parts 2 to 5 (short notes, from the issue review)

- **Part 2, `e73ad6a`** (ingest report, +1,130/-5, `test_ingest_stats.cpp` 18 tests, no ROS): reads `soundings_queue_depth_` to print "~N of depth D queued", so it follows part 1 whichever default is chosen. Conflict: `cube_bathymetry/CMakeLists.txt` test block (GitHub's four tests against `test_ingest_stats`; keep both). Its header comment mentions "the grid publish worker" before part 3 lands, a harmless forward reference. Review: the report's counting by publisher sequence number, WARN rate, log line every 30 s (inventory says; verify).
- **Part 3, `7913170`** (publish worker thread, +1,422/-48, `publish_thread`, `test_publish_worker.cpp` 9 tests): the owner decides the `publish_thread` default (the demo found it did not keep ingest from stalling at large grids: snapshot ~280 ms plus coverage push ~240 ms stay on the ingest thread; the default stays changeable by a one-line edit and the owner is shown that). Conflict: `cube_bathymetry_node.hpp` includes hunk (`build_fingerprint.h` against `coalescing_worker.h`; keep both). The auto-merge of the rest of the file is NOT evidence: re-read the worker's quiesce and stop points (`on_deactivate`, the reset service, `releaseConfiguredEntities` before `grid_publisher_.reset()`, the destructor, reconfigure) against GitHub's restructured configure and cleanup (`ScopeExit`, `clearBackscatterAndGainState()`, failed-configure cleanup), and say in the pull request that this was done. Vessel code with a new thread: review harder than the rest.
- **Part 4, `31aea50`, `f874ba2`** (coverage_assessment reset gate, +421/-9, 5 node tests): no conflict on `jazzy`. Gate compares the CUBE grid stamp with the scorer's clock at reset; documented limits (CUBE reset first, one clock). It adds a `test_depend rosgraph_msgs` to `coverage_assessment/package.xml`, which conflicts only in the later hand merge into `rolling`.
- **Part 5, `fef36ef`, `ff47b98`** (drying seafloor stays covered, +191/-42): the owner decides the rule (it changes what `area_covered` means; two old tests were rewritten to the new rule). The pull request names the `marine_interfaces` message comments that still state the old `area_covered` rule as a follow-up in that repository.
- **After part 5**: `jazzy` is merged into `rolling` by hand. `coverage_assessment/package.xml` conflicts there (against #182's `lifecycle_msgs` `<depend>`), together with the two files above; one Rolling build and test of the merge result is run, and `test_grid_window.cpp` (`tf2_ros::StaticTransformBroadcaster`) and the `test_depend` are fixed there if Rolling needs it.

## Prior Art

Nothing new is built: this imports reviewed-by-reading field commits. Looked at: the field commits, the inventory note, the demo report, GitHub's current node file (lifecycle restructure). Taken: the field code as written. Rejected: cherry-picking (hashes would change) and a Rolling build as the gate.

## Serves

Goals file: none registered for the project. In practice the vessel `grid` collision-avoidance window and coverage scoring; design document: none.

## Design Picture

No change to a design document (the project has none). The README carries the parameter documentation and is checked in step 4.

## Principles Self-Check

| Principle | Consideration |
|---|---|
| Only what's needed | The queue-depth default is the owner's call; the alternative is a one-line commit; no extra hardening beyond real inputs. |
| Keep one current design | README and code comments are edited with any default change (Option A list). |
| A change is not done until its consequences are updated | README merged-region check (step 4); follow-up edits listed for Option A. |
| Review of vessel code | Both commits change a vessel node; checklists above; CI is the only build gate and the plan says what it does not cover. |

## ADR Compliance

| ADR | Triggered | How addressed |
|---|---|---|
| ADR-0013 progress entries | Yes | `## Plan Authored` entry; later entries per phase. |
| ADR-0002 worktree isolation | Yes | Work stays in the issue worktree. |

## Consequences

| If we change... | Also update... | Included in plan? |
|---|---|---|
| Soundings default depth | README table and reset paragraph, descriptor text, test expectations | Yes (Option A list) |
| `cube_bathymetry_node.hpp` members hunk | parts 2 and 3 conflicts later in the same file | Yes, noted per part |
| Parameters `window_frame`, `grid_publish_interval` | launch files of the demo (other repository) | No; the demo repository already sets them |

## Open Questions

- Owner, at publish: soundings queue depth default 5 or 100 (evidence above).
- Owner: should `window_frame` and `grid_publish_interval` be `read_only` (they take effect only at configure)? Proposed as a small follow-up if the review confirms.
- The scratch clone under `/tmp/.../scratchpad/import` is the source of the field commits; if it is cleaned before the merge, re-import from the field server.

## Estimated Scope

Five pull requests; part 1 is a single pull request of two commits, one conflict, and review follow-ups.
