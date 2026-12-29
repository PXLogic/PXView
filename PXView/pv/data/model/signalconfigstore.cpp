/*
 * This file is part of the PXView project.
 *
 *
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "pv/data/model/signalconfigstore.h"
#include "pv/data/idevice_config_port.h"
#include "pv/base/log.h"
#include "pv/base/pxvdef.h"
#include "pv/data/model/signalmodel.h"
#include <QDebug>
#include <QJsonArray>
#include <algorithm>
#include <libsigrok/libsigrok.h>

namespace pv {
namespace data {

SignalConfigStore::SignalConfigStore(IDeviceConfigPort *device_port)
    : _device_port(device_port) {}

SignalConfigStore::~SignalConfigStore() {}

QJsonObject SignalConfigStore::signal_config_to_json() const {
  QJsonObject obj;
  obj["work_mode"] = _signal_config.work_mode;
  obj["operation_mode"] = _signal_config.operation_mode;
  obj["channel_mode"] = _signal_config.channel_mode;
  obj["is_demo"] = _signal_config.is_demo;
  obj["demo_operation_mode"] = _signal_config.demo_operation_mode;

  QJsonArray ch_array;
  for (const auto &ch : _signal_config.channels) {
    QJsonObject ch_obj;
    ch_obj["index"] = ch.index;
    ch_obj["enabled"] = ch.enabled;
    // JSON key 保持 "vdiv"（.pxc 格式兼容），值单位是 mV/div
    ch_obj["vdiv"] = (qint64)ch.vdiv_mv;
    ch_obj["coupling"] = ch.coupling;
    ch_obj["map_default"] = ch.map_default;
    ch_obj["hw_offset"] = ch.hw_offset;
    ch_obj["offset"] = ch.offset;
    ch_obj["zero_offset"] = ch.zero_offset;
    ch_obj["trig_type"] = ch.trig_type;
    ch_obj["view_index"] = ch.view_index;
    ch_obj["v_offset"] = ch.v_offset;
    ch_obj["own_height"] = ch.own_height;
    // Task 3: 原 MainWindow::gen_config_json 直访 view::Signal 写入的字段，
    // 统一使用 ChannelConfig 字段名（不保留 strigger/trigValue/zeroPos/
    // mapUnit/mapMin/mapMax/mapDefault/colour/type/name/vfactor 旧 key）。
    ch_obj["type"] = ch.type;
    ch_obj["name"] = QString::fromStdString(ch.name);
    ch_obj["colour"] = QString::fromStdString(ch.colour);
    ch_obj["vfactor"] = (qint64)ch.vfactor;
    ch_obj["trig_value"] = static_cast<int>(ch.trig_value);
    ch_obj["map_unit"] = QString::fromStdString(ch.map_unit);
    ch_obj["map_min"] = ch.map_min;
    ch_obj["map_max"] = ch.map_max;
    ch_array.append(ch_obj);
  }
  obj["channels"] = ch_array;

  // 解码器布局随 tab 会话 JSON 持久化（workspace.json，无旧版兼容负担）。
  QJsonArray dec_layout_array;
  for (const auto &[index, st] : _decoder_layout) {
    QJsonObject o;
    o["index"] = index;
    o["view_index"] = st.view_index;
    o["own_height"] = st.own_height;
    dec_layout_array.append(o);
  }
  obj["decoder_layout"] = dec_layout_array;

  return obj;
}

void SignalConfigStore::signal_config_from_json(const QJsonObject &obj) {
  _signal_config.work_mode = obj["work_mode"].toInt();
  _signal_config.operation_mode = obj["operation_mode"].toString();
  _signal_config.channel_mode = obj["channel_mode"].toString();
  _signal_config.is_demo = obj["is_demo"].toBool();
  _signal_config.demo_operation_mode = obj["demo_operation_mode"].toString();

  _signal_config.channels.clear();
  if (obj.contains("channels")) {
    QJsonArray ch_array = obj["channels"].toArray();
    for (const auto &ch_val : ch_array) {
      QJsonObject ch_obj = ch_val.toObject();
      ChannelConfig cfg;
      cfg.index = ch_obj["index"].toInt();
      cfg.enabled = ch_obj["enabled"].toBool();
      cfg.vdiv_mv = static_cast<uint64_t>(ch_obj["vdiv"].toVariant().toULongLong());
      cfg.coupling = ch_obj["coupling"].toInt();
      cfg.map_default = ch_obj["map_default"].toBool();
      // Task 6: hw_offset/offset/zero_offset 补齐 contains() 保护，与其他字段风格一致。
      cfg.hw_offset = (uint16_t)(ch_obj.contains("hw_offset")
                                     ? ch_obj["hw_offset"].toInt()
                                     : 0);
      cfg.offset = (uint16_t)(ch_obj.contains("offset")
                                  ? ch_obj["offset"].toInt()
                                  : 0);
      cfg.zero_offset = (uint16_t)(ch_obj.contains("zero_offset")
                                       ? ch_obj["zero_offset"].toInt()
                                       : 0);
      cfg.trig_type =
          ch_obj.contains("trig_type") ? ch_obj["trig_type"].toInt() : 0;
      cfg.view_index =
          ch_obj.contains("view_index") ? ch_obj["view_index"].toInt() : -1;
      cfg.v_offset =
          ch_obj.contains("v_offset") ? ch_obj["v_offset"].toInt() : 0;
      cfg.own_height =
          ch_obj.contains("own_height") ? ch_obj["own_height"].toInt() : -1;
      // Task 3: 读取原 MainWindow 路径补齐的字段。
      cfg.type = ch_obj.contains("type") ? ch_obj["type"].toInt() : 0;
      cfg.name = ch_obj.contains("name") ? ch_obj["name"].toString().toStdString()
                                         : std::string();
      cfg.colour = ch_obj.contains("colour")
                       ? ch_obj["colour"].toString().toStdString()
                       : std::string();
      // Guard: vfactor=0 is invalid (causes assertion failure in
      // dslDial::set_factor). Old config files saved in LA mode may
      // have vfactor=0 for DSO channels. Clamp to 1 (x1 probe default).
      cfg.vfactor = ch_obj.contains("vfactor")
                        ? static_cast<uint64_t>(ch_obj["vfactor"].toVariant().toULongLong())
                        : 0;
      if (cfg.vfactor == 0) {
        pxv_warn("SignalConfigStore: ch[%d] vfactor==0 in JSON, clamping to 1",
                 cfg.index);
        cfg.vfactor = 1;
      }
      cfg.trig_value = ch_obj.contains("trig_value")
                           ? static_cast<uint8_t>(ch_obj["trig_value"].toInt())
                           : 0;
      cfg.map_unit = ch_obj.contains("map_unit")
                         ? ch_obj["map_unit"].toString().toStdString()
                         : std::string();
      cfg.map_min =
          ch_obj.contains("map_min") ? ch_obj["map_min"].toDouble() : 0.0;
      cfg.map_max =
          ch_obj.contains("map_max") ? ch_obj["map_max"].toDouble() : 0.0;
      _signal_config.channels.push_back(cfg);
    }
  }

  _decoder_layout.clear();
  if (obj.contains("decoder_layout")) {
    for (const auto &v : obj["decoder_layout"].toArray()) {
      const QJsonObject o = v.toObject();
      DecoderLayoutState st;
      st.view_index =
          o.contains("view_index") ? o["view_index"].toInt() : -1;
      st.own_height =
          o.contains("own_height") ? o["own_height"].toInt() : -1;
      _decoder_layout[o["index"].toInt()] = st;
    }
  }

  _signal_config.is_valid = true;
}

void SignalConfigStore::decoder_layout_remove_at(int index) {
  DecoderLayoutMap next;
  for (const auto &[k, v] : _decoder_layout) {
    if (k == index)
      continue;
    next[k > index ? k - 1 : k] = v;
  }
  _decoder_layout.swap(next);
}

void SignalConfigStore::save_signal_config(
    const std::vector<std::shared_ptr<SignalModel>> &signal_models,
    const ChannelLayoutMap &channel_layout,
    const ChannelColourMap &channel_colours) {
  IDeviceConfigPort *agent = _device_port;
  if (!agent || !agent->have_instance()) {
    return;
  }

  // 捕获旧 work_mode（供 view_index 继承判断），必须在下方覆盖前读取。
  const int old_work_mode = _signal_config.work_mode;

  _signal_config.work_mode = agent->get_work_mode();

  /* Task 10/Phase 3: read operation_mode/channel_mode as strings (driver
   * config_get now returns g_variant_new_string). */
  agent->get_config_string(SR_CONF_OPERATION_MODE, _signal_config.operation_mode);
  agent->get_config_string(SR_CONF_CHANNEL_MODE, _signal_config.channel_mode);

  _signal_config.is_demo = agent->is_demo();

  if (_signal_config.is_demo)
    _signal_config.demo_operation_mode = agent->get_demo_operation_mode();

  // 保存旧配置的布局信息，用于为不在 channel_layout 中的通道（被禁用且
  // 已从 View 的 _own_signals 中移除的通道）保留其 v_offset / own_height。
  // view_index 的继承见下方 else 分支：仅在 work_mode 与通道类型都未变化时
  // 继承（修复禁用通道重新启用后排到尾部的问题），跨模式仍写 -1 由
  // normalize_view_indices() 按类型 + index 统一赋值，防止过期 view_index
  // 跨模式传播导致通道交错排序。
  std::map<ChannelLayoutKey, ChannelConfig> old_channels;
  for (const auto &ch : _signal_config.channels)
    old_channels[{ch.type, ch.index}] = ch;

  _signal_config.channels.clear();
  int mode = _signal_config.work_mode;
  for (const GSList *l = agent->get_channels(); l; l = l->next) {
    sr_channel *const probe = reinterpret_cast<sr_channel*>(l->data);

    // SignalModel is the source of truth for channel identity/metadata. Locate
    // the model for this channel up front, then read every field through it so a
    // single code path handles the normal case and the pre-init_signals() window
    // (no model exists yet) falls back to the sr_channel struct.
    std::shared_ptr<SignalModel> matched_model;
    for (auto m : signal_models) {
      if (m && m->index() == static_cast<int>(probe->index) &&
          m->type() == static_cast<int>(probe->type)) {
        matched_model = m;
        break;
      }
    }

    ChannelConfig cfg;
    cfg.index = matched_model ? static_cast<int>(matched_model->index()) : static_cast<int>(probe->index);
    // enabled: prefer SignalModel (the user-editable single source of truth);
    // fall back to sr_channel before a model exists.
    cfg.enabled = matched_model ? matched_model->enabled()
                               : (probe->enabled != FALSE);
    cfg.vdiv_mv = 0;
    cfg.coupling = 0;
    cfg.map_default = true;

    // type: prefer SignalModel (kept in sync with sr_channel by
    // commit_to_device); fall back to sr_channel.
    cfg.type = matched_model ? matched_model->type() : static_cast<int>(probe->type);
    // name: prefer SignalModel (the user-editable source of truth); fall back to
    // sr_channel->name.
    cfg.name = (matched_model && !matched_model->name().empty())
                   ? matched_model->name()
                   : (probe->name ? probe->name : "");

    // ROOT FIX: Use channel TYPE (not work mode) to decide whether to save
    // DSO/ANALOG fields. The device may have DSO channels even in LOGIC mode
    // (e.g. DSLogic/DSCope have both LOGIC + DSO channels). The old code
    // checked `mode == ANALOG || mode == DSO`, so in LA mode DSO channels
    // had vfactor=0 (the struct default), which caused assertion failures
    // when the file was loaded later (dslDial::set_factor assert(factor > 0)).
    if (cfg.type == SR_CHANNEL_DSO ||
        cfg.type == SR_CHANNEL_ANALOG) {
      // SR_CONF_PROBE_VDIV / SR_CONF_PROBE_COUPLING fork DSO keys deleted;
      // cfg.vdiv_mv / cfg.coupling keep their defaults (0). map_default is still
      // queried (key retained in pxvdef.h, migrated in Phase 2).
      bool map_default = true;
      agent->get_config_bool(SR_CONF_PROBE_MAP_DEFAULT, map_default, probe,
                             nullptr);
      cfg.map_default = map_default;

      // Fork sr_channel fields (hw_offset/offset/zero_offset/vfactor) removed
      // in upstream libsigrok. Read from SignalModel instead — model state
      // is the single source of truth (set_* methods sync to driver via
      // set_config_*).
      cfg.hw_offset = matched_model ? static_cast<uint16_t>(matched_model->hw_offset()) : 0;
      cfg.offset = matched_model ? static_cast<uint16_t>(matched_model->vertical_offset()) : 0;
      cfg.zero_offset = matched_model ? static_cast<uint16_t>(matched_model->zero_offset()) : 0;
      // Task 3: vfactor (DSO/ANALOG，原 MainWindow 路径 B 写入)。
      // Clamp to at least 1 — vfactor=0 is invalid (causes assertion failure
      // in dslDial::set_factor). When the current work mode is LOGIC, DSO
      // SignalModels may not have vfactor set, so the model value could be 0.
      uint64_t vf = matched_model ? static_cast<uint64_t>(matched_model->vfactor()) : 0;
      if (vf == 0) {
        pxv_warn("SignalConfigStore::save: ch[%d] vfactor==0 from model, clamping to 1",
                 cfg.index);
        vf = 1;
      }
      cfg.vfactor = vf;
    }

    // Task 3: DSO 触发电平原始值 (原 MainWindow 路径 trigValue)。
    if (mode == DSO) {
      cfg.trig_value = matched_model ? static_cast<uint8_t>(matched_model->trig_value()) : 0;
    }

    // Task 3: Analog 映射参数 (原 MainWindow 路径 mapUnit/mapMin/mapMax)。
    // Fork sr_channel.map_unit/min/max fields removed in upstream
    // libsigrok. SignalModel does not carry these (Analog mapping UI is
    // being deprecated) — stub to defaults.
    if (mode == ANALOG) {
      cfg.map_unit = "";
      cfg.map_min = 0.0;
      cfg.map_max = 0.0;
    }

    // R2: 保存 Logic 通道触发类型 (trig_type 存于 SignalModel，不在 sr_channel
    // 中)
    if (mode == LOGIC && matched_model) {
      cfg.trig_type = matched_model->trig_type();
    }

    // Task 3: 信号颜色（View 概念，过渡存放）。优先用 View 传入的 channel_colours
    // （与原 MainWindow 路径 B 一致，从 view::Signal::get_colour() 采集）；
    // 回退到 SignalModel::color()；再回退到 "default"。
    const ChannelLayoutKey channel_key{cfg.type, cfg.index};
    auto col_it = channel_colours.find(channel_key);
    if (col_it != channel_colours.end()) {
      cfg.colour = col_it->second;
    } else if (matched_model && !matched_model->color().empty()) {
      cfg.colour = matched_model->color();
    } else {
      cfg.colour = "default";
    }

    // UI 布局状态：从 channel_layout 按 index 匹配写入；map 中无此 index
    // 时不从旧配置继承 view_index（防止过期值跨模式传播），只继承
    // v_offset / own_height（不影响排序）。view_index 写 -1，由
    // normalize_view_indices() 按类型 + index 赋正确默认值。
    auto layout_it = channel_layout.find(channel_key);
    if (layout_it != channel_layout.end()) {
      cfg.view_index = layout_it->second.view_index;
      cfg.v_offset = layout_it->second.v_offset;
      cfg.own_height = layout_it->second.own_height;
    } else {
      auto old_it = old_channels.find(channel_key);
      if (old_it == old_channels.end()) {
        // Older JSON did not carry `type`; only that invalid type value may
        // fall back to index-only matching. Never alias two valid channel
        // types that happen to share an index.
        old_it = std::find_if(
            old_channels.begin(), old_channels.end(),
            [&cfg](const auto &entry) {
              return entry.first.index == cfg.index && entry.first.type == 0;
            });
      }
      if (old_it != old_channels.end()) {
        // 继承 v_offset / own_height。
        cfg.v_offset = old_it->second.v_offset;
        cfg.own_height = old_it->second.own_height;
        // 修复（禁用通道重新启用后排到尾部）：通道被禁用期间会被
        // SigSession::reload() 从 SignalModel 列表移除（reload 只为 enabled
        // 通道建模型），View 侧 Removed 事件随之删除其 view::Signal ——
        // 之后任何 save_signal_config 的 channel_layout 里都没有该通道。
        // 原逻辑此时把 view_index 强制写 -1，重新启用后归一化把它排到
        // 所有显式 view_index 通道之后（尾部）。
        // 现在仅在 work_mode 与通道类型都未变化时继承 view_index，保持
        // 原防跨模式过期传播的设计意图（跨模式仍写 -1）。
        if (old_work_mode == mode && old_it->second.type == cfg.type &&
            old_it->second.view_index >= 0) {
          cfg.view_index = old_it->second.view_index;
        } else {
          cfg.view_index = -1;
        }
      }
    }

    _signal_config.channels.push_back(cfg);
  }

  _signal_config.is_valid = true;
}

