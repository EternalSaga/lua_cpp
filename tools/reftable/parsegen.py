#!/usr/bin/env python3
"""parsegen — 语法/语义 fuzz 语料生成（确定性，输出 C <hexchunk> <hexsrc>）。

三层：
  1. 语义边界清单：goto/label（前跳/后跳/跳进 scope/重复标号/无标号/
     break 族）、const/close 属性、global 声明族（严格模式/collective/
     const/func/compat 上下文）、vararg 族（命名 vararg/外层使用）、
     多返回值上下文、前导括号歧义、深嵌套（C 栈溢出校准用）。
  2. 随机语法汤：关键字/运算符/括号混排，主攻解析错误消息。
  3. 合法风格片段：真实 Lua 程序形态（喂 OK 路径）。
约束：字符串字面量避免 "at line"/"on line" 字样（parsediff 行号映射的
已知碰撞面）。
"""
import random

CHUNK = b"=p".hex()

EDGES = [
    # goto/label
    b"goto l ::l::", b"::l:: goto l", b"goto l", b"::a:: ::a::",
    b"do ::l:: end goto l", b"do goto l end ::l::",
    b"goto l local x = 1 ::l::", b"local x goto l x = 1 ::l::",
    b"::l:: local x goto l",  # 后跳不进入 scope：合法
    b"do local x ::l:: end goto l", b"for i=1,2 do goto l end ::l::",
    b"while true do break end", b"break", b"while true do do break end end",
    b"for i=1,2 do break end", b"repeat break until true",
    b"while true do ::break:: break end",  # brkn 撞名 quirk
    b"while true do goto break end", b"goto break",
    b"do goto l local y=1 ::l:: end",  # 跳进 y scope
    b"for a=1,2 do ::l:: end goto l",
    b"local t do local x = 1 goto l end ::l::",
    # const/close/属性
    b"local <const> x = 1 x = 2", b"local <const> x = 1 y = x",
    b"local x <const> = 1; x = 2", b"local <const> x = 1",
    b"local <close> a, <close> b = f()",  # multiple to-be-closed
    b"local <close> a = f()", b"local <c> x = 1",  # unknown attribute
    b"local <const> x = 1 return function() x = 2 end",  # upval const
    b"for i=1,2 do i = 5 end",  # 控制变量 const
    b"function f(...r) r = 1 end",  # 命名 vararg 只读
    b"local <const> x = 1; local <const> y = 2; x = y",
    # global 声明族
    b"global x = 1", b"global x", b"global *", b"global * x = 1",
    b"global x = 1 print(y)", b"global * print(y)",
    b"global <const> x = 1 x = 2", b"global <close> x = 1",
    b"global function f() end f()", b"global f = function() end",
    b"global x = 1 global x = 2",  # 重复声明（运行期才报）
    b"global _ENV = 1", b"global _ENV = 1 print(x)",
    b"local _ENV = {} print(x)", b"global x = 1 local x = 2 x = 3",
    b"global x = 1 function f() y = 1 end",  # 严格模式跨函数
    b"global x = 1 function f() x = 2 end",
    b"global a, b = 1", b"global a, b = 1, 2", b"global a, b",
    b"global = 5", b"global global = 1", b"local global = 1",
    b"global x = 1 global = 2",  # compat：global 作名字
    b"global <const> a, b = 1, 2 b = 3",
    b"global x", b"global x = 1; x = 2",
    # vararg
    b"return ...", b"function f() return ... end",
    b"function f(...) return ... end",
    b"function f(...r) return r[1], ... end",
    b"function f(a, ...) end", b"function f(..., a) end",
    b"function f(a, ...b, c) end",
    # 多返回值/括号/前导括号
    b"f(g())", b"f(g(), 1)", b"local a, b = f()", b"a = (f())",
    b"a = b\n(f)()", b"a = b\n;(f)()", b"return f()",
    b"local t = {(f())}", b"local t = {f()}", b"t = {(1)(2)}",
    # 语法错误面
    b"a = ", b"=", b"if then end", b"if x then", b"for do end",
    b"function end", b"local = 1", b"local 1", b"return return",
    b"return 1 return 2", b"x = 1 + * 2", b"t = {1,,2}", b"t = [1]",
    b"repeat until", b"while do end", b"do end end", b"::", b":: x",
    b"a.b.c = 1", b"a.b.c", b"(a) = 1", b"1 = a", b"f() = 1",
    b"goto", b"break break", b"local x <const>",
    b"x = 1 +", b"end", b"else", b"elseif x then end",
    b"t[1", b"f((", b"{", b"'", b"--[[",
    b"if x then y = 1 else z = 2",  # 缺 end（check_match 跨行）
    b"function f(\n1", b"local t = {\n[1] = 2,\n[3]]",
    b"do\n::l::\ngoto l\n",
    b"while\ntrue\ndo\nbreak\nend\n::l::\ngoto l",
    # 深嵌套（C 栈溢出校准）
    b"(" * 150 + b"1" + b")" * 150,
    b"(" * 250 + b"1" + b")" * 250,
    b"-" * 300 + b"1",
    # 括号嵌套边界扫描（校准 enterlevel 起点差）
    b"(" * 100 + b"1" + b")" * 100,
    b"(" * 120 + b"1" + b")" * 120,
    b"(" * 130 + b"1" + b")" * 130,
    b"(" * 140 + b"1" + b")" * 140,
    b"(" * 145 + b"1" + b")" * 145,
    b"(" * 160 + b"1" + b")" * 160,
    b"(" * 180 + b"1" + b")" * 180,
    b"(" * 190 + b"1" + b")" * 190,
    b"(" * 195 + b"1" + b")" * 195,
    b"(" * 197 + b"1" + b")" * 197,
    b"(" * 198 + b"1" + b")" * 198,
    b"(" * 199 + b"1" + b")" * 199,
    # 函数内嵌套（nCcalls 起点不同的路径探测）
    b"function f() return " + b"(" * 195 + b"1" + b")" * 195 + b" end",
    b"function f() return " + b"(" * 197 + b"1" + b")" * 197 + b" end",
    b"do do do " + b"(" * 190 + b"1" + b")" * 190 + b" end end end",
    b"t = {" + b"1," * 500 + b"}",
    b"local " + b",".join(b"x%d" % i for i in range(150)) + b" = 1",
    b"local " + b",".join(b"y%d" % i for i in range(250)) + b" = 1",
    b"function f(" + b",".join(b"a%d" % i for i in range(250)) + b") end",
    b"do " * 60 + b"x = 1" + b" end" * 60,
    b"goto " + b"a" * 300,
    b"::" + b"b" * 300 + b"::",
]


