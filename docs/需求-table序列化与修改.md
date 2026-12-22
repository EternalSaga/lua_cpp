# 需求：可编辑数据表的序列化 / 反序列化 / 修改

> **状态**：已实现（2026-12-22）。
> 落点：`src/data/lua.data.cppm`（`module lua.data`，不 import VM/GC/embed）、
> `src/data/lua.data_embed.cppm`（`module lua.data_embed`，显式深拷贝桥
> `from_embed` / `to_embed`）、`tests/unit/data_test.cpp` 与
> `tests/unit/data_bridge_test.cpp`；负对照在 `tools/reftable/negctl.py` 的
> `data-*` 六条。重复键采用**后写覆盖**（与 Lua/配置语义一致）；位置元素与显式
> 整数键分开存（`{[1]=v}` 留在映射，`{v}` 在数组）；空表两形态都规范写成 `{}`。
> 第一消费者 = RGL 编辑器的项目配置读写（`project.lua`、`scenes/*.lua`、后续编辑器拥有的
> 数据文档）。RGL 当前用 `fmt::format` 拼模板、`mesh_cell_map_io::toLuaSource` 手写规范化
> 输出；编辑已有配置则没有统一的 table 读写面。本文只写要什么、边界与验收，不规定实现顺序。

---

## 0. 结论

需要一套宿主侧**纯数据 Lua table** 的值模型与三个操作：

1. **反序列化**：Lua 数据字面量源码 → 可变 table 值树；
2. **修改**：在值树上按路径读/写/增/删（不依赖 VM、GC、线程状态）；
3. **序列化**：值树 → 规范化 Lua 源码。

**注释、空白、原有排版不保留**。作者文件被编辑后允许整份按 canonical 形式重写；字段含义、
约束、示例注释写在 C++ schema/序列化器代码里，不靠文件注释承载契约。这与"手写 Lua 源码"
是两条路：脚本文件本身永远不进入本套读写。

---

## 1. 现状与问题

lua_cpp 现在已有：

- `embed::LuaValue` / `embed::LuaTable`：VM 内值的只读/写句柄，可以 `get`/`set`/`entries`，
  但句柄持 VM 根槽、依赖 `State` 生命周期，且只管"VM 里的这张表"；
- 字节码 dump/load（`lua.dump`）：服务函数与编译产物，不是数据源码。

缺口是**宿主侧独立的数据表**：

- 想把一份配置读进来、改几个字段、写回文件，目前要么留在 VM 里改（宿主被 State 绑住），
  要么各消费方自己 `fmt` 拼字符串；
- 每个消费方自己拼引号/转义/数字格式，必然分叉（浮点最短往返、`-0.0`、控制字符、整数
  与浮点的区分都是老坑）；
- 只知道 table 的 Lua 运行时里，编辑器需要的是**可持有、可复制、可比较、可序列化**的
  纯值树，不需要 VM、GC、元表或执行能力。

这不是要通用 Lua AST/CST 或"保留源码格式的编辑器"，而是数据层 table 的编解码与编辑。

---

## 2. 范围

### 2.1 数据子集（可反序列化）

支持纯数据字面量表达式的 Lua 源码：

- 顶层可以是 `return <值>`（一个数据值；通常为 table）；
- 标量：`nil`、布尔、整数、浮点、字符串（单/双引号、长括号字符串、全部 Lua 转义与转义空白）；
- table 构造器：
  - 位置元素（数组部分）
  - 标识符键 `key = value`
  - 方括号字面量键 `[<literal>] = value`（支持字符串/整数/布尔键）
  - 嵌套 table、末尾逗号、`;` 分隔
- 注释（`--` 行注释、`--[[...]]` 块注释）与空白：解析时接受并丢弃。

**拒绝**而非静默降级：函数定义/字面量、函数调用、方法调用、运算符表达式、变量/字段引用、
`...`、`if`/`for`/`while`/`do` 等语句、目标里未求值的表达式。错误必须点名源码位置
（行/列按本仓 0-based 方言，见 `DIALECT.md`）和原因。