void SignalConfigStore::apply_signal_config() {
  IDeviceConfigPort *agent = _device_port;
  if (!agent || !agent->have_instance() || !_signal_config.is_valid) {
    return;
  }

  int cur_mode = agent->get_work_mode();
  if (_signal_config.work_mode != cur_mode) {
    // set_work_mode() handles both DSL/PXLogic (driver-side SR_CONF_DEVICE_MODE)
    // and demo/file/compat (app-layer cache). No need to guard with is_dsl_device().
    agent->set_work_mode(_signal_config.work_mode);
  }

  /* Task 10/Phase 3: write operation_mode/channel_mode as strings (driver
   * config_set uses std_str_idx). Skip empty strings — a .pxc saved from a
   * device that doesn't support these keys stores "", and passing "" to the
   * driver's std_str_idx validation returns SR_ERR_ARG (logged as a warning
   * by DeviceAgent::set_config). */
  if (!_signal_config.operation_mode.isEmpty())
    agent->set_config_string(SR_CONF_OPERATION_MODE,
                            _signal_config.operation_mode.toUtf8().constData());
  if (!_signal_config.channel_mode.isEmpty())
    agent->set_config_string(SR_CONF_CHANNEL_MODE,
                            _signal_config.channel_mode.toUtf8().constData());

  if (_signal_config.is_demo && !_signal_config.demo_operation_mode.isEmpty()) {
    agent->set_config_string(
        SR_CONF_PATTERN_MODE,
        _signal_config.demo_operation_mode.toLocal8Bit().data());
  }

  int mode = _signal_config.work_mode;
  uint64_t previous_adc = 0;
  const bool single_adc = mode == ANALOG && agent->get_adc_channel(previous_adc);
  uint64_t ordinal = 0;
  uint64_t selected_adc = 0;
  bool found_adc = false;
  for (const GSList *l = agent->get_channels(); l; l = l->next) {
    sr_channel *const probe = reinterpret_cast<sr_channel*>(l->data);
    if (!probe)
      continue;
    // Task 3: 按 (type, index) 匹配 ChannelConfig。混合设备上 LOGIC 与 DSO
    // 通道的 index 各自独立编号，仅按 index 匹配会把 LOGIC 配置写到同号的
    // DSO probe 上（enabled 的类型守卫挡住了 enable，但 name 恢复会串写）。
    // 旧 .pxc 的 type 为 0 时回退到 index-only 匹配。
    const ChannelConfig *cfg_ptr = nullptr;
    for (const auto &c : _signal_config.channels) {
      if (c.index == static_cast<int>(probe->index) &&
          (c.type == static_cast<int>(probe->type) || c.type == 0)) {
        cfg_ptr = &c;
        break;
      }
    }
    // Count disabled and missing inputs too: A1 can be the only entry
    // saved in this tab, and its physical index can follow D0-D15.
    const bool adc_input = single_adc && probe->type == SR_CHANNEL_ANALOG;
    if (adc_input) {
      if (!found_adc && cfg_ptr && cfg_ptr->enabled) {
        selected_adc = ordinal;
        found_adc = true;
      }
      ++ordinal;
    }
    if (!cfg_ptr)
      continue;
    const ChannelConfig &cfg = *cfg_ptr;

    // Only restore the saved enabled state for channels whose type matches
    // the current work mode. Channels of a different type (e.g. logic channels
    // when in DSO mode) must remain disabled — otherwise demo_prepare_data()
    // detects has_enabled_other and skips the SR_DF_DSO path, leaving the DSO
    // view empty. This mirrors switch_work_mode()'s channel-type filtering.
    bool should_enable = cfg.enabled;
    if (mode == LOGIC && probe->type != SR_CHANNEL_LOGIC)
      should_enable = false;
    else if (mode == DSO && probe->type != SR_CHANNEL_DSO)
      should_enable = false;
    else if (mode == ANALOG && probe->type != SR_CHANNEL_ANALOG)
      should_enable = false;
    else if (mode == MSO && probe->type != SR_CHANNEL_LOGIC &&
             probe->type != SR_CHANNEL_ANALOG)
      should_enable = false;

    if (!adc_input)
      agent->enable_probe(probe, should_enable);

    // Task 3: 通道名（所有模式，原 MainWindow 路径 B 写 probe->name）。
    if (!cfg.name.empty()) {
      // sr_channel owns its name (g_strdup'ed by libsigrok). Free the old
      // value before replacing it — the previous code leaked one string per
      // channel on every apply (i.e. on every tab switch).
      if (probe->name) {
        g_free(probe->name);
        probe->name = nullptr;
      }
      probe->name = g_strdup(cfg.name.c_str());
    }

    if (mode == ANALOG || mode == DSO) {
      // SR_CONF_PROBE_VDIV / SR_CONF_PROBE_COUPLING fork DSO keys deleted;
      // only map_default is restored (key retained in pxvdef.h).
      agent->set_config_bool(SR_CONF_PROBE_MAP_DEFAULT, cfg.map_default,
                             probe, nullptr);
      // Fork sr_channel fields (hw_offset/offset/zero_offset/vfactor) are not
      // present on upstream libsigrok's sr_channel. The set_config_* calls
      // above sync the driver state; the SignalModel-side state is restored
      // separately by SigSession when it rebuilds SignalModels from the
      // loaded config (see SigSession::load_config or equivalent).
    }

    // Task 3: DSO 触发电平原始值 (原 MainWindow 路径 B 写 probe->trig_value)。
    // Fork sr_channel.trig_value field removed in upstream libsigrok —
    // trigger value is restored to SignalModel via set_trig_value() by the
    // session restore path.
    if (mode == DSO) {
      // no-op: probe->trig_value write removed
    }

    // Task 3: Analog 映射参数 (原 MainWindow 路径 B 写 probe->map_unit/min/max)。
    // Fork sr_channel.map_unit/min/max fields removed in upstream
    // libsigrok — Analog mapping UI is being deprecated, stub to defaults.
    if (mode == ANALOG) {
      // no-op: probe->map_unit/min/max writes removed
    }
  }

  // Legacy profiles with no selection default to the first analog input.
  if (single_adc && ordinal && !agent->set_adc_channel(selected_adc)) {
    pxv_warn("Could not restore ADC input %llu, retaining hardware selection",
             static_cast<unsigned long long>(selected_adc));
    agent->set_adc_channel(previous_adc);
  }

  // Safety net: ensure at least one channel of the current work mode's type
  // remains enabled. The saved .pxc may carry stale enabled=false for all
  // channels of the active mode (e.g. demo2.pxc saved with all ANALOG
  // channels disabled). Without this, SigSession::reload() finds no enabled
  // channel of the active mode → "Unable to create any channel" →
  // clear_signals() → viewport disappears. switch_work_mode() had correctly
  // enabled the mode's channels, but apply_signal_config() then overwrote
  // them with the stale saved state. Force-enable the first channel of the
  // active mode type if none survived.
  {
    sr_channel *first_mode_ch = nullptr;
    bool any_mode_enabled = false;
    for (const GSList *l = agent->get_channels(); l; l = l->next) {
      sr_channel *const probe = reinterpret_cast<sr_channel*>(l->data);
      if (!probe)
        continue;
      bool is_mode_type = false;
      switch (mode) {
      case LOGIC:  is_mode_type = (probe->type == SR_CHANNEL_LOGIC);  break;
      case DSO:    is_mode_type = (probe->type == SR_CHANNEL_DSO);    break;
      case ANALOG: is_mode_type = (probe->type == SR_CHANNEL_ANALOG); break;
      case MSO:    is_mode_type = (probe->type == SR_CHANNEL_LOGIC ||
                                   probe->type == SR_CHANNEL_ANALOG); break;
      default: break;
      }
      if (!is_mode_type)
        continue;
      if (!first_mode_ch)
        first_mode_ch = probe;
      if (probe->enabled) {
        any_mode_enabled = true;
        break;
      }
    }
    if (!any_mode_enabled && first_mode_ch) {
      agent->enable_probe(first_mode_ch, true);
      pxv_warn("apply_signal_config: all %d-mode channels were disabled "
               "in .pxc; force-enabling ch[%d] '%s' to avoid empty viewport",
               mode, first_mode_ch->index,
               first_mode_ch->name ? first_mode_ch->name : "(nullptr)");
    }
  }
}

void SignalConfigStore::apply_pending_config() {
  if (_pending_device_config.is_valid) {
    _signal_config = _pending_device_config;
    apply_signal_config();
    _pending_device_config = SignalConfig();
  }
}

bool SignalConfigStore::has_signal_config() const {
  return _signal_config.is_valid;
}

bool SignalConfigStore::has_pending_config() const {
  return _pending_device_config.is_valid;
}

} // namespace data
} // namespace pv
