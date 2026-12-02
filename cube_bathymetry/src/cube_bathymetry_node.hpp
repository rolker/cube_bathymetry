// Copyright 2025 Center for Coastal and Ocean Mapping & NOAA-UNH Joint
// Hydrographic Center, University of New Hampshire
//
// Permission is hereby granted, free of charge, to any person obtaining a copy
// of this software and associated documentation files (the "Software"), to deal
// in the Software without restriction, including without limitation the rights
// to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
// copies of the Software, and to permit persons to whom the Software is
// furnished to do so, subject to the following conditions:
//
// The above copyright notice and this permission notice shall be included in
// all copies or substantial portions of the Software.
//
// THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
// IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
// FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL
// THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
// LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
// OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN
// THE SOFTWARE.

#ifndef CUBE_BATHYMETRY_NODE_HPP_
#define CUBE_BATHYMETRY_NODE_HPP_

#include <sys/stat.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdint>
#include <ctime>
#include <deque>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "tf2_ros/buffer.hpp"
#include "tf2_ros/transform_listener.h"
#include "rclcpp/rclcpp.hpp"
#include "rclcpp/create_timer.hpp"
#include "rclcpp_lifecycle/lifecycle_node.hpp"
#include "lifecycle_msgs/msg/state.hpp"
#include "rcl_interfaces/msg/parameter_descriptor.hpp"

#include "sensor_msgs/msg/point_cloud2.hpp"
#include "std_srvs/srv/trigger.hpp"
#include "cube_bathymetry/build_fingerprint.h"
#include "cube_bathymetry/coalescing_worker.h"
#include "cube_bathymetry/coverage_refresh.h"
#include "cube_bathymetry/gain_declaration.h"
#include "cube_bathymetry/geo_map_sheet.h"
#include "cube_bathymetry/grid_projection.h"
#include "cube_bathymetry/ingest_stats.h"
#include "geometry_msgs/msg/point_stamped.hpp"
#include "geometry_msgs/msg/transform_stamped.hpp"
#include "sensor_msgs/point_cloud2_iterator.hpp"
#include "tf2_sensor_msgs/tf2_sensor_msgs.hpp"
#include "tf2_eigen/tf2_eigen.hpp"
#include "tf2_geometry_msgs/tf2_geometry_msgs.hpp"
#include "grid_map_ros/grid_map_ros.hpp"
#include "grid_map_msgs/msg/grid_map.hpp"

#include "marine_autonomy/gz4d_geo.h"
#include "cube_bathymetry/angular_response_curve.h"
#include "cube_bathymetry/sonar_info_curve.h"
#include "marine_interfaces/msg/sonar_info.hpp"
#include "cube_bathymetry/store_import.h"
#include "cube_bathymetry/quantize_tile.h"
#include "marine_bathymetry_store/bathymetry_store.hpp"
#include "marine_bathymetry_store/bathymetry_tile.hpp"
#include "marine_bathymetry_store/tile_io.hpp"
#include "marine_tiled_raster_store/tile_catalog.hpp"
#include "marine_interfaces/msg/sonar_visualization_tile.hpp"
#include "marine_interfaces/msg/tile_catalog.hpp"
#include "marine_interfaces/msg/tile_request.hpp"
#include "make_transform_listener.hpp"


/// Test-only access to the node's private session state (defined in
/// test_node_lifecycle.cpp). Lets a test dirty the state a reconfigure must reset
/// and read it back, without widening the node's public interface.
struct CubeBathymetryTestAccess;

class CubeBathymetry : public rclcpp_lifecycle::LifecycleNode
{
public:
  friend struct CubeBathymetryTestAccess;

  // NodeOptions lets a test supply parameter overrides before the first
  // configure (the executable passes the default, so launch behaviour is
  // unchanged).
  explicit CubeBathymetry(const rclcpp::NodeOptions & options = rclcpp::NodeOptions())
  :rclcpp_lifecycle::LifecycleNode("cube_bathymetry", options)
  {
  }

  /// The publish worker runs code of this object (the job runner, the phase
  /// timings): end it before any member it uses is destroyed.
  ~CubeBathymetry() override
  {
    publish_worker_.reset();
  }

  /// The current sheet. For diagnostics and tests; the node owns and replaces it
  /// on every configure.
  std::shared_ptr<cube::GeoMapSheet> sheet() const {return geo_map_sheet_;}

  /// Tiles the catalog currently advertises. For diagnostics and tests.
  std::size_t catalogSize() const {return catalog_builder_.size();}


