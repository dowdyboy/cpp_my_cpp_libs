#pragma once
// =============================================================================
//  my::socketio —— Socket.IO 客户端（对端：Node socket.io 服务）
//
//  Socket.IO ≠ WebSocket：它是跑在 WebSocket 之上的 Engine.IO 分帧 + 事件序列化
//  协议（httplib 只到 WebSocket 这层）。本组件手写协议层，理由与选型对比见
//  docs/15-实时通信-WebSocket与SocketIO.md §2.2。
//
//  协议版本：默认 Engine.IO v4（EIO=4）+ Socket.IO v5 协议（socket.io 服务端
//  v3/v4，即当前 Node 生态的主流）；Options::eio_version=3 可切到 EIO=3
//  （socket.io v2/v3 老服务端）。两版文本帧编号相同（open=0/ping=2/pong=3/
//  message=4），SIO 包格式也相同；差异只在握手 URL 的 EIO 参数与二进制附件帧
//  （EIO=3 的附件帧首字节是类型字节 0x04，EIO=4 是裸字节——见 eio_version 注释）。
//
//  已实现（P0 + P1 + P2，docs/15 §7）：
//    ✅ 直连 WebSocket 握手、EIO open、SIO CONNECT（含 auth 载荷）、
//       JSON 事件双向（单参/多参）、Engine.IO ping 自动应答、断连检测
//    ✅ P1：ack（emit_with_ack，带 deadline 与取消语义）、自动重连
//       （指数退避 + 等量抖动，on_reconnecting 回调）、手动重连
//    ✅ P2：二进制事件（emit_binary/on_binary）与带 ack 的二进制
//       （emit_binary_with_ack）、多 namespace（join/leave/socket 视图、
//       重连自动 rejoin）、wss（跟随 TLS 构建）、EIO=3 兼容（eio_version=3，
//       对真 socket.io v2 服务端双向对拍验证）
//
//  线程模型：
//    * connect() 之后内部有**一条接收线程**（唯一读者）：解 EIO 帧、自动回
//      pong、把事件派发给已注册的回调、检查 ack deadline、（auto_reconnect 时）
//      在同一条线程上跑重连状态机。**回调跑在接收线程上**，不要在里面做
//      长阻塞操作（需要的话自行入队，项目有 thread 组件的有界队列）；
//    * emit*() 从调用方线程发起，写侧由 httplib 的互斥保护，可与读并发；
//    * 析构/disconnect() 会 join 接收线程（≤ 一个读片 ~250ms 或退避等待的
//      50ms 检查片）。**在回调里调 disconnect() 是安全的**（置标志即返回，
//      不 join 自己）；在回调里析构 Client 则不允许（接收线程还在跑）。
//
//  两层心跳（别混淆，见 ws.hpp）：
//    * RFC 6455 ping 帧：httplib 自动处理；
//    * Engine.IO 应用层 ping（"2"/"3" 文本帧）：本组件负责——收到 "2"/"2probe"
//      立即回 "3"/"3probe"，否则服务端 pingTimeout 后会踢人。
// =============================================================================

#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "my_cpp_libs/core/status.hpp"
#include "my_cpp_libs/export.hpp"
#include "my_cpp_libs/http/http.hpp"
#include "my_cpp_libs/json/json.hpp"

