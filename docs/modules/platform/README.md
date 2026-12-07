# platform

platform 管理窗口和平台事件，向 runtime 提供窗口状态与呈现所需的接入信息。Vulkan 对象与同步由 rhi 管理。构建目标 `ar_platform` 为静态库，公开接口使用 C++ 值类型与 core 错误类型，GLFW 通过项目固定的 vcpkg baseline 私有链接。选型见 [ADR-0007](../../adr/0007-基础构建与第三方依赖选型.md)。

## 窗口接口

| 接口 | 职责 |
| --- | --- |
| `Window::open(config)` | 按尺寸、标题及可见性创建窗口，返回唯一所有者或明确的错误。GLFW 使用 `GLFW_NO_API`。 |
| `pollEvents()` | 在主线程轮询系统事件。 |
| `requestClose()`、`shouldClose()` | 设置和读取关闭请求；由调用方决定何时结束事件循环。 |
| `framebufferSize()`、`isMinimized()` | 分别查询帧缓冲的像素尺寸和窗口的最小化状态。 |
| `waitEvents(seconds)` | 在主线程等待窗口事件，超时后返回。 |
| `requiredInstanceExtensions()` | 显式查询时才访问 Vulkan loader，返回独立持有的扩展名副本或查询错误。窗口销毁后副本仍有效。 |

## 所有权与失败

P1a 支持一个活动窗口。`Window` 负责 GLFW 初始化、窗口销毁和终止 GLFW，整个生命周期均在主线程。无效尺寸和重复打开在调用 GLFW 前返回错误。初始化成功后若创建失败，本次打开操作释放 GLFW 会话。关闭请求只设置标志，实际销毁由所有者析构触发。GLFW 失败会保留描述和原始错误码。

呈现接入通过 `nativeWin32Handle()` 借出窗口句柄，由 runtime 传给 RHI。句柄随窗口失效，platform 不创建 Vulkan surface。当前阶段的范围和验收见 [P1a](../../../openspec/changes/p1a-first-frame/proposal.md)。

## UI 事件队列的溢出恢复

GLFW 回调写入固定容量的私有队列，不分配内存且不向 C 栈传播异常。仅合并相邻的鼠标移动，保留跨按键/按钮边沿的顺序。队列满时丢弃不完整历史，先为所有受支持的键和鼠标按钮生成释放事件，恢复实际焦点，再保留触发溢出的新事件。恢复允许丢失字符和点击，不能留下持续按住状态。不能依赖同帧焦点丢失/获得来清理，因为消费者可能只保留最终焦点。

takeUiEvents 成功取得独立副本后才清空队列；分配失败返回空批次，保留队列以供下次重试。相关纯 CPU 回归归入 platform-input-state。


### 延后关闭（2026-12-06）

Window 的 `cancelCloseRequest()` 仅在 owner 线程清除 GLFW should-close 标志，使应用在收到 X/Alt+F4 后仍可绘制保存提示。窗口资源寿命不变；应用再次接受关闭时正常退出并析构。编辑器在帧输入和呈现返回 Closed 的两个观察点使用同一裁决，隐藏窗口回归验证 request→cancel→poll→request 可继续运行。
