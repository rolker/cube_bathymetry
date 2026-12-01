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

#include "cube_bathymetry/ingest_stats.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace cube
{

void DurationSummary::add(double seconds)
{
  if (!std::isfinite(seconds)) {
    return;
  }
  // The first sample seeds the maximum: an all-negative series (a sonar clock
  // ahead of this host's, for the age) must not read as max 0.
  max_s = count == 0 ? seconds : std::max(max_s, seconds);
  ++count;
  sum_s += seconds;
}

void PhaseTimings::add(const std::string & phase, double seconds)
{
  std::lock_guard<std::mutex> lock(mutex_);
  durations_[phase].add(seconds);
}

void PhaseTimings::count(const std::string & counter, std::size_t n)
{
  std::lock_guard<std::mutex> lock(mutex_);
  counters_[counter] += n;
}

std::map<std::string, DurationSummary> PhaseTimings::takeDurations()
{
  std::lock_guard<std::mutex> lock(mutex_);
  std::map<std::string, DurationSummary> out;
  out.swap(durations_);
  return out;
}

std::map<std::string, std::size_t> PhaseTimings::takeCounters()
{
  std::lock_guard<std::mutex> lock(mutex_);
  std::map<std::string, std::size_t> out;
  out.swap(counters_);
  return out;
}

std::size_t IngestReport::sequence_missing() const
{
  std::size_t n = 0;
  for (const auto & s : sources) {
    n += s.sequence_missing;
  }
  return n;
}

std::size_t IngestReport::stamp_estimated_missing() const
{
  std::size_t n = 0;
  for (const auto & s : sources) {
    n += s.stamp_estimated_missing;
  }
  return n;
}

std::size_t IngestReport::dropped() const
{
  std::size_t n = 0;
  for (const auto & s : sources) {
    n += s.dropped();
  }
  return n;
}

bool IngestReport::warrants_warning() const
{
  // A stall with nothing lost is counted in the line but does not make it a WARN
  // (owner's decision, cube_bathymetry#188): a WARN every window teaches nobody.
  if (sequence_missing() > 0 || dropped() > 0) {
    return true;
  }
  for (const auto & s : sources) {
    if (!s.has_sequence && s.stamp_estimated_missing > 0) {
      return true;
    }
  }
  return false;
}

IngestStats::IngestStats(
  double gap_factor, std::size_t period_window, std::size_t min_intervals,
  double stall_threshold_s)
: gap_factor_(gap_factor > 1.0 ? gap_factor : 1.8),
  period_window_(std::max<std::size_t>(period_window, 1)),
  min_intervals_(std::max<std::size_t>(std::min(min_intervals, period_window_), 1)),
  stall_threshold_s_(stall_threshold_s > 0.0 ? stall_threshold_s : 0.5)
{
}

double IngestStats::upperQuartile(const std::deque<double> & values)
{
  if (values.empty()) {
    return 0.0;
  }
  std::vector<double> v(values.begin(), values.end());
  const std::size_t k = std::min(v.size() - 1, (3 * v.size()) / 4);
  std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(k), v.end());
  return v[k];
}

double IngestStats::mean(const std::deque<double> & values)
{
  if (values.empty()) {
    return 0.0;
  }
  double sum = 0.0;
  for (double v : values) {
    sum += v;
  }
  return sum / static_cast<double>(values.size());
}

double IngestStats::period(const std::deque<double> & values) const
{
  // The mean of the intervals at or under gap_factor x the upper quartile: an
  // outlier that entered the intervals before the period was known (a pause),
  // or through a re-learn, would otherwise inflate it and hide later gaps.
  const double limit = gap_factor_ * upperQuartile(values);
  double sum = 0.0;
  std::size_t n = 0;
  for (double v : values) {
    if (v <= limit) {
      sum += v;
      ++n;
    }
  }
  return n == 0 ? mean(values) : sum / static_cast<double>(n);
}

