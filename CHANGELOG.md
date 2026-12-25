# 变更记录

## 0.1.11（unreleased）—— WebSocket、Socket.IO 客户端、TLS（客户端侧）与 Python 绑定

新增 `my::http` 的 WebSocket 扩展、`my::socketio` 客户端（对端：Node socket.io 服务）、
TLS（客户端侧 https/wss）与可选的 Python 绑定模块。
设计依据、线格式出处与测试策略见 [docs/15](docs/15-实时通信-WebSocket与SocketIO.md)。

### 新能力

1. **原生 WebSocket**（httplib 内置能力的薄封装，零新增依赖）：
   * `Server::web_socket(path, handler)`：与 HTTP 路由同端口同监听（Upgrade 本来就是一次
     HTTP 请求）；每连接一个 `WsSession`——`receive` 带超时语义（Timeout 后连接仍可用）、
     `send_text`/`send_binary`、`close`、`request()` 可见握手 query/header（鉴权用）；
   * `WsClient`：`create` 即完成 Upgrade 握手；文本/二进制、读超时、关闭语义；
     `wss://` 在无 SSL 构建明确 `Unsupported`（fail-closed，不静默降级）。
2. **Socket.IO 客户端**（`my::socketio::Client`，手写 EIO=4 + Socket.IO v5 协议层；
   为什么不引三方库的对比见 docs/15 §2.2）：直连 WS 握手、CONNECT（含 auth 载荷）、
   JSON 事件双向（`emit`/`emit_many`）、Engine.IO ping 自动应答（`2`→`3`、`2probe`→`3probe`）、
   断连检测、手动/自动重连。接收线程单读者模型，`emit` 可与读并发。
   * **P1：ack**——`emit_with_ack`（带 deadline；`disconnect()`/析构静默取消未完成 ack，
     同 socket.io JS 语义；服务端→客户端的 ack 请求自动回空 ack，不挂服务端回调）；
   * **P1：自动重连**——`auto_reconnect` + 指数退避（`reconnect_delay_ms` 起、×2、
     `reconnect_max_backoff_ms` 封顶）+ 等量抖动；重连状态机跑在接收线程上（不 spawn
     新线程，从根上避开 self-join / 旧 thread 对象 joinable 析构两类竞态），
     `on_reconnecting(attempt)` 回调；重连成功后 `on_connect` 再次触发、sid 更新。
   * **P2：二进制事件**——`emit_binary` / `on_binary`：BINARY_EVENT（单附件）
     发送 + 接收（占位符重组），真 Node 服务双向对拍；
   * **P2：带 ack 的二进制**——`emit_binary_with_ack`：服务端 BINARY_ACK
     （`46<id>[...]` + 附件帧）重组后回调；带 ack 的**服务端**二进制事件也在
     收齐附件后自动回空 ack（与文本 EVENT 的自动 ack 同语义，不挂服务端回调）；
   * **P2：多 namespace**——`join`/`leave`/`namespace_connected`/`namespace_sid` +
     `socket("/nsp")` 轻量视图（emit/on/ack/binary 全走该 namespace）；per-nsp 独立
     handler/ack id/sid；重连自动 rejoin；真 Node 对拍（含重连重加入）；
   * **P2：EIO=3 兼容**——`Options::eio_version=3`（默认 4）：两版文本帧编号相同
     （open=0/ping=2/pong=3/message=4，engine.io-parser 2.x 源码核实），差异只有
     握手 URL 的 EIO 参数 + 二进制附件帧——EIO=3 里每个附件是独立 EIO message 包、
     帧首要带类型字节 0x04；对**真 socket.io v2.5.1**（tests/integration/legacy/）
     双向对拍：文本/ack/namespace/二进制/二进制+ack 全过。
3. **TLS（客户端 + 服务端）**：`MYLIB_ENABLE_HTTP_TLS=ON` + `MYLIB_OPENSSL_ROOT`
   （OpenSSL 不进 resources/——体积大且分平台 ABI，msys2 ucrt64 / conda Library / 官方包均可）。
   客户端：`https://` HTTP + `wss://`（WsClient/socketio）全链路，链校验与主机名校验都在
   （`ca_bundle` / `verify_hostname`）。服务端：`ServerOptions::cert_path` / `key_path` 启用
   HTTPS（httplib 的 SSLServer 继承自 Server，`unique_ptr<Server>` 基类多态持有，虚析构安全；
   选项校验前移到 Impl 分配之前，失败不携带半初始化对象），mTLS 可选（`client_ca_cert_*`）。
   Windows 上 httplib 的 Schannel 根证书校验需链 `crypt32`（已处理）。
4. **Python 绑定（host-only 可选，`MYLIB_ENABLE_PYTHON=ON`）**：`my_cpp_libs` 模块
   （pybind11，产物 `build/<preset>/py/`）——v2 暴露 `log`、`SocketioClient`（全
   P0+P1+P2 API：文本/二进制/ack/多 namespace/EIO=3 选项）与 `SocketioNamespace`
   （namespace 视图；持父客户端 Python 对象的强引用，GC 顺序安全——视图活着 ⇒
   客户端活着）。JSON 边界用字符串、二进制用 bytes、失败抛 Python 异常、回调自动取
   GIL。MinGW 下运行时 DLL 自动拷到模块目录（Python 3.8+ 不再搜 PATH）。研究/原型
   工作流：t2 等 Python 环境里调同一套 C++ 实现。

### 快速收尾（构建可用性）

* **test_framework.hpp 的 include 命名空间污染修复**：`<io.h>`/`<unistd.h>` 移出
  `namespace mytest`——老交叉工具链（gcc 9.3/glibc 2.31）上 `::write` 解析失败导致
  linux-x64 交叉测试整组编不过的问题，根治（此前 Windows/aarch64 靠包含链侥幸躲过）。
* **win-msvc 预设生成器** → `Visual Studio 17 2022`（本机 VS 2022；原 VS 2026 生成器
  在本机报"找不到实例"）。
* **linux-armv7 / armv7-static 预设**：`MYLIB_ARMV7_REAL_COMPILER=ON`（工具链新选项，
  默认 OFF）——绕过 Xilinx SDK 启动器的 `-D` 引号剥离缺陷，改用真编译器 + PATH 加
  SDK 的 `usr/bin`；选项开启但真编译器缺失时 configure 直接 FATAL_ERROR（fail-closed）。
* `scripts/build-all.ps1` 六目标实测全过（含上述修复）。

### 测试（+57 条，全仓 521 注册 / 523 ctest）

* `ws` 套件 15 条：文本/二进制/1MB 大批量/Unicode 往返、客户端与服务端两侧读超时语义、
  关闭语义、握手元数据、HTTP+WS 同服务器共存、并发连接、异常 handler 隔离、URL 校验；
