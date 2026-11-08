// lua.embed —— **宿主能碰到的全部**（ADR-0015 决策 11）。
//
// 为什么要这一层，而不是把 `VM` 直接给宿主：
//
//  1. **`Raise` 不许上宿主的栈。** 本方言的错误就是 C++ 异常（宪法 4）。实测
//     宿主帧标 `noexcept` 时，Lua 里一个普通 `error()` 直接 `std::terminate`
//     （2026-11-02）。而"除构造失败外不许抛异常"的宿主代码库里 noexcept 是
//     随手写的。所以宿主可见的调用入口**必须只有值通道**。
//     为什么不是把 `VM::call` 改成 private + friend：跨模块 friend 实测**不给
//     授权**（声明附到 lua.state、定义附到 lua.ltm，clang 按两个实体做访问检查，
//     而且对跨模块重复声明**不报任何诊断**）。既然拦不住，就别假装拦住了。
//  2. **插件是 `.so`。** 把解释器核心对象的引用递过 .so 边界，等于把它的内存
//     布局变成 ABI 面（不同编译选项 / STL 版本都会炸）。不透明句柄是本来就要
//     走的路。
//
// **这一层的存在本身就是一条判据**：宿主验收程序 `spikes/m7/ffi_host.cpp`
// 只许 import 本模块。它编不过 = 窄接口不够用。这比访问控制强，因为它同时
// 回答"够不够"和"漏了什么"。
module;
#include <cstddef>
#include <cstdint>
#include <new>
#include <string>
#include <string_view>
#include <vector>

export module lua.embed;

import lua.core;
import lua.err;
import lua.obj;
import lua.gc;
import lua.state;
import lua.vm;
import lua.load;
import lua.libs;
import lua.parse;
import lua.ast;
import lua.proto;
/// **export import**：宿主的类型词汇表（`Borrowed<T>`、`Attrs`、
/// `TypeBuilder<T>`）就住在 lua.ffi 里。不导出的话宿主为了写一个
/// `Borrowed<Transform>` 还得自己去 import 内部模块，窄接口就白设了。
/// 它导不出 `state::VM`——那个在 lua.state 里，本模块只是 import。
export import lua.ffi;

