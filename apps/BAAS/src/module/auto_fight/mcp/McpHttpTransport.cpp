#include "McpInternal.h"

#include <cstddef>
#include <mutex>
#include <optional>
#include <stop_token>
#include <string>
#include <thread>

#include "BAASLocalHttp.h"
#include "log/BAASModuleLogger.h"
#include "module/auto_fight/authoring/AtomicFile.h"

BAAS_NAMESPACE_BEGIN

namespace {

const auto kLog = baas_get_logger("mcp.http");

constexpr int kMcpHttpReadTimeoutSec = 3;
constexpr int kMcpHttpWriteTimeoutSec = 5;
constexpr int kMcpHttpKeepAliveTimeoutSec = 2;
constexpr std::size_t kMcpHttpMaxPayloadBytes = MAX_WORKFLOW_FILE_BYTES * 2;

} // namespace

int run_mcp_http_transport(
        McpWorkspaceSession& session,
        BAASAppHost& host,
        McpDiagnostics& diagnostics,
        const BAASMcpOptions& opts,
        const std::string& token,
        const std::string& workspace_utf8,
        bool legacy,
        bool suppress_diagnostics
)
{
    int bound_port = opts.port;
    httplib::Server svr;
    svr.set_payload_max_length(kMcpHttpMaxPayloadBytes);
    svr.set_read_timeout(kMcpHttpReadTimeoutSec, 0);
    svr.set_write_timeout(kMcpHttpWriteTimeoutSec, 0);
    svr.set_keep_alive_timeout(kMcpHttpKeepAliveTimeoutSec);

    std::mutex session_mutex;
    std::string endpoint;

    svr.Get("/healthz", [&](const httplib::Request& req, httplib::Response& res) {
        if (!local_http_request(req, bound_port)) {
            res.status = 403;
            return;
        }
        res.set_content("{\"ok\":true}", "application/json; charset=utf-8");
    });

    if (!legacy && !token.empty()) {
        svr.Get("/status", [&](const httplib::Request& req, httplib::Response& res) {
            if (!local_http_request(req, bound_port)) {
                res.status = 403;
                return;
            }
            if (!authenticated_request(req, token)) {
                res.status = 401;
                return;
            }
            std::lock_guard lock(session_mutex);
            res.set_content(session.status_json("http", endpoint), "application/json");
        });
    }

    svr.Post("/mcp", [&](const httplib::Request& req, httplib::Response& res) {
        if (!local_http_request(req, bound_port)) {
            res.status = 403;
            return;
        }
        if (!authenticated_request(req, token)) {
            res.status = 401;
            return;
        }
        if (req.body.size() > kMcpHttpMaxPayloadBytes) {
            res.status = 413;
            res.set_content("{\"error\":\"Payload too large\"}", "application/json; charset=utf-8");
            return;
        }

        std::optional<std::string> reply;
        std::string event;
        {
            std::lock_guard<std::mutex> lock(session_mutex);
            reply = session.handle_jsonrpc_line(req.body);
            event = session.take_workspace_event();
        }
        diagnostics.emit_workspace_event(event, suppress_diagnostics);
        if (!reply.has_value()) {
            res.status = 202;
            return;
        }
        res.status = 200;
        res.set_content(*reply, "application/json; charset=utf-8");
    });

    const std::string bind_host = opts.host == "localhost" ? "127.0.0.1" :
                                  opts.host == "[::1]" ? "::1" : opts.host;
    if (opts.port == 0) {
        bound_port = svr.bind_to_any_port(bind_host);
        if (bound_port <= 0) {
            diagnostics.try_write("Failed to bind loopback MCP HTTP server on " + bind_host);
            return 1;
        }
    } else {
        if (!svr.bind_to_port(bind_host, opts.port)) {
            diagnostics.try_write(
                    "Failed to bind loopback MCP HTTP server on " + bind_host + ":" +
                    std::to_string(opts.port)
            );
            return 1;
        }
    }

    const auto display_host = bind_host == "::1" ? "[::1]" : bind_host;
    endpoint = "http://" + display_host + ":" + std::to_string(bound_port) + "/mcp";
    // Serialize the workspace before announcing a usable HTTP endpoint.
    const std::string startup = legacy ? std::string{} : session.status_json("http", endpoint);

    bool supervised = false;
    std::jthread watcher([&](std::stop_token cancelled) {
        try {
            svr.wait_until_ready();
            if (!svr.is_running()) {
                return;
            }
            // Ephemeral ports (--port 0) must announce MCP_HTTP_LISTENING so the host can
            // discover the bound port; fixed ports honor --log-mode file/null suppression.
            const bool emit_listening = (!suppress_diagnostics) || (opts.port == 0);
            if (emit_listening && !diagnostics.try_write("MCP_HTTP_LISTENING " + endpoint) &&
                opts.port == 0) {
                svr.stop();
                return;
            }
            BAAS_LOG_INFO(
                    kLog,
                    "mcp.started",
                    "transport",
                    "http",
                    "endpoint",
                    endpoint,
                    "workspace",
                    workspace_utf8
            );
            if (!suppress_diagnostics) {
                diagnostics.try_write_json(startup);
            }

            const auto control_token = host.control_token();
            const std::stop_callback stop_cb(cancelled, [control_token]() {
                control_token->request_cancel("server_exit");
            });
            control_token->wait_until_cancelled();
            if (!cancelled.stop_requested()) {
                supervised = true;
            }
        } catch (...) {
            // An unmonitored endpoint must not survive its controller.
        }
        if (!cancelled.stop_requested()) {
            svr.stop();
        }
    });
    struct ServerDecommissionGuard {
        httplib::Server& server;
        std::jthread& watcher_thread;
        bool finished = false;

        void finish() noexcept
        {
            if (finished) {
                return;
            }
            finished = true;
            try {
                server.decommission();
            } catch (...) {
            }
            watcher_thread.request_stop();
            if (watcher_thread.joinable()) {
                try {
                    watcher_thread.join();
                } catch (...) {
                }
            }
        }

        ~ServerDecommissionGuard() noexcept
        {
            finish();
        }
    };
    ServerDecommissionGuard guard{svr, watcher};
    const bool ok = svr.listen_after_bind();
    guard.finish();
    BAAS_LOG_INFO(kLog, "mcp.stopped", "transport", "http");
    return ok && supervised ? 0 : 1;
}

BAAS_NAMESPACE_END