  rclcpp_lifecycle::node_interfaces::LifecycleNodeInterface::CallbackReturn
  on_configure(const rclcpp_lifecycle::State & state)
  {
    // A configure that fails (or throws) returns to UNCONFIGURED without
    // on_cleanup, so whatever it had already filled in of the backscatter and
    // gain-state members must not be left behind for a reader to mistake for a
    // configured node (cube_bathymetry#176).
    bool configured = false;
    const ScopeExit clear_on_failure([this, &configured] {
        if (!configured) {
          clearBackscatterAndGainState();
        }
      });
    map_frame_ = declareOnce<std::string>("map_frame", "map");

    cell_size_ = declareOnce<double>("cell_size", 1.0);

    // grid_cell_count governed the Cartesian MapSheet's per-grid extent. The
    // node now accumulates into a GeoMapSheet whose GGGS grids are a fixed
    // 960x960 cells, so this parameter is ignored post-migration (#21). Kept
    // declared (with a deprecation WARN) so existing launch files that set it
    // still configure cleanly.
    grid_cell_count_ =
      static_cast<int>(declareOnce<int64_t>("grid_cell_count", 25));
    if (grid_cell_count_ != 25) {
      RCLCPP_WARN(get_logger(),
        "grid_cell_count=%d is ignored: GeoMapSheet GGGS grids are fixed at "
        "960x960 cells (#21). Remove it from the launch config.", grid_cell_count_);
    }

    // Node capture gate (cube_bathymetry#143). Calder's hard-coded 0.5 m floor
    // is gone; the spacing term replaces it, so the live node's gate moved just
    // as the offline tools' did. Both offline tools expose the multiplier as
    // --capture-spacing-scale, so the live node exposes it too rather than
    // inheriting a changed gate with no way to set it back.
    rcl_interfaces::msg::ParameterDescriptor spacing_desc;
    spacing_desc.description =
      "Multiplier on the node spacing in the capture gate: a sounding is "
      "captured within max(capture_distance_scale x |depth|, this x node "
      "spacing) of a node. Calder's manual puts the floor at half the grid "
      "spacing for sub-metre grids; 0.71 is that, widened to the cell "
      "diagonal. Read at configure; read_only, so a runtime set is rejected "
      "rather than silently ignored.";
    // read_only enforces the "read at configure" promise: the value is pushed
    // into the sheet here and nowhere else, so without it a runtime
    // `ros2 param set capture_spacing_scale` SUCCEEDS, reads back the new
    // value and changes no gate at all -- the accepted/reads-back/inert trap
    // this file documents at the Appledore note below and closes for
    // publish_dirty_subwindow. Launch/YAML overrides are unaffected:
    // read_only only rejects a set after declaration.
    spacing_desc.read_only = true;
    capture_spacing_scale_ =
      declareOnce<double>("capture_spacing_scale", 0.71, spacing_desc);

    // Backscatter angular-response correction (cube_bathymetry#81, #102).
    // Default "auto": a curve arriving via SonarInfo (or an explicit file)
    // enables the correction; without one it is the old identity behavior.
    // "none" hard-disables (SonarInfo curves ignored); "empirical" is the
    // explicit request, warning when no curve materializes. An explicit
    // backscatter_curve_file always wins over SonarInfo (the reprocessing
    // override). The setter must run AFTER the sheet is constructed (grids
    // hold a const ref to the sheet's Parameters).
    const std::string bs_correction_str =
      declareOnce<std::string>("backscatter_angle_correction", "auto");
    const std::string bs_curve_file =
      declareOnce<std::string>("backscatter_curve_file", "");
    bs_mode_ = cube::BackscatterAngleCorrection::None;
    if (!cube::parseBackscatterAngleCorrection(bs_correction_str, bs_mode_)) {
      RCLCPP_WARN(get_logger(),
        "backscatter_angle_correction='%s' is not 'none', 'empirical' or "
        "'auto'; defaulting to none (no correction).",
        bs_correction_str.c_str());
      bs_mode_ = cube::BackscatterAngleCorrection::None;
    }
    const auto bs_mode = bs_mode_;
    bs_explicit_file_ = !bs_curve_file.empty();
    bs_curve_applied_ = false;
    cube::AngularResponseCurve bs_curve;

    // Per-pulse-mode table (cube_bathymetry#172): an explicit file that is a
    // table (first line '# format: angular-response-table v1') carries one
    // entry per mode. Each cloud's mode is the latest SonarInfo at or before
    // its stamp plus the cloud's `frequency` field; a ping the table cannot
    // correct gets the fallback. A table that does not load fails the
    // configure: a half-applied table would corrupt every beam it touched.
    bs_table_ = cube::BackscatterTable();
    bs_resolver_.reset();
    bs_unresolved_warned_at_.reset();
    bs_unresolved_warned_reasons_.clear();
    const std::string bs_fallback_str =
      declareOnce<std::string>("backscatter_mode_fallback", "identity");
    if (!cube::parseBackscatterModeFallback(bs_fallback_str, bs_fallback_)) {
      RCLCPP_ERROR(get_logger(),
        "backscatter_mode_fallback='%s' is not 'identity' or 'exclude'.",
        bs_fallback_str.c_str());
      return rclcpp_lifecycle::node_interfaces::LifecycleNodeInterface::CallbackReturn::FAILURE;
    }
    const int64_t bs_min_pings = declareOnce<int64_t>("backscatter_mode_min_pings", 0);
    if (bs_min_pings < 0) {
      RCLCPP_ERROR(get_logger(), "backscatter_mode_min_pings must be >= 0 (0 = keep every mode).");
      return rclcpp_lifecycle::node_interfaces::LifecycleNodeInterface::CallbackReturn::FAILURE;
    }
    bs_min_pings_ = static_cast<uint64_t>(bs_min_pings);
    if (bs_mode != cube::BackscatterAngleCorrection::None && !bs_curve_file.empty()) {
      // Before either loader (cube#172 review round 3): a FIFO would block
      // configure, a device reads without bound, and an unreadable file cannot
      // be probed, so a table there would load as an empty curve.
      const std::string problem = cube::explicitBackscatterFileProblem(bs_curve_file);
      if (!problem.empty()) {
        RCLCPP_ERROR(get_logger(), "backscatter_curve_file='%s' %s.",
          bs_curve_file.c_str(), problem.c_str());
        return rclcpp_lifecycle::node_interfaces::LifecycleNodeInterface::CallbackReturn::FAILURE;
      }
      if (cube::isGainDeclaration(bs_curve_file)) {
        RCLCPP_ERROR(get_logger(),
          "backscatter_curve_file='%s' is a gain-state declaration, not a curve or table "
          "(backscatter_gain_declaration takes the declaration)", bs_curve_file.c_str());
        return rclcpp_lifecycle::node_interfaces::LifecycleNodeInterface::CallbackReturn::FAILURE;
      }
    }
    const bool bs_file_is_table = bs_mode != cube::BackscatterAngleCorrection::None &&
      !bs_curve_file.empty() && cube::isAngularResponseTable(bs_curve_file);
    if (!bs_file_is_table &&
      (bs_fallback_ != cube::BackscatterModeFallback::Identity || bs_min_pings_ != 0))
    {
      // Only a per-mode table has modes to fall back from (cube#172 review).
      RCLCPP_WARN(get_logger(),
        "backscatter_mode_fallback / backscatter_mode_min_pings apply only to a "
        "per-pulse-mode table, and backscatter_curve_file is not one (or the correction "
        "is none): they are ignored.");
    }
    if (bs_file_is_table) {
      std::string error;
      bs_table_ = cube::loadBackscatterTable(bs_curve_file, error);
      if (!error.empty()) {
        RCLCPP_ERROR(get_logger(),
          "backscatter_curve_file names a per-pulse-mode table that could not be "
          "loaded: %s", error.c_str());
        return rclcpp_lifecycle::node_interfaces::LifecycleNodeInterface::CallbackReturn::FAILURE;
      }
      // The live node corrects by the sonar-frame beam angle only (cube#173):
      // an incidence table needs a seabed surface per beam, which the slope run
      // of import_bag has and the node does not. Applying one here would put
      // every beam in the wrong angle bin.
      const std::string basis_problem = cube::angleBasisProblem(
        bs_table_, cube::BackscatterAngleBasis::Beam,
        "backscatter_curve_file='" + bs_curve_file + "'");
      if (!basis_problem.empty()) {
        RCLCPP_ERROR(get_logger(),
          "%s. The live node has no incidence mode; build the incidence-corrected layer "
          "offline with the slope run of import_bag.", basis_problem.c_str());
        return rclcpp_lifecycle::node_interfaces::LifecycleNodeInterface::CallbackReturn::FAILURE;
      }
      bs_resolver_ = std::make_unique<cube::BackscatterModeResolver>(
        &bs_table_, bs_fallback_, bs_min_pings_);
      bs_resolver_->setMismatchWarning(
        [this](const std::string & message) {RCLCPP_WARN(get_logger(), "%s", message.c_str());});
      RCLCPP_INFO(get_logger(),
        "Backscatter per-pulse-mode table from %s: %zu mode(s), reference %s, R0 %.2f m; "
        "an unresolved ping gets %s%s", bs_curve_file.c_str(), bs_table_.entries.size(),
        bs_table_.reference_mode.c_str(), bs_table_.range_ref_m,
        cube::toString(bs_fallback_),
        bs_min_pings_ > 0 ? " (entries under the ping floor count as absent)" : "");
      for (const std::string & warning : bs_table_.warnings) {
        RCLCPP_WARN(get_logger(), "backscatter_curve_file='%s': %s", bs_curve_file.c_str(),
          warning.c_str());
      }
    }
    // Operator-declared receiver gain states (cube_bathymetry#176): read at
    // configure ONLY (no hot reload: a mid-run edit would split one store
    // across two declarations undetected; reconfigure is the explicit act).
    // The node writes no fingerprint, so a node resuming from a store built
    // under a different declaration is not detected.
    gain_declaration_ = cube::GainDeclaration();
    gain_resolver_.reset();
    const std::string gain_file =
      declareOnce<std::string>("backscatter_gain_declaration", "");
    if (!gain_file.empty()) {
      std::string error;
      if (!cube::isGainDeclaration(gain_file) && cube::isAngularResponseTable(gain_file)) {
        RCLCPP_ERROR(get_logger(),
          "backscatter_gain_declaration='%s' is a per-pulse-mode table, not a gain-state "
          "declaration (backscatter_curve_file takes the table)", gain_file.c_str());
        return rclcpp_lifecycle::node_interfaces::LifecycleNodeInterface::CallbackReturn::FAILURE;
      }
      gain_declaration_ = cube::loadGainDeclaration(gain_file, error);
      if (!error.empty()) {
        RCLCPP_ERROR(get_logger(),
          "backscatter_gain_declaration could not be loaded: %s", error.c_str());
        return rclcpp_lifecycle::node_interfaces::LifecycleNodeInterface::CallbackReturn::FAILURE;
      }
      gain_resolver_ = std::make_unique<cube::GainStateResolver>(&gain_declaration_);
      RCLCPP_INFO(get_logger(),
        "Gain-state declaration %s: reference state '%s', %zu segment(s); each ping in a "
        "segment has its offset added to the raw intensity before any correction",
        gain_file.c_str(), gain_declaration_.reference_state.c_str(),
        gain_declaration_.segments.size());
      for (const std::string & warning : gain_declaration_.warnings) {
        RCLCPP_WARN(get_logger(), "backscatter_gain_declaration='%s': %s", gain_file.c_str(),
          warning.c_str());
      }
    }
    if (bs_mode != cube::BackscatterAngleCorrection::None &&
      !bs_curve_file.empty() && !bs_file_is_table)
    {
      bs_curve = cube::loadAngularResponseCurveWithHeader(bs_curve_file);
      if (!bs_curve.header_error.empty()) {
        // Not the warn-and-run-uncorrected path: see cube_bathymetry#176.
        RCLCPP_ERROR(get_logger(), "backscatter_curve_file: '%s': %s", bs_curve_file.c_str(),
          bs_curve.header_error.c_str());
        return rclcpp_lifecycle::node_interfaces::LifecycleNodeInterface::CallbackReturn::FAILURE;
      }
      bs_curve_applied_ = !bs_curve.points.empty();
      if (!bs_curve_applied_) {
        // Loud in EVERY mode (not just empirical): an explicit file also
        // suppresses the SonarInfo fallback (it stays the operator's chosen
        // source), so a failed load must never vanish silently (#102 r1).
        RCLCPP_WARN(get_logger(),
          "backscatter_curve_file='%s' yielded an EMPTY curve (missing/"
          "unparseable) -- no correction from it, and published SonarInfo "
          "curves stay IGNORED because an explicit file was configured. "
          "Fix or clear the parameter.", bs_curve_file.c_str());
      }
    }
    if (bs_mode == cube::BackscatterAngleCorrection::Empirical && bs_curve.points.empty() &&
      !bs_file_is_table)
    {
      // Loud, not silent: the operator asked for the correction but no curve was
      // loaded (empty/missing/unparseable file), so it degrades to a no-op. A
      // loaded per-mode table (cube#172) IS the correction, so it is not this
      // case even though no single curve was read.
      RCLCPP_WARN(get_logger(),
        "backscatter_angle_correction=empirical but no curve was loaded from "
        "backscatter_curve_file='%s' -- the correction is ENABLED but a NO-OP "
        "(intensity emitted uncorrected). Provide a valid curve CSV.",
        bs_curve_file.c_str());
    } else if (!bs_curve.points.empty()) {
      if (bs_curve.tl_removed) {
        // tier-2 (cube#87): TL-removed residual; estimator also removes
        // 40*log10(R) + 2*alpha*R per beam (R from the sensor-frame point norm).
        RCLCPP_INFO(get_logger(),
          "Backscatter angular-response correction: empirical, %zu-point curve "
          "from %s [tier-2: TL-removed, alpha=%g dB/m]", bs_curve.points.size(),
          bs_curve_file.c_str(),
          static_cast<double>(bs_curve.absorption_db_per_m));
      } else {
        RCLCPP_INFO(get_logger(),
          "Backscatter angular-response correction: empirical, %zu-point curve "
          "from %s", bs_curve.points.size(), bs_curve_file.c_str());
      }
    }
    bs_applied_curve_ = bs_curve;  // kept for mid-run change comparison (#102)

    // The curve or table the node applies must have been fitted under the
    // declaration it is run with, or neither (cube_bathymetry#176, decision 8:
    // the live node is the path that runs on the boat). A curve fitted in the
    // reference state and applied to un-shifted post-step clouds is wrong by
    // the step, and one fitted across the step is invalid.
    {
      const cube::GainDeclaration * declared = gain_resolver_ ? &gain_declaration_ : nullptr;
      const std::string declared_sha =
        declared ? cube::gainDeclarationSha256(gain_declaration_) : std::string();
      const bool curve_from_sonar_info =
        declared && bs_mode != cube::BackscatterAngleCorrection::None && !bs_explicit_file_;
      std::string problem;
      if (bs_file_is_table) {
        problem = cube::gainRecordProblem(
          "backscatter_curve_file table " + bs_curve_file,
          bs_table_.gain_declaration_sha256, bs_table_.gain_reference_state, declared,
          declared_sha);
      } else if (bs_curve_applied_ && bs_explicit_file_) {
        problem = cube::gainRecordProblem(
          "backscatter_curve_file " + bs_curve_file, bs_curve.gain_declaration_sha256,
          bs_curve.gain_reference_state, declared, declared_sha);
      } else if (curve_from_sonar_info) {
        // No explicit file: any curve this mode adopts arrives with SonarInfo.
        // (An explicit file that failed to load already warned above, and
        // SonarInfo is ignored then.)
        RCLCPP_WARN(get_logger(),
          "backscatter_gain_declaration is set but any angular-response curve will come from "
          "SonarInfo, which records no gain state: its gain state is UNKNOWN. Set "
          "backscatter_curve_file to a curve derived with this declaration.");
      }
      if (!problem.empty()) {
        RCLCPP_ERROR(get_logger(), "backscatter_gain_declaration: %s", problem.c_str());
        return rclcpp_lifecycle::node_interfaces::LifecycleNodeInterface::CallbackReturn::FAILURE;
      }
    }

    // Long-duration bounding (#70, ADR-0001). Declared BEFORE the draft prime so
    // the prime can be trimmed to the same budget -- otherwise loadIntoSheet
    // (whole store) re-creates the unbounded-RAM condition #70 exists to prevent.
    //  - max_resident_tiles: RAM budget; cold tiles beyond it are persisted then
    //    evicted (lossless). Eviction requires draft persistence -- without a
    //    draft_dir the node leaves data resident and warns (it never drops data).
    //  - ca_window_radius_m: half-extent of the vessel-centered window published
    //    on `grid` (the bounded collision-avoidance view that replaces the old
    //    whole-survey publish).
    //  - base_link_frame: vessel frame used to center the CA window.
    //  - window_frame: when set, the window is centred on THIS frame instead of
    //    base_link_frame (same lookup earth <- frame, same fallbacks). A static
    //    frame gives a fixed window: one node fusing several vessels' soundings
    //    (the four-boat demo) publishes the whole area from a frame at its
    //    centre with the radius covering it, instead of following one hull.
    //    Empty (default) keeps the vessel-centred behaviour.
    //  - grid_publish_interval: least time between two `grid` publishes, in
    //    seconds of message stamp. The publish is driven by the soundings
    //    stream: the first cloud folded in once the interval has elapsed is
    //    the one that publishes, so a cloud is visible on `grid` at most one
    //    interval plus one ping period after it arrives. Was a 5.0 s constant.
    max_resident_tiles_ =
      static_cast<std::size_t>(declareOnce<int64_t>("max_resident_tiles", 64));
    ca_window_radius_m_ = declareOnce<double>("ca_window_radius_m", 200.0);
    base_link_frame_ = declareOnce<std::string>("base_link_frame", "base_link");
    window_frame_ = declareOnce<std::string>("window_frame", "");
    grid_publish_interval_s_ = declareOnce<double>("grid_publish_interval", 5.0);
    grid_publish_interval_s_ = usableIntervalOrDefault(
      "grid_publish_interval", grid_publish_interval_s_, 5.0);
    // Say where the window is centred: a window_frame set by mistake in a vessel
    // launch would otherwise hold the collision-avoidance window still while the
    // hull leaves it, without a word.
    RCLCPP_INFO(get_logger(),
      "grid window: %.0f m around %s (%s), published at most every %g s",
      ca_window_radius_m_, windowCentreFrame().c_str(),
      window_frame_.empty() ?
      "base_link_frame: follows the vessel" :
      "window_frame: does NOT follow the vessel; a static frame holds it fixed",
      grid_publish_interval_s_);

    // (The coherence WARN against the CA window runs once the sheet is built.)

    // Prior-store predicted-surface prime (#91): read by buildSession().
    prior_store_dir_ = declareOnce<std::string>("prior_store_dir", "");

    // Draft-tile persistence (#21). draft_dir empty (default) disables it; set
    // it per deployment to opt in. The warm-start prime from it is
    // buildSession()'s. Tiles are written as marine_bathymetry_store
    // `draft/` GeoTIFFs (single fused grid, no per-day epochs,
    // unh_marine_autonomy#221) so the costmap layer (#164) and sim live loop
    // (#77) read exactly what CUBE writes.
    draft_dir_ = declareOnce<std::string>("draft_dir", "");

    // save_interval is a disk-I/O-frequency / crash-durability knob -- it does
    // NOT affect the depth estimate. saveDirtyTiles() flushes the CUBE median
    // pre-filter via GeoGrid::values() (queueFlush per node), but publishGrid()
    // calls the same values() flush and is throttled to ~5s (see pingCallback),
    // so for any save_interval >= the 5s publish cadence the estimate is already
    // governed by publish, not by saving. 30s = ~6x the publish cadence, so each
    // save coalesces several publish cycles. The tradeoff is purely: a crash
    // loses <= one interval of un-persisted draft tiles (recoverable offline
    // from the raw bag -- the draft store is a live convenience, the
    // authoritative path is offline processing), against per-save disk I/O
    // (~775KB x dirty-tile count) competing with continuous bag recording.
    // See #74 for the full rationale.
    rcl_interfaces::msg::ParameterDescriptor save_interval_desc;
    save_interval_desc.description =
      "Draft-tile persistence cadence in seconds (only while ACTIVE and "
      "draft_dir is set). Disk-I/O-frequency / crash-durability knob; does NOT "
      "affect the depth estimate (the ~5s publish path already flushes the CUBE "
      "median pre-filter). A crash loses <= one interval of un-persisted draft "
      "tiles, which are reconstructable offline from the raw bag. Default 30s "
      "(~6x the publish cadence) balances restart-loss against disk contention "
      "with bag recording. See #74.";
    save_interval_s_ =
      declareOnce<double>("save_interval", 30.0, save_interval_desc);
    save_interval_s_ = usableIntervalOrDefault("save_interval", save_interval_s_, 30.0);

    // Build the new session aside, then swap it in: buildSession() constructs the
    // sheet with every sheet-level setting, primes it and trims it, and
    // adoptSession() installs it and clears the session state of the previous
    // sheet. The `~/reset` service runs the same two functions, so the two paths
    // cannot drift (cube_bathymetry#167). Every parameter the builder reads has
    // been declared and stored in its member above.
    FreshSession fresh;
    try {
      fresh = buildSession();
    } catch (const InvalidCaptureSpacingScale & e) {
      RCLCPP_ERROR(get_logger(), "capture_spacing_scale: %s", e.what());
      return rclcpp_lifecycle::node_interfaces::LifecycleNodeInterface::CallbackReturn::FAILURE;
    } catch (const LegacyStoreRefused &) {
      // buildSession() has logged the reason.
      return rclcpp_lifecycle::node_interfaces::LifecycleNodeInterface::CallbackReturn::FAILURE;
    }
    RCLCPP_INFO(
      get_logger(), "Capture distance: max(%.3f x |depth|, %.3f x %.3f m node spacing)",
      fresh.sheet->parameters().capture_distance_scale,
      fresh.sheet->parameters().capture_spacing_scale,
      fresh.sheet->distanceScale());

    // Coherence WARN (ADR-0001): the resident budget must cover the CA window's
    // tile span, else a window tile could be evicted and render as a NaN/lethal
    // hole inside the avoidance window. gridsInCaWindow() selects tiles within
    // R + one tile span (the boundary-straddle margin), so the budget must cover
    // that same R + span extent -- not just R.
    const double tile_span_m =
      fresh.sheet->nominalCellSizeMeters() * gggs::GridIndex::cellRowCount();
    if (tile_span_m > 0.0) {
      const double per_axis = std::ceil(
        (2.0 * (ca_window_radius_m_ + tile_span_m)) / tile_span_m) + 1.0;
      const std::size_t window_tiles =
        static_cast<std::size_t>(per_axis * per_axis);
      if (max_resident_tiles_ < window_tiles) {
        RCLCPP_WARN(get_logger(),
          "max_resident_tiles=%zu is smaller than the ~%zu tiles spanning the "
          "%.0fm CA window (tile span ~%.0fm); window tiles may be evicted and "
          "show as lethal holes. Raise max_resident_tiles or shrink "
          "ca_window_radius_m.", max_resident_tiles_, window_tiles,
          ca_window_radius_m_, tile_span_m);
      }
    }

    // The refresh-parameter callback must be unregistered before the tracker it
    // reconfigures is cleared by adoptSession(), so a set arriving mid-teardown
    // cannot reconfigure a tracker that is about to be reset. It is registered
    // again at the end of this function.
    refresh_parameters_handle_.reset();
    adoptSession(std::move(fresh));

    if (!draft_dir_.empty()) {
      // The periodic save timer is created on_activate and cancelled
      // on_deactivate (below) so draft tiles are written only while the node is
      // ACTIVE (surveying) -- a deactivated node must not keep touching disk.
      // The on-load prime stays in buildSession().
      RCLCPP_INFO(get_logger(),
        "Draft-tile persistence enabled: dir=%s interval=%.1fs "
        "(saves run while ACTIVE; single fused draft grid)",
        draft_dir_.c_str(), save_interval_s_);
    }

    // A configure that threw after this point (an invalid sonar_info_topic, say)
    // returns the node to UNCONFIGURED WITHOUT on_cleanup, so the listener of
    // that attempt is still alive here. It owns a thread and a /tf subscription
    // that feed the buffer: destroy it BEFORE the buffer it references is
    // replaced, or its callback runs against a destroyed buffer (#164).
    tf_listener_.reset();
    tf_buffer_ = std::make_unique<tf2_ros::Buffer>(get_clock());
    // The listener's /tf and /tf_static subscriptions belong to this node and run on
    // a thread of their own, outside the executor; a raw `this` would make Rolling
    // build a hidden node instead (#415 cause 14; see make_transform_listener.hpp).
    tf_listener_ = cube_bathymetry::makeTransformListener(*tf_buffer_, *this);

    grid_publisher_ = create_publisher<grid_map_msgs::msg::GridMap>("grid", 10);

    // Incremental per-tile coverage stream (#70): one GridMap per changed tile
    // per publish cycle, BEST_EFFORT (high-rate, loss-tolerant -- the durable
    // record is the draft store). Interface contract for the boat->CAMP live
    // coverage view (unh_marine_autonomy#86/#250); no in-tree consumer yet.
    tiles_publisher_ = create_publisher<grid_map_msgs::msg::GridMap>(
      "~/tiles", rclcpp::QoS(10).best_effort());

    // Grid publish worker. A publish cycle snapshots the window's tiles (CUBE's
    // extraction, which flushes the median queues and so must stay on the thread
    // that owns the sheet), then projects every finite cell into the map frame,
    // fills the GridMap, converts, serialises and sends it (5.4 MB for the
    // four-boat demo's fused window). With publish_thread everything after the
    // snapshot runs on a thread of its own, so the soundings thread is held for
    // the snapshot and the quantized coverage push only. Every ROS callback stays in
    // the one default group on the SingleThreadedExecutor: the worker is not a
    // callback group, touches no sheet, tracker or catalog state, and owns
    // everything it reads. false runs the same job inline, on the executor, as
    // before. Read at configure; read_only.
    rcl_interfaces::msg::ParameterDescriptor thread_desc;
    thread_desc.description =
      "Build and send the grid and ~/tiles GridMaps on a worker thread, from "
      "snapshots taken on the soundings thread, instead of inline. Default true. "
      "false is the single-threaded behaviour (same messages). Read at "
      "configure; read_only.";
    thread_desc.read_only = true;
    publish_thread_ = declareOnce<bool>("publish_thread", true, thread_desc);
    // A configure retried after a failure arrives here with the old worker.
    publish_worker_.reset();
    if (publish_thread_) {
      publish_worker_ = std::make_unique<cube::CoalescingWorker<GridPublishJob>>(
        [this](GridPublishJob & job) {runGridPublishJob(job);},
        &CubeBathymetry::mergeGridPublishJobs);
    }

    // Quantized display-tile transport (#78, ADR-0008): the boat->operator/CAMP
    // live coverage view. `~/coverage_tiles` is the live PUSH of changed tiles
    // (best-effort, loss-tolerant -- durable record is the draft store). The
    // periodic `~/coverage_catalog` (transient_local for late joiners) is the
    // COMPLETE snapshot that drives anti-entropy reconciliation, and
    // `~/coverage_requests` lets a consumer ask for tiles it is missing/stale on.
    catalog_interval_s_ = declareOnce<double>("catalog_interval", 5.0);
    catalog_interval_s_ = usableIntervalOrDefault("catalog_interval", catalog_interval_s_, 5.0);
    // Disk-serve drain queue (#106): rate-limited from-disk catch-up of
    // evicted tiles requested by a consumer. interval x tiles_per_tick is the
    // catch-up throughput knob an operator tunes against the link budget
    // (the operator bridge rate-limits coverage_tiles to ~2/s); deliberately
    // a separate timer from catalog_interval so a catalog retune cannot
    // silently change catch-up rate.
    rcl_interfaces::msg::ParameterDescriptor per_tick_desc;
    per_tick_desc.description =
      "Evicted tiles served from the draft store per drain tick "
      "(disk_serve_interval). tiles_per_tick / interval = catch-up rate; "
      "default 4 per 0.5s. Tune against the link budget.";
    // Validate before the int -> size_t casts and the timer creation (PR
    // review): a negative count would underflow to a huge size_t (defeating
    // the pacing / unbounding the queue), and a <= 0 interval would make the
    // wall timer fire continuously and starve the executor. A bad value falls
    // back to the default with a WARN -- field configs change under pressure.
    const std::int64_t per_tick_raw =
      declareOnce<int64_t>("disk_serve_tiles_per_tick", 4, per_tick_desc);
    if (per_tick_raw < 1) {
      RCLCPP_WARN_STREAM(get_logger(),
        "disk_serve_tiles_per_tick=" << per_tick_raw <<
          " is not positive; using default 4");
    }
    disk_serve_tiles_per_tick_ =
      per_tick_raw < 1 ? 4u : static_cast<std::size_t>(per_tick_raw);
    rcl_interfaces::msg::ParameterDescriptor depth_desc;
    depth_desc.description =
      "Max queued disk-serve entries; excess requests are dropped (the "
      "consumer re-requests via the next catalog). Bounds boat-side memory "
      "against a buggy or hostile consumer.";
    const std::int64_t depth_raw =
      declareOnce<int64_t>("disk_serve_queue_max_depth", 64, depth_desc);
    if (depth_raw < 1) {
      RCLCPP_WARN_STREAM(get_logger(),
        "disk_serve_queue_max_depth=" << depth_raw <<
          " is not positive; using default 64");
    }
    disk_serve_queue_max_depth_ =
      depth_raw < 1 ? 64u : static_cast<std::size_t>(depth_raw);
    disk_serve_interval_s_ = usableIntervalOrDefault(
      "disk_serve_interval", declareOnce<double>("disk_serve_interval", 0.5), 0.5);
    // Dirty sub-window push (ADR-0001 section 4 sub-window addendum). ON by
    // default: the whole-tile refresh queue below removed the silent failure
    // mode that kept it opt-in, and the cost of leaving it off is measured, not
    // theoretical. Both 2026-08-25 Appledore bags -- the deployment where these
    // tiles collapsed the operator link -- replayed through this chain: the
    // whole-tile stream costs 56.0 kB/s on transit and 85.7 kB/s on station
    // against a 1.5 MB/s connection shared with every other topic, and patches
    // with a 60 s refresh cost 11.2 and 9.1 kB/s. The largest single message
    // falls from 1,120,845 B to 172,040 B, which matters twice over:
    // udp_bridge's can_send() admits a message only if the WHOLE thing fits the
    // instantaneous budget, so the biggest messages are precisely the ones a
    // congested link stops carrying at all -- measured at 100% dropped for
    // coverage_tiles on 2026-08-05 while smaller topics recovered.
    rcl_interfaces::msg::ParameterDescriptor subwindow_desc;
    subwindow_desc.description =
      "Publish only each tile's dirty sub-window on ~/coverage_tiles instead of "
      "the whole tile (SonarVisualizationTile window_col/row/width/height). "
      "REQUIRES a consumer that (a) patches bands in at the window offset and "
      "(b) dequantizes per message -- the backscatter band's scale/offset is "
      "auto-ranged over the window, so it varies between patches. A consumer "
      "that ignores the window fields would paint a patch over the whole tile "
      "and corrupt the operator's coverage view, so verify (a) before enabling "
      "against a new consumer. The live push is best-effort and a lost patch is "
      "NOT discoverable by the consumer -- the catalog version is bumped on a "
      "patch exactly as on a whole tile, so a consumer that records "
      "header.stamp as its held version matches the catalog and never "
      "re-requests. subwindow_refresh_interval is what makes that survivable: "
      "every patched tile is re-sent WHOLE within that interval, so a dropped "
      "patch is a gap of bounded duration rather than a permanent one. Set "
      "false reproduces the whole-tile stream byte for byte. Read at "
      "configure; read_only, so a runtime set is rejected rather than silently "
      "ignored.";
    // read_only enforces the "Read at configure" promise above. Without it a
    // runtime `ros2 param set publish_dirty_subwindow false` SUCCEEDS, reads
    // back false via `ros2 param get`, and changes nothing on the wire --
    // accepted, reads back, inert. Under rmw_zenoh a `param set` can also drop
    // silently, so the operator's set -> get habit cannot catch that here.
    // Launch/YAML overrides are unaffected: read_only only rejects a set after
    // declaration.
    subwindow_desc.read_only = true;
    publish_dirty_subwindow_ =
      declareOnce<bool>("publish_dirty_subwindow", true, subwindow_desc);

    rcl_interfaces::msg::ParameterDescriptor refresh_desc;
    refresh_desc.description =
      "Seconds a patched coverage tile may go without being re-sent WHOLE. "
      "SETTABLE AT RUNTIME -- a set is validated and applied to the live "
      "tracker, not stored and ignored. The latency is a TARGET UNDER LOAD, "
      "not a bound: the drain clears at most "
      "subwindow_refresh_tiles_per_cycle tiles per 5 s tick, so a turn that "
      "quiets more tiles than that at once heals them oldest-first over "
      "longer than this interval. A throttled WARN says so when it happens, "
      "rather than leaving a guarantee to be inferred. "
      "This is the heal for a lost sub-window patch, and it does not depend on "
      "the consumer noticing anything. Lower heals faster and costs more: "
      "measured on the 2026-08-25 Appledore bags, 300s/60s/30s cost 7.9/11.2/"
      "15.2 kB/s on transit and 3.5/9.1/16.1 kB/s on station, against 56.0 and "
      "85.7 kB/s for the whole-tile stream this replaces. 0 disables the "
      "refresh entirely, which makes a lost patch permanent -- only safe "
      "against a consumer that tracks patch possession and re-requests.";
    const double refresh_raw = declareOnce<double>("subwindow_refresh_interval", 60.0,
      refresh_desc);
    if (!std::isfinite(refresh_raw) || refresh_raw < 0.0) {
      RCLCPP_WARN(get_logger(),
        "subwindow_refresh_interval=%g is not a non-negative finite duration; "
        "using default 60s", refresh_raw);
      subwindow_refresh_interval_s_ = 60.0;
    } else {
      subwindow_refresh_interval_s_ = refresh_raw;
    }

    rcl_interfaces::msg::ParameterDescriptor refresh_budget_desc;
    refresh_budget_desc.description =
      "Maximum whole tiles re-sent per publish cycle to heal outstanding "
      "patches, over and above the tiles that changed this cycle. Bounds the "
      "heal so it can never become the burst it exists to prevent. 0 disables "
      "the drain, which leaves a tile the vessel has moved off unhealed -- "
      "publishDirtyTiles only ever visits tiles that are still changing. "
      "SETTABLE AT RUNTIME, and refused above 8: at ~183 kB compressed per "
      "whole tile and a 5 s tick, 8 is already ~293 kB/s of a 1.5 MB/s "
      "operator link, and more would make this heal the burst it exists to "
      "prevent.";
    const int64_t refresh_budget = declareOnce<int64_t>(
      "subwindow_refresh_tiles_per_cycle", 2, refresh_budget_desc);
    if (refresh_budget < 0) {
      RCLCPP_WARN(get_logger(),
        "subwindow_refresh_tiles_per_cycle=%" PRId64 " is negative; using "
        "default 2", refresh_budget);
      subwindow_refresh_tiles_per_cycle_ = 2;
    } else {
      subwindow_refresh_tiles_per_cycle_ = static_cast<std::size_t>(refresh_budget);
    }

    refresh_tracker_.configure(
      subwindow_refresh_interval_s_, subwindow_refresh_tiles_per_cycle_);

    if (publish_dirty_subwindow_ && subwindow_refresh_interval_s_ == 0.0) {
      RCLCPP_WARN(get_logger(),
        "publish_dirty_subwindow is ENABLED with subwindow_refresh_interval 0: "
        "patched tiles are NEVER re-sent whole. A dropped best-effort patch "
        "then leaves a PERMANENT gap in the operator's coverage display, and "
        "the consumer cannot discover it -- the catalog version is bumped on a "
        "patch, so a consumer keying possession on header.stamp matches the "
        "catalog and never re-requests. Only safe against a consumer that "
        "tracks patch possession itself.");
    }
    sonar_tile_publisher_ =
      create_publisher<marine_interfaces::msg::SonarVisualizationTile>(
      "~/coverage_tiles", rclcpp::QoS(10).best_effort());
    tile_catalog_publisher_ = create_publisher<marine_interfaces::msg::TileCatalog>(
      "~/coverage_catalog", rclcpp::QoS(1).transient_local().reliable());
    tile_request_subscription_ =
      create_subscription<marine_interfaces::msg::TileRequest>(
      "~/coverage_requests", rclcpp::QoS(10).reliable(),
      std::bind(&CubeBathymetry::tileRequestCallback, this, std::placeholders::_1));

    // Soundings queue depth. The subscription stays BEST_EFFORT (SensorDataQoS):
    // detections_to_pointcloud publishes best effort, and a RELIABLE reader
    // does not match a best-effort writer at all, so "reliable" would mean no
    // soundings rather than no drops. Best effort also never makes a sonar
    // driver block or retransmit over a radio link. What a deeper queue buys is
    // room for the clouds that arrive while this node's single executor thread
    // is busy (a grid publish, an eviction save, a reset): SensorDataQoS keeps
    // 5, which is 0.1-0.25 s of a 20-50 Hz sonar and 0.14 s of the four-boat
    // demo's ~35 clouds/s, so any longer stall overwrote clouds silently. The
    // default of 100 is 2-5 s of one 20-50 Hz sonar: it covers a multi-second
    // stall for a few MB of RAM even at 1024 beams per cloud. A deeper queue does
    // not add latency while the node keeps up; under a sustained overload it
    // bounds how stale the cloud being folded in can be (depth / rate).
    rcl_interfaces::msg::ParameterDescriptor queue_desc;
    queue_desc.description =
      "Depth of the best-effort soundings subscription queue (KEEP_LAST). "
      "Clouds arriving while the executor is busy wait here; beyond the depth "
      "the oldest is overwritten silently. Default 100 (2-5 s of a 20-50 Hz "
      "sonar). Read at configure; read_only.";
    queue_desc.read_only = true;
    const std::int64_t queue_raw =
      declareOnce<int64_t>("soundings_queue_depth", kDefaultSoundingsQueueDepth, queue_desc);
    soundings_queue_depth_ = usableQueueDepthOrDefault(queue_raw);
    // The callback takes the rmw message info too: the receipt time and the
    // publisher's sequence number are what the drop/lag report is built from.
    ping_subscription_ = create_subscription<sensor_msgs::msg::PointCloud2>("soundings",
      rclcpp::SensorDataQoS().keep_last(soundings_queue_depth_),
        [this](sensor_msgs::msg::PointCloud2::UniquePtr msg, const rclcpp::MessageInfo & info) {
          soundingsCallback(msg, info);
      });

    // Drop/lag report cadence (wall seconds). Validated like the other timer
    // intervals; the report itself is described at logIngestReport.
    ingest_report_interval_s_ = usableIntervalOrDefault(
      "ingest_report_interval", declareOnce<double>("ingest_report_interval", 30.0), 30.0);

    // SonarInfo curve delivery (#102): the driver declares the sensor's
    // angular-response calibration on a latched sibling topic (relative --
    // resolves beside the sonar chain in a shared namespace; on platforms
    // with no SonarInfo producer the subscription simply never fires).
    // Matched transient_local so the latched message arrives on configure.
    // Skipped entirely when the mode is none (hard off).
    // Reset unconditionally so a reconfigure to mode 'none' cannot leave a
    // prior cycle's live subscription attached (#102 r1). NOTE: rosbag2
    // replays topics as VOLATILE by default, which is durability-incompatible
    // with this transient_local request -- a bag played into the live node
    // delivers no sonar_info; reprocess bags with import_bag (whose pre-pass
    // reads the topic directly) or use a playback QoS override.
    const std::string sonar_info_topic =
      declareOnce<std::string>("sonar_info_topic", "sonar_info");
    sonar_info_subscription_.reset();
    if (bs_mode != cube::BackscatterAngleCorrection::None) {
      sonar_info_subscription_ =
        create_subscription<marine_interfaces::msg::SonarInfo>(
        // Depth 10 (cube#172): a mode-switching sonar republishes on every
        // change, and the per-ping resolver must see each one; the writer
        // stays transient_local depth 1, which still latches the newest.
        sonar_info_topic, rclcpp::QoS(10).reliable().transient_local(),
        std::bind(&CubeBathymetry::sonarInfoCallback, this,
        std::placeholders::_1));
    } else {
      RCLCPP_INFO(get_logger(),
        "backscatter_angle_correction=none: any published SonarInfo "
        "angular-response curve will be ignored.");
    }

    // REGISTERED LAST, after every declareOnce above. rclcpp invokes an
    // OnSetParameters callback for declare_parameter() as well as
    // set_parameter(), so a callback registered earlier would also see every
    // YAML override on its way in -- and a rejection there throws
    // InvalidParameterValueException out of on_configure, which
    // rclcpp_lifecycle SWALLOWS, leaving a half-configured node that looks to
    // the operator like it transitioned. Registering last means the callback
    // only ever sees a genuine runtime set. (Same trap, same reasoning as
    // udp_bridge#75.)
    refresh_parameters_handle_ = add_on_set_parameters_callback(
      std::bind(&CubeBathymetry::applyRefreshParameters, this,
      std::placeholders::_1));

    // `~/reset` (cube_bathymetry#167): created as the VERY LAST entity. A
    // configure that throws returns the node to UNCONFIGURED without on_cleanup,
    // so a service created earlier would outlive the failed configure and "no
    // service" would no longer mean "not configured" to a caller reading the
    // graph. Reset first for the same reason a retry replaces the other handles.
    reset_service_.reset();
    reset_service_ = create_service<std_srvs::srv::Trigger>(
      "~/reset",
      std::bind(&CubeBathymetry::resetService, this, std::placeholders::_1,
      std::placeholders::_2));

    configured = true;
    return rclcpp_lifecycle::LifecycleNode::on_configure(state);
  }