namespace my::socketio {

struct Options {
    /// "http://192.168.1.50:3000" 或 "ws://192.168.1.50:3000"（https/wss 需要
    /// 本构建带 SSL 支持，否则 create/connect 明确报 Unsupported）
    std::string base_url;
    /// 握手路径。socket.io 服务端默认挂在 /socket.io/
    std::string path = "/socket.io/";
    /// Engine.IO 协议版本：4（默认，对应 socket.io v3/v4 服务端）或 3
    ///（socket.io v2/v3 老服务端；engine.io 3.x 只说 EIO=3）。两版文本帧编号
    /// 相同，差异只有：① 握手 URL 的 EIO 参数；② 二进制附件——EIO=3 里每个
    /// 附件是独立 EIO message 包、帧首带类型字节 0x04，EIO=4 的附件帧是裸字节。
    int eio_version = 4;
    /// 握手 URL 的附加 query 参数（如 token=...；值按原样拼接，不做 URL 编码）
    std::vector<std::pair<std::string, std::string>> query;
    /// 握手 HTTP 头（如 Authorization；服务端中间件可读）
    my::http::Headers headers;
    /// CONNECT 帧的鉴权载荷（socket.io v4 标准方式）：JSON **对象**字符串，
    /// 如 {"token":"abc"}。服务端在 connection 回调里通过 socket.handshake.auth 读。
    /// 每次（重）握手都会重新发送。
    std::string auth_json;
    // ---- TLS（需库以 -DMYLIB_ENABLE_HTTP_TLS=ON 构建；非 TLS 构建下
    //      https/wss 的 base_url 在 connect 时明确报 Unsupported） ----
    /// CA bundle 文件（PEM）。空 = 系统默认信任库；自签证书就指向那张证书。
    std::string ca_bundle;
    /// 主机名校验（默认开：证书 SAN/CN 必须匹配 URL 主机名）。
    bool verify_hostname = true;
    /// 整个握手（WS Upgrade + EIO open + SIO CONNECT）的总预算
    int connect_timeout_ms = 3000;
    /// 意外断开后自动重连（指数退避 + 等量抖动）。重连成功后 on_connect 再次触发；
    /// 重连期间 emit*() 返回 RuntimeError（未连接）。
    bool auto_reconnect = false;
    /// 自动重连的**初始**退避（ms）；第 n 次失败后 ×2，封顶 reconnect_max_backoff_ms
    int reconnect_delay_ms = 1000;
    /// 自动重连退避上限（ms）
    int reconnect_max_backoff_ms = 30000;
};

/// 具名事件回调。args 是**事件参数数组**（不含事件名，与线格式
/// 42["evt",p1,p2] 的 p1,p2 对应）：emit("evt", x) 对端收到 args=[x]；
/// 无参事件收到空数组。
using EventHandler = std::function<void(const my::json::Document& args)>;

/// 兜底回调（调试/日志用）：任何事件都会进来，**带事件名**。
using AnyEventHandler =
    std::function<void(const std::string& event, const my::json::Document& args)>;

/// 二进制事件回调（P2）：meta 是第一个非占位符参数（没有则为空 Document）；
/// binaries 是全部二进制附件（按附件序，占位符的 num 即其下标）。
using BinaryEventHandler = std::function<void(
    const my::json::Document& meta,
    const std::vector<std::vector<std::uint8_t>>& binaries)>;

/// 二进制 ack 回调（P2）：ok=false 表示超时；meta 是服务端 BINARY_ACK 里
/// 第一个非占位符参数；binaries 是 ack 携带的二进制附件（可能为空）。
using BinaryAckCallback = std::function<void(bool ok, const my::json::Document& meta,
                                             const std::vector<std::vector<std::uint8_t>>& binaries)>;

class Client;
class Namespace;  // namespace 视图类，定义在 Client 之后（Client::socket 的返回类型）

/// ack 回调。ok=true：服务端在 deadline 前回了 ACK，reply 是 ACK 的参数数组；
/// ok=false：超时（reply 为空文档）。回调跑在接收线程（超时则可能在任意
/// 接收线程迭代点触发）。**disconnect()/析构会静默取消未完成的 ack**（不回调），
/// 与服务端实现（socket.io JS/sioxx）的语义一致。
using AckCallback = std::function<void(bool ok, const my::json::Document& reply)>;

/// Socket.IO 客户端。单实例单连接；断开后可再次 connect()（手动重连），
/// 或开 auto_reconnect 由内部线程自动重连。
class Client {
public:
    Client();
    ~Client();
    Client(Client&&) noexcept;
    Client& operator=(Client&&) noexcept;
    Client(const Client&)            = delete;
    Client& operator=(const Client&) = delete;

    /// 校验选项并组装握手 URL。**不发起连接**。
    MYLIB_API static Result<Client> create(const Options& options);

    /// 同步完成整个握手：WS Upgrade → EIO open → 发 CONNECT → 等确认。
    /// 成功后内部接收线程开始运行。失败返回带原因的 Status
    /// （拒绝/超时/对端不可达各给明确消息）。已连接时调用直接返回 Ok；
    /// 自动重连进行中调用返回 Busy（等它，或先 disconnect()）。
    MYLIB_API Status connect();

    /// 发事件。无参：42["evt"]；带一个参数：42["evt",payload]。
    /// 未连接 → RuntimeError。
    MYLIB_API Status emit(const std::string& event);
    MYLIB_API Status emit(const std::string& event, const my::json::Document& payload);
    /// 多参数：42["evt",a1,a2,...]。
    MYLIB_API Status emit_many(const std::string& event, std::vector<my::json::Document> args);

    /// 带 ack 的 emit：42<id>["evt",payload]；服务端回 43<id>[args] 时触发 cb。
    /// timeout_ms 内没等到 → cb(false, 空)。未连接 → RuntimeError（不占 ack id）。
    MYLIB_API Status emit_with_ack(const std::string& event, const my::json::Document& payload,
                                   AckCallback cb, int timeout_ms = 5000);
    MYLIB_API Status emit_with_ack(const std::string& event, AckCallback cb,
                                   int timeout_ms = 5000);

