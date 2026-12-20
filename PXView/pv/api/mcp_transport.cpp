#include "pv/api/mcp_transport.h"

#include <nlohmann/json.hpp>

#include "pv/core/eventbus.h"
#include "pv/core/appcontrol.h"
#include "pv/config/appconfig.h"
#include "pv/core/ui_hooks.h"
#include "pv/session/sigsession.h"
#include "pv/base/perf.h"
#include "pv/interface/events.h"

#include <QBuffer>
#include <QCoreApplication>
#include <QDir>
#include <QFile>
#include <QFileInfo>
#include <QHttpHeaders>
#include <QHttpServer>
#include <QHttpServerRequest>
#include <QMimeDatabase>
#include <QPointer>
#include <QTcpServer>
#include <QTcpSocket>
#include <QTimer>
#include <QUrl>
#include <QUrlQuery>

#include <algorithm>
#include <limits>
#include <string>
#include <utility>

using json = nlohmann::json;

namespace {

using Method = QHttpServerRequest::Method;
using Status = QHttpServerResponder::StatusCode;
using Header = QHttpHeaders::WellKnownHeader;

class McpTcpListener final : public QTcpServer
{
protected:
    void incomingConnection(qintptr descriptor) override
    {
        auto* socket = new QTcpSocket(this);
        if (!socket->setSocketDescriptor(descriptor)) {
            delete socket;
            return;
        }

        // QHttpServer installs its reader when addPendingConnection emits
        // pendingConnectionAvailable. Replay readiness for already-buffered bytes.
        const QPointer<QTcpSocket> guard(socket);
        addPendingConnection(socket);
        if (guard && guard->bytesAvailable() > 0) {
            QTimer::singleShot(0, guard.data(), [guard]() {
                if (guard && guard->bytesAvailable() > 0)
                    emit guard->readyRead();
            });
        }
    }
};

QHttpHeaders cors_headers()
{
    QHttpHeaders headers;
    headers.append(Header::AccessControlAllowOrigin, "*");
    headers.append(Header::AccessControlAllowMethods, "POST, GET, OPTIONS");
    headers.append(Header::AccessControlAllowHeaders, "Content-Type");
    return headers;
}

void send_response(QHttpServerResponder& responder, Status status,
                   const QByteArray& body = {}, const QByteArray& mime_type = "application/json")
{
    auto headers = cors_headers();
    headers.append(Header::ContentType, mime_type);
    responder.write(body, headers, status);
}

bool valid_asset_path(const QString& relative)
{
    const auto segments = relative.split('/');
    return !relative.startsWith('/') && !relative.contains('\\') &&
           !relative.contains(':') && !relative.contains(QChar(u'\0')) &&
           !segments.contains(".") && !segments.contains("..");
}

bool is_within_root(const QString& relative)
{
    return !QDir::isAbsolutePath(relative) && relative != ".." && !relative.startsWith("../");
}

QByteArray asset_mime_type(const QFileInfo& info)
{
    const auto suffix = info.suffix().toLower();
    if (suffix == "html")
        return "text/html; charset=utf-8";
    if (suffix == "js" || suffix == "mjs")
        return "application/javascript; charset=utf-8";
    if (suffix == "css")
        return "text/css; charset=utf-8";
    if (suffix == "json")
        return "application/json; charset=utf-8";
    return QMimeDatabase().mimeTypeForFile(info, QMimeDatabase::MatchExtension).name().toLatin1();
}

void send_manual_status(QHttpServerResponder& responder, Status status, bool head_only,
                        const QByteArray& body, const QByteArray& location = {})
{
    QHttpHeaders headers;
    headers.append(Header::ContentType, "text/plain; charset=utf-8");
    headers.append(Header::CacheControl, "no-cache");
    headers.append("X-Content-Type-Options", "nosniff");
    if (!location.isEmpty())
        headers.append(Header::Location, location);

    if (head_only && !body.isEmpty()) {
        // Qt derives Content-Length from the device's full size. Start at EOF
        // so a HEAD response advertises the size without sending a body.
        auto* buffer = new QBuffer;
        buffer->setData(body);
        buffer->open(QIODevice::ReadOnly);
        buffer->seek(buffer->size());
        responder.write(buffer, headers, status);
    } else {
        responder.write(body, headers, status);
    }
}

QByteArray sse_message(const QByteArray& event, const QByteArray& data)
{
    return "event: " + event + "\ndata: " + data + "\n\n";
}

QByteArray capture_progress(double elapsed_seconds)
{
    const json progress = {{"status", "capturing"}, {"elapsed_seconds", elapsed_seconds}};
    return sse_message("progress", QByteArray::fromStdString(progress.dump()));
}

void set_wait_capture_timeout(pv::api::JsonRpcRequest& request)
{
    auto args = json::parse(request.mcp_tool_args, nullptr, false);
    if (!args.is_object() || args.contains("timeoutMs"))
        return;

    double seconds = 300.0;
    for (const auto* key : {"timeoutSeconds", "timeout_seconds"}) {
        const auto value = args.find(key);
        if (value != args.end() && value->is_number()) {
            seconds = value->get<double>();
            break;
        }
    }

    if (seconds > 0 && seconds < static_cast<double>(std::numeric_limits<uint64_t>::max()) / 1000.0) {
        args["timeoutMs"] = static_cast<uint64_t>(seconds * 1000.0);
        request.mcp_tool_args = args.dump();
    }
}

QByteArray capture_wait_response(const pv::api::JsonRpcResponse& response, int id)
{
    const auto& message = response.success ? response.result_json : response.error_json;
    const std::string text = message.empty()
        ? (response.success ? "Capture complete" : "Capture wait failed or timed out")
        : message;
    json result = {{"content", json::array({{{"type", "text"}, {"text", text}}})}};
    if (!response.success)
        result["isError"] = true;
    return QByteArray::fromStdString(json{{"jsonrpc", "2.0"}, {"id", id}, {"result", result}}.dump());
}

// Map ServiceEvent enum to a stable string identifier for JSON-RPC notifications.
const char* service_event_to_string(pv::api::ServiceEvent event)
{
    switch (event) {
    case pv::api::ServiceEvent::CaptureStateChanged:    return "CaptureStateChanged";
    case pv::api::ServiceEvent::DataUpdated:            return "DataUpdated";
    case pv::api::ServiceEvent::TriggerReceived:        return "TriggerReceived";
    case pv::api::ServiceEvent::FrameBegan:             return "FrameBegan";
    case pv::api::ServiceEvent::FrameEnded:             return "FrameEnded";
    case pv::api::ServiceEvent::CaptureProgress:        return "CaptureProgress";
    case pv::api::ServiceEvent::DeviceListUpdated:      return "DeviceListUpdated";
    case pv::api::ServiceEvent::DeviceModeChanged:      return "DeviceModeChanged";
    case pv::api::ServiceEvent::DeviceConfigChanged:    return "DeviceConfigChanged";
    case pv::api::ServiceEvent::DeviceDetached:         return "DeviceDetached";
    case pv::api::ServiceEvent::NewUsbDevice:           return "NewUsbDevice";
    case pv::api::ServiceEvent::GlitchFilterStarted:    return "GlitchFilterStarted";
    case pv::api::ServiceEvent::GlitchFilterProgress:   return "GlitchFilterProgress";
    case pv::api::ServiceEvent::GlitchFilterCompleted:  return "GlitchFilterCompleted";
    case pv::api::ServiceEvent::GlitchFilterCleared:    return "GlitchFilterCleared";
    case pv::api::ServiceEvent::SignalInvertStarted:    return "SignalInvertStarted";
    case pv::api::ServiceEvent::SignalInvertCompleted:  return "SignalInvertCompleted";
    case pv::api::ServiceEvent::SignalInvertCleared:    return "SignalInvertCleared";
    case pv::api::ServiceEvent::DecodeDone:             return "DecodeDone";
    case pv::api::ServiceEvent::DecoderAdded:           return "DecoderAdded";
    case pv::api::ServiceEvent::DecoderRemoved:         return "DecoderRemoved";
    case pv::api::ServiceEvent::DecodeProgress:         return "DecodeProgress";
    case pv::api::ServiceEvent::SampleConfigChanged:    return "SampleConfigChanged";
    case pv::api::ServiceEvent::ChannelConfigChanged:   return "ChannelConfigChanged";
    case pv::api::ServiceEvent::TriggerConfigChanged:   return "TriggerConfigChanged";
    case pv::api::ServiceEvent::SaveComplete:           return "SaveComplete";
    case pv::api::ServiceEvent::LoadComplete:           return "LoadComplete";
    case pv::api::ServiceEvent::ExportComplete:         return "ExportComplete";
    case pv::api::ServiceEvent::SignalsChanged:         return "SignalsChanged";
    case pv::api::ServiceEvent::ViewShowRegion:         return "ViewShowRegion";
    case pv::api::ServiceEvent::ViewZoomFit:            return "ViewZoomFit";
    case pv::api::ServiceEvent::ViewZoomIn:             return "ViewZoomIn";
    case pv::api::ServiceEvent::ViewZoomOut:            return "ViewZoomOut";
    case pv::api::ServiceEvent::ViewCursorAdded:        return "ViewCursorAdded";
    case pv::api::ServiceEvent::ViewCursorRemoved:      return "ViewCursorRemoved";
    case pv::api::ServiceEvent::ViewCursorsCleared:     return "ViewCursorsCleared";
    case pv::api::ServiceEvent::ErrorOccurred:          return "ErrorOccurred";
    }
    return "Unknown";
}

} // namespace

