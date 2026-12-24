A later fetch request can fault before we know whether this instruction needs
its bytes. Keeping the original fault and a valid byte count lets Fetch make
that decision when supplying bytes to the decoder. Fetch must now retain the fault
until it is consumed or the request is cleared.

<details>
<summary>下一页取指失败，页尾的指令一定要报错吗？</summary>

以 [#1265](https://github.com/OpenXiangShan/GEM5/pull/1265) 的普通取指路径为例。
假设 PC 为 `0x1ffe`，下一页的翻译先失败，首段请求可返回 2 B 有效数据，取指队列有空间。

```mermaid
flowchart TD
    A["0x2000 翻译失败"] -->|旧版| B["立即绑定到当前 PC"]
    A -->|新版| C["暂存为 DeferredFault"]
    C --> D{"2 B 够用吗？"}
    D -->|16 位 C.J| E["正常译码，跳回页内"]
    D -->|32 位跨页指令| F["此时才绑定到当前 PC"]
    B --> G["未被冲刷时在 ROB 头触发"]
    F --> G
```

“绑定”指构造携带原始 `Fault` 的动态指令。跨页指令的 PC 仍是 `0x1ffe`，
故障地址是 `0x2000`。图示为源码推演，箭头表示事件顺序。

[旧版处理](https://github.com/OpenXiangShan/GEM5/blob/76043cc1fd4df557d63dca342ecafacc279352ce/src/cpu/o3/fetch.cc#L1453-L1468) ·
[暂存故障](https://github.com/OpenXiangShan/GEM5/blob/91e4fdcdad809551a2f20d75c19fc041dd49ad13/src/cpu/o3/fetch.cc#L1457-L1466) ·
[判断指令长度](https://github.com/OpenXiangShan/GEM5/blob/91e4fdcdad809551a2f20d75c19fc041dd49ad13/src/cpu/o3/fetch.cc#L3508-L3525)

</details>
