# 网络与 HTTP（TCP / UDP / HTTP 客户端与服务端）

> 结论：**TCP/UDP 不引库（自己封），HTTP 引 cpp-httplib（单头文件，MIT）**。
> 两个组件都验证过 MinGW / MSVC / armv7（PetaLinux SDK）编译；
> 板端 HTTP 服务端可以直接给你上位机的 Flask 打数据，也可以反过来给板子配一个 REST 接口。

---

## 1. 组件划分

```
my::net   —— TCP 客户端/服务端、UDP（广播/组播）、超时、分帧   （无三方依赖）
my::http  —— HTTP 客户端 + 服务端（封装 cpp-httplib）           （依赖 httplib + json）
```

`http` 依赖 `net` 吗？不依赖：httplib 自己带 socket 实现。两者是并列的，
`net` 用在"自定义二进制/TLV 协议、遥测、发现"，`http` 用在"REST/JSON"。

## 2. 为什么 TCP/UDP 不引库

需要处理的平台差异就这么几条，集中在 `src/net/net.cpp` 一个文件里：

| 差异 | 处理 |
|---|---|
| Windows 要 `WSAStartup/WSACleanup` | 进程级单例，`ensure_wsa()` |
| `SOCKET` vs `int`、`closesocket` vs `close` | 内部统一存 `std::intptr_t`，`close_fd()` 收口 |
| `errno` vs `WSAGetLastError` | `MYLIB_SOCK_ERRNO()` + `errno_text()`，Status 里带错误码 |
| **SIGPIPE**：Linux 写已关闭连接会**杀进程** | POSIX 侧 `send(..., MSG_NOSIGNAL)`；有专门用例守 |
| 非阻塞 | Windows `ioctlsocket(FIONBIO)` / POSIX `fcntl(O_NONBLOCK)` |
| 收发超时 | Windows `DWORD` 毫秒 / POSIX `timeval` |
| 连接超时 | `connect()` 非阻塞 + `select` + `SO_ERROR` |
| 地址解析 | `getaddrinfo`（AF_UNSPEC，顺序由系统决定）；**空 host 时本库优先 AF_INET**，否则 Windows 上 `::` + `IPV6_V6ONLY=1` 会只监听 IPv6、IPv4 永远连不上 |
| IPv6 | `parse_endpoint` 支持 `[::1]:port` 写法 |

引 Asio/libuv 的收益在"事件驱动 + 高并发"，本项目目前是"一条控制链路 + 一路遥测"，
用不上；真要上（>50 并发、需要 epoll 事件循环）再换，`my::net` 的接口可以保持不变。

## 3. 为什么 HTTP 引 cpp-httplib

| 项 | 实测结果 |
|---|---|
| 版本 | v0.66.0（commit `cdcd2ac6…`），**MIT** |
| 形态 | 单头 `httplib.h`（862 KB），同时有 `Client` 和 `Server` |
| MinGW 编译 | 通过；单 TU 约 **17 s**；spike 可执行文件 1.29 MB（未 strip） |
| armv7 交叉编译 | 通过（PetaLinux 2020.2 / GCC 9.2）：ELF32 ARM EABI5 HF |
| 板端体积 | **strip 后 291 KB**；`-fno-exceptions` 版 250 KB |
| 依赖 | 只要 `libpthread/libstdc++/libm/libgcc_s/libc`，不拉 OpenSSL/zlib |
| Windows 坑 | 必须 `_WIN32_WINNT=0x0A00`（否则直接 `#error`），链接 `ws2_32` |

为什么不用现成的网络库：

| 库 | 为什么没选 |
|---|---|
| libcurl | 只做客户端，而且为了 HTTPS 要拖进 OpenSSL/mbedTLS |
| civetweb | 只有服务端，还是 C API |
| mongoose | GPL / 商业双许可，嵌进产品里要谈授权 |
| libmicrohttpd | LGPL，静态链接有额外义务 |

裸 socket 的跨平台差异就那么几处（WSAStartup / SOCKET vs int / SIGPIPE / 超时 / 广播组播），
集中在 `src/net/net.cpp` 一个文件里吃掉即可，不需要为此引一个库。
HTTP 之所以例外引了 cpp-httplib，是因为"正确的 HTTP 报文解析 + chunked + 分块上传"
不值得自己写（见 §2）。

## 4. `my::net` 用法

