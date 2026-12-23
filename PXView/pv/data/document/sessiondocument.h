/*
 * This file is part of the PXView project.
 *
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#ifndef PXVIEW_PV_DATA_SESSIONDOCUMENT_H
#define PXVIEW_PV_DATA_SESSIONDOCUMENT_H

#include "pv/data/snapshot/analogsnapshot.h"
#include "pv/data/datasource.h"
#include "pv/data/snapshot/dsosnapshot.h"
#include "pv/data/stack/lissajousmodel.h"
#include "pv/data/snapshot/logicsnapshot.h"
#include "pv/data/model/signalconfigstore.h"
#include "pv/data/model/signalmodel.h"
#include "pv/data/triggerconfig.h"
#include "pv/base/pxvdef.h"   // ds_device_handle / NULL_HANDLE
#include <QJsonArray>
#include <QJsonObject>
#include <QString>
#include <map>
#include <memory>
#include <cstdint>
#include <atomic>
#include <mutex>
#include <shared_mutex>
#include <vector>

namespace pv {

class TabContext;

namespace data {

class DecoderStack;
class SpectrumStack;
class MathStack;
class IDeviceConfigPort;

// SessionDocument is now a pure data container. Signal/pending config and
// DeviceAgent interaction have been extracted to SignalConfigStore
// (accessed via signal_config_store()). trigger_config remains here as a
// SessionDocument-owned field. The narrow IDeviceConfigPort* (implemented by
// DeviceAgent) is injected so SignalConfigStore can reach the device config
// API without SessionDocument itself depending on DeviceAgent or SigSession.
class SessionDocument : public DataSource {
public:
  explicit SessionDocument(IDeviceConfigPort *device_port);
  ~SessionDocument();

  LogicSnapshot *get_logic_snapshot() override;
std::shared_ptr<LogicSnapshot> get_logic_snapshot_shared() override { return _logic; }
  AnalogSnapshot *get_analog_snapshot() override;
  std::shared_ptr<AnalogSnapshot> get_analog_snapshot_shared() override { return _analog; }
  DsoSnapshot *get_dso_snapshot() override;
  std::shared_ptr<DsoSnapshot> get_dso_snapshot_shared() override { return _dso; }

  LogicSnapshot *get_active_logic();
  AnalogSnapshot *get_active_analog();
  DsoSnapshot *get_active_dso();

  // Zero-copy ownership sharing: assigns the shared_ptr (increments ref count)
  // instead of deep-copying the snapshot data. Replaces the old copy_from_*
  // methods. After sharing, both SessionData and SessionDocument point to the
  // same underlying snapshot. When SessionData::clear() resets its shared_ptr,
  // the snapshot stays alive because SessionDocument still holds a reference.
  void share_from_logic(std::shared_ptr<LogicSnapshot> src);
  void share_from_analog(std::shared_ptr<AnalogSnapshot> src);
  void share_from_dso(std::shared_ptr<DsoSnapshot> src);

  // Release the deferred (previous) shared_ptrs. Call this AFTER the View has
  // rebound its signal raw pointers to the new snapshots (e.g. after
  // set_data_document completes). Until this is called, the old snapshots
  // stay alive (ref count > 0), preventing use-after-free on the View's raw
  // pointers.
  void clear_pending_release();

  void set_samplerate(uint64_t rate);
  uint64_t get_samplerate() const;

  void set_samplelimits(uint64_t limits);
  uint64_t get_samplelimits() const;

  void set_trigger_pos(uint64_t pos);
  uint64_t get_trigger_pos() override;

  // --- Session-Centric 阶段3a: per-tab 状态机 ---
  // 替代全局 device_status(ST_*) 的"显示语义"职责。全局 ST_* 保留为
  // CaptureEngine 执行层状态(libsigrok 单执行流),而"这个 tab 的数据
  // 处于什么阶段"由本状态机表达。
  // per-tab 状态机（阶段3a，语义澄清后）——单一真相约定：
  //   Idle       无可显示数据（clear() 回此态；导入前的空文档）
  //   Collecting 本 doc 是 capture owner 且采集进行中
  //              （唯一写入点 capturemanager.cpp start_capture）
  //   Stopped    最近一代数据已落地、可显示。两个出口：
  //              a) RevEndPacket 拷贝落地后置位（覆盖导入路径"有数据但
  //                 Idle"的破洞）；b) release_capture_owner 收敛点（前置
  //              is_collecting 判断）。不变式：Stopped ⇒ has_data()。
  //              补充不变式"数据清空 ⇒ Idle"全路径成立：clear() 是唯一
  //              清快照方法且必然置 Idle，无私改快照路径。
  enum class SessionState { Idle, Collecting, Stopped };
  // 原子化：Collecting 由主线程写（capturemanager start_capture），Stopped
  // 由 worker 线程写（release_capture_owner / RevEndPacket），is_collecting()
  // 在主线程（view_data_sync / documentregistry）读——跨线程无锁读写。
  SessionState state() const { return _state.load(std::memory_order_acquire); }
  void set_state(SessionState s) { _state.store(s, std::memory_order_release); }
  // 采集/拷贝进行中(含执行缓冲直写本 ctx 共享快照的窗口)。
  bool is_collecting() const {
    return _state.load(std::memory_order_acquire) == SessionState::Collecting;
  }

  double get_sampletime() const;

  // per-tab 显示状态（数据模型重构澄清）：doc 绑定的信号视图经 DataSource
  // 虚函数读取本状态——doc 显示=Stopped，doc 永不 Running（实时 Running 由
  // session 绑定路径的 SigSession 全局实现提供）。
  bool is_stopped_status() override { return state() == SessionState::Stopped; }
  bool is_running_status() override { return false; }

  bool has_data();
  bool empty();

  void clear();

  std::vector<std::shared_ptr<DecoderStack>> &
  get_decoder_stacks(SessionDocument *doc = nullptr) override;

  /// Thread-safe COPY of the decoder stacks. Use this from non-GUI threads:
  /// the raw get_decoder_stacks() reference above is unsynchronized and races
  /// add_decoder_stack / remove_decoder_stack / clear_decoder_stacks, which all
  /// run on the GUI thread. Mirrors signal_models_snapshot().
  std::vector<std::shared_ptr<DecoderStack>> decoder_stacks_snapshot() const {
    std::lock_guard<std::mutex> lk(_stacks_mutex);
    return _decoder_stacks;
  }

  void add_decoder_stack(std::shared_ptr<DecoderStack> stack);
  void remove_decoder_stack(std::shared_ptr<DecoderStack> stack);
  // 并发安全地清空解码器栈（含 stop）。load_capture/set_device（MCP worker
  // 线程）与 CurrentDeviceChangePrev→del_all_protocol（GUI 主线程，异步）会
  // 并发清同一份 _decoder_stacks，直接 .clear() 双线程并发 = 数据竞争/双释放。
  // 统一走这里加锁且幂等的清空可消除该竞争（第二次调用看到空向量即无操作，
  // 由同一把 _stacks_mutex 串行化）。
  void clear_decoder_stacks();
  bool decoder_stacks_empty() const;
  // get_signal_models()/get_spectrum_stacks()/get_math_stack()/
  // get_lissajous_model() below are DataSource overrides returning
  // empty/null because SessionDocument never populated these fields (only
  // SigSession holds the live copies). See view.cpp comment near line 2625.
  // (purify-architecture-concepts Task 10) get_decoder_model() was removed
  // from the DataSource interface entirely — DecoderModel now lives in the
  // View layer (pv::view) and is owned by ProtocolDock.

  std::vector<std::shared_ptr<SignalModel>> &get_signal_models() override;
  std::vector<std::shared_ptr<SpectrumStack>> &get_spectrum_stacks() override;
  std::shared_ptr<MathStack> get_math_stack() override;
  LissajousModel *get_lissajous_model() override;
  uint64_t cur_snap_samplerate() override;
  uint64_t cur_samplelimits() override;
  double cur_sampletime() override;
  double cur_snap_sampletime() override;
  data::Snapshot *get_snapshot(int type) override;

  // Task D6: DataSource facade/business overrides — stubs returning
  // defaults because SessionDocument does not own the live session state
  // (SigSession is the single source of truth). Only SigSession performs
  // real work for these; the View layer routes through DataSource so it
  // does not reach into the SigSession facade directly.
  double cur_view_time() override;
  int get_map_zoom() override;
  double get_logic_data_view_time() override;
  bool is_repeating() override;
  bool is_instant() override;
  bool have_view_data() override;
  bool is_working() override;
  bool add_decoder(srd_decoder *const dec, bool silent, DecoderStatus *dstatus,
                   std::list<decode::Decoder *> &sub_decoders,
                   std::shared_ptr<DecoderStack> &out_stack,
                   SessionDocument *doc = nullptr) override;
  void remove_decoder_by_key_handel(void *handel,
                                    SessionDocument *doc = nullptr) override;
  void rst_decoder_by_key_handel(void *handel,
                                 SessionDocument *doc = nullptr) override;
  void clear_all_decoder(bool bUpdateView = true) override;
  void start_all_decode_tasks() override;
  void update_dso_data_scale() override;

  // --- Signal config forwarding (delegated to SignalConfigStore) ---
  // signal_config_to_json/from_json wrap the store's version and merge in
  // triggerConfig from _trigger_config to keep .pxc format unchanged.
  QJsonObject signal_config_to_json() const;
  void signal_config_from_json(const QJsonObject &obj);
  void save_signal_config(
      const std::vector<std::shared_ptr<SignalModel>> &signal_models = {},
      const ChannelLayoutMap &channel_layout = {},
      const ChannelColourMap &channel_colours = {}) {
    _signal_config_store->save_signal_config(signal_models, channel_layout,
                                             channel_colours);
  }
  void apply_signal_config() { _signal_config_store->apply_signal_config(); }
  // 布局唯一权威（顺序/几何/解码器布局）—— Core data 层持有，View 只读镜像。
  SignalLayoutModel &layout_model() {
    return _signal_config_store->layout_model();
  }
  const SignalLayoutModel &layout_model() const {
    return _signal_config_store->layout_model();
  }
  void apply_pending_config() {
    _signal_config_store->apply_pending_config();
  }

  // --- decoder layout（per-tab，随 signal_config JSON 一起序列化）---
  // 合并 View 采集的解码行几何；已登记键的 view_index 以 layout_model() 为准。
  void save_decoder_layout(const DecoderLayoutMap &layout) {
    _signal_config_store->save_decoder_layout(layout);
  }
  const DecoderLayoutMap &get_decoder_layout() const {
    return _signal_config_store->get_decoder_layout();
  }
  void decoder_layout_remove_at(int index) {
    _signal_config_store->decoder_layout_remove_at(index);
  }
  void decoder_layout_clear() { _signal_config_store->decoder_layout_clear(); }

  bool has_signal_config() const {
    return _signal_config_store->has_signal_config();
  }
  bool has_pending_config() const {
    return _signal_config_store->has_pending_config();
  }
  const SignalConfig &get_signal_config() const {
    return _signal_config_store->get_signal_config();
  }
  // For TabContext to restore trig_type after reload (replaces friend access).
  const std::vector<ChannelConfig> &get_channels() const {
    return _signal_config_store->get_channels();
  }
  // For TabContext to save pending config (replaces friend access).
  void set_pending_config(const SignalConfig &cfg) {
    _signal_config_store->set_pending_config(cfg);
  }
  SignalConfigStore *signal_config_store() {
    return _signal_config_store.get();
  }

  // --- 数据模型重构步骤2：SignalModel 列表归文档所有 ---
  // 每个文档拥有自己的模型列表（切 tab 时模型对象随文档保活，零重建——
  // 取代旧"阶段11 stash/take 搬运"机制）。SigSession 的全局访问器转发到
  // 活动文档（SessionStateContext::signal_models），因此"全局活动列表 =
  // 活动文档的列表"是不变量；本文档非活动时，其列表仍随文档存活。
  //
  // 注意：DataSource::get_signal_models() override 仍保持空 stub（见下方
  // get_signal_models 注释与 view_signal_sync.cpp on_signals_changed 的
  // document_snapshot_source 裁决警示）——消费方必须经 SigSession 或直接
  // 调用 signal_models()，绝不能经 document_snapshot_source() 读模型。
  std::vector<std::shared_ptr<SignalModel>> &signal_models() {
    return _signal_models;
  }
  std::vector<std::shared_ptr<SignalModel>> signal_models_snapshot() const {
    std::shared_lock<std::shared_mutex> lk(_signal_models_mutex);
    return _signal_models;
  }
  // 锁纪律与 SigSession 相同：读（decode/save 线程）持 shared_lock，
  // 写（init_signals/reload，UI 线程）持 unique_lock。
  std::shared_mutex &signal_models_mutex() { return _signal_models_mutex; }

  // --- Owning device handle (phase 2) ---
  // The device this document's data came from. For file-loaded tabs (.pxl /
  // imported VCD/CSV/...) this is the virtual session device handle; for
  // live-capture tabs it is the hardware/demo handle. The handle is recorded
  // so the document is self-describing: closing the tab can release exactly
  // its own device instead of relying on a global "previous device" hack.
  // NULL_HANDLE means no specific device (e.g. an empty freshly-created tab).
  inline ds_device_handle device_handle() const { return _device_handle; }
  inline void set_device_handle(ds_device_handle h) { _device_handle = h; }

  // --- Device-keyed data slot (rebind model) ---
  // True when this document is the persistent data slot of a file device
  // (.pxl load / input-module import). File-device slots are the pool entries
  // of the device-keyed data pool: their snapshots + decoder stacks are pinned
  // for the device's lifetime and survive device switches (DocumentRegistry::
  // find_file_device_document routes by device_handle). Hardware/demo tabs
  // keep the legacy per-tab capture document semantics (slot flag stays false
  // — captures may clobber them, which is the existing per-generation model).
  inline bool is_file_device_slot() const { return _file_device_slot; }
  inline void set_file_device_slot(bool b) { _file_device_slot = b; }

  inline const data::TriggerConfig &trigger_config() const override {
    return _trigger_config;
  }
  inline data::TriggerConfig &trigger_config() { return _trigger_config; }
  void set_trigger_config(const data::TriggerConfig &cfg);

private:
  // shared_ptr members: enable zero-copy ownership sharing with SessionData.
  // clear() resets these to nullptr; get_active_*() returns nullptr when reset.
  // Callers that check has_data() first are safe — has_data() returns false
  // when all shared_ptrs are null or point to empty snapshots.
  std::shared_ptr<LogicSnapshot> _logic;
  std::shared_ptr<AnalogSnapshot> _analog;
  std::shared_ptr<DsoSnapshot> _dso;

  // Deferred-release: when share_from_* replaces _logic/_analog/_dso, the OLD
  // shared_ptrs are moved here (not immediately released). This keeps the old
  // snapshots alive until clear_pending_release() is called, which the View
  // does AFTER rebinding its raw signal pointers to the new snapshots. Without
  // this, a paint event between share_from_* and set_data_document would
  // dereference a dangling pointer (use-after-free).
  std::shared_ptr<LogicSnapshot> _pending_logic;
  std::shared_ptr<AnalogSnapshot> _pending_analog;
  std::shared_ptr<DsoSnapshot> _pending_dso;
  uint64_t _samplerate;
  uint64_t _samplelimits;
  uint64_t _trigger_pos;
  std::vector<std::shared_ptr<DecoderStack>> _decoder_stacks;
  // 串行化对 _decoder_stacks 的并发清除（设备切换时 MCP worker 线程与 GUI
  // 主线程会同时 clear；见 clear_decoder_stacks() 注释）。
  mutable std::mutex _stacks_mutex;
  // Dead storage removed (purify-architecture-concepts Task 1):
  // _decoder_model / _signal_models / _spectrum_stacks / _math_stack /
  // _lissajous_model were never populated (only clear()-ed) and shadowed the
  // live copies in SigSession. The DataSource get_* overrides above now return
  // empty/null literals. set_decoder_model (zero callers) was deleted.
  std::unique_ptr<SignalConfigStore> _signal_config_store;
  data::TriggerConfig _trigger_config;
  ds_device_handle _device_handle = NULL_HANDLE;   // phase 2: owning device
  // Rebind model: file-device data pool slot tag (see is_file_device_slot).
  bool _file_device_slot = false;
  std::atomic<SessionState> _state{SessionState::Idle}; // per-tab 状态机(阶段3a)，跨线程原子访问
  // 数据模型重构步骤2：本文档拥有的 SignalModel 列表（原阶段11 stash 字段
  // 转正）。模型对象跨 tab 保活；随文档销毁而释放。
  std::vector<std::shared_ptr<SignalModel>> _signal_models;
  mutable std::shared_mutex _signal_models_mutex;
};

} // namespace data
} // namespace pv

#endif // PXVIEW_PV_DATA_SESSIONDOCUMENT_H
