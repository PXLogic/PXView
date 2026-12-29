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

#include <libsigrokdecode.h>
#include <libusb.h>
#include <libsigrok/libsigrok.h>
#include <glib.h>
#include <memory>

#include "pv/session/sigsession.h"

#include "pv/core/filterprocessor.h"
#include "pv/core/thread_naming.h"
#include "pv/core/runtime_metrics.h"
#include "pv/core/decodetaskmanager.h"
#include "pv/core/datafeedparser.h"
#include "pv/core/documentregistry.h"
#include "pv/core/capturemanager.h"
#include "pv/core/measurecalculator.h"  // Task C1.5: MeasureCalculator::compute
#include "pv/core/measure_format.h"     // core::kAdcScale / convert_voltage
#include "pv/data/snapshot/analogsnapshot.h"
#include "pv/data/decode/decoder.h"
#include "pv/data/decode/row.h"
#include "pv/data/stack/decoderstack.h"
#include "pv/data/cache/disk_cache_config.h"
#include "pv/data/snapshot/dsosnapshot.h"
#include "pv/data/stack/lissajousmodel.h"
#include "pv/data/binary_name_hints.h"
#include "pv/data/csv_header_hints.h"
#include "pv/data/snapshot/logicsnapshot.h"
#include "pv/data/sr_options.h"
#include "pv/data/stack/mathstack.h"
#include "pv/data/document/sessionsnapshot.h"
#include "pv/data/document/sessiondocument.h"
#include "pv/data/model/signalmodel.h"
#include "pv/data/stack/spectrumstack.h"
#include "pv/interface/events.h"

#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QObject>
#include <QString>
#include <QJsonObject>
#include <QJsonValue>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <algorithm>
#include <cstring>
#include <cstdlib>
#include <cstdarg>
#include <functional>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <sys/stat.h>

#include "pv/config/appconfig.h"
#include "pv/data/decode/decoderstatus.h"
#include "pv/base/pxvdef.h"
#include "pv/base/log.h"
#include "pv/base/perf.h"
#include "pv/core/langresource.h"
#include "pv/utility/path.h"

// Upstream libsigrok 0.6.0 is now the sole libsigrok (fork + bridge removed).
// All ds_* fork APIs are replaced by sr_* upstream APIs.

namespace pv {

// --- Dispatch helpers (forward to SessionStateContext) ---
// These were migrated to SessionStateContext in modernize-core-layer-radical
// phase 1. SigSession retains the methods for backward compat with View/API
// callers, but just forwards to _state.

void SigSession::data_updated() { _state->data_updated(); }
void SigSession::set_receive_data_len(quint64 len) { _state->set_receive_data_len(len); }
void SigSession::receive_header() { _state->receive_header(); }
void SigSession::cur_snap_samplerate_changed() { _state->cur_snap_samplerate_changed(); }
void SigSession::frame_began() { _state->frame_began(); }
void SigSession::frame_ended() { _state->frame_ended(); }
void SigSession::update_capture() { _state->update_capture(); }
void SigSession::repeat_hold(int percent) { _state->repeat_hold(percent); }
void SigSession::receive_trigger(quint64 trigger_pos) { _state->receive_trigger(trigger_pos); }
void SigSession::show_wait_trigger() { _state->show_wait_trigger(); }
void SigSession::signals_changed() { _state->signals_changed(); }
void SigSession::session_error() { _state->session_error(); }
void SigSession::delay_prop_msg(QString strMsg) { _state->delay_prop_msg(strMsg); }

// _empty_decoder_stacks static member removed: SessionStateContext now hosts
// its own file-static _empty_decoder_stacks (see sessionstatecontext.cpp) and
// exposes it via get_decoder_stacks(). SigSession::get_decoder_stacks forwards.

SigSession::SigSession() {
  _decoder_pannel = nullptr;

  // SessionStateContext owns all shared mutable state (mutexes, signal models,
  // device agent, view/capture data, atomic flags, trigger config, etc.).
  // Its constructor initializes _sampling_mutex/_data_mutex (via make_unique),
  // _data_list (with 2 SessionData entries), _view_data/_capture_data (both
  // pointing to _data_list[0]), and all bool/atomic/numeric fields with their
  // default values.
  _state = std::make_unique<core::SessionStateContext>();

  // 阶段6：执行缓冲（CaptureBuffers）在 _state 之后立即创建并注入——
  // CaptureManager 为执行层所有者，SessionStateContext 仅转发。
  // 生命周期：_buffers 声明在 _state/_capture_manager 之后，析构早于二者；
  // 二者析构路径均不再访问缓冲（原 ~SessionStateContext 的清理已随迁移删除）。
  _buffers = std::make_unique<core::CaptureBuffers>();
  _state->attach_buffers(_buffers.get());

  // EventBus must be constructed before add_event_listener(this), since
  // add_event_listener forwards to _event_bus. All typed event dispatch goes
  // through broadcast<T>() / broadcast_sync<T>() / broadcast_async<T>().
  _event_bus = std::make_unique<core::EventBus>();
  _state->set_event_bus(_event_bus.get());
  // Register event handlers via subscribe<T>() (replaces IEventListener).
  // 命令/通知拆分（2026-09-16）：DeviceOptionsUpdated 已改为纯通知事件，
  // SigSession 不再订阅它触发 reload() —— 状态转换由广播方显式调用
  // apply_device_options() 命令完成（事件描述"已发生的事"，订阅者不得
  // 借事件执行状态转换）。历史实现（on_device_options_updated -> reload）
  // 使 GUI 订阅者隐式依赖"另一订阅者先跑完"，只能靠 singleShot(0) 时序
  // 补偿，已随拆分移除。
  _event_subscriptions.push_back(
      _event_bus->subscribe<interface::TrigNextCollect>(
          [this](const interface::TrigNextCollect &) { on_trig_next_collect(); }));
  _event_subscriptions.push_back(
      _event_bus->subscribe<interface::RevEndPacket>(
          [this](const interface::RevEndPacket &) { on_rev_end_packet(); }));
  _event_subscriptions.push_back(
      _event_bus->subscribe<interface::CopyToDocDone>(
          [this](const interface::CopyToDocDone &) { on_copy_to_doc_done(); }));
  _event_subscriptions.push_back(
      _event_bus->subscribe<interface::DeviceSpeedNotMatch>(
          [this](const interface::DeviceSpeedNotMatch &) { on_device_speed_not_match(); }));
  _event_subscriptions.push_back(
      _event_bus->subscribe<interface::SessionStopped>(
          [this](const interface::SessionStopped &) { on_session_stopped_event(); }));
  _event_subscriptions.push_back(
      _event_bus->subscribe<interface::DecodeDone>(
          [this](const interface::DecodeDone &) { on_decode_done_event(); }));
  _event_subscriptions.push_back(
      _event_bus->subscribe<interface::EndCollectWorkPrev>(
          [this](const interface::EndCollectWorkPrev &) { on_end_collect_work_prev(); }));
  _event_subscriptions.push_back(
      _event_bus->subscribe<interface::CollectStart>(
          [this](const interface::CollectStart &) { on_collect_start(); }));
  _device_rescan_gate = std::make_unique<core::DeviceRescanGate>(
      _event_bus.get(), [this]() { return _state->is_working(); },
      [this]() {
        pxv_info("Hotplug: running deferred device rescan");
        rescan_and_notify_arrival_();
      });
  // NOTE: no subscription for GlitchFilterCompleted / SignalInvertCompleted /
  // *Cleared. The decode replay those events used to trigger is a state
  // transition, and per the Command/Notice split (AGENTS.md) it must be an
  // explicit command issued by FilterProcessor BEFORE the notice is broadcast
  // — see ISessionCoordination::restart_decode_tasks(). Subscribing here would
  // put the mutation back inside a notice handler.

  // Managers are constructed after _event_bus (they hold a raw pointer to it)
  // and after _state (they hold a raw pointer to it). FilterProcessor accesses
  // _state->view_data(), which is already initialized by SessionStateContext's
  // constructor.
  _filter_processor = std::make_unique<core::FilterProcessor>(_event_bus.get(),
                                                              _state.get(),
                                                              _state.get());
  _decode_task_manager = std::make_unique<core::DecodeTaskManager>(
      _event_bus.get(), _state.get(), _state.get());
  _data_feed_parser = std::make_unique<core::DataFeedParser>(_event_bus.get(),
                                                              _state.get(),
                                                              _state.get());
  _document_registry = std::make_unique<core::DocumentRegistry>(
      _event_bus.get(), _state.get(), _state.get());
  // CaptureManager owns the capture lifecycle + DsTimer instances + the
  // _is_instant / _clt_mode / _data_lock / _repeat_intvl / _dso_packet_count
  // / _disk_cache_config state. Constructed after _document_registry because
  // action_start_capture calls _document_registry->acquire_capture_owner().
  _capture_manager = std::make_unique<core::CaptureManager>(_event_bus.get(),
                                                             _state.get(),
                                                             _state.get(),
                                                             _buffers.get());
  // 阶段5：采集执行门面——GUI/pxviewd/MCP 的提交统一经此（串行策略）。
  _capture_engine = std::make_unique<core::CaptureEngine>(*_capture_manager);

  // Inject manager back-pointers into _state so cross-manager helpers
  // (decode_traces / attach_data_to_signal / sync_trigger_to_libsigrok /
  // clear_all_decode_task2 / etc.) can dispatch to the right manager.
  _state->set_capture_manager(_capture_manager.get());
  _state->set_decode_task_manager(_decode_task_manager.get());
  _state->set_data_feed_parser(_data_feed_parser.get());
  _state->set_document_registry(_document_registry.get());
  _state->set_filter_processor(_filter_processor.get());

  // DataFeedParser needs typed access to CaptureManager / DecodeTaskManager
  // for state queries. These are injected directly (not via ISessionCoordination,
  // which stays concrete-free) so the parser no longer pulls concrete manager
  // types through the coordination interface.
  _data_feed_parser->set_managers(_capture_manager.get(), _decode_task_manager.get());

  _state->device_agent().set_callback(this);
  // Wire the datafeed callback so DeviceAgent registers it with sr_session
  // when open_by_handle creates the session. The callback trampoline lives
  // on DataFeedParser (static method); user_data is the parser instance.
  _state->device_agent().set_datafeed_callback(
      &core::DataFeedParser::data_feed_callback_ex,
      _data_feed_parser.get());

  // P1: decode-notify batch timer. Created here (main thread) so the QTimer
  // has main-thread affinity even though request_decode_notify() is called
  // from decode worker threads. Single-shot 100ms: on timeout the pending
  // DecoderStacks are drained and each gets its new_decode_data() posted.
  // SigSession is NOT a QObject, so the QTimer is parentless and owned by
  // unique_ptr (same pattern as reconnect_timer_); it is stopped+reset in
  // ~SigSession before _event_bus is torn down.
  _notify_batch_timer = std::make_unique<QTimer>();
  _notify_batch_timer->setSingleShot(true);
  _notify_batch_timer->setInterval(100);
  // QObject::connect (qualified: sigsession.cpp pulls in winsock.h via
  // libusb.h, which shadows the unqualified Qt `connect` with ::connect()).
  QObject::connect(_notify_batch_timer.get(), &QTimer::timeout,
                   _notify_batch_timer.get(),
                   [this]() { on_notify_batch_timeout(); });
}

SigSession::SigSession(SigSession &o) { (void)o; }

SigSession::~SigSession() {
  // Join any background file import thread before destroying state.
  // The import thread accesses the sdi and sr_session through DeviceAgent.
  wait_for_import_complete_();

  // A3 fix: ensure Close() has been called so background threads (decode/copy/
  // glitch_filter/signal_invert) are joined before we destroy _state.
  // Close() is idempotent (_bClose guard), so calling it here is safe even
  // if already called via uninit().
  Close();

  // Stop the reconnect watchdog timer (if active) before _event_bus is
  // torn down. QTimer has nullptr parent (SigSession is NOT a QObject), so
  // unique_ptr manages its lifetime. stop() ensures no in-flight timer
  // events race teardown; reset() deletes the QTimer.
  if (reconnect_timer_) {
    reconnect_timer_->stop();
    reconnect_timer_.reset();
  }

  // P1: stop + release the decode-notify batch timer. The armed gate is set
  // so no further cross-thread arm posts (capturing `this`) can be queued
  // after teardown; the pending queue is cleared (stacks' shared_ptrs dropped
  // — the stacks themselves are owned by documents/DecodeTaskManager, so this
  // never frees a stack, just releases our batch reference).
  _notify_batch_timer_armed.store(true, std::memory_order_release);
  if (_notify_batch_timer) {
    _notify_batch_timer->stop();
    _notify_batch_timer.reset();
  }
  {
    std::lock_guard<std::mutex> lock(_notify_mutex);
    _pending_notify.clear();
  }

  // Subscriptions auto-unsubscribe via RAII (vector<Subscription> destructor).

  // _state destructor clears _data_list entries. Managers (unique_ptrs) are
  // destroyed before _state due to reverse declaration order in sigsession.h,
  // so manager back-pointers in _state are already dangling-but-unused by the
  // time _state is destroyed.
}

// libsigrok log callback: forward sr_err/sr_warn/sr_info/sr_dbg into PXView's
// xlog system so driver-internal failures (e.g. fx2lafw_dev_open libusb errors,
// firmware version mismatch, interface claim failures) are visible in PXView.log.
// Without this, sr_err output goes to stderr and is invisible in a GUI app,
// leaving only "sr_dev_open failed" with no root cause.
static int sigrok_log_callback(void *cb_data, int loglevel,
                               const char *format, va_list args)
{
  (void)cb_data;
  std::string buf;
  buf.resize(1024);
  const int len = std::vsnprintf(&buf[0], buf.size(), format, args);
  if (len > 0)
    buf.resize(static_cast<size_t>(len));
  else
    buf.clear();
  // Strip trailing newline added by sr_log_v_printf to keep xlog format clean.
  while (!buf.empty() && (buf.back() == '\n' || buf.back() == '\r'))
    buf.pop_back();

  // 过滤 libsigrok hwdriver.c 中 "Option 'xxx' not available" 的 sr_err 噪音。
  // 上游 sr_config_get/sr_config_set 在 key 不被设备支持时返回 SR_ERR_ARG 并
  // 打印此 sr_err，属于正常情况（PXView 的 get_config/set_config 已静默处理
  // SR_ERR_ARG），但 libsigrok 内部的 sr_err 仍会输出到日志。降级为 debug。
  if (loglevel == SR_LOG_ERR &&
      buf.find("not available for this device instance") != std::string::npos) {
    pxv_dbg("sr: %s", buf.c_str());
    return 0;
  }

  // 过滤 asix-omega-rtm-cli 驱动扫描时的外部进程执行失败噪音
  // （该驱动尝试执行 omegartmcli 外部进程，不存在时正常失败）
  if (loglevel == SR_LOG_ERR &&
      buf.find("Cannot execute RTM CLI process") != std::string::npos) {
    pxv_dbg("sr: %s", buf.c_str());
    return 0;
  }

  switch (loglevel) {
    case SR_LOG_ERR:
      pxv_err("sr: %s", buf.c_str());
      break;
    case SR_LOG_WARN:
      pxv_warn("sr: %s", buf.c_str());
      break;
    case SR_LOG_INFO:
      pxv_info("sr: %s", buf.c_str());
      break;
    case SR_LOG_DBG:
    case SR_LOG_SPEW:
      pxv_dbg("sr: %s", buf.c_str());
      break;
    default:
      break;
  }
  return 0;
}

// libusb windows hotplug backend log callback — routes libusb hotplug debug
// messages (WM_DEVICECHANGE, device matching, usbi_hotplug_notification, etc.)
// into PXView's xlog so they're visible in PXView.log. Without this, the
// messages go to OutputDebugStringW/stderr which are invisible in MSYS.
// level: 0=info, 1=warn, 2=err. msg is fully formatted with trailing newline.
// Windows-only: the windows_hotplug_set_log_cb symbol exists only in the
// libusb event-abstraction-v4 fork's windows_hotplug.c. On Linux/macOS with
// system libusb, hotplug uses native backends (udev/IOKit) that log via the
// standard libusb_set_log_cb path — no separate hotplug log callback needed.
#ifdef _WIN32
extern "C" {
using windows_hotplug_log_cb_t = void (*)(int level, const char *msg);
void windows_hotplug_set_log_cb(windows_hotplug_log_cb_t cb);
}
extern "C" void pxv_hotplug_log_cb(int level, const char *msg)
{
  if (!msg)
    return;
  // Suppress info-level hotplug messages (initial scan, polling, etc.) to
  // keep PXView.log clean. Only forward warnings and errors.
  if (level == 0)
    return;
  // Strip trailing newline (xlog adds its own).
  std::string buf(msg);
  if (buf.size() > 599)
    buf.resize(599);
  while (!buf.empty() && (buf.back() == '\n' || buf.back() == '\r'))
    buf.pop_back();
  switch (level) {
    case 2: pxv_err("libusb-hotplug: %s", buf.c_str()); break;
    case 1: pxv_warn("libusb-hotplug: %s", buf.c_str()); break;
    default: break;
  }
}
#endif

// libusb global log callback — routes ALL libusb log messages (usbi_dbg,
// usbi_err, usbi_warn, usbi_info) into PXView's xlog. This covers the entire
// libusb core (transfer handling, device enumeration, etc.), not just the
// hotplug module. Without this, libusb debug output goes to
// OutputDebugStringW/stderr which are invisible in MSYS.
// Maps libusb_log_level to pxv_* severity.
extern "C" void pxv_libusb_log_cb(libusb_context *ctx,
                                   enum libusb_log_level level,
                                   const char *str)
{
  (void)ctx;
  if (!str)
    return;
  // Strip trailing newline (xlog adds its own).
  std::string buf(str);
  if (buf.size() > 699)
    buf.resize(699);
  while (!buf.empty() && (buf.back() == '\n' || buf.back() == '\r'))
    buf.pop_back();
  switch (level) {
    case LIBUSB_LOG_LEVEL_ERROR:
      pxv_err("libusb: %s", buf.c_str());
      break;
    case LIBUSB_LOG_LEVEL_WARNING:
      pxv_warn("libusb: %s", buf.c_str());
      break;
    case LIBUSB_LOG_LEVEL_INFO:
      pxv_info("libusb: %s", buf.c_str());
      break;
    default:
      pxv_info("libusb-dbg: %s", buf.c_str());
      break;
  }
}

bool SigSession::init() {
  // Upstream libsigrok 0.6.0 initialization (sole libsigrok after fork removal).
  // sr_init creates the sr_context which holds the libusb_context, driver list,
  // and resource hooks. The datafeed callback is registered per-session in
  // start_capture via sr_session_datafeed_callback_add.
  if (sr_init(&_sr_ctx) != SR_OK) {
    pxv_err("PXView run ERROR: libsigrok init failed.");
    return false;
  }

  // Forward libsigrok internal logs (sr_err/sr_warn/sr_info/sr_dbg) into
  // PXView's xlog so driver failures are observable in PXView.log.
  // 临时调到 SR_LOG_INFO 诊断 pxlogic 采集无数据问题:
  // 需要 usb_wr_reg/transfer/receive_transfer 的 sr_info 日志。
  // 修复后改回 SR_LOG_WARN 过滤 sr_dbg/sr_info 噪音。
  sr_log_callback_set(sigrok_log_callback, nullptr);
  sr_log_loglevel_set(SR_LOG_INFO);

  // Diagnostic: log every firmware search path libsigrok will consult, so
  // "Failed to locate 'fx2lafw-cypress-fx2.fw'" can be cross-checked against
  // this list. PulseView finds the same file in <appdir>/share/sigrok-firmware,
  // so the question is whether g_get_system_data_dirs() returns that path.
  GSList *fw_paths = sr_resourcepaths_get(SR_RESOURCE_FIRMWARE);
  pxv_info("libsigrok firmware search paths:");
  for (GSList *p = fw_paths; p; p = p->next) {
    pxv_info("  -> %s", p->data ? reinterpret_cast<const char*>(p->data) : "(nullptr)");
  }
  g_slist_free_full(fw_paths, g_free);

  pxv_info("libsigrok initialized (upstream 0.6.0, sole library)");

  // Register the libusb global log callback so ALL libusb log messages
  // (usbi_dbg/usbi_err/usbi_warn/usbi_info) are routed into PXView.log via
  // pxv_info/pxv_warn/pxv_err. This covers the entire libusb core (transfer
  // handling, device enumeration, hotplug dispatch), not just the hotplug
  // module. Without this, libusb debug output goes to OutputDebugStringW
  // which is invisible in MSYS. Must be set before sr_listen_hotplug so even
  // initial-scan logs are captured.
  // LIBUSB_LOG_LEVEL_NONE: disable libusb core logging (hotplug backend
  // still logs via windows_hotplug_set_log_cb). Change to
  // LIBUSB_LOG_LEVEL_INFO/WARNING for diagnostics.
  libusb_set_log_cb(nullptr, pxv_libusb_log_cb, LIBUSB_LOG_CB_GLOBAL);
  libusb_set_debug(nullptr, LIBUSB_LOG_LEVEL_NONE);

  // 首次扫描所有驱动，缓存到 DeviceAgent。后续 get_device_list 复用缓存，
  // 避免在设备 dev_open 后重复 sr_driver_scan 导致 LIBUSB_ERROR_ACCESS。
  refresh_device_list();

  // Install the libusb windows hotplug log callback so hotplug backend
  // messages (WM_DEVICECHANGE, device matching, notification dispatch) are
  // routed into PXView.log via pxv_info/pxv_warn/pxv_err. The callback is
  // set before sr_listen_hotplug so even initial-scan logs are captured.
  // Windows-only: on Linux/macOS, hotplug uses native udev/IOKit backends
  // that log via the standard libusb_set_log_cb path above.
#ifdef _WIN32
  windows_hotplug_set_log_cb(pxv_hotplug_log_cb);
#endif

  // Register USB hotplug listener (libsigrok sr_listen_hotplug).
  // The callback runs on a libsigrok internal GThread; hotplug_cb_ forwards
  // to the main thread via QMetaObject::invokeMethod(Qt::QueuedConnection)
  // so on_hotplug_event_() can safely touch Qt objects / the EventBus.
  // sr_listen_hotplug returns SR_OK on success; non-fatal if unsupported.
  if (_sr_ctx) {
    int r = sr_listen_hotplug(_sr_ctx, &SigSession::hotplug_cb_, this);
    if (r == SR_OK) {
      pxv_info("Hotplug listener registered");
    } else {
      pxv_warn("Hotplug not available on this platform; manual refresh required");
    }
  }

  return true;
}

void SigSession::uninit() {
  this->Close();

  // Stop hotplug listener before tearing down sr_context. sr_close_hotplug
  // is idempotent (sr_exit internally calls it as well), so calling it here
  // ensures the callback will not fire during sr_exit teardown.
  if (_sr_ctx) {
    sr_close_hotplug(_sr_ctx);
  }

  // DeviceAgent owns sr_session; it is destroyed in release()/destructor.
  // Just tear down the sr_context here.
  if (_sr_ctx) {
    sr_exit(_sr_ctx);
    _sr_ctx = nullptr;
  }
}

bool SigSession::set_default_device(interface::DeviceChangeReason reason) {
  assert(!_state->is_saving());

  if (_state->is_working()) {
    pxv_info("SigSession::set_default_device()，The current device is working, "
             "now to stop it.");
    pxv_info("SigSession::set_default_device(), stop capture");
    stop_capture();
  }

  // Use the device list to pick the best device.
  int count = 0;
  int actived_index = -1;
  auto array = std::unique_ptr<ds_device_base_info[], decltype(&free)>(
      get_device_list(count, actived_index), &free);
  if (count < 1 || array == nullptr) {
    pxv_err("Error! Device list is empty, can't set default device.");
    return false;
  }

  // Try to find the last-used device by matching driver name + connection ID.
  // This is more stable than picking the last scanned device (USB scan order
  // is not guaranteed). Falls back to last scanned device if no match.
  const auto &devOpt = AppConfig::Instance().deviceOptions;

  // Determine fallback device: last scanned device that is NOT an input-module
  // device with empty channels. Input-module devices (VCD, CSV, binary) may
  // have been left in _file_sdi from a previous import that was released.
  // Their sdi may have nullptr channels (e.g., VCD whose header was never parsed,
  // or the sdi was freed and recreated). Selecting such a device causes
  // init_signals() to see channel_count=0, leaving the UI in a broken state.
  ds_device_handle dev_handle = 0;
  for (int i = count - 1; i >= 0; i--) {
    ds_device_handle h = array[i].handle;
    struct sr_dev_inst *sdi = _state->device_agent().find_sdi_by_handle(h);
    if (!sdi)
      continue;
    struct sr_dev_driver *drv = sr_dev_inst_driver_get(sdi);
    if (!drv) {
      // Input-module / virtual file device (VCD, CSV, .pxl import, ...).
      // NEVER pick it as the default device — the default must be a
      // demo/hardware device. Picking a file device here made
      // restore_previous_device()/close_file() during tab close switch INTO
      // the file device that was being closed (known historical footgun:
      // the async CurrentDeviceChanged then processed a dying device while
      // its tab/document were already torn down).
      pxv_info("set_default_device: skipping file/input-module device "
               "(handle=%llu)",
               (unsigned long long)h);
      continue;
    }
    dev_handle = h;
    break;
  }
  if (!dev_handle)
    dev_handle = (array.get() + count - 1)->handle; // ultimate fallback

  if (!devOpt.lastDeviceDriver.isEmpty()) {
    bool found = false;
    for (int i = 0; i < count; i++) {
      ds_device_handle h = array[i].handle;
      struct sr_dev_inst *sdi = _state->device_agent().find_sdi_by_handle(h);
      if (!sdi)
        continue;
      struct sr_dev_driver *drv = sr_dev_inst_driver_get(sdi);
      if (!drv || !drv->name)
        continue;
      QString driver_name = QString::fromLocal8Bit(drv->name);
      if (driver_name != devOpt.lastDeviceDriver)
        continue;

      // Driver name matches. If we also have a connection ID, match it too
      // (distinguishes multiple devices of the same model). If no connId
      // stored (old config), first match by driver name is fine.
      if (!devOpt.lastDeviceConnId.isEmpty()) {
        const char *cid = sr_dev_inst_connid_get(sdi);
        if (cid && devOpt.lastDeviceConnId == QString::fromLocal8Bit(cid)) {
          dev_handle = h;
          found = true;
          pxv_info("set_default_device: matched last device by driver=%s connId=%s",
                   drv->name, cid);
          break;
        }
      } else {
        dev_handle = h;
        found = true;
        pxv_info("set_default_device: matched last device by driver=%s (no connId)",
                 drv->name);
        break;
      }
    }
    if (!found) {
      pxv_info("set_default_device: last device driver '%s' not found, "
               "using last scanned device",
               devOpt.lastDeviceDriver.toUtf8().constData());
    }
  }

  if (set_device(dev_handle, reason)) {
    return true;
  }
  return false;
}

ds_device_handle SigSession::resolve_device_handle_by_identity(
    const QString &driver, const QString &connid) {
  if (driver.isEmpty())
    return NULL_HANDLE;

  int count = 0;
  int actived_index = -1;
  auto array = std::unique_ptr<ds_device_base_info[], decltype(&free)>(
      get_device_list(count, actived_index), &free);
  if (count < 1 || array == nullptr)
    return NULL_HANDLE;

  for (int i = 0; i < count; ++i) {
    const ds_device_handle h = array[i].handle;
    struct sr_dev_inst *sdi = _state->device_agent().find_sdi_by_handle(h);
    if (!sdi)
      continue;
    struct sr_dev_driver *drv = sr_dev_inst_driver_get(sdi);
    if (!drv || !drv->name)
      continue;  // input-module / 虚拟文件设备：不可作为 tab 的设备身份
    if (QString::fromLocal8Bit(drv->name) != driver)
      continue;

    const char *cid = sr_dev_inst_connid_get(sdi);
    const QString cur_conn = cid ? QString::fromLocal8Bit(cid) : QString();
    if (!connid.isEmpty() && cur_conn != connid)
      continue;  // 同型号的另一台设备

    pxv_info("resolve_device_handle_by_identity: driver=%s conn=%s -> handle=%llu",
             driver.toUtf8().constData(), cur_conn.toUtf8().constData(),
             (unsigned long long)h);
    return h;
  }

  pxv_warn("resolve_device_handle_by_identity: no available device for "
           "driver=%s conn=%s",
           driver.toUtf8().constData(), connid.toUtf8().constData());
  return NULL_HANDLE;
}

bool SigSession::device_identity_of_handle(ds_device_handle h, QString *driver,
                                           QString *connid) {
  if (h == NULL_HANDLE)
    return false;
  struct sr_dev_inst *sdi = _state->device_agent().find_sdi_by_handle(h);
  if (!sdi)
    return false;

  struct sr_dev_driver *drv = sr_dev_inst_driver_get(sdi);
  if (driver)
    *driver = (drv && drv->name) ? QString::fromLocal8Bit(drv->name) : QString();
  if (connid) {
    const char *cid = sr_dev_inst_connid_get(sdi);
    *connid = cid ? QString::fromLocal8Bit(cid) : QString();
  }
  return true;
}

bool SigSession::set_device(ds_device_handle dev_handle,
                            interface::DeviceChangeReason reason) {
  assert(!_state->is_saving());
  assert(!_state->is_working());
  assert(_event_bus && _event_bus->has_subscribers());

