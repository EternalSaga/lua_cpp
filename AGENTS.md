# AGENTS.md — 在这个仓库里工作

**Lua 5.5.1 的 C++23 重写，彻底的 0-based 方言。** 不是移植，是方言：语言语义层
没有任何 1-based 例外。最终验收标准是**转换后的官方测试与参考逐字节对得上**。

三份真相来源，冲突时以它们为准（本文件只讲怎么干活，不重复规格）：

- `DIALECT.md` — 0-based 规范（表、字符串、`select`、`ipairs`、`#t`、错误位置）
- `PLAN.md` — 里程碑进度、已知缺口、**已作废的结论**（读它，别重新发明）
- `docs/adr/` — 11 条架构决策，尤其 `0009`（字符串/hash 可观测面）、
  `0011`（默认严格、禁隐式全局，`global` 语句**逐 chunk 生效**）

---

## 一、不可谈判的四条

1. **0-based 无例外。** 表、字符串、C 栈槽、错误位置、源码行/列全 0-based，
   行号哨兵是 `-1`。遇到具体函数该不该改，答案永远是"改"。
2. **差分对拍是命根子。** 可观测行为必须与参考逐字节一致（经索引映射后）。
   "可观测"的范围由 ADR-0009 界定——它包含 `pairs` 顺序与带洞表的 `#t`。
3. **每个正向断言都要配"机制缺席必挂"的负对照。** 一个不可能失败的检查比没有
   检查更糟：它造出假的信心。这条不是口号，见第五节。
4. **提交门槛 = `./test.sh full` 全绿**（常规 + asan 双构建 + 八网 + 全部差分网，
   ≈55s）。**push 门槛 = `./test.sh negctl` 全绿**（每条机制的"摘掉必挂"，
   ≈11 分钟；`tools/hooks/pre-push` 按 negctl 的输入面哈希跳过未变的 push）。
   为什么 negctl 不在 commit 门：11 分钟的闸没人跑 ⇒ 等于没有闸；它必须在某个
   边界上真的跑，push 是那个边界。装钩子：`tools/install_hooks.sh`
   （**每个 clone / worktree 各装一次**）。

标准库的定位（用户定的，别自作主张加戏）：**纯粹为了过测试写的薄壳**，实际部署
里这些能力来自宿主 FFI。默认档是够用即可。但有两处是**规格**不是质量，不许将就：
`lstrlib` 保持**字节语义**（不引任何 Unicode 库），UTF-8 内核只属于 `utf8lib`
且已定 simdutf。详见 PLAN 的"M6 开工前的定位"。

---

## 二、构建与验证

**测试只有一个入口：`./test.sh`。** 以前"跑哪些测试"散在 `build.sh` 的内联行、
本文件的表格和记忆里，三处不一致时没有任何东西会响——**新增一张网而没人跑它，
与那张网不存在，在输出上一模一样**。现在网清单**从磁盘派生**
（`tools/reftable/netcheck.py --nets`），没有手抄的名单可过期。

**M8 的验收预言机 `tools/m8/m8diff.py` 也在闸里**（`quick` 跑常规档，`full` 跑
两个构建，实测常规 ~10s / asan ~15s）。它此前**不在任何一档里**，原因不是慢，是它的退出码原语写成了"34 个文件
全过才绿"——在还有 GATED 文件时**永远红**，于是没人敢进闸。
**"永远红的判据"与"没有判据"在输出上一模一样**，而且更糟：它教会人忽略红。
现在退出码改成**回归 + 账本完整性**（只有 DIFF / TRANSFAIL / UNCLASSIFIED 判红），
每解决一个 GATED 只是把一格挪进 PASS，闸门不用改；"全做完才算绿"留给
`--require-all`。
**为什么 `full` 要跑两遍**：asan 不改变语义，但它改变**看得见什么**。把
`c_pcall` 的 CoClose 判据摘掉之后，常规档 `coroutine` 照样 PASS（写进已 free
内存的字节没改任何输出），asan 档 FAIL。这就是下面 §4.2"值比对对 UAF 天生失明"
的正面证据。**asan 档的内存帽**：`RLIMIT_AS` 卡的是地址空间**预留**，而 asan
要预留 ~14TB 影子（实测 VmPeak 20TiB / VmRSS 17MiB），所以 m8diff 对**每个二进制
单独探**能不能用 `RLIMIT_AS`，不能用就只剩 **RSS 看门狗**（口径打在输出行上）。
它的账本分四类（`--negctl` 七格钉着：A-E 是账本分类，其中 E 格专门防"正则
在真实目录上扫出空图而 A-D 照样绿"；F-G 是内存帽，F 防"帽是装饰"、G 防
"把帽设成 1MB 也能让 F 变绿"那种必然红的假绿对面）：

| 类别 | 含义 | 判红？ |
|---|---|---|
| `PASS` | 两侧逐字节同形 | 否 |
| `MODULE` | 单跑无输出的**模块文件**，但有一条"某个 **PASS** 文件加载它"的**派生**边（`bwcoercion`←`bitwise`、`tracegc`←`cstack`/`locals`） | 否 |
| `GATED:<原因>` | 显式登记的例外（ltests 门后、`_soft`+协程、CLI 能力） | 否 |
| `UNCLASSIFIED` | 单跑没输出、没有 PASS 文件加载、也不在例外表 ⇒ **账本有洞** | **是** |

`MODULE` 是一条**新造的免罪通道**，唯一让它诚实的东西是那条边真的会被检查：
覆盖者哪天红了、或不再加载它，这一格就掉回 UNCLASSIFIED 判红。
**VACUOUS 作为"这条对拍不可能失败"是对的，作为覆盖率账本是错的**——它把已覆盖
与未覆盖混进同一标签，于是 25/34 低报了实际覆盖。

**`N/34` 不带门档就没有意义**：`--gate=reduced`（默认，官方自己的降门档，
`_soft/_port/_nomsg = true`）与 `--gate=full`（三门全开）**覆盖的不是同一批段落**
（降门多 `attrib`、全门多 `big`/`verybig`/`errors`/`files`）。实测（2026-11-03）
两档都是 **25/34**、0 个 DIFF，数字同值纯属巧合。此前 PRELUDE 把三个门写死成
true，于是"25 PASS"的真实含义是"25 个文件在降门档下逐字节同形"，而**全门那
20/34 只能靠手改源码得到**——手改的临时态没人复现。现在是一条命令，且门档名打在
输出行上，藏不掉。全门剩下 9 个的账：`attrib`/`main` GATED（**每次现量** dlopen
能力差，不是认领）、`api`/`code`/`memerr` GATED（ltests 门后）、
`bwcoercion`/`tracegc` MODULE、`all` HARNESS、`heavy` MEMLIMIT。
默认仍留降门（快一半），但**提交门槛 `test.sh full` 两档都跑**——只跑降门等于
"全门回归可以带着过关"。

```bash
./test.sh check      # 完整性 + 资产预检（秒级，不建不跑）
./test.sh quick      # check + 常规构建 + 八网 + 全部差分网 + m8diff   ≈ 37s
./test.sh full       # + asan 双构建 + 八网×2 + 差分网×2（asan 档）  ≈ 55s
./test.sh negctl     # 负对照两档（插桩档 + 源码变异档，5 路并发）   ≈ 11 分钟
                     # ↑ push 门槛（tools/hooks/pre-push），commit 不要求
./test.sh selftest   # 入口自己的负对照：它必须能为正确的理由变红
```

