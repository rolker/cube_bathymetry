---
issue: 188
---

# Issue #188 — Field import: cube_bathymetry (2026-10-23), grid window, soundings queue, ingest report, publish thread, coverage reset gate and drying rule

## Issue Review
**Status**: complete
**When**: 2026-11-30 14:58 -05:00
**By**: Claude Code Agent (claude-sonnet-5-5)

**Issue**: #188

### Scope Assessment

**Well-scoped?** Yes, as a six-slice import. Each slice is one reviewable pull request and the order is the field branch's own commit order. Checked by trial merges (`git merge-tree`, then a sequential merge of each prefix into a scratch clone of `origin/jazzy`, keeping both sides of each conflict): every prefix merges with only the conflicts listed below. Not checked by build, because Jazzy cannot be built on this machine.
**Right repo?** Yes. All eight commits touch only `cube_bathymetry` and `coverage_assessment`, plus root docs (`README.md`, `AGENTS.md`).
**Serves**: none written down (the project keeps no goals file registered); in practice the vessel `grid` collision-avoidance window and coverage scoring.
**Design picture?** No change to a design document; the project has none. The drying rule (slice 6) changes what `area_covered` means; the `marine_interfaces` message comments still state the old rule (the field commit's own README says so).
**Dependencies**: none on other issues. Between slices, the documented dependencies hold in the field order: `e73ad6a` reads `soundings_queue_depth_` that `6f2f48a` adds (it needs it to print "~N of depth D queued"); `7913170` only extends the phases the report already lists (publish, ca_grid, tiles); the report's header comment mentions "the grid publish worker" before slice 4 lands, a harmless forward reference in a comment. No later commit repairs a test an earlier one adds: the only removed test line across `6f2f48a`, `e73ad6a`, `7913170` is one comment line, and each slice adds its own tests (`test_grid_window` cases, `test_ingest_stats`, `test_publish_worker`).

**Conflicts by slice** (each prefix merged into `origin/jazzy` = `5da5db9`, which has not moved since this morning; `rolling` = `07fcf2b`, also unchanged):

| Slice | Commits | Conflicts on `jazzy` |
|---|---|---|
| 1 | `7f2fbdd` | none (clean) |
| 2 | `6f2f48a` | `cube_bathymetry/src/cube_bathymetry_node.hpp`, members hunk: GitHub's `ScopeExit` and `clearBackscatterAndGainState()` against the queue-depth constants and `usableQueueDepthOrDefault()`; keep both |
| 3 | `e73ad6a` | `cube_bathymetry/CMakeLists.txt`, test block: GitHub's four tests against `test_ingest_stats`; keep both |
| 4 | `7913170` | `cube_bathymetry/src/cube_bathymetry_node.hpp`, includes hunk (`build_fingerprint.h` against `coalescing_worker.h`); keep both. The rest of the file auto-merges, which is why the lifecycle placement needs a reading |
| 5 | `31aea50`, `f874ba2` | none |
| 6 | `fef36ef`, `ff47b98` | none |

The third conflict the issue names, `coverage_assessment/package.xml`, does NOT conflict on GitHub `jazzy`: the reset gate adds one `test_depend rosgraph_msgs` line after a line `jazzy` has not changed. It conflicts only against `rolling` (where #182 made `lifecycle_msgs` a `<depend>`), so it lands in the hand merge of `jazzy` into `rolling`, together with the same two files. The issue text should say two files on `jazzy`.

**Rolling build of a `jazzy`-based branch**: not a meaningful gate. The `rolling` branch carries port fixes that `jazzy` lacks (for instance the `TransformListener(*tf_buffer_, this)` in `cube_bathymetry_node.hpp:364`, and the `coverage_assessment` port of #182), so a Rolling build of a `jazzy` branch would fail or pass for reasons unrelated to the slice. Jazzy CI is the check for these pull requests. The useful Rolling check is the build and test of the result of the hand merge of `jazzy` into `rolling`, once, after slice 6 (or after each slice if the owner wants it small). The field code's own Rolling-risk spots are `test_grid_window.cpp:58,205` (`tf2_ros::StaticTransformBroadcaster`) and the new `test_depend`.

### Principle Alignment

| Principle | Status | Notes |
|---|---|---|
| Only what's needed | OK | The demo found the worker thread did not keep ingest from stalling at large grids (30,916 soundings lost once a publish took about 0.5 s). It is still an owner decision at slice 4 whether it defaults on; the plan should keep the default changeable by a one-line edit and say what the owner is shown. |
| Keep one current design | Watch | Slice 6 changes what `area_covered` means; the `marine_interfaces` message comments (another repository) still state the old rule. Name that follow-up in slice 6's description; the owner decides the rule there. |
| A change is not done until its consequences are updated | Watch | The `README.md` root and `coverage_assessment/README.md` carry the field docs; check they still match after the conflict resolutions on `jazzy` (60 GitHub commits touched `README.md`). |
| Enforcement hierarchy / review of vessel code | Action needed | Slice 4 adds a thread to a vessel node, and the node file auto-merges against 22 GitHub commits that restructured configure/cleanup (`ScopeExit`, `clearBackscatterAndGainState()`, failed-configure cleanup). The plan must include re-reading the worker's quiesce and stop points (`on_deactivate`, the reset service, `releaseConfiguredEntities` before `grid_publisher_.reset()`, the destructor, reconfigure) against those new lifecycle paths, not trusting the auto-merge. |

### ADR Applicability

| ADR | Triggered | Notes |
|---|---|---|
| ADR-0013 progress.md entries | Yes | This entry; the `.agent/work-plans/` records ride in each pull request. |
| ADR-0002 worktree isolation | Yes | Work is in the issue worktree. |
| Others | No | No workspace infrastructure changes. |

### Consequences

- Each slice says `Part of #188` and carries its `.agent/work-plans/` records.
- After the last slice, `jazzy` is merged into `rolling` by hand: the same two conflicts plus `coverage_assessment/package.xml`.
- Slice 2 (queue depth default 5 or 100), slice 4 (`publish_thread` default) and slice 6 (drying rule) each wait for the owner's decision at their own checkpoint.

### Recommendations

- Correct the issue text: on current `jazzy` (`5da5db9`) two files conflict, not three. `coverage_assessment/package.xml` conflicts only in the later hand merge into `rolling`. Per slice: slice 2 the `cube_bathymetry_node.hpp` members hunk, slice 3 the `cube_bathymetry/CMakeLists.txt` test block, slice 4 the `cube_bathymetry_node.hpp` includes hunk; slices 1, 5 and 6 are clean.
- Slice 4 (`7913170`): after resolving the includes hunk, re-read the worker's quiesce and stop points against GitHub's restructured configure and cleanup paths (`ScopeExit`, `clearBackscatterAndGainState()`, failed-configure cleanup) and say in the pull request that this was done; the auto-merge of the rest of the file is not evidence.
- Treat Jazzy CI as the only check for the `jazzy`-based pull requests; do not run a Rolling build of them as a gate. Build and test the result of the `jazzy` into `rolling` hand merge once, and fix `test_grid_window.cpp` (`tf2_ros::StaticTransformBroadcaster`) and the `package.xml` `test_depend` there if Rolling needs it.
- The plan may take slices 1 and 2 together to save a loop (`7f2fbdd` +429/-15, `6f2f48a` +107/-5, adjacent, one test file); the cost is that the owner's queue-depth default decision then rides in the same pull request as the clean window-frame slice and the first conflict. Slices 3 to 6 do not pair well: 3 takes the CMake conflict, 4 is the vessel-thread review, 6 is a rule decision.
- In slice 6's description, name the `marine_interfaces` message comments that still state the old `area_covered` rule as a follow-up in that repository.

### Actions
- [ ] Slice 4 adds a thread to a vessel node, and the node file auto-merges against 22 GitHub commits that restructured configure/cleanup (`ScopeExit`, `clearBackscatterAndGainState()`, failed-configure cleanup). The plan must include re-reading the worker's quiesce and stop points (`on_deactivate`, the reset service, `releaseConfiguredEntities` before `grid_publisher_.reset()`, the destructor, reconfigure) against those new lifecycle paths, not trusting the auto-merge.
- [ ] Correct the issue text: on current `jazzy` (`5da5db9`) two files conflict, not three. `coverage_assessment/package.xml` conflicts only in the later hand merge into `rolling`. Per slice: slice 2 the `cube_bathymetry_node.hpp` members hunk, slice 3 the `cube_bathymetry/CMakeLists.txt` test block, slice 4 the `cube_bathymetry_node.hpp` includes hunk; slices 1, 5 and 6 are clean.
- [ ] Slice 4 (`7913170`): after resolving the includes hunk, re-read the worker's quiesce and stop points against GitHub's restructured configure and cleanup paths (`ScopeExit`, `clearBackscatterAndGainState()`, failed-configure cleanup) and say in the pull request that this was done; the auto-merge of the rest of the file is not evidence.
- [ ] Treat Jazzy CI as the only check for the `jazzy`-based pull requests; do not run a Rolling build of them as a gate. Build and test the result of the `jazzy` into `rolling` hand merge once, and fix `test_grid_window.cpp` (`tf2_ros::StaticTransformBroadcaster`) and the `package.xml` `test_depend` there if Rolling needs it.
- [ ] The plan may take slices 1 and 2 together to save a loop (`7f2fbdd` +429/-15, `6f2f48a` +107/-5, adjacent, one test file); the cost is that the owner's queue-depth default decision then rides in the same pull request as the clean window-frame slice and the first conflict. Slices 3 to 6 do not pair well: 3 takes the CMake conflict, 4 is the vessel-thread review, 6 is a rule decision.
- [ ] In slice 6's description, name the `marine_interfaces` message comments that still state the old `area_covered` rule as a follow-up in that repository.

## Checkpoint
**Status**: complete
**When**: 2026-11-30 15:01 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: issue-actions
**Decision**: proceed

Asked: "Accept the review and plan the first part, and should that part be slice 1 alone or slices 1 and 2 together?" Owner's answer: "Slices 1 and 2 together (Recommended)". So part 1 is field commits `7f2fbdd` and `6f2f48a` in one pull request, and the `soundings_queue_depth` default (5 or 100) comes to him at that pull request's publish checkpoint; the issue is delivered in five pull requests. The issue text is corrected as the review asked (two conflicting files on `jazzy`, not three). The other actions are carried into the plan for their slices.

## Plan Authored
**Status**: complete
**When**: 2026-11-30 15:10 -05:00
**By**: Claude Code Agent (claude-sonnet-5-5)
**Plan**: `.agent/work-plans/issue-188/plan.md` at `241a957`

Five pull requests, each a prefix of the field branch merged with `jazzy`; part 1 (`7f2fbdd`, `6f2f48a`) is detailed: `git merge --no-ff 6f2f48a`, one conflict (node members hunk, keep both, resolution written out), field code verified in the right configure and cleanup steps, per-commit review checklists, and the owner's queue-depth evidence (5 or 100) with the one-line alternative. Jazzy CI is the only build gate (about 10 to 13 minutes, industrial_ci with ament linters); the new test needs ROS.

## Plan Review
**Status**: complete
**When**: 2026-11-30 15:54 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Verdict**: ready

**Issue**: #188 — Field import: cube_bathymetry (2026-10-23), grid window, soundings queue, ingest report, publish thread, coverage reset gate and drying rule
**Plan**: `.agent/work-plans/issue-188/plan.md` at `241a957`
**Branch**: `feature/issue-188`
**Serves**: "Goals file: none registered for the project. In practice the vessel `grid` collision-avoidance window and coverage scoring; design document: none." (checked: the project keeps no goals or design file; not a finding)

### Evaluation

| Dimension | Verdict | Notes |
|---|---|---|
| Scope | Good | Part 1 = `7f2fbdd` + `6f2f48a`, as the owner settled; parts 2 to 5 noted only, by design. |
| Issue alignment | Good | Carries every Issue Review action into its part (slice-4 lifecycle re-read, two conflicting files on `jazzy`, CI as only gate, `marine_interfaces` follow-up in part 5). |
| File targeting | Good | Trial merge (`git merge-tree HEAD 6f2f48a`) reproduced: README.md and CMakeLists.txt auto-merge, one conflict in `cube_bathymetry_node.hpp` lines 987-1031 of the merged file, exactly the hunk described. The resolution (ScopeExit, clearBackscatterAndGainState with its own `}`, then the constants and usableQueueDepthOrDefault closing on the shared `}`) is correct. |
| Consequences | Good | Option A edit list is complete (descriptor, comment, README row and reset paragraph, two tests). |
| Principle alignment | Good | Hardening kept proportionate; decision left to the owner with the alternative ready. Findings 1-3 sharpen the evidence and checklists. |
| ADR compliance | Good | ADR-0013, ADR-0002 only; met. |
| ROS conventions | Good | Lifecycle placement verified on the merged file: `window_frame`/`grid_publish_interval` declared in on_configure (merged 425-428) before the set-parameters callback (782); subscription created at 739 with `SensorDataQoS().keep_last(n)`, released at 1088 in `releaseConfiguredEntities()`, rebuilt on reconfigure; `pingCallback` gated on ACTIVE. |

### Findings

1. **[Principle alignment / owner evidence] (medium)** — The tf reading is right and should go to the owner, but it understates the effect. Verified: `tf_buffer_ = std::make_unique<tf2_ros::Buffer>(get_clock())` (merged line 536) takes tf2's default 10 s cache; `lookupAtOrLatest` (2965) catches `tf2::ExtrapolationException` (which is what a stamp older than the oldest dynamic-segment sample raises) and retries at `tf2::TimePointZero`, i.e. the latest transform; `pingCallback` (2995) uses it at the cloud's stamp. So a cloud that waits more than about 10 s is georeferenced with the latest (current) transform. Add to the decision summary: (a) the whole latest transform is used, so heading, roll and pitch are wrong too, not just position; across a swath, a roll or heading mismatch gives wrong depths and positions growing with beam angle, worse than "2 m per second of wait"; (b) those soundings go into the CUBE hypotheses, the draft store and the collision-avoidance `grid` and stay there until a reset; (c) the risk belongs to the fallback, not to the depth: any cloud arriving more than 10 s late hits it, and it can be removed independently of the default (reject clouds older than the buffer's cache instead of using the latest, or size the cache to depth / rate). Say the decision summary is "depth plus, optionally, this guard", so the owner does not read depth 5 as the only way to avoid misplacement.
2. **[Review checklist, 7f2fbdd] (medium)** — `grid_publish_interval` also gates `evictColdTiles()` (merged lines 3175-3184: eviction runs only when a publish is due). The validator accepts up to `kMaxTimerIntervalSeconds` = 86400 s, so a long interval silently suspends the RAM bound that ADR-0001/#70 depends on. Add to the checklist: is eviction coupled to the publish interval on purpose, and is the upper limit sane for a vessel (or should eviction run on its own cadence)? The checklist currently checks only the short end.
3. **[Review checklist, 7f2fbdd] (minor)** — The checklist covers a `window_frame` that never appears on TF but not a valid frame set by mistake on a vessel (e.g. `map` or a static survey-area frame in a vessel launch): the collision-avoidance window then stays fixed while the hull leaves it, with no warning. Add: is the centre frame logged at configure, and does the README say not to set `window_frame` on a node whose `grid` feeds collision avoidance for one hull?
4. **[Loose ends] (minor)** — `ROS_DOMAIN_ID` 87: not three tests but every test using `CUBE_ISOLATED_TEST_ENV` (test_node_lifecycle, test_grid_window, test_reset_cube_nodes and the pytests at merged CMakeLists lines ~571-597) share it. ctest runs one package's tests serially, and industrial_ci's colcon test is sequential by default (`PARALLEL_TESTS` unset in `ci.yml`), so there is no collision in CI; close this loose end with that reason. `read_only` for `window_frame` / `grid_publish_interval`: the README table already has a "When read: configure" column, so the doc half is done; leave read_only as the owner's follow-up, honestly left.
5. **[Verification] (minor)** — CI description verified against `.github/workflows/ci.yml`: one job, `ros-industrial/industrial_ci@master`, ubuntu-24.04, `ROS_DISTRO: jazzy`, GHCR image, `upstream.repos`, ccache; no extra test args. Recent pull_request runs took 10.5 to 18 minutes (the 2026-11-23 part-1 backport ran ~18 min), so "10 to 13" is a little low. Also `jazzy` has no branch protection (API: "Branch not protected"), so CI passing is not enforced at merge; the host must check it before `merge_pr.sh`.
6. **[Owner evidence arithmetic] (nit)** — Tables check out (staleness = depth / rate; 32 B x beams per cloud). The depth-10000 column mixes units slightly (256 beams: 78 MiB, 512: 156 MiB, shown as 80 and 160); harmless.

### Summary

The plan is ready. The trial merge, the conflict resolution and the lifecycle placement all hold on the merged file. The tf reading is correct (10 s default cache in this node; older clouds get the latest pose). Finding 1 should be folded into the PR's decision summary so the owner sees the full effect and that a guard separate from the depth exists. Findings 2 and 3 add real CA/RAM risks to the review checklist.

### Recommended Actions

- [ ] Fold finding 1 (attitude too, permanence, CA grid, guard independent of depth) into the `## Decision summary` of the part 1 pull request.
- [ ] Add to the `7f2fbdd` checklist: eviction coupled to `grid_publish_interval` and the 86400 s upper limit (finding 2); a valid but wrong `window_frame` on a vessel (finding 3).
- [ ] Close the domain-87 loose end with the serial-test reason; record `read_only` as left to the owner (finding 4).
- [ ] Before merge, confirm CI passed by hand (no branch protection on `jazzy`); expect 10 to 18 minutes (finding 5).

## Checkpoint
**Status**: complete
**When**: 2026-11-30 16:45 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: plan
**Decision**: proceed

Asked: "Proceed to implementation with F2 to F6 given to the implementer as corrections?" Owner's answer: "Proceed (Recommended)". Asked also: "Should this pull request also add a guard that drops a sounding cloud older than the transform history, with a counted warning, instead of placing it with the latest transform?" Owner's answer: "Add the guard here (Recommended)". So the implementation adds, as a follow-up commit with a test, a guard in the ping path: a cloud whose stamp is older than the tf buffer's history is dropped and counted, not georeferenced with the latest transform. The `soundings_queue_depth` default (5 or 100) is still his at the publish checkpoint.

## Implementation
**Status**: complete
**When**: 2026-11-30 16:54 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Branch**: feature/issue-188 at `728be5b`

Part 1 only (`7f2fbdd`, `6f2f48a`).

- `e6f2703`: merge of field `6f2f48a` (brings `7f2fbdd`), hashes kept. One conflict in `cube_bathymetry_node.hpp`, resolved as planned: `ScopeExit`, `clearBackscatterAndGainState()` with its own `}`, then the queue-depth constants and `usableQueueDepthOrDefault()` on the shared `}`. `soundings_queue_depth` default stays 100 (the owner decides 5 or 100 at publish).
- `5eac06a`: configure logs the `grid` window centre (frame, whether it follows the vessel, radius, interval); README warns not to set `window_frame` on a node whose `grid` feeds collision avoidance for one hull (plan review finding 3).
- `728be5b`: the owner's guard. Ping path uses `lookupForPing`: after an extrapolation failure it compares the cloud stamp with the chain's latest common time (the `TimePointZero` lookup's stamp); at least `getCacheLength()` (10 s) behind means the pose was pruned, so the cloud is dropped, counted (`pings_dropped_older_than_tf_history_`) and a 5 s throttled WARN names how far behind, the buffer length and the total. Newer stamps, start-up stamps less than one cache length behind, and static-only chains keep the old behaviour; other `lookupAtOrLatest` callers unchanged. Verified against geometry2 `jazzy` source (tf2 `cache.cpp`, `buffer_core.cpp/.hpp`, fetched read-only from GitHub) and Rolling headers. Three tests in `test_grid_window.cpp`; README paragraph under Soundings ingest.
- Draft review: defaults keep today's behaviour (tests confirm); the coherence WARN depends on radius only, so it covers either centre; eviction is LRU, so a fixed whole-area window larger than `max_resident_tiles` can evict window tiles (with `draft_dir`), but the configure WARN says so. Not fixed here, reported as proposed issue text: eviction is gated by `grid_publish_interval` (up to 86400 s suspends the RAM bound), and a backward stamp jump stops publish and eviction until stamps catch up (a naive fix is wrong for a multi-vessel node whose clocks differ). `read_only` for the two window parameters left to the owner (README already says "configure"). Domain 87: no change (serial tests).
- Local check (Rolling, not a gate): `build.sh` fails only at `test_grid_window.cpp` line 185, `StaticTransformBroadcaster(helper_)`, the Rolling port issue the plan predicted; branch not patched. The node and `test_node_lifecycle` targets build; `test_node_lifecycle` passes. A scratch copy of `test_grid_window.cpp` with the one-line Rolling fix (not committed) ran 18/18 OK, and a mutation that disables the guard fails the old-cloud test. ament_uncrustify and ament_cpplint are clean on both changed files.

## Local Review (Pre-Push)
**Status**: complete
**When**: 2026-11-30 19:17 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Verdict**: changes-requested

**Branch**: feature/issue-188 at `b8df1b3`
**Base**: origin/jazzy
**Depth**: Deep (reason: ~1060 lines; new safety-relevant ingest guard on the collision-avoidance node's ping path)
**Must-fix**: 1 | **Suggestions**: 6
**Round**: 1 | **Ship**: continue — round 1: 1 must-fix; first round always re-reviews after fixes

Specialists: static (cppcheck clean on node header and test; ament linters per implementer), governance, plan drift (none: merge resolution and lifecycle placement match plan steps 1-3), Claude adversarial (fresh subagent), cross-model gemini + codex (both complete). Rolling: `cube_bathymetry_node` target up to date at this HEAD; tests not re-run. tf2 semantics read from geometry2 `jazzy` (buffer_core.cpp getLatestCommonTime, cache.cpp pruneList/insertData, buffer_core.hpp:314 getCacheLength, exceptions.hpp). No Jazzy compile concern found.

Not findings (deferred/owned by the owner per handoff): eviction tied to the publish cadence and the 86400 s cap (codex 2); read_only for window_frame/grid_publish_interval; a future-stamped cloud pinning `last_grid_publish_time_` (codex 3, gemini 2) is the same cursor mechanism as the drafted backward-jump follow-up: add that case to it.

### Findings
- [x] (must-fix) Stale-cloud guard keeps clouds whose pose was pruned when the chain has two or more dynamic edges at different rates (or a sparse/jittery pose source): `TimePointZero` gives min(latest) over edges, so a cloud that failed backward on the fast edge passes `behind < cache` and is placed with the latest common pose, up to ~cache length wrong. Not a regression vs the old fallback, but the owner's rule ("older than the history: drop") is not met and the doc comment's "less than one cache length older = start-up" over-claims. Decide per edge (e.g. `tf2::BackwardExtrapolationException`, present on Jazzy and Rolling, plus the newest edge's latest, or walk the chain), fix comment and README paragraph, add a two-edge test (dynamic earth->odom lagging, dynamic odom->base_link, static sensor child) — `cube_bathymetry/src/cube_bathymetry_node.hpp:3052` (Claude adversarial, gemini 1, codex 1)
- [x] (suggestion) Clock skew of at least the cache length between sonar and pose hosts now drops every cloud (old code placed them near-correctly with the latest pose); the WARN blames "falling behind": name clock skew as the other cause — `cube_bathymetry/src/cube_bathymetry_node.hpp:3087`
- [x] (suggestion) A `window_frame` that never resolves (typo, missing static broadcaster) publishes the full resident set forever (dense bounding box of possibly far-apart tiles); for an explicitly set frame consider withholding the window or a louder, distinct WARN — `cube_bathymetry/src/cube_bathymetry_node.hpp:1550` (codex 4)
- [x] (suggestion) README delivery bound "at most one interval plus one ping period" holds only with continuous pings, successful publishes and monotonic stamps (pings stop, skipped publish still advances the cursor, future stamp); state it as a cadence in message stamps with those conditions — `README.md:93` (codex 6, adversarial 5)
- [x] (suggestion) A fixed window covered by the budget can still lose tiles to eviction when boats survey outside it (eviction ranks by activity sheet-wide); say so beside the coherence note — `README.md:95` (codex 5)
- [x] (suggestion) Tests: `StaticWindowFrameFixesTheWindowAndIgnoresTheVessel` can pass on an empty grid at (0,0) (assert non-zero extent or move `demo_survey` off `demo_map`); `StaticChainIsNeverDroppedAsOld` passes by construction (the mixed dynamic-base_link/static-sensor case is untested) — `cube_bathymetry/test/test_grid_window.cpp:338` (gemini 3, adversarial 6)
- [x] (suggestion) Pre-existing, propose an issue: the latest-transform fallback has no forward age limit, so a stopped pose source places every new cloud (and freezes the window) at the last pose indefinitely — `cube_bathymetry/src/cube_bathymetry_node.hpp:3029` (adversarial 3) (deferred: pre-existing; proposed follow-up issue text in the Implementation entry, not opened (host decides))

## Implementation
**Status**: complete
**When**: 2026-11-30 19:29 -05:00
**By**: Claude Code Agent (claude-opus-5-5)

**Branch**: feature/issue-188 at `f94ff4e`
**Addressed**: Local Review (Pre-Push) at `b8df1b3` (2026-11-30 19:17 -05:00)
**Commits**: 3137fd7, 1b863d3, cdc2613, e20747e, 15d8b13, 4f329a1, f94ff4e

### Actions
- [x] (must-fix) stale-cloud guard decided per transform — `cube_bathymetry/src/cube_bathymetry_node.hpp` lookupForPing (3137fd7). `tf2::BackwardExtrapolationException` at the stamp: drop. Any other `tf2::ExtrapolationException` (forward, or a one-sample edge: `NoDataForExtrapolationException`): look up at `TimePointZero`; latest common time after the stamp: drop (the failing edge has no sample at or before it); before it: latest-transform fallback as before. Backward on one edge and forward on another is never placed (the lookup at C fails too). Start-up decided: a cloud before the first pose sample is dropped (tf2 cannot tell pruned from never received; neither has a pose); one count, the WARN names both causes; existing start-up test renamed `NewerCloudKeepsTheFallbackAndStartUpCloudIsDropped` and now expects the drop. New tests `SinglePoseSampleDecidesBySide`, `CloudBeforeOneTransformsHistoryIsDroppedInAMixedChain` (lagging dynamic earth->dyn_odom, current dyn_odom->dyn_base, static dyn_base->dyn_sonar). Doc comment and README paragraph rewritten. Verified on geometry2 `jazzy` (read-only): tf2 cache.cpp findClosest, buffer_core.cpp walkToTopParent/lookupTransform/getLatestCommonTime, static_cache.cpp, exceptions.hpp, tf2_ros buffer.cpp; `rolling` branch and Rolling's installed tf2/exceptions.hpp the same.
- [x] (suggestion) WARN names clock skew between sonar and pose hosts — `cube_bathymetry/src/cube_bathymetry_node.hpp`, `README.md` (1b863d3)
- [x] (suggestion) unresolved explicit `window_frame`: distinct ERROR (5 s throttle) saying the full resident set is published until it resolves; published content unchanged — `cube_bathymetry/src/cube_bathymetry_node.hpp` publishCaGrid, `README.md` (cdc2613)
- [x] (suggestion) README publish bound restated as a cadence in message stamps with its conditions — `README.md` (e20747e)
- [x] (suggestion) README: a covered fixed window can still lose tiles to eviction — `README.md` (15d8b13)
- [x] (suggestion) tests: fixed-window grid must have non-zero extent; mixed dynamic/static chain covered by the new two-edge test — `cube_bathymetry/test/test_grid_window.cpp` (4f329a1)
- [x] (suggestion) forward age limit on the latest fallback — `cube_bathymetry/src/cube_bathymetry_node.hpp` (deferred: pre-existing; follow-up issue text proposed to the host, with the eviction-gated-by-publish and stamp-jump items, not opened) (f94ff4e)

### Checks (Rolling, not a gate; Jazzy CI is)
- `make -j4 cube_bathymetry_node test_node_lifecycle` in sensors_ws/build/cube_bathymetry: built; `test_node_lifecycle`: `[  PASSED  ] 68 tests.`
- Scratch copy of test_grid_window.cpp with the one-line Rolling fix `(*helper_)`, compiled from the build's compile/link commands, never committed and deleted: `[==========] 20 tests from 3 test suites ran.` `[  PASSED  ] 20 tests.`
- Mutation restoring the old rule (no Backward catch, drop only at >= cache length): `NewerCloudKeepsTheFallbackAndStartUpCloudIsDropped`, `SinglePoseSampleDecidesBySide` and `CloudBeforeOneTransformsHistoryIsDroppedInAMixedChain` FAIL; scratch header deleted.
- ament_uncrustify and ament_cpplint clean on both changed source files.

## Local Review (Pre-Push)
**Status**: complete
**When**: 2026-11-30 19:36 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Verdict**: changes-requested

**Branch**: feature/issue-188 at `b13afb0`
**Base**: origin/jazzy
**Depth**: Deep (reason: whole-branch diff ~1240 lines; safety-relevant ingest guard on the collision-avoidance node's ping path; fix round reviewed at the whole-diff tier)
**Must-fix**: 1 | **Suggestions**: 2
**Round**: 2 | **Ship**: recommended — round 2: 1 mechanical must-fix (prev 1), not rising; fix and ship rather than another full round

Specialists: static (ament_uncrustify, ament_cpplint, cppcheck on the node header and test: clean), governance, plan drift (none beyond the owner-requested guard, recorded at the plan checkpoint), adversarial by the lead (the round's focus: lookupForPing; not a separate fresh subagent this round), cross-model gemini + codex (both complete, EXIT=0). Rolling, not a gate: `make -j4 cube_bathymetry_node test_node_lifecycle` built, `test_node_lifecycle` 68 passed; scratch copy of test_grid_window.cpp with the one-line `(*helper_)` Rolling fix, compiled from the build's flags, 20 of 20 passed, scratch deleted. Jazzy not compiled here; no Jazzy compile concern found (`BackwardExtrapolationException`, `NoDataForExtrapolationException` in jazzy exceptions.hpp; `getCacheLength()` at jazzy buffer_core.hpp:314; lookupTransform throws by error code, buffer_core.cpp:806-818).

tf2 spot-check (geometry2 `jazzy`, read-only): cache.cpp findClosest gives NoData for one stored sample at any other stamp, Backward for two or more and a stamp before the oldest, Forward after the newest; pruneList is relative to that edge's own newest. getLatestCommonTime takes min over non-static edges' newest (StaticCache returns TimePointZero, skipped). Both facts the rule rests on hold.

Guard on ordinary inputs (handoff questions): (a) a pose a few hundred ms late is forward on the pose edge, so C < stamp and the fallback is kept; confirmed. Drops in a healthy boat are limited to clouds processed after a pose edge's first (or first-after-a->10 s-gap) sample but stamped before it: at start-up, the clouds stamped within the first fix's delivery latency (at 20 Hz and 300 ms, about 6), once per start and once per pose outage longer than the cache length. Clouds that arrive before any pose exists were already dropped by the old code (no transform). A pose that publishes once and again much later: clouds in between get the frozen-pose fallback (pre-existing, the drafted follow-up); when the second sample arrives after >10 s, only the clouds still queued that predate it are dropped. (b) A slow dynamic edge with one sample newer than the stamp drops only clouds stamped before that sample: a blip at each new sample of an edge slower than the cache length, not persistent. The field chain (mru_transform: earth->map, map->odom, map->base_link_north_up at position stamps; base_link_north_up->base_link at orientation stamps) has no such edge. (c) `earth` is the lookup target and the root of that chain; the argument needs only that earth is an ancestor of the cloud frame, which holds.

Cross-model items judged not findings: eviction gated by grid_publish_interval and the 86400 s cap (gemini 2, codex 2: deferred, owner knows); unresolved window_frame publishing the full resident set (codex 3: round-1 suggestion decided as a distinct ERROR; same full-set fallback as before the first vessel fix); have_vessel_pos_ kept across reconfigure (gemini 5: false, adoptSession clears it at configure, node.hpp:2532); domain 87 (codex 5: closed at plan review, serial tests); read_only (gemini 6: owner's). Zero-stamped cloud (gemini 3, codex 4): stamp 0 is TimePointZero, so the latest pose is used; pre-existing (old lookupAtOrLatest did the same), not an ordinary input; add to the drafted follow-up, not a finding here.

### Findings
- [x] (must-fix) Race between the two lookups: the TransformListener has its own spin thread (make_transform_listener.hpp:63), so a pose sample newer than the stamp can land between the forward-failing lookup at the stamp and the TimePointZero lookup; C > stamp then classifies an interpolable fresh cloud as older than history, drops it, counts it and logs a WARN pointing at time sync. Every cloud in the ordinary #36 case (pose slower than sonar) enters this window. Fix: when the first failure was not Backward and C > stamp, retry the lookup at the stamp once and use it if it succeeds — `cube_bathymetry/src/cube_bathymetry_node.hpp:3084` (gemini 1, codex 1, lead)
- [x] (suggestion) The mixed-chain test's 1018 s cloud asserts only the drop counter, which a `kNone` regression also passes; assert ingest (an untouched tile, or an ingest counter) — `cube_bathymetry/test/test_grid_window.cpp:551` (gemini 4, codex 6, lead)
- [x] (suggestion) Add a zero-stamped cloud (stamp 0 = TimePointZero, placed at the latest pose, also bypasses the publish throttle while the cursor is 0) to the drafted follow-up issue text — `cube_bathymetry/src/cube_bathymetry_node.hpp:3065` (gemini 3, codex 4) (deferred: pre-existing (the old lookupAtOrLatest did the same); added to the drafted follow-up issue text, restated in the Implementation entry, not opened (host decides))

Start-up consequence for the owner (publish checkpoint): clouds stamped before the pose source's first sample but processed after it arrives are now dropped and counted, where the old code placed them with the first pose; in practice the few clouds in flight within the first fix's delivery latency (about 6 at 20 Hz and 300 ms), once per node start and again after any pose outage longer than 10 s.

Note: cross-model left untracked review-gemini-*.md and review-codex-*.md in this folder.

## Implementation
**Status**: complete
**When**: 2026-11-30 20:04 -05:00
**By**: Claude Code Agent (claude-opus-5-5)

**Branch**: feature/issue-188 at `f6d3e22`
**Addressed**: Local Review (Pre-Push) at `b13afb0` (2026-11-30 19:36 -05:00)
**Commits**: 4ccd630, 5f1823d, 98749c2, f6d3e22

### Actions
- [x] (must-fix) race between the two lookups — `cube_bathymetry/src/cube_bathymetry_node.hpp` lookupForPing / decidePingTransform, `README.md`, `cube_bathymetry/test/test_grid_window.cpp` (4ccd630). The decision is factored into a static template `decidePingTransform(lookup, stamp, out, behind_s)` (lookup(false) at the stamp, lookup(true) at `tf2::TimePointZero`); lookupForPing passes a lambda over `tf_buffer_`. When the first failure was not `tf2::BackwardExtrapolationException` and the latest common time C is after the stamp, the lookup at the stamp is retried once. Retry succeeds: that transform (at the cloud's own stamp) is used, kFound. Retry throws backward: dropped (stamp before an edge's oldest sample). Retry throws anything else (an edge still holding one sample, now after the stamp: NoData; buffer cleared meanwhile): the existing rule, dropped, since C is after the stamp. The latest transform is held in its own variable and copied to `out` only on the C-before-stamp fallback, so `out` is written only on kFound: no path returns a transform from the wrong time. New test `PoseArrivingBetweenTheLookupsIsNotMistakenForAnOldCloud` drives the real node tf buffer through a lookup that adds the newer sample right after the first lookup fails (the race's interleaving, deterministically): found, 3 lookups, `out` stamped at the cloud's stamp; plus backward-first (dropped, no retry, 2 lookups) and one sample after the stamp (retry fails, dropped, 3 lookups). It proves the decision under that interleaving with tf2's real exceptions; it does not exercise the listener thread itself or prove anything about tf2_ros::Buffer's locking (each lookup is atomic in tf2; a sample landing between C and the retry only makes the retry succeed, and one landing after a C-before-stamp result leaves the previous behaviour, the latest transform).
- [x] (suggestion) mixed-chain 1018 s cloud must be ingested — `cube_bathymetry/test/test_grid_window.cpp` (98749c2): it goes through a second static mount at site B and must raise the resident tile count above the earlier clouds'.
- [x] (suggestion) zero-stamped cloud — `cube_bathymetry/src/cube_bathymetry_node.hpp` (deferred: pre-existing (the old lookupAtOrLatest did the same); added to the drafted follow-up issue text below, not opened (host decides)) (f6d3e22)

### Proposed follow-up issue (not opened)
Title: cube_bathymetry: stale-pose and stamp-cursor edge cases on the ping path
1. The latest-transform fallback has no forward age limit: a stopped pose source places every new cloud (and freezes the `grid` window) at the last pose indefinitely. Proposed: a forward age limit (parameter) beyond which the cloud is dropped and counted like the old-cloud guard.
2. Eviction is gated by `grid_publish_interval` (evictColdTiles runs only when a publish is due); the validator accepts up to 86400 s, which suspends the RAM bound of ADR-0001/#70. Proposed: run eviction on its own cadence, or cap the interval.
3. `grid_publish_interval` compares message stamps against `last_grid_publish_time_`: a backward stamp jump (bag replay loop, sim clock restart) stops publish and eviction until stamps catch up, and a future-stamped cloud pins the cursor ahead the same way. A naive fix (reset on any backward step) is wrong for a multi-vessel node whose clocks differ.
4. A zero-stamped cloud: stamp 0 equals `tf2::TimePointZero`, so lookupForPing's first lookup returns the latest transform and the cloud is placed at the latest pose, whatever its real time; and while the cursor is 0 (`last_grid_publish_time_.nanoseconds() == 0`) every zero-stamped cloud bypasses the publish throttle (it publishes and sets the cursor to 0 again). Proposed: drop and count a zero-stamped cloud.

### Checks (Rolling, not a gate; Jazzy CI is)
- `make -j4 cube_bathymetry_node test_node_lifecycle` in sensors_ws/build/cube_bathymetry: built; `test_node_lifecycle`: `[  PASSED  ] 68 tests.`
- Scratch copy of test_grid_window.cpp with the one-line Rolling fix `(*helper_)`, compiled from the build's flags, `ROS_DOMAIN_ID=87`, never committed and deleted: `[==========] 21 tests from 3 test suites ran.` `[  PASSED  ] 21 tests.`
- Mutations (scratch headers, deleted): retry disabled fails `PoseArrivingBetweenTheLookupsIsNotMistakenForAnOldCloud`; fallback returning kNone fails `CloudBeforeOneTransformsHistoryIsDroppedInAMixedChain` at the new ingest assertion (and `NewerCloudKeepsTheFallbackAndStartUpCloudIsDropped`).
- ament_uncrustify and ament_cpplint clean on cube_bathymetry_node.hpp and test_grid_window.cpp. Jazzy not compiled here; tf2 names used are unchanged from the previous round (`tf2::BackwardExtrapolationException`, `tf2::ExtrapolationException`, `tf2::TransformException`, `tf2::TimePointZero`, `tf2_ros::Buffer::lookupTransform` with `rclcpp::Time` and `tf2::TimePoint`).

## Local Review (Pre-Push)
**Status**: complete
**When**: 2026-11-30 20:12 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Verdict**: approved

**Branch**: feature/issue-188 at `7880bbc`
**Base**: origin/jazzy
**Depth**: Deep (reason: whole-diff classification, 1437 lines over 6 files, safety-relevant collision-avoidance output; round 3 scoped to 4ccd630 and 98749c2)
**Must-fix**: 0 | **Suggestions**: 1
**Round**: 3 | **Ship**: recommended — no must-fix findings; remaining suggestion can be applied or tracked

Traced every path through `decidePingTransform`: kFound comes only from a lookup at the stamp (first or retry) or from `out = latest` when C is at or before the stamp; a cloud inside every edge's history succeeds on the first lookup; at most one retry, no loop; every tf2 exception (Lookup, Connectivity, InvalidArgument, extrapolation subclasses) is caught, non-extrapolation on the first lookup gives kNone exactly as the base `lookupAtOrLatest`; a non-extrapolation failure on the retry is dropped and counted as older (rare, buffer-clear only). Healthy boat: identical to base except a pose arriving between the lookups now interpolates at the stamp. Verified on Rolling: `make -j4 cube_bathymetry_node test_node_lifecycle` builds (no new warnings), `test_node_lifecycle` 68 passed; a scratch copy of `test_grid_window.cpp` (Rolling `(*helper_)` fix only, deleted after) compiled with `-std=gnu++17 -Wall -Wextra -Wpedantic` (GCC 15; no GCC 13 here) and passed 21 with `ROS_DOMAIN_ID=87`. Jazzy CI is the gate. Cross-model (gemini, codex) completed; their remaining findings were settled/deferred items (read_only window params, unresolved window_frame full set, zero-stamped clouds, stamp jumps, eviction gated by publish interval), a false positive (`have_vessel_pos_` is reset at cube_bathymetry_node.hpp:2532), or pre-existing test-fixture timing outside this round's scope.

### Findings
- [ ] (suggestion) README says "A WARN on every cloud" where the WARN is throttled to one per 5 s two lines later; say "a steady WARN" — `README.md:134` (gemini 5)

## Checkpoint
**Status**: complete
**When**: 2026-11-30 20:19 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: publish
**Decision**: publish

Asked: "Publish now (push and open the pull request to `jazzy`), with F1 fixed in the first round after CI?", with the guard's start-up consequence stated (clouds stamped before the pose source's first sample are now dropped and counted: about 6 at 20 Hz with 300 ms of latency, once per node start and after a pose outage over 10 s). Owner's answer: "Publish (Recommended)", so the start-up drop stands. Asked: "Which default should `soundings_queue_depth` have?" Owner's answer: "100, as the field commit (Recommended)". Asked whether to open the follow-up issue (no forward age limit on the latest-transform fallback; eviction gated by the publish interval; backward or future stamp jumps; zero-stamped clouds); owner's answer: "Open it (Recommended)". Opened as 189. Round 3's one suggestion (README "A WARN on every cloud" where it is throttled) is fixed in the first round after CI.

## Integrated Review
**Status**: complete
**When**: 2026-11-30 20:32 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Reviews-read**: none

**PR**: #190 at `9164346`
**Sources**: 2 (Local Review (Pre-Push) @ `7880bbc` (covers 9164346 via bookkeeping), CI rollup). Outside reviewer: none; no hosted review and no conversation comment on the pull request, and Copilot was not requested because it answered today on another of the owner's pull requests that it could not review ("insufficient remaining quota").
**Cross-source confirmations**: 0
**CI**: all-pass

CI: `ROS 2 Jazzy (industrial_ci)` passed in 11m22s at 9164346 (run 46552510937), the first Jazzy compile of the merged node, the stale-cloud guard and the field's `test_grid_window.cpp`. Package ctest: `100% tests passed, 0 tests failed out of 54`; summary `2174 tests, 0 errors, 0 failures, 160 skipped`. `test_grid_window` itself ran on Jazzy (ctest `2/54 Test #2: test_grid_window ... Passed 15.81 sec`): `[==========] 21 tests from 3 test suites ran.` (12 GridWindow, 5 GridWindow/GridPublishIntervalFallback, 4 GridWindow/SoundingsQueueDepthFallback), `[  PASSED  ] 21 tests.`, among them `GridWindow.CloudBeforeOneTransformsHistoryIsDroppedInAMixedChain` OK (393 ms) and `GridWindow.PoseArrivingBetweenTheLookupsIsNotMistakenForAnOldCloud` OK (316 ms). So the guard's tests pass on Jazzy, matching the 21 run on Rolling in round 3.

Owner decisions at the publish checkpoint stand (not findings): `soundings_queue_depth` defaults to 100; the start-up drop stands; the follow-up is #189. The one suggestion is still present at the head (`README.md` lines 133-134 read "A WARN on every cloud with a steady ..."); the owner decided it is fixed in the first round after CI.

### Findings
- [x] (suggestion, Local Review (Pre-Push) @ `7880bbc`, covers head via bookkeeping) README says "A WARN on every cloud" where the WARN is throttled to one per 5 s two lines later; say "a steady WARN" — `README.md:134`

### False positives
None.

## Checkpoint
**Status**: complete
**When**: 2026-11-30 20:42 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: findings
**Decision**: address

Not asked again: the owner answered this at the publish checkpoint, before the pull request existed. Asked then: "Publish now (push and open the pull request to `jazzy`), with F1 fixed in the first round after CI?" His answer: "Publish (Recommended)". CI has since passed on `9164346` (Jazzy: `test_grid_window` 21 of 21, the package's 54 of 54, 2174 tests in the run with 0 failures). The one open box of the Integrated Review is F1: the README says "A WARN on every cloud" where the WARN is throttled.

## Implementation
**Status**: complete
**When**: 2026-11-30 20:42 -05:00
**By**: Claude Code Agent (claude-opus-5-5)

**PR**: #190 at `8abcfa7`
**Addressed**: Integrated Review at `9164346` (2026-11-30 20:32 -05:00)
**Commits**: 8abcfa7

### Actions
- [x] README said "A WARN on every cloud" where the stale-cloud WARN is throttled to one per 5 s; now "A steady WARN with a constant "s before the latest transform" points at time sync." — `README.md:133-134`

### Notes
- Re-read the whole stale-cloud paragraph (`README.md:117-141`) against `decidePingTransform` and `pingCallback` (`cube_bathymetry/src/cube_bathymetry_node.hpp:3086-3177`): per-transform decision from tf2's backward exception, one retry of the stamp lookup when the latest common time is after the stamp, drop of a cloud stamped before the first pose, latest-transform fallback kept only for a stamp at or after the latest transform, WARN throttle 5000 ms naming seconds behind, buffer length and dropped count, static chains never dropped. Nothing else in the paragraph is untrue; no further change.
- README-only change: no build or test run; CI runs after the host's push.

## Local Review
**Status**: complete
**When**: 2026-11-30 20:57 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Verdict**: approved

**PR**: #190 at `4a7e336`
**Depth**: Deep (reason: cold read, cross-model only: codex, per handoff)
**Must-fix**: 0 | **Suggestions**: 1

Codex ran alone (EXIT=0), given the title, URL and diff only. Its four findings, judged by the lead: three restate known, owner-decided or #189-tracked items and one part of the first is new. CI on `4a7e336`: ROS 2 Jazzy (industrial_ci) pass, 13m10s (run 46555600563). The README sentence from `8abcfa7` matches the code: the drop WARN is `RCLCPP_WARN_STREAM_THROTTLE(..., 5000, ...)` and carries "s before the latest transform".

### Findings
- [ ] (suggestion) NEW: `grid_publish_interval` also gates `~/tiles` dirty-tile publication (`publishBounded` -> `publishDirtyTiles`) and eviction, but its README row and the configure comment describe only `grid`; say that it sets the `~/tiles` cadence too — `README.md:93`, `cube_bathymetry/src/cube_bathymetry_node.hpp:3351`
- [x] (known, #189) Codex must-fix 1: eviction gated by the publish interval, up to 86400 s — `cube_bathymetry/src/cube_bathymetry_node.hpp:3351`
- [x] (known, owner decision) Codex must-fix 2: unresolved explicit `window_frame` projects the full resident set (Codex adds that far-apart tiles make a large dense allocation) — `cube_bathymetry/src/cube_bathymetry_node.hpp:1567`
- [x] (known, #189) Codex must-fix 3: zero-stamped clouds bypass the guard and the publish cursor — `cube_bathymetry/src/cube_bathymetry_node.hpp:3150`
- [x] (known, left to owner) Codex suggestion 4: `window_frame`/`grid_publish_interval` writable at runtime but read at configure — `cube_bathymetry/src/cube_bathymetry_node.hpp:428`

## Integrated Review
**Status**: complete
**When**: 2026-11-30 20:59 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Reviews-read**: none

**PR**: #190 at `4a7e336`
**Sources**: 2 (Local Review @ `4a7e336`, cold read, cross-model only: codex; CI rollup). Outside reviewer: none; no hosted review and no conversation comment on the pull request, and Copilot was not requested because it answered today on another of the owner's pull requests that it could not review ("insufficient remaining quota").
**Cross-source confirmations**: 0
**CI**: all-pass

CI: `ROS 2 Jazzy (industrial_ci)` passed in 13m10s at `4a7e336` (run 46555600563), confirmed with `gh pr checks 190`. The prior round's one suggestion (README "A WARN on every cloud") was fixed in `8abcfa7` and ticked; the Local Review (Pre-Push) @ `7880bbc` is stale for this head and its finding was already ruled on in the Integrated Review at `9164346`. Known and not a finding: Codex's memory-size angle on an unresolved explicit `window_frame` (two small patches 10 km apart project to roughly 800 MB of float layers at 1 m), which the owner may want to weigh; the full-resident-set fallback itself is an owner decision. Items already in #189 (no forward age limit on the latest-transform fallback, eviction gated by the publish interval, backward or future stamp jumps, zero-stamped clouds) are not re-listed.

The one suggestion is valid: in `pingCallback` the `grid_publish_interval_s_` gate calls `publishBounded()`, which runs both `publishCaGrid` and `publishDirtyTiles` (the `~/tiles` publisher, node line 562), then `evictColdTiles()`; the README row (line 93) and the configure comment (node lines 419-423) say only `grid`. Left open for the owner: fix here or add to #189.

### Findings
- [x] (suggestion, Local Review @ `4a7e336`) `grid_publish_interval` also gates `~/tiles` dirty-tile publication (`publishBounded` -> `publishDirtyTiles`) and eviction, but its README row and the configure comment describe only `grid`; say that it sets the `~/tiles` cadence too — `README.md:93`, `cube_bathymetry/src/cube_bathymetry_node.hpp:419` (deferred: carried to issue 189 (owner, merge answer))

### False positives
None.

## Checkpoint
**Status**: complete
**When**: 2026-12-01 07:48 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: findings
**Decision**: merge

Asked: "Merge pull request 190 into `jazzy` with a merge commit, with F1 and F2 added to follow-up issue 189 as a comment?" (F1: `grid_publish_interval` also sets the `~/tiles` cadence but the README row and the configure comment describe only `grid`; F2: an unresolved explicit `window_frame` publishes the whole resident set as one dense grid, roughly 800 MB for two small patches 10 km apart at 1 m), with CI passing on `4a7e336`, Copilot not requested (out of quota), and the Codex cold read approved. Owner's answer: "Merge; carry F1 and F2 to issue 189 (Recommended)". Posted on issue 189 as a comment. Issue 188 stays open: four parts remain.

## Checkpoint
**Status**: complete
**When**: 2026-12-01 07:58 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: plan
**Decision**: revise

Pull request #190 (part 1) merged into `jazzy` as `e91433d`; the issue stays open (`Part of #188`, four parts remain). Asked: "cube_bathymetry part 2 (the ingest report, `e73ad6a`): shall I start its plan?" Owner's answer: "2 yes". The plan details only part 1, so it is refreshed for part 2: field commit `e73ad6a`, the soundings drop and lag report.

## Plan Authored
**Status**: complete
**When**: 2026-12-01 08:01 -05:00
**By**: Claude Code Agent (claude-sonnet-5-5)
**Plan**: `.agent/work-plans/issue-188/plan.md` at `5ad1473`

Revision for part 2 (field `e73ad6a`, the soundings drop/lag report); part 1 marked delivered (#190, `e91433d`). Trial merge: four keep-both conflicts (CMakeLists test block, node.hpp after `lookupAtOrLatest`, two hunks of `test_grid_window.cpp`, README), no clash with part 1's guard because the field commit only wraps `pingCallback` in a new `soundingsCallback`. Plan adds a follow-up so guard drops (older than tf history, no transform) show per source in the report and trigger WARN, a review checklist for `e73ad6a` (including a likely false WARN for sonars slower than 2 Hz), and the Rolling check of `test_ingest_stats`.

## Plan Review
**Status**: complete
**When**: 2026-12-01 08:02 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Verdict**: ready

**Issue**: #188 — Field import: cube_bathymetry (2026-10-23), grid window, soundings queue, ingest report, publish thread, coverage reset gate and drying rule
**Plan**: `.agent/work-plans/issue-188/plan.md` at `5ad1473` (part 2 revision)
**Branch**: `feature/issue-188`

### Evaluation

| Dimension | Verdict | Notes |
|---|---|---|
| Scope | Good | One field commit (`e73ad6a`, +1130/-5, 7 files), four conflict resolutions, one small follow-up (drop counters) and one conditional follow-up (stall WARN). Right size for one pull request. |
| Issue alignment | Good | Part 2 of the owner's five-part split; parts 3 to 5 kept as short notes by design. |
| File targeting | Good | Trial merge reproduced (`git merge --no-ff --no-commit e73ad6a` in a throwaway worktree, merge base `6f2f48a`): exactly the four conflicting files the plan names; `ingest_stats.h`/`.cpp`/`test_ingest_stats.cpp` new, the library, install and node link lines auto-merge. |
| Consequences | Needs work | README report text has one claim that is false on the merged tree (finding 4); the follow-up's catch-path drop is missing (finding 2). |
| Principle alignment | Good | "Test what breaks": tests planned for each follow-up. Serves: "Goals file: none registered for the project. In practice the vessel `grid` collision-avoidance window and coverage scoring (losing soundings silently is what the report ends); design document: none." — acceptable for a project with no goals file. |
| ADR compliance | Good | ADR-0013 entries, ADR-0002 worktree; nothing else triggered. |
| ROS conventions | Good | Subscription QoS kept on the merged tree: `create_subscription<PointCloud2>("soundings", rclcpp::SensorDataQoS().keep_last(soundings_queue_depth_), [this](UniquePtr msg, const rclcpp::MessageInfo & info){ soundingsCallback(msg, info); })` (merged `cube_bathymetry_node.hpp:755`); the `MessageInfo` signature does not change QoS. Wall timer for the report, declared once at configure, timer created in `on_activate`, cancelled in `on_deactivate` and `releaseConfiguredEntities`. |

### Conflict resolutions checked (trial merge)

- CMakeLists test block: HEAD's four tests, then the field's two `test_ingest_stats` lines. Correct.
- `cube_bathymetry_node.hpp`: HEAD's `decidePingTransform` body ends at `return PingTransform::kFound;` with its `}` being the shared one after the markers; the field's block ends at `logIngestReport`'s `if/else` with the same shared `}`. Plan's resolution (add `  }` after HEAD's block) is correct.
- `test_grid_window.cpp`: hunk 1 identical structure (`return "?";` then shared `}`); hunk 2 two independent test groups. Correct.
- README: confirmed that the field's `ingest_report_interval` row lands after the guard paragraph in the merge result, and the table ends at the `soundings_queue_depth` row followed by a blank line and the best-effort paragraph. The row must move directly under the `soundings_queue_depth` row (before the blank line). Plan's resolution is correct.

### Findings

1. **[Issue alignment] minor** — The plan says the field commit "does not edit `pingCallback`". It does, at the tail: `e73ad6a` wraps `publishBounded()` and `evictColdTiles()` inside `pingCallback` with `phase_timings_.add("publish"/"evict", ...)` (field hunk `@@ -2720,11 +2842,15 @@`). The conclusion holds (the guard's early returns are untouched and the region auto-merges), but correct the sentence, and note that `callback busy` therefore includes publish and evict time.
2. **[Consequences] should-fix in the follow-up** — `pingCallback` has three whole-cloud early returns after `soundingsCallback` has counted the cloud as received, not two: `kNone`, `kOlderThanHistory`, and the `catch (const std::exception &)` "Could not read soundings cloud" return (missing field in the cloud). The third loses the whole cloud just as silently in the report. Count it with `recordDropped(source, unreadable)` too. Deliberately NOT counted: the inactive-state return (`soundingsCallback` does not record a sample when inactive, so it is neither received nor dropped: consistent), and the per-point non-finite drops (partial, already a throttled WARN with counts). Say both in the README sentence.
3. **[Approach] confirmed defect, fix in this pull request** — `IngestStats::record` counts a stall when the system-clock gap between two consecutive soundings callbacks exceeds a fixed `stall_threshold_s_` (0.5 s), and `logIngestReport` WARNs on `report.stalls > 0`. A sonar under 2 Hz (deep-water multibeam), a paused sonar or a gap between survey lines therefore WARNs every window with nothing lost. Note the plan's proposed fix does not fit the code as written: the callback gap is measured across ALL sources on the one subscription, not per source, so "the source's median period" is not the right reference with several boats or sonars. A simpler and exact discriminator is already in the sample: a real executor stall leaves the message that ends the gap waiting in the queue (`callback_ns - received_ns` large), a no-traffic gap does not. Proposed: count a stall only when the gap exceeds the threshold AND that message's queue wait exceeds some fraction of it (fall back to today's rule when `received_ns` is 0), or take stalls out of the WARN condition and WARN on queue wait instead. Same for `stamp_estimated_missing`: a heuristic should not drive WARN on its own where sequence numbers are available (`has_sequence`). This belongs in this pull request: on a vessel a WARN every 30 s that means nothing trains operators to ignore the line whose purpose is to show real loss. Put the choice in the Decision summary for the owner, with the fix implemented as proposed.
4. **[Consequences] minor** — "nothing when no cloud arrived and nothing was published" (README and the `logIngestReport` comment) is not true on the merged tree: the `catalog` timer is created unconditionally in `on_activate` and wrapped in `timedCallback`, so `phases` is never empty after the first catalog tick and an INFO line prints every window on an idle node. Either accept it and correct the text, or skip the line when `received == 0` and only timer phases ran. Decide and make README match.
5. **[Approach] note, not blocking** — `recordDropped` turning the report to WARN on tf drops: small and right, and consistent with this repo's AGENTS.md ("silent failures ... are not nits"); it does change when the periodic line is WARN on a vessel (about 6 clouds once per start-up, per part 1), so keep it in the Decision summary as the plan already does, but implement it rather than wait.
6. **[Verification] minor** — Ping-path cost: "measure it" is enough if it is done concretely. Add a non-asserting measurement to `test_ingest_stats` (ROS-free, runs locally): `record()` 100k samples over 4 sources with full 64-interval windows, report ns/call via `RecordProperty` or stdout, as `test_slope_incidence` already measures its sampler. If it exceeds a few microseconds per call, cache the median per source and refresh it every N samples. The second `get_current_state()` and the GID copy are negligible; do not optimise them.

### Summary

The trial merge reproduces exactly as planned and all four resolutions, including the README row placement, are correct; QoS survives the new callback signature. The plan is ready to implement with three adjustments: count the unreadable-cloud return too, fix the stall WARN with the queue-wait discriminator (the median-period idea does not match a cross-source gap), and make the README's "nothing when idle" claim true or remove it.

### Recommended Actions

- [ ] Correct step 2's "does not edit `pingCallback`" sentence (finding 1).
- [ ] Add the catch-path `recordDropped(..., unreadable)` and document the deliberately uncounted returns (finding 2).
- [ ] Implement the stall/heuristic WARN fix with tests and list it in the Decision summary (finding 3).
- [ ] Resolve the idle-line claim in README and the code comment (finding 4).
- [ ] Add the `record()` cost measurement to `test_ingest_stats` (finding 6).

## Checkpoint
**Status**: complete
**When**: 2026-12-01 08:28 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: plan
**Decision**: proceed

Asked: "Proceed to implementation with these as directions: clouds dropped by the guard or unreadable are shown in the report and make it a warning (F2, F5); a stall counts only when messages were actually waiting, and the time-stamp heuristic alone does not warn where sequence numbers exist (F3); an idle node prints no line (F4); the cost is measured (F6)?" Owner's answer: "Proceed as described (Recommended)". The six findings of the plan review are quoted in the implement handoff as directions; each behaviour choice is restated for him at the publish checkpoint.

## Implementation
**Status**: complete
**When**: 2026-12-01 08:43 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Branch**: feature/issue-188 at `39c7429`

Part 2 only: field commit `e73ad6a` (soundings drop/lag report).

- `e5af199` merge `--no-ff e73ad6a` (field hash kept); four keep-both conflicts resolved as planned (CMake test block; `node.hpp` part 1's `PingTransform`/`lookupForPing`/`decidePingTransform` then the field's `secondsSince` ... `logIngestReport`; both `test_grid_window.cpp` hunks; README, with the `ingest_report_interval` row moved under `soundings_queue_depth`). Subscription still `SensorDataQoS().keep_last(soundings_queue_depth_)` with the `(UniquePtr, const rclcpp::MessageInfo &)` callback; part 1's guard, counter and WARN untouched. Correction of fact to the plan: the field commit DOES edit `pingCallback` at its tail (`phase_timings_.add("publish"/"evict", ...)` around `publishBounded()`/`evictColdTiles()`), so `callback busy` includes publish and evict time.
- `6076710` `IngestStats::recordDropped(source, IngestDropReason)`: the three whole-cloud returns in `pingCallback` (no transform, older than the tf history, unreadable) counted per source and reason, printed, and in the WARN condition (`IngestReport::warrants_warning`). Not counted, said in README: inactive-state clouds, per-point non-finite drops. Tests: `test_ingest_stats` and node test `DroppedCloudsShowInTheIngestReport`.
- `0b537dd` stall false alarm: a callback gap over 0.5 s is a stall only when the cloud ending it had waited in the queue more than `kStallQueueWaitFraction` = 0.5 of the gap (fallback to the gap alone when `received_ns` is 0); the stamp-gap heuristic no longer WARNs on its own for a source with sequence numbers. Seven tests.
- `4274998` idle node prints no line: `cube::ingestWindowIsIdle` (no cloud, no counter, only `timedCallback` phases). Test.
- `7fe5a16` `record()` cost measurement: about 210 ns/call (100k calls, 4 sources, full 64-interval windows), so the median is not cached.
- `449e469` review defect: sequence cursors were per source, but a publisher numbers across frame_ids; a bag replay (one publisher, every boat) reported false exact losses as WARN (21 for 0 lost in the test). Now per publisher across sources. Test.
- `39c7429` README: age carries host clock offset; `callback busy` includes publish and evict.
- Rolling local checks: `test_ingest_stats` 29 passed, `test_node_lifecycle` 68 passed, scratch `test_grid_window` (Rolling one-line fix, not committed) 23 passed; `ament_uncrustify`, `ament_cpplint` clean. Jazzy CI is the gate.

## Local Review (Pre-Push)
**Status**: complete
**When**: 2026-12-01 09:36 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Verdict**: changes-requested

**Branch**: feature/issue-188 at `52333ad`
**Base**: origin/jazzy
**Depth**: Deep (reason: +1809/-115 in 9 files; vessel ingest path, new rmw message-info use)
**Must-fix**: 2 | **Suggestions**: 7
**Round**: 1 | **Ship**: continue — round 1: 2 must-fix; first round always re-reviews after fixes

Scope: part 2 (field `e73ad6a` merged as `e5af199`, follow-ups `6076710`..`39c7429`). Merge resolutions checked: `node.hpp` keeps part 1's `PingTransform`/`lookupForPing`/`decidePingTransform` and adds the field block after its closing brace; subscription is still `SensorDataQoS().keep_last(soundings_queue_depth_)` with the `(UniquePtr, const rclcpp::MessageInfo &)` callback; part 1's guard is unchanged apart from the added `recordDropped` calls. Checked read-only on the `jazzy` branches: Fast DDS gives `received_timestamp` = reception time on `system_clock` (Fast-DDS 2.14.x `Time_t::now`) plus the writer sequence number and GUID; rmw_zenoh gives a system-clock receive time and a sequence number; Cyclone gives `system_clock::now()` at take time and no sequence number; rclcpp intra-process leaves those fields uninitialised. `RMW_GID_STORAGE_SIZE` is 16 on Jazzy; the code uses `sizeof`. No Jazzy compile risk found. Reported WARN cases with Fast DDS: a healthy 10 to 50 Hz boat, a slow or paused sonar, two publishers on one `frame_id`, a bag replay through one publisher and a publisher restart are all INFO, apart from must-fix 2. A real stall, loss on the wire or overwrite in the queue, and start-up guard drops all WARN. Ran on Rolling: `make -j4` of node, `test_node_lifecycle`, `test_ingest_stats`; `test_ingest_stats` 29 passed; `test_node_lifecycle` (`ROS_DOMAIN_ID=87`) 68 passed; cppcheck clean on the new files. Not run: Jazzy build, `test_grid_window`. Cross-model: codex and gemini completed.

### Findings
- [x] (must-fix) Dangling references in tests: `const auto & s = sourceIn(stats.take(...), ...)` binds into a temporary `IngestReport` that is destroyed at the end of the statement, so the assertions read freed memory (7 sites); keep the report in a local first — `cube_bathymetry/test/test_ingest_stats.cpp:101,114,123,175,192,205,238`
- [x] (must-fix) Stamp median never re-learns a slower period: an interval judged a gap is never pushed into `intervals`. After a ping-rate step above 1.8x (range or mode change), or with alternating long and short intervals (multi-ping), every later interval counts as a gap until the node is reactivated. With sequence numbers the line stays INFO but prints a growing false "est. missing". Without them it is a WARN every window. Fix: re-lock after N consecutive gaps, or similar, and add a test — `cube_bathymetry/src/ingest_stats.cpp:203-218`
- [x] (suggestion) Cyclone DDS (Jazzy) puts the take time in `received_timestamp`, not 0. Queue wait then reads about 0, no stall is ever counted, and the zero fallback never triggers, so the README sentence "On an rmw that gives no receipt time every gap over 0.5 s counts" is wrong for it. Fix the README and header text, or treat a take-time rmw as having no receipt time. Boats run Fast DDS, so this is not must-fix — `README.md` (executor stalls bullet), `cube_bathymetry/include/cube_bathymetry/ingest_stats.h:163-167`
- [x] (suggestion) A stall that overflows the keep-last queue (gap > 2 x depth / rate) is not counted as a stall, because the oldest surviving cloud waited only about depth / rate. The loss still WARNs by sequence, but the line blames the wire. Also count a stall when the wait exceeds `stall_threshold_s_` — `cube_bathymetry/src/ingest_stats.cpp:159-164`
- [x] (suggestion) Wall-clock steps (GPS or chrony): `callback_ns < received_ns` falls back to counting the gap as a stall, and forward steps inflate gaps and waits. Treat a negative delta as "no wait", not as unknown, and measure callback gaps and the window on `steady_clock` — `cube_bathymetry/src/ingest_stats.cpp:159`, `cube_bathymetry/src/cube_bathymetry_node.hpp` (`systemNowNs`)
- [x] (suggestion) `DurationSummary::max_s` starts at 0, so all-negative ages (sonar clock ahead) print "max 0 ms" with a negative mean, which hides the very offset the README tells operators to read; seed it from the first sample — `cube_bathymetry/src/ingest_stats.cpp:44`
- [x] (suggestion, owner call) A stall that the queue absorbs with nothing lost still WARNs. The plan's own part 3 note measures about 280 ms of snapshot plus 240 ms of coverage push on the ingest thread at large grids. Until part 3, a publish over 0.5 s under steady traffic can therefore make every window WARN. Decide whether a lossless stall should be INFO, or should use a threshold tied to the queue depth — `cube_bathymetry/src/ingest_stats.cpp:104` (deferred: owner call: left as is (a lossless stall stays WARN); both options set out for the owner's decision at the publish checkpoint)
- [x] (suggestion) For part 3: `IngestStats` (`record`, `recordDropped` in `pingCallback`) must stay on the thread that runs `logIngestReport`. `PhaseTimings` drains with two lock takes, which gives a torn snapshot once a worker feeds it, so add one `take()`. Intra-process delivery (rclcpp jazzy `subscription_intra_process.hpp:173`) leaves the sequence number and receipt time uninitialised, so never compose this node with intra-process comms without checking `from_intra_process` — `cube_bathymetry/include/cube_bathymetry/ingest_stats.h:77-90`, `cube_bathymetry/src/cube_bathymetry_node.hpp` (`soundingsCallback`) (deferred: part 3: record/recordDropped stay on the logIngestReport thread; PhaseTimings needs one take() once a worker feeds it; intra-process leaves sequence and receipt time uninitialised (recorded in the Implementation entry))
- [x] (suggestion) Merge commit `e5af199` carries git's default message with `# Conflicts:` lines and no trailer. The repo's precedent is mixed: part 1's field merge `e6f2703` has a descriptive message and trailer, while sync merge `88767d0` is bare. Do not rewrite it; state the four resolutions in the pull request body (`progress.md` already has them) — `e5af199` (deferred: handled by the pull request text: the host states the four merge resolutions there; the merge commit is not rewritten)

## Implementation
**Status**: complete
**When**: 2026-12-01 09:48 -05:00
**By**: Claude Code Agent (claude-opus-5-5)

**Branch**: feature/issue-188 at `e79b0a2`
**Addressed**: Local Review (Pre-Push) at `52333ad` (2026-12-01 09:36 -05:00)
**Commits**: 9bad0d4, 3e98b46, 5ad979a, 2599c2d, 1ed77e4, e79b0a2

### Actions
- [x] (must-fix) dangling references into a temporary `IngestReport`: eight sites (the review listed seven; 253 too), each report now a local — `cube_bathymetry/test/test_ingest_stats.cpp` (9bad0d4). AddressSanitizer, standalone g++ `-fsanitize=address` in the scratchpad: the old test reports `heap-use-after-free`; after the fix 29 passed, clean (and 36 clean at the end of this pass). `test_grid_window.cpp`'s ingest test copies `SourceReport` by value: no such pattern.
- [x] (must-fix) stamp period never re-learned — `cube_bathymetry/src/ingest_stats.cpp` (`record`), `ingest_stats.h` (3e98b46). Re-learn when `kRelearnAfterGaps` = 8 of the last 16 intervals were gaps, from the intervals since the first of them: 8 is the evidence `min_intervals` asks for by default before a period is trusted at all, so a change costs at most 8 false gaps once; one outage or loss scattered over less than half the intervals never reaches it. Gaps are judged against gap_factor x the upper quartile of the window (not the median) and missing clouds counted against the mean, so a short, long, short, long pattern (dual-swath, multi-ping) is not half gaps: from the start its long interval is the reference; if it starts after a uniform period it is re-learned after 8 gaps. Can no longer tell: sustained loss of half the clouds or more (learned as the cadence), a single lost cloud of a pair, and for about 48 intervals after a speed-up a hole under 1.8 old periods; the README says so. `period re-learned` prints on the source. Tests: slower rate, faster rate, alternating from the start, alternating after a uniform period.
- [x] (suggestion) what each rmw gives (Fast DDS and rmw_zenoh: system-clock receive time and sequence number; Cyclone: take time, no sequence number, so no stall and no exact loss) — `README.md`, `ingest_stats.h` (5ad979a). Text only.
- [x] (suggestion) a stall that overflowed the keep-last queue: also a stall when the ending cloud's wait alone exceeds the threshold (still only for the cloud that ends a gap over the threshold, so the drain behind it is not counted) — `cube_bathymetry/src/ingest_stats.cpp` (`record`) (2599c2d). Test: 5 s stall, 10 Hz, depth 10.
- [x] (suggestion) wall-clock steps: a negative wait is no wait (0); callback gaps and the report window on the steady clock (`IngestSample::callback_steady_ns`, `take()`, node `steadyNowNs()`), the queue wait stays on the system clock; times still injected as ns — `ingest_stats.cpp`, `ingest_stats.h`, `cube_bathymetry_node.hpp`, `test_grid_window.cpp:109` (1ed77e4). Test: a step back and a step forward.
- [x] (suggestion) `DurationSummary::max_s` seeded from the first sample — `cube_bathymetry/src/ingest_stats.cpp:37` (e79b0a2). Test: negative ages.
- [x] (suggestion, owner call) lossless stall WARNs — `cube_bathymetry/src/ingest_stats.cpp:106` (deferred: owner's decision at the publish checkpoint; code left as is, both options given to the host)
- [x] (suggestion) for part 3 — `ingest_stats.h`, `cube_bathymetry_node.hpp` (deferred: part 3). Recorded: `IngestStats::record` and `recordDropped` must stay on the thread that runs `logIngestReport` (IngestStats is not thread-safe; only `PhaseTimings` is shared); `PhaseTimings` drains with two lock takes (`takeDurations`, `takeCounters`) and needs one `take()` returning both once a worker feeds it, or the snapshot is torn; intra-process delivery leaves the sequence number and receipt time uninitialised, so the node must not be composed with intra-process comms without checking `from_intra_process`.
- [x] (suggestion) merge commit `e5af199` default message (deferred: not rewritten; the host states the four resolutions in the pull request text)

### Verification (Rolling; Jazzy CI after the host's push is the gate)
- `make -j4 cube_bathymetry_node test_node_lifecycle test_ingest_stats` in `sensors_ws/build/cube_bathymetry`: builds (only the existing tf2 `TRANSFORM_LISTENER_HEADER_DEPRECATION` warning).
- `./test_ingest_stats`: `[  PASSED  ] 36 tests.` (29 before; record cost 149 ns/call).
- `ROS_DOMAIN_ID=87 ./test_node_lifecycle`: `[  PASSED  ] 68 tests.`
- scratch copy of `test_grid_window.cpp` with the Rolling `(*helper_)` fix, compiled with the target's flags, deleted after, `ROS_DOMAIN_ID=87`: `[  PASSED  ] 23 tests.`
- `ament_uncrustify` and `ament_cpplint` on `ingest_stats.cpp`, `ingest_stats.h`, `test_ingest_stats.cpp`, `test_grid_window.cpp`: no problems.

## Local Review (Pre-Push)
**Status**: complete
**When**: 2026-12-01 09:58 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Verdict**: changes-requested

**Branch**: feature/issue-188 at `4c3c15e`
**Base**: origin/jazzy
**Depth**: Deep (reason: whole-branch diff +2187/-115 in 9 files; vessel ingest path; round 2 scaled to the fix commits 9bad0d4..e79b0a2)
**Must-fix**: 1 | **Suggestions**: 6
**Round**: 2 | **Ship**: recommended — round 2: 1 mechanical must-fix (prev 2), not rising; fix and ship rather than another full round

Scope: round 1's fixes. `9bad0d4`: every report is a local before `sourceIn`; no reference into a temporary remains. `2599c2d`: the added `wait > stall_threshold_s_` is still evaluated only for the cloud ending a callback gap over the threshold, so the drain behind it (gaps of about 1 ms) is not counted; `StallThatOverflowsTheQueueCounts` asserts 1. `1ed77e4`: gaps and the window use `callback_steady_ns` / `take(steadyNowNs())`, the wait compares `callback_ns` with `received_ns` (both system clock), the test helper sets both clocks; `steadyNowNs()` is std::chrono only, `<chrono>` is included, and `test_grid_window` reaches it through the existing friend struct: no Jazzy compile risk found (C++17, so the `static constexpr` members odr-used by `EXPECT_EQ` are inline). `e79b0a2` correct. `3e98b46` simulated against the library (scratch program, ASan/UBSan, removed): steady 10 Hz with Gaussian jitter up to 0.2 T gives no gap; one lost cloud and a burst are counted exactly; 5 to 25 % random loss WARNs every window and is counted to within 10 %; a rate step down costs 8 false gaps once (14 WARN windows of 85 with the rate toggled every 30 s); a step up and the 1+1 and 2+1 short/long patterns are clean; sources keep their own state per `frame_id`. With sequence numbers the heuristic only prints. Ran on Rolling: `make -j4` of node, `test_node_lifecycle`, `test_ingest_stats`; `test_ingest_stats` 36 passed; `test_node_lifecycle` (`ROS_DOMAIN_ID=87`) 68 passed; scratch `test_grid_window` with the `(*helper_)` change (not committed, removed) 23 passed; cppcheck, `ament_uncrustify`, `ament_cpplint` clean. Not run: any Jazzy build. Cross-model: codex and gemini completed; their unbounded source and publisher maps item is issue 189's, and the 10, 12, 11 reorder item, NaN or infinite stamps (the stamp comes from integer header fields), log escaping, the lambda `const char *`, the shallow-queue stall (default depth 100) and the backward stamp re-baseline were judged not worth a finding.

### Findings
- [x] (must-fix) The count against the mean interval hides real loss: a pause (or any outlier) that enters `intervals` before the period is known, or through a re-learn that copies from a first gap that was a pause, inflates `mean(intervals)` (the upper quartile is unaffected), so a later real gap is counted in `stamp_gaps` but `round(interval / mean) - 1` is 0: no estimate, and no WARN on a source without sequence numbers, for up to `period_window` (64) intervals; `period` prints wrong as well. Simulated: 4 clouds, a 60 s pause, 2 clouds lost within the next 60 intervals gives `stamp gaps 1 (~0 msgs; period 3.629 s)` and INFO. Regression from the median: count at least one cloud per gap (`std::max(ratio, 2.0) - 1`), take the period from intervals at or under gap_factor x the upper quartile so it prints honestly, and add a test — `cube_bathymetry/src/ingest_stats.cpp:221-224,311`
- [x] (suggestion) A regular cadence whose long interval comes in fewer than 1 of every 3 intervals (3 short + 1 long, or rarer) is a gap at every long interval and never re-learned (gaps stay under 8 of 16; gaps are not period samples, so the upper quartile never reaches them): WARN every window without sequence numbers (simulated 3+1, 4+1, 5+1, 8+1: every window). Not a regression (the median did the same) and the boats number their clouds; say the limit in the README, or re-learn on a recurring pattern — `cube_bathymetry/src/ingest_stats.cpp:218,247`, `README.md` (est. missing by stamp gaps)
- [x] (suggestion) README understates when loss is learned as the cadence: heavy random loss re-learns by chance (8 of 16 gaps) well below half: simulated at 10 Hz, 30 % loss is estimated at 716 of 1814, 40 % at 587 of 2410 (it still WARNs nearly every window). Say "a quarter or more of the clouds lost at random is under-counted" — `README.md` (est. missing by stamp gaps), `cube_bathymetry/include/cube_bathymetry/ingest_stats.h` (stamp_gaps comment)
- [x] (suggestion) A forward system-clock step between a cloud's receipt and its callback inflates that wait by the step: a false stall (one WARN window) when that callback gap is over 0.5 s (a sonar at 2 Hz or slower, or the first cloud after a pause), and queue wait max and `~N of depth` read the step size for that window. The README's "a step of that clock between receipt and callback reads as no wait" holds only for a step back; `SystemClockStepsDoNotMakeStallsOrGaps` steps before receipt. Fix the sentence and add the case to the test (found also by codex and gemini) — `README.md` (per source bullet), `cube_bathymetry/src/ingest_stats.cpp:162`, `cube_bathymetry/test/test_ingest_stats.cpp:665-676`
- [x] (suggestion) The first window after activation starts at the first cloud (`clear()` leaves `window_start_ns_` 0), not at activation: a cloud arriving just before the first tick gives a window of milliseconds and inflated rate, backlog and `callback busy` (over 100 %). Seed the window on activation, e.g. `take(steadyNowNs())` after `clear()` (codex and gemini) — `cube_bathymetry/src/cube_bathymetry_node.hpp:867`, `cube_bathymetry/src/ingest_stats.cpp:152`
- [x] (suggestion) The headline prints `missing by publisher seq 0` when no source carries sequence numbers (Cyclone), which reads as exact zero loss; print `n/a` there as the source part does (gemini) — `cube_bathymetry/src/ingest_stats.cpp:382`
- [x] (suggestion) Stale "median" left after the switch to the upper quartile and the mean: `@param gap_factor ... x median`, the test file's header comment and the cost-measurement test's comments — `cube_bathymetry/include/cube_bathymetry/ingest_stats.h:207`, `cube_bathymetry/test/test_ingest_stats.cpp:23,865-888`

## Implementation
**Status**: complete
**When**: 2026-12-01 10:05 -05:00
**By**: Claude Code Agent (claude-opus-5-5)

**Branch**: feature/issue-188 at `ea7ca35`
**Addressed**: Local Review (Pre-Push) at `4c3c15e` (2026-12-01 09:58 -05:00)
**Commits**: 1838a3f, cf27879, a24a199, 2810e33, d3b4821, 31ebc28, ea7ca35

### Actions
- [x] (must-fix) count against a period without outliers, at least one cloud per gap: `period()` = mean of the intervals at or under gap_factor x the upper quartile, used for the count and the printed period; `std::max(ratio, 2.0) - 1`; test `PauseBeforeThePeriodIsKnownDoesNotHideALaterHole` (4 clouds, 60 s pause, 2 lost 30 intervals later: gaps 1, estimate >= 2, period 0.1, WARN without sequence numbers) — `cube_bathymetry/src/ingest_stats.cpp`, `ingest_stats.h`, `README.md` (1838a3f)
- [x] (suggestion) README states the sparse short/long limit: never re-learned under one long in three, or under one in two when the pattern starts after another cadence (simulated against the library after the fix: 3+1, 4+1, 8+1 WARN every window from the start; 2+1 every window after a uniform period; 1+1 and 2+1 from the start clean) — `README.md` (cf27879; also rewraps a line 1838a3f left long)
- [x] (suggestion) "a quarter or more of the clouds lost at random is under-counted" in the README, the stamp_gaps comment and the kRelearnAfterGaps comment (re-simulated after the fix: 25 % est. 1129 of 1476, 30 % 926 of 1765, 40 % 569 of 2345, WARN 59 of 60 windows) — `README.md`, `ingest_stats.h` (a24a199)
- [x] (suggestion) forward system-clock step after receipt: README sentence corrected, code comment, test `SystemClockStepForwardAfterReceiptReadsAsAWait` (10 Hz: wait 10.001 s, no stall; 1 Hz: one false stall, WARN); no behaviour change — `README.md`, `ingest_stats.cpp`, `test_ingest_stats.cpp` (2810e33)
- [x] (suggestion) first window seeded at activation: `ingest_stats_.take(steadyNowNs())` after `clear()` in on_activate (the report is empty after clear() and discarded: no sources, no drops, no busy); ROS-free test `TakeAfterClearSeedsTheWindow` (test_node_lifecycle has no ingest-report hook) — `cube_bathymetry_node.hpp`, `test_ingest_stats.cpp` (d3b4821)
- [x] (suggestion) headline prints `missing by publisher seq n/a` when no source in the window carries sequence numbers; asserted in `NoSequenceMeansNoSequenceClaim`, and `seq 1,` in `FormatNamesSourcesAndPhases` — `ingest_stats.cpp`, `test_ingest_stats.cpp` (31ebc28)
- [x] (suggestion) stale "median" wording: `@param gap_factor`, the test file header, the cost measurement's comments — `ingest_stats.h`, `test_ingest_stats.cpp` (ea7ca35)

### Verification (Rolling, this machine)
- `make -j4 cube_bathymetry_node test_node_lifecycle test_ingest_stats` in `sensors_ws/build/cube_bathymetry`: built (only the existing Rolling `TRANSFORM_LISTENER_HEADER_DEPRECATION` warning)
- `./test_ingest_stats`: `[  PASSED  ] 39 tests.` (36 before, plus 3 new)
- `ROS_DOMAIN_ID=87 ./test_node_lifecycle`: `[  PASSED  ] 68 tests.`
- scratch `test_grid_window.cpp` with `(*helper_)` (restored from a scratchpad copy, not committed), `make -j4 test_grid_window`, `ROS_DOMAIN_ID=87 ./test_grid_window`: `[  PASSED  ] 23 tests.`
- `ament_uncrustify` and `ament_cpplint` on ingest_stats.cpp, ingest_stats.h, test_ingest_stats.cpp, cube_bathymetry_node.hpp: no problems found
- Not run: any Jazzy build (not possible here). Nothing pushed.

## Local Review (Pre-Push)
**Status**: complete
**When**: 2026-12-01 10:14 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Verdict**: approved

**Branch**: feature/issue-188 at `d5555ed`
**Base**: origin/jazzy
**Depth**: Deep (reason: whole-branch diff +2379/-115 in 9 files; vessel ingest path; round 3 scaled to the fix commits 1838a3f..ea7ca35)
**Must-fix**: 0 | **Suggestions**: 1
**Round**: 3 | **Ship**: recommended — no must-fix findings; the one suggestion is README text

Scope: round 2's fixes. `1838a3f`: `period()` cannot divide by zero or fall back in practice (intervals are all > 0 and the upper quartile is one of them, so at least 75 % pass the gap_factor cut; `known` and the re-learn both keep >= 8 intervals, so `period()` never sees an empty set); `interval / period` is finite and far below SIZE_MAX for any real stamp, so the cast is safe (ASan/UBSan clean). Simulated against the library (scratch program, compared with the `9adddc7` version, removed): identical to round 2 in every jitter case, so "at least one per gap" adds no false WARN; false gaps begin only at uniform stamp jitter of about +-0.7 T or Gaussian sigma 0.2 T (9 of 2000 windows), the same as before. A pause taken in before the period is known no longer hides a later hole (1 lost: est 0 before, 1 now; 4 lost: 0 before, 4 now). Unchanged and still right: a burst of 5 (est 5), a rate step down (8 gaps, one re-learn, period 0.2), a step up (clean), 1+1 alternating after a uniform period (one re-learn, period 0.15), a 60 s pause (est 600, one WARN window). `d3b4821`: `clear()` zeroes `window_start_ns_` and `last_callback_ns_`; `take(steadyNowNs())` returns an empty report (no sources, no received, no busy), seeds `window_start_ns_` and leaves `last_callback_ns_` 0, so the first cloud neither restarts the window nor makes a callback gap; the callback records only in ACTIVE, which on_activate precedes; the timer is created fresh on each activation, so the first window is about one interval. `31ebc28`: the headline prints `n/a` exactly when no source in the window has a sequence number, the per-source WARN rule for unsequenced stamp gaps is unchanged, and a sequenced source with no loss prints `0`. No Jazzy-specific API in the new code (`std::any_of`, `std::to_string`, headers already included). Ran on Rolling: `make -j4 cube_bathymetry_node test_node_lifecycle test_ingest_stats`; `test_ingest_stats` 39 passed; `test_node_lifecycle` (`ROS_DOMAIN_ID=87`) 68 passed; cppcheck clean. Not run: any Jazzy build; `test_grid_window` (no change to it this round); `ament_uncrustify`/`ament_cpplint` (not installed in this shell; the fix pass ran them clean). Cross-model: codex and gemini completed. Their items were judged not worth a finding: unbounded maps (issue 189), the 10, 12, 11 reorder, the backward stamp high-water mark, the shallow-queue stall, log escaping (all judged in round 2); a numbered and an unnumbered publisher on one frame_id (the subscriber's rmw fills the sequence number, so one subscription sees all or none, intra-process aside, which is a part 3 note); an infinite ratio or stamp and an infinite gap_factor (stamps come from integer fields, periods are positive, and the node default-constructs IngestStats); no flush of the last window on deactivate, `n/a` for an empty queue wait, and `count(name, 0)` (no caller passes 0): refinements, not this round's scope.

### Findings
- [ ] (suggestion) A single lost cloud on a jittery source is often missed: an interval of 2 T against a cut of 1.8 x the upper quartile. Simulated, one lost cloud at 10 Hz is detected 2000/2000 at +-0.05 T uniform stamp jitter, 1660/2000 at +-0.1 T, 1190/2000 at +-0.15 T, and 867/2000 at +-0.2 T (bursts of 2 or more are seen). This behaviour predates this round, and it affects only sources without sequence numbers. Round 2's entry said one lost cloud was counted exactly; that holds only for small jitter. Add it to the README's "What it cannot tell" — `README.md` (est. missing by stamp gaps)

## Checkpoint
**Status**: complete
**When**: 2026-12-01 10:21 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: publish
**Decision**: proceed

Part 2. Round 3 of the pre-push review approved the branch (0 must-fix, 1 suggestion). Asked: "Push it and open the pull request to `jazzy` now, or hold it for the local CI like camp?", stating that the tests pass on Rolling here and that Jazzy has never compiled it. Owner's answer: "Push and open the PR (Recommended)".

Asked which level a stall with nothing lost should get; owner's answer: "INFO when nothing was lost". Made by the host before the push in one commit after the review (`warrants_warning()` no longer counts stalls; three tests and the README follow; the round-3 README suggestion about a single lost cloud on a jittery source is in the same commit). Locally on Rolling afterwards: test_ingest_stats 39 passed, test_node_lifecycle 68 passed, ament_cpplint and ament_uncrustify clean on the touched files. This commit has had no review round.

Asked whether to add two items to follow-up issue #189 (report sources and publisher cursors never pruned; `ingest_report_interval` accepts 1 ms); owner's answer: "Add to #189".

## Checkpoint
**Status**: complete
**When**: 2026-12-01 12:28 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: merge
**Decision**: proceed

Part 2, pull request #191. CI's Jazzy job passed on the pushed head (55 of 55 test programs; test_ingest_stats 39, test_grid_window 23): the first Jazzy compile of this part. No PR-mode review round was run; `f3ce79c` (a stall that lost nothing is an INFO line) had no review beyond CI, and the owner was told so. Asked: "Merge it?" Owner's answer: "Merge now (Recommended)".

## Merge (report-only)
**Status**: complete
**When**: 2026-12-01 12:28 -05:00
**By**: merge_pr.sh (Claude Code Agent)

**PR**: #191 at `65390bd`
**Mode**: enforce
**Scope**: package
**Conditions**: latest Integrated Review entry is at `4a7e336`, not the PR head `65390bd` (stale review: touches `README.md`, which is not a merge-time document file)

## Plan Authored
**Status**: complete
**When**: 2026-12-01 13:05 -05:00
**By**: Claude Code Agent (claude-sonnet-5-5)
**Plan**: `.agent/work-plans/issue-188/plan.md` at `d3aaded`

Part 3 of 5 (`7913170`, publish worker thread). Merge by `git merge --no-ff 7913170`: three conflicts (README.md report bullets, cube_bathymetry_node.hpp includes, test_grid_window.cpp three hunks), all keep-both; CMakeLists merges clean. Follow-ups planned: one `PhaseTimings::take()`, an intra-process guard, the idle-window rule; thread-safety stated as questions with code references, not asserted; ThreadSanitizer build in a scratch directory. Owner decision: `publish_thread` default, A `true` (field) or B `false` (recommended); no boat launch file is visible in any checkout, the demo's already sets it explicitly.

## Plan Review
**Status**: complete
**When**: 2026-12-01 12:35 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Verdict**: needs-work

**Issue**: #188 — Field import: cube_bathymetry (2026-10-23), grid window, soundings queue, ingest report, publish thread, coverage reset gate and drying rule
**Plan**: `.agent/work-plans/issue-188/plan.md` at `d3aaded` (part 3, field `7913170`)
**Branch**: `feature/issue-188`

### Evaluation

| Dimension | Verdict | Notes |
|---|---|---|
| Scope | Good | One field commit, three conflicting files, a few follow-ups. Two of the planned follow-ups are refinements, not safety fixes (findings 5, 6); one needed test is missing (finding 3). |
| Issue alignment | Good | Part 3 of the owner's five-part split. Merge, target, records and no Rolling patching are settled. |
| File targeting | Needs work | Trial `git merge-tree --write-tree HEAD 7913170` (merge base `e73ad6a`) reproduces three conflicting files, and CMakeLists merges clean. But `cube_bathymetry_node.hpp` has ONE conflict hunk, not two: hunk (b) of the plan (`<cstdint>`, `<functional>` against `<cstdarg>`, `<cstdio>`, `<cstring>`, `<iostream>`) is in `test_grid_window.cpp` near line 38, which the plan lists separately as that file's hunk (a). `test_node_lifecycle.cpp` is not listed, but it is where the lifecycle-with-a-job-in-flight tests belong (finding 3). |
| Consequences | Needs work | The default change misses `PublishThread.ResetLeavesTheWorkerIdle` (finding 4). The deactivate drop changes `~/tiles` (finding 1). |
| Principle alignment | Needs work | "Test what breaks": no planned test puts a job in flight across deactivate, cleanup, shutdown from ACTIVE, reset or destruction, and the TSAN run cannot see what is not run (findings 3, 7). Serves: "Goals file: none registered for the project. In practice the vessel `grid` collision-avoidance window (never publish a grid of an inactive node or an old session; do not lose soundings); design document: none." Acceptable for a project with no goals file. |
| ADR compliance | Good | ADR-0013 entries and ADR-0002 worktree. Nothing else triggered. |
| ROS conventions | Good | Every ROS callback stays in the one default group on the `SingleThreadedExecutor`. The worker is a plain `std::thread` that publishes on two `LifecyclePublisher`s only it uses in thread mode. Publishing from a non-executor thread is supported by rclcpp/rmw. |

### Thread-safety questions checked against the code (merged tree, trial merge)

- What the worker touches: `runGridPublishJob` reads only the job and writes `phase_timings_` (`add` only, never `count`: `worker_wait`, `ca_build_send`, `tiles_build_send`) and the two throttle atomics. `IngestStats` is untouched, so part 2's single-thread rule holds. `TileValuesSnapshot` is built in `snapshotTile` as a non-const `make_shared` and returned as `shared_ptr<const>`. No non-const alias survives the function. `snapshotsToGridMap` and `projectCellCenter` have no statics, and `marine_autonomy/gggs/*.h` has no mutable statics.
- Publishers: in merged `cube_bathymetry_node.hpp`, `grid_publisher_->publish` and `tiles_publisher_->publish` appear only in `runGridPublishJob`. `publishBounded()` has one caller, `pingCallback`, which returns when not ACTIVE. No publisher is published from both threads.
- `throttleDue`: in thread mode only the worker calls it, and inline only the executor does, so two threads never contend. The compare-exchange question is moot. The `use_sim_time` behaviour change from `RCLCPP_INFO_STREAM_THROTTLE` is real and belongs in the PR text, as the plan says.
- Lifecycle: `on_deactivate` quiesces first. On the executor thread nothing can submit before the base class deactivates the publishers. `releaseConfiguredEntities` resets the worker before the publishers. `on_shutdown` from ACTIVE runs `flushForStop()` then `releaseConfiguredEntities()`, and its join waits for at most one running job (the waiting job is dropped). `grid` is reliable, depth 10, so the join can wait for one blocked 5 MB send. A failed `on_configure` leaves an idle thread that nothing can feed, because the node is not ACTIVE. The next configure's `publish_worker_.reset()`, `on_shutdown` from UNCONFIGURED or the destructor ends it, which is enough. `~CubeBathymetry` resets the worker in its body, before any member is destroyed. The lambda's `this` is valid at every join.
- Intra-process: `soundingsCallback` does read the uninitialised `rmw_message_info_t` fields under intra-process delivery (rclcpp zeroes only `publisher_gid` and sets `from_intra_process`). But this node cannot be composed today: no `RCLCPP_COMPONENTS_REGISTER_NODE`, and `main` uses `make_shared<CubeBathymetry>()` with default `NodeOptions`, so intra-process is off (finding 6).

### Findings

1. **[Consequences] should-fix (small)** — `on_deactivate`'s `quiescePublishWorker()` DROPS the waiting job. That job's `~/tiles` entries belong to tiles whose publish-dirty flag `publishDirtyTiles` has already cleared on the ingest thread, so their latest `~/tiles` state is never sent until the tile changes again. The inline path (`publish_thread` false) loses nothing here, which contradicts the commit's "no tile's latest state is lost" and "same messages". At deactivate the publishers are still active when the quiesce runs, so there is no need to drop. Either add a `drain()` (wait until nothing waits and nothing runs; `submit` comes only from the executor, which is the caller) for `on_deactivate`, keeping `quiesce()` (drop) for `adoptSession` and `stop()` for cleanup and shutdown, or say in the README that a deactivate can lose the last cycle's `~/tiles`. Test: a waiting job at deactivate is published before the transition returns.
2. **[Approach] should-fix (question list gap)** — The lifecycle questions in (3) omit the stop that vessels actually use. SIGINT/SIGTERM from `ros2 launch` makes `spinUntilStopped` return with no transition, then `flushForStop()`, then `rclcpp::shutdown()` in `main`, and only after that does `~CubeBathymetry` join the worker. A job running or waiting at that point publishes on a shut-down context. That is probably a caught `RCLError` and an ERROR line ("Could not build or send the grid") at stop, not a crash, but the plan does not ask it. Add the question. The likely fix is one line: stop the worker in `spinUntilStopped` (or `flushForStop`) after the executor returns and before `main`'s `rclcpp::shutdown()`.
3. **[Principle: Test what breaks] must-fix** — No planned or existing test holds a job in flight across a transition. The field's `test_publish_worker` tests `CoalescingWorker` with fake jobs. In `test_grid_window`, `ResetLeavesTheWorkerIdle` submits one small job that has almost certainly finished before the reset, and the bit-identical test deactivates after spinning. So the questions in (3) can only be answered by reading the code, and TSAN (finding 7) will not exercise them either. Add a test-only hook through `CubeBathymetryTestAccess`, for example a latch the job runner waits on, so a job is RUNNING (and a second one WAITING) during: deactivate (and nothing on `grid` after it returns), cleanup, shutdown from ACTIVE, `~/reset` (no grid of the old session after it), and node destruction. Put them in `test_node_lifecycle` or `test_grid_window` with `publish_thread: true` set explicitly, and run them under the TSAN build. This is the one addition the vessel-safety argument needs.
4. **[Consequences] must-fix if the default becomes false** — `PublishThread.ResetLeavesTheWorkerIdle` relies on the default and does not set `publish_thread`, and `publishWorkerIdle` returns `!n.publish_worker_ || idle()`. Under option B it therefore passes vacuously on the inline path. It must set `publish_thread: true`. The test the plan names to update is actually called `DefaultsToTheWorkerAndIsReadOnly`, not `PublishThreadDefaultsAndIsReadOnly`. Under B, also check every other node-level test that is meant to cover the worker.
5. **[Scope] defer to #189** — The `PhaseTimings::take()` follow-up rests on a false premise. The worker never calls `count()`: `grid_jobs_merged` and `grid_jobs_dropped` are counted on the executor thread in `dispatchGridPublishJob` and `quiescePublishWorker`. A worker `add()` between `takeDurations()` and `takeCounters()` only moves that duration to the next window, which any phase straddling a window boundary already does. Nothing is unsafe. Drop it from this PR, or keep it as a note in #189.
6. **[Scope] defer to #189 (or one README/code sentence)** — The intra-process guard covers a configuration that cannot occur: the node is not a registered component and `main` uses default `NodeOptions`. The claim that part 3 makes composition "plausible" does not hold, because the worker changes nothing about the subscription. It is a pre-existing part 2 latent defect. If it is kept, note that under intra-process `publisher_gid` is also zero, so every intra-process source collapses into one publisher key, not only that the sequence and receipt time are garbage.
7. **[Verification] should-fix (plan text)** — TSAN against an uninstrumented ROS install is workable for what the plan uses it for. libstdc++'s thread, mutex and condition variable go through intercepted pthread calls, and this package's code and the header-inlined rclcpp templates are instrumented. Fix and state the following:
   - (a) `CMAKE_BUILD_TYPE=RelWithDebInfo` appends `-O2`, which overrides the `-O1` in `CMAKE_CXX_FLAGS`. Use `CMAKE_BUILD_TYPE=None` or put the flags in `CMAKE_CXX_FLAGS_RELWITHDEBINFO`.
   - (b) What it will NOT show:
     - any race on an interleaving the tests never produce, which is every lifecycle-with-job-in-flight case until finding 3's tests exist;
     - races wholly inside rclcpp, rmw or DDS;
     - ordering defects that are not data races. A grid published after deactivate is fully mutex-ordered, so TSAN is silent on it.
     - Jazzy, since the run is on Rolling.
   - (c) Expect possible false positives where an uninstrumented library synchronises through its own atomics, for example `shared_ptr` refcounts released inside rclcpp or DDS. These come in addition to the two libtf2 reports, so read each report before suppressing it.
8. **[Approach] minor** — `CoalescingWorker::failed_` counts only non-`std::exception` throws, because `runGridPublishJob` catches `std::exception` itself and logs it, throttled. Reporting `failed_` is therefore close to dead weight. The cheap and useful part is to put `grid_jobs_dropped` (already counted) and a count of grid send errors in the ingest report. Any status topic goes to #189, as the plan says.

### Summary

The plan's thread-safety reading of `7913170` checks out against the code: the worker touches only its job, the mutex-guarded phase timings and two atomics, no publisher is shared across threads, and every lifecycle exit joins or quiesces before the publishers go. It is not ready as written. The SIGINT stop path is missing from the questions, a deactivate silently drops the last `~/tiles` cycle in thread mode only, and nothing tests a transition with a job in flight, so neither the review answers nor the TSAN run can show those paths are safe. Two planned follow-ups (`PhaseTimings::take()`, the intra-process guard) are refinements for #189, not fixes. The node.hpp conflict description needs a one-line correction.

### Recommended Actions

- [ ] Correct the conflict list: node.hpp has one include hunk, and the standard-header hunk belongs to `test_grid_window.cpp` (File targeting).
- [ ] Decide drain-or-document for the waiting job at deactivate, with a test (finding 1).
- [ ] Add the SIGINT/`spinUntilStopped` question and stop the worker before `rclcpp::shutdown()` (finding 2).
- [ ] Add the job-in-flight lifecycle tests with `publish_thread: true` and run them under TSAN (finding 3).
- [ ] If B: set `publish_thread: true` in `ResetLeavesTheWorkerIdle` and fix the test name (finding 4).
- [ ] Move `PhaseTimings::take()` and the intra-process guard to #189 (findings 5, 6).
- [ ] Fix the TSAN optimisation flag and state what TSAN cannot show (finding 7).
- [ ] Report `grid_jobs_dropped` and the send-error count rather than `failed_` (finding 8).

### Note for the owner's `publish_thread` decision (not a finding)

B (default `false`) is defensible for vessel code: the thread did not fix the loss it was written for, the inline path is the reviewed behaviour, and the demo sets `true` explicitly (`demo_params.yaml`, asserted at `test_demo_boats_launch.py:844`), so nothing on GitHub that I found assumes the default.

The cost is that CI then exercises the worker only in tests that set it explicitly: the bit-identical test, the default/read-only test once updated, and the tests of findings 3 and 4. Every other `test_node_lifecycle` and `test_grid_window` case would run inline only, while the demo, and any boat that copies its parameters, runs the thread. With A, every existing lifecycle test would also cover creating and joining the worker.

So under B the explicit-`true` lifecycle tests of finding 3 are what keep the field configuration covered. Whether the boats' own parameter files set it is not visible from any checkout, as the plan says.

## Checkpoint
**Status**: complete
**When**: 2026-12-01 12:37 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: plan
**Decision**: proceed

Part 3. The plan review's verdict was needs-work (8 findings, all additions or corrections to the plan). Asked: "Proceed to implementation with those corrections?" Owner's answer: "Proceed with the corrections (Recommended)". The eight findings are corrections to the plan and are quoted in the implement handoff: in this pull request, the job-in-flight tests, stopping the worker before `rclcpp::shutdown()`, and no dropped `~/tiles` job at deactivate; to #189, `PhaseTimings::take()` and the intra-process guard.

Asked what the default of `publish_thread` should be, with the planner's and the plan reviewer's recommendation of off. Owner's answer: "On by default, as in the field". So the default stays `true` as the field commit has it; the thread-safety questions and the ThreadSanitizer run must be settled in this pull request.

## Implementation
**Status**: complete
**When**: 2026-12-01 13:02 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Branch**: feature/issue-188 at `683907a`

Part 3 only: field commit `7913170` (publish worker thread), with the plan as corrected by the plan review of 12:35 and the checkpoint of 12:37. `publish_thread` keeps the field default `true` (owner's decision); not changed.

- `3c2919f` merge `--no-ff 7913170` (field hash kept; temporary ref `refs/tmp/field` fetched from the scratch bare clone and deleted; no remote added), message written at the merge. Three conflicts, both sides kept: `cube_bathymetry_node.hpp` one include hunk (`build_fingerprint.h`, `coalescing_worker.h`); `test_grid_window.cpp` the standard includes (all six, alphabetical), then part 2's `DroppedCloudsShowInTheIngestReport` first and the field's helper namespace, `PublishThread` tests and `TheIngestReportIsLogged` after it, the shared publisher-wait tail given to each test (the field's anonymous namespaces are closed before any `TEST_F`); `README.md` part 2's reviewed bullets, its `after ||` bullet replaced by the field's thread-by-thread phase list plus the sentence that `callback busy` includes `publish` and `evict` (worker phases not, inline they are inside `publish`), then the field's worker section. CMakeLists merged clean. `git diff 80faf7d 3c2919f --stat` = the field commit's 8 files. The merged tree compiled before any follow-up (`cube_bathymetry_node`).
- `7db10a1` test hook `publish_job_test_hook_` (node, called at the start of `runGridPublishJob` with `has_ca` and the tile count; set through `CubeBathymetryTestAccess::setPublishJobHook`) and `PublishInFlight` tests, each with `publish_thread: true` explicit, one job RUNNING (held by a latch another thread opens after 300 ms) and one WAITING: shutdown from ACTIVE, cleanup (jobs injected in INACTIVE through `publishBounded`, since nothing submits there), `~/reset` (`grid_jobs_dropped` 1), destruction of an ACTIVE node. Each asserts the exit waited for the running job (>= 0.25 s), the waiting one never ran, and no job or grid after return. `ResetLeavesTheWorkerIdle` sets `publish_thread: true` and asserts the worker exists.
- `aac50f1` drain at deactivate (review finding 1): `CoalescingWorker::drain()` waits until nothing waits and nothing runs (`coalescing_worker.h:107`); `on_deactivate` drains instead of quiescing (`cube_bathymetry_node.hpp:935`), while the publishers are still active. It cannot wait on new work (the executor is the only submitter and it is in the transition) and waits for at most two jobs, each a projection plus a send (a reliable `grid` publish is bounded by the rmw's blocking time); a job cannot block on anything else, so no timeout was added. `~/reset` keeps the dropping quiesce, cleanup/shutdown/destruction `stop()`. Tests `CoalescingWorker.DrainRunsTheWaitingJobAndWaitsForBoth`, `PublishInFlight.DeactivateSendsTheWaitingJobBeforeItReturns` (2 jobs before return, job 2 had `~/tiles`, 2 grids, nothing after); mutation back to quiesce fails it.
- `ce68269` Ctrl-C path (finding 2): `spinUntilStopped` calls `stopPublishWorker()` right after `spin()` returns, on the normal and the exception path, before `flushForStop()` (`cube_bathymetry_node.hpp:3820,3824`). The signal handler has already shut the context down when spin returns, so a job running at that instant may still publish on it; rclcpp returns silently from a publish on an invalid context (read in Rolling's `rclcpp/publisher.hpp:434-439`, the same check exists in Jazzy's). Test `StopBySignalEndsTheWorkerBeforeSpinUntilStoppedReturns` (node on its own `rclcpp::Context`, frames put straight into its tf buffer, context shut down as the signal does); it fails with the two calls removed (the waiting job ran after return).
- `d01b147` idle-window rule (item e): the merged code broke it (a window holding only `worker_wait`/`ca_build_send`/`tiles_build_send` printed a line with no clouds). `cube::publishWorkerPhases()` is passed with the timer phases to `ingestWindowIsIdle` (`cube_bathymetry_node.hpp:3544-3546`); `grid_jobs_dropped`, a `publish` phase or any cloud still make a line. Test `IngestStats.ALateWorkerPhaseAloneIsIdle`. `grid_jobs_dropped` was already counted and already printed in the counters part of the line: no change needed.
- `683907a` README worker section: default on and what that means, which thread runs and publishes what, what the worker reads and writes, memory bound, what it does not fix (demo: 30,916 soundings lost once a cycle took ~0.5 s; snapshot ~280 ms and coverage push ~240 ms stay on the soundings thread), each lifecycle exit as implemented, failed configure, steady-clock log throttles under `use_sim_time`.

### Thread-safety answers (at `683907a`)
- Worker reads/writes: `runGridPublishJob` (`cube_bathymetry_node.hpp:1674-1726`) reads only the job (snapshots `shared_ptr<const>` built fresh in `snapshotTile`, `grid_projection.cpp:71-88`, no non-const alias kept; a copy of `map_from_earth`, frame, cell size, logger, the two publisher `shared_ptr`s) and writes only `phase_timings_` (`add` only, mutex in `PhaseTimings`, `ingest_stats.h:94`), `last_ca_log_ns_`/`last_publish_error_log_ns_` (atomics, `:1634-1635`) and the test hook. `snapshotsToGridMap` has no statics. It never touches the sheet, tracker, catalog, tf buffer or `IngestStats` (all `ingest_stats_` calls are in `soundingsCallback`/`pingCallback`/`logIngestReport` on the executor, `:3502-3721`). The waiting job is touched only under the worker mutex (`submit`/merge at `coalescing_worker.h:69`, `loop` at `:149`).
- Publishers: `grid` and `~/tiles` are published only in `runGridPublishJob` (`:1691`, `:1718`), on the worker when `publish_thread` is true, inline otherwise, never both in one configuration; `~/coverage_tiles` and `~/coverage_catalog` only on the executor. `throttleDue` (`:1730`) is called by one thread per mode, so the compare-exchange never contends.
- Lifecycle exits: deactivate drains before the base deactivates the publishers (`:935`, `:965`); reset quiesces before the swap (`adoptSession`, `:2834`, executor thread); cleanup and shutdown (also from ACTIVE, which skips deactivate) go through `releaseConfiguredEntities`, which resets the worker before the publishers (`:1194-1195`); signal stop at `:3820,3824`. `pingCallback` returns unless ACTIVE (`:3563`) and is the only caller of `publishBounded` (`:3783`), so nothing submits in INACTIVE.
- Destruction order: `~CubeBathymetry` resets the worker in its body (`:111-113`), before any member is destroyed and before the base destructor; the lambda's `this` is valid at every join; `publish_worker_` (`:1638`) is declared after `phase_timings_` (`:1271`) and the atomics.
- Failed `on_configure`: the worker is created at `:594-598`; a later failure leaves an idle thread (ScopeExit at `:132` clears only backscatter/gain state), which nothing feeds (not ACTIVE) until the next configure's `reset()` at `:594`, a shutdown or the destructor.

### Verified (Rolling; Jazzy CI is the gate)
- `make -j4 cube_bathymetry_node test_node_lifecycle test_ingest_stats test_publish_worker` in `sensors_ws/build/cube_bathymetry` (configured fresh in this worktree by `colcon build --packages-select cube_bathymetry --cmake-target cube_bathymetry_node`, `MAKEFLAGS=-j4`, one worker): built, only the existing Rolling `TRANSFORM_LISTENER_HEADER_DEPRECATION` warning. Run with the build directory first on `LD_LIBRARY_PATH` (the hosted install has an older `libcube_bathymetry`).
- `./test_ingest_stats`: `[  PASSED  ] 40 tests.` (39 + 1). `ROS_DOMAIN_ID=87 ./test_node_lifecycle`: `[  PASSED  ] 68 tests.` `./test_publish_worker`: `[  PASSED  ] 10 tests.` (field 9 + 1).
- `test_grid_window` with the `(*helper_)` Rolling change made in place by a scratchpad script that restores the file after the build (never committed; `git status` clean after each): `ROS_DOMAIN_ID=87 ./test_grid_window`: `[==========] 33 tests from 5 test suites ran.` `[  PASSED  ] 33 tests.` (part 2's 23, the field's 4, this part's 6).
- ThreadSanitizer: scratch build `cmake -DCMAKE_BUILD_TYPE=None -DCMAKE_CXX_FLAGS="-fsanitize=thread -g -O1"` (and C, exe and shared linker flags), package libraries instrumented (`__tsan` symbols present). `setarch -R ./test_publish_worker` (`TSAN_OPTIONS=halt_on_error=0`): 10 passed, no report. `setarch -R ./test_grid_window --gtest_filter='PublishThread.*:PublishInFlight.*:GridWindow.TheIngestReportIsLogged:GridWindow.DroppedClouds*'`: 11 passed, two reports, both `data race ... in tf2::BufferCore::lookupFrameNumber` (`libtf2.so+0xe787`): main thread `CubeBathymetry::lookupForPing` <- `pingCallback` against the tf listener thread `setTransformImpl` (`libtf2.so`), inside uninstrumented libtf2, part 1's ping-path lookup as the field commit reported; nothing names `CoalescingWorker`, `runGridPublishJob`, `PhaseTimings` or a snapshot. TSAN cannot show: orderings the tests do not produce, races wholly inside rclcpp/rmw/DDS, ordering defects that are not data races (a grid after deactivate is mutex-ordered; the latch tests cover those), Jazzy.
- `ament_uncrustify` and `ament_cpplint` on `cube_bathymetry_node.hpp`, `coalescing_worker.h`, `ingest_stats.h`, `ingest_stats.cpp`, `test_grid_window.cpp`, `test_publish_worker.cpp`, `test_ingest_stats.cpp`: no problems.

### Not done
- Not in this pull request, as directed: `PhaseTimings::take()` and the intra-process guard (text for #189 given to the host). No grid send-error counter and `failed_` not reported (finding 8's optional part; errors are logged, throttled).
- Jazzy not built here. Nothing pushed.

## Local Review (Pre-Push)
**Status**: complete
**When**: 2026-12-01 13:08 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Verdict**: approved

**Branch**: feature/issue-188 at `c153b5c`
**Base**: origin/jazzy
**Depth**: Deep (reason: +2113 lines, a new thread in vessel lifecycle code that publishes the collision-avoidance `grid`)
**Must-fix**: 0 | **Suggestions**: 8
**Round**: 4 (round 1 of part 3; the script counts parts 1 and 2's rounds on this branch) | **Ship**: recommended — no must-fix findings; the suggestions can be applied or tracked

Part 3 (field commit `7913170` + `7db10a1`, `aac50f1`, `ce68269`, `d01b147`, `683907a`). Specialists: static analysis (cppcheck, clean), plan drift, Claude adversarial (fresh subagent), cross-model gemini and codex (both complete), and the lead's own read of `coalescing_worker.h` in full and every touched node path.

### Findings
- [x] (suggestion) The `grid` is now handed off only after the whole `~/coverage_tiles` push of the cycle (`publishDirtyTiles`), in both modes; before, it was sent right after the window build. The collision-avoidance window goes out later by `coverage_push` (~240 ms in the demo), and an exception in the coverage pass now stops a prepared grid from being sent. Dispatch the `grid` part of the job right after `prepareCaGrid`, then the tiles (the merge already handles two submits) — `cube_bathymetry/src/cube_bathymetry_node.hpp:1815-1824`
- [x] (suggestion) The PublishInFlight "did not wait for the running job" timing assertions cannot fail: `elapsedS(start)` is read after the `OpenLater` scope, whose destructor joins its 300 ms sleeper. Take the time (or record the latch state) before that scope closes — `cube_bathymetry/test/test_grid_window.cpp:1071,1095,1121,1137,1155,1210`
- [x] (suggestion) `StopBySignalEndsTheWorkerBeforeSpinUntilStoppedReturns` hangs instead of failing if an ASSERT fails while job 1 is held: the local `node` is destroyed (joining the worker) before `TearDown` opens the latch; CI then sees a whole-binary timeout. Open the latch from a guard declared after `node` — `cube_bathymetry/test/test_grid_window.cpp:1189-1192`
- [x] (suggestion) `ResetLeavesTheWorkerIdle` cannot fail (`ping()` waits for the grid, so the job is done before the reset), and `mergeGridPublishJobs` on the real job type (newest grid wins, newest-per-index tiles) has no test: the equivalence test never merges — `cube_bathymetry/test/test_grid_window.cpp:919-931,882`
- [x] (suggestion) A `~/tiles` build/send exception drops that tile's GridMap after `publishDirtyTiles` has cleared its publish-dirty flag, so a tile with no new soundings stays stale on `~/tiles` (before, the exception ended the callback); non-`std::exception` throws are counted only in `CoalescingWorker::failed()`, which nothing reports — `cube_bathymetry/src/cube_bathymetry_node.hpp:1706-1724`, `coalescing_worker.h:164` (deferred: owner: follow-up issue #189)
- [x] (suggestion) The waiting job's `tiles` map has no bound: while a running job is stuck (a reliable `grid` send at its blocking limit, say) every distinct changed tile's snapshot, evicted ones included, accumulates, and deactivate then drains all of it on the executor. Bounded today only by the send's blocking time; cap it or state the bound in the README — `cube_bathymetry/src/cube_bathymetry_node.hpp:1659-1661` (deferred: owner: follow-up issue #189)
- [x] (suggestion) `CoalescingWorker` destroys the finished job (snapshots, possibly the last publisher reference) and the dropped waiting job with `mutex_` held, so `submit` on the soundings thread waits for those frees; and `stop()` joins outside the mutex, so two concurrent `stop()` calls would both join (no caller does today; say so in the header) — `cube_bathymetry/include/cube_bathymetry/coalescing_worker.h:118-130,157-176` (deferred: owner: follow-up issue #189)
- [x] (suggestion) README lists `worker_wait` among the phases timed "on the publish worker (or inline)"; inline it is never recorded (`job.submitted` stays default) — `README.md:222-224`

### Checked and fine (no finding)
- Worker state machine: every wait has a predicate (spurious wake-ups harmless); `idle_` notified after each job and on exit; `drain` returns after `stop`; a throwing job is caught and clears `running_`; `thread_` declared last; `stop()` twice in sequence and from the worker thread are safe; only the executor submits, so `drain` at deactivate waits for at most two jobs.
- Lifetimes: `~CubeBathymetry` resets the worker first; `releaseConfiguredEntities` ends it before the publishers; jobs own `shared_ptr<const>` snapshots built fresh and the publisher `shared_ptr`s; `phase_timings_` is mutexed, throttles atomic; the test hook is never written in production and is ordered by the worker mutex in tests.
- Order and lifecycle: one FIFO worker, merges keep the newest window, nothing else publishes `grid`/`~/tiles`; deactivate drains before the base deactivates the publishers and `pingCallback` is gated on ACTIVE; reset quiesces before the swap; shutdown from ACTIVE, cleanup, a retried configure (old worker reset before the new one) and destruction all join; `spinUntilStopped` stops the worker on both paths, before the flush, no double stop.
- Same messages: stamps come from sounding time and are taken after the snapshots as before; the sparse projection walks cells in the same order. The worker path and inline path send bit-identical `grid` and `~/tiles` (test, merge-free path).
- Jazzy: `LifecyclePublisher::publish` checks an atomic `activated_` (`managed_entity.hpp:64` on `jazzy`); a publish on a shut-down context returns silently on `jazzy` too (`rclcpp/publisher.hpp:462-470` on the `jazzy` branch), and the intra-process `runtime_error` would be caught. Nothing newer than C++17 or Jazzy's rclcpp found.

### Notes for the owner (not findings)
- Default `true`: deactivate now blocks the executor until the running and waiting jobs are sent (at most two window builds plus sends; with a reliable `grid` (`QoS(10)`) each send is bounded by the rmw's blocking time). A lifecycle manager with a short transition timeout could see deactivate run long under load. The first suggestion (grid later by the coverage push) applies with the default on and off.

### Verified
- Rolling, build dir first on `LD_LIBRARY_PATH`: `make -j4 cube_bathymetry_node test_node_lifecycle test_ingest_stats test_publish_worker`; `test_ingest_stats` 40 passed, `ROS_DOMAIN_ID=87 test_node_lifecycle` 68 passed, `test_publish_worker` 10 passed; `test_grid_window` with the temporary `(*helper_)` change (reverted, `git status` clean) at `ROS_DOMAIN_ID=88`: 33 passed, all PublishThread/PublishInFlight included.
- cppcheck (warning, performance) on the changed C++ files: clean.
- Not run: ThreadSanitizer (not re-run; implementer's run relied on), Jazzy build, uncrustify/cpplint.

## Checkpoint
**Status**: complete
**When**: 2026-12-01 13:57 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: publish
**Decision**: address

Part 3. Round 1 of part 3's pre-push review approved the branch (0 must-fix, 8 suggestions). Asked whether to fix, before publishing, that the collision-avoidance `grid` is now sent only after the cycle's coverage-tiles push (suggestion 1). Owner's answer: "Fix it and the test gaps, then publish (Recommended)". So: one fix pass for suggestions 1 (grid dispatched right after it is built), 2, 3, 4 (tests that cannot fail) and 8 (README line); suggestions 5, 6, 7 become issue text for #189; then one re-review of that pass and the publish.

## Implementation
**Status**: complete
**When**: 2026-12-01 14:12 -05:00
**By**: Claude Code Agent (claude-opus-5-5)

**Branch**: feature/issue-188 at `82b01e6`
**Addressed**: Local Review (Pre-Push) at `c153b5c` (2026-12-01 13:08 -05:00)
**Commits**: 512461e, 2b59ddc, 00908c4, 276a9c3, 82b01e6

Part 3 round-1 fixes, per the owner's publish-checkpoint choice: suggestions 1, 2, 3, 4 and 8 fixed; 5, 6 and 7 deferred to follow-up issue #189.

### Actions
- [x] `grid` handed off before the coverage push: `publishBounded` dispatches the `grid` part right after `prepareCaGrid`, then the `~/tiles` part after `publishDirtyTiles`; `handoff` is one sum per cycle; only the cycle's first part sets `worker_wait`'s start and counts `grid_jobs_merged`; the merge takes the newer part's wait start when the waiting part has none; README states the order — `cube_bathymetry/src/cube_bathymetry_node.hpp` `publishBounded`, `dispatchGridPublishJob`, `mergeGridPublishJobs` (512461e)
- [x] In-flight "did not wait" timings read inside the `OpenLater` scope; with `drain`/`quiesce`/`stop` made not to wait (locally, restored) all six fail (e.g. `waited_s` 0.0017 vs 0.25) — `cube_bathymetry/test/test_grid_window.cpp` (2b59ddc)
- [x] `StopBySignal...` opens the latch from a guard declared after `node`; an injected ASSERT failure while job 1 is held now fails in 101 ms instead of hanging. The other in-flight tests use the fixture's `node_`, which `TearDown` destroys after opening the latch — `cube_bathymetry/test/test_grid_window.cpp` (00908c4)
- [x] `ResetLeavesTheWorkerIdle` removed (vacuous; `PublishInFlight.ResetJoinsTheRunningJobAndDropsTheWaitingOne` holds a job across the reset and checks the same); new `PublishJobMerge.NewestGridWinsAndTilesAreNewestPerIndex` on the real `GridPublishJob` — `cube_bathymetry/test/test_grid_window.cpp` (276a9c3)
- [x] README: `worker_wait` recorded with the worker only, counted from the cycle's first hand-off; `grid_jobs_merged` does not count a cycle's own two parts — `README.md` (82b01e6)
- [x] `~/tiles` send error leaves the tile stale; `failed()` unreported — `cube_bathymetry_node.hpp` `runGridPublishJob`, `coalescing_worker.h` (deferred: owner: follow-up issue #189)
- [x] Waiting job's `tiles` map unbounded while a send is stuck — `cube_bathymetry_node.hpp` `mergeGridPublishJobs` (deferred: owner: follow-up issue #189)
- [x] Worker frees jobs with its mutex held; concurrent `stop()` unsafe — `coalescing_worker.h` (deferred: owner: follow-up issue #189)

### The dispatch change, checked
- (a) Worker, two submits in one cycle. Grid part RUNNING when the tiles part arrives (worker was idle): the tiles part waits and runs next; the grid left before the coverage push, so earlier than before. Grid part still WAITING (worker busy, or not yet woken): the tiles part merges into it (`insert_or_assign`, newest per index), and the job runs grid then tiles, as the old single job did, submitted earlier. When the grid part itself merged into an older waiting job, its grid replaces the older one (as before) and the tiles join the same job. No tile is lost in any case; the only thing a merge drops is an older grid replaced by a newer one, as before.
- (b) Inline: `runGridPublishJob` on the grid part runs right after `prepareCaGrid`, before `publishDirtyTiles`, then the tiles part after it: the pre-field-commit order.
- (c) Per topic, order and content are unchanged: same stamps (taken where they were), same snapshots, `grid` in cycle order, each tile index newest-last. `WorkerAndInlinePublishSendTheSameMessages` passes unchanged (it compares `grid` and `~/tiles` sequences separately; nothing was adjusted). What changed is only the order across the two topics with the worker under load: grid N+1 can now merge into a waiting tiles-N part and be sent before tiles N (before, tiles N went out with grid N in one job).
- (d) `publish`, `snapshot`, `coverage_push` and `evict` are recorded at the same single sites; `handoff` is summed over the two parts and added once; `worker_wait` only for a job carrying a wait start, which only a cycle's first part sets, so at most once per cycle; `ca_build_send` and `tiles_build_send` once per job that carries them (once per cycle, fewer when merged); `grid_jobs_merged` only on the first part. By code reading; the test checks the phases' presence, not their counts.
- (e) Untested: nothing in the coverage pass (quantizers, tracker, catalog builder, `LifecyclePublisher::publish`) can be made to throw without production code. By the code: inline, `grid` is already sent when the push starts. With the worker the grid part is already submitted, but the exception leaves the executor's spin and `spinUntilStopped`'s catch calls `stopPublishWorker`, which waits for a running job and drops a waiting one: the grid goes out when its part had started (the worker was idle, the usual case) and is dropped when it was still waiting behind an earlier job. For the owner: a drain on that exception path would close it.
- (f) All six `PublishInFlight` tests pass and still set up what they say: job 1 running (the grid part, or grid and tiles merged), job 2 waiting with the next cycle's grid and the tiles (`jobs[1].has_grid`, `jobs[1].tiles > 0` still asserted in the deactivate test).

### Proposed text for #189
Follow-ups to the `publish_thread` worker (#188 part 3 review, round 1):
1. A `~/tiles` build or send exception on the worker drops that tile's GridMap after `publishDirtyTiles` has already cleared its publish-dirty flag, so a tile with no new soundings stays stale on `~/tiles` until it changes again (before the worker, the exception ended the callback). Non-`std::exception` throws are counted only in `CoalescingWorker::failed()`, which nothing reports. Re-mark the tile dirty (or retry it) on failure, and report `failed()` in the ingest report. (`cube_bathymetry_node.hpp` `runGridPublishJob`; `coalescing_worker.h` `loop`.)
2. The waiting job's `tiles` map has no bound: while the running job is stuck (a reliable `grid` send at its blocking limit, say) every distinct changed tile's snapshot, evicted tiles included, accumulates in it, and deactivate then drains all of it on the executor. Cap it, or state the bound (the send's blocking time) in the README. (`mergeGridPublishJobs`.)
3. `CoalescingWorker` destroys the finished job (snapshots, possibly the last publisher reference) and a dropped waiting job with `mutex_` held, so `submit` on the soundings thread waits for those frees; move them out of the lock. `stop()` joins outside the mutex, so two concurrent `stop()` calls would both join: no caller does today; say so in the header or make it safe. (`coalescing_worker.h` `submit`, `quiesce`, `stop`, `loop`.)

### Verification
- Rolling, `<package_worktree>/sensors_ws/build/cube_bathymetry` first on `LD_LIBRARY_PATH`: `make -j4 cube_bathymetry_node test_node_lifecycle test_ingest_stats test_publish_worker` clean; `./test_ingest_stats` `[  PASSED  ] 40 tests.`; `ROS_DOMAIN_ID=87 ./test_node_lifecycle` `[  PASSED  ] 68 tests.`; `./test_publish_worker` `[  PASSED  ] 10 tests.`
- `test_grid_window` with the temporary `(*helper_)` change (restored before every commit; `git status` clean): `ROS_DOMAIN_ID=87` `[  PASSED  ] 33 tests.` (one test removed, one added).
- ThreadSanitizer (scratchpad build, `CMAKE_BUILD_TYPE=None`, `-fsanitize=thread -g -O1` on compiler and linker, `setarch -R`, `libtsan.so.2` linked): `test_publish_worker` `[  PASSED  ] 10 tests.`, 0 reports; `test_grid_window --gtest_filter='PublishThread.*:PublishInFlight.*:PublishJobMerge.*'` `[  PASSED  ] 9 tests.`, 0 reports (the two known libtf2 reports did not appear this run).
- `ament_uncrustify` and `ament_cpplint` on `cube_bathymetry_node.hpp` and `test_grid_window.cpp`: no problems.
- Not run: Jazzy build (not available here).

## Local Review (Pre-Push)
**Status**: complete
**When**: 2026-12-01 14:19 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Verdict**: approved

**Branch**: feature/issue-188 at `bbfdec3`
**Base**: origin/jazzy
**Depth**: Deep (reason: whole-diff classification as in round 1, +2327 lines, a new thread in vessel code that publishes the collision-avoidance `grid`; this round scaled to the fix pass 512461e, 2b59ddc, 00908c4, 276a9c3, 82b01e6)
**Must-fix**: 0 | **Suggestions**: 7
**Round**: 5 (round 2 of part 3) | **Ship**: recommended — no must-fix findings; remaining suggestions can be applied or tracked

Specialists: static analysis (cppcheck warning,performance on `cube_bathymetry_node.hpp`, `test_grid_window.cpp`: clean), plan drift (the fix pass matches the owner's 13:57 checkpoint: suggestions 1-4 and 8 fixed, 5-7 to #189), Claude adversarial (fresh subagent, 0 must-fix, 1 suggestion), cross-model gemini and codex (both complete), and the lead's read of every changed path.

### Findings
- [x] (suggestion) Test flake introduced by the split: `ping()` returns when the cycle's `grid` arrives, which can now come from a job holding only the `grid` part while that cycle's `~/tiles` part waits; on a loaded host the next cycle's parts merge into it, the merged job sends tiles in `GridIndex` order (and a twice-changed tile once), and the index-by-index comparison with the inline run fails. Wait for `publishWorkerIdle` after each ping in `runSequence` — `cube_bathymetry/test/test_grid_window.cpp:869-874,896-899`
- [x] (suggestion) README overclaims: "nor for an error in it" — on the coverage-pass exception path `spinUntilStopped`'s catch stops the worker, which drops a `grid` part still waiting behind an earlier job (codex); and "on each topic the messages and their order are those of the inline path" holds only absent a merge. Qualify both (or drain instead of stop in the catch path; the process is exiting by rethrow either way) — `README.md:243-247`, `cube_bathymetry/src/cube_bathymetry_node.hpp:3851-3854`
- [x] (suggestion) No test pins the split: with 512461e reverted to one dispatch after the push, every test still passes (by reading). An inline-mode test with the job hook expecting each cycle's jobs as (`grid`, 0 tiles) then (no `grid`, n tiles) would pin it deterministically (a worker-mode `jobs[0].tiles == 0` check would flake: the tiles part can merge before the worker wakes) — `cube_bathymetry/test/test_grid_window.cpp`
- [x] (suggestion) `grid_jobs_merged` changed meaning: cycle N+1's `grid` part folding into cycle N's waiting tiles-only part counts as a merge though no window is superseded, so the counter now rises one cycle sooner and no longer implies a dropped `grid`. Count only when a waiting `grid` is replaced, or say so in the README — `cube_bathymetry/src/cube_bathymetry_node.hpp:1762-1764`, `README.md:228` (deferred: README half done in this commit; the code half (count only a replaced grid) is #189 item 16)
- [x] (suggestion) A running `~/tiles` batch holds the worker, so a newer `grid` waits for the whole batch (codex). Not a regression (the field commit's single job and the inline path do the same), but with the parts now separate, a `grid` waiting could be given priority between tile sends; text for #189 — `cube_bathymetry/src/cube_bathymetry_node.hpp:1706-1724` (deferred: posted on follow-up #189 as item 14 (comment of 2026-12-01))
- [x] (suggestion) A newest window whose snapshots project no finite cell still replaces a valid waiting `grid` in the merge, and then publishes nothing; inline would have sent the older one (gemini, pre-existing field merge semantics). Text for #189 — `cube_bathymetry/src/cube_bathymetry_node.hpp:1650-1657,1915` (deferred: posted on follow-up #189 as item 15 (comment of 2026-12-01))
- [x] (suggestion) `test_publish_worker` gate tests: if the worker starts just after a `waitFor` times out, the fatal ASSERT returns before `gate->open()` and the worker's destructor hangs on the gate (codex; field tests, the pattern round 1 fixed in `test_grid_window`). A gate-opening guard declared after the worker — `cube_bathymetry/test/test_publish_worker.cpp:167` and the quiesce/drain/stop tests

### Checked and fine (no finding)
- Interleavings of two submits against one running and one waiting slot: idle worker (grid runs, tiles wait without a wait start); grid still waiting (tiles merge in, not counted); previous cycle's tiles part waiting (grid N+1 merges in, takes the wait start, tiles kept; tiles N+1 then merge newest per index: no tile lost); previous cycle's grid+tiles waiting (grid replaced by the newer, tiles kept). An older `grid` can never follow a newer one: one submitter, one FIFO worker, merges keep the newest window.
- Grid-only and tiles-only jobs: empty parts are never dispatched; `runGridPublishJob` guards `has_ca`/`tiles.empty()` and both publishers; no empty publish, no null dereference. With no window the tiles part becomes the first part.
- Lifecycle: `publishBounded` runs only in `pingCallback`, in the node's mutually exclusive default callback group; transitions and `~/reset` are services in the same group, so nothing interleaves between the two submits (a reset "inside a cycle" cannot happen; it would only be possible with a direct cross-thread transition call, which nothing makes). Deactivate drains both parts; reset drops a waiting part of the old session after the cycle, never between its parts.
- Inline: the `grid` part runs before `publishDirtyTiles`, the tiles part after; each part publishes only its own topic, nothing twice; `handoff` and `worker_wait` not recorded.
- Phase accounting: `publish`, `snapshot`, `coverage_push`, `evict` once per cycle; `handoff` one sum with the worker only; `worker_wait` only for a job carrying a start, set by the cycle's first part (or taken over in a merge); matches the README.
- Fix note (e): the reading is right. Better than the field commit (grid never submitted when the push threw), equal to the pre-field inline path when the worker was idle, worse only when the grid part was waiting; the process ends by rethrow, so it is worth the README qualification above, not more.
- Tests: 2b59ddc's six timings now read inside the `OpenLater` scope and can fail (300 ms hold vs 0.25 s); 00908c4's guard is destroyed before `node` and opens the latch first; `ResetLeavesTheWorkerIdle` lost nothing the in-flight reset test does not check; the new merge test covers replace/keep grid, newest-per-index tiles, no tile loss and the wait start. `startWithJobsInFlight` still yields one running and one waiting job whether or not cycle 1's tiles merged into job 1.
- Jazzy: no new API; the friend-struct alias to the private nested type, aggregate `Job::Tile{...}`, `insert_or_assign` and the local guard struct are C++17.

### Verified
- Rolling, build dir first on `LD_LIBRARY_PATH`: `make -j4 cube_bathymetry_node test_node_lifecycle test_ingest_stats test_publish_worker`; `test_ingest_stats` 40 passed; `ROS_DOMAIN_ID=87 test_node_lifecycle` 68 passed; `test_publish_worker` 10 passed; `test_grid_window` with the temporary `(*helper_)` change (restored, `git status` clean) at `ROS_DOMAIN_ID=87`: 33 passed.
- Not run: ThreadSanitizer (fix pass's clean run relied on), Jazzy build (CI), uncrustify/cpplint, mutation tests.

## Checkpoint
**Status**: complete
**When**: 2026-12-01 15:03 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: publish
**Decision**: address

Part 3. Round 2 of part 3's pre-push review approved the branch (0 must-fix, 7 suggestions). Asked how to publish; owner's answer: "Small fix pass, then push (Recommended)": fix suggestion 1 (test flake from the split), 2 (README claims), 3 (a test pinning grid-first), 7 (gate guards in `test_publish_worker`) and the README half of 4, then push and open the pull request with CI as the check and NO further review round. Asked whether to post the items left alone to #189; owner's answer: "Post to #189 (Recommended)" (posted).

## Implementation
**Status**: complete
**When**: 2026-12-01 15:15 -05:00
**By**: Claude Code Agent (claude-opus-5-5)

**Branch**: feature/issue-188 at `04e9fea`
**Addressed**: Local Review (Pre-Push) at `bbfdec3` (2026-12-01 14:19 -05:00)
**Commits**: d4d2bc8, 8eea9e3, 93a4252, c10c446, 1c0ba22, 04e9fea

Owner-chosen small pass (tests and README only, no production code); no review round follows, CI is the further check.

### Actions
- [x] Test flake: `runSequence` waits for `publishWorkerIdle` (5 s limit, EXPECT on timeout) after every ping. Other worker-mode tests checked: the `PublishInFlight` set and `StopBySignal` hold whether or not the tiles part merged into job 1 before it started (they check `has_grid`, `tiles > 0` on the drained job, counts of jobs and grids), so they need no change — `cube_bathymetry/test/test_grid_window.cpp` (d4d2bc8)
- [x] README: "nor for an error in it" qualified (an error that ends the spin stops the worker, dropping a waiting `grid` part); the same-messages-and-order claim limited to no merge, with what a merge changes. Catch path unchanged — `README.md:243-253` (c10c446)
- [x] New inline-mode test `PublishThread.EachCycleDispatchesItsGridThenItsTiles` pins (grid, 0 tiles) then (no grid, n tiles) per cycle. Local revert of the split (one dispatch after the push) makes it fail at `jobs.size()` (3 instead of 6); revert restored, `cube_bathymetry_node.hpp` unchanged — `cube_bathymetry/test/test_grid_window.cpp` (8eea9e3)
- [x] `grid_jobs_merged` README text: a next-cycle grid part joining a waiting tiles-only part counts too, so a merge does not by itself mean a superseded grid — `README.md:228` (1c0ba22; deferred: code half is #189 item 16)
- [x] Running `~/tiles` batch holds a newer `grid` — (deferred: #189 item 14)
- [x] Empty newest window replaces a valid waiting `grid` — (deferred: #189 item 15)
- [x] `test_publish_worker` gate tests: `OpenOnExit` guard declared after the worker in the merge, quiesce, drain and stop tests — `cube_bathymetry/test/test_publish_worker.cpp` (93a4252)

### Verification (Rolling, this machine)
- `make -j4 cube_bathymetry_node test_node_lifecycle test_ingest_stats test_publish_worker`: built
- `./test_ingest_stats`: `[  PASSED  ] 40 tests.`
- `ROS_DOMAIN_ID=87 ./test_node_lifecycle`: `[  PASSED  ] 68 tests.`
- `./test_publish_worker`: `[  PASSED  ] 10 tests.`
- `ROS_DOMAIN_ID=87 ./test_grid_window` (with the uncommitted Rolling `(*helper_)` change, restored before every commit): `[  PASSED  ] 34 tests.` (33 + the new one)
- `--gtest_filter='PublishThread.*:PublishInFlight.*:PublishJobMerge.*' --gtest_repeat=20` with 20 busy loops on 20 CPUs (load average 19.9 at the end): 20 of 20 iterations `[  PASSED  ] 10 tests.`, exit 0
- `ament_uncrustify`, `ament_cpplint` on both changed test files: no problems
- Jazzy not compiled here; CI's Jazzy job is the first Jazzy compile (C++17, no newer gtest/rclcpp API used)

## Checkpoint
**Status**: complete
**When**: 2026-12-01 15:15 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: publish
**Decision**: publish

Part 3. The small fix pass the owner chose at the previous checkpoint ("Small fix pass, then push") is done (tests and README text only; last fix commit `04e9fea`). Per that answer the branch is pushed and the pull request opened with CI as the check and no further review round.

## Checkpoint
**Status**: complete
**When**: 2026-12-01 15:32 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: merge
**Decision**: merge

Part 3, pull request #192. CI's Jazzy job passed on the pushed head (56 of 56 test programs, including test_publish_worker and test_grid_window): the first Jazzy compile of this part. No PR-mode review round was run; the last fix pass had no review, and the owner was told so. Asked: "Merge it?" Owner's answer: "Merge now (Recommended)".

## Merge (report-only)
**Status**: complete
**When**: 2026-12-01 15:33 -05:00
**By**: merge_pr.sh (Claude Code Agent)

**PR**: #192 at `fcbda26`
**Mode**: enforce
**Scope**: package
**Conditions**: latest Integrated Review entry is at `4a7e336`, not the PR head `fcbda26` (stale review: touches `README.md`, which is not a merge-time document file)

## Plan Authored
**Status**: complete
**When**: 2026-12-01 15:36 -05:00
**By**: Claude Code Agent (claude-sonnet-5-5)
**Plan**: `.agent/work-plans/issue-188/plan.md` at `21dd3aa`

Parts 4 and 5 (coverage_assessment): merge f874ba2 then ff47b98 by hash, one package.xml conflict (drop the duplicate lifecycle_msgs test_depend, keep rosgraph_msgs). Part 4 lists the reset-gate questions (stamp-based gate, scorer-only reset ignores an idle CUBE, clock domain, future and zero stamps); part 5 states the old and new drying rules with options A (take it, recommended), B (parameter, old default), C (leave out). coverage_assessment builds on Rolling here in 28 s (no Nav2 dependency).

## Plan Review
**Status**: complete
**When**: 2026-12-01 15:39 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Verdict**: ready

**Issue**: #188 — Field import: cube_bathymetry (2026-10-23), grid window, soundings queue, ingest report, publish thread, coverage reset gate and drying rule
**Plan**: `.agent/work-plans/issue-188/plan.md` at `21dd3aa` (parts 4 and 5)
**Branch**: `feature/issue-188`
**Serves**: The project's goal of a trustworthy coverage figure for an operator; no design document beyond `coverage_assessment/README.md` (checked: none is kept for this package).

### Evaluation

| Dimension | Verdict | Notes |
|---|---|---|
| Scope | Good | Four field commits in one package; 10 files change (`git merge-tree` against `ff47b98`: +616 -51). One or two pull requests both work. |
| Issue alignment | Good | Parts 4 and 5 of #188 as listed; parts 1 to 3 merged (#190 to #192). |
| File targeting | Good | Verified: `git merge-tree --write-tree HEAD f874ba2` and `... ff47b98` both conflict only in `coverage_assessment/package.xml`; the diff against HEAD is exactly the 10 listed files. The `rosgraph_msgs` `find_package` (CMakeLists line 128) sits inside `if(BUILD_TESTING)` (line 97). |
| Consequences | Needs work | The part 4 risk the plan puts to the owner rests on a misreading of when the CUBE publishes (finding 1); the part 5 effect on `area_meeting_standard` is stated wrong (finding 2); the interface decision being reversed is not named (finding 3). |
| Principle alignment | Good | Merge by hash; tests come with the field commits; missing cases listed for follow-up commits. The S-44 6.1.0 3.2.2 citation is still unchecked (the plan says so). |
| ADR compliance | Good | ADR-0013 only. |
| ROS conventions | Good | Scorer subscribes to `grid` with `rclcpp::QoS(10)` (reliable, volatile, `coverage_assessment_node.hpp:566-567`); the CUBE publishes `grid` with depth 10 volatile (`cube_bathymetry_node.hpp:565`). No transient-local grid, so a late-joining scorer cannot receive an old grid (and starts with no gate anyway). |

### Findings

1. **[Consequences] (major) Part 4, item 1: the "scorer-only reset ignores an idle CUBE" risk is mostly not there; reframe it before the owner is asked.** The CUBE calls `publishBounded()` only from its soundings callback (`cube_bathymetry_node.hpp:3810-3815`), after `geo_map_sheet_->addSoundings(soundings, timestamp)` (line 3804), and `addSoundings` sets `last_update_time_` to that ping's `header.stamp` whenever the ping changed a tile (`geo_map_sheet.cpp:133-136`; `sheetStampNs()` at line 1596 returns it, a header stamp stored in a `steady_clock` type, despite its "steady-clock ns" comment). So an idle CUBE (boat stopped, sonar off) publishes no `grid` at all: after a scorer-only reset `area_covered` reads 0 until the next ping with or without the gate, which is what the reset is for. The first ping stamped after the reset that changes a tile yields a grid stamped with that ping, which passes and clears the gate. The gate drops fresh data only when: (a) pings arrive but change no tile (all soundings rejected or outside admission): the grid carries the old stamp and is ignored; (b) a ping is stamped before the reset but ingested after it (soundings queue latency): one or two grids, made good by the next; (c) the source's clock is behind the scorer's (host skew: delay equal to the skew; a bag replayed without `use_sim_time`: ignored until the stamps pass the reset, WARN after 60 s). Also: the scorer consumes `grid`, the vessel-centred CA window (`ca_window_radius_m`), not `~/tiles`, so after a scorer-only reset only the window's cells come back, whatever the gate; coverage outside it is gone until revisited. Resolution: no code change; rewrite item 1 and the owner question with this reading; retarget the planned test to (a) (scorer-only reset, then an old-stamped grid is ignored and a grid stamped after the reset clears the gate), and add one README sentence: a scorer-only reset restarts the score from the CUBE's current window, not from the CUBE's whole sheet.
2. **[Consequences] (minor) Part 5: the stated effect on `area_meeting_standard` is wrong.** The plan says dried cells were judged "at a negative depth, where sqrt(a^2+(b*d)^2) was larger than a, so it can also fall for a marginal cell". Under the old rule a cell with depth < 0 neither covered nor competed (`coverage_assessor.cpp` before `fef36ef`: `continue` before the standard test), so it was never judged. Under the new rule a per-source `area_meeting_standard` can only rise. The union figure can fall in one case: a cell where a dried source with the smaller uncertainty now beats a submerged one and is judged at `a`, failing where the submerged source met `allowed(d)`. Also restate the old rule exactly: covered iff depth finite and >= 0; only such sources competed; the standard was judged at that (non-negative) depth. Correct the plan text and the pull request description; the implementer confirms that the field's dried/submerged tie test (or a new one) covers the union falling.
3. **[Consequences] (minor) Part 5 reverses a recorded interface decision; name it.** The "above the surface is not covered" rule came from unh_marine_autonomy #406 (cited in this repository's `.agent/work-plans/issue-164/progress.md:356`), and `docs/interfaces.md:284` (both GitHub and field `jazzy`) says "The assessing node must implement this rule, so that producer and consumers read one statement"; line 304 states `area_covered` the old way. The follow-up issue in unh_marine_autonomy should cite #406 and those lines with the message comments (`CoverageAssessment.msg` 17-27 and 49, `CoverageContribution.msg` 8-12 and 30), and the pull request should say the node departs from the stated interface until it lands.
4. **[Consequences] (nit) The 60 s WARN wording.** It blames clock mismatch ("the source's stamps are not on this node's clock"); in case (a) of finding 1 (a CUBE whose sheet last changed more than 60 s before the reset) it fires for a source on the right clock. Leave as is, or list it in #189.
5. **[Principle alignment] (nit) Verification text is stale.** `<package_worktree>/build.sh` and `test.sh` exist now (not missing). The demo's threshold: `demo_params.yaml` sets 0.7, but the field `marine_simulation/README.md` bullet says `coverage_threshold` (0.5); quote the parameter, not a number.

### Other checks (no finding)

- Demo auto reset (field `unh_marine_simulation`, `README.md:833-875`): `/asv_sim/sim_reset`, then the CUBE's `~/reset`, then, after the CUBE answers or 10 s, the scorer's: the CUBE first, as the gate assumes. A CUBE reset that is refused (`draft_dir` set) or times out leaves its old sheet; its next grid passes the gate (fresh stamp) and brings the window back: a CUBE failure, not the gate's.
- Zero stamp: the CUBE cannot produce one after a ping; passes and never clears (test `WithoutAResetStampsAreNotJudgedAndAZeroStampIsNeverGated`). Future stamp: clears at once (WARN at reset when a source's latest stamp is ahead); no test, as the plan says.
- Several sources: separate `SourceState`, one `reset_ns` for all; B's grid cannot clear A's gate. Publisher restart: no GID check; a restarted CUBE stamps from its first ping and clears the gate.
- `h_surface` non-finite is rejected before scoring (`coverage_assessor.cpp:35`), so the new rule cannot count cells against a missing surface.
- `test_coverage_assessor` has 34 cases after the merge, as stated.

### Summary

The merge plan is right as written (one conflict, resolution correct, test-only dependency). The part 4 risk put to the owner is overstated: the CUBE publishes only after a ping, stamped with that ping, so the gate costs data only for pings that change nothing, queue latency or clock skew; document it and test case (a), no code change. Part 5 needs its effect on `area_meeting_standard` and the reversed #406 decision stated correctly before the owner decides.

### Recommended Actions

- [ ] Rewrite part 4 item 1 and its owner question per finding 1; retarget the scorer-only reset test; add the README sentence on the CA window.
- [ ] Correct the part 5 old rule and `area_meeting_standard` effect (finding 2) in the plan and the pull request description.
- [ ] Name unh_marine_autonomy #406 and `docs/interfaces.md:284,304` in the follow-up issue and the pull request (finding 3).
- [ ] Findings 4 and 5: #189 or fold in.

## Checkpoint
**Status**: complete
**When**: 2026-12-01 18:33 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: plan
**Decision**: proceed

Parts 4 and 5. The plan review's verdict was ready, with five corrections to the plan's text (the reset-gate risk reframed: no code change, a README sentence and a test aimed at pings that change no tile; the old drying rule stated exactly; unh_marine_autonomy #406 and `docs/interfaces.md` named; the 60 s WARN wording; stale verification text). Asked how to deliver; owner's answer: "Two pull requests, part 4 first (Recommended)". Asked which drying rule; owner's answer: "Take the field rule (Recommended)": part 5 imports `fef36ef` and `ff47b98` as they are, and an unh_marine_autonomy issue is drafted for his approval to update the message comments and the interface document that state the old rule.

## Implementation
**Status**: complete
**When**: 2026-12-01 19:02 -05:00
**By**: Claude Code Agent (claude-opus-5-5)

**Branch**: feature/issue-188 at `cd2dbeb`
**Plan**: `.agent/work-plans/issue-188/plan.md` at `21dd3aa`, Part 4 only, as corrected by the Plan Review (2026-12-01 15:39) and the Checkpoint (2026-12-01 18:33: two pull requests, part 4 first)
**Commits**: 06622f2 (merge), f3c1e4c, cd2dbeb

Part 4. Part 5 (`fef36ef`, `ff47b98`) follows in its own pull request.

### Actions
- [x] Merge, hashes kept: fetched `refs/remotes/gitcloud/jazzy` from the scratch bare clone into `refs/tmp/field`, `git merge --no-ff f874ba2`, deleted the ref; no remote added. `31aea50` and `f874ba2` are ancestors of HEAD; `fef36ef` and `ff47b98` are not (`git merge-base --is-ancestor`). One conflict, `coverage_assessment/package.xml`: dropped the field's `<test_depend>lifecycle_msgs` (already a `<depend>`, line 34), kept `<test_depend>rosgraph_msgs` with its comment (line 52). No markers left; the merge changes exactly `README.md`, `coverage_assessment/{CMakeLists.txt,README.md,package.xml,src/coverage_assessment_node.hpp,test/test_coverage_assessment_node.cpp}` (06622f2)
- [x] Gate code: unchanged, as the plan review settled.
- [x] Tests (f3c1e4c), four node tests the five field tests do not cover, each asserting what the code does; the README's test list names them:
  - `AScorerOnlyResetIgnoresGridsWhoseSheetHasNotChangedSince` (`test_coverage_assessment_node.cpp:2469`): the CUBE not reset keeps sending its sheet stamped 90 s before the scorer's reset; each grid is ignored (held 0, `area_covered` 0), the more-than-60-s WARN fires for a source on the right clock, and the first grid stamped after the reset restarts the score from that grid alone (50, not the old 40 plus 50).
  - `OneSourceClearingItsGateDoesNotClearAnothers` (`:2513`): B's fresh grids clear B's gate (B 40) while A's pre-reset grids stay ignored (A 0) until A sends a fresh one.
  - `AFutureStampClearsTheGateAtOnce` (`:2563`): the reset WARNs `was stamped after this reset` for a source ahead; a pre-reset grid is ignored, a future-stamped one clears the gate, and a pre-reset grid after it is folded in (100). By design; the gate cannot guard against a source ahead of the node clock.
  - `AZeroStampDoesNotClearTheGate` (`:2605`): a zero stamp passes an armed gate (40) and leaves it armed (later pre-reset grids counted, coverage stays 40). The field test `WithoutAResetStampsAreNotJudgedAndAZeroStampIsNeverGated` covers only "passes".
  - Mutation checks (reverted, not committed): clearing every source's gate on one source's fresh grid fails `OneSourceClearing...` (`:2542`); clearing the gate on a zero stamp fails `AZeroStamp...` (`:2629`).
  - Every wait is `spinUntil` with a 10 s or 20 s limit.
- [x] README (cd2dbeb), `coverage_assessment/README.md`: new paragraph at line 161: a scorer-only reset restarts the score from the CUBE's current `grid` window (`ca_window_radius_m`, not its whole sheet) on the next ping that changes a tile; until then the source scores 0, and its grids stay ignored while their stamps stay before the reset (pings that change no tile; a source whose clock is behind, such as a bag replayed without `use_sim_time`); nothing in the message tells that wait from "no data". The 60 s WARN's description (line 148-150) now also names a source on the right clock whose sheet last changed more than 60 s before the reset. The WARN's log text (`coverage_assessment_node.hpp:906-908`) is unchanged: it blames the clock only, and a fix spans two string lines; proposed for #189 below.

### Confirmations (merged code)
- Gates are per source: `reset_gate_ns`, `ignored_by_gate`, `last_gate_log` live in `SourceState` (`coverage_assessment_node.hpp:256`, fields at `:289-302`); `onGrid` takes `*sources_[index]` (`:796`) and `ignoredByResetGate` (`:866`) and `clearResetGate` touch only that source; `resetSession` arms every source with one `reset_ns` (`:1072`, `:1081-1083`). Test `OneSourceClearing...` shows it.
- Subscription QoS: `rclcpp::QoS(10)` per grid source (`:595-600`): reliable, volatile, depth 10. No latched grid reaches a scorer late; the CUBE's `grid` publisher is depth 10 volatile (`cube_bathymetry_node.hpp:565`, per the plan review).
- `rosgraph_msgs` is test-only: `<test_depend>` only (`package.xml:52`); `find_package(rosgraph_msgs REQUIRED)` and the link at `CMakeLists.txt:128-130`, inside `if(BUILD_TESTING)` (`:97` to `:165`). It is included only by the test (`test_coverage_assessment_node.cpp:64`). A `-DBUILD_TESTING=OFF` configure was not run (the package is installed here, so it would prove nothing).
- What an operator sees while a reset waits: the reset's answer says `a grid stamped before the reset is ignored until each source sends a newer one` (`:1121-1122`, only when the clock is non-zero); the emptied assessment is published at once (`:1103-1104`), and the waiting source reports `area_covered` 0, the same as a source that has sent nothing; per source an INFO `ignoring a grid stamped ... s before the last reset` (WARN past 60 s, throttled, `:898-918`) and an INFO `first grid from after the reset` when it clears (`:890`); the 10 s `Holding` line counts `N from before a reset ignored` (cumulative, `:1420-1428`). Nothing on the `coverage_assessment` topic tells "waiting after a reset" from "no data".

### Found in the field code
- `TheGateClearsWhenTheSimClockIsSetBack` (field test) fails on Rolling, deterministically (3 of 3 runs alone, every full run). The gate clears as intended (WARN `reads earlier than the reset`), but Rolling's `tf2_ros::Buffer`, on the jump back, clears the static cache too (Rolling `tf2/src/static_cache.cpp`: `clearList() {populated_ = false;}`; Jazzy: `clearList() {}`), so `a/map <- earth` is gone (`Static cache is empty`) and the grid stays unplaced. On Jazzy the static cache survives the jump, so the test is expected to pass in CI's Jazzy job. Not fixed (no Rolling patching); proposed for #189 below. Nothing else found that is wrong and certain.

### Proposed for #189
1. **Rolling: a sim clock set back empties the scorer's static TF.** On Rolling `tf2` clears the static cache on a backward time jump (`StaticCache::clearList` sets `populated_ = false`; Jazzy's is a no-op). After a simulation restart under `use_sim_time`, `coverage_assessment` loses every static transform it got once from `/tf_static` (transient local, not resent) and cannot place a source's grid until the node is reconfigured. The field test `TheGateClearsWhenTheSimClockIsSetBack` fails on Rolling for this reason (the reset gate itself clears). Decide at the `jazzy` to `rolling` merge: re-subscribe or rebuild the TF listener on a backward jump, or have the test resend its static transforms after setting the clock back (the second fixes only the test).
2. **The 60 s reset-gate WARN blames the clock only.** `coverage_assessment_node.hpp:906-908` says "If this goes on, the source's stamps are not on this node's clock (use_sim_time?)". It also fires for a source on the right clock whose sheet last changed more than 60 s before the reset (a CUBE that was not reset, pings that change no tile; test `AScorerOnlyResetIgnoresGridsWhoseSheetHasNotChangedSince`). Reword to name both causes; the README already does.

### Verification (Rolling, this machine; Jazzy not compiled here, CI's Jazzy job is the Jazzy check; C++17 only, no newer gtest or rclcpp API)
- `colcon build --symlink-install --packages-select coverage_assessment --parallel-workers 4 --build-base <scratchpad>/b/build --install-base <scratchpad>/b/install --allow-overriding coverage_assessment` (in `sensors_ws`, after `source ../env.sh`): `Summary: 1 package finished [37.7s]` (the Rolling `tf2_ros` deprecation warnings only)
- `./test_coverage_assessor`: `[  PASSED  ] 30 tests.` before and after (part 4 does not touch it)
- `ROS_DOMAIN_ID=87 ./test_coverage_assessment_node`: before the merge 53 tests (`grep -c '^TEST'` at `cc245c0`); after the merge, before my additions: 58 tests, `[  PASSED  ] 57 tests.`, `[  FAILED  ] NodeTest.TheGateClearsWhenTheSimClockIsSetBack` (Rolling tf2, above); after my additions: 62 tests, `[  PASSED  ] 61 tests.`, the same one Rolling failure. Run 10 times in a row (full binary, `ROS_DOMAIN_ID=87`): 10 of 10 `[  PASSED  ] 61 tests.`, and each time the only failure is `TheGateClearsWhenTheSimClockIsSetBack` (about 20 s, its timeout). The four new tests passed 10 of 10
- `ament_uncrustify` and `ament_cpplint` on `coverage_assessment/test/test_coverage_assessment_node.cpp` (the only changed source file): `No code style divergence`, `No problems found`
- Scratch build and logs removed afterwards.

### Not done
- `pre-commit run --all-files` and the push: not this phase. `-DBUILD_TESTING=OFF` configure not run (see above).

## Local Review (Pre-Push)
**Status**: complete
**When**: 2026-12-01 19:10 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Verdict**: changes-requested

**Branch**: feature/issue-188 at `43d48d6`
**Base**: origin/jazzy
**Depth**: Standard (reason: about 560 changed code and test lines over 5 package files, in a safety-relevant scoring path; part 4 of #188, the coverage_assessment reset gate)
**Must-fix**: 1 | **Suggestions**: 7
**Round**: 1 | **Ship**: continue — round 1: 1 must-fix (mechanical); the first round always re-reviews after fixes

Ran on Rolling: `colcon build --packages-select coverage_assessment --parallel-workers 4` (scratch build and install, Rolling tf2_ros deprecation warnings only); `test_coverage_assessor` 30 of 30 pass; `ROS_DOMAIN_ID=87 test_coverage_assessment_node` 61 of 62 pass, the one failure `TheGateClearsWhenTheSimClockIsSetBack`; `ament_cpplint`, `ament_uncrustify` (both changed C++ files) and `xmllint package.xml` clean. Not run: any Jazzy build (CI is the check).

Rolling failure, checked against tf2: the diagnosis is right. The log shows `Detected jump back in time. Clearing TF buffer.`, then the gate's `reads earlier than the reset` WARN (the gate clears), then `cannot place its grid ... Static cache is empty`. ros2/geometry2 `rolling` `tf2/src/static_cache.cpp:63`: `clearList() {populated_ = false;}`; `jazzy` `:54`: `clearList() {}`. Both branches' `BufferCore::clear()` call `clearList()` on every frame, and both `tf2_ros::Buffer::onTimeJump` call `clear()` on a backward jump. The test's transforms are all static and `sourceFromRaster` looks up at `TimePointZero`, so on Jazzy the lookup survives and the test should pass. The Rolling defect, for #189: a node that lives through a simulation clock set back loses every static transform it got from `/tf_static`. Those transforms are transient local and are not sent again, so every grid stays unplaced and nothing is assessed until a lifecycle walk or a restart. The node fails closed and says so (a WARN every 10 s), and it happens only in simulation. Every tf2_ros user on Rolling is hit the same way, so it is a medium-severity defect, not a safety one.

Cross-model: gemini and codex both complete. Not adopted: gemini 4 (include order: `ament_cpplint` reports no problems); gemini 3 (a source 1 to 59 s behind clears when its stamps reach the reset, so it is not dropped indefinitely; the wording is already #189 item 2); gemini 5 (`rclcpp::Time` cannot be negative). Merged below: gemini 2 with codex 1, gemini 1 with codex 2 and the Claude adversarial pass's item 2, gemini 6 with codex 3, gemini 7 with codex 6.

### Findings
- [x] (must-fix) `stamp_ns >= source.reset_gate_ns` admits a grid stamped exactly at the reset time. The gate's own argument (the comment at :852-857) only gives "stamped no later than" the reset for an old session's grid, so equality is an old grid. Under `use_sim_time` with a paused or coarse `/clock` (a sim paused for the reset between runs), the CUBE's last old grid can carry the very tick the scorer resets on. That grid passes, clears the gate, and folds the old run back in. Use `>`: a fresh grid stamped exactly at the reset is then ignored, which costs one cycle. Add a sim-time test with `/clock` held at T across the reset, with no clock set back, so it also passes on Rolling — `coverage_assessment/src/coverage_assessment_node.hpp:888`
- [x] (suggestion) The set-back branch clears the gate on the first stamped grid, whatever its stamp. A grid of the old timeline still queued when the clock moves back (sim restarted right after a reset), or a small NTP step back on the system clock while the backlog drains, folds the old run in, and the WARN blames a sim restart. Cheap tightening: while `now_ns < reset_gate_ns`, keep ignoring a grid stamped after `now_ns` (it is from the old timeline), and clear only on one stamped at or before it. Alternatively, clear only under sim time or for a jump larger than a threshold — `coverage_assessment/src/coverage_assessment_node.hpp:876`
- [x] (suggestion) `rclcpp::Time(msg.header.stamp)` throws when `stamp.sec < 0`, and it now runs before the conversion's `try` (:806). A malformed grid that the conversion used to reject (and warn about per source) now lands in `guarded`, counts in `callback_exceptions` and logs "Unhandled exception". Compute `sec * 1000000000LL + nanosec`, as `onArea` does, and treat a negative stamp as unjudged — `coverage_assessment/src/coverage_assessment_node.hpp:868`
- [x] (suggestion) `TheGateClearsWhenTheSimClockIsSetBack` asserts that the gate cleared only through grid placement, so on Rolling it fails with "the gate kept ignoring the source", which is not the cause. Assert the `reads earlier than the reset` WARN, or `grids_before_reset` not rising, before the placement check, or republish the static transforms after the jump — `coverage_assessment/test/test_coverage_assessment_node.cpp:2453`
- [x] (suggestion) The planned test of the gate and the `max_held_cells` latch together (plan item 8) is neither added nor listed for #189, and `ResetClearsTheHeldLimitAndAssessmentsResume` sends zero-stamped grids, which bypass the gate. Add the test or list it in #189 — `coverage_assessment/test/test_coverage_assessment_node.cpp:2637`
- [x] (suggestion) The gate clears on per-topic ordering, but reliable delivery is ordered only per writer. A CUBE process restart, with old and new writers overlapping on one topic, can deliver a fresh grid before an old one. State the single-writer assumption in the README, or keep the cutoff past the first fresh grid — `coverage_assessment/src/coverage_assessment_node.hpp:888`
- [x] (suggestion) The README says dropping the first fresh grid or two "costs nothing" because the CUBE resends its window. A tile that leaves the window (`ca_window_radius_m`) before the first accepted grid is not resent, so say "nearly nothing" and name that case — `coverage_assessment/README.md:140`
- [x] (suggestion) The more-than-60-s WARN repeats every 10 s for as long as a healthy CUBE that was not reset stays idle after a scorer-only reset, and it names the wrong cause. This is already #189 item 2. Consider also making it a WARN once per gate and an INFO after that — `coverage_assessment/src/coverage_assessment_node.hpp:904`

## Implementation
**Status**: complete
**When**: 2026-12-01 19:38 -05:00
**By**: Claude Code Agent (claude-opus-5-5)

**Branch**: feature/issue-188 at `871dbca`
**Addressed**: Local Review (Pre-Push) at `43d48d6` (2026-12-01 19:10 -05:00)
**Commits**: 97cc8b4, f4ef121, e0fa743, 6f92f01, 1cb63ce, fd9848b, e9c790b, 3dec063, 871dbca

### Actions
- [x] (must-fix) A grid stamped exactly at the reset is an old one: `stamp_ns > reset_gate_ns`; the SourceState and ignoredByResetGate comments, the reset's answer ("a grid stamped at or before the reset is ignored") and the README say so. New test `AGridStampedExactlyAtTheResetIsIgnored` (`/clock` held at T = 1000 s across the reset, no set back: three grids stamped T ignored and the gate stays armed; one stamped T + 0.5 s clears it; then a grid stamped T is used). Fails with the old `>=` (local revert, rebuilt: "a grid stamped exactly at the reset was not judged an old one"), passes restored. No other test stamps a fresh grid exactly at the reset (real-clock tests stamp `io_->now()` after it; the sim tests stamp before the reset or on the set-back timeline) — `coverage_assessment_node.hpp` (97cc8b4)
- [x] (suggestion) Set-back branch: while the node clock reads earlier than the gate, only a grid stamped no later than that clock clears it (WARN now also gives the grid's stamp); one stamped after it is from the old timeline, counted in `grids_before_reset` and ignored, with its own throttled INFO. The legitimate case still clears (field test's grids stamped 10 s with the clock at 10 s). New test `AnOldTimelineGridAfterTheSimClockIsSetBackIsStillIgnored` (asserted on counters and the WARN, so it runs on Rolling); fails with the old code ("a grid of the old timeline cleared the gate after the clock was set back"), passes restored. README states the residual: an old grid stamped before a set-back clock is not told from a new one (a small system-clock step back while old grids drain), and a new-timeline grid stamped ahead of the node clock waits for the next — `coverage_assessment_node.hpp` (f4ef121)
- [x] (suggestion) Negative stamp: nanoseconds computed as `onArea` does; `stamp_ns <= 0` is unjudged (no gate, no clear, not recorded as `last_stamp_ns`), and the conversion rejects it per source as before. New test `ANegativeStampIsRejectedByTheConversionNotTheGate` (grids_rejected rises, callback_exceptions 0, gate still armed); fails on the previous code ("Unhandled exception in the grid callback") — `coverage_assessment_node.hpp` (e0fa743)
- [x] (suggestion) `TheGateClearsWhenTheSimClockIsSetBack` asserts the gate's clearing first (the `reads earlier than the reset` WARN, `grids_before_reset` unchanged), then resends the static transforms and checks placement. It now passes on Rolling. The node's own loss of static TF on Rolling is unchanged and stays for #189 (the README does not claim otherwise) — `test_coverage_assessment_node.cpp` (6f92f01)
- [x] (suggestion) Plan item 8: new test `GridsFromBeforeTheResetDoNotLatchTheHeldLimitAgain` (the latching grids, stamped before the reset, keep arriving after it: ignored, held 0, `withheld_held_limit` not rising, a fresh grid assessed at 100) — `test_coverage_assessment_node.cpp` (1cb63ce)
- [x] (suggestion) Single-writer assumption stated in the README and the SourceState comment (fd9848b; e9c790b rewraps a comment line that fd9848b left over 100 columns) — `README.md`
- [x] (suggestion) "costs nothing" now "costs nearly nothing", naming a tile that leaves the `ca_window_radius_m` window before the first accepted grid (README and the ignoredByResetGate comment) — `README.md` (3dec063)
- [x] (suggestion) The 60 s WARN text names both causes (an unchanged sheet, a source on another clock); `AScorerOnlyReset...` asserts it. Repeat rate (every 10 s while idle; WARN once per gate then INFO) left as is — `coverage_assessment_node.hpp` (871dbca; deferred: rate to #189)

### Proposed for #189 (updates the two items there)
1. Rolling static TF loss on a sim clock set back: unchanged for the node. The field test now resends the static transforms after the jump (so it passes on both distributions); the node itself still cannot place grids after a simulation restart on Rolling until reconfigured.
2. The 60 s reset-gate WARN: its text now names both causes (871dbca). Remaining: it repeats every 10 s for as long as a healthy CUBE that was not reset stays idle after a scorer-only reset; consider a WARN once per gate and INFO after.
3. New: the set-back clearing cannot tell an old grid stamped before the set-back clock from a new one, so a small step back of the system clock while old grids drain can still fold one in. Option: clear on a set back only under `use_sim_time` (on the system clock, an NTP step back then costs the size of the step).

### Verification (Rolling, this machine; Jazzy not built here, CI's Jazzy job is the check; C++17, no newer rclcpp or gtest API)
- `colcon build --symlink-install --packages-select coverage_assessment --parallel-workers 4` with `--build-base`, `--install-base` and `--log-base` in the scratchpad (after `source ../env.sh`, in `sensors_ws`): `Summary: 1 package finished [37.7s]` (Rolling tf2_ros deprecation warnings only)
- `./test_coverage_assessor`: `[  PASSED  ] 30 tests.`
- `ROS_DOMAIN_ID=87 ./test_coverage_assessment_node`, 10 runs in a row: 10 of 10 `[  PASSED  ] 66 tests.` (62 before plus 4 new); `TheGateClearsWhenTheSimClockIsSetBack` passes on Rolling now
- Old-code checks: items 1 and 2 (and 3) each failed on the previous code (local revert of the header, rebuilt) and passed restored
- `ament_uncrustify` and `ament_cpplint` on `coverage_assessment_node.hpp` and `test_coverage_assessment_node.cpp`: `No code style divergence`, `No problems found`
- Scratch build, install and colcon log folders removed.

### Not done
- Push, `pre-commit run --all-files`: not this phase.

## Local Review (Pre-Push)
**Status**: complete
**When**: 2026-12-01 19:45 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Verdict**: approved

**Branch**: feature/issue-188 at `7e07a16`
**Base**: origin/jazzy
**Depth**: Standard (reason: whole-branch diff of about 1140 lines over 8 files in a scoring path, classified as in round 1; this round centred on the fix commits 97cc8b4..871dbca)
**Must-fix**: 0 | **Suggestions**: 9
**Round**: 2 | **Ship**: recommended — no must-fix findings; remaining suggestions can be applied or tracked

Ran on Rolling: `colcon build --packages-select coverage_assessment --parallel-workers 4` (scratch build, install and log bases, removed after); `test_coverage_assessor` 30 of 30 pass; `ROS_DOMAIN_ID=87 test_coverage_assessment_node` 66 of 66 pass (one run); `ament_cpplint` and `ament_uncrustify` on both changed C++ files clean. Not run: any Jazzy build (CI is the check; no new API, plain int64 arithmetic, `rosgraph_msgs` test-only and declared).

Decision table for `ignoredByResetGate` (gate G, node clock N, stamp S > 0; S <= 0 always passes unjudged, without clearing):
- N > G (normal): S <= G ignored; S > G clears. An old grid is stamped no later than G, so none passes in the ordinary order (CUBE reset first, same clock). A fresh grid at exactly G is ignored until a sounding stamped after G changes the sheet; not for ever on a healthy system.
- N == G (/clock paused across the reset): same as above. Every grid stamped T is ignored until the clock advances; a paused sim delivers no new soundings, so nothing fresh is lost.
- N < G (set back): S <= N clears (new timeline); S > N ignored as old. A new-timeline grid stamped ahead of N is ignored, but this is bounded: the next grid stamped <= N clears, and at worst the gate clears by the normal rule once the new clock passes G. The CUBE stamps grids with an earlier sounding stamp and publishes after processing, so a persistent lead over the scorer's clock needs a scorer whose /clock lags by more than that latency; not a healthy system. No must-fix.
- Wall time: sensor stamps slightly behind cost the first fresh grid or two (documented); ahead clears at once (documented limit).
- `e0fa743`: `int64(sec) * 1000000000LL + uint32 nanosec` widens to int64 without overflow; a negative sec gives S <= 0 and the conversion rejects it (grid_map's `rclcpp::Time` throws, caught as `grids_rejected`), as before the field commit (test verified).

Cross-model: gemini and codex both complete. Not adopted: codex 1 (an old grid stamped one tick ahead of the scorer's lagging /clock clears the gate: the settled "a future stamp clears the gate at once" limit; a margin would cost fresh data), gemini 3 (system clock step back: deferred to #189), gemini 4 (a second reset after a sim set back while old grids drain: old grids are then ahead of the clock, the same known limit, and the reset WARNs when it sees one). Gemini 1 and 2 downgraded from must-fix: a malformed stamp's grid is ignored or rejected either way, and the INFO-only logging is the deferred WARN topic. The review-gemini/codex prompt and findings files are left untracked in this folder.

### Findings
- [x] (suggestion) `ignored` is read right after the set-clock-to-10 loop with no drain; a 999.5 grid published on the loop's last iteration can arrive later and be counted, failing both `EXPECT_EQ(grids_before_reset, ignored)` (small window). Add `h.spinFor(0.3)` before the read, as the new test does — `coverage_assessment/test/test_coverage_assessment_node.cpp:2455`
- [x] (suggestion) Comments still say "before" for the at-or-before rule or are now inexact: `grids_before_reset` doc (:97), "grids stamped before this are the old session's" (:1106), `last_stamp_ns` "a non-zero one" (now positive only, :299), "would be ignored until the clock is set back" (a source behind is freed only by a stamp after the reset, :939) — `coverage_assessment/src/coverage_assessment_node.hpp:97`
- [x] (suggestion) The tests match "reads earlier than the reset", which both the clearing WARN and the set-back ignore INFO contain; they pass only because the capture handler drops INFO. Match a phrase unique to the WARN (e.g. "cannot be compared with the reset") — `coverage_assessment/test/test_coverage_assessment_node.cpp:2523`
- [x] (suggestion) The gate clears and `last_stamp_ns` is recorded before conversion, so a grid that then fails conversion (including sec < 0 with nanosec >= 1e9, whose computed stamp is positive) can clear the gate or set a false "ahead" stamp. Clear and record only after the grid converts; keep the early drop of old stamps — `coverage_assessment/src/coverage_assessment_node.hpp:885`
- [x] (suggestion) After a set back, a new-timeline grid stamped ahead of the scorer's clock is ignored, bounded by the next grid stamped <= the clock or by the clock passing the old reset (could be long), with only a throttled INFO. A small tolerance (clear on S <= N + ~1 s, still far below old-timeline stamps after a real restart) would remove it; else say in the README how long it can last. The set-back ignore path, and an unchanged sheet under 60 s old, never escalate to WARN (with the #189 WARN item) — `coverage_assessment/src/coverage_assessment_node.hpp:899` (deferred: posted on follow-up #189 (items 20 and 22 of the 2026-12-01 comment on part 4))
- [x] (suggestion) "a fresh grid stamped exactly at it is ignored, which costs one cycle": it costs until a sounding stamped after the reset changes the sheet; with /clock paused, every grid stamped at the reset tick is ignored until the clock moves. The README does not say this — `coverage_assessment/src/coverage_assessment_node.hpp:873`
- [x] (suggestion) The latch test resends only `second` and `third` after the reset, which fit the two-block budget, so it shows the stale grids dropped but not a stale backlog able to latch again. Resend all three — `coverage_assessment/test/test_coverage_assessment_node.cpp:2879`
- [x] (suggestion) plan.md still describes `>=` and clearing on any grid after a set back; update it to the implemented rules — `.agent/work-plans/issue-188/plan.md`
- [x] (suggestion) `sheetStampNs` is documented as "steady-clock ns" but carries the soundings header stamp, which the gate relies on being on the scorer's clock; correct it and point at the gate (outside this diff) — `cube_bathymetry/src/cube_bathymetry_node.hpp:1594`

## Checkpoint
**Status**: complete
**When**: 2026-12-01 22:25 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: publish
**Decision**: address

Part 4. Round 2 of part 4's pre-push review approved the branch (0 must-fix, 9 suggestions). Asked how to publish; owner's answer: "Small fix pass, then push (Recommended)": suggestions 1 to 4 and 6 to 9 are fixed (4 is the one code change: clear the gate and record the stamp only after the grid converts), then the branch is pushed and the pull request opened with CI as the check and NO further review round. Suggestion 5 and the three items proposed by the fix pass go to #189; owner's answer: "Post to #189 (Recommended)" (posted).

## Implementation
**Status**: complete
**When**: 2026-12-01 23:02 -05:00
**By**: Claude Code Agent (claude-opus-5-5)

**Branch**: feature/issue-188 at `04dd203`
**Addressed**: Local Review (Pre-Push) at `7e07a16` (2026-12-01 19:45 -05:00)
**Commits**: 44e52fa, 84b9231, 5957f7f, f34ffcb, 5859153, 24fc16e, 3755d60, da5f863, 04dd203

Small fix pass on part 4 (owner: no review round follows; CI is the further check).

### Actions
- [x] Drain before reading `ignored` in the set-back test (`h.spinFor(0.3)`) — `coverage_assessment/test/test_coverage_assessment_node.cpp:2455` (44e52fa)
- [x] Stale comments to the at-or-before rule and positive stamps: `grids_before_reset` doc, the reset's gate comment, the 60 s WARN comment (f34ffcb); the `last_stamp_ns` doc with the conversion fix (5957f7f) — `coverage_assessment/src/coverage_assessment_node.hpp:97`
- [x] Tests match "cannot be compared with the reset", only in the clearing WARN — `coverage_assessment/test/test_coverage_assessment_node.cpp:2523` (84b9231)
- [x] The gate only judges before the conversion (old stamps still dropped there); onGrid records `last_stamp_ns` and clears the gate, with the same log line, only after the grid has converted (`GatePass`, `clearResetGateOnGrid`). A grid that converts is handled as before; a grid the gate ignores no longer records its stamp either. New test `AFreshGridThatFailsTheConversionDoesNotClearTheGate` (fresh stamp an hour ahead, more layers than data): failed on the previous code ("a fresh grid that failed the conversion cleared the gate"), passes now; it also checks the next reset does not report the source as ahead. README follow-up in 24fc16e — `coverage_assessment/src/coverage_assessment_node.hpp:885` (5957f7f)
- [x] Set-back tolerance and WARN escalation — `coverage_assessment/src/coverage_assessment_node.hpp:899` (deferred: posted on follow-up #189, items 20 and 22 of the 2026-12-01 comment on part 4)
- [x] A grid stamped exactly at the reset costs until a sounding stamped after the reset changes the sheet; with /clock paused every grid at the reset tick is ignored until the clock moves (comment and README) — `coverage_assessment/src/coverage_assessment_node.hpp:873` (5859153)
- [x] Latch test resends all three old grids; expected numbers unchanged (all ignored; the >= 6 wait is met in two rounds of three) — `coverage_assessment/test/test_coverage_assessment_node.cpp:2879` (3755d60)
- [x] plan.md states the implemented rules (strictly after, by a grid that converts; after a set back only a stamp at or before the clock) — `.agent/work-plans/issue-188/plan.md` (04dd203)
- [x] `sheetStampNs` comment: the soundings header stamp in a steady_clock time_point; the scorer's reset gate relies on it. Comment only — `cube_bathymetry/src/cube_bathymetry_node.hpp:1594` (da5f863)

### Verification
Rolling only (Jazzy cannot be built here; CI's Jazzy job is the Jazzy check). `colcon build --packages-select coverage_assessment --parallel-workers 4` with build, install and log bases in the scratchpad (removed after): `Summary: 1 package finished [38.3s]`. `test_coverage_assessor`: `[  PASSED  ] 30 tests.` `ROS_DOMAIN_ID=87 test_coverage_assessment_node`, 10 runs in a row: `[  PASSED  ] 67 tests.` each run (66 before + 1 new). `ament_uncrustify` and `ament_cpplint` on `coverage_assessment_node.hpp`, `test_coverage_assessment_node.cpp`, `cube_bathymetry_node.hpp`: `No problems found` each.

## Checkpoint
**Status**: complete
**When**: 2026-12-01 23:03 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: publish
**Decision**: publish

Part 4. The small fix pass the owner chose at the previous checkpoint is done (last fix commit `04dd203`; one code change, `5957f7f`: the gate is cleared and the stamp recorded only after the grid converts). Per that answer the branch is pushed and the pull request opened with CI as the check and no further review round.

## Checkpoint
**Status**: complete
**When**: 2026-12-01 23:20 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: merge
**Decision**: merge

Part 4, pull request #193. CI's Jazzy job passed on the pushed head `25e2a04` (56 and 15 test programs; test_coverage_assessment_node passed, including the sim-clock set-back test): the first Jazzy compile of this part. No PR-mode review round was run; the last fix pass had no review, and the owner was told so. Asked: "Merge it?" Owner's answer: "Merge now (Recommended)".

## Merge (report-only)
**Status**: complete
**When**: 2026-12-01 23:20 -05:00
**By**: merge_pr.sh (Claude Code Agent)

**PR**: #193 at `25e2a04`
**Mode**: enforce
**Scope**: package
**Conditions**: latest Integrated Review entry is at `4a7e336`, not the PR head `25e2a04` (stale review: touches `README.md`, which is not a merge-time document file)

## Implementation
**Status**: complete
**When**: 2026-12-01 23:33 -05:00
**By**: Claude Code Agent (claude-opus-5-5)

**Branch**: feature/issue-188 at `fea3566`
**Plan**: `.agent/work-plans/issue-188/plan.md` at `21dd3aa`, Part 5, as corrected by the Plan Review (2026-12-01 15:39) and the Checkpoint (2026-12-01 18:33: two pull requests; the owner takes the field drying rule as it is)
**Commits**: a43f6fb (merge), 5bd716f, ab4ad18, 50e649f, fea3566

Part 5, the drying rule. Part 4 is merged (#193).

### Actions
- [x] Merge, hashes kept: fetched `refs/remotes/gitcloud/jazzy` from the scratch bare clone into `refs/tmp/field`, `git merge --no-ff ff47b98`, deleted the ref; no remote added. Conflicts: none (the expected conflicts with part 4 did not arise: part 4 changed `coverage_assessment_node.hpp` and `coverage_assessment/README.md` in other places; the node takes only the field's new above-surface WARN text, the README the field's rule text next to part 4's reset-gate section, unchanged). Part 4's gate code and tests are untouched. The merge changes exactly `AGENTS.md`, `coverage_assessment/README.md`, `coverage_assessor.h`, `coverage_assessment_node.hpp`, `coverage_assessor.cpp`, `test_coverage_assessor.cpp`. `31aea50`, `f874ba2`, `fef36ef`, `ff47b98` are all ancestors of HEAD (`git merge-base --is-ancestor`); `ff47b98` is the field branch's tip, so the whole field branch is contained (a43f6fb)
- [x] Test `MixedDriedAndSubmergedCellsKeepTheInvariantsAtEveryTide` (`test_coverage_assessor.cpp`): two sources, columns dried-only meeting, dried-only failing, both (dried winner fails), submerged-only, none; exact figures and per-column verdicts at surface 0, then at eight surfaces from -20 to +20 m: covered, per-source covered and unique constant, `expectInvariants` at each (meeting <= covered <= total, per-source areas at most the assessment's, sum of unique at most covered, verdict counts). Not a fix; on the pre-merge assessor it fails (covered 40 instead of 80, and so on) (5bd716f)
- [x] Test `ADriedWinnerCanLowerTheUnionMeetingArea`: a = 0.5, b = 0.1; A elevation +0.5 u 0.55, B elevation -10 u 0.6. Surface 3: union meets 100 (A at depth 2.5 meets and wins). Surface -1: A dries (depth -1.5, 100 cells above the surface), judged at a, fails and still wins: union meets 0 while B alone meets 100; covered stays 100; same in either source order. Pins behaviour, not a fix; on the pre-merge assessor it fails at the union figure (`area_meeting_standard` 100 instead of 0, line 656), which shows this is the change the plan review named (ab4ad18)
- [x] `coverage_assessor.h:87` said the rules are "exactly those of" the message comments; now names the coverage rule as the exception pending those comments. Comment only, no test (50e649f)
- [x] README `coverage_assessment/README.md` (fea3566): new section *The drying rule*: the old and new rules stated exactly (where the clamp applies); operator notes: `area_covered`, per-source covered and unique no longer depend on the surface, so the demo's automatic reset (the `demo_auto_reset` node's `coverage_threshold`, launch argument `auto_reset_coverage_threshold`, unh_marine_simulation; named by parameter, from the field `marine_simulation` README and `demo_params.yaml`) no longer moves with the tide; per-source meeting can only rise, the union's can fall in the one case (test named); a wrong tide, datum or sign shows only in `area_meeting_standard` and the above-surface WARN (cells more than 1 m above); a missing or stale surface still stops the pass, a static tide transform has no age; the `marine_interfaces` message comments and `docs/interfaces.md` in unh_marine_autonomy still state the old rule (from unh_marine_autonomy#406) until updated there. "The judging rules are those of the message comments" now names the exception; the invariants paragraph names the per-source ones; the WARN paragraph says the WARN and `area_meeting_standard` (not the WARN alone) are the remaining signals. The top-level `README.md` does not state the rule (checked), so it is unchanged.

### Review answers
- 3a, consistency: none found inconsistent. `coverage_assessor.cpp:82-109`: coverage needs only a finite elevation (`:82`); the raw depth is used only for the above-surface count (`:88`, a strict `< -1 m` test, as intended); `judged = max(depth, 0)` (`:101`) is computed before both the per-source test (`:102`) and the union's tie-break and winner depth (`:105-108`), and the union verdict uses `win_depth`, the judged depth (`:122`). `area_unique` (`:119-120`) and per-source covered (`:93`) depend only on coverage. No other code reads depth: `assessment_raster.cpp` uses the verdicts only; the node only passes `h_surface` and logs the count (`coverage_assessment_node.hpp:1670-1676`). `standard.allowed()` squares `b*depth`, but no raw negative depth reaches it now.
- 3b, invariants: they hold by construction (a source's covered and meeting are counted only where it covers, union meeting only where covered); the field test `UniqueAndPerSourceCountDriedCells` checked them on one mixed grid with no failing or uncovered cells; the new test checks them across tides with every cell kind.
- 3c: pinned by `ADriedWinnerCanLowerTheUnionMeetingArea` and stated in the README. The message comments already allow a single source's `area_meeting_standard` above the assessment's (`CoverageContribution.msg` 21-23), so no stated invariant breaks.
- 3d: `assessArea` throws on a non-finite surface (`coverage_assessor.cpp:36-38`); the node never reaches it then: `waterSurface` returns `kUnavailable` for a failed lookup or a non-finite height (`coverage_assessment_node.hpp:1407`, `:1417-1419`) and `kStale` when the tide or tide boat transform is older than `water_surface_max_age` (30 s, `tooOld` `:1387-1395`); the tick then skips the pass and the last assessment stays published (`:1594-1621`). So no cell is counted against a missing or stale surface. Coverage itself no longer depends on the surface at all; only the standard and the above-surface count do. A static tide transform (stamp 0) is never judged stale (`:1390`), as before.

### Found in the field code
- The stale "exactly those of the message comments" claims (header and README), fixed above. Nothing else wrong and certain.
- Note: running the test binary with only `env.sh` sourced loads the older `libcoverage_assessment_core.so` from `~/project11/rolling/sensors/install` (7 of 34 failures, the new-rule tests); with the scratch install's `setup.bash` sourced it loads the new one. All results below are with the scratch install sourced (checked with `ldd`).

### Proposed for #189
1. **A wrong surface under 1 m shows only in the standard.** With the drying rule, the above-surface WARN (cells more than 1 m above the surface) and `area_meeting_standard` are the only signs of a wrong tide, datum or sign; an error under 1 m reaches neither the count nor coverage. Consider a WARN on the fraction of an area's covered cells above the surface at all (any negative depth), or on a sudden jump of the count, so a datum fault does not need a 1 m error to show.
2. **A static tide transform is never stale.** `tooOld` returns false for stamp 0 (`coverage_assessment_node.hpp:1390`), so a static `map_tide` (a test or a misconfigured launch) is used for ever. Before the drying rule a wrong static surface also showed as lost coverage; now only in the standard. Consider a one-time WARN when the water surface transform is static.

### Verification (Rolling, this machine; Jazzy not built here, CI's Jazzy job is the check; C++17, no newer rclcpp or gtest API)
- `colcon --log-base <scratch>/log build --packages-select coverage_assessment --parallel-workers 4 --build-base <scratch>/build --install-base <scratch>/install --allow-overriding coverage_assessment` (in `sensors_ws`, after `source ../env.sh`): `Summary: 1 package finished [40.9s]` (clean build at `fea3566`)
- `./test_coverage_assessor`: `[  PASSED  ] 34 tests.` after the merge (as the field says; 30 before), `[  PASSED  ] 36 tests.` at `fea3566`; 60 shuffled runs after the merge with no failure
- Old-rule checks: both new tests fail on the pre-merge `coverage_assessor.cpp` (restored, rebuilt, 36 pass)
- `ROS_DOMAIN_ID=87 ./test_coverage_assessment_node`, 5 runs in a row at `fea3566`: 5 of 5 `[  PASSED  ] 67 tests.` (67 before this part; the merge adds no node test)
- `ament_uncrustify` and `ament_cpplint` on `coverage_assessor.cpp`, `coverage_assessor.h`, `coverage_assessment_node.hpp`, `test_coverage_assessor.cpp`: `No problems found` each
- Scratch build, install and log folders removed.

### Not done
- Push, `pre-commit run --all-files`: not this phase. The unh_marine_autonomy issue for the message comments and `docs/interfaces.md`: not opened (as directed).

## Local Review (Pre-Push)
**Status**: complete
**When**: 2026-12-01 23:41 -05:00
**By**: Claude Code Agent (claude-opus-5-5)
**Verdict**: approved

**Branch**: feature/issue-188 at `c9e4e83`
**Base**: origin/jazzy
**Depth**: Standard (reason: 7 files, about 390 lines, a scoring rule change in the core; part 5 of 5)
**Must-fix**: 0 | **Suggestions**: 4
**Round**: 1 | **Ship**: recommended — no must-fix findings; remaining suggestions can be applied or tracked

Specialists: static reading of the full changed files; Claude adversarial (fresh subagent); cross-model gemini and codex (both complete, no must-fix). Governance and plan drift: no concern (part 4 is on `origin/jazzy`; the top-level README does not state the rule, checked).

Checked from the code (`coverage_assessor.cpp:80-127`): one coverage test, a finite float elevation (`:82`), used for per-source covered, union covered and `area_unique`; NaN and +-inf do not cover, and the accumulator never stores a non-finite elevation (`source_accumulator.cpp:177-189`); `h_surface` is finite (`:36`), so `depth` is finite. One judged depth, `max(depth, 0)` (`:101`), used for the per-source test, the tie-break and the winner's depth; the union verdict (`:122`) uses it. The equal-uncertainty tie gives the dried source (judged 0), the smaller allowance: fail closed, order-independent. Invariants hold by construction; `expectInvariants` checks all three stated ones plus verdict counts, and the new tests fail on the old rule. Above-surface count: raw depth, strict `< -1 m`, metres, positive down: correct. Surface: unavailable, non-finite, stale, too far or misconfigured skips the whole pass (`coverage_assessment_node.hpp:1590-1621`), keeping the last assessment published; `area_covered` no longer depends on the surface but is withheld with the rest (stricter than needed, safe). No other place in the repository states or relies on the old rule (grep for "depth >= 0", "above the water surface", "dries", "not covered"; launch, config, `bag_to_geotiff` clean).

Ran (Rolling, scratch build/install, scratch `setup.bash` sourced, `ldd` confirmed the scratch `libcoverage_assessment_core.so`): `colcon build --packages-select coverage_assessment --parallel-workers 4`: 1 package finished; `test_coverage_assessor`: 36 passed, and 20 shuffled repeats all passed; `ROS_DOMAIN_ID=87 test_coverage_assessment_node`: 67 passed. Not run: Jazzy build (CI is the check; nothing beyond C++17 and `<algorithm>`'s `std::max` on two doubles). Scratch removed.

Notes for the owner (not findings): (1) the old `depth >= 0` test also kept out a finite elevation far above the surface (a source with a sign or datum fault, or a positive finite sentinel); such a cell now counts as covered and shows only in the above-surface WARN and count. No producer in this repository emits a finite sentinel (`grid_projection.cpp` writes only snapshot cells; others are NaN). (2) Since coverage no longer needs the surface, the node could publish `area_covered` while the surface is unavailable or stale; today it withholds the whole pass.

### Findings
- [ ] (suggestion) README "can fall, in one case: ... the dried source has the smaller uncertainty" also happens at equal uncertainty (the tie goes to the dried source; `DriedAndSubmergedWithEqualUncertaintyTheDriedOneSuppliesTheVerdict` shows it): say "the smaller or an equal uncertainty"; same in the test comment — `coverage_assessment/README.md:401-403`, `coverage_assessment/test/test_coverage_assessor.cpp:631-633`
- [ ] (suggestion) The meets formula still reads with the raw depth: "`<= standard.allowed(depth)`" and "`u <= sqrt(a^2 + (b*depth)^2)`"; write the judged depth `max(depth, 0)` — `coverage_assessment/include/coverage_assessment/coverage_assessor.h:101-102`, `coverage_assessment/README.md:357-358`
- [ ] (suggestion) Operator notes overstate: a wrong surface "shows only in" `area_meeting_standard` and the WARN, but a sub-metre error can change neither (a dried cell that still passes at `a`): say "can show only in"; and "a missing or stale surface still stops the pass" lists lookup failure, non-finite, stale, but the pass also stops when the tide boat is too far or the surface is misconfigured — `coverage_assessment/README.md:409-417`
- [ ] (suggestion) Optional: a node-level test with an above-surface cell just over `a`, checking the published assessment (covered, below standard) and `coverage_grid.meets_standard` 0 at that cell, not NaN; the core tests cover the rule, the raster uses only the verdicts — `coverage_assessment/test/test_coverage_assessment_node.cpp`

## Checkpoint
**Status**: complete
**When**: 2026-12-02 08:47 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: publish
**Decision**: publish

Part 5. Round 1 of part 5's pre-push review approved the branch (0 must-fix, 4 suggestions). The host applied the three wording suggestions in one text-only commit after the review (`dd00cce`; cpplint and uncrustify clean on the two C++ files; no rebuild, comments only); the fourth (an optional node-level test) is not done. Asked whether to push and open the pull request; owner's answer: "Push and open the PR (Recommended)", saying `Closes #188`. Asked whether to open the unh_marine_autonomy issue for the stale interface comments; owner's answer: "Open it" (rolker/unh_marine_autonomy#443). Asked whether to post part 5's four items to #189; owner's answer: "Post to #189" (items 23 to 26).

## Checkpoint
**Status**: complete
**When**: 2026-12-02 09:02 -05:00
**By**: Claude Code Agent (claude-fable-5-2)
**Decided-by**: owner
**After**: merge
**Decision**: merge

Part 5, pull request #194. CI's Jazzy job passed on the pushed head `2fcdbad` (56 and 15 test programs; test_coverage_assessor and test_coverage_assessment_node passed): the first Jazzy compile of this part. No PR-mode review round was run; the host's text-only wording commit `dd00cce` had no review, and the owner was told so. Asked: "Merge it?" Owner's answer: "Merge now (Recommended)". This is the last part: the field branch's tip `ff47b98` is contained in `jazzy` after the merge.

## Merge (report-only)
**Status**: complete
**When**: 2026-12-02 09:03 -05:00
**By**: merge_pr.sh (Claude Code Agent)

**PR**: #194 at `2fcdbad`
**Mode**: enforce
**Scope**: package
**Conditions**: latest Integrated Review entry is at `4a7e336`, not the PR head `2fcdbad` (stale review: touches `AGENTS.md`, which is not a merge-time document file)