namespace pv::api {

McpTransport::McpTransport(IJsonRpcHandler* handler, int port)
    : QObject(nullptr), _handler(handler), _port(port)
{
}

void McpTransport::customEvent(QEvent* event)
{
    if (event->type() == pv::core::QtAsyncDispatcher::AsyncEvent::eventType()) {
        auto* e = static_cast<pv::core::QtAsyncDispatcher::AsyncEvent*>(event);
        // Acquire-load pairs with the release-store in the AsyncEvent
        // constructor (see AsyncEvent::ready) — silences the TSan false
        // positive on the worker -> IO thread handoff.
        e->ready.load(std::memory_order_acquire);
        if (e->fn)
            e->fn();
        return;
    }
    QObject::customEvent(event);
}

McpTransport::~McpTransport()
{
    // NOLINTNEXTLINE(clang-analyzer-optin.cplusplus.VirtualCall)
    // stop() is called here for cleanup. No derived class overrides it.
    stop();
}

bool McpTransport::start()
{
    if (is_running())
        return true;

    auto listener = std::make_unique<McpTcpListener>();
    if (!listener->listen(QHostAddress::LocalHost, static_cast<quint16>(_port)))
        return false;

    auto server = std::make_unique<QHttpServer>(this);
    const auto mcp_route = [this](const QHttpServerRequest& request, QHttpServerResponder&& responder) {
        handle_mcp_request(request, responder);
    };
    server->route("/mcp", Method::Post, this, mcp_route);
    server->route("/", Method::Post, this, mcp_route);
    server->setMissingHandler(this, &McpTransport::handle_other_request);
    if (!server->bind(listener.get()))
        return false;

    _worker_pool = std::make_unique<pv::core::ThreadPool>(2, "pxv-mcp");
    _progress_timer = new QTimer(server.get());
    _progress_timer->setInterval(500);
    connect(_progress_timer, &QTimer::timeout, this, &McpTransport::send_capture_progress);

    _listener = listener.release(); // Owned by QHttpServer after bind().
    _server = server.release();
    _running.store(true);
    return true;
}

void McpTransport::stop()
{
    if (!_server)
        return;

    _running.store(false);
    _listener->close();
    _progress_timer->stop();
    _worker_pool.reset();
    _pending_responses.clear();
    delete _server;
    _server = nullptr;
    _listener = nullptr;
    _progress_timer = nullptr;
}

bool McpTransport::is_running() const
{
    return _running.load();
}

void McpTransport::on_service_event(const ServiceEventData& data)
{
    // Only the I/O thread owns responders. Worker threads pass data through
    // post_to_self, which is also safe for non-Qt worker threads.
    post_to_self([this, data]() {
        if (_pending_responses.empty())
            return;

        json fields = json::object();
        for (const auto& [key, value] : data.params)
            fields[key] = value;
        const json notification = {
            {"jsonrpc", "2.0"}, {"method", "event"},
            {"params", {{"type", service_event_to_string(data.event)}, {"data", std::move(fields)}}}
        };
        const auto event = sse_message("event", QByteArray::fromStdString(notification.dump()));
        for (auto& [id, pending] : _pending_responses) {
            if (pending.elapsed.isValid() && !pending.responder.isResponseCanceled())
                pending.responder.writeChunk(event);
        }
    });
}

void McpTransport::handle_other_request(const QHttpServerRequest& request,
                                        QHttpServerResponder& responder)
{
    const auto url = request.url();
    auto path = url.path(QUrl::FullyDecoded);
    const auto method = request.method();

    if (path == "/manual" || path.startsWith("/manual/")) {
        if (method == Method::Get || method == Method::Head)
            serve_developer_manual(responder, path, method == Method::Head);
        else
            send_response(responder, Status::MethodNotAllowed, "Method Not Allowed", "text/plain");
        return;
    }

    if (path == "/perf/benchmark" && (method == Method::Get || method == Method::Post)) {
#ifdef PXV_PERF
        int duration_s = QUrlQuery(url).queryItemValue("duration").toInt();
        if (duration_s > 0)
            duration_s = std::clamp(duration_s, 1, 60);
        else
            duration_s = 0;

        if (auto* ctrl = ::AppControl::Instance()) {
            if (auto* session = ctrl->GetSession())
                session->broadcast_async<pv::interface::BenchmarkRequested>({duration_s * 1000});
        }

        const auto body = QString(R"({"status":"%1","duration_s":%2})")
                            .arg(duration_s > 0 ? "running" : "stopped").arg(duration_s);
        send_response(responder, Status::Ok, body.toUtf8());
#else
        send_response(responder, Status::NotFound,
                      R"({"error":"perf instrumentation not compiled in","hint":"rebuild with -DENABLE_PERF=ON"})");
#endif
        return;
    }

    if (method == Method::Get) {
        if (path == "/perf/metrics") {
#ifdef PXV_PERF
            const auto snapshot = pv::base::perf::take_snapshot(/*reset=*/false);
            send_response(responder, Status::Ok,
                          QByteArray::fromStdString(pv::base::perf::snapshot_to_json(snapshot)));
#else
            send_response(responder, Status::NotFound,
                          R"({"error":"perf instrumentation not compiled in"})");
#endif
            return;
        }

        if (path == "/ui/tree" || path == "/ui/tree.json") {
            send_response(responder, Status::Ok, pv::dump_ui_tree().toUtf8());
            return;
        }

        if (path == "/")
            path = "/index.html";
        else if (path == "/perf")
            path = "/perf.html";
        else if (path == "/inspector")
            path = "/inspector.html";

        const auto relative = path.mid(1);
        if (!path.startsWith('/') || !valid_asset_path(relative)) {
            send_response(responder, Status::Forbidden, "Forbidden", "text/plain");
            return;
        }

        const QDir root(QCoreApplication::applicationDirPath() + "/webui");
        const QFileInfo info(root.filePath(relative));
        const auto canonical = info.canonicalFilePath();
        if (canonical.isEmpty() || !info.isFile()) {
            send_response(responder, Status::NotFound, "Not Found", "text/plain");
            return;
        }
        if (!is_within_root(QDir(root.canonicalPath()).relativeFilePath(canonical))) {
            send_response(responder, Status::Forbidden, "Forbidden", "text/plain");
            return;
        }

        auto file = std::make_unique<QFile>(canonical);
        if (!file->open(QIODevice::ReadOnly)) {
            send_response(responder, Status::NotFound, "Not Found", "text/plain");
            return;
        }

        auto headers = cors_headers();
        headers.append(Header::ContentType, asset_mime_type(info));
        responder.write(file.release(), headers);
        return;
    }

    if (method == Method::Options) {
        send_response(responder, Status::Ok);
    } else if (method == Method::Post) {
        // Legacy MCP clients can be configured with a custom path.
        handle_mcp_request(request, responder);
    } else {
        send_response(responder, Status::MethodNotAllowed,
                      R"({"jsonrpc":"2.0","error":{"code":-32600,"message":"Method not allowed, use POST"},"id":null})");
    }
}

void McpTransport::handle_mcp_request(const QHttpServerRequest& request,
                                      QHttpServerResponder& responder)
{
    json j;
    try {
        j = json::parse(request.body().toStdString());
    } catch (const json::parse_error&) {
        send_response(responder, Status::BadRequest,
                      R"({"jsonrpc":"2.0","error":{"code":-32700,"message":"Parse error"},"id":null})");
        return;
    } catch (const std::exception&) {
        send_response(responder, Status::BadRequest,
                      R"({"jsonrpc":"2.0","error":{"code":-32600,"message":"Invalid Request"},"id":null})");
        return;
    }

    JsonRpcRequest req;
    req.is_mcp = true;
    req.has_id = j.contains("id");
    if (j.contains("method") && j["method"].is_string())
        req.method = j["method"].get<std::string>();
    if (req.has_id && j["id"].is_number_integer())
        req.id = j["id"].get<int>();

    if (!req.has_id && req.method.starts_with("notifications/")) {
        responder.write(cors_headers(), Status::NoContent);
        return;
    }

    if (req.method == "tools/call") {
        const auto params = j.find("params");
        if (params != j.end() && params->is_object()) {
            const auto& p = *params;
            if (p.contains("name") && p["name"].is_string())
                req.mcp_tool_name = p["name"].get<std::string>();
            req.mcp_tool_args = p.contains("arguments") && p["arguments"].is_object()
                ? p["arguments"].dump() : "{}";
        }
        req.params_json = req.mcp_tool_args;
    } else if (j.contains("params")) {
        req.params_json = j["params"].dump();
    }

    const auto id = ++_next_response_id;
    auto& pending = _pending_responses.try_emplace(id, std::move(responder), QElapsedTimer{}).first->second;
    const bool streaming = req.mcp_tool_name == "wait_capture";
    if (streaming) {
        set_wait_capture_timeout(req);
        auto headers = cors_headers();
        headers.append(Header::ContentType, "text/event-stream");
        headers.append(Header::CacheControl, "no-cache");
        pending.responder.writeBeginChunked(headers);
        pending.elapsed.start();
        pending.responder.writeChunk(capture_progress(0.0));
        if (!_progress_timer->isActive())
            _progress_timer->start();
    }

    // RPC may block while waiting for capture or for a main-thread command.
    // Only plain request/result data and the response ID cross the thread boundary.
    _worker_pool->submit([this, id, streaming, req = std::move(req)]() {
        const auto response = _handler->handle_request(req);
        auto body = streaming ? capture_wait_response(response, req.id)
                              : build_mcp_response_body(response, req);
        post_to_self([this, id, body = std::move(body)]() {
            finish_response(id, body);
        });
    });
}

void McpTransport::send_capture_progress()
{
    bool active = false;
    for (auto& [id, pending] : _pending_responses) {
        if (!pending.elapsed.isValid() || pending.responder.isResponseCanceled())
            continue;
        active = true;
        pending.responder.writeChunk(capture_progress(static_cast<double>(pending.elapsed.elapsed()) / 1000.0));
    }
    if (!active)
        _progress_timer->stop();
}

void McpTransport::finish_response(uint64_t id, const QByteArray& body)
{
    auto pending = _pending_responses.extract(id);
    if (pending.empty())
        return;

    auto& response = pending.mapped();
    if (response.responder.isResponseCanceled())
        return;
    if (response.elapsed.isValid())
        response.responder.writeEndChunked(sse_message("result", body));
    else
        send_response(response.responder, Status::Ok, body);
}

QByteArray McpTransport::build_mcp_response_body(const JsonRpcResponse& resp,
                                                   const JsonRpcRequest& req)
{
    json resp_json;
    resp_json["jsonrpc"] = "2.0";
    resp_json["id"] = req.id;

    if (resp.is_mcp_direct) {
        if (!resp.result_json.empty()) {
            resp_json["result"] = json::parse(resp.result_json);
        } else {
            resp_json["result"] = nullptr;
        }
    } else if (resp.is_mcp_error) {
        if (!resp.error_json.empty()) {
            resp_json["result"] = json::parse(resp.error_json);
        } else {
            resp_json["result"] = {
                {"content", json::array({{{"type", "text"}, {"text", "Internal error"}}})},
                {"isError", true}
            };
        }
    } else if (resp.success) {
        json content_item;
        content_item["type"] = "text";
        if (!resp.result_json.empty()) {
            content_item["text"] = resp.result_json;
        } else {
            content_item["text"] = "null";
        }
        resp_json["result"] = {
            {"content", json::array({content_item})}
        };
    } else {
        std::string error_text;
        if (!resp.error_json.empty()) {
            error_text = resp.error_json;
        } else {
            error_text = R"({"code":-32603,"message":"Internal error"})";
        }
        resp_json["result"] = {
            {"content", json::array({{{"type", "text"}, {"text", error_text}}})},
            {"isError", true}
        };
    }

    return QByteArray::fromStdString(resp_json.dump());
}

void McpTransport::serve_developer_manual(QHttpServerResponder& responder,
                                          const QString& path, bool head_only)
{
    if (path == "/manual") {
        send_manual_status(responder, Status::PermanentRedirect, head_only, {}, "/manual/");
        return;
    }

    const auto relative = path.mid(8);
    if (!valid_asset_path(relative)) {
        send_manual_status(responder, Status::Forbidden, head_only, "Forbidden");
        return;
    }

    QString root;
    for (const auto& base : {GetAppDataDir(), QCoreApplication::applicationDirPath()}) {
        if (base.isEmpty())
            continue;
        const QDir candidate(QDir(base).filePath("developer-manual"));
        if (QFileInfo(candidate.filePath("index.html")).isFile()) {
            root = candidate.canonicalPath();
            break;
        }
    }
    if (root.isEmpty()) {
        send_manual_status(responder, Status::NotFound, head_only,
                           "The offline developer manual is not installed.");
        return;
    }

    const QDir root_dir(root);
    QFileInfo info(root_dir.filePath(relative));
    if (info.isDir())
        info = QFileInfo(QDir(info.filePath()).filePath("index.html"));

    const auto canonical = info.canonicalFilePath();
    if (canonical.isEmpty() || !info.isFile()) {
        send_manual_status(responder, Status::NotFound, head_only, "Not Found");
        return;
    }

    const auto within = root_dir.relativeFilePath(canonical);
    if (!is_within_root(within)) {
        send_manual_status(responder, Status::Forbidden, head_only, "Forbidden");
        return;
    }

    auto file = std::make_unique<QFile>(canonical);
    if (!file->open(QIODevice::ReadOnly) || (head_only && !file->seek(file->size()))) {
        send_manual_status(responder, Status::NotFound, head_only, "Not Found");
        return;
    }

    const auto suffix = info.suffix().toLower();
    QByteArray mime_type;
    if (within == "api/search" || suffix == "json")
        mime_type = "application/json; charset=utf-8";
    else if (suffix == "txt" && (info.fileName() == "index.txt" || within.contains("__next.")))
        mime_type = "text/x-component";
    else if (suffix == "md" || suffix == "txt" || suffix == "py" || suffix == "c")
        mime_type = "text/plain; charset=utf-8";
    else
        mime_type = asset_mime_type(info);

    QHttpHeaders headers;
    headers.append(Header::ContentType, mime_type);
    headers.append(Header::CacheControl, "no-cache");
    headers.append("X-Content-Type-Options", "nosniff");
    responder.write(file.release(), headers);
}

} // namespace pv::api