`./build.sh [asan]` 只构建 + 冒烟（`luacpp` / `m5_spike`），**不再内联跑八网**。

`netcheck` 的四条判据（各有负对照，`netcheck.py --negctl` 验它们会响）：
清单闭合（磁盘 ↔ 配置层，排除表被管着——往排除表塞一张真网会当场判红）、
单测目标闭合（CMake 的 `*_tests` == 八网）、**资产预检（空语料判红**：实测
`lexdiff` 在空 `TESTSDIR` 下全绿）、配置层自测复用不自造。

**`gate` 里还有一条 `negctl-anchors`**（`negctl.py --static`，0.2s）：核 258 条变异的
**锚点是否仍在源码里恰好一次** + 探针名是否存在。它以前只在 negctl 的 main 里跑，
而 main 在它之前要写 40 多个探针文件、在它之后才碰昂贵的行为预检 ⇒ 一次失配
（改 `src/load` 的签名，三条变异对不上）烧掉 **200 秒**：5 棵工作树全建完才报
"锚点对不上"，而 `quick`/`full` 全程不响。自测：`negctl.py --static-negctl`
（四格，两格故意坏必须红、一格原样必须绿，全在内存里改，不碰工作树）。

> **踩过的坑（同日）**：验这条 gate 会响时，我第一版"故意改坏锚点"是**空操作**——
> 把 `  return` 改成 `   return`（加一个前导空格），而新文本**仍然包含旧文本**
> 作为子串，`count(old)` 照旧是 1，gate 正确地保持绿色，我却差点判成"gate 是假的"。
> 这与 negctl 登记的"空操作变异"是同一类错：**改坏之后必须先自证"真的坏了"**
> （打印改前/改后的 count），再去看判据响不响。

**两个构建都是 `RelWithDebInfo`，命令行里带 `-DNDEBUG`，`assert` 被整个编掉。**
所以：任何"用 assert 兜住"的检查在我们将要跑的两个构建里都等于不存在。需要
真的会响的检查，就走返回值 + 显式 abort（`Collector::check_invariant` 是范例）。

**构建时间花在扇出，不在模块链**（实测：改 `src/vm/lua.vm.cppm` ⇒ asan 全量 20.9s，
其中 `tools/reftable/vmdriver.cpp` 7.0s + `tests/unit/vm_test.cpp` 8.9s 占 76%，模块
本体只 1.0s）。所以"把 modules 依赖图压平"不解决问题（整条链值 2.3s，中间层已在
并行）；要快就**只建要跑的目标**：`ninja -C build-asan vmdriver` 9.0s。
`lua.libs` 已按 ADR-0013 做接口/实现分离（实现是模块实现单元），改它的函数体
不再扇出到消费者：实测 16.49s → 3.55s、消费者重编 2 → 0。`lua.vm` **仍会扇出**
（同一种病在上一层），见 PLAN 的"negctl 提速"段。

八网（`./build/<name>`，`LUACPP_BUILD=build-asan` 换 asan 侧）：

| 网 | 覆盖 |
|---|---|
| `gc_tests` `str_tests` `num_tests` | GC 状态机 / 字符串 / 数字 I/O |
| `lex_tests` `parse_tests` `dump_tests` `code_tests` | 前端四段 |
| `vm_tests` | VM 端到端（V1…V9x，每条一个断言） |

差分网（`tools/reftable/`，逐层对参考）：`difftest` `floatdiff` `strdiff`
`lexdiff` `parsediff` `dumpdiff` `codediff` **`vmdiff`**（VM 运行时，主力）
**`orderdiff`**（hash 可观测面）**`matchdiff`**（模式匹配器，语料是**一个大程序**
——加载期的分代周期只有大程序才踩得进去，别拿小程序替代）**`mathdiff`**（math 库；
**随机数不比值**，只比性质，见 §7 的引擎偏差）**`namediff`**（报错消息里的函数名：
语料是"调用形式 × 触发器"矩阵，**每格必须是字面量 Lua**——走 helper 名字就全成了
形参名）**`tablediff`**（table 库；**整数键全体 −1**，含 0 与负数，与字符串库的
`p>0` 条件式映射不同；`at index N` 这类运行时下标靠驱动里的 `SH` 加回参考系；
**会报错的形状必须点名生成**，随机撒常常只是不报错而不是报错；数组上限 40，
见 §7 的 sort 随机主元）**`basediff`**（base 缺口：`tonumber`/`warn`/`require`/`package`/`string.format`/`string.rep` 的上界；
**两侧同一份程序**，
但 require 的模块文件由**生成器**写在语料旁边，且消息里引用的**模块源码行号**要在
`norm_our` 里 +1 回参考系；另有一档 `LUA_PATH` 环境档——`setpath` 的 `;;` 展开
只在环境里有这个变量时才走得到，negctl 的 `base-env` 探针靠它）
**`weakdiff`**（弱表 `__mode`；**两侧同一份程序**，
只报计数不报 `#t`——border 在方言与参考之间本来就差一。三条纪律：只用
`collectgarbage("collect")` 不用 `step`；弱键必须是表；**要活下来的对象从创建
那一刻起就要有强引用**，否则 `--gc-stress` 档比的是"GC 恰好跑在哪一步"）
**`dbgdiff`**（debug 内省面 + 钩子面；语料是**一份静态程序** `dbgprobe.lua`，生成器只按侧填
索引基 `IDX`——那一处 sed 就是 M8 转换器机械平移的样本）。映射**只有四条且全部来自
DIALECT**，难点是**三个不同的 `-1`**：`currentline=-1`（没有行号）不动、
`linedefined=-1` 且 `what=C` 不动、`linedefined=-1` 且 `what=main` 要 +1（本方言把
"没有行号"与"主 chunk"合成同一个 -1 ⇒ 映射不是单值函数，必须借 `what` 消歧）。
语料因此保证"凡出现 `linedefined=` 的行都带 `what=`"，缺了**当场炸网**。
第四条（波 2c）：`ftransfer=` 跟 +1，同一行的 `ntransfer=` **不跟**——前者是
"局部变量索引"那一族（DIALECT §3），后者是计数。
已知盲区（波 3 已消除）：`luaO_chunkid` 的三条截断分支曾在这张网里跑不到（两侧
chunk 名都短）；有了 `load(src, chunkname)` 就能从 Lua 侧造任意名字 ⇒
`dbgprobe.lua` 的 `cs-*` 21 格钉住三条分支与 45/46、59/60、56/57 三个边界。
`lex_tests` L8 那条独立判据（直接链 liblua.a 实测）保留。