export namespace lua::embed {

/// 标准库选择（ADR-0008 档位节第 2 条）。**导出成 `embed::Lib`**：宿主的词汇表
/// 里不该出现 `lua::libs`——那个模块的门槛是"只有驱动真的要从模块外调，才许进
/// 接口"，而"我要哪一档"是宿主**必须**能指定的东西，所以它属于窄接口。
/// 只导出这一个名字（不 `export import lua.libs`），`open`/`alias_flat` 仍然
/// 留在那个模块里。
using Lib = libs::Lib;

/// 一次宿主调用的结果。**只有值通道**：解释器的错误在这里是返回值，不是异常。
struct Outcome {
  bool ok = true;
  /// 失败消息。错误对象**不是字符串**时给 `kNonStringError`，**不去 tostring**：
  /// 那会调用用户的 `__tostring`，而"刚展开完一次错误"的位置再跑用户代码就是
  /// 二次错误。参考同规（`luaE_warnerror` 走 `lua_tostring`，对表返回 NULL）。
  std::string message;
  bool error_was_string = false;
  /// 这次是因为**指令预算耗尽**而停的（ADR-0008 档位节第三件硬隔离）。
  /// 宿主必须能把它与"脚本有 bug"分开：前者是**预期内**的每帧事件（降级、
  /// 记一笔、下帧重试），后者要报给脚本作者。混成一个 bool 就没法分。
  bool over_budget = false;
  /// 这次是因为**堆上限**（`set_memory_limit`）而失败的。与 `over_budget`
  /// 分开：一个是 CPU 配额用尽，一个是内存配额用尽，宿主的处置不同
  /// （前者下一帧重试即可，后者通常意味着脚本在攒数据）。
  bool over_memory = false;
  /// 脚本给的 `__close` 是否**全部跑完**了。`false` 只有一种来路：清理自己也
  /// 烧完了预算，于是放弃剩下的 finalizer 硬展开（见 `DeoptReason::BudgetAbort`）。
  /// **这是"引擎状态谁收拾"这个问题的答案**：答案是"宿主得知道没收拾干净"，
  /// 而不是假装 `ok == false` 就够了。
  bool finalizers_ran = true;
};

/// 解释器的静止态快照。宿主用它断言"不在任何 Lua 调用中间"——引擎在帧中间
/// 不该关状态、换脚本、跑下一帧。
///
/// 它同时是**宿主异常边界的判据**：实测没有边界 catch 时，宿主抛异常穿过 VM 的
/// C++ 帧之后调用帧从 0 涨到 3、栈顶不回零，**而下一个 chunk 照样能跑**
/// （脏帧的代价延迟发作：错误位置指向别的函数、GC 把死栈槽当根）。"没崩"
/// 不是判据，"回到静止值"才是。
struct Idle {
  std::size_t frames = 0;
  int top = 0;
  bool operator==(const Idle&) const = default;
};

/// 一个解释器实例。拥有收集器、VM、语法树暂存区。
class State {
 public:
  /// `which` = 装配哪些标准库（ADR-0008 档位节第 2 条）。
  ///
  /// **这是"档位"这个概念的**唯一**实现**：引擎内脚本档 = `Lib::All`（默认），
  /// 外部用户脚本档 = `Lib::External`（不给 io/os/debug/package）。两档是**同一台
  /// VM 的两次装配**，不是两条代码路径——ADR 的原话是"档位差异只体现在开了哪些
  /// 库"，说这句话的理由就是防后者。
  ///
  /// **为什么用位掩码而不是 `enum class Tier { Engine, External }`**：档位是宿主的
  /// 策略，不是 VM 的知识。宿主完全可能想要"全开但不要 io"（引擎内跑只读配置）
  /// 或"外部档 + debug"（开发期）。给一个位掩码，档位就只是两个**命名常量**；
  /// 给一个 Tier 枚举，每次这种需求都要改 VM 侧的表。
  ///
  /// **装配顺序是承重的**：Collector 先于 VM 构造、后于 VM 析构（`~VM` 要跑
  /// `__gc` 终结器，那时收集器必须还活着）。声明顺序即构造顺序，析构反序
  /// ⇒ `vm_` 在 `collector_` 之前走。
  explicit State(libs::Lib which = libs::Lib::All);
  State(const State&) = delete;
  State& operator=(const State&) = delete;
  ~State();

  // ---- 注册：转发到 lua.ffi，VM 引用不外泄 ----

