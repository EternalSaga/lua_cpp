// vmdriver_alloc.cpp —— vmdriver 的全局 operator new/delete 上限。
//
// 背景（原注释）：参考里"分不出内存"走 luaD_throw 报 `not enough memory`；
// 本侧对应物是 operator new 抛 bad_alloc。ASan 对超过 1 TiB 的分配直接 abort
// （allocator_may_return_null 也不管用），所以单次请求超过 min(RLIMIT_AS, 1TiB)
// 时显式抛 bad_alloc，保证常规/asan 两档判据一致。
//
// 为什么单独成文件：插件模式下 vmdriver 是 libprobe_vmdriver.so，宿主才是有
// 最高符号优先级的可执行文件；全局 operator new 留在 .so 里会被宿主链的 ASan
// 运行时抢占，而 delete 仍绑到本地 ⇒ alloc-dealloc-mismatch。挂进可执行目标
// 后整进程（宿主 + 插件 + liblua_core.so）用同一对 new/delete。
#include <cstddef>
#include <cstdlib>
#include <new>
#include <sys/resource.h>

static constexpr std::size_t kDriverMaxAlloc = std::size_t{1} << 40;  // 1 TiB

void* operator new(std::size_t n) {
  struct rlimit rl {};
  if (::getrlimit(RLIMIT_AS, &rl) == 0 && rl.rlim_cur != RLIM_INFINITY &&
      n > static_cast<std::size_t>(rl.rlim_cur))
    throw std::bad_alloc();
  if (n > kDriverMaxAlloc) throw std::bad_alloc();
  void* p = std::malloc(n);
  if (p == nullptr) throw std::bad_alloc();
  return p;
}
void operator delete(void* p) noexcept { std::free(p); }
void operator delete(void* p, std::size_t) noexcept { std::free(p); }
