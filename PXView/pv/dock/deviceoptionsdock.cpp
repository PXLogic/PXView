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

#include "pv/dock/deviceoptionsdock.h"

#include <QAbstractButton>
#include <QScrollArea>
#include <QScrollBar>
#include <QComboBox>
#include <QDoubleSpinBox>
#include <QElapsedTimer>
#include <QFrame>
#include <QGuiApplication>
#include <QHBoxLayout>
#include <QHideEvent>
#include <QLabel>
#include <QLayoutItem>
#include <QLineEdit>
#include <QListWidget>
#include <QPushButton>
#include <QRadioButton>
#include <QScreen>
#include <QTabWidget>
#include <QThreadPool>
#include <QToolButton>
#include <QPointer>
#include <cassert>

#include "pv/core/appcontrol.h"
#include "pv/config/appconfig.h"
#include "pv/core/eventbus.h"
#include "pv/data/document/sessiondocument.h"
#include "pv/session/deviceagent.h"
#include "pv/base/pxvdef.h"
#include "pv/interface/icallbacks.h"
#include "pv/base/log.h"
#include "pv/prop/enum.h"
#include "pv/prop/property.h"
#include "pv/prop/string.h"
#include "pv/session/sigsession.h"
#include "pv/session/tabcontext.h"
#include "pv/ui/dockfonts.h"
#include "pv/ui/fn.h"
#include "pv/core/langresource.h"
#include "pv/ui/msgbox.h"
#include "pv/ui/toast.h"
#include "pv/view/view.h"


using namespace std;

namespace pv {
namespace dock {

DeviceOptionsDock::DeviceOptionsDock(QWidget *parent, SigSession *session)
    : QWidget(parent), _session(session), _capture(session), _context(nullptr) {
  _scroll_panel = nullptr;
  _container_panel = nullptr;
  _container_lay = nullptr;
  _dynamic_panel = nullptr;
  _width = 0;
  _groupHeight1 = 0;
  _groupHeight2 = 0;
  _isBuilding = false;
  _cur_analog_tag_index = 0;
  _opt_mode = 0;
  _sampling_settings_widget = nullptr;

  _device_agent = session->get_device();
  _device_options_binding = nullptr;

  this->setObjectName("dock_device_options_scroll");

  _container_panel = new QWidget();
  _container_lay = new QVBoxLayout();
  _container_lay->setDirection(QBoxLayout::TopToBottom);
  _container_lay->setAlignment(Qt::AlignTop);
  _container_lay->setContentsMargins(12, 10, 12, 10);
  _container_lay->setSpacing(10);
  _container_panel->setLayout(_container_lay);

  QVBoxLayout *mainLay = new QVBoxLayout(this);
  mainLay->setContentsMargins(0, 0, 0, 0);
  mainLay->setSpacing(0);
  mainLay->addWidget(_container_panel);
  mainLay->addStretch();

  if (_device_agent->have_instance()) {
    _device_options_binding = new pv::prop::binding::DeviceOptions(_session);

    if (_sampling_settings_widget) {
      _container_lay->addWidget(_sampling_settings_widget);

      QFrame *sep0 = new QFrame(_container_panel);
      sep0->setObjectName("dock_section_separator");
      sep0->setFrameShape(QFrame::HLine);
      _container_lay->addWidget(sep0);
    }

    this->build_dynamic_panel();

    // 通道和 Mode 之间的分隔线
    QFrame *sep_mode = new QFrame(_container_panel);
    sep_mode->setObjectName("dock_section_separator");
    sep_mode->setFrameShape(QFrame::HLine);
    _container_lay->addWidget(sep_mode);

    // Mode 部分
    QLabel *mode_title = new QLabel(
        L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MODE), "Mode"), _container_panel);
    mode_title->setObjectName("dock_section_title");
    mode_title->setFont(dock_font_section_title());
    mode_title->setProperty("lang_id", S_ID(IDS_DLG_MODE));
    QWidget *mode_section = new QWidget(_container_panel);
    mode_section->setObjectName("dock_mode_section");
    QVBoxLayout *mode_vbox = new QVBoxLayout(mode_section);
    mode_vbox->setContentsMargins(0, 0, 0, 0);
    mode_vbox->setSpacing(5);
    mode_vbox->addWidget(mode_title);
    QWidget *mode_inner = new QWidget(mode_section);
    QLayout *props_lay = get_property_form(mode_inner);
    props_lay->setContentsMargins(5, 8, 5, 10);
    mode_vbox->addWidget(mode_inner);
    mode_vbox->setAlignment(Qt::AlignTop);
    _container_lay->addWidget(mode_section);

    _device_agent->get_config_string(SR_CONF_OPERATION_MODE, _opt_mode);

    if (_device_agent->is_demo())
      _demo_operation_mode = _device_agent->get_demo_operation_mode();

    try_resize_scroll();
  } else {
    // 启动时就没有可用设备：同样留一个说明，避免面板全空。
    show_no_device_placeholder();
  }

  connect(&_mode_check_timer, &QTimer::timeout, this,
          &DeviceOptionsDock::mode_check_timeout);

  _mode_check_timer.setInterval(500);

  ADD_UI(this);
}

DeviceOptionsDock::~DeviceOptionsDock() {
  REMOVE_UI(this);
  for (auto ptr : _probe_options_binding_list) {
    delete ptr;
  }
  _probe_options_binding_list.clear();

  delete _device_options_binding;
  _device_options_binding = nullptr;
}

void DeviceOptionsDock::ChannelChecked(int index, QObject *object) {
  (void)index;

  QCheckBox *sc = dynamic_cast<QCheckBox *>(object);
  channel_checkbox_clicked(sc);
  commit_channels();
}

void DeviceOptionsDock::on_property_committed() { emit settings_applied(); }

// ---------------------------------------------------------------------------
// SignalModel-backed channel accessors
//
// The dock used to read and write sr_channel fields directly. SignalModel is
// the source of truth for those fields, so every access now goes through it,
// with the struct as fallback for channels that have no model yet.
// ---------------------------------------------------------------------------
std::shared_ptr<data::SignalModel>
DeviceOptionsDock::model_for_probe(const sr_channel *probe) {
  if (probe == nullptr || _session == nullptr)
    return nullptr;
  return _session->get_signal_by_index(static_cast<int>(probe->index),
                                       static_cast<int>(probe->type));
}

bool DeviceOptionsDock::channel_enabled(const sr_channel *probe) {
  if (auto m = model_for_probe(probe))
    return m->enabled();
  return probe != nullptr && probe->enabled;
}

int DeviceOptionsDock::channel_type(const sr_channel *probe) {
  if (auto m = model_for_probe(probe))
    return m->type();
  return probe != nullptr ? probe->type : static_cast<int>(SR_CHANNEL_LOGIC);
}

QString DeviceOptionsDock::channel_name(const sr_channel *probe) {
  if (auto m = model_for_probe(probe)) {
    if (!m->name().empty())
      return QString::fromStdString(m->name());
  }
  return (probe != nullptr && probe->name != nullptr)
             ? QString::fromUtf8(probe->name)
             : QString();
}

void DeviceOptionsDock::set_channel_enabled(sr_channel *probe,
                                            bool enabled, bool notify) {
  if (auto m = model_for_probe(probe)) {
    m->set_enabled(enabled, notify);
    return;
  }
  // No model yet (e.g. before init_signals()). Keep the struct in sync so the
  // device still sees the change; the model picks it up when it is created.
  if (probe != nullptr)
    probe->enabled = enabled ? TRUE : FALSE;
}

void DeviceOptionsDock::commit_channels() {
  using namespace Qt;
  bool hasEnabled = false;

  int mode = _device_agent->get_work_mode();
  if (mode == LOGIC || mode == ANALOG || mode == MSO) {
    // _probes_checkBox_list 的对齐规则随模式变化（见 build_dynamic_panel()）：
    //   LOGIC/MSO — logic_probes() 为 get_channels() 每个通道推一个复选框
    //               （DSO 通道为隐藏复选框），与通道列表 1:1。
    //   ANALOG    — analog_probes() 遇非 ANALOG 通道直接 continue，只推
    //               ANALOG 通道复选框，所以列表长度 = 模拟通道数（通常 2）。
    // 必须按「该通道有没有复选框」递增索引，否则 A0/A1 会读到 D0/D1 的
    // 勾选态（或索引越界后直接 break，勾选完全不生效）。
    //
    // 参考 WeActStudio.U3LogicAnalyzer pulseview/pv/popups/channels.cpp：
    // 硬件 ADC 一次只能采一路（DMA 限制），A0/A1 必须互斥，且选中通道要与
    // SR_CONF_ADC_CHANNEL 保持一致。
    const bool analog_only_list = (mode == ANALOG);
    uint64_t adc_ch = 0;
    const bool single_adc = (mode == ANALOG) &&
                            _device_agent->get_adc_channel(adc_ch);
    if (single_adc) {
      // In ANALOG mode the list contains only analog inputs in driver order.
      for (size_t i = 0; i < _probes_checkBox_list.size(); ++i) {
        const auto &box = _probes_checkBox_list[i];
        if (box && box->isChecked()) {
          adc_ch = i;
          break;
        }
      }
      if (!_device_agent->set_adc_channel(adc_ch)) {
        pxv_warn("Failed to select ADC input %llu",
                 static_cast<unsigned long long>(adc_ch));
        refresh_channel_checks();
        return;
      }
    }

    int index = 0;
    int analog_ordinal = 0;
    for (const GSList *l = _device_agent->get_channels(); l; l = l->next) {
      sr_channel *const probe = reinterpret_cast<sr_channel*>(l->data);
      if (!probe) {
        pxv_warn("%s", "DeviceOptionsDock: probe is nullptr in channel loop, skipping");
        if (!analog_only_list)
          index++;
        continue;
      }
      assert(probe);
      const int probe_type = channel_type(probe);
      if (analog_only_list && probe_type != SR_CHANNEL_ANALOG)
        continue;
      if (index >= static_cast<int>(_probes_checkBox_list.size())) {
        const QString ch_name = channel_name(probe);
        pxv_warn("commit_channels: index %d >= _probes_checkBox_list size %d "
                 "(mode=%d, ch[%d] '%s' type=%d) — list out of sync, skipping",
                 index, static_cast<int>(_probes_checkBox_list.size()), mode,
                 probe->index,
                 qPrintable(ch_name.isEmpty() ? QString("(nullptr)") : ch_name),
                 probe_type);
        break;
      }
      QCheckBox *const box = _probes_checkBox_list.at(index);
      index++;
      bool want = box ? box->isChecked() : false;
      if (single_adc && probe_type == SR_CHANNEL_ANALOG) {
        want = (static_cast<uint64_t>(analog_ordinal) == adc_ch);
        if (box && box->isChecked() != want)
          box->setChecked(want);
      }
      if (probe_type == SR_CHANNEL_ANALOG)
        analog_ordinal++;
      // notify=true: this is a user-driven checkbox change, so the View needs
      // the visibility_changed() relayout SignalModel emits.
      if (box) set_channel_enabled(probe, want);
      if (channel_enabled(probe))
        hasEnabled = true;
    }
  } else {
    hasEnabled = true;
  }

  if (hasEnabled) {
    auto it = _probe_options_binding_list.begin();
    while (it != _probe_options_binding_list.end()) {
      const auto &probe_props = (*it)->properties();

      for (auto p : probe_props) {
        p->commit();
      }
      it++;
    }

    QTimer::singleShot(0, this, [this]() {
      // 命令阶段：显式触发 Core 状态收敛（模型重建 + View 终态重建），
      // 不再依赖 DeviceOptionsUpdated 订阅者代劳（命令/通知拆分约定）。
      _session->apply_device_options();
      // 通知阶段：dock 重读驱动 / API 客户端推送。
      _session->broadcast_async<interface::DeviceOptionsUpdated>({});
      // 提交收尾命令：demo pattern 转移（信号直连，原 EndDeviceOptions
      // 事件订阅者逻辑）。
      emit device_options_committed();
      emit settings_applied();
    });
  } else {
    QString strMsg(
        L_S(STR_PAGE_MSG, S_ID(IDS_MSG_ALL_CHANNEL_DISABLE),
            "All channel disabled! Please enable at least one channel."));
    pv::ui::Toast::show(this, strMsg, pv::ui::Toast::Level::Warning);
  }
}

