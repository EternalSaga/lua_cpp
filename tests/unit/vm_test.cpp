// M5a VM 单元测试：端到端（Parser → Proto → load → run → 断言值/错误
// 消息）。错误消息按参考串钉（映射后：位置 0-based）。负对照纪律：每个
// 机制都配"缺席必挂"的消息/行为断言。
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <unistd.h>
#include <expected>
#include <limits>
#include <print>
#include <set>
#include <string>
#include <string_view>
#include <vector>

import lua.core;
import lua.err;
import lua.obj;
import lua.state;
import lua.vm;
import lua.load;
import lua.libs;
import lua.gc;
import lua.parse;
import lua.ast;
import lua.proto;
import lua.ffi;

static int g_total = 0, g_passed = 0;
#define CHECK(name, cond)                                      \
  do {                                                         \
    ++g_total;                                                 \
    if (cond) { ++g_passed; std::print("  PASS {}\n", name); } \
    else std::print("  FAIL {}\n", name);                      \
  } while (0)

using namespace lua;
using state::VM;
using state::kMultRet;

// ---- V137：宿主异常边界（ADR-0015 决策 11）----
static VM* g_ffi_vm = nullptr;
/// 模拟"宿主回调 Lua、Lua 里报了错"——那正是 VM 自己抛的形状。
/// **为什么这一格在单测而不是宿主验收程序里**：它要构造 `Raise`，而宿主拿不到
/// 异常通道正是决策 11 的内容（`ffi_host` 只许 import lua.embed）。这一格验的
/// 是 thunk 里 **catch 的次序**，不是谁抛的。
static std::int64_t ffi_raise_through(std::int64_t) {
  Value v;
  g_ffi_vm->set_str(&v, "raise 原样上抛");
  g_ffi_vm->push(v);
  throw Raise{SlotIndex{g_ffi_vm->cur->thread.top - 1}, DeoptReason::Error};
}
/// 对照：抛**外来**异常，必须被换成宿主异常那条固定文案。
static std::int64_t ffi_foreign(std::int64_t) { throw 42; }


namespace {

struct Fixture {
  gc::RootTable roots;
  gc::Collector collector{roots};
  state::VM vm{collector};
  ast::Arena arena;
  Fixture() {
    load::open(vm);
    libs::open(vm);
    libs::alias_flat(vm, "coroutine", {"create", "close", "resume", "running",
                             "status", "wrap", "yield", "isyieldable"});
    load::set_cfn(vm, "setmt", c_setmt);
  }

  static int c_setmt(VM& vm, int base, int) {
    // 走 Collector::set_metatable：裸写 metatable 会漏前向屏障，压力模式下
    // 元表当场被回收（实测 V35 就是这么挂的）
    vm.gc_.set_metatable(obj::gco2t(gc_value(&vm.s(base))),
                         obj::gco2t(gc_value(&vm.s(base + 1))));
    return 1;  // 不压返回值（测试不用返回值）
  }
};

struct Run_ok {
  std::vector<Value> results;
};
using Run_result = std::expected<Run_ok, std::string>;

Run_result run(Fixture& f, std::string_view src,
               std::string_view name = "vmtest", bool strict = false,
               const std::set<std::string>* predeclared = nullptr) {
  parse::Parser::Options o;
  o.default_strict = strict;
  o.predeclared_globals = predeclared;
  parse::Parser p(src, "@" + std::string(name), f.arena, o);
  auto chunk = p.parse_chunk();
  if (!chunk) return std::unexpected("COMPILE: " + chunk.error().body);
  const int func = load::load_main(f.vm, p.take_proto());
  auto r = f.vm.try_call(func, 0, kMultRet);
  if (!r) {
    const Value& e = f.vm.s(static_cast<int>(r.error().value.raw()));
    std::string msg = is_string(&e) ? std::string(f.vm.string_view_of(e))
                                    : "<non-string err>";
    f.vm.top() = func;
    return std::unexpected(msg);
  }
  Run_ok ok;
  for (int i = func; i < f.vm.top(); i++) ok.results.push_back(f.vm.s(i));
  f.vm.top() = func;
  return ok;
}

// ---- 断言助手 ----
const Value* res(const Run_result& r, std::size_t idx) {
  if (!r || idx >= r->results.size()) return nullptr;
  return &r->results[idx];
}
bool is_i(const Run_result& r, std::size_t idx, std::int64_t v) {
  const Value* x = res(r, idx);
  return x != nullptr && is_integer(x) && x->payload.i == v;
}
bool is_f(const Run_result& r, std::size_t idx, double v) {
  const Value* x = res(r, idx);
  return x != nullptr && is_float(x) && x->payload.n == v;
}
bool is_s(const Run_result& r, std::size_t idx, std::string_view v) {
  const Value* x = res(r, idx);
  return x != nullptr && is_string(x) && VM::string_view_of(*x) == v;
}
bool is_n(const Run_result& r, std::size_t idx) {
  const Value* v = res(r, idx);
  return v != nullptr && is_nil(v);
}
bool is_t(const Run_result& r, std::size_t idx) {
  const Value* x = res(r, idx);
  return x != nullptr && is_table(x);
}
bool truthy(const Run_result& r, std::size_t idx, bool v) {
  const Value* x = res(r, idx);
  return x != nullptr && !is_false(x) == v;
}
std::size_t nres(const Run_result& r) { return r ? r->results.size() : 0; }
std::string err(const Run_result& r) { return r ? "<ok>" : r.error(); }
bool has_err(const Run_result& r, std::string_view sub) {
  return !r && err(r).find(sub) != std::string::npos;
}

}  // namespace

