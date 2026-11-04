// tests/ffi_shapes/shapes.hpp — 宿主结构体"形状"语料（M7 类型表对账器的判据面）
//
// **为什么要有这份文件**：对账器的输入是宿主头文件的 AST。如果它只在干净结构体
// 上验过，那它到底"看得见"多少是未知的——本仓已经吃过两次这种亏：
//   * `lexdiff` 在空 `TESTSDIR` 下全绿（空语料冒充通过）；
//   * `clang -Xclang -ast-dump=json` **根本不输出基类说明符**（2026-11-03 实测：
//     `grep -c CXXBaseSpecifier` = 0，文本 dump 同样没有），拿它当字段清单的源，
//     派生类型的基类字段会**静默消失**。
// 所以这里每个形状都带一条**期望判定**（见 shapes.expected.toml），并且
// "接受"与"拒绝"都必须是被量出来的，不是猜的。
//
// 实测口径（clang 21/22，Linux x86-64，libclang 游标 API）：
//   * `clang_Cursor_getOffsetOfField` 的单位是**位**（`Clean::y` = 64），
//     而 `clang_Type_getSizeOf/getAlignOf` 的单位是**字节** ⇒ 混用会差 8 倍；
//   * 算不出时返回**负的错误码**：字段偏移 -1=Invalid、字段对齐/大小 -3=Dependent
//     ⇒ 不许当 0；
//   * **别名是最大的坑**：`clang_Type_getSizeOf` 对 `using`/`typedef` 游标**恒返回
//     0，而且不带错误码**（实测：连 `using AliasOfEmpty = Empty;` 这种指向
//     `sizeof==1` 空结构体的别名也报 0）。所以"从别名取布局"会安静地拿到 0，
//     看起来完全合法 ⇒ 必须顺着 canonical 解析到真正的记录（S25/S26 两格）。
//   * **更危险的是模板声明本身**：它的游标类型是 Invalid，而
//     `clang_Type_getSizeOf` 直接返回 **0**（实测，不是 -1）——0 看起来像
//     "合法的空类型"。所以清单里另给 `cursor_type_invalid` 一个布尔位，
//     下游必须看它，不许拿 size==0 当"空结构体"（S24 钉这件事）；
//   * 位域宽度只有 `clang_getFieldDeclBitWidth` 有（AST JSON 里要挖 ConstantExpr）；
//   * 匿名 union/struct 的名字是 `(anonymous union at 文件:行:列)` ⇒ 可检测；
//   * `packed` 的字段偏移是 0/8/40 位（无 padding）、align=1 ⇒ 与"自然布局"不同，
//     靠对账能发现，但 libclang **读不到属性本身**（它没有任何属性 API）。
#pragma once
#include <cstddef>
#include <cstdint>

// ── 接受：干净形状 ────────────────────────────────────────────────────────

// S01 基线：两个标量字段。期望 offset(x)=0bit, offset(y)=64bit, sizeof=16
struct Clean {
  float x;
  double y;
};

// S02 嵌套聚合体字段（字段本身是另一个注册类型）
struct Nested {
  Clean a;
  int tail;
};

// S03 数组成员：类型串是 `int[4]`，长度在类型里，不是独立字段
struct WithArray {
  int arr[4];
  int n;
};

// S04 指针成员（脚本侧是句柄/不透明值，不是可解引用对象）
struct WithPointer {
  int* p;
  char* name;
};

// S05 强类型标量（enum class + 指定底层类型）：可做表键、参与 ==
enum class StrongEnum : std::uint8_t { kX = 7, kY = 8 };

// S06 普通 enum（C 语义：会渗到外层作用域，且底层类型是实现定义的）
enum PlainEnum { kA = 1, kB = 2 };

// S07 继承：**必须把基类字段一起列进清单**。这一格专门打"用 AST JSON 当源"
//      ——libclang 看得见 `C++ base class specifier`，JSON dump 看不见。
struct Base {
  int b1;
};
struct Derived : Base {
  int d1;
};

// S08 空基类优化：`FromEmpty` 的 sizeof 是 4（不是 8），字段 v 的偏移是 0。
//      期望：基类不产字段，但**不许**因此把 v 的偏移算成 4。
struct Empty {
};
struct FromEmpty : Empty {
  int v;
};

// S09 显式对齐：alignas(32) 让 sizeof=64、`i` 的偏移是 256 位。
//      期望：接受，且偏移必须来自布局计算而不是"前面字段大小之和"。
struct Aligned {
  char c;
  alignas(32) int i;
};

// S10 模板实例化：模板本身没有布局（见 S24），别名要顺着 canonical 解析（S25/S26）。
template <class T>
struct VecT {
  T x, y;
};

