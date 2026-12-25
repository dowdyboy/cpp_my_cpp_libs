// =============================================================================
//  my::socketio 实现 —— Socket.IO 客户端协议层（P0 + P1 + P2）
//
//  线格式（Engine.IO v4 + Socket.IO v5 协议，参考 socket.io-protocol 官方文档，
//  细节见 docs/15 §3；测试里对真 Node 服务端钉死）：
//
//    Engine.IO 帧（WS 文本帧整体）：
//      "0{json}"   open（sid/pingInterval/pingTimeout/...）
//      "1"         close
//      "2"/"2probe"  ping（probe 变体要回 "3probe"）
//      "3"         pong
//      "4<SIO包>"  message（应用数据都走这里）
//      "5"/"6"     upgrade / noop（直连 WS 用不到）
//
//    Socket.IO 包（在 "4" 之后）：
//      "<type>[<nsp,>][<ack-id>][JSON]"
//      type: 0=CONNECT 1=DISCONNECT 2=EVENT 3=ACK 4=CONNECT_ERROR
//            5=BINARY_EVENT 6=BINARY_ACK
//      主 namespace "/" 省略 nsp 段；auth 载荷直接挂在 CONNECT 上：40{"token":...}
//      事件：42["evt",p1,p2]；带 ack 的请求：42<id>["evt",...]；
//      ack 应答：43<id>[args]；namespace 帧：42/admin,1["evt",...]
//      二进制：BINARY_EVENT/ACK 在 type 后带 "<附件数>-"，附件帧紧随文本帧：
//            451-["evt",{"_placeholder":true,"num":0}] + 二进制帧
//            461-/admin,1[...] + 二进制帧（BINARY_ACK）
//
//    EIO=3 兼容（Options::eio_version=3，对 socket.io v2/v3 老服务端）：
//      文本帧编号与 EIO=4 相同（open=0/ping=2/pong=3/message=4），SIO 包格式
//      也相同；差异只有 ① 握手 URL 的 EIO 参数；② 二进制附件——EIO=3 里每个
//      附件是独立 EIO message 包、帧首要带类型字节 0x04（engine.io-parser
//      2.x encodeBuffer：typeBuffer[0]=packets.message），EIO=4 的附件帧是
//      裸字节。收/发两侧都按 eio_version 分支处理（见 send_attachment 与
//      read_session 的附件分支）。
//
//  线程模型（P1 定型，P2 沿用）：
//    * 接收线程是**唯一读者**，且贯穿整个连接生命周期——auto_reconnect 的
//      重连状态机与 namespace 重加入也跑在这条线程上（不 spawn 新线程）；
//    * ws 的归属不变量：**connected==true 时用户线程才碰 ws**（emit/join/leave），
//      接收线程只在 connected==false 时重建 ws。配合 seq_cst 的 connected 标志，
//      "emit 看到 connected==true ⇒ 它用的 ws 必然存活且是最新"；
//    * emit* 的写侧由 httplib 的互斥保护，可与读并发；
//    * join() 的同步等待用 nsp_cv：发送**前**先登记 waiter（服务端可能快过登记），
//      接收线程收到 40/nsp 确认后 resolve 并 notify。
//
//  本 TU 不 include httplib —— Socket.IO 跑在 my::http::WsClient 之上，
//  协议层只面对"文本帧/二进制帧进、文本帧/二进制帧出"。
// =============================================================================

#include "my_cpp_libs/socketio/socketio.hpp"

#include "my_cpp_libs/http/ws.hpp"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <exception>
#include <map>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace my::socketio {
namespace {

std::string shorten(const std::string& s, std::size_t n) {
    if (s.size() <= n) return s;
    return s.substr(0, n) + "…";
}

/// base_url → ws:// 形态（http→ws、https→wss；wss 的 SSL 门槛由 WsClient::create 把守）
Result<std::string> to_ws_base(const std::string& base_url) {
    auto strip = [](std::string s) {
        while (s.size() > 1 && s.back() == '/') s.pop_back();
        return s;
    };
    if (base_url.rfind("ws://", 0) == 0)  return strip(base_url);
    if (base_url.rfind("wss://", 0) == 0) return strip(base_url);
    if (base_url.rfind("http://", 0) == 0) {
        const std::string rest = strip(base_url.substr(7));
        if (rest.empty()) return Status(Errc::InvalidArgument, "base_url 缺少主机名: " + base_url);
        return std::string("ws://") + rest;
    }
    if (base_url.rfind("https://", 0) == 0) {
        const std::string rest = strip(base_url.substr(8));
        if (rest.empty()) return Status(Errc::InvalidArgument, "base_url 缺少主机名: " + base_url);
        return std::string("wss://") + rest;
    }
    return Status(Errc::InvalidArgument,
                  "base_url 必须以 http://、https://、ws:// 或 wss:// 开头: " + base_url);
}

/// 解析 EVENT 帧的 JSON 体：["evt",p1,p2] → ("evt", [p1,p2])
Result<std::pair<std::string, my::json::Document>> parse_event(const std::string& body) {
    auto doc = my::json::Document::parse(body);
    if (!doc) return doc.status();
    const my::json::Json& arr = doc.value().raw();
    if (!arr.is_array() || arr.empty() || !arr[0].is_string()) {
        return Status(Errc::ParseError, "EVENT 帧没有合法事件名: " + shorten(body, 120));
    }
    my::json::Json args = my::json::Json::array();
    for (std::size_t i = 1; i < arr.size(); ++i) args.push_back(arr[i]);
    return std::make_pair(arr[0].get<std::string>(), my::json::Document(std::move(args)));
}

/// 拆 "4<type>[<nsp,>][<ack-id>]<JSON>"（type 0~4 的文本包；BINARY 5/6 的
/// 附件数在 nsp 之前，格式不同，由 handle_binary_event/ack 单独解析）。
/// nsp 含前导 '/'（"/admin"）；主 namespace 在帧里省略 → nsp 为空。
struct SioPacket {
    char        type   = 0;
    long long   ack_id = -1;
    std::string nsp;
    std::string body;
};

SioPacket split_sio_packet(const std::string& f) {
    SioPacket p;
    // 调用方保证 f.size() >= 2 且 f[0]=='4'
    p.type = f[1];
    std::size_t i = 2;
    if (i < f.size() && f[i] == '/') {  // nsp（主 nsp "/" 在帧里省略）
        const auto comma = f.find(',', i);
        if (comma == std::string::npos) {  // 畸形：没有逗号分隔
            p.body = f.substr(i);
            return p;
        }
        p.nsp = f.substr(i, comma - i);  // 含前导 '/'，如 "/admin"
        i     = comma + 1;
    }
    std::string digits;
    while (i < f.size() && f[i] >= '0' && f[i] <= '9') {
        digits.push_back(f[i]);
        ++i;
    }
    if (!digits.empty()) p.ack_id = std::stoll(digits);
    p.body = f.substr(i);
    return p;
}

/// nsp → 帧内片段：主 namespace 省略，其余带尾逗号（"42/admin,..."）
std::string nsp_wire(const std::string& nsp) {
    return (nsp.empty() || nsp == "/") ? std::string{} : nsp + ",";
}

/// 从参数数组的第 from 个元素起取第一个**非占位符**元素（二进制事件/ack 的 meta）。
/// 占位符形态：{"_placeholder":true,"num":k}——真正的二进制在附件帧里。
my::json::Document first_meta_of(const my::json::Json& arr, std::size_t from) {
    for (std::size_t k = from; k < arr.size(); ++k) {
        const auto& e = arr[k];
        const bool is_ph = e.is_object() && e.contains("_placeholder") &&
                           e.at("_placeholder").is_boolean() && e.at("_placeholder").get<bool>();
        if (!is_ph) return my::json::Document(e);
    }
    return {};  // 空 Document
}

/// join/rejoin 的等待状态（nsp_mutex 下；接收线程 resolve，join() 等待）
struct NspWaiter {
    bool        done = false;
    bool        ok   = false;
    std::string sid;
};

/// 待 ack 的统一回调：(ok, 参数数组, 二进制附件)。文本 ack 附件恒空。
using UnifiedAckCb = std::function<void(bool, const my::json::Document&,
                                        const std::vector<std::vector<std::uint8_t>>&)>;

struct PendingAck {
    UnifiedAckCb                    cb;
    std::chrono::steady_clock::time_point deadline;
};

/// BINARY_EVENT / BINARY_ACK 的附件重组状态（仅接收线程访问）
struct PendingBinary {
    int  count      = 0;    ///< 还差几个二进制帧
    bool is_ack     = false;  ///< true=BINARY_ACK（收齐后 resolve ack）
    std::string nsp;
    long long ack_id = -1;
    std::string json;
    std::vector<std::vector<std::uint8_t>> binaries;
};

}  // namespace

