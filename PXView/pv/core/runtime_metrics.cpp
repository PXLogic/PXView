// PXView P0 baseline metrics — implementation. See runtime_metrics.h.

#include "pv/core/runtime_metrics.h"

#include <QTimer>

#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <utility>

namespace pv {
namespace core {

namespace {

inline std::uint64_t atomic_max_u64(std::atomic<std::uint64_t> &a,
                                    std::uint64_t v) noexcept {
  std::uint64_t cur = a.load(std::memory_order_relaxed);
  while (v > cur &&
         !a.compare_exchange_weak(cur, v, std::memory_order_relaxed,
                                  std::memory_order_relaxed)) {
  }
  return cur > v ? cur : v;
}

inline double ns_to_ms(std::uint64_t ns) noexcept {
  return static_cast<double>(ns) / 1e6;
}

} // namespace

RuntimeMetrics &RuntimeMetrics::instance() {
  static RuntimeMetrics inst;
  return inst;
}

RuntimeMetrics::RuntimeMetrics() noexcept {
  const char *env = std::getenv("PXVIEW_METRICS");
  const bool on = (env != nullptr && env[0] != '\0' && std::strcmp(env, "0") != 0);
  _enabled.store(on, std::memory_order_relaxed);
}

bool RuntimeMetrics::enabled() noexcept {
  return instance()._enabled.load(std::memory_order_relaxed);
}

void RuntimeMetrics::set_enabled(bool on) noexcept {
  _enabled.store(on, std::memory_order_relaxed);
}

void RuntimeMetrics::reset() noexcept {
  for (auto &e : _data_lock) {
    e.count.store(0, std::memory_order_relaxed);
    e.total_ns.store(0, std::memory_order_relaxed);
    e.max_ns.store(0, std::memory_order_relaxed);
  }
  _check_update_total.store(0, std::memory_order_relaxed);
  _check_update_skip.store(0, std::memory_order_relaxed);
  for (Entry *e : {&_reload, &_capture_start, &_capture_stop}) {
    e->count.store(0, std::memory_order_relaxed);
    e->total_ns.store(0, std::memory_order_relaxed);
    e->max_ns.store(0, std::memory_order_relaxed);
  }
  _ui_lag_count.store(0, std::memory_order_relaxed);
  _ui_lag_max_ns.store(0, std::memory_order_relaxed);
  _ui_lag_over_50ms.store(0, std::memory_order_relaxed);
  _ui_lag_over_100ms.store(0, std::memory_order_relaxed);
}

void RuntimeMetrics::observe_ns(Entry &e, std::uint64_t ns) noexcept {
  e.count.fetch_add(1, std::memory_order_relaxed);
  e.total_ns.fetch_add(ns, std::memory_order_relaxed);
  atomic_max_u64(e.max_ns, ns);
}

void RuntimeMetrics::observe_data_lock(const char *site,
                                       std::uint64_t hold_ns) noexcept {
  if (!enabled())
    return;
  int idx = 2;
  if (site != nullptr) {
    if (std::strcmp(site, "feed") == 0)
      idx = 0;
    else if (std::strcmp(site, "refresh") == 0)
      idx = 1;
  }
  observe_ns(_data_lock[idx], hold_ns);
}

void RuntimeMetrics::inc_check_update(bool acquired) noexcept {
  if (!enabled())
    return;
  _check_update_total.fetch_add(1, std::memory_order_relaxed);
  if (!acquired)
    _check_update_skip.fetch_add(1, std::memory_order_relaxed);
}

void RuntimeMetrics::observe_reload_ms(double ms) noexcept {
  if (!enabled())
    return;
  std::uint64_t ns = ms > 0 ? static_cast<std::uint64_t>(ms * 1e6) : 0;
  observe_ns(_reload, ns);
}

void RuntimeMetrics::observe_capture_start_ms(double ms) noexcept {
  if (!enabled())
    return;
  std::uint64_t ns = ms > 0 ? static_cast<std::uint64_t>(ms * 1e6) : 0;
  observe_ns(_capture_start, ns);
}

void RuntimeMetrics::observe_capture_stop_ms(double ms) noexcept {
  if (!enabled())
    return;
  std::uint64_t ns = ms > 0 ? static_cast<std::uint64_t>(ms * 1e6) : 0;
  observe_ns(_capture_stop, ns);
}

void RuntimeMetrics::observe_ui_lag_ms(double ms) noexcept {
  if (!enabled())
    return;
  std::uint64_t ns = ms > 0 ? static_cast<std::uint64_t>(ms * 1e6) : 0;
  _ui_lag_count.fetch_add(1, std::memory_order_relaxed);
  atomic_max_u64(_ui_lag_max_ns, ns);
  if (ms > 50.0)
    _ui_lag_over_50ms.fetch_add(1, std::memory_order_relaxed);
  if (ms > 100.0)
    _ui_lag_over_100ms.fetch_add(1, std::memory_order_relaxed);
}

std::string RuntimeMetrics::snapshot_json() const {
  auto entry_json = [](const char *name, const Entry &e) {
    const std::uint64_t c = e.count.load(std::memory_order_relaxed);
    const std::uint64_t total = e.total_ns.load(std::memory_order_relaxed);
    const std::uint64_t max = e.max_ns.load(std::memory_order_relaxed);
    std::ostringstream os;
    os << "\"" << name << "\":{"
       << "\"count\":" << c
       << ",\"total_ms\":" << ns_to_ms(total)
       << ",\"avg_ms\":" << (c ? ns_to_ms(total / c) : 0.0)
       << ",\"max_ms\":" << ns_to_ms(max) << "}";
    return os.str();
  };

  const std::uint64_t cu_total =
      _check_update_total.load(std::memory_order_relaxed);
  const std::uint64_t cu_skip =
      _check_update_skip.load(std::memory_order_relaxed);

  std::ostringstream os;
  os << "{";
  os << entry_json("data_lock_feed", _data_lock[0]) << ",";
  os << entry_json("data_lock_refresh", _data_lock[1]) << ",";
  os << entry_json("data_lock_other", _data_lock[2]) << ",";
  os << "\"check_update\":{\"total\":" << cu_total
     << ",\"skipped\":" << cu_skip << "},";
  os << entry_json("reload", _reload) << ",";
  os << entry_json("capture_start", _capture_start) << ",";
  os << entry_json("capture_stop", _capture_stop) << ",";
  os << "\"ui_lag\":{"
     << "\"samples\":" << _ui_lag_count.load(std::memory_order_relaxed)
     << ",\"max_ms\":" << ns_to_ms(_ui_lag_max_ns.load(std::memory_order_relaxed))
     << ",\"over_50ms\":" << _ui_lag_over_50ms.load(std::memory_order_relaxed)
     << ",\"over_100ms\":" << _ui_lag_over_100ms.load(std::memory_order_relaxed)
     << "}";
  os << "}";
  return os.str();
}

// ---------------------------------------------------------------------------
// RAII helpers
// ---------------------------------------------------------------------------

ScopedMetricTimer::ScopedMetricTimer(Metric m) noexcept
    : _m(m), _on(RuntimeMetrics::enabled()) {
  if (_on)
    _t0 = std::chrono::steady_clock::now();
}

ScopedMetricTimer::~ScopedMetricTimer() {
  if (!_on)
    return;
  const double ms =
      std::chrono::duration<double, std::milli>(
          std::chrono::steady_clock::now() - _t0)
          .count();
  auto &rm = RuntimeMetrics::instance();
  switch (_m) {
  case Metric::Reload:
    rm.observe_reload_ms(ms);
    break;
  case Metric::CaptureStart:
    rm.observe_capture_start_ms(ms);
    break;
  case Metric::CaptureStop:
    rm.observe_capture_stop_ms(ms);
    break;
  }
}

TimedMutexLock::TimedMutexLock(std::mutex &m, const char *site) noexcept
    : _lock(m), _site(site), _on(RuntimeMetrics::enabled()) {
  // _lock already owns the mutex here (member init order), so the measured
  // span is hold time, excluding wait time.
  if (_on)
    _t0 = std::chrono::steady_clock::now();
}

TimedMutexLock::~TimedMutexLock() {
  if (!_on)
    return;
  const auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now() - _t0)
                      .count();
  RuntimeMetrics::instance().observe_data_lock(
      _site, ns > 0 ? static_cast<std::uint64_t>(ns) : 0);
}

// ---------------------------------------------------------------------------
// UI event-loop lag probe
// ---------------------------------------------------------------------------

void start_ui_lag_probe(int interval_ms) {
  if (!RuntimeMetrics::enabled())
    return;
  if (interval_ms < 5)
    interval_ms = 5;

  // Heap-allocated without a parent: lives for the process lifetime, owned by
  // the main thread's event loop it was started on.
  auto *timer = new QTimer();
  timer->setTimerType(Qt::PreciseTimer);
  // first_fire: the probe is installed before the event loop starts, so the
  // first tick fires only once a.exec() begins. That gap includes process
  // startup, not a stall — use it to seed the timestamp, don't record it.
  auto state = std::make_shared<std::pair<std::chrono::steady_clock::time_point, bool>>(
      std::chrono::steady_clock::now(), true);
  QObject::connect(timer, &QTimer::timeout, [state, interval_ms]() {
    const auto now = std::chrono::steady_clock::now();
    if (state->second) {
      state->second = false;
      state->first = now;
      return;
    }
    const double elapsed =
        std::chrono::duration<double, std::milli>(now - state->first).count();
    state->first = now;
    double lag = elapsed - static_cast<double>(interval_ms);
    if (lag < 0.0)
      lag = 0.0;
    RuntimeMetrics::instance().observe_ui_lag_ms(lag);
  });
  timer->start(interval_ms);
}

} // namespace core
} // namespace pv
