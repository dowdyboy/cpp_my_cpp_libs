// =============================================================================
//  my::socketio 单元测试
//
//  两层验证：
//   1) 自包含回环：测试二进制内手写一个**最小 EIO+SIO 服务端**——它是客户端
//      实现的独立第二份实现，两者互拍，防止"把同一个误解对称地实现成两边的错"。
//      钉死：线格式（40/42/41/44、ping "2"→pong "3"、probe 变体）、握手时序、
//      鉴权载荷、断连语义、畸形帧容错、超时、并发 emit。
//   2) 真 Node 对拍（socketio_node_*）：对 tests/integration/socketio_fixture.js
//      起的**真 socket.io 服务**跑，用参考实现验证协议理解（含服务端主动 ping
//      时客户端必须自动回 pong 的存活验证、CONNECT 鉴权载荷的线格式）。
//      node / socket.io 不可用时按项目惯例 SKIP（同 serial PTY / 缺 ORT 的模式）。
// =============================================================================

#include "my_cpp_libs/http/ws.hpp"
#include "my_cpp_libs/socketio/socketio.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "test_framework.hpp"

MYTEST_SUITE("socketio");

namespace {

using namespace std::chrono_literals;

template <class F>
bool wait_for(F pred, int timeout_ms = 2000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(20ms);
    }
    return pred();
}

// -----------------------------------------------------------------------------
//  最小 EIO+SIO 测试服务端（独立第二实现）
//
//  行为：连接即发 EIO open → 等 CONNECT(40*) → 回 40{sid}（或按开关回 44 拒绝，
//  或按开关不发 open 制造超时）→ 记录客户端**全部文本帧**（线格式断言用）→
//  "echo" 事件回显 → 统计 pong → 支持从测试线程向当前连接注入任意帧。
// -----------------------------------------------------------------------------

struct MiniState {
    std::atomic<bool> running{true};  ///< shutdown() 置 false：handler 循环 ≤200ms 内退出
    std::atomic<int> conn_count{0};
    std::atomic<int> pong_count{0};
    std::atomic<int> conn_serial{0};
    std::atomic<bool> send_connect_error{false};
    std::atomic<bool> silent_open{false};
    std::atomic<bool> eio3{false};  ///< mini 服务端按 EIO=3 工作：客户端二进制附件帧首带 0x04 类型字节

    std::mutex m;
    std::vector<std::string> client_frames;       ///< 客户端发来的全部文本帧
    std::vector<std::vector<std::uint8_t>> client_binaries;  ///< 客户端二进制帧（eio3 模式剥掉类型字节后）
    std::string last_connect_frame;               ///< 最近一条 CONNECT 帧（鉴权断言用）
    std::function<void(const std::string&)> push; ///< 向当前连接注入文本帧（测试线程调用）
    std::function<void(const std::string&)> push_bin;  ///< 向当前连接注入二进制帧（测试线程调用）
    int push_owner = 0;  ///< push 属于哪条连接：旧连接 handler 退出时不能清掉新连接的 push
};

void run_mini_connection(const std::shared_ptr<MiniState>& st, my::http::WsSession& sess) {
    const int id = st->conn_serial.fetch_add(1) + 1;
    st->conn_count.fetch_add(1);

    // 注入通道：handler 线程的 sess 引用；测试线程经 push 调用 send_text
    // （httplib 读/写各有互斥，跨线程 send+receive 安全）
    {
        std::lock_guard<std::mutex> g(st->m);
        st->push       = [&sess](const std::string& f) { (void)sess.send_text(f); };
        st->push_bin   = [&sess](const std::string& b) { (void)sess.send_binary(b.data(), b.size()); };
        st->push_owner = id;
    }

    if (!st->silent_open.load()) {
        (void)sess.send_text("0{\"sid\":\"eio-" + std::to_string(id) +
                             "\",\"pingInterval\":60000,\"pingTimeout\":30000,\"upgrades\":[]}");
    }

    while (st->running.load()) {
        auto m = sess.receive(200);
        if (!m) {
            if (m.status().code() == my::Errc::Timeout) continue;
            break;  // 客户端断开
        }
        if (m.value().binary) {
            // 客户端二进制附件帧：EIO=3 帧首要带类型字节 0x04——剥掉后才记录
            //（缺前缀 = 客户端帧格式错 → 不记录，线格式断言失败）；
            // EIO=4 裸字节照录。两个方向都进 client_binaries
            const std::string& b = m.value().data;
            std::vector<std::uint8_t> payload(b.begin(), b.end());
            if (st->eio3.load()) {
                if (payload.empty() || payload[0] != 0x04) continue;
                payload.erase(payload.begin());
            }
            std::lock_guard<std::mutex> g(st->m);
            st->client_binaries.push_back(std::move(payload));
            continue;
        }
        const std::string& f = m.value().data;
        {
            std::lock_guard<std::mutex> g(st->m);
            st->client_frames.push_back(f);
        }
        if (f == "2probe") { (void)sess.send_text("3probe"); continue; }
        if (f == "2")      { (void)sess.send_text("3"); continue; }
        if (f == "3" || f == "3probe") { st->pong_count.fetch_add(1); continue; }
        if (f.rfind("40", 0) == 0) {
            {
                std::lock_guard<std::mutex> g(st->m);
                st->last_connect_frame = f;
            }
            if (st->send_connect_error.load()) {
                (void)sess.send_text("44{\"message\":\"Not authorized\"}");
            } else {
                (void)sess.send_text("40{\"sid\":\"sio-" + std::to_string(id) + "\"}");
            }
            continue;
        }
        if (f.rfind("42", 0) == 0) {
            // 解析 42[<ack-id>][JSON 数组]（ack-id 可选，P1）
            std::size_t i = 2;
            std::string digits;
            while (i < f.size() && f[i] >= '0' && f[i] <= '9') {
                digits.push_back(f[i]);
                ++i;
            }
            const long long ack_id = digits.empty() ? -1 : std::stoll(digits);
            if (auto doc = my::json::Document::parse(f.substr(i))) {
                const auto& arr = doc.value().raw();
                if (arr.is_array() && arr.size() >= 2 && arr[0].is_string()) {
                    const std::string name = arr[0].get<std::string>();
                    if (name == "echo" && ack_id < 0) {
                        // "echo" 事件回显：42["echo-back",<payload>]
                        (void)sess.send_text("42[\"echo-back\"," + arr[1].dump() + "]");
                    } else if (name == "ackme" && ack_id >= 0) {
                        // P1：应答客户端的 ack 请求 → 43<id>[{"acked":true,"echo":...}]
                        std::string reply = "[{\"acked\":true";
                        if (arr.size() >= 2) reply += ",\"echo\":" + arr[1].dump();
                        reply += "}]";
                        (void)sess.send_text("43" + std::to_string(ack_id) + reply);
                    }
                }
            }
            continue;
        }
        if (f == "41" || f == "1") break;  // SIO disconnect / EIO close
    }

    {
        std::lock_guard<std::mutex> g(st->m);
        // 只清属于自己的 push：自动重连时旧 handler 可能晚于新 handler 退出，
        // 无差别置空会把新连接的注入通道一起清掉（竞态实测过）
        if (st->push_owner == id) {
            st->push     = nullptr;
            st->push_bin = nullptr;
        }
    }
    st->conn_count.fetch_sub(1);
}

struct MiniSioServer {
    std::shared_ptr<MiniState> st = std::make_shared<MiniState>();
    my::http::Server server;

    // make() 按值返回需要移动构造；有用户析构函数时隐式移动被抑制，显式恢复。
    // 声明移动构造又会抑制默认构造——两个都显式恢复。
    // 移动后源对象的 st 为空——shutdown() 里必须判空。
    MiniSioServer() = default;
    MiniSioServer(MiniSioServer&&) = default;

