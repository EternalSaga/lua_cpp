// tools/ffi/shape_dump.cpp — 用 libclang 的游标 API 把宿主结构体的**形状**倒成
// 机器可读的 JSON（M7 类型表对账器的来源 A）。
//
// **为什么是 libclang 而不是 `clang -Xclang -ast-dump=json`**（2026-11-03 实测）：
// JSON dump **不输出基类说明符**（`struct D : B` 里 `grep -c CXXBaseSpecifier` = 0，
// clang 21/22 都一样，文本 dump 同样没有），拿它当字段清单的源，派生类型的基类
// 字段会**静默消失**。libclang 的游标看得见（`CXCursor_CXXBaseSpecifier`）。
// 语料里的 `Derived` 那一格就是钉这件事的。
//
// **为什么不用 `__attribute__((annotate(...)))` 传语义**：libclang **没有任何属性
// API**——读注解的两个函数（`clang_Cursor_getNumAnnotations`）在 clang 21/22 的
// libclang 里连符号都不存在（历史上也只对 Objective-C 有效）。所以这里只倒
// **事实**（名字/偏移/大小/可见性/位域宽度），策略一律不在这条路上。
//
// 单位（踩过就写死）：`clang_Cursor_getOffsetOfField`/`getOffsetOfBase` 是**位**，
// `clang_Type_getSizeOf`/`getAlignOf` 是**字节**；算不出返回**负的错误码**
// （Invalid=-1, Incomplete=-2, Dependent=-3, NotConstantSize=-4,
//  InvalidFieldName=-5, Undeduced=-6）——**不许当 0**，所以这里把错误码名字一起倒出来。
//
// 输出必须逐字节可复现：只倒**目标文件里**的声明（系统头会随 libstdc++ 版本变），
// 按 (命名空间, 名字) 排序，不写指针/时间戳。
#include <clang-c/Index.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

std::string Str(CXString s) {
  std::string out = clang_getCString(s) ? clang_getCString(s) : "";
  clang_disposeString(s);
  return out;
}

std::string KindSpelling(CXCursor c) {
  return Str(clang_getCursorKindSpelling(clang_getCursorKind(c)));
}

std::string TypeKind(CXType t) { return Str(clang_getTypeKindSpelling(t.kind)); }

/// 负数错误码翻成名字：让读 JSON 的人不必去背 Index.h。
std::string LayoutErrorName(long long v) {
  switch (v) {
    case CXTypeLayoutError_Invalid: return "Invalid";
    case CXTypeLayoutError_Incomplete: return "Incomplete";
    case CXTypeLayoutError_Dependent: return "Dependent";
    case CXTypeLayoutError_NotConstantSize: return "NotConstantSize";
    case CXTypeLayoutError_InvalidFieldName: return "InvalidFieldName";
    case CXTypeLayoutError_Undeduced: return "Undeduced";
    default: return v < 0 ? "Unknown" : "";
  }
}

/// 尾部 `}`/`]` 之类的噪声去掉：`union (anonymous at …)` 就判成匿名。
static bool SpellingIsAnonymous(const std::string& n) {
  return n.empty() || n.rfind("union (anonymous", 0) == 0 ||
         n.rfind("struct (anonymous", 0) == 0 ||
         n.rfind("(anonymous", 0) == 0 || n.rfind("(unnamed", 0) == 0;
}

const char* AccessName(CXCursor c) {
  switch (clang_getCXXAccessSpecifier(c)) {
    case CX_CXXPublic: return "public";
    case CX_CXXProtected: return "protected";
    case CX_CXXPrivate: return "private";
    default: return "none";
  }
}

/// JSON 字符串转义（只需要控制字符与引号/反斜杠；名字来自 C++ 标识符，
/// 但匿名实体的名字里带 `(anonymous union at 文件:行:列)`，路径要能活着过 JSON）。
std::string Esc(const std::string& s) {
  std::string o;
  for (char ch : s) {
    switch (ch) {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\t': o += "\\t"; break;
      case '\r': o += "\\r"; break;
      default:
        if (static_cast<unsigned char>(ch) < 0x20) {
          char b[8];
          std::snprintf(b, sizeof b, "\\u%04x", ch);
          o += b;
        } else {
          o += ch;
        }
    }
  }
  return o;
}

