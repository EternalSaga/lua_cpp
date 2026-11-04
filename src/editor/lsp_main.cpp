// luapp-lsp —— 本方言的语言服务器。
//
// 直接复用编译器的词法器与解析器（不是另写一份 Lua 文法）：诊断、符号、
// 跳转、补全看到的语义与 `luacpp` 编译时看到的**同一套**，包括 0-based 行号
// 与严格模式的 `global` 声明规则。
//
// 传输：LSP 的 Content-Length framing（见 protocol.hpp）；JSON 用 vcpkg 的
// nlohmann-json。位置换算统一走 UTF-16（LSP 的 character 就是 UTF-16 code
// unit，而词法器给的是字节偏移）。
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "json.hpp"
#include "protocol.hpp"

import lua.core;
import lua.err;
import lua.obj;
import lua.gc;
import lua.state;
import lua.vm;
import lua.load;
import lua.libs;
import lua.parse;
import lua.ast;
import lua.lex;

namespace A = lua::ast;
using editor::Json;

namespace {

// ---------------------------------------------------------------------------
// 全局服务：一台只用来"问标准库装了哪些名字"的 VM。
//
// 严格模式的免声明名单必须是**推导**的（ADR-0011）：这里走
// `VM::collect_global_names`，与 CLI 的 `g_globals` 同一条路。顺手把库表的
// 字段也枚举出来，补全的 `string.` / `math.` 列表就不会过期。
// ---------------------------------------------------------------------------
struct Services {
  lua::gc::RootTable roots;
  lua::gc::Collector collector{roots};
  lua::state::VM vm{collector};
  std::set<std::string> globals;
  std::map<std::string, std::vector<std::string>> fields;
  std::map<std::string, std::string> docs;

  Services() {
    lua::load::open(vm);
    lua::libs::open(vm, lua::libs::Lib::All);
    vm.collect_global_names(globals);
    globals.insert("arg");  // CLI 的 arg 表不在库里，但脚本里免声明
    build_docs();
    for (const std::string& g : globals) scan_global(g);
  }

  void scan_global(const std::string& name) {
    lua::Value k;
    vm.set_str(&k, name);
    const lua::Value* v = vm.gc_.t_get(vm.globals, k);
    if (v == nullptr || lua::tt::novariant(v->tt) != lua::tt::TTABLE) return;
    auto* t = lua::obj::gco2t(lua::gc_value(v));
    lua::Value cur{};  // nil = 从头开始
    lua::Value nk, nv;
    auto& out = fields[name];
    while (vm.gc_.t_next(t, cur, nk, nv)) {
      if (lua::is_string(&nk)) out.push_back(std::string(vm.string_view_of(nk)));
      cur = nk;
    }
    std::sort(out.begin(), out.end());
  }

  void build_docs() {
    docs = {
        {"print", "print(...)"},
        {"type", "type(v) -> string"},
        {"tostring", "tostring(v) -> string"},
        {"tonumber", "tonumber(v[, base]) -> number|nil"},
        {"pairs", "pairs(t) -> iter, t, nil"},
        {"ipairs", "ipairs(t) -> iter, t, 0"},
        {"next", "next(t[, k]) -> k, v"},
        {"select", "select(index, ...)"},
        {"assert", "assert(v[, message])"},
        {"error", "error(message[, level])"},
        {"pcall", "pcall(f, ...) -> ok, ..."},
        {"xpcall", "xpcall(f, handler, ...) -> ok, ..."},
        {"rawget", "rawget(t, k)"},
        {"rawset", "rawset(t, k, v)"},
        {"rawequal", "rawequal(a, b) -> boolean"},
        {"rawlen", "rawlen(v) -> integer"},
        {"setmetatable", "setmetatable(t, mt) -> t"},
        {"getmetatable", "getmetatable(v) -> table|nil"},
        {"require", "require(name) -> module"},
        {"load", "load(chunk[, name[, mode[, env]]]) -> function|nil, err"},
        {"loadfile", "loadfile([path[, mode[, env]]])"},
        {"dofile", "dofile([path])"},
        {"collectgarbage", "collectgarbage([opt[, arg]])"},
        {"_G", "_G  (global table)"},
        {"_VERSION", "_VERSION  (dialect version string)"},
        {"string", "string  (byte-oriented string library; positions are 0-based)"},
        {"table", "table  (positions are 0-based)"},
        {"math", "math"},
        {"io", "io"},
        {"os", "os"},
        {"coroutine", "coroutine"},
        {"debug", "debug"},
        {"utf8", "utf8"},
        {"arg", "arg  (CLI argument table, 0-based)"},
    };
  }

  std::string doc_for(const std::string& name) const {
    auto it = docs.find(name);
    return it == docs.end() ? std::string() : it->second;
  }
};

Services* g_svc = nullptr;

// ---------------------------------------------------------------------------
// 文档模型
// ---------------------------------------------------------------------------
struct Token {
  int kind = 0;
  std::string text;
  std::size_t start = 0, end = 0;
  std::int64_t line = 0;
};

enum class SymKind { Local, Param, Global, Func, Field, Label };

struct Sym {
  std::string name;
  std::string detail;
  SymKind kind = SymKind::Local;
  std::size_t decl_start = 0, decl_end = 0;
  std::size_t vis_start = 0, vis_end = 0;
  bool builtin = false;
};

struct NameUse {
  std::string name;
  std::size_t start = 0, end = 0;
};

struct FieldUse {
  std::string base;
  std::string name;
  std::size_t start = 0, end = 0;
};

struct Outline {
  std::string name, detail;
  int kind = 13;  // LSP SymbolKind.Variable
  std::size_t start = 0, end = 0;
  std::size_t sel_start = 0, sel_end = 0;
};

struct Document {
  std::string uri;
  std::string path;
  std::string text;
  std::int64_t version = 0;
  editor::LineIndex idx{std::string_view{}};
  std::vector<Token> tokens;
  std::deque<Sym> syms;
  std::vector<NameUse> name_uses;
  std::vector<FieldUse> field_uses;
  std::vector<Outline> outline;
  bool has_collective_global = false;
  bool has_ast = false;