    static my::Result<MiniSioServer> make() {
        MiniSioServer sv;
        const auto st = sv.st;  // handler 捕获 shared_ptr，与 Server 生命周期解耦
        my::http::ServerOptions opt;
        opt.host = "127.0.0.1";
        opt.port = 0;
        auto s = my::http::Server::create(opt);
        if (!s) return s.status();
        sv.server = std::move(s.value());
        if (auto rst = sv.server.web_socket("/socket.io/",
                                            [st](my::http::WsSession& sess) {
                                                run_mini_connection(st, sess);
                                            });
            !rst) {
            return rst;
        }
        if (auto rst = sv.server.listen_async(); !rst) return rst;
        return sv;
    }

    void shutdown() {
        if (st) st->running.store(false);  // 移动后的源对象 st 为空
        server.stop();                     // handler 循环 ≤200ms 内退出，join 不会久等
    }
    ~MiniSioServer() { shutdown(); }

    int port() const { return server.port(); }
};

bool wait_for_frame(const std::shared_ptr<MiniState>& st, const std::string& exact,
                    int timeout_ms = 2000) {
    return wait_for(
        [&] {
            std::lock_guard<std::mutex> g(st->m);
            for (const auto& f : st->client_frames) {
                if (f == exact) return true;
            }
            return false;
        },
        timeout_ms);
}

size_t count_frames_with_prefix(const std::shared_ptr<MiniState>& st, const std::string& prefix) {
    std::lock_guard<std::mutex> g(st->m);
    size_t n = 0;
    for (const auto& f : st->client_frames) {
        if (f.rfind(prefix, 0) == 0) ++n;
    }
    return n;
}

bool push_to_client(const std::shared_ptr<MiniState>& st, const std::string& frame) {
    std::function<void(const std::string&)> fn;
    {
        std::lock_guard<std::mutex> g(st->m);
        fn = st->push;
    }
    if (!fn) return false;
    fn(frame);
    return true;
}

bool push_bin_to_client(const std::shared_ptr<MiniState>& st, const std::string& data) {
    std::function<void(const std::string&)> fn;
    {
        std::lock_guard<std::mutex> g(st->m);
        fn = st->push_bin;
    }
    if (!fn) return false;
    fn(data);
    return true;
}

my::Result<my::socketio::Client> mk_client(int port, const std::string& auth_json = "",
                                           int connect_timeout_ms = 3000) {
    my::socketio::Options o;
    o.base_url          = "http://127.0.0.1:" + std::to_string(port);
    o.auth_json         = auth_json;
    o.connect_timeout_ms = connect_timeout_ms;
    return my::socketio::Client::create(o);
}

/// EIO=3 客户端（对 legacy fixture / mini 服务端的 eio3 模式）
my::Result<my::socketio::Client> mk_client_eio3(int port, int eio_version = 3) {
    my::socketio::Options o;
    o.base_url    = "http://127.0.0.1:" + std::to_string(port);
    o.eio_version = eio_version;
    return my::socketio::Client::create(o);
}

// -----------------------------------------------------------------------------
//  真 Node 服务端的进程夹具
// -----------------------------------------------------------------------------

struct NodeFixture {
    FILE* pipe = nullptr;
    std::string pid_text;
    int actual_port = 0;  // fixture 实际监听端口（OS 分配，从 LISTENING 行解析）

    /// script_name 相对 MYLIB_TEST_INTEGRATION_DIR：默认 v4 fixture；
    /// EIO=3 对拍传 "legacy/legacy_fixture.js"（legacy/ 里钉 socket.io 2.5.1）
    bool start(int hint, const std::string& script_name = "socketio_fixture.js") {
        const std::string script = std::string(MYLIB_TEST_INTEGRATION_DIR) + "/" + script_name;
        const std::string cmd    = "node \"" + script + "\" " + std::to_string(hint) + " 2>&1";
#if defined(_WIN32)
        pipe = _popen(cmd.c_str(), "r");
#else
        pipe = popen(cmd.c_str(), "r");
#endif
        if (!pipe) return false;

        char    buf[512];
        std::string out;
        const auto deadline = std::chrono::steady_clock::now() + 8s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (!std::fgets(buf, sizeof(buf), pipe)) break;  // 进程已退出
            out += buf;
            if (out.find("LISTENING") != std::string::npos) break;
            if (out.find("not recognized") != std::string::npos ||   // node 不在 PATH
                out.find("not found") != std::string::npos ||
                out.find("Cannot find module") != std::string::npos) {  // socket.io 未装
                break;
            }
        }
        if (out.find("LISTENING") == std::string::npos) {
            // 启动失败：不 pclose（node 若还活着会等到 30s 兜底自退），句柄留给
            // 测试进程退出时由 OS 回收；fixture 自带 30s 自退出，不会留孤儿。
            pipe = nullptr;
            return false;
        }
        const auto pos = out.find("LISTENING ");
        std::istringstream iss(out.substr(pos + 10));
        iss >> actual_port >> pid_text;
        return true;
    }

    ~NodeFixture() {
        if (!pipe) return;
        if (!pid_text.empty()) {
#if defined(_WIN32)
            const std::string k = "taskkill /F /PID " + pid_text + " >nul 2>&1";
#else
            const std::string k = "kill " + pid_text + " 2>/dev/null";
#endif
            (void)std::system(k.c_str());
        }
#if defined(_WIN32)
        _pclose(pipe);
#else
        pclose(pipe);
#endif
        pipe = nullptr;
    }
};

}  // namespace

// =============================================================================
//  第一层：自包含回环（最小 EIO+SIO 服务端）
// =============================================================================

MYTEST_CASE(socketio_connect_handshake) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    const auto st = sv.value().st;
    const int port = sv.value().port();

    auto client = mk_client(port);
    CHECK_RESULT(client);
    CHECK_OK(client.value().connect());
    CHECK(client.value().connected());
    CHECK(!client.value().sid().empty());  // CONNECT 确认里的 sio-N

    // 服务端收到的 CONNECT 帧必须恰好是 "40"（主 namespace 无载荷）
    CHECK(wait_for_frame(st, "40"));
    std::lock_guard<std::mutex> g(st->m);
    CHECK_EQ(st->last_connect_frame, std::string("40"));

    // 已连接时重复 connect 幂等
    CHECK_OK(client.value().connect());
    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_emit_wire_format) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    const auto st = sv.value().st;

    auto client = mk_client(sv.value().port());
    CHECK_RESULT(client);
    CHECK_OK(client.value().connect());

    // 带一个参数：42["evt",{"n":1}]（nlohmann 紧凑 dump，键值无空格）
    my::json::Document payload;
    CHECK_OK(payload.set("n", 1));
    CHECK_OK(client.value().emit("evt", payload));
    CHECK(wait_for_frame(st, "42[\"evt\",{\"n\":1}]"));

    // 无参数：42["bare"]（不是 42["bare",null]）
    CHECK_OK(client.value().emit("bare"));
    CHECK(wait_for_frame(st, "42[\"bare\"]"));

    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_receive_event) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    const auto st = sv.value().st;

    auto client = mk_client(sv.value().port());
    CHECK_RESULT(client);
    std::atomic<int> got{0};
    my::json::Document last_args;
    std::mutex lm;
    client.value().on("push", [&](const my::json::Document& args) {
        std::lock_guard<std::mutex> g(lm);
        last_args = args;
        got.fetch_add(1);
    });
    CHECK_OK(client.value().connect());

    // 单参数
    CHECK(push_to_client(st, "42[\"push\",{\"v\":42}]"));
    CHECK(wait_for([&] { return got.load() >= 1; }));
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK(last_args.is_array());
        CHECK_EQ(last_args.size(), 1u);
        const auto& arr = last_args.raw();
        CHECK(arr[0].is_object());
        CHECK_EQ(arr[0].at("v").get<int>(), 42);
    }

    // 多参数：args 数组按线格式原样给到（事件名已剥掉）
    got.store(0);
    CHECK(push_to_client(st, "42[\"push\",1,\"two\",true]"));
    CHECK(wait_for([&] { return got.load() >= 1; }));
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK_EQ(last_args.size(), 3u);
        CHECK_EQ(last_args.raw()[0].get<int>(), 1);
        CHECK_EQ(last_args.raw()[1].get<std::string>(), std::string("two"));
        CHECK_EQ(last_args.raw()[2].get<bool>(), true);
    }

    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_on_any) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    const auto st = sv.value().st;

    auto client = mk_client(sv.value().port());
    CHECK_RESULT(client);
    std::atomic<int> any_count{0};
    std::string      any_name;
    std::mutex       lm;
    client.value().on_any([&](const std::string& event, const my::json::Document&) {
        std::lock_guard<std::mutex> g(lm);
        any_name = event;
        any_count.fetch_add(1);
    });
    CHECK_OK(client.value().connect());

    CHECK(push_to_client(st, "42[\"alpha\",1]"));
    CHECK(push_to_client(st, "42[\"beta\",2]"));  // 没注册具名回调的也进来
    CHECK(wait_for([&] { return any_count.load() >= 2; }));
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK(any_count.load() >= 2);
        CHECK(any_name == "alpha" || any_name == "beta");
    }
    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_ping_pong) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    const auto st = sv.value().st;

    auto client = mk_client(sv.value().port());
    CHECK_RESULT(client);
    CHECK_OK(client.value().connect());

    // 服务端 ping "2" → 客户端必须立刻回 "3"
    CHECK(push_to_client(st, "2"));
    CHECK(wait_for_frame(st, "3"));
    // probe 变体："2probe" → "3probe"
    CHECK(push_to_client(st, "2probe"));
    CHECK(wait_for_frame(st, "3probe"));
    CHECK(wait_for([&] { return st->pong_count.load() >= 2; }));

    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_server_close) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    const auto st = sv.value().st;

    auto client = mk_client(sv.value().port());
    CHECK_RESULT(client);
    std::atomic<bool> disc{false};
    client.value().on_disconnect([&] { disc.store(true); });
    CHECK_OK(client.value().connect());

    // 服务端发 EIO close "1"：客户端必须察觉并触发 on_disconnect（只一次）
    CHECK(push_to_client(st, "1"));
    CHECK(wait_for([&] { return disc.load(); }));
    CHECK(!client.value().connected());

    // 之后 disconnect() 仍幂等成功
    CHECK_OK(client.value().disconnect());
    CHECK_EQ(disc.load(), true);
}

