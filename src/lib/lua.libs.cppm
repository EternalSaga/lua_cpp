// lua.libs —— 标准库的**接口**：只有两个名字。
//
// 为什么接口这么小（ADR-0013）：模块接口里的 `inline` 函数体是 BMI 的一部分，
// 而 BMI 一变，所有 `import lua.libs` 的 TU 全部重编。实测改一个函数体：
// vm_test.cpp 8.9s + vmdriver.cpp 7.0s = 15.9s，占 asan 全量的 76%，
// 而那三个消费者实际只用到 open 与 alias_flat。
// ⇒ **实现住在 src/lib/lua.libs.impl.cpp**。
//
// 实现是**模块实现单元**（`module lua.libs;`），不是普通 TU：Clang 22 不允许在
// 全局模块里定义模块接口声明的函数（实测报 "declaration of 'f' in the global
// module follows declaration in module m"），所以计划里的 Shape B 被推翻。
// CMake 侧它按**普通源文件**登记（target_sources PRIVATE），**不进**
// FILE_SET CXX_MODULES——CMake 4.3.4 会把 FILE_SET 里的实现单元当成接口单元，
// 报 "does not provide a module interface unit or partition"。
//
// 于是这里加东西的门槛是明确的：**只有驱动真的要从模块外调，才许进接口**。
// 标准库的 250 多个函数没有一个需要——它们只被 open() 自己注册进表。
module;
#include <initializer_list>
#include <string>
#include <string_view>

export module lua.libs;

import lua.core;
import lua.obj;
import lua.state;

export namespace lua::libs {

/// 装配全部标准库。顺序照参考的 luaL_openlibs（base, package, table, io, os,
/// string, math, utf8, debug）——顺序进版本库的理由见实现里的注释：它决定
/// loaded 表的哈希插入历史，而 pairs 顺序是可观测面（ADR-0009）。现状缺
/// io/os 两档，其余已接上；后续波次补进实现文件。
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

}  // namespace lua::libs
