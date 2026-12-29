# AR Engine 场景库

## 使用

启动 ar_engine.exe，在 View → Demo Scenes 选择 Lake Showcase、Feature Test、Occlusion Stress、Sponza Atrium、Sculpture Studio 或 GI Test Room。先结束拖动并按 Ctrl+S 保存修改。固定帧数的自动测试不提供菜单。没有安装的场景显示 Not installed。

菜单只检查文件与目录。选择后由 EditorApp 结束当前工作区和 RuntimeSession，再在同一进程打开目标资产根。窗口会重建，旧场景的选择与撤销历史不会跨场景带入。目标启动失败时尝试重新打开上个磁盘场景一次。没有同时常驻多份世界，也不保证驱动立即释放所有缓存。

湖景保留原来的 HDR。三个本机测试场景默认使用中性环境光，避免方向调试色遮盖材质。Bunny、Buddha 和 Dragon 各自是一个场景节点，可整体选中和变换。Sponza 按材质保留子网格，仅导入旧版 OBJ 的基础色与遮罩，不导入旧 MTL 的高度图和镜面参数。

## Occlusion Stress

从 View → Demo Scenes → Occlusion Stress 打开（`showcase/occlusion_test.json`）。它复用 `showcase` 目录下的程序生成几何（无新增二进制大资产），使用中性常量环境。场景采用多隔间走廊结构：前景厚重遮挡墙与可通视门洞后方布置大量高模环结与 PBR 材质球体，走廊窗口混合 Alpha Mask 镂空屏风与 Blend 玻璃。用于实测和可视化 A（Frustum Only）/ B（Depth Prepass）/ C（HZB Current Frame）/ D（HZB Two Pass）四种剔除模式在高遮挡、转角显露和俯视开放视角下的真实耗时与剔除率。

## Feature Test

从 View → Demo Scenes → Feature Test 打开。它与 Lake Showcase 共用程序生成的几何和贴图，各自使用独立的场景文件。Feature Test 使用中性常量环境，不自动载入湖景 HDR。菜单按场景文件标记当前选择，切换沿用现有保存保护和退出流程。安装包内的 `content/showcase/LICENSE.txt` 说明资产来源。

在 Render Settings → Camera & Preset 中填写 `feature_overview.json` 或 `feature_contact.json` 并点击 Load Preset，分别恢复全景或左侧接触阴影近景。相机预设只控制观察条件。检查 AO 时看箱底及墙角，检查时域抗锯齿时横移观察中间细杆和镂空边缘，检查透明响应时看右侧玻璃后方的网格。亮条用于观察 Bloom 以及锐化过冲。

### 固定相机路径截图

从仓库根目录运行。四组均为 Heap 1280×720、方向光、固定曝光、Bloom 和 16 样本 GTAO。相邻两组依次启用 TAA、Temporal GTAO（包含 24 相位采样）、CAS 0.5。每组预热 24 帧，在相同横移路径的第 15、30、45 帧截取最终画面。

~~~powershell
$bin = (Resolve-Path 'build/RelWithDebInfo/editor/RelWithDebInfo').Path
foreach ($name in 'reference','taa','temporal','cas') {
    & "$bin/ar_engine.exe" --benchmark "$bin/benchmark/feature_$name.json"
    if ($LASTEXITCODE) { throw "Feature Test failed ($name)" }
}
~~~

输出位于用户输出目录的 `benchmark/feature-*/captures/`。这些配置只抓图，不进行计时。定量性能实验应关闭抓图，并另行记录设备、构建身份和采样条件。

## 可选资产安装

本机已生成 Debug 与 RelWithDebInfo 两套。每套在对应可执行文件旁的 content/demos 下，清理 build 前请另存已编辑的场景。模型与纹理不随仓库分发。重新安装需要 Python、NumPy、原始 Art 目录和空目标目录。脚本仅用于离线生成资产。

~~~powershell
foreach ($cfg in 'RelWithDebInfo','Debug') {
    foreach ($pack in 'sponza','sculptures','room') {
        python editor/content/build_local_scenes.py 'F:/cpp project/Art' $pack --out "build/$cfg/editor/$cfg/content/demos"
    }
}
~~~

## 实验镜头

| 场景 | 固定条件与运动 | 检查内容 |
| --- | --- | --- |
| Showcase | 保持原 HDR、材质和相机 | 反射、曝光、Bloom 和基准截图 |
| Sponza | 中庭沿长轴平移，再横移经过前景石柱。锁曝光、固定分辨率与时间步 | GTAO 看柱脚和拱顶。TAA 对照同一帧号的织物、叶片和遮挡显露。CSM 看长廊接缝 |
| 雕塑棚 | 固定白瓷兔、金属佛像、青色龙；先固定相机移动灯，再固定灯转相机 | 分开比较几何自遮挡、材质高光与接触阴影。先统一粗糙度再做几何对比 |
| 红绿墙 | 固定相机与方向光，锁曝光。保留关闭 GI 的基准，增加中性墙对照 | 在白块暗侧、兔子腹部、后墙取线性 HDR。换墙色验证反弹，移动白块检查漏光与收敛。当前场景是开放式测试房间，没有实测 GI 真值 |

## 参考

- [Intel GPU Research Samples](https://www.intel.com/content/www/us/en/developer/topic-technology/graphics-research/samples.html) 提供 Sponza 研究场景。本地使用较早的 Crytek OBJ 版本。
- [AMD Cauldron](https://gpuopen.com/fidelityfx-cauldron-framework/) 的 glTF 样例支持相机、物体和灯光动画，可参考其可重复镜头。
- [XeGTAO](https://github.com/GameTechDev/XeGTAO) 提供原始遮蔽、空间滤波和时域结果对照。