  Document(std::string u, std::string p, std::string t, std::int64_t ver)
      : uri(std::move(u)), path(std::move(p)), text(std::move(t)),
        version(ver), idx(text) {
    rebuild();
  }

  void update(std::string t, std::int64_t ver) {
    text = std::move(t);
    version = ver;
    idx = editor::LineIndex(text);
    rebuild();
  }

  // ---- 词法 ----
  void lex() {
    tokens.clear();
    lua::lex::Lexer lx(text, "@" + path);
    for (;;) {
      auto t = lx.next_token();
      if (!t) break;
      if (t->kind == lua::lex::TK_EOS) break;
      Token tok;
      tok.kind = t->kind;
      tok.text = t->text;
      tok.start = t->offset;
      tok.end = t->end;
      tok.line = t->line;
      tokens.push_back(std::move(tok));
    }
  }

  const Token* token_at(std::size_t off) const {
    // **start 优先**：LSP 的 position 是"字符之间"的位置，`off` 落在
    // 上一个 token 的 end 与下一个 token 的 start 上是同一个数。先看
    // start==off 的 token，否则 `print(x)` 里 hover `x` 会命中 '('
    // （'(' 的 end == x 的 start），表现为"变量上没反应、往右一格才有"。
    for (const auto& t : tokens)
      if (t.start == off && t.kind == lua::lex::TK_NAME) return &t;
    for (const auto& t : tokens)
      if (t.start < off && off < t.end) return &t;
    for (const auto& t : tokens)
      if (t.end == off && t.kind == lua::lex::TK_NAME) return &t;
    for (const auto& t : tokens)
      if (t.start == off) return &t;
    for (const auto& t : tokens)
      if (t.end == off) return &t;
    return nullptr;
  }

  const Token* token_containing(std::size_t off) const {
    for (const auto& t : tokens)
      if (t.start <= off && off < t.end) return &t;
    return nullptr;
  }

  // ---- 声明查找：在 [lo,hi) 里按名字找 token ----
  const Token* find_token(std::size_t lo, std::size_t hi, std::string_view name,
                          bool from_end = false) const {
    const Token* found = nullptr;
    for (const auto& t : tokens) {
      if (t.start < lo || t.end > hi) continue;
      if (t.kind != lua::lex::TK_NAME || t.text != name) continue;
      found = &t;
      if (!from_end) break;
    }
    return found;
  }

  const Token* next_name_token(std::size_t lo, std::size_t hi,
                               std::size_t& cursor) const {
    for (const auto& t : tokens) {
      if (t.start < lo || t.end > hi) continue;
      if (t.start < cursor) continue;
      if (t.kind != lua::lex::TK_NAME) continue;
      cursor = t.end;
      return &t;
    }
    return nullptr;
  }

  bool is_declaration_span(std::size_t start, std::size_t end) const {
    for (const auto& s : syms)
      if (!s.builtin && s.decl_start == start && s.decl_end == end) return true;
    return false;
  }

  Sym* declaration_at(std::size_t start, std::size_t end) const {
    for (const auto& s : syms)
      if (!s.builtin && s.decl_start == start && s.decl_end == end)
        return const_cast<Sym*>(&s);
    return nullptr;
  }

  std::size_t after_first_token(std::size_t lo) const {
    for (const auto& t : tokens)
      if (t.start >= lo) return t.end;
    return lo;
  }

  std::string line_text(std::int64_t line) const {
    const std::size_t a = idx.line_start(line);
    std::size_t b = idx.line_start(line + 1);
    if (b > a && b > 0 && text[b - 1] == '\n') --b;
    if (b > a && b > 0 && text[b - 1] == '\r') --b;
    return text.substr(a, b - a);
  }

  // ---- 符号 ----
  Sym& add_sym(std::string name, SymKind kind, std::size_t ds, std::size_t de,
               std::size_t vs, std::size_t ve, std::string detail,
               bool builtin = false) {
    Sym s;
    s.name = std::move(name);
    s.kind = kind;
    s.decl_start = ds;
    s.decl_end = de;
    s.vis_start = vs;
    s.vis_end = ve;
    s.detail = std::move(detail);
    s.builtin = builtin;
    syms.push_back(std::move(s));
    return syms.back();
  }

  Sym* resolve(std::string_view name, std::size_t off) const {
    Sym* best = nullptr;
    for (const auto& s : syms) {
      if (s.name != name) continue;
      if (off < s.vis_start || off >= s.vis_end) continue;
      if (best == nullptr) {
        best = const_cast<Sym*>(&s);
        continue;
      }
      // 更晚声明的、可见区间更窄的赢（内层作用域/同名重声明）。
      if (s.vis_start > best->vis_start ||
          (s.vis_start == best->vis_start &&
           (s.vis_end - s.vis_start) < (best->vis_end - best->vis_start))) {
        best = const_cast<Sym*>(&s);
      }
    }
    return best;
  }

  void add_outline(std::string name, std::string detail, int kind,
                   std::size_t start, std::size_t end, std::size_t sel_start,
                   std::size_t sel_end) {
    outline.push_back(Outline{std::move(name), std::move(detail), kind, start,
                              end, sel_start, sel_end});
  }

  struct Walker;

  // ---- 解析 + 建索引 ----
  void rebuild() {
    lex();
    syms.clear();
    name_uses.clear();
    field_uses.clear();
    outline.clear();
    has_collective_global = false;
    has_ast = false;

    // 内置全局（推导自实际装配的库）。
    const std::size_t n = text.size();
    for (const auto& g : g_svc->globals) {
      const std::string detail = g_svc->doc_for(g).empty()
                                     ? g
                                     : g_svc->doc_for(g);
      add_sym(g, SymKind::Global, 0, 0, 0, n, detail, /*builtin=*/true);
    }

    A::Arena arena;
    lua::parse::Parser::Options opts;
    opts.default_strict = false;
    opts.collect_undeclared = true;
    opts.predeclared_globals = &g_svc->globals;
    lua::parse::Parser p(text, "@" + path, arena, opts);
    auto chunk = p.parse_chunk();
    if (chunk) {
      has_ast = true;
      Walker w{*this, **chunk};
      w.run();
    }

    build_refs();
  }

  struct Walker {
    Document& d;
    A::Chunk& chunk;

