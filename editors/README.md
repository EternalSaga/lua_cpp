# Luapp 编辑器集成（Zed）

这一目录给本方言提供三样东西：

1. **`luapp-lsp`**：语言服务器。直接复用仓库里的词法器/解析器，所以诊断、符号、
   跳转、补全看到的语义与 `luacpp` 编译时看到的是同一套（包括 0-based 行号与
   严格模式的 `global` 规则）。
2. **`luapp-dap`**：调试适配器。它自己装配一台 VM，用 `debug.sethook` 在行边界
   停下，能设断点、单步、看调用栈/局部变量/上值/全局表、求值。
3. **Zed 扩展**：Tree-sitter 语法、高亮/缩进/括号/大纲查询，以及把上面两个
   二进制接进 Zed 的 LSP / DAP 配置。

**文件后缀统一用 `.luapp`**。扩展的 `config.toml` 只登记这一个后缀，避免把普通
Lua 5.5 文件也当成方言文件（两者在 `global` 和索引基上不是一回事）。

---

## 构建与安装

依赖：本仓库原来的工具链，加上 vcpkg 的 `nlohmann-json`（只在编辑器档需要）。
Rust 扩展需要 `wasm32-wasip2` 目标。

```bash
./editors/install.sh
```

它做三件事：

- 用 `LUACPP_WITH_EDITOR=ON` 配置 `build-editor/`（主构建和 `./test.sh` 仍然
  零外部依赖）；
- 构建 `luapp-lsp` / `luapp-dap`，安装到 `~/.local/bin`；
- 打印在 Zed 里安装扩展的步骤。

如果 `~/.local/bin` 不在 PATH 里，先把它加进去，或者把安装目录传给脚本：

```bash
./editors/install.sh /some/dir/in/PATH
```

Rust 目标：

```bash
rustup target add wasm32-wasip2
```

扩展的 Rust 代码只做“去哪找可执行文件”，不包含调试器逻辑；真正的逻辑在 C++
二进制里（见下）。

语法仓库用 `file://` 指向 `~/.local/share/luapp/tree-sitter-luapp`，由
`editors/install.sh` 生成（仓库里放的是不含 `.git` 的源码）。这是为了让本机
离线可装；把 `editors/tree-sitter-luapp` 推到一个 Git 仓库后，把
`editors/zed/extension.toml` 里的 `repository` 换成那个 URL 即可发布。

## 在 Zed 里启用

1. 打开 Zed。
2. 命令面板执行 `zed: install dev extension`。
3. 选择本仓库的 `editors/zed` 目录。
4. 打开一个 `.luapp` 文件。扩展会：
   - 用 Tree-sitter 语法做高亮/缩进/括号匹配/大纲；
   - 启动 `luapp-lsp`（工作区里若有 `build-editor/luapp-lsp`，扩展会优先用它，
     否则查 PATH / `LUAPP_LSP` / `~/.local/bin`）；
   - 在调试面板里提供 `luapp` 适配器（同理查 `build-editor/luapp-dap` /
     PATH / `LUAPP_DAP` / `~/.local/bin`）。

如果扩展没找到二进制，检查 Zed 的日志（`zed: open log`），或者从终端启动
`zed-editor --foreground` 看扩展的 `println!` 输出。最稳妥的是用
`./editors/run-zed.sh` 启动：它会把 `~/.cargo/bin`（rustup 的 wasm 目标）和
`~/.local/bin`（两个二进制）放进 PATH。

## 调试配置

在项目根目录建 `.zed/debug.json`：

```json
[
  {
    "label": "Debug current .luapp",
    "adapter": "luapp",
    "request": "launch",
    "program": "$ZED_FILE",
    "cwd": "$ZED_WORKTREE_ROOT",
    "stopOnEntry": true,
    "strict": true
  }
]
```

字段：

| 字段 | 含义 |
|---|---|
| `program` | 要调试的 `.luapp` 文件。`$ZED_FILE` 是 Zed 的当前文件变量。 |
| `cwd` | 解析相对 `require` 路径的工作目录。 |
| `args` | 传给脚本的参数，会做成方言的 `arg` 表（程序名在 `arg[-1]`，参数从 `arg[0]` 起）。 |
| `stopOnEntry` | 在第一行可执行代码前停下。 |
| `strict` | 默认 `true`，与 CLI 一样按严格模式解析（未声明的全局是错误）。 |
| `noDebug` | 只跑、不装行钩子。 |

