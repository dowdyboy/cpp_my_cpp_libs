#pragma once
// =============================================================================
//  my::http —— HTTP 客户端 + 服务端（封装 cpp-httplib）
//
//  为什么引 cpp-httplib（而不是自己写 HTTP）：
//    * 一个 MIT 单头文件同时覆盖 client 和 server，不需要 OpenSSL/zlib 也能编；
//    * HTTP/1.1 的细节（keep-alive、分块、multipart、超时、header 大小写）自己做
//      要几百行且容易踩坑 —— 这是"写出来一定错"的那一类；
//    * 已验证：MinGW / MSVC / armv7（PetaLinux SDK）都能编，strip 后约 290 KB。
//
//  与项目其余组件一致的约定：
//    * 公共头**不出现** httplib 的任何类型（pimpl 隔离，和 infer 隔离 Ort::* 一样）；
//    * 失败一律 `Status`；HTTP 状态码在 `Response::status` 里，不当错误；
//    * 4xx/5xx 不算 `Status` 失败 —— 网络层成功就返回 Response，业务自己判断。
//
//  线程：Server 内部是线程池（编译期 CPPHTTPLIB_THREAD_POOL_COUNT，
//  CMake 变量 MYLIB_HTTP_THREAD_POOL 可配；板端建议 2）。
//  Client 不是线程安全的：一个线程一个 Client。
// =============================================================================

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "my_cpp_libs/core/status.hpp"
#include "my_cpp_libs/export.hpp"
#include "my_cpp_libs/json/json.hpp"

namespace my::http {

using Headers = std::vector<std::pair<std::string, std::string>>;

/// WebSocket 会话，定义在 ws.hpp（同 http 组件）。这里只前向声明，让 Server
/// 能声明 web_socket() 路由而不必把 ws.hpp 拉进公共头的包含图。
class WsSession;

// =============================================================================
//  请求 / 响应
// =============================================================================
struct Request {
    std::string method;
    std::string path;    ///< 不含 query，如 "/api/item/42"
    std::string body;
    Headers     headers;
    /// URL 查询参数：/x?a=1&b=2 → {{"a","1"},{"b","2"}}
    std::vector<std::pair<std::string, std::string>> query;
    /// 路径参数：路由写 /api/item/:id → {{"id","42"}}
    std::vector<std::pair<std::string, std::string>> params;

    /// 取 header（名字大小写不敏感）
    MYLIB_API std::string header(std::string_view name) const;
    /// 取 query 参数；没有则返回空串
    MYLIB_API std::string query_param(std::string_view name) const;
    /// 取路径参数；没有则返回空串
    MYLIB_API std::string param(std::string_view name) const;

    /// 把 body 当 JSON 解析
    MYLIB_API Result<my::json::Document> json() const;
};

struct Response {
    int         status = 200;
    Headers     headers;
    std::string body;

    MYLIB_API void set_header(const std::string& name, const std::string& value);
    MYLIB_API void set_content(std::string content,
                               const std::string& content_type = "text/plain; charset=utf-8");
    MYLIB_API void set_json(const my::json::Document& doc);

    /// 统一的错误体：{"error": "..."}，方便上位机/Flask 侧直接解析
    MYLIB_API void set_error(int code, std::string message);
};

// =============================================================================
//  客户端
// =============================================================================
struct ClientOptions {
    /// 形如 "http://192.168.1.50:5000"；"https://…" 仅在 TLS 构建
    /// （-DMYLIB_ENABLE_HTTP_TLS=ON + OpenSSL）下支持，否则 create() 明确报 Unsupported
    std::string base_url;
    int         connect_timeout_ms = 2000;
    int         read_timeout_ms    = 5000;
    std::string user_agent         = "my_cpp_libs-http/0.1";

    // ---- TLS（仅 MYLIB_ENABLE_HTTP_TLS 构建生效；非 TLS 构建忽略这两个字段） ----
    /// CA bundle 文件（PEM）。空 = 系统默认信任库；自签证书就指向那张证书。
    std::string ca_bundle;
    /// 主机名校验（默认开：证书 SAN/CN 必须匹配 URL 主机名）。
    /// 关掉只跳过名字检查，证书链校验仍然生效。
    bool verify_hostname = true;
};

class Client {
public:
    Client();
    ~Client();
    Client(Client&&) noexcept;
    Client& operator=(Client&&) noexcept;
    Client(const Client&)            = delete;
    Client& operator=(const Client&) = delete;

    MYLIB_API static Result<Client> create(const ClientOptions& options);

    /// 通用请求。path 可以带 query，如 "/api/x?a=1"
    MYLIB_API Result<Response> request(const std::string& method, const std::string& path,
                                       const std::string& body = std::string{},
                                       const std::string& content_type = std::string{},
                                       const Headers&     extra_headers = {});

