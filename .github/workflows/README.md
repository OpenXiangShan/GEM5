# GEM5 分层CI架构 (Tiered CI)

解决当前CI在PR阶段运行过久、拖慢开发效率的问题。

---

## 📊 核心改进

| 阶段 | 之前 | 现在 | 改进 |
|-----|------|------|------|
| PR快速反馈 | 2-4小时 | **5-10分钟** | ⚡ 95%+ |
| 按需性能测试 | 每个PR强制 | 需要时触发 | 🎯 按需 |
| 完整测试 | 每个PR重复 | 只在合入后 | ✅ DRY |

---

## 层次一：PR快速检查 (Tier 1) ⚡

**文件**: `.github/workflows/pr-quick-check.yml`

**目标**: 5-10分钟内给出快速反馈

**触发**: 每次 push 到 PR 分支

**内容**:
- ✅ 使用 GCC 编译 GEM5 opt 版本
- ✅ 独立 job 使用 Clang 编译 GEM5 fast 版本，检查关闭断言和 tracing 后的编译错误
- ✅ 单元测试 (Unit Tests)
- ✅ 符合条件的 PR 运行常规 SPEC06 切片并报告 IPC

**说明**:
- 合入 `xs-dev` 后，Quick Check 会运行常规 SPEC06 切片并归档基线，供后续 PR 比较 IPC
- 使用本地 DRAMSim3 缓存，避免网络IO

---

## macOS 编译与 Linux 演示检查

**文件**: `.github/workflows/macos-smoke.yml`

参考上游的独立 macOS 编译 job，仅手动触发运行一个
`macos-26` ARM64 job：安装 Homebrew 依赖 → 构建 DRAMSim3 和 `gem5.opt` →
关闭 Difftest 启动 `linux.bin`。检查 `Hello, XiangShan!`、正常 `m5_exit`
和非空统计文件，最后在 Actions 日志里展示启动输出。镜像只下载固定版本的
`linux.bin`，无需克隆整个 ready-to-run 仓库。

它不依赖 NFS、NEMU reference 或外部 restorer，不替代现有 Linux 回归。
只构建 RISCV/opt，不增加编译矩阵或每日缓存任务；同一分支再次手动运行会取消旧检查。
日常使用本地增量编译，峰会或发布前可在 Actions 页面手动运行干净环境检查。
该 workflow 不在 PR 或合入后自动运行，也不作为合入门槛。现有 Linux job 使用
self-hosted runner，并没有分别验证 Ubuntu 20.04/22.04/24.04；README 中的
安装方法不等同于逐版本的 CI 承诺。

---

## 层次 1.5：按需性能测试 (Tier 1.5) 🎯

**文件**:
- `.github/workflows/gem5-pr-perf.yml`
- `.github/workflows/gem5-pr-perf-report.yml`
- `.github/workflows/on-demand-spec-rvv.yml`

**目标**: 在合入前，按需检查有性能风险的 PR

**触发**: 在 PR 上添加对应标签

### 支持的标签

- `perf`: 触发 `idealkmhv3.py` + `spec06-rva23-novec-gcc16-0.3c`
- `perf-align`: 触发 `kmhv3.py` + `spec06-rva23-novec-gcc16-0.3c`
- `perf-smt`: 触发 `smt_idealkmhv3.py` + `gcc12-spec06-smt-0.3c`
- `h-pref-align`: 触发 `kmhv3.py` + `spec06-gcc16-rv64gcb-h-0.3c`
- `rvv`: 触发 `idealkmhv3.py` + `spec06int-rvv-0.8c`

### 权限控制

仅以下角色可触发：OWNER / MEMBER / COLLABORATOR

### 当前实现

- `gem5-pr-perf.yml` 在添加 `perf`、`perf-align`、`perf-smt` 或 `h-pref-align` 标签时测试 PR 当时的 head SHA 并发布对比报告
- `rvv` 标签仍由独立的 RVV on-demand workflow 触发
- Label 触发只允许同仓库 PR；外部 fork PR 需要先由维护者同步到受信任分支，再通过 label 或 `manual-perf.yml` 触发
- 需要手动选择配置、benchmark 或 branch/SHA 时，请使用 `manual-perf.yml`
- 手动性能和 solver workflow 使用 GCC16 RVA23 no-vector 切片，不再暴露旧的 GCC15 SPEC06 选项
- `idealkmhv3.py` 默认关闭动态预取；`smt_idealkmhv3.py` 保持当前默认行为
- 需要手动切换动态预取时，请在 `manual-perf.yml` 的 `extra_args` 中直接写 `--enable-dynamic-pf=True|False`

