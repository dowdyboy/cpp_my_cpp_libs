// =============================================================================
//  my::http WebSocket 单元测试（WsClient / WsSession / Server::web_socket）
//
//  不依赖外部服务：每个用例自己起一个 Server（127.0.0.1:0），用 WsClient 打。
//  覆盖：文本/二进制往返、大批量、读超时语义（客户端与服务端两侧）、关闭语义、
//  握手元数据（query/header）、同服务器 HTTP+WS 共存、并发连接、异常 handler、
//  URL 校验、连接被拒。
//
//  协议正确性（RFC 6455 帧层）由 httplib 保证并已在四平台验证；这里测的是
//  **封装层**的语义：超时/关闭/错误映射、单读者约定、会话生命周期。
// =============================================================================

#include "my_cpp_libs/http/ws.hpp"

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <stdexcept>
#include <string>
#include <thread>
#include <vector>

#include "test_framework.hpp"

MYTEST_SUITE("ws");

namespace {

using namespace std::chrono_literals;

// ---------------------------------------------------------------- 服务端夹具

/// 回显 handler：文本→文本、二进制→二进制，直到连接关闭
void echo_handler(my::http::WsSession& sess) {
    while (sess.is_open()) {
        auto m = sess.receive(250);
        if (!m) {
            if (m.status().code() == my::Errc::Timeout) continue;
            return;  // 连接断开
        }
        const auto& msg = m.value();
        if (msg.binary) {
            (void)sess.send_binary(msg.data.data(), msg.data.size());
        } else {
            (void)sess.send_text(msg.data);
        }
    }
}

/// 创建 + 注册 WS 路由 + 异步监听。成功返回端口（>0）。
int start_ws_server(const std::string& path,
                    std::function<void(my::http::WsSession&)> handler,
                    my::http::Server* out) {
    my::http::ServerOptions opt;
    opt.host = "127.0.0.1";
    opt.port = 0;  // 系统分配
    auto s   = my::http::Server::create(opt);
    if (!s) return -1;
    *out = std::move(s.value());
    if (auto st = out->web_socket(path, std::move(handler)); !st) return -2;
    if (auto st = out->listen_async(); !st) return -3;
    return out->port();
}

std::string url_of(int port, const std::string& path = "/ws") {
    return "ws://127.0.0.1:" + std::to_string(port) + path;
}

template <class F>
bool wait_for(F pred, int timeout_ms = 2000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(10ms);
    }
    return pred();
}

my::http::WsClientOptions mk_opts(const std::string& url) {
    my::http::WsClientOptions o;
    o.url = url;
    return o;
}

}  // namespace

// -----------------------------------------------------------------------------
//  基础往返
// -----------------------------------------------------------------------------

MYTEST_CASE(ws_text_roundtrip) {
    my::http::Server svr;
    const int port = start_ws_server("/ws", echo_handler, &svr);
    CHECK(port > 0);

    auto cli = my::http::WsClient::create(mk_opts(url_of(port)));
    CHECK_RESULT(cli);
    CHECK(cli.value().is_open());

    CHECK_OK(cli.value().send_text("hello-ws"));
    auto m = cli.value().receive(2000);
    CHECK_RESULT(m);
    CHECK_EQ(m.value().binary, false);
    CHECK_EQ(m.value().data, std::string("hello-ws"));

    (void)cli.value().close(1000, "done");
    CHECK(!cli.value().is_open());
}

MYTEST_CASE(ws_binary_roundtrip) {
    my::http::Server svr;
    const int port = start_ws_server("/ws", echo_handler, &svr);
    CHECK(port > 0);

    auto cli = my::http::WsClient::create(mk_opts(url_of(port)));
    CHECK_RESULT(cli);

    // 含 \0 与高位字节的二进制：必须逐字节一致（string 承载，长度保留）
    const std::string payload("\x01\x02\x00\xFF\xFE\x7F tail", 11);
    CHECK_OK(cli.value().send_binary(payload.data(), payload.size()));

    auto m = cli.value().receive(2000);
    CHECK_RESULT(m);
    CHECK_EQ(m.value().binary, true);
    CHECK_EQ(m.value().data.size(), payload.size());
    CHECK(std::memcmp(m.value().data.data(), payload.data(), payload.size()) == 0);

    (void)cli.value().close();
}

MYTEST_CASE(ws_many_messages) {
    my::http::Server svr;
    const int port = start_ws_server("/ws", echo_handler, &svr);
    CHECK(port > 0);

    auto cli = my::http::WsClient::create(mk_opts(url_of(port)));
    CHECK_RESULT(cli);

    constexpr int kN = 50;
    for (int i = 0; i < kN; ++i) {
        CHECK_OK(cli.value().send_text("m" + std::to_string(i)));
    }
    for (int i = 0; i < kN; ++i) {  // 顺序必须保持
        auto m = cli.value().receive(2000);
        CHECK_RESULT(m);
        CHECK_EQ(m.value().data, "m" + std::to_string(i));
    }
    (void)cli.value().close();
}