void IngestStats::record(const IngestSample & sample)
{
  if (window_start_ns_ == 0) {
    window_start_ns_ = sample.callback_steady_ns;
  }
  ++received_;

  // Executor-side lag: the gap since the previous callback (steady clock), and
  // how long this message sat in the subscription queue (system clock, as the
  // rmw's receive time is). A negative wait is a system-clock step back between
  // the receipt and the callback, not an unknown wait: it counts as none. A
  // step forward there is added to the wait, and cannot be told from one.
  const bool wait_known = sample.received_ns > 0;
  const double wait = wait_known ?
    1e-9 * static_cast<double>(std::max<std::int64_t>(sample.callback_ns - sample.received_ns, 0)) :
    0.0;
  if (last_callback_ns_ != 0 && sample.callback_steady_ns >= last_callback_ns_) {
    const double gap =
      1e-9 * static_cast<double>(sample.callback_steady_ns - last_callback_ns_);
    max_callback_gap_s_ = std::max(max_callback_gap_s_, gap);
    if (gap > stall_threshold_s_) {
      // A stall only when the message that ends the gap was already waiting
      // for most of it (kStallQueueWaitFraction), or for longer than the
      // threshold itself: a stall that overflowed the keep-last queue leaves
      // only the newest clouds, which waited about depth / rate of the gap.
      // With no receipt time, any long gap counts, as there is nothing to
      // tell the two apart.
      if (!wait_known || wait > kStallQueueWaitFraction * gap || wait > stall_threshold_s_) {
        ++stalls_;
      }
    }
  }
  last_callback_ns_ = sample.callback_steady_ns;
  if (wait_known) {
    queue_wait_.add(wait);
  }

  SourceState & state = sources_[sample.source];
  SourceReport & w = state.window;
  w.source = sample.source;
  ++w.received;
  w.age.add(sample.now_s - sample.stamp_s);

  // Exact gap detection from the publisher's own numbering, per publisher and
  // across sources (one publisher may carry several frame_ids).
  if (sample.sequence != IngestSample::kNoSequence && sample.sequence != 0) {
    w.has_sequence = true;
    auto it = last_sequence_.find(sample.publisher);
    if (it == last_sequence_.end()) {
      last_sequence_.emplace(sample.publisher, sample.sequence);
    } else if (sample.sequence > it->second) {
      w.sequence_missing += static_cast<std::size_t>(sample.sequence - it->second - 1);
      it->second = sample.sequence;
    } else {
      ++w.sequence_out_of_order;
    }
  }

  // Heuristic gap detection from header stamps: an interval longer than
  // gap_factor x the upper quartile of the recent intervals is a gap, and the
  // clouds it implies are counted against the period (period()), at least one
  // per gap.
  if (state.have_stamp) {
    const double interval = sample.stamp_s - state.last_stamp_s;
    if (!(interval > 0.0)) {
      ++w.stamp_not_advancing;
    } else {
      w.max_interval_s = std::max(w.max_interval_s, interval);
      const bool known = state.intervals.size() >= min_intervals_;
      bool is_gap = false;
      if (known && interval > gap_factor_ * upperQuartile(state.intervals)) {
        is_gap = true;
        ++w.stamp_gaps;
        const double ratio = std::round(interval / period(state.intervals));
        w.stamp_estimated_missing += static_cast<std::size_t>(std::max(ratio, 2.0)) - 1;
      }
      // A gap is not a period sample: one outage must not drag the period up
      // and hide the next one.
      if (!is_gap) {
        state.intervals.push_back(interval);
        while (state.intervals.size() > period_window_) {
          state.intervals.pop_front();
        }
      }
      // Re-learn: when gaps are half or more of the recent intervals, they are
      // the source's new cadence (a slower ping rate, or a multi-ping pattern
      // that started after the period was learned), not loss. Start over from
      // the intervals since the first of those gaps.
      if (known) {
        state.recent.push_back({interval, is_gap});
        if (state.recent.size() > 2 * kRelearnAfterGaps) {
          state.recent.pop_front();
        }
        std::size_t gaps = 0;
        for (const auto & r : state.recent) {
          gaps += r.second ? 1 : 0;
        }
        if (gaps >= kRelearnAfterGaps) {
          auto first_gap = std::find_if(
            state.recent.begin(), state.recent.end(),
            [](const std::pair<double, bool> & r) {return r.second;});
          state.intervals.clear();
          for (auto it = first_gap; it != state.recent.end(); ++it) {
            state.intervals.push_back(it->first);
          }
          while (state.intervals.size() > period_window_) {
            state.intervals.pop_front();
          }
          state.recent.clear();
          ++w.period_relearned;
        }
      }
    }
  }
  if (!state.have_stamp || sample.stamp_s > state.last_stamp_s) {
    state.last_stamp_s = sample.stamp_s;
    state.have_stamp = true;
  }
}

void IngestStats::recordDropped(const std::string & source, IngestDropReason reason)
{
  SourceReport & w = sources_[source].window;
  w.source = source;
  switch (reason) {
    case IngestDropReason::kNoTransform:
      ++w.dropped_no_transform;
      break;
    case IngestDropReason::kOlderThanTfHistory:
      ++w.dropped_older_than_tf;
      break;
    case IngestDropReason::kUnreadable:
      ++w.dropped_unreadable;
      break;
  }
}

void IngestStats::recordCallbackDuration(double seconds)
{
  callback_busy_.add(seconds);
}

IngestReport IngestStats::take(std::int64_t now_ns)
{
  IngestReport report;
  if (window_start_ns_ != 0 && now_ns > window_start_ns_) {
    report.window_s = 1e-9 * static_cast<double>(now_ns - window_start_ns_);
  }
  report.received = received_;
  report.queue_wait = queue_wait_;
  report.callback_busy = callback_busy_;
  report.max_callback_gap_s = max_callback_gap_s_;
  report.stalls = stalls_;
  if (report.window_s > 0.0) {
    const double rate = static_cast<double>(received_) / report.window_s;
    report.estimated_max_backlog = queue_wait_.max_s * rate;
  }
  for (auto & entry : sources_) {
    SourceState & state = entry.second;
    SourceReport w = state.window;
    w.source = entry.first;
    w.period_s = state.intervals.size() >= min_intervals_ ? period(state.intervals) : 0.0;
    report.sources.push_back(std::move(w));
    state.window = SourceReport{};
  }

  window_start_ns_ = now_ns;
  received_ = 0;
  queue_wait_ = DurationSummary{};
  callback_busy_ = DurationSummary{};
  max_callback_gap_s_ = 0.0;
  stalls_ = 0;
  return report;
}