std::string Quote(const std::string& s) { return "\"" + Esc(s) + "\""; }

/// 数字字段：负数时**同时**给 error 名，读的人不可能把 -1 当成 1 字节。
std::string Num(const char* key, long long v) {
  char b[128];
  std::snprintf(b, sizeof b, "\"%s\": %lld", key, v);
  std::string out = b;
  if (v < 0) {
    std::snprintf(b, sizeof b, ", \"%s_error\": %s", key,
                  Quote(LayoutErrorName(v)).c_str());
    out += b;
  }
  return out;
}

struct Field {
  std::string name, type, type_kind, access, decl_kind;
  CXCursor decl{};  // 字段类型的声明游标（用来判断"匿名记录是不是有名字的字段"）
  long long offset = 0, align = 0, bits = 0;
  bool is_const = false, anonymous = false;
  std::string offset_err, align_err;
};

struct Base {
  std::string name, type_kind;
  long long offset = 0;
  bool virtual_base = false;
  std::string offset_err;
};

struct Record {
  std::string ns, name, canonical, type_kind, cursor_kind, location;
  std::string size_err, align_err;
  long long size = 0, align = 0;
  bool is_definition = false;
  bool is_alias = false;
  bool has_anonymous_member = false;  // 见 Visit 里的说明（libclang 不交这个字段）
  bool cursor_type_invalid = false;   // 模板声明本身：size 会报 **0**，不是"算不出"
  std::vector<Field> fields;
  std::vector<Base> bases;
  std::vector<std::pair<std::string, long long>> enumerators;
  std::vector<CXCursor> anon_records;  // 子节点里的匿名记录（稍后判定是不是成员）
  bool is_template = false;
};

std::string g_target_file;  // 只倒这个文件里的声明（系统头会随版本变）

std::string NamespaceOf(CXCursor c) {
  std::string out;
  for (CXCursor p = clang_getCursorSemanticParent(c);
       !clang_equalCursors(p, clang_getNullCursor()) &&
       clang_getCursorKind(p) != CXCursor_TranslationUnit;) {
    std::string n = Str(clang_getCursorSpelling(p));
    if (!n.empty()) out = n + (out.empty() ? "" : "::") + out;
    p = clang_getCursorSemanticParent(p);
  }
  return out;
}

std::string LocationOf(CXCursor c) {
  CXFile f;
  unsigned line = 0, col = 0;
  clang_getSpellingLocation(clang_getCursorLocation(c), &f, &line, &col, nullptr);
  std::string file = Str(clang_getFileName(f));
  // 只留 basename：绝对路径会让输出随 checkout 目录变（不可复现）
  auto slash = file.find_last_of('/');
  if (slash != std::string::npos) file = file.substr(slash + 1);
  char b[64];
  std::snprintf(b, sizeof b, "%s:%u", file.c_str(), line);
  return b;
}

bool InTarget(CXCursor c) {
  if (g_target_file.empty()) return true;
  CXFile f;
  clang_getSpellingLocation(clang_getCursorLocation(c), &f, nullptr, nullptr, nullptr);
  std::string file = Str(clang_getFileName(f));
  return file == g_target_file;
}

/// 字段：名字/偏移/类型/可见性/位域宽度/是否匿名/是否 const/对齐
void VisitField(CXCursor c, Record& r) {
  Field f;
  f.name = Str(clang_getCursorSpelling(c));
  CXType t = clang_getCursorType(c);
  f.type = Str(clang_getTypeSpelling(t));
  f.type_kind = TypeKind(t);
  // 字段是聚合体时，"它是 struct 还是 union" **不在 type_kind 里**（实测
  // `NamedUnion::u` 的 type_kind 是 `Record`），只能去问类型声明的游标。
  // 漏了这一步，"字段是 union" 这条拒绝规则就永远不响。
  f.decl = clang_getTypeDeclaration(t);
  if (clang_equalCursors(f.decl, clang_getNullCursor()) == 0)
    f.decl_kind = Str(clang_getCursorKindSpelling(clang_getCursorKind(f.decl)));
  f.is_const = clang_isConstQualifiedType(t) != 0;
  f.access = AccessName(c);
  f.anonymous = f.name.empty() || f.name.rfind("(anonymous", 0) == 0;
  f.offset = clang_Cursor_getOffsetOfField(c);
  f.offset_err = LayoutErrorName(f.offset);
  f.align = clang_Type_getAlignOf(t);
  f.align_err = LayoutErrorName(f.align);
  int bw = clang_getFieldDeclBitWidth(c);
  f.bits = bw > 0 ? bw : 0;  // 0 / 负数都表示"不是位域"
  r.fields.push_back(std::move(f));
}

