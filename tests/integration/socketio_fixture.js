// =============================================================================
//  socketio_fixture.js —— 真 Node socket.io 服务端，给 C++ 客户端做集成对拍
//
//  用法:  node socketio_fixture.js <port>
//  依赖:  本目录 npm install socket.io（一次性）
//
//  行为（与 docs/15 的 P0/P1 验证点对应）:
//    * 连接即推 "hello_from_node"（验证服务端→客户端事件）
//    * 收 "ping_cpp" 回 "pong_cpp" 带原样 payload（验证客户端→服务端事件）
//    * 收 "auth_echo" 回 "auth_result" 带 handshake.auth（验证 CONNECT 鉴权载荷）
//    * pingInterval=1500/pingTimeout=8000：服务端主动 ping，客户端必须自动
//      回 Engine.IO pong，否则 8 秒后被踢——连接能活过 2 秒即为 pong 路径正确
//
//  输出约定: 启动成功打印 "LISTENING <port> <pid>"（测试读这行判活 + 拿 pid 收尾）
//  兜底: 30 秒后自动退出（测试进程崩溃时不留下孤儿 node）
// =============================================================================
"use strict";

const http = require("http");
const { Server } = require("socket.io");

// 端口一律由 OS 分配（listen(0)），实际端口打在 LISTENING 行里由调用方解析——
// 彻底杜绝"上一个测试的进程还没放掉端口"造成的 EADDRINUSE（实测过这种 flake）。
// argv[2] 保留为历史参数，不再使用。
const server = http.createServer();
const io = new Server(server, {
    pingInterval: 1500,
    pingTimeout: 8000,
});

io.on("connection", (socket) => {
    socket.emit("hello_from_node", { hello: true });

    // P2 二进制对拍：连接即推两个二进制事件（带 meta / 不带 meta）
    socket.emit("binary_frame", { seq: 1 }, Buffer.from([0xDE, 0xAD, 0xBE, 0xEF]));
    socket.emit("bin_nometa", Buffer.from([0x01, 0x02]));

    // 收客户端的二进制事件：兼容 (meta, buf) 与 (buf) 两种形态；
    // 回传时在末尾追加 0xFF（验证客户端发送 + 服务端接收 + 客户端重组）
    socket.on("bin_in", (a, b) => {
        const meta = Buffer.isBuffer(a) ? {} : (a || {});
        const buf = Buffer.isBuffer(a) ? a : (Buffer.isBuffer(b) ? b : Buffer.alloc(0));
        socket.emit("bin_out", { echo_meta: meta, len: buf.length },
                    Buffer.concat([buf, Buffer.from([0xFF])]));
    });

    socket.on("ping_cpp", (payload) => {
        socket.emit("pong_cpp", { echo: payload });
    });

    socket.on("auth_echo", () => {
        socket.emit("auth_result", socket.handshake.auth || {});
    });

    // P1 ack 对拍：客户端 emit_with_ack("ack_request", ...) → 这里必须用
    // socket.io 的 ack 回调应答（参考实现的线格式 = 43<id>[...]）
    socket.on("ack_request", (payload, ack) => {
        if (typeof ack === "function") ack({ echo: payload });
    });

    // P2 二进制 + ack 对拍：客户端 emit_binary_with_ack("bin_ack", meta, buf)
    // → ack 携带二进制（socket.io 自动升级为 BINARY_ACK = 46<id>[...]+附件帧）：
    //   客户端 cb 收到 (ok=true, meta={got:len}, binaries=[buf+0x7F])
    // 兼容 (meta, buf, ack) 与 (buf, ack) 两种形态（无 meta 发送时 ack 落在第 2 位）
    socket.on("bin_ack", (a, b, c) => {
        let meta = {}, buf = Buffer.alloc(0), ack;
        if (Buffer.isBuffer(a)) {
            buf = a;
            ack = b;
        } else {
            meta = a || {};
            buf = Buffer.isBuffer(b) ? b : Buffer.alloc(0);
            ack = c;
        }
        if (typeof ack === "function") {
            ack({ got: buf.length }, Buffer.concat([buf, Buffer.from([0x7F])]));
        }
    });

    // P2 对拍控制：客户端 emit "server_close" → 服务端主动关连接
    // （验证 auto_reconnect + namespace 重加入）
    socket.on("server_close", () => {
        socket.disconnect(true);
    });
});

// P2 多 namespace 对拍：/admin namespace
const admin = io.of("/admin");
admin.on("connection", (socket) => {
    socket.emit("hello_admin", { ns: "/admin" });
    socket.on("echo_admin", (payload, ack) => {
        socket.emit("echo_admin_back", { echo: payload });
        if (typeof ack === "function") ack({ ok: true, echo: payload });
    });
});

server.listen(0, () => {
    console.log("LISTENING " + server.address().port + " " + process.pid);
});

// 兜底自退出：正常情况下测试会用 taskkill/kill 收尾，这里只是防孤儿
setTimeout(() => process.exit(0), 30000);
