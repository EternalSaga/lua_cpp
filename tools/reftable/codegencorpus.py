#!/usr/bin/env python3
"""codegen 语料生成器（第七张网 codediff 专用）：只产**合法**程序。

两类：
  * TEMPLATES——手写边缘案例（折叠边界、kcache 去重、abslineinfo/iwthabs
    触发器、TBC/CLOSE 交换、ERRNNIL、GETI/GETFIELD 键类、tailcall、
    多返回值、vararg 命名/隐藏、goto+break、40/41 字符串、整数边界…）；
  * 随机程序——全运算符/控制流/闭包/构造器组合 + 行结构扰动。

用法：codegencorpus.py --seed S --n N --out DIR
"""
import argparse
import os
import random

GLOBALS = ["g0", "g1", "g2", "g3", "g4"]
FIELDS = ["x", "y", "longfieldname", "z", "_w"]
ITERATORS = ["pairs", "ipairs", "next"]

INTS = ["0", "1", "2", "3", "-1", "-2", "127", "128", "-128", "-129",
        "255", "256", "257", "32767", "32768", "-32768", "-32769",
        "65535", "8388607", "2147483647", "4294967296",
        "9223372036854775807", "-9223372036854775808",
        "0x10", "0Xff", "0x7fffffffffffffff", "0x8000000000000000",
        "1e17", "1.0e18"]
FLT = ["0.0", "-0.0", "1.0", "1.5", "2.5", "-3.25", "0.5", "1e3", "3e5",
       "1e300", "1e-300", "1e308", "0x1p4", "0x1.8p1", "0x1.fffffffffffffp1023",
       ".5", "2.", "1e400", "-1e400"]
STR = ['"a"', '"hello"', '"x y"', '"\\n"', '"\\t"', '"\\""', "'q'",
       '"\\200"', '"\\z   \\n"', '"tab\\tend"', '[[raw]]', '[[\nmulti\nline]]',
       '[==[==]==]', '"%d"', '"\\u{41}"', '""',
       '"' + "s" * 40 + '"', '"' + "s" * 41 + '"', '[[t]]']
BINOPS = ["+", "-", "*", "/", "//", "%", "^", "&", "|", "~", "<<", ">>",
          "..", "==", "~=", "<", "<=", ">", ">=", "and", "or"]
UNOPS = ["-", "#", "~", "not "]


