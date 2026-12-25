// =============================================================================
//  my_cpp_libs Python 绑定（host-only 可选组件，-DMYLIB_ENABLE_PYTHON=ON）
//
//  定位：给**研究/原型工作流**用——在 Python（如 conda t2）里用同一套 C++ 实现
//  做实时联调与数据处理，板端跑同一份代码。不是给板端用的（板端没有 Python 运行时）。
//
//  v2 暴露面（刻意收窄，够用且稳）：
//    * my_cpp_libs.log        —— init/级别/输出/shutdown
//    * my_cpp_libs.SocketioOptions / SocketioClient —— socket.io 客户端全
//      P0+P1+P2 API（二进制事件 / 带 ack 的二进制 / 多 namespace / EIO=3 选项）
//    * my_cpp_libs.SocketioNamespace —— namespace 视图（持父客户端强引用，
//      GC 顺序安全：视图活着 ⇒ 客户端活着）
//  未绑定（按需增量）：dsp/infer/json/http/net/… 的绑定面更大，等真实使用反馈再铺。
//
//  约定：
//    * **JSON 边界用字符串**：payload 进 = JSON 字符串（非法即抛 ValueError），
//      reply/args 出 = JSON 字符串（Python 侧 json.loads）。v1 不引 pybind11-json，
//      少一个依赖；需要 py 对象直转时再升级。
//    * **失败抛异常**：C++ 的 Status 失败 → py::runtime_error（带 to_string()）。
//      库"对外 API 不用异常"的承诺是给 C++ 消费者的；Python 绑定抛异常才是惯用法。
//    * **回调跑在库的接收线程上**：所有用户回调都先取 GIL 再进 Python。
//      回调里不要调 disconnect()/销毁 Client（同 C++ 侧的约定）。
// =============================================================================

#include <pybind11/pybind11.h>
#include <pybind11/functional.h>
#include <pybind11/stl.h>

#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "my_cpp_libs/log/log.hpp"
#include "my_cpp_libs/socketio/socketio.hpp"

namespace py = pybind11;

namespace {

[[noreturn]] void raise_status(const my::Status& st) {
    // pybind11 没有 py::runtime_error 别名；用规范做法设 Python 异常再抛
    // error_already_set（等价于在 Python 里 raise RuntimeError(...)）
    PyErr_SetString(PyExc_RuntimeError, st.to_string().c_str());
    throw py::error_already_set();
}

my::json::Document parse_json(const std::string& text, const char* what) {
    auto d = my::json::Document::parse(text);
    if (!d) {
        throw py::value_error(std::string(what) + " 不是合法 JSON: " + d.status().to_string());
    }
    return std::move(d.value());
}

my::log::Level parse_level(const std::string& name) {
    if (name == "Trace")    return my::log::Level::Trace;
    if (name == "Debug")    return my::log::Level::Debug;
    if (name == "Info")     return my::log::Level::Info;
    if (name == "Warn")     return my::log::Level::Warn;
    if (name == "Error")    return my::log::Level::Error;
    if (name == "Critical") return my::log::Level::Critical;
    if (name == "Off")      return my::log::Level::Off;
    throw py::value_error("未知的日志级别: " + name);
}

/// Python bytes（pybind11 自动转成 std::string 进来）→ C++ 附件字节数组
std::vector<std::uint8_t> to_u8(const std::string& s) {
    return std::vector<std::uint8_t>(s.begin(), s.end());
}

/// C++ 二进制附件数组 → Python list[bytes]（回调里用；调用方须已持 GIL）
std::vector<py::bytes> to_py_bytes(const std::vector<std::vector<std::uint8_t>>& bins) {
    std::vector<py::bytes> out;
    out.reserve(bins.size());
    for (const auto& b : bins) {
        out.emplace_back(reinterpret_cast<const char*>(b.data()), b.size());
    }
    return out;
}

/// Python 侧 namespace 视图：持父 SocketioClient Python 对象的**强引用**——
/// GC 顺序安全（SocketioNamespace 活着 ⇒ 父客户端必然活着，不会出现悬垂的
/// Client*）。全部方法委托给 C++ 的 Client::socket(nsp) 视图（per-nsp 的
/// handler/ack/sid 都存在 Client 侧，视图只是轻量入口）。
struct NsView {
    py::object  parent;  ///< 父 SocketioClient 的强引用（防 GC）
    std::string nsp;
    my::socketio::Client& client() const {
        return parent.cast<my::socketio::Client&>();
    }
};

}  // namespace

