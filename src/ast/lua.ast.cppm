// AST 与 arena（ADR-0010 决定 1/2）：手写分块单调分配器；节点全部平凡
// 析构（无 std::string/vector 成员——字符串是 arena 上的 string_view，
// 子节点是 arena Vec<T*>）；解析完成/出错 reset() O(1) 批量释放。
// AST 只记语法真值：无寄存器/跳转/常量池概念；多返回值截断决策推迟到
// M4 codegen（ParenExpr 忠实保留）。
module;
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>

export module lua.ast;

export namespace lua::ast {

// ---------- 分块 bump arena（RAII：析构即全部释放） ----------
class Arena {
 public:
  explicit Arena(std::size_t chunk = 1 << 16) : chunk_size_(chunk) {
    grow(chunk_size_);
  }
  ~Arena() { free_all(); }
  Arena(const Arena&) = delete;
  Arena& operator=(const Arena&) = delete;

  void* alloc(std::size_t n, std::size_t align) {
    const auto aligned = [this, align] {
      return (head_ + align - 1) & -static_cast<std::uintptr_t>(align);
    };
    std::uintptr_t base = aligned();
    if (base + n > end_) {
      grow(std::max(n + align, chunk_size_));
      base = aligned();  // grow 换了块，必须重算（旧 base 指向已耗尽的块）
    }
    head_ = base + n;
    return reinterpret_cast<void*>(base);
  }
  template <class T, class... Args>
  T* make(Args&&... args) {
    static_assert(std::is_trivially_destructible_v<T>,
                  "arena 节点必须平凡析构（reset 不跑析构）");
    return new (alloc(sizeof(T), alignof(T))) T(std::forward<Args>(args)...);
  }
  template <class T>
  T* array(std::size_t n) {
    static_assert(std::is_trivially_destructible_v<T>);
    return static_cast<T*>(alloc(sizeof(T) * n, alignof(T)));
  }
  std::string_view dup(std::string_view s) {
    if (s.empty()) return {};
    auto* p = static_cast<char*>(alloc(s.size(), 1));
    std::memcpy(p, s.data(), s.size());
    return std::string_view(p, s.size());
  }
  void reset() {
    free_all();
    grow(chunk_size_);
  }
  std::size_t total() const { return total_; }

