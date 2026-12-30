// luacpp —— 两个模式在一个二进制里（M7，PLAN §4 的"CLI（REPL、参数处理）"）。
//
//   luacpp [-l|-ll|-o out] [--lua55-compat] file...      编译模式（luac 形状，M4b）
//   luacpp [options] [script [args...]]                  运行模式（lua 形状，M7）
//
// **模式判定**：出现 `-l` / `-ll` / `-o` 就是编译模式（`codediff`/`dumpdiff` 依赖
// 它，一字不改）；否则是运行模式。`--run` 强制运行模式，`--compile` 强制编译模式。
//
// **旗标撞车已经解决**（第十二刀）：`-l` 归**运行模式**（参考的 `lua -l mod`
// 是 require，官方 main.lua 有 5 格用它），编译模式改由 `-ll` 或 `-o` 选定。
// `-ll` 是我们自己的旗标（参考 luac 写 `-l -l`），没有冲突。实测 codediff /
// dumpdiff 每一次编译模式调用都带 `-ll` 或 `-o`，所以**两个网一字未改**。
// 代价：`luacpp -l foo.lua` 现在是"require 模块 foo.lua 然后跑 stdin"，
// 与参考的 `lua -l foo.lua` 同形 —— 撞车的另一方（旧写法）会去 require 一个
// 不存在的模块，报错明确，不会安静产出错的东西。
//
// 运行模式刻意**还没做**的两件事（做了的都在 `clidiff` 那张网里）：
//   · `-i` 的 REPL 本体（`=` 前缀、`LUA_NO_EDITOR`、提示符、EOF 语义）。
//     旗标本身已接：`-i` 按参考的顺序在**脚本跑完之后**才报错，且参考的
//     `-i` 蕴含 `-v`（lua.c:331 那个 FALLTHROUGH），这条也照了。
//   · SIGINT → "interrupted!"（要装信号处理器 + 钩子）。
//
// 已经做完的（第十二刀）：`-E`（registry 的 LUA_NOENV，**只**拦 loadlib 取路径
// 那一处，`os.getenv` 不受影响 —— 参考同规）、`LUA_INIT`/`LUA_INIT_5_5`
// （含 `@file`）、`LUA_PATH`/`LUA_CPATH` 及其 `_5_5` 变体与 `;;` 展开、
// `-l mod` 与 `-l g=mod`（含 `LUA_IGMARK` 的 `-` 后缀规则）。
//
// 错误渲染：`<argv[0]>: <消息>`，消息由 msghandler 换成带栈回溯的形式 —— 与参考
// `lua.c` 的 `msghandler` + `handle_message` 同构。行号 0-based（方言）。
#include <cerrno>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <atomic>
#include <iterator>
#include <set>
#include <string>
#include <unistd.h>
#include <vector>

import lua.core;
import lua.err;
import lua.obj;
import lua.gc;
import lua.state;
import lua.vm;
import lua.load;
import lua.libs;
import lua.parse;
import lua.ast;
import lua.proto;
import lua.dump;
import lua.vecmath;

using namespace lua;

