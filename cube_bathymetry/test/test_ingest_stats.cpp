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

// Soundings drop/lag accounting (IngestStats): exact gaps from the publisher's
// sequence numbers, heuristic gaps from header stamps against the upper quartile
// of the recent intervals (counted at the mean period), message age, queue wait
// and backlog, and executor stalls. No ROS: every sample is built by hand, so
// each number in a report is one the test chose.

#include <gtest/gtest.h>

#include <chrono>
#include <cstdint>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "cube_bathymetry/ingest_stats.h"

namespace
{

constexpr std::int64_t kSecond = 1000000000LL;
constexpr std::int64_t kT0 = 1000 * kSecond;   // system-clock origin of each test

cube::IngestSample sample(
  const std::string & source, double stamp_s, std::uint64_t seq = cube::IngestSample::kNoSequence,
  const std::string & publisher = "pub")
{
  cube::IngestSample s;
  s.source = source;
  s.publisher = publisher;
  s.sequence = seq;
  s.stamp_s = stamp_s;
  s.now_s = stamp_s;   // age 0 unless a test sets it
  s.callback_ns = kT0 + static_cast<std::int64_t>(stamp_s * 1e9);
  s.callback_steady_ns = s.callback_ns;   // the two clocks agree unless a test steps one
  s.received_ns = s.callback_ns;   // no queue wait unless a test sets it
  return s;
}

// Callback entry at @p ns on both clocks.
void atCallback(cube::IngestSample & s, std::int64_t ns)
{
  s.callback_ns = ns;
  s.callback_steady_ns = ns;
}

const cube::SourceReport & sourceIn(const cube::IngestReport & r, const std::string & name)
{
  for (const auto & s : r.sources) {
    if (s.source == name) {
      return s;
    }
  }
  static const cube::SourceReport none;
  ADD_FAILURE() << "no source " << name << " in the report";
  return none;
}

}  // namespace

// Publisher sequence numbers give the exact count of messages never taken.
TEST(IngestStats, SequenceGapsAreCountedExactly)
{
  cube::IngestStats stats;
  const std::vector<std::uint64_t> seqs = {1, 2, 3, 5, 6, 9};
  for (std::size_t i = 0; i < seqs.size(); ++i) {
    stats.record(sample("bluefin/mbes", 0.1 * static_cast<double>(seqs[i]), seqs[i]));
  }
  const auto report = stats.take(kT0 + 2 * kSecond);
  const auto & s = sourceIn(report, "bluefin/mbes");
  EXPECT_TRUE(s.has_sequence);
  EXPECT_EQ(s.received, 6u);
  EXPECT_EQ(s.sequence_missing, 3u) << "4, 7 and 8 never arrived";
  EXPECT_EQ(report.sequence_missing(), 3u);
  EXPECT_EQ(s.sequence_out_of_order, 0u);
}

// A repeated or older sequence number is out of order, not a negative gap.
TEST(IngestStats, SequenceGoingBackwardsIsOutOfOrder)
{
  cube::IngestStats stats;
  stats.record(sample("a", 0.1, 10));
  stats.record(sample("a", 0.2, 12));
  stats.record(sample("a", 0.3, 11));
  stats.record(sample("a", 0.4, 12));
  stats.record(sample("a", 0.5, 13));
  const auto report = stats.take(kT0 + kSecond);
  const auto & s = sourceIn(report, "a");
  EXPECT_EQ(s.sequence_missing, 1u) << "11 was missing when 12 arrived";
  EXPECT_EQ(s.sequence_out_of_order, 2u);
}

// Sequence numbers are per publisher: two publishers under one frame_id (a driver
// restart, or two nodes) interleave without inventing gaps.
TEST(IngestStats, SequenceIsTrackedPerPublisher)
{
  cube::IngestStats stats;
  for (std::uint64_t i = 1; i <= 20; ++i) {
    stats.record(sample("a", 0.05 * static_cast<double>(i), 100 + i, (i % 2) ? "p1" : "p2"));
  }
  const auto report = stats.take(kT0 + kSecond);
  const auto & s = sourceIn(report, "a");
  // p1 sees 101, 103, ... and p2 102, 104, ...: one missing between each pair.
  EXPECT_EQ(s.sequence_missing, 18u);

  cube::IngestStats stats2;
  for (std::uint64_t i = 1; i <= 20; ++i) {
    stats2.record(sample("a", 0.05 * static_cast<double>(i), i, (i % 2) ? "p1" : "p2"));
  }
  stats2.record(sample("a", 1.05, 1, "p3"));   // a new publisher starts at 1
  const auto report2 = stats2.take(kT0 + 2 * kSecond);
  const auto & s2 = sourceIn(report2, "a");
  EXPECT_EQ(s2.sequence_out_of_order, 0u);
}

// One publisher carrying several frame_ids (a bag replay has one publisher per
// topic for every boat; a dual-head sonar driver) numbers its messages across all
// of them: alternating sources are not gaps. A real gap is counted once, under the
// source of the message that revealed it (the missing ones carry no frame_id here).
TEST(IngestStats, SequenceIsPerPublisherAcrossSources)
{
  cube::IngestStats stats;
  for (std::uint64_t i = 1; i <= 20; ++i) {
    stats.record(sample((i % 2) ? "port" : "starboard", 0.05 * static_cast<double>(i), i, "bag"));
  }
  // 21 and 22 lost; 23 is a port cloud.
  stats.record(sample("port", 1.15, 23, "bag"));
  const auto report = stats.take(kT0 + 2 * kSecond);
  EXPECT_EQ(sourceIn(report, "port").sequence_missing, 2u);
  EXPECT_EQ(sourceIn(report, "starboard").sequence_missing, 0u);
  EXPECT_EQ(report.sequence_missing(), 2u);
  EXPECT_EQ(sourceIn(report, "port").sequence_out_of_order, 0u);
  EXPECT_EQ(sourceIn(report, "starboard").sequence_out_of_order, 0u);
}

