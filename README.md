# OmniOCR

**面向昇腾生态的 C++17 文档 OCR 框架：多格式输入、按版面区域选择模型、统一输出 Markdown 与 JSON。**

可以用一阶段模型直接解析整页，也可以用 PP-DocLayoutV4 等模型先检测版面，再将正文、表格、公式路由到不同识别服务。两条路径都支持按页输出，适合单文件处理、离线批处理和持续接收作业的 REST 服务。

[运行异步客户端](#异步服务与客户端) · [任务租约](docs/server.md#任务租约) · [共享推理并发](docs/server.md#按-endpoint-共享推理并发) · [客户端源码](examples/async_client.py)

[快速上手](docs/getting-started.md) · [文档目录](docs/README.md) · [配置参考](docs/configuration.md) · [插件与 V3](docs/plugins.md) · [REST API](docs/server.md) · [昇腾部署](docs/ascend.md)

## 可以做什么

- **统一提取文件**：图片、PDF、Office、RTF、OpenDocument、EPUB、OFD、HTML、CSV。
- **[自定义 HTTP 请求](docs/plugins.md#自定义-http-请求)**：标准模型直接配置，私有协议可用独立动态库转换请求头、请求体和返回值。
- **按 BOX 配置模型**：不同类型使用不同模型，或共享同一模型池；支持按顺序尝试备选模型。
- **选择运行方式**：单文件 CLI、一次性批处理、可持续提交任务的 REST 服务、C++ API。
- **控制资源与并发**：模型实例池、页面队列、转换并发、页数/像素/超时限制。
- **统一消费结果**：Markdown、结构化 JSON 和可选图片裁剪；保留页序、阅读顺序和错误信息。

## 处理流程

```mermaid
flowchart TD
  A["文档或图片"] --> B["页面读取与内存预算"]
  B --> C["PDFium 多进程渲染或图片解码"]
  C --> D["一阶段：整页识别"]
  C --> E["两阶段：版面检测"]
  E --> F["按区域路由与裁剪"]
  F --> G["文字、表格与公式识别"]
  D --> H["按页汇总与跨页表格处理"]
  G --> H
  H --> I["JSON、Markdown 与图片资源"]
```

| 使用场景 | 从哪个配置开始 |
|---|---|
| 不连接推理服务，先测试客户端 | [Mock REST 服务](configs/service-demo.json) |
| 整页交给 OpenAI 兼容接口 | [一阶段示例](configs/page-openai.v2.json) |
| 本地检测版面，远端识别区域 | [PP-DocLayoutV4 + PaddleOCR-VL](configs/doclayout-v4-paddle-vl.v2.json) |
| 自定义 HTTP 请求和响应 | [动态库插件示例](examples/http-plugin) |

`models` 定义模型池，`layout.model` 选择版面模型，`routes` 按 BOX 类型选择模型或执行保存图片、跳过识别等动作。多个类型引用**同一个模型 ID** 就共享实例池；不同 ID 即使指向同一文件也会分别加载。

每个模型可独立设置 `max_concurrent_requests`（默认等于 `instances`）和 `batch_size`。例如一套 vLLM 服务使用 `instances: 1, max_concurrent_requests: 8` 可同时接收 8 个后端请求；本地 OM/ONNX 的额外并发槽位会加载额外模型句柄，须规划设备内存。详见 [配置与模型适配](docs/configuration.md)。

## 支持的文件

| 输入 | 后缀 | 运行依赖 |
|---|---|---|
| 扫描/拍摄图片 | `.png .jpg .jpeg .bmp .ppm .pgm .tga` | 内置图像解码 |
| 多页 TIFF | `.tif .tiff` | libtiff |
| PDF / 扫描 PDF | `.pdf` | PDFium |
| Word / PowerPoint / Excel | `.doc .docx .ppt .pptx .xls .xlsx` | LibreOffice + PDFium |
| RTF / OpenDocument | `.rtf .odt .ods .odp` | LibreOffice + PDFium |
| 静态网页 / CSV | `.html .htm .csv` | LibreOffice + PDFium |
| EPUB | `.epub` | Calibre + PDFium |
| OFD | `.ofd` | Java + OFDRW 转换器 + PDFium |

提取基于**渲染后的页面 OCR**：Office 沿用打印分页，CSV 按字面文本渲染，HTML 不执行浏览器 JavaScript。依赖安装、编码、分页和格式限制见 [输入格式说明](docs/input-formats.md)。`--list-formats` 列出支持的后缀，不检查转换器是否已安装。

## 快速跑通

以下为 Ubuntu 源码构建示例；Linux x86_64 / aarch64 均需 C++17 编译器与 CMake ≥ 3.20。默认构建可使用远程模型服务，不依赖 NPU 或 ONNX SDK。

```bash
git clone https://github.com/Tan90degrees/OmniOCR.git
cd OmniOCR
sudo apt-get update
sudo apt-get install -y g++ cmake git libjemalloc-dev libcurl4-openssl-dev libtiff-dev nlohmann-json3-dev
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build --output-on-failure
```

准备一张自己的 `example.png`，运行不需要模型的演示：

```bash
./build/omniocr --config configs/demo.json --input example.png --output out/demo --format both
```

输出为 `out/demo/result.md`、`out/demo/result.json` 和按配置生成的 `assets/`。**demo 使用 Mock，输出包含 `[MOCK]`，用于验证流程，不执行真实 OCR。** 输出目录必须不存在或为空；重复运行请换新目录。

要处理 PDF/Office，先按 [输入格式说明](docs/input-formats.md) 安装转换器。完整构建选项、离线依赖、CLI 用法和 REST 演示见 [快速上手](docs/getting-started.md)；x64 / ARM64 原生构建与各自离线包见 [双架构离线包说明](packaging/README.md)。

默认构建优先使用 jemalloc，缺少开发包时回退到系统分配器。可在 CMake 配置时用 `-DOMNIOCR_ALLOCATOR=jemalloc` 强制启用，或用 `-DOMNIOCR_ALLOCATOR=system` 构建无 jemalloc 依赖的版本。参见 [内存回收与指标](docs/server.md#分配器与图像缓存)。

## 独立调试工作台

在 [inspector](inspector/README.md) 目录执行 `npm ci` 和 `npm start -- http://127.0.0.1:8080`，打开 http://127.0.0.1:5173 。支持任务管理、逐页原图对照、全文 Markdown 和单框裁剪检查。工作台独立运行，不打入服务发布包。普通请求无须传任何标记。

## 异步服务与客户端

完成上面的依赖安装后，启用 REST 构建。在仓库根目录启动带 **60 秒租约** 的本地 Mock 服务：

```bash
sudo apt-get install -y libmicrohttpd-dev
cmake -S . -B build -DOMNIOCR_WITH_SERVER=ON -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
./build/omniocr-server --config configs/service-demo.json
```

在另一个终端用 [Python 标准库客户端](examples/async_client.py) 提交文件。将文件名换成自己的文件：

```bash
python3 examples/async_client.py example.png -o out/result.json
python3 examples/async_client.py book.pdf --format markdown -o out/book.md
```

默认上传原始文件。若已配置 `server.allowed_input_root`，可用 `--server-path /data/book.pdf` 提交服务器路径。远程访问用 `--base` 指定地址，鉴权令牌从 `OCR_API_KEY` 读取。客户端打印任务 ID 和进度，等待时按 Ctrl+C 会请求取消。

```mermaid
sequenceDiagram
    participant C as 客户端
    participant S as OmniOCR
    participant M as 推理服务
    C->>S: 提交文件
    S-->>C: 202、任务 ID 和租期
    S->>M: 发起推理
    alt 客户端保持在线
        loop 任务未结束
            C->>S: 查询单个任务并续租
            S-->>C: 当前状态和已完成页数
        end
        M-->>S: 返回模型结果
        C->>S: 成功后下载结果
        S-->>C: JSON 或 Markdown
    else 客户端退出且租约过期
        S->>S: 取消排队和在途工作
        S->>S: 清理输出并释放配额
    end
```

**租期限制的是两次续租之间的间隔，长文档可以运行数小时。** 普通配置默认关闭租约，启用方法见[任务租约](docs/server.md#任务租约)。列表、指标和下载不会续租。服务重启后任务索引不会恢复，多副本部署时请将同一任务的后续请求路由到原实例。

## 长短文件混跑

| 控制位置 | 配置 | 观察指标 |
|---|---|---|
| 文件入口 | [资源准入](docs/server.md#资源入口和推理出口)：按 CPU 和内存余量接收新任务 | `resource_admission` |
| 渲染与结果 | [内存预算](docs/server.md#按文件的内存预算)、`fair_pages`、`stream_results` | `memory_budget.stages`、`pdfium.yields` |
| 推理出口 | [endpoint 共享窗口](docs/server.md#按-endpoint-共享推理并发)可覆盖模型独立并发；AIMD 根据推理反馈调节 | `endpoints.<组名>.inflight`、`concurrency_limit` |
| 失联回收 | [任务租约](docs/server.md#任务租约) | `job_lease.active`、`job_lease.expired_total` |

## 接入真实模型

| 场景 | 从哪个配置开始 | 接入前需要确认 |
|---|---|---|
| MinerU 布局与识别共享服务 | [mineru-vllm.json](configs/mineru-vllm.json) | 服务已启动，endpoint、模型名和特殊 token 配置匹配 |
| Paddle 布局服务 + vLLM 识别 | [paddle-http-vllm.json](configs/paddle-http-vllm.json) | Paddle 桥接服务及识别服务均已配置 |
| ONNX 布局 + ACL 文字识别 + vLLM 表格/公式 | [paddle-local.json](configs/paddle-local.json) | 启用本地后端，核对模型签名、预处理、词表和 BOX 语义 |
| 无模型流程演示 | [demo.json](configs/demo.json) | 仅用于流程与调度验证 |

修改对应配置后，在仓库根目录执行，例如：

```bash
./build/omniocr --config configs/mineru-vllm.json --validate
./build/omniocr --config configs/mineru-vllm.json --input example.png --output out/mineru --format both
```

`--validate` 只检查配置结构与引用，不加载模型、不探测服务。配置模板需要匹配真实部署；OmniOCR 不附带模型权重，也不自动启动 vLLM。

本地后端当前内置 Paddle 已解码检测框与 CTC 文字行解码，其他模型需要适配；CTC 不能直接替代多行段落、表格或公式模型。具体输入输出约定见 [模型适配](docs/configuration.md)，OM 编译与实机记录见 [昇腾部署](docs/ascend.md)。

## 选择运行方式

| 需求 | 入口 | 说明 |
|---|---|---|
| 处理一个文件 | [CLI](docs/getting-started.md#cli-参数与输出) | `--input` / `--output`，按页处理 |
| 一次提交多个文件 | [批处理](docs/batch.md) | `--batch jobs.json`，共享模型池和页级优先级队列 |
| 运行中持续提交文件 | [REST 服务](docs/server.md) | 路径提交或原始二进制上传，异步查询状态与结果 |
| 嵌入 C++ 应用 | [C++ 集成](docs/architecture.md#c-集成) | 复用 Pipeline，或扩展 Model / TensorEngine |

优先级作用于已就绪页面，不抢占正在运行的推理。服务与批处理使用全局页面工作线程，在同一配置文件的 `execution.box_workers` 设置共享 BOX 池，`execution.page_workers`、`execution.document_workers` 调整页面和文档并发；模型实例、队列与组批在 `models`（v2 为 `executors`）中配置。单文件 CLI 的 BOX 并发由 `execution.workers` 控制。服务容量在 `server` 配置，详见 [配置参考](docs/configuration.md)和[调度说明](docs/architecture.md)。

## 文档导航

| 文档 | 内容 |
|---|---|
| [文档目录](docs/README.md) | 按使用场景选择阅读路径 |
| [快速上手](docs/getting-started.md) | 构建、离线依赖、首个任务、CLI 与 REST 演示 |
| [输入格式](docs/input-formats.md) | 全部文件类型、转换器安装与内容边界 |
| [配置与模型适配](docs/configuration.md) | 模型池、BOX 路由、fallback、后端协议、JSON 结果 |
| [PP-DocLayoutV4 本地推理](docs/doclayout-v4.md) | 官方 ONNX、昇腾 OM 接口、四边形和阅读顺序、PaddleOCR-VL 路由 |
| [插件与 PP-DocLayoutV3](docs/plugins.md) | v2 配置、轮廓裁剪、C ABI 插件与能力边界 |
| [REST API](docs/server.md) | 启动、上传、路径提交、状态/结果、容量限制 |
| [批处理](docs/batch.md) | 任务清单、优先级、并发参数和退出码 |
| [架构与 C++ 集成](docs/architecture.md) | 模块边界、调度、资源生命周期、扩展接口 |
| [昇腾部署](docs/ascend.md) | vLLM-Ascend、OM 适配、310P3 记录及已知问题 |
| [并发与性能](docs/performance.md) | 模型级跨文件组批、可复现压测、资源指标与后续路线 |
| [测试与验证](docs/testing.md) | 测试命令、覆盖范围、实机与准确率验收边界 |
| [x64 / ARM64 离线包](packaging/README.md) | 双架构构建、各自下载/验证及 SDK、转换器依赖 |

当前为 **0.1 基线**。已有自动化功能测试和用户提供的 310P3 真实 OCR 链路验证；全面准确率、性能与长期稳定性仍需目标环境验收。此前的 ACL 退出阶段 SIGSEGV 在用户最新测试中未再出现；原始记录及验证范围见 [Issue #2](https://github.com/Tan90degrees/OmniOCR/issues/2)、[测试文档](docs/testing.md) 和 [昇腾记录](docs/ascend.md)。
