// luacpp —— 两个模式在一个二进制里（M7，PLAN §4 的"CLI（REPL、参数处理）"）。
//
//   luacpp [-l|-ll|-o out] [--lua55-compat] file...      编译模式（luac 形状，M4b）
//   luacpp [options] [script [args...]]                  运行模式（lua 形状，M7）
//
// **模式判定**：出现 `-l` / `-ll` / `-o` 就是编译模式（`codediff`/`dumpdiff` 依赖
// 它，一字不改）；否则是运行模式。`--run` 强制运行模式，`--compile` 强制编译模式。
//
// **一个已知的旗标撞车**：参考 `lua -l mod` 是"require 一个模块"，而本程序的
// `-l` 是"列字节码"。运行模式**不支持** `-l`（要加载模块写
// `--run -e "require 'x'"`）。撞车的代价是 `luacpp -l socket foo.lua` 会进编译
// 模式并报 "cannot open socket" —— 至少不会安静地产出错的东西。
//
// 运行模式刻意**还没做**的四件事（做了的都在下面的判据网里）：
//   · `-E`（忽略环境变量）与 `LUA_INIT`/`LUA_PATH` 那一组 —— 环境单独一刀；
//   · `-i` 与交互式 REPL（`=` 前缀、`LUA_NO_EDITOR`、提示符、EOF 语义）；
//   · `-l`（见上）；
//   · SIGINT → "interrupted!"（要装信号处理器 + 钩子）。
//
// 错误渲染：`<argv[0]>: <消息>`，消息由 msghandler 换成带栈回溯的形式 —— 与参考
// `lua.c` 的 `msghandler` + `handle_message` 同构。行号 0-based（方言）。
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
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

int usage(const char* why) {
  std::fprintf(stderr,
               "usage: luacpp [-p] [-l|-ll] [-o out] [--lua55-compat] file...\n"
               "       luacpp [--run] [-v] [-W] [-e stat] [--] [script [args]]\n");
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
      if (++i == argc) return usage("missing argument to -o");
      out = argv[i];
    } else if (a == "--lua55-compat") {
      compat = true;
    } else if (a == "--strict") {
      compat = false;  // 方言默认，显式亦可
    } else if (a == "--run") {
      return usage("--run cannot be combined with -l/-ll/-o");
    } else if (!a.empty() && a[0] == '-' && a != "-") {
      return usage("unknown option");
    } else {
      files.emplace_back(a);
    }
  }
  if (files.empty()) return usage("no input files");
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
  bool bad = false;      ///< 非法选项 / 本程序不支持
  bool ddash = false;    ///< 见过 `--`
  const char* why = nullptr;
};

/// 照抄参考 `collectargs`（lua.c:293）的扫描规则：第一个非选项就是脚本；
/// `--` 之后才是脚本名；单独的 `-` 是脚本名（stdin）。
Args collectargs(int argc, char** argv) {
  Args a;
  a.optlim = argc;
  a.script = 0;
  for (int i = 1; i < argc; i++) {
    const char* o = argv[i];
    a.script = i;
    if (o[0] != '-') return a;  // 第一个非选项就是脚本，停止扫选项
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
      a.why = "unknown option";
      return a;
    }
    if (o[1] == '\0') return a;  // 单独的 "-" 就是脚本名（读 stdin）
    switch (o[1]) {
      case 'v':
        if (o[2] != '\0') { a.bad = true; a.why = "unknown option"; return a; }
        a.version = true;
        break;
      case 'W':
        if (o[2] != '\0') { a.bad = true; a.why = "unknown option"; return a; }
        a.warn_on = true;
        break;
      case 'e':  // 需要一个实参：可以贴着写（-e'print(1)'）也可以是下一个 argv
        if (o[2] == '\0') {
          if (++i == argc || argv[i][0] == '-') {
            a.bad = true;
            a.why = "missing argument to -e";
            return a;
          }
        }
        break;
      case 'l':
        a.bad = true;
        a.why = "option -l is 'list bytecode' here; use --run -e \"require 'x'\"";
        return a;
      case 'E':
        a.bad = true;
        a.why = "option -E not implemented (environment handling)";
        return a;
      case 'i':
        a.bad = true;
        a.why = "option -i not implemented (interactive mode)";
        return a;
      default:
        a.bad = true;
        a.why = "unknown option";
        return a;
    }
  }
  a.script = 0;  // 扫到末尾也没有脚本
  a.optlim = argc;
  return a;
}

