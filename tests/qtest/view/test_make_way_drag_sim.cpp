// 让位拖动"整列平移"复现器：按生产代码的**真实调用顺序**逐帧模拟一次拖动，
// 逐帧检查每个通道的目标坐标，用于锁死快照事务模型的两条跨帧行为：
//
//   1. 锚点恒定 —— 所有目标都从按下时捕获的 content_top 推导，无论手移到哪，
//      整列绝不跟着手指平移；
//   2. 被拖项空出的槽位由邻居接管 —— 这是"真的发生让位"的判据。
//
// 与 test_v_offset_animation 的区别：那个测 Trace 双层 y 坐标原语；本文件测
// make_way::layout_snapshot 的**几何语义**（分组间距、真实高度、隐藏行、
// 单行独立排序），外加跨帧仿真。

#include <QtTest/QtTest>

#include <algorithm>
#include <cstdint>
#include <vector>

#include "pv/view/trace/make_way.h"

using pv::view::make_way::DragRow;
using pv::view::make_way::DragSnapshot;

namespace {

const int kH = 40;
const int kMargin = 7;
const int kTop = 7;
// 生产槽距 pitch = 通道高 + 2*SignalMargin。
const int kPitch = kH + 2 * kMargin;

/**
 * 造 n 个等高未分组行，中心依次落在 kTop+h/2, +kPitch, …，返回快照。
 *
 * 生产语义（begin_trace_drag）：未分组行的 group_id 一律是 -1（同值）；
 * item id 从 1 起 —— 0 会被 DragSnapshot::valid() 的 Item{} 哨兵当成
 * "未设置"。
 */
DragSnapshot<int> make_snapshot(int n, int dragged_index) {
  DragSnapshot<int> snapshot;
  for (int i = 0; i < n; i++) {
    DragRow<int> row;
    row.item = i + 1;
    row.center = kTop + kH / 2 + i * kPitch;
    row.height = kH;
    row.group_id = -1; // 未分组：共享 -1，不触发组间距
    row.visible = true;
    snapshot.rows.push_back(row);
  }
  snapshot.dragged = dragged_index + 1;
  snapshot.dragged_start_center =
      snapshot.rows[dragged_index].center;
  snapshot.content_top = kTop;
  snapshot.margin = kMargin;
  snapshot.group_gap = 15;
  return snapshot;
}

} // namespace

class TestMakeWayDragSim : public QObject {
  Q_OBJECT

private slots:
  // ---- 跨帧仿真：锚点恒定 + 邻居接管空槽 -------------------------------

  void SimDraggingTopRowDownward() {
    const auto snapshot = make_snapshot(4, 0);

    // 逐帧 mouseMoveEvent：手从原槽逐格下移（量化坐标），每帧都从
    // **同一个不可变快照**重算 —— 生产中 animate_make_way_for_drag 就是
    // 每个量化步调一次 layout_snapshot(_drag_snapshot, y_snap)。
    std::vector<int> first_targets;
    for (int step = 1; step <= 3; step++) {
      const int hand = kTop + kH / 2 + step * kPitch;
      const auto layout = pv::view::make_way::layout_snapshot(snapshot, hand);
      QCOMPARE(layout.order.size(), std::size_t(4));

      // 被拖项不拿目标（跟手），其余行目标全部落在固定网格上。
      int seen = 0;
      for (const auto &t : layout.targets) {
        QVERIFY(t.first != snapshot.dragged);
        const int slot = (t.second - kTop - kH / 2) / kPitch;
        QCOMPARE((t.second - kTop - kH / 2) % kPitch, 0); // 固定网格 → 无整列平移
        QVERIFY(slot >= 0);
        seen++;
      }
      QCOMPARE(seen, 3);
      if (step == 1) {
        for (const auto &t : layout.targets)
          first_targets.push_back(t.second);
      }
    }

    // 最终帧：被拖项排到最后，其原占的 0 号槽由邻居接管。
    const auto final_layout =
        pv::view::make_way::layout_snapshot(snapshot, kTop + kH / 2 + 3 * kPitch);
    QCOMPARE(final_layout.order[0], 2);
    QCOMPARE(final_layout.order[3], 1);
    // 第一帧之后邻居进入 0 号槽且不再离开：锚点恒定的直接推论。
    QCOMPARE(first_targets[0], kTop + kH / 2);
  }

