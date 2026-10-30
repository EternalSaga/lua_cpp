// 加载粘合（M5a）：编译器 Proto → 运行时 RProto/闭包。
//
// 参考里这件事分散在lundump/ldo（f_parser）+ lua_load：常量在 Proto 里
// 本就是 TValue（串已 intern）；本侧 Proto 是编译器侧结构（串是
// std::string），加载期一次性 intern 成 Value（RProto::k）。Proto 树由
// VM 持有（M5a 不做 chunk 级回收）；嵌套 Proto 经 RProto::p 递归。
module;
#include <memory>
#include <string_view>

export module lua.load;

import lua.core;
import lua.obj;
import lua.state;
import lua.gc;
import lua.proto;
import lua.vm;

export namespace lua::load {

using state::Closure;
using state::RProto;
using state::UpVal;
using state::VM;

/// 递归建 RProto：常量 intern（Str → TString*），嵌套自顶向下
inline const RProto* load_proto(VM& vm, const proto::Proto& p) {
  RProto* rp = vm.new_rproto();  // 可回收：常量表里的串靠它被标（M5b-2a）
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
  }
  for (const auto& sub : p.p) rp->p.push_back(load_proto(vm, *sub));
  return rp;
}

/// 主入口：接管 Proto 树，建主闭包（upvalue 0 = _ENV，闭态上值持
/// globals 表——参考 lapi.c f_parser 给主线程 env 的等价物）。
/// 加载期不跑 GC（本模块没有 check_gc 安全点，压力模式也只挂在 execute
/// 循环上），所以"对象已分配但还没挂上任何根"这段窗口是安全的。参考在
/// llex.c:146 / lparser.c:850 有加载期安全点，它靠 luaD_anchorobj 把半成品
/// 钉在扫描表上（lparser.c:luaY_parser）——那套锚点等接线加载期安全点时一起补。
inline Closure* load_main(VM& vm, std::unique_ptr<proto::Proto> p,
                          obj::Table* env = nullptr) {
  if (env == nullptr) env = vm.globals;
  vm.protos.push_back(std::move(p));
  const RProto* rp = load_proto(vm, *vm.protos.back());
  Closure* cl = vm.new_lua_closure(rp);
  UpVal* env_uv = vm.new_upval();
  env_uv->closed = true;
  set_gc(&env_uv->value, reinterpret_cast<GCObject*>(env));
  if (!cl->upvals.empty()) cl->upvals[0] = env_uv;
  return cl;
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
inline void open(VM& vm) { vm::setup(vm); }

}  // namespace lua::load
