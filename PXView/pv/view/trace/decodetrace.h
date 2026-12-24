/*
 * This file is part of the PulseView project.
 * PXView is based on PulseView.
 *
 * Copyright (C) 2012 Joel Holdsworth <joel@airwebreathe.org.uk>
 * Copyright (C) 2014 DreamSourceLab <support@dreamsourcelab.com>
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

#ifndef PXVIEW_PV_VIEW_DECODETRACE_H
#define PXVIEW_PV_VIEW_DECODETRACE_H

#include <QElapsedTimer>
#include <QRectF>
#include <QString>
#include <cstdint>
#include <list>
#include <map>
#include <memory>
#include <vector>

#include "pv/data/decoderanalogdata.h"
#include "pv/data/decode/row.h"  // complete decode::Row (std::map key in _dense_row_cache)
#include "pv/view/trace/trace.h"

struct srd_channel;
struct srd_decoder;

class DsComboBox;

namespace pv {

class SigSession;

namespace data {
class DecoderStack;
class DataSource;

namespace decode {
class Annotation;
class Decoder;
class Row;
} // namespace decode
} // namespace data

namespace view {

// create by  SigSession
class DecodeTrace : public Trace {
  Q_OBJECT

private:
  enum DecodeSetRegions {
    NONEREG = -1,
    CHNLREG,
  };

  static const int ArrowSize;
  static const double EndCapWidth;
  static const int DrawPadding;

  static const int ControlRectWidth = 5;

  // Safe narrow-cast: this is a DecodeTrace.
  DecodeTrace* as_decode() override { return this; }
  const DecodeTrace* as_decode() const override { return this; }
  void accept(TraceVisitor& v) override { v.visit(*this); }
  void accept(ConstTraceVisitor& v) const override { v.visit(*this); }

  static const QString RegionStart;
  static const QString RegionEnd;

public:
  static QColor getChannelColor(int channelIndex);
  static QColor getErrorBgColor();
  static QColor getNoDecodeColor();
  static QColor getAnnColor(int channelIndex);
  static QColor getAnalogChannelColor(int channelIndex);
  static QColor getAnnOutlineColor(int channelIndex);

  static const QColor OutlineColours[16];

  static const int MaxAnnType = 100;

  DecodeTrace(pv::SigSession *session, std::shared_ptr<pv::data::DecoderStack> decoder_stack,
              int index);

public:
  ~DecodeTrace();

  bool enabled();

  inline std::shared_ptr<pv::data::DecoderStack> decoder() { return _decoder_stack; }

  // 解码行的稳定序号（创建时在所属文档 decoder stack 列表中的位置）。
  // 布局模型键 / decoder_layout 持久化键用它。注意不能用 Trace::get_index()：
  // 对解码行它返回 _index_list.front() —— 选项对话框提交绑定后那是“首个绑定
  // 逻辑通道号”（如绑定 {0,3} → 0），不是行标识，多个解码行会撞键。
  inline int decoder_ordinal() const { return _decoder_ordinal; }
  inline void set_decoder_ordinal(int ordinal) { _decoder_ordinal = ordinal; }

  // 用根解码器当前真实绑定的逻辑通道号刷新 _index_list（表头通道号显示
  // 与 get_index() 的数据来源）。构造时、以及每次绘制表头前调用，避免：
  //   - 自动/静默添加解码器（未走选项对话框）时 _index_list 停留在构造参数
  //     写入的“解码器序号”（首个解码器恒为 0）；
  //   - 会话恢复 / MCP 绑定探针后没有同步到 View 层。
  void sync_bound_channels();

  // Mirror the height into DecoderStack::height_hint so the .pxc profile
  // persists it (same contract as view_index_hint).
  void set_own_height(int height) override;

  void set_view(pv::view::IRenderView *view) override;

  /**
   * Paints the background layer of the trace with a QPainter
   * @param p the QPainter to paint into.
   * @param left the x-coordinate of the left edge of the signal.
   * @param right the x-coordinate of the right edge of the signal.
   **/
  void paint_back(QPainter &p, int left, int right, QColor fore, QColor back, const PaintContext &ctx) override;

  /**
   * Paints the mid-layer of the trace with a QPainter
   * @param p the QPainter to paint into.
   * @param left the x-coordinate of the left edge of the signal
   * @param right the x-coordinate of the right edge of the signal
   **/
  void paint_mid(QPainter &p, int left, int right, QColor fore, QColor back, const PaintContext &ctx) override;

  /**
   * Paints the foreground layer of the trace with a QPainter
   * @param p the QPainter to paint into.
   * @param left the x-coordinate of the left edge of the signal
   * @param right the x-coordinate of the right edge of the signal
   **/
  void paint_fore(QPainter &p, int left, int right, QColor fore, QColor back, const PaintContext &ctx) override;

  int rows_size();

  // TDM/PWM analog port: per-channel decoded analog display controls.
  bool hit_test_analog_channel(int viewportY, int vOffset, int &ch_index,
      std::shared_ptr<pv::data::DecoderAnalogData> &out_data);
  bool get_analog_channel_rect(int ch_index, int vOffset, QRectF &screen_row_rect);
  bool get_analog_hover(int viewportX, int viewportY, int vOffset,
      uint64_t capture_sample, int &ch_index,
      pv::data::DecoderAnalogSample &sample, double &engineering_value,
      std::string &unit, QPointF &screen_point, QRectF &screen_row_rect);
  void set_indicator_heading_row(int row);
  void set_indicator_analog_channel(int ch_index);
  bool hit_test_indicator_auto_fit(
      int viewportX, int viewportY, int vOffset, int &out_ch_index,
      std::shared_ptr<pv::data::DecoderAnalogData> &out_data);
  void auto_fit_visible_analog(
      const std::shared_ptr<pv::data::DecoderAnalogData> &ch_data,
      uint64_t vis_start_sample, uint64_t vis_end_sample);
  void sync_analog_display_options(
      const std::shared_ptr<pv::data::DecoderAnalogData> &ch_data,
      bool sync_vpos, bool sync_vzoom);
  int analog_channel_count() const;

  QRectF get_rect(DecodeSetRegions type, int y, int right);

  /**
   * decode region
   **/
  int get_progress();

  void *get_key_handel();

  bool create_popup(bool isnew, QPoint anchor = QPoint());

