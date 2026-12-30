# 第三方许可声明

## Lua 5.5.1

本项目是对 Lua 5.5.1 的 C++23 重写，其中 GC、字符串哈希等部分直接移植或逐行改写自
Lua 5.5.1 源码（`lgc.c`、`lstrlib.c` 等）。Lua 5.5.1 以 MIT 许可证发布，相关部分保留
以下版权与许可声明（`reference/lua-5.5.1-src.tar.gz` 与
`reference/lua-5.5.1-tests.tar.gz` 是 Lua 5.5.1 官方源码与测试套件，同样适用）：

```
Copyright (C) 1994-2026 Lua.org, PUC-Rio.

Permission is hereby granted, free of charge, to any person obtaining
a copy of this software and associated documentation files (the
"Software"), to deal in the Software without restriction, including
without limitation the rights to use, copy, modify, merge, publish,
distribute, sublicense, and/or sell copies of the Software, and to
permit persons to whom the Software is furnished to do so, subject to
the following conditions:

The above copyright notice and this permission notice shall be
included in all copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND,
EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT.
IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY
CLAIM, DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT,
TORT OR OTHERWISE, ARISING FROM, OUT OF OR IN CONNECTION WITH THE
SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
```

## tree-sitter-luapp

`editors/tree-sitter-luapp/` 派生自 tree-sitter-lua，采用 MIT 许可证，声明见
[editors/tree-sitter-luapp/LICENSE.md](editors/tree-sitter-luapp/LICENSE.md)。
