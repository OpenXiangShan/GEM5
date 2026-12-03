# L1 / L2 预取请求缓冲、翻译与发送改造计划

**方案待评审。** 目标是对齐香山 RTL 中会改变预取请求数的行为，包括请求占用哪张表、何时争用 TLB 或发送端口、满时丢哪一条，以及最终有多少请求进入 cache。`usePFBuffer=true`（Python 参数 `use_pf_buffer`）启用本文路径，关闭时沿用 GEM5 的通用队列。以端口每拍的接收数、表项占用和覆盖时机表示资源竞争，预测器内部各流水级的延迟可合并。本次对齐对象为 L1 的 `XSCompositePrefetcher` 和挂在分片 L2 wrapper 上的 `L2CompositeWithWorkerPrefetcher`。

## 1. 改完以后，一条请求怎么走

**源内缓冲负责把候选变成可发送的物理地址请求。** 候选需要翻译时，在产生它的源内占一项。TLB 完成后把结果写回这一项。有可靠物理地址的候选可以直接就绪。父级继续接收 `notify()`、分发训练和仲裁共享端口。对齐路径上的父级 `pfqMissingTranslation` 和 `pfq` 均保持为空。

```text
L1 源端
    Stream / Stride → 共享区域过滤器，按目标分三张表
    SMS/PHT         → 自己的区域过滤器
各源带 PA 的就绪请求 → 按目标分别仲裁
    去 L1 → DCache 预取入口
    去 L2 → L2 Receiver，每拍最多一条 hint
    去 L3 → L3 hint 接口，每拍最多一条

L2 源端
    Receiver（已有 PA）、VBOP、PBOP、CDP 各自展示一个就绪请求
    → wrapper 按 getSliceId(PA) 分组，每片选一个赢家
    → 本片 PFQ → 本片待发槽 → slice 请求入口 → RequestBuffer / MainPipe
```

改造前，`GetPFRequestsFromBuffer()` 先从源中弹出候选，父级 `Queued::PFSendEventWrapper()` 再调 `insert()`，按是否已有 PA 写入两个父级队列。分片 L2 wrapper 要到从共享 `pfq` 取包后才知道目标片。改造后，**查看候选、接受候选是两个动作**。未赢得目的端口的请求继续占本源的容量，赢得片入口的请求才归该片管理。L2 直接复用配置中已有的 slice，只增加主流水线入口前的分片 PFQ。每片的 `forwarder.prefetch_queue` 位于 MainPipe 之后，继续承担向 inner cache 转交预取的工作。[通用队列](../../src/mem/cache/prefetch/queued.cc) · [分片 wrapper](../../src/mem/cache/xs_l2/L2CacheWrapper.cc) · [Forwarder](../../src/mem/cache/prefetch/forwarder.cc)

## 2. 把缓冲从 Queued 拆出来

建议在 `src/mem/cache/prefetch/pf_request_buffer.hh/.cc` 放一个轻量的源接口（下称 `PFRequestSource`）和默认的逐块实现 `PFRequestBuffer`，复用现有 `prefetch_filter.hh/.cc` 实现区域版本。`PFRequestSource` 只约定操作，自身不分配表项。`PFRequestBuffer` 和 `PrefetchFilter` 共同使用请求构造、TLB 回调和组包代码，各自实现下面的表项操作。

**重写发生在缓冲组件这一层。** 两个复合预取器继续使用已有的子预取器实例。Stream、Stride 的生成算法向过滤器提交区域地址和块掩码，SMS/PHT 仍可在 L1 复合类中生成候选。这样一个区域从等待翻译到最后一个块发送，只占过滤器里的一项。

