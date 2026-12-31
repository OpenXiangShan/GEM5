---
name: gem5-nemu-ref
description: 在 OpenXiangShan/GEM5 中升级 NEMU REF、调整 DiffTest 配置、构建锁定版本或核对及同步 node 和 open 两个机房的 REF。适用于修改 util/nemu_ref/lock.json 或配置片段、补传缺失的 REF、排查 CI 找不到 manifest。普通模拟选库直接用 resolve.py。
---

# 升级和同步 NEMU REF

从目标 GEM5 checkout 的根目录操作。先读 [配方说明](../../../util/nemu_ref/README.md) 和当前 lock。
如果只需检查或补传，跳过升级。用户仅要求分析、修改配方或本地构建时，不写共享目录。

## 更新配方

1. 确认用户指定的 NEMU 版本或行为。升级源码时将目标 ref 解析为完整 commit，核对依赖并只更新需要变动的 pin。只改行为时沿用已有 pin。
2. 对照目标 NEMU 的 Kconfig 与 GEM5 的运行参数。公共行为改 common.config，单独差异改对应片段。检查各变体的最终配置、内存窗口、去重和寄存器布局。
3. 构建输入变化时，沿用现有命名习惯自动拟定新的 release 名并写进 lock。检查 git diff 和新片段是否已纳入 Git，仓库会忽略名称含 nemu 的新路径。
4. 在 node 上用 `bash util/nemu_ref/sync.sh --prepare` 构建。比较新旧展开的 .config，按 README 选择回归，在报告中区分通过和未跑的项目。

## 同步与核对

只读检查用 `bash util/nemu_ref/sync.sh --check`。它以当前 checkout 为准，不要求人工提供版本号或摘要。

用户明确要求发布或同步时，确认当前配方和源码可信，在 node 上执行
`bash util/nemu_ref/sync.sh --publish`。在依赖新库的 PR 开始检查前完成发布。
如当前环境无法连接 open06，给出同一 checkout、同一账号下可直接运行的命令。遇到主机密钥变更先核实身份，保留严格检查。

若 open 失败，在原账号和环境重跑同一命令。若同名内容冲突，停止并核对原包，勿覆盖历史版本。
报告 release、变体、两端校验结果和仍缺的验证。登录账号能读到相同文件，CI 账号权限和运行时兼容性还要看相应 runner 的结果。
