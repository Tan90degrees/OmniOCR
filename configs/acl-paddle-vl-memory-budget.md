# 在现有 ACL + PaddleOCR-VL 配置中启用文件内存预算

将以下字段合并到现有 `server` 节点。路径、路由、模型绑定和 vLLM 启动参数使用原配置。

```json
{
  "server": {
    "memory_budget": {
      "enabled": true,
      "input_bytes": 2147483648,
      "page_bytes": 2147483648,
      "box_bytes": 4294967296,
      "result_bytes": 536870912,
      "finalize_bytes": 1073741824,
      "max_page_bytes_per_file": 1073741824,
      "max_box_bytes_per_file": 2147483648,
      "max_pages_per_file": 2,
      "max_boxes_per_file": 64,
      "max_result_bytes_per_file": 67108864,
      "wait_timeout_ms": 120000
    }
  }
}
```

五个全局阶段上限加起来为 9.5 GiB 调度配额。容器还要为模型、服务常驻内存、文件页缓存及估算误差留出空间。可根据真实容器峰值调整。`max_boxes_per_file` 会同时约束等待推理的裁剪任务，因此如果业务期望一份文件就填满 128 个请求，可在校验内存余量后调大 BOX 数和字节限额。

HTTP 响应预算基于模型的 `max_response_bytes`。按真实表格、长文本结果确认上限再调小该值，以免影响有效吞吐或截断大响应。`models.layout_om.memory_workspace_bytes` 可补充 ACL 后端临时 Host 内存的实测值。

详情见 [REST 服务内存预算](../docs/server.md#按文件的内存预算)。

## 同时启用提取 API 的自适应窗口

将下列字段合并到同一个 `server` 节点：

```json
{
  "max_active_jobs": 64,
  "admission_aimd": {
    "enabled": true,
    "min_concurrency": 2,
    "initial_concurrency": 4,
    "max_concurrency": 32,
    "additive_step": 2,
    "window_ms": 5000,
    "min_samples": 8,
    "min_throughput_gain": 0.05,
    "backoff_ratio": 0.7,
    "memory_recover_ratio": 0.75,
    "memory_high_ratio": 0.85,
    "memory_stop_ratio": 0.95
  }
}
```

先检查 `/v1/metrics` 的 `admission_aimd.cgroup_memory_available`，再通过固定负载观察 `limit`、`last_reason` 和 `window_pages_per_second`。窗口单位是文件；服务端 vLLM 的 `max-num-seqs` 和客户端模型槽位沿用原配置。
