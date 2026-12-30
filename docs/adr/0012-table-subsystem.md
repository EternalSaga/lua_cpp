# ADR-0012: 表库——整数键平移的全域、逐函数站点清单、sort 的算法逐位规格

日期：2026-10-30 ｜ 状态：已接受 ｜ 关联：ADR-0001（差分对拍）、ADR-0009（hash/长度可观测面）、ADR-0011（严格档）

## 上下文

M6 第七批之后做 `table`（8 个函数：`concat create insert pack unpack remove move sort`，
注意 5.5 比 5.4 多了 `table.create`）。DIALECT.md §1 当时只有三条笼统规则
（`unpack` 默认 `0,#t-1`、`insert` 追加到 `#t`、位置参数 0-based），而 ltablib.c
里有 **23 处**把"下标"与"计数"混用的地方：`#t` 在 1-based 下**同时是元素个数和
末元素下标**，这两个身份在 0-based 下分开了（个数不变、末下标 −1），每一个消费者
都要单独决定它用的是哪个身份。抄错一处不会崩，只会让某个边界值差 1——正是差分网
最该抓、而单测最容易写漏的那类错。

开工前对参考做了三轮实测（`/tmp/opencode/tp{1,2,3}.lua`，本文所有"实测"都指这三
轮，跑的是 `$REFDIR/refrun`），实现之后又补了两轮（`__len` 的返回值一族、库函数回
调时的让出行为）。这些轮次里有**四条我原先推错**的结论，都记在下面（§2 之后那
节），因为它们各自代表一种典型的错法。

## 决策

### 1. 平移规则的全域：整数键**全体** −1，与字符串库不同

> 参考键 `k` ↔ 方言键 `k - 1`，**对所有整数 k 成立**（含 `k <= 0`、`k = maxint`）。

这与字符串库的映射**不是一条规则**：那里 `p <= 0` 表示"从尾部数"，平移会改变
语义，所以 matchgen 的映射是 `p > 0 → p-1; p <= 0 → 原样`。表键没有"从尾算"
这回事，`{[0]=x}` 在方言侧就是 `{[-1]=x}`。⇒ **table 网的映射对全体整数生效**，
照 matchgen 的 `p>0` 判断写会漏掉负键与 0 键。

**推论 1**：`#t` 是**计数**（border 语义两侧同值），它自己不平移；平移发生在
"把 `#t` 的结果当索引用"的那一处。参考里 `luaL_len` 的返回值有 5 个消费者
（insert/remove/concat/unpack/sort），**5 处全是"当末下标用"**，因此 5 处都要 −1。

**推论 2（映射不是满射，记进 M8 的债）**：参考键 `minI` 在方言侧需要
`minI - 1`，**下溢不可表示**。官方 `sort.lua:110,175,182-186` 有 `[minI]=1` 这类
键，M8 机械转换到那几行必须走人工分支。本网刻意不生成 `minI` 键（生成器夹取到
`minI + 1`），并在 ADR 里记下这个覆盖缺口——**不是"两侧一致所以不测"，是"方言
压根没有对应程序"**。

### 2. 站点清单（ltablib.c 逐函数，实测依据在括号里）