QLayout *DeviceOptionsDock::get_property_form(QWidget *parent) {
  QGridLayout *const layout = new QGridLayout(parent);
  layout->setVerticalSpacing(6);
  const auto &properties = _device_options_binding->properties();

  QFont labelFont = dock_font_label();
  QFont contentFont = dock_font_content();
  QFontMetrics fm(labelFont);

  int maxLabelWidth = 0;
  int i = 0;
  for (auto p : properties) {
    const QString label = p->labeled_widget() ? QString() : p->label();
    QString lable_text = "";

    if (label != "") {
      QByteArray bytes = label.toLocal8Bit();
      const char *lang_str = LangResource::Instance()->get_lang_text(
          STR_PAGE_DSL, bytes.data(), bytes.data());
      lable_text = QString::fromUtf8(lang_str);
    }

    QWidget *wid = p->get_widget_live(parent);

    // Property::get_widget may return nullptr when the underlying getter fails
    // (e.g. driver doesn't support the key). Skip such properties instead of
    // dereferencing a nullptr widget pointer.
    if (!wid) {
      pxv_info("DeviceOptionsDock: skipping property '%s' — get_widget returned nullptr",
               p->label().toUtf8().constData());
      continue;
    }

    if (p->labeled_widget()) {
      wid->setFont(contentFont);
      wid->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
      layout->addWidget(wid, i, 0, 1, 3);
    } else {
      QLabel *lb = new QLabel(lable_text, parent);
      lb->setObjectName("dock_label");
      lb->setFont(labelFont);
      lb->setProperty("lang_src", label);
      lb->setProperty("lang_page", STR_PAGE_DSL);
      layout->addWidget(lb, i, 0, Qt::AlignRight | Qt::AlignVCenter);

      // For path/dir properties, split the browse button and line edit
      // into separate grid columns so all line edits stay equal width.
      prop::String *sp = dynamic_cast<prop::String *>(p);
      if (sp && sp->is_path_or_dir()) {
        QToolButton *btn = sp->get_browse_btn();
        QLineEdit *lineEdit = sp->get_line_edit();

        QLayout *cl = wid->layout();
        if (cl) {
          while (cl->count() > 0)
            cl->takeAt(0);
        }

        if (btn) {
          btn->setParent(parent);
          btn->setFont(contentFont);
          btn->setFixedWidth(28);
          layout->addWidget(btn, i, 1, Qt::AlignVCenter);
        }
        if (lineEdit) {
          lineEdit->setParent(parent);
          lineEdit->setFont(contentFont);
          lineEdit->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
          layout->addWidget(lineEdit, i, 2);
        }
        wid->hide();
      } else {
        wid->setFont(contentFont);
        wid->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Fixed);
        layout->addWidget(wid, i, 2);
      }

      int labelWidth = fm.boundingRect(lable_text).width() + 15;
      if (labelWidth > maxLabelWidth)
        maxLabelWidth = labelWidth;
    }

    layout->setRowMinimumHeight(i, 28);

    connect(p, &pv::prop::Property::committed, this,
            &DeviceOptionsDock::on_property_committed);

    i++;
  }

  for (int row = 0; row < layout->rowCount(); row++) {
    QLayoutItem *labelItem = layout->itemAtPosition(row, 0);
    if (labelItem && labelItem->widget()) {
      QLabel *lb = qobject_cast<QLabel *>(labelItem->widget());
      if (lb)
        lb->setFixedWidth(maxLabelWidth);
    }
  }

  layout->setColumnMinimumWidth(0, maxLabelWidth);
  layout->setColumnStretch(0, 0);
  layout->setColumnStretch(1, 0);
  layout->setColumnStretch(2, 1);
  layout->setAlignment(Qt::AlignLeft | Qt::AlignTop);
  return layout;
}

void DeviceOptionsDock::logic_probes(QVBoxLayout &layout) {
  using namespace Qt;

  layout.setSpacing(6);

  int row1 = 0;
  int row2 = 0;
  int contentHeight = 0;

  QFont contentFont = dock_font_content();

  if (_device_agent->get_work_mode() == LOGIC) {
    GVariant *gvar_opts =
        _device_agent->get_config_list(nullptr, SR_CONF_CHANNEL_MODE);

    if (gvar_opts != nullptr) {
      /* Task 10.6: config_list now returns a GVariant string array
       * (g_variant_new_strv) instead of a uint64 bare-pointer cast.
       * Note: g_variant_get_strv returns pointers into the GVariant's
       * internal buffer — the variant must NOT be unref'd until we're
       * done using strs[]. Unref after the loop, just before g_free. */
      gsize n_items;
      const gchar **strs = g_variant_get_strv(gvar_opts, &n_items);

      /* Task 10/Phase 3: driver config_get now returns the current channel
       * mode as a string (channel_mode_str[ch_mode]). Compare against the
       * filtered list strings to highlight the matching radio button —
       * the filtered list index does NOT equal the PX_CHANNEL_ID, so the
       * old `ch_mode == (int)i` comparison was wrong. */
      QString cur_ch_mode;
      _device_agent->get_config_string(SR_CONF_CHANNEL_MODE, cur_ch_mode);
      _channel_mode_indexs.clear();

      for (gsize i = 0; i < n_items; i++) {
        row1++;
        QString mode_bt_text = QString::fromUtf8(
            LangResource::Instance()->get_lang_text(
                STR_PAGE_DSL, strs[i], strs[i]));
        QRadioButton *mode_button = new QRadioButton(mode_bt_text);
        mode_button->setFont(contentFont);
        mode_button->setProperty("lang_src", QString::fromUtf8(strs[i]));
        mode_button->setProperty("lang_page", STR_PAGE_DSL);
        ChannelModePair mode_index;
        mode_index.key = mode_button;
        mode_index.value = QString::fromUtf8(strs[i]);
        _channel_mode_indexs.push_back(mode_index);

        layout.addWidget(mode_button);
        contentHeight += mode_button->sizeHint().height();

        connect(mode_button, &QRadioButton::clicked, this,
                &DeviceOptionsDock::channel_check);

        if (cur_ch_mode == QString::fromUtf8(strs[i]))
          mode_button->setChecked(true);
      }

      g_variant_unref(gvar_opts);
      g_free((gpointer)strs);
    }
  }

  int channel_line_height = 0;

  // --- Digital (ChannelType::Logic) channel group ---
  QWidget *digital_group = new QWidget();
  QVBoxLayout *digital_lay = new QVBoxLayout(digital_group);
  digital_lay->setContentsMargins(0, 0, 0, 0);
  digital_lay->setSpacing(4);

  QLabel *digital_title = new QLabel(
      L_S(STR_PAGE_DLG, S_ID(IDS_DLG_DIGITAL_CHANNEL), "Digital Channel"),
      digital_group);
  digital_title->setObjectName("dock_section_title");
  digital_title->setFont(dock_font_section_title());
  digital_title->setProperty("lang_id", S_ID(IDS_DLG_DIGITAL_CHANNEL));
  digital_lay->addWidget(digital_title);

  QWidget *digital_grid_widget = new QWidget();
  QGridLayout *digital_grid = new QGridLayout(digital_grid_widget);
  digital_grid->setContentsMargins(0, 0, 0, 0);
  digital_grid->setSpacing(3);
  digital_lay->addWidget(digital_grid_widget);
  _digital_grid = digital_grid;

  // --- ChannelType::Analog channel group ---
  QWidget *analog_group = new QWidget();
  QVBoxLayout *analog_lay = new QVBoxLayout(analog_group);
  analog_lay->setContentsMargins(0, 0, 0, 0);
  analog_lay->setSpacing(4);

  QLabel *analog_title = new QLabel(
      L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ANALOG_CHANNEL), "ChannelType::Analog Channel"),
      analog_group);
  analog_title->setObjectName("dock_section_title");
  analog_title->setFont(dock_font_section_title());
  analog_title->setProperty("lang_id", S_ID(IDS_DLG_ANALOG_CHANNEL));
  analog_lay->addWidget(analog_title);

  QWidget *analog_grid_widget = new QWidget();
  QGridLayout *analog_grid = new QGridLayout(analog_grid_widget);
  analog_grid->setContentsMargins(0, 0, 0, 0);
  analog_grid->setSpacing(3);
  analog_lay->addWidget(analog_grid_widget);
  _analog_grid = analog_grid;

  bool has_digital = false;
  bool has_analog = false;
  rebuild_channel_labels(has_digital, has_analog, row2, channel_line_height);

  if (has_digital)
    layout.addWidget(digital_group);
  else
    digital_group->setVisible(false);

  // In LOGIC mode, hide the analog channel selection group.
  // The group widget (and its checkboxes) must remain alive so that
  // _probes_checkBox_list indices stay aligned with get_channels().
  if (has_analog) {
    layout.addWidget(analog_group);
    if (_device_agent->get_work_mode() == LOGIC)
      analog_group->setVisible(false);
  } else {
    analog_group->setVisible(false);
  }

  QWidget *space = new QWidget();
  space->setFixedHeight(10);
  layout.addWidget(space);
  contentHeight += 10;

  QHBoxLayout *line_lay = new QHBoxLayout();
  layout.addLayout(line_lay);
  line_lay->setSpacing(10);

  QPushButton *enable_all_probes = new QPushButton(
      L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ENABLE_ALL), "Enable All"));
  QPushButton *disable_all_probes = new QPushButton(
      L_S(STR_PAGE_DLG, S_ID(IDS_DLG_DISABLE_ALL), "Disable All"));
  enable_all_probes->setMaximumHeight(33);
  disable_all_probes->setMaximumHeight(33);
  enable_all_probes->setObjectName("dock_content");
  disable_all_probes->setObjectName("dock_content");
  enable_all_probes->setProperty("lang_id", S_ID(IDS_DLG_ENABLE_ALL));
  disable_all_probes->setProperty("lang_id", S_ID(IDS_DLG_DISABLE_ALL));
  enable_all_probes->setFont(contentFont);
  disable_all_probes->setFont(contentFont);

  int bt_width = enable_all_probes->fontMetrics().horizontalAdvance(
                     enable_all_probes->text()) +
                 20;

  enable_all_probes->setMinimumWidth(bt_width);
  disable_all_probes->setMinimumWidth(bt_width);

  ::ui::set_dock_form_font(this);

  contentHeight += enable_all_probes->sizeHint().height();
  contentHeight += channel_line_height * row2 + 50;

  connect(enable_all_probes, &QPushButton::clicked, this,
          &DeviceOptionsDock::enable_all_probes);
  connect(disable_all_probes, &QPushButton::clicked, this,
          &DeviceOptionsDock::disable_all_probes);

  line_lay->addWidget(enable_all_probes, 1);
  line_lay->addWidget(disable_all_probes, 1);

  _groupHeight2 = contentHeight + (row1 + row2) * 2 + 38;