  void SimDraggingBottomRowUpward() {
    const auto snapshot = make_snapshot(4, 3);

    // 反向场景：从最底往上拖。旧实现的 stable_sort 插入序在这个方向必错
    // （邻居不让位）；快照模型必须两个方向对称。
    for (int step = 1; step <= 3; step++) {
      const int hand = kTop + kH / 2 + (3 - step) * kPitch;
      const auto layout = pv::view::make_way::layout_snapshot(snapshot, hand);
      QCOMPARE(layout.order.size(), std::size_t(4));
      for (const auto &t : layout.targets) {
        QVERIFY(t.first != snapshot.dragged);
        QCOMPARE((t.second - kTop - kH / 2) % kPitch, 0);
        QVERIFY(t.second >= kTop + kH / 2); // 整列未被向上拽走
      }
    }

    // 最终帧：被拖项占据 0 号槽，其余三行依次下移一格。
    const auto final_layout =
        pv::view::make_way::layout_snapshot(snapshot, kTop + kH / 2);
    QCOMPARE(final_layout.order[0], 4);
    QCOMPARE(final_layout.order[1], 1);
    std::vector<int> centers;
    for (const auto &t : final_layout.targets)
      centers.push_back(t.second);
    std::sort(centers.begin(), centers.end());
    QCOMPARE(centers[0], kTop + kH / 2 + kPitch); // 0 号槽让给了被拖项
  }

  // ---- 快照几何语义 -----------------------------------------------------

  void VariableHeightRowsPreserveGroupGap() {
    DragSnapshot<int> snapshot;
    snapshot.rows = {
        DragRow<int>{1, 27, 40, 0, true},
        DragRow<int>{2, 101, 80, 0, true},
        DragRow<int>{3, 185, 30, 1, true},
    };
    snapshot.dragged = 1;
    snapshot.dragged_start_center = 27;
    snapshot.content_top = 7;
    snapshot.margin = 7;
    snapshot.group_gap = 15;

    const auto layout = pv::view::make_way::layout_snapshot(snapshot, 101);
    QCOMPARE(layout.order.size(), std::size_t(3));
    QCOMPARE(layout.order[0], 2);
    QCOMPARE(layout.order[1], 1);
    QCOMPARE(layout.order[2], 3);
    QCOMPARE(layout.targets.size(), std::size_t(2));
    QCOMPARE(layout.targets[0].first, 2);
    QCOMPARE(layout.targets[0].second, 47);
    QCOMPARE(layout.targets[1].first, 3);
    QCOMPARE(layout.targets[1].second, 185);
  }

  void CrossingBoundaryMovesOnlyDraggedRow() {
    DragSnapshot<int> snapshot;
    snapshot.rows = {
        DragRow<int>{1, 27, 40, 0, true},
        DragRow<int>{2, 101, 80, 0, true},
        DragRow<int>{3, 185, 30, 1, true},
    };
    snapshot.dragged = 1;
    snapshot.dragged_start_center = 27;
    snapshot.content_top = 7;
    snapshot.margin = 7;
    snapshot.group_gap = 15;

    const auto layout = pv::view::make_way::layout_snapshot(snapshot, 250);
    QCOMPARE(layout.order.size(), std::size_t(3));
    // 只移动被拖行：其余行保持原序并依次前移让位。
    QCOMPARE(layout.order[0], 2);
    QCOMPARE(layout.order[1], 3);
    QCOMPARE(layout.order[2], 1);
    QCOMPARE(layout.targets.size(), std::size_t(2));
    QCOMPARE(layout.targets[0].first, 2);
    QCOMPARE(layout.targets[0].second, 47);
    QCOMPARE(layout.targets[1].first, 3);
    QCOMPARE(layout.targets[1].second, 131);
  }