  /// 强类型标量（`enum class`）。
  template <class T>
  void Scalar(std::string_view name) {
    ffi::Scalar<T>(vm_, name);
  }
  /// 聚合体（按值进出、不可做表键、字段只读）。返回 builder 接 `.Field(...)`。
  template <class T>
  ffi::TypeBuilder<T> Aggregate(std::string_view name) {
    return ffi::Aggregate<T>(vm_, name);
  }
  /// 借用句柄（可写字段、受 epoch 保护）。同样返回 builder。
  template <class T>
  ffi::TypeBuilder<T> Borrowable(std::string_view name) {
    return ffi::Borrowable<T>(vm_, name);
  }
  /// >16B 的平凡值类型（`glm::mat4`）：按值进出，VM/GC 持有一个 UData 拷贝。
  /// **不可变**——`=` 共享同一个 box，要改就返回新值。
  template <class T>
  ffi::TypeBuilder<T> Boxed(std::string_view name) {
    return ffi::Boxed<T>(vm_, name);
  }
  /// 宿主对象的成员函数：`w:inc()`。`T` 必须已经 `Borrowable<T>` /
  /// `OwnedType<T>`。
  template <auto M>
  void Method(std::string_view type_name, std::string_view method_name,
              ffi::Attrs attrs = {}) {
    ffi::Method<M>(vm_, type_name, method_name, attrs);
  }
  /// VM 拥有的对象（`close` 档）：构造函数写成返回 `ffi::Owned<T>` 的 extern。
  template <class T>
  ffi::TypeBuilder<T> OwnedType(std::string_view name) {
    return ffi::OwnedType<T>(vm_, name);
  }
  /// C++/Lua 共主对象：`T` 用 `std::shared_ptr` 交接，Lua 的 close/`__gc`
  /// 只释放自己那一份。
  template <class T>
  ffi::TypeBuilder<T> SharedType(std::string_view name) {
    return ffi::SharedType<T>(vm_, name);
  }
  /// 给 OwnedType / SharedType 的对象登记 `o:close()`
  /// （幂等；`<close>`/`__gc` 同一控制块）。
  template <class T>
  void Close(std::string_view type_name,
             std::string_view method_name = "close") {
    ffi::Close<T>(vm_, type_name, method_name);
  }
  /// 把一个 C++ 函数接进全局表。签名支持的类型见 `lua.ffi`；**不支持的在
  /// 编译期就编不过**（判据：`tools/ffisigcheck.py`）。
  template <class R, class... A>
  void Extern(std::string_view name, R (*fn)(A...), ffi::Attrs attrs = {}) {
    ffi::Extern(vm_, name, fn, attrs);
  }

  /// 契约清单（JSON，字段见 `state::VM::contract_json`）。
  ///
  /// **为什么这是宿主必须能拿到的东西**：ADR-0008 说"宿主注册表是契约的唯一
  /// 真相源"，而"真相源"只有在**能被机器读**的时候才成立——否则离线调用点
  /// 校验器只能读一份手抄名单，而手抄名单一定会过期（AGENTS §4：推导值不落盘、
  /// 锚在常量上的判据一定会失效）。清单从注册表**当场生成**，没有第二条路可以
  /// 走，也就没有可以漂移的第二份真相。
  std::string dump_contract() const { return vm_.contract_json(); }

  /// 跑一段脚本（解析 → 加载 → 执行）。**不抛异常**：解析失败与运行期错误
  /// 都进 `Outcome`。
  Outcome run(std::string_view src, std::string_view chunkname);

  Idle idle();
  /// 装配时选了哪些库（见构造参数）。宿主用它断言"我拿到的是这一档"。
  libs::Lib libs_enabled() const { return which_; }

  /// 错误对象不是字符串时的固定文案（导出给宿主，别各抄一遍）。
  static constexpr std::string_view kNonStringError =
      "error object is not a string";

  /// 开/关**本次宿主入口**的指令预算（ADR-0008 档位节第三件硬隔离）。
  /// `n < 0` = 关（引擎内脚本档的默认）。
  ///
  /// **这就是"按帧 replenish"的唯一出口**：宿主每帧进脚本之前调一次。
  /// 上一帧的耗尽状态跟着一起清（`budget_tripped`）——它若漏到这一帧，
  /// 第一格投递点就会把一次正常执行判成超限。
  ///
  /// 为什么是宿主调而不是脚本：预算是**宿主给脚本的**配额，脚本能改自己的配额
  /// 就等于没有配额。它也因此**不挂在 debug 计数钩子上**（`debug.sethook`
  /// 会重置 `hookcount`，那是 Lua 可见的）。
  void set_budget(std::int64_t n) { vm_.set_budget(n); }
  /// 本次入口已消耗的指令数（诊断/调预算用；预算关着时是 0）。
  std::int64_t budget_used() const { return vm_.budget_used(); }