#ifdef Q_OS_DARWIN
  _groupHeight2 += 5;
#endif
}

void DeviceOptionsDock::rebuild_channel_labels(bool &has_digital,
                                               bool &has_analog,
                                               int &row_count,
                                               int &channel_line_height) {
  using namespace Qt;

  // 复用 logic_probes() 已经创建的 digital/analog 网格容器。整面板被重建后
  // 这两个指针由 build_dynamic_panel() 重新赋值，所以这里始终指向当前面板。
  QGridLayout *digital_grid = _digital_grid.data();
  QGridLayout *analog_grid = _analog_grid.data();
  if (!digital_grid || !analog_grid) {
    pxv_warn("%s", "rebuild_channel_labels: grid is null");
    return;
  }

  // vld_ch_num: 当前可启用的最大通道数。fork 键 SR_CONF_VLD_CH_NUM 已删除，
  // 改为从 sdi->channels 派生（demo/fx2lafw 为完整列表；DSLogic 特例取驱动值）。
  int vld_ch_num = 0;
  for (const GSList *l = _device_agent->get_channels(); l; l = l->next)
    vld_ch_num++;
  if (_device_agent->driver_name() == QStringLiteral("DSLogic")) {
    int dslogic_vld_ch_num = 0;
    if (_device_agent->get_config_int32(SR_CONF_VLD_CH_NUM,
                                        dslogic_vld_ch_num) &&
        dslogic_vld_ch_num > 0)
      vld_ch_num = dslogic_vld_ch_num;
  }

  int cur_ch_num = 0;
  const int channel_columns = 8;
  int digital_row = 0;
  int digital_column = 0;
  int analog_row = 0;
  int analog_column = 0;
  has_digital = false;
  has_analog = false;
  row_count++;

  // 1:1 对齐 get_channels() —— commit_channels()/refresh_channel_checks()
  // 依赖该顺序；DSO 隐藏通道也要压入一个隐藏复选框占位。
  _probes_checkBox_list.clear();

  const int cur_mode = _device_agent->get_work_mode();
  for (const GSList *l = _device_agent->get_channels(); l; l = l->next) {
    sr_channel *const probe = reinterpret_cast<sr_channel *>(l->data);

    if (channel_enabled(probe))
      cur_ch_num++;

    // notify=false: 构建本 dock 自己的控件时让 SignalModel 发
    // visibility_changed() 会重入 View::signals_changed() 全量重排。
    if (cur_ch_num > vld_ch_num)
      set_channel_enabled(probe, false, false);

    const int probe_type = channel_type(probe);
    bool is_dso_hidden = (probe_type == SR_CHANNEL_DSO &&
                          (cur_mode == LOGIC || cur_mode == MSO));
    bool is_analog = (probe_type == SR_CHANNEL_ANALOG ||
                      probe_type == SR_CHANNEL_DSO);
    ChannelLabel *ch_item = new ChannelLabel(
        this, nullptr, probe->index,
        is_analog ? ChannelLabel::ChannelType::Analog
                  : ChannelLabel::ChannelType::Logic);

    if (is_dso_hidden) {
      ch_item->setVisible(false);
      _probes_checkBox_list.push_back(ch_item->getCheckBox());
      ch_item->getCheckBox()->setCheckState(channel_enabled(probe) ? Qt::Checked
                                                                   : Qt::Unchecked);
      continue;
    }

    if (is_analog) {
      analog_grid->addWidget(ch_item, analog_row, analog_column++,
                             Qt::AlignLeft | Qt::AlignTop);
      has_analog = true;
      if (analog_column == channel_columns) {
        analog_column = 0;
        analog_row++;
        if (l->next != nullptr)
          row_count++;
      }
    } else {
      digital_grid->addWidget(ch_item, digital_row, digital_column++,
                              Qt::AlignLeft | Qt::AlignTop);
      has_digital = true;
      if (digital_column == channel_columns) {
        digital_column = 0;
        digital_row++;
        if (l->next != nullptr)
          row_count++;
      }
    }

    _probes_checkBox_list.push_back(ch_item->getCheckBox());
    ch_item->getCheckBox()->setCheckState(channel_enabled(probe) ? Qt::Checked
                                                                 : Qt::Unchecked);
    channel_line_height = ch_item->height();
  }

  for (int c = 0; c < channel_columns; c++) {
    digital_grid->setColumnStretch(c, 0);
    analog_grid->setColumnStretch(c, 0);
  }
}

void DeviceOptionsDock::refresh_channel_grid() {
  // 只替换通道方块（数字/模拟网格里的 ChannelLabel），不 delete 单选按钮组、
  // 标题、按钮或 _dynamic_panel 本身 —— 消除"点击圆形按钮文字抖动"。
  // 通道数变化时（PXLogic adjust_probes 增删 sdi->channels）必须走这里，
  // 否则方块数量停留在旧模式。
  if (!_digital_grid || !_analog_grid)
    return;

  // 清空旧方块：delete 网格里的所有 ChannelLabel（含其 QCheckBox 子控件）。
  auto clear_grid = [](QGridLayout *grid) {
    QLayoutItem *item = nullptr;
    while ((item = grid->takeAt(0)) != nullptr) {
      if (QWidget *w = item->widget()) {
        w->setParent(nullptr);
        delete w;
      }
      delete item;
    }
  };
  clear_grid(_digital_grid.data());
  clear_grid(_analog_grid.data());

  bool has_digital = false;
  bool has_analog = false;
  int row2 = 0;
  int channel_line_height = 0;
  // 注：通道模式切换只增删逻辑通道，数字/模拟分组间的归属不变，分组的
  // addWidget/可见性在 logic_probes() 初次构建时已定好；这里只替换方块本身，
  // 不触碰分组容器 —— 避免任何布局层级变动带来的抖动。
  rebuild_channel_labels(has_digital, has_analog, row2, channel_line_height);
}

void DeviceOptionsDock::set_all_probes(bool set) {
  setUpdatesEnabled(false);
  for (auto box : _probes_checkBox_list) {
    if (box)
      box->setCheckState(set ? Qt::Checked : Qt::Unchecked);
  }
  setUpdatesEnabled(true);
}

void DeviceOptionsDock::enable_max_probes() {
  int cur_ch_num = 0;
  for (auto box : _probes_checkBox_list) {
    if (box && box->isChecked())
      cur_ch_num++;
  }

  // SR_CONF_VLD_CH_NUM fork key deleted — derive vld_ch_num from sdi->channels.
  // The driver's scan() callback populates the channel list with the maximum
  // available channels for the device, so this equals the channel_mode cap.
int vld_ch_num = 0;
for (const GSList *l = _device_agent->get_channels(); l; l = l->next)
vld_ch_num++;

if (_device_agent->driver_name() == QStringLiteral("DSLogic")) {
int dslogic_vld_ch_num = 0;
if (_device_agent->get_config_int32(SR_CONF_VLD_CH_NUM, dslogic_vld_ch_num) &&
dslogic_vld_ch_num > 0)
vld_ch_num = dslogic_vld_ch_num;
}

if (vld_ch_num <= 0)
return;

  for (auto box : _probes_checkBox_list) {
    if (cur_ch_num >= vld_ch_num) {
      break;
    }
    if (box && box->isChecked() == false) {
      box->setChecked(true);
      cur_ch_num++;
    }
  }
}

void DeviceOptionsDock::enable_all_probes() {
  // SR_CONF_STREAM fork key deleted — use DeviceAgent::is_stream_mode().
  // In stream mode, the device FIFO is small so enabling all channels at
  // once can overflow it; enable_max_probes() picks a safe subset.
  if (_device_agent->is_stream_mode()) {
    enable_max_probes();
    commit_channels();
    return;
  }

  set_all_probes(true);
  commit_channels();
}

void DeviceOptionsDock::disable_all_probes() {
  set_all_probes(false);
  commit_channels();
}

void DeviceOptionsDock::zero_adj() {
  // DSO zero calibration removed: SR_CONF_ZERO fork key was deleted
  // (DSO mode deprecated, DSCope hardware dropped). No-op stub kept so the
  // signal-slot connection from the calibration button compiles.
}

