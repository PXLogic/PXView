/*
 * test_signal_order.cpp — 通道显示顺序归一化 / 信号分组算法回归测试
 *
 * 背景（Issue #25 反复回归点）
 * ----------------------------
 * 为了让解码行能独立拖动到顶部（不受绑定通道硬块限制），排序曾两次出现
 * 方向性回归：
 *   1) 移除硬块时把"新解码行默认锚定到绑定通道之后"一起删了 → 新加的解码
 *      行被按类型优先级排到列表末尾；
 *   2) 把"解码行与绑定通道同组"改成"每条解码行独立成组" → 新加的解码行
 *      不再自动归类到绑定通道的卡片里。
 * 这两个行为都只发生在 ViewSignalSync 对 Trace* 的遍历里，过去没有单测；
 * 现在把算法抽到 signal_order.cpp（纯数据、零 Trace/QWidget 依赖），本文件
 * 用 SignalOrderEntry 直接锁死规则：
 *
 *   归一化：
 *     - 显式 view_index (>=0) 永远按 view_index 排在前（拖动/保存权威）；
 *     - 无显式 view_index 的新轨道按类型 + channel_index 排在后；
 *     - 其中新解码行只锚定到其绑定逻辑通道中位置最靠后的那条之后；
 *     - 一旦解码行有显式 view_index（被拖动/配置恢复），锚定不再生效；
 *     - 归一化幂等；结果恒为 0..n-1 排列。
 *
 *   分组：
 *     - 逻辑通道按 view_index 连续段分组；
 *     - 解码行与包含其绑定通道的组紧邻（前/后）时并入该组（自动归类），
 *       连续多个绑定相同的解码行依次并入；
 *     - 否则独立成组；组内 view_index 恒连续（不变量 2）。
 *
 * 依赖：仅 signal_order.cpp（标准库）+ QtTest。
 */

#include <QtTest/QtTest>

#include <algorithm>
#include <initializer_list>
#include <set>
#include <vector>

#include "pv/data/model/signal_order.h"

using pv::data::compute_signal_group_members;
using pv::data::normalize_signal_order;
using pv::data::SignalKind;
using pv::data::SignalOrderEntry;