// ---------------------------------------------------------------------------
// **栈回溯（msghandler）：本刀没做，这里是下一刀的规格**
// ---------------------------------------------------------------------------
//
// 现在运行模式的错误只打 `progname: <消息>`，**不带栈回溯**。刻意如此：
// 先做一个"形状错的"回溯比没有更坏——它会静默污染将来 clidiff 的逐字节比对，
// 而"缺一段输出"是显眼的、不会被读成"对上了"的缺口。
//
// 参考 `lua.c:141` 的 msghandler 全文（三条都得复刻）：
//
//   static int msghandler (lua_State *L) {
//     const char *msg = lua_tostring(L, 1);            // ① 数字会被转成串
//     if (msg == NULL) {
//       if (luaL_callmeta(L, 1, "__tostring") &&       // ② 有 __tostring 且产出串
//           lua_type(L, -1) == LUA_TSTRING)
//         return 1;                                    //   ⇒ **只返它，不带回溯**
//       else
//         msg = lua_pushfstring(L, "(error object is a %s value)",
//                                  luaL_typename(L, 1));   // ③ 否则这个文案
//     }
//     luaL_traceback(L, L, msg, 1);
//     return 1;
//   }
//
// 实测钉住的三条（`/tmp/opencode/{te,tn}.lua`）：
//   · `error(42)`   → `progname: 42` + 回溯（① 数字强转）
//   · `error({})`   → `progname: (error object is a table value)` + 回溯（③）
//   · 带 `__tostring` 的表 → **只有串，没有回溯行**（②）
//
// **为什么不能直接把 `debug.traceback` 当 errfunc**（我第一版试了，两条都踩）：
//   1. **多一帧**。参考的 msghandler 是 C 函数、内部调 `luaL_traceback`（也是 C），
//      不产生 Lua 可见的帧；而本侧 `debug.traceback` 是库函数，从 msghandler 里
//      经 `try_call` 调它会多一层 C 帧，回溯顶部就多一行 `[C]: in ?`。
//      实测：本侧 4 行里第 1 行是 `[C]: in ?`，参考的第 1 行是 `[C]: in global 'error'`。
//   2. **非串消息的处理不同**。`debug.traceback` 对非串 msg 是**原样交回**
//      （那是 debug 库的规格，dbgdiff 钉着），而 `luaL_traceback` 走上面②③。
//      参考里这本来就是**两个不同的函数**（ldebuglib 的 db_traceback 与 lauxlib
//      的 luaL_traceback），CLI 用的是后者。
//
// 所以要做的是：从 lua.libs **导出一个 `luaL_traceback` 的对应物**（把
// `c_traceback` 的核心抽成不推帧的 C++ 函数），CLI 直接调它。顺带这条也回答了
// "为什么不复用 debug.traceback"——参考自己就没复用。
//
// **另一条独立的发现（记进 PLAN）**：现有差分网**从来没比过顶层回溯**。
// `vmdriver` 打 `ERR\t<值>`，`refrun` 打 `消息\nstack traceback:` 然后**没有帧**
// （它在 `lua_pcall` 返回之后才调 `luaL_traceback`，那时 Lua 帧已经全没了）。
// 所以"保护边界处的栈回溯"这一整面是盲区，CLI 是第一个撞上它的东西。
// 还有一个待查的问题：参考在 main chunk 之下有一帧 `[C]: in ?`（来自
// `lua_pcall` 建的 C CallInfo），而本侧 `try_call` 不建 CI ⇒ 回溯**少最后一帧**。
// 要不要给保护边界补一帧 C CallInfo 是个 VM 级决策（它会影响 debug.getinfo 的
// 层级计数、钩子层级、错误位置的 skip），**不在本刀动**。

