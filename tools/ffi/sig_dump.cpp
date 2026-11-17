// tools/ffi/sig_dump.cpp — 用 libclang 把**函数签名与聚合体字段**倒成 JSON
// （`tools/ffi/apigen.py` 的唯一来源）。
//
// 与 `shape_dump.cpp` 的分工：那个倒"一个类型长什么样"（偏移/大小/位域/基类，
// 喂 reconcile 的三方对账）；这个倒"哪些函数/类型能进 FFI、它们的参数叫什么"，
// 喂两个生成物：
//   1. 类型表的注册代码（`Aggregate<T>().Field<&T::x>()...`）——字段名与顺序
//      从 AST 来，不再手抄；
//   2. Lua 注解 stub 的**参数名**（语义部分仍取运行时契约清单，见 apigen.py）。
//
// **为什么参数名只能从 AST 来**：C++ 的函数指针类型里没有参数名，`__PRETTY_FUNCTION__`
// 也只有类型。手写一份"名字表"就是用户抱怨的那种硬字符串，而且会漂移。
//
// 这个工具只倒**事实**，不做策略：哪些函数该暴露、Lua 侧叫什么、所有权档
// 一律由 apigen.py 的输入（运行时清单的注册点）决定。AST 里只认两条注解：
//   `/// @lua <name>`   —— 脚本侧名字与 C++ 名不同时用（默认同名）
//   `/// @ffi skip`     —— 这个类型/函数不进生成物（策略仍在宿主手里）
//
// 输出必须逐字节可复现：只倒目标文件里的声明，按名字排序，不写时间戳/指针。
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

std::string Esc(const std::string& s) {
  std::string o;
  for (char ch : s) {
    switch (ch) {
      case '"': o += "\\\""; break;
      case '\\': o += "\\\\"; break;
      case '\n': o += "\\n"; break;
      case '\r': o += "\\r"; break;
      case '\t': o += "\\t"; break;
      default:
        if (static_cast<unsigned char>(ch) < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof buf, "\\u%04x",
                        static_cast<unsigned>(ch) & 0xff);
          o += buf;
        } else {
          o += ch;
        }
    }
  }
  return o;
}

std::string g_target_file;

bool InTarget(CXCursor c) {
  if (g_target_file.empty()) return true;
  CXFile f;
  clang_getSpellingLocation(clang_getCursorLocation(c), &f, nullptr, nullptr,
                            nullptr);
  const std::string file = Str(clang_getFileName(f));
  return file == g_target_file;
}

/// `doc` 是原始注释文本（含 `///` 前缀与换行）。
/// **按行判注解**，不在整段里 `find`：语料里"钉住 `@lua` 映射"这种散文会让
/// 子串匹配读出垃圾（实测第一版把名字解析成了反引号）。
std::vector<std::string> CommentLines(const std::string& doc) {
  std::vector<std::string> out;
  std::size_t i = 0;
  while (i < doc.size()) {
    const std::size_t nl = doc.find('\n', i);
    std::string line =
        doc.substr(i, nl == std::string::npos ? std::string::npos : nl - i);
    // 去掉行首空白与注释标记（`///`、`//!`、`//`、`/*`、`*`）
    std::size_t b = 0;
    while (b < line.size() && (line[b] == ' ' || line[b] == '\t')) ++b;
    while (b < line.size() && (line[b] == '/' || line[b] == '*')) ++b;
    while (b < line.size() && (line[b] == ' ' || line[b] == '\t')) ++b;
    out.push_back(line.substr(b));
    if (nl == std::string::npos) break;
    i = nl + 1;
  }
  return out;
}

