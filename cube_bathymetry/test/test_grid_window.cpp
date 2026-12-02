// Copyright 2026 Center for Coastal and Ocean Mapping & NOAA-UNH Joint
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


// The `grid` window of cube_bathymetry_node: `window_frame` (a fixed window for a
// node that fuses several vessels' soundings) and `grid_publish_interval`, plus the
// soundings subscription's `soundings_queue_depth`.
//
// The node is driven through its ping callback with clouds in a static sensor
// frame whose earth transform is published on /tf_static, and watched through a
// real `grid` subscriber spun by the same executor. The map frame is a static
// frame at site A with the identity rotation, so a published grid's position is
// the ECEF offset of its data from A: thousands of metres for data at site B
// (3 km east), near zero for data at A.

#include <gtest/gtest.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "geometry_msgs/msg/transform_stamped.hpp"
#include "grid_map_msgs/msg/grid_map.hpp"
#include "lifecycle_msgs/msg/state.hpp"
#include "rclcpp/rclcpp.hpp"
#include "rcutils/logging.h"
#include "rmw/features.h"
#include "sensor_msgs/msg/point_cloud2.hpp"
#include "sensor_msgs/point_cloud2_iterator.hpp"
#include "tf2_ros/static_transform_broadcaster.h"

#include "cube_bathymetry_node.hpp"
#include "cube_bathymetry/ingest_stats.h"
#include "marine_autonomy/gz4d_geo.h"

// Friend of CubeBathymetry (declared in the node header).
struct CubeBathymetryTestAccess
{
  static void deliverPing(CubeBathymetry & n, sensor_msgs::msg::PointCloud2::UniquePtr & msg)
  {
    n.pingCallback(msg);
  }
  static double gridPublishInterval(const CubeBathymetry & n)
  {
    return n.grid_publish_interval_s_;
  }
  static const std::string & windowCentreFrame(const CubeBathymetry & n)
  {
    return n.windowCentreFrame();
  }
  static rclcpp::QoS soundingsQos(const CubeBathymetry & n)
  {
    return n.ping_subscription_->get_actual_qos();
  }
  // Put a (dynamic) transform straight into the node's tf buffer, as its
  // listener would, without DDS timing.
  static void addTransform(
    CubeBathymetry & n, const geometry_msgs::msg::TransformStamped & t,
    bool is_static = false)
  {
    n.tf_buffer_->setTransform(t, "test_grid_window", is_static);
  }
  static std::uint64_t pingsDroppedOlderThanTfHistory(const CubeBathymetry & n)
  {
    return n.pings_dropped_older_than_tf_history_;
  }
  static tf2_ros::Buffer & tfBuffer(CubeBathymetry & n)
  {
    return *n.tf_buffer_;
  }
  // lookupForPing's decision with a test-supplied lookup; "found", "older" or "none".
  template<typename Lookup>
  static std::string decidePingTransform(
    Lookup && lookup, const rclcpp::Time & stamp, geometry_msgs::msg::TransformStamped & out)
  {
    double behind_s = 0.0;
    switch (CubeBathymetry::decidePingTransform(lookup, stamp, out, behind_s)) {
      case CubeBathymetry::PingTransform::kFound: return "found";
      case CubeBathymetry::PingTransform::kOlderThanHistory: return "older";
      case CubeBathymetry::PingTransform::kNone: return "none";
    }
    return "?";
  }
  static cube::IngestReport takeIngestReport(CubeBathymetry & n)
  {
    return n.ingest_stats_.take(CubeBathymetry::steadyNowNs());
  }
  static bool hasPublishWorker(const CubeBathymetry & n)
  {
    return static_cast<bool>(n.publish_worker_);
  }
  static bool publishWorkerIdle(const CubeBathymetry & n)
  {
    return !n.publish_worker_ || n.publish_worker_->idle();
  }
  static std::map<std::string, cube::DurationSummary> takePhases(CubeBathymetry & n)
  {
    return n.phase_timings_.takeDurations();
  }
  static bool reset(CubeBathymetry & n)
  {
    bool ok = false;
    n.resetSession(ok);
    return ok;
  }
  static std::map<std::string, std::size_t> takeCounters(CubeBathymetry & n)
  {
    return n.phase_timings_.takeCounters();
  }
  // Called at the start of every grid publish job, on the thread that runs it.
  static void setPublishJobHook(CubeBathymetry & n, std::function<void(bool, std::size_t)> hook)
  {
    n.publish_job_test_hook_ = std::move(hook);
  }
  // A publish cycle outside pingCallback, whatever the lifecycle state.
  static void publishBounded(CubeBathymetry & n)
  {
    n.publishBounded();
  }
  using GridPublishJob = CubeBathymetry::GridPublishJob;
  static void mergeGridPublishJobs(GridPublishJob & waiting, GridPublishJob && newer)
  {
    CubeBathymetry::mergeGridPublishJobs(waiting, std::move(newer));
  }
};

namespace
{

using lifecycle_msgs::msg::State;

constexpr double kLat = 43.07;
constexpr double kLonA = -70.76;   // site A: the map frame and the window frame
constexpr double kLonB = -70.72;   // site B: 3.3 km east of A
constexpr double kLonC = -70.70;   // site C: where the vessel moves to
constexpr double kDepth = -10.0;   // ellipsoid height of the seabed, m

gz4d::GeoPointECEF ecefAt(double lat, double lon, double height)
{
  return gz4d::GeoPointECEF(gz4d::GeoPointLatLongDegrees(lat, lon, height));
}

// earth -> frame: the frame's origin at (lat, lon, 0), identity rotation.
geometry_msgs::msg::TransformStamped frameAt(const std::string & frame, double lat, double lon)
{
  geometry_msgs::msg::TransformStamped t;
  t.header.frame_id = "earth";
  t.child_frame_id = frame;
  const auto e = ecefAt(lat, lon, 0.0);
  t.transform.translation.x = e.x();
  t.transform.translation.y = e.y();
  t.transform.translation.z = e.z();
  t.transform.rotation.w = 1.0;
  return t;
}

// A survey patch at (lat, lon) in `frame` (whose origin is at (lat, lon, 0)):
// 3 x 3 cell centres repeated 25 times so CUBE settles a hypothesis per cell.
sensor_msgs::msg::PointCloud2::UniquePtr patchCloud(
  const std::string & frame, double lat, double lon, double stamp_s)
{
  auto msg = std::make_unique<sensor_msgs::msg::PointCloud2>();
  msg->header.frame_id = frame;
  msg->header.stamp = rclcpp::Time(static_cast<int64_t>(stamp_s * 1e9), RCL_SYSTEM_TIME);
  sensor_msgs::PointCloud2Modifier modifier(*msg);
  modifier.setPointCloud2Fields(
    5,
    "x", 1, sensor_msgs::msg::PointField::FLOAT32,
    "y", 1, sensor_msgs::msg::PointField::FLOAT32,
    "z", 1, sensor_msgs::msg::PointField::FLOAT32,
    "vertical_uncertainty", 1, sensor_msgs::msg::PointField::FLOAT32,
    "horizontal_uncertainty", 1, sensor_msgs::msg::PointField::FLOAT32);
  modifier.resize(25 * 9);
  sensor_msgs::PointCloud2Iterator<float> ix(*msg, "x"), iy(*msg, "y"), iz(*msg, "z");
  sensor_msgs::PointCloud2Iterator<float> ivu(*msg, "vertical_uncertainty");
  sensor_msgs::PointCloud2Iterator<float> ihu(*msg, "horizontal_uncertainty");
  const auto origin = ecefAt(lat, lon, 0.0);
  for (int rep = 0; rep < 25; ++rep) {
    for (int r = 0; r < 3; ++r) {
      for (int c = 0; c < 3; ++c) {
        const auto p = ecefAt(lat + r * 1.2e-5, lon + c * 1.6e-5, kDepth);
        *ix = static_cast<float>(p.x() - origin.x());
        *iy = static_cast<float>(p.y() - origin.y());
        *iz = static_cast<float>(p.z() - origin.z());
        *ivu = 0.5f;
        *ihu = 0.1f;
        ++ix; ++iy; ++iz; ++ivu; ++ihu;
      }
    }
  }
  msg->height = 1;
  msg->width = 25 * 9;
  msg->is_dense = true;
  return msg;
}

// Where a grid holding data at (lat, lon) is expected: the ECEF offset of that
// point from the map origin (site A), x and y, since the map frame is the earth
// frame translated to A with no rotation.
void expectedXY(double lat, double lon, double & x, double & y)
{
  const auto a = ecefAt(kLat, kLonA, 0.0);
  const auto p = ecefAt(lat, lon, 0.0);
  x = p.x() - a.x();
  y = p.y() - a.y();
}

class GridWindow : public ::testing::Test
{
public:
  static void SetUpTestSuite()
  {
    if (!rclcpp::ok()) {
      rclcpp::init(0, nullptr);
    }
  }
  static void TearDownTestSuite()
  {
    rclcpp::shutdown();
  }