MYTEST_CASE(ws_large_message) {
    my::http::Server svr;
    const int port = start_ws_server("/ws", echo_handler, &svr);
    CHECK(port > 0);

    auto cli = my::http::WsClient::create(mk_opts(url_of(port)));
    CHECK_RESULT(cli);

    // 1 MB 分片重组由 httplib 负责；这里验证封装层不截断、不错序
    std::string big(1024 * 1024, '\0');
    for (std::size_t i = 0; i < big.size(); ++i) {
        big[i] = static_cast<char>('A' + (i % 26));
    }
    CHECK_OK(cli.value().send_binary(big.data(), big.size()));

    auto m = cli.value().receive(5000);
    CHECK_RESULT(m);
    CHECK_EQ(m.value().data.size(), big.size());
    CHECK(std::memcmp(m.value().data.data(), big.data(), big.size()) == 0);
    (void)cli.value().close();
}

MYTEST_CASE(ws_unicode_text) {
    my::http::Server svr;
    const int port = start_ws_server("/ws", echo_handler, &svr);
    CHECK(port > 0);

    auto cli = my::http::WsClient::create(mk_opts(url_of(port)));
    CHECK_RESULT(cli);

    const std::string msg = "信号处理 🚀 Zynq-7020 突发检测";
    CHECK_OK(cli.value().send_text(msg));
    auto m = cli.value().receive(2000);
    CHECK_RESULT(m);
    CHECK_EQ(m.value().data, msg);
    (void)cli.value().close();
}

// -----------------------------------------------------------------------------
//  超时语义（客户端侧 / 服务端侧）
// -----------------------------------------------------------------------------

MYTEST_CASE(ws_client_receive_timeout) {
    // 服务端：连上后静默 300ms 再发 "late"，然后回显
    my::http::Server svr;
    auto handler = [](my::http::WsSession& sess) {
        std::this_thread::sleep_for(300ms);
        (void)sess.send_text("late");
        auto m = sess.receive(3000);
        if (m) (void)sess.send_text(m.value().data);
    };
    const int port = start_ws_server("/ws", std::move(handler), &svr);
    CHECK(port > 0);

    auto cli = my::http::WsClient::create(mk_opts(url_of(port)));
    CHECK_RESULT(cli);

    // 100ms 内服务端还在睡 → Timeout，且连接必须仍然可用
    auto m1 = cli.value().receive(100);
    CHECK(!m1);
    CHECK_EQ(static_cast<int>(m1.status().code()), static_cast<int>(my::Errc::Timeout));
    CHECK(cli.value().is_open());

    // 同一连接继续用：拿到 "late"
    auto m2 = cli.value().receive(2000);
    CHECK_RESULT(m2);
    CHECK_EQ(m2.value().data, std::string("late"));

    (void)cli.value().close();
}

MYTEST_CASE(ws_server_side_read_timeout) {
    // 服务端 handler 用带超时的 receive 实现空闲读循环：
    // 客户端 400ms 后才发数据 → handler 至少经历 3 次 Timeout 且连接不断
    std::atomic<int> timeouts{0};
    auto handler = [&](my::http::WsSession& sess) {
        for (int i = 0; i < 6 && timeouts.load() < 3; ++i) {
            auto m = sess.receive(120);
            if (!m) {
                if (m.status().code() == my::Errc::Timeout) {
                    timeouts.fetch_add(1);
                    continue;
                }
                return;  // 连接断开
            }
            (void)sess.send_text(m.value().data);
            return;
        }
        auto m = sess.receive(3000);
        if (m) (void)sess.send_text(m.value().data);
    };
    my::http::Server svr;
    const int port = start_ws_server("/ws", std::move(handler), &svr);
    CHECK(port > 0);

    auto cli = my::http::WsClient::create(mk_opts(url_of(port)));
    CHECK_RESULT(cli);

    std::this_thread::sleep_for(400ms);  // 制造空闲
    CHECK_OK(cli.value().send_text("ping-after-idle"));
    auto m = cli.value().receive(2000);
    CHECK_RESULT(m);
    CHECK_EQ(m.value().data, std::string("ping-after-idle"));
    CHECK(timeouts.load() >= 3);

    (void)cli.value().close();
}

// -----------------------------------------------------------------------------
//  关闭语义
// -----------------------------------------------------------------------------

