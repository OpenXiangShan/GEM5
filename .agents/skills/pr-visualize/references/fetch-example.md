# #1265 的 Design 示例

让 Reviewer 判断下一页的翻译故障是否属于当前指令。画图时把页边界放在
`0x1fff` 和 `0x2000` 之间，按地址对齐两条指令。用实色标出已返回的字节，
用斜纹标出仍需读取却翻译失败的字节，留白处标明“无需读取”。
在图下对照两种实现的结果。发布时可用[对照图 PNG](https://github.com/user-attachments/assets/6ba34da6-e2cc-44d8-af91-6937f95d779f)
替换下面的表格，保留结论和源码链接。

---

A later fetch request can fault before we know whether this instruction needs
its bytes. Keeping the original fault and a valid byte count lets Fetch make
that decision when supplying bytes to the decoder. Fetch must now retain the fault
until it is consumed or the request is cleared.

**下一页翻译失败，页尾的指令一定要报错吗？**

以 [#1265](https://github.com/OpenXiangShan/GEM5/pull/1265) 的普通取指路径为例。
PC 为 `0x1ffe`，下一页的翻译先失败，第一段随后返回 2 B，取指队列有空间。

| 指令 | 当前页 `0x1ffe–0x1fff` | 下一页 `0x2000–0x2001` | 修改前 | 修改后 |
| --- | --- | --- | --- | --- |
| 16 位 C.J，跳回页内 | 已取到完整指令 | 无需读取 | 误建异常指令 | 正常译码并跳转 |
| 32 位跨页指令 | 仅取到前 2 B | 缺少后 2 B | 提前构造异常指令 | 确认跨页后构造异常指令 |

以上是源码推演。Fetch 先暂存第二段的 `Fault`，确认需要故障字节后才构造携带它的动态指令。
指令 PC 仍是 `0x1ffe`，故障地址是 `0x2000`。只有这条动态指令未被冲刷并到达 ROB 头部时才触发异常。

[旧版处理](https://github.com/OpenXiangShan/GEM5/blob/76043cc1fd4df557d63dca342ecafacc279352ce/src/cpu/o3/fetch.cc#L1453-L1468) ·
[暂存故障](https://github.com/OpenXiangShan/GEM5/blob/91e4fdcdad809551a2f20d75c19fc041dd49ad13/src/cpu/o3/fetch.cc#L1457-L1466) ·
[判断指令长度](https://github.com/OpenXiangShan/GEM5/blob/91e4fdcdad809551a2f20d75c19fc041dd49ad13/src/cpu/o3/fetch.cc#L3508-L3525)
