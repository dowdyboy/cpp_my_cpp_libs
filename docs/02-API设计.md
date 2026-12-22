# API 设计

## 0. 总原则

1. **对外不用异常**：失败一律 `Status` / `Result<T>`。
2. **零依赖头尽量零依赖**：`log.hpp` 不引入 spdlog；`infer.hpp` 不引入 ORT。
3. **逃生舱**：封装挡不住的高级用法必须能下去（`raw()`、`write()`）。
4. **命名**：`my::<component>::<Thing>`，函数用小写下划线，类型用大驼峰。
5. **C++17**：不用概念、不用 `std::expected`、不用三路比较。

---

## 1. core —— 错误模型

```cpp
#include <my_cpp_libs/core/status.hpp>
```

### Status

```cpp
my::Status ok;                                    // 成功
my::Status err(my::Errc::IoError, "open failed"); // 失败 + 文本

ok.ok();            // true
err.code();         // my::Errc::IoError
err.message();      // "open failed"
err.to_string();    // "io_error: open failed"
static_cast<bool>(err);  // false
```

### Result\<T\>

```cpp
my::Result<int> r = 42;          // 成功
my::Result<int> e(my::Status(my::Errc::NotFound, "x"));

if (!r) { /* r.status() */ }
int v = r.value();               // 前置条件：r.ok()，否则 abort
int d = r.value_or(7);
auto m = r.map([](int x) { return x * 2; });   // 失败会原样传递
```

| Errc | 场景 |
|---|---|
| `Ok` | 成功（`Status{}` / `my::Ok()`；**不要**把它塞进 `Result<T>`，见下） |
| `InvalidArgument` | 参数非法、维度不匹配、路径语法错误 |
| `OutOfRange` | 合法类型但数值/尺寸超出上限（如超大画布、稀疏下标） |
| `NotFound` | 文件/键/路径不存在 |
| `AlreadyExists` | 创建已存在（如 `copy_file(overwrite=false)`） |
| `IoError` | 打开/读写文件、socket 失败 |
| `ParseError` | JSON 解析失败、类型转换/范围检查失败 |
| `Unsupported` | 平台不支持（如 armv7 上要 onnxruntime） |
| `NotInitialized` | 需要先 init |
| `Busy` | 资源被占用 |
| `RuntimeError` | 运行期失败（模型加载失败、矩阵奇异） |
| `Cancelled` | 操作被取消 |
| `Timeout` | 超时（连接、读写、等待） |
| `Unknown` | 兜底 |

> `value()` 在失败状态被调用时会先往 stderr 打一行
> `[my_cpp_libs] Result<T>::value() 在失败状态被调用: <code>: <message>`，然后 `abort()`。
> 嵌入式上"莫名重启"至少能留下一条线索；测试里请用 `CHECK_OK_VALUE` 而不是裸 `.value()`。
> `Result<T>` 只能由**失败**的 `Status` 构造：`return my::Ok();` 在 `Result<T>` 函数里会
> 触发断言/abort（Ok 不是失败值），要返回成功请直接 `return value;`。

### BuildInfo

```cpp
my::BuildInfo::summary();
// "my_cpp_libs 0.1.9 | arm-linux-gnueabihf | gcc 13.3.0 | Release | cross | @33817a257a73 | ptr=32"
my::BuildInfo::gitCommit();   // "33817a257a73"（工作区有未提交改动时带 "-dirty"）
```

上板第一件事就该打这一行——确认跑的是**哪一次提交**的产物，而不只是版本号。

### codec / crash（core 里的两个工具）

```cpp
#include <my_cpp_libs/core/codec.hpp>   // header-only：CRC / hex / base64 / COBS
#include <my_cpp_libs/core/crash.hpp>   // 崩溃现场捕获（install/uninstall）

const std::uint16_t crc = my::codec::crc16_ccitt(payload.data(), payload.size());
auto frame = my::codec::cobs_encode(payload.data(), payload.size());  // 含末尾 0x00

my::crash::install();   // 进程启动早期一次；崩溃时往 stderr 打 BuildInfo+信号+栈
```

`codec` 的 CRC 变体参数、COBS 帧格式与 `*_into` 零分配接口见
[14-协议编解码与崩溃捕获](14-协议编解码与崩溃捕获.md) §1；`crash` 的能力边界
（best-effort、不替代 core dump、符号化方式）见同一文档 §2。

---

## 2. log —— 日志

```cpp
#include <my_cpp_libs/log/log.hpp>    // 零依赖：init / write / sink
#include <my_cpp_libs/log/format.hpp> // 需要 {} 格式化时再包含
```

### 初始化

```cpp
my::log::Config cfg;
cfg.level        = my::log::Level::Debug;
cfg.to_console   = true;
cfg.use_color    = true;
cfg.file_path    = "logs/app.log";
cfg.rotate_bytes = 10 * 1024 * 1024;
cfg.rotate_files = 3;
cfg.async        = true;          // 高吞吐场景
cfg.async_queue_size = 8192;

auto st = my::log::init(cfg);
if (!st) { /* st.to_string() */ }
```

