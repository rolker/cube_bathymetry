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

// Node-level tests of coverage_assessment (#164): the real lifecycle node, a
// static/dynamic TF broadcaster, synthetic GridMap and SurveyArea publishers, and
// exact numbers on the two output topics. Each test builds its own node under a
// private namespace; the whole executable runs on its own ROS_DOMAIN_ID with
// localhost-only discovery (CMakeLists.txt).
//
// Geometry: the raster frame "map" is a local east/north/up frame at (43.07,
// -70.76), so a rectangle in map metres converts to latitude/longitude and back
// through the same chain the node uses. Rectangle edges sit on whole metres, so
// every cell centre is half a metre from any edge and the polygon rule never
// meets a tie.

#include <gtest/gtest.h>

#include <Eigen/Geometry>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "geometry_msgs/msg/transform_stamped.hpp"
#include "grid_map_msgs/msg/grid_map.hpp"
#include "grid_map_ros/grid_map_ros.hpp"
#include "lifecycle_msgs/msg/state.hpp"
#include "marine_autonomy/gz4d_geo.h"
#include "marine_interfaces/msg/coverage_assessment.hpp"
#include "marine_interfaces/msg/survey_area.hpp"
#include "rclcpp/rclcpp.hpp"
#include "rosgraph_msgs/msg/clock.hpp"
#include "rcutils/logging.h"
#include "std_srvs/srv/trigger.hpp"
#include "tf2_eigen/tf2_eigen.hpp"
#include "tf2_ros/static_transform_broadcaster.h"
#include "tf2_ros/transform_broadcaster.h"

#include "coverage_assessment_node.hpp"

using coverage_assessment::CoverageAssessmentNode;
using lifecycle_msgs::msg::State;
using marine_interfaces::msg::CoverageAssessment;
using marine_interfaces::msg::SurveyArea;

namespace
{

constexpr double kLat0 = 43.07;
constexpr double kLon0 = -70.76;
// The water surface, ellipsoid height in metres, positive up. Depth = kSurface
// - elevation; whole numbers keep the float elevations exact.
constexpr double kSurface = 10.0;

// ---- log capture ------------------------------------------------------------

std::mutex g_log_mutex;
std::vector<std::string> g_log;
rcutils_logging_output_handler_t g_previous_handler = nullptr;

void captureHandler(
  const rcutils_log_location_t * location, int severity, const char * name,
  rcutils_time_point_value_t timestamp, const char * format, va_list * args)
{
  va_list copy;
  va_copy(copy, *args);
  char buffer[4096];
  vsnprintf(buffer, sizeof(buffer), format, copy);
  va_end(copy);
  // WARN and above, plus the periodic "Assessments:" and "Holding" status lines
  // and the georeference capture (INFO).
  const std::string text(buffer);
  const bool status_line = text.rfind("Assessments:", 0) == 0 ||
    text.rfind("Holding ", 0) == 0 ||
    text.rfind("Raster georeference captured", 0) == 0;
  if ((severity >= RCUTILS_LOG_SEVERITY_WARN || status_line) &&
    std::string(name).find("coverage_assessment") != std::string::npos)
  {
    std::lock_guard<std::mutex> lock(g_log_mutex);
    g_log.push_back(std::to_string(severity) + "|" + buffer);
  }
  if (g_previous_handler) {
    g_previous_handler(location, severity, name, timestamp, format, args);
  }
}

std::size_t countLog(const std::string & needle)
{
  std::lock_guard<std::mutex> lock(g_log_mutex);
  return std::count_if(g_log.begin(), g_log.end(), [&](const std::string & line) {
             return line.find(needle) != std::string::npos;
      });
}

void clearLog()
{
  std::lock_guard<std::mutex> lock(g_log_mutex);
  g_log.clear();
}

// ---- geometry helpers -------------------------------------------------------

// earth <- a local east/north/up frame whose origin is at (lat, lon, h).
Eigen::Isometry3d earthFromEnu(double lat_deg, double lon_deg, double h)
{
  const double lat = lat_deg * M_PI / 180.0;
  const double lon = lon_deg * M_PI / 180.0;
  const Eigen::Vector3d east(-std::sin(lon), std::cos(lon), 0.0);
  const Eigen::Vector3d north(
    -std::sin(lat) * std::cos(lon), -std::sin(lat) * std::sin(lon), std::cos(lat));
  const Eigen::Vector3d up(
    std::cos(lat) * std::cos(lon), std::cos(lat) * std::sin(lon), std::sin(lat));
  gz4d::GeoPointLatLongDegrees ll(lat_deg, lon_deg, h);
  gz4d::GeoPointECEF ecef(ll);
  Eigen::Isometry3d t = Eigen::Isometry3d::Identity();
  t.linear().col(0) = east;
  t.linear().col(1) = north;
  t.linear().col(2) = up;
  t.translation() = Eigen::Vector3d(ecef.x(), ecef.y(), ecef.z());
  return t;
}

// parent <- child as a TransformStamped.
geometry_msgs::msg::TransformStamped transformMsg(
  const std::string & parent, const std::string & child,
  const Eigen::Isometry3d & parent_from_child)
{
  geometry_msgs::msg::TransformStamped t = tf2::eigenToTransform(parent_from_child);
  t.header.frame_id = parent;
  t.child_frame_id = child;
  return t;
}

// A pose in the map frame: translate by (x, y), then yaw (radians) about up.
Eigen::Isometry3d mapPose(double x, double y, double yaw)
{
  return Eigen::Translation3d(x, y, 0.0) * Eigen::AngleAxisd(yaw, Eigen::Vector3d::UnitZ());
}

struct Rect
{
  double x0;
  double y0;
  double x1;
  double y1;
};

// ---- messages ---------------------------------------------------------------

// A grid in `frame` whose cell edges sit on whole metres of that frame and whose
// values come from f(x, y) at each cell centre: {depth, uncertainty}.
grid_map_msgs::msg::GridMap makeGrid(
  const std::string & frame, const Rect & r, double resolution,
  const std::function<std::pair<float, float>(double, double)> & f)
{
  grid_map::GridMap g({"elevation", "uncertainty"});
  g.setFrameId(frame);
  g.setGeometry(
    grid_map::Length(r.x1 - r.x0, r.y1 - r.y0), resolution,
    grid_map::Position((r.x0 + r.x1) / 2.0, (r.y0 + r.y1) / 2.0));
  for (grid_map::GridMapIterator it(g); !it.isPastEnd(); ++it) {
    grid_map::Position p;
    g.getPosition(*it, p);
    const auto v = f(p.x(), p.y());
    g.at("elevation", *it) = static_cast<float>(kSurface) - v.first;
    g.at("uncertainty", *it) = v.second;
  }
  auto msg = grid_map::GridMapRosConverter::toMessage(g);
  return *msg;
}

SurveyArea makeArea(
  const std::string & id, const Rect & r_map, double a, double b, int stamp_sec)
{
  const Eigen::Isometry3d earth_from_map = earthFromEnu(kLat0, kLon0, 0.0);
  SurveyArea area;
  area.id = id;
  area.stamp.sec = stamp_sec;
  area.standard.name = "test";
  area.standard.a = a;
  area.standard.b = b;
  const double xs[4] = {r_map.x0, r_map.x1, r_map.x1, r_map.x0};
  const double ys[4] = {r_map.y0, r_map.y0, r_map.y1, r_map.y1};
  for (int i = 0; i < 4; ++i) {
    const Eigen::Vector3d e = earth_from_map * Eigen::Vector3d(xs[i], ys[i], 0.0);
    gz4d::GeoPointECEF ecef(e.x(), e.y(), e.z());
    gz4d::GeoPointLatLongDegrees ll(ecef);
    geographic_msgs::msg::GeoPoint p;
    p.latitude = ll.latitude();
    p.longitude = ll.longitude();
    area.polygon.points.push_back(p);
  }
  return area;
}

// ---- harness ----------------------------------------------------------------

int g_next_namespace = 0;

class Harness
{
public:
  struct Options
  {
    std::vector<std::string> sources;  // names; the topics are <prefix>/<name>/grid
    bool use_names = true;
    double max_age = 30.0;
    double max_distance = 1500.0;
    bool dynamic_tide = false;
    double boat_x = 10.0;
    int64_t max_areas = 0;  // 0: the node's default
    int64_t max_pass_cell_checks = 0;  // 0: the node's default
    int64_t max_held_cells = 0;  // 0: the node's default
    int64_t max_area_vertices = 0;  // 0: the node's default
    bool dynamic_boat = false;      // base_link comes from publishBoatNow(), stamped
    bool tide_under_earth = false;  // map_tide hangs directly off earth
    bool use_sim_time = false;      // node clock follows /clock (nobody publishes it)
  };

  explicit Harness(const Options & opt)
  : opt_(opt), prefix_("/t" + std::to_string(g_next_namespace++))
  {
    io_ = std::make_shared<rclcpp::Node>("coverage_test_io");
    // By reference: Rolling's broadcasters take the node's interfaces, which a
    // shared_ptr does not convert to; Jazzy's accept a node reference as well.
    static_tf_ = std::make_unique<tf2_ros::StaticTransformBroadcaster>(*io_);
    dynamic_tf_ = std::make_unique<tf2_ros::TransformBroadcaster>(*io_);

    std::vector<std::string> topics;
    for (const auto & s : opt_.sources) {
      topics.push_back(gridTopic(s));
      grid_pubs_[s] = io_->create_publisher<grid_map_msgs::msg::GridMap>(gridTopic(s), 10);
    }
    area_pub_ = io_->create_publisher<SurveyArea>(
      prefix_ + "/survey_area", rclcpp::QoS(100).reliable().transient_local());
    assessment_sub_ = subscribeAssessments();
    grid_sub_ = io_->create_subscription<grid_map_msgs::msg::GridMap>(
      prefix_ + "/coverage_grid", rclcpp::QoS(1).reliable().transient_local(),
      [this](grid_map_msgs::msg::GridMap::ConstSharedPtr m) {last_coverage_grid_ = *m;});

    rclcpp::NodeOptions options;
    options.arguments({"--ros-args", "-r", "__ns:=" + prefix_});
    options.append_parameter_override("grid_topics", topics);
    if (opt_.use_names) {
      options.append_parameter_override("source_names", opt_.sources);
    }
    options.append_parameter_override("survey_area_topic", prefix_ + "/survey_area");
    options.append_parameter_override("assessment_period", 0.1);
    options.append_parameter_override("water_surface_max_age", opt_.max_age);
    options.append_parameter_override("water_surface_max_boat_distance", opt_.max_distance);
    if (opt_.use_sim_time) {
      options.append_parameter_override("use_sim_time", true);
    }
    if (opt_.max_pass_cell_checks > 0) {
      options.append_parameter_override("max_pass_cell_checks", opt_.max_pass_cell_checks);
    }
    if (opt_.max_held_cells > 0) {
      options.append_parameter_override("max_held_cells", opt_.max_held_cells);
    }
    if (opt_.max_area_vertices > 0) {
      options.append_parameter_override("max_area_vertices", opt_.max_area_vertices);
    }
    if (opt_.max_areas > 0) {
      options.append_parameter_override("max_areas", opt_.max_areas);
    }
    node_ = std::make_shared<CoverageAssessmentNode>(options);

    executor_.add_node(io_);
    executor_.add_node(node_->get_node_base_interface());
  }

  ~Harness()
  {
    executor_.remove_node(node_->get_node_base_interface());
    executor_.remove_node(io_);
  }

  std::string gridTopic(const std::string & source) const
  {
    return prefix_ + "/" + source + "/grid";
  }

  // earth <- map, earth <- (static) map_tide below it, and the tide boat.
  void publishCommonTf()
  {
    std::vector<geometry_msgs::msg::TransformStamped> statics;
    statics.push_back(transformMsg("earth", "map", earthFromEnu(kLat0, kLon0, 0.0)));
    if (!opt_.dynamic_boat) {
      statics.push_back(transformMsg("map", "base_link", mapPose(opt_.boat_x, 0.0, 0.0)));
    }
    if (opt_.tide_under_earth) {
      statics.push_back(transformMsg(
          "earth", "map_tide",
          earthFromEnu(kLat0, kLon0, 0.0) *
          Eigen::Isometry3d(Eigen::Translation3d(0, 0, kSurface))));
    } else if (!opt_.dynamic_tide) {
      statics.push_back(
        transformMsg("map", "map_tide", Eigen::Isometry3d(Eigen::Translation3d(0, 0, kSurface))));
    }
    static_tf_->sendTransform(statics);
  }

  // earth <- frame, the frame being `map` moved by mapPose(x, y, yaw).
  void publishSourceFrame(const std::string & frame, double x, double y, double yaw)
  {
    static_tf_->sendTransform(transformMsg("map", frame, mapPose(x, y, yaw)));
  }

  void publishTideNow()
  {
    geometry_msgs::msg::TransformStamped t = transformMsg(
      "map", "map_tide", Eigen::Isometry3d(Eigen::Translation3d(0, 0, kSurface)));
    t.header.stamp = io_->now();
    dynamic_tf_->sendTransform(t);
  }

  void publishBoatNow()
  {
    geometry_msgs::msg::TransformStamped t =
      transformMsg("map", "base_link", mapPose(opt_.boat_x, 0.0, 0.0));
    t.header.stamp = io_->now();
    dynamic_tf_->sendTransform(t);
  }

  void publishArea(const SurveyArea & area) {area_pub_->publish(area);}

  void publishGrid(const std::string & source, const grid_map_msgs::msg::GridMap & msg)
  {
    grid_pubs_.at(source)->publish(msg);
  }

