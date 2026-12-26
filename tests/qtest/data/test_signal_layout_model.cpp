/*
 * test_signal_layout_model.cpp — Core 布局模型（顺序唯一权威）回归测试
 *
 * 背景：轨道顺序（view_index）曾由 View 层 Trace 与文档 ChannelConfig 各存一份，
 * 归一化只改 View 副本、重建又用旧文档副本覆盖，导致新解码行被挤离锚点。
 * 收口后 SignalLayoutModel（data 层）是唯一权威：
 *   - normalize() 读模型内顺序 → 跑纯算法 → 写回模型，View 只拿返回值做镜像；
 *   - apply_explicit_order() 是拖动提交的唯一落点；
 *   - merge_*_geometry() 只同步高度/偏移，绝不改写已登记键的顺序；
 *   - 跨 work_mode 时 reset_channel_view_indices() 让顺序失效但保留几何。
 */

#include <QtTest/QtTest>

#include <libsigrok/libsigrok.h>

#include <initializer_list>
#include <set>
#include <vector>

#include "pv/data/model/signallayoutmodel.h"

using pv::data::ChannelLayoutKey;
using pv::data::ChannelLayoutMap;
using pv::data::ChannelLayoutState;
using pv::data::compute_signal_group_members;
using pv::data::DecoderLayoutMap;
using pv::data::DecoderLayoutState;
using pv::data::SignalKind;
using pv::data::SignalLayoutModel;
using pv::data::SignalOrderEntry;

namespace {

SignalOrderEntry logic_entry(int ch, int view_index = -1) {
  SignalOrderEntry e;
  e.kind = SignalKind::Logic;
  e.channel_index = ch;
  e.view_index = view_index;
  return e;
}

SignalOrderEntry decoder_entry(int ordinal, int view_index,
                               std::initializer_list<int> bound) {
  SignalOrderEntry e;
  e.kind = SignalKind::Decoder;
  e.channel_index = ordinal;
  e.view_index = view_index;
  e.bound_logic = std::set<int>(bound);
  return e;
}

SignalOrderEntry other_entry(int index, int view_index) {
  SignalOrderEntry e;
  e.kind = SignalKind::Other;
  e.channel_index = index;
  e.view_index = view_index;
  return e;
}

std::vector<int> order_ids(const std::vector<SignalOrderEntry> &entries) {
  std::vector<int> out;
  out.reserve(entries.size());
  for (const auto &e : entries)
    out.push_back(e.channel_index);
  return out;
}

ChannelLayoutKey logic_key(int ch) {
  return ChannelLayoutKey{SR_CHANNEL_LOGIC, ch};
}

} // namespace

class TestSignalLayoutModel : public QObject {
  Q_OBJECT

private slots:
  void NormalizeAssignsOrderAndStoresInModel();
  void DefaultDecoderAnchorsToLastBoundLogicChannel();
  void NewDecoderOrdinalNotHijackedByExistingDecoderPosition();
  void AnchorDisabledFallsBackToTypeOrder();
  void ExplicitOrderAuthoritativeAcrossNormalizes();
  void MissingKeysSeedFromMirrorOnce();
  void MergeGeometryDoesNotOverwriteModelOrder();
  void ResetChannelViewIndicesKeepsGeometry();
  void DecoderRemoveShiftsKeys();
  void UntrackedKindPassesThrough();
  void GroupingFollowsNormalizedModelOrder();
  void BoundLogicChannelsRemainFreelyReorderable();
};

