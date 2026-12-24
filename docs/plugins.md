# 模型、执行后端与几何插件（开发中的 v2 接口）

[项目首页](../README.md) · [配置参考](configuration.md) · [Ascend 验证](ascend.md)

## 已实现的插件边界

`include/omniocr/plugins.hpp` 提供内置 C++ 注册表：布局解析 `LayoutAdapter`、识别结果 `RecognitionAdapter`、裁剪 `CropAdapter`、执行实现 `BackendFactory`。部署启动时注册，运行期不会对单个文件动态加载任意代码。另可注册整页解码 `PageAdapter` 和 RGB 预处理 `ImagePreprocessor`。主流水线只请求注册 ID；BOX 类型映射、实例共享、候选回退及全局页面调度沿用旧机制。

内置布局适配：`paddle`、`mineru`、`normalized`（兼容旧版）及 **`paddle.doclayout_v3.http`**。后者消费已经由 Paddle 推理服务后处理的 `boxes` JSON（或 `res.boxes`），支持 `label`、`coordinate`、`score`、`polygon_points`、`order: null`。这是 **HTTP 后处理结果适配**，并非 Paddle V3 ONNX/OM 原始 logits/masks/排序头解码器，也不是声明官方权重已在目标 NPU 完成精度/性能验收。

默认识别适配：`text`、`table`（OTSL 转 HTML）、`vlm.ovisocr2`、`vlm.generic`、`ctc` 与 `table.otsl`。它们仅规范已有推理结果；例如 `vlm.ovisocr2` 处理 `{"text":"..."}`，不自动在进程内加载权重，也不启动 vLLM。可调用 `register_recognition_adapter` 增加自定义协议。

内置几何适配：`bbox_crop`、`polygon_mask_crop`。掩膜以原始页坐标判断像素中心，轮廓外默认填白（`mask_background: 0..255`）；输入未提供轮廓时默认报错，只有显式设置 `crop_fallback: "bbox_crop"` 才降级，并在输出 `extensions["omniocr.crop_fallback"]` 记录。多边形超出检测矩形时采用独立的 `crop_bbox` 以防裁掉轮廓；原始 `bbox` 不变。多边形掩膜不是倾斜文字矫正、四点透视变换或曲面展开。

请求级 `TransformContext` 把像素、归一化或 `model_input` 坐标映射回原始页面；后者从 `layout.image_size` 建立默认缩放矩阵，也可显式配置 `layout.transform.matrix` 的 3×3 **模型输入 → 页面**齐次矩阵，用于指定 padding/透视。非平面曲面需专门网格映射实现，当前不支持。

## v2 配置和结果 schema 独立

`version: 1` 旧配置继续受支持；`version: 2` 把 `executors`、`models` 绑定和 `pipeline` 拆分。读取配置时归一化为现有执行池：同一 `executor` ID 的不同模型绑定共用一个池，原有 `max_inflight` 映射为 `instances`，可另设 `max_concurrent_requests` 控制同一服务的实际在途请求数；`backend: openai_chat` 映射已有 vLLM HTTP 实现，结果 `model` 保留逻辑绑定 ID。使用 [PP-DocLayoutV3 + OvisOCR2 v2 配置示例](../configs/doclayout-v3-http-ovisocr2.v2.json)，修改 HTTP 端点和真实 served model name 后运行：

```bash
python tools/paddle_layout_server.py --model PP-DocLayoutV3 --device cpu --port 8001
./build/omniocr --config configs/doclayout-v3-http-ovisocr2.v2.json --validate
./build/omniocr --config configs/doclayout-v3-http-ovisocr2.v2.json --input example.png --output out/v3
```

Paddle 环境必须安装经验证的匹配版本并固定权重 revision、预测选项；`--validate` 不会启动服务或检测权重。当前 CI 只测试自建协议夹具，不包含真实 V3 权重。