 private:
  struct Chunk {
    Chunk* next;
    char* data;
  };
  void grow(std::size_t need) {
    auto* mem = static_cast<char*>(::operator new(sizeof(Chunk) + need));
    auto* c = reinterpret_cast<Chunk*>(mem);
    c->next = head_chunk_;
    c->data = mem + sizeof(Chunk);
    head_chunk_ = c;
    head_ = reinterpret_cast<std::uintptr_t>(c->data);
    end_ = head_ + need;
    total_ += need;
  }
  void free_all() {
    for (auto* c = head_chunk_; c != nullptr;) {
      auto* n = c->next;
      ::operator delete(c);
      c = n;
    }
    head_chunk_ = nullptr;
    head_ = end_ = 0;
    total_ = 0;
  }
  std::size_t chunk_size_;
  Chunk* head_chunk_ = nullptr;
  std::uintptr_t head_ = 0, end_ = 0;
  std::size_t total_ = 0;
};

// ---------- arena 向量（平凡析构；push 需显式传 arena） ----------
template <class T>
struct Vec {
  T* data = nullptr;
  std::uint32_t n = 0, cap = 0;
  void push(Arena& a, const T& v) {
    if (n == cap) {
      const std::uint32_t nc = cap ? cap * 2 : 4;
      auto* nd = a.array<T>(nc);
      if (n != 0) std::memcpy(nd, data, sizeof(T) * n);
      data = nd;
      cap = nc;
    }
    data[n++] = v;
  }
  T& operator[](std::uint32_t i) { return data[i]; }
  const T& operator[](std::uint32_t i) const { return data[i]; }
  bool empty() const { return n == 0; }
};

// ---------- 节点 ----------
struct Span {
  std::uint32_t start = 0, end = 0;  // 半开字节区间 [start, end)
};

enum class Kind : std::uint8_t {
  // 表达式
  Nil, True, False, Int, Flt, Str, Vararg, Name, Paren, Un, Bin, Index,
  Call, Table, Func,
  // 语句
  Block, ExprStmt, Assign, Local, Global, LocalFunc, FuncStat, GlobalFunc,
  Do, While, Repeat, If, NumFor, GenFor, Return, Break, Goto, Label,
};

enum class UnOp : std::uint8_t { Not, Minus, Bnot, Len };
enum class BinOp : std::uint8_t {
  Add, Sub, Mul, Mod, Pow, Div, Idiv, Band, Bor, Bxor, Shl, Shr, Concat,
  Ne, Eq, Lt, Le, Gt, Ge, And, Or,
};
enum class Attr : std::uint8_t { Reg, Const, Close };
enum class VarargKind : std::uint8_t { None, Hidden, Named };

struct Node {
  Kind kind;
  Span span;
};
struct Expr : Node {};
struct Stmt : Node {};

// ----- 表达式 -----
struct IntE : Expr { std::int64_t v = 0; };
struct FltE : Expr { double v = 0; };
struct StrE : Expr { std::string_view v; };
struct NameE : Expr { std::string_view name; };
struct ParenE : Expr { Expr* e = nullptr; };
struct UnE : Expr { UnOp op; Expr* e = nullptr; };
struct BinE : Expr { BinOp op; Expr* l = nullptr, *r = nullptr; };
struct IndexE : Expr { Expr *obj = nullptr, *key = nullptr; };
struct CallE : Expr {
  Expr* fn = nullptr;              // 方法调用时为接收者
  std::string_view method;         // 非空 = obj:method(args)
  Vec<Expr*> args;
};
struct RecField { Expr *key, *val; };
struct TableE : Expr { Vec<Expr*> list; Vec<RecField> rec; };

struct FuncBody;
struct FuncE : Expr { FuncBody* body = nullptr; };

struct FuncBody {
  Vec<std::string_view> params;
  VarargKind vararg = VarargKind::None;
  std::string_view vararg_name;  // Named 时的名字
  struct BlockStmt* body = nullptr;
};

// ----- 语句 -----
struct BlockStmt : Stmt { Vec<Stmt*> stats; };
struct ExprStmt : Stmt { Expr* e = nullptr; };
struct AssignStmt : Stmt { Vec<Expr*> targets, exprs; };
struct Decl { std::string_view name; Attr attr; };
struct LocalStmt : Stmt { Vec<Decl> decls; Vec<Expr*> init; };
struct GlobalStmt : Stmt {  // global '*' → collective（decls 空）
  bool collective = false;
  Vec<Decl> decls;
  Vec<Expr*> init;  // 空 = 无 '='
};
struct LocalFuncStmt : Stmt { std::string_view name; FuncE* fn = nullptr; };
struct GlobalFuncStmt : Stmt { std::string_view name; FuncE* fn = nullptr; };
struct FuncStmt : Stmt {  // function a.b.c[:d] body
  Vec<std::string_view> path;  // 点号链（method 时不含方法名）
  bool ismethod = false;
  std::string_view method;
  FuncE* fn = nullptr;
};
struct DoStmt : Stmt { BlockStmt* body = nullptr; };
struct WhileStmt : Stmt { Expr* cond = nullptr; BlockStmt* body = nullptr; };
struct RepeatStmt : Stmt { BlockStmt* body = nullptr; Expr* cond = nullptr; };
struct IfClause { Expr* cond; BlockStmt* body; };
struct IfStmt : Stmt { Vec<IfClause> clauses; BlockStmt* elsebody = nullptr; };
struct NumForStmt : Stmt {
  std::string_view name;
  Expr *from = nullptr, *limit = nullptr, *step = nullptr;
  BlockStmt* body = nullptr;
};
struct GenForStmt : Stmt {
  Vec<std::string_view> names;
  Vec<Expr*> exprs;
  BlockStmt* body = nullptr;
};
struct ReturnStmt : Stmt { Vec<Expr*> exprs; };
struct BreakStmt : Stmt {};
struct GotoStmt : Stmt { std::string_view name; };
struct LabelStmt : Stmt { std::string_view name; };

struct Chunk {
  BlockStmt* body = nullptr;
  bool is_vararg = true;  // 主 chunk 恒 vararg（mainfunc: setvararg）
};

// ---------- S-表达式打印（调试/未来 golden；不进差分面） ----------
class Printer {
 public:
  std::string to_sexp(const Chunk& c) {
    out_.clear();
    out_ = c.is_vararg ? "(chunk :vararg " : "(chunk ";
    block(*c.body);
    out_ += ")";
    return out_;
  }