namespace {

// ============================ 两个模式共用的部分 ============================

const char* g_prog = "luacpp";

/// 参考的 `l_message(errmsg, msg)`：有 progname 就带前缀，没有就裸打
/// （交互式模式下 progname 会被置 NULL，于是错误不带前缀）。
void message(const char* what) {
  if (what == nullptr) return;
  if (g_prog != nullptr)
    std::fprintf(stderr, "%s: %s\n", g_prog, what);
  else
    std::fprintf(stderr, "%s\n", what);
}

/// REPL 的错误**不打 `progname:` 前缀**（参考的 `l_report` 也不打）：交互时那行
/// 前缀纯是噪声，而错误本身已经自带 `stdin:N:` 位置与回溯。
void repl_message(const char* what) {
  if (what == nullptr) return;
  std::fprintf(stderr, "%s\n", what);
}

/// 参考 `print_usage`（lua.c:90）：**先报 badoption，再打 usage 块**，两段都在
/// stderr，退出码 1（参考 main:792 的 `result && status == LUA_OK` 这里走
/// `args == has_error` 分支返回 0 ⇒ EXIT_FAILURE）。
/// badoption 的判据是 `badoption[1]`（第二个字符）：`-e`/`-l` 说"需要实参"，
/// 其余说"无法识别"。所以 `-Ex` 走"无法识别"（第二个字符是 E，但它合法，
/// 是第三个字符多了）——参考的判据把这两种都塞进同一个 badoption 串里，
/// 于是文案里带的是**整个选项串** `-Ex`。实测逐字照抄。
int usage(const char* badoption) {
  if (g_prog != nullptr) std::fprintf(stderr, "%s: ", g_prog);
  if (badoption != nullptr && (badoption[1] == 'e' || badoption[1] == 'l'))
    std::fprintf(stderr, "'%s' needs argument\n", badoption);
  else
    std::fprintf(stderr, "unrecognized option '%s'\n",
                 badoption != nullptr ? badoption : "");
  std::fprintf(stderr,
               "usage: %s [options] [script [args]]\n"
               "Available options are:\n"
               "  -e stat   execute string 'stat'\n"
               "  -i        enter interactive mode after executing 'script'\n"
               "  -l mod    require library 'mod' into global 'mod'\n"
               "  -l g=mod  require library 'mod' into global 'g'\n"
               "  -v        show version information\n"
               "  -E        ignore environment variables\n"
               "  -W        turn warnings on\n"
               "  --        stop handling options\n"
               "  -         stop handling options and execute stdin\n",
               g_prog != nullptr ? g_prog : "luacpp");
  return 1;
}

/// 编译模式（luac 形状）自己的用法。与参考 lua 的 usage 是两份文本：
/// 这个二进制有两个模式，旗标含义还有一处冲突（-l），所以分开写。
int compile_usage(const char* why) {
  std::fprintf(stderr,
               "usage: luacpp [-p] [-l|-ll] [-o out] [--lua55-compat] file...\n");
  message(why);
  return 2;
}

// ============================== 编译模式（M4b）==============================

int compile_main(int argc, char** argv) {
  bool listing = false, full = false, compat = false;
  std::string out;
  std::vector<std::string> files;
  for (int i = 1; i < argc; i++) {
    const std::string a = argv[i];
    if (a == "-p") {
      continue;  // 仅语法检查：无额外动作，成功即静默
    } else if (a == "-l") {
      listing = true;
    } else if (a == "-ll") {
      listing = true;
      full = true;
    } else if (a == "-o") {
      if (++i == argc) return compile_usage("missing argument to -o");
      out = argv[i];
    } else if (a == "--lua55-compat") {
      compat = true;
    } else if (a == "--strict") {
      compat = false;  // 方言默认，显式亦可
    } else if (a == "--compile") {
      // main 已经拿它分过流（compile_mode = force_compile || …），这里只是同一个
      // 旗标在编译模式里的落点。**漏掉这支的现场**：`luacpp --compile -p f.lua`
      // 报 `unknown option`（2026-11-17 实测）——入口在文档/脚本里写着，跑起来却
      // 不存在。与 `--run` 不同，它不是错误组合，直接跳过。
      continue;
    } else if (a == "--run") {
      return compile_usage("--run cannot be combined with -l/-ll/-o");
    } else if (!a.empty() && a[0] == '-' && a != "-") {
      return compile_usage("unknown option");
    } else {
      files.emplace_back(a);
    }
  }
  if (files.empty()) return compile_usage("no input files");
  if (!out.empty() && files.size() > 1) {
    std::fprintf(stderr, "luacpp: cannot output a file from multiple inputs\n");
    return 1;
  }

  for (const auto& f : files) {
    std::ifstream in(f, std::ios::binary);
    if (!in) {
      std::fprintf(stderr, "luacpp: cannot open %s\n", f.c_str());
      return 1;
    }
    std::string text{(std::istreambuf_iterator<char>(in)),
                     std::istreambuf_iterator<char>()};
    lua::parse::loadfile_semantics(text);

    lua::ast::Arena arena;
    lua::parse::Parser::Options opts;
    opts.default_strict = !compat;  // 方言默认严格（ADR-0011）
    lua::parse::Parser p(text, "@" + f, arena, opts);
    auto chunk = p.parse_chunk();
    if (!chunk) {
      const auto& e = chunk.error();
      if (e.line < 0)  // luaG_runerror 通道：无位置前缀
        std::fprintf(stderr, "luacpp: %s\n", e.body.c_str());
      else
        std::fprintf(stderr, "luacpp: %s:%lld: %s\n", f.c_str(),
                     static_cast<long long>(e.line), e.body.c_str());
      return 1;
    }
    auto proto = p.take_proto();

    if (listing)
      std::fputs(lua::dump::print(*proto, full).c_str(), stdout);
    if (!out.empty()) {
      std::vector<std::uint8_t> bytes;
      lua::dump::write(bytes, *proto, /*strip=*/false);
      std::ofstream o(out, std::ios::binary);
      o.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
      if (!o) {
        std::fprintf(stderr, "luacpp: cannot write %s\n", out.c_str());
        return 1;
      }
    }
  }
  return 0;
}

// ============================== 运行模式（M7）==============================

/// 参考 `collectargs` 的返回掩码里，本实现只用到这几位。
struct Args {
  int optlim = 0;    ///< 选项区上界（不含）；`-e`/`-v`/`-W` 都在这段里
  int script = 0;    ///< 0 = 没有脚本；-1 = 没有程序名；否则是 argv 下标
  bool version = false;
  bool compat = false;   ///< --lua55-compat（默认严格，ADR-0011）
  bool warn_on = false;  ///< -W
  bool no_env = false;   ///< -E（忽略环境变量，含 LUA_INIT）
  bool interactive = false;  ///< -i（参考：还蕴含 -v）
  bool has_e = false;        ///< 出现过 -e（参考 lua.c:765 的那个条件要用）
  bool bad = false;      ///< 非法选项 / 本程序不支持
  bool ddash = false;    ///< 见过 `--`
  const char* why = nullptr;
};

/// 照抄参考 `collectargs`（lua.c:293）的扫描规则：第一个非选项就是脚本；
/// `--` 之后才是脚本名；单独的 `-` 是脚本名（stdin）。
/// 照抄参考 `collectargs`（lua.c:293）的扫描规则：第一个非选项就是脚本；
/// `--` 之后才是脚本名；单独的 `-` 是脚本名（stdin）。
/// `-e`/`-l` 的实参可以贴着写（`-e'print(1)'`）也可以是下一个 argv；下一个是
/// 选项或没有 ⇒ 报错（参考 `argv[i][0] == '-'` 那一判）。
Args collectargs(int argc, char** argv) {
  Args a;
  a.optlim = argc;
  a.script = 0;
  for (int i = 1; i < argc; i++) {
    const char* o = argv[i];
    a.script = i;
    if (o[0] != '-') {  // 第一个非选项就是脚本，停止扫选项
      // **optlim 必须在这里定**（参考 pmain:735 `optlim = (script > 0) ? script
      // : argc`）。漏了它 ⇒ 后面处理 -e/-l 的循环会一路扫过脚本名，把**脚本
      // 参数当解释器选项执行**：`luacpp f.lua -e 'print(1)'` 会多跑一句
      // print（参考不跑），而 `f.lua -l` 会走到 `argv[argc]`（NULL）去构造
      // std::string ⇒ std::logic_error 直接 abort。实测三个症状同一个根。
      a.optlim = i;
      return a;
    }
    if (o[1] == '-') {          // 长选项：`--` 或本方言自己的 --xxx
      if (o[2] == '\0') {        // 单独的 "--"：之后才是脚本名
        a.script = (i + 1 < argc) ? i + 1 : 0;
        a.optlim = i;
        a.ddash = true;
        return a;
      }
      if (std::strcmp(o, "--lua55-compat") == 0) { a.compat = true; continue; }
      if (std::strcmp(o, "--strict") == 0) { a.compat = false; continue; }
      if (std::strcmp(o, "--run") == 0) continue;  // main 已经拿它分过流
      a.bad = true;
      a.why = o;
      return a;
    }
    if (o[1] == '\0') return a;  // 单独的 "-" 就是脚本名（读 stdin）
    switch (o[1]) {
      case 'v':
        if (o[2] != '\0') { a.bad = true; a.why = o; return a; }
        a.version = true;
        break;
      case 'W':
        if (o[2] != '\0') { a.bad = true; a.why = o; return a; }
        a.warn_on = true;
        break;
      case 'E':  // 忽略环境变量（含 LUA_INIT —— 参考把 l_getenv 换成 no_getenv）
        if (o[2] != '\0') { a.bad = true; a.why = o; return a; }
        a.no_env = true;
        break;
      case 'i':  // 参考：-i 蕴含 -v（case 'i' FALLTHROUGH 到 case 'v'）
        if (o[2] != '\0') { a.bad = true; a.why = o; return a; }
        a.interactive = true;
        a.version = true;
        break;
      case 'e':
        a.has_e = true;
        [[fallthrough]];
      case 'l':  // 两个都要一个实参（参考同规）
        if (o[2] == '\0') {
          if (++i == argc || argv[i][0] == '-') {
            a.bad = true;
            a.why = o;  // 参考打的是 badoption，即 "-e"/"-l" 本身
            return a;
          }
        }
        break;
      default:
        a.bad = true;
        a.why = o;
        return a;
    }
  }
  a.script = 0;  // 扫到末尾也没有脚本
  a.optlim = argc;
  return a;
}


// ---------------------------------------------------------------------------
// msghandler：参考 lua.c:141 的三条分支，逐条实测过
// ---------------------------------------------------------------------------
//
//   static int msghandler (lua_State *L) {
//     const char *msg = lua_tostring(L, 1);            // ① 数字会被转成串
//     if (msg == NULL) {  /* is error object not a string? */
//       if (luaL_callmeta(L, 1, "__tostring") &&       // ② 有 __tostring 且
//           lua_type(L, -1) == LUA_TSTRING)            //    产出串
//         return 1;                                    //   ⇒ **只返它，不带回溯**
//       else
//         msg = lua_pushfstring(L, "(error object is a %s value)",
//                                  luaL_typename(L, 1));   // ③ 否则这个文案
//     }
//     luaL_traceback(L, L, msg, 1);  /* append a standard traceback */
//     return 1;
//   }
//
// 实测钉住的六格（`/tmp/opencode/cli/c*.lua`，两侧同一份脚本）：
//   · `error("boom")`  → 消息 + 回溯
//   · `error(42)`      → `42` + 回溯（① 数字强转）
//   · `error(1/3)`     → `0.33333333333333331`（17 位，最短可回读那一族）
//   · `error({})`      → `(error object is a table value)` + 回溯（③）
//   · `error(nil)`     → `(error object is a nil value)` + 回溯
//     ★ nil **不走透传**：`lua_tostring(nil)` 给 NULL，于是落到 ③
//   · 带 `__tostring` 且产出串 → **只有那个串，连 "stack traceback:" 都没有**（②）
//   · 带 `__tostring` 但返回 99 → 退回 ③，且用的是**原对象**的类型名
//     （`(error object is a table value)`，不是 "number value"）
//   · `__tostring` 里 error() → 那个错成为顶层错误（**不是** "error in error
//     handling"），且回溯里带**两层** `[C]: in ?`——处理器重入了一次。
//     我原本以为这一格对不上（要读懂 ldo.c 的 errfunc 还原才能复刻），**实测
//     直接过了**：本侧的保护边界本来就会重入跑第二次处理器。所以别去"修"它。
//
// **为什么不能直接把 `debug.traceback` 当 errfunc**（两条都实测踩过）：
//   1. 它是库函数，从处理器里经 try_call 调它会多一层 C 帧 ⇒ 回溯顶部多一行
//      `[C]: in ?`。参考的 msghandler 是 C 函数、里面调 `luaL_traceback`
//      （也是 C，不经过 lua_call）⇒ 没有那一帧。**参考自己也没复用
//      db_traceback**，lua.c 用的是 lauxlib 那一个。
//   2. 非串 msg 的处理不同：`debug.traceback` 对非串是**原样交回**（那是
//      debug 库的规格，dbgdiff 钉着），而 ②③ 是 lauxlib 的规格。
//   ⇒ 所以 `lua.libs` 导出了 lauxlib 形状的两个入口（traceback / callmeta）。
//

int cli_msghandler(state::VM& vm, int base, int narg) {
  (void)narg;
  // **先拷贝**：结果就写在 base，而 base 上此刻是错误对象。
  const Value e = vm.s(base);
  // ① `lua_tostring` 收两类：串，以及**会被强转的数字**。其余给 NULL。
  const bool have_msg = is_string(&e) || is_number(&e);
  if (!have_msg) {
    // ② 有 __tostring 且产出串 ⇒ **只返它，不带回溯**
    Value r;
    if (libs::callmeta(vm, e, "__tostring", r) && is_string(&r)) {
      vm.ensure(base + 1);
      vm.s(base) = r;
      return 1;
    }
    // ③ 兜底文案。`luaL_typename` 的对应物是 `vm.typename_of`：外部值给注册的
    //    短名（方言，DIALECT §4），其余给 nil/boolean/table/function/…
    const std::string fb = "(error object is a " +
                           std::string(vm.typename_of(e)) + " value)";
    // **写进栈槽再取**：intern 出来的串如果只活在 C++ 局部里，下一步分配就可能
    // 把它收掉（宪法 3）。base 在处理器跑的时候是可达的。
    vm.ensure(base + 1);
    vm.set_str(&vm.s(base), fb);
  }
  std::string out;
  libs::traceback(vm, out, vm.s(base), 1);
  vm.set_str(&vm.s(base), out);
  return 1;
}

/// 警告状态机（参考 lauxlib.c 的 warnfon/warnfcont/checkcontrol + lua.c 的
/// 启动 `@off`）。**库本身不打印**（`warn_fn` 默认 nullptr ⇒ 静默丢弃），
/// 打印是宿主的事，所以两侧默认都不出声；CLI 在这里把它接上。
bool g_warn_on = true;
/// 当前是否处在**同一条**警告的中段（参考 warnfcont 的状态：`Lua warning: `
/// 前缀只在一条消息的**开头**打一次，后续片段直接续写）。
///
/// 这一格以前是错的：`warn("a","b","c")` 实测打出
/// `Lua warning: aLua warning: bLua warning: c`，而参考是 `Lua warning: abc`。
/// 单实参的警告看不出来，`main.lua` 的 readline 警告是三段拼的，当场暴露。
bool g_warn_cont = false;
void cli_warn(state::VM&, const std::string& msg, bool tocont) {
  // 控制消息：只在 tocont==0 且首字符是 '@' 时生效（实测 checkcontrol 的判据），
  // 且**永不打印**。
  if (!tocont && !msg.empty() && msg[0] == '@') {
    if (msg == "@off") g_warn_on = false;
    else if (msg == "@on") g_warn_on = true;
    return;
  }
  if (!g_warn_on) return;
  if (!g_warn_cont) {
    std::fputs("Lua warning: ", stderr);
    g_warn_cont = true;
  }
  std::fputs(msg.c_str(), stderr);
  if (!tocont) {  // 最后一段：补换行，下一条重新打前缀
    std::fputc('\n', stderr);
    g_warn_cont = false;
  }
}

/// 严格模式的**免声明名单**：从"此刻真的装上了哪些全局"推导，不是手写清单。
/// 必须在 `libs::open` **和** `create_arg_table` 之后收（`arg` 是 CLI 建的，
/// 不是库建的），见 DIALECT §2.4 / §6 与 VM::collect_global_names 的注释。
std::set<std::string> g_globals;

/// 参考 `createargtable`（lua.c:191）的**方言平移版**：索引整体 −1。
///
/// 参考：`arg[0]` = 脚本名、`arg[1..n]` = 脚本参数、`arg[-1..]` = 更早的参数。
/// 方言：`arg[-1]` = 脚本名、`arg[0..n-1]` = 脚本参数、`arg[-2..]` = 更早的。
/// **`#arg` 两侧同值**（参考数组部分 1..n，方言 0..n-1，border 都是 n）。
///
/// 这条平移是机械的、不需要转换器加特例：`arg[1]` 在源码里就是"常量 1 的表
/// 访问"，按 DIALECT §7 Q4 已定的规则（常量键即首元素 ⇒ 平移）自动得到
/// `arg[0]`。
void create_arg_table(state::VM& vm, int argc, char** argv, int script) {
  // **先挂根再填表**：循环里每次 set_str 都可能触发 GC，而那时表只活在 C++
  // 局部变量里（宪法 3："新建对象在挂上根之前不会遇到 GC"）。
  const int slot = vm.top();
  vm.ensure(slot + 1);
  obj::Table* tab = vm.gc_.new_table(argc > 0 ? argc : 0, 0);
  set_gc(&vm.s(slot), reinterpret_cast<GCObject*>(tab));
  vm.top() = slot + 1;
  for (int i = 0; i < argc; i++) {
    Value k, v;
    vm.set_str(&v, std::string_view(argv[i]));
    set_int(&k, static_cast<std::int64_t>(i - script) - 1);  // ← 方言平移
    vm.gc_.t_set(tab, k, v);
  }
  Value name;
  vm.set_str(&name, "arg");
  vm.gc_.t_set(vm.globals, name, vm.s(slot));
  vm.top() = slot;
}

/// 参考 `pushargs`（lua.c:251）的方言版：读 `arg` 的 **0..n-1**。
///
/// 和参考一样**现查表**而不是用 argc 算——`-e` 语句可以改 `arg`，那是可观察的。
/// 返回 -1 表示 `arg` 不是表。**不许在这里 Raise**：本程序是宿主，`Raise` 不能
/// 上宿主的栈（ADR-0015 决策 11），所以走返回码。
int push_args(state::VM& vm) {
  Value k;
  vm.set_str(&k, "arg");
  const Value* av = vm.gc_.t_get(vm.globals, k);
  if (av == nullptr || tt::novariant(av->tt) != tt::TTABLE) return -1;
  obj::Table* tab = obj::gco2t(gc_value(av));
  const std::uint64_t n = vm.gc_.t_len(tab);
  vm.ensure(vm.top() + static_cast<int>(n) + 3);
  for (std::uint64_t i = 0; i < n; i++) {
    Value key;
    set_int(&key, static_cast<std::int64_t>(i));  // 方言：从 0 起
    const Value* v = vm.gc_.t_get(tab, key);
    vm.push(v != nullptr ? *v : Value{});
  }
  return static_cast<int>(n);
}

/// 参考 `report` + `handle_message`：只有错误对象是串才打。
/// （非串通常已被 msghandler 换成 traceback 串；剩下的是 msgh 自己没跑成。）
int report(state::VM& vm, const Value& err) {
  if (is_string(&err)) message(std::string(vm.string_view_of(err)).c_str());
  return 1;
}

/// 参考 `dochunk`/`docall`：每个 chunk 都套一个 msghandler。
///
/// **为什么 msgh 不必像参考那样插在函数之下**：参考的 `lua_pcall` 收的是栈
/// **索引**，所以处理器必须放在被调函数下面；本侧 `try_call` 的 errfunc 是一个
/// **槽号**，`raise_value` 在抛出的那一刻把它拷到栈顶再调用（ldebug.c:840 的
/// 同构）。放哪儿效果一样，少一次搬栈。
/// 把 msghandler 插到 `[func]` 之下并保护调用。参考 `docall`（lua.c:161）的
/// 同构物 —— **所有**跑 Lua 代码的入口都要走它，包括 `-l` 的 `require`：
/// 参考的 `dolibrary` 用的也是 `docall`，所以 `lua -l nosuchmod` 的报错
/// **带栈回溯**；本侧若直接 `try_call`（不带 errfunc）就少整段回溯。
Expected<void> call_with_msgh(state::VM& vm, int func, int narg, int nres) {
  vm.ensure(func + narg + 2);
  for (int i = narg; i >= 0; i--) vm.s(func + 1 + i) = vm.s(func + i);
  state::set_cfunction(&vm.s(func), &cli_msghandler);
  vm.top() = func + narg + 2;
  auto r = vm.try_call(func + 1, narg, nres, nullptr, func);
  if (r) {  // 成功：把结果挪到 func 处，top 收成 func+nres
    for (int i = 0; i < nres; i++) vm.s(func + i) = vm.s(func + 1 + i);
    vm.top() = func + nres;
  } else {
    vm.top() = func + 1;  // 错误值留在 func
  }
  return r;
}

int run_loaded(state::VM& vm, int func, int narg) {
  // **msgh 必须插在函数之下**（参考 lua.c:165 的 `lua_insert(L, base)`）。
  // 我第一版以为"本侧 errfunc 只是个槽号，放哪儿都行，少搬一次栈"——**错了**：
  // 函数一开帧，`func+1` 就是它的第一个局部槽，msgh 放在函数之上会被第一个
  // 赋值踩掉，于是 `raise_value` 读 errfunc 读到一个局部变量并把它当函数调，
  // 症状是错误直接变成 "error in error handling"（而不是"少了回溯"）。
  // 参考那个 lua_insert 不是 `lua_pcall` 的索引要求，是**存活性**要求。
  const auto r = call_with_msgh(vm, func, narg, 0);
  vm.top() = func;
  if (r) return 0;
  return report(vm, vm.s(static_cast<int>(r.error().value.raw())));
}

/// 参考 `dostring`：chunkname 默认是 "=(command line)"，mode 是 "t"
/// （**文本 only**：命令行上给二进制没意义）。
///
/// `LUA_INIT` 走的是同一套，但 chunkname 不同（参考 lua.c:392-397）：
/// 命中 `LUA_INIT_5_5` 时 `"=LUA_INIT_5_5"`、回落到 `LUA_INIT` 时
/// `"=LUA_INIT"`。**这条进可观测面**：`LUA_INIT` 里报错的消息前缀就是它
/// （官方 main.lua:171 断言消息以 `LUA_INIT:1: ` 开头），以前一律写成
/// `(command line)`，那一格直接过不了。
int do_string(state::VM& vm, const char* src, bool strict,
              const char* chunkname = "=(command line)") {
  std::string err;
  const int func =
      load::load_text_chunk(vm, src, chunkname, "t", err, strict, &g_globals);
  if (func < 0) {
    message(err.c_str());
    return 1;
  }
  return run_loaded(vm, func, 0);
}

/// 参考 `handle_script`：`-` 是 stdin（**除非**它前面就是 `--`），mode "bt"。
int do_script(state::VM& vm, const char* name, bool after_ddash,
                bool strict) {
  std::string err;
  const bool stdin_mode =
      std::strcmp(name, "-") == 0 && !(after_ddash && name[-1] == '-');
  const int func =
      stdin_mode ? load::load_stdin_chunk(vm, err, "bt", strict, &g_globals)
                 : load::load_file_chunk(vm, name, err, "bt", strict, &g_globals);
  if (func < 0) {
    message(err.c_str());
    return 1;
  }
  const int n = push_args(vm);
  if (n < 0) {
    message("'arg' is not a table");
    return 1;
  }
  return run_loaded(vm, func, n);
}

/// 参考 `dofile`（lua.c:170）+ `handle_luainit` 的 `@file` 那一支：
/// LUA_INIT="@path" 加载并运行那个文件。chunkname 用 **@path**（与脚本同规），
/// mode 是 "bt"（参考 dofile 走 luaL_loadfilex 的默认 mode）。
int do_file_as_init(state::VM& vm, const char* path) {
  std::string err;
  const int func = load::load_file_chunk(vm, path, err, "bt", false, &g_globals);
  if (func < 0) {
    message(err.c_str());
    return 1;
  }
  return run_loaded(vm, func, 0);
}

/// 参考 `dolibrary`（lua.c:224）：`-l mod` 与 `-l g=mod`。
/// · 有 `=` ⇒ 全局名取 `=` 之前、模块名取之后；
/// · 没有 `=` ⇒ 两者都是整个串，但**全局名要砍掉 `LUA_IGMARK`（"-"）之后的
///   后缀**：`-l lib2-v2` require 模块 `lib2-v2`、写进全局 `lib2`
///   （官方 main.lua:251 那格钉的就是这个后缀规则）。
/// 参考是直接原地改 argv 的字符（`*modname = '\0'`）。这里不改：`arg` 表在
/// runargs **之前**就拷完了（lua.c:752 早于 757），所以改不改都观察不到，
/// 但改别人的 argv 是白送的坑。
int do_library(state::VM& vm, const char* spec) {
  const std::string all(spec);
  std::string globname, modname;
  const std::size_t eq = all.find('=');
  if (eq == std::string::npos) {
    globname = modname = all;
    const std::size_t dash = globname.find('-');  // LUA_IGMARK
    if (dash != std::string::npos) globname.erase(dash);
  } else {
    globname = all.substr(0, eq);
    modname = all.substr(eq + 1);
  }
  // require(modname)：**走 Lua 调用**，所以它自己报错时由 msghandler 渲染
  // （参考 dolibrary 也是 docall ⇒ 带回溯）。
  const int f = vm.top();
  vm.ensure(f + 2);
  Value k;
  vm.set_str(&k, "require");
  const Value* req = vm.gc_.t_get(vm.globals, k);
  if (req == nullptr) {
    vm.top() = f;
    message("require is not available (package library not open?)");
    return 1;
  }
  vm.s(f) = *req;
  vm.set_str(&vm.s(f + 1), modname);
  vm.top() = f + 2;
  const auto r = call_with_msgh(vm, f, 1, 1);
  if (!r) {
    const Value& e = vm.s(static_cast<int>(r.error().value.raw()));
    vm.top() = f;
    return report(vm, e);
  }
  const Value result = vm.s(f);
  vm.top() = f;
  Value gk;
  vm.set_str(&gk, globname);
  vm.gc_.t_set(vm.globals, gk, result);
  // **新全局要进免声明名单**：`-l str=string` 之后脚本里就能写 `str.upper(...)`
  // （官方 main.lua:246）。名单是推导的，所以这里重新收一次即可。
  g_globals.clear();
  vm.collect_global_names(g_globals);
  return 0;
}

// ---------------------------------------------------------------------------
// REPL（参考 lua.c 的 doREPL / pushline / addreturn / loadline / l_print）
// ---------------------------------------------------------------------------

// ---------------------------------------------------------------------------
// SIGINT（Ctrl-C）
// ---------------------------------------------------------------------------

/// 处理器只通过它翻一个原子标志。**生命周期由 run_state 管**：VM 死在
/// 前面就先置空，否则信号晚到会写一块已经析构的内存。
state::VM* volatile g_vm_for_signal = nullptr;

/// 异步信号处理器。**这里只有一次原子写 + 一次 sigaction，别的什么都不做。**
///
/// 参考的 `laction` 在处理器里 arm 一个计数钩子——那要遍历 CallInfo 链
/// （`settraps`），而链是 `std::deque`：处理器撞上 `push_back` 的中间态就是
/// UB。本侧把"要中断"这件事降成一个字，由逐指令路径自己看（`execute` 里那个
/// relaxed 读）。**代价不是零**：债-P4 用指令计数称出来是每条字节码 4 条机器
/// 指令（占本侧比参考多出来的那 103 条的 3.9%）。原来这里写"实测为零"，是把
/// "低于那次 A/B 的 ~3% 噪声底"当成了"没有代价"——详见
/// `VM::interrupt_requested` 的订正。
///
/// 置回 `SIG_DFL` 是**故意**的，与参考同规：第二次 Ctrl-C 直接结束进程。
/// 于是"被 pcall 吞掉的死循环"仍然杀得掉——没有这个后门，一个
/// `while true do pcall(f) end` 就再也停不下来了。REPL 在每次中断之后会重新
/// 装回本处理器（见 do_repl），所以交互档里 Ctrl-C 永远可用。
extern "C" void on_sigint(int) {
  if (state::VM* vm = g_vm_for_signal) {
    vm->interrupt_requested.store(true, std::memory_order_relaxed);
  }
  struct sigaction dfl {};
  dfl.sa_handler = SIG_DFL;
  sigemptyset(&dfl.sa_mask);
  dfl.sa_flags = 0;
  sigaction(SIGINT, &dfl, nullptr);
}

/// 装回处理器。**不带 `SA_RESTART`**：提示符处阻塞的 `fgetc` 要能被 EINTR
/// 打断，否则"空闲时按 Ctrl-C"会毫无反应（参考用 `signal()`，glibc 给的正是
/// SA_RESTART 语义，所以那一版在提示符处按 Ctrl-C 只会把钩子挂上、要等下一段
/// 代码跑起来才报 interrupted——体验很差）。
void install_sigint() {
  struct sigaction sa {};
  sa.sa_handler = &on_sigint;
  sigemptyset(&sa.sa_mask);
  sa.sa_flags = 0;
  sigaction(SIGINT, &sa, nullptr);
}

/// 版本横幅。**刻意不与参考逐字同**：这不是 Lua，是 0-based 方言。
/// clidiff 会把这一行归一化掉（那张网不比较版本行，见 git:AGENTS.md §2）。
void print_version() {
  std::printf("Luacpp 0.1 (Lua 5.5.1 dialect, 0-based)\n"
              "Copyright (C) 1994-2026 Lua.org, PUC-Rio\n");
  std::fflush(stdout);
}

/// 参考 `lua_stdin_is_tty`。**非 tty 时一个提示符都不许打**——提示符是 REPL 唯一
/// 多出来的输出，管道跑的时候它会把输出污染成无法比对的东西（参考同规：
/// `lua < file` 也不打提示符）。
bool stdin_is_tty() { return isatty(fileno(stdin)) != 0; }

/// 参考 `get_prompt`：`_PROMPT` / `_PROMPT2` 可以覆盖默认提示符（在 REPL 里
/// 敲 `_PROMPT='x> '` 立刻生效）。不存在或不是串就用默认值。
std::string prompt_for(state::VM& vm, const char* name, const char* dflt) {
  if (vm.globals == nullptr) return dflt;
  Value k;
  vm.set_str(&k, name);
  if (const Value* p = vm.gc_.t_get(vm.globals, k))
    if (is_string(p)) return std::string(vm.string_view_of(*p));
  return dflt;
}

/// 一行的读结果。**三态而不是 bool**：Ctrl-C 与 EOF 必须分开——前者要丢掉
/// 半行并重新给提示符（bash 的行为），后者要退出。
enum class ReadResult { Line, Eof, Interrupted };

/// 读一行（不含换行）。最后一行没有换行符也算一行
/// （`printf 'print(1)' | luacpp -i` 那种）。
///
/// **EINTR 必须单独认**：`install_sigint` 不带 `SA_RESTART`，所以提示符处
/// 按 Ctrl-C 会让 `fgetc` 返回 EOF 并置 `errno = EINTR`。把它当 EOF 处理，
/// 用户按一下 Ctrl-C 就把 REPL 关了——这是最容易写错的一格。
ReadResult read_line(std::string& out) {
  out.clear();
  for (;;) {
    errno = 0;
    const int c = std::fgetc(stdin);
    if (c == EOF) {
      if (std::ferror(stdin) != 0 && errno == EINTR) {
        std::clearerr(stdin);
        return ReadResult::Interrupted;
      }
      return out.empty() ? ReadResult::Eof : ReadResult::Line;
    }
    if (c == '\n') return ReadResult::Line;
    out.push_back(static_cast<char>(c));
  }
}

/// 参考 `incomplete`：语法错误的消息**以 `<eof>` 结尾** ⇒ 这一行还没写完。
/// 我们的消息形如 `stdin:2: 'end' expected near <eof>`，同样以 `<eof>` 结尾。
///
/// **只喂语法错误给它**：一条运行期错误恰好以 "<eof>" 结尾（脚本自己 error 了
/// 这么一串）会被误判成"没写完"，然后把用户卡在续行提示符里。所以 repl_load
/// 只在 load 失败时用、且不区分错误种类——load 阶段的失败本来就都是语法/编译期。
bool looks_incomplete(const std::string& msg) {
  static constexpr std::string_view kEof = "<eof>";
  return msg.size() >= kEof.size() &&
         msg.compare(msg.size() - kEof.size(), kEof.size(), kEof) == 0;
}

/// 载入一段 REPL 输入。返回 0 = 可运行（`func` 有效）、1 = 没写完、2 = 错误
/// （`err` 已填）。
int repl_load(state::VM& vm, const std::string& text, int& func,
              std::string& err) {
  err.clear();
  // **`strict = false` 是刻意的**：REPL 一律按非严格档载入（理由见 do_repl
  // 的注释）。脚本档的默认值不变（仍是严格，ADR-0011）。
  func = load::load_text_chunk(vm, text, "=stdin", "t", err, false, &g_globals);
  if (func >= 0) return 0;
  return looks_incomplete(err) ? 1 : 2;
}

/// REPL 版的 `report`：只换掉前缀（见 `repl_message` 的注释）。
int repl_report(state::VM& vm, const Value& err) {
  if (is_string(&err))
    repl_message(std::string(vm.string_view_of(err)).c_str());
  return 1;
}

/// 参考 `l_print`：每个结果转串、tab 分隔、结尾换行；**0 个结果什么都不打**。
/// 转换走 `libs::tostring`（lauxlib 语义，认 `__tostring`/`__name`），
/// **不是全局 `tostring`**——后者脚本能重定义，REPL 的输出不该被它劫持。
void repl_print(state::VM& vm, int base, int n) {
  if (n <= 0) return;
  for (int i = 0; i < n; i++) {
    if (i > 0) std::fputc('\t', stdout);
    const Value s = libs::tostring(vm, vm.s(base + i));
    const std::string_view sv = vm.string_view_of(s);
    std::fwrite(sv.data(), 1, sv.size(), stdout);
  }
  std::fputc('\n', stdout);
  std::fflush(stdout);
}

/// 跑一个已载入的 chunk 并把结果打出来。返回 0 = 成功。
int repl_run(state::VM& vm, int func) {
  // msgh 插在函数**之下**：与 run_loaded 同一条存活性理由（函数一开帧，
  // func+1 就是它的第一个局部槽，msgh 放上面会被第一个赋值踩掉）。
  vm.ensure(func + 2);
  vm.s(func + 1) = vm.s(func);
  state::set_cfunction(&vm.s(func), &cli_msghandler);
  vm.top() = func + 2;
  const auto r = vm.try_call(func + 1, 0, state::kMultRet, nullptr, func);
  if (!r) {
    vm.top() = func + 1;
    const int rc = repl_report(vm, vm.s(static_cast<int>(r.error().value.raw())));
    vm.top() = func;
    return rc;
  }
  const int n = vm.top() - (func + 1);
  try {
    repl_print(vm, func + 1, n);
  } catch (const Raise& e) {
    // `__tostring` 自己报错。参考的 l_print 在这件事上是**未保护**的
    // （错误会一路冒到 main 的 pcall 之外），本侧把它接住并当一条错误报掉：
    // 一个打不出来的值不该让整个 REPL 结束。
    vm.top() = func + 1;
    const int rc = repl_report(vm, vm.s(static_cast<int>(e.err_value.raw())));
    vm.top() = func;
    return rc;
  }
  vm.top() = func;
  return 0;
}

/// REPL 主循环。
///
/// **为什么 REPL 一律按非严格档跑**（而脚本档默认严格，ADR-0011）：
/// 严格模式的约定是**逐 chunk** 生效——`global x` 只对**那一个 chunk** 有效。
/// 而 REPL 是"一行一个 chunk"，于是严格档下每一行都要重新 `global` 一遍，
/// `x = 1` 之后 `print(x)` 也过不去。那不是一种模式，那是惩罚。
/// 参考 Lua 的 REPL 压根没有严格档，兼容档是它最接近的对应物。
/// **脚本档的默认值不变**（仍是严格），这条只影响交互档；想测严格代码可以用
/// `--strict`（见调用点）。
int do_repl(state::VM& vm, bool no_env) {
  // 参考 lua.c:702 的 `lua_initreadline`：REPL 开始时尝试加载 readline 库，
  // 失败就发一条警告（`unable to load readline library '<name>'`）。本侧没有
  // readline；**只在 `LUA_READLINELIB` 被显式指定时**按同样的形状警告——
  // 参考不指定时用的是默认 "libreadline.so"，本机装了它所以不警告；我们也
  // 不警告才对得上。（这是个宿主能力缺口，不是语言语义：什么时候接 readline
  // 由 CLI 那一刀决定，M8 的 `main.lua` 只钉"警告的形状"。）
  // `-E` 会把 `l_getenv` 换成 no_getenv，参考于是看不到这个变量 ⇒ 这里同规。
  if (!no_env) {
    if (const char* rl = std::getenv("LUA_READLINELIB")) {
      cli_warn(vm, "unable to load readline library '", true);
      cli_warn(vm, rl, true);
      cli_warn(vm, "'", false);
    }
  }
  const bool tty = stdin_is_tty();
  std::string line;
  for (;;) {
    if (tty) {
      std::fputs(prompt_for(vm, "_PROMPT", "> ").c_str(), stdout);
      std::fflush(stdout);
    }
    const ReadResult rr = read_line(line);
    if (rr == ReadResult::Interrupted) {
      // 空闲时按 Ctrl-C：**丢掉半行、换一行、重新给提示符**（bash 的行为），
      // 而不是退出，也不要让那颗标志留到下一段代码里（否则下一行一跑起来
      // 就莫名其妙报 interrupted!）。
      vm.interrupt_requested.store(false, std::memory_order_relaxed);
      if (tty) std::fputc('\n', stdout);
      install_sigint();  // 处理器在上一次中断时把自己换成了 SIG_DFL
      continue;
    }
    if (rr == ReadResult::Eof) {  // Ctrl-D
      if (tty) std::fputc('\n', stdout);
      return 0;
    }
    // 参考 pushline：行首的 `=` 是"打这个表达式的值"的糖（`=1+1`）。
    if (!line.empty() && line[0] == '=') line = "return " + line.substr(1);
    if (line.empty()) continue;

    // ① 先试"这一行是个表达式"：`return <行>;` 能解析就打它的值。
    //    少了这一步，`1+1` 在提示符下是语法错误——而提示符下敲 `1+1` 想看的
    //    就是 2，这是 REPL 与脚本最不一样的地方（参考同规，addreturn）。
    int func = -1;
    std::string err;
    int st = repl_load(vm, "return " + line + ";", func, err);
    if (st == 0) {
      repl_run(vm, func);
      continue;
    }
    // ② 当语句载入；语法错误以 `<eof>` 结尾就继续读行（多行函数/表）。
    std::string buf = line;
    bool done = false;
    while (!done) {
      st = repl_load(vm, buf, func, err);
      if (st == 0) {
        repl_run(vm, func);
        done = true;
        break;
      }
      if (st == 2) {  // 真错误：报掉，丢掉这一行
        repl_message(err.c_str());
        done = true;
        break;
      }
      // 没写完：续行。EOF 到了就直接报语法错（参考同样在 EOF 时把
      // "unexpected symbol near <eof>" 打出来）。
      if (tty) {
        std::fputs(prompt_for(vm, "_PROMPT2", ">> ").c_str(), stdout);
        std::fflush(stdout);
      }
      std::string more;
      const ReadResult rr2 = read_line(more);
      if (rr2 == ReadResult::Interrupted) {
        // 续行时按 Ctrl-C：放弃**整个**多行输入（不是只放弃这一行），
        // 与 bash 里在续行提示符下按 Ctrl-C 一致。
        vm.interrupt_requested.store(false, std::memory_order_relaxed);
        if (tty) std::fputc('\n', stdout);
        install_sigint();
        done = true;
        break;
      }
      if (rr2 == ReadResult::Eof) {
        repl_message(err.c_str());
        done = true;
        break;
      }
      buf += '\n';
      buf += more;
    }
  }
}

/// 参考 `pmain`（lua.c:731）里除 REPL/环境之外的全部动作。
/// 返回 1 = 一切正常，0 = 出过错（参考把它当布尔交回 `main`）。
/// **它现在跑在 `cli_pmain` 那个 C 帧里面**，见下面那段。
int real_run(state::VM& vm, int argc, char** argv, const Args& a) {

  if (a.version) print_version();
  bool banner_done = a.version;

  // 参考 lua.c:753-754：`LUA_GCRESTART` + `LUA_GCGEN`。**这条关掉的是
  // PLAN:502 记的已知偏差**（"库默认增量、CLI 默认分代"，之前没切，于是
  // `collectgarbage("generational")` 的首次返回值两侧不同）。
  // Collector 从 vm 拿：`real_run` 现在跑在 `cli_pmain` 里，VM 的所有权在
  // `run_state`（那两层之间只传 `VM&`，不再多传一个引用）。
  vm.gc_.set_internal_stop(false);
  vm.gc_.set_generational(true);

  create_arg_table(vm, argc, argv, a.script);
  // **在 arg 建好之后**才收名单，否则严格模式下 `arg` 会 not declared
  // （DIALECT §2.4 与 ADR-0011 §92 都写着"`arg` 在主 chunk 预声明"，而
  //  这一条此前**根本没实现**：实测默认严格档下任何脚本都用不了）。
  g_globals.clear();
  vm.collect_global_names(g_globals);

  // 参考 lua.c:358：独立解释器**默认关警告**，`-W` 才开。
  g_warn_on = a.warn_on;

  // 参考 lua.c:755：`handle_luainit` 在 openlibs / createargtable / GCRESTART
  // 之后、`runargs`（-e/-l/-W）**之前**。所以 LUA_INIT 里能看见 arg 表
  // （官方 main.lua:157 那格就是 `LUA_INIT="X=tonumber(arg[1])"`）。
  // `-E` 已经把它整个关掉（参考把 l_getenv 换成 no_getenv）。
  if (!a.no_env) {
    const char* init = nullptr;
    const char* init_name = "=LUA_INIT";
    if (const char* v = std::getenv("LUA_INIT_5_5")) {
      init = v;
      init_name = "=LUA_INIT_5_5";
    } else if (const char* v = std::getenv("LUA_INIT")) {
      init = v;
    }
    if (init != nullptr) {
      if (init[0] == '@') {  // @file：加载并运行那个文件（参考同规）
        if (do_file_as_init(vm, init + 1) != 0) return 0;
      } else if (do_string(vm, init, false, init_name) != 0) {
        return 0;
      }
    }
  }

  // 参考 `runargs`（lua.c:356）：**按 argv 顺序**处理 -e / -l / -W，
  // 不是按类别。顺序可观察（官方 main.lua:246 就是 `-l 'str=string' -e ...`，
  // 那条 -e 看得见前面 -l 装好的全局）。
  for (int i = 1; i < a.optlim && i < argc; i++) {
    if (argv[i][0] != '-') continue;
    const char extra0 = argv[i][1];
    if (extra0 != 'e' && extra0 != 'l') continue;
    const char* extra = argv[i] + 2;
    if (*extra == '\0') {
      // 到这里 collectargs 已经保证"实参存在且不是选项"，但**别依赖上游**：
      // argv[argc] 是空指针，拿它构造 std::string 是 abort 而不是报错。
      if (i + 1 >= argc || argv[i + 1] == nullptr) {
        return usage(argv[i]);
      }
      extra = argv[++i];
    }
    if (extra0 == 'e') {
      if (do_string(vm, extra, !a.compat) != 0) return 0;
    } else if (do_library(vm, extra) != 0) {
      return 0;
    }
  }

  int rc = 1;
  if (a.script > 0) {
    // `--` 之后那个 `-` 不当 stdin（参考 handle_script 的那个 strcmp(argv[-1],"--")）
    const bool after_ddash = a.ddash && a.script > 0 &&
                             std::strcmp(argv[a.script - 1], "--") == 0;
    if (do_script(vm, argv[a.script], after_ddash, !a.compat) != 0) rc = 0;
  } else if (!a.version && !a.has_e) {
    // 参考 lua.c:765：`else if (script < 1 && !(args & (has_e | has_v)))`。
    // **`-e` 也算"有活跃选项"** —— 我第一版漏了它，于是 `lua -e 'print(1)'`
    // 配管道 stdin 会**再跑一遍 stdin**（参考不跑）。tty ⇒ REPL（本刀未做）；
    // 非 tty ⇒ 把 stdin 当文件跑。
    if (isatty(fileno(stdin))) {
      // 参考 lua.c:761 的 tty 分支：**先 print_version 再进 REPL**（所以裸跑
      // `lua` 会看到横幅）。这里与上面 a.version 那处不重复打。
      if (!banner_done) print_version();
      return do_repl(vm, a.no_env) == 0 ? 1 : 0;
    }
    std::string err;
    const int func =
        load::load_stdin_chunk(vm, err, "bt", !a.compat, &g_globals);
    if (func < 0) {
      message(err.c_str());
      return 0;
    }
    const int n = push_args(vm);
    if (n < 0) {
      message("'arg' is not a table");
      return 0;
    }
    if (run_loaded(vm, func, n) != 0) rc = 0;
  }
  // 参考 lua.c:763：`-i` 在**脚本跑完之后**才进 REPL。所以这里的位置也必须在
  // 脚本之后 —— 在选项解析阶段就报错，会让 `lua -W -i script.lua`（官方
  // main.lua:205 那格）连脚本都不跑，形状与参考差得远。
  if (a.interactive && rc == 1) {
    // **`-i` 在脚本跑完之后**才进 REPL（参考 lua.c:763 的位置）。脚本出错时
    // 不进（`rc == 1` 才进）——参考那里也只有 status == LUA_OK 才继续。
    if (!banner_done) print_version();
    if (do_repl(vm, a.no_env) != 0) rc = 0;
  }
  return rc;
}


// ---------------------------------------------------------------------------
// **pmain 那一帧**：为什么 CLI 必须把运行体包进一个 C 函数再调
// ---------------------------------------------------------------------------
//
// 参考 `lua.c:785`：`main` 把 **`pmain` 这个 C 函数**压栈，然后
// `lua_pcall(L, 2, 1, 0)`。于是整个脚本的生命周期都发生在 `pmain` 的
// **C CallInfo 里面**，栈回溯的最底就多一帧 `[C]: in ?`。
//
// 实测（`/tmp/opencode/n.lua`：`while debug.getinfo(n) do ... end`）：
//   · `lua` CLI   → 3 层：`C getinfo field` / `main` / `C nil`
//   · `refrun`    → 2 层（它 `lua_pcall` 的是**一个 Lua chunk**，不是 C 函数）
//   · 本侧 vmdriver → 2 层，**与 refrun 逐字同**
// ⇒ **VM 在保护边界处与参考同形，不需要改**。少那一帧是 CLI 少一个 C 函数，
// 补它也就是补一个 C 函数。（我先前把它归因成"`lua_pcall` 建的 C CallInfo"，
// 于是得出"要么动 VM 要么永远少一帧"——`refrun` 五秒就能否掉，见 PLAN 的更正。）
//
// 这一帧不是装饰：`debug.traceback` 走到栈底、`debug.getinfo` 的层级计数、
// 钩子看到的层数都会因为它差一。CLI 的 msghandler 要产出与参考同形的回溯，
// 就必须先有这一帧，否则**每一段回溯的最后一行都对不上**。
struct RunCtx {
  int argc;
  char** argv;
  const Args* a;
  int result;  ///< 1 = 一切正常
};
RunCtx* g_ctx = nullptr;

int cli_pmain(state::VM& vm, int base, int narg) {
  (void)base;
  (void)narg;
  g_ctx->result = real_run(vm, g_ctx->argc, g_ctx->argv, *g_ctx->a);
  return 0;
}

/// 拥有 Collector/VM 的那一层：参考 `main` 的 785-791 行的同构物。
/// 返回 1 = 成功（与参考的 `result && status == LUA_OK` 同义）。
int run_state(int argc, char** argv, const Args& a) {
  gc::RootTable roots;
  gc::Collector collector{roots};
  state::VM vm{collector};
  // 参考 main:783：`lua_gc(L, LUA_GCSTOP)` 在**建状态期间**停 GC（本侧的装配
  // 不走分配重试路径，但照抄语义，也让 `collectgarbage("isrunning")` 初值对得上）。
  collector.set_internal_stop(true);
  // 参考 lua.c:744-748：`-E` 先压一个 true 进 registry 的 LUA_NOENV，**然后**
  // 才 luaL_openlibs。顺序承重：loadlib.c 的 setpath 是在 openlibs 里跑的，
  // 标记晚一步 LUA_PATH 就已经读进 package.path 了。
  // 范围也只在这一处：参考的 os.getenv **不看**这个标记（实测 -E 之后
  // os.getenv("LUA_PATH") 仍返回真值），所以库侧只在 set_path 里拦。
  if (a.no_env) {
    Value k, v;
    vm.set_str(&k, "LUA_NOENV");
    set_bool(&v, true);
    if (vm.registry == nullptr) {
      obj::Table* r = vm.gc_.new_table(0, 4);
      vm.gc_.anchor_obj(reinterpret_cast<GCObject*>(r));
      vm.registry = r;
      vm.gc_.unanchor_obj(reinterpret_cast<GCObject*>(r));
    }
    vm.gc_.t_set(vm.registry, k, v);
  }
  // **装配必须在进入 pmain 之前**：`call_fn` 这些跨模块函数指针是 `load::open`
  // 装的（state→vm→ltm→state 的环靠它在装配期接起来），而 `try_call` 直接读它。
  // 放进 pmain 里的话第一次调用就是调一个空指针 —— 实测 SEGV。
  // 参考没有这个约束（`lua_newstate` 之后调用机制就是全的，`luaL_openlibs`
  // 在 pmain 里），所以这里与参考的差别只在"库在哪一层开"，不可观察。
  load::open(vm);
  libs::open(vm);
  // 数学库（`vec3`/`vec4`/`mat4`）是**发布版标准库的一部分**，不是 opt-in 扩展。
  // **顺序承重**：`real_run` 里的 `collect_global_names` 在这之后才收严格档的
  // 免声明名单，所以脚本能直接写 `vec3.new(...)`；放到它后面就是 not declared。
  // 宿主想自己装配时仍走同一个入口（`vecmath_bench` 就是那样），这里只是把
  // 它接进产品 CLI。
  vecmath::open(vm);
  vm.warn_fn = &cli_warn;
  // **Ctrl-C 从这一行开始有效**：指针的生命周期止于本函数返回（下面两处
  // 返回点都会先置空），中途析构则信号晚到会写已释放的 VM。
  g_vm_for_signal = &vm;
  install_sigint();
  RunCtx ctx{argc, argv, &a, 0};
  g_ctx = &ctx;
  const int f = vm.top();
  vm.ensure(f + 1);
  state::set_cfunction(&vm.s(f), &cli_pmain);
  vm.top() = f + 1;
  // **走值通道**：本程序是宿主，`Raise` 不许上宿主的栈（ADR-0015 决策 11）。
  const auto r = vm.try_call(f, 0, 0);
  vm.top() = f;
  if (!r) {
    // pmain 自己抛了：real_run 里每个 Lua 调用都套了 try_call，所以走到这里
    // 只可能是装配期就炸（比如库都开不起来）。参考那里是 `status != LUA_OK`。
    message("internal error while starting up");
    g_vm_for_signal = nullptr;
    return 0;
  }
  g_vm_for_signal = nullptr;  // VM 即将析构
  return ctx.result;
}

}  // namespace