  void UngroupedRowsDoNotGainGroupGap() {
    DragSnapshot<int> snapshot;
    snapshot.rows = {
        DragRow<int>{1, 27, 40, -1, true},
        DragRow<int>{2, 81, 40, -2, true},
        DragRow<int>{3, 135, 40, -3, true},
    };
    snapshot.dragged = 2;
    snapshot.dragged_start_center = 81;
    snapshot.content_top = 7;
    snapshot.margin = 7;
    snapshot.group_gap = 15;

    const auto layout = pv::view::make_way::layout_snapshot(snapshot, 135);
    QCOMPARE(layout.order.size(), std::size_t(3));
    QCOMPARE(layout.order[0], 1);
    QCOMPARE(layout.order[1], 3);
    QCOMPARE(layout.order[2], 2);
    QCOMPARE(layout.targets.size(), std::size_t(2));
    QCOMPARE(layout.targets[0].first, 1);
    QCOMPARE(layout.targets[0].second, 27);
    QCOMPARE(layout.targets[1].first, 3);
    QCOMPARE(layout.targets[1].second, 81);
  }

  void SingleGroupAllowsEdgeOvershoot() {
    DragSnapshot<int> snapshot;
    snapshot.rows = {
        DragRow<int>{1, 27, 40, 0, true},
        DragRow<int>{2, 81, 40, 0, true},
        DragRow<int>{3, 135, 40, 0, true},
    };
    snapshot.dragged = 3;
    snapshot.dragged_start_center = 135;
    snapshot.content_top = 7;
    snapshot.margin = 7;
    snapshot.group_gap = 15;

    const auto layout = pv::view::make_way::layout_snapshot(snapshot, -100);
    QCOMPARE(layout.order.size(), std::size_t(3));
    QCOMPARE(layout.order[0], 3);
    QCOMPARE(layout.order[1], 1);
    QCOMPARE(layout.order[2], 2);
  }

  void HiddenRowsRemainInCommittedPermutation() {
    DragSnapshot<int> snapshot;
    snapshot.rows = {
        DragRow<int>{1, 27, 40, 0, true},
        DragRow<int>{2, INT_MAX, 40, 0, false},
        DragRow<int>{3, 81, 40, 0, true},
    };
    snapshot.dragged = 3;
    snapshot.dragged_start_center = 81;
    snapshot.content_top = 7;
    snapshot.margin = 7;
    snapshot.group_gap = 15;

    const auto layout = pv::view::make_way::layout_snapshot(snapshot, 20);
    QCOMPARE(layout.order.size(), std::size_t(3));
    QCOMPARE(layout.order[0], 3);
    QCOMPARE(layout.order[1], 1);
    QCOMPARE(layout.order[2], 2);
    QCOMPARE(layout.targets.size(), std::size_t(1));
    QCOMPARE(layout.targets[0].first, 1);
    QCOMPARE(layout.targets[0].second, 81);
  }

  void MovingBottomRowUpward() {
    DragSnapshot<int> snapshot;
    snapshot.rows = {
        DragRow<int>{1, 27, 40, 0, true},
        DragRow<int>{2, 81, 40, 0, true},
        DragRow<int>{3, 150, 40, 1, true},
    };
    snapshot.dragged = 3;
    snapshot.dragged_start_center = 150;
    snapshot.content_top = 7;
    snapshot.margin = 7;
    snapshot.group_gap = 15;

    const auto layout = pv::view::make_way::layout_snapshot(snapshot, 0);
    QCOMPARE(layout.order.size(), std::size_t(3));
    QCOMPARE(layout.order[0], 3);
    QCOMPARE(layout.order[1], 1);
    QCOMPARE(layout.order[2], 2);
  }

  void NonContiguousGroupIdsAreNotSilentlyMerged() {
    DragSnapshot<int> snapshot;
    snapshot.rows = {
        DragRow<int>{1, 27, 40, 0, true},
        DragRow<int>{2, 81, 40, 1, true},
        DragRow<int>{3, 135, 40, 0, true},
    };
    snapshot.dragged = 2;
    snapshot.dragged_start_center = 81;
    snapshot.content_top = 7;
    snapshot.margin = 7;
    snapshot.group_gap = 15;

    const auto layout = pv::view::make_way::layout_snapshot(snapshot, 81);
    QCOMPARE(layout.order.size(), std::size_t(3));
    QCOMPARE(layout.order[0], 1);
    QCOMPARE(layout.order[1], 2);
    QCOMPARE(layout.order[2], 3);
  }

