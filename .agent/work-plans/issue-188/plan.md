# Plan (parts 4 and 5 of 5): Field import: cube_bathymetry (2026-10-23), grid window, soundings queue, ingest report, publish thread, coverage reset gate and drying rule

## Issue

https://github.com/rolker/cube_bathymetry/issues/188  (Part of #188; parts 1 to 3 are merged as #190, #191, #192; follow-ups live in #189)

## Context

Both parts are in the `coverage_assessment` package, which scores how much of a survey area the CUBE grids cover (`area_covered`, `area_meeting_standard`) and is what an operator reads as "area covered". The field commits are the last four of the field `jazzy`, unreviewed demo code:

- Part 4: `31aea50` (node, test, CMakeLists, package.xml; +381 -7) and `f874ba2` (README and AGENTS docs). A defect fix: grids queued before a `~/reset` folded the old run back in (373,602 cells, 0 right after the reset, 367,507 ten seconds later, 2026-10-23 08:37).
- Part 5: `fef36ef` (assessor, node log text, 2 test files; +191 -42) and `ff47b98` (docs). A RULE CHANGE in scoring.

Settled: `git merge --no-ff` with hashes kept. The four are the last commits of the branch, so merging `f874ba2` brings part 4 and merging `ff47b98` brings everything. Pull request(s) to `jazzy` saying `Part of #188` (`Closes #188` on the last one only if the owner says so). Records ride in the pull request, follow-ups are separate commits, no Rolling patching, what is left alone goes to #189. One pull request or two is the owner's choice at the plan checkpoint: the sections below are written so either works (two: part 4 first, then part 5 from the new `jazzy`).

## Approach

How to fetch: in the worktree, `git fetch /tmp/claude-1000/-home-roland-project11/42151452-c5e7-474d-8f77-e1082cca8d23/scratchpad/import/cube_bathymetry.git refs/remotes/gitcloud/jazzy:refs/tmp/field`, merge by hash, `git update-ref -d refs/tmp/field`. No remote is added. The implementer writes the merge commit message with the conflicts and resolutions.

### 1. The merge (checked with `git merge-tree --write-tree HEAD <hash>`; HEAD `1e091d7`, merge base `7913170`)