    void run() {
      if (chunk.body != nullptr) walk_block(chunk.body, chunk.body->span.end);
    }

    void walk_block(A::BlockStmt* b, std::size_t block_end) {
      if (b == nullptr) return;
      const std::size_t end = block_end == 0 ? b->span.end : block_end;
      for (std::uint32_t i = 0; i < b->stats.n; ++i)
        walk_stmt(b->stats[i], end);
    }

    std::string type_of(A::Expr* e) const {
      if (e == nullptr) return "any";
      switch (e->kind) {
        case A::Kind::Nil: return "nil";
        case A::Kind::True:
        case A::Kind::False: return "boolean";
        case A::Kind::Int:
        case A::Kind::Flt: return "number";
        case A::Kind::Str: return "string";
        case A::Kind::Table: return "table";
        case A::Kind::Func: return "function";
        default: return "any";
      }
    }

    void add_decl(const Token* t, SymKind kind, std::size_t vs, std::size_t ve,
                  std::string detail, int outline_kind = -1) {
      if (t == nullptr) return;
      d.add_sym(t->text, kind, t->start, t->end, vs, ve, std::move(detail));
      if (outline_kind >= 0)
        d.add_outline(t->text, kind == SymKind::Func ? detail : std::string(),
                      outline_kind, t->start, t->end, t->start, t->end);
    }

    void walk_func(A::FuncE* fn, std::size_t func_start, std::size_t func_end,
                   const std::string& display, std::size_t name_start = 0,
                   std::size_t name_end = 0) {
      if (fn == nullptr || fn->body == nullptr) return;
      A::FuncBody* b = fn->body;
      const std::size_t body_start =
          b->body != nullptr ? b->body->span.start : func_start;
      // 参数：从后往前找，避免同名前缀误配。
      std::size_t cursor = body_start;
      for (std::uint32_t i = b->params.n; i > 0; --i) {
        const std::string_view name = b->params[i - 1];
        const Token* t = d.find_token(func_start, cursor, name, true);
        if (t != nullptr) {
          add_decl(t, SymKind::Param, body_start, func_end,
                   "parameter " + std::string(name) + ": any");
          cursor = t->start;
        }
      }
      if (!b->vararg_name.empty()) {
        const Token* t = d.find_token(func_start, body_start, b->vararg_name, true);
        if (t != nullptr)
          add_decl(t, SymKind::Param, body_start, func_end,
                   "vararg " + std::string(b->vararg_name) + ": any");
      }
      if (!display.empty())
        d.add_outline(display, "function", 12, func_start, func_end,
                      name_start != 0 ? name_start : func_start,
                      name_end != 0 ? name_end : func_end);
      walk_block(b->body, func_end);
    }

