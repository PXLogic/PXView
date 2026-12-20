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

#include <algorithm>
#include <cassert>
#include <stdexcept>
#include <shared_mutex>
#include <chrono>
#include <format>

#include "pv/base/pxvdef.h"
#include "pv/base/log.h"
#include "pv/base/perf.h"
#include "pv/base/perf_investigate.h"  // record_decode_thread_heap (probe, gated)
#include "pv/config/appconfig.h"
#include "pv/data/isession_host.h"
#include "pv/data/decode/annotation.h"
#include "pv/data/decode/decoder.h"
#include "pv/data/decode/rowdata.h"
#include "pv/data/stack/decoderstack.h"

#include "pv/data/snapshot/logicsnapshot.h"
#include "pv/data/document/sessiondocument.h"
#include "pv/data/model/signalmodel.h"
#include <ds_types.h>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <limits>

using namespace pv::data::decode;
using namespace std;

namespace {
// Static error message constants for decode worker thread.
// These avoid accessing LangResource (which may trigger page loading)
// from non-main threads. C++11 magic statics guarantee thread-safe
// initialization on first access.
const std::string s_kRequiredChannelsMissing =
    "One or more required channels have not been specified";
const std::string s_kChannelsNotEnabled =
    "At least one of selected channels are not enabled.";
const std::string s_kCreateDecoderInstanceFailed =
    "Failed to create decoder instance";
}  // namespace

