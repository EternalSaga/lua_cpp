// lua.libs —— 标准库的**接口**：只放跨模块真要调用的名字。
//
// 为什么接口这么小（ADR-0013）：模块接口里的 `inline` 函数体是 BMI 的一部分，
// 而 BMI 一变，所有 `import lua.libs` 的 TU 全部重编。实测改一个函数体：
// vm_test.cpp 8.9s + vmdriver.cpp 7.0s = 15.9s，占 asan 全量的 76%，
// 而当时三个消费者实际只用到 open 与 alias_flat。后续按同一门槛增加了
// `external_lib()`、`traceback()`、`callmeta()`；**当前导出以本文件为准**。
// ⇒ **实现住在 src/lib/lua.libs.impl.cpp**。
//
// 实现是**模块实现单元**（`module lua.libs;`），不是普通 TU：Clang 22 不允许在
// 全局模块里定义模块接口声明的函数（实测报 "declaration of 'f' in the global
// module follows declaration in module m"），所以 git:docs/计划-模块接口实现分离.md 里的 Shape B 被推翻。
// CMake 侧它按**普通源文件**登记（target_sources PRIVATE），**不进**
// FILE_SET CXX_MODULES——CMake 4.3.4 会把 FILE_SET 里的实现单元当成接口单元，
// 报 "does not provide a module interface unit or partition"。
//
// 于是这里加东西的门槛是明确的：**只有驱动真的要从模块外调，才许进接口**。
// 标准库函数体不需要导出——它们只被 open() 自己注册进表。
module;
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>

export module lua.libs;

import lua.core;
import lua.obj;
import lua.state;

export namespace lua::libs {

/// 标准库的**位掩码**（ADR-0008 档位节第 2 条："档位差异只体现在开了哪些库，
/// 不体现为两台 VM"）。有了它，"外部用户脚本档"与"引擎内脚本档"就是同一台 VM
/// 的两次装配，而不是两条代码路径——后者才是要防的东西（两条路径早晚各长一半）。
///
/// **`coroutine` 不在这张表里**：它在 `load::open` → `vm::setup` 的
/// `register_coroutine_lib` 里与 base 桩一起装好，而 `libs::open` 是紧接着的
/// 第二步。所以协程库**对所有档都在**——ADR 的档位表也没要求去掉它（它不碰
/// 文件系统、不起进程、看不见别人的栈）。把它挪进来是纯粹的搬家，没有判据，
/// 这一刀不做。
enum class Lib : std::uint32_t {
  None = 0,
  Base = 1u << 0,
  Package = 1u << 1,
  Table = 1u << 2,
  Io = 1u << 3,
  Os = 1u << 4,
  String = 1u << 5,
  Math = 1u << 6,
  Utf8 = 1u << 7,
  Debug = 1u << 8,
  /// 控制 `Base` 里的 `dofile` / `loadfile` / `load`（以及 `load::open` 挂的
  /// 读盘/读 stdin/加载文本钩子）。外部档**不含这一位**，否则脚本可绕开宿主
  /// 白名单直接读盘/执行任意 chunk；引擎档（`All`）与显式 `External | Load`
  /// 保持既有行为。
  Load = 1u << 9,

