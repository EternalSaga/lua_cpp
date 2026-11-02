# 0-based 方言规范（草案，M8 定稿）

原则：**一切数据索引 0-based**。语言语义中与"位置"有关的可观察行为全部改变；
与索引无关的语义与 Lua 5.5 保持一致。本文件是转换工具（`tools/dialect_trans.py`）
和测试套件改造的唯一依据。

## 1. 表

| 项目 | 官方 Lua | 本方言 |
|---|---|---|
| 序列首元素 | `t[1]` | `t[0]` |
| `#t` | border 语义，序列为 `t[1..#t]` | border 语义不变，序列为 `t[0..#t-1]` |
| `ipairs` | 迭代 `1,2,…` 直到 nil | 迭代 `0,1,…` 直到 nil |
| `table.unpack(t,i,j)` | 默认 `1, #t` | 默认 `0, #t-1` |
| `table.insert(t,v)` | 追加到 `#t+1` | 追加到 `#t`（即索引 `#t` 处，0-based 的"下一个空位"） |
| `table.move/list` 等位置参数 | 1-based | 0-based |
| `select(i, ...)` | `i` 是 1-based 实参下标（`select(1,…)` 取首个） | `i` 是 **0-based**（`select(0,…)` 取首个）；**负数与越界语义不变**（`-1` 仍是最后一个） |
| 负数/浮点/其他键 | 任意值 | 不变（键空间本来就不受限） |

**表键平移的全域（ADR-0012 §1）**：参考键 `k` ↔ 方言键 `k-1`，**对所有整数 k
成立**（含 `k <= 0` 与 `k = maxint`）——表键没有"从尾部数"这回事，所以这里与
字符串库的映射（`p > 0 → p-1; p <= 0 → 原样`）**不是同一条规则**。两个推论：
① `#t` 是**计数**，自己不平移，平移发生在"把 `#t` 当索引用"的那一处（参考里
`luaL_len` 的 5 个消费者全是当末下标用，5 处都要 −1）；② 映射**不是满射**——
参考键 `minI` 在方言侧无法表示，官方 `sort.lua` 有 `[minI]=1` 这类键，M8 转换
到那几行走人工分支。

注：`for i = a, b` 数值 for 循环不涉及语言内建索引，**不变**；
`coroutine.*`、`io.read` 格式等**不变**。`select` 只有 `'#'` 形式（返回计数）
不变，整数形式跟着索引翻到 0-based。

> **`select` 的改法是一次可验证的平移，不是重新定义**（lbaselib.c `luaB_select`）：
> 参考算 `start = i - 1`，方言算 `start = i`，其余分支（`start < 0` 报
> `index out of range`、`start` 超过实参个数则**夹取并返回 0 个值**而不是报错、
> 负数 `-k` 取末尾 k 个）逐字照抄。于是 `select(0,a,b,c)`→`a,b,c`、
> `select(-1,a,b,c)`→`c`、`select(-4,a,b,c)` 报错、`select(9,…)` 返回空，
> 与参考的 `select(1/−1/−4/9,…)` 一一对应。
> 另一个照抄的细节：`'#'` 判定只看**首字符**（`*lua_tostring(L,1) == '#'`），
> 所以 `select("#xyz", …)` 也返回计数（实测为真），不是 bug。

## 2. 字符串

| 项目 | 官方 Lua | 本方言 |
|---|---|---|
| `string.sub(s,i[,j])` | 1-based 闭区间，负数从尾部数（-1 = 最后） | 0-based 闭区间，负数从尾部数（区间 `[-len, len-1]`） |
| `string.byte(s[,i[,j]])` | 1-based | 0-based |
| `string.char` | 无位置参数 | 不变 |
| `string.find` 返回值 | `(s, e)` 1-based 闭区间 | `(s, e)` **0-based 半开区间 `[s, e)`**（见开放问题 Q2） |
| `string.find(s,p[,init[,plain]])` | init 1-based | init 0-based |
| `string.gsub` 的 `init` | 1-based | 0-based |
| `utf8.offset/len/codepoint/codes` | 位置 1-based | 位置 0-based |
| `string.unpack` 返回的"下一位置" | 1-based | **0-based 偏移**（= 已消费字节数，与 `find` 半开区间同构） |
| 模式匹配中 `^` 锚定位置 | 1 | 0 |
| **`pairs`/`next` 迭代顺序** | 随 hash 分布与 seed（语言层面"未指定"，实现层面确定） | **与参考逐位一致**：`luaS_hash`/表布局/seed 消费照抄，harness 固定 seed 对拍（ADR-0009 判据修正——hash 是可观测规格，禁换） |