void IngestStats::clear()
{
  sources_.clear();
  last_sequence_.clear();
  window_start_ns_ = 0;
  last_callback_ns_ = 0;
  received_ = 0;
  queue_wait_ = DurationSummary{};
  callback_busy_ = DurationSummary{};
  max_callback_gap_s_ = 0.0;
  stalls_ = 0;
}

const std::set<std::string> & publishWorkerPhases()
{
  static const std::set<std::string> phases = {"worker_wait", "ca_build_send", "tiles_build_send"};
  return phases;
}

bool ingestWindowIsIdle(
  const IngestReport & report, const std::map<std::string, DurationSummary> & phases,
  const std::map<std::string, std::size_t> & counters,
  const std::set<std::string> & timer_phases)
{
  if (report.received > 0 || report.dropped() > 0 || !counters.empty()) {
    return false;
  }
  for (const auto & p : phases) {
    if (timer_phases.count(p.first) == 0) {
      return false;
    }
  }
  return true;
}

namespace
{

std::string ms(double seconds)
{
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%.0f", 1e3 * seconds);
  return buf;
}

std::string fixed(double value, int decimals)
{
  char buf[32];
  std::snprintf(buf, sizeof(buf), "%.*f", decimals, value);
  return buf;
}

}  // namespace

std::string formatIngestReport(
  const IngestReport & report, std::size_t queue_depth,
  const std::map<std::string, DurationSummary> & phases,
  const std::map<std::string, std::size_t> & counters)
{
  std::ostringstream out;
  const double rate = report.window_s > 0.0 ?
    static_cast<double>(report.received) / report.window_s : 0.0;
  // No source with sequence numbers (Cyclone DDS): the exact count is unknown,
  // not zero.
  const bool any_sequence = std::any_of(
    report.sources.begin(), report.sources.end(),
    [](const SourceReport & s) {return s.has_sequence;});
  out << "Soundings ingest over " << fixed(report.window_s, 1) << " s: " <<
    report.received << " msgs (" << fixed(rate, 1) << "/s); missing by publisher seq " <<
    (any_sequence ? std::to_string(report.sequence_missing()) : std::string("n/a")) <<
    ", dropped by the node " << report.dropped() <<
    ", est. missing by stamp gaps " <<
    report.stamp_estimated_missing() << "; queue wait max " << ms(report.queue_wait.max_s) <<
    " ms mean " << ms(report.queue_wait.mean()) << " ms (~" <<
    fixed(report.estimated_max_backlog, 0) << " of depth " << queue_depth <<
    " queued at worst); callback busy " <<
    fixed(report.window_s > 0.0 ? 100.0 * report.callback_busy.sum_s / report.window_s : 0.0, 0) <<
    "% (max " << ms(report.callback_busy.max_s) << " ms); longest gap between callbacks " <<
    ms(report.max_callback_gap_s) << " ms, " << report.stalls << " executor stalls";
  for (const auto & s : report.sources) {
    out << " | " << s.source << ": " << s.received << " msgs, seq missing ";
    if (s.has_sequence) {
      out << s.sequence_missing;
      if (s.sequence_out_of_order > 0) {
        out << " (+" << s.sequence_out_of_order << " out of order)";
      }
    } else {
      out << "n/a";
    }
    out << ", stamp gaps " << s.stamp_gaps << " (~" << s.stamp_estimated_missing <<
      " msgs; period " << (s.period_s > 0.0 ? fixed(s.period_s, 3) + " s" : "unknown") <<
      ", longest " << fixed(s.max_interval_s, 3) << " s)";
    if (s.period_relearned > 0) {
      out << ", period re-learned";
    }
    if (s.stamp_not_advancing > 0) {
      out << ", " << s.stamp_not_advancing << " stamps not advancing";
    }
    if (s.dropped() > 0) {
      out << ", dropped " << s.dropped() << " (older than tf history " <<
        s.dropped_older_than_tf << ", no tf " << s.dropped_no_transform << ", unreadable " <<
        s.dropped_unreadable << ")";
    }
    out << ", age mean " << ms(s.age.mean()) << " max " << ms(s.age.max_s) << " ms";
  }
  if (!phases.empty() || !counters.empty()) {
    out << " || publish:";
    for (const auto & p : phases) {
      out << " " << p.first << " " << p.second.count << "x mean " << ms(p.second.mean()) <<
        " max " << ms(p.second.max_s) << " ms;";
    }
    for (const auto & c : counters) {
      out << " " << c.first << " " << c.second << ";";
    }
  }
  return out.str();
}

}  // namespace cube
