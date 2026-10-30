module;
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string_view>

export module lua.obj;

import lua.core;

// 对象模型：忠实 lobject.h。纯数据布局——分配/回收在 lua.gc（依赖方向
// core ← obj ← gc，PLAN §3）。GC 豁免区：裸指针 + 手工链表（宪法 2）。
export namespace lua::obj {

/// TString（lobject.h:407，5.5.1 布局逐位忠实）：
/// - `shrlen` 有符号字节：短串存长度（≥0），长串存 LSTR* 标记（<0）；
/// - 短串数据内联在 `&contents` 起（C 的 FAM 技巧：数据覆盖
///   contents/falloc/ud 三字段，故这三个字段对短串**不可写**）；
/// - 正则长串 `contents` 指向头后内联数据（luaS_sizelngstr(LSTRREG)，
///   falloc/ud 在分配尺寸之外，同样不可写）；
/// - 外部串（LSTRMEM/LSTRFIX，lua_newexternalstring）随 M6 FFI 接线。
/// `hash` 是**可观测规格**（pairs 顺序经桶位暴露，ADR-0009 判据修正）：
/// 短串由 luaS_hash(str,l,seed) 逐位照抄算得；长串惰性算一次（extra 0→1，
/// 起点 hash=seed）。裸分配不走成员初始化器，字段必须显式初始化。
struct TString : GCObject {
  std::uint8_t extra = 0;   ///< 短串：保留字标记；长串："hash 已算"
  std::int8_t shrlen = 0;   ///< 短串长度；长串 = LSTRREG/LSTRFIX/LSTRMEM
  std::uint32_t hash = 0;
  union {
    std::size_t lnglen;     ///< 长串长度
    TString* hnext;         ///< interning 桶链（u.hnext）
  } u{};
  char* contents = nullptr; ///< 长串数据指针；短串：数据从 &contents 起
  /// 外部串 dealloc 对（lobject.h lua_Alloc falloc; void* ud;）——参与布局，M6 启用
  void (*falloc)(void*, void*, std::size_t, std::size_t) = nullptr;
  void* ud = nullptr;

  bool is_shr() const { return shrlen >= 0; }  ///< strisshr
  const char* data() const {                    ///< getstr 族
    return is_shr() ? reinterpret_cast<const char*>(&contents) : contents;
  }
  char* data() { return is_shr() ? reinterpret_cast<char*>(&contents) : contents; }
  std::size_t len() const {                     ///< tsslen
    return is_shr() ? static_cast<std::size_t>(static_cast<std::uint8_t>(shrlen))
                    : u.lnglen;
  }
  std::string_view view() const { return {data(), len()}; }
};

inline constexpr std::int8_t LSTRREG = -1;  ///< lobject.h:398 正则长串
inline constexpr std::size_t size_strshr(std::size_t len) {  // sizestrshr
  return offsetof(TString, contents) + len + 1;
}
inline constexpr std::size_t size_strlng(std::size_t len) {  // luaS_sizelngstr(LSTRREG)
  return offsetof(TString, falloc) + len + 1;
}

/// 哈希部分节点。空槽判定看 value（lobject.h 语义：isempty(gval(n))），
/// key 可被清成 DEADKEY 而占位不断链（clearkey，lgc.c:209）。
/// `next` = gnext（ltable.h:15，Brent 变体链，相对索引，0=链尾）——
/// pairs 顺序 = 物理节点序，链接影响插入落位，必须逐位忠实（M2 UTable）。
/// 布局简化（记录在案）：参考是紧凑 NodeKey union；本处 32B Value 直存，
/// 尺寸/缓存优化留 M5/M7。
struct Node {
  Value key;
  Value value;
  int next = 0;
  bool value_empty() const { return is_empty(&value); }
  bool key_nil() const { return key.tt == tt::VNIL; }  // keyisnil（从未占用）
  GCObject* key_gc() const { return gc_value_n(&key); }
  GCObject* value_gc() const { return gc_value_n(&value); }
  void set_key_dead() { key.tt = tt::TDEADKEY; }  // 指针留槽但不再被追
  bool key_is_dead() const { return key.tt == tt::TDEADKEY; }
};

/// 表（lobject.h:778）。数组部分 + 2 的幂哈希部分，索引 0-based（宪法 1）。
struct Table : GCObject {
  Table* metatable = nullptr;
  GCObject* gclist = nullptr;  // 灰/弱名单链接（lgc.c getgclist）
  Value* array = nullptr;      // asize 项
  std::uint32_t asize = 0;
  Node* node = nullptr;        // nsize 项（2 的幂；nsize==0 ⇔ 参考的 dummynode）
  std::uint32_t nsize = 0;
  Node* lastfree = nullptr;    // getfreepos 游标（参考存 Limbox；nsize≥8 才启用）
  std::uint32_t lenhint = 0;   // #t 的 border 提示（lenhint，ltable.c:1297）
  // **没有 mode 字段，这是刻意的**：5.5.1 的 Table 里就没有这一项，
  // `traversetable`（lgc.c:608）每轮现场 `getmode`（lgc.c:595）重读元表的
  // `__mode`。存成字段就会把"中途改 __mode"这个可观察面做错，
  // 判据见 Collector::mode_of 与 vm_tests 的 V127c。
};

// GCObject ↔ 具体类型（C 的 obj2gco/gco2t 族）
inline GCObject* obj2gco(GCObject* o) { return o; }
inline TString* gco2ts(GCObject* o) { return static_cast<TString*>(o); }
inline Table* gco2t(GCObject* o) { return static_cast<Table*>(o); }

}  // namespace lua::obj
