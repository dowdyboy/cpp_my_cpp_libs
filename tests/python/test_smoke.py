"""my_cpp_libs Python 绑定冒烟测试。

用法:  python test_smoke.py    （PYTHONPATH 指向模块输出目录 build/<preset>/py）
覆盖:
  ① log 初始化/写入/级别/shutdown + eio_version 校验（不需要 node）
  ② socketio 对 https_fixture.js（真 Node TLS 服务）：连接/收事件/发事件/ack
     + P2：二进制收发（带/不带 meta）、二进制+ack、/admin_tls namespace
  ③ EIO=3 对 legacy/legacy_fixture.js（真 Node socket.io v2.5.1）：
     文本 / 二进制双向 / 二进制+ack / namespace
  node 或 socket.io 不可用时对应段 SKIP（退出码仍为 0）。
退出:  0 = OK 或 SKIP；非 0 = FAIL。ctest 匹配 "SMOKE" 标记。
"""
import json
import os
import shutil
import subprocess
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
INTEGRATION = os.path.normpath(os.path.join(HERE, "..", "integration"))
PORT = 31238         # 与 C++ 测试的 31237 错开
LEGACY_PORT = 31239  # 与 ② 也错开（fixture 忽略 hint，listen(0) + 实际上报端口）


def fail(msg):
    print("SMOKE FAIL:", msg)
    sys.exit(1)


def wait_for(pred, timeout_s, interval=0.05):
    deadline = time.time() + timeout_s
    while time.time() < deadline:
        if pred():
            return True
        time.sleep(interval)
    return pred()


def start_fixture(node, script, hint):
    """启动 node fixture 并等 LISTENING。返回 (proc, 实际端口)；失败 (None, 0)。"""
    proc = subprocess.Popen(
        [node, script, str(hint)],
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
    )
    deadline = time.time() + 8
    while time.time() < deadline:
        line = proc.stdout.readline()
        if not line:
            break
        if "LISTENING" in line:
            # "LISTENING <port> <pid>"：端口由 OS 分配（fixture listen(0)），用实际值
            parts = line.split()
            return proc, (int(parts[1]) if len(parts) >= 2 else hint)
        if "Cannot find module" in line or "not recognized" in line:
            break
    # 启动失败：还活着就杀掉（fixture 自带 30s 兜底自退，不留孤儿）
    if proc.poll() is None:
        proc.kill()
        proc.wait(timeout=5)
    return None, 0


