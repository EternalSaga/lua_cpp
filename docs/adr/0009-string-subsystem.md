# ADR-0009: 字符串子系统——可观测性边界与替换矩阵

日期：2026-10-29 ｜ 状态：已接受 ｜ 关联：ADR-0001（差分测试）、ADR-0003（GC）、ADR-0008（零拷贝）

## 上下文

M2 要落地 TString 与字符串库。Lua 5.5.1 的字符串代码分三层，"臭名昭著的
C str 算法"的传闻需要对着源码纠偏：

1. **Lua 自研 C**：`luaS_hash`（逐字节滚动 hash，per-state 随机 seed）、
   interning 串表 + STRCACHE、递归回溯模式匹配器（`match`/`max_expand`/
   `min_expand`，lstrlib.c 约 700 行）、`string.format` 自研格式化器
   （5.4 起弃用 libc printf 控制流）、`tostringbuffFloat`（`%.15g` →
   `strtod` 读回 → 不等则 `%.17g`）。
2. **libc 直通**：`snprintf("%.15g"/"%.17g"/"%d")`、`strtod`、
   **locale 小数点**（`lua_getlocaledecpoint`）——真正的非确定性来源。
3. **平凡字节操作**：upper/lower（ASCII 表，本就 locale 无关）、reverse、
   byte/char、sub。

C++ 生态对其中若干项有"更优实现"，但本项目的差分测试（对照参考 Lua 逐字节
比对，ADR-0001）要求可观测行为零漂移。需要一条统一判据划定"随便换"与
"必须证等价才能换"。

## 决策

### 判据：可观测性边界

> **内部行为**（interning 表结构、缓冲增长、内存布局）→ 自由替换；
> **可观测行为**（`tostring`/`tonumber`/`string.format` 输出、匹配结果与
> 捕获、错误消息、**`pairs`/`next` 迭代顺序与 `#t`**）→ 必须与参考逐字节
> 一致，替换须给出等价性论证并以差分 fuzz 把关。

**判据修正（2026-10-29，用户指出陷阱 #1）**：hash 值**不是**内部行为。
`luaH_next`（ltable.c:361）按数组部分下序 + 哈希部分**物理节点序**遍历，
而字符串键桶位 = `hashpow2(t, ts->hash)`（ltable.c:115）——`pairs` 顺序
直接暴露哈希函数分布；`hash_search`（ltable.c:1241，`#t` 的边界搜索）还
逐位消费 `G(L)->seed` 做随机探测——seed 连有洞表的 `#t` 结果都影响。
故 **`luaS_hash`、长串惰性哈希、seed 消费序列、mainposition/rehash 布局
全部是可观测规格，逐位照抄**。（核实：5.5.1 长串**无采样**，
`luaS_hashlongstr` 全量哈希惰性算一次存 `ts->hash`；"采样"是 5.1 旧事。）
seed 由 `lua_newstate` 调用方传入（lstate.c:359）——差分 harness 给双方
喂同一固定 seed，迭代顺序即可逐字节对拍。

**判据修正二（2026-10-30，实测）**：上一段"喂同一固定 seed"当时**只是意图，
harness 从未做到**——参考侧一直用官方 CLI 跑，而 CLI 走 `luaL_newstate` →
`luai_makeseed`（lauxlib.c:1187），**每个进程随机化 seed**。实测同一张 5 键
串表连跑 5 次得 5 种 pairs 顺序。也就是说这个"对拍面"在参考侧根本不可复现，
本侧 `Collector` 里"差分 harness 双方喂同一 seed"的注释是假的。三条处置：

1. 新增 `tools/reftable/refrun.c`：`lua_newstate(al, NULL, seed)`，默认
   `0x55aa1234`（与本侧 `Collector` 默认值一致），`LUA_SEED` 环境变量可覆盖。
   `build_ref.sh` 产出它，`vmdiff.py` 改用它。**锁种子后实测逐字节一致**：
   短串顺序 54/54、长串顺序 4/4、整数键顺序（同键集）36/36、带洞表 `#t`
   156/156；负对照把参考换成别的种子 → 66/250 行必须不同（证明用例确实
   走到了 seed 消费路径）。回归网 `tools/reftable/orderdiff.py`。
2. **整数键的 pairs 顺序不在可对拍面上**（上一段未区分键型，是个漏洞）：
   `hashpow2 = k & (size-1)`，键集整体平移会**改变碰撞模式**，线性探测落位
   不是平移关系；且 0-based 使数组部分边界本身移动（参考装 `[1,asize]`、
   本侧装 `[0,asize)`），同一组小整数键两侧的 array/hash 归属就不同。
   故"参考键 k ↔ 本侧键 k-1"的映射**只保 `#t`、不保顺序**。整数键顺序只在
   "同侧、同键集、同种子"下比（即只作为布局自洽性检查，不作跨方言对拍）。