namespace pv {
namespace data {

const double DecoderStack::DecodeMargin = 1.0;
const double DecoderStack::DecodeThreshold = 0.2;
const int64_t DecoderStack::DecodeChunkLength = 4 * 1024;
const unsigned int DecoderStack::DecodeNotifyPeriod = 1024;

DecoderStack::DecoderStack(pv::data::ISessionHost *host,
                           const srd_decoder *const dec,
                           DecoderStatus *decoder_status)
    : _host(host) {
  if (!host) {
    pxv_warn("%s", "DecoderStack::DecoderStack: host is nullptr");
    throw std::invalid_argument("DecoderStack: host is nullptr");
  }
  if (!dec) {
    pxv_warn("%s", "DecoderStack::DecoderStack: dec is nullptr");
    throw std::invalid_argument("DecoderStack: dec is nullptr");
  }
  if (!decoder_status) {
    pxv_warn("%s", "DecoderStack::DecoderStack: decoder_status is nullptr");
    throw std::invalid_argument("DecoderStack: decoder_status is nullptr");
  }
  assert(host);
  assert(dec);
  assert(decoder_status);

  _sample_count.store(0);
  _decode_state.store(decode_state::Stopped);
  _options_changed = false;
  _no_memory = false;
  _mark_index = -1;
  _decoder_status.reset(decoder_status);
  _stask_stauts = nullptr;
  _is_capture_end = true;
  _snapshot.reset();
  _progress.store(0);
  _is_decoding.store(false);
  _result_count.store(0);
  _owner_document = nullptr;

  _stack.push_back(std::make_unique<decode::Decoder>(dec));

  // Plan A: one dedicated heap per stack for annotation storage (deque +
  // frozen snapshot segments), so decode threads don't contend with the GUI
  // thread on the shared process heap (the ~1s heap-lock convoy).
  _annotation_heap = decode::make_annotation_heap();

  build_row();
  // Publish the initial (empty) snapshot so the render path and main-thread
  // readers never see a null _published before the first decode cycle.
  publish_snapshot();
}

DecoderStack::~DecoderStack() {
  // P0-F8: stop any in-flight decode work and take the exclusive rows lock
  // before tearing down rows / the annotation heap. Emplace callbacks hold
  // shared_ptr<RowData> copies so a detached row survives the clear; this
  // lock prevents the destructor from racing with publish_snapshot() /
  // build_row() while the maps are still being walked.
  stop_decode_work();
  {
    std::unique_lock<std::shared_mutex> lk(_rows_mutex);
    for (auto &kv : _rows) {
      if (kv.second)
        kv.second->clear();
    }
    _rows.clear();
    _rows_gshow.clear();
    _rows_lshow.clear();
    _class_rows.clear();
  }
  _stack.clear();
  _annotation_heap.reset();
}

// P0-A: Centralised error-message setter.  All _error_message assignments
// MUST go through this helper so that the error_message_changed signal is
// reliably emitted (via event_bus_post for thread safety).
void DecoderStack::set_error_message(const QString &msg) {
  // P3-F1: dedup — only emit error_message_changed when the message actually
  // changed. Decode-start failures (e.g. "required channels not enabled") can
  // fire this helper repeatedly per chunk/task; without dedup each identical
  // error spawned an event_bus_post + a full viewport_update() + a pxv_err
  // log write on the main thread (measured ~267/s during the decode-start
  // burst, 96 of 126 viewport_update calls came from that path).
  {
    std::lock_guard<std::mutex> lk(_state_mutex);
    if (_error_message == msg)
      return;
    _error_message = msg;
  }
  auto self = shared_from_this();
  _host->event_bus_post([self, msg]() {
    emit self->error_message_changed(msg);
  });
}

void DecoderStack::add_sub_decoder(std::unique_ptr<decode::Decoder> decoder) {
  if (!decoder) {
    pxv_warn("%s", "DecoderStack::add_sub_decoder: decoder is nullptr");
    return;
  }
  _stack.push_back(std::move(decoder));
  build_row();
  _options_changed = true;
  // Scheme A: rows may have changed; republish so the render path sees the
  // new row set even outside a decode run.
  publish_snapshot();
}

void DecoderStack::remove_sub_decoder(Decoder *decoder) {
  auto iter = _stack.begin();
  for (unsigned int i = 0; i < _stack.size(); i++, iter++)
    if (iter->get() == decoder)
      break;

  if (iter != _stack.end()) {
    _stack.erase(iter);
  }

  build_row();
  _options_changed = true;
  // Scheme A: republish so the render path sees the reduced row set.
  publish_snapshot();
}

void DecoderStack::build_row() {
  // P1-4 fix: use _rows_mutex (unique lock) instead of _output_mutex
  std::unique_lock<std::shared_mutex> lock(_rows_mutex);

  for (auto &kv : _rows) {
    if (kv.second)
      kv.second->clear();
  }
  _rows.clear();

  for (auto &up : _stack) {
    auto dec = up.get();
    const srd_decoder *const decc = dec->decoder();
    assert(dec->decoder());

    dec->reset_start();

    // TDM Fast text-output state detection
    const bool is_tdm_fast =
        decc->id && std::strcmp(decc->id, "tdm_audio_fast") == 0;
    const char *tdm_output_mode = "waveform";
    if (is_tdm_fast) {
      const auto &opts = dec->options();
      auto out = opts.find("output");
      if (out != opts.end() && out->second &&
          g_variant_is_of_type(out->second, G_VARIANT_TYPE_STRING))
        tdm_output_mode = g_variant_get_string(out->second, nullptr);
    }
    const bool tdm_text_output =
        is_tdm_fast && tdm_output_mode &&
        std::strcmp(tdm_output_mode, "waveform") != 0;

    if (!decc->annotation_rows) {
      const Row row(decc);
      _rows[row] =
          std::make_shared<decode::RowData>(_annotation_heap);
      std::map<const decode::Row, bool>::const_iterator iter =
          _rows_gshow.find(row);
      if (iter == _rows_gshow.end()) {
        _rows_gshow[row] = is_tdm_fast ? tdm_text_output : true;
        if (row.title().contains("bit", Qt::CaseInsensitive) ||
            row.title().contains("warning", Qt::CaseInsensitive)) {
          _rows_lshow[row] = false;
        } else {
          _rows_lshow[row] = true;
        }
      }
    }

    int order = 0;
    for (const GSList *l = decc->annotation_rows; l; l = l->next) {
      const srd_decoder_annotation_row *const ann_row =
          reinterpret_cast<srd_decoder_annotation_row*>(l->data);
      if (!ann_row) {
        pxv_warn("%s", "DecoderStack::build_row: ann_row is nullptr, skipping");
        continue;
      }
      assert(ann_row);

      const Row row(decc, ann_row, order);

      _rows[row] =
          std::make_shared<decode::RowData>(_annotation_heap);
      std::map<const decode::Row, bool>::const_iterator iter =
          _rows_gshow.find(row);
      if (iter == _rows_gshow.end()) {
        _rows_gshow[row] = is_tdm_fast ? tdm_text_output : true;
        if (row.title().contains("bit", Qt::CaseInsensitive) ||
            row.title().contains("warning", Qt::CaseInsensitive)) {
          _rows_lshow[row] = false;
        } else {
          _rows_lshow[row] = true;
        }
      }

      for (const GSList *ll = ann_row->ann_classes; ll; ll = ll->next) {
        _class_rows[make_pair(decc, GPOINTER_TO_INT(ll->data))] = Row(row);
      }

      order++;
    }

    // TDM Fast: sync hidden output option with the effective state.
    if (is_tdm_fast) {
      bool any_row_enabled = false;
      for (const auto &entry : _rows_gshow) {
        if (entry.first.decoder() == decc && entry.second) {
          any_row_enabled = true;
          break;
        }
      }
      const bool emit_text = dec->shown() && any_row_enabled;
      dec->set_option("output",
                      g_variant_new_string(emit_text ? "both" : "waveform"));
    }
  }
}

void DecoderStack::get_annotation_subset(
    std::vector<const pv::data::decode::Annotation *> &dest, const Row &row,
    uint64_t start_sample, uint64_t end_sample) {
  // NOTE: this API returns pointers into the row's deque, so it must read the
  // live RowData (whose lifetime is owned by _rows) rather than a published
  // snapshot, whose lifetime ends when this function returns. It is used only
  // on explicit user actions (waveform copy / protocol export), not on the
  // per-frame render path, so the shared lock here is acceptable.
  std::shared_lock<std::shared_mutex> lock(_rows_mutex);
  auto iter = _rows.find(row);
  if (iter != _rows.end())
    (*iter).second->get_annotation_subset(dest, start_sample, end_sample);
}

uint64_t DecoderStack::get_annotation_index(const Row &row,
                                            uint64_t start_sample) {
  const auto snap = published_snapshot();
  if (snap) {
    auto it = snap->find(row);
    if (it != snap->end() && it->second.data)
      return it->second.data->get_annotation_index(start_sample);
    return 0;
  }
  std::shared_lock<std::shared_mutex> lock(_rows_mutex);
  uint64_t index = 0;
  auto iter = _rows.find(row);
  if (iter != _rows.end())
    index = (*iter).second->get_annotation_index(start_sample);

  return index;
}

std::pair<size_t, size_t> DecoderStack::get_visible_range(
    const Row &row, uint64_t start_sample, uint64_t end_sample) {
  const auto snap = published_snapshot();
  if (snap) {
    auto it = snap->find(row);
    if (it != snap->end() && it->second.data)
      return it->second.data->get_visible_range(start_sample, end_sample);
    return {0, 0};
  }
  std::shared_lock<std::shared_mutex> lock(_rows_mutex);
  std::pair<size_t, size_t> range{0, 0};
  auto iter = _rows.find(row);
  if (iter != _rows.end())
    range = (*iter).second->get_visible_range(start_sample, end_sample);

  return range;
}

uint64_t DecoderStack::get_max_annotation(const Row &row) {
  const auto snap = published_snapshot();
  if (snap) {
    auto it = snap->find(row);
    if (it != snap->end() && it->second.data)
      return it->second.data->get_max_annotation();
    return 0;
  }
  std::shared_lock<std::shared_mutex> lock(_rows_mutex);
  auto iter = _rows.find(row);
  if (iter != _rows.end())
    return (*iter).second->get_max_annotation();

  return 0;
}

uint64_t DecoderStack::get_min_annotation(const Row &row) {
  const auto snap = published_snapshot();
  if (snap) {
    auto it = snap->find(row);
    if (it != snap->end() && it->second.data)
      return it->second.data->get_min_annotation();
    return 0;
  }
  std::shared_lock<std::shared_mutex> lock(_rows_mutex);
  auto iter = _rows.find(row);
  if (iter != _rows.end())
    return (*iter).second->get_min_annotation();

  return 0;
}

std::map<const decode::Row, bool> DecoderStack::get_rows_gshow() {
  const auto snap = published_snapshot();
  if (snap) {
    std::map<const decode::Row, bool> rows_gshow;
    for (const auto &kv : *snap)
      rows_gshow[kv.first] = kv.second.gshow;
    return rows_gshow;
  }
  std::shared_lock<std::shared_mutex> lock(_rows_mutex);
  std::map<const decode::Row, bool> rows_gshow;
  for (std::map<const decode::Row, bool>::const_iterator i =
           _rows_gshow.begin();
       i != _rows_gshow.end(); i++) {
    rows_gshow[(*i).first] = (*i).second;
  }
  return rows_gshow;
}

std::map<const decode::Row, bool> DecoderStack::get_rows_lshow() {
  const auto snap = published_snapshot();
  if (snap) {
    std::map<const decode::Row, bool> rows_lshow;
    for (const auto &kv : *snap)
      rows_lshow[kv.first] = kv.second.lshow;
    return rows_lshow;
  }
  std::shared_lock<std::shared_mutex> lock(_rows_mutex);
  std::map<const decode::Row, bool> rows_lshow;
  for (std::map<const decode::Row, bool>::const_iterator i =
           _rows_lshow.begin();
       i != _rows_lshow.end(); i++) {
    rows_lshow[(*i).first] = (*i).second;
  }
  return rows_lshow;
}

void DecoderStack::set_rows_gshow(const decode::Row row, bool show) {
  {
    std::unique_lock<std::shared_mutex> lock(_rows_mutex);
    std::map<const decode::Row, bool>::const_iterator iter =
        _rows_gshow.find(row);
    if (iter != _rows_gshow.end()) {
      _rows_gshow[row] = show;
    }
  }
  // Scheme A: reflect the gshow toggle in the published snapshot so the
  // render path sees it even after decoding has stopped (no more publishes
  // from the decode thread). publish_snapshot takes _rows_mutex itself, so
  // release our lock first to avoid self-deadlock.
  publish_snapshot();
}

void DecoderStack::set_rows_lshow(const decode::Row row, bool show) {
  {
    std::unique_lock<std::shared_mutex> lock(_rows_mutex);
    std::map<const decode::Row, bool>::const_iterator iter =
        _rows_lshow.find(row);
    if (iter != _rows_lshow.end()) {
      _rows_lshow[row] = show;
    }
  }
  // Scheme A: lshow is captured into the published snapshot and used by
  // main-thread readers (list_annotation / list_row_title / ...), so any
  // change must be republished.
  publish_snapshot();
}

bool DecoderStack::has_annotations(const Row &row) {
  const auto snap = published_snapshot();
  if (snap) {
    auto it = snap->find(row);
    if (it != snap->end() && it->second.data)
      return !it->second.data->empty();
    return false;
  }
  std::shared_lock<std::shared_mutex> lock(_rows_mutex);
  auto iter = _rows.find(row);
  if (iter != _rows.end())
    if (0 == (*iter).second->get_max_sample())
      return false;
    else
      return true;
  else
    return false;
}

void DecoderStack::publish_snapshot() {
  // Build a new immutable snapshot from the current _rows/_rows_gshow.
  // Called by the decode thread at throttled notification points. Taking
  // the exclusive _rows_mutex here briefly blocks the decode thread's
  // emplace_annotation (which already holds it per-annotation), but it does
  // NOT block the GUI render path, which reads _published lock-free.
  std::unique_lock<std::shared_mutex> lock(_rows_mutex);

  auto snap = std::make_shared<SnapshotRows>();
  for (auto &kv : _rows) {
    const decode::Row &row = kv.first;
    auto gshow_it = _rows_gshow.find(row);
    auto lshow_it = _rows_lshow.find(row);
    SnapshotRow sr;
    sr.gshow = (gshow_it != _rows_gshow.end()) ? gshow_it->second : true;
    sr.lshow = (lshow_it != _rows_lshow.end()) ? lshow_it->second : true;
    // Incremental publish: only the annotations appended since the last
    // publish are copied into a new frozen segment; earlier segments are
    // reused via shared_ptr inside RowData::frozen_snapshot().
    sr.data = kv.second->frozen_snapshot();
    (*snap)[row] = std::move(sr);
  }

  // Atomic publish: the reader grabs this shared_ptr with a plain load.
  // We use release semantics so the snapshot contents are visible to the
  // GUI thread after it observes the pointer.
  _published.store(std::move(snap), std::memory_order_release);
  _snapshot_generation.fetch_add(1, std::memory_order_relaxed);
#ifdef PXV_PERF
  PXV_PERF_ADD(::pv::base::perf::MetricId::PublishCount, 1);
#endif
}

std::shared_ptr<const DecoderStack::SnapshotRows>
DecoderStack::published_snapshot() const {
  // Lock-free: atomic load of the immutable snapshot pointer.
  return _published.load(std::memory_order_acquire);
}

uint64_t DecoderStack::list_annotation_size() {
  const auto snap = published_snapshot();
  if (snap) {
    uint64_t max_annotation_size = 0;
    for (const auto &kv : *snap) {
      if (kv.second.lshow && kv.second.data)
        max_annotation_size =
            max(max_annotation_size, kv.second.data->get_annotation_size());
    }
    return max_annotation_size;
  }
  std::shared_lock<std::shared_mutex> lock(_rows_mutex);
  uint64_t max_annotation_size = 0;

  for (auto it = _rows.begin(); it != _rows.end(); it++) {
    auto iter = _rows_lshow.find((*it).first);
    if (iter != _rows_lshow.end() && (*iter).second) {
      max_annotation_size =
          max(max_annotation_size, (*it).second->get_annotation_size());
    }
  }

  return max_annotation_size;
}

uint64_t DecoderStack::list_annotation_size(uint16_t row_index) {
  const auto snap = published_snapshot();
  if (snap) {
    for (const auto &kv : *snap) {
      if (kv.second.lshow && kv.second.data)
        if (row_index-- == 0)
          return kv.second.data->get_annotation_size();
    }
    return 0;
  }
  std::shared_lock<std::shared_mutex> lock(_rows_mutex);
  for (auto i = _rows.begin(); i != _rows.end(); i++) {
    auto iter = _rows_lshow.find((*i).first);
    if (iter != _rows_lshow.end() && (*iter).second)
      if (row_index-- == 0) {
        return (*i).second->get_annotation_size();
      }
  }
  return 0;
}

bool DecoderStack::list_annotation(pv::data::decode::Annotation *ann,
                                   uint16_t row_index, uint64_t col_index) {
  const auto snap = published_snapshot();
  if (snap) {
    for (const auto &kv : *snap) {
      if (kv.second.lshow && kv.second.data) {
        if (row_index-- == 0)
          return kv.second.data->get_annotation(ann, col_index);
      }
    }
    return false;
  }
  std::shared_lock<std::shared_mutex> lock(_rows_mutex);
  for (auto i = _rows.begin(); i != _rows.end(); i++) {
    auto iter = _rows_lshow.find((*i).first);
    if (iter != _rows_lshow.end() && (*iter).second) {
      if (row_index-- == 0) {
        return (*i).second->get_annotation(ann, col_index);
      }
    }
  }

  return false;
}

bool DecoderStack::list_row_title(int row, QString &title) {
  const auto snap = published_snapshot();
  if (snap) {
    for (const auto &kv : *snap) {
      if (kv.second.lshow) {
        if (row-- == 0) {
          title = kv.first.title();
          return 1;
        }
      }
    }
    return 0;
  }
  std::shared_lock<std::shared_mutex> lock(_rows_mutex);
  for (auto i = _rows.begin(); i != _rows.end(); i++) {
    auto iter = _rows_lshow.find((*i).first);
    if (iter != _rows_lshow.end() && (*iter).second) {
      if (row-- == 0) {
        title = (*i).first.title();
        return 1;
      }
    }
  }
  return 0;
}

bool DecoderStack::list_row_description(int row, QString &desc) {
  const auto snap = published_snapshot();
  if (snap) {
    for (const auto &kv : *snap) {
      if (kv.second.lshow) {
        if (row-- == 0) {
          desc = kv.first.description();
          return 1;
        }
      }
    }
    return 0;
  }
  std::shared_lock<std::shared_mutex> lock(_rows_mutex);
  for (auto i = _rows.begin(); i != _rows.end(); i++) {
    auto iter = _rows_lshow.find((*i).first);
    if (iter != _rows_lshow.end() && (*iter).second) {
      if (row-- == 0) {
        desc = (*i).first.description();
        return 1;
      }
    }
  }
  return 0;
}

QString DecoderStack::auto_label() const {
  if (_stack.empty() || !_host)
    return QString();
  auto *dec = _stack.front().get();
  if (!dec || !dec->have_probes())
    return QString();
  int probe_idx = dec->first_probe_index();
  if (probe_idx < 0)
    return QString();
  // 同 do_decode_work()：标签名必须取自本栈所属文档的模型，否则非活动 tab 的
  // 解码行标签会套用当前活动 tab 的通道名（跨 tab 串名的展示面）。
  for (const auto &m : resolve_input_models()) {
    if (m && m->index() == probe_idx)
      return QString::fromStdString(m->name());
  }
  return QString();
}

std::vector<std::shared_ptr<data::SignalModel>>
DecoderStack::resolve_input_models() const {
  // 【必须读本栈所属文档的模型，不能读"当前活动文档"的模型】
  //
  // 此前 do_decode_work() 用 _host->get_signal_models()，而它解析到的是
  // **当前活动文档**的模型列表（SigSession::get_signal_models →
  // SessionStateContext::signal_models → active_document_models()）。
  // 多标签页下这是错的：DecodeTaskManager::start_all_decode_tasks() 会遍历
  // **所有文档**的解码栈并全部启动解码，于是当某个 tab 采集结束时，其它
  // tab 的栈也会被重跑一遍，而它们的输入通道却被解析成了**当前活动 tab**
  // 的模型——probe 的 index 只有 0..n-1 的局部含义、跨文档不可比，于是
  // "解码到了另一个 tab 的数据"（现象：切 tab 后 viewport 注解来自别的
  // 文件；dock 表格因用绝对时间戳而看似正常）。
  //
  // 正确口径 = 本栈真正所属的文档（set_owner_document 在 add_decoder 时
  // 已写入，见 sigsession.cpp），**仅当 owner 文档真的持有模型**（GUI 的
  // 文档都经 reload/init_signals 建过模型，恒非空）。owner 模型列表为空
  // 时回落宿主：headless/MCP 的解码器登记在专用 api 文档上
  // （DocumentRegistry::create_api_document 是裸 SessionDocument，没有
  // 模型也没有 reload），其输入通道只能按活动文档的模型解析——旧代码
  // 即此行为；若在空 owner 上也坚持"owner 为准"，api 文档的栈会解析到
  // 空列表、解码全空（CI test_26/23/24/31 的 0 注解回归即由此来）。
  data::SessionDocument *owner_doc = get_owner_document();
  if (owner_doc) {
    auto models = owner_doc->signal_models_snapshot();
    if (!models.empty())
      return models;
  }
  std::shared_lock<std::shared_mutex> lk(_host->signal_models_mutex());
  return _host->get_signal_models();
}

void DecoderStack::clear() { init(); }

void DecoderStack::init() {
  clear_analog_data();
  _sample_count.store(0);
set_error_message(QString());
_no_memory = false;
  _snapshot.reset();
  _result_count.store(0);
  _ann_dropped_stop.store(0);
  _ann_dropped_mem.store(0);
  _ann_dropped_row.store(0);

  {
    std::unique_lock<std::shared_mutex> lk(_rows_mutex);
    for (auto i = _rows.begin(); i != _rows.end(); i++) {
      (*i).second->clear();
    }
  }

  // Scheme A: publish an empty snapshot so the render path reads a
  // consistent (cleared) state after stop/restart of decoding.
  publish_snapshot();

  set_mark_index(-1);
}

void DecoderStack::stop_decode_work() {
  // P3-11 fix: use _status_mutex instead of atomic_load/store
  {
    std::lock_guard<std::mutex> lk(_status_mutex);
    if (_stask_stauts) {
      _stask_stauts->_bStop = true;
    }
  }
  _decode_state.store(decode_state::Stopped, std::memory_order_release);
  // P0-1 fix: wake up the decode thread if it's waiting on the condition variable
  notify_data_cond();
}

void DecoderStack::begin_decode_work() {
  if (_decode_state.load(std::memory_order_acquire) != decode_state::Stopped)
    return;
set_error_message("");
_decode_state.store(decode_state::Running, std::memory_order_release);
  do_decode_work();
  _decode_state.store(decode_state::Stopped, std::memory_order_release);
}

bool DecoderStack::check_required_probes() {
  for (auto &up : _stack) {
    auto dec = up.get();
    if (!dec->have_required_probes()) {
      return false;
    }
  }

  return true;
}

void DecoderStack::do_decode_work() {
  // P3-11 fix: use _status_mutex for thread-safe access to _stask_stauts
  {
    std::lock_guard<std::mutex> lk(_status_mutex);
    if (_stask_stauts) {
      _stask_stauts->_bStop = true;
    }
    auto new_status = std::make_shared<decode_task_status>();
    new_status->_bStop = false;
    // P0-2 fix: use shared_from_this() instead of raw 'this' pointer
    new_status->_decoder = shared_from_this();
    _stask_stauts = new_status;
  }
  _decoder_status->clear();

  if (!_options_changed) {
    return;
  }
  _options_changed = false;

  init();

  _snapshot.reset();

  pxv_detail("DecoderStack::do_decode_work: _stack size=%zu, checking required probes", _stack.size());

if (!check_required_probes()) {
set_error_message(QString::fromStdString(s_kRequiredChannelsMissing));
pxv_err("ERROR:%s", error_message().toStdString().c_str());
    for (auto &up : _stack) {
      auto dec = up.get();
      if (!dec->have_required_probes()) {
        pxv_err("ERROR:Decoder %p is missing required probes", dec);
      }
    }
    return;
  }

  // 【必须读本栈所属文档的模型，不能读"当前活动文档"的模型】——
  // 口径与理由见 resolve_input_models() 的声明注释。
  const std::vector<std::shared_ptr<data::SignalModel>> models_snapshot =
      resolve_input_models();

  pxv_detail("DecoderStack::do_decode_work: required probes OK, signal_models count=%zu",
           models_snapshot.size());

  for (auto &up : _stack) {
    auto dec = up.get();
    if (dec->have_probes()) {
      int probe_idx = dec->first_probe_index();
      pxv_detail("DecoderStack::do_decode_work: decoder %p has probes, first_probe_index=%d, checking %zu signal_models",
           dec, probe_idx, models_snapshot.size());

      for (auto m : models_snapshot) {
        bool index_match = (m->index() == probe_idx);
        bool type_match = (m->type() == SR_CHANNEL_LOGIC);
        bool snapshot_ok = (m->snapshot() != nullptr);

        pxv_detail("  model: index=%d, type=%d (Logic=%d), snapshot=%p, index_match=%d, type_match=%d, snapshot_ok=%d",
                 m->index(), static_cast<int>(m->type()), static_cast<int>(SR_CHANNEL_LOGIC),
                 m->snapshot().get(), index_match, type_match, snapshot_ok);

        if (index_match && type_match) {
          _snapshot = std::static_pointer_cast<pv::data::LogicSnapshot>(m->snapshot());
          pxv_detail("DecoderStack::do_decode_work: found matching model! _snapshot=%p", _snapshot.get());
          if (_snapshot != nullptr)
            break;
        }
      }
      if (_snapshot != nullptr)
        break;
    } else {
      pxv_detail("DecoderStack::do_decode_work: decoder %p has no probes, skipping", up.get());
    }
  }

if (_snapshot == nullptr) {
set_error_message(QString::fromStdString(s_kRequiredChannelsMissing));
pxv_err("ERROR:%s", error_message().toStdString().c_str());
    pxv_err("ERROR:Failed to find matching LogicSnapshot for any decoder probe");
    return;
  }

  if (_host->is_realtime_refresh() == false && _snapshot->empty()) {
    pxv_err("ERROR:Decode data is empty.");
    return;
  }

  _samplerate.store(_snapshot->samplerate(), std::memory_order_release);
  if (_samplerate.load(std::memory_order_acquire) == 0.0) {
    pxv_err("ERROR:Decode data got an invalid sample rate.");
    return;
  }

  // P1-b（零拷贝生命周期契约）：钉住本代 mmap 区域，直到本轮解码跑完。
  //
  // 解码线程把裸内部指针交给 libsigrokdecode（di->inbuf 指向 leaf block 数据），
  // 而采集线程可能在下一帧 first_payload 里重建 MmapAllocator（几何变更路径）
  // 或在 free_data() 里 reset 它。持有这份 shared_ptr 拷贝后，映射的引用计数
  // 保持 > 0，重建/reset 只递减本对象的计数而不会 munmap/UnmapViewOfFile ——
  // 裸指针在整轮解码期间始终有效。
  //
  // 这是"读者自保"，与 _snapshot 的持有同理；不再依赖 _iterator_count 的
  // 时序巧合（那个守卫只保护 leaf block 的释放，不保护映射本身）。
  _pinned_region = _snapshot->mmap_region();
  execute_decode_stack();
  _pinned_region.reset();
}

void DecoderStack::notify_data_ready() {
  // P0-1 fix: Wake up the decode thread which may be waiting in
  // decode_data() for new sample data to arrive.
  notify_data_cond();
}

void DecoderStack::decode_data(const uint64_t decode_start,
                               const uint64_t decode_end,
                               srd_session *const session) {
  // P3-11 fix: obtain status shared_ptr under _status_mutex
  std::shared_ptr<decode_task_status> status;
  {
    std::lock_guard<std::mutex> lk(_status_mutex);
    status = _stask_stauts;
  }

  uint64_t last_cnt = 0;
  uint64_t notify_cnt = 1;
  srd_decoder_inst *logic_di = nullptr;

  for (const GSList *d = srd_session_inst_list_get(session); d; d = d->next) {
    srd_decoder_inst *di = reinterpret_cast<srd_decoder_inst*>(d->data);
    srd_decoder *decoder = di->decoder;
    const bool have_probes = (decoder->channels || decoder->opt_channels) != 0;
    if (have_probes) {
      logic_di = di;
      break;
    }
  }

  if (!logic_di) {
    pxv_warn("%s", "DecoderStack::decode_data: logic_di is nullptr");
    return;
  }
  assert(logic_di);

  // Adaptive decode chunk for batch-oriented analog decoders.
  const bool adaptive_tdm_fast = logic_di->decoder && logic_di->decoder->id &&
      std::strstr(logic_di->decoder->id, "tdm_audio_fast") != nullptr;
  const bool adaptive_pwm_fast = logic_di->decoder && logic_di->decoder->id &&
      std::strstr(logic_di->decoder->id, "pwm_waveform_c") != nullptr;

  // P1-a（零拷贝对齐契约 A）：chunk 起点必须 8 样本对齐。
  //
  // 位偏移契约要求 inbuf[ch] 的位 0 对应 chunk 的绝对起点（libsigrokdecode/
  // instance.c:1671-1677），而 LogicSnapshot 的迭代器按字节定位：
  //   byte_offset = (start & LeafMask) / 8      // logicsnapshot.cpp:1944/2011/2053
  // 这是向下取整，所以返回指针的位 0 实际对应 floor(start/8)*8 而非 start。
  // 若 decode_start 不是 8 的倍数，Python 侧的 (abs_cur - abs_start) % 8 会整体
  // 错位 decode_start % 8 位 —— 解码结果静默错误，不崩溃。
  //
  // 向下对齐到 8 样本：解码起点最多提前 7 个样本，换取位语义精确。
  // 对齐性可保持：后续起点 = i + chunk_limit（16384/32768/65536 均为 8 的倍数）
  // 或被 leaf block 边界截断（16,777,216 的倍数），两者都是 8 的倍数。
  uint64_t i = decode_start & ~static_cast<uint64_t>(7);
  assert((i & 7) == 0);
  bool bError = false;
  bool bEndTime = false;

  if (i >= decode_end) {
    pxv_detail("decode data index have been to end");
  }

  std::vector<const uint8_t *> chunk;
  std::vector<uint8_t> chunk_const;

  // P1-B: Iterator protocol support — one iterator per channel, reused
  // across chunks. This avoids re-computing root/lbp/byte indices on
  // every get_samples() call; instead, continue_sample_iteration()
  // advances incrementally.
  std::vector<std::unique_ptr<LogicSnapshot::SegmentDataIterator>> iterators;
  std::vector<bool> iter_valid;

  bool bCheckEnd = false;
  auto _last_wait_log = std::chrono::steady_clock::now();
  uint64_t end_index = decode_end;

  _progress.store(0);
  uint64_t sended_len = 0;
  _is_decoding.store(true);

  while (i < end_index && !_no_memory && !status->_bStop) {
    chunk.clear();
    chunk_const.clear();

    if (_is_capture_end) {
      if (!bCheckEnd) {
        bCheckEnd = true;

        // 用 committed（已写入）样本数，不是 get_sample_count()。
        // LogicSnapshot::append_payload 里 _sample_count 是**先自增、后写
        // 数据**（元数据段持锁先加，数据段解锁写入），而 _ring_sample_count
        // 在写入 + calc_mipmap 全部完成后才更新。所以 get_sample_count() 会
        // 领先真实数据，解码线程照它取样本 = 读到还没写的区域 → 解码结果错乱。
        // 上游 DSView 此处用的正是 get_ring_sample_count()。
        uint64_t align_sample_count = _snapshot->get_ring_sample_count();
        pxv_detail("DecoderStack debug: bCheckEnd triggered. ring_sample_count() = %llu, end_index = %llu",
                 (unsigned long long)align_sample_count, (unsigned long long)end_index);

        if (end_index >= align_sample_count) {
          end_index = align_sample_count > 0 ? align_sample_count - 1 : 0;
          pxv_detail("Reset the decode end sample, new:%llu, old:%llu",
                   (u64_t)end_index, (u64_t)decode_end);
        }

        if (i >= align_sample_count) {
          pxv_info("ERROR: the decoding sample index is out of range.");
          // 追平数据后退出（i == align_sample_count）也算正常收尾：置
          // bEndTime 让下面的 srd_session_end() 执行，解码器才能 flush 出
          // 最后一段未闭合的状态（如 UART 的半个起始位/停止位），并发出最终
          // 的 new_decode_data()。原先直接 break 会把这次 flush 丢掉。
          if (i == align_sample_count)
            bEndTime = true;
          break;
        }
      }
    } else if (i >= _snapshot->get_ring_sample_count()) {
      // P0-1 fix: Use condition_variable instead of sleep_for(100ms) polling.
      // The decode thread waits until either:
      //   1) new data arrives (notify_data_ready() is called), or
      //   2) capture ends (set_capture_end_flag() notifies), or
      //   3) stop is requested (stop_decode_work() notifies), or
      //   4) a 1-second timeout expires (safety net to recheck state).
      //
      // 等的是"已落盘"的样本数（_ring_sample_count），不是 _sample_count：
      // 后者由 append_payload 在写数据之前就自增，用它判断会读到未写入区域。
      {
        const auto _now = std::chrono::steady_clock::now();
        if (_now - _last_wait_log >= std::chrono::seconds(1)) {
          _last_wait_log = _now;
          pxv_detail("[STREAMDBG] WAIT i=%llu committed=%llu written=%llu "
                  "cap_end=%d stop=%d",
                  (unsigned long long)i,
                  (unsigned long long)_snapshot->get_ring_sample_count(),
                  (unsigned long long)_snapshot->get_sample_count(),
                  (int)_is_capture_end.load(),
                  (int)(_stask_stauts && _stask_stauts->_bStop.load()));
        }
      }
      std::unique_lock<std::mutex> wait_lk(_data_wait_mutex);
      _data_cond.wait_for(wait_lk, std::chrono::seconds(1),
          [this, &i]() {
            return i < _snapshot->get_ring_sample_count() ||
                   _is_capture_end ||
                   (_stask_stauts && _stask_stauts->_bStop.load());
          });
      continue;
    }

    if (_is_capture_end && i >= _snapshot->get_ring_sample_count()) {
      break;
    }

    uint64_t chunk_end = end_index;

    // 【边采边解的正确性基石】绝不能把还没写进 mmap 的样本交给解码器。
    //
    // 边采边解时 end_index 是 UINT64_MAX（实时分支），chunk_end 只受单批上限
    // chunk_limit 约束 —— 也就是说一批准能往后推 16384 个样本，而采集缓冲区
    // 里那一截可能还根本没写。解码器读到的是未初始化/上一帧残留的字节，解出
    // 来的 UART/I2C 值自然是错的（而且不是偶发：解码线程一直贴着写入前沿跑）。
    //
    // get_ring_sample_count() 是"已落盘"边界：append_payload 在数据写入 +
    // calc_mipmap 全部完成后才更新它；而 get_sample_count() 在写数据之前就
    // 自增，用它当上界等于放行未提交区域。这里按已落盘量夹一次。
    if (!_is_capture_end) {
      const uint64_t committed = _snapshot->get_ring_sample_count();
      if (chunk_end > committed)
        chunk_end = committed;
    }

    // 【边采边解：迭代器失活后必须重建】
    //
    // LogicSnapshot::continue_sample_iteration() 的末尾是：
    //     if (it->current_sample >= _ring_published.load()) it->exhausted = true;
    // 而函数开头是 `if (!it || it->exhausted) return;` —— 也就是说它按"一次性
    // 读者读完即弃"设计：一旦追平当前已发布样本末尾，迭代器就**永久失活**，
    // 之后再也不推进、chunk_data 也不再刷新。
    //
    // 边采边解复用同一组迭代器跑整段采集，而解码线程永远比写入快，必然追平
    // 写入前沿 —— 于是第一次追平后，此后每个 chunk 的所有通道 data_ptr 都是
    // nullptr。libsigrokdecode 会把"data_ptr 为空 + chunk_const"理解成整块
    // 恒为该电平，边沿全部丢失：实测 I2C 实时解出 983 条、离线重解 74278 条，
    // 且标注区间被拉成 25312..130176（离线是 25312..27175）。
    //
    // 修法：发现失活就按当前位置 i 重建迭代器（重建走 begin_sample_iteration
    // 的常规快照路径，得到该位置所在的正确 leaf block 指针）。必须先
    // end_sample_iteration 释放旧迭代器，否则 _iterator_count 只增不减，
    // 会挡住 free_head_blocks 的延迟释放。
    {
      bool any_exhausted = false;
      for (auto &it : iterators) {
        if (it && it->exhausted) {
          any_exhausted = true;
          break;
        }
      }
      if (any_exhausted) {
        for (auto &it : iterators) {
          if (it)
            _snapshot->end_sample_iteration(std::move(it));
        }
        iterators.clear();
        iter_valid.clear();
      }
    }

    // P1-B: Initialize iterators on first iteration (or after wait).
    if (iterators.empty()) {
      for (int j = 0; j < logic_di->dec_num_channels; j++) {
        int sig_index = logic_di->dec_channelmap[j];
        if (sig_index != -1 && _snapshot->has_data(sig_index)) {
          iterators.push_back(_snapshot->begin_sample_iteration(i, sig_index));
          iter_valid.push_back(true);
        } else {
          iterators.push_back(nullptr);
          iter_valid.push_back(false);
        }
      }
    }

    for (int j = 0; j < logic_di->dec_num_channels; j++) {
      int sig_index = logic_di->dec_channelmap[j];

      if (sig_index == -1) {
        chunk.push_back(nullptr);
        chunk_const.push_back(0);
      } else {
        if (_snapshot->has_data(sig_index)) {
          // P1-B: Use iterator protocol instead of get_samples().
          // The iterator holds a raw pointer into the leaf block and
          // advances incrementally, avoiding repeated index computation.
          // NOTE: block memory safety is handled by the iterator refcount
          // (begin_sample_iteration/end_sample_iteration → _iterator_count);
          // free_head_blocks/calc_mipmap defer while iterators are active, so
          // no per-chunk free_decode_lpb bookkeeping is needed here (the old
          // lbp_array[35] mechanism passed a data pointer as a block pointer
          // and was a no-op with a fixed-array overflow hazard).
          auto *it = iterators[j].get();
          const uint8_t *data_ptr = nullptr;
          if (it && !it->exhausted)
            data_ptr = LogicSnapshot::get_iterator_value(it);
          chunk.push_back(data_ptr);
          chunk_const.push_back(_snapshot->get_sample(i, sig_index));
} else {
set_error_message(QString::fromStdString(s_kChannelsNotEnabled));
// P1-B: Clean up iterators before early return.
for (auto &it : iterators) {
  if (it) _snapshot->end_sample_iteration(std::move(it));
}
return;
        }
      }
    }

    if (chunk_end > end_index)
      chunk_end = end_index;
    uint64_t chunk_limit = MaxChunkSize;
    if ((adaptive_tdm_fast || adaptive_pwm_fast) && _samplerate.load(std::memory_order_acquire) > 0.0) {
      const uint64_t available_samples = _snapshot->get_sample_count();
      const uint64_t capture_seconds = static_cast<uint64_t>(
          static_cast<double>(available_samples) / _samplerate.load(std::memory_order_acquire));
      if (available_samples >= 10000000ULL || capture_seconds >= 10ULL)
        chunk_limit = 64 * 1024;
      else if (available_samples >= 1000000ULL || capture_seconds >= 1ULL)
        chunk_limit = 32 * 1024;
    }
    if (chunk_end - i > chunk_limit)
      chunk_end = i + chunk_limit;

    // P1-a（零拷贝对齐契约 B）：chunk 不得跨越 leaf block 边界。
    //
    // 迭代器的 chunk_remaining 一直是准确的（logicsnapshot.cpp:1950/2022/2067），
    // 但此前从未被消费 —— get_iterator_valid_length() 全仓零调用者，
    // chunk_end 只按 chunk_limit 截断（上一行）。
    //
    // 不截断的后果：inbuf[ch] + byte_offset 会越过该 leaf block 的 level-0
    // 数据区（2,097,152 字节）继续读，落进紧随其后的 level-1 mipmap
    // （32,768 字节）。块布局：L0 2,097,152 B → L1 32,768 B → L2 512 B
    // → L3 8 B = LeafBlockSpace 2,130,440 B。16 KiB chunk = 2,048 字节 < 32,768，
    // 所以不越出分配边界、不崩溃，但会把 mipmap 位当作样本 —— 静默的解码错误。
    //
    // 现状之所以不出事，仅因 LeafBlockSamples / MaxChunkSize = 16,777,216 /
    // 16,384 = 1024 整除，decode_start == 0 时 16 KiB chunk 恰好铺满 leaf block。
    // 一旦 decode_start 不是 16384 的倍数即被打破。
    //
    // 取所有"有数据指针"的通道中最小的剩余字节数作为窗口上界；常量块
    // （chunk_data == nullptr）由 chunk_const 提供取值，无连续内存要求。
    {
      uint64_t min_valid_bytes = UINT64_MAX;
      for (int j = 0; j < static_cast<int>(iterators.size()); j++) {
        auto *it = iterators[j].get();
        if (!it || it->exhausted)
          continue;
        if (LogicSnapshot::get_iterator_value(it) == nullptr)
          continue;  // 常量块
        const uint64_t vb = LogicSnapshot::get_iterator_valid_length(it);
        if (vb < min_valid_bytes)
          min_valid_bytes = vb;
      }
      if (min_valid_bytes != UINT64_MAX) {
        const uint64_t max_samples = min_valid_bytes * 8;
        // valid_bytes >= 1 恒成立（byte_offset <= (LeafBlockSamples-1)/8），
        // 故 max_samples >= 8，截断后至少前进一个字节，不会死循环。
        assert(max_samples >= 8);
        if (chunk_end - i > max_samples)
          chunk_end = i + max_samples;
      }
    }
    // 无法前进守卫：上面几处截断（已落盘边界、单批上限、leaf block 边界）
    // 都可能把 chunk_end 压回到 i。此时若继续往下走，srd_session_send() 会
    // 以长度 0 反复调用、i 永远不递增 —— 解码线程就地空转：IsRunning() 恒为
    // true、进度恒为 0、注解永远停在第一批（release 下 assert 被裁剪，不报错）。
    //
    // 采集已结束就直接收尾退出；否则回循环顶部，那里会走条件变量等待新数据
    // （chunk_end 被夹到 committed 时必然有 i >= ring，等待分支一定会命中，
    // 不会退化成忙等）。
    if (chunk_end <= i) {
      pxv_detail("[STREAMDBG] NO-PROGRESS i=%llu chunk_end=%llu end_index=%llu "
              "committed=%llu written=%llu cap_end=%d",
              (unsigned long long)i, (unsigned long long)chunk_end,
              (unsigned long long)end_index,
              (unsigned long long)_snapshot->get_ring_sample_count(),
              (unsigned long long)_snapshot->get_sample_count(),
              (int)_is_capture_end.load());
      if (_is_capture_end) {
        bEndTime = (i >= end_index);
        break;
      }
      continue;
    }
    assert((i & 7) == 0 && chunk_end > i);

    bEndTime = (chunk_end == end_index);

    if (srd_session_send(session, i, chunk_end, chunk.data(),
                         chunk_const.data(), chunk_end - i, nullptr) != SRD_OK) {

      const char *err_msg = srd_get_last_error();
      if (err_msg && *err_msg) {
        set_error_message(QString::fromLocal8Bit(err_msg));
        pxv_err("Failed to call srd_session_send:%s", err_msg);
      }
      srd_clear_last_error();

      bError = true;
      break;
    }

    sended_len += chunk_end - i;
    _progress.store(static_cast<int>((sended_len * 100 / end_index)));

    // P1-B: Advance iterators to the new position.
    // continue_sample_iteration() moves the iterator forward incrementally,
    // reloading the chunk_data pointer only when crossing a leaf-block
    // boundary. This is much cheaper than calling get_samples() which
    // re-computes all indices from scratch.
    {
      uint64_t advance = chunk_end - i;
      for (int j = 0; j < static_cast<int>(iterators.size()); j++) {
        if (iterators[j] && advance > 0) {
          _snapshot->continue_sample_iteration(iterators[j].get(), advance);
        }
      }
    }

    i = chunk_end;


    if ((i - last_cnt) > notify_cnt) {
      last_cnt = i;
      // Scheme A: atomically publish the current frozen snapshot before
      // notifying the GUI, so the render path sees the latest decoded data
      // with zero lock contention. Publish + notify are throttled together
      // to at most 5 FPS (200ms): the GUI repaint rate for the decode track
      // is capped by the user requirement, and this also bounds the decode
      // thread's publish cost and the main-thread event queue volume.
      //
      // Plan C (experiment): 200ms -> 50ms was measured and REVERTED. MAX_
      // PUBLISH_DELTA stayed ~5.9K regardless (decoders emit annotation BURSTS
      // faster than any gate interval, so the delta is burst-size not gate-
      // time), and EVENT_LAG_MAX only improved inconsistently (384ms vs 1026ms
      // in different windows) while publish rate doubled (33->59/s). Keep 200ms.
      const auto now = std::chrono::steady_clock::now();
      if (now - _last_publish_time >=
          std::chrono::milliseconds(200)) {
        publish_snapshot();
        _last_publish_time = now;
        pxv_detail("[STREAMDBG] stack=%p PUBLISH i=%llu ring=%llu written=%llu "
                 "results=%llu cap_end=%d",
                 (void *)this, (unsigned long long)i,
                 (unsigned long long)_snapshot->get_ring_sample_count(),
                 (unsigned long long)_snapshot->get_sample_count(),
                 (unsigned long long)_result_count.load(),
                 (int)_is_capture_end.load());
        // P1: do NOT post a per-stack new_decode_data event here. The 24
        // stacks all align on the same 200ms gate, so posting individually
        // bursts 24 events onto the main thread at once, then dies to a
        // trickle — "忽快忽慢" growth. Instead, hand the stack over to the
        // host, which coalesces all requests into a steady ~100ms main-thread
        // batch. weak_ptr is dropped safely if the stack is destroyed before
        // the batch drains.
        _host->request_decode_notify(weak_from_this());
      }
    }
  }

  // P1-B: Clean up iterators after the decode loop.
  for (auto &it : iterators) {
    if (it)
      _snapshot->end_sample_iteration(std::move(it));
  }
  iterators.clear();

  _progress.store(100);
  _is_decoding.store(false);

  auto self = shared_from_this();

  if (!bError && bEndTime) {
    if (srd_session_end(session, nullptr) != SRD_OK) {
      const char *err_msg = srd_get_last_error();
      if (err_msg && *err_msg) {
        set_error_message(QString::fromLocal8Bit(err_msg));
        pxv_err("Failed to call srd_session_end:%s", err_msg);
      }
      srd_clear_last_error();
    }
  }

  // Flush the trailing partial annotation batch BEFORE publishing the final
  // snapshot. libsigrokdecode's batch collector auto-flushes only when the
  // internal array reaches SRD_ANN_BATCH_MAX; the residual annotations since
  // the last full flush are otherwise delivered only at srd_session_destroy()
  // (belt-and-braces), which runs well after this publish. Without this flush,
  // low-volume decoders (swd/i2s/mipi) lose the tail: only full-batch
  // multiples (1024/2048/...) reach the snapshot and the last partial batch
  // (e.g. the trailing ~988 SWD annotations) is dropped -> "尾段无解码".
  srd_ann_batch_flush(session);

  // Publish final-data notification AFTER srd_session_end().
  // Scheme A: publish the final frozen snapshot so the last decoded data is
  // visible to the render path.
  publish_snapshot();
  if (adaptive_tdm_fast || !bError)
    _host->event_bus_post([self]() { self->new_decode_data(); });

  if (!_host->is_closed()) {
    _host->event_bus_post([self]() { self->decode_done(); });
  }
}

void DecoderStack::execute_decode_stack() {
  srd_session *session = nullptr;
  srd_decoder_inst *prev_di = nullptr;
  uint64_t decode_start = 0;
  uint64_t decode_end = 0;

  if (!_snapshot) {
    pxv_warn("%s", "DecoderStack::execute_decode_stack: _snapshot is nullptr");
    return;
  }
  assert(_snapshot);

  srd_session_new(&session);

  if (session == nullptr) {
    pxv_err("Failed to call srd_session_new()");
    return;
  }

  // 已落盘样本数（见 decode_data 里对两个计数的说明）。离线解码时它与
  // get_sample_count() 相等；边采边解时它是唯一安全的解码上界。
  _sample_count.store(_snapshot->get_ring_sample_count());

  for (auto &up : _stack) {
    auto dec = up.get();
    srd_decoder_inst *const di = dec->create_decoder_inst(session);

if (!di) {
set_error_message(QString::fromStdString(s_kCreateDecoderInstanceFailed));
srd_session_destroy(session);
      return;
    }

    if (prev_di)
      srd_inst_stack(session, prev_di, di);

    prev_di = di;
    decode_start = dec->decode_start();

    if (_host->is_realtime_refresh() == false) {
      uint64_t dec_end = dec->decode_end();
      if (dec_end == 0)
        dec_end = _sample_count - 1;
      decode_end = min(dec_end, _sample_count - 1);
    } else {
      uint64_t dec_end = dec->decode_end();
      if (dec_end == 0)
        dec_end = UINT64_MAX;
      decode_end = max(dec_end, decode_end);
    }
  }

  pxv_detail("[STREAMDBG] stack=%p rt=%d cap_end=%d start=%llu end=%llu "
           "sample_count=%llu",
           (void *)this, (int)_host->is_realtime_refresh(),
           (int)_is_capture_end.load(), (unsigned long long)decode_start,
           (unsigned long long)decode_end,
           (unsigned long long)_sample_count.load());

  int meta_ret = srd_session_metadata_set(session, SRD_CONF_SAMPLERATE,
                           g_variant_new_uint64(static_cast<uint64_t>(_samplerate.load(std::memory_order_acquire))));

  // Let batch decoders choose an efficient path.
  uint64_t decode_sample_count = _sample_count.load(std::memory_order_acquire);
  if (decode_end != UINT64_MAX && decode_end >= decode_start)
    decode_sample_count = decode_end - decode_start + 1;
  else if (decode_sample_count == 0) {
    // 边采集边解码：任务下发时一个样本都还没有，decode_end 是 UINT64_MAX，
    // 上面两个分支都给不出长度。此时绝不能下发 CAPTURE_SAMPLES=0 —— 解码器
    // 在 metadata()/start() 里据此判断捕获长度，拿到 0 会走异常/空捕获分支，
    // 解码结果就是错的。上游 DSView 根本不设这个 key，这里同样跳过。
    pxv_detail("DecoderStack: streaming decode, skip SRD_CONF_CAPTURE_SAMPLES "
               "(length unknown)");
    decode_sample_count = 0;
  }
  if (meta_ret == SRD_OK && decode_sample_count > 0)
    meta_ret = srd_session_metadata_set(session, SRD_CONF_CAPTURE_SAMPLES,
                           g_variant_new_uint64(decode_sample_count));

  // metadata() raised an exception (e.g. adat's SamplerateError when the
  // samplerate is too low). Skip srd_session_start / decode_data entirely —
  // otherwise the decode thread runs with a broken decoder state and the
  // process crashes with heap corruption (0xC0000374). The session is
  // destroyed below, isolating the failure to this decode run.
  if (meta_ret != SRD_OK) {
    // metadata() raised an exception (e.g. adat's SamplerateError when the
    // samplerate is too low). The message was already logged by
    // py_call_metadata via srd_err, and it is NOT stored in the thread-local
    // last_error (srd_inst_send_meta frees it directly), so there is nothing
    // to fetch here. Skip srd_session_start / decode_data entirely —
    // otherwise the decode thread runs with a broken decoder state and the
    // process crashes with heap corruption (0xC0000374). Destroy the session
    // to isolate the failure to this decode run.
    srd_session_destroy(session);
    return;
  }

  // P3-11 fix: obtain status shared_ptr under _status_mutex for the callback
  std::shared_ptr<decode_task_status> status_for_callback;
  {
    std::lock_guard<std::mutex> lk(_status_mutex);
    status_for_callback = _stask_stauts;
  }

  // 方案 E (Task 5): 改用批量回调。引擎按会话把 SRD_OUTPUT_ANN 注解收集进批缓冲
  // （满 1024 或实例 decode 结束时触发一次），批回调内完成拷贝/intern。
  // annotation_callback 保留作非批回退参考，不再注册。
  srd_pd_output_callback_add_batch(session, SRD_OUTPUT_ANN,
                                   DecoderStack::annotation_callback_batch,
                                   status_for_callback.get());

  srd_pd_output_callback_add(session, SRD_OUTPUT_ANALOG,
                             DecoderStack::analog_callback,
                             status_for_callback.get());

  int srd_ret = srd_session_start(session, nullptr);

  if (srd_ret == SRD_OK) {
    decode_data(decode_start, decode_end, session);
  } else {
    const char *err_msg = srd_get_last_error();
    if (err_msg && *err_msg) {
      set_error_message(QString::fromLocal8Bit(err_msg));
    }
    srd_clear_last_error();
  }

  srd_session_destroy(session);
}

uint64_t DecoderStack::sample_count() {
  if (_snapshot)
    return _snapshot->get_sample_count();
  else
    return 0;
}

uint64_t DecoderStack::sample_rate() { return static_cast<uint64_t>(_samplerate.load(std::memory_order_acquire)); }

// P2-7 fix: annotation_callback now uses emplace_annotation instead of
// new/delete. The Annotation is stored as a value in RowData's deque,
// eliminating manual memory management.
void DecoderStack::annotation_callback(srd_proto_data *pdata, void *self) {
  if (!pdata) {
    pxv_warn("%s", "DecoderStack::annotation_callback: pdata is nullptr");
    return;
  }
  if (!self) {
    pxv_warn("%s", "DecoderStack::annotation_callback: self is nullptr");
    return;
  }
  assert(pdata);
  assert(self);

  struct decode_task_status *st = reinterpret_cast<decode_task_status*>(self);

  // lifecycle fix: weak_ptr -> lock() keeps the stack alive for this callback.
  auto d = st->_decoder.lock();  // strong ref only for the duration of cb
  if (!d) {
    pxv_warn("%s", "DecoderStack::annotation_callback: d is nullptr");
    return;
  }
  assert(d);

  if (st->_bStop) {
    d->_ann_dropped_stop++;
    return;
  }
  if (!d->_decoder_status) {
    pxv_err("decode task was deleted.");
    return;
  }

  if (d->_no_memory) {
    d->_ann_dropped_mem++;
    return;
  }

  d->_result_count++;

  assert(pdata->pdo);
  assert(pdata->pdo->di);
  const srd_decoder *const decc = pdata->pdo->di->decoder;
  if (!decc) {
    pxv_warn("%s", "DecoderStack::annotation_callback: decc is nullptr");
    return;
  }
  assert(decc);

  // P1-4 fix: use _rows_mutex instead of _output_mutex
  std::unique_lock<std::shared_mutex> lk(d->_rows_mutex);

  auto row_iter = d->_rows.end();

  // Determine the annotation class from the proto data
  const srd_proto_data_annotation *const pda =
      reinterpret_cast<const srd_proto_data_annotation*>(pdata->data);
  int ann_format = pda->ann_class;

#ifdef PXV_PERF
  // P3-D8: sample, once per process, which heap a g_malloc'd block lands on
  // from a decode thread (reported as HEAP_TOPOLOGY decode_thread_glib). If it
  // equals the main-thread CRT heap, all decode threads + GUI share one lock.
  static bool s_heap_topology_recorded = false;
  if (!s_heap_topology_recorded) {
    s_heap_topology_recorded = true;
    pv::base::perf::record_decode_thread_heap();
  }
#endif

  const map<pair<const srd_decoder *, int>, Row>::const_iterator r =
      d->_class_rows.find(make_pair(decc, ann_format));
  if (r != d->_class_rows.end())
    row_iter = d->_rows.find((*r).second);
  else {
    row_iter = d->_rows.find(Row(decc));
  }

  if (row_iter == d->_rows.end()) {
    // P3-F1: throttle the per-annotation error log. A decoder emitting an
    // annotation class whose row is not registered (e.g. format=11 from a
    // decoder whose build_row() did not create that row) floods pxv_err with
    // one log-file write PER ANNOTATION on the decode thread — tens of
    // thousands of writes/second serialize on the global log lock and saturate
    // disk, freezing the whole app during decode ("开始解码会卡一段时间").
    // Only the first few are logged; the rest are counted silently via
    // _ann_dropped_row (already an atomic diagnostic counter).
    if (d->_ann_dropped_row.load(std::memory_order_relaxed) < 10)
      pxv_err("Unexpected annotation: decoder = 0x%x, format = %d", static_cast<const void*>(decc),
              ann_format);
    d->_ann_dropped_row++;
    return;
  }

  // P2-7 fix: emplace_annotation constructs the Annotation in-place
  // inside the deque — no new/delete, no memory pool needed.
  if (!(*row_iter).second->emplace_annotation(pdata, d->_decoder_status.get()))
    d->_no_memory = true;
}

// 方案 E (Task 5): 批量注解消费回调。引擎按会话把 SRD_OUTPUT_ANN 注解收集进
// 批缓冲（满 SRD_ANN_BATCH_MAX 或实例 decode 结束时触发一次），批内字符串由
// arena 拷贝、仅在回调期间有效，因此必须在回调内完成全部拷贝/intern
// （RowData 的 AnnotationResTable 已做文本 intern，会拷贝字符串）。
void DecoderStack::annotation_callback_batch(srd_ann_batch *batch, void *self) {
  if (!batch) {
    pxv_warn("%s", "DecoderStack::annotation_callback_batch: batch is nullptr");
    return;
  }
  if (!self) {
    pxv_warn("%s", "DecoderStack::annotation_callback_batch: self is nullptr");
    return;
  }
  assert(batch);
  assert(self);

  struct decode_task_status *st = reinterpret_cast<decode_task_status*>(self);

  // lifecycle fix: weak_ptr -> lock() keeps the stack alive for this callback.
  auto d = st->_decoder.lock();
  if (!d) {
    pxv_warn("%s", "DecoderStack::annotation_callback_batch: d is nullptr");
    return;
  }
  assert(d);

  // 批级检查一次即可（逐注解路径每注解检查一次）。
  if (st->_bStop) {
    d->_ann_dropped_stop += batch->n;
    return;
  }
  if (!d->_decoder_status) {
    pxv_err("decode task was deleted.");
    return;
  }
  if (d->_no_memory) {
    d->_ann_dropped_mem += batch->n;
    return;
  }
  if (batch->n == 0 || !batch->items)
    return;

  d->_result_count += batch->n;

#ifdef PXV_PERF
  // Batch-annotation pipeline stats (metric: decode.batch_*).
  PXV_PERF_ADD(::pv::base::perf::MetricId::BatchFlushes, 1);
  PXV_PERF_ADD(::pv::base::perf::MetricId::BatchAnn, batch->n);
  PXV_PERF_GAUGE(::pv::base::perf::MetricId::BatchMax, batch->n);
  // P3-D8: sample, once per process, which heap a g_malloc'd block lands on
  // from a decode thread (reported as HEAP_TOPOLOGY decode_thread_glib). If it
  // equals the main-thread CRT heap, all decode threads + GUI share one lock.
  static bool s_heap_topology_recorded = false;
  if (!s_heap_topology_recorded) {
    s_heap_topology_recorded = true;
    pv::base::perf::record_decode_thread_heap();
  }
#endif

  // 只获取一次 _rows_mutex，把整批按行分组（组键用行解析出的 RowData，
  // 避免复制 Row）。行查找按批内缓存：每个 ann_format 只解析一次 decc 与行
  // （"批内缓存行查找"），1024 条注解只需数次 map 查找而非逐条两次查找。
  std::unique_lock<std::shared_mutex> lk(d->_rows_mutex);

  // ann_format -> RowData（nullptr 表示该 format 没有已注册的行）。
  // 生命周期契约：这里必须持有 shared_ptr 而不是裸指针。落库发生在下面
  // _rows_mutex 释放之后，而主线程的 build_row() / init() / 析构会在这期间
  // 执行 _rows.clear()：裸指针那一段是 use-after-free —— 往已释放的 RowData
  // 的 deque 里写注解（该 deque 从本栈的 mi_heap 分配，RowData 一死它的
  // _heap_ref 也随之消失，mi_heap 可能已被 mi_heap_destroy），实测表现为
  // "mi_free: invalid pointer" 崩溃或锁被破坏后的假死。
  std::map<int, std::shared_ptr<decode::RowData>> row_cache;
  struct RowBatch {
    std::shared_ptr<decode::RowData> row; // 保活：整段落库期间不能释放
    std::vector<const srd_ann_item *> items; // 注解指针只在回调期间有效
  };
  // 组键用裸指针（同一行只有一个对象、地址稳定），值里持 shared_ptr 保活。
  std::map<decode::RowData *, RowBatch> groups;
  bool dropped_logged = false;

  for (size_t i = 0; i < batch->n; i++) {
    const srd_ann_item *it = &batch->items[i];
    const int ann_format = it->ann_class;

    std::shared_ptr<decode::RowData> rd;
    const auto cit = row_cache.find(ann_format);
    if (cit != row_cache.end()) {
      rd = cit->second;
    } else {
      // decc 整批相同可用缓存；按 it->decoder 精确解析行（与逐注解路径
      // pdata->pdo->di->decoder 语义一致），stacked 解码器因此能命中各自的行。
      const srd_decoder *const decc = it->decoder;
      if (decc) {
        const map<pair<const srd_decoder *, int>, Row>::const_iterator r =
            d->_class_rows.find(make_pair(decc, ann_format));
        if (r != d->_class_rows.end()) {
          const auto row_iter = d->_rows.find((*r).second);
          if (row_iter != d->_rows.end())
            rd = row_iter->second;
        } else {
          const auto row_iter = d->_rows.find(Row(decc));
          if (row_iter != d->_rows.end())
            rd = row_iter->second;
        }
      }
      row_cache[ann_format] = rd;
    }

    if (!rd) {
      // P3-F1: 频控日志，整批最多打一次；其余静默计数。
      if (!dropped_logged &&
          d->_ann_dropped_row.load(std::memory_order_relaxed) < 10) {
        pxv_err("Unexpected annotation (batch): format = %d", ann_format);
        dropped_logged = true;
      }
      d->_ann_dropped_row++;
      continue;
    }
    RowBatch &g = groups[rd.get()];
    if (!g.row)
      g.row = rd; // 首次见到该行：存一份 shared_ptr 保活到落库结束
    g.items.push_back(it);
  }

  lk.unlock();

  // 释放 _rows_mutex 后再落库（RowData 内部有自己的 _visitor_mutex），
  // 与逐注解路径的锁序（先 _rows_mutex 后 _visitor_mutex）一致。
  // groups 里的 shared_ptr 保证整段落库期间行对象与其注解堆都活着，即使
  // 主线程此刻正在 build_row() / init() / 析构里清空 _rows。
  for (auto &g : groups) {
    if (!g.second.row->emplace_annotations(g.second.items,
                                           d->_decoder_status.get())) {
      d->_no_memory = true;
      break;  // 停止剩余行的落库
    }
  }
}

void DecoderStack::analog_callback(srd_proto_data *pdata, void *self) {
  if (!pdata || !self)
    return;
  auto *st = static_cast<decode_task_status *>(self);
  auto d = st->_decoder.lock();
  if (!d || st->_bStop.load(std::memory_order_relaxed))
    return;
  if (!pdata->pdo || pdata->pdo->output_type != SRD_OUTPUT_ANALOG)
    return;
  const auto *pda = static_cast<const srd_proto_data_analog *>(pdata->data);
  if (!pda || !pda->data || pda->num_samples == 0)
    return;
  std::lock_guard<std::mutex> lock(d->_analog_mutex);
  std::shared_ptr<DecoderAnalogData> ch_data;
  for (const auto &ad : d->_analog_data) {
    if (ad && ad->channel() == pda->channel) { ch_data = ad; break; }
  }
  if (!ch_data) {
    std::string label = std::format("CH{}", pda->channel);
    ch_data = std::make_shared<DecoderAnalogData>(pda->channel, pda->num_channels, label);
    d->_analog_data.push_back(ch_data);
    srd_decoder_inst *di = pdata->pdo->di;
    if (di && di->c_options) {
      std::string key; GVariant *v = nullptr;
      key = std::format("ch{}_enable", pda->channel);
      v = static_cast<GVariant *>(g_hash_table_lookup(di->c_options, key.c_str()));
      if (v && g_variant_is_of_type(v, G_VARIANT_TYPE_INT64))
        ch_data->set_visible(g_variant_get_int64(v) != 0);
      key = std::format("ch{}_vpos", pda->channel);
      v = static_cast<GVariant *>(g_hash_table_lookup(di->c_options, key.c_str()));
      if (v && g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE))
        ch_data->set_v_offset(static_cast<float>(g_variant_get_double(v)));
      key = std::format("ch{}_vzoom", pda->channel);
      v = static_cast<GVariant *>(g_hash_table_lookup(di->c_options, key.c_str()));
      if (v && g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE))
        ch_data->set_v_scale(static_cast<float>(g_variant_get_double(v)));
      DecoderAnalogRangeMode range_mode = DecoderAnalogRangeMode::Bipolar;
      double eng_min = -1.0, eng_max = 1.0;
      std::string unit = "V";
      key = std::format("ch{}_range_mode", pda->channel);
      v = static_cast<GVariant *>(g_hash_table_lookup(di->c_options, key.c_str()));
      if (v && g_variant_is_of_type(v, G_VARIANT_TYPE_STRING)) {
        const char *mode = g_variant_get_string(v, nullptr);
        if (mode && std::strcmp(mode, "unipolar") == 0) range_mode = DecoderAnalogRangeMode::Unipolar;
        else if (mode && std::strcmp(mode, "custom") == 0) range_mode = DecoderAnalogRangeMode::Custom;
      }
      key = std::format("ch{}_eng_min", pda->channel);
      v = static_cast<GVariant *>(g_hash_table_lookup(di->c_options, key.c_str()));
      if (v && g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE)) eng_min = g_variant_get_double(v);
      key = std::format("ch{}_eng_max", pda->channel);
      v = static_cast<GVariant *>(g_hash_table_lookup(di->c_options, key.c_str()));
      if (v && g_variant_is_of_type(v, G_VARIANT_TYPE_DOUBLE)) eng_max = g_variant_get_double(v);
      key = std::format("ch{}_unit", pda->channel);
      v = static_cast<GVariant *>(g_hash_table_lookup(di->c_options, key.c_str()));
      if (v && g_variant_is_of_type(v, G_VARIANT_TYPE_STRING)) unit = g_variant_get_string(v, nullptr);
      ch_data->set_engineering_config(range_mode, eng_min, eng_max, unit);
    }
  }
  if (pda->start_samples && pda->end_samples)
    ch_data->append_samples_timed(pda->start_samples, pda->end_samples, pda->data, static_cast<size_t>(pda->num_samples));
  else
    ch_data->append_samples(pdata->start_sample, pdata->end_sample, pda->data, static_cast<size_t>(pda->num_samples));
}