**`clidiff`**（独立解释器**端到端**：两侧都是真 CLI，同一份脚本文件 + 同一批参数，
比 stdout + stderr + **退出码**）。**别的网照不到这一面**：`vmdriver` 打
`ERR\t<值>`，`refrun` 打 `消息\nstack traceback:` 然后**一帧都没有**（它在
`lua_pcall` 返回之后才调 `luaL_traceback`，那时 Lua 帧全没了），所以"顶层错误怎么
渲染"整面是盲区。**映射只有两条**（progname→`PRG`、行号整体 −1），语料是**写死的
静态格**不是随机撒（每格钉一条规格）。**每格跑两档**（`--lua55-compat` 与方言
默认严格档），两档都必须与参考逐字同形——语料只用免声明的名字，所以严格档没有
理由不同。**只比 compat 档 = 把 shipped 的那一档留在盲区**：`arg` 免声明没实现
那一次，compat 档 26 格全绿，而默认档让所有脚本报 `variable 'arg' not declared`
（2026-11-02 实测）。摘掉名单 ⇒ 22 格 strict 红、0 格 compat 红，就是那个签名。
三条负对照在 `clidiff.py --negctl`，其中 A 格"关掉行号映射必须判红"专门防这张网
退化成比两坨空输出。
**不进这张网**（每条都是"比出来的是别的东西"）：`-v` 版本行（本侧刻意不逐字同）、
`-E`/`LUA_INIT`/`LUA_PATH`、`-i`/REPL、`arg` 表内容（索引基不同是 DIALECT §2.4
的**规格**不是偏差）、SIGINT、深递归（"C stack overflow" 的深度两侧差 +3）。

**`iodiff`**（io 库 + **全 userdata 的产品入口**；两侧同一批用例，只差 `SEL0`
一个字节，临时文件名从不进输出、地址掩成 `ADDR`）。它同时是 udata 四条机制的
判据面：`f:read`（**对象自带**元表的 `__index`）、`local f <close>`（`__close`）、
`debug.setmetatable(f,{__gc=…})` + `collectgarbage`（`__gc` 注册与遍历）、
`tostring(f)`（`__tostring`）。缺口明记：`io.popen` 要起子进程、不进网；
uservalue 的**写**路径没有产品入口——io 句柄的 `nuvalue` 是 0（与参考一致），
Lua 侧造不出带 uservalue 的 userdata，barrier 的判据等 M7 的 FFI。

```bash
python3 tools/reftable/vmdiff.py --seeds=1-20 --per=200      # 参数必须用 =，空格形式被忽略
VMFLAGS="--gc-stress --inv-check=8" python3 tools/reftable/vmdiff.py --seeds=1-20 --per=200
LUACPP_BUILD=build-asan python3 tools/reftable/vmdiff.py --seeds=1-20 --per=200
```

### 二·补：测试参数在 `testconfig.toml`，但**判据不在**

`tools/reftable/testconfig.toml` 是"跑多少 / 跑多久 / 在哪跑 / 用哪些探针"的单一清单，
优先级 **CLI `--k=v` > 环境变量 > TOML > `testconfig.py` 的 DEFAULTS**。文件可删
（删了退回 DEFAULTS，与外部化之前逐字同），`LUACPP_TESTCONFIG=off` 连读都不读。
自测：`python3 tools/reftable/testconfig_selftest.py`（含 5 条负对照，`--negctl` 验它们会响）。

**两条不许越的线**：

- **判据不可配**。expected、索引映射、变异锚点、ASan 报告形状、错误文案一律在代码里。
  把判据做成 config，等于给"把红改绿"开一个后门（§1.3）。
- **推导值不落盘**。内存帽基线与梯子必须每次现量，config 里只放算法边界——
  写死的梯子已经腐化过三次（§4），方向还不固定。

并行默认值**保真**：libdiff 家族 `workers=1`，因为 `SLOW` 判据的阈值按串行定，
开并行会把争抢报成"本侧变慢"（而且是判红的红）。vmdiff 是唯一默认并行的网
（它没有墙钟类判据）。开过并行的网要连带重定 `budget_s`。

### 二·补二：negctl 有两种跑法，**结论必须一致**

```bash
python3 tools/reftable/negctl.py                      # 源码变异档：改码→增量重建→探针
python3 tools/reftable/negctl_instrument.py --all     # 插桩（默认带 --verify）
cmake … -DCMAKE_CXX_FLAGS=-DLUACPP_NEGCTL && ninja -C <dir>
python3 tools/reftable/negctl.py --instrumented=<dir> # 插桩档：换环境变量，不重建
python3 tools/reftable/negctl_instr_ab.py --only=…    # A/B：两档逐条判定必须一致
```

实测：negctl 全量 42.8 分钟里**约 100% 是增量重建**（183 条 × 13.8s）。插桩把 183 次
编译收敛成 1 次构建 + 每条 1.04s 跑探针；模板做不了的形状留在源码档（13.3s/条）。
**两档的分工必须由工具自己执行**：源码档会读生成表，**自动跳过已插桩的变异**并报出
跳过条数（此前源码档把 187 条全重跑一遍 ⇒ 43 分钟，`test.sh negctl` 的 1800s 直接
砍成 HANG）。实测全量 ≈ 16 分钟：生成器 109s + 插桩档 459s + 源码档 345s。

**插桩档的四道判据，每道各抓过一类别人抓不到的**（详见 ADR-0014）：逐文件编译
（**必须隔离**，否则依赖模块的坏 BMI 会误杀本站点）、合验、**八网行为**、
**插桩构建编译**。最后那道不能省：常规构建把 `MUT(id)` 折叠成 `false`、**根本不引用
枚举**，所以"id 表缺项"在它眼里完全正常——**只验"功能关掉时一切正常"，等于没验这个
功能存在过。**

RAII 守卫声明（`NoYieldGuard nog{vm};` 这类）**不许包进 `{}`**：作用域缩到语句末、
守卫提前析构，编译得过、八网可能也过（V133f 是靠行为判据才抓到的）。生成器对
"块内含声明"一律拒绝。

`vmdriver` 的开关：`--gc-stress`（每个指令边界推进一步 GC，等价官方 tracegc）、
`--inv-check[=N]`（三色不变式自检，**必须和 `--gc-stress` 成对**，单独开是空转：
不推 GC 时状态几乎恒为 Pause，而 Pause 期所有对象都是白的）、
`--max-mem=N`（内存帽，压紧急回收重试路径）。

---

## 三、参考侧的 hash 种子必须锁

**这是踩过的大坑。** `G->seed`（`lstate.c:359`）是 `lua_newstate` 第三参，而官方
CLI 走 `luaL_newstate → luai_makeseed`，**每进程随机**。它恰好是两个可观测面的
上游：`luaS_hash`（串桶位 → `pairs` 顺序）和 `hash_search`（带洞表 `#t` 的随机
探测）。用 CLI 跑参考，这两个面就不可复现。

所以参考侧一律用 **`$REFDIR/refrun`**（`tools/reftable/refrun.c`，
`build_ref.sh` 自动产出），默认种子 `0x55aa1234`，与本侧 `Collector` 默认值一致；
`LUA_SEED` 可覆盖。**改种子要两边一起改。**

`/tmp` 可能被清。资产路径在 `tools/.refdir`、`tools/.testsdir`；重建：
`bash tools/build_ref.sh && bash tools/fetch_tests.sh`。参考树
（`../lua-5.5.1`）**只读**，要插桩请复制到别处。