/// 行首的 `tag`（后面必须是空白或行尾），返回值（无值时为空串）。
std::string TagValue(const std::string& doc, const std::string& tag,
                     bool* found = nullptr) {
  if (found) *found = false;
  for (const std::string& line : CommentLines(doc)) {
    if (line.rfind(tag, 0) != 0) continue;
    if (line.size() > tag.size() && line[tag.size()] != ' ' &&
        line[tag.size()] != '\t') {
      continue;
    }
    if (found) *found = true;
    std::size_t i = tag.size();
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t')) ++i;
    std::size_t e = i;
    while (e < line.size() && line[e] != ' ' && line[e] != '\t') ++e;
    return line.substr(i, e - i);
  }
  return {};
}

bool HasTag(const std::string& doc, const std::string& tag) {
  bool found = false;
  TagValue(doc, tag, &found);
  return found;
}

/// `@lua name` 的值；没有就是空串（调用方按"同名"处理）。
std::string LuaNameTag(const std::string& doc) {
  return TagValue(doc, "@lua");
}

struct FieldOut {
  std::string name, type, kind, why;
};
struct TypeOut {
  std::string name, kind;  // kind = "struct" / "union" / "enum"
  std::vector<FieldOut> fields;
  bool skip = false;
  long long size = 0;      // 字节；enum 是底层类型的宽度
  std::string comment;
};
struct ParamOut {
  std::string name, type;
};
struct FunctionOut {
  std::string name, lua, result;
  std::vector<ParamOut> params;
  bool skip = false;
  std::string comment;
};

/// 字段类型的 FFI 分类。**标准库类型拼写不可靠**（`int64_t` 在不同平台是
/// `long` 或 `long long`），所以按 canonical 类型的 kind + 宽度 + 符号判，
/// 不按拼写匹配。
FieldOut ClassifyField(CXCursor c) {
  FieldOut f;
  f.name = Str(clang_getCursorSpelling(c));
  CXType t = clang_getCursorType(c);
  f.type = Str(clang_getTypeSpelling(t));
  if (f.name.empty()) {
    f.kind = "unsupported";
    f.why = "anonymous";
    return f;
  }
  if (clang_Cursor_isBitField(c)) {
    f.kind = "unsupported";
    f.why = "bitfield";
    return f;
  }
  const auto access = clang_getCXXAccessSpecifier(c);
  if (access == CX_CXXPrivate || access == CX_CXXProtected) {
    f.kind = "unsupported";
    f.why = "access";
    return f;
  }
  CXType canon = clang_getCanonicalType(t);
  switch (canon.kind) {
    case CXType_Bool: f.kind = "boolean"; return f;
    case CXType_Float: f.kind = "float"; return f;
    case CXType_Double: f.kind = "number"; return f;
    case CXType_Record:
      // 按值嵌套的聚合体：生成器负责拓扑排序（被依赖的类型先注册）。
      f.kind = "extern";
      return f;
    case CXType_Enum:
      // 枚举字段要求那个 Scalar 先注册；同样由拓扑排序保证。
      f.kind = "extern";
      return f;
    case CXType_Pointer: f.why = "pointer"; break;
    case CXType_LValueReference:
    case CXType_RValueReference: f.why = "reference"; break;
    case CXType_ConstantArray:
    case CXType_IncompleteArray: f.why = "array"; break;
    case CXType_Char_S:
    case CXType_Char_U:
    case CXType_SChar:
    case CXType_UChar:
    case CXType_Short:
    case CXType_UShort:
    case CXType_Int:
    case CXType_UInt:
    case CXType_Long:
    case CXType_ULong:
    case CXType_LongLong:
    case CXType_ULongLong:
    case CXType_Int128:
    case CXType_UInt128: {
      // `Field` 只认 64 位**有符号**整数（Lua 的 integer）。其余宽度/无符号
      // 必须显式拒绝，而不是悄悄截断。
      const bool wide = clang_Type_getSizeOf(canon) == 8;
      const bool sign = canon.kind == CXType_Long ||
                        canon.kind == CXType_LongLong ||
                        canon.kind == CXType_Int ||
                        canon.kind == CXType_Short ||
                        canon.kind == CXType_SChar ||
                        canon.kind == CXType_Char_S;
      if (wide && sign) {
        f.kind = "integer";
        return f;
      }
      f.why = "integer_width";
      break;
    }
    default: f.why = "type"; break;
  }
  f.kind = "unsupported";
  return f;
}

