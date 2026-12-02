# R5a 任务

- [x] T80 CPU InstanceTable：稳定身份、SoA、逐帧槽差分与提交确认（render-world-instance-table）
- [x] T81 GPU 实例帧槽：局部上传、扩容、在途保护与失败重试（render-world-dirty-slot-partial-upload、render-world-multiframe-no-hazard）（工程验证完成，集中 DSH PASS：7bf7dba6）
- [x] T82 MeshPool / MaterialPool：共享几何和逐槽材质版本，失败保旧（工程验证完成，集中 DSH PASS：7bf7dba6）
- [x] T83 RenderWorld 组合与产品接线：Light/Environment 池、真实局部编辑及旧 StaticScene 资源清退（render-world-env-transactional-swap；工程验证完成，集中 DSH PASS：7bf7dba6）
- [x] T84 [人工] R5a 里程碑：局部编辑画面、上传量与资源边界验收

T84：用户确认验收无问题；独立评审范围 27857af..d30e852，最终树 7bf7dba6a9c9d49e33c8d32d25a411997c32f1ce。