def run_tls_section(mod, node):
    """② socketio wss：连接/发/收/ack + P2 二进制/二进制+ack/namespace。"""
    fixture = os.path.join(INTEGRATION, "https_fixture.js")
    proc, port = start_fixture(node, fixture, PORT)
    if proc is None:
        print("  debug: fixture =", fixture)
        print("SMOKE SKIP: fixture 未监听（node 缺 socket.io？"
              "cd tests/integration && npm install socket.io）")
        return False

    try:
        opts = mod.SocketioOptions()
        opts.base_url = f"https://localhost:{port}"
        opts.ca_bundle = os.path.join(INTEGRATION, "testcert.pem")
        client = mod.SocketioClient.create(opts)

        received = []
        echoed = []
        ack_result = {}
        bin_frames = {}  # event -> (meta_json, [bytes])
        bin_outs = []    # [(meta_json, [bytes])]
        bin_ack = {}
        admin_hellos = []
        admin_echos = []
        admin_ack = {}

        client.on("hello_from_tls", lambda args: received.append(args))
        client.on("echo_tls_back", lambda args: echoed.append(args))
        client.on_binary(
            "bin_from_tls",
            lambda meta, bins: bin_frames.__setitem__("bin_from_tls", (meta, bins)))
        client.on_binary(
            "bin_nometa_tls",
            lambda meta, bins: bin_frames.__setitem__("bin_nometa_tls", (meta, bins)))
        client.on_binary(
            "bin_out_tls",
            lambda meta, bins: bin_outs.append((meta, bins)))

        # namespace 视图：handler 先注册（join 后服务端推送才不丢）
        admin = client.socket("/admin_tls")
        admin.on("hello_admin_tls", lambda args: admin_hellos.append(args))
        admin.on("echo_admin_tls_back", lambda args: admin_echos.append(args))

        client.connect()

        # ---- 文本：连接推送 + 回显 + ack ----
        if not wait_for(lambda: len(received) > 0, 5):
            fail("没收到 hello_from_tls")
        client.emit("echo_tls", '{"n": 42}')
        if not wait_for(lambda: len(echoed) > 0, 5):
            fail("没收到 echo_tls_back")

        def on_ack(ok, reply):
            ack_result["ok"] = ok
            ack_result["reply"] = reply

        client.emit_with_ack("echo_tls", '{"n": 7}', on_ack, 3000)
        if not wait_for(lambda: "ok" in ack_result, 5):
            fail("ack 回调没触发")
        if not ack_result["ok"]:
            fail("ack ok=False")

        # ---- P2 二进制：服务端→客户端（带 meta / 不带 meta）----
        if not wait_for(lambda: "bin_from_tls" in bin_frames, 5):
            fail("没收到 bin_from_tls")
        meta, bins = bin_frames["bin_from_tls"]
        if json.loads(meta).get("seq") != 1:
            fail(f"bin_from_tls meta 不对: {meta}")
        if bins != [bytes([0xDE, 0xAD, 0xBE, 0xEF])]:
            fail(f"bin_from_tls 附件不对: {bins!r}")
        if not wait_for(lambda: "bin_nometa_tls" in bin_frames, 5):
            fail("没收到 bin_nometa_tls")
        meta2, bins2 = bin_frames["bin_nometa_tls"]
        if bins2 != [bytes([0x01, 0x02])] or json.loads(meta2) != {}:
            fail(f"bin_nometa_tls 不对: {meta2}, {bins2!r}")

        # ---- P2 二进制：客户端→服务端（无 meta / 带 meta；服务端追加 0xFF 回传）----
        client.emit_binary("bin_in_tls", b"\xAA\xBB")
        if not wait_for(lambda: len(bin_outs) >= 1, 5):
            fail("没收到 bin_out_tls（无 meta 发送路径）")
        meta_o, bins_o = bin_outs[0]
        if json.loads(meta_o).get("len") != 2 or bins_o != [b"\xAA\xBB\xFF"]:
            fail(f"bin_out_tls（无 meta）不对: {meta_o}, {bins_o!r}")

        client.emit_binary("bin_in_tls", '{"tag": "py"}', b"\xCC")
        if not wait_for(lambda: len(bin_outs) >= 2, 5):
            fail("没收到 bin_out_tls（带 meta 发送路径）")
        meta_o, bins_o = bin_outs[1]
        om = json.loads(meta_o)
        if (om.get("echo_meta", {}).get("tag") != "py" or om.get("len") != 1
                or bins_o != [b"\xCC\xFF"]):
            fail(f"bin_out_tls（带 meta）不对: {meta_o}, {bins_o!r}")

        # ---- P2 二进制 + ack ----
        def on_bin_ack(ok, meta_json, bins):
            bin_ack["ok"] = ok
            bin_ack["meta"] = meta_json
            bin_ack["bins"] = bins

        client.emit_binary_with_ack("bin_ack_tls", '{"t": 1}', b"\x11\x22", on_bin_ack, 5000)
        if not wait_for(lambda: "ok" in bin_ack, 5):
            fail("二进制 ack 回调没触发")
        if not bin_ack["ok"]:
            fail("二进制 ack ok=False")
        if json.loads(bin_ack["meta"]).get("got") != 2:
            fail(f"二进制 ack meta 不对: {bin_ack['meta']}")
        if bin_ack["bins"] != [b"\x11\x22\x7F"]:
            fail(f"二进制 ack 附件不对: {bin_ack['bins']!r}")

        # ---- P2 namespace：join → 连接推送 → echo → ack → leave ----
        client.join("/admin_tls")
        if not client.namespace_connected("/admin_tls"):
            fail("join 后 namespace_connected(/admin_tls) 为 False")
        if not wait_for(lambda: len(admin_hellos) > 0, 5):
            fail("没收到 hello_admin_tls")
        admin.emit("echo_admin_tls", '{"v": 9}')
        if not wait_for(lambda: len(admin_echos) > 0, 5):
            fail("没收到 echo_admin_tls_back")

        def on_admin_ack(ok, reply):
            admin_ack["ok"] = ok

        admin.emit_with_ack("echo_admin_tls", '{"v": 10}', on_admin_ack, 5000)
        if not wait_for(lambda: "ok" in admin_ack, 5):
            fail("namespace ack 回调没触发")
        if not admin_ack["ok"]:
            fail("namespace ack ok=False")

        client.leave("/admin_tls")
        if client.namespace_connected("/admin_tls"):
            fail("leave 后 namespace_connected 仍为 True")

        client.disconnect()
        return True
    finally:
        if proc.poll() is None:
            proc.kill()
        proc.wait(timeout=5)