  // Spin everything until `done` holds or `seconds` pass; `each` runs about every
  // 150 ms (resend the grids: the union is idempotent, and it covers the TF that
  // has not reached the node yet).
  bool spinUntil(
    const std::function<bool()> & done, double seconds,
    const std::function<void()> & each = nullptr)
  {
    const auto start = std::chrono::steady_clock::now();
    auto last_each = start - std::chrono::seconds(1);
    while (std::chrono::steady_clock::now() - start < std::chrono::duration<double>(seconds)) {
      executor_.spin_some(std::chrono::milliseconds(10));
      const auto now = std::chrono::steady_clock::now();
      if (each && now - last_each >= std::chrono::milliseconds(150)) {
        each();
        last_each = now;
      }
      if (done && done()) {
        return true;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    return done ? done() : true;
  }

  void spinFor(double seconds, const std::function<void()> & each = nullptr)
  {
    spinUntil(nullptr, seconds, each);
  }

  rclcpp::Subscription<CoverageAssessment>::SharedPtr subscribeAssessments()
  {
    return io_->create_subscription<CoverageAssessment>(
      prefix_ + "/coverage_assessment", rclcpp::QoS(100).reliable().transient_local(),
      [this](CoverageAssessment::ConstSharedPtr m) {
        ++received_;
        latest_[m->area.id] = *m;
        if (!first_) {
          first_ = *m;
        }
      });
  }

  // A second subscriber, as a scoreboard starting late would be; returns what the
  // latched topic hands it.
  std::map<std::string, CoverageAssessment> lateJoiner()
  {
    std::map<std::string, CoverageAssessment> got;
    auto sub = io_->create_subscription<CoverageAssessment>(
      prefix_ + "/coverage_assessment", rclcpp::QoS(100).reliable().transient_local(),
      [&got](CoverageAssessment::ConstSharedPtr m) {got[m->area.id] = *m;});
    spinFor(1.0);
    return got;
  }

  std::shared_ptr<rclcpp::Node> io_;
  std::shared_ptr<CoverageAssessmentNode> node_;
  rclcpp::executors::SingleThreadedExecutor executor_;
  Options opt_;
  std::string prefix_;
  std::unique_ptr<tf2_ros::StaticTransformBroadcaster> static_tf_;
  std::unique_ptr<tf2_ros::TransformBroadcaster> dynamic_tf_;
  std::map<std::string, rclcpp::Publisher<grid_map_msgs::msg::GridMap>::SharedPtr> grid_pubs_;
  rclcpp::Publisher<SurveyArea>::SharedPtr area_pub_;
  rclcpp::Subscription<CoverageAssessment>::SharedPtr assessment_sub_;
  rclcpp::Subscription<grid_map_msgs::msg::GridMap>::SharedPtr grid_sub_;
  std::size_t received_ = 0;
  std::map<std::string, CoverageAssessment> latest_;
  std::optional<CoverageAssessment> first_;
  grid_map_msgs::msg::GridMap last_coverage_grid_;

  // `~/reset` (cube_bathymetry#167) through a real Trigger client, spun with the
  // node by this harness's executor. {success, message}.
  std::pair<bool, std::string> callReset()
  {
    if (!reset_client_) {
      reset_client_ = io_->create_client<std_srvs::srv::Trigger>(
        std::string(node_->get_fully_qualified_name()) + "/reset");
    }
    if (!reset_client_->wait_for_service(std::chrono::seconds(5))) {
      ADD_FAILURE() << "~/reset is not available";
      return {false, ""};
    }
    auto future =
      reset_client_->async_send_request(std::make_shared<std_srvs::srv::Trigger::Request>());
    if (executor_.spin_until_future_complete(future, std::chrono::seconds(20)) !=
      rclcpp::FutureReturnCode::SUCCESS)
    {
      ADD_FAILURE() << "~/reset did not answer";
      return {false, ""};
    }
    const auto response = future.get();
    return {response->success, response->message};
  }

  // Whether the node's graph entry lists `reset`, polled up to `seconds` for it to
  // be `present` (graph updates arrive asynchronously).
  bool waitForResetService(bool present, double seconds = 5.0)
  {
    const std::string name = std::string(node_->get_fully_qualified_name()) + "/reset";
    const auto end = std::chrono::steady_clock::now() + std::chrono::duration<double>(seconds);
    auto listed = [&]() {
        return io_->get_service_names_and_types_by_node(
          node_->get_name(), node_->get_namespace()).count(name) > 0;
      };
    while (std::chrono::steady_clock::now() < end) {
      if (listed() == present) {
        return true;
      }
      executor_.spin_some(std::chrono::milliseconds(10));
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
    return listed() == present;
  }

  rclcpp::Client<std_srvs::srv::Trigger>::SharedPtr reset_client_;
};

class NodeTest : public ::testing::Test
{
public:
  static void SetUpTestSuite()
  {
    if (!rclcpp::ok()) {
      rclcpp::init(0, nullptr);
    }
    g_previous_handler = rcutils_logging_get_output_handler();
    rcutils_logging_set_output_handler(captureHandler);
  }

  static void TearDownTestSuite()
  {
    rcutils_logging_set_output_handler(g_previous_handler);
    rclcpp::shutdown();
  }

  void SetUp() override {clearLog();}
};

// Depth 12 and uncertainty `u` everywhere.
std::function<std::pair<float, float>(double, double)> flat(float depth, float u)
{
  return [depth, u](double, double) {return std::make_pair(depth, u);};
}

}  // namespace

// ---- (ii) + (iii a): exact numbers, two sources in different frames -----------

TEST_F(NodeTest, ScoresTwoSourcesInDifferentFramesWithExactNumbers)
{
  Harness::Options opt;
  opt.sources = {"A", "B"};
  Harness h(opt);
  h.publishCommonTf();
  // a/map is the raster frame moved 10 m east. b/map is moved (30, 5) and turned
  // 90 degrees: x_map = 30 - y_b, y_map = 5 + x_b.
  h.publishSourceFrame("a/map", 10.0, 0.0, 0.0);
  h.publishSourceFrame("b/map", 30.0, 5.0, M_PI / 2.0);

  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);

  // The area is map [5, 25] x [0, 10]: 200 cells at 1 m, standard a = 0.5 m, b = 0.
  h.publishArea(makeArea("area1", {5, 0, 25, 10}, 0.5, 0.0, 1));
  // A covers map [0, 20] x [0, 10] at depth 12: uncertainty 0.25 west of map x = 10
  // (meets) and 0.75 east of it (does not). In a/map that is x_a in [-10, 10].
  const auto grid_a = makeGrid(
    "a/map", {-10, 0, 10, 10}, 1.0,
    [](double x, double) {return std::make_pair(12.0f, x < 0.0 ? 0.25f : 0.75f);});
  // B covers map [15, 30] x [0, 10] at depth 15, uncertainty 0.25. In b/map that
  // is x_b in [-5, 5], y_b in [0, 15].
  const auto grid_b = makeGrid("b/map", {-5, 0, 5, 15}, 1.0, flat(15.0f, 0.25f));
  auto send = [&]() {
      h.publishGrid("A", grid_a);
      h.publishGrid("B", grid_b);
    };
  auto done = [&]() {
      const auto it = h.latest_.find("area1");
      return it != h.latest_.end() && it->second.sources.size() == 2 &&
             it->second.sources[0].area_covered == 150.0 &&
             it->second.sources[1].area_covered == 100.0;
    };
  ASSERT_TRUE(h.spinUntil(done, 20.0, send)) << "no complete assessment arrived";

  const CoverageAssessment & a = h.latest_.at("area1");
  EXPECT_EQ(a.header.frame_id, "map");
  EXPECT_GT(a.header.stamp.sec, 0);
  EXPECT_EQ(a.area.id, "area1");
  EXPECT_EQ(a.area.polygon.points.size(), 4u);
  EXPECT_DOUBLE_EQ(a.cell_size, 1.0);
  EXPECT_DOUBLE_EQ(a.area_total, 200.0);
  EXPECT_DOUBLE_EQ(a.area_covered, 200.0);
  EXPECT_DOUBLE_EQ(a.area_meeting_standard, 150.0);
  ASSERT_EQ(a.sources.size(), 2u);
  EXPECT_EQ(a.sources[0].source, "A");
  EXPECT_DOUBLE_EQ(a.sources[0].area_covered, 150.0);
  EXPECT_DOUBLE_EQ(a.sources[0].area_meeting_standard, 50.0);
  EXPECT_DOUBLE_EQ(a.sources[0].area_unique, 100.0);
  EXPECT_EQ(a.sources[1].source, "B");
  EXPECT_DOUBLE_EQ(a.sources[1].area_covered, 100.0);
  EXPECT_DOUBLE_EQ(a.sources[1].area_meeting_standard, 100.0);
  EXPECT_DOUBLE_EQ(a.sources[1].area_unique, 50.0);

  // coverage_grid: the bounding box of the area, layer meets_standard.
  ASSERT_TRUE(h.spinUntil([&]() {return !h.last_coverage_grid_.data.empty();}, 5.0));
  grid_map::GridMap g;
  ASSERT_TRUE(grid_map::GridMapRosConverter::fromMessage(h.last_coverage_grid_, g));
  EXPECT_EQ(g.getFrameId(), "map");
  EXPECT_EQ(h.last_coverage_grid_.header.frame_id, "map");
  EXPECT_DOUBLE_EQ(g.getResolution(), 1.0);
  EXPECT_DOUBLE_EQ(g.getLength().x(), 20.0);
  EXPECT_DOUBLE_EQ(g.getLength().y(), 10.0);
  ASSERT_TRUE(g.exists("meets_standard"));
  EXPECT_EQ(g.getLayers().size(), 1u);
  int ones = 0;
  int zeros = 0;
  int nans = 0;
  for (grid_map::GridMapIterator it(g); !it.isPastEnd(); ++it) {
    const float v = g.at("meets_standard", *it);
    if (std::isnan(v)) {
      ++nans;
    } else if (v == 1.0f) {
      ++ones;
    } else if (v == 0.0f) {
      ++zeros;
    }
  }
  EXPECT_EQ(ones, 150);
  EXPECT_EQ(zeros, 50);
  EXPECT_EQ(nans, 0);
  EXPECT_FLOAT_EQ(g.atPosition("meets_standard", grid_map::Position(7.5, 5.5)), 1.0f);
  EXPECT_FLOAT_EQ(g.atPosition("meets_standard", grid_map::Position(12.5, 5.5)), 0.0f);
  EXPECT_FLOAT_EQ(g.atPosition("meets_standard", grid_map::Position(17.5, 5.5)), 1.0f);
  EXPECT_FLOAT_EQ(g.atPosition("meets_standard", grid_map::Position(22.5, 0.5)), 1.0f);

  // transient_local: a consumer that starts late still gets the latest of the area.
  const auto late = h.lateJoiner();
  ASSERT_EQ(late.count("area1"), 1u);
  EXPECT_DOUBLE_EQ(late.at("area1").area_meeting_standard, 150.0);

  // The sim's tide came from one static transform, so nothing was refused, and the
  // counters say what happened.
  const auto & s = h.node_->stats();
  EXPECT_GT(s.assessments_published, 0u);
  EXPECT_EQ(s.skipped_surface_stale + s.skipped_surface_too_far + s.skipped_surface_unavailable,
    0u);
  EXPECT_EQ(s.cells_above_surface, 0u);
}

// ---- (iii b): a source that cannot be placed withholds everything -------------

TEST_F(NodeTest, UnplacedSourceWithholdsEveryAssessmentUntilItIsPlaced)
{
  Harness::Options opt;
  opt.sources = {"A", "C"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  // c/map is NOT in TF yet.

  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));

  const auto grid_a = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  const auto grid_c = makeGrid("c/map", {0, 0, 10, 5}, 1.0, flat(12.0f, 0.25f));
  auto send = [&]() {
      h.publishGrid("A", grid_a);
      h.publishGrid("C", grid_c);
    };
  // Positive: the node reports having withheld on several ticks, then nothing
  // may have been published.
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().withheld_unplaced_source >= 3;}, 20.0, send));
  EXPECT_EQ(h.received_, 0u) << "an assessment was published while source C was unplaced";
  EXPECT_GT(h.node_->stats().grids_unplaced, 0u);
  EXPECT_GE(countLog("Source 'C'"), 1u) << "the WARN must name the source";
  EXPECT_GE(countLog("c/map"), 1u) << "the WARN must name the frame";
  EXPECT_NE(h.latest_.count("area1"), 1u);

  // c/map appears (its origin is 0, 0): C's next grid is placed and scoring resumes.
  h.publishSourceFrame("c/map", 0.0, 0.0, 0.0);
  ASSERT_TRUE(h.spinUntil([&]() {return h.received_ > 0;}, 20.0, send));
  // The first assessment ever published already credits C: nothing was published
  // with C as zeros.
  ASSERT_TRUE(h.first_.has_value());
  ASSERT_EQ(h.first_->sources.size(), 2u);
  EXPECT_EQ(h.first_->sources[1].source, "C");
  EXPECT_DOUBLE_EQ(h.first_->area_total, 100.0);
  EXPECT_DOUBLE_EQ(h.first_->sources[0].area_covered, 100.0);
  EXPECT_DOUBLE_EQ(h.first_->sources[1].area_covered, 50.0);
  EXPECT_DOUBLE_EQ(h.first_->sources[1].area_unique, 0.0);
  EXPECT_DOUBLE_EQ(h.first_->area_meeting_standard, 100.0);
}

// ---- startup: waiting for earth is reported as such ----------------------------------

TEST_F(NodeTest, GridsBeforeEarthReportTheWaitNotAnUnplacedSource)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  // No TF at all: `earth` is absent, as for the first ~10 s of a simulation.
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().withheld_no_earth >= 3;}, 20.0,
      [&]() {h.publishGrid("A", grid);}));
  EXPECT_GE(h.node_->stats().grids_received, 1u);
  EXPECT_EQ(h.node_->stats().grids_unplaced, 0u) << "waiting for earth is not an unplaced grid";
  EXPECT_EQ(h.node_->stats().withheld_unplaced_source, 0u);
  EXPECT_GE(countLog("waiting for 'map' <- 'earth'"), 1u);
  EXPECT_EQ(countLog("cannot place its grid"), 0u);
  EXPECT_EQ(h.received_, 0u);

  // earth appears; the grid kept meanwhile is placed (one send is enough).
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 100.0;
      }, 20.0));
  EXPECT_EQ(h.node_->stats().grids_unplaced, 0u);
}

TEST_F(NodeTest, ARejectedKeptGridIsLoggedWithItsFrame)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  grid.layers[0] = "not_elevation";  // kept while unplaced, then rejected when folded
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().withheld_no_earth >= 1;}, 20.0,
      [&]() {h.publishGrid("A", grid);}));
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_TRUE(h.spinUntil([&]() {return h.node_->stats().grids_rejected >= 1;}, 20.0));
  EXPECT_GE(countLog("grid in frame 'a/map' not used: it has no 'elevation' layer"), 1u);
}

TEST_F(NodeTest, ARepeatingConditionLogsOncePerWindowWhileTheNodeClockIsStuckAtZero)
{
  Harness::Options opt;
  opt.sources = {"A"};
  opt.use_sim_time = true;  // nobody publishes /clock: the node clock stays at zero
  Harness h(opt);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  ASSERT_EQ(h.node_->get_clock()->now().nanoseconds(), 0);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  // No TF: every 0.1 s tick finds `earth` missing. Many ticks, one line.
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().withheld_no_earth >= 8;}, 20.0,
      [&]() {h.publishGrid("A", grid);}));
  EXPECT_EQ(countLog("waiting for 'map' <- 'earth'"), 1u);
}

TEST_F(NodeTest, AFailedFoldOfAKeptGridKeepsItForTheNextTick)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  int folds = 0;
  h.node_->setFaultInjectorForTest([&folds](const char * what) {
      if (std::string(what) == "grid fold" && folds++ == 0) {
        throw std::runtime_error("injected grid fold");
      }
    });
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  // One send only, before earth exists: the node keeps it. The first fold, on
  // the retry once earth is there, throws; the grid must survive that.
  bool sent = false;
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().grids_received >= 1;}, 20.0,
      [&]() {
        if (!sent) {
          sent = true;
          h.publishGrid("A", grid);
        }
      }));
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 100.0;
      }, 20.0));
  EXPECT_EQ(h.node_->stats().callback_exceptions, 1u);
  EXPECT_GE(folds, 2);
}

// ---- (iii c): a source that has sent nothing scores zero ----------------------

TEST_F(NodeTest, SourceThatHasSentNothingScoresZeroAndKeepsItsSlot)
{
  Harness::Options opt;
  opt.sources = {"A", "D"};
  opt.use_names = false;  // the topic is then the source name
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));

  const auto grid_a = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.received_ > 0;}, 20.0, [&]() {h.publishGrid("A", grid_a);}));
  const CoverageAssessment & a = h.latest_.at("area1");
  ASSERT_EQ(a.sources.size(), 2u);
  EXPECT_EQ(a.sources[0].source, h.gridTopic("A")) << "no source_names: the topic is the name";
  EXPECT_EQ(a.sources[1].source, h.gridTopic("D"));
  EXPECT_DOUBLE_EQ(a.area_covered, 100.0);
  EXPECT_DOUBLE_EQ(a.sources[1].area_covered, 0.0);
  EXPECT_DOUBLE_EQ(a.sources[1].area_meeting_standard, 0.0);
  EXPECT_DOUBLE_EQ(a.sources[1].area_unique, 0.0);
  EXPECT_DOUBLE_EQ(a.sources[0].area_unique, 100.0);
  // The silent source was never flagged as unplaced (A may have been, briefly,
  // before its transform reached the node).
  EXPECT_EQ(countLog(h.gridTopic("D")), 0u);
}

// ---- (iv): the water surface is refused when stale or when the boat is far ----

