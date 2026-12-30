# FFI 方言手册 —— 裁决、用法、坑、缺口

面向"要嵌这套解释器的 C++ 作者"。决策的**论证过程**在 `docs/adr/0015-*.md`，
这份讲**怎么用、什么会咬人、哪些坑还没填**。

> 本文所有可观察行为都是**实测**的（探针 `/tmp/opencode/ffidoc/probe.cpp`，
> 一次性程序，不入库），除非某条明说是推断。测不出来的一律标"未验"。
> **例外（而且是更好的一种）**：§10 的类型表数值与坑表由**入库的工具**现量
> （`tools/ffi/reconcile.py` + `tests/ffi_shapes/`），谁都能复跑。

---

## 1. 这层是什么，不是什么

两条通道，方向相反、约束也相反：

| 通道 | 方向 | 用来做什么 | 频率 | 关键指标 |
|---|---|---|---|---|
| **脚本通道** | 双向 | 复杂但不常跑的逻辑 | 低 | 鲁棒性：不崩、错误可诊断 |
| **加速通道** | Lua → C++ | 每帧的批量更新（整个 EnTT 的 `for` 在 C++ 里跑完，Lua 只调一次） | 每帧 1 次 | 每**元素**成本；跨界次数必须是 O(系统数) |

**批量 kernel 由 C++ 写死。** 不把表达式/闭包传给通用 kernel —— 那会让逐元素回到
Lua，性能当场消失。

实测单价（`spikes/m7/ffi_bench.cpp`，-O2，本机）：`lua→lua ≈ 78 ns`、
`cpp→lua ≈ 64 ns`、`lua→cpp ≈ 92 ns`。**方向是对称的**，所以"零开销回调"省不掉
Lua 侧解释器本身：逐实体跨界 10⁴ 元素是 1 ms 起步，而同一件事在 C++ 里跑完整个
view 是每帧 **0.018–0.025 ms**（`spikes/m7/ecs_host.cpp`）。差两个数量级，不是
差常数。

> ⚠️ 这三个数是**会漂的**（同一台机器不同时间差 20% 以上，且它是秒级墙钟测量），
> 所以它不进 `./test.sh`。**别把它当判据用**，只用来判断"这个方案差几个数量级"。

**表永不跨界。** 隐式 table↔struct 转换整个不存在（不是"慢"，是没有）。

---

## 2. 装配：宿主只拿得到 `embed::State`

```cpp
#include <cstdint>
import lua.embed;              // ← 宿主只许 import 这一个

using namespace lua;
using ffi::Borrowed;

struct Vec3 { float x, y, z; };
struct Transform { float x, y, z; };
static std::vector<Transform> g_pool;

static ffi::Result<Borrowed<Transform>, Err> transform_of(Ent e) { /* … */ }

int main() {
  embed::State st;                                  // 拥有 Collector + VM
  st.Scalar<Ent>("entity");                         // 强类型标量
  st.Aggregate<Vec3>("Vec3")                        // 聚合体：名与偏移都来自成员指针
      .Field<&Vec3::x>().Field<&Vec3::y>().Field<&Vec3::z>();
  st.Borrowable<Transform>("Transform")
      .Field<&Transform::x>();
  st.Extern("transform_of", &transform_of);
  st.Extern("compact", &compact, {.invalidates_borrows = true});   // 契约 B

  auto r = st.run(src, "@main.lua");                // 只有值通道
  if (!r.ok) std::fprintf(stderr, "%s\n", r.message.c_str());
}
```

**为什么不是 `VM`**：本方言的错误就是 C++ 异常（`Raise`）。实测宿主帧标
`noexcept` 时，Lua 里一个普通 `error()` 直接 `std::terminate`。所以宿主可见的
入口**必须只有值通道**，而"拿不到 `VM`"是唯一拦得住的做法（private + friend
在 C++20 modules 下**不给授权且不报诊断**，实测过，别再试）。

**这条限制本身是判据**：宿主验收程序 `spikes/m7/ffi_host.cpp` 只许
`import lua.embed`，于是**它编得过 = 窄接口够用；编不过 = 漏了东西**。机器检查
在 `tools/hostsurface.py`（三条负对照，其中一条是"真实目录必须扫得到验收程序"
—— 一个什么都没扫的检查器是满分选手）。

---

## 3. 类型映射：编译期拦什么、注册期炸什么

| C++ 签名里出现 | Lua 侧 | 何时检查 |
|---|---|---|
| `std::int64_t` `double` `bool` `std::string_view` | 原生 number/boolean/string | 编译期 |
| `enum class`（**已注册**） | 强类型标量 | 编译期判形状，**注册期**查有没有 `Scalar<T>` |
| 平凡可复制 ≤16B 的 class/struct（**已注册**） | 聚合体（按值） | 同上 |
| `Borrowed<T>`（**已注册**） | 借用句柄 | 同上 |
| `Result<T,E>` / `Result<void,E>` | 成功 1 值；失败 `(nil, code)` | 编译期（`E` 必须是枚举） |
| `void` 返回 | 0 个返回值 | 编译期 |
| `int` `short` `float` `char` 裸指针 `std::string` | **编不过** | 编译期 `static_assert` |

**注册期炸**（`abort`）：签名里出现"形状合法但没注册"的类型（比如用了没
`Scalar` 过的枚举），或短名重复注册。理由：静默退化成"任何外部值都能过"比编译
不过更糟。

> **踩过的坑**：`int` 曾经**能过编译期**（它平凡可复制且 ≤16B，被当成合法聚合体），
> 到运行期注册时才 abort，消息是 mangled 的 `typeid=i`。写 `int` 而不是 `int64_t`
> 恰是最容易犯的错。现在聚合体那一支显式排除算术类型与指针。判据：
> `tools/ffisigcheck.py`（23 格，其中 **9 格是"必须编过"** —— 编译失败类测试没有
> 这几格就是假的；带上下文与无上下文 extern 的正反形态也在这 23 格内）。

**注册顺序承重**：字段/参数/返回值用到的类型必须**先注册**。`Body` 的 `pos`
字段是 `Vec3` ⇒ `Vec3` 必须先 `Aggregate`。没先注册就当场 abort，不会静默给出
一个没有身份的值。