```cpp
#include <my_cpp_libs/net/net.hpp>

// ---- TCP 服务端 ----
auto listener = my::net::TcpListener::bind({"0.0.0.0", 9000}, /*backlog=*/8);
if (!listener) { my::log::error("{}", listener.status().to_string()); return; }

auto conn = listener.value().accept(/*timeout_ms=*/1000);   // 超时返回 Errc::Timeout
if (conn) {
    std::uint8_t buf[4096];
    auto n = conn.value().recv(buf, sizeof(buf));            // n==0 表示对端关闭
    if (n && n.value() > 0) {
        conn.value().send_all("ok", 2);                      // 内部处理部分写
    }
}

// ---- TCP 客户端 ----
auto cli = my::net::TcpSocket::connect({"192.168.1.50", 9000}, 2000);  // 连接超时
cli.value().set_timeout(1000);                                         // 收发超时

// ---- 分帧（板端 <-> 上位机自定义协议）----
my::net::write_frame(cli.value(), R"({"cmd":"start"})");
auto payload = my::net::read_frame(cli.value(), 64 * 1024);   // 4 字节大端长度 + 负载

// ---- UDP ----
auto rx = my::net::UdpSocket::bind({"0.0.0.0", 9001});
auto tx = my::net::UdpSocket::open();
tx.value().set_broadcast(true);
tx.value().send_to({"255.255.255.255", 9001}, data, size);
rx.value().join_multicast("239.255.0.1");                     // 组播发现
auto d = rx.value().recv_from();                              // {data, from}
```

约定：

- 失败全部是 `Status`，消息里带 errno/WSA 码；
- `recv()` 返回 **0 = 对端正常关闭**（POSIX 语义），出错才返回 Status；
- `send()` 可能部分写，`send_all()` 才保证写完；
- 单个 socket 不做内部加锁：允许"一读一写"两线程，不要多线程同时 `recv`；
- `recv_exact` / `read_frame` / `read_line` 在消费了部分数据后失败时会把
  `desynced()` 置 true；后续分帧调用返回 `RuntimeError`，只能 `close()` 重连
  （不会静默从半个帧中间继续读）；
- UDP 单数据报上限 65535，`recv_from(max_size > 65535)` 直接 `OutOfRange`。

## 5. `my::http` 用法

```cpp
#include <my_cpp_libs/http/http.hpp>

// ---- 客户端：把数据打到上位机的 Flask ----
my::http::ClientOptions opt;
opt.base_url          = "http://192.168.1.50:5000";
opt.connect_timeout_ms = 2000;
opt.read_timeout_ms    = 5000;

auto cli = my::http::Client::create(opt);
my::json::Document doc;
doc.set("device", "zynq-7020");
doc.set("temp_c", 36.5);
auto r = cli.value().post_json("/api/upload", doc);   // 自动 Content-Type: application/json
if (!r) my::log::error("上报失败: {}", r.status().to_string());

// 带自定义 header（鉴权/设备号）
my::http::Headers h{{"X-Device-Id", "zynq-7020-01"}};
cli.value().request("GET", "/api/status", "", "", h);

// ---- 服务端：板端 REST ----
my::http::ServerOptions sopt;
sopt.host = "0.0.0.0";
sopt.port = 8080;
auto srv = my::http::Server::create(sopt);
srv.value().get("/status", [](const my::http::Request&, my::http::Response& res) {
    my::json::Document d; d.set("ok", true); d.set("uptime_s", 1234);
    res.set_json(d);
});
srv.value().post("/config", [](const my::http::Request& req, my::http::Response& res) {
    auto doc = req.json();
    if (!doc) { res.set_error(400, "请求体不是 JSON"); return; }
    // ... 应用配置 ...
    res.set_json(doc.value());
});
srv.value().listen();   // 阻塞；stop() 从别的线程停
```

设计约定：

- **4xx/5xx 不是 Status 失败**：网络层成功就返回 `Response`，`status` 自己看；
  `get_json()` 例外（非 2xx 转 `RuntimeError`，消息里带状态码和 body 前 200 字节）；
- `set_error(code, msg)` 会生成 `{"error": "...", "status": code}`，
  上位机/Flask 侧可以直接按 JSON 解析；
- handler 抛异常会被捕获成 500，不会把服务端带崩；
- 公共头里没有任何 httplib 类型（pimpl 隔离）；
- `Client` 不是线程安全的（一个线程一个 Client）；`Server` 内部是线程池。

