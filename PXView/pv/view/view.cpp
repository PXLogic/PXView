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

#include <cassert>
#include <cmath>
#include <limits.h>
#include <memory>
#include <cstring>

#include <QCursor>
#include <QEvent>
#include <QMouseEvent>
#include <QPaintEvent>
#include <QPainter>
#include <QScreen>
#include <QScrollBar>
#include <QSizeF>
#include <QtGlobal>
#include <algorithm>

#include "pv/api/types.h"
#include "pv/view/trace/decodetrace.h"
#include "pv/view/component/devmode.h"
#include "pv/view/component/glitchfilterpopup.h"
#include "pv/view/component/header.h"
#include "pv/view/trace/lissajoustrace.h"
#include "pv/view/trace/mathtrace.h"
#include "pv/view/component/ruler.h"
#include "pv/view/signal/signal.h"
#include "pv/view/trace/spectrumtrace.h"
#include "pv/view/trace/trace.h"
#include "pv/view/view.h"
#include "pv/view/view_cursors.h"
#include "pv/view/view_data_sync.h"
#include "pv/view/view_derived_traces.h"
#include "pv/view/view_glitch_filter.h"
#include "pv/view/view_layout.h"
#include "pv/view/view_signal_sync.h"
#include "pv/view/component/viewstatus.h"
#include "pv/view/viewport/viewport.h"
#include "pv/toolbars/samplingbar.h"

#include "pv/core/appcontrol.h"
#include "pv/config/appconfig.h"
#include "pv/data/snapshot/logicsnapshot.h"
#include "pv/data/document/sessiondocument.h"
#include "pv/data/stack/spectrumstack.h"
#include "pv/dialogs/lissajousoptions.h"
#include "pv/base/pxvdef.h"
#include "pv/base/log.h"
#include "pv/base/perf.h"
#include <string>
#include <thread>

#ifdef _WIN32
// P3-D6: process-CPU sampling (GetProcessTimes) for the event-lag timer, to
// tell "main thread starved by decode threads saturating all cores" apart from
// "main thread busy in an uninstrumented function". WIN32_LEAN_AND_MEAN avoids
// winsock shadowing Qt's connect; NOMINMAX avoids the min/max macros.
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#endif
#include "pv/session/sigsession.h"
#include "pv/widgets/hoversplitter.h"

using namespace std;

