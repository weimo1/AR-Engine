# 验收

- T99 先补 sample-resize 下的真实隐藏窗口回归：同一 Shader、尺寸、清屏，旧 RhiSession 与 RuntimeRenderer 顺序录制四帧并逐字节比较，断言非清屏内容，扫描 Validation 错误；现代未接三角形时该比较应失败。
- 同标签覆盖真实 RuntimeSession 路由、resize、最小化/恢复、关闭；保留原 GBuffer 节。使用进程自身的隐藏窗口，不操作用户窗口。
- 受影响用例含 sample-resize、public-headers、render-display-and-overlay-set-heap-parity，以及既有三角形截图/模式/错误分类用例；新增 CMake 源，收口跑一次根 build 双配置干净门禁。
- T100/T101 各自实施前补能区分原语义的用例；本批没有静态预览、查询入口替代或性能量化证据。统一评审按最终提交范围，不按小切片停等。