CXCursor g_tu_cursor;

CXChildVisitResult Visit(CXCursor c, CXCursor, CXClientData data) {
  auto* out = static_cast<std::pair<std::vector<TypeOut>*, std::vector<FunctionOut>*>*>(data);
  if (!InTarget(c)) return CXChildVisit_Recurse;
  const CXCursorKind kind = clang_getCursorKind(c);
  const std::string name = Str(clang_getCursorSpelling(c));

  if (kind == CXCursor_StructDecl || kind == CXCursor_ClassDecl ||
      kind == CXCursor_UnionDecl) {
    TypeOut t;
    t.name = name;
    t.kind = kind == CXCursor_UnionDecl ? "union" : "struct";
    t.comment = Str(clang_Cursor_getRawCommentText(c));
    t.skip = HasTag(t.comment, "@ffi skip");
    t.size = clang_Type_getSizeOf(clang_getCursorType(c));
    clang_visitChildren(
        c,
        [](CXCursor f, CXCursor, CXClientData d) {
          if (clang_getCursorKind(f) != CXCursor_FieldDecl)
            return CXChildVisit_Continue;
          auto* fields = static_cast<std::vector<FieldOut>*>(d);
          fields->push_back(ClassifyField(f));
          return CXChildVisit_Continue;
        },
        &t.fields);
    // 只倒**有名字且在本文件里有定义**的类型；前向声明（fields 为空但
    // cursor 是 declaration）会让生成器误以为"这个类型没有字段"。
    if (!name.empty() && clang_isCursorDefinition(c))
      out->first->push_back(std::move(t));
    return CXChildVisit_Continue;
  }
  if (kind == CXCursor_EnumDecl) {
    TypeOut t;
    t.name = name;
    t.kind = "enum";
    t.comment = Str(clang_Cursor_getRawCommentText(c));
    t.skip = HasTag(t.comment, "@ffi skip");
    t.size = clang_Type_getSizeOf(clang_getCanonicalType(clang_getCursorType(c)));
    if (!name.empty()) out->first->push_back(std::move(t));
    return CXChildVisit_Continue;
  }
  if (kind == CXCursor_FunctionDecl) {
    FunctionOut f;
    f.name = name;
    f.comment = Str(clang_Cursor_getRawCommentText(c));
    f.skip = HasTag(f.comment, "@ffi skip");
    f.lua = LuaNameTag(f.comment);
    if (f.lua.empty()) f.lua = name;
    f.result = Str(clang_getTypeSpelling(clang_getCursorResultType(c)));
    const int n = clang_Cursor_getNumArguments(c);
    for (int i = 0; i < n; i++) {
      CXCursor a = clang_Cursor_getArgument(c, i);
      ParamOut p;
      p.name = Str(clang_getCursorSpelling(a));
      p.type = Str(clang_getTypeSpelling(clang_getCursorType(a)));
      f.params.push_back(std::move(p));
    }
    if (!name.empty()) out->second->push_back(std::move(f));
    return CXChildVisit_Continue;
  }
  // 命名空间/类里还有声明：继续下钻（语料是平铺的，但真实头文件不一定）。
  return CXChildVisit_Recurse;
}

