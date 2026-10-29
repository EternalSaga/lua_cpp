// M4b codegen 机制单元测试：每条都是"机制缺席必挂"的绝对值锚点（与
// codediff 外部对拍互补——codediff 保证与参考一致，本文件把关键机制
// 钉死在本侧，防止未来重构悄悄破坏）。
#include <cstdint>
#include <memory>
#include <print>
#include <string>
#include <string_view>
#include <vector>

import lua.ast;
import lua.parse;
import lua.proto;

static int g_total = 0, g_passed = 0;
#define CHECK(name, cond)                                      \
  do {                                                         \
    ++g_total;                                                 \
    if (cond) { ++g_passed; std::print("  PASS {}\n", name); } \
    else std::print("  FAIL {}\n", name);                      \
  } while (0)

using namespace lua;
using proto::Constant;
using proto::Instruction;
using proto::Proto;

namespace {

struct Unit {  // Proto 的 string_view 指向 arena，必须同生命周期
  std::unique_ptr<ast::Arena> arena = std::make_unique<ast::Arena>();
  std::unique_ptr<Proto> p;
};

Unit comp(std::string_view src, bool strict = false) {
  Unit u;
  parse::Parser::Options o;
  o.default_strict = strict;
  parse::Parser pr(src, "=t", *u.arena, o);
  auto r = pr.parse_chunk();
  if (!r) {
    std::print("    [compile fail] {}\n", r.error().message);
    return {};
  }
  u.p = pr.take_proto();
  return u;
}

int count_op(const Proto& f, int op) {
  int n = 0;
  for (Instruction i : f.code)
    if (proto::get_op(i) == op) n++;
  return n;
}
int find_op(const Proto& f, int op, int from = 0) {
  for (int i = from; i < static_cast<int>(f.code.size()); i++)
    if (proto::get_op(f.code[i]) == op) return i;
  return -1;
}
bool has_k(const Proto& f, std::int64_t v) {
  for (const Constant& c : f.k)
    if (c.tag == Constant::Int && c.i == v) return true;
  return false;
}
int k_count_flt_zero(const Proto& f) {
  int n = 0;
  for (const Constant& c : f.k)
    if (c.tag == Constant::Flt && c.n == 0) n++;
  return n;
}
int k_count_str(const Proto& f, std::string_view s) {
  int n = 0;
  for (const Constant& c : f.k)
    if (c.tag == Constant::Str && c.s == s) n++;
  return n;
}

}  // namespace