// Without sequence numbers (the rmw sentinel, or zero) nothing is claimed.
TEST(IngestStats, NoSequenceMeansNoSequenceClaim)
{
  cube::IngestStats stats;
  for (int i = 0; i < 5; ++i) {
    stats.record(sample("a", 0.1 * i, cube::IngestSample::kNoSequence));
    stats.record(sample("b", 0.1 * i, 0));
  }
  const auto report = stats.take(kT0 + kSecond);
  EXPECT_FALSE(sourceIn(report, "a").has_sequence);
  EXPECT_FALSE(sourceIn(report, "b").has_sequence);
  EXPECT_EQ(report.sequence_missing(), 0u);
  const std::string line = cube::formatIngestReport(report, 5, {}, {});
  EXPECT_NE(line.find("seq missing n/a"), std::string::npos) << line;
  EXPECT_NE(line.find("missing by publisher seq n/a,"), std::string::npos)
    << "not an exact 0: " << line;
}

// A steady 10 Hz source with one 0.3 s hole: one gap, two messages estimated missing.
TEST(IngestStats, StampGapAgainstThePeriod)
{
  cube::IngestStats stats;
  double t = 0.0;
  for (int i = 0; i < 20; ++i, t += 0.1) {
    stats.record(sample("a", t));
  }
  t += 0.2;   // two clouds (t and t + 0.1) never arrive
  for (int i = 0; i < 5; ++i, t += 0.1) {
    stats.record(sample("a", t));
  }
  const auto report = stats.take(kT0 + 5 * kSecond);
  const auto & s = sourceIn(report, "a");
  EXPECT_EQ(s.stamp_gaps, 1u);
  EXPECT_EQ(s.stamp_estimated_missing, 2u);
  EXPECT_NEAR(s.period_s, 0.1, 1e-9) << "the gap must not drag the period up";
  EXPECT_EQ(s.period_relearned, 0u) << "one outage is not a new cadence";
  EXPECT_NEAR(s.max_interval_s, 0.3, 1e-9);
}

// The ping rate slows past the gap factor (a range or mode change): 10 Hz, then 4 Hz.
// The first kRelearnAfterGaps slow intervals are gaps; then the period is re-learned
// and the next window is clean.
TEST(IngestStats, SlowerPingRateIsRelearned)
{
  cube::IngestStats stats;
  double t = 0.0;
  for (int i = 0; i < 30; ++i, t += 0.1) {
    stats.record(sample("a", t));
  }
  for (int i = 0; i < 40; ++i, t += 0.25) {
    stats.record(sample("a", t));
  }
  const auto first = stats.take(kT0 + 20 * kSecond);
  const auto & a = sourceIn(first, "a");
  EXPECT_EQ(a.stamp_gaps, cube::IngestStats::kRelearnAfterGaps);
  EXPECT_EQ(a.period_relearned, 1u);
  EXPECT_NEAR(a.period_s, 0.25, 1e-9);
  EXPECT_NE(cube::formatIngestReport(first, 100, {}, {}).find("period re-learned"),
    std::string::npos);

  for (int i = 0; i < 40; ++i, t += 0.25) {
    stats.record(sample("a", t));
  }
  const auto second = stats.take(kT0 + 40 * kSecond);
  EXPECT_EQ(sourceIn(second, "a").stamp_gaps, 0u);
  EXPECT_EQ(sourceIn(second, "a").period_relearned, 0u);
  EXPECT_FALSE(second.warrants_warning()) << "no WARN every window without sequence numbers";

  // A real hole at the new rate is still found: one 4 Hz cloud missing.
  t += 0.25;
  for (int i = 0; i < 5; ++i, t += 0.25) {
    stats.record(sample("a", t));
  }
  const auto third = stats.take(kT0 + 50 * kSecond);
  EXPECT_EQ(sourceIn(third, "a").stamp_gaps, 1u);
  EXPECT_EQ(sourceIn(third, "a").stamp_estimated_missing, 1u);
}

// The ping rate speeds up (10 Hz, then 25 Hz): no false gap while the period
// follows it down, and once the faster intervals fill the window a hole at the new
// rate is found and counted at the new rate.
TEST(IngestStats, FasterPingRateIsFollowed)
{
  cube::IngestStats stats;
  double t = 0.0;
  for (int i = 0; i < 30; ++i, t += 0.1) {
    stats.record(sample("a", t));
  }
  for (int i = 0; i < 70; ++i, t += 0.04) {
    stats.record(sample("a", t));
  }
  const auto first = stats.take(kT0 + 10 * kSecond);
  EXPECT_EQ(sourceIn(first, "a").stamp_gaps, 0u);
  EXPECT_NEAR(sourceIn(first, "a").period_s, 0.04, 1e-9);

  t += 0.08;   // two 25 Hz clouds missing
  for (int i = 0; i < 5; ++i, t += 0.04) {
    stats.record(sample("a", t));
  }
  const auto second = stats.take(kT0 + 12 * kSecond);
  const auto & a = sourceIn(second, "a");
  EXPECT_EQ(a.stamp_gaps, 1u);
  EXPECT_EQ(a.stamp_estimated_missing, 2u);
  EXPECT_EQ(a.period_relearned, 0u);
}

// A dual-swath or multi-ping sonar publishes pairs: short, long, short, long. The
// upper quartile is the long interval, so the long half is not a gap, the period
// is the mean time per cloud, and a whole lost pair is still found.
TEST(IngestStats, AlternatingIntervalsAreNotGaps)
{
  cube::IngestStats stats;
  double t = 0.0;
  for (int i = 0; i < 50; ++i, t += 0.2) {
    stats.record(sample("a", t));
    stats.record(sample("a", t + 0.01));
  }
  const auto first = stats.take(kT0 + 10 * kSecond);
  EXPECT_EQ(sourceIn(first, "a").stamp_gaps, 0u);
  EXPECT_NEAR(sourceIn(first, "a").period_s, 0.1, 1e-6);
  EXPECT_FALSE(first.warrants_warning());

  t += 0.2;   // one pair lost
  for (int i = 0; i < 5; ++i, t += 0.2) {
    stats.record(sample("a", t));
    stats.record(sample("a", t + 0.01));
  }
  const auto second = stats.take(kT0 + 12 * kSecond);
  const auto & a = sourceIn(second, "a");
  EXPECT_EQ(a.stamp_gaps, 1u);
  EXPECT_GE(a.stamp_estimated_missing, 2u);
  EXPECT_LE(a.stamp_estimated_missing, 3u) << "an estimate against the mean per cloud";
}

