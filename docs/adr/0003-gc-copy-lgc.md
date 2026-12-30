# ADR-0003: GC 照抄 lgc.c，拒绝 ZGC 式并发/relocation

状态：已接受

## 决策
三色增量 + 分代 + ephemeron 弱表，非移动，逐行照抄 `lgc.c`（含原子阶段、
`gcpause` 注入点、`allgc` 链）。算法不动，只升级表达：颜色位域 → 强类型枚举，
手工 gclist → RAII intrusive list，`GCObject` 成员 → 真类型。

## 被否方案
ZGC 式并发/relocation：load barrier 杀解释器热循环；tagged pointer 摧毁类型系统
与 RAII 句柄；并发与 `lua_State` 单线程契约冲突；官方 `gc/` 测试
（`collectgarbage("step"/"restart")`、`gcpause`）语义整体失效。

## 后果
- 对象地址稳定 → JIT 可硬编码字段偏移（M1 起 `offsetof` static_assert 焊死）。
- 非移动是 deopt 可行性的前提之一（git:PLAN.md §7.2）。