**重建之后还有一步**：`tools/reftable/refdriver` 在 `.gitignore` 里（其余
参考侧驱动 `strdriver`/`parsedriver`/`tokdump_ref`/`floatdriver` 是入库的
静态二进制）。`difftest` 找不到它就跑不了：
`cc -O2 -std=c11 -Wall -Wextra -I$REFDIR/src tools/reftable/refdriver.c $REFDIR/src/liblua.a -lm -lpthread -o tools/reftable/refdriver`。
参考源码 tarball：`https://www.lua.org/ftp/lua-5.5.1.tar.gz`，解到 `../lua-5.5.1`
（`build_ref.sh` 的默认 `REF_SRC`）。

**整数键的 `pairs` 顺序跨方言不可比**（`hashpow2 = k&(size-1)`，平移键集会改碰撞；
0-based 又让数组部分边界本身移动）。"参考键 k ↔ 本侧键 k-1"这个映射只保 `#t`、
不保顺序。顺序对拍只对**串键**成立。别拿未映射的键去比然后报"发现偏差"。

---

## 四、GC 的四条实地结论

1. **`--gc-stress` 不是屏障探测器，它系统性掩盖屏障 bug。** 那个块为了照
   `ldo.c:455` 把 top 抬到 `ci->top`，当前帧的临时槽于是全成了根——刚 new 出来
   还躺在槽里的对象下一次 step 就标了。要暴露漏屏障，白对象必须**只活在没被扫的
   槽里**（放进被调函数的帧，返回后只剩那条字段引用；`negctl.py` 里的 bar3/4/5
   就是这个形状）。
2. **值比对型测试对 use-after-free 天生失明。** 释放后的内存常还留着旧值，断言
   照样成立（本项目已两次现场复现）。**"free 之后还要读"的根遗漏，判据是 asan，
   不是 CHECK。** 负对照脚本必须跑 asan 构建 + 语料。
3. **GC 压力模式挂安全点，不挂分配点。** 参考不变式：新建对象在挂上根之前不会
   遇到 GC。推进 GC 前要抬 top 覆盖新对象（`checkGC(L, ra+1)` 里那个 `+1` 是承重的）。
4. **报 OOM 的路径自己不许分配。** 消息串必须预 intern（`Collector::init_memerrmsg`，
   对应参考 `luaS_init` 的 `G->memerrmsg`），否则 `raise_oom → error_plain →
   intern → reallocate 失败 → raise_oom` 无限递归到栈溢出。

`--max-mem` 的判据**不是跟参考比**（两侧内存记账口径不同），而是**同一侧加帽前后
必须同结果**。`tools/reftable/memcap.py` 就是干这个的——它抓到了两个单测和语料
都抓不到的 bug。两条它自己踩过的坑（波 4）：

- **帽必须相对基线算，不能写死。** 基线 = 装配期（`load::open` + `libs::open`）
  的堆量，现在约 25K；写死的 64K…4M 那套梯子已经**全部高于峰值用量**，一次都
  触发不了失败路径，"压过了"成了空话（实测：把紧急重试整个摘掉，2400 例照样
  全过）。memcap 现在自己二分量基线再排梯子，并且**收尾要求至少压到一次**，
  否则退出码非 0。库越长越大 ⇒ 固定的帽会越来越松，这条会反复复发。
- **"分配失败 → 紧急回收 → 重试成功"原本不留任何痕迹**（`oom_count_` 只数真
  报出去的 OOM），所以"压到了这条路"根本不可证。现在有 `retry_count_`，驱动在
  stderr 打 `RETRY\tN`（比对前剥掉），`memcap.py --negctl` 的判据就是它：
  摘掉紧急重试后这个数必须塌到 0（实测 312 → 0）。
- 顺带一条驱动记账的坑：`--max-mem` 的 `live` 起点**必须是装配后的真实堆量**，
  从 0 起算会让"释放装配期对象"把 `live` 减成负数（size_t 回绕 ⇒ 此后每次分配
  都"超帽"，程序干净地报 not enough memory，看着像帽太低，其实是记账不守恒）。
  现在从 `collector.total_bytes()` 起算，并且真下溢时往 stderr 打 `MEMACCT`。

**"固定的帽会静默变松"这条当天就复发了，而且是在第二个副本上**（波 2a）：negctl
自己抄了一份写死的 `LOAD_CAPS=[700…3400]`，debug 库进来之后**装配基线涨过 3400**
⇒ 每条帽都在启动期 OOM、语料一行没跑 ⇒ 探针空转。教训不是"再改一次常量"，而是
**判据要锚在现量的数上，且一份判据只许有一处实现**：现在 negctl 也走
"二分出这份语料能跑完的最小帽 → 按 1.25× 铺梯"，并同样收尾要求压到一次分配失败
（`RETRY` 或 `OOM`），压不到就判红。
**梯子的密度本身是判据的一部分**：`wrap-anchor` 的窗口实测只有 128 字节宽
（27968/28096 两档出 asan 报告），1.25× 的粗梯子正好跨过去 ⇒ 探针"安静"而机制其实
已被摘；现在 `need` 附近另加一段步长 `max(32, need//1024)` 的细档（上限 400 档，
实测整段扫完 ≈ 2 秒）。旧注释本来就写着"铺密一点"，说明这个窗口一直在漏，只是没人
手工密扫过。**这跟"必须第 N 次分配恰好失败"（债-6b）不是一回事**：密扫覆盖"窗口窄"，
覆盖不了"窗口在特定那一次分配上"。
**同一条腐化的第三次复发在 memcap 自己的 `--tight` 档**（同一晚）：它写死的
`[3200…400]` 是装配期只占 1-2K 时定的，基线涨到 ~28K 之后**全部低于装配基线** ⇒
每次都在 `libs::open` 里就死，压根进不到它立身的"加载中途失败"窗口（实测压到重试
路径的用例 **0 个**）。改成 `tight_caps_from(基线)`（基线附近 ±若干档）之后是
**388 个**。三处写死的梯子（memcap 松帽、negctl 紧帽、memcap 的 tight）现在全部
改成现量——**"锚在常量上的判据一定会失效，方向还不固定"，这条不是修辞**。

**另一条同批的坑**：`run_caps` 用子串 `"AddressSanitizer" in out` 判命中，而
**LeakSanitizer 的收尾行就是 `SUMMARY: AddressSanitizer: N byte(s) leaked`**——
启动期 OOM ⇒ VM 没关 ⇒ 泄漏冒充 UAF，预检三条探针"干净构建上就响"，响的理由还是
假的。跑 asan 驱动一律 `detect_leaks=0`（memcap 波 4 就学过），且**精确匹配报告头**
（`ERROR: AddressSanitizer|runtime error:`）。还有一条判据口径：memcap 的
"跑通 = 输出以 `OK` 开头"只适用于 `return 值` 形状的语料，`print(...)` 形状的探针
语料会被一路误判成跑不通。

---

## 五、负对照：怎么算做过

`tools/reftable/negctl.py` 是编排器：逐个把机制摘掉（源码级变异）→ 增量重建
**asan**（只建这批探针要跑的目标，见 §2）→ 跑一组探针 → **每个都必须失败**，
没人抓到的就是盲区。