### 性能分析开关

在 Actions → Manual Performance Test → Run workflow 中可独立勾选以下三项，默认均不勾选。

| 复选框 | 传给 gem5 的参数 | 适用范围 |
| --- | --- | --- |
| Enable DIP dispatch profiling | `--enable-dip` | 单线程 Classic |
| Enable TEA timing attribution | `--enable-tea` | Classic，支持 SMT |
| Enable BPU profiler | `--enable-bpu-profiler` | 详细 BPU CSV 和阶段历史 |

运行脚本会跳过当前配置不支持的勾选项，并在 Actions 日志中给出警告。
`extra_args` 中直接填写的参数会保留，勾选同一项不会重复追加。可在结果目录的
`metadata.txt` 中查看最终参数。测试旧分支时，未勾选项沿用该分支的默认值。

### Dynamic Prefetch Toggle

`manual-perf.yml` 不再提供独立的动态预取输入。相关行为由 `extra_args` 显式控制：

| 开关值 | 语义 |
| --- | --- |
| `False` | 显式关闭动态预取控制 |
| `True` | 显式启用动态预取控制，窗口为 8000 cycles，并打开 L1D/L2/L2Wrapper PFBad 表 |

如果 `extra_args` 没有显式传 `--enable-dynamic-pf`，`idealkmhv3.py` 会默认保持关闭。SMT 配置保持现有默认行为不变。

### LLDP 与 kmhv3 预取器组合

`manual-perf.yml` 的 `configuration` 选择 `kmhv3.py` 后，将下面整行分别填入
`Extra gem5 args appended to config runs`。`-P` 参数不包含空格，因此可直接被
workflow 的并行 runner 传递。

1. 仅打开 L1 stream/stride，关闭其他 L1/L2/L3 预取器：

```text
--l1d-hwp-type=XSCompositePrefetcher --l2-hwp-type=PrefetcherForwarder --l2-wrapper-hwp-type=PrefetcherForwarder --l3-hwp-type=PrefetcherForwarder -P system.cpu.dcache.prefetcher.enable_activepage=False -P system.cpu.dcache.prefetcher.enable_pht=False -P system.cpu.dcache.prefetcher.enable_berti=False -P system.cpu.dcache.prefetcher.enable_bop=False -P system.cpu.dcache.prefetcher.enable_temporal=False -P system.cpu.dcache.prefetcher.enable_sstride=True -P system.cpu.dcache.prefetcher.enable_xsstream=True -P system.cpu.dcache.prefetcher.enable_spp=False -P system.cpu.dcache.prefetcher.enable_cplx=False -P system.cpu.dcache.prefetcher.enable_opt=False
```

2. 仅打开 L1 stream/stride + LLDP，关闭其他 L2 预取器：

```text
--l1d-hwp-type=XSCompositePrefetcher --l1d-enable-lldp --l2-hwp-type=PrefetcherForwarder --l2-wrapper-hwp-type=LLDPrefetcher --l3-hwp-type=PrefetcherForwarder -P system.cpu.dcache.prefetcher.enable_activepage=False -P system.cpu.dcache.prefetcher.enable_pht=False -P system.cpu.dcache.prefetcher.enable_berti=False -P system.cpu.dcache.prefetcher.enable_bop=False -P system.cpu.dcache.prefetcher.enable_temporal=False -P system.cpu.dcache.prefetcher.enable_sstride=True -P system.cpu.dcache.prefetcher.enable_xsstream=True -P system.cpu.dcache.prefetcher.enable_spp=False -P system.cpu.dcache.prefetcher.enable_cplx=False -P system.cpu.dcache.prefetcher.enable_opt=False
```

需要单独 L2 LLDP 时保留这组 L1 参数，把 `--l2-wrapper-hwp-type=LLDPrefetcher`
作为独立 L2 LLDP；需要保留 kmhv3 L2 composite 并叠加 LLDP 时改回
`--l2-wrapper-hwp-type=L2CompositeWithWorkerPrefetcher --l2-enable-lldp`。

