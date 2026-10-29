# lua_cpp

用 C++23 重写 Lua 5.5.1 的纯实验项目：**彻底的 0-based 方言**，
modules / coroutines / ranges / concepts / `std::expected` / 严格 RAII-管根，
GC 逐行照抄 `lgc.c`，FFI 重设计为类型化 extern，JIT 接缝第一天就留好。

- 计划与宪法：[PLAN.md](PLAN.md)
- 方言规范：[DIALECT.md](DIALECT.md)
- 决策记录：[docs/adr/](docs/adr/)

## 构建

```sh
./build.sh        # clang 22 + CMake + Ninja，构建并跑 M0 冒烟
./build.sh asan   # ASan + UBSan
```

要求：clang ≥ 22、CMake ≥ 3.30、libstdc++ 15。**没有 `import std`**——
标准库一律在 `.cppm` 的 global module fragment 里 `#include`（PLAN §9）。

## 状态

M1（GC 照抄：三色增量 + 弱表/ephemeron + 分代 + 终结队列）✅ — `gc_tests` 50/50。
M2（TString hash 照抄 + interning；UTable 0-based 混合哈希重推；数字 I/O
算法移植；lstrlib 位置站点非匹配器面）✅ — 四张差分网全绿：difftest
（pairs 顺序/成员，96 语料）、floatdiff（3307×3）、strdiff（7200）、
ltests 校验器压测；`str_tests` 10/10、`num_tests` 20/20。
M5 spike ✅ — 宪法 3/4/5 共存，12/12。
下一步：M3（词法 + 语法 → AST，官方语法用例 parse 全绿）。
参考实现在 `../lua-5.5.1`。