## 6. 板端注意事项

1. **线程池要调小**：`-DMYLIB_HTTP_THREAD_POOL=2`（默认 4）。httplib 的默认值是
   `max(8, 核数-1)`，在 A9 双核上等于白占内存。
2. **端口**：PetaLinux rootfs 里 80/8080 一般不冲突；如果装了 nginx/Apache 先查一下。
3. **防火墙**：Windows 上第一次起服务端会弹防火墙确认；板端没有这一层。
4. **超时**：`read_timeout_s` 默认 5 s，慢 handler（比如等 ADC 采集）要相应调大。
5. **keep-alive**：服务端默认**每个 keep-alive 连接最多 8 个请求**（响应头 `Keep-Alive: max=8`；
   httplib 的 `keep_alive_max_count` 是"每连接请求数"，不是并发连接数）；客户端 httplib 默认复用连接。
   频繁短连接（每帧一个请求）建议走 keep-alive，省掉三次握手。
6. **TLS 未启用**：只支持 `http://`；`https://` 会明确返回 `Unsupported`。
   需要 HTTPS 时给 httplib 定义 `CPPHTTPLIB_OPENSSL_SUPPORT` 并链接 OpenSSL/mbedTLS，
   建议只在"板子接外网"时开，局域网内用 HTTP + 自己的鉴权头。
7. **Windows 的 `SO_REUSEADDR` 语义不同（实测确认）**：POSIX 上 `reuse_addr=true`
   只是允许 TIME_WAIT 期间重绑，**不会**让第二个进程抢同一端口；Windows 上则会让
   第二个 listener 也绑成功 —— 端口冲突检测和劫持防护同时失效。
   - `TcpListener::bind` 默认（`reuse_addr=false`）**不设** `SO_REUSEADDR`，Windows 上
     就是独占端口，可靠的"端口已占用"检测用它。
   - `http::Server` 默认在 Windows 上用 `SO_EXCLUSIVEADDRUSE`（`reuse_addr=false`）；
     只有显式 `reuse_addr=true` 才退化为 `SO_REUSEADDR`（=允许第二个 Server 绑同一端口）。
   - 代价：独占端口时，重启若落在 TIME_WAIT 可能绑不上；重绑并容忍这一点的场景才开 `reuse_addr`。

## 7. 测试覆盖（本机回环，不依赖外部网络，板端同样全过）

| 套件 | 用例数 | 覆盖 |
|---|---|---|
| `net` | 见 [test-counts](test-counts.md) | 地址解析、TCP 回显、accept/connect 超时、对端关闭、**SIGPIPE 不杀进程**、分帧（含超大长度拒绝）、行协议（CRLF/无换行 EOF）、UDP 往返/超时/广播/组播参数校验、**recv_exact 半途断连**、**端口占用**、**1 MiB 大包**、**move 语义**、**空 host 的 IPv4 可达性**、**UDP 截断返回 OutOfRange** |
| `http` | 见 [test-counts](test-counts.md) | GET/POST/PUT/DELETE/PATCH/OPTIONS、JSON 往返、query/路径参数、未知方法拒绝、自定义 header/响应头、404 与错误体、413、handler 异常→500、读超时、连接拒绝、stop 释放端口、非法 base_url、**IPv6 字面量端口解析**、**端口严格校验**、**handler 内 stop（死锁回归）**、**并发请求**、未初始化客户端 |

```bash
ctest --preset win-mingw -R "net_|http_" --output-on-failure
```

## 8. 还没做 / 后续