---

## 4. 四类值的语义对照（实测）

| | 原始值 | 强类型标量 | 聚合体 | 借用 |
|---|---|---|---|---|
| 例子 | `7` `1.5` `true` `"s"` | `entity:7` | `Vec3:0000803f…` | `Transform(borrowed)` |
| `type()` | `number`/`string`/… | **短名**（`entity`） | **短名**（`Vec3`） | **短名**（`Transform`） |
| `tostring()` | 原生 | `entity:7` | `Vec3:<有效字节的 hex>` | `Transform(borrowed)` |
| `==` 同类型同值 | 原生 | `true` | `true`（按字节） | `true`（**按指向的对象**） |
| `== 同值的原生值` | — | **`false`** | `false` | `false` |
| 能做表键 | ✓ | **✓** | **✗** `table index is a 'Vec3' value` | **✗** `table index is a borrowed 'Transform' value` |
| 字段可写 | — | 无字段 | **✗**（见 §5） | **✓** 原地改宿主对象 |
| `== nil`（宿主返回空句柄时） | — | — | — | **`false`** ★ 见 §6.1 |
| 生命周期 | Lua 的 | Lua 的（是**值**） | Lua 的（是**值**） | **宿主的**（epoch 管） |
| `getmetatable()` | `nil` | **`nil`** | 共享元表 | 共享元表 |

三条值得单独说的：

- **`type()` 返回注册的短名，这是方言偏差**（参考只有 `number`/`string`/`table`/…
  八种）。已记进 `DIALECT.md §4`。副作用：`type(x) == "table"` 之类的脚本写法
  对外部值不成立。
- **短名全局唯一**（重名注册直接 abort）。理由：允许重名就等于让行为取决于插件
  加载顺序。
- **借用按"指向哪个对象"比，不按句柄本身比**（实测）：同一对象的两个借用 `==`
  为 **true**、`rawequal` 也为 true；不同对象为 false；**两个空借用之间为 true**
  （它们都指向"无"）；空借用与有效借用为 false；借用与聚合体永远 false（种类不同）。
- ★ **`if b then` 对 `Borrowed<T>` 恒真**，因为空借用不是 nil（就在上面那张表里）。
  脚本作者的第一反应一定是 `local b = transform_of(e)` 然后 `if b then … end`——
  **那个 else 永远进不去**。而 Lua 侧**没有任何 `is_null(b)` 原语**：要么碰一次
  字段接住错误（丑且慢），要么宿主另开一个谓词。**推荐改成
  `Result<Borrowed<T>, E>` 的最硬理由就在这**：失败给 `nil, code`，于是
  `if b then` 自然正确，零新机制。比"错误码可嵌套"那条理由硬得多。
- **聚合体与借用都不能做表键。** 聚合体按字节相等，而 C++ 的 padding 字节不参与
  逻辑相等 —— 让"能不能做键"取决于结构体有没有洞，是拿语义换便利。要按身份存
  就用强类型标量（`entity`）做键。
- **第五类：VM 拥有的对象**（`OwnedType<T>` / `Owned<T>` / `close`）见 §6.2。
  `type()` 是短名，`tostring` 是 `T(owned)`，不可做表键；与借用的区别只有
  生命周期（GC + close），方法与字段访问的脚本写法相同。

---

## 5. 字段访问：按值不可改

```lua
local b = transform_of(e)      -- 借用
b.x = 5                        -- ✅ 原地改宿主对象
local v = b.pos                -- 聚合体字段读出来是**副本**
v.x = 9                        -- ❌ cannot assign to field 'x' of a 'Vec3'
                               --    value (it is a copy; take a borrow or use set_*)
b.nope = 1                     -- ❌ cannot assign to undeclared field 'nope' …
b.nope                         -- ✅ nil（读未知字段与表一致）
```

**为什么按值不可改**：`v` 是个 12 字节的值（`sizeof(Vec3)`，实测；整个 payload
只有 16 字节），它可能躺在局部槽里（改了看得见）、
也可能刚从表字段拷出来（改了没人看见）—— 同一个表达式两种结果，是静默 bug 的
温床。而且**这和 C++ 是同一条规则**：`get_vec3().x = 5` 在 C++ 里也编译不过
（prvalue 不能当左值）。要改就整体写回：`b.pos = make_vec3(...)`。

**名与偏移都不手抄**：`.Field<&Vec3::x>()` 的名字从**成员指针**推出来（编译期
`__PRETTY_FUNCTION__`），偏移也是成员指针算的。
⇒ 宿主改字段名，老名字的成员指针不存在 ⇒ **编不过**，不是运行期静默 nil
（`.Field("x", &T::x)` 那个旧写法有这个毛病，已废弃）。
想给脚本换名字用 `.FieldAs<&T::x>("health")` —— 那是**故意的改名**，与"抄错"在
代码上长得不一样；推导本身有编译期自检（换编译器导致解析错会**编不过**）。

**数量覆盖分两条路**：生成的类型表（`tools/ffi/apigen.py fields`）由 AST 生成、
闸里逐字节比对，宿主加字段而不重生成会红；手写注册（如 `vecmath`）靠
`tools/ffi/reconcile.py` 的对账抓（§10）。

**首访/未命中时**每次字段访问是一次元方法调用（`t.pos.x` 是两次）。实测
（-O2 干净构建，三轮一致，已扣掉空循环基线 ~23 ns）：**一次字段读净成本
≈ 102–106 ns**，而 `local p = b.x` 与 `acc = acc + b.x` 只差不到 3 ns ⇒
钱花在元方法，不在值拷贝。与 §1 的一次 `lua→cpp` 调用（~92 ns）同阶，
合理：一次字段读就是"一次 C 调用 + 一次 memcpy"。

> **2026-11-18：内联缓存已落地**（PLAN §0.2m）。同一个 `t.x` 访问点第二次
> 执行时只做类型 id + 元表守卫 + 固定偏移读，不再进 C 调用。实测（A/B 交替）：
> 顶层 local 读 **89.7 → 10.9 ns**、闭包捕获（`GETTABUP`）**101.3 → 18.1 ns**、
> 写 **86.9 → 10.7 ns**、`b.pos.x` 嵌套读 **194 → 37.7 ns**。命中后的外部字段
> 读已经和 Lua 表字段同量级。上面那段 102–106 ns 现在描述的是**首访/未命中**
> （以及 `__index`/`__newindex` 被脚本改过后的回退路径）。

