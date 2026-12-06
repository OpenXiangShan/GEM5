# GEM5 LSQ 学习
（2025.04.28：LSQ预计需要重构pipe代码，下面的代码不一定仍然对得上最新版本）

## lsq接收来自cache的回复流程
在GEM5中，LSQ类为整个LSQ的外层接口，内部包括多个LSQUnit，每个LSQUnit处理具体的Packet。GEM5将LSQRequest划分为了3种，分别是SingleDataRequest、SplitDataRequest、SbufferRequest。

函数调用层次顺序为：LSQ::DcachePort::recvTimingResp ----- LSQ::recvTimingResp   ----- LSQUnit::recvTimingResp    ----- LSQRequest::recvTimingResp

### **1. 单一数据请求的处理**
+ **函数**: `SingleDataRequest::recvTimingResp`
    - 检查`cache`是否命中（`pkt->cacheSatisfied` 或 `pkt->cacheSatisfiedByMSHR`）。
    - 如果启用了`enableLdMissReplay`并且是`cache miss`：
        * 将`load`指令标记为等待数据回填（`waitingCacheRefill`）。
        * 调用`discard()`丢弃当前请求。
    - 如果`cache hit`：
        * 调用`assemblePackets()`将数据写回到指令目标寄存器。
    - 清除`LSQRequest`的`pendingCacheReq`状态。

---

### **2. 分割数据请求的处理**
+ **函数**: `SplitDataRequest::recvTimingResp`
    - 检查当前响应的`Packet`是否属于分割请求的某一部分。
    - 更新已接收的分割包计数（`numReceivedPackets`）。
    - 如果所有分割包都接收完成：
        * 调用`assemblePackets()`将数据组装并写回。
        * 清除`pendingCacheReq`状态。

---

### **3. Store Buffer 请求的处理**
+ **函数**: `SbufferRequest::recvTimingResp`
    - 确认响应的`Packet`与请求匹配。
    - 调用`completeSbufferEvict()`完成数据写回。
    - 默认开启 `sbufferReleaseOnMiss`：miss 被 L1D/MSHR 接收时已释放物理 SBuffer 表项，最终响应只清理在途写请求并完成可见性更新；hit 和关闭开关的旧模式仍在响应时释放表项。
    - 提前释放不等于写数据已经可见；MSHR 数据转发、fence/flush/drain 的等待条件见 [SBuffer 与 MSHR 生命周期](sbuffer-mshr-lifetime.md)。

---

### **4. 数据访问完成**
+ **函数**: `LSQ::completeDataAccess`
    - 调用`LSQUnit::completeDataAccess`完成数据访问。
    - 如果是`load`指令，检查数据是否与golden mem一致（如果启用了数据一致性检查）。
    - 如果需要写回寄存器（如`load`或`atomic`指令），调用`writeback()`完成写回。

---

### 5.writeback处理
1. 唤醒 CPU 并确保流水线活动。
2. 检查指令是否被丢弃，若是则直接返回。
3. 如果指令正常完成，将数据写回目标寄存器。
4. 如果指令发生异常，处理异常并记录调试信息。
5. 将指令插入提交队列，等待提交。
6. 检查是否发生分支预测错误

## L1D 硬件预取走 MainPipe