void TestSignalLayoutModel::NormalizeAssignsOrderAndStoresInModel() {
  SignalLayoutModel model;
  std::vector<SignalOrderEntry> entries = {logic_entry(1), logic_entry(0)};
  model.normalize(entries, true);

  // 无显式顺序时按类型+channel_index 排序。
  QCOMPARE(order_ids(entries), (std::vector<int>{0, 1}));
  QCOMPARE(entries[0].view_index, 0);
  QCOMPARE(entries[1].view_index, 1);

  ChannelLayoutState st;
  QVERIFY(model.channel_state(logic_key(0), &st));
  QCOMPARE(st.view_index, 0);
  QVERIFY(model.channel_state(logic_key(1), &st));
  QCOMPARE(st.view_index, 1);

  // 模拟 View 重建：Trace 镜像丢失（全部 -1），模型权威顺序仍保持。
  std::vector<SignalOrderEntry> rebuilt = {logic_entry(1, -1),
                                           logic_entry(0, -1)};
  model.normalize(rebuilt, true);
  QCOMPARE(rebuilt[0].channel_index, 0);
  QCOMPARE(rebuilt[0].view_index, 0);
  QCOMPARE(rebuilt[1].channel_index, 1);
  QCOMPARE(rebuilt[1].view_index, 1);
}

void TestSignalLayoutModel::DefaultDecoderAnchorsToLastBoundLogicChannel() {
  SignalLayoutModel model;
  std::vector<SignalOrderEntry> entries = {
      logic_entry(0), logic_entry(1), logic_entry(2), logic_entry(3),
      decoder_entry(0, -1, {0, 3})};
  model.normalize(entries, true);

  // 解码行锚定到绑定通道中位置最靠后的 CH3 之后。
  QCOMPARE(order_ids(entries), (std::vector<int>{0, 1, 2, 3, 0}));
  QCOMPARE(entries[4].kind, SignalKind::Decoder);
  QCOMPARE(entries[4].view_index, 4);
  DecoderLayoutState dst;
  QVERIFY(model.decoder_state(0, &dst));
  QCOMPARE(dst.view_index, 4);

  // 只绑定 CH0 时锚定在 CH0 之后（位置 1），而不是列表末尾。
  SignalLayoutModel model2;
  std::vector<SignalOrderEntry> e2 = {
      logic_entry(0), logic_entry(1), logic_entry(2), decoder_entry(0, -1, {0})};
  model2.normalize(e2, true);
  QCOMPARE(e2[0].channel_index, 0);
  QCOMPARE(e2[1].kind, SignalKind::Decoder);
  QCOMPARE(e2[1].view_index, 1);
  QCOMPARE(e2[2].channel_index, 1);
  QCOMPARE(e2[3].channel_index, 2);
}

void TestSignalLayoutModel::NewDecoderOrdinalNotHijackedByExistingDecoderPosition() {
  // #25 回归（添加解码器仍不聚拢）：
  // 已有解码行 ordinal 0 被用户/锚定放在 CH1 之后；新加解码行 ordinal 1
  // 绑定 {0, 3}，它的首个绑定逻辑通道与既有解码行相同（CH0）。布局模型的
  // 解码器键是稳定 ordinal（文档 decoder stacks 位置），ordinal 1 是新键 →
  // 必须按自己的绑定锚到 CH3 之后，不能被 ordinal 0 的显式位置拉过去。
  //
  // View 层若误用 Trace::get_index() 当键（弹窗 commit_probes() 会把解码行的
  // _index_list 改成绑定通道号列表，get_index() 变成首个绑定通道 0），就会
  // 命中 ordinal 0 的既有条目并被当成“显式顺序”，新解码行落在旧解码行旁边
  // 而不是 CH3 之后。此用例锁死模型侧“按 ordinal 识别、新键才锚定”的语义。
  SignalLayoutModel model;
  std::vector<SignalOrderEntry> first = {
      logic_entry(0), logic_entry(1), logic_entry(2), logic_entry(3),
      decoder_entry(0, -1, {0, 1})};
  model.normalize(first, true);
  QCOMPARE(order_ids(first), (std::vector<int>{0, 1, 0, 2, 3}));
  QCOMPARE(first[2].view_index, 2); // 既有解码行 ordinal 0 在 CH1 之后

  std::vector<SignalOrderEntry> with_new = {
      logic_entry(0, 0), logic_entry(1, 1), decoder_entry(0, 2, {0, 1}),
      logic_entry(2, 3), logic_entry(3, 4), decoder_entry(1, -1, {0, 3})};
  model.normalize(with_new, true);

  // 新解码行 ordinal 1 紧跟在 CH3 之后（view 5），而不是 ordinal 0 的 2。
  QCOMPARE(with_new.size(), std::size_t(6));
  QCOMPARE(with_new[5].kind, SignalKind::Decoder);
  QCOMPARE(with_new[5].channel_index, 1);
  QCOMPARE(with_new[5].view_index, 5);
  // 既有解码行位置不变。
  QCOMPARE(with_new[2].kind, SignalKind::Decoder);
  QCOMPARE(with_new[2].channel_index, 0);
  QCOMPARE(with_new[2].view_index, 2);

  DecoderLayoutState d0, d1;
  QVERIFY(model.decoder_state(0, &d0));
  QVERIFY(model.decoder_state(1, &d1));
  QCOMPARE(d0.view_index, 2);
  QCOMPARE(d1.view_index, 5);

  // 与分组算法配套：新解码行并入 CH2..CH3 所在组（共享绑定的 CH3），
  // 两个绑定 {0,3} 的解码行各自贴在自己的锚点旁。
  auto groups = compute_signal_group_members(with_new);
  bool found_dec1_with_ch3 = false;
  for (const auto &g : groups) {
    bool has_dec1 = false, has_ch3 = false;
    for (int idx : g) {
      if (with_new[idx].kind == SignalKind::Decoder &&
          with_new[idx].channel_index == 1)
        has_dec1 = true;
      if (with_new[idx].kind == SignalKind::Logic &&
          with_new[idx].channel_index == 3)
        has_ch3 = true;
    }
    if (has_dec1 && has_ch3)
      found_dec1_with_ch3 = true;
  }
  QVERIFY(found_dec1_with_ch3);
}