- Merging `f874ba2` and merging `ff47b98` report the same single conflict: `coverage_assessment/package.xml`. `README.md`, `AGENTS.md`, `coverage_assessment/CMakeLists.txt`, `coverage_assessment_node.hpp` and `test_coverage_assessment_node.cpp` auto-merge (they were touched by #182 on `jazzy`, in other places).
- `package.xml`, one hunk after `launch_testing_ros`: field adds `<test_depend>lifecycle_msgs</test_depend>` and `<test_depend>rosgraph_msgs</test_depend>`; HEAD (#182) removed the `lifecycle_msgs` test_depend because it is now a `<depend>` (line 34). Resolution: drop the field's `lifecycle_msgs` line (already a `<depend>`; keeping both would declare it twice), keep the `rosgraph_msgs` test_depend with its comment. Result: `rclpy`, `rcutils`, `rosgraph_msgs` as test depends, no markers.
- Check after merge: no markers (`grep -n '^<<<<<<<\|^=======\|^>>>>>>>'`); `git diff HEAD --stat` lists only files the four field commits touch (for `31aea50` and `f874ba2`: the four `coverage_assessment` files, the two READMEs; for part 5 also `coverage_assessor.h/.cpp`, `test_coverage_assessor.cpp`, `AGENTS.md`) and nothing else; the `coverage_assessment/CMakeLists.txt` `find_package(rosgraph_msgs REQUIRED)` and link line sit inside `if(BUILD_TESTING)` and do not collide with #182's explicit `find_package` list (read the merged file; #182 declared the packages the package includes, and `rosgraph_msgs` is a test-only include of `/clock`).

### 2. Part 4: the reset gate (`31aea50`, `f874ba2`)

How it decides "from before a reset" (read from the commit, to be confirmed by the implementer in the merged code):
- `resetSession` stores the node clock's `now()` as each source's `reset_gate_ns` (zero when the clock reads 0, i.e. sim time before `/clock` starts: no gate). `onGrid` calls `ignoredByResetGate` before conversion: a grid whose `header.stamp` is positive and at or before the gate is dropped (as implemented; the field commit had "earlier than") and counted in `stats_.grids_before_reset` (in the 10 s "Holding ..." status line) and logged per source, throttled (INFO; WARN if more than 60 s before the reset).
- The stamp is the CUBE's `sheetStampNs()`, the header stamp of the latest soundings message that changed the sheet (`map.setTimestamp(job.ca_stamp_ns)`, `cube_bathymetry_node.hpp:1694,1922`), so it is sensor time, not build time. It is compared with the scorer's node clock.
- As implemented: the gate clears on the first grid of that source stamped strictly after it that converts (a grid stamped exactly at it is an old one; assumes one publisher's grids arrive in order); while the node clock reads earlier than the gate (it was set back: sim restart), only on a grid stamped at or before that clock (WARN), a grid stamped after it being from the old timeline and still ignored; and on `configure` (new `SourceState`). A zero stamp is never gated and never clears the gate; a negative one is not judged and the conversion rejects it. The gate clears, and the source's latest stamp is recorded, only once the grid has converted. A reset while inactive arms the gate too.

Questions the implementer answers from the merged code (with `file:line`) and reviewers re-check:
1. **Legitimate grid dropped, and for how long.** The gate drops by sensor stamp, not arrival. If the scorer is reset and the CUBE is not (or the CUBE is idle after its reset), every CUBE grid carries the old stamp until a soundings message changes the sheet, so the source is ignored for as long as the boat is not pinging (stationary, in transit with the sonar off); `area_covered` reads 0 while the CUBE holds data, then, on the first fresh ping, the whole resident window returns at once (the CUBE resends all resident tiles, per the commit's comment). The commit's docs say "reset the CUBE first". Decide: acceptable and documented (the reset order is the contract), or a README sentence plus a status-line figure of the age of the newest ignored grid. Answer by test: a CUBE grid with an old stamp after a scorer-only reset (not in the field tests).
2. **Clock domain and sim time.** Stamps (sensor clock) against `get_clock()->now()` (system clock, or `/clock` under `use_sim_time`). A source on another clock (bag replay without sim time, a host with skewed time) is ignored until a stamp passes the gate; the 60 s WARN is the only sign. The test with `/clock` set back covers only "node clock earlier than the gate". Not caught (stated in the docs): a clock set back before the reset. State what the operator sees in each case.
3. **A reset while grids are in flight from several boats or sources.** The gate is per source, set to one `now()` for all sources in one loop; the first grid after the gate clears only that source. Check: a source that is slow to send (one boat, 5 MB grids over a link) keeps its gate until it sends; an in-flight old grid from source B cannot clear source A's gate (separate `SourceState`); the order assumption (grids in order per publisher, reliable depth 10) holds for QoS reliable only; confirm the subscription QoS in the code.
4. **A grid stamped in the future, or zero.** A future-stamped grid is after the gate, so it clears the gate at once and every old grid behind it passes; the reset logs a WARN only when the source's latest stamp is already ahead. A zero stamp passes and does not clear. Both are by design in the commit; confirm each is covered by a test (zero: `WithoutAResetStampsAreNotJudged...`; future: none, so add one or record it as a gap).
5. **A publisher restart.** A restarted CUBE (new process, stamps still on the same clock) sends fresh stamps and clears the gate; a restarted CUBE after a clock reset is the clock-set-back case. Check there is no per-publisher identity (the gate does not look at publisher GID).
6. **What the operator sees.** The reset service answer says "a grid stamped before the reset is ignored until each source sends a newer one"; the status line counts ignored grids; INFO/WARN per source. Is there anything on `coverage_assessment` itself that distinguishes "reset, waiting for data" from "no data"? Answer from the code.
7. **The new dependency.** `rosgraph_msgs` as `test_depend` and `find_package(rosgraph_msgs REQUIRED)` inside `if(BUILD_TESTING)`: confirm it is test-only (a build with `-DBUILD_TESTING=OFF` must not require it), that the `package.xml` and the CMake agree, and that CI's Jazzy image has the package (it ships with ROS core).
8. **Test coverage of each**: queued-before-reset race; zero and unreset stamps; inactive and reconfigure; `/clock` set back; `setTimestamp` to `header.stamp` contract. Missing, to be added as follow-up commits or listed in #189: scorer-only reset (item 1), future stamp (item 4), two sources with one gate clearing (item 3), a reset with gate and `max_held_cells` latch together.
9. The default stays as the field has it (gate always on, no parameter); the plan does not add one. The owner can ask for a parameter at the checkpoint.

Follow-up commits (separate): README sentence for item 1 if the owner wants it, the missing tests above. Everything else goes to #189.

### 3. Part 5: the drying rule (`fef36ef`, `ff47b98`). The OWNER decides at the checkpoint.

Old rule (before `fef36ef`, `coverage_assessor.cpp`): depth = `h_surface - elevation`; a source covers a cell only when `depth` is finite and `>= 0`; a cell whose depth is below `-kNegativeDepthMargin` (1 m) is "above surface", counted and WARNed but not covered; the standard is judged at the raw depth.
New rule: a source covers a cell whenever its elevation is finite, whatever the sign of the depth; the standard is judged at `max(depth, 0)` (a cell above the surface gets the allowance `a`, the strictest, fail closed, cited to IHO S-44 6.1.0 3.2.2); the tie between equal uncertainties uses that judged depth; the above-surface count and WARN stay, the WARN now says those cells count as covered.

What changes in the outputs: `area_covered`, `area_unique` and every per-source `area_covered` no longer fall when the tide falls (the demo lost about 0.5 percentage points at each low water); `area_meeting_standard` can rise for dried cells (judged at depth 0 instead of a negative depth, where `sqrt(a^2 + (b*d)^2)` was larger than `a`, so it can also fall for a marginal cell); `meets_standard` in `coverage_grid` follows. `area_covered` therefore now means "surveyed seabed whatever the tide", not "surveyed seabed under water at this moment". A wrong sign, datum or stale tide now inflates coverage instead of deflating it; the 1 m WARN is the only guard.

Dependents of the meaning: the `marine_interfaces` message comments `CoverageAssessment.msg` (lines 17 to 24 and 49) and `CoverageContribution.msg` (lines 8 to 11 and 30) still say "finite depth >= 0" (unh_marine_autonomy repository, a different repository: a separate issue and pull request there, not part of this plan); `docs/interfaces.md` in that repository; this repository's `README.md` and `coverage_assessment/README.md` (the field docs `ff47b98` already rewrite the latter and AGENTS.md, and say the node departs from the message comments until they change); consumers of the topic: the demo package's `demo_perspective.py` and `demo_manager.yaml` (`marine_simulation` in unh_marine_simulation) read `area_covered` for the 70 % auto reset, so a rule change moves when the demo resets. The demo report (not read here) calls the design open.

The two old tests that asserted the old rule and were rewritten: `WaterSurfaceShiftChangesTheVerdict` (at surface -3 it asserted `area_covered == 0`; now 100, still failing the standard at depth 0: allowance 0.5 below uncertainty 0.6) and `NegativeDepthIsNotCoveredAndCellsBelowMinusOneAreCounted` (asserted covered 30, columns 5 to 7 only; renamed `NegativeDepthIsCovered...` and now asserts 80, columns 0 to 7); a third, `NegativeDepthOutsideThePolygonIsNotCounted`, changes its covered expectation 0 to 16. Four new tests cover a falling tide, the depth-0 allowance, a dried/submerged tie and unique/per-source credit.

Options:
A. Take the rule as the field has it. The field machines can fast-forward from GitHub `jazzy`; the meaning of `area_covered` changes on every consumer, and the message comments contradict the code until the unh_marine_autonomy follow-up lands (the field docs say so).
B. Take the commits but keep the old rule as the default behind a parameter (for example `drying_counts_as_covered`, default false). The field machines would then differ in behaviour from the field branch unless they set the parameter, and the branches diverge in code (the field code has no parameter), so a fast-forward on the field machines is not possible without a later commit on the field side. New code, new tests, and not reviewed by the field.
C. Do not import part 5 now. GitHub `jazzy` and the field branch diverge: `fef36ef` and `ff47b98` would exist only on the field branch, and every later field commit on top of them stays unmergeable by fast-forward until resolved (revert, or import later). Part 4 can still be merged by hash alone: `f874ba2` is an ancestor of the part-5 commits, so GitHub keeps the prefix property and the field machines can fast-forward to a later merge of part 5.
Recommendation: A, with the unh_marine_autonomy comment change filed now as a separate issue and the pull request's description stating the meaning change, because the owner's lead decided the rule on 2026-10-23, fast-forward for the field machines is kept, and a parameter (B) would keep a rule the field decided against. If the owner will not decide yet, C is safe for correctness, and part 4 stands alone. Whichever is chosen, the checkpoint records it.

### 4. Verification

- Jazzy cannot be built on this machine (Rolling only); CI's Jazzy job is the Jazzy check, and the pull request waits for it (part 3's CI built the whole package set).
- On Rolling here (checked 2026-12-01 on the current `jazzy`-based branch, before the merge): `coverage_assessment` builds and its tests are registered (15, of which 7 lint). Nothing blocks it: it does not depend on Nav2. Command, in the package worktree, using a build base in the session scratchpad so the worktree stays clean: `cd <package_worktree>/sensors_ws && source ../env.sh && colcon build --symlink-install --packages-select coverage_assessment --build-base <scratchpad>/b/build --install-base <scratchpad>/b/install --allow-overriding coverage_assessment` (28 s; the Rolling `tf2_ros` header deprecation warnings are expected, not part of this change). Then `cd <scratchpad>/b/build/coverage_assessment && ctest -R test_coverage_assessor` (0.07 s, passes now). The node tests (`ctest -R test_coverage_assessment_node`, timeout 300 s) are the reset-gate tests and need `rosgraph_msgs` from Rolling, which is there. `<package_worktree>/build.sh` and `test.sh` do the same into `sensors_ws/build` (both missing today; do not leave them untracked). Run after the merge for part 4 (the new gate tests) and again for part 5 (`test_coverage_assessor`: 34 cases). Remove the scratch build afterwards.
- A failure outside the new gate and drying tests is reported in the pull request, not fixed here (no Rolling patching).
- Expect an uncrustify, cpplint and xmllint run on the new code; `pre-commit run --all-files` before pushing.

### 5. Note: the later merge of `jazzy` into `rolling` (not work for this plan)

`origin/rolling` is 64 commits ahead and `jazzy` 128 ahead (merge base `f3ca1e3`). `rolling` has 8 commits of its own in `coverage_assessment` (#182 Rolling port: `tf2` `.hpp` includes, `grid_map_core` target link, TF listener on the node's own thread, the test `InertWaitable`, the `/tf` subscription test, the `package.xml` declared packages). Expect conflicts in `coverage_assessment_node.hpp` (the listener construction and includes near the area the gate edits), `test_coverage_assessment_node.cpp` (Harness construction, includes), `CMakeLists.txt` and `package.xml` (the `find_package` and test depends). The part 5 assessor files have no Rolling-side changes and merge clean. The 8 field commits of parts 1 to 5 arrive on `rolling` with the merge; no Rolling patching in this issue.

## Files to Change

| File | Change |
|------|--------|
| `coverage_assessment/package.xml` | merge conflict: keep `rosgraph_msgs` test_depend, drop the duplicate `lifecycle_msgs` |
| `coverage_assessment/CMakeLists.txt`, `src/coverage_assessment_node.hpp`, `test/test_coverage_assessment_node.cpp`, `README.md`, `AGENTS.md`, `coverage_assessment/README.md` | from `31aea50`, `f874ba2` (part 4) |
| `coverage_assessment/include/coverage_assessment/coverage_assessor.h`, `src/coverage_assessor.cpp`, node log text, `test/test_coverage_assessor.cpp`, READMEs, `AGENTS.md` | from `fef36ef`, `ff47b98` (part 5) |
| follow-up commits | the tests listed under part 4 item 8; a README line for item 1 if the owner wants it |

## Prior Art

The field commits themselves, and `resetSession` as #167 left it (no gate). Nothing new is built; the older rule is in `marine_interfaces` message comments and in the README the field commits rewrite. IHO S-44 6.1.0 3.2.2 is the field's cited basis for depth 0; the plan did not check that standard text (the field's citation is taken as stated and flagged for the reviewer).

## Serves

The project's goal of a trustworthy coverage figure for an operator; no design document named for this package beyond the README (`coverage_assessment/README.md`, *Starting a fresh assessment between runs* and *Rasterising and judging*).

## Design Picture

Part 5 changes what a published field means (the contract in `marine_interfaces`); the owning design text is that message's comments in unh_marine_autonomy (separate repository). Part 4 changes no contract, only the README's reset section.

## Principles Self-Check

| Principle | Consideration |
|---|---|
| A change is reviewed, not just merged | Both parts are unreviewed demo code; the questions above are the review checklist, and CI's Jazzy job is the compile check |
| Fail closed | Part 4 drops a grid when unsure (a loss of coverage reads as less covered); part 5 judges dried cells at the strictest allowance but counts them covered, which can read more covered when the tide data is wrong |
| Decisions are the owner's | The drying rule is laid out as options A to C, recommendation A |

## ADR Compliance

| ADR | Triggered | How addressed |
|---|---|---|
| ADR-0013 (progress records) | Yes | Plan Authored entry; records ride in the pull request |

## Consequences

| If we change... | Also update... | Included in plan? |
|---|---|---|
| the meaning of `area_covered` | `marine_interfaces` message comments and `docs/interfaces.md` (unh_marine_autonomy) | No: a separate issue and pull request in that repository |
| the meaning of `area_covered` | demo 70 % auto reset threshold (unh_marine_simulation) | No: note in the pull request |
| the reset gate | `reset_cube_nodes.sh` order (CUBE first, then the scorer) | Already so in the field docs; verify the script's order |

## Open Questions

- Owner: one pull request or two for parts 4 and 5.
- Owner: drying rule, options A, B or C (recommendation A).
- Owner: item 1 of part 4 (a scorer-only reset ignoring a CUBE that has not pinged since): accept as documented, or add the README sentence and a status figure.
- Whether the last pull request says `Closes #188`.

## Estimated Scope

One or two pull requests (merge by hash, a package.xml conflict, a few follow-up tests and docs).