MYTEST_CASE(socketio_client_disconnect) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    const auto st = sv.value().st;

    auto client = mk_client(sv.value().port());
    CHECK_RESULT(client);
    CHECK_OK(client.value().connect());
    CHECK(wait_for([&] { return st->conn_count.load() == 1; }));

    // 主动断开：服务端应看到 SIO DISCONNECT "41"
    CHECK_OK(client.value().disconnect());
    CHECK(wait_for_frame(st, "41"));
    CHECK(!client.value().connected());
    CHECK(wait_for([&] { return st->conn_count.load() == 0; }));

    // 幂等
    CHECK_OK(client.value().disconnect());
}

MYTEST_CASE(socketio_malformed_frames) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    const auto st = sv.value().st;

    auto client = mk_client(sv.value().port());
    CHECK_RESULT(client);
    std::atomic<int> errs{0};
    client.value().on_error([&](const std::string&) { errs.fetch_add(1); });
    CHECK_OK(client.value().connect());

    // 三种畸形帧：未知 EIO 类型 / 截断的 EVENT JSON / 非 JSON 的 EVENT 体
    CHECK(push_to_client(st, "9xyz"));
    CHECK(push_to_client(st, "42[\"x\""));
    CHECK(push_to_client(st, "42notjson"));
    CHECK(wait_for([&] { return errs.load() >= 3; }, 3000));

    // 连接必须活着，后续正常事件照常派发
    CHECK(client.value().connected());
    std::atomic<bool> after{false};
    client.value().on("after", [&](const my::json::Document&) { after.store(true); });
    CHECK(push_to_client(st, "42[\"after\"]"));
    CHECK(wait_for([&] { return after.load(); }));

    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_connect_error) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    sv.value().st->send_connect_error.store(true);

    auto client = mk_client(sv.value().port());
    CHECK_RESULT(client);
    auto st = client.value().connect();
    CHECK(!st);
    CHECK(st.message().find("Not authorized") != std::string::npos);
    CHECK(!client.value().connected());
}

MYTEST_CASE(socketio_connect_timeout) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    sv.value().st->silent_open.store(true);  // 只完成 WS Upgrade，不发 EIO open

    auto client = mk_client(sv.value().port(), "", 400);
    CHECK_RESULT(client);
    auto st = client.value().connect();
    CHECK(!st);
    CHECK_EQ(static_cast<int>(st.code()), static_cast<int>(my::Errc::Timeout));
    CHECK(!client.value().connected());
}

MYTEST_CASE(socketio_auth_json) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    const auto st = sv.value().st;

    // CONNECT 帧必须带上鉴权载荷：40{"token":"abc"}
    auto client = mk_client(sv.value().port(), "{\"token\":\"abc\"}");
    CHECK_RESULT(client);
    CHECK_OK(client.value().connect());
    CHECK(wait_for_frame(st, "40{\"token\":\"abc\"}"));

    (void)client.value().disconnect();

    // 非法 auth_json 在 create 就被拒（fail-closed）
    {
        my::socketio::Options o;
        o.base_url   = "http://127.0.0.1:1";
        o.auth_json  = "[1,2]";  // 不是对象
        auto r = my::socketio::Client::create(o);
        CHECK(!r);
        CHECK_EQ(static_cast<int>(r.status().code()), static_cast<int>(my::Errc::InvalidArgument));
    }
    {
        my::socketio::Options o;
        o.base_url  = "http://127.0.0.1:1";
        o.auth_json = "not-json";
        auto r = my::socketio::Client::create(o);
        CHECK(!r);
    }
    {
        // P1：auto_reconnect 已实现，create 不再拒绝（P0 时这里断言 Unsupported）
        my::socketio::Options o;
        o.base_url       = "http://127.0.0.1:1";
        o.auto_reconnect = true;
        auto r = my::socketio::Client::create(o);
        CHECK_RESULT(r);
    }
}

MYTEST_CASE(socketio_emit_after_disconnect) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);

    auto client = mk_client(sv.value().port());
    CHECK_RESULT(client);
    CHECK_OK(client.value().connect());
    CHECK_OK(client.value().disconnect());

    auto st = client.value().emit("x");
    CHECK(!st);
    CHECK_EQ(static_cast<int>(st.code()), static_cast<int>(my::Errc::RuntimeError));
}