void VisitBase(CXCursor c, Record& r, CXCursor parent) {
  Base b;
  CXType t = clang_getCursorType(c);
  b.name = Str(clang_getTypeSpelling(t));
  b.type_kind = TypeKind(t);
  b.offset = clang_getOffsetOfBase(parent, c);
  b.offset_err = LayoutErrorName(b.offset);
  b.virtual_base = clang_isVirtualBase(c) != 0;
  r.bases.push_back(std::move(b));
}

void VisitEnumConstant(CXCursor c, Record& r) {
  r.enumerators.emplace_back(Str(clang_getCursorSpelling(c)),
                             clang_getEnumConstantDeclValue(c));
}

std::string Dump(const Record& r) {
  std::string o = "  {\n";
  o += "    \"ns\": " + Quote(r.ns) + ",\n";
  o += "    \"name\": " + Quote(r.name) + ",\n";
  o += "    \"canonical\": " + Quote(r.canonical) + ",\n";
  o += "    \"cursor_kind\": " + Quote(r.cursor_kind) + ",\n";
  o += "    \"type_kind\": " + Quote(r.type_kind) + ",\n";
  o += "    \"location\": " + Quote(r.location) + ",\n";
  o += "    \"is_definition\": " + std::string(r.is_definition ? "true" : "false") + ",\n";
  o += "    \"is_template\": " + std::string(r.is_template ? "true" : "false") + ",\n";
  o += "    \"is_alias\": " + std::string(r.is_alias ? "true" : "false") + ",\n";
  o += "    \"has_anonymous_member\": " + std::string(r.has_anonymous_member ? "true" : "false") + ",\n";
  o += "    \"cursor_type_invalid\": " + std::string(r.cursor_type_invalid ? "true" : "false") + ",\n";
  o += "    " + Num("size_bytes", r.size) + ",\n";
  o += "    " + Num("align_bytes", r.align) + ",\n";
  o += "    \"bases\": [";
  for (size_t i = 0; i < r.bases.size(); i++) {
    const Base& b = r.bases[i];
    o += std::string(i ? ", " : "") + "{\"name\": " + Quote(b.name) +
         ", \"type_kind\": " + Quote(b.type_kind) + ", " + Num("offset_bits", b.offset) +
         ", \"virtual\": " + (b.virtual_base ? "true" : "false") + "}";
  }
  o += "],\n    \"fields\": [";
  for (size_t i = 0; i < r.fields.size(); i++) {
    const Field& f = r.fields[i];
    o += std::string(i ? ", " : "") + "{\"name\": " + Quote(f.name) +
         ", \"type\": " + Quote(f.type) + ", \"type_kind\": " + Quote(f.type_kind) +
         ", \"decl_kind\": " + Quote(f.decl_kind) +
         ", \"access\": " + Quote(f.access) + ", " + Num("offset_bits", f.offset) +
         ", " + Num("align_bytes", f.align) + ", \"bitwidth\": " +
         (f.bits ? std::to_string(f.bits) : "null") + ", \"const\": " +
         (f.is_const ? "true" : "false") + ", \"anonymous\": " +
         (f.anonymous ? "true" : "false") + "}";
  }
  o += "],\n    \"enumerators\": [";
  for (size_t i = 0; i < r.enumerators.size(); i++) {
    o += std::string(i ? ", " : "") + "{\"name\": " + Quote(r.enumerators[i].first) +
         ", \"value\": " + std::to_string(r.enumerators[i].second) + "}";
  }
  o += "]\n  }";
  return o;
}