void TestSignalLayoutModel::AnchorDisabledFallsBackToTypeOrder() {
  SignalLayoutModel model;
  std::vector<SignalOrderEntry> entries = {
      logic_entry(0), logic_entry(1), logic_entry(2), decoder_entry(0, -1, {0})};
  model.normalize(entries, false);
  // 非逻辑渲染模式不锚定：解码行按类型优先级排在所有逻辑通道之后。
  QCOMPARE(entries[3].kind, SignalKind::Decoder);
  QCOMPARE(entries[3].view_index, 3);
}

void TestSignalLayoutModel::ExplicitOrderAuthoritativeAcrossNormalizes() {
  // 先让模型记录默认锚定顺序：L0, D0, L1。
  SignalLayoutModel model;
  std::vector<SignalOrderEntry> start = {logic_entry(0), logic_entry(1),
                                         decoder_entry(0, -1, {0})};
  model.normalize(start, true);
  QCOMPARE(order_ids(start), (std::vector<int>{0, 0, 1}));

  // 拖动提交：解码行被拖到顶部 → 提交显式顺序 D0=0, L0=1, L1=2。
  std::vector<SignalOrderEntry> submitted = {decoder_entry(0, 0, {0}),
                                             logic_entry(0, 1),
                                             logic_entry(1, 2)};
  model.apply_explicit_order(submitted);
  DecoderLayoutState dst;
  QVERIFY(model.decoder_state(0, &dst));
  QCOMPARE(dst.view_index, 0);
  ChannelLayoutState cst;
  QVERIFY(model.channel_state(logic_key(0), &cst));
  QCOMPARE(cst.view_index, 1);
  QVERIFY(model.channel_state(logic_key(1), &cst));
  QCOMPARE(cst.view_index, 2);

  // 后续任意次归一化（即使镜像全是 -1）都不能把解码行拉回锚点。
  for (int round = 0; round < 3; ++round) {
    std::vector<SignalOrderEntry> again = {
        logic_entry(1, -1), logic_entry(0, -1), decoder_entry(0, -1, {0})};
    model.normalize(again, true);
    QCOMPARE(again[0].kind, SignalKind::Decoder);
    QCOMPARE(again[0].channel_index, 0);
    QCOMPARE(again[0].view_index, 0);
    QCOMPARE(again[1].channel_index, 0);
    QCOMPARE(again[1].view_index, 1);
    QCOMPARE(again[2].channel_index, 1);
    QCOMPARE(again[2].view_index, 2);
  }
}