// =============================================================================
//  Client::Impl —— 状态机、接收循环、重连、ack、namespace
// =============================================================================

struct Client::Impl {
    Options     opts;
    std::string ws_url;

    std::unique_ptr<my::http::WsClient> ws;
    std::thread   rx;
    std::atomic<bool> stop_flag{false};            ///< disconnect()/teardown() 置位
    std::atomic<bool> connected{false};
    std::atomic<bool> disconnect_notified{false};  ///< on_disconnect 每个连接周期只触发一次
    std::atomic<bool> reconnecting{false};         ///< 重连进行中（connect() 据此 Busy）
    std::atomic<int>  eio_ping_interval_ms{25000}; ///< 服务端给的心跳周期（诊断用）

    mutable std::mutex  state_mutex;
    std::string         sid;           ///< 主 namespace 的 SIO socket id
    std::thread::id     rx_thread_id;  ///< 接收线程 id（识别"在回调里调 disconnect"）

    std::mutex cb_mutex;
    // nsp → event → handlers（主 namespace 用 "/" 键）
    std::map<std::string, std::map<std::string, std::vector<EventHandler>>> handlers;
    std::map<std::string, std::map<std::string, std::vector<BinaryEventHandler>>> binary_handlers;
    AnyEventHandler                          on_any_cb;
    std::function<void()>                    on_connect_cb;
    std::function<void()>                    on_disconnect_cb;
    std::function<void(int)>                 on_reconnecting_cb;
    std::function<void(const std::string&)>  on_error_cb;

    // ---- P2: namespace 状态（nsp_mutex 下；mutable：is_joined 等 const 方法要加锁） ----
    mutable std::mutex            nsp_mutex;
    std::condition_variable       nsp_cv;
    std::set<std::string>         joined_nsps;   ///< 已加入的 namespace（主连接后含 "/"）
    std::map<std::string, std::string> nsp_sids;  ///< nsp → sid
    std::map<std::string, NspWaiter>   nsp_waiters;  ///< 等待中的 join/rejoin

    // ---- ack（按 (nsp, id) 键；per-nsp id 计数，同 socket.io JS 的 per-socket 语义） ----
    std::mutex                 ack_mutex;
    std::map<std::pair<std::string, long long>, PendingAck> pending_acks;
    std::map<std::string, long long> nsp_ack_ids;  ///< nsp → 下一个 id
    std::mt19937               rng;  ///< 仅接收线程使用（退避抖动）

    // ---- P2: 二进制附件重组（仅接收线程访问，无需加锁） ----
    PendingBinary pending_bin;

    // ---------------------------------------------------------------- 小工具

    void set_sid(std::string s) {
        std::lock_guard<std::mutex> g(state_mutex);
        sid = std::move(s);
    }
    std::string get_sid() const {
        std::lock_guard<std::mutex> g(state_mutex);
        return sid;
    }

    /// 协议/回调错误：触发 on_error（若有）+ stderr 留痕。不抛异常、不致命。
    void report_error(const std::string& what) {
        std::function<void(const std::string&)> cb;
        {
            std::lock_guard<std::mutex> g(cb_mutex);
            cb = on_error_cb;
        }
        if (cb) {
            try {
                cb(what);
            } catch (const std::exception& e) {
                std::fprintf(stderr, "[my_cpp_libs] socketio on_error 回调抛异常: %s\n", e.what());
            } catch (...) {
                std::fprintf(stderr, "[my_cpp_libs] socketio on_error 回调抛未知异常\n");
            }
        }
        std::fprintf(stderr, "[my_cpp_libs] socketio: %s\n", what.c_str());
    }

    void fire_connect() {
        std::function<void()> cb;
        {
            std::lock_guard<std::mutex> g(cb_mutex);
            cb = on_connect_cb;
        }
        if (cb) {
            try {
                cb();
            } catch (const std::exception& e) {
                report_error(std::string("on_connect 回调抛异常: ") + e.what());
            } catch (...) {
                report_error("on_connect 回调抛未知异常");
            }
        }
    }

    void fire_disconnect() {
        // exchange 保证每个连接周期只触发一次（重连成功后会复位）
        if (!disconnect_notified.exchange(true)) {
            std::function<void()> cb;
            {
                std::lock_guard<std::mutex> g(cb_mutex);
                cb = on_disconnect_cb;
            }
            if (cb) {
                try {
                    cb();
                } catch (const std::exception& e) {
                    report_error(std::string("on_disconnect 回调抛异常: ") + e.what());
                } catch (...) {
                    report_error("on_disconnect 回调抛未知异常");
                }
            }
        }
    }

    void fire_reconnecting(int attempt) {
        std::function<void(int)> cb;
        {
            std::lock_guard<std::mutex> g(cb_mutex);
            cb = on_reconnecting_cb;
        }
        if (cb) {
            try {
                cb(attempt);
            } catch (const std::exception& e) {
                report_error(std::string("on_reconnecting 回调抛异常: ") + e.what());
            } catch (...) {
                report_error("on_reconnecting 回调抛未知异常");
            }
        }
    }

    /// connect() 中途失败时的清理：关 WS、收线程、复位状态（不触发 on_disconnect——
    /// 连接从未成功建立过）。
    void teardown() {
        stop_flag.store(true);
        if (ws) {
            (void)ws->close(1000, "connect failed");
            ws.reset();
        }
        if (rx.joinable()) rx.join();
        connected.store(false);
    }

    // ---------------------------------------------------------------- 握手

    /// 完整握手：WS Upgrade → EIO open → CONNECT → 等确认。
    /// 成功时 ws_out 持有已连接客户端、sid 已更新、"/" 记入 joined_nsps；
    /// 失败返回带原因的 Status。**调用方保证单读者**：connect()（用户线程，rx 未启动）
    /// 或接收线程（重连）。
    /// 发一个二进制附件帧。EIO=4：附件帧 = 裸字节；EIO=3：附件是独立 EIO
    /// message 包，帧首要带类型字节 0x04（engine.io-parser 2.x 的 encodeBuffer
    /// 把 packets.message 写在帧首）。两个 emit_binary* 入口共用。
    Status send_attachment(const std::vector<std::uint8_t>& binary) {
        if (!ws) return Status(Errc::RuntimeError, "未连接");
        if (opts.eio_version == 3) {
            std::vector<std::uint8_t> framed;
            framed.reserve(binary.size() + 1);
            framed.push_back(0x04);  // EIO message
            framed.insert(framed.end(), binary.begin(), binary.end());
            return ws->send_binary(framed.data(), framed.size());
        }
        return ws->send_binary(binary.data(), binary.size());
    }

