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

#ifndef CUBE_BATHYMETRY__INGEST_STATS_H_
#define CUBE_BATHYMETRY__INGEST_STATS_H_

#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace cube
{

/// One received `soundings` message, as the ingest statistics see it. Plain data,
/// no ROS types, so the statistics can be tested without a middleware.
  struct IngestSample
  {
  /// Sentinel for "the middleware did not give a publication sequence number"
  /// (rmw's RMW_MESSAGE_INFO_SEQUENCE_NUMBER_UNSUPPORTED has the same value).
    static constexpr std::uint64_t kNoSequence = std::numeric_limits < std::uint64_t > ::max();

  /// header.frame_id: one sonar (one boat in the four-boat demo).
    std::string source;
  /// Opaque publisher identity (the rmw publisher GID bytes); empty when unknown.
  /// The publication sequence number is only meaningful per publisher.
    std::string publisher;
  /// Publication sequence number set by the publisher, or kNoSequence. 0 is also
  /// treated as unknown (some rmw implementations leave it zeroed).
    std::uint64_t sequence = kNoSequence;
  /// header.stamp, seconds on the node clock's time base.
    double stamp_s = 0.0;
  /// The node clock at callback entry (sim time under use_sim_time), seconds.
    double now_s = 0.0;
  /// System clock when the middleware received the message, ns; 0 when unknown.
  /// Cyclone DDS puts the take time here, which makes the queue wait about 0.
    std::int64_t received_ns = 0;
  /// System clock at callback entry, ns: compared with received_ns only (the
  /// queue wait), since the rmw's receive time is on the system clock.
    std::int64_t callback_ns = 0;
  /// Steady clock at callback entry, ns: the gaps between callbacks and the
  /// report window, which a system-clock step (GPS, chrony) must not move.
    std::int64_t callback_steady_ns = 0;
  };

/// Count, sum and maximum of a duration, in seconds. A duration can be negative
/// (an age when the sender's clock is ahead); max_s is 0 only while count is 0.
  struct DurationSummary
  {
    std::size_t count = 0;
    double sum_s = 0.0;
    double max_s = 0.0;

    void add(double seconds);
    double mean() const {return count == 0 ? 0.0 : sum_s / static_cast < double > (count);}
  };

/// Named duration summaries that two threads can feed: the ingest (executor)
/// thread and the grid publish worker. take() returns and clears them.
  class PhaseTimings
  {
public:
    void add(const std::string & phase, double seconds);
  /// Bump a named counter (a coalesced publish job, say).
    void count(const std::string & counter, std::size_t n = 1);
    std::map < std::string, DurationSummary > takeDurations();
    std::map < std::string, std::size_t > takeCounters();

private:
    std::mutex mutex_;
    std::map < std::string, DurationSummary > durations_;
    std::map < std::string, std::size_t > counters_;
  };

/// Why the node dropped a whole cloud it had taken (and counted as received).
  enum class IngestDropReason
  {
  /// No transform earth <- frame at all.
    kNoTransform,
  /// Stamped before the oldest sample of a transform in its chain (the
  /// stale-cloud guard): there is no pose for it.
    kOlderThanTfHistory,
  /// The cloud could not be read (a missing field, say).
    kUnreadable,
  };

/// What one source did over one reporting window.
  struct SourceReport
  {
    std::string source;
    std::size_t received = 0;
  /// Exact: messages the publisher numbered and this subscription never took
  /// (lost on the wire, OR overwritten in the subscription's keep-last queue,
  /// OR taken by nobody because the queue was full). Only counted while the
  /// middleware provides publication sequence numbers (Fast DDS does). The
  /// numbering is per publisher; when one publisher carries several sources
  /// (a bag replay), a gap is counted under the source of the message that
  /// revealed it, since the missing messages' frame_id is unknown.
    std::size_t sequence_missing = 0;
  /// Messages whose sequence number was not above the last one from the same
  /// publisher (reordered or duplicated).
    std::size_t sequence_out_of_order = 0;
  /// True when at least one message in the window carried a sequence number.
    bool has_sequence = false;
  /// Heuristic, from header stamps: intervals longer than gap_factor x the
  /// upper quartile of the recent intervals. It cannot tell a lost message
  /// from one the source never produced (a sonar that paused), and it
  /// under-counts a quarter or more of the messages lost at random, whose gaps
  /// reach kRelearnAfterGaps by chance and are re-learned as the cadence.
    std::size_t stamp_gaps = 0;
  /// Messages the long intervals imply are missing: sum of
  /// round(interval / period) - 1, at least 1, over the gaps. Same caveat.
    std::size_t stamp_estimated_missing = 0;
  /// Times the period was re-learned this window (IngestStats::kRelearnAfterGaps).
    std::size_t period_relearned = 0;
  /// Header stamps that did not advance (duplicate or older stamp).
    std::size_t stamp_not_advancing = 0;
  /// Mean of the recent header-stamp intervals that were not gaps, leaving out
  /// any over gap_factor x their upper quartile (a pause taken in before the
  /// period was known): the expected time per message; 0 until known.
    double period_s = 0.0;
  /// Longest header-stamp interval this window.
    double max_interval_s = 0.0;
  /// Message age at callback entry: node now - header stamp.
    DurationSummary age;
  /// Whole clouds taken (counted in `received`) and then dropped by the node,
  /// per IngestDropReason. Exact. Not counted: per-point drops (non-finite
  /// soundings) inside a cloud that is otherwise ingested.
    std::size_t dropped_no_transform = 0;
    std::size_t dropped_older_than_tf = 0;
    std::size_t dropped_unreadable = 0;
    std::size_t dropped() const
    {
      return dropped_no_transform + dropped_older_than_tf + dropped_unreadable;
    }
  };

/// Everything over one reporting window.
  struct IngestReport
  {
    double window_s = 0.0;
    std::size_t received = 0;
  /// Time each message spent between the middleware receiving it and the
  /// callback running: the subscription-queue backlog, in time.
    DurationSummary queue_wait;
  /// Messages that were waiting in the queue at the worst moment, estimated as
  /// max queue wait x the window's mean arrival rate. Compare with the depth.
    double estimated_max_backlog = 0.0;
  /// Longest time between two consecutive soundings callbacks (steady clock):
  /// a stalled executor, or simply no traffic; read it with `received`.
    double max_callback_gap_s = 0.0;
  /// Callback gaps over the stall threshold that the executor caused: the
  /// message that ended the gap had waited in the queue for more than
  /// IngestStats::kStallQueueWaitFraction of the gap, or for more than the
  /// threshold itself (a stall that overflowed the keep-last queue leaves only
  /// the newest messages, which waited about depth / rate). A gap with no traffic
  /// (a slow or paused sonar) is not a stall. The receipt time is the rmw's:
  /// Fast DDS and rmw_zenoh give the middleware's receive time (system clock),
  /// so stalls are measured; Cyclone DDS gives the take time, so the wait reads
  /// about 0 and no stall is detected there. With no receipt time at all (0)
  /// every gap over the threshold counts.
    std::size_t stalls = 0;
  /// Time spent inside the soundings callback (ingest only).
    DurationSummary callback_busy;
    std::vector < SourceReport > sources;
    std::size_t sequence_missing() const;
    std::size_t stamp_estimated_missing() const;
  /// Whole clouds the node took and then dropped, over all sources.
    std::size_t dropped() const;
  /// True when the periodic line should be a WARN: soundings were lost
  /// (missing by sequence, or dropped by the node), or a source WITHOUT
  /// sequence numbers shows stamp gaps. Where a source has sequence numbers
  /// they are exact, and its stamp-gap estimate (which also counts a paused
  /// sonar) is printed but does not make the line a WARN. Executor stalls
  /// are printed in the line but do not make it a WARN by themselves: a
  /// stall that lost nothing is an INFO line.
    bool warrants_warning() const;
  };

/// Drop/lag accounting for the soundings subscription (best effort, so a lost
/// message is never reported by the middleware itself).
///
/// Not thread-safe: fed and read on the ingest (executor) thread only.
  class IngestStats
  {
public:
  /// @param gap_factor        a stamp interval above gap_factor x the upper quartile
  ///                          of the recent intervals is a gap.
  /// @param period_window     intervals kept per source for the period.
  /// @param min_intervals     intervals needed before the period is trusted.
  /// @param stall_threshold_s a callback gap above this can count as a stall
  ///                          (see IngestReport::stalls).
    explicit IngestStats(
      double gap_factor = 1.8, std::size_t period_window = 64,
      std::size_t min_intervals = 8, double stall_threshold_s = 0.5);

    void record(const IngestSample & sample);
  /// A cloud from @p source, already passed to record(), was dropped whole.
    void recordDropped(const std::string & source, IngestDropReason reason);
  /// Seconds spent in one callback.
    void recordCallbackDuration(double seconds);
  /// Return the window that ended at @p now_ns (steady clock) and start a new
  /// one. Per-source cursors (last stamp, last sequence, recent intervals)
  /// carry over, so a gap that spans two windows is counted once.
    IngestReport take(std::int64_t now_ns);
  /// Forget everything (a new session).
    void clear();

    double stallThreshold() const {return stall_threshold_s_;}

  /// A callback gap is a stall only when the message that ends it had waited
  /// in the queue for more than this fraction of the gap. The gap runs from
  /// one callback's entry to the next; whatever part of it the next message
  /// spent queued is time the executor held it back, the rest is time with
  /// nothing to take. More than half: the gap is mostly the executor's doing.
  /// A sonar slower than the threshold, or paused, leaves a wait near zero; a
  /// stall under steady traffic leaves a wait of the stall minus at most one
  /// arrival period.
    static constexpr double kStallQueueWaitFraction = 0.5;

  /// The period is re-learned when this many of the last 2 x kRelearnAfterGaps
  /// intervals were gaps: then gaps are the source's cadence, not loss. A ping
  /// rate that slows past gap_factor (a range or mode change) gives this many
  /// gaps in a row; a multi-ping pattern (short, long, short, long) that starts
  /// after the period was learned gives one every other interval. One outage
  /// never reaches it; loss of a quarter or more of the messages at random
  /// reaches it by chance (SourceReport::stamp_gaps).
  /// Eight: the same evidence min_intervals asks for by default before a period
  /// is trusted at all, and at most eight false gaps, once, per change.
    static constexpr std::size_t kRelearnAfterGaps = 8;

private:
    struct SourceState
    {
      bool have_stamp = false;
      double last_stamp_s = 0.0;
      /// Recent positive stamp intervals that were not gaps: the period.
      std::deque < double > intervals;
      /// The last 2 x kRelearnAfterGaps intervals once the period is known,
      /// each with whether it was a gap.
      std::deque < std::pair < double, bool >> recent;
      SourceReport window;
    };
    static double upperQuartile(const std::deque < double > &values);
    static double mean(const std::deque < double > &values);
    /// Mean of @p values at or under gap_factor x their upper quartile.
    double period(const std::deque < double > &values) const;

    double gap_factor_;
    std::size_t period_window_;
    std::size_t min_intervals_;
    double stall_threshold_s_;

    std::map < std::string, SourceState > sources_;
    /// Last sequence number per publisher, across sources: a publisher numbers
    /// every message it sends, whatever its frame_id.
    std::map < std::string, std::uint64_t > last_sequence_;
    std::int64_t window_start_ns_ = 0;
    std::int64_t last_callback_ns_ = 0;
    std::size_t received_ = 0;
    DurationSummary queue_wait_;
    DurationSummary callback_busy_;
    double max_callback_gap_s_ = 0.0;
    std::size_t stalls_ = 0;
  };

/// The phases the grid publish worker times (publish_thread): `worker_wait`,
/// `ca_build_send` and `tiles_build_send`. A job follows a cloud but can finish
/// in the next window, so these alone do not make a window worth a line; pass
/// them in ingestWindowIsIdle's @p timer_phases with the timers.
  const std::set < std::string > & publishWorkerPhases();

/// True when a window is not worth a line: no cloud was received (so none was
/// dropped and no stall was seen), no counter moved, and every phase that ran
/// is one of @p timer_phases (periodic timers that run on an idle node too, and
/// publishWorkerPhases()).
  bool ingestWindowIsIdle(
    const IngestReport & report, const std::map < std::string, DurationSummary > &phases,
    const std::map < std::string, std::size_t > &counters,
    const std::set < std::string > &timer_phases);

/// The periodic log line for an IngestReport plus the publish-side timings.
/// @param queue_depth the configured soundings queue depth, for comparison.
  std::string formatIngestReport(
    const IngestReport & report, std::size_t queue_depth,
    const std::map < std::string, DurationSummary > &phases,
    const std::map < std::string, std::size_t > &counters);

}  // namespace cube

#endif  // CUBE_BATHYMETRY__INGEST_STATS_H_