namespace {

SignalOrderEntry make_logic(int ch, int view_index = -1) {
  SignalOrderEntry e;
  e.kind = SignalKind::Logic;
  e.channel_index = ch;
  e.view_index = view_index;
  return e;
}

SignalOrderEntry make_analog(int ch, int view_index = -1) {
  SignalOrderEntry e;
  e.kind = SignalKind::Analog;
  e.channel_index = ch;
  e.view_index = view_index;
  return e;
}

SignalOrderEntry make_decoder(int ch, int view_index,
                              std::initializer_list<int> bound) {
  SignalOrderEntry e;
  e.kind = SignalKind::Decoder;
  e.channel_index = ch;
  e.view_index = view_index;
  e.bound_logic = std::set<int>(bound);
  return e;
}

// 统一给每个 entry 打上输入下标作为不透明 id，便于重排后追踪原始条目。
std::vector<SignalOrderEntry> indexed(std::vector<SignalOrderEntry> entries) {
  for (size_t i = 0; i < entries.size(); i++)
    entries[i].id = i;
  return entries;
}

void append_entry(std::vector<SignalOrderEntry> &entries,
                  SignalOrderEntry e) {
  e.id = entries.size();
  entries.push_back(std::move(e));
}

std::vector<size_t> order_of_ids(const std::vector<SignalOrderEntry> &entries) {
  std::vector<size_t> ids;
  ids.reserve(entries.size());
  for (const auto &e : entries)
    ids.push_back(e.id);
  return ids;
}

SignalOrderEntry by_id(const std::vector<SignalOrderEntry> &entries,
                       size_t id) {
  for (const auto &e : entries)
    if (e.id == id)
      return e;
  return SignalOrderEntry();
}

// 不变量 1：所有 view_index 必须是 0..n-1 的排列，且 entries 顺序与
// view_index 严格递增一致（entries 已按最终顺序重排）。
bool order_and_indices_consistent(const std::vector<SignalOrderEntry> &entries) {
  std::set<int> seen;
  for (size_t i = 0; i < entries.size(); i++) {
    if (entries[i].view_index != static_cast<int>(i))
      return false;
    seen.insert(entries[i].view_index);
  }
  return seen.size() == entries.size();
}

// 不变量 2：groups 返回 entries 下标，组内 view_index 恒连续。
bool groups_contiguous(const std::vector<SignalOrderEntry> &entries,
                       const std::vector<std::vector<int>> &groups) {
  for (const auto &g : groups) {
    if (g.size() < 2)
      continue;
    std::vector<int> vs;
    for (int idx : g)
      vs.push_back(entries[idx].view_index);
    std::sort(vs.begin(), vs.end());
    for (size_t i = 1; i < vs.size(); i++) {
      if (vs[i] != vs[i - 1] + 1)
        return false;
    }
  }
  return true;
}

// 每个 entry 恰好属于一个组，且组内互不重复。
bool groups_partition_entries(const std::vector<SignalOrderEntry> &entries,
                              const std::vector<std::vector<int>> &groups) {
  std::set<int> seen;
  for (const auto &g : groups) {
    for (int idx : g) {
      if (idx < 0 || idx >= static_cast<int>(entries.size()))
        return false;
      if (!seen.insert(idx).second)
        return false;
    }
  }
  return seen.size() == entries.size();
}

// 找到某个 id 所在 group 的下标；不存在返回 -1。
int group_of_id(const std::vector<SignalOrderEntry> &entries,
                const std::vector<std::vector<int>> &groups, size_t id) {
  for (size_t g = 0; g < groups.size(); g++) {
    for (int idx : groups[g]) {
      if (entries[idx].id == id)
        return static_cast<int>(g);
    }
  }
  return -1;
}

// 构造 view_index 为 0..n-1 的显式逻辑通道集合（view 下标 == 通道号）。
std::vector<SignalOrderEntry> explicit_logic_channels(int count) {
  std::vector<SignalOrderEntry> out;
  out.reserve(count);
  for (int i = 0; i < count; i++)
    out.push_back(make_logic(i, i));
  return out;
}

} // namespace

class TestSignalOrder : public QObject {
  Q_OBJECT
private slots:
  // =====================================================================
  // A) normalize_signal_order：新解码行默认锚定到绑定逻辑通道之后
  // =====================================================================

  void NewDecoderAnchorsAfterLastBoundChannel() {
    // 32 通道 + 新 Parallel（绑 CH8..CH23）：必须紧跟 CH23，而不是列表末尾。
    auto entries = indexed(explicit_logic_channels(32));
    append_entry(entries, make_decoder(100, -1, {8, 9, 10, 11, 12, 13, 14, 15,
                                             16, 17, 18, 19, 20, 21, 22, 23}));
    normalize_signal_order(entries);

    QVERIFY(order_and_indices_consistent(entries));
    QCOMPARE(entries.size(), size_t(33));
    QCOMPARE(entries[23].channel_index, 23);
    QCOMPARE(entries[24].kind, SignalKind::Decoder);
    QCOMPARE(entries[24].channel_index, 100);
    QCOMPARE(entries[25].channel_index, 24);
  }

  void NewDecoderAnchorsAtEndWhenBoundIncludesLastChannel() {
    // 绑 CH24..CH31：锚点是 CH31（本来就是最后一行），解码行排最末尾。
    auto entries = indexed(explicit_logic_channels(32));
    append_entry(entries, make_decoder(100, -1, {24, 25, 26, 27, 28, 29, 30, 31}));
    normalize_signal_order(entries);

    QVERIFY(order_and_indices_consistent(entries));
    QCOMPARE(entries.back().kind, SignalKind::Decoder);
    QCOMPARE(entries.back().channel_index, 100);
    QCOMPARE(entries.back().view_index, 32);
  }