也可以从调试面板的 “New Process Modal” 直接建任务；扩展的
`dap_config_to_scenario` 会填好 `program = $ZED_FILE`、`cwd =
$ZED_WORKTREE_ROOT`。

## LSP 能力

| 能力 | 说明 |
|---|---|
| 诊断 | 语法/语义错误来自真正的编译器前端；严格模式下逐个报未声明全局。 |
| 悬停 | 显示 `local x: number`、`parameter a: any`、`global total`、`field string.sub` 等。 |
| 跳转定义 | 局部变量、参数、循环变量、函数、全局声明。 |
| 查找引用 / 重命名 | 同一文档内按词法作用域解析；声明本身也算引用。 |
| 补全 | 当前可见的局部/参数/全局、标准库全局、关键字片段；`string.` / `math.` 等成员补全从**实际装配的库表**枚举，不会过期。 |
| 文档符号 / 工作区符号 | 函数、变量、global 声明。 |
| 文档高亮 | 读/写（声明）区分。 |

**位置基**：LSP 的 `line`/`character` 是 0-based，和方言一致；`character` 按
UTF-16 code unit 换算（LSP 规定），而词法器给的是字节偏移，换算集中在
`src/editor/protocol.hpp`。

## DAP 能力

| 能力 | 说明 |
|---|---|
| 断点 | 按文件路径 + 行号；DAP 的 `linesStartAt1` 会按客户端声明换算。 |
| 单步 | `continue` / `next`（步过）/ `stepIn`（步入）/ `stepOut`（步出）。 |
| 暂停 | `pause` 在下一行事件生效。 |
| 调用栈 | 只显示 Lua 帧（跳过 C 帧），带源文件、行号、函数名。 |
| 作用域 | Locals / Upvalues / Globals；表可以展开（限深度/数量，避免把调试器挂死）。 |
| 求值 | 简单名字和成员链直接读当前帧；复杂表达式会把当前帧的局部变量临时注入全局表再求值，结束后还原（只用于观察，不修改真正的局部槽）。 |
| 输出 | 脚本的 `print` 被接到管道，转成 DAP `output` 事件，不会污染协议流。 |

已知限制（有意留到后续）：

- 不支持 `attach`、`setVariable`、条件断点、命中次数断点、函数断点。
- 脚本运行期错误目前只作为 `stderr` 输出并结束会话，不会停在异常帧
  （错误展开后帧已经没了，要做“异常时停住”需要另一个保护边界）。
- 调试线程与主线程通过命令队列同步；如果脚本卡在一个不产生行事件的 C 函数里，
  `disconnect` 只能等它返回或下一次行事件。
- `evaluate` 的复杂表达式对局部变量的注入是**临时全局**，不是真正的词法环境；
  在表达式里调用会读同名全局的函数时，看到的是注入值。

## 结构

```
src/editor/
  json.hpp        nlohmann-json 的薄别名（仅编辑器档）
  protocol.hpp    Content-Length framing、URI、UTF-16 行/列换算
  lsp_main.cpp    luapp-lsp
  dap_main.cpp    luapp-dap
editors/zed/
  extension.toml  grammar / LSP / DAP 注册
  languages/luapp/  config.toml + 各种 .scm 查询
  src/lib.rs      找二进制、DAP 场景转换
  debug_adapter_schemas/luapp.json
editors/tree-sitter-luapp/  方言名版 tree-sitter 文法（parser.c 已生成）
editors/smoke.py  两个二进制的端到端冒烟测试
```

语法用的是上游 `tree-sitter-grammars/tree-sitter-lua` 的固定版本
（`10fe0054734eec83049514ea2e718b2a56acd0c9`）的副本；那个版本已经支持 Lua 5.5
的 `global` 语句。副本只把 grammar 名改成 `luapp`，让 `parser.c` 导出
`tree_sitter_luapp`——Zed 编译语法时按 extension.toml 里的 key 加
`-Wl,--export=tree_sitter_luapp`，名字对不上会导致扩展装好后找不到 grammar。

## 测试

```bash
python3 editors/smoke.py
```

它不依赖编辑器，直接按 LSP/DAP 协议说话，断言的是具体结果：合法文件诊断为空、
hover 文案、跳转行号、`string.` 补全、未声明全局的精确范围、断点停下、栈深度、
局部变量值、`x + y` 求值、`print` 变成 `output` 事件。任何一条不满足就退出 1。

主仓库的提交门槛不受影响：`LUACPP_WITH_EDITOR` 默认关，`./test.sh full` 仍然
不需要 vcpkg。
