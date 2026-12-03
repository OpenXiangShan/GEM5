# KMHv3 的 L1 / L2 预取架构对照图

图 1 是 GEM5 `b57b5a3f36` 的现有实现。图 2 是本次 RTL 对齐的拟议架构。两图都取 `kmhv3.py` 的默认配置，画一个核的 L1 数据缓存和四片 L2，开启 `usePFBuffer`，使用 timing TLB。图中的 L1 预取器挂在 DCache 上，L1 ICache 的独立 cache 预取器默认为空。[配置入口](../../configs/example/kmhv3.py) · [默认开关](../../configs/common/Options.py) · [预取器选择](../../configs/common/PrefetcherConfig.py) · [对齐方案](l2_prefetch_queue_refactor.md)

| 默认开启的预取源 | 所属组件 | 生成的请求发往哪里 |
| --- | --- | --- |
| XS Stream、XS Stride | L1 的 `XSCompositePrefetcher`，对应 `xsstream`、`sstride` | 两者都可以生成目标为 L1 或 L2 的请求。Stream 的 L3 生成开关默认关闭 |
| SMS/PHT | 同一个 L1 复合预取器内的 PHT 逻辑 | 默认固定发往 L2 |
| VBOP、PBOP、CDP | L2 wrapper 上的一份 `L2CompositeWithWorkerPrefetcher`，对应 `bop_large`、`bop_small`、`cdp` | 三个本地源都向 L2 发请求。L1 发来的 hint 是 L2 的第四个输入 |

实线沿候选块或预取请求的传递方向。虚线表示与本核 **DTLB** 的往返连接，申请传虚拟地址（VA），成功回调交还物理地址（PA）。两图从产生候选处开始画。训练时，L1 DCache 的访问信息交给 L1 复合预取器，L2 各片的 `PrefetcherForwarder` 把访问、填充等通知转给 wrapper 上的 L2 复合预取器。[训练转发](../../src/mem/cache/prefetch/forwarder.cc) · [cache 与预取器接线](../../configs/common/CacheConfig.py)

## 图 1　对齐前，父级翻译，共享 L2 队列出队后选片

```mermaid
flowchart TB
  subgraph O_L1["L1 DCache"]
    subgraph O_L1PF["XSCompositePrefetcher"]
      OStream["XS Stream"] --> ORegion["共享 PrefetchFilter<br/>L1 表、L2/L3 合表，各 16 个区域"]
      OStride["XS Stride"] --> ORegion
      OSms["SMS/PHT"] --> OSmsF["SMS 专用 PrefetchFilter<br/>16 个区域，目标 L2"]
      ORegion --> OChoose1["按目标取块<br/>GetPFRequestsFromBuffer → insert"]
      OSmsF --> OChoose1
      OChoose1 -->|需翻译| OMiss1["L1.pfqMissingTranslation<br/>128 项"]
      OChoose1 -->|已有或同页可算 PA| OPADest["有 PA，按目标层分流"]
      OMiss1 -->|翻译成功| OPADest
      OPADest -->|目标 L1| OQ1["L1.pfq<br/>128 项"]
    end
    OQ1 -->|getPacket| ODC["DCache 本地预取处理<br/>tag 检查、MSHR 分配"]
  end

  OTLB["本核 DTLB<br/>cpu.mmu.dtb"]
  OMiss1 -.- OTLB

  subgraph O_L2["L2 cache · L2CacheWrapper"]
    subgraph O_L2PF["L2CompositeWithWorkerPrefetcher"]
      OVB["VBOP<br/>本源 PFRequestBuffer · 16 个块"] --> OPick2["本地每拍合计最多取一个块<br/>GetPFRequestsFromBuffer → insert"]
      OPB["PBOP<br/>本源 PFRequestBuffer · 16 个块"] --> OPick2
      OCD["CDP<br/>本源 PFRequestBuffer · 16 个块"] --> OPick2
      OPick2 -->|需翻译| OMiss2["L2.pfqMissingTranslation<br/>128 项"]
      OPick2 -->|已有或同页可算 PA| OQ2["共享 L2.pfq<br/>128 项"]
      OMiss2 -->|翻译成功| OQ2
      OWorker["Worker 接收 hint<br/>rxHint → localBuffer"] -->|transfer 每次最多四条| OQ2
    end
    OQ2 -->|getPacket| OOut["全局待发槽 outstanding_prefetch<br/>getSliceId(PA) 选片，四片合计每拍最多发一条"]
    OOut --> OS0["slice 0<br/>MainPipe、inner_cache"]
    OOut --> OS1["slice 1<br/>MainPipe、inner_cache"]
    OOut --> OS2["slice 2<br/>MainPipe、inner_cache"]
    OOut --> OS3["slice 3<br/>MainPipe、inner_cache"]
  end
  OPADest -->|目标 L2，带 PA 的 hint| OWorker
  OMiss2 -.- OTLB

  classDef buf fill:#e7f4f0,stroke:#357365,color:#153f37
  classDef queue fill:#fff1ce,stroke:#93651c,color:#49300c
  classDef trans fill:#f0ebfa,stroke:#77599b,color:#3e2d55
  class ORegion,OSmsF,OVB,OPB,OCD,OWorker buf
  class OQ1,OQ2,OOut queue
  class OMiss1,OMiss2,OTLB trans
```