    /// 发二进制事件（单附件）：451-["evt",meta,{"_placeholder":true,"num":0}] + 二进制帧。
    /// 无 meta 重载：451-[{"_placeholder":true,"num":0}] + 二进制帧。
    /// 对端是任意 socket.io 客户端（JS 侧收到 (meta, Buffer)）。
    MYLIB_API Status emit_binary(const std::string& event,
                                 const std::vector<std::uint8_t>& binary);
    MYLIB_API Status emit_binary(const std::string& event, const my::json::Document& meta,
                                 const std::vector<std::uint8_t>& binary);

    /// 注册具名事件回调（同名可注册多个，按注册顺序调用）。
    MYLIB_API void on(const std::string& event, EventHandler handler);
    /// 兜底回调：任何事件（含未注册具名回调的）都触发，带事件名。
    MYLIB_API void on_any(AnyEventHandler handler);
    /// 注册二进制事件回调（BINARY_EVENT）。带 ack 的服务端二进制事件请求
    /// 暂不自动应答（见 docs/15 §7）。文本事件不触发本回调。
    MYLIB_API void on_binary(const std::string& event, BinaryEventHandler handler);

    /// 带 ack 的二进制事件（P2）：451-<id>[evt,meta,占位符] + 二进制帧；
    /// 服务端回 BINARY_ACK（46<id>[...] + 附件）时触发 cb。
    MYLIB_API Status emit_binary_with_ack(const std::string& event,
                                          const std::vector<std::uint8_t>& binary,
                                          BinaryAckCallback cb, int timeout_ms = 5000);
    MYLIB_API Status emit_binary_with_ack(const std::string& event,
                                          const my::json::Document& meta,
                                          const std::vector<std::uint8_t>& binary,
                                          BinaryAckCallback cb, int timeout_ms = 5000);

    // ---- 多 namespace（P2）----
    /// 加入 namespace（同步：发 40/nsp 并等确认，超时 = connect_timeout_ms）。
    /// "/" 是主 namespace，connect() 时已加入（这里直接返回 Ok）。
    /// 重连（手动或自动）会自动重新加入所有已 join 的 namespace。
    MYLIB_API Status join(const std::string& nsp);
    /// 离开 namespace（发 41/nsp）。主 namespace 用 disconnect()。
    MYLIB_API Status leave(const std::string& nsp);
    /// 该 namespace 当前是否已连接（主 namespace 看整体连接；其余看 join/重连状态）。
    MYLIB_API bool namespace_connected(const std::string& nsp) const;
    /// 该 namespace 的 sid（CONNECT 确认里的；主 namespace 即 sid()）。
    MYLIB_API std::string namespace_sid(const std::string& nsp) const;
    /// 获取 namespace 视图（轻量对象，生命周期依附本 Client）。
    /// 用法与 Client 的 emit/on 一致，只是全部走该 namespace：
    ///   auto admin = client.socket("/admin");
    ///   client.join("/admin");
    ///   admin.on("hello", ...); admin.emit("ping", payload);
    MYLIB_API Namespace socket(const std::string& nsp);
    /// 连接确认（每次连接/重连成功都触发）/ 断开 / 协议错误 的回调
    /// （都在接收线程或 connect() 线程触发）。
    MYLIB_API void on_connect(std::function<void()> cb);
    MYLIB_API void on_disconnect(std::function<void()> cb);
    /// 自动重连状态机：每次重连尝试前触发，attempt 从 1 开始。
    MYLIB_API void on_reconnecting(std::function<void(int attempt)> cb);
    MYLIB_API void on_error(std::function<void(const std::string& what)> cb);

    /// 主动断开：发 SIO DISCONNECT(41) → 关 WS → join 接收线程。幂等。
    /// 未完成的 ack 被静默取消。
    MYLIB_API Status disconnect();

    MYLIB_API bool        connected() const noexcept;
    /// SIO socket id（CONNECT 确认里服务端给的；没有则回退 EIO 层的 sid）。
    /// 重连后会更新为新会话的 sid。
    MYLIB_API std::string sid() const;

private:
    friend class Namespace;
    MYLIB_API Status emit_frame(const std::string& nsp, const std::string& event,
                                const my::json::Document* payload,
                                std::vector<my::json::Document>* extra_args, long long ack_id);
    MYLIB_API Status emit_binary_impl(const std::string& nsp, const std::string& event,
                                      const my::json::Document* meta,
                                      const std::vector<std::uint8_t>& binary);
    MYLIB_API Status emit_binary_with_ack_impl(const std::string& nsp, const std::string& event,
                                               const my::json::Document* meta,
                                               const std::vector<std::uint8_t>& binary,
                                               BinaryAckCallback cb, int timeout_ms);
    // Namespace 视图的委托入口
    MYLIB_API Status do_emit_with_ack(const std::string& nsp, const std::string& event,
                                      const my::json::Document* payload, AckCallback cb,
                                      int timeout_ms);
    MYLIB_API void do_on(const std::string& nsp, const std::string& event, EventHandler handler);
    MYLIB_API void do_on_binary(const std::string& nsp, const std::string& event,
                                BinaryEventHandler handler);