void TestSignalLayoutModel::MissingKeysSeedFromMirrorOnce() {
  SignalLayoutModel model;
  std::vector<SignalOrderEntry> entries = {logic_entry(0), logic_entry(1)};
  model.normalize(entries, true);

  // 新解码行尚未登记：镜像带 .pxc hint（显式 5）→ 作为出生种子登记。
  // 镜像带 -1 的新解码行则保持未设置、参与默认锚定。
  std::vector<SignalOrderEntry> with_new = {
      logic_entry(0, -1), logic_entry(1, -1), decoder_entry(1, 5, {0}),
      decoder_entry(0, -1, {0})};
  model.normalize(with_new, true);

  QCOMPARE(with_new.size(), std::size_t(4));
  // 显式种子（decoder1 的原始 5）和锚定项（decoder0 紧跟 CH0 之后）。
  QCOMPARE(with_new[0].kind, SignalKind::Logic);
  QCOMPARE(with_new[0].channel_index, 0);
  QCOMPARE(with_new[0].view_index, 0);
  QCOMPARE(with_new[1].kind, SignalKind::Decoder);
  QCOMPARE(with_new[1].channel_index, 0); // 锚定到 CH0 后
  QCOMPARE(with_new[1].view_index, 1);
  QCOMPARE(with_new[2].kind, SignalKind::Logic);
  QCOMPARE(with_new[2].channel_index, 1);
  QCOMPARE(with_new[2].view_index, 2);
  QCOMPARE(with_new[3].kind, SignalKind::Decoder);
  QCOMPARE(with_new[3].channel_index, 1);
  QCOMPARE(with_new[3].view_index, 3);

  DecoderLayoutState dst;
  QVERIFY(model.decoder_state(1, &dst));
  QCOMPARE(dst.view_index, 3); // 归一化压缩后的规范序号写回模型
  QVERIFY(model.decoder_state(0, &dst));
  QCOMPARE(dst.view_index, 1);
}

void TestSignalLayoutModel::MergeGeometryDoesNotOverwriteModelOrder() {
  SignalLayoutModel model;
  std::vector<SignalOrderEntry> entries = {logic_entry(0), logic_entry(1)};
  model.normalize(entries, true);

  ChannelLayoutMap geometry;
  ChannelLayoutState g0;
  g0.view_index = 9; // 非法镜像顺序，必须被忽略
  g0.v_offset = 11;
  g0.own_height = 44;
  geometry[logic_key(0)] = g0;
  ChannelLayoutState g2;
  g2.view_index = 3; // 新键：首次登记播种
  g2.v_offset = 70;
  g2.own_height = 30;
  geometry[logic_key(2)] = g2;
  model.merge_channel_geometry(geometry);

  ChannelLayoutState st;
  QVERIFY(model.channel_state(logic_key(0), &st));
  QCOMPARE(st.view_index, 0); // 已登记键的顺序保持模型值
  QCOMPARE(st.v_offset, 11);
  QCOMPARE(st.own_height, 44);
  QVERIFY(model.channel_state(logic_key(2), &st));
  QCOMPARE(st.view_index, 3);
  QCOMPARE(st.v_offset, 70);
  QCOMPARE(st.own_height, 30);

  // 解码器几何合并同样不改已登记键的 view_index。
  std::vector<SignalOrderEntry> dec = {logic_entry(0), logic_entry(1),
                                       decoder_entry(0, -1, {1})};
  model.normalize(dec, true);
  DecoderLayoutState before;
  QVERIFY(model.decoder_state(0, &before));
  DecoderLayoutMap dg;
  DecoderLayoutState d;
  d.view_index = 42;
  d.own_height = 96;
  dg[0] = d;
  model.merge_decoder_geometry(dg);
  DecoderLayoutState after;
  QVERIFY(model.decoder_state(0, &after));
  QCOMPARE(after.view_index, before.view_index);
  QCOMPARE(after.own_height, 96);
}