### 写日志

```cpp
my::log::debug("x={}, name={}", 42, "imu");
my::log::info("启动完成");
my::log::warn("队列 {} 超阈值", n);
my::log::error("设备无响应");
my::log::critical("退出");

// 参数昂贵时先判断
if (my::log::should_log(my::log::Level::Debug)) {
    my::log::debug("dump={}", dump_everything());
}
```

### 运行期控制

```cpp
my::log::set_level(my::log::Level::Warn);
my::log::level();
```

### 自定义出口（嵌入式重点）

```cpp
my::log::set_sink([](my::log::Level lv, std::string_view msg) {
    uart_send(my::log::level_name(lv), msg);   // Zynq 串口
});
```

设置后，日志在原有输出之外**额外**转发到这里。

### 特性

| 行为 | 说明 |
|---|---|
| 未 `init()` 也能用 | 落到 stderr，不丢日志、不崩 |
| `init()` 可重复调用 | 先在新 logger 上把配置建成功，再整体替换（旧对象在锁外销毁，失败时老配置原样保留） |
| `shutdown()` 后写 | 回到 stderr 兜底 |
| 异步日志 | 退出前 `flush()` 或 `shutdown()`，否则可能丢尾部 |
| 阈值 | `write()` 先判 `should_log()`，sink 只会收到该收的 |

### 与原生 spdlog 的对照

| 需求 | 原生 | 封装 |
|---|---|---|
| 控制台 + 滚动文件 | 手工拼 `sink_ptr` 列表 | `Config.file_path` 一个字段 |
| 异步 | `init_thread_pool` + `async_logger` | `cfg.async = true` |
| 导到串口/GUI | 自己写 sink 类（要继承基类） | `set_sink(λ)` |
| 未初始化时 | 抛异常/无输出 | 落 stderr |

原生写法见 `examples/10_native_spdlog/main.cpp`。

---

## 3. json —— 配置/数据

```cpp
#include <my_cpp_libs/json/json.hpp>
```

### 路径语法

```
"a"             -> 根下 a
"a.b.c"         -> 嵌套对象
"arr[0]"        -> 数组元素
"a.b[2].c"      -> 混合
""              -> 根
```

### 读写

```cpp
my::json::Document doc;

doc.set("app.name", "demo");        // 自动创建中间对象
doc.set("devices[0]", "imu0");      // 自动创建数组、补 null
doc.set("server.port", 9000);

auto port = doc.get<int>("server.port");   // Result<int>
if (!port) { /* port.status().to_string() */ }

int  p = doc.get_or<int>("server.port", 8080);
bool has = doc.contains("server.port");
auto t   = doc.type_of("server.port");     // Type::Integer

doc.erase("server.port");
auto keys = doc.keys("server");
```

### 文件

```cpp
auto doc = my::json::Document::parse_file("config.json");
if (!doc) {
    // IoError 或 ParseError：这里必须 return/处理；继续 doc.value() 会 abort
    return doc.status();
}

if (auto st = doc.value().save_file("config.json", /*indent=*/2); !st) {
    // 也可以改用 my::io::write_file(path, doc.dump(2)) 拿到原子写
    return st;
}
```

> `get<T>` 对整型 `T` 做范围检查：越界（如 `get<unsigned short>(70000)`）、负数转无符号、
> 非整值的浮点（如 `get<int>(1.9)`）都返回 `ParseError`，**不静默截断/回绕**；错误消息带
> 路径、实际值和可接受范围。浮点 `T`（如 `get<double>`）接受整数与浮点。

### 安全上限

`Document::parse` / `parse_file` 在进入 nlohmann 前先做词法扫描，嵌套深度上限
`my::json::kMaxNestingDepth = 256`（字符串内的 `[` / `{` 和转义字符不计入）；超限返回
`ParseError`，避免深层数组/对象让递归解析器爆栈。`merge_into` 对深合并递归深度有同样的
兜底上限（超出返回 `RuntimeError`）。通过 `Document(Json)` 或 `raw()` 这个逃生舱外部塞入的
Json 不受 parse 的限制，深结构需调用方自行保证。

### 结构体映射（沿用 nlohmann 的宏）

```cpp
struct Camera { std::string name; int width; int height; };
NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE(Camera, name, width, height)

Camera cam = doc.get<Camera>("camera").value_or(Camera{});
```

### 与原生 nlohmann 的对照

| 需求 | 原生 | 封装 |
|---|---|---|
| 取深层值 | `j["a"]["b"].get<int>()`，路径不存在会**抛异常**或插入 null | `doc.get<int>("a.b")` 返回 `NotFound` |
| 类型不匹配 | 抛 `type_error` | 返回 `ParseError` + 原因 |
| 造嵌套结构 | 逐层 `j["a"]["b"] = ...` | `doc.set("a.b", ...)` |
| 判存在 | `contains` + 手工逐层 | `doc.contains("a.b.c")` |