**有意的 quirk 消除**（1-based 修正 hack 的副产品，0-based 下自然消失，
strdiff 语料避开、此处定案）：① `posrelatI` 的 `pos==0→1` 特例——方言
`0` 即首字符；② 参考 `string.byte(s, 0)`（i=0 且 j 省略）返回**空**——
j 默认取**原始** i=0 经 `getendpos` 得空区间，而起点被特例修正为 1，
两端不一致；方言 `byte(s, 0)` 返回首字符 1 字节（j 默认 = i，两端一致）；
③ 参考 `sub/byte` 的 `j=0` 表"空区间"——方言 `j=0` 是"只取首字符"，
空区间写作 `j < i`（转换工具对 end 位 `j==0` 须特判，已记 ADR-0009）。
| **浮点 I/O locale** | 随进程 locale（`strtod`/`snprintf`/`lua_getlocaledecpoint`） | **恒 C locale**（小数点恒 `.`，见下） |
| `tostring` 浮点格式 | `%.15g` 读回验证，不等则 `%.17g`（5.5 算法） | **同算法同输出**（引擎换 dragon4+fast_float，ADR-0009） |

`string.find` 采用半开区间的理由：与 C++/Rust 的 `[begin, end)` 惯例及
`std::string_view::substr(pos, len)` 直接互操作；`e - s` 即匹配长度，无需 +1。

**浮点 I/O 钉死 C locale**（2026-10-29，ADR-0009）：参考 Lua 的
`tonumber`/`tostring`/`string.format("%g")` 走 locale 敏感的 `strtod`/
`snprintf`，小数点随 locale 漂移——对游戏引擎是特性缺失而非特性。本方言
规定浮点词法与输出**恒用 `.`**，不接受 locale 小数点。差分测试双方均在
C locale 下运行，故此条与参考在测试环境内逐字节一致；非 C locale 进程中的
行为差异是**有意的方言收紧**。`string.char`/`%c` 等字节操作不受影响。

### 2.4 `arg`（CLI 传给脚本的参数表）

参考 `lua.c:191` 建表：`arg[0]` = 脚本名、`arg[1..n]` = 脚本参数、
`arg[-1..]` = 脚本名之前的参数。**方言整体平移 −1**：

| | 参考 | 方言 |
|---|---|---|
| 脚本名 | `arg[0]` | `arg[-1]` |
| 第 1 个脚本参数 | `arg[1]` | `arg[0]` |
| 脚本名之前的参数 | `arg[-1]`、`arg[-2]`… | `arg[-2]`、`arg[-3]`… |
| `#arg` | 参数个数 n | **同一个 n** |

`#arg` 两侧同值不是巧合：参考的数组部分是 1..n，方言是 0..n-1，而 `#` 在方言
里从 0 数起（§1），border 都是 n。

**常量键那一半不需要特例**：`arg[1]` 在源码里就是"常量 1 的表访问"，按 §7 Q4
已定的规则（常量键即首元素 ⇒ 平移）自动变成 `arg[0]`。

**但"完全不需要特例"是错的**（我 2026-11-02 先这么写过，读了官方 `main.lua:23-27`
之后收回）。那里找解释器路径的惯用法是**变索引扫描**：

```lua
local i = 0
while arg[i] do i = i - 1 end
progname = arg[i+1]        -- 参考：i 停在最低存在索引的下界，i+1 就是它
```