    Status do_handshake(std::unique_ptr<my::http::WsClient>& ws_out) {
        my::http::WsClientOptions wopts;
        wopts.url                = ws_url;
        wopts.headers            = opts.headers;
        wopts.connect_timeout_ms = opts.connect_timeout_ms;
        wopts.ca_bundle          = opts.ca_bundle;
        wopts.verify_hostname    = opts.verify_hostname;
        // 局部名用 made 而不是 ws：避免遮蔽成员 Impl::ws（MSVC C4458）
        auto made = my::http::WsClient::create(wopts);
        if (!made) return made.status();

        const auto deadline = std::chrono::steady_clock::now() +
                              std::chrono::milliseconds(opts.connect_timeout_ms);

        // ---- 1) EIO open：第一帧必须是 0{...} ----
        std::string open_payload;
        bool        got_open = false;
        while (std::chrono::steady_clock::now() < deadline) {
            auto m = made->receive(250);
            if (!m) {
                if (m.status().code() == Errc::Timeout) continue;
                (void)made->close(1000, "handshake failed");
                return Status(Errc::IoError, "读取 EIO open 帧失败: " + m.status().to_string());
            }
            if (m.value().binary) {
                report_error("握手期间收到二进制帧，已忽略");
                continue;
            }
            const std::string& f = m.value().data;
            if (f.empty()) continue;
            if (f[0] == '0') {
                open_payload = f.substr(1);
                got_open     = true;
                break;
            }
            if (f == "2probe") { (void)made->send_text("3probe"); continue; }
            if (f == "2")      { (void)made->send_text("3"); continue; }
            report_error("EIO 握手期间收到意外帧: " + shorten(f, 80));
        }
        if (!got_open) {
            (void)made->close(1000, "handshake failed");
            return Status(Errc::Timeout,
                          "未在 " + std::to_string(opts.connect_timeout_ms) + "ms 内收到 EIO open 帧");
        }
        if (!open_payload.empty()) {
            if (auto d = my::json::Document::parse(open_payload)) {
                const std::string eio_sid = d.value().get_or<std::string>("sid", "");
                if (!eio_sid.empty()) set_sid(eio_sid);
                if (auto pi = d.value().get<int>("pingInterval")) {
                    eio_ping_interval_ms.store(pi.value());
                }
            }
        }

        // ---- 2) 发 CONNECT（40；配了鉴权就带上载荷） ----
        std::string connect_frame = "40";
        connect_frame += opts.auth_json;
        if (auto st = made->send_text(connect_frame); !st) {
            (void)made->close(1000, "handshake failed");
            return Status(Errc::IoError, "发送 CONNECT 失败: " + st.to_string());
        }

        // ---- 3) 等 CONNECT 确认（40{...}）或拒绝（44{...}） ----
        bool        acked      = false;
        std::string reject_msg;
        while (std::chrono::steady_clock::now() < deadline && !acked && reject_msg.empty()) {
            auto m = made->receive(250);
            if (!m) {
                if (m.status().code() == Errc::Timeout) continue;
                (void)made->close(1000, "handshake failed");
                return Status(Errc::IoError,
                              "等待 CONNECT 确认期间连接断开: " + m.status().to_string());
            }
            if (m.value().binary) continue;
            const std::string& f = m.value().data;
            if (f == "2probe") { (void)made->send_text("3probe"); continue; }
            if (f == "2")      { (void)made->send_text("3"); continue; }
            if (f.size() >= 2 && f[0] == '4') {
                if (f[1] == '0') {
                    if (f.size() > 2) {
                        if (auto d = my::json::Document::parse(f.substr(2))) {
                            const std::string sio_sid = d.value().get_or<std::string>("sid", "");
                            if (!sio_sid.empty()) set_sid(sio_sid);  // SIO sid 优先
                        }
                    }
                    acked = true;
                } else if (f[1] == '4') {
                    reject_msg = "服务端拒绝连接";
                    if (auto d = my::json::Document::parse(f.size() > 2 ? f.substr(2) : "")) {
                        const std::string msg = d.value().get_or<std::string>("message", "");
                        if (!msg.empty()) reject_msg += ": " + msg;
                    }
                }
                continue;
            }
            report_error("等待 CONNECT 确认期间收到意外帧: " + shorten(f, 80));
        }
        if (!reject_msg.empty()) {
            (void)made->close(1000, "handshake refused");
            return Status(Errc::RuntimeError, reject_msg);
        }
        if (!acked) {
            (void)made->close(1000, "handshake failed");
            return Status(Errc::Timeout,
                          "未在 " + std::to_string(opts.connect_timeout_ms) + "ms 内收到 CONNECT 确认");
        }
        {
            std::lock_guard<std::mutex> g(nsp_mutex);
            joined_nsps.insert("/");  // 主 namespace 随连接加入（重连时不覆盖其他 nsp）
        }
        ws_out = std::make_unique<my::http::WsClient>(std::move(made.value()));
        return Ok();
    }

    /// 重连一次：重建 ws + 完整握手。成功置 connected（调用方随后复位
    /// disconnect_notified 并触发 on_connect）。失败静默（由调用方退避重试）。
    bool try_reconnect() {
        std::unique_ptr<my::http::WsClient> fresh;
        if (auto st = do_handshake(fresh); st) {
            ws = std::move(fresh);
            connected.store(true);
            return true;
        }
        return false;
    }

    /// 指数退避 + 等量抖动（[delay/2, delay]），50ms 粒度可被 stop_flag 打断。
    /// 返回 false = 等待期间被 stop_flag 打断。
    bool sleep_backoff_interruptible(int attempt) {
        long long base = opts.reconnect_delay_ms > 0 ? opts.reconnect_delay_ms : 1000;
        long long cap  = opts.reconnect_max_backoff_ms > 0 ? opts.reconnect_max_backoff_ms : 30000;
        long long delay = base;
        for (int i = 1; i < attempt && delay < cap; ++i) delay *= 2;
        if (delay > cap) delay = cap;

        std::uniform_int_distribution<long long> dist(delay / 2, delay);
        const long long target = dist(rng);  // rng 仅接收线程使用

        long long elapsed = 0;
        while (elapsed < target) {
            if (stop_flag.load(std::memory_order_relaxed)) return false;
            const long long ms = std::min<long long>(target - elapsed, 50);
            std::this_thread::sleep_for(std::chrono::milliseconds(ms));
            elapsed += ms;
        }
        return !stop_flag.load(std::memory_order_relaxed);
    }

    // ---------------------------------------------------------------- ack

    /// per-nsp 递增 ack id（同 socket.io JS 的 per-socket 计数语义）。
    long long next_ack_id(const std::string& nsp) {
        std::lock_guard<std::mutex> g(ack_mutex);
        long long& c = nsp_ack_ids[nsp];
        if (c == 0) c = 1;
        return c++;
    }