```bash
python3 tools/reftable/negctl.py --list
python3 tools/reftable/negctl.py --only=metatable-barrier
python3 tools/reftable/negctl.py            # 全跑，慢：每个变异一次重建
python3 tools/reftable/negctl.py --full-build   # 退回每条全量重建：A/B 用
```

**按需建的正确性判据是"两条路径结论逐字一致"**，不是"跑完了"。新增探针时若它跑的
可执行文件不在 `PROBE_TARGETS` 里，`targets_for` 会**回落全量**（宁可慢，不可让探针
跑上一轮变异留下的旧二进制）；表里写一个不存在的目标则由预检当场拦下。

它已经抓到过三类东西，都记在 PLAN 里，别重新踩：

- **一张从 M1 起从未响过的网**（`check_invariant` 用 assert，被 -DNDEBUG 编掉）
- **一条我自己写错的因果**：曾断言"自检必须挂在 `step()` 之前，否则 GC 擦掉违规"。
  反向断言打出来了——当时那个探针的白对象挂在当前帧槽里，**两种顺序都不响**。
  真正承重的是白对象的**可达形状**，不是顺序。
- **一个不可能会响的探针**：`--inv-check` 单独开是空转（见第二节）。

**读参考源码之前先看条件编译**（波 4 的现场）：`%a` 的"参考实现"在 lstrlib.c:1013
那套手写十六进制，但 luaconf.h:600 的 `#if !defined(LUA_USE_C89)` 已经把
`lua_number2strx` 定义成 libc 的 `%a` —— **手写那一支在我们的参考里是死代码**。
照着"参考自己的实现"抄，flags/宽度/精度会全丢。找到实现不等于找到跑的实现。

**断言的正确来源是参考的行为，不是自己的实现**（波 2a 的现场）：`lex_tests` 的 L8d
断言 `chunk_id` 保留 **46** 个字符，实现里 `kFree` 写的也是 46 —— 而参考保留 **45**
（`bufflen -= LL(PRE RETS POS) + 1` = 60-14-1，`LL` 是 sizeof-1）。**实现与断言一起错，
那条断言就永远绿**，它不是检查，是实现的复述。修法不是把 46 改成 45 就完事，而是换
期望值的**来源**：直接链 `liblua.a` 调 `luaO_chunkid` 把三形态 + 三条截断全量一遍
（`/tmp/opencode/cid.c` 那种一次性实测器），再照实测写断言，并补一条钉边界的
（45/44 分界）。**同一条断言换个来源就活了。**

**方法论：观察到一次失败，先问"换个形状还成立吗"。** 单次观察到的相关性写成因果
之前，必须有第二个形状做对照。这一条我错过一次，代价是污染了三处文档和注释。

**新增机制时，同步在 `MUTATIONS` 里加一条变异 + 一个探针。没有负对照的机制等于没测。**

**探针有五种 `kind`**（`testconfig.toml` 的 `[[negctl.probes]]`）：`exe`（跑一个
构建产物）、`driver`（vmdriver + 一份语料）、`caps`（内存帽档）、`net`（一张差分网）、
**`tool`（跑仓库里一个 Python 判据工具，M7 切片 14 新加）**。`tool` 是给"产物不是
运行期行为"的机制用的——契约清单的判据是"跑之前能不能发现契约破了"，它没有
vmdriver 也没有语料，但同样必须能被"摘掉机制 ⇒ 有东西变红"验一遍。两类坑：

- 工具自己读 `LUACPP_BUILD` 找可执行文件，而 negctl 只重建 asan 那棵树 ⇒
  **env 只能有一处出处**（`negctl.py` 的 `probe_env`）。此前预检与变异循环各写
  一份，只有循环里指了 asan，于是分片树上"探针自己就在响"——**预检验证的二进制
  与真正跑的不是同一个，预检等于没验**。
- `tool` 探针的 `cmd[0]` 是 `python3`，按需构建从命令推不出要建什么 ⇒ 必须显式
  写 `targets = [...]`；没写就**回落全量**（宁可慢，不可让探针跑上一轮变异留下
  的旧二进制），且预检核这些目标在 `PROBE_TARGETS` 里。

**变异的锚点要在施加之前自证，不是跑一遍重建之后**（切片 14 现场）：一条把
`) + "&";` 换成 `);` 的变异少闭一个括号 ⇒ 编不过，被判"未跑成"。判定本身是对的
（没产出可运行程序的变异是假对照，判红），但红的理由是锚点写错。做法：把变异后
的文本在内存里拼出来、打印所在函数体，数一眼括号——0.1 秒的事，省一次 13s 重建。

**`git checkout -- src/` 会抹掉未提交的 src 改动**（2026-11-02 自己踩的，不是
negctl 干的，是我手工还原变异时干的）：它的还原粒度是**整个文件**，不认"我以为只
改了一行"。症状极具误导性——`git status` 干净、`ninja` 报 "no work to do"、跑起来
还是崩，看起来像"还原之后仍有第二个 bug"，其实是被还原的那个修复根本没回来。
**凡是准备 `checkout -- src/`，先 `git commit`**（negctl 的 `finally` 也是同一个
动作，所以这条对它同样成立）。

**跑 negctl 期间不许碰工作树**（波 2c 现场，两个后果都花了时间）：
`apply_mut` 之后 `finally` 里的还原是**整文件覆盖启动快照**（"认权威快照，不认我以为
的原始内容"），所以我中途改的 `src/` 一行在下一个变异边界就被静默抹掉；而我自己另起
一个 `ninja -C build-asan` 会和它的重建抢同一棵树，结果是**上一条变异的产物出现在
下一条变异的结果里**（实测：`hook-call-no-frame-top-protect` 的探针输出里带着前一条
`skip=1` 变异的文案，看起来像"反向断言失败"）。要并行就给它一份独立的树。
**跑之前先提交**：`还原 src/` 的"启动快照"是 git 里的版本，**未提交的 src 改动会被
整文件覆盖掉**（波 8 现场：改好 `string.rep` 与 `run_c` 后直接跑 negctl，跑完发现
`git diff src/` 全空，两处修改都没了）。tools/ 不受影响——只有 src/ 被覆盖。
**要停它就前台停**：后台跑（`&` / `nohup`）时 SIGINT 被非交互 bash 设成 SIG_IGN，
叫不动；SIGTERM 能杀但不走 `finally` ⇒ 树里留一条变异，得先确认那段 diff 里有
`NEGCTL` 标记再 `git checkout -- src`，然后手工全量重建。

**超时/杀进程必须杀整个进程组**（这条漏过一次，代价是"跑几次 negctl 之后微信被
OOM 杀掉"）：探针是 `python3 tablediff.py`，它再 fork `vmdriver`；外层 30s 超时
先 SIGKILL 掉中间那层 python，**内层那个 180s 定时器随它一起消失**，vmdriver 变
孤儿一直转圈吃内存（实测攒下 11 条 / 12GB）。所以 `run()` 用
`start_new_session=True` + `killpg`，并在每次运行**开头和结尾**各扫一遍孤儿
（开头那份兜住"SIGKILL 不走 atexit"）。判据在
`tools/reftable/procreap_selftest.py`（已进 `./test.sh selftest`，四格里两格是
负对照：旧写法必须真的漏、清扫器必须不杀活的后代）。分片树的构建并发同样
**按当下可用内存夹**（`mem_jobs_per_tree`），不写死——锚在常量上的并发度会把
机器推到 OOM 边缘，而那时内核挑的受害者是不相干的程序，dmesg 里看不到凶手。

