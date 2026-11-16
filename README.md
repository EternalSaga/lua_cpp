# lua_cpp

用 C++23 重写 Lua 5.5.1 的纯实验项目：**彻底的 0-based 方言**，
modules / coroutines / ranges / concepts / `std::expected` / 严格 RAII-管根，
GC 逐行照抄 `lgc.c`，FFI 重设计为类型化 extern，JIT 接缝第一天就留好。

- 计划与宪法：[PLAN.md](PLAN.md)
- 方言规范：[DIALECT.md](DIALECT.md)
- C++ 读取 Lua table：[docs/host-table.md](docs/host-table.md)
- 宿主回调句柄 / extern 上下文（需求，未实现）：[docs/需求-宿主回调与-extern-context.md](docs/需求-宿主回调与-extern-context.md)
- 决策记录：[docs/adr/](docs/adr/)

## 构建

```sh
./build.sh        # clang 22 + CMake + Ninja，构建并跑 M0 冒烟
./build.sh asan   # ASan + UBSan
```

要求：clang ≥ 22、CMake ≥ 3.30、libstdc++ 15。**没有 `import std`**——
标准库一律在 `.cppm` 的 global module fragment 里 `#include`（PLAN §9）。

## 状态

M1（GC 照抄：三色增量 + 弱表/ephemeron + 分代 + 终结队列）✅ — `gc_tests` 50/50。
M2（TString hash 照抄 + interning；UTable 0-based 混合哈希重推；数字 I/O
算法移植；lstrlib 位置站点非匹配器面）✅ — 四张差分网全绿：difftest
（pairs 顺序/成员，96 语料）、floatdiff（3307×3）、strdiff（7200）、
ltests 校验器压测；`str_tests` 10/10、`num_tests` 20/20。
M5 spike ✅ — 宪法 3/4/5 共存，12/12。
M3a（词法器：llex.c 忠实移植 + 行号 0-based + 第五张网 lexdiff——参考端
直接驱动 liblua 内部 luaX_next，16024 例含官方套件 34 文件零差异）✅ —
`lex_tests` 27/27。
M3b（解析器：lparser.c→AST——arena + 平凡析构节点 + 全部解析期语义
检查；第六张网 parsediff 16882 例零白名单，官方套件全过）✅ —
`parse_tests` 45/45。**M3 退出标准达成。** 前端架构定案见 ADR-0010。
方言第三根基柱拍板：默认严格禁隐式全局（ADR-0011 已接受，DIALECT §6）。
M4a（字节码格式层：指令集机械提取 + ldump/lundump/luac-printer 三移植 +
版本 0xD5 双向互斥，ADR-0007 定稿）✅ — `dump_tests` 31/31、`dumpdiff`
36/36。
M4b（codegen：lcode.c 全移植为 `lua.code`，FuncState/expdesc/kcache/
折叠/MMBIN/lineinfo/CLOSE 交换/ERRNNIL 织入 `lua.parse` 与参考锁步；
luacpp CLI 默认严格 + `--lua55-compat`；第七张网 codediff 指令级对拍
1174 例零差异——官方 34 文件全指令流逐字节一致，另含 dump 往返与严格
变体自洽）✅ — `parse_tests` 45/45，parsediff 白名单 0 触发（codegen
限额错误已真实对拍）。
M5a（VM 底座：`lua.state`/`lua.ltm`/`lua.vm`/`lua.load` 四模块——execute
单循环 + Lua→Lua 压 CI 续循环（尾递归 10 万层 O(1)）+ C 函数 run_c 再入 +
可恢复展开状态机（pcall = C 函数 try/catch）+ ltm 元方法/字符串元表（"5"+1）
+ varinfo 命名回溯 + 错误位置 0-based；GETVARG/命名 vararg 表 0-based 方言
改造）✅ — `vm_tests` 93/93 端到端（Parser→Proto→load→run），常规 + asan
双构建全绿，七网回归全过；**第八张网 vmdiff**（VM 运行时差分对拍，基无关
+ 无 stdlib 程序喂参考 lua 与本 VM 逐字节比，含 9 类元方法）战役 6000+ 例
regular + asan 零差异，又抓出 7 个真 bug。
M5b-1（同步版 `<close>`/TBC：OP_TBC/OP_CLOSE/RETURN-k/TFORPREP + tbclist
展开边界关变量）✅ — `vm_tests` 99/99，含 close 语料 8000+1800(asan) 零差异。
M5c-1（协程壳：`Thread` 执行上下文 + `Coroutine`/`CoStatus`，resume/yield
只切 `cur` 指针（main 栈在协程运行期不动）；create/resume/yield/status/wrap/
running/isyieldable）✅ — `vm_tests` 115/115，协程语料 8 类模板入 vmdiff。
两处机制修正：开态上值改存 **owner 线程**（索引世界的槽位必须按所属栈解析，
否则协程闭包读写错栈）；`return yield(x)` 走 TAILCALL 不推 CI，挂起点槽位
记在协程上。已知缺口：yield 跨 pcall 需 CPS 续延（M5c-2）。
下一步：M5c-2（pcall 装续延）、M5b-2（GC 接线 closure/upval/thread tracer）。
参考实现在 `../lua-5.5.1`；官方测试套件 `tools/fetch_tests.sh`。
