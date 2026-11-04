# tree-sitter-luapp

这是上游 [`tree-sitter-grammars/tree-sitter-lua`](https://github.com/tree-sitter-grammars/tree-sitter-lua)
（rev `10fe0054734eec83049514ea2e718b2a56acd0c9`）的方言副本，只改了两处：

1. `grammar.js` 的 `name` 改成 `luapp`；
2. `src/scanner.c` 的外部扫描器符号同步改成 `tree_sitter_luapp_external_scanner_*`。

第二处不是装饰：Zed 编译语法时执行的是

```sh
clang ... -Wl,--export=tree_sitter_luapp ... src/parser.c src/scanner.c
```

如果只改 `grammar.js`，`parser.c` 里导出的仍是 `tree_sitter_lua`，链接出来的
wasm 就没有 Zed 要的符号，扩展装上去会因为“找不到 grammar”而失败。改完之后
`src/parser.c` 的导出函数是：

```c
TS_PUBLIC const TSLanguage *tree_sitter_luapp(void)
```

方言的语法本身与 Lua 5.5 相同（`global` 语句、`<const>` / `<close>` 属性上游
已经支持），差异在语义层：0-based 索引、严格模式的全局声明。因此这里不需要
改文法规则，也不需要维护第二套 AST。

重新生成（只有在改了 `grammar.js` 时才需要）：

```sh
npx tree-sitter generate
```

生成的 `src/parser.c` / `src/scanner.c` 要一起提交。`editors/install.sh` 会把
这个目录复制到 `~/.local/share/luapp/tree-sitter-luapp` 并做成一个本地 git
仓库，供 Zed 的 `file://` 语法仓库机制 clone。发布扩展时把
`editors/zed/extension.toml` 里的 `repository` 换成这个目录对应的远程仓库即可。