原生写法见 `examples/11_native_nlohmann/main.cpp`。

---

## 4. math —— 数学/姿态

```cpp
#include <my_cpp_libs/math/math.hpp>
```

> 这个头会引入 Eigen，编译时间会明显增加；不需要时别包含。

### 类型别名

```cpp
my::math::Vec2d Vec3d Vec4d VecXd Vec2f Vec3f
my::math::Mat2d Mat3d Mat4d MatXd
my::math::Quatd AngleAxisd
my::math::AlignedVector<T>       // = std::vector<T, Eigen::aligned_allocator<T>>
```

### 姿态约定（**全库统一，务必记住**）

```
R = Rz(yaw) * Ry(pitch) * Rx(roll)     // 内旋 ZYX / 外旋 XYZ
roll  ∈ [-π, π]
pitch ∈ [-π/2, π/2]
yaw   ∈ [-π, π]
单位：弧度
```

```cpp
using namespace my::math;

Mat3d R = rotation_zyx(deg2rad(10), deg2rad(-20), deg2rad(30));
Vec3d e = euler_zyx(R);                 // 反解，自动处理万向锁
Quatd q = quaternion_zyx(0.1, 0.2, 0.3);
Vec3d e2 = euler_zyx(q);

Mat4d T = make_transform(R, Vec3d(1, 2, 3));
auto  R2 = transform_rotation(T);       // Result<Mat3d>，会做正交性校验
Vec3d t  = transform_translation(T);
```

### 线性代数

```cpp
auto x = solve(A, b);            // Result<VecXd>：非方阵/奇异/NaN 都会报错
auto c = least_squares(A, b);    // Result<VecXd>：**精确**秩亏会报错；近共线仍需看 condition_number
double k = condition_number(A);
```

### 统计

```cpp
std::vector<double> v = read_sensor();
mean(v); median(v); rms(v); standard_deviation(v);
auto smooth = moving_average(v, 15);
```

> `median(v)` 传值（内部拷贝），不改调用方数据；零拷贝用 `median_inplace(v)`。
> `standard_deviation()` 是**样本标准差（除以 n-1）**，n=1 时返回 0；
> `moving_average()` 的偶数窗口取左偏窗 `[i-half, i+half-1]`，两端用缩短窗。

### 与原生 Eigen 的对照

| 需求 | 原生 | 封装 |
|---|---|---|
| 欧拉角→矩阵 | 三个 `AngleAxisd` 连乘 | `rotation_zyx()`，且指定了旋转顺序 |
| 反解欧拉角 | `eulerAngles()` 顺序易错、万向锁附近不是唯一解（返回的是有限值，不是 NaN） | `euler_zyx()`，闭式解 + 万向锁分支 |
| 求解方程 | `A.partialPivLu().solve(b)`，奇异时返回垃圾值 | `solve()` 返回 `RuntimeError` |
| 定长类型进容器 | 必须记得 `aligned_allocator` | `AlignedVector<T>` |

原生写法见 `examples/12_native_eigen/main.cpp`。

---

## 5. infer —— 推理

```cpp
#include <my_cpp_libs/infer/infer.hpp>
```

### 基本用法

```cpp
my::infer::Options opt;
opt.model_path    = "model.onnx";
opt.intra_threads = 2;

auto session = my::infer::create_session(opt);
if (!session) {
    // armv7 上很可能就是这个分支：Unsupported
    my::log::error("{}", session.status().to_string());
    return;
}

for (const auto& p : session.value()->inputs())
    my::log::info("in {} {} {}", p.name, my::infer::dtype_name(p.type), p.shape.to_string());

auto out = session.value()->run_single_f32(input_data, {1, 3, 224, 224});
if (out) use(out.value());
```

### 后端

```cpp
my::infer::available_backends();   // {"stub", "onnxruntime", "ncnn"}
my::infer::has_backend("ncnn");
my::infer::build_backend();        // 编译期最强后端："onnxruntime" / "ncnn" / "stub"
```

自动挑选规则：

| 条件 | 选中的后端 |
|---|---|
| `opt.backend` 显式指定 | 就用它，不可用则报 `Unsupported` |
| 没指定 + 有 `model_path` | 按扩展名倾向：`.param` → ncnn 优先，其余 → onnxruntime 优先 |
| 没指定 + 没 `model_path` | `stub` |

> 有模型文件时**绝不会**退回 `stub`——那会让"模型跑通了"变成假象。
> 如果当前构建没有能加载模型的后端，`create_session` 直接返回 `Unsupported`。

### 后端数据模型

```cpp
struct Port  { std::string name; DType type; Shape shape; };   // 模型端口
struct Tensor{ DType type; Shape shape; void* data; size_t bytes; };  // 不拥有内存
struct Feed  { std::string_view name; Tensor tensor; };        // 输入
struct Outcome { std::string name; Tensor tensor; };           // 输出（Session 拥有）
```

