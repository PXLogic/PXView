// PXView P0 baseline metrics — thread-model refactor Phase 0 scaffolding.
//
// Purpose: give the P0 baseline (25-channel capture, rename/reload, concurrent
// API calls, work-mode switches) a small, stable set of measurements without
// changing any product behaviour. Everything here is *measurement only*:
//
//   * runtime-gated: active only when the process env has PXVIEW_METRICS=1
//     (read once). Disabled builds pay a single relaxed atomic load + a
//     predicted branch per observation point.
//   * always compiled (unlike pv/base/perf.h, which is behind the
//     ENABLE_PERF configure gate): so Release, ASan, TSan and Windows CI runs
//     all expose the same baseline without a special build flag.
//   * Qt-free except start_ui_lag_probe(), which only needs QtCore (QTimer)
//     and is called from the GUI / headless entry points on the main thread.
//
// Everything is append-only observation: no code here mutates session state,
// no locking is added to hot paths, and nothing is fixed in P0 (per plan
// Phase 0, races are recorded, not repaired).
//
// Exposed to automation through the existing MCP tool
//   get_session_status include='metrics' -> result["runtimeMetrics"]
// (no new MCP tool, so the 45-tool contract used by tests stays intact).

#ifndef PXVIEW_CORE_RUNTIME_METRICS_H
#define PXVIEW_CORE_RUNTIME_METRICS_H

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>

namespace pv {
namespace core {

class RuntimeMetrics {
public:
  static RuntimeMetrics &instance();

  /// True when PXVIEW_METRICS is set to a non-empty value other than "0".
  static bool enabled() noexcept;

  /// Override the env-derived enable flag (used by tests / scripts).
  void set_enabled(bool on) noexcept;

  /// Zero all counters (e.g. between scenario phases).
  void reset() noexcept;

  // --- sampling hooks (cheap no-ops when disabled) ---
  void observe_data_lock(const char *site, std::uint64_t hold_ns) noexcept;
  void inc_check_update(bool acquired) noexcept;
  void observe_reload_ms(double ms) noexcept;
  void observe_capture_start_ms(double ms) noexcept;
  void observe_capture_stop_ms(double ms) noexcept;
  void observe_ui_lag_ms(double ms) noexcept;

  /// JSON object with all counters as plain numbers.
  std::string snapshot_json() const;

private:
  RuntimeMetrics() noexcept;
  RuntimeMetrics(const RuntimeMetrics &) = delete;
  RuntimeMetrics &operator=(const RuntimeMetrics &) = delete;

  struct Entry {
    std::atomic<std::uint64_t> count{0};
    std::atomic<std::uint64_t> total_ns{0};
    std::atomic<std::uint64_t> max_ns{0};
  };
  static void observe_ns(Entry &e, std::uint64_t ns) noexcept;

  // data_mutex hold sites (see TimedMutexLock sites):
  //   0 = data_feed_in, 1 = refresh, 2 = other (trigger / math rebuild)
  Entry _data_lock[3];
  std::atomic<std::uint64_t> _check_update_total{0};
  std::atomic<std::uint64_t> _check_update_skip{0};
  Entry _reload;
  Entry _capture_start;
  Entry _capture_stop;
  std::atomic<std::uint64_t> _ui_lag_count{0};
  std::atomic<std::uint64_t> _ui_lag_max_ns{0};
  std::atomic<std::uint64_t> _ui_lag_over_50ms{0};
  std::atomic<std::uint64_t> _ui_lag_over_100ms{0};
  std::atomic<bool> _enabled{false};
};

/// RAII timer for capture start/stop and reload (records ms on destruction).
class ScopedMetricTimer {
public:
  enum class Metric { Reload, CaptureStart, CaptureStop };
  explicit ScopedMetricTimer(Metric m) noexcept;
  ~ScopedMetricTimer();
  ScopedMetricTimer(const ScopedMetricTimer &) = delete;
  ScopedMetricTimer &operator=(const ScopedMetricTimer &) = delete;

private:
  Metric _m;
  bool _on;
  std::chrono::steady_clock::time_point _t0{};
};

/// Drop-in replacement for ds_lock_guard on data_mutex: identical locking
/// semantics, plus hold-time observation when metrics are enabled.
class TimedMutexLock {
public:
  TimedMutexLock(std::mutex &m, const char *site) noexcept;
  ~TimedMutexLock();
  TimedMutexLock(const TimedMutexLock &) = delete;
  TimedMutexLock &operator=(const TimedMutexLock &) = delete;

private:
  std::lock_guard<std::mutex> _lock;
  const char *_site;
  bool _on;
  std::chrono::steady_clock::time_point _t0{};
};

/// Install a main-thread heartbeat that records event-loop overshoot (lag).
/// Must be called from the main thread after QCoreApplication/QApplication
/// exists. No-op when metrics are disabled.
void start_ui_lag_probe(int interval_ms = 50);

} // namespace core
} // namespace pv

#endif // PXVIEW_CORE_RUNTIME_METRICS_H
