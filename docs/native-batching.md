# 原生批量推理

同一模型（v2 executor）跨文件、页和 BOX 共用 FIFO。不同模型只共享出口额度，不混批。仅当推理接口确实接受独立多项时设置 batch_size>1。http_json 默认复用 endpoint；batch_endpoint 可覆盖目标。http_request 插件需要 ABI v2，宿主只发一次 HTTP 请求，尾批只有一个元素时仍用批量协议。普通 vLLM Chat Completions 保持单条并发。回滚设 batch_size=1 并清除启用批量的 instance_overrides。

## 压测起点

以下片段合并到现有 v1 配置（v2 放在对应 executor）。示例先固定 64 个逻辑在途项，按实际服务改 URL、插件和超时。推理服务限制还需考虑其他实例、上下文长度和显存，不从 max_num_seqs 自动推导。

```json
{
  "execution": {"page_workers":16,"box_workers":64,"on_error":"record"},
  "models": {
    "ocr": {
      "backend":"http_json","endpoint":"http://infer:8080/predict",
      "request_plugin":"vendor.ocr","plugin_options":{"tenant":"demo"},
      "parameters":{"temperature":0,"max_tokens":4096},
      "batch_size":8,"max_concurrent_requests":8,"max_inflight_items":64,
      "max_batch_wait_ms":2,"max_pending_requests":128,"acquire_timeout_ms":30000,
      "max_batch_pixels":8028160,"max_batch_bytes":33554432,"max_pending_bytes":268435456
    }
  }
}
```

| page_workers | box_workers | batch_size | max_concurrent_requests | max_batch_wait_ms | 最大实际项 |
|---:|---:|---:|---:|---:|---:|
|16|64|1|64|0|64|
|16|64|4|16|2|64|
|16|64|8|8|2|64|
|16|64|16|4|2|64|

先固定样本、同一顺序和相同参数，比较有效 BOX/s、页/s、P95、错误和内存，再尝试提高额度。异步识别还受识别池供给限制。仅调整并发不会改变 vLLM 服务本身。若请求共享后端，将 max_concurrent_requests、max_inflight_items 和 inference_aimd 放在同一个 endpoint_concurrency 组上，避免各模型重复放大。并发上限指 HTTP 调用，条目上限指有效输入（不计静态模型尾批填充），二者同时生效。开启 inference_aimd 后窗口仍按调用数调节，min_samples 计成功调用，收益按成功条目/s 评估。HTTP 429/503 或传输超时反馈退避；不自动拆批重放。

## 预算与输出

- max_inflight_items 范围 1–16384，默认 16384。max_batch_pixels 按 resize 后的宽×高求和，max_batch_bytes 与 max_pending_bytes 计 RGB 数据字节加 prompt 字节，范围 1–2^40，默认不另限。不是 PNG、Base64 或完整 HTTP 报文大小，仍需文件内存预算及插件、响应上限。队列字节仅计待发项。单项超过批预算或队列无空间直接报错。
- 队首等待满 max_batch_wait_ms 或批满、下一项超出预算即发。acquire_timeout_ms 限制模型排队及共享出口等待，HTTP 另用 timeout_seconds。已发出的混合批取消单个任务时等待调用结束并丢弃其结果，全部取消时 HTTP 可协作中止。原生库或阻塞插件必须自行保证返回。
- 同序 results 或全部带唯一、从零开始的 index。数量或索引映射不可靠时整批失败。单项非空 error、null、finish_reason=length 只让对应项失败。HTTP/插件整体异常影响本批，后续批可继续。要保留同页成功结果，配置 on_error=record。usage 优先用整批统计，否则累加逐项值；插件须保留这些字段。原生 http_json 批量显式配置的 parameters 位于顶层；单条协议不变。
- /v1/metrics 的 models.<id>.batch 提供 batch_size 与 max_batch_wait_ms（各槽位最大值）、batches_total、batch_items_total、avg_batch_size、fill_ratio、failed_batches_total（全失败）、partial_failed_batches_total、failed_items_total、inflight_batches、inflight_items、peak_inflight_items、queued_items、queued_bytes、queue_rejected_total、queue_timeout_total、queue_cancelled_total、flush_full/timeout/budget_total。批统计仅计进入执行器的调用，混合槽位的单条调用计 1。queue_wait_ms_p95、backend_latency_ms_p95 是进程生命周期累计直方图上界（毫秒，2 的幂）。模型在途包含等待共享出口的项，真实共享额度见 endpoints.<组名>.inflight_items、peak_inflight_items。
