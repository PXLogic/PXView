// mcp_agent_config.h — One-click "connect my AI tool to PXView" support.
//
// Part of the PXView MCP SDK.
//
// Writes a "pxview" MCP server entry (Streamable HTTP) into the config file
// of each supported local AI client, reusing the path/format every client
// itself uses:
//
//   Claude Code  ~/.claude.json                        mcpServers.pxview
//   Codex        ~/.codex/config.toml                  [mcp_servers.pxview]
//   OpenCode     ~/.config/opencode/opencode.json(c)   mcp.pxview
//   Gemini CLI   ~/.gemini/settings.json               mcpServers.pxview.httpUrl
//   Grok Build   ~/.grok/config.toml                   [mcp_servers.pxview]
//   Cursor       ~/.cursor/mcp.json                    mcpServers.pxview.url
//   DSH          ~/.dsh/profiles/{web,desktop}/cordis.patch.yml  (YAML insert)
//
// Licensed under GPL v2 or (at your option) any later version.

#pragma once

#include <QList>
#include <QString>

namespace pv::mcp {

struct AgentStatus {
    QString id;              // stable id: "claude", "codex", "opencode", ...
    QString display_name;    // "Claude Code"
    QString config_path;     // resolved config file that would be written
    bool detected = false;   // client appears to be installed on this machine
    bool configured = false; // pxview entry already points to this port
    bool has_entry = false;  // a pxview entry exists (any url) -> revertible
};

struct AgentConfigResult {
    QString id;
    QString display_name;
    QString config_path;
    bool detected = false;
    bool ok = false;
    bool changed = false;    // true when the config file was actually modified
    QString error;           // failure reason when ok == false
};

class McpAgentConfig
{
public:
    static QString endpoint_url(int port);
    static QList<AgentStatus> statuses(int port);
    static AgentConfigResult configure(const QString &agent_id, int port);
    static QList<AgentConfigResult> configure_detected(int port);

    // Undo the one-click configuration: remove the "pxview" entry written by
    // configure() from each agent's own config file, keeping everything else.
    static AgentConfigResult revert(const QString &agent_id);
    static QList<AgentConfigResult> revert_all();
};

} // namespace pv::mcp