void DeviceOptionsDock::on_calibration() {
  // DSO manual calibration removed: SR_CONF_CALI fork key was deleted.
  // No-op stub kept so the signal-slot connection compiles.
}

void DeviceOptionsDock::mode_check_timeout() {
  if (_isBuilding)
    return;

  if (_device_agent->is_hardware()) {
    DeviceAgent *agent = _device_agent;
    QString saved_opt_mode = _opt_mode;
    // Use QPointer to safely handle dock destruction while the async task
    // is still running. If the dock is destroyed before the functor executes,
    // the QPointer will be null and the functor is a no-op.
    // post_async_dispatch uses QCoreApplication::postEvent (not
    // QMetaObject::invokeMethod) to avoid creating QThreadData on the
    // worker thread, which can SIGSEGV on thread exit (Windows).
    QPointer<DeviceOptionsDock> guard(this);
    QThreadPool::globalInstance()->start([guard, agent, saved_opt_mode]() {
      QString mode;
      bool got_mode = agent->get_config_string(SR_CONF_OPERATION_MODE, mode);
      if (!got_mode || mode == saved_opt_mode)
        return;

      pv::core::EventBus::post_async_dispatch([guard, mode]() {
        if (!guard)
          return;
        if (guard->_isBuilding)
          return;
        guard->_opt_mode = mode;
        guard->build_dynamic_panel();
        guard->try_resize_scroll();
      });
    });

    // SR_CONF_TEST fork key deleted from pxlogic.c — the test-mode auto-check
    // branch below would never execute (get_config_bool always returns false).
    // Test mode is now a hardware-specific concept that should be handled in
    // the driver's scan() if needed, not in the application layer.
  } else if (_device_agent->is_demo()) {
    QString opt_mode = _device_agent->get_demo_operation_mode();
    if (opt_mode != _demo_operation_mode) {
      _demo_operation_mode = opt_mode;
      build_dynamic_panel();
      try_resize_scroll();
    }
  }
}

void DeviceOptionsDock::channel_check() {
  QRadioButton *bt = dynamic_cast<QRadioButton *>(sender());
  if (!bt) {
    pxv_warn("%s", "DeviceOptionsDock::channel_check: bt is nullptr");
    return;
  }
  assert(bt);

  /* Task 10/Phase 3: ChannelModePair.value is now a QString (the channel
   * mode string from config_list). Driver config_set expects a string. */
  QString mode_index;

  for (auto p : _channel_mode_indexs) {
    if (p.key == bt) {
      mode_index = p.value;
      break;
    }
  }
  if (mode_index.isEmpty()) {
    pxv_warn("%s", "DeviceOptionsDock::channel_check: mode_index is empty");
    return;
  }

  // Qt 对每次点击都发 clicked（含点击已选中的那一项），而"点同一个通道模式"
  // 并不是一次状态变更：此时既不该 apply_device_options()（内部 reload() 会
  // 重建 SignalModel → signals_changed → View 全量重排），也不该刷新通道面板/
  // 勾选态 —— 直接返回，否则会出现"没改任何东西却整片重画"的抖动。
  // 判定用驱动返回的当前模式字符串（与 logic_probes() 预勾选单选钮同源）。
  QString cur_mode;
  _device_agent->get_config_string(SR_CONF_CHANNEL_MODE, cur_mode);
  if (cur_mode == mode_index) {
    pxv_info("channel_check: '%s' already active, ignoring",
             mode_index.toUtf8().constData());
    return;
  }

  _device_agent->set_config_string(SR_CONF_CHANNEL_MODE,
                                  mode_index.toUtf8().constData());

  QTimer::singleShot(0, this, [this]() {
    // 命令阶段：显式触发 Core 状态收敛（命令/通知拆分约定）。
    _session->apply_device_options();

    // 刷新手段取决于"通道数是否变化"，而不是一律只刷勾选态：
    //  - PXLogic：config_set(CHANNEL_MODE) 内部调用 pxlogic_adjust_probes()
    //    真正增删 sdi->channels（2→8、16→4 等）。面板 ChannelLabel 必须与
    //    新通道列表重新 1:1 对齐，否则多出来的通道根本没有方块、减少的通道
    //    残留旧方块 —— 这正是"选了 8 通道却只显示 0、1、看起来不对齐"的根因。
    //    此时必须重建面板。
    //  - demo：sdi->channels 恒为 scan() 建好的那批，切换模式只翻转
    //    ch->enabled（通道数不变）。重建会 delete/new 整个 _dynamic_panel，
    //    滚动回顶 + 布局抖动，所以只刷新勾选态即可。
    int drv_count = 0;
    for (const GSList *l = _device_agent->get_channels(); l; l = l->next)
      drv_count++;
    if (static_cast<int>(_probes_checkBox_list.size()) != drv_count) {
      // 通道数变了（PXLogic 增删 sdi->channels）：只重建通道方块网格，
      // 不碰单选按钮组/标题/按钮 —— 既能显示新通道数，又不触发文字抖动。
      refresh_channel_grid();
      try_resize_scroll();
    } else {
      // 通道数没变：仅同步勾选态即可（ChannelLabel::paintEvent 实时读
      // _box->isChecked()，checkStateChanged 已接到 update()）。这样避免
      // delete/new 整个 _dynamic_panel 造成的滚动回顶与布局抖动。
      refresh_channel_checks();
    }

    // 通知阶段：dock 重读驱动 / API 客户端推送。
    _session->broadcast_async<interface::DeviceOptionsUpdated>({});
    // 提交收尾命令：demo pattern 转移（信号直连，原 EndDeviceOptions
    // 事件订阅者逻辑）。
    emit device_options_committed();
    emit settings_applied();
  });
}

void DeviceOptionsDock::refresh_channel_checks() {
  // 把现有 ChannelLabel 的勾选态对齐到当前 Core/驱动状态 —— 纯状态同步，
  // 不触碰控件树（不 delete/new、不改布局），因此不会引起滚动回顶或布局抖动。
  //
  // ChannelLabel::paintEvent 在绘制时实时读 _box->isChecked()/isEnabled()，
  // 且构造函数已把 checkStateChanged 接到 update()（deviceoptions.cpp），
  // 所以 setCheckState() 会立刻触发重绘，亮/暗随之同步。
  //
  // 索引对齐规则与 commit_channels() 保持一致：ANALOG 模式下
  // analog_probes() 只推 ANALOG 通道复选框，跳过其它通道时不能递增 index；
  // LOGIC/MSO 模式下 logic_probes() 与 get_channels() 1:1，才逐个递增。
  const int mode = _device_agent->get_work_mode();
  const bool analog_only_list = (mode == ANALOG);
  int index = 0;
  for (const GSList *l = _device_agent->get_channels(); l; l = l->next) {
    sr_channel *const probe = reinterpret_cast<sr_channel*>(l->data);
    if (!probe) {
      if (!analog_only_list)
        index++;
      continue;
    }
    if (analog_only_list && channel_type(probe) != SR_CHANNEL_ANALOG) {
      continue;
    }
    if (index >= static_cast<int>(_probes_checkBox_list.size()))
      break;

    QCheckBox *const box = _probes_checkBox_list.at(index++);
    if (box == nullptr)
      continue;

    const bool on = channel_enabled(probe);
    if (box->isChecked() != on)
      box->setCheckState(on ? Qt::Checked : Qt::Unchecked);
  }
}

void DeviceOptionsDock::analog_channel_check() {
  QCheckBox *sc = dynamic_cast<QCheckBox *>(sender());
  if (sc != nullptr) {
    for (const GSList *l = _device_agent->get_channels(); l; l = l->next) {
      sr_channel *const probe = reinterpret_cast<sr_channel*>(l->data);

      if (sc->property("index").toInt() == probe->index) {
        _device_agent->set_config_bool(SR_CONF_PROBE_MAP_DEFAULT,
                                       sc->isChecked(), probe);
      }
    }
  }

  _lst_probe_enabled_status.clear();
  for (auto ck : _probes_checkBox_list) {
    _lst_probe_enabled_status.push_back(ck ? ck->isChecked() : false);
  }

  build_dynamic_panel();
  try_resize_scroll();
}

void DeviceOptionsDock::on_analog_channel_enable() {
  QCheckBox *sc = dynamic_cast<QCheckBox *>(sender());
  channel_checkbox_clicked(sc);
  commit_channels();
}

void DeviceOptionsDock::channel_checkbox_clicked(QCheckBox *sc) {
  // 单路硬件 ADC：互斥勾选 A0/A1 并同步 SR_CONF_ADC_CHANNEL，
  // 行为对齐参考项目 channels.cpp::checkbox_toggled。
  // ANALOG 模式下 analog_probes() 只推模拟通道复选框，所以列表本身就是
  // A0/A1 的顺序（无需再跟 get_channels() 做索引换算）。
  {
    uint64_t adc_ch = 0;
    if (sc && _device_agent->get_work_mode() == ANALOG &&
        _device_agent->get_adc_channel(adc_ch)) {
      int analog_ordinal = -1;
      for (int a = 0; a < static_cast<int>(_probes_checkBox_list.size()); ++a) {
        if (_probes_checkBox_list[a].data() == sc) {
          analog_ordinal = a;
          break;
        }
      }
      if (analog_ordinal >= 0) {
        if (sc->isChecked()) {
          for (QCheckBox *box : _probes_checkBox_list) {
            if (box && box != sc)
              box->setChecked(false);
          }
        } else {
          // 不允许全部取消：硬件 ADC 始终需要一路输入
          sc->setChecked(true);
        }
        return;
      }
    }
  }

  if (_device_agent->get_work_mode() == LOGIC ||
      _device_agent->get_work_mode() == MSO) {
    if (sc == nullptr || !sc->isChecked())
      return;

    // SR_CONF_STREAM fork key deleted — use DeviceAgent typed wrapper.
    if (!_device_agent->is_stream_mode())
      return;

    int cur_ch_num = 0;
    for (auto box : _probes_checkBox_list) {
      if (box && box->isChecked())
        cur_ch_num++;
    }

    // SR_CONF_VLD_CH_NUM fork key deleted — derive from sdi->channels.
    // The driver's scan() populates sdi->channels with the maximum available
    // channels for the current channel_mode, which is exactly what the old
    // SR_CONF_VLD_CH_NUM used to report.
int vld_ch_num = 0;
for (const GSList *l = _device_agent->get_channels(); l; l = l->next)
vld_ch_num++;

if (_device_agent->driver_name() == QStringLiteral("DSLogic")) {
int dslogic_vld_ch_num = 0;
if (_device_agent->get_config_int32(SR_CONF_VLD_CH_NUM, dslogic_vld_ch_num) &&
dslogic_vld_ch_num > 0)
vld_ch_num = dslogic_vld_ch_num;
}

if (cur_ch_num > vld_ch_num) {
      QString msg_str(L_S(STR_PAGE_MSG, S_ID(IDS_MSG_MAX_CHANNEL_COUNT_WARNING),
                          "max count of channels!"));
      msg_str = msg_str.replace("{0}", QString::number(vld_ch_num));
      MsgBox::Show(msg_str);

      sc->setChecked(false);
    }
  } else if (_device_agent->get_work_mode() == ANALOG) {
    if (sc != nullptr) {
      QGridLayout *const layout =
          reinterpret_cast<QGridLayout*>(sc->property("Layout").value<void *>());
      int i = layout->count();

      int ck_index = -1;
      int i_dex = 0;
      bool map_default = false;

      for (auto ck : _probes_checkBox_list) {
        if (ck == sc) {
          ck_index = i_dex;
          break;
        }
        i_dex++;
      }

      if (ck_index != -1) {
        _device_agent->get_config_bool(SR_CONF_PROBE_MAP_DEFAULT, map_default,
                                       _dso_channel_list[ck_index], nullptr);
      }

      while (i--) {
        QWidget *w = layout->itemAt(i)->widget();

        if (w->objectName() == "map-enable") {
          QCheckBox *map_ckbox = dynamic_cast<QCheckBox *>(w);
          map_ckbox->isChecked();
        }

        if (w->property("Enable").isNull()) {

          if (map_default && w->objectName() == "map-row") {
            w->setEnabled(false);
          } else {
            w->setEnabled(sc->isChecked());
          }
        }
      }
    }
  }
}

