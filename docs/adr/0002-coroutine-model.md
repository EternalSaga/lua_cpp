# ADR-0002: 每个 Lua 协程 = 一个 C++ 协程

状态：已接受

## 决策
`luaV_execute` 的循环体是 C++ 协程体，CallInfo 链维持手动管理（栈上数据，非原生
栈）。yield = 循环内 `co_yield`；resume = handle 恢复。promise 持有 resumer handle
手工接线出 Lua 的非对称语义。每次 Lua→Lua 调用一个协程帧的方案被否（调用开销
×3~10，帧分配压垮 GC 记账）。

## 铁律（宪法 3）
跨挂起点的局部变量不得持 GC 指针；根注册在 promise 成员——M5 spike 实证：
`destroy()` 挂起帧会运行挂起点在作用域的局部析构（标准"控制视为离开函数"），
但 GC 无法枚举帧内局部变量的存活性，promise 是唯一固定可发现的根集；
恢复后重新 load 栈指针（spike 实证栈搬移后旧指针悬垂）。

## 后果
- 真 O(1) 尾调用（对称转移）；Lua→Lua 不碰 C 栈，`LUA_E_CSMOVERFLOW` 类测试作废。
- 调试钩子内 `lua_call` 是对同一协程的重入，需 per-thread 蹦床（风险登记册）。
- C 函数永不 yield（宪法 5），`lua_yieldk` 机制删除。