MYTEST_CASE(ws_client_close_server_survives) {
    std::atomic<int> conn{0};
    auto handler = [&](my::http::WsSession& sess) {
        conn.fetch_add(1);
        echo_handler(sess);  // receive 失败（客户端关了）即返回
    };
    my::http::Server svr;
    const int port = start_ws_server("/ws", std::move(handler), &svr);
    CHECK(port > 0);

    {
        auto cli = my::http::WsClient::create(mk_opts(url_of(port)));
        CHECK_RESULT(cli);
        CHECK_OK(cli.value().close(1000, "bye"));
    }
    // 等 handler 退出
    for (int i = 0; i < 50 && conn.load() == 0; ++i) std::this_thread::sleep_for(10ms);
    CHECK_EQ(conn.load(), 1);

    // 服务器还活着：第二个连接正常回显
    auto cli2 = my::http::WsClient::create(mk_opts(url_of(port)));
    CHECK_RESULT(cli2);
    CHECK_OK(cli2.value().send_text("still-alive"));
    auto m = cli2.value().receive(2000);
    CHECK_RESULT(m);
    CHECK_EQ(m.value().data, std::string("still-alive"));
    (void)cli2.value().close();
}

MYTEST_CASE(ws_server_close_client_observes) {
    auto handler = [](my::http::WsSession& sess) {
        auto m = sess.receive(2000);
        if (m) (void)sess.send_text(m.value().data);
        (void)sess.close(1000, "server done");
    };
    my::http::Server svr;
    const int port = start_ws_server("/ws", std::move(handler), &svr);
    CHECK(port > 0);

    auto cli = my::http::WsClient::create(mk_opts(url_of(port)));
    CHECK_RESULT(cli);
    CHECK_OK(cli.value().send_text("x"));
    auto m1 = cli.value().receive(2000);
    CHECK_RESULT(m1);
    CHECK_EQ(m1.value().data, std::string("x"));

    // 服务端关闭后：客户端读必须报错（而不是挂死）
    auto m2 = cli.value().receive(2000);
    CHECK(!m2);
    CHECK(!cli.value().is_open());
}

// -----------------------------------------------------------------------------
//  握手元数据 / 同服务器共存 / 并发
// -----------------------------------------------------------------------------

MYTEST_CASE(ws_request_metadata_visible) {
    // 鉴权场景：handler 必须能读到握手的 query 与 header
    auto handler = [](my::http::WsSession& sess) {
        const auto& req = sess.request();
        const std::string tok = req.query_param("token");
        const std::string hdr = req.header("X-Test");
        (void)sess.send_text("tok=" + tok + ";hdr=" + hdr);
        (void)sess.receive(1000);
    };
    my::http::Server svr;
    const int port = start_ws_server("/ws", std::move(handler), &svr);
    CHECK(port > 0);

    my::http::WsClientOptions o = mk_opts(url_of(port) + "?token=secret123");
    o.headers.emplace_back("X-Test", "hdr-value");
    auto cli = my::http::WsClient::create(o);
    CHECK_RESULT(cli);

    auto m = cli.value().receive(2000);
    CHECK_RESULT(m);
    CHECK_EQ(m.value().data, std::string("tok=secret123;hdr=hdr-value"));
    (void)cli.value().close();
}

MYTEST_CASE(ws_http_and_ws_same_server) {
    // WS 与 HTTP 路由同端口共存（Upgrade 本来就是一次 HTTP 请求）
    my::http::Server svr;
    const int port = start_ws_server("/ws", echo_handler, &svr);
    CHECK(port > 0);
    svr.get("/ping", [](const my::http::Request&, my::http::Response& res) {
        res.set_content("pong");
    });

    my::http::ClientOptions co;
    co.base_url = "http://127.0.0.1:" + std::to_string(port);
    auto cli = my::http::Client::create(co);
    CHECK_RESULT(cli);
    auto ping = cli.value().get("/ping");
    CHECK_RESULT(ping);
    CHECK_EQ(ping.value().body, std::string("pong"));

    auto ws = my::http::WsClient::create(mk_opts(url_of(port)));
    CHECK_RESULT(ws);
    CHECK_OK(ws.value().send_text("coexist"));
    auto m = ws.value().receive(2000);
    CHECK_RESULT(m);
    CHECK_EQ(m.value().data, std::string("coexist"));

    (void)ws.value().close();
}

