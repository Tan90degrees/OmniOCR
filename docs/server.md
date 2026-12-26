# OmniOCR REST 服务

[项目首页](../README.md) · [文档目录](README.md)

C++ 常驻服务通过 libmicrohttpd 提供异步任务接口，所有文件共享同一模型注册表和全局优先级页面队列。客户端提交后收到任务 ID，不需要保持 HTTP 连接等待 OCR。

## 构建及启动

```bash
# Ubuntu: sudo apt-get install libmicrohttpd-dev
# EulerOS/openEuler: 使用目标系统仓库中匹配的 libmicrohttpd 开发包。
cmake -S . -B build -DOMNIOCR_WITH_SERVER=ON \
  -DOMNIOCR_WITH_ACL=ON -DASCEND_HOME=/usr/local/Ascend/ascend-toolkit/latest
cmake --build build -j4
export OCR_API_KEY='replace-with-a-strong-secret'
./build/omniocr-server --config /etc/omniocr/acl_vllm_ocr.json
```

在该模型配置文件的顶层加入以下两个对象即可调整调度和服务容量；`models.<id>` 中继续配置每个模型的实例数、并发、批大小和 `instance_overrides`：

```json
"execution": {
  "workers": 4, "page_workers": 4, "box_workers": 8,
  "document_workers": 4, "max_queued_pages": 8, "on_error": "record"
},
"server": {
  "data_dir": "/var/lib/omniocr", "allowed_input_root": "/data/documents",
  "host": "127.0.0.1", "port": 8080, "api_key_env": "OCR_API_KEY",
  "max_upload_bytes": 67108864, "max_jobs": 1000,
  "max_active_jobs": 64, "max_inflight_upload_bytes": 268435456,
  "max_queued_page_bytes": 268435456, "http_connections": 128,
  "connection_timeout_seconds": 30,
  "max_result_bytes": 67108864, "max_asset_bytes": 134217728
}
```

| `server` 参数 | 默认值 | 有效范围或作用 |
|---|---:|---|
| `port` | 8080 | 1–65535 |
| `max_upload_bytes` | 64 MiB | 1 字节–512 MiB |
| `max_jobs` / `max_active_jobs` | 1000 / 64 | 各 1–100000 |
| `max_inflight_upload_bytes` / `max_queued_page_bytes` | 各 256 MiB | 各 1 字节–1 TiB |
| `http_connections` / `connection_timeout_seconds` | 128 / 30 | 16–1024 个连接 / 1–3600 秒 |
| `max_result_bytes` / `max_asset_bytes` | 64 MiB / 128 MiB | 各 1 字节–1 TiB；控制 JSON/Markdown 与 PNG 下载 |

`--config` 仍需指定；若未写 `server.data_dir`，则需传 `--data-dir`。相对的服务目录以配置文件所在目录为基准。现有 `--page-workers`、`--box-workers` 等命令行参数仍可临时覆盖配置，优先级为 **命令行 > 配置文件 > 默认值**。文件路径提交接口仅在设置 `server.allowed_input_root` 或 `--allowed-input-root` 时启用。默认只监听 127.0.0.1；监听 0.0.0.0 时必须指定 `api_key_env`，密钥内容从环境变量读取。HTTP 本身没有 TLS 或租户权限隔离：跨机器访问请通过可信 HTTPS 反向代理增加独立用户鉴权、限流与审计，不要把高权限的服务器目录开放给不可信客户端。

可先用完整的 [Mock 服务配置](../configs/service-demo.json) 验证零额外参数启动：`./build/omniocr-server --config configs/service-demo.json`；该配置没有开放服务器文件路径提交，使用上传接口验证即可。生产环境把模型和容量改为实际部署值。

## 提交文件

**通过服务器/容器内文件绝对路径（POST /v1/jobs，application/json）：**

```bash
curl -X POST http://127.0.0.1:8080/v1/jobs \
  -H "Authorization: Bearer $OCR_API_KEY" \
  -H 'Content-Type: application/json' \
  -d '{"path":"/data/documents/book.pdf","priority":100}'
```

服务器对路径做真实路径解析，拒绝越出 allowed-input-root 的文件及符号链接跳转。这个路径不是客户端电脑上的路径。

**上传原始文件字节（POST /v1/jobs/upload）：**

```bash
curl -X POST 'http://127.0.0.1:8080/v1/jobs/upload?extension=.pdf&priority=100' \
  -H "Authorization: Bearer $OCR_API_KEY" \
  -H 'Content-Type: application/octet-stream' \
  --data-binary '@/home/user/book.pdf'
```