**生命周期约定**：`Outcome::tensor.data` 的有效期到下一次 `run()`。
需要留存就自己拷走——这条约定和 ORT 原生行为一致，不要指望封装帮你拷贝。

### 加一个新后端（以 MNN 为例）

现有后端：`stub` / `onnxruntime` / `ncnn`。加新后端的完整流程：

```cpp
// src/infer/backend_mnn.cpp
#if defined(MYLIB_HAVE_MNN)
#include <MNN/Interpreter.hpp>

class MnnSession final : public my::infer::Session { /* ... */ };

void my::infer::detail::register_mnn_backend() {
    register_backend("mnn", [](const Options& o) -> Result<std::unique_ptr<Session>> {
        return std::unique_ptr<Session>(new MnnSession(o));
    });
}
#endif
```

然后：
1. 在 `src/infer/backends.hpp` 加声明；
2. 在 `src/infer/infer.cpp` 的 `ensure_builtin_backends()` 里加一行；
3. 在 `src/CMakeLists.txt` 里按需把源文件加进 `_infer_sources`；
4. 在 `cmake/Deps.cmake` 里加依赖探测（照抄 ncnn 那段，注意带架构校验）。

业务代码**一行都不用改**。

### 预处理 / 后处理

`#include <my_cpp_libs/infer/preprocess.hpp>` —— 纯数组运算，**不依赖 OpenCV**。
这些是"模型跑通但结果全错"的高发区，集中实现并测试。

```cpp
// 图像（BGR，u8）-> 张量（RGB，f32，NCHW）
my::infer::NormalizeSpec spec;
spec.src_order = my::infer::ColorOrder::BGR;   // cv::imread 的默认
spec.dst_order = my::infer::ColorOrder::RGB;   // 训练脚本的默认
spec.layout    = my::infer::Layout::NCHW;
spec.scale     = 1.0f / 255.0f;
spec.mean      = {0.485f, 0.456f, 0.406f};     // ImageNet
spec.stddev    = {0.229f, 0.224f, 0.225f};

std::vector<float> tensor;
my::infer::image_to_tensor(img, h, w, 3, spec, tensor);
```

| 函数 | 用途 |
|---|---|
| `image_to_tensor` | u8 HWC → f32 NCHW/NHWC，含颜色顺序与归一化；4 通道输入会**丢弃 alpha**、输出 3 通道 |
| `hwc_to_chw` / `normalize` | 已转 float 时的单独步骤；`normalize(src, pixels, channels, spec, out)` 按 `spec.layout` 取通道参数 |
| `letterbox_params` / `unletterbox_box` | 等比缩放 + 居中填充，以及把框映射回原图；`Letterbox` 带 `scale_x/scale_y`，**拉伸模式也还原得回来** |
| `softmax` / `argmax` / `topk` | 分类后处理 |
| `topk_softmax` | 一步拿到 top-k 概率 |
| `iou` / `nms` | 检测后处理（按类别抑制） |

> **参数必须和训练侧一致**。`scale/mean/stddev/颜色顺序/布局` 这五项，
> 任何一项错了都不会报错，只会输出一堆看起来正常的垃圾值。

---

## 6. cv —— 图像（OpenCV，可选组件）

```cpp
#include <my_cpp_libs/cv/image.hpp>
```

> 需要 `-DMYLIB_ENABLE_CV=ON` 且能找到 OpenCV。没找到时该组件整体消失，不影响其他组件。

### 定位：只做"OpenCV 到推理"这一层

`::cv::Mat`、`::cv::resize`、`::cv::cvtColor` 直接用，**不重复包装**。
封装只解决三件事：

1. 文件 IO 从"返回空 Mat"变成带原因的 `Result`；
2. `prepare()` 一次完成 resize → letterbox → 颜色 → 归一化 → HWC→CHW；
3. `LetterboxInfo` 跟着张量返回，后处理才能把框还原。

### 用法

```cpp
auto img = my::cv::load("test.jpg");
if (!img) { my::log::error("{}", img.status().to_string()); return; }

my::cv::PreprocessSpec spec;
spec.input_width  = 640;
spec.input_height = 640;
spec.keep_aspect  = true;                      // letterbox
spec.norm.src_order = my::infer::ColorOrder::BGR;   // imread 是 BGR
spec.norm.dst_order = my::infer::ColorOrder::RGB;
spec.norm.layout    = my::infer::Layout::NCHW;
spec.norm.scale     = 1.0f / 255.0f;
spec.norm.mean      = {0.485f, 0.456f, 0.406f};
spec.norm.stddev    = {0.229f, 0.224f, 0.225f};

auto prep = my::cv::prepare(img.value(), spec);
if (!prep) return;

auto out = session->run_single_f32(prep.value().tensor, prep.value().shape);
// prep.value().letterbox 用来把框映射回原图
```