  All = (1u << 10) - 1,
  /// 外部用户脚本档（ADR-0008 档位节）：不给 `io`/`os`/`debug`/`package`，
  /// 也不给 `Load`（`dofile`/`loadfile`/`load`）。
  /// **四样各有理由**：`io` 读写宿主文件系统；`os` 起子进程、读时钟（`os.time`
  /// 让脚本能测出自己被限流）；`debug` 能读**别的**脚本的栈与上值，还能改钩子
  /// （那正是指令预算不能挂在钩子上的原因）；`package` 能加载任意模块。
  External = Base | Table | String | Math | Utf8,
};

inline constexpr Lib operator|(Lib a, Lib b) {
  return static_cast<Lib>(static_cast<std::uint32_t>(a) |
                          static_cast<std::uint32_t>(b));
}
inline constexpr Lib operator&(Lib a, Lib b) {
  return static_cast<Lib>(static_cast<std::uint32_t>(a) &
                          static_cast<std::uint32_t>(b));
}
/// `set` 里有没有 `one`。`one` 必须是**单个位**：传组合（例如 `Lib::External`）
/// 得到的是"这些位全都设置了没有"，那不是调用方想要的判据。
inline constexpr bool has(Lib set, Lib one) { return (set & one) == one; }

/// 运行期读取外部档位（`External` 是枚举常量，会被探针插件编译期折叠；
/// 返回它能让变异只重编共享库时，探针经此函数看到新的枚举值）。
Lib external_lib() { return Lib::External; }

/// 装配 `which` 指定的那些标准库。
///
/// **装配顺序是固定的**，与 `which` 无关：base → package → table → io → os →
/// string → math → utf8 → debug。两条理由都承重：
/// ① base 必须最先——它建 `_G`/`_VERSION` 并登记 `loaded["_G"]`，后者是
///    `pushglobalfuncname` 的搜索面（"`pcall(print, …)` 报 `'print'` 而不是
///    `'_G.print'`"靠它）；
/// ② 顺序决定 loaded 表的哈希插入历史，而 `pairs` 顺序是可观测面（ADR-0009）。
///
/// **Base 不会被隐式补上**：只选 `Lib::String` 得到的就是只有 string 的 VM。
/// `Lib::All` 与 `Lib::External` 都含 Base，日常不需要关心这件事。
void open(state::VM& vm, Lib which);

/// 全开（引擎内脚本档，也是所有既有调用者的行为）。
void open(state::VM& vm);

/// 测试驱动专用：把某个库表的字段**复制**成扁平全局名（vmdiff 的语料与参考侧
/// runner 都用扁平名，两侧靠它对齐）。**VM 自己不提供扁平名**——参考没有。
void alias_flat(state::VM& vm, std::string_view libname,
                std::initializer_list<std::string_view> names);

// ---------------------------------------------------------------------------
// lauxlib 的两个**宿主侧**入口（ADR-0013 的门槛："只有驱动真的要从模块外调，
// 才许进接口"——这两个的驱动是 `luacpp` 的 msghandler，见 src/main.cpp）。
// 标准库那 250 多个函数没有一个需要导出，这两个不是库函数，是 lauxlib。
// ---------------------------------------------------------------------------

/// `luaL_traceback(L, L, lua_tostring(L, 1), level)` 的对应物。**不推帧**：
/// 从错误处理器里经 try_call 调 `debug.traceback` 会多一层 C 帧，回溯顶部就多
/// 一行 `[C]: in ?`（实测）。参考的 lua.c 用的也是 lauxlib 这一个，不是
/// db_traceback。`msg` 按参考 `lua_tostring` 的语义处理：串直接用、数字强转、
/// 其余不出消息行。
void traceback(state::VM& vm, std::string& out, const Value& msg,
               int level);

/// `luaL_callmeta(L, idx, name)` 的对应物：有元方法就调，结果放 out，返回是否
/// 调了。**不判结果类型**（参考的 msghandler 自己判是不是串）。
bool callmeta(state::VM& vm, const Value& v, std::string_view name,
              Value& out);

/// `luaL_tolstring` 的对应物：把值转成串（走 `__tostring`、`__name`、数字强转、
/// 其余回落到 `类型: 0x…`）。**REPL 打印结果的唯一入口**——参考的 `l_print`
/// 用的也是 lauxlib 这一个，**不是全局 `tostring`**：后者脚本能重定义，而
/// REPL 的输出不该被用户的同名函数劫持。
/// **可能 raise**（`__tostring` 自己报错），调用方负责在保护边界内调它。
/// 返回的 `Value` 一定是字符串（`tt::VSHRSTR`），调用方用 `string_view_of` 读。
Value tostring(state::VM& vm, const Value& v);

}  // namespace lua::libs
