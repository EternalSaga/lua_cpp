#!/usr/bin/env python3
"""namegen — "报错消息里的函数名"差分语料（第十二张网 namediff 的用例侧）。

这批测的不是某个库，而是 **luaL_argerror 那条名字解析链**（M6 第七批）。参考的
名字是**从调用点推出来的**，同一个函数换个调用写法，名字就不同：

    string.rep(...)             → 'rep'          （回溯 CALL 的 A 寄存器）
    local q = string.rep; q(...)→ 'q'            （局部名）
    pcall(string.rep, ...)      → 'string.rep'   （调用者是 C 帧 ⇒ 到 loaded 里搜）
    ("x"):rep("3x")             → 参数号减一       （冒号调用的 self 不计数）
    c("x","3x")                 → bad extra argument #1（穿过 __call 多出的实参）
    -a / #a / a .. b            → 'unm' / 'len' / 'concat'（元方法名，去掉 __）
    for k in nil do end         → (for iterator 'for iterator')

所以语料的形状是**"调用形式 × 触发器"的矩阵**，而且每个格子都得写成**字面量
Lua**：统一塞进一个 helper 的话，名字就全变成 helper 的形参名了，网等于没测
（官方套件的 checkerror 正是那个形状，所以它们只敢断言 "bad argument" 前缀）。

两侧跑**同一份程序**：这里没有位置参数要平移，matchdiff 那套 ±1 映射无对象。
比对前剥掉消息开头的 `chunk:line: ` 前缀（两侧 chunkname 不同；行号归 vmdiff 管）。

**别名场景刻意不进网**：同一个函数挂在两个名字下时，参考与本侧都靠遍历 loaded
的哈希序，先撞哪个算哪个；两侧 loaded 的键集与建表历史不同，不保证同序。这条
记进 PLAN 的已知偏差，不当 bug 追。
"""
import argparse
import random

SEP = "\x01"

# 触发器：(库.函数, 实参字面量)。挑的是"哪个参数坏"明确的形状——名字解析与
# **参数号**是同一套逻辑（method 要减一、extra 要先减掉），所以两类都要有。
TRIGGERS = [
    ("string.rep", '"x", "3x"'),      # 第 2 参不是数
    ("string.rep", "1, 2"),           # 第 1 参不是串
    ("string.sub", "{}"),
    ("string.byte", "1"),
    ("string.find", "{}"),
    ("string.char", '"x"'),
    ("math.fmod", '"a", "b"'),        # fmod 先查第 2 参（V118 钉过）
    ("math.abs", "{}"),
    ("math.ldexp", "{}"),
    ("math.log", '"x"'),
    ("math.frexp", '"x"'),
    ("rawlen", "nil"),
    ("next", "1"),
    ("rawget", "1, 2"),
    ("getmetatable", ""),             # 缺席 ⇒ value expected
    ("math.fmod", ""),
    ("math.abs", ""),
]

# 调用形式模板。{F} = 库.函数；{A} = 实参列表；{P} = "带逗号的实参列表"。
# 每条都必须让**报错发生在自己这一层**，否则名字指向的是别的帧。
FORMS = [
    "return {F}({A})",
    "local q = {F} return q({A})",
    "local t = {{c = {F}}} return t.c({A})",
    'local t = {{c = {F}}} local k = "c" return t[k]({A})',
    "return ({F})({A})",
    "local function g(...) return {F}(...) end return g({A})",
    "local function w(n) return n end return {F}({A})",
    "local ok, m = pcall({F}{P}) error(m, 0)",
    "local ok, m = pcall(function(...) return {F}(...) end{P}) error(m, 0)",
    'local function ce(msg, fn, ...) return fn(...) end return ce("", {F}{P})',
    # 上值：被调处在**内层**闭包里，名字来自上值表
    "local up = {F} local function h() return up({A}) end return h()",
    # 两层上值
    "local up = {F} local function h() local v = up "
    "local function j() return v({A}) end return j() end return h()",
]

# 元方法触发器：报错名是**去掉 __ 前缀的元方法名**（参考 tmname[tm] + 2）
MM_TRIGGERS = [
    ("__unm", "return -a"),
    ("__bnot", "return ~a"),
    ("__len", "return #a"),
    ("__concat", 'return a .. "x"'),
    ("__lt", 'return a < "x"'),
    ("__le", 'return a <= "x"'),
    ("__index", "return a.k"),
    ("__newindex", "a.k = 1"),
    ("__idiv", "return a // 2"),
    ("__shl", "return a << 2"),
    ("__shr", "return a >> 2"),
    ("__add", "return a + 1"),
    ("__mod", "return a % 2"),
    ("__pow", "return a ^ 2"),
    ("__band", "return a & 1"),
    ("__bor", "return a | 1"),
    ("__bxor", "return a ~ 1"),  # 二元 ~ 是异或，一元才是 bnot
    ("__div", "return a / 2"),
    ("__eq", 'return a == "x"'),      # 串 vs 表：不触发元方法 ⇒ 两侧都无错
    ("__close", 'local a = setmetatable({}, {__close = string.rep}) '
                'local <close> z = a error("E")'),
]