> 这个数**会漂**（同一台机器不同时间差 20% 以上，且是秒级墙钟测量），所以它
> **不进 `./test.sh`**。它只用来回答"差几个数量级"：一个实体读 3 个字段 ≈ 0.3 µs，
> 10⁴ 个实体就是 3 ms/帧，而同一件事在 C++ 里跑完整个 view 是 0.018–0.025 ms。
> **逐字段读打不过批量 kernel**；内联缓存只能改系数，改不了量级。所以它排在
> "有真实消费者之后"（§9）。

---

## 6. 生命周期：借用与 epoch

`Borrowed<T>` 的语义是"**C++ 拥有对象，脚本只是引用**"。Lua 没有类型系统能阻止
你把它存下来，所以那一半由**运行期 epoch** 补上：

```lua
local t = transform_of(e)
local v = t.x                  -- ✅
-- …… 回宿主一次（跑下一个 chunk、或宿主调进 Lua）……
local w = t.x                  -- ❌ attempt to read a stale 'Transform' borrow
```

- **epoch 在"从宿主进入顶层 Lua"时推进**（没有活的 CallInfo 时）。所以借用的
  有效期就是"这一次宿主调用之内"。
- **契约 B**：会毁掉对象的宿主函数必须声明 `{.invalidates_borrows = true}`，
  FFI 在它返回后推 epoch。**抛异常也算毁对象**（"改了一半"比"改完了"更危险）。
- **为什么是全局 epoch 而不是每对象世代号**：全局 epoch 只在"回宿主"时推进，
  不要求每次借用查表；世代号需要一张句柄表，而那张表本身要么进 GC（多一轮标根）
  要么自己管生命周期（多一处悬垂）。**触发条件写进 ADR 了**：真出现"跨帧的引擎
  引用"时再换。

### 6.1 空借用是个合法值，它不是 nil

`Borrowed<T>{nullptr}` 是宿主表达"这里没有对象"的**合法**方式。实测它的可观察面：

```
of(mk(99)) == nil      → false          -- 它不是 nil
type(of(mk(99)))       → Transform      -- 它有自己的类型
of(mk(99)).x           → 报错（见下）
of(mk(99)).nope        → nil            -- 未知字段不碰基址，照表的样子回 nil
```

字段读写都会得到一条带位置的 Lua 错误：

```
probe:8: attempt to read field 'x' of a null 'Transform' borrow (the host returned no object)
probe:9: attempt to write field 'x' of a null 'Transform' borrow (the host returned no object)
```

> **这一格是写这份文档时探出来的 bug**（原文登记过：改之前它是 **SIGSEGV**，
> 259 条负对照一条都没照到，因为没有任何探针走过"宿主返回 nullptr"这条路）。
> 已修，两条负对照在册：`extern-null-borrow-deref`（摘掉判空 ⇒ asan 报
> `SEGV on unknown address 0x…10`）、`extern-field-error-loses-position`。

**边界要说清**：FFI 只保证**自己不替宿主解引用空指针**。把空借用**当参数传给**
宿主函数**不拦**——那是宿主的契约（它自己返回过 `nullptr` 就知道会有，签名收
`Borrowed<T>` 就能 `if (!b)`）。在参数边界一律拒绝反而更糟：那会让"宿主函数
自己判空"这条路彻底走不了。

推荐写法仍然是：用 `Result<Borrowed<T>, E>` 表达失败（失败给 `nil, code`），
让"没有"在类型上就与"有一个空对象"区分开。

### 6.2 VM 拥有的对象：`OwnedType` / `Owned` / `close`

借用的对象由 C++ 拥有；如果对象是脚本 `new` 出来的，C++ 没有主人。第三档：

```cpp
class Widget : public lua::Object {          // 可选基类：虚析构
 public:
  explicit Widget(std::int64_t n) : n_(n) {}
  void inc() { ++n_; }
  std::int64_t get() const { return n_; }
  ~Widget() override = default;
 private:
  std::int64_t n_;
};

ffi::Owned<Widget> widget_new(std::int64_t n) {   // move-only owning 包装
  return ffi::Owned<Widget>(new Widget(n));
}

st.OwnedType<Widget>("Widget");                   // 注册 VM 拥有的类型
st.Extern("widget", &widget_new);                 // 构造
st.Method<&Widget::inc>("Widget", "inc");
st.Method<&Widget::get>("Widget", "get");
st.Close<Widget>("Widget");                       // 登记 w:close()
```

```lua
local w = widget(5)
w:inc()
w:close()                        -- 确定性释放；幂等
local ok = pcall(function() return w:get() end)
assert(not ok)                   -- close 之后方法报 "closed"，不是 UAF

do local r <close> = widget(7); assert(r:get() == 7) end  -- 作用域结束 close
local q = widget(9)              -- 不 close 也可以；GC 兜底 __gc
```

- `Owned<T>` 是**构造/返回**用的 move-only 包装；`Ret<Owned<T>>` 把指针交给
  UData 控制块（`{p, destroy<T>, closed}`），失败路径由 `~Owned` delete。
- `close` 与 `__gc` 共用同一个控制块，`closed` 保证 close + GC 不会 double-free。
  close 之后**句柄还在**（直到 GC 回收控制块），所以方法必须先查 `closed`。
- `Arg<Borrowed<T>>` 同时接受 borrow 与 owned：同一个 `w:inc()` 对两种所有权
  都成立。`OwnedRef<T>` 是给 `close` 这种要控制块的函数用的参数类型。
- `lua::Object` 是**可选**公共基类（虚析构）。有虚基类 ⇒ 非 standard-layout；
  这类对象用成员函数访问数据，`.Field<&T::x>()` 会 static_assert。
- 已知缺口：`shared`（C++/Lua 共主、引用计数）的细节见 §6.3；Owned 对象有
  虚基类时非 standard-layout，字段用方法访问。