  void NewDecoderBoundSingleChannelSitsRightAfterIt() {
    auto entries = indexed(explicit_logic_channels(8));
    append_entry(entries, make_decoder(100, -1, {5}));
    normalize_signal_order(entries);

    QVERIFY(order_and_indices_consistent(entries));
    QCOMPARE(entries[5].channel_index, 5);
    QCOMPARE(entries[6].kind, SignalKind::Decoder);
    QCOMPARE(entries[7].channel_index, 6);
  }

  void NewDecoderWithEmptyBindingFallsToEnd() {
    auto entries = indexed(explicit_logic_channels(4));
    append_entry(entries, make_decoder(100, -1, {}));
    normalize_signal_order(entries);

    QVERIFY(order_and_indices_consistent(entries));
    QCOMPARE(entries.back().kind, SignalKind::Decoder);
    QCOMPARE(entries.back().view_index, 4);
  }

  void NewDecoderWithMissingBoundChannelsFallsToEnd() {
    // 绑定了不存在的通道号（例如禁用/移除后的陈旧绑定）：无锚点可依。
    auto entries = indexed(explicit_logic_channels(4));
    append_entry(entries, make_decoder(100, -1, {88, 99}));
    normalize_signal_order(entries);

    QVERIFY(order_and_indices_consistent(entries));
    QCOMPARE(entries.back().kind, SignalKind::Decoder);
  }

  void TwoNewDecodersSameBindingKeepRelativeOrderAfterAnchor() {
    auto entries = indexed(explicit_logic_channels(8));
    append_entry(entries, make_decoder(100, -1, {2, 3}));
    append_entry(entries, make_decoder(101, -1, {2, 3}));
    normalize_signal_order(entries);

    QVERIFY(order_and_indices_consistent(entries));
    // CH0..CH3 之后紧跟 dec100、dec101，再 CH4..CH7
    QCOMPARE(entries[3].channel_index, 3);
    QCOMPARE(entries[4].kind, SignalKind::Decoder);
    QCOMPARE(entries[4].channel_index, 100);
    QCOMPARE(entries[5].kind, SignalKind::Decoder);
    QCOMPARE(entries[5].channel_index, 101);
    QCOMPARE(entries[6].channel_index, 4);
  }

  void TwoNewDecodersDifferentBindingsEachAnchorSeparately() {
    auto entries = indexed(explicit_logic_channels(16));
    append_entry(entries, make_decoder(100, -1, {0, 1, 2, 3}));
    append_entry(entries, make_decoder(101, -1, {12, 13, 14, 15}));
    normalize_signal_order(entries);

    QVERIFY(order_and_indices_consistent(entries));
    // dec100 在 CH3 之后（位置 4），dec101 在 CH15 之后（末尾）
    QCOMPARE(entries[4].channel_index, 100);
    QCOMPARE(entries[5].channel_index, 4);
    QCOMPARE(entries.back().channel_index, 101);
    QCOMPARE(by_id(entries, 16).view_index, 4);
    QCOMPARE(by_id(entries, 17).view_index, 17);
  }

  void NewDecoderWithSomeUnsetLogicChannelsStillFindsAnchor() {
    // 混合场景：前 8 条显式（0..7），后 4 条新增逻辑通道 view=-1（按
    // channel_index 排在后，0..7 之后）；新解码行绑 CH1 与 CH9，锚点取最靠后
    // 的已排序位置：CH9。验证锚定基于最终排好后的位置而非旧 view_index。
    std::vector<SignalOrderEntry> entries;
    for (int i = 0; i < 8; i++)
      append_entry(entries, make_logic(i, i));
    for (int i = 8; i < 12; i++)
      append_entry(entries, make_logic(i, -1));
    append_entry(entries, make_decoder(100, -1, {1, 9}));
    entries = indexed(std::move(entries));
    normalize_signal_order(entries);

    QVERIFY(order_and_indices_consistent(entries));
    // 逻辑顺序应为 CH0..CH9 在 dec 之前
    for (int i = 0; i < 10; i++)
      QCOMPARE(entries[i].channel_index, i);
    // dec100 锚在 CH9 之后 => 位置 10
    QCOMPARE(entries[10].kind, SignalKind::Decoder);
    QCOMPARE(entries[10].channel_index, 100);
    // 其余逻辑通道被挤到 dec 后面
    QCOMPARE(entries[11].channel_index, 10);
    QCOMPARE(entries[12].channel_index, 11);
  }

