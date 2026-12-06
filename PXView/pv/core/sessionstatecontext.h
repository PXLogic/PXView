#ifndef PXVIEW_CORE_SESSIONSTATECONTEXT_H
#define PXVIEW_CORE_SESSIONSTATECONTEXT_H

#include <QDateTime>
#include <QString>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <shared_mutex>
#include <vector>

#include "pv/core/cursorregistry.h"
#include "pv/core/capturebuffers.h"  // 阶段6: 执行缓冲所有权对象(转发目标)
#include "pv/core/shared_state.h"
#include "pv/data/datasource.h"
#include "pv/data/document/sessiondata.h"
#include "pv/data/model/signalmodel.h"
#include "pv/data/triggerconfig.h"
#include "pv/session/deviceagent.h"
#include "pv/base/pxvdef.h"
#include "pv/core/isession_coordination.h"
#include "pv/core/isession_state.h"

namespace pv {

namespace data {
class LissajousModel;
class MathStack;
class SessionDocument;
class SpectrumStack;
class DecoderStack;
} // namespace data

namespace core {

class EventBus;
class CaptureManager;
class DecodeTaskManager;
class DataFeedParser;
class DocumentRegistry;
class FilterProcessor;

/**
 * SessionStateContext — shared session state holder for the Core layer.
 *
 * Introduced by modernize-core-layer-radical phase 1 to break the circular
 * dependency between SigSession and its 5 managers (CaptureManager /
 * DocumentRegistry / DecodeTaskManager / DataFeedParser / FilterProcessor).
 * Previously each manager held a `SigSession*` and reached into SigSession's
 * private fields via friend declarations (263 direct `_session->_xxx` access
 * sites). Now each manager holds a `SessionStateContext*` and uses accessor
 * methods, so SigSession no longer needs to friend the managers.
 *
 * Owns the shared mutable state (mutexes, signal models, device agent, view/
 * capture data, atomic flags, trigger config, etc.) and hosts the EventBus
 * dispatch helpers (data_updated / frame_began / etc.) that were previously
 * private methods on SigSession. Manager pointers are injected
 * post-construction so cross-manager helpers (decode_traces / attach_data_to_
 * signal / sync_trigger_to_libsigrok / clear_all_decode_task2) can be hosted
 * here too.
 *
 * Lifetime: owned by SigSession via unique_ptr. Raw manager back-pointers are
 * set by SigSession::init() after the managers are constructed, and remain
 * valid for the lifetime of the SessionStateContext (managers are destroyed
 * before _state in the SigSession destructor).
 *
 * Spec v2 Task 10: Implements ISessionCoordination to expose cross-manager
 * coordination methods via an interface, breaking the circular dependency
 * between SessionStateContext and its 5 managers.
 */
class SessionStateContext : public ISessionState {
public:
  /// Error status enum (migrated from SigSession::SESSION_ERROR_STATUS so
  /// SessionStateContext does not need to depend on SigSession). SigSession
  /// re-exports the values via using-declarations for backward compatibility.
  enum SESSION_ERROR_STATUS {
    No_err,
    Hw_err,
    Malloc_err,
    Test_timeout_err,
    Pkt_data_err,
    Data_overflow
  };

  SessionStateContext();
  ~SessionStateContext();

  SessionStateContext(const SessionStateContext &) = delete;
  SessionStateContext &operator=(const SessionStateContext &) = delete;

  // --- EventBus (injected by SigSession before manager construction) ---
  void set_event_bus(EventBus *bus) { _event_bus = bus; }
  EventBus *event_bus() { return _event_bus; }

  // --- Manager back-pointers (injected by SigSession after construction) ---
  // Manager setters (inject by SigSession after construction)
  void set_capture_manager(CaptureManager *m) { _capture_manager = m; }
  void set_decode_task_manager(DecodeTaskManager *m) {
    _decode_task_manager = m;
  }
  void set_data_feed_parser(DataFeedParser *m) { _data_feed_parser = m; }
  void set_document_registry(DocumentRegistry *m) { _document_registry = m; }
  void set_filter_processor(FilterProcessor *m) { _filter_processor = m; }