def run_legacy_section(mod, node):
    """③ EIO=3 对 legacy fixture（真 socket.io v2.5.1）：文本/二进制双向/二进制+ack/namespace。"""
    fixture = os.path.join(INTEGRATION, "legacy", "legacy_fixture.js")
    if not os.path.isfile(fixture):
        print("SMOKE NOTE: legacy_fixture.js 不存在，EIO=3 段跳过")
        return
    proc, port = start_fixture(node, fixture, LEGACY_PORT)
    if proc is None:
        print("SMOKE NOTE: legacy socket.io 未安装，EIO=3 段跳过"
              "（cd tests/integration/legacy && npm install socket.io）")
        return

    try:
        opts = mod.SocketioOptions()
        opts.base_url = f"http://127.0.0.1:{port}"
        opts.eio_version = 3
        client = mod.SocketioClient.create(opts)

        received = []
        bin_frames = {}
        bin_outs = []
        bin_ack = {}
        admin_hellos = []
        admin_echos = []
        admin_ack = {}

        client.on("hello_from_node", lambda args: received.append(args))
        client.on_binary(
            "binary_frame",
            lambda meta, bins: bin_frames.__setitem__("binary_frame", (meta, bins)))
        client.on_binary(
            "bin_nometa",
            lambda meta, bins: bin_frames.__setitem__("bin_nometa", (meta, bins)))
        client.on_binary(
            "bin_out",
            lambda meta, bins: bin_outs.append((meta, bins)))
        admin = client.socket("/admin")
        admin.on("hello_admin", lambda args: admin_hellos.append(args))
        admin.on("echo_admin_back", lambda args: admin_echos.append(args))

        client.connect()

        # 文本：连接推送（EIO=3 握手 + SIO CONNECT 全链路）
        if not wait_for(lambda: len(received) > 0, 5):
            fail("[eio3] 没收到 hello_from_node")

        # 二进制接收（EIO=3 附件帧带 0x04 前缀，客户端剥掉后重组）
        if not wait_for(lambda: "binary_frame" in bin_frames, 5):
            fail("[eio3] 没收到 binary_frame")
        meta, bins = bin_frames["binary_frame"]
        if json.loads(meta).get("seq") != 1 or bins != [bytes([0xDE, 0xAD, 0xBE, 0xEF])]:
            fail(f"[eio3] binary_frame 不对: {meta}, {bins!r}")
        if not wait_for(lambda: "bin_nometa" in bin_frames, 5):
            fail("[eio3] 没收到 bin_nometa")
        if bin_frames["bin_nometa"][1] != [bytes([0x01, 0x02])]:
            fail(f"[eio3] bin_nometa 附件不对: {bin_frames['bin_nometa'][1]!r}")

        # 二进制发送（客户端附件帧带 0x04 前缀；服务端收齐后追加 0xFF 回传）
        client.emit_binary("bin_in", b"\xAA\xBB")
        if not wait_for(lambda: len(bin_outs) >= 1, 5):
            fail("[eio3] 没收到 bin_out")
        meta_o, bins_o = bin_outs[0]
        if json.loads(meta_o).get("len") != 2 or bins_o != [b"\xAA\xBB\xFF"]:
            fail(f"[eio3] bin_out 不对: {meta_o}, {bins_o!r}")

        # 二进制 + ack（v2 服务端的 BINARY_ACK 也带 0x04 前缀附件）
        def on_bin_ack(ok, meta_json, bins):
            bin_ack["ok"] = ok
            bin_ack["meta"] = meta_json
            bin_ack["bins"] = bins

        client.emit_binary_with_ack("bin_ack", b"\x11\x22", on_bin_ack, 5000)
        if not wait_for(lambda: "ok" in bin_ack, 5):
            fail("[eio3] 二进制 ack 没触发")
        if (not bin_ack["ok"] or json.loads(bin_ack["meta"]).get("got") != 2
                or bin_ack["bins"] != [b"\x11\x22\x7F"]):
            fail(f"[eio3] 二进制 ack 不对: {bin_ack!r}")

        # 二进制 + ack（带 meta 形态——服务端 handler 兼容两种参数形态）
        bin_ack2 = {}

        def on_bin_ack2(ok, meta_json, bins):
            bin_ack2["ok"] = ok
            bin_ack2["meta"] = meta_json
            bin_ack2["bins"] = bins

        client.emit_binary_with_ack("bin_ack", '{"t": 2}', b"\x33\x44", on_bin_ack2, 5000)
        if not wait_for(lambda: "ok" in bin_ack2, 5):
            fail("[eio3] 二进制 ack（带 meta）没触发")
        if (not bin_ack2["ok"] or json.loads(bin_ack2["meta"]).get("got") != 2
                or bin_ack2["bins"] != [b"\x33\x44\x7F"]):
            fail(f"[eio3] 二进制 ack（带 meta）不对: {bin_ack2!r}")

        # namespace（v2 的 40/admin + 42/admin,... 与 v4 同格式）
        client.join("/admin")
        if not wait_for(lambda: len(admin_hellos) > 0, 5):
            fail("[eio3] 没收到 hello_admin")
        admin.emit("echo_admin", '{"v": 3}')
        if not wait_for(lambda: len(admin_echos) > 0, 5):
            fail("[eio3] 没收到 echo_admin_back")

        def on_admin_ack(ok, reply):
            admin_ack["ok"] = ok

        admin.emit_with_ack("echo_admin", '{"v": 4}', on_admin_ack, 5000)
        if not wait_for(lambda: "ok" in admin_ack, 5):
            fail("[eio3] namespace ack 没触发")
        if not admin_ack["ok"]:
            fail("[eio3] namespace ack ok=False")
        client.leave("/admin")

        client.disconnect()
        print("SMOKE OK (legacy EIO=3 段)")
    finally:
        if proc.poll() is None:
            proc.kill()
        proc.wait(timeout=5)


