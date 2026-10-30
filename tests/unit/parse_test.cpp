// M3b 解析器单元测试：钉住 AST 形状与解析期语义检查（parsediff 已对参考
// 验证），供 M4 codegen 与后续重构作无参考回归。
#include <print>
#include <string>
#include <string_view>

import lua.ast;
import lua.parse;

static int g_total = 0, g_passed = 0;
#define CHECK(name, cond)                                      \
  do {                                                         \
    ++g_total;                                                 \
    if (cond) { ++g_passed; std::print("  PASS {}\n", name); } \
    else std::print("  FAIL {}\n", name);                      \
  } while (0)

using namespace lua;

struct ParseResult {
  bool ok = false;
  ast::Chunk* chunk = nullptr;
  std::string body;  // 错误体（不含 chunk:line: 前缀）
  std::int64_t line = -999;
};

static ast::Arena g_arena;
static ParseResult run(std::string_view src) {
  parse::Parser p(src, "=t", g_arena);
  auto r = p.parse_chunk();
  if (r) return {/*ok=*/true, *r, {}, 0};
  return {/*ok=*/false, nullptr, r.error().body, r.error().line};
}

int main() {
  std::print("== M3b parse ==\n");

  // P1: AST 形状（sexp 快照）
  {
    ast::Arena a;
    parse::Parser p("local t = {1, x = 2} t.x = f(t[1])", "=t", a);
    auto c = p.parse_chunk();
    std::string sexp;
    if (c) {
      ast::Printer pr;
      sexp = pr.to_sexp(**c);
    }
    CHECK("P1a 构造+赋值 sexp",
          c && sexp ==
                   "(chunk :vararg (do (local (t) (table (list 1) (rec "
                   "\"x\" 2))) (assign (targets (index (t) \"x\")) (values "
                   "(call (f) (index (t) 1))))))");
  }
  {
    ast::Arena a;
    parse::Parser p("a = (f())", "=t", a);
    auto c = p.parse_chunk();
    bool paren = false;
    if (c) {
      auto* as = static_cast<ast::AssignStmt*>((*c)->body->stats[0]);
      paren = as->exprs[0]->kind == ast::Kind::Paren;  // 截断决策留给 M4
    }
    CHECK("P1b Paren 节点保留（多返回值截断推迟 M4）", paren);
  }

  // P2: goto/label/break
  CHECK("P2a 前向 goto 合法", run("goto l ::l::").ok);
  CHECK("P2b 无标号",
        run("goto l").body == "no visible label 'l' for <goto> at line 0");
  CHECK("P2c 跳进局部 scope（label 非块尾）",
        run("do goto l local y = 1 ::l:: x = 2 end").body ==
            "<goto l> at line 0 jumps into the scope of 'y'");
  CHECK("P2d 块尾 label 的 last-optimization（局部已出 scope）",
        run("do goto l local y = 1 ::l:: end").ok);
  CHECK("P2d2 跨块 goto 不可见（label 块级）",
        run("goto l for i = 1, 2 do ::l:: end").body ==
            "no visible label 'l' for <goto> at line 0");
  CHECK("P2e 后跳不进入 scope（合法）", run("::l:: local x goto l").ok);
  CHECK("P2f 重复标号",
        run("::a:: ::a::").body == "label 'a' already defined on line 0");
  CHECK("P2g break outside loop",
        run("break").body == "break outside loop near 'break'");
  CHECK("P2h break 出嵌套块", run("while true do do break end end").ok);
  CHECK("P2i goto break 写不出来（break 保留字）",
        run("while true do goto break end").body ==
            "<name> expected near 'break'");
  CHECK("P2j ::break:: 撞保留字",
        run("while true do ::break:: end").body ==
            "<name> expected near 'break'");

  // P3: 属性与只读
  CHECK("P3a local const 赋值",
        run("local <const> x = 1 x = 2").body ==
            "attempt to assign to const variable 'x'");
  CHECK("P3b 闭包捕获 const 赋值",
        run("local <const> x = 1 return function() x = 2 end").body ==
            "attempt to assign to const variable 'x'");
  CHECK("P3c for 控制变量只读",
        run("for i=1,2 do i = 5 end").body ==
            "attempt to assign to const variable 'i'");
  CHECK("P3d 命名 vararg 只读",
        run("function f(...r) r = 1 end").body ==
            "attempt to assign to const variable 'r'");
  CHECK("P3e 多重 to-be-closed（逐变量属性在名后）",
        run("local a <close>, b <close> = f(), g()").body ==
            "multiple to-be-closed variables in local list");
  CHECK("P3e2 前缀属性不能逐变量重复",
        run("local <close> a, <close> b = f()").body ==
            "<name> expected near '<'");
  CHECK("P3f 未知属性", run("local <c> x = 1").body == "unknown attribute 'c'");
  CHECK("P3g global 不能 close",
        run("global <close> x = 1").body ==
            "global variables cannot be to-be-closed");
  CHECK("P3h global const 赋值",
        run("global <const> x = 1 x = 2").body ==
            "attempt to assign to const variable 'x'");
  CHECK("P3i global const 前缀覆盖后列变量",
        run("global <const> a, b = 1, 2 b = 3").body ==
            "attempt to assign to const variable 'b'");
  CHECK("P3j const 全局的字段赋值合法（ro 不传播）",
        run("global <const> x = {} x.y = 1").ok);

  // P4: global 严格模式
  CHECK("P4a 未声明（严格模式激活后，print 本身未声明）",
        run("global x = 1 print(y)").body ==
            "variable 'print' not declared");
  CHECK("P4a2 collective 下全部名字视为已声明",
        run("global * local print = print print(y)").ok);
  CHECK("P4a3 具名声明激活严格模式",
        run("global print print(y)").body == "variable 'y' not declared");
  CHECK("P4b collective 覆盖", run("global * print(y)").ok);
  CHECK("P4c 声明前使用不报错（preambular）", run("print(z) global z = 1").ok);
  CHECK("P4d 严格模式跨函数（funcname 本身先未声明）",
        run("global x = 1 function f() y = 1 end").body ==
            "variable 'f' not declared");
  CHECK("P4e _ENV 被 global 声明",
        run("global _ENV global * print(x)").body ==
            "_ENV is global when accessing variable 'print'");
  CHECK("P4f local _ENV 合法遮蔽", run("local _ENV = {} print(x)").ok);
  CHECK("P4g global 作普通名字（compat）", run("global = 5").ok);
  CHECK("P4h global 作局部名", run("local global = 1").ok);
  CHECK("P4i global function 递归可见", run("global function f() f() end").ok);

  // P5: vararg
  CHECK("P5a 主 chunk ...", run("return ...").ok);
  CHECK("P5b 非 vararg 函数",
        run("function f() return ... end").body ==
            "cannot use '...' outside a vararg function near '...'");
  CHECK("P5c 命名 vararg", run("function f(...r) return r[1], ... end").ok);
  CHECK("P5d vararg 后带参", run("function f(..., a) end").body ==
                                 "')' expected near ','");

  // P6: MAXVARS（explist 消费完才 adjust → near <eof>）
  {
    std::string s = "local ";
    for (int i = 0; i < 201; i++)
      s += "x" + std::to_string(i) + (i < 200 ? "," : "");
    s += " = 1";
    auto r = run(s);
    CHECK("P6a 201 局部（主 chunk）",
          !r.ok && r.body == "too many local variables (limit is 200) in main "
                             "function near <eof>");
    auto r2 = run("function f() " + s + " end");
    CHECK("P6b 201 局部（函数内，行 0-based）",
          !r2.ok && r2.body == "too many local variables (limit is 200) in "
                               "function at line 0 near 'end'");
  }

  // P7: check_match 跨行/同行
  CHECK("P7a 缺 end（跨行提示）",
        run("if x then\ny = 1\n").body ==
            "'end' expected (to close 'if' at line 0) near <eof>");
  CHECK("P7b 缺 end（同行简式）",
        run("if x then y = 1 else z = 2").body == "'end' expected near <eof>");

  // P8: C 栈溢出（luaG_runerror 通道：line=-1 哨兵，无前缀）
  {
    auto r = run(std::string(300, '(') + "1" + std::string(300, ')'));
    CHECK("P8 C stack overflow",
          !r.ok && r.line == -1 && r.body == "C stack overflow");
  }

  // P9: arena reset 复用（平凡析构节点）
  {
    ast::Arena a(1024);  // 小块：强制多次 grow
    bool all_ok = true;
    for (int i = 0; i < 50; i++) {
      parse::Parser p("local x = 1 return {a=1,b=x}", "=t", a);
      auto c = p.parse_chunk();
      all_ok = all_ok && static_cast<bool>(c);
      a.reset();
    }
    CHECK("P9 arena grow + reset 复用", all_ok);
  }

  // P10: loadfile_semantics（luaL_loadfilex 的 skipcomment：BOM + shebang，
  // 行号必须保留——参考往读缓冲补一个 '\n'，lauxlib.c:838）
  {
    auto lf = [](std::string s) { parse::loadfile_semantics(s); return s; };
    CHECK("P10a shebang 跳过且保留换行", lf("#!/x\nreturn 1\n") == "\nreturn 1\n");
    CHECK("P10b shebang 无换行", lf("#!/x") == "\n");
    CHECK("P10c BOM 剥离", lf("\xEF\xBB\xBFreturn 1") == "return 1");
    CHECK("P10d BOM + shebang", lf("\xEF\xBB\xBF#!/x\nreturn 1") == "\nreturn 1");
    CHECK("P10e 普通源不动", lf("return 1\n") == "return 1\n");
    CHECK("P10f 非首字符的 # 不管", lf("x = 1\n#y\n") == "x = 1\n#y\n");
    // 行号保真：shebang 后的第 3 物理行报错，方言 0-based 应为 2
    const std::string src = lf("#!/x\nlocal a = 1\nlocal b = @\n");
    const ParseResult r = run(src);
    CHECK("P10g shebang 后行号保真", !r.ok && r.line == 2);
  }

  std::print("=== M3b parse: {}/{} ===\n", g_passed, g_total);
  return g_passed == g_total ? 0 : 1;
}