namespace pv {
namespace view {

const int View::LabelMarginWidth = 70;
const int View::RulerHeight = 50;

const int View::MaxScrollValue = INT_MAX / 2;
const int View::MaxHeightUnit = 24;
const int View::MinSignalHeight = 10;
const int View::MaxSignalHeight = 500;

// const int View::SignalHeight = 30;s
const int View::SignalMargin = IRenderView::SignalMargin;
const int View::SignalSnapGridSize = 10;

const QColor View::CursorAreaColour(220, 231, 243);
const QSizeF View::LabelPadding(4, 4);
const QString View::Unknown_Str = "########";

View::View(SigSession *session, pv::toolbars::SamplingBar *sampling_bar,
           QWidget *parent)
    : QScrollArea(parent), _sampling_bar(sampling_bar),
      _trig_hoff(0),
      _hover_point(-1, -1), _dso_auto(true), _show_lissajous(false) {
  _session = session;
  _device_agent = session->device();

  // Phase E: initialise the three delegate classes. Must happen before any
  // call that forwards through the inline facades (e.g. headerWidth() →
  // get_traces() → get_derived->_own_decode_traces() → sync_derived_traces()).
  _layout = std::make_unique<ViewLayout>(this);
  _cursors = std::make_unique<ViewCursors>(this);
  _derived = std::make_unique<ViewDerivedTraces>(this);
  // Phase J: initialise the three new delegate classes (signal-sync /
  // glitch-filter / data-sync). Must happen before any call that forwards
  // through the inline facades (e.g. signals_changed → _signal_sync).
  _signal_sync = std::make_unique<ViewSignalSync>(this);
  _glitch_filter = std::make_unique<ViewGlitchFilter>(this);
  _data_sync = std::make_unique<ViewDataSync>(this);

  // The data source must be assigned only after every delegate exists.
  // During construction we set the fields directly instead of going through
  // set_data_source(), because that path calls rebuild_signals() and updates
  // the viewports, none of which are created yet at this point.
  _data_sync->set_data_source_ptr(session);
  _data_sync->set_document_ptr(nullptr);

  // 绘制节奏：主重绘合并 + 缩放/平移动画共用同一帧率上限（AppConfig 可配，
  // 在“参数设置”里修改；运行时热更新见 on_setting_changed）。
  const int frame_ms = AppConfig::Instance().view_frame_interval_ms();

  // Visible-range debounce timer: coalesce bursts of scale/offset/resize
  // changes into a single visible_range_changed() emission so listeners
  // (e.g. ProtocolDock) don't reset their model on every pixel of a drag.
  _viewport_change_timer = new QTimer(this);
  _viewport_change_timer->setSingleShot(true);
  _viewport_change_timer->setInterval(100);
connect(_viewport_change_timer, &QTimer::timeout, this,
[this]() { emit visible_range_changed(); });

// P1-A: Delayed view-update coalescing timer — merges bursts of
// viewport_update() calls into a single repaint at most once per frame
// (frame_ms, 由帧率上限换算).  This prevents UI stutter when the decode
// thread fires many new_decode_data signals in rapid succession.
_delayed_view_update_timer = new QTimer(this);
_delayed_view_update_timer->setSingleShot(true);
_delayed_view_update_timer->setInterval(frame_ms);
connect(_delayed_view_update_timer, &QTimer::timeout, this, [this]() {
  if (_delayed_view_update_pending) {
    // A full update was requested (e.g. zoom/scroll/resize/decode-done) —
    // it supersedes any pending decode-only repaint.
    _delayed_view_update_pending = false;
    _decode_only_repaint_pending = false;
    PXV_PERF_ADD(::pv::base::perf::MetricId::RepaintDelayed, 1);
    PXV_PERF_ADD(::pv::base::perf::MetricId::RepaintDelayedFull, 1);
    viewport_update();
  } else if (_decode_only_repaint_pending) {
    // P2: decode-growth repaint — decode trace layer only, no signal-pixmap
    // rebuild (skips set_decode_dirty()).
    _decode_only_repaint_pending = false;
    PXV_PERF_ADD(::pv::base::perf::MetricId::RepaintDelayed, 1);
    PXV_PERF_ADD(::pv::base::perf::MetricId::RepaintDelayedDecodeOnly, 1);
    viewport_update_decode_only();
  }
});

// 滚轮缩放动画帧定时器。只在动画期间运行：由 zoom_animated()
// 启动、on_zoom_anim_tick() 在到达终点时自行停止。周期取 frame_ms
// （由帧率上限换算），即每帧推进一次插值。
_zoom_anim_timer = new QTimer(this);
_zoom_anim_timer->setSingleShot(false);
_zoom_anim_timer->setInterval(frame_ms);
connect(_zoom_anim_timer, &QTimer::timeout, this, &View::on_zoom_anim_tick);

// 水平平移动画帧定时器（边沿导航等程序化跳转）。同样只在动画期间运行：
// 由 pan_animated() 启动、on_pan_anim_tick() 在到达终点时自行停止。
_pan_anim_timer = new QTimer(this);
_pan_anim_timer->setSingleShot(false);
_pan_anim_timer->setInterval(frame_ms);
connect(_pan_anim_timer, &QTimer::timeout, this, &View::on_pan_anim_tick);

#ifdef PXV_PERF
// P3-D4: main-thread event-loop lag detector. A 100ms periodic tick; if the
// GUI thread is blocked (freeze) the tick fires late and the overshoot is
// recorded in the perf log (EVENT_LAG_MAX). This distinguishes "main thread
// blocked" from "decode threads busy" as the cause of perceived freezing.
// P3-D6: also samples the whole-process CPU utilisation per tick (CPU_UTIL_MAX
// in cores) → high util alongside a large EVENT_LAG_MAX means the decode
// threads saturate the machine and starve the GUI thread.
_event_lag_timer = new QTimer(this);
// 10ms instead of the historical 100ms: a 100ms tick can only resolve freezes
// longer than ~100ms, which misses the single-frame stalls that actually show
// up as jank. The registry owns the expected interval so the overshoot maths
// stays in one place.
_event_lag_timer->setInterval(10);
pv::base::perf::set_heartbeat_interval_ms(10);
connect(_event_lag_timer, &QTimer::timeout, this, []() {
  PXV_PERF_HEARTBEAT();
#ifdef _WIN32
  // CPU utilisation is sampled on a ~100ms window, NOT on every 10ms tick:
  // GetProcessTimes only updates at the Windows scheduler granularity
  // (~15.6ms), so a 10ms window alternates between "no delta" and "double
  // delta" and the ratio becomes nonsense (measured: 172 cores). The freeze
  // detector needs the fine tick; this metric does not.
  static int _cpu_tick = 0;
  if (++_cpu_tick < 10)
    return;
  _cpu_tick = 0;
  static ULARGE_INTEGER _last_kt{}, _last_ut{};
  static std::chrono::steady_clock::time_point _last_cpu_t{};
  FILETIME _ct, _et, _kt, _ut;
  if (GetProcessTimes(GetCurrentProcess(), &_ct, &_et, &_kt, &_ut)) {
    ULARGE_INTEGER k, u;
    k.LowPart = _kt.dwLowDateTime; k.HighPart = _kt.dwHighDateTime;
    u.LowPart = _ut.dwLowDateTime; u.HighPart = _ut.dwHighDateTime;
    const auto now = std::chrono::steady_clock::now();
    if (_last_cpu_t.time_since_epoch().count() != 0) {
      const double sec =
          std::chrono::duration<double>(now - _last_cpu_t).count();
      // 100ns FILETIME units -> ms, delta user+kernel since last tick.
      const double cpu_ms =
          static_cast<double>(((k.QuadPart - _last_kt.QuadPart) +
                   (u.QuadPart - _last_ut.QuadPart))) /
          10000.0;
      const double util = sec > 0 ? cpu_ms / (sec * 1000.0) : 0.0;
      PXV_PERF_GAUGE(::pv::base::perf::MetricId::CpuUtilMax, util);
    }
    _last_kt = k; _last_ut = u; _last_cpu_t = now;
  }
#endif
});
_event_lag_timer->start();
#endif

setHorizontalScrollBarPolicy(Qt::ScrollBarAlwaysOn);
  setStyleSheet(
      QString("QScrollBar:vertical { margin-top: %1px; }").arg(RulerHeight));

  connect(horizontalScrollBar(), &QScrollBar::valueChanged, this,
          &View::h_scroll_value_changed);
  connect(verticalScrollBar(), &QScrollBar::valueChanged, this,
          &View::v_scroll_value_changed);

  // trace viewport map
  _trace_view_map[SR_CHANNEL_LOGIC] = TIME_VIEW;
  _trace_view_map[SR_CHANNEL_GROUP] = TIME_VIEW;
  _trace_view_map[SR_CHANNEL_DECODER] = TIME_VIEW;
  _trace_view_map[SR_CHANNEL_ANALOG] = TIME_VIEW;
  _trace_view_map[SR_CHANNEL_DSO] = TIME_VIEW;
  _trace_view_map[SR_CHANNEL_FFT] = FFT_VIEW;
  _trace_view_map[SR_CHANNEL_LISSAJOUS] = TIME_VIEW;
  _trace_view_map[SR_CHANNEL_MATH] = TIME_VIEW;

  _active_viewport = nullptr;
  _header_collapsed = false;
  _ruler = new Ruler(*this);
  _header = new Header(*this);
  _devmode = new DevMode(this, session);

  setViewportMargins(headerWidth(), RulerHeight, 0, 0);

  // windows splitter
  _time_viewport = new Viewport(*this, TIME_VIEW);
  _time_viewport->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
  _time_viewport->setMinimumHeight(100);

  _fft_viewport = new Viewport(*this, FFT_VIEW);
  _fft_viewport->setVisible(false);
  _fft_viewport->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);
  _fft_viewport->setMinimumHeight(100);

  _vsplitter = new pv::widgets::HoverSplitter(this);
  _vsplitter->setOrientation(Qt::Vertical);
  _vsplitter->setSizePolicy(QSizePolicy::Preferred, QSizePolicy::Preferred);

  _viewport_list.push_back(_time_viewport);
  _vsplitter->addWidget(_time_viewport);
  _vsplitter->setCollapsible(0, false);
  _vsplitter->setStretchFactor(0, 2);
  _viewport_list.push_back(_fft_viewport);
  _vsplitter->addWidget(_fft_viewport);
  _vsplitter->setCollapsible(1, false);
  _vsplitter->setStretchFactor(1, 1);

