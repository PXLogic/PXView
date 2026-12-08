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

#include "pv/widgets/searchpatterninput.h"
#include "pv/base/perf.h"
#include "pv/widgets/sidebar.h"
#include "pv/widgets/smoothscrollarea.h"
#include <QAbstractButton>
#include <QAbstractSpinBox>
#include <QAction>
#include <QApplication>
#include <QButtonGroup>
#include <QComboBox>
#include <QDesktopServices>
#include <QEvent>
#include <QFileDialog>
#include <QFrame>
#include <QGuiApplication>
#include <QHash>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QKeyEvent>
#include <QLineEdit>
#include <QList>
#include <QMenu>
#include <QMessageBox>
#include <QRegularExpression>
#include <QScreen>
#include <QScrollBar>
#include <QStandardPaths>
#include <QStatusBar>
#include <QTextStream>
#include <QThread>
#include <QTimer>
#include <QVBoxLayout>
#include <QWidget>
#include <QtGlobal>
#include <algorithm>
#include <functional>
#include <libusb-1.0/libusb.h>
#include <stdexcept>

#include "pv/base/log.h"
#include "pv/mainwindow/mainwindow.h"
#include "pv/mainwindow/config_io.h"
#include "pv/mainwindow/dock_manager.h"
#include "pv/mainwindow/event_dispatcher.h"
#include "pv/mainwindow/file_ops.h"
#include "pv/mainwindow/signal_connector.h"
#include "pv/mainwindow/tab_manager.h"
#include "pv/mainwindow/theme_manager.h"
#include "pv/mainwindow/status_bar.h"
#include "pv/mainwindow/shortcut_manager.h"

#include "pv/data/snapshot/analogsnapshot.h"
#include "pv/data/snapshot/dsosnapshot.h"
#include "pv/data/snapshot/logicsnapshot.h"

#include "pv/dialogs/about.h"
#include "pv/dialogs/deviceoptions.h"
#include "pv/dialogs/regionoptions.h"
#include "pv/dialogs/storeprogress.h"

#include "pv/toolbars/filebar.h"
#include "pv/toolbars/logobar.h"
#include "pv/toolbars/samplingbar.h"
#include "pv/toolbars/titlebar.h"
#include "pv/toolbars/trigbar.h"

#include "pv/dock/deviceoptionsdock.h"
#include "pv/dock/logdock.h"
#include "pv/dock/mcpcontroldock.h"
#include "pv/dock/functiondock.h"
#include "pv/dock/measuredock.h"
#include "pv/dock/protocoldock.h"
#include "pv/dock/searchdock.h"
#include "pv/dock/dsotriggerdock.h"
#include "pv/dock/triggerdock.h"


#include "pv/data/stack/decoderstack.h"
#include "pv/data/document/sessiondocument.h"
#include "pv/core/documentregistry.h"
#include "pv/interface/icontextaware.h"
#include "pv/session/sessionmanager.h"
#include "pv/session/tabcontext.h"
#include "pv/ui/draggabletabwidget.h"
#include "pv/view/signal/analogsignal.h"
#include "pv/view/signal/dsosignal.h"
#include "pv/view/signal/logicsignal.h"
#include "pv/view/signal/signal.h"
#include "pv/view/trace/trace.h"
#include "pv/view/view.h"
#include "pv/view/component/viewstatus.h"
#include "pv/view/viewport/viewport.h"

/* __STDC_FORMAT_MACROS is required for PRIu64 and friends (in C++). */
#include "pv/base/ZipMaker.h"
#include "pv/api/app_service.h"
#include "pv/core/appcontrol.h"
#include "pv/config/appconfig.h"
#include "pv/config/shortcutdefs.h"
#include "pv/session/deviceagent.h"
#include "pv/base/pxvdef.h"
#include "pv/base/log.h"
#include "pv/mainwindow/mainframe.h"
#include "pv/session/sigsession.h"
#include "pv/core/langresource.h"
#include "pv/ui/msgbox.h"
#include "pv/ui/uimanager.h"
#include "pv/utility/encoding.h"
#include "pv/utility/path.h"
#include <glib.h>
#include <inttypes.h>
#include <list>
#include <stdarg.h>
#include <cstdint>
#include <cstdlib>
#include <thread>

#ifdef ENABLE_DEBUG_HELPER
#include "pv/ui/widgetinspector.h"
#endif

#include <QShortcut>
#include <QWidgetAction>

#include <QLabel>
#include <QScrollArea>
#include <QTabBar>
#include <map>

// The Windows SDK (pulled in transitively via mainframe.h -> wintaskbarprogress.h
// -> shobjidl.h, included below mainwindow.h) defines `interface` as a
// preprocessor macro. events.h (included via mainwindow.h) clears it, but only
// if it was defined at that point — in this TU mainframe.h is included AFTER
// mainwindow.h, so the macro is defined after events.h's #undef runs. Clear it
// again here so `pv::interface::` qualified names in the code below parse
// correctly. PXView does not use the `interface` COM macro anywhere.
#ifdef interface
#  undef interface
#endif

