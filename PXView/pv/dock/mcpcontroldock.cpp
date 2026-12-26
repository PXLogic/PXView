/*
 * This file is part of the PXView project.
 * This program is free software; you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation; either version 2 of the License, or
 * (at your option) any later version.
 */

#include "pv/dock/mcpcontroldock.h"
#include "pv/core/appcontrol.h"
#include "pv/api/mcp_transport.h"
#include "pv/config/appconfig.h"
#include "pv/core/langresource.h"
#include "pv/ui/dockfonts.h"
#include "pv/mcp/mcp_instructions_gen.h"

#include <QVBoxLayout>
#include <QHBoxLayout>
#include <QLabel>
#include <QPushButton>
#include <QClipboard>
#include <QGuiApplication>
#include <QDesktopServices>
#include <QUrl>
#include <QFrame>
#include <QTextEdit>
#include <QStringList>
#include <QTimer>
#include <QEventLoop>

namespace pv {
namespace dock {

McpControlDock::McpControlDock(AppControl *app, QWidget *parent)
    : pv::widgets::SmoothScrollArea(parent)
    , _app(app)
    , _status_label(nullptr)
    , _address_label(nullptr)
    , _btn_open_web(nullptr)
    , _btn_restart(nullptr)
{
    setWidgetResizable(true);
    setFrameShape(QFrame::NoFrame);
    setHorizontalScrollBarPolicy(Qt::ScrollBarAsNeeded);
    setObjectName("dock_mcp_scroll");
    setup_ui();
    refresh_status();
    ADD_UI(this);
}

McpControlDock::~McpControlDock()
{
    REMOVE_UI(this);
}

void McpControlDock::setup_ui()
{
    _content = new QWidget(this);
    setWidget(_content);

    QVBoxLayout *layout = new QVBoxLayout(_content);
    layout->setContentsMargins(16, 16, 16, 16);
    layout->setSpacing(12);

    QFont title_font = dock_font_section_title();
    QFont content_font = dock_font_content();

    // --- Section 1: Web Console ---
    _section1_title = new QLabel(_content);
    _section1_title->setFont(title_font);
    layout->addWidget(_section1_title);

    _section1_desc = new QLabel(_content);
    _section1_desc->setWordWrap(true);
    _section1_desc->setFont(content_font);
    layout->addWidget(_section1_desc);

    _btn_open_web = new QPushButton(_content);
    _btn_open_web->setMinimumHeight(36);
    connect(_btn_open_web, &QPushButton::clicked, this, &McpControlDock::on_open_web_console);
    layout->addWidget(_btn_open_web);

    layout->addSpacing(8);

    // --- Section 2: Connect AI Tool ---
    _section2_title = new QLabel(_content);
    _section2_title->setFont(title_font);
    layout->addWidget(_section2_title);

    // Status row
    QHBoxLayout *status_layout = new QHBoxLayout();
    _status_label = new QLabel(_content);
    _status_label->setFont(content_font);
    status_layout->addWidget(_status_label);
    status_layout->addStretch();
    _address_label = new QLabel(_content);
    _address_label->setFont(content_font);
    status_layout->addWidget(_address_label);
    layout->addLayout(status_layout);

    _section2_desc = new QLabel(_content);
    _section2_desc->setWordWrap(true);
    _section2_desc->setFont(content_font);
    layout->addWidget(_section2_desc);

    // One-click: write the pxview entry straight into the detected clients'
    // config files (no terminal needed).
    _btn_autoconfig_all = new QPushButton(_content);
    _btn_autoconfig_all->setMinimumHeight(36);
    connect(_btn_autoconfig_all, &QPushButton::clicked, this, &McpControlDock::on_autoconfig_all);
    layout->addWidget(_btn_autoconfig_all);

    _btn_autoconfig_revert = new QPushButton(_content);
    _btn_autoconfig_revert->setMinimumHeight(36);
    connect(_btn_autoconfig_revert, &QPushButton::clicked, this, &McpControlDock::on_autoconfig_revert);
    layout->addWidget(_btn_autoconfig_revert);

    _autoconfig_result_label = new QLabel(_content);
    _autoconfig_result_label->setWordWrap(true);
    _autoconfig_result_label->setFont(content_font);
    _autoconfig_result_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    _autoconfig_result_label->setObjectName("mcpAutoConfigResult");
    layout->addWidget(_autoconfig_result_label);

    // Command rows — port resolved dynamically at refresh time
    add_command_row(layout, "claude", "Claude Code",
        QString("claude mcp add --transport http pxview http://127.0.0.1:%1").arg(get_mcp_port()));
    add_command_row(layout, "codex", "Codex",
        QString("codex mcp add --url http://127.0.0.1:%1 pxview").arg(get_mcp_port()));
    add_command_row(layout, "opencode", "OpenCode",
        QString("opencode --mcp http://127.0.0.1:%1").arg(get_mcp_port()));
    add_command_row(layout, "gemini", "Gemini CLI",
        QString("gemini mcp add -t http -s user pxview http://127.0.0.1:%1/mcp").arg(get_mcp_port()));
    add_command_row(layout, "grokbuild", "Grok Build",
        QString("grok mcp add --transport http pxview http://127.0.0.1:%1/mcp").arg(get_mcp_port()));
    add_command_row(layout, "cursor", QStringLiteral("Cursor (~/.cursor/mcp.json)"),
        QString("{\"mcpServers\":{\"pxview\":{\"url\":\"http://127.0.0.1:%1/mcp\"}}}")
            .arg(get_mcp_port()));
    add_command_row(layout, "dsh", "DeepSeek Harness (DSH)",
        QString("- insert: [{id: mcp-pxview, name: '@deepseek-ai/dsh-mcp-client', "
                "config: {serverName: pxview, transport: streamable-http, "
                "url: http://127.0.0.1:%1/mcp}}]").arg(get_mcp_port()));

    layout->addSpacing(8);

    _btn_restart = new QPushButton(_content);
    _btn_restart->setMinimumHeight(36);
    connect(_btn_restart, &QPushButton::clicked, this, &McpControlDock::on_restart_mcp);
    layout->addWidget(_btn_restart);

    layout->addSpacing(8);

    // --- Section 3: System Prompt ---
    _section3_title = new QLabel(_content);
    _section3_title->setFont(title_font);
    layout->addWidget(_section3_title);

    _section3_desc = new QLabel(_content);
    _section3_desc->setWordWrap(true);
    _section3_desc->setFont(content_font);
    layout->addWidget(_section3_desc);

    // System prompt is embedded at compile time from mcp_instructions.txt
    // (single source of truth — same content the MCP SDK sends to clients)
    QString system_prompt = QString::fromUtf8(pv::mcp::kInstructions);

    QFrame *prompt_frame = new QFrame(_content);
    prompt_frame->setFrameShape(QFrame::StyledPanel);
    prompt_frame->setObjectName("mcpPromptFrame");
    QVBoxLayout *prompt_layout = new QVBoxLayout(prompt_frame);
    prompt_layout->setContentsMargins(8, 8, 8, 8);
    prompt_layout->setSpacing(8);

    QTextEdit *prompt_text = new QTextEdit(_content);
    prompt_text->setPlainText(system_prompt);
    prompt_text->setReadOnly(true);
    prompt_text->setFont(QFont("Consolas", 9));
    prompt_text->setFrameShape(QFrame::NoFrame);
    prompt_text->setStyleSheet("background: transparent;");
    prompt_text->setMinimumHeight(180);
    prompt_layout->addWidget(prompt_text);

    _copy_prompt_btn = new QPushButton(_content);
    _copy_prompt_btn->setMinimumHeight(24);
    _copy_prompt_btn->setFont(QFont("", 8));
    _copy_prompt_btn->setProperty("cmd_text", system_prompt);
    connect(_copy_prompt_btn, &QPushButton::clicked, this, &McpControlDock::on_copy_command);
    prompt_layout->addWidget(_copy_prompt_btn);

    layout->addWidget(prompt_frame);

    layout->addStretch();

    retranslateUi();
}

void McpControlDock::add_command_row(QVBoxLayout *parent_layout, const QString &agent_id,
                                      const QString &tool_name, const QString &command)
{
    QFont content_font = dock_font_content();

    // Name row: tool name on the left, per-agent "Auto-configure" on the right.
    QHBoxLayout *name_layout = new QHBoxLayout();
    QLabel *name_label = new QLabel(tool_name, this);
    name_label->setFont(content_font);
    name_layout->addWidget(name_label);
    name_layout->addStretch();

    QPushButton *auto_btn = new QPushButton(_content);
    auto_btn->setMinimumHeight(24);
    auto_btn->setFont(QFont("", 8));
    auto_btn->setProperty("agent_id", agent_id);
    connect(auto_btn, &QPushButton::clicked, this, &McpControlDock::on_autoconfig_agent);
    name_layout->addWidget(auto_btn);
    _agent_autoconfig_btns.append({agent_id, auto_btn});
    parent_layout->addLayout(name_layout);

    // Command text in a frame that looks like a code block
    QFrame *cmd_frame = new QFrame(_content);
    cmd_frame->setFrameShape(QFrame::StyledPanel);
    cmd_frame->setObjectName("mcpCmdFrame");
    QHBoxLayout *frame_layout = new QHBoxLayout(cmd_frame);
    frame_layout->setContentsMargins(8, 4, 4, 4);

    QLabel *cmd_label = new QLabel(command, _content);
    cmd_label->setFont(QFont("Consolas", 9));
    cmd_label->setWordWrap(true);
    cmd_label->setTextInteractionFlags(Qt::TextSelectableByMouse);
    cmd_label->setSizePolicy(QSizePolicy::Expanding, QSizePolicy::Preferred);
    frame_layout->addWidget(cmd_label);

    QPushButton *copy_btn = new QPushButton(_content);
    copy_btn->setMinimumHeight(24);
    copy_btn->setFont(QFont("", 8));
    // Store command as property for the slot
    copy_btn->setProperty("cmd_text", command);
    connect(copy_btn, &QPushButton::clicked, this, &McpControlDock::on_copy_command);
    frame_layout->addWidget(copy_btn);

    _command_copy_btns.append(copy_btn);

    parent_layout->addWidget(cmd_frame);
}

void McpControlDock::retranslateUi()
{
    _section1_title->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_WEB_CONSOLE), "Web Console"));
    _section1_desc->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_WEB_CONSOLE_DESC),
        "Open the visual diagnostic interface to control devices using natural language."));
    _btn_open_web->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_OPEN_WEB), "Open MCP Web Console"));
    _section2_title->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_DEVELOPER), "Connect AI Tool"));
    _section2_desc->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_DEVELOPER_DESC),
        "Click \"Auto-configure\" to write PXView into your AI tool's config file, "
        "or copy the command below and run it in a terminal."));
    _btn_autoconfig_all->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_AUTOCONFIG_ALL),
        "One-click configure detected AI tools"));
    _btn_autoconfig_revert->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_AUTOCONFIG_REVERT),
        "One-click revert config (remove pxview)"));
    _btn_autoconfig_revert->setToolTip(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_AUTOCONFIG_TIP_REVERT),
        "Remove the pxview entry PXView added to each AI tool's config (other settings are kept)"));
    _btn_restart->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_RESTART), "Restart MCP Service"));
    _section3_title->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_SYSTEM_PROMPT), "System Prompt (for AI)"));
    _section3_desc->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_SYSTEM_PROMPT_DESC),
        "Copy this text and give it to your AI tool to guide its behavior:"));
    _copy_prompt_btn->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_COPY_SYSTEM_PROMPT), "Copy System Prompt"));
    _copy_prompt_btn->setToolTip(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_COPY_TOOLTIP), "Copy to clipboard"));

    const QString copy_text = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_COPY), "Copy");
    const QString copy_tip = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_COPY_TOOLTIP), "Copy to clipboard");
    for (QPushButton *btn : _command_copy_btns) {
        btn->setText(copy_text);
        btn->setToolTip(copy_tip);
    }

    const QString autoconfig_text = L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_AUTOCONFIG), "Auto-configure");
    for (const AgentAutoConfigButton &entry : _agent_autoconfig_btns) {
        entry.button->setText(autoconfig_text);
    }

    // status label 在 refresh_status() 中通过 L_S 实时获取,这里触发一次刷新
    refresh_status();
    refresh_autoconfig_buttons();
}