    /// 登记一个待 ack（**发送前**调用：服务端可能快过登记，先登记后发送才不漏）。
    void register_ack(const std::string& nsp, long long id, UnifiedAckCb cb, int timeout_ms) {
        std::lock_guard<std::mutex> g(ack_mutex);
        pending_acks[{nsp, id}] = PendingAck{std::move(cb),
                                             std::chrono::steady_clock::now() +
                                                 std::chrono::milliseconds(timeout_ms)};
    }
    void erase_ack(const std::string& nsp, long long id) {
        std::lock_guard<std::mutex> g(ack_mutex);
        pending_acks.erase({nsp, id});
    }
    /// 收到 43<id>[args] / 46<id>[...]+附件：触发对应回调（ok=true）。迟到的 ack 静默丢弃。
    void resolve_ack(const std::string& nsp, long long id, const my::json::Document& args_doc,
                     const std::vector<std::vector<std::uint8_t>>& binaries) {
        UnifiedAckCb cb;
        {
            std::lock_guard<std::mutex> g(ack_mutex);
            const auto it = pending_acks.find({nsp, id});
            if (it == pending_acks.end()) return;
            cb = it->second.cb;
            pending_acks.erase(it);
        }
        try {
            cb(true, args_doc, binaries);
        } catch (const std::exception& e) {
            report_error(std::string("ack 回调抛异常: ") + e.what());
        } catch (...) {
            report_error("ack 回调抛未知异常");
        }
    }
    /// 到期未 ack → cb(false, 空, 空)。在接收线程每次迭代调用（粒度 ≈ 读片 250ms）。
    void check_ack_deadlines() {
        std::vector<UnifiedAckCb> expired;
        {
            std::lock_guard<std::mutex> g(ack_mutex);
            const auto now = std::chrono::steady_clock::now();
            for (auto it = pending_acks.begin(); it != pending_acks.end();) {
                if (it->second.deadline <= now) {
                    expired.push_back(it->second.cb);
                    it = pending_acks.erase(it);
                } else {
                    ++it;
                }
            }
        }
        for (auto& cb : expired) {
            if (!cb) continue;
            try {
                cb(false, my::json::Document(), {});
            } catch (const std::exception& e) {
                report_error(std::string("ack 超时回调抛异常: ") + e.what());
            } catch (...) {
                report_error("ack 超时回调抛未知异常");
            }
        }
    }
    /// disconnect()/析构：静默取消全部未完成 ack（不回调，同 socket.io JS 语义）。
    void cancel_acks() {
        std::lock_guard<std::mutex> g(ack_mutex);
        pending_acks.clear();
    }

    // ---------------------------------------------------------------- namespace

    bool is_joined(const std::string& nsp) const {
        std::lock_guard<std::mutex> g(nsp_mutex);
        return joined_nsps.count(nsp) > 0;
    }

    /// 接收线程：收到 40/nsp 确认 → resolve join/rejoin 的 waiter + 记录 sid/joined。
    void resolve_nsp_join(const std::string& nsp, const std::string& body) {
        std::string ns_sid;
        if (!body.empty()) {
            if (auto d = my::json::Document::parse(body)) {
                ns_sid = d.value().get_or<std::string>("sid", "");
            }
        }
        {
            std::lock_guard<std::mutex> g(nsp_mutex);
            const auto it = nsp_waiters.find(nsp);
            if (it != nsp_waiters.end()) {
                it->second.done = true;
                it->second.ok   = true;
                if (!ns_sid.empty()) it->second.sid = ns_sid;
            }
            joined_nsps.insert(nsp);
            if (!ns_sid.empty()) nsp_sids[nsp] = ns_sid;
        }
        nsp_cv.notify_all();
    }

    /// 接收线程：收到 44/nsp（CONNECT_ERROR）→ waiter 标记失败 + 移出 joined。
    void fail_nsp_join(const std::string& nsp) {
        {
            std::lock_guard<std::mutex> g(nsp_mutex);
            const auto it = nsp_waiters.find(nsp);
            if (it != nsp_waiters.end()) {
                it->second.done = true;
                it->second.ok   = false;
            }
            joined_nsps.erase(nsp);
            nsp_sids.erase(nsp);
        }
        nsp_cv.notify_all();
        report_error("namespace " + nsp + " 连接被服务端拒绝");
    }

    /// 重连成功后重新加入所有已记录的 namespace（非阻塞：发 40/nsp + 登记 waiter，
    /// ack 由接收线程 resolve）。connect() 首次连接时 joined 只有 "/" → 无操作。
    void rejoin_namespaces() {
        std::vector<std::string> nsps;
        {
            std::lock_guard<std::mutex> g(nsp_mutex);
            for (const auto& n : joined_nsps) {
                if (n != "/") nsps.push_back(n);
            }
        }
        for (const auto& n : nsps) {
            {
                std::lock_guard<std::mutex> g(nsp_mutex);
                nsp_waiters[n] = NspWaiter{};  // 覆盖旧 waiter（多次重连不堆积）
            }
            (void)ws->send_text("40" + n);
        }
    }

    /// disconnect()：唤醒所有等待中的 join/rejoin waiter（ok=false），
    /// 避免 join() 一直等到超时。joined_nsps 保留（重连后自动 rejoin）。
    void cancel_nsp_waiters() {
        {
            std::lock_guard<std::mutex> g(nsp_mutex);
            for (auto& kv : nsp_waiters) {
                kv.second.done = true;
                kv.second.ok   = false;
            }
        }
        nsp_cv.notify_all();
    }

    // ---------------------------------------------------------------- 帧处理

    /// 处理一帧。返回 false = 连接已结束（对端关闭），读循环应退出。
    bool handle_frame(const std::string& f) {
        if (f.empty()) return true;
        switch (f[0]) {
            case '1':  // Engine.IO close
                return false;
            case '2':  // Engine.IO ping（必须立刻回 pong，否则服务端踢人）
                if (f == "2probe") {
                    (void)ws->send_text("3probe");
                } else {
                    (void)ws->send_text("3");
                }
                return true;
            case '3':  // Engine.IO pong（我们没主动 ping，出现即忽略）
                return true;
            case '0':  // open 重复出现：忽略
                return true;
            case '5':
            case '6':  // upgrade / noop：直连 WS 用不到
                return true;
            case '4': {  // Engine.IO message → Socket.IO 包
                if (f.size() < 2) {
                    report_error("收到截断的 EIO message 帧");
                    return true;
                }
                const SioPacket   p   = split_sio_packet(f);
                const std::string nsp = p.nsp.empty() ? "/" : p.nsp;
                switch (p.type) {
                    case '0':  // CONNECT 确认
                        if (nsp != "/") resolve_nsp_join(nsp, p.body);
                        // 主 namespace 的确认由 do_handshake 同步消费，这里是重复/迟到：忽略
                        return true;
                    case '1':  // DISCONNECT
                        if (nsp != "/") {
                            // 服务端主动断开某个 namespace：移出 joined（连接本身还在）
                            {
                                std::lock_guard<std::mutex> g(nsp_mutex);
                                joined_nsps.erase(nsp);
                                nsp_sids.erase(nsp);
                            }
                            report_error("namespace " + nsp + " 被服务端断开");
                            return true;
                        }
                        return false;  // 主 namespace 断开 = 连接结束
                    case '2': {  // EVENT（可能带服务端 ack 请求 id）
                        if (p.ack_id >= 0) {
                            // 服务端要求 ack：自动回一个空 ack，否则服务端回调挂死
                            (void)ws->send_text(
                                "43" + nsp_wire(nsp) + std::to_string(p.ack_id) + "[]");
                        }
                        auto ev = parse_event(p.body);
                        if (!ev) {
                            report_error("畸形 EVENT 帧: " + ev.status().to_string());
                            return true;
                        }
                        dispatch_event(nsp, ev.value().first, ev.value().second);
                        return true;
                    }
                    case '3': {  // ACK：43<nsp,><id>[args]
                        if (p.ack_id < 0) {
                            report_error("ACK 帧缺少 ack id，已忽略");
                            return true;
                        }
                        my::json::Document args;
                        if (auto d = my::json::Document::parse(p.body)) {
                            args = std::move(d.value());
                        } else {
                            report_error("ACK 帧 JSON 解析失败: " + shorten(p.body, 80));
                        }
                        resolve_ack(nsp, p.ack_id, std::move(args), {});
                        return true;
                    }
                    case '4':  // CONNECT_ERROR
                        if (nsp != "/") {
                            fail_nsp_join(nsp);
                        } else {
                            report_error("连接建立后收到 CONNECT_ERROR: " + shorten(p.body, 120));
                        }
                        return true;
                    case '5':  // BINARY_EVENT
                        return handle_binary_event(f);
                    case '6':  // BINARY_ACK
                        return handle_binary_ack(f);
                    default:
                        report_error(std::string("未知 Socket.IO 包类型: ") + p.type);
                        return true;
                }
            }
            default:
                report_error("未知帧: " + shorten(f, 80));
                return true;
        }
    }

