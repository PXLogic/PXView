#pragma once

#include "pv/api/transport.h"
#include "pv/core/qt_async_dispatcher.h"
#include "pv/core/thread_pool.h"

#include <QElapsedTimer>
#include <QHttpServerResponder>
#include <QObject>

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>

class QHttpServer;
class QHttpServerRequest;
class QTcpServer;
class QTimer;

namespace pv::api {

class McpTransport : public QObject, public ITransport, public IServiceEventListener {
    Q_OBJECT
public:
    McpTransport(IJsonRpcHandler* handler, int port = 10110);
    ~McpTransport();

    bool start() override;
    void stop() override;
    bool is_running() const override;

    int get_port() const { return _port; }

    void on_service_event(const ServiceEventData& data) override;

protected:
    void customEvent(QEvent* event) override;

private:
    void post_to_self(std::function<void()> fn) {
        pv::core::QtAsyncDispatcher::post_to(this, std::move(fn));
    }

    void handle_other_request(const QHttpServerRequest& request, QHttpServerResponder& responder);
    void handle_mcp_request(const QHttpServerRequest& request, QHttpServerResponder& responder);
    void serve_developer_manual(QHttpServerResponder& responder, const QString& path, bool head_only);
    void send_capture_progress();
    void finish_response(uint64_t id, const QByteArray& body);
    static QByteArray build_mcp_response_body(const JsonRpcResponse& resp, const JsonRpcRequest& req);

    struct PendingResponse {
        QHttpServerResponder responder;
        QElapsedTimer elapsed; // Valid for an active SSE stream.
    };

    IJsonRpcHandler* _handler;
    int _port;
    std::atomic<bool> _running{false};
    QHttpServer* _server = nullptr;
    QTcpServer* _listener = nullptr;
    QTimer* _progress_timer = nullptr;
    uint64_t _next_response_id = 0;
    // These responders never leave the I/O thread. Workers only keep their IDs.
    std::map<uint64_t, PendingResponse> _pending_responses;
    std::unique_ptr<pv::core::ThreadPool> _worker_pool;
};

} // namespace pv::api
