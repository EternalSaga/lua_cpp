#!/usr/bin/env python3
"""lexgen — 词法 fuzz 语料生成（确定性，输出 C <hexchunk> <hexsrc> 行）。

三层语料：
  1. 手写边界清单：长括号各层级/未闭合、\r\n 与 \n\r、全部转义族（含
     非法）、数字全形态（含 malformed）、`global` 作名字（compat 模式）、
     控制字符/高位字节/NUL 字节、near 文本的 NUL 截断。
  2. 随机 token 汤：合法与非法混杂，主攻错误路径的消息渲染。
  3. 结构合法片段：真实风格的 Lua 代码（给 OK 路径喂饱）。
"""
import random

CHUNK = "lexgen".encode().hex()

EDGES = [
    b"", b" ", b"\n", b"\r", b"\r\n", b"\n\r", b"\n\n\r\r\n\n",
    b"--", b"-- x", b"--\n", b"--[=x", b"--[==]", b"--[[", b"--[[ x",
    b"--[==[ x ]==]", b"--[==[ x ]==", b"--[[ --]]", b"--[=[ ]] ]=]",
    b"[[]]", b"[==[[]]==]", b"[=[", b"[==", b"[=x", b"[", b"[=]",
    b"[[\r\n]]", b"[==[\r\n]==]", b"[[a\nb\r\nc\nd]]",
    b'"a"', b"'a'", b'"', b'"a', b'"a\nb"', b'"\\', b'"\\n"', b'"\\z\n\n x"',
    b'"\\x41"', b'"\\x4"', b'"\\xg"', b'"\\u{}"', b'"\\u{41}"', b'"\\u{123}"',
    b'"\\u{7FF}"', b'"\\u{FFFF}"', b'"\\u{10FFFF}"', b'"\\u{7FFFFFFF}"',
    b'"\\u{7FFFFFFFF}"', b'"\\u{41"', b'"\\u 41}"', b'"\\u{g}"',
    b'"\\123"', b'"\\255"', b'"\\256"', b'"\\999"', b'"\\9999"', b'"\\q"',
    b'"\\0"', b'"a\\0b"', b'"\\x00"', b'"\\z"', b'"\\z x"', b'"\\\n"',
    b'"\\\r\n"', b'"\\\\"', b'"\\""', b'"\\\'"',
    b"0", b"1", b"3.5", b".5", b"3.", b"0x", b"0XA", b"0x1p4", b"0x1.8p1",
    b"0x1.8p+1", b"0x1.8p-1", b"1e10", b"1E+10", b"1e-10", b"1e", b"1e+",
    b"12abc", b"0xg", b".e2", b"0b101", b"1..2", b"1...", b"1.2.3",
    b"9223372036854775807", b"9223372036854775808", b"-9223372036854775808",
    b"0xFFFFFFFFFFFFFFFF", b"0x10000000000000000", b"1e400", b"0x1p1024",
    b"00", b"007", b".0", b"0.0", b"1_000", b"0x.8p1", b"00x5",
    b"global", b"global x", b"local global", b"globalfunction",
    b"and or not", b"true false nil", b"goto continue", b"break",
    b"a", b"a_b9", b"_", b"__abc", b"\xc3\xa9", b"\xff", b"\x01", b"\x00",
    b"a\x00b", b"~", b"~=", b"<<", b">>", b"<", b">", b"<=", b">=",
    b"::", b":", b"...", b"..", b".", b"//", b"/", b"==", b"=",
    b"[[", b"]]", b"]==]", b"[==]", b"&&", b"||", b"%%", b"$$",
    b"t[1]", b"f(2)", b"{x=1}", b"a..b", b"#a", b"-1", b"a--b",
    b"local x = [[multi\nline]] -- trailing\nreturn x  --[==[c]==]",
    b'function f(a,...) local t={} for i,v in ipairs{...} do t[i]=v end return #t end',
    b"for i=1,10,2 do if i%2==0 then print(i) elseif i>7 then break end end",
    b"while true do ::l:: if x then goto l end end",
    b"repeat x = x - 1 until x <= 0",
    b"local a, b = f(g(1), 2), (h(3))",
    b"return function() return function() return 1 end end",
    b"t['k'] = v; t.k = v; t[1] = 2;",
    b"local function f() end; global g = 1",
    b"print'x'print'y'",
    b'x = "%d%%"',
    b"--[[\n\n\n]]1",
    b'[[a"]]b',
]


def soup(rnd: random.Random) -> bytes:
    alpha = (b"abzAZ_09 \t\n\r=<>~:./\\'\"[]{}()*#%+-^&*,;!\x00\xff"
             b"xuEXeE")
    n = rnd.randrange(1, 40)
    return bytes(rnd.choice(alpha) for _ in range(n))


def validish(rnd: random.Random) -> bytes:
    """结构合法的真实风格片段（喂 OK 路径）。"""
    tmpl = [
        lambda: b"local x = %d\n" % rnd.randrange(100),
        lambda: b"y = %.3f\n" % (rnd.random() * 100),
        lambda: b"z = 0x%x\n" % rnd.randrange(1 << 20),
        lambda: b"s = 'q%q'\n".replace(b"%q", b"ab"),
        lambda: b"t = {1, 2, k = %d}\n" % rnd.randrange(100),
        lambda: b"print(x + y)\n",
        lambda: b"if x then end\n",
        lambda: b"for i = 1, %d do end\n" % rnd.randrange(100),
        lambda: b"function f(a, b) return a .. b end\n",
        lambda: b"::l%d::\n" % rnd.randrange(100),
        lambda: b"--[[ c%d ]]\n" % rnd.randrange(100),
        lambda: b"--[==[ c%d ]==]\n" % rnd.randrange(100),
        lambda: b"u = [[\n%d\n]]\n" % rnd.randrange(100),
        lambda: b"while x < %d do x = x + 1 end\n" % rnd.randrange(100),
        lambda: b"repeat until %d > 0\n" % rnd.randrange(100),
        lambda: b"local a, b = (f()), g(%d)\n" % rnd.randrange(100),
        lambda: b"x = #t %% %d\n" % rnd.randrange(100),
        lambda: b"t[k] = -%d // 2 ^ %d\n" % (rnd.randrange(100), rnd.randrange(10)),
        lambda: b'w = "\\x%02x\\u{%x}"\n' % (rnd.randrange(256), rnd.randrange(1 << 20)),
        lambda: b"v = 'a\\z\n   b%d'\n" % rnd.randrange(100),
    ]
    return b"".join(rnd.choice(tmpl)() for _ in range(rnd.randrange(1, 7)))


def gen(seed: int, n_soup: int) -> list[str]:
    rnd = random.Random(seed)
    out = []
    for s in EDGES:
        out.append(f"C {CHUNK} {s.hex()}")
    for _ in range(n_soup):
        out.append(f"C {CHUNK} {soup(rnd).hex()}")
    for _ in range(n_soup // 4):
        out.append(f"C {CHUNK} {validish(rnd).hex()}")
    return out


if __name__ == "__main__":
    import argparse
    import sys
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, default=11)
    ap.add_argument("--n", type=int, default=1500)
    a = ap.parse_args()
    sys.stdout.write("\n".join(gen(a.seed, a.n)) + "\n")