实测参考（`lua scan.lua x y`）：`i` 终值 −2，`arg[i+1]` = `arg[-1]` = 解释器路径。
方言里脚本名在 `arg[-1]`、解释器在 `arg[-2]` ⇒ **要平移的是循环初值**
（`local i = 0` → `local i = -1`），而 `arg[i+1]` 一个字都不许动。
`i` 是变量，Q4 那条"常量键 ⇒ 平移"覆盖不到它。

**M8 的已知特例清单里加一条**：`arg` 上的**下界扫描循环**（形如
`local i = <常量>; while arg[i] do i = i - 1 end`）⇒ 平移那个常量。
官方套件里就这一处（`main.lua`），命中面很窄，但**必须显式列出来**——
"机械规则覆盖不了"与"不用管"是两回事，前者要写进转换器，后者会静默跑偏。

（`arg` 在主 chunk 免声明，见 §6。这一条此前**根本没实现**：实测严格档下
`arg` 直接 not declared，而本节与 §6 都写着它有。2026-11-02 补上，实现是
**从"实际装上的全局"推导**，见 §6。）

## 3. 错误消息与调试

| 项目 | 官方 Lua | 本方言 |
|---|---|---|
| `attempt to …` 中的表/串位置 | 1-based | 0-based |
| `debug.getlocal/setlocal` 变量索引 | 1-based | 0-based；**负数不平移**（`-1` 仍是第一个变长实参，与 `select` 同规） |
| `debug.getupvalue/setupvalue/upvalueid/upvaluejoin` 上值索引 | 1-based | 0-based（与上一行同族，两侧对负数都判"无效索引"） |
| `debug.getinfo.currentline` 等行号 | 1-based | **0-based**（C 函数哨兵用 -1，行号域为 `[-1, ∞)`） |
| `debug.sethook` 计数 | 无索引语义 | 不变 |
| 报错格式 `file:LINE:COL: msg` | LINE/COL 1-based | **LINE/COL 均 0-based**（语言语义层无例外；终端点击跳转是 CLI 格式化器的展示选项，见 §3.1） |

### 3.1 为什么行列也 0-based（Q1 定稿）

决定性理由不是"彻底"，是**内部一致性**：本方言的字符串位置已定为 0-based
（§2），而列号就是"字符在行内的位置"——列若保持 1-based，脚本从错误列切源码
就得写 `line:sub(col-1)`，列与 `sub` 的基不一致，是专门的 off-by-one 制造器。
列必须 0-based；"列 0 行 1"则是同一报错串里两套基，最糟。行号只能跟走。

外部惯例没那么硬：LSP 协议本身 0-based，vim/emacs 内部 0-based（仅显示 +1）。
真正 1-based 的只有 `file:line:col` 终端可点击文本的解析约定——这是 CLI 报错
**格式化器**的展示层问题：默认按方言输出 0-based；提供 `--diagnostics=1based`
选项供编辑器点击跳转，不改变任何脚本可见语义。

## 4. C 栈 / FFI

- 新 FFI 无"栈索引"概念：宿主函数收到类型化只读参数视图，**slot 0 = 第一个参数**
  （官方 C API 的 `lua_tostring(L, 1)` 对应本方言 slot 0）。
- 伪索引（`LUA_REGISTRYINDEX` 等）删除；注册表是显式对象。
- `lua_yieldk`/可 yield C 函数机制删除（宪法 5）。
- **外部值（ADR-0015）**：宿主注册的强类型标量（如 `entity`）是一个值种类，
  不是数字。四条可观测规则：
  1. `type(v)` 返回**注册时的短名**（`"entity"`），不是 `"userdata"`——
     这是一个方言偏离，依赖 `type(x) == "userdata"` 的代码会走错分支。
  2. `tostring(v)` 是 `<短名>:<十进制值>`（`entity:1024`），**不含地址**。
  3. 相等与表键**按值**：`v1 == v2` 与 `t[v]` 都只看 (类型, 值) 二元组；
     不同类型即使数值相同也不相等。
  4. 不能参与算术；把它传给期望别的类型的参数会报
     `bad argument #N to 'f' (<短名> expected, got <另一个短名>)`。

