# 宿主读取 Lua 返回的 table（`embed::LuaValue` / `LuaTable`）

定位：**显式、原始、慢路径**。ADR-0008 §5 说"表永不隐式跨界"；这里不提供
table↔struct 反射，也不在宿主栈上跑 `__index`/`__newindex`。宿主拿到的是一张
**被 GC 标根的句柄**，按键读取；类型错误返回 `nullopt`，不抛异常。

## 入口

```cpp
embed::State st;
embed::RunResult r = st.run_values(src, "@config");
if (!r.outcome.ok) {
  // 与 State::run 同一套错误通道：message / over_budget / over_memory
  return;
}
if (r.values.empty()) return;

auto t = r.values[0].as_table();   // std::optional<LuaTable>
if (!t) return;
```

`State::run` 保持原样（丢弃返回值）；`run_values` 额外带回脚本的全部返回值。
返回值从第一个结果开始，含 `nil`（`LuaValue{}`）。

## 读

```cpp
std::optional<std::int64_t> n = t->get("count").as_int();
std::optional<double> ratio = t->get("ratio").as_number();
std::optional<bool> on = t->get("enabled").as_bool();
std::optional<std::string> name = t->get("name").as_string();
std::optional<embed::LuaTable> nested = t->get("nested").as_table();

// 数组：索引 0-based
auto list = t->get("list").as_table();
std::size_t len = list->length();          // #t
embed::LuaValue first = list->get(0);
std::vector<embed::LuaValue> all = list->array();

// 遍历（pairs 顺序；原始遍历）
for (const auto& [k, v] : t->entries()) {
  // k / v 都是独立生根的 LuaValue
}
```

- `get` **不做元方法**；键缺失返回 nil 句柄。需要 `__index` 语义时，在 Lua 里
  先求值完再 `return`。
- `as_int` 只接受整数 tag；`as_number` 接受整数或浮点，不会静默截断。
- `as_string` **复制**成 `std::string`；没有 `string_view`（避免把 VM 生命周期
  泄漏给宿主）。
- 未知字段/类型不匹配都是 `nullopt`，不是异常、不是 UB。
- `entries()` 的键/值都是独立 `LuaValue`；返回顺序就是 `pairs` 顺序。

## 写

```cpp
t->set("count", std::int64_t{8});
t->set("name", std::string_view("widget2"));
t->set("enabled", false);
t->set("nested", t->value());     // LuaValue
```

`set` 是**原始写**（不走 `__newindex`），失败（类型/OOM/跨 State）返回 `false`。
`LuaValue` 不能从一个 `State` 带到另一个 `State` 写；`same_state` 会拒绝。

## 调用已加载的 Lua 函数

```cpp
auto r = st.run_values("return on_frame", "@setup");
embed::LuaFunction onFrame = *r.values[0].as_function();
auto out = st.call(onFrame, std::int64_t(frame), 1.0 / 60.0);
if (!out.outcome.ok) log(out.outcome.message);
```

- `LuaFunction` 与 `LuaValue`/`LuaTable` 共用宿主根槽，`collectgarbage` 不会回收
  它；`State` 析构后 `valid() == false`，`call` 返回值通道错误、不读悬垂。
- `State::call` 用类型化实参（`CallArg` / `CallArgCompatible`）直接调用，零重解析；
  返回全部返回值（`values[0]` 是第一个）；错误进 `Outcome`。
- v1 只允许宿主顶层调用，从 extern 里再调返回 `"State::call is not reentrant"`。
  完整语义与判据见 [规范-宿主回调与extern上下文.md](规范-宿主回调与extern上下文.md)。

## 生命周期与安全

- `LuaValue` / `LuaTable` / `LuaFunction` 持有一个 `shared_ptr<Root>`，Root 指向
  VM 的 `host_roots` 槽；**句柄存活期间值一直被 GC 标根**，所以可以安全地活过
  `collectgarbage`。
- 句柄不持 VM 栈指针、不持表节点指针；表 rehash / 栈 resize 都不影响下一次
  `get`。
- `State` 析构后，仍活着的句柄自动变成 nil/no-op（析构不会碰已销毁的 VM）。
- 句柄是**值类型**，可以复制；同一对象的两个 `LuaTable` 共享同一个根槽。
- 同一线程可以有多台 `State`（Collector 带显式 ctx）；同一台 VM 仍不可被两个
  OS 线程并发访问。句柄不要跨 State 使用。

## 不做什么

- **不做** `table ↔ struct` 隐式转换，也不生成 `from_table<T>()`；需要纯数据
  值树/规范化写回时用 `lua.data`（见 [规范-数据表序列化与修改.md](规范-数据表序列化与修改.md)）。
- 不做元方法语义（`__index`/`__newindex`/`__pairs`）——宿主读的是数据。
- 不暴露 raw VM / Lua C 栈 API；调用已加载 Lua 函数用 `LuaFunction` +
  `State::call`，回调宿主用 typed extern（上下文见
  [规范-宿主回调与extern上下文.md](规范-宿主回调与extern上下文.md)）。
- 不暴露 `lua::Value` 内部类型；宿主词汇表是 `embed::LuaValue` / `LuaTable` /
  `LuaFunction` / `CallArg` / `RunResult` / `Outcome`。

## 判据

- `spikes/m7/table_host.cpp`：返回值、嵌套表、数组、entries、写入、类型不匹配、
  `collectgarbage` 后句柄仍有效；普通 + asan 双构建。
- `negctl` 的 `host-roots-not-marked`：摘掉 `mark_roots_vm` 里的宿主根标记，
  `table_host` 在 GC 后读表必须红（asan 抓 UAF）；`ffi_host` 的 `LuaFunction`
  GC 后调用格也由同一根标记探针覆盖。
- `LuaFunction` / `State::call` 的完整判据见
  `spikes/m7/ffi_host.cpp` 的 `check_call` 与规范 §5。
