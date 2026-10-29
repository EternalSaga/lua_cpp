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

M1a（三色增量 GC 核心）✅ — `gc_tests` 19/19，asan/ubsan 干净。
M5 spike ✅ — 宪法 3/4/5 共存，12/12。
参考实现在 `../lua-5.5.1`。M1 剩余：分代 / 弱表·ephemeron / finalizer（见 PLAN §4）。