## 5. 二进制格式（ADR-0007 定稿）

- 线上格式照抄 5.5.1（MSB varint、zigzag、字符串去重、对齐、探针自检），
  签名保留 `\x1bLua`，**版本字节 0xD5**：与参考 chunk 双向互斥，
  都报 `version mismatch`（非目标：互读对方产物）。
- 方言差异：linedefined 用 zigzag（主 chunk 哨兵 -1）；行号语义 0-based。
- 指令集与参考逐位同构（85 opcode 机械提取）；寄存器堆本就 0-based。
  全局访问在字节码层仍是 `_ENV` 索引，槽位化是 JIT 层的事（ADR-0011）。

## 6. 全局声明（ADR-0011，已拍板）

- **禁隐式全局**：未声明名字的读与写均为编译错误
  （`variable 'x' not declared`，语义错误通道：无 near、行号取最后
  消费 token 行）。局部语义不变（`local` 照旧，块作用域）。
- **`global` 语句**沿用 5.5 机制（compat 模式：`global` 非保留字，
  上下文识别）：`global a, b <const> = ...`、`global *`（collective，
  声明"全部名字已声明"= 兼容模式开关）、`global function f() ... end`。
- **stdlib 免声明名单**：严格模式下**当前真的装上了哪些全局**，就免声明哪些
  名字（`print`/`pairs`/`string`/…，以及 CLI 建的 `arg`）。
  **名单是推导的，不是手抄的**：`VM::collect_global_names` 走一遍 `globals` 表。
  ADR-0011 §91 原本要的是"名单版本化 + 启动时与 openlibs 一致性断言"——
  **推导比断言更强**：根本没有第二份名单可以漂移（AGENTS §4"推导值不落盘"）。
  三个后果都是刻意的：① 将来 `libs::open` 做逐库裁剪时名单自动跟上，不会出现
  "编译期放过 `io.open`、运行期没有 io"；② `require` 出来的模块名**不在**名单里
  （那是运行期写全局，不是声明），要免声明得写 `global foo`；③ 名单只影响
  **编译期报错**，不改任何运行期可观测行为，所以差分网不受影响。
  （本节此前写的是"由编译器内建预声明，名单见 ADR-0012"——**两处都错**：
  ADR-0012 是 table 子系统，而且**机制当时压根没实现**。2026-11-02 更正。）
- **严格只管编译期名字解析**：`_G.x = 1`、`_G[k] = v`、`t.name = v`
  是表索引写，不受影响——这是官方惯用法的逃生门。
- **兼容模式**：`--lua55-compat` 旗标（或 chunk 首行 `global *`）恢复
  参考语义；差分网双模式常跑。
- **转换工具（M8）**：同行前置 `global a, b, c; `——零行号漂移；
  collect 两遍幂等验证。
- **JIT 层次纪律**：字节码与参考同构（全局 = `_ENV` 索引），声明表
  槽位化在 JIT 层降级 + `_G` 写守卫——指令级对拍网不受方言影响。

## 7. 开放问题（M8 前必须关闭）

- **Q1 行号/列号是否也 0-based？** ✅ 已关闭（2026-10-29）：**行列均 0-based，
  语言语义层无例外**，决定性论证是字符串位置已 0-based 带来的内部一致性，
  详见 §3.1。
- **Q2 `string.find` 返回半开区间**是否波及 `gsub` 的替换位置回调？
  当前决定：波及，保持一致。
- **Q3 `#t` 对含 `t[0]=nil` 的表**：border 语义对称平移，无新问题，但转换工具
  无法机械验证，依赖差分 fuzz。
- **Q4 转换工具对 `t[1]` 的歧义**（键 1 是数据还是"第一个元素"）：默认按
  "常量 1 的表访问即首元素"处理，白名单人工复核。