  // =====================================================================
  // B) 显式 view_index 权威：拖动到顶部/任意位置后永不被拉回
  // =====================================================================

  void ExplicitDecoderAtTopIsNeverPulledBack() {
    // #25 核心：把解码行拖到 CH0 上方（view 0），逻辑通道顺延 1..32。
    std::vector<SignalOrderEntry> entries;
    append_entry(entries, make_decoder(100, 0, {8, 9, 10, 11, 12, 13, 14, 15,
                                            16, 17, 18, 19, 20, 21, 22, 23}));
    for (int i = 0; i < 32; i++)
      append_entry(entries, make_logic(i, i + 1));
    entries = indexed(std::move(entries));
    normalize_signal_order(entries);

    QVERIFY(order_and_indices_consistent(entries));
    QCOMPARE(entries.front().kind, SignalKind::Decoder);
    QCOMPARE(entries.front().view_index, 0);
    QCOMPARE(entries[1].channel_index, 0);

    // 再次归一化（模拟 signals_changed 再触发）：位置必须原样不动
    normalize_signal_order(entries);
    QVERIFY(order_and_indices_consistent(entries));
    QCOMPARE(entries.front().kind, SignalKind::Decoder);
    QCOMPARE(entries.front().view_index, 0);
  }

  void ExplicitDecoderBetweenChannelsStaysThere() {
    // 解码行被拖到 CH3 与 CH4 之间
    std::vector<SignalOrderEntry> entries;
    for (int i = 0; i < 3; i++)
      append_entry(entries, make_logic(i, i)); // CH0..2 => 0..2
    append_entry(entries, make_decoder(100, 3, {8, 9}));
    for (int i = 3; i < 12; i++)
      append_entry(entries, make_logic(i, i + 1)); // CH3..11 => 4..12
    entries = indexed(std::move(entries));
    normalize_signal_order(entries);

    QVERIFY(order_and_indices_consistent(entries));
    QCOMPARE(entries[3].kind, SignalKind::Decoder);
    QCOMPARE(by_id(entries, 3).view_index, 3);
    QCOMPARE(entries[4].channel_index, 3);
  }

  void ExplicitIndicesAreCompactedPreservingRelativeOrder() {
    // 稀疏/乱序显式值（例如 .pxc / tab 文档布局）按相对顺序压缩成 0..n-1
    auto entries = indexed({make_logic(7, 40), make_logic(2, 5),
                            make_logic(9, 20), make_logic(1, 5)});
    normalize_signal_order(entries);

    QVERIFY(order_and_indices_consistent(entries));
    // view=5 的两条按 channel_index 升序：CH1 然后 CH2，再 CH9、CH7
    QCOMPARE(entries[0].channel_index, 1);
    QCOMPARE(entries[1].channel_index, 2);
    QCOMPARE(entries[2].channel_index, 9);
    QCOMPARE(entries[3].channel_index, 7);
  }