    /// BINARY_EVENT：<#>-[<nsp,>][<id>]<JSON>（P2：主/任意 nsp；服务端带 ack id
    /// 时收齐附件派发后自动回空 ack）。置重组状态，rx 循环收齐附件帧后派发。
    bool handle_binary_event(const std::string& f) {
        std::size_t i = 2;  // 跳过 "45"
        std::string digits;
        while (i < f.size() && f[i] >= '0' && f[i] <= '9') {
            digits.push_back(f[i]);
            ++i;
        }
        if (i >= f.size() || f[i] != '-') {
            report_error("BINARY_EVENT 帧缺少附件数分隔符 '-'，已忽略: " + shorten(f, 80));
            return true;
        }
        const int n = digits.empty() ? 0 : std::stoi(digits);
        if (n <= 0) {
            report_error("BINARY_EVENT 附件数为 0（无意义），已忽略");
            return true;
        }
        if (n > 64) {
            report_error("BINARY_EVENT 附件数超过 64 上限，已忽略");
            return true;
        }
        std::string rest = f.substr(i + 1);
        std::string nsp  = "/";
        if (!rest.empty() && rest[0] == '/') {
            const auto comma = rest.find(',');
            if (comma == std::string::npos) {
                report_error("BINARY_EVENT 的 namespace 帧畸形，已忽略");
                return true;
            }
            nsp  = rest.substr(0, comma);
            rest = rest.substr(comma + 1);
        }
        long long bin_ack_id = -1;
        if (!rest.empty() && rest[0] >= '0' && rest[0] <= '9') {
            // 服务端要求 ack 的二进制事件：收齐附件派发后自动回空 ack
            // （43<id>[]）——与文本 EVENT 的自动 ack 同语义，服务端回调不挂死
            std::string id_digits;
            while (!rest.empty() && rest[0] >= '0' && rest[0] <= '9') {
                id_digits.push_back(rest.front());
                rest.erase(rest.begin());
            }
            bin_ack_id = std::stoll(id_digits);
        }
        if (!my::json::Document::parse(rest)) {
            report_error("BINARY_EVENT 的 JSON 解析失败，已忽略");
            return true;
        }
        pending_bin = PendingBinary{n, false, nsp, bin_ack_id, std::move(rest), {}};
        return true;
    }

    /// BINARY_ACK：46<#>-[<nsp,>]<id><JSON>[+附件帧]。收齐后 resolve 对应 ack。
    bool handle_binary_ack(const std::string& f) {
        std::size_t i = 2;  // 跳过 "46"
        std::string digits;
        while (i < f.size() && f[i] >= '0' && f[i] <= '9') {
            digits.push_back(f[i]);
            ++i;
        }
        if (i >= f.size() || f[i] != '-') {
            report_error("BINARY_ACK 帧缺少分隔符 '-'，已忽略: " + shorten(f, 80));
            return true;
        }
        const int n = digits.empty() ? 0 : std::stoi(digits);
        std::string rest = f.substr(i + 1);
        std::string nsp  = "/";
        if (!rest.empty() && rest[0] == '/') {
            const auto comma = rest.find(',');
            if (comma == std::string::npos) {
                report_error("BINARY_ACK 的 namespace 帧畸形，已忽略");
                return true;
            }
            nsp  = rest.substr(0, comma);
            rest = rest.substr(comma + 1);
        }
        std::string id_digits;
        std::size_t j = 0;
        while (j < rest.size() && rest[j] >= '0' && rest[j] <= '9') {
            id_digits.push_back(rest[j]);
            ++j;
        }
        if (id_digits.empty()) {
            report_error("BINARY_ACK 缺少 ack id，已忽略");
            return true;
        }
        const long long id   = std::stoll(id_digits);
        const std::string body = rest.substr(j);
        if (n > 0) {
            if (n > 64 || !my::json::Document::parse(body)) {
                report_error("BINARY_ACK 帧畸形，已忽略");
                return true;
            }
            pending_bin = PendingBinary{n, true, nsp, id, body, {}};
        } else {
            // 0 附件的 BINARY_ACK（罕见）：直接 resolve（meta = 首个非占位符参数）
            my::json::Document meta;
            if (auto d = my::json::Document::parse(body)) {
                meta = first_meta_of(d.value().raw(), 0);
            }
            resolve_ack(nsp, id, std::move(meta), {});
        }
        return true;
    }

    /// BINARY_EVENT 的附件齐了：解析 JSON → 取 meta 与附件 → 派发。
    void dispatch_binary_event(const std::string& nsp, std::string json,
                               std::vector<std::vector<std::uint8_t>> binaries) {
        auto doc = my::json::Document::parse(json);
        if (!doc || !doc.value().is_array() || doc.value().raw().empty()) {
            report_error("BINARY_EVENT 的 JSON 不是非空数组，已丢弃");
            return;
        }
        const auto& arr = doc.value().raw();
        if (!arr[0].is_string()) {
            report_error("BINARY_EVENT 缺事件名（首元素应为字符串），已丢弃");
            return;
        }
        const std::string name = arr[0].get<std::string>();

        // meta = 第一个非占位符参数（v1 忽略其余文本参数）；
        // 附件按到达序传给回调（占位符 num 即其下标，天然对齐）
        const my::json::Document meta = first_meta_of(arr, 1);

        std::vector<BinaryEventHandler> hs;
        {
            std::lock_guard<std::mutex> g(cb_mutex);
            const auto it = binary_handlers.find(nsp);
            if (it != binary_handlers.end()) {
                const auto e = it->second.find(name);
                if (e != it->second.end()) hs = e->second;
            }
        }
        for (auto& h : hs) {
            if (!h) continue;
            try {
                h(meta, binaries);
            } catch (const std::exception& e) {
                report_error("二进制 handler 抛异常 (" + name + "): " + e.what());
            } catch (...) {
                report_error("二进制 handler 抛未知异常 (" + name + ")");
            }
        }
    }