protected:
  void paint_type_options(QPainter &p, int right, const QPoint pt, QColor fore);

private:
  void draw_annotation(const pv::data::decode::Annotation &a, QPainter &p,
                       QColor text_colour, int text_height, int left, int right,
                       double samples_per_pixel, double pixels_offset, int y,
                       size_t base_colour, double min_annWidth, QColor fore,
                       QColor back);

  void draw_nodetail(QPainter &p, int text_height, int left, int right, int y,
                     size_t base_colour, QColor fore, QColor back);

  void draw_instant(const pv::data::decode::Annotation &a, QPainter &p,
                    QColor fill, QColor outline, QColor text_color, int h,
                    double x, int y, double min_annWidth);

  void draw_range(const pv::data::decode::Annotation &a, QPainter &p,
                  QColor fill, QColor outline, QColor text_color, int h,
                  double start, double end, int y, QColor fore, QColor back);

  void draw_error(QPainter &p, const QString &message, int left, int right);

  void draw_unshown_row(QPainter &p, int y, int h, int left, int right,
                        QString info, QColor fore, QColor back);

  // View-layer helper: picks the best-fitting annotation text for the given
  // rect width using the supplied font metrics. Moved here from
  // pv::data::decode::Annotation so the Core Annotation class stays a pure
  // data class free of QFont/QFontMetrics dependencies.
  // fmt: 显示格式（DecoderDataFormat）。静态成员拿不到 _decoder_stack，
  // 由调用方传入（Plan D：格式是视图参数）。
  static QString best_annotation_text(
      const pv::data::decode::Annotation &a, double rect_width,
      const QFontMetrics &fm, int fmt);

signals:
  void decoded_progress(int progress);

private slots:
  void on_new_decode_data();

  void on_decode_done();

  void on_error_message_changed(const QString &msg);

public:
// P0-3 fix: _delete_flag removed — lifetime managed by shared_ptr.

private:
  data::DataSource *_data_source = nullptr;
  std::shared_ptr<pv::data::DecoderStack> _decoder_stack;
  int _decoder_ordinal = 0;
  
  uint64_t _decode_cursor1; // the cursor key, sample start index
  uint64_t _decode_cursor2;

  std::vector<QString> _cur_row_headings;

  // Ctrl-hover analog V-ZOOM locator / auto-fit button.
  int _indicator_heading_row = -1;
  QRectF _indicator_button_rect;

  QElapsedTimer _update_timer;
  QElapsedTimer _decode_elapsed_timer; // tracks total decode duration

  // P3-F2: per-row dense render cache. Between decode publishes the annotation
  // data is unchanged, yet viewport repaints that arrive through Qt/widget
  // paths (Viewport::update — ~50/s during decode growth, seen from
  // Qt6Widgets.dll) re-rendered the FULL growing annotation set every frame:
  // an O(N) per-row scan + fillRect at full scale, which froze the GUI for the
  // whole decode duration when the annotation growth was on screen. Caching
  // the dense pixel buckets keyed on (row data pointer, scale, offset, clip,
  // annotation height, theme color signature) turns those between-publish
  // repaints into a cheap bucket replay. Any key change (new publish -> new
  // data pointer, zoom/scroll, theme switch) misses and falls back to the full
  // re-render, so rendering semantics are unchanged.
  struct DenseRowCache {
    const void *data_ptr = nullptr;  // srow.data.get(); changes each publish
    double spp = 0;                  // samples_per_pixel
    int64_t offset = 0;              // pixels_offset
    int left = 0, right = 0;         // pixel clip range
    int height = 0;                  // annotation_height
    uint32_t color_sig = 0;          // theme color signature (invalidates on theme change)
    std::vector<uint8_t> col_valid;  // cached per-column buckets
    std::vector<uint8_t> col_color;
  };
  std::map<const pv::data::decode::Row, DenseRowCache> _dense_row_cache;
};

} // namespace view
} // namespace pv

#endif // PXVIEW_PV_VIEW_DECODETRACE_H
