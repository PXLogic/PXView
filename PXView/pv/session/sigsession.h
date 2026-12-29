/*
 * This file is part of the PXView project.
 * PXView is based on DSView.
 * PXView is based on PulseView.
 *
 * Copyright (C) 2012 Joel Holdsworth <joel@airwebreathe.org.uk>
 * Copyright (C) 2013 DreamSourceLab <support@dreamsourcelab.com>
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301 USA
 */

#ifndef PXVIEW_PV_SIGSESSION_H
#define PXVIEW_PV_SIGSESSION_H

#include <QDateTime>
#include <QTimer>
#include <QString>
#include <QJsonArray>
#include <QVariantMap>
#include <atomic>
#include <future>
#include <list>
#include <map>
#include <memory>
#include <functional>
#include <mutex>
#include <shared_mutex>
#include <cstdint>
#include <string>
#include <vector>
// Forward-declared snapshot types — full includes only needed in .cpp.
// This eliminates 3 heavy header chains (analogsnapshot.h → snapshot.h →
// <mutex>; dsosnapshot.h → snapshot.h; logicsnapshot.h → mmap_allocator.h
// → <atomic>,<thread>,<QString>) from 59 downstream includers.
namespace data { class AnalogSnapshot; class DsoSnapshot; class LogicSnapshot; }
#include "pv/data/datasource.h"
#include "pv/data/isession_host.h"
#include "pv/data/isignal_model_source.h"
#include "pv/data/decoderanalogdata.h"
#include "pv/data/stack/mathstack.h"
#include "pv/data/document/sessiondata.h"
#include "pv/data/model/signalmodel.h"
#include "pv/data/triggerconfig.h"
#include "pv/session/deviceagent.h"
#include "pv/base/pxvdef.h"
#include "pv/base/eventobject.h"
#include "pv/interface/icallbacks.h"
#include "pv/interface/events.h"
#include "pv/core/devicerescangate.h"
#include "pv/core/eventbus.h"
#include "pv/core/capturemanager.h"
#include "pv/core/captureengine.h"
#include "pv/core/sessionstatecontext.h"
#include <libsigrok/libsigrok.h>

struct srd_decoder;
struct srd_channel;
class DecoderStatus;
using ds_lock_guard = std::lock_guard<std::mutex>;

// Forward declarations for upstream libsigrok types (now the sole libsigrok).
struct sr_context;