| 需求 | 方案 |
|---|---|
| ~~HTTPS~~ | ✅ **客户端 + 服务端都已完成**（0.1.11）：`-DMYLIB_ENABLE_HTTP_TLS=ON` + `MYLIB_OPENSSL_ROOT`（msys2 ucrt64 / conda Library / 官方包都行，find_package(OpenSSL)）。客户端：`https://` + `wss://`（ws/socketio），链校验与主机名校验都在（`ca_bundle` / `verify_hostname`）。服务端：`ServerOptions::cert_path` / `key_path` 启用 HTTPS（httplib 的 SSLServer 继承自 Server，用 `unique_ptr<Server>` 基类多态持有，虚析构安全），mTLS 可选（`client_ca_cert_file_path` / `client_ca_cert_dir_path`）。Windows 上 httplib 的 Schannel 根证书校验要链 `crypt32`（已处理）。见 [docs/15](15-实时通信-WebSocket与SocketIO.md) |
| ~~WebSocket~~ | ✅ **已完成**（0.1.11）：`my::http::WsClient` + `Server::web_socket`（未做独立 WsServer 类——WS 握手与 HTTP 路由同端口同监听，挂在 Server 上才是对的抽象）；Socket.IO 客户端 `my::socketio` 也在其中。见 [docs/15](15-实时通信-WebSocket与SocketIO.md) |
| 高并发/事件驱动 | 换 Asio standalone（接口不变，`my::net` 内部替换） |
| 代理/重定向 | httplib 有 `set_proxy`/`set_follow_location`，按需暴露 |
| ~~板端实测~~ | ✅ **已完成（2026-11-16）**：`net` / `http` 全部用例通过（当时 15/15、11/11；当前条数见 [test-counts](test-counts.md)）；`example_net` 36 ms、`example_http` 141 ms |

---

## 9. `my::net::TcpServer`（Tier 1，未发布）

板端每个 TCP 服务都要手抄一段骨架：

```text
listener.accept() → 判连接数 → 起线程 → set_timeout → 收循环 → 关连接
```

`TcpServer` 把这套骨架收进库，业务只写 handler。头文件
`#include <my_cpp_libs/net/tcp_server.hpp>`。

### 9.1 用法

```cpp
using namespace std::chrono_literals;

my::net::TcpServerOptions opt;
opt.max_connections  = 4;       // 同时处理的连接上限（必须 >= 1）
opt.idle_timeout_ms  = 3000;    // handler 里的 recv/read_line 超时
opt.accept_timeout_ms = 200;    // stop() 的最坏延迟

auto server = my::net::TcpServer::create(
    {"127.0.0.1", 9000},
    [](my::net::TcpSocket& sock, const my::net::Endpoint& peer) {
        // handler 在独立连接线程里跑；返回后 socket 被关闭
        std::string line;
        if (auto st = my::net::read_line(sock, line, 4096); !st) return;
        (void)my::net::write_frame(sock, "echo: " + line);
    },
    opt);
if (!server) { /* server.status() */ }
if (auto st = server.value().start(); !st) { /* ... */ }

std::printf("listening on %u\n", server.value().port());
// ...
server.value().stop();   // 幂等；join accept 线程 + 最多等 5s 让在途连接退出
```

### 9.2 语义与限制

| 项 | 行为 |
|---|---|
| 线程模型 | 1 个 accept 线程 + **每连接 1 个 detached 线程**；线程只持 `shared_ptr<Impl>`，对象先析构、线程后退出也安全 |
| 连接上限 | `active >= max_connections` 时直接关闭并计入 `rejected_total()`；`max_connections==0` → `create()` 返回 `InvalidArgument` |
| 空闲超时 | 连接建立时 `set_timeout(idle_timeout_ms)`；handler 的 `recv/read_line` 超时拿到 `Errc::Timeout`。0 = 阻塞（此时 `stop()` 可能等满 5s） |
| 停止 | `stop()`：置停止标志 → 关 listener（accept 用超时轮询，不跨线程 close）→ join accept 线程 → `active==0` 或 5s |
| 启动/重启 | `start()` 两次第二次返回 `Busy`；`stop()` 后可在同端口重新 `start()`（端口被抢则 `IoError`） |
| handler 异常 | 被吞掉并计入 `handler_errors()`，连接照常关闭 |
| 统计 | `accepted_total()`（handler 之前计数）、`rejected_total()`、`handler_errors()`、`active_connections()` |
| `-fno-exceptions` | 类型与 API 仍在（不会链接不到符号），实现是桩：`create()/start()` 返回 `Unsupported`，其余空转/0；net 其余部分仍在 noex 子集 |

> 这是"一条控制链路 + 少量遥测连接"的板端服务器，**不是**高并发框架：上百连接请换
> Asio/epoll 一类实现。handler 里不要调用本对象的 `stop()`/析构（自己等自己）。

### 9.3 测试

`tests/test_net_server.cpp`（套件 `net_server`，仅正常异常构建编译）：回显双客户端、
超过上限被拒、空闲超时、start 两次 Busy、参数校验、move 安全、handler 异常计数。
noex 构建里这个套件不参与（桩行为不在 CI 里当成功路径测）。