  /// **本 VM 的堆上限**（字节）。0 = 不设限（引擎内脚本档的默认）。
  ///
  /// 这是 ADR-0008 档位节四件硬隔离的最后一件——在此之前"内存上限"只存在于
  /// 测试工具里（`memcap.py` 用 `RLIMIT_AS`），那是**判据**不是**产品能力**：
  /// 宿主拿不到它，就没法给外部脚本一个配额。
  ///
  /// 语义与参考的"用户分配器返回 NULL"同形：超限按分配失败处理，于是
  /// "紧急全量 GC → 重试一次 → 仍不行才报 not enough memory"那条既有路径原样
  /// 生效。**OOM 是能被 `pcall` 接住的**（参考同形，`lua_resume` 返回
  /// `LUA_ERRMEM` 之后 `coroutine.resume` 交回 `false, "not enough memory"`）：
  /// 这与指令预算不同，**也不需要**做成接不住——内存是有界的，接住之后每次
  /// 分配仍会失败；把 CPU 也管住的是预算那一件，两件互补。
  void set_memory_limit(std::size_t n) { collector_.set_mem_limit(n); }
  std::size_t memory_limit() const { return collector_.mem_limit(); }
  /// 当前活跃堆字节（走 Collector 记账的那部分）。给宿主做诊断与断言用：
  /// **"帽到底有没有生效"能直接问出来**，不用靠"脚本有没有崩"去猜。
  std::size_t memory_used() const {
    return static_cast<std::size_t>(collector_.total_bytes());
  }
  /// "分配失败 → 紧急 GC → 重试成功"发生过几次。宿主用它验"帽紧但活着"
  /// 这件事真的发生过（与 `memcap.py` 同一口径）。
  std::size_t gc_retry_count() const { return collector_.retry_count(); }

