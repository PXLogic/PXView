/*
 * This file is part of the PXView project.
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#ifndef PXVIEW_PV_MCPCONTROLDOCK_H
#define PXVIEW_PV_MCPCONTROLDOCK_H

#include <QList>
#include <QWidget>
#include "pv/ui/uimanager.h"
#include "pv/mcp/mcp_agent_config.h"
#include "pv/widgets/smoothscrollarea.h"

class QLabel;
class QPushButton;
class QVBoxLayout;
class AppControl;

namespace pv {

namespace api { class McpTransport; }

namespace dock {

// Scrollable like the other dock pages (Protocol/Measure/Function…): the
// content keeps its natural height and the panel scrolls instead of squeezing
// widgets when the drawer is short.
class McpControlDock : public pv::widgets::SmoothScrollArea, public IUiWindow
{
    Q_OBJECT

public:
    explicit McpControlDock(AppControl *app, QWidget *parent = nullptr);
    ~McpControlDock() override;

    void refresh_status();

private slots:
    void on_open_web_console();
    void on_restart_mcp();
    void on_copy_command();
    void on_autoconfig_agent();
    void on_autoconfig_all();
    void on_autoconfig_revert();

private:
    struct AgentAutoConfigButton {
        QString agent_id;
        QPushButton *button = nullptr;
    };

    void setup_ui();
    void add_command_row(QVBoxLayout *parent_layout, const QString &agent_id,
                         const QString &tool_name, const QString &command);
    void refresh_autoconfig_buttons();
    void show_autoconfig_results(const QList<pv::mcp::AgentConfigResult> &results);
    pv::api::McpTransport* get_mcp_transport() const;
    int get_mcp_port() const;
    void retranslateUi();

    // IUiWindow
    void UpdateLanguage() override;
    void UpdateTheme() override;
    void UpdateFont() override;

    AppControl *_app;
    QWidget *_content = nullptr;
    QLabel *_status_label;
    QLabel *_address_label;
    QPushButton *_btn_open_web;
    QPushButton *_btn_restart;
    QLabel *_section1_title = nullptr;
    QLabel *_section1_desc = nullptr;
    QLabel *_section2_title = nullptr;
    QLabel *_section2_desc = nullptr;
    QPushButton *_btn_autoconfig_all = nullptr;
    QPushButton *_btn_autoconfig_revert = nullptr;
    QLabel *_autoconfig_result_label = nullptr;
    QList<AgentAutoConfigButton> _agent_autoconfig_btns;
    QLabel *_section3_title = nullptr;
    QLabel *_section3_desc = nullptr;
    QPushButton *_copy_prompt_btn = nullptr;
    QList<QPushButton*> _command_copy_btns;  // 命令行的 "复制" 按钮,语言切换时重译
};

} // namespace dock
} // namespace pv

#endif // PXVIEW_PV_MCPCONTROLDOCK_H