| 操作（建议命名） | 由谁调用 | 默认逐块实现 | 区域过滤器的实现 |
| --- | --- | --- | --- |
| `tryInsert(...)` / `insertRegion(...)` | 产生候选的源 | 按该源的去重、容量和替换规则分配块项，记录已知 PA 或待翻译 VA | 按区域查找，命中合并位图，未命中分配区域项。保存区域 VA、可选区域 PA、块掩码和来源 |
| `hasPendingTranslation()` / `issueTranslation()` | 对应逻辑 TLB 端口的仲裁事件 | 查询是否有待翻译块。获准后选择一个块项、标为翻译中并调用公共翻译实现 | 查询是否有待翻译区域。获准后选择一个区域项发起翻译，其间可合并新块 |
| `completeTranslation(handle, result)` | 该源交给 MMU 的回调 | 将 PA 写回原项，或按最终异常释放。CDP 可回写本源等待同页翻译的多个块 | 写回区域 PA，唤醒有待发位的目标。一次成功翻译使该区域内多个块具备发送条件 |
| `peekReadyPrefetch(dest, now)` / `takeReadyPrefetch(handle)` | L1 的目的端口仲裁器或 L2 wrapper 经复合类调用 | 查看返回 PA、来源和句柄。接受时转移请求所有权并释放块项 | 查看返回一个目标块并带上区域槽号和位号。接受时只标记这个块已发，保留区域供后续合并和去重 |

`peek` 可重复调用。轮转指针、发出计数、块的触发信息和已发位都在提交时更新。现有 `PrefetchFilter::GetPFAddrL1/2/3()` 在查到候选时就清除触发信息并置已发位，要把这两个动作拆开。有输出寄存槽的路径，槽内已保留的块也要排除在下一次选择之外。块表在本源所有就绪项中选择，队头在等翻译时，其他就绪项仍能参加仲裁。

`Queued::AddrPriority` 目前是嵌套类型，可将其实际定义 `PrefetchCmd` 移到轻量公用头文件并保留旧别名，消除过滤器为一个候选类型而包含整个 `queued.hh` 的依赖。[现有缓冲成员和候选类型](../../src/mem/cache/prefetch/queued.hh) · [区域表结构](../../src/mem/cache/prefetch/prefetch_filter.hh) · [取块时的副作用](../../src/mem/cache/prefetch/prefetch_filter.cc)

## 3. 翻译由谁发起，结果回到哪里

1. **分配。** 源在自己的条目里记录目标 VA、可选 PA、地址上下文和安全域、触发 PC、请求标志、requestor、预取来源、深度和目的层级。区域保存翻译用的基址，块保留各自的偏移。已有 PA 且通过本源检查的条目可直接就绪。需要翻译却缺少 VA、上下文或可用 TLB 的候选在源端丢弃并记录原因。待翻译、翻译中、就绪三种状态合计占用同一份容量。
2. **授权和发送。** 复合类将已注册的 `cpu.mmu.dtb` 和翻译模式传给源使用。端口仲裁选中一个候选后，由该源的公共实现取得对应 `ThreadContext`、构建 `RequestPtr` 和 `BaseMMU::Translation` 回调。**先标记翻译中，再调用** `tlb->translateTiming(req, tc, completion, BaseMMU::Read)`。普通 `kmhv3.py` checkpoint 使用这条路径，显式配置 functional MMU 时沿用对应的翻译调用。
3. **完成。** TLB 命中等立即完成的情况可在 `translateTiming()` 返回前调用 `finish()`。延迟完成时，`markDelayed()` 后原项继续占位，后续由 TLB 或 page walker 调用同一个 `finish()`。公共回调只负责把结果交给发起源的 `completeTranslation()`。成功时检查 PA、可缓存性和适用权限，写回并通知发送端。最终 fault 或地址不合格时释放并按原因计数。按此前约定，首次 TLB miss 延时重试、再次 miss 丢弃留给后续工作。
4. **处理晚回的结果。** 回调持有源实例及条目标识，例如“槽号 + 分配代次”，生命周期覆盖异步返回。被替换、清空或重新分配的条目丢弃旧回写。CDP 合并同页翻译时还需校验地址空间、安全域和各等待项的身份，分别拼回每一块的页内偏移。一个迟到回调不能复活已释放的请求。

这里独立的是各源的**缓冲、在途状态和回写责任**。L1 有两个逻辑 TLB 请求口。Stream/Stride 的三张目标表轮转使用一个口，SMS/PHT 使用另一个口。两者可在同一拍各发起一笔翻译。L2 的 VBOP 和 CDP 则争用同一个口，每拍至多发起一笔，VBOP 优先。端口下一拍可再授权，之前的请求可以仍在途。[DTLB 注册和配置](../../configs/common/PrefetcherConfig.py) · [当前翻译请求构造](../../src/mem/cache/prefetch/queued.cc) · [RISC-V timing 入口](../../src/arch/riscv/tlb.cc) · [延迟完成回调](../../src/arch/riscv/pagetable_walker.cc)

