# ADR-0010: 编译器前端（M3）——内存模型、AST 纯度、错误通道、差分策略

- 状态：已接受（M3a 词法 + M3b arena/解析器均已落地）
- 相关：宪法 4（错误双通道）、ADR-0009（可观测性判据）、DIALECT.md（0-based）

## 背景

lparser.c 是单趟流式编译（无 AST，`expdesc` 里塞满寄存器/跳转/常量池）。
lua_cpp 要造 AST（M4 codegen、诊断、未来工具链都需要），前端架构必须先定。
外部评审给了五条建议（arena、AST 纯度、四个 Lua 语法暗礁、TRY 宏、
无 VM 验收法），逐条裁决如下。

## 决定

### 1. AST 内存模型：手写单调 arena，节点平凡析构 —— 采纳（M3b 落地）

- 节点全部 arena 分配；编译完成/出错 `reset()` O(1) 批量释放。
- **节点内禁止非平凡成员**（std::string/std::vector/智能指针）：子节点用
  arena 上的 `Vec<T*>`，标识符/字面量用 `string_view`（指向源码缓冲或
  arena）。平凡析构 ⇒ `reset()` 无 UB，错误早退无析构链。
- 拒绝 `unique_ptr` 树：深链表达式（`a+b+c+...`）出错回滚时链式析构
  打穿 C++ 栈，且每节点一次 malloc 的碎片与 cache miss 不可接受。
- 拒绝 `std::variant` 顶层：节点经 `Vec<Node*>` 指针引用，尺寸不互相
  撑大；tagged 基类（`Kind kind; Span span;`）对 M4 codegen 的分发更顺。

### 2. AST 只记语法真值，字节码概念零渗入 —— 采纳

`expdesc` 的 VNONRELOC/VK/VJMP 一律不进 AST。多返回值截断规则
（参数表末位展开、括号强制单值、`local x,y=f()` 调 2）由 AST 忠实记录
`ParenExpr`/`CallExpr` 位置，**决策推迟到 M4 codegen**（对应参考的
`luaK_exp2nextreg` 时机）。

### 3. 四个暗礁的处置

- **前导括号歧义**（`a = b\n(f)()` 是调用延续）：参考本就没有行敏感
  逻辑——照抄 token 驱动即天然正确。词法器**不得**暴露"行首"概念。
- **多返回值上下文**：见第 2 条。
- **goto/label 校验**：AST 只存 `GotoStmt/LabelStmt`；函数体解析完后
  跑轻量验证 pass。⚠️ **错误检出顺序必须对齐参考**：参考在"局部变量
  声明点"报 `jumps into the scope of local`、在"函数末尾"报
  `no visible label`——同一段代码两种错并存时，报哪个是可观测行为，
  验证 pass 要按参考的时序复刻（M3b 对拍定案）。
- **源码位置**：节点只存半开字节区间 `Span{start,end}`；行表
  `line_offsets` + 二分渲染。**注意**：5.5.1 语法错误消息**没有列号**
  （`luaG_addinfo` 格式 `src:line: msg`，ldebug.c:835）——对拍面只有
  行；Span 的价值在 M4 运行时错误与工具链，不在 M3 报错。

### 4. 错误通道：expected + 标准合规 TRY 宏 —— 部分采纳

解析函数返回 `std::expected<T, SyntaxError>`；用**声明式**宏
`LUA_TRY(name, expr)`（展开为 if+return unexpected+声明）。
拒绝 GNU 语句表达式版（`({ ... })`）：非标准、变量卫生差。
词法层已按此落地（`lua.lex` 无宏、直接传播——错误路径少不值得宏）。

### 5. 验收：两级差分（第五张网 lexdiff 已建）

- **M3a 词法**：token 流逐字节对拍——参考端直接驱动 liblua 内部
  `luaX_setinput/luaX_next`（f_parser 同款初始化），比 accept/reject
  强一个量级：token 种类、seminfo（名字/串字节、整数、double 位模式）、
  行号、错误消息体全部入拍。语料 = 手写边界清单 + 随机汤 + 官方测试
  套件全部 .lua（`tools/fetch_tests.sh`，lua.org tarball，sha256 钉死）。
- **M3b 语法**：`luac -p`（不是 `lua -p`）accept/reject + 错误行号对拍
  覆盖"官方全部语法用例 parse 通过"的退出标准；错误消息体逐字节比。

## 方言定案（M3a，已入 DIALECT.md §行号）

- **D1 行号 0-based**：错误前缀 `chunk:line:` 与消息内嵌行号
  （"unfinished long string (starting at line N)"）全部 0-based。
- **D2 `global` 非保留字**：默认构建 LUA_COMPAT_GLOBAL=1
  （luaconf.h:344）下参考净效果就是 TK_NAME + 解析器上下文识别
  （lparser.c:2117）。方言只支持默认构建，词法保留字表 22 个词。
- 错误消息**文本**逐字节同参考（除行号）；chunkid 渲染照抄
  `luaO_chunkid`（'='/'@'/[string "..."] 三形态 + 60 字节截断规则）。

## 后果

- M3b 的 arena/parser 设计空间已锁定；换 AST 表示（variant）代价 = 重做
  节点层，但接口层（parse 入口 + AstPrinter + 差分）不动。
- lexdiff 是永久回归网：M3b 的解析器直接吃 lua.lex，词法回归随时可查。
- 负对照已做：行号基准/global 保留字/\x 转义三处突变均被 lexdiff 秒抓。

## M3b 落地时钉死的可观测细节（对拍验证）

1. **luaK_semerror 双通道**（lcode.c:43）：语义错误 `ls->t.token = 0`
   （**无 near**）且 `linenumber = lastline`（**行号回退到最后消费的
   token**）——与 luaX_syntaxerror（near + 当前行）是两个通道，测试
   期望值曾因此连错。语义错误族：not declared / attempt to assign /
   jumps into scope / no visible label / already defined on line /
   unknown attribute / multiple to-be-closed / global-tbc / _ENV-is-
   global。语法错误族：expected 族 / unexpected symbol / syntax error /
   break outside loop / cannot use '...' / errorlimit。
2. **label 块尾 last-optimization**：`::l::` 是块内最后语句时
   `label.nactvar = bl->nactvar`（局部视为已出 scope）——
   `do goto l local y=1 ::l:: end` 合法，补一句 `x=2` 即报跳进 scope。
3. **leaveblock 次序**：nactvar 逻辑收缩 → createlabel(break) →
   solvegotos（jumpscopeerror 读"已移除但物理仍在"的 actvar 条目——
   参考靠 over-allocate 数组残留值，物理收缩必须推迟）→ undefgoto →
   物理收缩。
4. **`goto break` 写不出来**（break 是保留字，str_checkname 拒）——
   brkn 机制纯内部；`::break::` 同理。
5. **C 栈边界**：双侧同点（198 层括号过、199 挂）——本侧
   `ccalls_base_=0` 与参考 load 路径的 nCcalls 起点恰好吻合，边界扫描
   语料（100..199 + 函数内路径）钉死；"C stack overflow" 走
   luaG_runerror 通道（**无 chunk:line: 前缀**，对端表现为 ERRRAW）。
6. **字符串持久化纪律**：token 文本会被下一次 advance 覆写——一切入
   AST/actvar/label/goto 的 name 必须 `arena.dup`（str_checkname 返回
   即 dup）。类内"声明+定义"双份是 ill-formed（两编译器一致拒绝）。