void McpControlDock::refresh_status()
{
    pv::api::McpTransport *transport = get_mcp_transport();
    bool running = transport && transport->is_running();

    if (running) {
        _status_label->setText(QString::fromUtf8("\xe2\x97\x8f ") +
            L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_RUNNING), "Running"));
        QColor okColor = AppConfig::Instance().GetThemeColor("@dock-status-ok");
        _status_label->setStyleSheet(QString("color: %1;").arg(okColor.isValid() ? okColor.name() : "#4ec9b0"));
        _address_label->setText(QString("127.0.0.1:%1").arg(get_mcp_port()));
    } else {
        _status_label->setText(QString::fromUtf8("\xe2\x97\x8f ") +
            L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_STOPPED), "Stopped"));
        QColor errColor = AppConfig::Instance().GetThemeColor("@dock-status-error");
        _status_label->setStyleSheet(QString("color: %1;").arg(errColor.isValid() ? errColor.name() : "#f44747"));
        _address_label->setText("-");
    }
}

void McpControlDock::on_open_web_console()
{
    QDesktopServices::openUrl(QUrl(QString("http://127.0.0.1:%1/").arg(get_mcp_port())));
}

void McpControlDock::on_copy_command()
{
    QPushButton *btn = qobject_cast<QPushButton*>(sender());
    if (!btn)
        return;
    QString cmd = btn->property("cmd_text").toString();
    if (!cmd.isEmpty())
        QGuiApplication::clipboard()->setText(cmd);
}

