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
 * along with this program; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA  02110-1301 USA
 */

#include "pv/data/model/signal_order.h"

#include <algorithm>
#include <map>

namespace pv {
namespace data {

namespace {

bool by_type_then_index(const SignalOrderEntry &a,
                        const SignalOrderEntry &b) {
  const int pa = static_cast<int>(a.kind);
  const int pb = static_cast<int>(b.kind);
  if (pa != pb)
    return pa < pb;
  return a.channel_index < b.channel_index;
}

bool has_shared_bound(const std::set<int> &a, const std::set<int> &b) {
  if (a.empty() || b.empty())
    return false;
  for (int idx : a)
    if (b.count(idx))
      return true;
  return false;
}

struct GroupDraft {
  std::vector<int> members; // entries 下标
  int min_view = 0;
  int max_view = 0;
  // 组内逻辑通道 channel_index + 已并入解码行的绑定通道：用于判断后续解码行
  // 是否与该组相关（例如共享绑定通道的第二个解码行紧跟第一个之后）。
  std::set<int> linked_logic;
};

} // namespace

void normalize_signal_order(std::vector<SignalOrderEntry> &entries,
                            bool anchor_default_decoders) {
  const size_t n = entries.size();
  if (n == 0)
    return;

  std::vector<size_t> explicit_idx;
  std::vector<size_t> unset_idx;
  std::vector<bool> default_decoders(n, false);
  explicit_idx.reserve(n);
  unset_idx.reserve(n);

  for (size_t i = 0; i < n; i++) {
    if (entries[i].view_index >= 0) {
      explicit_idx.push_back(i);
    } else {
      unset_idx.push_back(i);
      // 只有“尚无显式顺序”的解码行才默认锚定绑定通道；一旦拖动/恢复配置
      // 写入 view_index，就永远走显式分支，不会被拉回。
      if (entries[i].kind == SignalKind::Decoder)
        default_decoders[i] = true;
    }
  }

  // 1) 显式顺序：按 view_index，冲突时按类型优先级 + channel_index（稳定）
  std::stable_sort(explicit_idx.begin(), explicit_idx.end(),
                   [&entries](size_t ia, size_t ib) {
                     const auto &a = entries[ia];
                     const auto &b = entries[ib];
                     if (a.view_index != b.view_index)
                       return a.view_index < b.view_index;
                     return by_type_then_index(a, b);
                   });

  // 2) 无顺序：按类型优先级 + channel_index（稳定）
  std::stable_sort(unset_idx.begin(), unset_idx.end(),
                   [&entries](size_t ia, size_t ib) {
                     return by_type_then_index(entries[ia], entries[ib]);
                   });

  std::vector<size_t> sorted;
  sorted.reserve(n);
  sorted.insert(sorted.end(), explicit_idx.begin(), explicit_idx.end());
  sorted.insert(sorted.end(), unset_idx.begin(), unset_idx.end());

  // 3) 新解码行默认锚定到绑定逻辑通道中位置最靠后的那条之后
  bool any_default_decoder = false;
  for (bool flag : default_decoders)
    if (flag) {
      any_default_decoder = true;
      break;
    }

  if (any_default_decoder && anchor_default_decoders) {
    // 逻辑通道在 sorted 中的位置：channel_index -> sorted 下标
    std::map<int, size_t> logic_pos;
    for (size_t pos = 0; pos < sorted.size(); pos++) {
      const auto &e = entries[sorted[pos]];
      if (e.kind == SignalKind::Logic)
        logic_pos[e.channel_index] = pos;
    }

    std::map<size_t, std::vector<size_t>> decoders_by_anchor;
    std::vector<size_t> unanchored;
    for (size_t idx : sorted) {
      if (!default_decoders[idx])
        continue;
      const auto &bound = entries[idx].bound_logic;
      size_t best_pos = 0;
      bool found = false;
      for (int ch : bound) {
        auto it = logic_pos.find(ch);
        if (it != logic_pos.end() && (!found || it->second > best_pos)) {
          found = true;
          best_pos = it->second;
        }
      }
      if (found)
        decoders_by_anchor[best_pos].push_back(idx);
      else
        unanchored.push_back(idx);
    }

    std::vector<size_t> reordered;
    reordered.reserve(sorted.size());
    for (size_t pos = 0; pos < sorted.size(); pos++) {
      const size_t idx = sorted[pos];
      if (default_decoders[idx])
        continue; // 由锚点位置统一插回
      reordered.push_back(idx);
      auto it = decoders_by_anchor.find(pos);
      if (it != decoders_by_anchor.end())
        for (size_t d : it->second)
          reordered.push_back(d);
    }
    // 无有效锚点的新解码行排到末尾（保持相对顺序）
    for (size_t d : unanchored)
      reordered.push_back(d);
    sorted.swap(reordered);
  }

  // 4) 回写顺序与连续 view_index；entries 原地按最终顺序重排
  std::vector<SignalOrderEntry> result;
  result.reserve(n);
  for (size_t i = 0; i < sorted.size(); i++) {
    SignalOrderEntry e = entries[sorted[i]];
    e.view_index = static_cast<int>(i);
    result.push_back(std::move(e));
  }
  entries.swap(result);
}

std::vector<std::vector<int>> compute_signal_group_members(
    const std::vector<SignalOrderEntry> &entries) {
  std::vector<int> logic;
  std::vector<int> decoders;
  for (int i = 0; i < static_cast<int>(entries.size()); i++) {
    if (entries[i].kind == SignalKind::Logic)
      logic.push_back(i);
    else if (entries[i].kind == SignalKind::Decoder)
      decoders.push_back(i);
  }

  const auto order_key = [&entries](int ia, int ib) {
    const auto &a = entries[ia];
    const auto &b = entries[ib];
    if (a.view_index != b.view_index)
      return a.view_index < b.view_index;
    return a.channel_index < b.channel_index;
  };
  std::stable_sort(logic.begin(), logic.end(), order_key);
  std::stable_sort(decoders.begin(), decoders.end(), order_key);

  std::vector<GroupDraft> drafts;

  // 1) 逻辑通道按 view_index 连续段分组
  for (int idx : logic) {
    const auto &e = entries[idx];
    if (drafts.empty() ||
        e.view_index != drafts.back().max_view + 1) {
      GroupDraft g;
      g.members.push_back(idx);
      g.min_view = g.max_view = e.view_index;
      g.linked_logic.insert(e.channel_index);
      drafts.push_back(std::move(g));
    } else {
      GroupDraft &g = drafts.back();
      g.members.push_back(idx);
      g.max_view = e.view_index;
      g.linked_logic.insert(e.channel_index);
    }
  }

  // 2) 解码行：与包含其绑定通道的组紧邻时并入，否则独立成组
  for (int idx : decoders) {
    const auto &e = entries[idx];
    const int dv = e.view_index;

    int target = -1;
    // 优先向前找紧邻组（默认锚定位置：紧跟绑定通道之后）
    for (int g = 0; g < static_cast<int>(drafts.size()); g++) {
      if (drafts[g].max_view == dv - 1 &&
          has_shared_bound(drafts[g].linked_logic, e.bound_logic)) {
        target = g;
        break;
      }
    }
    // 其次向后找紧邻组（解码行被拖到绑定通道所在组正上方）
    if (target < 0) {
      for (int g = 0; g < static_cast<int>(drafts.size()); g++) {
        if (drafts[g].min_view == dv + 1 &&
            has_shared_bound(drafts[g].linked_logic, e.bound_logic)) {
          target = g;
          break;
        }
      }
    }

    if (target >= 0) {
      GroupDraft &g = drafts[target];
      g.members.push_back(idx);
      g.min_view = std::min(g.min_view, dv);
      g.max_view = std::max(g.max_view, dv);
      g.linked_logic.insert(e.bound_logic.begin(), e.bound_logic.end());
    } else {
      GroupDraft g;
      g.members.push_back(idx);
      g.min_view = g.max_view = dv;
      g.linked_logic = e.bound_logic;
      drafts.push_back(std::move(g));
    }
  }

  std::vector<std::vector<int>> groups;
  groups.reserve(drafts.size());
  for (auto &g : drafts)
    groups.push_back(std::move(g.members));
  return groups;
}

} // namespace data
} // namespace pv