void DeviceOptionsDock::dso_probes(QGridLayout &layout) {
  using namespace Qt;

  pxv_info("DeviceOptionsDock::dso_probes: ENTER");

  _probes_checkBox_list.clear();
  _channel_mode_indexs.clear();
  _probe_options_binding_list.clear();
  _dso_channel_list.clear();

  QTabWidget *tabWidget = new QTabWidget();
  tabWidget->setTabPosition(QTabWidget::North);
  tabWidget->setUsesScrollButtons(false);

  QFont labelFont = dock_font_label();
  QFont contentFont = dock_font_content();

  int ch_dex = 0;

  for (const GSList *l = _device_agent->get_channels(); l; l = l->next) {
    sr_channel *const probe = reinterpret_cast<sr_channel*>(l->data);
    if (!probe) {
      pxv_warn("%s", "DeviceOptionsDock: probe is nullptr in dso channel loop, skipping");
      continue;
    }
    assert(probe);

    // DSO mode: only show DSO channels
    if (channel_type(probe) != SR_CHANNEL_DSO) {
      continue;
    }

    _dso_channel_list.push_back(probe);

    QWidget *probe_widget = new QWidget(tabWidget);
    QGridLayout *probe_layout = new QGridLayout(probe_widget);
    probe_widget->setLayout(probe_layout);

    bool ch_enabled = channel_enabled(probe);
    if (ch_dex < static_cast<int>(_lst_probe_enabled_status.size())) {
      ch_enabled = _lst_probe_enabled_status[ch_dex];
    }

    ch_dex++;

    QCheckBox *probe_checkBox = new QCheckBox(_container_panel);
    probe_checkBox->setObjectName("dock_content");
    QVariant vlayout = QVariant::fromValue(reinterpret_cast<void*>(probe_layout));
    probe_checkBox->setProperty("Layout", vlayout);
    probe_checkBox->setProperty("Enable", true);
    probe_checkBox->setChecked(ch_enabled);
    _probes_checkBox_list.push_back(probe_checkBox);

    QLabel *en_label = new QLabel(
        L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ENABLE), "Enable: "), _container_panel);
    en_label->setObjectName("dock_label");
    en_label->setFont(labelFont);
    en_label->setProperty("Enable", true);
    en_label->setProperty("lang_id", S_ID(IDS_DLG_ENABLE));
    probe_layout->addWidget(en_label, 0, 0, 1, 1);
    probe_layout->addWidget(probe_checkBox, 0, 1, 1, 3);

    auto *probe_options_binding = new pv::prop::binding::ProbeOptions(_session, probe);
    const auto &properties = probe_options_binding->properties();
    int i = 1;

    for (auto p : properties) {
      const QString label = p->labeled_widget() ? QString() : p->label();
      QString lb_text = label;
      if (!label.isEmpty()) {
        lb_text = QString::fromUtf8(LangResource::Instance()->get_lang_text(
            STR_PAGE_DSL, label.toUtf8().data(), label.toUtf8().data()));
      }
      QLabel *lb = new QLabel(lb_text, probe_widget);
      lb->setObjectName("dock_label");
      lb->setFont(labelFont);
      lb->setProperty("lang_src", label);
      lb->setProperty("lang_page", STR_PAGE_DSL);
      probe_layout->addWidget(lb, i, 0, 1, 1);

      QWidget *pow = p->get_widget_live(probe_widget);
      if (!pow) {
        pxv_warn("DeviceOptionsDock::dso_probes: get_widget returned nullptr "
                 "for property '%s' (name='%s'), skipping",
                 label.toUtf8().data(), p->name().toUtf8().data());
        delete lb;
        continue;
      }
      pow->setEnabled(probe_checkBox->isChecked());
      pow->setFont(contentFont);

      connect(p, &pv::prop::Property::committed, this,
              &DeviceOptionsDock::on_property_committed);

      probe_layout->addWidget(pow, i, 1, 1, 3);
      i++;
    }
    _probe_options_binding_list.push_back(probe_options_binding);

    connect(probe_checkBox, &QCheckBox::released, this,
            &DeviceOptionsDock::on_analog_channel_enable);

    QString tabName = channel_name(probe);
    tabName += " ";

    tabWidget->addTab(probe_widget, tabName);
  }

  layout.addWidget(tabWidget, 0, 0, 1, 1);

  ::ui::set_dock_form_font(this);
  _groupHeight2 = tabWidget->sizeHint().height() + 50;

  connect(tabWidget, &QTabWidget::currentChanged, this,
          &DeviceOptionsDock::on_anlog_tab_changed);
  tabWidget->setCurrentIndex(_cur_analog_tag_index);
}

void DeviceOptionsDock::analog_probes(QGridLayout &layout) {
  using namespace Qt;

  pxv_info("DeviceOptionsDock::analog_probes: ENTER");

  _probes_checkBox_list.clear();
  _channel_mode_indexs.clear();
  _probe_options_binding_list.clear();
  _dso_channel_list.clear();

  QTabWidget *tabWidget = new QTabWidget();
  tabWidget->setTabPosition(QTabWidget::North);
  tabWidget->setUsesScrollButtons(false);

  QFont labelFont = dock_font_label();
  QFont contentFont = dock_font_content();

  int ch_dex = 0;

  for (const GSList *l = _device_agent->get_channels(); l; l = l->next) {
    sr_channel *const probe = reinterpret_cast<sr_channel*>(l->data);
    if (!probe) {
      pxv_warn("%s", "DeviceOptionsDock: probe is nullptr in dso channel loop, skipping");
      continue;
    }
    assert(probe);

    // ANALOG mode: only show ANALOG channels (skip LOGIC/DSO channels that
    // the demo device still exposes in its channel list but are disabled
    // in this mode). Without this filter, ProbeOptions was created for
    // LOGIC channels (D0-D7) whose cg is the "ChannelType::Logic" group — VDIV/COUPLING
    // are not in that group's devopts, so every _getter() returned nullptr.
    if (channel_type(probe) != SR_CHANNEL_ANALOG) {
      pxv_info("DeviceOptionsDock::analog_probes: skipping non-analog channel "
               "'%s' (type=%d)",
               qPrintable(channel_name(probe).isEmpty()
                              ? QString("(nullptr)")
                              : channel_name(probe)),
               channel_type(probe));
      continue;
    }

    _dso_channel_list.push_back(probe);

    QWidget *probe_widget = new QWidget(tabWidget);
    QGridLayout *probe_layout = new QGridLayout(probe_widget);
    probe_widget->setLayout(probe_layout);

    bool ch_enabled = channel_enabled(probe);
    if (ch_dex < static_cast<int>(_lst_probe_enabled_status.size())) {
      ch_enabled = _lst_probe_enabled_status[ch_dex];
    }

    ch_dex++;

    QCheckBox *probe_checkBox = new QCheckBox(_container_panel);
    probe_checkBox->setObjectName("dock_content");
    QVariant vlayout = QVariant::fromValue(reinterpret_cast<void*>(probe_layout));
    probe_checkBox->setProperty("Layout", vlayout);
    probe_checkBox->setProperty("Enable", true);
    probe_checkBox->setChecked(ch_enabled);
    _probes_checkBox_list.push_back(probe_checkBox);

    QLabel *en_label = new QLabel(
        L_S(STR_PAGE_DLG, S_ID(IDS_DLG_ENABLE), "Enable: "), _container_panel);
    en_label->setObjectName("dock_label");
    en_label->setFont(labelFont);
    en_label->setProperty("Enable", true);
    en_label->setProperty("lang_id", S_ID(IDS_DLG_ENABLE));
    probe_layout->addWidget(en_label, 0, 0, 1, 1);
    probe_layout->addWidget(probe_checkBox, 0, 1, 1, 3);

    auto *probe_options_binding = new pv::prop::binding::ProbeOptions(_session, probe);
    const auto &properties = probe_options_binding->properties();
    int i = 1;

    for (auto p : properties) {
      const QString label = p->labeled_widget() ? QString() : p->label();
      QString lb_text = label;
      if (!label.isEmpty()) {
        lb_text = QString::fromUtf8(LangResource::Instance()->get_lang_text(
            STR_PAGE_DSL, label.toUtf8().data(), label.toUtf8().data()));
      }
      QLabel *lb = new QLabel(lb_text, probe_widget);
      lb->setObjectName("dock_label");
      lb->setFont(labelFont);
      lb->setProperty("lang_src", label);
      lb->setProperty("lang_page", STR_PAGE_DSL);
      probe_layout->addWidget(lb, i, 0, 1, 1);

      /* Live widget: dock panel commits immediately — changing VDIV/Coupling/Map
       * must write to the driver right away (unlike DeviceOptions dialog
       * which commits all at once on OK). Without this, coupling dropdown
       * changes were silently lost — the value stayed at DC (default) and
       * the driver never received SR_CONF_PROBE_COUPLING SET. */
      QWidget *pow = p->get_widget_live(probe_widget);
      if (!pow) {
        pxv_warn("DeviceOptionsDock::analog_probes: get_widget returned nullptr "
                 "for property '%s' (name='%s'), skipping",
                 label.toUtf8().data(), p->name().toUtf8().data());
        delete lb;
        continue;
      }
      pow->setEnabled(probe_checkBox->isChecked());
      pow->setFont(contentFont);

      /* Notify dock on commit so settings_applied() fires for downstream
       * UI sync (same pattern as device-level properties at line 320). */
      connect(p, &pv::prop::Property::committed, this,
              &DeviceOptionsDock::on_property_committed);

      if (p->name().contains("map default", Qt::CaseInsensitive)) {
        // Bool 属性创建的是 QCheckBox (bool.cpp:51), 不是 QPushButton。
        // 旧代码 qobject_cast<QPushButton*> 返回 nullptr → connect 失败 →
        // 点击 "map default" 复选框不触发重建 → map unit/min/max 永远禁用。
        pow->setProperty("index", probe->index);
        QCheckBox *map_ckbox = qobject_cast<QCheckBox *>(pow);
        if (map_ckbox) {
          connect(map_ckbox, &QCheckBox::released, this,
                  &DeviceOptionsDock::analog_channel_check);
        }
      } else {
        if (probe_checkBox->isChecked() && p->name().contains("map", Qt::CaseInsensitive)) {
          bool map_default = true;

          _device_agent->get_config_bool(SR_CONF_PROBE_MAP_DEFAULT, map_default,
                                         probe, nullptr);

          if (map_default)
            pow->setEnabled(false);

          pow->setObjectName("map-row");
        }
      }
      probe_layout->addWidget(pow, i, 1, 1, 3);
      i++;
    }
    _probe_options_binding_list.push_back(probe_options_binding);

    connect(probe_checkBox, &QCheckBox::released, this,
            &DeviceOptionsDock::on_analog_channel_enable);

    QString tabName = channel_name(probe);
    tabName += " ";

    tabWidget->addTab(probe_widget, tabName);
  }

  layout.addWidget(tabWidget, 0, 0, 1, 1);

  ::ui::set_dock_form_font(this);
  _groupHeight2 = tabWidget->sizeHint().height() + 50;

  connect(tabWidget, &QTabWidget::currentChanged, this,
          &DeviceOptionsDock::on_anlog_tab_changed);
  tabWidget->setCurrentIndex(_cur_analog_tag_index);
}

