# ADR-0013: 模块接口只放声明，标准库实现搬进模块实现单元

日期：2026-10-31 ｜ 状态：已接受 ｜ 关联：ADR-0009（hash/长度可观测面）、
git:PLAN.md "negctl 提速"段、`git:docs/计划-模块接口实现分离.md`

## 上下文

`src/lib/lua.libs.cppm` 原来是模块**接口**单元，里面塞着 252 个 `inline` 函数体
（波 5 之后是 5124 行）。C++20 把接口里的函数体算进 BMI ⇒ 改任意一个函数体就
换掉 BMI ⇒ 所有 `import lua.libs;` 的 TU 重编。

切分前实测（asan，`ninja -C build-asan vmdriver vm_tests -j8`，只给 `c_char`
的函数体加一行注释）：

| | 切分前 |
|---|---|
| 增量重建总耗时 | **16.49s** |
| `tests/unit/vm_test.cpp` 重编 | 1 次 |
| `tools/reftable/vmdriver.cpp` 重编 | 1 次 |

而 183 条 negctl 变异里有 **103 条**打在 `lua.libs`（106 处补丁）；每换一条变异
就要付一次这个扇出，这是"每轮负对照十多分钟"的主要来源。

## 决策

1. 接口 `src/lib/lua.libs.cppm` 只留跨模块真要调用的声明。切分时为
   `open` / `alias_flat` 两个；后续按同一门槛增加了 `external_lib()`（探针读取
   运行期档位）、`traceback()` / `callmeta()`（CLI 的 lauxlib 入口）。**当前导出
   以 `src/lib/lua.libs.cppm` 为准**，不要把这句读成"永远只有两个名字"。
2. 实现 `src/lib/lua.libs.impl.cpp` 是**模块实现单元**：文件头写 `module
   lua.libs;`（不是 `export module`），不是普通 TU。
3. CMake 里按**普通源文件**登记：
   `target_sources(lua_core PRIVATE src/lib/lua.libs.impl.cpp)`，
   **不进** `FILE_SET CXX_MODULES`。
4. **接口门槛**：只有驱动真的要从模块外调的名字才许进接口。标准库函数体
   没有一个需要导出——它们只被 `open()` 自己注册进表。

## 为什么不是普通 TU（`git:docs/计划-模块接口实现分离.md` 里的 Shape B）

计划原本押"在普通 TU 里定义模块接口声明的具名命名空间函数"，理由是
`lua::libs` 是具名非 inline 命名空间、成员是外部链接。**这条实测不成立**：
Clang 22.1.8 的最小尖峰（`/tmp/opencode/modspike`）报

```
error: declaration of 'f' in the global module follows declaration in module m
```

原因是把**链接性**当成了**模块归属**：接口里的声明附着在模块 `m` 上，不论链接性
如何，定义都不能落在全局模块里。`git:docs/计划-模块接口实现分离.md` §3 的"出 42"没有出现，于是按预案改走
Shape A。

## 为什么不是 `FILE_SET CXX_MODULES` 里的实现单元

`git:docs/计划-模块接口实现分离.md` 把 Shape A 描述成"把 `m_impl.cpp` 挪进 `FILE_SET CXX_MODULES`"。CMake 4.3.4
直接拒绝：

```
CMake Error: Output CMakeFiles/m.dir/m_impl.cpp.o is of type `CXX_MODULES`
but does not provide a module interface unit or partition
```

实际能工作的形状是**第三种组合**：文件内容写 `module lua.libs;`（实现单元），
但 CMake 里按普通 `PRIVATE` 源文件登记。CMake 的扫描器会从源码内容认出它是实现
单元，给它生成 modmap；它不产生接口 BMI，也不参与消费者的依赖。最小尖峰验证：
`n::f(41)` → 42；只改 `m_impl.cpp` 的函数体后，`main.cpp` **不重编**，只重编
`m_impl.cpp` 并重链。

## 被否掉的替代方案

- **dlopen 热重载**：变异打的是 `push_code` 这类内联进调用方的辅助函数，换掉它
  仍要重编模块；asan 探针还要求全程序一致插桩，dlopen 会把内存报告现场搞浑。
- **压平模块依赖图**：git:AGENTS.md §2 已实测否掉——整条模块链只值 2.3s，中间层本来
  就在并行；花钱的是扇出。
- **ccache**：机器上没装，CMake 也没配 launcher；C++20 modules 的 `.pcm` 缓存键
  支持未验证，不能假设它有用。

## 后果

- **实测**：同一处函数体改动，asan 增量重建 **16.49s → 3.55s**（三次
  3.541 / 3.550 / 3.585s），消费者 TU 重编 **2 → 0**。约 **4.6×**。
- **没有达到 `git:docs/计划-模块接口实现分离.md` 里的 ≤3s 门槛**：波 5 把实现长到 5124 行，单个 TU 在
  `-O2 -g` 下编译约 3.5s，这是目前的下限。要再往下拆就得多开实现单元，而
  那需要把共享 helper 的声明重新跨 TU 暴露（或走私有头文件），等于把刚关上的
  接口面又打开一截；当前收益不值，登记为已知代价。
- **行为不变**（2026-10-31 当时的量）：8 张单测网在两套构建全绿（vm_tests 354/354），18 张差分网在常规与
  asan 两侧各跑 `--seeds=1-2 --per=60` 全绿（含 `utf8diff` / `packdiff`）；
  锚点校验 183 条变异各命中一次；三条相关负对照（`pack-missing-arg-says-no-value`、
  `utf8-codepoint-drops-last-char`、`unpack-next-position-ref-frame`）探针全响应；
  `libsurface` 116/144，`gapcheck` 台账一致。
- **没有解决的部分**：改 `src/vm/lua.vm.cppm`（38 条变异）**仍然扇出**——
  `lua.libs.impl.cpp` import `lua.vm`，vm 的 BMI 一变，实现 TU 和三个消费者照旧
  重编。同一种病在上一层。将来若要治，先量 `lua.vm` 的跨模块使用面；**别照抄
  本 ADR 当初"只用两个名字"的观察**，那是 `lua.libs` 当时的巧合，不是规律。
- **后续代码放哪里**：波 6 写 `io`/`os` 等标准库时，函数体直接写进
  `src/lib/lua.libs.impl.cpp`；只有驱动真的要跨模块调用的名字才许加进接口。
- **回滚**：一次提交做完，`git revert <sha>` 即可；没有数据迁移、没有格式变更。
