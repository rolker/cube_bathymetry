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

// The grid publish split of the live node (publish_thread): tile snapshots taken
// on the soundings thread, and the GridMap built and serialised from them on a
// CoalescingWorker thread.
//
//  - CoalescingWorker: runs jobs, merges a job into the one still waiting, drops
//    the waiting one and waits for the running one on quiesce, survives a throw,
//    and stops cleanly.
//  - snapshotsToGridMap gives exactly the map the pre-split projection gave (a
//    copy of that code is the reference here), from the sparse snapshot.
//  - The stress case ingests soundings into a sheet on one thread while the
//    worker projects and serialises snapshots of it on another, and checks every
//    map the worker made equals the single-threaded projection of the sheet at
//    the moment of its snapshot. Built with -fsanitize=thread it is the data-race
//    check (see the commit for how it was run).
//  - The timing case reports what each step costs, at a demo-sized sheet when
//    CUBE_PUBLISH_BENCH_CELLS asks for one.

#include <gtest/gtest.h>

#include <Eigen/Geometry>

#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "grid_map_core/GridMap.hpp"
#include "grid_map_msgs/msg/grid_map.hpp"
#include "grid_map_ros/grid_map_ros.hpp"
#include "rclcpp/serialization.hpp"

#include "cube_bathymetry/coalescing_worker.h"
#include "cube_bathymetry/geo_map_sheet.h"
#include "cube_bathymetry/geo_sounding.h"
#include "cube_bathymetry/grid_projection.h"
#include "marine_autonomy/gggs.h"
#include "marine_autonomy/gz4d_geo.h"

