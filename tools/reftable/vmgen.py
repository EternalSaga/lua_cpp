#!/usr/bin/env python3
"""VM 差分语料生成器（第八张网 vmdiff 专用）。

只产**基无关 + 无 stdlib** 的程序——同一份源码在参考（1-based 表 + 全
stdlib）与本 VM（0-based 表 + 无 stdlib）上必须逐字节同结果。因此禁用：
位置列表构造器 {a,b,c}、#t、字符串位置/:sub、pairs/ipairs/next、任何
stdlib 全局（math/string/table/io/os/utf8/coroutine/_G）、隐式全局写。
允许：字面量/局部/算术/逻辑/比较/串接/数值 for/while/repeat/if/break/
闭包/递归/命名与显式键表/定长 vararg 解包/多返回值/goto。

用法：vmgen.py --seed S --n N --out DIR
"""
import argparse
import os
import random

INTS = ["0", "1", "2", "3", "7", "-1", "-2", "10", "100", "127", "255",
        "1000", "65535", "2147483647", "4294967296", "9223372036854775807",
        "0x10", "0Xff", "0o17", "1e17"]
FLT = ["0.0", "1.0", "1.5", "2.5", "-3.25", "0.5", "1e3", "3.14159",
       "1e300", "1e-300", "0x1p4", "0x1.8p1", ".5", "2.", "1e15", "1e16"]
STR = ['"a"', '"hello"', '"x y"', '"\\n"', '"\\t"', '"\\""', "'q'",
       '"tab"', '[[raw]]', '[[multi\\nline]]', '""', '"foo"', '"bar"',
       '"%d"', '"42"', '"3.5"', '"' + "s" * 40 + '"', '"' + "s" * 41 + '"']
BIN = ["+", "-", "*", "//", "%", "^", "/", "&", "|", "~", "<<", ">>", ".."]
CMP = ["==", "~=", "<", "<=", ">", ">="]


