**XS-GEM5 Trace 工具与脚本指南**

本文档整理了当前项目中围绕 ChampSim trace / XiangShan trace-mode 相关的辅助脚本和推荐工作流，方便后续直接复用。

---

**常用流程（ChampSim / CBP2025 / TRACERTL）**

1) 单条 trace 计数（仅 ChampSim / CBP2025，可选）：`python3 util/trace/count_champsim_trace_insts.py --format cbp2025 --trace <trace_file>`（通过 `--format` 指定 `champsim` 或 `cbp2025`；该脚本不读取 `TRACE_FORMAT` 环境变量，也不支持 TRACERTL）。
2) 生成 workload 列表（默认 warmup=sample=50M）：`bash util/xs_scripts/gen_champsim_workloads.sh <trace_root> <out.lst>`（支持 champsim/cbp；TRACERTL 使用 `util/xs_scripts/trace/gen_tracertl_workloads.sh`）。
3) 批量并行跑 trace：`python3 -m util.xs_scripts.ci.run_batch --trace-format cbp2025 configs/example/kmhv3.py <workload.lst> <trace_root> <output_dir>`。
4) 查看运行状态与收集错误：`bash util/xs_scripts/check_parallel_runs.sh <output_dir> [--details]` 与 `bash util/xs_scripts/collect_parallel_errors.sh <output_dir> <out.tsv>`。
5) 回归与调试：微语料回归使用 `util/xs_scripts/trace/gen_micro_corpus.py` + `run_micro_corpus.sh`（合成 ChampSim trace）；定位 panic/PC mismatch 时，通过 `XS_DEBUG_FLAGS`/`XS_DEBUG_START`/`XS_DEBUG_END` 配合原运行的 warmup 与总指令数复现单条 trace；ChampSim / CBP2025 可进一步用 `util/trace/dump_champsim_trace.py` 检查对应指令窗口（该工具不支持 TRACERTL，TRACERTL 请直接查看单条 debug 日志）。
   - `TRACE_FORMAT` 仅作用于单条运行封装脚本（`run_trace_champsim.sh` 默认 `champsim`，CBP 时设为 `cbp2025`；`run_trace_tracertl.sh` 默认 `tracertl`，两者均原样转发）；批量运行通过 `--trace-format` 指定，离线计数/导出脚本仅支持 `champsim`/`cbp2025` 且须通过 `--format` 指定。

---

**0. 总体目标与关键概念**

- 批量跑 XiangShan trace（ChampSim / CBP2025 / TRACERTL 格式），支持：
  - warmup + sample（基于 `--warmup-insts-no-switch` + `--maxinsts`）。
  - 自动并行（`util/xs_scripts/ci/run_batch.py` / `runner.py`）、单个 workload 输出隔离。
- 发现并定位 trace-mode 中的异常与性能问题：
  - 使用 `check_parallel_runs.sh` 与 `collect_parallel_errors.sh` 快速收集状态和错误摘要。
  - 通过单条封装脚本，或直接调用 `build/RISCV/gem5.opt --debug-flags=... --debug-start=... --debug-end=... configs/example/kmhv3.py ...` 复现（gem5 自身调试参数须放在 `configs/example/kmhv3.py` 之前，trace 参数放在其后）。
  - 对 ChampSim / CBP2025 trace，可使用 `util/trace/dump_champsim_trace.py` 与 `util/trace/count_champsim_trace_insts.py` 检查原始记录（两者不支持 TRACERTL）。

---

## 1. 批量跑 trace（ChampSim / CBP2025）

### 1.1 单条 trace 封装：`util/xs_scripts/trace/run_trace_champsim.sh`（支持 champsim/cbp2025）

**作用**

- 封装一条 XiangShan trace 模式的 gem5 命令，支持 champsim/cbp2025，支持通过环境变量控制 maxinsts 和 warmup，无需手写长命令。

**环境变量**

- `XS_MAX_INSTS`
  - 解释：正式统计阶段指令数。
  - 映射：`--maxinsts=${XS_MAX_INSTS}`。
  - 默认：`1000000`。

- `TRACE_FORMAT`
  - 解释：trace 格式，`champsim` 或 `cbp2025`。
  - 映射：`--trace-format=${TRACE_FORMAT}`。
  - 默认：`champsim`。

- `XS_WARMUP_INSTS_NO_SWITCH`
  - 解释：warmup 指令数（不换 CPU、只 reset stats）。
  - 映射：`--warmup-insts-no-switch=${XS_WARMUP_INSTS_NO_SWITCH}`。
  - 默认：`0`（不加此参数）。