void TestSignalLayoutModel::ResetChannelViewIndicesKeepsGeometry() {
  SignalLayoutModel model;
  ChannelLayoutMap geometry;
  ChannelLayoutState g0;
  g0.view_index = 2;
  g0.v_offset = 15;
  g0.own_height = 55;
  geometry[logic_key(0)] = g0;
  ChannelLayoutState g1;
  g1.view_index = 1;
  g1.v_offset = 25;
  g1.own_height = 65;
  geometry[logic_key(1)] = g1;
  model.merge_channel_geometry(geometry);

  model.reset_channel_view_indices();
  ChannelLayoutState st;
  QVERIFY(model.channel_state(logic_key(0), &st));
  QCOMPARE(st.view_index, -1);
  QCOMPARE(st.v_offset, 15);
  QCOMPARE(st.own_height, 55);
  QVERIFY(model.channel_state(logic_key(1), &st));
  QCOMPARE(st.view_index, -1);

  // 顺序失效后重新归一化按类型+index 默认排序。
  std::vector<SignalOrderEntry> entries = {logic_entry(0), logic_entry(1)};
  model.normalize(entries, true);
  QCOMPARE(entries[0].channel_index, 0);
  QCOMPARE(entries[1].channel_index, 1);
}

void TestSignalLayoutModel::DecoderRemoveShiftsKeys() {
  SignalLayoutModel model;
  std::vector<SignalOrderEntry> entries = {
      logic_entry(0, 0), decoder_entry(0, 1, {0}), decoder_entry(1, 2, {0}),
      decoder_entry(2, 3, {0})};
  model.normalize(entries, true);
  model.decoder_remove_at(1);
  DecoderLayoutState st;
  QCOMPARE(model.decoder_layout().size(), std::size_t(2));
  QVERIFY(model.decoder_state(0, &st));
  QCOMPARE(st.view_index, 1);
  QVERIFY(model.decoder_state(1, &st));
  QCOMPARE(st.view_index, 3); // 旧 index=2 左移到 1
  QVERIFY(!model.decoder_state(2, &st));
  model.clear_decoder_layout();
  QVERIFY(model.decoder_layout().empty());
}

void TestSignalLayoutModel::UntrackedKindPassesThrough() {
  SignalLayoutModel model;
  std::vector<SignalOrderEntry> entries = {logic_entry(0, -1),
                                           other_entry(7, 2)};
  model.normalize(entries, true);
  // 显式（Other）排在前，缺省逻辑随后；Other 不写入模型通道表。
  QCOMPARE(entries[0].kind, SignalKind::Other);
  QCOMPARE(entries[0].view_index, 0);
  QCOMPARE(entries[1].kind, SignalKind::Logic);
  QCOMPARE(entries[1].view_index, 1);
  QCOMPARE(model.channel_layout().size(), std::size_t(1));
  QVERIFY(model.channel_layout().count(logic_key(0)) == 1);
}

void TestSignalLayoutModel::GroupingFollowsNormalizedModelOrder() {
  SignalLayoutModel model;
  std::vector<SignalOrderEntry> entries = {
      logic_entry(0), logic_entry(1), logic_entry(2), logic_entry(3),
      decoder_entry(0, -1, {2, 3})};
  model.normalize(entries, true);
  auto groups = compute_signal_group_members(entries);
  QCOMPARE(groups.size(), std::size_t(1));
  QCOMPARE(groups[0].size(), std::size_t(5)); // 解码行自动并入相邻绑定组

  // 把解码行显式拖到顶部：模型记住显式顺序，后续归一化不会被默认锚定
  // 拉回绑定通道后面（仍排在首位，其余逻辑通道顺延）。
  std::vector<SignalOrderEntry> moved = {decoder_entry(0, 0, {2, 3}),
                                         logic_entry(0, 1), logic_entry(1, 2),
                                         logic_entry(2, 3), logic_entry(3, 4)};
  model.apply_explicit_order(moved);
  std::vector<SignalOrderEntry> normalized = {
      logic_entry(0, -1), logic_entry(1, -1), logic_entry(2, -1),
      logic_entry(3, -1), decoder_entry(0, -1, {2, 3})};
  model.normalize(normalized, true);
  QCOMPARE(normalized.front().kind, SignalKind::Decoder);
  QCOMPARE(normalized.front().view_index, 0);
  QCOMPARE(normalized[1].channel_index, 0);
  QCOMPARE(normalized[1].view_index, 1);
}