 private:
  gc::RootTable roots_;
  gc::Collector collector_{roots_};
  state::VM vm_;
  /// 装配时选了哪些库。**暴露出来**是为了让宿主能断言自己拿到的是哪一档
  /// （判据要能问"这真的是 External 吗"，而不是"我记得我传了 External"）。
  libs::Lib which_ = libs::Lib::All;
};

inline State::State(libs::Lib which) : vm_(collector_), which_(which) {
  load::open(vm_);
  // **`load::open` 与 `libs::open` 是两步，不是一回事**：前者建 VM（globals /
  // loaded / base 桩 / **coroutine 库**），后者按掩码挂标准库。所以 coroutine
  // 对所有档都在——它不在 `libs::Lib` 里，见那个枚举的注释。
  libs::open(vm_, which);
}

inline State::~State() = default;  // 声明顺序保证 vm_ 先于 collector_ 析构

inline Outcome State::run(std::string_view src, std::string_view chunkname) {
  Outcome out;
  // **入口栈顶：所有失败路径都要收回到这里**（见下面 restore() 的注释）。
  const int entry_top = vm_.top();
  // OOM 计数在入口处的快照：`over_memory` 靠它算出来，而不是去比对错误
  // 消息串（"not enough memory" 与用户自己 `error("not enough memory")`
  // 在这条路上长得一模一样，用消息判会把后者误报成配额用尽）。
  const std::size_t oom0 = collector_.oom_count();
  auto restore = [&] {
    // 实测（M7 切片 15 的对照格 ⓪）：`error('boom')` 之后 top 停在 1 而不是 0。
    // 来源是 `try_call` 的 `top() = func + 1`——它把错误对象留在函数槽上交给
    // 调用方，而调用方（宿主）读走 message 之后就再没人管那格。后果不是崩：
    // ① 那条错误串**一直被当根**，直到下一次 push 覆盖；② 宿主用 `idle()`
    // 断言"不在任何 Lua 调用中间"从此失真——错误之后与成功之后不同形，
    // 而"每帧进一次脚本"的引擎恰恰靠这个断言决定能不能关状态、换脚本。
    vm_.top() = entry_top;
  };
  ast::Arena arena;
  parse::Parser::Options opts;
  parse::Parser p(src, chunkname, arena, opts);
  auto chunk = p.parse_chunk();
  if (!chunk) {
    // **加载期错误走返回值，不走异常**：语法错误发生的时候还没有 Lua 栈，
    // 压根没有可以展开的东西（ADR-0015 决策 11 的 B 通道）。
    out.ok = false;
    out.message = chunk.error().body;
    out.error_was_string = true;
    restore();
    return out;
  }
  // **装配这个 chunk 本身也可能 OOM**（帽设得比当前用量还低时第一个分配就失败），
  // 而它原来在 try 外面 ⇒ Raise 直接穿到宿主。实测症状是
  // `terminate called after throwing an instance of 'lua::Raise@lua.err'`——
  // 这正是 ADR-0015 决策 11 明令禁止的形状（"Raise 永远不许出现在宿主的栈上"）。
  int func = -1;
  try {
    func = load::load_main(vm_, p.take_proto());
  } catch (const Raise& r) {
    if (raw_unwind(r.reason)) throw;  // 装配期不该有 yield，真出现就别吞
    const Value e = vm_.s(static_cast<int>(r.err_value.raw()));
    out.ok = false;
    out.over_memory = collector_.oom_count() != oom0;
    if (is_string(&e)) {
      out.message = std::string(state::VM::string_view_of(e));
      out.error_was_string = true;
    } else {
      out.message = std::string(kNonStringError);
    }
    restore();
    return out;
  } catch (const std::bad_alloc&) {
    // 宿主的堆也满了（parser/arena 走的是 host 分配器，不是 Collector）。
    // 同一道边界要一起接：宿主栈上不许有异常，这条与错误是什么样的无关。
    out.ok = false;
    out.over_memory = true;
    out.message = "not enough memory";
    restore();
    return out;
  }
  try {
    auto r = vm_.try_call(func, 0, state::kMultRet);
    if (r) {
      // **成功路径也要收栈**：`try_call` 用 `kMultRet` ⇒ 脚本的返回值留在
      // 函数槽之上，而宿主这里只拿得到 `Outcome`（没有值的通道），
      // 那些值谁也读不到却**一直是 GC 的根**。实测：每次成功的 run 漏一格，
      // 三格之后 `idle().top` 就从 0 变成 2（写内存判据时当场撞到）。
      // 与错误路径那条同源——都是"宿主读不到的东西留在栈上"。
      restore();
      return out;
    }
    const Value e = vm_.s(static_cast<int>(r.error().value.raw()));
    out.ok = false;
    out.over_budget = vm_.budget_tripped;
    out.over_memory = collector_.oom_count() != oom0;
    if (is_string(&e)) {
      out.message = std::string(state::VM::string_view_of(e));
      out.error_was_string = true;
    } else {
      out.message = std::string(kNonStringError);
    }
    restore();  // **必须在读走 e 之后**：e 就住在 entry_top 之上
    return out;
  } catch (const Raise& r) {
    // **只有 BudgetAbort 会走到这里**：`raw_unwind` 那一族（Yield / CoClose）
    // 到不了宿主入口——Yield 只能从协程里发，而协程的 resume 自己收；CoClose
    // 同理。所以这一格是"清理也烧完预算"的专属出口。
    //
    // 这里**必须把状态清干净**，不能只报个错就走。理由实测过（ADR-0015 决策 11）：
    // 脏帧的代价是延迟发作的——错误位置取自"最上面那帧"于是指向别的函数，
    // GC 沿帧扫栈把死栈槽当根（对象永不回收，槽被复用时还会标到半写的 Value）。
    // 而 `std::deque::clear()` 是连节点一起 free 的，所以清完 CI 链之后
    // 谁都不许再持有 CallInfo*。
    if (r.reason != DeoptReason::BudgetAbort) throw;
    vm_.clear_unwind();
    vm_.cis().clear();
    vm_.tbclist().clear();
    vm_.openupvals().clear();
    vm_.pending().reset();
    vm_.top() = 0;
    out.ok = false;
    out.over_budget = true;
    out.finalizers_ran = false;  // 明说：有 __close 没跑
    out.message = "instruction budget exceeded during cleanup";
    restore();
    return out;
  }
}

inline Idle State::idle() {
  return Idle{vm_.cis().size(), vm_.cur->thread.top};
}

}  // namespace lua::embed