- `XS_DEBUG_FLAGS` / `XS_DEBUG_START` / `XS_DEBUG_END`
  - 为 debug 重跑设计，对应 `--debug-flags/--debug-start/--debug-end`（可选）。

**示例：单条 trace 手动跑 50M + 50M**

```bash
XS_WARMUP_INSTS_NO_SWITCH=50000000 \
XS_MAX_INSTS=50000000 \
TRACE_FORMAT=champsim \
bash util/xs_scripts/trace/run_trace_champsim.sh \
  /nfs/home/share/glr/champsim_traces/ipc1_public/ipc_client_002.champsimtrace.xz
```

CBP 示例（保持命令一致，仅切换 TRACE_FORMAT+trace 文件）：

```bash
XS_WARMUP_INSTS_NO_SWITCH=50000000 \
XS_MAX_INSTS=50000000 \
TRACE_FORMAT=cbp2025 \
bash util/xs_scripts/trace/run_trace_champsim.sh \
  /nfs/home/share/glr/cbp_traces/compress/compress_0_trace.gz
```

脚本最终会调用：

```bash
$gem5 --outdir=$PWD --stats-file=$PWD/stats.txt \
$gem5_home/configs/example/kmhv3.py \
  --enable-trace-mode \
  --trace-file=...ipc_client_002.champsimtrace.xz \
  --trace-format=champsim \
  --warmup-insts-no-switch=50000000 \
  --maxinsts=50000000 \
  --trace-enable-decoupled-bp
```

补充：`Options.py` 还提供 `--trace-checkpoint-interval`（默认 64）、`--trace-disable-bp-validation`、`--trace-mispredict-penalty`、`--trace-disable-wrongpath`、`--trace-wrongpath-use-traceinst` 等开关，默认地址映射为 `linear @ 0x80000000`（1 GiB，page-align）；（大多数暂未实现）。

---

### 1.2 批量运行 trace

从仓库根目录运行 `python3 -m util.xs_scripts.ci.run_batch configs/example/kmhv3.py workloads.lst TRACE_ROOT OUTPUT --trace-format cbp2025`。每行含 `name path skip fw dw sample`，运行参数为 `--warmup-insts-no-switch=fw+dw`、`--maxinsts=fw+dw+sample`。输出在 `OUTPUT/name/`。通过 `--jobs` 设置并发数。

### 1.3 生成 workload 列表：`util/xs_scripts/gen_champsim_workloads.sh`（champsim/cbp 均可）

**作用**

- 扫描一个目录下的所有压缩/未压缩 trace（`.xz/.gz/.champsimtrace`），生成 workload 列表，默认 warmup=50M、sample=50M。用于 champsim/cbp 均可。

**用法示例**

```bash
bash util/xs_scripts/gen_champsim_workloads.sh \
  /nfs/home/share/glr/champsim_traces/ipc1_public \
  ./ipc1_public_traces.lst
```

生成示例行：

```text
ipc_client_002.champsimtrace  ipc_client_002.champsimtrace  0 50000000 0 50000000
```

---

### 1.4 批跑示例（ipc1_public，全量 50M + 50M）

```bash
# 1) 生成列表
bash util/xs_scripts/gen_champsim_workloads.sh \
  /nfs/home/share/glr/champsim_traces/ipc1_public \
  ./ipc1_public_traces.lst

# 2) 配置并行度与结果目录
export xsgem5_para_jobs=32
export XSGEM5_WORK_ROOT=/nfs/home/goulingrui/expri_results/gem5_trace

# 3) 并行跑（trace 专用 run_batch.py）
python3 -m util.xs_scripts.ci.run_batch --trace-format champsim configs/example/kmhv3.py \
  ./ipc1_public_traces.lst \
  /nfs/home/share/glr/champsim_traces/ipc1_public \
  "$XSGEM5_WORK_ROOT/trace_ipc1_50M_50M"
```

所有输出将位于：

```text
/nfs/home/goulingrui/expri_results/gem5_trace/trace_ipc1_50M_50M/<workload_name>/
```

---

### 1.5 TRACERTL/NEMU 格式（`tracertl`）：`run_trace_tracertl.sh` + `gen_tracertl_workloads.sh`

**格式**：48 B/条小端记录，无文件头；zstd 压缩（magic `28 B5 2F FD` 探测，不看后缀）或裸文件。每条记录自带**真实 RV64 指令编码**（`instr` 字段），reader 通过 `--trace-format=tracertl`（别名 `nemu`）接入，编码直喂 decoder 以保留指令 mix、功能单元与延迟。

**单条运行（自动探测 warm-up/sample 边界）**