void Emit(const std::vector<TypeOut>& types,
          const std::vector<FunctionOut>& fns) {
  std::string j = "{\"functions\":[";
  for (std::size_t i = 0; i < fns.size(); i++) {
    const FunctionOut& f = fns[i];
    if (i) j += ',';
    j += "{\"name\":\"" + Esc(f.name) + "\",\"lua\":\"" + Esc(f.lua) +
         "\",\"returns\":\"" + Esc(f.result) + "\",\"skip\":";
    j += f.skip ? "true" : "false";
    j += ",\"comment\":\"" + Esc(f.comment) + "\",\"params\":[";
    for (std::size_t k = 0; k < f.params.size(); k++) {
      if (k) j += ',';
      j += "{\"name\":\"" + Esc(f.params[k].name) + "\",\"type\":\"" +
           Esc(f.params[k].type) + "\"}";
    }
    j += "]}";
  }
  j += "],\"types\":[";
  for (std::size_t i = 0; i < types.size(); i++) {
    const TypeOut& t = types[i];
    if (i) j += ',';
    j += "{\"name\":\"" + Esc(t.name) + "\",\"kind\":\"" + Esc(t.kind) +
         "\",\"skip\":";
    j += t.skip ? "true" : "false";
    j += ",\"size\":" + std::to_string(t.size);
    j += ",\"comment\":\"" + Esc(t.comment) + "\",\"fields\":[";
    for (std::size_t k = 0; k < t.fields.size(); k++) {
      if (k) j += ',';
      j += "{\"name\":\"" + Esc(t.fields[k].name) + "\",\"type\":\"" +
           Esc(t.fields[k].type) + "\",\"kind\":\"" +
           Esc(t.fields[k].kind) + "\",\"why\":\"" +
           Esc(t.fields[k].why) + "\"}";
    }
    j += "]}";
  }
  j += "]}";
  std::fputs(j.c_str(), stdout);
  std::fputc('\n', stdout);
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> args;
  const char* file = nullptr;
  for (int i = 1; i < argc; i++) {
    const std::string a = argv[i];
    if (a == "-I" && i + 1 < argc) {
      args.push_back(a);
      args.push_back(argv[++i]);
    } else if (a.rfind("-I", 0) == 0 || a.rfind("-std=", 0) == 0 ||
               a.rfind("-D", 0) == 0) {
      args.push_back(a);
    } else {
      file = argv[i];
    }
  }
  if (file == nullptr) {
    std::fprintf(stderr,
                 "用法：sig_dump [-I dir]... [-std=...] <文件.hpp>\n"
                 "  倒出目标文件里的函数签名与聚合体字段（JSON）。\n");
    return 2;
  }
  args.insert(args.begin(), "-x");
  args.insert(args.begin() + 1, "c++");
  if (std::find(args.begin(), args.end(), "-std=c++23") == args.end())
    args.insert(args.begin(), "-std=c++23");
  // 注释里带 `@lua` / `@ffi skip`；默认只解析 doc 注释就够，但 `// @lua` 这种
  // 普通注释也要认，所以显式打开全量注释解析。
  args.push_back("-fparse-all-comments");
  g_target_file = file;

  CXIndex ix = clang_createIndex(0, 0);
  std::vector<const char*> av;
  for (auto& a : args) av.push_back(a.c_str());
  CXTranslationUnit tu = clang_parseTranslationUnit(
      ix, file, av.data(), static_cast<int>(av.size()), nullptr, 0,
      CXTranslationUnit_None);
  if (tu == nullptr) {
    std::fprintf(stderr, "sig_dump: 解析失败（%s）\n", file);
    return 1;
  }
  std::vector<TypeOut> types;
  std::vector<FunctionOut> fns;
  std::pair<std::vector<TypeOut>*, std::vector<FunctionOut>*> sink{&types, &fns};
  g_tu_cursor = clang_getTranslationUnitCursor(tu);
  clang_visitChildren(g_tu_cursor, Visit, &sink);
  // 逐字节可复现：按名字排序（**字段顺序保留声明序**，它决定注册顺序）。
  std::sort(fns.begin(), fns.end(),
            [](const FunctionOut& a, const FunctionOut& b) {
              return a.name < b.name;
            });
  std::sort(types.begin(), types.end(), [](const TypeOut& a, const TypeOut& b) {
    return a.name < b.name;
  });
  Emit(types, fns);
  clang_disposeTranslationUnit(tu);
  clang_disposeIndex(ix);
  return 0;
}