### 6.3 C++/Lua 共主：`SharedType` / `Shared`

C++ 和 Lua **同时持有**一个对象时，用 shared 档：

```cpp
class Widget : public lua::SharedObject<Widget> {   // 可选：enable_shared_from_this + 标记
 public:
  explicit Widget(std::int64_t n);
  void inc();
  ~Widget();
};

ffi::Shared<Widget> widget_new(std::int64_t n) {
  return ffi::Shared<Widget>::make(n);   // std::make_shared
}

st.SharedType<Widget>("Widget");
st.Extern("widget", &widget_new);
st.Method<&Widget::inc>("Widget", "inc");
st.Close<Widget>("Widget");
```

```lua
local w = widget(5)
w:inc()
w:close()        -- 只释放 Lua 这一份；C++ 还持有则对象继续活
```

- `Ret<Shared<T>>` 把 `std::shared_ptr<T>` **复制**进 UData 控制块；C++ 侧自己的
  `shared_ptr` 不受影响。Lua 的 close/`__gc` 只 release 自己那份。
- `SharedRef<T>` 同时给宿主对象指针和一份 aliasing `shared_ptr`，宿主可以
  `keep(w.owner)` 留住它。
- **一个 box = 一个 Lua 引用**：`local a = w` 共用同一个控制块，所以
  `a:close()` 也会关掉 `w`。Lua 赋值不可拦截，这是必然结果。
- 推荐继承 `lua::SharedObject<T>`（`std::enable_shared_from_this` + 标记），
  避免 C++ 从裸指针再造第二个 `shared_ptr`（double free）。不强制，但强烈建议。
- `type()` 仍是短名；`tostring` 是 `T(shared)`；契约清单的 type 项有
  `"ownership":"shared"`。

**已知缺口（暂不做，2026-11-08 明确）**：

1. **C++ 对象内部持有 Lua 引用**：shared/owned 的控制块只 trace 自己的
   `shared_ptr`/对象指针，**看不见任意 C++ 成员里的 `lua::Value`/函数**。规范
   建议把 Lua 值放 UData 的 uservalue 或 registry；要真正支持任意成员，需要
   宿主提供 trace 钩子（或约定只经 FFI 暴露，不把 Lua 值塞进 C++ 对象）。
2. **`lua::SharedObject<T>` 不强制**：它是可选的 CRTP 基类，`SharedType<T>` 不会
   static_assert 你继承了它。忘了继承时“从裸指针再造第二个 shared_ptr”的
   double free 只能靠 C++ 审查/工具发现。
3. **别名共享一个 box**：`local a = w` 共用控制块，`a:close()` 会关掉 `w`。
   `close` 的语义是“关掉这个 Lua 句柄”，不是“只关一个变量”；Lua 赋值不可
   拦截，这是必然结果。


---

## 7. 三条错误通道，不是一个

| 来源 | 通道 | 脚本能恢复吗 |
|---|---|---|
| **声明可失败**：返回 `Result<T,E>` | **值**：成功 1 个值；失败 `(nil, code)` | ✅ 正常控制流，`pcall` 返回 **true** |
| **没声明却抛了**：`bad_alloc`、第三方库、构造失败 | **错误**：边界 catch-all 转成 Lua 错误，消息 `error in host function '<名>'` | ⚠️ 能 `pcall`，但引擎状态可能已改一半 |
| **契约违反**：类型没注册、短名重复、GC 不变式 | **abort**（进程没了） | ❌ 恢复 = 藏 bug |

### 7.1 `Result` 的用法与两个坑

```cpp
enum class Err : std::int32_t { none = 0, not_found = 1, pool_full = 2 };
using R = ffi::Result<std::int64_t, Err>;
static R acquire(std::int64_t n) {
  if (n <= 0) return R::fail(Err::not_found);
  return R::ok(n * 2);
}
static ffi::Result<void, Err> save(std::string_view p) { /* … */ }
```

```lua
local v, code = acquire(0)          -- v=nil, code 是强类型标量
if code == Err_not_found then … end

if save("x") then … end             -- Result<void> 成功返回 **true**
```

**坑 ①：`Result<void,E>` 成功必须返回 `true`，不是 0 个值。** 返回 0 个值时
`if not f() then` 在**成功**时也成立（0 个值在条件里是 nil）—— 能潜伏几个月、
评审也看不出来的那种 bug。就是 `os.remove`/`io.close` 的形状。判据两个方向都测。

**坑 ②：失败路径的返回值个数和成功不一样（1 vs 2）。** 所以这些都得验：
`select('#', f())`、尾调用展开、`table.pack(f()).n`（**本方言 0-based，第一个
返回值在 `[0]`**）、`f() or 默认值`、丢弃全部返回值。

**为什么错误载荷只能是枚举**：失败路径不许分配（异常源可能就是内存不足）。
`static_assert(std::is_enum_v<E>)` 拦 `std::string`。

**为什么不用 `last_error()` 侧通道**：侧通道必然带一个"什么时候失效"的问题
（粘住会读到上一次的、每次清就只能在刚失败后读），而"值就是返回值"的设计里根本
没有这个问题。附带好处：错误码不再是全局单槽，**能嵌套**（宿主 A 内部调 B 失败，
A 可以决定原样上抛还是换成自己的码）。判据：`local _, c1 = f(); local _, c2 = g()`
之后 `c1` 必须还是 `f` 的码。

### 7.2 宿主抛异常：边界会接住，但有代价

```
error in host function 'compact'
```

**这条消息没有 `文件:行:` 前缀** —— 因为抛出点不许分配（拼前缀要分配）。位置换
一种拿法：`xpcall(f, debug.traceback)` 里消息处理函数跑在抛出**之后**，栈还在，
回溯带位置。细节（`what()`）只写 stderr，不进 Lua 消息。

`catch (const Raise&)` 排在 `catch (...)` 之前：宿主回调 Lua 时报的是方言自己的
`Raise`，转成"宿主异常"就是把脚本的错误消息吞掉。

---

## 8. 坑清单（每条都踩到过）