  rclcpp_lifecycle::node_interfaces::LifecycleNodeInterface::CallbackReturn
  on_activate(const rclcpp_lifecycle::State & state)
  {
    // Start periodic draft-tile saves only while ACTIVE (surveying). A
    // deactivated node accumulates no new soundings (pingCallback gates on the
    // ACTIVE state) and must not keep writing to disk. The on-load prime stays
    // in on_configure; the on_cleanup final flush stays a final flush.
    if (!draft_dir_.empty() && !save_timer_) {
      save_timer_ = create_wall_timer(
        std::chrono::duration<double>(save_interval_s_),
        timedCallback("save", &CubeBathymetry::saveDirtyTiles));
      RCLCPP_INFO(get_logger(),
        "Draft-tile save timer started (interval=%.1fs)", save_interval_s_);
    }
    // Periodic complete catalog for anti-entropy reconciliation (#78/#230).
    if (!catalog_timer_) {
      catalog_timer_ = create_wall_timer(
        std::chrono::duration<double>(catalog_interval_s_),
        timedCallback("catalog", &CubeBathymetry::publishCatalog));
    }
    // Whole-tile refresh drain (#112). Independent of the ping path on purpose
    // -- see drainRefreshQueue. The tick is the same 5 s as the coverage
    // publish cadence, so subwindow_refresh_tiles_per_cycle keeps meaning "per
    // publish cycle" whichever path drains it.
    //
    // ON THE NODE CLOCK, NOT A WALL TIMER. drainRefreshQueue asks the tracker
    // what is due using now(), which under use_sim_time is the SIM clock, so a
    // wall timer put the drain's cadence and its own due-check on two
    // different clocks. That is incoherent on exactly the route this feature
    // is meant to be validated on before it is trusted in the field: replay a
    // bag. Replayed slower than real time the sim clock lags, no tile ever
    // reaches its interval, and the heal silently never fires; paused, it
    // never fires at all while the timer keeps ticking. On the boat
    // use_sim_time is false and this is the same timer it always was.
    if (publish_dirty_subwindow_ && !refresh_timer_) {
      refresh_timer_ = rclcpp::create_timer(
        this, get_clock(),
        rclcpp::Duration::from_seconds(kRefreshDrainIntervalSeconds),
        timedCallback("refresh_drain", &CubeBathymetry::drainRefreshQueue));
    }
    // Soundings drop/lag report. A new window starts here: the cursors of an
    // earlier activation would count the inactive time as a gap, and messages
    // taken (and discarded) while inactive as missing. The take() after clear()
    // starts the first window now, not at the first cloud (which would make a
    // window of milliseconds when that cloud comes just before the first
    // tick); what it returns is empty after clear() and is discarded.
    ingest_stats_.clear();
    ingest_stats_.take(steadyNowNs());
    phase_timings_.takeDurations();
    phase_timings_.takeCounters();
    if (!ingest_report_timer_) {
      ingest_report_timer_ = create_wall_timer(
        std::chrono::duration<double>(ingest_report_interval_s_),
        std::bind(&CubeBathymetry::logIngestReport, this));
    }
    // Disk-serve drain (#106): trickle from-disk catch-up of requested
    // evicted tiles. Only meaningful with a draft store to serve from.
    if (!draft_dir_.empty() && !disk_serve_timer_) {
      disk_serve_timer_ = create_wall_timer(
        std::chrono::duration<double>(disk_serve_interval_s_),
        timedCallback("disk_serve", &CubeBathymetry::drainDiskServeQueue));
    }
    return LifecycleNode::on_activate(state);
  }

  rclcpp_lifecycle::node_interfaces::LifecycleNodeInterface::CallbackReturn
  on_deactivate(const rclcpp_lifecycle::State & state)
  {
    // No grid may go out once the node is deactivated, and the worker must be
    // idle before the base class deactivates the publishers it uses. Drained,
    // not quiesced: the waiting job carries ~/tiles tiles whose publish-dirty
    // flag publishDirtyTiles has already cleared, so dropping it would lose
    // their latest state until they change again. The publishers are still
    // active here, and this (executor) thread is the only one that submits.
    if (publish_worker_) {
      publish_worker_->drain();
    }
    // Stop disk writes while deactivated. Flush first so accumulation since the
    // last periodic save is not stranded across the deactivate.
    saveDirtyTiles();
    if (save_timer_) {
      save_timer_->cancel();
      save_timer_.reset();
    }
    if (catalog_timer_) {
      catalog_timer_->cancel();
      catalog_timer_.reset();
    }
    if (disk_serve_timer_) {
      disk_serve_timer_->cancel();
      disk_serve_timer_.reset();
    }
    if (refresh_timer_) {
      refresh_timer_->cancel();
      refresh_timer_.reset();
    }
    if (ingest_report_timer_) {
      ingest_report_timer_->cancel();
      ingest_report_timer_.reset();
    }
    // Pending catch-up work is dropped with the timer: requests are only
    // accepted while ACTIVE, and a consumer re-requests via the catalog
    // after the next activate (#106).
    disk_serve_queue_.clear();
    disk_serve_queued_.clear();
    return LifecycleNode::on_deactivate(state);
  }

  rclcpp_lifecycle::node_interfaces::LifecycleNodeInterface::CallbackReturn
  on_cleanup(const rclcpp_lifecycle::State & state)
  {
    // Final flush so the last accumulation since the previous periodic save is
    // not stranded when the sheet is released below. (This is the cleanup path
    // only: a shutdown requested from INACTIVE or ACTIVE goes through on_shutdown,
    // and a process stopped by SIGINT/SIGTERM flushes in spinUntilStopped(). Only
    // a hard stop -- SIGKILL, a crash, power loss -- loses whatever the periodic
    // save has not yet written.)
    saveDirtyTiles();
    // saveDirtyTiles() logs a write failure and KEEPS the dirty set so the next
    // save retries. Cleanup is the last chance: the next configure replaces the
    // sheet, and with it every tile that never reached disk. Refuse the
    // transition (the node stays INACTIVE, sheet intact) rather than discard
    // survey data (ADR-0001). The operator fixes the cause (disk full, permissions)
    // and repeats the cleanup; nothing has been released yet. Reachable by a
    // reset (reset_cube_nodes.sh --allow-persistence) and by a plain
    // `ros2 lifecycle set ... cleanup`.
    if (!draft_dir_.empty() && geo_map_sheet_) {
      const std::size_t unsaved = geo_map_sheet_->dirtyGrids().size();
      if (unsaved > 0) {
        RCLCPP_ERROR(get_logger(),
          "Refusing to clean up: %zu tile(s) could not be written to %s and would "
          "be lost with the sheet. The node stays INACTIVE with its sheet intact; "
          "fix the cause (disk full? permissions?) and request cleanup again.",
          unsaved, draft_dir_.c_str());
        return rclcpp_lifecycle::node_interfaces::LifecycleNodeInterface::
               CallbackReturn::FAILURE;
      }
    }
    releaseConfiguredEntities();
    return LifecycleNode::on_cleanup(state);
  }

  /// Shutdown from UNCONFIGURED, INACTIVE or ACTIVE (`ros2 lifecycle set shutdown`).
  /// Unlike cleanup it cannot be refused, so a failed flush is logged and the
  /// transition still completes; the tiles that could not be written are lost with
  /// the process, and the error says how many. Everything configure/activate
  /// created is then released, as on cleanup: a FINALIZED node must not keep
  /// publishing its catalog or serving tiles from its timers.
  rclcpp_lifecycle::node_interfaces::LifecycleNodeInterface::CallbackReturn
  on_shutdown(const rclcpp_lifecycle::State & state)
  {
    flushForStop();
    releaseConfiguredEntities();
    return LifecycleNode::on_shutdown(state);
  }

  /// End the grid publish worker (publish_thread), for a stop with no lifecycle
  /// transition: spinUntilStopped() after the executor has returned. Drops a
  /// waiting job, waits for a running one and joins the thread, so no job runs
  /// on after the process has begun to stop. A job that was already running
  /// when SIGINT/SIGTERM shut the context down may still send on it; rclcpp
  /// ignores a publish on a shut-down context. Any later cycle (none, once the
  /// executor has stopped) would run inline; the next configure starts a new
  /// worker.
  void stopPublishWorker()
  {
    publish_worker_.reset();
  }

  /// Write every tile accumulated since the last periodic save, for a stop that
  /// cannot be refused: the shutdown transition, and the process stopping on
  /// SIGINT/SIGTERM (spinUntilStopped(), after the executor has stopped). Logs
  /// how many tiles could not be written; they are lost with the process.
  /// Nothing to do when no sheet is configured or draft_dir is empty.
  void flushForStop()
  {
    if (draft_dir_.empty() || !geo_map_sheet_) {
      return;
    }
    const std::size_t pending = geo_map_sheet_->dirtyGrids().size();
    saveDirtyTiles();
    const std::size_t unsaved = geo_map_sheet_->dirtyGrids().size();
    if (unsaved > 0) {
      RCLCPP_ERROR(get_logger(),
        "Stopping with %zu tile(s) that could not be written to %s; they are "
        "lost with the process.", unsaved, draft_dir_.c_str());
    } else if (pending > 0) {
      // saveDirtyTiles' own report is throttled; the last flush must be visible.
      // `pending` counts dirty grids, including any with no finite cell that
      // saveDirtyTiles skips, so it is reported as pending, not as written.
      RCLCPP_INFO(get_logger(),
        "Stopping: saved the changes since the last save (%zu tile(s) pending) to %s.",
        pending, draft_dir_.c_str());
    }
  }

private:
  /// Range of wall-timer intervals accepted from a parameter: 1 ms to one day.
  static constexpr double kMinTimerIntervalSeconds = 0.001;
  static constexpr double kMaxTimerIntervalSeconds = 86400.0;

  /// A timer interval parameter is usable when it is finite and within
  /// [kMinTimerIntervalSeconds, kMaxTimerIntervalSeconds]. Zero, negative, NaN or
  /// sub-nanosecond values give a zero period, so the wall timer fires
  /// continuously and starves the executor; a huge value overflows the nanosecond
  /// period and makes timer creation throw in on_activate.
  static bool isUsableTimerInterval(double seconds)
  {
    return std::isfinite(seconds) && seconds >= kMinTimerIntervalSeconds &&
           seconds <= kMaxTimerIntervalSeconds;
  }

  /// Return @p value when it is a usable timer interval; otherwise warn, write
  /// @p fallback back to the parameter so `ros2 param get` shows the interval
  /// the timer really uses, and return @p fallback.
  double usableIntervalOrDefault(const std::string & name, double value, double fallback)
  {
    if (isUsableTimerInterval(value)) {
      return value;
    }
    RCLCPP_WARN(get_logger(),
      "%s=%g is not a duration from %g s to %g s; using default %g s",
      name.c_str(), value, kMinTimerIntervalSeconds, kMaxTimerIntervalSeconds, fallback);
    set_parameter(rclcpp::Parameter(name, fallback));
    return fallback;
  }

  /// Runs a callable when it goes out of scope (return, throw alike).
  class ScopeExit
  {
public:
    explicit ScopeExit(std::function<void()> f)
    : f_(std::move(f)) {}
    ScopeExit(const ScopeExit &) = delete;
    ScopeExit & operator=(const ScopeExit &) = delete;
    ~ScopeExit() {f_();}

private:
    std::function<void()> f_;
  };

  /// Forget the backscatter table/curve and the gain-state declaration that a
  /// configure had loaded: the failure path of on_configure, and the end of
  /// releaseConfiguredEntities.
  void clearBackscatterAndGainState()
  {
    bs_table_ = cube::BackscatterTable();
    bs_resolver_.reset();
    bs_curve_applied_ = false;
    bs_applied_curve_ = cube::AngularResponseCurve();
    gain_resolver_.reset();
    gain_declaration_ = cube::GainDeclaration();
  }

  /// Soundings queue depth: default and the accepted range. The cap keeps a typo
  /// (an extra zero or two) from reserving an unbounded history in the middleware.
  static constexpr std::int64_t kDefaultSoundingsQueueDepth = 100;
  static constexpr std::int64_t kMaxSoundingsQueueDepth = 10000;

  /// @p value when it is a usable queue depth (1 to kMaxSoundingsQueueDepth);
  /// otherwise warn and return the default. The parameter is read_only, so it
  /// keeps showing the value as given; the WARN names the depth in use.
  std::size_t usableQueueDepthOrDefault(std::int64_t value)
  {
    if (value >= 1 && value <= kMaxSoundingsQueueDepth) {
      return static_cast<std::size_t>(value);
    }
    RCLCPP_WARN(get_logger(),
      "soundings_queue_depth=%" PRId64 " is not in [1, %" PRId64 "]; using default %" PRId64,
      value, kMaxSoundingsQueueDepth, kDefaultSoundingsQueueDepth);
    return static_cast<std::size_t>(kDefaultSoundingsQueueDepth);
  }

  /// Release everything on_configure and on_activate created, so nothing of the
  /// old configuration can run afterwards. Shared by on_cleanup (after its final
  /// flush has succeeded) and on_shutdown (which cannot refuse). Safe to call
  /// with any of them already released.
  void releaseConfiguredEntities()
  {
    // First: the service handler reads the sheet and the members released below.
    reset_service_.reset();
    // The timers are normally cancelled on_deactivate; a shutdown from ACTIVE, or
    // a cleanup reached by another path, arrives with them still running.
    if (save_timer_) {
      save_timer_->cancel();
      save_timer_.reset();
    }
    if (catalog_timer_) {
      catalog_timer_->cancel();
      catalog_timer_.reset();
    }
    if (disk_serve_timer_) {
      disk_serve_timer_->cancel();
      disk_serve_timer_.reset();
    }
    if (refresh_timer_) {
      refresh_timer_->cancel();
      refresh_timer_.reset();
    }
    if (ingest_report_timer_) {
      ingest_report_timer_->cancel();
      ingest_report_timer_.reset();
    }
    disk_serve_queue_.clear();
    disk_serve_queued_.clear();
    // Symmetric teardown for the one conditionally-created subscription
    // (#102): its callback has no lifecycle-state gate, so it must not
    // outlive the configured state and touch the stale sheet.
    sonar_info_subscription_.reset();
    // The per-mode resolver's counters are the run's record (cube#172): say
    // what was resolved before the configuration is torn down.
    if (bs_resolver_) {
      // The resolver survives ~/reset by design (its SonarInfo history is not
      // redelivered), so its counts span every session since configure.
      RCLCPP_INFO(get_logger(),
        "Per-mode counts since configure (they span any ~/reset):\n%s",
        bs_resolver_->report().c_str());
      bs_resolver_.reset();
    }
    bs_table_ = cube::BackscatterTable();
    if (gain_resolver_) {
      RCLCPP_INFO(get_logger(),
        "Gain-state counts since configure (they span any ~/reset):\n%s",
        gain_resolver_->report().c_str());
      gain_resolver_.reset();
    }
    gain_declaration_ = cube::GainDeclaration();
    // Everything on_configure creates is released here, so a reconfigure builds
    // the node from scratch (#164) and no callback of the old configuration can
    // run against the replaced sheet. The ping/request callbacks are state-gated
    // already; resetting them removes the dependence on that gate.
    ping_subscription_.reset();
    tile_request_subscription_.reset();
    // The worker publishes on grid_publisher_ and tiles_publisher_: end it first.
    publish_worker_.reset();
    grid_publisher_.reset();
    tiles_publisher_.reset();
    sonar_tile_publisher_.reset();
    tile_catalog_publisher_.reset();
    // The listener holds a reference to the buffer and feeds it from the node's
    // /tf subscription: destroy it FIRST. Reassigning the buffer in the next
    // on_configure while the old listener lived would let the listener's callback
    // touch a destroyed buffer.
    tf_listener_.reset();
    tf_buffer_.reset();
    // The sheet can hold up to max_resident_tiles 960x960 grids. The caller has
    // flushed it (cleanup refuses when that failed; shutdown has logged what it
    // could not write), so release it and the version registry now instead of
    // holding them until the next configure replaces them (#164). Every reader of
    // either is a subscription or timer released above.
    geo_map_sheet_.reset();
    catalog_builder_ = marine_tiled_raster_store::TileCatalogBuilder{};
  }

  /// Declare a parameter the first time only and return its current value.
  ///
  /// Parameters outlive cleanup, so a second on_configure must not declare them
  /// again: rclcpp throws ParameterAlreadyDeclaredException, and rclcpp_lifecycle
  /// swallows exceptions out of transition callbacks, so the failure would only
  /// show as a configure that does not reach INACTIVE (#164). Consequence: a value
  /// set at runtime between cycles is the value the next configure reads, and the
  /// descriptor of the first declaration stays in force. (This node does not enable
  /// automatically_declare_parameters_from_overrides, so there is no earlier
  /// writable declaration of a read_only parameter to upgrade; helm_manager needs
  /// that extra step.) Same idiom as unh_marine_autonomy helm_manager (PR#401).
  template<typename T>
  T declareOnce(
    const std::string & name, const T & default_value,
    const rcl_interfaces::msg::ParameterDescriptor & descriptor =
    rcl_interfaces::msg::ParameterDescriptor())
  {
    if (!has_parameter(name)) {
      declare_parameter<T>(name, default_value, descriptor);
    }
    return get_parameter(name).get_value<T>();
  }

  std::shared_ptr<cube::GeoMapSheet> geo_map_sheet_;

  std::unique_ptr<tf2_ros::Buffer> tf_buffer_;
  std::shared_ptr<tf2_ros::TransformListener> tf_listener_;

  std::string map_frame_ = "map";
  // Cached so the startup prime and revisit-reload can rebuild a GeoMapSheet /
  // scratch store with the configured geometry.
  double cell_size_ = 1.0;
  // Sheet-level settings kept so a fresh sheet can be built at any time, not
  // only inside on_configure (see buildSession). bs_mode_ and bs_applied_curve_
  // are the other two.
  double capture_spacing_scale_ = 0.71;
  int grid_cell_count_ = 25;
  rclcpp::Time last_grid_publish_time_;
  // Soundings clouds pingCallback dropped because their stamp is before the oldest
  // pose sample held for some transform in their chain (lookupForPing): pruned
  // from the tf buffer's history, or never received (start-up). Counted over the
  // node's life; the throttled WARN carries the running total.
  std::uint64_t pings_dropped_older_than_tf_history_ = 0;

  // Last good map<-earth transform, cached so a publish-time TF miss reuses the
  // last alignment rather than starving the collision-avoidance grid (#21).
  geometry_msgs::msg::TransformStamped last_publish_tf_;
  bool have_publish_tf_ = false;
  rclcpp_lifecycle::LifecyclePublisher<grid_map_msgs::msg::GridMap>::SharedPtr grid_publisher_;
  // Incremental per-tile coverage stream (~/tiles, #70).
  rclcpp_lifecycle::LifecyclePublisher<grid_map_msgs::msg::GridMap>::SharedPtr tiles_publisher_;
  rclcpp::Subscription<sensor_msgs::msg::PointCloud2>::SharedPtr ping_subscription_;
  // Depth the soundings subscription was created with (soundings_queue_depth).
  std::size_t soundings_queue_depth_ = kDefaultSoundingsQueueDepth;
  // Soundings drop/lag accounting (executor thread only) and the publish-side
  // phase timings (thread-safe), reported by logIngestReport.
  cube::IngestStats ingest_stats_;
  cube::PhaseTimings phase_timings_;
  /// The phases timedCallback records: periodic timers that also run on an
  /// idle node, so on their own they do not make an ingest report line.
  std::set<std::string> timer_phases_;
  rclcpp::TimerBase::SharedPtr ingest_report_timer_;
  double ingest_report_interval_s_ = 30.0;

  // SonarInfo curve delivery state (#102). All touched only from the node's
  // single-threaded executor (configure + subscription callbacks).
  rclcpp::Subscription<marine_interfaces::msg::SonarInfo>::SharedPtr
    sonar_info_subscription_;
  cube::BackscatterAngleCorrection bs_mode_ =
    cube::BackscatterAngleCorrection::None;
  bool bs_explicit_file_ = false;   // explicit file wins over SonarInfo
  bool bs_curve_applied_ = false;   // latch-first: one curve per run
  cube::AngularResponseCurve bs_applied_curve_;
  // Per-pulse-mode table state (cube#172): the table and fallback are
  // sheet-level settings (re-applied by buildSession); the resolver holds the
  // SonarInfo history and the per-ping counters for the whole configured life.
  cube::BackscatterTable bs_table_;
  cube::BackscatterModeFallback bs_fallback_ = cube::BackscatterModeFallback::Identity;
  uint64_t bs_min_pings_ = 0;
  std::unique_ptr<cube::BackscatterModeResolver> bs_resolver_;
  // Operator-declared receiver gain states (cube#176), loaded at configure.
  // The resolver points at the declaration, so both live as long as a
  // configuration and survive ~/reset (buildSession does not touch them).
  cube::GainDeclaration gain_declaration_;
  std::unique_ptr<cube::GainStateResolver> gain_resolver_;

  /// Add the declared gain offset of the cloud at @p stamp_ns to the raw
  /// intensity of every sounding (cube#176), for a cloud of any pulse mode,
  /// with or without a table: it is a receiver calibration. An empty cloud is
  /// no ping and is not counted. Runs BEFORE stampCloudMode.
  void shiftCloudGain(int64_t stamp_ns, std::vector<cube::GeoSounding> & soundings)
  {
    if (!gain_resolver_ || soundings.empty()) {
      return;
    }
    cube::shiftSoundings(soundings, gain_resolver_->apply(stamp_ns));
  }

  /// The correction index the per-mode resolver gives a cloud at @p stamp_ns
  /// with @p frequency_hz (the `frequency` field), or unresolved without a
  /// table. One call per cloud (one ping); pingCallback stamps it on every
  /// sounding. A cloud the table does not correct is warned about with the
  /// count and the reasons so far (cube#172 review): while NOTHING has
  /// resolved -- a wrong sonar_info topic, no SonarInfo publisher, clouds
  /// without the `frequency` field, which would otherwise leave a configured
  /// table correcting nothing with only the cleanup report to say so -- at
  /// most once a minute; once pings do resolve, an unresolved cloud is the
  /// normal case (a rare mode with no entry, the ping floor, the pings before
  /// the first SonarInfo) and each reason is warned about once per
  /// configuration (review round 2), as import_bag treats only "nothing
  /// resolved" as an error.
  uint16_t resolveCloudMode(int64_t stamp_ns, float frequency_hz)
  {
    if (!bs_resolver_) {
      return cube::kCorrectionUnresolved;
    }
    cube::ModeResolution why = cube::ModeResolution::Resolved;
    const uint16_t idx = bs_resolver_->resolve(stamp_ns, frequency_hz, why);
    if (why != cube::ModeResolution::Resolved) {
      // Throttled per configuration (members, not the macro's call-site
      // static, so the first unresolved cloud after every configure warns).
      // A clock that went backwards (sim restart) warns at once.
      // A reason counts as warned only once a warning naming it fired: one
      // first seen while the throttle muted the "nothing resolved" warning
      // is still warned about once clouds resolve (review round 3).
      const int64_t now = get_clock()->now().nanoseconds();
      if (bs_resolver_->resolvedNothing() ?
        cube::warnIntervalDue(bs_unresolved_warned_at_, now, kUnresolvedWarnIntervalNs) :
        bs_unresolved_warned_reasons_.count(why) == 0)
      {
        RCLCPP_WARN(get_logger(),
          "Per-pulse-mode table: a cloud was not corrected by the table (%s). %s",
          cube::toString(why), bs_resolver_->unresolvedSummary().c_str());
        bs_unresolved_warned_at_ = now;
        bs_unresolved_warned_reasons_.insert(why);
      }
    }
    return idx;
  }
  /// Resolve one cloud's pulse mode and stamp it on every sounding, counting
  /// each beam against the table (cube#172). A cloud with no soundings (an
  /// empty or all-dropped cloud) is skipped: it is not a ping the table can
  /// correct, and having no points it carries no frequency, so resolving it
  /// would count a `?kHz` no-entry ping -- and could fire the declared-TVG
  /// and unresolved warnings -- for nothing.
  void stampCloudMode(
    int64_t stamp_ns, float cloud_frequency, std::vector<cube::GeoSounding> & soundings)
  {
    if (!bs_resolver_ || soundings.empty()) {
      return;
    }
    const uint16_t correction_idx = resolveCloudMode(stamp_ns, cloud_frequency);
    for (auto & s : soundings) {
      s.sounding.correction_idx = correction_idx;
      bs_resolver_->countBeam(
        correction_idx, s.sounding.intensity, s.sounding.beam_angle, s.sounding.slant_range);
    }
  }
  /// Everything that touches a cloud's raw intensity before it is recorded:
  /// the declared receiver gain state first (cube#176), then the pulse-mode
  /// resolution (cube#172: one key per cloud, stamped on every sounding so the
  /// record-time correction picks the entry). The gain shift is independent of
  /// the table: a ping of an unresolved mode, or a run with no table, is still
  /// shifted.
  void prepareCloudBackscatter(
    int64_t stamp_ns, float cloud_frequency, std::vector<cube::GeoSounding> & soundings)
  {
    shiftCloudGain(stamp_ns, soundings);
    stampCloudMode(stamp_ns, cloud_frequency, soundings);
  }
  static constexpr int64_t kUnresolvedWarnIntervalNs = 60LL * 1000000000LL;
  /// When the unresolved-cloud warning last fired in this configuration
  /// (node clock, ns), and the reasons it has named.
  std::optional<int64_t> bs_unresolved_warned_at_;
  std::set<cube::ModeResolution> bs_unresolved_warned_reasons_;