1. **L1 从过滤器取块。** Stream 和 Stride 共用两张区域表 `stridestream_pfFilter_l1`、`stridestream_pfFilter_l2l3`。SMS 经 `phtSendEventWrapper()` 写自己的 `sms_pfFilter`。父级 `PFSendEventWrapper()` 调用 `GetPFRequestsFromBuffer()`，按目标层各取至多一个块。旧过滤器在取块时就标记该块已发，后续地址处理交给父级 `Queued::insert()`。[L1 取块和 SMS 入表](../../src/mem/cache/prefetch/sms.cc) · [过滤器取块](../../src/mem/cache/prefetch/prefetch_filter.cc)
2. **两级父级各处理本层的翻译。** 父级可以从触发访问的 PA 和页内偏移算出目标 PA。跨页等需要查 TLB 的块进入本层 `pfqMissingTranslation`，由 `translateTiming()` 发起翻译。成功后 `DeferredPacket::finish() → translationComplete()` 组包。L1 在 `addToQueue(pfq, …)` 内检查目标层，只有本地请求真正进入 `L1.pfq`。目标为 L2 的请求在这里直接调用下游 `rxHint()`，无需先由 DCache 取包。[父级插入、翻译与 hint 分流](../../src/mem/cache/prefetch/queued.cc)
3. **L2 有两条进入共享 `pfq` 的路。** 父级发送事件从 VBOP、PBOP、CDP 的三个块缓冲中每拍合计最多取一个。源缓冲满时移走最老块再收新块。另一条路径由 Worker 将已带 PA 的 L1 hint 放入 `localBuffer`，每次 `transfer()` 最多处理四条。本拍 Worker 已搬运时，本地取块会让行。共享 `pfq` 因而可以在同一拍收到多条 hint。[本地选择](../../src/mem/cache/prefetch/l2_composite_with_worker.cc) · [源缓冲](../../src/mem/cache/prefetch/queued.hh) · [Worker 搬运](../../src/mem/cache/prefetch/worker.cc)
4. **L2 出队后才选片。** 队列就绪时，`scheduleSendPrefetch()` 安排发送事件，`processSendPrefetchEvent()` 从共享 `pfq` 取一个包到 `outstanding_prefetch`，再按 PA 选片。四个 slice 合计每拍最多成功接收一条来自此出口的预取。目标片拒收时，全局 `prefetch_blocked` 阻住后续预取，等待该端口的 retry。[wrapper 发送与重试](../../src/mem/cache/xs_l2/L2CacheWrapper.cc)

## 图 2　拟议对齐后，源内翻译，按片仲裁入队和发送