| # | 现象 | 为什么 | 怎么办 |
|---|---|---|---|
| 1 | 宿主抛异常后解释器**看起来还在正常工作**，但错误位置指向别的函数、对象永不回收 | 调用帧存在 `std::vector` 里、手工 push/pop（不是 RAII），异常穿出去留下脏帧（实测帧数 0→3） | 已修：边界 catch-all 转成 `Raise` 重新抛，让既有保护边界做全套收尾。**宿主自己别接异常** |
| 2 | 宿主帧标 `noexcept` ⇒ Lua 里 `error()` 直接 `std::terminate` | 本方言的错误就是 C++ 异常 | 宿主只走 `embed::State`（拿不到异常通道） |
| 3 | `t.x` 报 `attempt to index a Transform value`，而 `getmetatable` 看着正常 | 外部类型的元表按 `type_id` 共享，不走 `mt[tt]` 那个槽 | 已修（`metatable_of` 加 TEXTERN 分支） |
| 4 | **`getmetatable(b).__index = nil` 之后，全程序该类型的字段读全废，而且不可恢复** | 元表是**每类型共享**的一张，脚本可写；`debug.setmetatable` 对外部值是**静默 no-op**（元表不在对象上，在 VM 注册表里） | 见 §9 第 3 条。**注意：参考的字符串元表是同一个洞**（两侧同一份脚本实测：清掉之后 `s:upper()`，参考报 `mt.lua:3: attempt to index a string value (local 's')`，本侧报同一句、只差 0-based 行号），所以不是我们引入的新问题 |
| 5 | 清掉 `__index` 之后 `b.x = 5` **仍然成功** | `__index`/`__newindex` 是元表里两个字段，只清一个 ⇒ 写还在改宿主对象、读已经读不到 | 同上。**这是最坏的组合：数据在变，读不回来** |
| 6 | 聚合体做表键报错 | 按字节相等 + padding 洞 | 用强类型标量做键 |
| 7 | `b.hp = 0.1` 存进去不是 0.1 | 宿主字段是 `float`，Lua 的 number 是 double | 宿主布局的事实，不是方言的错。要精确就用 `double` 字段 |
| 8 | 算字段偏移时 ubsan 报 `member access within null pointer` | 经典 `&((T*)nullptr->*m)` 杂技，而注册发生在启动期、asan 构建真跑它 | 已修：拿一块本地存储当基址，只算地址不读内容 |
| 9 | 聚合体相等判错 | 16 字节 payload 里没清零的**未初始化 padding** 参与按字节比较 | 已修：memcpy 前清零整个 payload |
| 10 | `select(2, f())` 拿到的是第三个值 | **本方言 `select` 是 0-based** | 用位置赋值 `local a, b = f()` 或 `select('#', …)` |
| 11 | 断言里裸读借用，报的是裸错误而不是我写的格号 | 借用若失效，`b.x` 自己就抛了，`assert` 拿不到条件值 | 读包在 `pcall` 里 |
| 12 | 借用失效的两种文案不一样 | 字段路径带类型名（`a stale 'Body' borrow`），参数路径不带（`got a stale borrow`） | 断言用**精确相等**，别拿一条的子串去匹配另一条 |
| 13 | **`if b then` 恒真**，"取不到对象"那个分支永远进不去 | 空借用**不是 nil**，而 Lua 侧没有 `is_null` 原语 | 用 `Result<Borrowed<T>,E>` 表达"没有"（失败给 `nil, code`），于是 `if b then` 自然正确 |
| 15 | 宿主给字段改名，脚本静默拿到 nil 字段 | 注册时的名字是**手抄**的字符串 | 已修：`.Field<&T::x>()` 从成员指针推名（§5） |
| 16 | 选了同址的两个别名，改一个另一个跟着变 | 同一块字节两个名字（`x` 与 `r` 都是 `float` 且在偏移 0） | 由 `tools/ffi/reconcile.py` 的"别名组恰好选一个 + 不许重叠"抓（§10） |
| 14 | 字段路径的报错**没有 `文件:行:` 前缀**（已修） | 那 14 条错误全传 `skip=2`，而 `pos_prefix` 数 CallInfo 时栈顶是 `__index`/`__newindex` 那个 **C 帧**（`is_c` ⇒ 返回空串）。`skip=1` 才是触发元方法的 Lua 那一行 | 已修成 `skip=1`，并由 `extern-field-error-loses-position` 钉住。**同文件的 `bad argument #N to 'f'` 一直是 `skip=1`**，所以这是漏了不是刻意 |

---

## 9. 缺口：现状、触发条件、要不要填

