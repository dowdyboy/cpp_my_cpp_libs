# 15. 实时通信:WebSocket 与 Socket.IO

> 状态:**P0 + P1 + P2 全部已实现**(2026-12-25;P2 收尾批次:多 namespace、
> BINARY_ACK / 带 ack 的二进制、EIO=3 兼容、服务端二进制事件自动应答)。
> win-mingw / win-mingw-tls / win-msvc(ORT)/ win-ubsan 全绿 **521/521**
> (`ws` 15 + `socketio` 36 + `tls` 6;真 Node 对拍覆盖事件双向 / 鉴权 / ack /
> 10 秒 ping 存活 / TLS 链校验 / 二进制双向 / 服务端 HTTPS / 多 namespace +
> 重连重加入 / 二进制+ack;EIO=3 对**真 socket.io v2.5.1** 双向对拍)。
> §8 的落地决定:① 默认 EIO=4(对真 socket.io v4 验证过),EIO=3 为选项
> (`eio_version=3`,对真 socket.io v2.5.1 验证过);② ack 已按 P1 实现
> (含服务端 ack 请求的自动应答);④ 鉴权走 CONNECT 载荷(`auth_json`)+ 握手头两条路都支持;
> ⑤ WsServer 已做(挂在 `Server::web_socket`);⑥ socketio 挂 http target(未独立成组件)。
> 场景:对端是 **Node 提供的 socket.io 服务**,C++ 侧(板端/桌面)作为客户端接入;
> 同时提供原生 WebSocket 的客户端与服务端能力(板端自己的遥测推送也用得上)。

---

## 0. 结论先行

1. **原生 WebSocket:小工作量**。httplib 0.66 自带完整 WS(已核对头文件:
   `Server::WebSocket(pattern, handler)`、`ws::WebSocketClient`、`read/send/close`、
   读超时、WS 帧级心跳线程),封装成 `my::http` 的薄层即可,不新增任何依赖。
2. **Socket.IO:中工作量,需要手写协议层**。Socket.IO ≠ WebSocket:它是跑在
   WebSocket 之上的 Engine.IO 分帧 + 事件序列化协议,httplib 不支持。
   对"连 Node socket.io v4 服务、收发 JSON 事件"这个场景,手写一个最小客户端
   (约 800~1200 行含测试)是可控的;协议公开稳定,且本机有 node v26 可做
   **真服务端对拍**。三方库调研(2026-12)见 §2.2:存在两个真实候选
   (socket.io-client-cpp、sioxx),但都不符合本项目依赖模型;推荐
   "手写 P0 + pimpl 封装保留日后换 sioxx 的通道"。
3. **不做**:Socket.IO 服务端(Node 侧已经是服务端)、WSS/TLS(跟随 HTTPS
   backlog;httplib 已有 SSL 通道,届时免费搭车)。~~EIO=3 老协议兼容~~
   ✅ P2 已做(`Options::eio_version=3`,见 §7;rooms/订阅组仍不做)。

---

## 1. 目标 / 非目标

| 目标(P0) | 非目标(本期不做) |
|---|---|
| `my::http::Server` 增加 WS 路由:板端作为 WS 服务端推送 | Socket.IO 服务端(C++ 侧只当客户端) |
| `my::http::WsClient`:原生 WS 客户端(文本/二进制、超时、关闭语义) | WSS / HTTPS(见 §2.3,TLS 库未定) |
| `my::socketio::Client`:连 Node socket.io 服务,JSON 事件收发、自动应答 Engine.IO ping、断连处理 | ~~多 namespace~~ ✅(P2:`join`/`leave`/`socket()` 视图 + 重连自动 rejoin;rooms/订阅组仍不做) |
| 测试:自包含协议回环 + 真 Node 服务对拍(node 缺失时按项目惯例 skip) | ~~EIO=3(socket.io v2/v3)兼容~~ ✅(P2:`eio_version=3`,对真 socket.io v2.5.1 对拍) |

---

## 2. 为什么是这个方案

### 2.1 原生 WS 用 httplib,不自研

RFC 6455 的帧掩码、分片、控制帧、关闭握手是"写出来一定错"的那一类(docs/10 对
HTTP 的论证原样适用于 WS)。httplib 已把 WS 做到生产可用:每连接 handler 模型、
`ReadResult{Fail,Text,Binary,Timeout}` 语义清晰、读超时可控、WS 帧级心跳
(ping 线程 + `max_missed_pongs`)自带。且 httplib 已在 4 个平台编译验证过
(MSVC/MinGW/armv7/aarch64),WS 不引入新的平台风险。