// The same pairs starting after a uniform 10 Hz period was learned: the long half
// are gaps until kRelearnAfterGaps of them, then the pattern is re-learned and the
// next window counts none.
TEST(IngestStats, AlternatingIntervalsAfterAUniformPeriodAreRelearned)
{
  cube::IngestStats stats;
  double t = 0.0;
  for (int i = 0; i < 30; ++i, t += 0.1) {
    stats.record(sample("a", t));
  }
  for (int i = 0; i < 30; ++i, t += 0.2) {
    stats.record(sample("a", t));
    stats.record(sample("a", t + 0.005));
  }
  const auto first = stats.take(kT0 + 10 * kSecond);
  EXPECT_EQ(sourceIn(first, "a").stamp_gaps, cube::IngestStats::kRelearnAfterGaps);
  EXPECT_EQ(sourceIn(first, "a").period_relearned, 1u);

  for (int i = 0; i < 50; ++i, t += 0.2) {
    stats.record(sample("a", t));
    stats.record(sample("a", t + 0.005));
  }
  const auto second = stats.take(kT0 + 20 * kSecond);
  EXPECT_EQ(sourceIn(second, "a").stamp_gaps, 0u) << "not half its clouds missing forever";
  EXPECT_EQ(sourceIn(second, "a").stamp_estimated_missing, 0u);
  EXPECT_FALSE(second.warrants_warning());
}

// Ping-rate jitter (a sonar's period follows depth) is not a gap.
TEST(IngestStats, JitterBelowTheFactorIsNotAGap)
{
  cube::IngestStats stats;
  double t = 0.0;
  const double jitter[] = {0.08, 0.12, 0.1, 0.15, 0.07, 0.11};
  for (int i = 0; i < 60; ++i) {
    t += jitter[i % 6];
    stats.record(sample("a", t));
  }
  const auto report = stats.take(kT0 + 10 * kSecond);
  const auto & s = sourceIn(report, "a");
  EXPECT_EQ(s.stamp_gaps, 0u);
  EXPECT_GT(s.period_s, 0.09);
  EXPECT_LT(s.period_s, 0.12);
}

// A pause before the period is known (4 clouds, then 60 s) enters the intervals; it
// must not inflate the period, or a later real hole would be a gap counting no cloud.
// Two clouds lost within the next 60 intervals: estimated, and a WARN without
// sequence numbers.
TEST(IngestStats, PauseBeforeThePeriodIsKnownDoesNotHideALaterHole)
{
  cube::IngestStats stats;
  double t = 0.0;
  for (int i = 0; i < 4; ++i, t += 0.1) {
    stats.record(sample("a", t));
  }
  t += 60.0 - 0.1;   // the next cloud 60 s after the fourth
  for (int i = 0; i < 30; ++i, t += 0.1) {
    stats.record(sample("a", t));
  }
  t += 0.2;   // two clouds never arrive
  for (int i = 0; i < 20; ++i, t += 0.1) {
    stats.record(sample("a", t));
  }
  const auto report = stats.take(kT0 + 70 * kSecond);
  const auto & a = sourceIn(report, "a");
  EXPECT_EQ(a.stamp_gaps, 1u);
  EXPECT_GE(a.stamp_estimated_missing, 2u);
  EXPECT_NEAR(a.period_s, 0.1, 1e-9) << "the pause must not print as the period";
  EXPECT_FALSE(a.has_sequence);
  EXPECT_TRUE(report.warrants_warning());
}

// Until enough intervals are seen there is no period, so no gap can be claimed.
TEST(IngestStats, NoGapBeforeThePeriodIsKnown)
{
  cube::IngestStats stats(1.8, 64, 8);
  stats.record(sample("a", 0.0));
  stats.record(sample("a", 0.1));
  stats.record(sample("a", 5.0));   // a long hole, but only one interval known
  const auto report = stats.take(kT0 + 6 * kSecond);
  const auto & s = sourceIn(report, "a");
  EXPECT_EQ(s.stamp_gaps, 0u);
  EXPECT_DOUBLE_EQ(s.period_s, 0.0);
}

// Each source has its own period: a 2 Hz source next to a 20 Hz one is not gappy.
TEST(IngestStats, SourcesHaveTheirOwnPeriods)
{
  cube::IngestStats stats;
  for (int i = 0; i < 200; ++i) {
    stats.record(sample("fast", 0.05 * i));
    if (i % 10 == 0) {
      stats.record(sample("slow", 0.05 * i));
    }
  }
  const auto report = stats.take(kT0 + 10 * kSecond);
  EXPECT_EQ(sourceIn(report, "fast").stamp_gaps, 0u);
  EXPECT_EQ(sourceIn(report, "slow").stamp_gaps, 0u);
  EXPECT_NEAR(sourceIn(report, "slow").period_s, 0.5, 1e-9);
  EXPECT_EQ(sourceIn(report, "fast").received, 200u);
  EXPECT_EQ(sourceIn(report, "slow").received, 20u);
}

// A repeated or older stamp is counted, not taken as an interval.
TEST(IngestStats, StampsThatDoNotAdvanceAreCounted)
{
  cube::IngestStats stats;
  for (int i = 0; i < 12; ++i) {
    stats.record(sample("a", 0.1 * i));
  }
  stats.record(sample("a", 1.1));   // same stamp again
  stats.record(sample("a", 0.5));   // older
  stats.record(sample("a", 1.2));   // back on cadence
  const auto report = stats.take(kT0 + 2 * kSecond);
  const auto & s = sourceIn(report, "a");
  EXPECT_EQ(s.stamp_not_advancing, 2u);
  EXPECT_EQ(s.stamp_gaps, 0u) << "1.1 -> 1.2 is one period, not measured from 0.5";
}

// Age is the node clock at callback entry minus the header stamp.
TEST(IngestStats, AgeIsNowMinusStamp)
{
  cube::IngestStats stats;
  auto a = sample("a", 10.0);
  a.now_s = 10.25;
  auto b = sample("a", 10.1);
  b.now_s = 10.15;
  stats.record(a);
  stats.record(b);
  const auto report = stats.take(kT0 + 11 * kSecond);
  const auto & s = sourceIn(report, "a");
  EXPECT_EQ(s.age.count, 2u);
  EXPECT_NEAR(s.age.max_s, 0.25, 1e-9);
  EXPECT_NEAR(s.age.mean(), 0.15, 1e-9);
}