TEST_F(NodeTest, StaleTideSkipsScoringForEveryoneAndLeavesTheLastAssessment)
{
  Harness::Options opt;
  opt.sources = {"A"};
  opt.dynamic_tide = true;
  // Generous against a CI stall: the tide is republished every 150 ms, so a bound
  // of a second would be crossed by a slow first assessment alone.
  opt.max_age = 4.0;
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));

  bool tide_alive = true;
  const auto small = makeGrid("a/map", {0, 0, 10, 4}, 1.0, flat(12.0f, 0.25f));
  const auto big = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  bool send_big = false;
  auto each = [&]() {
      if (tide_alive) {
        h.publishTideNow();
      }
      h.publishGrid("A", send_big ? big : small);
    };
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 40.0;
      }, 20.0, each));

  // The tide stops. Until it is older than max_age it is still good, so keep
  // sending the small grid and wait for the refusal; only then does the grid grow,
  // and nothing may be scored with the old surface.
  tide_alive = false;
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().skipped_surface_stale > 0;}, 30.0, each));
  h.spinFor(0.3, each);  // let an assessment already published drain
  const std::size_t before_growth = h.received_;
  const uint64_t stale_before = h.node_->stats().skipped_surface_stale;
  send_big = true;
  // Positive: the node refuses on several more ticks while the bigger grid is in.
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().skipped_surface_stale >= stale_before + 3;}, 30.0, each));
  EXPECT_GT(h.node_->stats().grids_placed, 0u);
  EXPECT_EQ(h.received_, before_growth) << "scored with a stale water surface";
  EXPECT_GE(countLog("stale"), 1u);
  EXPECT_GE(countLog("map_tide"), 1u) << "the WARN names the frame";
  const auto late = h.lateJoiner();
  ASSERT_EQ(late.count("area1"), 1u);
  EXPECT_DOUBLE_EQ(late.at("area1").area_covered, 40.0) << "the last assessment stays latched";

  // The tide returns: the accumulated grid is scored at once.
  tide_alive = true;
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.latest_.at("area1").area_covered == 100.0;}, 20.0, each));
}

TEST_F(NodeTest, TideBoatBeyondTheDistanceBoundSkipsScoring)
{
  Harness::Options opt;
  opt.sources = {"A"};
  opt.max_distance = 50.0;
  opt.boat_x = 100.0;  // the tide boat is 100 m from the origin of map_tide's parent
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().skipped_surface_too_far >= 3;}, 20.0,
      [&]() {h.publishGrid("A", grid);}));
  EXPECT_EQ(h.received_, 0u);
  EXPECT_GE(countLog("water_surface_max_boat_distance"), 1u);
  EXPECT_GT(h.node_->stats().grids_placed, 0u) << "grids keep accumulating while scoring waits";

  // The boat comes back inside the bound: the same static transform, re-sent.
  h.static_tf_->sendTransform(transformMsg("map", "base_link", mapPose(10.0, 0.0, 0.0)));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.received_ > 0;}, 20.0, [&]() {h.publishGrid("A", grid);}));
  EXPECT_DOUBLE_EQ(h.latest_.at("area1").area_covered, 100.0);
}

TEST_F(NodeTest, StaleTideBoatTransformSkipsScoringToo)
{
  Harness::Options opt;
  opt.sources = {"A"};
  opt.dynamic_boat = true;
  opt.max_age = 4.0;
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  bool boat_alive = true;
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  auto each = [&]() {
      if (boat_alive) {
        h.publishBoatNow();
      }
      h.publishGrid("A", grid);
    };
  ASSERT_TRUE(h.spinUntil([&]() {return h.received_ > 0;}, 20.0, each));
  EXPECT_EQ(h.node_->stats().skipped_surface_stale, 0u);

  // The boat's transform stops: its distance from the tide frame's origin is
  // unknown, which is refused like a stale tide.
  boat_alive = false;
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().skipped_surface_stale >= 1;}, 30.0, each));
  EXPECT_GE(countLog("the transform to the tide boat 'base_link'"), 1u);

  // It returns: scoring resumes (a bigger grid forces a new assessment).
  boat_alive = true;
  const std::size_t received = h.received_;
  const auto bigger = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(14.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.received_ > received;}, 20.0, [&]() {
        h.publishBoatNow();
        h.publishGrid("A", bigger);
      }));
}

TEST_F(NodeTest, TideFrameDirectlyUnderEarthIsReportedAsMisconfigured)
{
  Harness::Options opt;
  opt.sources = {"A"};
  opt.tide_under_earth = true;
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().skipped_surface_misconfigured >= 3;}, 20.0,
      [&]() {h.publishGrid("A", grid);}));
  EXPECT_EQ(h.node_->stats().skipped_surface_too_far, 0u) << "not the generic distance refusal";
  EXPECT_EQ(h.received_, 0u);
  EXPECT_GE(countLog("hangs directly off 'earth'"), 1u);
  EXPECT_GE(countLog("map_tide"), 1u);
}

// ---- (v): deactivate -> cleanup -> configure empties the union ---------------

TEST_F(NodeTest, ReconfigureEmptiesTheUnion)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 100.0;
      }, 20.0, [&]() {h.publishGrid("A", grid);}));

  // The reset sequence of reset_cube_nodes.sh, on the assessor.
  ASSERT_EQ(h.node_->deactivate().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->cleanup().id(), State::PRIMARY_STATE_UNCONFIGURED);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  EXPECT_EQ(h.node_->stats().grids_placed, 0u) << "configure starts the counters afresh";
  // The cleanup dropped the old subscriptions; the old test subscriber keeps its
  // last value, so look at what arrives next.
  h.latest_.clear();
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);

  // No grid is sent: the area comes back from the latched topic and scores zero.
  ASSERT_TRUE(h.spinUntil([&]() {return h.latest_.count("area1") > 0;}, 20.0));
  EXPECT_DOUBLE_EQ(h.latest_.at("area1").area_total, 100.0);
  EXPECT_DOUBLE_EQ(h.latest_.at("area1").area_covered, 0.0) << "the union survived the reset";
  EXPECT_DOUBLE_EQ(h.latest_.at("area1").area_meeting_standard, 0.0);
  ASSERT_EQ(h.latest_.at("area1").sources.size(), 1u);
  EXPECT_DOUBLE_EQ(h.latest_.at("area1").sources[0].area_covered, 0.0);

  // And the node works again afterwards.
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.latest_.at("area1").area_covered == 100.0;}, 20.0,
      [&]() {h.publishGrid("A", grid);}));
}

// ---- the raster georeference is captured once ---------------------------------

TEST_F(NodeTest, MapFrameMovingAfterTheCaptureWithholdsUntilReconfigured)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  auto send = [&]() {h.publishGrid("A", grid);};
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 100.0;
      }, 20.0, send));
  EXPECT_EQ(h.node_->stats().withheld_map_moved, 0u);

  // The map frame's origin jumps 5 m east (its sources' frames hang off it and move
  // with it). Nothing may be re-projected silently: the node says so and withholds.
  const Eigen::Isometry3d moved =
    earthFromEnu(kLat0, kLon0, 0.0) * Eigen::Isometry3d(Eigen::Translation3d(5.0, 0.0, 0.0));
  h.static_tf_->sendTransform(transformMsg("earth", "map", moved));
  ASSERT_TRUE(h.spinUntil([&]() {return h.node_->stats().withheld_map_moved >= 1;}, 20.0, send));
  EXPECT_GE(countLog("The map frame 'map' <- 'earth' moved by 5.000 m"), 1u);
  h.spinFor(0.3, send);  // let anything already published drain
  const std::size_t received = h.received_;
  const uint64_t withheld = h.node_->stats().withheld_map_moved;
  h.spinFor(1.5, send);
  EXPECT_EQ(h.received_, received) << "an assessment was published after the map frame moved";
  EXPECT_GE(h.node_->stats().withheld_map_moved, withheld + 5);

  // A reconfigure recaptures. The area (latitude/longitude) now sits at map
  // x in [-5, 5]; the grid, in a frame that moved with the map, covers x in [0, 10]:
  // the overlap is 5 x 10 m.
  ASSERT_EQ(h.node_->deactivate().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->cleanup().id(), State::PRIMARY_STATE_UNCONFIGURED);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.latest_.clear();
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 50.0;
      }, 20.0, send));
  EXPECT_DOUBLE_EQ(h.latest_.at("area1").area_total, 100.0);
  EXPECT_EQ(h.node_->stats().withheld_map_moved, 0u);
}

TEST_F(NodeTest, ASmallMotionOfTheMapFrameWithinTheToleranceIsNotMovement)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  auto send = [&]() {h.publishGrid("A", grid);};
  ASSERT_TRUE(h.spinUntil([&]() {return h.received_ > 0;}, 20.0, send));
  // 5 mm: inside the 1 cm tolerance.
  h.static_tf_->sendTransform(transformMsg(
      "earth", "map",
      earthFromEnu(kLat0, kLon0, 0.0) * Eigen::Isometry3d(Eigen::Translation3d(0.005, 0.0, 0.0))));
  const std::size_t received = h.received_;
  h.spinFor(1.0, send);
  EXPECT_EQ(h.node_->stats().withheld_map_moved, 0u);
  // ... still assessing: force a new assessment by changing the grid.
  const auto bigger = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(14.0f, 0.25f));
  EXPECT_TRUE(h.spinUntil(
      [&]() {return h.received_ > received;}, 20.0, [&]() {h.publishGrid("A", bigger);}));
  EXPECT_EQ(h.node_->stats().withheld_map_moved, 0u);
}

TEST_F(NodeTest, ATinyRotationOfTheMapFrameAboutItsOriginIsNotMovement)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  auto send = [&]() {h.publishGrid("A", grid);};
  ASSERT_TRUE(h.spinUntil([&]() {return h.received_ > 0;}, 20.0, send));
  // 1.6e-9 rad about the map's own origin: the frame stays where it is, but the
  // translation of map <- earth (the Earth-radius vector, turned) changes by ~1 cm.
  const Eigen::Isometry3d earth_from_map = earthFromEnu(kLat0, kLon0, 0.0) *
    Eigen::Isometry3d(Eigen::AngleAxisd(1.6e-9, Eigen::Vector3d::UnitX()));
  h.static_tf_->sendTransform(transformMsg("earth", "map", earth_from_map));
  const std::size_t received = h.received_;
  h.spinFor(2.0, send);
  EXPECT_EQ(h.node_->stats().withheld_map_moved, 0u);
  // ... still assessing: a changed grid is scored.
  const auto bigger = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(14.0f, 0.25f));
  EXPECT_TRUE(h.spinUntil(
      [&]() {return h.received_ > received;}, 20.0, [&]() {h.publishGrid("A", bigger);}));
  EXPECT_EQ(h.node_->stats().withheld_map_moved, 0u);
}

// ---- a source that went silent while unplaced does not halt scoring for ever -----

TEST_F(NodeTest, SilentUnplacedSourceIsRetriedAndItsKeptGridIsFoldedIn)
{
  Harness::Options opt;
  opt.sources = {"A", "C"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);  // c/map is not in TF
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid_a = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  const auto grid_c = makeGrid("c/map", {0, 0, 10, 5}, 1.0, flat(12.0f, 0.25f));
  // C's grid is sent until the node has seen (and flagged) it, then C goes silent.
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.node_->stats().grids_unplaced >= 1 && h.node_->stats().grids_placed >= 1;
      }, 20.0, [&]() {
        h.publishGrid("A", grid_a);
        if (h.node_->stats().grids_unplaced == 0) {
          h.publishGrid("C", grid_c);
        }
      }));
  h.spinFor(0.5);
  EXPECT_GT(h.node_->stats().withheld_unplaced_source, 0u);
  EXPECT_EQ(h.received_, 0u);

  // Its frame appears. Nothing more is sent by anybody: the retry finds the
  // frame, folds in the grid it kept, and the first assessment credits C.
  h.publishSourceFrame("c/map", 0.0, 0.0, 0.0);
  ASSERT_TRUE(h.spinUntil([&]() {return h.received_ > 0;}, 20.0));
  ASSERT_TRUE(h.first_.has_value());
  EXPECT_DOUBLE_EQ(h.first_->sources[0].area_covered, 100.0);
  EXPECT_EQ(h.first_->sources[1].source, "C");
  EXPECT_DOUBLE_EQ(h.first_->sources[1].area_covered, 50.0);
}

// ---- a polygon beyond the coordinate bound is refused with a reason ----------------

TEST_F(NodeTest, APolygonBeyondTheRasterCoordinateBoundIsRefusedWithAReason)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  // The raster frame's origin is 15000 km from the area (a map frame defined far
  // off the survey: Earth's own geometry never gets a lat/lon this far in the
  // tangent plane), so every vertex lands beyond the 1e7 m bound.
  h.static_tf_->sendTransform(transformMsg(
      "earth", "map",
      earthFromEnu(kLat0, kLon0, 0.0) * Eigen::Isometry3d(Eigen::Translation3d(1.5e7, 0.0, 0.0))));
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  SurveyArea area = makeArea("far", {0, 0, 10, 10}, 0.5, 0.0, 1);
  // makeArea places the rectangle through the unshifted frame; the shifted map
  // frame therefore sees it 1.5e7 m away.
  h.publishArea(area);
  ASSERT_TRUE(h.spinUntil([&]() {return h.node_->stats().areas_rejected >= 1;}, 20.0));
  EXPECT_GE(countLog("area 'far': polygon has a coordinate"), 1u);
  EXPECT_GE(countLog("beyond the limit of"), 1u);
  EXPECT_EQ(h.node_->stats().areas_rejected, 1u);
  EXPECT_EQ(h.node_->stats().assessments_published, 0u);
}

// ---- survey areas: arrival ordering, unset standards, max_areas -------------------

namespace
{

// A SurveyArea whose polygon has too few vertices to be one.
SurveyArea invalidArea(const std::string & id, int stamp_sec)
{
  SurveyArea area = makeArea(id, {0, 0, 10, 10}, 0.5, 0.0, stamp_sec);
  area.polygon.points.resize(2);
  return area;
}

}  // namespace

TEST_F(NodeTest, ARejectedNewerAreaNeverDisplacesNorOutranksAValidOne)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);

  // No TF yet, so nothing can be projected: all four messages are in the node
  // before the first assessment. Valid (stamp 1), invalid and newer (stamp 9),
  // valid with a stamp below the invalid one (stamp 5, a 10 x 6 rectangle), and
  // valid with a stamp below that (stamp 4). The invalid one must not outrank
  // stamp 5, and stamp 5 must win over the later-arriving stamp 4.
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  h.publishArea(invalidArea("area1", 9));
  h.publishArea(makeArea("area1", {0, 0, 10, 6}, 0.5, 0.0, 5));
  h.publishArea(makeArea("area1", {0, 0, 10, 8}, 0.5, 0.0, 4));
  ASSERT_TRUE(h.spinUntil([&]() {return h.node_->stats().areas_received == 4;}, 10.0));
  EXPECT_EQ(h.node_->stats().areas_rejected, 1u);
  EXPECT_EQ(h.received_, 0u);

  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.received_ > 0;}, 20.0, [&]() {h.publishGrid("A", grid);}));
  ASSERT_TRUE(h.first_.has_value());
  EXPECT_DOUBLE_EQ(h.first_->area_total, 60.0) << "the stamp-5 definition must be the one scored";
  EXPECT_EQ(h.first_->area.stamp.sec, 5);

  // Now that stamp 5 is accepted, an older arrival is ignored and an invalid
  // newer one is rejected, and neither changes what is scored.
  const std::size_t before = h.node_->stats().areas_rejected;
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 3));
  h.publishArea(invalidArea("area1", 20));
  ASSERT_TRUE(h.spinUntil([&]() {return h.node_->stats().areas_rejected > before;}, 10.0));
  h.spinFor(1.0, [&]() {h.publishGrid("A", grid);});
  EXPECT_DOUBLE_EQ(h.latest_.at("area1").area_total, 60.0);
  EXPECT_EQ(h.latest_.at("area1").area.stamp.sec, 5);
  EXPECT_GE(countLog("older than the definition held"), 1u);
}

