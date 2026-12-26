# 非线性推理压测

在仓库根目录执行（正常构建依赖，四层对照额外需要 Python reportlab）：

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release -DOMNIOCR_BUILD_TESTS=ON
cmake --build build --target omniocr_nonlinear_bench -j2
./build/omniocr_nonlinear_bench benchmarks/sweep.json > sweep.log
python3 benchmarks/layers.py build/omniocr_nonlinear_bench > layers.log
```

不需要启动服务或下载模型。程序只在显式构建时生成，不安装。每行 BENCH 后为一条 JSON；错误数、结果映射或队列清理不符合预期时非零退出。CI 跑四层对照，不对共享机器的时延设硬阈值。

- raw：直接调用同一模拟器；pool：真实 ModelRegistry，按 cap 个调用线程闭环施压。固定条数含启动及收尾。seconds 模式到点停止新提交，等待在途清空；以 trace 中每秒速率分析稳态，整轮 box_s 含排空。
- page：64 个单页 PPM；file：8 个八页 PDF，实际 PDFium 渲染。两者都走 Pipeline.run_batch、固定版面、异步裁剪识别、后处理和结果写盘。每页 16 项，末项可选 6 倍延迟。页与文件路径校验每页框数、顺序和文本。相同位置返回相同文本，不区分不同页的同位置内容。无 HTTP、REST 准入、内存预算、真实模型及图片编码开销。改变 page_workers 也改变页面供给，不单独证明等待屏障的因果关系。
- 自定义 JSON 数组：layer、items、cap（1–128）、base_ms、knee、penalty。按进入后端时的在途数除以 knee 得 x，耗时为 base_ms × [max(1+x, 2x) + penalty × max(0,x−1)²]。penalty=0 为平台。drop_s 至 restore_s 将 knee 减半，仅影响新进入的调用。tail_every 每 N 项产生一个慢请求；raw/pool 的 fault_every 每 N 项轮流抛出 429、503、传输超时异常（不模拟真实网络阻塞）。aimd 对象直接传入 inference_aimd，省略使用固定并发。sweep 的第二段动态测试特意从最大值启动，和默认慢启动区分。
- box_s 是成功条目/墙钟秒，backend_p95_ms 仅统计模拟调用，mean_active 为在途数时间积分除以总时长。trace 的 limit、active 是瞬时采样，rate 为区间成功条目/秒。该合成曲线用来验证调度行为，不能估算具体 NPU 吞吐。