void McpControlDock::on_restart_mcp()
{
    pv::api::McpTransport *transport = get_mcp_transport();
    if (!transport)
        return;

    // Graceful restart: stop() now properly cleans up all SSE clients and
    // pending sockets before destroying the QTcpServer, preventing
    // use-after-free when on_service_event fires during restart.
    transport->stop();

    // Brief delay to let the OS release the listening port and let any
    // pending socket disconnected signals propagate through the event loop.
    QEventLoop loop;
    QTimer::singleShot(500, &loop, &QEventLoop::quit);
    loop.exec();

    transport->start();
    refresh_status();
}

pv::api::McpTransport* McpControlDock::get_mcp_transport() const
{
    if (!_app)
        return nullptr;
    return _app->get_mcp_transport();
}

int McpControlDock::get_mcp_port() const
{
    pv::api::McpTransport *transport = get_mcp_transport();
    if (transport)
        return transport->get_port();
    // Fallback to AppControl's configured port (before transport is created)
    if (_app)
        return _app->get_mcp_port();
    return 10110;
}

void McpControlDock::on_autoconfig_agent()
{
    QPushButton *btn = qobject_cast<QPushButton*>(sender());
    if (!btn)
        return;
    const QString agent_id = btn->property("agent_id").toString();
    QList<pv::mcp::AgentConfigResult> results;
    results.append(pv::mcp::McpAgentConfig::configure(agent_id, get_mcp_port()));
    show_autoconfig_results(results);
    refresh_autoconfig_buttons();
}