* `socketio` 套件 36 条：**自包含最小 EIO+SIO 服务端**（独立第二实现，双实现互拍，钉死
  线格式/握手/ping-pong/断连/畸形帧/鉴权/并发/**ack 双向**/自动重连/**EIO=3 附件帧
  0x04 前缀双向与畸形类型字节容错**）+ **真 Node socket.io 对拍 11 条**（v4：事件双向、
  鉴权线格式、ack 线格式、10 秒 ping 存活、**二进制双向、多 namespace + 重连重加入、
  二进制+ack**；v2.5.1 legacy 夹具：**文本/ack/namespace、二进制双向、二进制+ack**）；
* `tls` 套件 6 条（仅 TLS 构建真跑，其余 SKIP）：https 客户端 + 自签 CA 链校验、
  主机名校验开/关/无 CA 三路径、socket.io over wss 全链路（连接/事件/ack）、无 CA 拒绝、
  **服务端 HTTPS 往返**、**HTTPS 服务器上的 wss**；
* Node 夹具全部改为 **listen(0) + 实际上报端口**（调用方解析）——杜绝"上一个测试的
  进程还没放掉端口"造成的 EADDRINUSE flake（实测过这种抖动）；
* `python_smoke`（仅 `MYLIB_ENABLE_PYTHON=ON` 构建注册）：log + socketio wss 对真 Node
  TLS 服务全链路（含 P2 二进制收发/二进制+ack/namespace）+ legacy socket.io v2.5.1 的
  EIO=3 对拍（legacy 依赖缺失时该段 SKIP）；
* 构建矩阵全绿：win-mingw / win-mingw-tls / win-msvc（ORT）/ win-ubsan
  521/521（二进制口径；ctest 523 含 2 条守卫）；aarch64 / armv7（含测试）交叉
  编译链接复验通过；win-py 未复跑（Python 绑定面未变，文本路径已由
  `tls_socketio_wss` 覆盖）。`tests/integration/node_modules/`（含 `legacy/`）不进 git。

### 顺带修复

* `WsSession::request()` 的悬垂引用：三元表达式 `impl_ ? *impl_->req : Request{}` 的复合
  类型规则会把真值分支也变成 prvalue（临时拷贝），返回的引用指向已销毁对象 → 调用方
  读悬垂内存（实测 0xC0000005）。改为两分支皆左值 + 函数局部 static 空对象。
* tests/CMakeLists：`socketio_node_` / `tls_` 加入 strict-skip 豁免（环境/构建决定跳过，
  同 `serial_`——否则 ORT 构建下 `--fail-on-skip` 会把 SKIP 判成失败）。
* **`MYLIB_TEST_INTEGRATION_DIR` 支持 configure 期覆盖**（tests/CMakeLists.txt）：socketio/TLS
  的 Node 集成用例夹具路径原硬编码构建机源码目录——交叉编译产物部署到别的机器跑测试时
  找不到夹具（11 条集成用例全 SKIP）。现在可 `-DMYLIB_TEST_INTEGRATION_DIR=<目标机路径>`
  覆盖，缺省仍 = 源码目录（Windows 本机构建零影响）。实测：aarch64 交叉编译部署树莓派
  （Debian 13 / glibc 2.41 / ARM GNU 14.2 工具链）全量 521 条 **502 过 / 19 环境性跳过 / 0 失败**，
  含 11 条真 Node 对拍（socket.io 4.8.4 + legacy 2.5.1，node v20.19.2）。
* **`Server::create()` 半初始化对象崩溃**：选项校验失败曾在 Impl 分配**之后**提前返回
  （impl_ 在而 svr 空），失败对象的析构走 `~Server → stop() → svr->stop()` 空指针解引用
  （实测 SIGSEGV）。校验前移到 make_shared 之前 + `stop()` 加空 svr 守卫 + SSLServer
  构造失败路径 `svr.reset()`。
* **集成夹具 `bin_ack` handler 参数形态不兼容**：只认 `(meta, buf, ack)`，客户端**无
  meta** 发二进制+ack 时服务端收到 `(buf, ack)`，ack 落在第 2 位 → 永不应答（实测：
  Python 冒烟 EIO=3 段超时）。三个夹具（socketio/https/legacy）已兼容两种形态；
  C++ 测试此前只测带 meta 路径所以没暴露。

## 0.1.10（2026-11-22）—— DSP P0/P1：契约修复 + 复数基带/流式/重采样/分帧/测量

这一版把 `assess/dsp-roadmap-2026-11-22.md` 的 P0（契约/正确性）与 P1（新能力）全部落地。
DSP 用例 63 → **141**（`dsp 58 + dsp_stream 13 + dsp_complex 11 + dsp_stream2 7 +
dsp_resample 7 + dsp_framing 12 + dsp_design 12 + dsp_measure 8 + dsp_gen 9 + dsp_wav 4`）；
全仓 464 条用例在 MinGW、MSVC、`-fno-exceptions` 子集三套构建上全绿。

### P0：契约修复（每条先有红用例，再改实现）

1. **`welch` 奇数 nfft 直接拒绝**：奇数 nfft 的顶 bin 不是 Nyquist，单边谱 2 倍定标不成立
   （实测满幅单音 -6.021 dB）。要奇数长度请先补零到偶数。
2. **AGC 语义 + 限幅**：增益下降用 attack、上升用 release（旧实现反了），新增
   `max_output` 逐样本限幅；静音后 10 ms 满幅突发过冲从 35.6 dB 降到 0 dB，稳态
   target_rms 不变。
3. **解调默认值/参数**：AM/FM 默认 cutoff 从 `fs/200` 改成 `min(fs/8, 4 kHz)`
   （4k 采样、50 Hz 调制相关从 -0.824 变 +0.991）；`demod_fsk` 校验
   `0 < space < mark < fs/2`；`demod_bpsk` 在 `|CFO|≈fs/4` 的平方环模糊区返回
   `OutOfRange`，补零从 4× 降到 `next_pow2(n)` 并加 1M 样本上限。
4. **流式非有限输入**：`FirFilter`/`BiquadFilter`/`ComplexFirFilter`/`ComplexMixer`
   的 `process()` 返回 `InvalidArgument` 且状态不变；`BiquadFilter::process_inplace`
   把坏点输出 0、复位状态，后续干净样本可恢复（旧实现一个 NaN 永久污染 z1/z2）。
5. **分配与内存上限**：Welch 改批量 FFT + 128 KiB 分块复用缓冲，`analyze(8192)`
   从 162 次/869 KB 降到约 40~48 次/430 KB；`fft`/`welch`/`analyze`/`demod_bpsk`/
   `detect_bursts` 加尺寸上限，避免 `bad_alloc` 穿出 `Result`；`decimate` 抽头数
   改 `size_t` 计算并限制 factor。
6. **分类跨采样率稳定**：CW/FM 不再用固定 30 Hz 瞬时频率门限，改用
   `Features::spectral_concentration`（峰值功率/总功率，CW≈0.57~0.67、
   FM≈0.18~0.22）+ `inst_freq_quiet`；同一 CW 在 8k/48k/192k 都判 CW。
7. **文档同步**：docs/02、docs/08、README 的能力表/契约/已知限制更新；
   `docs/test-counts.md` 由 `mylib_tests --list` 重新生成。

### P1：新能力

1. **复数基带（IQ）链路**：`ComplexSpectrum` + 复 `welch`/`find_peaks`/CFAR、
   复 `analyze`/`detect_bursts`、复 `fir_apply`/`decimate`、`ComplexFirFilter`、
   复数 AGC（按幅度、不改相位）；`ComplexMixer` 允许负频率（上变频）。
2. **流式前端**：`Stft`（任意块长、帧起点）、`RollingWelch`（指数平均）、
   `BurstTracker`（自适应噪声底 + 迟滞 + 边界细化，直接输出 `BurstSegment.samples`）；
   `FirFilter`/`ComplexFirFilter`/`Decimator` 新增零分配 `process_into()`。
3. **有理数重采样**：`resample()` / `Resampler`（Kaiser 窗 sinc，K=32、beta=8；
   48k→8k / 48k→44.1k 实测 SNR >90 dB；流式与批量逐点一致）。
4. **按指标滤波设计**：`fir_design()`（Kaiser 窗，按通带/阻带/衰减自动估阶）、
   `biquad_cascade()`（Butterworth / Chebyshev-I / Chebyshev-II，低/高通，1~8 阶）、
   `make_kaiser_window()`；系数 float 存储并复核极点稳定性。
5. **同步/分帧**：`find_sync_word`（容错汉明距离）、`differential_decode`（解 BPSK
   π 模糊）、`build_frame`/`FrameReader`（MSB-first `sync|len|payload|crc16`，
   CRC 复用 `core::codec`；坏帧跳过不吞后续好帧，长度先比 max_payload 再分配）。
6. **测量/生成/工具**：`measure.hpp`（rms/crest/EVM/M2M4 SNR/CFO/占用带宽/THD/SINAD）、
   `gen.hpp`（tone/AM/FM/ASK/FSK/BPSK/QPSK/AWGN/CFO）、`dsp_lab` CLI
   （WAV PCM16 / 裸 float32 → JSON 报告）、`example_dsp_selftest`
   （生成→解调→BER/相关的板上自检）。

### 验证

| 配置 | 结果 |
|---|---|
| MinGW x64 Release | **466/466 CTest 通过**（464 用例 + 2 守卫），0 告警 |
| MSVC x64 Release | DSP 10 个套件 **141/141** 通过（全仓 478/478 CTest，含 cv 12） |
| `-fno-exceptions` 子集 | **272/272 CTest 通过**（270 用例 + 2 守卫） |
| ASan + UBSan（WSL，DSP 10 套件） | **141/141 通过**，无 sanitizer 报告 |
| 探针 | odd nfft 拒绝；AGC 过冲 0 dB；默认 demod 相关 +0.991；FSK 非法参数 3/3 拒绝；BPSK 1010 Hz 返回 `OutOfRange`；CW 跨 fs 全判 CW |

### 已知限制（继续留在路线图）

- 重采样 K/beta 固定，过渡带不能按需收窄；两端有约 K=32 样本过渡区；
- Chebyshev-II 的 `freq_hz` 按"阻带边缘"解释（不是 -3 dB 点）；极低截止频率下
  float 系数量化会让实际 DC 增益漂移；
- `BurstTracker` 的噪声底下限 1e-6，零噪声合成信号会给出很大的 `peak_db`；
- QAM/OFDM/信道编码/盲均衡仍未做（docs/08 §8 的升级路径不变）。


## 0.1.9 之后的巡检修复（已包含在 0.1.10）—— 巡检 A/B 修复与 Tier 1 新能力

### 第四轮巡检 Tier 0（2026-11-21）

这一轮把 `assess/audit-2026-11-21.md` 里的 **13 条 A 级**、测试安全网和发布链一次修完
（只保留 B/C 级长尾，见该报告 §3/§4）：

1. **JSON 深度与数值边界**：`Document::parse` 在进入 nlohmann 前做词法深度扫描
   （`kMaxNestingDepth=256`，正确跳过字符串/转义），15000 层 `[` 现在返回 `ParseError`
   而不是 0xC00000FD 栈溢出；`merge_into` 的递归也有同样兜底。`get<T>` 对整型做
   范围/整值检查：`get<unsigned short>(70000)`、`get<int>(2^32)`、`get<int>(1e300)`、
   `get<int>(1.9)` 全部返回 `ParseError`，不再静默回绕/UB。
2. **dsp 非有限输入**：`welch` / `analyze` / `demod_am|fm|ask|fsk|bpsk` 入口统一
   `isfinite` 检查（O(N)），返回 `InvalidArgument` 并带第一个非法下标；`detect_bursts`
   保持裸 vector 签名，非有限输入返回空表并在头文件写明。单个 NaN 不再换来
   `classify=noise, confidence=1.000` / 8065 段假突发。
3. **net 地址族与 UDP 截断**：空 host 的 passive 解析优先 `AF_INET`（Windows 上
   `bind({"",0})` 的 IPv4 现在可达；要 IPv6/双栈显式传 `"::"`，并尽力设
   `IPV6_V6ONLY=0`）；POSIX `recv_from` 改用 `recvmsg(MSG_TRUNC)` 拿真实长度、
   Windows 把 `WSAEMSGSIZE` 映射成同一个 `Errc::OutOfRange`，不再"平台 A 报错、
   平台 B 静默交付半条报文"。
4. **`PeriodicTask` 生命周期**：状态收进 `shared_ptr<State>`，线程不再捕获 `this`；
   `join_mutex_` 串行化 `joinable/join/detach`，并发 `stop()` 不会双 join；回调线程内
   销毁任务只置停止标志并 detach，State 保活到线程退出（原实现是 UAF）。
5. **`Result<T>` 禁止 Ok 构造**：`Result(Status)` 检查 `status.ok()`，命中即打印一行
   线索后 abort，消灭"`ok()==false` 但 `status().ok()==true`"的非法对象。
6. **serial POSIX 挂断**：`read_some` 检查 `POLLERR/POLLHUP/POLLNVAL`，`read()==0`
   映射 `IoError`（不再是 Ok/0 让调用方 100% CPU 空转）；PTY 对端关闭用例在 Linux 实跑。
7. **log 异步 flush**：先取 logger/pool 再出锁，异步模式等待 `queue_size()==0`
   （最多 2s，best effort），20 万行 + flush 后立即退出不再丢尾行。
8. **ml sidecar**：`load_sidecar` 全量 try/catch + `is_array/is_object/is_string`
   校验（畸形 `name:123` 返回 `ParseError`，不再抛 nlohmann 异常）；显式指定的
   sidecar 不存在返回 `NotFound`（自动推导缺失仍允许）。
9. **cv 深度**：`cv::prepare` 拒绝非 `CV_8U` 输入（16U/32F 不再被饱和/错读），
   `load` 文档写明只保证 8U。
10. **infer 后端选择**：格式→后端严格匹配（`.onnx` 只试 ORT、`.param` 只试 ncnn），
    不匹配直接 `Unsupported`，不再把 `.onnx` 交给 ncnn 产生误导性 `RuntimeError`。
11. **测试安全网**：`failures()/skips()` 改 atomic；子线程断言会置 `thread_failure`
    并由主线程转成失败；新增 `--min-suite=name:N` 与 `tests/CMakeLists.txt` 的每套件
    下限（整套 `test_*.cpp` 掉出 `_test_sources` 时不再全绿）；崩溃处理器改用
    `write(2)`；`cross` job 的架构校验从"打印"变成 `file`/`readelf` 断言。
12. **发布/部署链**：包内新增 `BUILD-INFO.txt`（commit/编译器/target/组件）；
    `.git/refs/heads/*` + `.git/index` 计入 configure 依赖（BuildInfo 不再滞后）；
    `package-all.ps1` 脏树直接失败（`-AllowDirty` 逃生）、干净 clone 自动建日志目录；
    `release.ps1` 自动创建 annotated tag 并校验指向 HEAD；`verify-package.ps1` 校验
    `BUILD-INFO` 与 `-StrictCommit`；Windows 专用 preset 补 `condition`；
    `deploy-and-bench.ps1` 默认改 `linux-armv7-static`，显式 `::` 时不再拷需要 GLIBC_2.38
    的 ORT 1.23.2，优先用 petalinux2020 的 1.18.1；补 `examples/15_serial_demo`。
13. **用例数单一来源**：新增 `tools/gen_test_counts.py`，从 `mylib_tests --list` 生成
    `docs/test-counts.md`，`linux-cv` job 里 `--check`；README/docs 里的手写数字同步到
    Tier 0 后的值（382 全组件 / 370 无 cv / 184 noex）。

**验证**：

| 配置 | 结果 |
|---|---|
| MinGW x64 Release（clean build） | **372/372 CTest 通过**（370 用例 + 2 守卫），0 告警 |
| MSVC x64 Release（ORT+OpenCV+ncnn） | **384/384 通过**（382 用例 + 2 守卫） |
| `-fno-exceptions` 子集 | **186/186 通过**（184 用例 + 2 守卫） |
| WSL Ubuntu 24.04（serial PTY） | serial 19/19 通过（含 `serial_pty_peer_close_reports_io_error`） |
| 关键探针 | 15000 层 JSON → ParseError；`bind({"",0})` IPv4 可达；UDP 100B/`recv_from(10)` → OutOfRange；NaN 正弦 → InvalidArgument；`get<unsigned short>(70000)` → ParseError |

### Tier 1（2026-11-21）—— codec / crash / TcpServer

#### `core::codec`（header-only）
- CRC：`crc16_ccitt`（CCITT-FALSE，check `0x29B1`）、`crc16_modbus`（`0x4B37`）、
  `crc32_ieee`（ISO-HDLC / zlib，`0xCBF43926`），以及 `Crc32/Crc16Ccitt/Crc16Modbus`
  增量类（`value()` 才做 xorout）。
- hex / base64（标准 + URL-safe、可无 padding、解码忽略空白、失败不改 `out`）。
- COBS：编码结果含末尾 `0x00`；`cobs_max_encoded_size(n)=n+n/254+2`；
  `*_into` 零分配接口，cap 不足 `OutOfRange` 且不写 dst。
- 6 条用例：标准 CRC check 值、增量 vs 一次性、RFC 4648 base64、COBS 规范向量、
  全 256 字节往返、254/255 边界、`*_into` 与 vector 版逐字节一致、非法输入。
- 文档：[docs/14-协议编解码与崩溃捕获.md](docs/14-协议编解码与崩溃捕获.md) §1。

#### `core::crash`
- `crash::install()/uninstall()`：POSIX `sigaction` 接管 SIGSEGV/SIGABRT/SIGFPE/SIGILL/SIGBUS
  + `sigaltstack`（栈溢出也能跑）+ execinfo backtrace；Windows `SetUnhandledExceptionFilter`
  + SIGABRT，诊断后交回旧 filter（WER dump 照常产出）；两平台都接管 `std::terminate`。
- `install()` 预格式化 BuildInfo/exe/PID 到 1024 B 静态缓冲；处理器只 `write(2)`/`WriteFile`
  + 栈回溯，不分配/不加锁/不碰 stdio；`_Exit(3)` 不 re-raise。
- `backtrace_text()` 供非信号上下文使用；POSIX 可加 `-rdynamic` 看到函数名，否则用
  `addr2line`；Windows SEH 只输出地址，用 PDB 离线符号化。
- 文档：同文件 §2；明确"不替代 core dump"和能力边界。

#### `net::TcpServer`
- accept 循环 + 连接上限（默认 8，0 拒绝）+ 空闲超时 + 每连接 detached 线程 handler；
  1 accept 线程、线程只持 `shared_ptr<Impl>`，对象先析构也安全；`stop()` 有界
  （accept 超时轮询 + 最多等 5s）。
- `create()` 先 bind（端口冲突提前暴露）；`start()/stop()` 可重启；统计
  `accepted/rejected/handler_errors/active_connections`。
- `-fno-exceptions` 构建：类型与 API 照常可见，实现为桩（`create()/start()` 返回
  `Unsupported`），不会出现"编译过、链接不到符号"的洞；net 其余部分仍在 noex 子集。
- 8 条用例（回显双客户端、超限拒绝、空闲超时、start 两次、参数校验、move、handler 异常）；
  文档：[docs/10-网络与HTTP.md](docs/10-网络与HTTP.md) §9。

#### 验证
| 配置 | 结果 |
|---|---|
| MinGW x64 Release（clean） | **388/388 CTest 通过**（386 用例 + 2 守卫），0 告警 |
| MSVC x64 Release（ORT+OpenCV+ncnn） | **400/400 通过**（398 用例 + 2 守卫），0 告警（修掉 codec 的 C4267） |
| `-fno-exceptions` 子集 | **194/194 通过**（192 用例 + 2 守卫；net_server 不参与） |
| 标准向量 | CRC check 值 / RFC 4648 base64 / COBS 规范向量全过；PC 探针验证 SIGABRT/SEH/栈溢出都能打印现场 |

### CI 修复（2026-11-21）

1. **Linux ASan 误报**：`BuildInfo::summary()` 故意把 `std::string` 泄漏到进程结束
   （保证"其它静态对象析构时调用 summary()"不悬垂），LeakSanitizer 把它判成 direct leak，
   导致 `build_info` / `crash_install_uninstall_is_idempotent` 两个用例失败。
   新增 `tests/lsan.supp`（只按 `my::BuildInfo::summary` / `build_info.cpp` 抑制，并写明原因），
   CI ASan job 与 `scripts/run-tests-asan-wsl.sh` 通过 `LSAN_OPTIONS=suppressions=...` 使用。
2. **Windows ORT 下载 404**：上游 `microsoft/onnxruntime` 的 GitHub Releases 自
   2026-11-17 起不可用，`windows-msvc` / `package-windows` 卡在 fetch-deps。
   把官方 `onnxruntime-win-x64-1.23.2.zip`（SHA256 `0b38df9a…c3cd`，78 MB）作为
   本仓库 release 资产 `deps-ort-1.23.2` 固定下来；`fetch-deps.ps1` / `fetch-deps.sh`
   默认改用它并**校验 SHA256**，仍可用 `-OrtWinUrl` / `MYLIB_ORT_WIN_URL` 覆盖成镜像。

验证：WSL Debug+ASan 下两个原先失败的用例通过（LSan 输出 `Suppressions used:
build_info.cpp`）；`fetch-deps.ps1 -WithOrtWin -RequireOrtWin` 通过本地 SHA256 校验。

### 第三轮巡检（2026-11-20）

这一轮先把审计里的 A 级问题全部修掉（问题清单与证据见 `assess/audit-2026-11-20.md`）：

1. **`ml` 的 sidecar SHA-256 校验真正生效**：读的是 `model.sha256`（导出脚本与
   三个 sidecar 的实际 schema），不是顶层 `sha256`。0.1.7~0.1.9 期间该字段恒为空，
   校验从未执行；MSVC+ORT 下 `ml_rejects_model_hash_mismatch` 修复前实测失败，现在通过。
   顶层字段保留为老 sidecar 的兼容退路，并校验 64 位长度。
2. **UTF-8 路径补齐 `log` / `image` / `cv` / `serial`**：
   - `stb_impl.cpp` 定义 `STBI_WINDOWS_UTF8`/`STBIW_WINDOWS_UTF8`；MSVC 的 stb target
     补 `/utf-8`（否则中文注释会吞掉后面的 `#define`，这是本次实测抓到的根因）；
   - `log` 自己实现 UTF-8 文件 sink（保留滚动），不再用 spdlog 的 ANSI `fopen`；
   - `cv::load/save` 改为"读字节 + imdecode / imencode + 自己落盘"；
   - `serial` 改用 `CreateFileW`；`http::set_mount_point` 对 Windows 非 ASCII 目录明确报错。
3. **HTTP 端口占用真的能发现**：服务端显式关掉 `SO_REUSEPORT`/改用
   `SO_EXCLUSIVEADDRUSE`；`Server::Impl` 改 `shared_ptr`，handler 内 `stop()` 的 detach
   不再有 UAF；`listen_async` 失败路径的 `join` 挪进锁内。
4. **`image::prepare`/`cv::prepare`/`preprocess` 的缓冲上限**：画布、f32 张量、
   `image_to_tensor`/`hwc_to_chw`/`normalize` 都先按 uint64 检查，超限返回
   `OutOfRange`，不再让 `bad_alloc` 穿出 `Result`；`Image` 的 pixels 长度也会校验。
5. **`log::init(async_queue_size=0)` 返回 `InvalidArgument`**（此前第一条日志会永久挂死）；
   `rotate_files==0 && rotate_bytes>0` 同样拒绝。
6. **扩展名解析只在文件名里找 `.`**：`output/v1.0/frame` 不再被当成扩展名；`ml` 的
   sidecar 推导同样修复。
7. **发布链不再"失败仍算成功"**：`fetch-deps.ps1` 新增 `-RequireOrtWin` 与可覆盖的
   `-OrtWinUrl`；`package-windows` 必须真有 ORT 且带许可证；`Packaging.cmake` 缺任何
   许可证直接 FATAL（`cmake/licenses/` 提供 ORT 兜底文本）；`verify-package.ps1` 判
   消费方退出码、校验包内 ORT/许可证、交叉包校验 ELF e_machine；`package-all.ps1`
   每一步判退出码并逐个调用 verify。
8. **顺带修正的文档/事实**：ONNX Runtime 的许可证是 MIT（不是 Apache-2.0）；
   README/docs 的 SDK 包名从 0.1.7/0.1.8 对齐到 0.1.9。

### B 级契约修复（本轮追加）

9. **`io::write_file` 真正原子**：临时文件独占创建（名字带 PID，跨进程不撞）、
   写完 `fsync`/`FlushFileBuffers`、POSIX rename + 父目录 fsync /
   Windows `MoveFileEx(REPLACE_EXISTING|WRITE_THROUGH)`；失败删除临时文件且旧目标不变。
   顺带修好 `list_dir` 最后一次 `increment` 错误被吞、`exists/is_directory` 的假 `noexcept`。
10. **JSON 失败不留副作用**：`Document::set` 在副本上解析/创建，成功才提交；
    `Layered::add_defaults` 改为返回 `Status`，`add_layer` 先合并到副本再提交。
11. **`net` 分帧错位有明确状态**：`recv_exact`/`read_line`/`read_frame` 消费半包后失败
    会把 `desynced()` 置 true，后续分帧调用返回 `RuntimeError` 而不是从半个帧中间继续读；
    `recv_from` 拒绝 >65535 的缓冲；`connect` 使用总 deadline、EINTR 不再重置超时窗口；
    `send_to` 的 EINTR 在当前地址重试；socket 句柄哨兵统一为 `kInvalidFd`。
12. **`serial` 的 Windows 超时语义对齐头文件**：`write_some(0)` 不再变成无限阻塞，
    `ERROR_TIMEOUT` 返回已写字节数（Ok），`write_all` 的 timeout 是总预算；
    `Config::exclusive=false` 在 Windows 上真正允许共享打开。
13. **`infer` 契约补齐**：`Session` 明确非线程安全、输出只到下一次 run；
    三个后端统一拒绝 `Tensor::valid()==false`；`Shape::elements`/`Tensor::byte_size`
    做溢出检查；ncnn 拆包失败返回错误；`softmax` 失败不改调用方缓冲；
    `topk`/`nms` 把 NaN 分数排在最后/丢弃坏框；`Ort::Env`/`MemoryInfo` 改为不析构指针。
14. **DSP 契约**：`detect_bursts` 的 `min_len` 按边界细化后的真实样本数过滤；
    `classify()` 把瞬时频率门限换算成 Hz（同一 FM 在 8k/48k 判决一致），
    并把 **PSK 判在 FSK 之前**——真实 BPSK 的 two_level 也会接近 1，只有 quiet
    能区分；`biquad_design` 拒绝 float 系数下不稳定的极低频率；`Agc` 遇到非有限样本
    不再永久污染功率估计；`demod_am/fm` 的低通设计失败返回 `InvalidArgument` 而不是
    静默输出未滤波结果。
15. **`thread`**：`ThreadPool::create` 失败回滚按 shutdown 的锁协议置 stopping；
    并发 `shutdown()` 后来者等待第一个 join 完成；`size()` 在 shutdown 后为 0。
16. **其它**：`log` 兜底输出改用 `fwrite`（内嵌 NUL/>2GiB 安全）、pattern 错误映射为
    `InvalidArgument`；`path_utf8` 用 `MB_ERR_INVALID_CHARS` 让非法 UTF-8 真正走回退分支；
    `BuildInfo::summary` 的静态字符串改为不析构；`cv::prepare` 的 `scale_x/scale_y`
    改用取整后的实际比例（与 `my::image` 一致）；`image::prepare_file` 支持灰度+alpha PNG。
17. **补齐 B 级测试缺口**（用例 340 → 356）：
    - HTTP：PATCH/OPTIONS、自定义响应头、handler 异常 → 500、阻塞 `listen()`、
      stop 后重新 bind；413 改为严格断言（不再接受"连接被关掉"）；PUT/DELETE 测试的
      `stored` 加锁，413 的 `handler_ran` 改 atomic（消掉 TSan 数据竞争）。
    - net：`recv` 超时、`set_timeout(0)` 恢复阻塞、分片帧头、半负载超时、
      UDP 广播/组播数据面（环境不支持时 SKIP）。
    - serial：POSIX PTY 上 `write_some` 的 50ms/0ms 超时有界性。
    - infer：7 个 ORT 模型端口形态（dyn_batch/multi_io/int64/fp16/u8/small_cnn/
      softmax_1d）与 ncnn small_cnn 真跑；无后端时 SKIP（CI 的 ORT job 仍严格）。
    - hash：UTF-8 路径的文件摘要；framework：`CHECK_RESULT` 单语句回归；
      gaps：线程池真实并行栅栏（旧测试串行也能过）、unletterbox 两个框全部坐标；
      DSP：真实 BPSK 端到端 `analyze → classify`（抓到上面的 PSK/FSK 顺序 bug）。

### B 契约批次验证

| 配置 | 结果 |
|---|---|
| MinGW x64 Release | **358/358 CTest 通过**（356 用例 + 2 守卫；23 skip） |
| Linux（WSL Ubuntu 24.04）Release | **358/358 通过**（356 用例 + 2 守卫；12 skip） |
| MSVC + ORT + OpenCV + ncnn | **367 用例，0 失败，11 skip** |
| `-fno-exceptions` 子集 | **178 用例，0 失败** |
| TSan（B 批次涉及套件） | io/net/thread/http/log 共 103 用例，无 ThreadSanitizer 报告 |
| ASan（B 批次涉及套件） | io/net/thread/http/log/image/preprocess/dsp 共 205 用例，无 AddressSanitizer 报告 |

### 验证（A 批次）

| 配置 | 结果 |
|---|---|
| MinGW x64 Release | **327/327 CTest 通过**（325 用例 + 2 守卫；20 skip） |
| Linux（WSL Ubuntu 24.04）Release | **327/327 通过**（325 用例 + 2 守卫；10 skip） |
| MSVC + ORT + OpenCV | **335 用例，0 失败，10 skip**；ml 哈希用例从红转绿 |
| `-fno-exceptions` 子集 | **160 用例，0 失败** |
| TSan（HTTP/log 套件） | HTTP 21 + log 16 用例，无 ThreadSanitizer 报告 |
| 发布链 | 四个 0.1.9 包重新生成并逐个解包验证通过；armv7 包已确认带 ORT 许可证与第三方声明 |

## 0.1.9（2026-11-20）—— 补齐 0.1.8 留下的测试空洞

0.1.8 的审计列了七类"没测到"的东西，这一版把它们填上：**用例 300 → 315**，
CI job 14 → 15。

### 1. 两个"有 CI 但没测"的组件接进了 CI

| 缺口 | 原因 | 现在 |
|---|---|---|
| `cv` 的 8 条用例 | 没有任何 job 打开 CV（CI 拿不到 OpenCV 的 Windows 预编译包） | 新增 `linux-cv` job：apt 装 OpenCV 4.6（`src/cv` 只用 imread/imwrite/cvtColor/resize/Mat/Rect/Size 这些几十年没变的 API），跑整套 + 单独跑 `--suite=cv` |
| `ml` 的 9 条用例 | `fetch-deps` 默认不下 ORT → 后端退化成 stub → 全部 `MYTEST_SKIP` | `windows-msvc` job 改成 `fetch-deps.ps1 -WithOrtWin`；有后端后 `--fail-on-skip` 也生效（ml 不许再静默跳过） |

### 2. HTTP：PUT / DELETE / 静态挂载 / 413（3 条新用例）

以前客户端只实际发过 GET/POST，服务端的 `put/del/options/set_mount_point`
和 `max_payload_bytes` 一条都没测过：
- `http_put_and_delete_routes`：PUT 的 body 真的到 handler、DELETE 真的清了状态；
- `http_mount_point_serves_static_file`：`/static/hello.txt` 能取到内容；
- `http_payload_over_limit_returns_413`：4 KB body 撞 1 KB 门限 → 413，
  且**业务 handler 一次都不能被调用**（这是超限保护的关键）。

### 3. image：save 只测过 PNG（3 条新用例）

- `gap_image_save_load_roundtrip_jpeg`：quality=10 的文件必须比 quality=95 明显小
  （证明 `quality` 真的传下去了），回读校验尺寸与通道；
- `gap_image_save_load_roundtrip_bmp_tga`：这两种**无损**，逐像素比对；
- `gap_image_prepare_file_matches_prepare`：`prepare_file` 与 `prepare` 产出的张量必须逐元素一致；
- `gap_image_unletterbox_boxes_multiple`：多框批量映射（以前只测过 1 个框，stride 算错抓不到）。

### 4. 零覆盖的公开 API（6 条新用例）

`time::sleep_s`、`json::type_name`（8 种类型全覆盖）、`math::median_inplace`
（奇数/偶数/单元素/空/负数）、`io::copy_file(overwrite=false)`（**不能覆盖已有目标**）、
`io::TempFile::append/reset`（reset 要真的删文件）、`net::UdpSocket::leave_multicast`。

### 5. thread：两条"名字与内容不符"的用例改写

- `thread_pool_runs_concurrently` 只断言"200 个任务都跑了" —— 1 个 worker 串行执行也绿。
  新增 `gap_thread_pool_actually_runs_in_parallel`：用**栅栏**观测并发度，
  4 个任务必须同时到齐才继续（串行执行会超时，断言会红）。
- 新增 `gap_thread_pool_shutdown_discard_drops_pending`：`shutdown(drain=false)`
  必须丢弃排队任务、只等正在跑的那个 —— 这个分支以前零覆盖。

### 6. 验证

| 配置 | 结果 |
|---|---|
| MinGW x64 Release | **317/317**（315 用例 + 2 守卫） |
| `-fno-exceptions` 子集 | **162/162**（`gaps` 套件依赖 thread，子集里不编） |
| Linux（WSL） | 315 用例全绿 |
| 新增 CI | `linux-cv`（首次真跑 cv 的 8 条）+ MSVC 带 ORT（首次真跑 ml 的 9 条） |

## 0.1.8（2026-11-20）—— 第二轮巡检：修掉 SDK 链接缺陷与一整类 UTF-8 路径问题

四个维度（代码 / 测试 / 文档 / 构建）并行审计，本轮修掉其中最要紧的部分。

### 1. 【发布级】SDK 包的两个链接缺陷（0.1.3~0.1.7 的包都受影响）

| 缺陷 | 现象 | 根因 |
|---|---|---|
| 包里带 ncnn 符号却没有 ncnn | 消费方链 `my_cpp_libs::infer` **必然 undefined** | 本机打包用 `-DMYLIB_ENABLE_NCNN=ON`，但 ncnn 的静态库（及其 openmp/vulkan 传递依赖）没进包 |
| 组件没有带上 core | 只链单个组件（如 `my_cpp_libs::http`）链接失败 | Config 的组件链接表手写，`io/time/thread/dsp/net/serial/http` 全是空串，遗漏了"每个组件都 PUBLIC 依赖 core" |

修法：
- 打包脚本改为 `-DMYLIB_ENABLE_NCNN=OFF`，并**如实**说明"SDK 包不含 ncnn；要用请从源码构建"；
- SDK 的组件链接表改成**循环里自动补 `my_cpp_libs::core`**（core 自己除外），不再靠人记；
- 新增 `tests/sdk_consumer/min.cpp`（`sdk_consumer_min`）：**故意只链 http/infer/serial 三个组件**，
  并纳入 `linux-sdk-consumer` 与两个打包 job 的验收 —— 这两类缺陷以前能溜过去，正是因为
  `sdk_consumer` 链的是 `::all`（里面显式列了 core）。

> 顺带修正：`docs/THIRD_PARTY_NOTICES.md` 与 README 里"ncnn 以静态库随包分发"的说法。

### 2. 【真 bug】UTF-8 路径：把一处私有修复升成公共设施

0.1.7 只在 `io.cpp` 内部做了 UTF-8→UTF-16，于是 `io::info()`（用的是花括号初始化，漏改）、
`core::sha256_file_hex`（`fopen(path.c_str())`）、`ml` 的 sidecar 读取、`json` 的文件读写
全都还在按 Windows 的 ANSI 代码页解释路径 —— **中文/日文路径下这些功能不可用**。

- 新增 `include/my_cpp_libs/core/path_utf8.hpp` + `src/core/path_utf8.cpp`：`my::core::to_path/from_path`；
- io / hash / ml / json 统一走它（io.cpp 里重复的那份删掉）；
- `sha256_file_hex` 从 `fopen` 改成 `ifstream(to_path(...))`；
- 用例 `io_utf8_path_roundtrip` 已覆盖写入/读取/列目录/路径拆分，`io::info()` 这次一并纳入。

### 3. 其它并发/边界修复

| 位置 | 问题 | 修法 |
|---|---|---|
| `http::Server::stop/listen_async` | `impl_->thread` 在锁外赋值、锁外读 `joinable()/get_id()` → 数据竞争（可能 join/detach 到正在被改写的 thread） | 赋值与读取都挪进 `thread_mutex` |
| `net::wait_ready` | `FD_SET` 前不检查 `FD_SETSIZE`：POSIX 上 fd ≥ 1024 会**栈越界** | POSIX 侧加检查并返回 `EINVAL`；Windows 侧不加（SOCKET 是句柄值，与 FD_SETSIZE 无关，加了会把所有连接拒掉——第一版就这么写错了，被测试当场抓住） |
| `serial::read_some` | Windows 上 `timeout < 0` 被折算成 0，立刻返回；POSIX 是 `poll(-1)` 无限等 —— 同一份代码两种语义 | Windows 用 50 ms 分片循环模拟无限等待（句柄非 overlapped，没法用 `WaitCommEvent`） |
| `time::format_utc/local` | 负数毫秒的秒数用截断除法，`-1500ms` 差 1 秒 | 改为向下取整（`floor_div_1000` + 非负余数） |
| `io::list_dir` | `directory_iterator` 构造失败（无读权限）时 `ec` 已置位但循环不执行 → 返回 `Ok` + 空表 | 构造后立刻检查 `ec` |
| `io::TempFile::create` | `exists()` 检查 + 普通创建有竞态，两进程同毫秒会拿到同一个名字 | 改 `fopen`/`_wfopen` 的 `"x"` 独占创建 |

### 4. 测试有效性（"假绿"比缺用例更危险）

| 用例 | 问题 | 现在断言什么 |
|---|---|---|
| `ber()`（test_dsp） | 默认取 `min(err, inv)`，ASK/FSK 的 0/1 判反也会 BER=0 | 新增 `allow_invert` 参数，**只有 BPSK**（π 相位模糊）允许取反 |
| `serial_move_semantics` | 全程只用 closed Port，移动构造不搬句柄也能过 | 移动一个**已打开**的 PTY 端口，验证句柄转移 + 移动后仍能收发 |
| `log_async_roundtrip` | 只断言 `is_initialized()==false`，队列丢光也能过 | 回读日志文件，断言恰好 100 行含目标内容 |
| `time_scoped_timer_swallows_callback_exception` | 只有 `CHECK(true)` | 断言回调**确实被调用**且耗时 > 0 |
| `ml_gbdt_matches_golden` | 分数循环不检查长度相等 | 先断言 `scores.size()` 一致 |

### 5. 文档（12 处）

失效示例 `MYLIB_CHECK`（库里没这个宏，6 处 → 真实 C++17 if-init）、流式能力表仍标 ❌、
`mixer.value()->process` 写法不成立、noex 子集口径（docs/01、02、03、07、08）、
多处过时用例数与包名、以及一个指向不存在内容的交叉引用。

### 6. 验证

| 配置 | 结果 |
|---|---|
| MinGW x64 Release | **302/302**（300 用例 + 2 守卫），零告警 |
| Linux（WSL）Release | **300/300**，9 skip（ml 无 ORT） |
| `-fno-exceptions` 子集 | **162/162** |
| SDK 消费方 | `sdk_consumer` + **`sdk_consumer_min`**（单组件链接）均通过 |
| 中文路径 | `io_utf8_path_roundtrip` 覆盖 write/read/list_dir/info |

### 7. 已知缺口（本轮没做，留给下一轮）

- `cv` 组件（8 用例）没有任何 CI job 打开它（CI 拿不到 OpenCV）；
- ml 的 9 条用例在干净 CI 上全部 skip（fetch-deps 默认不下 ORT）；
- HTTP 的 PUT/DELETE/OPTIONS 路由、静态目录挂载、8 MB 超限 413 路径无覆盖；
- `image::save` 只测 PNG（JPEG/BMP/TGA 与 `quality` 未测）；
- 零覆盖公开 API：`ThreadPool::shutdown(false)`、`io::copy_file(overwrite=false)`、
  `time::sleep_s`、`json::type_name`、`math::median_inplace`、`net::UdpSocket::leave_multicast`、
  `io::TempFile::append/reset`；
- `thread_pool_runs_concurrently` 只断言"都跑了"，没有观测并发度。

## 0.1.7（2026-11-20）—— SHA-256 + io 的 UTF-8 路径修复

### 1. `my::hash`：SHA-256（`core` 组件里，无三方依赖）

`my::hash::sha256_hex()` / `Sha256`（增量）/ `sha256_file_hex()`（16 KiB 分块）/
`digest_equal()`（**常数时间**比较）。

为什么自己写：板端要校验"这个 .onnx / 固件 / 数据文件是不是我以为的那个"，需要的只是
一个哈希函数；引 OpenSSL 等于为 200 行代码拖进一个几 MB 的库，交叉编译还多一层坑。

正确性靠公开测试向量（NIST/FIPS 180-4）守着：空串、`"abc"`、两个块的串、100 万个 `'a'`，
外加"分段喂 vs 一次喂结果相同"（含 63/64/65 这些块边界）、空文件、复用对象、缺文件路径。
另与 Windows 的 `Get-FileHash` 对同一批模型文件交叉验证过一次。

**它已经用起来了**：`my::ml::Model::load()` 现在默认核对 sidecar 里记录的模型 sha256
（`verify_hash` 参数可关）。守的是"换了模型但忘了更新 sidecar" —— 以前的表现是推理结果
莫名其妙，现在是一个明确的加载错误。仓库里三个模型文件的 sidecar 哈希已核对一致。

### 2. 修掉一个真 bug：`io` 的 UTF-8 路径（Windows）

头文件一直写着"路径用 UTF-8 std::string（Windows 上内部转宽字符）"，**但实现里根本没有转换**：
`fs::path(std::string)` 与 `std::ofstream(std::string)` 在 Windows 上走的是当前 ANSI 代码页，
**中文/日文路径直接坏掉**。

- `io.cpp` 新增 `to_path()` / `from_path()`：UTF-8 ↔ UTF-16（`MultiByteToWideChar`/`WideCharToMultiByte`）；
- 所有 `fs::path(std::string)` 与文件流构造改走它们（19 处 + 3 处流构造）；
- `.u8string()` 全部换成 `from_path()`（C++20 里 `u8string()` 返回 `std::u8string`，换了标准就编译不过）；
- 新增用例 `io_utf8_path_roundtrip`：中文目录 + 中文文件名 + 写读 + 列目录 + 路径拆分。
  **它在修复前是红的**（`write_file` 直接失败），修复后绿 —— 这就是这类 bug 该有的验证方式。

### 3. 一轮文档/注释审计（15 处）

派了个只读审计跑了一遍"文档 vs 真实情况"，修掉其中能确证的：

| 类型 | 例子 |
|---|---|
| 过时数字 | docs/01 的"199 个用例"（0.1.0 快照，已标注）、docs/08 的"33 个用例"（实际 55）、docs/06 的板端套件数（加历史快照说明）、README 用例数、docs/03 的"261 个进程" |
| 失效示例 | docs/13 的 `write_file(buf, n)`（无此重载）、`now_unix()`（应为 `unix_ms()`）、`ThreadPool pool(2)`（应为 `create(2)`） |
| 漏改的组件清单 | 汇总头 `my_cpp_libs.hpp` 缺 serial 块；README 顶层组件列表缺 io/time/thread/serial；configure 摘要仍写"仅 core+math+dsp+net" |
| 版本漂移 | README 的 SDK 表还写着 0.1.2 的包名 |
| 复制粘贴残留 | README 里同一段"包名后缀是显式参数"出现两遍；板端部署命令两行粘成一行 |
| 注释与代码不符 | `hash.hpp` 说"64 KiB 分块"（实际 16 KiB）；`tests/CMakeLists.txt` 说 preprocess 22 个（实际 25）；`build-all.ps1` 说 5 个预设（实际 6） |
| Markdown 破损 | README 一个代码围栏写成单反引号，导致后面整段渲染错乱 |

### 4. 验证

| 配置 | 结果 |
|---|---|
| MinGW x64 Release | **302/302**（300 用例 + 2 守卫），零告警 |
| `-fno-exceptions` 子集 | core+math+dsp+net+io+time+serial，含 hash 与 UTF-8 路径用例 |
| 中文路径 | `io_utf8_path_roundtrip` 修复前红、修复后绿（MinGW） |
| 模型校验 | 三个 sidecar 的 sha256 与真实文件一致；篡改用例在 MSVC（有 ORT）跑 |

## 0.1.6（2026-11-20）—— serial 串口组件

第 16 个组件：Windows COM / Linux termios 的薄封装，无三方依赖。

### 1. 为什么自己写

平台差异只有几处（打开、配置、超时、可读字节数、清缓冲、枚举、独占），集中在
`src/serial/serial.cpp` 里；引 Boost.Asio 换来的是用不到的异步/定时器，在 Zynq 上
编译代价比整个库还大。

### 2. API 与两条关键契约

```cpp
my::serial::Config cfg;  cfg.baud = 921600;  cfg.data_bits = 8;
auto opened = my::serial::Port::open("/dev/ttyUSB0", cfg);
std::uint8_t buf[256];
auto n = opened.value().read_some(buf, sizeof buf, std::chrono::milliseconds(100));
```

1. **`read_some()` 超时返回 0 字节 + Ok，不是错误**。串口"暂时没数据"是常态，
   轮询循环不该用错误码做控制流。（`my::net` 的 `recv` 超时返回 `Errc::Timeout`，
   因为 TCP 超时通常意味着对端出问题 —— 两处头文件都写明了这个差异，别记混。）
2. **`write_some()` 超时返回已写字节数 + Ok**；要"必须写完"用 `write_all()`（写不完报
   `Errc::Timeout` 并在消息里带"已写 X/Y 字节"）。

其余：`read_line`（命令式协议）、`bytes_available`、`flush`、`list_ports`（Windows 读注册表
`SERIALCOMM`；Linux 扫 `/dev/tty*` + `/dev/serial/by-id/*`）、`native_handle()`（自己 poll）。

波特率：Windows 任意值；Linux 只支持 termios 标准档位（50 ~ 4 Mbaud），
给非标准值报 `InvalidArgument` 并列出支持范围 —— **不静默降级**。

### 3. 怎么测的（没有串口硬件）

| 层 | 用例数 | 平台 |
|---|---|---|
| 参数校验 / 枚举 / 移动语义 | 8 | 全平台 |
| 真实收发（**PTY 对**：master 当对端设备，slave 交给 `Port::open`） | 9 | Linux（Windows 上 skip） |

PTY 让 `read/write/poll/FIONREAD/tcflush` 走真实驱动路径而不是打桩。用例专盯两个
最容易出错的地方：**超时边界**与**部分写**（例如用 64 KB 灌爆 PTY 缓冲，验证
`write_all` 绝不永久阻塞）。CI 里这 9 条跑在 Linux 全组件 job 与两个 QEMU job（ARM 真跑）。

### 4. 顺带修掉的三个问题

1. **SDK 配置里的硬编码组件列表**：`find_package` 生成的 `my_cpp_libsConfig.cmake` 有两处
   手写组件列表（`_mylib_sdk_add_component` 与 `my_cpp_libs::all` 的链接），加 serial 时
   漏了 —— 结果"装完之后能 find_package、能编，链接时 serial 符号全 undefined"。
   这是**消费方测试**抓出来的（正好是 0.1.3 那次评估里 C1 担心的漂移）。
2. **`--fail-on-skip` 误伤**：该开关本意是"有 ORT 时 ml 不许静默跳过"，但 Windows MSVC job
   开着它，而 serial 的 9 条 PTY 用例在 Windows 上必然跳过 → 会把合法环境跳过判成失败。
   改成逐用例放行（`serial_*` 不带该开关）。
3. **测试框架 `CHECK_OK_VALUE` 绑定成 `const auto&`**：move-only 的 `Result<Port>` 用不了，
   且 const 引用让 `port.read_some()` 这类非 const 方法调用不了。改成 `auto&`。

### 5. `-fno-exceptions`

serial 只用系统调用 + `Status`，没有 try/catch，因此**进子集**：
`core + math + dsp + net + io + time + serial`。子集用例 134 → **151**，本地 153/153 通过。

### 6. 验证

| 配置 | 结果 |
|---|---|
| MinGW x64 Release | **292/292**（290 用例 + 2 守卫），零告警 |
| Linux（WSL）Release | **292/292**；serial 17/17（含 9 条 PTY 真收发） |
| `-fno-exceptions` 子集 | **153/153**（含 serial 17） |
| install → `find_package` → 消费方 | 通过（`serial: 发现 1 个串口`） |

> 已知告警（非本次引入）：Linux + GCC 13 在 `Result<T>::map` 的 variant 实例化上报
> `-Wmaybe-uninitialized` 误报（`test_core.cpp` 触发，MinGW/GCC 15 不报）。属 GCC 已知问题，
> 未用 pragma 掩盖，留作后续。

## 0.1.5（2026-11-19）—— 发版闭环（CI 打包）+ CFAR 检测器

两件事，对应上一轮评估里"按投入产出排"的前两项。

### 1. 打包搬进 CI（发版闭环的最后一块）

0.1.3 起 SDK 包由 CPack 生成，但一直是**本机手工跑** `package-all.ps1` —— 也就是"四个包"
依赖这台机器恰好装了四套工具链，而且那两个脚本躺在被 gitignore 的 `assess/` 里。

- `package-all.ps1` / `verify-package.ps1` **移进 `scripts/`**（随之入库），
  `$root` 改成从 `$PSScriptRoot` 推，不再写死本机绝对路径；
- CI 新增两个 job：
  - `package-linux`：matrix{armv7, aarch64}，apt 交叉工具链 + CPack → `.tar.gz`；
  - `package-windows`：MSVC + CPack → `.zip`。
- 两个 job 的验收都是"**cpack → 解包 → 用包里的 Config 编一个外部工程**"，
  Windows 侧还会把 `sdk_consumer` 真跑一遍；
- 包名如实反映内含（CI 拿不到 OpenCV 的预编译包）：

| 包名 | 来源 | 内含 |
|---|---|---|
| `win-x64-msvc` | 本机 | ORT + OpenCV + ncnn |
| `win-x64-msvc-ort` | CI | ORT，无 OpenCV/ncnn |
| `linux-<arch>-glibc<NNN>` | 本机 | ORT + OpenCV |
| `linux-<arch>-glibc<NNN>-basic` | CI | 无 ORT/OpenCV |

> 意义：打包配方现在是 PR 级别可回归的 —— 改坏 install 规则，CI 当场红；
> 而带 ORT+OpenCV 的全量 release 资产仍由本机脚本生成（命名不同，不会混）。

### 2. CFAR 检测器（`ca_cfar` / `os_cfar`）

§10 定稿 `find_peaks` 时暴露了它的根本限制：门限是"相对全谱中位数"的绝对值，
**不知道局部噪声有多高**。调高 `min_prominence_db` 只是用同一把尺子量整条谱。

CFAR 换了个问法：每个被测 bin 用自己的邻域估计噪声，调用方给**期望虚警概率 `pfa`**。

```cpp
my::dsp::CfarOptions opt;              // guard=2, train=8, pfa=1e-4
auto det = my::dsp::ca_cfar(s, opt);   // 平均功率
auto os  = my::dsp::os_cfar(s, opt);   // 第 rank 小的参考单元
// Detection{ bin, freq, db, threshold_db, snr_db }
```

- 门限系数 `alpha = N * (pfa^(-1/N) - 1)`（N = 2*train）单独暴露为 `cfar_ca_alpha()`，
  便于调用方核算与调参：`alpha(8, 1e-4) = 12.45`（10.95 dB），`alpha(8, 1e-2) = 5.34`（7.27 dB）；
- 谱两端各 `guard+train` 个 bin 没有完整参考窗，不参与检测（文档写明）；
- 相邻超门限 bin 合并成一个检测（取最强 bin）——谱峰跨 2~3 个 bin，逐 bin 输出没意义；
- 功率域计算、参考窗复用同一块缓冲，循环里不分配；
- 参数非法返回空表（dsp 在 `-fno-exceptions` 子集里，不写 try/catch）。

实测（x64，8192 点 / nfft=4096 / 3 段平均）：

| 场景 | 结果 |
|---|---|
| 单音（1 kHz, SNR 20 dB） | CA 检出 bin 128，门限 -33.87 dBFS，局部 SNR 44.8 dB |
| 纯噪声，pfa=1e-4 | **0 个虚警** |
| 纯噪声，pfa=0.1 | 59 个（pfa 真的在控制虚警） |
| **弱音（-40 dB）紧邻强音（0 dB，间隔 4 bin）** | **CA 漏检**（门限被强音泄漏抬到 +0.68 dBFS）；**OS 检出**（-39.86 dBFS，门限 -59.67 dBFS）|

最后一行就是 OS-CFAR 存在的理由，测试把它钉住了。

### 用例与文档

- 新增 7 条 CFAR 用例（alpha 公式、单音、纯噪声 pfa 对比、OS vs CA、边缘、非法参数、余量）；
  总用例 266 → **273**；
- `docs/08` 新增 §11「CFAR 检测」（CA/OS 选择建议、alpha 数值例、边缘约定、已知限制：
  OS 复用 CA 的 alpha 属保守近似、极短谱无法检测）；
- `docs/03` 新增 §4.4.1「CI 打包 job」；README 的 SDK 包表补上来源与内含对照。

### 验证矩阵

| 配置 | 结果 |
|---|---|
| MinGW x64 Release | **275/275**（273 用例 + 2 守卫），零告警 |
| Linux Debug / ASan / TSan | 见 CI（14 个 job，含 qemu-test 两个 ARM 真跑） |
| `-fno-exceptions` | CFAR 实现无 try/catch，子集里语法检查通过 |
| CI 打包 job | 新增，随本版首跑验证 |

## 0.1.4（2026-11-19）—— find_peaks 语义定稿

### 问题

`find_peaks(s)` 声明里写的是"局部极大 + 高于噪声底 min_prominence_db + 最小间隔"，
但名字叫 `prominence`，实现的却是"高出噪声底"这种**绝对**门限。后果实测：

```
1 kHz 单音 + 平坦噪声底（fs=8k, nfft=1024, Hann）：
  返回 8 个峰，7 个在 -133~-139 dBFS，peaks.front() = 320.3 Hz
  真峰（1000 Hz, 0 dBFS）排在第 4 个
```

### 决定

1. **`min_prominence_db` 改成真·prominence**（地形学/光谱学的标准定义，
   与 `scipy.signal.find_peaks` 的 `prominence` 同义）：
   `prominence = db[k] - max(left_valley, right_valley)`，
   谷底取"到最近更高 bin 为止"这一路的最小值。
2. **保留"高出噪声底"作为前置粗筛**，两者是 AND：粗筛便宜且能挡住"整段贴底"，
   真·prominence 才是判据。
3. **输出仍按频率升序**（与 scipy 一致）：要最强的峰用 `Spectrum::peak_*`。
   `max_peaks` 截断保留**最强**的几个（内部先按 dB 排序）。
4. **`Peak` 新增 `prominence_db` 字段**，调用方可以按自己的门限再过滤。

### 行为变化（0.x 内的破坏性改动，写清楚）

| 输入 | 0.1.3 | 0.1.4 |
|---|---|---|
| 1 kHz 单音 | 8 个峰（7 个假峰） | 1 个峰 |
| 纯白噪声（7 段 Welch 平均） | 8 个噪声峰 | 0 个 |
| 4 个音 + `max_peaks=2` | 更强的两个 | 更强的两个（不变） |

### 用例

`tests/test_dsp.cpp` 的 find_peaks 相关用例从 2 条扩到 7 条：
单音必须只有 1 个峰（旧实现在这条上必然失败）、双音按频率升序、纯噪声 0 个峰、
`max_peaks` 保留最强、`min_sep` 合并相近峰，外加一条**把已知限制钉住**的用例
（Welch 平均段数很少时 6 dB 门限会放进噪声峰，12 dB 才干净）。

### 已知限制（写进 docs/08 §10）

- Welch 平均段数很少时，单个噪声 bin 可能比中位数高 6 dB 以上 → 调高门限；
- 完全没有噪声的合成谱里，FFT 舍入起伏（-150~-160 dB）的 prominence 可达 20~30 dB
  → 仿真时加一点噪声；
- 真正抗噪的检测器要 CFAR，仍列在 docs/08 §8 的待办里。

`docs/08-信号处理与解调.md` 新增 §10「峰值检测的语义」：判据、输出顺序、
两张限制表、新旧实现对照的实测数据。

## 0.1.3（2026-11-18）—— 可复现打包 + Int8 实测 + DSP 流式处理

三件事：把 SDK 包变成"一条命令能重建"、把 Int8 量化从"性价比第一名（无数字）"变成实测结论、
把 `dsp` 从"只能整段批处理"补上流式状态对象。

### 1. 打包：CPack + 包内许可证（`cmake/Packaging.cmake`）

评估报告里 `dist/` 的两条问题（C1 不可重建、C2 包内零许可证）在这版修掉。

- CPack 直接打 `install` 树：Windows 出 ZIP、Linux 出 TGZ，
  产物 `my_cpp_libs-<版本>-<suffix>.zip|.tar.gz`，顶层目录也带版本；
- **包名后缀强制显式给**（`-DMYLIB_PACKAGE_SUFFIX=`）：glibc 版本 CMake 推不出来，
  "用 2.39 编的包装到 2.30 的板子上"是最容易犯的错；
- `CPACK_PACKAGE_DESCRIPTION` 写入 git commit / 编译器 / 构建类型 / 组件清单；
- 包内 `share/licenses/my_cpp_libs/`：我们的 MIT + spdlog/fmt/nlohmann/Eigen/httplib/
  ORT（含 `ThirdPartyNotices.txt`）/OpenCV/ncnn 的原始许可证；stb 与 pocketfft 没有独立
  LICENSE 文件（声明在头文件里），直接把源文件装进 `licenses/sources/`；
- 缺任何一份许可证会打印 `[pkg] 找不到许可证 ...`，作为发布前的红灯；
- 新增 `docs/THIRD_PARTY_NOTICES.md`（逐个依赖的许可证/再分发注意事项）。

四个包全部验证过"解开 → `find_package` → 编 → 跑"（Windows 两个真跑，交叉包检查 ELF 架构/`.so` 依赖）。

### 2. Int8 量化：从口号到数字（`tools/quantize_models.py` + [docs/12](docs/12-量化实测.md)）

用**我们自己的 `model_inspect`**（`my::infer` + ORT）在 x86_64 实测：

| 模型 | fp32 | Int8 (QDQ) | 加速 | 体积 |
|---|---|---|---|---|
| `small_cnn` 1×3×32×32 | 0.054 ms | 0.088 ms | **0.61×（更慢）** | 22 → 11 KB（2.03×）|
| `bench_cnn` 1×3×224×224 | 6.83 ms | 5.03 ms | **1.36×** | 551 → 149 KB（3.69×）|
| `mobilenetv2-12` | 11.27 ms | 5.55 ms | **2.03×** | 13.6 MB → 3.7 MB（3.64×）|

顺带纠正了三个假设：

1. **小模型上量化会更慢**（Q/DQ 开销 > 计算节省），32×32 模型实测 0.61×；
2. **合成校准数据不可信**：MobileNet 用合成数据校准后 top-1 一致率 0~50%、
   余弦 0.91~0.97（三种合成分布都试过）。精度必须用真实图片重跑 `--calib-dir`；
3. **ARMv7 上别照搬 x86 数字**：Cortex-A9 没有 int8 点积指令，
   `docs/04 §8` 里"Zynq 上 2~3×"应改成条件句，且必须先上板测。

另外两个"量化阶段不报错、加载时才炸"的坑也写进了文档与脚本：
opset < 13 的模型必须先升 opset（`Q/DQ` 的 `axis` 属性是 opset 13 引入的），
以及 `quantize_dynamic` 对 CNN 会产出 ORT 未实现的 `ConvInteger`。

### 3. DSP 流式处理（`include/my_cpp_libs/dsp/stream.hpp`）

板端是"每帧一块"的，而 `dsp` 之前只有整段批处理 API。新增 5 个跨块保持状态的对象：

| 类 | 保持的状态 | 与批量版的关系 |
|---|---|---|
| `FirFilter` | 延迟线 | `process()` 逐块 + `flush()` == `fir_apply()` 整段，逐点一致 |
| `BiquadFilter` | 每级转置直接 II 型的 z1/z2 | == 逐级 `biquad_apply()` |
| `ComplexMixer` | NCO 相位累加器 | == `mix_down()`（相位跨块连续，这是流式混频最容易写错的地方）|
| `Decimator` | FIR 状态 + 抽取相位 | == `decimate()`（符号数与数值都一致）|
| `Agc` | 增益 + 功率估计 | 新增（批量版没有）|

新增 10 个用例（套件 `dsp_stream`），核心是"同一段信号分别走批量与流式两条路，
逐点 `CHECK_NEAR`"——不是"看着对"，是钉住的。0 长度块、1 长度块、不规则块长、
非法参数都覆盖。`stream.cpp` 在 `-fno-exceptions` 下也能编（`dsp` 在子集里）。

### 4. ARM 单测真跑（qemu CI）+ 一条命令发布

**`qemu-test` job（CI）**：在此之前"5 个平台"里的 ARM 证据只到"能编能链"。
新增的 job 用 `qemu-arm-static` / `qemu-aarch64-static` 把 armv7 与 aarch64 的单测**真的跑一遍**。

要做到"能跑"有两个关键选择（都验证过）：

- 产物链接成**全静态**（`-DCMAKE_EXE_LINKER_FLAGS=-static`）→ qemu 直接执行，
  **不需要 `-L <sysroot>`**。本地实测 armv7 产物 4.45 MB / aarch64 19.7 MB，
  `readelf -d` 输出 "no dynamic section"；
- **不注册 binfmt**，把 `qemu-*-static` 当解释器直接调用，绕开 `update-binfmts` 的权限问题。

job 里还有一道防退化检查：`readelf -d | grep NEEDED` 命中就判失败，
避免"`-static` 悄悄失效"变成一堆看不懂的 qemu 报错。

**`scripts/release.ps1`**：把"发布"固定成一条命令 —— 读版本号 → 推 `main`+tag →
用 CHANGELOG 章节当 notes 建 release → 上传 `dist/` 下的包 → 拉回 release 核对字节数。
token 只从 `$env:GH_TOKEN` 读，不落盘。

> 这轮踩到一个权限坑：GitHub 的细粒度 PAT 如果没有 **Workflows: Read and write**，
> 任何"改动 `.github/workflows/` 的提交"都会被拒绝推送
> （`refusing to allow a Personal Access Token to create or update workflow ...`），
> 与内容是否正确无关。另外本机 `git config http.proxy=127.0.0.1:7897` 会让
> Git for Windows 的 schannel 握手失败，脚本里改用 `-c http.sslBackend=openssl`。

### 5. 发布后发现并修掉的问题（同版补充）

v0.1.3 推上去之后 CI 首跑 12/14 绿（两个 QEMU job 都过了），两个红，都已定位：

| job | 现象 | 根因 | 修法 |
|---|---|---|---|
| `linux-noexceptions` | Configure 阶段 FATAL_ERROR | 0.1.2 起 `THREAD` 进了 fail-closed 名单，但 CI / `ci-local.ps1` / `docs/03` 的示例命令还停在旧参数（只关到 `HTTP=OFF`） | 三处补 `-DMYLIB_ENABLE_THREAD=OFF`，标题同步成 core+math+dsp+net+io+time |
| `linux-ubsan` | `thread_pool_runs_all_tasks` 0.00s 失败 | **测试断言了库并不保证的性质**：`f.get()` 只保证任务体返回，`pending_` 要等 packaged_task 兑现 promise 之后才自减 | 测试改用 `wait_idle()` 做屏障；头文件写明"`wait_idle()` 才是全部完成的可靠屏障"；worker_loop 加注释防误改 |

第二次跑 TSan 又抓到一条（时好时坏）：

```
WARNING: ThreadSanitizer: data race
  Write of size 8 ... operator delete              <- spdlog worker 线程
  Previous atomic write of size 4 ... _M_release   <- 主线程 my::log::shutdown()
  stack: async_msg::~async_msg / thread_pool::process_next_msg_
```

队列里每条 `async_msg` 都持有一份 logger 的 `shared_ptr`，所以 `shutdown()` 释放自己那份时，
最后一份引用可能由 worker 线程释放 —— 引用计数本身是原子的（安全），但 TSan 把它判成 race。
修法两条：

1. `shutdown()` 改为**先按 `queue_size()` 有界排空，再释放 logger**（spdlog 没有停止接口，
   `post_async_msg_` 是私有的，只能等）；
2. 新增 `tests/tsan.supp`，**按栈帧**窄化抑制 spdlog 这条销毁路径 —— 我们自己的代码一条都不抑制，
   文件里逐条写了"为什么它不是真问题"。CI 的 `linux-tsan` 通过
   `TSAN_OPTIONS=...:suppressions=$${workspace}/tests/tsan.supp` 加载（必须绝对路径，
   ctest 的工作目录是 `build/ci-tsan`）。

因为 `libmy_cpp_libs_log` 变了，v0.1.3 的四个 SDK 包**重新构建并重新上传**，
release 的 tag 也移到修复后的提交上 —— 发布出去的包与仓库代码保持一致。

### 验证矩阵

| 配置 | 结果 |
|---|---|
| MinGW x64 Release | **263/263**（261 用例 + 2 守卫） |
| MSVC x64 Release（ORT + ncnn + OpenCV） | **271/271**（261 + cv 8 + 2） |
| Linux gcc Debug（断言全开） | **263/263** |
| Linux ASan（Debug + 泄漏检测） | 261 用例 0 失败（8 个 ml 显式跳过） |
| Linux TSan | **263/263，无数据竞争** |
| `-fno-exceptions`（core+math+dsp+net+io+time） | **124/124**（含 dsp_stream 10 个） |
| `install` → `find_package`（4 个包） | 全部解开→编→跑通过 |

## 0.1.2（2026-11-18）—— 工程底座：io / time / thread / 分层配置

0.1.1 把安全网补上之后，这一版开始按 roadmap 的 P1 顺序补组件。四个都只依赖标准库
（`io`/`time` 还进了 `-fno-exceptions` 子集），目标是消除"每个工程都重写一遍、而且
每次重写都会踩同一个坑"的那部分代码。

### 新组件

| 组件 | target | 解决的问题 | 关键点 |
|---|---|---|---|
| `my::io` | `my_cpp_libs::io` | 文件/目录/路径/临时文件 | **`write_file` 是原子的**（临时文件 + rename）；全部走 `error_code` 重载，不抛异常 |
| `my::time` | `my_cpp_libs::time` | 时钟、时间戳、计时 | 单调时钟测耗时、UTC 格式化、`Stopwatch`/`ScopedTimer` |
| `my::thread` | `my_cpp_libs::thread` | 线程池/阻塞队列/周期任务 | 析构必 drain+join；有界队列；`PeriodicTask` 固定速率不追补 |
| `my::json::Layered` | 复用 `my_cpp_libs::json` | 分层配置 | 默认值 ← 文件 ← 环境变量 ← 命令行；对象深合并、数组整体覆盖 |

分层配置**没有**独立 target：它就是"JSON 的深合并"，独立组件只会多一层类型转换。
详见 [docs/11](docs/11-基础组件.md)。

### 修掉的并发缺陷（测试抓到的）

`my::thread::ThreadPool::shutdown()`（以及析构函数）在**锁外**置位 `stopping_`，
与工作线程的条件变量等待之间存在**丢失唤醒**窗口：

```
worker: 持锁判谓词(假) → 释放锁 → 尚未进入 cond_wait 的注册
main  : 锁外 stopping_=true → notify_all()  ← 通知落在"注册之前"，被丢弃
worker: 睡下；谓词已是 true，但再没有人叫醒它 → join 永久阻塞
```

实测约 5~25% 概率整个进程挂死（ctest 报 300s 超时）。用 gdb 附加抓到确凿栈：
worker 停在 `work_cv_.wait`、主线程停在 `shutdown()` 的 `join`。
修法是标准写法：**改状态和 notify 必须与等待方共用同一把 mutex**。
修完之后同一用例连跑 200 次、全量连跑 3 轮均无挂起。

### 顺带

- `BuildInfo::hasExceptions()`：`-fno-exceptions` 构建可以据此跳过"回调抛异常要被吞掉"
  这类只有异常开启时才有意义的用例；`summary()` 也会打上 `| no-exceptions`。
- `ScopedTimer` 的析构按"异常是否开启"裁剪 try/catch（否则 `-fno-exceptions` 编不过）。
- 测试框架：`[ RUN ]` 之后 `fflush(stdout)` —— 重定向到文件时是块缓冲，用例一旦挂住
  被 kill，日志里连"是哪个用例"都看不到（这次排查就吃了这个亏）。
- `my_cpp_libs.hpp` 汇总头、SDK 的 Config、`ci-local.ps1`、`tests/sdk_consumer` 均已覆盖新组件。

### 规模

- 新增 52 个用例：io 13 / time 11 / thread 16 / config 12，总用例 199 → **251**。
- 新增示例 `example_app_skeleton`：配置 → 日志 → 线程池 → 周期任务 → 原子写，
  五个组件串起来的"最小可用服务骨架"。

### 验证矩阵（实测）

| 配置 | 结果 |
|---|---|
| MinGW x64 Release | **253/253**（251 用例 + 2 守卫），连跑 3 轮无挂起 |
| MSVC x64 Release（ORT + ncnn + OpenCV 4.12） | **261/261**（251 + cv 8 + 2），带 `--fail-on-skip` |
| Linux gcc **Debug**（断言全开） | **253/253** |
| Linux ASan（Debug + 泄漏检测） | 251 用例 0 失败（8 个 ml 显式跳过） |
| Linux **TSan** | **253/253，无数据竞争报告**（0.1.2 开发中它先抓到了用例自己的 `raw` 指针竞争） |
| `-fno-exceptions`（core+math+dsp+net+**io**+**time**） | **114/114**，`-fno-exceptions` 确在命令行、`libmy_cpp_libs_io.a` 编出来了 |
| 最小配置（只留 core） | 只出 1 个静态库 |
| `install` → `find_package`（外部工程） | 编译 + **运行**通过，`io/time/thread` 已随 SDK 导出 |
| `example_app_skeleton` | 跑通：配置 3 层合并、线程池批处理 ~0.4 ms、周期任务 3 次心跳、结果原子写盘 |

## 0.1.1（2026-11-17）—— 缺陷修复 + 测试可信度 + CI 补全

这一版**没有新功能**，全部是"把已有的东西弄对"。起因是一次全量评估：构建和 158 个用例
在两个宿主工具链上全绿，但安全网本身有洞 —— 最典型的是"Debug 构建必崩、而 CI 里没有任何
Debug job"。（评估报告与验证脚本在本机 `assess/` 目录，含有本机路径，不入库。）

### 修复的缺陷（会崩 / 会算错 / 会静默错）

| 编号 | 位置 | 问题 | 修法 |
|---|---|---|---|
| A1 | `src/math/math.cpp:126` | `least_squares()` 把矩阵传给 `all_finite(Eigen::Ref<const VecXd>)` | 改用同文件的 `matrix_all_finite()`；Debug 构建下原来会触发 Eigen 断言 |
| A2 | `src/dsp/demod.cpp:56` | `offset > size` 时负数转 `size_t`（UB），随后 `reserve` 抛 `length_error` 穿透 `Result` | 加 `offset >= size` 防护，直接返回空 |
| A3 | `src/http/http.cpp:174` | URL 里出现 `]` 就跳过端口解析 → `http://[::1]:8080` 静默连到 80 端口；`stoi("8080abc")` 被接受 | 重写 host/port 解析：IPv6 先定位 `]`，端口用 `consumed` 全串校验 |
| A4 | `src/log/log.cpp:42` | `static State`（含 mutex）随静态析构销毁，与"任何阶段可调"的承诺冲突 | 改为永不析构的静态指针（有意泄漏一个对象） |
| A5 | `include/.../core/status.hpp:60` | `Status` 没有 `[[nodiscard]]`，导致启动失败被 `(void)` 静默丢弃 | 加 `[[nodiscard]]`；`Server` 的 6 个 void 路由重载失败时向 stderr 上报 |
| A6 | `include/.../json/json.hpp` | `set("a[1e9]", v)` 无上限 → 一次调用吃掉几 GB 内存 | 路径下标上限 `kMaxSparseIndex = 65536`；超长数字串在解析期就拒绝（防 `size_t` 回绕） |
| A7 | `src/infer/backend_onnxruntime.cpp:190` | 输出字节数按端口声明类型算，与模型实际类型不符时下游越界读 | 用 `GetElementType()` 比对，不一致返回 `Unsupported` |
| A8 | `src/image/image.cpp:249`、`src/net/net.cpp:498` | `resize` / `recv_exact` 只校验下界，`bad_alloc` 从 `Result` 边界穿出 | 输出上限 512 MiB / 256 MiB，超限返回 `OutOfRange` |
| A9 | `src/net/net.cpp:345` | `native_handle()` 把 Win64 的 `SOCKET` 截成 `int`；`valid()` 用 `fd_ >= 0` | 返回 `std::intptr_t`；`valid()` 与平台无效句柄比较 |
| A10 | `include/.../math/math.hpp:90`、`src/core/build_info.cpp:53` | `noexcept` 函数里构造带分配的 `Status`/`std::string` → 分配失败即 `terminate` | `transform_rotation` 去掉 `noexcept`；`summary()` 用 try/catch 降级 |

### 顺带修掉的两处

- `src/http/http.cpp`：在 handler 里调 `Server::stop()` 会 join 自己（抛 `system_error`）；
  并发 `stop()` 会双重 join（UB）。改为"自身线程 detach + `thread_mutex` 保护"。
- `tests/test_framework.hpp`：`CHECK_NEAR` 用 `fabs(a-b) > eps` 判定，对 **NaN 恒为假**
  → 全仓 180 处浮点断言对 NaN 免疫。改为 NaN 安全的 `mytest::near()`。

### 补测试过程中又挖出来的（同样已修）

| 位置 | 发现方式 | 问题 | 修法 |
|---|---|---|---|
| `src/http/http.cpp` `Server::stop()` | 新增的 `http_stop_from_handler_is_safe` | **真死锁**：httplib 的 handler 跑在**线程池 worker** 上，判"当前线程==监听线程"根本不够；worker 里 join 监听线程，而监听线程退出要 join 全部 worker → 环 | handler 上下文用 `thread_local` 深度标记；该路径只置停止标志 + `detach`，且**不阻塞**在 mutex 上（用 `try_to_lock`，避免和外部 `stop()` 的 join 再次成环） |
| `include/.../json/json.hpp` `parse_path` | 新增的 `json_set_creates_nested_containers` | `"a.b[0].c"` —— 头文件注释里写着的语法 —— 实际返回 `InvalidArgument`（`']'` 后紧跟 `.` 被误判成"空键"） | 允许"刚解析完 `[N]`、没有 pending 键"的 `.`；同时拒绝 `a..b` / `a[0].[1]` |
| `src/net/net.cpp` `recv_exact` | 新增的 `net_recv_exact_rejects_oversized` | 先 `Bytes out(size)` 再查 `valid()`：未连接的 socket + 256 MiB 请求会先吃掉 256 MiB 才报错 | 顺序改为"参数校验 → 有效性 → 分配" |
| `tests/test_preprocess.cpp` | **ASan**（修好 A1 之后第一次真正跑到这里） | 新用例自己给了 3 个 float 却按 pixels*channels=6 读 → 栈越界（是测试的问题，不是库的） | 缓冲区给足 6 个；`normalize` 的"调用方保证 pixels*channels"契约在用例里写清 |

> 平台差异（未改语义，只写进文档）：Windows 的 `SO_REUSEADDR` 允许第二个 socket 绑同一端口，
> 与 POSIX 语义不同 —— 端口冲突检测在 Windows 默认失效，需要 `reuse_addr=false`。
> 详见 [docs/10 §6](docs/10-网络与HTTP.md)。

### 最终验证矩阵（本次改动后的实测）

| 配置 | 结果 |
|---|---|
| MinGW x64 Release（无 ORT/OpenCV） | **201/201** 通过，199 用例 + 2 个守卫；8 个 ml 用例显式 `[SKIP]` |
| MSVC x64 Release（ORT + ncnn + OpenCV 4.12） | **209/209** 通过；该构建自动带 `--fail-on-skip`，ml 必须真跑 |
| Linux gcc **Debug**（断言全开） | **201/201** 通过 ← A1 的守门配置 |
| Linux ASan（Debug + 泄漏检测） | 199 用例 0 失败（8 skip） |
| Linux TSan | 201/201，无数据竞争报告 |
| `-fno-exceptions` 子集 | **90/90** 通过 |
| 最小配置（只留 core） | 只产出 1 个静态库 |
| `cmake --install` → 外部工程 `find_package` | 编译 + 运行通过，Config 传播 `cxx_std_17` |


### 测试

- 新增 `tests/test_framework_self.cpp`：框架自测（NaN / ±inf / 容差边界 / 注册表）。
- 新增 `MYTEST_SKIP("原因")`：跳过会显式打印 `[SKIP]` 并计入汇总；配合 `--fail-on-skip`
  可以让"该跑却没跑"变成失败。有真 ORT 后端的构建会自动给每个用例传它，
  于是 ml 的 golden 对拍不会再有"静默空转还显示 OK"。
- 新增 `--expect-cases=N` 用例数守卫：CTest 注册表与二进制实际注册的用例数不一致就失败。
- 新增并发、错误注入、边界值与回归用例（net / log / dsp / json / infer / preprocess /
  http / math / core / image / ml），并修掉 2 条恒真断言。
- 崩溃兜底：测试进程现在会装 SIGSEGV/SIGABRT/SIGFPE 处理器，崩溃时打印是哪个用例崩的。

### CI

新增 3 个 job（`.github/workflows/ci.yml`）：

- `linux-debug`：**唯一**构建 Debug 的 job。Release 家族都会定义 `NDEBUG`，
  Eigen/STL 断言与前置条件检查一次都不会执行 —— A1 就是被这一点藏住的。
- `linux-sdk-consumer`：`cmake --install` → 外部工程 `find_package(my_cpp_libs CONFIG)`
  → 编译并**运行**（`tests/sdk_consumer/`）。同时断言 SDK 的 Config 传播了 `cxx_std_17`。
- `linux-tsan`：`MYLIB_SANITIZE=thread`，守住 log/infer/http 声明了线程安全却零并发测试的空档。

同时把 `linux-asan` 的构建类型从 `RelWithDebInfo` 改成 `Debug`（与
`scripts/run-tests-asan-wsl.sh` 对齐），否则断言那半边永远是关着的。

### 构建 / 分发

- `cmake/my_cpp_libsConfig.cmake.in`：补 `INTERFACE_COMPILE_FEATURES cxx_std_17`。
  以前只有 `add_subdirectory` 用法会传播 C++17 要求，SDK 用法的下游工程若默认 C++14 会编不过。
- `MYLIB_ENABLE_CORE=OFF` 改成 fail-closed（core 是所有组件的地基，原来是个空开关）。
- 配置摘要里的 `Components` 改为按**实际建出的 target** 打印，不再打印选项值
  （原来"选项开着但组件被跳过"时摘要仍显示 ON）。
- `MYLIB_SANITIZE` 新增 `thread`。
- `tools/model_inspect`：预热失败不再被忽略。

### 已知限制（本次未改）

- `dsp::find_peaks()` 在"单音 + 平坦噪声底"的谱上会返回若干贴着噪声底的假峰
  （需调 `min_prominence_db`）。是否改成"真实 prominence"或"按强度排序"需要单独决策。
- `dist/` 下的 4 个 SDK 包仍是 0.1.0 的产物，且不在 git 里 —— 本版改动后需要重新生成。
- 文档里"板端实测"一节是 0.1.0 的历史数据，未在 0.1.1 上重测。

## 0.1.0

首个可用版本：core / log / json / math / infer / preprocess / image / dsp / ml / net / http / cv
12 个组件，5 个目标平台，158 个用例，可 `find_package` 的 SDK。