```mermaid
flowchart TB
  subgraph N_L1["L1 DCache"]
    subgraph N_L1PF["XSCompositePrefetcher"]
      NStream["XS Stream"] --> NRegion["共享 PrefetchFilter<br/>按目标分 L1、L2、L3 三张表，各 16 个区域<br/>默认使用 L1、L2 表"]
      NStride["XS Stride"] --> NRegion
      NSms["SMS/PHT"] --> NSmsF["SMS 专用 PrefetchFilter<br/>16 个区域，目标 L2"]
      NRegion -->|L1 表的就绪块| NLocal["L1 本地发送仲裁<br/>每拍最多一条"]
      NRegion -->|L2 表的就绪块| NHint["L2 hint 发送仲裁<br/>每拍最多一条"]
      NSmsF -->|就绪块| NHint
    end
    NLocal -->|DCache 能接收时取块| NDC["DCache 本地预取处理<br/>tag 检查、MSHR 分配"]
  end

  NTLB["本核 DTLB<br/>cpu.mmu.dtb"]
  NRegion -.- NTLB
  NSmsF -.- NTLB

  subgraph N_L2["L2 cache · L2CacheWrapper"]
    subgraph N_L2PF["L2CompositeWithWorkerPrefetcher"]
      NRec["Receiver<br/>来自 L1 的单路 PA hint"]
      NVB["VBOP<br/>可翻译的 PFRequestBuffer · 16 个块"]
      NPB["PBOP<br/>PFRequestBuffer · 2 个块"]
      NCD["CDP<br/>可翻译的 PFRequestBuffer · 16 个块"]
      NPort["VBOP / CDP 共用一个翻译发起口"]
      NVB -.- NPort
      NCD -.- NPort
    end
    NRec --> NRoute["peekReadyPrefetch，按 getSliceId(PA) 分组<br/>四个入口分别仲裁，每片每拍最多收一条"]
    NVB --> NRoute
    NPB --> NRoute
    NCD --> NRoute
    NRoute --> NQ0["PFQ 0 · 32 项<br/>↓ 待发槽 0 · 1 项"]
    NRoute --> NQ1["PFQ 1 · 32 项<br/>↓ 待发槽 1 · 1 项"]
    NRoute --> NQ2["PFQ 2 · 32 项<br/>↓ 待发槽 2 · 1 项"]
    NRoute --> NQ3["PFQ 3 · 32 项<br/>↓ 待发槽 3 · 1 项"]
    NQ0 -->|每拍最多一条| NS0["slice 0<br/>MainPipe、inner_cache"]
    NQ1 -->|每拍最多一条| NS1["slice 1<br/>MainPipe、inner_cache"]
    NQ2 -->|每拍最多一条| NS2["slice 2<br/>MainPipe、inner_cache"]
    NQ3 -->|每拍最多一条| NS3["slice 3<br/>MainPipe、inner_cache"]
  end
  NHint -->|带 PA 的 hint| NRec
  NPort -.- NTLB

  classDef buf fill:#e7f4f0,stroke:#357365,color:#153f37
  classDef queue fill:#fff1ce,stroke:#93651c,color:#49300c
  classDef trans fill:#f0ebfa,stroke:#77599b,color:#3e2d55
  class NRegion,NSmsF,NRec,NVB,NPB,NCD buf
  class NQ0,NQ1,NQ2,NQ3 queue
  class NPort,NTLB trans
```