int main() {
  // C1: 主 chunk 骨架（mainfunc 照抄）
  {
    auto u = comp("local x = 1");
    CHECK("C1a 指令0=VARARGPREP", u.p && proto::get_op(u.p->code[0]) == proto::OP_VARARGPREP);
    CHECK("C1b _ENV upvalue0", u.p && u.p->upvalues.size() == 1 &&
              u.p->upvalues[0].name == "_ENV" && u.p->upvalues[0].instack == 1 &&
              u.p->upvalues[0].idx == 0);
    CHECK("C1c 主函数 VAHID", u.p && (u.p->flag & proto::kPfVaHid));
    CHECK("C1d linedefined=-1", u.p && u.p->linedefined == -1);
    CHECK("C1e 尾指令 RETURN（VAHID 使 RETURN0 转换）", u.p &&
              proto::get_op(u.p->code.back()) == proto::OP_RETURN);
  }

  // C2/C3: ERRNNIL（global 声明初始化）
  {
    auto u = comp("global x = 1");
    const int e = u.p ? find_op(*u.p, proto::OP_ERRNNIL) : -1;
    CHECK("C2a global x=1 有 ERRNNIL", e >= 0);
    bool ok = false;
    if (e >= 0) {
      const int bx = proto::get_bx(u.p->code[e]);
      ok = bx == 1 && k_count_str(*u.p, "x") == 1;  // k+1 指向 "x"
    }
    CHECK("C2b ERRNNIL Bx-1 指向名常量", ok);
    auto v = comp("global *");
    CHECK("C3 global * 不产码（仅 VARARGPREP+RETURN0）",
          v.p && v.p->code.size() == 2 &&
              count_op(*v.p, proto::OP_ERRNNIL) == 0);
  }

  // C4/C5/C6: kcache 去重语义（K 操作数语境才入池）
  {
    auto u = comp("local c = a + 0.0 local d = a + -0.0");
    CHECK("C4 ±0.0 共享一个浮点常量（fs 指针键）",
          u.p && k_count_flt_zero(*u.p) == 1);
    auto v = comp("local c = a * 1 local d = a + 1.0");
    bool both = false;
    if (v.p) {
      int ni = 0, nf = 0;
      for (const Constant& c : v.p->k) {
        if (c.tag == Constant::Int && c.i == 1) ni++;
        if (c.tag == Constant::Flt && c.n == 1.0) nf++;
      }
      both = ni == 1 && nf == 1;
    }
    CHECK("C5 int 1 与 float 1.0 是两个常量", both);
    auto w = comp(R"(local a = "x" local b = "x")");
    CHECK("C6 同串去重", w.p && k_count_str(*w.p, "x") == 1);
  }

  // C7: LOADI/LOADK 边界（fitsBx = [-65535, 65536]，Bx 17 位）
  {
    auto u = comp("local a = 65536 local b = 65537 local c = -65536");
    const int li = u.p ? find_op(*u.p, proto::OP_LOADI) : -1;
    CHECK("C7a 65536→LOADI", li >= 0 && proto::get_sbx(u.p->code[li]) == 65536);
    int nloadk = 0;
    if (u.p)
      for (const Constant& c : u.p->k)
        if (c.tag == Constant::Int && (c.i == 65537 || c.i == -65536)) nloadk++;
    CHECK("C7b 65537/-65536→常量池", u.p && nloadk == 2 &&
              count_op(*u.p, proto::OP_LOADK) == 2);
  }

  // C8: abslineinfo（|delta| ≥ 128）
  {
    std::string src = "local a = 1\n";
    src += std::string(130, '\n');
    src += "local b = 2\n";
    auto u = comp(src);
    CHECK("C8 130 空行 → abslineinfo 非空", u.p && !u.p->abslineinfo.empty());
  }

  // C9: tailcall
  {
    auto u = comp("local function f() return g() end");
    CHECK("C9a return f() → TAILCALL",
          u.p && u.p->p[0] && count_op(*u.p->p[0], proto::OP_TAILCALL) == 1);
    auto v = comp("local function f() return (g()) end");
    CHECK("C9b return (f()) 非 tailcall",
          v.p && v.p->p[0] && count_op(*v.p->p[0], proto::OP_TAILCALL) == 0);
  }

  // C10: goto 跳出 TBC scope → CLOSE 交换到 JMP 前
  {
    auto u = comp(R"(
local mt = {__close = function() end}
local function op() return setmetatable({}, mt) end
do
  local a <close> = op()
  goto skip
end
::skip::
)");
    bool ok = false;
    if (u.p) {
      const int jmp = find_op(*u.p, proto::OP_JMP, 1);
      ok = jmp > 0 && proto::get_op(u.p->code[jmp - 1]) == proto::OP_CLOSE;
    }
    CHECK("C10 closegoto：CLOSE 在 JMP 前", ok);
  }

  // C11/C12: 常量折叠
  {
    auto u = comp("local a = 1 + 2 * 3");
    const int li = u.p ? find_op(*u.p, proto::OP_LOADI) : -1;
    CHECK("C11a 1+2*3 折成 LOADI 7", li >= 0 && proto::get_sbx(u.p->code[li]) == 7);
    CHECK("C11b 无运行时 ADD", u.p && count_op(*u.p, proto::OP_ADD) == 0);
    auto v = comp("local a = -1 >> 1");
    CHECK("C12 -1>>1 逻辑右移折叠 = 2^63-1", v.p && has_k(*v.p, 0x7fffffffffffffff));
  }

  // C13: upvalue 创建
  {
    auto u = comp("local x = 1 local f = function() return x end");
    bool ok = u.p && !u.p->p.empty() && u.p->p[0]->upvalues.size() == 1 &&
              u.p->p[0]->upvalues[0].name == "x" &&
              u.p->p[0]->upvalues[0].instack == 1 &&
              u.p->p[0]->upvalues[0].idx == 0;
    CHECK("C13a 捕获局部 → upvalue(instack)", ok);
    CHECK("C13b 体内 GETUPVAL",
          u.p && !u.p->p.empty() &&
              count_op(*u.p->p[0], proto::OP_GETUPVAL) == 1);
  }

  // C14: SETLIST 分批（maxtostore = 50 当 freereg 低）
  {
    std::string src = "local t = {";
    for (int i = 0; i < 60; i++) src += i ? ", 1" : "1";
    src += "}";
    auto u = comp(src);
    CHECK("C14 60 项 → 2 个 SETLIST", u.p && count_op(*u.p, proto::OP_SETLIST) == 2);
  }

  // C15: NEWTABLE 恒带 EXTRAARG 占位
  {
    auto u = comp("local t = {}");
    const int nt = u.p ? find_op(*u.p, proto::OP_NEWTABLE) : -1;
    CHECK("C15 NEWTABLE 后随 EXTRAARG",
          nt >= 0 && u.p->code.size() > static_cast<size_t>(nt + 1) &&
              proto::get_op(u.p->code[nt + 1]) == proto::OP_EXTRAARG);
  }

  // C16: MMBIN 伴生
  {
    auto u = comp("local c = a + b");
    const int add = u.p ? find_op(*u.p, proto::OP_ADD) : -1;
    CHECK("C16 ADD 后随 MMBIN(__add=6)",
          add >= 0 && proto::get_op(u.p->code[add + 1]) == proto::OP_MMBIN &&
              proto::get_c(u.p->code[add + 1]) == 6);
  }

  // C17: 命名 vararg 索引 → GETVARG（不转表）；裸读才 VATAB+转换
  {
    auto u = comp("local function f(...r) return r[1] end");
    bool ok = u.p && !u.p->p.empty() && !(u.p->p[0]->flag & proto::kPfVaTab) &&
              count_op(*u.p->p[0], proto::OP_GETVARG) == 1;
    CHECK("C17a ...r 仅索引 → GETVARG 保留", ok);
    auto v = comp("local function g(...r) local x = r return x[1] end");
    bool ok2 = v.p && !v.p->p.empty() && (v.p->p[0]->flag & proto::kPfVaTab) &&
               count_op(*v.p->p[0], proto::OP_GETVARG) == 0 &&
               count_op(*v.p->p[0], proto::OP_GETI) == 1;
    CHECK("C17b 裸读 ...r → VATAB + GETI", ok2);
  }

  // C18: lineinfo 基线 = linedefined（主 chunk -1）
  {
    auto u = comp("local a =\n  1");
    CHECK("C18 跨行赋值：第二指令行=1",
          u.p && proto::get_func_line(*u.p, 0) == 0 &&
              proto::get_func_line(*u.p, 1) == 1);
  }

  // C19: 严格模式开关
  {
    parse::Parser::Options o;
    o.default_strict = true;
    ast::Arena ar;
    parse::Parser pr("x = 1", "=t", ar, o);
    auto r = pr.parse_chunk();
    CHECK("C19a 默认严格拒隐式全局（sem 通道无 near）",
          !r && r.error().body == "variable 'x' not declared");
    ast::Arena ar2;
    parse::Parser pr2("global *; x = 1", "=t", ar2, o);
    CHECK("C19b global * 放行", static_cast<bool>(pr2.parse_chunk()));
  }

  // C20: numparams
  {
    auto u = comp("local function f(a, b) end");
    CHECK("C20 numparams=2", u.p && !u.p->p.empty() && u.p->p[0]->numparams == 2);
  }

  // C22: TBC 指令
  {
    auto u = comp("local x <close> = f()");
    CHECK("C22 <close> → TBC", u.p && count_op(*u.p, proto::OP_TBC) == 1);
  }

  // C23: fornum 内部变量
  {
    auto u = comp("for i=1,2 do end");
    bool ok = false;
    if (u.p) {
      int states = 0;
      bool ctrl = false;
      for (const auto& lv : u.p->locvars) {
        if (lv.varname == "(for state)") states++;
        if (lv.varname == "i") ctrl = true;
      }
      ok = states == 2 && ctrl;
    }
    CHECK("C23 (for state)×2 + 控制变量入 locvars", ok);
  }

  // C24: GETI/GETFIELD/GETTABLE 选择
  {
    auto u = comp("g(t[1]) g(t.x) g(t[256])");
    CHECK("C24a t[1]→GETI", u.p && count_op(*u.p, proto::OP_GETI) == 1);
    CHECK("C24b t.x→GETFIELD", u.p && count_op(*u.p, proto::OP_GETFIELD) == 1);
    CHECK("C24c t[256]→GETTABLE", u.p && count_op(*u.p, proto::OP_GETTABLE) == 1);
  }

  // C25: CONCAT 链合并
  {
    auto u = comp("local s = a .. b .. c");
    const int cc = u.p ? find_op(*u.p, proto::OP_CONCAT) : -1;
    CHECK("C25 三目 concat 合并为 B=3",
          cc >= 0 && proto::get_b(u.p->code[cc]) == 3 &&
              count_op(*u.p, proto::OP_CONCAT) == 1);
  }

  std::print("=== M4b code: {}/{} ===\n", g_passed, g_total);
  return g_passed == g_total ? 0 : 1;
}
