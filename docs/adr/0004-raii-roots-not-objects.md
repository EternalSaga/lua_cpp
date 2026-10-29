# ADR-0004: RAII 管根与资源，永不拥有 GC 对象

状态：已接受

## 决策
所有权分界不是"GC 部分 vs 其他部分"，而是"所有权 vs 根"：

- RAII 拥有：①根句柄（析构 = 从根表注销，与对象存活无关）②非 GC 资源
  （内存池、文件、lua_State、parser 中间结构）。
- RAII 永不拥有 GC 对象（`unique_ptr<Table>` 是类别错误：析构释放谁都不对）。
- `__gc`/`__close` 走 GC 终结队列，不用析构器实现。
- 协程帧的根注册在 promise 成员（GC 唯一可枚举的固定根集；见 ADR-0002 与
  spikes/m5 实证）。

## 热循环豁免区
`luaV_execute` 在裸 `Value` 栈槽上直接操作（栈槽即根集），handle 层用于
API/libs/parser。跨挂起点只允许整数/句柄类型。

## 后果
- 这就是 V8/JNI/CLR 的 handle 架构，实战验证过。
- 唯一丑陋接缝：GC 决定死亡时机 vs RAII 决定死亡时机不可调和，接缝显式化并
  用 clang-tidy 检查执法（"GC 指针不得跨越析构边界"）。