请求体直接是**原始文件字节**，不是 JSON、base64 或 multipart 表单。查询参数 `extension` 必填，限定为[输入格式表](input-formats.md)中的受支持后缀；不使用客户端文件名构造任意路径。服务在接收 HTTP 数据块时将内容写入任务独立的暂存文件，而不是把整个文件放在请求内存。默认大小上限 64 MiB，可通过 `server.max_upload_bytes` 修改，或临时传 `--max-upload-bytes`；超限返回 413，空内容返回 400。PDF 页数、像素限制沿用现有文档配置。

并发准入：`server.max_active_jobs` 默认 64，包括尚在上传/提交的预留请求、排队、转换、推理及写出中的任务；达到上限立即返回 **429**，带 `Retry-After: 1`。`server.max_inflight_upload_bytes` 默认 256 MiB，按收到的原始字节计量，覆盖上传中及已提交但未结束的任务；超过配额返回 **429**。提交失败、连接断开和任务结束都会归还相应配额。`server.max_jobs` 默认 1000，是进程生命周期累计接收上限，达到后返回 **503**；修改活跃任务上限不会延长累计上限。429 的客户端可按 `Retry-After` 延迟并加抖动重试；503 累计上限需运维调整容量/重启，客户端不要无限重试。

两种提交成功均返回 **HTTP 202** 和：

```json
{"id":"<job-id>","status":"queued","status_url":"/v1/jobs/<job-id>"}
```

`priority` 为可选整数，范围 -1000000 至 1000000，默认 0，数值越大越优先。

## Head 调试任务

默认请求为 headless。调试时在提交 URL 上加 `head=1`，不是 HTTP HEAD 方法。标记只对本次任务有效，后续轮询、下载、取消和删除沿用任务 ID。可在生产配置 `server.allow_head=false` 拒绝调试请求（403），默认允许显式开启。只接受 0 或 1。

```bash
curl -X POST 'http://127.0.0.1:8080/v1/jobs/upload?extension=.pdf&head=1' --data-binary @sample.pdf -H 'Content-Type: application/octet-stream'
curl 'http://127.0.0.1:8080/v1/jobs?head=1' -H 'Content-Type: application/json' -d '{"path":"/data/sample.pdf"}'
```

调试任务状态和列表包含 `head: true`、`pipeline`（single_stage 或 two_stage）和 `head_omitted`（因图片配额被跳过的数量）。成功后：

- `GET /v1/jobs/{id}/assets/head-page-1.png` 是第 1 页进入模型前的 RGB 页面预览，长边最多 1920 px。按 result.json 的 page、width、height 做比例映射，不使用预览像素作为原始坐标。
- 仅调试结果强制 schema 2。两阶段已裁剪的 block 在 `extensions["omniocr.head"]` 下给出 width、height、scale、cropper 和可选 asset；内置裁剪器另有实际整数 bounds（原页 xyxy）。图像为旋转、掩膜或高清局部渲染后、识别模型预处理之前的输入。跳过的框没有 crop。GET /v1/jobs/{id}/{asset} 读取 PNG。
- 调试图片沿用任务鉴权、状态检查和清理逻辑。单图受 max_asset_bytes 约束，每个任务新增 PNG 合计最多 256 MiB，超出时跳过图片。编码临时内存使用 box 预算，预算不足或磁盘写入错误仍可能导致调试任务失败。已有业务 asset 直接复用，不把调试裁剪写进 Markdown。生产任务不增加预览编码、写盘或调试字段。

## 任务租约

在 `server` 下设置以下字段（v1、v2 相同）。默认关闭，示例服务 `configs/service-demo.json` 显式启用。

```json
{
  "job_lease": {
    "enabled": true,
    "timeout_seconds": 60,
    "renew_on_poll": true,
    "cancel_on_expire": true
  }
}
```

- 提交成功入队时开始计时，排队、读取、推理、收尾都计入；文件上传过程不占租期。超时范围 1～86400 秒，默认 60。计时基于单调时钟，换算为剩余时间返回。
- 默认 `GET /v1/jobs/{id}` 会将有效租约重置为完整租期。任意有权限的调用方均可续租；运维监控请用列表或指标。若监控必须查询单个任务，可设置 `renew_on_poll: false`，由业务端单独发送心跳。
- `POST /v1/jobs/{id}/renew`（空请求体）显式续租，返回 200 和最新状态；未启用、已过期、取消中或终态返回 409，未知 ID 返回 404。到期后不能复活任务。建议心跳间隔不超过租期的 1/3，预留网络重试时间。
- 到期默认进入与主动取消相同的清理路径，`error` 为 `job lease expired`。排空后才变为 `cancelled`；已有的原生调用可能需要等当前批次结束。上传原件仍按 DELETE 规则管理。设置 `cancel_on_expire: false` 时只记一次过期，不取消，也不再续租。
- 已成功、失败或手动取消的任务停止计时。租期不控制结果保留时间。多副本需按任务路由到原进程，避免代理缓存单任务 GET。