# 冒号调用（self 计数）与 __call 转发（extra argument）另列
COLON_CASES = [
    'return ("x"):rep("3x")',            # self 合法 ⇒ 参数号减一
    'return ("x"):rep(1, 2)',            # self 合法，第 2 参坏 ⇒ #1
    'local s = {} s.rep = string.rep return s:rep("x","3x")',   # self 坏
    'local z = setmetatable({}, {__index = string}) return z:rep(1,2)',
    'local z = setmetatable({}, {__index = math}) return z:fmod(1,"x")',
    'return ({}):rep("x", 1)',
]

# 第八批落地 table 之后放回的两格。**写法必须是"位置无关"的**：namediff 两侧跑
# 同一份程序（没有映射），所以 `z:insert(1)` 那种"参考合法、方言越界"的形状不能
# 用（它会把方言的 position out of bounds 与参考的无错摆在一起，变成假差异）。
# 挑的是两侧同形的两个报错点：参数个数（gettop 判 1 ⇒ wrong number）与
# 数字转换（self 是表 ⇒ bad self 文案，顺带钉住冒号调用的 self 计数）。
COLON_CASES += [
    'local z = setmetatable({}, {__index = table}) return z:insert()',
    'local z = setmetatable({}, {__index = table}) return z:create("x")',
    'local z = setmetatable({}, {__index = table}) return z:concat({1, {}}, ",")',
]

CALL_CASES = [
    # (穿透层数, 元方法目标, 实参)
    (1, "string.rep", '"x", "3x"'),
    (1, "setmetatable", '"x"'),      # 第 1 参是表（合法）⇒ 报在 #2 ⇒ 减 extra
    (2, "string.rep", '"x", "3x"'),
    (3, "string.rep", '"x", "3x"'),
    (2, "setmetatable", '"x"'),
    (1, "math.fmod", "1, 2"),
    (1, "next", "1"),
    (1, "rawlen", ""),
]

# **必需的实参没给、而它前面的实参都是好的**——这一族才是 got_text/arg_at 的
# 判据。第一批的 TRIGGERS 全是"第一个参数就坏"或"整串都不给"，恰好绕过了
# present=false 那条路：negctl 的 `got-text-ignores-absent` 变异就是这么变成
# 盲区的（网绿着过，机制摘掉也没人响）。
MISSING_CASES = [
    'return string.find("abc")',       # 参考：#2 (string expected, got no value)
    'return string.match("abc")',
    'return string.gmatch("abc")',
    'return string.gsub("a", "b")',    # #3 (string/function/table expected, ...)
    'return string.rep("x")',          # #2 (number expected, got no value)
    'return string.byte({})',
    'return string.sub("abc", "x")',
    'return string.find("abc", 1, "x")',
    'return rawlen()',                 # #1 (table or string expected, got no value)
    'return next()',                   # #1 (table expected, got no value)
    'return rawget()',
    'return rawset()',
    'return xpcall(print)',            # #2 (function expected, got no value)
    'return setmetatable({})',         # #2 (nil or table expected, got no value)
    'return setmetatable({}, 3)',
    'return math.fmod(1)',
    'return math.ldexp(1)',
    'return coroutine.create()',
    'return coroutine.wrap()',
    'return coroutine.resume()',
    'return coroutine.status()',
    'return select()',
]

FOR_ITER_CASES = [    "for k in pairs(3) do end",
    "for k in ipairs(3) do end",
    "local x = nil for k in x do end",
    "for k in 1 do end",
    "for k in math do end",
    "for k in string.rep do end",
    "for k in next, 3 do end",
    "for k in string.gmatch(\"abc\", \".\") do end",
]

CALLNIL_CASES = [
    "local t = {} return t.x()",
    'local t = {} local k = "x" return t[k]()',
    "return nosuchglobal()",
    "local g = nil return g()",
    "local t = {} return t:nosuch()",
    "local x = nil return x()",
    "local t = {x = {}} return t.x()",
    "for i = 1, 1 do local y = nil y() end",
]


# 钩子族（波 2c）。**两侧跑同一份程序且这张网没有映射**，所以每格都必须与索引基
# 无关：只报参数号与名字，不碰下标、不碰行号（前缀本来就被剥掉）。
HOOK_CASES = [
    # 判序：mask 先于 function ⇒ 这两格报 #2，换序就报 #1
    'debug.sethook(5)',
    'debug.sethook(print)',
    # count 是第 3 参：非数与"没有整数表示"是两条不同文案
    'debug.sethook(print, "l", "x")',
    'debug.sethook(print, "l", 1.5)',
    # 线程实参占一格 ⇒ 后面的参数号 +1
    'debug.sethook(coroutine.running(), print, "l", "x")',
    'debug.sethook(coroutine.running(), 5)',
    # 掩码是 luaL_checkstring ⇒ 数字串强转成 "5"，认不出 c/r/l ⇒ 关钩子（不报错）
    'debug.sethook(print, 5) return "off"',
    # 被钩住的帧：报错名走 '?'（namewhat=hook）
    'local co = coroutine.create(function() '
    'debug.sethook(math.sin, "l") local v = 1 v = v + 1 return v end) '
    'local ok, m = coroutine.resume(co) return tostring(ok) .. "|" .. tostring(m)',
    # 对照格：钩子函数是**不报错的** C 函数（rep("line", 行号) 合法）⇒ 事件照发、
    # 返回值丢弃、协程正常跑完。少了这格，"名字对"可能只是因为"根本没进钩子"。
    'local co = coroutine.create(function() '
    'debug.sethook(string.rep, "l") local v = 1 v = v + 1 return v end) '
    'local ok, m = coroutine.resume(co) return tostring(ok) .. "|" .. tostring(m)',
]


