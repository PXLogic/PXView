// mcp_agent_config.cpp — One-click MCP configuration for local AI clients.
//
// Pure QtCore: file editing only, no process spawning and no widget
// dependency, so the headless build keeps linking.
//
// Licensed under GPL v2 or (at your option) any later version.

#include "pv/mcp/mcp_agent_config.h"

#include <QByteArray>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonParseError>
#include <QJsonValue>
#include <QMap>
#include <QRegularExpression>
#include <QSaveFile>
#include <QSet>
#include <QStandardPaths>
#include <QStringList>

#include <functional>

namespace pv::mcp {
namespace {

QString endpoint_url_for(int port)
{
    return QStringLiteral("http://127.0.0.1:%1/mcp").arg(port);
}

// --- generic file helpers --------------------------------------------------

bool read_file(const QString &path, QByteArray *out, QString *error)
{
    QFile file(path);
    if (!file.exists()) {
        out->clear();
        return true;
    }
    if (!file.open(QIODevice::ReadOnly)) {
        *error = file.errorString();
        return false;
    }
    *out = file.readAll();
    return true;
}

bool write_file(const QString &path, const QByteArray &data, QString *error)
{
    const QFileInfo info(path);
    if (!QDir().mkpath(info.absolutePath())) {
        *error = QStringLiteral("cannot create directory %1").arg(info.absolutePath());
        return false;
    }
    QSaveFile file(path);
    if (!file.open(QIODevice::WriteOnly)) {
        *error = file.errorString();
        return false;
    }
    if (file.write(data) != data.size()) {
        *error = file.errorString();
        file.cancelWriting();
        return false;
    }
    if (!file.commit()) {
        *error = file.errorString();
        return false;
    }
    return true;
}

// QJsonDocument only accepts strict JSON, while OpenCode's opencode.jsonc is
// JSONC. Strip // and /* */ comments plus trailing commas outside strings so
// the file can be parsed and rewritten without silently failing.
QByteArray strip_jsonc(const QByteArray &in)
{
    QByteArray no_comments;
    no_comments.reserve(in.size());
    const qsizetype n = in.size();
    bool in_string = false;
    bool escaped = false;

    for (qsizetype i = 0; i < n; ++i) {
        const char c = in.at(i);
        if (in_string) {
            no_comments.append(c);
            if (escaped)
                escaped = false;
            else if (c == '\\')
                escaped = true;
            else if (c == '"')
                in_string = false;
            continue;
        }
        if (c == '"') {
            in_string = true;
            no_comments.append(c);
            continue;
        }
        if (c == '/' && i + 1 < n && in.at(i + 1) == '/') {
            qsizetype j = i + 2;
            while (j < n && in.at(j) != '\n')
                ++j;
            i = (j < n) ? j - 1 : n; // leave the '\n' to be copied next round
            continue;
        }
        if (c == '/' && i + 1 < n && in.at(i + 1) == '*') {
            qsizetype j = i + 2;
            bool closed = false;
            while (j + 1 < n) {
                if (in.at(j) == '*' && in.at(j + 1) == '/') {
                    closed = true;
                    break;
                }
                if (in.at(j) == '\n')
                    no_comments.append('\n');
                ++j;
            }
            i = closed ? j + 1 : n;
            continue;
        }
        no_comments.append(c);
    }

    QByteArray cleaned;
    cleaned.reserve(no_comments.size());
    const qsizetype m = no_comments.size();
    in_string = false;
    escaped = false;
    for (qsizetype i = 0; i < m; ++i) {
        const char c = no_comments.at(i);
        if (in_string) {
            cleaned.append(c);
            if (escaped)
                escaped = false;
            else if (c == '\\')
                escaped = true;
            else if (c == '"')
                in_string = false;
            continue;
        }
        if (c == '"') {
            in_string = true;
            cleaned.append(c);
            continue;
        }
        if (c == ',') {
            qsizetype j = i + 1;
            while (j < m && (no_comments.at(j) == ' ' || no_comments.at(j) == '\t'
                             || no_comments.at(j) == '\n' || no_comments.at(j) == '\r'))
                ++j;
            if (j < m && (no_comments.at(j) == '}' || no_comments.at(j) == ']'))
                continue; // trailing comma before } or ]
        }
        cleaned.append(c);
    }
    return cleaned;
}

enum class JsonFlavor { Strict, Jsonc };

bool read_json_object(const QString &path, JsonFlavor flavor, QJsonObject *obj,
                      bool *exists, QString *error)
{
    *exists = QFileInfo::exists(path);
    *obj = QJsonObject();
    QByteArray raw;
    if (!read_file(path, &raw, error))
        return false;
    if (raw.trimmed().isEmpty())
        return true;
    if (flavor == JsonFlavor::Jsonc)
        raw = strip_jsonc(raw);
    QJsonParseError parse_error{};
    const QJsonDocument doc = QJsonDocument::fromJson(raw, &parse_error);
    if (parse_error.error != QJsonParseError::NoError) {
        *error = parse_error.errorString();
        return false;
    }
    if (!doc.isObject()) {
        *error = QStringLiteral("root is not a JSON object");
        return false;
    }
    *obj = doc.object();
    return true;
}

bool read_json_quiet(const QString &path, JsonFlavor flavor, QJsonObject *obj)
{
    bool exists = false;
    QString ignored;
    return read_json_object(path, flavor, obj, &exists, &ignored);
}

bool is_pxview_http_entry(const QJsonObject &entry, const QString &url)
{
    if (entry.value(QStringLiteral("url")).toString() != url)
        return false;
    const QString type = entry.value(QStringLiteral("type")).toString();
    return type.isEmpty() || type == QLatin1String("http")
        || type == QLatin1String("streamable-http");
}

// --- JSON remove / presence helpers (for reverting the one-click config) ---

// True when the container object ("mcpServers" / "mcp") holds a "pxview" key.
bool json_pxview_has_entry(const QString &path, JsonFlavor flavor,
                           const QString &container_key)
{
    QJsonObject root;
    if (!read_json_quiet(path, flavor, &root))
        return false;
    const QJsonValue container = root.value(container_key);
    return container.isObject() && container.toObject().contains(QStringLiteral("pxview"));
}

// Removes container.pxview, dropping the container key itself when empty.
bool remove_json_pxview(const QString &path, JsonFlavor flavor,
                        const QString &container_key, bool *changed, QString *error)
{
    QJsonObject root;
    bool exists = false;
    if (!read_json_object(path, flavor, &root, &exists, error))
        return false;
    if (!exists) {
        *changed = false;
        return true;
    }
    const QJsonValue container_val = root.value(container_key);
    if (!container_val.isObject()) {
        *changed = false; // nothing of ours to remove
        return true;
    }
    QJsonObject container = container_val.toObject();
    if (!container.contains(QStringLiteral("pxview"))) {
        *changed = false;
        return true;
    }
    container.remove(QStringLiteral("pxview"));
    if (container.isEmpty())
        root.remove(container_key);
    else
        root.insert(container_key, container);
    if (!write_file(path, QJsonDocument(root).toJson(QJsonDocument::Indented), error))
        return false;
    *changed = true;
    return true;
}

// --- TOML helpers (Codex config.toml) -------------------------------------

// Returns the trimmed content inside "[...]" for a table header line, or an
// empty string for anything else.
QString table_inner(const QString &line)
{
    const QString t = line.trimmed();
    if (!t.startsWith(QLatin1Char('[')) || t.startsWith(QLatin1String("[[")))
        return QString();
    const qsizetype close = t.indexOf(QLatin1Char(']'));
    if (close < 0)
        return QString();
    const QString rest = t.mid(close + 1).trimmed();
    if (!rest.isEmpty() && !rest.startsWith(QLatin1Char('#')))
        return QString();
    return t.mid(1, close - 1).trimmed();
}

bool is_table_header_line(const QString &line)
{
    const QString t = line.trimmed();
    return t.startsWith(QLatin1Char('[')) && !t.startsWith(QLatin1String("[["))
        && t.contains(QLatin1Char(']'));
}

bool is_pxview_table(const QString &inner)
{
    QString s = inner;
    s.remove(QLatin1Char(' '));
    s.remove(QLatin1Char('\t'));
    return s == QLatin1String("mcp_servers.pxview")
        || s == QLatin1String("mcp_servers.\"pxview\"")
        || s == QLatin1String("mcp_servers.'pxview'");
}

// Matches [mcp_servers.pxview] and its sub-tables (e.g. .env, .oauth).
bool is_pxview_table_or_sub(const QString &inner)
{
    QString s = inner;
    s.remove(QLatin1Char(' '));
    s.remove(QLatin1Char('\t'));
    const QStringList bases = {QStringLiteral("mcp_servers.pxview"),
                               QStringLiteral("mcp_servers.\"pxview\""),
                               QStringLiteral("mcp_servers.'pxview'")};
    for (const QString &base : bases) {
        if (s == base || s.startsWith(base + QLatin1Char('.')))
            return true;
    }
    return false;
}

// Recognises `url = "..."` inside a TOML table body and extracts the value.
bool line_sets_url(const QString &line, QString *value_out)
{
    const QString t = line.trimmed();
    if (t.isEmpty() || t.startsWith(QLatin1Char('#')))
        return false;
    const qsizetype eq = t.indexOf(QLatin1Char('='));
    if (eq <= 0 || t.left(eq).trimmed() != QLatin1String("url"))
        return false;
    QString v = t.mid(eq + 1).trimmed();
    if (v.startsWith(QLatin1Char('"'))) {
        const qsizetype endq = v.indexOf(QLatin1Char('"'), 1);
        v = endq > 0 ? v.mid(1, endq - 1) : v.mid(1);
    } else if (v.startsWith(QLatin1Char('\''))) {
        const qsizetype endq = v.indexOf(QLatin1Char('\''), 1);
        v = endq > 0 ? v.mid(1, endq - 1) : v.mid(1);
    } else {
        const qsizetype hash = v.indexOf(QLatin1Char('#'));
        if (hash >= 0)
            v = v.left(hash).trimmed();
    }
    if (value_out)
        *value_out = v;
    return true;
}

// Parses `key = value` for a simple bare-key assignment line.
bool toml_assignment(const QString &line, QString *key_out)
{
    const QString t = line.trimmed();
    if (t.isEmpty() || t.startsWith(QLatin1Char('#')))
        return false;
    const qsizetype eq = t.indexOf(QLatin1Char('='));
    if (eq <= 0)
        return false;
    const QString key = t.left(eq).trimmed();
    if (key.isEmpty())
        return false;
    for (const QChar c : key) {
        if (!(c.isLetterOrNumber() || c == QLatin1Char('_') || c == QLatin1Char('-')))
            return false;
    }
    if (key_out)
        *key_out = key;
    return true;
}

// True when `enabled` is explicitly set to false in a table body.
bool toml_block_disabled(const QStringList &lines)
{
    for (const QString &l : lines) {
        QString key;
        if (!toml_assignment(l, &key) || key != QLatin1String("enabled"))
            continue;
        const qsizetype eq = l.indexOf(QLatin1Char('='));
        QString val = l.mid(eq + 1).trimmed();
        const qsizetype hash = val.indexOf(QLatin1Char('#'));
        if (hash >= 0)
            val = val.left(hash).trimmed();
        if (val == QLatin1String("false"))
            return true;
    }
    return false;
}

bool toml_configured(const QString &path, int port, bool require_enabled)
{
    QByteArray raw;
    QString ignored;
    if (!read_file(path, &raw, &ignored))
        return false;
    const QString url = endpoint_url_for(port);
    const QStringList lines = QString::fromUtf8(raw).split(QLatin1Char('\n'));
    for (qsizetype i = 0; i < lines.size(); ++i) {
        const QString inner = table_inner(lines.at(i));
        if (inner.isEmpty() || !is_pxview_table(inner))
            continue;
        qsizetype end = i + 1;
        while (end < lines.size() && !is_table_header_line(lines.at(end)))
            ++end;
        const QStringList body = lines.mid(i + 1, end - i - 1);
        bool url_ok = false;
        for (const QString &l : body) {
            QString value;
            if (line_sets_url(l, &value)) {
                url_ok = (value == url);
                break;
            }
        }
        if (require_enabled && toml_block_disabled(body))
            return false;
        return url_ok;
    }
    return false;
}

bool apply_toml_config(const QString &path, int port, const QStringList &extra_lines,
                       bool *changed, QString *error)
{
    QByteArray raw;
    if (!read_file(path, &raw, error))
        return false;

    const QString url = endpoint_url_for(port);
    const bool crlf = raw.contains("\r\n");
    QString text = QString::fromUtf8(raw);
    if (crlf)
        text.replace(QLatin1String("\r\n"), QLatin1String("\n"));

    QStringList lines = text.split(QLatin1Char('\n'));
    bool had_trailing_newline = false;
    if (!lines.isEmpty() && lines.last().isEmpty()) {
        lines.removeLast();
        had_trailing_newline = true;
    }

    qsizetype header = -1;
    for (qsizetype i = 0; i < lines.size(); ++i) {
        const QString inner = table_inner(lines.at(i));
        if (!inner.isEmpty() && is_pxview_table(inner)) {
            header = i;
            break;
        }
    }

    QStringList fresh_block = {QStringLiteral("[mcp_servers.pxview]")};
    fresh_block.append(QStringLiteral("url = \"%1\"").arg(url));
    fresh_block.append(extra_lines);

    if (header < 0) {
        if (!lines.isEmpty() && !lines.last().trimmed().isEmpty())
            lines.append(QString());
        lines.append(fresh_block);
        *changed = true;
    } else {
        qsizetype end = lines.size();
        for (qsizetype i = header + 1; i < lines.size(); ++i) {
            if (is_table_header_line(lines.at(i))) {
                end = i;
                break;
            }
        }
        const QStringList body = lines.mid(header + 1, end - header - 1);

        // Managed keys (url + extra_lines) get canonical values; unrelated
        // user keys in the same table are preserved.
        QMap<QString, QString> managed;
        managed.insert(QStringLiteral("url"), QStringLiteral("url = \"%1\"").arg(url));
        for (const QString &l : extra_lines) {
            QString key;
            if (toml_assignment(l, &key))
                managed.insert(key, l);
        }

        QStringList new_body;
        bool has_command = false;
        for (const QString &l : body) {
            QString key;
            if (toml_assignment(l, &key) && key == QLatin1String("command")) {
                has_command = true;
                break;
            }
        }
        if (has_command) {
            // Existing table is a stdio entry — replace its body with HTTP config.
            new_body = fresh_block.mid(1);
        } else {
            QSet<QString> seen;
            for (const QString &l : body) {
                QString key;
                if (toml_assignment(l, &key) && managed.contains(key)) {
                    if (seen.contains(key))
                        continue; // drop duplicate managed lines
                    seen.insert(key);
                    new_body.append(managed.value(key));
                } else {
                    new_body.append(l);
                }
            }
            for (auto it = managed.begin(); it != managed.end(); ++it) {
                if (!seen.contains(it.key()))
                    new_body.append(it.value());
            }
        }

        if (new_body == body) {
            *changed = false;
            return true; // already matching — leave file untouched
        }
        if (end < lines.size() && !new_body.isEmpty() && !new_body.last().trimmed().isEmpty())
            new_body.append(QString()); // keep a blank line before the next table
        lines = lines.mid(0, header + 1) + new_body + lines.mid(end);
        *changed = true;
    }

    QString out = lines.join(QLatin1Char('\n'));
    if (had_trailing_newline || header < 0)
        out += QLatin1Char('\n');
    const QByteArray data = crlf
        ? QByteArray(out.replace(QLatin1String("\n"), QLatin1String("\r\n")).toUtf8())
        : out.toUtf8();
    return write_file(path, data, error);
}

// True when a [mcp_servers.pxview] (or sub-table) section exists.
bool toml_has_pxview(const QString &path)
{
    QByteArray raw;
    QString ignored;
    if (!read_file(path, &raw, &ignored))
        return false;
    if (raw.trimmed().isEmpty())
        return false;
    const QStringList lines = QString::fromUtf8(raw).split(QLatin1Char('\n'));
    for (const QString &line : lines) {
        const QString inner = table_inner(line);
        if (!inner.isEmpty() && is_pxview_table_or_sub(inner))
            return true;
    }
    return false;
}

// Removes every [mcp_servers.pxview] / [mcp_servers.pxview.*] section,
// leaving all other tables and top-level keys untouched.
bool remove_toml_pxview(const QString &path, bool *changed, QString *error)
{
    QByteArray raw;
    if (!read_file(path, &raw, error))
        return false;
    if (raw.trimmed().isEmpty()) {
        *changed = false;
        return true;
    }
    const bool crlf = raw.contains("\r\n");
    QString text = QString::fromUtf8(raw);
    if (crlf)
        text.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    QStringList lines = text.split(QLatin1Char('\n'));
    if (!lines.isEmpty() && lines.last().isEmpty())
        lines.removeLast();

    bool any_removed = false;
    QStringList kept;
    for (qsizetype i = 0; i < lines.size();) {
        const QString inner = table_inner(lines.at(i));
        if (!inner.isEmpty() && is_pxview_table_or_sub(inner)) {
            qsizetype j = i + 1;
            while (j < lines.size() && !is_table_header_line(lines.at(j)))
                ++j;
            any_removed = true;
            i = j;
            continue;
        }
        kept.append(lines.at(i));
        ++i;
    }
    if (!any_removed) {
        *changed = false;
        return true;
    }

    // Tidy: collapse blank-line runs left behind by the removal.
    QStringList tidy;
    for (const QString &l : kept) {
        if (l.trimmed().isEmpty() && (tidy.isEmpty() || tidy.last().trimmed().isEmpty()))
            continue;
        tidy.append(l);
    }
    while (!tidy.isEmpty() && tidy.last().trimmed().isEmpty())
        tidy.removeLast();

    QString out = tidy.join(QLatin1Char('\n'));
    if (!out.isEmpty())
        out += QLatin1Char('\n');
    if (crlf)
        out.replace(QLatin1String("\n"), QLatin1String("\r\n"));
    if (!write_file(path, out.toUtf8(), error))
        return false;
    *changed = true;
    return true;
}

// --- Claude Code (~/.claude.json) ------------------------------------------

QString claude_config_path()
{
    const QString env = qEnvironmentVariable("CLAUDE_CONFIG_DIR").trimmed();
    const QDir dir(env.isEmpty() ? QDir::homePath() : env);
    return dir.filePath(QStringLiteral(".claude.json"));
}

bool claude_detected(const QString &path)
{
    const QString env = qEnvironmentVariable("CLAUDE_CONFIG_DIR").trimmed();
    return QFileInfo::exists(path)
        || (!env.isEmpty() && QDir(env).exists())
        || QDir(QDir::homePath()).exists(QStringLiteral(".claude"))
        || !QStandardPaths::findExecutable(QStringLiteral("claude")).isEmpty();
}

bool claude_configured(const QString &path, int port)
{
    QJsonObject root;
    if (!read_json_quiet(path, JsonFlavor::Strict, &root))
        return false;
    const QJsonValue servers = root.value(QStringLiteral("mcpServers"));
    return servers.isObject()
        && is_pxview_http_entry(servers.toObject().value(QStringLiteral("pxview")).toObject(),
                                endpoint_url_for(port));
}

bool apply_claude_config(const QString &path, int port, bool *changed, QString *error)
{
    QJsonObject root;
    bool exists = false;
    if (!read_json_object(path, JsonFlavor::Strict, &root, &exists, error))
        return false;

    const QJsonValue existing_servers = root.value(QStringLiteral("mcpServers"));
    QJsonObject servers;
    if (existing_servers.isObject()) {
        servers = existing_servers.toObject();
    } else if (!existing_servers.isUndefined() && !existing_servers.isNull()) {
        *error = QStringLiteral("mcpServers is not a JSON object");
        return false;
    }

    const QString url = endpoint_url_for(port);
    if (is_pxview_http_entry(servers.value(QStringLiteral("pxview")).toObject(), url)) {
        *changed = false;
        return true;
    }

    QJsonObject entry;
    entry.insert(QStringLiteral("type"), QStringLiteral("http"));
    entry.insert(QStringLiteral("url"), url);
    servers.insert(QStringLiteral("pxview"), entry);
    root.insert(QStringLiteral("mcpServers"), servers);

    if (!write_file(path, QJsonDocument(root).toJson(QJsonDocument::Indented), error))
        return false;
    *changed = true;
    return true;
}

// --- Codex (~/.codex/config.toml) ------------------------------------------

QString codex_home_dir()
{
    const QString env = qEnvironmentVariable("CODEX_HOME").trimmed();
    if (!env.isEmpty())
        return env;
    return QDir(QDir::homePath()).filePath(QStringLiteral(".codex"));
}

QString codex_config_path()
{
    return QDir(codex_home_dir()).filePath(QStringLiteral("config.toml"));
}

bool codex_detected(const QString &path)
{
    return QFileInfo::exists(path)
        || QDir(codex_home_dir()).exists()
        || !QStandardPaths::findExecutable(QStringLiteral("codex")).isEmpty();
}

// --- OpenCode (~/.config/opencode/opencode.json[c]) -------------------------

QString opencode_config_dir()
{
    QString base = qEnvironmentVariable("XDG_CONFIG_HOME").trimmed();
    if (base.isEmpty())
        base = QDir(QDir::homePath()).filePath(QStringLiteral(".config"));
    return QDir(base).filePath(QStringLiteral("opencode"));
}

QString opencode_config_path()
{
    const QDir dir(opencode_config_dir());
    const QString jsonc = dir.filePath(QStringLiteral("opencode.jsonc"));
    if (QFileInfo::exists(jsonc))
        return jsonc;
    const QString json = dir.filePath(QStringLiteral("opencode.json"));
    if (QFileInfo::exists(json))
        return json;
    return json; // neither exists — create opencode.json
}

bool opencode_detected(const QString &path)
{
    return QFileInfo::exists(path)
        || QDir(opencode_config_dir()).exists()
        || !QStandardPaths::findExecutable(QStringLiteral("opencode")).isEmpty();
}

bool opencode_entry_matches(const QJsonObject &entry, const QString &url)
{
    if (entry.value(QStringLiteral("type")).toString() != QLatin1String("remote"))
        return false;
    if (entry.value(QStringLiteral("url")).toString() != url)
        return false;
    const QJsonValue enabled = entry.value(QStringLiteral("enabled"));
    return enabled.isUndefined() || enabled.toBool(true);
}

bool opencode_configured(const QString &path, int port)
{
    QJsonObject root;
    if (!read_json_quiet(path, JsonFlavor::Jsonc, &root))
        return false;
    const QJsonValue mcp = root.value(QStringLiteral("mcp"));
    return mcp.isObject()
        && opencode_entry_matches(mcp.toObject().value(QStringLiteral("pxview")).toObject(),
                                  endpoint_url_for(port));
}

bool apply_opencode_config(const QString &path, int port, bool *changed, QString *error)
{
    QJsonObject root;
    bool exists = false;
    if (!read_json_object(path, JsonFlavor::Jsonc, &root, &exists, error))
        return false;

    const QJsonValue existing_mcp = root.value(QStringLiteral("mcp"));
    QJsonObject mcp;
    if (existing_mcp.isObject()) {
        mcp = existing_mcp.toObject();
    } else if (!existing_mcp.isUndefined() && !existing_mcp.isNull()) {
        *error = QStringLiteral("mcp is not a JSON object");
        return false;
    }

    const QString url = endpoint_url_for(port);
    if (opencode_entry_matches(mcp.value(QStringLiteral("pxview")).toObject(), url)) {
        *changed = false;
        return true;
    }

    QJsonObject entry;
    entry.insert(QStringLiteral("type"), QStringLiteral("remote"));
    entry.insert(QStringLiteral("url"), url);
    entry.insert(QStringLiteral("enabled"), true);
    mcp.insert(QStringLiteral("pxview"), entry);
    root.insert(QStringLiteral("mcp"), mcp);

    if (!write_file(path, QJsonDocument(root).toJson(QJsonDocument::Indented), error))
        return false;
    *changed = true;
    return true;
}

// --- Gemini CLI (~/.gemini/settings.json, httpUrl = Streamable HTTP) ---------

QString gemini_config_path()
{
    // Gemini CLI honours GEMINI_CLI_HOME as the parent of the ".gemini" folder.
    const QString env = qEnvironmentVariable("GEMINI_CLI_HOME").trimmed();
    const QDir base(env.isEmpty() ? QDir::homePath() : env);
    return base.filePath(QStringLiteral(".gemini/settings.json"));
}

bool gemini_detected(const QString &path)
{
    // Deliberately not using the ~/.gemini directory alone: other Google IDEs
    // (e.g. Antigravity) create it too. Require the settings file or CLI.
    return QFileInfo::exists(path)
        || !QStandardPaths::findExecutable(QStringLiteral("gemini")).isEmpty();
}

bool gemini_configured(const QString &path, int port)
{
    QJsonObject root;
    if (!read_json_quiet(path, JsonFlavor::Strict, &root))
        return false;
    const QJsonValue servers = root.value(QStringLiteral("mcpServers"));
    if (!servers.isObject())
        return false;
    const QJsonObject entry = servers.toObject().value(QStringLiteral("pxview")).toObject();
    return entry.value(QStringLiteral("httpUrl")).toString() == endpoint_url_for(port);
}

bool apply_gemini_config(const QString &path, int port, bool *changed, QString *error)
{
    QJsonObject root;
    bool exists = false;
    if (!read_json_object(path, JsonFlavor::Strict, &root, &exists, error))
        return false;

    const QJsonValue existing_servers = root.value(QStringLiteral("mcpServers"));
    QJsonObject servers;
    if (existing_servers.isObject()) {
        servers = existing_servers.toObject();
    } else if (!existing_servers.isUndefined() && !existing_servers.isNull()) {
        *error = QStringLiteral("mcpServers is not a JSON object");
        return false;
    }

    const QString url = endpoint_url_for(port);
    QJsonObject entry = servers.value(QStringLiteral("pxview")).toObject();
    if (entry.value(QStringLiteral("httpUrl")).toString() == url
        && !entry.contains(QStringLiteral("url"))
        && !entry.contains(QStringLiteral("command"))) {
        *changed = false;
        return true;
    }

    // Gemini CLI picks httpUrl (Streamable HTTP) over url (SSE) over command.
    // Drop stale url/command keys of an older pxview entry to keep it clean.
    QJsonObject clean;
    entry.remove(QStringLiteral("url"));
    entry.remove(QStringLiteral("command"));
    entry.remove(QStringLiteral("type"));
    clean = entry;
    clean.insert(QStringLiteral("httpUrl"), url);

    servers.insert(QStringLiteral("pxview"), clean);
    root.insert(QStringLiteral("mcpServers"), servers);

    if (!write_file(path, QJsonDocument(root).toJson(QJsonDocument::Indented), error))
        return false;
    *changed = true;
    return true;
}

// --- Cursor (~/.cursor/mcp.json, "url" = Streamable HTTP) --------------------

QString cursor_config_path()
{
    return QDir(QDir::homePath()).filePath(QStringLiteral(".cursor/mcp.json"));
}

bool cursor_detected(const QString &path)
{
    return QFileInfo::exists(path)
        || QDir(QDir::homePath()).exists(QStringLiteral(".cursor"))
        || !QStandardPaths::findExecutable(QStringLiteral("cursor")).isEmpty();
}

bool cursor_configured(const QString &path, int port)
{
    QJsonObject root;
    if (!read_json_quiet(path, JsonFlavor::Strict, &root))
        return false;
    const QJsonValue servers = root.value(QStringLiteral("mcpServers"));
    if (!servers.isObject())
        return false;
    const QJsonObject entry = servers.toObject().value(QStringLiteral("pxview")).toObject();
    return entry.value(QStringLiteral("url")).toString() == endpoint_url_for(port)
        && !entry.contains(QStringLiteral("command"));
}

bool apply_cursor_config(const QString &path, int port, bool *changed, QString *error)
{
    QJsonObject root;
    bool exists = false;
    if (!read_json_object(path, JsonFlavor::Strict, &root, &exists, error))
        return false;

    const QJsonValue existing_servers = root.value(QStringLiteral("mcpServers"));
    QJsonObject servers;
    if (existing_servers.isObject()) {
        servers = existing_servers.toObject();
    } else if (!existing_servers.isUndefined() && !existing_servers.isNull()) {
        *error = QStringLiteral("mcpServers is not a JSON object");
        return false;
    }

    const QString url = endpoint_url_for(port);
    QJsonObject entry = servers.value(QStringLiteral("pxview")).toObject();
    if (entry.value(QStringLiteral("url")).toString() == url
        && !entry.contains(QStringLiteral("command"))) {
        *changed = false;
        return true;
    }

    entry.remove(QStringLiteral("command"));
    entry.remove(QStringLiteral("args"));
    entry.insert(QStringLiteral("url"), url);
    servers.insert(QStringLiteral("pxview"), entry);
    root.insert(QStringLiteral("mcpServers"), servers);

    if (!write_file(path, QJsonDocument(root).toJson(QJsonDocument::Indented), error))
        return false;
    *changed = true;
    return true;
}

// --- DeepSeek Harness (DSH) — ~/.dsh/profiles/*/cordis.patch.yml ------------
//
// DSH reads its MCP client from the profile patch files:
//   ~/.dsh/profiles/web/cordis.patch.yml      (dsh web)
//   ~/.dsh/profiles/desktop/cordis.patch.yml  (DSH Desktop)
// The file is a YAML list of patch operations; PXView is one "insert" entry:
//
//   - insert:
//       - id: mcp-pxview
//         name: '@deepseek-ai/dsh-mcp-client'
//         config:
//           serverName: pxview
//           transport: streamable-http
//           url: http://127.0.0.1:10110/mcp
//
// An empty list ("[]") is replaced; otherwise the entry is merged in place.

QString dsh_home_dir()
{
    const QString env = qEnvironmentVariable("DSH_HOME").trimmed();
    if (!env.isEmpty())
        return env;
    return QDir(QDir::homePath()).filePath(QStringLiteral(".dsh"));
}

// Files to write: every existing profile patch file; else every profile that
// has a directory; else the default web profile (created on demand).
QStringList dsh_target_paths()
{
    const QDir profiles(QDir(dsh_home_dir()).filePath(QStringLiteral("profiles")));
    const QStringList names = {QStringLiteral("web"), QStringLiteral("desktop")};
    QStringList existing;
    QStringList with_dir;
    for (const QString &name : names) {
        const QString dir = profiles.filePath(name);
        const QString file = QDir(dir).filePath(QStringLiteral("cordis.patch.yml"));
        if (QFileInfo::exists(file))
            existing.append(file);
        if (QDir(dir).exists())
            with_dir.append(file);
    }
    if (!existing.isEmpty())
        return existing;
    if (!with_dir.isEmpty())
        return with_dir;
    return {QDir(profiles.filePath(QStringLiteral("web")))
                .filePath(QStringLiteral("cordis.patch.yml"))};
}

bool dsh_detected()
{
    return QDir(dsh_home_dir()).exists()
        || QFileInfo::exists(QDir(dsh_home_dir()).filePath(QStringLiteral("profiles")))
        || !QStandardPaths::findExecutable(QStringLiteral("dsh")).isEmpty();
}

QString dsh_entry_block(const QString &url)
{
    return QStringLiteral(
        "- insert:\n"
        "    - id: mcp-pxview\n"
        "      name: '@deepseek-ai/dsh-mcp-client'\n"
        "      config:\n"
        "        serverName: pxview\n"
        "        transport: streamable-http\n"
        "        url: %1\n").arg(url);
}

// Location of the "mcp-pxview" entry inside a cordis.patch.yml text.
struct DshEntry {
    bool found = false;
    qsizetype start = 0; // first line of the top-level "- ..." list item
    qsizetype end = 0;   // one past its last line
    QString url;         // value of its `url:` key (empty when absent)
};

DshEntry dsh_locate(const QString &text)
{
    DshEntry entry;
    const QStringList lines = text.split(QLatin1Char('\n'));
    qsizetype id_line = -1;
    for (qsizetype i = 0; i < lines.size(); ++i) {
        if (lines.at(i).contains(QLatin1String("mcp-pxview"))) {
            id_line = i;
            break;
        }
    }
    if (id_line < 0)
        return entry;

    const auto is_top_item = [](const QString &l) {
        return l.startsWith(QLatin1String("- ")) || l == QLatin1String("-");
    };
    entry.found = true;
    entry.start = 0;
    for (qsizetype i = id_line; i >= 0; --i) {
        if (is_top_item(lines.at(i))) {
            entry.start = i;
            break;
        }
    }
    entry.end = lines.size();
    for (qsizetype i = id_line + 1; i < lines.size(); ++i) {
        if (is_top_item(lines.at(i))) {
            entry.end = i;
            break;
        }
    }

    static const QRegularExpression re(QStringLiteral(
        R"RE(url\s*:\s*(?:"([^"]*)"|'([^']*)'|([^\s,}\]#]+)))RE"));
    const QString item = lines.mid(entry.start, entry.end - entry.start).join(QLatin1Char('\n'));
    const QRegularExpressionMatch match = re.match(item);
    if (match.hasMatch()) {
        if (!match.captured(1).isEmpty())
            entry.url = match.captured(1);
        else if (!match.captured(2).isEmpty())
            entry.url = match.captured(2);
        else
            entry.url = match.captured(3);
    }
    return entry;
}

bool dsh_file_configured(const QString &path, int port)
{
    QByteArray raw;
    QString ignored;
    if (!read_file(path, &raw, &ignored))
        return false;
    if (raw.trimmed().isEmpty())
        return false;
    const DshEntry entry = dsh_locate(QString::fromUtf8(raw));
    return entry.found && entry.url == endpoint_url_for(port);
}

bool apply_dsh_file(const QString &path, int port, bool *changed, QString *error)
{
    QByteArray raw;
    if (!read_file(path, &raw, error))
        return false;

    const QString url = endpoint_url_for(port);
    const QString text = QString::fromUtf8(raw);
    const bool crlf = text.contains(QLatin1String("\r\n"));
    const DshEntry entry = dsh_locate(text);

    QString out;
    if (entry.found) {
        QStringList lines = text.split(QLatin1Char('\n'));
        bool touched = false;
        const auto set_key = [&](const QString &key, const QString &value) {
            const QRegularExpression re(QStringLiteral(
                R"RE(\b%1\s*:\s*(?:"([^"]*)"|'([^']*)'|([^\s,}\]#]+)))RE").arg(key));
            for (qsizetype i = entry.start; i < entry.end && i < lines.size(); ++i) {
                const QRegularExpressionMatch m = re.match(lines.at(i));
                if (!m.hasMatch())
                    continue;
                const int group = !m.captured(1).isEmpty() ? 1
                                : (!m.captured(2).isEmpty() ? 2 : 3);
                if (m.captured(group) == value)
                    return;
                lines[i].replace(m.capturedStart(group), m.capturedLength(group), value);
                touched = true;
                return;
            }
        };
        set_key(QStringLiteral("serverName"), QStringLiteral("pxview"));
        set_key(QStringLiteral("transport"), QStringLiteral("streamable-http"));
        set_key(QStringLiteral("url"), url);
        if (!touched) {
            *changed = false;
            return true;
        }
        out = lines.join(QLatin1Char('\n'));
        const DshEntry after = dsh_locate(out);
        if (!after.found || after.url != url) {
            *error = QStringLiteral("existing mcp-pxview entry has no url field");
            return false;
        }
    } else {
        // No existing entry — merge a new insert block.
        QString code;
        const QStringList lines = text.split(QLatin1Char('\n'));
        for (const QString &l : lines) {
            const QString t = l.trimmed();
            if (!t.isEmpty() && !t.startsWith(QLatin1Char('#')))
                code += t;
        }
        if (code.isEmpty() || code == QLatin1String("[]")) {
            // Replace the empty-list document but keep its comment header
            // (DSH ships a "# Your patch layer ..." preamble in these files).
            QString comments;
            for (const QString &l : lines) {
                if (l.trimmed().startsWith(QLatin1Char('#')))
                    comments += l + QLatin1Char('\n');
            }
            out = comments + dsh_entry_block(url);
        } else {
            if (code.startsWith(QLatin1Char('[')) || code.startsWith(QLatin1Char('{'))) {
                *error = QStringLiteral("flow-style YAML file cannot be merged automatically");
                return false;
            }
            out = text;
            if (!out.isEmpty() && !out.endsWith(QLatin1Char('\n')))
                out += QLatin1Char('\n');
            out += dsh_entry_block(url);
        }
    }

    if (crlf)
        out.replace(QLatin1String("\r\n"), QLatin1String("\n"));
    if (crlf)
        out.replace(QLatin1String("\n"), QLatin1String("\r\n"));
    if (!write_file(path, out.toUtf8(), error))
        return false;
    *changed = true;
    return true;
}

bool dsh_file_has_entry(const QString &path)
{
    QByteArray raw;
    QString ignored;
    if (!read_file(path, &raw, &ignored))
        return false;
    if (raw.trimmed().isEmpty())
        return false;
    return dsh_locate(QString::fromUtf8(raw)).found;
}

// Removes the "mcp-pxview" list item, restoring an empty-list document
// (comments kept) when nothing else remains.
bool remove_dsh_file(const QString &path, bool *changed, QString *error)
{
    QByteArray raw;
    if (!read_file(path, &raw, error))
        return false;
    if (raw.trimmed().isEmpty()) {
        *changed = false;
        return true;
    }
    const QString text = QString::fromUtf8(raw);
    const DshEntry entry = dsh_locate(text);
    if (!entry.found) {
        *changed = false;
        return true;
    }
    const bool crlf = text.contains(QLatin1String("\r\n"));
    QStringList lines = text.split(QLatin1Char('\n'));
    if (!lines.isEmpty() && lines.last().isEmpty())
        lines.removeLast();
    // entry indexes were computed on the un-trimmed split: clamp to size.
    const qsizetype line_count = lines.size();
    if (entry.start < line_count) {
        const qsizetype end = qMin(entry.end, line_count);
        lines.remove(entry.start, end - entry.start);
    }
    while (!lines.isEmpty() && lines.last().trimmed().isEmpty())
        lines.removeLast();

    bool has_code = false;
    for (const QString &l : lines) {
        const QString t = l.trimmed();
        if (!t.isEmpty() && !t.startsWith(QLatin1Char('#'))) {
            has_code = true;
            break;
        }
    }
    QString out;
    if (has_code) {
        out = lines.join(QLatin1Char('\n'));
        if (!out.endsWith(QLatin1Char('\n')))
            out += QLatin1Char('\n');
    } else {
        QStringList comments;
        for (const QString &l : lines) {
            if (l.trimmed().startsWith(QLatin1Char('#')))
                comments.append(l);
        }
        out = comments.isEmpty() ? QStringLiteral("[]\n")
                                 : comments.join(QLatin1Char('\n')) + QStringLiteral("\n[]\n");
    }
    if (crlf) {
        out.replace(QLatin1String("\r\n"), QLatin1String("\n"));
        out.replace(QLatin1String("\n"), QLatin1String("\r\n"));
    }
    if (!write_file(path, out.toUtf8(), error))
        return false;
    *changed = true;
    return true;
}

// --- agent table ------------------------------------------------------------

struct Agent {
    QString id;
    QString display_name;
    QString config_path;
    bool detected = false;
    std::function<bool(const QString &, int, bool *, QString *)> apply;
    std::function<bool(const QString &, int)> configured;
    std::function<bool(const QString &, bool *, QString *)> remove;
    std::function<bool(const QString &)> has_entry;
};

QList<Agent> build_agents()
{
    QList<Agent> agents;
    const auto json_remove_ms = [](const QString &p, bool *ch, QString *err) {
        return remove_json_pxview(p, JsonFlavor::Strict, QStringLiteral("mcpServers"), ch, err);
    };
    const auto json_has_ms = [](const QString &p) {
        return json_pxview_has_entry(p, JsonFlavor::Strict, QStringLiteral("mcpServers"));
    };

    {
        Agent a;
        a.id = QStringLiteral("claude");
        a.display_name = QStringLiteral("Claude Code");
        a.config_path = claude_config_path();
        a.detected = claude_detected(a.config_path);
        a.apply = &apply_claude_config;
        a.configured = &claude_configured;
        a.remove = json_remove_ms;
        a.has_entry = json_has_ms;
        agents.append(a);
    }
    {
        Agent a;
        a.id = QStringLiteral("codex");
        a.display_name = QStringLiteral("Codex");
        a.config_path = codex_config_path();
        a.detected = codex_detected(a.config_path);
        a.apply = [](const QString &p, int port, bool *ch, QString *err) {
            return apply_toml_config(p, port,
                {QStringLiteral("startup_timeout_sec = 20"),
                 QStringLiteral("tool_timeout_sec = 60")}, ch, err);
        };
        a.configured = [](const QString &p, int port) {
            return toml_configured(p, port, false);
        };
        a.remove = &remove_toml_pxview;
        a.has_entry = &toml_has_pxview;
        agents.append(a);
    }
    {
        Agent a;
        a.id = QStringLiteral("opencode");
        a.display_name = QStringLiteral("OpenCode");
        a.config_path = opencode_config_path();
        a.detected = opencode_detected(a.config_path);
        a.apply = &apply_opencode_config;
        a.configured = &opencode_configured;
        a.remove = [](const QString &p, bool *ch, QString *err) {
            return remove_json_pxview(p, JsonFlavor::Jsonc, QStringLiteral("mcp"), ch, err);
        };
        a.has_entry = [](const QString &p) {
            return json_pxview_has_entry(p, JsonFlavor::Jsonc, QStringLiteral("mcp"));
        };
        agents.append(a);
    }
    {
        Agent a;
        a.id = QStringLiteral("gemini");
        a.display_name = QStringLiteral("Gemini CLI");
        a.config_path = gemini_config_path();
        a.detected = gemini_detected(a.config_path);
        a.apply = &apply_gemini_config;
        a.configured = &gemini_configured;
        a.remove = json_remove_ms;
        a.has_entry = json_has_ms;
        agents.append(a);
    }
    {
        Agent a;
        a.id = QStringLiteral("grokbuild");
        a.display_name = QStringLiteral("Grok Build");
        a.config_path = QDir(QDir::homePath()).filePath(QStringLiteral(".grok/config.toml"));
        a.detected = QFileInfo::exists(a.config_path)
            || QDir(QDir::homePath()).exists(QStringLiteral(".grok"))
            || !QStandardPaths::findExecutable(QStringLiteral("grok")).isEmpty();
        a.apply = [](const QString &p, int port, bool *ch, QString *err) {
            return apply_toml_config(p, port, {QStringLiteral("enabled = true")}, ch, err);
        };
        a.configured = [](const QString &p, int port) {
            return toml_configured(p, port, true);
        };
        a.remove = &remove_toml_pxview;
        a.has_entry = &toml_has_pxview;
        agents.append(a);
    }
    {
        Agent a;
        a.id = QStringLiteral("cursor");
        a.display_name = QStringLiteral("Cursor");
        a.config_path = cursor_config_path();
        a.detected = cursor_detected(a.config_path);
        a.apply = &apply_cursor_config;
        a.configured = &cursor_configured;
        a.remove = json_remove_ms;
        a.has_entry = json_has_ms;
        agents.append(a);
    }
    {
        Agent a;
        a.id = QStringLiteral("dsh");
        a.display_name = QStringLiteral("DeepSeek Harness (DSH)");
        a.config_path = dsh_target_paths().join(QStringLiteral(", "));
        a.detected = dsh_detected();
        a.apply = [](const QString &, int port, bool *ch, QString *err) {
            bool any_changed = false;
            const QStringList files = dsh_target_paths();
            for (const QString &f : files) {
                bool file_changed = false;
                if (!apply_dsh_file(f, port, &file_changed, err))
                    return false;
                any_changed = any_changed || file_changed;
            }
            *ch = any_changed;
            return true;
        };
        a.configured = [](const QString &, int port) {
            const QStringList files = dsh_target_paths();
            bool checked = false;
            for (const QString &f : files) {
                if (!QFileInfo::exists(f))
                    continue;
                checked = true;
                if (!dsh_file_configured(f, port))
                    return false;
            }
            return checked;
        };
        a.remove = [](const QString &, bool *ch, QString *err) {
            bool any_changed = false;
            const QStringList files = dsh_target_paths();
            for (const QString &f : files) {
                bool file_changed = false;
                if (!remove_dsh_file(f, &file_changed, err))
                    return false;
                any_changed = any_changed || file_changed;
            }
            *ch = any_changed;
            return true;
        };
        a.has_entry = [](const QString &) {
            const QStringList files = dsh_target_paths();
            for (const QString &f : files) {
                if (QFileInfo::exists(f) && dsh_file_has_entry(f))
                    return true;
            }
            return false;
        };
        agents.append(a);
    }

    return agents;
}

} // namespace

QString McpAgentConfig::endpoint_url(int port)
{
    return endpoint_url_for(port);
}

QList<AgentStatus> McpAgentConfig::statuses(int port)
{
    QList<AgentStatus> out;
    const QList<Agent> agents = build_agents();
    for (const Agent &a : agents) {
        AgentStatus s;
        s.id = a.id;
        s.display_name = a.display_name;
        s.config_path = a.config_path;
        s.detected = a.detected;
        s.configured = a.configured ? a.configured(a.config_path, port) : false;
        s.has_entry = a.has_entry ? a.has_entry(a.config_path) : false;
        out.append(s);
    }
    return out;
}

AgentConfigResult McpAgentConfig::configure(const QString &agent_id, int port)
{
    AgentConfigResult r;
    r.id = agent_id;

    const QList<Agent> agents = build_agents();
    for (const Agent &a : agents) {
        if (a.id != agent_id)
            continue;
        r.display_name = a.display_name;
        r.config_path = a.config_path;
        r.detected = a.detected;
        bool changed = false;
        QString error;
        r.ok = a.apply(a.config_path, port, &changed, &error);
        r.changed = r.ok && changed;
        if (!r.ok)
            r.error = error;
        return r;
    }

    r.error = QStringLiteral("unknown agent");
    return r;
}

QList<AgentConfigResult> McpAgentConfig::configure_detected(int port)
{
    QList<AgentConfigResult> out;
    const QList<Agent> agents = build_agents();
    for (const Agent &a : agents) {
        if (!a.detected)
            continue;
        out.append(configure(a.id, port));
    }
    return out;
}

AgentConfigResult McpAgentConfig::revert(const QString &agent_id)
{
    AgentConfigResult r;
    r.id = agent_id;

    const QList<Agent> agents = build_agents();
    for (const Agent &a : agents) {
        if (a.id != agent_id)
            continue;
        r.display_name = a.display_name;
        r.config_path = a.config_path;
        r.detected = a.detected;
        bool changed = false;
        QString error;
        r.ok = a.remove ? a.remove(a.config_path, &changed, &error) : false;
        r.changed = r.ok && changed;
        if (!r.ok)
            r.error = a.remove ? error : QStringLiteral("agent does not support revert");
        return r;
    }

    r.error = QStringLiteral("unknown agent");
    return r;
}

QList<AgentConfigResult> McpAgentConfig::revert_all()
{
    QList<AgentConfigResult> out;
    const QList<Agent> agents = build_agents();
    for (const Agent &a : agents)
        out.append(revert(a.id));
    return out;
}

} // namespace pv::mcp