```bash
TRACE_FORMAT=tracertl \
XS_WARMUP_INSTS_NO_SWITCH=22511010 \
XS_MAX_INSTS=44001143 \
bash util/xs_scripts/trace/run_trace_tracertl.sh \
  /nfs/home/zhangzifei/external-trace/gwt-v2-nemu-format-simpoint-interval/arizona/128/_128_0.6_.trace.zstd
```

不设置 `XS_WARMUP_INSTS_NO_SWITCH`/`XS_MAX_INSTS` 时，脚本自动从同名 `<trace>.trace.log` 解析：

- `Warmup Interval from 20000000 to 22511010` → `--warmup-insts-no-switch=22511010`
- `Sampling Interval from 20000000 to 21490133` → `--maxinsts=22511010+21490133`

log 行的口径：`from X` 是该段的 **x86 源条目数**，`to Y` 才是**转换后（RISC-V）记录数**——只有 `to` 与 gem5 reader 的指令计数同口径（`W_to + S_to == "Total Transformed" == 48B 记录总数`），切勿用 `to − from` 做差。**不要**使用 log 里的 `Decompressed size` 字段（生成器按 56B/条记账，与实际 48B 布局不符）。

**批量：生成 workload 列表 + run_batch.py**

```bash
bash util/xs_scripts/trace/gen_tracertl_workloads.sh \
  /nfs/home/zhangzifei/external-trace/gwt-v2-nemu-format-simpoint-interval workloads.lst

python3 -m util.xs_scripts.ci.run_batch --trace-format tracertl configs/example/kmhv3.py workloads.lst \
  /nfs/home/zhangzifei/external-trace/gwt-v2-nemu-format-simpoint-interval tracertl_gwt_v2
```

**已知偏差清单（对照 RTL TraceRTL，结果解读时必须考虑）**

1. **访存地址不驱动执行**：与 ChampSim/CBP 相同，load/store 地址由 gem5 实际执行产生，trace 地址只用于 commit 阶段比对。cache 行为与 RTL（直接用 trace 地址）存在系统性差异——memory 相关结论需另行立项（LSQ 注入 trace 地址）。
2. **分支 imm=0**：TRACERTL transform 把所有分支/跳转立即数写 0，真实目标在 `target` 字段，由 IEW/decode 的 trace nextPC 覆盖驱动。若某些路径未覆盖会 PC 错乱（表现为 commit difftest panic，fail-fast）。
3. **同 PC 双编码**（约 15/49 区间）：`pc_discontinuity` 占位记录（NOP `0x33` + exception）与后续真实编码并存，可能给 commit difftest / BPU 训练带来噪声；reader 统计 `traceReader.stats.mixedEncodingPc`。
4. **`pc_pa`/`mem_pa` 不可用**：前者恒 0，后者为脏数据；reader 只消费 `va`。
5. **warm-up 语义差异**：RTL 侧 warm-up 跑 TraceDedup 快速热身，gem5 只能"跑满指令后 reset stats"，两者非严格等价。
6. **压缩流回滚成本**：zstd 无法随机 seek，超窗回滚 = 重解压；性能实验建议先 `zstd -d -k` 解压成裸文件（Raw 模式 fseek 回滚）。
7. **RVC 不支持**（v1）：本语料 100% 32 位编码；遇到 16 位编码会告警并回退 4 字节合成编码。
8. **地址映射窗口**：trace 真实 VA 跨度极大（code `0x5606…`、heap `0x733d…`、stack `0x7ffd…`），默认 1 GB linear 窗口存在别名压缩；如需精细对齐，扫描 `traceAddrSize`（1G/2G/4G）× `hash/linear`。

---

## 2. 监控与统计

### 2.1 批跑状态汇总：`util/xs_scripts/check_parallel_runs.sh`

**作用**

- 对某个 tag 目录统计：
  - 工作总数。
  - `COMPLETED / RUNNING / ABORTED / PENDING`。
  - `stats.txt` 是否存在。

**用法**

```bash
WORK_ROOT=/nfs/home/goulingrui/expri_results/gem5_trace/trace_ipc1_50M_50M

# 概览
bash util/xs_scripts/check_parallel_runs.sh "$WORK_ROOT"

# 详细
bash util/xs_scripts/check_parallel_runs.sh "$WORK_ROOT" --details
```

---

### 2.2 trace 指令总数统计：`util/trace/count_champsim_trace_insts.py`

**作用**

- 统计 trace 内记录条数（指令数），通过 `--format` 指定 `champsim`（默认）或 `cbp2025`（不读取 `TRACE_FORMAT` 环境变量，不支持 TRACERTL）。

**单个 trace**