| # | 参考 | 方言 | 依据 |
|---|---|---|---|
| 1 | `aux_getn` = `#t`，1-based 下同时是末元素下标 | 末元素下标 = `#t - 1` | 5 个消费者全中 |
| 2 | insert：`e = #t + 1`（首个空位） | `e = #t` | A1/A2 |
| 3 | insert 2 参：写 `t[#t+1]` | 写 `t[#t]` | A2b |
| 4 | insert 3 参界：`pos ∈ [1, #t+1]` | `pos ∈ [0, #t]` | A5 合法、A6/A7/A8 报错 |
| 5 | insert 移位：`for i=e; i>pos; i--: t[i]=t[i-1]` | 同形（下标全体 −1） | A3b |
| 6 | insert 参数量：`lua_gettop` 判 2/3，**显式 nil 计入** | 同（`narg`） | A10b 四参含 nil 仍报错 |
| 7 | remove：默认 `pos = #t`（末下标） | 默认 `pos = #t - 1` | B1 |
| 8 | remove 界：`pos ≠ 默认` 时校验 `pos ∈ [1, #t+1]` | 校验 `pos ∈ [0, #t]` | B4 合法、B5 报错、B7/B8 空表两侧同点 |
| 9 | concat：`last = #t`；`i` 默认 1 | `last = #t - 1`；`i` 默认 0 | C1–C4 |
| 10 | concat 报错文案里的 `%I` | **打方言下标**（−1） | C9 参考 "index 2" ↔ 方言 "index 1" |
| 11 | concat 空区间判据 `i == last` | 同形 | C5/C6（`i>e` 返回空串，不报错） |
| 12 | unpack：`i` 默认 1、`e` 默认 `#t` | `i` 默认 0、`e` 默认 `#t-1` | D6–D8 |
| 13 | unpack：`n = e - i` 是"个数−1"，返回 `(int)n` | 同（**个数不平移**） | D9–D14 |
| 14 | pack：`t[i]` for `i = n..1`；`t.n = n` | `t[i]` for `i = n-1..0`；**`n` 不平移** | D1–D5/D17 |
| 15 | move：`f/e/t` 三个位置参数 | 各 −1 | E1–E3、I7（负目标） |
| 16 | move 溢出界 `f > 0 \|\| e < MAXINT + f` | **同形**（判的是溢出，不是合法性） | J5 |
| 17 | move 方向判据 `t > e \|\| t <= f \|\| (tt≠1 && !lua_compare(OPEQ))` | **同形**（全体下标平移保序） | E18/E19 |
| 18 | sort：`auxsort(L, 1, n)` | `auxsort(L, 0, n-1)` | F4/F15 |
| 19 | sort：`n > 1` 与 `n < INT_MAX` 判的是**计数** | 同（不平移） | F1/F2/F3 |
| 20 | sort 内部 `IdxT` 算术 | 起点改 0，其余逐字照抄 | F15–F17 比较序列 |
| 21 | create：两个参数是**容量**不是下标 | **完全不平移** | G1–G16 |
| 22 | `checktab` 只对**非表**生效（表无条件通过） | 同 | K1–K6 |
| 23 | `luaL_len` 的 `__len` 返回的是计数 | 不平移 | I8 |

**四条被实测推翻的预判**（各自代表一种典型错法）：

- **`{1,nil,3}` 的 `#t` 是 1，不是 3**。我按"数组部分装到 3"推的，实际 5.5.1 的
  `luaH_getn`（ltable.c:1301）从 `lenhint = asize/2` 起步、先探邻域再二分，
  hint=1 时 `t[1]` 在场、往后一步 `t[2]` 空 → 返回 1。**错在拿"布局"推"结果"**：
  border 不是最大键，是搜索算法的输出。本侧 `t_len` 的搜索过程是同款（含
  `newasize/2` 那个初始 hint，见 `resize`），**但融合路径漏了**：
  `new_table(asize, nsize)` 是"new+resize 一步走"，只照了 `luaH_new`（hint=0）
  没照 `luaH_resize`（hint=asize/2），于是 `#{1,nil,nil,4,5,6,7,8}` 参考 8、
  本侧 1。这条从 M1 就在，orderdiff 的带洞表用例没覆盖"洞在上半区"的形状，
  所以 250 行一直绿着。
  **本条最初写的是"不需要改代码"，那句是错的**——我当时只核对了 `resize` 那一处
  就宣布全对，没核对 `new_table`。"查了一处就宣布全对"才是这条预判真正的教训。
  另外 **`table.create` 是第一个能从 Lua 侧稳定观察 hint 的入口**（G1：
  `#table.create(5) == 0`；I9：写 `t[5]` 之后仍是 0，写 `t[1]` 之后才是 1），
  网里已钉住。