std::vector<Record> g_records;

enum CXChildVisitResult Visit(CXCursor c, CXCursor, CXClientData) {
  CXCursorKind k = clang_getCursorKind(c);
  bool is_record = k == CXCursor_StructDecl || k == CXCursor_ClassDecl ||
                   k == CXCursor_UnionDecl || k == CXCursor_EnumDecl;
  bool is_template = k == CXCursor_ClassTemplate || k == CXCursor_FunctionTemplate ||
                     k == CXCursor_TypeAliasTemplateDecl;
  // typedef / using 别名也要倒出来：实测 `using Vec2F = VecT<float>;` **不会**
  // 实例化模板，AST 里没有它的布局（size 报 -2 Incomplete）。⇒ 别名不能当类型
  // 注册，必须等宿主真的实例化它。不收别名就会漏掉这一整类错误。
  bool is_alias = k == CXCursor_TypedefDecl || k == CXCursor_TypeAliasDecl;
  // 隐式实例化也要倒出来（`using Vec2F = VecT<float>;` 会让 `VecT<float>` 出现）。
  // 不收它就出现"别名指向一个清单里不存在的类型"——别名那一格就永远对不上。

  if (!is_record && !is_template && !is_alias) return CXChildVisit_Recurse;
  if (!InTarget(c)) return CXChildVisit_Recurse;

  Record r;
  r.cursor_kind = KindSpelling(c);
  r.name = Str(clang_getCursorSpelling(c));
  r.ns = NamespaceOf(c);
  r.location = LocationOf(c);
  r.is_template = is_template;
  r.is_alias = is_alias;
  r.is_definition = is_record && clang_isCursorDefinition(c) != 0;
  CXType t = clang_getCursorType(c);
  r.canonical = Str(clang_getTypeSpelling(clang_getCanonicalType(t)));
  r.type_kind = TypeKind(t);
  // 模板声明（`template <class T> struct X`）的游标类型是 Invalid，而
  // `clang_Type_getSizeOf` 对它返回 **0**（实测）——比返回负数更危险，因为 0
  // 看起来像"合法的空类型"。这里显式记一笔，让下游必须处理，不许把 0 当真。
  r.cursor_type_invalid = (t.kind == CXType_Invalid);
  if (is_record) {
    r.size = clang_Type_getSizeOf(t);
    r.align = clang_Type_getAlignOf(t);
  }
  // 子节点要按父游标归类，所以这里**不**用递归，直接自己扫一层
  struct Ctx {
    Record* r;
    CXCursor self;
  } ctx{&r, c};
  clang_visitChildren(
      c,
      +[](CXCursor cc, CXCursor, CXClientData d) {
        auto* x = static_cast<Ctx*>(d);
        switch (clang_getCursorKind(cc)) {
          case CXCursor_FieldDecl: VisitField(cc, *x->r); break;
          case CXCursor_CXXBaseSpecifier: VisitBase(cc, *x->r, x->self); break;
          case CXCursor_EnumConstantDecl: VisitEnumConstant(cc, *x->r); break;
          case CXCursor_StructDecl:
          case CXCursor_UnionDecl:
          case CXCursor_ClassDecl: {
            // 匿名嵌套记录 ⇒ 父类型有"无法命名的成员"。libclang **不会**把它当
            // FieldDecl 交出来（实测 `AnonUnion` 的 fields 只有 `after`），所以
            // 这条只能从子节点判——漏了它，匿名 union/struct 会被当成干净形状。
            std::string n = Str(clang_getCursorSpelling(cc));
            bool anon = n.empty() || n.rfind("(anonymous", 0) == 0 ||
                        n.rfind("(unnamed", 0) == 0;
            if (anon) {
              // **不能**只看"子节点是匿名记录"：`union { int a; } u;` 的类型是
              // 匿名 union，但成员**有名字**（`u`），那是"字段是 union"而不是
              // "无法命名的成员"（实测两者都会命中粗判据，把 NamedUnion 误判成
              // anonymous-member）。判据：没有任何字段的类型指向这个记录 ⇒ 它
              // 才是匿名成员。
              x->r->anon_records.push_back(cc);
            }
            break;
          }
          default: break;
        }
        return CXChildVisit_Continue;
      },
      &ctx);
  // 匿名记录：**下钻**把它注入的成员平铺进来（glm 式同型别名靠这一步才看得见）。
  // 偏移用 `clang_Type_getOffsetOf(父类型, 成员名)`——匿名成员的注入名在父作用域
  // 里是可解析的（实测 `union { float x, r; };` 的 x、r 都报 0，同级 tail 报 32）。
  {
    struct AnonCtx {
      CXType parent;
      Record* r;
    } actx{clang_getCursorType(c), &r};
    for (const CXCursor& ar : r.anon_records) {
      bool named_by_field = false;
      for (const Field& f : r.fields)
        if (clang_equalCursors(f.decl, ar) != 0) { named_by_field = true; break; }
      if (named_by_field) continue;   // 有名字的字段（`union {…} u;`）：不是注入
      r.has_anonymous_member = true;  // 只作诊断；**不再是拒绝理由**
      clang_Type_visitFields(
          clang_getCursorType(ar),
          +[](CXCursor f, CXClientData d) {
            auto* x = static_cast<AnonCtx*>(d);
            std::string nm = Str(clang_getCursorSpelling(f));
            if (SpellingIsAnonymous(nm)) return CXVisit_Continue;  // 再深一层先不管
            CXType ft = clang_getCursorType(f);
            Field fd;
            fd.name = nm;
            fd.type = Str(clang_getTypeSpelling(ft));
            fd.type_kind = TypeKind(ft);
            fd.offset = clang_Type_getOffsetOf(x->parent, nm.c_str());
            fd.offset_err = LayoutErrorName(fd.offset);
            fd.align = clang_Type_getAlignOf(ft);
            int bw = clang_getFieldDeclBitWidth(f);
            fd.bits = bw > 0 ? bw : 0;
            fd.is_const = clang_isConstQualifiedType(ft) != 0;
            fd.access = AccessName(f);  // 下钻出来的成员也要带可见性
            fd.decl = clang_getTypeDeclaration(ft);
            x->r->fields.push_back(std::move(fd));
            return CXVisit_Continue;
          },
          &actx);
    }
  }
  // 模板声明本身没有布局，但**必须**出现在清单里（它的 size 是负错误码，
  // 把负数当 0 会造出"sizeof=0 的类型"——语料 S24 钉的就是这件事）
  g_records.push_back(std::move(r));
  return CXChildVisit_Recurse;
}

}  // namespace


