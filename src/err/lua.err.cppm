module;
#include <cstdint>
#include <expected>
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
};

/// 不经错误展开、直接穿到 resume 的展开原因（漏一处就是隐蔽 bug）。
inline bool raw_unwind(DeoptReason r) {
  return r == DeoptReason::Yield || r == DeoptReason::CoClose;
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
