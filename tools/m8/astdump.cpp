// astdump — 官方测试的**可改写 AST**（M8 波 7 转换器的输入）。
//
// 为什么要有这个工具：M8 的方言转换器要按"这个整数是位置还是数据"改写源码，
// 而那是**语法**问题（`t[1]` 的 1 是键、`f(1)` 的 1 是数据、`for i=1,n` 的 n
// 看 i 之后被怎么用）。正则做不了，词法+文法能做得很准——本仓的解析器已经有了
// （M3a/M3b），且 `ast::Node` 每个节点都带 `Span{start,end}`（字节半开区间）。
// 有了 span，转换器就**不必重新出码**：只在原文上做定点替换，注释、格式、
// **行号**全部原样保留（行号一漂，测试里那些 `":14:"` 之类的期望值就全废了）。
//
// 输出：一行 JSON（`--pretty` 才缩进），形如
//   {"file":"@x.lua","undeclared":["T","_soft"],"ast":{...}}
// 节点通用字段：k=kind、s/e=span（字节，半开）。**其余字段名不许叫 s/e**
// （JSON 后写覆盖前写，span 会被静默吃掉——第一版就撞了 Block 的语句数组
// 与 Assign/Return/GenFor/If 的表达式数组，spanselftest.py 当场抓到）。
// 行/列**不**进 JSON：span 足够，Python 侧自己从字节偏移算行号（一次前缀和）。
//
// 解析参数：`default_strict = false`（与参考 CLI 一致——实测 `lua -e 'x=1'`
// 不报错，严格是 chunk 内 `global` 语句 opt-in 的）。`collect_undeclared = true`
// 顺带把"未声明就被读写的名字"吐出来：转换后要在**两侧同一份** harness 前缀里
// 声明它们，否则严格块会报 variable not declared（triage 的 PRELUDE 同理）。
//
// 用法：astdump [--pretty] 文件.lua   （或 `-` 读 stdin）
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <set>
#include <string>
#include <vector>

import lua.ast;
import lua.parse;

namespace A = lua::ast;

