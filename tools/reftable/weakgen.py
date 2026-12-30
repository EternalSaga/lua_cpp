#!/usr/bin/env python3
"""weakgen — 弱表（`__mode`）差分语料生成（第十四张网 weakdiff 的用例侧）。

**为什么这张网可以 sides=1（两侧同一份程序）**：弱表的判据是"条目还在不在"，
与整数下标无关。语料因此一律用**表键 + 计数**，不打印地址、不依赖 pairs 顺序——
没有任何位置需要映射，这是它比 tablegen 简单得多的原因。

**四条确定性纪律**（破一条就得到一张会随机红的网）：

1. **只许 `collectgarbage("collect")` 强制整轮回收**，不许 `collectgarbage("step", n)`：
   步进量取决于两侧的内存记账口径（git:AGENTS.md §7 的 count 那条），"第几步收掉"不可比。
2. **弱键必须是表**，不能是串：短串进了字符串表就是常驻对象（要等字符串表收缩才
   可能死），拿它当弱键测出来的是字符串表收缩时机，不是弱表语义。
3. **输出里不许有地址**：只报计数与类型，绝不 `tostring(表)`
   （tablegen 第一版就在这一格上漏过地址）。
5. **要活下来的对象必须从创建那一刻起就有强引用**，而且**在"变强"的那一步之前**
   就要有。先入弱表、之后才摘元表/改 `__mode`/用局部变量接住的写法，在
   `--gc-stress` 档下会随机失败（第八批实测三例：常规档全绿，压力档
   `kept=false`、`unhook;n=1`）。这条与 git:AGENTS.md §4.1 同源——压力档不是"更严格的
   测试"，它**改变了 GC 发生的时机**，而弱表的语义本来就依赖时机 ⇒ 语料必须
   对时机免疫，否则比的是"谁的 GC 跑在哪一步"。
6. **不打印 `#t`**：border 是方言里唯一"同一段源码两侧必然差一"的量（方言 border
   = "t[n-1 有、t[n 无]"），sides=1 的网打它只会造出假差异。要观察 border 就另做
   一张 sides=2 的网（tablediff 的 lenhint 那组就是）。
6. **驱动循环必须与下标基无关**：两侧同一份程序，而 `ipairs` 的首下标本身就是方言
   的一部分（参考 1 / 方言 0）⇒ 用 `for _, c in ipairs(CASES)` 天然两侧都覆盖全。
   写死 1 或 0 都会让另一边整体错位（第八批在 tablegen 上栽过一次，这次直接绕开）。

覆盖面（判据来自 lgc.c:595 getmode 与 lgc.c:608 traversetable 的四个分支）：
  * `mode` ∈ k / v / kv / vk / 空串 / 非法字母 / 大写（**不算**）/
    **非串（数字、布尔、nil）** / 含 NUL 的串（`strchr` 语义：`"k\\0v"` 只弱键）/
    带空白的串
  * 活性形状：值只被弱引用 / 值另有强引用 / 键强引用值弱引用 / 键弱引用值强引用
    （ephemeron 的正反两格）/ 值引用弱表自己 / 弱表套弱表 / 同一对象当两张弱表的键
  * **动态改 `__mode`**（参考每轮重读 ⇒ 可观察；第八批差点把它缓存进字段）
  * 摘元表（`setmetatable(t, nil)` 之后应变回强表）
  * 弱表 + `__gc` 终结器（对象进 finobj，本轮不收）
  * 整数键（数组部分）也走一遍——**不做映射**，两侧同值

用法：weakgen.py --seed N --n M --out PATH [--side ref|our]
     （`--side` 收下但忽略：两侧同一份程序；留着是为了将来要映射时不改调用方）
"""
import argparse

DRIVER = r"""-- weakdiff 驱动（由 weakgen.py 生成，勿手改）。两侧同一份程序。
global <const> *
local CASES = {
@@CASES@@
}
-- **循环写法与下标基无关**（理由见模块 docstring 第 4 条）
local no = 0
for _, c in ipairs(CASES) do
  no = no + 1
  local ok, line = pcall(c)
  print(no .. "\x01" .. (ok and tostring(line) or "ERR\x01" .. tostring(line)))
end
"""


def case(body: str) -> str:
    """把用例体包成 `function() ... end`（整体缩进两格，便于读生成的文件）。"""
    indented = "\n".join("  " + ln for ln in body.strip().split("\n"))
    return "function()\n" + indented + "\nend"


# 数条目：不用 pairs 的次序，只数个数
COUNT = "local n = 0\nfor _ in pairs(t) do n = n + 1 end"


