#!/usr/bin/env python3
"""osgen — os 库差分语料（第十二张网 osdiff 的用例侧）。

**两侧跑同一份程序**（`sides=1`）：os 库一个位置参数都没有，DIALECT 的索引平移
在这里没有对象。这比 math 还干净——math 至少还要给 `select` 补 `SEL0`。

四条"不比值、只比性质"的纪律（都是这个库特有的）：

  * `os.clock()` **只打类型**：它是进程自己的 CPU 时钟，两个进程的数必然不同。
  * `os.tmpname()` **只打形状**：`/tmp/lua_XXXXXX` 的文件名是随机的。打
    "匹配模板"与"能被 os.remove 删掉"这两条与随机无关的性质。
  * `os.execute` 只用**固定退出码**的命令（`exit 0/3/42`）；跑真程序会把
    机器的负载/路径带进输出。不传参那一档比"有没有 shell"（布尔）。
  * `os.exit` **不进网**：它会结束进程，比的是"谁先退出"而不是语义。它的
    语义（布尔/数字两个分支）用单测或子进程批处理覆盖，这里明记一条缺口。

其余全部逐字节比：`os.date` 的格式校验与字段偏移、`os.time` 的**规范回写**、
`os.difftime` 的参数顺序、`os.remove/rename` 的 errno 文案、`os.setlocale` 的
选项校验。
"""
import argparse

SEP = "\x01"

PRELUDE = r"""
local SEP = "\1"
-- **SEL0 是两侧唯一不同的一个字节**：本方言 `select` 是 0-based，参考 1-based。
-- 第一版我写成 `for i = 1, n do select(i, ...)`，于是本侧每一格都把第一个
-- 返回值跳掉、全部渲染成 `R n`（0/142 一致）——这正是 git:AGENTS.md §6 那条
-- "跨侧语料别用跟着索引基变的形状"。计数用 `select("#", …)` 不受基影响。
local SEL0 = @@SEL0@@

local function tag(v)
  local tv = type(v)
  if tv == "string" then return "h" .. SEP .. v .. SEP
  elseif tv == "number" then
    if math.type(v) == "integer" then
      return "i" .. SEP .. tostring(v) .. SEP
    end
    return "d" .. SEP .. tostring(v) .. SEP
  elseif tv == "boolean" then return "b" .. SEP .. tostring(v) .. SEP
  elseif v == nil then return "n" .. SEP .. SEP
  else return "t" .. SEP .. tv .. SEP end
end

local function show(...)
  local out, n = "", select("#", ...)
  for i = SEL0, SEL0 + n - 1 do out = out .. tag(select(i, ...)) end
  return out
end

local function err(m) return "X" .. SEP .. tostring(m) .. SEP end

local function emit(ok, ...)
  if not ok then return err((...)) end
  return "R" .. SEP .. show(...)
end

local function run_one(c)
  if c.e then return emit(pcall(c.e)) end
  if c.n == 0 then return emit(pcall(c.f)) end
  if c.n == 1 then return emit(pcall(c.f, c.a1)) end
  if c.n == 2 then return emit(pcall(c.f, c.a1, c.a2)) end
  return emit(pcall(c.f, c.a1, c.a2, c.a3))
end
"""

# 不随机器变的合法 epoch。负数与 -1 要单列：-1 是参考的"无法表示"哨兵。
EPOCHS = [0, 1, 86399, 86400, 1712345678, -86400, 253402300799]

# 格式档：常规 / UTC / 两字符选项（%Ec %Od %EY）/ 非法 / 末尾孤立 %
FORMATS = ["%Y-%m-%d", "%H:%M:%S", "%j", "%w", "%a", "%b", "%z",
           "!%Y-%m-%d %H:%M:%S", "%Ec", "%Od", "%EY", "%Q", "abc%"]


def table_case(fields: str) -> str:
    """`os.time{...}` 一档，并**把规范化后的字段打出来**。

    参考会把 mktime 归一化的结果写回那张表（month=13 ⇒ 次年 1 月），漏了写回
    这一格就只是"返回的秒数对"，而 `t.month` 仍是 13。
    """
    return (
        "{e=function() local t={" + fields + "} "
        "local v=os.time(t) "
        "return v, t.year, t.month, t.day, t.hour, t.min, t.sec, "
        "t.wday, t.yday, t.isdst end}"
    )


