// =============================================================================
//  TLS 测试（HTTPS 客户端 / 主机名校验 / socket.io over wss）
//
//  门控：只在 -DMYLIB_ENABLE_HTTP_TLS=ON 的构建里真跑；其余构建整组 SKIP
//  （用例照常注册，条数稳定——同 serial PTY / 缺 ORT 的模式）。
//
//  对拍服务端：tests/integration/https_fixture.js（node，同一 TLS 服务器上
//  挂 HTTPS /ping + socket.io）。证书：同目录 testcert.pem/testcert.key
//  （自签、100 年、SAN=localhost,127.0.0.1——测试专用，私钥不是秘密）。
//
//  依赖：node + socket.io（缺了 SKIP）；OpenSSL（MYLIB_OPENSSL_ROOT 指向的
//  安装，运行时 DLL 要在 PATH 上——MinGW 构建用 msys2 ucrt64）。
// =============================================================================

#include "my_cpp_libs/http/http.hpp"
#include "my_cpp_libs/http/ws.hpp"
#include "my_cpp_libs/socketio/socketio.hpp"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>

#include "test_framework.hpp"

MYTEST_SUITE("tls");

namespace {

using namespace std::chrono_literals;

template <class F>
bool wait_for(F pred, int timeout_ms = 3000) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) return true;
        std::this_thread::sleep_for(20ms);
    }
    return pred();
}

std::string integration_dir() { return std::string(MYLIB_TEST_INTEGRATION_DIR); }

/// node 夹具进程：启动 https_fixture.js，等 "LISTENING"，析构时杀掉
struct TlsFixture {
    FILE* pipe = nullptr;
    std::string pid_text;
    int port = 0;

    bool start(int p) {
        port = p;
        const std::string script = integration_dir() + "/https_fixture.js";
        const std::string cmd    = "node \"" + script + "\" " + std::to_string(p) + " 2>&1";
#if defined(_WIN32)
        pipe = _popen(cmd.c_str(), "r");
#else
        pipe = popen(cmd.c_str(), "r");
#endif
        if (!pipe) return false;
        char buf[512];
        std::string out;
        const auto deadline = std::chrono::steady_clock::now() + 8s;
        while (std::chrono::steady_clock::now() < deadline) {
            if (!std::fgets(buf, sizeof(buf), pipe)) break;
            out += buf;
            if (out.find("LISTENING") != std::string::npos) break;
            if (out.find("not recognized") != std::string::npos ||
                out.find("not found") != std::string::npos ||
                out.find("Cannot find module") != std::string::npos) {
                break;
            }
        }
        if (out.find("LISTENING") == std::string::npos) {
            pipe = nullptr;  // 不 pclose（node 若活着会等 30s 兜底）；夹具自退
            return false;
        }
        const auto pos = out.find("LISTENING ");
        std::istringstream iss(out.substr(pos + 10));
        iss >> port >> pid_text;  // 实际端口（OS 分配）覆盖传入的 hint
        return true;
    }