香山 RTL 将 L1D 硬件预取的查询从 LoadPipe 移到 DCache MainPipe。GEM5 将可写 L1 的预取交给 MainPipe。该配置使用固定 O3，LSQ 绑定后开始消费 PFQ，绑定前的候选留在队列中。其他缓存继续使用 classic cache sender。设计来源见 [香山 RTL #5997](https://github.com/OpenXiangShan/XiangShan/pull/5997)。

1. **PFQ → S0**。`BaseCache::registerDcacheMainPipeLSQ()` 注册就绪和取包回调。队首就绪且没有可立即发送的 MSHR 或写回时，LSQ 才会在预留一格 MSHR 容量后取包。入口按 refill、预取、StoreBuffer 的顺序仲裁。S0 暂时无法接收时，已取出的预取保存在单项暂存槽。
2. **S2 → 下层缓存**。`BaseCache::handlePrefetch()` 查询 tag 和可读权限。命中在 S3 结束，查询不读写数据阵列。已有同块 MSHR 或写缓冲时丢弃重复请求。新 miss 通过容量和每拍分配检查后，由 classic cache sender 向下层发送。KMHV3 的 16 项配置下，计入 refill 持有的额度后，有效占用在 PFQ 出队时须 `<8`，在 S2 分配时须 `<9`。硬件预取出队不扣 `tag_load_read_ports`。这个参数在本版本仍限制符合条件的 L1 读请求。预取 miss 和 demand 仍共享每拍 MSHR 分配仲裁。
3. **PFQ 变化与 O3 唤醒**。`Queued` 在入队或取消原队首后，通过 `CacheAccessor::notifyPrefetchReady()` 报告当前队首就绪时间。`BaseCache` 只为已绑定的 MainPipe 安排唤醒。事件触发时重新检查队首，若新队首更晚便重挂事件。容量恢复或发送队列让出后也会重新检查。`LSQ::wakeDcachePrefetch()` 在预取满足出队条件时恢复 O3 tick。只要仍有可出队或已接收的预取，O3 就会继续调度 tick。已有的 `packetReady` 回调也用于 classic 发送，普通 PFQ 的通知通过上述专用入口传递。

共享 skid 的仲裁和排空规则由 [#1394](https://github.com/OpenXiangShan/GEM5/pull/1394) 建模。标量 load 的 tag 访问规则由 [#1433](https://github.com/OpenXiangShan/GEM5/pull/1433) 建模。

## lsq向cache发送读请求流程
### **1. 指令被插入 Load Queue**
+ **函数**: `LSQ::insertLoad`
    - `load`指令被插入到`LSQ`的`Load Queue`中。
    - 每个线程有独立的`Load Queue`，用于管理该线程的`load`指令。
    - 调用`LSQUnit::insertLoad`将`load`指令插入到`LSQUnit`的`Load Queue`。

---

### **2. 产生LSQRequest内存请求**
+ **函数**: `LSQ::pushRequest`
    - 创建`LSQRequest`对象（如`SingleDataRequest`或`SplitDataRequest`）。
    - 如果地址跨越了`cache line`边界，则创建`SplitDataRequest`，否则创建`SingleDataRequest`。
    - 调用`LSQRequest::initiateTranslation`发起地址翻译。

---

### **3. 地址翻译**
+ **函数**: `LSQRequest::initiateTranslation`
    - 调用`LSQRequest::sendFragmentToTranslation`将请求发送到`MMU`进行地址翻译。
    - 翻译完成后，`LSQRequest::finish`被回调，更新请求状态。
    - 如果翻译成功，设置`load`指令的物理地址。

---

### **4. 进入 Load Pipe**
`load`指令进入`LSQUnit`的`load pipe`，按照流水线阶段依次执行：

#### **4.1 Load Pipe S0: 地址计算与对齐检查**
+ **函数**: `LSQUnit::loadPipeS0`
    - 检查`load`指令的地址是否对齐。
    - 如果地址未对齐，设置`fault`并终止执行。
    - 如果地址对齐，进入下一阶段。

---

#### **4.2 Load Pipe S1: 地址翻译完成检查**
+ **函数**: `LSQUnit::loadPipeS1`
    - 检查地址翻译是否完成：
        * 如果翻译未完成，指令被阻塞，等待翻译完成。
        * 如果翻译完成，检查是否需要访问内存。
    - 如果需要访问内存，调用`LSQUnit::read`发起内存访问。
    - read()期间先检查SQ、sbuffer、总线是否包含需要的数据，有就会触发数据前递，没有就会向cache发送请求，使用**函数**: `LSQRequest::sendPacketToCache`
        * 调用`LSQUnit::trySendPacket`尝试将`Packet`发送到`cache`。
        * 如果发生`bank conflict`或`tag read fail`，调用`bankConflictReplaySchedule`或`tagReadFailReplaySchedule`重新调度。



---

#### **4.3 Load Pipe S2: 数据访问与转发**
+ **函数**: `LSQUnit::loadPipeS2`
    - 检查是否可以从`store queue`或`store buffer`中转发数据：
        * 调用`LSQUnit::forwardFrmBus`尝试从总线转发数据。
        * 如果无法转发，调用`LSQRequest::sendPacketToCache`发送请求到`cache`。
    - 如果发生`cache miss`，可能触发`load miss replay`。

---

#### **4.4 Load Pipe S3: 数据写回**
+ **函数**: `LSQUnit::loadPipeS3`
    - 检查`cache`响应是否到达：
        * 如果响应到达，调用`LSQUnit::completeDataAccess`完成数据写回。
        * 如果响应未到达，指令被阻塞，等待响应。
    - 数据写回后，指令标记为完成。



---

### **5. 数据访问完成**
+ **函数**: `LSQUnit::completeDataAccess`
    - 调用`LSQRequest::assemblePackets`将数据写回到指令的目标寄存器或内存。
    - 更新`Load Queue`状态，标记指令为完成。

### 
