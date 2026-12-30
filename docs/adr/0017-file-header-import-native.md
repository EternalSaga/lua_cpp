# ADR-0017: 文件头指令、外部沙箱收口与受控导入（含 native `.so`）

日期：2026-12-30 ｜ 状态：已接受 ｜ 关联：ADR-0008（外部档位与 `.so` 禁令）、
ADR-0011（默认严格全局）、ADR-0015（FFI 类型映射与插件边界）、
`docs/规范-文件头与受控导入.md`、`docs/规范-数据表序列化与修改.md`

## 上下文

2026-11 的 embedding 路径存在三处未收口：

1. 文件角色/严格指令停在 `embed` 内部解析，`lua.data` 等不建 VM 的消费者看不到
   同一套 `--!` 头；未知指令还可能被当普通注释放过。
2. `Lib::External` 包含 `Base`，而 `base` 无条件注册了 `dofile` / `loadfile` /
   `load`，且 `load::open` 默认挂读盘钩子；脚本可绕开宿主白名单读盘/执行任意
   chunk。严格全局对 `load()` 出来的 chunk 也失效。
3. 插件/`.so` 路径没有受控入口：放开 `package.loadlib` 会破坏官方差分对拍与
   ADR-0008 的禁令，而引擎侧又确实需要可选加载同树编译的原生模块。

## 决策

### 1. 文件头是独立模块 `lua.header`（零 VM 依赖）

- 只扫文件顶部连续的 `--!` 行（允许 BOM 与首行 shebang；遇第一条非 `--!` 行
  即停）；支持 `--!strict` / `--!compat` / `--!role <tok>...`；未知指令、空/重复
  角色、非法字符、重复 `--!role` 都直接报错，行号 0-based。
- `emit(Header)` 规范化写出：strict/compat 一行 → `--!role ...` 一行（保原序）；
  空 Header 输出空串。
- `embed::State::set_header_policy` 与 `lua.data::ParseOptions::{out_header,
  header_policy}` 共用它；都在解析 AST/值正文**之前**裁决，策略拒绝原因原样透出。
  `--!strict` 只能收紧，不能放宽宿主策略。

### 2. `Lib::External` 收口：`Load` 位（`1u << 9`）控制动态加载

- `Base` 的 `dofile` / `loadfile` / `load` 与 `load::open` 挂的读盘/读 stdin/
  加载文本钩子只在 `Lib::Load` 存在时装配；`Lib::External` 不含 `Load`。
- `embed::State` 构造时若未选 `Load`，纵深防御地清空 `vm_.load_*_fn` 三个钩子，
  不依赖"base 没注册所以够不到"单层。
- `Lib::All` 与参考符号集合/顺序不变；显式 `Lib::External | Lib::Load` 恢复动态
  加载。`package.loadlib` / searcher_C 仍不放开（`HOST` gap 不变）。

### 3. 受控 `import(id)` 由宿主 resolver 裁决

- 默认不注册 `import` 全局；`State::set_module_resolver(fn)` 才注册；清空 resolver
  会移除全局并清空缓存/加载栈。
- resolver 收到直接发起方的 `requester_chunk` / `requester_roles`（活动 chunk 栈
  逐层准确），返回 `ResolvedLuaModule{canonical_id, chunkname, source}` 或
  `ResolvedNativeModule{canonical_id, shared_lib_path, entry_symbol}`。
- VM 负责：以 `canonical_id` 为键缓存（返回值用宿主根槽锚定，GC 压力下不丢）、
  循环检测（报完整 `import cycle: a -> b -> a` 链）、失败路径 RAII 退加载栈且不写
  缓存、子模块继承 `strict_` / 头策略 / 预算 / 内存帽、顶层执行包 `NoYieldGuard`
  禁止 yield 穿过 C 帧。脚本实参只接受一个非空字符串。

### 4. native `.so`：双重显式 opt-in + 受控入口契约

- `State::set_native_import_enabled(bool)` 默认 `false`；仅当开关打开**且** resolver
  返回 `ResolvedNativeModule` 才 `dlopen(RTLD_NOW | RTLD_LOCAL)`；否则直接报错，
  绝不 `dlopen`。
- 加载顺序：`dlopen` → 可选 `<entry>_abi()` 与 `kNativeAbiVersion` 比对 →
  `dlsym(entry)` → 调 `NativeModuleInitFn(kNativeAbiVersion, state, exports, &err)`
  （宿主 try/catch 兜底不守约插件）→ `exports` 表即 `import()` 结果。
- 插件只通过 `ExternInto(exports, ...)` 把导出挂到 `exports` 表，不污染 `_G`；
  与 `Extern` 共用 trampoline/类型检查/契约记录。
- 加载只用 POSIX `dlopen`/`dlsym`/`dlclose`（`CMAKE_DL_LIBS`），不把 Boost.DLL
  绑进 `lua_core`。`extern "C"` 仅为符号不修饰，**不是稳定 ABI 承诺**：插件与核心
  同树同工具链编译。
- **生命周期铁律**：`State::native_libs_` 声明在 `alive_` / `roots_` / `collector_` /
  `vm_` 之前，逆序析构保证 `__gc`（可能调用插件类型析构/方法）跑完才 `dlclose`；
  `State` 存活期间不卸载插件。

## 被否掉的替代

- **放开 `package.loadlib` / searcher_C**：会改变 `Lib::All` 符号面与官方差分
  行为，且把磁盘路径/入口符号暴露给脚本；与 ADR-0008 外部档定位冲突。
- **让脚本按路径 `import`**：路径与权限裁决必须在宿主 resolver；脚本只传逻辑 id。
- **用 `require` 承载模块系统**：官方 `require` 语义固定（searcher/路径/缓存），
  加新策略会污染差分面；`import` 是独立的受控通道。
- **在 `lua.header` 里扫全文/发明新语法**：作用域会变成第二套规则；只扫顶部
  连续 `--!` 行与既有 `--!strict` 一致。
- **把 native 加载做成默认可用或内嵌第三方库**：默认关闭 + resolver 白名单 +
  无外部依赖，避免无意的动态加载面。

## 后果

- 现行规范：`docs/规范-文件头与受控导入.md`；验收在 `tests/unit/data_test.cpp`、
  `spikes/m7/ffi_host.cpp`、`tests/native/test_native_mod.cpp`，负对照见该规范 §6。
- 独立构建默认 `LUACPP_PLUGIN_RIG=ON`（`lua_core` SHARED + `test_native_mod.so`）；
  作为 RGL 子项目默认 OFF（静态 `lua_core`）。RGL 若要启用运行期 native 模块，
  必须先统一为单份共享核心（见 `PLAN.md` 重开条件），否则插件链入第二份静态核心
  会造成类型表/GC 语义分裂。
- 未知头指令从"静默当注释"变为显式错误：现有合法文件不受影响；带拼写错头的
  文件会提前失败（这正是目的）。
- 未解决：插件热卸载/热重载、跨 State 插件共享、稳定第三方 ABI 不在承诺内；
  重开条件见 `PLAN.md` 与规范。
