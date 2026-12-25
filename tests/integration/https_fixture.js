// =============================================================================
//  https_fixture.js —— TLS 对拍服务端（HTTPS + 同服务器 socket.io over wss）
//
//  用法:  node https_fixture.js <port>
//  依赖:  本目录 npm install socket.io（与 socketio_fixture.js 共用）
//  证书:  本目录 testcert.pem / testcert.key
//         （自签测试证书，100 年有效，SAN=DNS:localhost,IP:127.0.0.1——
//          仅供测试，私钥不是秘密；C++ 客户端拿 testcert.pem 当 CA bundle）
//
//  端点:
//    GET /ping          -> "pong"                （https 客户端对拍）
//    socket.io（同一 TLS 服务器）:
//      连接即推 "hello_from_tls"
//      收 "echo_tls"    -> 回 "echo_tls_back" + ack（wss + ack 对拍）
//      P2 绑定冒烟（test_smoke.py 用，纯增量——C++ tls 测试不碰这些）:
//        连接即推 "bin_from_tls"（meta+Buffer）/ "bin_nometa_tls"（Buffer）
//        收 "bin_in_tls"  -> 回 "bin_out_tls"（末尾追加 0xFF）
//        收 "bin_ack_tls" -> ack 携带二进制（BINARY_ACK）
//      /admin_tls namespace: 连接即推 "hello_admin_tls"；
//        收 "echo_admin_tls" -> 回 "echo_admin_tls_back" + ack
//
//  输出约定: 启动成功打印 "LISTENING <port> <pid>"
//  兜底: 30 秒后自动退出
// =============================================================================
"use strict";

const https = require("https");
const fs = require("fs");
const path = require("path");
const { Server } = require("socket.io");

const port = parseInt(process.argv[2] || "31237", 10);
const dir = __dirname;

const server = https.createServer({
    key: fs.readFileSync(path.join(dir, "testcert.key")),
    cert: fs.readFileSync(path.join(dir, "testcert.pem")),
});

server.on("request", (req, res) => {
    if (req.url === "/ping") {
        res.writeHead(200, { "Content-Type": "text/plain" });
        res.end("pong");
        return;
    }
    res.writeHead(404);
    res.end();
});

const io = new Server(server, { pingInterval: 2000, pingTimeout: 8000 });

io.on("connection", (socket) => {
    socket.emit("hello_from_tls", { hello: true });

    // P2 绑定冒烟：二进制事件（带 meta / 不带 meta）
    socket.emit("bin_from_tls", { seq: 1 }, Buffer.from([0xDE, 0xAD, 0xBE, 0xEF]));
    socket.emit("bin_nometa_tls", Buffer.from([0x01, 0x02]));

    // 收客户端二进制事件：兼容 (meta, buf) 与 (buf)；回传末尾追加 0xFF
    socket.on("bin_in_tls", (a, b) => {
        const meta = Buffer.isBuffer(a) ? {} : (a || {});
        const buf = Buffer.isBuffer(a) ? a : (Buffer.isBuffer(b) ? b : Buffer.alloc(0));
        socket.emit("bin_out_tls", { echo_meta: meta, len: buf.length },
                    Buffer.concat([buf, Buffer.from([0xFF])]));
    });

    // 二进制 + ack：ack 携带二进制（socket.io 自动编码为 BINARY_ACK）。
    // 兼容 (meta, buf, ack) 与 (buf, ack) 两种形态（无 meta 发送时 ack 落在第 2 位）
    socket.on("bin_ack_tls", (a, b, c) => {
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

    socket.on("echo_tls", (payload, ack) => {
        socket.emit("echo_tls_back", { echo: payload });
        if (typeof ack === "function") ack({ ok: true });
    });
});

// P2 绑定冒烟：/admin_tls namespace
const admin = io.of("/admin_tls");
admin.on("connection", (socket) => {
    socket.emit("hello_admin_tls", { ns: "/admin_tls" });
    socket.on("echo_admin_tls", (payload, ack) => {
        socket.emit("echo_admin_tls_back", { echo: payload });
        if (typeof ack === "function") ack({ ok: true });
    });
});

// 端口一律由 OS 分配（listen(0)），实际端口打在 LISTENING 行里由调用方解析——
// 杜绝 EADDRINUSE flake。argv[2] 保留为历史参数，不再使用。
server.listen(0, () => {
    console.log("LISTENING " + server.address().port + " " + process.pid);
});

// 兜底自退出：正常由测试用 taskkill/kill 收尾，这里只防孤儿
setTimeout(() => process.exit(0), 30000);