MYTEST_CASE(socketio_rapid_events) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    const auto st = sv.value().st;

    auto client = mk_client(sv.value().port());
    CHECK_RESULT(client);
    CHECK_OK(client.value().connect());

    constexpr int kN = 100;
    for (int i = 0; i < kN; ++i) {
        my::json::Document d;
        CHECK_OK(d.set("i", i));
        CHECK_OK(client.value().emit("rapid", d));
    }
    CHECK(wait_for([&] { return count_frames_with_prefix(st, "42") >= kN; }, 5000));

    // 内容精确匹配：i=0 的帧必须在（client_frames 里还有 CONNECT 的 "40"，
    // 所以不能拿 front() 当第一帧断言）
    CHECK(wait_for_frame(st, "42[\"rapid\",{\"i\":0}]"));
    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_echo_roundtrip) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);

    auto client = mk_client(sv.value().port());
    CHECK_RESULT(client);
    std::atomic<bool> got{false};
    my::json::Document reply;
    std::mutex lm;
    client.value().on("echo-back", [&](const my::json::Document& args) {
        std::lock_guard<std::mutex> g(lm);
        if (args.is_array() && args.size() >= 1) reply = my::json::Document(args.raw()[0]);
        got.store(true);
    });
    CHECK_OK(client.value().connect());

    // 嵌套 + 中文 + 浮点：经服务端 parse→dump 一轮后字段必须不变
    auto payload = my::json::Document::parse(
        "{\"text\":\"信号🚀\",\"arr\":[1,2.5,{\"deep\":true}],\"ok\":false}");
    CHECK_RESULT(payload);
    CHECK_OK(client.value().emit("echo", payload.value()));
    CHECK(wait_for([&] { return got.load(); }, 3000));

    {
        std::lock_guard<std::mutex> g(lm);
        CHECK(reply.is_object());
        CHECK_EQ(reply.get_or<std::string>("text", ""), std::string("信号🚀"));
        CHECK_EQ(reply.get_or<bool>("ok", true), false);
        const auto& arr = reply.raw()["arr"];
        CHECK(arr.is_array());
        CHECK_EQ(arr.size(), 3u);
        CHECK_EQ(arr[0].get<int>(), 1);
        CHECK_NEAR(arr[1].get<double>(), 2.5, 1e-12);
        CHECK_EQ(arr[2]["deep"].get<bool>(), true);
    }
    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_reconnect_manual) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    const auto st = sv.value().st;

    auto client = mk_client(sv.value().port());
    CHECK_RESULT(client);
    CHECK_OK(client.value().connect());
    const std::string sid1 = client.value().sid();
    CHECK(!sid1.empty());
    CHECK_OK(client.value().disconnect());
    CHECK(wait_for([&] { return st->conn_count.load() == 0; }));

    // 手动重连：新会话，收发正常
    CHECK_OK(client.value().connect());
    CHECK(client.value().connected());
    CHECK(!client.value().sid().empty());

    std::atomic<bool> got{false};
    client.value().on("push", [&](const my::json::Document&) { got.store(true); });
    CHECK(push_to_client(st, "42[\"push\",1]"));
    CHECK(wait_for([&] { return got.load(); }));

    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_thread_safety) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    const auto st = sv.value().st;

    auto client = mk_client(sv.value().port());
    CHECK_RESULT(client);
    std::atomic<int> pushed{0};
    client.value().on("push", [&](const my::json::Document&) { pushed.fetch_add(1); });
    CHECK_OK(client.value().connect());

    // 两个线程并发 emit（写侧由 httplib 互斥保护）
    std::thread t1([&] {
        for (int i = 0; i < 50; ++i) {
            my::json::Document d;
            (void)d.set("i", i);
            (void)client.value().emit("t1", d);
        }
    });
    std::thread t2([&] {
        for (int i = 0; i < 50; ++i) {
            my::json::Document d;
            (void)d.set("i", i);
            (void)client.value().emit("t2", d);
        }
    });
    t1.join();
    t2.join();

    // 同时服务端→客户端推事件（读侧唯一读者 = 接收线程）
    for (int i = 0; i < 20; ++i) {
        CHECK(push_to_client(st, "42[\"push\",{\"i\":" + std::to_string(i) + "}]"));
        std::this_thread::sleep_for(10ms);
    }

    CHECK(wait_for([&] { return count_frames_with_prefix(st, "42") >= 100; }, 5000));
    CHECK(wait_for([&] { return pushed.load() >= 20; }, 3000));
    CHECK(client.value().connected());  // 并发之下连接依然健康
    (void)client.value().disconnect();
}

// =============================================================================
//  P2：EIO=3 兼容（socket.io v2/v3 老服务端）——自包含部分
//  线格式差异钉死：握手 EIO 参数、二进制附件帧的 0x04 类型字节（双向）。
//  对真 socket.io 2.5.1 的对拍见本文件末尾的 socketio_node_eio3_*。
// =============================================================================

MYTEST_CASE(socketio_eio_version_validation) {
    // 默认 4 与显式 3 都通过 create 校验（不发起连接）
    {
        my::socketio::Options o;
        o.base_url = "http://127.0.0.1:1";
        auto r = my::socketio::Client::create(o);
        CHECK(static_cast<bool>(r));
    }
    {
        auto r = mk_client_eio3(1, 3);
        CHECK(static_cast<bool>(r));
    }
    // 非法版本在 create 就拒（fail-closed，不留到握手期才报错）
    for (int v : {0, 2, 5, -1}) {
        auto r = mk_client_eio3(1, v);
        CHECK(!static_cast<bool>(r));
        CHECK_EQ(static_cast<int>(r.status().code()),
                 static_cast<int>(my::Errc::InvalidArgument));
    }
}

MYTEST_CASE(socketio_eio3_wire_format) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    const auto st = sv.value().st;
    st->eio3.store(true);  // mini 服务端按 EIO=3 收附件帧（要求 0x04 前缀）

    auto client = mk_client_eio3(sv.value().port(), 3);
    CHECK_RESULT(client);
    CHECK_OK(client.value().connect());

    // ---- 客户端 → 服务端：emit_binary → 文本帧（与 EIO=4 同）+ 带 0x04 前缀的附件帧 ----
    CHECK_OK(client.value().emit_binary("bin_in", std::vector<std::uint8_t>{0xAA, 0xBB}));
    CHECK(wait_for_frame(st, "451-[\"bin_in\",{\"_placeholder\":true,\"num\":0}]"));
    // 附件帧：剥掉 0x04 类型字节后记录（客户端若漏前缀 → 不记录 → 超时失败）
    CHECK(wait_for([&] {
        std::lock_guard<std::mutex> g(st->m);
        return !st->client_binaries.empty();
    }, 3000));
    {
        std::lock_guard<std::mutex> g(st->m);
        CHECK_EQ(st->client_binaries.size(), 1u);
        const std::vector<std::uint8_t> expect = {0xAA, 0xBB};
        CHECK(st->client_binaries.size() == 1 && st->client_binaries[0] == expect);
    }

    // ---- 服务端 → 客户端：451- 文本帧 + 带 0x04 前缀的附件帧 → 剥前缀重组派发 ----
    std::atomic<int> outs{0};
    std::vector<std::vector<std::uint8_t>> out_bytes;
    std::mutex lm;
    client.value().on_binary("bin_out", [&](const my::json::Document&,
                                            const std::vector<std::vector<std::uint8_t>>& b) {
        std::lock_guard<std::mutex> g(lm);
        out_bytes = b;
        outs.fetch_add(1);
    });
    CHECK(push_to_client(st, "451-[\"bin_out\",{\"_placeholder\":true,\"num\":0}]"));
    std::string framed;
    framed.push_back('\x04');  // EIO message 类型字节（EIO=3 附件帧的标志）
    framed.push_back('\xDE');
    framed.push_back('\xAD');
    CHECK(push_bin_to_client(st, framed));
    CHECK(wait_for([&] { return outs.load() >= 1; }, 3000));
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK_EQ(out_bytes.size(), 1u);
        const std::vector<std::uint8_t> expect = {0xDE, 0xAD};
        CHECK(out_bytes.size() == 1 && out_bytes[0] == expect);
    }

    // ---- 协议异常：缺 0x04 类型字节的附件帧 → 报错并中止重组，连接保持活着 ----
    std::atomic<int> errs{0};
    client.value().on_error([&](const std::string&) { errs.fetch_add(1); });
    CHECK(push_to_client(st, "451-[\"bin_bad\",{\"_placeholder\":true,\"num\":0}]"));
    CHECK(push_bin_to_client(st, std::string("\xDE\xAD", 2)));  // 无前缀 = 畸形
    CHECK(wait_for([&] { return errs.load() >= 1; }, 3000));
    CHECK(client.value().connected());

    (void)client.value().disconnect();
}

// =============================================================================
//  第二层：真 Node socket.io 服务端对拍（参考实现）
// =============================================================================

