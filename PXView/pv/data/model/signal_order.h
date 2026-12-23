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

#ifndef PXVIEW_PV_DATA_SIGNAL_ORDER_H
#define PXVIEW_PV_DATA_SIGNAL_ORDER_H

#include <cstddef>
#include <set>
#include <vector>

namespace pv {
namespace data {

// ---------------------------------------------------------------------------
// 通道显示顺序 / 分组排序算法 —— 纯数据自由函数（零 Trace/QWidget 依赖，可单测）
// ---------------------------------------------------------------------------
// 从 ViewSignalSync::normalize_view_indices() / compute_signal_groups() 抽到
// Core data 层：顺序规则归数据层所有（唯一权威存储是 pv::data::SignalLayoutModel），
// View 只做镜像。
// 两个函数原来直接操作 Trace*，无法在不构造 QObject + 渲染依赖链的情况下
// 单测；这里改为只吃轻量描述符 SignalOrderEntry，由 ViewSignalSync 做
// Trace* ↔ Entry 的搬运适配。算法规则只有一处实现，测试和生产走同一份代码。
//
// 规则（#25，解码行可独立排序）：
//   A. 顺序归一化（normalize_signal_order）：
//      1) view_index >= 0 的轨道按 view_index 排在前；
//      2) 其余新轨道按类型优先级（Logic < Analog < Dso < Decoder < Other）+ channel_index
//         排在后；
//      3) 其中尚未有显式 view_index 的 Decoder 默认锚定到其绑定逻辑通道中位置
//         最靠后的那条之后（尚未绑定/锚点缺失则留末尾）。显式 view_index 的
//         Decoder 绝不参与锚定 —— 用户拖动/保存的顺序是权威，不会被拉回；
//      4) 统一赋值 0..n-1，entries 原地按最终顺序重排。
//   B. 分组（compute_signal_group_members）：
//      1) 逻辑通道按 view_index 连续段分组；
//      2) Decoder 若在 view_index 上与某组紧邻（前一 or 后一），且该组包含它
//         绑定的逻辑通道，则合并进该组（连续多个 Decoder 可依次并入）；
//      3) 否则 Decoder 独立成组（如被拖到列表顶部，或拖离绑定通道）。
//      组内 view_index 恒连续（不变量 2）。
//
// 回归背景：移除硬块时曾把默认锚定和 Decoder 分组一并删掉，导致新添加的
// 解码行掉到列表末尾且不归组。test_signal_order.cpp 用本接口锁死该行为。

// 轨道类型（与 libsigrok SR_CHANNEL_* 解耦，仅用于优先级比较）。
enum class SignalKind {
  Logic = 0,
  Analog = 1,
  Dso = 2,
  Decoder = 3,
  Other = 4,
};

// 排序/分组算法所需的最小轨道描述。
struct SignalOrderEntry {
  SignalKind kind = SignalKind::Other;
  int channel_index = 0;     // 通道 index（解码行用于同优先级 tiebreak）
  int view_index = -1;       // <0 表示尚无显式顺序（新添加/未保存）
  std::set<int> bound_logic; // 仅解码行：绑定的逻辑通道 channel_index 集合
  size_t id = 0;             // 调用方回填用的不透明标识（通常为输入下标）
};

// 归一化 view_index：entries 原地按最终顺序重排，并写入连续的 view_index。
// anchor_default_decoders 对应"逻辑渲染模式"：只有该模式开启时，无显式
// view_index 的新解码行才锚定到绑定逻辑通道之后。
void normalize_signal_order(std::vector<SignalOrderEntry> &entries,
                            bool anchor_default_decoders = true);

// 计算信号分组：返回每个组包含的 entries 下标（组内按加入顺序，调用方按需
// 再按 view_index 排序；同组内 view_index 必连续）。
// entries 应已归一化（view_index >= 0 且无冲突）；未归一化时也按现有
// view_index 尽力划分，但生产路径总在 normalize_signal_order 之后调用。
std::vector<std::vector<int>> compute_signal_group_members(
    const std::vector<SignalOrderEntry> &entries);

} // namespace data
} // namespace pv

#endif // PXVIEW_PV_DATA_SIGNAL_ORDER_H