    /// 派发事件：先复制回调再调用（handler 里重新注册 on() 不会死锁）。
    /// 回调跑在接收线程上。
    void dispatch_event(const std::string& nsp, const std::string& name,
                        const my::json::Document& args) {
        std::vector<EventHandler> hs;
        {
            std::lock_guard<std::mutex> g(cb_mutex);
            const auto it = handlers.find(nsp);
            if (it != handlers.end()) {
                const auto e = it->second.find(name);
                if (e != it->second.end()) hs = e->second;
            }
        }
        for (auto& h : hs) {
            if (!h) continue;
            try {
                h(args);
            } catch (const std::exception& e) {
                report_error("事件 handler 抛异常 (" + name + "): " + e.what());
            } catch (...) {
                report_error("事件 handler 抛未知异常 (" + name + ")");
            }
        }
        AnyEventHandler any;
        {
            std::lock_guard<std::mutex> g(cb_mutex);
            any = on_any_cb;
        }
        if (any) {
            try {
                any(name, args);
            } catch (const std::exception& e) {
                report_error(std::string("on_any handler 抛异常: ") + e.what());
            } catch (...) {
                report_error("on_any handler 抛未知异常");
            }
        }
    }

    // ---------------------------------------------------------------- 接收循环

    /// 读当前连接的帧直到断开。返回 true = 连接已下；false = stop_flag 生效。
    bool read_session() {
        while (!stop_flag.load(std::memory_order_relaxed)) {
            check_ack_deadlines();  // 每次迭代都查（粒度 ≈ 250ms 或更快）
            auto m = ws->receive(250);
            if (!m) {
                const auto st = m.status();
                if (st.code() == Errc::Timeout) continue;
                return true;  // 连接断开
            }
            if (m.value().binary) {
                if (pending_bin.count > 0) {
                    // BINARY_EVENT/BINARY_ACK 的附件：socket.io 保证文本帧之后
                    // 紧跟全部附件帧（按序）。EIO=3 里附件是独立 EIO message 包，
                    // 帧首要带类型字节 0x04——剥掉；其它类型 = 协议异常。
                    const std::string& bin = m.value().data;
                    if (opts.eio_version == 3) {
                        if (bin.empty() || bin[0] != '\x04') {
                            report_error("EIO=3 二进制附件帧类型字节异常（期望 0x04），已中止重组");
                            pending_bin = PendingBinary{};
                            continue;
                        }
                        pending_bin.binaries.emplace_back(bin.begin() + 1, bin.end());
                    } else {
                        pending_bin.binaries.emplace_back(bin.begin(), bin.end());
                    }
                    if (--pending_bin.count == 0) {
                        if (pending_bin.is_ack) {
                            // BINARY_ACK：meta = 首个非占位符参数，附件 = binaries
                            my::json::Document meta;
                            if (auto d = my::json::Document::parse(pending_bin.json)) {
                                meta = first_meta_of(d.value().raw(), 0);
                            }
                            resolve_ack(pending_bin.nsp, pending_bin.ack_id, std::move(meta),
                                        std::move(pending_bin.binaries));
                        } else {
                            dispatch_binary_event(pending_bin.nsp, std::move(pending_bin.json),
                                                  std::move(pending_bin.binaries));
                            if (pending_bin.ack_id >= 0) {
                                // 带 ack 的服务端二进制事件：派发后自动回空 ack
                                (void)ws->send_text("43" + nsp_wire(pending_bin.nsp) +
                                                    std::to_string(pending_bin.ack_id) + "[]");
                            }
                        }
                        pending_bin = PendingBinary{};
                    }
                } else {
                    report_error("收到无主二进制帧（不在 BINARY_EVENT/BINARY_ACK 重组中），已忽略");
                }
                continue;
            }
            if (pending_bin.count > 0) {
                // 重组期间收到文本帧 = 协议异常（socket.io 不会这样发）：
                // 中止重组，该文本帧按正常流程处理
                report_error("二进制附件重组期间收到文本帧（协议异常），已中止重组");
                pending_bin = PendingBinary{};
            }
            if (!handle_frame(m.value().data)) return true;  // 对端关闭
        }
        return false;  // stop_flag
    }

    /// 接收线程主体：唯一读者，贯穿连接生命周期（含重连——不 spawn 新线程）。
    void run_receive_loop() {
        {
            std::lock_guard<std::mutex> g(state_mutex);
            rx_thread_id = std::this_thread::get_id();
        }
        while (!stop_flag.load(std::memory_order_relaxed)) {
            if (!ws) return;  // 防御：正常路径 ws 恒非空（connect/重连保证）

            const bool down = read_session();
            if (stop_flag.load(std::memory_order_relaxed)) return;
            if (!down) return;

            connected.store(false);
            fire_disconnect();
            if (!opts.auto_reconnect) return;

            // ---- 自动重连状态机（同线程；成功则回到顶部用新 ws 继续读） ----
            reconnecting.store(true);
            int  attempt = 0;
            bool ok      = false;
            while (!stop_flag.load(std::memory_order_relaxed)) {
                ++attempt;
                fire_reconnecting(attempt);
                if (!sleep_backoff_interruptible(attempt)) {
                    reconnecting.store(false);
                    return;  // 等待期间被 disconnect()
                }
                if (stop_flag.load(std::memory_order_relaxed)) {
                    reconnecting.store(false);
                    return;
                }
                if (try_reconnect()) {
                    ok = true;
                    break;
                }
            }
            reconnecting.store(false);
            if (!ok) return;  // stop_flag 退出

            rejoin_namespaces();          // 重新加入已记录的 namespace（非阻塞）
            disconnect_notified.store(false);  // 新周期：on_disconnect 可再次触发
            fire_connect();
        }
    }
};

// =============================================================================
//  Client 公共接口
// =============================================================================

Client::Client() = default;
Client::~Client() {
    if (impl_) (void)disconnect();
}
Client::Client(Client&&) noexcept = default;
Client& Client::operator=(Client&&) noexcept = default;

Result<Client> Client::create(const Options& options) {
    if (options.path.empty() || options.path.front() != '/') {
        return Status(Errc::InvalidArgument, "path 必须以 '/' 开头: " + options.path);
    }
    auto base = to_ws_base(options.base_url);
    if (!base) return base.status();

    if (!options.auth_json.empty()) {
        auto auth = my::json::Document::parse(options.auth_json);
        if (!auth) {
            return Status(Errc::InvalidArgument,
                          "auth_json 不是合法 JSON: " + auth.status().to_string());
        }
        if (!auth.value().is_object()) {
            return Status(Errc::InvalidArgument, "auth_json 必须是 JSON 对象（如 {\"token\":\"...\"}）");
        }
    }
    if (options.eio_version != 3 && options.eio_version != 4) {
        return Status(Errc::InvalidArgument,
                      "eio_version 只支持 3 或 4（收到 " +
                          std::to_string(options.eio_version) + "）");
    }

    std::string url = base.value() + options.path;
    url += "?EIO=" + std::to_string(options.eio_version) + "&transport=websocket";
    for (const auto& kv : options.query) url += "&" + kv.first + "=" + kv.second;

    Client c;
    c.impl_         = std::make_unique<Impl>();
    c.impl_->opts   = options;
    c.impl_->ws_url = std::move(url);
    return c;
}

Status Client::connect() {
    if (!impl_) return Status(Errc::NotInitialized, "Client 未创建");
    if (impl_->connected.load()) return Ok();  // 幂等
    // 自动重连进行中：接收线程正在重建连接，此时再 connect 会撞车
    if (impl_->reconnecting.load()) {
        return Status(Errc::Busy, "自动重连进行中：等它完成，或先 disconnect()");
    }

    impl_->stop_flag.store(false);
    impl_->disconnect_notified.store(false);

    std::unique_ptr<my::http::WsClient> ws;
    if (auto st = impl_->do_handshake(ws); !st) return st;
    impl_->ws = std::move(ws);
    impl_->connected.store(true);

    impl_->fire_connect();
    impl_->rejoin_namespaces();  // 重连/重入场景：重新加入已记录的 namespace（首次无操作）
    {
        std::lock_guard<std::mutex> g(impl_->state_mutex);
        if (impl_->rx.joinable()) impl_->rx.join();  // 兜底：disconnect() 正常已 join
        impl_->rx = std::thread([p = impl_.get()] { p->run_receive_loop(); });
    }
    return Ok();
}