int main() {
  Fixture f;

  // V1: 基础算术（int/float 双路 + 立即数 + K 操作数 + 溢出回绕）
  {
    auto r = run(f, "return 1+2*3, 7//2, 7%2, -7//2, -7%-2, 2^10, 10/4, 1.5+2, 100-1");
    CHECK("V1a 算术族", r && is_i(r, 0, 7) && is_i(r, 1, 3) && is_i(r, 2, 1) &&
                           is_i(r, 3, -4) && is_i(r, 4, -1) && is_f(r, 5, 1024.0) &&
                           is_f(r, 6, 2.5) && is_f(r, 7, 3.5) && is_i(r, 8, 99));
    auto r2 = run(f, "local x = 10 return x+1, x-127, x*2, x//3, x%3, -x");
    CHECK("V1b 立即数/寄存器混合", r2 && is_i(r2, 0, 11) && is_i(r2, 1, -117) &&
                                     is_i(r2, 2, 20) && is_i(r2, 3, 3) &&
                                     is_i(r2, 4, 1) && is_i(r2, 5, -10));
    auto r3 = run(f, "local m = 9223372036854775807 local o = 1 local mn = m + o return mn, mn - o");
    CHECK("V1c intop 回绕（运行时）", r3 &&
                              is_i(r3, 0, std::numeric_limits<std::int64_t>::min()) &&
                              is_i(r3, 1, std::numeric_limits<std::int64_t>::max()));
    auto r5 = run(f, "local a = 3 local b = 2.0 return a // b, 2^0.5 * 2^0.5 > 1.9");
    CHECK("V1d 混合 float", r5 && is_f(r5, 0, 1.0) && truthy(r5, 1, true));
  }

  // V2: 字符串算术强转（经字符串元表）+ 两类失败消息（参考钉死）
  {
    auto r = run(f, "return \"5\"+1, \"3\"*\"4\", \"10\"-2, \"1.5\"+0.5")  ;
    CHECK("V2a 串算术强转", r && is_i(r, 0, 6) && is_i(r, 1, 12) && is_i(r, 2, 8) &&
                              is_f(r, 3, 2.0));
    auto e = run(f, "return \"a\" + 1");
    CHECK("V2b 非数值串（串元表 trymt 消息）",
          !e && err(e) == "vmtest:0: attempt to add a 'string' with a 'number'");
    auto e2 = run(f, "return 1 + \"a\"");
    CHECK("V2c 反向", !e2 && err(e2) == "vmtest:0: attempt to add a 'number' with a 'string'");
    auto e3 = run(f, "local t = {} return t + 1");
    CHECK("V2d 表算术（opinterror + varinfo local）",
          !e3 && err(e3) == "vmtest:0: attempt to perform arithmetic on a table value (local 't')");
  }

  // V3: 比较与报错
  {
    auto r = run(f, "return 1<2, 2.5<=2.5, \"a\"<\"b\", \"ab\"<\"ac\", 1<=1.0, 2>1, 2>=3")  ;
    CHECK("V3a 比较族", r && nres(r) == 7 && truthy(r, 0, true) && truthy(r, 1, true) &&
                          truthy(r, 2, true) && truthy(r, 3, true) && truthy(r, 4, true) &&
                          truthy(r, 5, true) && truthy(r, 6, false));
    auto e = run(f, "return 1 < \"a\"");
    CHECK("V3b 混合比较", !e && err(e) == "vmtest:0: attempt to compare number with string");
    auto e2 = run(f, "return {} < {}");
    CHECK("V3c 同型不可比", !e2 && err(e2) == "vmtest:0: attempt to compare two table values");
    auto e3 = run(f, "local x = {} return x < 1");
    CHECK("V3d compare table with number",
          !e3 && err(e3) == "vmtest:0: attempt to compare table with number");
  }

  // V4: 表（0-based 数组）+ # + 键类
  {
    auto r = run(f, "local t = {10,20,30} return t[0], t[1], t[2], #t, t[3]")  ;
    CHECK("V4a 构造器 0-based", r && is_i(r, 0, 10) && is_i(r, 1, 20) && is_i(r, 2, 30) &&
                                  is_i(r, 3, 3) && res(r, 4) != nullptr && is_nil(&r->results[4]));
    auto r2 = run(f, "local t = {} t[0]=1 t.x=2 t[\"y\"]=3 t[256]=4 return t[0], t.x, t.y, t[256], #t")  ;
    CHECK("V4b 各键类读写", r2 && is_i(r2, 0, 1) && is_i(r2, 1, 2) && is_i(r2, 2, 3) &&
                              is_i(r2, 3, 4) && is_i(r2, 4, 1));
    auto e = run(f, "local t = {} t[nil] = 1");
    CHECK("V4c nil 键", !e && err(e) == "vmtest:0: table index is nil");
    auto e2 = run(f, "local t = {} t[0/0] = 1");
    CHECK("V4d NaN 键", !e2 && err(e2) == "vmtest:0: table index is NaN");
  }

  // V5: 闭包/上值
  {
    auto r = run(f, R"(
      local function counter()
        local n = 0
        return function() n = n + 1 return n end
      end
      local c1 = counter()
      local c2 = counter()
      c1(); c1()
      return c1(), c2()
    )");
    CHECK("V5a 上值闭包计数器", r && is_i(r, 0, 3) && is_i(r, 1, 1));
    auto r2 = run(f, R"(
      local fs = {}
      for i = 0, 2 do
        local j = i
        fs[i] = function() return j end
      end
      return fs[0](), fs[1](), fs[2]()
    )");
    CHECK("V5b 循环捕获（CLOSE 关闭）", r2 && is_i(r2, 0, 0) && is_i(r2, 1, 1) && is_i(r2, 2, 2));
    auto r3 = run(f, "local x = 1 local function f() x = x + 1 end f(); f() return x");
    CHECK("V5c 上值写回", r3 && is_i(r3, 0, 3));
  }

  // V6: varargs（隐藏 + 命名 0-based + n + VATAB）
  {
    auto r = run(f, "local function v(...) return ... end return v(1,2,3)");
    CHECK("V6a ... 透传", r && nres(r) == 3 && is_i(r, 0, 1) && is_i(r, 1, 2) && is_i(r, 2, 3));
    auto r3 = run(f, "local function v(...) local a,b = ... return a,b end return v(7,8,9)");
    CHECK("V6b ... 定长解包", r3 && is_i(r3, 0, 7) && is_i(r3, 1, 8));
    auto r4 = run(f, "local function g(...r) return r[0], r[1], r.n, #r end return g(7,8)");
    CHECK("V6c 命名 vararg 0-based + n", r4 && is_i(r4, 0, 7) && is_i(r4, 1, 8) &&
                                           is_i(r4, 2, 2) && is_i(r4, 3, 2));
    auto r5 = run(f, "local function g(...r) local x = r return x[0], x.n end return g(9)");
    CHECK("V6d 裸读转表（VATAB）", r5 && is_i(r5, 0, 9) && is_i(r5, 1, 1));
    auto r6 = run(f, "local function g(...) return {1, ...} end local t = g(2,3) return t[0],t[1],t[2]");
    CHECK("V6e ... 入构造器", r6 && is_i(r6, 0, 1) && is_i(r6, 1, 2) && is_i(r6, 2, 3));
    auto r7 = run(f, "local function g(...) return g2(...) end return g(5)");
    CHECK("V6f ... 调 nil 报错", has_err(r7, "attempt to call a nil value"));
    auto r8 = run(f, "local function g(...) return ... end return g()");
    CHECK("V6g 零 vararg", r8 && nres(r8) == 0);
  }

  // V7: 数值 for
  {
    auto r = run(f, "local s = 0 for i = 0, 4, 2 do s = s + i end return s");
    CHECK("V7a int for 步长", r && is_i(r, 0, 6));
    auto r2 = run(f, "local s = 0 for i = 3, 1, -1 do s = s + i end return s");
    CHECK("V7b 负步", r2 && is_i(r2, 0, 6));
    auto r3 = run(f, "local s = 0 for i = 1.0, 2.5, 0.5 do s = s + i end return s");
    CHECK("V7c float for", r3 && is_f(r3, 0, 7.0));
    auto r4 = run(f, "local n = 0 for i = 1, 0 do n = n + 1 end return n");
    CHECK("V7d 空循环", r4 && is_i(r4, 0, 0));
    auto e = run(f, "for i = 1, 10, 0 do end");
    CHECK("V7e 零步", !e && err(e) == "vmtest:0: 'for' step is zero");
    auto e2 = run(f, "for i = 1, \"x\" do end");
    CHECK("V7f 非法界", !e2 && err(e2) == "vmtest:0: bad 'for' limit (number expected, got string)");
    auto r5 = run(f, "local s = 0 for i = \"1\", \"3\" do s = s + i end return s");
    CHECK("V7g 界串强转（转 float）", r5 && is_f(r5, 0, 6.0));
    auto r6 = run(f, "local m = 0 for i = 1, 3 do for j = 1, 3 do m = m + i*j end end return m");
    CHECK("V7h 嵌套 for", r6 && is_i(r6, 0, 36));
  }

  // V8: 泛型 for
  {
    auto r = run(f, R"(
      local vals = {5, 6, 7}
      local i = -1
      local function it()
        i = i + 1
        local v = vals[i]
        if v == nil then return nil end
        return v
      end
      local s = 0
      for v in it do s = s + v end
      return s
    )");
    CHECK("V8a 泛型 for 求和", r && is_i(r, 0, 18));
    auto r2 = run(f, R"(
      local function w() local n = 0
        return function() n = n + 1 if n > 3 then return nil end return n, n*2 end
      end
      local s, t = 0, 0
      for a, b in w() do s = s + a; t = t + b end
      return s, t
    )");
    CHECK("V8b 多变量泛型 for", r2 && is_i(r2, 0, 6) && is_i(r2, 1, 12));
  }

  // V9: pcall
  {
    auto r = run(f, "return pcall(function() return 1, 2 end)");
    CHECK("V9a pcall 成功", r && nres(r) == 3 && truthy(r, 0, true) && is_i(r, 1, 1) && is_i(r, 2, 2));
    // error 由 pcall（C 函数）调用 → luaL_where level 1 是 C 帧，参考不加
    // 位置前缀。旧期望 "vmtest:0: boom" 是"尾调用 C 不推 CI"造成的假象
    // （level 1 错算到 chunk 的 Lua 帧）；参考侧实测为裸 "boom"。
    // 正对照见 V43（error 从 Lua 调用 → 有前缀）。
    auto r2 = run(f, "return pcall(error, \"boom\")");
    CHECK("V9b pcall 捕获 error", r2 && nres(r2) == 2 && truthy(r2, 0, false) &&
                                    is_s(r2, 1, "boom"));
    auto r3 = run(f, "return pcall(function() error({code = 42}) end)");
    CHECK("V9c 非串错误值透传", r3 && nres(r3) == 2 && truthy(r3, 0, false) && is_t(r3, 1));
    auto r4 = run(f, "return pcall(function() local t = {} return t.x.y end)");
    CHECK("V9d 索引 nil", r4 && truthy(r4, 0, false) &&
                            VM::string_view_of(r4->results[1]).find("attempt to index a nil value") != std::string::npos);
    auto r5 = run(f, "local ok = pcall(function() return 1 end) return ok");
    CHECK("V9e 无错 pcall", r5 && truthy(r5, 0, true));
  }

  // V10: error()
  {
    auto e = run(f, "error(\"kaboom\")");
    CHECK("V10a error 串带位置", !e && err(e) == "vmtest:0: kaboom");
    auto e2 = run(f, "error(42)");
    CHECK("V10b error 数字透传", !e2 && err(e2) == "<non-string err>");
  }

  // V11: ERRNNIL
  {
    auto e = run(f, "global x = 1\nglobal x = 2\nreturn x", "vmtest", true);
    CHECK("V11 global 重复定义运行时报错",
          !e && err(e) == "vmtest:1: global 'x' already defined");
  }

  // V12: __index/__newindex
  {
    auto r3 = run(f, "local t = {} setmt(t, {__index = function() return 7 end}) return t.anything");
    CHECK("V12a __index 函数", r3 && is_i(r3, 0, 7));
    auto r4 = run(f, "local t = {} setmt(t, {__index = {v = 8}}) return t.v");
    CHECK("V12b __index 表链", r4 && is_i(r4, 0, 8));
    auto r5 = run(f, "local s = nil local t1 = {} setmt(t1, {__newindex = function(t, k, v) s = k .. \"=\" .. v end}) t1.foo = 1 return s");
    CHECK("V12c __newindex 拦截", r5 && is_s(r5, 0, "foo=1"));
    auto r6 = run(f, "local t = {} setmt(t, {__index = {a = {}}}) t.a.b = 1 return 1");
    CHECK("V12d __index 链上写（rawset 语义）", r6 && is_i(r6, 0, 1));
  }

  // V13: __len/__eq/__lt/__concat/__call
  {
    auto r = run(f, "local t = {} setmt(t, {__len = function() return 99 end}) return #t");
    CHECK("V13a __len", r && is_i(r, 0, 99));
    auto r2 = run(f, "local a = {} setmt(a, {__eq = function() return true end}) return a == a, a == {}");
    CHECK("V13b __eq", r2 && truthy(r2, 0, true) && truthy(r2, 1, true));
    auto r3 = run(f, "local x = {} setmt(x, {__lt = function(p, q) return true end}) return x < 1");
    CHECK("V13c __lt", r3 && truthy(r3, 0, true));
    auto r4 = run(f, "local c = {} setmt(c, {__concat = function() return \"!\" end}) return c .. \"?\"");
    CHECK("V13d __concat（元方法返回值即结果）", r4 && is_s(r4, 0, "!"));
    auto r5 = run(f, "local o = {} setmt(o, {__call = function(self, a) return a * 2 end}) return o(21)");
    CHECK("V13e __call", r5 && is_i(r5, 0, 42));
    auto e = run(f, "local o = {} o()");
    CHECK("V13f 不可调用", !e && err(e) == "vmtest:0: attempt to call a table value (local 'o')");
  }

  // V14: 尾调用 O(1) 原生栈
  {
    auto r = run(f, "local function g(n) if n == 0 then return \"done\" end return g(n-1) end return g(100000)");
    CHECK("V14a 尾递归 10 万层", r && is_s(r, 0, "done"));
    auto r2 = run(f, "local i = 0 local function g() i = i + 1 if i >= 50000 then return i end return g() end return g()");
    CHECK("V14b 计数尾调", r2 && is_i(r2, 0, 50000));
  }

  // V15: 非尾深递归 → stack overflow
  {
    const auto t0 = std::chrono::steady_clock::now();
    auto e = run(f, "local function g(n) if n == 0 then return 0 end return 1 + g(n-1) end return g(2000000)");
    const double ms = std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - t0).count();
    CHECK("V15 深递归栈溢出", has_err(e, "stack overflow"));
    // 性能护栏：错误展开**不得**扫 CI 链找保护帧，除非本线程真有挂起续延。
    // 少了 Thread::n_cont 这个 O(1) 闸门，逐帧弹栈 × 全链扫描 = O(n²)，
    // 本用例实测 208 秒（现 ~30 毫秒）。余量 60×，不会因机器快慢抖动。
    CHECK("V15b 深递归展开线性（非 O(n²)）", ms < 2000.0);
    std::print("  （V15 展开耗时 {:.1f} ms）\n", ms);
  }

  // V16: 多返回值/多重赋值/SETLIST
  {
    auto r = run(f, "local function m() return 1, 2, 3 end local a, b = m() local c = {m()} return a, b, c[0], c[1], c[2]");
    CHECK("V16a 截断/构造器全收", r && is_i(r, 0, 1) && is_i(r, 1, 2) &&
                                    is_i(r, 2, 1) && is_i(r, 3, 2) && is_i(r, 4, 3));
    auto r2 = run(f, "local function m() return 1, 2, 3 end local a, b, c, d = m() return a, b, c, d");
    CHECK("V16b 不足补 nil", r2 && nres(r2) == 4 && is_i(r2, 2, 3) && is_nil(&r2->results[3]));
    auto r3 = run(f, "local a, b = 1 return a, b");
    CHECK("V16c 值不足补 nil", r3 && nres(r3) == 2 && is_i(r3, 0, 1) && is_nil(&r3->results[1]));
    auto r4 = run(f, "local t = {} local s = 0 for i = 0, 60 do t[i] = i; s = s + i end return s");
    CHECK("V16d 60 项散写读", r4 && is_i(r4, 0, 1830));
    auto r5 = run(f, "local x = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17} return x[0], x[16], #x");
    CHECK("V16e SETLIST 单批", r5 && is_i(r5, 0, 1) && is_i(r5, 1, 17) && is_i(r5, 2, 17));
    auto r6 = run(f, "local function m() return 1,2,3 end local t = {0, m(), 9} return t[0], t[1], t[2], t[3], t[4], #t");
    CHECK("V16f 中间 multret 截断为 1", r6 && is_i(r6, 0, 0) && is_i(r6, 1, 1) &&
                                          is_i(r6, 2, 9) && is_i(r6, 5, 3));
  }

  // V17: concat
  {
    auto r = run(f, "return \"a\"..\"b\"..\"c\", 1 .. 2, \"x\" .. 1.5, #(\"\" .. 12345)");
    CHECK("V17a concat 数字强转", r && is_s(r, 0, "abc") && is_s(r, 1, "12") &&
                                    is_s(r, 2, "x1.5") && is_i(r, 3, 5));
    auto e = run(f, "return \"a\" .. {}");
    CHECK("V17b concat 表", !e && err(e) == "vmtest:0: attempt to concatenate a table value");
    auto r2 = run(f, "local s = \"\" for i = 0, 100 do s = s .. \"ab\" end return #s");
    CHECK("V17c 循环 concat 202", r2 && is_i(r2, 0, 202));
  }

  // V18: 一元/长度/布尔
  {
    auto r = run(f, "return -7, not nil, not 0, #\"hello\", #{1,2}, ~5, ~-1");
    CHECK("V18a 一元族", r && is_i(r, 0, -7) && truthy(r, 1, true) && truthy(r, 2, false) &&
                           is_i(r, 3, 5) && is_i(r, 4, 2) && is_i(r, 5, -6) && is_i(r, 6, 0));
    auto e = run(f, "return #5");
    CHECK("V18b 数字取长", !e && err(e) == "vmtest:0: attempt to get length of a number value");
  }

  // V19: 布尔短路/控制流
  {
    auto r = run(f, "local t = {} local x = nil and t.field return x");
    CHECK("V19a and 短路不索引", r && nres(r) == 1 && is_nil(&r->results[0]));
    auto r2 = run(f, "local v = nil or \"d\" local w = 1 and 2 return v, w");
    CHECK("V19b or/and 值语义", r2 && is_s(r2, 0, "d") && is_i(r2, 1, 2));
    auto r3 = run(f, "local s = \"\" if false then s = \"no\" elseif 1 == 1 then s = \"yes\" else s = \"?\" end return s");
    CHECK("V19c if/elseif/else", r3 && is_s(r3, 0, "yes"));
    auto r4 = run(f, "local n = 0 while n < 3 do n = n + 1 end repeat n = n - 1 until n == 0 return n");
    CHECK("V19d while/repeat", r4 && is_i(r4, 0, 0));
    auto r5 = run(f, "local n = 0 for i = 0, 10 do if i == 5 then break end n = n + 1 end return n");
    CHECK("V19e break", r5 && is_i(r5, 0, 5));
  }

  // V20: 串比较含 '\0'
  {
    auto r = run(f, "return \"ab\" < \"abc\", \"a\\0b\" < \"a\\0c\", \"a\\0\" < \"a\\0\\0\", \"a\\0b\" == \"a\\0b\"");
    CHECK("V20 NUL 分段比较", r && truthy(r, 0, true) && truthy(r, 1, true) &&
                                truthy(r, 2, true) && truthy(r, 3, true));
  }

  // V21: 除零语义
  {
    auto e = run(f, "return 1 // 0");
    CHECK("V21a idiv 零", !e && err(e) == "vmtest:0: attempt to divide by zero");
    auto e2 = run(f, "return 1 % 0");
    CHECK("V21b mod 零", !e2 && err(e2) == "vmtest:0: attempt to perform 'n%0'");
    auto r = run(f, "return 1.0 // 0 > 0, 1.0 / 0 == 1.0 / 0");
    CHECK("V21c 浮点除零不报错", r && truthy(r, 0, true) && truthy(r, 1, true));
    auto r3 = run(f, "return 1.5 % 0");  // 参考：float mod 恒返回，1.5%0 = -nan 不报错
    CHECK("V21d 浮点 mod 零 = nan（不报错）",
          r3 && nres(r3) == 1 && is_float(&r3->results[0]) &&
              r3->results[0].payload.n != r3->results[0].payload.n);  // nan != nan
  }

  // V22: 位运算/逻辑移位
  {
    auto r = run(f, "return 5 & 3, 5 | 3, 5 ~ 3, 1 << 63 >> 63, -1 >> 1, 1 << 64, -1 >> 64");
    CHECK("V22a 位运算/逻辑移位", r && is_i(r, 0, 1) && is_i(r, 1, 7) && is_i(r, 2, 6) &&
                                    is_i(r, 3, 1) &&
                                    is_i(r, 4, 0x7fffffffffffffffLL) && is_i(r, 5, 0) &&
                                    is_i(r, 6, 0));
    auto e = run(f, "return 1.5 & 1");
    CHECK("V22b 非整浮点位运算", !e && err(e) == "vmtest:0: number has no integer representation");
    auto r2 = run(f, "local x = 1 return 1 << x, x >> 0");
    CHECK("V22c SHLI/SHRI", r2 && is_i(r2, 0, 2) && is_i(r2, 1, 1));
  }

  // V23: 全局读写（GETTABUP/SETTABUP）
  {
    auto r = run(f, "g1 = 5 g2 = g1 + 1 return g2");
    CHECK("V23a 全局读写", r && is_i(r, 0, 6));
    auto r2 = run(f, "return type(glob_undef)");
    CHECK("V23b 未定义全局 nil", r2 && is_s(r2, 0, "nil"));
  }

  // V24: 相等语义
  {
    auto r = run(f, "return 1 == 1.0, 0.5 ~= 1, \"1\" == 1, nil == false, {} == {}");
    CHECK("V24 相等族", r && truthy(r, 0, true) && truthy(r, 1, true) && truthy(r, 2, false) &&
                          truthy(r, 3, false) && truthy(r, 4, false));
  }

  // V25: SELF 方法
  {
    auto r = run(f, "local obj = {v = 10} function obj.get(self, mul) return self.v * mul end return obj:get(2)");
    CHECK("V25 方法调用", r && is_i(r, 0, 20));
  }

  // V26: goto
  {
    auto r = run(f, "local s = 0 for i = 0, 5 do if i % 2 == 0 then goto cont end s = s + i ::cont:: end return s");
    CHECK("V26 goto continue", r && is_i(r, 0, 9));
  }

  // V27: 严格模式 global
  {
    auto r = run(f, "global x27 = 1 return x27 + 1", "vmtest", true);
    CHECK("V27 严格 global 声明+读", r && is_i(r, 0, 2));
    auto e = run(f, "undeclared_g = 1", "vmtest", true);
    CHECK("V27b 严格拒隐式全局（编译期）", !e && err(e).find("COMPILE:") == 0);
  }

  // V28: 嵌套 pcall
  {
    auto r = run(f, "return pcall(function() return pcall(function() error(\"deep\") end) end)");
    CHECK("V28 嵌套 pcall", r && nres(r) >= 2 && truthy(r, 0, true) && truthy(r, 1, false));
  }

  // V29: __index 环
  {
    auto e = run(f, "local mt = {} setmt(mt, mt) mt.__index = mt local t = {} setmt(t, mt) return t.x");
    CHECK("V29 __index 环", !e && err(e) == "vmtest:0: '__index' chain too long; possible loop");
  }

  // V30: 作用域/块
  {
    auto r = run(f, "local function mk() local x = 1 do local y = 2 x = y end return x end return mk()");
    CHECK("V30 块作用域", r && is_i(r, 0, 2));
  }

  // V31: 无 vararg 函数里 ... 编译失败（前端已拦）——机制缺席对照
  {
    auto e = run(f, "local function f() return ... end");
    CHECK("V31 非 vararg ... 编译错", !e && err(e).find("COMPILE:") == 0);
  }

  // V32: 长串 + 转义
  {
    auto r = run(f, "local s = [[line1\nline2]] return #s, s == \"line1\\nline2\"");
    CHECK("V32 长串", r && is_i(r, 0, 11) && truthy(r, 1, true));
  }

  // V33–V38: __close / TBC（M5b-1）
  {
    // V33 正常作用域退出：内层先关
    auto r = run(f, R"(
      local log = ""
      local function mk(n) return setmt({}, {__close = function() log = log .. n end}) end
      do
        local a <close> = mk("a")
        local b <close> = mk("b")
      end
      return log
    )");
    CHECK("V33 close 逆序", r && is_s(r, 0, "ba"));

    // V34 错误路径：__close 收错误对象作第 2 参
    auto r2 = run(f, R"(
      local got = "?"
      local function g()
        local x <close> = setmt({}, {__close = function(o, e) got = type(e) end})
        error("orig")
      end
      pcall(g)
      return got
    )");
    CHECK("V34 close 收错误对象", r2 && is_s(r2, 0, "string"));

    // V35 __close 自身报错：closeprotected 换新错误续关并传播
    auto r3 = run(f, R"(
      local log = ""
      local function g()
        local x <close> = setmt({}, {__close = function() error("in-close") end})
        error("orig")
      end
      local ok, e = pcall(g)
      return ok, e
    )");
    CHECK("V35 close 内报错传播", r3 && nres(r3) == 2 && truthy(r3, 0, false) &&
                                     VM::string_view_of(r3->results[1]).find("in-close") != std::string::npos);

    // V36 non-closable 值
    auto e36 = run(f, "local function g() local x <close> = 42 return 1 end return g()");
    CHECK("V36 non-closable 报错",
          !e36 && err(e36) == "vmtest:0: variable 'x' got a non-closable value");

    // V37 false/nil 跳过（不报错、不关）
    auto r37 = run(f, R"(
      local log = ""
      do
        local a <close> = setmt({}, {__close = function() log = log .. "a" end})
        local n <close> = nil
        local fl <close> = false
      end
      return log
    )");
    CHECK("V37 nil/false 跳过", r37 && is_s(r37, 0, "a"));

    // V38 循环体每轮关
    auto r38 = run(f, R"(
      local log = ""
      local function cl(t) return setmt({}, {__close = function() log = log .. t end}) end
      for i = 1, 3 do
        local _ <close> = cl("i" .. i)
        local _2 <close> = cl("!")
      end
      return log
    )");
    CHECK("V38 循环体 close", r38 && is_s(r38, 0, "!i1!i2!i3"));
  }

  // ---- M5c-1：协程（create/resume/yield/status/wrap/running） ----
  {
    // V39 基本往返：yield 值交回 resume，resume 实参作 yield 返回值
    auto r39 = run(f, R"(
      local co = create(function(a, b)
        local c = yield(a + b, "mid")
        return c * 2
      end)
      local o1, v1, v2 = resume(co, 3, 4)
      local o2, v3 = resume(co, 10)
      local o3, v4 = resume(co)
      return o1, v1, v2, o2, v3, o3, v4, status(co)
    )");
    CHECK("V39 yield/resume 往返",
          r39 && truthy(r39, 0, true) && is_i(r39, 1, 7) && is_s(r39, 2, "mid") &&
              truthy(r39, 3, true) && is_i(r39, 4, 20) && truthy(r39, 5, false) &&
              is_s(r39, 7, "dead"));

    // V40 尾调用形态 yield（return yield(x)）：TAILCALL 不推 CI，必须用
    // 协程记录的 yield_base 取值——机制缺席会取到 body 的首参（负对照）
    auto r40 = run(f, R"(
      local co = create(function(x) return yield(x .. "!") end)
      local o1, v1 = resume(co, "a")
      local o2, v2 = resume(co, "b")
      return v1, v2
    )");
    CHECK("V40 尾调用 yield 取值", r40 && is_s(r40, 0, "a!") && is_s(r40, 1, "b"));

    // V41 死协程：resume 不抛，返回 (false, msg)
    auto r41 = run(f, R"(
      local co = create(function() return 1 end)
      resume(co)
      local ok, e = resume(co)
      return ok, e
    )");
    CHECK("V41 resume 死协程",
          r41 && truthy(r41, 0, false) && is_s(r41, 1, "cannot resume dead coroutine"));

    // V42 非挂起协程（自身 resume 自身）
    auto r42 = run(f, R"(
      local co
      co = create(function() return resume(co) end)
      local ok, a, b = resume(co)
      return ok, a, b
    )");
    CHECK("V42 resume 非挂起协程",
          r42 && truthy(r42, 0, true) && truthy(r42, 1, false) &&
              is_s(r42, 2, "cannot resume non-suspended coroutine"));

    // V43 协程内 error：位置前缀取协程帧（0-based 行号）
    auto r43 = run(f, R"(
      local co = create(function()
        yield(1)
        error("boom")
      end)
      resume(co)
      local ok, e = resume(co)
      return ok, e
    )");
    CHECK("V43 协程内 error 位置",
          r43 && truthy(r43, 0, false) && is_s(r43, 1, "vmtest:3: boom"));

    // V44 跨线程上值：协程改写 main 的局部（UpVal owner 机制；缺席则
    // 写进协程自己的栈，main 看不到 → 负对照）
    auto r44 = run(f, R"(
      local n = 0
      local co = create(function()
        n = n + 1
        yield(n)
        n = n + 10
      end)
      local _, a = resume(co)
      local mid = n
      resume(co)
      return a, mid, n
    )");
    CHECK("V44 跨协程上值读写",
          r44 && is_i(r44, 0, 1) && is_i(r44, 1, 1) && is_i(r44, 2, 11));

    // V45 协程内创建的闭包逃逸到 main
    auto r45 = run(f, R"(
      local fns = {}
      local co = create(function()
        for i = 0, 2 do
          local x = i * 10
          fns[i] = function() return x end
        end
        yield("built")
        return "done"
      end)
      resume(co)
      resume(co)
      return fns[0]() + fns[1]() + fns[2]()
    )");
    CHECK("V45 协程内闭包逃逸", r45 && is_i(r45, 0, 30));

    // V46 status 四态（running / suspended / normal / dead）
    auto r46 = run(f, R"(
      local s = {}
      local outer
      local inner = create(function()
        s.a = status(running())
        s.f = status(outer)
        return "i"
      end)
      outer = create(function()
        s.b = status(inner)
        resume(inner)
        s.c = status(inner)
        return "o"
      end)
      s.d = status(outer)
      resume(outer)
      s.e = status(outer)
      return s.d, s.b, s.a, s.f, s.c, s.e
    )");
    CHECK("V46 status 四态",
          r46 && is_s(r46, 0, "suspended") && is_s(r46, 1, "suspended") &&
              is_s(r46, 2, "running") && is_s(r46, 3, "normal") &&
              is_s(r46, 4, "dead") && is_s(r46, 5, "dead"));

    // V47 running：main 返回 ismain=true；协程内返回该协程本身 + false
    // （co 必须先声明再赋值，否则体内 co 是全局——Lua 作用域规则）
    auto r47 = run(f, R"(
      local m, ismain = running()
      local co
      co = create(function()
        local c, im = running()
        return im, c == co
      end)
      local ok, a, b = resume(co)
      return ismain, type(m), ok, a, b
    )");
    CHECK("V47 running/ismain",
          r47 && truthy(r47, 0, true) && is_s(r47, 1, "thread") &&
              truthy(r47, 2, true) && truthy(r47, 3, false) && truthy(r47, 4, true));

    // V48 wrap：正常多值 + 出错 raise（位置=调用点，非协程内）
    auto r48 = run(f, R"(
      local g = wrap(function(a, b) local c = yield(a + b, a - b) return c, c * 2 end)
      local x1, y1 = g(5, 3)
      local x2, y2 = g(10)
      local h = wrap(function() yield(1) error("inner") end)
      h()
      local ok, e = pcall(h)
      return x1, y1, x2, y2, ok, e
    )");
    CHECK("V48 wrap 多值与出错",
          r48 && is_i(r48, 0, 8) && is_i(r48, 1, 2) && is_i(r48, 2, 10) &&
              is_i(r48, 3, 20) && truthy(r48, 4, false) &&
              is_s(r48, 5, "vmtest:4: inner"));

    // V49 嵌套 resume：外层协程两次驱动内层（内层 yield 只回到直接调用者）
    auto r49 = run(f, R"(
      local log = ""
      local inner = create(function(x)
        log = log .. "i" .. x
        local y = yield(x * 10)
        log = log .. "j" .. y
        return y + 1
      end)
      local outer = create(function()
        local a, v = resume(inner, 2)
        log = log .. "|" .. v
        local b, w = resume(inner, 5)
        log = log .. "|" .. w
        yield(log)
        return log
      end)
      local o1, v1 = resume(outer)
      local o2, v2 = resume(outer)
      return o1, v1, o2, v2, status(inner), status(outer)
    )");
    CHECK("V49 嵌套 resume",
          r49 && truthy(r49, 0, true) && is_s(r49, 1, "i2|20j5|6") &&
              truthy(r49, 2, true) && is_s(r49, 3, "i2|20j5|6") &&
              is_s(r49, 4, "dead") && is_s(r49, 5, "dead"));

    // V50 <close> 跨 yield：yield 时不关，协程返回时才关（log 在 return
    // 表达式求值时已是终值）
    auto r50 = run(f, R"(
      local log = ""
      local mt = {__close = function(s) log = log .. "c" .. s.n end}
      local co = create(function()
        local a <close> = setmt({n = 1}, mt)
        yield("mid")
        log = log .. "|mid"
        return "ret"
      end)
      local o1, v1 = resume(co)
      local o2, v2 = resume(co)
      return v1, log, v2, log, status(co)
    )");
    CHECK("V50 close 跨 yield",
          r50 && is_s(r50, 0, "mid") && is_s(r50, 1, "|midc1") &&
              is_s(r50, 2, "ret") && is_s(r50, 3, "|midc1") && is_s(r50, 4, "dead"));

    // V51 main 里 yield：报"outside a coroutine"（不是 C 边界）
    auto r51 = run(f, R"(
      local ok, e = pcall(yield, 1)
      return ok, e
    )");
    CHECK("V51 main 里 yield 报错",
          r51 && truthy(r51, 0, false) &&
              is_s(r51, 1, "attempt to yield from outside a coroutine"));

    // V52 isyieldable：main=false，协程内=true
    auto r52 = run(f, R"(
      local a = isyieldable()
      local co = create(function() return isyieldable() end)
      local ok, b = resume(co)
      return a, ok, b
    )");
    CHECK("V52 isyieldable",
          r52 && truthy(r52, 0, false) && truthy(r52, 1, true) && truthy(r52, 2, true));

    // V53 协程独立栈：深递归撑栈只长协程的栈，main 不受影响
    auto r53 = run(f, R"(
      local rec
      rec = function(n) if n == 0 then return yield("deep") end return rec(n - 1) end
      local co = create(function() return rec(200) end)
      local o1, v1 = resume(co)
      local o2, v2 = resume(co, "back")
      return v1, v2, o2
    )");
    CHECK("V53 协程深递归",
          r53 && is_s(r53, 0, "deep") && is_s(r53, 1, "back") && truthy(r53, 2, true));

    // V54 thread 值不可运算/不可调用（错误消息带 "thread"，位置取报错帧）
    auto r54 = run(f, R"(
      local co = create(function() end)
      local o1, e1 = pcall(function() return co + 1 end)
      local o2, e2 = pcall(function() return co() end)
      return type(co), o1, e1, o2, e2
    )");
    CHECK("V54 thread 值不可运算/调用",
          r54 && is_s(r54, 0, "thread") && truthy(r54, 1, false) &&
              is_s(r54, 2, "vmtest:2: attempt to perform arithmetic on a thread value "
                            "(upvalue 'co')") &&
              truthy(r54, 3, false) &&
              is_s(r54, 4,
                   "vmtest:3: attempt to call a thread value (upvalue 'co')"));

    // V55 嵌套 resume 链必须被 C 调用限深拦住（参考 lua_resume 的 nCcalls++）。
    // 回归动机：续跑路径曾直接 execute() 不加计数（yield 抛出已解退 call() 的
    // 守卫），嵌套 resume 逃逸限深 → 原生栈溢出**崩溃**（修复前本用例直接 core）。
    // 不断言精确深度（两侧恒定偏移 3，官方测试也只卡 170<n<300），只断言
    // "跑到了很深 + 最终以 C stack overflow 收口"。
    auto r55 = run(f, R"(
      local count = 0
      local body
      body = function()
        yield()
        local f = wrap(body)
        f()
        count = count + 1
        f()
      end
      local g = wrap(body)
      g()
      local ok, e = pcall(g)
      return ok, e, count
    )");
    {
      const Value* e = res(r55, 1);
      const std::string msg =
          (r55 && e != nullptr && is_string(e)) ? std::string(VM::string_view_of(*e)) : "";
      std::size_t depth = 0;  // wrap raise 的调用点前缀级联层数（源里第二处 f()）
      for (std::size_t p = 0; (p = msg.find("vmtest:8: ", p)) != std::string::npos; p += 10)
        ++depth;
      CHECK("V55 嵌套 resume 限深不崩",
            r55 && truthy(r55, 0, false) && msg.ends_with("C stack overflow") &&
                depth > 100);
    }
  }

  // ---- M5c-2：yield 穿过 pcall（续延挂 CallInfo + 错误展开 findpcall） ----
  {
    // V56 基本：yield 的值交回 resume，pcall 内函数返回后 ok 位为 true
    auto r56 = run(f, R"(
      local co = create(function()
        local ok, a, b = pcall(function() yield(1, 2); return 7, 8 end)
        return ok, a, b
      end)
      local o1, v1, v2 = resume(co)
      local o2, v3, v4, v5 = resume(co)
      return o1, v1, v2, o2, v3, v4, v5
    )");
    CHECK("V56 yield 跨 pcall 基本",
          r56 && truthy(r56, 0, true) && is_i(r56, 1, 1) && is_i(r56, 2, 2) &&
              truthy(r56, 3, true) && truthy(r56, 4, true) && is_i(r56, 5, 7) &&
              is_i(r56, 6, 8));

    // V57 **resume 之后**才报错：本帧的 C++ try/catch 已随 yield 解退，
    // 保护点只能靠 CI 链上的续延（参考 findpcall + precover）。机制缺席
    // 则协程被这个本该被 pcall 吃掉的错误直接打死。
    auto r57 = run(f, R"(
      local co = create(function()
        local ok, e = pcall(function() yield(1); error("late boom") end)
        return ok, type(e), e
      end)
      resume(co)
      local o, a, b, c = resume(co)
      return o, a, b, c, status(co)
    )");
    CHECK("V57 resume 后报错被 pcall 捕获",
          r57 && truthy(r57, 0, true) && truthy(r57, 1, false) &&
              is_s(r57, 2, "string") && is_s(r57, 3, "vmtest:2: late boom") &&
              is_s(r57, 4, "dead"));

    // V58 嵌套两层 pcall 都被同一 yield 穿过；内层续延先收错误
    auto r58 = run(f, R"(
      local co = create(function()
        local ok1, r1 = pcall(function()
          local ok2, r2 = pcall(function() yield("inner"); return "ir" end)
          yield("outer")
          return ok2 .. ":" .. r2
        end)
        return ok1, r1
      end)
      local o1, v1 = resume(co)
      local o2, v2 = resume(co)
      local o3, v3, v4 = resume(co)
      return o1, v1, o2, v2, o3, v3, v4
    )");
    CHECK("V58 嵌套 pcall 双层穿过",
          r58 && truthy(r58, 0, true) && is_s(r58, 1, "inner") &&
              truthy(r58, 2, true) && is_s(r58, 3, "outer") &&
              truthy(r58, 4, true) && truthy(r58, 5, false) &&
              is_s(r58, 6, "vmtest:5: attempt to concatenate a boolean value "
                            "(local 'ok2')"));

    // V59 尾调用到 C 函数必须推 CI（参考 precallC）：否则 ci.func 与真实帧
    // 不符，续延落点错 → 结果少一值/串位。`return pcall(g3)` 就是这个形状。
    auto r59 = run(f, R"(
      local g3 = function() local v = yield("from3"); error("E:" .. v) end
      local g2 = function() return pcall(g3) end
      local g1 = function() local a,b,c = pcall(g2) return a,b,c end
      local co = create(function() local a,b,c = g1() return a,b,c end)
      local o1, a1, b1 = resume(co)
      local o2, a2, b2 = resume(co, "x")
      return o1, a1, b1, o2, a2, b2
    )");
    CHECK("V59 尾调用 C 函数推 CI",
          r59 && truthy(r59, 0, true) && is_s(r59, 1, "from3") &&
              res(r59, 2) != nullptr && is_nil(res(r59, 2)) &&
              truthy(r59, 3, true) && truthy(r59, 4, true) &&
              truthy(r59, 5, false));

    // V60 pcall 内 <close> + yield：close 在 pcall 函数正常返回时跑，
    // 且必须在续延收尾之前（结果里 log 已含 "X"）
    auto r60 = run(f, R"(
      local log = ""
      local mt = {__close = function(s) log = log .. s.v end}
      local co = create(function()
        local ok = pcall(function()
          local x <close> = setmt({v = "X"}, mt)
          yield("mid")
          return "r"
        end)
        return ok, log
      end)
      local o1, v1 = resume(co)
      local o2, v2, v3 = resume(co)
      return o1, v1, o2, v2, v3, log
    )");
    CHECK("V60 pcall 内 close + yield",
          r60 && truthy(r60, 0, true) && is_s(r60, 1, "mid") &&
              truthy(r60, 2, true) && truthy(r60, 3, true) &&
              is_s(r60, 4, "X") && is_s(r60, 5, "X"));

    // V61 同一 pcall 被多次 yield 穿过，最终以错误收尾
    auto r61 = run(f, R"(
      local co = create(function()
        local ok, e = pcall(function()
          yield(1)
          yield(2)
          yield(3)
          error("after3")
        end)
        return ok, e
      end)
      local o1 = resume(co)
      local o2 = resume(co)
      local o3 = resume(co)
      local o4, a4, b4 = resume(co)
      local o5 = resume(co)
      return o1, o2, o3, o4, a4, b4, o5, status(co)
    )");
    CHECK("V61 多次 yield 穿同一 pcall",
          r61 && truthy(r61, 0, true) && truthy(r61, 1, true) &&
              truthy(r61, 2, true) && truthy(r61, 3, true) &&
              truthy(r61, 4, false) && is_s(r61, 5, "vmtest:6: after3") &&
              truthy(r61, 6, false) && is_s(r61, 7, "dead"));

    // V62-V64：findpcall 收口路径**必须关被弹帧的 <close> 变量**。tbclist 是
    // per-thread 的，漏关就留下指向已失效帧的悬槽（V62/V63 表现为 __close
    // 该跑没跑，V64 直接段错误）；而错误值若放在待关变量之下，call_close 的
    // raise_top+push 会踩掉后一个变量的槽（V63 两个 <close> 时读到垃圾）。
    auto r62 = run(f, R"(
      local log = ""
      local mt = {__close = function(s) log = log .. s.v end}
      local co = create(function()
        local ok, e = pcall(function()
          local x <close> = setmt({v = "A"}, mt)
          yield(1)
          error("boom")
        end)
        return ok, log
      end)
      resume(co)
      local o, a, b = resume(co)
      return o, a, b, log
    )");
    CHECK("V62 收口关单个 close 变量",
          r62 && truthy(r62, 0, true) && truthy(r62, 1, false) &&
              is_s(r62, 2, "A") && is_s(r62, 3, "A"));

    auto r63 = run(f, R"(
      local log = ""
      local mt = {__close = function(s) log = log .. s.v end}
      local co = create(function()
        local ok = pcall(function()
          local a <close> = setmt({v = "1"}, mt)
          local b <close> = setmt({v = "2"}, mt)
          yield("y")
          error("x")
        end)
        return ok, log
      end)
      resume(co)
      local o, a, b = resume(co)
      return o, a, b, log
    )");
    CHECK("V63 收口逆序关多个 close",
          r63 && truthy(r63, 0, true) && truthy(r63, 1, false) &&
              is_s(r63, 2, "21") && is_s(r63, 3, "21"));

    auto r64 = run(f, R"(
      local log = ""
      local mt = {__close = function(s) log = log .. s.v end}
      local co = create(function()
        local out <close> = setmt({v = "OUT"}, mt)
        local ok = pcall(function()
          local inn <close> = setmt({v = "IN"}, mt)
          yield("y")
          error("x")
        end)
        return ok, log
      end)
      resume(co)
      local o, a, b = resume(co)
      return o, a, b, log
    )");
    CHECK("V64 内层收口关内层，外层帧返回时关外层",
          r64 && truthy(r64, 0, true) && truthy(r64, 1, false) &&
              is_s(r64, 2, "IN") && is_s(r64, 3, "INOUT"));
  }

  // ---- M5c-2 Stage 2：coroutine.close（参考 luaB_close + luaE_resetthread） ----
  {
    // V65 关已 yield 的协程：__close 收 1 参（正常式），协程转 dead
    auto r65 = run(f, R"(
      local log = ""
      local mt = {__close = function(s, e) log = log .. s.v .. "/" .. type(e) end}
      local co = create(function()
        local x <close> = setmt({v = "A"}, mt)
        yield("y")
        return "never"
      end)
      local o1 = resume(co)
      local o2, e2 = close(co)
      return o1, o2, e2, log, status(co)
    )");
    CHECK("V65 close 已 yield 的协程",
          r65 && truthy(r65, 0, true) && truthy(r65, 1, true) &&
              res(r65, 2) != nullptr && is_nil(res(r65, 2)) &&
              is_s(r65, 3, "A/nil") && is_s(r65, 4, "dead"));

    // V66 关"因错误死亡"的协程：参考把 status 透传，故返回 (false, 原错误)，
    // 即使 tbclist 早在错误展开时已清空
    auto r66 = run(f, R"(
      local log = ""
      local mt = {__close = function(s, e) log = log .. s.v .. "/" .. type(e) end}
      local co = create(function()
        local x <close> = setmt({v = "A"}, mt)
        error("boom")
      end)
      local o1, e1 = resume(co)
      local o2, e2 = close(co)
      return o1, e1, o2, e2, log
    )");
    CHECK("V66 close 错死的协程返回原错误",
          r66 && truthy(r66, 0, false) && is_s(r66, 1, "vmtest:5: boom") &&
              truthy(r66, 2, false) && is_s(r66, 3, "vmtest:5: boom") &&
              is_s(r66, 4, "A/string"));

    // V67 关正常返回死亡的协程 → (true)
    auto r67 = run(f, R"(
      local co = create(function() return 1 end)
      local o1 = resume(co)
      local o2, e2 = close(co)
      return o1, o2, e2, status(co)
    )");
    CHECK("V67 close 正常死亡的协程",
          r67 && truthy(r67, 0, true) && truthy(r67, 1, true) &&
              res(r67, 2) != nullptr && is_nil(res(r67, 2)) &&
              is_s(r67, 3, "dead"));

    // V68 关未启动的协程：也变 dead，之后 resume 报 dead
    auto r68 = run(f, R"(
      local co = create(function() return 1 end)
      local o1, e1 = close(co)
      local o2, e2 = resume(co)
      return o1, e1, status(co), o2, e2
    )");
    CHECK("V68 close 未启动的协程",
          r68 && truthy(r68, 0, true) && res(r68, 1) != nullptr &&
              is_nil(res(r68, 1)) && is_s(r68, 2, "dead") &&
              truthy(r68, 3, false) &&
              is_s(r68, 4, "cannot resume dead coroutine"));

    // V69 关自己：**不返回**（参考 luaD_throwbaselevel）——return 语句根本没跑，
    // 协程以 0 结果结束；<close> 变量照常关闭
    auto r69 = run(f, R"(
      local log = ""
      local mt = {__close = function(s) log = log .. "c" end}
      local co = create(function()
        local x <close> = setmt({v = 1}, mt)
        local ok, e = close()
        return "after", ok, e
      end)
      local o1, a, b = resume(co)
      return o1, a, b, log, status(co)
    )");
    CHECK("V69 close 自己不返回",
          r69 && truthy(r69, 0, true) && res(r69, 1) != nullptr &&
              is_nil(res(r69, 1)) && is_nil(res(r69, 2)) &&
              is_s(r69, 3, "c") && is_s(r69, 4, "dead"));

    // V70 关自己且 __close 报错：错误杀掉本协程
    auto r70 = run(f, R"(
      local mt = {__close = function(s) error("close fail") end}
      local co = create(function()
        local x <close> = setmt({v = 1}, mt)
        return close()
      end)
      local o1, e1 = resume(co)
      return o1, e1, status(co)
    )");
    CHECK("V70 close 自己 + __close 报错",
          r70 && truthy(r70, 0, false) &&
              is_s(r70, 1, "vmtest:1: close fail") && is_s(r70, 2, "dead"));

    // V71 关 normal 协程（它 resume 了我）：raise，不是返回 false
    auto r71 = run(f, R"(
      local outer
      local box = {}
      local inner = create(function()
        box.ok, box.e = pcall(close, outer)
        return "i"
      end)
      outer = create(function()
        resume(inner)
        return "outer done"
      end)
      local o1 = resume(outer)
      return o1, box.ok, box.e, status(outer), status(inner)
    )");
    CHECK("V71 close normal 协程报错",
          r71 && truthy(r71, 0, true) && truthy(r71, 1, false) &&
              is_s(r71, 2, "cannot close a normal coroutine") &&
              is_s(r71, 3, "dead") && is_s(r71, 4, "dead"));

    // V72 关 main（当前线程）：raise
    auto r72 = run(f, R"(
      local ok, e = pcall(close, running())
      return ok, e
    )");
    CHECK("V72 close main 报错",
          r72 && truthy(r72, 0, false) &&
              is_s(r72, 1, "cannot close main thread"));

    // V73 重复 close：两次都 (true)，__close 只跑一次
    auto r73 = run(f, R"(
      local log = ""
      local mt = {__close = function(s) log = log .. s.v end}
      local co = create(function()
        local x <close> = setmt({v = "1"}, mt)
        yield()
      end)
      resume(co)
      local a1, b1 = close(co)
      local a2, b2 = close(co)
      return a1, b1, a2, b2, log
    )");
    CHECK("V73 close 两次只关一次",
          r73 && truthy(r73, 0, true) && truthy(r73, 2, true) &&
              is_s(r73, 4, "1"));

    // V74 成链关闭（官方 cstack.lua 的形状）：__close 里关上一个协程
    auto r74 = run(f, R"(
      local count = 0
      local prev = nil
      for i = 1, 6 do
        local previous = prev
        local co = create(function()
          local cc <close> = setmt({v = ""}, {__close = function(s)
            count = count + 1
            if previous then
              local ok, e = close(previous)
              if not ok then count = count * 100 end
            end
          end})
          yield()
        end)
        resume(co)
        prev = co
      end
      local ok, e = close(prev)
      return ok, count
    )");
    CHECK("V74 成链 close（cstack 形状）",
          r74 && truthy(r74, 0, true) && is_i(r74, 1, 6));
  }

  // ---- M5c-2 Stage 3：__close 中 yield（可恢复关闭） ----
  {
    // V75 关到一半挂起、resume 后续关。参考 moveresults 的 CIST_CLSRET：
    // return 被推迟，等本帧 tbc 全关完才补做 poscall
    auto r75 = run(f, R"(
      local log = ""
      local mt = {__close = function(s) log = log .. "b" yield() log = log .. "c" end}
      local co = create(function()
        log = "a"
        local x <close> = setmt({}, mt)
        log = log .. "x"
        return "r"
      end)
      local o1 = resume(co)
      local o2 = resume(co)
      local o3 = resume(co)
      return o1, o2, o3, log, status(co)
    )");
    CHECK("V75 __close 中 yield：挂起后续关",
          r75 && truthy(r75, 0, true) && truthy(r75, 1, true) &&
              truthy(r75, 2, false) && is_s(r75, 3, "axbc") &&
              is_s(r75, 4, "dead"));

    // V76 __close 里 yield 的返回值 = 下次 resume 的实参；且协程返回值不丢
    // （这是"推迟 poscall"的核心证据：丢了就返回 0 个值）
    auto r76 = run(f, R"(
      local got = "init"
      local mt = {__close = function(s) got = yield("fromclose") return "cv" end}
      local co = create(function()
        local x <close> = setmt({}, mt)
        yield("body")
        return "done"
      end)
      local o1, v1 = resume(co)
      local o2, v2 = resume(co, "tor")
      local o3, v3 = resume(co, "second")
      return o1, v1, o2, v2, o3, v3, got, status(co)
    )");
    CHECK("V76 close 内 yield 收 resume 实参 + 返回值不丢",
          r76 && truthy(r76, 0, true) && is_s(r76, 1, "body") &&
              truthy(r76, 2, true) && is_s(r76, 3, "fromclose") &&
              truthy(r76, 4, true) && is_s(r76, 5, "done") &&
              is_s(r76, 6, "second") && is_s(r76, 7, "dead"));

    // V77 两个 <close> 变量各自 yield：必须交替推进（内层关完再关外层，
    // 每个都能挂起）。tbclist 就是待关清单，重入本帧续关
    auto r77 = run(f, R"(
      local log = ""
      local mt = {__close = function(s) log = log .. s.v yield() log = log .. s.v .. "-" end}
      local co = create(function()
        local a <close> = setmt({v = "1"}, mt)
        local b <close> = setmt({v = "2"}, mt)
        return "r"
      end)
      local s = ""
      for k = 1, 4 do
        local ok = resume(co)
        s = s .. (ok and "T" or "F")
      end
      return s, log, status(co)
    )");
    CHECK("V77 两个 close 变量各 yield：交替推进",
          r77 && is_s(r77, 0, "TTTF") && is_s(r77, 1, "22-11-") &&
              is_s(r77, 2, "dead"));

    // V78 同上但走 OP_CLOSE（块退出）而非 OP_RETURN：关完接着执行下一条
    // 指令即可，无需补做什么
    auto r78 = run(f, R"(
      local log = ""
      local mt = {__close = function(s) log = log .. s.v yield() log = log .. s.v .. "-" end}
      local co = create(function()
        do
          local a <close> = setmt({v = "1"}, mt)
          local b <close> = setmt({v = "2"}, mt)
        end
        log = log .. "|"
        return "r"
      end)
      local s = ""
      for k = 1, 4 do
        local ok = resume(co)
        s = s .. (ok and "T" or "F")
      end
      return s, log, status(co)
    )");
    CHECK("V78 OP_CLOSE 路径多变量的可恢复关闭",
          r78 && is_s(r78, 0, "TTTF") && is_s(r78, 1, "22-11-|") &&
              is_s(r78, 2, "dead"));

    // V79 __close 里 yield 之后再报错：错误照常杀掉协程
    auto r79 = run(f, R"(
      local log = ""
      local mt = {__close = function(s) log = log .. "c" yield() error("in close") end}
      local co = create(function()
        local x <close> = setmt({}, mt)
        return "r"
      end)
      local o1 = resume(co)
      local o2, e2 = resume(co)
      return o1, o2, e2, log, status(co)
    )");
    CHECK("V79 close 内 yield 后报错",
          r79 && truthy(r79, 0, true) && truthy(r79, 1, false) &&
              is_s(r79, 2, "vmtest:2: in close") && is_s(r79, 3, "c") &&
              is_s(r79, 4, "dead"));

    // V80 __close 中 yield 穿过 pcall（Stage 1 的续延 + Stage 3 的推迟返回）
    auto r80 = run(f, R"(
      local log = ""
      local mt = {__close = function(s) log = log .. "1" yield() log = log .. "2" end}
      local co = create(function()
        local ok = pcall(function()
          local x <close> = setmt({}, mt)
          return "inner"
        end)
        return ok, log
      end)
      local o1 = resume(co)
      local o2, a, b = resume(co)
      local o3 = resume(co)
      return o1, o2, a, b, o3, status(co)
    )");
    CHECK("V80 close 中 yield 穿 pcall",
          r80 && truthy(r80, 0, true) && truthy(r80, 1, true) &&
              truthy(r80, 2, true) && is_s(r80, 3, "12") &&
              truthy(r80, 4, false) && is_s(r80, 5, "dead"));

    // V81 循环体内每轮各关一次（OP_CLOSE 在循环里，可重入性反复验证）
    auto r81 = run(f, R"(
      local log = ""
      local mt = {__close = function(s) log = log .. "c" yield() log = log .. "C" end}
      local co = create(function()
        for i = 1, 2 do
          local x <close> = setmt({}, mt)
          log = log .. i
        end
        return "done"
      end)
      local s = ""
      for k = 1, 5 do
        local ok = resume(co)
        s = s .. (ok and "T" or "F")
      end
      return s, log, status(co)
    )");
    CHECK("V81 循环体每轮的可恢复关闭",
          r81 && is_s(r81, 0, "TTTFF") && is_s(r81, 1, "1cC2cC") &&
              is_s(r81, 2, "dead"));

    // V82 最刁的一个：错误展开到 pcall 边界、边界上关 <close>、__close 里
    // 再 yield。收口关闭只在**错误路径**上发生，所以被打断后续延必须以
    // err=true 收尾；错误值还要搬离栈（住在 top 之上，恢复后会被冲掉）。
    // 早先的 bug：pcall 假报成功并把栈上垃圾当结果（ok 错成 true）
    auto r82 = run(f, R"(
      local log = ""
      local mt = {__close = function(s) log = log .. s.v yield() log = log .. s.v .. "-" end}
      local co = create(function()
        local ok, e = pcall(function()
          local x <close> = setmt({v = "1"}, mt)
          error("boom")
        end)
        return ok, e, log
      end)
      local o1 = resume(co)
      local o2, a, b, c = resume(co)
      local o3 = resume(co)
      return o1, o2, a, b, c, o3, status(co)
    )");
    CHECK("V82 收口关闭中 yield：pcall 仍以错误收尾",
          r82 && truthy(r82, 0, true) && truthy(r82, 1, true) &&
              truthy(r82, 2, false) && is_s(r82, 3, "vmtest:6: boom") &&
              is_s(r82, 4, "11-") && truthy(r82, 5, false) &&
              is_s(r82, 6, "dead"));

    // V83 关**别的**协程、而它的 __close 里 yield：跨线程关闭 + 挂起，
    // 参考侧也是把两个协程都弄死（实测逐值钉住，非推测）
    auto r83 = run(f, R"(
      local log = ""
      local mt = {__close = function(s) log = log .. s.v yield() log = log .. s.v .. "-" end}
      local target = create(function()
        local x <close> = setmt({v = "T"}, mt)
        yield()
        log = log .. "unreachable"
      end)
      resume(target)
      local closer = create(function()
        local ok, e = close(target)
        return ok, e, log
      end)
      local o1, a1 = resume(closer)
      local o2, a2, b2 = resume(closer)
      local o3, a3 = resume(closer)
      return o1, a1, o2, a2, b2, o3, a3, log, status(target), status(closer)
    )");
    CHECK("V83 关别的协程且其 __close 里 yield",
          r83 && truthy(r83, 0, true) && truthy(r83, 1, false) &&
              truthy(r83, 2, false) &&
              is_s(r83, 3, "cannot resume dead coroutine") &&
              is_nil(res(r83, 4)) && truthy(r83, 5, false) &&
              is_s(r83, 6, "cannot resume dead coroutine") &&
              is_s(r83, 7, "T") && is_s(r83, 8, "dead") &&
              is_s(r83, 9, "dead"));
  }

  // V84-V96: GC 接线（M5b-2a）——收集器终于看得见 VM
  // 负对照（脚本 /tmp 侧，逐条拆机制跑）：根钩子缺席 → 崩；globals 不当根 →
  // 崩；不遍历 proto 常量 → V92 挂；压力模式不抬 top → V92+V93 挂；线程不回
  // grayagain → 崩。三条**至今没被单测抓到**、只能靠 asan/语料兜的：见 PLAN
  // 里 M5b-2a 那节的"负对照挖出的盲区"。
  {
    auto& c = f.collector;

    // V84: 闭包 + 上值 + 串在两次 full collect 后仍然可用（根集完整）
    auto r84 = run(f, R"(
      local function mk(n) local v = "v" .. n return function() return v end end
      local a, b = mk(1), mk(2)
      collectgarbage("collect")
      collectgarbage("collect")
      return a(), b()
    )");
    CHECK("V84 闭包/上值活过 collect",
          r84 && is_s(r84, 0, "v1") && is_s(r84, 1, "v2"));

    // V85: 死闭包真的被**回收**，不是"只泄漏不悬垂"
    c.full_gc();
    const auto cl0 = c.count_of(tt::VLCL);
    run(f, "local function g() return 1 end return g()");
    const auto cl1 = c.count_of(tt::VLCL);
    c.full_gc();
    const auto cl2 = c.count_of(tt::VLCL);
    CHECK("V85 死闭包被回收", cl1 > cl0 && cl2 == cl0);

    // V86: 协程对象纳入 GC——没人引用的协程被回收（M5c 之前它活在 VM deque 里，
    // 永远回收不了；现在它只被"引用它的地方"保命，和参考一致）
    c.full_gc();
    const auto th0 = c.count_of(tt::VTHREAD);
    run(f, "local co = create(function() yield(1) end) resume(co) return 1");
    const auto thm = c.count_of(tt::VTHREAD);
    c.full_gc();
    const auto th1 = c.count_of(tt::VTHREAD);
    CHECK("V86 丢弃的协程被回收", thm > th0 && th1 == th0);

    // V87: 线程被回收时先闭合它的开态上值（luaE_freethread 的 luaF_closeupval）。
    // holder 闭包引用的 i 是**已死协程栈上的开态上值**：不先把值抄进上值，
    // 这里就是读已释放的栈。预期值按参考实测钉（1, 2, "function"）。
    auto r87 = run(f, R"(
      local holder
      local function outer()
        local i = 0
        local co = create(function()
          holder = function() i = i + 1 return i end
          yield()
          i = 99
        end)
        resume(co)
        return co
      end
      outer()
      collectgarbage("collect")
      collectgarbage("collect")
      return holder(), holder(), type(holder)
    )");
    CHECK("V87 线程回收后开态上值已闭合",
          r87 && is_i(r87, 0, 1) && is_i(r87, 1, 2) && is_s(r87, 2, "function"));

    // V88: proto 常量表里的长串——只有把 proto 自己也纳入 GC 才有人标它。
    // （短串有 strt_ 索引兜着，长串不 intern，漏标就是直接悬垂。）
    auto r88 = run(f, R"(
      local function mk()
        return "a long string constant that is definitely not interned 0123456789"
      end
      local g = mk
      mk = nil
      collectgarbage("collect")
      collectgarbage("collect")
      return #g(), g()
    )");
    CHECK("V88 proto 常量活过 collect",
          r88 && is_i(r88, 0, 65) &&
          is_s(r88, 1, "a long string constant that is definitely not interned 0123456789"));

    // V89: collectgarbage 各选项（形状按参考实测钉）
    auto r89a = run(f, R"(
      local a = collectgarbage("isrunning")
      local b = collectgarbage("stop")
      local q = collectgarbage("isrunning")
      local d = collectgarbage("restart")
      local e = collectgarbage("isrunning")
      return a, b, q, d, e
    )");
    CHECK("V89a stop/restart/isrunning",
          r89a && truthy(r89a, 0, true) && is_i(r89a, 1, 0) &&
          truthy(r89a, 2, false) && is_i(r89a, 3, 0) && truthy(r89a, 4, true));
    auto r89b = run(f, "return collectgarbage(), collectgarbage(nil), collectgarbage('collect')");
    CHECK("V89b collect 与默认值（nil 也算缺席）",
          r89b && is_i(r89b, 0, 0) && is_i(r89b, 1, 0) && is_i(r89b, 2, 0));
    auto r89c = run(f, "local a = collectgarbage('count') return type(a), a > 0");
    CHECK("V89c count 是正数（KB 浮点）", r89c && is_s(r89c, 0, "number") && truthy(r89c, 1, true));
    auto r89d = run(f, "local a, b = collectgarbage('step', 1024), collectgarbage('step') return type(a), type(b)");
    CHECK("V89d step 返回布尔", r89d && is_s(r89d, 0, "boolean") && is_s(r89d, 1, "boolean"));
    // 返回的是**切换前**的模式；库默认增量（lua.c:753 才替 CLI 切分代）
    auto r89e = run(f, "local a = collectgarbage('generational') local b = collectgarbage('incremental') return a, b");
    CHECK("V89e generational/incremental 返回旧模式",
          r89e && is_s(r89e, 0, "incremental") && is_s(r89e, 1, "generational"));
    auto e89f = run(f, "collectgarbage('bogus')");
    CHECK("V89f 非法选项", !e89f && has_err(e89f, "bad argument #1 to 'collectgarbage' (invalid option 'bogus')"));
    auto e89g = run(f, "collectgarbage(1)");
    CHECK("V89g 数字选项先转串（不是类型错误）",
          !e89g && has_err(e89g, "(invalid option '1')"));
    auto e89h = run(f, "collectgarbage({})");
    CHECK("V89h 表选项才是类型错误",
          !e89h && has_err(e89h, "(string expected, got table)"));

    // V90: 元表活过 collect（Collector::set_metatable 的前向屏障）。必须在
    // 压力模式下测：非压力模式里 t 还是白的，屏障本来就不触发，测不出东西。
    // 裸写 t->metatable 在压力模式下实测直接段错误——黑表指着新建的白元表，
    // 元表当场被回收，随后 register_tbc 拿到野指针。
    c.set_stress(true);
    auto r90 = run(f, R"(
      local t = setmt({}, {__index = function() return 77 end})
      return t.anything
    )");
    c.set_stress(false);
    CHECK("V90 元表活过压力扫描（前向屏障）", r90 && is_i(r90, 0, 77));

    // V91: stop 只停"自动推进"，手动 collect 照做（参考 lua_gc 只对
    // GCSTPGC/GCSTPCLS 整体拒绝，GCSTPUSR 不拦 LUA_GCCOLLECT）
    auto r91 = run(f, R"(
      collectgarbage("stop")
      local q = collectgarbage("isrunning")
      local n = collectgarbage("count")
      collectgarbage("collect")
      collectgarbage("restart")
      return q, n > 0, collectgarbage("isrunning")
    )");
    CHECK("V91 stop 不影响手动 collect",
          r91 && truthy(r91, 0, false) && truthy(r91, 1, true) && truthy(r91, 2, true));

    // V92: 压力模式下的老对手——循环里的高槽局部变量不能被清成 nil。
    // traversethread 清"top 以上的死切片"的前提是 top 覆盖全部活局部；
    // 参考靠 checkGC 落点天然满足，压力模式靠把 top 抬到本帧顶满足。
    c.set_stress(true);
    auto r92 = run(f, R"(
      local x = 0
      for i = 1, 50 do x = x + i end
      local t = {}
      for i = 1, 20 do t[i] = "s" .. i end
      return x, t[13], #t
    )");
    c.set_stress(false);
    CHECK("V92 压力模式：高槽局部不被清栈",
          r92 && is_i(r92, 0, 1275) && is_s(r92, 1, "s13") && is_i(r92, 2, 21));

    // V93: 压力模式跑协程全家（挂起中的协程栈上也有"top 之上"的数据）
    c.set_stress(true);
    auto r93 = run(f, R"(
      local log = ""
      local function gen(n)
        for i = 1, n do
          log = log .. i
          yield(i * 10)
          log = log .. "-"
        end
        return "done"
      end
      local co = create(gen)
      local got = {}
      local n = 0
      while true do
        local ok, v = resume(co, 3)
        if not ok then break end
        if v == nil then break end
        got[n] = v
        n = n + 1
      end
      return got[0], got[1], n, log
    )");
    c.set_stress(false);
    CHECK("V93 压力模式：挂起的协程栈不被清坏",
          r93 && is_i(r93, 0, 10) && is_i(r93, 1, 20) && is_i(r93, 2, 4) &&
          is_s(r93, 3, "1-2-3-"));

    // V94: 协程死时的错误值只被 Coroutine::err 指着（resume 的返回值被丢弃、
    // "boom" 是短串但 strt_ 只是索引不是根集）——不标 err 就是悬垂。
    // 预期按参考实测钉：close 一个错死的协程返回 (false, 原错误值)。
    auto r94 = run(f, R"(
      local co = create(function() error("boom") end)
      resume(co)
      collectgarbage("collect")
      collectgarbage("collect")
      local ok, e = close(co)
      return ok, e
    )");
    CHECK("V94 协程的错误值活过 collect",
          r94 && truthy(r94, 0, false) && is_s(r94, 1, "vmtest:1: boom"));

    // V95: V82 的形状（收口关闭中 yield）在 GC 压力下重跑。这里承重的是
    // CallInfo::cont_errval——它不在栈上（见该字段注释），所以线程的栈遍历
    // 盖不到它，必须单独算根；漏标就是"pcall 交回一个已释放的错误串"。
    c.set_stress(true);
    auto r95 = run(f, R"(
      local log = ""
      local mt = {__close = function(s) log = log .. s.v yield() log = log .. s.v .. "-" end}
      local co = create(function()
        local ok, e = pcall(function()
          local x <close> = setmt({v = "1"}, mt)
          error("boom")
        end)
        return ok, e, log
      end)
      local o1 = resume(co)
      local o2, a, b, c1 = resume(co)
      local o3 = resume(co)
      return o1, o2, a, b, c1, o3, status(co)
    )");
    c.set_stress(false);
    CHECK("V95 收口关闭中 yield + GC 压力",
          r95 && truthy(r95, 0, true) && truthy(r95, 1, true) &&
              truthy(r95, 2, false) && is_s(r95, 3, "vmtest:6: boom") &&
              is_s(r95, 4, "11-") && truthy(r95, 5, false) &&
              is_s(r95, 6, "dead"));

    // V96: V87（线程回收时闭合开态上值）在压力下重跑——此时"线程什么时候死"
    // 不再由我们控制，扫描随时可能把它收掉，正是那条 free 路径要扛的场景。
    c.set_stress(true);
    auto r96 = run(f, R"(
      local holder
      local function outer()
        local i = 0
        local co = create(function()
          holder = function() i = i + 1 return i end
          yield()
          i = 99
        end)
        resume(co)
        return co
      end
      outer()
      return holder(), holder(), holder()
    )");
    c.set_stress(false);
    CHECK("V96 线程回收闭合上值 + GC 压力",
          r96 && is_i(r96, 0, 1) && is_i(r96, 1, 2) && is_i(r96, 2, 3));
  }

  // ---- V97-V104: `__gc` 终结器（M5b-3）+ 分代模式的根集 ----
  {
    // V97: 最基础的一条——不可达对象死亡时 `__gc` 跑，计数可见。
    // 参考实测同值（10 个对象 → 10 次终结）。
    auto r97 = run(f, R"(
      n = 0
      local function mk() return setmetatable({}, {__gc = function() n = n + 1 end}) end
      for i = 0, 9 do mk() end
      collectgarbage()
      return n
    )");
    CHECK("V97 __gc 在 collect 时跑", r97 && is_i(r97, 0, 10));

    // V98: 复活。参考实测：gc1 之后 res.v == 7 且 n == 1；再 collect 一次
    // 不会又终结一遍（FINALIZED 位已经清掉，但对象被 res 钉着所以没进
    // tobefnz；第三次 collect 时 res=nil 才真的死）。
    auto r98 = run(f, R"(
      res = nil
      n = 0
      local function mk() return setmetatable({v = 7}, {__gc = function(t) n = n + 1; res = t end}) end
      do mk() end
      collectgarbage()
      local a = n
      local b = res and res.v
      res = nil
      collectgarbage()
      return a, b, n, res
    )");
    CHECK("V98 __gc 里存回全局 = 复活，且不重复终结",
          r98 && is_i(r98, 0, 1) && is_i(r98, 1, 7) && is_i(r98, 2, 1) &&
              is_n(r98, 3));

    // V99: `__gc` 里报错**不许掀掉回收**。参考只发一条警告（默认 warnf==NULL
    // → 静默丢弃），回收继续跑完。这条是"错误双通道"的反面教材：终结器跑在
    // GC 中间，错误没有可去的调用方。
    auto r99 = run(f, R"(
      n = 0
      local function mk(i) return setmetatable({}, {__gc = function(t) n = n + 1; error("boom " .. i) end}) end
      for i = 0, 3 do mk() end
      collectgarbage()
      return n
    )");
    CHECK("V99 __gc 报错只警告，回收继续", r99 && is_i(r99, 0, 4));

    // V100: 终结器**跟着对象走，不跟着元表走**。参考实测 n == 1：
    // a 挂了 __gc 元表后摘掉元表 → 仍然进 finobj（FINALIZED 位已置），但
    // GCTM 当场查不到 __gc → 跳过调用；b 设两次 → 只终结一次。
    auto r100 = run(f, R"(
      n = 0
      local mt = {__gc = function() n = n + 1 end}
      local a = setmetatable({}, mt)
      setmetatable(a, nil)
      local b = setmetatable({}, mt)
      setmetatable(b, mt)
      a, b = nil, nil
      collectgarbage()
      return n
    )");
    CHECK("V100 摘掉元表仍算已注册终结器；重复设不重复终结", r100 && is_i(r100, 0, 1));

    // V101/V102: `__gc` 里不许 yield（参考走 luaD_callnoyield）。
    // 两条消息**不一样**，别合：main 里 yield 报 "outside a coroutine"，
    // 协程里的 __gc 里 yield 报 "across a C-call boundary"（参考实测）。
    auto r101 = run(f, R"(
      msg = "?"
      local co = create(function()
        do local t = setmetatable({}, {__gc = function()
          local ok, e = pcall(yield, 1)
          msg = tostring(ok) .. " " .. tostring(e)
        end}) end
        collectgarbage()
        return "done"
      end)
      resume(co)
      return msg
    )");
    CHECK("V101 __gc 里 yield 报 C-call boundary（不是 outside a coroutine）",
          r101 && is_s(r101, 0, "false attempt to yield across a C-call boundary"));

    // V102: isyieldable 在协程的 __gc 内是 **false**（参考实测）。
    // 这条把"isyieldable = 我在不在协程里"那个误读彻底钉死：判据是
    // yieldable(co) = 没有不可 yield 帧，M5c-1 记的"换宿主形态结论会变"
    // 在这里就是活的。
    auto r102 = run(f, R"(
      y = true
      local co = create(function()
        do local t = setmetatable({}, {__gc = function() y = isyieldable() end}) end
        collectgarbage()
        return 1
      end)
      resume(co)
      return y
    )");
    CHECK("V102 __gc 内 isyieldable() == false", r102 && truthy(r102, 0, false));
  }
  {
    // V103: **分代模式的根集**（M5b-3 顺手挖出来的真 bug）。
    // sweep2old 与 correct_graylist 各漏一条"线程不能涂黑"的分支：线程一黑，
    // traversethread 从此不再跑，**主栈就不是根了**——循环里 `local keep`
    // 指着的东西下一次 minor 直接消失。八张网一张都没响（vmdiff 从不切模式）。
    auto r103 = run(f, R"(
      collectgarbage("generational")
      local keep = {}
      for i = 0, 199 do
        local t = {}
        t["k" .. i] = {}
        t[1] = {}
        if i % 7 == 0 then keep[i] = t end
        t["k" .. i] = nil
      end
      collectgarbage()
      collectgarbage()
      local n = 0
      for k, v in pairs(keep) do n = n + 1 end
      collectgarbage("incremental")
      return n
    )");
    CHECK("V103 分代模式：局部变量仍是根（sweep2old/correct_graylist 不许涂黑线程）",
          r103 && is_i(r103, 0, 29));

    // V104: 分代模式下 `__gc` 也要跑（minor 的终结器路径与增量不同：
    // finishgencycle 里一次跑完，而不是 CallFin 态每步一个）。
    auto r104 = run(f, R"(
      n = 0
      collectgarbage("generational")
      local function mk() return setmetatable({}, {__gc = function() n = n + 1 end}) end
      for i = 0, 5 do mk() end
      collectgarbage()
      collectgarbage("incremental")
      return n
    )");
    CHECK("V104 分代模式下 __gc 照跑", r104 && is_i(r104, 0, 6));
  }

  // ============================================================
  // ---- V105-V116: M6 第五批，模式匹配器 + luaL_checkinteger 强转 ----
  // 这些不是"顺手加的"：每条都钉一处**照抄时容易凭记忆写错**的规格，且都在
  // matchdiff 的机械映射面之外（单侧坐标系里的绝对值锚点——差分网只保证
  // "两侧同形"，钉不住"本侧这个数就是 3"）。
  // 写法纪律：Lua 源一律 `R"lua( ... )lua"` 多行式。模式里到处是 `)"`，
  // 用无分隔符的 `R"(...)"` 会被 Lua 源自己提前终结（编译期就炸，算运气好）。
  // ============================================================
  {
    // V105: luaL_checkinteger（lauxlib.c）= lua_tointegerx → tointeger
    // （lvm.h:62，**含串强转**）→ F2Ieq。本侧此前两条都是反的：
    //   * 数字串**收**（"3" → 3），非数字串才报 "number expected, got string"；
    //   * 非整浮点**报错**（"number has no integer representation"），不是截断。
    // 实测依据：`string.sub("hello", 2.7)` 参考报错，本侧曾返回 "llo"。
    auto r105 = run(f, R"lua(
      return string.rep("x", "3"), ("x"):rep(2.0), string.rep("xy", "2")
    )lua");
    CHECK("V105a checkinteger：数字串照参考强转",
          r105 && is_s(r105, 0, "xxx") && is_s(r105, 1, "xx"));
    CHECK("V105b checkinteger：整值浮点可用", r105 && is_s(r105, 2, "xyxy"));
    auto r105c = run(f, R"lua(
      return string.sub("hello", 2.7)
    )lua");
    CHECK("V105c checkinteger：非整浮点报 no integer representation",
          has_err(r105c, "number has no integer representation"));
    auto r105d = run(f, R"lua(
      return string.rep("x", "3x")
    )lua");
    CHECK("V105d checkinteger：非数字串报 number expected",
          has_err(r105d, "number expected, got string"));
    auto r105e = run(f, R"lua(
      return string.rep("x", 0 / 0)
    )lua");
    CHECK("V105e checkinteger：NaN 也是 no integer representation",
          has_err(r105e, "number has no integer representation"));
  }
  {
    // V106: string.find 的**半开区间**（DIALECT §2）+ init 0-based。
    // 参考 "hello world":find("world") = (7,11) 闭区间；方言 = [6,11)。
    // 尾端点数值不变、起点去 +1 —— 这正是 ADR-0009 站点 #814/#815。
    auto r106 = run(f, R"lua(
      local s = "hello world"
      local a1, b1 = s:find("world")
      local a2, b2 = s:find("l", 3)
      local a3 = s:find("xyz")
      local a4, b4 = s:find("l", -3)
      return a1, b1, a2, b2, tostring(a3), a4, b4
    )lua");
    CHECK("V106 find：[start,end) 半开 + init/负 init 全 0-based",
          r106 && is_i(r106, 0, 6) && is_i(r106, 1, 11) && is_i(r106, 2, 3) &&
              is_i(r106, 3, 4) && is_s(r106, 4, "nil") && is_i(r106, 5, 9) &&
              is_i(r106, 6, 10));
    // 起点等于串尾是合法的（试空后缀），超过串尾才是"找不到"
    auto r106b = run(f, R"lua(
      local a, b = ("abc"):find("", 3)
      local c = ("abc"):find("", 4)
      return a, b, tostring(c)
    )lua");
    CHECK("V106b find：init==len 试空后缀，init>len 直接未命中",
          r106b && is_i(r106b, 0, 3) && is_i(r106b, 1, 3) &&
              is_s(r106b, 2, "nil"));
  }
  {
    // V107: 位置捕获 `()` 是 **0-based 偏移**（站点 #718：参考那个 +1 去掉）。
    // 它与 find 的半开起点同轴——这条不钉住，#718 改错了值比对网看不见。
    auto r107 = run(f, R"lua(
      local a, b, c = ("abc"):find("()b")
      local d, e, g = ("abc"):find("(b)")
      local h = ("abc"):match("()c")
      return a, b, c, d, e, g, h
    )lua");
    CHECK("V107 位置捕获 0-based（find 起点与位置捕获同步平移）",
          r107 && is_i(r107, 0, 1) && is_i(r107, 1, 2) && is_i(r107, 2, 1) &&
              is_i(r107, 3, 1) && is_i(r107, 4, 2) && is_s(r107, 5, "b") &&
              is_i(r107, 6, 2));
  }
  {
    // V108: gsub 的替换串展开 + maxn + "没改动返回原串"。
    // `%1` 在**没有捕获**的模式里 = 整个匹配（get_onecapture 的 i>=level 支）；
    // `%%` 是一个字面 %；maxn 截断后**尾巴必须还在**（本侧漏过一次：结果被
    // 截断在最后一次替换处，见 lua.libs 里那段注释）。
    auto r108 = run(f, R"lua(
      local r1, n1 = ("hello"):gsub("()", "%1")
      local r2, n2 = ("a-b"):gsub("%-", "%%")
      local r3, n3 = ("a-b"):gsub("%-", "%%x")
      local r4, n4 = ("abc"):gsub("x", "y")
      local r5, n5 = ("hello world, hello lua"):gsub("l", "L", 2)
      local r6, n6 = ("abc"):gsub(".", "%1")
      local r7, n7 = ("hello"):gsub("(l)(l)", "%2%1%1")
      return r1, n1, r2, n2, r3, n3, r4, n4, r5, n5, r6, n6, r7, n7
    )lua");
    CHECK("V108a gsub：位置捕获在替换串里是 0-based",
          r108 && is_s(r108, 0, "0h1e2l3l4o5") && is_i(r108, 1, 6));
    CHECK("V108b gsub：%% 与 %%x",
          r108 && is_s(r108, 2, "a%b") && is_s(r108, 4, "a%xb"));
    CHECK("V108c gsub：没改动返回原串且计数 0",
          r108 && is_s(r108, 6, "abc") && is_i(r108, 7, 0));
    CHECK("V108d gsub：maxn 截断后尾巴不丢",
          r108 && is_s(r108, 8, "heLLo world, hello lua") && is_i(r108, 9, 2));
    CHECK("V108e gsub：%1 无捕获 = 整个匹配",
          r108 && is_s(r108, 10, "abc") && is_i(r108, 11, 3));
    CHECK("V108f gsub：%1%2 反向", r108 && is_s(r108, 12, "helllo"));
  }
  {
    // V109: gmatch 三条照抄来的形状。
    //   * 空模式在**每个位置**命中一次（含串尾）⇒ "abc" 给 4 个空串；
    //   * `^` 在 gmatch 里**不是锚**（lstrlib.c:868 不剥它，就是个普通字符）；
    //   * init 超过串尾时游标放到 ls+1 ⇒ 一次都不进（不是从串尾试一次）。
    auto r109 = run(f, R"lua(
      local g = ""
      for k, v in ("a=1,b=2"):gmatch("(%w)=(%w)") do g = g .. k .. v .. ";" end
      local e = ""
      for m in ("abc"):gmatch("") do e = e .. "[" .. m .. "]" end
      local e2 = ""
      for m in ("^a^b"):gmatch("^") do e2 = e2 .. m end
      local n = 0
      for _ in ("abc"):gmatch(".", 99) do n = n + 1 end
      local z = 0
      for _ in ("abc"):gmatch(".", 0) do z = z + 1 end
      return g, e, e2, n, z
    )lua");
    CHECK("V109 gmatch：键值对 / 空匹配 4 次 / ^ 不锚定 / init 越界",
          r109 && is_s(r109, 0, "a1;b2;") && is_s(r109, 1, "[][][][]") &&
              is_s(r109, 2, "^^") && is_i(r109, 3, 0) && is_i(r109, 4, 3));
  }
  {
    // V110: 匹配器的九条 luaL_error —— 消息文本就是规格，逐条钉住。
    // 注意 `find("abc", ")")` **不报错**：')' 不在 SPECIALS 里，走的是普通
    // 子串路径；要逼出 "invalid pattern capture" 得用 match（恒走匹配器）。
    auto r110 = run(f, R"lua(
      local e1 = pcall(string.find, "abc", "[a")
      local e2 = pcall(string.find, "abc", "%9")
      local e3 = pcall(string.find, "abc", "%0")
      local e4 = pcall(string.find, "abc123", "(a")
      local e5 = pcall(string.find, "abc", ")")
      local e6 = pcall(string.match, "abc", ")")
      local e7 = pcall(string.find, "abc", "%f")
      local e7b = pcall(string.find, "abc", "a%")
      local e8 = pcall(string.find, "abc", "%f[")
      local e9 = pcall(string.find, "abc", "%b")
      local e10 = pcall(string.find, "abc", "(" .. string.rep("(", 32))
      local e11 = pcall(string.match, string.rep("a", 250),
                        string.rep("a-", 250) .. "z")
      local e12 = pcall(string.gsub, "abc", ".", "%z")
      return tostring(e1) .. "|" .. tostring(e5) .. "|" ..
             tostring(e7) .. "|" .. tostring(e7b) .. "|" ..
             tostring(e10) .. "|" .. tostring(e11)
    )lua");
    CHECK("V110 九条错误消息逐条对上参考",
          has_err(run(f, R"lua(
            local ok, m = string.find("abc", "[a")
            if not ok then error(m, 0) end
          )lua"), "malformed pattern (missing ']')") &&
              has_err(run(f, R"lua(
            local ok, m = string.find("abc", "%9")
            if not ok then error(m, 0) end
          )lua"), "invalid capture index %9") &&
              has_err(run(f, R"lua(
            local ok, m = string.find("abc", "%0")
            if not ok then error(m, 0) end
          )lua"), "invalid capture index %0") &&
              has_err(run(f, R"lua(
            local ok, m = string.find("abc123", "(a")
            if not ok then error(m, 0) end
          )lua"), "unfinished capture") &&
              has_err(run(f, R"lua(
            local ok, m = string.match("abc", ")")
            if not ok then error(m, 0) end
          )lua"), "invalid pattern capture") &&
              has_err(run(f, R"lua(
            local ok, m = string.find("abc", "%f")
            if not ok then error(m, 0) end
          )lua"), "missing '[' after '%f' in pattern") &&
              has_err(run(f, R"lua(
            local ok, m = string.find("abc", "%f[")
            if not ok then error(m, 0) end
          )lua"), "malformed pattern (missing ']')") &&
              has_err(run(f, R"lua(
            local ok, m = string.find("abc", "a%")
            if not ok then error(m, 0) end
          )lua"), "malformed pattern (ends with '%')") &&
              has_err(run(f, R"lua(
            local ok, m = string.find("abc", "%b")
            if not ok then error(m, 0) end
          )lua"), "malformed pattern (missing arguments to '%b')") &&
              has_err(run(f, R"lua(
            local ok, m = string.find("abc", "(" .. string.rep("(", 32))
            if not ok then error(m, 0) end
          )lua"), "too many captures") &&
              has_err(run(f, R"lua(
            local ok, m = string.match(string.rep("a", 250),
                                       string.rep("a-", 250) .. "z")
            if not ok then error(m, 0) end
          )lua"), "pattern too complex") &&
              has_err(run(f, R"lua(
            local ok, m = string.gsub("abc", ".", "%z")
            if not ok then error(m, 0) end
          )lua"), "invalid use of '%' in replacement string"));
    CHECK("V110z find 的 ) 走普通子串路径（不报错、未命中）",
          r110 && is_s(r110, 0, "false|true|false|false|false|false"));
  }
  {
    // V111: plain=true **不回落**到匹配器（str_find_aux 的 if/else 结构），
    // 以及 luaL_checklstring 对数字参数的强转（主语与模式都可以是数字）。
    auto r111 = run(f, R"lua(
      local a, b = string.find("a.c", ".", 0, true)
      local c, d = string.find("a.c", ".")
      local e, g = string.gsub(1234, "%d", "x")
      local h, i = string.gsub("abc", 98, "X")
      return a, b, c, d, e, g, h, i
    )lua");
    CHECK("V111a plain=true 找字面点，模式路径找任意字符",
          r111 && is_i(r111, 0, 1) && is_i(r111, 1, 2) && is_i(r111, 2, 0) &&
              is_i(r111, 3, 1));
    CHECK("V111b 数字主语转串；数字模式转的是**十进制文本**不是字节",
          r111 && is_s(r111, 4, "xxxx") && is_i(r111, 5, 4) &&
              is_s(r111, 6, "abc") && is_i(r111, 7, 0));
  }
  {
    // V112: gsub 的函数/表替换（add_value 的三条支路）。
    //   * 函数返回 nil/false ⇒ **保留原文**且不置 changed；
    //   * 表查键是 lua_gettable ⇒ 先 raw get，缺席才走 __index（本侧曾直接调
    //     finishget，把已有字段读成 nil，整条替换静默失效）；
    //   * 替换值是数字 ⇒ 按 tostring 拼；是表/函数（且非假值）⇒ 报错。
    auto r112 = run(f, R"lua(
      local r1 = string.gsub("abc", ".", function(c) return c:upper() end)
      local r2, n2 = string.gsub("abc", "(b)", function() return false end)
      local r3 = string.gsub("hello world", "hello", {hello = "bye"})
      local r4 = string.gsub("abc", "b", 0)
      local r5 = string.gsub("aXbYc", "%u",
                             function(c) return c:lower() .. "-" end)
      local t = setmetatable({}, {__index = function(_, k)
                                    return "[" .. k .. "]" end})
      local r6 = string.gsub("ab", "b", t)
      local r7, n7 = string.gsub("abc", "b", {})
      return r1, r2, n2, r3, r4, r5, r6, r7, n7
    )lua");
    CHECK("V112 函数/表/数字替换 + 假值保留原文 + __index 生效",
          r112 && is_s(r112, 0, "ABC") && is_s(r112, 1, "abc") &&
              is_i(r112, 2, 1) && is_s(r112, 3, "bye world") &&
              is_s(r112, 4, "a0c") && is_s(r112, 5, "ax-by-c") &&
              is_s(r112, 6, "a[b]") && is_s(r112, 7, "abc") &&
              is_i(r112, 8, 1));
    // 空表替换：**不报错**，查不到键就是 nil ⇒ 保留原文（上面 r7）。报错的是
    // "替换值是个真值但不是串/数"，比如函数返回表。
    auto r112h = run(f, R"lua(
      return string.gsub("abc", "b", function() return {} end)
    )lua");
    CHECK("V112h 替换值不是串/数则报错（带类型名）",
          has_err(r112h, "invalid replacement value (a table)"));
  }
  {
    // V113: **根纪律回归**。gsub 会在匹配中途调 Lua 函数，那一刻起：
    //   * 主语/模式若是**数字参数**转出来的临时串，它不能只活在 C++ 局部里；
    //   * 每次 intern 结果串之前，参数槽那条根不许先被结果写掉。
    // 这类 bug 值比对看不见（释放的内存常还留着旧值），判据是 asan + 紧帽；
    // 这里先钉"功能正确"，压力面交给 matchdiff 的 VMFLAGS 档与 memcap。
    auto r113 = run(f, R"lua(
      local r = string.gsub(12345, "%d", function(d) return d .. "!" end)
      local s = string.rep(tostring(r), 2)
      local a, b = string.find(12345678, "45")
      return r, s, a, b
    )lua");
    CHECK("V113 数字主语/模式跨 Lua 回调仍有效（临时串的根）",
          r113 && is_s(r113, 0, "1!2!3!4!5!") &&
              is_s(r113, 1, "1!2!3!4!5!1!2!3!4!5!") && is_i(r113, 2, 3) &&
              is_i(r113, 3, 5));
  }
  {
    // V114: `%f`（frontier）与 `%b`（balance）——照抄时最容易写错的两个类。
    // frontier 的判据是"前驱不在集合里 **且** 当前字符在"，串首的前驱是
    // '\0'；本侧不许读 s[-1]（越界），靠 `s == src_init` 判。
    auto r114 = run(f, R"lua(
      local a, b = string.find("aaa", "%f[%a]a")
      local c = string.find("baaa", "%f[%a]a")
      local d = string.match("(ab)c", "%b()")
      local e, g = string.find("(ab)c", "%b()")
      local h = string.match("a(b(c))d", "%b()")
      local i, j = string.find("x-y", "%f[-]-")
      return a, b, tostring(c), d, e, g, h, i, j
    )lua");
    CHECK("V114 %f/%b：串首前驱、嵌套平衡、未命中",
          r114 && is_i(r114, 0, 0) && is_i(r114, 1, 1) &&
              is_s(r114, 2, "nil") && is_s(r114, 3, "(ab)") &&
              is_i(r114, 4, 0) && is_i(r114, 5, 4) &&
              is_s(r114, 6, "(b(c))") && is_i(r114, 7, 1) &&
              is_i(r114, 8, 2));
  }
  {
    // V115: 字符串元表的 __index 指向 string 表（M5a 留的空占位在 M6 第四批
    // 换掉，匹配器四个函数一起跟上）——方法调用形态必须全部可用。
    auto r115 = run(f, R"lua(
      local s = "key=value"
      local a, b = s:find("=")
      local c = s:match("(%w+)=(%w+)")
      local n = 0
      for w in s:gmatch("%w+") do n = n + 1 end
      local r = s:gsub("=", ":")
      return a, b, c, n, r
    )lua");
    CHECK("V115 方法调用 find/match/gmatch/gsub 全通",
          r115 && is_i(r115, 0, 3) && is_i(r115, 1, 4) &&
              is_s(r115, 2, "key") && is_i(r115, 3, 2) &&
              is_s(r115, 4, "key:value"));
  }
  {
    // V116: 一次失败**不许**留下脏的捕获状态或游标（reprepstate 的等价物）。
    // 同一模式连用两次必须同结果；迭代器也不许把上次的 lastmatch 漏给下一个。
    auto r116 = run(f, R"lua(
      local a1 = string.match("abc", "(x)(a)")
      local a2 = string.match("abc", "(x)(a)")
      local b1 = string.match("abc", "(a)(x)")
      local b2 = string.match("abc", "(a)(b)")
      local it = ("a1b2"):gmatch("%a%d")
      local c1, c2, c3 = it(), it(), it()
      local d1 = string.match("abc", "(a)(b)")
      return tostring(a1), tostring(a2), tostring(b1), b2, c1, c2,
             tostring(c3), d1
    )lua");
    CHECK("V116 失败后状态复位（捕获/游标都不残留）",
          r116 && is_s(r116, 0, "nil") && is_s(r116, 1, "nil") &&
              is_s(r116, 2, "nil") && is_s(r116, 3, "a") &&
              is_s(r116, 4, "a1") && is_s(r116, 5, "b2") &&
              is_s(r116, 6, "nil") && is_s(r116, 7, "a"));
  }
  {
    // V117: 串→数强转的判据是**整串吃完**（参考 `luaO_str2num(...) ==
    // stlen + 1`，stlen 来自 `getlstr` = Lua 串**全长**，不是 C 串长）。
    // 本侧原来写的是 `*e == '\0'`：TString 恒 NUL 尾，所以 `"3\0"` 的解析
    // 尾指针停在**内嵌** NUL 上，旧判据把它当成合法数字（实测 `"3\0"+1`
    // 得 4，参考报错）。三处判据一起改（str_to_num / to_number_coerce /
    // ltm 的 to_num_coerce），这条把它们钉住：值比对网看不见这个差异，
    // 因为语料里几乎不出现内嵌 NUL 的数字串。
    // 顺带钉住"两侧都不许顺手放宽"的三件小事：尾随空白**收**、整值浮点串
    // **收**、比较与算术走同一判据。
    auto r117 = run(f, R"lua(
      local z = "3\0"
      local a = pcall(function() return z + 1 end)
      local b = pcall(function() return z * 2 end)
      local c = pcall(function() return z < 4 end)
      local d = pcall(function() return "3\0\0" + 1 end)
      local e = pcall(string.rep, "x", z)
      local g = pcall(string.sub, "hello", z)
      local h = pcall(string.rep, "x", "3 ")
      local i = pcall(string.rep, "x", "3.0")
      local j = pcall(string.rep, "x", " 3")
      return tostring(a) .. "," .. tostring(b) .. "," .. tostring(c) .. "," ..
             tostring(d) .. "," .. tostring(e) .. "," .. tostring(g) .. "," ..
             tostring(h) .. "," .. tostring(i) .. "," .. tostring(j)
    )lua");
    CHECK("V117a 内嵌 NUL 的数字串不是合法数字（算术/比较/checkinteger 同判据）",
          r117 && is_s(r117, 0, "false,false,false,false,false,false,true,true,true"));
    CHECK("V117b 内嵌 NUL 串：算术报 add、库函数报 number expected",
          has_err(run(f, R"lua(
            local z = "3\0"
            return z + 1
          )lua"), "attempt to add a 'string' with a 'number'") &&
              has_err(run(f, R"lua(
            local z = "3\0"
            return string.rep("x", z)
          )lua"), "bad argument #2 to 'rep' (number expected, got string)"));
    // 反面对照：合法形状必须**照收**，否则这条网就成了"一律拒绝"也过
    auto r117c = run(f, R"lua(
      return string.rep("x", "3 "), string.rep("x", "3.0"), string.rep("x", " 3"),
             #("3\0" .. "!")
    )lua");
    // "3\0" 是 2 字节，拼上 "!" 是 3 字节（不是 4：别把转义按字符数算）
    CHECK("V117c 尾随空白/整值浮点串照收；串本身仍可拼接（长度 3）",
          r117c && is_s(r117c, 0, "xxx") && is_s(r117c, 1, "xxx") &&
              is_s(r117c, 2, "xxx") && is_i(r117c, 3, 3));
  }
  {
    // V118: **math.fmod 先查第 2 参再查第 1 参**。参考源文件把两个
    // luaL_checknumber 写在同一个表达式里（lmathlib.c:141），C++ 不规定求值
    // 顺序，而参考那个构建从右往左 —— 于是 `math.fmod()` 报的是 **#2**。
    // 这是"参考的未定义行为被编成二进制事实"：不钉住，下一个人照左到右改回去
    // 就是一次与参考的行为偏差（同族的 ult/ldexp/atan/log 是两条语句，左到右）。
    CHECK("V118a fmod 零实参报 #2（不是 #1）",
          has_err(run(f, R"lua(
            return math.fmod()
          )lua"), "bad argument #2 to 'fmod' (number expected, got no value)"));
    CHECK("V118b fmod 第 1 参是表 ⇒ 报 #1（第 2 参合法时）",
          has_err(run(f, R"lua(
            return math.fmod({}, 2)
          )lua"), "bad argument #1 to 'fmod' (number expected, got table)"));
    CHECK("V118c fmod 两参都坏 ⇒ 报 #2",
          has_err(run(f, R"lua(
            return math.fmod("x", "y")
          )lua"), "bad argument #2 to 'fmod' (number expected, got string)"));
    // 对照：ldexp 是左到右（两条语句），第 1 参坏就报 #1
    CHECK("V118d 对照 ldexp 仍是左到右（别把 fmod 的特例推广开）",
          has_err(run(f, R"lua(
            return math.ldexp({}, 1)
          )lua"), "bad argument #1 to 'ldexp' (number expected, got table)"));
  }
  {
    // V119: `check_int` 的文案分界判的是 **`lua_isnumber`（含数字串）**，不是
    // 存储类型。参考 `interror`（lauxlib.c）：`if (lua_isnumber(L,arg))` 报
    // "number has no integer representation"，否则 "number expected, got X"。
    // 所以 "3.5" 是前者、"x" 是后者。第五批只修了一半（数字串一律落到后者），
    // 这条跨库规格由 mathdiff 抓到，string.rep/sub 一起中招。
    CHECK("V119a 数字串但没有整数表示 ⇒ no integer representation",
          has_err(run(f, R"lua(
            return string.rep("x", "3.5")
          )lua"), "number has no integer representation") &&
              has_err(run(f, R"lua(
            return string.sub("hello", "2.5")
          )lua"), "number has no integer representation") &&
              has_err(run(f, R"lua(
            return math.ult("3.5", 1)
          )lua"), "number has no integer representation"));
    CHECK("V119b 压根不是数 ⇒ number expected, got <类型>",
          has_err(run(f, R"lua(
            return math.ult("x", 1)
          )lua"), "number expected, got string") &&
              has_err(run(f, R"lua(
            return math.ult(nil, 1)
          )lua"), "number expected, got nil"));
  }
  {
    // V120: math 的**结果类型**是规格（不是实现细节）：tostring 分得开 3 与 3.0，
    // 而差分网比的就是这些字节。逐条来自实测。
    auto r120 = run(f, R"lua(
      return tostring(math.abs(math.mininteger)),       -- 无符号取负：还是它自己
             tostring(math.abs("-3")),                  -- 串强转 ⇒ 浮点
             tostring(math.fmod(7, 3)),                 -- 两整数 ⇒ 整数
             tostring(math.fmod(7.5, 2)),               -- 有浮点 ⇒ 浮点
             tostring(math.fmod(math.mininteger, -1)),  -- 特判 0（避开溢出）
             tostring(math.ceil(-0.5)),                 -- -0.0 整进整数 ⇒ 0
             tostring(math.floor(math.huge)),           -- 整不进去 ⇒ 保持浮点
             tostring(math.max(3, 3.0)),                -- 返回**第一个**最大值
             tostring(math.modf(3)),                    -- 整数路径
             math.min({})                               -- 单参不比较也不报错
    )lua");
    CHECK("V120 结果类型与返回原值规则逐条对上参考",
          r120 && is_s(r120, 0, "-9223372036854775808") &&
              is_s(r120, 1, "3.0") && is_s(r120, 2, "1") &&
              is_s(r120, 3, "1.5") && is_s(r120, 4, "0") &&
              is_s(r120, 5, "0") && is_s(r120, 6, "inf") &&
              is_s(r120, 7, "3") && is_s(r120, 8, "3") &&
              is_t(r120, 9));
    // modf 的第二值是**浮点 0**（整数路径下参考 push 的是 number 0）
    auto r120b = run(f, R"lua(
      local i, f = math.modf(3)
      return math.type(i), math.type(f), tostring(f)
    )lua");
    CHECK("V120b modf(3) 的第二值是浮点 0.0",
          r120b && is_s(r120b, 0, "integer") && is_s(r120b, 1, "float") &&
              is_s(r120b, 2, "0.0"));
    // 缺席实参：abs/ceil/floor/modf **没有 checkany**，由 checknumber 报
    // "got no value"；max/min/type/tointeger 才有 checkany（"value expected"）
    CHECK("V120c 缺席实参的两类文案（有/无 checkany 的函数不同）",
          has_err(run(f, R"lua(
            return math.abs()
          )lua"), "bad argument #1 to 'abs' (number expected, got no value)") &&
              has_err(run(f, R"lua(
            return math.modf()
          )lua"), "bad argument #1 to 'modf' (number expected, got no value)") &&
              has_err(run(f, R"lua(
            return math.max()
          )lua"), "bad argument #1 to 'max' (value expected)") &&
              has_err(run(f, R"lua(
            return math.type()
          )lua"), "bad argument #1 to 'type' (value expected)"));
  }
  {
    // V121: 浮点位级细节。**log 的底数特例不是优化是规格**：log(8,2) 走
    // log2(8) 得精确的 3.0，而 log(8)/log(2) 是 3.0000000000000004；
    // 另外 -nan 的符号位要保住（M2c 那个格式化器的判据）。
    auto r121 = run(f, R"lua(
      return tostring(math.log(8, 2)), tostring(math.log(1000, 10)),
             tostring(math.log(1000) / math.log(10)),
             tostring(math.log(100, 2)),
             tostring(math.log(100) / math.log(2)),
             tostring(math.sqrt(-1)), tostring(math.log(-1)),
             tostring(math.pi), tostring(math.huge),
             tostring(math.maxinteger), tostring(math.mininteger),
             math.type(math.pi) .. "/" .. math.type(math.maxinteger)
    )lua");
    // **log 的底数特例是可观察的**（lmathlib.c:158 走 log2/log10），但要挑对
    // 输入才钉得住：log(8,2) 两条路都给 3.0（我第一版拿它当锚点，白钉）。
    // 实测 log(1000,10) = 3.0 而换底是 2.9999999999999996；
    // log(100,2) = 6.6438561897747244 而换底是 ...7253。
    CHECK("V121 log 特例 / -nan / 四个常量的值与类型",
          r121 && is_s(r121, 0, "3.0") && is_s(r121, 1, "3.0") &&
              is_s(r121, 2, "2.9999999999999996") &&
              is_s(r121, 3, "6.6438561897747244") &&
              is_s(r121, 4, "6.6438561897747253") &&
              is_s(r121, 5, "-nan") && is_s(r121, 6, "-nan") &&
              is_s(r121, 7, "3.1415926535897931") && is_s(r121, 8, "inf") &&
              is_s(r121, 9, "9223372036854775807") &&
              is_s(r121, 10, "-9223372036854775808") &&
              is_s(r121, 11, "float/integer"));
  }
  {
    // V122: 随机数**不比值**（本侧引擎与参考不同形，git:AGENTS.md §7），所以这里钉的
    // 全是与引擎无关的性质：返回类型、区间与端点、重播复现、错误文案。
    auto r122 = run(f, R"lua(
      math.randomseed(7)
      local a1, a2, a3 = math.random(0), math.random(), math.random(1, 100)
      local x, y = math.randomseed(7)
      local ok = (a1 == math.random(0) and a2 == math.random() and
                  a3 == math.random(1, 100))
      local t1, t2, t3 = math.type(math.random(0)), math.type(math.random()),
                         math.type(math.random(1, 6))
      local f = math.random()
      local lo, hi = 9, -9
      for i = 1, 4000 do
        local r = math.random(-3, -1)
        if r < lo then lo = r end
        if r > hi then hi = r end
      end
      local seen = {}
      for i = 1, 4000 do seen[math.random(1, 3)] = true end
      local all = seen[1] and seen[2] and seen[3]
      return tostring(ok), tostring(x), tostring(y), math.type(x), math.type(y),
             t1 .. "/" .. t2 .. "/" .. t3, tostring(f >= 0 and f < 1),
             tostring(lo) .. "," .. tostring(hi), tostring(all)
    )lua");
    CHECK("V122 随机数：重播复现 / 类型 / 区间与端点 / 种子是两个整数",
          r122 && is_s(r122, 0, "true") && is_s(r122, 3, "integer") &&
              is_s(r122, 4, "integer") &&
              is_s(r122, 5, "integer/float/integer") && is_s(r122, 6, "true") &&
              is_s(r122, 7, "-3,-1") && is_s(r122, 8, "true"));
    CHECK("V122b 随机数的三条错误文案（与引擎无关，照比）",
          has_err(run(f, R"lua(
            return math.random(5, 1)
          )lua"), "bad argument #1 to 'random' (interval is empty)") &&
              has_err(run(f, R"lua(
            return math.random(1, 2, 3)
          )lua"), "wrong number of arguments") &&
              has_err(run(f, R"lua(
            return math.random("x")
          )lua"), "number expected, got string"));
  }
  {
    // V123: max/min 走的是**完整比较**（会跑 __lt，也会为"数字 vs 串"报错），
    // 且 NaN 的比较恒 false ⇒ 返回**先出现**的那个。参考用 lua_compare，本侧
    // 必须用同一条 VM 比较入口（不是裸 <）。两侧实测同值：
    //   max(mt,1) → 1（问的是 mt<1，__lt 恒真 ⇒ 换成第 2 个）
    //   min(mt,1) → 1（问的是 1<mt，__lt 恒真 ⇒ 也换成第 2 个）
    //   max(NaN,1) → -nan（NaN<1 假 ⇒ 留第 1 个）；max(1,NaN) → 1
    auto r123 = run(f, R"lua(
      local mt = setmetatable({}, {__lt = function() return true end})
      local a, b = math.max(mt, 1), math.min(mt, 1)
      local c, d, e = math.max(0 / 0, 1), math.max(1, 0 / 0), math.min(0 / 0, 1)
      return tostring(a), tostring(b), type(c), tostring(d), tostring(e),
             tostring(math.max(3, 3.0, 3))
    )lua");
    CHECK("V123 max/min 跑元表比较，NaN 时返回先出现的",
          r123 && is_s(r123, 0, "1") && is_s(r123, 1, "1") &&
              is_s(r123, 2, "number") && is_s(r123, 3, "1") &&
              is_s(r123, 4, "-nan") && is_s(r123, 5, "3"));
    CHECK("V123b max 混数字与串 ⇒ 运行期比较错（不是参数检查）",
          has_err(run(f, R"lua(
            return math.max(1, "2")
          )lua"), "attempt to compare number with string"));
  }
  {
    // V124: **数字序比较不许把整数转成 double 再比**（参考 LTnum/LEnum，
    // lvm.c:499/519）。本侧原来写的是 `to_number_coerce` 两边转 double：
    //   * 整数-整数：-9223372036854775808 与 ...807 转成 double 是同一个数，
    //     于是 `math.max(minint, minint+1)` 返回较小那个（mathdiff 抓到）；
    //   * 整数-浮点：整数装不进 double 时，参考把**浮点**取整成整数来比
    //     （`<` 用 ceil、`<=` 用 floor，方向不同），取整失败才按符号定 ——
    //     实测 `maxint < 2^63` 该 true、`maxint >= 2^63` 该 false、
    //     `maxint < maxint+0.0` 该 true。
    // 等值不受影响（本侧那条路本来就是精确判等，实测两侧 18 条等值全同）。
    auto r124 = run(f, R"lua(
      local MI, MA = math.mininteger, math.maxinteger
      local f2_63, m2_63 = 2.0^63, -2.0^63
      return tostring(MA < f2_63) .. "," .. tostring(MA <= f2_63) .. "," ..
             tostring(MA > f2_63) .. "," .. tostring(MA >= f2_63) .. "," ..
             tostring(MI < m2_63) .. "," .. tostring(MI <= m2_63) .. "," ..
             tostring(MI > m2_63) .. "," .. tostring(MI >= m2_63)
    )lua");
    CHECK("V124a 整数 vs 2^63 的四向比较逐条对上参考",
          r124 && is_s(r124, 0, "true,true,false,false,false,true,false,true"));
    auto r124b = run(f, R"lua(
      local MI, MA = math.mininteger, math.maxinteger
      return tostring(MI < MI + 1) .. "," .. tostring(MA - 1 < MA) .. "," ..
             tostring(MA > MA - 1) .. "," .. tostring(MA < MA + 0.0) .. "," ..
             tostring(MA <= MA + 0.0) .. "," .. tostring(MI > MI - 0.0) .. "," ..
             tostring((2.0^63 - 0.5) > MA) .. "," .. tostring(2.0^63 > MA)
    )lua");
    CHECK("V124b 相邻大整数与「取整方向」逐条对上参考",
          r124b && is_s(r124b, 0, "true,true,true,true,true,false,true,true"));
    // 反面对照：小整数与 2^53 以内必须照旧正确（别把修复写成"一律按整数比"）
    auto r124c = run(f, R"lua(
      return tostring(1 < 2) .. "," .. tostring(2.5 <= 2.5) .. "," ..
             tostring(2.0^53 == 9007199254740992) .. "," ..
             tostring(9007199254740994 > 2.0^53) .. "," ..
             tostring((0/0) < 1) .. "," .. tostring(1 < (0/0)) .. "," ..
             tostring(math.huge > math.maxinteger)
    )lua");
    CHECK("V124c 小整数/浮点/NaN 的比较不受修复影响",
          r124c && is_s(r124c, 0, "true,true,true,true,false,false,true"));
  }
  {
    // V125: **报错消息里的函数名是"调用点推出来的"，不是注册名**（M6 第七批）。
    // 参考那条链：luaL_argerror → lua_getinfo("n") → getfuncname（回溯调用者的
    // 字节码：CALL 的 A 寄存器怎么来的）→ 拿不到再 pushglobalfuncname（到 loaded
    // 里搜函数对象，拼点号名）→ 最后才是 "?"。
    // 下面每一行的期望值**都是在参考上实测**的（同一张矩阵的差分版见
    // tools/reftable/fnamendiff.py；两侧都跑，所以抄错一个名字就会红）。
    // 曾经本侧一律打注册名，于是 `string.rep(...)` 报 'string.rep'（参考报
    // 'rep'）、`local q = string.rep; q(...)` 报 'string.rep'（参考报 'q'）。
    struct Name_case {
      const char* tag;
      const char* src;
      const char* want;
    };
    // clang-format off
    constexpr Name_case kNames[] = {
        // ---- 调用点回溯（getfuncname → getobjname） ----
        {"点号直接调用 ⇒ 裸名", "return string.rep(\"x\",\"3x\")",
         "bad argument #2 to 'rep' (number expected, got string)"},
        {"局部别名 ⇒ 变量名", "local q = string.rep return q(\"x\",\"3x\")",
         "bad argument #2 to 'q' (number expected, got string)"},
        {"上值别名 ⇒ 上值名",
         "local up = string.rep local function g() return up(\"x\",\"3x\") end return g()",
         "bad argument #2 to 'up' (number expected, got string)"},
        {"表字段 ⇒ 字段名", "local t = {r = string.rep} return t.r(\"x\",\"3x\")",
         "bad argument #2 to 'r' (number expected, got string)"},
        {"动态键 ⇒ 问号", "local t = {r = string.rep} local k = \"r\" return t[k](\"x\",\"3x\")",
         "bad argument #2 to '?' (number expected, got string)"},
        {"括号包裹（MOVE 追溯）", "return (string.rep)(\"x\",\"3x\")",
         "bad argument #2 to 'rep' (number expected, got string)"},
        {"尾调用（TAILCALL 也算调用点）",
         "local function g(a,b) return string.rep(a,b) end return g(\"x\",\"3x\")",
         "bad argument #2 to 'rep' (number expected, got string)"},
        {"形参位 ⇒ 形参名（官方 checkerror 就是这个形状）",
         "local function ce(msg, fn, ...) return fn(...) end return ce(\"\", string.rep, \"x\",\"3x\")",
         "bad argument #2 to 'fn' (number expected, got string)"},
        // ---- 调用者是 C 帧 ⇒ 退回 loaded 搜索（点号名） ----
        {"pcall 传函数 ⇒ 点号名",
         "local ok,m = pcall(string.rep,\"x\",\"3x\") error(m,0)",
         "bad argument #2 to 'string.rep' (number expected, got string)"},
        {"base 库函数 ⇒ 剥掉 _G. 前缀",
         "local ok,m = pcall(getmetatable) error(m,0)",
         "bad argument #1 to 'getmetatable' (value expected)"},
        // ---- 三条文案规则 ----
        {"冒号调用且 self 就是坏的 ⇒ calling ... on bad self",
         "local z = setmetatable({}, {__index = string}) return z:rep(1,2)",
         "calling 'rep' on bad self (string expected, got table)"},
        {"冒号调用 ⇒ 参数号减一（self 不计数）", "return (\"x\"):rep(\"3x\")",
         "bad argument #1 to 'rep' (number expected, got string)"},
        {"穿过 __call 多出的实参 ⇒ bad extra argument",
         "local c = setmetatable({}, {__call = string.rep}) return c(\"x\",\"3x\")",
         "bad extra argument #1 to 'c' (string expected, got table)"},
        // ---- 元方法调用：名字是**去掉 __ 的元方法名** ----
        {"__unm", "local a = setmetatable({}, {__unm = string.rep}) return -a",
         "bad argument #1 to 'unm' (string expected, got table)"},
        {"__len", "local a = setmetatable({}, {__len = string.rep}) return #a",
         "bad argument #1 to 'len' (string expected, got table)"},
        {"__concat", "local a = setmetatable({}, {__concat = string.rep}) return a .. \"x\"",
         "bad argument #1 to 'concat' (string expected, got table)"},
        {"__le", "local a = setmetatable({}, {__le = string.rep}) return a <= \"x\"",
         "bad argument #1 to 'le' (string expected, got table)"},
        {"__index", "local a = setmetatable({}, {__index = string.rep}) return a.k",
         "bad argument #1 to 'index' (string expected, got table)"},
        {"__newindex", "local a = setmetatable({}, {__newindex = string.rep}) a.k = 1",
         "bad argument #1 to 'newindex' (string expected, got table)"},
        {"MMBIN 的 C 域（__idiv）",
         "local a = setmetatable({}, {__idiv = string.rep}) return a // 2",
         "bad argument #1 to 'idiv' (string expected, got table)"},
        {"MMBIN 的 C 域（__shl）",
         "local a = setmetatable({}, {__shl = string.rep}) return a << 2",
         "bad argument #1 to 'shl' (string expected, got table)"},
        // ---- 泛型 for 的迭代器：名字来自 TFORCALL，不是寄存器 ----
        {"for 迭代器报错 ⇒ for iterator", "for k in pairs(3) do end",
         "bad argument #1 to 'for iterator' (table expected, got number)"},
        {"调用 nil（TFORCALL 处）", "local x = nil for k in x do end",
         "attempt to call a nil value (for iterator 'for iterator')"},
    };
    // clang-format on
    for (const auto& c : kNames) {
      CHECK(std::string("V125 名字解析：") + c.tag, has_err(run(f, c.src), c.want));
    }
    // __call 穿透计数：参考的上限是 **15**（callstatus 里那字段只有 4 位），
    // 本侧此前写 20。两侧实测同点：14 层可调用、15 层报错。
    auto chain = [](int n) {
      return "local b = setmetatable({}, {__call = function() return \"deep\" end}) "
             "local o = b for i = 1, " +
             std::to_string(n) + " do o = setmetatable({}, {__call = o}) end return o()";
    };
    auto r125c = run(f, chain(14));
    CHECK("V125b __call 链 14 层仍可调用（第 15 次穿透才报错）",
          r125c && is_s(r125c, 0, "deep"));
    CHECK("V125c __call 链 15 层报错（MAX_CCMT 那字段只有 4 位）",
          has_err(run(f, chain(15)), "'__call' chain too long"));
    // V125d: **非尾调用**的链走的是 precall 里那一处检查，与上面 `return o()`
    // 那条（OP_TAILCALL 里的）是两处独立代码。negctl 第一轮就把上限改成 20 没
    // 人响——因为两条探针清一色写成尾调用形状。
    auto chain_nt = [](int n) {
      return "local b = setmetatable({}, {__call = function() return \"deep\" end}) "
             "local o = b for i = 1, " +
             std::to_string(n) +
             " do o = setmetatable({}, {__call = o}) end local r = o() return r";
    };
    auto r125d = run(f, chain_nt(14));
    CHECK("V125d 非尾调用的 __call 链同样 14 层可调用",
          r125d && is_s(r125d, 0, "deep"));
    CHECK("V125e 非尾调用的 __call 链同样 15 层报错",
          has_err(run(f, chain_nt(15)), "'__call' chain too long"));
    // V125f: **缺席实参**的文案。参考只有 luaL_checkany（14 处）与 type/max/min
    // 三处显式 argcheck 会说 "value expected"，其余类型检查对缺席说
    // "<类型> expected, got no value"。本侧此前到处先 err_expected，参数号还会
    // 跟着走偏（`string.find({})` 该报 #1，报成了 #2）。
    CHECK("V125f 缺席实参：got no value，且参数号按参考的检查顺序",
          has_err(run(f, R"lua(
            return string.find("abc")
          )lua"), "bad argument #2 to 'find' (string expected, got no value)") &&
              has_err(run(f, R"lua(
            return string.find({})
          )lua"), "bad argument #1 to 'find' (string expected, got table)") &&
              has_err(run(f, R"lua(
            return string.rep("x")
          )lua"), "bad argument #2 to 'rep' (number expected, got no value)") &&
              has_err(run(f, R"lua(
            return rawlen()
          )lua"), "bad argument #1 to 'rawlen' (table or string expected, got no value)") &&
              has_err(run(f, R"lua(
            return next()
          )lua"), "bad argument #1 to 'next' (table expected, got no value)") &&
              has_err(run(f, R"lua(
            return xpcall(print)
          )lua"), "bad argument #2 to 'xpcall' (function expected, got no value)") &&
              has_err(run(f, R"lua(
            return setmetatable({})
          )lua"), "bad argument #2 to 'setmetatable' (nil or table expected, got no value)") &&
              has_err(run(f, R"lua(
            return coroutine.status()
          )lua"), "bad argument #1 to 'status' (thread expected, got no value)") &&
              has_err(run(f, R"lua(
            return type()
          )lua"), "bad argument #1 to 'type' (value expected)") &&
              has_err(run(f, R"lua(
            return math.max()
          )lua"), "bad argument #1 to 'max' (value expected)"));
    // V125g: 缺席**不许读那个槽**——base+narg 之上是上一个调用的垃圾。这条把
    // "先调一次带串实参的函数、再零参调 rawset" 拼在一起，读垃圾就会报
    // "got string"（实测过），正确文案是 "got no value"。
    CHECK("V125g 缺席实参绝不读 narg 之上的槽（垃圾值会伪装成类型）",
          has_err(run(f, R"lua(
            string.rep("x", 1)
            return rawset()
          )lua"), "bad argument #1 to 'rawset' (table expected, got no value)"));
    // V125h: nil 错误对象的兜底串（luaG_errormsg）。
    CHECK("V125h error() / error(nil) 都得到 <no error object>",
          has_err(run(f, "error()"), "<no error object>") &&
              has_err(run(f, "error(nil)"), "<no error object>") &&
              has_err(run(f, R"lua(
                local ok, m = xpcall(function() error("boom") end,
                                     function() return nil end)
                error(m, 0)
              )lua"), "<no error object>") &&
              !has_err(run(f, "error(false)"), "<no error object>"));
    // V125i: main 里 yield 的那句**没有位置前缀**（参考 luaG_runerror 只在
    // isLua(ci) 时加前缀，而此刻 ci 是 coroutine.yield 这个 C 帧）。
    {
      auto ry = run(f, "return coroutine.yield()");
      CHECK("V125i main 里 yield 的报错不带位置前缀",
            !ry && err(ry) == "attempt to yield from outside a coroutine");
    }
  }

  // ============================================================
  // V126: table 库（M6 第八批）。站点清单在 ADR-0012 §2，差分网是
  // tools/reftable/tablediff.py；这里钉的是"网红了以后要一眼看出是哪条站点"
  // 的那几格，外加两条**本批挖出来的既有偏差**的回归（V126j/V126k）。
  // 注意测试源码写的是**方言惯用法**：追加是 `t[#t] = v`（参考是 `t[#t+1]`），
  // 这正是 M8 转换工具要吃掉的那一格。
  // ============================================================
  {
    // V126a insert：追加落 `#t`（站点 #2/#3），pos 合法区间 `[0, #t]`（#4）
    CHECK("V126a insert 追加到 #t，pos 区间 [0,#t]，越界文案与参数号",
          is_s(run(f, R"lua(
            local t = {'a','b','c'}
            table.insert(t, 'x')
            -- 方言里"末尾"是 t[#t - 1]；参考写的 t[#t] 正是 M8 要改写的那一格
            return t[#t - 1] .. tostring(#t)
          )lua"), 0, "x4") &&
              is_s(run(f, R"lua(
            local t = {'a','b','c'}
            table.insert(t, 0, 'X')
            return t[0] .. t[1]
          )lua"), 0, "Xa") &&
              truthy(run(f, R"lua(
            local t = {'a','b','c'}
            table.insert(t, 3, 'Z')      -- pos == #t 合法（追加到末格之后）
            return t[3] == 'Z' and #t == 4
          )lua"), 0, true) &&
              has_err(run(f, R"lua(
            local t = {'a','b','c'}
            table.insert(t, 4, 'Z')      -- pos == #t+1 越界
          )lua"), "bad argument #2 to 'insert' (position out of bounds)") &&
              has_err(run(f, R"lua(
            local t = {'a','b','c'}
            table.insert(t, -1, 'Z')
          )lua"), "bad argument #2 to 'insert' (position out of bounds)"));
    // V126b remove：默认删 `#t-1`（站点 #7），合法区间 `[0, #t]`（#8）
    CHECK("V126b remove 默认末格、pos 区间 [0,#t]、空表两侧同点",
          is_s(run(f, "local t = {'a','b','c'} return table.remove(t)"), 0, "c") &&
              truthy(run(f, R"lua(
            local t = {'a','b','c'}
            table.remove(t)
            return #t == 2 and t[2] == nil
          )lua"), 0, true) &&
              is_s(run(f, "local t = {'a','b','c'} return table.remove(t, 0)"), 0,
                   "a") &&
              // pos == #t 是"多一格"的合法值：返回 nil，不动表
              is_n(run(f, "local t = {'a','b','c'} return table.remove(t, 3)"), 0) &&
              has_err(run(f, "local t = {'a','b','c'} table.remove(t, 4)"),
                      "bad argument #2 to 'remove' (position out of bounds)") &&
              is_n(run(f, "local t = {} return table.remove(t, 0)"), 0) &&
              has_err(run(f, "local t = {} table.remove(t, 1)"),
                      "bad argument #2 to 'remove' (position out of bounds)"));
    // V126c concat：默认区间 `0..#t-1`（#9），报错文案打**方言下标**（#10）
    CHECK("V126c concat 默认 0..#t-1，文案下标是方言下标",
          is_s(run(f, "return table.concat({'a','b','c'})"), 0, "abc") &&
              is_s(run(f, "return table.concat({'a','b','c'}, '-', 1)"), 0, "b-c") &&
              is_s(run(f, "return table.concat({'a','b','c'}, '-', 1, 1)"), 0, "b") &&
              is_s(run(f, "return '[' .. table.concat({'a','b','c'}, '-', 2, 1) .. ']'"),
                   0, "[]") &&
              has_err(run(f, "return table.concat({'a', {}, 'c'})"),
                      "invalid value (table) at index 1 in table for 'concat'") &&
              // 参考在同样的位置报 "at index 2"（实测 C9）⇒ 站点 #10 的 −1
              // `{'a','b',nil}` 的 #t 是 2（border），默认区间读不到那个洞；
              // 点名 [0,2] 才撞得上 ⇒ 文案里的下标是**方言下标**（同形的参考
              // 用例实测报 "at index 3"）
              has_err(run(f, "return table.concat({'a','b', nil}, ',', 0, 2)"),
                      "invalid value (nil) at index 2 in table for 'concat'"));
    // V126d unpack：默认 `0, #t-1`（#12），空区间 0 个值（#13）
    CHECK("V126d unpack 默认 0..#t-1，i>e 返回 0 个值",
          is_s(run(f, "local a,b,c = table.unpack({'x','y','z'}) return a..b..c"), 0,
               "xyz") &&
              is_i(run(f, "return select('#', table.unpack({'x','y','z'}, 1, 0))"), 0,
                   0) &&
              is_i(run(f, "return select('#', table.unpack({'x','y','z'}, 0, 1))"), 0,
                   2) &&
              is_s(run(f, "return table.unpack({'x','y','z'}, 2)"), 0, "z") &&
              has_err(run(f, "return table.unpack({}, 0, math.maxinteger)"),
                      "too many results to unpack"));
    // V126e pack：元素落 `0..n-1`，而 **n 是计数不平移**（#14）
    CHECK("V126e pack 元素 0..n-1 且 n 是计数",
          truthy(run(f, R"lua(
            local t = table.pack('a', nil, 'c')
            -- t.n 是**计数**（不平移，恒 3）；而 #t 是 border，被中间那个 nil
            -- 压回 1 —— 两侧同值（实测），这正是"n 与 #t 是两回事"
            return t[0] == 'a' and t[1] == nil and t[2] == 'c' and t.n == 3
                   and #t == 1
          )lua"), 0, true) &&
              truthy(run(f, "local t = table.pack() return t.n == 0 and t[0] == nil"),
                     0, true));
    // V126f move：三个位置各 −1（#15），方向判据同形（#17），`__eq` 恰好一次
    CHECK("V126f move 位置平移、重叠方向、返回目标表、__eq 计数",
          is_s(run(f, R"lua(
            local t = {1,2,3,4}
            table.move(t, 0, 2, 1)       -- 同表重叠：走降序分支
            return tostring(t[0]) .. tostring(t[1]) .. tostring(t[2]) ..
                   tostring(t[3])
          )lua"), 0, "1123") &&
              is_s(run(f, R"lua(
            local t = {1,2,3,4}
            table.move(t, 0, 1, 3)       -- 目标在右侧：走升序分支
            return tostring(t[2]) .. tostring(t[3]) .. tostring(t[4])
          )lua"), 0, "312") &&
              truthy(run(f, R"lua(
            local d = {}
            return table.move({'a','b'}, 0, 1, 0, d) == d and d[1] == 'b'
          )lua"), 0, true) &&
              is_s(run(f, R"lua(
            local n = 0
            local src = setmetatable({'a','b','c'}, {__eq = function()
              n = n + 1 return false end})
            table.move(src, 0, 2, 1, setmetatable({}, {__eq = function()
              n = n + 1 return false end}))
            return tostring(n)
          )lua"), 0, "1") &&
              is_s(run(f, R"lua(
            local t = table.move({'a','b','c'}, 0, 2, -2)
            return tostring(t[-2]) .. tostring(t[0])
          )lua"), 0, "ac"));
    // V126g sort：区间 `[0, n-1]`（#18），比较序列逐位（#20），
    //            `n > 1` 门在类型检查**之前**（#19）
    CHECK("V126g sort 排 0..n-1，比较次数逐位对齐参考",
          is_s(run(f, R"lua(
            local t = {3,1,2}
            table.sort(t)
            return tostring(t[0]) .. tostring(t[1]) .. tostring(t[2])
          )lua"), 0, "123") &&
              is_i(run(f, R"lua(
            local n = 0
            table.sort({2,1}, function(a,b) n = n + 1 return a < b end)
            return n
          )lua"), 0, 1) &&
              is_i(run(f, R"lua(
            local n = 0
            table.sort({3,2,1}, function(a,b) n = n + 1 return a < b end)
            return n
          )lua"), 0, 3) &&
              is_i(run(f, R"lua(
            local n = 0
            table.sort({4,3,2,1}, function(a,b) n = n + 1 return a < b end)
            return n
          )lua"), 0, 7) &&
              is_i(run(f, R"lua(
            local n = 0
            table.sort({5,4,3,2,1}, function(a,b) n = n + 1 return a < b end)
            return n
          )lua"), 0, 9) &&
              // 完整比较序列（参考实测：10<5 1<5 4<5 …，值对与坐标系无关）
              is_s(run(f, R"lua(
            local log = {}
            local t = {5,4,3,2,1,6,7,8,9,10}
            table.sort(t, function(a,b)
              log[#log] = a .. '<' .. tostring(b)
              return a < b end)
            return table.concat(log, ' ')
          )lua"), 0,
                   "10<5 1<5 4<5 3<5 2<5 9<5 5<8 5<7 5<6 5<9 5<2 2<1 4<1 2<4 3<2 "
                   "2<3 2<1 4<3 10<6 8<6 10<8 7<8 9<8 8<9 8<7 10<9 7<6") &&
              // 门在类型检查之前：n<=1 时第二参压根不看（实测 F1/F2/F3）
              truthy(run(f, "table.sort({1}, 3); table.sort({}, 3) return true"), 0,
                     true) &&
              has_err(run(f, "table.sort({1,2}, 3)"),
                      "bad argument #2 to 'sort' (function expected, got number)"));
    // V126h sort 的两条 invalid order function（partition 里两处，少一处就是假宽容）
    CHECK("V126h 恒 true 的比较器撞 partition 的自检；恒 false 不撞",
          has_err(run(f, R"lua(
            local t = {}
            for i = 0, 19 do t[#t] = i end
            table.sort(t, function() return true end)
          )lua"), "invalid order function for sorting") &&
              truthy(run(f, R"lua(
            local t = {}
            for i = 0, 9 do t[#t] = i end
            table.sort(t, function() return false end)
            return true
          )lua"), 0, true) &&
              has_err(run(f, R"lua(
            local t = {}
            for i = 0, 29 do t[#t] = i end
            local n = 0
            table.sort(t, function(a, b) n = n + 1 if n % 7 == 0 then
              return false end return a < b end)
          )lua"), "invalid order function for sorting"));
    // V126i create：参数是**容量**（#21，完全不平移），界检查用无符号比较
    CHECK("V126i create 容量不平移、负数即超界、table overflow 无位置前缀",
          truthy(run(f, "local t = table.create(5) return #t == 0 and t[0] == nil"),
                 0, true) &&
              is_i(run(f, "return #table.create(0, 0)"), 0, 0) &&
              has_err(run(f, "return table.create(-1)"),
                      "bad argument #1 to 'create' (out of range)") &&
              has_err(run(f, "return table.create(0, -1)"),
                      "bad argument #2 to 'create' (out of range)") &&
              has_err(run(f, "return table.create(2147483648)"),
                      "bad argument #1 to 'create' (out of range)") &&
              has_err(run(f, "return table.create(0, 2147483647)"), "table overflow") &&
              has_err(run(f, "return table.create(0, 1073741825)"), "table overflow") &&
              // 闸门是 MAXHBITS=30（ltable.c:91），不是更小的数：2^20 个哈希槽
              // 必须**做得动**（把 kMaxHBits 改小到 19/20 的变异只有这格会响）
              is_t(run(f, "return table.create(0, 1048576)"), 0) &&
              has_err(run(f, "return table.create()"),
                      "bad argument #1 to 'create' (number expected, got no value)"));
    {
      // "table overflow" 出自 luaG_runerror，而此刻 ci 是 create 这个 **C 帧**
      // ⇒ 参考**不带位置前缀**（实测 tp4）。本侧 pos_prefix(0) 对 C 帧返回空。
      auto r = run(f, "return table.create(0, 2147483647)");
      CHECK("V126i2 table overflow 不带位置前缀",
            !r && err(r) == "table overflow");
    }
    // V126j checktab **只对非表生效**：只带 __index 的表照样能 insert（#22）
    CHECK("V126j checktab 对表无条件通过，对非表才查元方法",
          truthy(run(f, R"lua(
            local t = setmetatable({}, {__index = function() return 1 end})
            table.insert(t, 'x')
            return t[0] == 'x'
          )lua"), 0, true) &&
              has_err(run(f, "table.insert('s', 1, 'x')"),
                      "bad argument #1 to 'insert' (table expected, got string)") &&
              has_err(run(f, "table.insert(3, 1, 'x')"),
                      "bad argument #1 to 'insert' (table expected, got number)") &&
              // 串有 __index（string 库）⇒ concat 放行，死在第一个非串元素上
              has_err(run(f, "return table.concat('abc', ',')"),
                      "invalid value (nil) at index 0 in table for 'concat'"));
    // V126k `#t` 不是"最大键"而是**搜索算法的输出**：hint 从 asize/2 起步
    CHECK("V126k lenhint：#t 的搜索起点可观察（M1 起就错的那条的回归）",
          is_i(run(f, "return #{1,nil,nil,4,5,6,7,8}"), 0, 8) &&
              is_i(run(f, "return #{1,nil,3}"), 0, 1) &&
              is_i(run(f, "return #{1,nil,nil,nil,5}"), 0, 1) &&
              is_i(run(f, "local t = table.create(9) return #t"), 0, 0) &&
              is_i(run(f, R"lua(
                local t = table.create(9)
                t[4] = 'x'
                return #t
              )lua"), 0, 0) &&
              is_i(run(f, R"lua(
                local t = table.create(9)
                t[4] = 'x'
                t[0] = 'y'
                return #t
              )lua"), 0, 1));
    // V126l **空槽算缺席**：写回一个被置 nil 的数组内槽必须走 __newindex
    // （参考 luaH_fastseti：`checknoTM(mt, TM_NEWINDEX) || !tagisempty(tag)`）
    CHECK("V126l 数组内空槽写回走 __newindex（已删除的哈希键同理）",
          is_s(run(f, R"lua(
            local t = {'a','b','c'}
            local log = ''
            t = setmetatable(t, {__newindex = function(tt, k, v)
              log = log .. tostring(k) .. '=' .. tostring(v) .. ';'
              rawset(tt, k, v) end})
            t[1] = nil
            log = log .. 'erase;'
            t[1] = 'X'
            return log .. t[1]
          )lua"), 0, "erase;1=X;X") &&
              is_s(run(f, R"lua(
            local t = {[9] = 'a'}
            local log = ''
            t = setmetatable(t, {__newindex = function(tt, k, v)
              log = log .. 'ni;' rawset(tt, k, v) end})
            t[9] = nil
            t[9] = 'b'
            return log .. t[9]
          )lua"), 0, "ni;b"));
    // V126m `object length is not an integer`：aux_getn 的 5 个消费者都要能报
    CHECK("V126m __len 返回非整数 ⇒ object length is not an integer",
          has_err(run(f, R"lua(
            local t = setmetatable({}, {__len = function() return 'x' end})
            table.insert(t, 1)
          )lua"), "object length is not an integer") &&
              has_err(run(f, R"lua(
            local t = setmetatable({}, {__len = function() return 2.5 end})
            table.remove(t)
          )lua"), "object length is not an integer") &&
              has_err(run(f, R"lua(
            local t = setmetatable({}, {__len = function() return 'x' end})
            table.concat(t)
          )lua"), "object length is not an integer") &&
              has_err(run(f, R"lua(
            local t = setmetatable({}, {__len = function() return 'x' end})
            table.unpack(t)
          )lua"), "object length is not an integer") &&
              has_err(run(f, R"lua(
            local t = setmetatable({}, {__len = function() return 'x' end})
            table.sort(t)
          )lua"), "object length is not an integer") &&
              // 整值浮点是合法的长度（实测 C18）
              is_s(run(f, R"lua(
            local t = setmetatable({'a','b','c'}, {__len = function()
              return 2.0 end})
            return table.concat(t, ',')
          )lua"), 0, "a,b") &&
              // __len 返回**数字串**也合法：luaL_len 用的是 tointeger，而
              // lvm.h:61 的注释原话是 "including string coercion"（不转的那支
              // 叫 tointegerns）。我第一版按字面理解、错用了 ns 版，只有这两格
              // 会响——'0x10' 那格连十六进制都验（16 ⇒ 读到第 3 格才撞 nil）。
              is_s(run(f, R"lua(
            local t = setmetatable({'a','b','c'}, {__len = function()
              return '2' end})
            return table.concat(t, ',')
          )lua"), 0, "a,b") &&
              has_err(run(f, R"lua(
            local t = setmetatable({'a','b','c'}, {__len = function()
              return '0x10' end})
            return table.concat(t, ',')
          )lua"), "invalid value (nil) at index 3 in table for 'concat'"));
    // V126n insert 的参数个数按 lua_gettop 判：**显式 nil 也计数**（#6）
    CHECK("V126n insert 参数个数含显式 nil；一参/四参报 wrong number",
          has_err(run(f, "table.insert({'a'})"),
                  "wrong number of arguments to 'insert'") &&
              has_err(run(f, "table.insert({'a'}, 1, 2, nil)"),
                      "wrong number of arguments to 'insert'") &&
              truthy(run(f, "local t = {} table.insert(t, nil) return #t == 0"), 0,
                     true));
    // V126o insert 把 __index 的值**物化进表**（geti 走元方法是规格）
    CHECK("V126o insert 的移位会把 __index 的值物化进表",
          is_s(run(f, R"lua(
            local t = {1, nil, 3}
            t = setmetatable(t, {__index = function(_, k)
              return 'Z' .. tostring(k) end})
            table.insert(t, 0, 'X')
            return tostring(t[0]) .. ',' .. tostring(t[1]) .. ',' ..
                   tostring(t[2]) .. ',' .. tostring(t[3])
          )lua"), 0, "X,1,3,Z3"));
    // V126q geti 的**落空路径**：被移区间里的洞要由 __index 补上并**物化进表**。
    // （第八批负对照：table-geti-no-metamethod 当时只被网抓到，单测全漏——因为
    // 原先那格的洞在 #t 之外，移位压根没读到它。#t 停在第一个洞，所以"洞在
    // 区间内"必须靠 lenhint 的形状造出来：{1,nil,nil,4,5,6,7,8} 的 #t 是 8。）
    CHECK("V126q insert 的移位会读 __index 补洞（geti 的落空路径）",
          is_s(run(f, R"lua(
            local t = {1,nil,nil,4,5,6,7,8}
            t = setmetatable(t, {__index = function(_, k)
              return 'Z' .. tostring(k) end})
            table.insert(t, 0, 'X')
            return tostring(t[0]) .. ',' .. tostring(t[1]) .. ',' ..
                   tostring(t[2]) .. ',' .. tostring(t[3]) .. ',' ..
                   tostring(t[4]) .. ',' .. tostring(t[5])
          )lua"), 0, "X,1,Z1,Z2,4,5") &&
              // 参考同形用例（键 +1）实测 "X,1,Z2,Z3,4,5" ⇒ 逐格对得上
              is_i(run(f, "local t = {1,nil,nil,4,5,6,7,8} return #t"), 0, 8));
    // V126r ipairs 也走 vm::geti：洞由 __index 补，返回 nil 才停
    CHECK("V126r ipairs 的洞走 __index（同一个 geti 的第二种调用形状）",
          is_s(run(f, R"lua(
            local t = {1, nil, 3}
            t = setmetatable(t, {__index = function(_, k)
              if k == 1 then return 'Z1' end end})
            local s = ''
            for i, v in ipairs(t) do s = s .. i .. '=' .. tostring(v) .. ';' end
            return s
          )lua"), 0, "0=1;1=Z1;2=3;"));
    // V126s seti 的落空路径：**追加到空表会调 __newindex**，键是方言键 0
    // （第八批负对照：table-seti-raw-only 当时只被网抓到）
    CHECK("V126s insert 追加走 __newindex，键是方言键 0",
          is_s(run(f, R"lua(
            local log = ''
            local t = setmetatable({}, {__newindex = function(tt, k, v)
              log = log .. tostring(k) .. '=' .. tostring(v) .. ';'
              rawset(tt, k, v) end})
            table.insert(t, 'x')
            return log .. tostring(t[0])
          )lua"), 0, "0=x;x") &&
              // 参考同形用例实测 "1=x;x"（键 +1）⇒ 元方法收到的键是**方言键**
              is_s(run(f, R"lua(
            local log = ''
            local t = setmetatable({1}, {__newindex = function(tt, k, v)
              log = log .. tostring(k) .. ';' rawset(tt, k, v) end,
              __len = function() return 1 end})
            table.insert(t, 0, 'y')
            return log .. tostring(t[0]) .. ',' .. tostring(t[1])
          )lua"), 0, "1;y,1"));
    // V126p 表库注册面：八个函数，没有 get/set（5.5.1 的 tab_funcs）
    CHECK("V126p table 库的注册面恰好八项",
          is_s(run(f, R"lua(
            local o = {}
            for k in pairs(table) do o[#o] = k end
            table.sort(o)
            return table.concat(o, ' ')
          )lua"), 0,
               "concat create insert move pack remove sort unpack") &&
              is_n(run(f, "return rawget(table, 'get')"), 0) &&
              is_n(run(f, "return rawget(table, 'set')"), 0));
  }

  // ============================================================
  // V127: 弱表（`__mode`）。第十四张网 weakdiff 是判据网（预言机是参考），
  // 这里钉的是"以后谁改动 GC 也别把它悄悄关掉"的那几格。
  // **这批的来由本身就值得记**：弱表的机器件从 M1 就写完了，gc_tests 的
  // T11-T17 也一直全绿——因为它们直接 set_mode 喂字段，而**没有任何代码写过
  // 那个字段**。Lua 侧的弱表从来没生效过（closure.lua 因此死循环）。
  // ============================================================
  {
    // V127a 弱值：无强引用则条目消失，有强引用则保留
    CHECK("V127a 弱值表：值死则清、值活则留",
          truthy(run(f, R"lua(
            local t = setmetatable({}, {__mode = "v"})
            t[{}] = {}
            collectgarbage("collect")
            local n = 0
            for _ in pairs(t) do n = n + 1 end
            return n == 0
          )lua"), 0, true) &&
              truthy(run(f, R"lua(
            local t = setmetatable({}, {__mode = "v"})
            local keep = {}
            t[{}] = keep
            collectgarbage("collect")
            local n = 0
            for _ in pairs(t) do n = n + 1 end
            return n == 1
          )lua"), 0, true));
    // V127b 弱键（ephemeron）：键死则键值俱往；键被别处强引用则条目留着
    CHECK("V127b 弱键表：键死俱往，键活条目在",
          truthy(run(f, R"lua(
            local t = setmetatable({}, {__mode = "k"})
            t[{}] = {}
            collectgarbage("collect")
            local n = 0
            for _ in pairs(t) do n = n + 1 end
            return n == 0
          )lua"), 0, true) &&
              truthy(run(f, R"lua(
            local t = setmetatable({}, {__mode = "k"})
            local k = {}
            t[k] = {}
            collectgarbage("collect")
            local n = 0
            for _ in pairs(t) do n = n + 1 end
            return n == 1
          )lua"), 0, true));
    // V127c **动态改 `__mode`**：参考每轮 GC 现场重读元表（lgc.c:608 的
    // gfasttm），所以"中途改模式"是可观察面。把模式缓存进字段的第一版
    // 就是死在这一格上。
    CHECK("V127c 中途改 __mode 下一轮就生效（不许缓存）",
          truthy(run(f, R"lua(
            local mt = {__mode = "kv"}
            local t = setmetatable({}, mt)
            t[{}] = {}
            collectgarbage("collect")
            local n1 = 0
            for _ in pairs(t) do n1 = n1 + 1 end
            mt.__mode = "strong"      -- 从这一轮起不再弱
            t[{}] = {}
            collectgarbage("collect")
            local n2 = 0
            for _ in pairs(t) do n2 = n2 + 1 end
            return n1 == 0 and n2 == 1
          )lua"), 0, true) &&
              // 非串的 __mode 一律当"没有"（getmode 的 !ttisstring 那一支）
              truthy(run(f, R"lua(
            local t = setmetatable({}, {__mode = 3})
            local keep = {}
            t[{}] = keep
            collectgarbage("collect")
            local n = 0
            for _ in pairs(t) do n = n + 1 end
            return n == 1
          )lua"), 0, true));
    // V127d **数组部分也要清**：weakdiff 抓到第七处同类判据错误——数组槽的
    // "缺席"必须用 tagisempty（nil 或 empty），弱表清除写的正是 VEMPTY。
    // 六处在 gc.cppm、第七处在 VM 的 GETTABLE 快路径（漏掉它就"收掉了还读得到"）。
    CHECK("V127d 数组部分的弱值条目被清除（VEMPTY 算缺席）",
          truthy(run(f, R"lua(
            local t = setmetatable({}, {__mode = "v"})
            for i = 0, 7 do t[i] = {} end
            collectgarbage("collect")
            local n = 0
            for i = 0, 7 do if t[i] ~= nil then n = n + 1 end end
            return n == 0 and #t == 0
          )lua"), 0, true) &&
              truthy(run(f, R"lua(
            local t = setmetatable({}, {__mode = "kv"})
            local keep = {}
            for i = 0, 5 do t[i] = (i == 2) and keep or {} end
            collectgarbage("collect")
            local n = 0
            for i = 0, 5 do if t[i] ~= nil then n = n + 1 end end
            return n == 1 and t[2] == keep
          )lua"), 0, true));
    // V127e 摘元表 ⇒ 变回强表（同 V127c 的判据来源：现场重读）
    CHECK("V127e setmetatable(t, nil) 之后条目不再被清",
          truthy(run(f, R"lua(
            local t = setmetatable({}, {__mode = "kv"})
            local k1, v1 = {}, {}
            t[k1] = v1
            setmetatable(t, nil)
            t[{}] = {}
            collectgarbage("collect")
            local n = 0
            for _ in pairs(t) do n = n + 1 end
            return n == 2
          )lua"), 0, true));
  }

  // ============================================================
  // V128: tonumber / warn（M6 波 1-A）。差分网是 basediff（87 格，两侧同一份
  // 程序），这里钉的是"以后谁改回合理实现"就会错的那几格：回绕、失败返回
  // 一个 nil、检查顺序、数字算不算串。
  // ============================================================
  {
    // V128a 标准档 = lua_stringtonumber：**整串吃完**才算数
    CHECK("V128a tonumber 标准档：十六进制/幂/两端空白/尾随垃圾",
          is_i(run(f, "return tonumber('10')"), 0, 10) &&
              is_i(run(f, "return tonumber(' 10 ')"), 0, 10) &&
              is_i(run(f, "return tonumber('0x10')"), 0, 16) &&
              is_i(run(f, "return tonumber('0X1a')"), 0, 26) &&
              is_f(run(f, "return tonumber('1e3')"), 0, 1000.0) &&
              is_f(run(f, "return tonumber('.5')"), 0, 0.5) &&
              is_f(run(f, "return tonumber('1.')"), 0, 1.0) &&
              // 上溢落到 +inf（用 math.huge 比，省得在 C++ 侧造无穷常量）
              truthy(run(f, "return tonumber('1e400') == math.huge"), 0, true) &&
              is_n(run(f, "return tonumber('1e')"), 0) &&
              is_n(run(f, "return tonumber('0x')"), 0) &&
              // "nan"/"inf" 在 5.4 之后**不再**是数字字面量（实测）
              is_n(run(f, "return tonumber('nan')"), 0) &&
              is_n(run(f, "return tonumber('inf')"), 0) &&
              // 尾随垃圾 / 内嵌 NUL 都不算"吃完"（实测 "3\0" 不是数字）
              is_n(run(f, "return tonumber('3x')"), 0) &&
              is_n(run(f, "return tonumber('3' .. '\\0')"), 0) &&
              is_i(run(f, "return tonumber('9223372036854775807')"), 0,
                   INT64_MAX) &&
              // 超出整数范围 ⇒ 落到浮点档（不是报错，也不是回绕）
              is_f(run(f, "return tonumber('9223372036854775808')"), 0,
                   9223372036854775808.0));
    // V128b 失败返回 **nil 且只有一个值**（luaL_pushfail），不是返回 0 个值
    CHECK("V128b tonumber 失败返回一个 nil；已是数字原样返回",
          is_i(run(f, "return select('#', tonumber(nil))"), 0, 1) &&
              is_i(run(f, "return select('#', tonumber('x'))"), 0, 1) &&
              is_i(run(f, "return select('#', tonumber(3))"), 0, 1) &&
              is_i(run(f, "return tonumber(12)"), 0, 12) &&
              is_f(run(f, "return tonumber(1.5)"), 0, 1.5) &&
              is_n(run(f, "return tonumber(true)"), 0) &&
              has_err(run(f, "return tonumber()"),
                      "bad argument #1 to 'tonumber' (value expected)"));
    // V128c 带 base 档 = b_str2int：**回绕不报错**、空格只在两端、显式 base 不认 0x
    CHECK("V128c tonumber 带 base：回绕、两端空格、不认 0x 前缀",
          is_i(run(f, "return tonumber('1010', 2)"), 0, 10) &&
              is_i(run(f, "return tonumber('zz', 36)"), 0, 1295) &&
              is_i(run(f, "return tonumber('Z', 36)"), 0, 35) &&
              is_i(run(f, "return tonumber(' 10 ', 2)"), 0, 2) &&
              is_n(run(f, "return tonumber(' - 10 ', 10)"), 0) &&
              is_n(run(f, "return tonumber('1_0', 2)"), 0) &&
              is_n(run(f, "return tonumber('0x10', 16)"), 0) &&  // 显式 base 不认
              is_i(run(f, "return tonumber('-10', 16)"), 0, -16) &&
              is_i(run(f, "return tonumber('8000000000000000', 16)"), 0, INT64_MIN) &&
              is_i(run(f, "return tonumber('99999999999999999999', 10)"), 0,
                   7766279631452241919LL) &&
              is_i(run(f, "return tonumber('-9223372036854775809', 10)"), 0,
                   INT64_MAX) &&
              // 第二参是 nil ⇒ 走标准档（实测）
              is_i(run(f, "return tonumber('10', nil)"), 0, 10) &&
              is_i(run(f, "return tonumber('10', 2.0)"), 0, 2) &&
              is_i(run(f, "return tonumber('10', '2')"), 0, 2));
    // V128d 检查顺序：checkinteger(2) → checktype(1,STRING) → 范围检查。
    // **数字不当串用**（这里是 checktype 不是 checkstring），三条文案互不相同。
    CHECK("V128d tonumber 的检查顺序与三条文案",
          has_err(run(f, "return tonumber('10', 'x')"),
                  "bad argument #2 to 'tonumber' (number expected, got string)") &&
              has_err(run(f, "return tonumber(1, 2)"),
                      "bad argument #1 to 'tonumber' (string expected, got number)") &&
              has_err(run(f, "return tonumber({}, 2)"),
                      "bad argument #1 to 'tonumber' (string expected, got table)") &&
              has_err(run(f, "return tonumber('10', 1)"),
                      "bad argument #2 to 'tonumber' (base out of range)") &&
              has_err(run(f, "return tonumber('10', 37)"),
                      "bad argument #2 to 'tonumber' (base out of range)") &&
              // **两个实参都坏时谁先报错**：波 1-A 负对照实测，变异
              // tonumber-base-check-order（把范围检查提到 checktype 之前）
              // 首跑双探针全漏——因为原先这些格子里 base 都合法、或第一参都是串，
              // 两种顺序给出同一条消息。要 tonumber(1, 37) 这种"两个都坏"才分得出。
              has_err(run(f, "return tonumber(1, 37)"),
                      "bad argument #1 to 'tonumber' (string expected, got number)") &&
              has_err(run(f, "return tonumber({}, 1)"),
                      "bad argument #1 to 'tonumber' (string expected, got table)") &&
              has_err(run(f, "return tonumber(nil, 0)"),
                      "bad argument #1 to 'tonumber' (string expected, got nil)"));
    // V128e warn：**先查完全部实参再合成**（参考注释写着理由：中途报错会留下
    // 半条警告）。用 luaL_checklstring ⇒ **数字可以**，nil/布尔/表报错。
    // 返回值是 0 个；输出走宿主 sink（参考的 refrun 不装 sink ⇒ 两侧都静默）。
    CHECK("V128e warn 全量检查实参、数字可、返回 0 个值",
          is_i(run(f, "return select('#', warn('a'))"), 0, 0) &&
              truthy(run(f, "warn(1); warn('a', 2); warn('@on'); warn('@store') return true"),
                     0, true) &&
              has_err(run(f, "warn()"),
                      "bad argument #1 to 'warn' (string expected, got no value)") &&
              has_err(run(f, "warn(nil)"),
                      "bad argument #1 to 'warn' (string expected, got nil)") &&
              has_err(run(f, "warn(true)"),
                      "bad argument #1 to 'warn' (string expected, got boolean)") &&
              has_err(run(f, "warn('a', {})"),
                      "bad argument #2 to 'warn' (string expected, got table)") &&
              // 第 3 参坏时**不能**先把前两个发出去（半条警告）
              has_err(run(f, "warn('a', 'b', {})"),
                      "bad argument #3 to 'warn' (string expected, got table)"));
  }

  // ============================================================
  // V129: require / package（M6 波 1-B）。差分网是 basediff（247 格，预言机是参考），
  // 这里钉的是"以后谁把它改回合理实现"就会错的那几格：C 串截断、前缀簿记、
  // 数字算错误消息、Croot 返回 0 个值、loader 自己写 loaded、实参检查顺序。
  // **下面每个期望串都取自参考实测**（/tmp/opencode/v129probe.lua 的 v129_ref.out），
  // 不是推理出来的。
  // ============================================================
  {
    // V129a 缓存命中只有 1 个返回值；preload 命中返回 (值, ":preload:")
    CHECK("V129a require 的返回值个数（缓存 1 个、preload 2 个）",
          is_i(run(f, "return select('#', require('string'))"), 0, 1) &&
              is_s(run(f, R"lua(
                package.preload.v129a = function(n, d) return 'V:' .. n .. '/' .. tostring(d) end
                local a, b = require('v129a')
                return a .. '|' .. b
              )lua"), 0, "V:v129a/:preload:|:preload:") &&
              // 第二次走缓存 ⇒ 第二个返回值没了（参考：ll_require 提前 return 1）
              is_i(run(f, R"lua(
                package.preload.v129a2 = function() return 'X' end
                require('v129a2')
                return select('#', require('v129a2'))
              )lua"), 0, 1));
    // V129b findloader 的**前缀簿记**：进循环前先加一条 "\n\t"，每条消息后再加一条，
    // 循环结束时 luaL_buffsub(&msg, 2) 撤掉最后一条。searchers 是空表时消息就是
    // 光秃秃一句（多一条前缀 = 尾部多一个空行；少撤一条 = 开头多一个空行）。
    CHECK("V129b not found 的前缀簿记",
          is_s(run(f, R"lua(
            local old = package.searchers
            package.searchers = {}
            local ok, e = pcall(require, 'v129b')
            package.searchers = old
            return e
          )lua"), 0, "module 'v129b' not found:") &&
              is_s(run(f, R"lua(
            local old = package.searchers
            package.searchers = {function() return 'M1' end, function() return 'M2' end}
            local ok, e = pcall(require, 'v129b')
            package.searchers = old
            return e
          )lua"), 0, "module 'v129b' not found:\n\tM1\n\tM2"));
    // V129c searcher 返回**数字**也算错误消息（lua_isstring = ttisstring || cvt2str，
    // lapi.c:314）；返回表则两个返回值都不算，直接丢弃（连消息都没有）。
    CHECK("V129c searcher 返回数字算消息、返回表不算",
          is_s(run(f, R"lua(
            local old = package.searchers
            package.searchers = {function() return 42 end}
            local ok, e = pcall(require, 'v129c')
            package.searchers = old
            return e
          )lua"), 0, "module 'v129c' not found:\n\t42") &&
              is_s(run(f, R"lua(
            local old = package.searchers
            package.searchers = {function() return {}, 'x' end}
            local ok, e = pcall(require, 'v129c')
            package.searchers = old
            return e
          )lua"), 0, "module 'v129c' not found:"));
    // V129d searcher_Croot：名字里没有 '.' 时**返回 0 个值**（参考注释 "is root"）。
    // 只有从 Lua 侧直接调 searcher 才看得到——findloader 会把它当"没找到"跳过。
    CHECK("V129d searcher_Croot 无点号时返回 0 个值",
          is_i(run(f, R"lua(
            local n, croot = 0, nil
            for _, s in ipairs(package.searchers) do
              n = n + 1
              if n == 4 then croot = s end
            end
            return select('#', croot('nodot'))
          )lua"), 0, 0) &&
              is_s(run(f, R"lua(
            local n, croot = 0, nil
            for _, s in ipairs(package.searchers) do
              n = n + 1
              if n == 4 then croot = s end
            end
            local ok, m = pcall(croot, 'a.b')
            return tostring(ok) .. '|' .. type(m) .. '|' .. m:sub(0, 7)
          )lua"), 0, "true|string|no file "));
    // V129e loader 返回 nil 但**自己写了 loaded** ⇒ require 交回的是写进去的值
    // （参考是 `if (lua_getfield(L, 2, name) == LUA_TNIL)`，**读回来的那个值**才是
    // 结果）。返回 false 也算"非 nil" ⇒ 原样存进 loaded，不被 true 顶掉。
    CHECK("V129e loader 返回 nil 时交回 loaded 里的值，否则存 true",
          is_s(run(f, R"lua(
            package.preload.v129e = function() package.loaded.v129e = 'SET' end
            local a, b = require('v129e')
            return tostring(a) .. '|' .. tostring(b)
          )lua"), 0, "SET|:preload:") &&
              is_s(run(f, R"lua(
            package.preload.v129e2 = function() end
            return tostring(require('v129e2')) .. '|' .. tostring(package.loaded.v129e2)
          )lua"), 0, "true|true") &&
              is_s(run(f, R"lua(
            package.preload.v129e3 = function() return false end
            local a = require('v129e3')
            return tostring(a) .. '|' .. tostring(package.loaded.v129e3)
          )lua"), 0, "false|false"));
    // V129f 闸门文案。注意 **path = 5 不报错**：参考用 lua_tostring（数字强转），
    // 只有非串非数才报 "'package.path' must be a string"。
    CHECK("V129f package.path / searchers 的类型闸门文案",
          is_s(run(f, R"lua(
            local old = package.path
            package.path = {}
            local ok, e = pcall(require, 'v129f')
            package.path = old
            return e
          )lua"), 0, "'package.path' must be a string") &&
              is_s(run(f, R"lua(
            local old = package.searchers
            package.searchers = false
            local ok, e = pcall(require, 'v129f')
            package.searchers = old
            return e
          )lua"), 0, "'package.searchers' must be a table") &&
              truthy(run(f, R"lua(
            local old = package.path
            package.path = 5
            local ok, e = pcall(require, 'v129f')
            package.path = old
            -- 数字**可以**当 path（lua_tostring 强转）⇒ 不报错，只是把 "5" 当模板
            return e:find("\n\tno file '5'\n", 1, true) ~= nil
          )lua"), 0, true) &&
              is_s(run(f, "return package.config:gsub('\\n', '|')"), 0, "/|;|?|!|-|"));
    // V129g searchpath 的切分与替换。**搜索时**结尾的 ';' 不产生条目
    // （getnextfilename 的语义），而**错误消息**是对整条替换后的路径做 addgsub ⇒
    // 空条目照样出现在消息里。这两件事必须分开做，第一版我按"逐条目拼消息"写，
    // g1 那格就错了。
    CHECK("V129g searchpath 的切分规则与 sep/rep 替换",
          is_s(run(f, "local a, e = package.searchpath('x', 'a.;') return e"), 0,
               "no file 'a.'\n\tno file ''") &&
              is_s(run(f, "local a, e = package.searchpath('x', '') return e"), 0,
                   "no file ''") &&
              is_s(run(f, "local a, e = package.searchpath('a-b', '?;?', '-', '/') return e"),
                   0, "no file 'a/b'\n\tno file 'a/b'") &&
              // 默认 sep="." rep="/"：名字里的点换成目录分隔符
              is_s(run(f, "local a, e = package.searchpath('a.b', '?') return e"), 0,
                   "no file 'a/b'") &&
              // 名字里没有 sep ⇒ 不替换（这里 sep='-'，名字是 'a.b'）
              is_s(run(f, "local a, e = package.searchpath('a.b', '?', '-') return e"), 0,
                   "no file 'a.b'") &&
              is_i(run(f, "return select('#', package.searchpath('x', ''))"), 0, 2) &&
              is_s(run(f, "return tostring(package.searchpath('x', ''))"), 0, "nil"));
    // V129h **实参检查顺序 4 → 3 → 2 → 1**：参考把四个取值写在一次调用里，
    // C++ 不规定求值顺序，参考那套构建实测从右往左（`searchpath()` 报 #2 而不是
    // #1）。"抄观测行为而不是抄合理行为"的一格——合理实现会先查 #1。
    // 顺带钉住函数名的两种来源：直接调用报 'searchpath'（字节码回溯 GETFIELD），
    // 经 pcall 报 'package.searchpath'（回溯到 C 帧 ⇒ 改搜 loaded 拼点号名）。
    CHECK("V129h searchpath 的实参检查顺序（参考实测从右往左）",
          is_s(run(f, "local ok, e = pcall(package.searchpath) return e"), 0,
               "bad argument #2 to 'package.searchpath' (string expected, got no value)") &&
              is_s(run(f, "local ok, e = pcall(package.searchpath, 'a', 'b', {}, {}) return e"),
                   0,
                   "bad argument #4 to 'package.searchpath' (string expected, got table)") &&
              is_s(run(f, "local ok, e = pcall(package.searchpath, 'a', 'b', 1, {}) return e"),
                   0,
                   "bad argument #4 to 'package.searchpath' (string expected, got table)") &&
              is_s(run(f, "local ok, e = pcall(package.searchpath, {}, 1) return e"), 0,
                   "bad argument #1 to 'package.searchpath' (string expected, got table)") &&
              is_s(run(f, "local ok, e = pcall(package.searchpath, 1, {}) return e"), 0,
                   "bad argument #2 to 'package.searchpath' (string expected, got table)"));
    // V129i **loadlib 通篇是 C 串语义**：require("a\0b") 查的是 loaded["a"]
    // （参考 lua_getfield → luaS_new(k) → strlen），报错文案里的名字同样截断。
    CHECK("V129i require 的名字在第一个 NUL 处截断",
          is_s(run(f, R"lua(
            package.loaded['a'] = 'HIT-A'
            return require('a' .. string.char(0) .. 'b')
          )lua"), 0, "HIT-A") &&
              // 报错文案里的名字同样截断（参考用 lua_pushfstring 的 %s）
              is_s(run(f, R"lua(
            local ok, e = pcall(require, 'z' .. string.char(0) .. 'q')
            return e:sub(0, 20)   -- Dialect：string.sub 是 0-based ⇒ 取 21 个字符
          )lua"), 0, "module 'z' not found:"));
    // V129j package.loadlib 是登记过的 HOST 口子：形状照参考（三个返回值，第三个
    // 是 "open"），只有消息是自家的。实参检查是**语句**顺序（1 再 2），与
    // searchpath 的实参顺序不同——参考那边一个是两条语句、一个是一次调用。
    CHECK("V129j loadlib 保持参考的返回形状（HOST 口子）",
          is_s(run(f, R"lua(
            local a, b, c = package.loadlib('x.so', 'y')
            return tostring(a) .. '|' .. c
          )lua"), 0, "nil|open") &&
              is_i(run(f, "return select('#', package.loadlib('x.so', 'y'))"), 0, 3) &&
              is_s(run(f, "local ok, e = pcall(package.loadlib) return e"), 0,
                   "bad argument #1 to 'package.loadlib' (string expected, got no value)") &&
              is_s(run(f, "local ok, e = pcall(package.loadlib, 1) return e"), 0,
                   "bad argument #2 to 'package.loadlib' (string expected, got no value)"));
    // V129k 循环 require：5.5 **没有** 5.1 那套 "loading in progress" 检测，
    // 是无限递归到 C 栈溢出；报错的 loader 不留半个缓存。
    CHECK("V129k 循环 require 报 C stack overflow（不是死锁也不是半个缓存）",
          is_s(run(f, R"lua(
            package.preload.v129k1 = function() return require('v129k2') end
            package.preload.v129k2 = function() return require('v129k1') end
            local ok, e = pcall(require, 'v129k1')
            return tostring(ok) .. '|' .. e
          )lua"), 0, "false|C stack overflow") &&
              is_s(run(f, R"lua(
            package.preload.v129k3 = function() error('boom') end
            pcall(require, 'v129k3')
            return tostring(package.loaded.v129k3)
          )lua"), 0, "nil"));
    // V129m `loaded[x] = false` **等于没加载**（参考用 lua_toboolean 判缓存）。
    // 波 1-B 负对照实测：变异 require-cache-ignores-false 首跑**只有网响、单测全漏**，
    // 因为原先没有一格把 false 当缓存值写过——"值比对型断言对边界值天生失明"，
    // 与 §4.2（值比对对 use-after-free 失明）同形，只是这里失明的对象是布尔域。
    CHECK("V129m loaded[x] = false 等于没加载；数字算缓存值；nil 等于没加载",
          is_s(run(f, R"lua(
            package.preload.v129m = function() return 'FRESH' end
            package.loaded.v129m = false
            local a = require('v129m')
            return tostring(a) .. '|' .. tostring(package.loaded.v129m)
          )lua"), 0, "FRESH|FRESH") &&
              is_s(run(f, R"lua(
            package.loaded.v129m2 = 42
            local a, b = require('v129m2')
            return tostring(a) .. '|' .. tostring(b)
          )lua"), 0, "42|nil") &&
              is_s(run(f, R"lua(
            package.loaded.v129m3 = nil
            local ok, e = pcall(require, 'v129m3')
            return tostring(e):sub(0, 20)   -- Dialect：0-based，取前 21 个字符
          )lua"), 0, "module 'v129m3' not f"));
    // V129l require 的实参检查（checklstring ⇒ 数字转成模块名 '1'）
    CHECK("V129l require 的实参检查与数字强转",
          is_s(run(f, "local ok, e = pcall(require) return e"), 0,
               "bad argument #1 to 'require' (string expected, got no value)") &&
              is_s(run(f, "local ok, e = pcall(require, nil) return e"), 0,
               "bad argument #1 to 'require' (string expected, got nil)") &&
              is_s(run(f, "local ok, e = pcall(require, true) return e"), 0,
               "bad argument #1 to 'require' (string expected, got boolean)") &&
              is_s(run(f, "local ok, e = pcall(require, 1) return e:sub(0, 20)"), 0,
               "module '1' not found:") &&
              is_i(run(f, "return select('#', require('string', 1, 2))"), 0, 1));
  }
  // **期望串用字符码拼**：%q 的结果里全是反斜杠，而 C++ 字面量里"反斜杠 001"是
  // 八进制转义、"反斜杠 n"是换行 —— 手写四遍反斜杠必错（本批实测错了三轮）。
  const std::string kBS(1, static_cast<char>(92));
  const std::string kDQ(1, static_cast<char>(34));
  const std::string kNL(1, static_cast<char>(10));
  const std::string kQ_d3 = kDQ + "a" + kBS + "0012b" + kDQ;   // "a\0012b"
  const std::string kQ_d2 = kDQ + "a" + kBS + "1b" + kDQ;      // "a\1b"
  const std::string kQ_d1 = kDQ + kBS + kDQ + kBS + kBS + kBS + kNL + kDQ;
  // ============================================================
  // V130: string.format（M6 波 4，lstrlib.c 的 STRING FORMAT 段）。差分网是
  // basediff（336 格），这里钉的是"以后谁把它改回合理实现"就会错的那几格。
  // **每个期望串都取自参考实测**（/tmp/opencode/v130probe.lua 的 v130_ref.out）。
  // ============================================================
  {
    // V130a **`%a`/`%A` 在参考就是 libc**：luaconf.h:600 的 `#if
    // !defined(LUA_USE_C89)` 把 lua_number2strx 定义成 l_sprintf("%a")，而
    // lstrlib.c:1013 那套手写十六进制（num2straux/adddigit/L_NBFD）**只在 C89 档
    // 编译进去**——我们的参考不是 C89。照那段抄就会丢掉 flags/宽度/精度（手写版
    // 一律不生效），inf/NaN 也会从 "inf"/"-nan" 变成 "%.15g" 的出码。
    // **这是"参考自己的实现"不等于"参考实际跑的实现"的一格**，值得单独记。
    CHECK("V130a %a/%A 交给 libc：flags/宽度/精度全生效，inf/NaN 是 glibc 的形状",
          is_s(run(f, "return string.format('[%a][%A]', 1, 1)"), 0,
               "[0x1p+0][0X1P+0]") &&
              is_s(run(f, "return string.format('[%+a][% a][%#a]', 1, 1, 1)"), 0,
                   "[+0x1p+0][ 0x1p+0][0x1.p+0]") &&
              is_s(run(f, "return string.format('[%15a][%-15a][%.3a]', 1, 1, 1/3)"), 0,
                   "[         0x1p+0][0x1p+0         ][0x1.555p-2]") &&
              is_s(run(f, "return string.format('[%a][%a][%a]', 1/0, -1/0, 0/0)"), 0,
                   "[inf][-inf][-nan]") &&  // 那个负号是 glibc 的，不是笔误
              is_s(run(f, "return string.format('[%a]', -0.0)"), 0, "[-0x0p+0]") &&
              is_s(run(f, "return string.format('[%a]', 2^100)"), 0, "[0x1p+100]"));
    // V130b **缓冲必须跟着结果长**（luaL_Buffer 的语义）。`%.99f` 配 1e308 要
    // 409 字节（309 位整数部分 + '.' + 99），**超过 MAX_ITEMF=418 的余量但超过
    // MAX_ITEM=120**；而 snprintf 的**返回值**是"本来要写多少"，被 n 截断时它更大
    // ⇒ 按返回值收拢时既不能夹在 room 上（会把 409 砍成 184），也不能读未写的字节。
    CHECK("V130b %.99f 的大数给 409 字节（缓冲随返回值长，不夹在 MAX_ITEM）",
          is_i(run(f, "return #string.format('%.99f', 1e308)"), 0, 409) &&
              is_s(run(f, "return string.format('%.99f', 1e308):sub(0, 20)"), 0,
                   "100000000000000001097") &&  // Dialect：sub 是 0-based，取 21 字符
              is_i(run(f, "return #string.format('%.99e', 0.1)"), 0, 105));
    // V130c `%s` 的**两道逃生门**（都为了"整条原样、不经过 sprintf"）：
    // ① 无修饰符 ⇒ luaL_addvalue，**内嵌 NUL 也算内容**（实测长度 3）；
    // ② 有修饰符但无精度且长度 ≥100 ⇒ 同样原样（否则被截到 MAX_ITEM=120）。
    // 少 ① ⇒ `string.format("%s", "a\0b")` 变 1；少 ② ⇒ 5000 字的串变 120。
    CHECK("V130c %s 的两道逃生门与'含 NUL 就不许带修饰符'",
          is_i(run(f, "return #string.format('%s', string.rep('x', 5000))"), 0, 5000) &&
              is_i(run(f, "return #string.format('%s', 'a' .. string.char(0) .. 'b')"), 0, 3) &&
              is_i(run(f, "return #string.format('%99s', string.rep('z', 120))"), 0, 120) &&
              is_i(run(f, "return #string.format('%.99s', string.rep('y', 5000))"), 0, 99) &&
              // **测整条相等，不是测长度**：串长 5000 远超缓冲，摘掉这道门之后
              // snprintf 只写满缓冲、返回值却是 5000 ⇒ 长度照样对，尾巴是补出来的 0。
              // 波 4 负对照实测：只测 # 时 format-s-long-hatch 是盲区。
              is_s(run(f, "return tostring(string.format('%99s', string.rep('q', 5000)) =="
                          " string.rep('q', 5000))"), 0, "true") &&
              !run(f, "return string.format('%10s', 'a' .. string.char(0) .. 'b')") &&
              is_s(run(f, "local ok, e = pcall(string.format, '%10s', 'a' .. string.char(0) .. 'b')\n"
                          "return e"), 0,
                   "bad argument #2 to 'string.format' (string contains zeros)"));
    // V130d `%q` 的四条角落：mininteger 走**十六进制**（十进制那个形状会被读成
    // 一元负号 + 无符号字面量）；inf/-inf/NaN 写成 **Lua 能读回去的常量**；
    // 控制字符在**下一个字符是数字时**必须写满三位（否则 "\1" 与 "\12" 读歧义）；
    // 带任何修饰符直接报错（参考判据是 form[2] != '\0'）。
    // —— 下面把 %q 拆成 5 条独立 CHECK：**期望串里的反斜杠是踩坑重灾区**
    // （C++ 字面量里"反斜杠 001"是八进制转义、"反斜杠 n"是换行），
    // 拆成独立 CHECK 才知道是哪一条红。
    CHECK("V130d1 %q 的 mininteger 走十六进制",
          is_s(run(f, "return string.format('%q', math.mininteger)"), 0,
               "0x8000000000000000") &&
              is_s(run(f, "return string.format('%q', math.maxinteger)"), 0,
                   "9223372036854775807"));
    CHECK("V130d2 %q 的 inf/-inf/NaN 写成 Lua 读得回的常量",
          is_s(run(f, "return string.format('%q %q %q', 1/0, -1/0, 0/0)"), 0,
               "1e9999 -1e9999 (0/0)") &&
              is_s(run(f, "return string.format('%q', -0.0)"), 0, "-0x0p+0"));
    CHECK("V130d3 %q 的三位转义（下一个字符是数字才补零）",
          is_s(run(f, "return string.format('%q', 'a' .. string.char(1) .. '2b')"), 0,
               kQ_d3) &&
              is_s(run(f, "return string.format('%q', 'a' .. string.char(1) .. 'b')"), 0,
                   kQ_d2));
    CHECK("V130d4 %q 对引号/反斜杠走'反斜杠 + 原字符'（换行也是原字符）",
          is_s(run(f, "return string.format('%q', string.char(34, 92, 10))"), 0,
               kQ_d1));
    CHECK("V130d5 %q 的 nil/bool 与修饰符闸门",
          is_s(run(f, "return string.format('[%q %q %q]', nil, true, false)"), 0,
               "[nil true false]") &&
              is_s(run(f, "local ok, e = pcall(string.format, '%5q', 1) return e"), 0,
                   "specifier '%q' cannot have modifiers") &&
              is_s(run(f, "local ok, e = pcall(string.format, '%q', {}) return e"), 0,
                   "bad argument #2 to 'string.format' (value has no literal form)") &&
              // 换成"在 Lua 函数里直接调"的形状：名字从字节码的 GETFIELD 推出
              // ⇒ 只有短名 'format'；level-1 是 Lua 帧 ⇒ **有**位置前缀。
              // **不写死 chunk 名**（驱动是 vm、单测夹具是 vmtest）。
              has_err(run(f, "return string.format('%q', {})"),
                      "bad argument #2 to 'format' (value has no literal form)") &&
              truthy(run(f, "local ok, e = pcall(function() return string.format('%q', {}) end)\n"
                            "return e:match('^.-:%-?%d+: bad argument') ~= nil"), 0, true));
    // V130e **宽度与精度各只吃两位**（get2digits），而 getformat 的 strspn 吃任意
    // 多位 ⇒ `%1000d` 不是"宽度 1000"，而是"规格没走到头"⇒ 整条作废。
    // 另一半：**'0' 是合法 flag**，所以 `%099d` 合法（宽度 99 + '0' flag ⇒ 补零到
    // 99 字符），而 `%s` 的合法 flag 只有 '-' ⇒ 同一个 `%099s` 就作废。
    CHECK("V130e 宽度/精度各只吃两位；'0' 是 flag 不是宽度前导",
          is_s(run(f, "local ok, e = pcall(string.format, '%1000d', 1) return e"), 0,
               "invalid conversion specification: '%1000d'") &&
              is_s(run(f, "local ok, e = pcall(string.format, '%250s', 'x') return e"), 0,
               "invalid conversion specification: '%250s'") &&
              is_i(run(f, "return #string.format('%099d', 1)"), 0, 99) &&
              is_s(run(f, "local ok, e = pcall(string.format, '%099s', 'x') return e"), 0,
               "invalid conversion specification: '%099s'") &&
              // **`%099s` 分不出这条规则**：摘掉之后 get2digits 吃掉 "09"、停在 '9' 上，
              // 照样报 invalid（两种实现同形）。要**两位**的 `%09s` 才分得开——
              // 摘掉规则后停在 's' 上 ⇒ 放行。波 4 负对照实测补的两格。
              is_s(run(f, "local ok, e = pcall(string.format, '%09s', 'x') return e"), 0,
               "invalid conversion specification: '%09s'") &&
              is_s(run(f, "local ok, e = pcall(string.format, '%05c', 65) return e"), 0,
               "invalid conversion specification: '%05c'"));
    // V130f 六条报错文案（全部逐字节钉住：它们是官方语料会拼进消息的东西）
    CHECK("V130f 报错文案：no value / 类型 / 非法转换 / 过长 / 各族 flag 集",
          is_s(run(f, "local ok, e = pcall(string.format, '%d %d', 1) return e"), 0,
               "bad argument #3 to 'string.format' (no value)") &&
              is_s(run(f, "local ok, e = pcall(string.format, '%d') return e"), 0,
               "bad argument #2 to 'string.format' (no value)") &&
              is_s(run(f, "local ok, e = pcall(string.format, '%d', 42.9) return e"), 0,
               "bad argument #2 to 'string.format' (number has no integer representation)") &&
              is_s(run(f, "local ok, e = pcall(string.format, '%f', {}) return e"), 0,
               "bad argument #2 to 'string.format' (number expected, got table)") &&
              is_s(run(f, "local ok, e = pcall(string.format, '%z', 1) return e"), 0,
                   "invalid conversion '%z' to 'format'") &&
              is_s(run(f, "local ok, e = pcall(string.format, '%' .. string.rep('9', 40) .. 'd', 1) return e"),
                   0, "invalid format (too long)") &&
              // %.5c：'c' 的 precision 参数是 0 ⇒ 带精度就作废
              is_s(run(f, "local ok, e = pcall(string.format, '%.5c', 65) return e"), 0,
                   "invalid conversion specification: '%.5c'") &&
              is_s(run(f, "local ok, e = pcall(string.format, '%+5s', 'x') return e"), 0,
                   "invalid conversion specification: '%+5s'") &&
              is_s(run(f, "local ok, e = pcall(string.format, '%+5u', 5) return e"), 0,
                   "invalid conversion specification: '%+5u'") &&
              is_s(run(f, "local ok, e = pcall(string.format, '%+5x', 5) return e"), 0,
                   "invalid conversion specification: '%+5x'") &&
              is_s(run(f, "local ok, e = pcall(string.format) return e"), 0,
                   "bad argument #1 to 'string.format' (string expected, got no value)"));
    // V130g `%p`：lua_topointer 给不了指针的三类值走 "(null)"，且参考是把转换
    // 字符**换成 's'** 再 sprintf ⇒ 宽度/左对齐作用在字符串上（不是作用在指针上）。
    // **指针本身不进判据**（地址非确定性，C 档）。
    CHECK("V130g %p 的 (null) 分支与'修饰符作用在字符串上'",
          is_s(run(f, "return string.format('[%p][%p][%p]', nil, 1, true)"), 0,
               "[(null)][(null)][(null)]") &&
              is_s(run(f, "return string.format('[%10p][%-10p]', nil, nil)"), 0,
                   "[    (null)][(null)    ]"));
    // V130h `%s` 走 luaL_tolstring：**调 __tostring**，数字用本侧那条最短可回读
    // 出码路（M2c 钉过的 num::float_tostr，**不许**换成 libc 的 %.17g）；
    // __tostring 返回数字合法（lua_isstring 含 cvt2str），返回表才报错。
    CHECK("V130h %s 走 luaL_tolstring（调 __tostring，数字用本侧出码路）",
          is_s(run(f, "return string.format('[%s][%s][%s][%s]', 42, 3.5, nil, true)"), 0,
               "[42][3.5][nil][true]") &&
              is_s(run(f, "return string.format('%s', setmetatable({}, {__tostring = function() return 'MT' end}))"), 0,
                   "MT") &&
              is_s(run(f, "return string.format('[%s]', setmetatable({}, {__tostring = function() return 7 end}))"), 0,
                   "[7]") &&
              is_s(run(f, "local ok, e = pcall(string.format, '%s', setmetatable({}, {__tostring = function() return {} end})) return e"), 0,
                   "'__tostring' must return a string") &&
              is_s(run(f, "return string.format('[%s]', 1/3)"), 0,
                   "[0.33333333333333331]"));
    // V130i 常规形状（各族 flag 集、宽度、精度、%%、串强转、返回值个数）
    CHECK("V130i 整数族/字符族/字面量的常规形状",
          is_s(run(f, "return string.format('[%d][%i][%u][%o][%x][%X]', 42, 42, 42, 8, 255, 255)"), 0,
               "[42][42][42][10][ff][FF]") &&
              is_s(run(f, "return string.format('[%d][%u][%x]', math.mininteger, math.mininteger, math.mininteger)"), 0,
                   "[-9223372036854775808][9223372036854775808][8000000000000000]") &&
              is_s(run(f, "return string.format('[%5d][%-5d][%05d][%+d][% d]', 42, 42, 42, 42, 42)"), 0,
                   "[   42][42   ][00042][+42][ 42]") &&
              is_s(run(f, "return string.format('[%.3d][%5.3d][%#x][%#o]', 42, 42, 255, 8)"), 0,
                   "[042][  042][0xff][010]") &&
              is_s(run(f, "return string.format('100%%x%%%%')"), 0, "100%x%%") &&
              is_s(run(f, "return string.format('[%c][%c][%5c]', 65, 97, 65)"), 0,
                   "[A][a][    A]") &&
              is_s(run(f, "return string.format('[%s][%10s][%-10s][%.2s]', 'abc', 'abc', 'abc', 'abc')"), 0,
                   "[abc][       abc][abc       ][ab]") &&
              is_s(run(f, "return string.format('[%d]', '42')"), 0, "[42]") &&
              is_i(run(f, "return select('#', string.format('%d', 1))"), 0, 1) &&
              is_s(run(f, "return string.format(5)"), 0, "5") &&
              is_s(run(f, "return string.format('%g %g %g', 0.0001, 0.00001, 1e21)"), 0,
                   "0.0001 1e-05 1e+21"));
  }

  // ============================================================
  // V131: debug 库的内省面（M6 波 2a，ldblib.c + ldebug.c）。差分网是
  // dbgdiff（113 行），这里钉的是"以后谁把它改回合理实现"就会错的那几格。
  // 期望值全部来自参考实测（tools/reftable/dbgprobe.lua 两侧对跑）。
  // ============================================================
  {
    // V131a **`luaL_pushfail` 交回的是 nil，不是 false**（lauxlib.h 的宏就是
    // lua_pushnil）。三处都靠它：getinfo 层级越界、getuservalue 非 userdata、
    // upvalueid 无效索引。而 getupvalue/setupvalue 索引无效时是**零个返回值**
    // （参考 `if (name == NULL) return 0;`）——`select('#', ...)` 是判据，
    // 写个 nil 进槽是错的（那会让 # 从 0 变 1）。
    CHECK("V131a pushfail=nil 与'零个返回值'是两件事",
          is_n(run(f, "return debug.getinfo(99)"), 0) &&
              is_i(run(f, "return select('#', debug.getinfo(99))"), 0, 1) &&
              is_n(run(f, "return debug.getuservalue(1)"), 0) &&
              is_n(run(f, "return debug.upvalueid(print, 0)"), 0) &&
              is_i(run(f, "return select('#', debug.getupvalue(print, 0))"), 0, 0) &&
              is_i(run(f, "return select('#', debug.setupvalue(print, 0, 1))"), 0, 0) &&
              is_i(run(f, "return select('#', debug.getupvalue(function() end, 0))"), 0, 0) &&
              // 注意 `tostring(debug.getupvalue(c, 0))` 是**错误**（tostring 收到
              // 零个值 ⇒ "value expected"），所以这里只能数 select('#')
              truthy(run(f, "local ok, e = pcall(function() return tostring(debug.getupvalue(print, 0)) end) "
                            "return e:find('value expected', 1, true) ~= nil"), 0, true));
    // V131b `debug.getmetatable`/`setmetatable` **不看 `__metatable`**：那是
    // Lua 层 getmetatable 自己加的拦截（lbaselib），lua_getmetatable 直接读表头。
    // 三条相反的断言要同时成立：getmetatable 被拦、debug.getmetatable 不被拦、
    // debug.setmetatable 交回的是**第一个实参**（不是元表）。
    CHECK("V131b debug 的元表读写绕过 __metatable，且交回第一个实参",
          is_s(run(f, "local t=setmetatable({},{__metatable='LOCK'}) return getmetatable(t)"), 0,
               "LOCK") &&
              is_t(run(f, "local t=setmetatable({},{__metatable='LOCK'}) return debug.getmetatable(t)"), 0) &&
              truthy(run(f, "local t={} return debug.setmetatable(t, {}) == t"), 0, true) &&
              is_s(run(f, "local t=setmetatable({},{__index=function() return 7 end}) "
                          "debug.setmetatable(t, nil) return tostring(t.x)"), 0, "nil") &&
              has_err(run(f, "return debug.setmetatable({}, 5)"),
                      "nil or table expected, got number") &&
              // **缺席不是 nil**：参考判 lua_type(L,2)==LUA_TNONE ⇒ 报错，
              // 显式传 nil 才是"摘掉元表"。把 arg_at 的缺席当 nil 就漏了这档。
              is_s(run(f, "local ok, e = pcall(debug.setmetatable, {}) return e"), 0,
                   "bad argument #2 to 'debug.setmetatable' (nil or table expected, got no value)") &&
              is_s(run(f, "local ok, e = pcall(debug.getmetatable) return e"), 0,
                   "bad argument #1 to 'debug.getmetatable' (value expected)"));
    // V131c **类型元表**（G->mt[type]）：`debug.setmetatable(1, mt)` 改的是
    // "所有数字"共享的那一张，不是那个数字对象。两条容易写错的边界：
    // __tostring 影响 tostring，但**不影响拼接**（concat 对数字走默认出码）；
    // 传 nil 摘掉之后一切复原。
    CHECK("V131c 类型元表：数字装 __tostring 影响 tostring、不影响拼接",
          is_s(run(f, "debug.setmetatable(1, {__tostring = function() return 'NUM' end}) "
                      "local a = tostring(7) debug.setmetatable(1, nil) "
                      "return a .. '/' .. tostring(8)"), 0, "NUM/8") &&
              is_s(run(f, "debug.setmetatable(1, {__tostring = function() return 'NUM' end}) "
                          "local a = '' .. 7 debug.setmetatable(1, nil) return a"), 0, "7"));
    // V131d getinfo 的**方言哨兵**：主 chunk 的 linedefined 是 -1（参考 0），
    // C 函数的 linedefined 也是 -1（参考也是 -1）——两个 -1 在本方言里合成一个，
    // 靠 what 区分。`isvararg` 对 C 函数是 **true**（参考 auxgetinfo 对非 Lua
    // 闭包恒置 1），`nups` 对**轻** C 函数是 0（它压根不是 closure）。
    CHECK("V131d getinfo 的 main/C 两个 -1、isvararg、轻 C 的 nups",
          is_s(run(f, "local m = debug.getinfo(1, 'S') return m.what .. '/' .. m.linedefined"
                      " .. '/' .. m.lastlinedefined"), 0, "main/-1/-1") &&
              is_s(run(f, "local c = debug.getinfo(print, 'Sul') return c.what .. '/' .."
                      " c.linedefined .. '/' .. c.currentline"), 0, "C/-1/-1") &&
              truthy(run(f, "return debug.getinfo(print, 'u').isvararg"), 0, true) &&
              is_i(run(f, "return debug.getinfo(type, 'u').nups"), 0, 0) &&
              is_i(run(f, "return debug.getinfo(print, 'u').nparams"), 0, 0) &&
              is_s(run(f, "return debug.getinfo(print, 'S').short_src"), 0, "[C]") &&
              is_s(run(f, "return debug.getinfo(print, 'S').source"), 0, "=[C]") &&
              // activelines：C 函数**没有这个字段**（参考压 nil）
              is_n(run(f, "return debug.getinfo(print, 'L').activelines"), 0) &&
              truthy(run(f, "local i = debug.getinfo(function() end, 'L') return i.activelines ~= nil"),
                     0, true));
    // V131e '>' 是 lua_getinfo 的**内部记号**，调用方写它要报错（参考
    // luaL_argcheck "invalid option '>'"）；认不出的字母报 "invalid option"；
    // **空串是合法的**（返回一张空表）。三种情形分开，少一个判据就会混。
    CHECK("V131e '>' 不许调用方写 / 认不出报 invalid option / 空串合法",
          is_s(run(f, "local ok, e = pcall(debug.getinfo, 1, '>f') return e"), 0,
               "bad argument #2 to 'debug.getinfo' (invalid option '>')") &&
              is_s(run(f, "local ok, e = pcall(debug.getinfo, print, '>S') return e"), 0,
               "bad argument #2 to 'debug.getinfo' (invalid option '>')") &&
              is_s(run(f, "local ok, e = pcall(debug.getinfo, 1, 'Q') return e"), 0,
               "bad argument #2 to 'debug.getinfo' (invalid option)") &&
              is_t(run(f, "return debug.getinfo(1, '')"), 0) &&
              is_n(run(f, "return debug.getinfo(1, '').what"), 0) &&
              // 关于函数时 ci = NULL ⇒ currentline 是 -1、name 无
              is_i(run(f, "return debug.getinfo(function() end, 'l').currentline"), 0, -1) &&
              is_n(run(f, "return debug.getinfo(print, 'n').name"), 0) &&
              is_s(run(f, "return debug.getinfo(print, 'n').namewhat"), 0, ""));
    // V131f **CIST_TAIL 的两条可观察后果**（本批给 CallInfo 新加的 tail 位）：
    // 尾调用帧 istailcall 为真，且**推不出名字**（名字要从调用者的字节码推，
    // 而尾调用已经把那一帧跨过去了）。同一个 tailer 从非尾调用路径进来时两条
    // 都反过来 ⇒ 必须两格都有，否则"恒 false"与"恒 true"都能过。
    CHECK("V131f 尾调用帧：istailcall 为真且没有名字",
          is_s(run(f, "local function tailer() return debug.getinfo(1, 'nt') end\n"
                      "local function caller() return tailer() end\n"
                      "local i = caller() return tostring(i.istailcall) .. '/' .. i.namewhat"),
               0, "true/") &&
              is_s(run(f, "local function tailer() return debug.getinfo(1, 'nt') end\n"
                          "local function caller() local x = tailer() return x end\n"
                          "local i = caller() return tostring(i.istailcall) .. '/' .."
                          " i.namewhat .. '/' .. i.name"),
               0, "false/upvalue/tailer") &&
              // 关于函数（'>' 那一支）时 istailcall 恒 false（参考 ci = NULL）
              truthy(run(f, "return debug.getinfo(function() end, 't').istailcall == false"),
                     0, true));
    // V131g **局部变量的四档名字**（luaG_findlocal）：真名 / "(vararg)" /
    // "(temporary)" / "(C temporary)"。第 3、4 档不是装饰——它们让
    // `debug.getlocal` 能读出**没有名字的槽**的值（C 帧那一档官方 locals.lua 专测）。
    // 数字 for 的循环变量在参考里叫 "(for state)"，那是**编译器写进 locvars 的
    // 真名字**，不是 getlocal 造的，所以要照抄。
    CHECK("V131g 局部名四档 + 方言 0-based 索引 + setlocal 真的写进去",
          is_s(run(f, "local function g(a, b) local c = 1 local acc = '' "
                      "for n = 0, 3 do acc = acc .. ',' .. tostring((debug.getlocal(1, n))) end "
                      "return acc end return g(1, 2)"), 0, ",a,b,c,acc") &&
              is_s(run(f, "local function g(...) local acc = '' "
                          "for n = -1, -3, -1 do acc = acc .. ',' .. tostring((debug.getlocal(1, n))) end "
                          "return acc end return g(7, 8, 9)"), 0, ",(vararg),(vararg),(vararg)") &&
              is_s(run(f, "local nm, v = debug.getlocal(0, 0) return nm .. '/' .. type(v)"), 0,
                   "(C temporary)/number") &&
              is_s(run(f, "local function h(a) local n = debug.setlocal(1, 0, 42) return n .. '/' .. a end "
                          "return h(1)"), 0, "a/42") &&
              is_n(run(f, "local function h(a) return debug.setlocal(1, 90, 42) end return h(1)"), 0) &&
              // 函数形态：只交回名字（没有值），判据是 pc=0 处活跃 = 形参
              is_s(run(f, "local function q(a, b) end return tostring(debug.getlocal(q, 0)) .. '/' "
                          ".. tostring(debug.getlocal(q, 1)) .. '/' .. tostring(debug.getlocal(q, 2))"),
               0, "a/b/nil") &&
              is_s(run(f, "local ok, e = pcall(debug.getlocal, 99, 0) return e"), 0,
                   "bad argument #1 to 'debug.getlocal' (level out of range)") &&
              is_s(run(f, "local ok, e = pcall(debug.setlocal, 1, 0) return e"), 0,
                   "bad argument #3 to 'debug.setlocal' (value expected)"));
    // V131h **upvaluejoin 是共享 UpVal，不是拷值**：join 之后两边改一个另一个
    // 跟着变，且 `upvalueid` 相等（参考实测 true）。闸门顺序也有讲究：先查
    // 索引有效（"invalid upvalue index"），**再**查"不是 C 函数"——所以
    // `upvaluejoin(print, 0, ...)` 报的是索引无效而不是"Lua function expected"。
    CHECK("V131h upvaluejoin 共享 UpVal（id 相等 + 值联动）与闸门顺序",
          is_s(run(f, "local u2 = 2 local function c2() return u2 end "
                      "local u1 = 1 local function c1() return u1 end "
                      "debug.upvaluejoin(c1, 0, c2, 0) u2 = 5 "
                      "return c1() .. '/' .. c2() .. '/' .."
                      " tostring(debug.upvalueid(c1, 0) == debug.upvalueid(c2, 0))"),
               0, "5/5/true") &&
              is_s(run(f, "local ok, e = pcall(debug.upvaluejoin, print, 0, function() end, 0) return e"),
               0, "bad argument #2 to 'debug.upvaluejoin' (invalid upvalue index)") &&
              is_s(run(f, "local c = string.gmatch('a', '.') local ok, e = pcall(debug.upvaluejoin, c, 90, c, 0) return e"),
               0, "bad argument #2 to 'debug.upvaluejoin' (invalid upvalue index)") &&
              is_s(run(f, "local ok, e = pcall(debug.getupvalue, 5, 0) return e"), 0,
                   "bad argument #1 to 'debug.getupvalue' (function expected, got number)") &&
              // setupvalue 的 checkany(3) 在 checkinteger(2) **之前**（参考
              // db_setupvalue 的第一行），所以零实参报的是 #3 而不是 #1/#2
              is_s(run(f, "local ok, e = pcall(debug.setupvalue) return e"), 0,
                   "bad argument #3 to 'debug.setupvalue' (value expected)") &&
              is_s(run(f, "local u = 1 local function c() return u end "
                          "local n, v = debug.getupvalue(c, 0) "
                          "return n .. '/' .. v .. '/' .. debug.setupvalue(c, 0, 9) .. '/' .. u"),
               0, "u/1/u/9"));
    // V131i traceback：msg 是**非串非 nil 就原样交回**（错误处理器要能透传错误
    // 对象）；数字 msg 走强转；默认 level 在"自己是 L1"时是 1、跨线程时是 0；
    // 折叠分支的 n 用的是**自增之后**的 level（写错会少显示一帧，实测过）。
    CHECK("V131i traceback 的 msg 三档与折叠",
          is_t(run(f, "return debug.traceback({})"), 0) &&
              truthy(run(f, "return debug.traceback({}) ~= nil"), 0, true) &&
              is_s(run(f, "return debug.traceback(nil, 0):match('^[%w ]+')"), 0,
                   "stack traceback") &&
              is_s(run(f, "return debug.traceback(1/3, 0):match('^[^\\n]*')"), 0,
                   "0.33333333333333331") &&
              truthy(run(f, "local function d3() return debug.traceback('MSG', 0) end "
                            "local function d2() return d3() end "
                            "local function d1() return d2() end "
                            "local s = d1() return s:find('^MSG\\nstack traceback:\\n"
                            "\\t%[C%]: in field \\'traceback\\'') ~= nil"), 0, true) &&
              // **折叠分支的算术：只匹配形状是弱检查**（negctl 实测：两条"把 level
              // 自增位置写错 / 把 lastlevel 写成帧数"的变异，本单测全绿，只有
              // dbgdiff 抓到）。换成与夹具无关但**精确**的不变式：折叠时显示的帧数
              // 恒为 LEVELS1+LEVELS2 = 21，而 skip 的数必须等于
              // `实测总层数 - 22 - from`（参考 n = last - level - LEVELS2 + 1，
              // 那个 level 已经自增过）。总层数由同一个程序里数 debug.getinfo 得到，
              // 所以判据不依赖测试夹具的帧数。两侧实测同值（43/21/21 与 18）。
              is_s(run(f, "local function rec(n, from) if n == 0 then "
                          "local total = 0 while debug.getinfo(total, 'f') do total = total + 1 end "
                          "local s = debug.traceback('D', from) "
                          "local skip = tonumber(s:match('%(skipping (%d+) levels%)')) "
                          "local shown = 0 for _ in s:gmatch('\\n\\t') do shown = shown + 1 end "
                          "return tostring(skip == total - 22 - from) .. '/' .."
                          " tostring(shown - 1 == 21) end "
                          "local r = rec(n - 1, from) return r end "
                          "return rec(40, 0) .. '/' .. rec(40, 3)"), 0,
                   "true/true/true/true") &&
              // 尾调用在 traceback 里追加一行 (...tail calls...)
              truthy(run(f, "local function t() return debug.traceback('T', 0) end "
                            "local function c2() return t() end return c2():find('tail calls') ~= nil"),
                     0, true) &&
              // 当错误处理器用：xpcall(f, debug.traceback) 交回 (false, 串)
              is_s(run(f, "local ok, e = xpcall(function() error('boom') end, debug.traceback) "
                          "return tostring(ok) .. '/' .. type(e)"), 0, "false/string"));
    // V131j registry：**同一个对象**（debug.getregistry()._LOADED 就是
    // package.loaded），_CLIBS 也存在（参考的 luaopen_package 第一行就建它，
    // 本侧没有 dlopen 但形状照抄）。
    CHECK("V131j registry 是同一批对象，不是副本",
          truthy(run(f, "return debug.getregistry() == debug.getregistry()"), 0, true) &&
              truthy(run(f, "return debug.getregistry()._LOADED == package.loaded"), 0, true) &&
              truthy(run(f, "return debug.getregistry()._PRELOAD == package.preload"), 0, true) &&
              is_s(run(f, "return type(debug.getregistry()._CLIBS)"), 0, "table") &&
              truthy(run(f, "package.loaded.x = {1} return require ~= nil and "
                            "debug.getregistry()._LOADED.x ~= nil"), 0, true) &&
              is_s(run(f, "return type(require('debug'))"), 0, "table") &&
              truthy(run(f, "return require('debug') == debug"), 0, true));
    // V131k **跨线程**（debug.<fn>(co, ...)）：读的是**那个线程**的栈。
    // 本侧第一版用 vm.s(ci.func) 取帧的函数值——ci.func 是目标线程的槽号，
    // 拿它索引我们自己的栈，读到的是别的对象（实测 what 报成 "main"）。
    // setlocal 写的也是那个线程的槽（top 之下 ⇒ 恒在根集里）。
    CHECK("V131k 跨线程：帧的函数值与局部槽都在目标线程的栈上",
          // **同一性判据，不是类型判据**：`what == "Lua"` 是弱检查——拿错线程的栈去
          // 索引 `ci.func`，撞上的**可能正好也是个 Lua 闭包**（negctl 实测：那条变异
          // 下本单测全绿）。比对象身份就没这种运气。
          is_s(run(f, "local body = function(a, b) local c = a + b "
                      "coroutine.yield('in-co') return c end "
                      "local co = coroutine.create(body) coroutine.resume(co, 3, 4) "
                      "return tostring(debug.getinfo(co, 1, 'f').func == body)"), 0, "true") &&
              is_s(run(f, "local co = coroutine.create(function(a, b) local c = a + b "
                      "coroutine.yield('in-co') return c end) coroutine.resume(co, 3, 4) "
                      "return debug.getinfo(co, 1, 'Snl').what"), 0, "Lua") &&
              is_s(run(f, "local co = coroutine.create(function(a, b) local c = a + b "
                          "coroutine.yield('in-co') return c end) coroutine.resume(co, 3, 4) "
                          "local n, v = debug.getlocal(co, 1, 0) return n .. '/' .. v"),
               0, "a/3") &&
              is_s(run(f, "local co = coroutine.create(function(a, b) local c = a + b "
                          "coroutine.yield('in-co') return c end) coroutine.resume(co, 3, 4) "
                          "local nm = debug.setlocal(co, 1, 0, 100) "
                          "local _, v = debug.getlocal(co, 1, 0) return nm .. '/' .. v"),
               0, "a/100") &&
              is_n(run(f, "local co = coroutine.create(function() coroutine.yield() end) "
                          "coroutine.resume(co) return debug.getinfo(co, 99)"), 0) &&
              // 线程参数占一个槽 ⇒ 报错的实参号 +1（实测 "bad argument #2"）
              is_s(run(f, "local co = coroutine.create(function() end) local ok, e = "
                          "pcall(debug.getlocal, co, 99, 0) return e"), 0,
                   "bad argument #2 to 'debug.getlocal' (level out of range)") &&
              truthy(run(f, "local co = coroutine.create(function() coroutine.yield() end) "
                            "coroutine.resume(co) local s = debug.traceback(co, 'M', 0) "
                            "return s:find('^M\\nstack traceback:') ~= nil"), 0, true) &&
              // main 也是线程对象（ADR-0002）⇒ coroutine.running() 走同一条路
  is_s(run(f, "return debug.getinfo(coroutine.running(), 1, 'S').what"), 0, "main"));
  }

  // ============================================================
  // V132: xpcall 的 msgh 是**轻 C 函数**（波 2a 收尾顺带修的核心洞）。
  // 这里钉的是**值**（三种 handler 形状的结果必须一致）；那个 use-after-free
  // 本身值比对看不见（git:AGENTS.md §4.2），判据是 negctl 的 msgh-lightc 探针
  // （asan + --gc-stress）与变异 anchor-ignores-collectable-bit。
  // ============================================================
  {
    // 轻 C 函数（tostring/string.upper/table.concat）的 payload 是宿主代码指针，
    // 不带 collectable 位；C 闭包（string.gmatch 的产物）才是真对象。两者都必须
    // 能当 msgh 用。曾经的 bug：ScopedAnchor 无条件 gc_value() ⇒ 把代码地址当
    // GCObject* 钉进锚点表 ⇒ 之后遍历锚点表 SEGV。
    CHECK("V132 msgh 三种形状：轻 C 函数 / C 闭包 / Lua 函数",
          is_s(run(f, "local ok, e = xpcall(function() error('boom') end, tostring) "
                      "return tostring(ok) .. '/' .. type(e)"), 0, "false/string") &&
              truthy(run(f, "local ok, e = xpcall(function() error('boom') end, tostring) "
                            "return e:find('boom', 1, true) ~= nil"), 0, true) &&
              truthy(run(f, "local ok, e = xpcall(function() error('boom') end, string.upper) "
                            "return tostring(ok) == 'false'"), 0, true) &&
              is_s(run(f, "local ok, e = xpcall(function() error('boom') end, "
                          "function(x) return 'H:' .. tostring(x) end) "
                          "return e:match('H:') ~= nil and 'prefixed' or 'nope'"), 0,
                   "prefixed") &&
              // 错误值本身是对象时同样要走这条锚路径（锚的是 msgh，不是错误值，
              // 但两者都在展开期活着）
              // 错误值是**表**时，msgh=tostring 会把它转成串 ⇒ 交回的是串
              // （"table: 0x…"，地址不进判据，只查前缀）
              is_s(run(f, "local ok, e = xpcall(function() error({1,2}) end, tostring) "
                          "return tostring(ok) .. '/' .. type(e) .. '/' .. "
                          "tostring(e:sub(0, 5))"), 0, "false/string/table:") &&
              // 不报错的路径不受影响
              is_s(run(f, "local ok, a, b = xpcall(function(x) return x, x + 1 end, "
                          "tostring, 41) return tostring(ok) .. '/' .. a .. '/' .. b"),
                   0, "true/41/42"));
  }

  // ============================================================
  // V133: 调试钩子（M6 波 2c）。
  // 期望值全部来自**实测**（`/tmp/opencode/measure.py` 逐条量过），而实测的
  // 正确性由 dbgdiff 的 158 格对拍背书 —— 单测在这里的角色是"没有参考时也能
  // 跑的红/绿"，不是判据的来源（git:AGENTS.md §8：断言的正确来源是参考的行为）。
  // 片段一律**多行**：单行 chunk 里所有指令同一行，行钩子本来就不该响
  // （这本身就是一条判据，见 V133a 的第二段）。
  // ============================================================
  {
    // V133a 行钩子：换行才发。同一个"每行都变"的形状发 3 次；而**单行**程序
    // 一次都不发（不是漏发，是压根没换行）。
    CHECK("V133a 行钩子按换行发；单行程序零次",
          is_i(run(f, R"(
            local n = 0
            debug.sethook(function (e, l) n = n + 1 end, "l")
            local x = 1
            x = x + 1
            debug.sethook()
            return n
          )"), 0, 3) &&
              is_i(run(f, "local n = 0 debug.sethook(function () n = n + 1 end, "
                          "\"l\") local x = 1 x = x + 1 debug.sethook() return n"),
                   0, 0) &&
              // 行号交回的是**正在执行**那条指令的行（trace_exec 先落 pc 再发事件）
              truthy(run(f, R"(
                local last = -2
                debug.sethook(function (e, l) last = l end, "l")
                local x = 1
                debug.sethook()
                return last >= 0
              )"), 0, true));

    // V133b call/return 配对，含 C 函数。开头那个 return 是 `debug.sethook`
    // 自己那次 C 调用返回时发的（参考同形，别当噪声删）。
    CHECK("V133b call/return 序列（Lua 与 C 函数都算）",
          is_s(run(f, R"(
            local s = ""
            local function f2(a, b) return a + b end
            debug.sethook(function (e) s = s .. e .. " " end, "cr")
            f2(1, 2)
            debug.sethook()
            return s
          )"), 0, "return call return call ") &&
              // 尾调用的 Lua 目标给 "tail call"（参考靠 CIST_TAIL 分流）
              is_s(run(f, R"(
                local s = ""
                local function g(n) if n == 0 then return 0 else return g(n - 1) end end
                debug.sethook(function (e) s = s .. e .. " " end, "crt")
                g(1)
                debug.sethook()
                return s
              )"), 0, "return call tail call return call "));

    // V133c **变参函数的 CALL 钩子推迟到 VARARGPREP**（本批由语料抓出的真 bug：
    // 参考的 luaG_tracecall 对它 return 0 只清"局部 trap"，本侧只有一份标志，
    // 第一版让行钩子抢在了 CALL 前面）。判据是**顺序**：C 必须在 L 之前。
    CHECK("V133c 变参函数：call 排在被调函数体的 line 之前",
          is_s(run(f, R"(
            local s = ""
            local function h(...) return select("#", ...) end
            debug.sethook(function (e) s = s .. (e == "call" and "C" or "L") .. " " end, "cl")
            h(1, 2, 3)
            debug.sethook()
            return s
          )"), 0, "L C L C L C ") &&
              is_i(run(f, R"(
                local n = 0
                local function h(...) n = n + 1 return n end
                debug.sethook(function (e) if e == "call" then n = n + 100 end end, "c")
                h(1, 2, 3)
                debug.sethook()
                return n
              )"), 0, 201));  // 201 = h 一次 + 收尾的 sethook 一次（各 +100）+ h 体内 +1

    // V133d count 钩子：密度由 cap 决定（两侧字节码同源 ⇒ 这个数就是判据），
    // cap 大于总指令数 ⇒ 一次都不发。
    CHECK("V133d count 钩子的密度与重置",
          is_i(run(f, R"(
            local c = 0
            debug.sethook(function () c = c + 1 end, "", 4)
            for i = 1, 100 do end
            debug.sethook()
            return c
          )"), 0, 26) &&
              is_i(run(f, R"(
                local c = 0
                debug.sethook(function () c = c + 1 end, "", 4000)
                for i = 1, 100 do end
                debug.sethook()
                return c
              )"), 0, 0));

    // V133e gethook 交回**三个**值；关钩子是 luaL_pushfail ⇒ **一个** nil。
    // 掩码串顺序固定 c,r,l，而 count 不占字符。认不出的字母静默无效（掩码 0
    // 等于关钩子），数字掩码走串强转。
    CHECK("V133e gethook 三返回值 / 关钩子一个 nil / 掩码串顺序",
          is_s(run(f, R"(
            local hk = function () end
            debug.sethook(hk, "lcr", 7)
            local a, b, c = debug.gethook()
            local n = select('#', debug.gethook())
            debug.sethook()
            local d, e2, f2 = debug.gethook()
            return tostring(a == hk) .. "/" .. b .. "/" .. c .. "/" .. n .. "/" ..
                   tostring(d) .. "/" .. tostring(e2) .. "/" .. tostring(f2) .. "/" ..
                   select('#', debug.gethook())
          )"), 0, "true/crl/7/3/nil/nil/nil/1") &&
              is_s(run(f, R"(
                local hk = function () end
                debug.sethook(hk, "x")
                local a, b = debug.gethook()
                debug.sethook(hk, 5)
                local c, d = debug.gethook()
                debug.sethook(hk, "l", 0)
                local e, g = debug.gethook()
                debug.sethook()
                return tostring(a) .. "/" .. tostring(b) .. "/" .. tostring(c) .. "/" ..
                       tostring(e == hk) .. "/" .. g
              )"), 0, "nil/nil/nil/true/l"));

    // V133f **钩子里 yield 不成立**：参考的 hookf 用 lua_call（=
    // luaD_callnoyield）调钩子函数 ⇒ 报"跨 C 边界"，且**没有位置前缀**
    // （luaG_runerror 只在 isLua(ci) 时加前缀，而此刻 ci 是 yield 自己的 C 帧）。
    // 同一条判据的姊妹分支（outside a coroutine）此前修过，这次是这条。
    CHECK("V133f 钩子里 yield 报跨 C 边界（无前缀）；isyieldable 为 false",
          is_s(run(f, R"(
            local co = coroutine.create(function ()
              debug.sethook(function (e) if e == "line" then return coroutine.yield() end end, "l")
              local v = 1
              return v
            end)
            local ok, msg = coroutine.resume(co)
            return tostring(ok) .. "/" .. tostring(msg) .. "/" .. coroutine.status(co)
          )"), 0, "false/attempt to yield across a C-call boundary/dead") &&
              is_s(run(f, R"(
                local co = coroutine.create(function ()
                  local r = "never"
                  debug.sethook(function () r = tostring(coroutine.isyieldable()) end, "l")
                  local v = 1
                  debug.sethook()
                  return r
                end)
                local ok, v = coroutine.resume(co)
                return tostring(ok) .. "/" .. v
              )"), 0, "true/false"));

    // V133g allowhook 的还原点在**保护边界**（参考 luaD_pcall），不在钩子里：
    // 钩子报错会跳过 call_hook 尾部的 allowhook=true。少了那次还原，
    // 一次报错之后本线程再也收不到任何事件。
    CHECK("V133g 钩子里报错被 pcall 吃掉之后，钩子必须还活着",
          is_s(run(f, R"(
            local n = 0
            debug.sethook(function (e)
              n = n + 1
              if n > 1 then debug.sethook() error("boom") end
            end, "l")
            local ok = pcall(function () local q = 1 q = q + 1 end)
            local first = n
            debug.sethook()
            n = 0
            debug.sethook(function () n = n + 1 end, "l")
            local z = 1
            z = z + 1
            debug.sethook()
            return tostring(ok) .. "/" .. tostring(first > 1) .. "/" .. tostring(n > 0)
          )"), 0, "false/true/true"));

    // V133h ftransfer/ntransfer：CALL 是"第一个实参"（方言 0 ⇒ 参考的 1），
    // RET 是结果区。**C 帧那一格同时是"结果落点按参考布局重摆"的判据**：
    // 本侧 CFn 契约把结果写回 base，不重摆的话这里读到的不是那串结果。
    CHECK("V133h ftransfer 读得到转移的值（含 C 函数结果落点）",
          is_s(run(f, R"(
            local rep = ""
            local on = false
            local function hk(e)
              if not on then return end
              local ar = debug.getinfo(2, "ru")
              local nm, v = debug.getlocal(2, ar.ftransfer)
              rep = rep .. e .. "=" .. ar.ntransfer .. ":" .. tostring(v) .. " "
            end
            debug.sethook(hk, "cr")
            on = true; math.sin(3); on = false
            debug.sethook()
            return rep
          )"), 0, "call=1:3 return=1:0.14112000805986721 ") &&
              // 零个值转移：ntransfer 是 0，循环一次都不跑
              is_i(run(f, R"(
                local n = -1
                local on = false
                debug.sethook(function (e)
                  if not on then return end
                  local ar = debug.getinfo(2, "r")
                  n = ar.ntransfer
                end, "c")
                on = true; (function () end)(); on = false
                debug.sethook()
                return n
              )"), 0, 0));

    // V133i _HOOKKEY：弱键表且**元表就是自己**（官方 db.lua 钉着），
    // 装钩子建条目、关钩子清条目。
    CHECK("V133i _HOOKKEY 弱键自指形状与条目增删",
          is_s(run(f, R"(
            debug.sethook(function () end, "l")
            local hk = debug.getregistry()._HOOKKEY
            local mt = debug.getmetatable(hk)
            local me = coroutine.running()
            local before = hk[me] ~= nil
            debug.sethook()
            return tostring(mt == hk) .. "/" .. tostring(mt.__mode) .. "/" ..
                   tostring(before) .. "/" .. tostring(hk[me] == nil)
          )"), 0, "true/k/true/true"));

    // V133j 钩子不许重入（allowhook 闸门）：摘掉闸门这里是**无限递归爆栈**，
    // 不是"数字差一点"。钩子里关钩子当场生效（settraps/trap 的即时性）。
    CHECK("V133j 钩子不重入；钩子里关钩子当场生效",
          is_i(run(f, R"(
            local n = 0
            local function helper() n = n + 1 return n end
            debug.sethook(function () helper() helper() end, "l")
            local q = 1
            q = q + 1
            debug.sethook()
            return n
          )"), 0, 6) &&
              is_i(run(f, R"(
                local n = 0
                debug.sethook(function () n = n + 1 if n == 2 then debug.sethook() end end, "l")
                local a = 1
                a = a + 1
                a = a + 1
                debug.sethook()
                return n
              )"), 0, 2));

    // V133k RET 钩子在 __close **之后**（参考 moveresults 的 CIST_TBC 分支：
    // "call hook after '__close's"）；而 OP_RETURN0/1 是零分配快路，
    // 必须查 hookmask 改走 poscall，否则 return 事件发不出来。
    CHECK("V133k RET 钩子在 __close 之后；RETURN0/1 快路也发事件",
          is_s(run(f, R"(
            local order = ""
            local function closable()
              return setmetatable({}, {__close = function () order = order .. "c" end})
            end
            local function withclose()
              local x <close> = closable()
              return 5
            end
            debug.sethook(function (e) if e == "return" then order = order .. "R" end end, "r")
            local v = withclose()
            debug.sethook()
            return order .. "/" .. v
          )"), 0, "RRRcRR/5") &&
              is_s(run(f, R"(
                local s = ""
                debug.sethook(function (e) if e == "return" then s = s .. "R " end end, "r")
                local function zero() end
                local function one() return 1 end
                zero()
                one()
                debug.sethook()
                return s
              )"), 0, "R R R "));

    // V133l 钩子函数是 **C 函数**且它报参数错 ⇒ 它的调用者帧就是被钩住的那一帧，
    // 参考对带 CIST_HOOKED 的帧给 ("?")/"hook"（git:AGENTS.md §7 namediff 欠账 ③）。
    // 摘掉那条分支，名字会从被钩住那帧的字节码推出来（实测是 'pcall' 一类）。
    CHECK("V133l 被钩住的帧：报错名走 '?'（namewhat=hook）",
          is_s(run(f, R"(
            local co = coroutine.create(function ()
              debug.sethook(math.sin, "l")
              local v = 1
              v = v + 1
              return v
            end)
            local ok, msg = coroutine.resume(co)
            return tostring(ok) .. "/" .. tostring(msg):match("bad argument #1 to '.?'")
          )"), 0, "false/bad argument #1 to '?'"));

    // V133m 钩子是**线程局**的：给协程装钩子不影响主线程，反过来也一样
    // （参考 L->hook 每 lua_State 一份，_HOOKKEY 以线程值为键）。
    CHECK("V133m 钩子按线程隔离",
          is_s(run(f, R"(
            local hit = ""
            local co = coroutine.create(function (a)
              debug.sethook(function (e) hit = hit .. e .. " " end, "cr")
              local y = math.sin(a)
              debug.sethook()
              return y
            end)
            local ok, v = coroutine.resume(co, 1)
            local g1 = debug.gethook()
            return tostring(ok) .. "/" .. hit .. "/" .. tostring(g1)
          )"), 0, "true/return call return call /nil") &&
              // 第一参是线程 ⇒ 后续实参号 +1（实测 "bad argument #2"）
              is_s(run(f, "local ok, e = pcall(debug.sethook, {}, print, \"l\") "
                          "return e:match('bad argument #%d+')"), 0, "bad argument #2"));
  }

  {
    // ===== M6 波 3：load / loadfile / dofile / string.dump =====
    // 期望值全部来自**跑参考实测**（git:AGENTS.md §8：断言的来源是参考的行为，不是推）。
    // 参考是 1-based 的位置，这里换回方言的 0-based。basediff 那 87 格守的是
    // "行为 + 消息本体"（网里把行号剥成 :L:，两侧都不许在那儿丢判据），
    // 所以**行号必须由这一批钉死**——这是 basediff docstring 里写的分工。
    // 原始字符串一律用 R"W3(...)W3"：默认的 R"(...)" 会被内容里的 `)"`
    // （例如 `load("return error('x')")` 结尾）提前终结，编译器就开始解析 Lua 代码。
    // **落盘路径必须带进程号**。五个 negctl 分片会同时跑这份测试，而这些用例
    // 要真的写文件（loadfile/dofile 的文件面）。固定路径下 `fopen(...,"wb")`
    // 会 truncate，另一个进程此刻读到半截 ⇒ 偶发失败。实测症状：**只在 5 路
    // 并发时**出现、每次恰好 367/368、单独复跑必过——查了三轮"机器太忙"都没
    // 结论，最后是"共享路径"这一条解释得通。
    const std::string kTmp =
        "/tmp/opencode/vmw3_" +
        std::to_string(static_cast<long>(::getpid())) + "_";
    // 进程号让文件名每轮都新 ⇒ **必须自己收**，否则反复跑会往 /tmp 堆垃圾。
    std::vector<std::string> created;
    struct Cleanup {
      std::vector<std::string>& v;
      ~Cleanup() {
        for (const std::string& p : v) std::remove(p.c_str());
      }
    } cleanup{created};
    auto fx = [&created, &kTmp](const char* name, std::string_view bytes) {
      const std::string path = kTmp + name;
      std::FILE* h = std::fopen(path.c_str(), "wb");
      std::fwrite(bytes.data(), 1, bytes.size(), h);
      std::fclose(h);
      created.push_back(path);
      return "\"" + path + "\"";
    };

    // V134a mode 的判据是 strchr(mode,'b'/'t')：缺席/NULL 放行、空串**不放行**、
    // "tb"/"btx" 放行、大写 'B' 在进 VM 之前就被 getMode 拒（bad argument #3）。
    CHECK("V134a mode：'b' 拒文本、\"\" 拒、'btx' 放行、'B' 报 bad argument",
          is_s(run(f, R"W3(
            local f1, e1 = load("return 1", "c", "b")
            local f2, e2 = load("return 1", "c", "")
            local f3 = load("return 1", "c", "btx")
            local ok, e4 = pcall(load, "return 1", "c", "B")
            return type(f1) .. "|" .. e1 .. "|" .. e2 .. "|" .. type(f3) .. "|" .. e4
          )W3"),
               0,
               "nil|attempt to load a text chunk (mode is 'b')|attempt to load a "
               "text chunk (mode is '')|function|bad argument #3 to 'load' "
               "(invalid mode)"));

    // V134b 检查顺序：mode 的类型错**先于**"arg 1 不是函数"（参考先算 getMode
    // 再 checktype）。少了这条，两条错误文案会互相顶掉。
    CHECK("V134b load 的 mode 先于 arg1 类型检查",
          is_s(run(f, "local ok, e = pcall(load, nil, nil, \"B\") return e"), 0,
               "bad argument #3 to 'load' (invalid mode)") &&
              is_s(run(f, "local ok, e = pcall(load) return e"), 0,
                   "bad argument #1 to 'load' (function expected, got no value)") &&
              is_s(run(f, "local ok, e = pcall(load, {}) return e"), 0,
                   "bad argument #1 to 'load' (function expected, got table)"));

    // V134c chunkname 的默认值是**源本身**（不是 "(load)"），渲染走 luaO_chunkid；
    // 给了名字也照样包成 [string "…"]。行号 0-based（参考实测是 1）。
    CHECK("V134c chunkname 默认值与渲染（行号 0-based）",
          is_s(run(f, R"W3(
            local f1 = load("return error('x')")
            local ok, e = pcall(f1)
            return e
          )W3"), 0, "[string \"return error('x')\"]:0: x") &&
              is_s(run(f, R"W3(
            local f2 = assert(load("return error('y')", "MYCHK"))
            local ok, e = pcall(f2)
            return e
          )W3"), 0, "[string \"MYCHK\"]:0: y"));

    // V134d reader：nil 终止、**空串也终止**（luaZ_fill 判 size==0）、数字按
    // lua_tolstring 转串拼进去（实测参考把 12 与 "return 3" 拼成 "12return 3"
    // 报 malformed number near '12r'）、返回 0 个值等价 nil。
    CHECK("V134d reader：nil/空串终止、数字转串、零返回当 EOF",
          is_s(run(f, R"W3(
            local n = 0
            local f1, e = load(function()
              n = n + 1
              if n == 1 then return 12 end
              if n == 2 then return "return 3" end
              return nil
            end)
            return type(f1) .. "|" .. e
          )W3"), 0, "nil|(load):0: malformed number near '12r'") &&
              is_s(run(f, "local f1 = load(function() return \"\" end) return type(f1)"), 0,
                   "function") &&
              is_s(run(f, "local f1 = load(function() end) return type(f1)"), 0, "function"));

    // V134e reader 报错：错误值**原样**交回（表还是表），且 load 不抛。
    // 坏类型的消息带 `luaL_where(1)` 前缀 = **调 load 的那一行**（实测参考直接调
    // 得到 "m1.lua:2: ..."；本侧的 chunkname 是 @vmtest ⇒ 渲染成 vmtest）。
    CHECK("V134e reader 报错原样交回；坏类型带调用点前缀",
          is_s(run(f, R"W3(
            local f1, e = load(function() error({code = 1}) end)
            return type(f1) .. "/" .. type(e)
          )W3"), 0, "nil/table") &&
              is_s(run(f, R"W3(
            local f1, e = load(function() return {} end)
            return e
          )W3"), 0, "vmtest:1: reader function must return a string") &&  // 1 = 语料里那条语句的 0-based 行
              is_s(run(f, R"W3(
            local ok, f1 = pcall(load, function() return {} end)
            return tostring(ok) .. "/" .. type(f1)
          )W3"), 0, "true/nil"));

    // V134f env 实参**按在场判、不按非 nil 判**（参考 !lua_isnone）：
    // 传 nil ⇒ _ENV 是 nil；不传 ⇒ _ENV 是全局表。官方 files.lua:617 就断言这个。
    CHECK("V134f env：present-nil ≠ absent",
          is_s(run(f, R"W3(
            local a = load("return _ENV", "c", "bt", nil)
            local b = load("return _ENV", "c")
            local e = {}
            local c = load("return _ENV", "c", "bt", e)
            return tostring(a()) .. "/" .. tostring(type(b())) .. "/" .. tostring(c() == e)
          )W3"), 0, "nil/table/true") &&
              // env 不是表也照装（参考不检查类型）：取全局时报 index a number，
              // 且**位置在被加载的 chunk 里**（chunkname "c"，方言第 0 行）
              is_s(run(f, R"W3(
            local g = load("return _G", "c", "bt", 42)
            local ok, e = pcall(g)
            return tostring(ok) .. "|" .. e
          )W3"), 0,
                   "false|[string \"c\"]:0: attempt to index a number value (upvalue '_ENV')"));

    // V134g 文件面：shebang 跳但**行号保持**（参考 "#c\nreturn error" 报第 2 行 ⇒
    // 方言第 1 行）、BOM 跳、空文件是合法零值 chunk、语法错带路径前缀（第 0 行）。
    CHECK("V134g loadfile：BOM/shebang 的行号与空文件",
          is_s(run(f, "local f1 = assert(loadfile(" +
                          fx("sheberr2.lua", "# a comment\nreturn error('E')") +
                          ")) local ok, e = pcall(f1) return e"),
                   0, kTmp + "sheberr2.lua:1: E") &&
              is_i(run(f, "return assert(loadfile(" +
                              fx("bom1.lua", "\xEF\xBB\xBFreturn 239") + "))()"),
                   0, 239) &&
              is_i(run(f, "local f1 = assert(loadfile(" + fx("empty0.lua", "") +
                             ")) return select('#', f1())"), 0, 0) &&
              is_s(run(f, "local f1, e = loadfile(" + fx("syn1.lua", "return return") +
                             ") return type(f1) .. '|' .. e"),
                   0,
                   "nil|" + kTmp +
                       "syn1.lua:0: unexpected symbol near 'return'") &&
              // **BOM 只在读文件时跳**：loadfile 的 BOM 文件加载成功（上面那格），
              // 而 load 的同样字节是语法错（skipcomment 只在 luaL_loadfilex 里）。
              is_s(run(f, "local f1, e = load(\"\\xEF\\xBB\\xBFreturn 1\", \"c\") "
                          "return type(f1) .. '|' .. e"),
                   0,
                   "nil|[string \"c\"]:0: unexpected symbol near '<\\239>'"));

    // V134h **shebang + 二进制**：参考把"补行号的那个换行"撤掉（lauxlib.c:841），
    // 于是签名落在首字节、走 undump。判据是消息长成 "bad binary format (...)"
    // 而不是语法错——撤不掉就会当文本解析。官方 files.lua 有同一形状。
    CHECK("V134h shebang 之后是二进制签名：撤掉换行走 undump",
          is_s(run(f, "local f1, e = loadfile(" +
                          fx("shebbin.lua", "#shebang line\n\x1bZZZjunk") +
                          ") return type(f1) .. '|' .. e"),
               0,
               "nil|" + kTmp +
                   "shebbin.lua: bad binary format (not a binary chunk)") &&
              // 二进制判定**只看首字节**（不是四字节签名）：实测参考对 "\027x"
              // 也走 undump 并报 truncated chunk
              is_s(run(f, "local f1, e = load(\"\\027x\", \"c\") return type(f1) .. '|' .. e"),
                   0, "nil|c: bad binary format (truncated chunk)"));

    // V134i dofile：加载失败是**抛**（不是返回 nil+消息）；结果从实参槽之上挪回
    // base（参考靠 dofilecont 的 gettop-1 + poscall 下移）。
    CHECK("V134i dofile：错误抛出、多返回值挪位",
          // **要比值而不是个数**：摘掉"结果挪回 base"之后 n 仍然是 3（返回值个数
          // 由 CFn 的 return 决定），只是那三个槽里是旧实参——negctl 的
          // dofile-results-not-moved 第一版就是因此漏掉这条探针的。
          is_s(run(f, "local a, b, c = dofile(" +
                          fx("multi3.lua", "return 1, nil, 3") +
                          ") return tostring(a) .. '/' .. tostring(b) .. '/' .. tostring(c)"),
               0, "1/nil/3") &&
              is_i(run(f, "return select('#', dofile(" +
                              fx("multi3.lua", "return 1, nil, 3") + "))"), 0, 3) &&
              is_s(run(f, "local ok, e = pcall(dofile, " +
                              fx("derr.lua", "return error('in-file')") +
                              ") return tostring(ok) .. '|' .. e"),
                   0, "false|" + kTmp + "derr.lua:0: in-file") &&
              is_s(run(f, "local ok, e = pcall(dofile, \"" + kTmp + "nope.lua\") return e"),
                   0, "cannot open " + kTmp + "nope.lua: No such file or directory") &&
              is_s(run(f, "local ok, e = pcall(dofile, {}) return e"), 0,
                   "bad argument #1 to 'dofile' (string expected, got table)"));

    // V134j string.dump：判据是 "Lua function expected"（轻 C 函数与 C 闭包都算
    // 不是）；strip 让字节变短；roundtrip 后行为一致。
    // **dump 的字节只与参考差一个版本字节**（ADR-0007 的 0xD5 隔离，dumpdiff 双向
    // 钉着互斥），所以这里比长度与往返，不比字节。
    CHECK("V134j string.dump：类型判据、strip 变短、往返",
          is_s(run(f, "return type(string.dump(load(\"return 1\", \"c\")))"), 0, "string") &&
              truthy(run(f, "local d = string.dump(load(\"local a = 1 return a\", \"c\")) "
                            "local s = string.dump(load(\"local a = 1 return a\", \"c\"), true) "
                            "return #s < #d"), 0, true) &&
              is_i(run(f, "return assert(load(string.dump(load(\"return 7\", \"c\"))))()"),
                   0, 7) &&
              is_s(run(f, "local ok, e = pcall(string.dump, print) return e"), 0,
                   "bad argument #1 to 'string.dump' (Lua function expected)") &&
              is_s(run(f, "local ok, e = pcall(string.dump) return e"), 0,
                   "bad argument #1 to 'string.dump' (Lua function expected)"));

    // V134k dump 的**有损性**（实测参考同形）：undump 把第 1 个上值（参考系）
    // 一律接成 _ENV ⇒ 原来读值上值的闭包，重加载后返回**全局表**。
    // 反过来，读全局的闭包重加载后接的是**现在的**全局表。
    CHECK("V134k dump 有损：值上值重加载后变成 _ENV",
          is_s(run(f, R"W3(
            local UP = 1
            local function inner() return UP end
            local re = load(string.dump(inner))
            return type(re())
          )W3"), 0, "table") &&
              is_s(run(f, R"W3(
            local f1 = load("return W3MARK", "c")
            W3MARK = 77
            local re = load(string.dump(f1))
            return tostring(re())
          )W3"), 0, "77"));

    // V134l chunkname 走的是 **C 串** API（lua_load 的 luaS_new、loadfilex 的
    // "%s"）⇒ 名字里带 NUL 时后面全丢，而**源文本不丢**（loadbufferx 是带长度的
    // luaS_newlstr）。实测参考：source 长度 1、short_src 是 `[string "a"]`。
    CHECK("V134l chunkname 在 NUL 处截断（源文本不截）",
          is_i(run(f, "local f1 = assert(load(\"return 1\", \"a\\0b\")) "
                      "return #debug.getinfo(f1, \"S\").source"), 0, 1) &&
              is_s(run(f, "local f1 = assert(load(\"return 1\", \"a\\0b\")) "
                          "return debug.getinfo(f1, \"S\").short_src"), 0,
                   "[string \"a\"]"));

    // V134m 失败返回的是 **nil**（5.5 的 luaL_pushfail 未定义 LUA_FAILISFALSE
    // 时就是 pushnil），且**恒两个值**。
    CHECK("V134m load 失败返回 nil 且两个值",
          is_i(run(f, "local n = select('#', load(\"return return\")) return n"), 0, 2) &&
              is_s(run(f, "local f1 = load(\"return return\") return tostring(f1)"), 0, "nil") &&
              is_i(run(f, "local n = select('#', loadfile(\"" + kTmp + "nope.lua\")) return n"),
                   0, 2));

    // ================= M6 波 5：utf8 库 + string.pack 三件套 =================
    // 期望值的来源分两类，都标在每条后面：**[参考]** = 跑参考实测后按映射换算
    // （映射：正数位置 −1、0 与负数不变；见 DIALECT §2 的 utf8 行）；
    // **[方言独有]** = 参考压根没有对应程序（那条位置在参考里是参数错），
    // 依据是 DIALECT §2 的 quirk ①"参考 posrelatI 的 pos==0→1 特例在方言里
    // 自然消失，0 即首字符"。差分网只能比"两侧都有的程序"，所以第二类必须在这儿钉。

    // V135a 位置 0 是本方言的"首字节"，而参考的 0 是"位置小于 1"的参数错。
    CHECK("V135a utf8 位置 0 = 首字节 [方言独有]",
          is_i(run(f, "return utf8.len(\"abc\", 0)"), 0, 3) &&
              is_i(run(f, "return utf8.len(\"abc\", 0, 0)"), 0, 1) &&
              is_i(run(f, "return utf8.codepoint(\"abc\", 0)"), 0, 97) &&
              is_i(run(f, "return utf8.offset(\"abc\", 1, 0)"), 0, 0) &&
              // 参考对照：同一件事在参考里要写 1（[参考]）
              is_i(run(f, "return utf8.len(\"abc\", 1)"), 0, 2) &&
              is_s(run(f, "local ok, e = pcall(utf8.len, \"abc\", -99) return e"), 0,
                   "bad argument #2 to 'utf8.len' (initial position out of bounds)"));

    // V135b utf8.offset 的第二参 n 是**第几个字符**（计数），不随方言平移；
    // 第三参 i 才是位置。参考实测：offset("abc",1)=1、(0)=1、(2)=2、(-1)=3、
    // (4)=4（越界一格仍返回"尾后位置"，不是 nil）、(-4)=nil。
    CHECK("V135b utf8.offset：n 不平移、i 平移、越界一格返回尾后 [参考]",
          is_i(run(f, "return utf8.offset(\"abc\", 1)"), 0, 0) &&
              is_i(run(f, "return utf8.offset(\"abc\", 0)"), 0, 0) &&
              is_i(run(f, "return utf8.offset(\"abc\", 2)"), 0, 1) &&
              is_i(run(f, "return utf8.offset(\"abc\", -1)"), 0, 2) &&
              is_i(run(f, "return utf8.offset(\"abc\", 4)"), 0, 3) &&
              is_n(run(f, "return utf8.offset(\"abc\", -4)"), 0) &&
              // 多字节：(起,止) 是**闭**区间，两端各比参考少一（参考 2,3 / 4,7）
              is_i(run(f, "return utf8.offset(\"a\\206\\177\\240\\166\\167\\186\", 2)"), 0, 1) &&
              is_i(run(f, "local a, b = utf8.offset(\"a\\206\\177\\240\\166\\167\\186\", 2) return b"),
                   0, 2) &&
              is_i(run(f, "local a, b = utf8.offset(\"a\\206\\177\\240\\166\\167\\186\", 3) return a + b"),
                   0, 9) &&  // 参考 4+7=11 ⇒ 本侧 3+6
              is_i(run(f, "local a, b = utf8.offset(\"a\\206\\177\\240\\166\\167\\186\", 0, 4) return a"),
                   0, 3));

    // V135c utf8.char 的编码表 = 参考的 luaO_utf8esc（lobject.c）。
    // **这条是修 bug 的回归**：上一版首字节掩码写成低位（0xFF >> (8-n)），
    // utf8.char(0x80) 造出 "\003\128"。参考实测：C280 / E0A080 / F48FBFBF /
    // FDBFBFBFBFBF（6 字节）。
    // 期望值写成 **C++ 八进制原始字节**（\302 = 0xC2）：`is_s` 收的是
    // string_view，从 const char* 构造会按 strlen 截断 ⇒ 含 NUL 的期望值写不进
    // 第三个参数，那种比较得挪到 Lua 侧（见 V135j）。而 `"\194\128"` 这种
    // "看起来像 Lua 十进制转义"的写法在 C++ 里是八进制 \1 + 文本 "94"，
    // 第一版就是这么写错的——它不会编译失败，只会永远不相等。
    CHECK("V135c utf8.char 的 UTF-8 编码表（首字节掩码）[参考]",
          is_s(run(f, "return utf8.char(0x80)"), 0, "\302\200") &&
              is_s(run(f, "return utf8.char(0x7F)"), 0, "\177") &&
              is_s(run(f, "return utf8.char(0x800)"), 0, "\340\240\200") &&
              is_s(run(f, "return utf8.char(0x10FFFF)"), 0, "\364\217\277\277") &&
              is_s(run(f, "return utf8.char(0x7FFFFFFF)"), 0,
                   "\375\277\277\277\277\277") &&
              // 上界是 MAXUTF(0x7FFFFFFF) 而**不是** MAXUNICODE ⇒ 代理对与
              // 0x110000 都合法（参考实测 ED A0 80 / F4 90 80 80）
              is_s(run(f, "return utf8.char(0xD800)"), 0, "\355\240\200") &&
              is_s(run(f, "return utf8.char(0x110000)"), 0, "\364\220\200\200") &&
              is_s(run(f, "return utf8.char()"), 0, "") &&
              is_s(run(f, "local ok, e = pcall(utf8.char, 0x80000000) return e"), 0,
                   "bad argument #1 to 'utf8.char' (value out of range)"));

    // V135d utf8.codepoint 的区间是**闭**的且含 j。
    // **这条也是修 bug 的回归**：上一版把开区间右端写成 j0（参考的 pose 还是
    // 1-based，照抄就吞掉最后一个字符）。参考实测 codepoint("ab",1,2) = 97,98。
    CHECK("V135d utf8.codepoint 闭区间含右端 [参考]",
          is_i(run(f, "return select('#', utf8.codepoint(\"ab\", 0, 1))"), 0, 2) &&
              is_i(run(f, "return utf8.codepoint(\"ab\", 0, 1)"), 1, 98) &&
              is_i(run(f, "return select('#', utf8.codepoint(\"ab\", 0, 0))"), 0, 1) &&
              is_i(run(f, "return select('#', utf8.codepoint(\"ab\", 1, 0))"), 0, 0) &&
              // j 的默认是**换算后的 i**（参考 `luaL_optinteger(L, 3, posi)`）
              is_i(run(f, "return select('#', utf8.codepoint(\"abc\", 0))"), 0, 1) &&
              // F4 90 80 80 = U+110000（**超出 MAXUNICODE**，strict 拒、lax 收）
              is_i(run(f, "return utf8.codepoint(\"\\244\\144\\128\\128\", 0, 3, true)"), 0,
                   0x110000) &&
              is_s(run(f, "local ok, e = pcall(utf8.codepoint, \"\\244\\144\\128\\128\") return e"),
                   0, "invalid UTF-8 code"));

    // V135e utf8.codes：让出的是 0-based 起点；**初值是 −1**（参考 0），
    // 且迭代器读的是**控制变量**（官方 utf8.lua:140 就手工调它）。
    // 参考实测：初值 0、f("ab",0)=1,97、f("ab",1)=2,98、f("ab",2)= 0 个值。
    // 注意 `select(2, utf8.codes(...))` 里的 2 是**方言的 0-based 第三个值**
    // （参考要写 3）——这条本身就是 git:AGENTS.md §6"跨侧语料别用跟着索引基变的形状"
    // 的一个实例，这里因为只跑本侧所以直接写方言档。
    CHECK("V135e utf8.codes 的初值 −1 与手工调迭代器 [参考]",
          is_i(run(f, "return select(2, utf8.codes(\"ab\"))"), 0, -1) &&
              is_i(run(f, "local f1 = utf8.codes(\"ab\") local p = f1(\"ab\", -1) return p"), 0, 0) &&
              is_i(run(f, "local f1 = utf8.codes(\"ab\") local p, c = f1(\"ab\", -1) return c"),
                   0, 97) &&
              is_i(run(f, "local f1 = utf8.codes(\"ab\") local p = f1(\"ab\", 0) return p"), 0, 1) &&
              is_i(run(f, "local f1 = utf8.codes(\"ab\") return select('#', f1(\"ab\", 1))"),
                   0, 0) &&
              is_s(run(f, "local s = \"\" for p, c in utf8.codes(\"a\\206\\177\") do "
                          "s = s .. p .. \":\" .. c .. \",\" end return s"),
                   0, "0:97,1:945,"));  // "aα"：α = CE B1 = U+03B1 = 945

    // V135f strict/lax 的分界：代理对与 >MAXUNICODE 在 strict 下是"位置失败"，
    // 而**失败位置是 0-based**（参考交回 1）。lax 收下来。
    CHECK("V135f utf8.len 的失败位置 0-based + lax 档 [参考]",
          is_s(run(f, "local a, b = utf8.len(\"\\237\\160\\128\") return tostring(a)"), 0, "nil") &&
              is_i(run(f, "local a, b = utf8.len(\"\\237\\160\\128\") return b"), 0, 0) &&
              is_i(run(f, "return utf8.len(\"\\237\\160\\128\", 0, -1, true)"), 0, 1) &&
              is_i(run(f, "return utf8.len(\"abc\\227def\") == nil and 1 or 0"), 0, 1) &&
              is_i(run(f, "local a, b = utf8.len(\"abc\\227def\") return b"), 0, 3));

    // V135g string.unpack 的"下一位置"= **已消费字节数**（DIALECT §2 明写
    // "0-based 偏移"）。参考实测：unpack("i4",pack("i4",7)) = 7,5 ⇒ 本侧 7,4；
    // unpack("i4i4",…) = 1,2,9 ⇒ 本侧 1,2,8；unpack("c2","abcd",3) = "cd",5
    // ⇒ 本侧 unpack("c2","abcd",2) = "cd",4。
    CHECK("V135g string.unpack 的下一位置是 0-based 偏移 [参考]",
          is_i(run(f, "return string.unpack(\"i4\", string.pack(\"i4\", 7))"), 0, 7) &&
              is_i(run(f, "local a, p = string.unpack(\"i4\", string.pack(\"i4\", 7)) return p"),
                   0, 4) &&
              is_i(run(f, "local a, b, p = string.unpack(\"i4i4\", string.pack(\"i4i4\", 1, 2)) return p"),
                   0, 8) &&
              is_s(run(f, "local s, p = string.unpack(\"c2\", \"abcd\", 2) return s .. \":\" .. p"),
                   0, "cd:4") &&
              is_i(run(f, "local v, p = string.unpack(\"i16\", string.pack(\"i16\", math.mininteger)) return p"),
                   0, 16) &&
              is_i(run(f, "return string.unpack(\"i16\", string.pack(\"i16\", math.mininteger))"),
                   0, INT64_C(-9223372036854775807) - 1));

    // V135h 参考的 str_pack 在进循环前压了一枚 nil 标记（lstrlib.c:1624），
    // 它落在 narg+1 ⇒ "少给实参"读到的是那枚 nil，文案是 **got nil**；
    // 而 fmt（#1）在标记之前，缺席仍是 "got no value"。两条都是实测。
    CHECK("V135h pack 的 nil 标记：缺实参报 got nil，缺 fmt 报 no value [参考]",
          is_s(run(f, "local ok, e = pcall(string.pack, \"i4\") return e"), 0,
               "bad argument #2 to 'string.pack' (number expected, got nil)") &&
              is_s(run(f, "local ok, e = pcall(string.pack, \"i4i4\", 1) return e"), 0,
                   "bad argument #3 to 'string.pack' (number expected, got nil)") &&
              is_s(run(f, "local ok, e = pcall(string.pack) return e"), 0,
                   "bad argument #1 to 'string.pack' (string expected, got no value)"));

    // V135i 两处"参考自己的坑"，都是实测：
    //   ① getnumlimit 的文案用 `%d` 吃 size_t ⇒ 只报低 32 位（-1486618625）；
    //   ② MAX_SIZE 是 LUA_MAXINTEGER(2^63−1) 而不是 ~(size_t)0 ⇒ 数字在
    //      18 位停住，且 packsize 的"结果太大"边界在 10 个 c922337203685477580。
    CHECK("V135i packsize 的 %d 截断与 MAX_SIZE = 2^63−1 [参考]",
          is_s(run(f, "local ok, e = pcall(string.packsize, \"i999999999999999999\") return e"),
               0, "integral size (-1486618625) out of limits [1,16]") &&
              is_i(run(f, "return string.packsize(string.rep(\"c922337203685477580\", 10))"),
                   0, 9223372036854775800LL) &&
              is_s(run(f, "local ok, e = pcall(string.packsize, "
                          "string.rep(\"c922337203685477580\", 11)) return e"), 0,
                   "bad argument #1 to 'string.packsize' (format result too large)"));

    // V135j 端序与符号扩展：'>' 反着写、i16 的负数填 0xFF（packint 的 neg 支）。
    // 参考实测：pack(">i4",1) = 00 00 00 01、#pack("i16",-1) = 16 全 FF。
    // 含 NUL 的期望值**只能在 Lua 侧比**（is_s 的 string_view 会在第一个 NUL
    // 处截断，见 V135c 的注释），所以这里断言的是"等于这串字节"这个布尔。
    CHECK("V135j pack 的端序与 16 字节符号扩展 [参考]",
          truthy(run(f, "return string.pack(\">i4\", 1) == \"\\000\\000\\000\\001\" and "
                        "string.pack(\"i4\", 1) == \"\\001\\000\\000\\000\" and "
                        "string.pack(\"I8\", 1) == \"\\001\\000\\000\\000\\000\\000\\000\\000\""),
                 0, true) &&
              is_i(run(f, "return #string.pack(\"i16\", -1)"), 0, 16) &&
              is_s(run(f, "return string.pack(\"i16\", -1)"), 0,
                   std::string(16, '\xff')) &&
              // **浮点的端序是另一处实现**（copy_with_endian 逐字节倒拷，
              // 而整数走 pack_int 自己的 islittle 分支）：只测整数就会给
              // "端序"这件事一个假信心 —— negctl 的 pack-endian-always-native
              // 第一版就是只被 packdiff 抓到、被这条单测漏掉。
              // 参考实测：pack(">f",1.0) = 3F 80 00 00、pack("<f",1.0) = 00 00 80 3F、
              // pack(">d",1.0) 首字节 3F 且长 8。
              truthy(run(f, "return string.pack(\">f\", 1.0) == \"\\063\\128\\000\\000\" and "
                            "string.pack(\"<f\", 1.0) == \"\\000\\000\\128\\063\" and "
                            "string.pack(\">d\", 1.0) ~= string.pack(\"<d\", 1.0) and "
                            "#string.pack(\">d\", 1.0) == 8 and "
                            "string.pack(\"n\", 1.0) == string.pack(\"<d\", 1.0)"),
                     0, true) &&
              truthy(run(f, "return string.unpack(\">f\", string.pack(\">f\", -2.5)) == -2.5 and "
                            "string.unpack(\">d\", string.pack(\">d\", -2.5)) == -2.5"),
                     0, true) &&
              is_i(run(f, "return string.unpack(\"i16\", string.rep(\"\\255\", 16))"), 0, -1) &&
              is_i(run(f, "local v, p = string.unpack(\"i16\", string.rep(\"\\255\", 16)) return p"),
                   0, 16) &&
              is_s(run(f, "local ok, e = pcall(string.unpack, \"i9\", "
                          "\"\\001\\000\\000\\000\\000\\000\\000\\000\\128\") return e"), 0,
                   "9-byte integer does not fit into Lua Integer"));

    // V135k 注册面：utf8 六个字段（含 charpattern 的**逐字节**内容——参考那个
    // 模式串里有真 NUL 与六个十六进制转义，写成字面量极易错），以及 string
    // 表里多了 pack/packsize/unpack。
    CHECK("V135k utf8 注册面与 charpattern 逐字节 [参考]",
          // **排序后**断言集合：pairs(utf8) 是哈希序而不是插入序，而本侧各库表的
          // 顺序与参考本就不同（git:docs/长程计划-M6收尾与M8.md §7 债-10），所以这里判"有哪些字段"，
          // 不判"以什么顺序被看到"。填表用 `o[n]` + `n = n + 1`（方言的 0-based
          // 数组），不是 `o[#o+1]`——后者是参考系写法，在本侧会跳过 0 号槽。
          is_s(run(f, "local o, n = {}, 0 for k in pairs(utf8) do o[n] = k n = n + 1 end "
                      "table.sort(o) return table.concat(o, \",\")"), 0,
               "char,charpattern,codepoint,codes,len,offset") &&
              is_s(run(f, "local o, n = {}, 0 for k in pairs(string) do o[n] = k n = n + 1 end "
                          "table.sort(o) return table.concat(o, \",\")"), 0,
                   "byte,char,dump,find,format,gmatch,gsub,len,lower,match,pack,"
                   "packsize,rep,reverse,sub,unpack,upper") &&
              // charpattern = "[\0-\x7F\xC2-\xFD][\x80-\xBF]*"，14 字节逐个钉
              is_s(run(f, "local o = \"\" for i = 0, #utf8.charpattern - 1 do "
                          "o = o .. utf8.charpattern:byte(i) .. \" \" end return o"), 0,
                   "91 0 45 127 194 45 253 93 91 128 45 191 93 42 ") &&
              truthy(run(f, "return require(\"utf8\") == utf8"), 0, true) &&
              // 字符串元表的 __index 让方法形式也可用（"abc":len() 那一族）
              is_i(run(f, "return (\"a\\206\\177\"):len()"), 0, 3));
  }

  // ---------- 参数报错里的类型名（luaL_typeerror，lauxlib.c:197） ----------
  // 两条规则同源不同规，必须分开钉：`__name` 与"light userdata"都只作用于
  // luaL_typeerror 这一条路，而 `type()` 走 luaL_typename，**两条都没有**。
  // 判据来源是参考的实测行为（errors.lua 的 "named objects (field '__name')" 块
  // 在 M8 会打这里），不是从本侧实现推的（git:AGENTS.md §8）。
  CHECK("V136a __name 进参数报错文案，且只在它是字符串时进",
        has_err(run(f, R"lua(
          local named = setmetatable({}, {__name = "Foo"})
          return string.rep(named)
        )lua"), "(string expected, got Foo)") &&
            // **反面对照**：没有 __name 必须回到 "table"。少了这一格，断言就退化成
            // "文案里出现了 Foo 以外的东西也算过"，甚至"一律拒绝"也过。
            has_err(run(f, "return string.rep({})"),
                    "(string expected, got table)") &&
            // __name 不是字符串 → 忽略（参考判 ttisstring，不是"存在就用"）
            has_err(run(f, R"lua(
              return string.rep(setmetatable({}, {__name = 42}))
            )lua"), "(string expected, got table)"));
  CHECK("V136b 轻 userdata：参数报错说 light userdata，type() 仍说 userdata",
        has_err(run(f, R"lua(
          local x = 1
          local cl = function () return x end
          return debug.setuservalue(debug.upvalueid(cl, 0), {})
        )lua"), "(userdata expected, got light userdata)") &&
            is_s(run(f, R"lua(
          local x = 1
          local cl = function () return x end
          return type(debug.upvalueid(cl, 0))
        )lua"), 0, "userdata") &&
            // 反面对照："light" 这个词不许漏到别的类型上
            has_err(run(f, "return debug.setuservalue(3, {})"),
                    "(userdata expected, got number)"));

  // V137 宿主异常边界的两支（负对照 extern-raise-converted-as-host-error /
  // extern-no-catch-all 的行为面）。**两支必须一起看**：只留前一支，"一切异常都
  // 当宿主错误"也能过；只留后一支，"什么都不转"也能过。
  g_ffi_vm = &f.vm;
  ffi::Extern(f.vm, "ffi_raise_through", &ffi_raise_through);
  ffi::Extern(f.vm, "ffi_foreign", &ffi_foreign);
  // ---- V138：严格模式的**预声明名单**（ADR-0011 §91-92）----
  // 这一组此前不存在，因为**机制本身没实现**：DIALECT §6 与 ADR-0011 都写着
  // "stdlib 预声明 / `arg` 在主 chunk 预声明"，而实测默认严格档下连 `print`
  // 都报 not declared（2026-11-02）。CLI 的默认档就是严格档 ⇒ shipped 的档位
  // 跑不了任何普通脚本，而 compat 档的 26 格差分全绿。
  {
    // 名单**从实际装上的全局推导**，所以这里不写任何字面量名单——写了就等于
    // 造出第二份可以漂移的真相（git:AGENTS.md §4"推导值不落盘"）。
    std::set<std::string> names;
    f.vm.collect_global_names(names);
    CHECK("V138a 名单非空且含 base 库的名字（推导，不是手写）",
          names.size() > 20 && names.count("print") == 1 &&
              names.count("pcall") == 1 && names.count("string") == 1);
    CHECK("V138b 名单里**没有**没装的名字（否则严格模式形同虚设）",
          names.count("definitely_not_a_global") == 0);
    CHECK("V138c 严格档 + 名单 ⇒ 普通脚本编得过、跑得对",
          truthy(run(f, "return print ~= nil", "v138c", true, &names), 0, true));
    CHECK("V138d 严格档 + 名单 ⇒ 名单外的名字仍然报错",
          has_err(run(f, "return nosuchname", "v138d", true, &names),
                  "not declared"));
    CHECK("V138e 名单**不放过赋值**（读写同一条判据）",
          has_err(run(f, "nosuchname = 1", "v138e", true, &names),
                  "not declared"));
    CHECK("V138f 名单不覆盖局部遮蔽（局部仍然优先，且不报错）",
          is_i(run(f, "local print = 7 return print", "v138f", true, &names),
               0, 7));
    CHECK("V138g `global` 语句与名单并存：声明过的自由名字可用",
          is_i(run(f, "global counter\ncounter = 3 return counter",
                   "v138g", true, &names), 0, 3));
    CHECK("V138h 没有名单时严格档退回旧行为（差分网的口径不受影响）",
          has_err(run(f, "return print", "v138h", true, nullptr),
                  "not declared"));
    // 名单必须**跟着开了哪些库**走。alias_flat 会把库字段复制成扁平全局，
    // 复制出来的名字因此也该免声明——这是"推导"而非"手写"的直接收益。
    CHECK("V138i 装配期之后新增的全局，重新推导就进名单",
          names.count("coroutine") == 1 && names.count("create") == 1);
  }
  CHECK("V137a 方言的 Raise 原样上抛（不被换成宿主异常文案）",
        has_err(run(f, "return ffi_raise_through(0)"), "raise 原样上抛") &&
        !has_err(run(f, "return ffi_raise_through(0)"), "host function"));
  // 外来异常被转成宿主异常之后是**一条正常的 Lua 错误**：pcall 接得住，所以
  // run() 本身成功，要验的是**返回的值**而不是 run 的错误。
  CHECK("V137b 外来异常转成宿主异常文案（带函数名，且 pcall 接得住）",
        is_s(run(f, "local ok, e = pcall(ffi_foreign, 0) return ok and 'yes' or e"),
             0, "error in host function 'ffi_foreign'"));
  // V137c 两次异常之后解释器必须还能用：错误位置仍取自**当前** chunk。
  // 脏帧的症状就是位置取自"最上面那帧"，于是指向别的函数/chunk。
  // （`nil.x` 不是合法语法，必须经由一个变量去索引。）
  {
    const auto r = run(f, "local t; return t.x", "v137c");
    CHECK("V137c 宿主异常之后错误位置仍正确（帧表没被脏）",
          has_err(r, "v137c:") && !has_err(r, "vmtest:"));
  }

  // ---- errerr：错误处理自己没栈了（"error in error handling"） ----
  {
    // 回归动机（M8 全门 errors.lua，2026-11-03）：`errerr` 原来是
    // `new_string` + `push`，而 `push` 又走 `ensure`，`ensure` 看到"额外区
    // 还要更多"再调 `errerr` ⇒ 三帧无限递归，合法程序直接 SIGSEGV：
    //   pcall(function() xpcall(loop, function (m) pcall(loop) end) end)
    // 参考侧正常收口：ERRERR 由**最内层** pcall 接住（`false, "error in
    // error handling"`），外层 msgh 继续跑完并返回 15。**msgh 必须恰好进一次**
    // ——数这个数是另一条独立判据：错误展开收栈时把保护点剪掉的话，ERRERR 会从
    // try_call 的 catch 块里再抛一次，msgh 于是被反复重入（实测 h7 形状连打十几
    // 行 `handler: find = nil`），而返回值**看起来仍然对**。
    auto r139 = run(f, R"(
      local hits = 0
      local function loop (x,y,z) return 1 + loop(x, y, z) end
      local ok, res, msg = pcall(function()
        local r, m = xpcall(loop, function (m)
          hits = hits + 1
          local r2, m2 = pcall(loop)
          assert(r2 == false and m2 == "error in error handling")
          return 15
        end)
        return r, m
      end)
      return ok, res, msg, hits
    )");
    CHECK("V139a 错误处理自己没栈：不崩，ERRERR 被最内层 pcall 接住",
          r139 && truthy(r139, 0, true) && truthy(r139, 1, false) &&
              is_i(r139, 2, 15));
    CHECK("V139b msgh 恰好进入一次（错误展开不许把保护点剪掉）",
          r139 && is_i(r139, 3, 1));
  }

  std::print("=== M5a vm: {}/{} ===\n", g_passed, g_total);
  return g_passed == g_total ? 0 : 1;
}