**探针"抓到了"不等于"按登记的道理抓到了"**（同批）：那条变异登记为盲区，negctl 报
"没变瞎"，第一眼像机制被别的格子抓了；手工复现（常规 + asan 各一遍）才发现是污染。
**登记盲区之前先手工跑一次变异**，别拿工具的红色当结论。

**单测的期望值必须量，不能推**（同批）：V133c 第二格我按"钩子只在 `h` 上响"推了
101，实测是 201（收尾那句 `debug.sethook()` 自己也是一次 C 调用，也发 CALL 事件）。
这条与 §8"断言的正确来源是参考的行为"是同一条：这里连"推"都不该有。

**负对照自己也会造假结果**（波 1-B 一次抓到三种，详见长程计划 §7 债-6d）：

- **空操作**：改 `vm.top()` 想模拟"少返回一个值"——CFn 交回几个值由 `return N`
  决定，那种摘法等于没摘，探针全绿会被误读成"盲区"。
- **等价变异**：摘掉之后程序行为一个字节都不差（例：`searchpath` 尾部空条目，
  `readable("")` 恒假且消息由整条路径算出，不经过被摘的那段切分）。
  认下来，登记 `uncatchable=`，别留着让它假装"测过了"。
- **把 C++ 异常当判据**：只改一处让 `msg.erase(size-2)` 下溢抛异常，进程 abort
  ⇒ 探针"红了"，但红的原因与那条机制无关。要写**两处一起改**的真实反命题。

波 2a 又长出两种，共同点是**工具在"变异根本没跑起来"这件事上撒了谎**（债-6e）：

- **构建失败记成"抓到了"**：变异编不过（`*uv_ref(...)` 解引用一个 `Value&`）⇒
  旧版存 `{"build": "FAIL"}`，汇总里 `if not v` 见值为真 ⇒ 打印"全部探针响应 ✓"。
  一条没产出可运行程序的变异**任何探针都不可能响**，它是假对照，比记成盲区更糟。
- **汇总措辞把两件事数成一个数**：`blind += len(missed)` 数的是"某条探针漏了"，
  打印的却是"这些机制被摘掉后**没有网**会响"——6 条里 5 条其实被另一张网抓到了。
  现在分三档：假对照（判红）/ 无人抓到（判红）/ **部分漏**（不判红，单列）。
  **部分漏这一档是免费的单测体检**：它当场指出两条弱检查——V131i 只匹配
  `(skipping N levels)` 的**形状**不钉数、V131k 用 `what == "Lua"` 当跨线程判据
  （拿错线程的栈，撞见另一个 Lua 闭包完全可能）。都换成精确判据后 vm_tests 也抓到了。

所以：新变异先手工验一次"摘掉之后输出真的变了"，再登记。

**M8 波 22 又长出两种，共同点是"机制是真的，但那条变异不成立"**（都靠手工施加
变异 + gdb 现量才发现，读代码读不出来）：

- **把合取写成单因**：`errerr` 修复前的 SIGSEGV 需要**三件事同时坏**（错误路径分配
  + 没有预留槽 + 处理栈溢出期间收栈）。收栈修好之后 top 不再停在数组末尾，
  单独摘掉前两件**一个字节都不差**（gdb 现量：errerr 触发时 top=1000196 <
  size=1000201，`push` 必成功）。注释当初把合取写成单因，照着它写负对照必然扑空。
  ⇒ 判据归给"合取里唯一还活着的那一件"（`shrink-stack-during-stack-error`），
  其余登记 `uncatchable=` 并**改正注释的因果**。
- **判据看代码生成**：同一个形状，加一行 `fprintf` 就从"看起来正确"翻成"msgh 被
  反复重入"。这种探针会 flake，而且是以"抓到/没抓到"两边都自洽的方式 flake。
  ⇒ 换成跑官方文件本身的语义判据（`m8-errors` = `m8diff --only=errors --gate=full`）。

**负对照的判定本身会 flake**（插桩档 A/B 现场，2026-11-01）：111 条的 A/B 报出 1 条差集
——`load-sheb-keeps-newline` 源码档两条探针全漏、插桩档全抓到。手工施加变异重建后两条
探针**都抓到**；单独跑 negctl **抓到**；11 条切片跑**抓到**。同一档、同一棵树、同一命令
跑两轮，**1/111 条判定抖动**，抖的正是这条。成因**至今没定位**（先后三个假设都被实测否掉：
按需建不可靠 ⇒ 切片跑"按需 vs 每条全量"逐条 0 差异；超时被记成通过 ⇒ `run()` 超时返回
124，方向相反；锚点没生效 ⇒ 手工施加就抓到）。

**所以别再猜第四个，改成让工具自己抓得住**：任何被判"漏"的探针**立刻复跑一遍**，两次
不一致就报 `不可复现` 并判红，**绝不记成盲区**。这条不是洁癖——假盲区的代价比假通过更坏：
它会让人去"补探针"或"登记 `uncatchable=`"，**把一个不存在的问题写进台账**，而台账里的
错误结论比没结论更像真的（§8）。复跑只在出现"漏"时发生，happy path 零成本。

判据自己也要有负对照，两条都跑过：挂一张必然抓不到的网（`pack-plain` 对 shebang 变异）
⇒ 复跑、判定一致、**不误标 flaky**、仍按"弱探针"报；凭空造一条"漏"并强制复跑相反 ⇒
报 `不可复现`、汇总写"判定不可复现"而不是"无人抓到"、退出非 0、`flaky` 进 verdict。

**等价变异还会反过来指出实现里的死机制**（波 4）：`format-add-clamps-to-room`
压不出差别，查下去发现是"防 snprintf 返回值超出缓冲"的那截余量**在可达范围内
永远用不到**（最坏输出 409 字节，而 `%f` 档拿的是 MAX_ITEMF=418）⇒ 删掉余量、
把变异换成真实反命题。**"没有判据的机制不留"包括删实现，不只是删测试。**

**但"机制有测试"不等于"功能能用"**（波 1.5 的现场）：弱表的机器件从 M1 就在，
`gc_tests` 的 T11-T17 一直全绿——它们直接 `set_mode(t, WEAK_VALUE)` 喂字段，
而**没有任何代码写过那个字段**，于是 Lua 侧弱表从来没生效过（`closure.lua` 死循环）。
所以每条负对照变异都要问一句：**它是从产品入口打进去的，还是从内部接口打进去的？**
只测内部接口的断言，绿得再稳也只是给半成品拍照。判据：弱表那条变异
（`weak-mode-always-strong`）必须**从 Lua 侧造元表**才作数。

**压力档会掩盖 bug，也会造出假 bug**（§4.1 的镜像）：弱表语义依赖 GC 时机，
所以"先入弱表、之后才用局部变量接住"这类语料在 `--gc-stress` 下随机失败。
语料必须对时机免疫（只强制整轮回收、要活的东西从创建起就有强引用），
否则你只是在比谁的 GC 跑在哪一步。