TEST_F(NodeTest, DegenerateAreasBeforeTfNeverEvictTheOnlyValidDefinition)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);

  // No TF yet: one valid definition, then eight zero-area ones (three vertices
  // each, valid coordinates, collinear: one meridian is a great circle; points on
  // one parallel are not, they make a thin real triangle) of the same id and newer
  // stamps. The queue holds eight per id, so queuing them all evicted the valid
  // one and every survivor then failed projection.
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  for (int k = 0; k < 8; ++k) {
    SurveyArea flat_area = makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 10 + k);
    flat_area.polygon.points.resize(3);
    flat_area.polygon.points[1].latitude = flat_area.polygon.points[0].latitude + 1.0e-4;
    flat_area.polygon.points[1].longitude = flat_area.polygon.points[0].longitude;
    flat_area.polygon.points[2].latitude = flat_area.polygon.points[0].latitude + 2.0e-4;
    flat_area.polygon.points[2].longitude = flat_area.polygon.points[0].longitude;
    h.publishArea(flat_area);
  }
  ASSERT_TRUE(h.spinUntil([&]() {return h.node_->stats().areas_received == 9;}, 10.0));
  EXPECT_EQ(h.node_->stats().areas_rejected, 8u);

  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.received_ > 0;}, 20.0, [&]() {h.publishGrid("A", grid);}));
  ASSERT_TRUE(h.first_.has_value());
  EXPECT_DOUBLE_EQ(h.first_->area_total, 100.0);
  EXPECT_EQ(h.first_->area.stamp.sec, 1);
}

// The same burst near a pole (Copilot review of PR #166): the arrival check used to
// skip every polygon above 85 degrees, so degenerate polar definitions were queued
// and could evict a valid one before `earth` was known. They are now refused on
// arrival like any other, and nothing is evicted.
TEST_F(NodeTest, DegeneratePolarAreasAreRefusedOnArrivalAndEvictNothing)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);

  SurveyArea ring = makeArea("polar", {0, 0, 10, 10}, 0.5, 0.0, 1);
  ring.polygon.points.resize(4);
  const double lons[4] = {0.0, 90.0, 180.0, -90.0};
  for (int k = 0; k < 4; ++k) {
    ring.polygon.points[k].latitude = 89.5;
    ring.polygon.points[k].longitude = lons[k];
  }
  h.publishArea(ring);
  for (int k = 0; k < 8; ++k) {
    SurveyArea point = makeArea("polar", {0, 0, 10, 10}, 0.5, 0.0, 10 + k);
    point.polygon.points.resize(3);
    for (auto & v : point.polygon.points) {
      v.latitude = 89.9;
      v.longitude = 30.0;
    }
    h.publishArea(point);
  }
  ASSERT_TRUE(h.spinUntil([&]() {return h.node_->stats().areas_received == 9;}, 10.0));
  EXPECT_EQ(h.node_->stats().areas_rejected, 8u);
  EXPECT_EQ(countLog("polygon has zero area"), 8u);
  EXPECT_EQ(countLog("dropping the one with the lowest stamp"), 0u);
}

TEST_F(NodeTest, QueueOverflowDropsTheLowestStampAndSaysSo)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);

  // Before TF: the highest stamp (a 10 x 6 rectangle) arrives first, then eight
  // more with lower stamps: nine in all, one over the queue bound. The lowest
  // stamp goes (and is named); the arrival-order policy used to drop stamp 100.
  h.publishArea(makeArea("area1", {0, 0, 10, 6}, 0.5, 0.0, 100));
  for (int k = 1; k <= 8; ++k) {
    h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, k));
  }
  ASSERT_TRUE(h.spinUntil([&]() {return h.node_->stats().areas_received == 9;}, 10.0));
  EXPECT_GE(countLog("dropping the one with the lowest stamp (1000000000 ns)"), 1u);

  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.received_ > 0;}, 20.0, [&]() {h.publishGrid("A", grid);}));
  ASSERT_TRUE(h.first_.has_value());
  EXPECT_EQ(h.first_->area.stamp.sec, 100);
  EXPECT_DOUBLE_EQ(h.first_->area_total, 60.0);
}

TEST_F(NodeTest, AnUnsetStandardIsScoredAndPublishedNotRefused)
{
  const double nan = std::numeric_limits<double>::quiet_NaN();
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("nan_a", {0, 0, 10, 10}, nan, 0.0, 1));
  h.publishArea(makeArea("negative_b", {0, 0, 10, 10}, 0.5, -1.0, 1));
  h.publishArea(makeArea("zero", {0, 0, 10, 10}, 0.0, 0.0, 1));
  h.publishArea(makeArea("real", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.0f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        for (const char * id : {"nan_a", "negative_b", "zero", "real"}) {
          if (!h.latest_.count(id) || h.latest_.at(id).area_covered != 100.0) {
            return false;
          }
        }
        return true;
      }, 20.0, [&]() {h.publishGrid("A", grid);}));
  EXPECT_EQ(h.node_->stats().areas_rejected, 0u);
  for (const char * id : {"nan_a", "negative_b", "zero"}) {
    EXPECT_DOUBLE_EQ(h.latest_.at(id).area_meeting_standard, 0.0) << id;
    EXPECT_DOUBLE_EQ(h.latest_.at(id).sources[0].area_meeting_standard, 0.0) << id;
  }
  EXPECT_DOUBLE_EQ(h.latest_.at("real").area_meeting_standard, 100.0);
  EXPECT_EQ(countLog("Rejecting SurveyArea"), 0u);
}

TEST_F(NodeTest, MaxPassCellChecksRefusesTheAreaThatWouldExceedItAndNamesTheBudget)
{
  Harness::Options opt;
  opt.sources = {"A", "B"};
  opt.max_pass_cell_checks = 500;  // two sources: two 10 x 10 squares fit, a third does not
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("a1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  h.publishArea(makeArea("a2", {0, 0, 10, 10}, 0.5, 0.0, 1));
  h.publishArea(makeArea("a3", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.latest_.count("a1") && h.latest_.count("a2");}, 20.0,
      [&]() {h.publishGrid("A", grid);}));
  EXPECT_EQ(h.node_->stats().areas_rejected, 1u);
  EXPECT_EQ(countLog("max_pass_cell_checks=500"), 1u);
  EXPECT_EQ(countLog("2 source(s) allow at most 250 cell(s)"), 1u);
  EXPECT_EQ(h.latest_.count("a3"), 0u);
}

// Every source keeps every cell it has mapped until reset. Past max_held_cells
// nothing more is folded in and nothing is published (a score would only
// under-report from there), with an ERROR naming the parameter.
TEST_F(NodeTest, MaxHeldCellsStopsFoldingAndWithholdsWithAnError)
{
  Harness::Options opt;
  opt.sources = {"A"};
  opt.max_held_cells = 8192;  // two 64 x 64 blocks
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("a1", {0, 0, 10, 10}, 0.5, 0.0, 1));

  // One block, then a second: at the limit, not over it, so scoring goes on.
  const auto near = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.received_ > 0;}, 20.0, [&]() {h.publishGrid("A", near);}));
  const auto second = makeGrid("a/map", {200, 0, 210, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().grids_placed >= 2;}, 20.0,
      [&]() {h.publishGrid("A", second);}));
  EXPECT_EQ(h.node_->stats().withheld_held_limit, 0u);

  // A third block takes the sources over: withheld from the next tick on.
  const auto third = makeGrid("a/map", {400, 0, 410, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().withheld_held_limit > 0;}, 20.0,
      [&]() {h.publishGrid("A", third);}));
  const std::size_t published = h.node_->stats().assessments_published;
  const auto fourth = makeGrid("a/map", {600, 0, 610, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().grids_over_held_limit > 0;}, 20.0,
      [&]() {h.publishGrid("A", fourth);}));
  h.spinFor(0.5);
  EXPECT_EQ(h.node_->stats().assessments_published, published);
  EXPECT_GE(countLog("over max_held_cells=8192"), 1u);
}

TEST_F(NodeTest, StatusLineReportsTheLastAssessmentPassDuration)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("a1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  auto send = [&]() {h.publishGrid("A", grid);};
  ASSERT_TRUE(h.spinUntil([&]() {return h.received_ > 0;}, 20.0, send));
  // The status line comes every 10 s after activation.
  ASSERT_TRUE(h.spinUntil([&]() {return countLog("last assessment pass") >= 1;}, 20.0));
  EXPECT_GE(countLog(" s over "), 1u);
}

// Under use_sim_time with nobody publishing /clock the node clock stays at zero;
// the status line is timed on the steady clock, so it still comes every 10 s.
TEST_F(NodeTest, StatusLineComesUnderSimTimeBeforeTheClockStarts)
{
  Harness::Options opt;
  opt.sources = {"A"};
  opt.use_sim_time = true;
  Harness h(opt);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  EXPECT_TRUE(h.spinUntil([&]() {return countLog("Assessments:") >= 1;}, 20.0));
}

TEST_F(NodeTest, ConfigureRefusesAMaxPassCellChecksBelowTheSourceCount)
{
  rclcpp::NodeOptions options;
  options.arguments({"--ros-args", "-r", "__ns:=/t" + std::to_string(g_next_namespace++)});
  options.append_parameter_override("grid_topics", std::vector<std::string>{"/g", "/h"});
  options.append_parameter_override("max_pass_cell_checks", static_cast<int64_t>(1));
  auto node = std::make_shared<CoverageAssessmentNode>(options);
  EXPECT_EQ(node->configure().id(), State::PRIMARY_STATE_UNCONFIGURED);
  EXPECT_EQ(
    countLog("max_pass_cell_checks=1 must be at least the number of sources (2)"), 1u);
}

// 'grid' in namespace /tN and '/tN/grid' are one topic: two subscriptions to it
// would credit one boat's coverage to two sources.
TEST_F(NodeTest, ConfigureRefusesTwoGridTopicsThatResolveToOne)
{
  const std::string ns = "/t" + std::to_string(g_next_namespace++);
  rclcpp::NodeOptions options;
  options.arguments({"--ros-args", "-r", "__ns:=" + ns});
  options.append_parameter_override(
    "grid_topics", std::vector<std::string>{"grid", ns + "/grid"});
  auto node = std::make_shared<CoverageAssessmentNode>(options);
  EXPECT_EQ(node->configure().id(), State::PRIMARY_STATE_UNCONFIGURED);
  EXPECT_EQ(countLog("which both resolve to '" + ns + "/grid'"), 1u);
}

TEST_F(NodeTest, ConfigureRefusesAMaxAreaVerticesBelowThree)
{
  rclcpp::NodeOptions options;
  options.arguments({"--ros-args", "-r", "__ns:=/t" + std::to_string(g_next_namespace++)});
  options.append_parameter_override("grid_topics", std::vector<std::string>{"/g"});
  options.append_parameter_override("max_area_vertices", static_cast<int64_t>(2));
  auto node = std::make_shared<CoverageAssessmentNode>(options);
  EXPECT_EQ(node->configure().id(), State::PRIMARY_STATE_UNCONFIGURED);
  EXPECT_EQ(countLog("max_area_vertices=2 must be at least 3"), 1u);
}

// A definition with more vertices than max_area_vertices is refused on arrival;
// one at the limit is scored.
TEST_F(NodeTest, MaxAreaVerticesRefusesALargerPolygonOnArrival)
{
  Harness::Options opt;
  opt.sources = {"A"};
  opt.max_area_vertices = 4;
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  SurveyArea five = makeArea("five", {0, 0, 10, 10}, 0.5, 0.0, 1);
  geographic_msgs::msg::GeoPoint mid;  // a fifth vertex halfway along the last edge
  mid.latitude = 0.5 * (five.polygon.points[3].latitude + five.polygon.points[0].latitude);
  mid.longitude = 0.5 * (five.polygon.points[3].longitude + five.polygon.points[0].longitude);
  five.polygon.points.push_back(mid);
  h.publishArea(five);
  h.publishArea(makeArea("four", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.latest_.count("four") > 0;}, 20.0, [&]() {h.publishGrid("A", grid);}));
  EXPECT_EQ(h.latest_.count("five"), 0u);
  EXPECT_EQ(countLog("5 vertices, over max_area_vertices (4)"), 1u);
}

TEST_F(NodeTest, ConfigureRefusesAMaxHeldCellsBelowOne)
{
  rclcpp::NodeOptions options;
  options.arguments({"--ros-args", "-r", "__ns:=/t" + std::to_string(g_next_namespace++)});
  options.append_parameter_override("grid_topics", std::vector<std::string>{"/g"});
  options.append_parameter_override("max_held_cells", static_cast<int64_t>(0));
  auto node = std::make_shared<CoverageAssessmentNode>(options);
  EXPECT_EQ(node->configure().id(), State::PRIMARY_STATE_UNCONFIGURED);
  EXPECT_EQ(countLog("max_held_cells=0 must be at least 1"), 1u);
}

TEST_F(NodeTest, MaxAreasRefusesANewIdButStillUpdatesAHeldOne)
{
  Harness::Options opt;
  opt.sources = {"A"};
  opt.max_areas = 2;
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("a1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  h.publishArea(makeArea("a2", {0, 0, 10, 10}, 0.5, 0.0, 1));
  h.publishArea(makeArea("a3", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.latest_.count("a1") && h.latest_.count("a2");}, 20.0,
      [&]() {h.publishGrid("A", grid);}));
  EXPECT_EQ(h.node_->stats().areas_rejected, 1u);
  EXPECT_EQ(countLog("max_areas (2) areas are already held"), 1u);
  EXPECT_EQ(h.latest_.count("a3"), 0u);

  // A held id is still updated.
  h.publishArea(makeArea("a1", {0, 0, 10, 5}, 0.5, 0.0, 2));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.latest_.at("a1").area_total == 50.0;}, 20.0,
      [&]() {h.publishGrid("A", grid);}));
  EXPECT_EQ(h.latest_.count("a3"), 0u);
}

// ---- exception containment ----------------------------------------------------

TEST_F(NodeTest, ExceptionsInCallbacksAreContainedCountedAndTheNodeKeepsWorking)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  // The first call of each callback throws: a std::exception from the grid, a
  // non-std one from the survey area, a std::exception from the timer.
  std::map<std::string, int> calls;
  h.node_->setFaultInjectorForTest([&calls](const char * what) {
      const std::string name(what);
      if (calls[name]++ > 0) {
        return;
      }
      if (name == "survey_area callback") {
        throw 42;
      }
      throw std::runtime_error("injected " + name);
    });
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);

  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  const SurveyArea area = makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1);
  // The transient_local survey_area is delivered once; resend it so the second
  // delivery (which is not injected) defines the area.
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 100.0;
      }, 20.0, [&]() {
        h.publishArea(area);
        h.publishGrid("A", grid);
      }));
  EXPECT_GE(h.node_->stats().callback_exceptions, 3u)
    << "grid, survey_area and timer each threw once";
  EXPECT_GE(calls["grid callback"], 2);
  EXPECT_GE(calls["survey_area callback"], 2);
  EXPECT_GE(calls["assessment timer"], 2);
  EXPECT_GE(countLog("Unhandled exception"), 1u);
  EXPECT_GE(countLog("The node keeps running"), 1u);
}

TEST_F(NodeTest, AThrowWhileRegisteringANewAreaLeavesNoHalfRegisteredId)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  int registrations = 0;
  h.node_->setFaultInjectorForTest([&registrations](const char * what) {
      if (std::string(what) == "area registration" && registrations++ == 0) {
        throw std::runtime_error("injected area registration");
      }
    });
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  const SurveyArea area = makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1);
  // The first (transient_local) delivery throws in the middle of registering the
  // id; the resend defines it. A half-registered id would make every later tick throw.
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 100.0;
      }, 20.0, [&]() {
        h.publishArea(area);
        h.publishGrid("A", grid);
      }));
  EXPECT_EQ(h.node_->stats().callback_exceptions, 1u);
}

TEST_F(NodeTest, AThrowWhileProjectingAreasIsRetriedOnTheNextTick)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  int projections = 0;
  h.node_->setFaultInjectorForTest([&projections](const char * what) {
      if (std::string(what) == "area projection" && projections++ == 0) {
        throw std::runtime_error("injected area projection");
      }
    });
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  // The area is sent once only: if the failed projection cleared the dirty flag
  // the queued definition would never be projected and nothing would be scored.
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 100.0;
      }, 20.0, [&]() {h.publishGrid("A", grid);}));
  EXPECT_EQ(h.node_->stats().callback_exceptions, 1u);
  EXPECT_GE(projections, 2);
}

