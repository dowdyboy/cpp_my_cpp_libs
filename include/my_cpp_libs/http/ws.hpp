#pragma once
// =============================================================================
//  my::http 的 WebSocket 扩展 —— WsClient / WsSession
//
//  为什么挂在 http 组件里（而不是独立 target）：
//    * WebSocket 握手就是一次 HTTP Upgrade，服务端路由天然和 HTTP 路由同端口
//      同监听（httplib 的 Server::WebSocket 也是这么设计的）；
//    * socketio 客户端（my::socketio）跑在 WS 之上，离开 http 无法存在；
//    * 底层仍然是 cpp-httplib（已在 resources/ 里、四平台验证过），零新增依赖。
//
//  与 my::http 既有约定一致：
//    * 公共头**不出现** httplib 的任何类型（pimpl 隔离）；
//    * 失败一律 Status；读超时是 Errc::Timeout（连接仍可用），不是致命错误。
//
//  线程模型（重要）：
//    * WsSession 的 handler 跑在 httplib 线程池的 worker 上，**一条连接占一个
//      worker 直到 handler 返回**。线程池大小 = MYLIB_HTTP_THREAD_POOL（默认 4，
//      板端建议 2）——WS 连接数接近池大小时 HTTP 路由会排队，部署时要算这笔账。
//    * 每条连接**只允许一个读者**（httplib 的 read_mutex_ 语义：第二个解析者会
//      撕碎正在组装的消息）。本封装不提供后台读线程，读循环由调用方放在
//      handler/客户端线程里；写侧 httplib 自带互斥，可与读并发。
//
//  两层心跳是独立的，别混淆：
//    * RFC 6455 的 ping/pong 帧：httplib 自动收发（WebSocketClient 有
//      set_websocket_ping_interval），本封装不碰；
//    * 应用层心跳（如 Socket.IO 的 Engine.IO "2"/"3" 文本帧）：协议层自己处理，
//      见 my::socketio。
// =============================================================================

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "my_cpp_libs/core/status.hpp"
#include "my_cpp_libs/export.hpp"
#include "my_cpp_libs/http/http.hpp"

namespace my::http {

/// 一条 WebSocket 消息。binary=false 时 data 是文本（调用方按 UTF-8 解释）；
/// binary=true 时 data 是原始字节（可能含 \0）。
struct WsMessage {
    bool        binary = false;
    std::string data;
};

namespace detail {
/// 从 httplib 对象构造服务端会话（类型擦除：公共头不暴露 httplib 类型）。
/// ws_impl 是 httplib::ws::WebSocket*；req 是已转换好的 my::http::Request。
/// 定义在 ws.cpp，由 http.cpp 的 web_socket 路由调用。
WsSession make_ws_session(void* ws_impl, const Request& req);
}  // namespace detail

/// 服务端每连接一个会话。由 web_socket() 的 handler 收到，**生命周期仅限
/// handler 调用期间**（handler 返回后不得再持有/使用）。
class WsSession {
public:
    WsSession() = default;
    ~WsSession();
    WsSession(WsSession&&) noexcept;
    WsSession& operator=(WsSession&&) noexcept;
    WsSession(const WsSession&)            = delete;
    WsSession& operator=(const WsSession&) = delete;

    /// 收一条消息。timeout_ms=0 表示阻塞到有条消息或连接关闭；
    /// >0 表示最多等这么久，超时返回 Errc::Timeout（**连接仍然可用**，
    /// 可继续收/发——适合"带空闲超时的读循环"）。连接断开返回 Errc::IoError。
    MYLIB_API Result<WsMessage> receive(int timeout_ms = 0);

    /// 发送文本/二进制帧。连接已断返回 Errc::IoError。
    MYLIB_API Status send_text(std::string_view text);
    MYLIB_API Status send_binary(const void* data, std::size_t len);

    /// 发起关闭握手（默认 1000 Normal）。幂等；返回 Ok 不代表对端已确认。
    MYLIB_API Status close(int status_code = 1000, std::string_view reason = {});

    MYLIB_API bool          is_open() const noexcept;
    /// 握手请求：query/header 都在里面（鉴权、子协议协商用）。
    MYLIB_API const Request& request() const noexcept;

private:
    friend WsSession detail::make_ws_session(void*, const Request&);
    struct Impl;
    std::unique_ptr<Impl> impl_;
    // 定义放 ws.cpp：内联定义会让**每个包含者**为异常清理路径实例化
    // ~unique_ptr<Impl>（需要 Impl 完整类型），而 Impl 只在本组件内部可见
    explicit WsSession(std::unique_ptr<Impl> impl);
};

struct WsClientOptions {
    /// 形如 "ws://127.0.0.1:8080/ws"（可带 ?query）。
    /// "wss://" 在本库未编译 SSL 支持（CPPHTTPLIB_SSL_ENABLED）时直接 Unsupported。
    std::string url;
    /// 握手附加头（如 Authorization / Sec-WebSocket-Protocol 之外的自定义头）
    Headers     headers;
    /// WS Upgrade 的 TCP 连接阶段超时（传给 httplib 的 WebSocketClient）。
    /// socketio 层握手（EIO open + SIO connect）另受
    /// my::socketio::Options::connect_timeout_ms 约束，两者是独立的阶段。
    int         connect_timeout_ms = 2000;
    /// receive() 未显式传 timeout_ms 时的默认读超时；0 = 阻塞
    int         read_timeout_ms = 0;

    // ---- TLS（wss；需 -DMYLIB_ENABLE_HTTP_TLS=ON 构建，非 TLS 构建忽略） ----
    /// CA bundle 文件（PEM）。空 = 系统默认信任库；自签证书就指向那张证书。
    std::string ca_bundle;
    /// 主机名校验（默认开：证书 SAN/CN 必须匹配 URL 主机名）。
    /// 关掉只跳过名字检查，证书链校验仍然生效。
    bool verify_hostname = true;
};

/// WebSocket 客户端。**单读者**：receive() 只能由一个线程调用；
/// send_text/send_binary 可与读并发（httplib 写侧自带互斥）。
class WsClient {
public:
    WsClient();
    ~WsClient();
    WsClient(WsClient&&) noexcept;
    WsClient& operator=(WsClient&&) noexcept;
    WsClient(const WsClient&)            = delete;
    WsClient& operator=(const WsClient&) = delete;

    /// 创建**并完成 Upgrade 握手**。失败返回带原因的 Status：
    /// URL 非法 → InvalidArgument；wss 无 SSL 构建 → Unsupported；
    /// 连不上/握手被拒 → IoError/Timeout（消息里带 httplib 错误名与服务端状态码）。
    MYLIB_API static Result<WsClient> create(const WsClientOptions& options);

    /// 收一条消息，语义同 WsSession::receive。timeout_ms<0 时用 options.read_timeout_ms。
    MYLIB_API Result<WsMessage> receive(int timeout_ms = 0);

    MYLIB_API Status send_text(std::string_view text);
    MYLIB_API Status send_binary(const void* data, std::size_t len);

    /// 关闭连接（默认 1000）。幂等；调用后 is_open() 为 false。
    MYLIB_API Status close(int status_code = 1000, std::string_view reason = {});

    MYLIB_API bool        is_open() const noexcept;
    MYLIB_API std::string subprotocol() const;
    MYLIB_API bool        valid() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

}  // namespace my::http