namespace
{

using Clock = std::chrono::steady_clock;

double since(Clock::time_point t0)
{
  return std::chrono::duration<double>(Clock::now() - t0).count();
}

// A gate a job can block on, so a test controls when the worker is busy.
class Gate
{
public:
  void open()
  {
    std::lock_guard<std::mutex> l(m_);
    open_ = true;
    cv_.notify_all();
  }
  void wait()
  {
    std::unique_lock<std::mutex> l(m_);
    cv_.wait(l, [this]() {return open_;});
  }

private:
  std::mutex m_;
  std::condition_variable cv_;
  bool open_ = false;
};

// Opens a gate when it goes out of scope. Declared after the worker, so
// destroyed before it: a fatal ASSERT that returns while a job waits on the
// gate opens it before the worker's destructor joins that job, instead of
// hanging there.
struct OpenOnExit
{
  Gate & gate;
  ~OpenOnExit() {gate.open();}
};

template<typename Pred>
bool waitFor(Pred pred, std::chrono::milliseconds limit = std::chrono::milliseconds(5000))
{
  const auto end = Clock::now() + limit;
  while (!pred()) {
    if (Clock::now() > end) {
      return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return true;
}

struct Job
{
  std::vector<int> ids;
  std::shared_ptr<Gate> gate;   // the run waits on it when set
};

void mergeJobs(Job & waiting, Job && newer)
{
  waiting.ids.insert(waiting.ids.end(), newer.ids.begin(), newer.ids.end());
  if (newer.gate) {
    waiting.gate = newer.gate;
  }
}

}  // namespace

TEST(CoalescingWorker, RunsWhatIsSubmitted)
{
  std::mutex m;
  std::vector<int> ran;
  cube::CoalescingWorker<Job> worker(
    [&](Job & j) {
      std::lock_guard<std::mutex> l(m);
      ran.insert(ran.end(), j.ids.begin(), j.ids.end());
    }, mergeJobs);
  for (int i = 0; i < 5; ++i) {
    worker.submit(Job{{i}, nullptr});
    ASSERT_TRUE(waitFor([&]() {return worker.idle();}));
  }
  std::lock_guard<std::mutex> l(m);
  EXPECT_EQ(ran, (std::vector<int>{0, 1, 2, 3, 4}));
  EXPECT_EQ(worker.completed(), 5u);
  EXPECT_EQ(worker.merged(), 0u);
}

// While a job runs, the next waits; a third merges into it rather than queueing.
TEST(CoalescingWorker, MergesIntoTheWaitingJob)
{
  std::mutex m;
  std::vector<std::vector<int>> runs;
  std::atomic<bool> started{false};
  cube::CoalescingWorker<Job> worker(
    [&](Job & j) {
      started = true;
      if (j.gate) {
        j.gate->wait();
      }
      std::lock_guard<std::mutex> l(m);
      runs.push_back(j.ids);
    }, mergeJobs);
  auto gate = std::make_shared<Gate>();
  OpenOnExit open_on_exit{*gate};
  EXPECT_FALSE(worker.submit(Job{{1}, gate}));
  ASSERT_TRUE(waitFor([&]() {return started.load();}));
  EXPECT_FALSE(worker.submit(Job{{2}, nullptr})) << "the first waiting job is not a merge";
  EXPECT_TRUE(worker.submit(Job{{3}, nullptr}));
  EXPECT_TRUE(worker.submit(Job{{4}, nullptr}));
  gate->open();
  ASSERT_TRUE(waitFor([&]() {return worker.idle();}));
  std::lock_guard<std::mutex> l(m);
  ASSERT_EQ(runs.size(), 2u);
  EXPECT_EQ(runs[0], (std::vector<int>{1}));
  EXPECT_EQ(runs[1], (std::vector<int>{2, 3, 4})) << "nothing a merge keeps is lost";
  EXPECT_EQ(worker.merged(), 2u);
}

// quiesce drops the waiting job and returns only once the running one is done.
TEST(CoalescingWorker, QuiesceDropsTheWaitingJobAndWaitsForTheRunningOne)
{
  std::atomic<int> runs{0};
  std::atomic<bool> started{false};
  std::atomic<bool> finished{false};
  cube::CoalescingWorker<Job> worker(
    [&](Job & j) {
      started = true;
      if (j.gate) {
        j.gate->wait();
      }
      ++runs;
      finished = true;
    }, mergeJobs);
  auto gate = std::make_shared<Gate>();
  OpenOnExit open_on_exit{*gate};
  worker.submit(Job{{1}, gate});
  ASSERT_TRUE(waitFor([&]() {return started.load();}));
  worker.submit(Job{{2}, nullptr});

  std::atomic<bool> quiesced{false};
  bool dropped = false;
  std::thread t([&]() {
      dropped = worker.quiesce();
      quiesced = true;
    });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_FALSE(quiesced.load()) << "quiesce returned while a job was still running";
  gate->open();
  t.join();
  EXPECT_TRUE(finished.load());
  EXPECT_TRUE(dropped);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  EXPECT_EQ(runs.load(), 1) << "the dropped job must not run";
  EXPECT_EQ(worker.dropped(), 1u);
  EXPECT_FALSE(worker.quiesce()) << "nothing waiting the second time";

  worker.submit(Job{{3}, nullptr});
  ASSERT_TRUE(waitFor([&]() {return runs.load() == 2;})) << "it still runs after a quiesce";
}

// drain runs the waiting job too, and returns only once both are done.
TEST(CoalescingWorker, DrainRunsTheWaitingJobAndWaitsForBoth)
{
  std::mutex m;
  std::vector<int> ran;
  std::atomic<bool> started{false};
  cube::CoalescingWorker<Job> worker(
    [&](Job & j) {
      started = true;
      if (j.gate) {
        j.gate->wait();
      }
      std::lock_guard<std::mutex> l(m);
      ran.insert(ran.end(), j.ids.begin(), j.ids.end());
    }, mergeJobs);
  auto gate = std::make_shared<Gate>();
  OpenOnExit open_on_exit{*gate};
  worker.submit(Job{{1}, gate});
  ASSERT_TRUE(waitFor([&]() {return started.load();}));
  worker.submit(Job{{2}, nullptr});

  std::atomic<bool> drained{false};
  std::thread t([&]() {
      worker.drain();
      drained = true;
    });
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  EXPECT_FALSE(drained.load()) << "drain returned while a job was still running";
  gate->open();
  t.join();
  EXPECT_TRUE(worker.idle());
  {
    std::lock_guard<std::mutex> l(m);
    EXPECT_EQ(ran, (std::vector<int>{1, 2})) << "the waiting job must run, not be dropped";
  }
  EXPECT_EQ(worker.dropped(), 0u);
  worker.drain();   // idle: returns at once

  worker.stop();
  worker.drain();   // stopped: returns at once
}

TEST(CoalescingWorker, AThrowDoesNotEndTheThread)
{
  std::atomic<int> runs{0};
  cube::CoalescingWorker<Job> worker(
    [&](Job & j) {
      ++runs;
      if (j.ids.at(0) == 1) {
        throw std::runtime_error("boom");
      }
    }, mergeJobs);
  worker.submit(Job{{1}, nullptr});
  ASSERT_TRUE(waitFor([&]() {return worker.completed() == 1;}));
  worker.submit(Job{{2}, nullptr});
  ASSERT_TRUE(waitFor([&]() {return worker.completed() == 2;}));
  EXPECT_EQ(runs.load(), 2);
  EXPECT_EQ(worker.failed(), 1u);
}

// stop() waits for the running job, drops the waiting one, and is idempotent;
// a submit afterwards is dropped. The destructor does the same.
TEST(CoalescingWorker, StopFinishesTheRunningJobAndDropsTheRest)
{
  std::atomic<int> runs{0};
  std::atomic<bool> started{false};
  auto gate = std::make_shared<Gate>();
  auto worker = std::make_unique<cube::CoalescingWorker<Job>>(
    [&](Job & j) {
      started = true;
      if (j.gate) {
        j.gate->wait();
      }
      ++runs;
    }, mergeJobs);
  OpenOnExit open_on_exit{*gate};
  worker->submit(Job{{1}, gate});
  ASSERT_TRUE(waitFor([&]() {return started.load();}));
  worker->submit(Job{{2}, nullptr});
  std::thread opener([&]() {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      gate->open();
    });
  worker->stop();
  opener.join();
  EXPECT_EQ(runs.load(), 1);
  worker->stop();
  EXPECT_FALSE(worker->submit(Job{{3}, nullptr}));
  worker.reset();
  EXPECT_EQ(runs.load(), 1);
}

namespace
{

constexpr double kLat = 43.07;
constexpr double kLon = -70.76;

Eigen::Isometry3d mapFromEarth()
{
  // map frame at (kLat, kLon) with an arbitrary rotation, as in the
  // publish-equivalence test: a transpose bug cannot hide behind identity.
  const gz4d::GeoPointECEF origin(gz4d::GeoPointLatLongDegrees(kLat, kLon, 0.0));
  Eigen::Isometry3d t = Eigen::Isometry3d::Identity();
  t.linear() = (Eigen::AngleAxisd(0.3, Eigen::Vector3d::UnitZ()) *
    Eigen::AngleAxisd(0.1, Eigen::Vector3d::UnitY())).toRotationMatrix();
  t.translation() = -(t.linear() * Eigen::Vector3d(origin.x(), origin.y(), origin.z()));
  return t;
}

// A block of soundings: rows x cols positions spaced `step_m` apart from
// (lat0, lon0), `reps` samples each with a depth that varies by position and by
// `phase`, so successive batches move the estimate.
std::vector<cube::GeoSounding> block(
  double lat0, double lon0, int rows, int cols, double step_m, int reps, double phase)
{
  std::vector<cube::GeoSounding> out;
  out.reserve(static_cast<std::size_t>(rows) * cols * reps);
  const double dlat = step_m / 111320.0;
  const double dlon = step_m / (111320.0 * std::cos(lat0 * M_PI / 180.0));
  for (int rep = 0; rep < reps; ++rep) {
    for (int r = 0; r < rows; ++r) {
      for (int c = 0; c < cols; ++c) {
        const double depth = -10.0 - 0.01 * (r + c) - 0.05 * std::sin(phase + rep);
        cube::GeoSounding s(gz4d::GeoPointLatLongDegrees(
            lat0 + r * dlat, lon0 + c * dlon, depth));
        s.sounding.vertical_error = 0.5f;
        s.sounding.horizontal_error = 0.1f;
        out.push_back(s);
      }
    }
  }
  return out;
}

// The projection as it was before the publish split: GeoGrid::values() read
// straight into the map, dense. The reference every snapshot map must equal.
grid_map::GridMap referenceProjection(
  const std::vector<std::shared_ptr<const cube::GeoGrid>> & grids,
  double cell_size_m, const Eigen::Isometry3d & map_from_earth)
{
  struct ProjectedCell
  {
    double x, y;
    float depth, unc;
  };
  grid_map::GridMap map;
  std::vector<ProjectedCell> cells;
  double min_x = std::numeric_limits<double>::infinity();
  double min_y = std::numeric_limits<double>::infinity();
  double max_x = -std::numeric_limits<double>::infinity();
  double max_y = -std::numeric_limits<double>::infinity();
  for (const auto & grid : grids) {
    const gggs::GridIndex & index = grid->index();
    const double half_lat = 0.5 * index.latitudinalSpan() / gggs::GridIndex::cellRowCount();
    const double half_lon = 0.5 * index.longitudinalSpan() / gggs::GridIndex::cellColumnCount();
    const auto values = grid->values();
    gggs::CellAreaIterator it(index);
    std::size_t k = 0;
    for (; it.valid() && k < values.size(); it.next(), ++k) {
      if (std::isnan(values[k].depth)) {
        continue;
      }
      const auto sw = (*it).position();
      gz4d::GeoPointECEF ecef(gz4d::GeoPointLatLongDegrees(
          sw.latitude + half_lat, sw.longitude + half_lon, 0.0));
      const Eigen::Vector3d p = map_from_earth * Eigen::Vector3d(ecef.x(), ecef.y(), ecef.z());
      cells.push_back(ProjectedCell{p.x(), p.y(), values[k].depth, values[k].uncertainty});
      min_x = std::min(min_x, p.x());
      min_y = std::min(min_y, p.y());
      max_x = std::max(max_x, p.x());
      max_y = std::max(max_y, p.y());
    }
  }
  if (cells.empty()) {
    return map;
  }
  map.setGeometry(
    grid_map::Length((max_x - min_x) + cell_size_m, (max_y - min_y) + cell_size_m), cell_size_m);
  map.setPosition(grid_map::Position(
      min_x + (max_x - min_x) / 2.0, min_y + (max_y - min_y) / 2.0));
  map.setFrameId("map");
  map.add("elevation");
  map.add("uncertainty");
  for (const auto & c : cells) {
    grid_map::Index index;
    if (map.getIndex(grid_map::Position(c.x, c.y), index)) {
      map.at("elevation", index) = c.depth;
      map.at("uncertainty", index) = c.unc;
    }
  }
  return map;
}

// Bitwise equality of two GridMap messages' geometry and layer data (NaN == NaN).
::testing::AssertionResult sameMessage(
  const grid_map_msgs::msg::GridMap & a, const grid_map_msgs::msg::GridMap & b)
{
  if (a.info != b.info || a.layers != b.layers || a.header != b.header) {
    return ::testing::AssertionFailure() << "geometry, layers or header differ";
  }
  if (a.data.size() != b.data.size()) {
    return ::testing::AssertionFailure() << "layer count differs";
  }
  for (std::size_t i = 0; i < a.data.size(); ++i) {
    const auto & x = a.data[i].data;
    const auto & y = b.data[i].data;
    if (x.size() != y.size() ||
      (x.size() > 0 && std::memcmp(x.data(), y.data(), x.size() * sizeof(float)) != 0))
    {
      return ::testing::AssertionFailure() << "layer " << a.layers[i] << " data differ";
    }
  }
  return ::testing::AssertionSuccess();
}

std::vector<std::shared_ptr<const cube::GeoGrid>> allGrids(const cube::GeoMapSheet & sheet)
{
  std::vector<std::shared_ptr<const cube::GeoGrid>> out;
  for (const auto & g : sheet.grids()) {
    out.push_back(g);
  }
  return out;
}

std::vector<std::shared_ptr<const cube::TileValuesSnapshot>> snapshotAll(
  const cube::GeoMapSheet & sheet)
{
  std::vector<std::shared_ptr<const cube::TileValuesSnapshot>> out;
  for (const auto & g : sheet.grids()) {
    out.push_back(cube::snapshotTile(*g));
  }
  return out;
}

}  // namespace

// The sparse snapshot projects to exactly the map the dense pre-split code made,
// including across a tile seam, and geoGridsToGridMap (now snapshot + project)
// agrees with both.
TEST(PublishSplit, SnapshotProjectionEqualsThePreSplitProjection)
{
  cube::GeoMapSheet sheet(1.0f);
  // Two patches, one at a GGGS tile seam so more than one tile is involved.
  sheet.addSoundings(block(kLat, kLon, 30, 30, 1.0, 5, 0.0));
  sheet.addSoundings(block(kLat + 0.0086, kLon + 0.0118, 40, 40, 1.0, 5, 1.0));
  ASSERT_GE(sheet.grids().size(), 2u) << "test setup: the patches should span tiles";
  const auto m2e = mapFromEarth();

  const auto reference = grid_map::GridMapRosConverter::toMessage(
    referenceProjection(allGrids(sheet), 1.0, m2e));
  const auto snapshots = snapshotAll(sheet);
  for (const auto & snap : snapshots) {
    EXPECT_TRUE(cube::snapshotHasData(*snap));
  }
  const auto from_snapshots = grid_map::GridMapRosConverter::toMessage(
    cube::snapshotsToGridMap(snapshots, "map", 1.0, m2e));
  const auto from_grids = grid_map::GridMapRosConverter::toMessage(
    cube::geoGridsToGridMap(allGrids(sheet), "map", 1.0, m2e));
  EXPECT_TRUE(sameMessage(*reference, *from_snapshots));
  EXPECT_TRUE(sameMessage(*reference, *from_grids));
  EXPECT_GT(reference->data.at(0).data.size(), 1000u);
}

// A tile with no finite cell has an empty snapshot and projects to nothing.
TEST(PublishSplit, AnEmptySnapshotProjectsToNothing)
{
  cube::GeoMapSheet sheet(1.0f);
  sheet.addSoundings(block(kLat, kLon, 3, 3, 1.0, 5, 0.0));
  ASSERT_FALSE(sheet.grids().empty());
  auto snap = std::make_shared<const cube::TileValuesSnapshot>(
    cube::TileValuesSnapshot{sheet.grids().front()->index(), {}});
  EXPECT_FALSE(cube::snapshotHasData(*snap));
  EXPECT_FALSE(cube::snapshotsToGridMap({snap}, "map", 1.0, mapFromEarth()).exists("elevation"));
  EXPECT_FALSE(cube::snapshotsToGridMap({nullptr}, "map", 1.0, mapFromEarth()).exists(
      "elevation"));
}

// Ingest on this thread while the worker projects and serialises snapshots on its
// own, as the node does with publish_thread. Each job carries the snapshot; the
// expected message is the single-threaded projection of the sheet at the moment
// the snapshot was taken, computed here before ingest goes on. Every map the
// worker made must equal its expectation, and ingest must never wait for it.
TEST(PublishSplit, IngestWhileTheWorkerPublishesStress)
{
  struct StressJob
  {
    int id = 0;
    std::vector<std::shared_ptr<const cube::TileValuesSnapshot>> tiles;
  };
  const auto m2e = mapFromEarth();
  std::mutex results_mutex;
  std::map<int, std::shared_ptr<grid_map_msgs::msg::GridMap>> made;
  rclcpp::Serialization<grid_map_msgs::msg::GridMap> serializer;
  std::atomic<std::size_t> serialized_bytes{0};
  cube::CoalescingWorker<StressJob> worker(
    [&](StressJob & job) {
      auto map = cube::snapshotsToGridMap(job.tiles, "map", 1.0, m2e);
      std::shared_ptr<grid_map_msgs::msg::GridMap> msg =
      grid_map::GridMapRosConverter::toMessage(map);
      rclcpp::SerializedMessage wire;
      serializer.serialize_message(msg.get(), &wire);
      serialized_bytes += wire.size();
      std::lock_guard<std::mutex> l(results_mutex);
      made[job.id] = msg;
    },
    [](StressJob & waiting, StressJob && newer) {waiting = std::move(newer);});

  cube::GeoMapSheet sheet(1.0f);
  std::map<int, std::shared_ptr<grid_map_msgs::msg::GridMap>> expected;
  constexpr int kBatches = 120;
  double max_snapshot_s = 0.0;
  for (int b = 0; b < kBatches; ++b) {
    // Two "boats", each surveying a moving strip; one crosses a tile seam.
    sheet.addSoundings(block(kLat + 1e-5 * (b % 40), kLon, 4, 60, 1.0, 3, b));
    sheet.addSoundings(block(kLat + 0.0086, kLon + 0.0115 + 1e-5 * (b % 30), 60, 4, 1.0, 3, -b));
    if (b % 3 == 0) {
      const auto t0 = Clock::now();
      StressJob job{b, snapshotAll(sheet)};
      max_snapshot_s = std::max(max_snapshot_s, since(t0));
      expected[b] = grid_map::GridMapRosConverter::toMessage(
        referenceProjection(allGrids(sheet), 1.0, m2e));
      worker.submit(std::move(job));
    }
  }
  ASSERT_TRUE(waitFor([&]() {return worker.idle();}, std::chrono::seconds(60)));
  std::lock_guard<std::mutex> l(results_mutex);
  ASSERT_FALSE(made.empty());
  for (const auto & entry : made) {
    ASSERT_EQ(expected.count(entry.first), 1u);
    EXPECT_TRUE(sameMessage(*expected[entry.first], *entry.second)) << "job " << entry.first;
  }
  // The newest job is never lost to a merge.
  EXPECT_EQ(made.rbegin()->first, expected.rbegin()->first);
  EXPECT_EQ(worker.failed(), 0u);
  RecordProperty("jobs_made", static_cast<int>(made.size()));
  RecordProperty("jobs_merged", static_cast<int>(worker.merged()));
  RecordProperty("max_snapshot_ms", std::to_string(1e3 * max_snapshot_s));
  EXPECT_GT(serialized_bytes.load(), 0u);
}

// What each step of a publish cycle costs, so the split can be judged against
// numbers. Small by default (keeps the suite fast); CUBE_PUBLISH_BENCH_CELLS=1360000
// with CUBE_PUBLISH_BENCH_CELL=2 builds the four-boat demo's fused window
// (1.36 M cells at 2 m). Reported as test properties and on stdout.
TEST(PublishSplit, StepTimings)
{
  const char * cells_env = std::getenv("CUBE_PUBLISH_BENCH_CELLS");
  const char * cell_env = std::getenv("CUBE_PUBLISH_BENCH_CELL");
  const double target_cells = cells_env ? std::atof(cells_env) : 40000.0;
  const double cell = cell_env ? std::atof(cell_env) : 1.0;
  ASSERT_GT(target_cells, 0.0);
  ASSERT_GT(cell, 0.0);
  const int side = static_cast<int>(std::ceil(std::sqrt(target_cells)));

  cube::GeoMapSheet sheet(static_cast<float>(cell));
  const auto fill_start = Clock::now();
  for (int r0 = 0; r0 < side; r0 += 100) {
    sheet.addSoundings(block(
        kLat + r0 * cell / 111320.0, kLon, std::min(100, side - r0), side, cell, 1, r0));
  }
  const double fill_s = since(fill_start);
  const auto m2e = mapFromEarth();

  const auto t_snap = Clock::now();
  const auto snapshots = snapshotAll(sheet);
  const double snapshot_s = since(t_snap);
  std::size_t finite = 0;
  for (const auto & s : snapshots) {
    finite += s->cells.size();
  }

  // What the quantized coverage push reads per dirty tile (all of it, even for
  // a sub-window), and a second snapshot right after the first: the median
  // queues are flushed by then, so this is the extraction alone.
  const auto t_rec = Clock::now();
  std::size_t records = 0;
  for (const auto & g : sheet.grids()) {
    records += g->nodeRecords().size();
  }
  const double node_records_s = since(t_rec);
  const auto t_snap2 = Clock::now();
  const auto again = snapshotAll(sheet);
  const double resnapshot_s = since(t_snap2);

  const auto t_proj = Clock::now();
  grid_map::GridMap map = cube::snapshotsToGridMap(snapshots, "map", cell, m2e);
  const double project_s = since(t_proj);

  const auto t_msg = Clock::now();
  auto msg = grid_map::GridMapRosConverter::toMessage(map);
  const double to_message_s = since(t_msg);

  rclcpp::Serialization<grid_map_msgs::msg::GridMap> serializer;
  rclcpp::SerializedMessage wire;
  const auto t_ser = Clock::now();
  serializer.serialize_message(msg.get(), &wire);
  const double serialize_s = since(t_ser);

  std::cout << "publish step timings: " << sheet.grids().size() << " tiles, " << finite <<
    " finite cells, " << wire.size() << " B serialised; fill " << fill_s << " s; snapshot " <<
    1e3 * snapshot_s << " ms (again, queues flushed: " << 1e3 * resnapshot_s <<
    " ms); nodeRecords " << 1e3 * node_records_s << " ms; project " << 1e3 * project_s <<
    " ms; toMessage " <<
    1e3 * to_message_s << " ms; serialise " << 1e3 * serialize_s << " ms" << std::endl;
  RecordProperty("tiles", static_cast<int>(sheet.grids().size()));
  RecordProperty("finite_cells", static_cast<int>(finite));
  RecordProperty("serialised_bytes", static_cast<int>(wire.size()));
  RecordProperty("snapshot_ms", std::to_string(1e3 * snapshot_s));
  RecordProperty("resnapshot_ms", std::to_string(1e3 * resnapshot_s));
  RecordProperty("node_records_ms", std::to_string(1e3 * node_records_s));
  RecordProperty("project_ms", std::to_string(1e3 * project_s));
  RecordProperty("to_message_ms", std::to_string(1e3 * to_message_s));
  RecordProperty("serialise_ms", std::to_string(1e3 * serialize_s));
  EXPECT_GT(finite, 0u);
  EXPECT_EQ(again.size(), snapshots.size());
  EXPECT_GT(records, 0u);
}