3. 保留 kmhv3 的 L1/L2 预取配置，额外打开 L1 LLDP：

```text
--l1d-enable-lldp
```

如果同时要在 kmhv3 的 L2 composite 中打开 LLDP，使用：

```text
--l1d-enable-lldp --l2-enable-lldp
```

如果需要保留 L2 composite 并同时打开 L2 LLDP，将 `--l2-wrapper-hwp-type=LLDPrefetcher`
换成 `--l2-enable-lldp`；这会启用 L2 composite 内嵌的 LLDP 子组件。使用
`--l1d-hwp-type=MultiPrefetcher --l1d-enable-lldp` 可启用 Multi 中的 LLDP 与其他
子预取器，Multi 会把 CPU 的 `dependenceTrain`、TLB 和 PFQ ready 回调传给 LLDP 子组件。

### 性能结果

给目标分支为 `xs-dev` 的同仓库 PR 添加 **`perf`**、**`perf-align`**、**`perf-smt`** 或 **`h-pref-align`**，
分别使用 Ideal、Align、SMT 或 H Align 配置，对比 PR head 与分叉点（打标签时 PR 和 `xs-dev` 的最近共同祖先）
的 SPEC06 0.3c 分数。H 只使用 `gem5-h-spec06-0.3c.yml` 的主线基线，按文件内容核对不同 runner 上的 DRAMSim3 配置。
若分叉点没有成功的对应主线 CI，或无法获取基线数据，
则沿第一父提交向前最多查找 10 个提交。报告会标明回退所用的提交，仍找不到时提示基线缺失并跳过对比。
提交更新后需重新加标签才能重跑。

`gem5-perf-template.yml` 通过 `export_perf_metrics` 导出 checkpoint 指标和评分 CSV 中的分数。
双方都有 `checkpoint_metrics.json` 时，报告使用 JSON 对比分数、IPC 和计数器，并提供 DeepSeek 分析。
如果任一方缺少 JSON，则从双方的 `score.txt` 对比同一 SPEC 套件中同名子项的分数。
子项集合一致时一并比较汇总分数。此时不核对切片和权重，也不进行 checkpoint 或 AI 分析。

原有评论机器人 `actions_gem5.py` 继续独立运行。

- 📊 与主分支性能对比
- 📊 与PR上一个commit对比
- 📊 详细的性能指标表格

### 优势

- 只在需要时运行，节省资源
- 支持多种 benchmark 类型
- 切片路径只在 `util/xs_scripts/ci/benchmarks.py` 维护，性能模板和 solver 共用

---

## 层次二：主线完整测试 (Tier 2) 🛡️

**目标**: 确保 `xs-dev` 分支永远健康、可发布

**触发**:
- PR 合入 `xs-dev` 分支后自动运行
- 在目标分支为 `xs-dev` 的同仓库 PR 上添加 `regression` 标签，合入前按 PR head commit 运行

### 包含的测试 Workflows

#### 1. `gem5.yml` - 功能回归测试
5 个并行 jobs（遵循 DRY 原则，排除已在 Tier 1 运行的测试）

维护者可以在 PR 上添加 `regression` 标签，提前运行与合入后相同的完整功能回归。为避免 `pull_request_target` 执行外部代码，该入口仅接受目标分支为 `xs-dev` 的同仓库 PR。

**已移除**（避免重复）:
- ~~`unit_tests`~~ → 在 `pr-quick-check.yml`
- ~~legacy GC/GCB checkpoint suite~~ → 覆盖陈旧且失败定位成本高
- ~~standalone RV64GCBV checkpoint smoke~~ → 已有 vector micro-tests 和 RVV checkpoint 性能回归
- ~~L2TLB checkpoint regression~~ → 长期未发现测试本体失败

#### 2. `gem5-ideal-btb-perf.yml` - Ideal BTB 性能测试
默认跑 `spec06-rva23-novec-gcc16-0.3c`，在 `xs-dev`、`*-perf` 分支和 PR `perf` 标签上自动触发并比较结果

#### 3. `gem5-align-btb-0.3c.yml` - Align 性能测试
默认跑 `spec06-rva23-novec-gcc16-0.3c`，在 `xs-dev`、`*-align` 分支和 PR `perf-align` 标签上自动触发并比较结果