namespace {

std::string g_src;
bool g_pretty = false;

// --check-spans 用：dump 的遍历顺手把 (kind, span) 记下来，检查器再逐个自证。
// 复用同一趟遍历，是为了**不写第二份遍历**——两份遍历对"哪些节点算子节点"的
// 理解一旦分叉，检查器就会漏掉真正的遍历者会碰到的节点。
struct Rec {
  A::Kind k;
  std::uint32_t s, e;
};
std::vector<Rec> g_nodes;
bool g_collect = false;

void esc_json(std::string& out, std::string_view s) {
  out += '"';
  for (const char ch : s) {
    const auto u = static_cast<unsigned char>(ch);
    if (ch == '"')
      out += "\\\"";
    else if (ch == '\\')
      out += "\\\\";
    else if (ch == '\n')
      out += "\\n";
    else if (ch == '\t')
      out += "\\t";
    else if (ch == '\r')
      out += "\\r";
    else if (u < 0x20 || u == 0x7f) {
      char buf[8];
      std::snprintf(buf, sizeof buf, "\\u%04x", u);
      out += buf;
    } else {
      out += ch;  // UTF-8 原样（JSON 允许）
    }
  }
  out += '"';
}

struct Out {
  std::string s;
  int ind = 0;
  void nl() {
    if (!g_pretty) return;
    s += '\n';
    s.append(static_cast<std::size_t>(ind) * 2, ' ');
  }
};

void dump(Out& o, const A::Node* n);

void span(Out& o, const A::Node* n) {
  o.s += ",\"s\":" + std::to_string(n->span.start) + ",\"e\":" +
         std::to_string(n->span.end);
}

void str_field(Out& o, const char* key, std::string_view v) {
  o.s += ",\"";
  o.s += key;
  o.s += "\":";
  esc_json(o.s, v);
}

void vec_field(Out& o, const char* key, const A::Vec<A::Expr*>& v) {
  o.s += ",\"";
  o.s += key;
  o.s += "\":[";
  for (std::uint32_t i = 0; i < v.n; i++) {
    o.s += i ? "," : "";
    dump(o, v[i]);
  }
  o.s += "]";
}

void name_list(Out& o, const char* key, const A::Vec<std::string_view>& v) {
  o.s += ",\"";
  o.s += key;
  o.s += "\":[";
  for (std::uint32_t i = 0; i < v.n; i++) {
    if (i) o.s += ",";
    esc_json(o.s, v[i]);
  }
  o.s += "]";
}

void dump_funcbody(Out& o, const A::FuncBody* b) {
  o.s += "{\"p\":[";
  for (std::uint32_t i = 0; i < b->params.n; i++) {
    if (i) o.s += ",";
    esc_json(o.s, b->params[i]);
  }
  o.s += "]";
  o.s += ",\"va\":" + std::to_string(static_cast<int>(b->vararg));
  str_field(o, "vn", b->vararg_name);
  o.s += ",\"b\":";
  dump(o, b->body);
  o.s += "}";
}

void dump(Out& o, const A::Node* n) {
  if (n == nullptr) {
    o.s += "null";
    return;
  }
  if (g_collect) g_nodes.push_back({n->kind, n->span.start, n->span.end});
  using A::Kind;
  switch (n->kind) {
    // ---- 表达式 ----
    case Kind::Nil: o.s += "{\"k\":\"nil\""; span(o, n); o.s += "}"; break;
    case Kind::True: o.s += "{\"k\":\"true\""; span(o, n); o.s += "}"; break;
    case Kind::False: o.s += "{\"k\":\"false\""; span(o, n); o.s += "}"; break;
    case Kind::Vararg: o.s += "{\"k\":\"vararg\""; span(o, n); o.s += "}"; break;
    case Kind::Int: {
      const auto* e = static_cast<const A::IntE*>(n);
      o.s += "{\"k\":\"int\",\"v\":" + std::to_string(e->v);
      span(o, n);
      o.s += "}";
      break;
    }
    case Kind::Flt: {
      const auto* e = static_cast<const A::FltE*>(n);
      char buf[40];
      std::snprintf(buf, sizeof buf, "%.17g", e->v);
      o.s += std::string("{\"k\":\"flt\",\"v\":") + buf;
      span(o, n);
      o.s += "}";
      break;
    }
    case Kind::Str: {
      const auto* e = static_cast<const A::StrE*>(n);
      o.s += "{\"k\":\"str\"";
      str_field(o, "v", e->v);
      span(o, n);
      o.s += "}";
      break;
    }
    case Kind::Name: {
      const auto* e = static_cast<const A::NameE*>(n);
      o.s += "{\"k\":\"name\"";
      str_field(o, "v", e->name);
      span(o, n);
      o.s += "}";
      break;
    }
    case Kind::Paren: {
      const auto* e = static_cast<const A::ParenE*>(n);
      o.s += "{\"k\":\"paren\"";
      span(o, n);
      o.s += ",\"c\":";
      dump(o, e->e);
      o.s += "}";
      break;
    }
    case Kind::Un: {
      const auto* e = static_cast<const A::UnE*>(n);
      o.s += std::string("{\"k\":\"un\",\"op\":\"") + A::unop_name(e->op) + '"';
      span(o, n);
      o.s += ",\"c\":";
      dump(o, e->e);
      o.s += "}";
      break;
    }
    case Kind::Bin: {
      const auto* e = static_cast<const A::BinE*>(n);
      o.s += std::string("{\"k\":\"bin\",\"op\":\"") + A::binop_name(e->op) + '"';
      span(o, n);
      o.s += ",\"c\":[";
      dump(o, e->l);
      o.s += ",";
      dump(o, e->r);
      o.s += "]}";
      break;
    }
    case Kind::Index: {
      const auto* e = static_cast<const A::IndexE*>(n);
      o.s += "{\"k\":\"index\"";
      span(o, n);
      o.s += ",\"obj\":";
      dump(o, e->obj);
      o.s += ",\"key\":";
      dump(o, e->key);
      o.s += "}";
      break;
    }
    case Kind::Call: {
      const auto* e = static_cast<const A::CallE*>(n);
      o.s += "{\"k\":\"call\"";
      span(o, n);
      o.s += ",\"m\":";
      if (e->method.empty())
        o.s += "null";
      else
        esc_json(o.s, e->method);
      o.s += ",\"fn\":";
      dump(o, e->fn);
      vec_field(o, "a", e->args);
      o.s += "}";
      break;
    }
    case Kind::Table: {
      const auto* e = static_cast<const A::TableE*>(n);
      o.s += "{\"k\":\"table\"";
      span(o, n);
      vec_field(o, "l", e->list);
      o.s += ",\"r\":[";
      for (std::uint32_t i = 0; i < e->rec.n; i++) {
        if (i) o.s += ",";
        o.s += "[";
        dump(o, e->rec[i].key);
        o.s += ",";
        dump(o, e->rec[i].val);
        o.s += "]";
      }
      o.s += "]}";
      break;
    }
    case Kind::Func: {
      const auto* e = static_cast<const A::FuncE*>(n);
      o.s += "{\"k\":\"func\"";
      span(o, n);
      o.s += ",\"body\":";
      dump_funcbody(o, e->body);
      o.s += "}";
      break;
    }
    // ---- 语句 ----
    case Kind::Block: {
      const auto* b = static_cast<const A::BlockStmt*>(n);
      o.s += "{\"k\":\"block\"";
      span(o, n);
      o.s += ",\"stats\":[";
      for (std::uint32_t i = 0; i < b->stats.n; i++) {
        if (i) o.s += ",";
        dump(o, b->stats[i]);
      }
      o.s += "]}";
      break;
    }
    case Kind::ExprStmt: {
      const auto* st = static_cast<const A::ExprStmt*>(n);
      o.s += "{\"k\":\"exprstmt\"";
      span(o, n);
      o.s += ",\"c\":";
      dump(o, st->e);
      o.s += "}";
      break;
    }
    case Kind::Assign: {
      const auto* st = static_cast<const A::AssignStmt*>(n);
      o.s += "{\"k\":\"assign\"";
      span(o, n);
      vec_field(o, "t", st->targets);
      vec_field(o, "ex", st->exprs);
      o.s += "}";
      break;
    }
    case Kind::Local: {
      const auto* st = static_cast<const A::LocalStmt*>(n);
      o.s += "{\"k\":\"local\"";
      span(o, n);
      o.s += ",\"d\":[";
      for (std::uint32_t i = 0; i < st->decls.n; i++) {
        if (i) o.s += ",";
        o.s += "[";
        esc_json(o.s, st->decls[i].name);
        o.s += "," + std::to_string(static_cast<int>(st->decls[i].attr)) + "]";
      }
      o.s += "]";
      vec_field(o, "i", st->init);
      o.s += "}";
      break;
    }
    case Kind::Global: {
      const auto* st = static_cast<const A::GlobalStmt*>(n);
      o.s += "{\"k\":\"global\",\"col\":" + std::string(st->collective ? "true" : "false");
      span(o, n);
      o.s += ",\"d\":[";
      for (std::uint32_t i = 0; i < st->decls.n; i++) {
        if (i) o.s += ",";
        o.s += "[";
        esc_json(o.s, st->decls[i].name);
        o.s += "," + std::to_string(static_cast<int>(st->decls[i].attr)) + "]";
      }
      o.s += "]";
      vec_field(o, "i", st->init);
      o.s += "}";
      break;
    }
    case Kind::LocalFunc: {
      const auto* st = static_cast<const A::LocalFuncStmt*>(n);
      o.s += "{\"k\":\"localfunc\"";
      str_field(o, "v", st->name);
      span(o, n);
      o.s += ",\"f\":";
      dump(o, st->fn);
      o.s += "}";
      break;
    }
    case Kind::GlobalFunc: {
      const auto* st = static_cast<const A::GlobalFuncStmt*>(n);
      o.s += "{\"k\":\"globalfunc\"";
      str_field(o, "v", st->name);
      span(o, n);
      o.s += ",\"f\":";
      dump(o, st->fn);
      o.s += "}";
      break;
    }
    case Kind::FuncStat: {
      const auto* st = static_cast<const A::FuncStmt*>(n);
      o.s += std::string("{\"k\":\"funcstat\",\"ism\":") + (st->ismethod ? "true" : "false");
      span(o, n);
      name_list(o, "path", st->path);
      str_field(o, "m", st->method);
      o.s += ",\"f\":";
      dump(o, st->fn);
      o.s += "}";
      break;
    }
    case Kind::Do: {
      const auto* st = static_cast<const A::DoStmt*>(n);
      o.s += "{\"k\":\"do\"";
      span(o, n);
      o.s += ",\"b\":";
      dump(o, st->body);
      o.s += "}";
      break;
    }
    case Kind::While: {
      const auto* st = static_cast<const A::WhileStmt*>(n);
      o.s += "{\"k\":\"while\"";
      span(o, n);
      o.s += ",\"c\":";
      dump(o, st->cond);
      o.s += ",\"b\":";
      dump(o, st->body);
      o.s += "}";
      break;
    }
    case Kind::Repeat: {
      const auto* st = static_cast<const A::RepeatStmt*>(n);
      o.s += "{\"k\":\"repeat\"";
      span(o, n);
      o.s += ",\"b\":";
      dump(o, st->body);
      o.s += ",\"c\":";
      dump(o, st->cond);
      o.s += "}";
      break;
    }
    case Kind::If: {
      const auto* st = static_cast<const A::IfStmt*>(n);
      o.s += "{\"k\":\"if\"";
      span(o, n);
      o.s += ",\"cl\":[";
      for (std::uint32_t i = 0; i < st->clauses.n; i++) {
        if (i) o.s += ",";
        o.s += "[";
        dump(o, st->clauses[i].cond);
        o.s += ",";
        dump(o, st->clauses[i].body);
        o.s += "]";
      }
      o.s += "]";
      o.s += ",\"eb\":";
      dump(o, st->elsebody);
      o.s += "}";
      break;
    }
    case Kind::NumFor: {
      const auto* st = static_cast<const A::NumForStmt*>(n);
      o.s += "{\"k\":\"numfor\"";
      str_field(o, "v", st->name);
      span(o, n);
      o.s += ",\"from\":";
      dump(o, st->from);
      o.s += ",\"limit\":";
      dump(o, st->limit);
      o.s += ",\"step\":";
      dump(o, st->step);
      o.s += ",\"b\":";
      dump(o, st->body);
      o.s += "}";
      break;
    }
    case Kind::GenFor: {
      const auto* st = static_cast<const A::GenForStmt*>(n);
      o.s += "{\"k\":\"genfor\"";
      span(o, n);
      name_list(o, "names", st->names);
      vec_field(o, "ex", st->exprs);
      o.s += ",\"b\":";
      dump(o, st->body);
      o.s += "}";
      break;
    }
    case Kind::Return: {
      const auto* st = static_cast<const A::ReturnStmt*>(n);
      o.s += "{\"k\":\"return\"";
      span(o, n);
      vec_field(o, "ex", st->exprs);
      o.s += "}";
      break;
    }
    case Kind::Break: o.s += "{\"k\":\"break\""; span(o, n); o.s += "}"; break;
    case Kind::Goto: {
      const auto* st = static_cast<const A::GotoStmt*>(n);
      o.s += "{\"k\":\"goto\"";
      str_field(o, "v", st->name);
      span(o, n);
      o.s += "}";
      break;
    }
    case Kind::Label: {
      const auto* st = static_cast<const A::LabelStmt*>(n);
      o.s += "{\"k\":\"label\"";
      str_field(o, "v", st->name);
      span(o, n);
      o.s += "}";
      break;
    }
  }
}

const char* kind_name(A::Kind k) {
  using K = A::Kind;
  switch (k) {
    case K::Nil: return "nil"; case K::True: return "true"; case K::False: return "false";
    case K::Int: return "int"; case K::Flt: return "flt"; case K::Str: return "str";
    case K::Vararg: return "vararg"; case K::Name: return "name"; case K::Paren: return "paren";
    case K::Un: return "un"; case K::Bin: return "bin"; case K::Index: return "index";
    case K::Call: return "call"; case K::Table: return "table"; case K::Func: return "func";
    case K::Block: return "block"; case K::ExprStmt: return "exprstmt"; case K::Assign: return "assign";
    case K::Local: return "local"; case K::Global: return "global"; case K::LocalFunc: return "localfunc";
    case K::FuncStat: return "funcstat"; case K::GlobalFunc: return "globalfunc"; case K::Do: return "do";
    case K::While: return "while"; case K::Repeat: return "repeat"; case K::If: return "if";
    case K::NumFor: return "numfor"; case K::GenFor: return "genfor"; case K::Return: return "return";
    case K::Break: return "break"; case K::Goto: return "goto"; case K::Label: return "label";
  }
  return "?";
}

std::string read_file(const char* path) {
  if (!std::strcmp(path, "-")) {
    std::string out;
    char buf[8192];
    for (;;) {
      const std::size_t got = std::fread(buf, 1, sizeof buf, stdin);
      out.append(buf, got);
      if (got < sizeof buf) break;
    }
    return out;
  }
  std::ifstream f(path, std::ios::binary);
  if (!f) {
    std::fprintf(stderr, "astdump: 打不开 %s\n", path);
    std::exit(2);
  }
  return std::string((std::istreambuf_iterator<char>(f)),
                     std::istreambuf_iterator<char>());
}

// ---------- --check-spans：span 的自证（判据见 tools/m8/spanselftest.py） ----------
// 为什么在 C++ 里做而不是 Python 侧反复起进程：一个 1000 行的文件有上万个节点，
// 每个节点重解析一次是 O(节点数) 次解析，进程内做才跑得动（实测 34 个官方文件
// 全量 < 1 秒；起进程要几十分钟）。
namespace {

int g_problems = 0;
const char* g_path = "";

int line_of(const std::string& s, std::size_t off) {
  int ln = 1;
  for (std::size_t i = 0; i < off && i < s.size(); i++)
    if (s[i] == '\n') ln++;
  return ln;
}

void report(const Rec& r, const std::string& src, const char* what,
            std::string_view frag) {
  g_problems++;
  std::string q(frag.size() > 40 ? frag.substr(0, 40) : frag);
  for (auto& ch : q)
    if (ch == '\n') ch = ' ';
  std::printf("SPAN\t%s\t%s\t%d\t[%u,%u)\t%s\t%s\n", g_path, kind_name(r.k),
              line_of(src, r.s), r.s, r.e, what, q.c_str());
}

bool is_ws(char c) { return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\v' || c == '\f'; }

/// 片段能否在**某个上下文**里独立解析回同一种节点。
/// 为什么要一串上下文：`break` 得在循环里、`goto` 得有可见标号、语句片段与表达式
/// 片段需要的包裹不同。判据不变：**存在一个 span 恰好覆盖片段、且 kind 相容的节点**。
/// "恰好覆盖"是这条判据的全部力量——端点多一个字符或少一个字符都找不到这样的节点。
bool probe_ok(const std::string& frag, A::Kind want) {
  struct Wrapper {
    const char* pre;
    const char* post;
  };
  static constexpr Wrapper W[] = {
      {"", ""},
      {"return ", ""},
      {"while true do ", " end"},       // break
      {"do ", " ::x:: end"},            // goto
      {"local function _p_() ", " end"}  // 顶层 return/break 的兜底
  };
  // 候选上下文：静态的几个 + "片段里有 goto" 时现造的标号上下文。
  // **逐个试、任一成功即过**，不许用后者替换前者：`goto` 这三个字也会出现在
  // 字符串里（实测 `print("testing goto and global declarations")`），替换写法
  // 会把一条本来能过的片段换成 `::and::`（and 是关键字）这种解析不了的探针。
  std::vector<std::pair<std::string, std::string>> probes;
  for (const auto& w : W) probes.emplace_back(w.pre, w.post);
  if (frag.find("goto") != std::string::npos) {
    static const char* kKw[] = {"and", "break", "do", "else", "elseif", "end",
                                "false", "for", "function", "global", "if",
                                "in", "local", "nil", "not", "or", "repeat",
                                "return", "then", "true", "while", "const"};
    std::string labels;
    std::size_t i = 0;
    while ((i = frag.find("goto", i)) != std::string::npos) {
      std::size_t j = i + 4;
      while (j < frag.size() && (frag[j] == ' ' || frag[j] == '\t')) j++;
      const std::size_t s3 = j;
      while (j < frag.size() &&
             ((frag[j] >= 'a' && frag[j] <= 'z') ||
              (frag[j] >= 'A' && frag[j] <= 'Z') ||
              (frag[j] >= '0' && frag[j] <= '9') || frag[j] == '_'))
        j++;
      if (j == s3) {  // `goto` 后面不是标识符：多半在字符串/注释里
        i += 4;
        continue;
      }
      const std::string name = frag.substr(s3, j - s3);
      bool kw = false;
      for (const char* k : kKw)
        if (name == k) kw = true;
      if (!kw && labels.find("::" + name + "::") == std::string::npos)
        labels += " ::" + name + "::";
      i = j;
    }
    if (!labels.empty()) probes.emplace_back("do ", labels + " end");
  }
  for (const auto& pr : probes) {
    std::string probe(pr.first);
    probe += frag;
    probe += pr.second;
    A::Arena a2;
    lua::parse::Parser::Options o2;
    o2.default_strict = false;
    o2.collect_undeclared = true;  // 片段里的自由变量不许报错
    lua::parse::Parser p2(probe, "=spanprobe", a2, o2);
    auto c2 = p2.parse_chunk();
    if (!c2) continue;
    std::vector<Rec> saved;
    saved.swap(g_nodes);
    Out tmp;
    dump(tmp, (**c2).body);
    const std::uint32_t s2 = static_cast<std::uint32_t>(pr.first.size());
    const std::uint32_t e2 = s2 + static_cast<std::uint32_t>(frag.size());
    bool found = false;
    for (const Rec& r2 : g_nodes) {
      if (r2.s != s2 || r2.e != e2) continue;
      // StrE 的源码文本可以是 name：`A.b` 的键存成字符串 "b"（与 A["b"] 同义），
      // 但那个 token 在源码里是 NAME。
      const bool compat = r2.k == want ||
                          (want == A::Kind::Str && r2.k == A::Kind::Name);
      if (compat) {
        found = true;
        break;
      }
    }
    g_nodes.swap(saved);
    if (found) return true;
  }
  return false;
}

/// 每个节点两条判据（详见 tools/m8/spanselftest.py 的 docstring）：
///   1. span 非空、首尾不贴空白；
///   2. 片段能在某个上下文里重解析回同一种节点，且 span 恰好覆盖片段。
/// 第 2 条是"端点差一个字符"的探测器：`f(1` 会解析失败或解析成别的形状。
void check_spans(const std::string& src) {
  // 先把外层遍历的结果挪开：probe_ok 要拿 g_nodes 当探针的暂存
  std::vector<Rec> nodes;
  nodes.swap(g_nodes);
  for (const Rec& r : nodes) {
    const std::string frag = src.substr(r.s, r.e - r.s);
    if (r.k == A::Kind::Block) continue;  // 块不是可独立解析的语法单元
    if (frag.empty()) {
      report(r, src, "空 span", frag);
      continue;
    }
    if (is_ws(frag.front()) || is_ws(frag.back())) {
      report(r, src, "span 贴空白", frag);
      continue;
    }
    if (!probe_ok(frag, r.k)) report(r, src, "找不到覆盖片段的同形节点", frag);
  }
  g_nodes.swap(nodes);
}

}  // namespace

}  // namespace

int main(int argc, char** argv) {
  const char* path = nullptr;
  bool check = false;
  for (int i = 1; i < argc; i++) {
    if (!std::strcmp(argv[i], "--pretty"))
      g_pretty = true;
    else if (!std::strcmp(argv[i], "--check-spans"))
      check = true;
    else
      path = argv[i];
  }
  if (path == nullptr) {
    std::fprintf(stderr, "用法: astdump [--pretty|--check-spans] 文件.lua | -\n");
    return 2;
  }
  g_path = path;
  g_collect = check;  // 遍历时顺手记节点，供 check_spans 自证
  g_src = read_file(path);
  // **刻意不调 parse::loadfile_semantics**（shebang/BOM 跳过）：那会往串首加一个
  // '\n'，于是所有 span 相对**文件字节**偏移一格，而转换器是拿 span 去改文件的
  // ——静默错位一格，比报错糟十倍。官方 34 个文件里只有 all.lua 带 shebang，
  // 而它是总控 harness（triage 也不把它当单文件跑），直接排除即可。
  A::Arena arena;
  lua::parse::Parser::Options opts;
  opts.default_strict = false;  // 与参考 CLI 一致（实测 lua -e 'x=1' 不报错）
  opts.collect_undeclared = true;
  lua::parse::Parser p(g_src, std::string("@") + path, arena, opts);
  auto chunk = p.parse_chunk();
  Out o;
  o.s += "{\"file\":";
  esc_json(o.s, path);
  o.s += ",\"undeclared\":[";
  bool first = true;
  for (const auto& n : p.undeclared()) {
    o.s += first ? "" : ",";
    first = false;
    esc_json(o.s, n);
  }
  o.s += "]";
  if (!chunk) {
    o.s += ",\"error\":";
    esc_json(o.s, chunk.error().message);
    o.s += "}";
    std::fputs(o.s.c_str(), stdout);
    std::fputc('\n', stdout);
    return 1;
  }
  const A::Chunk& c = **chunk;
  o.s += ",\"vararg\":" + std::string(c.is_vararg ? "true" : "false");
  o.s += ",\"ast\":";
  dump(o, c.body);  // Chunk 本身不是 Node（没有 span），主 chunk 的体是 BlockStmt
  o.s += "}";
  if (check) {
    check_spans(g_src);
    std::printf("NODES\t%zu\tPROBLEMS\t%d\n", g_nodes.size(), g_problems);
    return g_problems == 0 ? 0 : 1;
  }
  std::fputs(o.s.c_str(), stdout);
  std::fputc('\n', stdout);
  return 0;
}