def soup(rnd: random.Random) -> bytes:
    toks = [b"local", b"global", b"function", b"end", b"if", b"then",
            b"for", b"in", b"while", b"repeat", b"until", b"return",
            b"break", b"goto", b"::", b"do", b"else", b"elseif", b"nil",
            b"true", b"false", b"not", b"and", b"or", b"x", b"y", b"f",
            b"1", b"2.5", b"'s'", b'"t"', b"...", b"..", b"=", b"==",
            b"<", b"<<", b">", b">>", b"~=", b"<=", b">=", b"+", b"-",
            b"*", b"/", b"//", b"%", b"^", b"#", b"~", b"&", b"|",
            b"(", b")", b"{", b"}", b"[", b"]", b";", b",", b":", b".",
            b"<const>", b"<close>", b"\n", b" ", b"\\"]
    n = rnd.randrange(1, 25)
    return b" ".join(rnd.choice(toks) for _ in range(n))


def validish(rnd: random.Random) -> bytes:
    tmpl = [
        lambda: b"local x = %d\n" % rnd.randrange(100),
        lambda: b"global g%d = %d\n" % (rnd.randrange(10), rnd.randrange(9)),
        lambda: b"function f%d(a, b, ...) return a + b end\n" % rnd.randrange(9),
        lambda: b"for i = 1, %d do if i %% 2 == 0 then ::c%d:: print(i) end end\n" % (rnd.randrange(9), rnd.randrange(9)),
        lambda: b"while x do x = x - 1 end\n",
        lambda: b"repeat local y = %d until y > 0\n" % rnd.randrange(9),
        lambda: b"local t = {1, [2] = 3, x = 4, f()}\n",
        lambda: b"do local <const> k = %d end\n" % rnd.randrange(9),
        lambda: b"local a, b = (g()), h(1, 2)\n",
        lambda: b"if a then elseif b then else end\n",
        lambda: b"::l%d:: goto l%d\n" % (rnd.randrange(9), rnd.randrange(9)),
        lambda: b"local function rec%d(n) return n > 0 and rec%d(n-1) end\n" % (rnd.randrange(9), rnd.randrange(9)),
        lambda: b"global function gf%d() return ... end\n" % rnd.randrange(9),
        lambda: b"obj:method{1,2}:chain'x'\n",
        lambda: b"local s = 'a' .. b .. 'c'\n",
        lambda: b"t[k] = -x // 2 ^ %d %% y\n" % rnd.randrange(9),
        lambda: b"local u = {a = {[1] = f(g(h(1))))}}\n",
        lambda: b"for _, v in ipairs(t) do print(v) end\n",
    ]
    return b"".join(rnd.choice(tmpl)() for _ in range(rnd.randrange(1, 8)))


def gen(seed: int, n_soup: int) -> list[str]:
    rnd = random.Random(seed)
    out = [f"C {CHUNK} {s.hex()}" for s in EDGES]
    for _ in range(n_soup):
        out.append(f"C {CHUNK} {soup(rnd).hex()}")
    for _ in range(n_soup // 3):
        out.append(f"C {CHUNK} {validish(rnd).hex()}")
    return out


if __name__ == "__main__":
    import argparse
    import sys
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, default=31)
    ap.add_argument("--n", type=int, default=1200)
    a = ap.parse_args()
    sys.stdout.write("\n".join(gen(a.seed, a.n)) + "\n")