MYTEST_CASE(socketio_node_real) {
    NodeFixture fx;
    if (!fx.start(31234)) {
        MYTEST_SKIP("node 不可用或 fixture 未监听（检查：node 在 PATH；"
                    "cd tests/integration && npm install socket.io）");
    }

    // 端口用 fixture 实际监听的（OS 分配），不硬编码——杜绝 EADDRINUSE flake
    auto client = mk_client(fx.actual_port);
    CHECK_RESULT(client);

    std::atomic<bool> hello{false};
    std::atomic<bool> pong{false};
    int pong_n = -1;  // 写于接收线程、读于 wait_for 之后：原子 store/load 建立顺序
    client.value().on("hello_from_node", [&](const my::json::Document&) { hello.store(true); });
    client.value().on("pong_cpp", [&](const my::json::Document& args) {
        const auto& arr = args.raw();
        if (arr.is_array() && arr.size() >= 1 && arr[0].is_object()) {
            const auto e = arr[0].find("echo");
            if (e != arr[0].end() && e->is_object()) {
                const auto n = e->find("n");
                if (n != e->end() && n->is_number_integer()) pong_n = n->get<int>();
            }
            pong.store(true);
        }
    });

    CHECK_OK(client.value().connect());
    CHECK(wait_for([&] { return hello.load(); }, 3000));  // 服务端→客户端事件

    // 客户端→服务端事件：emit ping_cpp {n:7} → 收 pong_cpp {echo:{n:7}}
    my::json::Document d;
    CHECK_OK(d.set("n", 7));
    CHECK_OK(client.value().emit("ping_cpp", d));
    CHECK(wait_for([&] { return pong.load(); }, 3000));
    CHECK_EQ(pong_n, 7);

    // 存活验证：fixture 的 pingInterval=1500/pingTimeout=8000——客户端若不会
    // 自动回 Engine.IO pong，服务端会在 ~9.5s 后踢人。静置 10s 仍 connected
    // 即证明 pong 路径对真服务端正确。
    std::this_thread::sleep_for(10s);
    CHECK(client.value().connected());

    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_node_auth) {
    NodeFixture fx;
    if (!fx.start(31235)) {
        MYTEST_SKIP("node 不可用或 fixture 未监听（检查：node 在 PATH；"
                    "cd tests/integration && npm install socket.io）");
    }

    // 鉴权载荷走 CONNECT 帧（socket.io v4 标准）：服务端 handshake.auth 必须拿到
    auto client = mk_client(fx.actual_port, "{\"token\":\"t2-secret\"}");
    CHECK_RESULT(client);
    std::atomic<bool> got{false};
    my::json::Document auth_result;
    std::mutex lm;
    client.value().on("auth_result", [&](const my::json::Document& args) {
        std::lock_guard<std::mutex> g(lm);
        if (args.is_array() && args.size() >= 1) auth_result = my::json::Document(args.raw()[0]);
        got.store(true);
    });

    CHECK_OK(client.value().connect());
    CHECK_OK(client.value().emit("auth_echo"));
    CHECK(wait_for([&] { return got.load(); }, 3000));
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK(auth_result.is_object());
        CHECK_EQ(auth_result.get_or<std::string>("token", ""), std::string("t2-secret"));
    }
    (void)client.value().disconnect();
}

// =============================================================================
//  P1：ack / emit_many / 自动重连
// =============================================================================

MYTEST_CASE(socketio_ack_roundtrip) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    const auto st = sv.value().st;

    auto client = mk_client(sv.value().port());
    CHECK_RESULT(client);
    CHECK_OK(client.value().connect());

    my::json::Document payload;
    CHECK_OK(payload.set("n", 1));
    std::atomic<bool> done{false};
    bool              ok_flag   = false;
    my::json::Document reply_doc;
    std::mutex lm;
    auto st2 = client.value().emit_with_ack(
        "ackme", payload,
        [&](bool ok, const my::json::Document& reply) {
            std::lock_guard<std::mutex> g(lm);
            ok_flag = ok;
            reply_doc = reply;
            done.store(true);
        },
        2000);
    CHECK_OK(st2);

    // 客户端帧线格式：42<id>["ackme",{"n":1}]（本连接第一个 ack id = 1）
    CHECK(wait_for_frame(st, "421[\"ackme\",{\"n\":1}]"));
    CHECK(wait_for([&] { return done.load(); }, 2000));
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK(ok_flag);
        CHECK(reply_doc.is_array());
        CHECK_EQ(reply_doc.raw().size(), 1u);
        CHECK_EQ(reply_doc.raw()[0].at("acked").get<bool>(), true);
        CHECK_EQ(reply_doc.raw()[0]["echo"]["n"].get<int>(), 1);
    }
    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_ack_timeout) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);

    auto client = mk_client(sv.value().port());
    CHECK_RESULT(client);
    CHECK_OK(client.value().connect());

    // "nowhere"：服务端不应答 → deadline 必须触发（cb(false)），且连接保持健康
    std::atomic<bool> done{false};
    bool              ok_flag = true;
    auto st2 = client.value().emit_with_ack(
        "nowhere", my::json::Document(),
        [&](bool ok, const my::json::Document&) {
            ok_flag = ok;
            done.store(true);
        },
        250);
    CHECK_OK(st2);
    CHECK(wait_for([&] { return done.load(); }, 1500));
    CHECK(!ok_flag);  // 超时语义：ok=false
    CHECK(client.value().connected());

    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_ack_cancelled_on_disconnect) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);

    auto client = mk_client(sv.value().port());
    CHECK_RESULT(client);
    CHECK_OK(client.value().connect());

    std::atomic<bool> fired{false};
    // 3000ms deadline，但马上 disconnect → 必须被静默取消（不回调，同 socket.io JS 语义）
    auto st2 = client.value().emit_with_ack(
        "nowhere", my::json::Document(),
        [&](bool, const my::json::Document&) { fired.store(true); }, 3000);
    CHECK_OK(st2);

    CHECK_OK(client.value().disconnect());
    std::this_thread::sleep_for(500ms);
    CHECK(!fired.load());  // 取消的 ack 不触发回调
}