    MYLIB_API Result<Response> get(const std::string& path);
    MYLIB_API Result<Response> post(const std::string& path, const std::string& body,
                                    const std::string& content_type = "application/json");
    MYLIB_API Result<Response> put(const std::string& path, const std::string& body,
                                   const std::string& content_type = "application/json");
    MYLIB_API Result<Response> del(const std::string& path);

    /// 2xx 才返回 Document；非 2xx → RuntimeError（消息里带状态码和 body 前 200 字节）
    MYLIB_API Result<my::json::Document> get_json(const std::string& path);
    MYLIB_API Result<Response> post_json(const std::string& path,
                                         const my::json::Document& doc);

    MYLIB_API bool valid() const noexcept;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

// =============================================================================
//  服务端
// =============================================================================
struct ServerOptions {
    std::string host              = "0.0.0.0";
    std::uint16_t port            = 8080;  ///< 0 = 让系统分配（用 port() 取）
    int         read_timeout_s    = 5;
    int         write_timeout_s   = 5;
    std::size_t max_payload_bytes = 8 * 1024 * 1024;

    // ---- TLS（服务端 HTTPS；需 -DMYLIB_ENABLE_HTTP_TLS=ON 构建） ----
    /// 证书（PEM）与私钥路径。**两者都设置**才启用 HTTPS；只设一个 → InvalidArgument；
    /// 非 TLS 构建下设置它们 → create() 明确报 Unsupported（fail-closed）。
    std::string cert_path;
    std::string key_path;
    /// mTLS（可选）：客户端 CA 证书文件 / 目录。都留空 = 不校验客户端证书。
    std::string client_ca_cert_file_path;
    std::string client_ca_cert_dir_path;
    /// Windows 专用取舍：false（默认）= SO_EXCLUSIVEADDRUSE，端口被占用时 create()
    /// 能发现；true = SO_REUSEADDR，重启后能立刻重绑，但同一端口也能被第二个 Server
    /// 绑上（请求随机分流）。POSIX 下始终保留 SO_REUSEADDR（不允许重复监听）。
    bool reuse_addr = false;
};

class Server {
public:
    using Handler = std::function<void(const Request&, Response&)>;

    Server();
    ~Server();
    Server(Server&&) noexcept;
    Server& operator=(Server&&) noexcept;
    Server(const Server&)            = delete;
    Server& operator=(const Server&) = delete;

    /// 创建并**绑定**端口（端口被占用在这里就能发现）
    MYLIB_API static Result<Server> create(const ServerOptions& options);

    /// 注册路由。支持 GET/POST/PUT/PATCH/DELETE/OPTIONS；
    /// 其它方法返回 Errc::Unsupported（不再静默忽略）。
    MYLIB_API Status route(const std::string& method, const std::string& path, Handler handler);
    MYLIB_API void   get(const std::string& path, Handler handler);
    MYLIB_API void   post(const std::string& path, Handler handler);
    MYLIB_API void   put(const std::string& path, Handler handler);
    MYLIB_API void   patch(const std::string& path, Handler handler);
    MYLIB_API void   del(const std::string& path, Handler handler);
    MYLIB_API void   options(const std::string& path, Handler handler);

    /// 注册 WebSocket 路由（httplib 的 Server::WebSocket，与 HTTP 路由同端口
    /// 同监听——Upgrade 握手本来就是一次 HTTP 请求）。
    ///
    /// handler **每连接一次**，跑在线程池 worker 上，阻塞读循环直到返回或
    /// close()；一条 WS 连接终身占一个 worker（池大小 = MYLIB_HTTP_THREAD_POOL，
    /// 默认 4，板端建议 2）——WS 连接数接近池大小时 HTTP 路由会排队，部署要算账。
    ///
    /// handler 抛异常：记 stderr 后关闭该连接（其余连接不受影响）。
    /// handler 里用 WsSession::receive(timeout>0) 可实现带空闲超时的读循环。
    MYLIB_API Status web_socket(const std::string& path, std::function<void(WsSession&)> handler);

    /// 静态文件目录（可选）。目录本身必须是 UTF-8 路径；Windows 上 httplib 的静态文件
    /// 读取仍走 ANSI，因此非 ASCII 目录会在这里被明确拒绝（而不是静默 404）。
    MYLIB_API Status set_mount_point(const std::string& mount_point, const std::string& dir);

    /// 阻塞直到 stop()
    MYLIB_API Status listen();
    /// 后台线程启动（测试/业务里非阻塞启动）
    MYLIB_API Status listen_async();
    /// 停止。常规路径会 join 监听线程；**如果是在 handler 内部调用，只置停止标志并
    /// detach（否则监听线程 join worker、worker 等监听线程会死锁），返回时线程可能
    /// 还没退出。需要确认“彻底停了”请轮询 running()==false 后再析构。**
    MYLIB_API void stop();

    MYLIB_API std::uint16_t port() const;
    MYLIB_API bool          running() const;

private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

}  // namespace my::http