def forced() -> list:
    out = []

    # ---- 1) mode 的取值族：合法 / 非法 / 非串 / 含 NUL ----
    for mode in ['"k"', '"v"', '"kv"', '"vk"', '""', '"x"', '"strong"',
                 '"K"', '"V"', '3', 'true', 'nil', '"k\\0v"', '" v"',
                 '"k, v"', '"kvv"', '"\t"',
                 '"k' + chr(92) + '0v"', '"v' + chr(92) + '0k"']:
        out.append(case(f'''
            local m0 = {mode}
            local mt = {{__mode = m0}}
            local t = setmetatable({{}}, mt)
            t[{{}}] = {{}}
            collectgarbage("collect")
            {COUNT}
            return "mode=" .. tostring(m0) .. ";n=" .. n'''))

    # ---- 2) 活性形状：谁还强引用着谁 ----
    out.append(case('''
            local t = setmetatable({}, {__mode = "v"})
            local k, v = {}, {}
            t[k] = v
            k = nil
            collectgarbage("collect")
            local n = 0
            for _ in pairs(t) do n = n + 1 end
            return "v-key-dead-value-alive;n=" .. n'''))
    out.append(case('''
            local t = setmetatable({}, {__mode = "v"})
            local k, v = {}, {}
            t[k] = v
            k, v = nil, nil
            collectgarbage("collect")
            local n = 0
            for _ in pairs(t) do n = n + 1 end
            return "v-both-dead;n=" .. n'''))
    out.append(case('''
            local t = setmetatable({}, {__mode = "v"})
            local v = {}
            local keep = v            -- 值另有强引用
            t[{}] = v
            v = nil
            collectgarbage("collect")
            local n = 0
            for _ in pairs(t) do n = n + 1 end
            return "v-value-kept-alive;n=" .. n .. ",type=" .. type(keep)'''))
    out.append(case('''
            local t = setmetatable({}, {__mode = "k"})
            local v = {}
            t[{}] = v
            v = nil                   -- 值强引用不住，但键是死的
            collectgarbage("collect")
            local n = 0
            for _ in pairs(t) do n = n + 1 end
            return "k-value-strong-ref-gone;n=" .. n'''))
    out.append(case('''
            local t = setmetatable({}, {__mode = "k"})
            local k, v = {}, {}
            local keepk = k           -- 键另有强引用 ⇒ 条目必须留
            t[k] = v
            k, v = nil, nil
            collectgarbage("collect")
            local n = 0
            for _ in pairs(t) do n = n + 1 end
            return "k-key-kept;n=" .. n .. ",type=" .. type(keepk)'''))
    # ephemeron 的经典形状：值引用着弱表自己（值"看着"活着，但键死了就得一起死）
    out.append(case('''
            local t = setmetatable({}, {__mode = "k"})
            local k = {}
            t[k] = {dep = t}
            k = nil
            collectgarbage("collect")
            local n = 0
            for _ in pairs(t) do n = n + 1 end
            return "ephemeron-value-refs-table;n=" .. n'''))
    # ephemeron 传递：值引用另一个"键已死"的弱表条目
    out.append(case('''
            local t = setmetatable({}, {__mode = "k"})
            local k1, k2 = {}, {}
            t[k1] = {}
            t[k2] = {x = t[k1]}
            k1, k2 = nil, nil
            collectgarbage("collect")
            local n = 0
            for _ in pairs(t) do n = n + 1 end
            return "ephemeron-chain;n=" .. n'''))

    # ---- 3) 动态改 __mode（参考每轮重读 ⇒ 可观察）----
    out.append(case('''
            local mt = {__mode = "kv"}
            local t = setmetatable({}, mt)
            t[{}] = {}
            collectgarbage("collect")
            local n1 = 0
            for _ in pairs(t) do n1 = n1 + 1 end
            mt.__mode = "strong"      -- 下一轮起不再弱
            t[{}] = {}
            collectgarbage("collect")
            local n2 = 0
            for _ in pairs(t) do n2 = n2 + 1 end
            return "reread-to-strong;n1=" .. n1 .. ",n2=" .. n2'''))
    out.append(case('''
            local mt = {__mode = "strong"}
            local t = setmetatable({}, mt)
            t[{}] = {}
            collectgarbage("collect")
            local n1 = 0
            for _ in pairs(t) do n1 = n1 + 1 end
            mt.__mode = "v"
            t[{}] = {}
            collectgarbage("collect")
            local n2 = 0
            for _ in pairs(t) do n2 = n2 + 1 end
            return "reread-to-weak;n1=" .. n1 .. ",n2=" .. n2'''))
    out.append(case('''
            local mt = {__mode = "kv"}
            local t = setmetatable({}, mt)
            local k1, v1 = {}, {}
            t[k1] = v1                -- 同上：第一条必须有强引用
            mt.__mode = nil           -- 撤掉模式：下一轮起是强表
            t[{}] = {}
            collectgarbage("collect")
            local n = 0
            for _ in pairs(t) do n = n + 1 end
            return "reread-nil;n=" .. n'''))
    # 摘元表 / 换元表
    out.append(case('''
            local t = setmetatable({}, {__mode = "kv"})
            -- 第一条**从创建起就有强引用**：否则压力档可能在"摘元表"之前就先收一轮
            -- （那时它还是弱表），条目消失，两侧就只是在比"GC 恰好跑在哪一步"
            local k1, v1 = {}, {}
            t[k1] = v1
            setmetatable(t, nil)      -- 摘掉元表 ⇒ 变回强表
            t[{}] = {}
            collectgarbage("collect")
            local n = 0
            for _ in pairs(t) do n = n + 1 end
            return "unhook;n=" .. n'''))
    out.append(case('''
            local t = setmetatable({}, {__mode = "kv"})
            local k1, v1 = {}, {}
            t[k1] = v1                        -- 同上：先有强引用再换元表
            setmetatable(t, {__mode = "v"})   -- 换成只弱值
            t[{}] = {}
            collectgarbage("collect")
            local n = 0
            for _ in pairs(t) do n = n + 1 end
            return "rehook;n=" .. n'''))

    # ---- 4) 弱表套弱表 / 共享对象 ----
    out.append(case('''
            local outer = setmetatable({}, {__mode = "v"})
            local inner = setmetatable({}, {__mode = "kv"})
            outer[{}] = inner
            inner[{}] = {}
            collectgarbage("collect")
            local a, b = 0, 0
            for _ in pairs(outer) do a = a + 1 end
            for _ in pairs(inner) do b = b + 1 end
            return "nested;a=" .. a .. ",b=" .. b'''))
    out.append(case('''
            local t1 = setmetatable({}, {__mode = "k"})
            local t2 = setmetatable({}, {__mode = "v"})
            local k, v = {}, {}
            t1[k] = v  t2[k] = v
            k, v = nil, nil
            collectgarbage("collect")
            local a, b = 0, 0
            for _ in pairs(t1) do a = a + 1 end
            for _ in pairs(t2) do b = b + 1 end
            return "shared;a=" .. a .. ",b=" .. b'''))
    # 弱表自己是别的对象的值（弱表本身也可能被收）
    out.append(case('''
            local holder = setmetatable({}, {__mode = "v"})
            local inner = setmetatable({}, {__mode = "kv"})
            holder[{}] = inner
            inner[{}] = {}
            collectgarbage("collect")
            local a, b = 0, 0
            for _ in pairs(holder) do a = a + 1 end
            for _ in pairs(inner) do b = b + 1 end
            return "weak-holder;a=" .. a .. ",b=" .. b'''))

    # ---- 5) 弱表 + 终结器：对象进 finobj，本轮不收 ----
    out.append(case('''
            local t = setmetatable({}, {__mode = "kv"})
            local n = 0
            do
              local k = setmetatable({}, {__gc = function() n = n + 1 end})
              t[k] = k
              k = nil
            end
            collectgarbage("collect")
            local c1 = 0
            for _ in pairs(t) do c1 = c1 + 1 end
            local e1 = n
            collectgarbage("collect")
            local c2 = 0
            for _ in pairs(t) do c2 = c2 + 1 end
            return "finalizer;c1=" .. c1 .. ",e1=" .. e1 .. ",c2=" .. c2
                 .. ",e2=" .. n'''))

    # ---- 6) 整数键（数组部分）也走一遍：**不做映射**，两侧同值 ----
    out.append(case('''
            local t = setmetatable({}, {__mode = "v"})
            for i = 1, 8 do t[i] = {} end
            collectgarbage("collect")
            local n = 0
            for i = 1, 8 do if t[i] ~= nil then n = n + 1 end end
            -- **不打印 #t**：border 在方言与参考之间本来就差一（方言的 border 是
            -- "t[n-1 有、t[n 无]"），sides=1 的网打印它等于打印一条必然差异。
            return "intkeys;n=" .. n'''))
    out.append(case('''
            local t = setmetatable({}, {__mode = "kv"})
            -- **要活下来的对象必须从创建那一刻起就有强引用**。第一版写的是
            --   for i = 1, 6 do t[i] = {} end  local keep = t[3]
            -- ——常规档过，`--gc-stress` 档挂（kept=false）：压力档可能在
            -- `local keep = t[3]` 之前就回收，那一格已经被清掉了。
            -- "什么时候收"随机 ⇒ 这条用例本身不成立（git:AGENTS.md §4.1 的语料版）。
            local keep = {}
            for i = 1, 6 do t[i] = (i == 3) and keep or {} end
            collectgarbage("collect")
            local n = 0
            for i = 1, 6 do if t[i] ~= nil then n = n + 1 end end
            return "intkeys-one-kept;n=" .. n .. ",kept=" .. tostring(keep ~= nil)
                 -- 同上：不打 #t（border 两侧必然差一）'''))

    return out


def main() -> None:
    ap = argparse.ArgumentParser()
    ap.add_argument("--seed", type=int, default=1)
    ap.add_argument("--n", type=int, default=0)
    ap.add_argument("--side", default="ref")   # 收下但忽略，见 docstring
    ap.add_argument("--out", required=True)
    a = ap.parse_args()
    cases = forced()
    with open(a.out, "w", encoding="utf-8") as f:
        f.write(DRIVER.replace("@@CASES@@", ",\n".join(cases)))


if __name__ == "__main__":
    main()