`output.schema_version` 可独立设为 1 或 2；不指定时，旧矩形流水线维持 schema v1，出现 V3 几何或空阅读顺序时自动写 v2。v2 每个 block 增加 `polygon`、`crop_bbox`、`reading_order`（可为 null）、`source_index`、`provenance`、`extensions`，其 ID 使用稳定的原始返回索引 `p{page}-s{source_index}`；v1 故意只导出 bbox 和旧字段，会丢掉这些信息。显式 null 阅读顺序的区域保留在 JSON 中，但默认不进入 Markdown 正文。

## 组合执行协议、模型处理与流水线

| 配置层 | 负责什么 | 可选能力 |
|---|---|---|
| `executors.<id>` | 运行模型、请求协议、超时、连接与并发 | `openai_chat`（兼容 `vllm`）、`http_json`、`http_multipart`、ONNX、ACL、mock、外部后端 |
| `models.<id>` | 逻辑模型任务及其前后处理 | `executor`、`prompt`、`preprocess`、`response_path`、`adapter` |
| `pipeline` | 文件转页之后的推理路径 | `single_stage` 整页直出、`two_stage` 布局后逐块识别 |

模型绑定的可选字段 `preprocess.resize: [宽,高]` 做图像缩放，`preprocess.color: grayscale` 将灰度复制到 RGB 三通道。二者发生在执行器 `input_resize` 和 ACL/ONNX 的张量预处理之前。C++ 可用 `register_image_preprocessor` 注册原地、保持宽高和 RGB 长度不变的预处理，配置为 `preprocess.adapter` 和可选 `preprocess.options`；通过 `preprocess.workspace_bytes` 为自定义临时空间计费。现有 C ABI 无需重编译；新预处理和整页适配器目前是 C++ 注册接口。

`response_path` 是 JSON Pointer，例如 `/result/pages/0`，在执行器协议解包之后、任务解码之前选择子值。OpenAI Chat 先将回复解包为 `{"text":"..."}`；选取裸字符串后可使用文本适配器。布局、整页和识别路由可覆盖绑定上的提示词、预处理、响应路径或适配器。两阶段路由可用 `"models":["primary","backup"]`，不同候选可以使用不同解码器、提示词和尺寸，即使共享同一个执行池；只有调用及解码均成功才停止回退，输出记录成功的绑定 ID。旧 v1、v2 两阶段配置可继续使用。

`http_multipart` 使用 HTTP POST，`image_field` 默认 `file`，上传内容为 PNG；`form_fields` 可带固定表单值，`prompt_field` 可传任务提示词。默认解析 JSON，设 `response_format: text` 则返回原始文本。该协议沿用 HTTP 连接复用、认证、响应限额和超时，仅支持单次请求，不声明原生批处理能力。自定义 API 如有不同签名或传输方式，可另注册后端；无需修改页面调度器。

**一阶段**配置 `pipeline.mode: single_stage`、`pipeline.page.model: <绑定ID>`，每个已渲染页面直接调用一次模型，复用原有分页、模型并发、内存预约和输出。PDF/Office 仍按页，不向模型上传完整原始文档。整页推理或解码失败会导致对应文件失败。

- `page.markdown` 接收字符串或 `{"text":"..."}`，输出覆盖整页的文本块，保留 Markdown。适用于[整页 OpenAI Chat 示例](../configs/page-openai.v2.json)。
- `page.blocks` 接收结构化 JSON，例如 `{"blocks":[{"type":"text","bbox":[8,16,120,80],"text":"正文","order":0}]}`。可带 `polygon`（点对数组）、`raw_text`、`score` 和 `order:null`；顺序按阅读序排列，来源索引稳定。默认坐标为实际模型输入像素，或设 `coordinates: normalized` 使用 0–1；保存时映射回原页。见 [multipart 示例](../configs/page-multipart.v2.json)，需将 URL、表单字段和响应路径对齐实际 API。
- `page.json_blocks` 示意同一块结构由生成模型作为 JSON 字符串返回的情形；要求合法 JSON，不自动剥离 Markdown 代码围栏。可用 `register_page_adapter` 接入其他结构。

