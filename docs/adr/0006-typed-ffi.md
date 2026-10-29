# ADR-0006: 新 FFI —— 类型化 extern + 属性系统

状态：已接受（M7 定稿细节）

## 决策
删除 lua_CFunction 栈协议与伪索引，重设计为类型化、属性化的 extern 注册：

```cpp
lua::Extern("strcmp", &std::strcmp)
    .Args({lua::CString, lua::CString})
    .Returns(lua::Int)
    .Attrs{.pure = true, .nothrow = true, .leaf = true};
```

- 脚本侧调用点即宿主 ABI，零 marshaling（LuaJIT FFI 快的根本原因）。
- `pure` → 未来 JIT 可 CSE/提升；`nothrow` → 无错误边；`leaf` → 不重入 VM。
- 重入 Lua 的宿主函数必须显式 `reentrant`，JIT 见之即 deopt。
- 参数视图 slot 0 = 第一个参数（宪法 1），只读 + 显式 varargs 对象。
- C 函数永不 yield（宪法 5）：`lua_yieldk` 机制整个删除。
- FFI 边界 catch-all：`Raise` 不得逃进宿主代码（ADR-0005 规则 5）。

## 后果
- 与官方 C API 不兼容（非目标）；官方测试套件 `api/` 目录按新 FFI 重写。
- 这是"最后一个允许破坏语义的地方"（用户授权），换来 JIT-ready。