void DeviceOptionsDock::on_anlog_tab_changed(int index) {
  _cur_analog_tag_index = index;
}

QString DeviceOptionsDock::dynamic_widget(QLayout *lay) {
  int mode = _device_agent->get_work_mode();

  if (mode == LOGIC || mode == MSO) {
    QVBoxLayout *grid = dynamic_cast<QVBoxLayout *>(lay);
    if (!grid) {
      pxv_warn("%s", "DeviceOptionsDock::dynamic_widget: grid is nullptr (LOGIC/MSO)");
      return QString();
    }
    assert(grid);
    logic_probes(*grid);
    return L_S(STR_PAGE_DLG, S_ID(IDS_DLG_CHANNEL), "Channel");
} else if (mode == DSO) {
// DSO mode: build per-channel probe options (vdiv/coupling/pattern/etc).
// This mirrors analog_probes() but for DSO channels, enabling the user to
// select DSO waveform patterns (sine/square/sawtooth/triangle/random)
// and adjust per-channel vdiv/coupling/offset from the DeviceOptions dock.
QGridLayout *grid = dynamic_cast<QGridLayout *>(lay);
if (!grid) {
pxv_warn("%s", "DeviceOptionsDock::dynamic_widget: grid is nullptr (DSO)");
return QString();
}
assert(grid);
dso_probes(*grid);
return L_S(STR_PAGE_DLG, S_ID(IDS_DLG_CHANNEL), "Channel");
} else if (mode == ANALOG) {
    QGridLayout *grid = dynamic_cast<QGridLayout *>(lay);
    if (!grid) {
      pxv_warn("%s", "DeviceOptionsDock::dynamic_widget: grid is nullptr (ANALOG)");
      return QString();
    }
    assert(grid);
    analog_probes(*grid);
    return L_S(STR_PAGE_DLG, S_ID(IDS_DLG_CHANNEL), "Channel");
  }
  return nullptr;
}

void DeviceOptionsDock::build_dynamic_panel() {
  _isBuilding = true;

  if (_dynamic_panel != nullptr) {
    int idx = 0;
    QLayoutItem *item = nullptr;
    while ((item = _container_lay->itemAt(idx)) != nullptr) {
      if (item->widget() == _dynamic_panel) {
        _container_lay->takeAt(idx);
        delete item;
        break;
      }
      idx++;
    }
    _digital_grid = nullptr;
    _analog_grid = nullptr;
    delete _dynamic_panel;
    _dynamic_panel = nullptr;
    _probes_checkBox_list.clear();
    _channel_mode_indexs.clear();
    _dso_channel_list.clear();
  }

  QFont sectionTitleFont = dock_font_section_title();

  if (_dynamic_panel == nullptr) {
    _dynamic_panel = new QWidget(_container_panel);
    int insert_idx = 0;
    if (_sampling_settings_widget) {
      insert_idx = _container_lay->indexOf(_sampling_settings_widget) + 1;
      // Skip separator if it exists
      if (insert_idx < _container_lay->count()) {
        QLayoutItem *item = _container_lay->itemAt(insert_idx);
        if (item && item->widget() &&
            item->widget()->objectName() == "dock_section_separator") {
          insert_idx++;
        }
      }
    }
    _container_lay->insertWidget(insert_idx, _dynamic_panel);

    QLabel *dyn_title = new QLabel("group", _dynamic_panel);
    dyn_title->setObjectName("dock_section_title");
    dyn_title->setFont(sectionTitleFont);

    QLayout *inner;
    if (_device_agent->get_work_mode() == LOGIC ||
        _device_agent->get_work_mode() == MSO)
      inner = new QVBoxLayout();
    else
      inner = new QGridLayout();

    QVBoxLayout *dyn_vbox = new QVBoxLayout(_dynamic_panel);
    dyn_vbox->setContentsMargins(0, 0, 0, 0);
    dyn_vbox->setSpacing(5);
    dyn_vbox->setAlignment(Qt::AlignTop);
    dyn_vbox->addWidget(dyn_title);
    dyn_vbox->addLayout(inner);
  }

  QVBoxLayout *outer_vbox =
      qobject_cast<QVBoxLayout *>(_dynamic_panel->layout());
  QLayout *inner = nullptr;
  if (outer_vbox && outer_vbox->count() > 1) {
    QLayoutItem *item = outer_vbox->itemAt(1);
    if (item)
      inner = item->layout();
  }
  QString title = dynamic_widget(inner);
  QLabel *dyn_title = _dynamic_panel->findChild<QLabel *>("dock_section_title");
  if (dyn_title) {
    dyn_title->setFont(sectionTitleFont);
    dyn_title->setProperty("lang_id", S_ID(IDS_DLG_CHANNEL));
  }
  dyn_title->setText(title);

  update_dynamic_panel_visibility(title != "");

  if (inner)
    inner->setContentsMargins(5, 2, 5, 5);

  _isBuilding = false;
}

void DeviceOptionsDock::update_dynamic_panel_visibility(bool visible) {
  if (!_dynamic_panel)
    return;

  _dynamic_panel->setVisible(visible);

  // Find and update adjacent separators
  int dyn_idx = _container_lay->indexOf(_dynamic_panel);
  if (dyn_idx < 0)
    return;

  for (int offset : {-1, 1}) {
    int sep_idx = dyn_idx + offset;
    if (sep_idx >= 0 && sep_idx < _container_lay->count()) {
      QLayoutItem *item = _container_lay->itemAt(sep_idx);
      if (item && item->widget() &&
          item->widget()->objectName() == "dock_section_separator") {
        item->widget()->setVisible(visible);
      }
    }
  }
}

void DeviceOptionsDock::try_resize_scroll() {
#ifdef _WIN32
  if (_dynamic_panel == nullptr)
    return;

  auto labels = _dynamic_panel->findChildren<QLabel *>();
  int max_label_width = 0;

  setUpdatesEnabled(false);
  _container_lay->setEnabled(false);
  for (auto o : labels) {
    QFontMetrics labelFm(o->font());
    QRect rc = labelFm.boundingRect(o->text());
    QSize size(rc.width() + 15, rc.height());
    o->setMinimumSize(size);

    if (size.width() > max_label_width) {
      max_label_width = size.width();
    }
  }

  int wm = _device_agent->get_work_mode();
  if ((wm == LOGIC || wm == MSO) && _device_agent->is_demo()) {
    _dynamic_panel->setFixedWidth(max_label_width + 250);
  }
  _container_lay->setEnabled(true);
  setUpdatesEnabled(true);
#endif
}

void DeviceOptionsDock::rebuild_bindings() {
  for (auto ptr : _probe_options_binding_list) {
    delete ptr;
  }
  _probe_options_binding_list.clear();

  delete _device_options_binding;
  _device_options_binding = nullptr;

  if (_device_agent->have_instance()) {
    _device_options_binding = new pv::prop::binding::DeviceOptions(_session);
  }
}

void DeviceOptionsDock::build_mode_section() {
  if (!_device_options_binding)
    return;

  QFont sectionTitleFont = dock_font_section_title();
  QLabel *mode_title =
      new QLabel(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MODE), "Mode"), _container_panel);
  mode_title->setObjectName("dock_section_title");
  mode_title->setFont(sectionTitleFont);
  mode_title->setProperty("lang_id", S_ID(IDS_DLG_MODE));
  QWidget *mode_section = new QWidget(_container_panel);
  mode_section->setObjectName("dock_mode_section");
  QVBoxLayout *mode_vbox = new QVBoxLayout(mode_section);
  mode_vbox->setContentsMargins(0, 0, 0, 0);
  mode_vbox->setSpacing(5);
  mode_vbox->addWidget(mode_title);
  QWidget *mode_inner = new QWidget(mode_section);
  QLayout *props_lay = get_property_form(mode_inner);
  props_lay->setContentsMargins(5, 8, 5, 10);
  mode_vbox->addWidget(mode_inner);
  mode_vbox->setAlignment(Qt::AlignTop);

  // Insert before the first spacer/stretch (or append if none found)
  int insert_idx = _container_lay->count();
  for (int i = 0; i < _container_lay->count(); ++i) {
    QLayoutItem *item = _container_lay->itemAt(i);
    if (item && item->spacerItem()) {
      insert_idx = i;
      break;
    }
  }
  _container_lay->insertWidget(insert_idx, mode_section);
}

