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

// Phase J (modernize-view-layer-v3): signal-group / signal-rebuild /
// signals-changed layout behaviour extracted from the View God-class.
// ViewSignalSync is declared a friend of View so it can touch the private
// signal state (_own_signals lives on ViewSignalSync itself; _session /
// _data_source / _document / _device_agent / _trace_view_map /
// _time_viewport / _fft_viewport / _vsplitter / _viewport_list / _header
// live on View; _signalHeight / _signalHeightScale / _spanY live on
// ViewLayout — accessed via _view->layout_delegate()->…)
// directly. Cross-method calls that remain on View (e.g. get_traces,
// get_work_mode, normalize_layout, header_updated, update_scale_offset,
// data_updated, mark_derived_traces_dirty, set_data_document,
// viewport_update) go through _view->… so the public View API is unchanged.

#include "pv/view/view_signal_sync.h"

#include <algorithm>
#include <cmath>
#include <limits.h>
#include <map>
#include <memory>
#include <set>
#include <vector>

#include <QDebug>
#include <QColor>
#include <QScrollBar>

#include "pv/view/view.h"

#include "pv/config/appconfig.h"
#include "pv/data/decode/decoder.h"
#include "pv/data/stack/decoderstack.h"
#include "pv/data/document/sessiondocument.h"
#include "pv/data/model/signalconfigstore.h"
#include "pv/data/model/signalmodel.h"
#include "pv/base/pxvdef.h"
#include "pv/base/log.h"
#include "pv/session/sigsession.h"

#include "pv/data/model/signallayoutmodel.h"
#include "pv/data/model/signal_order.h"
#include "pv/view/signal/analogsignal.h"
#include "pv/view/trace/decodetrace.h"
#include "pv/view/signal/dsosignal.h"
#include "pv/view/component/header.h"
#include "pv/view/trace/lissajoustrace.h"
#include "pv/view/signal/logicsignal.h"
#include "pv/view/trace/mathtrace.h"
#include "pv/view/trace/make_way.h"
#include "pv/view/signal/signal.h"
#include "pv/view/signal/signalfactory.h"
#include "pv/view/trace/spectrumtrace.h"
#include "pv/view/trace/trace.h"
#include "pv/view/viewport/viewport.h"
#include "pv/view/component/viewstatus.h"
#include "pv/widgets/hoversplitter.h"

using namespace std;

