# PP-DocLayoutV4 → PaddleOCR-VL

[示例配置](../configs/doclayout-v4-paddle-vl.v2.json)使用本地 V4 做版面检测，第二阶段调用
`127.0.0.1:18079` 的 `PaddleOCR`。表格、公式和普通文本使用不同提示词，图片保存为资产。
默认启用一个版面实例、32 个 BOX worker，OCR 客户端并发上限为 128。服务端的
`--max-num-seqs` 仍由 vLLM 设置。

## ONNX Runtime

从 [PaddlePaddle 官方 ONNX 导出](https://huggingface.co/PaddlePaddle/PP-DocLayoutV4_onnx)
下载 `inference.onnx`，放到 `configs/PP-DocLayoutV4/` 或修改配置的 `executors.layout.path`
（相对配置文件解析）。原生 Paddle 的 `inference.json`、`.pdiparams` 和 Transformers
权重不能直接传给 ONNX Runtime。

```bash
cmake -S . -B build -DOMNIOCR_WITH_ONNX=ON -DONNXRUNTIME_ROOT=/opt/onnxruntime
cmake --build build -j4
build/omniocr --config configs/doclayout-v4-paddle-vl.v2.json --input page.jpg --output out
```

只验证版面时，可将 `executors.ocr` 整个替换成
`{"backend":"mock","response":{"text":"test"}}`。查看 `out/result.json` 中的
`raw_type`、`bbox`、`polygon` 和 `reading_order`，此时文字是占位值。

## 昇腾 ACL

使用启用 `OMNIOCR_WITH_ACL=ON` 的构建。将示例的 `executors.layout` 中
`backend` 换成 `acl`，`path` 指向对应 SoC 的静态 OM，删除 `intra_op_threads`，
添加 `"device_ids": [0]`。先用 BS1 验证，静态 BS>1 时 `batch_size` 必须与导出一致。
OM 需要保留下述接口；实际 ATC 编译、算子支持和精度需在目标 CANN 环境验证。

* 输入名应与导出图一致。FP32 RGB NCHW，双三次缩放到 800×800，除以 255。
  `im_shape=[800,800]`，`scale_factor=[800/H,800/W]`，不能复用旧 21 类模型的常量比例。
* `decoder.type=pp_doclayout_v4` 的 `output_indices` 默认 `[0,1,2,3,4]`，
  依次是 FP32 框 `[sum(count),10]`、数量 `[B]`、查询 ID `[B,K]`、
  FP32 相对顺序和后继关系各 `[B,Q,Q]`。数量及 ID 支持 INT32/INT64；官方 K=Q=300。
  若 OM 重排输出请按实际槽位配置。第六个页面形变输出未用于整页矫正。
* 采用官方 25 类顺序，保留分数大于 `score_threshold` 的框。默认打开四边形
  `layout_nms`（同类 0.60、异类 0.98），重复框可通过关闭它排查。
  [阅读顺序算法](https://github.com/PaddlePaddle/PaddleX/blob/develop/paddlex/inference/models/layout_analysis/utils.py)
  在去重前按查询计算，去重后序号可能不连续。布局适配器用 `paddle.doclayout_v4` 和原页像素，
  不要叠加布局缩放。旧 `paddle_layout` 六列框解码器不适用。