## 4. L1 的区域过滤器和三个发送目标

| 逻辑源 | 要实现的入表和翻译行为 | 就绪后怎么选块 |
| --- | --- | --- |
| **Stream + Stride** | 两者已共享过滤器。把 GEM5 现有的 L1 表和 L2/L3 合表改成 L1、L2、L3 三张独立表，参考 RTL 各 16 个区域项，各自替换。同拍争同一目标入口只采样 Stream 的输入。Stride 可投 L1/L2，L3 输入来自 Stream。新分配的区域以 VA 申请翻译，命中同区域只合并新增位，保留原区域来源与翻译状态 | 每个目标独立从该表的就绪项中轮选，再从所选项的未发位中取低位，用区域 PA 拼块偏移。发完当前可发位后仍可识别同区重复请求 |
| **SMS** | 使用自己的一张区域表，参考 RTL 为 16 项、PLRU。PHT 通过 `stagePhtRegion()` 暂存当前、前向、后向三个候选。`insertNextPhtRegion()` 每拍按此优先级将一个旧候选送入表，同拍新候选参与下一拍仲裁。当前区域及同页相邻区域有可靠 PA 时直接就绪，跨页相邻区域带 VA 入表，由 SMS 自己申请翻译 | 当前和前向区域取最低未发位，后向区域取最高未发位。参考 RTL 的 SMS 输出只连 L2。GEM5 显式启用动态层级时沿用逐块目标掩码，经相应目的端口发送，作为该配置的扩展单独验证 |

同一 GEM5 周期可能多次调用生成函数。Stream 和 Stride 的输入应先按本拍和目标收集，再按 RTL 优先级采样，避免 C++ 调用顺序决定胜负。这里落选的是尚未入表的一次输入。已经入表的块若在输出仲裁中落选，则保留到下次仲裁。

**地址要在生成端分清。** 目前 `xs_stream.cc`、`xs_stride.cc` 和 SMS 的部分生成路径在写表时直接传 `paddr_valid=true`。迁移时用实际 VA、PA 或可证明的同页映射构造区域输入。对一组跨区域的候选，位图与各自的区域基址配对。举例说，SMS 预测下一页同一区域的三个块，先占一个区域项、发一次翻译。回写后由三个未发位分别参加 L2 出口仲裁。中间输掉一次仲裁，三个块的翻译都仍然有效。[Stream](../../src/mem/cache/prefetch/xs_stream.cc) · [Stride](../../src/mem/cache/prefetch/xs_stride.cc) · [SMS 的 PHT 生成与发送事件](../../src/mem/cache/prefetch/sms.cc) · [SMS 动态层级配置](sms_dynamic_prefetch_level.md)

**送本地 L1。** 源就绪时，经 `BaseCache` 注册的 `packetReady(readyTick)` 唤醒 cache。复合类的 `hasPendingPacket()` 和 `nextPrefetchReadyTime()` 向 cache 报告本地目标的就绪情况。`BaseCache::getNextQueueEntry()` 等主流水线、阻塞状态和 tag 读端口允许后，才调复合类 `getPacket()` 取走赢家。此后命中 cache、MSHR 或写缓冲而丢弃的块，在 cache 侧记账。

**送 L2/L3 hint。** L1 未连接下游预取器时，Stream/Stride 跳过目标为 L2/L3 的候选，SMS/PHT 只保留区域中的 L1 块。连接下游时，远端由独立发送事件驱动。L1、L2、L3 每个目标每拍各至多一条。L1 复合预取器先查询该目标的 Stream/Stride 表，再查询 SMS/PHT 表，选中第一个就绪块。L1 tag 口忙时，已经就绪的 L2 hint 仍可前进。前送与显式 offload 都占用相应目的端口，发送至 L2 的 hint 携带 PA 和原始来源，进入同一个 Receiver。[L1 取包与资源检查](../../src/mem/cache/base.cc) · [L1 复合预取器接口](../../src/mem/cache/prefetch/sms.hh)

## 5. L2 的源表、分片 PFQ 和 retry

各源在片入口展示什么，由其产生地址的方式决定。