    struct Impl;
    std::unique_ptr<Impl> impl_;
};

/// namespace 视图：轻量对象（Client* + nsp），生命周期依附 Client。
/// 全部方法委托给 Client 的对应实现，只是固定走 nsp_。
class Namespace {
public:
    Namespace() = default;

    Status emit(const std::string& event) {
        return parent_ ? parent_->emit_frame(nsp_, event, nullptr, nullptr, -1)
                       : Status(Errc::NotInitialized, "无效 Namespace");
    }
    Status emit(const std::string& event, const my::json::Document& payload) {
        return parent_ ? parent_->emit_frame(nsp_, event, &payload, nullptr, -1)
                       : Status(Errc::NotInitialized, "无效 Namespace");
    }
    Status emit_many(const std::string& event, std::vector<my::json::Document> args) {
        return parent_ ? parent_->emit_frame(nsp_, event, nullptr, &args, -1)
                       : Status(Errc::NotInitialized, "无效 Namespace");
    }
    Status emit_with_ack(const std::string& event, const my::json::Document& payload,
                         AckCallback cb, int timeout_ms = 5000) {
        return parent_ ? parent_->do_emit_with_ack(nsp_, event, &payload, std::move(cb), timeout_ms)
                       : Status(Errc::NotInitialized, "无效 Namespace");
    }
    Status emit_with_ack(const std::string& event, AckCallback cb, int timeout_ms = 5000) {
        return parent_ ? parent_->do_emit_with_ack(nsp_, event, nullptr, std::move(cb), timeout_ms)
                       : Status(Errc::NotInitialized, "无效 Namespace");
    }
    Status emit_binary(const std::string& event, const std::vector<std::uint8_t>& binary) {
        return parent_ ? parent_->emit_binary_impl(nsp_, event, nullptr, binary)
                       : Status(Errc::NotInitialized, "无效 Namespace");
    }
    Status emit_binary(const std::string& event, const my::json::Document& meta,
                       const std::vector<std::uint8_t>& binary) {
        return parent_ ? parent_->emit_binary_impl(nsp_, event, &meta, binary)
                       : Status(Errc::NotInitialized, "无效 Namespace");
    }
    Status emit_binary_with_ack(const std::string& event, const std::vector<std::uint8_t>& binary,
                                BinaryAckCallback cb, int timeout_ms = 5000) {
        return parent_ ? parent_->emit_binary_with_ack_impl(nsp_, event, nullptr, binary,
                                                            std::move(cb), timeout_ms)
                       : Status(Errc::NotInitialized, "无效 Namespace");
    }
    Status emit_binary_with_ack(const std::string& event, const my::json::Document& meta,
                                const std::vector<std::uint8_t>& binary, BinaryAckCallback cb,
                                int timeout_ms = 5000) {
        return parent_ ? parent_->emit_binary_with_ack_impl(nsp_, event, &meta, binary,
                                                            std::move(cb), timeout_ms)
                       : Status(Errc::NotInitialized, "无效 Namespace");
    }
    void on(const std::string& event, EventHandler handler) {
        if (parent_) parent_->do_on(nsp_, event, std::move(handler));
    }
    void on_binary(const std::string& event, BinaryEventHandler handler) {
        if (parent_) parent_->do_on_binary(nsp_, event, std::move(handler));
    }
    bool connected() const {
        return parent_ && parent_->namespace_connected(nsp_);
    }
    std::string sid() const {
        return parent_ ? parent_->namespace_sid(nsp_) : std::string{};
    }
    /// 离开该 namespace（= Client::leave）
    Status disconnect() {
        return parent_ ? parent_->leave(nsp_) : Status(Errc::NotInitialized, "无效 Namespace");
    }

private:
    friend class Client;
    /// 仅供 Client::socket() 构造（Client 是 friend）；默认构造给"无效视图"用。
    Namespace(Client* parent, std::string nsp) : parent_(parent), nsp_(std::move(nsp)) {}
    Client*     parent_ = nullptr;
    std::string nsp_;
};

}  // namespace my::socketio