Status Client::emit_frame(const std::string& nsp, const std::string& event,
                          const my::json::Document* payload,
                          std::vector<my::json::Document>* extra_args, long long ack_id) {
    if (!impl_) return Status(Errc::NotInitialized, "Client 未创建");
    if (event.empty()) return Status(Errc::InvalidArgument, "事件名为空");
    if (!impl_->connected.load()) {
        return Status(Errc::RuntimeError, "未连接（先 connect()，或连接已断开/重连中）");
    }
    if (nsp != "/" && !impl_->is_joined(nsp)) {
        return Status(Errc::RuntimeError, "namespace " + nsp + " 未加入（先 join()）");
    }

    my::json::Json arr = my::json::Json::array();
    arr.push_back(event);
    if (payload != nullptr) arr.push_back(payload->raw());
    if (extra_args != nullptr) {
        for (const auto& a : *extra_args) arr.push_back(a.raw());
    }

    std::string frame = "42" + nsp_wire(nsp);
    if (ack_id >= 0) frame += std::to_string(ack_id);
    frame += arr.dump();

    const auto st = impl_->ws->send_text(frame);
    if (!st) {
        // 发送失败 = 连接已断：状态同步标记，接收线程随后会触发 on_disconnect
        impl_->connected.store(false);
    }
    return st;
}

Status Client::emit(const std::string& event) {
    return emit_frame("/", event, nullptr, nullptr, -1);
}

Status Client::emit(const std::string& event, const my::json::Document& payload) {
    return emit_frame("/", event, &payload, nullptr, -1);
}

Status Client::emit_many(const std::string& event, std::vector<my::json::Document> args) {
    return emit_frame("/", event, nullptr, &args, -1);
}

Status Client::do_emit_with_ack(const std::string& nsp, const std::string& event,
                                const my::json::Document* payload, AckCallback cb,
                                int timeout_ms) {
    if (!impl_) return Status(Errc::NotInitialized, "Client 未创建");
    if (!cb) return Status(Errc::InvalidArgument, "ack 回调为空");
    const long long id = impl_->next_ack_id(nsp);
    impl_->register_ack(nsp, id,
                        [cb = std::move(cb)](bool ok, const my::json::Document& d,
                                             const std::vector<std::vector<std::uint8_t>>&) {
                            cb(ok, d);
                        },
                        timeout_ms);
    auto st = emit_frame(nsp, event, payload, nullptr, id);
    if (!st) impl_->erase_ack(nsp, id);  // 发送失败：清掉登记
    return st;
}

Status Client::emit_with_ack(const std::string& event, const my::json::Document& payload,
                             AckCallback cb, int timeout_ms) {
    return do_emit_with_ack("/", event, &payload, std::move(cb), timeout_ms);
}

Status Client::emit_with_ack(const std::string& event, AckCallback cb, int timeout_ms) {
    return do_emit_with_ack("/", event, nullptr, std::move(cb), timeout_ms);
}

Status Client::emit_binary_impl(const std::string& nsp, const std::string& event,
                                const my::json::Document* meta,
                                const std::vector<std::uint8_t>& binary) {
    if (!impl_) return Status(Errc::NotInitialized, "Client 未创建");
    if (event.empty()) return Status(Errc::InvalidArgument, "事件名为空");
    if (!impl_->connected.load()) {
        return Status(Errc::RuntimeError, "未连接（先 connect()，或连接已断开/重连中）");
    }
    if (nsp != "/" && !impl_->is_joined(nsp)) {
        return Status(Errc::RuntimeError, "namespace " + nsp + " 未加入（先 join()）");
    }
    my::json::Json placeholder = my::json::Json::object();
    placeholder["_placeholder"] = true;
    placeholder["num"]          = 0;
    my::json::Json arr = my::json::Json::array();
    arr.push_back(event);
    if (meta != nullptr) arr.push_back(meta->raw());
    arr.push_back(placeholder);
    // 45 = EIO message(4) + BINARY_EVENT(5)；"1-" = 1 个附件；
    // 文本帧后紧跟二进制帧（socket.io 协议保证顺序）
    const std::string frame = "45" + std::to_string(1) + "-" + nsp_wire(nsp) + arr.dump();
    auto st = impl_->ws->send_text(frame);
    if (!st) {
        impl_->connected.store(false);
        return st;
    }
    st = impl_->send_attachment(binary);
    if (!st) impl_->connected.store(false);
    return st;
}

Status Client::emit_binary(const std::string& event, const std::vector<std::uint8_t>& binary) {
    return emit_binary_impl("/", event, nullptr, binary);
}

Status Client::emit_binary(const std::string& event, const my::json::Document& meta,
                           const std::vector<std::uint8_t>& binary) {
    return emit_binary_impl("/", event, &meta, binary);
}

Status Client::emit_binary_with_ack_impl(const std::string& nsp, const std::string& event,
                                         const my::json::Document* meta,
                                         const std::vector<std::uint8_t>& binary,
                                         BinaryAckCallback cb, int timeout_ms) {
    if (!impl_) return Status(Errc::NotInitialized, "Client 未创建");
    if (event.empty()) return Status(Errc::InvalidArgument, "事件名为空");
    if (!cb) return Status(Errc::InvalidArgument, "二进制 ack 回调为空");
    if (!impl_->connected.load()) {
        return Status(Errc::RuntimeError, "未连接（先 connect()，或连接已断开/重连中）");
    }
    if (nsp != "/" && !impl_->is_joined(nsp)) {
        return Status(Errc::RuntimeError, "namespace " + nsp + " 未加入（先 join()）");
    }
    const long long id = impl_->next_ack_id(nsp);
    // BinaryAckCallback 与统一 ack 回调签名一致，直接存
    impl_->register_ack(nsp, id, std::move(cb), timeout_ms);

    my::json::Json placeholder = my::json::Json::object();
    placeholder["_placeholder"] = true;
    placeholder["num"]          = 0;
    my::json::Json arr = my::json::Json::array();
    arr.push_back(event);
    if (meta != nullptr) arr.push_back(meta->raw());
    arr.push_back(placeholder);
    // 45 + "1-"（1 附件）+ nsp + ack id + JSON；随后紧跟二进制帧
    const std::string frame = "45" + std::to_string(1) + "-" + nsp_wire(nsp) +
                              std::to_string(id) + arr.dump();
    auto st = impl_->ws->send_text(frame);
    if (!st) {
        impl_->erase_ack(nsp, id);
        impl_->connected.store(false);
        return st;
    }
    st = impl_->send_attachment(binary);
    if (!st) {
        impl_->erase_ack(nsp, id);
        impl_->connected.store(false);
    }
    return st;
}

Status Client::emit_binary_with_ack(const std::string& event,
                                    const std::vector<std::uint8_t>& binary,
                                    BinaryAckCallback cb, int timeout_ms) {
    return emit_binary_with_ack_impl("/", event, nullptr, binary, std::move(cb), timeout_ms);
}

Status Client::emit_binary_with_ack(const std::string& event, const my::json::Document& meta,
                                    const std::vector<std::uint8_t>& binary,
                                    BinaryAckCallback cb, int timeout_ms) {
    return emit_binary_with_ack_impl("/", event, &meta, binary, std::move(cb), timeout_ms);
}