// ===================== 按**类型名**取形状（--type=NAME）=====================
//
// 为什么需要这个入口（2026-11-04 实测 `glm::vec3`）：游标遍历看不见两样东西——
//   * **别名**：`glm::vec3` 是 `typedef vec<3,float,defaultp> vec3`，它的游标
//     类型是 Typedef，`clang_Type_getSizeOf` 对 typedef **恒返回 0 且不带错误码**；
//   * **实例化**：`vec<3,float,defaultp>` 不是游标遍历里的声明（`using` 也不实例化）。
// 正确入口是"按名字找到声明 → 取 canonical 类型 → 用 **类型** 的 API 问布局"：
// `clang_Type_getSizeOf/getAlignOf`（canonical 上是对的）、`clang_Type_visitFields`、
// `clang_visitCXXBaseClasses`。
//
// 匿名聚合体要**下钻**：`glm::vec<3,float>` 的字段是三个匿名 union，真正的名字
// （x/r/s）在 union 里面。下钻之后 x、r、s 都落在同一个偏移上——这正是"同一块
// 字节的两套别名"，工具必须把它如实报出来（该选哪一套是**策略**，见 reconcile）。

static std::vector<std::string> g_want_types;

static void AddFieldsOfType(CXType t, long long parent_off, Record& r) {
  struct Ctx {
    long long off;
    Record* r;
  } ctx{parent_off, &r};
  clang_Type_visitFields(
      t,
      +[](CXCursor f, CXClientData d) {
        auto* x = static_cast<Ctx*>(d);
        std::string nm = Str(clang_getCursorSpelling(f));
        CXType ft = clang_getCursorType(f);
        long long own = clang_Cursor_getOffsetOfField(f);
        // 匿名聚合体：**透明**（它的成员就注入在外层），下钻而不是当成一个字段。
        // 不下钻的话 glm::vec3 会只剩三个叫 "union (anonymous …)" 的字段。
        if (SpellingIsAnonymous(nm) || clang_Cursor_isAnonymous(f) != 0) {
          AddFieldsOfType(ft, x->off + (own < 0 ? 0 : own), *x->r);
          return CXVisit_Continue;
        }
        Field fd;
        fd.name = nm;
        fd.type = Str(clang_getTypeSpelling(ft));
        fd.type_kind = TypeKind(ft);
        fd.offset = own < 0 ? own : x->off + own;
        fd.offset_err = LayoutErrorName(fd.offset);
        fd.align = clang_Type_getAlignOf(ft);
        fd.align_err = LayoutErrorName(fd.align);
        int bw = clang_getFieldDeclBitWidth(f);
        fd.bits = bw > 0 ? bw : 0;
        fd.is_const = clang_isConstQualifiedType(ft) != 0;
        fd.access = AccessName(f);
        fd.decl = clang_getTypeDeclaration(ft);
        if (clang_equalCursors(fd.decl, clang_getNullCursor()) == 0)
          fd.decl_kind = Str(clang_getCursorKindSpelling(clang_getCursorKind(fd.decl)));
        x->r->fields.push_back(std::move(fd));
        return CXVisit_Continue;
      },
      &ctx);
}