若调用方已经用 VM 求值出任意 Lua table，应走"从 `embed::LuaValue` 深拷贝到数据值树"的
桥接入口（见 §3.3），而不是把带表达式/函数的源码塞给数据反序列化器。

### 2.2 值模型

- 标量：`Nil`、`Bool`、`Integer`（至少 `int64_t`）、`Number`（`double`）、`String`（字节串，UTF-8 原样）；
- 复合：`Table`，**保有插入序**的键值对序列 + 数组视图；
- 键类型：标量键（字符串 / 整数 / 布尔 / 浮点；`nil` 与 NaN 不可作键；table 作键拒绝）；
- **数组 / 映射 / 空表**：
  - 位置元素与显式键在值树里可区分（数组部分保序，映射部分保插入序）；
  - `{}` 解析为无内容的空表，既可按空数组读也可按空映射读；首次写入决定其形态；
  - 序列化时两种空表都规范写成 `{}`（Lua 源码本身不保留这一区分）。
- 值树**自持数据**：可拷贝/移动/比较，不引用 `State`、VM 栈或 GC 对象；`State` 析构后仍可用。

### 2.3 修改 API（值树）

至少提供：

- 按路径读/写/删除：路径元素 = 字符串键 / 整数键；数组 append / insert / erase；
- 类型化读取：`as_bool` / `as_integer` / `as_number` / `as_string` / table 访问，类型不符返回
  可归因错误（带路径），不做静默转换；
- 存在性与键列举（保插入序）；数组长度；
- 错误用 `Result`/`expected` 返回值，不抛 C++ 异常；不因为一次修改失败留下半修改状态
  （要么返回失败且值树不变，要么写成功）。

### 2.4 序列化

- 输出合法 Lua 数据字面量（通常带顶层 `return`，具体由选项/入口决定）；
- **确定性**：同一值树同一选项，两次输出逐字节相同；
- 固定 4 空格缩进、LF 换行、无尾随空白、文件末尾换行；
- 键序策略可配：默认保插入序；可选字典序（便于 canonical/哈希场景）；选择后必须稳定；
- 数字最短往返：整数不带小数点；浮点用最短往返十进制，必须能改写为浮点字面量
  （含 `-0.0`、指数范围；NaN/Inf 默认报错，不写出不可往返的值，除非显式选项）；
- 字符串使用固定转义（`\\` `\"` `\n` `\r` `\t` 及控制字符），UTF-8 原样写出；
- 空表、数组、映射、嵌套缩进格式规范化；
- 解析 → 序列化 → 解析得到**语义相等**的值树（逐字段比较）；不要求与输入源码逐字节相等。

### 2.5 解析上限与安全

反序列化只做数据解析，不执行 Lua、不装载模块、不访问文件系统：

- 显式的源码字节上限、嵌套深度上限、table 总条目/键值上限、字符串大小上限；
- 超限 = 报错并点名限制，不 OOM/深递归爆栈；
- 与 `lua_cpp` 0-based 方言一致（行/列等位置信息）。

---

## 3. API 形状（示意，命名实现时定）

模块应独立于 `lua.embed`（可被不建 `State` 的工具/编辑器直接使用）；放在 `lua_cpp` 内
与 `lua.embed` 对等的位置，不依赖 VM/GC。若需共享标量格式，内部可复用现有数字/字符串工具。

### 3.1 数据模型

```cpp
enum class ValueKind : uint8_t { Nil, Bool, Integer, Number, String, Table };

class Value;   // 标量或 Table，可拷贝/比较

class Table {
public:
    // 位置部分保序；映射部分保插入序；重复键策略明确（后写覆盖或报错，由实现定一并测试）
    Value& at(std::string_view key);
    Value& at(std::int64_t index);
    // set / erase / append / insert / entries / array / length ...
};

struct EmitOptions {
    bool sort_keys = false;
    bool trailing_newline = true;
    // indent / header comment 等按需增补
};
```

### 3.2 源码入口

```cpp
// 仅数据字面量；失败返回带位置与原因的错误
std::expected<Value, DataError> parse_data_source(std::string_view source,
    std::string_view chunk_name = "<data>");

// 规范化写出；默认值通常序列化为 Lua table（顶层是否加 `return ` 由调用方/选项决定）
std::expected<std::string, DataError> emit_data_source(const Value& value,
    const EmitOptions& options = {});
```