---

## 六、代码位置

```
src/core obj gc state vm ltm load lex parse ast proto code num str err lib
```

依赖方向 `core ← obj ← gc ← state ← vm`，所以 **gc 认得 `tt` 常量但认不得 state
的 struct**。结构性决策留在 gc，跨模块读字段走 `Collector::Ext` 的裸函数指针
（`size/gclist/traverse/upval_open/destroy` + `set_roots_fn`）。

- `src/lib/lua.libs.cppm` — 标准库的**接口**，只有 `open` / `alias_flat`
  两个声明；**实现**在 `src/lib/lua.libs.impl.cpp`（模块实现单元，按普通源文件
  登记，见 ADR-0013）——波 6 起写 io/os 是往实现文件里写。`open()` 里有 TODO
  清单，已知简化都写在那儿，别当新发现
- `src/gc/lua.gc.cppm` — GC 主体 + `check_invariant` + GC 参数量化编码
- `src/state/lua.state.cppm` — VM/协程/CallInfo/UpVal + GC 钩子实现
- `src/vm/lua.vm.cppm` — `execute` 循环、`base::` / `co::` 库函数
- `tools/reftable/` — 全部差分网与驱动

几条已经付过学费的规矩：

- **没有 STL modules**，标准库一律 GMF `#include`。C++20 modules 编译慢是固有的，
  不值得为它优化 `-j`。
- 模块接口里用 libc 格式化函数（`snprintf`）会触发 `-WTU-local-entity-exposure`，
  手写小工具替代（见 `hex_ptr`）。
- CFn 契约：**结果写回 base，而 base 同时是第一个实参所在槽**——凡"先写结果、
  再读实参"必错。**后果不止这一条**（波 2c）：参考的 C 函数把结果**压**在实参之上，
  所以钩子里 `debug.getinfo(…,"r")` 的 `ftransfer` 指向的是"参数之上"，本侧同一个
  编号指向 base。`run_c` 因此在**装了 return 钩子时**按参考的落点重摆结果再发事件
  （常规路径零改动）——否则实现布局就从 `ftransfer` 的射程漏到可观测面。
- 协程是 cooperative 单 OS 线程（ADR-0002）。普通 C 函数**不可 yield**，但 yield
  可以**穿过**它（Raise 传播 + CallInfo 上挂续延）。
- 探针只能用参考侧和本侧**都有的原语**。string 库没做的时候拿 `string.rep` 写
  探针会假失败。
- **跨侧对拍的语料里，别用"跟着索引基变"的形状**：`select(i, …)`、`t[#t+1]`、
  `s:sub(a, b)`、`for i = 1, n`（本侧 `select(0,…)` 才取首个）。要两侧跑**同一份
  源码**就一律用 `IDX` 常量（`IDX = 0` / 参考侧 sed 成 1）、`one()` 之类的位置赋值
  或 `select('#', …)`（计数不受基影响）。否则你测到的是方言，不是被测的库。
  多返回值当尾参会**摊开**（`show(dbg.getupvalue(f, 0))` 把 name 和 value 都塞进
  `show`），所以取单个返回值要么位置赋值、要么 `one(...)`。
  **同一条规则的两种新形状（2026-11-02 现犯，都是 `clidiff` 的格子）**：
  ① `string.find(x, init, plain)` 的第二个参数是**位置**，写 `find(m, 1, true)`
  就等于让本侧从第 2 个字符开始找 ⇒ 报出"参考 true / 本侧 false"，长得像产品
  bug（这次差点去改 `set_path`）。② 标记串本身**不能含模式元字符**：`-` 是量词，
  `find("zzz-marker")` 两侧恒 false ⇒ 那一格成了空检查，把 `-E` 的实现整个摘掉
  网照样全绿。**定则：跨侧格子里标记串不含模式元字符、且不传位置参数。**
  两条都是"跑一遍变异"抓到的，不是读代码抓到的——**格子写完了不等于格子有用**。

---

## 七、已知偏差（不修，但要知道）

- ~~**一个线程只认一台活跃 VM**~~ **已修（2026-11-08）**：`Collector` 现在带
  `ctx()`，`error/roots/终结器/紧急抬根` 都从它拿 VM，不再用
  `state::current_vm` 线程局单例。同一线程可以同时构造多台 `embed::State`
  （判据：`spikes/m7/multivm_host.cpp` + negctl `vm-ctx-not-set`）。
  **仍然不支持的**：同一台 VM 被两个 OS 线程并发访问（原版 Lua 同规；协程是
  协作式，不是 OS 线程）。跨线程要各持一台 VM，且对象不跨过去。
  历史：2026-11-02 切片 16 第一版写"两台 State 并存是支持的"时实测坏在
  `current_vm` 被顶掉；`Collector::error_fn` 签名只有 `Collector&` 是根因，
  显式 ctx 是修法。

- **`math.random` 用本侧自己的发生器，不与参考逐位同形**（M6 第六批的决策）。
  参考那台是 4×64 位状态、输出函数 `rotl(s1*5,7)*9`；本侧换确定性引擎（状态
  2×64 位，`randomseed()` 仍返回两个整数、重播仍复现本侧序列）。后果钉死到行：
  官方 `math.lua` **第 853-877 行**那段自称 low-level 的断言（写死"seed 1007 后
  第一次调用 == `0x7a7040a5a323c9d6`"，并从其位布局推出 `random()` 的每一位）
  **永远过不去**，M8 转换官方测试时那段整体删除。同文件的"重播种子复现序列"
  与逐位统计检验与引擎无关，照过。`all.lua`/`nextvar.lua` 只取种子不求值，不受影响。
  差分网这边：驱动的随机数**不进比对输出**（只比范围/类型/自洽/统计桶）。
- `table.create` 的**可分配容量上限两侧不同**（M6 第八批实测）：参考的数组部分把
  tag 与值分开存、清空新切片只写 1B/槽，`table.create(2^31-1)` 实测 9s / ~25GB 能
  撑住；本侧 `Value[]` 是 16B/槽且逐槽初始化，同一台 30GB 机器 OOM。这是**内存
  口径**差异不是语义差异（两侧都做得动的量级里行为逐字节同形，含 `#t` 的 hint
  行为）。tablediff 因此只保留"在分配之前就报错"的那些边界（`out of range` /
  `table overflow`），"合法但巨大"的容量夹到 2^20。
- `table.sort` 在 **n > 128** 时可能启用随机主元（参考 `l_randomizePivot` =
  `luaL_makeseed`，**每进程随机**，连参考自己都不复现）。本侧接自己的引擎，
  这一档**不进网**；n ≤ 128 全程确定性，比较序列逐位对拍（网取 ≤ 40）。
- **参考键 `minI` 没有方言像**（`minI - 1` 下溢，ADR-0012 §1 推论 2）：表键平移
  不是满射。官方 `sort.lua` 有 `[minI] = 1` 这类键，M8 机械转换到那几行走人工
  分支；tablediff 刻意不生成 `minI` 键——**这不是"两侧一致所以不测"，是方言
  压根没有对应程序**。