static void EmitByName(CXTranslationUnit tu, const std::string& want) {
  // 找声明：名字匹配，且是 typedef / struct / class / 别名模板
  struct Find {
    const std::string* want;
    CXCursor hit;
    bool ok;
  } find{&want, clang_getNullCursor(), false};
  CXClientData pfind = &find;
  clang_visitChildren(
      clang_getTranslationUnitCursor(tu),
      +[](CXCursor c, CXCursor, CXClientData d) {
        auto* f = static_cast<Find*>(d);
        CXCursorKind k = clang_getCursorKind(c);
        if (k != CXCursor_TypedefDecl && k != CXCursor_StructDecl &&
            k != CXCursor_ClassDecl && k != CXCursor_TypeAliasDecl)
          return CXChildVisit_Recurse;
        // **限定名匹配**：游标拼名只有 `vec3`，命名空间在语义父节点上。
        // 只按裸名匹配会让 `--type=glm::vec3` 永远找不到（实测第一版就栽在这）。
        const std::string bare = Str(clang_getCursorSpelling(c));
        const std::string ns = NamespaceOf(c);
        const std::string qual = ns.empty() ? bare : ns + "::" + bare;
        if (bare == *f->want || qual == *f->want) {
          f->hit = c;
          f->ok = true;
          return CXChildVisit_Break;  // 第一个够用（同一文件里不应有重名）
        }
        return CXChildVisit_Recurse;
      },
      pfind);
  if (!find.ok) {
    std::fprintf(stderr, "shape_dump: 找不到类型 `%s`（--type 只认声明，不认表达式）\n",
                 want.c_str());
    std::exit(3);
  }
  CXType decl_type = clang_getCursorType(find.hit);
  CXType canon = clang_getCanonicalType(decl_type);
  CXCursor canon_decl = clang_getTypeDeclaration(canon);

  Record r;
  r.name = Str(clang_getCursorSpelling(find.hit));  // 裸名；命名空间单独存
  r.ns = NamespaceOf(find.hit);
  r.location = LocationOf(find.hit);
  r.canonical = Str(clang_getTypeSpelling(canon));
  r.type_kind = TypeKind(canon);
  r.cursor_kind = KindSpelling(find.hit);
  r.is_alias = (clang_getCursorKind(find.hit) == CXCursor_TypedefDecl ||
                clang_getCursorKind(find.hit) == CXCursor_TypeAliasDecl);
  r.is_template = (clang_getCursorKind(find.hit) == CXCursor_ClassTemplate);
  r.cursor_type_invalid = (canon.kind == CXType_Invalid);
  r.size = clang_Type_getSizeOf(canon);
  r.align = clang_Type_getAlignOf(canon);

  struct BaseCtx {
    CXCursor parent;
    Record* r;
  } bctx{canon_decl, &r};
  clang_visitCXXBaseClasses(
      canon,
      +[](CXCursor b, CXClientData d) {
        auto* x = static_cast<BaseCtx*>(d);
        Base base;
        CXType bt = clang_getCursorType(b);
        base.name = Str(clang_getTypeSpelling(bt));
        base.type_kind = TypeKind(bt);
        base.offset = clang_equalCursors(x->parent, clang_getNullCursor())
                          ? -1
                          : clang_getOffsetOfBase(x->parent, b);
        base.offset_err = LayoutErrorName(base.offset);
        base.virtual_base = clang_isVirtualBase(b) != 0;
        x->r->bases.push_back(std::move(base));
        return CXVisit_Continue;
      },
      &bctx);
  AddFieldsOfType(canon, 0, r);
  g_records.push_back(std::move(r));
}