void McpControlDock::on_autoconfig_all()
{
    QList<pv::mcp::AgentConfigResult> results =
        pv::mcp::McpAgentConfig::configure_detected(get_mcp_port());
    if (results.isEmpty()) {
        _autoconfig_result_label->setText(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_AUTOCONFIG_NONE),
            "No installed AI tool detected."));
        return;
    }
    show_autoconfig_results(results);
    refresh_autoconfig_buttons();
}

void McpControlDock::on_autoconfig_revert()
{
    const QList<pv::mcp::AgentConfigResult> results = pv::mcp::McpAgentConfig::revert_all();
    QStringList lines;
    for (const pv::mcp::AgentConfigResult &result : results) {
        if (!result.ok) {
            lines.append(result.display_name + QStringLiteral(": ")
                + QString::fromUtf8(L_S(STR_PAGE_DLG,
                    S_ID(IDS_DLG_MCP_AUTOCONFIG_FAILED), "Failed: %1")).arg(result.error));
        } else if (result.changed) {
            lines.append(result.display_name + QStringLiteral(": ")
                + QString::fromUtf8(L_S(STR_PAGE_DLG,
                    S_ID(IDS_DLG_MCP_AUTOCONFIG_REMOVED), "Removed %1")).arg(result.config_path));
        }
    }
    if (lines.isEmpty()) {
        _autoconfig_result_label->setText(L_S(STR_PAGE_DLG,
            S_ID(IDS_DLG_MCP_AUTOCONFIG_NOT_CONFIGURED), "Nothing to revert"));
    } else {
        _autoconfig_result_label->setText(lines.join(QLatin1Char('\n')));
    }
    refresh_autoconfig_buttons();
}