- **VBOP 和 CDP** 各有 16 个块项，源内重复先处理，满时丢该源的新候选。VBOP 可利用触发请求的同页 PA，跨页则申请翻译。CDP 可用一次翻译满足本源、同地址空间、同页的多个块，各块取得 PA 后再做 `needFilter()` 检查。[CDP 的训练与填充入口](../../src/mem/cache/prefetch/cdp.cc)
- **PBOP** 和 VBOP 都沿用 `pfi.getAddr()` 训练。两者共用 `HWP_BOP` 标签，各自持有缓冲。KMHv3 默认给 PBOP 配置 `crossPage=false`，同页候选可由触发访问的 PA 和目标页内偏移得到 PA，再在两项缓冲中等待发送。显式开启跨页后，需要翻译的候选在原表项中等待共享 TLB 口授权。[BOP 生成入口](../../src/mem/cache/prefetch/bop.cc) · [L2 TLB 仲裁](../../src/mem/cache/prefetch/l2_composite_with_worker.cc)
- **Receiver** 接收由 L1 已经翻译、目标为本层的 hint。现在的 `rxHint() → localBuffer → WorkerPrefetcher::transfer()` 一次最多搬四条进父级 `pfq`。新路径把 L1 仲裁出的一个 hint 直接作为 Receiver 的候选，跨事件只暂存当前单路输入。目标为 L3 的 hint 有下游通路时由 L2 转发，关闭 L3 或未连接 hint 通路时由 L2 丢弃。[旧路径搬运](../../src/mem/cache/prefetch/worker.cc) · [新路径分流](../../src/mem/cache/prefetch/l2_composite_with_worker.cc)

VBOP 和 CDP 的 RTL 源表各有一个输入口，各自每拍至多接收一个新块。GEM5 的一次 CDP fill 可产生多个候选，迁移时要在这个入口核对上游实际能保留哪些候选，再按源端口带宽提交。满表丢新与上游本拍未选分别记数。

**每片每拍的动作。**

1. `L2CompositeWithWorkerPrefetcher` 在本地 TLB 事件中对 VBOP/CDP 授权。各源一旦有就绪候选就经 `packetReady(readyTick)` 唤醒 wrapper。`processSlicePrefetches()` 逐个调用 `composite.peekReadyPrefetch(source, now)`。对于使用块表的源，复合类将查询转给该表的 `peekReadyPrefetch(now)`，每个源在本拍最多展示一条。
2. wrapper 对候选的 **PA** 调 `getSliceId()`，每片按 L2 复合预取器的入口优先级 `Receiver > VBOP > PBOP > CDP` 选出一个预取请求。入口接收时，wrapper 调用复合类的 `takeReadyPrefetch(source, handle)`，计一次片入口接受。比如 Receiver、VBOP 同去片 0，PBOP 去片 1，CDP 去片 3，本拍接受三条，VBOP 留在源中。四个源各去不同片时，本拍可接受四条。
3. 按 `num_slices` 建立片状态，每片一个有界 FIFO、一个待发槽和本端口的 retry 状态。FIFO 深度按片配置，参考配置含 Receiver 时取 32，另计待发槽。原父级 `queue_size` 继续表示通用队列的深度。FIFO 为空且槽可接收时允许直通。FIFO 已满但本拍队头移入待发槽时，新请求使用腾出的空位。已满且不能出队时，新请求覆盖本片 FIFO 的最老项。等待 retry 的原包始终保留在槽内。
4. 各片出口每拍最多向自己的 `slice_cpuside_ports[id]` 成功发送一条。同片 demand 优先，记录本拍已占用的端口。`sendTimingReq()` 返回 `false` 时保存原包，等待该端口的 `recvReqRetry()`。区分被 wrapper 暂挡的上游 demand 和真正等待 slice retry 的请求，一次端口许可只使用一次。某片阻塞期间，该片入口仍可按覆盖规则接收，其他片可以继续发。四个出口都就绪时，同拍可成功发四条。