开启时 202 响应新增 `job_lease`（租期和两个行为开关），状态和列表还返回 `remaining_ms` 与 `expired`。指标 `job_lease.active` 只计有效租约，`renewed_total`、`expired_total` 分别统计续租和过期次数。

```bash
# 单独发送一次心跳，JOB_ID 取自提交响应
curl -X POST -H "Authorization: Bearer $OCR_API_KEY" "http://127.0.0.1:8080/v1/jobs/$JOB_ID/renew"
# 自动选择轮询续租或显式心跳，结果流式写入磁盘
python3 examples/async_client.py book.pdf --base http://127.0.0.1:8080 -o result.json
```

[完整 Python 示例](../examples/async_client.py) 不重试提交，防止 202 响应丢失后重复提取。只下载所选结果文件，Markdown 引用的图片可通过下方 assets 接口另取。

## 查询状态、结果与图片

```bash
curl -H "Authorization: Bearer $OCR_API_KEY" http://127.0.0.1:8080/v1/jobs/<job-id>
curl -H "Authorization: Bearer $OCR_API_KEY" http://127.0.0.1:8080/v1/jobs/<job-id>/result
curl -H "Authorization: Bearer $OCR_API_KEY" \
  'http://127.0.0.1:8080/v1/jobs/<job-id>/result?format=markdown'
```

状态可能为 `queued`、`reading`、`processing`、`finalizing`、`cancelling`、`cancelled`、`succeeded` 或 `failed`。还返回 `priority`、`pages_queued`、`pages_completed`、`error`、`source_name`、`source_type`（`upload`/`path`）、上传文件的 `source_bytes` 和结果链接。结果只在 succeeded 后可用，未就绪或取消后返回 409、未知任务返回 404。结果 JSON/Markdown 与现有 CLI 保持同一格式。Markdown 的相对图片路径可映射到 `GET /v1/jobs/<job-id>/assets/<filename.png>`。 `GET /healthz` 仅检测 HTTP 服务存活，不代表 NPU 或远端 vLLM 健康。

## 列表、中断与文件管理

| 接口 | 行为 |
|---|---|
| `GET /v1/jobs?limit=50&offset=0&status=queued` | 按接收顺序列出任务；`limit` 范围 1–200，`offset` 范围 0–1000000，`status` 可省略；返回 `items/total/limit/offset` |
| `POST /v1/jobs/<job-id>/cancel` | 对活跃任务请求取消；已完全停止返回 200 `cancelled`，仍有操作待结束返回 202 `cancelling`；重复取消幂等，成功/失败任务返回 409 |
| `GET /v1/jobs/<job-id>/source` | 下载本服务管理的上传源文件；服务器路径提交的源文件不通过此接口暴露（409） |
| `DELETE /v1/jobs/<job-id>` | 仅终态且没有运行中的工作时返回 204；移除状态、上传原件、结果及图片。活跃任务先取消并等待 `cancelled`，否则返回 409；服务器路径提交的外部原件永不删除 |

```bash
curl -X POST -H "Authorization: Bearer $OCR_API_KEY" \
  http://127.0.0.1:8080/v1/jobs/<job-id>/cancel
curl -H "Authorization: Bearer $OCR_API_KEY" \
  'http://127.0.0.1:8080/v1/jobs?limit=20&offset=0'
curl -H "Authorization: Bearer $OCR_API_KEY" \
  http://127.0.0.1:8080/v1/jobs/<job-id>/source -o source.pdf
curl -X DELETE -H "Authorization: Bearer $OCR_API_KEY" \
  http://127.0.0.1:8080/v1/jobs/<job-id>
```

取消会清除尚未开始的文档/页面任务，BOX 与模型等待最多约 20 ms 后感知；转换子进程组被终止，内置 HTTP/vLLM 请求使用传输回调退出。已提交的 ACL/ONNX 原生推理及混合了其他任务的原生批量推理不会强行破坏设备上下文，会在当前调用完成后停止后续工作。`cancelled` 表示此任务的 reader/page/finalizer 已退出；输出清理失败时 `error` 会追加错误，可使用 DELETE 重试删除；后端收到请求后是否仍计费或继续服务端生成，取决于该后端。正在上传但尚未得到任务 ID 的连接断开会释放预留并删除暂存文件。仅内存中的任务索引不会在重启后恢复；重启前残留的磁盘目录需由运维管理。接口沿用服务的 Bearer token，建议限制谁可执行删除操作。