class G:
    def __init__(self, rng):
        self.rng = rng
        self.scopes = [[]]  # 每函数层的局部名
        self.consts = set()  # for 控制变量（RDKCONST，禁赋值）
        self.in_loop = 0
        self.vararg = [True]  # 主 chunk 是 vararg
        self.n = 0

    def locals(self):
        return self.scopes[-1]

    def mutables(self):
        return [v for v in self.scopes[-1] if v not in self.consts]

    def fresh(self, p="v"):
        self.n += 1
        name = f"{p}{self.n}"
        self.scopes[-1].append(name)
        return name

    # ---------- 表达式 ----------
    def atom(self):
        r = self.rng
        k = r.randrange(12)
        if k < 3:
            return r.choice(INTS)
        if k < 5:
            return r.choice(FLT)
        if k < 7:
            return r.choice(STR)
        if k == 7:
            return r.choice(["true", "false", "nil"])
        if k == 8 and self.locals():
            return r.choice(self.locals())
        if k == 9:
            return r.choice(GLOBALS)
        if k == 10 and self.vararg[-1]:
            return "..."
        return r.choice(INTS)

    def funcdef(self, d=0, ret=True):
        """params + body（新作用域；循环上下文在函数内重置）"""
        ps = self.params()
        saved_loop = self.in_loop
        self.in_loop = 0
        body = self.block(d + 1, ret=ret)
        self.in_loop = saved_loop
        self.scopes.pop()
        self.vararg.pop()
        return ps, body

    def expr(self, d=0):
        r = self.rng
        if d > 3:
            return self.atom()
        k = r.randrange(16)
        if k == 0:
            return self.atom()
        if k == 1:
            return f"({self.expr(d + 1)})"
        if k == 2:
            op, sub = r.choice(UNOPS), self.expr(d + 1)
            if op == "-" and sub.startswith("-"):
                op = "- "  # 防 "--" 注释粘连
            return f"{op}{sub}"
        if k == 3:
            op = r.choice(BINOPS)
            nl = "\n" if r.random() < 0.12 else " "
            return f"{self.expr(d + 1)} {op}{nl}{self.expr(d + 1)}"
        if k == 4:
            return self.table(d)
        if k == 5:
            return f"{r.choice(GLOBALS)}({self.args(d)})"
        if k == 6 and self.locals():
            return f"{r.choice(self.locals())}[ {self.expr(d + 1)} ]"
        if k == 7 and self.locals():
            return f"{r.choice(self.locals())}.{r.choice(FIELDS)}"
        if k == 8 and self.locals():
            return f"{r.choice(self.locals())}:{r.choice(FIELDS)}({self.args(d)})"
        if k == 9:
            ps, body = self.funcdef(d + 1, ret=True)
            return f"function({ps}) {body} end"
        if k == 10:
            return f"#{self.expr(d + 1)}"
        if k == 11:
            return f"({self.expr(d + 1)}) {r.choice(BINOPS)} ({self.expr(d + 1)})"
        return self.atom()

    def args(self, d=0):
        r = self.rng
        n = r.randrange(4)
        out = [self.expr(d + 1) for _ in range(n)]
        # "..." 只允许出现在唯一/尾位实参
        for i in range(len(out) - 1):
            if out[i].strip() == "...":
                out[i] = r.choice(INTS)
        if n and r.random() < 0.3:
            out[-1] = f"{r.choice(GLOBALS)}()"  # 尾位多返回值
        return ", ".join(out)

    def params(self):
        r = self.rng
        n = r.randrange(3)
        names = []
        for _ in range(n):
            self.n += 1
            names.append(f"p{self.n}")
        has_var = False
        if r.random() < 0.4:
            has_var = True
        self.scopes.append(list(names))  # "..." 不是名字，不进作用域
        self.vararg.append(has_var)
        return ", ".join(names + (["..."] if has_var else []))

    def table(self, d=0):
        r = self.rng
        items = []
        for _ in range(r.randrange(6)):
            k = r.randrange(5)
            if k == 0:
                items.append(f"{r.choice(FIELDS)} = {self.expr(d + 1)}")
            elif k == 1:
                # 两侧留空格：防 "[[..]]" 长串与索引括号粘连
                items.append(f"[ {self.expr(d + 1)} ] = {self.expr(d + 1)}")
            elif k == 2 and r.random() < 0.5:
                items.append(f"{r.choice(GLOBALS)}()")
            else:
                items.append(self.expr(d + 1))
        sep = r.choice([", ", ",\n", ", "])
        return "{" + sep.join(items) + (
            "," if items and r.random() < 0.2 else "") + "}"

    # ---------- 语句 ----------
    def loopbody(self, d=0):
        self.in_loop += 1
        b = self.block(d + 1)
        self.in_loop -= 1
        return b

    def stat(self, d=0):
        r = self.rng
        k = r.randrange(20)
        if k < 3:  # local 声明
            n = r.randrange(1, 4)
            names = [self.fresh() for _ in range(n)]
            if r.random() < 0.75:
                vals = [self.expr(d + 1) for _ in range(r.randrange(1, n + 2))]
                return f"local {', '.join(names)} = {', '.join(vals)}"
            return f"local {', '.join(names)}"
        if k < 5:  # 赋值
            n = r.randrange(1, 3)
            tgts = []
            for _ in range(n):
                if self.locals() and r.random() < 0.4:
                    tgts.append(f"{r.choice(self.locals())}[ {self.expr(d + 2)} ]")
                elif r.random() < 0.5:
                    tgts.append(r.choice(GLOBALS))
                elif self.mutables():
                    tgts.append(r.choice(self.mutables()))
                else:
                    tgts.append(r.choice(GLOBALS))
            vals = [self.expr(d + 1) for _ in range(r.randrange(1, n + 2))]
            return f"{', '.join(tgts)} = {', '.join(vals)}"
        if k < 7:  # 调用语句
            return f"{r.choice(GLOBALS)}({self.args(d)})"
        if k < 9:  # if
            out = f"if {self.expr(d + 1)} then {self.block(d + 1)}"
            if r.random() < 0.4:
                out += f" elseif {self.expr(d + 1)} then {self.block(d + 1)}"
            if r.random() < 0.5:
                out += f" else {self.block(d + 1)}"
            return out + " end"
        if k < 10:  # while
            brk = "break " if (r.random() < 0.5) else ""
            return f"while {self.expr(d + 1)} do {brk}{self.loopbody(d)} end"
        if k < 11:  # repeat
            return f"repeat {self.loopbody(d)} until {self.expr(d + 1)}"
        if k < 13:  # 数值 for（控制变量 RDKCONST）
            step = f", {r.choice(INTS)}" if r.random() < 0.5 else ""
            iv = self.fresh("i")
            self.consts.add(iv)
            body = self.loopbody(d)
            return f"for {iv} = {self.expr(d + 2)}, {self.expr(d + 2)}{step} do {body} end"
        if k < 14:  # 泛型 for（首变量 RDKCONST）
            n = r.randrange(1, 4)
            names = [self.fresh("k") for _ in range(n)]
            self.consts.add(names[0])
            it = r.choice(ITERATORS)
            src = r.choice(self.locals()) if self.locals() else "g0"
            extra = f", {self.expr(d + 2)}" if it == "next" else ""
            body = self.loopbody(d)
            return f"for {', '.join(names)} in {it}({src}{extra}) do {body} end"
        if k < 15:  # do
            return f"do {self.block(d + 1)} end"
        if k < 16:  # local function
            name = self.fresh("fn")
            ps, body = self.funcdef(d + 1, ret=r.random() < 0.7)
            return f"local function {name}({ps}) {body} end"
        if k < 17:  # 全局函数声明
            name = f"g{r.randrange(6)}"
            ps, body = self.funcdef(d + 1, ret=r.random() < 0.5)
            return f"function {name}({ps}) {body} end"
        if k < 18:  # global 声明（ERRNNIL 路径）
            name = f"g{r.randrange(6)}"
            if r.random() < 0.3:
                return f"global {name}"
            return f"global {name} = {self.expr(d + 1)}"
        if k < 19 and self.in_loop:  # break
            return "break"
        # 空语句/分号
        return r.choice([";", "", "do end"])

    def block(self, d=0, ret=False):
        r = self.rng
        if d > 2:
            n = 1
        else:
            n = r.randrange(1, 4)
        stats = []
        for _ in range(n):
            s = self.stat(d)
            if s:
                stats.append(s)
        if ret:
            k = r.randrange(4)
            if k == 0:
                stats.append("return")
            elif k == 1:
                stats.append(f"return {self.expr()}")
            elif k == 2:
                stats.append(f"return {self.expr()}, {self.expr()}")
            else:
                stats.append(f"return {r.choice(GLOBALS)}({self.args()})")
        sep = r.choice(["\n", "\n  ", " ", "\n\n", "\n   "])
        return sep.join(stats)

    def program(self):
        r = self.rng
        body = self.block(0, ret=r.random() < 0.5)
        # 偶尔加前置空行/注释
        pre = r.choice(["", "-- c\n", "\n", "--[[blk]]\n"])
        return pre + body + "\n"


