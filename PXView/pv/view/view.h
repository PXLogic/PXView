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

#ifndef PXVIEW_PV_VIEW_VIEW_H
#define PXVIEW_PV_VIEW_VIEW_H

#include <list>
#include <map>
#include <memory>
#include <cstdint>
#include <vector>

#include <QElapsedTimer>
#include <QScrollArea>
#include <QTimer>

#include "pv/data/pulse_analyzer.h"
#include "pv/config/appconfig.h"
#include "pv/ui/uimanager.h"
#include "pv/view/dock_ui_state.h"
#include "pv/view/iview_delegates.h"
#include "pv/view/view_cursors.h"
#include "pv/view/view_data_sync.h"
#include "pv/view/view_derived_traces.h"
#include "pv/view/view_glitch_filter.h"
#include "pv/view/view_layout.h"
#include "pv/view/view_signal_sync.h"

// Forward declarations (replaces the former includes of signal.h, viewport.h,
// cursor.h, xcursor.h, viewstatus.h, view_derived_traces.h, view_layout.h,
// datasource.h, signaldata.h, samplingbar.h, icallbacks.h
// — Phase H header hygiene; Phase K additionally forward-declares the
// unique_ptr delegate types ViewLayout / ViewDataSync /
// ViewDerivedTraces / ViewSignalSync and the value-type QSizeF used only
// as a static data member declaration).
// Pointers/references to these types are used as members/function params
// only, so forward declarations suffice; the full definitions are pulled in
// by view.cpp (and other consumers) as needed. unique_ptr members require
// the complete type only at the point of View's destructor definition
// (defined out-of-line in view.cpp).
QT_BEGIN_NAMESPACE
class QPaintEvent;
class QSizeF;
class QSplitter;
QT_END_NAMESPACE

struct srd_decoder;
class DecoderStatus;
class DeviceAgent;