| # | 缺口 | 现状 | 触发条件 | 建议 |
|---|---|---|---|---|
| 1 | ~~空借用读字段 SIGSEGV~~ | **已修**：报 `attempt to read field 'x' of a null 'T' borrow …`（带位置），两条负对照在册 | 宿主返回 `Borrowed<T>{nullptr}` 且脚本用 `.字段` | 已填。宿主侧仍推荐 `Result<Borrowed<T>,E>` 表达"没有" |
| 2 | 契约 B 靠声明的自觉 | 声明了才推 epoch；**没有静态检查**去抓"函数体里有 `destroy`/`erase`/`remove` 却没标" | 有人忘记声明 ⇒ 静默读到别的实体的组件 | **要填**。形状照 RGL `tools/checks`：扫 extern 函数体。在那之前这是已知不安全面，不是安全状态 |
| 3 | 外部类型的共享元表脚本可改坏，且改坏不可恢复 | 可改、`debug.setmetatable` 静默 no-op | 脚本 `getmetatable(x).__index = …` | **不单独填**，纳入沙箱那一刀：`debug` 不开 + 考虑 `__metatable = false`（挡住 `getmetatable`，但 `debug.getmetatable` 仍绕得过 ⇒ 只是减速带）。**理由：参考的字符串元表同形，填它要一并填字符串** |
| 4 | `debug.setmetatable` 对外部值静默 no-op | 不报错、不生效 | 脚本对外部值调它 | **要填**：要么生效（那 `metatable_of` 得支持每对象元表），要么报错。静默 no-op 是最坏的一种 |
| 5 | `tostring(聚合体)` 打有效字节的 hex（`Vec3:0000803f0000004000004040`，24 个 hex 字符 = `sizeof(Vec3)` 的 12 字节） | 端序相关、对用户无意义、字段多的结构体不可读 | 任何 `print(v)` | **要填**：定成 `Vec3(x=1, y=2, z=3)` 之类（字段名现成，就在字段表里）。ADR 的开放项 #2 早就记了"稳定、不带地址"，但 hex 也不带地址，得把规格写死 |
| 6 | `tostring(借用)` 只有 `Transform(borrowed)`，没有身份 | 调试时看不出是哪个实体 | 排障 | 建议带宿主提供的身份：`Transform(entity 7)`，靠一个可选的 `tostring` 回调（宿主注册）。**未定** |
| 7 | ~~字段访问 ~200 ns/次（元方法）~~ | **已填（2026-11-18，内联缓存）**：首访/未命中仍走元方法，同一访问点命中后约 **10–20 ns**（顶层 local / 闭包捕获；见 §5 与 PLAN §0.2m）。守卫是"类型 id + 注册表代数 + `__index`/`__newindex` 仍是内建函数"；任何一条不成立就回退。 | 脚本里密集读字段 | 第三档"偏移进字节码"（~2ns）暂不做：边际只剩十几 ns，且要类型注解/重编/热重载决策 |
| 8 | ~~类型表由手写注册，字段名手抄~~ | **已填（§10.5）**：名字从成员指针推（§5）；`tools/ffi/apigen.py` 从 AST + 契约清单生成类型表注册码与 Lua stub，`apigen check` 闸内逐字节比对；手写类型表的布局/字段清单仍由 `tools/ffi/reconcile.py` 三方对账（§10） | 宿主改字段/加字段/改注册点而未重生成或对账 ⇒ 闸红；改名字段 ⇒ 编不过 | 所有权档仍是策略：`Aggregate`/`Boxed` 按尺寸自动，`Borrowable`/`Owned`/`Shared` 需手写（生成器不猜） |
| 9 | ~~插件（`.so` 自注册）未做~~ | **已填（ADR-0017）**：显式 opt-in 的 `import(id)` + resolver 返回 `ResolvedNativeModule` 才 `dlopen`；`kNativeAbiVersion` 预检 + `ExternInto(exports,...)` 挂表不污染 `_G`；独立构建 `lua_core` SHARED + `test_native_mod.so` | 宿主白名单内的同树编译原生模块；脚本仍不能 `package.loadlib`/按路径 `require` | 规范见 [规范-文件头与受控导入.md](规范-文件头与受控导入.md)。RGL 子项目默认静态 `lua_core`，启用运行期 `.so` 前须统一单份共享核心；`State` 存活期不卸载/不热重载（重开条件见 PLAN） |
| 10 | ~~宿主注册表没有机器可读清单 / 没有离线校验器~~ | **已填**：`State::dump_contract()` 从注册表现场生成 JSON；`tools/ffisigcheck.py` 编译期签名闭合（23 格/9 格必须编过）、`tools/fficontract.py` 清单自洽 + 脚本调用点校验、`tools/ffi/apigen.py` 生成类型表/注解 stub | 契约/签名/生成物漂移 | 闸内都在跑；工具各自有负对照（`--negctl`） |
| 11 | **Lua 侧没有判空借用的原语** | 只能碰字段接错误，或宿主另开谓词 | 任何返回 `Borrowed<T>` 的函数 + 脚本想写 `if 有对象 then` | **建议填，但先定形状**：要么每个类型注册一个显式宿主谓词，要么把"用 `Result<Borrowed<T>,E>` 表达没有"升格成**规范**（推荐这条：零新机制，`if b then` 自然正确）。定了就把 §6.1 的"推荐"改成"必须" |
| 12 | ~~事件通道（C++ 持有 Lua 回调）~~ | **已填**：`LuaFunction`（共用宿主根槽、State 析构后失效）+ `State::call`（类型化实参、零重解析、v1 顶层调用不可重入）；规范 → [规范-宿主回调与extern上下文.md](规范-宿主回调与extern上下文.md) | 宿主在帧与帧之间持有并调用 Lua 函数 | 不可重入/跨 State 均为值通道错误；需要重入或 C++ 对象持久持值时先按规范重开条件立判据 |
| 13 | ~~方法 / `close` 不在 `contract_json`~~ | **已填**：清单新增 `"methods"`（owner/name/arity/params/returns/error/…）；`fficontract` 按接收者类型查 `o:m()`，类型推不出来时只在同名方法签名唯一的情况下查 arity | 临时全局名已经 `pop_contract()` 弹掉 | 剩余：接收者经表/局部间接传递时仍推不出类型（与全局函数同一类盲区，保守跳过） |
| 14 | ~~`shared`（C++/Lua 共主、引用计数）没做~~ | **已填**：`SharedType<T>` / `Shared<T>` / `SharedRef<T>`；控制块里放 `shared_ptr`，close/`__gc` 只释放 Lua 那份 | C++ 和 Lua 同时持有一个对象 | 一个 box = 一个 Lua 引用；别名共享控制块，`a:close()` 会关掉 `w`（Lua 赋值不可拦截） |
| 15 | Owned 对象的字段偏移 | `.Field` 要求 standard-layout；`lua::Object` 有虚析构 ⇒ 不满足 | 想用 `w.x` 直接读写 Owned 对象的数据 | 用成员函数访问（`w:get()`/`w:set()`）；要做字段就得加 accessor thunk 档 |
| 16 | C++ 对象内部持有 Lua 引用 | shared/owned 的控制块只 trace 自己的 `shared_ptr`/对象指针；任意成员里的 `lua::Value`/函数 GC 看不见 | C++ 对象里塞 Lua 回调/值 | **暂不做**。规范：Lua 值放 UData uservalue 或 registry；要支持任意成员需宿主 trace 钩子 |
| 17 | `lua::SharedObject<T>` 不强制 | `SharedType<T>` 不会 static_assert 继承 | C++ 从裸指针再造一个 `shared_ptr` | 可选基类；忘继承的 double free 靠 C++ 审查/工具。**暂不做静态强制** |
| 18 | ~~extern 无宿主上下文~~ | **已填**：`Extern(name, C& ctx, fn)` 强类型上下文 + `Extern(name, void* ctx, fn)` 裸上下文（`State::Extern`/`ExternInto` 同形）；脚本可见签名与契约 `arity`/`params` 不含 context，清单标 `has_context`；规范 → [规范-宿主回调与extern上下文.md](规范-宿主回调与extern上下文.md) | extern 要操作宿主对象（`this`） | v1 只支持自由函数指针 `R(*)(C&, A...)`；成员函数指针/热重绑不在 v1，需要时写适配器或无捕获 lambda（加 `+`） |