// A sonar clock ahead of this host's gives negative ages: the maximum is the largest
// of them, not 0, so the offset reads plainly in the line.
TEST(IngestStats, NegativeAgesKeepTheirMaximum)
{
  cube::IngestStats stats;
  auto a = sample("a", 10.0);
  a.now_s = 9.7;
  auto b = sample("a", 10.1);
  b.now_s = 9.9;
  stats.record(a);
  stats.record(b);
  const auto report = stats.take(kT0 + 11 * kSecond);
  const auto & s = sourceIn(report, "a");
  EXPECT_NEAR(s.age.max_s, -0.2, 1e-9);
  EXPECT_NEAR(s.age.mean(), -0.25, 1e-9);
  const std::string line = cube::formatIngestReport(report, 100, {}, {});
  EXPECT_NE(line.find("age mean -250 max -200 ms"), std::string::npos) << line;
}

// Queue wait is callback entry minus middleware receipt; the backlog estimate is
// the worst wait times the window's arrival rate.
TEST(IngestStats, QueueWaitAndBacklog)
{
  cube::IngestStats stats;
  // 100 messages over 10 s (10/s); the worst waited 2 s in the queue.
  for (int i = 0; i < 100; ++i) {
    cube::IngestSample s = sample("a", 0.1 * i);
    atCallback(s, kT0 + i * (kSecond / 10));
    s.received_ns = s.callback_ns - (i == 50 ? 2 * kSecond : kSecond / 100);
    stats.record(s);
  }
  const auto report = stats.take(kT0 + 10 * kSecond);
  EXPECT_NEAR(report.window_s, 10.0, 1e-9);
  EXPECT_EQ(report.received, 100u);
  EXPECT_NEAR(report.queue_wait.max_s, 2.0, 1e-9);
  EXPECT_NEAR(report.estimated_max_backlog, 20.0, 1e-6);
  EXPECT_NE(cube::formatIngestReport(report, 200, {}, {}).find("~20 of depth 200"),
    std::string::npos);
}

// A receipt time of zero (rmw did not provide one) is not a wait.
TEST(IngestStats, UnknownReceiptTimeIsNotAWait)
{
  cube::IngestStats stats;
  auto s = sample("a", 1.0);
  s.received_ns = 0;
  stats.record(s);
  EXPECT_EQ(stats.take(kT0 + 2 * kSecond).queue_wait.count, 0u);
}

// The longest gap between callbacks, and the gaps above the stall threshold that
// the executor caused: the cloud that ends each 0.7 s gap arrived 50 ms into it and
// waited 0.65 s (more than half the gap).
TEST(IngestStats, CallbackGapsAndStalls)
{
  cube::IngestStats stats(1.8, 64, 8, 0.5);
  const std::int64_t at[] = {0, 100, 200, 900, 1000, 1700, 1800};   // ms
  for (std::int64_t ms : at) {
    cube::IngestSample s = sample("a", 0.001 * static_cast<double>(ms));
    atCallback(s, kT0 + ms * 1000000LL);
    s.received_ns = s.callback_ns - ((ms == 900 || ms == 1700) ? 650 : 1) * 1000000LL;
    stats.record(s);
  }
  const auto report = stats.take(kT0 + 2 * kSecond);
  EXPECT_NEAR(report.max_callback_gap_s, 0.7, 1e-9);
  EXPECT_EQ(report.stalls, 2u);
  EXPECT_FALSE(report.warrants_warning()) << "a stall with nothing lost is an INFO line";
  EXPECT_NE(cube::formatIngestReport(report, 100, {}, {}).find("2 executor stalls"),
    std::string::npos);
}

// The same 0.7 s gaps with no cloud waiting (nothing was published meanwhile) are
// not stalls: the longest gap still shows them.
TEST(IngestStats, GapWithoutAWaitingCloudIsNotAStall)
{
  cube::IngestStats stats(1.8, 64, 8, 0.5);
  const std::int64_t at[] = {0, 100, 200, 900, 1000, 1700, 1800};   // ms
  for (std::int64_t ms : at) {
    cube::IngestSample s = sample("a", 0.001 * static_cast<double>(ms));
    atCallback(s, kT0 + ms * 1000000LL);
    s.received_ns = s.callback_ns - 1000000LL;
    stats.record(s);
  }
  const auto report = stats.take(kT0 + 2 * kSecond);
  EXPECT_NEAR(report.max_callback_gap_s, 0.7, 1e-9);
  EXPECT_EQ(report.stalls, 0u);
  EXPECT_FALSE(report.warrants_warning());
}

// A 1 Hz sonar (deep water), every cloud numbered and taken 2 ms after receipt:
// every callback gap is 1 s, none is a stall, and the line is INFO.
TEST(IngestStats, OneHertzSourceWithNoLossDoesNotWarn)
{
  cube::IngestStats stats;
  for (std::uint64_t i = 1; i <= 30; ++i) {
    cube::IngestSample s = sample("deep/mbes", static_cast<double>(i), i);
    s.received_ns = s.callback_ns - 2000000LL;
    stats.record(s);
  }
  const auto report = stats.take(kT0 + 31 * kSecond);
  EXPECT_NEAR(report.max_callback_gap_s, 1.0, 1e-9);
  EXPECT_EQ(report.stalls, 0u);
  EXPECT_EQ(report.sequence_missing(), 0u);
  EXPECT_EQ(report.stamp_estimated_missing(), 0u);
  EXPECT_FALSE(report.warrants_warning());
}

// A real stall under 10 Hz traffic: the executor is held 2 s, the clouds queue
// (none lost: the queue is deep enough), and the first one taken afterwards had
// waited 1.9 s of the 2 s gap. One stall, counted, and no WARN: nothing was lost.
TEST(IngestStats, ExecutorStallUnderSteadyTrafficCounts)
{
  cube::IngestStats stats;
  std::uint64_t seq = 1;
  for (int i = 0; i < 20; ++i, ++seq) {
    cube::IngestSample s = sample("a", 0.1 * i, seq);
    s.received_ns = s.callback_ns - 1000000LL;
    stats.record(s);
  }
  // Last callback at 1.9 s. The next cloud (stamp 2.0) arrived at 2.0 s and
  // was taken at 3.9 s; the 19 behind it drain 1 ms apart.
  for (int i = 0; i < 20; ++i, ++seq) {
    cube::IngestSample s = sample("a", 2.0 + 0.1 * i, seq);
    s.received_ns = kT0 + static_cast<std::int64_t>((2.0 + 0.1 * i) * 1e9);
    atCallback(s, kT0 + static_cast<std::int64_t>(3.9 * 1e9) + i * 1000000LL);
    stats.record(s);
  }
  const auto report = stats.take(kT0 + 5 * kSecond);
  EXPECT_NEAR(report.max_callback_gap_s, 2.0, 1e-6);
  EXPECT_EQ(report.stalls, 1u);
  EXPECT_EQ(report.sequence_missing(), 0u);
  EXPECT_NEAR(report.queue_wait.max_s, 1.9, 1e-6);
  EXPECT_FALSE(report.warrants_warning()) << "nothing lost: the stall is counted, the line is INFO";
}

