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
#include <string>
#include <string_view>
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

/// 递归建 RProto：**返回的 proto 仍然锚着**，由调用方（父 proto 或 load_main）
/// 把它挂上一个已有根的对象之后解锚。这个"不自己解锚"的约定是刻意的——
/// 在本函数末尾解锚等于"交出去的那一格还没接上就松手"。
inline const RProto* load_proto(VM& vm, const proto::Proto& p) {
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
      case proto::Constant::Str: vm.set_str(&v, c.s); break;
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
    const RProto* child = load_proto(vm, *sub);  // 子返回时仍锚着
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
  const RProto* rp = load_proto(vm, *vm.protos.back());  // rp 有锚
  Closure* cl = vm.new_lua_closure(rp);  // 可失败分配：rp 有锚，死不了
  g.anchor_obj(reinterpret_cast<GCObject*>(cl));
  g.unanchor_obj(
      reinterpret_cast<GCObject*>(const_cast<RProto*>(rp)));  // cl->p 已持它
  // 上值不单独钉锚：从 new_upval 到写进 cl->upvals[0] 之间**没有任何可失败
  // 分配**（set_gc 只写字段）。这不是运气——是这条链上刻意不塞分配。
  UpVal* env_uv = vm.new_upval();  // 可失败分配：cl 有锚
  env_uv->closed = true;
  set_gc(&env_uv->value, reinterpret_cast<GCObject*>(env));
  if (!cl->upvals.empty()) {
    cl->upvals[0] = env_uv;
    g.barrier_gc(reinterpret_cast<GCObject*>(cl),
                 reinterpret_cast<GCObject*>(env_uv));  // lfunc.c:56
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

/// 装配一个可运行 VM（collector 由宿主持有）
/// luaL_loadfilex(L, path, "bt") 的对应物（波 1-B 起给 require 的 Lua searcher
/// 用；波 3 的 load/loadfile/dofile 会共用这一条）。
///
/// 与 vmdriver 走**同一条**加载链（shebang/BOM → 解析 → load_main），差别只在
/// chunkname 是 "@path"（参考的 lua_load 同判据），以及失败要把消息交回调用方
/// 而不是打印。**mode 参数暂不实现**（"t"/"b" 的拒收文案在波 3 补，require 用的
/// 是 "bt" 恒放行）。
inline int load_file_chunk(VM& vm, const std::string& path, std::string& err) {
  // **用 stdio 而不是 ifstream**，两处都是实测逼出来的：
  //   1. 参考的 errfile 文案是 "cannot open <p>: <strerror>" / "cannot read <p>"
  //      ——后者**永远不带 strerror**，因为 lauxlib.c:855 在查 ferror 之前把
  //      errno 清成 0 了（原注释 "no useful error number until here"）。
  //   2. `readable()` 对**目录**返回真（glibc 的 fopen 对目录成功），于是这里
  //      真会读到目录：ifstream 抛 std::__ios_failure → 无人接 → terminate
  //      （本侧实测 core dump），而 fread 只是返回短读 + ferror。
  //   3. 参考的 getF 也是 fread，连"短读但没出错"的判据都一样。
  std::FILE* f = std::fopen(path.c_str(), "r");
  if (f == nullptr) {
    const int en = errno;  // 参考：calls to the Lua API may change errno
    err = "cannot open " + path;
    if (en != 0) err += std::string(": ") + std::strerror(en);
    return -1;
  }
  std::string src;
  char buf[8192];
  for (;;) {
    const std::size_t got = std::fread(buf, 1, sizeof(buf), f);
    src.append(buf, got);
    if (got < sizeof(buf)) {
      if (std::ferror(f)) {
        std::fclose(f);
        err = "cannot read " + path;  // 不带 strerror，见上面第 1 条
        return -1;
      }
      break;
    }
  }
  std::fclose(f);
  parse::loadfile_semantics(src);  // BOM + shebang（luaL_loadfilex 语义）
  const std::string chunkname = "@" + path;
  std::unique_ptr<proto::Proto> p;
  if (src.starts_with(std::string_view("\x1bLua"))) {  // 二进制 chunk
    std::vector<std::uint8_t> bytes(src.begin(), src.end());
    auto r = dump::read(std::move(bytes), chunkname);
    if (!r) {
      err = r.error();
      return -1;
    }
    p = std::move(*r);
  } else {
    ast::Arena arena;  // 只在解析期间需要；Proto 交出去时自带所有权
    parse::Parser::Options o;
    parse::Parser ps(src, chunkname, arena, o);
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

inline void open(VM& vm) {
  vm::setup(vm);
  // 钩子在装配期装：require 的 Lua searcher 用它加载文件，而 lua.libs 在
  // lua.load 之下（模块依赖方向），拿不到 load_file_chunk 本体。
  vm.load_file_fn = &load_file_chunk;
}

}  // namespace lua::load