namespace pv {

namespace toolbars {
class SamplingBar;
}

namespace dialogs {
class Lissajous;
} // namespace dialogs

namespace data {
class DataSource;
class SessionDocument;
struct SignalConfig;
class DecoderStack;
namespace decode {
class Decoder;
} // namespace decode
} // namespace data

class SigSession;

namespace view {

class Header;
class DevMode;
class Ruler;
class Trace;
class Viewport;
class DecodeTrace;
class SpectrumTrace;
class MathTrace;
class LissajousTrace;
class GlitchFilterPopup;
class LogicSignal;
class Cursor;
class TimeMarker;
class XCursor;
class ViewStatus;
class Signal;

// SignalGroup moved to iview_delegates.h (widget-free render interfaces).

// created by MainWindow
class View : public QScrollArea, public IUiWindow, public IRenderView,
             public SettingChangeListener {
  Q_OBJECT
  Q_PROPERTY(QColor groupCardColor READ get_group_card_color WRITE
                 set_group_card_color)

public:
  // ---- Public static constants ----
  // Canonical values live on IRenderView (widget-free); these aliases keep
  // the View:: names for the GUI layer.
  static const int MinSignalHeight;
  static const int MaxSignalHeight;
  static constexpr int GroupGap = IRenderView::GroupGap;
  static constexpr int GroupSpacing = IRenderView::GroupSpacing;
  static constexpr int GroupCardRadius = IRenderView::GroupCardRadius;

  // static const int SignalHeight;
  static const int SignalMargin;
  static const int SignalSnapGridSize;

  static const QColor CursorAreaColour;
  static const QSizeF LabelPadding;
  static const QString Unknown_Str;

  static const int WellSamplesPerPixel = 2048;
  static constexpr double MaxViewRate = 1.0;
  static const int MaxPixelsPerSample = 100;

  static const int StatusHeight = 20;
  static const int DsoStatusHeight = 55;

  static constexpr int ForeAlpha = IRenderView::ForeAlpha;
  static constexpr int BackAlpha = IRenderView::BackAlpha;
  static QColor Red;
  static QColor Orange;
  static QColor Blue;
  static QColor Green;
  static QColor Purple;
  static QColor LightBlue;
  static QColor LightRed;

  // ---- Public static methods ----
  static void refreshSignalColors();
  static bool compare_trace_v_offsets(const Trace *a, const Trace *b);
  static bool compare_trace_view_index(const Trace *a, const Trace *b);
  static bool compare_trace_y(const Trace *a, const Trace *b);

  // ---- Construction ----
  explicit View(SigSession *session, pv::toolbars::SamplingBar *sampling_bar,
                QWidget *parent = 0);

  ~View();

  // SettingChangeListener: 帧率上限（keys::App::viewMaxFps）变化时热更新
  // 绘制节奏定时器，无需重启。
  void on_setting_changed(const QString &group, const QString &key,
                          const QVariant &value) override;

  // ---- Data source / document binding ----
  void set_data_source(pv::data::DataSource *source);
  inline pv::data::DataSource* data_source() { return _data_sync->data_source_ptr(); }
  void set_data_document(pv::data::SessionDocument *doc);
  void clone_signals_for_document(pv::data::SessionDocument *doc);
  void set_signal_data_from_source(pv::data::DataSource *source);
  void clear_signal_data();

  // ---- IRenderView implementation (QML migration Phase 3, Task 3.1) ----
  // Most interface methods are satisfied by the existing inline facades
  // above/below (scale(), offset(), cursors_shown(), ...). The ones that
  // need new code:
  inline int scroll_viewport_width() override { return viewport()->width(); }
  inline int scroll_viewport_height() override { return viewport()->height(); }
  inline void request_repaint() override { update(); }
  inline QObject *qt_object() override { return this; }
  inline QColor theme_red() override { return Red; }
  inline QColor theme_orange() override { return Orange; }
  inline QColor theme_blue() override { return Blue; }
  inline QColor theme_green() override { return Green; }
  inline QColor theme_purple() override { return Purple; }
  inline QColor theme_lightblue() override { return LightBlue; }
  // Implemented in view.cpp (need Ruler/Viewport/Trace complete types).
  QString format_real_time(uint64_t delta_index, uint64_t sample_rate) override;
  QString format_real_freq(uint64_t delta_index, uint64_t sample_rate) override;
  QString format_freq(double period) override;
  void set_update_viewport(IRenderViewport *viewport, bool need_update) override;
  void subscribe_resize(Trace *trace) override;

  /**
   * Returns the DataSource for snapshot data only. When the bound
   * SessionDocument has captured data (_document->has_data()), returns
   * _document so snapshot/samplerate/sampletime queries read the
   * per-tab captured data; otherwise falls back to _data_source (the
   * SigSession DataSource).
   *
   * SignalModels are NOT available through this — SessionDocument's
   * _signal_models is never populated. Use _data_source directly for
   * SignalModel access (e.g. SignalFactory::create_signals/update_signals).
   */
  data::DataSource *document_snapshot_source();
  // 阶段9：本 ctx 文档是否为当前显示来源（供绘制分支退役全局 ST_* 判定）。
  bool display_source_is_document();

  // ---- Session / scale / offset accessors ----
  inline SigSession &session() { return *_session; }

  /**
   * Phase 8 (Testability): Returns the IViewLayout interface for this View's
   * layout delegate. Delegates that only need layout state (scale, offset,
   * signal height, scroll, etc.) should accept IViewLayout* instead of View*
   * so they can be unit-tested with a MockViewLayout.
   */
  inline IViewLayout *view_layout_interface() { return _layout.get(); }

  /**
   * Phase 8 (Testability): Returns the IViewCursors interface for this View's
   * cursor delegate. Rendering code that only needs cursor visibility state
   * should accept IViewCursors* instead of View*.
   */
  inline IViewCursors *view_cursors_interface() { return _cursors.get(); }

  /**
   * Phase 8 (Testability): Returns the IViewSignalStore interface for this
   * View's signal-sync delegate. Rendering code that only needs signal
   * count/rebuild state should accept IViewSignalStore* instead of View*.
   */
  inline IViewSignalStore *view_signal_store_interface() {
    return _signal_sync.get();
  }

  /**
   * Returns the view time scale in seconds per pixel.
   */
  inline double scale() { return _layout->scale(); }

  /**
   * @brief Minimum allowed time scale (seconds per pixel).
   */
  inline double get_minscale() { return _layout->minscale(); }

  /**
   * @brief Maximum allowed time scale (seconds per pixel).
   */
  inline double get_maxscale() { return _layout->maxscale(); }

  void auto_set_max_scale();

  /**
   * Returns the pixels offset of the left edge of the view
   */
  inline int64_t offset() { return _layout->offset(); }

  /**
   * @brief Trigger horizontal offset in fractional pixels.
   * Aligns the trigger cursor with the actual trigger point in the waveform.
   */
  inline double trig_hoff() { return _trig_hoff; }

  /**
   * @brief Set the trigger horizontal offset.
   * @param hoff The new trigger offset in fractional pixels.
   */
  inline void set_trig_hoff(double hoff) { _trig_hoff = hoff; }

  /**
   * @brief Force a full repaint during a channel repositioning animation.
   *
   * Called once per animation frame by Trace::on_visual_v_offset_changed().
   * Must set the viewport's need_update flag so the cached signal pixmap is
   * rebuilt — a bare update() would only blit the stale cache, freezing the
   * animation. The header repaints unconditionally (it draws labels live).
   */
  void request_animation_repaint() override;

  int64_t get_min_offset();
  int64_t get_max_offset();
  int64_t get_logic_lst_data_offset();

  void capture_init();

  // ---- Scale / offset mutation (delegate to ViewLayout) ----
  void zoom(double steps);
  bool zoom(double steps, int offset);

  // 滚轮缩放动画：物理滚轮只提交目标态，由 _zoom_anim_timer
  // 在 ZoomAnimation::DurationMs 内逐帧线性逼近。返回 true = 动画已启动。
  bool zoom_animated(double steps, int anchor_px);
  // 是否正在跑缩放动画（motion-LOD 降精度栅格化的判定输入）。
  bool is_zoom_animating();

  // 程序化水平平移动画（"跳到上/下一边沿"等）：把 offset 从当前值缓动到
  // target_offset，由 _pan_anim_timer 在 PanAnimation::DurationMs 内推进。
  void pan_animated(int64_t target_offset);
  // 取消在跑的平移动画（立即停车）。
  void cancel_pan_animation();
  // 是否有通道正在跑 v_offset（让位/拖动）动画；用于让 motion-LOD 在拖动期间
  // 也降精度栅格化，压低每帧重建 pixmap 的成本，对齐 PulseView 的跟手度。
  bool is_v_offset_animating() override;

  /**
   * Sets the scale and offset.
   * @param scale The new view scale in seconds per pixel.
   * @param offset The view time offset in seconds.
   */
  void set_scale_offset(double scale, int64_t offset);
  void limit_scale_offset();
  void set_preScale_preOffset();

  // ---- Traces access ----
  void get_traces(int type, std::vector<Trace *> &traces);

  // ---- Cursor visibility ----
  /**
   * Returns true if cursors are displayed. false otherwise.
   */
  inline bool cursors_shown() { return _cursors->cursors_shown(); }

  inline bool trig_cursor_shown() { return _cursors->trig_cursor_shown(); }

  inline bool search_cursor_shown() { return _cursors->search_cursor_shown(); }

  /**
   * Shows or hides the cursors.
   */
  void show_cursors(bool show = true);

  inline QPoint& hover_point() { return _hover_point; }

  void normalize_layout();

  // One drag transaction: capture immutable geometry, preview from it, then
  // commit the exact preview order. Group gaps and variable heights are part
  // of the snapshot rather than reconstructed from animated coordinates.
  bool begin_trace_drag(Trace *dragged);
  bool animate_make_way_for_drag(Trace *dragged);
  bool commit_trace_drag_order();
  void cancel_trace_drag();
  void cancel_trace_drag_interaction();

  void show_trig_cursor(bool show = true);

  void show_search_cursor(bool show = true);

  // ---- Vertical layout ----
  inline int get_spanY() { return _layout->spanY(); }

  inline int get_signalHeight() { return _layout->signalHeight(); }

  inline int get_vOffset() { return _layout->vOffset(); }
  inline void set_vOffset(int offset) { _layout->set_vOffset(offset); }
  void zoom_vertical(double steps);
  void compute_signal_groups();
  inline const std::vector<SignalGroup> &get_signal_groups() {
    return _signal_sync->signal_groups();
  }
  QColor get_group_card_color();
  QColor get_group_card_color(int group_index);
  QColor get_trace_card_color(Trace *trace);
  void set_group_card_color(QColor color) { _signal_sync->set_group_card_color(color); }
  bool is_colored_card_mode();

  int headerWidth();

  inline Ruler *get_ruler() { return _ruler; }

  // ---- Cursors list management (delegate to ViewCursors) ----
  /*
   * cursorList
   */
  std::list<std::unique_ptr<Cursor>> &get_cursorList();

  void add_cursor(QColor color, uint64_t sampleIndex);
  void add_cursor(uint64_t sampleIndex);
  void del_cursor(Cursor *cursor);
  void add_xcursor(double value0, double value1);
  void del_xcursor(XCursor *xcursor);

  void clear_cursors();
  void set_cursor_middle(int index);

  inline Cursor *get_trig_cursor() { return _cursors->trig_cursor(); }

  Cursor *get_cursor_by_index(int index);

  // Task C2.7: write a dragged cursor's new position back to the Core-layer
  // CursorRegistry via DataSource::set_cursor_position. Called by the
  // ruler / viewport drag handlers after TimeMarker::set_index.
  void sync_cursor_position(TimeMarker *marker);
  void sync_cursors_to_core();

  // Task C2.7: reconcile the View's rendering cursor list with the Core
  // CursorRegistry. Called on data-source binding so cursors added by MCP
  // while headless appear once the View is created.
  void sync_cursors_from_core();

  inline Cursor *get_search_cursor() { return _cursors->search_cursor(); }

  inline bool get_search_hit() { return _cursors->search_hit(); }

  void set_search_pos(uint64_t search_pos, bool hit);

  inline uint64_t get_search_pos() { return _cursors->search_pos(); }

  void scroll_to_logic_last_data_time();

  /*
   * horizental cursors
   */
  inline bool xcursors_shown() { return _cursors->xcursors_shown(); }

  inline void show_xcursors(bool show) { _cursors->set_xcursors_shown(show); }

  inline std::list<std::unique_ptr<XCursor>> &get_xcursorList() { return _cursors->xcursor_list(); }

  // ---- Viewport update ----
  void set_update(Viewport *viewport, bool need_update);
  void set_all_update(bool need_update);

  uint64_t get_cursor_samples(int index);
  QString get_cm_time(int index);
  QString get_cm_delta(int index1, int index2);
  QString get_index_delta(uint64_t start, uint64_t end);

  void on_state_changed(bool stop);

  QRect get_view_rect();
  int get_view_width();
  int get_view_height();
  int get_work_mode() const;
  // 统一 LOGIC 与 MSO 模式的渲染/交互路径：MSO 视为 "LOGIC + 模拟通道"，
  // 所有 LOGIC 模式下的渲染、交互行为在 MSO 模式下应当照常生效。
  bool is_logic_rendering_mode() const;

  double get_hori_res();

  QString get_measure(QString option);

  // P0: decode_dirty=false skips set_decode_dirty() — used by the pure
  // vertical-scroll path (v_scroll_value_changed), where the signal content is
  // unchanged and SignalPixmapPass handles the offset shift via its scroll
  // fast-path instead of a full channel re-rasterization.
  void viewport_update(bool decode_dirty = true);

  // P1-A: Coalesce multiple viewport update requests into a single repaint
  // within a 16ms window (~60 FPS). Prevents UI stutter when the decode
  // thread or data feed fires many new_decode_data signals in rapid
  // succession.
  void request_delayed_update();

  // P2: Decode-only repaint request. Same 16ms coalescing as
  // request_delayed_update(), but the resulting viewport update runs the
  // decode-only path (viewport_update_decode_only): it skips set_decode_dirty()
  // so the signal pixmap is NOT rebuilt every frame during decode growth —
  // signal waveforms are unchanged, only the decode trace layer (drawn by
  // DecodeTracePass outside the cached pixmap) needs a repaint.
  void request_decode_only_update();

  void show_captured_progress(bool triggered, int progress);

  bool get_dso_trig_moved();

  inline ViewStatus *get_viewstatus() { return _viewbottom; }

  /*
   * back paint status
   */
  inline bool back_ready() { return _data_sync->back_ready(); }

  inline void set_back(bool ready) { _data_sync->set_back_ready(ready); }

  /*
   * untils
   */
  double index2pixel(uint64_t index, bool has_hoff = true);
  uint64_t pixel2index(double pixel);

  int get_cursor_index_by_key(uint64_t key);

  void rebuild_signals();
  void rebuild_signals_from_config(const data::SignalConfig &config);

  // ---- Decoder management (delegate to ViewDerivedTraces) ----
  /**
   * Adds a protocol decoder.
   * Calls Core layer (SigSession::add_decoder) to create the DecoderStack,
   * then directly creates a DecodeTrace wrapping that stack. Does NOT rely
   * on the signals_changed event callback to populate the View's
   * DecodeTrace list.
   *
   * @param dec The srd_decoder to add.
   * @param silent If true, do not auto-start the decode task.
   * @param dstatus The DecoderStatus to associate with the new stack.
   * @param sub_decoders Sub-decoders to attach to the root decoder.
   * @param out_stack Output: the newly created DecoderStack (Core-owned).
   * @return true on success, false on failure.
   */
  bool add_decoder(srd_decoder *const dec, bool silent, DecoderStatus *dstatus,
                   std::list<pv::data::decode::Decoder *> &sub_decoders,
                   std::shared_ptr<pv::data::DecoderStack> &out_stack);

  /**
   * Removes a protocol decoder.
   * The View deletes its DecodeTrace (View-owned) first, then notifies
   * the Core layer to delete the corresponding DecoderStack via
   * remove_decoder_by_key_handel.
   *
   * @param trace The DecodeTrace to remove. Must be owned by this View.
   */
  void remove_decoder(DecodeTrace *trace);

  /**
   * Removes a protocol decoder by index in the View's DecodeTrace list.
   */
  void remove_decoder(int index);

  /**
   * Removes a protocol decoder by the key handle of its DecoderStack.
   * This is the primary entry point for GUI components (e.g., ProtocolDock)
   * that hold the key_handle but not the DecodeTrace pointer. The method
   * finds the matching DecodeTrace, deletes it, then notifies Core to
   * delete the DecoderStack.
   *
   * @param key_handel The key handle returned by DecoderStack::get_key_handel().
   */
  void remove_decoder_by_key_handel(void *key_handel);

  /**
   * Removes all protocol decoders from this View.
   * The View deletes all its DecodeTrace objects first, then notifies Core
   * to clear all DecoderStacks. This is the View layer entry point for
   * ProtocolDock::del_all_protocol().
   */
  void clear_all_decoders();

  /**
   * Resets (re-opens options dialog + re-runs decode) a protocol decoder
   * by its DecoderStack key handle.
   *
   * The View layer first looks up the DecodeTrace that wraps the given
   * DecoderStack, then re-opens the DecoderOptionsDlg via
   * DecodeTrace::create_popup(false). If the user cancels the dialog (no
   * settings change), no reset is performed and the existing configuration
   * is preserved. Otherwise the View forwards to Core's
   * rst_decoder_by_key_handel() to clear and re-add the decode task.
   *
   * This restores the pre-de-view-ization behavior where SigSession called
   * DecodeTrace::create_popup(false) directly; that call was removed because
   * Core must not depend on Qt Widgets.
   *
   * @param handel The key handle of the DecoderStack to reset.
   * @return true if the reset proceeded (user accepted the dialog),
   *         false if the decoder was not found or the user cancelled.
   */
  bool rst_decoder_by_key_handel(void *handel, QPoint anchor = QPoint());

  inline std::vector<std::unique_ptr<Signal>> &get_own_signals() { return _signal_sync->own_signals(); }

  /**
   * View-owned wrapper lists for derived trace types.
   * These wrap the Core layer's Stack/Model objects (DecoderStack,
   * SpectrumStack, MathStack, LissajousModel) into View layer Trace
   * subclasses so that the rendering code can operate on view::Trace*.
   * Synced lazily via sync_derived_traces() when the underlying data
   * source changes.
   */
  inline std::vector<std::unique_ptr<DecodeTrace>> &get_own_decode_traces() {
    sync_derived_traces();
    return _derived->own_decode_traces();
  }
  inline std::vector<std::unique_ptr<SpectrumTrace>> &get_own_spectrum_traces() {
    sync_derived_traces();
    return _derived->own_spectrum_traces();
  }
  inline MathTrace *get_own_math_trace() {
    sync_derived_traces();
    return _derived->own_math_trace();
  }
  inline LissajousTrace *get_own_lissajous_trace() {
    sync_derived_traces();
    return _derived->own_lissajous_trace();
  }
  void sync_derived_traces();
  void mark_derived_traces_dirty();

  void update_view_port();

  // 性能压测驱动：全速触发视口重绘，直到 duration_ms 结束。
  void start_benchmark(int duration_ms);
  void stop_benchmark();

  inline void update_all_trace_postion() { signals_changed(nullptr); }

  inline Viewport *get_time_view() { return _time_viewport; }

  void update_font();
  void check_measure();
  bool header_is_draging();

  // IUiWindow
  void UpdateLanguage() override;
  void UpdateTheme() override;
  void UpdateFont() override;

  bool view_is_ready();

  /**
   * Glitch filter preview ranges cached per-signal for overlay rendering.
   * Populated by on_glitch_preview_changed() while the GlitchFilterPopup is
   * open; consumed by LogicSignal::paint_mid_align() via get_preview_ranges().
   * Returns nullptr when no preview is cached for the given signal.
   */
  const std::vector<pv::data::PulseAnalyzer::Pulse> *
  get_preview_ranges(LogicSignal *sig) const;

  /**
   * Undo stack snapshot for the glitch filter. Records the activation state
   * and the prior thresholds/modes before each apply so the user can undo
   * (Ctrl+Z) the most recent filter application. undo_filter() restores the
   * exact previous state: if was_active==true, set_glitch_filter(thresholds,
   * modes) is called; if was_active==false, clear_glitch_filter() is called.
   */
  using FilterSnapshot = ViewGlitchFilter::FilterSnapshot;

  void undo_filter();
  bool can_undo_filter() const { return !_glitch_filter->filter_undo_empty(); }

  /**
   * Forwards glitch filter completion/clearing notifications (originating
   * from FilterProcessor via MainWindow::on_filter_completed) to the
   * GlitchFilterPopup. If the popup is currently open for a LogicSignal,
   * it will recompute the histogram to reflect the updated LogicSnapshot
   * data (filtered pulses become long pulses after applying the filter).
   * No-op when the popup is closed.
   */
  void on_glitch_filter_completed();
  void on_glitch_filter_cleared();

  /**
   * Per-tab UI state cache for dock widgets and the sampling toolbar.
   * View is per-tab and survives tab switches without destruction, so
   * hosting DockUiState here gives docks/toolbar a stable per-tab store
   * accessed via `ctx->view()->dock_ui_state()`. Replaces the former
   * `_dock_*` fields on SessionDocument (Core layer).
   */
  DockUiState &dock_ui_state() { return _dock_ui_state; }
  const DockUiState &dock_ui_state() const { return _dock_ui_state; }

  void show_wait_trigger();
  void set_device();
  void set_receive_len(uint64_t len);
  int get_body_width();
  int get_body_height();

  // ---- Signal lifecycle (signals_changed event family) ----
  void signals_changed(const Trace *eventTrace);

  /** 解码器布局单一采集出口：回写 .pxc 运输 hint 并产出 per-tab 文档布局表。
   *  调用时机 = 布局持久化（persist_channel_layout / harvest / 存档保存）。 */
  pv::data::DecoderLayoutMap capture_decoder_layout() {
    return _signal_sync->capture_decoder_layout();
  }

  /** 解码器恢复收尾（load_decoders 之后调用）：按栈上保存的顺序 hint 或
   *  绑定通道重新锚定解码行，修正恢复期间“无探针 normalize”造成的沉底。 */
  void reanchor_decoders_from_stacks() {
    _signal_sync->reanchor_decoders_from_stacks();
  }

  /**
   * Handler for the Core-layer signals_changed event.
   * Incrementally updates _own_signals to match the Core's SignalModel
   * list via SignalFactory::update_signals(), preserving UI state
   * (selection, visibility, v_offset, etc.) for signals that survive.
   * Does NOT directly affect DecodeTrace/SpectrumTrace/MathTrace — those
   * are managed by sync_derived_traces() based on Core's Stack list.
   * Then calls signals_changed(nullptr) to refresh layout and trigger lazy
   * sync of derived traces.
   *
   * This is intended as the View-layer entry point for the
   * ISessionCallback::signals_changed() event. Currently MainWindow
   * dispatches the event to View::signals_changed(nullptr); once
   * ISessionCallback is split (Task 13), MainWindow should call
   * View::on_signals_changed() instead.
   */
  void on_signals_changed();

  /**
   * Incremental layout update for newly added signals.
   * Called after SignalFactory::update_signals(Added) added new signals
   * to _own_signals. Triggers signals_changed(nullptr) for layout recalculation.
   */
  void signals_added_layout();

  /**
   * Incremental layout update for removed signals.
   * Called after SignalFactory::update_signals(Removed) removed signals
   * from _own_signals. Triggers signals_changed(nullptr) for layout recalculation.
   */
  void signals_removed_layout();

  /**
   * Incremental update for modified signal properties.
   * Called after SignalFactory::update_signals(Modified) refreshed properties.
   * Only repaints the affected signals, no layout changes needed.
   */
  void signals_modified_refresh();

public slots:
  void reload();
  void set_measure_en(int enable);

  void data_updated();
  void update_scale_offset();
  void show_region(uint64_t start, uint64_t end, bool keep);
  void status_clear();
  void repeat_unshow();

  // -- repeat
  void repeat_show();
  // --
  void timebase_changed();
  // --
  void vDial_updated();

  void dso_factor_updated();

  // --
  void update_hori_res();

  //
  void header_updated();

  void receive_trigger(quint64 trig_pos1);

  void receive_end();

  void frame_began();

  void mode_changed();

  // -- glitch filter popup handlers (Task 7)
  void on_show_glitch_filter_popup(pv::view::LogicSignal *sig);
  void on_clear_glitch_filter_requested(bool all_channels);
  void on_toggle_invert_requested(pv::view::LogicSignal *sig);

  // -- trig pos / lissajous
  void set_trig_pos(int percent);
  void show_lissajous(bool show);

  // -- decoder analog trigger display-hold (atomic page-flip)
  // Stage or commit a decoder analog trigger position. When hold is
  // active, the position is staged but not applied until hold is released.
  void set_decoder_analog_trigger_position(uint64_t sample_position,
                                           int display_position_percent);
  // Enter or leave display-hold. When hold=true, viewport updates are
  // frozen until layout converges; when hold=false, the staged trigger
  // position is committed and normal rendering resumes.
  void set_decoder_analog_trigger_display_hold(bool hold);
  // Force-release hold (e.g. on manual stop) without committing a trigger.
  void force_release_decoder_analog_trigger_display_hold();

signals:
  void hover_point_changed();
  void cursor_update();
  void xcursor_update();
  void cursor_moving();
  void cursor_moved();
  void measure_updated();
  void prgRate(int progress);
  void resize();
  void auto_trig(int index);
  // Emitted (after a 100ms debounce) whenever _scale / _offset / view_width
  // changes in a way that alters the visible sample range. Listeners (e.g.
  // ProtocolDock) use this to filter their list to the visible portion.
  void visible_range_changed();

private slots:
  void h_scroll_value_changed(int value);

  // 缩放动画帧驱动：每帧把 ViewLayout 的 scale/offset 推向目标，动画结束时
  // 自行停表。
  void on_zoom_anim_tick();

  // 平移动画帧驱动：每帧把 ViewLayout 的 offset 推向目标，动画结束时自行停表。
  void on_pan_anim_tick();

  void on_traces_moved();
  void on_measure_updated();

  void splitterMoved(int pos, int index);
  void on_header_collapse_changed(bool collapsed);

  // -- glitch filter popup internal handlers (Task 7)
  void
  on_glitch_preview_changed(pv::view::LogicSignal *sig, uint32_t threshold,
                            GlitchFilterMode mode);
  void on_glitch_apply_requested(pv::view::LogicSignal *sig, uint32_t threshold,
                                 GlitchFilterMode mode, bool all_channels);
  void on_glitch_popup_closed();
  // 批量模式:对一组逻辑通道统一应用/预览滤波
  void on_apply_batch_requested(const std::vector<pv::view::LogicSignal *> &sigs,
                                uint32_t threshold, GlitchFilterMode mode);
  void on_preview_batch_changed(const std::vector<pv::view::LogicSignal *> &sigs,
                                uint32_t threshold, GlitchFilterMode mode);

public:
  // ---- Internal accessors for delegate classes ----
  // Phase 2: Replaced friend declarations with public accessor methods.
  // Delegates (ViewLayout, ViewCursors, etc.) hold a View* pointer and
  // call these accessors instead of directly touching private members.
  inline Viewport* fft_viewport() { return _fft_viewport; }
  inline Header* header_widget() { return _header; }
  inline DevMode* devmode_widget() { return _devmode; }
  inline QWidget* viewcenter_widget() { return _viewcenter; }
  inline ViewStatus* viewstatus_widget() { return _viewbottom; }
  inline QSplitter* vsplitter_widget() { return _vsplitter; }
  inline DeviceAgent* device_agent() { return _device_agent; }
  inline pv::toolbars::SamplingBar* sampling_bar() { return _sampling_bar; }
  inline std::list<QWidget*>& viewport_list() { return _viewport_list; }
  inline std::map<int,int>& trace_view_map() { return _trace_view_map; }
  inline bool header_collapsed() const { return _header_collapsed; }
  inline bool destroying() const { return _destroying; }
  inline void set_destroying(bool v) { _destroying = v; }
  inline bool is_decoder_analog_trigger_hold() const { return _decoder_analog_trigger_hold; }
  inline Viewport* active_viewport() { return _active_viewport; }
  inline void set_active_viewport(Viewport* vp) { _active_viewport = vp; }
  inline ViewLayout* layout_delegate() { return _layout.get(); }
  inline ViewDataSync* data_sync_delegate() { return _data_sync.get(); }
  // per-tab 显示状态转发（数据模型重构澄清：显示/执行双轨收敛）。全局
  // session 状态保留为执行层语义；渲染/交互的显示判定一律走本视图状态。
  // IRenderView override：渲染管线经接口读取。
  bool is_stopped_status() const override { return _data_sync->is_stopped_status(); }
  bool is_running_status() const override { return _data_sync->is_running_status(); }
  bool is_init_status() const override { return _data_sync->is_init_status(); }
  void schedule_visible_range_notify();
  inline int maxScrollValue() const { return MaxScrollValue; }
  inline SigSession* session_ptr() { return _session; }
  inline int rulerHeight() const { return RulerHeight; }
  inline void set_viewport_margins(int left, int top, int right, int bottom) {
    setViewportMargins(left, top, right, bottom);
  }
  void v_scroll_value_changed(int value);

  // ---- Internal helpers (public for delegate access) ----
  void get_scroll_layout(int64_t &length, int64_t &offset);
  void update_scroll();
  void update_margins();
  void set_scale(double scale);
  void set_trig_cursor_posistion(uint64_t percent);
  void make_cursors_order();
  void clear();
  void reconstruct();

  // Re-pin the bottom status overlay (ViewStatus) to the bottom of the time
  // viewport. It is a plain child widget with manually managed geometry, so
  // it must be repositioned whenever the viewport height changes (window
  // resize / work-mode switch). Without this the bar stays at the previous y
  // and floats in the middle of the waveform area.
  void reposition_status_bar();

private:

  // ---- Private static constants ----
  static const int LabelMarginWidth;
  static const int RulerHeight;
  static const int MaxScrollValue;
  static const int MaxHeightUnit;

  // ---- Event handlers (private) ----
  bool eventFilter(QObject *object, QEvent *event);
  bool viewportEvent(QEvent *e);
  void paintEvent(QPaintEvent *event);
  void resizeEvent(QResizeEvent *e);
  void scrollContentsBy(int dx, int dy);

  // Restart the visible-range debounce timer. Repeated calls while the
  // the last call in a burst of drag/zoom events fires visible_range_changed.
  // (Declaration in public section above for delegate access.)

  // ---- Delegate members (Phase E + J) ----
  std::unique_ptr<ViewLayout> _layout;
  std::unique_ptr<ViewCursors> _cursors;
  std::unique_ptr<ViewDerivedTraces> _derived;
  std::unique_ptr<ViewSignalSync> _signal_sync;
  std::unique_ptr<ViewGlitchFilter> _glitch_filter;
  std::unique_ptr<ViewDataSync> _data_sync;

  // ---- Session / data source ----
  SigSession *_session;
  pv::toolbars::SamplingBar *_sampling_bar;
  DockUiState _dock_ui_state;

  // ---- View-owned signal/trace wrappers ----

  // ---- Viewport / widgets ----
  QWidget *_viewcenter;
  ViewStatus *_viewbottom;
  QSplitter *_vsplitter;
  Viewport *_time_viewport;
  Viewport *_fft_viewport;
  Viewport *_active_viewport;
  std::list<QWidget *> _viewport_list;
  std::map<int, int> _trace_view_map;
  Ruler *_ruler;
  Header *_header;
  DevMode *_devmode;
  bool _header_collapsed;

  // ---- Scale / offset ----
  // Scale/offset/signal-height state migrated to ViewLayout delegate.
  double _trig_hoff;

  // ---- Visible-range notify debounce ----
  // Single-shot 100ms timer coalescing bursts of scale/offset/resize changes
  // into a single visible_range_changed() emission. Owned by View (parent
  // QObject) so it is destroyed automatically.
  QTimer *_viewport_change_timer = nullptr;

  // P1-A: Delayed view-update coalescing timer. Single-shot; 帧间隔取自
  // AppConfig::view_frame_interval_ms()（用户可配的帧率上限）。
  QTimer *_delayed_view_update_timer = nullptr;
  bool _delayed_view_update_pending = false;

  // ---- 滚轮缩放动画 ----
  // 帧定时器 + 单调时钟。时钟用 QElapsedTimer（单调）而非墙钟，
  // 使系统时间被改动不会影响动画进度。定时器只在动画期间运行。
  // 帧间隔同样取自 AppConfig::view_frame_interval_ms()。
  QTimer *_zoom_anim_timer = nullptr;
  QElapsedTimer _zoom_anim_clock;

  // ---- 水平平移动画（边沿导航等程序化跳转） ----
  // 与缩放动画同样复用帧定时器 + 单调时钟，各自独立启停。
  QTimer *_pan_anim_timer = nullptr;
  QElapsedTimer _pan_anim_clock;

  // P2: decode-only repaint pending flag. When set, the coalescing timer
  // drains via viewport_update_decode_only() (skips set_decode_dirty) instead
  // of the full viewport_update(). A full update request supersedes it.
  bool _decode_only_repaint_pending = false;
  // P2: decode-only viewport update — repaint the decode trace layer only,
  // without marking the signal pixmap dirty (signals unchanged during decode
  // growth). Marks _time_viewport for a decode-only paint then updates.
  void viewport_update_decode_only();

  // 从 AppConfig 读取帧率上限并应用到重绘合并 / 缩放 / 平移三个定时器。
  void apply_frame_rate();

  // P3-D4: main-thread event-loop lag detector. 100ms periodic tick that
  // records the max tick overshoot into the perf log, to prove whether the
  // GUI thread is actually blocked (freeze) and for how long.
  QTimer *_event_lag_timer = nullptr;

  // Active benchmark frame driver and auto-stop timer
  QTimer *_benchmark_timer = nullptr;
  QTimer *_benchmark_stop_timer = nullptr;

  // (trigger position fix _trig_hoff is declared above in the layout section)

  // ---- Cursors ----
  // Cursor state migrated to ViewCursors delegate (Phase 1).

  // ---- Misc ----
  QPoint _hover_point;

  bool _dso_auto;
  bool _show_lissajous;
  bool _destroying = false;
  DeviceAgent *_device_agent;

  // ---- Decoder analog trigger display-hold (atomic page-flip) ----
  // When _decoder_analog_trigger_hold is true, viewport updates are
  // suppressed so the old frame stays visible while a new frame is
  // being decoded and aligned. Once the trigger position is committed,
  // hold is released and the viewport updates atomically.
  bool _decoder_analog_trigger_hold = false;
  // Pending trigger position (sample + display percent) staged during HOLD.
  bool _decoder_analog_trigger_pending = false;
  uint64_t _decoder_analog_trigger_pending_sample = 0;
  int _decoder_analog_trigger_pending_percent = 50;

};

} // namespace view
} // namespace pv

#endif // PXVIEW_PV_VIEW_VIEW_H