// A stall long enough to overflow the keep-last queue: 10 Hz, depth 10, the executor
// held 5 s. Only the ten newest clouds survive, so the first one taken waited 1 s of
// the 5 s gap (less than half). Its wait alone is over the threshold: one stall, and
// the loss by sequence is the executor's, not the wire's.
TEST(IngestStats, StallThatOverflowsTheQueueCounts)
{
  cube::IngestStats stats(1.8, 64, 8, 0.5);
  std::uint64_t seq = 1;
  for (int i = 0; i < 20; ++i, ++seq) {
    cube::IngestSample s = sample("a", 0.1 * i, seq);
    s.received_ns = s.callback_ns - 1000000LL;
    stats.record(s);
  }
  // Last callback at 1.9 s; held until 6.9 s. Clouds 2.0 .. 5.8 were overwritten;
  // 5.9 .. 6.8 (ten of them) are taken from 6.9 s on, 1 ms apart.
  seq += 39;
  for (int i = 0; i < 10; ++i, ++seq) {
    const double stamp = 5.9 + 0.1 * i;
    cube::IngestSample s = sample("a", stamp, seq);
    s.received_ns = kT0 + static_cast<std::int64_t>(stamp * 1e9);
    atCallback(s, kT0 + static_cast<std::int64_t>(6.9 * 1e9) + i * 1000000LL);
    stats.record(s);
  }
  const auto report = stats.take(kT0 + 8 * kSecond);
  EXPECT_NEAR(report.max_callback_gap_s, 5.0, 1e-6);
  EXPECT_NEAR(report.queue_wait.max_s, 1.0, 1e-6);
  EXPECT_EQ(report.stalls, 1u) << "the drain behind it is not a stall each";
  EXPECT_EQ(report.sequence_missing(), 39u);
  EXPECT_TRUE(report.warrants_warning());
}

// A sonar that pauses for 20 s (end of a survey line) and resumes, numbering every
// cloud: the stamp heuristic sees a gap and prints its estimate, but the sequence
// numbers show nothing lost, nothing waited, and the line stays INFO.
TEST(IngestStats, PausedSourceWithSequenceNumbersDoesNotWarn)
{
  cube::IngestStats stats;
  std::uint64_t seq = 1;
  double t = 0.0;
  for (int i = 0; i < 20; ++i, t += 0.1) {
    auto s = sample("a", t, seq++);
    s.received_ns = s.callback_ns - 1000000LL;
    stats.record(s);
  }
  t += 20.0;
  for (int i = 0; i < 5; ++i, t += 0.1) {
    auto s = sample("a", t, seq++);
    s.received_ns = s.callback_ns - 1000000LL;
    stats.record(s);
  }
  const auto report = stats.take(kT0 + 30 * kSecond);
  const auto & a = sourceIn(report, "a");
  EXPECT_TRUE(a.has_sequence);
  EXPECT_EQ(a.sequence_missing, 0u);
  EXPECT_EQ(a.stamp_gaps, 1u);
  EXPECT_GT(a.stamp_estimated_missing, 100u);
  EXPECT_EQ(report.stalls, 0u) << "a pause is not a stall";
  EXPECT_FALSE(report.warrants_warning());
  EXPECT_NE(cube::formatIngestReport(report, 100, {}, {}).find("stamp gaps 1"),
    std::string::npos) << "the estimate still prints";
}

// A short stamp gap (one cloud's slot) on a numbered source with no sequence gap:
// the publisher skipped a ping, nothing was lost here. Printed, not a WARN.
TEST(IngestStats, StampGapWithoutSequenceGapDoesNotWarn)
{
  cube::IngestStats stats;
  std::uint64_t seq = 1;
  double t = 0.0;
  for (int i = 0; i < 20; ++i, t += 0.1) {
    stats.record(sample("a", t, seq++));
  }
  t += 0.1;
  for (int i = 0; i < 5; ++i, t += 0.1) {
    stats.record(sample("a", t, seq++));
  }
  const auto report = stats.take(kT0 + 5 * kSecond);
  EXPECT_EQ(sourceIn(report, "a").stamp_estimated_missing, 1u);
  EXPECT_EQ(report.sequence_missing(), 0u);
  EXPECT_FALSE(report.warrants_warning());
}

// Without sequence numbers the stamp heuristic is all there is: the same gap WARNs.
TEST(IngestStats, StampGapWithoutSequenceNumbersWarns)
{
  cube::IngestStats stats;
  double t = 0.0;
  for (int i = 0; i < 20; ++i, t += 0.1) {
    stats.record(sample("a", t));
  }
  t += 0.1;
  for (int i = 0; i < 5; ++i, t += 0.1) {
    stats.record(sample("a", t));
  }
  const auto report = stats.take(kT0 + 5 * kSecond);
  EXPECT_FALSE(sourceIn(report, "a").has_sequence);
  EXPECT_EQ(report.stamp_estimated_missing(), 1u);
  EXPECT_TRUE(report.warrants_warning());
}

// With no receipt time from the rmw there is no wait to tell a stall from a quiet
// spell: every gap over the threshold counts, as before.
TEST(IngestStats, UnknownReceiptTimeFallsBackToTheGapAlone)
{
  cube::IngestStats stats(1.8, 64, 8, 0.5);
  for (int i = 0; i < 4; ++i) {
    auto s = sample("a", static_cast<double>(i));
    s.received_ns = 0;
    stats.record(s);
  }
  EXPECT_EQ(stats.take(kT0 + 5 * kSecond).stalls, 3u);
}