// ---- incompatible QoS is an ERROR naming the topic -------------------------------

TEST_F(NodeTest, IncompatibleQosPublishersAreReportedByTopic)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);

  // A volatile survey_area publisher cannot reach a transient_local subscription,
  // and a best-effort grid publisher cannot reach a reliable one.
  auto volatile_area = h.io_->create_publisher<SurveyArea>(
    h.prefix_ + "/survey_area", rclcpp::QoS(10).reliable().durability_volatile());
  auto best_effort_grid = h.io_->create_publisher<grid_map_msgs::msg::GridMap>(
    h.gridTopic("A"), rclcpp::QoS(10).best_effort());
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return countLog("'" + h.prefix_ + "/survey_area': a publisher offers a QoS incompatible") >=
               1 &&
               countLog("'" + h.gridTopic("A") + "': a publisher offers a QoS incompatible") >= 1;
      }, 20.0));
}

// ---- configure refusals and parameters ---------------------------------------

namespace
{

std::shared_ptr<CoverageAssessmentNode> makeNode(
  const std::vector<std::string> & topics, const std::vector<std::string> & names)
{
  rclcpp::NodeOptions options;
  options.arguments({"--ros-args", "-r", "__ns:=/t" + std::to_string(g_next_namespace++)});
  options.append_parameter_override("grid_topics", topics);
  options.append_parameter_override("source_names", names);
  return std::make_shared<CoverageAssessmentNode>(options);
}

}  // namespace

TEST_F(NodeTest, ConfigureFailsWithAReasonOnAnUnusableSourceList)
{
  {
    auto node = makeNode({}, {});
    EXPECT_EQ(node->configure().id(), State::PRIMARY_STATE_UNCONFIGURED);
    EXPECT_EQ(countLog("grid_topics is empty"), 1u);
  }
  {
    auto node = makeNode({"/x/grid", "/x/grid"}, {});
    EXPECT_EQ(node->configure().id(), State::PRIMARY_STATE_UNCONFIGURED);
    EXPECT_EQ(countLog("lists '/x/grid' and '/x/grid', which both resolve to '/x/grid'"), 1u);
    // A second attempt fails the same way and leaves nothing behind.
    EXPECT_EQ(node->configure().id(), State::PRIMARY_STATE_UNCONFIGURED);
  }
  {
    auto node = makeNode({"/x/grid", "/y/grid"}, {"only_one"});
    EXPECT_EQ(node->configure().id(), State::PRIMARY_STATE_UNCONFIGURED);
    EXPECT_EQ(countLog("source_names has 1 entries but grid_topics has 2"), 1u);
  }
  {
    auto node = makeNode({"/x/grid", "/y/grid"}, {"same", "same"});
    EXPECT_EQ(node->configure().id(), State::PRIMARY_STATE_UNCONFIGURED);
    EXPECT_EQ(countLog("source name 'same' is used by two sources"), 1u);
  }
  {
    // The control: the same shape with a usable list configures.
    auto node = makeNode({"/x/grid", "/y/grid"}, {"x", ""});
    EXPECT_EQ(node->configure().id(), State::PRIMARY_STATE_INACTIVE);
    EXPECT_EQ(node->cleanup().id(), State::PRIMARY_STATE_UNCONFIGURED);
  }
}

TEST_F(NodeTest, ConfigureRefusesAMaxAreasOutsideOneToAHundred)
{
  for (const int64_t bad : {0, -3, 101, 100000}) {
    rclcpp::NodeOptions options;
    options.arguments({"--ros-args", "-r", "__ns:=/t" + std::to_string(g_next_namespace++)});
    options.append_parameter_override("grid_topics", std::vector<std::string>{"/x/grid"});
    options.append_parameter_override("max_areas", bad);
    auto node = std::make_shared<CoverageAssessmentNode>(options);
    clearLog();
    EXPECT_EQ(node->configure().id(), State::PRIMARY_STATE_UNCONFIGURED) << bad;
    EXPECT_EQ(countLog("max_areas=" + std::to_string(bad) + " must be from 1 to 100"), 1u) << bad;
  }
  for (const int64_t good : {1, 20, 100}) {
    rclcpp::NodeOptions options;
    options.arguments({"--ros-args", "-r", "__ns:=/t" + std::to_string(g_next_namespace++)});
    options.append_parameter_override("grid_topics", std::vector<std::string>{"/x/grid"});
    options.append_parameter_override("max_areas", good);
    auto node = std::make_shared<CoverageAssessmentNode>(options);
    EXPECT_EQ(node->configure().id(), State::PRIMARY_STATE_INACTIVE) << good;
  }
}

TEST_F(NodeTest, ParametersReadAtConfigureAreReadOnly)
{
  auto node = makeNode({"/x/grid"}, {});
  for (const char * name : {"cell_size", "map_frame", "grid_topics", "source_names",
      "survey_area_topic", "assessment_period", "water_surface_frame", "water_surface_boat_frame",
      "water_surface_max_boat_distance", "water_surface_max_age", "max_raster_cells",
      "max_pass_cell_checks", "max_held_cells", "max_area_vertices", "max_areas"})
  {
    ASSERT_TRUE(node->has_parameter(name)) << name;
    EXPECT_TRUE(node->describe_parameter(name).read_only) << name;
  }
  EXPECT_FALSE(node->set_parameter(rclcpp::Parameter("cell_size", 2.0)).successful);
  ASSERT_EQ(node->configure().id(), State::PRIMARY_STATE_INACTIVE);
  EXPECT_FALSE(node->set_parameter(rclcpp::Parameter("cell_size", 2.0)).successful);
  EXPECT_DOUBLE_EQ(node->get_parameter("cell_size").as_double(), 1.0);
  ASSERT_EQ(node->cleanup().id(), State::PRIMARY_STATE_UNCONFIGURED);
  ASSERT_EQ(node->configure().id(), State::PRIMARY_STATE_INACTIVE);
  EXPECT_FALSE(node->set_parameter(rclcpp::Parameter("cell_size", 2.0)).successful);
}

TEST_F(NodeTest, ResolutionDifferingFromCellSizeWarnsOncePerSource)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 0.5, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().grids_placed >= 3;}, 20.0,
      [&]() {h.publishGrid("A", grid);}));
  EXPECT_EQ(countLog("differs from cell_size"), 1u);
  // The half-metre grid still scores on the 1 m lattice.
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 100.0;},
      20.0, [&]() {h.publishGrid("A", grid);}));
}

// ---- `~/reset` (cube_bathymetry#167) ------------------------------------------

namespace coverage_assessment
{
// Friend of the node: calls the `~/reset` handler directly, for the states in
// which the service itself does not exist.
struct CoverageAssessmentTestAccess
{
  static std::pair<bool, std::string> callResetHandler(CoverageAssessmentNode & n)
  {
    auto response = std::make_shared<std_srvs::srv::Trigger::Response>();
    n.onReset(response.get());
    return {response->success, response->message};
  }
};
}  // namespace coverage_assessment

using coverage_assessment::CoverageAssessmentTestAccess;

// The service empties every source's union without a lifecycle walk. The next tick
// publishes the zero (the assessment is forced even though nothing changed), the
// areas, their projections and the georeference are kept, the counters stay
// cumulative, and a grid that arrives afterwards is folded in normally.
TEST_F(NodeTest, ResetServiceEmptiesTheUnionAndKeepsAreasGeoreferenceAndCounters)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  // The first grid callback throws once, so callback_exceptions has something a
  // reset must not erase.
  int grid_calls = 0;
  h.node_->setFaultInjectorForTest([&grid_calls](const char * what) {
      if (std::string(what) == "grid callback" && grid_calls++ == 0) {
        throw std::runtime_error("injected");
      }
    });
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 100.0;
      }, 20.0, [&]() {h.publishGrid("A", grid);}));
  ASSERT_EQ(countLog("Raster georeference captured"), 1u);
  ASSERT_GT(h.node_->heldCellCount(), 0u);
  const auto before = h.node_->stats();
  ASSERT_GE(before.callback_exceptions, 1u);
  ASSERT_GE(before.grids_placed, 1u);
  ASSERT_GE(before.areas_received, 1u);

  const auto [ok, message] = h.callReset();
  ASSERT_TRUE(ok) << message;
  EXPECT_NE(message.find("cell(s) dropped from 1 source(s)"), std::string::npos) << message;
  EXPECT_NE(message.find("1 area(s)"), std::string::npos) << message;
  EXPECT_NE(message.find("node is active"), std::string::npos) << message;
  EXPECT_EQ(h.node_->heldCellCount(), 0u) << "the union survived the reset";

  // No grid is sent: the forced tick publishes the area with nothing covered.
  const std::size_t received = h.received_;
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.received_ > received && h.latest_.at("area1").area_covered == 0.0;}, 20.0));
  EXPECT_DOUBLE_EQ(h.latest_.at("area1").area_total, 100.0) << "the area is kept";
  EXPECT_DOUBLE_EQ(h.latest_.at("area1").area_meeting_standard, 0.0);
  EXPECT_DOUBLE_EQ(h.latest_.at("area1").sources[0].area_covered, 0.0);
  EXPECT_EQ(countLog("Raster georeference captured"), 1u)
    << "the georeference is kept, not captured again";

  const auto after = h.node_->stats();
  EXPECT_EQ(after.grids_placed, before.grids_placed) << "counters stay cumulative";
  EXPECT_EQ(after.areas_received, before.areas_received);
  EXPECT_EQ(after.callback_exceptions, before.callback_exceptions);

  // And the node works afterwards: a grid is folded in normally.
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.latest_.at("area1").area_covered == 100.0;}, 20.0,
      [&]() {h.publishGrid("A", grid);}));
  EXPECT_EQ(countLog("Raster georeference captured"), 1u);
}

// The reset empties the unions without a mutex because every callback of the node
// is in the one default mutually exclusive group that the single-threaded executor
// spins (see onReset). Pin that, and what the groups made by libraries for their own
// threads hold: nothing but a subscription to /tf, /tf_static or (use_sim_time)
// /clock, no service, client or timer. The control adds the kinds of group the audit
// exists to catch and checks they are reported.
namespace
{
struct GroupAudit
{
  int executor_groups = 0;
  int unspun_groups = 0;
  bool all_exclusive = true;
  bool executor_group_is_default = true;
  std::set<std::string> unspun_topics;
  std::size_t unspun_services_clients_timers = 0;
  /// Waitables in groups outside the executor that are not a QoS event handler of one
  /// of the subscriptions in those groups.
  std::size_t unspun_foreign_waitables = 0;
};

GroupAudit auditGroups(CoverageAssessmentNode & node)
{
  GroupAudit audit;
  const auto base = node.get_node_base_interface();
  std::set<const rclcpp::Waitable *> event_handlers;
  std::vector<const rclcpp::Waitable *> waitables;
  base->for_each_callback_group(
    [&](rclcpp::CallbackGroup::SharedPtr group) {
      audit.all_exclusive = audit.all_exclusive &&
      group->type() == rclcpp::CallbackGroupType::MutuallyExclusive;
      if (group->automatically_add_to_executor_with_node()) {
        ++audit.executor_groups;
        audit.executor_group_is_default = audit.executor_group_is_default &&
        group == base->get_default_callback_group();
        return;
      }
      ++audit.unspun_groups;
      group->collect_all_ptrs(
        [&](const rclcpp::SubscriptionBase::SharedPtr & sub) {
          audit.unspun_topics.insert(sub->get_topic_name());
          for (const auto & entry : sub->get_event_handlers()) {
            event_handlers.insert(entry.second.get());
          }
        },
        [&](const rclcpp::ServiceBase::SharedPtr &) {++audit.unspun_services_clients_timers;},
        [&](const rclcpp::ClientBase::SharedPtr &) {++audit.unspun_services_clients_timers;},
        [&](const rclcpp::TimerBase::SharedPtr &) {++audit.unspun_services_clients_timers;},
        // A waitable (an action server, say) is told apart from the QoS event handlers
        // of the subscriptions in the same groups, which are the only ones allowed.
        [&](const rclcpp::Waitable::SharedPtr & waitable) {
          waitables.push_back(waitable.get());
        });
    });
  for (const auto * waitable : waitables) {
    if (event_handlers.count(waitable) == 0) {
      ++audit.unspun_foreign_waitables;
    }
  }
  return audit;
}

// A waitable of no use: stands for an action server or any other waitable that a
// callback group outside the executor could hold.
//
// Rolling's rclcpp::Waitable makes the five wait-set and on-ready members pure and
// adds a pure get_timers(); Jazzy's has the five as virtuals with defaults and no
// get_timers(). Overriding the five builds on both; get_timers() carries no
// `override` because Jazzy has nothing to override.
class InertWaitable : public rclcpp::Waitable
{
public:
  void add_to_wait_set(rcl_wait_set_t &) override {}
  bool is_ready(const rcl_wait_set_t &) override {return false;}
  std::shared_ptr<void> take_data() override {return nullptr;}
  std::shared_ptr<void> take_data_by_entity_id(size_t) override {return nullptr;}
  void execute(const std::shared_ptr<void> &) override {}
  void set_on_ready_callback(std::function<void(size_t, int)>) override {}
  void clear_on_ready_callback() override {}
  std::vector<std::shared_ptr<rclcpp::TimerBase>> get_timers() const {return {};}
};
}  // namespace

TEST_F(NodeTest, CallbackGroupsHoldNothingButTfAndClockOutsideTheExecutor)
{
  for (const bool sim_time : {false, true}) {
    SCOPED_TRACE(sim_time ? "use_sim_time" : "wall clock");
    Harness::Options opt;
    opt.sources = {"A"};
    opt.use_sim_time = sim_time;
    Harness h(opt);
    h.publishCommonTf();
    ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
    ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
    const auto audit = auditGroups(*h.node_);
    EXPECT_EQ(audit.executor_groups, 1) << "the executor must spin exactly one callback group";
    EXPECT_TRUE(audit.executor_group_is_default);
    EXPECT_TRUE(audit.all_exclusive) << "no reentrant callback group";
    EXPECT_GE(audit.unspun_groups, 1) << "test setup: the TF listener's group was not found";
    EXPECT_EQ(audit.unspun_services_clients_timers, 0u);
    EXPECT_EQ(audit.unspun_foreign_waitables, 0u)
      << "a group outside the executor holds a waitable that is not a QoS event handler "
      "of one of its subscriptions";
    const std::set<std::string> allowed = {"/tf", "/tf_static", "/clock"};
    for (const auto & topic : audit.unspun_topics) {
      EXPECT_EQ(allowed.count(topic), 1u)
        << "a callback group outside the executor holds a subscription to '" << topic << "'";
    }
    EXPECT_EQ(audit.unspun_topics.count("/tf"), 1u);
    if (sim_time) {
      EXPECT_EQ(audit.unspun_topics.count("/clock"), 1u)
        << "test setup: under use_sim_time the clock group should be present";
    }
    EXPECT_EQ(h.node_->deactivate().id(), State::PRIMARY_STATE_INACTIVE);
    EXPECT_EQ(h.node_->cleanup().id(), State::PRIMARY_STATE_UNCONFIGURED);
  }
}