**什么时候再次运行。** 首次入表需要翻译、直接获得 PA、TLB 完成、CDP 的 `notifyFill()` / `pfHitNotify()`、hint 到达和端口 retry 都能唤醒相应事件。同片竞争落选或片 FIFO 尚有可前进的请求时，排下一拍。仅剩未来的 `readyTick` 就预约该时刻，仅剩在途翻译或端口等待就由回调唤醒。`scheduleSlicePrefetches()` 检查预取器的下一次输出时间和各片待发状态，按最近就绪时间调度，守住每拍每口的带宽。[当前 L2 复合类](../../src/mem/cache/prefetch/l2_composite_with_worker.cc) · [wrapper 发送事件及端口 retry](../../src/mem/cache/xs_l2/L2CacheWrapper.cc)

## 6. 实施顺序

1. **抽出基础组件。** 新增 `pf_request_buffer.hh/.cc` 并在 `prefetch/SConscript` 登记。抽出共享候选类型和翻译回调，旧调用者暂经适配入口工作。先验证已知 PA、立即完成、延迟完成、fault 和槽位重用。关闭 `usePFBuffer` 时与基线比较请求数。[构建登记](../../src/mem/cache/prefetch/SConscript)
2. **接 L1 源表和输出。** 改 `prefetch_filter.hh/.cc`、`xs_stream.*`、`xs_stride.*`、`sms.*` 和 `Prefetcher.py`。在生成点区分地址域和目的层。用 `processPrefetchBuffers()` 处理源表事件，在 L1 的实现中调度各逻辑翻译口，分别接好本地取包与远端 hint 事件。验证同拍 Stream/Stride 同目标入口只采样一个，不同目标可独立前进。堵住 L1 tag 口，本地请求应保留，远端 hint 仍能发送。[缓冲和容量参数](../../src/mem/cache/prefetch/Prefetcher.py)
3. **接 L2 源表和翻译仲裁。** 改 `bop.*`、`cdp.*`、`l2_composite_with_worker.*`。L2 复合预取器在 `processPrefetchBuffers()` 中仲裁并发起翻译。它向 wrapper 提供各来源的就绪请求，由 wrapper 完成分片和发送。父级 `notify() → calculatePrefetch()` 继续分发训练，fill、hit 和已知 PA 的入口也能唤醒工作。验证 VBOP/CDP 同拍申请只发 VBOP，下一拍即使 VBOP 在途仍可发 CDP。让 VBOP 的 12 个待翻译和 4 个就绪项占满本表，检查 CDP 仍可分配。
4. **接 L2 分片和 Receiver。** 改 `L2CacheWrapper.hh/.cc`、`CacheWrapper.py` 和 `worker.*` 的 hint 交接。用携带 PA、来源和目的层且所有权明确的 hint 适配现有 `rxHint(BaseMMU::Translation*)`。将 `outstanding_prefetch`、`prefetch_blocked` 改为按片状态，跟踪被阻塞 demand 所属端口。分别验证四片同拍收发、同片竞争、FIFO 直通、满时覆盖、单片 retry 和空闲后的首条 hint。[wrapper 成员](../../src/mem/cache/xs_l2/L2CacheWrapper.hh) · [slice 配置](../../src/mem/cache/xs_l2/CacheWrapper.py)
5. **移除 Queued 中的旧缓冲。** 迁移 `InsertPFRequestToBuffer/GetPFRequestsFromBuffer/hasPFRequestsInBuffer` 的调用者，删除 `Queued` 中的 `std::list<AddrPriority> PFRequestBuffer` 和默认压入、弹出实现。`usePFBuffer=false` 时沿用通用 `insert()/pfqMissingTranslation/pfq`。classic L2 保留 `BaseCache` 单出口，和关闭开关的配置一样由 `calculatePrefetch()` 返回候选，再经 `Queued::insert()` 进入通用队列。按片输出只在实际挂载分片 wrapper 时接入。验证两级对齐路径的父级和已迁移源的通用队列始终为空，并回归关闭开关时的可选源与 classic L2 配置。[Queued](../../src/mem/cache/prefetch/queued.hh) · [两种 L2 配置](../../configs/common/PrefetcherConfig.py)

**迁移时有三处会直接改变请求数。**