// The system clock steps (GPS or chrony) while the steady clock runs on. A step
// back between receipt and callback is no wait, not an unknown one, so a 1 Hz
// sonar's gaps are not stalls; a step forward of 10 s inflates neither the callback
// gap nor the window, which run on the steady clock.
TEST(IngestStats, SystemClockStepsDoNotMakeStallsOrGaps)
{
  cube::IngestStats stats(1.8, 64, 8, 0.5);
  for (int i = 0; i < 5; ++i) {
    auto s = sample("a", static_cast<double>(i));
    s.callback_ns = s.received_ns - 300000000LL;   // stepped back 0.3 s after receipt
    stats.record(s);
  }
  const auto back = stats.take(kT0 + 5 * kSecond);
  EXPECT_EQ(back.stalls, 0u) << "a negative wait is no wait";
  EXPECT_EQ(back.queue_wait.count, 5u);
  EXPECT_DOUBLE_EQ(back.queue_wait.max_s, 0.0);
  EXPECT_FALSE(back.warrants_warning());

  for (int i = 5; i < 10; ++i) {
    auto s = sample("a", 0.1 * i + 4.5);
    s.callback_steady_ns = kT0 + 5 * kSecond + (i - 5) * (kSecond / 10);
    s.callback_ns = s.callback_steady_ns + (i >= 7 ? 10 * kSecond : 0);   // stepped forward
    s.received_ns = s.callback_ns - 1000000LL;
    stats.record(s);
  }
  const auto forward = stats.take(kT0 + 6 * kSecond);
  EXPECT_NEAR(forward.window_s, 1.0, 1e-9);
  EXPECT_NEAR(forward.max_callback_gap_s, 1.0, 1e-9) << "4 s to 5 s, not 11 s";
  EXPECT_NEAR(forward.queue_wait.max_s, 0.001, 1e-9);
  EXPECT_EQ(forward.stalls, 0u);
}

// A forward step of the system clock AFTER a cloud's receipt and before its callback
// cannot be told from a wait: that cloud's wait reads the step. Under a 10 Hz
// sonar (callback gaps 0.1 s, under the threshold) no stall; under a 1 Hz sonar
// (callback gaps 1 s) one false stall, printed in that window's line. This documents what
// the code does, not what it should do.
TEST(IngestStats, SystemClockStepForwardAfterReceiptReadsAsAWait)
{
  cube::IngestStats fast(1.8, 64, 8, 0.5);
  for (int i = 0; i < 10; ++i) {
    auto s = sample("a", 0.1 * i);
    s.received_ns = s.callback_ns - 1000000LL;
    if (i == 5) {
      s.callback_ns += 10 * kSecond;   // stepped forward 10 s after receipt
    }
    fast.record(s);
  }
  const auto ten_hz = fast.take(kT0 + kSecond);
  EXPECT_NEAR(ten_hz.queue_wait.max_s, 10.001, 1e-6) << "the step reads as the wait";
  EXPECT_EQ(ten_hz.stalls, 0u) << "a callback gap under the threshold is never a stall";

  cube::IngestStats slow(1.8, 64, 8, 0.5);
  for (int i = 0; i < 10; ++i) {
    auto s = sample("a", static_cast<double>(i));
    s.received_ns = s.callback_ns - 1000000LL;
    if (i == 5) {
      s.callback_ns += 10 * kSecond;
    }
    slow.record(s);
  }
  const auto one_hz = slow.take(kT0 + 10 * kSecond);
  EXPECT_NEAR(one_hz.queue_wait.max_s, 10.001, 1e-6);
  EXPECT_NEAR(one_hz.max_callback_gap_s, 1.0, 1e-9) << "the steady clock did not step";
  EXPECT_EQ(one_hz.stalls, 1u) << "one false stall";
  EXPECT_FALSE(one_hz.warrants_warning()) << "a false stall is printed but is no WARN";
}

// take() closes the window: counters restart, but the per-source cursors carry
// over, so a hole that spans the window boundary is still found, once.
TEST(IngestStats, TakeResetsTheWindowButKeepsTheCursors)
{
  cube::IngestStats stats;
  std::uint64_t seq = 1;
  double t = 0.0;
  for (int i = 0; i < 20; ++i, t += 0.1) {
    stats.record(sample("a", t, seq++));
  }
  const auto first = stats.take(kT0 + 2 * kSecond);
  EXPECT_EQ(sourceIn(first, "a").received, 20u);
  EXPECT_EQ(first.sequence_missing(), 0u);

  seq += 3;    // three numbered messages lost across the boundary
  t += 0.3;
  stats.record(sample("a", t, seq++));
  const auto second = stats.take(kT0 + 4 * kSecond);
  EXPECT_EQ(sourceIn(second, "a").received, 1u);
  EXPECT_EQ(second.sequence_missing(), 3u);
  EXPECT_EQ(sourceIn(second, "a").stamp_gaps, 1u);
  EXPECT_EQ(sourceIn(second, "a").stamp_estimated_missing, 3u);
  EXPECT_NEAR(second.window_s, 2.0, 1e-9);

  const auto third = stats.take(kT0 + 6 * kSecond);
  EXPECT_EQ(third.received, 0u);
  EXPECT_EQ(third.sequence_missing(), 0u) << "the gap is reported once";
  EXPECT_EQ(sourceIn(third, "a").received, 0u) << "a quiet source still appears";
}

// clear() forgets the cursors: the first message of a new session is not a gap.
TEST(IngestStats, ClearForgetsTheCursors)
{
  cube::IngestStats stats;
  for (std::uint64_t i = 1; i <= 20; ++i) {
    stats.record(sample("a", 0.1 * static_cast<double>(i), i));
  }
  stats.clear();
  stats.record(sample("a", 100.0, 500));
  const auto report = stats.take(kT0 + 200 * kSecond);
  EXPECT_EQ(report.sequence_missing(), 0u);
  EXPECT_EQ(sourceIn(report, "a").stamp_gaps, 0u);
}