1. **翻译结果写回产生请求的那张表。** 区域或块从待翻译、翻译中到 PA 就绪都占原表项。Stream 和 Stride 同拍写同一目标表时，Stream 优先。三张目标表轮用一个逻辑 TLB 口，SMS 有自己的口。以 SMS 预测下一页同一区域的三个块为例，SMS 分配一个区域项，申请一次翻译。`finish()` 把区域 PA 交回 SMS 后，这三个块分别竞争 L2 hint 出口。已有可靠 PA 的 SMS 区域可以直接就绪。
2. **L1 按目的层发请求。** 本地端口每拍最多取一个就绪块，DCache 在主流水线、阻塞状态和 tag 读端口允许时经复合预取器 `getPacket()` 取走它。L2 hint 端口可在同一拍独立工作。它先查目标为 L2 的 Stream/Stride 表，再查 SMS/PHT 表，将首个就绪块交给 L2 Receiver。新路径绕过 L1、L2 复合预取器原有的 `pfqMissingTranslation` 和 `pfq`，这两对父级队列在 `usePFBuffer` 路径上均为空。[L1 cache 取包位置](../../src/mem/cache/base.cc) · [源内翻译和 L1 输出方案](l2_prefetch_queue_refactor.md)
3. **L2 先让源取得 PA，再看目标片。** VBOP 同页可推算 PA，跨页向 DTLB 申请。CDP 可让本源同一地址上下文、同一页的多个块共用一次翻译。两者各有 16 项块表，满时各自丢弃新候选。L2 复合预取器的 `processPrefetchBuffers()` 仲裁共用的翻译发起口，每拍最多发一笔，VBOP 优先，回调写回发起源。默认配置下，PBOP 只生成同页请求，从触发访问的映射取得 PA，随后在自己的两项缓冲中等待发送。显式开启 PBOP 跨页后，待翻译项也可申请共享翻译口。Receiver 已从 L1 取得 PA。
4. **入队与发出是两次独立的交接。** wrapper 的发送事件经复合预取器调用各源的 `peekReadyPrefetch()`，每源每拍最多展示一个就绪块。wrapper 按 PA 分组，每片按 `Receiver > VBOP > PBOP > CDP` 选择。片入口接受后才对赢家调用 `takeReadyPrefetch()`，落选块留在源内。例如 Receiver 和 VBOP 同投片 0，PBOP 投片 1，CDP 投片 3，本拍接收三条，VBOP 继续等待。四源分投四片时，四个入口可同拍各收一条。四个片出口各自有待发包且端口可用时，也可同拍各成功发一条。
5. **阻塞与覆盖只影响目标片。** wrapper 为每个已有 slice 配置 **32 个 FIFO 项和 1 个待发槽**。FIFO 空时可直通待发槽。同片 demand 优先。slice 拒收时，原包留在本片待发槽等 retry，其他片可继续发。FIFO 满时，若本拍队头移入待发槽，新请求使用腾出的空位。若本拍无法出队，新请求覆盖本片 FIFO 的最老项。[分片入口、出口和覆盖规则](l2_prefetch_queue_refactor.md)

## 两图中每个 L2 slice 的内部位置

从 wrapper 进入 `slice[i]` 后，请求在需要等待时暂存于本片 `RequestBuffer`，通路空闲时可直接参加 `RequestArbiter` 仲裁。仲裁和 `MainPipe` 资源检查通过后，slice 将 `HardPFReq` 交给 `inner_cache`。后者把包放入本片 `PrefetcherForwarder.prefetch_queue`，此后由 `inner_cache` 取包、检查 tag / MSHR 并处理 miss。[slice 接收与仲裁](../../src/mem/cache/xs_l2/L2CacheSlice.cc) · [inner_cache 接包与取包](../../src/mem/cache/base.cc) · [Forwarder 入队与出队](../../src/mem/cache/prefetch/forwarder.cc)

图 2 的单片路径是 **`PFQ[i]` → 待发槽 → slice 入口 → 仲裁 / MainPipe 准入 → `inner_cache` 内的 `forwarder.prefetch_queue`**。其中片前的 `PFQ[i]` 对应 RTL 第 `i` 个 bank 的 `pftQueue(i)`。图 1 从全局待发槽接同一个 slice 入口。[RTL 分片队列对照](l2_prefetch_queue_refactor.md)

两图里的 **L1 → L2 hint** 都直接交给 L2 预取器。若目标是 L1 且本地预取 miss，DCache 分配 MSHR 后发出的读请求则沿 **L1 DCache → L1ToL2Bus → L2 wrapper 的普通请求入口 → 目标 slice** 取数。[cache miss 请求构造](../../src/mem/cache/cache.cc) · [L1 与 L2 总线接线](../../configs/common/CacheConfig.py)
