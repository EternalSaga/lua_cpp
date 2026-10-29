module;
// 没有 import std：GMF 必须自带全部标准库头，clang 模块卫生检查会抓漏 include
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <type_traits>
#include <vector>

export module lua.gc;

import lua.core;

// 宪法 2：RAII 管根，永不拥有对象。GC 本体（三色增量 + 分代 + ephemeron）
// 在 M1 逐行照抄 lgc.c（宪法 6），此处先立根句柄架构的骨架。
export namespace lua::gc {

enum class GcError : std::uint8_t { OutOfMemory };

class Heap {
 public:
  explicit Heap(std::size_t limit_bytes) : limit_(limit_bytes) {}

  /// 错误是值，不是异常（宪法 4）。
  std::expected<void, GcError> allocate(std::size_t bytes) {
    if (bytes > limit_ - used_)
      return std::unexpected(GcError::OutOfMemory);
    used_ += bytes;
    return {};
  }

  /// 根注册表：GC 扫描入口。对象存活与此表无关，注销 ≠ 释放。
  void register_root(void* obj) { roots_.push_back(obj); }
  void unregister_root(void* obj) {
    roots_.erase(std::remove(roots_.begin(), roots_.end(), obj), roots_.end());
  }
  std::size_t root_count() const { return roots_.size(); }
  /// GC 标记阶段遍历根（M1 的 markroots 即基于此）。
  template <class F>
  void for_each_root(F&& f) const {
    for (void* p : roots_) f(p);
  }

 private:
  std::size_t limit_;
  std::size_t used_ = 0;
  std::vector<void*> roots_;
};

/// RAII 根句柄：析构 = 从根表注销。可安全跨挂起点存放——
/// 但必须作为 promise 成员而非协程局部变量（宪法 3）。
template <class T>
class Root {
 public:
  Root(Heap& heap, T* obj) : heap_(&heap), obj_(obj) {
    heap.register_root(obj);
  }
  Root(const Root&) = delete;
  Root& operator=(const Root&) = delete;
  Root(Root&& o) noexcept : heap_(o.heap_), obj_(o.obj_) { o.heap_ = nullptr; }
  Root& operator=(Root&&) = delete;
  ~Root() {
    if (heap_ != nullptr) heap_->unregister_root(obj_);
  }
  T* get() const { return obj_; }

 private:
  Heap* heap_;
  T* obj_;
};

static_assert(!std::is_copy_constructible_v<Root<int>>);
static_assert(std::is_destructible_v<Root<int>>);

}  // namespace lua::gc