    void walk_stmt(A::Stmt* s, std::size_t block_end) {
      if (s == nullptr) return;
      using K = A::Kind;
      switch (s->kind) {
        case K::Local: {
          auto* st = static_cast<A::LocalStmt*>(s);
          const std::size_t init_start =
              st->init.n > 0 ? st->init[0]->span.start : st->span.end;
          std::size_t cursor = d.after_first_token(st->span.start);
          for (std::uint32_t i = 0; i < st->decls.n; ++i) {
            const Token* t =
                d.next_name_token(st->span.start, init_start, cursor);
            if (t == nullptr) continue;
            std::string detail = "local " + std::string(st->decls[i].name);
            if (st->decls[i].attr == A::Attr::Const) detail += " <const>";
            else if (st->decls[i].attr == A::Attr::Close) detail += " <close>";
            detail += ": " + (i < st->init.n ? type_of(st->init[i]) : "any");
            add_decl(t, SymKind::Local, st->span.end, block_end, detail, 13);
          }
          for (std::uint32_t i = 0; i < st->init.n; ++i) walk_expr(st->init[i]);
          break;
        }
        case K::Global: {
          auto* st = static_cast<A::GlobalStmt*>(s);
          if (st->collective) d.has_collective_global = true;
          const std::size_t init_start =
              st->init.n > 0 ? st->init[0]->span.start : st->span.end;
          std::size_t cursor = d.after_first_token(st->span.start);
          for (std::uint32_t i = 0; i < st->decls.n; ++i) {
            const Token* t =
                d.next_name_token(st->span.start, init_start, cursor);
            if (t == nullptr) continue;
            std::string detail = "global " + std::string(st->decls[i].name);
            if (st->decls[i].attr == A::Attr::Const) detail += " <const>";
            else if (st->decls[i].attr == A::Attr::Close) detail += " <close>";
            detail += ": " + (i < st->init.n ? type_of(st->init[i]) : "any");
            add_decl(t, SymKind::Global, 0, d.text.size(), detail, 13);
          }
          for (std::uint32_t i = 0; i < st->init.n; ++i) walk_expr(st->init[i]);
          break;
        }
        case K::LocalFunc: {
          auto* st = static_cast<A::LocalFuncStmt*>(s);
          const std::size_t header_end =
              st->fn != nullptr && st->fn->body != nullptr &&
                      st->fn->body->body != nullptr
                  ? st->fn->body->body->span.start
                  : st->span.end;
          const Token* t =
              d.find_token(st->span.start, header_end, st->name);
          if (t != nullptr)
            add_decl(t, SymKind::Func, t->start, block_end,
                     "local function " + std::string(st->name), -1);
          if (st->fn != nullptr)
            walk_func(st->fn, st->fn->span.start, st->fn->span.end,
                      std::string(st->name),
                      t != nullptr ? t->start : 0, t != nullptr ? t->end : 0);
          break;
        }
        case K::GlobalFunc: {
          auto* st = static_cast<A::GlobalFuncStmt*>(s);
          const std::size_t header_end =
              st->fn != nullptr && st->fn->body != nullptr &&
                      st->fn->body->body != nullptr
                  ? st->fn->body->body->span.start
                  : st->span.end;
          const Token* t =
              d.find_token(st->span.start, header_end, st->name);
          if (t != nullptr)
            add_decl(t, SymKind::Global, 0, d.text.size(),
                     "global function " + std::string(st->name), -1);
          if (st->fn != nullptr)
            walk_func(st->fn, st->fn->span.start, st->fn->span.end,
                      std::string(st->name),
                      t != nullptr ? t->start : 0, t != nullptr ? t->end : 0);
          break;
        }
        case K::FuncStat: {
          auto* st = static_cast<A::FuncStmt*>(s);
          const std::size_t hi =
              st->fn != nullptr && st->fn->body != nullptr &&
                      st->fn->body->body != nullptr
                  ? st->fn->body->body->span.start
                  : st->span.end;
          std::size_t cursor = d.after_first_token(st->span.start);
          std::string path;
          for (std::uint32_t i = 0; i < st->path.n; ++i) {
            const Token* t = d.next_name_token(st->span.start, hi, cursor);
            if (t == nullptr) continue;
            if (i == 0) {
              add_decl(t, SymKind::Global, 0, d.text.size(),
                       "function " + std::string(st->path[i]), -1);
              path = t->text;
            } else {
              path += "." + t->text;
              add_decl(t, SymKind::Field, 0, d.text.size(),
                       "field " + path, -1);
            }
          }
          if (st->ismethod && !st->method.empty()) {
            const Token* t = d.find_token(st->span.start, hi, st->method, true);
            if (t != nullptr)
              add_decl(t, SymKind::Field, 0, d.text.size(),
                       "method " + path + ":" + std::string(st->method), -1);
          }
          if (st->fn != nullptr)
            walk_func(st->fn, st->fn->span.start, st->fn->span.end, path);
          break;
        }
        case K::Do: {
          auto* st = static_cast<A::DoStmt*>(s);
          if (st->body != nullptr)
            walk_block(st->body, st->body->span.end);
          break;
        }
        case K::While: {
          auto* st = static_cast<A::WhileStmt*>(s);
          walk_expr(st->cond);
          if (st->body != nullptr) walk_block(st->body, st->body->span.end);
          break;
        }
        case K::Repeat: {
          auto* st = static_cast<A::RepeatStmt*>(s);
          if (st->body != nullptr) walk_block(st->body, st->body->span.end);
          walk_expr(st->cond);
          break;
        }
        case K::If: {
          auto* st = static_cast<A::IfStmt*>(s);
          for (std::uint32_t i = 0; i < st->clauses.n; ++i) {
            walk_expr(st->clauses[i].cond);
            if (st->clauses[i].body != nullptr)
              walk_block(st->clauses[i].body,
                         st->clauses[i].body->span.end);
          }
          if (st->elsebody != nullptr)
            walk_block(st->elsebody, st->elsebody->span.end);
          break;
        }
        case K::NumFor: {
          auto* st = static_cast<A::NumForStmt*>(s);
          const std::size_t body_start =
              st->body != nullptr ? st->body->span.start : st->span.end;
          const Token* t = d.find_token(st->span.start, body_start, st->name);
          if (t != nullptr && st->body != nullptr)
            add_decl(t, SymKind::Local, st->body->span.start,
                     st->body->span.end, "for " + std::string(st->name));
          walk_expr(st->from);
          walk_expr(st->limit);
          walk_expr(st->step);
          if (st->body != nullptr) walk_block(st->body, st->body->span.end);
          break;
        }
        case K::GenFor: {
          auto* st = static_cast<A::GenForStmt*>(s);
          const std::size_t body_start =
              st->body != nullptr ? st->body->span.start : st->span.end;
          const std::size_t expr_start =
              st->exprs.n > 0 ? st->exprs[0]->span.start : body_start;
          std::size_t cursor = d.after_first_token(st->span.start);
          for (std::uint32_t i = 0; i < st->names.n; ++i) {
            const Token* t =
                d.next_name_token(st->span.start, expr_start, cursor);
            if (t != nullptr && st->body != nullptr)
              add_decl(t, SymKind::Local, st->body->span.start,
                       st->body->span.end, "for " + std::string(st->names[i]));
          }
          for (std::uint32_t i = 0; i < st->exprs.n; ++i) walk_expr(st->exprs[i]);
          if (st->body != nullptr) walk_block(st->body, st->body->span.end);
          break;
        }
        case K::Return: {
          auto* st = static_cast<A::ReturnStmt*>(s);
          for (std::uint32_t i = 0; i < st->exprs.n; ++i) walk_expr(st->exprs[i]);
          break;
        }
        case K::Assign: {
          auto* st = static_cast<A::AssignStmt*>(s);
          for (std::uint32_t i = 0; i < st->targets.n; ++i)
            walk_expr(st->targets[i]);
          for (std::uint32_t i = 0; i < st->exprs.n; ++i) walk_expr(st->exprs[i]);
          break;
        }
        case K::ExprStmt: {
          auto* st = static_cast<A::ExprStmt*>(s);
          walk_expr(st->e);
          break;
        }
        case K::Goto: {
          auto* st = static_cast<A::GotoStmt*>(s);
          if (const Token* t = d.find_token(st->span.start, st->span.end, st->name))
            d.name_uses.push_back({std::string(st->name), t->start, t->end});
          break;
        }
        case K::Label: {
          auto* st = static_cast<A::LabelStmt*>(s);
          if (const Token* t = d.find_token(st->span.start, st->span.end, st->name)) {
            add_decl(t, SymKind::Label, st->span.start, block_end,
                     "label " + std::string(st->name));
            d.name_uses.push_back({std::string(st->name), t->start, t->end});
          }
          break;
        }
        case K::Break:
          break;
        default:
          break;
      }
    }