  // Latch-first curve adoption (#102). The latched (transient_local)
  // producer normally delivers before activation, so the whole grid is
  // corrected consistently; a LATE producer means early beams fold in
  // uncorrected before the curve applies -- acceptable under auto's
  // "no curve = identity" contract, and the adoption INFO log timestamps
  // the transition for post-survey scrutiny.
  void sonarInfoCallback(const marine_interfaces::msg::SonarInfo & info)
  {
    if (bs_resolver_) {
      // Per-pulse-mode history (cube#172). A message stamped before pings
      // already resolved is never applied to them retroactively; they were
      // corrected under the previous mode and are counted as stale.
      if (!bs_resolver_->addSonarInfo(cube::sonarInfoStateFrom(info))) {
        RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 60000,
          "SonarInfo arrived after pings it describes; %lu ping(s) so far were "
          "corrected under the previous pulse mode",
          static_cast<unsigned long>(bs_resolver_->counts().stale));  // NOLINT(runtime/int)
      }
    }
    cube::AngularResponseCurve curve;
    std::string reject_reason;
    if (!cube::curveFromSonarInfo(info, curve, reject_reason)) {
      // Empty-curve messages are normal (a producer with no calibration);
      // only malformed/unusable non-empty curves deserve a warning.
      if (!info.angular_response_angle_deg.empty() ||
        !info.angular_response_db_rel_nadir.empty())
      {
        RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 60000,
          "Ignoring SonarInfo angular-response curve: %s",
          reject_reason.c_str());
      }
      return;
    }
    if (bs_explicit_file_) {
      RCLCPP_INFO_ONCE(get_logger(),
        "SonarInfo carries an angular-response curve, but the explicit "
        "backscatter_curve_file takes precedence (reprocessing override); "
        "ignoring the published curve.");
      return;
    }
    if (bs_curve_applied_) {
      // Latch-first: heartbeats re-publish the identical curve (fine,
      // silent); a genuinely different curve mid-run is ignored because the
      // record-time Welford correction must not mix curves within one grid.
      const bool same = curve.points == bs_applied_curve_.points &&
        curve.tl_removed == bs_applied_curve_.tl_removed &&
        curve.absorption_db_per_m == bs_applied_curve_.absorption_db_per_m;
      if (!same) {
        RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 60000,
          "SonarInfo published a DIFFERENT angular-response curve mid-run; "
          "keeping the first curve (one correction per grid). Restart or "
          "reconfigure the node to adopt the new curve.");
      }
      return;
    }
    if (curve.tl_removed) {
      RCLCPP_INFO(get_logger(),
        "Backscatter angular-response correction: %zu-point curve from "
        "SonarInfo (%s) [tier-2: TL-removed, alpha=%g dB/m]",
        curve.points.size(), info.sonar_model.c_str(),
        static_cast<double>(curve.absorption_db_per_m));
    } else {
      RCLCPP_INFO(get_logger(),
        "Backscatter angular-response correction: %zu-point curve from "
        "SonarInfo (%s)", curve.points.size(), info.sonar_model.c_str());
    }
    bs_curve_applied_ = true;
    bs_applied_curve_ = curve;
    geo_map_sheet_->setBackscatterCorrection(
      bs_mode_, std::move(curve.points),
      curve.tl_removed, curve.absorption_db_per_m);
  }

  // Quantized display-tile transport (#78, ADR-0008).
  rclcpp_lifecycle::LifecyclePublisher<marine_interfaces::msg::SonarVisualizationTile>::SharedPtr
    sonar_tile_publisher_;
  rclcpp_lifecycle::LifecyclePublisher<marine_interfaces::msg::TileCatalog>::SharedPtr
    tile_catalog_publisher_;
  rclcpp::Subscription<marine_interfaces::msg::TileRequest>::SharedPtr
    tile_request_subscription_;
  rclcpp::TimerBase::SharedPtr catalog_timer_;
  double catalog_interval_s_ = 5.0;
  // Source-side tile->version registry (#230/#106) backing the periodic
  // complete catalog; seeded from the whole draft store at startup, bumped
  // whenever a tile is pushed. Evicted tiles stay registered (they remain
  // servable from disk), so the catalog reflects the store, not RAM.
  marine_tiled_raster_store::TileCatalogBuilder catalog_builder_;

  // Disk-serve drain queue (#106): evicted tiles a consumer requested, served
  // from the draft store at a bounded rate (see drainDiskServeQueue). The set
  // is the queue's dedup companion -- always mutate the two together.
  std::deque<gggs::GridIndex> disk_serve_queue_;
  std::set<gggs::GridIndex> disk_serve_queued_;
  rclcpp::TimerBase::SharedPtr disk_serve_timer_;
  std::size_t disk_serve_tiles_per_tick_ = 4;
  std::size_t disk_serve_queue_max_depth_ = 64;
  double disk_serve_interval_s_ = 0.5;
  // Sub-window push opt-in (see the parameter descriptor in on_configure).
  // False reproduces the pre-sub-window whole-tile stream byte for byte.
  bool publish_dirty_subwindow_ = true;

  // Whole-tile refresh queue (#112). The live push is best-effort, so a lost
  // sub-window patch leaves a gap the consumer cannot discover: the catalog
  // version is bumped on a patch, so a consumer that records header.stamp as
  // its held version matches the catalog and never re-requests. Re-sending
  // each patched tile IN FULL on a slow cadence heals such a gap within a
  // bounded time WITHOUT depending on the consumer's possession semantics --
  // which is what makes the sub-window stream safe against the consumers we
  // actually have (CAMP's SonarLiveTile::applyPatch advances its held version
  // from a patch; camp#121).
  //
  // last_full_tile_publish_ is when each tile last went out whole;
  // patched_since_full_ is the tiles holding unconfirmed patches. A tile is
  // owed a refresh when it is in the set AND its last whole send is older than
  // subwindow_refresh_interval_s_.
  cube::CoverageRefreshTracker refresh_tracker_;
  rclcpp::TimerBase::SharedPtr refresh_timer_;
  rclcpp::node_interfaces::OnSetParametersCallbackHandle::SharedPtr
    refresh_parameters_handle_;
  /// Upper bound on the drain budget. At ~183 kB compressed per whole tile and
  /// a 5 s tick, 8 is already ~293 kB/s -- a fifth of the operator link. A
  /// field YAML typo of 20 would put 20 whole tiles on the wire in one tick,
  /// which is precisely the burst this budget exists to prevent.
  static constexpr int64_t kMaxRefreshTilesPerCycle = 8;
  /// Drain tick. Matches the coverage publish cadence in pingCallback so the
  /// per-cycle budget means the same thing on both paths.
  static constexpr double kRefreshDrainIntervalSeconds = 5.0;
  // Reporting window for the sub-window saving ledger (maybeReportCoverageSaving).
  static constexpr double kSavingReportIntervalSeconds = 30.0;
  // Sub-window saving ledger, accumulated over one reporting window.
  double saving_report_last_s_ = 0.0;   // 0 = no window open yet
  std::size_t report_window_cells_ = 0;
  std::size_t report_full_cells_ = 0;
  std::size_t report_refresh_cells_ = 0;
  double subwindow_refresh_interval_s_ = 60.0;
  std::size_t subwindow_refresh_tiles_per_cycle_ = 2;

  // Long-duration bounding parameters (#70, ADR-0001).
  std::size_t max_resident_tiles_ = 64;
  double ca_window_radius_m_ = 200.0;
  std::string base_link_frame_ = "base_link";
  std::string window_frame_;                 // empty: the window follows base_link_frame_
  double grid_publish_interval_s_ = 5.0;     // least seconds between `grid` publishes

  // Last known vessel position, cached so a brief vessel-TF gap keeps the CA
  // window bounded (reuse the last fix) instead of falling back to the full set.
  double last_vessel_lat_ = 0.0;
  double last_vessel_lon_ = 0.0;
  bool have_vessel_pos_ = false;

  // Tiles persisted and evicted from RAM this session, pending lossless reload on
  // revisit. GridIndex is tiny (~level+row+col) so this set is negligible next to
  // the 920k-cell grids it lets us drop; it is the revisit-detection signal.
  std::set<gggs::GridIndex> evicted_indices_;
  /// Draft tiles on disk that could not be read at configure/reset; never saved
  /// over (cube_bathymetry#135). Cleared by adoptSession().
  std::set<std::string> unreadable_draft_tiles_;
  /// True when the prime left the on-disk draft layer unaccounted for; saves are
  /// refused wholesale rather than risk overwriting unloaded tiles (#135).
  bool draft_saves_blocked_ = false;

  // How many prior-store tiles primed the running sheet's predicted surface; zero
  // means the session runs without the prior's blunder gate. Describes the session,
  // so adoptSession() sets it; the reset service compares it with the rebuild's.
  std::size_t prior_tiles_primed_ = 0;

  // Draft-tile persistence (#21). draft_dir_ empty = disabled. Tiles are written
  // to a single fused `draft/` grid (no per-day epochs, unh_marine_autonomy#221);
  // newest value wins per cell across saves and sessions.
  std::string draft_dir_;
  // Prior-store directory for the predicted-surface prime (#91); empty = no
  // prior, node runs ungated (pre-#91 behaviour).
  std::string prior_store_dir_;
  double save_interval_s_ = 30.0;
  rclcpp::TimerBase::SharedPtr save_timer_;

  // Degrees->radians (avoid relying on M_PI being defined).
  static constexpr double kDegToRad = 0.017453292519943295;

  // Look up the map<-earth transform ONCE per publish and return it as a batched
  // affine. On a TF miss reuse the last good transform so a TF outage degrades
  // gracefully; fail only on the very first cycle, before any cache exists.
  bool currentMapFromEarth(Eigen::Isometry3d & out)
  {
    geometry_msgs::msg::TransformStamped map_from_earth;
    if(lookupAtOrLatest(map_frame_, "earth", get_clock()->now(), map_from_earth)) {
      last_publish_tf_ = map_from_earth;
      have_publish_tf_ = true;
    } else {
      if(!have_publish_tf_) {
        RCLCPP_WARN_STREAM_THROTTLE(get_logger(), *get_clock(), 5000,
          "No transform " << map_frame_ << " <- earth at publish time and no "
          "cached transform yet; skipping this publish cycle");
        return false;
      }
      map_from_earth = last_publish_tf_;
      RCLCPP_WARN_STREAM_THROTTLE(get_logger(), *get_clock(), 5000,
        "No transform " << map_frame_ << " <- earth at publish time; reusing the "
        "last good map<-earth transform (grid placement may be slightly stale)");
    }
    out = tf2::transformToEigen(map_from_earth);
    return true;
  }

  // The grid stamp: the sheet's last-update time, matching the pre-#70 publish. That
  // is the header stamp (ns) of the latest soundings message that changed the sheet
  // (pingCallback, GeoMapSheet::addSoundings), carried in a steady_clock time_point
  // but not read from the steady clock: it is on the soundings' clock. The
  // coverage_assessment reset gate relies on that (a grid of the session before the
  // CUBE's reset is stamped no later than the scorer's reset, on the same clock).
  std::int64_t sheetStampNs() const
  {
    auto epoch = std::chrono::time_point<std::chrono::steady_clock>{};
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
      geo_map_sheet_->lastUpdateTime() - epoch).count();
  }

  /// One publish cycle's GridMap work: what to put on `grid` and `~/tiles`,
  /// as snapshots. Owns everything the runner reads, so it can run on the
  /// publish worker while the soundings thread goes on changing the sheet.
  struct GridPublishJob
  {
    struct Tile
    {
      std::shared_ptr<const cube::TileValuesSnapshot> snapshot;
      Eigen::Isometry3d map_from_earth = Eigen::Isometry3d::Identity();
      std::int64_t stamp_ns = 0;
    };
    // `grid`: the window's tiles, when there is a window to publish.
    bool has_ca = false;
    std::vector<std::shared_ptr<const cube::TileValuesSnapshot>> ca_tiles;
    Eigen::Isometry3d ca_map_from_earth = Eigen::Isometry3d::Identity();
    std::int64_t ca_stamp_ns = 0;
    std::size_t ca_resident_tiles = 0;   // for the INFO line
    double ca_radius_m = 0.0;
    // `~/tiles`: one GridMap per changed tile.
    std::map<gggs::GridIndex, Tile> tiles;
    std::string map_frame;
    double cell_size = 1.0;
    rclcpp_lifecycle::LifecyclePublisher<grid_map_msgs::msg::GridMap>::SharedPtr grid_publisher;
    rclcpp_lifecycle::LifecyclePublisher<grid_map_msgs::msg::GridMap>::SharedPtr tiles_publisher;
    rclcpp::Logger logger = rclcpp::get_logger("cube_bathymetry");
    std::chrono::steady_clock::time_point submitted;
  };

  // publish_thread: the GridMap build and send on a worker thread.
  bool publish_thread_ = true;
  // Log throttles shared by the worker and the executor (runGridPublishJob).
  std::atomic<std::int64_t> last_ca_log_ns_{0};
  std::atomic<std::int64_t> last_publish_error_log_ns_{0};
  // The worker uses phase_timings_ (declared earlier, so destroyed later) and
  // the throttles above; ~CubeBathymetry ends it before anything else anyway.
  std::unique_ptr<cube::CoalescingWorker<GridPublishJob>> publish_worker_;
  // Test-only (CubeBathymetryTestAccess): called at the start of every grid
  // publish job, on the thread that runs it, with whether the job carries a
  // `grid` and how many ~/tiles tiles. Empty in production. Set only while no
  // job runs; the worker's mutex orders the set before the job that reads it.
  std::function<void(bool, std::size_t)> publish_job_test_hook_;

  /// A cycle submitted while the previous one is still waiting replaces its
  /// `grid` (only the newest window matters) and adds its tiles, newest per
  /// index, so a merge never loses a tile's latest state.
  static void mergeGridPublishJobs(GridPublishJob & waiting, GridPublishJob && newer)
  {
    if (newer.has_ca) {
      waiting.has_ca = true;
      waiting.ca_tiles = std::move(newer.ca_tiles);
      waiting.ca_map_from_earth = newer.ca_map_from_earth;
      waiting.ca_stamp_ns = newer.ca_stamp_ns;
      waiting.ca_resident_tiles = newer.ca_resident_tiles;
      waiting.ca_radius_m = newer.ca_radius_m;
    }
    for (auto & entry : newer.tiles) {
      waiting.tiles.insert_or_assign(entry.first, std::move(entry.second));
    }
    waiting.map_frame = std::move(newer.map_frame);
    waiting.cell_size = newer.cell_size;
    waiting.grid_publisher = std::move(newer.grid_publisher);
    waiting.tiles_publisher = std::move(newer.tiles_publisher);
    waiting.logger = newer.logger;
    // waiting.submitted stays: the wait is measured from the older cycle. A
    // waiting ~/tiles part carries none (publishBounded), so the next cycle's
    // first part brings its own.
    if (waiting.submitted == std::chrono::steady_clock::time_point{}) {
      waiting.submitted = newer.submitted;
    }
  }

  /// Build and send a job's GridMaps. Runs on the publish worker (publish_thread)
  /// or inline on the executor; reads only the job, and writes only the
  /// thread-safe phase timings and the atomic log throttles. Contains every
  /// exception: on the worker one would otherwise be swallowed unseen, and inline
  /// it would end the node.
  void runGridPublishJob(GridPublishJob & job)
  {
    if (publish_job_test_hook_) {
      publish_job_test_hook_(job.has_ca, job.tiles.size());
    }
    if (job.submitted != std::chrono::steady_clock::time_point{}) {
      phase_timings_.add("worker_wait", secondsSince(job.submitted));
    }
    if (job.has_ca && job.grid_publisher) {
      const auto start = std::chrono::steady_clock::now();
      try {
        grid_map::GridMap map = cube::snapshotsToGridMap(
          job.ca_tiles, job.map_frame, job.cell_size, job.ca_map_from_earth);
        // No finite cells projected this cycle: nothing to publish.
        if (map.exists("elevation")) {
          map.setTimestamp(job.ca_stamp_ns);
          auto message = grid_map::GridMapRosConverter::toMessage(map);
          job.grid_publisher->publish(*message);
          if (throttleDue(last_ca_log_ns_, 10.0)) {
            RCLCPP_INFO_STREAM(job.logger,
              "Published CA grid: " << job.ca_tiles.size() << " of " <<
                job.ca_resident_tiles << " resident tiles in the " << job.ca_radius_m <<
                "m window");
          }
        }
      } catch (const std::exception & e) {
        if (throttleDue(last_publish_error_log_ns_, 5.0)) {
          RCLCPP_ERROR(job.logger, "Could not build or send the grid: %s", e.what());
        }
      }
      phase_timings_.add("ca_build_send", secondsSince(start));
    }
    if (!job.tiles.empty() && job.tiles_publisher) {
      const auto start = std::chrono::steady_clock::now();
      for (const auto & entry : job.tiles) {
        try {
          grid_map::GridMap map = cube::snapshotsToGridMap(
            {entry.second.snapshot}, job.map_frame, job.cell_size,
            entry.second.map_from_earth);
          if (!map.exists("elevation")) {
            continue;
          }
          map.setTimestamp(entry.second.stamp_ns);
          auto message = grid_map::GridMapRosConverter::toMessage(map);
          job.tiles_publisher->publish(*message);
        } catch (const std::exception & e) {
          if (throttleDue(last_publish_error_log_ns_, 5.0)) {
            RCLCPP_ERROR(job.logger, "Could not build or send a ~/tiles tile: %s", e.what());
          }
        }
      }
      phase_timings_.add("tiles_build_send", secondsSince(start));
    }
  }

  /// Steady-clock log throttle that two threads may share.
  static bool throttleDue(std::atomic<std::int64_t> & last_ns, double period_s)
  {
    const std::int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
    std::int64_t last = last_ns.load();
    if (last != 0 && now_ns - last < static_cast<std::int64_t>(period_s * 1e9)) {
      return false;
    }
    return last_ns.compare_exchange_strong(last, now_ns);
  }

  /// Run one part of a cycle's job (publishBounded dispatches the `grid`, then
  /// the ~/tiles): hand it to the worker, or run it here. Only the cycle's
  /// first part sets the wait's start and counts a merge, so each stays once
  /// per cycle: the second part folding into the first is the design, not a
  /// backlog. Adds the hand-off time to @p handoff_s; returns whether
  /// anything was dispatched.
  bool dispatchGridPublishJob(GridPublishJob && job, bool first_part, double & handoff_s)
  {
    if (!job.has_ca && job.tiles.empty()) {
      return false;
    }
    if (publish_worker_) {
      const auto start = std::chrono::steady_clock::now();
      if (first_part) {
        job.submitted = start;
      }
      if (publish_worker_->submit(std::move(job)) && first_part) {
        phase_timings_.count("grid_jobs_merged");
      }
      handoff_s += secondsSince(start);
    } else {
      runGridPublishJob(job);
    }
    return true;
  }

  /// A job with this cycle's frame, publishers and logger, and nothing to send.
  GridPublishJob newGridPublishJob()
  {
    GridPublishJob job;
    job.map_frame = map_frame_;
    job.cell_size = cell_size_;
    job.grid_publisher = grid_publisher_;
    job.tiles_publisher = tiles_publisher_;
    job.logger = get_logger();
    return job;
  }

  /// Drop a waiting job and wait for a running one (reset: the waiting job
  /// was built from the sheet being replaced).
  void quiescePublishWorker()
  {
    if (publish_worker_ && publish_worker_->quiesce()) {
      phase_timings_.count("grid_jobs_dropped");
    }
  }

  /// The snapshots one publish cycle takes, one per tile even when a tile is in
  /// the window AND changed, and the time taking them held the soundings thread.
  struct SnapshotCache
  {
    std::map<gggs::GridIndex, std::shared_ptr<const cube::TileValuesSnapshot>> tiles;
    double seconds = 0.0;

    std::shared_ptr<const cube::TileValuesSnapshot> get(const cube::GeoGrid & grid)
    {
      const auto it = tiles.find(grid.index());
      if (it != tiles.end()) {
        return it->second;
      }
      const auto start = std::chrono::steady_clock::now();
      auto snapshot = cube::snapshotTile(grid);
      seconds += secondsSince(start);
      tiles.emplace(grid.index(), snapshot);
      return snapshot;
    }
  };

  // Bounded publish (#70, ADR-0001): a vessel-centered collision-avoidance window
  // on `grid` PLUS the incremental per-tile coverage stream on `~/tiles`.
  // Replaces the monolithic whole-survey publishGrid(). Eviction is NOT done here
  // -- it runs separately in pingCallback so a publish-time TF miss (which
  // early-returns below) can never stall RAM bounding while pings keep ingesting.
  //
  // Everything that reads or changes the sheet, the refresh tracker or the
  // catalog runs here, on the soundings thread: the window selection, the tile
  // snapshots and the quantized coverage push. Only the GridMap build and send
  // is handed off (dispatchGridPublishJob), in two parts: the `grid` as soon as
  // the window is prepared, so the collision-avoidance window does not wait for
  // the coverage push (nor is held back by an error in it), then the ~/tiles.
  // With the worker the second part waits behind the first, or merges into it
  // while it still waits; either way `grid` goes out before this cycle's tiles.
  void publishBounded()
  {
    if(geo_map_sheet_->grids().empty()) {
      // No tiles populated yet. pingCallback emits the actionable diagnostics.
      return;
    }
    Eigen::Isometry3d map_from_earth;
    if(!currentMapFromEarth(map_from_earth)) {
      return;
    }
    SnapshotCache snapshots;
    double handoff_s = 0.0;
    GridPublishJob grid_job = newGridPublishJob();
    prepareCaGrid(map_from_earth, grid_job, snapshots);
    const bool grid_dispatched =
      dispatchGridPublishJob(std::move(grid_job), true, handoff_s);
    GridPublishJob tiles_job = newGridPublishJob();
    const auto tiles_start = std::chrono::steady_clock::now();
    const double before = snapshots.seconds;
    publishDirtyTiles(map_from_earth, tiles_job, snapshots);
    // The coverage push is the dirty-tile pass less its snapshots.
    phase_timings_.add("coverage_push",
      secondsSince(tiles_start) - (snapshots.seconds - before));
    phase_timings_.add("snapshot", snapshots.seconds);
    const bool tiles_dispatched =
      dispatchGridPublishJob(std::move(tiles_job), !grid_dispatched, handoff_s);
    if (publish_worker_ && (grid_dispatched || tiles_dispatched)) {
      phase_timings_.add("handoff", handoff_s);
    }
  }

  // The frame the `grid` window is centred on: window_frame when set (a static
  // frame makes the window fixed), else the vessel's base_link_frame.
  const std::string & windowCentreFrame() const
  {
    return window_frame_.empty() ? base_link_frame_ : window_frame_;
  }

  // Collision-avoidance grid: project only the resident tiles within
  // ca_window_radius_m of the window centre (the vessel, or window_frame) onto
  // the existing `grid` topic (bounded extent, unchanged contract). Unknown cells
  // in the window are NaN (lethal under the costmap's unsurveyed_is_lethal). On a
  // centre-TF miss, reuse the last known centre so the window stays bounded
  // through brief TF gaps; only before any fix has ever been seen do we fall back
  // to the full resident set (itself bounded by eviction) so the CA grid stays
  // alive rather than starving. Selects and snapshots the window into @p job;
  // runGridPublishJob builds and sends it.
  void prepareCaGrid(
    const Eigen::Isometry3d & map_from_earth, GridPublishJob & job, SnapshotCache & snapshots)
  {
    std::vector<std::shared_ptr<const cube::GeoGrid>> window;
    double lat = 0.0;
    double lon = 0.0;
    const std::string & centre_frame = windowCentreFrame();
    if(lookupVesselLatLon(centre_frame, lat, lon)) {
      last_vessel_lat_ = lat;
      last_vessel_lon_ = lon;
      have_vessel_pos_ = true;
      window = gridsInCaWindow(lat, lon);
    } else if(have_vessel_pos_) {
      RCLCPP_WARN_STREAM_THROTTLE(get_logger(), *get_clock(), 5000,
        "No window-centre transform earth <- " << centre_frame << "; reusing the "
        "last known centre to keep the CA window bounded");
      window = gridsInCaWindow(last_vessel_lat_, last_vessel_lon_);
    } else {
      if (!window_frame_.empty()) {
        // An explicitly set window_frame that has never resolved (a typo, or its
        // static broadcaster not running) is a configuration error, not a TF gap:
        // the window it asked for never exists.
        RCLCPP_ERROR_STREAM_THROTTLE(get_logger(), *get_clock(), 5000,
          "window_frame '" << window_frame_ << "' has never resolved (no transform "
          "earth <- " << window_frame_ << "): the grid window is NOT where it was set. "
          "Publishing the full resident set as the CA grid, and this continues for as long "
          "as the frame does not resolve. Check the frame name and that its transform is "
          "broadcast.");
      } else {
        RCLCPP_WARN_STREAM_THROTTLE(get_logger(), *get_clock(), 5000,
          "No window-centre transform earth <- " << centre_frame << " yet; publishing "
          "the full resident set as the CA grid (bounded by eviction)");
      }
      for (const auto & g : geo_map_sheet_->grids()) {
        window.push_back(g);
      }
    }
    if(window.empty()) {
      return;
    }
    job.has_ca = true;
    for (const auto & grid : window) {
      if (grid) {
        job.ca_tiles.push_back(snapshots.get(*grid));
      }
    }
    job.ca_map_from_earth = map_from_earth;
    job.ca_stamp_ns = sheetStampNs();
    job.ca_resident_tiles = geo_map_sheet_->grids().size();
    job.ca_radius_m = ca_window_radius_m_;
  }

  // --- whole-tile refresh queue (#112) ------------------------------------
  //
  // Policy lives in cube::CoverageRefreshTracker (coverage_refresh.h), node-free
  // so it can be unit-tested directly; this is the wiring. See that header for
  // WHY a patched tile must be re-sent whole on a cadence.

  /// Re-send, whole, the tiles the tracker says are owed a refresh and were not
  /// already published this cycle.
  /// Validate and apply a runtime change to the two refresh tunables.
  ///
  /// These are LIVE, not configure-time. The descriptor invites the operator to
  /// retune the interval on a struggling link -- it tabulates the measured cost
  /// of 300/60/30 s -- so making them read_only would contradict the advice
  /// they give. What must not happen is the third option: accepted, reads back,
  /// inert. That trap cost a wrong diagnosis and roughly three minutes of
  /// operator-link outage on udp_bridge at Appledore, and commit 1665651 closed
  /// it on this node's publish_dirty_subwindow -- which IS genuinely
  /// configure-time, so read_only is right there and would be wrong here.
  ///
  /// The whole batch is validated before any of it is applied, so one bad value
  /// in a multi-parameter set cannot leave half the change in force.
  rcl_interfaces::msg::SetParametersResult applyRefreshParameters(
    const std::vector<rclcpp::Parameter> & parameters)
  {
    rcl_interfaces::msg::SetParametersResult result;
    result.successful = true;

    double interval = subwindow_refresh_interval_s_;
    std::size_t budget = subwindow_refresh_tiles_per_cycle_;
    bool touched = false;

    for (const auto & parameter : parameters) {
      if (parameter.get_name() == "backscatter_gain_declaration" &&
        get_current_state().id() != lifecycle_msgs::msg::State::PRIMARY_STATE_UNCONFIGURED)
      {
        // Read at configure only (cube_bathymetry#176): accepting a runtime
        // set would be silently ignored until the next configure.
        result.successful = false;
        result.reason =
          "backscatter_gain_declaration is read at configure only and cannot be changed "
          "while the node is configured: clean it up, set the parameter, and configure "
          "again (or set it in the launch file)";
        return result;
      }
      if (parameter.get_name() == "subwindow_refresh_interval") {
        const double value = parameter.as_double();
        if (!std::isfinite(value) || value < 0.0) {
          result.successful = false;
          result.reason =
            "subwindow_refresh_interval must be a finite duration >= 0 "
            "(0 disables the heal)";
          return result;
        }
        interval = value;
        touched = true;
      } else if (parameter.get_name() == "subwindow_refresh_tiles_per_cycle") {
        const int64_t value = parameter.as_int();
        if (value < 0 || value > kMaxRefreshTilesPerCycle) {
          result.successful = false;
          result.reason =
            "subwindow_refresh_tiles_per_cycle must be in [0, " +
            std::to_string(kMaxRefreshTilesPerCycle) +
            "]; a larger budget would make this heal the burst it exists to "
            "prevent";
          return result;
        }
        budget = static_cast<std::size_t>(value);
        touched = true;
      }
    }
    if (!touched) {
      return result;   // nothing of ours in this batch
    }

    subwindow_refresh_interval_s_ = interval;
    subwindow_refresh_tiles_per_cycle_ = budget;
    refresh_tracker_.configure(interval, budget);
    RCLCPP_INFO(get_logger(),
      "Coverage refresh retuned at runtime: interval %.1f s, %zu tile(s) per "
      "cycle", interval, budget);
    return result;
  }

  /// Report what sub-window mode actually saved, NET OF ITS OWN HEAL.
  ///
  /// The point of this line is that an operator uses it to decide whether to
  /// leave the mode on over a constrained link, so it must not flatter the
  /// mode. It previously reported the dirty cycle's patch cells against the
  /// whole tiles those cycles would have sent -- and left out the drain's
  /// whole-tile re-sends entirely, which at a 60 s interval are the DOMINANT
  /// cost. A ratio that omits the larger half of the bill is not a saving.
  ///
  /// Accumulated over a fixed window rather than sampled per cycle: the heal
  /// and the patches arrive on different cadences, so any single cycle is
  /// unrepresentative of both. Reported from whichever of the two paths runs,
  /// so the numbers still arrive once the pings stop and only the heal is left.
  ///
  /// The byte figures are UNCOMPRESSED cell bytes (4 B/cell across depth int16
  /// + two uint8). udp_bridge zlib-compresses every packet, and coverage tiles
  /// compress hard, so the link carries substantially less than this: read the
  /// RATIO, not the rate. For measured on-the-wire bytes, run import_bag
  /// --tile-size-report over a bag of the survey.
  void maybeReportCoverageSaving()
  {
    const double now_s = now().seconds();
    if (saving_report_last_s_ == 0.0) {
      saving_report_last_s_ = now_s;   // start the first window here
      return;
    }
    if (now_s - saving_report_last_s_ < kSavingReportIntervalSeconds) {
      return;
    }
    saving_report_last_s_ = now_s;
    if (report_full_cells_ == 0) {
      report_window_cells_ = 0;
      report_refresh_cells_ = 0;
      return;   // nothing changed this window; there is no ratio to state
    }
    const std::size_t sent = report_window_cells_ + report_refresh_cells_;
    RCLCPP_INFO(get_logger(),
      "Sub-window coverage push: %zu cells sent (%zu patched + %zu re-sent "
      "whole by the heal) against %zu the whole-tile mode would have sent "
      "(%.1f%%), ~%zu B against ~%zu B uncompressed over the last %.0f s",
      sent, report_window_cells_, report_refresh_cells_, report_full_cells_,
      100.0 * static_cast<double>(sent) / static_cast<double>(report_full_cells_),
      sent * 4, report_full_cells_ * 4, kSavingReportIntervalSeconds);
    report_window_cells_ = 0;
    report_full_cells_ = 0;
    report_refresh_cells_ = 0;
  }

  /// Timer callback: heal tiles that have gone quiet still owing a whole send.
  ///
  /// ON A WALL TIMER, NOT THE PING PATH, and that is the whole point.
  /// publishDirtyTiles only ever visits tiles that are still CHANGING, and it
  /// reached this drain only via pingCallback -> publishBounded, which is gated
  /// on ping arrival, on a 5 s ping-stamp interval, and on a TF fix
  /// (publishBounded early-returns on a transform miss). Every one of those
  /// gates fails in exactly the situation the heal exists for: the vessel has
  /// finished a line, the sonar is off, it is in transit, or TF has gapped --
  /// so the tile whose last patch was dropped is the tile that would never be
  /// visited again, and its gap would outlive the survey. Driven from here the
  /// heal is independent of all of it; quantizeTile needs no transform, so a TF
  /// gap cannot stall it either.
  void drainRefreshQueue()
  {
    // The publisher is released in on_cleanup; a tick that races it must not
    // dereference the empty pointer (#164).
    if (!publish_dirty_subwindow_ || !geo_map_sheet_ || !sonar_tile_publisher_) {
      return;
    }
    const rclcpp::Time pub_time = now();
    const builtin_interfaces::msg::Time stamp = pub_time;
    const std::int64_t version = pub_time.nanoseconds();
    // Nothing was published by this callback's own cycle; the exclusion set is
    // only meaningful when the drain shares a cycle with publishDirtyTiles.
    const std::set<gggs::GridIndex> published_this_cycle;
    std::size_t dropped = 0;
    const auto due = refresh_tracker_.dueForRefresh(
      published_this_cycle, pub_time.seconds(),
      [this](const gggs::GridIndex & index) {
        return static_cast<bool>(geo_map_sheet_->gridAt(index));
      },
      &dropped);

    if (dropped > 0) {
      // A tile that left RAM while owing a refresh cannot be quantized here, so
      // its debt is unpayable and would otherwise sit in the set forever. Rare
      // in practice -- a just-patched tile is the WARMEST thing in the sheet and
      // eviction takes the coldest, so a 60s drain empties the debt long before
      // max_resident_tiles newer tiles could displace it. Surfaced rather than
      // silently forgotten: the consumer keeps whatever gap it has, and the
      // durable fix is to serve the refresh from the draft store the way a
      // TileRequest already is (#106).
      RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 30000,
        "%zu coverage tile(s) left RAM still owing a whole-tile refresh; any "
        "sub-window patch lost on them stays missing at the consumer until the "
        "tile is revisited", dropped);
    }

    for (const auto & index : due) {
      auto grid = geo_map_sheet_->gridAt(index);
      if (!grid) {
        continue;
      }
      const auto vt = cube::quantizeTile(*grid, stamp);
      if (!vt) {
        // Nothing displayable, so there is no gap to heal either.
        refresh_tracker_.forget(index);
        continue;
      }
      sonar_tile_publisher_->publish(*vt);
      catalog_builder_.update(index, version);
      refresh_tracker_.notePublished(index, pub_time.seconds(), true);
      // Charged to the sub-window saving report. These are whole tiles the
      // whole-tile mode would NEVER have sent -- it has no heal to pay for --
      // so they are pure additional cost of this mode and belong on the same
      // ledger as the saving they offset.
      report_refresh_cells_ +=
        static_cast<std::size_t>(vt->width) * vt->height;
    }
    RCLCPP_DEBUG(get_logger(),
      "Coverage refresh: re-sent %zu whole tile(s); %zu still owed",
      due.size(), refresh_tracker_.owedCount());

    // The heal latency is a target under load, not a bound (see
    // CoverageRefreshTracker). When the backlog outruns the budget, the
    // operator's coverage can carry gaps older than subwindow_refresh_interval
    // implies -- and the only other signal is the DEBUG line above, which is
    // off in the field. Say it at WARN rather than let a guarantee be inferred
    // that is not being met.
    if (subwindow_refresh_interval_s_ > 0.0 &&
      refresh_tracker_.backlogExceedsBudget(
        subwindow_refresh_interval_s_ / kRefreshDrainIntervalSeconds))
    {
      RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 30000,
        "Coverage refresh is behind: %zu tile(s) owe a whole-tile re-send, "
        "more than the %.0f this budget clears in one %.0f s interval. A "
        "sub-window patch lost on those tiles stays missing longer than the "
        "interval implies. Raise subwindow_refresh_tiles_per_cycle (costs "
        "link bandwidth) or accept the longer heal.",
        refresh_tracker_.owedCount(),
        static_cast<double>(subwindow_refresh_tiles_per_cycle_) *
        (subwindow_refresh_interval_s_ / kRefreshDrainIntervalSeconds),
        subwindow_refresh_interval_s_);
    }

    // Also from here: once the vessel stops pinging, this is the only path
    // still running, and the heal it pays for is precisely what the report
    // exists to expose.
    maybeReportCoverageSaving();
  }

  // Incremental coverage: emit each changed tile as its own GridMap on ~/tiles,
  // then clear the publish-dirty set. Bounds per-message size to one tile and
  // per-cycle cost to the tiles that actually changed.
  void publishDirtyTiles(
    const Eigen::Isometry3d & map_from_earth, GridPublishJob & job, SnapshotCache & snapshots)
  {
    // One publish time stamps every tile this cycle: it is both the tile's
    // version (newest-wins, ADR-0008 D3) and its catalog version, so the two
    // always agree.
    const rclcpp::Time pub_time = now();
    const builtin_interfaces::msg::Time stamp = pub_time;
    const std::int64_t version = pub_time.nanoseconds();

    const std::set<gggs::GridIndex> dirty = geo_map_sheet_->publishDirtyGrids();
    // Sub-window accounting for the operator's enable/disable decision: cells
    // actually put on the wire this cycle against what the whole-tile stream
    // would have sent. Counted, not estimated -- the win depends entirely on
    // track geometry (a diagonal line's bounding box degrades toward the full
    // tile), so a measured ratio from this survey beats any table.
    std::size_t window_cells = 0;
    std::size_t full_cells = 0;
    // What actually reached the wire this cycle -- not the same as `dirty`: a
    // tile can be dirty and still publish nothing (evicted, or no displayable
    // cell). The refresh drain must not treat those as already handled.
    std::set<gggs::GridIndex> published_this_cycle;
    for (const auto & index : dirty) {
      auto grid = geo_map_sheet_->gridAt(index);
      if(!grid) {
        continue;
      }
      // The ~/tiles GridMap is built and sent by runGridPublishJob, from this
      // snapshot. A tile with no finite cell projects to nothing and, as
      // before, is skipped by the quantized push too.
      auto snapshot = snapshots.get(*grid);
      if(!cube::snapshotHasData(*snapshot)) {
        continue;
      }
      job.tiles.insert_or_assign(
        index, GridPublishJob::Tile{snapshot, map_from_earth, sheetStampNs()});

      // Quantized display tile (#78): push the changed tile and register its
      // version in the catalog. Either quantizer returns nullopt when there is
      // nothing to show (an all-empty tile, which the GridMap path already
      // skipped above; or, for a sub-window, a dirty box with no finite depth).
      //
      // This is the ONLY sub-window site. The catalog/TileRequest serve and the
      // from-disk serve stay whole-tile on purpose: they exist to repair a
      // consumer that has diverged, and a patch cannot repair divergence.
      std::optional<marine_interfaces::msg::SonarVisualizationTile> vt;
      // A tile whose last whole send has aged past the refresh interval goes out
      // WHOLE even though it is dirty: that is the heal, and doing it here (in
      // the tile's own dirty cycle) costs one message rather than two.
      const bool refresh_due = publish_dirty_subwindow_ &&
        refresh_tracker_.refreshDue(index, pub_time.seconds());
      if (publish_dirty_subwindow_ && !refresh_due) {
        vt = cube::quantizeTileWindow(*grid, stamp, grid->publishDirtyCells());
      } else {
        vt = cube::quantizeTile(*grid, stamp);
      }
      if (vt) {
        sonar_tile_publisher_->publish(*vt);
        const bool sent_whole = cube::isWholeTileWindow(
          vt->window_col, vt->window_row, vt->window_width, vt->window_height,
          vt->width, vt->height);
        // THE CATALOG VERSION IS BUMPED ONLY ON A WHOLE SEND, so it keeps
        // meaning "at this version you hold the WHOLE tile" rather than "this
        // is when the newest patch went out". Bumping it on a patch breaks
        // both consumers, in opposite directions:
        //
        //  - marine_web_view takes possession only from a whole tile (on
        //    purpose) and re-requests anything whose catalog version exceeds
        //    what it holds. Bumped on a patch, EVERY patched tile is
        //    re-requested in full every catalog round, served immediately and
        //    unthrottled by tileRequestCallback -- more traffic than the
        //    whole-tile stream this sub-window mode exists to replace.
        //  - CAMP takes possession from a patch, so its held version matched
        //    the bumped catalog and it never re-requested at all: a dropped
        //    patch became a permanent invisible hole.
        //
        // Not bumping fixes both. The web view's held version now equals the
        // catalog and it stops asking; CAMP's runs ahead of it and it does not
        // ask either; and if either MISSES a whole-tile refresh, its held
        // version falls behind the catalog and the documented
        // catalog/TileRequest heal fires as SonarVisualizationTile.msg
        // promises. The refresh queue covers what anti-entropy cannot see.
        if (sent_whole) {
          catalog_builder_.update(index, version);
        }
        refresh_tracker_.notePublished(index, pub_time.seconds(), sent_whole);
        published_this_cycle.insert(index);
        window_cells += static_cast<std::size_t>(vt->window_width) * vt->window_height;
        full_cells += static_cast<std::size_t>(vt->width) * vt->height;
      }
    }
    // The quiet-tile drain does NOT run here. It is on refresh_timer_, a WALL
    // timer, because everything on this path is gated on ping arrival and on a
    // TF fix -- and the tiles that need healing most are the ones the vessel
    // has finished with, whose pings have stopped. See drainRefreshQueue.

    if (publish_dirty_subwindow_) {
      report_window_cells_ += window_cells;
      report_full_cells_ += full_cells;
      maybeReportCoverageSaving();
    }
    geo_map_sheet_->clearPublishDirtyGrids();
  }

  // Publish the COMPLETE tile catalog (anti-entropy basis, #78/#230): the
  // consumer converges its cache to exactly this set. generation_time stamps
  // "now" so the consumer's prune gate is well-defined.
  void publishCatalog()
  {
    // Released in on_cleanup (#164): a tick after cleanup has nothing to publish on.
    if (!tile_catalog_publisher_) {
      return;
    }
    const rclcpp::Time gen = now();
    marine_interfaces::msg::TileCatalog msg;
    msg.header.stamp = gen;
    msg.header.frame_id = "gggs";

    // The catalog is the COMPLETE set of SERVABLE tiles: everything in the
    // version registry -- resident grids AND tiles evicted to the draft store
    // (#106; evicted tiles are served from disk via the drain queue). Building
    // from the registry rather than grids() keeps evicted coverage advertised,
    // so the consumer's prune-on-absence (ADR-0008 D4) converges to the full
    // store instead of eroding to the boat's resident window. The registry is
    // seeded from the whole store at startup and bumped on every push, so a
    // tile absent from it has no servable data yet.
    const marine_tiled_raster_store::TileCatalog catalog =
      catalog_builder_.buildCatalog(gen.nanoseconds());
    for (const auto & e : catalog.entries) {
      marine_interfaces::msg::TileCatalogEntry entry;
      entry.index.level = e.index.level();
      entry.index.row = e.index.row();
      entry.index.col = e.index.column();
      entry.version.sec = static_cast<std::int32_t>(e.version / 1000000000LL);
      entry.version.nanosec = static_cast<std::uint32_t>(e.version % 1000000000LL);
      msg.entries.push_back(entry);
    }
    tile_catalog_publisher_->publish(msg);
  }

  // Serve a consumer's TileRequest (#78/#230/#106). Resident tiles are served
  // immediately in full (3-band, via quantizeTile). A requested tile that has
  // been evicted to the draft store is QUEUED for the rate-limited disk-serve
  // drain (drainDiskServeQueue) rather than silently dropped, so a cold or
  // stale consumer can catch up on the whole store, not just the resident
  // window (ADR-0008 D4 completeness; #104 field symptom).
  void tileRequestCallback(const marine_interfaces::msg::TileRequest::SharedPtr msg)
  {
    // Serving publishes on the lifecycle tile publisher, which only emits while
    // ACTIVE; a request that arrives configured-but-inactive would otherwise
    // log-spam an inactive-publisher warning per tile.
    if (get_current_state().id() !=
      lifecycle_msgs::msg::State::PRIMARY_STATE_ACTIVE)
    {
      return;
    }
    // The wire TileIndex cannot construct a gggs::GridIndex directly (the
    // (level,row,col) ctor is private), so requests are matched field-wise
    // against the indices the node already holds: resident grids for the
    // immediate serve, evicted_indices_ for the disk-serve queue. Both sets
    // are boat-local and small (resident <= max_resident_tiles; evicted =
    // this session's overflow), so the linear scans are cheap.
    const auto matches = [](const gggs::GridIndex & idx,
      const marine_interfaces::msg::TileIndex & ti) {
        return idx.level() == ti.level && idx.row() == ti.row &&
               idx.column() == ti.col;
      };
    const rclcpp::Time serve_time = now();
    const builtin_interfaces::msg::Time stamp = serve_time;
    std::size_t served = 0;
    std::size_t queued = 0;
    std::size_t overflow = 0;
    for (const auto & ti : msg->tiles) {
      bool handled = false;
      for (const auto & grid : geo_map_sheet_->grids()) {
        if (grid && matches(grid->index(), ti)) {
          if (auto vt = cube::quantizeTile(*grid, stamp)) {
            sonar_tile_publisher_->publish(*vt);
            // This IS a whole send, freshly quantized from the resident tile,
            // so it discharges the refresh debt exactly as the drain's re-send
            // does. Without this the tracker still believed the tile owed a
            // whole-tile heal and re-sent the same ~183 kB within the interval
            // -- paid on the operator link this whole mode exists to protect,
            // to fix a gap the request had already closed.
            refresh_tracker_.notePublished(
              grid->index(), serve_time.seconds(), true);
            ++served;
          }
          handled = true;
          break;
        }
      }
      if (handled) {
        continue;
      }
      // Not resident: queue evicted tiles for the disk-serve drain, bounded
      // and dedup'd. An index that is neither resident nor evicted has no
      // servable data (never surveyed this store) and is skipped.
      for (const auto & index : evicted_indices_) {
        if (!matches(index, ti)) {
          continue;
        }
        if (!disk_serve_queued_.count(index)) {
          if (disk_serve_queue_.size() >= disk_serve_queue_max_depth_) {
            ++overflow;
          } else {
            disk_serve_queue_.push_back(index);
            disk_serve_queued_.insert(index);
            ++queued;
          }
        }
        break;
      }
    }
    if (overflow > 0) {
      RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 30000,
        "TileRequest: disk-serve queue full (%zu); dropped %zu request(s) -- "
        "the consumer re-requests via the next catalog. Raise "
        "disk_serve_queue_max_depth or drain rate if this persists.",
        disk_serve_queue_max_depth_, overflow);
    }
    if (served + queued < msg->tiles.size()) {
      RCLCPP_DEBUG_THROTTLE(get_logger(), *get_clock(), 5000,
        "TileRequest: served %zu, queued %zu of %zu (the rest have no "
        "servable data or overflowed the disk-serve queue)",
        served, queued, msg->tiles.size());
    }
  }

  // Drain the disk-serve queue (#106): serve up to disk_serve_tiles_per_tick_
  // queued evicted tiles per tick from the draft store, pacing a cold
  // consumer's catch-up onto spare link bandwidth. READ-ONLY by design: each
  // tile is loaded into a SCRATCH store/sheet, quantized, published, and
  // discarded -- deliberately NOT inserted into geo_map_sheet_. Do not merge
  // this with reloadEvictedTile (the revisit path): reloading into the live
  // sheet here would let a bulk catch-up churn the LRU and evict the tiles
  // the survey is actively updating.
  void drainDiskServeQueue()
  {
    if (disk_serve_queue_.empty() || draft_dir_.empty() || !geo_map_sheet_ ||
      !sonar_tile_publisher_)
    {
      return;
    }
    // The per-tick budget counts ATTEMPTS, not published tiles (#106 review
    // r1): pacing on publishes would let a run of empty/absent entries turn
    // one tick into up to queue-depth loadWindow reads, defeating the I/O
    // pacing the budget exists for.
    const builtin_interfaces::msg::Time stamp = now();
    std::size_t attempts = 0;
    while (attempts < disk_serve_tiles_per_tick_ && !disk_serve_queue_.empty()) {
      ++attempts;
      const gggs::GridIndex index = disk_serve_queue_.front();
      disk_serve_queue_.pop_front();
      disk_serve_queued_.erase(index);

      // Became resident again since it was queued (revisit reload): serve the
      // live grid, which is at least as fresh as the on-disk copy.
      if (auto grid = geo_map_sheet_->gridAt(index)) {
        if (auto vt = cube::quantizeTile(*grid, stamp)) {
          sonar_tile_publisher_->publish(*vt);
        }
        continue;
      }
      try {
        marine_bathymetry_store::BathymetryStore scratch =
          marine_bathymetry_store::BathymetryStore::fromCellSize(
          static_cast<float>(cell_size_));
        marine_bathymetry_store::loadWindow(
          scratch, draft_dir_, index.southWestPosition(),
          index.northEastPosition(), nullptr);
        // Best source across Processed union Draft (ADR-0010 D8): serve the fused
        // tile. Processed must win per overlapping cell (the store's query walks
        // `Processed > Draft`), and seeding order alone cannot guarantee that -- two
        // settled 1-sample hypotheses tie-break to the first-seeded in CUBE's
        // chooseHypothesis. Seed Processed FULLY first, then layer Draft with a
        // per-cell filter (primeFromTileSkippingMask with the Processed tile as
        // mask) that skips any cell Processed already covers, so the overlapped cell
        // keeps only the Processed hypothesis.
        const auto & processed =
          scratch.tiles(marine_bathymetry_store::SourceLayer::Processed);
        const auto & draft =
          scratch.tiles(marine_bathymetry_store::SourceLayer::Draft);
        const auto d_it = draft.find(index);
        const auto p_it = processed.find(index);
        if (d_it == draft.end() && p_it == processed.end()) {
          continue;  // absent on disk after all; nothing to serve
        }
        cube::GeoMapSheet scratch_sheet(static_cast<float>(cell_size_));
        if (p_it != processed.end()) {
          cube::primeFromTile(p_it->second, scratch_sheet);
        }
        if (d_it != draft.end()) {
          cube::primeFromTileSkippingMask(
            d_it->second,
            p_it != processed.end() ? &p_it->second : nullptr, scratch_sheet);
        }
        if (auto grid = scratch_sheet.gridAt(index)) {
          if (auto vt = cube::quantizeTile(*grid, stamp)) {
            sonar_tile_publisher_->publish(*vt);
          }
        }
        // scratch store/sheet destroyed here; geo_map_sheet_ untouched.
      } catch (const std::exception & e) {
        RCLCPP_WARN_STREAM_THROTTLE(get_logger(), *get_clock(), 5000,
          "Disk-serve: could not load requested evicted tile: " << e.what() <<
          " (skipping; the consumer re-requests via the next catalog)");
      }
    }
  }

  // LRU eviction (#70, ADR-0001): bound resident RAM losslessly. Persist all
  // pending tiles first so every resident tile is on disk, then drop the coldest
  // beyond budget (reloadable on revisit). Without a draft_dir there is nowhere
  // to persist, so do NOT evict -- leave the data resident and warn (dropping it
  // would be data loss).
  void evictColdTiles()
  {
    if(geo_map_sheet_->residentTileCount() <= max_resident_tiles_) {
      return;
    }
    if(draft_dir_.empty()) {
      RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 30000,
        "Resident tiles (%zu) exceed max_resident_tiles (%zu) but draft_dir is "
        "unset: not evicting (eviction needs persistence to stay lossless). Set "
        "draft_dir to bound RAM.",
        geo_map_sheet_->residentTileCount(), max_resident_tiles_);
      return;
    }
    // Flush every dirty tile so all resident tiles are durably on disk; only then
    // is dropping a cold tile lossless (it can be reloaded on revisit).
    saveDirtyTiles();
    const std::size_t before = geo_map_sheet_->residentTileCount();
    trimResidentToBudget();
    const std::size_t after = geo_map_sheet_->residentTileCount();
    if (after < before) {
      RCLCPP_INFO_STREAM_THROTTLE(get_logger(), *get_clock(), 30000,
        "Evicted " << (before - after) << " cold tile(s) to disk; " << after <<
        " resident (budget " << max_resident_tiles_ << ")");
    }
    // If a save failed, the still-dirty cold tiles are NOT dropped (see
    // trimResidentToBudget) -- RAM stays transiently over budget rather than
    // losing unsaved data. Surface that so a persistent disk failure is visible.
    if (after > max_resident_tiles_) {
      RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 30000,
        "Could not evict to budget this cycle: %zu resident > %zu budget. Cold "
        "tiles with unsaved data are kept to avoid loss; check draft_dir writes.",
        after, max_resident_tiles_);
    }
  }

  // Drop clean, already-persisted cold tiles down to the resident budget,
  // recording them as evicted (a revisit reloads from disk). A cold tile that is
  // STILL in the dirty set (its save did not succeed) is kept resident -- dropping
  // it would lose unsaved soundings, breaking the lossless guarantee (must-fix).
  // Used after the startup prime (every primed tile is clean/on-disk) and by
  // evictColdTiles after its flush.
  void trimResidentToBudget()
  {
    trimToBudget(*geo_map_sheet_, evicted_indices_, &refresh_tracker_);
  }

  // The trim itself, on any sheet / evicted set / refresh tracker, so a session
  // built aside (buildSession) trims its own candidate without touching the live
  // members. @p tracker may be null: a session that has not published anything
  // owes no whole-tile refresh.
  void trimToBudget(
    cube::GeoMapSheet & sheet, std::set<gggs::GridIndex> & evicted,
    cube::CoverageRefreshTracker * tracker)
  {
    const std::set<gggs::GridIndex> still_dirty = sheet.dirtyGrids();
    std::size_t owing = 0;
    for (const auto & index : sheet.coldTiles(max_resident_tiles_)) {
      if (still_dirty.count(index)) {
        continue;  // unsaved -- never drop (would lose data); retry next cycle
      }
      sheet.dropTile(index);
      evicted.insert(index);
      // A tile that leaves RAM can no longer be quantized, so a whole-tile
      // refresh it still owed is unpayable from here. Discharge the record at
      // the moment of eviction rather than leaving it for the drain to reap:
      //
      //  - the drain reaps lazily inside dueForRefresh, whose early return is
      //    taken whole when the heal is disabled (interval 0 or budget 0, both
      //    documented values), so with the heal off the debt set grew for the
      //    life of the sheet -- unbounded by anything, on the long-duration
      //    node whose whole eviction design exists to bound RAM;
      //  - and this is the last moment anything knows the tile existed, so it
      //    is the only place the operator can be TOLD. The consumer keeps
      //    whatever gap it has until the tile is revisited.
      if (tracker != nullptr && tracker->owesRefresh(index)) {
        ++owing;
        tracker->forget(index);
      }
    }
    if (owing > 0) {
      RCLCPP_WARN_THROTTLE(get_logger(), *get_clock(), 30000,
        "%zu coverage tile(s) evicted while still owing a whole-tile refresh; "
        "any sub-window patch lost on them stays missing at the consumer until "
        "the tile is revisited (durable fix: serve the refresh from the draft "
        "store, as a TileRequest already is -- #106)", owing);
    }
  }

  // Thrown by buildSession(): the sheet rejected capture_spacing_scale.
  struct InvalidCaptureSpacingScale : public std::invalid_argument
  {
    using std::invalid_argument::invalid_argument;
  };

  // Thrown by buildSession(): the draft store has a legacy `survey/` layer the
  // ADR-0010 D8 auto-migration refused. Permanent and whole-store; configure
  // fails on it. (The reason has been logged by buildSession().)
  struct LegacyStoreRefused : public std::runtime_error
  {
    using std::runtime_error::runtime_error;
  };

  /// Everything that makes a session "fresh", built entirely aside from the live
  /// members so a failure leaves the running session untouched.
  struct FreshSession
  {
    std::shared_ptr<cube::GeoMapSheet> sheet;
    std::set<gggs::GridIndex> evicted_indices;
    marine_tiled_raster_store::TileCatalogBuilder catalog_builder;
    /// What became of prior_store_dir, for the reset response.
    std::string prior_status;
    /// How many prior tiles (Reference + Chart) primed this sheet's predicted surface.
    /// Zero means the session has no blunder gate from the prior. The reset compares
    /// the running session's count with the rebuild's (see resetSession).
    std::size_t prior_tiles_primed = 0;
    /// Draft-layer tile files that could not be read at prime time. saveDirtyTiles()
    /// never writes these: the sheet holds none of their earlier content, so a save
    /// would erase it (cube_bathymetry#135).
    std::set<std::string> unreadable_draft_tiles;  // file names, e.g. 10_17800_13982.tif
    /// The prime failed in a way that left the on-disk draft layer unaccounted for
    /// (not a per-tile read error): no draft tile may be saved this session.
    bool draft_saves_blocked = false;
  };

  /// Build a fresh sheet from the stored configuration: the same sheet-level
  /// settings as configure (capture-spacing scale and backscatter correction,
  /// the latter from the STORED curve -- the sonar_info subscription survives a
  /// reset and does not redeliver), then the prior-store prime, the draft-store
  /// warm start and catalog seed, and the trim to the resident budget. Reads the
  /// members declared by on_configure and writes none of the session members.
  /// @param prior_must_load  false (configure): a prior store that cannot be loaded
  ///        only warns and the node runs ungated, because a misconfigured prior must
  ///        never take down live perception at start-up. true (the reset service):
  ///        the same failure throws, so the reset fails and the running session, which
  ///        has the blunder gate, is kept rather than replaced by an ungated one.
  /// @throws InvalidCaptureSpacingScale, LegacyStoreRefused (configure maps both
  ///         to FAILURE), or any other std::exception (the reset service maps it
  ///         to success=false).
  FreshSession buildSession(bool prior_must_load = false)
  {
    FreshSession session;
    session.prior_status = prior_store_dir_.empty() ? "unset" : "not loaded";
    session.sheet =
      std::make_shared<cube::GeoMapSheet>(static_cast<float>(cell_size_));
    try {
      session.sheet->setCaptureSpacingScale(static_cast<float>(capture_spacing_scale_));
    } catch (const std::invalid_argument & e) {
      throw InvalidCaptureSpacingScale(e.what());
    }
    // A COPY of the stored curve: configure moved from a local, but moving the
    // member would blank bs_applied_curve_ for the next reset.
    session.sheet->setBackscatterCorrection(
      bs_mode_, bs_applied_curve_.points,
      bs_applied_curve_.tl_removed, bs_applied_curve_.absorption_db_per_m);
    // The per-mode table and its fallback (cube#172) are configuration too;
    // the resolver (SonarInfo history) is a node member and survives a reset.
    session.sheet->setBackscatterTable(bs_table_, bs_fallback_);
    if (build_fault_injector_) {
      build_fault_injector_();
    }

    // Prior-store predicted-surface prime (#91 -- the live half of the
    // chart-gate gap; the offline half is seedNewTile's Chart rung, #119).
    // Seeds CUBE's predicted surface from the prior store's Chart + Reference
    // layers (Chart first, Reference overwrites -- store priority order,
    // exact-survey-level tiles only) so the blunder gate rejects false-deep
    // detections live. Predicted-only (seed_settled=false): the prior gates
    // but never fills -- no survey or co-estimated-backscatter contamination
    // (cube#89; gates-not-fills reaffirmed in ADR-0008).
    //
    // Side-effect (#59): a primed predicted surface also activates LIVE
    // slope-corrected depth via the touchdown interpolation in
    // Grid/GeoGrid::insert -- this parameter is what turns that on afloat.
    //
    // Runs BEFORE the draft warm-start below so an already-surveyed cell ends
    // with its finer draft-derived predicted depth (the draft prime overwrites).
    //
    // Prior-primed tiles are clean and dataless, so this trim (and the draft
    // prime's trim below) may evict them; a revisit re-primes the gate from
    // prior_store_dir in reloadEvictedTile (#118), so eviction costs one
    // windowed disk read on return, never the gate.
    //
    // A lifecycle node WARNS and continues ungated on a missing/bad/empty
    // prior -- a misconfigured prior must never take down live perception.
    if (!prior_store_dir_.empty()) {
      try {
        marine_bathymetry_store::BathymetryStore prior =
          marine_bathymetry_store::BathymetryStore::fromCellSize(
          static_cast<float>(cell_size_));
        marine_bathymetry_store::load(prior, prior_store_dir_);
        const cube::PriorLayerPrimeResult primed =
          cube::primeFromPriorLayers(prior, *session.sheet);
        session.prior_tiles_primed = primed.total();
        if (primed.total() == 0) {
          RCLCPP_WARN(get_logger(),
            "prior_store_dir='%s' primed no tiles (%zu level-mismatched "
            "skipped); predicted surface NOT seeded -- blunder gate and live "
            "slope correction INACTIVE. Check the path and that the store has "
            "reference/ or chart/ tiles at the survey level.",
            prior_store_dir_.c_str(), primed.level_mismatched);
          session.prior_status =
            "primed no tiles (blunder gate and slope correction INACTIVE)";
        } else {
          RCLCPP_INFO(get_logger(),
            "Primed predicted surface from prior store '%s': %zu Reference + "
            "%zu Chart tile(s), %zu level-mismatched skipped. Blunder gate "
            "active (#91); live slope correction active (#59).",
            prior_store_dir_.c_str(), primed.reference_tiles,
            primed.chart_tiles, primed.level_mismatched);
          session.prior_status = "primed " + std::to_string(primed.reference_tiles) +
            " Reference + " + std::to_string(primed.chart_tiles) + " Chart tile(s)";
          // Bound the prime to the resident budget (#70 pattern, same as the
          // draft prime below). Evicted prior-primed tiles get their gate
          // re-primed on revisit (reloadEvictedTile, #118); bounded RAM wins
          // on a long survey. As with the draft prime, the WHOLE store is
          // loaded before this trim, so a very large prior spikes RAM
          // transiently at configure -- point prior_store_dir at a
          // region-scoped store (a windowed prime needs a startup position
          // not available at on_configure; same known limitation).
          trimToBudget(*session.sheet, session.evicted_indices, nullptr);
        }
      } catch (const std::exception & e) {
        if (prior_must_load) {
          throw std::runtime_error(
            "prior_store_dir '" + prior_store_dir_ + "' could not be loaded: " + e.what() +
            " (a reset would run ungated, so none was done)");
        }
        RCLCPP_WARN(get_logger(),
          "Could not load prior store from '%s': %s (continuing ungated).",
          prior_store_dir_.c_str(), e.what());
        session.prior_status = std::string("could not be loaded: ") + e.what() +
          " (continuing ungated)";
      }
    }
    if (!draft_dir_.empty()) {
      // On startup, prime the fresh GeoMapSheet from the persisted draft grid so
      // slope correction warm-starts on previously-surveyed areas and the settled
      // depths round-trip through values() (lossless reload, ADR-0001).
      try {
        marine_bathymetry_store::BathymetryStore store =
          marine_bathymetry_store::BathymetryStore::fromCellSize(
          static_cast<float>(cell_size_));
        // One damaged tile must not cost the store its good tiles, and must never
        // be overwritten by a sheet that never held its contents (#135).
        const std::vector<cube::UnreadableTile> unreadable =
          cube::loadStoreSkippingUnreadable(store, draft_dir_);
        for (const auto & bad : unreadable) {
          RCLCPP_ERROR(get_logger(),
            "Unreadable store tile %s (%s): skipped. It is NOT overwritten while "
            "unreadable; new soundings for it are not saved until it is repaired "
            "or removed.", bad.path.c_str(), bad.reason.c_str());
          if (bad.layer == marine_bathymetry_store::SourceLayer::Draft) {
            session.unreadable_draft_tiles.insert(
              std::filesystem::path(bad.path).filename().string());
          }
        }
        // The live node WRITES the `draft` layer (ADR-0010 D8), but it PRIMES
        // from Processed union Draft. On a boat's first boot after co-land, load()
        // auto-migrates a legacy `survey/` dir to `processed/` (ADR-0010 D8), so
        // priming from draft alone would warm-start from an empty layer and lose
        // both the GeoMapSheet seed and the disk-serve catalog.
        //
        // Processed must WIN per cell where the two layers overlap (it is the
        // authoritative surface; the store's own query walks `Processed > Draft`).
        // Seeding order alone does NOT deliver that: two settled 1-sample
        // hypotheses tie-break in CUBE's chooseHypothesis to the FIRST-seeded, so a
        // Draft-then-Processed prime would report Draft on overlap. Instead seed
        // Processed FULLY first, then layer Draft with a per-cell filter that SKIPS
        // any cell Processed already covers (loadDraftSkippingProcessed) -- the
        // overlapped cell then carries only the Processed hypothesis, deterministic
        // regardless of the tie-break.
        const auto & processed_tiles =
          store.tiles(marine_bathymetry_store::SourceLayer::Processed);
        const auto & draft_tiles =
          store.tiles(marine_bathymetry_store::SourceLayer::Draft);
        if (!processed_tiles.empty() || !draft_tiles.empty()) {
          cube::loadIntoSheet(
            store, marine_bathymetry_store::SourceLayer::Processed, *session.sheet);
          cube::loadDraftSkippingProcessed(store, *session.sheet);
          RCLCPP_INFO(get_logger(),
            "Primed GeoMapSheet from %zu processed + %zu draft tiles under %s",
            processed_tiles.size(), draft_tiles.size(), draft_dir_.c_str());
          // Seed the tile-version registry from ALL persisted tiles BEFORE the
          // trim (#106): the catalog advertises the full on-disk store, so
          // tiles evicted by the trim below stay advertised and disk-servable.
          // (Seeding from grids() AFTER the trim -- the previous order -- lost
          // the just-evicted tiles from the catalog, and the consumer's
          // prune-on-absence deleted valid coverage, ADR-0008 D4.)
          //
          // Seed from BOTH layers (each under its own dir for the mtime) so
          // migrated `processed/` coverage is advertised too; catalog_builder_ is
          // newest-wins per index, so a grid present in both takes the fresher
          // file mtime.
          //
          // Version = the tile FILE's mtime, not now() (#106 review r1):
          // stamping the prime time made every reboot advertise the whole
          // store as fresh, so a warm consumer re-pulled everything over the
          // link. mtime is stable across restarts and bumps only when a tile
          // is re-saved (genuinely newer data); tiles carry no per-cell time
          // raster since uma#248, so the file stamp is the durable version
          // source. A stat failure falls back to now() -- worst case is one
          // redundant refresh of that tile, never loss.
          const std::int64_t fallback_version = now().nanoseconds();
          const auto seed_catalog =
            [&](marine_bathymetry_store::SourceLayer layer, const auto & tiles) {
              const std::string layer_dir = draft_dir_ + "/" +
                marine_bathymetry_store::layerDirName(layer);
              for (const auto & entry : tiles) {
                const auto & tile_index = entry.first;  // tile payload unused here
                std::int64_t version = fallback_version;
                struct stat st;
                const std::string tile_path = layer_dir + "/" +
                  marine_bathymetry_store::tileFilename(tile_index);
                if (::stat(tile_path.c_str(), &st) == 0) {
                  version = static_cast<std::int64_t>(st.st_mtim.tv_sec) *
                    1000000000LL + st.st_mtim.tv_nsec;
                }
                session.catalog_builder.update(tile_index, version);
              }
            };
          seed_catalog(marine_bathymetry_store::SourceLayer::Draft, draft_tiles);
          seed_catalog(
            marine_bathymetry_store::SourceLayer::Processed, processed_tiles);
          // Bound the prime to the resident budget (must-fix): the fused prime
          // loads the WHOLE store, so without this a restart mid-long-survey
          // re-creates the unbounded RAM #70 prevents. Primed tiles are clean and
          // already on disk, so dropping the cold ones is lossless; they reload on
          // revisit. (The transient peak before the trim is now the TWO-layer union:
          // `store` holds BOTH the Processed AND the Draft tiles fully resident, and
          // the sheet holds the fused Processed-over-Draft surface on top of them --
          // higher than a single-layer prime. A windowed prime would bound it but
          // needs a startup position not available at on_configure; tracked as a
          // follow-up.)
          trimToBudget(*session.sheet, session.evicted_indices, nullptr);
        }
      } catch (const std::exception & e) {
        // Explicit decision on an AMBIGUOUS/refused store (ADR-0010 D8), symmetric
        // with the importer's loud abort: if a legacy `survey/` layer dir PERSISTS,
        // load() threw because the auto-migration REFUSED the store (symlinked
        // `survey/`, both `survey/` and `processed/` present, or an uncommittable
        // rename) -- a permanent, whole-store condition, not a transient read glitch.
        // Silently starting empty here would give the boat operator a COLD start
        // (no warm-start seed, no disk-serve catalog) with no signal that the store
        // needs manual attention, and every reboot would repeat it. Fail configure
        // LOUDLY instead so the operator learns the store must be fixed by hand --
        // the same loud failure import_bag raises rather than emitting a near-empty
        // result.
        if (cube::legacySurveyDirPersists(draft_dir_)) {
          RCLCPP_ERROR(get_logger(),
            "Refusing to configure: store '%s' still has a legacy 'survey/' layer "
            "dir after the ADR-0010 D8 auto-migration refused it (it is symlinked, "
            "the store also has a 'processed/' dir, or the rename could not commit): "
            "%s. This is permanent -- starting empty would silently lose warm-start "
            "and the disk-serve catalog. Resolve by hand (replace a symlink with a "
            "real dir, or merge/remove one of 'survey/' and 'processed/') and "
            "re-configure.", draft_dir_.c_str(), e.what());
          throw LegacyStoreRefused(e.what());
        }
        // A missing/empty store dir is normal on a first run; a genuine transient
        // load error must not block configure -- log and continue with an empty sheet.
        RCLCPP_WARN(get_logger(),
          "Could not load existing draft tiles from %s: %s (starting empty)",
          draft_dir_.c_str(), e.what());
        // The sheet holds nothing of what is on disk, and the failure was not a
        // per-tile read error the loader could name, so no tile can be proven safe
        // to overwrite (#135). Only an existing store dir is at risk.
        std::error_code exists_ec;
        if (std::filesystem::exists(draft_dir_, exists_ec) || exists_ec) {
          session.draft_saves_blocked = true;
          RCLCPP_ERROR(get_logger(),
            "Draft saves are DISABLED this session so the unloaded tiles under %s "
            "are not overwritten. Fix the cause above and reconfigure/reset.",
            draft_dir_.c_str());
        }
      }
    }
    return session;
  }

  /// Install a built session and clear the state that describes the previous
  /// sheet's session (#164). The ONE list of that state: on_configure and the
  /// `~/reset` service both end here, so a field added to the session is added
  /// once. The old sheet is destroyed last, after everything else is swapped.
  void adoptSession(FreshSession && fresh)
  {
    // A grid built from the previous sheet must not go out after the swap: the
    // first grid after a reset holds only the new session's cells.
    quiescePublishWorker();
    // Cursor/cache state that describes the PREVIOUS sheet's session. A fresh
    // sheet must not inherit any of it: the publish throttle would suppress the
    // first window, and a cached map<-earth transform or vessel fix would be
    // reused as if it belonged to this session.
    last_grid_publish_time_ = rclcpp::Time();
    have_publish_tf_ = false;
    last_publish_tf_ = geometry_msgs::msg::TransformStamped();
    have_vessel_pos_ = false;
    last_vessel_lat_ = 0.0;
    last_vessel_lon_ = 0.0;
    // The disk-serve queue names tiles of the previous sheet (#106 review r1).
    disk_serve_queue_.clear();
    disk_serve_queued_.clear();
    // The refresh queue describes a SHEET that is being replaced. Carried across
    // it would claim tiles had been sent whole when the new sheet has never sent
    // them at all, suppressing the heal for exactly the tiles a restart is most
    // likely to have left a consumer stale on. clear() keeps the configured
    // interval and budget.
    refresh_tracker_.clear();
    // The saving ledger describes one sheet's traffic too; carried across it
    // would report a ratio over two different configurations.
    saving_report_last_s_ = 0.0;
    report_window_cells_ = 0;
    report_full_cells_ = 0;
    report_refresh_cells_ = 0;
    // Evicted-tile markers and the tile-version registry belong to the sheet: a
    // stale index would trigger a spurious reload (#70 r2) and a stale registry
    // would advertise phantom tiles in the catalog (#78, ADR-0008 D4).
    evicted_indices_ = std::move(fresh.evicted_indices);
    unreadable_draft_tiles_ = std::move(fresh.unreadable_draft_tiles);
    draft_saves_blocked_ = fresh.draft_saves_blocked;
    catalog_builder_ = std::move(fresh.catalog_builder);
    // Last: the swap itself, which destroys the old sheet.
    prior_tiles_primed_ = fresh.prior_tiles_primed;
    geo_map_sheet_ = std::move(fresh.sheet);
  }

  /// `~/reset` (std_srvs/Trigger): start a new live session in RAM; no tile is
  /// written to disk (cube_bathymetry#167). Loading the prior store can rename a
  /// legacy `survey/` layer directory in it to `processed/` (the ADR-0010 D8
  /// one-time migration), exactly as configure does, so "nothing on disk" is not
  /// claimed without that qualification. Refuses while the node was configured
  /// with a draft_dir: saved tiles would reload (ADR-0001), so the sheet would not
  /// be fresh, and dropping the unsaved ones would break "persist before drop".
  /// On-disk session identity belongs to unh_marine_autonomy#391.
  ///
  /// Why the swap needs no mutex: every callback of this node's own entities
  /// (pings, timers, subscriptions, this service) is in the node's default
  /// callback group, which is mutually exclusive, and main() spins a
  /// SingleThreadedExecutor (spinUntilStopped requires one by type). Either fact
  /// alone means no other callback runs while this one swaps the sheet. (The only
  /// other callback groups belong to libraries and run on their own threads: the
  /// tf2_ros::TransformListener's (/tf, /tf_static), and under use_sim_time rclcpp's
  /// clock thread (/clock). They only feed the TF buffer and the clock, which a reset
  /// does not replace; AllCallbacksShareTheDefaultGroup pins what they hold. The
  /// grid publish worker of publish_thread is a plain thread, not a callback group:
  /// it reads only the snapshots a publish cycle handed it and never the sheet, and
  /// adoptSession quiesces it before the swap.) The
  /// cost is that the prime is a whole-store disk read that BLOCKS the executor
  /// for its duration while the node is active (unlike configure): the
  /// best-effort ping subscription drops pings meanwhile once soundings_queue_depth
  /// are queued.
  ///
  /// A reset also refuses when the running session primed prior-store tiles (it has
  /// the blunder gate) and the rebuild primes none: load() does not throw for a prior
  /// directory that is missing, unmounted, empty or of the wrong level, so the check
  /// is on the count. A node whose prior never primed anything is not locked out.
  ///
  /// Not for use underway, for two more reasons. A reset while ACTIVE makes the next
  /// collision-avoidance window hold only the new session's cells, and unknown
  /// cells in the window are NaN, which the costmap treats as lethal under
  /// unsurveyed_is_lethal, around the vessel. And the peak RAM is the old sheet, plus
  /// the whole prior store, plus the new sheet, all at once: with draft_dir empty
  /// (the only case served) the old sheet never evicts, so it is at its largest
  /// exactly when a reset is wanted. The old sheet is not dropped first because a
  /// failed build must leave it intact; a bad_alloc while loading the prior fails
  /// the reset and keeps the old session.
  void resetService(
    const std::shared_ptr<std_srvs::srv::Trigger::Request>,
    std::shared_ptr<std_srvs::srv::Trigger::Response> response)
  {
    // The whole handler is contained, not just the build: the copies, the message
    // concatenation and the logging below run at the documented RAM peak, and an
    // exception that escapes a service callback ends the process. Everything that
    // can throw in resetSession happens before the swap, so success=false here is
    // true: the old session is the running one.
    response->success = false;
    try {
      bool success = false;
      response->message = resetSession(success);
      response->success = success;
    } catch (const std::exception & e) {
      response->success = false;
      setFailureMessage(*response, "failed, the running session is unchanged: ", e.what());
      return;
    } catch (...) {
      response->success = false;
      setFailureMessage(*response,
        "failed with an unknown exception, the running session is unchanged", "");
      return;
    }
    try {
      if (response->success) {
        RCLCPP_INFO(get_logger(), "Reset: %s", response->message.c_str());
      } else {
        RCLCPP_WARN(get_logger(), "Reset refused or failed: %s", response->message.c_str());
      }
    } catch (...) {
      // Logging must not undo a reset that has been done.
    }
  }

  /// Set a failure message without letting a second allocation failure escape the
  /// catch block that calls it.
  static void setFailureMessage(
    std_srvs::srv::Trigger::Response & response, const char * text, const char * detail)
  {
    try {
      response.message = std::string(text) + detail;
    } catch (...) {
      response.message.clear();
    }
  }

  /// The reset itself; returns the response message and sets @p success.
  std::string resetSession(bool & success)
  {
    success = false;
    if (!geo_map_sheet_) {
      return "node is not configured (no sheet to reset)";
    }
    // The configured member, not the writable parameter: it can change between
    // cycles, and it is what on_cleanup flushes against.
    if (!draft_dir_.empty()) {
      return "refused: draft_dir is '" + draft_dir_ + "'; saved tiles would reload, so "
             "the sheet would not be fresh. Point draft_dir at a NEW empty directory and "
             "use the lifecycle walk (reset_cube_nodes.sh --allow-persistence). "
             "Nothing was changed.";
    }
    FreshSession fresh;
    try {
      // A prior that cannot be read fails the reset: replacing a gated session with
      // an ungated one is worse than keeping the old one (configure keeps its
      // warn-and-continue; there is no running session to protect there).
      fresh = buildSession(/*prior_must_load=*/true);
    } catch (const std::exception & e) {
      return std::string("failed, the running session is unchanged: ") + e.what();
    } catch (...) {
      // A non-std throw must not escape a service callback (it would end the
      // process); the assessor's handler contains it the same way.
      return "failed with an unknown exception, the running session is unchanged";
    }
    // A running session that has the prior's blunder gate is not replaced by a rebuild
    // that primed nothing: load() does not throw for a missing, unmounted, empty or
    // all-level-mismatched store, so that case reaches here as a clean build with zero
    // tiles. A node whose prior never primed anything (prior_tiles_primed_ == 0) is
    // not locked out: there is no gate to lose.
    if (prior_tiles_primed_ > 0 && fresh.prior_tiles_primed == 0) {
      return "failed, the running session is unchanged: prior_store_dir '" +
             prior_store_dir_ + "' primed no tiles this time, so a reset would replace "
             "the session that has the blunder gate (it primed " +
             std::to_string(prior_tiles_primed_) + " tile(s)) with one "
             "that has none; check the path and that the store is mounted, or use the "
             "lifecycle walk";
    }
    if (reset_fault_injector_) {
      reset_fault_injector_();
    }
    // The whole message is built BEFORE the swap, so nothing that can throw runs
    // after the old session is gone.
    const bool active = get_current_state().id() ==
      lifecycle_msgs::msg::State::PRIMARY_STATE_ACTIVE;
    std::string message = std::to_string(geo_map_sheet_->residentTileCount()) +
      " tile(s) dropped from RAM; prior_store_dir " + fresh.prior_status +
      "; node is " + (active ? "active" : "inactive: no grid until activated") +
      "; no tile written to disk (loading a prior store renames a legacy survey/ "
      "directory, as configure does)";
    adoptSession(std::move(fresh));
    success = true;
    return message;
  }

  rclcpp::Service<std_srvs::srv::Trigger>::SharedPtr reset_service_;
  /// Test seam: called by buildSession() once the candidate sheet exists, so a
  /// test can make a build fail part way.
  std::function<void()> build_fault_injector_;
  /// Test seam: called by resetSession() after the build and the gate check, before
  /// the swap, outside the build's own try block.
  std::function<void()> reset_fault_injector_;

  // Lat/lon of a frame's origin from earth <- frame (translation = the ECEF
  // position of the origin): the vessel's base_link, or the window frame.
  bool lookupVesselLatLon(const std::string & frame, double & lat, double & lon)
  {
    geometry_msgs::msg::TransformStamped t;
    if(!lookupAtOrLatest("earth", frame, get_clock()->now(), t)) {
      return false;
    }
    gz4d::GeoPointECEF ecef(
      t.transform.translation.x, t.transform.translation.y,
      t.transform.translation.z);
    gz4d::GeoPointLatLongDegrees ll(ecef);
    lat = ll.latitude();
    lon = ll.longitude();
    return true;
  }

  // Resident tiles whose center is within ca_window_radius_m (plus one tile of
  // margin so a tile straddling the boundary is included) of (lat, lon). An
  // equirectangular metric is ample for a few-hundred-metre window.
  std::vector<std::shared_ptr<const cube::GeoGrid>> gridsInCaWindow(
    double lat, double lon)
  {
    std::vector<std::shared_ptr<const cube::GeoGrid>> ret;
    const double tile_span_m =
      geo_map_sheet_->nominalCellSizeMeters() * gggs::GridIndex::cellRowCount();
    const double max_dist = ca_window_radius_m_ + tile_span_m;
    const double m_per_deg = 111320.0;
    const double cos_lat = std::cos(lat * kDegToRad);
    for (const auto & g : geo_map_sheet_->grids()) {
      if(!g) {
        continue;
      }
      const gggs::GridIndex & idx = g->index();
      const double center_lat = 0.5 * (idx.southLatitude() + idx.northLatitude());
      const double center_lon = 0.5 * (idx.westLongitude() + idx.eastLongitude());
      const double dy = (center_lat - lat) * m_per_deg;
      const double dx = (center_lon - lon) * m_per_deg * cos_lat;
      if(std::sqrt(dx * dx + dy * dy) <= max_dist) {
        ret.push_back(g);
      }
    }
    return ret;
  }

  // Lossless revisit reload (#70, ADR-0001): window-load just this previously-
  // evicted tile into a scratch store and reseed its settled cells so
  // accumulation continues from the saved state and the next save is complete.
  //
  // Returns true when the tile is fully restored and the on-disk state is
  // consistent with what a save will write -- the tile was found and reseeded (or
  // genuinely absent, nothing to preserve) AND the prior gate re-prime succeeded.
  // Returns false on a load error -- a survey read error (the file may exist but be
  // transiently unreadable) OR a prior READ error (#118): the caller must then keep
  // the tile evicted and NOT let the partial re-created grid be saved over the
  // intact on-disk surface (review #70 round 2), so a later revisit retries.
  bool reloadEvictedTile(const gggs::GridIndex & index)
  {
    // Re-prime the prior FIRST (#118): a tile whose predicted surface came only
    // from the prior prime returns from eviction with the blunder gate (and #59
    // slope correction) silently OFF -- the survey restore below rebuilds only
    // measured cells. Prior before the survey restore so the finer
    // survey-derived predicted depth overwrites where survey data exists (the
    // same order as on_configure). Runs even without draft persistence:
    // prior-primed tiles are clean and evictable regardless of draft_dir.
    //
    // Single-tile exact-level primes, NOT primeFromPriorLayers over the loaded
    // window -- the window also holds edge-adjacent neighbor tiles, and priming
    // them would lazy-create nodes that inflate the resident count against the
    // very budget doing the evicting. Chart first, Reference overwrites -- the
    // same layered, exact-level-only semantics as the on_configure prime (no
    // cross-level fallback in the live node). On a prior READ error the tile is
    // kept evicted (prior_ok=false, returned below) so a later revisit retries the
    // re-prime instead of silently running ungated for the rest of the session
    // (#118): the read is transient, and a permanently-off blunder gate is exactly
    // the failure this issue closes.
    bool prior_ok = true;
    if (!prior_store_dir_.empty()) {
      try {
        marine_bathymetry_store::BathymetryStore prior_scratch =
          marine_bathymetry_store::BathymetryStore::fromCellSize(
          static_cast<float>(cell_size_));
        const auto psw = index.southWestPosition();
        const auto pne = index.northEastPosition();
        marine_bathymetry_store::loadWindow(
          prior_scratch, prior_store_dir_, psw, pne, nullptr);
        bool primed = false;
        const auto & chart_tiles =
          prior_scratch.tiles(marine_bathymetry_store::SourceLayer::Chart);
        auto chart_it = chart_tiles.find(index);
        if (chart_it != chart_tiles.end()) {
          cube::primeFromTile(chart_it->second, *geo_map_sheet_,
            /*seed_settled=*/false);
          primed = true;
        }
        const auto & ref_tiles =
          prior_scratch.tiles(marine_bathymetry_store::SourceLayer::Reference);
        auto ref_it = ref_tiles.find(index);
        if (ref_it != ref_tiles.end()) {
          cube::primeFromTile(ref_it->second, *geo_map_sheet_,
            /*seed_settled=*/false);
          primed = true;
        }
        if (primed) {
          // Observability (#118): gate re-activation must be visible; throttled
          // so a burst of revisits does not spam the log.
          RCLCPP_INFO_STREAM_THROTTLE(get_logger(), *get_clock(), 30000,
            "Re-primed prior gate (blunder + slope) on revisited tile " << index);
        }
      } catch (const std::exception & e) {
        prior_ok = false;
        // Observability (#118): a failed gate re-activation is operator-actionable,
        // so name the tile and throttle much tighter than the success INFO (30 s)
        // -- distinct failing tiles are far less likely to be collapsed into one
        // suppressed line, and the message states the (now real) retry contract.
        RCLCPP_WARN_STREAM_THROTTLE(get_logger(), *get_clock(), 1000,
          "Could not re-prime prior blunder gate on revisited tile " << index <<
          ": " << e.what() << " (kept evicted and retried on its next revisit; "
          "this batch's soundings on it are dropped to keep the gate correct)");
      }
    }
    if(draft_dir_.empty()) {
      // Prior-only tile (no survey to restore): its consistency IS the prior
      // re-prime, so a failed prior read must keep it evicted for retry (#118).
      return prior_ok;
    }
    try {
      marine_bathymetry_store::BathymetryStore scratch =
        marine_bathymetry_store::BathymetryStore::fromCellSize(
        static_cast<float>(cell_size_));
      const auto sw = index.southWestPosition();
      const auto ne = index.northEastPosition();
      marine_bathymetry_store::loadWindow(scratch, draft_dir_, sw, ne, nullptr);
      // Best source across Processed union Draft (ADR-0010 D8): restore the fused
      // cells. Processed must win per overlapping cell (the store's query walks
      // `Processed > Draft`), and seeding order alone cannot guarantee that -- two
      // settled 1-sample hypotheses tie-break to the first-seeded in CUBE's
      // chooseHypothesis. Seed Processed FULLY first, then layer Draft with a
      // per-cell filter (primeFromTileSkippingMask with the Processed tile as mask)
      // that skips any cell Processed already covers, so the overlapped cell keeps
      // only the Processed hypothesis.
      const auto & processed =
        scratch.tiles(marine_bathymetry_store::SourceLayer::Processed);
      const auto & draft =
        scratch.tiles(marine_bathymetry_store::SourceLayer::Draft);
      const auto p_it = processed.find(index);
      if (p_it != processed.end()) {
        cube::primeFromTile(p_it->second, *geo_map_sheet_);
      }
      if (const auto it = draft.find(index); it != draft.end()) {
        cube::primeFromTileSkippingMask(
          it->second,
          p_it != processed.end() ? &p_it->second : nullptr, *geo_map_sheet_);
      }
      // Stored cells restored, but if the prior read failed keep the tile evicted
      // so the prior gate is retried on the next revisit (#118) -- the caller drops
      // the tile; the intact on-disk surface is untouched.
      return prior_ok;
    } catch (const std::exception & e) {
      RCLCPP_WARN_STREAM_THROTTLE(get_logger(), *get_clock(), 5000,
        "Could not reload evicted tile on revisit: " << e.what() <<
        " (dropping the partial re-created tile to protect the on-disk surface; "
        "will retry on the next revisit)");
      return false;
    }
  }

  // Persist every grid touched since the last save as a marine_bathymetry_store
  // draft tile (via cube::saveTileAtomic -- write beside and rename, #135), then
  // clear the dirty set. Tiles whose on-disk file was unreadable at configure are
  // never written (unreadable_draft_tiles_). A no-op when persistence is disabled or
  // nothing changed.
  //
  // NOTE: geoGridToTile() calls GeoGrid::values(), which flushes the median
  // pre-filter -- the same flush the end-of-session export does, now happening
  // every save_interval. The queue refills from subsequent pings; the published
  // grid already triggers the same flush on every publish, so this adds no new
  // behavior beyond the cadence. (Pinned by the periodic-save test.)
  void saveDirtyTiles()
  {
    if (draft_dir_.empty() || !geo_map_sheet_) {
      return;
    }
    const std::set<gggs::GridIndex> dirty = geo_map_sheet_->dirtyGrids();
    if (dirty.empty()) {
      return;
    }
    if (draft_saves_blocked_) {
      RCLCPP_ERROR_STREAM_THROTTLE(get_logger(), *get_clock(), 30000,
        "Not saving draft tiles: the existing store under " << draft_dir_ <<
        " could not be loaded at configure, so saving would overwrite it.");
      return;
    }

    // Single fused draft grid (unh_marine_autonomy#221): tiles go directly under
    // <draft_dir>/draft/ with no per-day epoch segment. The live node writes the
    // `draft` layer (ADR-0010 D8): a bounded/approximate boat-side product that an
    // off-boat batch-regen later supersedes as the authoritative `processed` layer
    // (Processed > Draft, and each processed write clears the overlapped draft
    // cells). Newest value wins per cell, so successive saves and sessions
    // accumulate into one grid.
    const std::string dir =
      draft_dir_ + "/" +
      marine_bathymetry_store::layerDirName(
      marine_bathymetry_store::SourceLayer::Draft);

    std::size_t written = 0;
    std::size_t refused = 0;
    // Grids that no longer need saving. A refused tile is NOT in it: it stays dirty
    // so trimToBudget() never evicts its unsaved soundings and cleanup refuses
    // rather than discard them (the same contract as a failed write).
    std::set<gggs::GridIndex> done;
    try {
      std::filesystem::create_directories(dir);
      for (const auto & index : dirty) {
        auto grid_ptr = geo_map_sheet_->gridAt(index);
        if (!grid_ptr) {
          done.insert(index);
          continue;
        }
        // BathyCell is 2-band since uma#248 (no per-cell timestamp/source_index);
        // coarse provenance is store-level StoreMetadata (not wired in the live
        // node yet, #21 scope).
        marine_bathymetry_store::BathymetryTile tile =
          cube::geoGridToTile(*grid_ptr);
        if (!tile.dirty()) {
          // No finite cells (all queued/NaN) -- nothing to write. dirty() is the
          // value-raster flag geoGridToTile sets iff it wrote a finite cell
          // (same idiom as mapSheetToTiles).
          done.insert(index);
          continue;
        }
        const std::string name = marine_bathymetry_store::tileFilename(index);
        if (unreadable_draft_tiles_.count(name) != 0) {
          // The operator may have removed the damaged file since configure: with
          // nothing on disk there is nothing to erase, so saving resumes.
          std::error_code gone_ec;
          if (!std::filesystem::exists(dir + "/" + name, gone_ec) && !gone_ec) {
            unreadable_draft_tiles_.erase(name);
          }
        }
        if (unreadable_draft_tiles_.count(name) != 0) {
          // The file on disk holds earlier surveys this session never loaded;
          // writing the sheet over it would erase them (#135). Leave it.
          ++refused;
          RCLCPP_ERROR_STREAM_THROTTLE(get_logger(), *get_clock(), 30000,
            "Not saving draft tile " << name << ": the file on disk is unreadable "
            "and would be overwritten with this session's soundings alone. Its unsaved "
            "soundings are kept in memory. Remove " << dir << "/" << name <<
            " and saving resumes at the next interval (or repair it and "
            "reconfigure/~/reset to reload it).");
          continue;
        }
        // Crash-atomic (write beside, fsync, rename): a kill mid-save leaves the
        // previous tile intact and a concurrent reader never sees a partial one.
        cube::saveTileAtomic(tile, dir + "/" + name);
        done.insert(index);
        ++written;
      }
    } catch (const std::exception & e) {
      // A write failure must not crash the node -- log and keep the dirty set so
      // the next save retries (do NOT clear on failure).
      RCLCPP_ERROR_STREAM_THROTTLE(get_logger(), *get_clock(), 5000,
        "Failed to save draft tiles to " << dir << ": " << e.what() <<
        " (will retry next interval)");
      return;
    }

    geo_map_sheet_->clearDirtyGrids(done);
    RCLCPP_INFO_STREAM_THROTTLE(get_logger(), *get_clock(), 30000,
      "Saved " << written << " draft tile(s) to " << dir <<
      (refused ? " (" + std::to_string(refused) + " refused, unreadable on disk)" : ""));
  }

  // Look up target<-source at the exact stamp; on extrapolation (the requested
  // time is outside the buffered window) fall back to the latest available
  // transform. The map<-sensor chain includes the position-driven `map`
  // transform, which on some platforms updates slower (~1 Hz) than the sonar
  // ping rate (#36), so an exact-stamp lookup routinely extrapolates. Platform
  // pose varies slowly relative to a ping interval, so the latest transform is
  // an acceptable placement -- far better than dropping the ping and silently
  // emptying the grid. Mirrors detections_to_pointcloud (PR #33). Soundings
  // clouds go through lookupForPing instead, which keeps this rule but drops a
  // cloud stamped before the oldest pose sample held in its chain.
  bool lookupAtOrLatest(
    const std::string & target, const std::string & source,
    const rclcpp::Time & stamp, geometry_msgs::msg::TransformStamped & out)
  {
    try {
      out = tf_buffer_->lookupTransform(target, source, stamp);
      return true;
    } catch (const tf2::ExtrapolationException &) {
      try {
        out = tf_buffer_->lookupTransform(target, source, tf2::TimePointZero);
        return true;
      } catch (const tf2::TransformException &) {
        return false;
      }
    } catch (const tf2::TransformException &) {
      return false;
    }
  }

  /// Outcome of the soundings path's transform lookup (lookupForPing).
  enum class PingTransform
  {
    kFound,             ///< `out` holds the transform to place the cloud with
    kOlderThanHistory,  ///< stamped before the oldest sample of an edge: drop it
    kNone,              ///< no transform earth <- frame at all
  };

  /// earth <- @p source for a soundings cloud stamped @p stamp: lookupAtOrLatest's
  /// rule (the exact stamp, else the latest transform), EXCEPT for a cloud stamped
  /// before the oldest sample some dynamic edge of the chain still holds. Placing
  /// such a cloud with the latest transform would put it where the vessel is NOW,
  /// with today's heading, roll and pitch, and those wrong soundings would stay in
  /// the CUBE hypotheses, the draft store and the `grid` window until a reset. It
  /// is dropped and counted instead.
  ///
  /// The decision is per edge, read from tf2 and not from the exception text:
  ///  - The lookup at the stamp walks the chain edge by edge and stops at the
  ///    first edge that cannot serve it; tf2::BackwardExtrapolationException
  ///    means that edge holds two or more samples and the stamp is before its
  ///    oldest one. Dropped.
  ///  - Any other extrapolation failure (forward on some edge, or an edge holding
  ///    one sample: tf2::NoDataForExtrapolationException) falls back to the lookup
  ///    at TimePointZero, which is at the chain's latest common time C, the
  ///    minimum over the dynamic edges of their newest stamps. If C is AFTER the
  ///    stamp, every edge's newest sample is after the stamp, so the edge that
  ///    failed has none at or before it: the stamp is before that edge's oldest
  ///    (or only) sample. Dropped. If C is before the stamp, the stamp is newer
  ///    than the latest common pose (a pose source slower than the sonar, #36)
  ///    and the latest transform is used, as before. A stamp that is backward on
  ///    one edge and forward on another is caught either way: whichever tf2
  ///    meets first, the lookup at C then fails too (C is before that edge's
  ///    oldest sample), and the cloud is not placed.
  ///  - The tf listener fills the buffer from its own thread, so a sample newer
  ///    than the stamp can land between the two lookups: the stamp was forward
  ///    on the first and is interpolable now, yet C is after it. So when the
  ///    first failure was not backward and C is after the stamp, the lookup at
  ///    the stamp is tried once more. Success: that transform, at the cloud's
  ///    own stamp, is used. Backward: the stamp is before an edge's oldest
  ///    sample, dropped. Any other failure (an edge still holding one sample,
  ///    now after the stamp; the buffer cleared meanwhile): the rule above,
  ///    dropped, since C is after the stamp. Only a lookup at the stamp, or the
  ///    latest transform when C is before the stamp, is ever returned as found.
  ///
  /// tf2 cannot tell a sample pruned from the buffer (the node fell behind the
  /// stream, by up to the cache length on a fast edge) from one never received
  /// (a cloud stamped before the first pose sample at start-up). Both are
  /// dropped: in neither case is there a pose for the cloud, and the start-up
  /// loss is at most the clouds queued before the pose source began. A
  /// static-only chain never fails at any stamp (StaticCache), so it is never
  /// dropped. @p behind_s is set to how far the stamp is before the latest
  /// common time when the fallback lookup succeeded (negative: after it), and to
  /// NaN when it did not.
  PingTransform lookupForPing(
    const std::string & source, const rclcpp::Time & stamp,
    geometry_msgs::msg::TransformStamped & out, double & behind_s)
  {
    return decidePingTransform(
      [this, &source, &stamp](bool latest) {
        return latest ?
               tf_buffer_->lookupTransform("earth", source, tf2::TimePointZero) :
               tf_buffer_->lookupTransform("earth", source, stamp);
      },
      stamp, out, behind_s);
  }

  /// lookupForPing's decision, with the lookup passed in so a test can change
  /// the buffer between lookups. @p lookup (false) is earth <- source at
  /// @p stamp, @p lookup (true) the latest transform (tf2::TimePointZero); each
  /// returns the transform or throws tf2::TransformException. @p out is written
  /// only when the result is kFound.
  template<typename Lookup>
  static PingTransform decidePingTransform(
    Lookup && lookup, const rclcpp::Time & stamp,
    geometry_msgs::msg::TransformStamped & out, double & behind_s)
  {
    behind_s = std::numeric_limits<double>::quiet_NaN();
    bool backward = false;
    try {
      out = lookup(false);
      return PingTransform::kFound;
    } catch (const tf2::BackwardExtrapolationException &) {
      backward = true;
    } catch (const tf2::ExtrapolationException &) {
      // Forward or single-sample: decided from the latest common time below.
    } catch (const tf2::TransformException &) {
      return PingTransform::kNone;
    }
    geometry_msgs::msg::TransformStamped latest;
    bool have_latest = true;
    try {
      latest = lookup(true);
    } catch (const tf2::TransformException &) {
      have_latest = false;
    }
    if (have_latest) {
      const std::int64_t behind_ns =
        rclcpp::Time(latest.header.stamp).nanoseconds() - stamp.nanoseconds();
      behind_s = static_cast<double>(behind_ns) * 1e-9;
      if (behind_ns > 0) {
        if (!backward) {
          // A sample newer than the stamp may have arrived since the first
          // lookup (see the doc comment): try the stamp once more.
          try {
            out = lookup(false);
            return PingTransform::kFound;
          } catch (const tf2::TransformException &) {
            // Backward, or still no sample at or before the stamp: dropped.
          }
        }
        backward = true;
      }
    }
    if (backward) {
      return PingTransform::kOlderThanHistory;
    }
    if (!have_latest) {
      return PingTransform::kNone;
    }
    out = latest;
    return PingTransform::kFound;
  }

  static double secondsSince(std::chrono::steady_clock::time_point start)
  {
    return std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
  }

  static std::int64_t systemNowNs()
  {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::system_clock::now().time_since_epoch()).count();
  }

  static std::int64_t steadyNowNs()
  {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
      std::chrono::steady_clock::now().time_since_epoch()).count();
  }

  /// A timer callback that also records how long it held the executor, under
  /// @p phase in the periodic ingest report: every timer runs on the thread that
  /// takes the soundings, so its time is time the soundings queue fills.
  std::function<void()> timedCallback(const char * phase, void (CubeBathymetry::* fn)())
  {
    timer_phases_.insert(phase);
    return [this, phase, fn]() {
             const auto start = std::chrono::steady_clock::now();
             (this->*fn)();
             phase_timings_.add(phase, secondsSince(start));
           };
  }

  /// The soundings subscription's callback: account for the message (receipt
  /// time, publisher sequence number, stamp, age), then ingest it.
  void soundingsCallback(
    const sensor_msgs::msg::PointCloud2::UniquePtr & msg, const rclcpp::MessageInfo & info)
  {
    const auto start = std::chrono::steady_clock::now();
    const bool active =
      get_current_state().id() == lifecycle_msgs::msg::State::PRIMARY_STATE_ACTIVE;
    if (active && msg) {
      const rmw_message_info_t & rmw_info = info.get_rmw_message_info();
      cube::IngestSample sample;
      sample.source = msg->header.frame_id;
      sample.publisher.assign(
        reinterpret_cast<const char *>(rmw_info.publisher_gid.data),
        sizeof(rmw_info.publisher_gid.data));
      sample.sequence = rmw_info.publication_sequence_number;
      sample.stamp_s = rclcpp::Time(msg->header.stamp).seconds();
      sample.now_s = now().seconds();
      sample.received_ns = rmw_info.received_timestamp;
      sample.callback_ns = systemNowNs();
      sample.callback_steady_ns = steadyNowNs();
      ingest_stats_.record(sample);
    }
    pingCallback(msg);
    if (active) {
      ingest_stats_.recordCallbackDuration(secondsSince(start));
    }
  }

  /// Periodic soundings drop/lag report (every ingest_report_interval while
  /// ACTIVE). No line when no cloud arrived in the window and only the timers
  /// of timer_phases_ and the publish worker's phases ran
  /// (cube::ingestWindowIsIdle). What the numbers mean:
  ///  - "missing by publisher seq": EXACT count of clouds a publisher numbered
  ///    that this subscription never took: lost on the wire, or overwritten in
  ///    the best-effort KEEP_LAST queue while the executor was busy. Needs an
  ///    rmw that fills publication_sequence_number (Fast DDS does; "n/a"
  ///    otherwise). It cannot see clouds published before the first one taken.
  ///  - "est. missing by stamp gaps": HEURISTIC, from header stamps against the
  ///    source's recent intervals (cube::IngestStats, re-learned when the
  ///    cadence changes); it also counts a sonar that paused, so it makes
  ///    the line a WARN only for a source without sequence numbers.
  ///  - queue wait: middleware receipt to callback entry, the backlog in time;
  ///    "~N of depth D queued" is that times the arrival rate.
  ///  - the longest gap between callbacks: a stalled executor, or no traffic;
  ///    "executor stalls" counts only the gaps over the threshold whose ending
  ///    message had waited in the queue for most of the gap, or for longer
  ///    than the threshold (IngestStats).
  ///  - "dropped by the node": EXACT count of whole clouds taken and then
  ///    dropped by pingCallback (no transform, older than the tf history,
  ///    unreadable), per source. Per-point drops inside a cloud are not counted
  ///    (their own throttled WARN covers them), nor clouds taken while inactive
  ///    (not recorded at all).
  /// WARN when anything was missing (by sequence; by stamp gaps only without
  /// sequence numbers) or dropped, or the executor stalled, else INFO
  /// (IngestReport::warrants_warning).
  void logIngestReport()
  {
    const cube::IngestReport report = ingest_stats_.take(steadyNowNs());
    auto phases = phase_timings_.takeDurations();
    auto counters = phase_timings_.takeCounters();
    // The worker's phases (publish_thread) follow a cloud of this window or
    // the last; alone they are no traffic either.
    std::set<std::string> quiet_phases = timer_phases_;
    quiet_phases.insert(cube::publishWorkerPhases().begin(), cube::publishWorkerPhases().end());
    if (cube::ingestWindowIsIdle(report, phases, counters, quiet_phases)) {
      // No cloud arrived and only the periodic timers (or the tail of a grid
      // job) ran: an idle node is silent. Their timings for this window are
      // dropped with it.
      return;
    }
    const std::string line =
      cube::formatIngestReport(report, soundings_queue_depth_, phases, counters);
    if (report.warrants_warning()) {
      RCLCPP_WARN(get_logger(), "%s", line.c_str());
    } else {
      RCLCPP_INFO(get_logger(), "%s", line.c_str());
    }
  }

  void pingCallback(const sensor_msgs::msg::PointCloud2::UniquePtr & msg)
  {
    if (get_current_state().id() != lifecycle_msgs::msg::State::PRIMARY_STATE_ACTIVE) {
      return;
    }

    // Migrated to geographic accumulation (#21): look up the EARTH-frame
    // transform (instead of map_frame_) and convert each sounding to lat/lon,
    // mirroring bag_to_geotiff.cpp:553-559. The published grid_map stays in
    // map_frame_ -- publishGrid() projects the GeoMapSheet back at publish time.
    geometry_msgs::msg::TransformStamped transform;
    double behind_s = 0.0;
    const PingTransform found = lookupForPing(
      msg->header.frame_id, rclcpp::Time(msg->header.stamp), transform, behind_s);
    if (found == PingTransform::kNone) {
      RCLCPP_WARN_STREAM_THROTTLE(get_logger(), *get_clock(), 5000,
        "No transform earth <- " << msg->header.frame_id <<
        " (at ping time or latest); dropping ping -- grid will not update");
      ingest_stats_.recordDropped(msg->header.frame_id, cube::IngestDropReason::kNoTransform);
      return;
    }
    if (found == PingTransform::kOlderThanHistory) {
      ++pings_dropped_older_than_tf_history_;
      const double history_s = std::chrono::duration<double>(
        tf_buffer_->getCacheLength()).count();
      std::ostringstream when;
      if (std::isfinite(behind_s)) {
        when << behind_s << " s before the latest transform earth <- " << msg->header.frame_id;
      } else {
        when << "before the oldest pose held for earth <- " << msg->header.frame_id <<
          " (no latest transform either)";
      }
      RCLCPP_WARN_STREAM_THROTTLE(get_logger(), *get_clock(), 5000,
        "Dropping a soundings cloud in " << msg->header.frame_id << " stamped " <<
        when.str() << ": it is older than the oldest sample of a transform in its chain "
        "(the tf buffer keeps " << history_s << " s per transform), so there is no pose "
        "for it and the latest one would misplace it (" << pings_dropped_older_than_tf_history_ <<
        " dropped so far). Causes: the node falling behind the soundings stream; the "
        "sonar host's clock running behind the pose host's (check time sync if every "
        "cloud is dropped); or a cloud that predates the first pose received (start-up).");
      ingest_stats_.recordDropped(
        msg->header.frame_id, cube::IngestDropReason::kOlderThanTfHistory);
      return;
    }

    // PointCloud2 point count is width * height (height > 1 for organized clouds).
    const size_t point_count = static_cast<size_t>(msg->width) * msg->height;
    std::vector<cube::GeoSounding> soundings;
    soundings.reserve(point_count);
    float cloud_frequency = std::nanf("");

    try {
      sensor_msgs::PointCloud2ConstIterator<float> iter_x(*msg, "x");
      sensor_msgs::PointCloud2ConstIterator<float> iter_y(*msg, "y");
      sensor_msgs::PointCloud2ConstIterator<float> iter_z(*msg, "z");
      sensor_msgs::PointCloud2ConstIterator<float> iter_vertical_uncertainty(*msg,
        "vertical_uncertainty");
      sensor_msgs::PointCloud2ConstIterator<float> iter_horizontal_uncertainty(
        *msg, "horizontal_uncertainty");

      // Per-beam backscatter inputs (ADR-0007 D3), both OPTIONAL: intensity has
      // long been emitted by detections_to_pointcloud, beam_angle is newer, so an
      // older recorded /soundings bag may carry neither/either. Absent or NaN is
      // fine -- the estimator's recordBeam() excludes NaN-intensity beams -- so we
      // tolerate a missing field rather than dropping the ping. Optional iterators
      // are advanced inside the loop (before any `continue`) to stay aligned.
      const auto has_field = [&msg](const char * name) {
          for (const auto & f : msg->fields) {
            if (f.name == name) {return true;}
          }
          return false;
        };
      std::optional<sensor_msgs::PointCloud2ConstIterator<float>> iter_intensity;
      std::optional<sensor_msgs::PointCloud2ConstIterator<float>> iter_beam_angle;
      std::optional<sensor_msgs::PointCloud2ConstIterator<float>> iter_frequency;
      if (has_field("intensity")) {iter_intensity.emplace(*msg, "intensity");}
      if (has_field("beam_angle")) {iter_beam_angle.emplace(*msg, "beam_angle");}
      // The ping's frequency (cube#172), the same on every point; absent on a
      // cloud from an older detections_to_pointcloud -> the mode key reads
      // `?kHz`, matches no table entry, and the fallback applies.
      if (has_field("frequency")) {iter_frequency.emplace(*msg, "frequency");}

      size_t dropped = 0;
      for (; (iter_x != iter_x.end()) &&
        (iter_y != iter_y.end()) &&
        (iter_z != iter_z.end()) &&
        (iter_vertical_uncertainty != iter_vertical_uncertainty.end()) &&
        (iter_horizontal_uncertainty != iter_horizontal_uncertainty.end());
        ++iter_x, ++iter_y, ++iter_z,
        ++iter_vertical_uncertainty, ++iter_horizontal_uncertainty)
      {
        const float x = *iter_x, y = *iter_y, z = *iter_z;
        const float vu = *iter_vertical_uncertainty, hu = *iter_horizontal_uncertainty;
        const float intensity = iter_intensity ? **iter_intensity : std::nanf("");
        const float beam_angle = iter_beam_angle ? **iter_beam_angle : std::nanf("");
        if (iter_frequency) {
          if (std::isnan(cloud_frequency) && std::isfinite(**iter_frequency)) {
            cloud_frequency = **iter_frequency;
          }
          ++*iter_frequency;
        }
        if (iter_intensity) {++*iter_intensity;}
        if (iter_beam_angle) {++*iter_beam_angle;}

        // Drop soundings the CUBE estimator can't use. A non-finite position or
        // uncertainty -- or a non-positive vertical / negative horizontal
        // uncertainty (sqrt of which is NaN) -- propagates a NaN variance into
        // the estimator: NaN depth estimate -> the whole cell drops out of the
        // published grid. Skipping here keeps the dropped-count diagnostic
        // honest and matches Grid::insert's guard. (Upstream cause is usually
        // missing attitude/odom TF -- e.g. the simulator before its frame
        // params were set -- which makes detections_to_pointcloud emit NaN.)
        if(!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) ||
          !std::isfinite(vu) || !std::isfinite(hu) || vu <= 0.0f || hu < 0.0f)
        {
          ++dropped;
          continue;
        }

        // Sensor-frame point -> earth (ECEF) -> lat/lon, the same chain
        // bag_to_geotiff / import_bag use for native-GGGS accumulation.
        geometry_msgs::msg::PointStamped point_re_sensor;
        point_re_sensor.point.x = x;
        point_re_sensor.point.y = y;
        point_re_sensor.point.z = z;
        point_re_sensor.header = msg->header;

        geometry_msgs::msg::PointStamped point_ecef;
        tf2::doTransform(point_re_sensor, point_ecef, transform);

        gz4d::GeoPointECEF ecef(
          point_ecef.point.x, point_ecef.point.y, point_ecef.point.z);
        gz4d::GeoPointLatLongDegrees ll(ecef);
        cube::GeoSounding s(ll);
        s.sounding.vertical_error = vu;
        s.sounding.horizontal_error = hu;
        s.sounding.intensity = intensity;    // per-beam backscatter (may be NaN)
        s.sounding.beam_angle = beam_angle;  // incidence rel. nadir (may be NaN)
        // Per-beam slant range for the tier-2 TL correction (cube#87). The
        // /soundings cloud carries the touchdown in the SENSOR frame, so its norm
        // equals the slant range R = twtt*c/2 EXACTLY when the transmit tilt is
        // zero -- which holds for the M3 (flat downward array, tx_angle == 0, the
        // only tier-2-calibrated sonar today). For a tilted-transmit sonar the
        // norm is R*sqrt(1 + sin^2(tx)*sin^2(rx)), a small bounded overestimate;
        // the offline import_bag path uses twtt*c/2 directly, so live/offline
        // match for the M3. Revisit (carry twtt) if a tilted-tx sonar is added.
        s.sounding.slant_range = std::sqrt(x * x + y * y + z * z);
        soundings.push_back(s);
      }

      if(dropped > 0) {
        RCLCPP_WARN_STREAM_THROTTLE(get_logger(), *get_clock(), 5000,
          dropped << " of " << point_count << " soundings dropped (non-finite "
          "or non-positive position/uncertainty) -- check attitude/odom TF "
          "feeding " << msg->header.frame_id);
      }
    } catch (const std::exception & e) {
      // Missing field in the cloud, etc. -- don't let it kill the callback.
      RCLCPP_WARN_STREAM_THROTTLE(get_logger(), *get_clock(), 5000,
        "Could not read soundings cloud: " << e.what());
      ingest_stats_.recordDropped(msg->header.frame_id, cube::IngestDropReason::kUnreadable);
      return;
    }

    prepareCloudBackscatter(
      static_cast<int64_t>(msg->header.stamp.sec) * 1000000000LL +
      static_cast<int64_t>(msg->header.stamp.nanosec), cloud_frequency, soundings);

    auto epoch = std::chrono::time_point<std::chrono::steady_clock>{};
    auto timestamp = epoch + std::chrono::seconds(msg->header.stamp.sec) +
      std::chrono::nanoseconds(msg->header.stamp.nanosec);

    // Lossless revisit reload, BEFORE the add (#118, #70, ADR-0001). Reload any
    // evicted tile this batch is about to touch FIRST -- before addSoundings -- so
    // the batch's beams accrete onto the reloaded/re-primed hypotheses AND the
    // blunder gate (+ #59 slope correction) is already active for the batch's own
    // soundings. Node::insert accepts anything while a cell's predicted_depth_ is
    // NaN, so a false-deep blunder in the FIRST revisit batch of an evicted
    // prior-only tile would otherwise be settled ungated before the reload
    // re-primes it. The offline importer already reloads-before-add
    // (store_import.cpp addBatch); this mirrors it.
    //
    // Key off gridIndicesForSoundings -- the SAME influence-radius-expanded window
    // addSoundings will touch (one-cell floor, #104; spills into a near-seam
    // neighbour tile) -- NOT the sounding centres, so an evicted neighbour reached
    // only by spillover is still reloaded, not clobbered (review #70 round 2). It
    // is the post-add dirty set computed one step early.
    //
    // On a reload error, record the tile and -- AFTER the add -- DROP its partial
    // re-created grid (the on-disk surface is the real data and must not be
    // clobbered) and keep the evicted marker so the next revisit retries; the few
    // new soundings for that tile this cycle are discarded (they re-survey cheaply;
    // disk/gate integrity wins).
    // Also run when only a prior store is configured (#118): without draft
    // persistence a prior-primed (clean) tile can still be evicted, and its
    // revisit must re-prime the gate even though there is no survey to restore.
    std::vector<gggs::GridIndex> reload_failed;
    if((!draft_dir_.empty() || !prior_store_dir_.empty()) &&
      !evicted_indices_.empty())
    {
      for (const auto & idx : geo_map_sheet_->gridIndicesForSoundings(soundings)) {
        if(evicted_indices_.count(idx)) {
          if(reloadEvictedTile(idx)) {
            evicted_indices_.erase(idx);
          } else {
            reload_failed.push_back(idx);
          }
        }
      }
    }

    geo_map_sheet_->addSoundings(soundings, timestamp);

    for (const auto & idx : reload_failed) {
      geo_map_sheet_->dropTile(idx);  // protect the intact on-disk surface
    }

    if(last_grid_publish_time_.nanoseconds() == 0 ||
      rclcpp::Time(msg->header.stamp) - last_grid_publish_time_ >
      rclcpp::Duration::from_seconds(grid_publish_interval_s_))
    {
      const auto publish_start = std::chrono::steady_clock::now();
      publishBounded();
      phase_timings_.add("publish", secondsSince(publish_start));
      // Evict OUTSIDE publishBounded so RAM bounding runs even when a publish-time
      // TF miss makes publishBounded early-return (#70 review): eviction depends
      // only on the draft store, not on any transform.
      const auto evict_start = std::chrono::steady_clock::now();
      evictColdTiles();
      phase_timings_.add("evict", secondsSince(evict_start));
      last_grid_publish_time_ = msg->header.stamp;
    }
  }
};