| API | 说明 |
|---|---|
| `load / save` | 带错误原因的读写 |
| `prepare(img, spec)` | 一步到位地生成张量 + letterbox 参数 |
| `prepare_file(path, spec)` | 读文件 + prepare |
| `unletterbox_boxes(boxes, n, lb)` | 把模型坐标系下的框批量映射回原图 |

### 命名空间坑（重要）

组件名叫 `my::cv`，OpenCV 是全局 `cv`。在 `namespace my::cv {}` 里裸写 `cv::Mat`
会被解析成 `my::cv::Mat`。所以实现里**一律写 `::cv::Mat`**，
并且不能用 `CV_Assert`（它展开成 `cv::error(...)`，同样解析失败）。

---

## 7. image —— 图像（板端，不需要 OpenCV）

```cpp
#include <my_cpp_libs/image/image.hpp>
```

> 依赖只有 `core + preprocess + stb`（两个 `.h`），**任何平台都能编**，
> 包括没有 OpenCV 的 Zynq。选型与实测见 [07-图像链路与无异常构建](07-图像链路与无异常构建.md)。

### 定位：补上"板端解码"这一段

`my::cv` 绑死 OpenCV，armv7 上编不出来，于是相机链路在板上第一步就断。
`my::image` 只做三件事：解码/编码（stb）、缩放、预处理成张量。

```cpp
auto img = my::image::load("frame.png", /*channels=*/3);   // 也可以是 load_memory()
if (!img) { my::log::error("{}", img.status().to_string()); return; }

my::image::PreprocessSpec spec;
spec.input_width  = 640;
spec.input_height = 640;
spec.keep_aspect  = true;              // letterbox
spec.norm.scale   = 1.0f / 255.0f;
spec.norm.mean    = {0.485f, 0.456f, 0.406f};
spec.norm.stddev  = {0.229f, 0.224f, 0.225f};

auto prep = my::image::prepare(img.value(), spec);
auto out  = session->run_single_f32(prep.value().tensor, prep.value().shape);
```

| API | 说明 |
|---|---|
| `load / load_memory` | 8 bit；`channels` = 0/1/3/4，0 表示保持原样 |
| `save` | 按扩展名选格式（png/jpg/jpeg/bmp/tga），JPEG 带 quality |
| `resize / resize_nearest` | 双线性 / 最近邻；标签图必须用最近邻 |
| `prepare / prepare_file` | 通道转换 → 缩放 → letterbox → 归一化 → NCHW/NHWC |
| `unletterbox_boxes` | 批量把框映射回原图 |
| `Image` | HWC u8 连续内存；`empty()/pixel_count()/byte_size()/to_string()` |

### 三条必须知道的约定

1. **`src_order` 默认是 RGB**（和 `my::infer::NormalizeSpec` 的 BGR 默认值不同）。
   stb 解出来就是 RGB，这个默认值是为了堵"照抄 cv 的默认值导致 R/B 静默互换"。
2. **`dst_channels = 1` 才是灰度模型**。0 表示跟随输入；4 通道输入会丢 alpha 变 3 通道。
3. **`letterbox.scale_x/scale_y` 是取整后的实际比例**，所以逆变换是精确的；
   `cv::prepare` 用的是理想比例，两者差在亚像素级。

### 与 cv 的对照

| 需求 | OpenCV（`my::cv`） | 板端（`my::image`） |
|---|---|---|
| 读一张 jpg/png | `cv::imread` + 错误翻译 | `load()`（stb） |
| 存图 | `cv::imwrite` | `save()` |
| RGB/BGR 转换 | `cvtColor` | `prepare()` 里的 `src_order/dst_order` |
| 缩放 | `cv::resize`（SIMD） | `resize()`（标量双线性） |
| letterbox + 归一化 | `prepare()` | `prepare()` |
| 4 通道输入 | 按 `norm.src_order` 区分 BGRA/RGBA | 同左，且丢 alpha |
| 灰度模型 | `input_channels = 1` | `dst_channels = 1` |

---

## 8. dsp —— 信号处理（频谱/检测/识别/解调）

```cpp
#include <my_cpp_libs/dsp/dsp.hpp>        // 频谱/滤波/检测/识别/解调
#include <my_cpp_libs/dsp/stream.hpp>     // 流式对象 + STFT/滚动 Welch/突发跟踪
#include <my_cpp_libs/dsp/resample.hpp>   // 有理数重采样
#include <my_cpp_libs/dsp/design.hpp>     // 按指标设计 FIR/IIR
#include <my_cpp_libs/dsp/framing.hpp>    // 同步字/差分/CRC 分帧
#include <my_cpp_libs/dsp/measure.hpp>    // EVM/SNR/CFO/OBW/THD/SINAD
#include <my_cpp_libs/dsp/gen.hpp>        // tone/mod_*/AWGN/CFO
#include <my_cpp_libs/dsp/wav.hpp>        // PCM16 WAV 读写
```

> 只依赖 pocketfft（单头文件），板端可编；可进 `-fno-exceptions` 子集。
> 判决树、阈值依据、解调实现细节见 [08-信号处理与解调](08-信号处理与解调.md)。

