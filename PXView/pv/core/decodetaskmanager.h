#ifndef PXVIEW_CORE_DECODETASKMANAGER_H
#define PXVIEW_CORE_DECODETASKMANAGER_H

#include <memory>
#include <mutex>
#include <vector>

#include "pv/core/thread_pool.h"
#include "pv/data/document/sessiondata.h"
#include "pv/core/isession_coordination.h"
#include "pv/core/isession_state.h"

namespace pv {

namespace data {
class DecoderStack;
class SessionDocument;
} // namespace data

namespace core {

class EventBus;
class SessionStateContext;

/**
 * DecodeTaskManager — owns the decode thread pool (_decode_threads) and the
 * list of in-flight decode tasks (_running_tasks). Extracted from SigSession
 * (SubTask 10.3) as a mechanical refactoring: no behavior change.
 *
 * Holds an injected EventBus* (for broadcast<T>) and a SessionStateContext*
 * (for accessing signal_models / view_data / document_registry /
 * decode_traces() / signals_changed() etc.). modernize-core-layer-radical
 * phase 1 replaced the previous SigSession* + friend-declaration coupling.
 */
class DecodeTaskManager {
public:
  DecodeTaskManager(EventBus *bus, ISessionState *state, ISessionCoordination *coord);
  ~DecodeTaskManager();

  void add_decode_task(std::shared_ptr<data::DecoderStack> stack);
  void decode_single_task(std::shared_ptr<data::DecoderStack> task);
  void remove_decode_task(std::shared_ptr<data::DecoderStack> stack);
  void clear_all_decode_task(int &runningDex);
  void clear_all_decode_task2();
  void start_all_decode_tasks();
  void attach_data_to_signal(SessionData *data);
  void rst_decoder(int index, data::SessionDocument *doc = nullptr);
  void rst_decoder_by_key_handel(void *handel,
                                 data::SessionDocument *doc = nullptr);

  /// Used by feed_in_logic to check if any decode task is in flight.
  /// Thread-safe: locks _running_tasks_mutex for a consistent read.
  bool has_running_tasks() const {
      std::lock_guard<std::mutex> lock(_running_tasks_mutex);
      return !_running_tasks.empty();
  }

  /// P0-1 fix: Notify all running decoder stacks that new data is available.
  /// Called by DataFeedParser::feed_in_logic after new logic data arrives,
  /// so the decode thread's condition variable wait wakes immediately
  /// instead of waiting for the 1-second timeout.
  void notify_data_ready() {
      std::lock_guard<std::mutex> lock(_running_tasks_mutex);
      for (auto &task : _running_tasks) {
          if (task) task->notify_data_ready();
      }
  }

  /// Used by remove_decoder to check if a specific stack is still being
  /// processed by a decode thread. Locks the mutex for a consistent read.
  bool is_task_running(std::shared_ptr<data::DecoderStack> stack);

  /// Block (with a timeout) until the given stack's decode worker has
  /// actually finished (i.e. has been removed from _running_tasks). Used by
  /// rst_decoder() before clear()/init() so the worker thread can no longer
  /// be inside decode_data() touching _snapshot when it is released.
  /// Returns true if the worker finished within the timeout window;
  /// false on timeout (the stack must NOT be cleared in that case).
  bool wait_for_task_finished(std::shared_ptr<data::DecoderStack> stack);

  /// Stop all decode threads. Called from SigSession::Close().
  void stop();

  /// Plan B Phase 3: access the shared thread pool for decode tasks.
  /// The pool starts with 2 threads and grows dynamically via grow()
  /// to match the number of concurrent decode tasks, restoring the
  /// pre-Plan-B one-thread-per-decoder parallelism.
  ThreadPool &decode_pool() { return _decode_pool; }

private:
  EventBus *_event_bus;
  ISessionState *_state;
  ISessionCoordination *_coord;

  mutable std::mutex _running_tasks_mutex;
  // Plan B Phase 3: replace std::vector<std::thread> with ThreadPool.
  // The old _decode_threads vector + manual join is now handled by
  // ThreadPool's destructor (shutdown + join).
  std::vector<std::shared_ptr<data::DecoderStack>> _running_tasks;
  // INVARIANT: tasks submitted via add_decode_task() capture the raw 'this'
  // pointer. This is safe only because ~DecodeTaskManager runs stop()
  // first — ThreadPool::shutdown() joins every worker BEFORE any member
  // (including _state/_event_bus) is destroyed. Any refactor that reorders
  // member destruction or bypasses stop() MUST preserve this
  // join-before-destroy ordering. (Also documented at the submit site.)
  ThreadPool _decode_pool{2, "pxv-decode"};
};

} // namespace core
} // namespace pv

#endif // PXVIEW_CORE_DECODETASKMANAGER_H