  // If a background file import (import_file Steps 5-7) is still running,
  // join it before releasing the current device. The import thread accesses
  // the sdi (via sr_input_send) that DeviceAgent::release() would free.
  wait_for_import_complete_();

  // modernize-core-layer-radical Task 11: pre-broadcast synchronously so
  // MainWindow can close modal dialogs / hide calibration / delete protocols
  // / reload the view BEFORE the old device is released below.
  // Caller (set_device) is on the main thread (user-initiated action).
  // Plan B Phase 1: broadcast_sync → broadcast_async.
  _event_bus->broadcast_async<interface::CurrentDeviceChangePrev>({});
  // Rebind model (device-keyed data pool): remember whether the OUTGOING
  // device is a file device. Its active document is a data-pool slot — its
  // snapshots + decoder stacks must survive the switch (they are restored on
  // switch-back via the pool routing), so the active-document decoder
  // clearing further below is skipped for file slots.
  const bool leaving_file_device =
      _state->device_agent().is_file() ||
      _state->device_agent().is_input_module();
  // 数据模型重构步骤5：执行租约仲裁。libsigrok 单 sr_session 执行流 = 采集
  // 执行全局独占（release 构建下替代 is_working 断言的显式运行时闸）。
  // 租约语义 = "当前活跃设备的执行权"，因此切换时必须【先交还旧设备的租约，
  // 再获取新设备的租约】——旧设备正是租约持有者，先 acquire 会把自己的旧
  // 租约误判为"忙"。demo/文件设备当前同样经由该租约（共用同一执行流）；
  // per-doc 设备实例化后按设备发放多份租约即可，接口不变。
  const ds_device_handle prev_handle = _state->device_agent().handle();
  _state->device_agent().release_execution_lease(prev_handle);
  if (!_state->device_agent().acquire_execution_lease(dev_handle)) {
    pxv_err("Switch device error: execution lease busy (held by handle %llu).",
            (unsigned long long)_state->device_agent().lease_holder());
    _event_bus->broadcast_async<interface::DeviceOpenFailed>({});
    return false;
  }
  // Release the old device.
  // destroy_file_device=false: a file device (.pxl / input-module import) is
  // owned by the tab that opened it, not by "whatever is active now". Freeing
  // it here made the device vanish from the device list on every tab switch
  // (and destroyed the channel metadata the tab still needed). Cleanup is
  // SigSession::close_file()'s job.
  _state->device_agent().release(false);
  // 数据模型重构步骤4：状态机归一 —— ST_INIT（执行层"新设备待配置"）仅在
  // 真正的设备身份变更（UserSelection 等非 TabSwitch）时复位。TabSwitch 是
  // "tab 恢复自己的设备"：显示层状态（ST_STOPPED = 有完整数据可显示）必须
  // 随 kept view_data/文档快照一起保留，否则恢复后的数据会被 ST_INIT 的
  // 显示语义否决（文件 tab 切回 demo tab 空白的根因之一）。
  if (interface::DeviceChangeReason::TabSwitch != reason)
    _state->set_device_status(ST_INIT);

  // Open the new device via DeviceAgent (handles sr_dev_open + channel setup).
  if (!_state->device_agent().open_by_handle(dev_handle, _sr_ctx)) {
    pxv_err("Switch device error!");
    // 数据模型重构步骤5：打开失败必须释放刚获取的执行租约，否则租约悬挂在
    // 一个不存在的设备上，后续所有 set_device 都会被"忙"拒绝。
    _state->device_agent().release_execution_lease(dev_handle);
    // Broadcast DeviceOpenFailed so MainWindow can show a user-facing message
    // ("Failed to open device: <reason>") instead of leaving the UI blank.
    // The old device was already released above and the new one never opened,
    // so _dev_handle is nullptr — without this event, the UI silently stays empty
    // and "_dev_handle is nullptr" warnings flood the log.
    //
    // 关键修复：release(false) 已经销毁旧设备上下文，若只弹窗就 return，
    // GUI 会停在「无设备实例」状态：DeviceOptionsDock::update_view() /
    // device_updated() 发现 binding 为空就把整个容器清空后 return，于是
    // 设备选项只剩一个标题（选择不存在的设备后界面整片空白的根因）。
    // 因此先把设备回滚到切换前的那一路（仍在设备列表中的才回滚），
    // 不行再退回默认设备，让 CurrentDeviceChanged 正常触发面板重建。
    // _recovering_device_switch 防止恢复目标自身也打开失败时无限递归。
    if (!_recovering_device_switch) {
      _recovering_device_switch = true;
      bool recovered = false;
      if (prev_handle != NULL_HANDLE && prev_handle != dev_handle &&
          _state->device_agent().find_sdi_by_handle(prev_handle)) {
        pxv_info("Switch device failed: restoring previous device handle=%llu",
                 (unsigned long long)prev_handle);
        recovered = set_device(prev_handle, reason);
      }
      if (!recovered) {
        pxv_info("Switch device failed: previous device unavailable, "
                 "falling back to default device");
        (void)set_default_device(reason);
      }
      _recovering_device_switch = false;
    }
    // 恢复过程中若恢复目标自身也失败，内层已处于 guard 内 —— 不重复弹窗，
    // 只由最外层这一次广播给出用户提示。
    if (!_recovering_device_switch)
      _event_bus->broadcast_async<interface::DeviceOpenFailed>({});
    return false;
  }

  _state->device_agent().update();
  set_collect_mode(COLLECT_SINGLE);

  if (_state->device_agent().is_file()) {
    std::string dev_name = pv::path::ToUnicodePath(_state->device_agent().name());
    pxv_info("Switch to file \"%s\" done.", dev_name.c_str());
    // [PX1-DEBUG] 问题1排查：pxl 加载后设备实际采样率/总样本数，用于核对光标时间轴。
    pxv_info("[PX1-DEBUG] file device loaded: samplerate=%llu limit_samples=%llu",
             (unsigned long long)_state->device_agent().get_sample_rate(),
             (unsigned long long)_state->device_agent().get_sample_limit());
  } else
    pxv_info("Switch to device \"%s\" done.",
             _state->device_agent().name().toUtf8().data());

  // Session-Centric 阶段1（止血）：TabSwitch 是"tab 恢复自己的设备"，
  // 不是设备身份变更。数据快照（zero-copy 属于 per-tab SessionDocument）、
  // SignalModel、解码栈全部归 tab 所有，切换时一律保留——把"摧毁重建"
  // 改为"恢复"。只有真正的设备身份变更（UserSelection 等）才走摧毁路径。
  const bool tab_switch = (reason == interface::DeviceChangeReason::TabSwitch);
  if (!tab_switch) {
  // 线程生命周期纪律：销毁解码栈前必须先等所有解码 worker 真正结束。
  // 仅 set stop 标志不够——worker 可能仍在其内部写注解/持有 shared_ptr，
  // 随即 clear_active_document_decoders() 销毁 DecoderStack 会触发 UAF/
  // 双重释放（页堆下即 in ~DecoderStack 的 _Sp_counted_base::_M_release
  // SIGSEGV，load_capture→set_device 必现）。rst_decoder/remove_decoder 已
  // 走 wait_for_task_finished；批量清理这里统一走 clear_all_decode_task2()
  // （stop 全部 + _decode_pool.wait_for_idle() + 清 _running_tasks）。
  _decode_task_manager->clear_all_decode_task2();

  // 问题2修复：设备切换只清活动文档的解码器，非活动文档（如 pxl 标签页
  // 的文档）的解码器保留，避免切换设备后历史文档被清空。
  // Rebind model：离开文件设备时活动文档是数据池槽（快照+解码栈随槽钉住，
  // 切回时原样恢复），绝不能清。
  if (!leaving_file_device)
    _document_registry->clear_active_document_decoders();

  _state->view_data()->clear();
  _state->capture_data()->clear();
  _state->set_capture_data(_state->view_data());
  // 数据模型重构步骤7：缓冲已清 → 数据代 Empty。
  _document_registry->reset_generation();

  // 架构修复：从 AppConfig 恢复 auto_apply 默认值。
  // 这样即使没有打开 .pxl 文件（如新建采集），auto_apply 勾选状态
  // 也能跨会话保留。per-channel 阈值随 .pxl 文件保存/恢复。
  _state->view_data()->_glitch_filter_auto_apply =
      AppConfig::Instance().deviceOptions.glitchAutoApply;
  _state->view_data()->_show_glitch_filter_overlay =
      AppConfig::Instance().deviceOptions.glitchShowOverlay;

  init_signals();
  } else {
    // TabSwitch：不销毁任何文档的解码栈（保留解码结果；不销毁即无 UAF，
    // 无需等待 worker——它们读的快照由 shared_ptr 保活，跑完自然结束）。
    // 也不清 view_data/capture_data、不重建 SignalModel——随后的
    // TabContext::apply_device_intent() 会 apply_signal_config()+reload()
    // 按本 tab 持久化配置重建模型，模型与设备通道自然匹配。
    pxv_info("set_device(TabSwitch): keep per-tab data/decoders/models intact");
  }

  set_cur_snap_samplerate(_state->device_agent().get_sample_rate());
  set_cur_samplelimits(_state->device_agent().get_sample_limit());

  // The current device changed.
  // 架构重构 Phase 1 + 演进：切换原因与设备 handle 随事件显式下发——
  // reason 供 GUI 裁决 profile 加载；handle 供消费方免查询全局活动设备
  // （为 per-tab DeviceSlot 演进铺路）。
  _device_change_reason = reason;
  _event_bus->broadcast_async<interface::CurrentDeviceChanged>({reason, dev_handle});