  void ExplicitCollisionTieBreakByKindPriorityThenIndex() {
    // 同一 view_index 冲突：LOGIC 优先级 0 < ANALOG 1 < DSO 2 < DECODER 3
    auto entries = indexed({make_decoder(50, 0, {0}),
                            make_analog(9, 0), make_logic(4, 0),
                            make_logic(1, 0)});
    normalize_signal_order(entries);

    QVERIFY(order_and_indices_consistent(entries));
    QCOMPARE(entries[0].kind, SignalKind::Logic);
    QCOMPARE(entries[0].channel_index, 1);
    QCOMPARE(entries[1].kind, SignalKind::Logic);
    QCOMPARE(entries[1].channel_index, 4);
    QCOMPARE(entries[2].kind, SignalKind::Analog);
    QCOMPARE(entries[3].kind, SignalKind::Decoder);
  }

  void UnsetTracesGoAfterExplicitSortedByTypeThenChannelIndex() {
    auto entries = indexed({
        make_decoder(10, -1, {}), // 未绑定解码行
        make_analog(3, -1),
        make_logic(5, -1),
        make_logic(1, 10),      // 显式逻辑通道
        make_logic(2, 11),      // 显式逻辑通道
    });
    normalize_signal_order(entries);

    QVERIFY(order_and_indices_consistent(entries));
    // 先显式：CH1、CH2；再未设置：LOGIC(CH5) < ANALOG(CH3) < DECODER(10)
    QCOMPARE(entries[0].channel_index, 1);
    QCOMPARE(entries[1].channel_index, 2);
    QCOMPARE(entries[2].kind, SignalKind::Logic);
    QCOMPARE(entries[2].channel_index, 5);
    QCOMPARE(entries[3].kind, SignalKind::Analog);
    QCOMPARE(entries[4].kind, SignalKind::Decoder);
  }

  void NormalizeEmptyDoesNotCrash() {
    std::vector<SignalOrderEntry> entries;
    normalize_signal_order(entries);
    QVERIFY(entries.empty());
  }

  void NormalizeIsIdempotentAfterAnchoring() {
    auto entries = indexed(explicit_logic_channels(16));
    append_entry(entries, make_decoder(100, -1, {4, 5, 6}));
    normalize_signal_order(entries);
    const std::vector<size_t> first_order = order_of_ids(entries);

    // 第一次归一化已把 view_index 写入解码行（9），再跑一次不应改变任何顺序
    normalize_signal_order(entries);
    QVERIFY(order_and_indices_consistent(entries));
    QCOMPARE(order_of_ids(entries), first_order);
  }

  void AnchorDisabledWhenNotLogicRenderingMode() {
    // 非逻辑渲染模式（anchor_default_decoders=false）：新解码行不锚定，
    // 仅按类型优先级排到末尾。
    auto entries = indexed(explicit_logic_channels(16));
    append_entry(entries, make_decoder(100, -1, {4, 5, 6}));
    normalize_signal_order(entries, /*anchor_default_decoders=*/false);

    QVERIFY(order_and_indices_consistent(entries));
    QCOMPARE(entries.back().kind, SignalKind::Decoder);
    QCOMPARE(entries.back().view_index, 16);
  }

  void AddingNewTracesDoesNotDisturbExistingExplicitOrder() {
    // 已有用户布局（含顶部解码行）；随后新加一条普通通道（-1）：旧顺序不动，
    // 新通道排到末尾。
    std::vector<SignalOrderEntry> entries;
    append_entry(entries, make_decoder(100, 0, {0, 1}));
    for (int i = 0; i < 4; i++)
      append_entry(entries, make_logic(i, i + 1));
    entries = indexed(std::move(entries));
    normalize_signal_order(entries);
    const std::vector<size_t> before = order_of_ids(entries);

    append_entry(entries, make_logic(99, -1));
    normalize_signal_order(entries);

    QVERIFY(order_and_indices_consistent(entries));
    QCOMPARE(entries.back().channel_index, 99);
    // 去掉新加的一条，其余顺序与加之前完全一致
    std::vector<size_t> after_ids;
    for (size_t i = 0; i + 1 < entries.size(); i++)
      after_ids.push_back(entries[i].id);
    QCOMPARE(after_ids, before);
  }

