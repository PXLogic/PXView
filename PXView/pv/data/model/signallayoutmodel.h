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

#ifndef PXVIEW_PV_DATA_SIGNALLAYOUTMODEL_H
#define PXVIEW_PV_DATA_SIGNALLAYOUTMODEL_H

#include <map>
#include <string>
#include <vector>

#include "pv/data/model/signal_order.h"

namespace pv {
namespace data {

// ---------------------------------------------------------------------------
// 每标签页的轨道布局状态（顺序 / 几何）—— Core data 层唯一权威。
// ---------------------------------------------------------------------------
// 架构契约（Issue #25 回归后的收口）：
//   - 轨道顺序（view_index）不是渲染属性：它要持久化进 .pxc / 标签页会话，
//     有跨轨道不变量（0..n-1 排列、组内连续）和领域规则（新解码行默认锚定
//     绑定通道、相邻自动归组），并且被 Core 发起的重建路径消费。
//   - 因此顺序与几何状态归 data 层所有：SignalLayoutModel 由 SessionDocument
//     持有（经 SignalConfigStore），序列化直接读写本模型。
//   - View 层的 Trace::view_index 只是只读镜像：唯一写入路径是
//     1) SignalLayoutModel::normalize()（归一化事务），
//     2) SignalLayoutModel::apply_explicit_order()（拖动提交），
//     3) 文档载入/新建时从本模型读取。
//     View 不再持有独立权威副本，也不存在 "View 回写文档" 这种单向补丁。

// 通道布局键：设备上 LOGIC ch0 与 DSO ch0 可以共存，必须按 (type, index) 区分。
struct ChannelLayoutKey {
  int type;
  int index;

  bool operator<(const ChannelLayoutKey &other) const noexcept {
    return type != other.type ? type < other.type : index < other.index;
  }
};

struct ChannelLayoutState {
  int view_index; // <0 表示尚未取得显式顺序（新添加/跨模式失效）
  int v_offset;
  int own_height;
  ChannelLayoutState() : view_index(-1), v_offset(0), own_height(-1) {}
};

using ChannelLayoutMap = std::map<ChannelLayoutKey, ChannelLayoutState>;
using ChannelColourMap = std::map<ChannelLayoutKey, std::string>;

// 解码器布局：键是解码器在文档解码器列表中的位置序号（与 DecodeTrace::get_index()
// 同源）；删除中间的解码器时由 decoder_remove_at() 整体左移，保持键与轨道对齐。
// .pxc 里的 DecoderStack::view_index_hint/height_hint 只承担"设备档案出生"的
// 回退，不再是 per-tab 顺序的存储。
struct DecoderLayoutState {
  int view_index;
  int own_height;
  DecoderLayoutState() : view_index(-1), own_height(-1) {}
};

using DecoderLayoutMap = std::map<int, DecoderLayoutState>;

class SignalLayoutModel {
public:
  SignalLayoutModel();

  // 整表清空（文档重建 / JSON 反序列化入口）。
  void clear();

  // --- 序列化导入 ------------------------------------------------------
  // 入口只有一个：SignalConfigStore::signal_config_from_json()。此时镜像
  // （View Trace）可能还没重建，导入值就是该标签页的出生顺序。
  void import_channel_state(const ChannelLayoutKey &key,
                            const ChannelLayoutState &state);
  void import_decoder_layout(const DecoderLayoutMap &layout);

  // --- 查询 ------------------------------------------------------------
  bool channel_state(const ChannelLayoutKey &key, ChannelLayoutState *out) const;
  bool decoder_state(int decoder_index, DecoderLayoutState *out) const;

  const ChannelLayoutMap &channel_layout() const { return _channels; }
  const DecoderLayoutMap &decoder_layout() const { return _decoders; }

  // --- 顺序事务 --------------------------------------------------------
  // 归一化（唯一规则执行点）：
  //   1) 已跟踪的通道/解码器以模型内权威 view_index 覆盖条目上的镜像值；
  //      模型无记录的键：若条目带显式 view_index >= 0 视为出生种子登记，
  //      否则保持 -1（参与默认锚定）。未跟踪类型（Other）原样透传。
  //   2) 调用纯算法 normalize_signal_order(entries, anchor_default_decoders)，
  //      而非让 View 自己排序。
  //   3) 规范序号写回模型（唯一权威落点），entries 原地按最终顺序重排。
  void normalize(std::vector<SignalOrderEntry> &entries,
                 bool anchor_default_decoders);

  // 拖动提交：entries 携带显式新顺序（view_index >= 0），写入模型。
  // 只更新被跟踪的键；未跟踪类型的顺序仍只存在于 View 镜像。
  void apply_explicit_order(const std::vector<SignalOrderEntry> &entries);

  // work_mode 切换：旧模式下的通道顺序失效（置 -1），几何保留。
  void reset_channel_view_indices();

  // --- 几何镜像合并（不触碰已登记键的 view_index） ----------------------
  // 通道/解码行的高度、偏移是 View 用户动作的产物，由 View 采集后合并进
  // 模型；首次登记的新键允许用传入值播种（便于单测与出生场景）。
  void merge_channel_geometry(const ChannelLayoutMap &layout);
  void merge_decoder_geometry(const DecoderLayoutMap &layout);

  // --- 解码器增删 ------------------------------------------------------
  void decoder_remove_at(int index);
  void clear_decoder_layout();
  // 清除单个解码行的显式顺序（置 -1），让下一次 normalize() 按绑定通道
  // 重新锚定。用于恢复窗口：DecodeTrace 创建时探针还没恢复，首次 normalize
  // 把解码行当“无锚点”排到最底部并写进模型，之后就被当成显式顺序冻结。
  void reset_decoder_view_index(int decoder_index);

private:
  static bool channel_key_for(const SignalOrderEntry &entry,
                              ChannelLayoutKey &key);

  ChannelLayoutMap _channels;
  DecoderLayoutMap _decoders;
};

} // namespace data
} // namespace pv

#endif // PXVIEW_PV_DATA_SIGNALLAYOUTMODEL_H