  // 数据模型重构步骤6：渲染文档（"当前画的是哪个文档"）。借用态下它与
  // active document（所有权）不同：采集数据仍落 active document，而模型/
  // 快照渲染跟随渲染文档。未设置（headless/API）时回退到活动文档。
  // 用 weak_ptr 存储：渲染文档可能随时随其属主 tab/借用解除而销毁（所有权
  // = 寿命），悬挂的裸指针曾导致 close_file→init_signals 读写已释放文档的
  // 堆损坏（c0000374）。weak 锁不住即视为"无渲染文档"，回退活动文档。
  void set_render_document(std::shared_ptr<data::SessionDocument> doc) {
    _render_document = std::move(doc);
  }
  data::SessionDocument *render_document() const {
    return _render_document.lock().get();
  }

  // capture_manager() / decode_task_manager() are ISessionCoordination overrides
  // (see Spec v3 Task 5 section below)
  DataFeedParser *data_feed_parser() { return _data_feed_parser; }
  DocumentRegistry *document_registry() { return _document_registry; }
  FilterProcessor *filter_processor() { return _filter_processor; }

  // --- Mutex accessors (mutex is non-movable, exposed by reference) ---
  std::mutex &data_mutex() { return *_data_mutex; }
  std::mutex &sampling_mutex() { return *_sampling_mutex; }

  // --- Business objects ---
  // signal_models() returns the live vector reference. Callers that access
  // it from non-UI threads (decode thread, save/export thread) MUST hold a
  // shared_lock on signal_models_mutex() for the duration of their access.
  // Writers (init_signals, reload) MUST hold a unique_lock.
  //
  // 数据模型重构步骤2：访问器转发到活动文档（每个 SessionDocument 拥有自己的
  // 模型列表）。不变量：全局活动列表 == 活动文档的列表。无活动文档时
  // （headless/API 无 tab 会话、tab 关闭窗口）回退到本地存储，保持既有语义
  // （空列表 → capturemanager 拒绝启动采集，与旧 stash 窗口行为一致）。
  // 活动文档由 DocumentRegistry 拥有（强引用），返回引用在调用期间有效。
  std::vector<std::shared_ptr<data::SignalModel>> &signal_models();
  // TS-2 fix: thread-safe snapshot — copies the vector under a shared_lock
  // so callers don't need to manually acquire the mutex. Safe from any
  // thread. Prefer this over signal_models() when you only need to iterate.
  std::vector<std::shared_ptr<data::SignalModel>> signal_models_snapshot();
  std::shared_mutex &signal_models_mutex();
  std::vector<std::shared_ptr<data::SpectrumStack>> &spectrum_stacks() {
    return _spectrum_stacks;
  }
  // Track B2: LissajousModel owned via unique_ptr
  data::LissajousModel *lissajous_model() const { return _lissajous_model.get(); }
  void set_lissajous_model(std::unique_ptr<data::LissajousModel> m);
  const std::shared_ptr<data::MathStack> &math_stack() const {
    return _math_stack;
  }
  void set_math_stack(std::shared_ptr<data::MathStack> m) {
    _math_stack = std::move(m);
  }

  // --- Time (getters only; setters are ISessionCoordination overrides) ---
  QDateTime session_time() const { return _session_time; }
  QDateTime trig_time() const { return _trig_time; }

  // --- Bool state (getters only; setters are ISessionCoordination overrides) ---
  // Track A5: cross-thread bool flags use std::atomic<bool>
  bool is_triged() const { return _is_triged.load(); }
  bool trigger_flag() const { return _trigger_flag.load(); }
  bool hw_replied() const { return _hw_replied.load(); }
  void set_bClose(bool v) { _bClose.store(v); }
  bool is_saving() const { return _is_saving.load(); }
  void set_saving(bool v) { _is_saving.store(v); }