  // =====================================================================
  // C) compute_signal_group_members：自动归类与分组连续性
  // =====================================================================

  void ContiguousLogicChannelsFormSingleGroup() {
    auto entries = indexed(explicit_logic_channels(4));
    normalize_signal_order(entries);
    const auto groups = compute_signal_group_members(entries);

    QCOMPARE(groups.size(), size_t(1));
    QCOMPARE(groups[0].size(), size_t(4));
    QVERIFY(groups_contiguous(entries, groups));
    QVERIFY(groups_partition_entries(entries, groups));
  }

  void AnchoredNewDecoderAutoMergesWithBoundChannelsGroup() {
    // 32 通道 + 新 Parallel 绑 CH8..CH23：锚定后紧跟 CH23，应并入 CH0..CH23
    // 所在组，而不是单独一张卡片；CH24..CH31 是另一组。
    auto entries = indexed(explicit_logic_channels(32));
    append_entry(entries, make_decoder(100, -1, {8, 9, 10, 11, 12, 13, 14, 15,
                                             16, 17, 18, 19, 20, 21, 22, 23}));
    normalize_signal_order(entries);
    const auto groups = compute_signal_group_members(entries);

    QVERIFY(groups_contiguous(entries, groups));
    QVERIFY(groups_partition_entries(entries, groups));
    QCOMPARE(groups.size(), size_t(2));

    const int dec_group = group_of_id(entries, groups, 32);
    QVERIFY(dec_group >= 0);
    // 解码行与 CH23 同组
    QCOMPARE(group_of_id(entries, groups, 23), dec_group);
    // 与 CH0 同组（前半段连续段）
    QCOMPARE(group_of_id(entries, groups, 0), dec_group);
    // CH24 在另一组
    QVERIFY(group_of_id(entries, groups, 24) != dec_group);
  }

  void AnchoredDecoderAtListEndMergesIntoWholeLogicGroup() {
    // 绑 CH24..CH31：解码行锚在 CH31 之后（列表最末），整条逻辑通道连续，
    // 解码行应并入这唯一一组。
    auto entries = indexed(explicit_logic_channels(32));
    append_entry(entries, make_decoder(100, -1, {24, 25, 26, 27, 28, 29, 30, 31}));
    normalize_signal_order(entries);
    const auto groups = compute_signal_group_members(entries);

    QCOMPARE(groups.size(), size_t(1));
    QVERIFY(groups_contiguous(entries, groups));
    QVERIFY(groups_partition_entries(entries, groups));
  }

  void TwoDecodersSharingBindingChainIntoSameGroup() {
    auto entries = indexed(explicit_logic_channels(8));
    append_entry(entries, make_decoder(100, -1, {2, 3, 4}));
    append_entry(entries, make_decoder(101, -1, {2, 3, 4}));
    normalize_signal_order(entries);
    const auto groups = compute_signal_group_members(entries);

    QVERIFY(groups_contiguous(entries, groups));
    QVERIFY(groups_partition_entries(entries, groups));
    // 两个解码行都紧跟 CH4（锚点），应与 CH0..CH4 所在组同组
    const int g = group_of_id(entries, groups, 4);
    QCOMPARE(group_of_id(entries, groups, 8), g);
    QCOMPARE(group_of_id(entries, groups, 9), g);
    // CH5 被解码行隔开，是第二组
    QVERIFY(group_of_id(entries, groups, 5) != g);
  }

