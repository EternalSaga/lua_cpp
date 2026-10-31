/* lua.negctl.h —— 负对照的**运行期变异开关**（机制本体，不含 id 表）
 *
 * 要解决的问题：negctl 原来每条变异都要"改源码 → 增量重建 → 跑探针 → 还原"，
 * 实测单条边际 13.8s，其中约 100% 是编译（`lua.vm` 等接口单元改一行会扇出到
 * vmdriver.cpp 7.0s + vm_test.cpp 8.9s）。183 条 ≈ 43 分钟。把变异点插桩成
 * "运行期选一个生效"，183 次编译收敛到 1 次。
 *
 * ── 为什么走 GMF #include 而不是模块 ──
 * C++20 的宏不跨模块边界，而本项目的约定是"标准库一律 GMF #include"
 * （AGENTS §6）。`src/proto/lua.proto.cppm` 已有引号 include 的先例，按包含者
 * 目录解析 ⇒ **CMakeLists.txt 一行都不用改**。
 *
 * ── 为什么发布版零痕迹 ──
 * 只有 negctl 专用构建目录带 `-DLUACPP_NEGCTL`（由 tools/reftable 的脚本在
 * cmake 配置行上传入，不写进 CMakeLists）。常规/asan 构建里
 *   #define MUT(id) (false)
 * ⇒ 变异分支被整个编掉，codegen 与插桩前逐字节相同。验收：
 *   git grep -i negctl -- CMakeLists.txt build.sh   必须为空
 *
 * ── 一次只激活一个变异，这是判据不是省事 ──
 * 两个变异同时生效时，"哪条探针抓住"不再对应任何一条登记过的机制，结论不可
 * 解释。所以 `on()` 比的是单个 id，不是位集。
 *
 * ── 这个文件引入的、必须被 A/B 门量掉的风险 ──
 * `MUT(id)` 是运行期值 ⇒ 含它的函数**可能不再被内联**，栈槽布局随之改变。
 * 而 AGENTS §4.1 写死了"要暴露漏屏障，白对象必须只活在没被扫的槽里"——
 * 内联性变化恰好会移动那个槽。所以插桩版与源码变异版的**逐条判定集**必须实测
 * 相等（negctl_instr_ab.py），不能靠"表达得出"就认定"等价"。
 */
#ifndef LUA_NEGCTL_H
#define LUA_NEGCTL_H

#include <cstdlib>

/* id 表是**生成物**（`negctl_instrument.py` 写，未跟踪），只在开关打开时才需要：
 * 常规/asan 构建里 `MUT(id)` 折叠成 `(false)`，**根本不引用枚举**，所以不 include
 * 也编得过——而这样发布版对生成物零依赖，删掉 tools/reftable/ 之后 clone 出来
 * 直接能建。上一版无条件 include，等于让"干净树上没人 include 本文件"这个
 * 巧合去兜住"fresh clone 编不过"，那是运气不是设计。 */
#ifdef LUACPP_NEGCTL
#include "lua.negctl_gen.h"
#endif

namespace lua::negctl {

#ifdef LUACPP_NEGCTL

namespace detail {

/* `LUACPP_MUT` 收**变异名**（如 `fmod-check-order`），不收裸数字：
 * id 是生成出来的，让人记数字就是在制造"改了表没人知道"的漂移。
 * 解析只在启动时做一次，热路径上只剩一次整数比较。 */
inline unsigned parse_env() {
  const char* s = std::getenv("LUACPP_MUT");
  if (s == nullptr || s[0] == '\0') return kMutNone;
  if (s[0] == '0' && s[1] == 'x') {
    char* end = nullptr;
    const unsigned long v = std::strtoul(s, &end, 16);
    return (end != s && *end == '\0') ? static_cast<unsigned>(v) : kMutNone;
  }
  for (const auto& e : kMutByName) {
    const char* n = e.first;
    const char* p = s;
    while (*n != '\0' && *p == *n) {
      ++n;
      ++p;
    }
    if (*n == '\0' && *p == '\0') return e.second;
  }
  return kMutNone;
}

/* inline 变量的动态初始化：先于 main，且全程序只此一份。
 * **不**用函数内 static —— 那会加一个 guard 变量检查，而本文件唯一的存在理由
 * 就是让热路径上的开销可数；guard 的原子加载正是我们不想带进被测代码的东西。 */
inline const unsigned g_active = parse_env();

}  // namespace detail

inline bool on(unsigned id) { return detail::g_active == id; }

/* 探针自检用：当前激活的是哪个变异（0 = 没开）。 */
inline unsigned active() { return detail::g_active; }

#else  /* !LUACPP_NEGCTL ⇒ 发布/常规/asan 构建 */

constexpr bool on(unsigned) { return false; }
constexpr unsigned active() { return 0; }

#endif  /* LUACPP_NEGCTL */

}  // namespace lua::negctl

#ifdef LUACPP_NEGCTL
/* 站点形状由 negctl_instrument.py 生成，**不手写**：手写 183 处必然出现
 * "else 支与原始代码不一致"，而那种漂移不会让任何检查变红——它只是悄悄改了
 * 对照组。`--check` 档负责当场抓住它。
 *
 * 宏里限定 `::lua::negctl::` 是因为站点在 `lua::libs` / `lua::load` 等**兄弟**
 * 命名空间里，非限定查找找不到 `lua::negctl` 的枚举（实测报
 * "use of undeclared identifier 'k_load_k_barrier'"）。 */
#define MUT(id) (::lua::negctl::on(::lua::negctl::id))
#else
#define MUT(id) (false)
#endif

#endif  /* LUA_NEGCTL_H */