 private:
  std::string out_;
  void block(const BlockStmt& b) {
    out_ += "(do";
    for (std::uint32_t i = 0; i < b.stats.n; i++) {
      out_ += " ";
      stat(b.stats[i]);
    }
    out_ += ")";
  }
  void quoted(std::string_view s) {
    out_ += '"';
    for (const char c : s) {
      const auto u = static_cast<unsigned char>(c);
      if (c == '"' || c == '\\') {
        out_ += '\\';
        out_ += c;
      } else if (u < 0x20 || u >= 0x7f) {
        char buf[8];
        std::snprintf(buf, sizeof buf, "\\x%02x", u);
        out_ += buf;
      } else
        out_ += c;
    }
    out_ += '"';
  }
  void expr(const Expr* e);
  void stat(const Stmt* s);
};

inline const char* unop_name(UnOp op) {
  switch (op) {
    case UnOp::Not: return "not";
    case UnOp::Minus: return "-";
    case UnOp::Bnot: return "~";
    case UnOp::Len: return "#";
  }
  return "?";
}
inline const char* binop_name(BinOp op) {
  switch (op) {
    case BinOp::Add: return "+";    case BinOp::Sub: return "-";
    case BinOp::Mul: return "*";    case BinOp::Mod: return "%";
    case BinOp::Pow: return "^";    case BinOp::Div: return "/";
    case BinOp::Idiv: return "//";  case BinOp::Band: return "&";
    case BinOp::Bor: return "|";    case BinOp::Bxor: return "~";
    case BinOp::Shl: return "<<";   case BinOp::Shr: return ">>";
    case BinOp::Concat: return ".."; case BinOp::Ne: return "~=";
    case BinOp::Eq: return "==";    case BinOp::Lt: return "<";
    case BinOp::Le: return "<=";    case BinOp::Gt: return ">";
    case BinOp::Ge: return ">=";    case BinOp::And: return "and";
    case BinOp::Or: return "or";
  }
  return "?";
}

inline void Printer::expr(const Expr* e) {
  switch (e->kind) {
    case Kind::Nil: out_ += "nil"; break;
    case Kind::True: out_ += "true"; break;
    case Kind::False: out_ += "false"; break;
    case Kind::Int: out_ += std::to_string(static_cast<const IntE*>(e)->v); break;
    case Kind::Flt: out_ += std::to_string(static_cast<const FltE*>(e)->v); break;
    case Kind::Str: quoted(static_cast<const StrE*>(e)->v); break;
    case Kind::Vararg: out_ += "..."; break;
    case Kind::Name: out_ += "("; out_ += static_cast<const NameE*>(e)->name; out_ += ")"; break;
    case Kind::Paren: out_ += "(paren "; expr(static_cast<const ParenE*>(e)->e); out_ += ")"; break;
    case Kind::Un: {
      const auto* u = static_cast<const UnE*>(e);
      out_ += "(un "; out_ += unop_name(u->op); out_ += " "; expr(u->e); out_ += ")";
      break;
    }
    case Kind::Bin: {
      const auto* b = static_cast<const BinE*>(e);
      out_ += "(bin "; out_ += binop_name(b->op); out_ += " ";
      expr(b->l); out_ += " "; expr(b->r); out_ += ")";
      break;
    }
    case Kind::Index: {
      const auto* x = static_cast<const IndexE*>(e);
      out_ += "(index "; expr(x->obj); out_ += " "; expr(x->key); out_ += ")";
      break;
    }
    case Kind::Call: {
      const auto* c = static_cast<const CallE*>(e);
      out_ += c->method.empty() ? "(call " : "(mcall ";
      expr(c->fn);
      if (!c->method.empty()) { out_ += " :"; out_ += c->method; }
      for (std::uint32_t i = 0; i < c->args.n; i++) { out_ += " "; expr(c->args[i]); }
      out_ += ")";
      break;
    }
    case Kind::Table: {
      const auto* t = static_cast<const TableE*>(e);
      out_ += "(table";
      for (std::uint32_t i = 0; i < t->list.n; i++) { out_ += " (list "; expr(t->list[i]); out_ += ")"; }
      for (std::uint32_t i = 0; i < t->rec.n; i++) {
        out_ += " (rec "; expr(t->rec[i].key); out_ += " "; expr(t->rec[i].val); out_ += ")";
      }
      out_ += ")";
      break;
    }
    case Kind::Func: {
      const auto* f = static_cast<const FuncE*>(e);
      out_ += "(function (";
      for (std::uint32_t i = 0; i < f->body->params.n; i++) {
        if (i) out_ += " ";
        out_ += f->body->params[i];
      }
      if (f->body->vararg != VarargKind::None) {
        if (f->body->params.n) out_ += " ";
        out_ += "...";
        if (f->body->vararg == VarargKind::Named) out_ += f->body->vararg_name;
      }
      out_ += ") "; block(*f->body->body); out_ += ")";
      break;
    }
    default: out_ += "(?expr)"; break;
  }
}

inline void Printer::stat(const Stmt* s) {
  switch (s->kind) {
    case Kind::Block: block(*static_cast<const BlockStmt*>(s)); break;
    case Kind::ExprStmt: out_ += "(expr "; expr(static_cast<const ExprStmt*>(s)->e); out_ += ")"; break;
    case Kind::Assign: {
      const auto* a = static_cast<const AssignStmt*>(s);
      out_ += "(assign (targets";
      for (std::uint32_t i = 0; i < a->targets.n; i++) { out_ += " "; expr(a->targets[i]); }
      out_ += ") (values";
      for (std::uint32_t i = 0; i < a->exprs.n; i++) { out_ += " "; expr(a->exprs[i]); }
      out_ += "))";
      break;
    }
    case Kind::Local: {
      const auto* l = static_cast<const LocalStmt*>(s);
      out_ += "(local";
      for (std::uint32_t i = 0; i < l->decls.n; i++) {
        out_ += " ("; out_ += l->decls[i].name;
        if (l->decls[i].attr != Attr::Reg) {
          out_ += " :"; out_ += l->decls[i].attr == Attr::Const ? "const" : "close";
        }
        out_ += ")";
      }
      for (std::uint32_t i = 0; i < l->init.n; i++) { out_ += " "; expr(l->init[i]); }
      out_ += ")";
      break;
    }
    case Kind::Global: {
      const auto* g = static_cast<const GlobalStmt*>(s);
      out_ += g->collective ? "(global *)" : "(global";
      if (!g->collective) {
        for (std::uint32_t i = 0; i < g->decls.n; i++) {
          out_ += " ("; out_ += g->decls[i].name;
          if (g->decls[i].attr != Attr::Reg) {
            out_ += " :"; out_ += g->decls[i].attr == Attr::Const ? "const" : "close";
          }
          out_ += ")";
        }
        for (std::uint32_t i = 0; i < g->init.n; i++) { out_ += " "; expr(g->init[i]); }
      }
      out_ += ")";
      break;
    }
    case Kind::LocalFunc: out_ += "(localfunction "; out_ += static_cast<const LocalFuncStmt*>(s)->name; out_ += " "; expr(static_cast<const LocalFuncStmt*>(s)->fn); out_ += ")"; break;
    case Kind::GlobalFunc: out_ += "(globalfunction "; out_ += static_cast<const GlobalFuncStmt*>(s)->name; out_ += " "; expr(static_cast<const GlobalFuncStmt*>(s)->fn); out_ += ")"; break;
    case Kind::FuncStat: {
      const auto* f = static_cast<const FuncStmt*>(s);
      out_ += "(function ";
      for (std::uint32_t i = 0; i < f->path.n; i++) { out_ += f->path[i]; if (i + 1 < f->path.n || f->ismethod) out_ += "."; }
      if (f->ismethod) out_ += ":" + std::string(f->method);
      out_ += " "; expr(f->fn); out_ += ")";
      break;
    }
    case Kind::Do: out_ += "(do-block "; block(*static_cast<const DoStmt*>(s)->body); out_ += ")"; break;
    case Kind::While: out_ += "(while "; expr(static_cast<const WhileStmt*>(s)->cond); out_ += " "; block(*static_cast<const WhileStmt*>(s)->body); out_ += ")"; break;
    case Kind::Repeat: out_ += "(repeat "; block(*static_cast<const RepeatStmt*>(s)->body); out_ += " until "; expr(static_cast<const RepeatStmt*>(s)->cond); out_ += ")"; break;
    case Kind::If: {
      const auto* i = static_cast<const IfStmt*>(s);
      out_ += "(if";
      for (std::uint32_t k = 0; k < i->clauses.n; k++) {
        out_ += " (:then "; expr(i->clauses[k].cond); out_ += " "; block(*i->clauses[k].body);
      }
      if (i->elsebody) { out_ += " (:else "; block(*i->elsebody); out_ += ")"; }
      out_ += "))";
      break;
    }
    case Kind::NumFor: {
      const auto* f = static_cast<const NumForStmt*>(s);
      out_ += "(for " + std::string(f->name) + " "; expr(f->from); out_ += " "; expr(f->limit);
      if (f->step) { out_ += " "; expr(f->step); }
      out_ += " "; block(*f->body); out_ += ")";
      break;
    }
    case Kind::GenFor: {
      const auto* f = static_cast<const GenForStmt*>(s);
      out_ += "(forin";
      for (std::uint32_t i = 0; i < f->names.n; i++) out_ += " " + std::string(f->names[i]);
      out_ += " (in";
      for (std::uint32_t i = 0; i < f->exprs.n; i++) { out_ += " "; expr(f->exprs[i]); }
      out_ += ") "; block(*f->body); out_ += ")";
      break;
    }
    case Kind::Return: {
      const auto* r = static_cast<const ReturnStmt*>(s);
      out_ += "(return";
      for (std::uint32_t i = 0; i < r->exprs.n; i++) { out_ += " "; expr(r->exprs[i]); }
      out_ += ")";
      break;
    }
    case Kind::Break: out_ += "(break)"; break;
    case Kind::Goto: out_ += "(goto " + std::string(static_cast<const GotoStmt*>(s)->name) + ")"; break;
    case Kind::Label: out_ += "(label " + std::string(static_cast<const LabelStmt*>(s)->name) + ")"; break;
    default: out_ += "(?stat)"; break;
  }
}

}  // namespace lua::ast