// rolker/unh_marine_autonomy#415 cause 14: on Rolling, `TransformListener(buffer, this)`
// compiles and converts the node pointer to `bool spin_thread`, so the listener makes
// a hidden node of its own and this node holds no /tf subscription at all; with
// spin_thread false instead, the subscriptions land in the default group that the
// executor spins. Either breaks the onReset design. Only this node's own callback
// groups are inspected, never the graph of the domain.
TEST_F(NodeTest, TfListenerSubscribesThroughThisNodeOnItsOwnThreadNotAHiddenNode)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);

  const auto base = h.node_->get_node_base_interface();
  std::map<std::string, std::vector<rclcpp::CallbackGroup::SharedPtr>> groups_of;
  base->for_each_callback_group(
    [&](rclcpp::CallbackGroup::SharedPtr group) {
      group->collect_all_ptrs(
        [&](const rclcpp::SubscriptionBase::SharedPtr & sub) {
          groups_of[sub->get_topic_name()].push_back(group);
        },
        [](const rclcpp::ServiceBase::SharedPtr &) {},
        [](const rclcpp::ClientBase::SharedPtr &) {},
        [](const rclcpp::TimerBase::SharedPtr &) {},
        [](const rclcpp::Waitable::SharedPtr &) {});
    });
  for (const std::string topic : {"/tf", "/tf_static"}) {
    SCOPED_TRACE(topic);
    ASSERT_EQ(groups_of.count(topic), 1u)
      << "this node holds no subscription to " << topic
      << ": the TF listener was built on a node of its own (#415 cause 14)";
    ASSERT_EQ(groups_of[topic].size(), 1u)
      << "this node holds more than one subscription to " << topic;
    EXPECT_NE(groups_of[topic].front().get(), base->get_default_callback_group().get())
      << "the TF listener's subscription is in the executor's default group "
      "(spin_thread false), not on a thread of its own";
    EXPECT_FALSE(groups_of[topic].front()->automatically_add_to_executor_with_node())
      << "the TF listener's group would be spun by the node's executor";
  }
  EXPECT_EQ(groups_of["/tf"].front().get(), groups_of["/tf_static"].front().get());
  EXPECT_EQ(h.node_->cleanup().id(), State::PRIMARY_STATE_UNCONFIGURED);
}

TEST_F(NodeTest, TheCallbackGroupAuditNoticesWhatItIsFor)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  const auto clean = auditGroups(*h.node_);
  ASSERT_EQ(clean.executor_groups, 1);

  auto reentrant = h.node_->create_callback_group(rclcpp::CallbackGroupType::Reentrant);
  auto own_thread = h.node_->create_callback_group(
    rclcpp::CallbackGroupType::MutuallyExclusive, false);
  auto timer = h.node_->create_wall_timer(std::chrono::hours(1), [] {}, own_thread);
  rclcpp::SubscriptionOptions options;
  options.callback_group = own_thread;
  auto sub = h.node_->create_subscription<grid_map_msgs::msg::GridMap>(
    "/grids_on_my_own_thread", 1, [](grid_map_msgs::msg::GridMap::ConstSharedPtr) {}, options);

  const auto audit = auditGroups(*h.node_);
  EXPECT_EQ(audit.executor_groups, 2);
  EXPECT_FALSE(audit.all_exclusive);
  EXPECT_EQ(audit.unspun_groups, clean.unspun_groups + 1);
  EXPECT_GE(audit.unspun_services_clients_timers, 1u);
  EXPECT_EQ(audit.unspun_topics.count("/grids_on_my_own_thread"), 1u);
  EXPECT_EQ(audit.unspun_foreign_waitables, 0u)
    << "the QoS event handlers of a subscription are not foreign";

  // A waitable that is not a subscription's event handler is reported.
  auto waitable = std::make_shared<InertWaitable>();
  h.node_->get_node_waitables_interface()->add_waitable(waitable, own_thread);
  EXPECT_EQ(auditGroups(*h.node_).unspun_foreign_waitables, 1u)
    << "a waitable outside the executor was not noticed";
  EXPECT_EQ(h.node_->cleanup().id(), State::PRIMARY_STATE_UNCONFIGURED);
}

// A tick returns before assessing whenever the water surface is unavailable, stale
// or too far, and it keeps "the last assessment" latched. A reset must not leave the
// OLD run's coverage on the latched `coverage_assessment` and `coverage_grid` topics
// for as long as that lasts: it publishes the emptied result itself, which does not
// depend on the surface height because nothing is held.
TEST_F(NodeTest, ResetPublishesTheEmptyResultWhileTheWaterSurfaceIsStale)
{
  Harness::Options opt;
  opt.sources = {"A"};
  opt.dynamic_tide = true;
  opt.max_age = 4.0;  // generous against a CI stall, as in the stale-tide test
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));

  bool tide_alive = true;
  bool send_grids = true;
  const auto small = makeGrid("a/map", {0, 0, 10, 4}, 1.0, flat(12.0f, 0.25f));
  auto each = [&]() {
      if (tide_alive) {
        h.publishTideNow();
      }
      if (send_grids) {
        h.publishGrid("A", small);
      }
    };
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 40.0;
      }, 20.0, each));
  // The tide stops and goes stale: the node keeps the 40 m2 assessment latched.
  tide_alive = false;
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().skipped_surface_stale > 0;}, 30.0, each));
  send_grids = false;
  h.spinFor(0.5, each);  // let a grid already in flight drain into the union
  ASSERT_GT(h.node_->heldCellCount(), 0u);
  ASSERT_DOUBLE_EQ(h.latest_.at("area1").area_covered, 40.0);
  const std::size_t received = h.received_;
  const auto grid_stamp = rclcpp::Time(h.last_coverage_grid_.header.stamp);

  const auto [ok, message] = h.callReset();
  ASSERT_TRUE(ok) << message;

  // The empty result arrives although the surface is still stale: the stale counter
  // keeps growing, so no tick assessed it.
  const uint64_t stale_at_reset = h.node_->stats().skipped_surface_stale;
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.received_ > received && h.latest_.at("area1").area_covered == 0.0;}, 10.0));
  EXPECT_DOUBLE_EQ(h.latest_.at("area1").area_total, 100.0);
  ASSERT_TRUE(h.spinUntil(
      [&]() {return rclcpp::Time(h.last_coverage_grid_.header.stamp) > grid_stamp;}, 10.0));
  grid_map::GridMap g;
  ASSERT_TRUE(grid_map::GridMapRosConverter::fromMessage(h.last_coverage_grid_, g));
  int ones = 0;
  for (grid_map::GridMapIterator it(g); !it.isPastEnd(); ++it) {
    ones += (g.at("meets_standard", *it) == 1.0f) ? 1 : 0;
  }
  EXPECT_EQ(ones, 0) << "the old run's coverage_grid is still latched";
  h.spinFor(0.5, each);
  EXPECT_GT(h.node_->stats().skipped_surface_stale, stale_at_reset)
    << "the surface must still be stale, or this test shows nothing";
  // A scoreboard starting now is handed the empty result, not the old one.
  const auto late = h.lateJoiner();
  ASSERT_EQ(late.count("area1"), 1u);
  EXPECT_DOUBLE_EQ(late.at("area1").area_covered, 0.0);
}

// The same for a node that is INACTIVE at reset time: its publishers cannot publish,
// so the old run's result stays latched, and the script then activates the node.
// The emptied result goes out on that activation, again with the surface still stale
// (so no tick assessed it).
TEST_F(NodeTest, ResetWhileInactivePublishesTheEmptyResultOnActivation)
{
  Harness::Options opt;
  opt.sources = {"A"};
  opt.dynamic_tide = true;
  opt.max_age = 4.0;
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));

  bool tide_alive = true;
  bool send_grids = true;
  const auto small = makeGrid("a/map", {0, 0, 10, 4}, 1.0, flat(12.0f, 0.25f));
  auto each = [&]() {
      if (tide_alive) {
        h.publishTideNow();
      }
      if (send_grids) {
        h.publishGrid("A", small);
      }
    };
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 40.0;
      }, 20.0, each));
  tide_alive = false;
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().skipped_surface_stale > 0;}, 30.0, each));
  send_grids = false;
  h.spinFor(0.5, each);
  ASSERT_GT(h.node_->heldCellCount(), 0u);
  ASSERT_EQ(h.node_->deactivate().id(), State::PRIMARY_STATE_INACTIVE);
  const std::size_t received = h.received_;
  const auto grid_stamp = rclcpp::Time(h.last_coverage_grid_.header.stamp);

  const auto [ok, message] = h.callReset();
  ASSERT_TRUE(ok) << message;
  EXPECT_NE(message.find("inactive"), std::string::npos) << message;
  h.spinFor(0.5, each);
  EXPECT_EQ(h.received_, received) << "an inactive node published";
  EXPECT_DOUBLE_EQ(h.latest_.at("area1").area_covered, 40.0);

  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  const uint64_t stale_at_activate = h.node_->stats().skipped_surface_stale;
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.received_ > received && h.latest_.at("area1").area_covered == 0.0;}, 10.0));
  EXPECT_DOUBLE_EQ(h.latest_.at("area1").area_total, 100.0);
  ASSERT_TRUE(h.spinUntil(
      [&]() {return rclcpp::Time(h.last_coverage_grid_.header.stamp) > grid_stamp;}, 10.0));
  grid_map::GridMap g;
  ASSERT_TRUE(grid_map::GridMapRosConverter::fromMessage(h.last_coverage_grid_, g));
  int ones = 0;
  for (grid_map::GridMapIterator it(g); !it.isPastEnd(); ++it) {
    ones += (g.at("meets_standard", *it) == 1.0f) ? 1 : 0;
  }
  EXPECT_EQ(ones, 0) << "the old run's coverage_grid is still latched";
  h.spinFor(0.5, each);
  EXPECT_GT(h.node_->stats().skipped_surface_stale, stale_at_activate)
    << "the surface must still be stale, or this test shows nothing";
  const auto late = h.lateJoiner();
  ASSERT_EQ(late.count("area1"), 1u);
  EXPECT_DOUBLE_EQ(late.at("area1").area_covered, 0.0);
  EXPECT_EQ(h.node_->deactivate().id(), State::PRIMARY_STATE_INACTIVE);
  EXPECT_EQ(h.node_->cleanup().id(), State::PRIMARY_STATE_UNCONFIGURED);
}

// A source whose latest grid could not be placed keeps that grid, to fold it in
// when its frame resolves. A reset that left it would bring the old session's
// cells back on the next tick.
TEST_F(NodeTest, ResetDropsAKeptUnplacedGridSoItsCellsDoNotReturn)
{
  Harness::Options opt;
  opt.sources = {"A", "C"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);  // c/map is not in TF
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid_a = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  const auto grid_c = makeGrid("c/map", {0, 0, 10, 5}, 1.0, flat(12.0f, 0.25f));
  // C's grid is sent until the node has flagged it as unplaced, then C goes silent.
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.node_->stats().grids_unplaced >= 1 && h.node_->stats().grids_placed >= 1;
      }, 20.0, [&]() {
        h.publishGrid("A", grid_a);
        if (h.node_->stats().grids_unplaced == 0) {
          h.publishGrid("C", grid_c);
        }
      }));
  h.spinFor(0.5);
  ASSERT_EQ(h.received_, 0u) << "test setup: C must be withholding the assessment";

  const auto [ok, message] = h.callReset();
  ASSERT_TRUE(ok) << message;

  // C's frame appears; nobody sends C's grid again. Without the reset of the kept
  // grid the retry would fold it in and credit C with 50.
  h.publishSourceFrame("c/map", 0.0, 0.0, 0.0);
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 100.0;
      }, 20.0, [&]() {h.publishGrid("A", grid_a);}));
  h.spinFor(1.0, [&]() {h.publishGrid("A", grid_a);});
  ASSERT_EQ(h.latest_.at("area1").sources.size(), 2u);
  EXPECT_DOUBLE_EQ(h.latest_.at("area1").sources[0].area_covered, 100.0);
  EXPECT_EQ(h.latest_.at("area1").sources[1].source, "C");
  EXPECT_DOUBLE_EQ(h.latest_.at("area1").sources[1].area_covered, 0.0)
    << "the kept grid of the old session came back";
}

// ---- the reset gate: grids from before a reset ------------------------------

// `msg` with header.stamp set, as the CUBE stamps its grid.
grid_map_msgs::msg::GridMap stamped(grid_map_msgs::msg::GridMap msg, const rclcpp::Time & t)
{
  msg.header.stamp = t;
  return msg;
}

// What the gate relies on: the CUBE stamps its grid with GridMap::setTimestamp
// (runGridPublishJob), and the converter carries that to header.stamp, the only
// stamp a grid_map_msgs/GridMap has.
TEST(GridStampContract, SetTimestampBecomesTheHeaderStamp)
{
  grid_map::GridMap g({"elevation"});
  g.setGeometry(grid_map::Length(4.0, 4.0), 1.0, grid_map::Position(0.0, 0.0));
  g.setTimestamp(1792760538952507477LL);
  const auto msg = grid_map::GridMapRosConverter::toMessage(g);
  EXPECT_EQ(rclcpp::Time(msg->header.stamp).nanoseconds(), 1792760538952507477LL);
}

// The race of the 2026-10-23 demo: grids the source published before its own reset
// are still queued when this node's reset runs, and the executor delivers them
// after it. They must not bring the old session's cells back. The reset handler is
// called directly, with the grids already published and not yet taken, so they are
// delivered after it exactly as on the executor. The first grid stamped after the
// reset is used and clears the gate; from there stamps are not looked at again.
TEST_F(NodeTest, GridsQueuedFromBeforeTheResetAreIgnoredAndTheNextFreshOneIsUsed)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto forty = makeGrid("a/map", {0, 0, 10, 4}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 40.0;
      }, 20.0, [&]() {h.publishGrid("A", stamped(forty, h.io_->now()));}));
  h.spinFor(0.3);
  ASSERT_EQ(h.node_->stats().grids_before_reset, 0u) << "no reset yet: nothing is gated";

  // The old session's latest grids, stamped before the reset, queued for the node.
  const auto whole = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  const rclcpp::Time before_reset = h.io_->now();
  for (int i = 0; i < 3; ++i) {
    h.publishGrid("A", stamped(whole, before_reset));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  const auto [ok, message] = CoverageAssessmentTestAccess::callResetHandler(*h.node_);
  ASSERT_TRUE(ok) << message;
  EXPECT_NE(message.find("a grid stamped at or before the reset is ignored"), std::string::npos)
    << message;
  ASSERT_EQ(h.node_->heldCellCount(), 0u);

  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().grids_before_reset >= 3u;}, 10.0));
  h.spinFor(0.5);
  EXPECT_EQ(h.node_->heldCellCount(), 0u) << "a grid from before the reset was folded in";
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.latest_.at("area1").area_covered == 0.0;}, 10.0));
  h.spinFor(0.5);
  EXPECT_DOUBLE_EQ(h.latest_.at("area1").area_covered, 0.0)
    << "the old session's coverage came back";
  const uint64_t ignored = h.node_->stats().grids_before_reset;
  const uint64_t placed = h.node_->stats().grids_placed;

  // A grid built after the reset is used, and only it: 50, not the old 40 or 100.
  const auto fifty = makeGrid("a/map", {0, 0, 10, 5}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.latest_.at("area1").area_covered == 50.0;}, 20.0,
      [&]() {h.publishGrid("A", stamped(fifty, h.io_->now()));}));
  EXPECT_GT(h.node_->stats().grids_placed, placed);
  EXPECT_EQ(h.node_->stats().grids_before_reset, ignored)
    << "a grid stamped after the reset was counted as one from before it";

  // The gate has cleared: one publisher's grids arrive in order, so nothing built
  // before the reset can follow a fresh one, and stamps are not looked at again.
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.latest_.at("area1").area_covered == 100.0;}, 20.0,
      [&]() {h.publishGrid("A", stamped(whole, before_reset));}));
  EXPECT_EQ(h.node_->stats().grids_before_reset, ignored);

  // The count is in the 10 s status line.
  const std::string needle = std::to_string(ignored) + " from before a reset ignored";
  EXPECT_TRUE(h.spinUntil([&]() {return countLog(needle) >= 1;}, 20.0)) << needle;
}