```bash
python3 util/trace/count_champsim_trace_insts.py \
  --trace /nfs/home/share/glr/champsim_traces/ipc1_public/ipc_client_002.champsimtrace.xz \
  --format champsim

python3 util/trace/count_champsim_trace_insts.py \
  --format cbp2025 \
  --trace /nfs/home/share/glr/cbp_traces/compress/compress_0_trace.gz
```

输出：一个整数，例如 `100003840`。

---

### 2.3 trace 内容窗口查看：`util/trace/dump_champsim_trace.py`（仅 ChampSim / CBP2025）

**新增参数**

- `--start-index <N>`：从第 N 条记录开始输出（0-based，全局指令序号）。
- `--count <K>`：输出 K 条记录（窗口长度）。

**示例：查看 idx=83375045 附近 100 条指令**

```bash
start=$((83375045 - 99))
python3 util/trace/dump_champsim_trace.py \
  --trace /nfs/home/share/glr/champsim_traces/ipc1_public/ipc_client_002.champsimtrace.xz \
  --start-index "$start" \
  --count 100

# CBP 请额外指定格式
python3 util/trace/dump_champsim_trace.py \
  --format cbp2025 \
  --trace /nfs/home/share/glr/cbp_traces/compress/compress_0_trace.gz \
  --limit 10
```

---

## 3. 错误收集与单条 debug 复现

### 3.1 收集 ABORTED 任务错误原因：`util/xs_scripts/collect_parallel_errors.sh`

**作用**

- 针对某个批跑结果目录，收集所有 ABORTED workload 的错误摘要。

**用法**

```bash
WORK_ROOT=/nfs/home/goulingrui/expri_results/gem5_trace/trace_ipc1_50M_50M

bash util/xs_scripts/collect_parallel_errors.sh "$WORK_ROOT" \
  "$WORK_ROOT/errors_summary.tsv"
```

输出 TSV：

```text
workload_name\tabort_tick\treason_line
```

---

### 3.2 单条 debug 窗口复现

针对失败的 workload，使用 `run_trace_champsim.sh` / `run_trace_tracertl.sh`，或直接调用 `build/RISCV/gem5.opt --debug-flags=... --debug-start=... --debug-end=... configs/example/kmhv3.py ...`（注意 gem5 调试选项须位于配置脚本之前），并保持与原失败运行一致的 warmup 和总指令数上限（`run_trace_champsim.sh` 默认 `XS_WARMUP_INSTS_NO_SWITCH=0`、`XS_MAX_INSTS=1000000`，省略上限会在到达较晚的失败窗口前提前退出；例如 50M warmup + 50M sample 对应 `XS_MAX_INSTS=100000000`，也可用 `--maxinsts` 覆盖；TRACERTL 使用 `run_trace_tracertl.sh` 时默认自动读取同名 `.trace.log`，亦可传 `-w`/`-n` 覆盖）：

```bash
abort_tick=123456789000
trace=/path/to/trace.champsimtrace.xz

XS_WARMUP_INSTS_NO_SWITCH=50000000 \
XS_MAX_INSTS=100000000 \
XS_DEBUG_FLAGS="IEW,Fetch,Commit,CommitTrace,DecoupleBP,TraceReader,Decode" \
XS_DEBUG_START="$((abort_tick > 100000 ? abort_tick - 100000 : 0))" \
XS_DEBUG_END="$abort_tick" \
TRACE_FORMAT=champsim \
bash util/xs_scripts/trace/run_trace_champsim.sh "$trace"
```

对 ChampSim / CBP2025 trace，随后可配合 `python3 util/trace/dump_champsim_trace.py --trace "$trace" --format champsim --start-index "$start" --count "$count"` 核对对应指令窗口的原始记录（该工具不支持 TRACERTL，TRACERTL 排查请直接查看单条 debug 日志）。

---

## 4. 微语料回归测试（L4）：`gen_micro_corpus.py` + `run_micro_corpus.sh`

用于本地和 CI（`.github/workflows/gem5.yml`）快速验证 trace 模式核心路径（基于合成 ChampSim 记录，覆盖顺序执行、条件分支、寄存器依赖、访存、回滚与非分支控制流跳变等场景）：

```bash
python3 util/xs_scripts/trace/gen_micro_corpus.py --out-dir /tmp/trace_micro_corpus
bash util/xs_scripts/trace/run_micro_corpus.sh \
  ./build/RISCV/gem5.opt /tmp/trace_micro_corpus /tmp/trace_micro_corpus/out
```

---

## 5. 每周性能 CI

**运行方式**

