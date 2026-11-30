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
