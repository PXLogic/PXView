/*
 * This file is part of the PXView project.
 * PXView is based on DSView.
 * PXView is based on PulseView.
 *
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

#ifndef PXVIEW_PV_DEVICEOPTIONSDOCK_H
#define PXVIEW_PV_DEVICEOPTIONSDOCK_H

#include <QCheckBox>
#include <QFrame>
#include <QGridLayout>
#include <QJsonObject>
#include <QLabel>
#include <QShowEvent>
#include <QTimer>
#include <QVBoxLayout>
#include <vector>
#include <QPointer>

#include "pv/session/deviceagent.h"
#include "pv/dialogs/deviceoptions.h"
#include "pv/interface/icontextaware.h"
#include "pv/prop/binding/deviceoptions.h"
#include "pv/prop/binding/probeoptions.h"
#include "pv/data/model/signalmodel.h"
#include "pv/session/sigsession.h"
#include "pv/ui/uimanager.h"

namespace pv {

namespace dock {

class DeviceOptionsDock : public QWidget,
                          public IUiWindow,
                          public IChannelCheck,
                          public IContextAware {
  Q_OBJECT

public:
  DeviceOptionsDock(QWidget *parent, SigSession *session);
  ~DeviceOptionsDock();

  void update_view();
  void on_mode_changed();
  void device_updated();
  void update_widgets_status();

  void bind_context(TabContext *ctx) override;
  void unbind_context() override;

  QJsonObject get_session();
  void set_session(QJsonObject &obj);

  void set_sampling_widget(QWidget *widget);

signals:
  void settings_applied();
  // 命令/通知拆分（2026-09-16）：设备选项批量提交通道。由 dock_manager
  // 直连 MainWindow::apply_end_device_options()（demo pattern 转移），
  // 取代已退役的 EndDeviceOptions 事件（事件订阅者不得暗改状态）。
  void device_options_committed();

private:
  QLayout *get_property_form(QWidget *parent);
void logic_probes(QVBoxLayout &layout);
void analog_probes(QGridLayout &layout);
void dso_probes(QGridLayout &layout);
QString dynamic_widget(QLayout *lay);
  void set_all_probes(bool set);
  void enable_max_probes();
  void build_dynamic_panel();
  // 只重建"数字/模拟通道"方块网格（不碰通道模式单选按钮组）。
  // 切换通道模式时 PXLogic 驱动会增删 sdi->channels，方块数量必须跟着变；
  // 但整面板重建会 delete 单选按钮 → 文字抖动，故抽成局部刷新。
  void rebuild_channel_labels(bool &has_digital, bool &has_analog,
                              int &row_count, int &channel_line_height);
  void refresh_channel_grid();
  void update_dynamic_panel_visibility(bool visible);
  void rebuild_bindings();
  void build_mode_section();
  void try_resize_scroll();
  // 无设备实例时给容器留一个说明标签，避免整个设备选项面板空白。
  void show_no_device_placeholder();
  void refresh_channel_checks();
  void channel_checkbox_clicked(QCheckBox *sc);
  void ChannelChecked(int index, QObject *object);

  // ---- SignalModel-backed channel accessors ----
  //
  // SignalModel is the source of truth for the user-visible channel state
  // (name / enabled / type). These resolve the model for a channel and fall
  // back to the sr_channel struct when no model exists yet — which happens
  // before SigSession::init_signals() has run, after a device switch, and in
  // headless/no-device states.
  //
  // Writes go through the model so both sides stay in sync: SignalModel
  // mirrors every change back into sr_channel, which libsigrok reads directly
  // (session.c refuses to start a capture with no enabled channel;
  // session_driver.c dispatches the LOGIC/ANALOG/DSO feeds by ch->type).
  //
  // `notify` is forwarded to SignalModel::set_enabled(). Pass false while
  // this dock is (re)building its own widgets — visibility_changed() ends up
  // in View::signals_changed(), a synchronous full relayout, and emitting it
  // from inside the construction loop re-enters the View. Those call sites
  // refresh the View once afterwards via DeviceOptionsUpdated instead.
  std::shared_ptr<data::SignalModel> model_for_probe(const sr_channel *probe);
  bool channel_enabled(const sr_channel *probe);
  int channel_type(const sr_channel *probe);
  QString channel_name(const sr_channel *probe);
  void set_channel_enabled(sr_channel *probe, bool enabled,
                           bool notify = true);

  void UpdateLanguage() override;
  void UpdateTheme() override;
  void UpdateFont() override;

  void retranslateUi();

  void showEvent(QShowEvent *event) override;
  void hideEvent(QHideEvent *event) override;

private slots:
  void on_property_committed();
  void commit_channels();
  void enable_all_probes();
  void disable_all_probes();
  void zero_adj();
  void mode_check_timeout();
  void channel_check();
  void analog_channel_check();
  void on_calibration();
  void on_analog_channel_enable();
  void on_anlog_tab_changed(int index);

private:
  std::vector<QPointer<QCheckBox>> _probes_checkBox_list;
  QTimer _mode_check_timer;
  /* Task 10/Phase 3: OPERATION_MODE config_get returns a string now. */
  QString _opt_mode;
  QWidget *_scroll_panel;
  QWidget *_container_panel;
  QVBoxLayout *_container_lay;
  QWidget *_dynamic_panel;
  // 通道方块网格指针：供 channel_check() 局部重建方块使用，避免整面板重建
  // 导致的单选按钮文字抖动。全量重建时由 build_dynamic_panel() 置空。
  QPointer<QGridLayout> _digital_grid;
  QPointer<QGridLayout> _analog_grid;
  int _width;
  int _groupHeight1;
  int _groupHeight2;
  std::atomic<bool> _isBuilding{false};
  DeviceAgent *_device_agent;
  int _cur_analog_tag_index;
  QString _demo_operation_mode;
  pv::prop::binding::DeviceOptions *_device_options_binding;
  std::vector<pv::prop::binding::ProbeOptions *> _probe_options_binding_list;
  std::vector<ChannelModePair> _channel_mode_indexs;
  std::vector<struct sr_channel *> _dso_channel_list;
  std::vector<bool> _lst_probe_enabled_status;
  SigSession *_session;
  data::ICaptureControl *_capture = nullptr;
  TabContext *_context;
  QWidget *_sampling_settings_widget;
};

} // namespace dock
} // namespace pv

#endif // PXVIEW_PV_DEVICEOPTIONSDOCK_H