void DecoderStack::clear_analog_data() {
  std::lock_guard<std::mutex> lock(_analog_mutex);
  _analog_data.clear();
}

std::vector<std::shared_ptr<DecoderAnalogData>> DecoderStack::analog_data_copy() const {
  std::lock_guard<std::mutex> lock(_analog_mutex);
  return _analog_data;
}

namespace {
GVariant *zb_decoder_option_value(pv::data::decode::Decoder *decoder, const char *id) {
  if (!decoder || !id) return nullptr;
  const auto &options = decoder->options();
  const auto it = options.find(id);
  if (it != options.end()) return it->second;
  const srd_decoder *definition = decoder->decoder();
  if (!definition) return nullptr;
  for (GSList *item = definition->options; item; item = item->next) {
    const auto *option = static_cast<const srd_decoder_option *>(item->data);
    if (option && option->id && !strcmp(option->id, id)) return option->def;
  }
  return nullptr;
}
}

bool DecoderStack::get_analog_display_trigger_config(DecoderAnalogTriggerConfig &config) const {
  config = DecoderAnalogTriggerConfig{};
  if (_stack.empty()) return false;
  decode::Decoder *decoder = _stack.front().get();
  const srd_decoder *definition = decoder ? decoder->decoder() : nullptr;
  if (!definition || !definition->id) return false;
  const bool is_tdm = strncmp(definition->id, "tdm_audio", strlen("tdm_audio")) == 0;
  const bool is_pwm = strncmp(definition->id, "pwm_waveform", strlen("pwm_waveform")) == 0;
  if (!is_tdm && !is_pwm) return false;
  const AppOptions &app_options = AppConfig::Instance().appOptions;
  const bool remembered_valid = is_tdm ? app_options.analogDisplayTriggerTdmValid
                                       : app_options.analogDisplayTriggerPwmValid;
  if (remembered_valid) {
    config.enabled = is_tdm ? app_options.analogDisplayTriggerTdmEnable
                            : app_options.analogDisplayTriggerPwmEnable;
    if (!config.enabled) return false;
    const QString mode = is_tdm ? app_options.analogDisplayTriggerTdmMode
                                : app_options.analogDisplayTriggerPwmMode;
    if (mode == "normal") config.mode = DecoderAnalogTriggerMode::Normal;
    config.channel = is_tdm ? app_options.analogDisplayTriggerTdmChannel
                            : app_options.analogDisplayTriggerPwmChannel;
    config.channel = std::clamp(config.channel, 0, is_pwm ? 3 : 7);
    const QString edge = is_tdm ? app_options.analogDisplayTriggerTdmEdge
                                : app_options.analogDisplayTriggerPwmEdge;
    if (edge == "falling") config.edge = DecoderAnalogTriggerEdge::Falling;
    else if (edge == "either") config.edge = DecoderAnalogTriggerEdge::Either;
    config.level = is_tdm ? app_options.analogDisplayTriggerTdmLevel
                          : app_options.analogDisplayTriggerPwmLevel;
    config.display_position_percent = is_tdm ? app_options.analogDisplayTriggerTdmPosition
                                             : app_options.analogDisplayTriggerPwmPosition;
    config.display_position_percent = std::clamp(config.display_position_percent, 0, 100);
    return true;
  }
  GVariant *value = zb_decoder_option_value(decoder, "display_trigger_enable");
  if (!value || !g_variant_is_of_type(value, G_VARIANT_TYPE_BOOLEAN) || !g_variant_get_boolean(value)) return false;
  config.enabled = true;
  value = zb_decoder_option_value(decoder, "display_trigger_mode");
  if (value && g_variant_is_of_type(value, G_VARIANT_TYPE_STRING)) {
    const char *mode = g_variant_get_string(value, nullptr);
    if (mode && !strcmp(mode, "normal")) config.mode = DecoderAnalogTriggerMode::Normal;
  }
  value = zb_decoder_option_value(decoder, "display_trigger_channel");
  if (value && g_variant_is_of_type(value, G_VARIANT_TYPE_INT64)) config.channel = static_cast<int>(g_variant_get_int64(value));
  config.channel = std::clamp(config.channel, 0, is_pwm ? 3 : 7);
  value = zb_decoder_option_value(decoder, "display_trigger_edge");
  if (value && g_variant_is_of_type(value, G_VARIANT_TYPE_STRING)) {
    const char *edge = g_variant_get_string(value, nullptr);
    if (edge && !strcmp(edge, "falling")) config.edge = DecoderAnalogTriggerEdge::Falling;
    else if (edge && !strcmp(edge, "either")) config.edge = DecoderAnalogTriggerEdge::Either;
  }
  value = zb_decoder_option_value(decoder, "display_trigger_level");
  if (value && g_variant_is_of_type(value, G_VARIANT_TYPE_DOUBLE)) config.level = g_variant_get_double(value);
  value = zb_decoder_option_value(decoder, "display_trigger_position");
  if (value && g_variant_is_of_type(value, G_VARIANT_TYPE_INT64)) config.display_position_percent = static_cast<int>(g_variant_get_int64(value));
  config.display_position_percent = std::clamp(config.display_position_percent, 0, 100);
  return true;
}

