# ADR-0009: 字符串子系统——可观测性边界与替换矩阵

日期：2026-10-29 ｜ 状态：已接受 ｜ 关联：ADR-0001（差分测试）、ADR-0003（GC）、ADR-0008（零拷贝）

## 上下文

M2 要落地 TString 与字符串库。Lua 5.5.1 的字符串代码分三层，"臭名昭著的
C str 算法"的传闻需要对着源码纠偏：

1. **Lua 自研 C**：`luaS_hash`（逐字节滚动 hash，per-state 随机 seed）、
   interning 串表 + STRCACHE、递归回溯模式匹配器（`match`/`max_expand`/
   `min_expand`，lstrlib.c 约 700 行）、`string.format` 自研格式化器
   （5.4 起弃用 libc printf 控制流）、`tostringbuffFloat`（`%.7g` →
   `strtod` 读回 → 不等则 `%.17g`）。
2. **libc 直通**：`snprintf("%.7g"/"%.17g"/"%d")`、`strtod`、
   **locale 小数点**（`lua_getlocaledecpoint`）——真正的非确定性来源。
3. **平凡字节操作**：upper/lower（ASCII 表，本就 locale 无关）、reverse、
   byte/char、sub。

C++ 生态对其中若干项有"更优实现"，但本项目的差分测试（对照参考 Lua 逐字节
比对，ADR-0001）要求可观测行为零漂移。需要一条统一判据划定"随便换"与
"必须证等价才能换"。

## 决策

### 判据：可观测性边界

> **内部行为**（hash 值、interning 策略、缓冲增长、内存布局）→ 自由替换；
> **可观测行为**（`tostring`/`tonumber`/`string.format` 输出、匹配结果与
> 捕获、错误消息）→ 必须与参考逐字节一致，替换须给出等价性论证并以差分
> fuzz 把关。

### 替换矩阵

| 项 | 决策 | 依据 |
|---|---|---|
| `luaS_hash` | **换** wyhash/xxHash3 类单遍乘法 hash | 不可观测（参考本身随机 seed，跨进程都不一致）；逐字节滚动 hash 是纯内部债 |
| interning 串表 | 表结构可换，**canonicalization 必须保留** | `==` 短串指针相等快路径是 JIT（M9）编译字符串比较的前提 |
| upper/lower | **换** SIMD ASCII（simdutf 或手写） | 参考本就 locale 无关逐字节 `A-Z↔a-z`；字节精确可证。禁用 `std::toupper`（locale 依赖 + 负 char UB） |
| 模式匹配器 | **照抄**，substrate 现代化（`string_view` 主语、RAII 缓冲、边界 `expected`） | 生态无等价物：`std::regex` 是 ECMAScript 语义（无 `%f`、捕获模型不同），RE2 无回溯⇒捕获语义不同。匹配器**就是规格** |
| 浮点输出 | **算法是规格，引擎可换**：保留 5.5 的 `%.7g`→读回→`%.17g` 算法；引擎换 dragon4 定精度正确舍入 + fast_float 读回 | glibc `snprintf` 正确舍入（参考就跑在它上面），dragon4 对齐其舍入与 tie half-even 即位相同；附带摆脱 libc/locale，且可内联（JIT 友好度反超 snprintf）。**Ryu/dragonbox shortest 不等价**：`1/3` shortest=`0.3333333333333333`（16 位），Lua=`0.33333333333333331`（17 位） |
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

## 被否方案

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
- 匹配器对对抗性模式（`a*a*a*b`）指数回溯：与参考同罪，非回归；将来可给
  无捕获 `find` 加 Thompson NFA 线性快路径，fuzz 把关，M2 不做。
- 依赖引入：fast_float（系统已有）、dragon4（自研 ~300 行）、simdutf
  （vendor 或手写 ASCII 内核）——全部 GMF `#include`，无 modules（PLAN §9）。
- `gsub` 回调重入 VM 记入 M5 设计要点（匹配器状态在 C++ 栈上跨嵌套调用
  自洽，同 C 的 `lua_call` 语义）。
- tie 舍入（half-even）与 glibc 对齐属"魔鬼在细节"，由浮点 I/O 差分 fuzz
  强制验证，不靠人肉 review。
