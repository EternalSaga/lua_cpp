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
| 负数/浮点/其他键 | 任意值 | 不变（键空间本来就不受限） |

注：`for i = a, b` 数值 for 循环不涉及语言内建索引，**不变**；
`select('#',…)`、`coroutine.*`、`io.read` 格式等**不变**。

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

## 3. 错误消息与调试

| 项目 | 官方 Lua | 本方言 |
|---|---|---|
| `attempt to …` 中的表/串位置 | 1-based | 0-based |
| `debug.getlocal/setlocal` 变量索引 | 1-based | 0-based |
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

## 5. 二进制格式

- 新魔数：`\x1bLUA CPP 0x01`；整数大小端头自定。
- 与官方 `luac` 产物互不兼容（非目标）。RK 操作数编码按 0-based 寄存器堆重推，
  在 M4 的 `docs/adr/0007` 中定稿。

## 6. 开放问题（M8 前必须关闭）

- **Q1 行号/列号是否也 0-based？** ✅ 已关闭（2026-10-29）：**行列均 0-based，
  语言语义层无例外**，决定性论证是字符串位置已 0-based 带来的内部一致性，
  详见 §3.1。
- **Q2 `string.find` 返回半开区间**是否波及 `gsub` 的替换位置回调？
  当前决定：波及，保持一致。
- **Q3 `#t` 对含 `t[0]=nil` 的表**：border 语义对称平移，无新问题，但转换工具
  无法机械验证，依赖差分 fuzz。
- **Q4 转换工具对 `t[1]` 的歧义**（键 1 是数据还是"第一个元素"）：默认按
  "常量 1 的表访问即首元素"处理，白名单人工复核。