namespace pv {
namespace view {

ViewSignalSync::ViewSignalSync(View *view) : _view(view) {}

namespace {
using pv::data::SignalKind;
using pv::data::SignalOrderEntry;

// 当前 View 所属标签页的文档（布局模型宿主）：优先取数据同步委托已绑定的
// 文档，其次回退到会话活动文档。
pv::data::SessionDocument *document_of(View *view) {
  if (!view)
    return nullptr;
  if (view->data_sync_delegate() && view->data_sync_delegate()->document_ptr())
    return view->data_sync_delegate()->document_ptr();
  if (view->session_ptr())
    return view->session_ptr()->get_active_document();
  return nullptr;
}

// 解码行的稳定身份 = 它在所属文档 decoder stack 列表中的位置序号 —— 这也是
// 布局模型 _decoders 与 decoder_layout 持久化的键（见 SigSession::remove_decoder
// 的 decoder_layout_remove_at 约定）。
//
// 绝不能用 Trace::get_index() 给解码行当键：对 DecodeTrace 它返回
// _index_list.front()，而选项对话框 commit_probes() 会把 _index_list 改成
// “绑定到的逻辑通道号列表”（如 {0,3} → get_index()==0）。于是新加/改绑的
// 解码行键 = 首个绑定通道号，与既有解码行（或自己的旧键）撞键：模型里
// _decoders[0] 已有显式 view_index 时，normalize() 会把它当“用户显式顺序”，
// 跳过默认锚定，直接落在旧解码行旁边（#25 添加解码器不聚拢的根因）。
// 文档不可用（单测/早期启动）时退回创建时记录的 ordinal。
int decoder_ordinal_of(View *view, Trace *t) {
  auto *dt = t ? t->as_decode() : nullptr;
  if (!dt)
    return t ? t->get_index() : 0;
  if (auto *doc = document_of(view)) {
    auto &stacks = doc->get_decoder_stacks();
    auto stack = dt->decoder();
    for (size_t i = 0; i < stacks.size(); ++i) {
      if (stacks[i].get() == stack.get())
        return static_cast<int>(i);
    }
  }
  return dt->decoder_ordinal();
}

// 解码轨道绑定的逻辑通道编号集合（probe 绑定值即逻辑通道 index）。
std::set<int> decoder_bound_logic_indices(Trace *t) {
  std::set<int> bound;
  auto *dt = t ? t->as_decode() : nullptr;
  if (!dt)
    return bound;
  if (auto stack = dt->decoder()) {
    for (auto &up : stack->stack()) {
      auto decoder = up.get();
      for (auto probe : decoder->binded_probe_list())
        bound.insert(decoder->binded_probe_index(probe));
    }
  }
  return bound;
}

SignalKind signal_kind_of(Trace *t) {
  if (!t)
    return SignalKind::Other;
  switch (t->get_type()) {
  case SR_CHANNEL_LOGIC:   return SignalKind::Logic;
  case SR_CHANNEL_ANALOG:  return SignalKind::Analog;
  case SR_CHANNEL_DSO:     return SignalKind::Dso;
  case SR_CHANNEL_DECODER: return SignalKind::Decoder;
  default:                 return SignalKind::Other;
  }
}
} // namespace

ViewSignalSync::~ViewSignalSync() {
  // unique_ptr containers auto-delete all Signal elements.
}

void ViewSignalSync::compute_signal_groups() {
  _signal_groups.clear();

  if (!_view->is_logic_rendering_mode()) {
    return;
  }

  std::vector<Trace *> all_traces;
  _view->get_traces(ALL_VIEW, all_traces);

  // 分组只关心逻辑通道（含 disabled，保持与原分组/归一化口径一致）和启用
  // 中的解码行；换算成纯数据描述符后交给 signal_order.cpp 的算法处理
  // （该算法与 normalize_signal_order 配套，可独立单测）。
  std::vector<Trace *> groupable;
  std::vector<SignalOrderEntry> entries;
  for (auto t : all_traces) {
    const bool is_logic = t->get_type() == SR_CHANNEL_LOGIC;
    const bool is_enabled_decoder =
        t->get_type() == SR_CHANNEL_DECODER && t->enabled();
    if (!is_logic && !is_enabled_decoder)
      continue;
    SignalOrderEntry e;
    e.kind = signal_kind_of(t);
    e.channel_index = (e.kind == SignalKind::Decoder)
                          ? decoder_ordinal_of(_view, t)
                          : t->get_index();
    e.view_index = t->get_view_index();
    if (is_enabled_decoder)
      e.bound_logic = decoder_bound_logic_indices(t);
    e.id = groupable.size();
    entries.push_back(std::move(e));
    groupable.push_back(t);
  }

  const auto members = pv::data::compute_signal_group_members(entries);
  int group_id = 0;
  for (const auto &mem : members) {
    SignalGroup group;
    group.group_id = group_id++;
    group.traces.reserve(mem.size());
    for (int entry_idx : mem)
      group.traces.push_back(groupable[entries[entry_idx].id]);
    _signal_groups.push_back(std::move(group));
  }

  for (auto &group : _signal_groups) {
    std::stable_sort(group.traces.begin(), group.traces.end(),
                     [](Trace *a, Trace *b) {
                       if (a->get_view_index() != b->get_view_index())
                         return a->get_view_index() < b->get_view_index();
                       if (a->get_type() != b->get_type())
                         return a->get_type() < b->get_type();
                       return a->get_index() < b->get_index();
                     });
  }
}

void ViewSignalSync::normalize_view_indices() {
  // ====================================================================
  // 统一 view_index 归一化事务 (redesign-channel-order-architecture)
  // ====================================================================
  // 顺序的唯一权威是 Core data 层的 SignalLayoutModel（由当前标签页文档持有）：
  //   - 本函数只负责把 Trace* 搬运成 SignalOrderEntry 交给模型的 normalize()；
  //   - 模型用自身存储的权威顺序覆盖条目上的镜像值，执行 signal_order.cpp 的
  //     纯算法（可独立单测：tests/qtest/view/test_signal_order.cpp），把规范
  //     序号写回模型，再返回；
  //   - 这里最后一步仅把返回值镜像到 Trace（View 不持有独立副本，也不回写文档）。
  // 文档不可用时（早期启动 / 单测）退化为对条目直接跑纯算法，语义不变。
  //
  // 规则摘要：
  // 1. 显式 view_index (>=0) 的轨道按 view_index 排在前；
  // 2. 新轨道按类型 + channel index 排在后；其中 view_index == -1 的新解码
  //    行默认锚定到其绑定逻辑通道的最后一条之后（仅逻辑渲染模式），与该组
  //    自动归类；一旦用户拖动或配置恢复写入 view_index，锚定永不生效；
  // 3. 压缩成 0, 1, 2, ... 连续序列。
  // ====================================================================

  std::vector<Trace *> all_traces;
  _view->get_traces(ALL_VIEW, all_traces);

  if (all_traces.empty())
    return;

  std::vector<SignalOrderEntry> entries;
  entries.reserve(all_traces.size());
  for (size_t i = 0; i < all_traces.size(); i++) {
    Trace *t = all_traces[i];
    SignalOrderEntry e;
    e.kind = signal_kind_of(t);
    e.channel_index = (e.kind == SignalKind::Decoder)
                          ? decoder_ordinal_of(_view, t)
                          : t->get_index();
    e.view_index = t->get_view_index();
    if (e.kind == SignalKind::Decoder)
      e.bound_logic = decoder_bound_logic_indices(t);
    e.id = i;
    entries.push_back(std::move(e));
  }

  if (auto *doc = document_of(_view)) {
    doc->layout_model().normalize(entries, _view->is_logic_rendering_mode());
  } else {
    pv::data::normalize_signal_order(entries,
                                     _view->is_logic_rendering_mode());
  }

  // Trace 只是镜像：写入模型返回的规范序号。
  for (const auto &e : entries) {
    Trace *tr = all_traces[e.id];
    if (tr->get_view_index() != e.view_index)
      tr->set_view_index(e.view_index);
  }

  // 不变量 1（view_index 是 0..n-1 的排列）只依赖刚赋的值，可在此立即校验。
  // 不变量 2（每个 group 内 view_index 连续）依赖 _signal_groups，而后者由
  // compute_signal_groups() 【在本函数之后】重建——这里若一并校验，读到的是
  // 【上一轮】的陈旧分组，切 tab / 增删通道时会刷出 "group N 内 view_index
  // 不连续" 的假告警（序号本身完全合法）。因此不变量 2 的校验移到
  // signals_changed() 里 compute_signal_groups() 之后。
  validate_view_index_permutation();
}

// ---------------------------------------------------------------------------
// 不变量校验的自由函数实现已抽到 view_index_invariants.cpp（widget-free，
// 可独立单测：tests/qtest/view/test_view_index_invariants.cpp）。
// 下面两个成员方法是薄包装，保持 ViewSignalSync 的原有调用点不变。
// ---------------------------------------------------------------------------

bool ViewSignalSync::validate_view_index_permutation() const {
  std::vector<Trace *> all_traces;
  _view->get_traces(ALL_VIEW, all_traces);
  return view_index_is_permutation(all_traces);
}

bool ViewSignalSync::validate_signal_group_contiguity() const {
  return signal_groups_are_contiguous(_signal_groups);
}

bool ViewSignalSync::validate_view_index_invariants() const {
  return validate_view_index_permutation() && validate_signal_group_contiguity();
}

void ViewSignalSync::classify_traces(std::vector<Trace *> &time_traces,
                                      std::vector<Trace *> &fft_traces,
                                      std::vector<Trace *> &logic_traces,
                                      std::vector<Trace *> &decoder_traces) {
  std::vector<Trace *> traces;
  _view->get_traces(ALL_VIEW, traces);

  for (auto t : traces) {
    if (_view->trace_view_map()[t->get_type()] == TIME_VIEW) {
      time_traces.push_back(t);
    } else if (_view->trace_view_map()[t->get_type()] == FFT_VIEW) {
      if (t->enabled())
        fft_traces.push_back(t);
    }

    if (t->get_type() == SR_CHANNEL_LOGIC)
      logic_traces.push_back(t);
    else if (t->get_type() == SR_CHANNEL_DECODER)
      decoder_traces.push_back(t);
  }

  // classify_traces 仅做分类，不赋值或修改 view_index。
  // view_index 的统一赋值由 normalize_view_indices() 负责。
}

void ViewSignalSync::update_fft_viewport(const std::vector<Trace *> &fft_traces) {
  if (!fft_traces.empty()) {
    if (!_view->fft_viewport()->isVisible()) {
      _view->fft_viewport()->setVisible(true);
      _view->fft_viewport()->clear_measure();
      _view->viewport_list().push_back(_view->fft_viewport());
      _view->vsplitter_widget()->refresh();
    }

    for (auto t : fft_traces) {
      t->set_view(_view);
      t->set_viewport(_view->fft_viewport());
      t->set_totalHeight(_view->fft_viewport()->height());
      t->set_v_offset(_view->fft_viewport()->geometry().bottom());
    }
  } else {
    _view->fft_viewport()->setVisible(false);
    _view->vsplitter_widget()->refresh();

    std::list<QWidget *>::iterator iter = _view->viewport_list().begin();
    for (unsigned int i = 0; i < _view->viewport_list().size(); i++, iter++) {
      if ((*iter) == _view->fft_viewport())
        break;
    }
    if (iter != _view->viewport_list().end())
      _view->viewport_list().erase(iter);
  }
}

void ViewSignalSync::layout_time_signals(
    std::vector<Trace *> &time_traces,
    const std::vector<Trace *> &logic_traces,
    const std::vector<Trace *> &decoder_traces) {
  if (time_traces.empty() || !_view->get_time_view())
    return;

  const double actualMargin = View::SignalMargin;
  int total_rows = 0;
  int label_size = 0;

  for (auto t : time_traces) {
    // 修复（禁用通道占位）：header 只画 enabled() 的行（header.cpp），布局
    // 却按 visible() 分配高度 —— MCP configure_channel 禁用 / dock "全部禁用"
    // 只改 enabled 不改 visible 时，禁用通道仍占一行高度，波形区出现空位
    // （并触发 rasterize_logic_channel 对空数据行的无效绘制）。布局与 header
    // 统一按 enabled() 跳过（DSO 通道保持常显）。
    if (t->as_dso() || (t->visible() && t->enabled()))
      total_rows += t->rows_size();
    if (t->rows_size() != 0 && (t->as_dso() || (t->visible() && t->enabled())))
      label_size++;
  }

  const double height =
      (_view->get_time_view()->height() - 2 * actualMargin * label_size) *
      1.0 / total_rows;

  if (_view->device_agent()->have_instance() == false) {
    pxv_warn("ViewSignalSync::compute_layout: no device instance, skipping layout");
    return;
  }

  if (_view->is_logic_rendering_mode()) {
    _view->layout_delegate()->set_signalHeight(_view->layout_delegate()->signalHeightScale());
  } else if (_view->get_work_mode() == DSO) {
    int analog_fixed_height = 0;
    int analog_rows = 0;
    for (auto t : time_traces) {
      if (t->signal_type() == SR_CHANNEL_ANALOG &&
          t->visible() && t->rows_size() != 0) {
        if (t->get_own_height() > 0)
          analog_fixed_height += t->get_own_height();
        else
          analog_fixed_height += 48;
        analog_rows += t->rows_size();
      }
    }
    int dso_rows = total_rows - analog_rows;
    if (dso_rows > 0) {
      _view->layout_delegate()->set_signalHeight((_view->header_widget()->height() - View::DsoStatusHeight -
           _view->horizontalScrollBar()->height() -
           2 * actualMargin * label_size -
           analog_fixed_height) *
          1.0 / dso_rows);
    } else {
      _view->layout_delegate()->set_signalHeight((_view->header_widget()->height() - View::DsoStatusHeight -
           _view->horizontalScrollBar()->height() -
           2 * actualMargin * label_size) *
          1.0 / total_rows);
    }
  } else {
    _view->layout_delegate()->set_signalHeight(static_cast<int>(((height <= 0) ? 1 : height)));
  }

  _view->layout_delegate()->set_spanY(_view->layout_delegate()->signalHeight() + 2 * actualMargin);
  double next_v_offset = actualMargin;

  if (_view->is_logic_rendering_mode()) {
    std::vector<Trace *> non_logic_traces;
    for (auto t : time_traces) {
      if (t->get_type() != SR_CHANNEL_LOGIC &&
          t->get_type() != SR_CHANNEL_DECODER) {
        non_logic_traces.push_back(t);
      }
    }

    time_traces.clear();
    std::vector<Trace *> all_traces;

    for (auto t : logic_traces)
      all_traces.push_back(t);

    for (auto t : non_logic_traces) {
      if (t->get_view_index() != -1)
        all_traces.push_back(t);
      else
        time_traces.push_back(t);
    }

    for (auto t : decoder_traces) {
      if (t->get_view_index() != -1)
        all_traces.push_back(t);
      else
        time_traces.push_back(t);
    }

    sort(all_traces.begin(), all_traces.end(), View::compare_trace_view_index);

    for (auto t : all_traces)
      time_traces.push_back(t);
  }

  int current_group_id = -1;

  for (auto t : time_traces) {
    t->set_view(_view);
    t->set_viewport(_view->get_time_view());

    // 拖动事务进行中：快照域内轨道的 y 坐标由让位预览（不可变快照）唯一驱动。
    // 解码进度/数据拷贝完成会异步触发 signals_changed() → 本函数，若在这里
    // 用按下时的旧 view_index 顺序改写 v_offset，下一帧预览又会改回来 ——
    // 两个写入源逐帧互相覆盖，表现就是"拖第 1 个通道、组内第 5 个通道抖动"。
    // 参照 Logic 2 的 isReorderingRows：拖动期间布局写入权归拖动事务独占，
    // 正式布局等松手 commit 之后的 signals_changed() 再做（那时快照已清）。
    if (_drag_snapshot.valid() &&
        std::any_of(_drag_snapshot.rows.begin(), _drag_snapshot.rows.end(),
                    [t](const make_way::DragRow<Trace *> &row) {
                      return row.item == t;
                    }))
      continue;

    if (t->rows_size() == 0)
      continue;

    if (!t->as_dso() && (!t->visible() || !t->enabled()))
      continue;

    int trace_group_id = -1;
    for (auto &group : _signal_groups) {
      for (auto gt : group.traces) {
        if (gt == t) {
          trace_group_id = group.group_id;
          break;
        }
      }
      if (trace_group_id != -1)
        break;
    }

    if (current_group_id != -1 && trace_group_id != current_group_id) {
      next_v_offset += View::GroupSpacing;
    }
    current_group_id = trace_group_id;

    double traceHeight;
    if (t->get_own_height() > 0) {
      traceHeight = t->get_own_height();
    } else if (t->signal_type() == SR_CHANNEL_ANALOG) {
      traceHeight = 48;
    } else {
      traceHeight = _view->layout_delegate()->signalHeight() * t->rows_size();
    }
    t->set_totalHeight(static_cast<int>(traceHeight));
    t->set_v_offset(qRound(next_v_offset + 0.5 * traceHeight + actualMargin));
    next_v_offset += traceHeight + 2 * actualMargin;

    if (auto *sig = t->as_dso()) {
      if (_view->is_logic_rendering_mode()) {
        sig->set_scale(sig->get_totalHeight());
      } else {
        const int scale_height =
            sig->get_view_rect().height() - View::DsoStatusHeight;
        sig->set_scale(scale_height > 0 ? scale_height
                                          : sig->get_view_rect().height());
      }
    } else if (auto *sig = t->as_analog()) {
      sig->set_scale(sig->get_totalHeight());
    }
  }
  _view->get_time_view()->clear_measure();
  _view->data_source()->update_dso_data_scale();
}

void ViewSignalSync::finalize_signal_layout() {
  _view->normalize_layout();

  for (auto &group : _signal_groups) {
    std::stable_sort(group.traces.begin(), group.traces.end(),
                     [](Trace *a, Trace *b) {
                       if (a->get_view_index() != b->get_view_index())
                         return a->get_view_index() < b->get_view_index();
                       if (a->get_type() != b->get_type())
                         return a->get_type() < b->get_type();
                       return a->get_index() < b->get_index();
                     });
  }

  _view->header_updated();
  _view->update_scale_offset();
  _view->data_updated();
}

void ViewSignalSync::signals_changed(const Trace *eventTrace) {
  (void)eventTrace;

  _view->mark_derived_traces_dirty();

  // 统一归一化 view_index (redesign-channel-order-architecture)
  // 必须在 compute_signal_groups 之前调用，因为分组逻辑依赖
  // 已归一化的 view_index 来判断通道是否连续。
  normalize_view_indices();

  compute_signal_groups();

  // 不变量 2 必须在 compute_signal_groups() 【之后】校验——它依赖刚重建的
  // _signal_groups；放在 normalize_view_indices() 里会读到上一轮的陈旧分组。
  validate_signal_group_contiguity();

  std::vector<Trace *> time_traces;
  std::vector<Trace *> fft_traces;
  std::vector<Trace *> logic_traces;
  std::vector<Trace *> decoder_traces;
  classify_traces(time_traces, fft_traces, logic_traces, decoder_traces);

  update_fft_viewport(fft_traces);

  layout_time_signals(time_traces, logic_traces, decoder_traces);

  finalize_signal_layout();
}

pv::data::DecoderLayoutMap ViewSignalSync::capture_decoder_layout() {
  pv::data::DecoderLayoutMap layout;
  const auto *doc = document_of(_view);
  const pv::data::DecoderLayoutMap *authoritative =
      doc ? &doc->layout_model().decoder_layout() : nullptr;
  std::vector<Trace *> traces;
  _view->get_traces(ALL_VIEW, traces);
  for (auto t : traces) {
    auto *decode = t->as_decode();
    if (!decode)
      continue;
    pv::data::DecoderLayoutState st;
    // 顺序以布局模型为准；模型尚无记录（新解码行尚未归一化）时退回镜像值，
    // 随后由归一化事务登记定序。高度是 View 采集的几何镜像。
    st.view_index = t->get_view_index();
    const int key = decoder_ordinal_of(_view, t);
    if (authoritative) {
      const auto it = authoritative->find(key);
      if (it != authoritative->end())
        st.view_index = it->second.view_index;
    }
    st.own_height = t->get_own_height();
    // .pxc 运输载具同步：save_decoders 序列化 hint，不直读 View 轨道。
    if (auto stack = decode->decoder()) {
      stack->set_view_index_hint(st.view_index);
      stack->set_height_hint(st.own_height);
    }
    layout[key] = st;
  }
  return layout;
}

void ViewSignalSync::apply_decoder_layout_from_document() {
  auto *doc = document_of(_view);
  if (!doc)
    return;
  const auto &layout = doc->layout_model().decoder_layout();
  if (layout.empty())
    return;

  std::vector<Trace *> traces;
  _view->get_traces(ALL_VIEW, traces);
  for (auto t : traces) {
    auto *decode = t->as_decode();
    if (!decode)
      continue;
    const auto it = layout.find(decoder_ordinal_of(_view, t));
    if (it == layout.end())
      continue;
    t->set_view_index(it->second.view_index);
    if (it->second.own_height > 0)
      t->set_own_height(it->second.own_height);
  }
}

void ViewSignalSync::reanchor_decoders_from_stacks() {
  auto *doc = document_of(_view);
  if (!doc)
    return;

  std::vector<Trace *> traces;
  _view->get_traces(ALL_VIEW, traces);

  std::vector<SignalOrderEntry> explicit_entries;
  bool any = false;
  for (auto *t : traces) {
    auto *decode = t->as_decode();
    if (!decode)
      continue;
    auto stack = decode->decoder();
    if (!stack)
      continue;
    any = true;
    // 高度 hint 同样是在 DecodeTrace 创建之后才由 load_decoders 写回栈的。
    if (stack->height_hint() > 0 &&
        decode->get_own_height() != stack->height_hint())
      decode->set_own_height(stack->height_hint());
    const int key = decoder_ordinal_of(_view, t);
    const int hint = stack->view_index_hint();
    if (hint >= 0) {
      // 保存过顺序（文件里的 view_index / 用户拖动后的 hint）：按保存值恢复，
      // 覆盖首次 normalize 在无探针时写进模型的临时底部序号。
      t->set_view_index(hint);
      SignalOrderEntry e;
      e.kind = SignalKind::Decoder;
      e.channel_index = key;
      e.view_index = hint;
      e.id = static_cast<int>(explicit_entries.size());
      explicit_entries.push_back(e);
    } else {
      // 没有保存顺序：清掉模型里的临时底部序号，按绑定通道重新锚定。
      t->set_view_index(-1);
      doc->layout_model().reset_decoder_view_index(key);
    }
  }
  if (!any)
    return;

  if (!explicit_entries.empty())
    doc->layout_model().apply_explicit_order(explicit_entries);

  _view->signals_changed(nullptr);
}

void ViewSignalSync::rebuild_signals_from_config(
    const pv::data::SignalConfig &config) {
  // Re-entrancy guard: if a nested broadcast (e.g. DeviceOptionsUpdated
  // from within this function) triggers on_event → rebuild_signals() →
  // rebuild_signals_from_config() again, abort immediately to prevent
  // infinite recursion / stack overflow.
  if (_rebuild_in_progress)
    return;
  _rebuild_in_progress = true;
  struct RebuildGuard {
    bool &flag;
    RebuildGuard(bool &f) : flag(f) {}
    ~RebuildGuard() { flag = false; }
  } _rebuild_guard(_rebuild_in_progress);

  _view->cancel_trace_drag_interaction();
  pv::data::SessionDocument *doc = document_of(_view);

std::vector<std::unique_ptr<Signal>> old_signals = std::move(_own_signals);
_own_signals.clear();

  // CRITICAL FIX: 不再用 config.work_mode 一刀切决定 channel_type/Signal 类型。
  // 上游 libsigrok 0.6 demo 设备在 work_mode=LOGIC 下同时存在 LOGIC + DSO
  // (8 logic + 5 dso) 通道；旧代码用 work_mode 强制把所有通道创建为同一种
  // Signal（LOGIC 模式下全部 LogicSignal），导致 DSO 通道被错误创建为
  // LogicSignal，dso_count=0，模拟波形不渲染。
  // 正确做法：以每个 ChannelConfig.type 作为单一真相源决定 Signal 子类。
  int work_mode = config.work_mode;

  // Do NOT assign a sequential default view_index here.
  // Leave view_index=-1 for all channels without a saved value.
  // normalize_view_indices() will assign correct view_index values
  // that group channels by type (LOGIC first, then ANALOG/DSO),
  // preventing interleaving.
  for (const auto &ch : config.channels) {
    // Create a temporary SignalModel for the channel configuration.
    // This SignalModel is not connected to a real device (no sr_channel),
    // but it allows the View layer to create Signal objects using the new
    // constructor signature.
    auto model = std::make_shared<data::SignalModel>();
    model->set_index(ch.index);
    model->set_enabled(ch.enabled);
    // Restore the persisted channel name (ChannelConfig::name, written by
    // SignalConfigStore::save_signal_config from sr_channel->name).
    // Falling back to the numeric index used to wipe every custom channel
    // label on tab switch / rebuild, because this is the only path that
    // recreates Signals from a persisted config.
    model->set_name(ch.name.empty() ? std::to_string(ch.index) : ch.name);

    // CRITICAL FIX: 用 ch.type（来自 ChannelConfig 元数据，由
    // SignalConfigStore::save_signal_config 从 SignalModel::type() 序列化）
    // 决定 model type。fallback：若 ch.type 未初始化（旧 .pxc 文件），
    // 用 work_mode 推断以保留向后兼容。
    int ch_type = ch.type;
    if (ch_type != SR_CHANNEL_LOGIC &&
        ch_type != SR_CHANNEL_DSO &&
        ch_type != SR_CHANNEL_ANALOG) {
      // 旧配置文件未保存 ch.type，按 work_mode 推断
      switch (work_mode) {
      case LOGIC:  ch_type = SR_CHANNEL_LOGIC;  break;
      case DSO:    ch_type = SR_CHANNEL_DSO;     break;
      case ANALOG: ch_type = SR_CHANNEL_ANALOG;  break;
      default:     ch_type = SR_CHANNEL_LOGIC;   break;
      }
    }
    model->set_type(ch_type);

    if (ch_type == SR_CHANNEL_DSO || ch_type == SR_CHANNEL_ANALOG) {
      model->set_vdiv_mv(ch.vdiv_mv);
      model->set_coupling(ch.coupling);
      model->set_hw_offset(ch.hw_offset);
      model->set_vertical_offset(ch.offset);
      model->set_zero_offset(ch.zero_offset);
      // Guard: vfactor=0 in config is invalid (causes assertion failure in
      // dslDial::set_factor). Old .pxc files saved in LA mode may have 0
      // for DSO channels. Clamp to 1 (x1 probe default).
      if (ch.vfactor == 0) {
        pxv_warn("ViewSignalSync::rebuild: ch[%d] vfactor==0 in config, clamping to 1",
                 ch.index);
      }
      model->set_vfactor(ch.vfactor > 0 ? ch.vfactor : 1);
    }

    // Inject the device config port (narrow IDeviceConfigPort) so the model
    // can write back probe/trigger config to the device. SigSession's device()
    // returns the concrete DeviceAgent, which implements IDeviceConfigPort.
    model->set_device_config_port(_view->session_ptr()->device());

    Signal *old_signal = nullptr;
    for (auto &os : old_signals) {
      if (os->get_index() == ch.index && os->signal_type() == ch_type) {
        old_signal = os.get();
        break;
      }
    }

    Signal *signal = nullptr;
    switch (ch_type) {
    case SR_CHANNEL_LOGIC:
      if (old_signal) {
        signal = new LogicSignal(old_signal->as_logic(),
                                 nullptr, model, _view->data_source());
      } else {
        signal = new LogicSignal(nullptr, model, _view->data_source());
      }
      break;
    case SR_CHANNEL_DSO:
      if (old_signal) {
        // carry over 旧 _data 快照指针，避免 rebuild 后 set_data 条件重绑
        // (依赖 _document->has_data()) 未命中时 _data 为 nullptr 导致波形消失。
        // 快照由 document/session 持有，old_signal 析构不释放，指针安全。
        // 若后续 set_data 重绑命中，会覆盖为最新 active 快照。
        signal = new DsoSignal(old_signal->as_dso(),
                               old_signal->as_dso()->data(),
                               model, _view->data_source());
      } else {
        signal = new DsoSignal(nullptr, model, _view->data_source());
      }
      break;
    case SR_CHANNEL_ANALOG:
      if (old_signal) {
        signal = new AnalogSignal(old_signal->as_analog(),
                                  nullptr, model, _view->data_source());
      } else {
        signal = new AnalogSignal(nullptr, model, _view->data_source());
      }
      break;
    default:
      pxv_warn("rebuild: UNKNOWN ch_type=%d for index=%d, no signal created", ch_type, ch.index);
      break;
    }

    if (signal) {
      signal->set_enabled(ch.enabled);
      signal->set_visible(ch.enabled);
      // Task 7 (purify-architecture-concepts): visible is no longer a
      // Core-serialized field. In-memory visible state across rebuilds is
      // preserved by SignalFactory::save_ui_state/restore_ui_state ONLY — it is
      // NOT persisted across sessions: neither through .pxc (which carries the
      // per-(driver, workMode) device profile) nor through workspace.json
      // (which carries per-tab session state). Making it persistent would mean
      // a new per-tab field in workspace.json, never a .pxc one.

      // UI 布局状态从 Core 布局模型镜像恢复（唯一权威）：
      // - view_index: 模型值 >= 0 时使用，否则保持 -1，由下游归一化事务定序
      // - v_offset: 模型值（无记录则 0）
      // - own_height: 模型值 >= 0 时使用，否则 DSO/Analog 保持 -1（自动高度），
      //   Logic 不调用 set_own_height（由 Trace 构造函数处理主题默认）
      pv::data::ChannelLayoutState layout_state;
      const bool has_layout =
          doc && doc->layout_model().channel_state({ch_type, ch.index},
                                                   &layout_state);
      signal->set_v_offset(has_layout ? layout_state.v_offset : 0);
      if (has_layout && layout_state.own_height >= 0) {
        signal->set_own_height(layout_state.own_height);
      } else if (config.work_mode == DSO || config.work_mode == ANALOG) {
        signal->set_own_height(-1);
      }
      if (has_layout && layout_state.view_index >= 0) {
        signal->set_view_index(layout_state.view_index);
      } else {
        // Leave -1: normalize_view_indices() will assign a correct
        // view_index that groups channels by type (LOGIC first,
        // then ANALOG/DSO), preventing interleaving.
        signal->set_view_index(-1);
      }
      _own_signals.push_back(std::unique_ptr<Signal>(signal));
    }
  }

// old_signals is a unique_ptr vector — it auto-deletes on scope exit.

  if (_view->data_sync_delegate()->document_ptr() && _view->data_sync_delegate()->document_ptr()->has_data()) {
for (auto &sig : _own_signals) {
if (auto *s = sig->as_logic()) {
        s->set_data(_view->data_sync_delegate()->document_ptr()->get_active_logic());
      } else if (auto *s = sig->as_analog()) {
        s->set_data(_view->data_sync_delegate()->document_ptr()->get_active_analog());
      } else if (auto *s = sig->as_dso()) {
        s->set_data(_view->data_sync_delegate()->document_ptr()->get_active_dso());
      }
    }
  }

  // 解码器布局与信号 view_index/own_height 同一时机恢复（tab 文档优先，
  // 出生时的 .pxc hint 只在文档无记录时生效）。
  apply_decoder_layout_from_document();

  signals_changed(nullptr);
}

void ViewSignalSync::rebuild_signals() {
  _view->cancel_trace_drag_interaction();
  _view->mark_derived_traces_dirty();

  // Dead-code removal: the original code guarded the inline config-apply path
  // behind `data_source() == document_ptr()`. That is always false — View
  // sets data_source() to the SigSession exactly once (View::View), and
  // set_data_source() has no external callers, so data_source() can never
  // equal the SessionDocument. Layout restoration for the session-as-source
  // path now happens inline below (the restore_doc block).

  if (!_view->data_source())
    return;

  auto created_sigs =
      SignalFactory::create_signals(_view->data_source(), _view->data_source());
  if (created_sigs.empty())
    return;

// unique_ptr auto-deletes when cleared
_own_signals.clear();

// Move all created signals into _own_signals.
// create_signals 新建的信号已使用 Trace 构造函数的默认高度，
// 无需在此二次重置。DSO/Analog 的自动高度由 set_data_document 路径处理。
_own_signals = std::move(created_sigs);

for (auto &sig : _own_signals) {
if (sig && sig->model()) {
      sig->set_enabled(sig->model()->enabled());
      sig->set_visible(sig->model()->enabled());
    }
  }

  // R9: restore persisted layout (view_index/v_offset/own_height) from
  // SessionDocument. Without this, rebuild_signals() (called from
  // DeviceOptionsUpdated handler after reload) creates Signals
  // with default heights, wiping the user's custom layout.
  // rebuild_signals_from_config() at line 2228 only runs when
  // _data_source == _document; this second path runs when _data_source is
  // _session (e.g., before/during capture), and must also restore layout.
  // 当 _document 为 nullptr 时（采集完成后 set_data_document 调用前 rebuild），
  // 从 session.get_active_document() 获取 config，恢复用户拖拽后的通道顺序。
  pv::data::SessionDocument *restore_doc = _view->data_sync_delegate()->document_ptr();
  if (!restore_doc && _view->session_ptr()) {
    restore_doc = _view->session_ptr()->get_active_document();
  }
  if (restore_doc && restore_doc->has_signal_config()) {
    const auto &layout = restore_doc->layout_model().channel_layout();
    const auto &cfg = restore_doc->get_signal_config();
    // Do NOT assign a sequential default view_index here.
    // Leave view_index=-1 for channels without a saved value.
    // normalize_view_indices() will assign correct view_index values
    // that group channels by type (LOGIC first, then ANALOG/DSO),
    // preventing interleaving.
    for (auto &sig : _own_signals) {
      // Mixed devices reuse the same index across channel types (LOGIC ch0 vs
      // DSO ch0), so the layout key must include the type.
      const int sig_type =
          sig->model() ? sig->model()->type() : sig->signal_type();
      const auto it = layout.find({sig_type, sig->get_index()});
      if (it != layout.end()) {
        sig->set_v_offset(it->second.v_offset);
        if (it->second.own_height >= 0) {
          sig->set_own_height(it->second.own_height);
        } else if (cfg.work_mode == DSO || cfg.work_mode == ANALOG) {
          sig->set_own_height(-1);
        }
        if (it->second.view_index >= 0) {
          sig->set_view_index(it->second.view_index);
        } else {
          sig->set_view_index(-1);
        }
      }
    }
  }

  // 自洽重放（非独立决策）：把 ViewDataSync 已存的文档指针原样重设，
  // 仅用于重建后重绑信号快照指针；绑定决策仍由 restore_view_data /
  // CopyToDocDone 的裁决点负责，本处不引入新的绑定来源。
  if (_view->data_sync_delegate()->document_ptr() && _view->data_sync_delegate()->document_ptr()->has_data()) {
    _view->set_data_document(_view->data_sync_delegate()->document_ptr());
  }

  // 解码器布局与信号 view_index/own_height 同一时机恢复（tab 文档优先，
  // 出生时的 .pxc hint 只在文档无记录时生效）。
  apply_decoder_layout_from_document();

  signals_changed(nullptr);
}

void ViewSignalSync::on_signals_changed() {
  // Incrementally update _own_signals to match the Core's SignalModel
  // list. Uses compute_change_event to detect the minimal update type,
  // avoiding full object recreation for minor changes.
  //
  // IMPORTANT: SignalModels ALWAYS live in SigSession (_data_source), never
  // in SessionDocument. SessionDocument does NOT own any SignalModel list — it
  // only stores data snapshots (_logic/_analog/_dso) plus the persisted
  // SignalConfig archive. (SessionDocument::get_signal_models() exists purely
  // as a dead-storage stub that returns an empty vector; the _signal_models
  // field was removed during the architecture purification work.) Using the
  // snapshot-source accessor here was a bug: when _document->has_data() is
  // true (after a capture), document_snapshot_source() returns _document, and
  // create_signals(_document) would read the empty model list, returning an
  // empty view-signal list. AllReplaced then deletes all existing view signals
  // and creates 0 new ones, clearing the waveform tracks
  // (Header::paintEvent shows traces=1).

  if (!_view->data_source()) {
    pxv_warn("on_signals_changed: no data_source, skipping");
    return;
  }

  if (_rebuild_in_progress)
    return;
  _rebuild_in_progress = true;
  struct RebuildGuard {
    bool &flag;
    RebuildGuard(bool &f) : flag(f) {}
    ~RebuildGuard() { flag = false; }
  } _guard(_rebuild_in_progress);

  // --- Plan B: detect derived-trace (decoder/spectrum) changes ---
  //
  // compute_change_event only compares SignalModels (Logic/Dso/Analog).
  // DecoderStacks are NOT in _signal_models, so adding/removing a decoder
  // yields Modified — which skips the full layout pass
  // (layout_time_signals) that sets _v_offset, _viewport, etc.
  //
  // To fix this, sample the derived-trace counts BEFORE update_signals
  // and compare with the Core's stack counts. If they differ, force a
  // full layout pass (signals_changed) instead of the Modified shortcut.
  //
  // This count comparison is stateless and cannot be polluted by
  // intermediate calls (unlike the _derived_traces_dirty flag, which
  // signals_modified_refresh itself toggles).
  auto *source = _view->document_snapshot_source();
  bool derived_changed = false;
  if (source) {
    size_t view_decode = _view->get_own_decode_traces().size();
    size_t core_decode = source->get_decoder_stacks().size();
    size_t view_spectrum = _view->get_own_spectrum_traces().size();
    size_t core_spectrum = source->get_spectrum_stacks().size();
    derived_changed = (view_decode != core_decode) ||
                      (view_spectrum != core_spectrum);
  }

  auto models = _view->data_source()->get_signal_models_snapshot();
  //
  // This does NOT directly touch _own_decode_traces / _own_spectrum_traces
  // / _own_math_trace / _own_lissajous_trace. Those are derived traces
  // that wrap Core-owned Stack/Model objects and are synced lazily via
  // sync_derived_traces() based on the Stack pointer identity (not the
  // Signal list).

  auto event = SignalFactory::compute_change_event(_own_signals, models);

  // If derived traces changed, upgrade Modified → full layout.
  // Added/Removed/AllReplaced already call signals_changed(nullptr)
  // via their layout helpers, so only Modified needs upgrading.
  if (derived_changed && event == SignalFactory::Modified)
    event = SignalFactory::AllReplaced;

  if (event == SignalFactory::Added || event == SignalFactory::Removed ||
      event == SignalFactory::AllReplaced)
    _view->cancel_trace_drag_interaction();

  SignalFactory::update_signals(_own_signals, _view->data_source(),
                                _view->data_source(), event);

  // Dispatch to appropriate layout method based on event type.
  switch (event) {
  case SignalFactory::Added:
    // New signals added, layout needs adjustment
    signals_added_layout();
    break;
  case SignalFactory::Removed:
    signals_removed_layout();
    break;
  case SignalFactory::Modified:
    // Only property changes, no layout needed
    signals_modified_refresh();
    break;
  case SignalFactory::AllReplaced:
    // Full rebuild, need full layout
    signals_changed(nullptr);
    // 修复（问题：打开文件/设备切换后原 tab 波形被清空）：
    // AllReplaced 会重建所有 view::Signal，其 _data_source 被重置为
    // SigSession（指向可能已被 set_device 清空的 view_data）。
    // 若当前 tab 的文档仍持有历史数据（zero-copy shared_ptr 共享），
    // 且当前不在实时采集，则重新绑定文档快照，避免波形消失。
    // （自洽重放：重放 ViewDataSync 已存指针，非独立绑定决策。）
    if (_view->session_ptr() && !_view->session_ptr()->is_working() &&
        _view->data_sync_delegate()->document_ptr() &&
        _view->data_sync_delegate()->document_ptr()->has_data()) {
      _view->set_data_document(_view->data_sync_delegate()->document_ptr());
    }
    break;
  }

  // Sync ProtocolDock layers with the View's DecodeTrace list when the
  // derived-trace (decoder/spectrum) set changed.
  //
  // Why this is needed: MCP/API paths (SessionService::add_decoder,
  // clear_all_decoders) call SigSession::rebuild_decoder_pannel() at a moment
  // when the View's _own_decode_traces has NOT been synced yet — the async
  // SignalsChanged event that drives sync_derived_traces() is still queued,
  // so _derived_traces_dirty is false and sync_derived_traces() bails out
  // early. rebuild_protocol_layers() therefore sees the STALE DecodeTrace
  // list and keeps ProtocolItemLayers whose Core DecoderStack was already
  // removed. By the time this method returns, the layout helpers above have
  // synced _own_decode_traces (via mark_derived_traces_dirty + the trace
  // accessors inside compute_signal_groups / classify_traces), so rebuilding
  // the dock here always reflects the current Core state and removes stale
  // layers (and adds newly-synced ones).
  //
  // rebuild_decoder_pannel() only broadcasts SignalsChanged asynchronously
  // (no synchronous re-entry), and the throttle timer coalesces it, so this
  // cannot cause infinite recursion.
  if (derived_changed && _view->session_ptr())
    _view->session_ptr()->rebuild_decoder_pannel_layers_only();
}

void ViewSignalSync::signals_added_layout() {
  // Layout recalculation is O(N) but relatively cheap compared to object
  // recreation. SignalFactory::update_signals(Added) already added the new
  // Signal objects without recreating existing ones.
  signals_changed(nullptr);
}

void ViewSignalSync::signals_removed_layout() {
  // Layout recalculation is O(N) but relatively cheap compared to object
  // recreation. SignalFactory::update_signals(Removed) already removed the
  // Signal objects without recreating existing ones.
  signals_changed(nullptr);
}

void ViewSignalSync::signals_modified_refresh() {
  // Only property changes, no layout changes needed.
  // Just repaint the signals without calling signals_changed(nullptr).
  // A1 fix: mark derived traces (Math/Spectrum/Lissajous/Decode) dirty so
  // sync_derived_traces() recreates them on the next paint cycle. Without this,
  // enabling Math/Spectrum/Lissajous via their option dialogs does not show the
  // trace until the user switches tabs (which triggers sync_derived_traces).
  _view->mark_derived_traces_dirty();

  // Rebuild _signal_groups before any paint. When a decoder is removed via
  // remove_decoder() or clear_all_decoders(), the DecodeTrace is deleted
  // directly (not through sync_derived_traces()), and on_signals_changed()
  // returns Modified (DecoderStacks aren't in _signal_models). Without this
  // rebuild, _signal_groups retains dangling Trace* pointers, causing SIGSEGV
  // in Header::paintEvent. compute_signal_groups() calls get_traces() which
  // calls sync_derived_traces() first (safe: _derived_traces_dirty was just
  // set above, so it runs once, then the flag is cleared).
  compute_signal_groups();

  _view->viewport_update();
  _view->header_updated();
}

// =============================================================================
// Phase J additional: static QColor definitions + refreshSignalColors
// (moved from view.cpp to reduce line count). These are View static member
// definitions — C++ allows them in any .cpp file.
// =============================================================================

// NOLINTBEGIN(bugprone-throwing-static-initialization)
// These QColor static members call AppConfig::Instance() during static
// initialization. If AppConfig is not yet initialized, the fallback
// QColor values are used. This is acceptable — the colors are refreshed
// later by update_theme_colors().
QColor View::Red = AppConfig::Instance().GetThemeColor("@signal-red").isValid()
                       ? AppConfig::Instance().GetThemeColor("@signal-red")
                       : QColor(213, 15, 37, 255);
QColor View::Orange =
    AppConfig::Instance().GetThemeColor("@signal-orange").isValid()
        ? AppConfig::Instance().GetThemeColor("@signal-orange")
        : QColor(238, 178, 17, 255);
QColor View::Blue =
    AppConfig::Instance().GetThemeColor("@signal-blue").isValid()
        ? AppConfig::Instance().GetThemeColor("@signal-blue")
        : QColor(17, 133, 209, 255);
QColor View::Green =
    AppConfig::Instance().GetThemeColor("@signal-green").isValid()
        ? AppConfig::Instance().GetThemeColor("@signal-green")
        : QColor(0, 153, 37, 255);
QColor View::Purple =
    AppConfig::Instance().GetThemeColor("@signal-purple").isValid()
        ? AppConfig::Instance().GetThemeColor("@signal-purple")
        : QColor(109, 50, 156, 255);
QColor View::LightBlue =
    AppConfig::Instance().GetThemeColor("@signal-light-blue").isValid()
        ? AppConfig::Instance().GetThemeColor("@signal-light-blue")
        : QColor(17, 133, 209, 200);
QColor View::LightRed =
    AppConfig::Instance().GetThemeColor("@signal-light-red").isValid()
        ? AppConfig::Instance().GetThemeColor("@signal-light-red")
// NOLINTEND(bugprone-throwing-static-initialization)
        : QColor(213, 15, 37, 200);

void View::refreshSignalColors() {
  Red = AppConfig::Instance().GetThemeColor("@signal-red").isValid()
            ? AppConfig::Instance().GetThemeColor("@signal-red")
            : QColor(213, 15, 37, 255);
  Orange = AppConfig::Instance().GetThemeColor("@signal-orange").isValid()
               ? AppConfig::Instance().GetThemeColor("@signal-orange")
               : QColor(238, 178, 17, 255);
  Blue = AppConfig::Instance().GetThemeColor("@signal-blue").isValid()
             ? AppConfig::Instance().GetThemeColor("@signal-blue")
             : QColor(17, 133, 209, 255);
  Green = AppConfig::Instance().GetThemeColor("@signal-green").isValid()
              ? AppConfig::Instance().GetThemeColor("@signal-green")
              : QColor(0, 153, 37, 255);
  Purple = AppConfig::Instance().GetThemeColor("@signal-purple").isValid()
               ? AppConfig::Instance().GetThemeColor("@signal-purple")
               : QColor(109, 50, 156, 255);
  LightBlue =
      AppConfig::Instance().GetThemeColor("@signal-light-blue").isValid()
          ? AppConfig::Instance().GetThemeColor("@signal-light-blue")
          : QColor(17, 133, 209, 200);
  LightRed = AppConfig::Instance().GetThemeColor("@signal-light-red").isValid()
                 ? AppConfig::Instance().GetThemeColor("@signal-light-red")
                 : QColor(213, 15, 37, 200);
}

// =============================================================================
// Phase J additional: trace access / layout / theme methods
// =============================================================================

void ViewSignalSync::get_traces(int type, std::vector<Trace *> &traces) {
  assert(_view->session_ptr());

  auto &sigs = _own_signals;
  auto &decode_sigs = _view->get_own_decode_traces();
  auto &spectrums = _view->get_own_spectrum_traces();

  for (auto &t : sigs) {
    if (type == ALL_VIEW || _view->trace_view_map()[t->get_type()] == type)
      traces.push_back(t.get());
  }
for (auto &t : decode_sigs) {
if (type == ALL_VIEW || _view->trace_view_map()[t->get_type()] == type)
traces.push_back(t.get());
}
for (auto &t : spectrums) {
if (type == ALL_VIEW || _view->trace_view_map()[t->get_type()] == type)
traces.push_back(t.get());
}

  auto lissajous = _view->get_own_lissajous_trace();
  if (lissajous && lissajous->enabled() &&
      (type == ALL_VIEW ||
       _view->trace_view_map()[lissajous->get_type()] == type)) {
    traces.push_back(lissajous);
  }

  auto math = _view->get_own_math_trace();
  if (math && math->enabled() &&
      (type == ALL_VIEW || _view->trace_view_map()[math->get_type()] == type)) {
    traces.push_back(math);
  }

  sort(traces.begin(), traces.end(), compare_trace_v_offsets);
}

bool ViewSignalSync::compare_trace_v_offsets(const Trace *a, const Trace *b) {
  assert(a);
  assert(b);

  Trace *a1 = const_cast<Trace *>(a);
  Trace *b1 = const_cast<Trace *>(b);
  int v1 = 0;
  int v2 = 0;

  if (a1->get_type() != b1->get_type()) {
    v1 = a1->get_type();
    v2 = b1->get_type();
  } else if (a1->get_type() == SR_CHANNEL_DSO ||
             a1->get_type() == SR_CHANNEL_ANALOG) {
    v1 = a1->get_index();
    v2 = b1->get_index();
  } else {
    v1 = a1->get_v_offset();
    v2 = b1->get_v_offset();
  }
  return v1 < v2;
}

bool ViewSignalSync::compare_trace_view_index(const Trace *a, const Trace *b) {
  assert(a);
  assert(b);

  Trace *a1 = const_cast<Trace *>(a);
  Trace *b1 = const_cast<Trace *>(b);
  return a1->get_view_index() < b1->get_view_index();
}

bool ViewSignalSync::compare_trace_y(const Trace *a, const Trace *b) {
  assert(a);
  assert(b);

  Trace *a1 = const_cast<Trace *>(a);
  Trace *b1 = const_cast<Trace *>(b);
  return a1->get_v_offset() < b1->get_v_offset();
}

// Group-aware drag transaction. The press-time snapshot is immutable and
// carries canonical order, real heights and group membership. Every preview
// frame is derived from it, and release commits the exact preview order.
bool ViewSignalSync::begin_trace_drag(Trace *dragged) {
  cancel_trace_drag();
  if (!dragged || !_view->is_logic_rendering_mode() ||
      (dragged->get_type() != SR_CHANNEL_LOGIC &&
       dragged->get_type() != SR_CHANNEL_DECODER))
    return false;

  std::vector<Trace *> traces;
  _view->get_traces(TIME_VIEW, traces);
  std::stable_sort(traces.begin(), traces.end(), [](Trace *a, Trace *b) {
    if (a->get_view_index() != b->get_view_index())
      return a->get_view_index() < b->get_view_index();
    if (a->get_v_offset() != b->get_v_offset())
      return a->get_v_offset() < b->get_v_offset();
    if (a->get_type() != b->get_type())
      return a->get_type() < b->get_type();
    return a->get_index() < b->get_index();
  });

  if (std::find(traces.begin(), traces.end(), dragged) == traces.end() ||
      dragged->get_v_offset() == INT_MAX)
    return false;

  // 所有行都是独立可拖块：解码行不再与绑定通道组成硬块，可脱离绑定通道
  // 单独排序、拖到任意位置（group_id 仍用于布局间距/分组卡片）。
  std::map<Trace *, int> layout_group_ids;
  for (const auto &group : _signal_groups) {
    for (auto *trace : group.traces)
      layout_group_ids[trace] = group.group_id;
  }

  int content_top = INT_MAX;
  bool dragged_visible = false;
  _drag_snapshot.rows.reserve(traces.size());
  for (auto *trace : traces) {
    make_way::DragRow<Trace *> row;
    row.item = trace;
    row.center = trace->get_v_offset();
    row.height = trace->get_totalHeight();
    const auto layout_group_it = layout_group_ids.find(trace);
    row.group_id = layout_group_it != layout_group_ids.end()
                       ? layout_group_it->second
                       : -1;
    row.visible = trace->rows_size() != 0 &&
                  (trace->as_dso() ||
                   (trace->visible() && trace->enabled())) &&
                  row.center != INT_MAX && row.height > 0;
    if (row.visible) {
      // 顶边 = 中心 - ceil(h/2)，与生产布局 qRound(x.5) 同口径；整数除法
      // 在奇数高度上会让 content_top 偏 1px，经产出循环传导给整列目标。
      content_top = std::min(content_top, row.center - (row.height + 1) / 2);
      if (trace == dragged)
        dragged_visible = true;
    }
    _drag_snapshot.rows.push_back(row);
  }

  if (!dragged_visible) {
    cancel_trace_drag();
    return false;
  }

  _drag_snapshot.dragged = dragged;
  _drag_snapshot.dragged_start_center = dragged->get_v_offset();
  _drag_snapshot.content_top = content_top == INT_MAX ? 0 : content_top;
  _drag_snapshot.margin = View::SignalMargin;
  _drag_snapshot.group_gap = View::GroupSpacing;

  _drag_preview_order.clear();
  for (const auto &row : _drag_snapshot.rows)
    _drag_preview_order.push_back(row.item);
  return _drag_snapshot.valid();
}

bool ViewSignalSync::animate_make_way_for_drag(Trace *dragged) {
  if (!_drag_snapshot.valid() || dragged != _drag_snapshot.dragged)
    return false;

  const auto layout =
      make_way::layout_snapshot(_drag_snapshot, dragged->get_v_offset());
  if (layout.order.empty())
    return false;

  _drag_preview_order = layout.order;

  bool changed = false;
  for (const auto &entry : layout.targets) {
    Trace *trace = entry.first;
    const int target = entry.second;
    if (!trace || target < 0 || trace->get_v_offset() == target)
      continue;
    trace->set_v_offset_no_visual_sync(target);
    changed = true;
  }

  if (changed) {
    for (const auto &entry : layout.targets)
      if (entry.first)
        entry.first->animate_to_layout_v_offset();
  }
  return changed;
}

bool ViewSignalSync::commit_trace_drag_order() {
  if (!_drag_snapshot.valid() || _drag_preview_order.empty())
    return false;

  std::vector<Trace *> all_traces;
  _view->get_traces(ALL_VIEW, all_traces);
  std::stable_sort(all_traces.begin(), all_traces.end(),
                   [](Trace *a, Trace *b) {
                     if (a->get_view_index() != b->get_view_index())
                       return a->get_view_index() < b->get_view_index();
                     if (a->get_v_offset() != b->get_v_offset())
                       return a->get_v_offset() < b->get_v_offset();
                     if (a->get_type() != b->get_type())
                       return a->get_type() < b->get_type();
                     return a->get_index() < b->get_index();
                   });

  std::set<Trace *> drag_domain;
  for (const auto &row : _drag_snapshot.rows)
    drag_domain.insert(row.item);

  std::size_t preview_index = 0;
  for (auto &trace : all_traces) {
    if (drag_domain.find(trace) == drag_domain.end())
      continue;
    if (preview_index >= _drag_preview_order.size()) {
      cancel_trace_drag();
      return false;
    }
    trace = _drag_preview_order[preview_index++];
  }
  if (preview_index != _drag_preview_order.size()) {
    cancel_trace_drag();
    return false;
  }

  // 提交顺序事务：先写入 Core 布局模型（唯一权威），再把同一顺序镜像到 Trace。
  std::vector<SignalOrderEntry> explicit_entries;
  explicit_entries.reserve(all_traces.size());
  for (std::size_t i = 0; i < all_traces.size(); ++i) {
    Trace *trace = all_traces[i];
    SignalOrderEntry e;
    e.kind = signal_kind_of(trace);
    e.channel_index = (e.kind == SignalKind::Decoder)
                          ? decoder_ordinal_of(_view, trace)
                          : trace->get_index();
    e.view_index = static_cast<int>(i);
    e.id = i;
    explicit_entries.push_back(std::move(e));
  }
  if (auto *doc = document_of(_view))
    doc->layout_model().apply_explicit_order(explicit_entries);

  for (std::size_t i = 0; i < all_traces.size(); ++i) {
    Trace *trace = all_traces[i];
    trace->set_view_index(static_cast<int>(i));
  }

  cancel_trace_drag();
  return true;
}

void ViewSignalSync::cancel_trace_drag() {
  _drag_snapshot = make_way::DragSnapshot<Trace *>();
  _drag_preview_order.clear();
}

void ViewSignalSync::normalize_layout() {
  int v_min = INT_MAX;
  std::vector<Trace *> traces;
  _view->get_traces(ALL_VIEW, traces);

  for (auto t : traces) {
    v_min = min(t->get_v_offset(), v_min);
  }

  const int delta = -min(v_min, 0);

  for (auto t : traces) {
    t->set_v_offset(t->get_v_offset() + delta);
  }

  // Compensate the vertical scroll offset for the layout shift so the
  // viewport stays at the same visual position. When traces are shifted
  // down by delta pixels, the scroll offset must increase by delta to
  // keep the same content visible. Previously this unconditionally reset
  // _vOffset to 0, causing the scrollbar to jump to the top on every
  // signals_changed() call — including during waveform height dragging.
  // The final scrollbar position is clamped to the valid range by
  // update_scroll() which is called shortly after via header_updated().
  _view->layout_delegate()->set_vOffset(max(0, _view->layout_delegate()->vOffset() + delta));
  _view->verticalScrollBar()->setSliderPosition(_view->layout_delegate()->vOffset());
  _view->v_scroll_value_changed(_view->layout_delegate()->vOffset());
}

void ViewSignalSync::zoom_vertical(double steps) {
  int step = 10;
  int oldHeight = _view->layout_delegate()->signalHeightScale();
  if (steps > 0)
    _view->layout_delegate()->set_signalHeightScale(_view->layout_delegate()->signalHeightScale() + step);
  else
    _view->layout_delegate()->set_signalHeightScale(_view->layout_delegate()->signalHeightScale() - step);
  _view->layout_delegate()->set_signalHeightScale(max(View::MinSignalHeight,
          min(_view->layout_delegate()->signalHeightScale(), View::MaxSignalHeight)));

  // 全局缩放只作用于"跟随全局高度"的通道（own_height <= 0）。显式设过高度的
  // 通道（拖分隔条 / 右键设置通道高度）保持不动 —— 旧实现在这里按比例改写所有
  // own_height > 0 的通道，造成两个问题：
  //   1) 用户没动它、缩放却改了它，per-channel 设置被静默覆盖；
  //   2) 被改写的值顺带持久化进 .pxc，退出后这些通道高度与用户的认知不一致。
  // 需要单独调整某通道高度时用分隔条或右键菜单，两条语义不再互相污染。
  const bool heightScaleChanged =
      (_view->layout_delegate()->signalHeightScale() != oldHeight);

  if (heightScaleChanged) {
    // 记为应用级偏好：高度是"视图密度"偏好，独立于设备 profile 持久化。
    // 这样即便某次启动路径没有加载 .pxc（例如 TabSwitch），高度依然能恢复。
    auto &app = AppConfig::Instance();
    app.appOptions.logicChannelHeightScale =
        _view->layout_delegate()->signalHeightScale();
    app.SaveApp();  // 2s 防抖；退出时 aboutToQuit → flushPendingSaves

    _view->signals_changed(nullptr);
    _view->update_scroll();
    _view->viewport_update();
  }
}

int ViewSignalSync::headerWidth() {
  if (_view->header_collapsed()) {
    int w = Trace::SquareWidth + 2 * Trace::Margin + 10;
    _view->set_viewport_margins(w, _view->rulerHeight(), 0, 0);
    return w;
  }

  int headerWidth = _view->header_widget()->get_nameEditWidth();

  std::vector<Trace *> traces;
  _view->get_traces(ALL_VIEW, traces);

  if (!traces.empty()) {
    for (auto t : traces) {
      int w = t->get_name_width() + t->get_leftWidth() + t->get_rightWidth();
      headerWidth = max(w, headerWidth);
    }
  }

  _view->set_viewport_margins(headerWidth, _view->rulerHeight(), 0, 0);

  return headerWidth;
}

void ViewSignalSync::UpdateTheme() {
  View::refreshSignalColors();

  // LogicSignal 的 _colour 没有像 AnalogSignal/DsoSignal 那样的 paint_mid
  // 每帧刷新机制。配置加载(尤其是旧配置 color=#000000)会覆盖构造函数
  // 的主题色,且主题切换不会重新刷新,导致改主题不染色。这里在主题切换
  // 时重新应用 @logic-channel-N 主题色,与 AnalogSignal/DsoSignal 对齐。
  std::vector<Trace *> traces;
  _view->get_traces(ALL_VIEW, traces);
for (Trace *t : traces) {
auto *logicSig = t->as_logic();
if (!logicSig || logicSig->get_index_list().empty())
      continue;
    int idx = *logicSig->get_index_list().begin() % 8;
    QColor themeColor =
        AppConfig::Instance().GetThemeColor(QString("@logic-channel-%1").arg(idx));
    if (!themeColor.isValid())
      themeColor = Trace::PROBE_COLORS[idx];
    logicSig->set_colour(themeColor);
  }

  // 主题「通道高度」= 新通道的默认高度。这里只把它当"默认值"喂给布局状态：
  // apply_default_signal_height_scale 在 pxc 已恢复、或用户手动缩放
  // (Ctrl+滚轮) 过高度时不生效 —— 换主题不得改写用户已确定的视图密度。
  //
  // 旧实现在这里无条件遍历所有 Logic/Group 通道 set_totalHeight/set_own_height
  // (h)，把用户按通道设置的高度整片刷成主题值，且让这些本不该持久化的值被
  // 顺带写进 .pxc —— 这是"改过的高度莫名丢失/回退"的一个来源，已移除。
  // 已有通道的高度只由两处决定：per-channel own_height、以及 pxc 恢复的
  // 全局 signalHeightScale。
  const int h = AppConfig::Instance().logic_channel_default_height();
  const int oldHeightScale = _view->layout_delegate()->signalHeightScale();
  _view->layout_delegate()->apply_default_signal_height_scale(h);
  if (_view->layout_delegate()->signalHeightScale() != oldHeightScale)
    _view->update_all_trace_postion();

  _view->viewport_update();
}

QColor ViewSignalSync::get_group_card_color() {
  QColor c = AppConfig::Instance().GetThemeColor("@group-card-bg");
  if (c.isValid())
    return c;
  AppConfig &app = AppConfig::Instance();
  if (app.IsDarkStyle())
    return QColor(0x1a, 0x1a, 0x1a);
  else
    return QColor(0xfa, 0xfa, 0xfa);
}

bool ViewSignalSync::is_colored_card_mode() {
  QString val = AppConfig::Instance().GetThemeTokenValue("@group-card-colored");
  return val == "true";
}

QColor ViewSignalSync::get_group_card_color(int group_index) {
  if (is_colored_card_mode()) {
    const auto &groups = _view->get_signal_groups();
    if (group_index >= 0 && group_index < static_cast<int>(groups.size())) {
      const auto &group = groups[group_index];
      if (!group.traces.empty()) {
        auto *trace = group.traces[0];
        return get_trace_card_color(trace);
      }
    }
  }
  return get_group_card_color();
}

QColor ViewSignalSync::get_trace_card_color(Trace *trace) {
  if (is_colored_card_mode() && trace) {
    auto index_list = trace->get_index_list();
    if (!index_list.empty()) {
      int idx = *index_list.begin() % 8;
      QString token = QString("@logic-channel-%1").arg(idx);
      QColor signalColor = AppConfig::Instance().GetThemeColor(token);
      if (!signalColor.isValid())
        signalColor = Trace::PROBE_COLORS[idx];
      QColor bgColor = signalColor;
      bgColor.setAlpha(8 * 255 / 100);
      return bgColor;
    }
  }
  return get_group_card_color();
}

} // namespace view
} // namespace pv