### 3.3 与 `lua.embed` 的边界

- 数据模块不依赖 `lua.embed`；不是 `embed::LuaTable` 的替代品：
  `embed::LuaTable` 继续服务"脚本运行期返回的 VM 根表原始访问"；
- 需要从 VM 值取数据时提供显式深拷贝桥（`from_embed(const embed::LuaValue&)`），只拷贝标量
  与 table；遇到函数/userdata/线程等返回错误，不静默丢；
- 两个方向的转换都是一次性值拷贝，不跨 State 共享句柄。

---

## 4. 明确不做

- **不保留注释与源码格式**：不是 CST/格式保持式编辑器；没有"改一个字段只剩那个字段变化"
  的要求（值树编辑后整份 canonical 重写是本需求接受的语义）。
- **不解析/不执行任意 Lua**：不做表达式求值器、不做沙箱、不装载 `require`/函数/语句；
  任意 Lua 的求值仍归 `embed::State`。
- **不序列化函数、闭包、userdata、线程、元表/元方法语义**。
- **不做 table ↔ struct 自动反射**（`from_table<T>()` 仍不做；schema 校验由消费方负责）。
- **不替代字节码 dump**（`lua.dump` 与 `string.dump` 是另一条线）。
- **不负责脚本编辑**：`scripts/*.lua` 等逻辑源码始终是文本/外部编辑器的事，绝不走数据
  value 反序列化再写出。
- **不引入 inja/模板引擎**：模板生成新文件是上层工具职责；需要值时经本序列化器写值。

---

## 5. 第一消费者（RGL）的需求映射

RGL 编辑器项目层的典型操作：

```text
project.lua / scenes/main.lua / ...
  ── parse_data_source ──▶ 可变 Value/Table
  ── 宿主 schema 校验 + 修改字段（改 id/name、增删场景条目、改 cell_map 路径…）
  ── emit_data_source ──▶ 规范化写回（原子写由 RGL 自己做）
```

- 字段注释、合法值与默认值写在 RGL 的 C++ schema/读写代码里；
- 编辑器只写 pure data table；遇到作者手写的非数据 Lua（函数/表达式）应明确报错而不是覆盖；
- RGL 的 schema 专属 canonical writer（如 CellMap RLE 文档）可继续保留自有布局，但字符串
  转义、数字格式化应复用本模块的标量规则，避免两份格式漂移；
- 新建项目模板（`project.lua` / `scenes/main.lua`）可由内建 table 值构建后调用本序列化器
  写出，不再靠 `fmt` 手拼 Lua 字面量。

---

## 6. 验收判据（实现时落地）

1. **往返**：合法数据源码 → 解析 → 写出 → 再解析，两次值树逐字段相等（含空表、数组、
   嵌套、混合键、Unicode/控制字符字符串、整数极值、浮点边界、`-0.0`）。
2. **确定性**：同一值 + 同一选项两次写出逐字节相同；`sort_keys` 开关各自稳定且可区分。
3. **反向用例**：每个被拒输入（函数、调用、运算符、未定义标识、语句、深嵌套、超大源码、
   超多条目、坏转义、非法键）各有一条用例断言报错且位置/原因可归因；不能"看起来能解析"
   或静默输出空表。
4. **修改语义**：set/erase/append/insert 各自的成功与失败路径；失败不改变原值树；
   键不存在/类型不符点名路径；写入后再序列化再解析值仍相等。
5. **无 VM 依赖**：数据模型与 parse/emit 在未创建 `embed::State` 的进程里可编译运行；
   可选 embed 桥的正反用例（函数等不可表示值被拒）。
6. **RGL 消费面**：把新建项目骨架生成从手拼字符串迁到本模块（或至少一组等价对照），
   生成文件经 RGL 自身严格解析器读回与期望值相等。
7. **负对照/变异**：转义、数字往返、空表形态、上限检查、拒绝表达式的判据各有"摘掉必红"
   的变异测试（遵守本仓判据纪律）。
