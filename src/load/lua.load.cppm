// 加载粘合（M5a；M5b-2b 缺口 ② 接上加载期 GC 安全点 + 锚点）。
//
// 参考里这件事分散在 lundump/ldo（f_parser）+ lua_load：常量在 Proto 里
// 本就是 TValue（串已 intern）；本侧 Proto 是编译器侧结构（串是
// std::string），加载期一次性 intern 成 Value（RProto::k）。Proto 树由
// VM 持有（M5a 不做 chunk 级回收）；嵌套 Proto 经 RProto::p 递归。
//
// ---------------- 加载期的 GC（缺口 ②，2026-10-30） ----------------
// 加载期**有** GC，而且有两个来源，两者都不许假装不存在：
//   1. `reallocate` 失败路径里的**紧急 full_gc**（lmem.c 语义，缺口 ④ 用
//      `--max-mem` 压出来的就是它）。它挂在任意一次分配上，不受"安全点"约束。
//   2. 两处显式安全点（参考 llex.c:146 / lparser.c:850），本侧同位。
// 只要这两处存在，"对象已分配但只活在 C++ 局部变量里"这段窗口就是 UAF，
// 而不是理论隐患——`--max-mem=200` 跑一个七行的 chunk 就能稳定复现
// （load_proto 里 new_rproto 之后 intern 常量失败 → 紧急回收 sweep 掉那个
// 还没挂上任何根的 RProto → 回头 rp->k.push_back 读已释放内存）。
//
// 机制照抄参考：**锚点**。`Collector::anchor_obj` 把对象钉在一张有根的表里
// （对象映到自己），解锚就是把那个键置 nil。规则很简单——
// **谁被 C++ 局部变量握着，谁就必须在锚点表上；挂上根之后立刻解锚。**
// 顺序不能反：先开安全点再补锚，中间每个提交都带 UAF。
//
// 本模块的锚点链（自底向上）：
//   子 RProto ──┐
//               ├─→ 父 RProto::p ──→ 主闭包 Closure::p ──→ VM 栈（根）
//   常量串 ─────┘（父有锚时随 RProto::k 可达）
// 每个对象"从出生到挂上根"那一段由自己的锚覆盖，挂上后马上解。
module;
#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

export module lua.load;

import lua.core;
import lua.obj;
import lua.state;
import lua.gc;
import lua.proto;
import lua.vm;
import lua.ast;
import lua.dump;
import lua.parse;