### 一条链路

```cpp
my::dsp::Samples x = read_adc();                  // float 数组，采样率自己给

auto spec = my::dsp::welch(x, 8000.0, 1024);      // PSD + 噪声底 + 峰
auto peaks = my::dsp::find_peaks(spec.value(), 8.0f, 100.0);

auto bursts = my::dsp::detect_bursts(x, 128, 10.0f);
for (const auto& b : bursts) {
    my::dsp::Samples seg(x.begin() + b.begin, x.begin() + b.end);
    auto f = my::dsp::analyze(seg, 8000.0);       // 11 个可解释特征（含 spectral_concentration）
    auto c = my::dsp::classify(f.value());        // CW/AM/ASK/FM/FSK/PSK/噪声
    my::log::info("{} @ {:.0f} Hz", my::dsp::modulation_name(c.modulation), f.value().center_freq_hz);
}
```

| 分组 | 接口 |
|---|---|
| 变换 | `make_window` / `fft` / `ifft` |
| 频谱 | `welch`（实/复）/ `find_peaks` / `estimate_snr_db` |
| CFAR | `ca_cfar` / `os_cfar` / `cfar_ca_alpha`（实/复谱） |
| 滤波 | `fir_lowpass` / `fir_highpass` / `fir_bandpass` / `fir_apply`（实/复）/ `biquad_design` / `biquad_apply`；`fir_design` / `biquad_cascade`（按指标） |
| 混频抽取 | `mix_down`（实/复重载）/ `decimate`（实/复）/ `resample` / `Resampler` |
| 检测 | `detect_bursts`（边界已细化到 ±8 样本） |
| 识别 | `analyze` / `classify` / `modulation_name` |
| 解调 | `demod_am` / `demod_fm` / `demod_ask` / `demod_fsk` / `demod_bpsk` / `slice_bits` |
| 复数基带 | `analyze` / `detect_bursts` / `welch` / `fir_apply` / `decimate` / `Agc` 的复重载；`ComplexFirFilter` |
| 流式前端 | `Stft` / `RollingWelch` / `BurstTracker` / `process_into` |
| 同步/分帧 | `find_sync_word` / `differential_decode` / `build_frame` / `FrameReader` |
| 测量/生成 | `rms` / `evm_percent` / `snr_estimate_db` / `frequency_offset_hz` / `occupied_bandwidth_hz` / `thd_db` / `sinad_db`；`tone` / `mod_*` / `add_awgn` / `apply_cfo`；`read_wav_pcm16` / `write_wav_pcm16` |

### 五条约定

1. **采样率显式传入**，不做全局状态；所有频率参数都是 Hz。
2. `classify()` 是**规则树**，输出带 `confidence`（边界裕量，不是概率）；
   特征在 `Features` 里全给了，想自己写判决直接用。
3. 解调输入是**实采样**（AM/FM/ASK/FSK）或**复基带**（BPSK）；
   RF 采样要先 `mix_down` 到基带附近。复数基带链路（滤波/抽取/AGC/谱/特征）
   有专门的 `CSamples` 重载，不需要自己拆 I/Q。
4. **`welch` 的 nfft 必须是偶数**（奇数时顶 bin 不是 Nyquist，幅度定标不成立）。
5. 流式对象**非线程安全**：一个实例一个线程；`FirFilter`/`ComplexFirFilter`
   的 `process_into()` 是零分配路径。

---

## 9. ml —— 机器学习模型（sklearn → ONNX）

```cpp
#include <my_cpp_libs/ml/ml.hpp>
```

> 训练在 Python 侧做（`tools/sklearn_export.py`），C++ 侧只负责"给一行特征、返回类别"。
> 底层走 `my::infer` 的 ONNX Runtime 后端，**不引入新的 C++ 三方库**。
> 导出链路、覆盖面和限制见 [09-机器学习模型集成](09-机器学习模型集成.md)。

### 用法

```cpp
auto model = my::ml::Model::load("models/ml/iris_logreg.onnx");  // 自动找同名 .json
if (!model) { my::log::error("{}", model.status().to_string()); return; }

const auto& m = model.value().meta();
m.n_features;   // 4
m.features;     // ["sepal_length", "sepal_width", "petal_length", "petal_width"]
m.classes;      // ["setosa", "versicolor", "virginica"]

auto p = model.value().predict_one({5.1f, 3.5f, 1.4f, 0.2f});
// p.label = 0, p.label_name = "setosa", p.scores = {0.9816, 0.0184, 0.0000}

std::vector<float> batch = {/* 样本1…, 样本2… */};   // 长度 = n_samples * n_features
auto preds = model.value().predict(batch);            // 一次 run 出多行
```

### 与 `my::infer` 的分工