MYTEST_CASE(socketio_server_asks_ack) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    const auto st = sv.value().st;

    auto client = mk_client(sv.value().port());
    CHECK_RESULT(client);
    std::atomic<bool> got{false};
    client.value().on("server_evt", [&](const my::json::Document& args) {
        CHECK(args.is_array());
        CHECK_EQ(args.size(), 1u);
        got.store(true);
    });
    CHECK_OK(client.value().connect());

    // 服务端→客户端带 ack 请求的事件：427["server_evt",{"k":1}]
    // 客户端必须自动回 437[]（否则服务端回调挂死），事件本身照常派发
    CHECK(push_to_client(st, "427[\"server_evt\",{\"k\":1}]"));
    CHECK(wait_for([&] { return got.load(); }, 2000));
    CHECK(wait_for_frame(st, "437[]"));

    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_emit_many) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    const auto st = sv.value().st;

    auto client = mk_client(sv.value().port());
    CHECK_RESULT(client);
    CHECK_OK(client.value().connect());

    std::vector<my::json::Document> args;
    args.emplace_back(my::json::Json(1));
    args.emplace_back(my::json::Json("two"));
    args.emplace_back(my::json::Json(true));
    CHECK_OK(client.value().emit_many("multi", args));
    CHECK(wait_for_frame(st, "42[\"multi\",1,\"two\",true]"));

    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_auto_reconnect) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    const auto st = sv.value().st;

    my::socketio::Options o;
    o.base_url           = "http://127.0.0.1:" + std::to_string(sv.value().port());
    o.auto_reconnect     = true;
    o.reconnect_delay_ms = 150;  // 测试用短退避
    auto client = my::socketio::Client::create(o);
    CHECK_RESULT(client);

    std::atomic<int> connects{0}, disconnects{0}, reconnects{0};
    client.value().on_connect([&] { connects.fetch_add(1); });
    client.value().on_disconnect([&] { disconnects.fetch_add(1); });
    client.value().on_reconnecting([&](int) { reconnects.fetch_add(1); });

    CHECK_OK(client.value().connect());
    CHECK_EQ(connects.load(), 1);

    // 服务端主动关闭 → 客户端必须自动重连（同一条接收线程跑重连状态机）
    CHECK(push_to_client(st, "1"));
    CHECK(wait_for([&] { return connects.load() >= 2; }, 4000));
    CHECK_EQ(disconnects.load(), 1);
    CHECK(reconnects.load() >= 1);
    CHECK(client.value().connected());

    // 重连后收发正常（push 指向新连接的会话；等它就绪再推）
    std::atomic<bool> got{false};
    client.value().on("push", [&](const my::json::Document&) { got.store(true); });
    CHECK(wait_for([&] { return push_to_client(st, "42[\"push\",1]"); }, 2000));
    CHECK(wait_for([&] { return got.load(); }, 2000));

    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_auto_reconnect_stop_during_backoff) {
    auto sv = MiniSioServer::make();
    CHECK_RESULT(sv);
    const auto st = sv.value().st;

    my::socketio::Options o;
    o.base_url           = "http://127.0.0.1:" + std::to_string(sv.value().port());
    o.auto_reconnect     = true;
    o.reconnect_delay_ms = 3000;  // 长退避：制造"等待中被 disconnect"的窗口
    auto client = my::socketio::Client::create(o);
    CHECK_RESULT(client);
    std::atomic<int> disconnects{0};
    client.value().on_disconnect([&] { disconnects.fetch_add(1); });
    CHECK_OK(client.value().connect());

    CHECK(push_to_client(st, "1"));
    CHECK(wait_for([&] { return disconnects.load() >= 1; }, 2000));

    // 退避等待中 disconnect()：必须快速返回（50ms 检查粒度），不能挂 3 秒
    const auto t0     = std::chrono::steady_clock::now();
    CHECK_OK(client.value().disconnect());
    const auto elapsed =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
            .count();
    CHECK(elapsed < 1500);

    // 旧连接的服务端 handler 随客户端 ws 关闭而退出
    CHECK(wait_for([&] { return st->conn_count.load() == 0; }, 2000));
}

MYTEST_CASE(socketio_node_ack) {
    NodeFixture fx;
    if (!fx.start(31236)) {
        MYTEST_SKIP("node 不可用或 fixture 未监听（检查：node 在 PATH；"
                    "cd tests/integration && npm install socket.io）");
    }

    // 对真 socket.io 服务验证 ack 线格式（42<id>[...] → 43<id>[...]）
    auto client = mk_client(fx.actual_port);
    CHECK_RESULT(client);
    CHECK_OK(client.value().connect());

    my::json::Document payload;
    CHECK_OK(payload.set("n", 5));
    std::atomic<bool> done{false};
    bool              ok_flag   = false;
    my::json::Document reply_doc;
    std::mutex lm;
    auto st2 = client.value().emit_with_ack(
        "ack_request", payload,
        [&](bool ok, const my::json::Document& reply) {
            std::lock_guard<std::mutex> g(lm);
            ok_flag = ok;
            reply_doc = reply;
            done.store(true);
        },
        3000);
    CHECK_OK(st2);
    CHECK(wait_for([&] { return done.load(); }, 3000));
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK(ok_flag);
        CHECK(reply_doc.is_array());
        CHECK_EQ(reply_doc.raw()[0].at("echo").at("n").get<int>(), 5);
    }
    (void)client.value().disconnect();
}

// =============================================================================
//  P2：二进制事件（对真 Node socket.io 服务，双向）
// =============================================================================

MYTEST_CASE(socketio_node_binary_recv) {
    NodeFixture fx;
    if (!fx.start(31234)) {
        MYTEST_SKIP("node 不可用或 fixture 未监听（检查：node 在 PATH；"
                    "cd tests/integration && npm install socket.io）");
    }
    auto client = mk_client(fx.actual_port);
    CHECK_RESULT(client);

    std::atomic<int> frames{0};
    std::atomic<bool> nometa_got{false};
    my::json::Document last_meta;
    std::vector<std::vector<std::uint8_t>> got_bytes;
    std::vector<std::vector<std::uint8_t>> nometa_bytes;
    std::mutex lm;
    client.value().on_binary(
        "binary_frame",
        [&](const my::json::Document& meta,
            const std::vector<std::vector<std::uint8_t>>& binaries) {
            std::lock_guard<std::mutex> g(lm);
            last_meta = meta;
            got_bytes = binaries;
            frames.fetch_add(1);
        });
    client.value().on_binary(
        "bin_nometa",
        [&](const my::json::Document&, const std::vector<std::vector<std::uint8_t>>& binaries) {
            std::lock_guard<std::mutex> g(lm);
            nometa_bytes = binaries;
            nometa_got.store(true);
        });

    CHECK_OK(client.value().connect());

    // 带 meta 的二进制事件：meta.seq == 1，附件 == DE AD BE EF
    CHECK(wait_for([&] { return frames.load() >= 1; }, 5000));
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK_EQ(last_meta.get_or<int>("seq", -1), 1);
        CHECK_EQ(got_bytes.size(), 1u);
        const std::vector<std::uint8_t> expect = {0xDE, 0xAD, 0xBE, 0xEF};
        CHECK(got_bytes.size() == 1 && got_bytes[0] == expect);
    }

    // 无 meta 的二进制事件：meta 为空，附件 == 01 02
    CHECK(wait_for([&] { return nometa_got.load(); }, 3000));
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK_EQ(nometa_bytes.size(), 1u);
        const std::vector<std::uint8_t> expect = {0x01, 0x02};
        CHECK(nometa_bytes.size() == 1 && nometa_bytes[0] == expect);
    }
    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_node_binary_send) {
    NodeFixture fx;
    if (!fx.start(31234)) {
        MYTEST_SKIP("node 不可用或 fixture 未监听（检查：node 在 PATH；"
                    "cd tests/integration && npm install socket.io）");
    }
    auto client = mk_client(fx.actual_port);
    CHECK_RESULT(client);

    std::atomic<int> outs{0};
    my::json::Document last_meta;
    std::vector<std::vector<std::uint8_t>> out_bytes;
    std::mutex lm;
    client.value().on_binary(
        "bin_out",
        [&](const my::json::Document& meta,
            const std::vector<std::vector<std::uint8_t>>& binaries) {
            std::lock_guard<std::mutex> g(lm);
            last_meta = meta;
            out_bytes = binaries;
            outs.fetch_add(1);
        });
    CHECK_OK(client.value().connect());

    // 带 meta 发送：emit_binary("bin_in", {tag:"cpp"}, {0xAA,0xBB})
    // → fixture 回 bin_out（meta 原样 + 附件末尾追加 0xFF）
    my::json::Document meta;
    CHECK_OK(meta.set("tag", "cpp"));
    const std::vector<std::uint8_t> payload = {0xAA, 0xBB};
    CHECK_OK(client.value().emit_binary("bin_in", meta, payload));
    CHECK(wait_for([&] { return outs.load() >= 1; }, 5000));
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK_EQ(last_meta.get_or<std::string>("echo_meta.tag", ""), std::string("cpp"));
        CHECK_EQ(last_meta.get_or<int>("len", -1), 2);
        const std::vector<std::uint8_t> expect = {0xAA, 0xBB, 0xFF};
        CHECK(out_bytes.size() == 1 && out_bytes[0] == expect);
    }

    // 无 meta 发送：emit_binary("bin_in", {0xCC}) → fixture 兼容（meta = {}）
    (void)client.value().emit_binary("bin_in", std::vector<std::uint8_t>{0xCC});
    CHECK(wait_for([&] { return outs.load() >= 2; }, 5000));
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK(last_meta.is_object());
        // echo_meta 是空对象 → 取不到 tag → 落到默认值
        CHECK_EQ(last_meta.get_or<std::string>("echo_meta.tag", "MISSING"),
                 std::string("MISSING"));
        CHECK_EQ(last_meta.get_or<int>("len", -1), 1);
        const std::vector<std::uint8_t> expect = {0xCC, 0xFF};
        CHECK(out_bytes.size() == 1 && out_bytes[0] == expect);
    }
    (void)client.value().disconnect();
}