bool DecoderStack::find_analog_display_trigger(uint64_t &sample_position, DecoderAnalogTriggerConfig *config_out) const {
  DecoderAnalogTriggerConfig config;
  if (!get_analog_display_trigger_config(config)) return false;
  std::shared_ptr<DecoderAnalogData> channel_data;
  for (const auto &data : analog_data_copy()) {
    if (data && data->channel() == config.channel) { channel_data = data; break; }
  }
  if (!channel_data) return false;
  auto read_view = channel_data->read_samples();
  const auto &samples = read_view.samples();
  if (samples.size() < 2) return false;
  const uint64_t range_start = samples.front().start_sample;
  const uint64_t range_end = samples.back().start_sample;
  const uint64_t target = range_start + (range_end - range_start) * static_cast<uint64_t>(config.display_position_percent) / 100U;
  bool found = false;
  uint64_t best_sample = 0;
  uint64_t best_distance = std::numeric_limits<uint64_t>::max();
  for (size_t i = 1; i < samples.size(); ++i) {
    const auto &previous = samples[i - 1];
    const auto &current = samples[i];
    if (current.start_sample <= previous.start_sample) continue;
    const double previous_value = channel_data->engineering_value(previous.value);
    const double current_value = channel_data->engineering_value(current.value);
    const bool rising = previous_value < config.level && current_value >= config.level;
    const bool falling = previous_value > config.level && current_value <= config.level;
    const bool matches = config.edge == DecoderAnalogTriggerEdge::Rising ? rising
                         : config.edge == DecoderAnalogTriggerEdge::Falling ? falling : (rising || falling);
    if (!matches) continue;
    double fraction = 0.0;
    const double delta = current_value - previous_value;
    if (std::isfinite(delta) && std::abs(delta) > 1e-20)
      fraction = std::clamp((config.level - previous_value) / delta, 0.0, 1.0);
    const double interpolated = static_cast<double>(previous.start_sample) + fraction * static_cast<double>((current.start_sample - previous.start_sample));
    const uint64_t crossing = interpolated <= 0.0 ? 0U : static_cast<uint64_t>(std::llround(interpolated));
    const uint64_t distance = crossing > target ? crossing - target : target - crossing;
    if (!found || distance < best_distance) { found = true; best_sample = crossing; best_distance = distance; }
  }
  if (!found) return false;
  sample_position = best_sample;
  if (config_out) *config_out = config;
  return true;
}

