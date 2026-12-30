# ADR-0016: 变异工装改共享库插件（取代 ADR-0014 决策二）

日期：2026-12-22 ｜ 状态：已接受 ｜ 关联：ADR-0013、ADR-0014、git:AGENTS.md §五

## 背景

旧 negctl 有两条路：`negctl_instrument.py` 把 `MUT(id)` 站点注入源码再编一次
插桩构建（运行期换环境变量），模板表达不了的留在源码档逐条改源码 + 增量重建
asan 树。两条路都要在源码里放/改东西，且插桩生成器、id 表、等价 A/B 门本身
是一大堆维护面。

## 决定

1. **源码零插桩、零生成物**：删除 `src/core/lua.negctl.h`、`negctl_instrument.py`、
   `negctl_instr_ab.py`；`MUT(id)` / `LUACPP_NEGCTL` 不再存在。
2. **常规构建即插件工装**（独立构建默认 `LUACPP_PLUGIN_RIG=ON`，RGL 子项目默认
   OFF 保持静态）：`lua_core` 编成共享库；探针源文件编成 `libprobe_<name>.so`
   （`main` 改名 `lua_probe_main`，`tools/probe_entry.cpp` 导出
   `lua_probe_entry`）；同名可执行文件是固定宿主（`tools/probe_host.cpp`），
   用 `Boost.DLL` 按 `argv[0]` 加载 `libprobe_<name>.so`。
3. **一条变异只编译共享库部分**：`negctl.py` 把补丁写到临时文件（不改源码树），
   复用 `compile_commands.json` 的编译命令只编被改 TU，用 ninja 的同款链接命令
   重链临时 `liblua_core.so`（`src/main.cpp` 变异则重链临时
   `libprobe_luacpp.so`），用 `LD_LIBRARY_PATH` / `LUACPP_MUT_PLUGIN` 注入探针
   进程。并行分片共用一棵树/一个构建目录。
4. **实现必须能被共享库替换**：`.cppm` 里的普通函数不再写显式 `inline`
   （`constexpr` 函数/变量与 `inline namespace` 不受影响），否则 clang 会把函数体
   编进探针插件，变异重链核心时探针仍在跑旧副本；`testconfig_selftest.py` 的
   「源码干净且无 inline 实现」检查把这条钉成机器判据。FFI 模板里的运行期判定
   抽到非模板函数（`extern_scalar_tag_match` / `put_result_fail` /
   `finish_contract` 等）；`Lib::External` 经 `embed::external_lib()` 运行期读。

## 后果

- 一条变异只编一个 TU + 重链核心（秒级；不再重编探针可执行文件）。
- 仍然会读参考资产跑全部探针；语义判据、`MUTATIONS` 表、`--static` 锚点预检、
  flaky 复跑、partial/uncatchable 记账保持不变。
- Windows 路径（`.dll` 命名）未实测；当前宿主/插件按 `.so` 与
  `/proc/self/exe` 形态写。