// =============================================================================
//  P2：多 namespace + 二进制 ack（对真 Node socket.io 服务）
// =============================================================================

MYTEST_CASE(socketio_node_namespace) {
    NodeFixture fx;
    if (!fx.start(31234)) {
        MYTEST_SKIP("node 不可用或 fixture 未监听（检查：node 在 PATH；"
                    "cd tests/integration && npm install socket.io）");
    }
    auto client = mk_client(fx.actual_port);
    CHECK_RESULT(client);
    CHECK_OK(client.value().connect());

    // 未加入的 namespace：emit 必须被拒（fail-closed，不静默丢弃）
    {
        auto admin0 = client.value().socket("/admin");
        auto st0 = admin0.emit("early", my::json::Document());
        CHECK(!st0);
    }

    std::atomic<bool> hello_admin{false};
    std::atomic<bool> echo_back{false};
    std::atomic<bool> ack_ok{false};
    auto admin = client.value().socket("/admin");
    admin.on("hello_admin", [&](const my::json::Document&) { hello_admin.store(true); });
    admin.on("echo_admin_back", [&](const my::json::Document&) { echo_back.store(true); });

    // join（幂等）+ namespace 状态
    CHECK_OK(client.value().join("/admin"));
    CHECK_OK(client.value().join("/admin"));
    CHECK(client.value().namespace_connected("/admin"));
    CHECK(!client.value().namespace_sid("/admin").empty());
    CHECK(wait_for([&] { return hello_admin.load(); }, 3000));

    // namespace 内 emit + ack
    my::json::Document d;
    CHECK_OK(d.set("v", 7));
    CHECK_OK(admin.emit("echo_admin", d));
    CHECK(wait_for([&] { return echo_back.load(); }, 3000));

    std::atomic<bool> done{false};
    auto st2 = admin.emit_with_ack(
        "echo_admin", d,
        [&](bool ok, const my::json::Document&) {
            ack_ok.store(ok);
            done.store(true);
        },
        3000);
    CHECK_OK(st2);
    CHECK(wait_for([&] { return done.load(); }, 3000));
    CHECK(ack_ok.load());

    // 主 namespace 仍然正常（ping_cpp → pong_cpp）
    std::atomic<bool> pong{false};
    client.value().on("pong_cpp", [&](const my::json::Document&) { pong.store(true); });
    CHECK_OK(client.value().emit("ping_cpp", d));
    CHECK(wait_for([&] { return pong.load(); }, 3000));

    // leave：namespace 状态清掉，主连接不受影响；离开主 namespace 被拒
    CHECK_OK(client.value().leave("/admin"));
    CHECK(!client.value().namespace_connected("/admin"));
    {
        auto st3 = client.value().leave("/");
        CHECK(!st3);
    }

    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_node_namespace_reconnect) {
    NodeFixture fx;
    if (!fx.start(31234)) {
        MYTEST_SKIP("node 不可用或 fixture 未监听（检查：node 在 PATH；"
                    "cd tests/integration && npm install socket.io）");
    }
    my::socketio::Options o;
    o.base_url           = "http://127.0.0.1:" + std::to_string(fx.actual_port);
    o.auto_reconnect     = true;
    o.reconnect_delay_ms = 150;
    auto client = my::socketio::Client::create(o);
    CHECK_RESULT(client);

    std::atomic<int> connects{0};
    client.value().on_connect([&] { connects.fetch_add(1); });
    std::atomic<bool> hello_admin{false};
    std::atomic<bool> echo_back{false};
    auto admin = client.value().socket("/admin");
    admin.on("hello_admin", [&](const my::json::Document&) { hello_admin.store(true); });
    admin.on("echo_admin_back", [&](const my::json::Document&) { echo_back.store(true); });

    CHECK_OK(client.value().connect());
    CHECK_OK(client.value().join("/admin"));
    CHECK(wait_for([&] { return hello_admin.load(); }, 3000));
    CHECK_EQ(connects.load(), 1);

    // 服务端主动关连接 → 自动重连 + namespace 重加入（hello_admin 再次推送）
    hello_admin.store(false);
    echo_back.store(false);
    CHECK_OK(client.value().emit("server_close"));
    CHECK(wait_for([&] { return hello_admin.load(); }, 8000));
    CHECK(client.value().namespace_connected("/admin"));
    CHECK(connects.load() >= 2);

    // 重加入后 namespace 内收发依然正常
    my::json::Document d;
    CHECK_OK(d.set("v", 8));
    CHECK_OK(admin.emit("echo_admin", d));
    CHECK(wait_for([&] { return echo_back.load(); }, 3000));

    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_node_binary_ack) {
    NodeFixture fx;
    if (!fx.start(31234)) {
        MYTEST_SKIP("node 不可用或 fixture 未监听（检查：node 在 PATH；"
                    "cd tests/integration && npm install socket.io）");
    }
    auto client = mk_client(fx.actual_port);
    CHECK_RESULT(client);
    CHECK_OK(client.value().connect());

    // 客户端：emit_binary_with_ack → 服务端 ack 携带二进制（BINARY_ACK）
    // → cb 收到 (ok=true, meta={got:2}, binaries=[0xAA 0xBB 0x7F])
    my::json::Document meta;
    CHECK_OK(meta.set("tag", "cpp"));
    const std::vector<std::uint8_t> payload = {0xAA, 0xBB};

    std::atomic<bool> done{false};
    bool              ok_flag = false;
    my::json::Document meta_doc;
    std::vector<std::vector<std::uint8_t>> bins;
    std::mutex lm;
    auto st = client.value().emit_binary_with_ack(
        "bin_ack", meta, payload,
        [&](bool ok, const my::json::Document& m,
            const std::vector<std::vector<std::uint8_t>>& b) {
            std::lock_guard<std::mutex> g(lm);
            ok_flag = ok;
            meta_doc = m;
            bins = b;
            done.store(true);
        },
        3000);
    CHECK_OK(st);
    CHECK(wait_for([&] { return done.load(); }, 3000));
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK(ok_flag);
        CHECK_EQ(meta_doc.get_or<int>("got", -1), 2);  // ack 首参 {got: buf.length}
        CHECK_EQ(bins.size(), 1u);
        const std::vector<std::uint8_t> expect = {0xAA, 0xBB, 0x7F};
        CHECK(bins.size() == 1 && bins[0] == expect);  // 附件 = payload + 服务端追加的 0x7F
    }
    (void)client.value().disconnect();
}

// =============================================================================
//  P2：EIO=3 对真 socket.io v2.5.1 服务端（tests/integration/legacy/）
//  事件名/语义与 v4 对拍完全一致，差异只在协议层（0x04 附件前缀 + EIO=3 握手）
// =============================================================================