int main(int argc, char** argv) {
  if (argv[0] != nullptr && argv[0][0] != '\0') g_prog = argv[0];  // 参考同规

  // 模式判定：显式旗标优先，其次"有没有 luac 的旗标"
  bool force_run = false, force_compile = false, has_compile_flag = false;
  for (int i = 1; i < argc; i++) {
    const std::string a = argv[i];
    if (a == "--run") force_run = true;
    else if (a == "--compile") force_compile = true;
    // **-l 不再选编译模式**（参考的 `lua -l mod` 是 require 一个模块，官方
    // main.lua 有 5 格用它）。`-ll` 是我们自己的（参考 luac 写 `-l -l`），
    // 没有冲突；`-o` / `-p` 也是 luac 侧独有（`lua` 没有这两个旗标，遇到会直接
    // 报非法选项）。所以靠这三个 + 显式 --compile 分流，
    // codediff/dumpdiff 的调用一字不改（实测它们每次都带 -ll 或 -o）。
    //
    // **`-p` 是 2026-11-17 补的**：`build.sh` 的冒烟本来就写
    // `luacpp --lua55-compat -p smoke.lua`，而 `-p` 不在分流表里 ⇒ 落到运行模式
    // ⇒ 报 `unrecognized option '-p'`，**`./build.sh` 从某次改动起一直是红的**
    // （跑完编译后停在冒烟那一步）。`-p` 是"只做语法检查"的 luac 旗标，与运行
    // 模式没有任何同名冲突。
    else if (a == "-ll" || a == "-o" || a == "-p") has_compile_flag = true;
    else if (a == "--") break;
  }
  if (force_run && force_compile) return usage("cannot combine --run and --compile");
  const bool compile_mode =
      force_compile || (has_compile_flag && !force_run);
  if (compile_mode) return compile_main(argc, argv);

  const Args a = collectargs(argc, argv);
  if (a.bad) return usage(a.why);
  // 参考 main:792：`(result && status == LUA_OK) ? EXIT_SUCCESS : EXIT_FAILURE`
  // —— 退出码是 0/1，**不是**把 Lua 的状态码当退出码。
  return run_state(argc, argv, a) == 1 ? EXIT_SUCCESS : EXIT_FAILURE;
}
