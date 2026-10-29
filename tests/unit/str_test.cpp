// M2a TString 单元测试：忠实 luaS_hash（金标准向量来自 lstring.c 源码
// 直接编译，见下方注释）/ interning 与死串复活 / 长串惰性哈希 / 串表伸缩 /
// GC 集成（保活、回收摘链、零泄漏）/ ltests 校验器压测。
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <print>
#include <string>
#include <vector>

#include "mem_validator.h"

import lua.core;
import lua.err;
import lua.gc;
import lua.obj;

static int g_total = 0, g_passed = 0;
#define CHECK(name, cond)                                      \
  do {                                                         \
    ++g_total;                                                 \
    if (cond) { ++g_passed; std::print("  PASS {}\n", name); } \
    else std::print("  FAIL {}\n", name);                      \
  } while (0)

using namespace lua;
using gc::Collector;
using gc::RootTable;

// 记账分配器（同 gc_test）：live 必须比 Collector 后声明（先析构禁止——
// ~Collector 用它记账）
struct TestAlloc {
  std::size_t limit = SIZE_MAX;
  std::size_t live = 0;
  void* realloc_fn(void* p, std::size_t osize, std::size_t nsize) {
    if (nsize == 0) {
      if (p) { std::free(p); live -= osize; }
      return nullptr;
    }
    if (live + nsize > limit) return nullptr;
    void* np = std::realloc(p, nsize);
    if (np) live += nsize - osize;
    return np;
  }
};

static Value gcv(GCObject* o) {
  Value v;
  set_gc(&v, o);
  return v;
}

struct Fixture {
  RootTable rt;
  TestAlloc alloc;
  Collector c;
  explicit Fixture(std::size_t limit = SIZE_MAX) : c(rt) {
    alloc.limit = limit;
    c.set_allocator([this](void* p, std::size_t o, std::size_t n) {
      return alloc.realloc_fn(p, o, n);
    });
    c.stop();
  }
};

static constexpr std::uint32_t SEED = 0x55aa1234u;  // Collector 默认 seed

// 金标准向量：luaS_hash 函数体由 sed 从 lstring.c 原文提取、gcc 编译生成
// （非转写！），seed 边界含 0 与 UINT_MAX，高位字节覆盖 cast_byte 语义。
struct HVec {
  const char* s;
  std::uint32_t seed;
  std::uint32_t want;
};