  void SetUp() override
  {
    helper_ = std::make_shared<rclcpp::Node>("grid_window_helper_" + std::to_string(counter()++));
    // By reference: Rolling's broadcaster takes the node's interfaces, which a
    // shared_ptr does not convert to; Jazzy's accepts a node reference as well.
    broadcaster_ = std::make_shared<tf2_ros::StaticTransformBroadcaster>(*helper_);
    grid_sub_ = helper_->create_subscription<grid_map_msgs::msg::GridMap>(
      "/grid", rclcpp::QoS(10).reliable(),
      [this](grid_map_msgs::msg::GridMap::ConstSharedPtr msg) {grids_.push_back(msg);});
    exe_.add_node(helper_);
  }

  void TearDown() override
  {
    if (node_) {
      if (node_->get_current_state().id() == State::PRIMARY_STATE_ACTIVE) {
        node_->deactivate();
      }
      if (node_->get_current_state().id() == State::PRIMARY_STATE_INACTIVE) {
        node_->cleanup();
      }
      exe_.remove_node(node_->get_node_base_interface());
      node_.reset();
    }
    exe_.remove_node(helper_);
  }

  // The TF tree every case needs: sensors at A and B, the vessel at B, the window
  // frame and the map frame at A.
  void publishFrames(double vessel_lon = kLonB)
  {
    std::vector<geometry_msgs::msg::TransformStamped> frames = {
      frameAt("sensor_a", kLat, kLonA),
      frameAt("sensor_b", kLat, kLonB),
      frameAt("base_link", kLat, vessel_lon),
      frameAt("demo_survey", kLat, kLonA),
      frameAt("demo_map", kLat, kLonA),
    };
    for (auto & f : frames) {
      f.header.stamp = helper_->now();
    }
    broadcaster_->sendTransform(frames);
  }