  _viewcenter = new QWidget(this);
  _viewcenter->setContentsMargins(0, 0, 0, 0);
  QGridLayout *layout = new QGridLayout(_viewcenter);
  layout->setSpacing(0);
  layout->setContentsMargins(0, 0, 0, 0);
  _viewcenter->setLayout(layout);
  layout->addWidget(_vsplitter, 0, 0);
  _viewbottom = new ViewStatus(_session, *this);
  _viewbottom->setFixedHeight(StatusHeight);
  _viewbottom->hide();
  _viewbottom->setParent(_time_viewport);
  _viewbottom->setGeometry(0, _time_viewport->height() - StatusHeight,
                           _time_viewport->width(), StatusHeight);

#ifdef Q_OS_DARWIN
  QWidget *lineSpan = new QWidget(this);
  lineSpan->setFixedHeight(10);
  layout->addWidget(lineSpan, 2, 0);
#endif

  setViewport(_viewcenter);

  _time_viewport->installEventFilter(this);
  _fft_viewport->installEventFilter(this);
  _ruler->installEventFilter(this);
  _header->installEventFilter(this);
  _devmode->installEventFilter(this);

  // tr
  _viewcenter->setObjectName("ViewArea_center");
  _ruler->setObjectName("ViewArea_ruler");
  _header->setObjectName("ViewArea_header");

QColor fore(QWidget::palette().color(QWidget::foregroundRole()));
fore.setAlpha(View::BackAlpha);

  _cursors->init_cursors(fore);

  connect(_time_viewport, &Viewport::measure_updated, this,
          &View::on_measure_updated);
  connect(_time_viewport, &Viewport::prgRate, this, &View::prgRate);
  connect(_fft_viewport, &Viewport::measure_updated, this,
          &View::on_measure_updated);

  connect(_vsplitter, &QSplitter::splitterMoved, this, &View::splitterMoved);

  connect(_header, &Header::traces_moved, this, &View::on_traces_moved);
  connect(_header, &Header::header_updated, this, &View::header_updated);
  connect(_header, &Header::show_glitch_filter_popup, this,
          &View::on_show_glitch_filter_popup);
  connect(_header, &Header::clear_glitch_filter_requested, this,
          &View::on_clear_glitch_filter_requested);
  connect(_header, &Header::toggle_signal_invert_requested, this,
          &View::on_toggle_invert_requested);
  connect(_devmode, &DevMode::header_collapse_changed, this,
          &View::on_header_collapse_changed);
  connect(_devmode, &DevMode::mode_change_requested, this,
          [this](int mode) { _data_sync->data_source_ptr()->switch_work_mode(mode); });
  connect(_devmode, &DevMode::stop_capture_requested, this,
          [this]() { _data_sync->data_source_ptr()->stop_capture(); });
  connect(_devmode, &DevMode::save_session_requested, this,
          [this]() { _data_sync->data_source_ptr()->session_save(); });
  connect(_devmode, &DevMode::close_file_requested, this,
          [this](ds_device_handle dev_handle) { _data_sync->data_source_ptr()->close_file(dev_handle); });

  // Glitch filter popup (View-owned). Created up-front and reused via
  // open_for_signal() so the histogram cache persists across open/close.
  auto *popup = new GlitchFilterPopup(*this, this);
  popup->hide();
  _glitch_filter->set_glitch_filter_popup(popup);
  connect(popup, &GlitchFilterPopup::preview_changed, this,
          &View::on_glitch_preview_changed);
  connect(popup, &GlitchFilterPopup::apply_requested, this,
          &View::on_glitch_apply_requested);
  connect(popup, &GlitchFilterPopup::closed, this,
          &View::on_glitch_popup_closed);
  connect(popup, &GlitchFilterPopup::apply_batch_requested, this,
          &View::on_apply_batch_requested);
  connect(popup, &GlitchFilterPopup::preview_batch_changed, this,
          &View::on_preview_batch_changed);

  AppConfig::Instance().register_setting_listener(this);