- **`checktab` 对表无条件通过**。我准备测"只有 `__index` 的表能不能过 insert"，
  实测根本不查——`if (tp != LUA_TTABLE)` 那一层就返回了。所以"半吊子元表"这一族
  只对**非表**有意义（串、数字、函数、nil）。
- **`table.move` 的 `__eq` 恰好调一次，且方向不可由结果观察**。我原本想用"目标表
  内容"验证升序/降序分支，实测两种分支结果相同（源表与目标表不同时区间不重叠，
  方向无从体现；相同时 `tt == 1` 又短路了 `__eq`）。**唯一可观察面是"用户的
  `__eq` 有没有被调用、调用几次"**（E15a 同表 0 次、E15b/c 异表 1 次）——所以
  网里那一格必须用带副作用的 `__eq` 计数，不能比结果表。
- **`luaL_len` 的 `lua_tointegerx` 做串强转**。我读 lvm.h 时把 `tointeger` 当成
  "只认整数与整值浮点"（那是 `tointegerns` 的语义），于是 `obj_len` 用了不转的
  那一支。而 lvm.h:61 的注释原话是 **"including string coercion"**——名字里那个
  `ns` = no string coercion，恰恰说明**不带后缀的那支是带的**。实测（`__len` 的
  返回值 → 长度）：`"3"`→3、`" 3"`→3、`"1e1"`→10、`"0x10"`→16，而 `"3.5"`/
  `"3x"`/`""`/`2.5`/`nil`/`true` 报 "object length is not an integer"。
  **只有 `__len` 返回数字串那几格会响**，所以网里点名生成了它们。
  教训：**读宏名推语义，不如读它旁边那行注释**；而"两种 tointeger"这种成对命名，
  抄之前先问一句"另一个存在的理由是什么"。

### 3. `table.sort` 是**算法逐位规格**，不是"排出来有序就行"

`partition`/`auxsort` 是用户可观察的：比较器是 Lua 函数，**它被调用的次数、顺序、
每次收到的两个值**都是可观察行为（`sort.lua` 与真实代码都靠这个诊断比较器）。
所以本函数不许"换个更稳的排序再对拍结果"，必须逐字照抄 Sedgewick 那套分区，
包括：

- `partition` 里**两处** `invalid order function for sorting`（`i == up - 1` 与
  `j < i`），少一处就是"比较器写错了但不报错"的假宽容。实测触发形状：恒 `true`
  的比较器在 n≥10 时报（F26b/F26o），恒 `false` 的 n≤10 **不报**（F26g–F26n），
  "每 7 次说谎一次"在 n=30 时报（F26e）。
- 栈纪律照抄：`auxsort` 在 `[P, P, a[up-1]]` 上 `set2` 消耗两个、`partition`
  以"P 在栈顶"为前提并在返回时消耗掉它。**本侧用显式槽位区间实现同一纪律**，
  且 `vm.top()` 必须始终盖过所有临时槽（git:AGENTS.md §4.3：新对象挂上根之前不许遇到
  GC；比较器一调用就可能推进 GC）。
- `RANLIMIT = 100` 的随机主元只在 `up - lo >= RANLIMIT && rnd != 0` 时生效，而
  `rnd` 只可能被"分区失衡" `(up-lo)/128 > n` 改写 ⇒ **n ≤ 128 时全程确定性**。
  参考的 `l_randomizePivot` 是 `luaL_makeseed`（每进程随机），n > 128 连参考自己
  都不复现。⇒ **网只用 n ≤ 128 的数组**（本网取 ≤ 40），n > 128 那档本侧接自己
  的随机引擎，行为记进 git:AGENTS.md §7 的不可对拍面。