#### 4. `gem5-smt-spec06-0.3c.yml` - SMT SPEC06 性能测试
默认跑 `gcc12-spec06-smt-0.3c`，在 `xs-dev` 和 PR `perf-smt` 标签上自动触发并比较结果

#### 5. `gem5-h-spec06-0.3c.yml` - H SPEC06 性能测试
使用 `kmhv3.py` 跑 `spec06-gcc16-rv64gcb-h-0.3c` 并自动算分。支持手动触发，`xs-dev` push 时额外导出 checkpoint 指标，供 `h-pref-align` 标签触发的 PR 报告使用。

#### 6. 其他测试
- `gem5-vector.yml` - RVV 扩展测试
- `gem5-ideal-btb-perf-weekly.yml` - 定时任务（每周四），全部 13 个性能任务使用默认共享池，包括 GCC16/XSCC SPEC06、SPEC17 和 SPEC26 的 align 与 ideal 回归、SPEC06/SPEC17 SMT 回归、GCC12 动态预取回归，以及 Google/CBP trace 回归。每个任务沿用模板的每节点 32 个并发。

Weekly 的单线程 SPEC 任务默认开启 DIP、TEA 和 BPU profiler，SMT SPEC 任务仅开启 TEA 和 BPU profiler。手动重跑 Weekly 时也使用这些设置。Trace 和 RVWMO 任务保持原配置。

共享执行器每次向远端派发前要求 `MemAvailable > max(总内存 × 10%, 64 GiB)`。
内存不足或探测失败时跳过该机，至少 60 秒后重试；任务保留在队列中，不因内存拒绝而回退本机。
该检查也覆盖分布式 Solver；纯本机执行和原有 CPU 筛选失败后的本机回退保持原样。

---

## 🔑 配套策略

### 1. "主线红了" 怎么办：立即回滚 (Revert)

**原则**: 不允许主线 (`xs-dev`) 保持红色状态

**动作**:
```bash
git revert <merge-commit-sha> -m 1
git push origin xs-dev
```
或者直接在github 网页端，找到已经被关闭的PR, 在最下方有revert 按钮，来直接revert 这个PR.

**后续**: 原 PR 作者修复 Bug 后，重新提交新的 PR

### 2. 合并策略：必须支持回滚

**推荐**: ✅ "Create a merge commit"
- 保留 PR 完整提交历史
- 回滚简单

**禁用**: ❌ "Rebase and Merge"
- 难以回滚
- 回滚操作危险

---

## 📖 使用指南

### PR 作者

```bash
# 场景1: 小改动（文档/注释）
# 只需要通过 Tier 1 快速检查即可

# 场景2: 性能相关改动
# 在 PR 上添加 perf 标签，运行 Ideal BTB 性能测试（idealkmhv3.py / spec06-rva23-novec-gcc16-0.3c）
# 在 PR 上添加 perf-align 标签，运行 Align BTB 性能测试（kmhv3.py / spec06-rva23-novec-gcc16-0.3c）
# 在 PR 上添加 h-pref-align 标签，运行 H 性能测试（kmhv3.py / spec06-gcc16-rv64gcb-h-0.3c）

# 或者把当前分支改名为*-perf, 每次 push 会自动运行 spec06-rva23-novec-gcc16-0.3c。
# 如果是对齐 RTL 的轻量评估，可使用 *-align, 每次 push 会自动运行 spec06-rva23-novec-gcc16-0.3c。
```

### 维护者

1. 检查 Tier 1 快速检查结果
2. 对于性能敏感的 PR，按配置添加 `perf`、`perf-align`、`perf-smt` 或 `h-pref-align` 标签
3. 对于可能影响 gem5 功能回归的 PR，添加 `regression` 标签
4. 审查代码和性能影响
5. 合入后监控 Tier 2 测试
6. 如发现失败，立即回滚

---

## 🤖 性能评论机器人

**位置**: `https://github.com/OpenXiangShan/env-scripts/blob/main/github/actions_gem5.py`

**运行**:
```bash
python actions_gem5.py --token <github-token> --always-on

# 可以联系yanyue 来重新触发机器人
```

**兼容性**: 完全兼容新的分层 CI

---

## 🎯 设计原则

