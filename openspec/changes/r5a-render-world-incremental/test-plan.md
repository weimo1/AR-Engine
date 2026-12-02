# R5a 验收

| 切片 | 用例/证据 | 完成条件 |
| --- | --- | --- |
| T80 | render-world-instance-table（CPU） | 双槽差分、相邻合并、160B 单条、删除压紧、快照后编辑、放弃/乱序/跨表确认、非法输入 |
| T81 | render-world-dirty-slot-partial-upload / render-world-multiframe-no-hazard（GPU） | 各槽旧读者完成再写、真实读回、扩容全量与失败补传、Heap/Set、零同步错误 |
| T82 | 按实现切片登记 | 共享几何/贴图不重传、材质新旧版本在途有效 |
| T83 | render-world-env-transactional-swap 与现有产品回归 | 候选失败保旧，展示室/视口/安装包/基准不退化，旧调用者清零后删除 |

T80 不运行或声称后续 GPU 用例通过。最终 CMake/Shader/依赖变化触发双配置干净门禁；常规增量按受影响用例验证。独立评审与用户里程碑分别记录，不用 CPU 快照测试冒充在途安全实测。

T81 两 GPU 用例覆盖两槽 320B 初次上传/160B 局部修改、未更新槽保旧值、增长至 4 行容量的全量补传、注入提交前拒绝时资源数量与活动句柄保留、同槽拒绝旧完成快照、数量独立同步与空表。均在真实 Heap/Set Device 上经 Copy 读回并断言零 Sync Validation 错误；不包含着色器绑定、真实驱动提交故障或性能量化。

T82：render-world-mesh-pool-reuse 验证资产版本去重、实际索引和顶点读回、容量拒绝、提交前失败的范围归还及租约跨池存活；render-world-material-slot-versions 验证共享修改/clone 独立覆盖、128B 局部写、双槽新旧值与纹理保活、同图颜色/数据角色格式、候选失败、扩容提交前失败及补传。测试包含两实际绑定后端与同步验证；不包含产品入口或跨队列族使用。


T83：render-world-env-transactional-swap 在 Heap/Set 两后端核对组合上传提交前失败保留旧槽、重试的 160B 实例与 128B 材质差分、慢槽旧值、冻结捕获、候选分支切回补传，以及环境替换失败保旧。产品 sample-skybox-and-pbr-parity 的共享材质编辑同时核对画面与 main/shadow/geometry/texture=0、material=128B；沿用编辑器、相机、截图、安装包和 benchmark 回归。取消后的上传完成由同槽等待后再次准备验证。全部通过后才记工程完成；独立评审仍按用户约定待集中执行。

T83 补修回归沿用 render-world-mesh-pool-reuse：从同一基础池建立两个兄弟候选，分别追加不同顶点，断言分配范围不同，后者上传后前者顶点逐字节不变；Heap/Set 均执行。旧分配器副本实现实际触发范围及内容断言失败，修复后增量复验。