void DecoderStack::frame_ended() {
  _options_changed = true;

  if (_host) {
    const uint64_t limit = _host->get_ring_sample_count();
    const uint64_t last_samples = limit > 0 ? limit - 1 : 0;

    for (auto &up : _stack) {
      auto dec = up.get();
      uint64_t start = dec->decode_start();
      uint64_t end = dec->decode_end();

      if (start > last_samples) {
        start = 0;
      }

      if (end != 0 && end > last_samples) {
        end = last_samples;
      }

      dec->set_decode_region(start, end);
    }
  }
}

int DecoderStack::list_rows_size() {
  std::shared_lock<std::shared_mutex> lock(_rows_mutex);
  int rows_size = 0;
  for (auto i = _rows.begin(); i != _rows.end(); i++) {
    auto iter = _rows_lshow.find((*i).first);
    if (iter != _rows_lshow.end() && (*iter).second)
      rows_size++;
  }
  return rows_size;
}

bool DecoderStack::options_changed() { return _options_changed; }

void DecoderStack::set_options_changed(bool changed) {
  _options_changed = changed;
}

bool DecoderStack::out_of_memory() { return _no_memory; }

void DecoderStack::set_mark_index(int64_t index) { _mark_index = index; }

int64_t DecoderStack::get_mark_index() { return _mark_index; }

const char *DecoderStack::get_root_decoder_id() {
  if (_stack.size() > 0) {
    decode::Decoder *dec = _stack.front().get();
    return dec->decoder()->id;
  }
  return nullptr;
}

} // namespace data
} // namespace pv