def date_table_case(expr: str) -> str:
    """`os.date("*t", …)` 一档：按**固定顺序**打字段，不比 `pairs` 顺序。

    `pairs` 顺序在这个库上其实也可比（两侧插键顺序相同、种子相同），但那是
    orderdiff 的职责；这张网只钉字段值，免得一处失败被两件事解释。
    """
    return (
        "{e=function() local d=" + expr + " "
        "return d.year, d.month, d.day, d.hour, d.min, d.sec, "
        "d.wday, d.yday, d.isdst end}"
    )


def cases() -> list[str]:
    out = []
    # ---- os.difftime：（t2, t1）的顺序是规格，别想当然 ----
    for a, b in [("100", "40"), ("-5", "5"), ('"100"', "40"), ("1.0", "2"),
                 ("1", "2.5"), ("0", "0"), ('"x"', "1"), ("0x1p62", "0")]:
        out.append(f"{{f=os.difftime, n=2, a1={a}, a2={b}}}")
    # ---- os.date：字段偏移 + 格式校验 + 非法格式 ----
    for t in EPOCHS:
        for f in FORMATS:
            out.append(f'{{f=os.date, n=2, a1="{f}", a2={t}}}')
        out.append(date_table_case(f'os.date("*t", {t})'))
        out.append(date_table_case(f'os.date("!*t", {t})'))
    # 缺省（无第二参）那一档只比形状：它读当前时间
    out.append('{e=function() return type(os.date("%Y")) end}')
    # ---- os.time：规范回写是核心 ----
    for fields in ["year=2020, month=1, day=1",
                   "year=2020, month=13, day=1",
                   "year=2020, month=1, day=32",
                   "year=2020, month=1, day=1, hour=25",
                   "year=2020, month=1, day=1, min=61, sec=61",
                   "year=2020, month=1, day=1, hour=0, isdst=true",
                   "year=2020, month=1, day=1, hour=0, isdst=false",
                   'year="2020", month="1", day="1"',
                   "year=1e18, month=1, day=1",
                   "year=2020.0, month=1, day=1",
                   'year="x", month=1, day=1',
                   "month=1, day=1",
                   "year=2020, day=1",
                   "year=2020, month=1"]:
        out.append(table_case(fields))
    out.append("{e=function() return type(os.time()) end}")
    # ---- 环境与文件系统：errno 文案逐字节 ----
    out.append('{f=os.getenv, n=1, a1="PATH"}')
    out.append('{f=os.getenv, n=1, a1="__NO_SUCH_VAR_M6__"}')
    out.append('{f=os.remove, n=1, a1="/nonexistent_m6_x"}')
    out.append('{f=os.rename, n=2, a1="/nonexistent_m6_a", a2="/nonexistent_m6_b"}')
    out.append('{f=os.setlocale, n=2, a1="C", a2="all"}')
    out.append('{f=os.setlocale, n=2, a1="C", a2="numeric"}')
    out.append('{f=os.setlocale, n=2, a1="C", a2="bogus"}')
    # ---- 性质档 ----
    out.append('{e=function() return type(os.clock()) end}')
    out.append('{e=function() local n=os.tmpname() '
               'local ok=os.remove(n) '
               'return n:match("^/tmp/lua_") ~= nil, #n, ok end}')
    out.append("{f=os.execute, n=0}")
    for code in (0, 3, 42):
        out.append(f'{{f=os.execute, n=1, a1="exit {code}"}}')
    return out


def main() -> int:
    ap = argparse.ArgumentParser()
    # libdiff 在 sides=1 时**不传** --side；留着这个参数只为两边都能被调起来
    ap.add_argument("--side", default=None)
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--n", type=int, default=0)
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    sel0 = 0 if a.side != "ref" else 1
    prelude = PRELUDE.replace("@@SEL0@@", str(sel0))

    body = ",\n  ".join(cases())
    src = (prelude + "\nlocal CASES = {\n  " + body + "\n}\n"
           "\nlocal idx = 0\n"
           # **下标也要用 SEL0**：表字面量在本方言是 0-based，`for i = 1, #CASES`
           # 会从第二个元素开始、再读一个越界槽。这和上面的 `select` 是同一个
           # 根：凡是"位置"都不能写死 1。
           "for i = SEL0, SEL0 + #CASES - 1 do\n"
           "  local c = CASES[i]\n"
           "  idx = idx + 1\n"
           "  local ok, line = pcall(run_one, c)\n"
           "  print(tostring(idx) .. SEP .. (ok and line or err(line)))\n"
           "end\n")
    with open(a.out, "w", encoding="utf-8") as fh:
        fh.write(src)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