// Without a reset nothing about the stamps changes: an old stamp and a zero stamp
// are folded in as always. After a reset a zero stamp still is (it says nothing
// about when the grid was built, and the gate cannot judge it).
TEST_F(NodeTest, WithoutAResetStampsAreNotJudgedAndAZeroStampIsNeverGated)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  // Stamped an hour ago: a source on another clock, or a bag.
  const auto old = stamped(
    makeGrid("a/map", {0, 0, 10, 4}, 1.0, flat(12.0f, 0.25f)),
    h.io_->now() - rclcpp::Duration::from_seconds(3600.0));
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 40.0;
      }, 20.0, [&]() {h.publishGrid("A", old);}));
  const auto zero = makeGrid("a/map", {0, 0, 10, 6}, 1.0, flat(12.0f, 0.25f));
  ASSERT_EQ(rclcpp::Time(zero.header.stamp).nanoseconds(), 0);
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.latest_.at("area1").area_covered == 60.0;}, 20.0,
      [&]() {h.publishGrid("A", zero);}));
  EXPECT_EQ(h.node_->stats().grids_before_reset, 0u);

  const auto [ok, message] = h.callReset();
  ASSERT_TRUE(ok) << message;
  const auto seventy = makeGrid("a/map", {0, 0, 10, 7}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.latest_.at("area1").area_covered == 70.0;}, 20.0,
      [&]() {h.publishGrid("A", seventy);}));
  EXPECT_EQ(h.node_->stats().grids_before_reset, 0u);
}

// A reset while inactive arms the gate too (the grid subscriptions are not lifecycle
// managed: grids are folded in while inactive). A reconfigure builds the node from
// nothing, the gate included, and takes every grid as a fresh node does.
TEST_F(NodeTest, AResetWhileInactiveGatesAndAReconfigureClearsTheGate)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  const auto grid = makeGrid("a/map", {0, 0, 10, 4}, 1.0, flat(12.0f, 0.25f));
  // The georeference is captured by the first tick, so the node is activated once.
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  const auto old = stamped(grid, h.io_->now() - rclcpp::Duration::from_seconds(5.0));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->heldCellCount() > 0;}, 20.0, [&]() {h.publishGrid("A", old);}));
  ASSERT_EQ(h.node_->deactivate().id(), State::PRIMARY_STATE_INACTIVE);

  const auto [ok, message] = h.callReset();
  ASSERT_TRUE(ok) << message;
  EXPECT_NE(message.find("inactive"), std::string::npos) << message;
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().grids_before_reset >= 2u;}, 10.0,
      [&]() {h.publishGrid("A", old);}));
  EXPECT_EQ(h.node_->heldCellCount(), 0u) << "an inactive node folded in an old grid";

  ASSERT_EQ(h.node_->cleanup().id(), State::PRIMARY_STATE_UNCONFIGURED);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  EXPECT_EQ(h.node_->stats().grids_before_reset, 0u) << "the counters restart at configure";
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->heldCellCount() > 0;}, 20.0, [&]() {h.publishGrid("A", old);}))
    << "the gate survived a reconfigure";
  EXPECT_EQ(h.node_->stats().grids_before_reset, 0u);
}

// Under use_sim_time a simulation restart sets the clock back. Every stamp on the
// new timeline is then older than a reset made on the old one, so the gate would
// ignore the source for ever: when the node clock reads earlier than the gate, the
// gate is cleared with a WARN and the grids are used.
TEST_F(NodeTest, TheGateClearsWhenTheSimClockIsSetBack)
{
  Harness::Options opt;
  opt.sources = {"A"};
  opt.use_sim_time = true;
  Harness h(opt);
  auto clock_pub = h.io_->create_publisher<rosgraph_msgs::msg::Clock>("/clock", 10);
  auto set_clock = [&](double seconds) {
      rosgraph_msgs::msg::Clock c;
      c.clock = rclcpp::Time(static_cast<int64_t>(seconds * 1.0e9));
      clock_pub->publish(c);
    };
  auto sim = [](double seconds) {
      return rclcpp::Time(static_cast<int64_t>(seconds * 1.0e9), RCL_ROS_TIME);
    };
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->now().seconds() >= 999.0;}, 10.0, [&]() {set_clock(1000.0);}));
  const auto grid = makeGrid("a/map", {0, 0, 10, 4}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->heldCellCount() > 0;}, 20.0,
      [&]() {h.publishGrid("A", stamped(grid, sim(999.0)));}));

  const auto [ok, message] = h.callReset();
  ASSERT_TRUE(ok) << message;
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().grids_before_reset >= 1u;}, 10.0,
      [&]() {h.publishGrid("A", stamped(grid, sim(999.5)));}));
  ASSERT_EQ(h.node_->heldCellCount(), 0u);

  // The simulation restarts: the clock reads 10 s, the grids are stamped on it.
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->now().seconds() < 100.0;}, 10.0, [&]() {set_clock(10.0);}));
  // The gate itself first: it clears with its WARN, and the grid is not counted as
  // one from before the reset. The old timeline's grids still in flight are drained
  // first, so none of them is counted after the read.
  h.spinFor(0.3);
  const uint64_t ignored = h.node_->stats().grids_before_reset;
  ASSERT_TRUE(h.spinUntil(
      [&]() {return countLog("cannot be compared with the reset") >= 1u;}, 10.0,
      [&]() {h.publishGrid("A", stamped(grid, sim(10.0)));}))
    << "the gate kept ignoring the source after the clock was set back";
  h.spinFor(0.3);
  EXPECT_EQ(h.node_->stats().grids_before_reset, ignored)
    << "a grid of the new timeline was counted as one from before the reset";

  // Then placement. On Rolling, tf2 empties the static transform cache on a jump
  // back (Jazzy keeps it), so this node has lost the static transforms it got once
  // from /tf_static (a Rolling defect of the node, for #189). They are sent again
  // here so that the grids, now used, are placed on either distribution.
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->heldCellCount() > 0;}, 20.0,
      [&]() {
        set_clock(10.0);
        h.publishGrid("A", stamped(grid, sim(10.0)));
      })) << "a grid used after the gate cleared was not placed";
  EXPECT_EQ(h.node_->stats().grids_before_reset, ignored);
}

// A simulation restarted right after the reset: a grid of the old timeline is still
// queued when the clock moves back. It is stamped after the set-back clock, so it
// is from the old timeline and stays ignored; the set back alone does not clear the
// gate. A grid of the new timeline (stamped no later than the clock) clears it.
// Checked on the gate's counters and log, not on placement: on Rolling, tf2 empties
// the static transform cache on a jump back.
TEST_F(NodeTest, AnOldTimelineGridAfterTheSimClockIsSetBackIsStillIgnored)
{
  Harness::Options opt;
  opt.sources = {"A"};
  opt.use_sim_time = true;
  Harness h(opt);
  auto clock_pub = h.io_->create_publisher<rosgraph_msgs::msg::Clock>("/clock", 10);
  auto set_clock = [&](double seconds) {
      rosgraph_msgs::msg::Clock c;
      c.clock = rclcpp::Time(static_cast<int64_t>(seconds * 1.0e9));
      clock_pub->publish(c);
    };
  auto sim = [](double seconds) {
      return rclcpp::Time(static_cast<int64_t>(seconds * 1.0e9), RCL_ROS_TIME);
    };
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->now().seconds() >= 999.0;}, 10.0, [&]() {set_clock(1000.0);}));
  const auto grid = makeGrid("a/map", {0, 0, 10, 4}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->heldCellCount() > 0;}, 20.0,
      [&]() {h.publishGrid("A", stamped(grid, sim(999.0)));}));

  const auto [ok, message] = h.callReset();
  ASSERT_TRUE(ok) << message;
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->now().seconds() < 100.0;}, 10.0, [&]() {set_clock(10.0);}));
  // The old timeline's grids, stamped after the set-back clock and before the reset.
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().grids_before_reset >= 3u;}, 10.0,
      [&]() {h.publishGrid("A", stamped(grid, sim(999.5)));}))
    << "a grid of the old timeline cleared the gate after the clock was set back";
  h.spinFor(0.5);
  EXPECT_EQ(countLog("cannot be compared with the reset"), 0u)
    << "the gate cleared on a grid of the old timeline";
  EXPECT_EQ(h.node_->heldCellCount(), 0u) << "a grid of the old timeline was folded in";

  // The new timeline: stamped no later than the clock, it clears the gate.
  const uint64_t ignored = h.node_->stats().grids_before_reset;
  ASSERT_TRUE(h.spinUntil(
      [&]() {return countLog("cannot be compared with the reset") >= 1u;}, 10.0,
      [&]() {h.publishGrid("A", stamped(grid, sim(10.0)));}));
  h.spinFor(0.3);
  EXPECT_EQ(h.node_->stats().grids_before_reset, ignored)
    << "a grid of the new timeline was counted as one from before the reset";
}

// Under use_sim_time with /clock paused (or coarse) across the reset, the CUBE's last
// old grid can carry the very tick the scorer resets on. An old session's grid is
// stamped no later than the reset, so a grid stamped exactly at it is an old one: it
// is ignored and does not clear the gate. A grid stamped after it does. The clock is
// held at T throughout and never set back.
TEST_F(NodeTest, AGridStampedExactlyAtTheResetIsIgnored)
{
  Harness::Options opt;
  opt.sources = {"A"};
  opt.use_sim_time = true;
  Harness h(opt);
  auto clock_pub = h.io_->create_publisher<rosgraph_msgs::msg::Clock>("/clock", 10);
  auto sim = [](double seconds) {
      return rclcpp::Time(static_cast<int64_t>(seconds * 1.0e9), RCL_ROS_TIME);
    };
  rosgraph_msgs::msg::Clock tick;
  tick.clock = sim(1000.0);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->now().nanoseconds() == sim(1000.0).nanoseconds();}, 10.0,
      [&]() {clock_pub->publish(tick);}));
  const auto grid = makeGrid("a/map", {0, 0, 10, 4}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->heldCellCount() > 0;}, 20.0,
      [&]() {h.publishGrid("A", stamped(grid, sim(999.0)));}));

  const auto [ok, message] = h.callReset();
  ASSERT_TRUE(ok) << message;
  ASSERT_EQ(h.node_->now().nanoseconds(), sim(1000.0).nanoseconds())
    << "test setup: the clock must still read T at the reset";
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().grids_before_reset >= 3u;}, 10.0,
      [&]() {h.publishGrid("A", stamped(grid, sim(1000.0)));}))
    << "a grid stamped exactly at the reset was not judged an old one";
  h.spinFor(0.5);
  EXPECT_EQ(h.node_->heldCellCount(), 0u)
    << "a grid stamped exactly at the reset was folded in";

  // Stamped after T (the clock still reads T: no set back), it is fresh.
  const uint64_t ignored = h.node_->stats().grids_before_reset;
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->heldCellCount() > 0;}, 20.0,
      [&]() {h.publishGrid("A", stamped(grid, sim(1000.5)));}));
  EXPECT_EQ(h.node_->stats().grids_before_reset, ignored)
    << "a grid stamped after the reset was counted as one from before it";
  // The gate has cleared: a grid stamped at T is used from here on.
  const uint64_t placed = h.node_->stats().grids_placed;
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().grids_placed > placed;}, 20.0,
      [&]() {h.publishGrid("A", stamped(grid, sim(1000.0)));}));
  EXPECT_EQ(h.node_->stats().grids_before_reset, ignored);
}

// A scorer-only reset (the CUBE is not reset). The CUBE stamps its grid with the
// latest soundings message that changed its sheet, so a ping that changes no tile
// sends a grid with the old stamp: here the sheet last changed 90 s before the
// reset. Each such grid is ignored, with the WARN for a grid more than 60 s before
// the reset although the source is on the node's clock. The first grid stamped after
// the reset (a ping that changes a tile) is used, and the score restarts from that
// grid alone: the old session's cells do not come back with it.
TEST_F(NodeTest, AScorerOnlyResetIgnoresGridsWhoseSheetHasNotChangedSince)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto sheet = stamped(
    makeGrid("a/map", {0, 0, 10, 4}, 1.0, flat(12.0f, 0.25f)),
    h.io_->now() - rclcpp::Duration::from_seconds(90.0));
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 40.0;
      }, 20.0, [&]() {h.publishGrid("A", sheet);}));

  const auto [ok, message] = h.callReset();
  ASSERT_TRUE(ok) << message;
  // The CUBE keeps sending its unchanged sheet after the scorer's reset.
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().grids_before_reset >= 3u;}, 10.0,
      [&]() {h.publishGrid("A", sheet);}));
  EXPECT_EQ(h.node_->heldCellCount(), 0u) << "an unchanged sheet passed the gate";
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.latest_.at("area1").area_covered == 0.0;}, 10.0));
  EXPECT_GE(countLog("ignoring a grid stamped"), 1u)
    << "no WARN for a grid stamped more than 60 s before the reset";
  EXPECT_GE(countLog("its sheet has not changed since then"), 1u)
    << "the WARN does not name an unchanged sheet as a cause";
  const uint64_t ignored = h.node_->stats().grids_before_reset;

  // A ping changes a tile: the grid carries its stamp and the current window only.
  const auto window = makeGrid("a/map", {0, 5, 10, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.latest_.at("area1").area_covered == 50.0;}, 20.0,
      [&]() {h.publishGrid("A", stamped(window, h.io_->now()));}));
  h.spinFor(0.5);
  EXPECT_DOUBLE_EQ(h.latest_.at("area1").area_covered, 50.0)
    << "the old session's cells came back with the fresh grid";
  EXPECT_EQ(h.node_->stats().grids_before_reset, ignored);
}

// The gate is per source: a fresh grid of B clears B's gate only, and A's grids
// stamped before the reset go on being ignored until A sends a fresh one.
TEST_F(NodeTest, OneSourceClearingItsGateDoesNotClearAnothers)
{
  Harness::Options opt;
  opt.sources = {"A", "B"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  h.publishSourceFrame("b/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid_a = makeGrid("a/map", {0, 0, 10, 4}, 1.0, flat(12.0f, 0.25f));
  const auto grid_b = makeGrid("b/map", {0, 6, 10, 10}, 1.0, flat(12.0f, 0.25f));
  auto covered = [&](std::size_t i, double value) {
      const auto it = h.latest_.find("area1");
      return it != h.latest_.end() && it->second.sources.size() == 2 &&
             it->second.sources[i].area_covered == value;
    };
  ASSERT_TRUE(h.spinUntil(
      [&]() {return covered(0, 40.0) && covered(1, 40.0);}, 20.0,
      [&]() {
        h.publishGrid("A", stamped(grid_a, h.io_->now()));
        h.publishGrid("B", stamped(grid_b, h.io_->now()));
      }));

  const rclcpp::Time before_reset = h.io_->now() - rclcpp::Duration::from_seconds(1.0);
  const auto [ok, message] = h.callReset();
  ASSERT_TRUE(ok) << message;
  // B sends fresh grids, A only grids from before the reset; every ignored grid is A's.
  ASSERT_TRUE(h.spinUntil(
      [&]() {return covered(1, 40.0) && h.node_->stats().grids_before_reset >= 3u;}, 20.0,
      [&]() {
        h.publishGrid("B", stamped(grid_b, h.io_->now()));
        h.publishGrid("A", stamped(grid_a, before_reset));
      }));
  h.spinFor(0.5);
  EXPECT_TRUE(covered(0, 0.0)) << "B's fresh grid cleared A's gate";
  EXPECT_DOUBLE_EQ(h.latest_.at("area1").area_covered, 40.0);

  const uint64_t ignored = h.node_->stats().grids_before_reset;
  ASSERT_TRUE(h.spinUntil(
      [&]() {return covered(0, 40.0);}, 20.0,
      [&]() {h.publishGrid("A", stamped(grid_a, h.io_->now()));}));
  EXPECT_EQ(h.node_->stats().grids_before_reset, ignored);
}

// A grid stamped in the future (a source whose clock is ahead of this node's) is
// after the gate, so it clears the gate at once, and a grid stamped before
// the reset that follows it is folded in: the gate cannot protect against a source
// ahead of this clock. The reset WARNs when a source's latest grid is already ahead.
TEST_F(NodeTest, AFutureStampClearsTheGateAtOnce)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto forty = makeGrid("a/map", {0, 0, 10, 4}, 1.0, flat(12.0f, 0.25f));
  const auto ahead = stamped(forty, h.io_->now() + rclcpp::Duration::from_seconds(3600.0));
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 40.0;
      }, 20.0, [&]() {h.publishGrid("A", ahead);}));

  const rclcpp::Time before_reset = h.io_->now() - rclcpp::Duration::from_seconds(1.0);
  const auto [ok, message] = h.callReset();
  ASSERT_TRUE(ok) << message;
  EXPECT_GE(countLog("was stamped after this reset"), 1u)
    << "no WARN for a source whose latest grid is ahead of the reset";
  const auto whole = stamped(
    makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f)), before_reset);
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().grids_before_reset >= 1u;}, 10.0,
      [&]() {h.publishGrid("A", whole);}));
  EXPECT_EQ(h.node_->heldCellCount(), 0u);
  const uint64_t ignored = h.node_->stats().grids_before_reset;

  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.latest_.at("area1").area_covered == 40.0;}, 20.0,
      [&]() {h.publishGrid("A", ahead);}));
  // The gate is gone: the grid from before the reset is folded in.
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.latest_.at("area1").area_covered == 100.0;}, 20.0,
      [&]() {h.publishGrid("A", whole);}));
  EXPECT_EQ(h.node_->stats().grids_before_reset, ignored);
}