**两阶段**保留 `pipeline.layout` 和 `pipeline.routes`：布局 → BOX 裁剪 → OCR，复用共享线程池、异步识别、模型池和内存预算。可从 [布局 HTTP + Chat OCR 示例](../configs/doclayout-v3-http-ovisocr2.v2.json) 起步。一阶段不会运行布局后的 BOX 去重或裁剪规则；文档级跨页表格后处理仍可使用。两种模式按服务配置选择。

## 外部插件：稳定 C ABI v1

`include/omniocr/plugin_abi.h` 是 C 语言头。编译产物只需在可信部署配置中登记（不允许 OCR 请求覆盖库路径）：

```json
{
  "version": 1,
  "plugins": [{"id":"example.external","library":"./plugins/libexample_backend.so"}],
  "models": {
    "external_ocr": {"backend":"example.external","instances":2}
  }
}
```

这段 JSON 只展示相关字段，还需填入有效的 `layout`、`routes` 等配置。可参照 `tests/external_plugin_integration.py` 在**仓库之外**编译 `tests/plugins/sample_backend.c`，生成独立 `.so`，无需重新构建 OmniOCR 主程序即可通过单文件 CLI、batch、REST 使用外部 OCR 结果。

导出 `omniocr_plugin_entry_v1`，返回 `omniocr_plugin_api_v1` 函数表。支持 `kind: backend/layout/recognition/http_request`；`create/execute/release/destroy` 采用 opaque handle、显式 buffer 长度与状态码。**插件侧分配的所有输出/错误 buffer 必须由插件侧 release，错误不得跨 C ABI 抛出 C++ 异常**。调用方在模型实例和请求全部结束后释放句柄；插件共享库在进程退出时卸载，暂不支持热替换。layout 外部插件返回 Paddle 风格的统一 `boxes` JSON；recognition 返回 `text/raw_text`；backend 收到图像 data URL + prompt 的 JSON 请求并返回 JSON。32 MiB 的响应上限不是通用大张量传输协议。

**安全边界：加载 .so 等于执行该库代码**；只从管理员信任的部署配置加载，并核验文件来源与签名，不能交给不可信 REST 调用方。当前 ABI 提供的是 JSON/图像级插件扩展：大规模 host/device Typed Tensor 零拷贝 ABI、独立外部服务 RPC 规范、动态 tensor dtype/shape、多阶段任务 DAG 尚未交付。内置 ONNX 接受动态或固定批维 float32，ACL 仅接受静态批维 float32；V3 ONNX/OM 仍须在权重导出、输出解码和目标 Ascend 芯片实际验收后另行实现。