int main() {
  std::print("== M2a TString ==\n");

  // T1: hash 金标准（逐位一致是 pairs 顺序对拍的前提，ADR-0009）
  {
    const HVec vecs[] = {
        {"", SEED, 0x55AA1234u},
        {"a", SEED, 0x9F06D9BBu},
        {"abc", SEED, 0x8EB1FC24u},
        {"keep-me", SEED, 0x80F9F7BEu},
        {"0123456789012345678901234567890123456789", SEED, 0xD317DD7Du},
        {"01234567890123456789012345678901234567890", SEED, 0x4BDA2B2Du},
        {"res", SEED, 0x8EB1B040u},
        {"interned-like", SEED, 0xFE78A84Eu},
        {"abc", 0x00000000u, 0x000308E7u},
        {"abc", 0xFFFFFFFFu, 0xCC008C79u},
    };
    bool ok = true;
    for (auto& v : vecs)
      if (Collector::hash_shr(v.s, std::strlen(v.s), v.seed) != v.want)
        ok = false;
    // 高位字节向量（"\xff\xfe\x01"，C 侧同程序生成 = 0x8EB7CE47）
    const char hi[] = {'\xff', '\xfe', '\x01'};
    if (Collector::hash_shr(hi, 3, SEED) != 0x8EB7CE47u) ok = false;
    CHECK("T1 luaS_hash 金标准向量逐位一致（11 例）", ok);
  }

  // T2: interning——短串同内容同指针；40/41 边界（≤40 intern，41 长串）
  {
    Fixture f;
    auto* a = f.c.new_string("hello");
    auto* b = f.c.new_string("hello");
    auto s40(std::string(40, 'x')), s41(std::string(41, 'x'));
    auto* l40a = f.c.new_string(s40);
    auto* l40b = f.c.new_string(s40);
    auto* l41a = f.c.new_string(s41);
    auto* l41b = f.c.new_string(s41);
    CHECK("T2 短串 intern 同一化；40B 短/41B 长（长串不 intern）",
          a == b && l40a == l40b && l41a != l41b && l41a->is_shr() == false &&
              l41a->view() == std::string_view(s41));
  }

  // T3: 长串惰性哈希——初值 hash==seed、extra==0；hash_long 后 extra==1
  // 且等于金标准（同一 luaS_hash，seed 起点）。用金标准的 41 位数字串。
  {
    Fixture f;
    const char digits41[] = "01234567890123456789012345678901234567890";
    auto* ts = f.c.new_string(digits41);
    bool pre = ts->hash == SEED && ts->extra == 0;
    auto h = f.c.hash_long(ts);
    CHECK("T3 长串惰性哈希：seed 起点 → 金标准 0x4BDA2B2D，extra 置位",
          pre && ts->extra == 1 && h == 0x4BDA2B2Du && f.c.hash_long(ts) == h);
  }

  // T4: 死串复活——翻白后、扫到前 intern 同内容 → 同指针 changewhite 复活
  //（allgc LIFO：先建的死串排在后建活表之后，sweeptolive 停在活表不触及它）
  {
    Fixture f;
    auto* s = f.c.new_string("res");  // 无根 → 本轮将死
    auto* live = f.c.new_table(1);    // 后建 → allgc 更靠前
    f.c.add_root(live);
    f.c.run_until(gc::State::SweepAllgc);  // 原子翻白完成，清扫未及
    CHECK("T4a 前置：串此刻已死未清", f.c.is_dead(s) && f.c.is_alive(s));
    auto* s2 = f.c.new_string("res");
    CHECK("T4b intern 命中死串：同指针复活", s2 == s && !f.c.is_dead(s));
    f.c.run_until(gc::State::Pause);  // 完成清扫
    CHECK("T4c 复活后存活", f.c.is_alive(s));
  }

  // T5: 串表伸缩——129 个唯一串触发 128→256；全灭后 checkSizes 缩回
  {
    Fixture f;
    for (int i = 0; i < 129; i++) f.c.new_string("str-" + std::to_string(i));
    bool grew = f.c.strt_size() == 256 && f.c.strt_nuse() == 129 &&
                f.c.strt_check();
    f.c.full_gc();  // 全部无根 → 回收摘链；SweepEnd 的 checkSizes 减半
    CHECK("T5 串表 128→256 扩容、回收后 nuse=0 且缩回",
          grew && f.c.strt_nuse() == 0 && f.c.strt_size() == 128 &&
              f.c.strt_check());
  }

  // T6: GC 集成——表引用保活；断根回收；重 intern 得新对象
  {
    Fixture f;
    auto* t = f.c.new_table(1);
    f.c.add_root(t);
    auto* s = f.c.new_string("held");
    f.c.set_array(t, 0, gcv(s));
    f.c.full_gc();
    bool held = f.c.is_alive(s);
    f.c.clear_extra_roots();  // 断根
    f.c.full_gc();
    auto* s2 = f.c.new_string("held");
    CHECK("T6 表引用保活 / 断根回收（strt 摘链）/ 重 intern 新指针",
          held && !f.c.is_alive(s) && s2 != s);
  }

  // T7: 数据完整性——内嵌 NUL、终止符、短/长两条 data() 路径
  {
    Fixture f;
    const char raw[] = {'a', '\0', 'b'};
    auto* s = f.c.new_string({raw, 3});
    const char rawL[] = {'a', '\0', 'b'};
    std::string big(41, 'z');
    big[1] = '\0';
    auto* l = f.c.new_string(big);
    CHECK("T7 内嵌 NUL 保长度语义；C 终止符存在；长串 contents 路径",
          s->len() == 3 && std::memcmp(s->data(), raw, 3) == 0 &&
              s->data()[3] == '\0' && l->len() == 41 &&
              std::memcmp(l->data(), big.data(), 41) == 0 &&
              l->contents[41] == '\0');
  }

  // T8: ltests 校验器压测——短/长串 × 表引用 × 混合 GC 模式 churn，
  // 关闭后零泄漏（长串数据内联单块，osize 提示必须精确）
  {
    int dummy_sink = 0;
    std::size_t live_after = 1;
    bool inv_ok = true;
    {
      RootTable rt;
      Collector c{rt};
      memval::g_live = 0;
      memval::g_all.next = nullptr;
      c.set_allocator([](void* p, std::size_t o, std::size_t n) {
        return memval::reallocate(p, o, n);
      });
      c.stop();
      std::uint32_t seed = 7;
      auto rnd = [&](int mod) {
        seed = seed * 1103515245u + 12345u;
        return static_cast<int>((seed >> 8) % static_cast<unsigned>(mod));
      };
      std::vector<obj::TString*> pool;
      std::vector<obj::Table*> tabs;
      for (int round = 0; round < 200; round++) {
        switch (rnd(8)) {
          case 0:
          case 1: {
            int len = rnd(2) ? rnd(40) : 40 + rnd(30);  // 短/长混合
            std::string s(static_cast<std::size_t>(len),
                          static_cast<char>('a' + rnd(26)));
            auto* ts = c.new_string(s);
            pool.push_back(ts);
            if (rnd(3) == 0) c.add_root(ts);
            break;
          }
          case 2:
            if (!pool.empty() && !tabs.empty()) {
              auto* t = tabs[rnd(static_cast<int>(tabs.size()))];
              if (t->asize > 0)
                c.set_array(t, rnd(static_cast<int>(t->asize)),
                            gcv(pool[rnd(static_cast<int>(pool.size()))]));
            }
            break;
          case 3: {
            auto* t = c.new_table(2);
            tabs.push_back(t);
            if (rnd(2)) c.add_root(t);
            break;
          }
          case 4:
            c.full_gc();
            std::erase_if(pool,
                          [&](obj::TString* p) { return !c.is_alive(p); });
            std::erase_if(tabs,
                          [&](obj::Table* p) { return !c.is_alive(p); });
            break;
          case 5:
            if (c.kind() == gc::Kind::Inc) c.single_step();
            else c.step();
            break;
          case 6:
            if (c.kind() == gc::Kind::Inc) c.set_generational(true);
            else {
              c.set_generational(false);
              c.run_until(gc::State::Pause);
            }
            break;
          default:
            pool.clear();  // 断根
            break;
        }
        // 任何步/模式切换都可能回收：每轮剔除悬垂池项（gc_test T30 同款纪律）
        std::erase_if(pool,
                      [&](obj::TString* p) { return !c.is_alive(p); });
        std::erase_if(tabs,
                      [&](obj::Table* p) { return !c.is_alive(p); });
        if (!c.strt_check()) inv_ok = false;  // NDEBUG 下 assert 会被剥，显式记旗
      }
      dummy_sink = static_cast<int>(c.strt_nuse());
    }
    live_after = memval::g_live;  // 必须在作用域外取：~Collector 在 } 处跑
    std::print("     [T8 诊断] live_after={} inv_ok={} checks={}\n",
               live_after, inv_ok, memval::g_checks);
    CHECK("T8 校验器压测：串表不变式全程成立、关闭零泄漏",
          live_after == 0 && inv_ok && dummy_sink >= 0 && memval::g_checks > 100);
  }

  std::print("== M2a str: {}/{} ==\n", g_passed, g_total);
  return g_passed == g_total ? 0 : 1;
}
