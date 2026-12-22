# 设计文档索引

本目录记录 XS-GEM5 中重要机制的设计动机、约束、取舍与跨模块边界。源码仍是实现行为的最终依据。

可按主题查阅以下文档。

- [Kunminghu Frontend 设计文档](frontend/README.md)：Kunminghu v3 前端与 BPU 的顶层演进和各预测器设计。
- [XiangShan Zicfilp 在 gem5 O3 中的详细设计](zicfilp.md)（[Word](zicfilp.docx) · [PDF](zicfilp.pdf)）介绍译码和提交阶段的检查、x7 数据依赖、异常恢复、源码修改和验证结果。
- [SMT 设计说明](smt/README.md)：线程隔离、共享资源、流水线流控、访存可见性和 FS-SMT 验证路径。

阅读设计文档时，建议先建立模块边界和不变量，再沿文末的代码入口核对当前实现。源码变化后，设计意图与不变量通常比具体行号更稳定。