    void walk_expr(A::Expr* e) {
      if (e == nullptr) return;
      using K = A::Kind;
      switch (e->kind) {
        case K::Name: {
          auto* n = static_cast<A::NameE*>(e);
          d.name_uses.push_back(
              {std::string(n->name), e->span.start, e->span.end});
          break;
        }
        case K::Paren: {
          walk_expr(static_cast<A::ParenE*>(e)->e);
          break;
        }
        case K::Un: {
          walk_expr(static_cast<A::UnE*>(e)->e);
          break;
        }
        case K::Bin: {
          auto* b = static_cast<A::BinE*>(e);
          walk_expr(b->l);
          walk_expr(b->r);
          break;
        }
        case K::Index: {
          auto* ix = static_cast<A::IndexE*>(e);
          walk_expr(ix->obj);
          walk_expr(ix->key);
          if (ix->key != nullptr && ix->key->kind == K::Str &&
              ix->obj != nullptr && ix->obj->kind == K::Name) {
            const auto* n = static_cast<A::NameE*>(ix->obj);
            d.field_uses.push_back(
                {std::string(n->name), std::string(static_cast<A::StrE*>(ix->key)->v),
                 ix->key->span.start, ix->key->span.end});
          }
          break;
        }
        case K::Call: {
          auto* c = static_cast<A::CallE*>(e);
          walk_expr(c->fn);
          if (!c->method.empty() && c->fn != nullptr && c->fn->kind == K::Name) {
            const auto* n = static_cast<A::NameE*>(c->fn);
            const Token* t = d.find_token(e->span.start, e->span.end, c->method);
            if (t != nullptr)
              d.field_uses.push_back({std::string(n->name),
                                      std::string(c->method), t->start, t->end});
          }
          for (std::uint32_t i = 0; i < c->args.n; ++i) walk_expr(c->args[i]);
          break;
        }
        case K::Table: {
          auto* t = static_cast<A::TableE*>(e);
          for (std::uint32_t i = 0; i < t->list.n; ++i) walk_expr(t->list[i]);
          for (std::uint32_t i = 0; i < t->rec.n; ++i) {
            walk_expr(t->rec[i].key);
            walk_expr(t->rec[i].val);
          }
          break;
        }
        case K::Func: {
          auto* f = static_cast<A::FuncE*>(e);
          walk_func(f, e->span.start, e->span.end, "");
          break;
        }
        default:
          break;
      }
    }
  };

  void build_refs() {
    // 声明自身也算一次引用（高亮/重命名要用）。
    for (const auto& s : syms) {
      if (s.builtin) continue;
      if (s.decl_end > s.decl_start)
        // refs 在下面统一按 name_uses 算；这里只把声明位置补进 name_uses。
        name_uses.push_back({s.name, s.decl_start, s.decl_end});
    }
  }

  Sym* sym_at(std::size_t off, bool* is_field = nullptr) {
    if (is_field != nullptr) *is_field = false;
    const Token* t = token_at(off);
    if (t == nullptr || t->kind != lua::lex::TK_NAME) return nullptr;
    if (Sym* decl = declaration_at(t->start, t->end)) return decl;
    // 字段：前一个非空字符是 '.' 或 ':'
    std::size_t i = t->start;
    while (i > 0 && (text[i - 1] == ' ' || text[i - 1] == '\t')) --i;
    if (i > 0 && (text[i - 1] == '.' || text[i - 1] == ':')) {
      if (is_field != nullptr) *is_field = true;
      for (auto& s : syms)
        if (s.kind == SymKind::Field && s.name == t->text) return &s;
      return nullptr;
    }
    return resolve(t->text, t->start);
  }

};

// ---------------------------------------------------------------------------
// 协议层
// ---------------------------------------------------------------------------
class Server {
 public:
  explicit Server(Services& svc) : svc_(svc) {}
  int run();

 private:
  Services& svc_;
  std::map<std::string, std::unique_ptr<Document>> docs_;
  std::mutex out_mu_;
  bool shutdown_ = false;

  Json id_of(const Json& msg) const {
    return msg.contains("id") ? msg["id"] : Json();
  }
  void send(Json msg) {
    msg["jsonrpc"] = "2.0";
    editor::write_message(stdout, msg.dump(-1, ' ', false, Json::error_handler_t::replace), out_mu_);
  }
  void respond(const Json& id, Json result) {
    send(Json{{"id", id}, {"result", std::move(result)}});
  }
  void respond_error(const Json& id, int code, const std::string& message) {
    send(Json{{"id", id},
              {"error", {{"code", code}, {"message", message}}}});
  }
  void notify(std::string method, Json params) {
    send(Json{{"method", std::move(method)}, {"params", std::move(params)}});
  }

  void dispatch(const Json& msg);
  void publish(Document& d);
  void did_open(const Json& params);
  void did_change(const Json& params);
  void did_close(const Json& params);
  void hover(const Json& id, const Json& params);
  void definition(const Json& id, const Json& params);
  void references(const Json& id, const Json& params);
  void highlights(const Json& id, const Json& params);
  void document_symbols(const Json& id, const Json& params);
  void completion(const Json& id, const Json& params);
  void prepare_rename(const Json& id, const Json& params);
  void rename(const Json& id, const Json& params);
  void workspace_symbols(const Json& id, const Json& params);

  Document* doc_for(const Json& params) {
    if (!params.contains("textDocument")) return nullptr;
    const std::string uri = params["textDocument"].value("uri", "");
    auto it = docs_.find(uri);
    return it == docs_.end() ? nullptr : it->second.get();
  }

  std::size_t offset_of(const Document& d, const Json& pos) const {
    const auto line = pos.value("line", static_cast<std::int64_t>(0));
    const auto ch = pos.value("character", static_cast<std::int64_t>(0));
    const std::size_t a = d.idx.line_start(line);
    const std::size_t b = d.idx.line_start(line + 1);
    return editor::offset_of_utf16(d.text, a, b, ch);
  }