void DeviceOptionsDock::show_no_device_placeholder() {
  if (!_container_lay || !_container_panel)
    return;

  // 设备实例不存在时 rebuild_bindings() 不会创建 DeviceOptions binding，
  // update_view()/device_updated() 会清空整个容器。若不补一个占位，
  // dock 里就只剩「设备选项」四个字，看起来像界面崩了。
  QLabel *hint = new QLabel(
      L_S(STR_PAGE_MSG, S_ID(IDS_MSG_DEVICE_OPEN_FAILED),
          "Failed to open device"), _container_panel);
  hint->setObjectName("dock_no_device_hint");
  hint->setWordWrap(true);
  hint->setAlignment(Qt::AlignLeft | Qt::AlignVCenter);
  _container_lay->addWidget(hint);
  _container_lay->addStretch();
}

void DeviceOptionsDock::update_view() {
  // 修复（MCP 外部刷新导致滚动条回顶）：全量重建会销毁并重建内容控件，
  // 外层滚动容器的滚动位置随之丢失 —— 重建前保存、重建后恢复。
  QScrollArea *scroll_area = nullptr;
  for (QObject *p = this->parent(); p; p = p->parent()) {
    if (auto *sa = qobject_cast<QScrollArea *>(p)) {
      scroll_area = sa;
      break;
    }
  }
  const int scroll_pos =
      scroll_area ? scroll_area->verticalScrollBar()->value() : -1;

  // Preserve sampling settings widget from being deleted
  if (_sampling_settings_widget) {
    _container_lay->removeWidget(_sampling_settings_widget);
    _sampling_settings_widget->setParent(nullptr);
  }

  rebuild_bindings();

  QLayoutItem *item;
  while ((item = _container_lay->takeAt(0)) != nullptr) {
    if (item->widget()) {
      delete item->widget();
    }
    delete item;
  }

  _dynamic_panel = nullptr;
  _probes_checkBox_list.clear();
  _channel_mode_indexs.clear();
  _dso_channel_list.clear();

  if (_device_options_binding == nullptr) {
    // 无设备实例：不要留下一个空容器（dock 只剩标题）。
    show_no_device_placeholder();
    if (scroll_area && scroll_pos >= 0)
      scroll_area->verticalScrollBar()->setValue(scroll_pos);
    return;
  }

  build_dynamic_panel();

  QWidget *minWid = new QWidget();
  minWid->setFixedHeight(1);
  minWid->setMinimumWidth(230);
  _container_lay->addWidget(minWid);

  // 通道和 Mode 之间的分隔线
  QFrame *sep_mode = new QFrame(_container_panel);
  sep_mode->setObjectName("dock_section_separator");
  sep_mode->setFrameShape(QFrame::HLine);
  _container_lay->addWidget(sep_mode);

  // Mode 部分
  build_mode_section();

  if (_sampling_settings_widget) {
    _container_lay->insertWidget(0, _sampling_settings_widget);

    QFrame *sep = new QFrame(_container_panel);
    sep->setObjectName("dock_section_separator");
    sep->setFrameShape(QFrame::HLine);
    _container_lay->insertWidget(1, sep);
  }

  _container_lay->addStretch();

  try_resize_scroll();

  // 恢复滚动位置（见函数头部说明）
  if (scroll_area && scroll_pos >= 0)
    scroll_area->verticalScrollBar()->setValue(scroll_pos);

  // Ensure separator visibility matches dynamic panel content
  QLabel *dyn_title = _dynamic_panel->findChild<QLabel *>("dock_section_title");
  if (dyn_title)
    update_dynamic_panel_visibility(!dyn_title->text().isEmpty());
}

void DeviceOptionsDock::on_mode_changed() {
  // Lightweight mode-switch refresh: only rebuild the dynamic panel (channel
  // area) and the Mode section (property form), preserving the surrounding
  // scaffolding (sampling widget, separators, minWid, stretch). This avoids
  // the full nuke-and-rebuild of update_view() which causes UI jumping.

  // 1. Delete old bindings (Binding destructor deletes properties which
  //    delete their widgets, removing them from the container's child list)
  for (auto ptr : _probe_options_binding_list) {
    delete ptr;
  }
  _probe_options_binding_list.clear();
  delete _device_options_binding;
  _device_options_binding = nullptr;
  _probes_checkBox_list.clear();
  _channel_mode_indexs.clear();
  _dso_channel_list.clear();

  // 2. Delete old Mode section container (property widgets already deleted
  //    by binding destructors; only labels/layout shell remain)
  for (int i = 0; i < _container_lay->count(); ++i) {
    QLayoutItem *item = _container_lay->itemAt(i);
    if (item && item->widget() &&
        item->widget()->objectName() == "dock_mode_section") {
      _container_lay->takeAt(i);
      delete item->widget();
      break;
    }
  }

  // 3. Create new device options binding (queries SR_CONF_DEVICE_OPTIONS
  //    for the new mode)
  if (_device_agent->have_instance()) {
    _device_options_binding = new pv::prop::binding::DeviceOptions(_session);
  }

  // 4. Rebuild dynamic panel in-place (deletes old _dynamic_panel, creates new)
  build_dynamic_panel();

  // 5. Rebuild Mode section
  build_mode_section();

  // 6. Refresh cached mode strings (used by mode_check_timeout to detect
  //    operation_mode / pattern_mode changes)
  _device_agent->get_config_string(SR_CONF_OPERATION_MODE, _opt_mode);
  if (_device_agent->is_demo())
    _demo_operation_mode = _device_agent->get_demo_operation_mode();

  try_resize_scroll();
}

void DeviceOptionsDock::update_widgets_status() {
  bool bEnable = !_capture->is_working();

  // Update all widgets in the container except the sampling widget (it handles
  // its own state)
  for (int i = 0; i < _container_lay->count(); ++i) {
    QLayoutItem *item = _container_lay->itemAt(i);
    if (item->widget() && item->widget() != _sampling_settings_widget) {
      item->widget()->setEnabled(bEnable);
    }
  }
}

void DeviceOptionsDock::device_updated() {
  if (_device_agent->have_instance() == false) {
    // update_view() 会先把 _sampling_settings_widget 从布局里摘出来再清空，
    // 否则下面的 delete item->widget() 会把这个外部持有的控件一并删掉，
    // 成员指针变悬空 —— 等设备恢复后 update_view() 再 removeWidget() 就 UAF。
    if (_sampling_settings_widget) {
      _container_lay->removeWidget(_sampling_settings_widget);
      _sampling_settings_widget->setParent(nullptr);
    }
    QLayoutItem *item;
    while ((item = _container_lay->takeAt(0)) != nullptr) {
      if (item->widget()) {
        delete item->widget();
      }
      delete item;
    }
    _dynamic_panel = nullptr;
    _probes_checkBox_list.clear();
    _channel_mode_indexs.clear();
    _dso_channel_list.clear();

    delete _device_options_binding;
    _device_options_binding = nullptr;
    for (auto ptr : _probe_options_binding_list) {
      delete ptr;
    }
    _probe_options_binding_list.clear();
    show_no_device_placeholder();
    return;
  }

  if (_device_options_binding == nullptr) {
    update_view();
  }
}

void DeviceOptionsDock::UpdateLanguage() { retranslateUi(); }

void DeviceOptionsDock::UpdateTheme() { retranslateUi(); }

void DeviceOptionsDock::retranslateUi() {
  if (_container_panel == nullptr || _device_options_binding == nullptr)
    return;

  setUpdatesEnabled(false);

  auto items = _container_panel->findChildren<QObject *>();
  for (auto *obj : items) {
    // dlg-page items: retranslate by symbolic ID stored in "lang_id"
    QVariant idVar = obj->property("lang_id");
    if (idVar.isValid() && idVar.canConvert<QString>()) {
      QByteArray id = idVar.toString().toUtf8();
      QString txt = QString::fromUtf8(LangResource::Instance()->get_lang_text(
          STR_PAGE_DLG, id.constData(), id.constData()));
      if (auto *lb = qobject_cast<QLabel *>(obj))
        lb->setText(txt);
      else if (auto *btn = qobject_cast<QAbstractButton *>(obj))
        btn->setText(txt);
      continue;
    }
    // dsl-page items: retranslate by literal source text in "lang_src"
    QVariant srcVar = obj->property("lang_src");
    if (srcVar.isValid() && srcVar.canConvert<QString>()) {
      QByteArray bytes = srcVar.toString().toUtf8();
      QString txt = QString::fromUtf8(LangResource::Instance()->get_lang_text(
          STR_PAGE_DSL, bytes.constData(), bytes.constData()));
      if (auto *lb = qobject_cast<QLabel *>(obj))
        lb->setText(txt);
      else if (auto *btn = qobject_cast<QAbstractButton *>(obj))
        btn->setText(txt);
    }
  }

  setUpdatesEnabled(true);
  update();
}

void DeviceOptionsDock::UpdateFont() {
  if (_container_panel == nullptr)
    return;

  QFont sectionTitleFont = dock_font_section_title();
  QFont labelFont = dock_font_label();
  QFont contentFont = dock_font_content();

  setUpdatesEnabled(false);

  auto section_titles =
      _container_panel->findChildren<QLabel *>("dock_section_title");
  for (auto lb : section_titles) {
    lb->setFont(sectionTitleFont);
  }

  auto labels = _container_panel->findChildren<QLabel *>("dock_label");
  for (auto lb : labels) {
    lb->setFont(labelFont);
  }

  auto content_widgets =
      _container_panel->findChildren<QWidget *>("dock_content");
  for (auto w : content_widgets) {
    w->setFont(contentFont);
  }

  auto check_boxes = _container_panel->findChildren<QCheckBox *>();
  for (auto cb : check_boxes) {
    cb->setFont(contentFont);
  }

  auto radio_buttons = _container_panel->findChildren<QRadioButton *>();
  for (auto rb : radio_buttons) {
    rb->setFont(contentFont);
  }

  auto push_buttons = _container_panel->findChildren<QPushButton *>();
  for (auto pb : push_buttons) {
    pb->setFont(contentFont);
  }

  auto comboboxes = _container_panel->findChildren<QComboBox *>();
  for (auto cb : comboboxes) {
    cb->setFont(contentFont);
  }

  setUpdatesEnabled(true);

  try_resize_scroll();
}