`GET /v1/metrics` 返回受相同 API key 保护的 JSON 快照：`active_jobs`、`reserved_jobs`、`queued_documents`、`queued_pages`、`queued_page_bytes`、`reserved_page_bytes`、`inflight_upload_bytes` 以及 `admitted_total`、`succeeded_total`、`failed_total`、`cancelled_total`、`rejected_total`。已接受任务满足 `admitted_total = succeeded_total + failed_total + cancelled_total + active_jobs`；预留请求另见 `reserved_jobs`。计数器只覆盖当前进程，重启后清零，不是 Prometheus 文本格式。429 和累计容量 503 均计入 `rejected_total`。

`models.<id>` 下的 `inflight` 按正在执行的 BOX 请求计数，原生组批时一批内的每个 BOX 都计入；`completed_total` 为完成的 BOX 请求数（含失败），`failed_total` 为其中失败数，`overload_total` 为收到后端 429/503 或传输超时 的请求数。固定与自适应模式都更新这些基本指标；等待实例超时的请求计入 `acquisition_timeout_total`，不会计入已完成的推理请求。自适应控制专用的 `window_*` 指标在固定模式下不更新。

启用 [vLLM 视觉 token 分桶调度](configuration.md#vllm-视觉-token-分桶投递可选) 后，可查看 `visual_bucket_mode`、最近的 `visual_dynamic_bucket_ranges` / `visual_dynamic_bucket_sizes`、累计的 `visual_dynamic_bucket_dispatched`、`visual_selected_capture_size`、`visual_waves_total`、`visual_wave_requests_total`、`inflight_visual_tokens` 与 `peak_inflight_visual_tokens`。`visual_bucket_dispatched` 只统计静态边界，动态模式下应看临时桶指标。这些是客户端估算和投递指标，不能替代服务端的实际连续批处理与缓存指标。

## 调度和部署边界

PDF 渲染由[独立进程池](input-formats.md#pdfium-进程池)执行。高并发多文件场景可先设
`execution.document_workers=8`、`document.pdfium_workers=4`，观察 `/v1/metrics` 的 `pdfium`：
`active/peak_active/waiting` 是占用、峰值和排队会话数（会话可处于页面背压中），
`starts/recycled/discarded/timeouts` 是累计启动、计划轮换、异常丢弃和执行超时次数；
用窗口增量 `Δrender_us / Δpages` 估算单页渲染及传输微秒数，`wait_us` 是累计进程等待时间。
同时观察 Pod 总内存、页队列与 OCR 吞吐，主进程 RSS 不包含子进程。

`execution.document_workers`（默认 2）控制同时进行文件读取、PDF 渲染、Office 转换的文档数，按待处理文件优先级领取任务；`execution.max_queued_pages`（默认 2）约束就绪页面队列；`server.max_queued_page_bytes`（默认 256 MiB）约束队列中的 RGB 字节，超过单页限制的渲染页使所属任务失败。读取线程将页面所有权移交给队列，避免整页拷贝；为兼容现有采集端，`reserved_page_bytes` 字段仍返回 0。`execution.page_workers`（默认取 `execution.workers`，否则 4）限制同时在处理的页面数；`execution.box_workers`（默认 1，范围 1–128）是**所有页面共享**的 BOX 工作线程数，设置为大于 1 时单页多个 BOX 能同时识别，不会为每页再创建一套 BOX 线程。每页最多向全局池提交 `min(BOX 数, box_workers)` 个任务；布局仍先在页面线程完成。各模型还受自己的 `max_concurrent_requests`（默认 `instances`）限制。高优先级文件的**已就绪页面**优先取得空闲页面线程；BOX 池的排队不继承文件优先级。每个文件按页号和 BOX 原顺序汇总结果，文件失败不会中断其他任务；断开 HTTP 连接不取消已提交任务。

旧的 `max_queued_page_bytes` 只控制就绪队列，不包含正在转换的子进程、读取线程当前页、正在推理的页面、BOX 裁剪图像和结果缓冲。需结合 `document-workers`、`page-workers`、`box-workers`、`document.max_pixels` 和容器内存预算设置，不能将该值直接当作进程 RSS 上限。HTTP 使用 libmicrohttpd 的 poll 模式和每连接一个服务线程，支持编号超过 1023 的描述符，要求 libmicrohttpd 启用 poll 支持，`server.http_connections` 默认 128、可配 16–1024；提高该值会增加线程/FD 占用。`server.connection_timeout_seconds` 默认 30、范围 1–3600；`server.max_result_bytes` 默认 64 MiB（JSON/Markdown），`server.max_asset_bytes` 默认 128 MiB（PNG），两者范围 1 字节至 1 TiB。应在活跃任务上限之外留出状态轮询和结果下载连接。

可在[模型池配置](configuration.md#模型池)里为每个模型设置 `batch_size` 和 `max_batch_wait_ms`。相同模型 ID 的跨文件、跨页 BOX 可共同组成一次原生批量推理；`max_concurrent_requests` 是同时运行的批次数上限。单页多 BOX + 单套 vLLM 服务可用 `instances: 1, max_concurrent_requests: 8`，并在配置中设置 `execution.page_workers: 4`、`box_workers: 8`、`document_workers: 4`；即使仅有 1 页在 OCR 阶段，也能向后端发出最多 8 个 BOX 请求。vLLM 的客户端 `batch_size` 保持 1，具体并行度取决于 BOX 数和服务端容量。等待组批的页面仍计入 `page-workers` 并持有裁剪图像，不能只按已就绪页队列的字节上限估算进程内存。

本版单进程的任务状态仅在内存中，上传文件与成功输出保留在 data-dir 中直至显式删除；服务重启不会自动恢复旧任务，`max-jobs` 是进程生命周期内累计接受的任务上限，即使删除任务也不会重置。尚不支持运行中更改优先级、持久化队列、跨节点/多租户调度或幂等键。模型初始化在服务启动时进行。

ARM64 离线包在启用服务端构建的工作流通过后包含 `server.sh`，但不包含 CANN、NPU 驱动、模型权重或 vLLM 服务。310P3 + DocLayout + OvisOCR2 的服务器实机并发、长稳尚未验收；此前的 [ACL 退出 SIGSEGV 记录](https://github.com/Tan90degrees/OmniOCR/issues/2) 在用户最新测试中未再复现。

排查连接重置时，查看 `/v1/metrics.http`：`connections_active` 包含本次查询和空闲长连接，`connections_limit` 仅约束入站连接。比较 `opened_total`、`closed_total` 的增量，并同时检查进程历史最高入站 FD 编号 `peak_accepted_fd` 和系统软上限 `nofile_soft`。各计数独立采样。模型 HTTP 非批处理请求优先复用最近空闲的句柄；连接池在高峰后仍可能保留多个连接。进程 socket 总数还包含下游连接及本地通信，不能用累计任务数直接推断泄漏。

若 HTTP 已不可达，在同一 PID 命名空间执行 `python3 tools/inspect_fds.py <PID> --port 8080`（按实际监听端口修改）。对比空载、运行中、排空后的快照：`free_under_1024` 是低编号空位，`in:` 是服务入口，`to:` 按对端端口分组，`unix` 是本地套接字。采样期间可能有连接变化，未匹配项计入 other_or_changed。

## 按文件的内存预算

REST 可通过 `server.memory_budget.enabled: true` 启用。上传或路径任务先返回 202，再由读取线程探测文件和申请阶段配额；申请失败通过任务的 `failed/error` 返回。预算关闭时不限制这些阶段。CLI 和批处理不使用 REST 预算。

| 字段 | 默认 | 约束 |
|---|---:|---|
| `input_bytes` | 2 GiB | 全局转换和元数据探测 |
| `page_bytes` | 2 GiB | 全局渲染、解码、就绪页、版面与正在识别的原页 |
| `box_bytes` | 4 GiB | 全局裁剪、旋转、图像编码和 OCR 请求工作区，包括排队图片和执行工作区 |
| `result_bytes` | 512 MiB | 全局已产生和收集中的结果数据 |
| `finalize_bytes` | 1 GiB | 全局跨页合并、JSON 和 Markdown 生成工作区 |
| `max_page_bytes_per_file` / `max_box_bytes_per_file` | 对应阶段全局上限 | 单文件的页面和 BOX 字节上限，可单独收紧 |
| `max_pages_per_file` / `max_boxes_per_file` | 2 / 64 | 单文件同时持有的页面 / BOX 配额数，不限制文档总页数或单页检测结果数 |
| `max_result_bytes_per_file` | 64 MiB | 单文件结果保留上限 |
| `wait_timeout_ms` | 120000 | 每次阶段准入最长等待；独立于转换、模型排队和 HTTP 超时 |
| `pdf_base_bytes` | 32 MiB | PDF 工具与探测工作区基数 |
| `conversion_base_bytes` / `conversion_expansion_multiplier` | 128 MiB / 6 | `基数 + 倍数 × max(文件字节, ZIP 目录声明的解压字节)` |

页面预算在调用渲染器或分配像素缓冲前预留，按 PDF 页尺寸、DPI、缩放上限或图片实际宽高计算。PDFium 仅在获得配额后按指定尺寸渲染，直接传回固定长度 RGB。渲染临时区在移交页面时归还；版面结束归还版面工作区，原页配额直到该页 OCR 完成才归还。BOX 按裁剪和旋转后的尺寸，以及每个备选模型的实际 `input_resize` 计算，计入 PNG、Base64、HTTP 响应或本地张量工作区。可用 `models.<id>.memory_workspace_bytes` 加上实测的单请求 Host 临时内存。BOX 和页面工作线程数仍是并发的硬上限，阶段配额会随任务大小进一步收紧并发。

单次申请超过阶段容量会立即失败。临时不足会等待至超时；取消会退出等待并在对应分配释放后归还配额。结果额度不足时会直接使任务失败，以避免文件各自持有部分结果并互相等待。跨页合并和序列化使用独立配额，因此可以释放已经占满的结果区。

异步识别的普通裁剪入队只计 RGB，识别线程取出后才申请候选中最大的工作区，直到解码结束。等待模型槽位时仍持有工作区。全局与文件预算各自为最大待执行工作区保留余量，避免队列挤满导致无法执行；不放宽单项峰值和 BOX 数量上限。旋转、保存、head、高清重渲染及同步模式仍预留完整峰值。`memory_budget.stages.box` 中 `deferred_count` 是等待工作区的裁剪数（含尚在准备的），`execution_bytes` 是已转入执行的工作区字节，`workspace_headroom_bytes` 是最大待执行工作区，并非额外计费。预算不是 RSS。

`GET /v1/metrics` 的 `memory_budget` 显示全局和各阶段的 `bytes`、`peak_bytes`、`limit_bytes`、`leases`、`waiting`、`waited_total`、`rejected_total` 及最大的单次申请 `largest_request_bytes`（包括拒绝的申请）。`GET /v1/jobs/<id>` 在启用时返回同样口径的文件级指标，以及源文件字节、ZIP 声明解压字节和已探测页数。文件总峰值用于看实际同时持有的配额；不能用各阶段峰值相加代替它。

这是 Host 内存的调度预算。像素缓冲可从尺寸计算，第三方子进程、解码器、通用 JSON 解析、插件与运行时内部工作区仍需实测校准；ZIP 声明值是估算输入，ZIP64 和无法读取的目录按源文件字节回退。模型常驻区、设备内存、容器页缓存、线程栈和 allocator 滞留需另外留空间。部署时先用 `容器上限 − 常驻基线 − 未计量开销 − 安全余量` 得到可分配总量，再将其分给五个阶段。对 PDFium 或 Office 峰值需要强制隔离时，应给转换进程使用独立的 cgroup 限额；当前实现给它们预约额度，但不限制第三方分配器本身。

可将 [ACL + PaddleOCR-VL 示例](../configs/acl-paddle-vl-memory-budget.md) 合并到现有配置。首轮对照保持输入、DPI 和模型槽位不变，关联观察阶段等待、文件失败数、吞吐与 Pod 峰值。若容器仍有余量且某阶段持续等待，只增加该阶段额度；若文件频繁被同阶段拒绝，先比较其 `largest_request_bytes` 和 `limit_bytes`，区分单件超额与全局争抢。

## 分配器与图像缓存

在服务配置中合并以下默认值：

```json
{
  "server": {
    "allocator": {
      "dynamic_reclaim": true,
      "image_cache_bytes": 67108864,
      "recover_ratio": 0.70,
      "high_ratio": 0.80,
      "critical_ratio": 0.90
    }
  }
}
```

构建选项 `OMNIOCR_ALLOCATOR=auto|jemalloc|system`。auto 在配置时探测头文件和库。已链接 jemalloc 的二进制仍须携带对应运行库；回退时部署 system 构建。无需 LD_PRELOAD。启动环境的 MALLOC_CONF 可覆盖编译默认策略。

| 进程 | arena 默认数 | 后台线程上限 | dirty / muzzy 衰减时间 |
| --- | ---: | ---: | ---: |
| 服务主进程 | 32 | 4 | 2000 / 1000 ms |
| 每个 PDFium Worker | 2 | 1 | 500 / 0 ms |

主进程每秒读取 cgroup 用量与有限上限，沿用 `server.resource_admission.cgroup_memory_path`，独立于资源准入开关和推理 AIMD。无有效比值时不触发压力回收。阈值必须满足 0 < recover < high < critical ≤ 1。

- 达到 80%：清空并暂停缓存，主进程缩短衰减至最多 250 / 0 ms。Worker 随渲染请求收到压力信号，主动 purge 最快每 5 秒一次。
- 达到 90%：主进程也主动 purge，间隔至少 5 秒。回落到 70% 或以下恢复正常策略。关闭 dynamic_reclaim 后仍执行缓存容量和过期限制。
- 主进程只复用将被完整覆写的同容量 RGB 缓冲，单块至少 256 KiB，空闲最多 128 块、合计默认 64 MiB，约 10 秒过期。设 image_cache_bytes 为 0 关闭。空闲池独立于在用文件预算，设置容器余量时应另计。system 构建保留缓存与压力清理，不调用 jemalloc。

`GET /v1/metrics` 的 `allocator` 提供 name、stats_available、pressure、cgroup_ratio、purges_total 和 control_errors_total。统计可用时返回 allocated/active/resident/mapped/retained/dirty/muzzy 的 `*_bytes` 和 fragmentation_ratio（active / allocated）。`allocator.image_cache` 给出缓存字节数、峰值、命中、未命中及淘汰次数。`pdfium.worker_allocators` 是各存活 Worker 最近一次关闭文档时的快照；尚未上报或已回收的进程不在列表中。分配器 resident 不等于进程 RSS，也不代表容器总用量。

## 资源入口和推理出口

以下为合并到现有配置的片段。所有新增开关默认关闭；建议先打开调度和落盘，再独立对比画质选项。

```json
{
  "server": {
    "max_active_jobs": 64, "fair_pages": true, "stream_results": true,
    "memory_budget": {"enabled": true, "max_pages_per_file": 4},
    "resource_admission": {"enabled": true, "cpu_cores": 60, "sample_interval_ms": 500,
      "memory_recover_ratio": 0.75, "memory_high_ratio": 0.85, "memory_stop_ratio": 0.95}
  },
  "document": {
    "dpi": 150, "shared_frames": true,
    "adaptive_render": {"enabled": true, "min_dpi": 96, "max_dpi": 240, "min_long_edge": 1600},
    "region_render": {"enabled": true, "max_boxes": 8, "max_pixels": 1003520}
  },
  "models": {
    "ocr": {"max_concurrent_requests": 128, "inference_aimd": {
      "enabled": true, "initial_concurrency": 16, "min_concurrency": 2,
      "window_ms": 2000, "min_samples": 8, "settle_ms": 500,
      "cooldown_ms": 3000, "reprobe_ms": 15000, "backoff_ratio": 0.7,
      "additive_step": 4, "min_throughput_gain": 0.03
    }}
  }
}
```

入口不爬坡。路径和上传共用文件上限，资源正常时立即开放到 max_concurrency（默认 max_active_jobs）。
内存高水位降至 min_concurrency（默认 1），临界返回 429，恢复有滞回。按 cgroup v2 cpu.stat
的 usage_usec 和配置的 cpu_cores 算利用率，95% 时冻结增长、85% 以下恢复。默认 /sys/fs/cgroup，
可用 cgroup_memory_path 覆盖；CPU 不可用或未配置时只用内存与预算等待信号。已接收任务继续排空。
旧 server.admission_aimd 是入口兼容别名，旧探测参数不再生效；迁移时把探测参数放到模型。
指标 resource_admission 与旧别名均可读取。

异步两阶段识别中，REST 与 run_batch 在本页裁剪任务提交完后即可处理下一页。REST 此时归还页面 RGB 及页面租约；尚未识别完的页仍计入 outstanding，继续占用各自的裁剪与结果预算。最后一个识别任务结束后触发页面后处理和按页回填。fair_pages 仍限制单文件未完成页数。单文件同步 CLI 和一阶段路径不变。

inference_aimd 默认 window_ms=1500、settle_ms=300，显式设置优先。慢启动翻倍后收益不足 30% 时停止连续翻倍。保持阶段若连续两个有效饱和窗口比参考吞吐下降超过 20%（或更高的 min_throughput_gain），即使已到上限也会按 backoff_ratio 向下探测。若吞吐明显变差则回滚，明显改善则继续试降；恢复时只试探至降速前上限以内。通过 last_reason 查看 down_probe、down_probe_reverted、recovery_probe 等状态。不同 BOX 的输出长度变化也可能使条目吞吐波动，低样本或长尾场景可显式加长窗口。

出口只根据各 HTTP 模型实际槽位饱和度、成功推理项/s 和后端过载信号调节。饱和后慢启动、加性探测、
收益不足回到前次窗口，429/503/超时乘性退避，冷却期不重复降窗。支持标量 vllm、http_json、
http_multipart，可与标量视觉分桶或 http_json 原生批量共用，不与旧 adaptive_concurrency token 控制器混用。
上限取物理槽位和视觉 max_num_seqs 较小值。观察 models.<id>.inference_aimd、
response_peak_bytes、response_bytes_total；校准 max_response_bytes 必须覆盖长表格。
要达到 128 还需要足量 BOX 工作者或异步识别并发；监控入口等待和出口饱和度后再增大。

fair_pages 对原生 PDF 逐页检查竞争，按同优先级轮转，窗口取 page_workers / 活跃文件数
（至少 1），受每文件预算上限约束，资源紧张缩为 1。每段最多 16 页，恢复时重开文件，
输入路径在作业期间必须保持不变。转换件和 TIFF 仍连续读取。stream_results 将页面按编号写入
作业目录 .pages，按序流式生成两种结果；跨页表格回读前页及根页，合并时独占 finalize_bytes，
超预算失败。使用有容量限制的磁盘，预留中间文件和最终结果的空间；下载仍受 max_result_bytes 限制。

shared_frames 使用匿名 memfd，主进程读入自有 RGB，创建失败回退 Socket。adaptive_render
在 PDFium 子进程中检查最多 256 个顶层对象，矢量小页或小字体允许提高清晰度，单一整页扫描图
参考双轴有效分辨率，复杂对象保持基准。region_render 只处理 REST 原生 PDF 的少量 bbox 识别框，
对小字、表格、公式在空闲 Worker 上尝试 2 倍局部渲染，忙时复用原图，保持页面坐标。
吞吐和质量需要分别测量。pdfium 指标含 shared_frames、adjusted_pages、region_renders、yields。

## 按 endpoint 共享推理并发

在 v1 或 v2 配置顶层增加以下字段。省略或设置 `enabled: false` 时仍按模型独立调度。

```json
{
  "endpoint_concurrency": {
    "enabled": true,
    "groups": {
      "paddle": {
        "endpoints": ["http://127.0.0.1:18079/v1/chat/completions"],
        "max_concurrent_requests": 128,
        "inference_aimd": {
          "enabled": true, "initial_concurrency": 16, "min_concurrency": 2,
          "window_ms": 2000, "min_samples": 8, "additive_step": 4
        }
      }
    }
  }
}
```

- 按 HTTP 模型（v2 为 executor）的 endpoint 或 batch_endpoint 完整字符串匹配，含路径、查询参数及末尾斜杠。
  命中任一地址，整个模型进入该组，标量与原生批量请求都受控。可在同一数组列出多个别名；
  同一 URL 不能重复配置，单个模型不能跨组。未匹配的模型保持独立。
- 组配置**替换**模型 max_concurrent_requests、max_inflight_items、inference_aimd 和旧 adaptive_concurrency。
  不写组内 inference_aimd 即固定并发。每组上限 1～128，一个模型可以用满全部名额，
  多模型按先到先得共享。比如两个模型原来各限 1、64，组限 32 后任一模型均可占 32，两者总和也最多 32。
  每模型独立创建足够的客户端槽位，instance_overrides 仅应用到有效槽位，后续槽位沿用默认批量配置。
- 一次原生批量调用占一个调用名额和实际条目数的 items 额度。组内设置 max_inflight_items（1–16384，默认 16384）共享条目总量。各模型的预处理、插件、响应解析、队列深度、申请超时及
  视觉调度的 max_num_seqs 等协议约束保留。共享等待沿用本次 acquire_timeout_ms 的剩余时间。
  组 AIMD 只接收组内调用结果，不读取入口 CPU 或内存信号。
- 共享范围是一个 ModelRegistry（REST 单进程），不同 Pod 不共享。查看 /v1/metrics 的
  endpoints.paddle 下的 concurrency_limit、inflight、peak_inflight、queued、acquisition_timeout_total
  和 inference_aimd。models.<id>.endpoint_group 标识归属；模型 inflight 含等待组名额的任务，
  不要把各模型的并发槽位相加作为出口并发。

## 输入格式

路径提交与二进制上传共用 [输入格式注册表](input-formats.md)，支持 PDF、扫描/拍摄图片（含多页 TIFF）、DOC/DOCX、PPT/PPTX、XLS/XLSX、RTF、ODT/ODS/ODP、EPUB、OFD、HTML/HTM、CSV。扩展名大小写不敏感。

`POST /v1/jobs/upload?extension=.csv` 仍接收原始文件二进制；不改变现有任务、优先级与结果 API。HTTP 202 表示入队，不代表转换成功；缺失 Calibre/OFD 工具或无效文件会通过任务的 failed/error 返回。上传 HTML 不能携带邻接资源目录，应使用自包含 HTML；路径提交可解析文件旁的相对图片。服务进程需有对应转换器和字体。

## 性能与容量

等待读取的文档使用独立优先堆，已经完成的任务仅保留查询状态，不参与调度扫描。页面内串行 BOX 直接运行在页面线程；模型池限制仍然生效。结果和图片通过文件响应传输，避免每次下载将整个文件读入并复制到内存。

累计任务上限、进程内状态、64 个 HTTP 连接上限及文档转换资源约束仍然存在；本轮未加入任务回收或持久队列。压测命令与优化路线见 [并发与性能](performance.md)。

## 相关文档

[REST 演示](getting-started.md#启动-rest-演示) · [输入格式](input-formats.md) · [调度原理](architecture.md)

### 异步候选供给

`execution.async_recognition` 的字段、内存边界及三类超时见[配置说明](configuration.md#异步-box-识别可选)。开启后 `--box-workers` 控制准备线程，识别线程与模型 HTTP 槽位分别配置；`/v1/metrics` 的顶层 `recognition` 能观察候选供给和背压。CLI 覆盖 BOX 线程数不会覆盖识别池配置。
