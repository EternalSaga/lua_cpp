# ADR-0005: 错误处理双通道 —— Raise 构造函数后门 + expected

日期：2026-10-29 ｜ 状态：已接受（含用户修正案："构造函数允许抛自定义异常，语义配合 Lua 原始 longjmp"）

## 上下文

Lua 的错误分两类：

1. **可显式处理的失败**（`lua_load` 返回码、`luaB_pcall` 的返回值）——C 里是返回值；
2. **任意深度的非局部退出**（`luaM_realloc_` 的 OOM、`lua_error`、类型检查失败）——
   C 里是 `luaD_throw`/longjmp（ldo.c:125），沿 `L->errorJmp` 链跳到最近的保护帧
   （`luaD_rawrunprotected`，ldo.c:159），错误值由 `luaD_seterrorobj` 事先压栈，
   OOM 复用预分配的 `G(L)->memerrmsg`。

纯 expected 方案会把第 2 类错误穿进每一个签名（有色函数地狱），而第 2 类恰恰是
解释器内部的主流错误形态。纯异常方案此前被否，是因为**挂起协程帧的析构器不运行**
（语言规定），"异常展开"对挂起帧语义不成立。

## 决策

双通道，一个转换点：

- **Raise 通道**：全项目唯一允许的异常类型 `lua::Raise { SlotIndex err_value;
  DeoptReason reason; }`。构造函数与深层分配点允许抛出它（"后门"）。
  语义与 `luaD_throw` 逐点对应：
  | Lua (longjmp) | lua_cpp (Raise) |
  |---|---|
  | `luaD_throw(L, errcode)` | `throw Raise{err_slot, reason}` |
  | 错误值在栈顶，`seterrorobj` 搬运 | 抛出前压栈，Raise 只带槽索引 |
  | `G(L)->memerrmsg` 预分配 OOM 消息 | 同款预分配（启动期建好） |
  | `L->errorJmp` 链 | 保护边界 try/catch 嵌套链 |
  | `luaD_rawrunprotected` | 唯一 Raise→expected 转换点 |
  | 协程无保护帧 → 主线程重抛（ldo.c:137） | Raise 逃出协程体 → 协程终边界转 `status=Err`，值留槽位 |
  | panic → abort | 主线程顶边界 catch → 打印 + terminate |
- **expected 通道**：保护边界之间一切显式失败 API 返回 `Expected<T>`。
- **`__close` 可恢复展开状态机**（CIST_CLSRET 等价物）不变：异常只展开**正在运行**
  的原生栈；`__close` 里可能 yield，仍需要显式状态机，异常不解决这个问题
  （Lua 的 longjmp 同样不解决，所以才有了 CIST_CLSRET）。

## 健全性规则（违反其一，后门即腐烂）

1. `Raise` 载荷只有槽索引 + `DeoptReason`，永不携带 GC 指针（宪法 3）。
2. 只在保护边界 catch；VM 中途 catch 非法（等价于手改 CI 链）。
3. **GC 对象先入 allgc 链再完成构造**：构造函数抛 = 对象由 GC 回收。
   不 double-free、不泄漏。此后门仅在"GC 拥有对象、RAII 只管根"的所有权模型
   （ADR-0004）下成立——若 RAII 拥有对象，构造抛出的语义是"对象不存在"，
   而 GC 语义是"对象存在但没人引用"，后者才是对的。
4. 析构器一律 `noexcept`：析构器里分配失败 → 延迟到 GC 终结队列，不抛。
5. FFI 边界 catch-all：`Raise` 不得逃进宿主代码（除非宿主显式声明接受）。
6. 挂起帧永不"展开"：只会被显式销毁（promise 拥有全部根，destroy 即干净）
   或恢复（重抛经 `std::exception_ptr` 注入）。

## 附录：try 块内 co_yield（M5 spike 前的编译实测，clang 22 + GCC 15）

C++20 曾禁止协程在 try 块内挂起；**现行标准已移除该禁令**（草案
[dcl.fct.def.coroutine] 无此约束，两编译器实测均接受）。本设计仍规定
`co_yield` 不写在 try 内、catch 只做"异常→值"一次性转换，理由不再是合法性：

1. handler 带活动异常挂起，恢复后异常状态与 GC 交互是语义雷区；
2. `__close` 可 yield 的展开本就需要显式 `pending` 数据（状态机），
   try 块跨挂起存活只会掩盖这个事实；
3. 循环边界转值让"唯一转换点"（规则 2）在代码结构上可见、可审计。

## 后果

- 正面：分配点签名零污染（`Table::create` 不返回 expected）；展开跑析构器，
  修复了 longjmp 的泄漏面；与 Lua 行为可逐点差分测试。
- 负面：存在两条错误通道，新人需要"什么时候用哪个"的判断（答案已写进宪法 4）；
  异常开销模型要求热路径避免"以异常当控制流"——守卫失败走 expected/DeoptReason，
  只有真错误才 Raise。
- 工具链验证：M0 冒烟测试覆盖"构造函数抛 → 保护边界转 expected"闭环。

## 注记（M4b）：编译器内部 longjmp 等价物

lcode.c 的 luaK_* 深层调用链用 longjmp 报限额/跳转越界错误；逐层穿
`expected` 会把移植代码搅成宏海。裁决：`lua.code` 内部抛
`CodegenError{SyntaxError}`（**编译器私有异常，等价参考 luaX_THROW**），
在 `parse_chunk` 边界捕获转 `expected`，永不逃逸出编译器公共面。
公共 API 仍是 expected；运行时帧仍是双通道——本注记只豁免编译器内部
一段，与"以异常当控制流"的禁令不冲突（限额错误确属真错误）。

## 注记（M6 第五批）：匹配器内部同一条豁免

lstrlib.c 的匹配器在递归回溯深处用 `luaL_error`（longjmp）报九条"模式非法"。
逐层穿 `expected` 会把这台状态机的每一处 `goto init` 都搅成宏海，而
**"匹配失败"（返回 nullptr）与"模式非法"（报错）本来就是两件事**——前者是
控制流，后者是真错误。裁决沿用上面 CodegenError 那条：`lua.str` 内部抛
`MatchError{kind,index}`（**模块私有异常**，等价参考 longjmp），在
`lua.libs` 的库函数边界（`match_guard`）捕获转 VM 错误，永不逃逸出库公共面。
匹配器不持任何 GC 指针（只握两个 `string_view`），所以展开路径上没有
"槽里留着 GC 指针"的宪法 3 风险。