3. `hash_search` 的随机探测**极难触发**：`luaH_getn` 要求 `t[asize]` 满且
   `t[asize+1]` 活在 hash 部分，而 computesizes 在任何 rehash 时都会把
   `asize+1` 吸进数组。插桩实测：600 张随机洞表 + 300 个刻意模式
   **calls=0**；必须"先用大量稀疏大键把数组部分压到 8、且让 hash 留余量，
   再往 hash 里续连续键 + 洞 + 探测跳得到的远端键"才调得到（36/36 calls，
   其中 12 行输出随种子变）。orderdiff 的 hashgetn 组就是这个配方，别简化。

### 替换矩阵

| 项 | 决策 | 依据 |
|---|---|---|
| `luaS_hash` | **逐位照抄，M2 禁换**（原判"换 xxHash3"已撤销，见判据修正） | hash 经桶位→`luaH_next` 物理序暴露于 `pairs`，seed 消费暴露于 `#t`；换 hash ⇒ 差分测试海量假阳性。xxHash3 降级为 **M9 性能冲刺备选**（届时须作为显式方言偏离，并同步放弃 pairs 顺序对拍或在 harness 里归一化） |
| interning 串表 | 表结构可换，**canonicalization 必须保留** | `==` 短串指针相等快路径是 JIT（M9）编译字符串比较的前提 |
| upper/lower | **换** SIMD ASCII（simdutf 或手写） | 参考本就 locale 无关逐字节 `A-Z↔a-z`；字节精确可证。禁用 `std::toupper`（locale 依赖 + 负 char UB） |
| 模式匹配器 | **照抄**，substrate 现代化（`string_view` 主语、RAII 缓冲、边界 `expected`） | 生态无等价物：`std::regex` 是 ECMAScript 语义（无 `%f`、捕获模型不同），RE2 无回溯⇒捕获语义不同。匹配器**就是规格** |
| 浮点输出 | **算法是规格，引擎可换**：保留 5.5 的 `%.15g`→读回→`%.17g` 算法；引擎换 dragon4 定精度正确舍入 + fast_float 读回 | glibc `snprintf` 正确舍入（参考就跑在它上面），dragon4 对齐其舍入与 tie half-even 即位相同；附带摆脱 libc/locale，且可内联（JIT 友好度反超 snprintf）。**Ryu/dragonbox shortest 不等价**：`1/3` shortest=`0.3333333333333333`（16 位），Lua=`0.33333333333333331`（17 位） |
| 浮点输入 | fast_float（正确舍入，普通十进制与 `strtod` 位相同）+ hex/inf/nan 回退 | 等价可证；**locale 钉死 C**（见 DIALECT.md §2） |
| utf8lib | simdutf 内核 + Lua 错误语义薄封装 | 报错字节位置、surrogate/overlong 拒绝、`offset` 反向搜索是规格 |
| concat | 照抄（总长单分配 + memcpy 已最优） | 无更优解 |
| `string.format` | 格式化器照抄（就是规格），只换其 `snprintf` 叶子 | `fmt`/`std::format` 语法（`{}`）与浮点默认格式全不同，不可换 |

### JIT（M9）纪律

JIT 编译 Lua 字节码；字符串库全部是固定 ABI 的 native helper，JIT 只发
`call`——**内部优化（SIMD/换 hash/fast_float）对 JIT 不可见，零风险纯收益**。
真正的约束只有三条：

1. **分配即 safepoint**：`format`/`gsub`/`rep`/`concat` 可 Raise（OOM）⇒
   helper 调用是可 deopt 调用点，边界返回 `expected`（ADR-0005 双通道）。
2. **interning canonicalization 不可丢**：JIT 把短串 `==` 编成指针比较。
3. **非移动 GC**（ADR-0003）⇒ 字符串指针跨 deopt 稳定。

## lstrlib/utf8lib 0-based 改造纪律（陷阱 #2，站点已对 5.5.1 全数核实）

**地形结论：改造面收敛，不撒在 1900 行里。** 匹配器核心（`match`/
`max_expand`/`min_expand`/`singlematch`/`classend`）是纯指针运算，**零改动**；
全部 ±1 集中在**两个入口换算器 + 约 10 个出口站点**：

- **入口（重写一次，全局受益）**：`posrelatI`（lstrlib.c:56，含
  `pos==0→1` 的 1-based 特例——0-based 下该特例**消失**，`i==0` 即首字符）；
  `getendpos`（闭区间端点，`len+pos+1`→`len+pos`）；`u_posrelat`
  （lutf8lib.c:38）。
