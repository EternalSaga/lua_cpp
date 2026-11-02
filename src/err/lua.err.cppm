module;
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <type_traits>

export module lua.err;

import lua.core;

// 宪法 4：错误双通道。Raise = 唯一允许的异常类型（构造函数后门）；
// Expected = 保护边界之间的值通道。保护边界是唯一转换点。
// 语义逐点对应 luaD_throw / luaD_rawrunprotected（见 ADR-0005 对照表）。
export namespace lua {

/// JIT 接缝（PLAN §7.1）+ 退出原因分类。
enum class DeoptReason : std::uint8_t {
  None, GuardFail, Yield, Error, StackFull, Hook,
  /// 协程内 `coroutine.close()` 关自己：参考 luaD_throwbaselevel，本协程
  /// 就此结束（成功则 0 结果；__close 报错则以该错误结束）。与 Yield 一样
  /// 属于"原样上抛、不转错误"的展开。
  CoClose,
  /// **每帧指令预算耗尽**（ADR-0008 档位节的第三件硬隔离，M7 追加项 ③）。
  /// 参考没有对应物（Lua 没有"宿主给脚本的算力配额"这个概念），所以这一条
  /// 是本方言自造，不需要与参考对拍。
  ///
  /// **它走普通错误展开，不进 `raw_unwind`**——这是本条设计里最不显然的一点：
  /// 预算耗尽必须让 `<close>` 变量照常关闭（引擎在帧中间不能看见半关的状态），
  /// 而 `raw_unwind` 那一族（Yield/CoClose）是"帧还活着、不展开"的语义。
  /// 所以"脚本接不住"这件事**不靠展开方式实现，靠投递点检查**
  /// （见 `VM::budget_tripped` 的注释：一条能被 `pcall` 接住的资源上限，
  /// 等于没有上限——`while true do pcall(f) end` 会变成永久挂死）。
  Budget,
  /// **清理也烧完了**：放弃剩下的 `__close`，硬展开到宿主边界。
  /// 这一条**在 `raw_unwind` 里**（与 Yield 同族穿到最外层），因为此时
  /// "再走一遍错误展开"就是再跑一轮可能无限循环的 `__close`。
  /// 代价明说：宿主要替它把 CI 链与 tbc 表清干净，而**有些 `__close` 没跑**
  /// （`Outcome::finalizers_ran == false`）。与"挂死"相比这是两害相权。
  BudgetAbort,
};

/// 不经错误展开、直接穿到 resume 的展开原因（漏一处就是隐蔽 bug）。
inline bool raw_unwind(DeoptReason r) {
  return r == DeoptReason::Yield || r == DeoptReason::CoClose ||
         r == DeoptReason::BudgetAbort;
}

/// 抛出前错误值必须已压栈（seterrorobj 模式，ldo.c:110）；
/// 载荷只有槽索引，永不携带 GC 指针（宪法 3）。
struct Raise {
  SlotIndex err_value;
  DeoptReason reason = DeoptReason::Error;
};

/// 值通道载荷：错误值槽索引 + deopt 原因。
struct Error {
  SlotIndex value;
  DeoptReason deopt = DeoptReason::None;
};

template <class T>
using Expected = std::expected<T, Error>;

static_assert(std::is_trivially_copyable_v<Raise>);  // 抛出廉价
static_assert(std::is_trivially_copyable_v<Error>);

}  // namespace lua

// ---------- luaO_*（lobject.c）----------
// 放在 lua.err 而不是 lua.lex 是因为**消费者横跨前端与运行时**：词法/语法错误的
// 前缀（lua.lex）、运行时报错的位置前缀（lua.state 的 pos_prefix）、以及
// debug.getinfo 的 short_src（lua.libs）。放在 lua.lex 里就只有前端用得到，
// 而运行时那两处只能各抄一遍——本仓真的各抄过一遍，两份还不一样（见下）。
// **不开 lua::err 子 namespace**：它会与调用方的同名变量/函数打架（实测
// vm_test 的 helper `err(r)` 立刻变成 "reference to 'err' is ambiguous"）。
export namespace lua {

/// luaO_chunkid（lobject.c:682）：把 Proto.source（或 chunkname）渲染成
/// 给人看的标识，**LUA_IDSIZE=60 的三条截断规则各不相同**：
///   * `=字面量` → 去掉 '='，超长取**前** 59 字符；
///   * `@文件名` → 去掉 '@'，超长取**后** 56 字符并冠 "..."；
///   * 其余（字符串源码）→ 包成 `[string "…"]`，**遇到第一个换行就停**，
///     超长再补 "..."。
///
/// **曾经存在的两份实现**：这一份（从 lua.lex 搬来，逐字节照抄）与
/// `VM::chunkid` 那个"简化版"。后者把字符串源码渲染成 5.1 时代的
/// `(string)xxx` 且**完全不截断**——错误消息里没人发现，是因为两个驱动的
/// chunk 名都短（`vm`、`vmtest`），走的是不截断的那一支。debug.getinfo 的
/// `short_src` 让它变成直接可观察的面（官方 14 处），所以合并成一份。
inline std::string chunk_id(std::string_view source) {
  constexpr std::size_t kIdSize = 60;  // LUA_IDSIZE
  constexpr std::string_view kPre = "[string \"";
  constexpr std::string_view kRets = "...";
  constexpr std::string_view kPos = "\"]";
  if (!source.empty() && source[0] == '=') {
    const auto name = source.substr(1);  // 参考的 srclen **含** '='
    if (source.size() <= kIdSize) return std::string(name);
    return std::string(name.substr(0, kIdSize - 1));
  }
  if (!source.empty() && source[0] == '@') {
    const auto name = source.substr(1);
    if (source.size() <= kIdSize) return std::string(name);
    return std::string(kRets) +
           std::string(name.substr(name.size() - (kIdSize - 4)));
  }
  // 参考：bufflen -= LL(PRE RETS POS) + 1 ⇒ 60 - (9+3+2) - 1 = 45
  constexpr std::size_t kFree = kIdSize - (kPre.size() + kRets.size() + kPos.size()) - 1;
  std::string out(kPre);
  const std::size_t nl = source.find('\n');
  if (source.size() < kFree && nl == std::string_view::npos)
    out += source;  // 小且单行 ⇒ 原样
  else {
    std::size_t n = nl == std::string_view::npos ? source.size() : nl;
    if (n > kFree) n = kFree;
    out += source.substr(0, n);
    out += kRets;
  }
  out += kPos;
  return out;
}

}  // namespace lua