---

## 10. 类型表：自动化的边界（三档）与对账

**先定边界再谈自动化**（2026-11-04 用户定："不想手抄，但对自动化到什么程度要把控
好——大部分情况下不会去绑特别复杂的模板库"）。所以"自动化"只承诺到平凡聚合体，
其余一律**显式拒绝并给原因码**，不猜、不静默跳过。

| 档 | 判据 | 人写什么 |
|---|---|---|
| 全自动 | 平凡聚合体：public、标准布局、字段是标量 / 已注册聚合体 / 指针 | 什么都不写 |
| 半自动 | **同型同址的别名**（`glm::vec3` 的 `x/r/s` 都是 `float` 且在偏移 0） | 选哪一套（`x/y/z`）；工具验三件事 |
| 拒绝 | 位域、**异型同址（类型双关）**、引用、const、柔性数组、多态、非平凡、packed、未实例化模板、解析不了的别名 | —— |

半自动那三件事：① 选的名字在 AST 里**存在**；② **每个别名组恰好选一个**（漏选
`y` = 脚本拿不到 `y`）；③ **选定的字段不许同址重叠**（选 `x` 又选 `r` = 同一块
字节两个名字，改一个另一个跟着变）。

注意**"匿名"本身不是拒绝理由**：`glm::vec3` 的字段就是三个匿名 union。判据落在
"同址成员的类型是否相同"——同型=别名（可选一套），异型=类型双关（`int` 与
`float` 叠着，拒绝）。

### 10.1 怎么跑

```bash
python3 tools/ffi/reconcile.py            # 语料 29 格 + 真实类型 glm::vec3，~1s
python3 tools/ffi/reconcile.py --negctl   # 自检 10 格：摘掉任一判据必须红
```

进了 `./test.sh quick` / `full`（缺 libclang 时**判红而不是跳过**——跑不了的网与
不存在的网在输出上一模一样）。

三方对账：

| 来源 | 是什么 | 谁给 |
|---|---|---|
| **A** | libclang 的 AST：名字、基类、位域宽度、按目标 ABI 算的偏移 | `tools/ffi/shape_dump.cpp` |
| **B** | **编译器自己**：`sizeof`/`alignof`/`offsetof`/`<type_traits>` 判定 | `reconcile.py` 现场生成的探针 |
| **E** | 期望表 `tests/ffi_shapes/*.expected.toml` | 人写，**数值来自 B 的现量** |

A 与 B 必须一致（AST 不可信时要能发现）；A∪B 推出的判定必须等于 E；语料与期望表
必须**双向覆盖**（新增形状没条目也红）。

### 10.2 加一个宿主类型（三步）

1. 写期望：`size_bytes`/`align_bytes`/`offset_bits`/`fields`；有别名就写
   `aliases` 分组。**数值从编译器现量**——对账要验的正是"AST 有没有跟编译器对不上"，
   期望再抄 AST 就成了实现的复述。
2. 类型放哪儿：语料形状进 `tests/ffi_shapes/shapes.hpp`；真实第三方类型单独一个
   `xxx.hpp`（照 `glm_vec3.hpp`，注意里面那行 `sizeof` 是**强制实例化**用的）。
   **活样本**：`src/math/lua.vecmath.cppm` 的 `Vec3` 注册（半自动档：选 `x/y/z`）
   ↔ `tests/ffi_shapes/glm_vec3.hpp` + `glm.expected.toml`（对账输入）。
3. `reconcile.py` 的 `jobs` 加一路；真实类型走 `--type=NAME`。

### 10.3 实测坑表（这些是写工具时才撞出来的，读代码读不出来）

| # | 现象 | 为什么 | 怎么办 |
|---|---|---|---|
| 1 | `clang -Xclang -ast-dump=json` 里**没有基类** | 实测 `struct D : B` 的 `grep -c CXXBaseSpecifier` = 0（clang 21/22，JSON 与文本 dump 都一样） | 用 libclang 游标（它看得见 `CXX base class specifier`）。语料 `Derived` 钉它，负对照 N4 钉"不摊平基类必须红" |
| 2 | typedef 的 `getSizeOf` **恒 0，且不带错误码** | 连 `using A = Empty;`（`sizeof==1`）也报 0 | 走 `clang_getCanonicalType`；语料 `AliasOfEmpty` / `Vec2F` 两格 |
| 3 | 游标遍历看不见 `vec<3,float,defaultp>` | 实例化不是"声明" | `--type=NAME`：canonical + `clang_Type_visitFields` / `clang_visitCXXBaseClasses`（按**类型**工作） |
| 4 | 只写 `glm::vec3 keep();` 时布局是 Incomplete（-2） | 声明一个返回类型**不实例化**模板 | 夹具里写 `sizeof`（`glm_vec3.hpp` 的 `static_assert` 顺带钉住 12 字节） |
| 5 | **结构化绑定数不了字段** | `glm::vec3` 含匿名成员，绑定不合法（"cannot bind … because it has an anonymous union member"） | 字段数只能靠 AST；别指望 C++ 侧反射 |
| 6 | 位域宽度、匿名成员的注入名：AST JSON 里都没有 | JSON 不写 `width`，也不写注入名 | 用 `clang_getFieldDeclBitWidth`、`clang_Type_getOffsetOf(父类型, 注入名)` |
| 7 | clang 22 里 `clang_Type_getNumFields`、`clang_Cursor_getNumAnnotations` **已不存在** | libclang 的 C API 在漂移（注解那两个历史上也只对 Objective-C 有效） | 别把语义放在 `__attribute__((annotate))` 上（见 10.4） |

### 10.4 为什么不用 C++ 的"注解"传语义

