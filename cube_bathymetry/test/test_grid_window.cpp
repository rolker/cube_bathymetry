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

#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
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
  static cube::IngestReport takeIngestReport(CubeBathymetry & n)
  {
    return n.ingest_stats_.take(CubeBathymetry::systemNowNs());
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
    broadcaster_ = std::make_shared<tf2_ros::StaticTransformBroadcaster>(helper_);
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

  ping("sensor_b", kLonB, 10.0);      // publishes; B is outside the window: no cells
  ping("sensor_a", kLonA, 20.0);      // publishes A's tiles
  ASSERT_FALSE(grids_.empty());
  double x = 0.0, y = 0.0;
  latestPosition(x, y);
  EXPECT_LT(distance(x, y, 0.0, 0.0), 200.0) << "the window is at A whatever the vessel does";

  publishFrames(kLonC);               // the vessel moves to C
  spin(std::chrono::milliseconds(300));
  const auto count = grids_.size();
  ping("sensor_a", kLonA, 30.0);
  ASSERT_GT(grids_.size(), count);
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
      stamp += 0.6;
      ping("sensor_a", kLonA, stamp);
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

// A reset waits for the worker: nothing built from the old sheet can follow it.
TEST_F(PublishThread, ResetLeavesTheWorkerIdle)
{
  publishFrames();
  startNode({rclcpp::Parameter("grid_publish_interval", 0.5)});
  ping("sensor_b", kLonB, 70.0);
  ASSERT_TRUE(CubeBathymetryTestAccess::reset(*node_));
  EXPECT_TRUE(CubeBathymetryTestAccess::publishWorkerIdle(*node_));
  const auto count = grids_.size();
  spin(std::chrono::milliseconds(300));
  EXPECT_EQ(grids_.size(), count) << "a grid arrived after the reset returned";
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