  // --- Numeric state ---
  int trigger_ch() const { return _trigger_ch; }
  void set_trigger_ch(int v) override { _trigger_ch = static_cast<uint8_t>(v); }
  SESSION_ERROR_STATUS error() const { return _error; }
  void set_error(int e) override { _error = static_cast<SESSION_ERROR_STATUS>(e); }
  uint64_t error_pattern() const { return _error_pattern; }
  void set_error_pattern(uint64_t v) { _error_pattern = v; }
  uint64_t save_start() const { return _save_start; }
  void set_save_start(uint64_t v) { _save_start = v; }
  uint64_t save_end() const { return _save_end; }
  void set_save_end(uint64_t v) { _save_end = v; }
  int map_zoom() const { return _map_zoom; }
  void set_map_zoom(int v) { _map_zoom = v; }

  // --- Atomic state (is_working getter only; setter is ISessionCoordination override) ---
  bool is_working() const { return _is_working.load(); }
  int device_status() const { return _device_status.load(); }
  void set_device_status(int v) { _device_status.store(v); }

  // --- 边采集边解码（见 ISessionState 的注释）---
  bool stream_decode_launched() const override {
    return _stream_decode_launched.load();
  }
  void set_stream_decode_launched(bool v) override {
    _stream_decode_launched.store(v);
  }

  // --- Device ---
  DeviceAgent &device_agent() { return _device_agent; }

  // --- Data buffers ---
  // Session-Centric 阶段6：缓冲所有权已迁至 CaptureBuffers（执行层对象，
  // SigSession 构造早期创建并 attach；CaptureManager 为执行层所有者）。
  // 本类仅作同名转发——几十处 _state->view_data() 调用面零改动。
  // Thread-safety P1: atomic<SessionData*> store/load 语义保留在
  // CaptureBuffers 内。
  void attach_buffers(CaptureBuffers *b) { _buffers = b; }
  SessionData *view_data() { return _buffers->view_data(); }
  void set_view_data(SessionData *d) { _buffers->set_view_data(d); }
  SessionData *capture_data() { return _buffers->capture_data(); }
  // Track B1: _data_list owns SessionData via unique_ptr（现属 CaptureBuffers）
  std::vector<std::unique_ptr<SessionData>> &data_list() { return _buffers->data_list(); }
  bool is_single_buffer() const { return _buffers->is_single_buffer(); }

  // --- Trigger config ---
  // Thread-safety P2: set_trigger_config() is protected by
  // _trigger_config_mutex. trigger_config() returns const ref for
  // interface compatibility (ISessionState / ISignalSource) and is
  // main-thread-only — all mutation paths now dispatch to main thread
  // via run_void_on_main_thread (P0 fix).
  const data::TriggerConfig &trigger_config() const { return _trigger_config; }
  void set_trigger_config(const data::TriggerConfig &c) {
      std::lock_guard<std::mutex> lk(_trigger_config_mutex);
      _trigger_config = c;
  }

  // --- Cursor registry (Task C2: cursor position state lives in Core so
  //     headless MCP clients can enumerate/mutate cursors without a View).
  //     View-layer view::Cursor objects are pure rendering objects that
  //     read/write their position through this registry via the DataSource
  //     interface (SigSession::get_cursors / add_cursor / remove_cursor /
  //     set_cursor_position). ---
  CursorRegistry &cursor_registry() { return _cursor_registry; }
  const CursorRegistry &cursor_registry() const { return _cursor_registry; }

  // --- EventBus dispatch helpers (migrated from SigSession private methods)---
  // Spec v3 Task 5: notification methods are now ISessionCoordination overrides
  void data_updated() override;
  void set_receive_data_len(uint64_t len) override;
  void receive_header() override;
  void cur_snap_samplerate_changed();
  void frame_began() override;
  void frame_ended();

