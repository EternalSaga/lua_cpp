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
| 模式匹配中 `^` 锚定位置 | 1 | 0 |

`string.find` 采用半开区间的理由：与 C++/Rust 的 `[begin, end)` 惯例及
`std::string_view::substr(pos, len)` 直接互操作；`e - s` 即匹配长度，无需 +1。

## 3. 错误消息与调试

| 项目 | 官方 Lua | 本方言 |
|---|---|---|
| `attempt to …` 中的表/串位置 | 1-based | 0-based |
| `debug.getlocal/setlocal` 变量索引 | 1-based | 0-based |
| `debug.sethook` 计数 | 无索引语义 | 不变 |
| 报错格式 `file:LINE:COL: msg` | LINE/COL 1-based | **保持 1-based**（见 Q1） |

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

- **Q1 行号/列号是否也 0-based？** 当前决定：保持 1-based。理由：行号不是数据
  索引，是编辑器/编译器全球惯例（gcc/rustc/vim/LSP 全部 1-based），0-based 行号
  会让每一条报错与外部工具错位。若最终追求"彻底"，改 0-based 的成本集中在
  测试套件的期望字符串与 `debug` 库，可控。**待用户拍板。**
- **Q2 `string.find` 返回半开区间**是否波及 `gsub` 的替换位置回调？
  当前决定：波及，保持一致。
- **Q3 `#t` 对含 `t[0]=nil` 的表**：border 语义对称平移，无新问题，但转换工具
  无法机械验证，依赖差分 fuzz。
- **Q4 转换工具对 `t[1]` 的歧义**（键 1 是数据还是"第一个元素"）：默认按
  "常量 1 的表访问即首元素"处理，白名单人工复核。