`__attribute__((annotate("…")))` 是 C++ 里唯一的自定义载荷，但三条实测堵死它：
libclang **没有 API 读**（clang 21/22 连符号都没有）；AST JSON 里只有位置、**没有
字符串**，而且宏展开后位置指向**宏定义**那一行（两个不同函数指向同一处）；字符串
没有类型检查，拼错不响。

⇒ 语义放**类型**（`Borrowed<T>`/`Result<T,E>`/强类型标量）与 **traits 特化**
（编译期 `static_assert` 可查、改名会失配），annotate 只当"能 grep 的注释"。

### 10.5 生成器（`tools/ffi/apigen.py`）：生成事实，策略留人

手抄的字段表与 `---@param` 注解由 `apigen` 从 **C++ AST + 运行时契约清单**生成
（入口与生成物见仓库根 `README.md`「生成物」）：

- `fields`：从 AST 生成类型表注册代码（`Aggregate`/`Boxed` 按尺寸推导；非平凡
  类型在生成物的 `static_assert` 上编不过，需手写 `Borrowable`/`Owned`/`Shared`）；
- `stub`：Lua 注解 stub，语义（名字/arity/返回值/可失败/所有权/`has_context`）
  来自 `<producer> --dump-contract`，参数名来自 AST（`tools/ffi/sig_dump.cpp`）；
- `check`：闸内重新生成两份并逐字节比对，缺 `sig_dump`（libclang）判红不跳过；
- `--negctl`：工具自己的负对照。

**策略仍在人手里**：暴露哪些函数/脚本侧名字由注册点与 `/// @lua name` 定；
`/// @ffi skip` 让类型/函数不进生成物。生成器不倒推布局、不猜所有权档。

### 10.6 改了 FFI 之后，跑哪些判据

| 判据 | 管什么 | 在哪 |
|---|---|---|
| `tools/ffi/reconcile.py` | 宿主结构体的**形状/布局/字段清单**（含真实 `glm::vec3`） | `./test.sh quick` / `full` |
| `build/ffi_host` | 运行时语义：参数形状、借用 epoch、预算、帽、`<close>` | `./test.sh quick`（直接跑）＋ negctl 的 `ffi-host` 探针 |
| `tools/ffisigcheck.py` | 宿主**签名**与声明的一致性（C++ 侧那份） | `./test.sh quick` |
| `tools/fficontract.py` | 契约清单自洽 + **脚本调用点**（实参个数、字面量冒充外部类型） | `./test.sh quick` / `full` |
| `tools/ffi/apigen.py check` | 类型表注册码与 Lua stub 重新生成后逐字节一致 | `./test.sh quick` / `full` |
| `tests/m7/external_acceptance.sh` | 四件隔离（白名单库 / 严格全局 / 帽 / 预算）下跑通外部脚本 | `./test.sh quick` / `full` |
| `tools/hostsurface.py` | 宿主只 `import lua.embed`（窄接口够不够用） | `./test.sh check` |
| `tools/reftable/iodiff.py` | userdata 四条机制（`__index`/`__close`/`__gc`/`__tostring`） | 差分网（quick / full） |

### 10.7 闭环现状

`generated_api` 这条参考产线已经把三侧接通：运行时契约清单（`--dump-contract`）
+ C++ AST（`sig_dump`）→ 生成的类型表注册码与 Lua stub，`apigen check` 在闸里
逐字节比对；`generated_api` 程序本身跑端到端脚本验收，证明生成物可用而不是
只比字符串。另有 `reconcile.py` 覆盖手写形状/真实类型（`glm::vec3`）的
AST ↔ 编译器 ↔ 期望表三方对账。未纳入自动生成的宿主（如 `vecmath_bench` 的
手写注册）仍按 §10.1 的三人对账与运行时判据覆盖；要让某个 producer 进入生成
闭环，它必须能 `--dump-contract`，并在头文件标注 `/// @lua` / `/// @ffi skip`。

---

## 11. 一页速查

```cpp
// 装配
embed::State st;
st.Scalar<MyEnum>("name");            // 强类型标量：可做键、参与 ==
st.Aggregate<T>("name").Field<&T::f>();      // 按值、不可改字段、不可做键
st.Boxed<T>("name");                         // >16B 平凡值：VM 拥有、不可变
st.Borrowable<T>("name").Field<&T::f>();     // 可改字段、跨宿主调用即过期
st.OwnedType<T>("name");                     // VM 拥有 + close/__gc
st.SharedType<T>("name");                    // C++/Lua 共主（shared_ptr）
st.Method<&T::f>("name", "f");               // 成员函数：w:f()
st.Close<T>("name");                         // 给 OwnedType 登记 w:close()
// 改名：.FieldAs<&T::f>("health")   —— 故意的改名，与"抄错"不同
st.Extern("fn", &fn, {.invalidates_borrows = true});   // 会毁对象就标
st.Extern("new_T", &make_T);                 // 返回 ffi::Owned<T>

// 失败：返回码，不抛异常
ffi::Result<T, E>          // 成功 1 值 / 失败 (nil, code)
ffi::Result<void, E>       // 成功 true   / 失败 (nil, code)
```

```bash
# 类型表对账：AST ↔ 编译器 ↔ 期望表（宿主结构体有没有变）
python3 tools/ffi/reconcile.py           # 30 格，~1s，进了 ./test.sh quick/full
python3 tools/ffi/reconcile.py --negctl  # 自检 10 格：摘掉任一判据必须红
```

```lua
local v, code = f()        -- 声明可失败：code 是强类型标量
if v == nil and code == ERR_x then … end
b.field = 1                -- ✅ 借用；❌ 聚合体（it is a copy）
-- ⚠ 宿主返回 Borrowed<T> 时 `if b then` 恒真（空借用不是 nil）；
--    要能判"没有"，让宿主返回 Result<Borrowed<T>,E>
t.x                        -- 未知字段读 = nil；写 = 报错
-- 别存借用跨帧用：会 stale 报错，这是设计而不是 bug

local w = widget(5)        -- OwnedType：VM 拥有
w:close()                  -- 幂等；close 之后方法报错而不是 UAF
do local r <close> = widget(7) end   -- 作用域结束 close
-- 不 close 的对象由 __gc 兜底
```
