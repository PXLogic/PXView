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

#include "pv/view/renderer/rasterize.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

#include <QPen>
#include <QPointF>
#include <QRect>
#include <QRectF>
#include <QVector>

#include "pv/base/log.h"
#include "pv/data/snapshot/analogsnapshot.h"
#include "pv/data/snapshot/dsosnapshot.h"
#include "pv/data/snapshot/logicsnapshot.h"

using namespace std;

namespace pv {
namespace view {

// Mirror of LogicSignal::TogMaxScale (logic edge-density compression factor).
// Kept local so this pure function has no dependency on the Signal class.
static constexpr uint16_t kRasterizeTogMaxScale = 10;

// Motion-LOD: 缩放动画帧使用的 toggle 上限除数。比静止期的 10 更粗 ——
// 每像素允许记录的 toggle 数上限 = width / divisor，除数越大画的竖线越少。
// 动画的每一帧都要重建整个信号 pixmap（view_params_changed 强制 rebuild），
// 而栅格化成本与绘制出的 toggle 数成正比；缩放运动中的密集边沿本就不可辨，
// 降精度能把单帧成本压下一半以上。动画结束帧（t>=1）need_update 触发一次
// 全精度重建，用户最终看到的仍是完整细节。
static constexpr uint16_t kRasterizeMotionTogDivisor = 4;

void logic_edge_rects(const std::vector<std::pair<uint16_t, bool>> &togs,
                      int high_offset, int low_offset,
                      std::vector<QRect> &out) {
  // 契约见 rasterize.h。size()<2 一律不绘制：
  //   0 — get_display_edges 失败（非法区间，或 roll 模式下环形缓冲被重置/缩小
  //       的竞态；它清空容器后提前 return）；
  //   1 — 该通道 max_togs<=1（width<=19px），一个 toggle 都没记录。
  //
  // 这条守卫是必需的：点对点遍历的端点是 begin()+1 与 end()-1，size()<2 时起点
  // 已经越过终点，而循环条件是"不相等才继续"——两个端点一旦"错车"就永不相等，
  // 迭代器会一路狂奔读越界内存（现场崩溃：%r12 比 %rdx 大 838KB 后撞上未提交
  // 页，0xc0000005）。此处改用下标遍历，结构上不可能错车。
  const size_t n = togs.size();
  if (n < 2)
    return;

  int preX = 0;
  // 起始电平就是首点携带的电平（get_display_edges 的返回值与之相同）。
  int preY = togs[0].second ? high_offset : low_offset;
  for (size_t k = 1; k + 1 < n; ++k) {
    const int x = togs[k].first;
    out.push_back(QRect(preX, preY, x - preX + 1, 1));
    out.push_back(QRect(x, high_offset, 1, low_offset - high_offset + 1));
    preX = x;
    preY = togs[k].second ? high_offset : low_offset;
  }
  const int x = togs[n - 1].first;
  out.push_back(QRect(preX, preY, x - preX + 1, 1));
}

void rasterize_logic_channel(
    QPainter &p, data::LogicSnapshot *snapshot, int channel_index,
    int left, int right, int y, int total_height, const QColor &colour,
    double scale, int64_t offset, uint64_t end_align_sample,
    const PaintContext &ctx, const std::vector<GlitchRange> *preview_ranges) {
  // Verbatim extraction of LogicSignal::paint_mid_align (no arithmetic
  // changes — pixel parity required). Members replaced by parameters;
  // _cur_pulses/_cur_edges replaced by local buffers.
  if (!snapshot)
    return;
  assert(right >= left);

  // 运行期守卫：`assert` 在 Release 被剔除，而 `right < left` 会让下面
  // `uint16_t width = right - left` 把负数截成 ~65535，进而以 width=65531
  // 之类的值去扫边沿（不崩，但是一次无意义的巨量扫描 + 越界绘制）。
  if (right <= left)
    return;

  if (scale <= 0)
    return;

  const int high_offset = y - total_height;
  const int low_offset = y;

  double samplerate = snapshot ? snapshot->samplerate() : 0;
  if (!snapshot || snapshot->empty() || samplerate == 0) {
    // 无数据/无采样率是未采集或未打开文件时的预期状态：静默返回。
    // 该函数在绘制热路径上，日志只能走编译期默认关闭的详细开关。
    if (PXV_VERBOSE_REPEAT_LOG)
      pxv_dbg(
          "rasterize_logic_channel: no data or samplerate==0, skipping paint");
    return;
  }

  if (!snapshot->has_data(channel_index)) {
    if (PXV_VERBOSE_REPEAT_LOG)
      pxv_dbg("rasterize_logic_channel: has_data false for index=%d, skipping "
              "paint",
              channel_index);
    return;
  }

  uint64_t ring_cnt = snapshot->get_ring_sample_count();
  if (ring_cnt == 0) {
    if (PXV_VERBOSE_REPEAT_LOG)
      pxv_dbg(
          "rasterize_logic_channel: ring_sample_count==0, skipping paint");
    return;
  }
  if (end_align_sample >= ring_cnt)
    end_align_sample = ring_cnt - 1;

  const int64_t last_sample = end_align_sample;
  const double samples_per_pixel = samplerate * scale;

  uint16_t width = static_cast<unsigned short>(right - left);
  const double start = static_cast<double>(offset) * samples_per_pixel;
  const double end = static_cast<double>((offset + width + 1)) * samples_per_pixel;
  const uint64_t end_index =
      min(max(static_cast<int64_t>(floor(end)), static_cast<int64_t>(0)), last_sample);
  const uint64_t start_index = max(static_cast<uint64_t>(floor(start)), static_cast<uint64_t>(0));

  if (start_index > end_index)
    return;

  width =
      min(width, static_cast<uint16_t>(ceil(static_cast<double>((end_index + 1)) / samples_per_pixel - static_cast<double>(offset))));
  const uint16_t max_togs =
      width / (ctx.motion_frame ? kRasterizeMotionTogDivisor
                               : kRasterizeTogMaxScale);

  // Scratch buffers (were LogicSignal::_cur_pulses/_cur_edges members).
  //
  // These used to be plain locals, i.e. three heap allocations per signal per
  // frame, executed on the GUI thread inside paintEvent(). Their contents are
  // fully regenerated below, so they are pure scratch: keeping one set alive
  // per rasterizer thread takes the allocator out of the paint path
  // completely. Painting is single-threaded, so thread_local is sufficient and
  // needs no lock (a per-frame std::pmr arena would be the other option, but
  // this is smaller and has zero per-frame bookkeeping).
  //
  // 水平电平段与竖直跳变段**统一用 1px 填充矩形**（wave_rects），一批 drawRects
  // 画完。两个理由：
  //
  // (1) 性能：同一批几何下 drawRects 比 drawLines 快 ~1.8-2.0x（竖直段长 = 通道高，
  //     dense 时占整帧填充量的大头），且水平段并入后整帧只剩一次绘制调用。
  //     dso/analog 的 min/max 分支同样用 drawRects 画每像素竖直填充。
  //
  // (2) 正确性（HiDPI 角点错位）：QLine 是"描边"图元，笔画以路径为中心。当画笔
  //     宽度为**偶数**（= 1 逻辑px × dpr，即 dpr=2/1.5 时）光栅化覆盖 y-1..y，而
  //     QRect 填充从 y 开始 —— 两者在角点恒定错开 1 个设备像素，横竖线接不上
  //     （dpr=1 时画笔宽=1 为奇数，恰好对齐，所以此前只在 125%/150%/200% 缩放下
  //     暴露）。全部改用 QRect 后所有图元都是原点对齐填充，角点在任意 DPR 下严丝
  //     合缝。QLine 含端点、QRect 半开，故矩形的宽/高需 +1 补足末端像素。
  //
  // 等价性（dpr=1 与旧线段形状逐像素一致 + 任意 DPR 下与全矩形参考一致）由
  // tests/qtest/view/test_rasterize.cpp 与 test_logic_render_cost.cpp 锁定。
  struct RasterizeScratch {
    std::vector<std::pair<bool, bool>> pulses;
    std::vector<std::pair<uint16_t, bool>> edges;
    std::vector<QRect> wave_rects;   // 水平段 + 竖直跳变（统一 1px 填充矩形）
  };
  thread_local RasterizeScratch scratch;
  std::vector<std::pair<bool, bool>> &cur_pulses = scratch.pulses;
  std::vector<std::pair<uint16_t, bool>> &cur_edges = scratch.edges;
  std::vector<QRect> &wave_rects = scratch.wave_rects;
  wave_rects.clear();

  const bool first_sample = snapshot->get_display_edges(
      cur_pulses, cur_edges, start_index, end_index, width, max_togs, static_cast<double>(offset),
      samples_per_pixel, static_cast<unsigned short>(channel_index));
  assert(cur_pulses.size() >= width);

  int preX = 0;
  int preY = first_sample ? high_offset : low_offset;
  int x = preX;

  // cur_edges（togs）展开成 1px 填充矩形。要求 size()>=2 才能走点对点遍历：
  //   - size()==0 ⇒ get_display_edges 失败（非法区间 / roll 模式下环形缓冲被
  //     重置的竞态），此时 pulses 同样为空，落到下面的分支后"什么都不画"；
  //   - size()==1 ⇒ 窄通道（max_togs<=1，width<=19px）一个 toggle 都没记录，
  //     落到 pulses 分支按像素绘制比画一条平线更准。
  // 两种退化情形都绝不伪造电平，与函数内其它失败守卫（return 不绘制）一致。
  if (cur_edges.size() >= 2 && cur_edges.size() < max_togs) {
    logic_edge_rects(cur_edges, high_offset, low_offset, wave_rects);
  } else if (cur_pulses.size() > 0) {
    std::vector<std::pair<bool, bool>>::const_iterator i = cur_pulses.begin();
    while (i != cur_pulses.end() - 1) {
      if ((*i).first) {
        wave_rects.push_back(QRect(preX, preY, x - preX + 1, 1));
        wave_rects.push_back(
            QRect(x, high_offset, 1, low_offset - high_offset + 1));
        preX = x;
        preY = (*i).second ? high_offset : low_offset;
      }
      x++;
      i++;
    }
    wave_rects.push_back(QRect(preX, preY, x - preX + 1, 1));
  }

  // Original: p.setPen(_colour.isValid() ? _colour : fore). The caller passes
  // the FINAL colour (already computed as _colour.isValid() ? _colour : fore).
  // 水平段与竖直跳变都是 1px 填充矩形，一批 drawRects 画完（见上方注释）。
  p.setPen(Qt::NoPen);
  p.setBrush(colour);
  p.drawRects(wave_rects.data(), static_cast<int>(wave_rects.size()));

  // === Glitch filter overlay (extracted from paint_mid_align Task 8) ===
  // Coordinate mapping: pixel x = sample_index / samples_per_pixel - offset
  // (offset is the pixel offset of the left edge; matches the edge/pulse
  // pixel coordinates produced by get_display_edges above).
  const int sig_idx = channel_index;

  // (1) Already-filtered ranges (red overlay). Drawn when the snapshot has
  //     been glitch-filtered AND the user has enabled the overlay. Read
  //     directly from the snapshot (thread-safe); takes precedence over the
  //     live preview.
  if (snapshot && snapshot->is_glitch_filtered() &&
      ctx.show_glitch_overlay) {
    // Immutable table, ref-counted: safe to walk while a background filter
    // pass is publishing a new revision, and never invalidated mid-loop.
    const auto ranges = snapshot->get_filtered_ranges(sig_idx);
    if (ranges && !ranges->empty()) {
      // Ranges are published in ascending `start` order (the filter scans
      // samples forward), so binary-search the visible window instead of
      // walking the whole table. The previous loop iterated every range on
      // every frame for every signal and culled off-screen ones *inside* the
      // loop — O(total ranges) per frame on the GUI thread, which on a dense
      // capture (millions of ranges) is itself enough to stall painting.
      auto it = std::lower_bound(
          ranges->begin(), ranges->end(), start_index,
          [](const data::LogicSnapshot::FillRange &r, uint64_t v) {
            return r.start < v;
          });
      // lower_bound lands on the first range *starting* at/after the window;
      // step back over any range that began earlier but still overlaps it.
      while (it != ranges->begin() && (it - 1)->end >= start_index)
        --it;

      p.setBrush(QColor(255, 82, 82, 90));
      p.setPen(Qt::NoPen);
      for (; it != ranges->end() && it->start <= end_index; ++it) {
        const auto &r = *it;
        if (r.end < start_index)
          continue; // off-screen cull
        int x1 = static_cast<int>((static_cast<double>(r.start) / samples_per_pixel - static_cast<double>(offset)));
        int x2 = static_cast<int>((static_cast<double>(r.end) / samples_per_pixel - static_cast<double>(offset)));
        if (x2 <= x1)
          x2 = x1 + 1;
        p.drawRect(x1, high_offset, x2 - x1, low_offset - high_offset);
      }
    }
  }
  // (2) Live preview ranges (orange overlay). Only shown while the popup is
  //     open and the snapshot is not yet actually filtered. Ranges are passed
  //     in (previously read from View::get_preview_ranges on the GUI thread).
  else if (preview_ranges && !preview_ranges->empty()) {
    p.setBrush(QColor(255, 183, 77, 70));
    p.setPen(Qt::NoPen);
    for (const auto &pulse : *preview_ranges) {
      if (pulse.end < start_index || pulse.start > end_index)
        continue;
      int x1 = static_cast<int>((static_cast<double>(pulse.start) / samples_per_pixel - static_cast<double>(offset)));
      int x2 = static_cast<int>((static_cast<double>(pulse.end) / samples_per_pixel - static_cast<double>(offset)));
      if (x2 <= x1)
        x2 = x1 + 1;
      p.drawRect(x1, high_offset, x2 - x1, low_offset - high_offset);
    }
  }
}

void draw_logic_hl_labels(QPainter &p, int y, int total_height,
                          const QColor &text_color) {
  // H/L logic-level labels at the leftmost of the lane. Kept OUT of
  // rasterize_logic_channel for two reasons: (1) that function stays a pure
  // waveform routine, and (2) the caller can draw the labels UNCONDITIONALLY
  // — including on an empty channel with no snapshot/no data — and AFTER the
  // waveform, so they sit on top. Mirrors ATK-Logic's DrawLogicBasics H/L text
  // and Saleae Logic 2's DigitalVerticalScale ticks.
  //
  // Geometry mirrors rasterize_logic_channel: y is the lane bottom
  // (get_y() + total_height/2), so the high line / lane top is y -
  // total_height and the low line / lane bottom is y. "H" is pinned just
  // below the top edge, "L" just above the bottom edge. Skipped when the lane
  // is too short or text_color is invalid (callers pass an invalid colour to
  // disable the feature).
  if (total_height < 18 || !text_color.isValid())
    return;

  const int lane_top = y - total_height;
  p.save();
  QFont hl_font = p.font();
  hl_font.setPixelSize(9);
  p.setFont(hl_font);
  p.setPen(QPen(text_color, 1));
  p.setBrush(Qt::NoBrush);
  p.drawText(2, lane_top + 10, "H");
  p.drawText(2, y - 2, "L");
  p.restore();
}

// Mirror of View::ForeAlpha (kept local so this pure function has no
// dependency on the View class).
static constexpr int kRasterizeForeAlpha = 200;

void rasterize_dso_channel(
    QPainter &p, data::DsoSnapshot *snapshot, int zeroY, int left, int right,
    int64_t start, int64_t end, int hw_offset, double samples_per_pixel,
    int channel_index, float top, float bottom, float scale,
    const QColor &colour) {
  // Verbatim extraction of DsoSignal::paint_per_pixel (no arithmetic
  // changes — pixel parity required). Members replaced by parameters; the
  // debug s_dso_timing writes (never read) are dropped; static thread_local
  // scratch buffers are retained (per-thread, no cross-thread sharing).
  const int width = right - left;
  if (width <= 0 || end <= start)
    return;

  // P1-c（统一读取抽象）：DSO 是通道平面布局，span.data 与旧
  // get_samples(start, end, channel_index) 返回的指针严格等价
  // （start_sample == start，无位打包取整），因此下方所有
  // `samples_buffer[s - start]` 索引保持不变。
  // contiguous_samples == sample_count - start，覆盖整个 [start, end)。
  const pv::data::SampleSpan sp =
      snapshot->span(static_cast<uint32_t>(channel_index), static_cast<uint64_t>(start),
                     static_cast<uint64_t>((end - start)));
  if (!sp.valid())
    return;
  const uint8_t *const samples_buffer = sp.data;

  QColor trace_colour = colour;
  trace_colour.setAlpha(kRasterizeForeAlpha);
  p.setPen(QPen(Qt::NoPen));
  p.setBrush(trace_colour);

  static thread_local QVector<QRectF> rects;
  if (rects.size() < width)
    rects.resize(width);
  QRectF *r = rects.data();

  const double spp = samples_per_pixel;
  const double base_sample = static_cast<double>(start);

  if (spp < 1.0) {
    // ---- Polyline mode (zoomed in: spp < 1.0) ----
    static thread_local QVector<QPointF> pts;
    if (pts.size() < width)
      pts.resize(width);

    p.setPen(QPen(colour));
    p.setBrush(Qt::NoBrush);

    int pt_count = 0;
    for (int x = 0; x < width; x++) {
      double sample_pos = base_sample + x * spp;
      int64_t s0 = static_cast<int64_t>(floor(sample_pos));
      double frac = sample_pos - static_cast<double>(s0);

      if (s0 < start) {
        s0 = start;
        frac = 0;
      }
      if (s0 >= end) {
        if (pt_count > 0)
          break;
        continue;
      }

      int64_t s1 = s0 + 1;
      if (s1 > end)
        s1 = end;
      uint8_t v0 = samples_buffer[s0 - start];
      uint8_t v1 =
          (s1 <= end && s1 > start) ? samples_buffer[s1 - start] : v0;
      float v = static_cast<float>(v0 + static_cast<float>((v1 - v0)) * frac);
      float y = min(max(top, static_cast<float>(zeroY) + (v - static_cast<float>(hw_offset)) * scale), bottom);
      pts[pt_count++] = QPointF(static_cast<float>((left + x)), y);
    }
    p.drawPolyline(pts.data(), pt_count);
  } else {
    // ---- Min/max mode (zoomed out: spp >= 1.0) ----
    static thread_local QVector<uint8_t> min_buf, max_buf;
    if (min_buf.size() < width) {
      min_buf.resize(width);
      max_buf.resize(width);
    }

    for (int x = 0; x < width; x++) {
      int64_t s_start = static_cast<int64_t>(floor(base_sample + x * spp));
      int64_t s_end = static_cast<int64_t>(floor(base_sample + (x + 1) * spp));

      if (s_start < start)
        s_start = start;
      if (s_end > end)
        s_end = end;
      if (s_end <= s_start)
        s_end = s_start + 1;
      if (s_end > end)
        s_end = end;
      if (s_start >= s_end) {
        if (x > 0) {
          min_buf[x] = min_buf[x - 1];
          max_buf[x] = max_buf[x - 1];
        } else {
          min_buf[x] = 128;
          max_buf[x] = 128;
        }
        continue;
      }

      const uint8_t *psrc = samples_buffer + (s_start - start);
      const int64_t span = s_end - s_start;
      uint8_t min_v = *psrc;
      uint8_t max_v = *psrc;
      for (int64_t i = 1; i < span; i++) {
        const uint8_t v = psrc[i];
        if (v < min_v)
          min_v = v;
        if (v > max_v)
          max_v = v;
      }
      min_buf[x] = min_v;
      max_buf[x] = max_v;
    }

    for (int x = 0; x < width; x++) {
      uint8_t draw_max = max_buf[x];
      uint8_t draw_min = min_buf[x];
      if (x + 1 < width) {
        draw_max = max(draw_max, min_buf[x + 1]);
        draw_min = min(draw_min, max_buf[x + 1]);
      }

      float y_top =
          min(max(top, static_cast<float>(zeroY) + static_cast<float>((draw_min - hw_offset)) * scale), bottom);
      float y_bot =
          min(max(top, static_cast<float>(zeroY) + static_cast<float>((draw_max - hw_offset)) * scale), bottom);

      float h = y_bot - y_top;
      if (h >= 0.0f && h < 1.0f)
        h = 1.0f;
      else if (h <= 0.0f && h > -1.0f)
        h = -1.0f;

      r[x] = QRectF(static_cast<float>((left + x)), y_top, 1.0f, h);
    }
    p.drawRects(r, width);
  }
}

void rasterize_analog_channel(
    QPainter &p, data::AnalogSnapshot *snapshot, int zeroY, int left,
    int right, uint64_t start_index, int64_t sample_count,
    double samples_per_pixel, int channel_index, float top, float bottom,
    int hw_offset, float scale, float float_scale, const QColor &colour) {
  // Verbatim extraction of AnalogSignal::paint_per_pixel (no arithmetic
  // changes — pixel parity required). Members replaced by parameters; the
  // member _rects scratch buffer is replaced by a static thread_local one.
  const int64_t channel_num = static_cast<int64_t>(snapshot->get_channel_num());
  const uint8_t unit_bytes = snapshot->get_unit_bytes();
  // 通道索引 -> snapshot 内部 order（全函数唯一一次转换）。
  // 不能把 order 当通道索引用：span() / get_ch_order() 收的是 SignalModel
  // 索引（sr_channel->index），对 demo 这类把模拟通道排在逻辑通道之后的
  // 设备，order 与 index 不相等，混用会导致 span() 返回空 span（波形不绘制）。
  const int order = snapshot->get_ch_order(channel_index);
  if (order < 0)
    return;
  // P1-c（统一读取抽象）+ B+C 收口：AnalogSnapshot 是单块交织布局。
  // 这里需要**整块样本组基址**来按 (ring * channel_num + order) 自行遍历，
  // 所以取 group_base（只有 Analog 的 group_base 与 data 不同 —— data 现在
  // 指向"本通道第一个样本"）。
  const pv::data::SampleSpan sp =
      snapshot->span(static_cast<uint32_t>(channel_index), 0, snapshot->get_sample_count());
  const uint8_t *const samples = sp.group_base;
  if (!samples || sample_count <= 0)
    return;

  const bool is_float = snapshot->is_float();
  const uint64_t sample_cnt = snapshot->get_sample_count();
  const uint64_t ring_end = snapshot->get_ring_end();
  const uint64_t data_size = sample_cnt * channel_num * unit_bytes;
  const double spp = samples_per_pixel;
  const int pixel_width = right - left;

  if (pixel_width <= 0)
    return;

  QColor trace_colour = colour;
  trace_colour.setAlpha(kRasterizeForeAlpha);
  p.setPen(QPen(Qt::NoPen));
  p.setBrush(trace_colour);

  static thread_local QVector<QRectF> rects;
  if (rects.size() < pixel_width)
    rects.resize(pixel_width + 10);
  QRectF *r = rects.data();

  // Helper: read a single sample value at ring index and map to screen Y.
  auto read_sample_y = [&](uint64_t ring_idx) -> float {
    uint64_t idx = (ring_idx * channel_num + order) * unit_bytes;
    if (idx + unit_bytes > data_size)
      return static_cast<float>(zeroY);
    float yvalue;
    if (is_float && unit_bytes == sizeof(float)) {
      yvalue = *reinterpret_cast<const float *>(samples + idx);
      yvalue = static_cast<float>(zeroY) - yvalue * float_scale;
    } else {
      yvalue = samples[idx];
      for (uint8_t i = 1; i < unit_bytes; i++)
        yvalue += (samples[idx + i] << (i * 8));
      yvalue = static_cast<float>(zeroY) + (yvalue - static_cast<float>(hw_offset)) * scale;
    }
    return min(max(yvalue, top), bottom);
  };

  if (spp < 1.0) {
    // ---- Polyline mode (zoomed in: spp < 1.0) ----
    // Opaque pen — bypasses alpha blending entirely.
    p.setPen(QPen(colour));
    p.setBrush(Qt::NoBrush);

    static thread_local QVector<QPointF> pts;
    if (pts.size() < pixel_width)
      pts.resize(pixel_width);

    int pt_count = 0;
    for (int x = 0; x < pixel_width; x++) {
      double sample_pos = static_cast<double>(x) * spp;
      uint64_t s0_offset = static_cast<uint64_t>(floor(sample_pos));
      double frac = sample_pos - static_cast<double>(s0_offset);

      if (s0_offset >= static_cast<uint64_t>(sample_count)) {
        if (pt_count > 0)
          break;
        continue;
      }

      uint64_t s0 = (start_index + s0_offset) % sample_cnt;
      uint64_t s1 = (s0 + 1) % sample_cnt;
      float y0 = read_sample_y(s0);
      float y1 = read_sample_y(s1);
      float v = static_cast<float>(y0 + static_cast<float>((y1 - y0)) * frac);
      pts[pt_count++] = QPointF(static_cast<float>((left + x)), v);

      if (s0 == ring_end)
        break;
    }
    p.drawPolyline(pts.data(), pt_count);
  } else {
    // ---- Min/max mode (zoomed out: spp >= 1.0) ----
    static thread_local QVector<float> min_buf, max_buf;
    if (min_buf.size() < pixel_width) {
      min_buf.resize(pixel_width);
      max_buf.resize(pixel_width);
    }

    // Pass 1: compute min/max Y for each pixel column.
    for (int x = 0; x < pixel_width; x++) {
      uint64_t s_start_off = static_cast<uint64_t>(floor(static_cast<double>(x) * spp));
      uint64_t s_end_off = static_cast<uint64_t>(floor(static_cast<double>(x + 1) * spp));
      if (s_end_off <= s_start_off)
        s_end_off = s_start_off + 1;
      if (s_end_off > static_cast<uint64_t>(sample_count))
        s_end_off = static_cast<uint64_t>(sample_count);
      if (s_start_off >= static_cast<uint64_t>(sample_count)) {
        if (x > 0) {
          min_buf[x] = min_buf[x - 1];
          max_buf[x] = max_buf[x - 1];
        } else {
          min_buf[x] = static_cast<float>(zeroY);
          max_buf[x] = static_cast<float>(zeroY);
        }
        continue;
      }

      uint64_t s0 = (start_index + s_start_off) % sample_cnt;
      float y_min = read_sample_y(s0);
      float y_max = y_min;

      for (uint64_t i = 1; i < s_end_off - s_start_off; i++) {
        uint64_t si = (start_index + s_start_off + i) % sample_cnt;
        if (si == ring_end)
          break;
        float yv = read_sample_y(si);
        if (yv < y_min)
          y_min = yv;
        if (yv > y_max)
          y_max = yv;
      }
      min_buf[x] = y_min;
      max_buf[x] = y_max;
    }

    // Pass 2: draw rectangles with vertical overlap to adjacent pixels.
    for (int x = 0; x < pixel_width; x++) {
      float draw_max = max_buf[x];
      float draw_min = min_buf[x];
      if (x + 1 < pixel_width) {
        draw_max = max(draw_max, min_buf[x + 1]);
        draw_min = min(draw_min, max_buf[x + 1]);
      }

      float h = draw_max - draw_min;
      if (h >= 0.0f && h < 1.0f)
        h = 1.0f;
      else if (h <= 0.0f && h > -1.0f)
        h = -1.0f;

      r[x] = QRectF(static_cast<float>((left + x)), draw_min, 1.0f, h);
    }
    p.drawRects(r, pixel_width);
  }
}

} // namespace view
} // namespace pv