// On activation the node calls clear() then take(now) to start the first window
// then: that take() returns an empty report, and a cloud that comes just before the
// first tick is measured over the whole window, not over milliseconds.
TEST(IngestStats, TakeAfterClearSeedsTheWindow)
{
  cube::IngestStats stats;
  stats.record(sample("a", 0.0));
  stats.recordDropped("a", cube::IngestDropReason::kNoTransform);
  stats.recordCallbackDuration(0.2);
  stats.clear();
  const auto seed = stats.take(kT0 + 10 * kSecond);
  EXPECT_EQ(seed.received, 0u) << "nothing to print or lose after clear()";
  EXPECT_TRUE(seed.sources.empty());
  EXPECT_EQ(seed.callback_busy.count, 0u);
  EXPECT_DOUBLE_EQ(seed.window_s, 0.0);

  auto s = sample("a", 19.99);
  atCallback(s, kT0 + 19990 * 1000000LL);
  stats.record(s);
  stats.recordCallbackDuration(0.005);
  const auto first = stats.take(kT0 + 20 * kSecond);
  EXPECT_NEAR(first.window_s, 10.0, 1e-9) << "from activation, not from the first cloud";
  const std::string line = cube::formatIngestReport(first, 100, {}, {});
  EXPECT_NE(line.find("1 msgs (0.1/s)"), std::string::npos) << line;
  EXPECT_NE(line.find("callback busy 0%"), std::string::npos) << line;
}

TEST(IngestStats, CallbackBusyIsSummed)
{
  cube::IngestStats stats;
  stats.record(sample("a", 0.0));
  stats.recordCallbackDuration(0.2);
  stats.recordCallbackDuration(0.3);
  const auto report = stats.take(kT0 + 10 * kSecond);
  EXPECT_EQ(report.callback_busy.count, 2u);
  EXPECT_NEAR(report.callback_busy.sum_s, 0.5, 1e-12);
  EXPECT_NEAR(report.callback_busy.max_s, 0.3, 1e-12);
  const std::string line = cube::formatIngestReport(report, 100, {}, {});
  EXPECT_NE(line.find("callback busy 5%"), std::string::npos) << line;
}

// The log line names every source and every publish phase.
TEST(IngestStats, FormatNamesSourcesAndPhases)
{
  cube::IngestStats stats;
  for (std::uint64_t i = 1; i <= 10; ++i) {
    stats.record(sample("bluefin/mbes", 0.1 * static_cast<double>(i), i, "bluefin"));
    stats.record(sample("redfish/mbes", 0.1 * static_cast<double>(i), i == 5 ? 6 : i, "redfish"));
  }
  std::map<std::string, cube::DurationSummary> phases;
  phases["grid_snapshot"].add(0.040);
  phases["grid_snapshot"].add(0.020);
  std::map<std::string, std::size_t> counters{{"grid_jobs_coalesced", 2}};
  const std::string line =
    cube::formatIngestReport(stats.take(kT0 + 2 * kSecond), 200, phases, counters);
  EXPECT_NE(line.find("missing by publisher seq 1,"), std::string::npos) << line;
  EXPECT_NE(line.find("bluefin/mbes: 10 msgs, seq missing 0"), std::string::npos) << line;
  EXPECT_NE(line.find("redfish/mbes: 10 msgs, seq missing 1 (+1 out of order)"),
    std::string::npos) << line;
  EXPECT_NE(line.find("grid_snapshot 2x mean 30 max 40 ms"), std::string::npos) << line;
  EXPECT_NE(line.find("grid_jobs_coalesced 2"), std::string::npos) << line;
}

// Whole clouds the node took and then dropped are counted per source and reason,
// printed, turn the line to WARN, and close with the window.
TEST(IngestStats, DroppedCloudsAreCountedPerSourceAndReason)
{
  cube::IngestStats stats;
  for (std::uint64_t i = 1; i <= 10; ++i) {
    stats.record(sample("a", 0.1 * static_cast<double>(i), i, "pa"));
    stats.record(sample("b", 0.1 * static_cast<double>(i), i, "pb"));
  }
  stats.recordDropped("a", cube::IngestDropReason::kOlderThanTfHistory);
  stats.recordDropped("a", cube::IngestDropReason::kOlderThanTfHistory);
  stats.recordDropped("a", cube::IngestDropReason::kNoTransform);
  stats.recordDropped("b", cube::IngestDropReason::kUnreadable);
  const auto report = stats.take(kT0 + 2 * kSecond);
  const auto & a = sourceIn(report, "a");
  const auto & b = sourceIn(report, "b");
  EXPECT_EQ(a.received, 10u) << "a dropped cloud was still received";
  EXPECT_EQ(a.dropped_older_than_tf, 2u);
  EXPECT_EQ(a.dropped_no_transform, 1u);
  EXPECT_EQ(a.dropped_unreadable, 0u);
  EXPECT_EQ(a.dropped(), 3u);
  EXPECT_EQ(b.dropped_unreadable, 1u);
  EXPECT_EQ(b.dropped(), 1u);
  EXPECT_EQ(report.dropped(), 4u);
  EXPECT_EQ(report.sequence_missing(), 0u) << "a dropped cloud is not missing";
  EXPECT_TRUE(report.warrants_warning());
  const std::string line = cube::formatIngestReport(report, 100, {}, {});
  EXPECT_NE(line.find("dropped by the node 4"), std::string::npos) << line;
  EXPECT_NE(line.find("a: 10 msgs"), std::string::npos) << line;
  EXPECT_NE(line.find("dropped 3 (older than tf history 2, no tf 1, unreadable 0)"),
    std::string::npos) << line;
  EXPECT_NE(line.find("dropped 1 (older than tf history 0, no tf 0, unreadable 1)"),
    std::string::npos) << line;

  // The next window starts clean; a source with no drop prints none.
  stats.record(sample("a", 1.1, 11, "pa"));
  const auto next = stats.take(kT0 + 4 * kSecond);
  EXPECT_EQ(next.dropped(), 0u);
  EXPECT_FALSE(next.warrants_warning());
  EXPECT_EQ(cube::formatIngestReport(next, 100, {}, {}).find("dropped 1 ("), std::string::npos);

  stats.recordDropped("a", cube::IngestDropReason::kNoTransform);
  stats.clear();
  EXPECT_EQ(stats.take(kT0 + 6 * kSecond).dropped(), 0u) << "clear() forgets drops";
}

