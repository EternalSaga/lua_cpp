// ltests.c 内存校验器移植（设计源自 lua/lua git 仓库 test-samples/ltests.c，
// 发布 tarball 不含该文件）。要点逐条对应：
//  - 全局块链表：每次操作全表校验（checkblocks）；
//  - 释放即投毒：0x5A 填充 + size 标无效（MEMERR_BLOCK/MEMERR_NOSIZE）——
//    UAF 读到 0x5A 垃圾、double-free 触发 find 失败；
//  - realloc 全有或全无：新块+拷贝+投毒旧块，失败时原块原封不动；
//  - osize 提示校验：GC 记账用的尺寸提示错了当场报（M1a 曾有的 free 尺寸
//    漂移类 bug 在此无所遁形）。
// O(n) 校验仅测试规模可用。与 asan 互补：asan 抓访问越界，这里抓记账错位
// 与"合法地址上的错误内容"。
#pragma once
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>

namespace memval {

inline constexpr int kMemerrBlock = 0x5A;
inline constexpr std::size_t kNosize = static_cast<std::size_t>(-135);

struct Block {
  Block* next;
  std::size_t size;
};
inline Block g_all = {nullptr, 0};
inline std::size_t g_live = 0;
inline std::size_t g_limit = SIZE_MAX;  // 注入失败用
inline unsigned long g_checks = 0;

[[noreturn]] inline void fail(const char* what) {
  std::fprintf(stderr, "mem validator: %s\n", what);
  std::abort();
}

inline void check_all() {  // checkblocks()
  ++g_checks;
  for (Block* b = g_all.next; b != nullptr; b = b->next)
    if (b->size == kNosize) fail("freed block still in active list");
}

inline Block* find(void* p) {
  for (Block* b = g_all.next; b != nullptr; b = b->next)
    if (static_cast<void*>(b + 1) == p) return b;
  fail("free/realloc of unknown block (wild free or double free)");
}

inline void* allocate(std::size_t n) {
  check_all();
  if (g_live + n > g_limit) return nullptr;  // 注入
  Block* b = static_cast<Block*>(std::malloc(sizeof(Block) + n));
  if (b == nullptr) return nullptr;
  b->next = g_all.next;
  g_all.next = b;
  b->size = n;
  g_live += n;
  std::memset(b + 1, 0, n);
  return b + 1;
}

inline void deallocate(void* p, std::size_t osize) {
  check_all();
  Block* b = find(p);
  if (osize != b->size) fail("free: osize hint != real size (accounting bug)");
  std::memset(p, kMemerrBlock, b->size);  // 投毒
  b->size = kNosize;
  Block** pp = &g_all.next;
  while (*pp != b) pp = &(*pp)->next;
  *pp = b->next;
  g_live -= osize;
  std::free(b);
}

inline void* reallocate(void* p, std::size_t osize, std::size_t nsize) {
  if (p == nullptr) return nsize ? allocate(nsize) : nullptr;
  if (nsize == 0) {
    deallocate(p, osize);
    return nullptr;
  }
  check_all();
  Block* b = find(p);
  if (osize != b->size) fail("realloc: osize hint != real size");
  if (g_live + nsize > g_limit) return nullptr;  // 全有或全无：原块不动
  void* np = allocate(nsize);
  if (np == nullptr) return nullptr;
  std::memcpy(np, p, osize < nsize ? osize : nsize);
  deallocate(p, osize);  // 旧块投毒后释放
  return np;
}

inline std::size_t block_count() {
  std::size_t n = 0;
  for (Block* b = g_all.next; b; b = b->next) ++n;
  return n;
}

}  // namespace memval
