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

#ifndef CUBE_BATHYMETRY__COALESCING_WORKER_H_
#define CUBE_BATHYMETRY__COALESCING_WORKER_H_

#include <condition_variable>
#include <cstddef>
#include <functional>
#include <mutex>
#include <optional>
#include <thread>
#include <utility>

namespace cube
{

/// One background thread that runs jobs handed to it, holding at most ONE job
/// waiting. A job submitted while another is still waiting is MERGED into the
/// waiting one (the caller's merge decides how), so a slow consumer never builds
/// a queue: the worker always runs the newest state, and nothing the merge keeps
/// is lost.
///
/// Used by the live node to build and send the grid off the soundings thread.
/// Jobs must own everything they read (snapshots, not references into state the
/// submitting thread keeps changing): that ownership is the thread-safety
/// argument, and this class only moves jobs between the two threads under its
/// mutex. The mutex is held to move a job in or out, never while one runs.
  template < typename Job >
  class CoalescingWorker
  {
public:
    using Run = std::function < void(Job &) >;
    using Merge = std::function < void(Job & waiting, Job && newer) >;

    CoalescingWorker(Run run, Merge merge)
      : run_(std::move(run)), merge_(std::move(merge)), thread_([this]() {loop();})
  {
    }

    CoalescingWorker(const CoalescingWorker &) = delete;
    CoalescingWorker & operator = (const CoalescingWorker &) = delete;

    ~CoalescingWorker() {
                       stop();
    }

  /// Hand a job over. Returns true when it was merged into a job still waiting
  /// (the previous one had not started), false when it is the only one waiting.
  /// After stop() a job is dropped and false returned.
    bool submit(Job && job)
    {
      std::lock_guard < std::mutex > lock(mutex_);
      if (stopping_) {
        ++dropped_;
        return false;
      }
      ++submitted_;
      if (waiting_) {
        merge_(*waiting_, std::move(job));
        ++merged_;
        return true;
      }
      waiting_.emplace(std::move(job));
      wake_.notify_one();
      return false;
    }

  /// Drop the waiting job, if any, and block until no job is running. Afterwards
  /// nothing runs until the next submit(). Returns true when a job was dropped.
  /// Must not be called from inside Run (it would wait for itself).
    bool quiesce()
    {
      std::unique_lock < std::mutex > lock(mutex_);
      const bool dropped = waiting_.has_value();
      if (dropped) {
        waiting_.reset();
        ++dropped_;
      }
      idle_.wait(lock, [this]() {return !running_;});
      return dropped;
    }

  /// Block until nothing is waiting and nothing is running: the waiting job,
  /// if any, runs first, so nothing is dropped. It waits for at most two jobs
  /// (the running one and the waiting one) only if nothing submits meanwhile,
  /// so call it from the one thread that submits. After stop() it returns
  /// once the running job is done. Must not be called from inside Run.
    void drain()
    {
      std::unique_lock < std::mutex > lock(mutex_);
      idle_.wait(lock, [this]() {return (stopping_ || !waiting_) && !running_;});
    }

  /// Quiesce, then end the thread. Idempotent.
    void stop()
    {
      {
        std::lock_guard < std::mutex > lock(mutex_);
        if (stopping_ && !thread_.joinable()) {
          return;
        }
        stopping_ = true;
        if (waiting_) {
          waiting_.reset();
          ++dropped_;
        }
        wake_.notify_all();
      }
      if (thread_.joinable() && thread_.get_id() != std::this_thread::get_id()) {
        thread_.join();
      }
    }

  /// Counters since construction.
    std::size_t submitted() const {std::lock_guard < std::mutex > l(mutex_); return submitted_;}
    std::size_t merged() const {std::lock_guard < std::mutex > l(mutex_); return merged_;}
    std::size_t dropped() const {std::lock_guard < std::mutex > l(mutex_); return dropped_;}
    std::size_t completed() const {std::lock_guard < std::mutex > l(mutex_); return completed_;}
  /// Runs that ended in an exception (caught here so the thread survives).
    std::size_t failed() const {std::lock_guard < std::mutex > l(mutex_); return failed_;}

  /// True when nothing is waiting and nothing is running.
    bool idle() const
    {
      std::lock_guard < std::mutex > lock(mutex_);
      return !waiting_ && !running_;
    }

private:
    void loop()
    {
      std::unique_lock < std::mutex > lock(mutex_);
      while (true) {
        wake_.wait(lock, [this]() {return stopping_ || waiting_.has_value();});
        if (stopping_) {
          break;
        }
        Job job = std::move(*waiting_);
        waiting_.reset();
        running_ = true;
        lock.unlock();
        bool ok = true;
        try {
          run_(job);
        } catch (...) {
        // Run is expected to contain its own errors; this keeps one that does
        // not from ending the thread (and std::terminate with it).
        ok = false;
        }
        lock.lock();
        running_ = false;
        ++completed_;
        if (!ok) {
          ++failed_;
        }
        idle_.notify_all();
      }
      running_ = false;
      idle_.notify_all();
    }

    Run run_;
    Merge merge_;
    mutable std::mutex mutex_;
    std::condition_variable wake_;
    std::condition_variable idle_;
    std::optional < Job > waiting_;
    bool running_ = false;
    bool stopping_ = false;
    std::size_t submitted_ = 0;
    std::size_t merged_ = 0;
    std::size_t dropped_ = 0;
    std::size_t completed_ = 0;
    std::size_t failed_ = 0;
  // Last: started after every member above is initialised.
    std::thread thread_;
  };

}  // namespace cube

#endif  // CUBE_BATHYMETRY__COALESCING_WORKER_H_
