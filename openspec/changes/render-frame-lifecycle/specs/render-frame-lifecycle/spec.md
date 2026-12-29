<!-- Generated from proposal.md; source-sha256: 7959e2695f9a9aa330b63967fdb0bfca6d0fd69402789cf2fba4891042ff3589. Do not edit. -->

## Purpose

让 Renderer 保持可读的帧顺序，统一登记跨帧生命周期，保留三种历史各自的有效条件。

## ADDED Requirements

### Requirement: 视图准备与帧提交分开交接

Renderer SHALL 只允许准备者撤销本次成功取得的待发布项。构图成功后由帧负责终结。冻结相机在有有效历史键时 SHALL 按完整视图身份隔离，不改变无历史视图的既有公开约定。

#### Scenario: rf-prepare-rollback
- **WHEN** 已有视图 A 构图成功，视图 B 在取得遮挡租约后、取得阴影租约后或禁用暂存后失败，另测同键重复准备遭拒
- **THEN** 局部回滚只处理本次新增项，不撤销 A 或同键第一次的登记。若图已经部分写入且无法安全回滚，整帧禁止提交并统一取消，上一版保留，下一帧可重试

#### Scenario: rf-view-incarnation
- **WHEN** 同一 viewId 的两代有效视图使用不同相机并分别冻结，随后销毁旧键，另测无效历史键与切换冻结
- **THEN** 新代不继承旧相机，旧键销毁不解除新代冻结，无效键不分配跨帧历史，关闭后无残留

### Requirement: 历史发布跟随真实提交点

Renderer SHALL 对待处理的时域、遮挡与阴影范围历史使用同一真实渲染提交点。每种历史 SHALL 自行决定能否发布。帧取消不得将未提交数据变为已发布结果。

#### Scenario: rf-submit-cancel
- **WHEN** 两个视图在已有历史后准备候选，分别注入准备失败、提交前取消与成功提交后呈现失败
- **THEN** 失败视图不发布候选，取消帧保留旧历史，提交后呈现失败保留已提交引用且不重复提交或撤销

#### Scenario: rf-view-retire
- **WHEN** 一个视图冻结或禁用效果后删除，另一个视图继续渲染，在途帧完成前发起关闭
- **THEN** 各历史遵守原冻结与失效语义，另一视图无污染，尾部读写完成前资源不复用，重复清理不重复释放

#### Scenario: rf-frame-authority
- **WHEN** 活跃 RenderFrame 期间尝试底层直接提交、取消或关闭，随后执行作用域移动、正常提交或放弃
- **THEN** 旁路操作不能结束受管帧，移出对象析构无副作用，提交与取消只有一个生效。保留独立自定义 Graph 的低层路径

### Requirement: 保留显式资源范围和算法基线

重构 SHALL 保留 HZB 子资源依赖、时域重投影、Fixed 及 AdaptiveRange 的输入输出语义，保持 Heap 与 Set 同输入可验证。共享辅助不得隐式引入 CPU 等待或每帧全局分配。

#### Scenario: rf-compute-parity
- **WHEN** 对照改造前后相同固定轨迹、奇数尺寸、空深度、切镜与动态尺寸，执行既有 HZB、TAA、SDSM GPU 用例
- **THEN** 保留已有误差约定与零误剔要求，Fixed 不增加范围计算，记录实际 Pass、同步、分配和计时证据，缺少设备的路径显式标为未验证
#### Scenario: rf-dispatch-contract
- **WHEN** 用非整组尺寸及显式组数分别录制，另测重复结束、错误成员绑定和超限绑定
- **THEN** 线程总数仅换算一次，显式组数原样使用，非法输入保留首次诊断且不执行错误派发。合法路径保留逐 mip 依赖与可定位的 Pass 名