- BOP、CDP 等的 `sendPFWithFilter()` 目前会先写旧 buffer，又可能向 `addresses` 追加。由复合类在初始化时绑定该实例的提交路径，核对源内去重与准入顺序，让每个候选只提交一次。物理地址过滤在取得 PA 后做。源内翻译仍沿用该层原有的预取 requestor ID，算法由 `pfSource` 区分。这样 Forwarder 能识别本地预取，准入只在负责该层的交接点执行一次。
- `Queued::notify()` 会根据 `queueSquash` 从旧 `pfq` 删除被 demand 命中的候选，并据此更新晚到训练。通用路径保留这一语义。对齐路径保留 MSHR 的晚到反馈，区分“观察到排队中的候选”和“硬件实际取消候选”。分片 FIFO 只按第 5 节的出队和覆盖规则移除项。[训练与旧队列删除](../../src/mem/cache/prefetch/queued.cc)
- L1 对齐路径只接入 Stream/Stride 和 SMS/PHT。L1 的 Berti、BOP、Temporal/CMC、IPCP、Opt、SPP 等可选源，以及 L2 的 Despacito 和 CMC，使用 `usePFBuffer=false` 的通用发送路径，候选沿 `addresses` 返回，再由 `Queued::insert()` 处理。L2 的 VBOP、PBOP 和 CDP 使用各自的块缓冲。[L1 复合预取器](../../src/mem/cache/prefetch/sms.cc) · [L2 复合预取器](../../src/mem/cache/prefetch/l2_composite_with_worker.cc)

`kmhv3.py` 默认启用 `usePFBuffer`，LLDP 默认关闭。`idealkmhv3.py` 继续开启 L1 和 L2 的 LLDP，并在该脚本中关闭 `usePFBuffer`。两者同时开启的发送流程留待后续实现。[KMHv3 配置](../../configs/example/kmhv3.py) · [Ideal KMHv3 配置](../../configs/example/idealkmhv3.py)

## 7. 验收时看哪些数

- **按源区分块与区域。** 记录候选块数、区域分配与合并、源满丢新或替换时损失的未发块、TLB 申请与授权、成功与 fault、实际交给目的端口的块数。用同一区域三个块验证“一次翻译、三次块发送”，用同 VA 不同 context 和翻译中替换验证隔离与晚回处理。按“逻辑源 × 目标”核对，避免 Stream/Stride 或 VBOP/PBOP 的合计掩盖归属错误。
- **分开看 L2 入队与发出。** 每片记录入口接受数、FIFO 覆盖数、出口拒收与成功数、FIFO 占用和待发槽占用。在初始为空且无清空操作的区间，逐片应满足 `入口接受 = FIFO 覆盖 + slice 接收成功 + 期末 FIFO 项数 + 期末待发槽项数`。对照 RTL 的 `L2PrefetchReqTable` 时，取 GEM5 的 `sendTimingReq() == true` 对 RTL 的 `io.req(i).fire`。
- **先做定向验证，再跑同一 checkpoint。** 对每个边界场景比较来源、VA/PA、目标、片号和接收/丢弃原因。再用相同配置、warmup 和指令窗口比较基线与改造后的各源发送数、每片吞吐与覆盖，并检查关闭开关时的回归。固定容量表只在有可前进工作时扫描，记录模拟速度变化。

## 源码基线

GEM5 `b57b5a3f36`，XiangShan `9ce12bf961`，XSCache `a041f0750e`。RTL 的定位以各自仓库根目录为起点。

| 对照内容 | RTL 文件与定位 |
| --- | --- |
| L1 源表、地址域和 TLB | `src/main/scala/xiangshan/mem/prefetch/L1PrefetchComponent.scala` 中的 `MutiLevelPrefetchFilter`、`L1Prefetcher`，同目录 `SMSPrefetcher.scala` 中的 `PrefetchFilter` |
| L1 目的端口及 TLB 接线 | 同目录 `PrefetcherWrapper.scala` 的三个输出仲裁器，`src/main/scala/xiangshan/mem/MemBlock.scala` 的 `pf2tlbIndexMap` |
| L2 源与分片 | XSCache 的 `src/main/scala/coupledL2/prefetch/Prefetcher.scala` 中的 `tlbReqArb`、`pftQueue`、`io.req(i)`，同目录 `BestOffsetPrefetch.scala`、`CDP.scala`、`PrefetchReceiver.scala` |
| 满时覆盖与下游接受 | XSCache 的 `src/main/scala/coupledL2/utils/OverwriteQueue.scala` 和 `src/main/scala/coupledL2/SinkA.scala` |