void Client::do_on(const std::string& nsp, const std::string& event, EventHandler handler) {
    if (!impl_ || !handler) return;
    std::lock_guard<std::mutex> g(impl_->cb_mutex);
    impl_->handlers[nsp][event].push_back(std::move(handler));
}

void Client::on(const std::string& event, EventHandler handler) {
    do_on("/", event, std::move(handler));
}

void Client::do_on_binary(const std::string& nsp, const std::string& event,
                          BinaryEventHandler handler) {
    if (!impl_ || !handler) return;
    std::lock_guard<std::mutex> g(impl_->cb_mutex);
    impl_->binary_handlers[nsp][event].push_back(std::move(handler));
}

void Client::on_binary(const std::string& event, BinaryEventHandler handler) {
    do_on_binary("/", event, std::move(handler));
}

void Client::on_any(AnyEventHandler handler) {
    if (!impl_) return;
    std::lock_guard<std::mutex> g(impl_->cb_mutex);
    impl_->on_any_cb = std::move(handler);
}

void Client::on_connect(std::function<void()> cb) {
    if (!impl_) return;
    std::lock_guard<std::mutex> g(impl_->cb_mutex);
    impl_->on_connect_cb = std::move(cb);
}

void Client::on_disconnect(std::function<void()> cb) {
    if (!impl_) return;
    std::lock_guard<std::mutex> g(impl_->cb_mutex);
    impl_->on_disconnect_cb = std::move(cb);
}

void Client::on_reconnecting(std::function<void(int attempt)> cb) {
    if (!impl_) return;
    std::lock_guard<std::mutex> g(impl_->cb_mutex);
    impl_->on_reconnecting_cb = std::move(cb);
}

void Client::on_error(std::function<void(const std::string& what)> cb) {
    if (!impl_) return;
    std::lock_guard<std::mutex> g(impl_->cb_mutex);
    impl_->on_error_cb = std::move(cb);
}

// ---------------------------------------------------------------- namespace

Status Client::join(const std::string& nsp) {
    if (!impl_) return Status(Errc::NotInitialized, "Client 未创建");
    if (nsp.size() < 2 || nsp.front() != '/') {
        return Status(Errc::InvalidArgument, "namespace 必须以 '/' 开头且非空: " + nsp);
    }
    if (nsp == "/") return Ok();  // 主 namespace：connect() 时已加入
    if (!impl_->connected.load()) {
        return Status(Errc::RuntimeError, "未连接（先 connect()，或连接已断开/重连中）");
    }
    {
        std::lock_guard<std::mutex> g(impl_->nsp_mutex);
        if (impl_->joined_nsps.count(nsp)) return Ok();  // 幂等
    }

    // 先登记 waiter 再发送：服务端确认可能快过登记（同 ack 的教训）
    {
        std::lock_guard<std::mutex> g(impl_->nsp_mutex);
        impl_->nsp_waiters[nsp] = NspWaiter{};
    }
    auto st = impl_->ws->send_text("40" + nsp);
    if (!st) {
        std::lock_guard<std::mutex> g(impl_->nsp_mutex);
        impl_->nsp_waiters.erase(nsp);
        return st;
    }

    // 等接收线程 resolve（40/nsp 确认 或 44/nsp 拒绝）或超时
    std::unique_lock<std::mutex> lk(impl_->nsp_mutex);
    const bool got = impl_->nsp_cv.wait_for(
        lk, std::chrono::milliseconds(impl_->opts.connect_timeout_ms), [&] {
            const auto it = impl_->nsp_waiters.find(nsp);
            return it != impl_->nsp_waiters.end() && it->second.done;
        });
    if (!got) {
        impl_->nsp_waiters.erase(nsp);
        return Status(Errc::Timeout,
                      "未在 " + std::to_string(impl_->opts.connect_timeout_ms) +
                          "ms 内收到 namespace " + nsp + " 的 CONNECT 确认");
    }
    const bool ok       = impl_->nsp_waiters[nsp].ok;
    const bool already  = impl_->nsp_waiters[nsp].done;  // 恒 true（谓词保证）
    impl_->nsp_waiters.erase(nsp);
    lk.unlock();
    (void)already;
    if (!ok) {
        return Status(Errc::RuntimeError, "namespace " + nsp + " 连接被服务端拒绝");
    }
    return Ok();  // joined/sid 已由 resolve_nsp_join 记录
}

Status Client::leave(const std::string& nsp) {
    if (!impl_) return Status(Errc::NotInitialized, "Client 未创建");
    if (nsp.empty() || nsp == "/") {
        return Status(Errc::InvalidArgument, "主 namespace 请用 disconnect()");
    }
    {
        std::lock_guard<std::mutex> g(impl_->nsp_mutex);
        impl_->joined_nsps.erase(nsp);
        impl_->nsp_sids.erase(nsp);
    }
    if (!impl_->connected.load()) return Ok();  // 未连接：移出名单即可
    return impl_->ws->send_text("41" + nsp);
}

bool Client::namespace_connected(const std::string& nsp) const {
    if (!impl_) return false;
    if (nsp == "/" || nsp.empty()) return impl_->connected.load();
    return impl_->connected.load() && impl_->is_joined(nsp);
}

std::string Client::namespace_sid(const std::string& nsp) const {
    if (!impl_) return {};
    if (nsp == "/" || nsp.empty()) return impl_->get_sid();
    std::lock_guard<std::mutex> g(impl_->nsp_mutex);
    const auto it = impl_->nsp_sids.find(nsp);
    return it != impl_->nsp_sids.end() ? it->second : std::string{};
}

Namespace Client::socket(const std::string& nsp) {
    if (nsp.empty() || nsp.front() != '/') {
        // 非法 nsp：返回一个 parent 为空的无效视图（方法都会报 NotInitialized）
        return Namespace{};
    }
    return Namespace{this, nsp};
}

// ---------------------------------------------------------------- 生命周期

Status Client::disconnect() {
    if (!impl_) return Ok();  // 未创建：幂等成功

    // 在回调（接收线程）里调用：不能 join 自己。置标志让接收线程自行退出。
    bool from_rx = false;
    {
        std::lock_guard<std::mutex> g(impl_->state_mutex);
        from_rx = impl_->rx_thread_id == std::this_thread::get_id();
    }
    if (from_rx) {
        impl_->stop_flag.store(true);
        impl_->connected.store(false);
        impl_->cancel_acks();
        impl_->cancel_nsp_waiters();
        impl_->fire_disconnect();
        return Ok();
    }

    const bool was_connected = impl_->connected.exchange(false);
    impl_->stop_flag.store(true);
    impl_->cancel_acks();        // 静默取消未完成 ack（不回调）
    impl_->cancel_nsp_waiters();  // 唤醒等待中的 join（ok=false）
    if (impl_->ws) {
        // 不变量：was_connected==true ⇒ 接收线程在 read_session（不在重连重建 ws），
        // 这里碰 ws 是安全的（重连路径上 connected==false，走不到这个分支）
        if (was_connected) (void)impl_->ws->send_text("41");  // 尽力通知服务端
        (void)impl_->ws->close(1000, "client disconnect");
    }
    if (impl_->rx.joinable()) impl_->rx.join();
    impl_->ws.reset();
    if (was_connected) impl_->fire_disconnect();
    return Ok();
}

bool Client::connected() const noexcept {
    return impl_ && impl_->connected.load(std::memory_order_relaxed);
}

std::string Client::sid() const {
    return impl_ ? impl_->get_sid() : std::string{};
}

}  // namespace my::socketio