### 2.2 Socket.IO 手写 vs 三方库(2026-12 调研更新)

> 初稿写"现成实现成熟度低",调研后修正:生态确实有两个真实候选,
> 但**都不是 httplib 那种"单头文件、已验证、即插即用"的形态**。
> 结论不变(手写最小客户端),但理由从"没有库"变成"有库、但接入成本与
> 风险高于手写,且 §4 的 pimpl 封装让'先手写、后换库'成为低成本迁移"。

**候选 A:[socketio/socket.io-client-cpp](https://github.com/socketio/socket.io-client-cpp)**
(官方 org,2.3k star,MIT,2015 年起)
- ✅ 历史最久、star 最多;二进制/多 namespace/JS 风格 API;CMake/vcpkg/conan 都有;
- ❌ **实质半休眠**:最后一次大改动 2023,2025 只有零星修复(末次 push 2025-08);
  [Issue #452](https://github.com/socketio/socket.io-client-cpp/issues/452)(2026-02,
  开放)指出 2.1 发布版把握手 URL 硬编码成 `EIO=3`,等社区提修复;
  [Issue #453](https://github.com/socketio/socket.io-client-cpp/issues/453)(2026-08,
  开放)直接承认更新停滞并推荐替代库;
- ❌ **EIO 版本错位**:发布分支(2.x)说 EIO=3 → 对 Node socket.io v4 服务端
  必须服务端开 `allowEIO3: true`(对端配置未必可控);master 分支说 EIO=4
  但是移动靶,成熟度存疑;
- ❌ 依赖链:拖 **websocket++**(自身老化)→ 两个库都要进 resources/ 并做
  armv7/aarch64 交叉验证;
- ❌ 仅 WebSocket 传输,无 polling 回退(本场景够用,但少一层保险)。

**候选 B:[jfayot/sioxx](https://github.com/jfayot/sioxx)**(v1.0.0,2026-11-28,MIT)
- ✅ 工程质量信号异常强(对一个 5 个月大的库):EIO=4 原生、**对钉死的
  Socket.IO 4.8.1 真 Node 服务端跑端到端套件**、Codecov ≥95% 门槛、
  TSan/ASan/UBSan 进 CI 且**不用任何抑制列表**、libFuzzer 解析器模糊测试、
  clang-tidy、已知限制成文、v1.x 兼容承诺(SameMajorVersion);
- ✅ 功能正好是我们要的全集:ack(**带 deadline + 重试**)、断线缓冲、
  自动重连(指数退避+抖动)、多 namespace + namespace 鉴权、JSON/MessagePack
  双解析器(可插拔)、WSS/TLS 校验、HTTP 轮询回退、代理;
- ✅ **技术栈对味**:C++17(=本项目标准)、nlohmann-json(=已封装的组件)、
  EIO=4 直连;有真实采用案例:Euro-Office/core 用它替换了
  socket.io-client-cpp + websocketpp(Ripple PR #420,2026-11-25 合并);
- ❌ **太年轻**:v1.0 才 1 个月(初始提交 2026-07),单一维护者,README
  自述 AI 辅助开发——长期维护存未知数;
- ❌ **依赖重**:Boost ≥1.74(asio+beast,**本项目目前零 Boost**,Beast 虽
  头文件但整包进 resources/ 体积可观)+ **OpenSSL 硬依赖**(本项目 http
  现在无 OpenSSL 可编)+ CMake ≥3.28(本项目下限 3.20)+ 默认 FetchContent
  (违反离线 zip 原则,须改为全量 vendor);
- ❌ CI 矩阵无 Linux ARM 交叉 → **armv7/aarch64 要自己验证**(同事路线);
- 结论:**技术上正确的库,但"像 httplib 那样引入"的成本(Boost+OpenSSL
  vendor + 三平台交叉验证 + 封装层)高于手写本身**,且与本机"只走能跑动
  路线"的约定冲突(交叉侧未验证)。

**为什么最终仍推荐手写(但保留换库通道)**:
1. 本项目依赖模型(resources/*.zip 离线真源、不 FetchContent、不轻易加库,
   R5/docs/01 §10)对两个候选都不友好:A 的 EIO=3 错位是**集成风险,绕不过**;
   B 的 Boost+OpenSSL 是**一次性大成本**,且 armv7 侧无法在本机验证;
2. 要支持的子集窄(EIO=4 + JSON 事件 + ping/pong + 断连),手写 ~800~1200 行
   含测试,状态机全在自己手里,出问题可抓帧定位;对拍手段(真 Node 服务)本机就有;
3. **§4 的 pimpl 封装是换库保险**:公共 API(my::socketio::Client)不变,
   Impl 从手写协议层换成 sioxx 只是重编译——若 sioxx 一年后证明了成熟度
   (或 ack/重连/二进制需求变重),迁移成本最低。反之若现在直接绑 sioxx,
   Boost/OpenSSL 的交叉验证债会先压到 P0 排期上。

### 2.3 WSS 为什么现在不做、将来为什么便宜

httplib 的 WS 有 `WebSocketSSLStream` 实现(`CPPHTTPLIB_SSL_ENABLED` 下生效),
即 **WSS 在 TLS 库落地后是配置问题,不是重写问题**。TLS 库选型(OpenSSL vs
mbedTLS)与交叉编译是 HTTPS 那条 backlog 的事,本设计只保证:URL 解析接受
`wss://` 并在校验未编译 SSL 支持时给出明确 `Unsupported`(fail-closed,和
MinGW+ORT 的处理同一风格)。

---

## 3. 协议要点(实现者须知,使用者无感)

以 socket.io v4 / Engine.IO v4(EIO=4)为准。以下帧格式在实现时以
**对真 Node 服务抓帧 + 单测钉死**为准(参考 socket.io-protocol 文档),
本表是工作假设:

| 方向 | 帧 | 含义 |
|---|---|---|
| S→C | `0{"sid":"...","pingInterval":25000,"pingTimeout":20000,...}` | Engine.IO open(握手成功后第一帧) |
| C→S | `40` | Socket.IO connect(进 `/` namespace) |
| S→C | `40` | connect 确认 |
| 双向 | `42["event",arg1,arg2,...]` | 事件(EIO message=4 + SIO event=2;首元素是 namespace) |
| S→C | `2` | Engine.IO ping |
| C→S | `3` | Engine.IO pong(**收到 `2` 必须立刻回 `3`**,否则服务端 pingTimeout 后踢人) |
| C→S | `41` | Socket.IO disconnect |
| 双向 | `1` | Engine.IO close |
| S→C | `44{"message":"..."}` | connect_error(如鉴权失败) |

握手:`GET /socket.io/?EIO=4&transport=websocket` + Upgrade 头 → `101`。
**直接用 websocket 传输**(跳过 polling 探测),简化状态机;`upgrades` 字段忽略。

注意两层心跳是独立的:httplib 的 WS 帧级 ping(自动)与 Engine.IO 的应用层
ping(本客户端负责应答)互不替代,两个都要在。

ack(P1)与二进制事件(P2)的线格式:实现时以 socket.io-protocol 文档 +
真 Node 抓帧确定,测试里把帧序列作为 golden 钉住;不在本文里凭记忆写死。

---

## 4. API 草案

与 `my::http` 现有惯例一致:pimpl、`Result<T>`/`Status`、移动语义、
公共头不出现 httplib 类型、Client 一线程一个、配置走 Options 结构体。

### 4.1 原生 WebSocket(my::http)

**服务端:扩展现有 `Server`,不另起 WsServer。** socket.io/WS 的握手就是
同端口的 HTTP Upgrade,httplib 的 `Server` 本来就同时挂 HTTP 路由和 WS 路由;
另起一个 `WsServer` 意味着两个监听、两个端口,是错的抽象。

```cpp
// include/my_cpp_libs/http/ws.hpp(新);http.hpp 的 Server 增加一个方法
namespace my::http {

/// 一条 WS 消息。binary=false 时 data 是 UTF-8 文本;binary=true 时是原始字节
struct WsMessage { bool binary = false; std::string data; };

/// 每连接一个会话;handler 在连接线程里阻塞运行,直到返回或 close()
class WsSession {
public:
    Result<WsMessage> receive(int timeout_ms = 0);   // 0 = 阻塞;超时返回 RuntimeError(Timeout),连接仍可用
    Status send_text(std::string_view text);
    Status send_binary(const void* data, std::size_t len);
    Status close(int status_code = 1000, std::string_view reason = {});
    bool   is_open() const noexcept;
    const Request& request() const noexcept;         // 握手请求(query/header 都在这,鉴权用)
private:
    struct Impl; std::unique_ptr<Impl> impl_;        // 包 ws::WebSocket + Request
};

// Server 上新增(其余路由 API 不变):
//   server.web_socket("/ws", [](WsSession& sess){
//       while (sess.is_open()) {
//           auto msg = sess.receive(30'000);          // 30s 空闲超时
//           if (!msg) break;                          // 超时/断开 → 退出循环,连接由框架回收
//           ... sess.send_text(...) ...
//       }
//   });
}
```

**客户端:**

```cpp
struct WsClientOptions {
    std::string url;              // ws://host:port/path(未编译 SSL 时 wss:// → Unsupported)
    Headers     headers;          // 握手附加头
    int         connect_timeout_ms = 2000;
    int         read_timeout_ms    = 0;    // 0 = 阻塞
    std::string subprotocol;               // 可空
};

class WsClient {
public:
    static Result<WsClient> create(const WsClientOptions&);  // 内部完成 Upgrade 握手
    Result<WsMessage> receive(int timeout_ms = 0);
    Status send_text(std::string_view text);
    Status send_binary(const void* data, std::size_t len);
    Status close(int status_code = 1000, std::string_view reason = {});
    bool   is_open() const noexcept;
    std::string subprotocol() const;
private:
    struct Impl; std::unique_ptr<Impl> impl_;        // 包 ws::WebSocketClient
};
```

实现注意(都来自 httplib 头文件的真实约束):
- 读是单读者模型(`read_mutex_` 注释明确:两个线程同时 read 会撕碎消息)→
  WsClient 内部**不**起后台线程,P0 由调用方自己循环 receive;socketio 客户端
  的后台接收线程是唯一读者,emit 走写侧(httplib 自带 write_mutex_,并发安全)。
- `read()` 返回 Timeout 仅当设置了超时;连接仍可用,语义要在测试里钉住。
- 服务端 handler 内用 `set_read_timeout` 管理空闲连接(httplib 的编译期默认
  超时到了会 Fail+关连接,行为不同,测试覆盖两者)。

### 4.2 Socket.IO 客户端(my::socketio)

```cpp
// include/my_cpp_libs/socketio/socketio.hpp(新,实现挂 http target,见 §5)
namespace my::socketio {

struct Options {
    std::string base_url;        // "http://192.168.1.50:3000";ws(s):// 亦可,path 默认 /socket.io/
    std::string path = "/socket.io/";
    std::vector<std::pair<std::string, std::string>> query;  // 握手附加参数(如 token=...)
    my::http::Headers headers;   // 握手 HTTP 头(如 Authorization;服务端中间件可读)
    std::string auth_json;       // CONNECT 帧的 auth 字段(socket.io v4 标准鉴权,JSON 串,可空)
    int connect_timeout_ms = 3000;
    bool  auto_reconnect = false;            // 已实现:指数退避 + 等量抖动
    int   reconnect_delay_ms = 1000;         // 初始退避(ms);第 n 次失败 ×2
    int   reconnect_max_backoff_ms = 30000;  // 退避上限(ms)
};

/// 事件处理:args 是本次事件全部参数的 JSON 数组(与线格式一致,首元素不再是
/// namespace——解析时已剥掉);单参数事件的便捷重载见下
using EventHandler = std::function<void(const my::json::Document& args)>;

class Client {
public:
    static Result<Client> create(const Options&);

    /// 同步完成:WS 握手 → EIO open → 发 "40" → 收到 connect 确认。
    /// 失败返回带原因的 Status(握手 4xx/404、connect_error、超时各给明确消息)
    Status connect();

    /// 发一个事件(单参数,覆盖 95% 场景)。已断开 → RuntimeError
    Status emit(const std::string& event, const my::json::Document& payload = {});
    /// 多参数(P1):emit_many("evt", {a, b})
    Status emit_many(const std::string& event, std::vector<my::json::Document> args);
    /// 带 ack 的 emit:cb 在接收线程触发;timeout_ms 内没等到 → cb(false, 空)。
    /// 实现细化:原稿"回调带错误文档"改为 bool ok 参数(调用方不用猜魔法键);
    /// disconnect()/析构静默取消未完成 ack(同 socket.io JS 语义)。
    /// 服务端→客户端的 ack 请求(42<id>[...])自动回空 ack(43<id>[]),不挂服务端回调。
    using AckCallback = std::function<void(bool ok, const my::json::Document& reply)>;
    Status emit_with_ack(const std::string& event, const my::json::Document& payload,
                         AckCallback cb, int timeout_ms = 5000);
    Status emit_many(const std::string& event, std::vector<my::json::Document> args);

    void on(const std::string& event, EventHandler handler);   // 精确名
    void on_any(EventHandler handler);                          // 兜底(未知事件/调试)
    void on_connect(std::function<void()> cb);
    void on_disconnect(std::function<void()> cb);
    // 实现细化:重连语义不改 on_disconnect 的签名(90% 用户不关心重连),
    // 用独立的 on_reconnecting 回调表达"第 n 次重连尝试即将开始"
    void on_reconnecting(std::function<void(int attempt)> cb);
    void on_error(std::function<void(const std::string& what)> cb);

    Status disconnect();          // 发 "41" + 关 WS;幂等
    bool   connected() const noexcept;
    std::string sid() const;      // 服务端分配的会话 id(日志/排障用)
private:
    struct Impl; std::unique_ptr<Impl> impl_;
};
```

**线程模型**:create/connect 之后,客户端内部**一条接收线程**做唯一读者:
解 EIO 帧 → `2` 立即回 `3` → `42[...]` 解析成 `json::Document` 数组后派发到
用户回调(回调运行在接收线程,**用户回调里不要做长阻塞操作**;需要长处理的
自行入队——项目已有 thread 组件的有界队列可用)。`emit*` 从用户线程调用,
写侧由 httplib 的 write_mutex_ 保护。断开检测:WS 关闭/`1` 帧/ pong 超时 →
`connected()=false` + `on_disconnect`(P1 起触发自动重连状态机)。

### 4.3 与现有组件的关系

- 依赖方向:`socketio → http(WS 传输) + json(序列化) + core(Status)`,无环;
- **不进 no-exceptions 子集**:http 本来就不在子集里(httplib 用异常),
  socketio 跟随;板端交付时 http 整体可选,边界不变;
- 公共 API 零 httplib 类型泄漏(pimpl,和 infer 隔离 `Ort::*` 同一手法)。

---

## 5. 组件落点与构建影响

**推荐:socketio 挂进现有 `http` target,不新建组件。** 理由:socketio 离开
http 无法存在(WS 传输),消费者反正要链 `my_cpp_libs::http`;新建 target 要走
Options/SDK 安装表/Config.cmake.in/打包循环一整串管道改动,收益为零(R5:
不为结构好看制造维护负担)。头文件按目录分开,命名空间独立:

```
include/my_cpp_libs/http/ws.hpp          新:WsSession/WsClient
include/my_cpp_libs/socketio/socketio.hpp 新:my::socketio::Client(http.hpp 不动,
                                           Server 的 web_socket() 加在 ws.hpp 里做自由函数/扩展)
src/http/ws.cpp                           新
src/http/socketio.cpp                     新(或 src/socketio/socketio.cpp,同 target)
tests/test_ws.cpp / tests/test_socketio.cpp  新
tests/integration/socketio_fixture.js     新:真 Node socket.io 服务端(~30 行)
```

构建影响清单:无新三方依赖、无新 CMake 选项(跟随 `MYLIB_ENABLE_HTTP`);
`docs/test-counts.md` 重新生成;README 文档列表加一行;SDK 安装表不变
(http 已覆盖)。**若评审倾向独立 `my_cpp_libs::socketio` target**,管道改动点:
cmake/Options.cmake 加开关、src/CMakeLists.txt 加 target、顶层组件 foreach 列表、
my_cpp_libsConfig.cmake.in、SDK 链接表、打包循环——约半天额外工作,也可行。

---

## 6. 测试计划

延续项目"测试自包含 + 缺依赖时显式 skip"的传统:

1. **原生 WS 回环**(自包含,无外部依赖):WsServer+WsClient 同进程——
   文本/二进制往返、读超时语义(Timeout 后连接可用)、空闲超时关连接、
   关闭握手(status/reason 透传)、handler 内 `request()` 可读 query/header。
2. **socketio 协议回环**(自包含):**测试二进制内手写一个最小 EIO+SIO 服务端**
   (复用 WsServer + 独立实现帧解析)——与客户端实现形成**双实现互拍**,
   防"两边把同一个误解实现成对称的错"。钉住:open→connect 确认→事件往返→
   server ping/client pong→disconnect;异常路径:握手 404、connect_error、
   服务端中途断开、畸形帧(非 `0/1/2/3/4` 开头、JSON 截断)不崩不挂死。
3. **真 Node 对拍**(集成,node 缺失时 skip,模式同 ml 缺 ORT):
   `socketio_fixture.js`(`require('socket.io')`,连接即发 hello、回显 pong_cpp);
   C++ 用例连真服务:connect→emit→收事件→ack(P1)→断连重连(P1)。
   本机 node v26.15.0 ✓;CI 的 GitHub runner 自带 node,`windows-msvc` job
   加一步 `npm i socket.io` 即可跑(不进 fetch-deps,测试期临时装)。
4. **帧序列 golden**:socketio 测试开 verbose 日志输出全部帧,与 Node 侧
   socket.io 调试日志比对一次,固化成期望序列。

---

## 7. 里程碑与工作量

| 里程碑 | 内容 | 验收 | 估计 |
|---|---|---|---|
| **P0** | `Server::web_socket` + `WsClient` + `WsSession`;`socketio::Client` 核心(connect/emit/on/单参数/disconnect/EIO ping 应答);测试 §6.1/§6.2 | win-mingw + win-msvc 双路线全绿;自包含回环过 | 3~5 天(含测试) |
| **P1** ✅ 完成 | ack(emit_with_ack + deadline + 静默取消 + 服务端 ack 请求自动应答)、auto_reconnect(指数退避 + 等量抖动,**状态机跑在接收线程上**——不在本线程 spawn 新线程,从根上避开 self-join/旧 thread 对象 joinable 析构两类竞态)、emit_many、真 Node ack 对拍 | **26/26 绿**(含 4 条真 Node 对拍:事件/鉴权/ack/ping 存活) | 完成 |
| **P2** ✅ 完成 | ~~二进制事件~~ ✅(`emit_binary`/`on_binary`,单附件;真 Node 双向对拍)。~~服务端 HTTPS~~ ✅(`ServerOptions::cert_path/key_path`,SSLServer 基类多态持有)。~~WSS~~ ✅(客户端侧随 TLS 支持实现)。~~多 namespace~~ ✅(`join`/`leave`/`socket("/nsp")` 视图;per-nsp handler/ack/sid;重连自动 rejoin;真 Node 对拍含重连重加入)。~~BINARY_ACK / 带 ack 的二进制~~ ✅(`emit_binary_with_ack` + 服务端 BINARY_ACK 重组;带 ack 的**服务端**二进制事件也自动回空 ack)。~~EIO=3 兼容~~ ✅(`Options::eio_version=3`:两版文本帧编号相同,差异只在握手参数 + 二进制附件帧的 0x04 类型字节前缀;对真 socket.io v2.5.1 对拍——文本/ack/namespace/二进制/二进制+ack 全过) | 图像/频谱帧经 socketio 往返与文件逐字节一致(已做字节级对拍:`socketio_node_binary_*` / `socketio_node_eio3_binary`) | 完成 |

验证路线(按本机开发约定):P0/P1 全部在 win-mingw/win-msvc 主线验证(node
本地可用);WSS 交叉编译部分走同事/CI 路线。

---

## 8. 开放问题(动工前需确认)

| # | 问题 | 影响 |
|---|---|---|
| 1 | ~~**Node 侧 socket.io 版本?**~~ **已实现(P2)**:默认 EIO=4 + `eio_version=3` 选项,对真 socket.io v2.5.1 双向对拍通过。原注更正:EIO=3 的 MESSAGE 仍是 4(与 EIO=4 相同,`engine.io-parser` 2.2.1 源码核实),真正的差异是**二进制附件帧是独立 EIO message 包、帧首要带类型字节 0x04**(encodeBuffer),文本/SIO 帧格式两版完全一致 | — |
| 2 | ~~Node 服务是否大量用 ack?~~ **已实现(P1)**:emit_with_ack + 自动应答;对真 Node 服务的 ack_request/ack 对拍通过 | — |
| 3 | **要不要传二进制(图像/频谱帧)?** 要 → P2 优先级提前;不要 → P2 只留 WSS | 影响排期 |
| 4 | **鉴权方式?** CONNECT 帧 auth 字段(v4 标准)/ 握手 HTTP 头(Authorization,服务端中间件读)/ query token——取决于 Node 侧怎么验 | 接口已都留位,确认后用哪条 |
| 5 | **板端 WS 服务端(P0 的 WsServer)现在要吗?** 还是先只做客户端,服务端等自己的 dashboard 需求 | 不要则 P0 减 ~1 天 |
| 6 | socketio 落点:挂 http target(推荐)还是独立 target | 独立 +半天 |
| 7 | **三方库路线**:直接引入 sioxx(需 vendor Boost+OpenSSL、armv7/aarch64 交叉验证,属同事路线),还是手写先行、pimpl 封装保留 6~12 个月后评估换库(推荐)? | 决定 P0 是否含库集成与交叉验证工作 |