class G:
    def __init__(self, rng):
        self.rng = rng
        self.scopes = [[]]      # 每函数层局部名
        self.consts = set()     # for 控制变量（禁赋值）
        self.n = 0
        self.in_loop = 0
        self.tables = []        # 已知表局部名（供键访问）

    def name(self, p="v"):
        self.n += 1
        return f"{p}{self.n}"

    def locals(self):
        return self.scopes[-1]

    def pick_local(self):
        for sc in reversed(self.scopes):
            if sc and self.rng.random() < 0.7:
                return self.rng.choice(sc)
        return None

    # ---------- 表达式 ----------
    def atom(self, depth):
        r = self.rng.random()
        loc = self.pick_local()
        if loc and r < 0.30:
            return loc
        if self.tables and r < 0.40:
            t = self.rng.choice(self.tables)
            if self.rng.random() < 0.5:
                return f"{t}.{self.rng.choice(['a','b','c','k','x','missing'])}"
            return f'{t}[{self.rng.choice(["1","2","5","-1",chr(34)+"k"+chr(34),"0"]) }]'
        r = self.rng.random()
        if r < 0.4:
            return self.rng.choice(INTS)
        if r < 0.6:
            return self.rng.choice(FLT)
        if r < 0.8:
            return self.rng.choice(STR)
        return self.rng.choice(["true", "false", "nil"])

    def expr(self, depth=0):
        if depth > 3 or self.rng.random() < 0.35:
            return self.atom(depth)
        r = self.rng.random()
        if r < 0.42:
            a, b = self.expr(depth + 1), self.expr(depth + 1)
            return f"({a} {self.rng.choice(BIN)} {b})"
        if r < 0.58:
            a, b = self.expr(depth + 1), self.expr(depth + 1)
            return f"({a} {self.rng.choice(CMP)} {b})"
        if r < 0.70:
            a, b = self.expr(depth + 1), self.expr(depth + 1)
            return f"({a} {self.rng.choice(['and','or'])} {b})"
        if r < 0.78:
            return f"(not {self.expr(depth + 1)})"
        if r < 0.85:
            return f"(-{self.expr(depth + 1)})"
        if r < 0.90:
            return f"(~{self.expr(depth + 1)})"
        if r < 0.95:
            return f"(#{self.rng.choice(STR + ['\"abc\"', '\"\"'])})"
        # 内联函数调用（立即调用一个只含 return 的字面闭包，避免多行体内联）
        return f"(function() return {self.expr(depth + 1)} end)()"

    # ---------- 语句 ----------
    def block(self, depth, ret=False, ind="  "):
        lines = []
        nst = self.rng.randint(1, 4) if depth < 2 else self.rng.randint(1, 2)
        for _ in range(nst):
            s = self.stmt(depth, ind)
            if s:
                lines.append(s)
        if ret:
            outs = ", ".join(self.expr(depth) for _ in range(self.rng.randint(1, 3)))
            lines.append(f"{ind}return {outs}")
        return "\n".join(lines)

    def metamethod_stmt(self, ind):
        """自包含元方法片段：建带元方法的表、用之、结果绑到局部（必为原语）。"""
        nm = self.name("mm")
        kind = self.rng.choice(
            ["idx_fn", "idx_tab", "len", "concat", "add", "eq", "lt", "call",
             "newindex", "chain"])
        lit = self.rng.choice(INTS + FLT + STR)
        if kind == "idx_fn":
            use = f"{nm}.zzz"
            decl = (f"{ind}local {nm} = setmt({{}}, {{__index = "
                    f"function(s, k) return {lit} end}})")
        elif kind == "idx_tab":
            use = f"{nm}.q"
            decl = f"{ind}local {nm} = setmt({{}}, {{__index = {{q = {lit}}}}})"
        elif kind == "len":
            use = f"#{nm}"
            decl = (f"{ind}local {nm} = setmt({{}}, {{__len = "
                    f"function() return {self.rng.choice(INTS)} end}})")
        elif kind == "concat":
            use = f'{nm} .. "!"'
            decl = (f"{ind}local {nm} = setmt({{}}, {{__concat = "
                    f"function() return {lit} end}})")
        elif kind == "add":
            use = f"{nm} + {self.rng.choice(INTS)}"
            decl = (f"{ind}local {nm} = setmt({{}}, {{__add = "
                    f"function(a, b) return {lit} end}})")
        elif kind == "eq":
            use = f"({nm} == {{}})"
            decl = (f"{ind}local {nm} = setmt({{}}, {{__eq = "
                    f"function() return {self.rng.choice(['true','false'])} end}})")
        elif kind == "lt":
            use = f"({nm} < {self.rng.choice(INTS)})"
            decl = (f"{ind}local {nm} = setmt({{}}, {{__lt = "
                    f"function(p, q) return {self.rng.choice(['true','false'])} end}})")
        elif kind == "call":
            use = f"{nm}({self.rng.choice(INTS)})"
            decl = (f"{ind}local {nm} = setmt({{}}, {{__call = "
                    f"function(s, x) return {lit} end}})")
        elif kind == "newindex":
            use = f"{nm}.w"
            decl = (f"{ind}local {nm} = setmt({{}}, {{__newindex = "
                    f"function(t, k, v) rawset(t, k, {lit}) end}})\n"
                    f"{ind}{nm}.w = 0")
        else:  # chain：__index 表链
            use = f"{nm}.deep"
            decl = (f"{ind}local base = {{deep = {lit}}}\n"
                    f"{ind}local {nm} = setmt(setmt({{}}, {{__index = base}}), "
                    f"{{}})")
        self.locals().append(nm)
        res = self.name("mvr")
        self.locals().append(res)
        return f"{decl}\n{ind}local {res} = {use}"

    def close_stmt(self, ind):
        """自包含 <close> 片段：立即调用函数，建 closable 变量、退出/报错触发
        __close 追加 log，返回 log（确定性）。"""
        nm = self.name("cv")
        res = self.name("cres")
        tag = self.rng.choice(["a", "b", "z", "q"])
        self.locals().extend([nm, res])
        if self.rng.random() < 0.5:
            # 正常作用域退出
            body = (
                f"{ind}local {res} = (function()\n"
                f"{ind}  local log = \"\"\n"
                f"{ind}  local function mk(n) return setmt({{}}, {{__close = "
                f"function() log = log .. n end}}) end\n"
                f"{ind}  do\n"
                f"{ind}    local a <close> = mk(\"{tag}\")\n"
                f"{ind}    local b <close> = mk(\"{tag}{tag}\")\n"
                f"{ind}  end\n"
                f"{ind}  return log\n"
                f"{ind}end)()")
        else:
            # 错误路径：pcall 内 <close> 收错误对象
            body = (
                f"{ind}local {res} = (function()\n"
                f"{ind}  local log = \"\"\n"
                f"{ind}  local function mk(n) return setmt({{}}, {{__close = "
                f"function(o, e) log = n .. type(e) end}}) end\n"
                f"{ind}  pcall(function()\n"
                f"{ind}    local a <close> = mk(\"{tag}\")\n"
                f"{ind}    error(\"x\")\n"
                f"{ind}  end)\n"
                f"{ind}  return log\n"
                f"{ind}end)()")
        return body

    def co_stmt(self, ind):
        """自包含协程片段：create/resume/yield/status/wrap/running/isyieldable
        + `<close>` 跨 yield（含 yield 穿 pcall、可恢复关闭）。只返回原语。"""
        nm = self.name("co")
        res = self.name("cores")
        self.locals().extend([nm, res])
        n = self.rng.choice(["1", "2", "3"])
        lit = self.rng.choice(INTS + STR)
        kind = self.rng.choice(
            ["gen", "tail", "err", "wrap", "nest", "run", "close", "upval",
             "pcallyield", "coclose", "closeyield"])

        if kind == "gen":  # 生成器：多次 resume 累加
            return (
                f"{ind}local {res} = (function()\n"
                f"{ind}  local {nm} = create(function(seed)\n"
                f"{ind}    local acc = seed\n"
                f"{ind}    for i = 0, {n} do\n"
                f"{ind}      acc = acc + i\n"
                f"{ind}      yield(acc)\n"
                f"{ind}    end\n"
                f"{ind}    return acc\n"
                f"{ind}  end)\n"
                f"{ind}  local out = 0\n"
                f"{ind}  for k = 0, {n} + 1 do\n"
                f"{ind}    local ok, v = resume({nm}, {n})\n"
                f"{ind}    if ok and type(v) == \"number\" then out = out + v end\n"
                f"{ind}  end\n"
                f"{ind}  return out, status({nm})\n"
                f"{ind}end)()")

        if kind == "tail":  # 尾调用形态 yield（return yield(...)）
            return (
                f"{ind}local {res} = (function()\n"
                f"{ind}  local {nm} = create(function(x) return yield(x .. \"!\", x == x) end)\n"
                f"{ind}  local o1, v1, v2 = resume({nm}, {lit})\n"
                f"{ind}  local o2, v3 = resume({nm}, \"tail\")\n"
                f"{ind}  return o1, v1, v2, o2, type(v3), status({nm})\n"
                f"{ind}end)()")

        if kind == "err":  # 协程内 error：位置前缀取协程帧
            elit = self.rng.choice(INTS + ['"a"', '"foo"', "true", "nil"])
            return (
                f"{ind}local {res} = (function()\n"
                f"{ind}  local {nm} = create(function()\n"
                f"{ind}    yield({n})\n"
                f"{ind}    error({elit})\n"
                f"{ind}  end)\n"
                f"{ind}  local o1, v1 = resume({nm})\n"
                f"{ind}  local o2, e2 = resume({nm})\n"
                f"{ind}  local o3, e3 = resume({nm})\n"
                f"{ind}  return o1, v1, o2, type(e2), o3, e3, status({nm})\n"
                f"{ind}end)()")

        if kind == "wrap":  # wrap：多值 + 死协程 raise
            return (
                f"{ind}local {res} = (function()\n"
                f"{ind}  local g = wrap(function(a, b) local c = yield(a + b, a - b) "
                f"return c, c * {n} end)\n"
                f"{ind}  local x1, y1 = g({n}, {n})\n"
                f"{ind}  local x2, y2 = g({n})\n"
                f"{ind}  local o3, e3 = pcall(g, {n})\n"
                f"{ind}  return x1, y1, x2, y2, o3, e3\n"
                f"{ind}end)()")

        if kind == "nest":  # 嵌套 resume：内层 yield 只回到直接调用者
            return (
                f"{ind}local {res} = (function()\n"
                f"{ind}  local log = \"\"\n"
                f"{ind}  local inner = create(function(x)\n"
                f"{ind}    log = log .. \"i\"\n"
                f"{ind}    local y = yield(x + {n})\n"
                f"{ind}    return y + {n}\n"
                f"{ind}  end)\n"
                f"{ind}  local {nm} = create(function()\n"
                f"{ind}    local a1, v1 = resume(inner, {n})\n"
                f"{ind}    log = log .. (a1 and \"t\" or \"f\")\n"
                f"{ind}    local a2, v2 = resume(inner, {n})\n"
                f"{ind}    yield(log, v2, status(inner))\n"
                f"{ind}    return log\n"
                f"{ind}  end)\n"
                f"{ind}  local o1, w1, w2, w3 = resume({nm})\n"
                f"{ind}  local o2, w4 = resume({nm})\n"
                f"{ind}  return o1, w1, w2, w3, o2, w4, status({nm})\n"
                f"{ind}end)()")

        if kind == "run":  # running / isyieldable / 身份比较
            return (
                f"{ind}local {res} = (function()\n"
                f"{ind}  local {nm}\n"
                f"{ind}  {nm} = create(function()\n"
                f"{ind}    local me, im = running()\n"
                f"{ind}    return im, me == {nm}, status(me), isyieldable()\n"
                f"{ind}  end)\n"
                f"{ind}  local o, a, b, c, d = resume({nm})\n"
                f"{ind}  local e = isyieldable()\n"
                f"{ind}  local m2, im2 = running()\n"
                f"{ind}  return o, a, b, c, d, e, im2, type(m2), status({nm})\n"
                f"{ind}end)()")

        if kind == "close":  # <close> 跨 yield：协程返回时才关
            tag = self.rng.choice(["a", "b", "z"])
            return (
                f"{ind}local {res} = (function()\n"
                f"{ind}  local log = \"\"\n"
                f"{ind}  local mt = {{__close = function(s) log = log .. s.v end}}\n"
                f"{ind}  local {nm} = create(function()\n"
                f"{ind}    local x <close> = setmt({{v = \"{tag}\"}}, mt)\n"
                f"{ind}    yield(\"y\")\n"
                f"{ind}    log = log .. \"|mid\"\n"
                f"{ind}    return \"r\"\n"
                f"{ind}  end)\n"
                f"{ind}  local o1, v1 = resume({nm})\n"
                f"{ind}  local o2, v2 = resume({nm})\n"
                f"{ind}  local o3, e3 = resume({nm})\n"
                f"{ind}  return v1, v2, log, o3, status({nm})\n"
                f"{ind}end)()")

        if kind == "closeyield":  # __close 中 yield（M5c-2 Stage 3）
            tag = self.rng.choice(["a", "b", "z"])
            variant = self.rng.randint(0, 4)
            head = (
                f"{ind}local {res} = (function()\n"
                f"{ind}  local log = \"\"\n"
                f"{ind}  local mt = {{__close = function(s) log = log .. s.v "
                f"yield() log = log .. s.v .. \"-\" end}}\n")
            if variant == 0:  # return 处关闭：推迟 poscall
                body = (
                    f"{ind}  local {nm} = create(function()\n"
                    f"{ind}    local x <close> = setmt({{v = \"{tag}\"}}, mt)\n"
                    f"{ind}    return \"r\"\n"
                    f"{ind}  end)\n")
            elif variant == 1:  # 块退出（OP_CLOSE 路径），两变量交替推进
                body = (
                    f"{ind}  local {nm} = create(function()\n"
                    f"{ind}    do\n"
                    f"{ind}      local a <close> = setmt({{v = \"1\"}}, mt)\n"
                    f"{ind}      local b <close> = setmt({{v = \"2\"}}, mt)\n"
                    f"{ind}    end\n"
                    f"{ind}    log = log .. \"|\"\n"
                    f"{ind}    return \"r\"\n"
                    f"{ind}  end)\n")
            elif variant == 2:  # 穿 pcall 的关闭
                body = (
                    f"{ind}  local {nm} = create(function()\n"
                    f"{ind}    local ok = pcall(function()\n"
                    f"{ind}      local x <close> = setmt({{v = \"{tag}\"}}, mt)\n"
                    f"{ind}      return \"inner\"\n"
                    f"{ind}    end)\n"
                    f"{ind}    return ok, log\n"
                    f"{ind}  end)\n")
            elif variant == 3:  # 循环体每轮各关一次
                body = (
                    f"{ind}  local {nm} = create(function()\n"
                    f"{ind}    for i = 1, {n} do\n"
                    f"{ind}      local x <close> = setmt({{v = i}}, mt)\n"
                    f"{ind}      log = log .. i\n"
                    f"{ind}    end\n"
                    f"{ind}    return \"done\"\n"
                    f"{ind}  end)\n")
            else:  # 错误展开到 pcall 边界后才关（收口关闭中 yield）
                body = (
                    f"{ind}  local {nm} = create(function()\n"
                    f"{ind}    local ok, e = pcall(function()\n"
                    f"{ind}      local x <close> = setmt({{v = \"{tag}\"}}, mt)\n"
                    f"{ind}      error(\"boom\")\n"
                    f"{ind}    end)\n"
                    f"{ind}    return ok, type(e), log\n"
                    f"{ind}  end)\n")
            return head + body + (
                f"{ind}  local s = \"\"\n"
                f"{ind}  for k = 1, {n} + 3 do\n"
                f"{ind}    local ok = resume({nm})\n"
                f"{ind}    s = s .. (ok and \"T\" or \"F\")\n"
                f"{ind}  end\n"
                f"{ind}  return s, log, status({nm})\n"
                f"{ind}end)()")

        if kind == "coclose":  # coroutine.close（M5c-2 Stage 2）
            tag = self.rng.choice(["a", "b", "z"])
            variant = self.rng.randint(0, 3)
            head = (
                f"{ind}local {res} = (function()\n"
                f"{ind}  local log = \"\"\n"
                f"{ind}  local mt = {{__close = function(s) log = log .. s.v end}}\n")
            if variant == 0:  # 关已 yield 的协程：__close 应跑一次
                body = (
                    f"{ind}  local {nm} = create(function()\n"
                    f"{ind}    local x <close> = setmt({{v = \"{tag}\"}}, mt)\n"
                    f"{ind}    yield({n})\n"
                    f"{ind}    return \"never\"\n"
                    f"{ind}  end)\n"
                    f"{ind}  local o1 = resume({nm})\n"
                    f"{ind}  local o2, e2 = close({nm})\n"
                    f"{ind}  local o3, e3 = close({nm})\n"
                    f"{ind}  local o4 = resume({nm})\n"
                    f"{ind}  return o1, o2, e2, o3, e3, o4, log, status({nm})\n")
            elif variant == 1:  # 关因错误死亡的协程：返回它的原错误
                body = (
                    f"{ind}  local {nm} = create(function()\n"
                    f"{ind}    local x <close> = setmt({{v = \"{tag}\"}}, mt)\n"
                    f"{ind}    error(\"dead\")\n"
                    f"{ind}  end)\n"
                    f"{ind}  local o1, e1 = resume({nm})\n"
                    f"{ind}  local o2, e2 = close({nm})\n"
                    f"{ind}  return o1, type(e1), o2, type(e2), log, status({nm})\n")
            elif variant == 2:  # 关自己：不返回，协程就此结束
                body = (
                    f"{ind}  local {nm} = create(function()\n"
                    f"{ind}    local x <close> = setmt({{v = \"{tag}\"}}, mt)\n"
                    f"{ind}    close()\n"
                    f"{ind}    log = log .. \"unreachable\"\n"
                    f"{ind}  end)\n"
                    f"{ind}  local o1, v1 = resume({nm})\n"
                    f"{ind}  local o2 = close({nm})\n"
                    f"{ind}  return o1, v1, o2, log, status({nm})\n")
            else:  # 成链关闭（官方 cstack.lua 的形状）：__close 里关上一个
                body = (
                    f"{ind}  local count = 0\n"
                    f"{ind}  local prev = nil\n"
                    f"{ind}  for i = 1, {n} do\n"
                    f"{ind}    local previous = prev\n"
                    f"{ind}    local c = create(function()\n"
                    f"{ind}      local cc <close> = setmt({{v = \"\"}}, "
                    f"{{__close = function(s)\n"
                    f"{ind}        count = count + 1\n"
                    f"{ind}        if previous then\n"
                    f"{ind}          local ok, e = close(previous)\n"
                    f"{ind}          if not ok then count = count * 100 end\n"
                    f"{ind}        end\n"
                    f"{ind}        log = log .. s.v\n"
                    f"{ind}      end}})\n"
                    f"{ind}      yield()\n"
                    f"{ind}    end)\n"
                    f"{ind}    resume(c)\n"
                    f"{ind}    prev = c\n"
                    f"{ind}  end\n"
                    f"{ind}  local ok, e = close(prev)\n"
                    f"{ind}  return ok, count, status(prev)\n")
            return head + body + f"{ind}end)()"

        if kind == "pcallyield":  # yield 穿过 pcall（M5c-2 续延 + 收口关 close）
            tag = self.rng.choice(["a", "b", "z"])
            tail = self.rng.choice(['error("boom")', f'return "fine", {n}'])
            return (
                f"{ind}local {res} = (function()\n"
                f"{ind}  local log = \"\"\n"
                f"{ind}  local mt = {{__close = function(s) log = log .. s.v end}}\n"
                f"{ind}  local {nm} = create(function()\n"
                f"{ind}    local ok, e = pcall(function()\n"
                f"{ind}      local x <close> = setmt({{v = \"{tag}\"}}, mt)\n"
                f"{ind}      yield({n})\n"
                f"{ind}      {tail}\n"
                f"{ind}    end)\n"
                f"{ind}    return ok, type(e), log\n"
                f"{ind}  end)\n"
                f"{ind}  local o1, v1 = resume({nm})\n"
                f"{ind}  local o2, v2, v3, v4 = resume({nm}, {lit})\n"
                f"{ind}  local o3 = resume({nm})\n"
                f"{ind}  return o1, v1, o2, v2, v3, o3, status({nm})\n"
                f"{ind}end)()")

        # upval：协程改写外层局部 + 协程内闭包逃逸
        return (
            f"{ind}local {res} = (function()\n"
            f"{ind}  local n = 0\n"
            f"{ind}  local fns = {{}}\n"
            f"{ind}  local {nm} = create(function()\n"
            f"{ind}    for i = 0, {n} do\n"
            f"{ind}      n = n + i\n"
            f"{ind}      local x = n\n"
            f"{ind}      fns[\"k\" .. i] = function() return x end\n"
            f"{ind}      yield(n)\n"
            f"{ind}    end\n"
            f"{ind}    return n\n"
            f"{ind}  end)\n"
            f"{ind}  local last = 0\n"
            f"{ind}  for k = 0, {n} + 1 do\n"
            f"{ind}    local ok, v = resume({nm})\n"
            f"{ind}    if ok and type(v) == \"number\" then last = v end\n"
            f"{ind}  end\n"
            f"{ind}  return n, last, fns.k0(), fns[\"k\" .. {n}](), status({nm})\n"
            f"{ind}end)()")

    def stmt(self, depth, ind):
        r = self.rng.random()
        if r < 0.09:
            return self.co_stmt(ind)
        if r < 0.18:
            return self.close_stmt(ind)
        if r < 0.33:
            return self.metamethod_stmt(ind)
        if r < 0.47:
            nm = self.name()
            e = self.expr(depth)
            self.locals().append(nm)
            return f"{ind}local {nm} = {e}"
        if r < 0.48:
            # 表（命名/显式键，禁位置列表）
            nm = self.name("t")
            fields = []
            for _ in range(self.rng.randint(0, 3)):
                k = self.rng.choice(["a", "b", "c", "k", "x"])
                fields.append(f"{k} = {self.expr(depth + 1)}")
            self.locals().append(nm)
            self.tables.append(nm)
            return f"{ind}local {nm} = {{ {', '.join(fields)} }}"
        if r < 0.56:
            # 数值 for 累加
            acc = self.name("acc")
            iv = self.name("i")
            lo = self.rng.choice(["0", "1", "-2"])
            hi = self.rng.choice(["3", "5", "10", "20"])
            step = self.rng.choice(["", ", 1", ", 2", ", 3"])
            self.locals().append(acc)
            self.consts.add(iv)
            self.in_loop += 1
            body = f"{ind}  {acc} = {acc} + ({iv} * {self.expr(depth+1)})"
            self.in_loop -= 1
            self.consts.discard(iv)
            return (f"{ind}local {acc} = 0\n{ind}for {iv} = {lo}, {hi}{step} do\n"
                    f"{body}\n{ind}end")
        if r < 0.64:
            # if/elseif/else
            c = self.expr(depth + 1)
            then = self.block(depth + 1, ind=ind + "  ")
            els = self.block(depth + 1, ind=ind + "  ")
            return (f"{ind}if {c} then\n{then}\n{ind}else\n{els}\n{ind}end")
        if r < 0.72:
            # while（带守卫计数，避免死循环）
            g = self.name("g")
            self.locals().append(g)
            self.in_loop += 1
            body = f"{ind}  {g} = {g} - 1"
            self.in_loop -= 1
            return (f"{ind}local {g} = {self.rng.randint(1,5)}\n"
                    f"{ind}while {g} > 0 do\n{body}\n{ind}end")
        if r < 0.80:
            # 局部函数定义（闭包/递归）
            fn = self.name("f")
            arg = self.name("a")
            self.scopes.append([arg])
            body = self.block(depth + 1, ret=True, ind=ind + "  ")
            self.scopes.pop()
            self.locals().append(fn)
            return f"{ind}local function {fn}({arg})\n{body}\n{ind}end"
        if r < 0.86:
            # vararg 定长解包函数
            fn = self.name("vf")
            self.scopes.append([])
            a, b = self.name("p"), self.name("q")
            self.scopes[-1] += [a, b]
            self.locals().append(fn)
            return (f"{ind}local function {fn}(...)\n{ind}  local {a}, {b} = ...\n"
                    f"{ind}  return {a}, {b}\n{ind}end")
        if r < 0.91:
            # 多重赋值
            x, y = self.name(), self.name()
            self.locals().extend([x, y])
            return f"{ind}local {x}, {y} = {self.expr(depth+1)}, {self.expr(depth+1)}"
        if r < 0.96:
            # 给已有局部赋值（非 const）
            muts = [v for sc in self.scopes for v in sc if v not in self.consts]
            if muts:
                v = self.rng.choice(muts)
                return f"{ind}{v} = {self.expr(depth + 1)}"
        # 多返回值解包
        a, b = self.name(), self.name()
        self.locals().extend([a, b])
        return f"{ind}local {a}, {b} = {self.expr(depth+1)}, {self.expr(depth+1)}"

    def program(self):
        body = self.block(0, ret=True)
        return body + "\n"


def gen(seed):
    rng = random.Random(seed)
    return G(rng).program()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, required=True)
    ap.add_argument("--n", type=int, required=True)
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    os.makedirs(a.out, exist_ok=True)
    for i in range(a.n):
        src = gen(a.seed * 1000003 + i)
        with open(os.path.join(a.out, f"vm_{a.seed}_{i}.lua"), "w") as f:
            f.write(src)


if __name__ == "__main__":
    main()