  // --- CollectEnd delivery guard ------------------------------------------
  // CollectEnd is the ONLY event that resets the View's "running" UI state
  // (MainWindow::on_frame_ended -> side_bar()->setItemRunning(false)).
  // It is normally emitted from the SR_DF_END path (RevEndPacket for LOGIC,
  // DataFeedParser's else branch for DSO/ANALOG) or from the manual-stop path.
  // But a capture that produces NO data packets at all (e.g. an input-module
  // device whose sr_session_run() returns immediately) never reaches SR_DF_END,
  // so CollectEnd is never emitted and the UI stays stuck on "Stop" forever.
  //
  // arm_frame_end_pending() is called when a capture starts; frame_ended()
  // clears it. If the auto-stop handler finds it still armed, the capture
  // ended without SR_DF_END and must synthesize CollectEnd itself.
  void arm_frame_end_pending() override { _frame_end_pending.store(true); }
  bool consume_frame_end_pending() override {
    return _frame_end_pending.exchange(false);
  }

  void update_capture() override;
  void repeat_hold(int percent);
  void receive_trigger(uint64_t trigger_pos) override;
  void show_wait_trigger();
  void signals_changed() override;
  void session_error() override;
  void delay_prop_msg(QString strMsg);

  // --- Cross-manager helpers (migrated from SigSession) ---
  std::vector<std::shared_ptr<data::DecoderStack>> &
  decode_traces(data::SessionDocument *doc = nullptr);
  std::vector<std::shared_ptr<data::DecoderStack>> &
  get_decoder_stacks(data::SessionDocument *doc = nullptr);
  std::shared_ptr<data::DecoderStack>
  get_decoder_trace(int index, data::SessionDocument *doc = nullptr);
  int get_trace_index_by_key_handel(void *handel,
                                    data::SessionDocument *doc = nullptr);
  // --- State mutation overrides (Spec v3 Task 5) ---
  void set_trigger_flag(bool v) override { _trigger_flag.store(v); }
  void set_hw_replied(bool v) override { _hw_replied.store(v); }
  void set_capture_data(SessionData *d) override { _buffers->set_capture_data(d); }
  void set_session_time(QDateTime t) override { _session_time = t; }
  void set_is_working(bool v) override { _is_working.store(v); }
  void set_is_triged(bool v) override { _is_triged.store(v); }
  void set_trig_time(QDateTime t) override { _trig_time = t; }
  bool bClose() const override { return _bClose.load(); }

  // --- ISessionCoordination overrides (Spec v2 Task 10) ---
  void clear_all_decode_task2() override;
  void add_decode_task(std::shared_ptr<data::DecoderStack> stack) override;
  void attach_data_to_signal(SessionData *data) override;
  // 采样数据被就地改写后的"重新解码"命令。见 ISessionCoordination 的说明：
  // 由 FilterProcessor 在广播通知之前显式调用。解码任务生命周期(停→清注解→
  // bump→启)的单一实现，SigSession::restart_decoders() 复用它。
  void restart_decode_tasks() override;
  // Core→libsigrok 触发配置唯一同步点。
  // disable_trigger=true 时（instant 模式）清除 session 上的 sr_trigger，
  // 让所有 driver（demo/pxlogic/fx2lafw）都不等待触发，立即采集数据。
  // 这是统一入口，避免在每个 driver 内部单独判断 instant 标志。
  void sync_trigger_to_libsigrok(bool disable_trigger = false) override;
  void clear_glitch_filter_state_for_capture() override;
  uint16_t get_ch_num(int type) override;
  uint64_t cur_samplelimits() override;
  uint64_t cur_snap_samplerate() override;
  void set_cur_snap_samplerate(uint64_t samplerate) override;
  void set_cur_samplelimits(uint64_t samplelimits) override;