`.github/workflows/gem5-ideal-btb-perf-weekly.yml` 每周运行 Google / CBP 两项全量 trace 测试，共用 `gem5-perf-template.yml`，默认配置为 `configs/example/kmhv3.py`。

输入清单在 `util/xs_scripts/ci/benchmarks.py` 中配置。`run_batch.py` 直接接收 gem5 配置脚本，并发数由 `xsgem5_para_jobs` 指定，未设置时为 63。

**输入与 warmup/sample**

| weekly 任务 | benchmark 类型 | trace 根目录 | trace 格式 |
| --- | --- | --- | --- |
| `trace_test_google` | `trace-google` | `/nfs/home/share/gem5_ci/gem5_trace/google_trace` | `tracertl` |
| `trace_test_cbp` | `trace-cbp` | `/nfs/home/share/gem5_ci/gem5_trace/cbp_traces` | `cbp2025` |

- Google：读取输入目录中的 `google_traces.lst`，共 49 个切片。warmup/sample 使用配套 `.trace.log` 中转换后的记录数（`to` 字段）。
- CBP：读取输入目录中的 `cbp_traces.lst`，共 105 条 trace。warmup=`fw + dw`，sample=`sample`。

两份 `.lst` 文件均为六列格式，`skip=0`，`--maxinsts` 为 warmup + sample。


**归档与结果检查**

归档根目录、运行目录命名和保留规则与 checkpoint 性能 CI 相同：

```text
/nfs/home/share/gem5_ci/performance_data/<benchmark_type>/
  <时间>_<提交短哈希>_<配置名>_run<run_number>/
    metadata.txt
    checkpoints.lst
    score.txt
    spec_all/<workload>/
      log.txt
      config.ini
      config.json
      stats.txt
      completed 或 abort
```

- `<benchmark_type>` 为 `trace-google` 或 `trace-cbp`，每类保留最近 200 次运行。
- 完整输出保留在 NFS。`score.txt` 写入 Actions Summary，并作为 artifact 上传，保留 30 天。
- 报告从最后一个完整 stats 段计算每条 trace 的 IPC 和提交阶段 branch MPKI。


**IPC/MPKI 汇总**

报告列出每条 trace 的结果和加权平均 IPC、branch MPKI。
- Google：先按 RV64 指令权重计算每个 workload 的平均值，再对各 workload 等权平均。运行 0.3c 或筛选部分切片时，重新归一化所选切片的权重。
- CBP：没有 SimPoint 权重，每条 trace 等权平均。

Google 的原始 SimPoint 权重写在 trace 文件名中，例如 `_128_0.6_.trace.zstd` 中的 `0.6`。RV64 权重表保存在 `/nfs/home/share/gem5_ci/gem5_trace/google_trace/google_trace_weights.json`，记录原始权重、采样段的源记录数和 RV64 记录数。每个 workload 的权重计算方式如下：

```text
RV64 权重 = 原权重 × (采样段 RV64 记录数 / 采样段源记录数)
归一化权重 = RV64 权重 / 该 workload 的 RV64 权重之和
```

换算权重时只使用 `.trace.log` 中的 Sampling Interval，不计 warmup。更换或重新转换 Google 语料后，运行以下独立脚本生成一次权重表：

```bash
python3 util/xs_scripts/trace/gen_google_trace_weights.py \
  /nfs/home/share/gem5_ci/gem5_trace/google_trace \
  /nfs/home/share/gem5_ci/gem5_trace/google_trace/google_trace_weights.json
```

**筛选与调度**

- `specific_benchmarks` 支持逗号分隔、不区分大小写的子串匹配，与 checkpoint CI 相同。
- `extra_args` 按 checkpoint CI 的方式处理，追加到 gem5 命令。
- `distributed_servers` 留空时本地并行；设置后由 `util/xs_scripts/ci/runner.py` 选择服务器、控制每机并发，无可用服务器时回退到本地运行。

## 6. 主线 trace smoke test

`.github/workflows/gem5-trace-0.3c.yml` 在每次 push 到 `xs-dev` 后运行 Google / CBP 子集，共用性能模板和归档流程。两套子集配置在 `util/xs_scripts/ci/benchmarks.py` 中注册：

| benchmark 类型 | 覆盖方式 | 清单 | 数量 |
| --- | --- | --- | ---: |
| `trace-google-0.3c` | 每个 workload 按 SimPoint 权重选取，覆盖至少 30% | `google_traces_0.3c.lst` | 13/49 |
| `trace-cbp-0.3c` | 每个类别按指令量分布抽取约 30% | `cbp_traces_0.3c.lst` | 35/105 |


---

如果在未来继续扩展 trace 调试工具，推荐同步更新本文件，以保持工具链文档和实现一致。