- **出口（逐点审计，差分位置 fuzz 把关）**：`str_find` 普通路径
  （lstrlib.c:796/797：start 去 `+1`；end 公式 `s2-s+lp` 数值恰为半开端点，
  原样保留）；`str_find` 模式路径（814/815：`res-s` 即半开 end）；位置捕获
  `()`（718：去 `+1`）；`unpack` 下一位置（1849：`pos+1`→`pos`，与 find
  半开同构）；`str_byte` 内层 `s[posi+i-1]`→`s[posi+i]`；`str_sub`
  `s+start-1`→`s+start`；`gmatch` 的 `posrelatI(...)-1` 归零；utf8lib 的
  105/137/218/226/245（`posi+1` 系）；**`luaH_next` 的 `cast_int(i)+1`**
  （ltable.c:368，表遍历的 1-based 泄漏点，属 M2 UTable 侧）。
- **纪律**：位置语义只允许在 API 边界换算，匹配器/内部缓冲一律裸偏移；
  每个出口站点在代码里以 `// Dialect: pos-site <编号>` 注释锚定，审计清单
  即本节；`string.pack/unpack` 5.5.1 仍在（1856 注册表），其 `pos` 参数与
  返回的下一位置同属此面。
- **转换工具特判（M8 dialect_trans.py）**：end 位的 `j==0` 不能机械
  `j-1`——参考 `sub/byte(s, i, 0)` 表"空区间"，方言 `0` 是首字符；
  须改写为 `j < i`（如 `i-1`）。同理 `byte(s, 0)` 的"i=0+j 省略"组合
  （参考空区间 vs 方言首字符，DIALECT §2 quirk 消除清单）。
- **站点状态**：入口换算器 `posrelat0`/`getendpos0` ✅、sub/byte/find-plain
  （796/797）✅ + strdiff 3×800 对拍绿（M2d）；**位置捕获 718、find 模式路径
  814/815 ✅（M6 第五批，随匹配器本体落地，第十张网 matchdiff 对拍）**；
  `gmatch`/`gsub` 的位置出口同批 ✅。剩下的：`unpack` 下一位置（1849）随
  `string.pack` 那批、utf8lib 的 105/137/218/226/245 随 `utf8` 库那批。
- **验证**：M2 建 string 位置专项 fuzz（随机 s/p/init/操作序列，对拍参考
  的转换输出）——off-by-one 靠人眼 review 必漏，靠 fuzz 必现。

## 被否方案

- **xxHash3/wyhash 替换 `luaS_hash`**（本 ADR 初版决定，2026-10-29 被用户
  否决）：`pairs` 迭代顺序与 `#t` 直接暴露哈希分布，换 hash 打穿差分命根子，
  产生海量假阳性。见判据修正。
- **`std::regex`/RE2 替换匹配器**：语义不等价（见矩阵）。
- **Ryu/dragonbox shortest 替换 `tostring`**：输出漂移，打穿差分测试；
  若想要 shortest 那是**方言变更**而非优化，须走 DIALECT.md 流程——本 ADR
  决定**不做**，保持 5.5 算法。
- **`fmt`/`std::format` 替换 `string.format`**：格式语法与默认浮点表示均不同。
- **C++20 协程实现回溯匹配器**：JIT 看不见匹配器内部，协程只付帧分配
  开销不得任何收益；且 `gsub` 函数替换会从匹配器内回调进 VM，嵌套执行
  模型按 M5 spike 的普通嵌套调用处理，状态自洽在栈上，不引入挂起点。
- **`std::toupper/tolower` "现代化" upper/lower**：locale 依赖 + 负 char UB，
  是比参考的 ASCII 表**更差**的实现。

## 后果

- **差分 fuzz harness 提前到 M2 第一周**：从 M2 退出标准升格为以上全部
  替换的安全网（浮点 I/O 对拍直接链接参考 liblua——参考树 `make` 即得）。
- **harness 双方喂同一固定 seed**（`lua_newstate` 第三参，lstate.c:359）：
  `pairs`/`next` 顺序与 `#t`（有洞表）纳入对拍面——这是 hash/表布局/seed
  消费逐位照抄的验收机制，也是它们的**存在理由**。
- 匹配器对对抗性模式（`a*a*a*b`）指数回溯：与参考同罪，非回归；将来可给
  无捕获 `find` 加 Thompson NFA 线性快路径，fuzz 把关，M2 不做。
- 依赖引入：fast_float（系统已有）、dragon4（自研 ~300 行）、simdutf
  （vendor 或手写 ASCII 内核）——全部 GMF `#include`，无 modules（PLAN §9）。
- `gsub` 回调重入 VM 记入 M5 设计要点（匹配器状态在 C++ 栈上跨嵌套调用
  自洽，同 C 的 `lua_call` 语义）。
- tie 舍入（half-even）与 glibc 对齐属"魔鬼在细节"，由浮点 I/O 差分 fuzz
  强制验证，不靠人肉 review。