  // --- Plan B Phase 4: atomic state snapshot ---
  // Returns a consistent snapshot of the capture-related state. All fields
  // are read from atomics, so the snapshot is thread-safe (pull 模型：调用方
  // 主动取一次快照，而不是订阅状态变更事件）。
  struct CaptureStateSnapshot {
    bool is_working;
    int device_status;      // ST_INIT / ST_RUNNING / ST_STOPPED
    bool is_copy_in_progress;
  };
  CaptureStateSnapshot get_capture_state_snapshot() const;

  // --- Decode-stack handle id generator (kept on state for centralized
  // access by both SigSession::add_decoder and DecodeTaskManager) ---
  uint64_t next_decoder_handle_id() { return _next_decoder_handle_id.fetch_add(1); }

  // --- Phase 3: capture-complete sync wait (via SharedState, bypasses Qt event queue) ---
  // Called by the worker thread (DeviceSessionStopped) when sr_session_run()
  // returns. Sets _is_working=false and signals the SharedState so that
  // wait_for_capture_complete() (called on the main thread by the API /
  // RPC layer) is woken immediately, without depending on the Qt event queue.
  //
  // 落地方式：置 _is_working=false 后调用 SharedState::set_result()
  // （mutex 置位 + cv.notify_all()）。
  void notify_capture_complete() {
    _is_working.store(false, std::memory_order_release);
    _capture_complete_state.set_result();
  }
  // Called by the main thread (SessionService::wait_capture_complete) to
  // block until _is_working becomes false or timeout. Does NOT use
  // QEventLoop::exec() — the wakeup comes directly from the worker thread's
  // notify_capture_complete() via SharedState.
  //
  // 落地方式：先无锁快路径查 _is_working，已经在跑完态就直接返回；否则交给
  // SharedState::wait(timeout_ms)，内部是 cv.wait_for + _ready 谓词，
  // 带超时且能区分超时与完成。
  bool wait_for_capture_complete(uint64_t timeout_ms) {
    // Fast path: already complete
    if (!_is_working.load(std::memory_order_acquire))
      return true;
    return _capture_complete_state.wait(timeout_ms);
  }

  // --- Phase 3: decode-complete sync wait (via SharedState) ---
  // Called by the decode thread (DecodeTaskManager) when all decoders
  // finish. Signals the SharedState so that wait_for_decode_complete()
  // (called on the main thread by the API / RPC layer) is woken.
  void notify_decode_complete() {
    _decode_complete_state.set_result();
  }
  // Called by the main thread to block until decode finishes or timeout.
  bool wait_for_decode_complete(uint64_t timeout_ms) {
    return _decode_complete_state.wait(timeout_ms);
  }
  // Reset decode state before starting a new decode cycle.
  void reset_decode_complete() {
    _decode_complete_state.reset();
  }

  // --- Phase 3: reset capture state before starting a new capture ---
  void reset_capture_complete() {
    // 先丢弃上一轮遗留的 set_result()，再把 _is_working 置回 true：
    // 反过来会让 wait_for_capture_complete() 的快路径读到过期的“已完成”。
    _capture_complete_state.reset();
    _is_working.store(true, std::memory_order_release);
  }

private:
  EventBus *_event_bus = nullptr;
  CaptureManager *_capture_manager = nullptr;
  DecodeTaskManager *_decode_task_manager = nullptr;
  DataFeedParser *_data_feed_parser = nullptr;
  DocumentRegistry *_document_registry = nullptr;
  FilterProcessor *_filter_processor = nullptr;

  // 数据模型重构步骤2：signal_models 访问器的活动文档解析。registry 未注入
  // 或无活动文档时返回 nullptr（调用方回退到本地存储）。
  data::SessionDocument *active_document_models() const;

  // mutexes wrapped in unique_ptr (mutex is non-movable)
  std::unique_ptr<std::mutex> _sampling_mutex;
  std::unique_ptr<std::mutex> _data_mutex;

