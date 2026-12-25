// =============================================================================
//  WebSocket 封装实现（httplib 只出现在本 TU）
//
//  结构：
//    * WsSession  —— 服务端每连接会话（web_socket 的 handler 里用）
//    * WsClient   —— 客户端（create 即完成 Upgrade 握手）
//  公共头（ws.hpp）不出现任何 httplib 类型；这里负责全部映射。
// =============================================================================

#include "my_cpp_libs/http/ws.hpp"

#include <exception>
#include <string>
#include <utility>

#include "httplib.h"

namespace my::http {

// -----------------------------------------------------------------------------
//  httplib 错误 → Status 的映射
// -----------------------------------------------------------------------------
namespace {

/// ws::Result::error() 与 HTTP Client 共用 httplib::Error 枚举
const char* ws_error_name(httplib::Error e) {
    switch (e) {
        case httplib::Error::Success:           return "success";
        case httplib::Error::Connection:        return "connection";
        case httplib::Error::ConnectionTimeout: return "connect-timeout";
        case httplib::Error::Timeout:           return "timeout";
        case httplib::Error::Read:              return "read";
        case httplib::Error::Write:             return "write";
        case httplib::Error::SSLConnection:     return "ssl-connection";
        case httplib::Error::SSLLoadingCerts:   return "ssl-certs";
        case httplib::Error::ProxyConnection:   return "proxy";
        case httplib::Error::ConnectionClosed:  return "connection-closed";
        case httplib::Error::ResourceExhaustion: return "resource";
        default:                                return "other";
    }
}

/// 连接类错误 → Timeout 还是 IoError：超时语义给调用方"可重试"的信号
Errc connect_errc(httplib::Error e) {
    const int v = static_cast<int>(e);
    if (v == static_cast<int>(httplib::Error::Timeout) ||
        v == static_cast<int>(httplib::Error::ConnectionTimeout)) {
        return Errc::Timeout;
    }
    return Errc::IoError;
}

Status read_result_status(httplib::ws::ReadResult r, int timeout_ms) {
    switch (r) {
        case httplib::ws::Text:
        case httplib::ws::Binary:
            // 不会走到这里：调用方在 switch 里已经处理了成功分支
            return Status(Errc::RuntimeError, "unexpected read result");
        case httplib::ws::Timeout:
            return Status(Errc::Timeout,
                          "WebSocket receive 超时（" + std::to_string(timeout_ms) +
                          "ms），连接仍然可用");
        case httplib::ws::Fail:
        default:
            return Status(Errc::IoError, "WebSocket 接收失败：连接已关闭或读出错");
    }
}

}  // namespace

// -----------------------------------------------------------------------------
//  WsSession（服务端）
// -----------------------------------------------------------------------------
struct WsSession::Impl {
    httplib::ws::WebSocket* ws   = nullptr;
    const Request*          req  = nullptr;  ///< 指向 web_socket lambda 里的转换副本
};

WsSession::~WsSession() = default;
WsSession::WsSession(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
WsSession::WsSession(WsSession&&) noexcept = default;
WsSession& WsSession::operator=(WsSession&&) noexcept = default;

namespace detail {

WsSession make_ws_session(void* ws_impl, const Request& req) {
    auto* ws        = static_cast<httplib::ws::WebSocket*>(ws_impl);
    auto  impl      = std::make_unique<WsSession::Impl>();
    impl->ws        = ws;
    impl->req       = &req;
    return WsSession(std::move(impl));
}

}  // namespace detail

Result<WsMessage> WsSession::receive(int timeout_ms) {
    if (!impl_ || impl_->ws == nullptr) {
        return Status(Errc::NotInitialized, "WsSession 未创建");
    }
    // 显式设置（0 = 阻塞）：httplib 的编译期兜底超时只在"没显式设置"时生效，
    // 显式设置后超时才会以 Timeout 返回且连接保持可用（见 httplib 头文件注释）。
    impl_->ws->set_read_timeout(timeout_ms / 1000, static_cast<time_t>((timeout_ms % 1000) * 1000));
    std::string msg;
    switch (const auto r = impl_->ws->read(msg)) {
        case httplib::ws::Text:   return WsMessage{false, std::move(msg)};
        case httplib::ws::Binary: return WsMessage{true, std::move(msg)};
        default:                  return read_result_status(r, timeout_ms);
    }
}

Status WsSession::send_text(std::string_view text) {
    if (!impl_ || impl_->ws == nullptr) return Status(Errc::NotInitialized, "WsSession 未创建");
    if (!impl_->ws->send(std::string(text))) {
        return Status(Errc::IoError, "WebSocket 发送失败：连接已关闭");
    }
    return Ok();
}

Status WsSession::send_binary(const void* data, std::size_t len) {
    if (!impl_ || impl_->ws == nullptr) return Status(Errc::NotInitialized, "WsSession 未创建");
    if (!impl_->ws->send(static_cast<const char*>(data), len)) {
        return Status(Errc::IoError, "WebSocket 发送失败：连接已关闭");
    }
    return Ok();
}

Status WsSession::close(int status_code, std::string_view reason) {
    if (!impl_ || impl_->ws == nullptr) return Ok();  // 幂等：已关闭/未创建都算成功
    impl_->ws->close(static_cast<httplib::ws::CloseStatus>(status_code), std::string(reason));
    return Ok();
}

bool WsSession::is_open() const noexcept {
    return impl_ && impl_->ws && impl_->ws->is_open();
}

const Request& WsSession::request() const noexcept {
    // 注意不能写 `impl_ ? *impl_->req : Request{}`：三元的复合类型规则会把
    // 真值分支也变成 prvalue（*impl_->req 的临时拷贝），返回的引用指向
    // 已销毁的临时对象 → 调用方读悬垂内存（实测 0xC0000005）。
    // 两个分支都必须是左值。
    if (impl_ && impl_->req != nullptr) return *impl_->req;
    static const Request kEmpty{};  // 函数局部 static：初始化线程安全
    return kEmpty;
}

// -----------------------------------------------------------------------------
//  WsClient
// -----------------------------------------------------------------------------
struct WsClient::Impl {
    std::unique_ptr<httplib::ws::WebSocketClient> cli;
    int default_read_timeout_ms = 0;
};

WsClient::WsClient() = default;
WsClient::~WsClient() = default;
WsClient::WsClient(WsClient&&) noexcept = default;
WsClient& WsClient::operator=(WsClient&&) noexcept = default;

Result<WsClient> WsClient::create(const WsClientOptions& options) {
    if (options.url.empty()) return Status(Errc::InvalidArgument, "url 为空");

    const bool plain = options.url.rfind("ws://", 0) == 0;
    const bool tls   = options.url.rfind("wss://", 0) == 0;
    if (!plain && !tls) {
        return Status(Errc::InvalidArgument, "url 必须以 ws:// 或 wss:// 开头: " + options.url);
    }
#if !defined(CPPHTTPLIB_SSL_ENABLED)
    if (tls) {
        return Status(Errc::Unsupported,
                      "本构建不支持 wss（需要编译期开启 SSL 支持并链接 OpenSSL；见 docs/15）");
    }
#endif

    // 轻校验：host 非空。完整解析交给 httplib（它的错误信息更准确）。
    const std::string  rest      = options.url.substr(plain ? 5 : 6);
    const std::string::size_type slash = rest.find('/');
    const std::string  authority = (slash == std::string::npos) ? rest : rest.substr(0, slash);
    if (authority.empty()) {
        return Status(Errc::InvalidArgument, "url 缺少主机名: " + options.url);
    }

    WsClient c;
    c.impl_ = std::make_unique<Impl>();
    c.impl_->default_read_timeout_ms = options.read_timeout_ms;

    httplib::Headers hh;
    for (const auto& kv : options.headers) hh.emplace(kv.first, kv.second);

    try {
        c.impl_->cli = std::make_unique<httplib::ws::WebSocketClient>(options.url, hh);
        c.impl_->cli->set_connection_timeout(options.connect_timeout_ms / 1000,
                                             static_cast<time_t>((options.connect_timeout_ms % 1000) * 1000));
    } catch (const std::exception& e) {
        return Status(Errc::RuntimeError, std::string("创建 WebSocket 客户端失败: ") + e.what());
    }

#ifdef CPPHTTPLIB_SSL_ENABLED
    if (tls) {
        // wss：CA bundle（空 = 系统默认信任）+ 主机名校验（链校验始终生效）
        if (!options.ca_bundle.empty()) {
            c.impl_->cli->set_ca_cert_path(options.ca_bundle);
        }
        c.impl_->cli->enable_server_hostname_verification(options.verify_hostname);
    }
#endif

    const auto res = c.impl_->cli->connect();
    if (!res) {
        std::string detail = std::string(ws_error_name(res.error())) + " (httplib error " +
                             std::to_string(static_cast<int>(res.error())) + ")";
        if (res.status() > 0) {
            detail += "，服务端状态码 " + std::to_string(res.status());
        }
        return Status(connect_errc(res.error()), "WebSocket Upgrade 握手失败: " + detail);
    }
    return c;
}

Result<WsMessage> WsClient::receive(int timeout_ms) {
    if (!valid()) return Status(Errc::NotInitialized, "WsClient 未创建");
    const int t = (timeout_ms < 0) ? impl_->default_read_timeout_ms : timeout_ms;
    impl_->cli->set_read_timeout(t / 1000, static_cast<time_t>((t % 1000) * 1000));
    std::string msg;
    switch (const auto r = impl_->cli->read(msg)) {
        case httplib::ws::Text:   return WsMessage{false, std::move(msg)};
        case httplib::ws::Binary: return WsMessage{true, std::move(msg)};
        default:                  return read_result_status(r, t);
    }
}

Status WsClient::send_text(std::string_view text) {
    if (!valid()) return Status(Errc::NotInitialized, "WsClient 未创建");
    if (!impl_->cli->send(std::string(text))) {
        return Status(Errc::IoError, "WebSocket 发送失败：连接已关闭");
    }
    return Ok();
}

Status WsClient::send_binary(const void* data, std::size_t len) {
    if (!valid()) return Status(Errc::NotInitialized, "WsClient 未创建");
    if (!impl_->cli->send(static_cast<const char*>(data), len)) {
        return Status(Errc::IoError, "WebSocket 发送失败：连接已关闭");
    }
    return Ok();
}

Status WsClient::close(int status_code, std::string_view reason) {
    if (!valid()) return Ok();  // 幂等
    impl_->cli->close(static_cast<httplib::ws::CloseStatus>(status_code), std::string(reason));
    return Ok();
}

bool WsClient::is_open() const noexcept { return valid() && impl_->cli->is_open(); }

std::string WsClient::subprotocol() const { return valid() ? impl_->cli->subprotocol() : std::string{}; }

bool WsClient::valid() const noexcept { return impl_ != nullptr && impl_->cli != nullptr; }

}  // namespace my::http