  void DecoderDraggedRightBeforeBoundGroupMergesWithNextGroup() {
    // 解码行显式放在 CH0 正上方（view 0），CH0..31 顺延 1..32：与下一组
    // 相邻且该组包含绑定通道 → 归入该组；组内 view_index 仍连续（0..32）。
    std::vector<SignalOrderEntry> entries;
    append_entry(entries, make_decoder(100, 0, {8, 23}));
    for (int i = 0; i < 32; i++)
      append_entry(entries, make_logic(i, i + 1));
    entries = indexed(std::move(entries));
    normalize_signal_order(entries);
    const auto groups = compute_signal_group_members(entries);

    QCOMPARE(groups.size(), size_t(1));
    QVERIFY(groups_contiguous(entries, groups));
    QVERIFY(groups_partition_entries(entries, groups));
    QCOMPARE(group_of_id(entries, groups, 0), 0); // 解码行
    QCOMPARE(group_of_id(entries, groups, 1), 0);
  }

  void DecoderNotAdjacentToBoundGroupStaysIndependent() {
    // 顺序：decA(view0, 绑 CH24..31) | CH0..7(view1..8) | decB(view9, 绑
    // CH0..7) | CH8..31(view10..33)。
    // decA 的绑定通道全在最后一个组，隔着 CH0..7 组和 decB，不相邻 →
    // decA 独立成组；decB 紧跟 CH0..7 且共享绑定 → 并入 CH0..7 组。
    std::vector<SignalOrderEntry> entries;
    append_entry(entries,
                 make_decoder(100, 0, {24, 25, 26, 27, 28, 29, 30, 31}));
    for (int i = 0; i < 8; i++)
      append_entry(entries, make_logic(i, i + 1)); // CH0..7 => 1..8
    append_entry(entries,
                 make_decoder(101, 9, {0, 1, 2, 3, 4, 5, 6, 7}));
    for (int i = 8; i < 32; i++)
      append_entry(entries, make_logic(i, i + 2)); // CH8..31 => 10..33
    normalize_signal_order(entries);
    const auto groups = compute_signal_group_members(entries);

    QVERIFY(groups_contiguous(entries, groups));
    QVERIFY(groups_partition_entries(entries, groups));
    QCOMPARE(groups.size(), size_t(3));

    const int dec_a_group = group_of_id(entries, groups, 0); // decA 是 id0
    QVERIFY(dec_a_group >= 0);
    // decA 组里只有它自己
    QCOMPARE(groups[dec_a_group].size(), size_t(1));
    // 绑定通道 CH24 在另一个组
    QVERIFY(group_of_id(entries, groups, 26) != dec_a_group);
    // decB（id9）与 CH0（id1）同组
    QCOMPARE(group_of_id(entries, groups, 9), group_of_id(entries, groups, 1));
  }

  void DecoderMergesIfAdjacentGroupSharesAnyBoundChannel() {
    // 解码行绑 CH0 与 CH31，紧跟在 CH0 之后：只共享一个绑定通道也足以归类。
    std::vector<SignalOrderEntry> entries;
    append_entry(entries, make_logic(0, 0));
    append_entry(entries, make_decoder(100, 1, {0, 31}));
    for (int i = 1; i < 32; i++)
      append_entry(entries, make_logic(i, i + 1));
    entries = indexed(std::move(entries));
    normalize_signal_order(entries);
    const auto groups = compute_signal_group_members(entries);

    QVERIFY(groups_contiguous(entries, groups));
    QVERIFY(groups_partition_entries(entries, groups));
    // 解码行（id 1）与 CH0（id 0）同组
    QCOMPARE(group_of_id(entries, groups, 1), group_of_id(entries, groups, 0));
  }

  void NonContiguousLogicViewIndicesSplitIntoGroups() {
    // 纯分组函数对逻辑通道 view_index 有空洞时按连续段切开（防御性）
    auto entries = indexed({make_logic(0, 0), make_logic(1, 1),
                            make_logic(2, 5), make_logic(3, 6)});
    // 不经过 normalize，直接测分组切段
    const auto groups = compute_signal_group_members(entries);
    QCOMPARE(groups.size(), size_t(2));
    QVERIFY(groups_contiguous(entries, groups));
    QVERIFY(groups_partition_entries(entries, groups));
  }