  // 数据模型重构步骤2：无活动文档时的回退存储（headless/API 无 tab 会话、
  // tab 关闭窗口）。GUI 会话中模型实际存放于活动文档，此字段通常为空。
  std::vector<std::shared_ptr<data::SignalModel>> _signal_models;
  std::shared_mutex _signal_models_mutex;
  // 数据模型重构步骤6：渲染文档（弱引用，随属主/借用自动失效）。
  std::weak_ptr<data::SessionDocument> _render_document;
  std::vector<std::shared_ptr<data::SpectrumStack>> _spectrum_stacks;
  // Track B2: LissajousModel owned via unique_ptr
  std::unique_ptr<data::LissajousModel> _lissajous_model;
  std::shared_ptr<data::MathStack> _math_stack = nullptr;

  QDateTime _session_time, _trig_time;

  // Track A5: cross-thread bool flags use std::atomic<bool>
  std::atomic<bool> _is_triged{false};
  std::atomic<bool> _trigger_flag{false};
  std::atomic<bool> _hw_replied{false};
  std::atomic<bool> _bClose{false};
  std::atomic<bool> _is_saving{false};
  // See the CollectEnd delivery guard comment above frame_ended().
  std::atomic<bool> _frame_end_pending{false};

  uint8_t _trigger_ch = 0;
  // 跨线程标量（MCP handler 验证的产物）：_error / _error_pattern 由数据馈送线程
  // （DataFeedParser 的 OOM 路径 set_error(Malloc_err) + session_error()）与主线程
  // 写入，被 GUI（错误提示）与 MCP worker（session->get_error_state）读取；
  // _save_start / _save_end 由 MCP worker（set_save_range）、GUI 光标保存与
  // save_file（worker）读写。按本文件既定约定（见上方 Track A5）统一改 atomic，
  // 消除"数据馈送线程写 + worker 读"的 data race。
  std::atomic<SESSION_ERROR_STATUS> _error{No_err};
  std::atomic<uint64_t> _error_pattern{0};
  std::atomic<uint64_t> _save_start{0};
  std::atomic<uint64_t> _save_end{0};
  int _map_zoom = 0;

  std::atomic<bool> _is_working{false};
  // 本次采集是否已在启动点下发过流式解码任务（见 stream_decode_launched()）。
  std::atomic<bool> _stream_decode_launched{false};
  std::atomic<int> _device_status{0}; // ST_INIT = 0
  std::atomic<uint64_t> _next_decoder_handle_id{1};

  DeviceAgent _device_agent;

  // 阶段6：缓冲所有权在 CaptureBuffers（SigSession 注入），此处仅指针。
  CaptureBuffers *_buffers = nullptr;

  data::TriggerConfig _trigger_config;
  mutable std::mutex _trigger_config_mutex;

  // Task C2: cursor position state mirror. Owned by the state context so
  // both SigSession (Core) and the View layer (via DataSource) share one
  // source of truth. Position-indexed (see CursorRegistry docs).
  CursorRegistry _cursor_registry;

  // --- Phase 3: SharedState instances for sync waits ---
  // Replaces Phase 1's inline mutex + cv with the reusable SharedState
  // primitive (pv/core/shared_state.h): mutex + condition_variable +
  // 两个 atomic<bool>（ready / broken），唤醒走 cv.notify_all()。
  //
  // _capture_complete_state: signaled by notify_capture_complete() on the
  //   worker thread, waited on by wait_for_capture_complete() on the main
  //   thread. Predicate: _is_working == false.
  //
  // _decode_complete_state: signaled by notify_decode_complete() on the
  //   decode thread, waited on by wait_for_decode_complete() on the main
  //   thread.
  SharedState _capture_complete_state;
  SharedState _decode_complete_state;
};

} // namespace core
} // namespace pv

#endif // PXVIEW_CORE_SESSIONSTATECONTEXT_H
