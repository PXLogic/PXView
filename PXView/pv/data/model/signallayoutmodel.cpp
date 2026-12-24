/*
 * This file is part of the PXView project.
 * PXView is based on DSView.
 * PXView is based on PulseView.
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
 * along with this program; if not, write to the Free Software Foundation,
 * Inc., 51 Franklin Street, Fifth Floor, Boston, MA  02110-1301 USA
 */

#include "pv/data/model/signallayoutmodel.h"

#include <libsigrok/libsigrok.h>

namespace pv {
namespace data {

SignalLayoutModel::SignalLayoutModel() {}

void SignalLayoutModel::clear() {
  _channels.clear();
  _decoders.clear();
}

void SignalLayoutModel::import_channel_state(const ChannelLayoutKey &key,
                                             const ChannelLayoutState &state) {
  _channels[key] = state;
}

void SignalLayoutModel::import_decoder_layout(const DecoderLayoutMap &layout) {
  _decoders = layout;
}

bool SignalLayoutModel::channel_state(const ChannelLayoutKey &key,
                                      ChannelLayoutState *out) const {
  const auto it = _channels.find(key);
  if (it == _channels.end())
    return false;
  if (out)
    *out = it->second;
  return true;
}

bool SignalLayoutModel::decoder_state(int decoder_index,
                                      DecoderLayoutState *out) const {
  const auto it = _decoders.find(decoder_index);
  if (it == _decoders.end())
    return false;
  if (out)
    *out = it->second;
  return true;
}

bool SignalLayoutModel::channel_key_for(const SignalOrderEntry &entry,
                                        ChannelLayoutKey &key) {
  switch (entry.kind) {
  case SignalKind::Logic:
    key = ChannelLayoutKey{SR_CHANNEL_LOGIC, entry.channel_index};
    return true;
  case SignalKind::Analog:
    key = ChannelLayoutKey{SR_CHANNEL_ANALOG, entry.channel_index};
    return true;
  case SignalKind::Dso:
    key = ChannelLayoutKey{SR_CHANNEL_DSO, entry.channel_index};
    return true;
  default:
    return false;
  }
}

void SignalLayoutModel::normalize(std::vector<SignalOrderEntry> &entries,
                                  bool anchor_default_decoders) {
  // 1) 模型是权威：覆盖条目上的镜像顺序；未登记的键允许用显式镜像值播种。
  for (auto &e : entries) {
    ChannelLayoutKey key;
    if (channel_key_for(e, key)) {
      const auto it = _channels.find(key);
      if (it != _channels.end()) {
        e.view_index = it->second.view_index;
      } else if (e.view_index >= 0) {
        ChannelLayoutState st;
        st.view_index = e.view_index;
        _channels.emplace(key, st);
      }
    } else if (e.kind == SignalKind::Decoder) {
      const auto it = _decoders.find(e.channel_index);
      if (it != _decoders.end()) {
        e.view_index = it->second.view_index;
      } else if (e.view_index >= 0) {
        DecoderLayoutState st;
        st.view_index = e.view_index;
        _decoders.emplace(e.channel_index, st);
      }
    }
  }

  // 2) 纯算法（规则只有一处实现，可独立单测）。
  normalize_signal_order(entries, anchor_default_decoders);

  // 3) 规范序号写回模型 —— 唯一权威落点。后续序列化直接读这里，
  //    不存在"文档旧副本覆盖归一化结果"的窗口。
  for (const auto &e : entries) {
    ChannelLayoutKey key;
    if (channel_key_for(e, key)) {
      _channels[key].view_index = e.view_index;
    } else if (e.kind == SignalKind::Decoder) {
      _decoders[e.channel_index].view_index = e.view_index;
    }
  }
}

void SignalLayoutModel::apply_explicit_order(
    const std::vector<SignalOrderEntry> &entries) {
  for (const auto &e : entries) {
    if (e.view_index < 0)
      continue;
    ChannelLayoutKey key;
    if (channel_key_for(e, key)) {
      _channels[key].view_index = e.view_index;
    } else if (e.kind == SignalKind::Decoder) {
      _decoders[e.channel_index].view_index = e.view_index;
    }
  }
}

void SignalLayoutModel::reset_channel_view_indices() {
  for (auto &kv : _channels)
    kv.second.view_index = -1;
}

void SignalLayoutModel::merge_channel_geometry(const ChannelLayoutMap &layout) {
  for (const auto &kv : layout) {
    const auto it = _channels.find(kv.first);
    if (it == _channels.end()) {
      // 首次登记：允许用传入值播种（新键尚无模型顺序）。
      ChannelLayoutState fresh;
      fresh.view_index = kv.second.view_index;
      fresh.v_offset = kv.second.v_offset;
      fresh.own_height = kv.second.own_height;
      _channels.emplace(kv.first, fresh);
    } else {
      // 已登记键：顺序归模型所有，只接收几何镜像。
      it->second.v_offset = kv.second.v_offset;
      it->second.own_height = kv.second.own_height;
    }
  }
}

void SignalLayoutModel::merge_decoder_geometry(const DecoderLayoutMap &layout) {
  for (const auto &kv : layout) {
    const auto it = _decoders.find(kv.first);
    if (it == _decoders.end()) {
      _decoders.emplace(kv.first, kv.second);
    } else {
      it->second.own_height = kv.second.own_height;
    }
  }
}

void SignalLayoutModel::decoder_remove_at(int index) {
  DecoderLayoutMap next;
  for (const auto &[k, v] : _decoders) {
    if (k == index)
      continue;
    next[k > index ? k - 1 : k] = v;
  }
  _decoders.swap(next);
}

void SignalLayoutModel::clear_decoder_layout() {
  _decoders.clear();
}

void SignalLayoutModel::reset_decoder_view_index(int decoder_index) {
  auto it = _decoders.find(decoder_index);
  if (it != _decoders.end())
    it->second.view_index = -1;
}

} // namespace data
} // namespace pv