  void startNode(std::vector<rclcpp::Parameter> params)
  {
    params.emplace_back("map_frame", std::string("demo_map"));
    params.emplace_back("cell_size", 1.0);
    node_ = std::make_shared<CubeBathymetry>(
      rclcpp::NodeOptions().parameter_overrides(params));
    exe_.add_node(node_->get_node_base_interface());
    ASSERT_EQ(node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
    ASSERT_EQ(node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
    // Let the listener receive the static frames before the first ping.
    spin(std::chrono::milliseconds(300));
  }

  void spin(std::chrono::milliseconds limit)
  {
    const auto end = std::chrono::steady_clock::now() + limit;
    while (std::chrono::steady_clock::now() < end) {
      exe_.spin_some(std::chrono::milliseconds(10));
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }

  // Deliver a cloud and spin until the grid count grows or 2 s pass.
  void ping(const std::string & frame, double lon, double stamp_s)
  {
    auto cloud = patchCloud(frame, kLat, lon, stamp_s);
    CubeBathymetryTestAccess::deliverPing(*node_, cloud);
    const auto before = grids_.size();
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (std::chrono::steady_clock::now() < end && grids_.size() == before) {
      exe_.spin_some(std::chrono::milliseconds(10));
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  }

  // A dynamic earth -> frame at (kLat, lon), one sample per second from first_s to
  // last_s, put into the node's tf buffer. tf2's default 10 s cache prunes every
  // sample more than 10 s before the newest one.
  void feedDynamicPose(const std::string & frame, double lon, double first_s, double last_s)
  {
    for (double t = first_s; t <= last_s + 1e-6; t += 1.0) {
      auto tf = frameAt(frame, kLat, lon);
      tf.header.stamp = rclcpp::Time(static_cast<int64_t>(t * 1e9), RCL_SYSTEM_TIME);
      CubeBathymetryTestAccess::addTransform(*node_, tf);
    }
  }

  // Deliver a cloud through the ping callback without waiting for a grid.
  void deliver(const std::string & frame, double lon, double stamp_s)
  {
    auto cloud = patchCloud(frame, kLat, lon, stamp_s);
    CubeBathymetryTestAccess::deliverPing(*node_, cloud);
  }

  std::size_t residentTiles() const
  {
    return node_->sheet()->grids().size();
  }

  std::uint64_t droppedOld() const
  {
    return CubeBathymetryTestAccess::pingsDroppedOlderThanTfHistory(*node_);
  }

  // Centre of the latest grid, in the map frame.
  void latestPosition(double & x, double & y) const
  {
    ASSERT_FALSE(grids_.empty());
    x = grids_.back()->info.pose.position.x;
    y = grids_.back()->info.pose.position.y;
  }

  static int & counter()
  {
    static int n = 0;
    return n;
  }

  std::shared_ptr<rclcpp::Node> helper_;
  std::shared_ptr<tf2_ros::StaticTransformBroadcaster> broadcaster_;
  rclcpp::Subscription<grid_map_msgs::msg::GridMap>::SharedPtr grid_sub_;
  std::vector<grid_map_msgs::msg::GridMap::ConstSharedPtr> grids_;
  rclcpp::executors::SingleThreadedExecutor exe_;
  std::shared_ptr<CubeBathymetry> node_;
};

double distance(double x0, double y0, double x1, double y1)
{
  return std::hypot(x1 - x0, y1 - y0);
}

}  // namespace

// Defaults: the window follows base_link. With data at A and B and the vessel at
// B, the published grid holds B's tiles only (A is 3 km away, outside the 200 m
// window plus one tile span).
TEST_F(GridWindow, EmptyWindowFrameKeepsTheVesselCentredWindow)
{
  publishFrames();
  startNode({});
  EXPECT_EQ(CubeBathymetryTestAccess::windowCentreFrame(*node_), "base_link");

  ping("sensor_a", kLonA, 10.0);      // first cloud: publishes (window: B's tiles, none yet)
  ping("sensor_b", kLonB, 20.0);      // beyond the 5 s default interval: publishes
  ASSERT_FALSE(grids_.empty());
  double x = 0.0, y = 0.0, bx = 0.0, by = 0.0;
  latestPosition(x, y);
  expectedXY(kLat, kLonB, bx, by);
  EXPECT_LT(distance(x, y, bx, by), 200.0) << "the grid should sit on the vessel's data at B";
  EXPECT_GT(distance(x, y, 0.0, 0.0), 2000.0) << "A's data must not be in a B-centred window";
}

// window_frame set to a static frame at A: the grid holds A's tiles although the
// vessel is at B, and still does once the vessel has moved to C.
TEST_F(GridWindow, StaticWindowFrameFixesTheWindowAndIgnoresTheVessel)
{
  publishFrames();
  startNode({rclcpp::Parameter("window_frame", std::string("demo_survey"))});
  EXPECT_EQ(CubeBathymetryTestAccess::windowCentreFrame(*node_), "demo_survey");

  ping("sensor_b", kLonB, 10.0);      // B is outside the window: nothing to publish
  const auto before_a = grids_.size();
  ping("sensor_a", kLonA, 20.0);      // publishes A's tiles
  ASSERT_GT(grids_.size(), before_a) << "A's data is in the window: a grid is published";
  // The window and the map origin are both at A, so the position alone would also
  // match an empty grid at (0, 0): the grid must hold A's cells.
  EXPECT_GT(grids_.back()->info.length_x, 0.0);
  EXPECT_GT(grids_.back()->info.length_y, 0.0);
  double x = 0.0, y = 0.0;
  latestPosition(x, y);
  EXPECT_LT(distance(x, y, 0.0, 0.0), 200.0) << "the window is at A whatever the vessel does";

  publishFrames(kLonC);               // the vessel moves to C
  spin(std::chrono::milliseconds(300));
  const auto count = grids_.size();
  ping("sensor_a", kLonA, 30.0);
  ASSERT_GT(grids_.size(), count);
  EXPECT_GT(grids_.back()->info.length_x, 0.0);
  EXPECT_GT(grids_.back()->info.length_y, 0.0);
  latestPosition(x, y);
  EXPECT_LT(distance(x, y, 0.0, 0.0), 200.0) << "a moved vessel must not move the window";
}

// grid_publish_interval throttles by message stamp: two clouds inside the interval
// give one publish, a third past it gives another.
TEST_F(GridWindow, GridPublishIntervalThrottlesByStamp)
{
  publishFrames();
  startNode({rclcpp::Parameter("grid_publish_interval", 0.5)});
  EXPECT_DOUBLE_EQ(CubeBathymetryTestAccess::gridPublishInterval(*node_), 0.5);

  ping("sensor_b", kLonB, 100.0);
  ASSERT_EQ(grids_.size(), 1u) << "the first cloud always publishes";
  ping("sensor_b", kLonB, 100.1);
  EXPECT_EQ(grids_.size(), 1u) << "0.1 s later is inside the interval";
  ping("sensor_b", kLonB, 100.7);
  EXPECT_EQ(grids_.size(), 2u) << "0.7 s after the last publish is past the interval";
  ping("sensor_b", kLonB, 101.1);
  EXPECT_EQ(grids_.size(), 2u) << "0.4 s after the second publish is inside it again";
}

// The default interval is the historical 5 s, and an unusable value falls back to
// it (with the parameter store reporting the value in use).
class GridPublishIntervalFallback : public GridWindow,
  public ::testing::WithParamInterface<double>
{
};

TEST_P(GridPublishIntervalFallback, UnusableIntervalsFallBackToTheDefault)
{
  publishFrames();
  startNode({rclcpp::Parameter("grid_publish_interval", GetParam())});
  EXPECT_DOUBLE_EQ(CubeBathymetryTestAccess::gridPublishInterval(*node_), 5.0);
  EXPECT_DOUBLE_EQ(node_->get_parameter("grid_publish_interval").as_double(), 5.0);
}

INSTANTIATE_TEST_SUITE_P(
  GridWindow, GridPublishIntervalFallback,
  ::testing::Values(
    0.0, -1.0, std::numeric_limits<double>::quiet_NaN(),
    std::numeric_limits<double>::infinity(), 1e300));

TEST_F(GridWindow, DefaultIntervalIsFiveSeconds)
{
  publishFrames();
  startNode({});
  EXPECT_DOUBLE_EQ(CubeBathymetryTestAccess::gridPublishInterval(*node_), 5.0);
}

// soundings_queue_depth sets the depth of the soundings subscription (the middleware's
// own view of it, not the parameter), and the subscription stays best effort so it
// still matches detections_to_pointcloud's best-effort writer.
TEST_F(GridWindow, SoundingsQueueDepthIsApplied)
{
  publishFrames();
  startNode({rclcpp::Parameter("soundings_queue_depth", 200)});
  const rclcpp::QoS qos = CubeBathymetryTestAccess::soundingsQos(*node_);
  EXPECT_EQ(qos.depth(), 200u);
  EXPECT_EQ(qos.history(), rclcpp::HistoryPolicy::KeepLast);
  EXPECT_EQ(qos.reliability(), rclcpp::ReliabilityPolicy::BestEffort);
  EXPECT_EQ(qos.durability(), rclcpp::DurabilityPolicy::Volatile);

  // read_only: a runtime set is refused rather than accepted and ignored.
  EXPECT_FALSE(node_->set_parameter(rclcpp::Parameter("soundings_queue_depth", 5)).successful);
}

TEST_F(GridWindow, SoundingsQueueDepthDefaultsTo100)
{
  publishFrames();
  startNode({});
  EXPECT_EQ(CubeBathymetryTestAccess::soundingsQos(*node_).depth(), 100u);
  EXPECT_EQ(node_->get_parameter("soundings_queue_depth").as_int(), 100);
}

// A depth the middleware cannot honour (or a typo with extra zeros) falls back to
// the default rather than failing configure or reserving a huge history.
class SoundingsQueueDepthFallback : public GridWindow,
  public ::testing::WithParamInterface<int64_t>
{
};

TEST_P(SoundingsQueueDepthFallback, UnusableDepthsFallBackToTheDefault)
{
  publishFrames();
  startNode({rclcpp::Parameter("soundings_queue_depth", GetParam())});
  EXPECT_EQ(CubeBathymetryTestAccess::soundingsQos(*node_).depth(), 100u);
}

INSTANTIATE_TEST_SUITE_P(
  GridWindow, SoundingsQueueDepthFallback,
  ::testing::Values(int64_t{0}, int64_t{-1}, int64_t{10001}, int64_t{1000000000}));

// The stale-cloud guard: a cloud whose pose has aged out of the tf buffer is
// dropped and counted, never placed with the latest transform; a cloud inside the
// history is folded in as before.
TEST_F(GridWindow, CloudOlderThanTfHistoryIsDroppedAndCounted)
{
  publishFrames();
  startNode({});
  feedDynamicPose("dyn_vessel", kLonA, 1000.0, 1020.0);  // the buffer keeps 1010 to 1020

  deliver("dyn_vessel", kLonA, 1005.0);  // 15 s before the latest transform: pose pruned
  EXPECT_EQ(droppedOld(), 1u);
  EXPECT_EQ(residentTiles(), 0u) << "a cloud older than the tf history must not be ingested";

  deliver("dyn_vessel", kLonA, 1015.5);  // inside the history: interpolated, as before
  EXPECT_EQ(droppedOld(), 1u);
  EXPECT_GT(residentTiles(), 0u) << "a cloud inside the tf history is ingested";
}

// The latest-transform fallback stays for a stamp newer than the newest pose (a pose
// source slower than the sonar). A start-up cloud stamped before the first pose sample
// ever received has no pose either, however short the buffer still is: dropped.
TEST_F(GridWindow, NewerCloudKeepsTheFallbackAndStartUpCloudIsDropped)
{
  publishFrames();
  startNode({});
  feedDynamicPose("dyn_a", kLonA, 1000.0, 1002.0);  // a short, young buffer
  feedDynamicPose("dyn_b", kLonB, 1000.0, 1002.0);

  deliver("dyn_a", kLonA, 999.0);   // 3 s before the latest pose, before the first one
  EXPECT_EQ(residentTiles(), 0u) << "a cloud before the first pose is not placed";
  EXPECT_EQ(droppedOld(), 1u);

  deliver("dyn_b", kLonB, 1005.0);  // 3 s after the newest pose
  EXPECT_GT(residentTiles(), 0u) << "a newer cloud keeps the latest-transform fallback";
  EXPECT_EQ(droppedOld(), 1u);
}

// Start-up with a single pose sample (tf2 reports NoDataForExtrapolation, not
// backward or forward, for any other stamp): a cloud before it is dropped, one after
// it keeps the fallback.
TEST_F(GridWindow, SinglePoseSampleDecidesBySide)
{
  publishFrames();
  startNode({});
  feedDynamicPose("dyn_one", kLonA, 1000.0, 1000.0);

  deliver("dyn_one", kLonA, 999.5);
  EXPECT_EQ(residentTiles(), 0u) << "a cloud before the only pose is not placed";
  EXPECT_EQ(droppedOld(), 1u);

  deliver("dyn_one", kLonA, 1000.5);
  EXPECT_GT(residentTiles(), 0u) << "a cloud after the only pose keeps the fallback";
  EXPECT_EQ(droppedOld(), 1u);
}

// Two dynamic transforms at different histories plus a static sensor mount:
// earth -> dyn_odom lags (newest 1015, holds 1005..1015), dyn_odom -> dyn_base is
// current (newest 1020, holds 1010..1020), dyn_base -> dyn_sonar is static. The
// latest common time is 1015. A cloud at 1007 is inside the lagging transform's
// history and only 8 s before the common time, but its vessel pose (dyn_base) has
// been pruned: it must be dropped, not placed with the pose at 1015. This is also
// the mixed dynamic-vessel / static-sensor chain.
TEST_F(GridWindow, CloudBeforeOneTransformsHistoryIsDroppedInAMixedChain)
{
  publishFrames();
  startNode({});
  auto edge = [](const std::string & parent, const std::string & child, double t_s) {
      geometry_msgs::msg::TransformStamped t;
      t.header.frame_id = parent;
      t.child_frame_id = child;
      t.header.stamp = rclcpp::Time(static_cast<int64_t>(t_s * 1e9), RCL_SYSTEM_TIME);
      t.transform.rotation.w = 1.0;
      return t;
    };
  for (double t = 1000.0; t <= 1015.0 + 1e-6; t += 1.0) {
    auto odom = frameAt("dyn_odom", kLat, kLonA);
    odom.header.stamp = rclcpp::Time(static_cast<int64_t>(t * 1e9), RCL_SYSTEM_TIME);
    CubeBathymetryTestAccess::addTransform(*node_, odom);
  }
  for (double t = 1000.0; t <= 1020.0 + 1e-6; t += 1.0) {
    CubeBathymetryTestAccess::addTransform(*node_, edge("dyn_odom", "dyn_base", t));
  }
  CubeBathymetryTestAccess::addTransform(*node_, edge("dyn_base", "dyn_sonar", 0.0), true);
  // A second static mount, at site B, so a cloud through it lands on tiles the
  // dyn_sonar clouds never touch.
  auto mount_b = edge("dyn_base", "dyn_sonar_b", 0.0);
  const auto a = ecefAt(kLat, kLonA, 0.0);
  const auto b = ecefAt(kLat, kLonB, 0.0);
  mount_b.transform.translation.x = b.x() - a.x();
  mount_b.transform.translation.y = b.y() - a.y();
  mount_b.transform.translation.z = b.z() - a.z();
  CubeBathymetryTestAccess::addTransform(*node_, mount_b, true);

  deliver("dyn_sonar", kLonA, 1007.0);  // before dyn_base's oldest (1010)
  EXPECT_EQ(droppedOld(), 1u);
  EXPECT_EQ(residentTiles(), 0u) << "a cloud whose vessel pose was pruned must not be placed";

  deliver("dyn_sonar", kLonA, 1012.0);  // inside both histories: interpolated
  EXPECT_EQ(droppedOld(), 1u);
  const std::size_t inside = residentTiles();
  EXPECT_GT(inside, 0u) << "a cloud inside every transform's history is ingested";

  deliver("dyn_sonar_b", kLonB, 1018.0);  // after dyn_odom's newest: forward, fallback kept
  EXPECT_EQ(droppedOld(), 1u) << "a newer cloud keeps the latest-transform fallback";
  EXPECT_GT(residentTiles(), inside) << "the newer cloud is ingested, on B's untouched tiles";
}

// The race between lookupForPing's two lookups, replayed deterministically: the
// listener thread can add a pose sample newer than the stamp after the lookup at
// the stamp failed forward and before the latest-transform lookup. The test's lookup
// adds that sample at exactly that point. The cloud is then interpolable, so it is
// found at its own stamp, not dropped as older than the history. The two cases
// after it show the retry does not rescue a cloud that has no pose.
TEST_F(GridWindow, PoseArrivingBetweenTheLookupsIsNotMistakenForAnOldCloud)
{
  publishFrames();
  startNode({});
  tf2_ros::Buffer & buffer = CubeBathymetryTestAccess::tfBuffer(*node_);
  auto at = [](double t_s) {
      return rclcpp::Time(static_cast<int64_t>(t_s * 1e9), RCL_SYSTEM_TIME);
    };
  auto addPose = [&](const std::string & frame, double t_s) {
      auto tf = frameAt(frame, kLat, kLonA);
      tf.header.stamp = at(t_s);
      CubeBathymetryTestAccess::addTransform(*node_, tf);
    };
  int calls = 0;
  std::string frame;
  rclcpp::Time stamp;
  std::function<void()> on_first_failure;
  auto lookup = [&](bool latest) -> geometry_msgs::msg::TransformStamped {
      ++calls;
      try {
        return latest ?
               buffer.lookupTransform("earth", frame, tf2::TimePointZero) :
               buffer.lookupTransform("earth", frame, stamp);
      } catch (const tf2::TransformException &) {
        if (calls == 1 && on_first_failure) {
          on_first_failure();
        }
        throw;
      }
    };
  geometry_msgs::msg::TransformStamped out;

  // Poses at 1000..1002, cloud at 1002.5: forward; the 1003 sample lands before
  // the second lookup.
  for (double t = 1000.0; t <= 1002.0 + 1e-6; t += 1.0) {
    addPose("dyn_race", t);
  }
  frame = "dyn_race";
  stamp = at(1002.5);
  on_first_failure = [&]() {addPose("dyn_race", 1003.0);};
  EXPECT_EQ(CubeBathymetryTestAccess::decidePingTransform(lookup, stamp, out), "found");
  EXPECT_EQ(calls, 3) << "stamp (forward), latest (1003), stamp again (interpolated)";
  EXPECT_EQ(rclcpp::Time(out.header.stamp).nanoseconds(), stamp.nanoseconds())
    << "the cloud is placed with the transform at its own stamp, not the latest";

  // Backward on the first lookup (before the oldest of 1000..1003): dropped, no retry.
  calls = 0;
  on_first_failure = nullptr;
  stamp = at(999.0);
  EXPECT_EQ(CubeBathymetryTestAccess::decidePingTransform(lookup, stamp, out), "older");
  EXPECT_EQ(calls, 2);

  // One sample, after the stamp (NoData, not backward): the retry fails the same
  // way and the cloud is dropped.
  calls = 0;
  addPose("dyn_single", 1000.0);
  frame = "dyn_single";
  stamp = at(999.5);
  EXPECT_EQ(CubeBathymetryTestAccess::decidePingTransform(lookup, stamp, out), "older");
  EXPECT_EQ(calls, 3);
}

// A chain of static transforms never extrapolates, so an old stamp is never dropped
// (every other test here stamps its clouds in 1970 against static frames). The mixed
// chain (dynamic vessel, static sensor) is CloudBeforeOneTransformsHistoryIsDropped-
// InAMixedChain.
TEST_F(GridWindow, StaticChainIsNeverDroppedAsOld)
{
  publishFrames();
  startNode({});
  deliver("sensor_a", kLonA, 10.0);
  EXPECT_GT(residentTiles(), 0u);
  EXPECT_EQ(droppedOld(), 0u);
}

// Clouds published on the real `soundings` topic reach the drop/lag accounting with
// their rmw message info: every one counted under its frame_id, none reported
// missing, and (on an rmw that numbers samples, as Fast DDS does) the sequence
// numbers in use.
TEST_F(GridWindow, PublishedSoundingsReachTheIngestStats)
{
  publishFrames();
  startNode({rclcpp::Parameter("soundings_queue_depth", 50)});
  auto pub = helper_->create_publisher<sensor_msgs::msg::PointCloud2>(
    "/soundings", rclcpp::SensorDataQoS());
  // Wait for the match, so no cloud is published before the reader exists.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (pub->get_subscription_count() == 0 && std::chrono::steady_clock::now() < deadline) {
    spin(std::chrono::milliseconds(20));
  }
  ASSERT_GT(pub->get_subscription_count(), 0u);
  CubeBathymetryTestAccess::takeIngestReport(*node_);   // start a clean window

  constexpr int kClouds = 20;
  for (int i = 0; i < kClouds; ++i) {
    auto cloud = patchCloud("sensor_b", kLat, kLonB, 200.0 + 0.1 * i);
    pub->publish(std::move(cloud));
    spin(std::chrono::milliseconds(20));
  }
  spin(std::chrono::milliseconds(300));
  const cube::IngestReport report = CubeBathymetryTestAccess::takeIngestReport(*node_);
  EXPECT_EQ(report.received, static_cast<std::size_t>(kClouds));
  ASSERT_EQ(report.sources.size(), 1u);
  EXPECT_EQ(report.sources[0].source, "sensor_b");
  EXPECT_EQ(report.sources[0].received, static_cast<std::size_t>(kClouds));
  EXPECT_EQ(report.sequence_missing(), 0u);
  EXPECT_EQ(report.sources[0].stamp_gaps, 0u);
  EXPECT_EQ(report.queue_wait.count, static_cast<std::size_t>(kClouds))
    << "the middleware should give a receipt time for every cloud";
  RecordProperty("rmw_has_publication_sequence",
    rmw_feature_supported(RMW_FEATURE_MESSAGE_INFO_PUBLICATION_SEQUENCE_NUMBER) ? 1 : 0);
  RecordProperty("report", cube::formatIngestReport(report, 50, {}, {}));
  if (rmw_feature_supported(RMW_FEATURE_MESSAGE_INFO_PUBLICATION_SEQUENCE_NUMBER)) {
    EXPECT_TRUE(report.sources[0].has_sequence);
  }
}

// A cloud the node takes and then drops whole is in the report as received AND
// dropped, under its reason, never as missing: one older than the tf history (the
// stale-cloud guard), one with no transform at all, one that cannot be read. A
// cloud inside the history is ingested and not dropped. The line is then a WARN.
TEST_F(GridWindow, DroppedCloudsShowInTheIngestReport)
{
  publishFrames();
  startNode({});
  feedDynamicPose("dyn_vessel", kLonA, 1000.0, 1020.0);  // the buffer keeps 1010 to 1020
  auto pub = helper_->create_publisher<sensor_msgs::msg::PointCloud2>(
    "/soundings", rclcpp::SensorDataQoS());
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (pub->get_subscription_count() == 0 && std::chrono::steady_clock::now() < deadline) {
    spin(std::chrono::milliseconds(20));
  }
  ASSERT_GT(pub->get_subscription_count(), 0u);
  CubeBathymetryTestAccess::takeIngestReport(*node_);   // start a clean window

  pub->publish(patchCloud("dyn_vessel", kLat, kLonA, 1005.0));   // pose pruned: dropped
  spin(std::chrono::milliseconds(50));
  pub->publish(patchCloud("dyn_vessel", kLat, kLonA, 1015.5));   // inside the history
  spin(std::chrono::milliseconds(50));
  pub->publish(patchCloud("nowhere", kLat, kLonA, 1015.5));      // no transform at all
  spin(std::chrono::milliseconds(50));
  auto unreadable = std::make_unique<sensor_msgs::msg::PointCloud2>();
  unreadable->header.frame_id = "sensor_b";
  unreadable->header.stamp = rclcpp::Time(int64_t{1}, RCL_SYSTEM_TIME);
  sensor_msgs::PointCloud2Modifier modifier(*unreadable);
  modifier.setPointCloud2FieldsByString(1, "xyz");   // no uncertainty fields
  modifier.resize(4);
  pub->publish(std::move(unreadable));
  spin(std::chrono::milliseconds(300));

  const cube::IngestReport report = CubeBathymetryTestAccess::takeIngestReport(*node_);
  RecordProperty("report", cube::formatIngestReport(report, 100, {}, {}));
  EXPECT_EQ(report.received, 4u);
  EXPECT_EQ(report.sequence_missing(), 0u) << "a cloud the node took is not missing";
  const auto source = [&report](const std::string & name) {
      for (const auto & s : report.sources) {
        if (s.source == name) {
          return s;
        }
      }
      ADD_FAILURE() << "no source " << name;
      return cube::SourceReport{};
    };
  const cube::SourceReport vessel = source("dyn_vessel");
  EXPECT_EQ(vessel.received, 2u);
  EXPECT_EQ(vessel.dropped_older_than_tf, 1u);
  EXPECT_EQ(vessel.dropped(), 1u) << "the cloud inside the history is not dropped";
  EXPECT_EQ(source("nowhere").received, 1u);
  EXPECT_EQ(source("nowhere").dropped_no_transform, 1u);
  EXPECT_EQ(source("sensor_b").received, 1u);
  EXPECT_EQ(source("sensor_b").dropped_unreadable, 1u);
  EXPECT_EQ(report.dropped(), 3u);
  EXPECT_TRUE(report.warrants_warning());
  EXPECT_EQ(droppedOld(), 1u);
  EXPECT_GT(residentTiles(), 0u);
}

namespace
{

// Bitwise equality of two GridMap messages (NaN == NaN).
::testing::AssertionResult sameGridMessage(
  const grid_map_msgs::msg::GridMap & a, const grid_map_msgs::msg::GridMap & b)
{
  if (a.header != b.header || a.info != b.info || a.layers != b.layers ||
    a.data.size() != b.data.size())
  {
    return ::testing::AssertionFailure() << "header, geometry or layers differ";
  }
  for (std::size_t i = 0; i < a.data.size(); ++i) {
    const auto & x = a.data[i].data;
    const auto & y = b.data[i].data;
    if (x.size() != y.size() ||
      (!x.empty() && std::memcmp(x.data(), y.data(), x.size() * sizeof(float)) != 0))
    {
      return ::testing::AssertionFailure() << "layer " << a.layers[i] << " differs";
    }
  }
  return ::testing::AssertionSuccess();
}

}  // namespace

// The publish split, end to end: the same clouds through a node with the worker
// (the default) and one without (publish_thread false, the old single-threaded
// path) put the same messages on `grid` and `~/tiles`, bit for bit.
class PublishThread : public GridWindow
{
public:
  struct Run
  {
    std::vector<grid_map_msgs::msg::GridMap::ConstSharedPtr> grids;
    std::vector<grid_map_msgs::msg::GridMap::ConstSharedPtr> tiles;
    std::map<std::string, cube::DurationSummary> phases;
  };

  Run runSequence(bool publish_thread)
  {
    grids_.clear();
    Run run;
    auto tiles_sub = helper_->create_subscription<grid_map_msgs::msg::GridMap>(
      "/cube_bathymetry/tiles", rclcpp::QoS(100).best_effort(),
      [&run](grid_map_msgs::msg::GridMap::ConstSharedPtr msg) {run.tiles.push_back(msg);});
    publishFrames();
    startNode({rclcpp::Parameter("publish_thread", publish_thread),
        rclcpp::Parameter("grid_publish_interval", 0.5)});
    EXPECT_EQ(CubeBathymetryTestAccess::hasPublishWorker(*node_), publish_thread);
    double stamp = 50.0;
    for (int i = 0; i < 6; ++i) {
      ping("sensor_b", kLonB, stamp);
      waitForWorkerIdle();
      stamp += 0.6;
      ping("sensor_a", kLonA, stamp);
      waitForWorkerIdle();
      stamp += 0.6;
    }
    spin(std::chrono::milliseconds(500));
    run.grids = grids_;
    run.phases = CubeBathymetryTestAccess::takePhases(*node_);
    EXPECT_EQ(node_->deactivate().id(), State::PRIMARY_STATE_INACTIVE);
    EXPECT_TRUE(CubeBathymetryTestAccess::publishWorkerIdle(*node_));
    EXPECT_EQ(node_->cleanup().id(), State::PRIMARY_STATE_UNCONFIGURED);
    exe_.remove_node(node_->get_node_base_interface());
    node_.reset();
    return run;
  }

  // ping() returns when the cycle's `grid` arrives, which can come from a job
  // holding only the `grid` part while the cycle's ~/tiles part still waits. The
  // next cycle's parts would then merge into it and send its tiles in another
  // order than inline, so each cycle is let finish before the next cloud. Spins
  // until the worker is idle or 5 s pass; at once without a worker.
  void waitForWorkerIdle()
  {
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (!CubeBathymetryTestAccess::publishWorkerIdle(*node_) &&
      std::chrono::steady_clock::now() < end)
    {
      exe_.spin_some(std::chrono::milliseconds(10));
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    EXPECT_TRUE(CubeBathymetryTestAccess::publishWorkerIdle(*node_))
      << "the publish worker did not finish the cycle";
  }
};

TEST_F(PublishThread, WorkerAndInlinePublishSendTheSameMessages)
{
  const Run threaded = runSequence(true);
  const Run inline_run = runSequence(false);
  ASSERT_EQ(threaded.grids.size(), 12u) << "every cloud past the interval publishes";
  ASSERT_EQ(threaded.grids.size(), inline_run.grids.size());
  for (std::size_t i = 0; i < threaded.grids.size(); ++i) {
    EXPECT_TRUE(sameGridMessage(*threaded.grids[i], *inline_run.grids[i])) << "grid " << i;
  }
  ASSERT_FALSE(threaded.tiles.empty());
  ASSERT_EQ(threaded.tiles.size(), inline_run.tiles.size());
  for (std::size_t i = 0; i < threaded.tiles.size(); ++i) {
    EXPECT_TRUE(sameGridMessage(*threaded.tiles[i], *inline_run.tiles[i])) << "tile " << i;
  }
  // The worker's phases are timed in both modes (inline, they run on the
  // executor), and the snapshot is what the soundings thread pays in both.
  for (const Run * run : {&threaded, &inline_run}) {
    EXPECT_EQ(run->phases.count("snapshot"), 1u);
    EXPECT_EQ(run->phases.count("ca_build_send"), 1u);
    EXPECT_EQ(run->phases.count("coverage_push"), 1u);
  }
  EXPECT_EQ(threaded.phases.count("handoff"), 1u);
  EXPECT_EQ(threaded.phases.count("worker_wait"), 1u);
  EXPECT_EQ(inline_run.phases.count("handoff"), 0u) << "no hand-off without a worker";
}

// publish_thread defaults to true and is read_only.
TEST_F(PublishThread, DefaultsToTheWorkerAndIsReadOnly)
{
  publishFrames();
  startNode({});
  EXPECT_TRUE(node_->get_parameter("publish_thread").as_bool());
  EXPECT_TRUE(CubeBathymetryTestAccess::hasPublishWorker(*node_));
  EXPECT_FALSE(node_->set_parameter(rclcpp::Parameter("publish_thread", false)).successful);
}

// The split itself. Inline (publish_thread false) the job hook sees every
// dispatch as it is made, so each cycle shows as its `grid` part (no ~/tiles
// tiles) and then its ~/tiles part (no `grid`). A cycle dispatched as one job
// after the coverage push would show as a single job carrying both.
TEST_F(PublishThread, EachCycleDispatchesItsGridThenItsTiles)
{
  publishFrames();
  startNode({rclcpp::Parameter("publish_thread", false),
      rclcpp::Parameter("grid_publish_interval", 0.5)});
  ASSERT_FALSE(CubeBathymetryTestAccess::hasPublishWorker(*node_));
  std::vector<std::pair<bool, std::size_t>> jobs;
  CubeBathymetryTestAccess::setPublishJobHook(*node_,
    [&jobs](bool has_grid, std::size_t tiles) {jobs.emplace_back(has_grid, tiles);});
  double stamp = 50.0;
  for (int i = 0; i < 3; ++i) {
    ping("sensor_b", kLonB, stamp);
    stamp += 0.6;
  }
  CubeBathymetryTestAccess::setPublishJobHook(*node_, nullptr);
  ASSERT_EQ(jobs.size(), 6u) << "each cycle should dispatch two parts";
  for (std::size_t i = 0; i < jobs.size(); i += 2) {
    EXPECT_TRUE(jobs[i].first) << "cycle " << i / 2 << ": the first part carries the grid";
    EXPECT_EQ(jobs[i].second, 0u) << "cycle " << i / 2 << ": the grid part carries no tiles";
    EXPECT_FALSE(jobs[i + 1].first) << "cycle " << i / 2 << ": the tiles part carries no grid";
    EXPECT_GT(jobs[i + 1].second, 0u) << "cycle " << i / 2 << ": the tiles part is empty";
  }
}

// The worker's merge on the real job type: a newer part's `grid` replaces the
// waiting one's and a part without a `grid` keeps it; ~/tiles are the newest per
// tile index and none is lost; the wait counts from the oldest cycle that set it.
TEST(PublishJobMerge, NewestGridWinsAndTilesAreNewestPerIndex)
{
  using Job = CubeBathymetryTestAccess::GridPublishJob;
  const gggs::Level level{gggs::Level::fromCellSize(1.0f)};
  const gggs::GridIndex a = level.gridIndex(43.07, -70.76);
  const gggs::GridIndex b = level.gridIndex(43.20, -70.76);
  const gggs::GridIndex c = level.gridIndex(43.30, -70.76);
  const auto snapshot = [](const gggs::GridIndex & index) {
      auto s = std::make_shared<cube::TileValuesSnapshot>();
      s->index = index;
      return std::shared_ptr<const cube::TileValuesSnapshot>(s);
    };
  const auto t0 = std::chrono::steady_clock::now();

  Job waiting;   // cycle 1's `grid` part, still waiting
  waiting.has_ca = true;
  waiting.ca_tiles = {snapshot(a)};
  waiting.ca_stamp_ns = 1;
  waiting.submitted = t0;

  Job tiles1;    // cycle 1's ~/tiles part: no grid, no wait start of its own
  tiles1.tiles[a] = Job::Tile{snapshot(a), Eigen::Isometry3d::Identity(), 1};
  tiles1.tiles[b] = Job::Tile{snapshot(b), Eigen::Isometry3d::Identity(), 1};
  CubeBathymetryTestAccess::mergeGridPublishJobs(waiting, std::move(tiles1));
  EXPECT_TRUE(waiting.has_ca) << "a part without a grid dropped the waiting grid";
  EXPECT_EQ(waiting.ca_stamp_ns, 1);
  EXPECT_EQ(waiting.tiles.size(), 2u);
  EXPECT_EQ(waiting.submitted, t0);

  Job grid2;     // cycle 2's `grid` part
  grid2.has_ca = true;
  const auto window2 = snapshot(c);
  grid2.ca_tiles = {window2};
  grid2.ca_stamp_ns = 2;
  grid2.ca_radius_m = 250.0;
  grid2.submitted = t0 + std::chrono::seconds(1);
  CubeBathymetryTestAccess::mergeGridPublishJobs(waiting, std::move(grid2));
  EXPECT_EQ(waiting.ca_stamp_ns, 2) << "the newest grid wins";
  ASSERT_EQ(waiting.ca_tiles.size(), 1u);
  EXPECT_EQ(waiting.ca_tiles[0], window2);
  EXPECT_EQ(waiting.ca_radius_m, 250.0);
  EXPECT_EQ(waiting.submitted, t0) << "the wait counts from the older cycle";

  Job tiles2;    // cycle 2's ~/tiles part: b changed again, c is new
  const auto b2 = snapshot(b);
  tiles2.tiles[b] = Job::Tile{b2, Eigen::Isometry3d::Identity(), 2};
  tiles2.tiles[c] = Job::Tile{snapshot(c), Eigen::Isometry3d::Identity(), 2};
  CubeBathymetryTestAccess::mergeGridPublishJobs(waiting, std::move(tiles2));
  EXPECT_EQ(waiting.ca_stamp_ns, 2);
  ASSERT_EQ(waiting.tiles.size(), 3u) << "a tile of the older cycle was lost";
  EXPECT_EQ(waiting.tiles.at(a).stamp_ns, 1);
  EXPECT_EQ(waiting.tiles.at(b).stamp_ns, 2) << "the newest state per index wins";
  EXPECT_EQ(waiting.tiles.at(b).snapshot, b2);
  EXPECT_EQ(waiting.tiles.at(c).stamp_ns, 2);

  // A waiting ~/tiles part (its `grid` part already ran) carries no wait start:
  // the next cycle's `grid` part brings its own.
  Job tiles_only;
  tiles_only.tiles[a] = Job::Tile{snapshot(a), Eigen::Isometry3d::Identity(), 3};
  Job grid3;
  grid3.has_ca = true;
  grid3.submitted = t0 + std::chrono::seconds(2);
  CubeBathymetryTestAccess::mergeGridPublishJobs(tiles_only, std::move(grid3));
  EXPECT_TRUE(tiles_only.has_ca);
  EXPECT_EQ(tiles_only.submitted, t0 + std::chrono::seconds(2));
  EXPECT_EQ(tiles_only.tiles.size(), 1u);
}

namespace
{

// Holds every grid publish job at its start until opened, and records the jobs
// that started: whether each carried a `grid`, and how many ~/tiles tiles.
class JobLatch
{
public:
  struct Job
  {
    bool has_grid;
    std::size_t tiles;
  };

  void enter(bool has_grid, std::size_t tiles)
  {
    std::unique_lock<std::mutex> l(m_);
    jobs_.push_back({has_grid, tiles});
    cv_.notify_all();
    cv_.wait(l, [this]() {return open_;});
  }
  void open()
  {
    std::lock_guard<std::mutex> l(m_);
    open_ = true;
    cv_.notify_all();
  }
  void close()
  {
    std::lock_guard<std::mutex> l(m_);
    open_ = false;
  }
  bool waitForJobs(std::size_t n, std::chrono::milliseconds limit = std::chrono::seconds(5))
  {
    std::unique_lock<std::mutex> l(m_);
    return cv_.wait_for(l, limit, [this, n]() {return jobs_.size() >= n;});
  }
  std::vector<Job> jobs()
  {
    std::lock_guard<std::mutex> l(m_);
    return jobs_;
  }

private:
  std::mutex m_;
  std::condition_variable cv_;
  bool open_ = false;
  std::vector<Job> jobs_;
};

// Opens a latch from another thread after a delay, while the test thread is
// blocked in a transition; joined on scope exit. Take the time the transition
// took inside the scope: after it, the join has waited out the delay anyway.
class OpenLater
{
public:
  OpenLater(JobLatch & latch, std::chrono::milliseconds delay)
  : thread_([&latch, delay]() {
        std::this_thread::sleep_for(delay);
        latch.open();
      }) {}
  ~OpenLater() {thread_.join();}

private:
  std::thread thread_;
};

constexpr auto kHold = std::chrono::milliseconds(300);

double elapsedS(std::chrono::steady_clock::time_point t0)
{
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

}  // namespace

// The lifecycle exits with a grid job in flight: one job RUNNING (held at its
// start by a latch that another thread opens after kHold) and a second WAITING,
// with publish_thread set explicitly. Each exit must wait for the running job
// and leave nothing to run or publish after it returns.
class PublishInFlight : public PublishThread
{
public:
  void TearDown() override
  {
    latch_.open();   // never leave the worker held
    PublishThread::TearDown();
  }

  // Start the node with the worker and the latch, then put job 1 running and
  // job 2 waiting.
  void startWithJobsInFlight()
  {
    publishFrames();
    startNode({rclcpp::Parameter("publish_thread", true),
        rclcpp::Parameter("grid_publish_interval", 0.5)});
    ASSERT_TRUE(CubeBathymetryTestAccess::hasPublishWorker(*node_));
    CubeBathymetryTestAccess::setPublishJobHook(*node_,
      [this](bool has_grid, std::size_t tiles) {latch_.enter(has_grid, tiles);});
    deliver("sensor_b", kLonB, 50.0);
    ASSERT_TRUE(latch_.waitForJobs(1)) << "job 1 never started";
    deliver("sensor_b", kLonB, 50.6);
    ASSERT_FALSE(CubeBathymetryTestAccess::publishWorkerIdle(*node_));
    ASSERT_EQ(latch_.jobs().size(), 1u) << "job 2 must be waiting, not running";
    ASSERT_TRUE(latch_.jobs()[0].has_grid);
  }

  // After an exit has returned: no job starts later, and no further grid arrives.
  void expectNothingAfter(std::size_t jobs, std::size_t grids)
  {
    spin(std::chrono::milliseconds(500));
    EXPECT_EQ(latch_.jobs().size(), jobs) << "a job ran after the transition returned";
    EXPECT_LE(grids_.size(), grids);
    const auto settled = grids_.size();
    spin(std::chrono::milliseconds(300));
    EXPECT_EQ(grids_.size(), settled) << "a grid arrived after the transition returned";
  }

  JobLatch latch_;
};

// Deactivate drains the worker: the running job finishes and the waiting one,
// whose ~/tiles tiles were already marked as published, is built and sent
// before the transition returns, while the publishers are still active.
// Nothing is published after it.
TEST_F(PublishInFlight, DeactivateSendsTheWaitingJobBeforeItReturns)
{
  startWithJobsInFlight();
  std::size_t tiles_received = 0;
  auto tiles_sub = helper_->create_subscription<grid_map_msgs::msg::GridMap>(
    "/cube_bathymetry/tiles", rclcpp::QoS(100).best_effort(),
    [&tiles_received](grid_map_msgs::msg::GridMap::ConstSharedPtr) {++tiles_received;});
  spin(std::chrono::milliseconds(200));   // let the tiles subscription match
  CubeBathymetryTestAccess::takeCounters(*node_);
  double waited_s = 0.0;
  const auto start = std::chrono::steady_clock::now();
  {
    OpenLater opener(latch_, kHold);
    EXPECT_EQ(node_->deactivate().id(), State::PRIMARY_STATE_INACTIVE);
    waited_s = elapsedS(start);
  }
  EXPECT_GE(waited_s, 0.25) << "deactivate did not wait for the running job";
  EXPECT_TRUE(CubeBathymetryTestAccess::publishWorkerIdle(*node_));
  const auto jobs = latch_.jobs();
  ASSERT_EQ(jobs.size(), 2u) << "the waiting job was not run before deactivate returned";
  EXPECT_TRUE(jobs[1].has_grid);
  EXPECT_GT(jobs[1].tiles, 0u) << "the waiting job should carry ~/tiles tiles";
  EXPECT_EQ(CubeBathymetryTestAccess::takeCounters(*node_).count("grid_jobs_dropped"), 0u);
  deliver("sensor_b", kLonB, 51.2);   // INACTIVE: not ingested, nothing submitted
  expectNothingAfter(2, 2);
  EXPECT_EQ(grids_.size(), 2u) << "both jobs' grids should have been sent";
  EXPECT_GE(tiles_received, jobs[1].tiles);
}

// Shutdown from ACTIVE goes through on_shutdown only (no on_deactivate): the
// worker is stopped before the publishers are released. It waits for the
// running job and drops the waiting one.
TEST_F(PublishInFlight, ShutdownFromActiveJoinsTheRunningJobAndDropsTheWaitingOne)
{
  startWithJobsInFlight();
  double waited_s = 0.0;
  const auto start = std::chrono::steady_clock::now();
  {
    OpenLater opener(latch_, kHold);
    EXPECT_EQ(node_->shutdown().id(), State::PRIMARY_STATE_FINALIZED);
    waited_s = elapsedS(start);
  }
  EXPECT_GE(waited_s, 0.25) << "shutdown did not wait for the running job";
  EXPECT_FALSE(CubeBathymetryTestAccess::hasPublishWorker(*node_));
  EXPECT_EQ(latch_.jobs().size(), 1u) << "the waiting job ran";
  expectNothingAfter(1, 1);
}

// Cleanup (from INACTIVE) with jobs in flight. The node never submits while
// INACTIVE (pingCallback is gated on ACTIVE and deactivate drains the worker),
// so the jobs are injected: the test checks that releaseConfiguredEntities
// joins the worker before it releases the publishers the jobs hold.
TEST_F(PublishInFlight, CleanupJoinsTheRunningJobAndDropsTheWaitingOne)
{
  startWithJobsInFlight();
  latch_.open();
  ASSERT_EQ(node_->deactivate().id(), State::PRIMARY_STATE_INACTIVE);
  const auto before = latch_.jobs().size();
  latch_.close();
  CubeBathymetryTestAccess::publishBounded(*node_);
  ASSERT_TRUE(latch_.waitForJobs(before + 1));
  CubeBathymetryTestAccess::publishBounded(*node_);
  ASSERT_FALSE(CubeBathymetryTestAccess::publishWorkerIdle(*node_));
  double waited_s = 0.0;
  const auto start = std::chrono::steady_clock::now();
  {
    OpenLater opener(latch_, kHold);
    EXPECT_EQ(node_->cleanup().id(), State::PRIMARY_STATE_UNCONFIGURED);
    waited_s = elapsedS(start);
  }
  EXPECT_GE(waited_s, 0.25) << "cleanup did not wait for the running job";
  EXPECT_FALSE(CubeBathymetryTestAccess::hasPublishWorker(*node_));
  EXPECT_EQ(latch_.jobs().size(), before + 1) << "the waiting job ran";
}

// ~/reset waits for the running job and drops the waiting one, which was built
// from the old sheet: nothing of the old session is published after it.
TEST_F(PublishInFlight, ResetJoinsTheRunningJobAndDropsTheWaitingOne)
{
  startWithJobsInFlight();
  CubeBathymetryTestAccess::takeCounters(*node_);
  double waited_s = 0.0;
  const auto start = std::chrono::steady_clock::now();
  {
    OpenLater opener(latch_, kHold);
    EXPECT_TRUE(CubeBathymetryTestAccess::reset(*node_));
    waited_s = elapsedS(start);
  }
  EXPECT_GE(waited_s, 0.25) << "the reset did not wait for the running job";
  EXPECT_TRUE(CubeBathymetryTestAccess::publishWorkerIdle(*node_));
  EXPECT_EQ(latch_.jobs().size(), 1u) << "the waiting job ran";
  EXPECT_EQ(CubeBathymetryTestAccess::takeCounters(*node_)["grid_jobs_dropped"], 1u);
  expectNothingAfter(1, 1);
}

// Destroying an ACTIVE node: ~CubeBathymetry stops the worker before any member
// the job runner uses is destroyed.
TEST_F(PublishInFlight, DestructionJoinsTheRunningJobAndDropsTheWaitingOne)
{
  startWithJobsInFlight();
  exe_.remove_node(node_->get_node_base_interface());
  double waited_s = 0.0;
  const auto start = std::chrono::steady_clock::now();
  {
    OpenLater opener(latch_, kHold);
    node_.reset();
    waited_s = elapsedS(start);
  }
  EXPECT_GE(waited_s, 0.25) << "destruction did not wait for the running job";
  EXPECT_EQ(latch_.jobs().size(), 1u) << "the waiting job ran";
  expectNothingAfter(1, 1);
}

// SIGINT/SIGTERM shut the context down and spin() returns with no transition.
// spinUntilStopped then stops the worker before it returns: it waits for the
// running job and drops the waiting one, so nothing runs on until the node's
// destructor, after main's rclcpp::shutdown(). The node has a context of its
// own here, so shutting it down leaves the suite's context alone, and its
// frames go straight into its tf buffer.
TEST_F(PublishInFlight, StopBySignalEndsTheWorkerBeforeSpinUntilStoppedReturns)
{
  auto context = std::make_shared<rclcpp::Context>();
  context->init(0, nullptr);
  rclcpp::NodeOptions options;
  options.context(context);
  options.parameter_overrides({
    rclcpp::Parameter("map_frame", std::string("demo_map")),
    rclcpp::Parameter("cell_size", 1.0),
    rclcpp::Parameter("publish_thread", true),
    rclcpp::Parameter("grid_publish_interval", 0.5)});
  auto node = std::make_shared<CubeBathymetry>(options);
  // Declared after node, so destroyed before it: an ASSERT that returns while
  // job 1 is held opens the latch before ~CubeBathymetry joins the worker,
  // instead of hanging there (TearDown would open it only afterwards).
  struct OpenOnExit
  {
    JobLatch & latch;
    ~OpenOnExit() {latch.open();}
  } open_on_exit{latch_};
  ASSERT_EQ(node->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(node->activate().id(), State::PRIMARY_STATE_ACTIVE);
  for (const auto & f : {frameAt("sensor_b", kLat, kLonB), frameAt("base_link", kLat, kLonB),
      frameAt("demo_map", kLat, kLonA)})
  {
    CubeBathymetryTestAccess::addTransform(*node, f, true);
  }
  CubeBathymetryTestAccess::setPublishJobHook(*node,
    [this](bool has_grid, std::size_t tiles) {latch_.enter(has_grid, tiles);});
  auto cloud = patchCloud("sensor_b", kLat, kLonB, 50.0);
  CubeBathymetryTestAccess::deliverPing(*node, cloud);
  ASSERT_TRUE(latch_.waitForJobs(1)) << "job 1 never started";
  cloud = patchCloud("sensor_b", kLat, kLonB, 50.6);
  CubeBathymetryTestAccess::deliverPing(*node, cloud);
  ASSERT_FALSE(CubeBathymetryTestAccess::publishWorkerIdle(*node));

  rclcpp::ExecutorOptions executor_options;
  executor_options.context = context;
  rclcpp::executors::SingleThreadedExecutor executor(executor_options);
  std::atomic<bool> returned{false};
  std::thread spinner([&]() {
      spinUntilStopped(node, executor);
      returned = true;
    });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  double waited_s = 0.0;
  const auto start = std::chrono::steady_clock::now();
  {
    OpenLater opener(latch_, kHold);
    context->shutdown("test: as SIGINT does");
    spinner.join();
    waited_s = elapsedS(start);
  }
  EXPECT_TRUE(returned.load());
  EXPECT_GE(waited_s, 0.25) << "spinUntilStopped did not wait for the running job";
  EXPECT_FALSE(CubeBathymetryTestAccess::hasPublishWorker(*node));
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  EXPECT_EQ(latch_.jobs().size(), 1u) << "the waiting job ran after spinUntilStopped returned";
  node.reset();
  EXPECT_EQ(latch_.jobs().size(), 1u);
}

namespace
{

// Log lines captured through the rcutils output handler (the report test).
std::mutex & capturedMutex()
{
  static std::mutex m;
  return m;
}
std::vector<std::string> & captured()
{
  static std::vector<std::string> lines;
  return lines;
}

void captureHandler(
  const rcutils_log_location_t *, int, const char *, rcutils_time_point_value_t,
  const char * format, va_list * args)
{
  char buf[8192];
  va_list copy;
  va_copy(copy, *args);
  std::vsnprintf(buf, sizeof(buf), format, copy);
  va_end(copy);
  std::lock_guard<std::mutex> l(capturedMutex());
  captured().emplace_back(buf);
}

}  // namespace

// The periodic report: with clouds arriving on `soundings`, the timer logs the
// "Soundings ingest over" line naming the source and the publish phases.
TEST_F(GridWindow, TheIngestReportIsLogged)
{
  publishFrames();
  startNode({rclcpp::Parameter("grid_publish_interval", 0.5),
      rclcpp::Parameter("ingest_report_interval", 0.5)});
  auto pub = helper_->create_publisher<sensor_msgs::msg::PointCloud2>(
    "/soundings", rclcpp::SensorDataQoS());
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (pub->get_subscription_count() == 0 && std::chrono::steady_clock::now() < deadline) {
    spin(std::chrono::milliseconds(20));
  }
  ASSERT_GT(pub->get_subscription_count(), 0u);
  const auto previous = rcutils_logging_get_output_handler();
  rcutils_logging_set_output_handler(captureHandler);
  const double t0 = helper_->now().seconds();
  for (int i = 0; i < 30; ++i) {
    // Current stamps, so the age in the line is the real one.
    auto cloud = patchCloud("sensor_b", kLat, kLonB, t0 + 0.05 * i);
    pub->publish(std::move(cloud));
    spin(std::chrono::milliseconds(50));
  }
  spin(std::chrono::milliseconds(700));
  rcutils_logging_set_output_handler(previous);
  // The soundings-thread phases and the worker's can land in different windows,
  // so they are looked for across all the lines, not in one.
  std::string report;
  bool saw_snapshot = false;
  bool saw_worker = false;
  {
    std::lock_guard<std::mutex> l(capturedMutex());
    for (const auto & line : captured()) {
      if (line.find("Soundings ingest over") == std::string::npos) {
        continue;
      }
      saw_snapshot = saw_snapshot || line.find(" snapshot ") != std::string::npos;
      saw_worker = saw_worker || line.find(" ca_build_send ") != std::string::npos;
      if (line.find("sensor_b:") != std::string::npos &&
        line.find("|| publish:") != std::string::npos)
      {
        report = line;
      }
    }
  }
  ASSERT_FALSE(report.empty()) << "no ingest report with publish phases was logged";
  RecordProperty("report", report);
  std::cout << report << std::endl;
  EXPECT_NE(report.find("missing by publisher seq 0"), std::string::npos) << report;
  EXPECT_TRUE(saw_snapshot) << "no report named the snapshot phase";
  EXPECT_TRUE(saw_worker) << "no report named the worker's ca_build_send phase";
}