| 需求 | `my::infer` | `my::ml` |
|---|---|---|
| 图像/张量模型（CNN） | ✅ | ❌ |
| sklearn 表格模型（双输出 label+prob） | 要自己拆两个输出、自己转 i64 | ✅ `Prediction` 直接给 |
| 特征数校验 | 无 | ✅ 不匹配返回 `InvalidArgument` |
| 类别名 | 无 | ✅ sidecar 驱动 |
| 特征顺序 | 无 | ✅ `meta().features` |

### 三条约定

1. **不可拷贝、不可并发**：`Model` 持有 `infer::Session`，和它同一个线程安全契约；
2. **没有 ORT 的构建上 `load()` 返回 `Unsupported`**：ml 依赖 infer 的 ORT 后端，
   MinGW/精简板端会走这条分支，单元测试自动跳过；
3. **sidecar 与模型必须匹配**：`n_features`/端口名对不上会返回 `ParseError`，
   不会"跑出垃圾结果"。

---

## 10. net / http —— 网络

```cpp
#include <my_cpp_libs/net/net.hpp>    // TCP/UDP，无三方依赖
#include <my_cpp_libs/http/http.hpp>   // HTTP 客户端+服务端（封装 cpp-httplib）
```

> 为什么 TCP/UDP 自己封、HTTP 引库，以及板端注意事项见
> [10-网络与HTTP](10-网络与HTTP.md)。这里只列 API 上的约定。

### net：TCP / UDP

```cpp
// 服务端
auto lis = my::net::TcpListener::bind({"0.0.0.0", 9000}, 8);
auto conn = lis.value().accept(1000);          // 超时 -> Errc::Timeout
conn.value().send_all("ok", 2);                // 处理部分写
auto n = conn.value().recv(buf, sizeof(buf));  // n == 0 表示对端关闭

// 客户端 + 分帧
auto cli = my::net::TcpSocket::connect({"192.168.1.50", 9000}, 2000);
my::net::write_frame(cli.value(), R"({"cmd":"start"})");
auto payload = my::net::read_frame(cli.value(), 64 * 1024);

// UDP
auto rx = my::net::UdpSocket::bind({"0.0.0.0", 9001});
rx.value().join_multicast("239.255.0.1");
auto d = rx.value().recv_from();
```

| 约定 | 说明 |
|---|---|
| 返回值 | 一律 `Status` / `Result`，消息里带 errno/WSA 码 |
| `recv()` 返回 0 | **对端正常关闭**（POSIX 语义），不是错误 |
| 超时 | `set_timeout(ms)`；`accept(timeout_ms)` / `connect(..., timeout_ms)` |
| SIGPIPE | Linux 上写已关闭连接不会杀进程（内部 `MSG_NOSIGNAL`） |
| 线程 | 一个 socket 允许"一读一写"两线程，不要两个线程同时 recv |
| 分帧 | `write_frame/read_frame`（4 字节大端长度）与 `read_line` |

### net：TcpServer（accept 循环封装）

```cpp
#include <my_cpp_libs/net/tcp_server.hpp>

my::net::TcpServerOptions o;
o.max_connections = 4;
o.idle_timeout_ms = 3000;
auto srv = my::net::TcpServer::create({"127.0.0.1", 9000},
    [](my::net::TcpSocket& sock, const my::net::Endpoint&) {
        std::string line;
        if (my::net::read_line(sock, line)) (void)my::net::write_frame(sock, line);
    }, o);
srv.value().start();   // 1 个 accept 线程 + 每连接 1 个线程
// ...
srv.value().stop();    // 有界：accept 轮询 + 最多等 5s 在途连接
```

连接上限、空闲超时、重启与 `-fno-exceptions` 下的桩行为见
[10-网络与HTTP §9](10-网络与HTTP.md)。

### http：客户端 + 服务端

```cpp
// 客户端（打到上位机 Flask）
my::http::ClientOptions opt; opt.base_url = "http://192.168.1.50:5000";
auto cli = my::http::Client::create(opt);
auto r = cli.value().post_json("/api/upload", telemetry);

// 服务端（板端 REST）
my::http::ServerOptions sopt; sopt.host = "0.0.0.0"; sopt.port = 8080;
auto srv = my::http::Server::create(sopt);
srv.value().get("/status", [](const my::http::Request&, my::http::Response& res) {
    my::json::Document d; d.set("ok", true); res.set_json(d);
});
srv.value().listen();
```

| 约定 | 说明 |
|---|---|
| 状态码 | 4xx/5xx **不是** `Status` 失败；网络层成功就返回 `Response` |
| 路由 | 支持 GET/POST/PUT/PATCH/DELETE/OPTIONS；其它方法 `route()` 返回 `Unsupported` |
| 参数 | `req.query_param("a")` 取 URL 查询参数（已解码）；`req.param("id")` 取 `/x/:id` 路径参数 |
| 例外 | `get_json()` 把非 2xx 转成 `RuntimeError`（消息带状态码 + body 前 200 字节） |
| 错误体 | `set_error(code, msg)` → `{"error": "...", "status": code}` |
| 隔离 | 公共头没有 httplib 类型（pimpl），和 infer 隔离 `Ort::*` 一样 |
| 线程 | `Client` 非线程安全（一线程一实例）；`Server` 内部线程池 |
| TLS | 未启用；`https://` 返回 `Unsupported` |

