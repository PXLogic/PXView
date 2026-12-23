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

#ifndef PXVIEW_PV_VIEW_TRACE_MAKEWAY_H
#define PXVIEW_PV_VIEW_TRACE_MAKEWAY_H

#include <algorithm>
#include <climits>
#include <cstddef>
#include <utility>
#include <vector>

namespace pv {
namespace view {

/**
 * Pure geometry for the channel drag "make-way" preview.
 *
 * Kept header-only and free of any View/QWidget dependency so it can be unit
 * tested directly (see tests/qtest/view/test_make_way_drag_sim.cpp).
 *
 * Every row is an independent drag item: rows may cross each other and group
 * boundaries freely. `group_id` is purely visual — it decides where the
 * production layout inserts the inter-group gap, never which rows move
 * together.
 */
namespace make_way {

/**
 * Immutable row geometry captured when a drag begins.
 *
 * `group_id` controls the visual separator inserted by the production layout.
 * Hidden rows remain in `rows` so committing a drag does not scramble their
 * logical order, but they consume no geometry while hidden.
 */
template <typename Item>
struct DragRow {
  Item item{};
  int center = INT_MAX;
  int height = 0;
  int group_id = -1;
  bool visible = false;
};

template <typename Item>
struct DragSnapshot {
  std::vector<DragRow<Item>> rows;
  Item dragged{};
  int dragged_start_center = INT_MAX;
  int content_top = 0;
  int margin = 0;
  int group_gap = 0;

  bool valid() const {
    return dragged != Item{} && dragged_start_center != INT_MAX &&
           !rows.empty();
  }
};

template <typename Item>
struct DragLayout {
  std::vector<Item> order;
  std::vector<std::pair<Item, int>> targets;
};

/**
 * Compute the drag preview from immutable press-time geometry.
 *
 * Every frame is a pure function of (snapshot, hand_center): the dragged row
 * follows the pointer while every other row is laid out on the original grid,
 * so the column never drifts with the pointer.
 *
 * - Pointer still inside the dragged row's own bounds: keep the original
 *   order (no preview change).
 * - Otherwise: insert the dragged row before the first visible row whose
 *   center is past the pointer (or at it, when dragging down), so rows make
 *   way symmetrically in both directions.
 * - Hidden rows never contribute geometry and never affect the drop point,
 *   but stay in the output order; the committed order remains a complete
 *   permutation of the snapshot.
 * - Group gap is inserted only when two adjacent laid-out rows belong to
 *   different groups and the previous group is not the ungrouped sentinel
 *   (-1), the exact rule production layout applies.
 */
template <typename Item>
inline DragLayout<Item> layout_snapshot(const DragSnapshot<Item> &snapshot,
                                        int hand_center) {
  DragLayout<Item> result;
  if (!snapshot.valid())
    return result;

  const auto visible_row = [](const DragRow<Item> &row) {
    return row.visible && row.center != INT_MAX && row.height > 0;
  };

  const auto dragged_it = std::find_if(
      snapshot.rows.begin(), snapshot.rows.end(),
      [&snapshot](const DragRow<Item> &row) {
        return row.item == snapshot.dragged;
      });
  if (dragged_it == snapshot.rows.end())
    return result;

  const int dragged_top = dragged_it->center - (dragged_it->height + 1) / 2;
  const int dragged_bottom = dragged_it->center + dragged_it->height / 2;
  const bool keep_order =
      !visible_row(*dragged_it) ||
      (hand_center >= dragged_top && hand_center <= dragged_bottom);

  std::vector<DragRow<Item>> ordered;
  ordered.reserve(snapshot.rows.size());
  if (keep_order) {
    ordered = snapshot.rows;
  } else {
    const bool moving_down = hand_center >= snapshot.dragged_start_center;
    const std::ptrdiff_t dragged_index = dragged_it - snapshot.rows.begin();

    std::vector<DragRow<Item>> rest;
    rest.reserve(snapshot.rows.size() - 1);
    std::size_t insert_at = 0;
    for (std::ptrdiff_t i = 0;
         i < static_cast<std::ptrdiff_t>(snapshot.rows.size()); ++i) {
      if (i == dragged_index)
        continue;
      const DragRow<Item> &row = snapshot.rows[i];
      // Hidden rows never affect the drop point; they just stay in the
      // permutation at their original relative position.
      if (visible_row(row) &&
          (row.center < hand_center ||
           (moving_down && row.center == hand_center)))
        insert_at++;
      rest.push_back(row);
    }

    ordered = std::move(rest);
    ordered.insert(ordered.begin() + static_cast<std::ptrdiff_t>(insert_at),
                   *dragged_it);
  }

  result.order.reserve(snapshot.rows.size());
  result.targets.reserve(snapshot.rows.size());

  int cursor = snapshot.content_top;
  bool have_visible = false;
  int current_group_id = -1;
  for (const auto &row : ordered) {
    // Hidden rows keep their position in `order` (so the committed
    // permutation stays complete) but consume no geometry — same rule as
    // layout_time_signals().
    result.order.push_back(row.item);
    if (!visible_row(row))
      continue;
    // Group gap: only where the group id changes between two laid-out rows,
    // and never out of an ungrouped run (group_id == -1) — the exact rule
    // production layout applies.
    if (have_visible && current_group_id != -1 &&
        row.group_id != current_group_id)
      cursor += snapshot.group_gap;
    current_group_id = row.group_id;
    have_visible = true;
    // The dragged row occupies its slot in the cursor walk (the others must
    // make way for it) but emits no target: it follows the cursor.
    if (row.item != snapshot.dragged)
      // 半高用 ceil(h/2) 与生产布局 qRound(x.5) 逐像素同口径：整数除法在
      // 奇数高度上差 1px，预览每帧重发全列目标，会让奇数高度的行每次拖动
      // 都被推 1px（表现为远处通道"稍微上移/下移"）。
      result.targets.emplace_back(row.item, cursor + (row.height + 1) / 2);
    cursor += row.height + 2 * snapshot.margin;
  }

  return result;
}

} // namespace make_way
} // namespace view
} // namespace pv

#endif // PXVIEW_PV_VIEW_TRACE_MAKEWAY_H