void DeviceOptionsDock::showEvent(QShowEvent *event) {
  QWidget::showEvent(event);
  if (_device_agent->have_instance())
    _mode_check_timer.start();
}

void DeviceOptionsDock::hideEvent(QHideEvent *event) {
  QWidget::hideEvent(event);
  _mode_check_timer.stop();
}

void DeviceOptionsDock::bind_context(TabContext *ctx) {
  _context = ctx;
  if (_device_agent && _device_agent->have_instance()) {
    auto &saved = ctx->view()->dock_ui_state().dock_device_options_session;
    if (!saved.isEmpty()) {
      set_session(saved);
    } else {
      update_view();
    }
  } else {
    update_view();
  }
}

void DeviceOptionsDock::unbind_context() {
  if (_context && _context->view() && _device_agent &&
      _device_agent->have_instance()) {
    _context->view()->dock_ui_state().dock_device_options_session =
        get_session();
  }
  _context = nullptr;
}

QJsonObject DeviceOptionsDock::get_session() {
  QJsonObject obj;

  int mode = _device_agent->get_work_mode();
  obj["work_mode"] = mode;

  /* Task 10/Phase 3: operation_mode/channel_mode now stored as strings in
   * JSON (driver config_get returns strings). */
  obj["operation_mode"] = _opt_mode;

  if (mode == LOGIC) {
    QString ch_mode;
    for (auto &p : _channel_mode_indexs) {
      if (!p.key)
        continue;
      QRadioButton *bt = p.key.data();
      if (bt->isChecked()) {
        ch_mode = p.value;
        break;
      }
    }
    obj["channel_mode"] = ch_mode;
  }

  QJsonArray ch_array;
  int idx = 0;
  for (const GSList *l = _device_agent->get_channels(); l; l = l->next) {
    sr_channel *const probe = reinterpret_cast<sr_channel*>(l->data);
    QJsonObject ch_obj;
    ch_obj["index"] = static_cast<int>(probe->index);

    if (idx < static_cast<int>(_probes_checkBox_list.size()) && _probes_checkBox_list[idx]) {
      ch_obj["enabled"] = _probes_checkBox_list[idx]->isChecked();
    } else {
      ch_obj["enabled"] = channel_enabled(probe);
    }

    if (mode == ANALOG || mode == DSO) {
      if (idx < static_cast<int>(_probe_options_binding_list.size())) {
        auto *binding = _probe_options_binding_list[idx];
        const auto &properties = binding->properties();

        for (auto p : properties) {
          if (p->name().contains("Volts/div")) {
            QWidget *w = p->get_widget_deferred(nullptr);
            QComboBox *combo = qobject_cast<QComboBox *>(w);
            if (combo && combo->currentIndex() >= 0) {
              GVariant *gvar =
                  reinterpret_cast<GVariant*>(
                      combo->itemData(combo->currentIndex()).value<void *>());
              if (gvar && g_variant_is_of_type(gvar, G_VARIANT_TYPE("t"))) {
                uint64_t vdiv = g_variant_get_uint64(gvar);
                ch_obj["vdiv"] = (qint64)vdiv;
              }
            }
          } else if (p->name().contains("Coupling")) {
            QWidget *w = p->get_widget_deferred(nullptr);
            QComboBox *combo = qobject_cast<QComboBox *>(w);
            if (combo && combo->currentIndex() >= 0) {
              GVariant *gvar =
                  reinterpret_cast<GVariant*>(
                      combo->itemData(combo->currentIndex()).value<void *>());
              if (gvar && g_variant_is_of_type(gvar, G_VARIANT_TYPE("i"))) {
                int coupling = g_variant_get_int32(gvar);
                ch_obj["coupling"] = coupling;
              }
            }
          } else if (p->name().contains("Map Default")) {
            QWidget *w = p->get_widget_deferred(nullptr);
            QCheckBox *checkBox = qobject_cast<QCheckBox *>(w);
            if (checkBox) {
              ch_obj["map_default"] = checkBox->checkState() == Qt::Checked;
            }
          }
        }
      } else {
        // PROBE_VDIV/PROBE_COUPLING fork DSO keys deleted; only map_default
        // is queried (still in pxvdef.h, migrated in Phase 2).
        bool map_default = true;
        _device_agent->get_config_bool(SR_CONF_PROBE_MAP_DEFAULT, map_default,
                                       probe, nullptr);
        ch_obj["map_default"] = map_default;
      }
    }

    ch_array.append(ch_obj);
    idx++;
  }
  obj["channels"] = ch_array;

  if (_device_agent->is_demo()) {
    obj["demo_operation_mode"] = _device_agent->get_demo_operation_mode();
  }

  /* Save Mode section device-level config keys (SR_CONF_FILTER,
   * SR_CONF_CLOCK_EDGE, SR_CONF_VTH, SR_CONF_RLE, SR_CONF_TRIGGER_OUT, etc.)
   * so they survive tab switches. Without this, update_view() in
   * set_session() rebuilds the Mode section from driver state, but if
   * the driver getter has any edge-case failure (returns nullptr), the
   * Enum combo box defaults to index 0 and the user's selection is lost. */
  if (_device_options_binding) {
    QJsonObject mode_props;
    const auto &props = _device_options_binding->properties();
    for (auto p : props) {
      GVariant *gvar = p->get_value();
      if (!gvar)
        continue;
      gchar *text = g_variant_print(gvar, FALSE);
      mode_props[p->name()] = QString::fromUtf8(text);
      g_free(text);
      g_variant_unref(gvar);
    }
    obj["mode_props"] = mode_props;
  }

  return obj;
}

void DeviceOptionsDock::set_session(QJsonObject &obj) {
  /* Task 10/Phase 3: operation_mode/channel_mode now read as strings from
   * JSON and written via set_config_string (driver config_set uses std_str_idx). */
  if (obj.contains("operation_mode")) {
    QString op_mode = obj["operation_mode"].toString();
    _device_agent->set_config_string(SR_CONF_OPERATION_MODE,
                                     op_mode.toLocal8Bit().data());
  }

  if (obj.contains("channel_mode")) {
    QString ch_mode = obj["channel_mode"].toString();
    _device_agent->set_config_string(SR_CONF_CHANNEL_MODE,
                                     ch_mode.toLocal8Bit().data());
  }

  if (obj.contains("demo_operation_mode")) {
    QString demo_mode = obj["demo_operation_mode"].toString();
    _device_agent->set_config_string(SR_CONF_PATTERN_MODE,
                                     demo_mode.toLocal8Bit().data());
  }

  update_view();

  int mode = _device_agent->get_work_mode();

  if (obj.contains("channels")) {
    QJsonArray ch_array = obj["channels"].toArray();
    int idx = 0;
    for (const GSList *l = _device_agent->get_channels(); l; l = l->next) {
      sr_channel *const probe = reinterpret_cast<sr_channel*>(l->data);
      if (idx < ch_array.size()) {
        QJsonObject ch_obj = ch_array[idx].toObject();
        const bool restored_enabled = ch_obj["enabled"].toBool();
        // notify=false: set_session() restores a whole batch of channels while
        // the dock panels are being rebuilt; the caller refreshes the View
        // afterwards. One relayout beats N.
        set_channel_enabled(probe, restored_enabled, false);
        if (idx < static_cast<int>(_probes_checkBox_list.size()) && _probes_checkBox_list[idx]) {
          _probes_checkBox_list[idx]->setChecked(channel_enabled(probe));
        }

        if (mode == ANALOG || mode == DSO) {
          // PROBE_VDIV/PROBE_COUPLING fork DSO keys deleted; only
          // map_default is restored (still in pxvdef.h, migrated in Phase 2).
          if (ch_obj.contains("map_default")) {
            _device_agent->set_config_bool(SR_CONF_PROBE_MAP_DEFAULT,
                                           ch_obj["map_default"].toBool(),
                                           probe, nullptr);
          }
        }
      }
      idx++;
    }
  }

  /* Restore Mode section device-level config keys after update_view()
   * rebuilt the Mode section. The new binding's getters read the driver
   * state, but we also push the saved values back to ensure consistency
   * (e.g. if the driver state was reset by a mode switch).
   * We use DeviceAgent::set_config_string directly for string-type keys
   * (the most common type in the Mode section: FILTER, CLOCK_EDGE,
   * OPERATION_MODE, etc.) and set_config_bool for boolean keys. */
  if (obj.contains("mode_props")) {
    QJsonObject mode_props = obj["mode_props"].toObject();
    if (_device_options_binding) {
      const auto &props = _device_options_binding->properties();
      for (auto p : props) {
        QString key = p->name();
        if (mode_props.contains(key)) {
          QString val_str = mode_props[key].toString();
          /* Try to find the matching GVariant in the property's value list
           * (Enum properties). If found, call commit with that value. */
          /* For Enum properties, search the values list for a match. */
          pv::prop::Enum *enum_prop = dynamic_cast<pv::prop::Enum *>(p);
          if (enum_prop) {
            /* Use get_widget to ensure the selector is created, then
             * find the matching item and call commit. */
            enum_prop->select_value(val_str);
          } else {
            /* For non-Enum properties (Bool, Double, Int, String),
             * try parsing as boolean or double and set via the setter. */
            GVariant *gvar = nullptr;
            if (val_str == "true" || val_str == "false") {
              gvar = g_variant_new_boolean(val_str == "true");
            } else {
              bool ok;
              double dval = val_str.toDouble(&ok);
              if (ok)
                gvar = g_variant_new_double(dval);
            }
            if (gvar) {
              p->set_value(gvar);
              g_variant_unref(gvar);
            }
          }
        }
      }
    }
  }

  _device_agent->get_config_string(SR_CONF_OPERATION_MODE, _opt_mode);
  if (_device_agent->is_demo())
    _demo_operation_mode = _device_agent->get_demo_operation_mode();
}

void DeviceOptionsDock::set_sampling_widget(QWidget *widget) {
  _sampling_settings_widget = widget;
}

} // namespace dock
} // namespace pv