// PhaseTimings is fed by the ingest thread and the publish worker at once.
TEST(PhaseTimings, TwoThreadsCanFeedIt)
{
  cube::PhaseTimings timings;
  auto feed = [&timings](const std::string & phase) {
      for (int i = 0; i < 10000; ++i) {
        timings.add(phase, 0.001);
        timings.count("n");
      }
    };
  std::thread a(feed, "a");
  std::thread b(feed, "b");
  std::size_t taken_a = 0;
  std::size_t taken_b = 0;
  std::size_t counted = 0;
  for (int i = 0; i < 100; ++i) {
    auto d = timings.takeDurations();
    taken_a += d["a"].count;
    taken_b += d["b"].count;
    counted += timings.takeCounters()["n"];
  }
  a.join();
  b.join();
  auto d = timings.takeDurations();
  taken_a += d["a"].count;
  taken_b += d["b"].count;
  counted += timings.takeCounters()["n"];
  EXPECT_EQ(taken_a, 10000u) << "nothing is lost or counted twice across takes";
  EXPECT_EQ(taken_b, 10000u);
  EXPECT_EQ(counted, 20000u);
}

// An idle node prints nothing: no cloud, only the periodic timers ran. Any cloud,
// any other phase or any counter makes the window worth a line.
TEST(IngestStats, IdleWindowIsOnlyTimers)
{
  const std::set<std::string> timers = {"save", "catalog", "refresh_drain", "disk_serve"};
  std::map<std::string, cube::DurationSummary> phases;
  phases["catalog"].add(0.001);
  phases["save"].add(0.002);
  const std::map<std::string, std::size_t> no_counters;

  cube::IngestStats stats;
  const auto empty = stats.take(kT0 + 30 * kSecond);
  EXPECT_TRUE(cube::ingestWindowIsIdle(empty, phases, no_counters, timers));
  EXPECT_TRUE(cube::ingestWindowIsIdle(empty, {}, no_counters, timers));

  auto with_publish = phases;
  with_publish["publish"].add(0.01);
  EXPECT_FALSE(cube::ingestWindowIsIdle(empty, with_publish, no_counters, timers));
  EXPECT_FALSE(cube::ingestWindowIsIdle(empty, phases, {{"grid_jobs_coalesced", 1}}, timers));

  stats.record(sample("a", 1.0));
  const auto one_cloud = stats.take(kT0 + 60 * kSecond);
  EXPECT_FALSE(cube::ingestWindowIsIdle(one_cloud, phases, no_counters, timers));
  // A source that went quiet still appears in the next window, with 0 msgs: idle.
  const auto quiet = stats.take(kT0 + 90 * kSecond);
  EXPECT_TRUE(cube::ingestWindowIsIdle(quiet, phases, no_counters, timers));
}

// A grid job that finishes on the publish worker after its window's last cloud
// lands in the next window alone: with the worker's phases passed as quiet, that
// window is idle too, so the node does not print a line with no clouds.
TEST(IngestStats, ALateWorkerPhaseAloneIsIdle)
{
  std::set<std::string> quiet = {"save", "catalog", "refresh_drain", "disk_serve"};
  quiet.insert(cube::publishWorkerPhases().begin(), cube::publishWorkerPhases().end());
  EXPECT_EQ(cube::publishWorkerPhases(),
    (std::set<std::string>{"worker_wait", "ca_build_send", "tiles_build_send"}));
  std::map<std::string, cube::DurationSummary> phases;
  phases["catalog"].add(0.001);
  phases["ca_build_send"].add(0.04);
  phases["tiles_build_send"].add(0.02);
  phases["worker_wait"].add(0.001);
  const std::map<std::string, std::size_t> no_counters;

  cube::IngestStats stats;
  const auto empty = stats.take(kT0 + 30 * kSecond);
  EXPECT_TRUE(cube::ingestWindowIsIdle(empty, phases, no_counters, quiet));
  // A dropped waiting job (a reset) is still worth a line.
  EXPECT_FALSE(cube::ingestWindowIsIdle(empty, phases, {{"grid_jobs_dropped", 1}}, quiet));
  // So is a publish cycle on the soundings thread, and any cloud.
  auto with_publish = phases;
  with_publish["publish"].add(0.3);
  EXPECT_FALSE(cube::ingestWindowIsIdle(empty, with_publish, no_counters, quiet));
  stats.record(sample("a", 1.0));
  EXPECT_FALSE(cube::ingestWindowIsIdle(
      stats.take(kT0 + 60 * kSecond), phases, no_counters, quiet));
}

// Cost of record() on the ping path, not asserted: 4 sources at 10 Hz each, every
// source's 64-interval period window already full, numbered, with a receipt time.
// The upper quartile is taken on every call (a copy and nth_element over 64
// intervals).
TEST(IngestStats, RecordCostMeasurement)
{
  cube::IngestStats stats;
  const std::vector<std::string> names = {"bluefin/mbes", "redfish/mbes", "bat/mbes", "orca/mbes"};
  std::vector<cube::IngestSample> samples;
  for (const auto & name : names) {
    samples.push_back(sample(name, 0.0, 1, name + "/publisher-gid-16"));
  }
  constexpr std::size_t kCalls = 100000;
  auto feed = [&stats, &samples](std::size_t i) {
      cube::IngestSample & s = samples[i % samples.size()];
      const std::size_t n = i / samples.size();
      // Jittered 10 Hz stamps so the period window holds distinct values.
      s.stamp_s = 0.1 * static_cast<double>(n) + 0.001 * static_cast<double>(n % 7);
      s.now_s = s.stamp_s + 0.05;
      s.sequence = n + 1;
      atCallback(s, kT0 + static_cast<std::int64_t>(i) * 25000000LL);
      s.received_ns = s.callback_ns - 1000000LL;
      stats.record(s);
    };
  std::size_t i = 0;
  for (; i < 4 * 80; ++i) {   // warm up: fill every period window
    feed(i);
  }
  const auto t0 = std::chrono::steady_clock::now();
  for (std::size_t k = 0; k < kCalls; ++k, ++i) {
    feed(i);
  }
  const double secs = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
  const double ns_per_call = 1e9 * secs / static_cast<double>(kCalls);
  std::cout << "[ cost     ] IngestStats::record: " << ns_per_call << " ns/call (" << kCalls <<
    " calls over " << names.size() << " sources in " << secs << " s)\n";
  RecordProperty("ns_per_record", std::to_string(ns_per_call));
  const auto report = stats.take(kT0 + static_cast<std::int64_t>(i) * 25000000LL);
  EXPECT_EQ(report.received, kCalls + 4 * 80);
  EXPECT_EQ(report.sequence_missing(), 0u);
}