#ifndef MYLIB_PY_VERSION
#  define MYLIB_PY_VERSION "dev"
#endif

PYBIND11_MODULE(my_cpp_libs, m) {
    m.doc() = "my_cpp_libs Python 绑定（host-only）：log + socketio（全 P0+P1+P2 API）。"
              "JSON 边界用字符串、二进制用 bytes；失败抛 runtime_error/value_error；"
              "回调在库的接收线程触发（已自动取 GIL），回调里勿 disconnect/销毁。";
    m.attr("__version__") = MYLIB_PY_VERSION;

    // 构建期能力探测：测试脚本据此决定 wss 段是跑还是 SKIP（无 TLS 构建不静默假绿）
    m.def("http_tls_enabled", [] {
#ifdef MYLIB_HTTP_TLS
        return true;
#else
        return false;
#endif
    });

    // =========================================================================
    //  my_cpp_libs.log
    // =========================================================================
    auto log = m.def_submodule("log", "日志（spdlog 后端；未 init 也能用，落 stderr）");

    py::enum_<my::log::Level>(log, "Level")
        .value("Trace",    my::log::Level::Trace)
        .value("Debug",    my::log::Level::Debug)
        .value("Info",     my::log::Level::Info)
        .value("Warn",     my::log::Level::Warn)
        .value("Error",    my::log::Level::Error)
        .value("Critical", my::log::Level::Critical)
        .value("Off",      my::log::Level::Off)
        .export_values();

    log.def("init", [](py::dict cfg) {
        my::log::Config c;  // 默认值即库的默认值
        if (cfg.contains("logger_name"))        c.logger_name = py::cast<std::string>(cfg["logger_name"]);
        if (cfg.contains("level"))              c.level       = parse_level(py::cast<std::string>(cfg["level"]));
        if (cfg.contains("to_console"))         c.to_console  = py::cast<bool>(cfg["to_console"]);
        if (cfg.contains("use_color"))          c.use_color   = py::cast<bool>(cfg["use_color"]);
        if (cfg.contains("file_path"))          c.file_path   = py::cast<std::string>(cfg["file_path"]);
        if (cfg.contains("rotate_bytes"))       c.rotate_bytes  = py::cast<std::size_t>(cfg["rotate_bytes"]);
        if (cfg.contains("rotate_files"))       c.rotate_files  = py::cast<std::size_t>(cfg["rotate_files"]);
        if (cfg.contains("async"))              c.async        = py::cast<bool>(cfg["async"]);
        if (cfg.contains("async_queue_size"))   c.async_queue_size = py::cast<std::size_t>(cfg["async_queue_size"]);
        if (cfg.contains("async_block_on_full")) c.async_block_on_full = py::cast<bool>(cfg["async_block_on_full"]);
        if (cfg.contains("pattern"))            c.pattern      = py::cast<std::string>(cfg["pattern"]);
        if (auto st = my::log::init(c); !st) raise_status(st);
    });

    log.def("debug", [](const std::string& msg) { my::log::write(my::log::Level::Debug, msg); });
    log.def("info",  [](const std::string& msg) { my::log::write(my::log::Level::Info, msg); });
    log.def("warn",  [](const std::string& msg) { my::log::write(my::log::Level::Warn, msg); });
    log.def("error", [](const std::string& msg) { my::log::write(my::log::Level::Error, msg); });
    log.def("critical", [](const std::string& msg) { my::log::write(my::log::Level::Critical, msg); });
    log.def("flush", [] { my::log::flush(); });
    log.def("set_level", [](const std::string& name) { my::log::set_level(parse_level(name)); });
    log.def("level", [] {
        switch (my::log::level()) {
            case my::log::Level::Trace:    return "Trace";
            case my::log::Level::Debug:    return "Debug";
            case my::log::Level::Info:     return "Info";
            case my::log::Level::Warn:     return "Warn";
            case my::log::Level::Error:    return "Error";
            case my::log::Level::Critical: return "Critical";
            default:                       return "Off";
        }
    });
    log.def("is_initialized", [] { return my::log::is_initialized(); });
    log.def("shutdown", [] { my::log::shutdown(); });

    // =========================================================================
    //  my_cpp_libs.SocketioOptions / SocketioClient
    // =========================================================================
    py::class_<my::socketio::Options>(m, "SocketioOptions",
        "socket.io 客户端选项。base_url 支持 http/https/ws/wss；"
        "https/wss 需要库以 TLS 构建（MYLIB_ENABLE_HTTP_TLS=ON）。")
        .def(py::init<>())
        .def_readwrite("base_url",               &my::socketio::Options::base_url)
        .def_readwrite("path",                   &my::socketio::Options::path)
        .def_readwrite("eio_version",            &my::socketio::Options::eio_version)
        .def_readwrite("query",                  &my::socketio::Options::query)
        .def_readwrite("headers",                &my::socketio::Options::headers)
        .def_readwrite("auth_json",              &my::socketio::Options::auth_json)
        .def_readwrite("connect_timeout_ms",     &my::socketio::Options::connect_timeout_ms)
        .def_readwrite("auto_reconnect",         &my::socketio::Options::auto_reconnect)
        .def_readwrite("reconnect_delay_ms",     &my::socketio::Options::reconnect_delay_ms)
        .def_readwrite("reconnect_max_backoff_ms", &my::socketio::Options::reconnect_max_backoff_ms)
        .def_readwrite("ca_bundle",             &my::socketio::Options::ca_bundle)
        .def_readwrite("verify_hostname",       &my::socketio::Options::verify_hostname);

    using Client = my::socketio::Client;
    py::class_<Client, std::unique_ptr<Client>>(m, "SocketioClient",
        "socket.io 客户端（move-only，Python 侧用 GC 管理生命周期）。\n"
        "回调都在库的接收线程触发（已取 GIL）；回调里不要 disconnect()/销毁本对象。")
        .def_static("create",
            [](const my::socketio::Options& o) {
                auto r = Client::create(o);
                if (!r) raise_status(r.status());
                return std::make_unique<Client>(std::move(r.value()));
            },
            py::arg("options"))

        .def("connect", [](Client& c) {
                if (auto st = c.connect(); !st) raise_status(st);
            },
            "同步完成握手（WS → EIO open → CONNECT）。失败抛异常。")

        .def("emit",
            py::overload_cast<const std::string&>(&Client::emit),
            py::arg("event"),
            "发无参事件：42[\"evt\"]")
        .def("emit",
            [](Client& c, const std::string& event, const std::string& payload_json) {
                if (auto st = c.emit(event, parse_json(payload_json, "payload")); !st) raise_status(st);
            },
            py::arg("event"), py::arg("payload_json"),
            "发单参数事件：42[\"evt\",<payload>]。payload_json 非法抛 ValueError。")
        .def("emit_many",
            [](Client& c, const std::string& event, const std::string& args_json) {
                auto arr = parse_json(args_json, "args");
                if (!arr.is_array()) throw py::value_error("args_json 必须是 JSON 数组");
                std::vector<my::json::Document> args;
                for (const auto& v : arr.raw()) args.emplace_back(v);
                if (auto st = c.emit_many(event, std::move(args)); !st) raise_status(st);
            },
            py::arg("event"), py::arg("args_json"),
            "发多参数事件：42[\"evt\",a1,a2,...]。args_json 必须是 JSON 数组。")

        .def("emit_with_ack",
            [](Client& c, const std::string& event, const std::string& payload_json,
               py::function cb, int timeout_ms) {
                auto payload = parse_json(payload_json, "payload");
                auto st = c.emit_with_ack(
                    event, payload,
                    [cb = std::move(cb)](bool ok, const my::json::Document& reply) {
                        py::gil_scoped_acquire g;
                        cb(ok, reply.dump());
                    },
                    timeout_ms);
                if (!st) raise_status(st);
            },
            py::arg("event"), py::arg("payload_json"), py::arg("callback"),
            py::arg("timeout_ms") = 5000,
            "带 ack 的 emit。callback(ok: bool, reply_json: str) 在接收线程触发；"
            "超时 ok=False。disconnect() 会静默取消未完成的 ack。")
        .def("emit_with_ack",
            [](Client& c, const std::string& event, py::function cb, int timeout_ms) {
                auto st = c.emit_with_ack(
                    event,
                    [cb = std::move(cb)](bool ok, const my::json::Document& reply) {
                        py::gil_scoped_acquire g;
                        cb(ok, reply.dump());
                    },
                    timeout_ms);
                if (!st) raise_status(st);
            },
            py::arg("event"), py::arg("callback"), py::arg("timeout_ms") = 5000,
            "带 ack 的无参 emit。")

        .def("on",
            [](Client& c, const std::string& event, py::function cb) {
                c.on(event, [cb = std::move(cb)](const my::json::Document& args) {
                    py::gil_scoped_acquire g;
                    cb(args.dump());
                });
            },
            py::arg("event"), py::arg("callback"),
            "注册具名事件回调。callback(args_json)：args_json 是参数数组的 JSON"
            "（不含事件名）。可多次注册，按顺序调用。")
        .def("on_any",
            [](Client& c, py::function cb) {
                c.on_any([cb = std::move(cb)](const std::string& event,
                                              const my::json::Document& args) {
                    py::gil_scoped_acquire g;
                    cb(event, args.dump());
                });
            },
            py::arg("callback"),
            "兜底回调：callback(event, args_json)，任何事件都触发。")
        .def("on_connect",
            [](Client& c, py::function cb) {
                c.on_connect([cb = std::move(cb)] {
                    py::gil_scoped_acquire g;
                    cb();
                });
            },
            py::arg("callback"), "连接/重连成功时触发。")
        .def("on_disconnect",
            [](Client& c, py::function cb) {
                c.on_disconnect([cb = std::move(cb)] {
                    py::gil_scoped_acquire g;
                    cb();
                });
            },
            py::arg("callback"), "断开时触发（每个连接周期一次）。")
        .def("on_reconnecting",
            [](Client& c, py::function cb) {
                c.on_reconnecting([cb = std::move(cb)](int attempt) {
                    py::gil_scoped_acquire g;
                    cb(attempt);
                });
            },
            py::arg("callback"), "自动重连：每次尝试前触发，attempt 从 1 开始。")
        .def("on_error",
            [](Client& c, py::function cb) {
                c.on_error([cb = std::move(cb)](const std::string& what) {
                    py::gil_scoped_acquire g;
                    cb(what);
                });
            },
            py::arg("callback"), "协议/回调错误通知（不致命）。")

        // ---- P2：二进制事件 / 带 ack 的二进制 ----
        .def("emit_binary",
            [](Client& c, const std::string& event, const std::string& binary) {
                if (auto st = c.emit_binary(event, to_u8(binary)); !st) raise_status(st);
            },
            py::arg("event"), py::arg("binary"),
            "发二进制事件（单附件、无 meta）：451-[<evt>,{占位符}] + 二进制帧。"
            "binary 为 bytes。")
        .def("emit_binary",
            [](Client& c, const std::string& event, const std::string& meta_json,
               const std::string& binary) {
                if (auto st = c.emit_binary(event, parse_json(meta_json, "meta"),
                                            to_u8(binary)); !st) {
                    raise_status(st);
                }
            },
            py::arg("event"), py::arg("meta_json"), py::arg("binary"),
            "发带 meta 的二进制事件。对端（JS 侧）收到 (meta, Buffer)。")
        .def("on_binary",
            [](Client& c, const std::string& event, py::function cb) {
                c.on_binary(event,
                    [cb = std::move(cb)](const my::json::Document& meta,
                                         const std::vector<std::vector<std::uint8_t>>& bins) {
                        py::gil_scoped_acquire g;
                        cb(meta.dump(), to_py_bytes(bins));
                    });
            },
            py::arg("event"), py::arg("callback"),
            "注册 BINARY_EVENT 回调。callback(meta_json: str, binaries: list[bytes])："
            "meta 是第一个非占位符参数（没有则为 \"{}\"），binaries 按附件序。")
        .def("emit_binary_with_ack",
            [](Client& c, const std::string& event, const std::string& binary,
               py::function cb, int timeout_ms) {
                auto st = c.emit_binary_with_ack(
                    event, to_u8(binary),
                    [cb = std::move(cb)](bool ok, const my::json::Document& meta,
                                         const std::vector<std::vector<std::uint8_t>>& bins) {
                        py::gil_scoped_acquire g;
                        cb(ok, meta.dump(), to_py_bytes(bins));
                    },
                    timeout_ms);
                if (!st) raise_status(st);
            },
            py::arg("event"), py::arg("binary"), py::arg("callback"),
            py::arg("timeout_ms") = 5000,
            "带 ack 的二进制事件（无 meta）。callback(ok, meta_json, binaries) 在接收"
            "线程触发；超时 ok=False。服务端回 BINARY_ACK（可带附件）时触发。")
        .def("emit_binary_with_ack",
            [](Client& c, const std::string& event, const std::string& meta_json,
               const std::string& binary, py::function cb, int timeout_ms) {
                auto st = c.emit_binary_with_ack(
                    event, parse_json(meta_json, "meta"), to_u8(binary),
                    [cb = std::move(cb)](bool ok, const my::json::Document& meta,
                                         const std::vector<std::vector<std::uint8_t>>& bins) {
                        py::gil_scoped_acquire g;
                        cb(ok, meta.dump(), to_py_bytes(bins));
                    },
                    timeout_ms);
                if (!st) raise_status(st);
            },
            py::arg("event"), py::arg("meta_json"), py::arg("binary"), py::arg("callback"),
            py::arg("timeout_ms") = 5000,
            "带 ack 的二进制事件（带 meta）。")

        // ---- P2：多 namespace ----
        .def("join",
            [](Client& c, const std::string& nsp) {
                if (auto st = c.join(nsp); !st) raise_status(st);
            },
            py::arg("nsp"),
            "加入 namespace（同步：发 40/nsp 并等确认）。\"/\" 在 connect() 时已加入。"
            "重连（手动或自动）会自动重新加入所有已 join 的 namespace。")
        .def("leave",
            [](Client& c, const std::string& nsp) {
                if (auto st = c.leave(nsp); !st) raise_status(st);
            },
            py::arg("nsp"), "离开 namespace（发 41/nsp）。主 namespace 用 disconnect()。")
        .def("namespace_connected", &Client::namespace_connected, py::arg("nsp"),
             "该 namespace 当前是否已连接。")
        .def("namespace_sid", &Client::namespace_sid, py::arg("nsp"),
             "该 namespace 的 sid（CONNECT 确认里服务端给的）。")
        .def("socket",
            [](py::object self, const std::string& nsp) {
                NsView v;
                v.parent = std::move(self);  // 强引用 → GC 顺序安全
                v.nsp    = nsp;
                return v;
            },
            py::arg("nsp"),
            "获取 namespace 视图（SocketioNamespace）。用法与 Client 的 emit/on 一致，"
            "只是全部走该 namespace；视图持本客户端的强引用（视图活着 ⇒ 客户端活着）。")

        .def("disconnect", [](Client& c) {
                if (auto st = c.disconnect(); !st) raise_status(st);
            },
            "主动断开（幂等）。未完成的 ack 被静默取消。")
        .def("connected", &Client::connected)
        .def("sid", &Client::sid, "SIO socket id（重连后更新）。");

    // =========================================================================
    //  my_cpp_libs.SocketioNamespace —— namespace 视图（GC 安全，见 NsView）
    // =========================================================================
    py::class_<NsView>(m, "SocketioNamespace",
        "namespace 视图（轻量对象）：全部方法走该 namespace。持父 SocketioClient "
        "的强引用（GC 顺序安全：视图活着 ⇒ 客户端活着）。回调约定同 SocketioClient。")
        .def("emit",
            [](NsView& self, const std::string& event) {
                if (auto st = self.client().socket(self.nsp).emit(event); !st) raise_status(st);
            },
            py::arg("event"), "在该 namespace 发无参事件。")
        .def("emit",
            [](NsView& self, const std::string& event, const std::string& payload_json) {
                if (auto st = self.client().socket(self.nsp)
                                 .emit(event, parse_json(payload_json, "payload")); !st) {
                    raise_status(st);
                }
            },
            py::arg("event"), py::arg("payload_json"), "在该 namespace 发单参数事件。")
        .def("emit_many",
            [](NsView& self, const std::string& event, const std::string& args_json) {
                auto arr = parse_json(args_json, "args");
                if (!arr.is_array()) throw py::value_error("args_json 必须是 JSON 数组");
                std::vector<my::json::Document> args;
                for (const auto& v : arr.raw()) args.emplace_back(v);
                if (auto st = self.client().socket(self.nsp).emit_many(event, std::move(args)); !st) {
                    raise_status(st);
                }
            },
            py::arg("event"), py::arg("args_json"), "在该 namespace 发多参数事件。")
        .def("emit_with_ack",
            [](NsView& self, const std::string& event, const std::string& payload_json,
               py::function cb, int timeout_ms) {
                auto payload = parse_json(payload_json, "payload");
                auto st = self.client().socket(self.nsp).emit_with_ack(
                    event, payload,
                    [cb = std::move(cb)](bool ok, const my::json::Document& reply) {
                        py::gil_scoped_acquire g;
                        cb(ok, reply.dump());
                    },
                    timeout_ms);
                if (!st) raise_status(st);
            },
            py::arg("event"), py::arg("payload_json"), py::arg("callback"),
            py::arg("timeout_ms") = 5000,
            "在该 namespace 带 ack 的 emit。callback(ok, reply_json)。")
        .def("emit_with_ack",
            [](NsView& self, const std::string& event, py::function cb, int timeout_ms) {
                auto st = self.client().socket(self.nsp).emit_with_ack(
                    event,
                    [cb = std::move(cb)](bool ok, const my::json::Document& reply) {
                        py::gil_scoped_acquire g;
                        cb(ok, reply.dump());
                    },
                    timeout_ms);
                if (!st) raise_status(st);
            },
            py::arg("event"), py::arg("callback"), py::arg("timeout_ms") = 5000,
            "在该 namespace 带 ack 的无参 emit。")
        .def("emit_binary",
            [](NsView& self, const std::string& event, const std::string& binary) {
                if (auto st = self.client().socket(self.nsp).emit_binary(event, to_u8(binary)); !st) {
                    raise_status(st);
                }
            },
            py::arg("event"), py::arg("binary"), "在该 namespace 发二进制事件（无 meta）。")
        .def("emit_binary",
            [](NsView& self, const std::string& event, const std::string& meta_json,
               const std::string& binary) {
                if (auto st = self.client().socket(self.nsp).emit_binary(
                        event, parse_json(meta_json, "meta"), to_u8(binary)); !st) {
                    raise_status(st);
                }
            },
            py::arg("event"), py::arg("meta_json"), py::arg("binary"),
            "在该 namespace 发带 meta 的二进制事件。")
        .def("emit_binary_with_ack",
            [](NsView& self, const std::string& event, const std::string& binary,
               py::function cb, int timeout_ms) {
                auto st = self.client().socket(self.nsp).emit_binary_with_ack(
                    event, to_u8(binary),
                    [cb = std::move(cb)](bool ok, const my::json::Document& meta,
                                         const std::vector<std::vector<std::uint8_t>>& bins) {
                        py::gil_scoped_acquire g;
                        cb(ok, meta.dump(), to_py_bytes(bins));
                    },
                    timeout_ms);
                if (!st) raise_status(st);
            },
            py::arg("event"), py::arg("binary"), py::arg("callback"),
            py::arg("timeout_ms") = 5000,
            "在该 namespace 带 ack 的二进制事件（无 meta）。")
        .def("emit_binary_with_ack",
            [](NsView& self, const std::string& event, const std::string& meta_json,
               const std::string& binary, py::function cb, int timeout_ms) {
                auto st = self.client().socket(self.nsp).emit_binary_with_ack(
                    event, parse_json(meta_json, "meta"), to_u8(binary),
                    [cb = std::move(cb)](bool ok, const my::json::Document& meta,
                                         const std::vector<std::vector<std::uint8_t>>& bins) {
                        py::gil_scoped_acquire g;
                        cb(ok, meta.dump(), to_py_bytes(bins));
                    },
                    timeout_ms);
                if (!st) raise_status(st);
            },
            py::arg("event"), py::arg("meta_json"), py::arg("binary"), py::arg("callback"),
            py::arg("timeout_ms") = 5000,
            "在该 namespace 带 ack 的二进制事件（带 meta）。")
        .def("on",
            [](NsView& self, const std::string& event, py::function cb) {
                self.client().socket(self.nsp).on(
                    event, [cb = std::move(cb)](const my::json::Document& args) {
                        py::gil_scoped_acquire g;
                        cb(args.dump());
                    });
            },
            py::arg("event"), py::arg("callback"),
            "注册该 namespace 的具名事件回调。callback(args_json)。")
        .def("on_binary",
            [](NsView& self, const std::string& event, py::function cb) {
                self.client().socket(self.nsp).on_binary(
                    event, [cb = std::move(cb)](const my::json::Document& meta,
                                                const std::vector<std::vector<std::uint8_t>>& bins) {
                        py::gil_scoped_acquire g;
                        cb(meta.dump(), to_py_bytes(bins));
                    });
            },
            py::arg("event"), py::arg("callback"),
            "注册该 namespace 的 BINARY_EVENT 回调。callback(meta_json, binaries)。")
        .def("connected",
            [](NsView& self) { return self.client().namespace_connected(self.nsp); },
            "该 namespace 当前是否已连接。")
        .def("sid",
            [](NsView& self) { return self.client().namespace_sid(self.nsp); },
            "该 namespace 的 sid。")
        .def("disconnect",
            [](NsView& self) {  // namespace 视图的"断开" = leave
                if (auto st = self.client().leave(self.nsp); !st) raise_status(st);
            },
            "离开该 namespace（= Client::leave）。");
}