  /**
   * 回归：落位触发点必须跟随**被拖行**的中心，而不是任何块几何中心。
   * 几何：组 A={1,2}，组 B={3}，组间距 15：
   *   row1 c27, row2 c81, row3 c150
   */
  void DraggedRowTriggerFollowsHand() {
    DragSnapshot<int> snapshot;
    snapshot.rows = {
        DragRow<int>{1, 27, 40, 0, true},
        DragRow<int>{2, 81, 40, 0, true},
        DragRow<int>{3, 150, 40, 1, true},
    };
    snapshot.dragged = 1;
    snapshot.dragged_start_center = 27;
    snapshot.content_top = 7;
    snapshot.margin = 7;
    snapshot.group_gap = 15;

    // 手在 row2 中心之下、row3 中心之上：只交换 1 与 2。
    for (int hand = 110; hand <= 149; hand++) {
      const auto layout = pv::view::make_way::layout_snapshot(snapshot, hand);
      QCOMPARE(layout.order[0], 2);
      QCOMPARE(layout.order[1], 1);
      QCOMPARE(layout.order[2], 3);
    }
    // 手越过 row3 中心：1 落到末尾，2/3 依次前移。
    const auto moved = pv::view::make_way::layout_snapshot(snapshot, 150);
    QCOMPARE(moved.order[0], 2);
    QCOMPARE(moved.order[1], 3);
    QCOMPARE(moved.order[2], 1);
  }

  /** 对称场景：拖住底行向上，交换时机同样由被拖行中心与手的位置决定。 */
  void DraggedRowUpwardTriggerFollowsHand() {
    DragSnapshot<int> snapshot;
    snapshot.rows = {
        DragRow<int>{1, 27, 40, 1, true},
        DragRow<int>{2, 96, 40, 0, true},
        DragRow<int>{3, 150, 40, 0, true},
        DragRow<int>{4, 205, 40, 2, true},
    };
    snapshot.dragged = 3;
    snapshot.dragged_start_center = 150;
    snapshot.content_top = 7;
    snapshot.margin = 7;
    snapshot.group_gap = 15;

    // 手越过 row2 中心(96)之前：3 只越过 2，排在 1 与 2 之间。
    for (int hand = 30; hand <= 75; hand++) {
      const auto layout = pv::view::make_way::layout_snapshot(snapshot, hand);
      QCOMPARE(layout.order[0], 1);
      QCOMPARE(layout.order[1], 3);
      QCOMPARE(layout.order[2], 2);
      QCOMPARE(layout.order[3], 4);
    }
    // 手越过 row1 中心(27)之前：3 落到最前，其余保持原序。
    const auto moved = pv::view::make_way::layout_snapshot(snapshot, 20);
    QCOMPARE(moved.order[0], 3);
    QCOMPARE(moved.order[1], 1);
    QCOMPARE(moved.order[2], 2);
    QCOMPARE(moved.order[3], 4);
  }