def gen_random(seed, idx):
    rng = random.Random(seed * 1000003 + idx)
    # collective 前置（同行零行号漂移、不产码）：global 声明激活的严格
    # 三态不会误伤随机语料里的隐式全局
    return "global *; " + G(rng).program()


TEMPLATES = {
    "t01_fold": """\
local a = 1 + 2 * 3 - 4 / 2
local b = 7 // 2 % 3 ^ 2
local c = -(-(-3))
local d = ~0 ~ 1
local e = 1 << 10 >> 3
local f = 2^10
local g = 1.0 + 2
local h = 3 // 0.0
local i = 1 % 0
local j = 0/0
local k = 1e308 * 1e308
local l = -0.0
local m = 0.0 == -0.0
local n = 123456789012345678 * 2
local o = 2^63
local p = 1.5 + 2.25
local q = #"hello"
local s = 1 + 1.0
local u = -9223372036854775808 - 1
local w = 5 // -2
local x = 5 % -2
local y = -5 // 2
local z = 1e400
return a, b, c, d, e, f, g, h, i, j, k, l, m, n, o, p, q, s, u, w, x, y, z
""",
    "t02_kcache": """\
local a = 1
local b = 1
local c = 1.0
local d = 0.0
local e = -0.0
local f = "x"
local g = "x"
local h = {}
local i = {}
local j = nil
local k = nil
local l = true
local m = false
local n = 255
local o = 256
local p = 255
t.x = 1
t.x = 1
t["x"] = 1
t[1] = 1
t[1.0] = 1
t[2] = 1
""",
    "t03_closures": """\
local x = 1
local y = 2
local f1 = function() return x end
local f2 = function() local x = 3 return x, y end
local f3
f3 = function() return f3 end
local function outer()
  local z = 10
  local function mid()
    local w = 20
    local function inner() return z + w + x + y end
    return inner
  end
  return mid
end
local t = {}
for i = 1, 3 do
  t[i] = function() return i end
end
local g1 = function(a) return function(b) return function(c) return a + b + c end end end
return f1, f2, f3, outer, t, g1
""",
    "t04_varargs": """\
local function v0(...) return ... end
local function v1(...) return select(1, ...) end
local function v2(...) local t = {...} return #t end
local function v3(a, b) return a end
local function v4(a, ...) return a, ... end
local function v5(...r) return r[1], r.x, #r end
local function v6(...r) local t = {} for i = 0, 2 do t[i] = r[i] end return t end
local function v7(...) return f(...) end
local function v8(...) return f(), ... end
local function v9(...r) return function() return r end end
local v10 = function(...) return ... end
return v0(1), v1(2), v2(3, 4), v5(5), v7(6), v8(7), v9(8), v10(9)
""",
    "t05_multret": """\
local function m0() end
local function m1() return 1 end
local function m2() return 1, 2 end
local function m3() return 1, 2, 3 end
local a = m0()
local b1, b2 = m0()
local c1, c2, c3 = m2()
local d = {m0()}
local e = {m2()}
local f = {m2(), 1}
local g = {1, m2()}
local h = {m3(), m3()}
g0(m2())
g0(1, m2())
g0(m2(), 1)
local i = select('#', m2())
local j = (m2())
local k1, k2 = (m2())
return a, b1, c1, d, e, f, g, h, i, j, k1
""",
    "t06_goto": """\
::start::
do
  goto skip
  ::skip::
end
for i = 1, 10 do
  if i == 5 then goto cont end
  g0(i)
  ::cont::
end
while true do
  if g1 then break end
  goto out
end
::out::
local n = 0
while n < 3 do
  n = n + 1
  if n == 2 then goto continue end
  ::continue::
end
goto done
::done::
return n
""",
    "t07_tbc": """\
local mt = {__close = function() end}
local function op() return setmetatable({}, mt) end
local function f()
  local a <close> = op()
  local b <close> = op()
  return 1
end
local function g()
  local x <close> = op()
  do
    local y <close> = op()
    g0(y)
  end
  return x
end
local function h()
  local z <close> = op()
  return op()
end
for k in pairs({}) do
  local v <close> = op()
  g0(v)
end
local function tbc_ret()
  local c <close> = op()
  return g0()
end
local function tbc_paren()
  local c <close> = (op())
  return c
end
return f, g, h, tbc_ret
""",
    "t08_global": """\
global g0
global g1 = 1
global g2, g3 = 2, 3
global g4, g5 = 4
global <const> GC1 = 5
global function gf() return 1 end
global function gf2(a, b) return a + b end
g0 = 1
g1 = g1 + 1
local t = {g0, g1, g2, g3, g4, g5, GC1, gf, gf2}
function gf() return 2 end
return t
""",
    "t09_ctor": """\
local e0 = {}
local e1 = {1}
local e2 = {1, 2, 3}
local e3 = {x = 1}
local e4 = {[1] = "a", [2] = "b"}
local e5 = {1, 2, x = 3, [4] = 5, 6}
local e6 = {g0(), 1}
local e7 = {[g1()] = 1}
local e8 = {["k"] = 1, x = 2, 3}
local big = {
  1, 2, 3, 4, 5, 6, 7, 8, 9, 10,
  11, 12, 13, 14, 15, 16, 17, 18, 19, 20,
  21, 22, 23, 24, 25, 26, 27, 28, 29, 30,
  31, 32, 33, 34, 35, 36, 37, 38, 39, 40,
  41, 42, 43, 44, 45, 46, 47, 48, 49, 50,
  51, 52, 53, 54, 55, 56, 57, 58, 59, 60,
  61, 62, 63, 64, 65, 66, 67, 68, 69, 70,
  71, 72, 73, 74, 75, 76, 77, 78, 79, 80,
  81, 82, 83, 84, 85, 86, 87, 88, 89, 90,
  91, 92, 93, 94, 95, 96, 97, 98, 99, 100,
  101, 102, 103, 104, 105, 106, 107, 108, 109, 110,
  111, 112, 113, 114, 115, 116, 117, 118, 119, 120,
  121, 122, 123, 124, 125, 126, 127, 128, 129, 130,
  131, 132, 133, 134, 135, 136, 137, 138, 139, 140,
  141, 142, 143, 144, 145, 146, 147, 148, 149, 150,
  151, 152, 153, 154, 155, 156, 157, 158, 159, 160,
  161, 162, 163, 164, 165, 166, 167, 168, 169, 170,
  171, 172, 173, 174, 175, 176, 177, 178, 179, 180,
  181, 182, 183, 184, 185, 186, 187, 188, 189, 190,
  191, 192, 193, 194, 195, 196, 197, 198, 199, 200,
  201, 202, 203, 204, 205, 206, 207, 208, 209, 210,
  211, 212, 213, 214, 215, 216, 217, 218, 219, 220,
  221, 222, 223, 224, 225, 226, 227, 228, 229, 230,
  231, 232, 233, 234, 235, 236, 237, 238, 239, 240,
  241, 242, 243, 244, 245, 246, 247, 248, 249, 250,
  251, 252, 253, 254, 255, 256, 257, 258, 259, 260,
  261, 262, 263, 264, 265, 266, 267, 268, 269, 270,
  271, 272, 273, 274, 275, 276, 277, 278, 279, 280,
  281, 282, 283, 284, 285, 286, 287, 288, 289, 290,
  291, 292, 293, 294, 295, 296, 297, 298, 299, 300,
  301, 302, 303, 304, 305, 306, 307, 308, 309, 310,
  311, 312, 313, 314, 315, 316, 317, 318, 319, 320,
  321, 322, 323, 324, 325, 326, 327, 328, 329, 330,
  331, 332, 333, 334, 335, 336, 337, 338, 339, 340,
  341, 342, 343, 344, 345, 346, 347, 348, 349, 350,
  351, 352, 353, 354, 355, 356, 357, 358, 359, 360,
  361, 362, 363, 364, 365, 366, 367, 368, 369, 370,
  371, 372, 373, 374, 375, 376, 377, 378, 379, 380,
  381, 382, 383, 384, 385, 386, 387, 388, 389, 390,
  391, 392, 393, 394, 395, 396, 397, 398, 399, 400,
  401, 402, 403, 404, 405, 406, 407, 408, 409, 410,
  411, 412, 413, 414, 415, 416, 417, 418, 419, 420,
  421, 422, 423, 424, 425, 426, 427, 428, 429, 430,
  431, 432, 433, 434, 435, 436, 437, 438, 439, 440,
  441, 442, 443, 444, 445, 446, 447, 448, 449, 450,
  451, 452, 453, 454, 455, 456, 457, 458, 459, 460,
  461, 462, 463, 464, 465, 466, 467, 468, 469, 470,
  471, 472, 473, 474, 475, 476, 477, 478, 479, 480,
  481, 482, 483, 484, 485, 486, 487, 488, 489, 490,
  491, 492, 493, 494, 495, 496, 497, 498, 499, 500,
  501, 502, 503, 504, 505, 506, 507, 508, 509, 510,
  511, 512, 513, 514, 515, 516, 517, 518, 519, 520,
  521, 522, 523, 524, 525, 526, 527, 528, 529, 530,
  531, 532, 533, 534, 535, 536, 537, 538, 539, 540,
  541, 542, 543, 544, 545, 546, 547, 548, 549, 550,
  551, 552, 553, 554, 555, 556, 557, 558, 559, 560,
  561, 562, 563, 564, 565, 566, 567, 568, 569, 570,
  571, 572, 573, 574, 575, 576, 577, 578, 579, 580,
  581, 582, 583, 584, 585, 586, 587, 588, 589, 590,
  591, 592, 593, 594, 595, 596, 597, 598, 599, 600,
  601, 602, 603, 604, 605, 606, 607, 608, 609, 610,
  611, 612, 613, 614, 615, 616, 617, 618, 619, 620,
  621, 622, 623, 624, 625, 626, 627, 628, 629, 630,
  631, 632, 633, 634, 635, 636, 637, 638, 639, 640,
  641, 642, 643, 644, 645, 646, 647, 648, 649, 650,
  651, 652, 653, 654, 655, 656, 657, 658, 659, 660,
  661, 662, 663, 664, 665, 666, 667, 668, 669, 670,
  671, 672, 673, 674, 675, 676, 677, 678, 679, 680,
  681, 682, 683, 684, 685, 686, 687, 688, 689, 690,
  691, 692, 693, 694, 695, 696, 697, 698, 699, 700,
  701, 702, 703, 704, 705, 706, 707, 708, 709, 710,
  711, 712, 713, 714, 715, 716, 717, 718, 719, 720,
  721, 722, 723, 724, 725, 726, 727, 728, 729, 730,
  731, 732, 733, 734, 735, 736, 737, 738, 739, 740,
  741, 742, 743, 744, 745, 746, 747, 748, 749, 750,
  751, 752, 753, 754, 755, 756, 757, 758, 759, 760,
  761, 762, 763, 764, 765, 766, 767, 768, 769, 770,
  771, 772, 773, 774, 775, 776, 777, 778, 779, 780,
  781, 782, 783, 784, 785, 786, 787, 788, 789, 790,
  791, 792, 793, 794, 795, 796, 797, 798, 799, 800,
  801, 802, 803, 804, 805, 806, 807, 808, 809, 810,
  811, 812, 813, 814, 815, 816, 817, 818, 819, 820,
  821, 822, 823, 824, 825, 826, 827, 828, 829, 830,
  831, 832, 833, 834, 835, 836, 837, 838, 839, 840,
  841, 842, 843, 844, 845, 846, 847, 848, 849, 850,
  851, 852, 853, 854, 855, 856, 857, 858, 859, 860,
  861, 862, 863, 864, 865, 866, 867, 868, 869, 870,
  871, 872, 873, 874, 875, 876, 877, 878, 879, 880,
  881, 882, 883, 884, 885, 886, 887, 888, 889, 890,
  891, 892, 893, 894, 895, 896, 897, 898, 899, 900,
  901, 902, 903, 904, 905, 906, 907, 908, 909, 910,
  911, 912, 913, 914, 915, 916, 917, 918, 919, 920,
  921, 922, 923, 924, 925, 926, 927, 928, 929, 930,
  931, 932, 933, 934, 935, 936, 937, 938, 939, 940,
  941, 942, 943, 944, 945, 946, 947, 948, 949, 950,
  951, 952, 953, 954, 955, 956, 957, 958, 959, 960,
  961, 962, 963, 964, 965, 966, 967, 968, 969, 970,
  971, 972, 973, 974, 975, 976, 977, 978, 979, 980,
  981, 982, 983, 984, 985, 986, 987, 988, 989, 990,
  991, 992, 993, 994, 995, 996, 997, 998, 999, 1000,
  1001, 1002, 1003, 1004, 1005, 1006, 1007, 1008, 1009, 1010,
  1011, 1012, 1013, 1014, 1015, 1016, 1017, 1018, 1019, 1020,
  1021, 1022, 1023, 1024, 1025
}
local mix = {x = 1, 2, 3, y = 4, 5}
return e0, e1, big, mix
""",
    "t10_forloops": """\
for i = 1, 10 do g0(i) end
for i = 10, 1, -1 do g0(i) end
for i = 1, 10, 3 do g0(i) end
for i = 1, 0 do g0(i) end
for i = 1, 10 do
  for j = 1, 2 do
    g0(i + j)
  end
end
for k, v in pairs({}) do g0(k, v) end
for k, v, w in next, {}, nil do g0(k, v, w) end
for _ in ipairs({}) do g0(1) end
for i = 1, 3 do
  local s = 0
  for j = 1, i do s = s + j end
  g0(s)
end
local t = {}
for i = 1, 10 do
  if i > 5 then break end
  t[i] = i
end
for k in pairs(t) do g0(k) end
for i = 1, 10 do
  goto skip
  ::skip::
end
return t
""",
    "t11_methods": """\
local obj = {}
function obj.m() return 1 end
function obj.sub.n() return 2 end
function obj:c() return self end
function obj.sub:c2() return self end
obj.x = 1
obj["y"] = 2
obj["a very long key name over forty characters"] = 3
obj[1] = 4
obj[255] = 5
obj[256] = 6
obj[-1] = 7
obj[0] = 8
local a = obj:m()
local b = obj:c(1, 2)
local c = obj.sub:c2()
local d = obj["y"]
local e = obj.x
local f = obj[1]
local g = obj.sub.n
obj:m(obj:m())
return a, b, c, d, e, f, g
""",
    "t12_cmp": """\
local a, b = 1, 2
if a < b then g0(1) end
if a <= b then g0(1) end
if a > b then g0(1) end
if a >= b then g0(1) end
if a == b then g0(1) end
if a ~= b then g0(1) end
if a < 127 then g0(1) end
if a < 128 then g0(1) end
if a > -129 then g0(1) end
if a == 1.0 then g0(1) end
if a == 255 then g0(1) end
if a == "x" then g0(1) end
if a == nil then g0(1) end
if a == true then g0(1) end
if 1 < a then g0(1) end
if "s" < a then g0(1) end
local c1 = a < b
local c2 = not (a < b)
local c3 = a < b < c1
local c4 = (a < b) == (b < a)
if a < b and b < a then g0(1) end
if a <= 127 or b >= -128 then g0(1) end
return c1, c2, c3, c4
""",
    "t13_boolops": """\
local a, b, c = g0(), g1(), g2()
local x = a and b
local y = a or b
local z = a and b and c
local w = a or b or c
local v = a and b or c
local u = (a and b) or (c and a)
local t = not a
local s = not not a
local r = a == b and c or a ~= b
if a and b then g0(1) end
if a or b then g0(1) end
while a and b do g0(1) end
repeat g0(1) until a or b
local q = a and b and c and a and b
local p = {a and b, a or b}
g0(a and b)
local n = nil and g0()
local m = false or 1
local l = 0 and 1
local k = "" or nil
return x, y, z, w, v, u, t, s, r, q, p, n, m, l, k
""",
    "t14_linegap": """\
local a = 1
""" + "\n" * 130 + """local b = 2
local c = 3
""" + "\n" * 300 + """local d = 4
do
""" + "\n" * 200 + """  local e = 5
end
return a, b, c, d, e
""",
    "t15_iwthabs": (
        "local g0, g1 = 1, 2\n"
        "local z = " + " + ".join(["g0"] * 200) + "\n"
        "local y = " + " .. ".join(["g1"] * 60) + "\n"
        "local w = {" + ", ".join(["g1"] * 150) + "}\n"
        "local v = {1, " + ", ".join(["g1"] * 150) + "}\n"
        "return z, y, w, v\n"
    ),
    "t16_strings": """\
local s40 = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
local s41 = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
local s40b = "aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"
local t = {}
t.aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa = 1
t.aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa = 2
t["aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa"] = 3
local esc = "\\a\\b\\f\\n\\r\\t\\v\\\\\\\"\\'"
local dec = "\\0\\1\\9\\10\\99\\100\\200\\255"
local hex = "\\x00\\x41\\xff\\xFF"
local uni = "\\u{41}\\u{7B}\\u{263A}\\u{1F600}"
local long1 = [[one]]
local long2 = [==[two]==]
local long3 = [==[
three
lines
]==]
local long4 = "\\n"
return s40, s41, s40b, t, esc, dec, hex, uni, long1, long2, long3, long4
""",
    "t17_integers": """\
local i0 = 0
local i1 = 1
local imax = 9223372036854775807
local imin = -9223372036854775808
local over = 9223372036854775808
local hexi = 0xFFFFFFFFFFFFFFFF
local hexs = 0x7fffffffffffffff
local fmax = 1.7976931348623157e308
local fmin = 2.2250738585072014e-308
local denorm = 5e-324
local hexp = 0x1.8p1
local neg = -0
local x127 = 127
local x128 = 128
local nx128 = -128
local nx129 = -129
local x255 = 255
local x256 = 256
local a = i0 + 127
local b = i0 + 128
local c = i0 - 128
local d = i0 - 129
local e = i0 + 255
local f = imax + 1
local g = imin - 1
local h = imax * 2
return i0, i1, imax, imin, over, hexi, hexs, fmax, fmin, denorm, hexp, neg,
       x127, x128, nx128, nx129, x255, x256, a, b, c, d, e, f, g, h
""",
    "t18_shadow": """\
local x = 1
do
  local x = 2
  do
    local x = 3
    g0(x)
  end
  g0(x)
end
g0(x)
local _ENV = {print = print, g0 = g0}
local y = g0
do
  local _ENV = _ENV
  g0(1)
end
local function f()
  local x = 10
  return function()
    local x = 20
    return x
  end
end
return x, y, f
""",
    "t19_manylocals": (
        "\n".join(f"local L{i} = {i}" for i in range(150))
        + "\nreturn " + ", ".join(f"L{i}" for i in range(0, 150, 10)) + "\n"
    ),
    "t20_tailcalls": """\
local function t0() return g0() end
local function t1() return (g0()) end
local function t2() return g0(), 1 end
local function t3() return 1, g0() end
local function t4()
  local a <close> = setmetatable({}, {__close = function() end})
  return g0()
end
local function t5() return g0() + 1 end
local function t6() return g0()() end
local function t7() return g0:x() end
local function t8()
  local t = {}
  return t:g0()
end
local function t9()
  if g1 then return g0() end
  return g0()
end
local function t10(...r) return g0(r[1]) end
local function t11(...) return g0(...) end
return t0, t1, t2, t3, t4, t5, t6, t7, t8, t9, t10, t11
""",
    "t21_indexing": """\
local t = {}
local k = 1
g0(t[0])
g0(t[1])
g0(t[127])
g0(t[128])
g0(t[255])
g0(t[256])
g0(t[-1])
g0(t[k])
g0(t.x)
g0(t["x"])
g0(t["a very long key name over forty characters"])
g0(t[1.0])
g0(t[nil])
g0(t[nil])
t[0] = 1
t[1] = 1
t[255] = 1
t[256] = 1
t.x = 1
t["x"] = 1
t[k] = 1
local up = t
local function f()
  g0(up.x)
  up.y = 1
  up[1] = 1
  up[k] = 1
end
return f
""",
    "t22_nested": """\
local a, b, c = 1, 2, 3
local function l1()
  local d = 4
  return function()
    local e = 5
    return function()
      return a + b + c + d + e
    end
  end
end
local counter = function()
  local n = 0
  return function()
    n = n + 1
    return n
  end
end
local funcs = {}
for i = 1, 3 do
  local j = i
  funcs[i] = function() return j end
end
while true do
  local v = a
  a = v + 1
  if a > 10 then break end
end
return l1, counter, funcs
""",
    "t23_repeatupval": """\
local x = 1
repeat
  local y = x
  x = y + 1
until x > 3
repeat
  local f = function() return x end
  x = x + 1
until f() > 2
local t = {}
repeat
  local z = 0
  t[#t+1] = function() return z end
until #t > 2
return x, t
""",
    "t24_breakgoto": """\
for i = 1, 3 do
  do
    break
  end
end
while true do
  ::again::
  if g0() then
    goto again
  end
  break
end
for i = 1, 3 do
  for j = 1, 3 do
    if j > i then goto outer end
  end
  ::outer::
end
local n = 0
::loop::
n = n + 1
if n < 10 then goto loop end
return n
""",
    "t25_concat": """\
local a, b, c = g0(), g1(), g2()
local s1 = a .. b
local s2 = a .. b .. c
local s3 = a .. b .. c .. a .. b .. c
local s4 = "x" .. a
local s5 = a .. "x" .. "y" .. b
local s6 = (a .. b) .. c
local t = {a .. b}
g0(a .. b)
local s7 = a ..
  b ..
  c
return s1, s2, s3, s4, s5, s6, s7
""",
    "t26_const": """\
local x <const> = 1
local y <const> = x + 1
local z <const> = "s" .. "t"
local w <const> = {1, 2}
local p, q <const> = 1, 2
local function f()
  local X <const> = 10
  return function()
    return X + x + y
  end
end
g0(x + x)
g0(x * 2)
if x == 1 then g0(x) end
local t = {}
t[x] = y
return x, y, z, w, p, q, f, t
""",
    "t27_assign": """\
local a, b = 1, 2
a, b = b, a
a, b = 1
a = 1, 2, 3
local t = {}
t.x, t.y = 1, 2
t[1], t[2] = a, b
a, t.x, t[1] = t[1], t.x, a
local u = {t = t}
u.t.z, u.t[3] = 1, 2
a = (function() return 1 end)()
a, b = (function() return 1, 2 end)()
g0, g1 = 1, 2
return a, b, t, u
""",
    "t28_paren": """\
local a = (1)
local b = ((1))
local c = (g0())
local e = ((g0()))
g0((1))
g0((g0()))
local f = (a and b)
local h = not (a)
local i = (a) + (b)
local j = ((a))
for k in (pairs({})) do g0(k) end
return a, b, c, d, e, f, h, i, j
""",
}


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, required=True)
    ap.add_argument("--n", type=int, default=150)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()
    os.makedirs(args.out, exist_ok=True)
    for name, src in TEMPLATES.items():
        with open(os.path.join(args.out, name + ".lua"), "w") as f:
            f.write(src)
    for i in range(args.n):
        src = gen_random(args.seed, i)
        with open(os.path.join(args.out, f"r{args.seed}_{i:04d}.lua"), "w") as f:
            f.write(src)


if __name__ == "__main__":
    main()