- **DRY**: 测试不重复，配置单一来源
- **KISS**: 简化 workflow，最小化复杂度
- **Fail Fast**: PR 阶段快速发现问题
- **Separation of Concerns**: 快速检查 vs 完整验证

---

## 📚 相关文件

- `.github/workflows/pr-quick-check.yml` - Tier 1
- `.github/workflows/gem5-perf-template.yml` - 性能测试模板
- `.github/workflows/gem5.yml` - `xs-dev` 合入后或 `regression` 标签触发的完整功能回归
- `.github/workflows/gem5-ideal-btb-perf.yml` - `xs-dev` / `*-perf` / `perf` 标签默认性能测试
- `.github/workflows/gem5-align-btb-0.3c.yml` - `xs-dev` / `*-align` / `perf-align` 标签默认对齐性能测试
- `.github/workflows/gem5-smt-spec06-0.3c.yml` - `xs-dev` / `perf-smt` 标签默认 SMT 性能测试
- `.github/workflows/gem5-h-spec06-0.3c.yml` - `xs-dev` 的 H 性能基线和手动测试
- `.github/workflows/gem5-pr-perf-report.yml` - 可复用的性能 PR 分数和 checkpoint 计数器对比
- `.github/workflows/gem5-pr-perf.yml` - 通过 `perf`、`perf-align`、`perf-smt`、`h-pref-align` 标签触发 PR 性能测试和报告
- `.github/workflows/on-demand-spec-rvv.yml` - `rvv` 标签 RVV 性能测试
- `env-scripts/github/actions_gem5.py` - 性能评论机器人

---

## 💡 常见问题

**Q: 哪些 PR 会自动收到 SPEC IPC 对比？**
A: 目标为 `xs-dev` 的同仓库 PR 改动模型源码、KMHv3 配置或相关 CI 文件时，Quick Check 会在 PR 评论中报告 SPEC06 IPC。

CI 将 PR 的测试合并提交与主线基线对比，展示几何平均 IPC 的变化和各子项的变化率柱状图（红色虚线标出 ±1%，明细默认折叠）。缺少基线时，可沿主线跳过连续的 `[skip ci]` 提交继续查找。仍找不到时，评论只报告本次 IPC，并注明缺少基线。

选片、运行切片或生成报告失败时，`Quick Build & Unit Tests` 标红，评论附 Actions 日志链接。

主线每次成功发布 SPEC 基线后，会按目录修改时间保留当前仓库最近的 200 份基线。其余 SHA 目录只有在超过 24 小时后才会被清理。

**Q: 如何触发性能测试？**
A: 在 PR 上按配置添加 `perf`、`perf-align`、`perf-smt` 或 `h-pref-align` 标签。需要自定义配置时使用 `manual-perf.yml`。

**Q: 如何在合入前运行完整的 gem5 功能回归？**
A: 在目标分支为 `xs-dev` 的同仓库 PR 上添加 `regression` 标签。workflow 会按标签创建时的 PR head commit 运行，外部 fork PR 不会触发。

**Q: 为什么外部 fork PR 加标签不会触发性能测试？**
A: 性能测试会 checkout 并执行 PR 代码。为了避免 `pull_request_target` 执行外部 fork 代码，label 触发仅允许同仓库 PR。

**Q: 新增 benchmark 类型需要修改哪些文件？**
A: 在 `util/xs_scripts/ci/benchmarks.py` 增加配置，并在需要暴露它的手动 workflow
静态 `choice` 中增加类型名。只修改已有切片路径时只需改共享配置文件。

**Q: 如何跑动态预取性能测试？**
A: 使用 `manual-perf.yml`，在 `extra_args` 里直接传 `--enable-dynamic-pf=True`。base 对比请显式传 `--enable-dynamic-pf=False`。`idealkmhv3.py` 默认关闭动态预取，SMT 配置保持当前默认行为不变。

---

## 🎉 总结

分层 CI 架构核心价值：

1. **开发效率提升 95%+**：PR 反馈从 2-4 小时降至 5-10 分钟
2. **资源优化**：性能测试按需运行
3. **灵活性**：支持多种 benchmark 类型
4. **主线稳定**：Post-Merge 完整测试确保质量
5. **易于维护**：集中管理配置，遵循 DRY 和 KISS 原则
6. **易于回滚**：保留 merge commit，回滚简单安全
