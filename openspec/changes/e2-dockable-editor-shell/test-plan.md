# E2 测试计划与验收矩阵

## 1. 新增与扩展用例清单

| 用例 ID | 类型 | 所属切片 | 核心验收断言 |
| :--- | :--- | :--- | :--- |
| `rhi-overlay-texture-registry` | CPU | E2a | 1. `packOverlayTextureId`/`unpackOverlayTextureId` 全位宽对称；<br>2. 逻辑容量固定 64 项（0 字体、1 视口、2..63 用户纹理），第 63 张用户纹理注册被明确拒绝；<br>3. 注销后复用槽位递增 generation，旧代 ID 被判过期失效；<br>4. `computeViewportRenderExtent` 覆盖正常 DPI 缩放、折叠/负值/NaN 返回 `{0,0}` 及最大边夹持；`mapPanelPointToViewportPixel` 覆盖四角、中心、面板外与零尺寸；<br>5. `planPresentationGraph` 验证 `EditorViewport`（活跃与折叠 `0×0`）下 `ViewportColor` 的 `ColorWrite → FragmentSample`、`Output` 清除、折叠时跳过场景 Pass 与间接屏障，以及 `editorViewport && !lighting` 拒绝 |
| `rhi-descriptor-heap-scene-layout`（扩展） | CPU | E2a | 验证 `kHeapOverlayImageBase == 271`、`kHeapOverlayViewportImageBase == 272`、`kHeapOverlayUserImageBase == 274`、`kHeapOverlayImageCount == 65`、`kHeapTotalSceneImages == 336` 及对应 `planDescriptorHeaps` 字节对齐与紧预算拒绝 |
| `sample-offscreen-viewport-parity` | GPU (`gpu`, Sync Validation) | E2a | 在 Vulkan 1.3 Set 与 1.4 Heap 两条路径均执行：<br>1. **无重复 Gamma 对拍**：同尺寸 `EditorViewport`（全屏 `Scene View` quad）与 `Direct` 输出像素误差 `<= 1/255` 且 GBuffer 探针一致；<br>2. **多纹理采样与非法拒绝**：注册红/绿两张用户 RGBA8 纹理与字体/视口同屏绘制，校验各自区域颜色准确；注销其一后使用旧代 ID 触发 `InvalidArguments` 拒绝；连续注册超 62 张用户纹理被明确拒绝；<br>3. **在途缩放、折叠恢复与 F11 切换**：在上一帧仍在途条件下连续执行 `320×180 → 448×252 → 256×144 → 384×216` 视口缩放、折叠 `0×0`（`available == false`、Overlay 存活）、恢复 `320×180`、`EditorViewport ↔ Direct`（F11）切换、窗口 Resize 与干净关闭；全程零 Debug Sync Validation 错误且 `resourcesReleased == true` |
| `editor-input-routing` | CPU | E2b | 1. 仅在 `Scene View` 内按右键开启漫游，拖动移出面板仍保持漫游，释放右键或窗口失焦/隐藏后立即退出并请求恢复 `CursorMode::Normal`；<br>2. 恢复光标后的首帧光标差值被丢弃（零视角跳变）；<br>3. 文本输入或菜单激活时屏蔽 WASD/QE 与快捷键；<br>4. `F11` 切换 `EditorViewport ↔ Direct` 保留布局状态；<br>5. CLI 参数 `--pure-viewport`、`--hidden`、`--screenshot`、`--benchmark` 与零参启动的模式判定 |
| `editor-layout-and-selection` | CPU | E2b | 1. `SceneOutline` 在无编辑帧保持相同 `(sceneGeneration, revision)` 零重建，编辑节点后递增 `revision`，重开场景递增 `sceneGeneration`；<br>2. 同名节点由稳定 `uint64_t` ID 独立区分，切场景后旧 `EditorSelection` 自动清空；<br>3. 中文 UTF-8 节点名与路径安全校验/截断；<br>4. 损坏的 `editor_prefs.json` / 不可写路径降级回出厂默认配置且不崩溃；<br>5. Console 按 `sequence` 增量拉取 `LogRingSnapshot`、过滤级别/关键字并正确展示 `droppedCount` |
| `sample-editor-workbench` | GPU (`gpu`, Sync Validation) | E2b | 在 Vulkan 1.3 Set 与 1.4 Heap 两条路径实跑完整 `EditorShell` 五大停靠面板与 `Scene View` 离屏渲染，验证：<br>1. 工作台模式下 Set 与 Heap 同布局采样一致、画面非空且零 Validation 错误；<br>2. 运行期 `F11` 切至 `Direct` 纯画面（与无 UI 直出像素一致）再切回工作台；<br>3. 既有 `--hidden` 展示室启动与四配置基准零退化 |

## 2. 分级验证与门禁策略

- **切片开发期间**：增量编译受影响目标并运行受影响 CTest（`ctest --test-dir build/Debug -C Debug -R "<pattern>" --output-on-failure -j 4`），按 E2a-1 → E2a-2 → E2b-1 逐片绿灯推进。
- **E2 阶段收口**：更新 `workflow/p0-checks.json`（登记上述 5 项新用例，其中 `sample-offscreen-viewport-parity` 与 `sample-editor-workbench` 标 `gpu`），在统一根 `build/` 执行一次 `python scripts/build_checks.py`（Debug & RelWithDebInfo 双配置零警告，119/119 全过），随后交 DSH 独立代码评审 `PASS` 后提交。
