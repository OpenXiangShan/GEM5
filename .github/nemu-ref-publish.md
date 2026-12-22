# 发布 NEMU REF 到两个机房

**日常发布只填一个参数 `recipe_sha`，用包含新配方的 GEM5 提交的完整 SHA。**
大机房（`node`）编译一次，小机房（`open`）下载同一份产物。两个任务都通过后，两个机房的 CI 就能按各自检出的 `lock.json` 选库。

## 发布新版本

只有升级 NEMU、更新依赖或调整构建配置时才需要发布。每周跑分沿用已锁定的版本。请在依赖新版 REF 的 PR 开始跑检查前发布，避免 Quick Check 找不到库。

1. 修改 [util/nemu_ref](../util/nemu_ref/) 下的配方，在 [lock.json](../util/nemu_ref/lock.json) 里换一个新的 `release` 名称。把提交推到本仓库的分支，确认配方已经过审查。
2. 在该分支运行 `git rev-parse HEAD`，复制 **GEM5 的 40 位提交 SHA**。NEMU 的提交由 `lock.json` 指定。
3. 打开 **Actions → Publish NEMU REF → Run workflow**，选择 `xs-dev` 运行发布流程。把刚才的 SHA 填入 `recipe_sha`，留空 `reuse_sha256`。
4. 等待 `node` 和 `open` 都通过。在升级 PR 中记录 `recipe_sha` 和运行摘要里的 **Bundle SHA256**，方便日后补传。如果之前已有检查因缺库失败，重新运行这些检查。

## 小机房同步失败怎么办？

假设大机房已经发布成功，小机房下载失败。大机房的文件会保留，两边可以分别重试。

| 情况 | 操作 |
| --- | --- |
| 原运行的 artifact 仍可用（保留 7 天） | 在原运行中重跑失败的 `open` 任务 |
| artifact 已过期，或需要重新发起同步 | 选择 `xs-dev`，填写原来的 `recipe_sha`，在 `reuse_sha256` 填入原来的 **Bundle SHA256**。流程会核对并复用大机房的文件，跳过编译 |
| 同名版本的文件内容有差异 | 停止发布，核对原始提交和两边的文件。不要覆盖已有版本，也不要用有疑问的副本生成摘要 |

对于以前手工发布的版本，可在**独立核验过的完整版本目录**中计算摘要。目录需包含 `recipe/` 和全部变体。这里计算的是文件清单的摘要，压缩包自身的 SHA256 不能用于补传。

```bash
cd /path/to/trusted/release
find . -type f -printf '%P\n' | LC_ALL=C sort | xargs -d '\n' sha256sum | sha256sum
```

## 两个机房如何保证拿到相同的库？

[发布流程](workflows/publish-nemu-ref.yml)在 `node` 上按 lock 拉取 NEMU 和依赖，调用配方中的 `build.py` 构建全部变体。它把共享库、实际配置、生成的头文件、manifest 和配方打成一份包，通过 Actions artifact 传给 `open`。

两边都用[同一个安装脚本](scripts/publish_nemu_ref.py)核对整包摘要，在临时副本上加载库检查寄存器 ABI，再用配方中的 `resolve.py` 逐个验证变体。新版本先写到共享目录下的临时目录，校验通过后再原子改名。同名版本内容一致时只校验。两个机房各自保留历史版本，供旧提交回测。

## 管理员首次启用

- 将工作流合入默认分支。创建受保护的 `nemu-ref-publish` 环境，限制仅 `xs-dev` 可部署，配置可信审批人。审批时核对 `recipe_sha` 对应的构建和选库脚本、NEMU 及依赖版本，因为自托管 runner 会执行该提交中的代码。
- 在两边预建 `/nfs/home/share/gem5_ci/ref/releases`，确认 CI 能读取，文件系统只允许可信发布者写入。审批规则无法限制其他任务直接写共享目录。
- 两边的 Linux runner 都需要 Python 3、GNU coreutils、Actions artifact 访问权限和兼容的运行库。大机房还需能用 Git 拉取锁定的仓库，并安装 GCC/G++、make、flex、bison、ccache 和 zlib/zstd 开发包。新增依赖仓库时，在发布脚本的 `DEPS` 登记地址，版本仍由 lock 管理。
- 在 GEM5 根目录运行 `python3 .github/scripts/test_publish_nemu_ref.py` 做离线检查。确认上述条件后，在受保护环境中设置 `NEMU_REF_PUBLISH_ENABLED=true` 启用发布。