---

## 11. 如何接入一个新三方库（五步）

以加一个 "yaml" 组件为例：

**① 放包**：`resources/yaml-cpp-0.8.0.zip`。

**② 挂载**：`cmake/Deps.cmake` 里加一段

```cmake
if(MYLIB_ENABLE_YAML)
    mylib_require_dep(yaml-cpp-0.8.0 "yaml-cpp-*.zip")
    add_subdirectory("${MYLIB_DEP_yaml-cpp-0.8.0}" "${CMAKE_BINARY_DIR}/_deps/yaml-cpp" EXCLUDE_FROM_ALL)
    add_library(deps_yaml INTERFACE)
    target_link_libraries(deps_yaml INTERFACE yaml-cpp::yaml-cpp)
    add_library(deps::yaml ALIAS deps_yaml)
endif()
```

**③ 公共头**：`include/my_cpp_libs/yaml/yaml.hpp`，不引入 yaml-cpp 的符号。

**④ 实现**：`src/yaml/yaml.cpp`，在边界把 `YAML::Exception` 翻成 `my::Status`。

**⑤ 注册**：`src/CMakeLists.txt` 加

```cmake
if(MYLIB_ENABLE_YAML)
    mylib_add_component(yaml SOURCES yaml/yaml.cpp LINK mylib_core deps::yaml)
    list(APPEND MYLIB_TARGETS mylib_yaml)
endif()
```

再加：一个封装层示例、一个原生对照示例、一组单元测试。

---

## 12. 常见陷阱清单

| 陷阱 | 后果 | 规避 |
|---|---|---|
| `std::vector<Eigen::Vector4d>` | ARM 上偶发 SIGBUS | 用 `my::math::AlignedVector` |
| 在 `INTERFACE` 编译定义里改三方库行为 | 污染所有消费方 | 自定义逻辑放 `src/` |
| 静态库里靠全局对象自注册 | 链接器丢弃 `.o`，注册"消失" | 显式 `register_xxx()` + `call_once` |
| 把 spdlog 的 `format_string` 当普通 `const char*` 传 | 编译期报错 | 格式化串必须是字面量 |
| 异步日志不 `flush` 就退出 | 尾部日志丢失 | 退出前 `flush()` 或 `shutdown()` |
| 让 `Result<T>::value()` 在失败时返回值 | 掩盖 bug | 已设计成 `abort()` |
| 用 `int` 当错误码跨模块传 | 无法携带上下文 | 统一用 `Status` |
| 在公共头里出现 `Ort::` 类型 | 无 ORT 的平台编不过 | 接口隔离，`Session` 是纯虚类 |
| 把 stb/相机给的 RGB 当 BGR 喂进 `image_to_tensor` | 图看着正常，模型结果全错 | `my::image` 的默认 `src_order` 已经是 RGB；用 `cv::Mat` 时才需要 BGR |
| 给灰度模型走 `my::cv` 却不设 `input_channels` | 3 通道数据喂 1 通道模型，维度对不上或结果错 | `spec.input_channels = 1`（cv）/ `spec.dst_channels = 1`（image） |
| 用 `stb` 解出来的图做大幅缩略图 | 双线性点采样没有面积平均，混叠明显 | 大倍下采样换 `stbir_resize_uint8_srgb`，见 [07 §3.3](07-图像链路与无异常构建.md) |
| 以为 `-fno-exceptions` 整库都支持 | 开了 json/infer 就编不过 | 只有 core + math + dsp + net + io + time + serial 支持；CMake 会在 configure 阶段拦下（[07 §5](07-图像链路与无异常构建.md)） |
| sklearn 导出忘了 `zipmap=False` | 分类器输出变成 `seq<map>`，C++ 的 Tensor 吃不了 | `tools/sklearn_export.py` 已固定关闭；直接用 skl2onnx 时自己加 |
| 特征顺序和训练时不一致 | 不报错，只是结果全错 | 用 sidecar 的 `features` 对齐；`my::ml` 只校验**数量**，顺序要靠元数据 |
| ONNX opset 导高了 | 板端 ORT 1.18.1 加载失败 | 导出固定 `target_opset=18` |
| Linux 上往已关闭的 TCP 连接写 | 默认 SIGPIPE **杀掉整个进程** | `my::net` 内部用 `MSG_NOSIGNAL`；自己写 socket 时别忘 |
| httplib 在 Windows 上要求 Win10+ | 缺 `_WIN32_WINNT` 会 `#error` | `deps::httplib` 已经统一加了 `_WIN32_WINNT=0x0A00` |
| HTTP 服务端线程池默认 8+ | 双核板子上白占内存/线程 | 用 `-DMYLIB_HTTP_THREAD_POOL=2` |