/// 警告状态机（参考 lauxlib.c 的 warnfon/warnfcont/checkcontrol + lua.c 的
/// 启动 `@off`）。**库本身不打印**（`warn_fn` 默认 nullptr ⇒ 静默丢弃），
/// 打印是宿主的事，所以两侧默认都不出声；CLI 在这里把它接上。
bool g_warn_on = true;
void cli_warn(state::VM&, const std::string& msg, bool tocont) {
  // 控制消息：只在 tocont==0 且首字符是 '@' 时生效（实测 checkcontrol 的判据），
  // 且**永不打印**。
  if (!tocont && !msg.empty() && msg[0] == '@') {
    if (msg == "@off") g_warn_on = false;
    else if (msg == "@on") g_warn_on = true;
    return;
  }
  if (!g_warn_on) return;
  std::fprintf(stderr, "Lua warning: %s%s", msg.c_str(), tocont ? "" : "\n");
}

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
int run_loaded(state::VM& vm, int func, int narg) {
  // **暂时不挂 msghandler**（栈回溯的规格见上面那段注释）。
  // 顺带记一条踩过的坑：msgh **必须插在函数之下**（参考 lua.c:165 的
  // `lua_insert(L, base)`）。我第一版以为"本侧 errfunc 只是个槽号，放哪儿都行"
  // ——**错了**：函数一开帧，`func+1` 就是它的第一个局部槽，msgh 放在函数之上
  // 会被第一个赋值踩掉，于是 `raise_value` 读 errfunc 读到一个局部变量并把它
  // 当函数调，症状是错误直接变成 "error in error handling"（而不是"少了回溯"）。
  // 参考那个 lua_insert 不是 `lua_pcall` 的索引要求，是**存活性**要求。
  const auto r = vm.try_call(func, narg, 0);
  vm.top() = func;
  if (r) return 0;
  return report(vm, vm.s(static_cast<int>(r.error().value.raw())));
}

/// 参考 `dostring`：`-e` 的 chunkname 是 "=(command line)"，mode 是 "t"
/// （**文本 only**：命令行上给二进制没意义）。
int do_string(state::VM& vm, const char* src, bool strict) {
  std::string err;
  const int func =
      load::load_text_chunk(vm, src, "=(command line)", "t", err, strict);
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
      stdin_mode ? load::load_stdin_chunk(vm, err, "bt", strict)
                 : load::load_file_chunk(vm, name, err, "bt", strict);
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

/// 参考 `pmain` 里除 REPL/环境之外的全部动作。返回 0 = 出过错。
int real_run(int argc, char** argv, const Args& a) {
  gc::RootTable roots;
  gc::Collector collector{roots};
  state::VM vm{collector};
  // 参考 main：`lua_gc(L, LUA_GCSTOP)` 在**建状态期间**停 GC。本侧的装配不做
  // 分配重试路径，但照抄语义（也让 `collectgarbage("isrunning")` 的初值对得上）。
  collector.set_internal_stop(true);

  if (a.version) {
    // 刻意不与参考逐字同：这不是 Lua，是 0-based 方言。clidiff 归一化掉这一行。
    std::printf("Luacpp 0.1 (Lua 5.5.1 dialect, 0-based)\n"
                "Copyright (C) 1994-2026 Lua.org, PUC-Rio\n");
  }

  load::open(vm);
  libs::open(vm);
  vm.warn_fn = &cli_warn;
  // 参考 lua.c:753-754：`LUA_GCRESTART` + `LUA_GCGEN`。**这条关掉的是
  // PLAN:502 记的已知偏差**（"库默认增量、CLI 默认分代"，之前没切，于是
  // `collectgarbage("generational")` 的首次返回值两侧不同）。
  collector.set_internal_stop(false);
  collector.set_generational(true);

  create_arg_table(vm, argc, argv, a.script);

  // 参考 lua.c:358：独立解释器**默认关警告**，`-W` 才开。
  g_warn_on = a.warn_on;

  // -e 语句按顺序跑（参考 runargs）
  for (int i = 1; i < a.optlim && i < argc; i++) {
    if (argv[i][0] != '-' || argv[i][1] != 'e') continue;
    const char* extra = argv[i] + 2;
    if (*extra == '\0') extra = argv[++i];
    if (do_string(vm, extra, !a.compat) != 0) return 0;
  }

  int rc = 1;
  if (a.script > 0) {
    // `--` 之后那个 `-` 不当 stdin（参考 handle_script 的那个 strcmp(argv[-1],"--")）
    const bool after_ddash = a.ddash && a.script > 0 &&
                             std::strcmp(argv[a.script - 1], "--") == 0;
    if (do_script(vm, argv[a.script], after_ddash, !a.compat) != 0) rc = 0;
  } else if (!a.version) {
    // 参考：tty ⇒ REPL（本刀未做），非 tty ⇒ 把 stdin 当文件跑
    if (isatty(fileno(stdin))) {
      message("interactive mode is not implemented; pipe a script or give a file");
      return 0;
    }
    std::string err;
    const int func = load::load_stdin_chunk(vm, err, "bt", !a.compat);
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
  return rc;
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
    else if (a == "-l" || a == "-ll" || a == "-o") has_compile_flag = true;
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
  return real_run(argc, argv, a) == 1 ? EXIT_SUCCESS : EXIT_FAILURE;
}
