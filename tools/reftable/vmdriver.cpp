// VM 差分驱动（第八张网 vmdiff 专用）：读一个 .lua 文件，跑，按参考
// `tostring` 的规范格式逐行打印返回值（OK\t<v>）或错误（ERR\t<msg>）。
// 参考侧用真实 tostring；本侧用 float_tostr/int_tostr（floatdiff 已证
// 与参考 %.14g/%d 逐字节一致）。只支持核心语言（无 stdlib）。
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <print>
#include <set>
#include <sstream>
#include <string>

import lua.core;
import lua.err;
import lua.obj;
import lua.num;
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

// ---- 测试 C 函数（参考侧用同名 stdlib，语义对齐） ----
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
  if (is_string(&v)) vm.error(std::string(vm.string_view_of(v)), 1);
  vm.push(v);
  throw Raise{SlotIndex{vm.top() - 1}, DeoptReason::Error};
}
static int c_type(VM& vm, int base, int) {
  vm.set_str(&vm.s(base), vm.typename_of(vm.s(base).tt));
  return 1;
}
static int c_setmt(VM& vm, int base, int) {
  obj::gco2t(gc_value(&vm.s(base)))->metatable =
      obj::gco2t(gc_value(&vm.s(base + 1)));
  return 1;  // 返回首参 t（对齐 setmetatable(t,mt)→t；结果已在 base 槽）
}
static int c_rawset(VM& vm, int base, int) {
  // rawset(t, k, v)：绕过 __newindex 直写，返回 t（t 在 base 槽）
  auto* t = obj::gco2t(gc_value(&vm.s(base)));
  vm.gc_.t_set(t, vm.s(base + 1), vm.s(base + 2));
  return 1;
}
// ---- 分诊模式（官方套件缺口清单用，见 tools/reftable/triage.py） ----
static std::set<std::string> g_gaps;  // --triage 期间命中的缺失全局

/// 装在 _ENV 元表上的 __index：记录缺失名并报 "GAP:<name>"（带调用点行号，
/// 即"这个文件最早在哪一行、因为缺什么跑不下去"）。
static int c_gap_probe(VM& vm, int base, int) {
  const Value& k = vm.s(base + 1);  // __index(t, k)
  std::string name =
      is_string(&k) ? std::string(vm.string_view_of(k)) : "<non-string key>";
  g_gaps.insert(name);
  vm.error("GAP:" + name, 1);
}

// 规范 tostring：nil/bool/num/int/串（table/function 打印类型名，语料避免）
static void print_canonical(VM& vm, const Value& v) {
  char buff[num::kN2SBuf];
  switch (v.tt) {
    case tt::VNIL: std::fputs("nil", stdout); break;
    case tt::VTRUE: std::fputs("true", stdout); break;
    case tt::VFALSE: std::fputs("false", stdout); break;
    case tt::VNUMINT:
      std::fwrite(buff, 1, num::int_tostr(v.payload.i, buff, sizeof(buff)), stdout);
      break;
    case tt::VNUMFLT:
      std::fwrite(buff, 1, num::float_tostr(v.payload.n, buff, sizeof(buff)), stdout);
      break;
    case tt::ctb(tt::VSHRSTR):
    case tt::ctb(tt::VLNGSTR): {
      std::string_view s = vm.string_view_of(v);
      std::fwrite(s.data(), 1, s.size(), stdout);
      break;
    }
    default:
      // 非原语：只打类型名（地址非确定，vmdiff 侧对参考 tostring 去地址）
      std::fputs(std::string(vm.typename_of(v.tt)).c_str(), stdout);
      break;
  }
}

int main(int argc, char** argv) {
  bool triage = false, check_globals = false;
  int argi = 1;
  for (; argi < argc && argv[argi][0] == '-' && argv[argi][1] == '-'; ++argi) {
    if (std::strcmp(argv[argi], "--triage") == 0) triage = true;
    else if (std::strcmp(argv[argi], "--check-globals") == 0) check_globals = true;
    else return 2;
  }
  if (argi >= argc) return 2;
  std::ifstream in(argv[argi], std::ios::binary);
  std::stringstream ss;
  ss << in.rdbuf();
  std::string src = ss.str();
  bool strict = false;
  if (src.starts_with("--strict\n")) { strict = true; src = src.substr(9); }
  parse::loadfile_semantics(src);  // BOM + shebang（luaL_loadfilex 语义）

  gc::RootTable roots;
  gc::Collector collector{roots};
  state::VM vm{collector};
  ast::Arena arena;
  load::open(vm);
  load::set_cfn(vm, "pcall", c_pcall);
  load::set_cfn(vm, "error", c_error);
  load::set_cfn(vm, "type", c_type);
  load::set_cfn(vm, "setmt", c_setmt);
  load::set_cfn(vm, "rawset", c_rawset);

  // --check-globals：从 stdin 读候选全局名，打印本 VM 实际注册的那些。
  // 分诊清单的"我有什么"由此导出，不手维护列表（防漂移）。
  if (check_globals) {
    std::string line;
    while (std::getline(std::cin, line)) {
      if (line.empty()) continue;
      Value k;
      vm.set_str(&k, line);
      if (collector.t_get(vm.globals, k) != nullptr) std::printf("%s\n", line.c_str());
    }
    return 0;
  }
  if (triage) {  // _ENV 元表挂 __index 探针
    obj::Table* mt = collector.new_table();
    Value key, fn;
    vm.set_str(&key, "__index");
    state::set_cfunction(&fn, &c_gap_probe);
    collector.t_set(mt, key, fn);
    vm.globals->metatable = mt;
  }

  parse::Parser::Options o;
  o.default_strict = strict;
  parse::Parser p(src, "@vm", arena, o);
  auto chunk = p.parse_chunk();
  if (!chunk) {
    std::printf("COMPILE\t%s\n", chunk.error().body.c_str());
    return 0;
  }
  auto main_cl = load::load_main(vm, p.take_proto());
  const int func = vm.top();
  Value cv;
  state::set_closure(&cv, main_cl);
  vm.push(cv);
  auto r = vm.try_call(func, 0, kMultRet);
  auto emit_gaps = [&] {
    if (!triage) return;
    for (const auto& g : g_gaps) std::printf("GAP\t%s\n", g.c_str());
  };
  if (!r) {
    const Value& e = vm.s(static_cast<int>(r.error().value.raw()));
    std::fputs("ERR\t", stdout);
    if (is_string(&e)) {
      std::string_view s = vm.string_view_of(e);
      std::fwrite(s.data(), 1, s.size(), stdout);
    } else {
      std::fputs("<non-string err>", stdout);
    }
    std::fputc('\n', stdout);
    emit_gaps();
    return 0;
  }
  for (int i = func; i < vm.top(); i++) {
    std::fputs("OK\t", stdout);
    print_canonical(vm, vm.s(i));
    std::fputc('\n', stdout);
  }
  emit_gaps();
  return 0;
}