  void DecoderWithNoBoundChannelsIsOwnGroup() {
    auto entries = indexed(explicit_logic_channels(4));
    append_entry(entries, make_decoder(100, 0, {}));
    for (auto &e : entries) {
      if (e.kind == SignalKind::Logic)
        e.view_index += 1;
    }
    // 解码行 view 0，逻辑 CH0..3 view 1..4；无绑定通道 → 独立成组
    const auto groups = compute_signal_group_members(entries);
    QCOMPARE(groups.size(), size_t(2));
    QVERIFY(groups_contiguous(entries, groups));
    QVERIFY(groups_partition_entries(entries, groups));
    QVERIFY(group_of_id(entries, groups, 4) !=
            group_of_id(entries, groups, 0));
  }

  void GroupingDoesNotRequireNormalizeWhenIndicesAlreadyValid() {
    // 生产路径总先 normalize；这里确认对已规范化的 entries 直接分组也稳定。
    auto entries = indexed(explicit_logic_channels(16));
    append_entry(entries, make_decoder(100, -1, {0, 1}));
    normalize_signal_order(entries);
    const auto first = compute_signal_group_members(entries);
    const auto second = compute_signal_group_members(entries);
    QCOMPARE(first, second);
  }

  // =====================================================================
  // D) 综合回归：完整 32 通道 + 双 Parallel（Issue #25 场景）
  // =====================================================================

  void Issue25DualParallelDefaultPlacementAndFreeDrag() {
    // 初始：32 通道显式 0..31；随后添加两个 Parallel：
    //   地址（绑 CH8..CH23）、数据（绑 CH24..CH31）
    auto entries = indexed(explicit_logic_channels(32));
    append_entry(entries, make_decoder(100, -1, {8, 9, 10, 11, 12, 13, 14, 15,
                                             16, 17, 18, 19, 20, 21, 22, 23}));
    append_entry(entries, make_decoder(101, -1, {24, 25, 26, 27, 28, 29, 30, 31}));
    normalize_signal_order(entries);

    QVERIFY(order_and_indices_consistent(entries));
    // 地址解码行紧跟 CH23 之后
    QCOMPARE(by_id(entries, 32).view_index, 24);
    QCOMPARE(entries[23].channel_index, 23);
    QCOMPARE(entries[24].channel_index, 100);
    // 数据解码行在列表最末（锚点 CH31）
    QCOMPARE(entries.back().channel_index, 101);

    auto groups = compute_signal_group_members(entries);
    QVERIFY(groups_contiguous(entries, groups));
    QVERIFY(groups_partition_entries(entries, groups));
    // 地址解码行与 CH8..CH23 同组
    QCOMPARE(group_of_id(entries, groups, 32),
             group_of_id(entries, groups, 8));
    // 数据解码行与 CH24..CH31 同组
    QCOMPARE(group_of_id(entries, groups, 33),
             group_of_id(entries, groups, 24));
    // 两组互不相同（CH23 与 CH24 被地址解码行隔开）
    QVERIFY(group_of_id(entries, groups, 8) != group_of_id(entries, groups, 24));

    // 模拟用户把地址解码行拖到列表顶部：commit 后其显式 view=0，其余顺延。
    for (auto &e : entries)
      e.view_index += 1;
    for (auto &e : entries)
      if (e.id == 32)
        e.view_index = 0;
    normalize_signal_order(entries);

    QVERIFY(order_and_indices_consistent(entries));
    QCOMPARE(entries.front().channel_index, 100);
    // 再次 signals_changed 归一化也不会把它拉回 CH23 后面
    normalize_signal_order(entries);
    QCOMPARE(entries.front().channel_index, 100);

    // 分组仍满足不变量（顶部解码行与相邻的绑定通道组归并，组内连续）
    groups = compute_signal_group_members(entries);
    QVERIFY(groups_contiguous(entries, groups));
    QVERIFY(groups_partition_entries(entries, groups));
  }
};

QTEST_MAIN(TestSignalOrder)
#include "test_signal_order.moc"