int main(int argc, char** argv) {
  std::vector<std::string> args;
  const char* file = nullptr;
  for (int i = 1; i < argc; i++) {
    std::string a = argv[i];
    if (a == "-I" && i + 1 < argc) {
      args.push_back(a);
      args.push_back(argv[++i]);
    } else if (a.rfind("-I", 0) == 0 || a.rfind("-std=", 0) == 0 ||
               a.rfind("-D", 0) == 0) {
      args.push_back(a);
    } else if (a.rfind("--type=", 0) == 0) {
      g_want_types.push_back(a.substr(7));
    } else if (a == "--type" && i + 1 < argc) {
      g_want_types.push_back(argv[++i]);
    } else {
      file = argv[i];
    }
  }
  if (file == nullptr) {
    std::fprintf(stderr,
                 "用法：shape_dump [-I dir]... [-std=...] [--type=NAME]... <文件.hpp>\n"
                 "  --type=NAME  按**类型名**取形状（解析 canonical、下钻匿名聚合体）；\n"
                 "               不带它则倒出**目标文件里**的所有声明。\n");
    return 2;
  }
  args.insert(args.begin(), "-x");
  args.insert(args.begin() + 1, "c++");
  if (std::find(args.begin(), args.end(), "-std=c++23") == args.end())
    args.insert(args.begin(), "-std=c++23");
  g_target_file = file;

  CXIndex ix = clang_createIndex(0, 0);
  std::vector<const char*> av;
  for (auto& a : args) av.push_back(a.c_str());
  CXTranslationUnit tu = clang_parseTranslationUnit(
      ix, file, av.data(), static_cast<int>(av.size()), nullptr, 0,
      CXTranslationUnit_None);
  if (tu == nullptr) {
    std::fprintf(stderr, "shape_dump: 解析失败（%s）\n", file);
    return 1;
  }
  if (g_want_types.empty()) {
    clang_visitChildren(clang_getTranslationUnitCursor(tu), Visit, nullptr);
  } else {
    // 类型模式**不看**文件过滤（`InTarget`）：宿主类型多半声明在别人的头里
    for (const auto& w : g_want_types) EmitByName(tu, w);
  }

  std::sort(g_records.begin(), g_records.end(), [](const Record& a, const Record& b) {
    return std::tie(a.ns, a.name, a.location) < std::tie(b.ns, b.name, b.location);
  });
  // 去重：匿名嵌套记录会随重声明出现多次（实测 `NamedUnion` 的那条有两份）。
  // 判据用 (ns, name, location)，**不用指针**——指针值每次运行都不同，输出就不可复现。
  g_records.erase(std::unique(g_records.begin(), g_records.end(),
                              [](const Record& a, const Record& b) {
                                return std::tie(a.ns, a.name, a.location) ==
                                       std::tie(b.ns, b.name, b.location);
                              }),
                  g_records.end());
  std::printf("{\n  \"file\": %s,\n  \"types\": [\n", Quote(file).c_str());
  for (size_t i = 0; i < g_records.size(); i++)
    std::printf("%s%s\n", Dump(g_records[i]).c_str(), i + 1 == g_records.size() ? "" : ",");
  std::printf("  ]\n}\n");
  return 0;
}