def render(tmpl: str, fn: str, args: str) -> str:
    """把模板里的 {F}/{A}/{P} 换成实际值（{A} 允许为空 ⇒ 缺席实参）。"""
    return (tmpl.replace("{F}", fn).replace("{A}", args)
            .replace("{P}", (", " + args) if args else ""))


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--n", type=int, default=200)
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    rng = random.Random(a.seed)
    out = [f'local SEP = "{SEP}"',
           "local function e(i, f) local ok, r = pcall(f) "
           'print(i .. SEP .. (ok and ("OK:" .. tostring(r)) or tostring(r))) end']
    n = [1]

    def emit(stmt: str) -> None:
        n[0] += 1
        out.append(stmt.replace("{i}", str(n[0])))

    # 1) 调用形式 × 触发器
    for _ in range(max(0, a.n - 80)):
        fn, args = rng.choice(TRIGGERS)
        emit("e({i}, function() %s end)" % render(rng.choice(FORMS), fn, args))
    # 2) 冒号
    for c in COLON_CASES:
        emit("e({i}, function() %s end)" % c)
    # 3) __call 转发
    for depth, fn, args in CALL_CASES:
        setup = f"local c = setmetatable({{}}, {{__call = {fn}}})"
        setup += "".join(f" c = setmetatable({{}}, {{__call = c}})"
                         for _ in range(depth - 1))
        emit(f"e({{i}}, function() {setup} return c({args}) end)")
    # 4) 穿透计数上限（MAX_CCMT 只有 4 位 ⇒ 15）。**尾调用与非尾调用是两处
    #    独立检查**（precall 一处、OP_TAILCALL 一处），`return o()` 只走后者——
    #    negctl 的 ccmt-limit-20 一开始就是靠这个漏掉的，两种形状都要有。
    for k in (13, 14, 15, 16, 17):
        chain = f"""
          local b = setmetatable({{}}, {{__call = function() return "deep" end}})
          local o = b
          for j = 1, {k} do o = setmetatable({{}}, {{__call = o}}) end"""
        emit(f"""e({{i}}, function() {chain}
          return o()
        end)""")
        emit(f"""e({{i}}, function() {chain}
          local r = o() return r
        end)""")
    # 5) 元方法
    for tm, body in MM_TRIGGERS:
        emit('e({i}, function() local a = setmetatable({}, {%s = string.rep}) '
             '%s end)' % (tm, body))
    # 6) 泛型 for 的迭代器
    for c in FOR_ITER_CASES:
        emit("e({i}, function() %s end)" % c)
    # 7) 调用不可调用值
    for c in CALLNIL_CASES:
        emit("e({i}, function() %s end)" % c)
    # 7b) 必需的实参缺席
    for c in MISSING_CASES:
        emit("e({i}, function() %s end)" % c)
    # 8) 错误对象兜底（luaG_errormsg 的 "<no error object>"，实测两侧同句）
    for c in ["error()",
              "error(nil)",
              "error(false)",
              "local ok, m = pcall(function() error() end) return m",
              "local ok, m = xpcall(function() error('boom') end, "
              "function() return nil end) return m",
              "local c = coroutine.create(function() error() end) "
              "local ok, m = coroutine.resume(c) return m"]:
        emit("e({i}, function() %s end)" % c)
    # 9) 钩子族（波 2c）。两族判据：① **参数检查的判序**——`db_sethook` 先
    #    checkstring(mask) 再 checktype(function) ⇒ `sethook(5)` 报 #2 而不是 #1
    #    （换序就露）；线程实参占一格 ⇒ 参数号整体 +1。② **被钩住的帧怎么命名**——
    #    钩子函数是 C 函数且它报参数错时，它的调用者帧就是被钩住那一帧，参考对带
    #    CIST_HOOKED 的帧给 ("?")/"hook" ⇒ 名字是 '?' 而不是 'pcall'。用协程隔离
    #    （钩子是线程局的，协程被这次报错打死就把它一起带走，不污染后面的格子）。
    for c in HOOK_CASES:
        emit("e({i}, function() %s end)" % c)

    with open(a.out, "w", encoding="utf-8") as fh:
        fh.write("\n".join(out) + "\n")


if __name__ == "__main__":
    main()
