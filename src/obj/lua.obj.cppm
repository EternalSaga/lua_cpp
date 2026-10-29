module;
#include <cstdint>
#include <cstring>
#include <string_view>

export module lua.obj;

import lua.core;

// 对象模型：忠实 lobject.h。纯数据布局——分配/回收在 lua.gc（依赖方向
// core ← obj ← gc，PLAN §3）。GC 豁免区：裸指针 + 手工链表（宪法 2）。
export namespace lua::obj {

/// TString（lobject.h:407）。短串内容内联在头之后（C 的 FAM 技巧，
/// luaC_newobjdt 的 offset 方案照抄）；长串 M2 再分 LSTRREG/LSTRMEM。
struct TString : GCObject {
  std::uint32_t hash = 0;
  std::uint32_t len = 0;
  char* data() { return reinterpret_cast<char*>(this + 1); }
  const char* data() const { return reinterpret_cast<const char*>(this + 1); }
  std::string_view view() const { return {data(), len}; }
};
inline constexpr std::size_t size_strshr(std::size_t len) {  // sizestrshr
  return sizeof(TString) + len + 1;
}

/// 哈希部分节点。空槽判定看 value（lobject.h 语义：isempty(gval(n))），
/// key 可被清成 DEADKEY 而占位不断链（clearkey，lgc.c:209）。
/// M2 换 ltable.h 的紧凑 Node + 0-based rehash 规则。
struct Node {
  Value key;
  Value value;
  bool value_empty() const { return is_empty(&value); }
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
  Node* node = nullptr;        // nsize 项（2 的幂）
  std::uint32_t nsize = 0;
  /// 弱表模式（getmode 返回值语义）：bit0 弱值，bit1 弱键。
  /// M1b 直接置位；'__mode' 元表字符串解析随 ltm 落地。
  std::uint8_t mode = 0;
};

// GCObject ↔ 具体类型（C 的 obj2gco/gco2t 族）
inline GCObject* obj2gco(GCObject* o) { return o; }
inline TString* gco2ts(GCObject* o) { return static_cast<TString*>(o); }
inline Table* gco2t(GCObject* o) { return static_cast<Table*>(o); }

}  // namespace lua::obj