// ── 拒绝：给不出正确答案的形状（每条一个原因码）────────────────────────

// S11 位域：宽度是 3 位。脚本侧的字段读写是"整字段"语义，位域要读改写，
//      且 `&Bits::a` 不是对象指针 ⇒ 注册机制根本接不住。原因码 `bitfield`。
struct Bits {
  unsigned a : 3;
  unsigned b : 5;
  int tail;
};

// S12 匿名 union（**异型**）：int 与 float 叠在同一块字节上 ⇒ 类型双关，
//      脚本读一个写另一个会看到"魔法联动"，而这不是别名（别名是同型同址）。
//      原因码 `union-not-supported`。
struct AnonUnion {
  union {
    int as_int;
    float as_float;
  };
  int after;
};

// S13 匿名 struct：成员是**不同偏移**的普通字段（`&AnonStruct::lo` 合法），
//      没有任何歧义 ⇒ 接受。
struct AnonStruct {
  struct {
    int lo;
    int hi;
  };
};

// S14 具名 union：能命名，但"哪个成员活跃"是宿主状态，脚本读别的成员是
//      类型双关。原因码 `union-not-supported`。
struct NamedUnion {
  union {
    int as_int;
    float as_float;
  } u;
  int tag;
};

// S15 packed：布局能算，但**取字段地址是未对齐访问**（`&T::i` 合法而解引用
//      它按 ABI 是错的），而注册机制就是靠成员指针。原因码 `packed`。
struct __attribute__((packed)) Packed {
  char c;
  int i;
  char d;
};

// S16 引用成员：聚合体拷贝赋值不可行（引用不能重绑定）⇒ `value` 档位不成立。
//      原因码 `reference-member`。
struct WithRef {
  int& ref;
  int other;
};

// S17 const 成员：同上，赋值不可行。原因码 `const-member`。
struct WithConst {
  const int ci;
  int other;
};

// S18 柔性数组：sizeof 不含末尾元素，"值拷贝"的字节数根本不够。
//      原因码 `flex-array`。
struct FlexTail {
  int n;
  int v[];
};

// S19 虚函数：多一个 vptr，且对象不再平凡可拷贝 ⇒ `value` 档位不成立。
//      原因码 `polymorphic`。
struct Virtual {
  virtual ~Virtual() = default;
  int v;
};

// S20 非平凡可析构：`std::string` 成员 ⇒ 拷贝/释放都要宿主参与。
//      原因码 `nontrivial`。
#include <string>
struct HasString {
  std::string s;
  int n;
};

// ── 拒绝：命名与身份 ─────────────────────────────────────────────────────

// S21/S22 短名冲突：两个 `Tag`。脚本侧用短名（ADR-0015 决策 1），冲突必须
//      报错而不是自动加后缀。原因码 `short-name-collision`。
namespace scene {
struct Tag {
  int v;
};
}  // namespace scene
namespace render {
struct Tag {
  double v;
};
}  // namespace render

// S23 私有字段：AST 里**看得见**（实测 `hidden` 照样出现在游标里），
//      所以"哪些字段暴露给脚本"是策略，不是事实。期望：只列 public，
//      且**不许**因为看得见就自动暴露。
class PrivateFields {
  [[maybe_unused]] int hidden;  // 不加 maybe_unused 会 -Wunused-private-field

 public:
  int shown;
};

// S24 未实例化模板：它的游标类型是 Invalid，size 报 **0**（不是负数）。
//      期望：显式拒绝。原因码 `uninstantiated-template`。
template <class T>
struct Uninstantiated {
  T v;
};

// S27 glm 式匿名 union：成员是**同一类型的别名**（x/r/s 都是 T，同址）。
//      这是"半自动"那一档：人选定一套别名（x/y/z），工具验证存在性 + 不重叠。
//      与 S12 的区别是**同型 vs 异型**，不是"匿名与否"。
struct AliasUnion {
  union {
    float x, r, s;
  };
  union {
    float y, g, t;
  };
  union {
    float z, b, p;
  };
};

// S25 别名指向**真实存在**的类型：必须顺着 canonical 解析到 `Empty` 再取布局。
//      期望：accept，且字段/大小来自 `Empty`（不是别名自己的 0）。
using AliasOfEmpty = Empty;

// S26 别名指向**未实例化**的模板：canonical 在清单里找不到 ⇒ 拒绝。
//      原因码 `alias-not-instantiated`。宿主真要注册它，得让那个实例化在
//      AST 里真实存在（被用到），而不是只写一个 using。
using Vec2F = VecT<float>;