MYTEST_CASE(socketio_node_eio3_text) {
    NodeFixture fx;
    if (!fx.start(31235, "legacy/legacy_fixture.js")) {
        MYTEST_SKIP("node 或 legacy socket.io v2 不可用（检查：node 在 PATH；"
                    "cd tests/integration/legacy && npm install socket.io）");
    }
    auto client = mk_client_eio3(fx.actual_port, 3);
    CHECK_RESULT(client);

    std::atomic<bool> hello{false};
    std::atomic<bool> pong{false};
    std::atomic<bool> ack_done{false};
    bool              ack_ok = false;
    std::atomic<bool> hello_admin{false};
    std::atomic<bool> echo_back{false};
    std::atomic<bool> admin_ack_done{false};
    bool              admin_ack_ok = false;
    std::mutex        lm;
    client.value().on("hello_from_node", [&](const my::json::Document&) { hello.store(true); });
    client.value().on("pong_cpp", [&](const my::json::Document&) { pong.store(true); });
    auto admin = client.value().socket("/admin");
    admin.on("hello_admin", [&](const my::json::Document&) { hello_admin.store(true); });
    admin.on("echo_admin_back", [&](const my::json::Document&) { echo_back.store(true); });

    CHECK_OK(client.value().connect());

    // 服务端 → 客户端文本事件（连接即推）
    CHECK(wait_for([&] { return hello.load(); }, 5000));

    // 客户端 → 服务端 → 客户端往返
    my::json::Document d;
    CHECK_OK(d.set("v", 3));
    CHECK_OK(client.value().emit("ping_cpp", d));
    CHECK(wait_for([&] { return pong.load(); }, 5000));

    // 文本 ack（EIO=3 的 43<id>[...] 与 EIO=4 相同）
    auto st_ack = client.value().emit_with_ack(
        "ack_request", d,
        [&](bool ok, const my::json::Document&) {
            std::lock_guard<std::mutex> g(lm);
            ack_ok = ok;
            ack_done.store(true);
        },
        5000);
    CHECK_OK(st_ack);
    CHECK(wait_for([&] { return ack_done.load(); }, 5000));
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK(ack_ok);
    }

    // namespace：join + 连接推送 + echo + ack + leave
    CHECK_OK(client.value().join("/admin"));
    CHECK(wait_for([&] { return hello_admin.load(); }, 5000));
    CHECK_OK(admin.emit("echo_admin", d));
    CHECK(wait_for([&] { return echo_back.load(); }, 5000));
    auto st_a2 = admin.emit_with_ack(
        "echo_admin", d,
        [&](bool ok, const my::json::Document&) {
            std::lock_guard<std::mutex> g(lm);
            admin_ack_ok = ok;
            admin_ack_done.store(true);
        },
        5000);
    CHECK_OK(st_a2);
    CHECK(wait_for([&] { return admin_ack_done.load(); }, 5000));
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK(admin_ack_ok);
    }
    CHECK_OK(client.value().leave("/admin"));
    CHECK(!client.value().namespace_connected("/admin"));

    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_node_eio3_binary) {
    NodeFixture fx;
    if (!fx.start(31235, "legacy/legacy_fixture.js")) {
        MYTEST_SKIP("node 或 legacy socket.io v2 不可用（检查：node 在 PATH；"
                    "cd tests/integration/legacy && npm install socket.io）");
    }
    auto client = mk_client_eio3(fx.actual_port, 3);
    CHECK_RESULT(client);

    std::atomic<int>  frames{0};
    std::atomic<bool> nometa_got{false};
    std::atomic<int>  outs{0};
    my::json::Document last_meta;
    my::json::Document out_meta;
    std::vector<std::vector<std::uint8_t>> got_bytes;
    std::vector<std::vector<std::uint8_t>> nometa_bytes;
    std::vector<std::vector<std::uint8_t>> out_bytes;
    std::mutex lm;
    client.value().on_binary(
        "binary_frame",
        [&](const my::json::Document& meta,
            const std::vector<std::vector<std::uint8_t>>& b) {
            std::lock_guard<std::mutex> g(lm);
            last_meta = meta;
            got_bytes = b;
            frames.fetch_add(1);
        });
    client.value().on_binary(
        "bin_nometa",
        [&](const my::json::Document&, const std::vector<std::vector<std::uint8_t>>& b) {
            std::lock_guard<std::mutex> g(lm);
            nometa_bytes = b;
            nometa_got.store(true);
        });
    client.value().on_binary(
        "bin_out",
        [&](const my::json::Document& meta, const std::vector<std::vector<std::uint8_t>>& b) {
            std::lock_guard<std::mutex> g(lm);
            out_meta = meta;
            out_bytes = b;
            outs.fetch_add(1);
        });

    CHECK_OK(client.value().connect());

    // 服务端 → 客户端（EIO=3：附件帧带 0x04 前缀，客户端剥掉后重组）
    CHECK(wait_for([&] { return frames.load() >= 1; }, 5000));
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK_EQ(last_meta.get_or<int>("seq", -1), 1);
        CHECK_EQ(got_bytes.size(), 1u);
        const std::vector<std::uint8_t> expect = {0xDE, 0xAD, 0xBE, 0xEF};
        CHECK(got_bytes.size() == 1 && got_bytes[0] == expect);
    }
    CHECK(wait_for([&] { return nometa_got.load(); }, 3000));
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK_EQ(nometa_bytes.size(), 1u);
        const std::vector<std::uint8_t> expect = {0x01, 0x02};
        CHECK(nometa_bytes.size() == 1 && nometa_bytes[0] == expect);
    }

    // 客户端 → 服务端（附件帧带 0x04 前缀；服务端收齐后追加 0xFF 回传）
    my::json::Document meta;
    CHECK_OK(meta.set("tag", "cpp"));
    CHECK_OK(client.value().emit_binary("bin_in", meta,
                                        std::vector<std::uint8_t>{0xAA, 0xBB}));
    CHECK(wait_for([&] { return outs.load() >= 1; }, 5000));
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK_EQ(out_meta.get_or<std::string>("echo_meta.tag", ""), std::string("cpp"));
        CHECK_EQ(out_meta.get_or<int>("len", -1), 2);
        const std::vector<std::uint8_t> expect = {0xAA, 0xBB, 0xFF};
        CHECK(out_bytes.size() == 1 && out_bytes[0] == expect);
    }

    // 无 meta 发送
    (void)client.value().emit_binary("bin_in", std::vector<std::uint8_t>{0xCC});
    CHECK(wait_for([&] { return outs.load() >= 2; }, 5000));
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK_EQ(out_meta.get_or<int>("len", -1), 1);
        const std::vector<std::uint8_t> expect = {0xCC, 0xFF};
        CHECK(out_bytes.size() == 1 && out_bytes[0] == expect);
    }
    (void)client.value().disconnect();
}

MYTEST_CASE(socketio_node_eio3_binary_ack) {
    NodeFixture fx;
    if (!fx.start(31235, "legacy/legacy_fixture.js")) {
        MYTEST_SKIP("node 或 legacy socket.io v2 不可用（检查：node 在 PATH；"
                    "cd tests/integration/legacy && npm install socket.io）");
    }
    auto client = mk_client_eio3(fx.actual_port, 3);
    CHECK_RESULT(client);
    CHECK_OK(client.value().connect());

    // 客户端 emit_binary_with_ack → v2 服务端回 BINARY_ACK（46<id>[...] +
    // 0x04 前缀附件帧）→ cb 收到 (ok=true, meta={got:2}, bins=[AA BB 7F])
    my::json::Document meta;
    CHECK_OK(meta.set("tag", "cpp"));
    const std::vector<std::uint8_t> payload = {0xAA, 0xBB};

    std::atomic<bool> done{false};
    bool              ok_flag = false;
    my::json::Document meta_doc;
    std::vector<std::vector<std::uint8_t>> bins;
    std::mutex lm;
    auto st = client.value().emit_binary_with_ack(
        "bin_ack", meta, payload,
        [&](bool ok, const my::json::Document& m,
            const std::vector<std::vector<std::uint8_t>>& b) {
            std::lock_guard<std::mutex> g(lm);
            ok_flag = ok;
            meta_doc = m;
            bins = b;
            done.store(true);
        },
        5000);
    CHECK_OK(st);
    CHECK(wait_for([&] { return done.load(); }, 5000));
    {
        std::lock_guard<std::mutex> g(lm);
        CHECK(ok_flag);
        CHECK_EQ(meta_doc.get_or<int>("got", -1), 2);  // ack 首参 {got: buf.length}
        CHECK_EQ(bins.size(), 1u);
        const std::vector<std::uint8_t> expect = {0xAA, 0xBB, 0x7F};
        CHECK(bins.size() == 1 && bins[0] == expect);  // 附件 = payload + 服务端追加的 0x7F
    }
    (void)client.value().disconnect();
}