  Json location(const Document& d, std::size_t start, std::size_t end) {
    return Json{{"uri", d.uri},
                {"range", editor::lsp_range(d.text, d.idx, start, end)}};
  }
};

// 诊断：严格模式解析一次。语法/语义错误带精确 token 区间；unknown global
// 单独按名字扫描（strict 解析只报第一个）。
void Server::publish(Document& d) {
  Json diags = Json::array();

  lua::parse::Parser::Options strict;
  strict.default_strict = true;
  strict.predeclared_globals = &svc_.globals;
  A::Arena arena;
  lua::parse::Parser p(d.text, "@" + d.path, arena, strict);
  auto r = p.parse_chunk();
  bool scan_unknown = false;
  std::set<std::size_t> reported;
  if (!r) {
    const auto& e = r.error();
    std::size_t start = e.offset;
    std::size_t end = e.end;
    if (start == 0 && end == 0) {
      start = d.idx.line_start(e.line);
      end = d.idx.line_start(e.line + 1);
      while (end > start && (d.text[end - 1] == '\n' || d.text[end - 1] == '\r'))
        --end;
    }
    std::string msg = e.body.empty() ? e.message : e.body;
    // 语义错误通道没有精确 token：`variable 'x' not declared` 的 offset 是
    // 最后一个消费 token（通常是 '='），照它画会把红线放到错的位置。按行
    // 找回同名的 name token。
    const std::string marker = "variable '";
    if (msg.rfind(marker, 0) == 0) {
      const auto q = msg.find('\'', marker.size());
      if (q != std::string::npos) {
        const std::string name = msg.substr(marker.size(), q - marker.size());
        for (const auto& t : d.tokens) {
          if (t.line == e.line && t.kind == lua::lex::TK_NAME &&
              t.text == name) {
            start = t.start;
            end = t.end;
            break;
          }
        }
      }
    }
    if (start > d.text.size()) start = d.text.size();
    if (end > d.text.size()) end = d.text.size();
    diags.push_back(Json{{"range", editor::lsp_range(d.text, d.idx, start, end)},
                         {"severity", 1},
                         {"source", "luapp"},
                         {"message", msg}});
    reported.insert(start);
    scan_unknown = msg.rfind("variable '", 0) == 0;
  } else {
    scan_unknown = true;
  }
  if (scan_unknown && d.has_ast && !d.has_collective_global) {
    // strict 解析只报第一个未声明名字；其余同类错误按 token 扫描补全。
    // 语法错误不扫（那时每个标识符都可能只是被错误结构牵连）。
    std::set<std::string> seen;
    for (const auto& t : d.tokens) {
      if (t.kind != lua::lex::TK_NAME) continue;
      if (t.text == "global" || t.text == "function" || t.text == "local")
        continue;
      if (d.is_declaration_span(t.start, t.end)) continue;
      if (d.resolve(t.text, t.start) != nullptr) continue;
      bool field = false;
      std::size_t i = t.start;
      while (i > 0 && (d.text[i - 1] == ' ' || d.text[i - 1] == '\t')) --i;
      field = i > 0 && (d.text[i - 1] == '.' || d.text[i - 1] == ':');
      if (field) continue;
      const std::string key = std::to_string(t.start);
      if (!seen.insert(key).second) continue;
      if (reported.count(t.start) != 0) continue;
      diags.push_back(
          Json{{"range", editor::lsp_range(d.text, d.idx, t.start, t.end)},
               {"severity", 1},
               {"source", "luapp"},
               {"message", "variable '" + t.text + "' not declared"}});
    }
  }

  Json params{{"uri", d.uri}, {"version", d.version}, {"diagnostics", diags}};
  notify("textDocument/publishDiagnostics", std::move(params));
}

void Server::did_open(const Json& params) {
  const auto& td = params["textDocument"];
  std::string uri = td.value("uri", "");
  std::string path = editor::uri_to_path(uri);
  std::string text = td.value("text", "");
  auto doc = std::make_unique<Document>(uri, path, std::move(text),
                                        td.value("version", static_cast<std::int64_t>(0)));
  Document& ref = *doc;
  docs_[uri] = std::move(doc);
  publish(ref);
}

void Server::did_change(const Json& params) {
  auto* d = doc_for(params);
  if (d == nullptr) return;
  const auto& changes = params["contentChanges"];
  if (changes.empty()) return;
  // 我们声明的是 Full sync；兼容一下增量客户端：按 range 自己套一遍。
  for (const auto& ch : changes) {
    if (ch.contains("range")) {
      const std::size_t a =
          offset_of(*d, ch["range"]["start"]);
      const std::size_t b = offset_of(*d, ch["range"]["end"]);
      d->text.replace(a, b > a ? b - a : 0, ch.value("text", ""));
      d->idx = editor::LineIndex(d->text);
    } else {
      d->text = ch.value("text", "");
      d->idx = editor::LineIndex(d->text);
    }
  }
  d->version = params.value("textDocument", Json::object())
                   .value("version", d->version);
  d->idx = editor::LineIndex(d->text);
  d->rebuild();
  publish(*d);
}

void Server::did_close(const Json& params) {
  const std::string uri =
      params.value("textDocument", Json::object()).value("uri", "");
  Json empty = Json::array();
  notify("textDocument/publishDiagnostics",
         Json{{"uri", uri}, {"diagnostics", empty}});
  docs_.erase(uri);
}

void Server::hover(const Json& id, const Json& params) {
  auto* d = doc_for(params);
  if (d == nullptr) return respond(id, nullptr);
  const std::size_t off = offset_of(*d, params["position"]);
  const auto* tok = d->token_at(off);
  if (tok == nullptr) return respond(id, nullptr);

  // 字段：`t.f` / `t:f`
  std::size_t i = tok->start;
  while (i > 0 && (d->text[i - 1] == ' ' || d->text[i - 1] == '\t')) --i;
  if (i > 0 && (d->text[i - 1] == '.' || d->text[i - 1] == ':')) {
    // 找接收者名字（只处理简单名字）
    std::size_t j = i - 1;
    while (j > 0 && (d->text[j - 1] == ' ' || d->text[j - 1] == '\t')) --j;
    std::size_t k = j;
    while (k > 0 && (std::isalnum(static_cast<unsigned char>(d->text[k - 1])) ||
                     d->text[k - 1] == '_'))
      --k;
    const std::string base = d->text.substr(k, j - k);
    std::string value = "```luapp\nfield " + base +
                        (d->text[i - 1] == ':' ? ":" : ".") + tok->text +
                        "\n```";
    const auto& fs = svc_.fields[base];
    if (std::find(fs.begin(), fs.end(), tok->text) != fs.end())
      value = "```luapp\n" + base + "." + tok->text + "\n```";
    return respond(id, Json{{"contents", {{"kind", "markdown"}, {"value", value}}},
                            {"range", editor::lsp_range(d->text, d->idx,
                                                        tok->start, tok->end)}});
  }

  Sym* s = d->sym_at(off);
  if (s == nullptr) {
    static const std::set<std::string> kw = {
        "and", "break", "do", "else", "elseif", "end", "false", "for",
        "function", "global", "goto", "if", "in", "local", "nil", "not",
        "or", "repeat", "return", "then", "true", "until", "while"};
    if (kw.count(tok->text) != 0) {
      return respond(id, Json{{"contents",
                               {{"kind", "markdown"},
                                {"value", "```luapp\n" + tok->text + "\n```"}}}});
    }
    return respond(id, nullptr);
  }
  std::string text = "```luapp\n" + (s->detail.empty() ? s->name : s->detail) +
                     "\n```";
  if (s->builtin) {
    const std::string doc = svc_.doc_for(s->name);
    if (!doc.empty() && doc != s->detail) text += "\n" + doc;
  }
  Json range = editor::lsp_range(d->text, d->idx, tok->start, tok->end);
  respond(id, Json{{"contents", {{"kind", "markdown"}, {"value", text}}},
                   {"range", range}});
}

void Server::definition(const Json& id, const Json& params) {
  auto* d = doc_for(params);
  if (d == nullptr) return respond(id, nullptr);
  const std::size_t off = offset_of(*d, params["position"]);
  bool field = false;
  Sym* s = d->sym_at(off, &field);
  if (s == nullptr || s->builtin || s->decl_end <= s->decl_start)
    return respond(id, nullptr);
  respond(id, location(*d, s->decl_start, s->decl_end));
}

void Server::references(const Json& id, const Json& params) {
  auto* d = doc_for(params);
  if (d == nullptr) return respond(id, Json::array());
  const std::size_t off = offset_of(*d, params["position"]);
  Sym* s = d->sym_at(off);
  if (s == nullptr) return respond(id, Json::array());
  Json out = Json::array();
  for (const auto& use : d->name_uses) {
    if (use.name != s->name) continue;
    const bool is_decl = use.start == s->decl_start && use.end == s->decl_end;
    if (!is_decl && d->resolve(use.name, use.start) != s) continue;
    out.push_back(location(*d, use.start, use.end));
  }
  respond(id, out);
}

void Server::highlights(const Json& id, const Json& params) {
  auto* d = doc_for(params);
  if (d == nullptr) return respond(id, Json::array());
  const std::size_t off = offset_of(*d, params["position"]);
  Sym* s = d->sym_at(off);
  if (s == nullptr) return respond(id, Json::array());
  Json out = Json::array();
  for (const auto& use : d->name_uses) {
    if (use.name != s->name) continue;
    const bool is_decl = use.start == s->decl_start && use.end == s->decl_end;
    if (!is_decl && d->resolve(use.name, use.start) != s) continue;
    const int kind = is_decl ? 3 : 2;
    out.push_back(Json{{"range", editor::lsp_range(d->text, d->idx, use.start,
                                                   use.end)},
                       {"kind", kind}});
  }
  respond(id, out);
}

void Server::document_symbols(const Json& id, const Json& params) {
  auto* d = doc_for(params);
  if (d == nullptr) return respond(id, Json::array());
  Json out = Json::array();
  for (const auto& o : d->outline) {
    out.push_back(Json{
        {"name", o.name},
        {"detail", o.detail},
        {"kind", o.kind},
        {"range", editor::lsp_range(d->text, d->idx, o.start, o.end)},
        {"selectionRange",
         editor::lsp_range(d->text, d->idx, o.sel_start, o.sel_end)},
    });
  }
  respond(id, out);
}

void Server::completion(const Json& id, const Json& params) {
  auto* d = doc_for(params);
  if (d == nullptr) return respond(id, Json{{"isIncomplete", false}, {"items", Json::array()}});
  const std::size_t off = offset_of(*d, params["position"]);

  // 前缀：光标前连续的名字字符。
  std::size_t a = off;
  while (a > 0 && (std::isalnum(static_cast<unsigned char>(d->text[a - 1])) ||
                   d->text[a - 1] == '_'))
    --a;
  const std::string prefix = d->text.substr(a, off - a);

  Json items = Json::array();

  // 成员补全：光标前（跳过前缀）是 '.' 或 ':'。
  std::size_t dot = a;
  while (dot > 0 && (d->text[dot - 1] == ' ' || d->text[dot - 1] == '\t')) --dot;
  if (dot > 0 && (d->text[dot - 1] == '.' || d->text[dot - 1] == ':')) {
    std::size_t j = dot - 1;
    while (j > 0 && (d->text[j - 1] == ' ' || d->text[j - 1] == '\t')) --j;
    std::size_t k = j;
    while (k > 0 && (std::isalnum(static_cast<unsigned char>(d->text[k - 1])) ||
                     d->text[k - 1] == '_'))
      --k;
    const std::string base = d->text.substr(k, j - k);
    auto it = svc_.fields.find(base);
    if (it != svc_.fields.end()) {
      for (const auto& f : it->second) {
        if (!prefix.empty() && f.rfind(prefix, 0) != 0) continue;
        items.push_back(Json{{"label", f},
                             {"kind", 2},
                             {"detail", base + "." + f},
                             {"sortText", "0" + f}});
      }
    }
    return respond(id, Json{{"isIncomplete", false}, {"items", items}});
  }

  std::set<std::string> seen;
  // 当前可见的符号（内层优先）。
  for (const auto& s : d->syms) {
    if (s.vis_start > off || off > s.vis_end) continue;
    if (!prefix.empty() && s.name.rfind(prefix, 0) != 0) continue;
    if (!seen.insert(s.name).second) continue;
    int kind = 6;
    if (s.kind == SymKind::Func) kind = 3;
    else if (s.kind == SymKind::Param) kind = 6;
    else if (s.kind == SymKind::Field) kind = 5;
    items.push_back(Json{{"label", s.name},
                         {"kind", kind},
                         {"detail", s.detail},
                         {"sortText", "1" + s.name}});
  }
  // 标准库 / 内置全局。
  for (const auto& g : svc_.globals) {
    if (!prefix.empty() && g.rfind(prefix, 0) != 0) continue;
    if (!seen.insert(g).second) continue;
    const std::string doc = svc_.doc_for(g);
    items.push_back(Json{{"label", g},
                         {"kind", 3},
                         {"detail", doc.empty() ? "global" : doc},
                         {"sortText", "2" + g}});
  }
  // 关键字/片段。
  struct Snippet {
    const char* label;
    const char* insert;
    const char* detail;
  };
  static const Snippet snippets[] = {
      {"if", "if $1 then\n\t$0\nend", "if ... then ... end"},
      {"ifelse", "if $1 then\n\t$2\nelse\n\t$0\nend", "if/else"},
      {"for", "for i = $1, $2 do\n\t$0\nend", "numeric for"},
      {"forin", "for k, v in pairs($1) do\n\t$0\nend", "generic for"},
      {"while", "while $1 do\n\t$0\nend", "while loop"},
      {"repeat", "repeat\n\t$1\nuntil $0", "repeat/until"},
      {"function", "function $1($2)\n\t$0\nend", "global function"},
      {"localfunction", "local function $1($2)\n\t$0\nend", "local function"},
      {"global", "global $1", "declare globals"},
      {"do", "do\n\t$0\nend", "do block"},
      {"return", "return $0", "return"},
      {"break", "break", "break"},
      {"goto", "goto $1", "goto label"},
  };
  for (const auto& s : snippets) {
    if (!prefix.empty() && std::string(s.label).rfind(prefix, 0) != 0) continue;
    if (!seen.insert(s.label).second) continue;
    items.push_back(Json{{"label", s.label},
                         {"kind", 15},
                         {"detail", s.detail},
                         {"insertText", s.insert},
                         {"insertTextFormat", 2},
                         {"sortText", "3" + std::string(s.label)}});
  }
  respond(id, Json{{"isIncomplete", false}, {"items", items}});
}

void Server::prepare_rename(const Json& id, const Json& params) {
  auto* d = doc_for(params);
  if (d == nullptr) return respond_error(id, -32602, "unknown document");
  const std::size_t off = offset_of(*d, params["position"]);
  Sym* s = d->sym_at(off);
  if (s == nullptr || s->builtin)
    return respond_error(id, -32602, "not renameable");
  const Token* t = d->token_at(off);
  if (t == nullptr) return respond_error(id, -32602, "no token");
  respond(id, Json{{"range", editor::lsp_range(d->text, d->idx, t->start, t->end)},
                   {"placeholder", s->name}});
}

void Server::rename(const Json& id, const Json& params) {
  auto* d = doc_for(params);
  if (d == nullptr) return respond_error(id, -32602, "unknown document");
  const std::size_t off = offset_of(*d, params["position"]);
  Sym* s = d->sym_at(off);
  if (s == nullptr || s->builtin)
    return respond_error(id, -32602, "not renameable");
  const std::string newname = params.value("newName", "");
  if (newname.empty()) return respond_error(id, -32602, "empty name");
  Json edits = Json::array();
  for (const auto& use : d->name_uses) {
    if (use.name != s->name) continue;
    const bool is_decl = use.start == s->decl_start && use.end == s->decl_end;
    if (!is_decl && d->resolve(use.name, use.start) != s) continue;
    edits.push_back(Json{
        {"range", editor::lsp_range(d->text, d->idx, use.start, use.end)},
        {"newText", newname}});
  }
  respond(id, Json{{"changes", {{d->uri, edits}}}});
}

void Server::workspace_symbols(const Json& id, const Json& params) {
  const std::string query = params.value("query", "");
  Json out = Json::array();
  for (const auto& [uri, doc] : docs_) {
    (void)uri;
    for (const auto& o : doc->outline) {
      if (!query.empty() && o.name.find(query) == std::string::npos) continue;
      out.push_back(Json{{"name", o.name},
                         {"kind", o.kind},
                         {"location", location(*doc, o.sel_start, o.sel_end)}});
    }
  }
  respond(id, out);
}

void Server::dispatch(const Json& msg) {
  const std::string method = msg.value("method", "");
  const Json id = id_of(msg);
  const Json params = msg.contains("params") ? msg["params"] : Json::object();

  if (method == "initialize") {
    Json caps{
        {"textDocumentSync", {{"openClose", true}, {"change", 1},
                              {"save", {{"includeText", false}}}}},
        {"hoverProvider", true},
        {"definitionProvider", true},
        {"referencesProvider", true},
        {"documentSymbolProvider", true},
        {"documentHighlightProvider", true},
        {"renameProvider", {{"prepareProvider", true}}},
        {"workspaceSymbolProvider", true},
        {"completionProvider", {{"triggerCharacters", {".", ":"}}}},
    };
    return respond(id, Json{{"capabilities", caps},
                            {"serverInfo", {{"name", "luapp-lsp"}, {"version", "0.1"}}}});
  }
  if (method == "initialized" || method == "$/cancelRequest" ||
      method == "workspace/didChangeConfiguration")
    return;
  if (method == "shutdown") {
    shutdown_ = true;
    return respond(id, nullptr);
  }
  if (method == "exit") {
    std::exit(shutdown_ ? 0 : 1);
  }
  if (method == "textDocument/didOpen") return did_open(params);
  if (method == "textDocument/didChange") return did_change(params);
  if (method == "textDocument/didClose") return did_close(params);
  if (method == "textDocument/didSave") {
    if (auto* d = doc_for(params)) publish(*d);
    return;
  }
  if (method == "textDocument/hover") return hover(id, params);
  if (method == "textDocument/definition" || method == "textDocument/declaration")
    return definition(id, params);
  if (method == "textDocument/references") return references(id, params);
  if (method == "textDocument/documentHighlight") return highlights(id, params);
  if (method == "textDocument/documentSymbol") return document_symbols(id, params);
  if (method == "textDocument/completion") return completion(id, params);
  if (method == "textDocument/prepareRename") return prepare_rename(id, params);
  if (method == "textDocument/rename") return rename(id, params);
  if (method == "workspace/symbol") return workspace_symbols(id, params);

  if (msg.contains("id")) respond_error(id, -32601, "method not found: " + method);
}

int Server::run() {
  for (;;) {
    auto body = editor::read_message(stdin);
    if (!body) return 0;
    Json msg;
    try {
      msg = Json::parse(*body);
    } catch (...) {
      continue;
    }
    dispatch(msg);
  }
}

}  // namespace

int main() {
  Services services;
  g_svc = &services;
  Server server(services);
  return server.run();
}