// A zero stamp passes an armed gate (the field test above shows that) and does not
// clear it: a grid stamped before the reset that follows is still ignored.
TEST_F(NodeTest, AZeroStampDoesNotClearTheGate)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto whole = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 100.0;
      }, 20.0, [&]() {h.publishGrid("A", stamped(whole, h.io_->now()));}));

  const rclcpp::Time before_reset = h.io_->now() - rclcpp::Duration::from_seconds(1.0);
  const auto [ok, message] = h.callReset();
  ASSERT_TRUE(ok) << message;
  const auto zero = makeGrid("a/map", {0, 0, 10, 4}, 1.0, flat(12.0f, 0.25f));
  ASSERT_EQ(rclcpp::Time(zero.header.stamp).nanoseconds(), 0);
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.latest_.at("area1").area_covered == 40.0;}, 20.0,
      [&]() {h.publishGrid("A", zero);}));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().grids_before_reset >= 2u;}, 10.0,
      [&]() {h.publishGrid("A", stamped(whole, before_reset));}))
    << "the zero-stamped grid cleared the gate";
  h.spinFor(0.5);
  EXPECT_DOUBLE_EQ(h.latest_.at("area1").area_covered, 40.0);
}

// A negative stamp is malformed: the gate does not judge it (nor clear on it), and
// the conversion rejects the grid per source, as before the gate existed. It is not
// an exception caught at the top of the callback.
TEST_F(NodeTest, ANegativeStampIsRejectedByTheConversionNotTheGate)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  const auto grid = makeGrid("a/map", {0, 0, 10, 4}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->heldCellCount() > 0;}, 20.0,
      [&]() {h.publishGrid("A", stamped(grid, h.io_->now()));}));

  const rclcpp::Time before_reset = h.io_->now() - rclcpp::Duration::from_seconds(1.0);
  const auto [ok, message] = h.callReset();
  ASSERT_TRUE(ok) << message;
  auto negative = grid;
  negative.header.stamp.sec = -1;
  negative.header.stamp.nanosec = 0;
  const uint64_t rejected = h.node_->stats().grids_rejected;
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().grids_rejected >= rejected + 2u;}, 10.0,
      [&]() {h.publishGrid("A", negative);}))
    << "a grid with a negative stamp was not rejected by the conversion";
  EXPECT_EQ(h.node_->stats().callback_exceptions, 0u)
    << "a negative stamp reached the callback's exception guard";
  EXPECT_GE(countLog("could not be converted"), 1u);
  EXPECT_EQ(h.node_->stats().grids_before_reset, 0u) << "the gate judged a negative stamp";
  // The gate is still armed: a grid from before the reset is ignored.
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().grids_before_reset >= 1u;}, 10.0,
      [&]() {h.publishGrid("A", stamped(grid, before_reset));}))
    << "the negative stamp cleared the gate";
  EXPECT_EQ(h.node_->heldCellCount(), 0u);
}

// A grid stamped after the reset that then fails the conversion is not used, so it
// neither clears the gate (a grid from before the reset that follows it is still
// ignored) nor counts as the source's latest stamp (its stamp, an hour ahead, does not
// make the next reset report the source as ahead of this node's clock).
TEST_F(NodeTest, AFreshGridThatFailsTheConversionDoesNotClearTheGate)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  const auto grid = makeGrid("a/map", {0, 0, 10, 4}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->heldCellCount() > 0;}, 20.0,
      [&]() {h.publishGrid("A", stamped(grid, h.io_->now()));}));

  const rclcpp::Time before_reset = h.io_->now() - rclcpp::Duration::from_seconds(1.0);
  const auto [ok, message] = h.callReset();
  ASSERT_TRUE(ok) << message;
  auto broken = stamped(grid, h.io_->now() + rclcpp::Duration::from_seconds(3600.0));
  broken.layers.push_back("no_data");  // more layers than data: the conversion fails
  const uint64_t rejected = h.node_->stats().grids_rejected;
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().grids_rejected >= rejected + 2u;}, 10.0,
      [&]() {h.publishGrid("A", broken);}))
    << "test setup: the grid must fail the conversion";
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().grids_before_reset >= 1u;}, 10.0,
      [&]() {h.publishGrid("A", stamped(grid, before_reset));}))
    << "a fresh grid that failed the conversion cleared the gate";
  h.spinFor(0.3);
  EXPECT_EQ(h.node_->heldCellCount(), 0u);

  const auto [ok2, message2] = h.callReset();
  ASSERT_TRUE(ok2) << message2;
  EXPECT_EQ(countLog("was stamped after this reset"), 0u)
    << "the stamp of a grid that failed the conversion was taken as the source's latest";
}

// Past max_held_cells the node withholds, fail closed, "until reset". The reset
// service is such a reset: the latch clears and assessments resume.
TEST_F(NodeTest, ResetClearsTheHeldLimitAndAssessmentsResume)
{
  Harness::Options opt;
  opt.sources = {"A"};
  opt.max_held_cells = 8192;  // two 64 x 64 blocks
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("a1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto near = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  const auto second = makeGrid("a/map", {200, 0, 210, 10}, 1.0, flat(12.0f, 0.25f));
  const auto third = makeGrid("a/map", {400, 0, 410, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().grids_placed >= 2;}, 20.0, [&]() {
        h.publishGrid("A", near);
        h.publishGrid("A", second);
      }));
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().withheld_held_limit > 0;}, 20.0,
      [&]() {h.publishGrid("A", third);}));
  const std::size_t published = h.node_->stats().assessments_published;
  h.spinFor(0.5);
  ASSERT_EQ(h.node_->stats().assessments_published, published)
    << "test setup: the node must be withholding";
  EXPECT_GE(countLog("~/reset service"), 1u) << "the ERROR names the service as the cure";

  const auto [ok, message] = h.callReset();
  ASSERT_TRUE(ok) << message;
  EXPECT_EQ(h.node_->heldCellCount(), 0u);
  // The forced first tick after the reset publishes the empty union; then the
  // folded grid is scored.
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.node_->stats().assessments_published > published &&
               h.latest_.count("a1") && h.latest_.at("a1").area_covered == 100.0;
      }, 20.0, [&]() {h.publishGrid("A", near);}));
}

// The gate and the latch together: the grids that filled max_held_cells, still
// queued from before the reset, are ignored, so they cannot fill the emptied union
// and latch the limit again; the first fresh grid is folded in and assessed.
TEST_F(NodeTest, GridsFromBeforeTheResetDoNotLatchTheHeldLimitAgain)
{
  Harness::Options opt;
  opt.sources = {"A"};
  opt.max_held_cells = 8192;  // two 64 x 64 blocks
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("a1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto near = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  const auto second = makeGrid("a/map", {200, 0, 210, 10}, 1.0, flat(12.0f, 0.25f));
  const auto third = makeGrid("a/map", {400, 0, 410, 10}, 1.0, flat(12.0f, 0.25f));
  const rclcpp::Time old_stamp = h.io_->now();
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().withheld_held_limit > 0;}, 20.0, [&]() {
        h.publishGrid("A", stamped(near, old_stamp));
        h.publishGrid("A", stamped(second, old_stamp));
        h.publishGrid("A", stamped(third, old_stamp));
      }));

  const auto [ok, message] = h.callReset();
  ASSERT_TRUE(ok) << message;
  // The old session's grids keep arriving after the reset, all three that latched the
  // limit (more than the two-block budget); none is folded in.
  ASSERT_TRUE(h.spinUntil(
      [&]() {return h.node_->stats().grids_before_reset >= 6u;}, 10.0, [&]() {
        h.publishGrid("A", stamped(near, old_stamp));
        h.publishGrid("A", stamped(second, old_stamp));
        h.publishGrid("A", stamped(third, old_stamp));
      }));
  h.spinFor(0.5);
  EXPECT_EQ(h.node_->heldCellCount(), 0u) << "a grid from before the reset was folded in";
  const uint64_t withheld = h.node_->stats().withheld_held_limit;
  const uint64_t published = h.node_->stats().assessments_published;
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.node_->stats().assessments_published > published &&
               h.latest_.count("a1") && h.latest_.at("a1").area_covered == 100.0;
      }, 20.0, [&]() {h.publishGrid("A", stamped(near, h.io_->now()));}))
    << "assessments did not resume after the reset";
  EXPECT_EQ(h.node_->stats().withheld_held_limit, withheld)
    << "the held limit latched again after the reset";
}

// The service keeps the captured georeference, so a node that withholds because
// the map frame moved is NOT recovered by it: it refuses, says why and points at
// the lifecycle walk, and leaves the union alone.
TEST_F(NodeTest, ResetIsRefusedWhenTheMapFrameHasMoved)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  auto send = [&]() {h.publishGrid("A", grid);};
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 100.0;
      }, 20.0, send));
  const std::size_t held = h.node_->heldCellCount();
  ASSERT_GT(held, 0u);

  const Eigen::Isometry3d moved =
    earthFromEnu(kLat0, kLon0, 0.0) * Eigen::Isometry3d(Eigen::Translation3d(5.0, 0.0, 0.0));
  h.static_tf_->sendTransform(transformMsg("earth", "map", moved));
  ASSERT_TRUE(h.spinUntil([&]() {return h.node_->stats().withheld_map_moved >= 1;}, 20.0, send));

  const auto [ok, message] = h.callReset();
  EXPECT_FALSE(ok);
  EXPECT_NE(message.find("moved"), std::string::npos) << message;
  EXPECT_NE(message.find("lifecycle walk"), std::string::npos) << message;
  EXPECT_NE(message.find("Nothing was changed"), std::string::npos) << message;
  EXPECT_EQ(h.node_->heldCellCount(), held) << "a refusal must leave the union alone";
  EXPECT_GE(countLog("the ~/reset service refuses"), 1u)
    << "the map-moved ERROR must say the service refuses in this state";
}

// The latch only updates on ticks, so while the node is deactivated a moved map
// frame is not yet latched: the service still looks at the live transform.
TEST_F(NodeTest, ResetIsRefusedWhenTheMapFrameMovedButTheLatchIsNotSetYet)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 100.0;
      }, 20.0, [&]() {h.publishGrid("A", grid);}));
  ASSERT_EQ(h.node_->deactivate().id(), State::PRIMARY_STATE_INACTIVE);  // no more ticks
  const std::size_t held = h.node_->heldCellCount();
  ASSERT_GT(held, 0u);

  const Eigen::Isometry3d moved =
    earthFromEnu(kLat0, kLon0, 0.0) * Eigen::Isometry3d(Eigen::Translation3d(5.0, 0.0, 0.0));
  h.static_tf_->sendTransform(transformMsg("earth", "map", moved));
  h.spinFor(0.7);
  ASSERT_EQ(h.node_->stats().withheld_map_moved, 0u) << "test setup: nothing has latched it";

  const auto [ok, message] = h.callReset();
  EXPECT_FALSE(ok) << "the live map frame has moved: " << message;
  EXPECT_NE(message.find("lifecycle walk"), std::string::npos) << message;
  EXPECT_EQ(h.node_->heldCellCount(), held);
}

// Before the first georeference capture raster_from_earth_ is the identity: a
// comparison against it would latch a false "map moved" and refuse a reset that
// has nothing to protect. TF is present but the node has not ticked yet (it is
// only configured), so the capture has not happened; the reset goes through, says
// the node is inactive, and the node then works normally.
TEST_F(NodeTest, ResetBeforeTheFirstGeoreferenceIsNotRefused)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  h.spinFor(0.7);  // let the TF reach the node's buffer

  const auto [ok, message] = h.callReset();
  EXPECT_TRUE(ok) << message;
  EXPECT_NE(message.find("node is inactive"), std::string::npos) << message;

  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 100.0;
      }, 20.0, [&]() {h.publishGrid("A", grid);}));
  EXPECT_EQ(h.node_->stats().withheld_map_moved, 0u);
}

// "Service absent" reads "not configured": created by configure, there in inactive
// and active, gone after cleanup and shutdown. A service is not state-gated, so the
// handler refuses on its own when nothing is configured.
TEST_F(NodeTest, ResetServiceExistsOnlyWhileConfiguredAndRefusesWhenNot)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  EXPECT_TRUE(h.waitForResetService(false)) << "no service before configure";

  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  EXPECT_TRUE(h.waitForResetService(true)) << "inactive";
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  EXPECT_TRUE(h.waitForResetService(true)) << "active";
  ASSERT_EQ(h.node_->deactivate().id(), State::PRIMARY_STATE_INACTIVE);
  ASSERT_EQ(h.node_->cleanup().id(), State::PRIMARY_STATE_UNCONFIGURED);
  EXPECT_TRUE(h.waitForResetService(false)) << "no service after cleanup";

  const auto [ok, message] = CoverageAssessmentTestAccess::callResetHandler(*h.node_);
  EXPECT_FALSE(ok);
  EXPECT_NE(message.find("not configured"), std::string::npos) << message;

  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  EXPECT_TRUE(h.waitForResetService(true)) << "back after a second configure";
  ASSERT_EQ(h.node_->shutdown().id(), State::PRIMARY_STATE_FINALIZED);
  EXPECT_TRUE(h.waitForResetService(false)) << "no service after shutdown";
}

// An exception inside the handler is contained like one in any callback: counted,
// logged, returned to the caller as the reason, and the state is left as it was.
TEST_F(NodeTest, AnExceptionInTheResetServiceIsContainedAndReported)
{
  Harness::Options opt;
  opt.sources = {"A"};
  Harness h(opt);
  h.publishCommonTf();
  h.publishSourceFrame("a/map", 0.0, 0.0, 0.0);
  ASSERT_EQ(h.node_->configure().id(), State::PRIMARY_STATE_INACTIVE);
  h.node_->setFaultInjectorForTest([](const char * what) {
      if (std::string(what) == "reset service") {
        throw std::runtime_error("injected reset fault");
      }
    });
  ASSERT_EQ(h.node_->activate().id(), State::PRIMARY_STATE_ACTIVE);
  h.publishArea(makeArea("area1", {0, 0, 10, 10}, 0.5, 0.0, 1));
  const auto grid = makeGrid("a/map", {0, 0, 10, 10}, 1.0, flat(12.0f, 0.25f));
  ASSERT_TRUE(h.spinUntil(
      [&]() {
        return h.latest_.count("area1") && h.latest_.at("area1").area_covered == 100.0;
      }, 20.0, [&]() {h.publishGrid("A", grid);}));
  const std::size_t held = h.node_->heldCellCount();
  const uint64_t exceptions = h.node_->stats().callback_exceptions;

  const auto [ok, message] = h.callReset();
  EXPECT_FALSE(ok);
  EXPECT_NE(message.find("injected reset fault"), std::string::npos) << message;
  EXPECT_EQ(h.node_->stats().callback_exceptions, exceptions + 1);
  EXPECT_EQ(h.node_->heldCellCount(), held);
  EXPECT_EQ(h.node_->get_current_state().id(), State::PRIMARY_STATE_ACTIVE);
}