  /**
   * 跨组场景：组 A={1,2,3,4,5}，组 B={6}（"12345--6"）。把 1 向下拖过 6，
   * 结果必须是 "23456--1"：只有 1 移动，其余行保序让位，6 仍紧随 5。
   */
  void CrossingGroupBoundaryMovesOnlyDraggedRow() {
    DragSnapshot<int> snapshot;
    snapshot.rows = {
        DragRow<int>{1, 27, 40, 0, true},
        DragRow<int>{2, 81, 40, 0, true},
        DragRow<int>{3, 135, 40, 0, true},
        DragRow<int>{4, 189, 40, 0, true},
        DragRow<int>{5, 243, 40, 0, true},
        DragRow<int>{6, 312, 40, 1, true},
    };
    snapshot.dragged = 1;
    snapshot.dragged_start_center = 27;
    snapshot.content_top = 7;
    snapshot.margin = 7;
    snapshot.group_gap = 15;

    // 手越过 row6 中心(312)：1 落到末尾，其余依次前移。
    const auto crossed = pv::view::make_way::layout_snapshot(snapshot, 320);
    QCOMPARE(crossed.order[0], 2);
    QCOMPARE(crossed.order[1], 3);
    QCOMPARE(crossed.order[2], 4);
    QCOMPARE(crossed.order[3], 5);
    QCOMPARE(crossed.order[4], 6);
    QCOMPARE(crossed.order[5], 1);
    for (const auto &t : crossed.targets) {
      if (t.first == 2)
        QCOMPARE(t.second, 27);
      if (t.first == 6)
        QCOMPARE(t.second, 258);
    }

    // 手在组 A 之下、组 B 中心之上（组间空隙）：1 已到 5 之后、6 之前。
    const auto gap = pv::view::make_way::layout_snapshot(snapshot, 280);
    QCOMPARE(gap.order[0], 2);
    QCOMPARE(gap.order[4], 1);
    QCOMPARE(gap.order[5], 6);
  }

  /**
   * 回归：奇数高度行的预览目标必须与生产布局 qRound(x.5) 逐像素同口径。
   * 旧实现用整数除法 h/2（向下截断），奇数高度差 1px——预览每帧重发全列
   * 目标，导致远处奇数高度的行每次拖动都被推 1px。
   *
   * 生产几何（margin=7，从顶边 14 起堆叠）：h41 中心 = 顶 + 21，h40 中心 =
   * 顶 + 20；顶边 = 中心 - ceil(h/2)。
   */
  void OddHeightRowsMatchProductionRounding() {
    DragSnapshot<int> snapshot;
    snapshot.rows = {
        DragRow<int>{1, 35, 41, -1, true},   // 顶 14，中心 14+21
        DragRow<int>{2, 89, 40, -1, true},   // 顶 69，中心 69+20
        DragRow<int>{3, 144, 41, -1, true},  // 顶 123，中心 123+21
    };
    snapshot.dragged = 3;
    snapshot.dragged_start_center = 144;
    snapshot.content_top = 14;
    snapshot.margin = 7;
    snapshot.group_gap = 15;

    const auto layout = pv::view::make_way::layout_snapshot(snapshot, 144);
    QCOMPARE(layout.order.size(), std::size_t(3));
    QCOMPARE(layout.targets.size(), std::size_t(2));
    for (const auto &t : layout.targets) {
      if (t.first == 1)
        QCOMPARE(t.second, 35);
      else if (t.first == 2)
        QCOMPARE(t.second, 89);
      else
        QFAIL("unexpected target row");
    }
  }

  void VisualGroupDoesNotForceOrdinaryRowsToMoveTogether() {
    DragSnapshot<int> snapshot;
    snapshot.rows = {
        // Same visual group: ordinary rows stay independently draggable.
        DragRow<int>{1, 27, 40, 0, true},
        DragRow<int>{2, 81, 40, 0, true},
        DragRow<int>{3, 150, 40, 1, true},
    };
    snapshot.dragged = 1;
    snapshot.dragged_start_center = 27;
    snapshot.content_top = 7;
    snapshot.margin = 7;
    snapshot.group_gap = 15;

    const auto layout = pv::view::make_way::layout_snapshot(snapshot, 81);
    QCOMPARE(layout.order.size(), std::size_t(3));
    QCOMPARE(layout.order[0], 2);
    QCOMPARE(layout.order[1], 1);
    QCOMPARE(layout.order[2], 3);
    QCOMPARE(layout.targets.size(), std::size_t(2));
    QCOMPARE(layout.targets[0].first, 2);
    QCOMPARE(layout.targets[0].second, 27);
    QCOMPARE(layout.targets[1].first, 3);
    QCOMPARE(layout.targets[1].second, 150);
  }
};

QTEST_MAIN(TestMakeWayDragSim)
#include "test_make_way_drag_sim.moc"