export namespace lua::load {

using state::Closure;
using state::RProto;
using state::UpVal;
using state::VM;

/// LUAI_MAXSHORTLEN（luaconf.h:64，= 40）。**短串不需要池**：它们由
/// internshrstr 全局归一，天然同一份对象。
inline constexpr std::size_t kMaxShortLen = 40;

/// 递归建 RProto：**返回的 proto 仍然锚着**，由调用方（父 proto 或 load_main）
/// 把它挂上一个已有根的对象之后解锚。这个"不自己解锚"的约定是刻意的——
/// 在本函数末尾解锚等于"交出去的那一格还没接上就松手"。
inline const RProto* load_proto(
    VM& vm, const proto::Proto& p,
    std::unordered_map<std::string, Value>* strpool = nullptr) {
  gc::Collector& g = vm.gc_;
  RProto* rp = vm.new_rproto();  // 可回收：常量表里的串靠它被标（M5b-2a）
  g.anchor_obj(reinterpret_cast<GCObject*>(rp));  // 锚：此刻只活在 C++ 局部里
  rp->src = &p;
  rp->k.reserve(p.k.size());
  for (const auto& c : p.k) {
    Value v;
    switch (c.tag) {
      case proto::Constant::Nil: set_nil(&v); break;
      case proto::Constant::False: set_bool(&v, false); break;
      case proto::Constant::True: set_bool(&v, true); break;
      case proto::Constant::Int: set_int(&v, c.i); break;
      case proto::Constant::Flt: set_flt(&v, c.n); break;
      case proto::Constant::Str: {
        // **长串在一个 chunk 内只留一份**（参考 llex.c:135 anchorstr，空格
        // 是查 `ls->h`；lundump.c:145 loadString 的 S->h 是同一件事的两条路）。
        // 短串本来就被 internshrstr 归一，这里只管长串。少了它，同一个字面量
        // 写在两个函数里就是两个对象：literals.lua:228 的
        // `getadd(s1) == getadd(foo2())` 实测不成立。
        // 池子只借用**已挂上 rp->k 的第一份**：那些串随已锚的 proto 可达，
        // 所以池里存裸 Value 不会变成悬垂引用（与参考把串压栈锚住同构）。
        if (c.s.size() > kMaxShortLen && strpool != nullptr) {
          if (const auto it = strpool->find(c.s); it != strpool->end()) {
            v = it->second;
            break;
          }
        }
        vm.set_str(&v, c.s);
        if (c.s.size() > kMaxShortLen && strpool != nullptr)
          strpool->emplace(c.s, v);
        break;
      }
    }
    rp->k.push_back(v);
    // **屏障，不是可选项**（lundump.c:160-176 / lparser.c:780 每个常量都上
    // 一道 luaC_objbarrier）。为什么加载期也需要：`load_safety_point` 让分代
    // minor 能在一半构造好的 proto 上跑周期，父 proto 因此可能**先变老**，
    // 之后才写进去的常量/子 proto 就是"老指新"——没有屏障的话下一轮 minor
    // 直接把这个 proto 收掉（实测：--gc-gen 跑大常量表的程序，OP_CLOSURE
    // 读已释放的 RProto，asan 报 heap-use-after-free）。锚只管"活着"，
    // 不管"被扫到"；跨代的可达性只有屏障能保证。
    if (v.is_collectable())
      g.barrier_gc(reinterpret_cast<GCObject*>(rp),
                   reinterpret_cast<GCObject*>(gc_value(&v)));
    // 安全点 #1（= 参考 llex.c:146 intern 出新短串之后的 luaC_checkGC）。
    // 位置很要紧：必须在 push_back **之后**——串还在局部 v 里的时候扫它，
    // 扫到的就是一个只活在 C++ 局部里的对象，而那正是锚点要管的窗口，
    // 只不过管的是"串"这一格，而串由已锚的 rp->k 覆盖，不必单独钉。
    g.load_safety_point();
  }
  for (const auto& sub : p.p) {
    const RProto* child = load_proto(vm, *sub, strpool);  // 子返回时仍锚着
    rp->p.push_back(child);                      // 挂上：rp 有锚 → 子可达
    g.barrier_gc(reinterpret_cast<GCObject*>(rp),
                 reinterpret_cast<GCObject*>(const_cast<RProto*>(child)));
    // ↑ 同上一条：lundump.c:256 的 luaC_objbarrier(L, f, f->p[i])。
    g.unanchor_obj(reinterpret_cast<GCObject*>(const_cast<RProto*>(child)));
    // 安全点 #2（= 参考 lparser.c:850，close_func 末尾 shrink 完 vector 之后）。
    // 本侧没有 shrink（vector 自己管），但"一个 proto 在此收口"这个时机同构。
    g.load_safety_point();
  }
  return rp;
}

/// 主入口（= 参考 `f_parser` + `luaY_parser` 的合并）：接管 Proto 树，建主闭包
/// （upvalue 0 = _ENV，闭态上值持 globals 表——参考 luaF_initupvals 的等价物），
/// **把闭包压上当前线程栈**（栈是根），然后解掉本模块加的最后一个锚。
///
/// 为什么由它压栈、而不是把裸指针交回调用方自己 push：交回去之后"调用方还没
/// push"那段窗口又得靠一条锚来盖，而那条锚只能由调用方解——契约一旦写成
/// "调用方必须在下一次分配之前 push"，迟早有人忘。参考同样是 f_parser 自己
/// `setclLvalue2s(L, L->top.p++, cl)`。返回闭包所在**槽索引**。
inline int load_main(VM& vm, std::unique_ptr<proto::Proto> p,
                     obj::Table* env = nullptr) {
  gc::Collector& g = vm.gc_;
  if (env == nullptr) env = vm.globals;
  vm.protos.push_back(std::move(p));  // 宿主内存，非 GC 对象
  // 串池是**每个 chunk 一份**（参考的 LexState::h / LoadState::h 都是这个
  // 生命周期）。放在这里而不是 load_proto 里，嵌套 proto 才会共用它。
  std::unordered_map<std::string, Value> strpool;
  const RProto* rp = load_proto(vm, *vm.protos.back(), &strpool);  // rp 有锚
  Closure* cl = vm.new_lua_closure(rp);  // 可失败分配：rp 有锚，死不了
  g.anchor_obj(reinterpret_cast<GCObject*>(cl));
  // **luaF_initupvals（lfunc.c:35）：每个上值先建一个闭态、值为 nil 的
  // UpVal**。binary chunk（`load(string.dump(f), "", "b")`）的 upvalue 在
  // 加载时全是 nil，只有 `load` 的 env 会覆盖第 1 个；`debug.getupvalue(f, 2)`
  // 对没覆盖到的必须看到 nil 的**值**，而不是空指针 —— 空的会在
  // `uv_ref(uv)` 直接 SIGSEGV（calls.lua:427 的现场）。
  // 必须在锚之后分配：`new_upval` 可失败，cl 此刻只活在 C++ 局部里；
  // 每个新上值**立刻**写进 cl->upvals（随锚可达）再做下一次分配。
  for (auto& u : cl->upvals) {
    UpVal* uv = vm.new_upval();
    uv->closed = true;
    u = uv;
    g.barrier_gc(reinterpret_cast<GCObject*>(cl),
                 reinterpret_cast<GCObject*>(uv));
  }
  g.unanchor_obj(
      reinterpret_cast<GCObject*>(const_cast<RProto*>(rp)));  // cl->p 已持它
  // `load` 的 env 写进第 1 个上值（参考 load_aux 的 lua_setupvalue(L, -2, 1)；
  // 名字不是 `_ENV` 也照样写第 1 个）。
  if (!cl->upvals.empty()) {
    set_gc(&cl->upvals[0]->value, reinterpret_cast<GCObject*>(env));
    g.barrier_gc(reinterpret_cast<GCObject*>(cl),
                 reinterpret_cast<GCObject*>(cl->upvals[0]));  // lfunc.c:56
  }
  g.load_safety_point();  // 此刻 cl->p / cl->upvals 都填完了

  const int slot = vm.top();
  Value cv;
  state::set_closure(&cv, cl);
  vm.push(cv);  // 栈是根（traverse_thread 扫 [0, top)）
  g.unanchor_obj(reinterpret_cast<GCObject*>(cl));
  return slot;
}

/// 便捷：注册轻 C 函数到 globals
inline void set_cfn(VM& vm, std::string_view name, state::CFn f) {
  Value k;
  vm.set_str(&k, name);
  Value v;
  state::set_cfunction(&v, f);
  vm.gc_.t_set(vm.globals, k, v);
}

/// 参考 f_parser（ldo.c:1130-1156）里"一份源 → 一个闭包压栈"的那一段。波 3 的
/// 三个入口（load / loadfile / dofile）与 require 的 Lua searcher 共用这一条。
///
/// * `file_semantics`：参考 luaL_loadfilex 的 skipcomment（BOM + shebang）。
///   **只有读文件才为真**：`load("\xEF\xBB\xBFreturn 1", "c")` 在参考里是语法错
///   `[string "c"]:1: unexpected symbol near '<\239>'`（实测），BOM 不在 load 跳。
/// * `mode`：**nullptr 才是"缺席"**（参考的 `const char* mode`，NULL ⇒ "bt"，
///   ldo.c:1132）。空串是用户显式给的 mode，要照它报错——实测
///   `load("return 1", nil, "")` 得 "attempt to load a text chunk (mode is '')"。
///   判据是 `strchr(mode,'b'/'t')`，所以 "tb"/"btx" 放行、"T" 拒文本（实测）。
///   消息**不带位置前缀**：checkmode 是先 push 消息再 throw，位置前缀只有
///   词法/语法错那条路才加。（本侧第一版用 string_view 传 mode，把"空串"当成了
///   "缺席"，那一格就静默放行了 —— 是 md-empty 那格语料抓的。）
/// * 大写 'B'（参考的 fixed-buffer undump）在这里**没有对应程序**：lbaselib.c 的
///   getMode 在进 VM 之前就把含 'B' 的 mode 判成 bad argument，Lua 侧到不了这一支。
/// * chunkname 是**带前缀的原样**（"@path" / "=stdin" / 用户给的串）；渲染成错误
///   消息里的样子由 luaO_chunkid 的对应物负责（三条截断分支现在由 dbgdiff 的
///   cs-* 格钉住，边界值另见 lex_tests L8）。
/// * 二进制判定**只看首字节** 0x1b，不看四字节签名（实测 `load("\027x","c")` 走
///   undump 并报 `c: bad binary format (truncated chunk)`）。本侧此前判的是
///   `starts_with("\x1bLua")`，两字节输入会被误当文本 —— 波 3 实测改掉的偏差。
inline int load_chunk(VM& vm, std::string src, const std::string& chunkname,
                      const char* mode, bool file_semantics, std::string& err,
                      bool default_strict = false,
                      const std::set<std::string>* predeclared = nullptr) {
  // **chunkname 在参考里走的是 C 串 API**：lua_load 用 `luaS_new(chunkname)`
  // （strlen），luaL_loadfilex 用 `lua_pushfstring("@%s", filename)`（也停在 NUL）。
  // 于是名字里带 NUL 时后面全丢，而**源文本本身不丢**（luaL_loadbufferx 是带长度
  // 的 luaS_newlstr）。实测：`load("return 1", "a\0b")` 之后 getinfo 的 source
  // 长度是 1（"a"），short_src 是 `[string "a"]`（12 字节，带收尾的 `"]`）——
  // 本侧第一版把三个字节整个交了出去，dbgdiff 的 cs-z 格当场翻脸。
  const std::size_t z = chunkname.find('\0');
  const std::string name =
      z == std::string::npos ? chunkname : chunkname.substr(0, z);
  if (file_semantics && parse::loadfile_semantics(src) &&
      src.starts_with("\n\x1b")) {
    // 参考 lauxlib.c:841：shebang 之后紧跟二进制签名时，那个"为了行号借来的"
    // 换行要撤掉（`lf.n = 0`），否则签名不在首字节、走不到 undump。
    // 官方 files.lua 的 "loading binary file with initial comment" 测的就是它。
    src.erase(0, 1);
  }
  const char* const m = mode != nullptr ? mode : "bt";
  const bool binary = !src.empty() && src[0] == '\x1b';
  if (std::strchr(m, binary ? 'b' : 't') == nullptr) {
    err = std::string("attempt to load a ") + (binary ? "binary" : "text") +
          " chunk (mode is '" + m + "')";
    return -1;
  }
  std::unique_ptr<proto::Proto> p;
  if (binary) {
    std::vector<std::uint8_t> bytes(src.begin(), src.end());
    auto r = dump::read(std::move(bytes), name);
    if (!r) {
      err = r.error();
      return -1;
    }
    p = std::move(*r);
  } else {
    ast::Arena arena;  // 只在解析期间需要；Proto 交出去时自带所有权
    parse::Parser::Options o;
    // 默认 false = 参考语义（差分网跑这个）。CLI 的**顶层 chunk** 传 true
    // （ADR-0011：方言默认严格），`--lua55-compat` 才退回 false。
    o.default_strict = default_strict;
    // 严格模式的免声明名单。默认 nullptr ⇒ 只有 `global` 语句声明过的名字可用
    // （差分网就是这个口径，它们语料里都写了 global）。CLI 传"实际装上的全局"
    // 推导出来的那一份，见 VM::collect_global_names。
    o.predeclared_globals = predeclared;
    parse::Parser ps(src, name, arena, o);
    auto chunk = ps.parse_chunk();
    if (!chunk) {
      // message 是"chunkid:line: body"的完整渲染（0-based 行号，方言）
      err = chunk.error().message;
      return -1;
    }
    p = ps.take_proto();
  }
  return load_main(vm, std::move(p));
}

/// 读一个流到结束。**用 stdio 而不是 ifstream**，三处都是实测逼出来的：
///   1. 参考的 errfile 文案是 "cannot open <p>: <strerror>" / "cannot read <p>"
///      ——后者**永远不带 strerror**，因为 lauxlib.c:855 在查 ferror 之前把
///      errno 清成 0 了（而 5.5 的 errfile 是 `if (err != 0)` 才拼 strerror，
///      lauxlib.c:777 —— 原注释 "no useful error number until here"）。
///   2. `readable()` 对**目录**返回真（glibc 的 fopen 对目录成功），于是这里
///      真会读到目录：ifstream 抛 std::__ios_failure → 无人接 → terminate
///      （本侧实测 core dump），而 fread 只是返回短读 + ferror。
///   3. 参考的 getF 也是 fread，连"短读但没出错"的判据都一样。
inline bool read_stream(std::FILE* f, std::string& src, std::string& err,
                        const std::string& name) {
  char buf[8192];
  for (;;) {
    const std::size_t got = std::fread(buf, 1, sizeof(buf), f);
    src.append(buf, got);
    if (got < sizeof(buf)) {
      if (std::ferror(f)) {
        err = "cannot read " + name;  // 不带 strerror，见上面第 1 条
        return false;
      }
      break;
    }
  }
  return true;
}

/// luaL_loadfilex(L, path, mode) 的对应物（波 1-B 起给 require 的 Lua searcher
/// 用；mode 留空 = 参考的 NULL = "bt"，require 走的就是这一条）。与 vmdriver 走
/// **同一条**加载链，差别只在 chunkname 是 "@path"（参考同判据），以及失败要把
/// 消息交回调用方而不是打印。
inline int load_file_chunk(VM& vm, const std::string& path, std::string& err,
                           const char* mode = nullptr,
                           bool default_strict = false,
                           const std::set<std::string>* predeclared = nullptr) {
  std::FILE* f = std::fopen(path.c_str(), "r");
  if (f == nullptr) {
    const int en = errno;  // 参考：calls to the Lua API may change errno
    err = "cannot open " + path;
    if (en != 0) err += std::string(": ") + std::strerror(en);
    return -1;
  }
  std::string src;
  const bool ok = read_stream(f, src, err, path);
  std::fclose(f);
  if (!ok) return -1;
  return load_chunk(vm, std::move(src), "@" + path, mode,
                    /*file_semantics=*/true, err, default_strict, predeclared);
}

/// luaL_loadfilex(L, NULL, mode)：参考读 **stdin**，chunkname 是 "=stdin"
/// （lauxlib.c:828-831），于是 errfile 里的文件名是剥掉前缀的 "stdin"。
/// 官方套件没有零实参的 loadfile/dofile（实测 grep 过 *.lua），但 `loadfile()`
/// 与 `dofile()` 这两个写法在用户脚本里合法，照抄而不是报错。
inline int load_stdin_chunk(VM& vm, std::string& err, const char* mode = nullptr,
                            bool default_strict = false,
                            const std::set<std::string>* predeclared = nullptr) {
  std::string src;
  if (!read_stream(stdin, src, err, "stdin")) return -1;
  return load_chunk(vm, std::move(src), "=stdin", mode, /*file_semantics=*/true,
                    err, default_strict, predeclared);
}

/// luaL_loadbufferx(L, s, len, name, mode) 的对应物：`load(串或数字, ...)`。
/// **不走 file_semantics**（BOM/shebang 只在读文件时跳，实测）。
inline int load_text_chunk(VM& vm, std::string src, const std::string& chunkname,
                           const char* mode, std::string& err,
                           bool default_strict = false,
                           const std::set<std::string>* predeclared = nullptr) {
  return load_chunk(vm, std::move(src), chunkname, mode,
                    /*file_semantics=*/false, err, default_strict, predeclared);
}

/// lua_dump 的对应物（lundump.c:905 luaU_dump）。**不需要第二份 dumper**：
/// RProto 留着 `src`（编译期完整 Proto，含 lineinfo/abslineinfo/locvars/上值名），
/// 那是 ADR-0007"运行时不搬走调试信息"留下的现账。
/// 调用方负责先判"是 Lua 函数"（参考 str_dump 的 luaL_argcheck）。
inline std::string dump_chunk(VM& vm, const Value& f, bool strip) {
  const state::RProto* rp = state::cl_value(&f)->p;
  std::vector<std::uint8_t> bytes;
  dump::write(bytes, *rp->src, strip);
  return std::string(reinterpret_cast<const char*>(bytes.data()), bytes.size());
}

inline void open(VM& vm) {
  vm::setup(vm);
  // 钩子在装配期装：require 的 Lua searcher 用它加载文件，而 lua.libs 在
  // lua.load 之下（模块依赖方向），拿不到 load_file_chunk 本体。
  // 无捕获 lambda 而不是函数指针：CLI 那一刀给这三个入口加了 `default_strict`
  // 尾参（有默认值），签名就不再匹配那几个钩子的类型了。这里**一律走默认值
  // false = 参考语义**——`load`/`loadfile`/`require` 的严格性不跟 CLI 旗标走，
  // 差分网钉的就是这个（改了会让 basediff 变红）。
  vm.load_file_fn = [](VM& v, const std::string& path, std::string& e,
                       const char* m) { return load_file_chunk(v, path, e, m); };
  vm.load_stdin_fn = [](VM& v, std::string& e, const char* m) {
    return load_stdin_chunk(v, e, m);
  };
  vm.load_text_fn = [](VM& v, std::string src, const std::string& name,
                       const char* m, std::string& e) {
    return load_text_chunk(v, std::move(src), name, m, e);
  };
  vm.dump_fn = &dump_chunk;
}

}  // namespace lua::load
