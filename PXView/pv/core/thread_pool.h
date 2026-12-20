#ifndef PXVIEW_CORE_THREAD_POOL_H
#define PXVIEW_CORE_THREAD_POOL_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <future>
#include <memory>
#include <mutex>
#include <queue>
#include <string>
#include <thread>
#include <vector>

#include "pv/core/thread_naming.h"

namespace pv {
namespace core {

/**
 * ThreadPool — lightweight worker thread pool with wait_for_idle support.
 *
 * Plan B Phase 3: provides a unified thread management layer for
 * DecodeTaskManager, FilterProcessor, and StoreSession, replacing the
 * scattered std::thread instances (~27 sites across 6 modules).
 *
 * Design goals:
 *   - Simple: no task priorities, no cancellation, no task handles.
 *     Just submit() + wait_for_idle(), matching the current usage pattern.
 *   - Safe: destructor signals stop + joins all threads, so no detached
 *     threads survive after the pool is destroyed.
 *   - Non-blocking submit: submit() never blocks (queue is unbounded).
 *
 * 不做任务生命周期管理：没有任务句柄、没有取消、没有状态回查。当前用法就是
 * "提交后不管 + 停止时 join"，因此只保留 submit() + wait_for_idle() 两个
 * 入口；等到真的需要按任务取消/查状态时再扩，而不是现在就把复杂度背上。
 */
class ThreadPool {
public:
  explicit ThreadPool(size_t thread_count = 2,
                      const std::string &name = "pxv-pool")
      : _stop_flag(false), _name(name) {
    for (size_t i = 0; i < thread_count; ++i) {
      spawn_worker_locked();
    }
  }

  ~ThreadPool() { shutdown(); }

  ThreadPool(const ThreadPool &) = delete;
  ThreadPool &operator=(const ThreadPool &) = delete;

  /// Submit a task. Returns a future so the caller can wait if needed.
  /// submit() is thread-safe.
  std::future<void> submit(std::function<void()> task) {
    auto promise = std::make_shared<std::promise<void>>();
    auto fut = promise->get_future();
    {
      std::lock_guard<std::mutex> lock(_mutex);
      _tasks.push([promise, task = std::move(task)]() {
        task();
        promise->set_value();
      });
    }
    _cv.notify_one();
    return fut;
  }

  /// Block until all queued tasks are completed and no worker is active.
  /// Thread-safe. Can be called concurrently with submit() (it will
  /// wait for tasks submitted before the call).
  ///
  /// WARNING: unbounded. Never call this from the GUI thread — a long task
  /// (e.g. glitch filter over a 1 GS/s capture) would freeze the event loop
  /// and the window manager would mark the app "not responding". Use
  /// wait_for_idle_for() on any GUI-reachable path.
  void wait_for_idle() {
    std::unique_lock<std::mutex> lock(_mutex);
    _idle_cv.wait(lock, [this]() {
      return _tasks.empty() && _active_count.load() == 0;
    });
  }

  /// Bounded variant of wait_for_idle(). Returns true if the pool became idle
  /// within `timeout`, false on timeout (the pool keeps running the task).
  /// This is the only join variant safe to call from the GUI thread.
  bool wait_for_idle_for(std::chrono::milliseconds timeout) {
    std::unique_lock<std::mutex> lock(_mutex);
    return _idle_cv.wait_for(lock, timeout, [this]() {
      return _tasks.empty() && _active_count.load() == 0;
    });
  }

  /// True when no task is queued and no worker is executing one.
  bool is_idle() const {
    std::lock_guard<std::mutex> lock(_mutex);
    return _tasks.empty() && _active_count.load() == 0;
  }

  /// Grow the pool to at least min_threads worker threads.
  /// If the pool already has >= min_threads workers, this is a no-op.
  /// Safe to call concurrently with submit(). New threads start
  /// immediately and can pick up queued tasks.
  /// This restores the pre-Plan-B parallelism where each decoder ran
  /// on its own dedicated thread.
  void grow(size_t min_threads) {
    std::lock_guard<std::mutex> lock(_mutex);
    if (_stop_flag.load())
      return;
    while (_workers.size() < min_threads) {
      spawn_worker_locked();
    }
  }

  /// Return the current number of worker threads.
  size_t worker_count() const {
    std::lock_guard<std::mutex> lock(_mutex);
    return _workers.size();
  }

  /// Signal all workers to stop and join them. Called by destructor.
  /// Can be called manually (e.g. from SigSession::Close()).
  void shutdown() {
    {
      std::lock_guard<std::mutex> lock(_mutex);
      if (_stop_flag.load())
        return;
      _stop_flag.store(true);
    }
    _cv.notify_all();
    for (auto &w : _workers) {
      if (w.joinable())
        w.join();
    }
    _workers.clear();
  }

private:
  // Caller must hold _mutex. Names each new worker "<pool>-<n>" so debugger
  // thread lists and sanitizer reports show which executor a thread belongs to.
  void spawn_worker_locked() {
    const unsigned n = _next_worker_id.fetch_add(1, std::memory_order_relaxed);
    _workers.emplace_back([this, n]() {
      set_current_thread_name(_name + "-" + std::to_string(n));
      worker_loop();
    });
  }

  void worker_loop() {
    while (true) {
      std::function<void()> task;
      {
        std::unique_lock<std::mutex> lock(_mutex);
        _cv.wait(lock, [this]() {
          return _stop_flag.load() || !_tasks.empty();
        });
        if (_stop_flag.load() && _tasks.empty())
          return;
        task = std::move(_tasks.front());
        _tasks.pop();
        _active_count.fetch_add(1);
      }
      task();
      _active_count.fetch_sub(1);
      {
        std::lock_guard<std::mutex> lock(_mutex);
        if (_tasks.empty() && _active_count.load() == 0)
          _idle_cv.notify_all();
      }
    }
  }

  std::vector<std::thread> _workers;
  std::queue<std::function<void()>> _tasks;
  mutable std::mutex _mutex;
  std::condition_variable _cv;
  std::condition_variable _idle_cv;
  std::atomic<bool> _stop_flag;
  std::atomic<int> _active_count{0};
  // Declared after _stop_flag so the existing constructor init order is kept.
  std::string _name;
  std::atomic<unsigned> _next_worker_id{0};
};

} // namespace core
} // namespace pv

#endif // PXVIEW_CORE_THREAD_POOL_H
