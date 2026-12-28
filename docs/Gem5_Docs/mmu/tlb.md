# MMU 配置

## 配置 TLB 替换策略

在 Python 配置中，L1 TLB 使用 `replacement_policy`，L2 TLB 按 bank 使用
`l2_*_replacement_policy`，例如 `l2_l0_replacement_policy`。

- TLB 默认使用 `TlbTreePLRURP`。手动设置时，`num_leaves` 应等于目标表的路数，
  例如 L2.L0 为 4 路，L2.L1 为 2 路。Cache 版 `TreePLRURP` 仅用于 Cache，
  误用于 TLB 可能在选择淘汰项时越界。
- TLB 可以复用 `FIFORP`、`RRIPRP` 等策略。实验性复用带布局参数的 Cache
  策略时，请按目标表的实际组数和路数填值。TLB 不会统一校验这些参数。