namespace pv {
namespace data {
class SignalData; class Snapshot; class LissajousModel; class SessionDocument;
class DecoderStack; class SpectrumStack;
namespace decode { class Decoder; }
} // namespace data
namespace core {
class FilterProcessor; class DecodeTaskManager; class DataFeedParser;
class DocumentRegistry; class CaptureManager;
} // namespace core

using namespace pv::data;

/**
 * SigSession — now a thin facade over SessionStateContext + 5 managers.
 *
 * modernize-core-layer-radical phase 1 broke the circular dependency between
 * SigSession and its 5 managers (CaptureManager / DocumentRegistry /
 * DecodeTaskManager / DataFeedParser / FilterProcessor). The managers
 * previously held a `SigSession*` and reached into SigSession's private
 * fields via friend declarations (263 direct `_session->_xxx` access sites).
 * Now the managers hold a `SessionStateContext*` and use accessor methods,
 * so SigSession no longer needs to friend the managers.
 *
 * SigSession retains ownership of: the EventBus (unique_ptr), the 5 manager
 * unique_ptrs, the SessionStateContext unique_ptr, the DeviceEventObject,
 * the IDecoderPannel pointer, the static _empty_decoder_stacks, and the
 * libsigrok opaque context (_srstd_ctx). All shared mutable state
 * (mutexes, signal models, device agent, view/capture data, atomic flags,
 * trigger config, etc.) lives on SessionStateContext and is accessed via
 * `_state->xxx()` accessors.
 *
 * Public API signatures are unchanged for backward compatibility with the
 * View/API layers. Inline method bodies that previously touched private
 * fields now forward to `_state->xxx()` accessors.
 *
 * ── Session-Centric 阶段10：收缩路线图（基于公共 API 消费面统计）──────────
 * 现状：110 个 public 方法 / 77 个消费文件；headless 依赖已收敛于
 * pv/api/session_service.cpp + app_service.cpp 两文件（MCP 层持
 * ISessionService*，不直呼 SigSession）；View 层已走 DataSource 五合一
 * 接口（签名不可动）。
 * 已完成批次：死代码清理（repeat_analog_display_trigger_enabled_for_ui、
 * update_lang_text 空门面）、仅内部使用方法收敛 private
 * （save_current_device_handle 等）、磁盘缓存 6 查询合并为
 * disk_cache_stats() 快照。
 * 已核实**保留**（阶段13-B/C 评估结论，勿重复调研）：候选下沉的
 * promote_capture_to_view（headless 双缓冲交换编排）、
 * force_release_capture_state（事件守卫紧急兜底）、have_decoded_result
 * （解码栈聚合）、restart_decoders/copy_data_to_document（stop+copy+
 * restart 编排）、on_load_config_end 等均有真实编排语义而非纯转发——
 * （注：restart_decoders() 已删除：全仓零调用者，其 stop/clear/
 * bump/start 已单点收敛到 SessionStateContext::restart_decode_tasks()；
 * copy_data_to_document 仍在用。）
 * 阶段12（事件 session_id 寻址）评估：单设备约束下所有事件语义即全局，
 * CurrentDeviceChanged 已携带 reason/handle（阶段1 起消费方据此过滤）；
 * 最小可行形态已成立，全量寻址待多设备同采启用时随 DeviceProxy 一起做。
 * 剩余批次原则（后续轮次执行，勿在本类内继续堆编排逻辑）：
 *   1) 不可动：DataSource/ISessionHost/ISessionCoordination 接口 override
 *      与被 session_service/app_service 调用的方法（headless 签名兼容）；
 *   2) 仅 1-2 个消费方的纯转发门面 → 逐步让消费方直呼管理器（如
 *      restart_decoders/copy_data_to_document 的 event_dispatcher 调用
 *      可改为经 CaptureManager/DocumentRegistry），然后本类删除转发；
 *      ——注：restart_decoders 已完成上一步（已删除，见上），
 *      剩 copy_data_to_document 待办。
 *   3) 编排逻辑（set_device/set_file/close_file/hotplug）已属设备编排，
 *      待阶段4 DeviceProxy 引入（多设备同采启用时）再评估归属；
 *   4) 终态：SigSession = SessionManager 登记表 + 管理器聚合 +
 *      DataSource 兼容壳（对齐 DataService/RapidDataStore 查表角色）。
 * ──────────────────────────────────────────────────────────────────────
 */
// 阶段13：磁盘缓存状态快照（见 SigSession::disk_cache_stats）。
struct DiskCacheStats {
  uint64_t memory_bytes = 0;      // 已采集逻辑字节数（样本数/8）
  uint64_t disk_bytes = 0;        // mmap 分配器当前文件大小
  bool disk_cache_active = false; // 磁盘缓存是否启用
  double write_speed_mbps = 0.0;  // 异步写盘速度
  size_t write_queue_depth = 0;   // 写队列深度
  bool disk_full = false;         // 磁盘写满
};

class SigSession : public IDeviceAgentCallback,
                   public pv::data::DataSource,
                   public pv::data::ISessionHost,
                   public pv::data::ISignalModelSource {
private:
  static constexpr float Oversampling = 2.0f;
  SigSession(SigSession &o);
public:
  // Timer cadence constants — re-exported from CaptureManager for backward
  // compatibility with View-layer callers (e.g. viewport.cpp uses
  // SigSession::FeedInterval). modernize-core-layer-radical phase 1 moved
  // the canonical definitions to CaptureManager since this manager owns the
  // timer cadence; SigSession now just re-exports them.
  static constexpr int RefreshTime = core::CaptureManager::RefreshTime;
  static constexpr int RepeatHoldDiv = core::CaptureManager::RepeatHoldDiv;
  static constexpr int FeedInterval = core::CaptureManager::FeedInterval;
  static constexpr int WaitShowTime = core::CaptureManager::WaitShowTime;

  // SESSION_ERROR_STATUS — re-exported from SessionStateContext for backward
  // compatibility (mainwindow.cpp uses SigSession::Hw_err etc.). The enum
  // definition lives on SessionStateContext; SigSession re-exports the type
  // via a using-alias and the enum values via static constexpr (using-
  // declarations would require SessionStateContext to be a base class, which
  // it is not — SigSession holds it via unique_ptr).
  using SESSION_ERROR_STATUS = core::SessionStateContext::SESSION_ERROR_STATUS;
  static constexpr SESSION_ERROR_STATUS No_err = core::SessionStateContext::No_err;
  static constexpr SESSION_ERROR_STATUS Hw_err = core::SessionStateContext::Hw_err;
  static constexpr SESSION_ERROR_STATUS Malloc_err = core::SessionStateContext::Malloc_err;
  static constexpr SESSION_ERROR_STATUS Test_timeout_err = core::SessionStateContext::Test_timeout_err;
  static constexpr SESSION_ERROR_STATUS Pkt_data_err = core::SessionStateContext::Pkt_data_err;
  static constexpr SESSION_ERROR_STATUS Data_overflow = core::SessionStateContext::Data_overflow;

  explicit SigSession();
  ~SigSession();
  DeviceAgent *get_device() { return &_state->device_agent(); }
  // Expose the SessionStateContext for the API layer to access
  // wait_for_capture_complete() (Phase 1 sync-wait bypass).
  core::SessionStateContext *get_state() { return _state.get(); }
  // Task D4: DataSource::device() override — exposes the DeviceAgent to the
  // View layer for device-level capability/probe queries that have no
  // SignalModel getter. Aliases get_device() (single device per session).
  DeviceAgent* device() override { return &_state->device_agent(); }
// Spec v2 Task 7: add_callback/remove_callback/set_callback removed (ISessionCallback abolished)
  bool init(); void uninit(); void Open(); void Close();
  // reason 语义（架构重构 Phase 1）：设备切换原因随 CurrentDeviceChanged
  // 事件下发，GUI 层据此裁决是否自动加载设备 profile（TabSwitch 时标签页
  // config 为权威来源，跳过 profile 加载）。默认 UserSelection 保持既有
  // 调用点（采样条选择/API/自动切换）行为不变。
  bool set_default_device(interface::DeviceChangeReason reason =
                              interface::DeviceChangeReason::UserSelection);
  bool set_device(ds_device_handle dev_handle,
                  interface::DeviceChangeReason reason =
                      interface::DeviceChangeReason::UserSelection);
  bool set_file(QString name); void close_file(unsigned long long dev_handle) override;
  /**
   * Import an external data file through a libsigrok input module.
   *
   * @param name          the file to import.
   * @param format_id     explicit input module id (e.g. "binary"). Empty means
   *                      "let sr_input_scan_file() detect it". An explicit id
   *                      makes the extension irrelevant and lets the caller ask
   *                      the user for the module's options first.
   * @param input_options option table for the module (key = option id, value =
   *                      sunk GVariant of the declared type). BORROWED, test-only
   *                      read here: the caller keeps ownership and frees it
   *                      after this function returns. nullptr means "no user
   *                      input available" — the legacy device-based guess
   *                      (import_option_prefill()) is applied instead.
   */
  bool import_file(QString name, const QString &format_id = QString(),
                   GHashTable *input_options = nullptr);
  /**
   * Which input module would parse @p file_name, or an empty string.
   * Used by the view to show the module's option dialog before importing
   * (the same scan sr_input_scan_file() performs inside import_file()).
   */
  QString probe_import_format(const QString &file_name) const;
  /**
   * Initial values for a headerless module's options (numchannels /
   * samplerate).
   *
   * Sources, later ones winning: the current device (enabled logic channel
   * count, current sample rate), the hint block PXView's binary export writes
   * into the file name ("-<channels>ch-<samplerate>Hz") and a generated CSV's
   * own comment block — the latter two describe THIS file instead of whatever
   * happens to be open. Empty when no source knows anything.
   *
   * @param module_id the chosen/detected input module id
   *                  (sr_input_id_get()), or nullptr when unknown. The
   *                  device-derived guess is applied only for modules that
   *                  cannot describe themselves
   *                  (sr_options::uses_device_metadata_hints()); for VCD/CSV/...
   *                  the file's own metadata must not be overridden — VCD's
   *                  "numchannels", for instance, is a maximum, and lowering it
   *                  to the open device's channel count drops signals.
   *
   * Used as the prefill of the import options dialog and as the fallback when a
   * programmatic caller passes no options.
   */
  QVariantMap import_option_prefill(const QString &file_name = QString(),
                                    const char *module_id = nullptr) const;
  // 方案A 的 _saved_device_handle/restore_previous_device 已删除（数据模型
  // 重构步骤5）：关闭文件 tab 的设备回退由 close_file 的 isCurrent 分支
  // （set_default_device）+ 幸存 tab activate() 的 per-tab 设备恢复完成，
  // 不再需要"单槽一次性"的全局 handle 记忆。
  // 阶段5：采集入口统一经 CaptureEngine（GUI / pxviewd / MCP 同一门面，
  // 按 owner ctx 寻址，执行策略可切换——见 core/captureengine.h）。
  bool start_capture(bool instant = false, data::SessionDocument *owner = nullptr) override
  {
    return _capture_engine->submit(core::CaptureIntent{owner, instant});
  }
  bool stop_capture() override { return _capture_engine->stop(); }
  core::CaptureEngine *capture_engine() { return _capture_engine.get(); }
  /// Emergency fallback: force-release the capture state when the
  /// SessionStopped event was suppressed by the EventBus broadcast
  /// depth guard (caused by processEvents() re-entrancy). This sets
  /// _is_working=false and releases the CaptureOwnerGuard directly,
  /// mirroring what SigSession::on_event(SessionStopped) would have done.
  void force_release_capture_state();
  bool switch_work_mode(int mode) override;
  uint64_t cur_samplerate();
  uint64_t cur_snap_samplerate() override;
  uint64_t cur_samplelimits() override;
  double cur_sampletime() override;
  double cur_snap_sampletime() override;
  double cur_view_time() override;
  bool re_start() { if (_state->is_working()) stop_capture(); return start_capture(_capture_manager->is_instant()); }
  QDateTime get_session_time() { return _state->session_time(); }
  QDateTime get_trig_time() { return _state->trig_time(); }
  bool is_triged() { return _state->is_triged(); }
  uint64_t get_trigger_pos() override { return _state->view_data()->_trig_pos; }
  bool is_first_store_confirm() { return _capture_manager->is_first_store_confirm(); }
  bool get_capture_status(bool &triggered, int &progress) { return _capture_manager->get_capture_status(triggered, progress); }
  void clear_store_confirm_flag() { _capture_manager->clear_store_confirm_flag(); }
  std::vector<std::shared_ptr<data::SignalModel>> &get_signal_models() override;
  // TS-2 fix: thread-safe snapshot — locks signal_models_mutex() (shared)
  // and returns a value copy. Safe from any thread.
  std::vector<std::shared_ptr<data::SignalModel>> get_signal_models_snapshot() override;
  /// Mutex protecting the signal_models vector. Non-UI thread callers
  /// (decode thread, save/export thread) must hold a shared_lock before
  /// iterating; writers (init_signals) hold a unique_lock.
  std::shared_mutex &signal_models_mutex() override { return _state->signal_models_mutex(); }
  bool add_decoder(srd_decoder *const dec, bool silent, DecoderStatus *dstatus, std::list<pv::data::decode::Decoder *> &sub_decoders, std::shared_ptr<data::DecoderStack> &out_stack, data::SessionDocument *doc = nullptr) override;
  int get_trace_index_by_key_handel(void *handel, data::SessionDocument *doc = nullptr);
  void remove_decoder(int index, data::SessionDocument *doc = nullptr);
  void remove_decoder_by_key_handel(void *handel, data::SessionDocument *doc = nullptr) override;
  std::vector<std::shared_ptr<data::DecoderStack>> &get_decoder_stacks(data::SessionDocument *doc = nullptr) override;
  void rst_decoder(int index, data::SessionDocument *doc = nullptr);
  void rst_decoder_by_key_handel(void *handel, data::SessionDocument *doc = nullptr) override;
  std::vector<std::shared_ptr<data::SpectrumStack>> &get_spectrum_stacks() override { return _state->spectrum_stacks(); }
  data::LissajousModel *get_lissajous_model() override { return _state->lissajous_model(); }
  std::shared_ptr<data::MathStack> get_math_stack() override { return _state->math_stack(); }
  uint16_t get_ch_num(int type);
  bool is_data_lock() { return _capture_manager->is_data_lock(); }
  void data_lock() { _capture_manager->data_lock(); }
  void data_unlock() { _capture_manager->data_unlock(); }
  void data_auto_lock(int lock) override { _capture_manager->data_auto_lock(lock); }
  void data_auto_unlock() { _capture_manager->data_auto_unlock(); }
  bool get_data_auto_lock() override { return _capture_manager->get_data_auto_lock(); }
  void spectrum_rebuild();
  void lissajous_rebuild(bool enable, int xindex, int yindex, double percent);
  void lissajous_disable();
  void math_rebuild(bool enable, int ch1_index, int ch2_index, data::MathStack::MathType type);
  bool trigd() override { return _state->trigger_flag(); }
  uint8_t trigd_ch() override { return static_cast<uint8_t>(_state->trigger_ch()); }
  data::Snapshot *get_snapshot(int type) override;
  data::LogicSnapshot *get_logic_snapshot() override;
  std::shared_ptr<data::LogicSnapshot> get_logic_snapshot_shared() override;
  data::AnalogSnapshot *get_analog_snapshot() override;
  std::shared_ptr<data::AnalogSnapshot> get_analog_snapshot_shared() override;
  data::DsoSnapshot *get_dso_snapshot() override;
  std::shared_ptr<data::DsoSnapshot> get_dso_snapshot_shared() override;
  // Task C1.5: DSO measurement computation via core::MeasureCalculator.
  // Overrides DataSource::get_measurements() to compute real measurement
  // values from the view_data() DsoSnapshot + signal_models. The View layer
  // (view::DsoMeasure::get_measure) and the MCP API (SessionService::
  // get_measurements) both call this so headless mode returns real data.
  // No view geometry is needed: the voltage conversion is height-independent
  // (see devdoc/P0-P1-P2架构设计与实施计划.md §4.9.2).
  std::vector<data::MeasurementValue> get_measurements(
      int channel_index = -1) override;
  // Task C2.4: cursor position state forwarded to
  // SessionStateContext::cursor_registry(). The View layer reads/writes
  // through these so headless MCP clients see real cursor state without
  // a View binding. add_cursor returns the positional index of the new
  // entry, or -1 on failure.
  std::vector<data::CursorEntry> get_cursors() const override;
  int  add_cursor(uint64_t sample_position) override;
  bool remove_cursor(int index) override;
  bool set_cursor_position(int index, uint64_t sample_position) override;
  void clear_cursors() override;
  SESSION_ERROR_STATUS get_error() { return _state->error(); }
  void set_error(SESSION_ERROR_STATUS state) { _state->set_error(state); }
  void clear_error();
  uint64_t get_error_pattern() { return _state->error_pattern(); }
  double get_repeat_intvl() { return _capture_manager->get_repeat_intvl(); }
  void set_repeat_intvl(double interval) { _capture_manager->set_repeat_intvl(interval); }
  int get_repeat_hold() override { return _capture_manager->get_repeat_hold(); }
  void set_save_start(uint64_t start) { _state->set_save_start(start); }
  uint64_t get_save_start() { return _state->save_start(); }
  void set_save_end(uint64_t end) { _state->set_save_end(end); }
  uint64_t get_save_end() { return _state->save_end(); }
  void clear_all_decoder(bool bUpdateView = true) override;
  bool is_closed() override { return _state->bClose(); }
  bool is_instant() override { return _capture_manager->is_instant(); }
  bool is_working() override { return _state->is_working() || _state->device_status() == ST_RUNNING; }
  bool is_init_status() { return _state->device_status() == ST_INIT; }
  bool is_running_status() override { return _state->device_status() == ST_RUNNING; }
  bool is_stopped_status() override { return _state->device_status() == ST_STOPPED; }
  // 切回历史数据 tab（文档有数据但未重新采集）时，设备 status 停留在
  // ST_INIT（set_device 时设置），viewport_painter::doPaint 会走 paintCursors
  // 分支而从不调用 paintSignals，导致波形不渲染。此 setter 允许把 status
  // 恢复为 ST_STOPPED，让视图按"已停止"状态绘制已绑定的文档快照。
  void set_stopped_status() { _state->set_device_status(ST_STOPPED); }
  // 数据模型重构步骤4的对称面：TabSwitch 不再无条件复位 ST_INIT 后，无数据
  // tab（清空绑定分支）需显式回到 ST_INIT 的"待采集"显示语义（仅限非采集
  // 中——采集进行中的显示状态不可被 tab 切换扰动）。
  void set_init_status() { _state->set_device_status(ST_INIT); }
  void set_collect_mode(DEVICE_COLLECT_MODE m) { _capture_manager->set_collect_mode(m); }
  int get_collect_mode() { return _capture_manager->get_collect_mode(); }
  bool is_repeat_mode() override { return _capture_manager->is_repeat_mode(); }
  // 阶段10：repeat_analog_display_trigger_enabled_for_ui 已删除（全仓零
  // 调用的死代码；pre-HOLD 查询由 repeat_analog_trigger_ui_generation_for_ui
  // 与 repeat_analog_display_trigger_enabled() 覆盖）。
  uint64_t repeat_analog_trigger_ui_generation_for_ui() const {
    return _repeat_analog_trigger_ui_generation.load(std::memory_order_acquire);
  }
  bool is_single_mode() { return _capture_manager->is_single_mode(); }
  bool is_loop_mode() { return _capture_manager->is_loop_mode(); }
  // 边采集边解码：CaptureManager::is_realtime_refresh() 的前置条件是
  // is_working()，而采集启动点下发流式解码任务时 is_working() 尚未置位
  // （要等 exec_capture() 返回）。把"流式解码已下发"也算作实时刷新，否则
  // DecoderStack 会走离线分支并在快照为空时直接放弃解码。
  bool is_realtime_refresh() override {
    return _capture_manager->is_realtime_refresh() ||
           _capture_manager->is_stream_decode_active();
  }
  bool is_repeating() override { return _capture_manager->is_repeating(); }
  void session_save() override { broadcast_async<interface::SaveRequested>({}); }
  void show_region(uint64_t start, uint64_t end, bool keep) { broadcast_async<interface::ShowRegion>({start, end, keep}); }
  void decode_done() override { broadcast_async<interface::DecodeDone>({}); }
  bool is_saving() { return _state->is_saving(); }
  void set_saving(bool flag) { _state->set_saving(flag); }
  DeviceEventObject *device_event_object() { return &_device_event; }
  void reload();
  // 命令入口（命令/通知拆分约定）：设备配置变更后的 Core 状态收敛。
  // 状态转换经由本显式命令执行，不由 DeviceOptionsUpdated 订阅者代劳 ——
  // 事件只描述"已发生的事"。内部执行 reload()（末尾 signals_changed() 终态
  // 广播完成 View 重建）。调用方须在主线程（reload 创建 QObject 派生的
  // SignalModel，跨线程调用会破坏线程亲和性）。
  void apply_device_options() { reload(); }
  void refresh(int holdtime) override { _capture_manager->refresh(holdtime); }
  void check_update() { _capture_manager->check_update(); }
  void set_map_zoom(int index) { _state->set_map_zoom(index); }
  int get_map_zoom() override { return _state->map_zoom(); }
  bool is_single_buffer() { return _state->is_single_buffer(); }
  void update_view() { broadcast_async<interface::DataUpdated>({}); }
  void auto_end() override { _capture_manager->auto_end(); }
  bool have_hardware_data();
  struct ds_device_base_info *get_device_list(int &out_count, int &actived_index);

  // --- 设备身份的跨会话解析（workspace tab 恢复用）---
  // ds_device_handle 是进程内句柄，跨会话无意义；tab 会话层只能持久化
  // (driver, connid) 这样的稳定身份，恢复时再解析回一个可用 handle。
  // 匹配规则与 set_default_device() 的"最后使用设备"一致（driver 必配，
  // connid 非空时再精确匹配同型号多台设备），但**不产生任何设备切换副作用**。
  // 无匹配返回 NULL_HANDLE。
  ds_device_handle resolve_device_handle_by_identity(const QString &driver,
                                                     const QString &connid);

  // 反向查询：某 handle 的 (driver, connid)。返回 false 表示 handle 无效或
  // 对应 sdi 已释放（此时 *driver / *connid 不被写入）。workspace 保存时用。
  bool device_identity_of_handle(ds_device_handle h, QString *driver,
                                 QString *connid);

  // 强制重新扫描所有驱动（热插拔检测场景）。get_device_list 默认复用缓存，
  // 避免在设备已 dev_open 后重复 sr_driver_scan 导致 LIBUSB_ERROR_ACCESS。
void refresh_device_list();
  // Scanning opens every USB device and breaks a running capture. Returns true
  // if a capture is running, in which case the rescan is postponed to its end.
  bool defer_device_rescan_if_capturing();
core::EventBus *get_event_bus() { return _event_bus.get(); }
template <typename EventType> void broadcast(const EventType &ev) { _event_bus->broadcast(ev); }
template <typename EventType> void broadcast_async(const EventType &ev) { _event_bus->broadcast_async(ev); }
  // Post an arbitrary callable to the main thread via postEvent (same
  // technique as broadcast_async). Used by Core-layer objects (e.g.
  // DecoderStack) that need to emit Qt signals from a worker thread —
  // emitting the signal on the main thread avoids QThreadData creation on
  // the worker thread (which crashes on thread exit, see eventbus.h:100-111).
  void event_bus_post(std::function<void()> fn) override { _event_bus->dispatch_async(std::move(fn)); }
  // P1 global decode-notify batching (ISessionHost). Decode threads enqueue
  // their DecoderStack here (weak_ptr); the main-thread batch timer drains
  // the queue at a steady ~100ms cadence and posts new_decode_data() for each
  // stack, replacing the per-stack 200ms-gated event_bus_post burst (24
  // phase-aligned stacks -> publish spike on start, then a trickle).
  void request_decode_notify(std::weak_ptr<DecoderStack> self) override;
  bool have_new_realtime_refresh(bool keep) { return _capture_manager->have_new_realtime_refresh(keep); }
  std::shared_ptr<data::DecoderStack> get_decoder_trace(int index, data::SessionDocument *doc = nullptr);
  std::shared_ptr<data::SignalModel> get_signal_by_index(int index, int type = -1);
  bool have_view_data() override { return get_signal_snapshot()->have_data(); }
  bool is_copy_in_progress() const;
  data::SessionDocument *get_capture_owner_document() const;
void clear_capture_owner_document(data::SessionDocument *doc);
void on_load_config_end();
  void init_signals();
  // 数据模型重构步骤7：模型写入守卫——渲染文档的设备与当前活跃设备不一致
  // （借用过渡期：borrow 尚未解除而设备已切走）时，init_signals/reload 禁止
  // 把新设备的模型写进渲染文档（曾把 demo 模型写进被借用的文件池槽）。
  bool model_write_allowed() const;
  bool is_doing_action() { return _capture_manager->is_action(); }
  void clear_view_data();
  void set_trace_name(std::shared_ptr<data::SignalModel> model, QString name);
  void set_decoder_row_label(int index, QString label);
  // Headless decoder persistence restore. Rebuilds DecoderStacks into `doc`
  // (default: active document) from a .pxl/.pxc "decoders" JSON array,
  // mirroring StoreSession::load_decoders() but without the View ProtocolDock
  // dependency — uses SigSession::add_decoder() + per-decoder probe/option
  // binding so headless loads restore analyzers too.
  bool restore_decoders(const QJsonArray &dec_array, data::SessionDocument *doc = nullptr);
  // Promote the freshly-replayed capture buffer (capture_data) to the view
  // buffer (view_data), mirroring the RevEndPacket double-buffer swap, so
  // headless load_file re-decode can read the loaded samples. No-op if no
  // capture data is available.
  void promote_capture_to_view();
  void set_decoder_pannel(IDecoderPannel *pannel) { _decoder_pannel = pannel; }
  void rebuild_decoder_pannel() {
      if (_decoder_pannel) _decoder_pannel->rebuild_layers();
      // Broadcast signals_changed so the View layer marks derived traces
      // dirty and syncs new DecoderStacks via sync_derived_traces().
      // Without this, MCP-added decoders (which bypass View::add_decoder)
      // are invisible in the GUI until a tab switch or repaint triggers sync.
      signals_changed();
  }
  void rebuild_decoder_pannel_layers_only() {
      if (_decoder_pannel) _decoder_pannel->rebuild_layers();
  }
  void update_dso_data_scale() override;
  void remove_decode_task(std::shared_ptr<data::DecoderStack> stack);
  double get_logic_data_view_time() override;
  int64_t get_ring_sample_count() override;
  bool dso_data_is_out_off_range() { return _state->view_data()->get_dso()->data_is_out_off_range(); }
  void set_active_document(data::SessionDocument *doc);
  data::SessionDocument *get_active_document() override;
  // 数据模型重构步骤6：渲染文档（"当前画的是哪份数据"）。借用态下与 active
  // document（所有权）分离：采集数据仍归 active document，模型/渲染跟随
  // 渲染文档。TabContext::claim_active_document() 在 activate 时设置。
  void set_render_document(std::shared_ptr<data::SessionDocument> doc) {
    _state->set_render_document(std::move(doc));
  }
  data::SessionDocument *render_document() const {
    return _state->render_document();
  }
  // 返回 true 表示数据实际落地（share 成功）；false = doc 无效/无 view 数据。
  // 调用方（RevEndPacket）据此门控 Stopped/Frozen 置位，维持
  // "Stopped ⇒ has_data()" 不变式。
  bool copy_data_to_document(data::SessionDocument *doc);
  void attach_data_to_signal(SessionData *data);
  // 数据模型重构步骤2：模型 stash 恢复后重绑当前执行缓冲快照（tabcontext
  // 调用点不接触 SessionData 指针）。
  void attach_data_to_current_view_buffer() { attach_data_to_signal(_state->view_data()); }
  // 阶段11 stash/restore 已删除（步骤2）：SignalModel 列表归 SessionDocument
  // 所有，SigSession 的 signal_models 访问器经 SessionStateContext 转发到
  // 活动文档，切 tab 零重建天然成立。
  const data::TriggerConfig& trigger_config() const override { return _state->trigger_config(); }
  void set_trigger_config(const data::TriggerConfig& cfg);
  // modernize-core-layer-radical phase 2: register/unregister removed.
  // Document ownership is now held by DocumentRegistry via take_document() /
  // release_document(). Use document_registry()->take_document(
  // make_unique<SessionDocument>(...)) to register, and
  // document_registry()->release_document(index) to release.
  core::DocumentRegistry *document_registry() { return _document_registry.get(); }
  void clear_all_documents_decoders();
  std::vector<std::shared_ptr<data::DecoderStack>> &decode_traces(data::SessionDocument *doc = nullptr) { return _state->decode_traces(doc); }
  // 阶段13：update_lang_text() 已删除——空实现的废弃门面（de-view-ization
  // 后 SigSession 不再持有 view::SpectrumTrace，本地化文本刷新由 View 层
  // SpectrumTrace::update_lang_text() 自己负责）。
  bool have_decoded_result();
  void apply_samplerate();
  // 架构修复：thresholds/modes 用 channel_index 作 key，消除 View/Core 位置序号错位
  void set_glitch_filter(const std::map<int, uint32_t> &thresholds, const std::map<int, GlitchFilterMode> &filter_modes = {});
  void clear_glitch_filter();
  // GUI 路径专用：把撤销/重滤交给线程池，立即返回（完成时由
  // GlitchFilterCleared + DataUpdated 通知）。同步版 clear_glitch_filter()
  // 供 API/MCP 使用，会阻塞调用线程直到数据真正还原，绝不可在 GUI 线程调用。
  // 返回 true 表示请求已排队（滤波趟正在运行，撤销会在其完成后自动执行），
  // View 层据此给出"完成后自动清除"而非误导性的"已清除"提示。
  bool request_clear_glitch_filter();
  bool is_glitch_filter_active();
  // Per-channel glitch filter state (Task 9 / I4): these accessors hand back a
  // COPY taken under the filter-state lock, which sessiondata.h documents as
  // the owner of these fields. They used to return a naked reference into
  // SessionData while the FilterProcessor worker clears that map — a GUI
  // reader iterating it (the glitch-filter popup) could therefore race the
  // .clear(). A reference cannot be protected across the caller's use, so a
  // copy is the only correct shape; the maps hold a handful of entries.
  std::map<int, uint32_t> glitch_filter_thresholds() const {
    std::lock_guard<std::mutex> lk(_state->view_data()->_filter_state_mutex);
    return _state->view_data()->_glitch_filter_thresholds;
  }
  std::map<int, GlitchFilterMode> glitch_filter_modes() const {
    std::lock_guard<std::mutex> lk(_state->view_data()->_filter_state_mutex);
    return _state->view_data()->_glitch_filter_modes;
  }
  // 采集后自动重新应用滤波(保留上次阈值/模式)。
  // atomic: 读方是数据馈送线程（DataFeedParser 的 auto-apply 判定）与主线程，
  // 写方是 GUI 线程，与快照层 *_failed 标志同样的跨线程约定。
  void set_glitch_filter_auto_apply(bool en) { _state->view_data()->_glitch_filter_auto_apply = en; }
  bool glitch_filter_auto_apply() const { return _state->view_data()->_glitch_filter_auto_apply; }
  // 显示波形轨道红色滤波提示叠加层
  void set_show_glitch_filter_overlay(bool en) { _state->view_data()->_show_glitch_filter_overlay = en; }
  bool show_glitch_filter_overlay() const { return _state->view_data()->_show_glitch_filter_overlay; }
  // 恢复持久化的滤波配置（从 .pxl/.pxc 加载），不触发实际滤波。
  // 实际滤波在采集完成后由 auto-apply 路径或用户手动应用时执行。
  void restore_glitch_filter_config(const std::map<int, uint32_t> &thresholds,
                                     const std::map<int, GlitchFilterMode> &modes) {
    // 三处写入都在 filter-state 锁内（该锁是这几个字段的文档化归属）。
    std::lock_guard<std::mutex> flk(_state->view_data()->_filter_state_mutex);
    _state->view_data()->_glitch_filter_thresholds = thresholds;
    _state->view_data()->_glitch_filter_modes = modes;
    // 标记为非 active —— 实际滤波未应用，但配置已恢复供 auto-apply 使用
    _state->view_data()->_glitch_filter_active = false;
  }
  // 新采集开始时清除滤波状态(不恢复数据,因为数据已被 clear)。
  // 注意：该操作由 SessionStateContext::clear_glitch_filter_state_for_capture()
  // 单点实现（CaptureManager 经 ISessionCoordination 调用它）；SigSession 曾
  // 复制过一份同逻辑实现但零调用，已删除（去冗余）。
  void set_signal_invert(const std::vector<bool> &channels);
  void clear_signal_invert();
  // GUI 路径专用（见 request_clear_glitch_filter 的说明）。返回 true 表示
  // 请求已排队（取反趟正在运行）。
  bool request_clear_signal_invert();
  bool is_signal_invert_active();
  void start_all_decode_tasks() override;

  // 阶段13 第一批：磁盘缓存状态由 6 个零散查询合并为一次快照统计。
  // 原 get_disk_write_speed_mbps/get_disk_write_queue_depth/
  // is_disk_write_disk_full/get_logic_memory_bytes/get_logic_disk_bytes/
  // get_logic_disk_cache_active 各自独立读取，消费方（状态栏/MCP）连调
  // 多次会取到不同瞬间的值；合并后一次取值、字段一致。
  // 口径（用户拍板，raw 适配）：内存 = 已采集逻辑字节数（样本数/8），
  // 磁盘 = mmap 分配器当前文件大小（磁盘当内存，OS 页缓存管理）。
  DiskCacheStats disk_cache_stats();
private:
  void set_cur_samplelimits(uint64_t samplelimits); void set_cur_snap_samplerate(uint64_t samplerate);
  void math_disable(); void sync_trigger_to_libsigrok(bool disable_trigger = false);
// Spec v2 Task 7: dispatch_to template removed (ISessionCallback abolished)
  void data_updated(); void set_receive_data_len(quint64 len); void receive_header();
  void cur_snap_samplerate_changed(); void frame_began(); void frame_ended();
  void update_capture(); void repeat_hold(int percent);
  void receive_trigger(quint64 trigger_pos); void show_wait_trigger();
  void signals_changed(); void session_error();
  void delay_prop_msg(QString strMsg);
  void clear_all_decode_task(int &runningDex); void clear_all_decode_task2();
  void add_decode_task(std::shared_ptr<data::DecoderStack> stack);
  void DeviceConfigChanged() override;
  // P1 decode-notify batch timer internals (see request_decode_notify).
  // Single-shot 100ms, main-thread bound (created in the ctor; SigSession is
  // not a QObject, so lifetime is managed by unique_ptr — stopped+reset in
  // ~SigSession). _notify_batch_timer_armed gates the cross-thread arm posts.
  std::unique_ptr<QTimer> _notify_batch_timer;
  std::atomic<bool> _notify_batch_timer_armed{false};
  std::mutex _notify_mutex;   // protects _pending_notify
  std::vector<std::shared_ptr<DecoderStack>> _pending_notify;
  void on_notify_batch_timeout();   // main thread: drain + post new_decode_data
  void ensure_notify_batch_armed_(); // any thread: arm timer on the main thread
  // IDeviceAgentCallback — called from DeviceAgent's worker thread AFTER
  // sr_session_run() returns (libsigrok session fully stopped). Re-broadcasts
  // as the typed SessionStopped event via broadcast_async so listeners run on
  // the main thread. This is the upstream replacement for fork libsigrok's
  // DS_EV_COLLECT_TASK_END — the reliable "session really stopped" signal
  // that SR_DF_END cannot provide.
  void DeviceSessionStopped() override;
  // --- Core-internal state-machine event handlers ---
  // Called via EventBus::subscribe<T>() from the constructor.
  // on_device_options_updated 已删除（命令/通知拆分）：DeviceOptionsUpdated
  // 为纯通知事件，模型重建走显式命令 apply_device_options()。
  void on_trig_next_collect();
  void on_rev_end_packet();
  void on_copy_to_doc_done();
  void on_device_speed_not_match();
  void on_session_stopped_event();
  void on_decode_done_event();
  void on_end_collect_work_prev();
  // CollectStart（新一帧首包，broadcast_async → GUI 线程）：数据代
  // Frozen→Live 回边挂点（repeat 模式连续帧），见
  // DocumentRegistry::on_capture_frame_started。
  void on_collect_start();
  // on_snapshot_edited() 已删除：采样编辑后的重新解码改为 FilterProcessor 在
  // 广播 GlitchFilterCompleted 等通知**之前**发出的显式命令
  // （ISessionCoordination::restart_decode_tasks），不再由通知订阅者执行状态
  // 转换（见 AGENTS.md 的 Command / Notice split 硬约束）。
static sr_input_format *determine_input_file_format(const std::string &filename);
data::Snapshot *get_signal_snapshot(); void clear_signals();
std::shared_ptr<data::SignalModel> get_channel_by_index(int orgIndex);
void make_channels_view_index(int start_dex = -1);

// RAII subscriptions (auto-unsubscribe on destruction)
std::vector<core::Subscription> _event_subscriptions;

  // --- Shared mutable state (migrated to SessionStateContext) ---
  // All fields previously declared here (_sampling_mutex, _data_mutex,
  // _signal_models, _spectrum_stacks, _lissajous_model, _math_stack,
  // _session_time, _trig_time, _is_triged, _trigger_flag, _hw_replied,
  // _bClose, _is_saving, _trigger_ch, _error,
  // _error_pattern, _save_start, _save_end, _map_zoom, _is_working,
  // _device_status, _next_decoder_handle_id, _device_agent, _view_data,
  // _capture_data, _data_list, _trigger_config) now live on
  // SessionStateContext and are accessed via `_state->xxx()` accessors.
  // The 5 managers no longer hold a SigSession* — they hold a
  // SessionStateContext* and use the same accessors, eliminating the need
  // for friend declarations.
  std::unique_ptr<core::SessionStateContext> _state;

  // --- SigSession-retained ownership ---
  std::unique_ptr<core::EventBus> _event_bus;
  // Declared after _event_bus: it holds a subscription on it.
  std::unique_ptr<core::DeviceRescanGate> _device_rescan_gate;
  DeviceEventObject _device_event;
  IDecoderPannel *_decoder_pannel;
  std::unique_ptr<core::FilterProcessor> _filter_processor;
  std::unique_ptr<core::DecodeTaskManager> _decode_task_manager;
  std::unique_ptr<core::DataFeedParser> _data_feed_parser;
  std::unique_ptr<core::DocumentRegistry> _document_registry;
  std::unique_ptr<core::CaptureManager> _capture_manager;
  std::unique_ptr<core::CaptureEngine> _capture_engine;
  // 阶段6：执行缓冲所有权（CaptureManager 为执行层所有者）。
  // 声明在 _state/_capture_manager 之后 → 析构先于二者，二者析构路径
  // 均不再访问缓冲。
  std::unique_ptr<core::CaptureBuffers> _buffers;

  // Repeat + decoder gate. SessionStopped and DecodeDone may arrive in either order.
  bool _repeat_wait_decode = false;
  bool _repeat_session_stopped = false;
  bool _repeat_decode_done = false;
  bool _repeat_analog_trigger_active = false;
  bool _repeat_analog_trigger_match = false;
  bool _repeat_analog_trigger_display_hold = false;
  std::atomic<uint64_t> _repeat_analog_trigger_ui_generation{1};
  uint64_t _repeat_analog_trigger_sample = 0;
  data::DecoderAnalogTriggerConfig _repeat_analog_trigger_config;

  bool repeat_analog_display_trigger_enabled();
  void reset_repeat_analog_trigger_frame();
  void evaluate_repeat_analog_trigger();
  void set_repeat_analog_trigger_display_hold(bool hold);
  void continue_repeat_after_decode_if_ready();
  // Upstream libsigrok 0.6.0 context (single-lib architecture).
  // sr_context is created by sr_init() in init() and destroyed by sr_exit()
  // in uninit(). sr_session is now owned by DeviceAgent (created in
  // open_by_handle, destroyed in release) since the session lifecycle is
  // tied to the active device.
  struct sr_context *_sr_ctx = nullptr;

  // 演进：最近一次 set_device 的切换原因。switch_work_mode 广播
  // DeviceModeChanged 时透传，使事件自携带语义（不再依赖 GUI 层转发）。
  interface::DeviceChangeReason _device_change_reason =
      interface::DeviceChangeReason::UserSelection;

  // set_device() 打开新设备失败后的回滚保护：release(false) 已销毁旧设备，
  // 需要恢复到 prev_handle / 默认设备，否则 GUI 会停在无设备实例状态
  // （设备选项面板被清空且不再重建）。此标志阻止恢复目标再次失败时递归。
  bool _recovering_device_switch = false;

  // --- USB hotplug (libsigrok sr_listen_hotplug) ---
  // Hotplug callback runs on a libsigrok internal GThread; the static
  // trampoline forwards to the main thread via QMetaObject::invokeMethod
  // (Qt::QueuedConnection) so on_hotplug_event_() can safely touch Qt
  // objects and the EventBus. Reconnect watchdog gives a 500ms grace
  // period for the device to re-enumerate during capture before tearing
  // down the capture state. device_handle is the libusb_device* for both
  // ATTACH and DETACH (see hotplug.c); it is captured by value and used
  // for pointer-identity comparison (DETACH) and VID/PID matching (ATTACH
  // rebind). Comparing two pointer values is safe even after the
  // underlying libusb_device has been freed (no dereference is performed).
  static void hotplug_cb_(int event, void *user_data, void *device_handle);
  void on_hotplug_event_(int event, void *device_handle);
  // Refreshes the device list and broadcasts UsbDeviceArrived if a supported
  // device appeared.
  void rescan_and_notify_arrival_();
  std::unique_ptr<QTimer> reconnect_timer_;
  void start_reconnect_watchdog_();
  void on_reconnect_timeout_();
  // Returns true if the detached device (identified by device_handle, a
  // libusb_device*) is the currently-open device. nullptr device_handle is
  // treated conservatively as "current device gone" (safe fallback).
  bool is_current_device_gone_(void *device_handle);
  // Rebinds the active sdi to a freshly-scanned device matching the
  // current device's VID/PID. Called on ATTACH during the reconnect
  // watchdog window. device_handle is the ATTACHed libusb_device*
  // (reserved for future pointer-based matching; currently unused —
  // matching is by VID/PID). On mismatch or failure, falls back to
  // stop_capture() + set_default_device().
  void update_device_handle_(void *device_handle);

  // --- Async file import (Steps 5-7 of import_file) ---
  // The heavy file-reading + sr_input_send() loop runs on a background
  // std::async thread so the GUI main thread stays responsive for large
  // VCD/CSV/binary files. The future is joined (waited) in set_device(),
  // close_file(), and ~SigSession() before any device switch / teardown.
  std::future<void> _import_future;
  std::atomic<bool> _import_in_progress{false};
  // Joins _import_future if running. Called on the main thread before
  // releasing the current device (set_device, close_file, destructor).
  // Blocks until the background import thread finishes its current chunk.
  void wait_for_import_complete_();

  // --- DSO 测量缓存 (#3, 源自 c6cd59fd 非 RLE 部分) ---
  // MeasureCalculator::compute 在主线程 O(样本数) 遍历, hover 测量时频繁触发.
  // 缓存按 (data 指针, channel, ring_sample_count) 键, 数据变更 (running 时
  // ring 增长 / 文档切换) 自动失效, stopped hover 命中.
  // 注: 不再把 view_rect_height 计入键 —— 电压换算已与视图几何无关, 窗口
  // 缩放不应导致 O(N) 重算 (§4.9.2).
  mutable std::mutex _measure_cache_mutex;
  void *_measure_cache_data = nullptr;
  int _measure_cache_ch = -1;
  uint64_t _measure_cache_ring = 0;
  bool _measure_cache_valid = false;
  std::vector<data::MeasurementValue> _measure_cache_val;
};

} // namespace pv
#endif // PXVIEW_PV_SIGSESSION_H