void TestSignalLayoutModel::BoundLogicChannelsRemainFreelyReorderable() {
  // issue #22 场景：A0~A15 整组作为 Parallel 解码输入。旧实现把绑定通道与
  // 解码行当硬块/强制连续，拖动组内通道会被拉回。现在顺序只认显式值，
  // 绑定关系仅用于新解码行默认锚定与视觉分组。
  SignalLayoutModel model;
  std::vector<SignalOrderEntry> initial;
  for (int ch = 0; ch < 16; ch++)
    initial.push_back(logic_entry(ch));
  initial.push_back(decoder_entry(0, -1, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
                                          12, 13, 14, 15}));
  model.normalize(initial, true);
  QCOMPARE(initial.back().kind, SignalKind::Decoder);
  QCOMPARE(initial.back().view_index, 16);

  // 模拟用户把 A3 拖到 A1 之后（组内重排）：显式顺序必须被完整保留，
  // 不会被任何“解码器绑定通道必须连续/锚定”逻辑拉回。
  std::vector<SignalOrderEntry> explicit_entries;
  const std::vector<int> dragged_order = {0, 1, 3, 2, 4, 5, 6, 7, 8,
                                          9, 10, 11, 12, 13, 14, 15};
  for (std::size_t i = 0; i < dragged_order.size(); i++)
    explicit_entries.push_back(logic_entry(dragged_order[i],
                                           static_cast<int>(i)));
  explicit_entries.push_back(decoder_entry(0, 16, {}));
  model.apply_explicit_order(explicit_entries);

  // View 重建后镜像值全为 -1，模型仍返回拖动后的顺序。
  std::vector<SignalOrderEntry> rebuilt;
  for (int ch = 0; ch < 16; ch++)
    rebuilt.push_back(logic_entry(ch, -1));
  rebuilt.push_back(decoder_entry(0, -1, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
                                          12, 13, 14, 15}));
  model.normalize(rebuilt, true);
  QCOMPARE(order_ids(rebuilt),
           (std::vector<int>{0, 1, 3, 2, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14,
                             15, 0}));
  QCOMPARE(rebuilt[16].kind, SignalKind::Decoder);
  QCOMPARE(rebuilt[16].view_index, 16);

  // 组内重排不拆组：A0~A15 仍连续成一段，解码行仍并入同一组。
  auto groups = compute_signal_group_members(rebuilt);
  QCOMPARE(groups.size(), std::size_t(1));
  QCOMPARE(groups[0].size(), std::size_t(17));

  // 再把 A3 拖到整列最顶部，同样允许且仍属同一视觉组。
  std::vector<SignalOrderEntry> top_entries;
  const std::vector<int> top_order = {3, 0, 1, 2, 4, 5, 6, 7, 8,
                                      9, 10, 11, 12, 13, 14, 15};
  for (std::size_t i = 0; i < top_order.size(); i++)
    top_entries.push_back(
        logic_entry(top_order[i], static_cast<int>(i)));
  top_entries.push_back(decoder_entry(0, 16, {}));
  model.apply_explicit_order(top_entries);
  std::vector<SignalOrderEntry> rebuilt2;
  for (int ch = 0; ch < 16; ch++)
    rebuilt2.push_back(logic_entry(ch, -1));
  rebuilt2.push_back(decoder_entry(0, -1, {0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11,
                                           12, 13, 14, 15}));
  model.normalize(rebuilt2, true);
  QCOMPARE(rebuilt2[0].channel_index, 3);
  QCOMPARE(rebuilt2[0].kind, SignalKind::Logic);
  QCOMPARE(rebuilt2[1].channel_index, 0);
  QCOMPARE(rebuilt2[16].kind, SignalKind::Decoder);
  auto groups2 = compute_signal_group_members(rebuilt2);
  QCOMPARE(groups2.size(), std::size_t(1));
  QCOMPARE(groups2[0].size(), std::size_t(17));
}

QTEST_MAIN(TestSignalLayoutModel)
#include "test_signal_layout_model.moc"