def main():
    # ---- ① 模块与 log ----
    import my_cpp_libs as mod

    for attr in ("log", "SocketioOptions", "SocketioClient", "SocketioNamespace"):
        if not hasattr(mod, attr):
            fail(f"模块缺少 {attr}")

    # 注意：log 要求至少一个 sink（控制台或文件），全关会被 init 拒绝
    mod.log.init({"level": "Info", "to_console": True})
    if not mod.log.is_initialized():
        fail("log.init 后 is_initialized() 为 False")
    mod.log.info("hello from python binding")
    mod.log.warn("warn 路径也走一遍")
    mod.log.set_level("Debug")
    if mod.log.level() != "Debug":
        fail("set_level/level 不一致")
    mod.log.shutdown()

    # eio_version 校验（create 期 fail-closed，不需要 node）
    bad = mod.SocketioOptions()
    bad.base_url = "http://127.0.0.1:1"
    bad.eio_version = 5
    try:
        mod.SocketioClient.create(bad)
        fail("eio_version=5 应在 create 期被拒")
    except RuntimeError:
        pass

    # ---- ②③ socketio 段（需要 node + socket.io）----
    node = shutil.which("node")
    if node is None:
        print("SMOKE SKIP: node 不在 PATH（socketio 段未测）")
        return
    if not mod.http_tls_enabled():
        print("SMOKE SKIP: 模块未以 TLS 构建（-DMYLIB_ENABLE_HTTP_TLS=ON），wss 段未测")
        return

    if not run_tls_section(mod, node):
        return  # fixture 未监听：已打印 SKIP
    run_legacy_section(mod, node)
    print("SMOKE OK")


if __name__ == "__main__":
    main()