- 比较器**恒收 2 个实参**（F27c），无比较器时走 `lessthan`（含 `__lt`，
  数字与串比较报 `attempt to compare number with string`，F6/F7）。

### 4. 报错文案与参数号（实测矩阵，进 namediff 语料）

```
table.insert()              bad argument #1 to 'insert' (table expected, got no value)
table.insert({1,2,3})       wrong number of arguments to 'insert'        ← 不是 bad argument
table.insert({1,2,3},5,'x') bad argument #2 to 'insert' (position out of bounds)
table.insert({1,2,3},2.5,'x') bad argument #2 to 'insert' (number has no integer representation)
table.insert("s",1,"x")     bad argument #1 to 'insert' (table expected, got string)
table.remove({1,2,3},5)     bad argument #2 to 'remove' (position out of bounds)
table.concat({1,{},3})      invalid value (table) at index 1 in table for 'concat'   ← 方言下标
table.concat({1,2},{})      bad argument #2 to 'concat' (string expected, got table)
table.unpack({},1,maxint)   too many results to unpack
table.move(1,2,3,4)         bad argument #2 to 'move' (number expected, got no value) ← f 先于 checktab
table.move({},1,2,maxint)   bad argument #4 to 'move' (destination wrap around)
table.move({},minint,1,1)   bad argument #3 to 'move' (too many elements to move)
table.sort({1,2},3)         bad argument #2 to 'sort' (function expected, got number)
table.sort({},3)            不报错（n>1 的门在类型检查之前）
table.create()              bad argument #1 to 'create' (number expected, got no value)
table.create(-1)            bad argument #1 to 'create' (out of range)   ← 无符号比较，负数即超界
table.create(0,2^31-1)      table overflow                               ← 无位置前缀（luaG_runerror）
<object length 非整数>      object length is not an integer
```

`table.sort({1}, 3)` 与 `table.sort({}, 3)` **都不报错**：`sort` 先算 `n = #t`，
`n > 1` 不成立就直接返回，第二参的类型检查在门之后（F1/F2）。这条最容易"顺手
写对成先检查类型"，网里必须有格子。

### 5. 后果与验收

- 新网 **tablediff**（第十三张）：两侧各生成一份程序，**表键与位置实参全体 −1
  平移**（不是 matchgen 的 `p>0` 条件式），输出侧把方言下标映射回参考系再比。
  sort 的判据是**比较序列**（值对，天然与坐标系无关）+ 排序结果 + `__eq`/`__index`/
  `__newindex` 调用计数。数组长度上限 40（§3 的确定性论证）。
- `libs::open()` 顺手拆成逐库入口（ADR-0008 要求"逐库可裁剪"，现在只有 5 个库，
  成本最低的时刻就是现在）。
- 已知不可对拍面（写进 git:AGENTS.md §7）：n > 128 的 sort 随机主元；`minI` 键无方言像；
  `table.create` 的**可分配容量上限**（内存口径，不是语义）——网里因此只保留"在分配
  之前就报错"的那些边界，"合法但巨大"的容量夹到 2^20。
- **语料刻意不含让出点**（比较器与元方法都是纯函数）。原因是一条**跨库的既有偏差**：
  参考的 `lua_call` 是不可让出的 C 边界，库函数回调 Lua（sort 的比较器、concat /
  unpack 的 `__index`、insert 的 `__newindex`、gsub 的替换函数）时一律报
  `attempt to yield across a C-call boundary`，而本侧 `VM::call` 只加计数限深的
  `CCallGuard`、没进不可让出区，于是那些形状**安静地挂起**。这不是表库引入的，修它
  要一张"每个库 × 每个让出点 × 该不该报错"的矩阵（含 `pcall` / `xpcall` /
  `coroutine.resume` 三条**该让出**的反面对照），已排进 PLAN 的 M6 待办（package 之后）。
  本批只把五个实测形状记进 PLAN，不在表库里补半条。