void McpControlDock::show_autoconfig_results(const QList<pv::mcp::AgentConfigResult> &results)
{
    QStringList lines;
    for (const pv::mcp::AgentConfigResult &result : results) {
        QString line = result.display_name;
        if (!result.ok) {
            line += QStringLiteral(": ") + QString::fromUtf8(L_S(STR_PAGE_DLG,
                S_ID(IDS_DLG_MCP_AUTOCONFIG_FAILED), "Failed: %1")).arg(result.error);
        } else if (result.changed) {
            line += QStringLiteral(": ") + QString::fromUtf8(L_S(STR_PAGE_DLG,
                S_ID(IDS_DLG_MCP_AUTOCONFIG_WRITTEN), "Written to %1")).arg(result.config_path);
        } else {
            line += QStringLiteral(": ") + QString::fromUtf8(L_S(STR_PAGE_DLG,
                S_ID(IDS_DLG_MCP_AUTOCONFIG_ALREADY), "Already configured"));
        }
        lines.append(line);
    }
    _autoconfig_result_label->setText(lines.join(QLatin1Char('\n')));
}

void McpControlDock::refresh_autoconfig_buttons()
{
    const QList<pv::mcp::AgentStatus> statuses =
        pv::mcp::McpAgentConfig::statuses(get_mcp_port());
    bool any_detected = false;
    bool any_entry = false;
    for (const pv::mcp::AgentStatus &status : statuses) {
        any_detected = any_detected || status.detected;
        any_entry = any_entry || status.has_entry;
        for (const AgentAutoConfigButton &entry : _agent_autoconfig_btns) {
            if (entry.agent_id != status.id)
                continue;
            QPushButton *btn = entry.button;
            btn->setEnabled(status.detected);
            if (!status.detected) {
                btn->setToolTip(L_S(STR_PAGE_DLG, S_ID(IDS_DLG_MCP_AUTOCONFIG_TIP_MISSING),
                    "Not detected. Install the tool first, or copy the command below."));
            } else if (status.configured) {
                btn->setToolTip(QString::fromUtf8(L_S(STR_PAGE_DLG,
                    S_ID(IDS_DLG_MCP_AUTOCONFIG_TIP_DONE), "Configured: %1"))
                    .arg(status.config_path));
            } else {
                btn->setToolTip(QString::fromUtf8(L_S(STR_PAGE_DLG,
                    S_ID(IDS_DLG_MCP_AUTOCONFIG_TIP_WRITE), "Write config file: %1"))
                    .arg(status.config_path));
            }
        }
    }
    if (_btn_autoconfig_all)
        _btn_autoconfig_all->setEnabled(any_detected);
    if (_btn_autoconfig_revert)
        _btn_autoconfig_revert->setEnabled(any_entry);
}

void McpControlDock::UpdateLanguage() { retranslateUi(); }
void McpControlDock::UpdateTheme() {}
void McpControlDock::UpdateFont() {}

} // namespace dock
} // namespace pv