  ADD_UI(this);
}

View::~View() {
  _destroying = true;
  AppConfig::Instance().unregister_setting_listener(this);

  // Disconnect signals and remove event filters before child destruction
  // to prevent callbacks on partially-destroyed View
  disconnect(_header, nullptr, this, nullptr);
  disconnect(_devmode, nullptr, this, nullptr);
  auto *gfp = _glitch_filter->glitch_filter_popup();
  if (gfp) {
    disconnect(gfp, nullptr, this, nullptr);
  }
  _header->removeEventFilter(this);
  _ruler->removeEventFilter(this);
  _devmode->removeEventFilter(this);
  _time_viewport->removeEventFilter(this);
  _fft_viewport->removeEventFilter(this);

// unique_ptr in _own_signals auto-deletes all Signal elements.
_signal_sync->own_signals().clear();
  // Drop preview-range cache keys (LogicSignal pointers now dangling).
  _glitch_filter->clear_preview_ranges();

  // Clean up View-owned wrapper traces (these wrap Core layer Stack/Model
  // objects and are owned by the View, not by the data source).
  _derived->cleanup();

// Destroy the glitch filter popup (View-owned QWidget). Qt would also
// delete it as a child widget, but explicit reset here guarantees the
// closed() signal cannot fire mid-destruction. unique_ptr in ViewGlitchFilter
// handles deletion via set_glitch_filter_popup(nullptr).
_glitch_filter->set_glitch_filter_popup(nullptr);

  // Cursor state (trig/search cursors included) is now fully owned and
  // cleaned up by ViewCursors' destructor. No cross-class deletion needed.
  REMOVE_UI(this);
}

void View::on_setting_changed(const QString &group, const QString &key,
                              const QVariant &value) {
  Q_UNUSED(group);
  Q_UNUSED(value);
  if (key == pv::config::keys::App::viewMaxFps)
    apply_frame_rate();
}

void View::apply_frame_rate() {
  const int ms = AppConfig::Instance().view_frame_interval_ms();
  if (_delayed_view_update_timer)
    _delayed_view_update_timer->setInterval(ms);
  if (_zoom_anim_timer)
    _zoom_anim_timer->setInterval(ms);
  if (_pan_anim_timer)
    _pan_anim_timer->setInterval(ms);
  if (_benchmark_timer)
    _benchmark_timer->setInterval(ms > 0 ? ms : 7);
}

void View::start_benchmark(int duration_ms) {
  if (duration_ms <= 0) {
    stop_benchmark();
    return;
  }
  if (!_benchmark_timer) {
    _benchmark_timer = new QTimer(this);
    connect(_benchmark_timer, &QTimer::timeout, this, [this]() {
      viewport_update();
    });
  }
  if (!_benchmark_stop_timer) {
    _benchmark_stop_timer = new QTimer(this);
    _benchmark_stop_timer->setSingleShot(true);
    connect(_benchmark_stop_timer, &QTimer::timeout, this, [this]() {
      stop_benchmark();
    });
  }
  const int interval = AppConfig::Instance().view_frame_interval_ms();
  _benchmark_timer->setInterval(interval > 0 ? interval : 7);
  _benchmark_timer->start();
  _benchmark_stop_timer->start(duration_ms);
}

void View::stop_benchmark() {
  if (_benchmark_timer && _benchmark_timer->isActive())
    _benchmark_timer->stop();
  if (_benchmark_stop_timer && _benchmark_stop_timer->isActive())
    _benchmark_stop_timer->stop();
}

void View::set_data_source(pv::data::DataSource *source) {
  _data_sync->set_data_source(source);
  // Task C2.7: reconcile the View's rendering cursor list with the Core
  // CursorRegistry. This handles the headless -> GUI transition where MCP
  // added cursors to Core before the View existed. Safe to call on every
  // data-source binding (idempotent — only adds cursors that are missing).
  sync_cursors_from_core();
}

void View::clear_signal_data() { _data_sync->clear_signal_data(); }

void View::set_signal_data_from_source(pv::data::DataSource *source) {
  _data_sync->set_signal_data_from_source(source);
}

void View::set_data_document(pv::data::SessionDocument *doc) {
  _data_sync->set_data_document(doc);
}

void View::clone_signals_for_document(pv::data::SessionDocument *doc) {
  _data_sync->clone_signals_for_document(doc);
}

data::DataSource *View::document_snapshot_source() {
  return _data_sync->document_snapshot_source();
}

bool View::display_source_is_document() {
  return _data_sync->document_is_display_source();
}

void View::show_wait_trigger() { _time_viewport->show_wait_trigger(); }

void View::set_device() { _devmode->set_device(); }

void View::capture_init() { _data_sync->capture_init(); }

void View::set_update(Viewport *viewport, bool need_update) {
  viewport->set_need_update(need_update);
}

// IRenderView implementation (QML migration Phase 3, Task 3.1).
// Behavior-preserving bridges: string-based connect (Trace::resize is a
// private slot, unreachable via member pointer from here), Ruler static
// formatters (stateless), and the same Viewport* the interface pointer
// came from.
void View::set_update_viewport(IRenderViewport *viewport, bool need_update) {
  set_update(static_cast<Viewport *>(viewport), need_update);
}

void View::subscribe_resize(Trace *trace) {
  connect(this, SIGNAL(resize()), trace, SLOT(resize()));
}

QString View::format_real_time(uint64_t delta_index, uint64_t sample_rate) {
  return Ruler::format_real_time(delta_index, sample_rate);
}

QString View::format_real_freq(uint64_t delta_index, uint64_t sample_rate) {
  return Ruler::format_real_freq(delta_index, sample_rate);
}

QString View::format_freq(double period) {
  return Ruler::format_freq(period);
}

void View::set_all_update(bool need_update) {
  _time_viewport->set_need_update(need_update);
  _fft_viewport->set_need_update(need_update);
}

// 通道重排动画的每帧刷新入口（Trace::on_visual_v_offset_changed 调用）。
//
// 为什么不能用裸 update()：SignalPixmapPass 对信号 pixmap 有缓存，重建条件
// 包含 viewport 的 need_update 标志（见 render_pass.cpp 的 rebuild 判定）。
// 动画期间 scale/offset/signalHeight/vOffset 都没变，若不置 need_update，
// 该 pass 会走"只 blit 旧缓存"的快路径 —— 波形停在原位不动，动画看起来卡死。
// 所以这里必须 set_all_update(true) 强制重建，再让 viewport 与 header 重绘。
//
// header 画的是通道卡片与标签，且自身不做 pixmap 缓存，无条件 update() 即可。
void View::request_animation_repaint() {
  // 拖动/让位动画只改 time 通道的 visual 偏移（逻辑波形像素未变），只让 time
  // viewport 失效即可；不要再 set_all_update(true) 把 fft 也强制全量重建，否则
  // 每帧都要顺带重光栅化 fft 通道，是相比 PulseView 卡顿的次因之一。
  _time_viewport->set_need_update(true);
  if (_time_viewport)
    _time_viewport->update(UpdateEventType::UPDATE_EV_MS_MOVE);
  if (_header)
    _header->update();
  update();
}

double View::get_hori_res() { return _sampling_bar->get_hori_res(); }

void View::update_hori_res() {
  if (get_work_mode() == DSO) {
    _sampling_bar->hori_knob(0);
  }
}

void View::zoom_vertical(double steps) { _signal_sync->zoom_vertical(steps); }

void View::compute_signal_groups() { _signal_sync->compute_signal_groups(); }

QColor View::get_group_card_color() {
  return _signal_sync->get_group_card_color();
}

bool View::is_colored_card_mode() {
  return _signal_sync->is_colored_card_mode();
}

QColor View::get_group_card_color(int group_index) {
  return _signal_sync->get_group_card_color(group_index);
}

QColor View::get_trace_card_color(Trace *trace) {
  return _signal_sync->get_trace_card_color(trace);
}

void View::timebase_changed() { _data_sync->timebase_changed(); }

void View::set_preScale_preOffset() { set_scale_offset(_layout->preScale(), _layout->preOffset()); }

void View::schedule_visible_range_notify() {
  if (_viewport_change_timer) {
    _viewport_change_timer->start();
  }
}

void View::get_traces(int type, std::vector<Trace *> &traces) {
  _signal_sync->get_traces(type, traces);
}

bool View::compare_trace_v_offsets(const Trace *a, const Trace *b) {
  return ViewSignalSync::compare_trace_v_offsets(a, b);
}

bool View::compare_trace_view_index(const Trace *a, const Trace *b) {
  return ViewSignalSync::compare_trace_view_index(a, b);
}

bool View::compare_trace_y(const Trace *a, const Trace *b) {
  return ViewSignalSync::compare_trace_y(a, b);
}

void View::status_clear() {
  _time_viewport->clear_dso_xm();
  _time_viewport->clear_measure();
  _viewbottom->clear();
}

void View::repeat_unshow() { _viewbottom->repeat_unshow(); }

void View::frame_began() { _data_sync->frame_began(); }

void View::receive_end() { _data_sync->receive_end(); }

void View::receive_trigger(quint64 trig_pos1) {
  _data_sync->receive_trigger(trig_pos1);
}

void View::set_trig_pos(int percent) {
  auto *src = document_snapshot_source(); // 可为 null（外来采集）
  if (!src)
    return;
  uint64_t index = src->cur_samplelimits() * percent / 100;

  if (_data_sync->data_source_ptr()->have_view_data() == false || _data_sync->data_source_ptr()->is_working()) {
    set_trig_cursor_posistion(index);
  }
}

void View::normalize_layout() { _signal_sync->normalize_layout(); }

bool View::begin_trace_drag(Trace *dragged) {
  return _signal_sync->begin_trace_drag(dragged);
}

bool View::animate_make_way_for_drag(Trace *dragged) {
  return _signal_sync->animate_make_way_for_drag(dragged);
}

bool View::commit_trace_drag_order() {
  return _signal_sync->commit_trace_drag_order();
}

void View::cancel_trace_drag() { _signal_sync->cancel_trace_drag(); }

void View::cancel_trace_drag_interaction() {
  if (_header)
    _header->clear_interaction_state();
  else
    cancel_trace_drag();
}

void View::mode_changed() { _data_sync->mode_changed(); }

void View::signals_changed(const Trace *eventTrace) {
#ifdef PXV_PERF
  // P3-D5: timing candidate for the EVENT_LAG_MAX block — full signal
  // relayout (normalize + group + layout_time_signals).
  const auto _op_t0 = std::chrono::steady_clock::now();
#endif

  // 防御性清理:模式切换/加载文件/采集结束等路径会重建 _own_signals,
  // 旧 Signal/Trace 对象被销毁后, Header/Viewport 缓存的拖拽/悬停/右键
  // 上下文裸指针会悬垂,打开的毛刺滤波浮窗也可能引用旧 LogicSignal。
  // 注意:通道高度拖拽(仅 Header 命中)期间 mouseMove 也会调用本函数做增量
  // 重排,此时必须保留活动拖拽状态,故用 Header::mouse_is_down() 守卫。
  if (_header && !_header->mouse_is_down()) {
    _header->clear_interaction_state();
    if (auto *gfp = _glitch_filter->glitch_filter_popup()) {
      if (gfp->is_open())
        gfp->close();
    }
  }
  if (_time_viewport) {
    _time_viewport->clear_interaction_state();
    // P1: structural change (channel add/remove/enable/reorder) — invalidate
    // the cached static overlay layers (cards + separators + H/L labels).
    _time_viewport->set_overlay_dirty();
  }
  if (_fft_viewport) {
    _fft_viewport->clear_interaction_state();
    _fft_viewport->set_overlay_dirty();
  }

  _signal_sync->signals_changed(eventTrace);
  PXV_PERF_OP_MAX("signals_changed",
                  std::chrono::duration<double, std::milli>(
                      std::chrono::steady_clock::now() - _op_t0).count());
}

bool View::eventFilter(QObject *object, QEvent *event) {
  return _data_sync->eventFilter(object, event);
}

bool View::viewportEvent(QEvent *e) {
  switch (e->type()) {
  case QEvent::Paint:
  case QEvent::MouseButtonPress:
  case QEvent::MouseButtonRelease:
  case QEvent::MouseButtonDblClick:
  case QEvent::MouseMove:
  case QEvent::Wheel:
  case QEvent::Gesture:
    return false;

  default:
    return QAbstractScrollArea::viewportEvent(e);
  }
}

int View::headerWidth() { return _signal_sync->headerWidth(); }

void View::paintEvent(QPaintEvent *event) { QScrollArea::paintEvent(event); }

void View::scrollContentsBy(int dx, int dy) {
  (void)dx;
  (void)dy;
}

void View::resizeEvent(QResizeEvent *event) {
  _data_sync->resizeEvent(event);
}

void View::v_scroll_value_changed(int value) {
  _layout->set_vOffset(value);
  _header->update();
  // 重命名编辑框按内容坐标定位（header_resize 已减去 vOffset）；滚动后
  // 同步挪一次，否则正在编辑的输入框（Windows 下是独立弹出窗，按 nameEdit
  // 的位置跟随）会留在旧位置，和所在行错开。
  _header->header_resize();
  // P0: a pure vertical scroll does not change signal content, so do NOT mark
  // the decode/signal pixmap dirty. SignalPixmapPass sees the vOffset change
  // and reuses the cached bitmap via a vertical shift + exposed-band rebuild.
  viewport_update(false);
}

void View::data_updated() { _data_sync->data_updated(); }

void View::header_updated() {
  headerWidth();
  update_margins();

  // Update the scroll bars
  update_scroll();

  viewport_update();
  _header->update();
}

void View::on_header_collapse_changed(bool collapsed) {
  _header_collapsed = collapsed;
  headerWidth();
  update_margins();
  update_scroll();
  viewport_update();
  _header->update();
  _ruler->update();
}

void View::on_traces_moved() {
  update_scroll();
  set_update(_time_viewport, true);
  viewport_update();
}

void View::on_measure_updated() {
  _active_viewport = dynamic_cast<Viewport *>(sender());
  measure_updated();
}

QString View::get_measure(QString option) {
  if (_active_viewport) {
    return _active_viewport->get_measure(option);
  }
  return Unknown_Str;
}

QString View::get_index_delta(uint64_t start, uint64_t end) {
  return _data_sync->get_index_delta(start, end);
}

void View::set_measure_en(int enable) {
  _time_viewport->set_measure_en(enable);
  _fft_viewport->set_measure_en(enable);
}

void View::on_state_changed(bool stop) {
  if (stop) {
    _time_viewport->stop_trigger_timer();
    _fft_viewport->stop_trigger_timer();
  }
  update_scale_offset();
}

QRect View::get_view_rect() { return _data_sync->get_view_rect(); }

int View::get_work_mode() const {
  if (_data_sync->document_ptr() && _data_sync->document_ptr()->has_signal_config()) {
    return _data_sync->document_ptr()->get_signal_config().work_mode;
  }
  return _device_agent->get_work_mode();
}

bool View::is_logic_rendering_mode() const {
  // MSO (Mixed Signal Oscilloscope) = LOGIC + analog channels.
  // Core 层 SigSession 已将 LOGIC 与 MSO 合并处理（sigsession.cpp:1605/1612），
  // View 层所有原 `get_work_mode() == LOGIC` 的渲染/交互分支应统一改用本谓词，
  // 让 MSO 模式继承 LOGIC 的全部行为（主题色板注入、滤波浮窗、信号分组等）。
  const int mode = get_work_mode();
  return mode == LOGIC || mode == MSO;
}

int View::get_view_width() { return _data_sync->get_view_width(); }

int View::get_view_height() { return _data_sync->get_view_height(); }

int64_t View::get_logic_lst_data_offset() {
  return _data_sync->get_logic_lst_data_offset();
}

void View::scroll_to_logic_last_data_time() {
  _data_sync->scroll_to_logic_last_data_time();
}

void View::vDial_updated() { _data_sync->vDial_updated(); }

void View::dso_factor_updated() { _data_sync->dso_factor_updated(); }

// -- lissajous figure
void View::show_lissajous(bool show) {
	_show_lissajous = show;
	signals_changed(nullptr);
}

void View::set_decoder_analog_trigger_position(uint64_t sample_position,
                                                int display_position_percent) {
	// If hold is active, stage the trigger position for later commit.
	// Otherwise apply immediately.
	if (_decoder_analog_trigger_hold) {
		_decoder_analog_trigger_pending = true;
		_decoder_analog_trigger_pending_sample = sample_position;
		_decoder_analog_trigger_pending_percent = display_position_percent;
	} else {
		set_trig_pos(display_position_percent);
	}
}

void View::set_decoder_analog_trigger_display_hold(bool hold) {
	if (hold && !_decoder_analog_trigger_hold) {
		// Entering hold: freeze viewport updates until the trigger is committed.
		_decoder_analog_trigger_hold = true;
		_decoder_analog_trigger_pending = false;
	} else if (!hold && _decoder_analog_trigger_hold) {
		// Leaving hold: commit the staged trigger position (if any) and
		// resume normal viewport updates atomically.
		if (_decoder_analog_trigger_pending) {
			set_trig_pos(_decoder_analog_trigger_pending_percent);
			_decoder_analog_trigger_pending = false;
		}
		_decoder_analog_trigger_hold = false;
		viewport_update();
	}
}

void View::force_release_decoder_analog_trigger_display_hold() {
	if (_decoder_analog_trigger_hold) {
		_decoder_analog_trigger_hold = false;
		_decoder_analog_trigger_pending = false;
	}
}

void View::show_region(uint64_t start, uint64_t end, bool keep) {
  _data_sync->show_region(start, end, keep);
}

void View::viewport_update(bool decode_dirty) {
// Suppress viewport updates during decoder analog trigger display-hold.
// This prevents intermediate-frame flicker while a new repeat frame is
// being decoded and aligned to the trigger position.
if (_decoder_analog_trigger_hold)
return;

#ifdef PXV_PERF
// P3-D: full viewport_update() entry (any caller).
PXV_PERF_ADD(::pv::base::perf::MetricId::RepaintViewport, 1);
#endif

// Mark decode pixmap dirty so it will be rebuilt on next paint.
// This is needed because decode data can change independently of
// view parameters (e.g. new decode data arriving).
// P0: the pure vertical-scroll path passes decode_dirty=false — the signal
// content is identical, so there is nothing to mark dirty; SignalPixmapPass
// detects the vOffset change itself and shifts the cached bitmap.
if (decode_dirty && _time_viewport)
_time_viewport->set_decode_dirty();

_viewcenter->update();
for (QWidget *viewport : _viewport_list)
viewport->update();
}

void View::request_delayed_update() {
  // P1-A: If the timer is already running, the pending request will be
  // serviced when it fires — no need to restart it.  This naturally
  // coalesces all calls within a 16ms window into a single repaint.
  if (!_delayed_view_update_timer->isActive()) {
    _delayed_view_update_pending = true;
    _delayed_view_update_timer->start();
  }
}

void View::request_decode_only_update() {
  // P2: coalesced decode-only repaint. Sets the decode-only pending flag so
  // the coalescing timer drains via viewport_update_decode_only() (no signal-
  // pixmap rebuild). A full request_delayed_update() in the same 16ms window
  // supersedes this (checked first in the timer lambda).
  _decode_only_repaint_pending = true;
  if (!_delayed_view_update_timer->isActive())
    _delayed_view_update_timer->start();
}

void View::viewport_update_decode_only() {
  // P2: suppress during decoder-analog-trigger display-hold, same as the
  // full viewport_update().
  if (_decoder_analog_trigger_hold)
    return;

#ifdef PXV_PERF
  // P3-D: decode-only update entry (decode growth path).
  PXV_PERF_ADD(::pv::base::perf::MetricId::RepaintDecodeOnly, 1);
#endif

  // Deliberately do NOT call _time_viewport->set_decode_dirty(): decode
  // growth does not change signal waveforms (only the decode trace layer,
  // which DecodeTracePass paints outside the cached signal pixmap). Marking
  // the time viewport for a decode-only paint lets SignalPixmapPass keep
  // blitting the existing (valid) pixmap while DecodeTracePass redraws the
  // new annotations. Any real dirty source (zoom/scroll/resize -> forced
  // _need_update) still falls back to the full rebuild inside that pass.
  if (_time_viewport)
    _time_viewport->set_decode_only_paint();

  _viewcenter->update();
  for (QWidget *viewport : _viewport_list)
    viewport->update();
}

void View::splitterMoved(int pos, int index) {
  (void)pos;
  (void)index;
  signals_changed(nullptr);
}

void View::reload() {
  clear();

  /*
   * if headerwidth not change, viewport height will not be updated
   * lead to a wrong signal height
   */
  reconstruct();
}

void View::clear() {
  show_trig_cursor(false);

  // 设备切换早期（CurrentDeviceChangePrev 阶段）_dev_handle 可能为 nullptr，
  // 此时 work_mode 查询会失败。用 document 配置或默认值（非 DSO）避免警告刷屏。
  int mode = LOGIC;
  if (_data_sync->document_ptr() && _data_sync->document_ptr()->has_signal_config()) {
    mode = _data_sync->document_ptr()->get_signal_config().work_mode;
  } else if (_device_agent && _device_agent->have_instance()) {
    mode = _device_agent->get_work_mode();
  }
  if (mode != DSO) {
    show_xcursors(false);
  } else {
    if (!get_xcursorList().empty())
      show_xcursors(true);
  }
}

void View::reconstruct() {
  // 同上：设备切换早期避免查询设备
  int mode = LOGIC;
  if (_data_sync->document_ptr() && _data_sync->document_ptr()->has_signal_config()) {
    mode = _data_sync->document_ptr()->get_signal_config().work_mode;
  } else if (_device_agent && _device_agent->have_instance()) {
    mode = _device_agent->get_work_mode();
  }
  if (mode == DSO)
    _viewbottom->setFixedHeight(DsoStatusHeight);
  else
    _viewbottom->setFixedHeight(StatusHeight);
  reposition_status_bar();
  _viewbottom->reload();
}

void View::reposition_status_bar() {
  if (!_viewbottom || !_time_viewport)
    return;
  _viewbottom->setGeometry(0, _time_viewport->height() - _viewbottom->height(),
                           _time_viewport->width(), _viewbottom->height());
}

void View::repeat_show() { _viewbottom->update(); }

void View::show_captured_progress(bool triggered, int progress) {
  _viewbottom->set_capture_status(triggered, progress);
  _viewbottom->update();
}

bool View::get_dso_trig_moved() { return _time_viewport->get_dso_trig_moved(); }

double View::index2pixel(uint64_t index, bool has_hoff) {
  return _data_sync->index2pixel(index, has_hoff);
}

uint64_t View::pixel2index(double pixel) {
  return _data_sync->pixel2index(pixel);
}

void View::set_receive_len(uint64_t len) { _data_sync->set_receive_len(len); }

void View::rebuild_signals_from_config(const data::SignalConfig &config) {
  _signal_sync->rebuild_signals_from_config(config);
}

void View::rebuild_signals() { _signal_sync->rebuild_signals(); }

void View::on_signals_changed() { _signal_sync->on_signals_changed(); }

void View::signals_added_layout() { _signal_sync->signals_added_layout(); }

void View::signals_removed_layout() { _signal_sync->signals_removed_layout(); }

void View::signals_modified_refresh() {
  _signal_sync->signals_modified_refresh();
}

void View::auto_set_max_scale() { _data_sync->auto_set_max_scale(); }

int View::get_body_width() {
  if (_time_viewport != nullptr)
    return _time_viewport->width();
  return 0;
}

int View::get_body_height() {
  if (_time_viewport != nullptr)
    return _time_viewport->height();
  return 0;
}

void View::update_view_port() {
  if (_time_viewport)
    _time_viewport->update(UpdateEventType::UPDATE_EV_GENERIC);
}

void View::update_font() { headerWidth(); }

void View::check_measure() {
  _time_viewport->measure();
  _time_viewport->update(UpdateEventType::UPDATE_EV_GENERIC);
}

bool View::header_is_draging() { return _header->mouse_is_down(); }

void View::UpdateLanguage() {}

void View::UpdateTheme() { _signal_sync->UpdateTheme(); }

void View::UpdateFont() { update_font(); }

bool View::view_is_ready() {
  int w = get_view_width();
  return w > 0;
}


// =============================================================================
// Glitch filter popup handlers (Task 7 + 9)
// =============================================================================

void View::on_show_glitch_filter_popup(pv::view::LogicSignal *sig) {
  _glitch_filter->on_show_glitch_filter_popup(sig);
}

void View::on_clear_glitch_filter_requested(bool all_channels) {
  _glitch_filter->on_clear_glitch_filter_requested(all_channels);
}

void View::on_toggle_invert_requested(pv::view::LogicSignal *sig) {
  _glitch_filter->on_toggle_invert_requested(sig);
}

void View::on_glitch_preview_changed(pv::view::LogicSignal *sig,
                                     uint32_t threshold,
                                     GlitchFilterMode mode) {
  _glitch_filter->on_glitch_preview_changed(sig, threshold, mode);
}

void View::on_glitch_apply_requested(pv::view::LogicSignal *sig,
                                     uint32_t threshold,
                                     GlitchFilterMode mode,
                                     bool all_channels) {
  _glitch_filter->on_glitch_apply_requested(sig, threshold, mode,
                                            all_channels);
}

void View::on_glitch_popup_closed() {
  _glitch_filter->on_glitch_popup_closed();
}

void View::on_apply_batch_requested(const std::vector<pv::view::LogicSignal *> &sigs,
                                    uint32_t threshold, GlitchFilterMode mode) {
  _glitch_filter->on_apply_batch_requested(sigs, threshold, mode);
}

void View::on_preview_batch_changed(const std::vector<pv::view::LogicSignal *> &sigs,
                                    uint32_t threshold, GlitchFilterMode mode) {
  _glitch_filter->on_preview_batch_changed(sigs, threshold, mode);
}

const std::vector<pv::data::PulseAnalyzer::Pulse> *
View::get_preview_ranges(LogicSignal *sig) const {
  return _glitch_filter->get_preview_ranges(sig);
}

void View::undo_filter() { _glitch_filter->undo_filter(); }

void View::on_glitch_filter_completed() {
  _glitch_filter->on_glitch_filter_completed();
}

void View::on_glitch_filter_cleared() {
  _glitch_filter->on_glitch_filter_cleared();
}

// Phase K: out-of-line forwarders extracted from view.h (delegate to Phase E/J helpers).
int64_t View::get_min_offset() { return _layout->get_min_offset(); }
int64_t View::get_max_offset() { return _layout->get_max_offset(); }
void View::zoom(double steps) { _layout->zoom(steps); }
bool View::zoom(double steps, int offset) { return _layout->zoom(steps, offset); }

bool View::zoom_animated(double steps, int anchor_px) {
  if (!_zoom_anim_clock.isValid())
    _zoom_anim_clock.start();

  const bool started =
      _layout->zoom_animated(steps, anchor_px, _zoom_anim_clock.elapsed());
  if (started && !_zoom_anim_timer->isActive())
    _zoom_anim_timer->start();
  return started;
}

void View::pan_animated(int64_t target_offset) {
  if (!_pan_anim_clock.isValid())
    _pan_anim_clock.start();

  _layout->pan_animated(target_offset, _pan_anim_clock.elapsed());
  if (_layout->pan_animating() && !_pan_anim_timer->isActive())
    _pan_anim_timer->start();
}

void View::cancel_pan_animation() {
  _layout->cancel_pan_animation();
  if (_pan_anim_timer)
    _pan_anim_timer->stop();
}

bool View::is_zoom_animating() { return _layout->zoom_animating(); }

bool View::is_v_offset_animating() {
  std::vector<Trace *> all;
  get_traces(ALL_VIEW, all);
  for (auto t : all)
    if (t && t->is_v_offset_animating())
      return true;
  return false;
}

void View::on_zoom_anim_tick() {
  // tick 内部完成一帧的 scale/offset 落地与重绘（走 zoom() 同一条收尾路径，
  // 因此 SignalPixmapPass 会因 view_params_changed 重建信号 pixmap）。
  const bool more = _layout->tick_zoom_animation(_zoom_anim_clock.elapsed());

  // 测量光标必须每帧重算：它的像素位置由 index2pixel() 从当前 scale/offset 映射
  // 而来，而动画每帧都在改 scale/offset。即时路径（触摸板）靠
  // post_wheel_update() 里的 measure() 在缩放落地后重算；动画路径若不在每帧
  // 重算，测量光标就会钉死在滚轮那一刻的旧像素位置上不动，测量读数也停留在
  // 旧的像素→样本映射上，直到用户真的移动鼠标才恢复。
  // check_measure() = Viewport::measure() + 重绘，只作用于 TIME_VIEW。
  if (_time_viewport)
    check_measure();

  if (!more)
    _zoom_anim_timer->stop();
}

void View::on_pan_anim_tick() {
  // tick 内部完成一帧的 offset 落地与重绘（复用 zoom() 同一条
  // apply_scale_offset_epilogue 收尾路径）。
  const bool more = _layout->tick_pan_animation(_pan_anim_clock.elapsed());

  // 与缩放动画同理：测量光标的位置由 index2pixel() 从当前 offset 映射而来，
  // 平移每帧都在改 offset，必须每帧重算，否则读数会停在起点的旧映射上。
  if (_time_viewport)
    check_measure();

  if (!more)
    _pan_anim_timer->stop();
}

void View::set_scale_offset(double scale, int64_t offset) { _layout->set_scale_offset(scale, offset); }
void View::limit_scale_offset() { _layout->limit_scale_offset(); }
void View::get_scroll_layout(int64_t &length, int64_t &offset) { _layout->get_scroll_layout(length, offset); }
void View::update_scroll() { _layout->update_scroll(); }
void View::update_margins() { _layout->update_margins(); }
void View::set_scale(double scale) { _layout->set_scale(scale); }
void View::update_scale_offset() { _layout->update_scale_offset(); }
void View::h_scroll_value_changed(int value) { _layout->h_scroll_value_changed(value); }
void View::show_cursors(bool show) { _cursors->show_cursors(show); }
void View::show_trig_cursor(bool show) { _cursors->show_trig_cursor(show); }
void View::show_search_cursor(bool show) { _cursors->show_search_cursor(show); }
std::list<std::unique_ptr<Cursor>> &View::get_cursorList() { return _cursors->get_cursorList(); }
void View::add_cursor(QColor color, uint64_t sampleIndex) { _cursors->add_cursor(color, sampleIndex); }
void View::add_cursor(uint64_t sampleIndex) { _cursors->add_cursor(sampleIndex); }
void View::del_cursor(Cursor *cursor) { _cursors->del_cursor(cursor); }
void View::add_xcursor(double value0, double value1) { _cursors->add_xcursor(value0, value1); }
void View::del_xcursor(XCursor *xcursor) { _cursors->del_xcursor(xcursor); }
void View::clear_cursors() { _cursors->clear_cursors(); }
void View::set_cursor_middle(int index) { _cursors->set_cursor_middle(index); }
Cursor *View::get_cursor_by_index(int index) { return _cursors->get_cursor_by_index(index); }
// Task C2.7: forward drag-position write-back and Core list reconciliation
// to the ViewCursors delegate.
void View::sync_cursor_position(TimeMarker *marker) { _cursors->sync_cursor_position_to_core(marker); }
void View::sync_cursors_to_core() { _cursors->sync_cursors_to_core(); }
void View::sync_cursors_from_core() { _cursors->sync_cursors_from_core(); }
void View::set_search_pos(uint64_t search_pos, bool hit) { _cursors->set_search_pos(search_pos, hit); }
uint64_t View::get_cursor_samples(int index) { return _cursors->get_cursor_samples(index); }
QString View::get_cm_time(int index) { return _cursors->get_cm_time(index); }
QString View::get_cm_delta(int index1, int index2) { return _cursors->get_cm_delta(index1, index2); }
int View::get_cursor_index_by_key(uint64_t key) { return _cursors->get_cursor_index_by_key(key); }
void View::set_trig_cursor_posistion(uint64_t percent) { _cursors->set_trig_cursor_posistion(percent); }
void View::make_cursors_order() { _cursors->make_cursors_order(); }
bool View::add_decoder(srd_decoder *const dec, bool silent, DecoderStatus *dstatus, std::list<pv::data::decode::Decoder *> &sub_decoders, std::shared_ptr<pv::data::DecoderStack> &out_stack) {
  return _derived->add_decoder(dec, silent, dstatus, sub_decoders, out_stack);
}
void View::remove_decoder(DecodeTrace *trace) { _derived->remove_decoder(trace); }
void View::remove_decoder(int index) { _derived->remove_decoder(index); }
void View::remove_decoder_by_key_handel(void *key_handel) { _derived->remove_decoder_by_key_handel(key_handel); }
void View::clear_all_decoders() { _derived->clear_all_decoders(); }
bool View::rst_decoder_by_key_handel(void *handel, QPoint anchor) { return _derived->rst_decoder_by_key_handel(handel, anchor); }
void View::sync_derived_traces() { _derived->sync_derived_traces(); }
void View::mark_derived_traces_dirty() { _derived->mark_derived_traces_dirty(); }
} // namespace view
} // namespace pv