- 参数类型错误里的函数名：**已修**（M6 第七批：`getfuncname` 回溯调用者字节码 +
  `pushglobalfuncname` 搜 loaded 表 + 冒号/`__call` 两条文案规则）。剩三格：
  ① 参考是"先跑 msgh 再判 nil 错误对象"，本侧 msgh 在 catch 侧，所以
  `xpcall(f, msgh)` 里 msgh 看到的是 `"<no error object>"` 而不是 nil（消息本身已对齐）；
  ② 别名（同一函数挂两个名字）报哪个，取决于遍历 loaded 的哈希序，两侧建表历史
  不同，**不保证同序**，namediff 刻意不放别名用例；③ 参考 `funcnamefromcall` 还认
  `CIST_HOOKED`（"hook"）与 `CIST_FIN`（"__gc"）两格：**`CIST_HOOKED` 已在波 2c 补上**
  （判据形状 = 钩子函数本身是 C 函数且它报参数错，语料 `hn-errname`），`CIST_FIN`
  仍无对应物——本侧 `__gc` 的报错是静默丢弃的，没名字可给时直接退回全局搜索。
- **`registry._HOOKKEY` 被外部改掉时，参考是段错误，本侧是静默不发事件**（波 2c
  实测：`debug.sethook(f,"l")` 之后 `debug.getregistry()._HOOKKEY = nil`，参考的
  `hookf` 拿 nil 当表做 `lua_rawget` ⇒ SIGSEGV，退出码 139；本侧 `find_hook` 判到
  非表就返回"没有钩子"）。**不 emulate 崩溃**：参考在这里没有定义行为，跟着崩
  只会把一次误用变成不可诊断的现场。要接宿主钩子（M7/M9 FFI）时再一起定。
- **绝对"槽数/深度"类阈值两侧不同**（一个程序占多少格栈是实现细节，帧布局不同）。
  已量到两个出口：① "C stack overflow" 的触发深度差 **+3**（每级 C++ 帧数不同），
  消息与级联形状逐字节同形；② **Lua 栈**上限（`MAXSTACK = 1000000`）相关的
  阈值差 **+1 到 +20**，随形状变——实测 `errors.lua:539` 的
  `(expected stack overflow after N calls)` 参考 999965 / 本侧 999966，
  `coroutine.resume` 拒收结果的 `nres` 在官方 coroutine.lua 的形状下差 1、
  换个形状差 15-20。**推论：跨侧语料/探针里不许钉死这类绝对数**。
  `negctl.py` 的 `resume_cap.lua` 因此用"把调用者栈基抬到 60 万格 + 协程交回
  50 万个值"这种**两侧各有 10 万格余量**的形状，而不是把 `nres` 顶到阈值。
  （`cstack-count` 探针钉本侧的 250044 是**自家实现断言**，不是跨侧对拍，两回事。）
  **"官方 `errors.lua` 只卡 170<n<300 的窗口，不受影响"这句只在降门档成立**
  （2026-11-02 实测）：`errors.lua:539` 是 `if not _soft then` 包着的"把 Lua 栈
  打爆"一节，而 m8diff 的 PRELUDE 此前把 `_soft` 设成 true ⇒ 这一节**从来没跑过**。
  三门全开时 `errors` 从 PASS 掉成 DIFF，就是这个偏移可见了。同一个实验还掉出
  `verybig`（参考过、本侧断言失败）这条**至今未定位**的产品偏差，和一条
  `coroutine`（参考过、本侧 `ERR stack overflow`）——后者已修，根因不是栈深度，
  是 `auxresume` 少一格 `lua_checkstack(L, nres+1)`，见 PLAN。
- `collectgarbage("count")` 的**绝对值不可对拍**（本侧只统计走 Collector 的字节）。
  语料只断言量级与单调性。
- 独立解释器启动即 `LUA_GCRESTART + LUA_GCGEN`（`lua.c:753`）：库默认增量、
  CLI 默认分代。`luacpp` 到 M8 要对齐 CLI；现在没切，所以
  `collectgarbage("generational")` 首次返回值两侧不同。

**`global` 语句逐 chunk 生效**：把 triage 的 PRELUDE 和测试文件拼成一个文件，会把
人家从非严格拽进严格（实测报 `variable 'print' not declared`，参考同样报，
**不是本侧偏差**）。

---

## 八、收尾习惯

- 提交信息写**为什么**和**踩过的坑**，不只写做了什么。否定的结论（"这条不成立，
  因为……"）和正面实现一样值钱，别省。
- 把结论写进 PLAN/ADR 之前先问：这是测出来的，还是我推的？**推的要标出来。**
  好几种"我以为我读对了"最后被跑参考对账推翻（`__tostring` 返回数字合法、
  5.5 的 `luaL_tolstring` 没有重入保护、`__name` 会替换地址串里的类型名）。
  **反过来也一样要防：新写的结论与台账里的旧登记冲突时，先量一遍再改文档。**
  现场（波 2a 之后半小时）：我登记"ltests.c 的源码官方包不含、只在 git 树里"，
  而台账 `ltests-T` 那行一直写着"在测试套件里"——`ls` 一下 5 秒出真相（就在
  `$TESTSDIR/ltests/`，59576 字节）。**错误被"更新"一次，就会更像真的**：
  新登记会盖掉旧的正确登记，而没人会去怀疑一条刚写下的结论。
- 发现某条文档/注释是错的，**当场改掉并说明怎么错的**，别只在提交信息里提一句。
- **新写的判据要双向验**：正确的东西上不许响、坏掉的东西上必须响。只验后一半，
  判据就成了噪声发生器——而"永远响的警告"与"永远不响的判据"在后果上一模一样
  （教会人忽略它）。现场（2026-11-03，`build_ref.sh` 的 `-Wl,-E` 自检）：写成
  `if ! nm -D --defined-only src/lua | grep -q ' T lua_newstate'`，在**正确的构建**
  上一直报警，手工跑同一条命令却是 OK。原因是脚本开了 `pipefail`：`grep -q`
  命中后立刻关管道 ⇒ `nm` 收 SIGPIPE（141）⇒ 整条管道非 0。改成先
  `dyn=$(nm … || true)` 再 `grep -q … <<<"$dyn"`，并拿一个**真的没导出符号**的
  二进制（`refrun`）验过它会响。⇒ 在 `set -o pipefail` 的脚本里，
  **`cmd | grep -q` 这条形状一律避免**（`grep -q` 是"提前退出"的，专治这种病）。
- **不要在 `test.sh` 运行期间编辑 `test.sh`**（2026-11-04 现犯）：bash 是**按文件
  偏移增量读取**脚本的，不是先整份解析。改完之后它读到的是"半新半旧"的字节，
  症状是**跑完最后一步之后**报 `syntax error near unexpected token ';;'`
  （而 `bash -n test.sh` 当场是绿的——因为文件已经改完、静止了）。这一档已经跑完的
  步骤结论仍然有效，但退出码是错的 ⇒ 只能整档重跑。与"跑 negctl 期间不许碰工作树"
  同一类：**正在执行的东西只读**。
- 派遣了子 agent 就别并发抢跑同一批文件，让它干完。