    ~TlsFixture() {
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
//  HTTPS 客户端
// =============================================================================

MYTEST_CASE(tls_http_client_ping) {
#ifndef MYLIB_HTTP_TLS
    MYTEST_SKIP("本构建未开 MYLIB_ENABLE_HTTP_TLS");
#else
    // 夹具必须是**用例局部**的：全局夹具在直接跑套件（单进程）时，
    // 上一个用例的 node 进程要等进程退出才清理，下一个用例绑同端口就 EADDRINUSE。
    TlsFixture fx;
    if (!fx.start(31237)) {
        MYTEST_SKIP("node/socket.io/证书不可用（检查 tests/integration）");
    }

    my::http::ClientOptions o;
    o.base_url    = "https://localhost:" + std::to_string(fx.port);
    o.ca_bundle   = integration_dir() + "/testcert.pem";  // 自签证书当 CA：链校验真的在跑
    auto cli = my::http::Client::create(o);
    CHECK_RESULT(cli);

    auto r = cli.value().get("/ping");
    CHECK_RESULT(r);
    CHECK_EQ(r.value().status, 200);
    CHECK_EQ(r.value().body, std::string("pong"));
#endif
}

MYTEST_CASE(tls_hostname_verification) {
#ifndef MYLIB_HTTP_TLS
    MYTEST_SKIP("本构建未开 MYLIB_ENABLE_HTTP_TLS");
#else
    TlsFixture fx;
    if (!fx.start(31237)) {
        MYTEST_SKIP("node/socket.io/证书不可用（检查 tests/integration）");
    }

    // 证书 SAN 只有 localhost/127.0.0.1；127.0.0.2 也是回环但**不在 SAN 里**
    const std::string base = "https://127.0.0.2:" + std::to_string(fx.port);
    const std::string ca   = integration_dir() + "/testcert.pem";

    // (a) 主机名校验开 → 名字不匹配必须失败（fail-closed）
    {
        my::http::ClientOptions o;
        o.base_url      = base;
        o.ca_bundle     = ca;
        o.verify_hostname = true;
        auto cli = my::http::Client::create(o);
        CHECK_RESULT(cli);
        auto r = cli.value().get("/ping");
        CHECK(!r);  // 握手阶段就失败（证书名字对不上）
    }

    // (b) 显式关掉主机名校验 → 同一服务器可以连（链校验仍开）
    {
        my::http::ClientOptions o;
        o.base_url        = base;
        o.ca_bundle       = ca;
        o.verify_hostname = false;
        auto cli = my::http::Client::create(o);
        CHECK_RESULT(cli);
        auto r = cli.value().get("/ping");
        CHECK_RESULT(r);
        CHECK_EQ(r.value().body, std::string("pong"));
    }

    // (c) 连 CA bundle 都不给 → 链校验失败（自签证书过不了系统默认信任）
    {
        my::http::ClientOptions o;
        o.base_url    = "https://localhost:" + std::to_string(fx.port);
        auto cli = my::http::Client::create(o);
        CHECK_RESULT(cli);
        auto r = cli.value().get("/ping");
        CHECK(!r);
    }
#endif
}

// =============================================================================
//  socket.io over wss（TLS 全链路：握手 → CONNECT → 事件 → ack）
// =============================================================================

MYTEST_CASE(tls_socketio_wss) {
#ifndef MYLIB_HTTP_TLS
    MYTEST_SKIP("本构建未开 MYLIB_ENABLE_HTTP_TLS");
#else
    TlsFixture fx;
    if (!fx.start(31237)) {
        MYTEST_SKIP("node/socket.io/证书不可用（检查 tests/integration）");
    }

    my::socketio::Options o;
    o.base_url  = "https://localhost:" + std::to_string(fx.port);
    o.ca_bundle = integration_dir() + "/testcert.pem";
    auto client = my::socketio::Client::create(o);
    CHECK_RESULT(client);

    std::atomic<bool> hello{false};
    std::atomic<bool> echoed{false};
    std::atomic<bool> acked{false};
    client.value().on("hello_from_tls", [&](const my::json::Document&) { hello.store(true); });
    client.value().on("echo_tls_back", [&](const my::json::Document&) { echoed.store(true); });

    CHECK_OK(client.value().connect());
    CHECK(wait_for([&] { return hello.load(); }));

    my::json::Document payload;
    CHECK_OK(payload.set("n", 42));
    CHECK_OK(client.value().emit("echo_tls", payload));
    CHECK(wait_for([&] { return echoed.load(); }));

    // ack：同一事件再发一次带 ack 的（夹具对 echo_tls 也回 ack）
    {
        std::atomic<bool> done{false};
        bool ok_flag = false;
        auto st = client.value().emit_with_ack(
            "echo_tls", payload,
            [&](bool ok, const my::json::Document&) {
                ok_flag = ok;
                done.store(true);
            },
            3000);
        CHECK_OK(st);
        CHECK(wait_for([&] { return done.load(); }));
        CHECK(ok_flag);
    }
    acked.store(true);

    (void)client.value().disconnect();
#endif
}

MYTEST_CASE(tls_socketio_wss_requires_ca) {
#ifndef MYLIB_HTTP_TLS
    MYTEST_SKIP("本构建未开 MYLIB_ENABLE_HTTP_TLS");
#else
    TlsFixture fx;
    if (!fx.start(31237)) {
        MYTEST_SKIP("node/socket.io/证书不可用（检查 tests/integration）");
    }

    // 不给 CA bundle：自签证书过不了链校验 → connect 必须失败（fail-closed）
    my::socketio::Options o;
    o.base_url = "https://localhost:" + std::to_string(fx.port);
    auto client = my::socketio::Client::create(o);
    CHECK_RESULT(client);
    auto st = client.value().connect();
    CHECK(!st);
    CHECK(!client.value().connected());
#endif
}

// =============================================================================
//  服务端 HTTPS（ServerOptions::cert_path/key_path；TLS 构建才真跑）
// =============================================================================

MYTEST_CASE(tls_server_https_roundtrip) {
#ifndef MYLIB_HTTP_TLS
    MYTEST_SKIP("本构建未开 MYLIB_ENABLE_HTTP_TLS");
#else
    // 证书用集成目录里的自签测试证书（SAN=localhost,127.0.0.1）
    my::http::ServerOptions so;
    so.host      = "127.0.0.1";
    so.port      = 0;
    so.cert_path = integration_dir() + "/testcert.pem";
    so.key_path  = integration_dir() + "/testcert.key";
    auto sv = my::http::Server::create(so);
    CHECK_RESULT(sv);
    sv.value().get("/ping", [](const my::http::Request&, my::http::Response& res) {
        res.set_content("pong");
    });
    CHECK_OK(sv.value().listen_async());

    my::http::ClientOptions co;
    // 用 127.0.0.1 而不是 localhost：服务端绑的是 IPv4（127.0.0.1），而 localhost
    // 可能先解析到 ::1（IPv6）—— 那时 TCP 根本到不了服务端（实测 connect-timeout）。
    // 证书 SAN 已含 IP:127.0.0.1，主机名校验照常通过。
    co.base_url  = "https://127.0.0.1:" + std::to_string(sv.value().port());
    co.ca_bundle = integration_dir() + "/testcert.pem";  // 自签证书当 CA
    auto cli = my::http::Client::create(co);
    CHECK_RESULT(cli);
    auto r = cli.value().get("/ping");
    CHECK_RESULT(r);
    CHECK_EQ(r.value().status, 200);
    CHECK_EQ(r.value().body, std::string("pong"));

    // cert/key 只给一个 → create 必须拒绝（InvalidArgument），且**失败对象析构
    // 不得崩**（曾经：impl_ 在而 svr 空 → ~Server→stop() 空指针 SIGSEGV）
    {
        my::http::ServerOptions bad;
        bad.cert_path = integration_dir() + "/testcert.pem";  // 故意不给 key_path
        auto r2 = my::http::Server::create(bad);
        CHECK(!r2);
        CHECK_EQ(static_cast<int>(r2.status().code()),
                 static_cast<int>(my::Errc::InvalidArgument));
    }  // ← r2 在这里析构（曾经就是这一析构崩的）
    sv.value().stop();
#endif
}

MYTEST_CASE(tls_server_https_ws) {
#ifndef MYLIB_HTTP_TLS
    MYTEST_SKIP("本构建未开 MYLIB_ENABLE_HTTP_TLS");
#else
    // 同一个 HTTPS 服务器上挂 WS 路由：wss:// 全链路（Upgrade over TLS）
    my::http::ServerOptions so;
    so.host      = "127.0.0.1";
    so.port      = 0;
    so.cert_path = integration_dir() + "/testcert.pem";
    so.key_path  = integration_dir() + "/testcert.key";
    auto sv = my::http::Server::create(so);
    CHECK_RESULT(sv);
    sv.value().web_socket("/ws", [](my::http::WsSession& sess) {
        auto m = sess.receive(2000);
        if (m) (void)sess.send_text(m.value().data);
    });
    CHECK_OK(sv.value().listen_async());

    my::http::WsClientOptions wo;
    // 同上：127.0.0.1（服务端 IPv4）而非 localhost（可能解析到 ::1）
    wo.url       = "wss://127.0.0.1:" + std::to_string(sv.value().port()) + "/ws";
    wo.ca_bundle = integration_dir() + "/testcert.pem";
    auto cli = my::http::WsClient::create(wo);
    CHECK_RESULT(cli);
    CHECK_OK(cli.value().send_text("wss-over-https"));
    auto m = cli.value().receive(2000);
    CHECK_RESULT(m);
    CHECK_EQ(m.value().data, std::string("wss-over-https"));
    (void)cli.value().close();
    sv.value().stop();
#endif
}