可选的 `omniocr_plugin_entry_v2` 在保持 v1 字段布局的前提下增加 `execute_batch`，接收 `{"requests":[...]}` 并返回同序 `{"results":[...]}`。实现 v2 才能设置 `batch_size>1`；v1 插件仍按单请求使用，无需重新编译。[组批参数和后端能力](configuration.md#模型池)说明队列、等待时间以及 OM/ONNX 的输出形状。测试用 [v2 C 插件](../tests/plugins/sample_batch_backend.c)展示入口与 buffer 归还；插件必须真的按批次完成推理，不应仅逐项循环。

## 验收与当前范围

CI 应分别证明：旧 v1 配置/输出不退化、V3 的 null/缺失 order 与原始索引、轮廓和裁剪一致、explicit transform、无效/退化 polygon 被拒绝、JSON v2 不丢信息、外部 C ABI 在 CLI/batch/REST 都可用。本地测试并不替代真实 V3 权重、MinerU、动态 OM、310P3/910B 的兼容性与长稳测试；历史 ACL 退出 SIGSEGV 见 [Issue #2](https://github.com/Tan90degrees/OmniOCR/issues/2)，用户最新测试未再复现。

## 自定义 HTTP 请求

| 接口 | 接入方式 |
|---|---|
| OpenAI Chat Completions、通用 JSON、表单上传 | 直接用 `openai_chat`（v1 用 `vllm`）、`http_json`、`http_multipart` |
| 只需提取不同返回字段 | 配置 `response_path` 或识别适配器 |
| 私有 POST 请求头、JSON 嵌套、文本协议或批量封装 | `http_json` + `request_plugin`，保留框架 HTTP 客户端 |
| gRPC、二进制协议、提交后轮询、多次网络交互 | 已有 `backend` 插件，插件自行实现传输和超时 |

[示例源码](../examples/http-plugin/vendor.cpp)与[整页配置](../examples/http-plugin/config.json)可独立于主程序构建。
在仓库根目录执行（需 nlohmann-json3-dev；也可用 -I 指定依赖头文件）：

```bash
c++ -std=c++17 -O2 -shared -fPIC -Iinclude examples/http-plugin/vendor.cpp -o examples/http-plugin/vendor.so
build/omniocr --config examples/http-plugin/config.json --validate
```

将示例的 endpoint 改为目标服务，按实际协议修改 transform 并重新编译插件，重启加载。
示例向服务发送 `X-Tenant` 和 `{"instances":[{"png":"...","instruction":"...","size":[W,H]}]}`，
接收 `{"predictions":[{"markdown":"..."}]}`。无需真实服务即可运行
`python3 tests/http_plugin_integration.py build/omniocr build/omniocr-server` 验证。
配置 v1 在模型上、v2 在执行器上配置 `request_plugin`，值匹配顶层 plugins 的 id。可供布局、整页或 BOX 模型使用。

**调用约定**：动态库声明 kind 为 `http_request`。每个 HTTP 槽位独立 create，传入执行器配置
（含 plugin_options）及槽位序号；同一实例串行，不同实例可并行。不要在回调中阻塞或发网络请求。
请求与响应均使用 UTF-8 JSON 作为 ABI 消息。

1. 单条 execute 接收 `{"phase":"request","image":"data:image/png;base64,...","width":W,"height":H,"prompt":"...","score":0.95}`。
   BOX 识别传入布局框的 score（含 0；检测器未提供时沿用 Box 默认值 1），整页和布局调用不带该字段。
   原生批量设置 batch_size>1，未配置 batch_endpoint 时复用 endpoint。ABI v2 execute_batch 接收
   `{"phase":"request","parameters":{...},"requests":[{index,image,width,height,prompt,score},...]}`，包括不足一批的尾批。parameters 仅在模型显式配置时传入；单条 execute 保持原协议，插件从 create 参数读取相同设置。插件负责把这些参数映射到真实后端。
2. 返回 `{"json":{...},"headers":{"X-Tenant":"demo"},"decode_response":true}`；
   也可用 `"body":"..."` 发送原始文本，二者必须且只能提供一个。可选 content_type，默认分别为
   application/json 或 text/plain。headers 可省略，不可覆盖 Host、长度、传输控制头或 api_key_env 设置的 Authorization。
   HTTP 目标由部署配置提供，非 2xx、连接失败、超时、取消和响应长度限制由宿主处理。
3. decode_response 默认为 false，直接将 HTTP 响应交给原有解析流程。为 true 时，同一入口再次收到
   `{"phase":"response","response":...}`，其中 response 为 JSON 值，或 response_format=text 时的字符串。
   返回供下游使用的 JSON（如 `{"text":"..."}` 或 `{"boxes":[...]}`）；批量返回同序等长的 `{"results":[...]}`，也可为全部结果提供零起始 index。逐项保留 error、finish_reason、usage；单项错误不要让整个回调返回非零。
   宿主从解包后的 JSON 读取 usage.total_tokens 和 usage.completion_tokens，批量优先读取顶层 usage，
   否则汇总 results 各项。请保留 finish_reason（或 choices[0].finish_reason），值为 length 时按截断失败处理。
   转换后仍可使用 response_path 和原有适配器。

每次插件输出上限 32 MiB（整批合计，包含 Base64 和 JSON），错误信息上限 4096 字节。
启用内存预算时为该执行器每次请求额外估算 64 MiB；插件内部额外开销可用 memory_workspace_bytes 校准。
HTTP 取消和超时不强制中断运行中的本地回调。只加载可信动态库，错误信息勿包含鉴权值或原始图像。
