// =============================================================================
//  legacy_fixture.js —— 真 Node socket.io v2.5.1（EIO=3）服务端，
//                        给 C++ 客户端 eio_version=3 做集成对拍
//
//  用法:  node legacy_fixture.js        （在本目录运行；依赖一次性
//        `npm install socket.io`，package.json 钉 2.5.1）
//
//  行为与 socketio_fixture.js（v4）对齐：事件名/语义完全一致，两套对拍测试
//  共享同一组断言逻辑。差异只在协议层（由被测客户端的 eio_version 覆盖）：
//    * EIO=3：二进制附件帧是独立 EIO message 包、帧首带类型字节 0x04
//      （engine.io-parser 2.x encodeBuffer；socket.io-parser 3.x 的
//      BINARY_EVENT/BINARY_ACK 编号与 v5 相同：5/6）；
//    * v2 握手没有 CONNECT auth 载荷（鉴权走 URL query，socket.handshake.auth
//      为 undefined），故 auth_echo 仅作诊断，eio3 测试不断言它。
//
//  输出约定: 启动成功打印 "LISTENING <port> <pid>"（测试读这行判活 + 拿 pid 收尾）
//  兜底: 30 秒后自动退出（测试进程崩溃时不留下孤儿 node）
// =============================================================================
"use strict";

const http = require("http");
// socket.io 2.x：module.exports = Server，可直接调用（不必 new）
const server = http.createServer();
const io = require("socket.io")(server, {
    pingInterval: 1500,
    pingTimeout: 8000,
});

io.on("connection", (socket) => {
    socket.emit("hello_from_node", { hello: true });

    // 二进制对拍：连接即推两个二进制事件（带 meta / 不带 meta）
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

    // v2 的鉴权走 query（CONNECT 包无 auth 载荷）；此 handler 仅作诊断
    socket.on("auth_echo", () => {
        socket.emit("auth_result", socket.handshake.query || {});
    });

    // 文本 ack 对拍：客户端 emit_with_ack("ack_request", ...) → 43<id>[...]
    socket.on("ack_request", (payload, ack) => {
        if (typeof ack === "function") ack({ echo: payload });
    });

    // 二进制 + ack 对拍：ack 携带二进制（socket.io v2 的 socket.js 同样按
    // hasBin 自动编码为 BINARY_ACK：46<id>[...] + 0x04 前缀附件帧）。
    // 兼容 (meta, buf, ack) 与 (buf, ack) 两种形态——客户端无 meta 发送时
    // 服务端收到的参数少一个，ack 会落在第 2 位（实测踩过：不兼容则 ack 永不触发）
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

    socket.on("server_close", () => {
        socket.disconnect(true);
    });
});

// 多 namespace 对拍：/admin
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