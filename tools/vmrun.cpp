// 调试工具：跑一段源码，打印结果值或错误消息（vm_tests 排错用）
#include <cstdint>
#include <expected>
#include <print>
#include <string>
#include <vector>

import lua.core;
import lua.err;
import lua.obj;
import lua.state;
import lua.vm;
import lua.load;
import lua.gc;
import lua.parse;
import lua.ast;
import lua.proto;

using namespace lua;
using state::VM;
using state::kMultRet;

static int c_pcall(VM& vm, int base, int narg) {
  auto r = vm.try_call(base, narg - 1, kMultRet);
  if (!r) {
    const Value e = vm.s(static_cast<int>(r.error().value.raw()));
    set_bool(&vm.s(base), false);
    vm.s(base + 1) = e;
    return 2;
  }
  const int n = vm.top() - base;
  vm.ensure(base + n + 1);
  for (int i = n; i > 0; i--) vm.s(base + i) = vm.s(base + i - 1);
  set_bool(&vm.s(base), true);
  return 1 + n;
}
static int c_error(VM& vm, int base, int) {
  const Value v = vm.s(base);
  if (is_string(&v)) vm.error(std::string(vm.string_view_of(v)), true);
  vm.push(v);
  throw Raise{SlotIndex{vm.top() - 1}, DeoptReason::Error};
}
static int c_type(VM& vm, int base, int) {
  vm.set_str(&vm.s(base), vm.typename_of(vm.s(base).tt));
  return 1;
}
static int c_setmt(VM& vm, int base, int) {
  obj::gco2t(gc_value(&vm.s(base)))->metatable = obj::gco2t(gc_value(&vm.s(base + 1)));
  return 0;
}

int main(int argc, char** argv) {
  if (argc < 2) return 2;
  gc::RootTable roots;
  gc::Collector collector{roots};
  state::VM vm{collector};
  ast::Arena arena;
  load::open(vm);
  load::set_cfn(vm, "pcall", c_pcall);
  load::set_cfn(vm, "error", c_error);
  load::set_cfn(vm, "type", c_type);
  load::set_cfn(vm, "setmt", c_setmt);

  std::string src;
  for (int i = 1; i < argc; i++) { src += argv[i]; src += "\n"; }
  bool strict = src.starts_with("--strict");
  if (strict) src = src.substr(9);

  parse::Parser::Options o;
  o.default_strict = strict;
  parse::Parser p(src, "@vmrun", arena, o);
  auto chunk = p.parse_chunk();
  if (!chunk) {
    std::print("COMPILE ERROR: {}\n", chunk.error().body);
    return 1;
  }
  auto main_cl = load::load_main(vm, p.take_proto());
  const int func = vm.top();
  Value cv;
  state::set_closure(&cv, main_cl);
  vm.push(cv);
  auto r = vm.try_call(func, 0, kMultRet);
  if (!r) {
    const Value& e = vm.s(static_cast<int>(r.error().value.raw()));
    if (is_string(&e))
      std::print("ERROR: [{}]\n", vm.string_view_of(e));
    else
      std::print("ERROR: <non-string tt={:#x}>\n", static_cast<unsigned>(e.tt));
    return 1;
  }
  std::print("OK {} results:", vm.top() - func);
  for (int i = func; i < vm.top(); i++) {
    const Value& v = vm.s(i);
    std::string s;
    switch (v.tt) {
      case tt::VNIL: s = "nil"; break;
      case tt::VTRUE: s = "true"; break;
      case tt::VFALSE: s = "false"; break;
      case tt::VNUMINT: s = std::format("{}i", v.payload.i); break;
      case tt::VNUMFLT: s = std::format("{:.17g}f", v.payload.n); break;
      case tt::ctb(tt::VSHRSTR):
      case tt::ctb(tt::VLNGSTR):
        s = std::format("\"{}\"", vm.string_view_of(v));
        break;
      default: s = std::format("<tt={:#x}>", static_cast<unsigned>(v.tt)); break;
    }
    std::print(" {}", s);
  }
  std::print("\n");
  return 0;
}