MYTEST_CASE(ws_two_concurrent_clients) {
    // 两条连接同时占用两个 worker（线程池默认 4）：互不干扰
    my::http::Server svr;
    const int port = start_ws_server("/ws", echo_handler, &svr);
    CHECK(port > 0);

    auto c1 = my::http::WsClient::create(mk_opts(url_of(port)));
    auto c2 = my::http::WsClient::create(mk_opts(url_of(port)));
    CHECK_RESULT(c1);
    CHECK_RESULT(c2);

    CHECK_OK(c1.value().send_text("from-1"));
    CHECK_OK(c2.value().send_text("from-2"));

    auto m1 = c1.value().receive(2000);
    auto m2 = c2.value().receive(2000);
    CHECK_RESULT(m1);
    CHECK_RESULT(m2);
    CHECK_EQ(m1.value().data, std::string("from-1"));
    CHECK_EQ(m2.value().data, std::string("from-2"));

    (void)c1.value().close();
    (void)c2.value().close();
}

// -----------------------------------------------------------------------------
//  错误路径
// -----------------------------------------------------------------------------

MYTEST_CASE(ws_connect_refused) {
    // 先占一个端口再放开：确保该端口无人监听
    int dead_port = 0;
    {
        my::http::Server tmp;
        dead_port = start_ws_server("/ws", echo_handler, &tmp);
        CHECK(dead_port > 0);
        tmp.stop();
    }
    std::this_thread::sleep_for(100ms);

    auto cli = my::http::WsClient::create(mk_opts(url_of(dead_port)));
    CHECK(!cli);  // 连接被拒 → 失败 Status（不是崩溃、不是挂死）
}

MYTEST_CASE(ws_bad_urls) {
    {
        auto r = my::http::WsClient::create(mk_opts(""));
        CHECK(!r);
        CHECK_EQ(static_cast<int>(r.status().code()), static_cast<int>(my::Errc::InvalidArgument));
    }
    {
        auto r = my::http::WsClient::create(mk_opts("http://127.0.0.1:80/ws"));
        CHECK(!r);
        CHECK_EQ(static_cast<int>(r.status().code()), static_cast<int>(my::Errc::InvalidArgument));
    }
    {
        auto r = my::http::WsClient::create(mk_opts("ws://"));
        CHECK(!r);
        CHECK_EQ(static_cast<int>(r.status().code()), static_cast<int>(my::Errc::InvalidArgument));
    }
#ifdef MYLIB_HTTP_TLS
    {
        // TLS 构建：wss 过门禁，随后连接失败（127.0.0.1:443 无服务）——不得是 Unsupported
        auto r = my::http::WsClient::create(mk_opts("wss://127.0.0.1:443/ws"));
        CHECK(!r);
        CHECK(static_cast<int>(r.status().code()) != static_cast<int>(my::Errc::Unsupported));
    }
#else
    {
        // 本构建无 SSL：wss 必须明确 Unsupported（fail-closed，不静默降级）
        auto r = my::http::WsClient::create(mk_opts("wss://127.0.0.1:443/ws"));
        CHECK(!r);
        CHECK_EQ(static_cast<int>(r.status().code()), static_cast<int>(my::Errc::Unsupported));
    }
#endif
}

MYTEST_CASE(ws_handler_exception_isolated) {
    // 第一条连接的 handler 抛异常：只关那一条连接，服务器与后续连接不受影响
    std::atomic<int> conn{0};
    auto handler = [&](my::http::WsSession& sess) {
        const int n = conn.fetch_add(1);
        if (n == 0) {
            // 只有"要抛异常"的分支才先收一条：等客户端把 trigger 发过来，
            // 避免"handler 先抛、close 先到、客户端 send_text 撞车"的竞态。
            // 注意不能对所有连接都先 receive——那会吃掉 echo 分支的第一条消息。
            (void)sess.receive(1000);
            throw std::runtime_error("boom-in-handler");
        }
        echo_handler(sess);
    };
    my::http::Server svr;
    const int port = start_ws_server("/ws", std::move(handler), &svr);
    CHECK(port > 0);

    // 第一条：发完就断（handler 会抛，连接被关闭）
    {
        auto cli = my::http::WsClient::create(mk_opts(url_of(port)));
        CHECK_RESULT(cli);
        CHECK_OK(cli.value().send_text("trigger"));
        // 服务端 handler 抛异常后连接关闭：客户端读应报错（拿不到回显）
        auto m = cli.value().receive(2000);
        CHECK(!m);
    }
    // 等第一个 handler 启动（conn 已自增）：第二条连接必然拿到 n==1 走 echo 分支，
    // 消除"两条连接的 handler 启动顺序"竞态
    CHECK(wait_for([&] { return conn.load() >= 1; }, 3000));

    // 第二条：正常回显
    auto cli2 = my::http::WsClient::create(mk_opts(url_of(port)));
    CHECK_RESULT(cli2);
    CHECK_OK(cli2.value().send_text("second"));
    auto m2 = cli2.value().receive(2000);
    CHECK_RESULT(m2);
    CHECK_EQ(m2.value().data, std::string("second"));
    (void)cli2.value().close();
}