/// Spin the node until the context shuts down, then flush its unsaved tiles.
///
/// SIGINT/SIGTERM (a terminal Ctrl-C, or `ros2 launch` stopping its nodes) shuts
/// the context down and makes spin() return without any lifecycle transition, so
/// on_shutdown never runs; before this, every normal stop lost what the periodic
/// save had not yet written (#164). The flush runs here, after the executor has
/// stopped, so no callback can touch the sheet at the same time.
///
/// The executor must be single-threaded: spin() then returns only after the
/// callback it is running has finished, which is what keeps the flush from
/// racing a callback. If a callback throws out of spin(), the flush still runs
/// (the executor has stopped by then) before the exception goes on.
///
/// The grid publish worker is stopped first (stopPublishWorker): the signal
/// makes no transition, so without this a waiting job would run on until the
/// node's destructor, after main's rclcpp::shutdown().
inline void spinUntilStopped(
  const std::shared_ptr<CubeBathymetry> & node,
  rclcpp::executors::SingleThreadedExecutor & executor)
{
  executor.add_node(node->get_node_base_interface());
  try {
    executor.spin();
  } catch (...) {
    node->stopPublishWorker();
    node->flushForStop();
    throw;
  }
  node->stopPublishWorker();
  node->flushForStop();
}

#endif  // CUBE_BATHYMETRY_NODE_HPP_