namespace pv {

namespace {
QString tmp_file;

} // namespace

MainWindow::MainWindow(toolbars::TitleBar *title_bar, QWidget *parent)
    : QMainWindow(parent) {
  pxv_info("DBG MainWindow::MainWindow() START");
  _msg = nullptr;
  _frame = parent;
  _category_file_index = -1;
  _category_display_index = -1;
  _category_help_index = -1;

  if (!title_bar) {
    pxv_warn("%s", "MainWindow::MainWindow: title_bar is nullptr");
    throw std::invalid_argument("MainWindow: title_bar is nullptr");
  }
  if (!_frame) {
    pxv_warn("%s", "MainWindow::MainWindow: _frame is nullptr");
    throw std::invalid_argument("MainWindow: _frame is nullptr");
  }
  assert(title_bar);
  assert(_frame);

  _title_bar = title_bar;

  _session = ::AppControl::Instance()->GetSession();
  _device_agent = _session->get_device();
// Phase 2: initialise the config I/O delegate.
_config_io = std::make_unique<MainWindowConfigIO>(this);
_event_dispatcher = std::make_unique<SessionEventDispatcher>(this, _session->get_event_bus());
_tab_manager = std::make_unique<TabManager>(this);
_dock_manager = std::make_unique<DockManager>(this);
_theme_manager = std::make_unique<MainWindowThemeManager>(this);
_status_bar = std::make_unique<MainWindowStatusBar>(this);
_shortcut_manager = std::make_unique<MainWindowShortcutManager>(this);
_signal_connector = std::make_unique<MainWindowSignalConnector>(this);
_file_ops = std::make_unique<MainWindowFileOps>(this);

  _is_auto_switch_device = false;
  _is_save_confirm_msg = false;
  _disk_cache_status_label = nullptr;
  _trig_time_label = nullptr;
  _sample_period_label = nullptr;

  _pattern_mode = "random";
  setup_ui();
  setMenuBar(nullptr);

  setContextMenuPolicy(Qt::NoContextMenu);

  _key_vaild = false;
  _last_key_press_time = high_resolution_clock::now();

  update_title_bar_text();

  // Register new-tab callback with AppService so MCP API can create tabs
  auto *app_svc = ::AppControl::Instance()->GetAppService();
  if (app_svc) {
    auto *concrete = dynamic_cast<pv::api::AppService *>(app_svc);
    if (concrete) {
      concrete->set_new_tab_callback([this]() { on_new_tab_requested(); });
    }
  }
}

MainWindow::~MainWindow() {
  // Subscriptions auto-unsubscribe via RAII in SessionEventDispatcher.
}

void MainWindow::setup_ui() {
  setObjectName(QString::fromUtf8("MainWindow"));
  setContentsMargins(0, 0, 0, 0);
  layout()->setSpacing(0);

  // Setup the central widget
  _central_widget = new QWidget(this);
  _vertical_layout = new QVBoxLayout(_central_widget);
  _vertical_layout->setSpacing(0);
  _vertical_layout->setContentsMargins(0, 0, 0, 0);
  setCentralWidget(_central_widget);

  // Setup the sampling bar
  _sampling_bar = new toolbars::SamplingBar(_session, this);
  _sampling_bar->setObjectName("sampling_bar");
  // 数据模型重构步骤7：设备下拉统一路由（文件借用 / 文件会话跳转 / legacy）。
  _sampling_bar->device_data_route = [this](ds_device_handle h) {
    return route_device_selection(h);
  };
  _trig_bar = new toolbars::TrigBar(_session, this);
  _trig_bar->setObjectName("trig_bar");
  _file_bar = new toolbars::FileBar(_session, this);
  _file_bar->setObjectName("file_bar");
  // 命令/通知拆分（2026-09-16）：保存前置提交直连（同步执行采样栏设置
  // 提交，保证 sig_store_session 读到最新值），取代 StoreConfPrev 事件。
  connect(_file_bar, &toolbars::FileBar::store_conf_pending,
          this, &MainWindow::commit_settings_before_store);
  _logo_bar = new toolbars::LogoBar(_session, this);
  _logo_bar->setObjectName("logo_bar");

  _sampling_bar->setAllowedAreas(Qt::RightToolBarArea);
  _sampling_bar->hide();
  _trig_bar->setFloatable(false);
  _trig_bar->hide();
  _file_bar->setFloatable(false);
  _file_bar->hide();
  _logo_bar->setFloatable(false);
  _logo_bar->hide();

  _tab_manager->create_tab_widget(this, _vertical_layout);
  _tab_manager->init_initial_tab();

  // Phase 2: Ribbon setup extracted to ThemeManager delegate.
  _theme_manager->setupRibbonCategories();
  setIconSize(QSize(16, 16));

  // Phase 2: dock creation, sliding drawer, sidebar, and connections
  // are all handled by the DockManager delegate.
  pv::view::View *initial_view = _tab_manager->current_view();
  _dock_manager->create_docks(initial_view);
  _dock_manager->setup_drawer(_central_widget, _vertical_layout);
  _dock_manager->setup_side_bar();
  _dock_manager->setup_connections();

  // event filter (non-dock widgets)
  initial_view->installEventFilter(this);
#ifdef PXV_PERF
  // QEvent::UpdateRequest is posted to the TOP-LEVEL widget. MainWindow is a
  // child of pv::MainFrame, so filtering `this` (or the QWindow handle) would
  // never see it — measured: frame.paint_calls stayed empty while the
  // viewport was clearly repainting. Install a dedicated filter on the
  // application object instead, so it sees UpdateRequest without polluting
  // MainWindow::eventFilter's KeyPress handling.
  class PerfFrameFilter : public QObject {
  protected:
    bool eventFilter(QObject *obj, QEvent *ev) override {
      (void)obj;
      if (ev->type() == QEvent::UpdateRequest)
        pv::base::perf::frame_boundary();
      return false;
    }
  };
  static PerfFrameFilter s_perf_filter;
  qApp->installEventFilter(&s_perf_filter);
#endif
  _sampling_bar->installEventFilter(this);
  _trig_bar->installEventFilter(this);
  _file_bar->installEventFilter(this);
  _logo_bar->installEventFilter(this);
  _dock_manager->install_event_filters(this);

  // defaut language
  AppConfig &app = AppConfig::Instance();
  switchLanguage(app.frameOptions.language);
  switchTheme(app.frameOptions.style);

  _sampling_bar->set_view(initial_view);

  // Phase 2: signal/slot wiring extracted to MainWindowSignalConnector.
  _signal_connector->setup_connections();

  // Try load from file.
  QString ldFileName(::AppControl::Instance()->_open_file_name.c_str());
  if (ldFileName != "") {
    std::string file_name = pv::path::ToUnicodePath(ldFileName);

    if (QFile::exists(ldFileName)) {
      pxv_info("Auto load file:%s", file_name.c_str());
      tmp_file = ldFileName;
    } else {
      pxv_err("file is not exists:%s", file_name.c_str());
      MsgBox::Show(
          L_S(STR_PAGE_MSG, S_ID(IDS_MSG_OPEN_FILE_ERROR), "Open file error!"),
          ldFileName, nullptr);
    }
  }

  on_load_device_first();

  _disk_cache_status_label = new QLabel(this);
  statusBar()->addWidget(_disk_cache_status_label);
  _disk_cache_status_label->hide();

  _sample_period_label = new QLabel(this);
  _sample_period_label->setText("采样周期: --");
  statusBar()->addPermanentWidget(_sample_period_label);
  _sample_period_label->show();

  _trig_time_label = new QLabel(this);
  statusBar()->addPermanentWidget(_trig_time_label);
  _trig_time_label->hide();

  _fps_label = new QLabel(this);
  _fps_label->setText("UI: --ms | Dock: --ms");
  statusBar()->addPermanentWidget(_fps_label);
  _fps_label->show();

  _acq_count = 0;
  _status_bar->init(_disk_cache_status_label, _trig_time_label,
                    _sample_period_label, _fps_label);
  if (!_tab_manager->contexts().isEmpty()) {
    _tab_manager->contexts()[0]->activate();
  }
}

void MainWindow::on_load_device_first() {
  if (tmp_file != "") {
    on_load_file(tmp_file);
    tmp_file = "";
  } else {
    _session->set_default_device(interface::DeviceChangeReason::FirstInit);
    // 阶段3修复：必须在 set_default_device() 之后才给 demo 初始标签记录
    // 设备 handle。init_initial_tab() 在 set_default_device() 之前运行，
    // 彼时 _device_agent->handle() 尚未就绪（甚至可能是上一次残留的非 demo
    // 设备 handle），会把错误的 handle（如 VCD 文件设备）记到 demo 标签上，
    // 导致切回 demo 时 activate() 恢复成错误的设备/通道数。set_default_device
    // 之后当前设备即 demo，handle 才正确。自动加载文件分支不走这里——彼时
    // contexts()[0] 是文件标签，其 handle 由 file_ops 的建签流程设置。
    if (!_tab_manager->contexts().isEmpty()) {
      pv::TabContext *init_ctx = _tab_manager->contexts()[0];
      if (init_ctx->device_handle() == NULL_HANDLE) {
        DeviceAgent *da = _session->get_device();
        if (da && da->have_instance()) {
          init_ctx->set_device_handle(da->handle());
          if (init_ctx->document())
            init_ctx->document()->set_device_handle(init_ctx->device_handle());
        }
      }
    }
  }
}

void MainWindow::retranslateUi() {
  _dock_manager->retranslateUi();
  _theme_manager->retranslateRibbon();
}

void MainWindow::on_load_file(QString file_name) { _file_ops->on_load_file(file_name); }

void MainWindow::on_import_file(QString file_name, QString format_id,
                                GHashTable *input_options) {
  _file_ops->on_import_file(file_name, format_id, input_options);
}


void MainWindow::on_session_error() { _event_dispatcher->handle_session_error(); }

void MainWindow::save_config() { _config_io->save_config(); }

int MainWindow::restore_workspace() { return _tab_manager->restore_workspace(); }

bool MainWindow::reopen_recovered_file_tab(pv::TabContext *ctx) {
  return _file_ops->reload_file_into_context(ctx);
}

QString MainWindow::gen_config_file_path(bool isNewFormat) { return _config_io->gen_config_file_path(isNewFormat); }

bool MainWindow::able_to_close() {
  // Only commit UI settings to device when the device has no prior capture
  // data. If the device has data, the settings were already committed during
  // capture setup. Calling commit_settings() unconditionally would overwrite
  // device values (e.g., sample limit loaded from .pxc) with UI dropdown
  // values, which may not have the exact same option (e.g., 200M vs 1G).
  if (_device_agent->is_hardware() && _session->have_hardware_data() == false) {
    _sampling_bar->commit_settings();
  }

  // 跨会话 tab 会话持久化：.pxc 只承载"设备 profile"（自然键 =
  // (driver, workMode)），打开着哪些 tab / 每个 tab 的状态由 workspace 承载。
  // 必须无条件写（不依赖 have_instance —— 那只是 .pxc 的前置条件）。
  //
  // 顺序要求：必须早于 close_detached_windows()。后者逐个 close() 脱离窗口，
  // 触发 onDetachedWindowClosed → setCurrentIndex(idx) 把 tab 收回主窗口并
  // **设为当前**，最后一个被收回的 tab 会成为 current —— 若在其后再收集，
  // activeTab 记的就不是用户真正的最后活动 tab。
  // _tab_manager->save_workspace(); // workspace cancelled

  _tab_manager->close_detached_windows();

  save_config();

  // Check if the user has disabled the save prompt on exit
  if (!AppConfig::Instance().appOptions.promptSaveOnExit) {
    return true;
  }

  if (confirm_to_store_data()) {
    on_save();
    return false;
  }
  return true;
}

void MainWindow::on_side_bar_dock_clicked(int index) { _dock_manager->on_side_bar_dock_clicked(index); }

void MainWindow::on_side_bar_action_clicked(int index) { _dock_manager->on_side_bar_action_clicked(index); }

void MainWindow::on_screenShot() { _file_ops->on_screenShot(); }

void MainWindow::on_save() { _file_ops->on_save(); }

void MainWindow::on_export() { _file_ops->on_export(); }

bool MainWindow::on_load_session(QString name) {
  return load_config_from_file(name);
}

bool MainWindow::load_config_from_file(QString file) { return _config_io->load_config_from_file(file); }

bool MainWindow::gen_config_json(QJsonObject &sessionVar) { return _config_io->gen_config_json(sessionVar); }

bool MainWindow::load_config_from_json(QJsonDocument &doc, bool &haveDecoder) { return _config_io->load_config_from_json(doc, haveDecoder); }

bool MainWindow::on_store_session(QString name) {
  return save_config_to_file(name);
}

bool MainWindow::save_config_to_file(QString name) { return _config_io->save_config_to_file(name); }

bool MainWindow::genSessionData(std::string &str, uint64_t start_index, uint64_t end_index) { return _config_io->genSessionData(str, start_index, end_index); }

::DockOptions *MainWindow::getDockOptions() { return _dock_manager->getDockOptions(); }
void MainWindow::restore_dock() { _dock_manager->restore_dock(); }

int MainWindow::resolveShortcutAction(int key, int modifiers) {
  return _shortcut_manager->resolveShortcutAction(key, modifiers);
}

bool MainWindow::eventFilter(QObject *object, QEvent *event) {
  if (event->type() == QEvent::KeyPress)
    return _shortcut_manager->handleKeyPress(object, event);
  return false;
}

void MainWindow::switchLanguage(int language) { _theme_manager->switchLanguage(language); }

void MainWindow::switchTheme(QString style) {
  _theme_manager->switchTheme(style);
}


void MainWindow::on_data_updated() {
  // Phase 0 (thread-model modernization): consume the capture data-updated
  // flag here instead of inside ViewportPainter::doPaint, so data-refresh
  // decisions leave the paint path (a slow paint can no longer stall the
  // capture cadence). check_update() uses try_lock + flag self-reset, is
  // idempotent, and for ANALOG mode re-broadcasts DataUpdated (async) to
  // keep the view refresh cadence — matching the old paint-time behaviour.
  if (_session)
    _session->check_update();
  _dock_manager->measure_widget()->reCalc();
  current_view()->data_updated();
}

void MainWindow::on_open_doc() { openDoc(); }

void MainWindow::openDoc() {
  const QDir dir(GetAppDataDir());
  const int language = AppConfig::Instance().frameOptions.language;
  const QString pdf = language == LAN_EN ? QStringLiteral("ug31.pdf")
                                         : QStringLiteral("ug25.pdf");
  QDesktopServices::openUrl(QUrl::fromLocalFile(dir.absoluteFilePath(pdf)));
}


void MainWindow::on_update_capture() { current_view()->update_hori_res(); }


void MainWindow::on_cur_snap_samplerate_changed() {
  _dock_manager->measure_widget()->reCalc();
  update_sample_period();
}

/*------------------on event end-------*/

void MainWindow::on_signals_changed() {
  // Rebuild View signals from current SignalModels
  // (SignalFactory::update_signals with AllReplaced preserves UI state), then
  // refresh layout. This ensures LogicSignals pick up new SignalModel pointers
  // and Qt signal/slot connections are re-established after
  // init_signals()/reload() recreates models.
  current_view()->on_signals_changed();
}

void MainWindow::on_receive_trigger(quint64 trigger_pos) {
  current_view()->receive_trigger(trigger_pos);
}

void MainWindow::on_frame_ended() {
  pxv_info("MainWindow::on_frame_ended() [UI-only: Core handles copy+decode+guard]");
  _acq_count++;
  _dock_manager->side_bar()->setItemRunning(SIDEBAR_RUNSTOP, false);
  _dock_manager->side_bar()->setItemRunning(SIDEBAR_INSTANT, false);

  // CRITICAL FIX (fork 迁移遗漏): 采集结束时更新所有 UI 组件的 enabled
  // 状态。is_working() 此时已为 false（action_stop_capture 或 SR_DF_END 路径
  // 设置），update_capture_ui_status() 会据此启用 toolbar/sidebar 按钮、
  // protocol dock 和 device options dock。
  //
  // 之前的问题：single 模式手动停止时，EndCollectWork 不被广播（只在 repeat
  // 模式广播，见 capturemanager.cpp:496-498），而 on_event(EndCollectWorkPrev)
  // 在 GUI 模式下是空操作。所以 UI 状态永远不会被更新，按钮保持禁用状态。
  //
  // 使用统一的 update_capture_ui_status() 而非单独调用各个 update 方法，
  // 确保所有采集状态相关的 UI 组件同步更新，避免遗漏。
  update_capture_ui_status();

  pv::TabContext *ctx = current_context();
  if (ctx && ctx->document()) {
    // CRITICAL FIX: copy_data_to_document + start_all_decode_tasks are now
    // handled exclusively by Core layer:
    //   LOGIC mode: SigSession::on_event(RevEndPacket) → bg copy thread →
    //               CopyToDocDone handler (or ELSE branch: direct decode +
    //               guard release for stream mode).
    //   non-LOGIC mode: DataFeedParser SR_DF_END else branch.
    // MainWindow previously did a DUPLICATE synchronous copy here, which raced
    // with the background copy thread and never released the CaptureOwnerGuard,
    // causing wait_capture_complete to time out forever.
    // 只收割设备/通道元数据；布局不在此处写入（见
    // MainWindow::build_channel_layout 与 Header::persist_channel_layout）。
    ctx->document()->save_signal_config(_session->get_signal_models());
  }
  current_view()->receive_end();
}

void MainWindow::on_frame_began() {
  if (_session->is_instant()) {
    _dock_manager->side_bar()->setItemRunning(SIDEBAR_INSTANT, true);
  } else {
    _dock_manager->side_bar()->setItemRunning(SIDEBAR_RUNSTOP, true);
  }
  pv::TabContext *ctx = current_context();
  if (ctx) {
    ctx->make_live();
    if (ctx->document()) {
      // 已知良性瞬态：此处 clear() 会把 Collecting 中的文档打回 Idle
      //（每帧首包先清旧数据）。状态机 B 的实时分支不依赖 is_collecting()
      //（view_data_sync 由 owned_by_me 保证归属），勿改为条件 clear——
      // 旧快照引用必须在换新执行缓冲前释放。
      ctx->document()->clear();
      // Task 11.3 (R6 对称): is_working 时跳过 set_active_document，
      // 避免覆盖 capture owner——后台采集进行中切换 active 会造成数据归属错乱。
      // END_COLLECT_WORK 时会显式恢复当前 tab 的 active_document 归属。
      if (!_session->is_working()) {
        _session->set_active_document(ctx->document());
      }
    }
    current_view()->set_signal_data_from_source(_session);
  }
  current_view()->frame_began();
}

void MainWindow::on_show_region(quint64 start, quint64 end, bool keep) {
  current_view()->show_region(static_cast<uint64_t>(start), static_cast<uint64_t>(end), keep);
}

void MainWindow::on_show_wait_trigger() { current_view()->show_wait_trigger(); }

void MainWindow::on_repeat_hold(int percent) {
  (void)percent;
  current_view()->repeat_show();
}

void MainWindow::on_decode_done() { _dock_manager->protocol_widget()->update_model(); }

void MainWindow::on_receive_data_len(quint64 len) {
  current_view()->set_receive_len(len);
}

void MainWindow::check_usb_device_speed() { _event_dispatcher->check_usb_device_speed(); }

void MainWindow::reset_all_view() {
  _sampling_bar->reload();
  current_view()->status_clear();
  current_view()->reload();
  current_view()->set_device();
  _dock_manager->trigger_widget()->update_view();
  _dock_manager->trigger_widget()->device_updated();
  _trig_bar->reload();
  _dock_manager->dso_trigger_widget()->update_view();
  _dock_manager->measure_widget()->reload();
  // DeviceOptionsDock refresh is handled by the caller:
  //   - DeviceModeChanged  → on_mode_changed() (lightweight, preserves scaffolding)
  //   - CurrentDeviceChanged → update_view() (full rebuild, called explicitly at line ~3160)
  // if (_sliding_drawer->isOpen())
  //   _sliding_drawer->close();
  // _side_bar->clearAllChecked();

  if (_device_agent->get_work_mode() == ANALOG)
    current_view()->get_viewstatus()->setVisible(false);
  else
    current_view()->get_viewstatus()->setVisible(true);
}

// ---------------------------------------------------------------------------
// Rebind model (device-keyed data pool): tab ↔ slot routing helpers.
// ---------------------------------------------------------------------------

void MainWindow::rebind_current_tab_to_fresh_document() {
  rebind_tab_to_fresh_document(tab_manager()->current_context());
}

void MainWindow::rebind_tab_to_fresh_document(pv::TabContext *ctx,
                                              bool make_active) {
  if (!ctx)
    return;
  auto *reg = _session->document_registry();
  size_t new_idx = reg->take_document(
      std::make_unique<pv::data::SessionDocument>(_session->device()));
  auto new_doc = reg->get_shared_by_index(new_idx);
  if (!new_doc)
    return;
  new_doc->set_device_handle(_session->get_device()->handle());
  // Pin the outgoing pool slot, bind the fresh document, and follow the tab
  // identity to the newly-active device (later tab switches restore THIS
  // device for this tab).
  ctx->rebind_document(new_doc, new_idx);
  ctx->mark_document_owned(new_idx);
  ctx->set_device_handle(_session->get_device()->handle());
  if (make_active)
    _session->set_active_document(new_doc.get());
  // Detach the view from the pinned slot: drop its trace wrappers (the
  // slot's stacks stay alive with the slot) and its data bindings.
  // Everything is rebuilt from the fresh (empty) document.
  // 【绑定修复】绑新空文档而非 nullptr：_document 是统一裁决器识别"本 tab
  // 自己的采集"的身份前提（owned_by_me/doc_collecting/gen_owner_is_render_doc），
  // 绑 nullptr 会让下一次采集在整场期间被误判为外来采集 → 进度条/ruler
  // 空白。空文档绑定即清残留（新文档无快照），残留信号指针由下方
  // clear_signal_data() 清除；此后 document_ptr() == render_document() 恒成立。
  if (pv::view::View *v = ctx->view()) {
    v->set_data_document(new_doc.get());
    v->clear_signal_data();
    v->mark_derived_traces_dirty();
    v->sync_derived_traces();
  }
}

bool MainWindow::route_to_file_device_data(ds_device_handle handle) {
  // 数据模型重构步骤6：设备下拉选择文件设备 = 【当前 tab 借用】该文件的池槽
  // 文档（渲染主体换绑）并显示其数据。与旧 rebind 模型 v2 的本质区别：
  // 所有权不变——TabContext 的 _document/_device_handle 一字不动，借用只是
  // 一个可显式解除的渲染状态（_borrow_doc），因此不再产生"tab 身份被静默
  // 改写"的混乱；属主 tab 关闭时借用自动解除、回落本 tab 数据。
  // 无池槽 → false，调用方走 legacy 冷路径（set_device）。
  if (handle == NULL_HANDLE)
    return false;
  if (_session->is_working() || _session->is_saving())
    return false;
  auto *reg = _session->document_registry();
  auto slot = reg->find_file_device_document_shared(handle);
  if (!slot)
    return false;

  pv::TabContext *ctx = tab_manager()->current_context();
  if (!ctx)
    return false;
  // 已经是该文件的属主 tab（或已在借用它）→ 无需动作。
  if (ctx->document() == slot.get() || ctx->render_document() == slot.get())
    return true;

  // 借用来源名 = 该文件的属主 tab 标题（UI 角标显示"⇢ <文件名>"）。
  for (pv::TabContext *c : _tab_manager->contexts()) {
    if (c && c->document() == slot.get()) {
      ctx->set_borrow_label(c->title());
      break;
    }
  }
  ctx->borrow_document(slot, handle);
  // 走标准 activate 五段链：恢复借用设备（TabSwitch）→ 意图应用（文件池槽
  // 的配置/模型）→ 绑定该池槽数据 → 视图收尾。
  ctx->activate();
  _tab_manager->update_tab_style(_tab_manager->contexts().indexOf(ctx));
  return true;
}

bool MainWindow::route_device_selection(ds_device_handle handle) {
  // 数据模型重构步骤7 补充：设备下拉选择的统一路由。
  //  1) 文件设备（有池槽）→ 当前 tab 借用显示（route_to_file_device_data）。
  //  2) demo/硬件设备 + 当前 tab 是文件会话（池槽属主）→ 跳到该设备的会话
  //     tab。文件 tab 的会话就是那个文件，在它上面"就地切到 demo"既说不清
  //     归属，又会把 demo 采集写进文件池槽——离开文件会话、回到 demo 会话
  //     tab 才是正确语义。
  //  3) 其余情况 → false，调用方走 legacy set_device（当前 tab 本就是该设备
  //     的会话，或没有更合适的会话 tab 可去）。
  if (handle == NULL_HANDLE)
    return false;
  if (_session->is_working() || _session->is_saving())
    return false;

  // 1) 文件设备借用路径。
  if (_session->document_registry()->find_file_device_document(handle)) {
    if (route_to_file_device_data(handle))
      return true;
  }

  // 2) 当前 tab 是文件会话 → 跳到目标设备的会话 tab。
  pv::TabContext *ctx = tab_manager()->current_context();
  if (ctx && ctx->document() && ctx->document()->is_file_device_slot()) {
    const auto &contexts = _tab_manager->contexts();
    int best = -1;
    for (int i = 0; i < contexts.size(); ++i) {
      pv::TabContext *c = contexts[i];
      if (!c || c == ctx || !c->document() ||
          c->document()->is_file_device_slot())
        continue;
      if (c->device_handle() == handle) {
        best = i;   // 精确匹配目标设备的会话
        break;
      }
      if (best < 0)
        best = i;   // 兜底：第一个非文件会话 tab
    }
    if (best >= 0) {
      if (_tab_manager->tab_widget()->currentIndex() != best)
        _tab_manager->tab_widget()->setCurrentIndex(best);
      return true;   // activate 链会完成真正的 set_device(TabSwitch)
    }
    return false;    // 没有可去的会话 tab → legacy
  }

  return false;
}

bool MainWindow::confirm_to_store_data() {
  bool ret = false;
  _is_save_confirm_msg = true;

  if (_session->have_hardware_data() && _session->is_first_store_confirm()) {
    // Only popup one time.
    ret = MsgBox::Confirm(
        L_S(STR_PAGE_MSG, S_ID(IDS_MSG_SAVE_CAPDATE), "Save captured data?"));

    if (!ret && _is_auto_switch_device) {
      pxv_info("The data save confirm end, auto switch to the new device.");
      _is_auto_switch_device = false;

      if (_session->is_working())
        _session->stop_capture();

      _session->set_default_device();
    }
  }

  _is_save_confirm_msg = false;
  return ret;
}

void MainWindow::check_config_file_version() { _config_io->check_config_file_version(); }

void MainWindow::load_device_config() { _config_io->load_device_config(); }

QJsonDocument MainWindow::get_config_json_from_data_file(QString file,
                                                         bool &bSucesss) { return _config_io->get_config_json_from_data_file(file, bSucesss); }

QJsonArray MainWindow::get_decoder_json_from_data_file(QString file,
                                                       bool &bSucesss) { return _config_io->get_decoder_json_from_data_file(file, bSucesss); }

QJsonObject MainWindow::get_cursors_json_from_data_file(QString file,
                                                        bool &bSucesss) { return _config_io->get_cursors_json_from_data_file(file, bSucesss); }

void MainWindow::update_capture_ui_status() {
  _dock_manager->update_toolbar_view_status();
  _dock_manager->protocol_widget()->update_view_status();
  _dock_manager->device_options_widget()->update_widgets_status();
}

// Phase 2: update_toolbar_view_status() extracted to DockManager.
// This thin forwarder keeps existing callers (SessionEventDispatcher,
// on_frame_ended, etc.) working without changes.
void MainWindow::update_toolbar_view_status() {
  _dock_manager->update_toolbar_view_status();
}

// ---------------------------------------------------------------------------
// IEventListener::on_event overrides (Task 12 — fully typed event dispatch).
//
// Each override corresponds to one of the 41 event structs in events.h and
// contains its handler body directly (no int dispatch, no switch). The former
// per-responsibility (int,int) helpers and the legacy IMessageListener /
// DSV_MSG_* / broadcast_msg / trigger_message infrastructure have been
// removed. broadcast<T>() / broadcast_sync<T>() / broadcast_async<T>() are
// the only dispatch paths: broadcast<T>() is synchronous and is invoked from
// within the async-dispatched handler, so these overrides already run on
// qApp's thread (main thread) — no GUI-thread marshal is needed.
//
// Empty-body overrides:
//   * CaptureOwnerChanged — R3: carries document slot indices; MainWindow
//     re-queries DocumentRegistry when needed (no int param race).
//   * CopyToDocDone / DecodeDone / SignalsChanged / DataUpdated /
//     DeviceConfigUpdated — these events have no GUI work to do in
//     MainWindow.
// ---------------------------------------------------------------------------

// Phase 2: Public wrapper for SessionEventDispatcher
std::map<pv::data::ChannelLayoutKey, pv::data::ChannelLayoutState>
MainWindow::build_channel_layout(pv::view::View *view) {
  (void)view;
  // 布局（view_index / v_offset / own_height）不由"事件时机的瞬时快照"写入。
  // 那些时机（设备切换、模式变更、选项更新、采集结束）View 可能正处在
  // reload()/rebuild 的重建窗口内，own_height 还是默认 -1 —— 一写就把文档里
  // 正确的持久化值抹成 -1，表现为"退出后高度丢失、下次打开加载到空值"。
  //
  // 布局的唯一写入点是 Header::persist_channel_layout()（用户显式拖动分隔条 /
  // 右键菜单设置高度/重置行高的动作）。
  //
  // 返回空 map：save_signal_config 对通道走"继承旧值"分支，布局保持不变；其余
  // 通道元数据（enabled / name / type / trig_type / colour）照常收割。
  return {};
}

// ---------------------------------------------------------------------------
// IEventListener forwarding removed — SessionEventDispatcher now registers
// directly with EventBus via subscribe<T>(). No forwarding needed.
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// IServiceEventListener — forwarded to SessionEventDispatcher (Phase 2).
// The actual View-operation routing logic lives in the dispatcher.
// ---------------------------------------------------------------------------
void MainWindow::on_service_event(const pv::api::ServiceEventData &data) {
  _event_dispatcher->on_service_event(data);
}

void MainWindow::calc_min_height() {
  if (_frame != nullptr) {
    if (_device_agent->get_work_mode() == LOGIC) {
      int ch_num = _session->get_ch_num(-1);
      int win_height = Base_Height + Per_Chan_Height * ch_num;

      if (win_height < Min_Height)
        _frame->setMinimumHeight(win_height);
      else
        _frame->setMinimumHeight(Min_Height);
    } else {
      _frame->setMinimumHeight(Min_Height);
    }
  }
}

void MainWindow::delay_prop_msg(QString strMsg) {
  _strMsg = strMsg;
  if (_strMsg != "") {
    _delay_prop_msg_timer.Start(500);
  }
}

void MainWindow::on_delay_prop_msg() {
  _delay_prop_msg_timer.Stop();

  if (_strMsg != "") {
    MsgBox::Show("", _strMsg, this, &_msg);
    _msg = nullptr;
  }
}

void MainWindow::update_title_bar_text() {
  // Set the title
  QString title = QApplication::applicationName() + " v" +
                  QApplication::applicationVersion();
  AppConfig &app = AppConfig::Instance();

  if (_title_ext_string != "" && app.appOptions.displayProfileInBar) {
    title += " [" + _title_ext_string + "]";
  }

  if (_lst_title_string != title) {
    _lst_title_string = title;

    setWindowTitle(
        QApplication::translate("MainWindow", title.toLocal8Bit().data(), 0));
    _title_bar->setTitle(this->windowTitle());
  }
}

void MainWindow::load_demo_decoder_config(QString optname) { _config_io->load_demo_decoder_config(optname); }

void MainWindow::apply_end_device_options() {
  // 命令/通知拆分（2026-09-16）：原 SessionEventDispatcher::on_end_device_options
  // 的事件订阅者逻辑整体迁入。demo pattern 变化时的状态转移（Core 命令
  // clear_view_data/init_signals/set_collect_mode/start_capture + View 层
  // 解码器配置重载）由 dock 提交流程显式调用，不再经 EventBus 订阅者暗改。
  if (_device_agent->is_demo() && _device_agent->get_work_mode() == LOGIC) {
    QString pattern_mode = _device_agent->get_demo_operation_mode();

    if (pattern_mode != _pattern_mode) {
      _pattern_mode = pattern_mode;

      _device_agent->update();
      _session->clear_view_data();
      _session->init_signals();
      update_toolbar_view_status();
      _sampling_bar->update_sample_rate_list();
      _dock_manager->protocol_widget()->del_all_protocol();

      if (_pattern_mode != "random") {
        _session->set_collect_mode(COLLECT_SINGLE);
        load_demo_decoder_config(_pattern_mode);
        _session->start_capture(false);
      }
    }
  }
  calc_min_height();
}

void MainWindow::commit_settings_before_store() {
  // 命令/通知拆分（2026-09-16）：原 SessionEventDispatcher::on_store_conf_prev
  // 的事件订阅者逻辑迁入。保存流程的前置提交 —— 同步执行（信号直连），
  // 保证 sig_store_session 读取时驱动内已是最新采样设置。
  if (_device_agent && _device_agent->is_hardware() && _session &&
      !_session->have_hardware_data()) {
    _sampling_bar->commit_settings();
  }
}

QWidget *MainWindow::GetBodyView() { return current_view(); }

pv::view::View *MainWindow::current_view() { return _tab_manager->current_view(); }
pv::TabContext *MainWindow::current_context() { return _tab_manager->current_context(); }
void MainWindow::add_tab(pv::TabContext *ctx) { _tab_manager->add_tab(ctx); }
void MainWindow::remove_tab(int index) { _tab_manager->remove_tab(index); }
void MainWindow::update_tab_style(int index) { _tab_manager->update_tab_style(index); }
void MainWindow::on_tab_changed(int index) { _tab_manager->on_tab_changed(index); }
void MainWindow::on_tab_moved(int from, int to) { _tab_manager->on_tab_moved(from, to); }
void MainWindow::on_tab_detach(int index, QWidget *widget, const QString &title) { _tab_manager->on_tab_detach(index, widget, title); }
void MainWindow::on_tab_attached(QWidget *widget, const QString &title) { _tab_manager->on_tab_attached(widget, title); }
void MainWindow::on_new_tab_requested() { _tab_manager->on_new_tab_requested(); }
void MainWindow::update_disk_cache_status() {
  _status_bar->update_disk_cache_status();
}

void MainWindow::update_fps() {
  _status_bar->update_fps();
}

void MainWindow::update_sample_period() {
  _status_bar->update_sample_period();
}

} // namespace pv