  return true;
}

// 方案A 的 save_current_device_handle/restore_previous_device 已删除
// （数据模型重构步骤5）：关闭文件 tab 的设备回退改由 close_file 的
// isCurrent 分支（set_default_device）+ 幸存 tab activate() 的 per-tab
// 设备恢复完成。

bool SigSession::set_file(QString name) {
  assert(!_state->is_saving());
  assert(!_state->is_working());

  std::string file_name = pv::path::ToUnicodePath(name);
  pxv_info("Load file: \"%s\"", file_name.c_str());

  // 架构修复：使用 sr_session_load_file_device 替代 sr_input_scan_file。
  // sr_input_scan_file 遍历 input_module_list，没有任何模块支持 zip 格式，
  // 导致 .pxl 文件加载必然失败（静默返回 false → 空白 tab）。
  // sr_session_load_file_device 内部调用 sr_session_load，通过 session_file.c
  // 解析 metadata/header 元数据，通过 session_driver.c 回放数据块。
  // libsigrok 同时支持两种格式：
  //   - upstream sigrok: version/metadata + data-N (打包格式)
  //   - PXView v3: header + L-<ch>/<n> (按通道分块, session_driver 自动交织)
  struct sr_dev_inst *sdi = sr_session_load_file_device(_sr_ctx, file_name.c_str());
  if (!sdi) {
    pxv_err("Load file error: sr_session_load_file_device failed for \"%s\"",
            file_name.c_str());
    return false;
  }

  // Register the file-loaded device with DeviceAgent and get its handle.
  ds_device_handle dev_handle =
      _state->device_agent().set_file_device(sdi, name);
  if (dev_handle == NULL_HANDLE) {
    pxv_err("Load file error: set_file_device returned NULL_HANDLE");
    return false;
  }

  // 架构修复：直接选中文件设备，不调用 set_default_device()。
  // set_default_device() 会匹配 lastDeviceDriver（通常是 demo），
  // 导致文件设备被忽略，选中了 demo 设备而非 virtual-session。
  if (!set_device(dev_handle)) {
    pxv_err("Load file error: set_device failed for file device");
    return false;
  }

  // Restore the original capture timestamp from the .pxl header.
  // session_file.c parses "trigger time" and stores it via
  // SR_CONF_SESSION_TIME. Without this, the session time defaults
  // to the current time, making default filenames (e.g. "-yyMMdd-hhmmss")
  // incorrect for file-loaded data.
  {
    int64_t file_time_ms = 0;
    if (_state->device_agent().get_config_int64(SR_CONF_SESSION_TIME, file_time_ms)
        && file_time_ms > 0) {
      _state->set_session_time(QDateTime::fromMSecsSinceEpoch(file_time_ms));
      _state->set_trig_time(QDateTime::fromMSecsSinceEpoch(file_time_ms));
    }
  }

  // 文件设备选中后，触发采集来回放数据。
  // exec_capture() -> device_agent.start() -> sr_session_start/run()
  // -> dev_acquisition_start -> stream_session_data/stream_pxv_session_data
  // 数据通过 datafeed 回调进入 DataFeedParser::feed_in_logic -> LogicSnapshot。
  if (!start_capture(false, _state->document_registry()->get_active_document())) {
    pxv_err("Load file error: start_capture failed for file device");
    return false;
  }

  return true;
}

QString SigSession::probe_import_format(const QString &file_name) const
{
  const std::string path = pv::path::ToUnicodePath(file_name);

  const struct sr_input *tmp_input = nullptr;
  if (sr_input_scan_file(path.c_str(), &tmp_input) != SR_OK || !tmp_input)
    return QString();

  const struct sr_input_module *imod = sr_input_module_get(tmp_input);
  const char *mod_id = imod ? sr_input_id_get(imod) : nullptr;
  const QString result = mod_id ? QString::fromUtf8(mod_id) : QString();
  sr_input_free(tmp_input);
  return result;
}

QVariantMap SigSession::import_option_prefill(const QString &file_name,
                                              const char *module_id) const
{
  QVariantMap prefill;

  // The device-derived guess is only for formats whose file says nothing about
  // itself (binary / chronovu-la8 / raw_analog). A self-describing format must
  // not be seeded: VCD's "numchannels" is a *maximum* (seeding it with the open
  // device's channel count drops signals from a wider capture), and its
  // samplerate comes from the file's timescale section unless the user asks to
  // overwrite it.
  const bool device_hints =
      data::sr_options::uses_device_metadata_hints(module_id);
  if (!device_hints && module_id) {
    pxv_info("Import file: module \"%s\" describes itself, no device prefill",
             module_id);
  }

  if (device_hints && _state->device_agent().have_instance()) {
    // Enabled logic channels of the device that happens to be open: a raw binary
    // file arriving here was most likely exported from that device. This is a
    // *hint* for the import options dialog, not a decision — the user can
    // override both values, which is what the previous auto-detect-only design
    // got wrong whenever the file came from a different device.
    int channels = 0;
    for (auto m : _state->signal_models()) {
      if (m->type() == SR_CHANNEL_LOGIC && m->enabled())
        channels++;
    }
    if (channels < 1)
      channels = 8;  // legacy fallback, matches binary.c DEFAULT_NUM_CHANNELS

    uint64_t rate = static_cast<uint64_t>(_state->device_agent().get_sample_rate());
    if (rate == 0)
      rate = 1000000;  // legacy fallback: binary.c defaults to 0 Hz

    prefill.insert(QStringLiteral("numchannels"), channels);
    prefill.insert(QStringLiteral("samplerate"),
                   QVariant::fromValue<qulonglong>(rate));
  }

  // The file name beats the device: it describes THIS file (PXView's binary
  // export writes "<n>ch-<rate>Hz" into it), while the device above only
  // describes what happens to be open. This also gives the headless/MCP path a
  // correct default when the caller passes no options at all. Same gate as the
  // device guess: the name block belongs to a raw export, so it must not be fed
  // to a format that carries its own channel/samplerate definitions.
  const data::binary_name_hints::Hints hints =
      data::binary_name_hints::parse(file_name);
  if (!hints.empty() && !device_hints) {
    pxv_info("Import file: ignoring name hints (channels=%d samplerate=%llu) "
             "for a self-describing format",
             hints.channels, static_cast<unsigned long long>(hints.samplerate));
  } else if (!hints.empty()) {
    pxv_info("Import file: name hints channels=%d samplerate=%llu",
             hints.channels, static_cast<unsigned long long>(hints.samplerate));
  }
  if (device_hints && hints.channels > 0)
    prefill.insert(QStringLiteral("numchannels"), hints.channels);
  if (device_hints && hints.samplerate > 0)
    prefill.insert(QStringLiteral("samplerate"),
                   QVariant::fromValue<qulonglong>(hints.samplerate));

  // A CSV exported by PXView (or by PulseView — same libsigrok csv.c) carries
  // its parameters in the comment block written by gen_header():
  //   "; Samplerate: 1 MHz" and "; Channels (32/39): D0, D1, ..."
  // The csv INPUT module only strips comment lines, it never reads them, so
  // without this the dialog falls back to the device guess above even though the
  // file itself states the sample rate. Reading the head of the file is cheap
  // and the parser refuses anything that is not a generated CSV.
  {
    QFile file(file_name);
    if (file.open(QIODevice::ReadOnly)) {
      const QByteArray head = file.read(4096);
      file.close();

      const data::csv_header_hints::Hints csv =
          data::csv_header_hints::parse(QString::fromUtf8(head));
      if (csv.channels > 0)
        prefill.insert(QStringLiteral("logic_channels"), csv.channels);
      if (csv.samplerate > 0)
        prefill.insert(QStringLiteral("samplerate"),
                       QVariant::fromValue<qulonglong>(csv.samplerate));
      if (!csv.empty()) {
        pxv_info("Import file: CSV header hints channels=%d samplerate=%llu",
                 csv.channels, static_cast<unsigned long long>(csv.samplerate));
      }
    }
  }

  return prefill;
}

bool SigSession::import_file(QString name, const QString &format_id,
                             GHashTable *input_options) {
  assert(!_state->is_saving());
  assert(!_state->is_working());

  std::string file_name = pv::path::ToUnicodePath(name);
  pxv_info("Import file: \"%s\"", file_name.c_str());

  // Step 1: Resolve the input module. An explicit id (the user picked a format
  // in the toolbar's import menu) wins over detection: the extension then
  // stops mattering, which is the only way to import e.g. a ".bin" file as
  // "binary" when another module also claims that extension.
  std::string mod_id_str;
  if (!format_id.isEmpty()) {
    mod_id_str = format_id.toStdString();
    pxv_info("Import file: using requested input module \"%s\"",
             mod_id_str.c_str());
  } else {
    // Detect format using sr_input_scan_file (aligned with PulseView).
    // sr_input_scan_file reads the file header and finds the best matching
    // input module. It creates a temporary sr_input with the header data
    // buffered in input->buf, but receive() has NOT been called yet.
    const struct sr_input *tmp_input = nullptr;
    int ret = sr_input_scan_file(file_name.c_str(), &tmp_input);
    if (ret != SR_OK || !tmp_input) {
      pxv_err("Import file error: sr_input_scan_file failed for \"%s\"",
              file_name.c_str());
      return false;
    }

    // Extract the module ID, then free the temporary input instance.
    // We create a fresh input below so we can control exactly when data
    // is fed to the module (the temp input has up to 4MB of pre-read data
    // in its buffer which complicates the feed sequence).
    const struct sr_input_module *imod = sr_input_module_get(tmp_input);
    const char *mod_id = imod ? sr_input_id_get(imod) : nullptr;
    if (!mod_id) {
      pxv_err("Import file error: cannot determine input module ID");
      sr_input_free(tmp_input);
      return false;
    }
    mod_id_str.assign(mod_id);
    sr_input_free(tmp_input);
  }

  // Step 2: Create a fresh input instance.
  // sr_input_new() calls the module's init() which creates the sdi.
  // For header-based formats (VCD, CSV, Saleae): sdi_ready is FALSE
  //   until enough header data is fed via sr_input_send().
  // For headerless formats (binary): sdi_ready is TRUE immediately.
  const struct sr_input_module *mod = sr_input_find(mod_id_str.c_str());
  if (!mod) {
    pxv_err("Import file error: sr_input_find failed for \"%s\"",
            mod_id_str.c_str());
    return false;
  }

  // Options: headerless formats (binary, chronovu-la8, raw analog) carry no
  // metadata, so the module's declared options are the only way to describe
  // the data. The view collects them in InputOutputOptions and hands the table
  // in as `input_options`; a programmatic caller (MCP / headless) passes none,
  // in which case the device-derived guess is used as a last resort so the
  // previous behaviour is preserved. The guess is never the only source of
  // truth any more — it only pre-fills that dialog.
  GHashTable *own_options = nullptr;
  GHashTable *use_options = input_options;
  if (!use_options) {
    const struct sr_option **mod_options = sr_input_options_get(mod);
    if (mod_options) {
      // Same prefill the dialog would have offered — honours the module's own
      // metadata (see import_option_prefill()) and the file name/hints.
      own_options = data::sr_options::make_option_table(
          mod_options, import_option_prefill(name, mod_id_str.c_str()));
      // Frees the module's static option array (and its default values).
      sr_input_options_free(mod_options);
      use_options = own_options;
    }
  }

  const struct sr_input *input = sr_input_new(mod, use_options);
  // Keep the confirmed sample rate for the device registration below: the table
  // is freed right here when this call built it (own_options), or by the caller
  // once this function returns, so `use_options` must not be read later.
  const uint64_t import_rate =
      data::sr_options::option_table_uint64(use_options, "samplerate");
  if (own_options)
    g_hash_table_destroy(own_options);
  if (!input) {
    pxv_err("Import file error: sr_input_new failed for \"%s\"",
            mod_id_str.c_str());
    return false;
  }

  // Step 3: Open file and feed data until the sdi becomes ready.
  // For header-based formats, the receive() function parses the header
  // (creates channels, sets sdi_ready=TRUE) WITHOUT sending any
  // datafeed packets — so this is safe to do before the session is
  // set up. After the header is parsed, remaining sample data stays
  // in input->buf unprocessed.
  // For headerless formats (binary), sdi_ready is TRUE immediately,
  // so the loop exits without feeding any data.
  // Use QFile for cross-platform Unicode path handling (g_fopen needs
  // glib/gstdio.h which is not reliably available on all platforms).
  // Allocated on the heap (shared_ptr) so the background thread can safely
  // outlive this stack frame — the lambda captures the shared_ptr by value.
  auto file = std::make_shared<QFile>(name);
  if (!file->open(QIODevice::ReadOnly)) {
    pxv_err("Import file error: cannot open file \"%s\"",
            file_name.c_str());
    sr_input_free(input);
    return false;
  }

  GString *chunk = g_string_sized_new(65536);
  struct sr_dev_inst *sdi = sr_input_dev_inst_get(input);

  while (!sdi) {
    qint64 n = file->read(chunk->str, 65536);
    if (n <= 0) {
      // EOF — check if sdi became ready on the last chunk
      sdi = sr_input_dev_inst_get(input);
      break;
    }
    chunk->len = n;
    sr_input_send(input, chunk);
    sdi = sr_input_dev_inst_get(input);
  }

  if (!sdi) {
    pxv_err("Import file error: could not determine device instance "
            "from input module \"%s\"", mod_id_str.c_str());
    g_string_free(chunk, TRUE);
    file->close();
    sr_input_free(input);
    return false;
  }

  pxv_info("Import file: input module \"%s\" ready, sdi=%p",
           mod_id_str.c_str(), reinterpret_cast<void*>(sdi));

  // Step 4: Register the input sdi with DeviceAgent and set up the
  // session (create sr_session, add device, register datafeed callback,
  // init_signals, broadcast CurrentDeviceChanged).
  // open_by_handle() handles nullptr-driver sdi by skipping sr_dev_open.
  ds_device_handle dev_handle =
      _state->device_agent().set_file_device(sdi, name);
  if (dev_handle == NULL_HANDLE) {
    pxv_err("Import file error: set_file_device returned NULL_HANDLE");
    g_string_free(chunk, TRUE);
    file->close();
    // sdi was NOT registered (set_file_device failed), so sr_input_free
    // is safe here — it frees the sdi along with the input.
    sr_input_free(input);
    return false;
  }

  // Publish the sample rate the user confirmed (or that was pre-filled) before
  // any data flows: the SamplingBar and the sample-depth box are rebuilt right
  // after the device goes active, while the module's SR_DF_META only arrives
  // with the first chunk — and a driver-less input sdi cannot be asked for it.
  // DataFeedParser::feed_in_meta() overwrites this later when the module reports
  // a rate of its own (e.g. VCD or CSV with timestamp columns).
  if (import_rate > 0)
    _state->device_agent().set_file_samplerate(import_rate);

  if (!set_device(dev_handle)) {
    pxv_err("Import file error: set_device failed for input device");
    g_string_free(chunk, TRUE);
    file->close();
    // The sdi was registered with DeviceAgent via set_file_device(),
    // so ownership has been transferred. Use sr_input_release_sdi() to
    // avoid freeing the sdi, then remove_device() to clean it up from
    // _file_sdi and free it properly via sr_dev_inst_free().
    sr_input_release_sdi(input);
    _state->device_agent().remove_device(dev_handle);
    return false;
  }

  // ========================================================================
  // Steps 5-7: Feed the remaining file data and finalise the import.
  //
  // ARCHITECTURE CHANGE: These steps now run on a background std::async
  // thread instead of the GUI main thread. The sr_input_send() loop reads
  // the entire file (potentially tens of MB for VCD/CSV/binary) and calls
  // the datafeed callback (DataFeedParser::data_feed_in) which appends
  // samples to the snapshot. Running this on the main thread blocked the
  // GUI for the entire duration; moving it to a background thread keeps
  // the UI responsive.
  //
  // Thread safety: DataFeedParser is already designed for non-main-thread
  // access — during normal hardware captures, the datafeed callback fires
  // on libsigrok's data-feed thread. The same locking (_state->data_mutex()
  // in DataFeedParser::data_feed_in) protects concurrent access from the
  // view's paint thread. The EventBus::broadcast_async calls made inside
  // DataFeedParser (DataUpdated, RevEndPacket) are safe from any thread.
  //
  // Lifecycle: _import_in_progress is set atomically before launching and
  // cleared by the background thread on exit. wait_for_import_complete_()
  // is called in set_device(), close_file(), and ~SigSession() to join the
  // thread before the device/sdi it references is released.
  // ========================================================================
  _import_in_progress.store(true, std::memory_order_release);

  // Capture the file name for error reporting and logging.
  std::string import_file_name = file_name;

  _import_future = std::async(std::launch::async,
      [this, input, chunk, file, import_file_name]() mutable {
        pv::core::set_current_thread_name("pxv-import");
        // Step 5: Process any remaining data in the input buffer.
        // After header parsing, sample data from the last chunk stays in
        // input->buf. Feeding an empty GString triggers receive() which
        // processes this data (now that the session is set up, datafeed
        // packets are properly routed to DataFeedParser).
        // For headerless formats (binary), input->buf is empty, so this
        // is a no-op except for sending the DF header packet.
        {
          GString *empty = g_string_new("");
          sr_input_send(input, empty);
          g_string_free(empty, TRUE);
        }

        // Step 6: Feed the rest of the file in chunks.
        // sr_input_send() calls the module's receive() which processes the
        // data and calls sr_session_send() — this directly invokes the
        // datafeed callback (DataFeedParser::data_feed_in) which appends
        // samples to the snapshot. No sr_session_run() is needed.
        while (true) {
          qint64 n = file->read(chunk->str, 65536);
          if (n <= 0)
            break;
          chunk->len = n;
          sr_input_send(input, chunk);
        }

        // Step 7: Signal end-of-data and release the input.
        // sr_input_end() flushes any buffered samples and sends SR_DF_END,
        // which triggers DataFeedParser's SR_DF_END handler: calls
        // capture_ended() on all snapshot types, sets device status to
        // ST_STOPPED, and broadcasts RevEndPacket (for LOGIC mode) which
        // swaps the capture/view buffer and kicks off decoders.
        //
        // Use sr_input_release_sdi() instead of sr_input_free() because the
        // sdi has been registered with DeviceAgent (via set_file_device +
        // open_by_handle). sr_input_free() would call sr_dev_inst_free() on
        // the sdi, causing a use-after-free when the async CurrentDeviceChanged
        // event later triggers reset_all_view() → DevMode::set_device() →
        // get_device_mode_list(), which accesses _di (the same sdi pointer).
        // sr_input_release_sdi() detaches the sdi from the input so it is NOT
        // freed; DeviceAgent takes ownership and will free it via
        // sr_dev_inst_free() in release() when the device is closed.
        sr_input_end(input);
        sr_input_release_sdi(input);
        g_string_free(chunk, TRUE);
        file->close();

        pxv_info("Import file complete: \"%s\"", import_file_name.c_str());

        _import_in_progress.store(false, std::memory_order_release);
      });

  // Return immediately — the background thread feeds data and posts
  // DataUpdated events to the main thread as samples arrive, so the
  // view will progressively show the imported waveform. The
  // CurrentDeviceChanged event (already broadcast by set_device in
  // Step 4) will fire on the main thread and handle UI setup (signal
  // rebuild, config loading). For input-module devices it does NOT
  // call start_capture() (see event_dispatcher.cpp:306).
  pxv_info("Import file: background thread started for \"%s\"",
           file_name.c_str());

  return true;
}

void SigSession::wait_for_import_complete_() {
  // Called on the main thread before releasing the current device
  // (set_device, close_file, destructor). If a background import is still
  // running, this blocks until it finishes. The import thread's
  // sr_input_send loop typically completes within seconds for most files;
  // the wait is bounded by file I/O speed, not network/USB latency.
  if (_import_in_progress.load(std::memory_order_acquire)) {
    pxv_info("Waiting for background file import to complete before "
             "switching/releasing device...");
  }
  if (_import_future.valid()) {
    _import_future.wait();
  }
}

void SigSession::close_file(unsigned long long dev_handle) {
  if (!dev_handle) {
    pxv_warn("%s", "SigSession::close_file: dev_handle is nullptr");
    return;
  }

  // Join any background file import before removing the device.
  wait_for_import_complete_();

  if (dev_handle == _state->device_agent().handle() && _state->is_working()) {
    pxv_err("The virtual device is running, can't remove it.");
    return;
  }
  bool isCurrent = dev_handle == _state->device_agent().handle();

  // Remove the device from DeviceAgent's tracked list.
  _state->device_agent().remove_device(dev_handle);

  // Rebind model v3: unified device-identity invalidation point. Broadcast
  // AFTER removal — consumers (GUI tab contexts, pool slots) must drop every
  // copy of this identity (see FileDeviceClosed in events.h).
  _event_bus->broadcast_async<interface::FileDeviceClosed>({dev_handle});

  if (isCurrent)
    set_default_device();
}

bool SigSession::have_hardware_data() {
  if (_state->device_agent().have_instance() && _state->device_agent().is_hardware()) {
    Snapshot *data = get_signal_snapshot();
    return data->have_data();
  }
  return false;
}

struct ds_device_base_info *SigSession::get_device_list(int &out_count,
                                                        int &actived_index) {
  out_count = 0;
  actived_index = -1;

  if (!_sr_ctx) {
    return nullptr;
  }

  // 复用 DeviceAgent 已缓存的扫描结果，避免重复 sr_driver_scan。
  // 重复扫描会导致已 dev_open 的 USB 设备被 fx2lafw scan 再次 libusb_open，
  // 触发 LIBUSB_ERROR_ACCESS（Windows 上 interface 已被 claim）。
  // 需要重新扫描硬件（如热插拔）时调用 refresh_device_list()。
  std::vector<struct sr_dev_inst *> all_sdi = _state->device_agent().scanned_sdi();

  // Also include any file-loaded devices tracked by DeviceAgent.
  auto &file_devs = _state->device_agent().file_devices();
  for (auto sdi : file_devs) {
    if (sdi)
      all_sdi.push_back(sdi);
  }

  if (all_sdi.empty()) {
    return nullptr;
  }

  // Allocate (count + 1) entries; last entry is a sentinel with handle=0.
  int count = static_cast<int>(all_sdi.size());
  auto array = std::unique_ptr<ds_device_base_info[], decltype(&free)>(
      static_cast<ds_device_base_info *>(calloc(count + 1, sizeof(ds_device_base_info))), &free);
  if (!array) {
    return nullptr;
  }

  // Fill entries. handle 必须来自 DeviceAgent 的真实分配（阶段2）：
  // scanned 设备 = index+1，文件设备 = 稳定注册表 handle（单调递增、关闭
  // 不回收）。此前自创 "index+1" 与真实 handle 错位，导致关闭文件后重开
  // 时 actived_index 越界（设备列表不选中）且下拉框选中会 set_device 到
  // 错误的设备。0 = 查询失败（与 NULL_HANDLE 哨兵一致，UI 端不可选）。
  //
  // A file device's sdi->model is the .pxl file name, which starts with the
  // "<vendor> <model>-DAQ-..." prefix of the real hardware. Mark those
  // entries in the DISPLAY NAME only, so the device selector can tell a
  // replay source from the actual logic analyzer. Do NOT collapse entries
  // here: callers (AppService/SessionService get_device_list) index
  // scanned_sdi()/file_devices() with the same i and rely on a 1:1 mapping.
  // Deduplication of repeated file registrations belongs to the UI layer.
  const int scanned_count = static_cast<int>(
      _state->device_agent().scanned_sdi().size());
  const bool cn = AppConfig::Instance().IsLangCn();
  const std::string replay_prefix = cn ? "[回放] " : "[Replay] ";

  for (int i = 0; i < count; i++) {
    struct ds_device_base_info *entry = &array[i];
    entry->handle = _state->device_agent().handle_of_sdi(all_sdi[i]);

    // Build display name from vendor/model/conn fields.
    const char *vendor = sr_dev_inst_vendor_get(all_sdi[i]);
    const char *model = sr_dev_inst_model_get(all_sdi[i]);
    const char *conn = sr_dev_inst_connid_get(all_sdi[i]);

    std::string name_buf;
    if (vendor && model) {
      name_buf = std::string(vendor) + " " + model;
    } else if (model) {
      name_buf = model;
    } else if (conn) {
      name_buf = conn;
    } else {
      name_buf = "device-" + std::to_string(i);
    }
    if (i >= scanned_count && sr_dev_inst_driver_get(all_sdi[i]))
      name_buf = replay_prefix + name_buf;
    const size_t name_cap = sizeof(entry->name) - 1;
    const size_t name_n = name_buf.size() < name_cap ? name_buf.size() : name_cap;
    std::copy_n(name_buf.data(), name_n, entry->name);
    entry->name[name_n] = '\0';
  }

  // Sentinel.
  array[count].handle = 0;
  array[count].name[0] = '\0';

  out_count = count;
  // actived_index: 当前设备 handle 在列表中的位置（handle 与列表索引不再
  // 存在 index+1 恒等关系——文件设备 handle 单调递增，必须按值匹配）。
  ds_device_handle cur = _state->device_agent().handle();
  actived_index = -1;
  if (cur != NULL_HANDLE) {
    for (int i = 0; i < count; i++) {
      if (array[i].handle == cur) {
        actived_index = i;
        break;
      }
    }
  }
  pxv_dbg("get_device_list: %d hardware/demo + %d replay entries, "
           "active_index=%d (prefix \"%s\")",
           scanned_count, count - scanned_count, actived_index,
           replay_prefix.c_str());

  return array.release();
}

void SigSession::refresh_device_list() {
  if (!_sr_ctx) {
    return;
  }

  struct sr_dev_driver **drivers = sr_driver_list(_sr_ctx);
  if (!drivers) {
    pxv_err("refresh_device_list: sr_driver_list returned nullptr");
    return;
  }

  // Scan all upstream drivers via sr_driver_list + sr_driver_scan.
  std::vector<struct sr_dev_inst *> all_sdi;
  int drv_count = 0;
  int init_fail_count = 0;
  for (int i = 0; drivers[i]; i++) {
    struct sr_dev_driver *drv = drivers[i];
    if (!drv)
      continue;
    drv_count++;
    // Initialize driver on first use.
    if (sr_driver_init(_sr_ctx, drv) != SR_OK) {
      init_fail_count++;
      pxv_dbg("refresh_device_list: sr_driver_init failed for '%s'",
              drv->name ? drv->name : "(nullptr)");
      continue;
    }
    GSList *devs = sr_driver_scan(drv, nullptr);
    int found = g_slist_length(devs);
    if (found > 0) {
      pxv_info("refresh_device_list: driver '%s' found %d device(s)",
               drv->name ? drv->name : "(nullptr)", found);
    }
    for (GSList *l = devs; l; l = l->next) {
      struct sr_dev_inst *sdi = (struct sr_dev_inst *)l->data;
      if (sdi)
        all_sdi.push_back(sdi);
    }
    // Note: sr_driver_scan returns a list owned by the driver; do not free.
  }

  pxv_info("refresh_device_list: total %d drivers, init_fail=%d, devices found=%d",
           drv_count, init_fail_count, static_cast<int>(all_sdi.size()));

  _state->device_agent().set_scanned_devices(all_sdi);
}

uint64_t SigSession::cur_samplerate() {
  // samplerate for current viewport
  if (_state->device_agent().get_work_mode() == DSO)
    return _state->device_agent().get_sample_rate();
  else
    return cur_snap_samplerate();
}

uint64_t SigSession::cur_snap_samplerate() {
  // samplerate for current snapshot
  return _state->capture_data()->_cur_snap_samplerate;
}

uint64_t SigSession::cur_samplelimits() {
  return _state->capture_data()->_cur_samplelimits;
}

double SigSession::cur_sampletime() {
  return static_cast<double>(cur_samplelimits()) / static_cast<double>(cur_samplerate());
}

double SigSession::cur_snap_sampletime() {
  return static_cast<double>(cur_samplelimits()) / static_cast<double>(cur_snap_samplerate());
}

double SigSession::get_logic_data_view_time() {
  // Use capture_data (live buffer) during realtime refresh in double-buffer mode.
  SessionData *data = _state->view_data();
  if (_capture_manager->is_realtime_refresh() &&
      _state->capture_data() != _state->view_data())
    data = _state->capture_data();
  return static_cast<double>(data->get_logic()->get_ring_sample_count()) /
         static_cast<double>(cur_snap_samplerate());
}

double SigSession::cur_view_time() {
  return static_cast<double>(_state->device_agent().get_time_base()) * DS_CONF_DSO_HDIVS / static_cast<double>(SR_SEC(1));
}

void SigSession::set_cur_snap_samplerate(uint64_t samplerate) {
  // 单一实现在 SessionStateContext::set_cur_snap_samplerate（ISessionCoordination
  // 契约方法，core 管理器经 _coord-> 调用）。本函数曾与它各自维护一份完整拷贝，
  // 两份并存导致"修掉一份另一份还活着"——2026-10-04 的解码栈采样率盖写缺陷
  // （decode_traces() 循环把新设备速率盖进上一个 tab 的解码栈）正是同时存在
  // 于两份中，第一轮修复只清掉了休眠副本。此处仅转发；任何新行为一律加在
  // 实现侧，不得在此复制函数体。
  _state->set_cur_snap_samplerate(samplerate);
}

void SigSession::set_cur_samplelimits(uint64_t samplelimits) {
  // 同 set_cur_snap_samplerate：单一实现在 SessionStateContext
  // （ISessionCoordination 契约方法），此处仅转发，不得复制函数体。
  _state->set_cur_samplelimits(samplelimits);
}

std::vector<std::shared_ptr<data::SignalModel>> &
SigSession::get_signal_models() {
return _state->signal_models();
}

// 数据模型重构步骤7：模型写入目标守卫。
bool SigSession::model_write_allowed() const {
  data::SessionDocument *rd = _state->render_document();
  if (!rd || rd->device_handle() == NULL_HANDLE)
    return true;
  const ds_device_handle cur = _state->device_agent().handle();
  if (rd->device_handle() == cur)
    return true;
  pxv_warn("model_write_allowed: render doc device %llu != active device %llu "
           "(borrow transition), blocking model write",
           (unsigned long long)rd->device_handle(), (unsigned long long)cur);
  return false;
}

// TS-2 fix: thread-safe snapshot for callers that don't hold the mutex.
std::vector<std::shared_ptr<data::SignalModel>>
SigSession::get_signal_models_snapshot() {
return _state->signal_models_snapshot();
}

void SigSession::init_signals() {
  if (_state->device_agent().have_instance() == false) {
    pxv_err("init_signals: no device instance, aborting");
    return;
  }
  // 数据模型重构步骤7 修正：守卫必须在【任何清空动作之前】——本函数后续会
  // 清执行缓冲并 clear_signals()（后者清的就是渲染文档的模型列表），守卫
  // 放在写入点之前已经晚了：文件池槽的模型会被清光（页面全空的来源之一）。
  if (!model_write_allowed()) {
    pxv_warn("init_signals: skipped entirely (render doc device mismatch, "
             "borrow transition)");
    return;
  }

  std::vector<std::shared_ptr<data::SignalModel>> models;

  // [group3 crash fix] init_signals is a capture/config boundary that clears
  // view_data / rebuilds signal models below, destroying the live logic
  // snapshot. A running glitch-filter/invert background task reads that
  // snapshot by raw pointer; wait for it to finish first, else
  // use-after-free (group3 test_36 crash).
  //
  // The wait is bounded AND the failure is fatal for this call: falling
  // through after a timeout would drop the snapshot out from under the
  // worker, which is exactly the crash the guard exists to prevent. The
  // previous unbounded wait "worked" only by freezing the event loop for the
  // whole duration of the filter pass.
  if (_filter_processor && !_filter_processor->wait_idle(60000)) {
    pxv_err("init_signals: glitch-filter/invert still running after 60s; "
            "aborting the signal rebuild rather than destroying the live "
            "snapshot underneath the worker");
    return;
  }

  _state->capture_data()->clear();
  _state->view_data()->clear();
  // 数据模型重构步骤7：缓冲已清 → 数据代 Empty。
  _document_registry->reset_generation();
  set_cur_snap_samplerate(_state->device_agent().get_sample_rate());
  set_cur_samplelimits(_state->device_agent().get_sample_limit());

  // Detect what data types we will receive
  if (_state->device_agent().have_instance()) {
    for (const GSList *l = _state->device_agent().get_channels(); l; l = l->next) {
      const sr_channel *const probe = reinterpret_cast<const sr_channel*>(l->data);

      switch (probe->type) {
      case SR_CHANNEL_LOGIC:
        break;

      case SR_CHANNEL_DSO:
        break;

      case SR_CHANNEL_ANALOG:
        break;
      }
    }
  }

  int mode = _state->device_agent().get_work_mode();
  int channel_count = g_slist_length(reinterpret_cast<GSList*>(_state->device_agent().get_channels()));
  pxv_info("SigSession::init_signals() start. mode=%d, channel_count=%d", mode, channel_count);

  // Ensure at least one channel of the current work mode's type is enabled.
  // If all channels are disabled (e.g., VCD file with no enabled channels,
  // or user disabled all channels), force-enable the first matching one
  // to prevent a blank viewport with zero signal models.
  {
    bool has_enabled = false;
    for (GSList *l = _state->device_agent().get_channels(); l; l = l->next) {
      sr_channel *p = reinterpret_cast<sr_channel*>(l->data);
      if (!p) continue;
      if (mode == LOGIC && p->type != SR_CHANNEL_LOGIC) continue;
      if (mode == DSO && p->type != SR_CHANNEL_DSO) continue;
      if (mode == ANALOG && p->type != SR_CHANNEL_ANALOG) continue;
      if (mode == MSO && p->type == SR_CHANNEL_DSO) continue;
      if (p->enabled) { has_enabled = true; break; }
    }
    if (!has_enabled) {
      for (GSList *l = _state->device_agent().get_channels(); l; l = l->next) {
        sr_channel *p = reinterpret_cast<sr_channel*>(l->data);
        if (!p) continue;
        if (mode == LOGIC && p->type != SR_CHANNEL_LOGIC) continue;
        if (mode == DSO && p->type != SR_CHANNEL_DSO) continue;
        if (mode == ANALOG && p->type != SR_CHANNEL_ANALOG) continue;
        if (mode == MSO && p->type == SR_CHANNEL_DSO) continue;
        _state->device_agent().enable_probe(p, true);
        pxv_warn("init_signals: no enabled channel for mode %d, "
                 "force-enabling channel index=%d name=%s",
                 mode, p->index, p->name ? p->name : "nullptr");
        break;
      }
    }
  }

  for (GSList *l = _state->device_agent().get_channels(); l; l = l->next) {
    sr_channel *probe = reinterpret_cast<sr_channel*>(l->data);
    if (!probe) {
      pxv_warn("%s", "SigSession: probe is nullptr in channel loop, skipping");
      continue;
    }
    assert(probe);

    // Channel visibility by work mode:
    //   LOGIC  — only SR_CHANNEL_LOGIC (logic analyzer)
    //   DSO    — only SR_CHANNEL_DSO (oscilloscope)
    //   ANALOG — only SR_CHANNEL_ANALOG (data acquisition / logger)
    //   MSO    — SR_CHANNEL_LOGIC + SR_CHANNEL_ANALOG (mixed signal;
    //            no DSO controls — MSO analog channels are DAQ-style)
    if (mode == LOGIC && probe->type != SR_CHANNEL_LOGIC) {
      continue;
    }
    if (mode == DSO && probe->type != SR_CHANNEL_DSO) {
      continue;
    }
    if (mode == ANALOG && probe->type != SR_CHANNEL_ANALOG) {
      continue;
    }
    if (mode == MSO && probe->type == SR_CHANNEL_DSO) {
      continue;
    }

    pxv_info("init_signals probe examine: index=%d name=%s type=%d enabled=%d",
             probe->index, probe->name ? probe->name : "nullptr", probe->type, probe->enabled);

    bool should_create = false;
    int ch_type = SR_CHANNEL_LOGIC;

    switch (probe->type) {
    case SR_CHANNEL_LOGIC:
      if (probe->enabled) {
        should_create = true;
        ch_type = SR_CHANNEL_LOGIC;
      }
      break;

    case SR_CHANNEL_DSO:
      should_create = true;
      ch_type = SR_CHANNEL_DSO;
      break;

    case SR_CHANNEL_ANALOG:
      if (probe->enabled) {
        should_create = true;
        ch_type = SR_CHANNEL_ANALOG;
      }
      break;
    }

    if (should_create) {
      auto model = std::make_shared<data::SignalModel>();
      model->set_index(probe->index);
      model->set_name(probe->name ? probe->name : "");
      model->set_type(ch_type);
      model->set_enabled(probe->enabled);

      // Inject weak references so the model can write back to the
      // sr_channel struct and the device config API (narrow port).
      // See SignalModel::commit_to_device() and the enhanced setters.
      model->set_device_config_port(&_state->device_agent());
      model->set_sr_channel(probe);

      // Read probe configuration for DSO/ANALOG channels.
      // Sources must match view::DsoSignal/AnalogSignal getters so that the
      // SignalModel mirrors what the View layer reports:
      //   - vfactor    <- SR_CONF_PROBE_FACTOR    (DsoSignal::get_factor)
      //   - hw_offset  <- SR_CONF_PROBE_HW_OFFSET (DsoSignal::get_hw_offset)
      //   - zero_offset<- SR_CONF_PROBE_OFFSET    (DsoSignal::load_settings)
      // vdiv / coupling were fork DSO keys (deleted); model defaults are used.
      // Use typed wrappers (DeviceAgent::get_probe_factor / get_probe_hw_offset
      // / get_probe_offset / get_probe_map_default) — they short-circuit on
      // non-DSL devices (is_dsl_device() guard) so we don't flood the log with
      // "Option 'probe_factor' not available" errors on demo/fx2lafw.
      if (ch_type == SR_CHANNEL_DSO ||
          ch_type == SR_CHANNEL_ANALOG) {
        uint64_t vfactor = 1;
        if (_state->device_agent().get_probe_factor(vfactor, probe)) {
          // Guard: saved waveform files may have probe factor = 0 in metadata.
          // Storing 0 in the model would later trigger assertion failures in
          // dslDial::set_factor / MathStack::default_factor.
          if (vfactor == 0) {
            pxv_warn("SigSession: vfactor==0 from driver, clamping to 1");
            vfactor = 1;
          }
          model->set_vfactor(static_cast<double>(vfactor));
        } else
          model->set_vfactor(1.0);

        bool map_default = true;
        _state->device_agent().get_probe_map_default(map_default, probe);
        model->set_map_default(map_default);

        // Only set model fields if the driver GET succeeded. If GET fails,
        // the model keeps its default (0.0) and does NOT push 0 back to the
        // device via set_config_uint16, which would overwrite the driver's
        // default (e.g. DSO_DEFAULT_OFFSET=128) with 0 and cause the cursor
        // to appear at the top of the screen.
        int hw_offset = 0;
        bool hw_ok = _state->device_agent().get_probe_hw_offset(hw_offset, probe);
        if (hw_ok)
          model->set_hw_offset(hw_offset);

        int zero_offset = 0;
        bool zero_ok = _state->device_agent().get_probe_offset(zero_offset, probe);
        if (zero_ok)
          model->set_zero_offset(zero_offset);
      }

      models.push_back(model);
    }
  }

  clear_signals();
  {
    std::unique_lock<std::shared_mutex> lk(_state->signal_models_mutex());
    std::vector<std::shared_ptr<data::SignalModel>>().swap(_state->signal_models());
    _state->signal_models() = models;
  }
  make_channels_view_index();

  // After recreating SignalModels, immediately set snapshot pointers from
  // the current view data. Same rationale as reload(): without this, decode
  // threads that are already running will see nullptr snapshots.
  if (_state->view_data()) {
    for (auto &m : _state->signal_models()) {
      switch (m->type()) {
      case SR_CHANNEL_LOGIC:
        m->set_snapshot(_state->view_data()->logic_shared());
        break;
      case SR_CHANNEL_ANALOG:
        m->set_snapshot(_state->view_data()->analog_shared());
        break;
      case SR_CHANNEL_DSO:
        m->set_snapshot(_state->view_data()->dso_shared());
        break;
      }
    }
  }

  spectrum_rebuild();
  lissajous_disable();
  math_disable();

  // Notify View layer to rebuild signals from the new SignalModels.
  // Without this, LogicSignals keep stale model pointers (old models were
  // deleted above) and never receive property-change notifications.
  signals_changed();

  if (_state->signal_models().empty()) {
    pxv_info("ERROR: Unable to create any channel. (models is empty)");
  } else {
    pxv_info("SigSession::init_signals() end. models.size()=%d", static_cast<int>(_state->signal_models().size()));
  }
}

void SigSession::reload() {
  if (_state->device_agent().have_instance() == false) {
    pxv_err("reload: no device instance, aborting");
    return;
  }

  if (_state->is_working())
    return;

  // 数据模型重构步骤7 修正：守卫在任何清空之前（同 init_signals）。
  if (!model_write_allowed()) {
    pxv_warn("reload: skipped entirely (render doc device mismatch, "
             "borrow transition)");
    return;
  }

  pv::core::ScopedMetricTimer _pxv_reload_timer(pv::core::ScopedMetricTimer::Metric::Reload);
  std::vector<std::shared_ptr<data::SignalModel>> models;
  int mode = _state->device_agent().get_work_mode();
  int channel_count = g_slist_length(reinterpret_cast<GSList*>(_state->device_agent().get_channels()));
  pxv_info("SigSession::reload() start. mode=%d, channel_count=%d", mode, channel_count);

  // Ensure at least one channel of the current work mode's type is enabled.
  // Mirrors init_signals() — if all channels are disabled, force-enable the
  // first matching one to prevent a blank viewport with zero signal models.
  {
    bool has_enabled = false;
    for (GSList *l = _state->device_agent().get_channels(); l; l = l->next) {
      sr_channel *p = reinterpret_cast<sr_channel*>(l->data);
      if (!p) continue;
      if (mode == LOGIC && p->type != SR_CHANNEL_LOGIC) continue;
      if (mode == DSO && p->type != SR_CHANNEL_DSO) continue;
      if (mode == ANALOG && p->type != SR_CHANNEL_ANALOG) continue;
      if (mode == MSO && p->type == SR_CHANNEL_DSO) continue;
      if (p->enabled) { has_enabled = true; break; }
    }
    if (!has_enabled) {
      for (GSList *l = _state->device_agent().get_channels(); l; l = l->next) {
        sr_channel *p = reinterpret_cast<sr_channel*>(l->data);
        if (!p) continue;
        if (mode == LOGIC && p->type != SR_CHANNEL_LOGIC) continue;
        if (mode == DSO && p->type != SR_CHANNEL_DSO) continue;
        if (mode == ANALOG && p->type != SR_CHANNEL_ANALOG) continue;
        if (mode == MSO && p->type == SR_CHANNEL_DSO) continue;
        _state->device_agent().enable_probe(p, true);
        pxv_warn("reload: no enabled channel for mode %d, "
                 "force-enabling channel index=%d name=%s",
                 mode, p->index, p->name ? p->name : "nullptr");
        break;
      }
    }
  }

  uint64_t sr = _state->device_agent().get_sample_rate();
  uint64_t sl = _state->device_agent().get_sample_limit();
  pxv_info("[DEBUG-DSO] reload: get_sample_rate=%llu get_sample_limit=%llu", (unsigned long long)sr, (unsigned long long)sl);
  set_cur_snap_samplerate(sr);
  set_cur_samplelimits(sl);

  for (GSList *l = _state->device_agent().get_channels(); l; l = l->next) {
    sr_channel *probe = reinterpret_cast<sr_channel*>(l->data);
    if (!probe) {
      pxv_warn("%s", "SigSession: probe is nullptr in channel loop, skipping");
      continue;
    }
    assert(probe);

    // Channel visibility by work mode (mirrors init_signals()).
    if (mode == LOGIC && probe->type != SR_CHANNEL_LOGIC) {
      continue;
    }
    if (mode == DSO && probe->type != SR_CHANNEL_DSO) {
      continue;
    }
    if (mode == ANALOG && probe->type != SR_CHANNEL_ANALOG) {
      continue;
    }
    if (mode == MSO && probe->type == SR_CHANNEL_DSO) {
      continue;
    }

    pxv_info("reload probe examine: index=%d name=%s type=%d enabled=%d",
             probe->index, probe->name ? probe->name : "nullptr", probe->type, probe->enabled);

    bool should_create = false;
    int ch_type = SR_CHANNEL_LOGIC;

    switch (probe->type) {
    case SR_CHANNEL_LOGIC:
      if (probe->enabled) {
        should_create = true;
        ch_type = SR_CHANNEL_LOGIC;
      }
      break;

    case SR_CHANNEL_DSO:
      should_create = true;
      ch_type = SR_CHANNEL_DSO;
      break;

    case SR_CHANNEL_ANALOG:
      if (probe->enabled) {
        should_create = true;
        ch_type = SR_CHANNEL_ANALOG;
      }
      break;
    }

    if (should_create) {
      // Try to preserve settings from the existing model with the same index
      // and type — channel indices restart at 0 per type on mixed-signal
      // devices, so matching on index alone would inherit another type's name.
      std::shared_ptr<data::SignalModel> old_model = nullptr;
      for (auto &m : _state->signal_models()) {
        if (m->index() == static_cast<int>(probe->index) &&
            m->type() == ch_type) {
          old_model = m;
          break;
        }
      }

      auto model = std::make_shared<data::SignalModel>();
      model->set_index(probe->index);
      model->set_name(probe->name ? probe->name : "");
      model->set_type(ch_type);
      model->set_enabled(probe->enabled);

      // Inject weak references (same as init_signals) so the rebuilt model
      // can write back to sr_channel / device config port and so
      // commit_to_device() works after reload.
      model->set_device_config_port(&_state->device_agent());
      model->set_sr_channel(probe);

      if (ch_type == SR_CHANNEL_DSO ||
          ch_type == SR_CHANNEL_ANALOG) {
        // vdiv / coupling were fork DSO keys (deleted); model defaults are used.
        // Use typed wrappers (is_dsl_device() guard) — non-DSL devices skip
        // the queries entirely, avoiding "not available" log noise on demo.
        uint64_t vfactor = 1;
        if (_state->device_agent().get_probe_factor(vfactor, probe)) {
          // Guard: saved waveform files may have probe factor = 0 in metadata.
          // Storing 0 in the model would later trigger assertion failures in
          // dslDial::set_factor / MathStack::default_factor.
          if (vfactor == 0) {
            pxv_warn("SigSession: vfactor==0 from driver, clamping to 1");
            vfactor = 1;
          }
          model->set_vfactor(static_cast<double>(vfactor));
        } else
          model->set_vfactor(1.0);

        bool map_default = true;
        _state->device_agent().get_probe_map_default(map_default, probe);
        model->set_map_default(map_default);

        // Only set model fields if the driver GET succeeded (same guard as
        // build_signals path above — prevents overwriting driver defaults).
        int hw_offset = 0;
        bool hw_ok = _state->device_agent().get_probe_hw_offset(hw_offset, probe);
        if (hw_ok)
          model->set_hw_offset(hw_offset);

        int zero_offset = 0;
        bool zero_ok = _state->device_agent().get_probe_offset(zero_offset, probe);
        if (zero_ok)
          model->set_zero_offset(zero_offset);
      }

      if (old_model) {
        // Preserve the user-assigned name across rebuilds. reload() is
        // triggered by device option changes and channel-mode switches; the
        // driver may have recreated sr_channel objects with default names, so
        // falling back to probe->name alone would silently revert renames.
        // Config-loading paths restore names from the document afterwards.
        const std::string old_name = old_model->name_copy();
        if (!old_name.empty())
          model->set_name(old_name);
        model->set_trig_type(old_model->trig_type());
        model->set_color(old_model->color());
      }

      models.push_back(model);
    }
  }

  if (!models.empty()) {
    pxv_info("SigSession::reload() end. clear signals, models.size()=%d", static_cast<int>(models.size()));
    clear_signals();
    {
      std::unique_lock<std::shared_mutex> lk(_state->signal_models_mutex());
      std::vector<std::shared_ptr<data::SignalModel>>().swap(_state->signal_models());
      _state->signal_models() = models;
    }
    make_channels_view_index();

    // CRITICAL: After recreating SignalModels, immediately set snapshot
    // pointers from the current view data. Without this, decode threads
    // that are already running (e.g., started by start_all_decode_tasks()
    // before this reload() was triggered via an async DeviceOptionsUpdated
    // event) will see nullptr snapshots and fail with "required channels
    // have not been specified". This is the root cause of the race condition
    // where adding a decoder causes other decoders to intermittently fail.
    if (_state->view_data()) {
      for (auto &m : _state->signal_models()) {
        switch (m->type()) {
        case SR_CHANNEL_LOGIC:
          m->set_snapshot(_state->view_data()->logic_shared());
          break;
        case SR_CHANNEL_ANALOG:
          m->set_snapshot(_state->view_data()->analog_shared());
          break;
        case SR_CHANNEL_DSO:
          m->set_snapshot(_state->view_data()->dso_shared());
          break;
        }
      }
    }
  } else if (mode == LOGIC || mode == ANALOG || mode == DSO || mode == MSO) {
    // The device reported no usable channels. This happens for imported
    // files whose input module detached/emptied its channel list after the
    // import finished (see sr_input_release_sdi() in libsigrok — vcd/csv/wav/
    // stf/protocoldata cleanup moves sdi->channels away). Destroying the
    // existing models here would blank the whole viewport and drop the
    // imported waveform, so keep them: reload() is a rebuild request, not a
    // "device has no channels" signal. Only clear when there is nothing to
    // preserve (genuine empty device).
    if (_state->signal_models().empty()) {
      pxv_info("ERROR: Unable to create any channel in reload(). channels is empty or all skipped.");
      clear_signals();
    } else {
      pxv_warn("reload: device reports no channels, keeping existing %d "
               "signal models (channel list unavailable)",
               static_cast<int>(_state->signal_models().size()));
    }
  }

  spectrum_rebuild();

  // CRITICAL: reload() wholesale-replaces _state->signal_models() (new shared_ptr
  // objects, old ones destroyed). Without signals_changed(), the View's
  // DsoSignal/AnalogSignal keep stale _model pointers to the freed
  // SignalModels (0xfeeefeee), and any subsequent access UAFs. This is
  // symmetric with init_signals() which also ends with signals_changed().
  // Trigger path: load_config_from_json -> _session->reload() -> [here]
  // -> immediately after, load_config_from_json iterates
  // current_view()->get_own_signals() and calls DsoSignal::set_zero_ratio ->
  // _model->set_zero_offset. Without this notification the _model is dangling.
  // compute_change_event detects the pointer identity change and returns
  // AllReplaced, so View fully rebinds _model to the new SignalModels.
  // NOTE: reload() now handles DSO mode (case SR_CHANNEL_DSO), same as
  // init_signals(). Previously reload() skipped DSO channels entirely, making
  // it a no-op in DSO mode — so load_config_from_json's probe property
  // updates (vdiv/coupling/vfactor) were never reflected in SignalModel, and
  // the View kept stale _model pointers.
  signals_changed();
}

uint16_t SigSession::get_ch_num(int type) {
  uint16_t num_channels = 0;
  uint16_t logic_ch_num = 0;
  uint16_t dso_ch_num = 0;
  uint16_t analog_ch_num = 0;

  if (_state->device_agent().have_instance()) {
    for (auto m : _state->signal_models()) {
      if (!m->enabled())
        continue;

      if (m->type() == SR_CHANNEL_LOGIC)
        logic_ch_num++;
      else if (m->type() == SR_CHANNEL_DSO)
        dso_ch_num++;
      else if (m->type() == SR_CHANNEL_ANALOG)
        analog_ch_num++;
    }
  }

  switch (type) {
  case SR_CHANNEL_LOGIC:
    num_channels = logic_ch_num;
    break;
  case SR_CHANNEL_DSO:
    num_channels = dso_ch_num;
    break;
  case SR_CHANNEL_ANALOG:
    num_channels = analog_ch_num;
    break;
  default:
    num_channels = static_cast<uint16_t>(logic_ch_num + dso_ch_num + analog_ch_num);
    break;
  }

  return num_channels;
}

std::vector<std::shared_ptr<data::DecoderStack>> &
SigSession::get_decoder_stacks(data::SessionDocument *doc) {
  return _state->get_decoder_stacks(doc);
}

bool SigSession::add_decoder(
    srd_decoder *const dec, bool silent, DecoderStatus *dstatus,
    std::list<pv::data::decode::Decoder *> &sub_decoders,
    std::shared_ptr<data::DecoderStack> &out_stack,
    data::SessionDocument *doc) {
  (void)silent;
  if (dec == nullptr) {
    pxv_err("Decoder instance is nullptr!");
    return false;
  }

  data::SessionDocument *target = doc ? doc : _document_registry->get_active_document();

  out_stack = nullptr;

  try {
    bool ret = false;

    // Create the decoder
    std::map<const srd_channel *, int> probes;
    auto decoder_stack =
        std::make_shared<data::DecoderStack>(this, dec, dstatus);
    assert(decoder_stack);
    // Assign a unique handle id so the API/MCP layer can stably reference
    // this stack. A re-created stack (e.g. via a future add_decoder call)
    // always receives a fresh id, distinguishing it from reused stacks.
    decoder_stack->set_handle_id(_state->next_decoder_handle_id());

    // Make a list of all the probes
    std::vector<const srd_channel *> all_probes;

    for (const GSList *i = dec->channels; i; i = i->next) {
      all_probes.push_back(reinterpret_cast<const srd_channel*>(i->data));
    }

    for (const GSList *i = dec->opt_channels; i; i = i->next) {
      all_probes.push_back(reinterpret_cast<const srd_channel*>(i->data));
    }

    decoder_stack->stack().front()->set_probes(probes);

    // add sub decoder
    for (auto sub : sub_decoders) {
      decoder_stack->add_sub_decoder(std::unique_ptr<decode::Decoder>(sub));
    }

    if (sub_decoders.size() > 0) {
      auto lst_sub = sub_decoders.end();
      lst_sub--;
      QString sub_dec_name((*lst_sub)->decoder()->name);
      if (sub_dec_name != "") {
        // TODO: verify - decoder name was previously set on view::DecodeTrace.
        // DecoderStack has no set_name method; name management needs a new
        // mechanism.
      }
    }

    sub_decoders.clear();

    // The decoder options dialog (DecodeTrace::create_popup) is now shown
    // by the View layer (View::add_decoder) after Core returns the newly
    // created DecoderStack. Core never touches Qt Widgets, so it always
    // reports success here regardless of `silent`. The `silent` parameter
    // is kept for API compatibility but no longer triggers automatic
    // decode-task startup here (see the NOTE below).
    ret = true;

    if (ret) {
      if (target) {
        target->get_decoder_stacks().push_back(decoder_stack);
      }
      // When target is nullptr (neither doc nor _active_document is bound, a
      // rare edge case now that MCP uses _api_document and UI uses
      // _active_document), the newly created DecoderStack is intentionally
      // NOT stored in any container — it is returned via out_stack and the
      // caller owns it. set_owner_document(nullptr) is safe (simple setter).
      // The legacy _empty_decoder_stacks staging path was removed together
      // with the set_active_document migration logic.
      decoder_stack->set_owner_document(target);

      // NOTE: Starting the decode task here is intentionally avoided.
      // Previously this called `add_decode_task(decoder_stack)` when
      // (!silent && have_view_data()). However, after de-view-ization the
      // decoder options dialog (DecodeTrace::create_popup) is shown by
      // the View layer AFTER this method returns, so the user has not yet
      // had a chance to configure channel mappings when we would start the
      // decode thread. The decode thread would then run with empty probes
      // and bail out with "required channels have not been specified".
      //
      // Callers are responsible for starting the decode task at the right
      // time:
      //   - UI path (View::add_decoder): after create_popup() returns true
      //     (user accepted the dialog and configured channels).
      //   - MCP path (SessionService::add_decoder): via
      //     QTimer::singleShot(0, ...) after do_add() returns to avoid
      //     Qt signal races during rebuild_decoder_pannel().
      //   - Capture pipeline: when CopyToDocDone fires and the
      //     stack was added before capture, frame_ended() + add_decode_task()
      //     is invoked by the message handler.
      data_updated();

      out_stack = decoder_stack;
    }

    return ret;
  } catch (...) {
    pxv_err("Error!add_decoder() throws an exception.");
  }

  return false;
}

bool SigSession::restore_decoders(const QJsonArray &dec_array,
                                  data::SessionDocument *doc) {
  if (dec_array.isEmpty())
    return false;

  pxv_info("restore_decoders: processing %d decoder stacks", dec_array.size());

  data::SessionDocument *target =
      doc ? doc : _document_registry->get_active_document();

  for (const QJsonValue &dec_value : dec_array) {
    if (!dec_value.isObject())
      continue;
    QJsonObject dec_obj = dec_value.toObject();

    // Resolve the base (front) decoder by id.
    const QString root_id = dec_obj["id"].toString();
    srd_decoder *root_dec = root_id.isEmpty()
        ? nullptr
        : srd_decoder_get_by_id(root_id.toUtf8().constData());
    if (!root_dec) {
      pxv_warn("restore_decoders: root decoder '%s' not found, skipping",
               root_id.toUtf8().constData());
      continue;
    }

    // Build the stacked (sub) decoder list before creating the stack. On
    // success add_decoder() takes ownership of these pointers (moves each into
    // the stack via unique_ptr and clears the list); on failure we must free
    // them ourselves to avoid a leak.
    std::list<pv::data::decode::Decoder *> sub_decoders;
    if (dec_obj.contains("stacked decoders")) {
      for (const QJsonValue &value : dec_obj["stacked decoders"].toArray()) {
        if (!value.isObject())
          continue;
        const QString sid = value.toObject()["id"].toString();
        srd_decoder *sub = sid.isEmpty()
            ? nullptr
            : srd_decoder_get_by_id(sid.toUtf8().constData());
        if (sub)
          sub_decoders.push_back(new pv::data::decode::Decoder(sub));
      }
    }

    std::shared_ptr<data::DecoderStack> out_stack;
    DecoderStatus *dstatus = new DecoderStatus();  // owned by DecoderStack
    dstatus->m_format = static_cast<int>(DecoderDataFormat::hex);

    const bool ok =
        add_decoder(root_dec, true, dstatus, sub_decoders, out_stack, target);
    if (!ok || !out_stack) {
      // add_decoder did NOT transfer ownership (it only does so on success).
      delete dstatus;
      for (auto sub : sub_decoders)
        delete sub;
      sub_decoders.clear();
      continue;
    }
    // On success add_decoder() cleared sub_decoders (ownership moved to stack).

    auto stack = out_stack;

    // Restore the custom label and neutral View ordering hint. Headless mode
    // ignores the hint, but retaining it keeps a later View sync lossless.
    if (dec_obj.contains("label"))
      stack->set_label(dec_obj["label"].toString());
    if (dec_obj.value("version").toInt(-1) >= 3)
      stack->set_view_index_hint(dec_obj.value("view_index").toInt(-1));

    auto &decoder_list = stack->stack();
    for (auto &up : decoder_list) {
      auto *dec = up.get();
      const srd_decoder *d = dec->decoder();
      if (!d) {
        dec->commit();
        continue;
      }

      // Identify the options/channel JSON for this decoder: base decoder from
      // dec_obj, each stacked sub-decoder from its matching "stacked decoders"
      // entry.
      QJsonObject options_obj;
      QJsonArray channel_array;
      if (dec == decoder_list.front().get()) {
        options_obj = dec_obj["options"].toObject();
        channel_array = dec_obj["channel"].toArray();
      } else {
        for (const QJsonValue &value : dec_obj["stacked decoders"].toArray()) {
          const QJsonObject stacked_obj = value.toObject();
          if (stacked_obj["id"].toString() == QString::fromUtf8(d->id)) {
            options_obj = stacked_obj["options"].toObject();
            channel_array = stacked_obj["channel"].toArray();
            break;
          }
        }
      }

      // Restore the probe (channel) mapping for mandatory + optional channels.
      std::map<const srd_channel *, int> probe_map;
      const auto load_channel_map = [&](const GSList *list) {
        for (const GSList *l = list; l; l = l->next) {
          const struct srd_channel *const pdch =
              (struct srd_channel *)l->data;
          for (const QJsonValue &value : channel_array) {
            const QJsonObject ch_obj = value.toObject();
            if (ch_obj.contains(pdch->id)) {
              probe_map[pdch] = ch_obj[pdch->id].toInt();
              break;
            }
          }
        }
      };
      load_channel_map(d->channels);
      load_channel_map(d->opt_channels);
      if (!probe_map.empty())
        dec->set_probes(probe_map);

      // Restore configured options.
      for (const GSList *l = d->options; l; l = l->next) {
        const srd_decoder_option *const opt = reinterpret_cast<srd_decoder_option*>(l->data);
        if (!opt || !opt->id || !options_obj.contains(opt->id))
          continue;
        GVariant *new_value = nullptr;
        const QString vs = options_obj[opt->id].toString();
        if (g_variant_is_of_type(opt->def, G_VARIANT_TYPE("d"))) {
          double vi = options_obj[opt->id].toDouble();
          if (vs != "")
            vi = vs.toDouble();
          new_value = g_variant_new_double(vi);
        } else if (g_variant_is_of_type(opt->def, G_VARIANT_TYPE("x"))) {
          const GVariantType *const type = g_variant_get_type(opt->def);
          int vi = options_obj[opt->id].toInt();
          if (vs != "")
            vi = vs.toInt();
          if (g_variant_type_equal(type, G_VARIANT_TYPE_BYTE))
            new_value = g_variant_new_byte(static_cast<guint8>(vi));
          else if (g_variant_type_equal(type, G_VARIANT_TYPE_INT16))
            new_value = g_variant_new_int16(static_cast<gint16>(vi));
          else if (g_variant_type_equal(type, G_VARIANT_TYPE_UINT16))
            new_value = g_variant_new_uint16(static_cast<guint16>(vi));
          else if (g_variant_type_equal(type, G_VARIANT_TYPE_INT32))
            new_value = g_variant_new_int32(vi);
          else if (g_variant_type_equal(type, G_VARIANT_TYPE_UINT32))
            new_value = g_variant_new_uint32(vi);
          else if (g_variant_type_equal(type, G_VARIANT_TYPE_INT64))
            new_value = g_variant_new_int64(vi);
          else if (g_variant_type_equal(type, G_VARIANT_TYPE_UINT64))
            new_value = g_variant_new_uint64(vi);
        } else if (g_variant_is_of_type(opt->def, G_VARIANT_TYPE("s"))) {
          new_value = g_variant_new_string(vs.toUtf8().data());
        }
        if (new_value != nullptr)
          dec->set_option(opt->id, new_value);
      }
      dec->commit();

      if (dec_obj.contains("show")) {
        const QJsonObject show_obj = dec_obj["show"].toObject();
        if (show_obj.contains(d->id))
          dec->show(show_obj[d->id].toBool());
      }
    }

    // Restore per-row visibility.
    if (dec_obj.contains("show")) {
      const QJsonObject show_obj = dec_obj["show"].toObject();
      const int decoder_cfg_version = dec_obj.value("version").toInt(-1);
      auto rows = stack->get_rows_gshow();
      for (auto i = rows.begin(); i != rows.end(); i++) {
        const QString key = (decoder_cfg_version == -1)
            ? (*i).first.title()
            : (*i).first.title_id();
        if (show_obj.contains(key)) {
          const pv::data::decode::Row r = (*i).first;
          stack->set_rows_gshow(r, show_obj[key].toBool());
        }
      }
    }

    // Mark the stack changed + frame ended so decode starts correctly once the
    // capture/data replay attaches the snapshot (mirrors load_decoders).
    stack->set_options_changed(true);
    stack->frame_ended();
  }

  return true;
}

void SigSession::promote_capture_to_view() {
  // Mirror the RevEndPacket double-buffer swap (sigession.cpp RevEndPacket
  // handler): move the freshly-replayed capture buffer into the view buffer so
  // decoders / consumers reading view_data() see the loaded samples. After a
  // headless load_file replay this swap may not have happened (capture_data
  // populated but view_data left stale/empty).
  auto *cap = _state->capture_data();
  if (!cap)
    return;
  if (_state->view_data() != cap) {
    if (_state->view_data())
      _state->view_data()->clear();
    _state->set_view_data(cap);
  }
  attach_data_to_signal(_state->view_data());
}

int SigSession::get_trace_index_by_key_handel(void *handel,
                                              data::SessionDocument *doc) {
  int dex = 0;

  for (auto stack : decode_traces(doc)) {
    if (stack->get_key_handel() == handel) {
      return dex;
    }
    ++dex;
  }

  return -1;
}

void SigSession::remove_decoder(int index, data::SessionDocument *doc) {
  data::SessionDocument *target = doc ? doc : _document_registry->get_active_document();
  int size = static_cast<int>(decode_traces(target).size());
  (void)size;
  assert(index < size);

  auto it = decode_traces(target).begin() + index;
  auto stack = (*it);
  decode_traces(target).erase(it);

  // 解码器布局表（tab 文档）键 = 位置序号：删除后整体左移一位，保持键与
  // 剩余轨道对齐，防止下次恢复时错位。
  target->decoder_layout_remove_at(index);

  // decode_traces(target) returns target->get_decoder_stacks() (or
  // _empty_decoder_stacks), so the erase above already removed it from the
  // document's list.

  // P0-3 fix: Stop the decode work. The stack's lifetime is managed by
  // shared_ptr — when the last reference is released (after the decode
  // thread finishes), the object is automatically destroyed.
  remove_decode_task(stack);

  // P0-fix: Wait for the decode thread to finish before returning.
  // Without this, the thread may still be running and accessing the
  // stack's annotation heap when the next add_decoder creates a new
  // stack and starts decoding. If the old stack's shared_ptr refcount
  // drops to zero while the decode thread is still using HeapAlloc on
  // its annotation heap, HeapDestroy runs concurrently with HeapAlloc,
  // causing a heap-use-after-free crash (intermittent segfaults in
  // batch add/remove tests, e.g. adat_c, mvb_c, scs_c).
  _decode_task_manager->wait_for_task_finished(stack);

  signals_changed();
}

void SigSession::remove_decoder_by_key_handel(void *handel,
                                              data::SessionDocument *doc) {
  data::SessionDocument *target = doc ? doc : _document_registry->get_active_document();
  int dex = get_trace_index_by_key_handel(handel, target);
  remove_decoder(dex, target);
}

void SigSession::spectrum_rebuild() {
  bool has_dso_signal = false;

  for (auto m : _state->signal_models()) {
    if (m->type() == SR_CHANNEL_DSO) {
      has_dso_signal = true;
      // check already have
      auto iter = _state->spectrum_stacks().begin();

      for (unsigned int i = 0; i < _state->spectrum_stacks().size(); i++, iter++) {
        if ((*iter)->get_index() == m->index())
          break;
      }

      // if not, rebuild
      if (iter == _state->spectrum_stacks().end()) {
        auto spectrum_stack =
            std::make_shared<data::SpectrumStack>(this, m->index());
        _state->spectrum_stacks().push_back(spectrum_stack);
      }
    }
  }

  if (!has_dso_signal) {
    _state->spectrum_stacks().clear();
  }

  signals_changed();
}

void SigSession::lissajous_rebuild(bool enable, int xindex, int yindex,
                                   double percent) {
  // Track B2: LissajousModel owned via unique_ptr — assignment auto-frees old
  auto m = std::make_unique<data::LissajousModel>();
  m->set_enabled(enable);
  m->set_x_index(xindex);
  m->set_y_index(yindex);
  m->set_percent(static_cast<int>(percent));
  _state->set_lissajous_model(std::move(m));
  signals_changed();
}

void SigSession::lissajous_disable() {
  if (_state->lissajous_model())
    _state->lissajous_model()->set_enabled(false);
}

void SigSession::math_rebuild(bool enable, int ch1_index, int ch2_index,
                              data::MathStack::MathType type) {
  // P0 baseline: same lock, plus hold-time observation when PXVIEW_METRICS=1.
  pv::core::TimedMutexLock lock(_state->data_mutex(), "other");

  _state->set_math_stack(nullptr);

  // The MathStack constructor now accepts channel indices and resolves the
  // DSO parameters (vdiv / vfactor / hw_offset / snapshot) through
  // SignalModel — no view::DsoSignal dependency. The View layer is
  // responsible for creating the matching MathTrace later (see
  // View::sync_derived_traces).
  //
  // When the user disables math (enable=false), we destroy any existing
  // MathStack and do not create a new one. The View's sync_derived_traces
  // observes the nullptr MathStack and tears down its MathTrace.
  if (enable) {
    _state->set_math_stack(
        std::make_shared<data::MathStack>(this, ch1_index, ch2_index, type));
  }

  signals_changed();
}

void SigSession::math_disable() {
  if (_state->math_stack())
    _state->math_stack()->init();
}

data::Snapshot *SigSession::get_snapshot(int type) {
  // Memory-safety: view_data() can return nullptr during startup/shutdown
  // or when called from the StoreSession worker thread during a tab switch.
  // Guard against null dereference.
  auto *vd = _state->view_data();
  data::Snapshot *snap = nullptr;
  if (type == SR_CHANNEL_LOGIC)
    snap = vd ? vd->get_logic() : nullptr;
  else if (type == SR_CHANNEL_ANALOG)
    snap = vd ? vd->get_analog() : nullptr;
  else if (type == SR_CHANNEL_DSO)
    snap = vd ? vd->get_dso() : nullptr;
  else
    return nullptr;

  // 修复（切回旧 tab 保存显示"无数据"）：多 tab 架构下，切回已采集数据的
  // demo/hardware tab 时 set_device() 会清空 session 的 view_data，但数据
  // 仍在当前 tab 的 SessionDocument 里（文档快照）。保存/导出等逻辑通过
  // get_snapshot() 取数，若 view_data 的 snapshot 为空则回退到 active
  // document 的对应快照，避免误报"no snapshot with data found"。
  if (!snap || snap->empty()) {
    data::SessionDocument *doc = _document_registry->get_active_document();
    if (doc && doc->has_data()) {
      if (type == SR_CHANNEL_LOGIC)
        snap = doc->get_active_logic();
      else if (type == SR_CHANNEL_ANALOG)
        snap = doc->get_active_analog();
      else if (type == SR_CHANNEL_DSO)
        snap = doc->get_active_dso();
    }
  }
  return snap;
}

void SigSession::clear_error() {
  _state->set_error_pattern(0);
  _state->set_error(No_err);
}

void SigSession::Open() {}

void SigSession::Close() {
  if (_state->bClose())
    return;

  // Join any background file import thread before clearing data.
  // Close() clears data_list entries (p->clear()) which the import
  // thread may still be writing to via DataFeedParser.
  wait_for_import_complete_();

  _state->set_bClose(true);

  // Stop decode thread.
  clear_all_documents_decoders();

  pxv_info("SigSession::Close(), stop capture");
  stop_capture();

  // A3 fix: Stop glitch filter and signal invert background threads before
  // tearing down data. Set running flags false first so the task functions
  // know no new work should be accepted, then join the thread if still
  // joinable. Without this, a joinable std::thread would std::terminate on
  // destruction.
  _filter_processor->stop();

// Gap 3: join_copy_thread removed — zero-copy, no thread to join.

  for (auto &p : _state->data_list()) {
    p->clear();
  }
}

void SigSession::clear_all_decoder(bool bUpdateView) {
  if (decode_traces().empty())
    return;

  int dex = -1;
  clear_all_decode_task(dex);

  // 并发安全修复：清除解码器栈统一走加锁且幂等的
  // SessionDocument::clear_decoder_stacks()。GUI 主线程的
  // CurrentDeviceChangePrev→del_all_protocol（异步）与 MCP worker 线程的
  // set_device→clear_active_document_decoders 会同时清同一份文档栈，若各自
  // .clear() 会数据竞争/双释放 → Windows 堆损坏/SIGSEGV。这里与 Core 侧
  // 用同一把 _stacks_mutex 串行化（后到的看到空向量即无操作）。
  if (auto *doc = _document_registry->get_active_document()) {
    doc->clear_decoder_stacks();
    doc->decoder_layout_clear();
  } else
    decode_traces().clear();  // 无活动文档兜底（极少：headless 单文档场景）

  // decode_traces() returns _active_document->get_decoder_stacks() (or
  // _empty_decoder_stacks), so the clear above already removed them from
  // the document's list. No need to clear
  // _active_document->get_decoder_stacks() a second time.

  if (!_state->bClose() && bUpdateView)
    signals_changed();
}

void SigSession::clear_all_documents_decoders() {
  int dex = -1;
  clear_all_decode_task(dex);

  _document_registry->clear_all_documents_decoders();
}

void SigSession::clear_all_decode_task(int &runningDex) {
  _decode_task_manager->clear_all_decode_task(runningDex);
}

void SigSession::clear_all_decode_task2() {
  _decode_task_manager->clear_all_decode_task2();
}

void SigSession::add_decode_task(std::shared_ptr<data::DecoderStack> stack) {
  _decode_task_manager->add_decode_task(stack);
}

// ----------------------------------------------------------------------------
// P1: global decode-notify batching.
//
// Before: each DecoderStack posted its own new_decode_data() event (inside a
// per-stack 200ms gate). With 24 phase-aligned stacks, the first gate cycle
// burst 24 events onto the main thread at once (PUBLISH=462/s in W2), then
// they drifted apart and collapsed to ~20/s — growth appeared "忽快忽慢".
//
// Now: the decode thread keeps its 200ms publish gate (bounds publish_snapshot
// copy cost), but the GUI notification goes through this host, which coalesces
// all stacks into a steady ~100ms main-thread batch. _notify_batch_timer is
// created in the ctor (main-thread affinity); arming is posted to the main
// thread because QTimer must be started from its owning thread.
// ----------------------------------------------------------------------------

void SigSession::request_decode_notify(std::weak_ptr<DecoderStack> self) {
  // Lock the weak_ptr -> shared_ptr: if the stack was destroyed, drop it.
  std::shared_ptr<DecoderStack> sp = self.lock();
  if (!sp)
    return;

  bool arm = false;
  {
    std::lock_guard<std::mutex> lock(_notify_mutex);
    // Dedup: a stack already queued for the current batch is skipped.
    for (const auto &p : _pending_notify) {
      if (p == sp)
        return;
    }
    _pending_notify.push_back(std::move(sp));
    if (!_notify_batch_timer_armed.load(std::memory_order_acquire))
      arm = true;
  }

  if (arm)
    ensure_notify_batch_armed_();
}

void SigSession::ensure_notify_batch_armed_() {
  // Any thread. Gate the post so many decode notifications within one batch
  // window only produce a single start request.
  if (_notify_batch_timer_armed.exchange(true, std::memory_order_acq_rel))
    return;
  // Start on the main thread (QTimer affinity). Captures `this` by raw
  // pointer — same pattern as hotplug_cb_/reconnect watchdog; SigSession is
  // an app-lifetime singleton and the timer is stopped+reset in ~SigSession
  // before _event_bus is torn down.
  _event_bus->dispatch_async([this]() {
    if (_notify_batch_timer)
      _notify_batch_timer->start();
  });
}

void SigSession::on_notify_batch_timeout() {
  // Main thread (QTimer timeout). Reset the armed gate so new notifications
  // can re-arm for the next batch.
  _notify_batch_timer_armed.store(false, std::memory_order_release);

  std::vector<std::shared_ptr<DecoderStack>> batch;
  {
    std::lock_guard<std::mutex> lock(_notify_mutex);
    batch.swap(_pending_notify);
  }

  if (!batch.empty()) {
    // Deliver every stack via the existing event_bus_post pattern — shared_ptr
    // capture prevents UAF if the stack is destroyed before the lambda runs.
    for (const auto &sp : batch)
      _event_bus->dispatch_async([sp]() { sp->new_decode_data(); });

#ifdef PXV_PERF
    PXV_PERF_TRACK_COUNT_ONCE("NOTIFY_BATCH", batch.size());
#endif
  }

  // If entries arrived while (or after) we drained, re-arm for the next batch.
  bool rearm = false;
  {
    std::lock_guard<std::mutex> lock(_notify_mutex);
    rearm = !_pending_notify.empty();
  }
  if (rearm)
    ensure_notify_batch_armed_();
}

std::shared_ptr<data::DecoderStack>
SigSession::get_decoder_trace(int index, data::SessionDocument *doc) {
  auto &traces = decode_traces(doc);
  if (index >= 0 && index < static_cast<int>(traces.size())) {
    return traces[index];
  }
  pxv_err("get_decode_trace_by_index: index %d out of range (size=%d)", index, static_cast<int>(traces.size()));
  return nullptr;
}

Snapshot *SigSession::get_signal_snapshot() {
  int mode = _state->device_agent().get_work_mode();
  // During realtime refresh in double-buffer mode, check the live capture
  // buffer (capture_data) instead of the stale view_data.
  SessionData *data = _state->view_data();
  if (_capture_manager->is_realtime_refresh() &&
      _state->capture_data() != _state->view_data())
    data = _state->capture_data();
  if (mode == ANALOG)
    return data->get_analog();
  else if (mode == DSO)
    return data->get_dso();
  else
    return data->get_logic();
}

// Note: device_lib_event_callback_ex / on_device_lib_event removed.
// Fork libsigrok's ds_set_event_callback_ex API is gone; upstream libsigrok
// uses sr_session_stopped_callback for session-end notification and the
// datafeed callback for packet events. Hotplug (DS_EV_NEW_DEVICE_ATTACH etc.)
// is not supported in this migration (would need libusb hotplug API directly).
// The CollectStart/CollectEnd/EndCollectWork events are now emitted by
// CaptureManager which owns the capture lifecycle.

// Note: add_event_listener / remove_event_listener / remove_callback /
// broadcast<T>() / broadcast_sync<T>() / broadcast_async<T>() /
// dispatch_to<Iface>() are now inline forwarders in sigsession.h that delegate
// to the EventBus owned by _event_bus. The _broadcast_depth guard and the
// _callbacks / _event_listeners vectors live inside EventBus.

// ============================================================================
// IEventListener overrides — Core-internal state-machine events.
// These 5 events were previously handled by the former OnMessage switch
// (now removed). The logic is copied verbatim. The self-emits inside
// on_event(RevEndPacket) now use broadcast_async<TypedEvent> (worker-thread
// safe via qApp queue).
// ============================================================================

// on_device_options_updated 已删除（命令/通知拆分，2026-09-16）：
// DeviceOptionsUpdated 改为纯通知事件，模型重建由广播方显式调用
// apply_device_options()（内部 reload()）。原订阅者内执行状态转换的
// 实现使事件拓扑跨越状态阶段，是 singleShot(0) 时序补偿的根因。

void SigSession::on_trig_next_collect() {
  if (_state->is_working() && is_repeat_mode()) {
    // Note: We do NOT call clear_all_decode_task() here. The decoder SIGSEGV
    // is now prevented by two other fixes:
    // 1. first_payload() reuses the MmapAllocator (no UnmapViewOfFile) in
    //    repeat mode, so decoder's di->inbuf pointers stay valid.
    // 2. LogicSignal holds a shared_ptr (_data_ref) to the Snapshot, preventing
    //    use-after-free on the main thread.
    // Stopping decode threads here caused: (a) decode results lost on each
    // repeat, (b) 5-6s main-thread freeze from thread join, (c) blank screen
    // on first stop because decode was killed before completion.

    if (_capture_manager->get_repeat_intvl() > 0) {
      _capture_manager->set_repeat_hold_prg(100);
      // get_repeat_intvl() returns a double (seconds). Hoist the millisecond
      // value once so the int narrowing below is explicit and the interval is
      // read a single time.
      const double intvl_ms = _capture_manager->get_repeat_intvl() * 1000.0;
      _capture_manager->start_repeat_timer(static_cast<int>(intvl_ms));
      int intvl = static_cast<int>(intvl_ms / 20);

      if (intvl >= 100) {
        _capture_manager->set_repeat_wait_prog_step(5);
      } else if (_capture_manager->get_repeat_intvl() >= 1) {
        intvl = static_cast<int>(intvl_ms / 10);
        _capture_manager->set_repeat_wait_prog_step(10);
      } else {
        intvl = static_cast<int>(intvl_ms / 5);
        _capture_manager->set_repeat_wait_prog_step(20);
      }

      _capture_manager->start_repeat_wait_prog_timer(intvl);
    } else {
      _capture_manager->set_repeat_hold_prg(0);
      _capture_manager->exec_capture();
    }
  }
}

void SigSession::on_collect_start() {
  // CollectStart（broadcast_async）在 GUI 线程执行。数据代 Frozen→Live 回边：
  // repeat 模式第 2+ 帧（guard 跨帧存活，acquire 不再执行）首包到达时，
  // 把停在 Frozen 的数据代拉回 Live，与"执行缓冲正被新一帧重写"对齐。
  // 首帧 phase 已是 Live，回边条件不满足（幂等）。
  if (_state->is_working())
    _document_registry->on_capture_frame_started(
        _document_registry->get_capture_owner_document());
}

void SigSession::on_rev_end_packet() {
  pxv_info("SigSession::on_event(RevEndPacket): mode=%d stream=%d single=%d",
           _state->device_agent().get_work_mode(),
           _capture_manager->is_stream_mode(),
           _capture_manager->is_single_mode());
  // ANALOG also needs the completed snapshot and timeline in its owner
  // document before the view switches from live to stopped data.
  int cur_mode = _state->device_agent().get_work_mode();
  if (cur_mode == LOGIC || cur_mode == MSO || cur_mode == ANALOG) {
    bool bAddDecoder = false;
    bool bSwapBuffer = false;

    if (is_single_mode()) {
      // Always add decoder and copy to document. With zero-copy (shared_ptr
      // sharing), copy_data_to_document is instant — no reason to skip it
      // for stream mode. Without it, the document never gets data,
      // CopyToDocDone is never broadcast, set_data_document is never called,
      // and the View's signal data pointers may not be properly bound.
      bAddDecoder = true;
    } else if (is_repeat_mode()) {
      if (!_capture_manager->is_stream_mode()) {
        // Non-stream repeat: single buffer (capture_data == view_data).
        // No swap needed — data already in view_data. Just add decoder.
        bAddDecoder = true;
      } else if (_capture_manager->capture_times() > 1) {
        bAddDecoder = true;
        bSwapBuffer = true;
      }
    } else if (is_loop_mode()) {
      bAddDecoder = true;
    }

    if (is_repeat_mode()) {
      AppConfig &app = AppConfig::Instance();
      bool swapBackBufferAlways = app.appOptions.swapBackBufferAlways;
      if (!swapBackBufferAlways && !_state->is_working() && _capture_manager->capture_times() > 1) {
        if (_capture_manager->is_stream_mode()) {
          // Stream mode: capture_data is a separate back buffer. Discard it
          // on stop to free memory. Keep the previous view_data as-is.
          bAddDecoder = false;
          bSwapBuffer = false;
          _state->capture_data()->clear();
        }
        // Non-stream mode: capture_data == view_data. Do NOT clear — the user
        // expects to see the last capture's data when they stop. Also keep
        // bAddDecoder=true (from line 1986) so decoders process the last
        // capture.
      }
    }

    // 边采集边解码：采集启动时下发的流式解码线程此刻正在收尾（或已解完），
    // 它里面的就是本次采集的真实结果。上游 DSView 在 single+stream 下把
    // bAddDecoder 判为 false（sigsession.cpp:2253-2257），目的正是不把已解出
    // 的内容 clear 掉再全量重跑一遍。
    //
    // PXView 里 bAddDecoder 还兼管"数据落地到文档 / 推进文档状态机"，不能
    // 整体置 false，所以只豁免"清空 + 重解"这两步：
    //   * clear_decode_result() 会对每个栈 init() 抹掉注解，流式结果全丢；
    //   * clear_all_decode_task2() 会 stop 掉正在收尾的解码线程。
    // 后续 start_all_decode_tasks() 对已在跑的栈会命中 add_decode_task() 的
    // 重复保护而跳过，只补齐尚未启动的栈，并给它们置
    // set_capture_end_flag(true) —— 对在跑的栈这正好是收尾通知。
    const bool stream_decode_active = _capture_manager->is_stream_decode_active();
    if (stream_decode_active) {
      pxv_info("RevEndPacket: stream live-decode in flight, skip clear & "
               "re-decode (mode=%d single=%d)",
               cur_mode, _capture_manager->is_single_mode());
      // 标志生命周期到此为止：之后 is_realtime_refresh() 回到常规判定，
      // 下一次 exec_capture() 也会重新复位。
      _capture_manager->set_stream_decode_active(false);
    }

    if (bAddDecoder && !stream_decode_active) {
      clear_all_decode_task2();
      _capture_manager->clear_decode_result();
    }

    _capture_manager->stop_trig_check_timer();

    // Switch the caputrued data buffer to view.
    if (bSwapBuffer) {
      // No copy_thread to join — copy_data_to_document is now zero-copy
      // (shared_ptr sharing, instant). The old join was needed because the
      // background deep-copy thread might still be reading from view_data
      // when the next RevEndPacket arrived.
      if (_state->view_data() != _state->capture_data())
        _state->view_data()->clear();

      _state->set_view_data(_state->capture_data());
      attach_data_to_signal(_state->view_data());
      _state->set_session_time(_state->trig_time());

      receive_trigger(_state->view_data()->_trig_pos); // Update trig position.

      _event_bus->broadcast_async<interface::DataPoolChanged>({});
    } else if (is_repeat_mode() && !_capture_manager->is_stream_mode()) {
      // Single-buffer repeat: data already in view_data (capture_data ==
      // view_data). Still need to update session time and trigger position.
      _state->set_session_time(_state->trig_time());
      receive_trigger(_state->view_data()->_trig_pos);
      _event_bus->broadcast_async<interface::DataPoolChanged>({});
    }

    if (bAddDecoder && _document_registry->get_active_document()) {
      // Zero-copy: copy_data_to_document now shares shared_ptrs (instant).
      // No background thread, no mutex, no CopyInProgressChanged — the old
      // deep-copy thread is no longer needed.
      data::SessionDocument *doc =
          _document_registry->get_capture_owner_document()
              ? _document_registry->get_capture_owner_document()
              : _document_registry->get_active_document();
      // 数据落地才演进状态机：landed=false（无 view 数据的异常 END）时
      // doc 保持原状态、数据代留待 release 出口按 has_data 判 Frozen/Empty，
      // 维持 "Stopped ⇒ has_data()" 不变式。
      const bool landed = copy_data_to_document(doc);
      if (landed) {
        // 数据模型重构步骤7：数据代 → Frozen（拷贝完成，数据完整归属 owner
        // doc）。Frozen 是 Live 的唯一正常出口。
        _document_registry->mark_generation_frozen();
        // 阶段3a + 步骤7：拷贝完成 = Stopped（状态机 B 的唯一拷贝出口）。
        // 导入（VCD 等）不经 acquire，doc 停在 Idle 也由此演进到 Stopped，
        // 覆盖"导入不经 acquire"路径。
        if (doc)
          doc->set_state(data::SessionDocument::SessionState::Stopped);
      }
      // CopyToDocDone 保持无条件：解码任务读会话缓冲快照，不依赖 doc 落地。
      _event_bus->broadcast_async<interface::CopyToDocDone>({SIZE_MAX});
    } else {
      // No active document (typical in headless mode) OR stream mode (no
      // copy thread needed). Skip the deep copy to a SessionDocument and
      // start the decoders directly. The decoders read their snapshots
      // from _view_data via get_signal_models(), so they don't need a
      // SessionDocument to be set up.
      pxv_info("RevEndPacket ELSE branch: starting decoders (single=%d)",
               _capture_manager->is_single_mode());
      start_all_decode_tasks();

      // CaptureOwnerGuard 释放 + EndCollectWork 广播由 SessionStopped 事件统一
      // 处理（在 DeviceAgent worker 线程的 sr_session_run() 返回后触发）。
      // SR_DF_END / RevEndPacket 触发时 libsigrok 的 main loop 仍在运行，
      // 提前释放 guard 会让第二次 sr_session_start() 与上一次 session 的停止
      // 发生竞争（第二次采集不自动停止的根因）。
      // repeat/loop 模式保留原 index 清理逻辑（仅清 index 不释放 guard）。
      if (!_capture_manager->is_single_mode()) {
        std::lock_guard<std::mutex> lock(_document_registry->capture_state_mutex());
        _document_registry->set_capture_owner_index_locked(SIZE_MAX);
      }
    }

    // 采集完成后自动重新应用毛刺滤波(若用户启用了 auto-apply)。
    // 判定条件与"锁内取配置拷贝、出锁再提交"的纪律统一在
    // FilterProcessor::auto_apply_saved_filter() 里，两条采集完成路径共用。
    if (cur_mode != ANALOG)
      _filter_processor->auto_apply_saved_filter();

    if (is_repeat_mode()) {
      _repeat_wait_decode =
          is_repeat_mode() && _state->is_working() && !_state->decode_traces().empty();
      _repeat_session_stopped = false;
      _repeat_decode_done = !_repeat_wait_decode;
      if (_state->is_working()) {
        reset_repeat_analog_trigger_frame();
        if (_repeat_analog_trigger_active)
          set_repeat_analog_trigger_display_hold(true);
      } else {
        _repeat_analog_trigger_active = false;
        _repeat_wait_decode = false;
        _repeat_session_stopped = false;
        _repeat_decode_done = false;
        set_repeat_analog_trigger_display_hold(false);
      }
    }
    frame_ended();
  }
}

void SigSession::on_copy_to_doc_done() {
  // copy_data_to_document has completed (now synchronous/instant — zero-copy
  // shared_ptr sharing). Start decoders.
  // NOTE: _capture_owner_document is NOT cleared here for repeat/loop mode —
  // it is managed by CaptureOwnerGuard for the whole capture session.
  // In repeat mode the owner persists across frames; the guard is reset
  // only on stop_capture or tab close (clear_capture_owner_document).
  start_all_decode_tasks();
  pxv_info("Background copy_data_to_document completed. Decoders started.");

  // CaptureOwnerGuard 释放 + EndCollectWork 广播由 SessionStopped 事件统一
  // 处理（在 DeviceAgent worker 线程的 sr_session_run() 返回后触发）。
  // 原代码在 CopyToDocDone 时释放 guard 会与 libsigrok main loop 的停止
  // 发生竞争（第二次采集不自动停止的根因）。
}

void SigSession::on_device_speed_not_match() {
  QString strMsg(L_S(STR_PAGE_MSG, S_ID(IDS_MSG_DEVICE_SPEED_TOO_LOW),
                     "Speed too low!"));
  delay_prop_msg(strMsg);
}

void SigSession::DeviceConfigChanged() {
  // broadcast_async<SampleCountUpdated> is queued on qApp via
  // Qt::QueuedConnection, so the previous _suppress_config_broadcast guard
  // (which prevented nested reload -> signals_changed -> View AllReplaced UAF
  // during JSON restore) is no longer needed: the caller's stack frame
  // completes before any listener processes the event.
  // Notify UI that device config changed (e.g. disk cache toggle),
  // so sampling duration can be recalculated from SR_CONF_HW_DEPTH
  _event_bus->broadcast_async<interface::SampleCountUpdated>(
      {static_cast<uint64_t>(get_ring_sample_count())});
}

void SigSession::DeviceSessionStopped() {
  // Called from DeviceAgent's worker thread AFTER sr_session_run() returned.
  //
  // Phase 1 refactoring: set _is_working=false + notify the condition_variable
  // DIRECTLY on the worker thread, BEFORE broadcasting SessionStopped. This
  // allows wait_capture_complete() (main thread) to be woken via cv.wait_for
  // instead of QEventLoop::exec(), breaking the circular dependency where
  // the main thread was blocked in QEventLoop and couldn't pump the event
  // queue to receive the SessionStopped event.
  //
  // The SessionStopped broadcast_async is still sent for UI notification
  // (main-thread cleanup: release_capture_owner, EndCollectWork, etc.).
  pxv_info("DeviceSessionStopped: sr_session_run() returned, "
           "setting is_working=false + notifying cv, then broadcasting SessionStopped.");
  _state->notify_capture_complete();
  _event_bus->broadcast_async<interface::SessionStopped>({});
}

void SigSession::on_session_stopped_event() {
  // Main-thread handler for the SessionStopped event re-broadcast by
  // DeviceSessionStopped().
  //
  // Phase 1 refactoring: _is_working is now set to false by
  // DeviceSessionStopped() on the worker thread (via notify_capture_complete),
  // BEFORE this handler runs. So we can no longer use is_working() to
  // distinguish the manual-stop path from the auto-stop path.
  //
  // Instead, we use has_capture_owner() as the guard: if the CaptureOwnerGuard
  // was already released by action_stop_capture (manual stop), skip cleanup.
  // If the guard is still held (auto-stop), proceed with main-thread cleanup.
  if (!_document_registry->has_capture_owner()) {
    pxv_info("SigSession::on_event(SessionStopped): capture owner already "
             "released (manual stop path). Skipping cleanup.");
    _repeat_wait_decode = false;
    _repeat_session_stopped = false;
    _repeat_decode_done = false;
    _repeat_analog_trigger_active = false;
    set_repeat_analog_trigger_display_hold(false);
    return;
  }

  // Auto-stop path (capture completed normally, sr_session_run() returned).
  // _is_working was already set to false by DeviceSessionStopped() on the
  // worker thread — no need to set it here.
  //
  // Matches DSView's DS_EV_COLLECT_TASK_END handler: in repeat mode, keep
  // _is_working and the CaptureOwnerGuard alive, and broadcast
  // TrigNextCollect to trigger the next collection. In all other modes,
  // release the guard and broadcast EndCollectWork.
  if (is_repeat_mode()) {
    // Align with PXView-1.5.8 (DS_EV_COLLECT_TASK_END): in repeat mode the
    // capture session is NOT finished when one frame ends — it keeps _is_working
    // (and the CaptureOwnerGuard) alive until the user presses Stop. The device
    // worker (DeviceSessionStopped) cleared _is_working for wait_capture_complete,
    // so restore it here BEFORE the queued TrigNextCollect handler runs.
    // `on_trig_next_collect()` gates the next exec_capture() on
    // `_state->is_working() && is_repeat_mode()` — without this restore, the
    // re-broadcasted event would find is_working==false and NOT start the next
    // frame spontaneously (repeat just ends after the first capture).
    // exec_capture() -> acquire_capture_owner() re-affirms is_working=true.
    _state->set_is_working(true);
    _capture_manager->data_unlock();
    _repeat_session_stopped = true;
    if (_repeat_wait_decode) {
      pxv_info("SigSession::on_event(SessionStopped): repeat mode — waiting "
               "for decoder completion before next collection.");
      continue_repeat_after_decode_if_ready();
    } else {
      pxv_info("SigSession::on_event(SessionStopped): repeat mode — keeping "
               "guard alive, broadcasting TrigNextCollect.");
      _repeat_session_stopped = false;
      _event_bus->broadcast_async<interface::TrigNextCollect>({});
    }
  } else {
    _repeat_wait_decode = false;
    _repeat_session_stopped = false;
    _repeat_decode_done = false;
    _repeat_analog_trigger_active = false;
    set_repeat_analog_trigger_display_hold(false);
    pxv_info("SigSession::on_event(SessionStopped): releasing CaptureOwnerGuard "
             "(auto-stop path).");
    _capture_manager->data_unlock();

    // CollectEnd delivery guard. CollectEnd is the only event that resets the
    // View's "running" state (MainWindow::on_frame_ended ->
    // side_bar()->setItemRunning(false)). It is normally emitted by the
    // SR_DF_END path, which a capture that produced NO data packets never
    // reaches — sr_session_run() just returns and this auto-stop branch runs
    // instead. Without the guard below the flag is still armed, so the UI would
    // stay latched on "Stop" with no way out (a later manual stop is a no-op
    // because action_stop_capture() short-circuits on is_working()==false).
    if (_state->consume_frame_end_pending()) {
      pxv_warn("SigSession::on_event(SessionStopped): capture ended without "
               "SR_DF_END (no data packets) — synthesizing CollectEnd and "
               "ST_STOPPED so the View can reset its running state.");
      set_stopped_status();
      _state->frame_ended();
    }

    // Plan B Phase 1: broadcast_sync → broadcast_async.
    _event_bus->broadcast_async<interface::EndCollectWorkPrev>({});
    _document_registry->release_capture_owner();
    _event_bus->broadcast_async<interface::EndCollectWork>({});
  }
}

void SigSession::on_decode_done_event() {
  // Phase 3: Signal the SharedState so that wait_for_decode_complete()
  // (API/RPC layer) is woken without depending on the Qt event queue.
  _state->notify_decode_complete();

  // Repeat analog trigger evaluation
  if (!_repeat_wait_decode || !_state->is_working() || !is_repeat_mode())
    return;
  if (_repeat_analog_trigger_active)
    evaluate_repeat_analog_trigger();
  _repeat_decode_done = true;
  if (PXV_VERBOSE_REPEAT_LOG)
    pxv_info("Repeat decode gate: done trigger=%d match=%d session_stopped=%d",
           _repeat_analog_trigger_active ? 1 : 0,
           _repeat_analog_trigger_match ? 1 : 0,
           _repeat_session_stopped ? 1 : 0);
  continue_repeat_after_decode_if_ready();
}

void SigSession::on_end_collect_work_prev() {
  // Manual-stop cleanup: cancel every pending repeat/trigger gate on a manual stop.
  if (_repeat_wait_decode || _repeat_session_stopped || _repeat_decode_done ||
      _repeat_analog_trigger_active || _repeat_analog_trigger_display_hold) {
    pxv_info("Manual stop cleanup: cancel repeat/decode trigger gate and release analog HOLD.");
  }

  _repeat_wait_decode = false;
  _repeat_session_stopped = false;
  _repeat_decode_done = false;
  _repeat_analog_trigger_active = false;
  _repeat_analog_trigger_match = false;
  _repeat_analog_trigger_sample = 0;
  _repeat_analog_trigger_config = data::DecoderAnalogTriggerConfig{};

  // Invalidate every queued analog trigger UI event from the just-stopped generation.
  const uint64_t old_generation =
      _repeat_analog_trigger_ui_generation.fetch_add(1, std::memory_order_acq_rel);
  _repeat_analog_trigger_display_hold = false;
  pxv_info("Manual stop cleanup: invalidated analog trigger UI generation %llu -> %llu.",
           (unsigned long long)old_generation,
           (unsigned long long)(old_generation + 1));
}

bool SigSession::repeat_analog_display_trigger_enabled() {
  if (!is_repeat_mode())
    return false;
  for (const auto &stack : _state->decode_traces()) {
    data::DecoderAnalogTriggerConfig config;
    if (stack && stack->get_analog_display_trigger_config(config))
      return true;
  }
  return false;
}

void SigSession::reset_repeat_analog_trigger_frame() {
  _repeat_analog_trigger_active = repeat_analog_display_trigger_enabled();
  _repeat_analog_trigger_match = false;
  _repeat_analog_trigger_sample = 0;
  _repeat_analog_trigger_config = data::DecoderAnalogTriggerConfig{};
  if (_repeat_analog_trigger_active) {
    for (const auto &stack : _state->decode_traces()) {
      if (stack && stack->get_analog_display_trigger_config(
                       _repeat_analog_trigger_config))
        break;
    }
    if (PXV_VERBOSE_REPEAT_LOG)
      pxv_info("Analog display trigger armed: mode=%s ch=%d edge=%d level=%.9g pos=%d%%",
             _repeat_analog_trigger_config.mode == data::DecoderAnalogTriggerMode::Normal ? "normal" : "auto",
             _repeat_analog_trigger_config.channel,
             static_cast<int>(_repeat_analog_trigger_config.edge),
             _repeat_analog_trigger_config.level,
             _repeat_analog_trigger_config.display_position_percent);
  }
}

void SigSession::evaluate_repeat_analog_trigger() {
  _repeat_analog_trigger_match = false;
  for (const auto &stack : _state->decode_traces()) {
    if (!stack)
      continue;
    uint64_t sample = 0;
    data::DecoderAnalogTriggerConfig config;
    if (!stack->get_analog_display_trigger_config(config))
      continue;
    _repeat_analog_trigger_config = config;
    if (stack->find_analog_display_trigger(sample, &config)) {
      _repeat_analog_trigger_match = true;
      _repeat_analog_trigger_sample = sample;
      _repeat_analog_trigger_config = config;
      break;
    }
  }
  if (PXV_VERBOSE_REPEAT_LOG)
    pxv_info("Analog display trigger evaluated: match=%d sample=%llu mode=%s",
           _repeat_analog_trigger_match ? 1 : 0,
           (unsigned long long)_repeat_analog_trigger_sample,
           _repeat_analog_trigger_config.mode == data::DecoderAnalogTriggerMode::Normal ? "normal" : "auto");
}

void SigSession::set_repeat_analog_trigger_display_hold(bool hold) {
  if (_repeat_analog_trigger_display_hold == hold && hold)
    return;
  _repeat_analog_trigger_display_hold = hold;
  const uint64_t generation =
      _repeat_analog_trigger_ui_generation.load(std::memory_order_acquire);
  _event_bus->broadcast_async<interface::DecoderAnalogTriggerDisplayHold>(
      {hold, generation});
}

void SigSession::continue_repeat_after_decode_if_ready() {
  if (!_repeat_wait_decode || !_repeat_session_stopped || !_repeat_decode_done)
    return;
  if (!_state->is_working() || !is_repeat_mode()) {
    _repeat_wait_decode = false;
    _repeat_session_stopped = false;
    _repeat_decode_done = false;
    _repeat_analog_trigger_active = false;
    set_repeat_analog_trigger_display_hold(false);
    return;
  }

  if (_repeat_analog_trigger_active) {
    if (_repeat_analog_trigger_match) {
      _state->view_data()->_trig_pos = _repeat_analog_trigger_sample;
      if (auto *document = _document_registry->get_active_document())
        document->set_trigger_pos(_repeat_analog_trigger_sample);
      _event_bus->broadcast_async<interface::DecoderAnalogTriggerFound>({
          _repeat_analog_trigger_sample,
          _repeat_analog_trigger_config.display_position_percent,
          _repeat_analog_trigger_config.channel,
          _repeat_analog_trigger_config.level,
          _repeat_analog_trigger_ui_generation.load(std::memory_order_acquire)});
      set_repeat_analog_trigger_display_hold(false);
      set_repeat_analog_trigger_display_hold(true);
    } else if (_repeat_analog_trigger_config.mode == data::DecoderAnalogTriggerMode::Auto) {
      set_repeat_analog_trigger_display_hold(false);
      set_repeat_analog_trigger_display_hold(true);
    } else {
      pxv_info("Analog display trigger NORMAL: no match, keeping previous frame.");
    }
  }

  _repeat_wait_decode = false;
  _repeat_session_stopped = false;
  _repeat_decode_done = false;
  _repeat_analog_trigger_active = false;
  _event_bus->broadcast_async<interface::TrigNextCollect>({});
}

void SigSession::force_release_capture_state() {
  // Emergency fallback called by wait_capture_complete() when the
  // SessionStopped event was suppressed by the EventBus broadcast depth
  // guard. Mirrors the non-repeat branch of on_event(SessionStopped):
  //   1. set_is_working(false)
  //   2. data_unlock()
  //   3. broadcast_sync<EndCollectWorkPrev> (may also be suppressed, but
  //      that's OK — the important thing is releasing _is_working)
  //   4. release_capture_owner()
  //   5. broadcast_async<EndCollectWork>
  //
  // This is idempotent: if on_event(SessionStopped) already ran (manual
  // stop path), is_working() is already false and this is a no-op.
  if (!_state->is_working()) {
    pxv_info("force_release_capture_state: is_working already false, nothing to do.");
    return;
  }
  pxv_warn("force_release_capture_state: releasing CaptureOwnerGuard "
           "(SessionStopped event was suppressed by EventBus).");
  _state->set_is_working(false);
  _capture_manager->data_unlock();
  // Plan B Phase 1: broadcast_sync → broadcast_async.
  _event_bus->broadcast_async<interface::EndCollectWorkPrev>({});
  _document_registry->release_capture_owner();
  _event_bus->broadcast_async<interface::EndCollectWork>({});
}

bool SigSession::switch_work_mode(int mode) {
  assert(!_state->is_working());
  int cur_mode = _state->device_agent().get_work_mode();

  if (cur_mode != mode) {
    set_collect_mode(COLLECT_SINGLE);

    // Update the work mode via DeviceAgent (handles both DSL/PXLogic driver-
    // side SR_CONF_DEVICE_MODE and app-layer cache for demo/file/compat).
    _state->device_agent().set_work_mode(mode);

    // Sync channel enabled flags to the new work mode. Upstream libsigrok
    // demo driver's demo_prepare_data() inspects ch->enabled to decide
    // whether to send SR_DF_DSO vs SR_DF_LOGIC/ANALOG. If LOGIC channels
    // remain enabled after switching to DSO mode, the driver takes the
    // logic/analog path and never emits SR_DF_DSO — leaving the DSO view
    // empty. The old DSView fork handled this inside ds_set_actived_device_mode();
    // under upstream libsigrok we must do it here.
    //
    // Rules:
    //   LOGIC mode — enable LOGIC channels, disable ANALOG/DSO.
    //   DSO mode   — enable DSO channels, disable LOGIC/ANALOG.
    //   ANALOG mode— enable ANALOG channels, disable LOGIC/DSO.
    //   MSO mode   — enable LOGIC + ANALOG, disable DSO.
    // 参考 WeActStudio.U3LogicAnalyzer pulseview/pv/popups/channels.cpp：
    // 硬件 ADC 一次只能采一路（DMA 限制），切到 ANALOG/MSO 时不能把所有
    // 模拟通道都启用，必须按 SR_CONF_ADC_CHANNEL 互斥启用对应那一路。
    // 否则两路同时 enabled 会让驱动/快照层把单通道数据流当成多通道交织，
    // 波形错乱；而保留用户选的 ADC 通道也避免始终采 A0。
    uint64_t adc_ch = 0;
    // 只在数据记录仪（ANALOG）模式互斥；MSO 模式的通道布局由用户自行组合。
    const bool single_adc = (mode == ANALOG) &&
                            _state->device_agent().get_adc_channel(adc_ch);
    int analog_ordinal = 0;
    for (GSList *l = _state->device_agent().get_channels(); l; l = l->next) {
      sr_channel *probe = reinterpret_cast<sr_channel*>(l->data);
      if (!probe)
        continue;
      bool want_enabled = false;
      switch (mode) {
      case LOGIC:  want_enabled = (probe->type == SR_CHANNEL_LOGIC); break;
      case DSO:    want_enabled = (probe->type == SR_CHANNEL_DSO);   break;
      case ANALOG: want_enabled = (probe->type == SR_CHANNEL_ANALOG);break;
      case MSO:    want_enabled = (probe->type == SR_CHANNEL_LOGIC ||
                                   probe->type == SR_CHANNEL_ANALOG); break;
      default: break;
      }
      if (single_adc && probe->type == SR_CHANNEL_ANALOG)
        want_enabled = (static_cast<uint64_t>(analog_ordinal) == adc_ch);
      if (probe->type == SR_CHANNEL_ANALOG)
        analog_ordinal++;
      if (probe->enabled != want_enabled) {
        sr_dev_channel_enable(probe, want_enabled);
        pxv_info("switch_work_mode: ch[%d] '%s' type=%d enabled %d->%d",
                 probe->index, probe->name ? probe->name : "(nullptr)",
                 probe->type, probe->enabled, want_enabled);
      }
    }

    if (cur_mode == LOGIC || cur_mode == MSO) {
      clear_all_decode_task2();
      _capture_manager->clear_decode_result();
    }

    _capture_manager->set_is_stream_mode(false);
    // Stream mode is relevant for logic-capable modes (LOGIC / MSO).
    if (mode == LOGIC || mode == MSO) {
      if (_state->device_agent().is_hardware()) {
        _capture_manager->set_is_stream_mode(_state->device_agent().is_stream_mode());
      }
    }

    _state->capture_data()->clear();
    _state->view_data()->clear();
    _state->set_capture_data(_state->view_data());
    // 数据模型重构步骤7：缓冲已清 → 数据代 Empty。
    _document_registry->reset_generation();

    init_signals();

    set_cur_snap_samplerate(_state->device_agent().get_sample_rate());
    set_cur_samplelimits(_state->device_agent().get_sample_limit());

    pxv_info("Switch work mode to:%d", mode);

    // broadcast_async<DeviceModeChanged> is queued on qApp via
    // Qt::QueuedConnection, so View finishes its signals_changed rebuild
    // before handlers access view::Signal::_model. No separate _deferred
    // variant is needed.
    // 演进：透传最近一次设备切换原因，事件自携带语义，GUI 不再状态转发。
    _event_bus->broadcast_async<interface::DeviceModeChanged>(
        {mode, _device_change_reason});

    return true;
  }
  // Already in the requested work mode — switching is an idempotent no-op
  // (e.g. switching to LOGIC when already in LOGIC). Treat it as success
  // instead of returning false ("Failed to switch work mode").
  return true;
}

void SigSession::clear_signals() {
  _state->set_math_stack(nullptr);

  // P0-F2a: writers (init_signals/reload/teardown) must hold the exclusive
  // lock; decode/save threads read snapshots under a shared lock.
  std::unique_lock<std::shared_mutex> lk(_state->signal_models_mutex());
  _state->signal_models().clear();
}

std::shared_ptr<data::SignalModel> SigSession::get_signal_by_index(int index,
                                                                   int type) {
  // Channel indices are only unique per channel type (LOGIC / DSO / ANALOG
  // each start at 0 on mixed-signal devices). Callers that know the type must
  // pass it so a lookup can never alias a channel of a different type.
  for (auto &m : _state->signal_models()) {
    if (m->index() != index)
      continue;
    if (type > 0 && m->type() != type)
      continue;
    return m;
  }
  return nullptr;
}

void SigSession::on_load_config_end() {
  set_cur_snap_samplerate(_state->device_agent().get_sample_rate());
  set_cur_samplelimits(_state->device_agent().get_sample_limit());
}

void SigSession::clear_view_data() {
  _state->view_data()->clear();
  // 数据模型重构步骤7：缓冲已清 → 数据代 Empty。
  _document_registry->reset_generation();
  data_updated();
}

void SigSession::set_trace_name(std::shared_ptr<data::SignalModel> model,
                                QString name) {
  if (!model) {
    pxv_warn("%s", "SigSession::set_trace_name: model is nullptr");
    return;
  }
  assert(model);

  model->set_name(name.toStdString());

  // SignalModel covers Logic/Analog/Dso channel types. The decoder case is
  // handled separately via set_decoder_row_label().
  if (model->type() == SR_CHANNEL_LOGIC ||
      model->type() == SR_CHANNEL_ANALOG) {
    _state->device_agent().set_channel_name(model->index(), name.toUtf8(),
                                            model->type());
  }
}

void SigSession::set_decoder_row_label(int index, QString label) {
  // Set the custom label on the DecoderStack at the given index so that
  // export functions and list_analyzers can distinguish multiple instances
  // of the same decoder (e.g. "SPI(CH2.SPI)" vs "SPI(CH3.SPI)").
  auto &stacks = get_decoder_stacks();
  if (index >= 0 && index < static_cast<int>(stacks.size())) {
    if (stacks[index])
      stacks[index]->set_label(label);
  }
}

std::shared_ptr<data::SignalModel>
SigSession::get_channel_by_index(int orgIndex) {
  for (auto &m : _state->signal_models()) {
    if (m->index() == orgIndex) {
      return m;
    }
  }
  return nullptr;
}

void SigSession::make_channels_view_index(int start_dex) {
  // SignalModel is a pure data model and has no view_index property.
  // The View layer is responsible for tracking view index on its own
  // view::Signal objects (created from SignalModel via SignalFactory).
  // This method is now a no-op.
  (void)start_dex;
}

void SigSession::update_dso_data_scale() {
  int mode = _state->device_agent().get_work_mode();

  if (mode == DSO) {
    // TODO: view::DsoSignal::get_scale() returned a UI rendering scale
    // computed from view rect height, vdiv, vfactor and hw_offset. After
    // de-view-ization, SignalModel holds vdiv/vfactor/hw_offset but not the
    // view rect height, so the rendering scale cannot be computed here.
    // The View layer is responsible for calling DsoSnapshot::set_data_scale()
    // on its own cloned DsoSignal objects.
    (void)mode;
  }
}

int64_t SigSession::get_ring_sample_count() {
  int mode = _state->device_agent().get_work_mode();
  // Memory-safety: view_data() can return nullptr during startup/shutdown.
  auto *vd = _state->view_data();
  if (!vd)
    return 0;
  if (mode == LOGIC || mode == MSO) {
    auto *logic = vd->get_logic();
    return logic ? logic->get_ring_sample_count() : 0;
  } else if (mode == DSO) {
    auto *dso = vd->get_dso();
    return dso ? dso->get_ring_sample_count() : 0;
  } else {
    auto *analog = vd->get_analog();
    return analog ? analog->get_ring_sample_count() : 0;
  }
}

bool SigSession::have_decoded_result() {
  for (auto stack : decode_traces()) {
    if (stack->get_result_count() > 0) {
      return true;
    }
  }

  return false;
}

void SigSession::apply_samplerate() { on_load_config_end(); }

data::LogicSnapshot *SigSession::get_logic_snapshot() {
  // Memory-safety: view_data()/capture_data() can return nullptr.
  if (_capture_manager->is_realtime_refresh() &&
      _state->capture_data() != _state->view_data()) {
    auto *cd = _state->capture_data();
    return cd ? cd->get_logic() : nullptr;
  }
  auto *vd = _state->view_data();
  return vd ? vd->get_logic() : nullptr;
}

std::shared_ptr<data::LogicSnapshot> SigSession::get_logic_snapshot_shared() {
  if (_capture_manager->is_realtime_refresh() &&
      _state->capture_data() != _state->view_data())
    return _state->capture_data()->logic_shared();
  return _state->view_data()->logic_shared();
}

data::AnalogSnapshot *SigSession::get_analog_snapshot() {
  if (_capture_manager->is_realtime_refresh() &&
      _state->capture_data() != _state->view_data()) {
    auto *cd = _state->capture_data();
    return cd ? cd->get_analog() : nullptr;
  }
  auto *vd = _state->view_data();
  return vd ? vd->get_analog() : nullptr;
}

std::shared_ptr<data::AnalogSnapshot> SigSession::get_analog_snapshot_shared() {
  if (_capture_manager->is_realtime_refresh() &&
      _state->capture_data() != _state->view_data())
    return _state->capture_data()->analog_shared();
  return _state->view_data()->analog_shared();
}

data::DsoSnapshot *SigSession::get_dso_snapshot() {
  if (_capture_manager->is_realtime_refresh() &&
      _state->capture_data() != _state->view_data()) {
    auto *cd = _state->capture_data();
    return cd ? cd->get_dso() : nullptr;
  }
  auto *vd = _state->view_data();
  return vd ? vd->get_dso() : nullptr;
}

std::shared_ptr<data::DsoSnapshot> SigSession::get_dso_snapshot_shared() {
  if (_capture_manager->is_realtime_refresh() &&
      _state->capture_data() != _state->view_data())
    return _state->capture_data()->dso_shared();
  return _state->view_data()->dso_shared();
}

// Task C1.5: DSO measurement computation via core::MeasureCalculator.
// Computes raw MeasurementResult list from the view_data() DsoSnapshot +
// signal_models, then converts each result to data::MeasurementValue list
// using the per-channel:
//   data_scale  = DsoSnapshot data_scale  -> ADC 计数归一化 (core::kAdcScale = 1/255)
//   measure_vf  = DsoSnapshot measure_voltage_factor -> V/div 档位 (mV/div)
//   vfactor     = SignalModel::vfactor()  -> 探头衰减因子 (1/10/100)
//
// These are **three independent quantities**. Upstream DSView used the same
// shape:
//   v_mV = raw * get_scale() * vDial->get_value() * vDial->get_factor()
//          * DS_CONF_DSO_VDIVS / height
// with get_scale() = height/(ref_max-ref_min)*stop_scale, so the height
// cancelled and the net was `raw * vdiv * vfactor * 8 / 255` — independent of
// the view geometry. That is exactly what we compute here.
//
// §4.9.2: the earlier port stored measure_voltage_factor = vfactor and
// data_scale = vdiv, which made convert_voltage() square the probe factor and
// made the cursor ΔV path (which multiplies k only, no data_scale) off by vdiv.
// Both mappings are fixed above.
std::vector<data::MeasurementValue>
SigSession::get_measurements(int channel_index) {
  SessionData *data = _state->view_data();
  if (!data)
    return {};

  auto *dso = data->get_dso();
  if (!dso || dso->empty())
    return {};

  const uint64_t ring = dso->get_sample_count();
  // #3 缓存查询: 键 (data 指针, channel, ring). running 时 ring 增长自动
  // 失效, stopped hover 时命中, 消除主线程 O(N) 重复计算.
  // 视图高度不再计入键 —— 电压换算已与视图几何无关 (§4.9.2).
  {
    std::lock_guard<std::mutex> lk(_measure_cache_mutex);
    if (_measure_cache_valid && _measure_cache_data == reinterpret_cast<void*>(data) &&
        _measure_cache_ch == channel_index && _measure_cache_ring == ring)
      return _measure_cache_val;
  }

  auto signal_models = get_signal_models_snapshot();
  std::vector<data::MeasurementValue> result;

  // Step 1: compute raw MeasurementResult list (max/min/rms/mean per channel)
  auto raw_results = core::MeasureCalculator::compute(
      data, signal_models, channel_index);

  // Step 2: convert each raw result to data::MeasurementValue list
  for (const auto &r : raw_results) {
    // data_scale / measure_vf come from the DsoSnapshot, written by
    // SigSession::set_cur_snap_samplerate / SessionStateContext::
    // set_cur_snap_samplerate (m->vdiv_mv() and core::kAdcScale).
    double data_scale = core::kAdcScale;
    uint64_t measure_vf = 1;
    uint64_t vfactor = 1;

    if (dso->has_data(r.channel_index)) {
      data_scale = static_cast<double>(dso->get_data_scale(r.channel_index));
      measure_vf = dso->get_measure_voltage_factor(r.channel_index);
    }

    // Look up vfactor from the SignalModel (same value as the View layer's
    // _vDial->get_factor() — kept in sync via DsoSignal::set_factor →
    // model->set_vfactor). This is the Core-layer substitute for the
    // View-only _vDial widget.
    for (const auto &m : signal_models) {
      if (m && m->index() == r.channel_index) {
        vfactor = static_cast<uint64_t>(m->vfactor());
        break;
      }
    }

    auto values = core::MeasureCalculator::to_measurement_values(
        r, data_scale, measure_vf, vfactor);

    // Flatten into the result vector
    for (auto &v : values) {
      result.push_back(std::move(v));
    }
  }

  // #3 写缓存: 键见上文. 数据变更 (ring 增长 / 文档切换) 时下次调用失效.
  {
    std::lock_guard<std::mutex> lk(_measure_cache_mutex);
    _measure_cache_data = reinterpret_cast<void*>(data);
    _measure_cache_ch = channel_index;
    _measure_cache_ring = ring;
    _measure_cache_val = result;
    _measure_cache_valid = true;
  }
  return result;
}

// Task C2.4: cursor state forwarded to SessionStateContext::cursor_registry().
// The registry is the single Core-layer source of truth for cursor positions;
// the View layer (view::Cursor / ViewCursors) reads and writes through these
// methods via the DataSource interface, and the MCP API (SessionService::
// add_cursor / remove_cursor / get_cursors) does the same so headless mode
// returns real data. add_cursor returns the positional index of the new entry.
std::vector<data::CursorEntry> SigSession::get_cursors() const {
  return _state->cursor_registry().get_cursors();
}

int SigSession::add_cursor(uint64_t sample_position) {
  return _state->cursor_registry().add_cursor(sample_position);
}

bool SigSession::remove_cursor(int index) {
  return _state->cursor_registry().remove_cursor(index);
}

bool SigSession::set_cursor_position(int index, uint64_t sample_position) {
  return _state->cursor_registry().set_cursor_position(index, sample_position);
}

void SigSession::clear_cursors() {
  _state->cursor_registry().clear();
}

void SigSession::set_active_document(data::SessionDocument *doc) {
  _document_registry->set_active_document(doc);
}

void SigSession::clear_capture_owner_document(data::SessionDocument *doc) {
  _document_registry->clear_capture_owner_document(doc);
}


bool SigSession::is_copy_in_progress() const {
  return _document_registry->is_copy_in_progress();
}

data::SessionDocument *SigSession::get_capture_owner_document() const {
  return _document_registry->get_capture_owner_document();
}

data::SessionDocument *SigSession::get_active_document() {
  return _document_registry->get_active_document();
}

// phase 2: SigSession::register_document / unregister_document removed.
// Document ownership is now held by DocumentRegistry. Callers use
// _session->document_registry()->take_document(...) / release_document(...).

void SigSession::set_trigger_config(const data::TriggerConfig &cfg) {
  _state->set_trigger_config(cfg);
  _event_bus->broadcast_async<interface::TriggerConfigChanged>({});
}

void SigSession::sync_trigger_to_libsigrok(bool disable_trigger) {
  // Delegate to SessionStateContext::sync_trigger_to_libsigrok() — the actual
  // implementation called by CaptureManager. This wrapper exists for backward
  // compatibility but is not in the active call path (CaptureManager calls
  // _state->sync_trigger_to_libsigrok() directly).
  _state->sync_trigger_to_libsigrok(disable_trigger);
}

// --- 阶段11 stash/restore 已删除（数据模型重构步骤2）---
// SignalModel 列表现归 SessionDocument 所有；"全局活动列表 = 活动文档的
// 列表"由 SessionStateContext::signal_models() 的活动文档转发实现。切 tab
// 时模型对象随文档自然保活（零重建），无需 stash/take 搬运，也消除了
// "全局列表被搬空的窗口期"（capturemanager 判空拒绝采集的隐患）。

bool SigSession::copy_data_to_document(data::SessionDocument *doc) {
  // 结构约束（数据代状态机 A 的前提）：本函数是 doc 快照数据的【唯一】写入
  // 路径，且只在 RevEndPacket（数据完整）之后调用——因此 Live 期 doc 永不
  // 引用不完整的执行缓冲，release_capture_owner 的 Live→Frozen/Empty 判定
  // 依赖此保证。若未来新增"采集中直写 doc"路径，必须先修订状态机 A。
  if (!doc || !_state->view_data() || !have_view_data())
    return false;
  // 注：调用约定是"拷贝（零拷贝共享）→ mark_generation_frozen()"——拷贝发生
  // 在 Live 期是设计内时序（RevEndPacket 唯一落地路径 + restart_decoders），
  // 此处不设 Live 期 Tripwire（原 Tripwire 在正常路径上每次必触发，已删）。

  doc->set_samplerate(_state->view_data()->_cur_snap_samplerate);
  // Only a session driver can provide a recording length. Input modules
  // (VCD/CSV/binary) are also file devices, but get_sample_limit() would
  // substitute the application default when the driver limit is absent.
  auto &device = _state->device_agent();
  uint64_t actual_limits = device.is_file() && !device.is_input_module()
                               ? device.get_driver_sample_limit()
                               : 0;
  if (!actual_limits) {
    auto *data = _state->view_data();
    if (auto *logic = data->get_logic())
      actual_limits = logic->get_sample_count();
    if (!actual_limits && data->get_analog())
      actual_limits = data->get_analog()->get_sample_count();
    if (!actual_limits)
      actual_limits = data->_cur_samplelimits;
  }
  doc->set_samplelimits(actual_limits);
  doc->set_trigger_pos(_state->view_data()->_trig_pos);

  // Zero-copy: share the shared_ptr (increment ref count) instead of
  // deep-copying GB of snapshot data. Both SessionData and SessionDocument
  // now point to the same underlying snapshot. When SessionData::clear()
  // resets its shared_ptr (for the next capture), the snapshot stays alive
  // because SessionDocument still holds a reference.
  doc->share_from_logic(_state->view_data()->logic_shared());
  doc->share_from_analog(_state->view_data()->analog_shared());
  doc->share_from_dso(_state->view_data()->dso_shared());
  return true;
}

void SigSession::attach_data_to_signal(SessionData *data) {
  _decode_task_manager->attach_data_to_signal(data);
}

// --- FilterProcessor forwarding wrappers ----------------------------------
void SigSession::set_glitch_filter(
    const std::map<int, uint32_t> &thresholds,
    const std::map<int, GlitchFilterMode> &filter_modes) {
  _filter_processor->set_glitch_filter(thresholds, filter_modes);
}
void SigSession::clear_glitch_filter() {
  _filter_processor->clear_glitch_filter();
}
bool SigSession::request_clear_glitch_filter() {
  return _filter_processor->request_clear_glitch_filter();
}
bool SigSession::is_glitch_filter_active() {
  return _filter_processor->is_glitch_filter_active();
}

void SigSession::set_signal_invert(const std::vector<bool> &channels) {
  _filter_processor->set_signal_invert(channels);
}
void SigSession::clear_signal_invert() {
  _filter_processor->clear_signal_invert();
}
bool SigSession::request_clear_signal_invert() {
  return _filter_processor->request_clear_signal_invert();
}
bool SigSession::is_signal_invert_active() {
  return _filter_processor->is_signal_invert_active();
}

void SigSession::start_all_decode_tasks() {
  _decode_task_manager->start_all_decode_tasks();
}

// on_snapshot_edited() removed: the post-edit decode replay is now an explicit
// COMMAND issued by FilterProcessor BEFORE it broadcasts GlitchFilterCompleted
// / SignalInvertCompleted etc. (ISessionCoordination::restart_decode_tasks),
// instead of a state transition performed inside the notice's subscriber —
// which is what the AGENTS.md Command/Notice split forbids and what the
// notification-system audit in the V1.6.4 section was cleaning up.

// --- DecodeTaskManager forwarding wrappers --------------------------------
void SigSession::rst_decoder(int index, data::SessionDocument *doc) {
  _decode_task_manager->rst_decoder(index, doc);
}

void SigSession::rst_decoder_by_key_handel(void *handel,
                                           data::SessionDocument *doc) {
  _decode_task_manager->rst_decoder_by_key_handel(handel, doc);
}

void SigSession::remove_decode_task(
    std::shared_ptr<data::DecoderStack> stack) {
  _decode_task_manager->remove_decode_task(stack);
}

DiskCacheStats SigSession::disk_cache_stats() {
  // 阶段13 第一批：一次性快照，取代原先 6 个独立查询（消费方连调多次
  // 会取到不同瞬间的值）。口径保持不变：
  //   内存 = 已采集逻辑字节数（样本数/8, 8 samples/byte, raw 无压缩）
  //   磁盘 = mmap 分配器当前文件大小（磁盘当内存, OS 页缓存管理）
  DiskCacheStats st;

  auto *snap = get_logic_snapshot();
  if (snap) {
    st.disk_cache_active = snap->is_disk_cache_active();
    st.memory_bytes = snap->get_sample_count() / 8;
    st.disk_bytes = snap->get_mmap_total_bytes();
    if (st.disk_cache_active) {
      st.write_speed_mbps = snap->get_disk_write_speed_mbps();
      st.write_queue_depth = snap->get_disk_write_queue_depth();
    }
  }

  // 写盘队列/速度原实现读的是执行缓冲 view_data 的逻辑快照；上述
  // get_logic_snapshot() 在 view_data 为空时会回退 active document，
  // 语义等价且更完整（切 tab 查看历史文档时也能报告其缓存状态）。
  st.disk_full = false; // 磁盘写满指示：当前无实现（原 is_disk_write_disk_full）
  return st;
}

// ============================================================================
// USB hotplug (libsigrok sr_listen_hotplug) — Tasks 9/10/11 + Task 4/5.
//
// Flow: libsigrok internal GThread -> hotplug_cb_ (static trampoline) ->
//   QMetaObject::invokeMethod(Qt::QueuedConnection) ->
//   on_hotplug_event_() (main thread, safe to touch Qt / EventBus).
//
// Reconnect tolerance: on DETACH during capture, start a 500ms watchdog.
// If ATTACH arrives before timeout, update_device_handle_() rebinds the
// active sdi to the re-enumerated device (matched by VID/PID). Otherwise
// stop_capture() + broadcast DeviceDetached.
//
// Device identification (Task 4): sr_hotplug_callback now receives the
// libusb_device* for BOTH ATTACH and DETACH (see hotplug.c). For DETACH,
// is_current_device_gone_() compares the detached device_handle pointer
// value against sr_dev_inst_libusb_device_get() of the active sdi — a pure
// value comparison that is safe even after libusb frees the underlying
// device (no dereference). For ATTACH, update_device_handle_() matches by
// VID/PID via sr_dev_inst_usb_vidpid_get() (the freshly-scanned sdis have
// no open handle, so pointer comparison is not possible there).
// ============================================================================

void SigSession::hotplug_cb_(int event, void *user_data, void *device_handle) {
  // Runs on a libsigrok internal GThread — MUST NOT touch Qt objects.
  // Forward to the main thread via Qt::QueuedConnection so on_hotplug_event_
  // can safely use QTimer / EventBus / DeviceAgent. device_handle is
  // captured by value (a raw libusb_device* for both ATTACH and DETACH).
  // Comparing the captured value later is safe even if libusb has since
  // freed the underlying device — only the pointer VALUE is compared,
  // never dereferenced.
  SigSession *self = static_cast<SigSession*>(user_data);
  if (!self)
    return;
  // SigSession is NOT a QObject — use EventBus::post_async_dispatch to
  // forward to the main thread. This uses QCoreApplication::postEvent
  // (not QMetaObject::invokeMethod) to avoid creating QThreadData on the
  // hotplug thread, which would crash on thread exit (see eventbus.h:100-111).
  // `self` is safe to capture: SigSession outlives libusb hotplug thread
  // (joined in uninit() before _state is destroyed).
  self->_event_bus->dispatch_async([self, event, device_handle]() {
    self->on_hotplug_event_(event, device_handle);
  });
}

void SigSession::on_hotplug_event_(int event, void *device_handle) {
  // Main thread — safe to touch Qt objects and the EventBus.
  if (event == SR_HOTPLUG_ATTACH) {
    // If the reconnect watchdog is active, this is the device returning
    // during an in-flight capture — stop the watchdog and rebind the sdi
    // to the freshly-enumerated device (matched by VID/PID).
    if (reconnect_timer_ && reconnect_timer_->isActive()) {
      reconnect_timer_->stop();
      update_device_handle_(device_handle);
      return;
    }
    pxv_info("Hotplug: device arrived");
    if (defer_device_rescan_if_capturing())
      return;
    rescan_and_notify_arrival_();
  } else if (event == SR_HOTPLUG_DETACH) {
    pxv_info("Hotplug: device detached");
    // Identify whether the detached device is the currently-open one by
    // comparing the libusb_device* pointer value (Task 4).
    if (!is_current_device_gone_(device_handle)) {
      // A different (non-current) device detached — refresh the device
      // list so the UI dropdown is up to date, but don't disturb the
      // current capture.
      if (!defer_device_rescan_if_capturing())
        refresh_device_list();
      return;
    }
    // Current device gone.
    if (_state->is_working()) {
      // Capture in flight — give the device a 500ms grace period to
      // re-enumerate (e.g. firmware re-download) before tearing down.
      // 采集期间**不能**在这里关句柄：驱动还有在途的 libusb transfer，
      // hw_usb_close() 只 release+close、不 cancel，会把回调的句柄变成悬空。
      // 关句柄放在 stop_capture() 之后的 on_reconnect_timeout_() 里。
      start_reconnect_watchdog_();
    } else {
      // Idle — 先放掉陈旧句柄再刷列表（顺序要紧：rescan 里的 libusb_open
      // 只有在我们自己不再持有该设备时才可能成功）。
      //
      // 为什么必须放：设备已经不在总线上，可 libusb_device_handle 还开着。
      // 上位机重新枚举同一台设备后，本进程若仍持有该设备对象，扫描阶段的
      // libusb_open 会被 WinUSB 拒绝（CreateFileA → ERROR_ACCESS_DENIED →
      // LIBUSB_ERROR_ACCESS）：既读不到 logic_mode（设备列表把 16 Pro 显示成
      // "channel 32"），也让用户重新选中这台设备时根本打不开。
      // 实测 2026-10-10：拔插一次必现。
      // 只关句柄、保留 DeviceAgent 的身份信息，界面照旧显示这台掉线的设备。
      _state->device_agent().close_stale_handle();
      refresh_device_list();
      _event_bus->broadcast_async<interface::DeviceDetached>({});
    }
  }
}

bool SigSession::defer_device_rescan_if_capturing() {
  if (!_device_rescan_gate->defer_if_capturing())
    return false;
  pxv_info("Hotplug: capture in progress, device rescan deferred");
  return true;
}

void SigSession::rescan_and_notify_arrival_() {
  // Filter out unsupported USB devices (e.g. ESP32 CDC serial, keyboards).
  // libusb hotplug fires for ANY USB attach/detach. sr_driver_scan reallocates
  // sdi pointers on every call, so pointer comparison is unreliable — compare
  // connection_id (USB port path) instead, which is stable across rescans.
  auto &old_sdis = _state->device_agent().scanned_sdi();
  std::set<std::string> old_conn_ids;
  for (auto *sdi : old_sdis) {
    const char *cid = sr_dev_inst_connid_get(sdi);
    if (cid)
      old_conn_ids.insert(cid);
  }
  refresh_device_list();
  auto &new_sdis = _state->device_agent().scanned_sdi();
  bool has_new_device = false;
  for (auto *sdi : new_sdis) {
    const char *cid = sr_dev_inst_connid_get(sdi);
    if (cid && old_conn_ids.find(cid) == old_conn_ids.end()) {
      has_new_device = true;
      break;
    }
  }
  if (has_new_device) {
    _event_bus->broadcast_async<interface::UsbDeviceArrived>({});
  } else {
    pxv_info("Hotplug: no new supported device found, ignoring");
  }
}

void SigSession::start_reconnect_watchdog_() {
  if (!reconnect_timer_) {
    // SigSession is NOT a QObject — QTimer cannot be parented to `this`.
    // unique_ptr manages lifetime. The connect context argument uses qApp
    // to ensure the lambda runs on the main thread.
    reconnect_timer_ = std::make_unique<QTimer>(nullptr);
    reconnect_timer_->setSingleShot(true);
    QObject::connect(reconnect_timer_.get(), &QTimer::timeout, qApp, [this]() {
      this->on_reconnect_timeout_();
    });
  }
  reconnect_timer_->start(500);  // 500ms grace period
  pxv_info("Device detached during capture, waiting 500ms for reconnect...");
}

void SigSession::on_reconnect_timeout_() {
  pxv_info("Reconnect timeout, stopping capture");
  if (_capture_manager) {
    _capture_manager->stop_capture();
  }
  refresh_device_list();
  _event_bus->broadcast_async<interface::DeviceDetached>({});
}

bool SigSession::is_current_device_gone_(void *device_handle) {
  // Conservative fallback: no device_handle means we can't identify the
  // detached device, so assume the worst (current device may be gone).
  // This preserves the pre-Task-4 behavior for any path that still passes
  // nullptr (e.g. a future libsigrok backend without libusb_device* support).
  if (!device_handle)
    return true;

  DeviceAgent *agent = get_device();
  // No active device — a DETACH can't affect us. Return false so the caller
  // only refreshes the device list without triggering the watchdog.
  if (!agent || !agent->have_instance())
    return false;

  // Get the current device's libusb_device*. This is a pointer-identity
  // comparison: even after libusb frees the underlying device (which
  // happens after the hotplug callback returns), comparing two pointer
  // VALUES is safe — no dereference is performed. If the values match, the
  // detached device IS the currently-open one.
  void *cur_dev = agent->get_libusb_device();
  // If we can't get the current device's libusb_device* (e.g. handle was
  // never opened, or non-USB device), be conservative.
  if (!cur_dev)
    return true;

  return cur_dev == device_handle;
}

void SigSession::update_device_handle_(void *device_handle) {
  // Task 5: rebind the active sdi to a freshly-scanned device matching the
  // current device's VID/PID. device_handle (the ATTACHed libusb_device*) is
  // reserved for future pointer-based matching; freshly-scanned sdis have
  // no open handle so pointer comparison isn't possible — VID/PID is the
  // reliable identity for a re-enumerated device.
  (void)device_handle;

  DeviceAgent *agent = get_device();
  if (!agent || !agent->have_instance()) {
    pxv_warn("update_device_handle_: no active device to rebind");
    return;
  }

  // Step 1: capture the current device's VID/PID and sdi pointer BEFORE any
  // state changes. The VID/PID is the identity to match against; old_sdi is
  // used to skip the stale entry in the refreshed list (the driver may or
  // may not free old sdis on re-scan — skipping by pointer avoids matching
  // a freed/reused entry). These must be captured now because release()
  // below clears _di.
  uint16_t cur_vid = 0, cur_pid = 0;
  if (!agent->get_vid_pid(cur_vid, cur_pid)) {
    pxv_warn("update_device_handle_: cannot get current VID/PID, stopping capture");
    stop_capture();
    set_default_device();
    return;
  }
  struct sr_dev_inst *old_sdi = agent->inst();

  // Step 2: stop any in-flight capture and release the old device. release()
  // closes the old sdi (sr_dev_close) and clears _di, so the subsequent
  // refresh_device_list() (which may free old sdis via sr_driver_scan) cannot
  // cause a use-after-free on _di. Doing release() BEFORE refresh is
  // critical: if we refreshed first, sr_driver_scan could free the old sdi
  // while _di still pointed to it, and release()'s sr_dev_close(_di) would
  // then be a use-after-free.
  if (_state->is_working())
    stop_capture();
  agent->release();

  // Step 3: refresh the scanned device list so the re-enumerated device is
  // present among the freshly-scanned sdis.
  refresh_device_list();

  // Step 4: find a freshly-scanned sdi matching the current VID/PID. Skip
  // the old sdi pointer (now closed; may have been freed by the driver
  // during re-scan — comparing the pointer VALUE is safe even if freed,
  // since no dereference is performed).
  const auto &sdis = agent->scanned_sdi();
  ds_device_handle new_handle = NULL_HANDLE;
  for (size_t i = 0; i < sdis.size(); i++) {
    struct sr_dev_inst *sdi = sdis[i];
    if (!sdi || sdi == old_sdi)
      continue;
    uint16_t vid = 0, pid = 0;
    if (sr_dev_inst_usb_vidpid_get(sdi, &vid, &pid) == SR_OK &&
        vid == cur_vid && pid == cur_pid) {
      new_handle = (ds_device_handle)(i + 1);  // handle = index + 1
      break;
    }
  }

  if (new_handle == NULL_HANDLE) {
    // Step 5: no match — fall back to default device (capture already
    // stopped above). set_default_device() will refresh + pick a device.
    pxv_warn("Device reconnected but vid:pid %04x:%04x not found in scanned list, stopping capture",
             cur_vid, cur_pid);
    set_default_device();
    return;
  }

  // Step 5: match found — open the new device (sr_dev_open inside
  // open_by_handle) and rebind DeviceAgent. open_by_handle creates a fresh
  // sr_session and re-registers the datafeed callback (stored in _datafeed_cb,
  // which survives release()). The in-flight capture was stopped in step 2
  // (the old USB handle was dead anyway); the user can restart capture to
  // resume with the new device.
  pxv_info("update_device_handle_: rebinding to vid:pid %04x:%04x (handle=%llu)",
           cur_vid, cur_pid, (unsigned long long)new_handle);
  if (!agent->open_by_handle(new_handle, _sr_ctx)) {
    pxv_err("update_device_handle_: open_by_handle failed, setting default device");
    set_default_device();
    return;
  }
  agent->update();
  pxv_info("Device reconnected, handle rebound");
}

} // namespace pv
