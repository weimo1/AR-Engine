# P3c 学习走读：静态场景切换与 GBuffer 同步

## 第一段：一次场景切换

以已交付的 T24 静态场景为实例。先看 [P3b 时序与所有权](../openspec/changes/p3b-static-scene-assets/design.md)，然后从 [RuntimeSession 公开接口](../engine/runtime/include/runtime/RuntimeSession.h) 跟到 [打开场景入口](../engine/runtime/src/RuntimeSession.cpp)，再沿 [渲染提交](../engine/render/src/StaticSceneRenderer.cpp) 和 [呈现切换](../engine/rhi/src/vulkan/Presentation.cpp) 查清：

1. 谁持有候选 CPU 场景、活跃 GPU 绘制列表和共享网格？
2. 为什么纹理上传完成与旧帧使用完成是两个不同的条件？
3. 哪一步是提交点？新纹理只上传了一半时，旧画面、共享网格和候选资源分别怎么办？

## 第二段：同步调用如何建立在异步接口之上

从 [RHI 公开接口](../engine/rhi/include/rhi/RhiSession.h) 找到 `uploadImage`、`TransferToken`、`pollTransfer` 和 `waitTransfer`。结合 [传输实现](../engine/rhi/src/vulkan/resources/Transfers.cpp) 与 [同步纹理创建](../engine/rhi/src/vulkan/resources/DeviceResources.cpp)，区分提交成功、GPU 完成和资源就绪。设想把加载改为后台进行，再说明谁轮询、何时允许切换、在途资源还要保留多久。

## 第三段：T27 GBuffer

开工前共同讨论一帧的附件归属和写读契约，画出几何写入、光照读取与帧槽复用的时序。先确定遇到异常时要观察哪一段、可能原因与排除证据，再落实到接口和实现。

对照 [P3c 附件使用与复用方案](../openspec/changes/p3c-materials-lighting/design.md)，追踪一份 GBuffer 附件由哪个帧槽持有、几何阶段如何写入、光照和调试如何读取、尺寸变化后何时释放。T27 实现落地后补实际 shader、调用链、屏障和测试入口。

| 条目 | 工程状态 | 学习状态 |
| --- | --- | --- |
| T26 材质参考求值 | `c02e00e` 已交付，VS 基线 69 条断言通过 | 数值实验可选 |
| T24 场景切换与上传时序 | `0af88e0` 已交付 | 待走读 |
| T27 GBuffer 资源与同步 | 待实施 | 待实际代码走读 |
