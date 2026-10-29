// lparser.c（Lua 5.5.1）→ AST 的移植（M3b，ADR-0010）。
//
// 保留（可观测面——luac -p 差分对拍）：
//   * 全部语法产生式与错误消息（error_expected/check_match/"unexpected
//     symbol"/"syntax error"/"function arguments expected"…）；
//   * 解析期语义检查：const/close 属性与赋值只读检查、goto/label 的
//     块级解析（closegoto/solvegotos/undefgoto/jumpscopeerror 逐点照抄，
//     错误时序天然对齐）、checkrepeated、"variable not declared"
//     （global 声明激活的严格模式，含 preambular/-1/-2 三态扫描）、
//     "_ENV is global"、"cannot use '...' outside a vararg function"、
//     "break outside loop"、MAXVARS（200 局部变量/函数）、C 栈深度
//     （"C stack overflow"，luaG_runerror 通道 → "[C]:-1: "）。
//   * 作用域内部变量（"(for state)"/"(vararg table)"/"self"）作为真实
//     条目参与 nactvar 深度与 jumpscopeerror 命名。
// 剥离（codegen，M4 再做）：寄存器/跳转表/常量池/upvalue 索引、
//   <const> 编译期折叠（RDKCTC，对解析期错误无影响）、CLOSE/TBC、
//   check_conflict、adjust_assign 的寄存器部分、构造器条目上限、
//   "control structure too long"。
// 方言：行号 0-based；linedefined 哨兵 -1（主 chunk；参考用 0，方言里
//   0 是合法行号）→ "too many local variables … in main function"。
// leaveblock 次序（可观测）：nactvar 逻辑收缩 → createlabel(break) →
//   solvegotos（jumpscopeerror 要读"已移除但物理仍在"的 actvar 条目——
//   参考靠 over-allocate 数组的残留值，此处物理收缩推迟到其后）→
//   undefgoto → 物理收缩。
module;
#include <cstddef>
#include <cstdint>
#include <deque>
#include <set>
#include <expected>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

export module lua.parse;

import lua.lex;
import lua.ast;

export namespace lua::parse {

// 标准合规的 ? 宏（ADR-0010 决定 4；拒 GNU 语句表达式）
#define LUA_TRY(name, expr)                                        \
  auto&& _lua_try_##name = (expr);                                 \
  if (!_lua_try_##name)                                            \
    return std::unexpected(std::move(_lua_try_##name).error());    \
  auto name = std::move(*_lua_try_##name)
#define LUA_TRYV(expr)                                             \
  do {                                                             \
    auto&& _lua_try_v = (expr);                                    \
    if (!_lua_try_v)                                               \
      return std::unexpected(std::move(_lua_try_v).error());       \
  } while (0)

using ast::Arena;
using ast::Attr;
using ast::BinOp;
using ast::BlockStmt;
using ast::Chunk;
using ast::Decl;
using ast::Expr;
using ast::FuncBody;
using ast::FuncE;
using ast::Kind;
using ast::Stmt;
using ast::UnOp;
using ast::VarargKind;
using lex::SyntaxError;

// 变量 kind（镜像 lobject.h VDK/RDK/GDK；RDKCTC=4 折叠不实现）
inline constexpr std::uint8_t kVdkReg = 0, kRdkConst = 1, kRdkVavar = 2,
                            kRdkToClose = 3, kGdkReg = 5, kGdkConst = 6;
inline bool in_reg(std::uint8_t kind) { return kind <= kRdkToClose; }
inline bool is_global_kind(std::uint8_t kind) { return kind >= kGdkReg; }

class Parser {
 public:
  struct Options {
    // 调研 ADR-0011：默认严格（禁隐式全局）。false = 参考 5.5 默认
    // （preambular 宽松，首个具名 global 声明才激活严格模式）。
    bool default_strict = false;
    // 收集全部未声明名（不报错）——M8 dialect_trans.py 的输入。
    bool collect_undeclared = false;
  };

  Parser(std::string_view source, std::string_view chunkname, Arena& arena,
         Options opts)
      : lx_(source, chunkname), ar_(arena), opts_(opts) {}
  // 类内默认实参不能用刚声明的 NSDMI（C++ 解析限制）——重载代替
  Parser(std::string_view source, std::string_view chunkname, Arena& arena)
      : Parser(source, chunkname, arena, Options{}) {}

  std::set<std::string>& undeclared() { return undeclared_; }

  std::expected<Chunk*, SyntaxError> parse_chunk() {
    open_func(-1, true);  // mainfunc：vararg；linedefined=-1 方言哨兵
    funcs_.back().upvals.emplace_back("_ENV", kVdkReg);
    LUA_TRYV(advance());  // luaX_next：读第一个 token
    LUA_TRY(body, statlist());
    if (t() != lex::TK_EOS) return err_expected(lex::TK_EOS);
    LUA_TRYV(leave_block());  // 主块尾：undefgoto 检查点
    pop_func();
    auto* chunk = ar_.make<Chunk>();
    chunk->body = body;
    return chunk;
  }

 private:
  // ---------- 内部状态 ----------
  struct Var {
    std::string_view name;  // collective 时为空
    bool collective = false;
    std::uint8_t kind = kVdkReg;
  };
  struct LabelDesc {
    std::string_view name;
    std::int64_t line;
    int nactvar;
  };
  struct BlockCnt {
    BlockCnt* prev;
    int firstlabel, firstgoto;
    int nactvar;
    std::uint8_t isloop;  // 0 普通 1 循环 2 循环+待接 break
  };
  struct FuncState {
    FuncState* prev;
    int firstlocal;  // actvar_ 基址
    int nactvar;
    int linedefined;
    bool is_vararg;
    std::vector<std::pair<std::string_view, std::uint8_t>> upvals;
  };

  // 表达式 + 左值解析信息（transient，不进 AST——ADR-0010 决定 2）
  struct E {
    Expr* node = nullptr;
    enum R : std::uint8_t { Other, Local, Upval, Global, GlobalRo } r = Other;
    std::uint8_t vkind = kVdkReg;
    std::string_view name;
    bool is_var = false;  // vkisvar：可作赋值左值
  };

  static constexpr int kMaxVars = 200;    // MAXVARS（lparser.c:34）
  static constexpr int kMaxCCalls = 200;  // LUAI_MAXCCALLS（ldo.h:63）
  int ccalls_base_ = 0;  // parsediff 校准：参考进 parser 时的 nCcalls 起点

  lex::Lexer lx_;
  Arena& ar_;
  Options opts_;
  std::set<std::string> undeclared_;
  std::deque<FuncState> funcs_;
  std::deque<BlockCnt> blocks_;
  std::vector<Var> actvar_;
  std::vector<LabelDesc> labels_, gotos_;
  std::vector<int> func_firstlabel_;  // checkrepeated 扫描基址
  BlockCnt* bl_ = nullptr;
  int depth_ = 0;

  // ---------- 错误通道 ----------
  std::unexpected<SyntaxError> serr(std::string msg) {
    return std::unexpected(lx_.syntax_error(std::move(msg)));
  }
  /// luaK_semerror 通道（lcode.c:43）：无 near，行号 = lastline
  std::unexpected<SyntaxError> semerror(std::string msg) {
    return std::unexpected(lx_.sem_error(std::move(msg)));
  }
  std::unexpected<SyntaxError> err_expected(int token) {
    return serr(lex::token_str(token) + " expected");
  }
  std::unexpected<SyntaxError> errorlimit(std::string_view what, int limit) {
    const auto& fs = funcs_.back();
    std::string where =
        fs.linedefined == -1
            ? "main function"
            : "function at line " + std::to_string(fs.linedefined);
    return serr("too many " + std::string(what) + " (limit is " +
                std::to_string(limit) + ") in " + where);
  }
  std::unexpected<SyntaxError> cstack_overflow() {
    // luaG_runerror 通道：无 chunk:line: 前缀（对端表现为 ERRRAW）
    SyntaxError e;
    e.line = -1;  // 哨兵：ourparse 走 ERRRAW
    e.body = "C stack overflow";
    e.message = "C stack overflow";
    return std::unexpected(std::move(e));
  }

  // ---------- token 原语 ----------
  int t() const { return lx_.t().kind; }
  std::int64_t line() const { return lx_.line(); }
  std::uint32_t end_off() const {
    return static_cast<std::uint32_t>(lx_.t().offset);
  }
  std::expected<void, SyntaxError> advance() { return lx_.advance(); }
  std::expected<bool, SyntaxError> testnext(int c) {
    if (t() == c) {
      LUA_TRYV(advance());
      return true;
    }
    return false;
  }
  std::expected<void, SyntaxError> check(int c) {
    if (t() != c) return err_expected(c);
    return {};
  }
  std::expected<void, SyntaxError> checknext(int c) {
    LUA_TRYV(check(c));
    return advance();
  }
  std::expected<void, SyntaxError> check_match(int what, int who,
                                               std::int64_t where) {
    LUA_TRY(ok, testnext(what));
    if (ok) return {};
    if (where == line()) return err_expected(what);
    return serr(lex::token_str(what) + " expected (to close " +
                lex::token_str(who) + " at line " + std::to_string(where) +
                ")");
  }
  std::expected<std::string_view, SyntaxError> str_checkname() {
    LUA_TRYV(check(lex::TK_NAME));
    // dup：token 文本会被下一次 advance 覆写（move-assign 后旧视图失效）
    const std::string_view name = ar_.dup(lx_.t().text);
    LUA_TRYV(advance());
    return name;
  }
  bool enter_level() { return ++depth_ + ccalls_base_ < kMaxCCalls; }
  void leave_level() { depth_--; }

  // ---------- 函数/块/变量 ----------
  void open_func(int linedefined, bool vararg) {
    funcs_.emplace_back();
    auto& fs = funcs_.back();
    fs.prev = funcs_.size() > 1 ? &funcs_[funcs_.size() - 2] : nullptr;
    fs.firstlocal = static_cast<int>(actvar_.size());
    fs.nactvar = 0;
    fs.linedefined = linedefined;
    fs.is_vararg = vararg;
    func_firstlabel_.push_back(static_cast<int>(labels_.size()));
    enter_block(0);
  }
  void pop_func() {
    func_firstlabel_.pop_back();
    funcs_.pop_back();
  }
  void enter_block(std::uint8_t isloop) {
    auto& fs = funcs_.back();
    blocks_.push_back(BlockCnt{
        bl_, static_cast<int>(labels_.size()),
        static_cast<int>(gotos_.size()), fs.nactvar, isloop});
    bl_ = &blocks_.back();
  }
  std::expected<void, SyntaxError> leave_block() {
    auto& fs = funcs_.back();
    BlockCnt* bl = bl_;
    fs.nactvar = bl->nactvar;  // removevars 的逻辑部分
    if (bl->isloop == 2)       // 待接的 break 落到块尾
      create_label("break", 0, false);
    LUA_TRYV(solve_gotos(bl));
    if (bl->prev == nullptr &&
        bl->firstgoto < static_cast<int>(gotos_.size())) {
      const auto& gt = gotos_[bl->firstgoto];
      return semerror("no visible label '" + std::string(gt.name) +
                  "' for <goto> at line " + std::to_string(gt.line));
    }
    actvar_.resize(fs.firstlocal + bl->nactvar);  // 物理收缩（读取之后）
    bl_ = bl->prev;
    blocks_.pop_back();
    return {};
  }
  int new_var(std::string_view name, std::uint8_t kind,
              bool collective = false) {
    auto& fs = funcs_.back();
    actvar_.push_back(Var{ar_.dup(name), collective, kind});  // dup：token
    return static_cast<int>(actvar_.size()) - 1 - fs.firstlocal;  // 文本会
  }                                                             // 被覆写
  std::expected<void, SyntaxError> adjust_localvars(int n) {
    auto& fs = funcs_.back();
    for (int i = 0; i < n; i++) {
      fs.nactvar++;
      int regs = 0;  // reglevel：寄存器内变量数（global 声明不占）
      for (int k = 0; k < fs.nactvar; k++)
        if (in_reg(actvar_[fs.firstlocal + k].kind)) regs++;
      if (regs > kMaxVars) return errorlimit("local variables", kMaxVars);
    }
    return {};
  }

  // ---------- 变量解析（searchvar/singlevaraux/buildvar 照抄） ----------
  struct Res {
    enum K : std::uint8_t { Local, Upval, GlobalDecl, GlobalPlain } k =
        GlobalPlain;
    std::uint8_t vkind = kVdkReg;
    int declidx = -1;  // GlobalDecl：actvar_ 绝对下标
  };
  bool searchvar(const FuncState& fs, std::string_view n, Res& res, int& info) {
    for (int i = fs.nactvar - 1; i >= 0; i--) {
      const Var& vd = actvar_[fs.firstlocal + i];
      if (is_global_kind(vd.kind)) {
        if (vd.collective) {
          if (info < 0) info = fs.firstlocal + i;
        } else if (vd.name == n) {
          res = Res{Res::GlobalDecl, 0, fs.firstlocal + i};
          return true;
        } else if (info == -1) {
          info = -2;  // 使 preambular 失效
        }
      } else if (vd.name == n) {
        res = Res{Res::Local, vd.kind, fs.firstlocal + i};
        return true;
      }
    }
    return false;
  }
  bool search_upval(const FuncState& fs, std::string_view n, Res& res) {
    for (const auto& [name, kind] : fs.upvals)
      if (name == n) {
        res = Res{Res::Upval, kind, -1};
        return true;
      }
    return false;
  }
  Res singlevaraux(const FuncState* fs, std::string_view n, int& info) {
    Res res;
    if (searchvar(*fs, n, res, info)) return res;
    if (search_upval(*fs, n, res)) return res;
    if (fs->prev != nullptr) {
      auto r = singlevaraux(fs->prev, n, info);
      if (r.k == Res::Local || r.k == Res::Upval) {
        const_cast<FuncState*>(fs)->upvals.emplace_back(ar_.dup(n), r.vkind);
        r.k = Res::Upval;
        return r;
      }
      return r;  // global：原样上抛
    }
    return Res{Res::GlobalPlain, 0, -1};
  }
  Res singlevaraux(std::string_view n, int& info) {
    return singlevaraux(&funcs_.back(), n, info);
  }
  // buildglobal 的解析期部分：_ENV 不能是 global 声明
  std::expected<void, SyntaxError> check_env(std::string_view varname) {
    int info = -1;
    if (singlevaraux("_ENV", info).k == Res::GlobalDecl)
      return semerror("_ENV is global when accessing variable '" +
                  std::string(varname) + "'");
    return {};
  }
  // buildvar：info==-2 → "variable 'x' not declared"
  std::expected<E, SyntaxError> buildvar(std::string_view name) {
    int info = opts_.default_strict ? -2 : -1;  // ADR-0011 调研开关
    auto r = singlevaraux(name, info);
    E e;
    e.name = ar_.dup(name);  // 持久：check_readonly 在后续 token 下报错用
    switch (r.k) {
      case Res::Local:
        e.r = E::Local;
        e.vkind = r.vkind;
        e.is_var = true;
        break;
      case Res::Upval:
        e.r = E::Upval;
        e.vkind = r.vkind;
        e.is_var = true;
        break;
      case Res::GlobalDecl:
        LUA_TRYV(check_env(name));
        e.r = actvar_[r.declidx].kind == kGdkConst ? E::GlobalRo : E::Global;
        e.is_var = true;
        break;
      case Res::GlobalPlain:
        if (info == -2) {
          if (opts_.collect_undeclared) {
            undeclared_.insert(std::string(name));  // 视为已声明继续
            break;
          }
          return semerror("variable '" + std::string(name) + "' not declared");
        }
        LUA_TRYV(check_env(name));
        e.r = E::Global;
        e.is_var = true;
        break;
    }
    return e;
  }

  // ---------- check_readonly（lparser.c:300 的解析期子集） ----------
  std::expected<void, SyntaxError> check_readonly(const E& e) {
    std::string_view ro;
    switch (e.r) {
      case E::Local:
      case E::Upval:
        if (e.vkind != kVdkReg) ro = e.name;
        break;
      case E::GlobalRo:
        ro = e.name;
        break;
      default:
        break;  // Index/Other：ro 不传播（luaK_indexed 覆写 ind）
    }
    if (!ro.empty())
      return semerror("attempt to assign to const variable '" + std::string(ro) +
                  "'");
    return {};
  }

  // ---------- label/goto ----------
  void create_label(std::string_view name, std::int64_t line, bool last) {
    auto& fs = funcs_.back();
    labels_.push_back(LabelDesc{ar_.dup(name), line, fs.nactvar});
    if (last) labels_.back().nactvar = bl_->nactvar;
  }
  std::optional<int> findlabel(std::string_view name, int ilb) {
    for (; ilb < static_cast<int>(labels_.size()); ilb++)
      if (labels_[ilb].name == name) return ilb;
    return std::nullopt;
  }
  std::expected<void, SyntaxError> solve_gotos(BlockCnt* bl) {
    int igt = bl->firstgoto;
    while (igt < static_cast<int>(gotos_.size())) {
      const auto gt = gotos_[igt];
      if (auto lb = findlabel(gt.name, bl->firstlabel); lb) {
        const auto& lab = labels_[*lb];
        if (gt.nactvar < lab.nactvar) {  // 跳进变量 scope
          const Var& v = actvar_[funcs_.back().firstlocal + gt.nactvar];
          std::string varname =
              (v.collective || v.name.empty()) ? "*" : std::string(v.name);
          return semerror("<goto " + std::string(gt.name) + "> at line " +
                      std::to_string(gt.line) + " jumps into the scope of '" +
                      varname + "'");
        }
        gotos_.erase(gotos_.begin() + igt);  // 关闭并移除（igt 处即下一个）
      } else {
        gotos_[igt].nactvar = bl->nactvar;  // 导出到外层块
        igt++;
      }
    }
    labels_.resize(bl->firstlabel);  // 移除本块 label
    return {};
  }
  std::expected<void, SyntaxError> checkrepeated(std::string_view name) {
    for (int i = func_firstlabel_.back(); i < static_cast<int>(labels_.size());
         i++)
      if (labels_[i].name == name)
        return semerror("label '" + std::string(name) +
                    "' already defined on line " +
                    std::to_string(labels_[i].line));
    return {};
  }

  // ---------- 表达式 ----------
  std::expected<Expr*, SyntaxError> expr() { return subexpr(0); }

  static std::optional<BinOp> getbinopr(int op) {
    switch (op) {
      case '+': return BinOp::Add;
      case '-': return BinOp::Sub;
      case '*': return BinOp::Mul;
      case '%': return BinOp::Mod;
      case '^': return BinOp::Pow;
      case '/': return BinOp::Div;
      case lex::TK_IDIV: return BinOp::Idiv;
      case '&': return BinOp::Band;
      case '|': return BinOp::Bor;
      case '~': return BinOp::Bxor;
      case lex::TK_SHL: return BinOp::Shl;
      case lex::TK_SHR: return BinOp::Shr;
      case lex::TK_CONCAT: return BinOp::Concat;
      case lex::TK_NE: return BinOp::Ne;
      case lex::TK_EQ: return BinOp::Eq;
      case '<': return BinOp::Lt;
      case lex::TK_LE: return BinOp::Le;
      case '>': return BinOp::Gt;
      case lex::TK_GE: return BinOp::Ge;
      case lex::TK_AND: return BinOp::And;
      case lex::TK_OR: return BinOp::Or;
      default: return std::nullopt;
    }
  }
  struct Prio {
    int left, right;
  };
  static Prio prio(BinOp op) {
    switch (op) {
      case BinOp::Add: case BinOp::Sub: return {10, 10};
      case BinOp::Mul: case BinOp::Mod: case BinOp::Div: case BinOp::Idiv:
        return {11, 11};
      case BinOp::Pow: return {14, 13};
      case BinOp::Band: return {6, 6};
      case BinOp::Bor: return {4, 4};
      case BinOp::Bxor: return {5, 5};
      case BinOp::Shl: case BinOp::Shr: return {7, 7};
      case BinOp::Concat: return {9, 8};
      case BinOp::Ne: case BinOp::Eq: case BinOp::Lt: case BinOp::Le:
      case BinOp::Gt: case BinOp::Ge:
        return {3, 3};
      case BinOp::And: return {2, 2};
      case BinOp::Or: return {1, 1};
    }
    return {0, 0};
  }

  template <class T = Expr>
  T* node(Kind k, std::uint32_t start) {
    auto* p = ar_.make<T>();
    p->kind = k;
    p->span.start = start;
    p->span.end = end_off();
    return p;
  }

  std::expected<Expr*, SyntaxError> subexpr(int limit) {
    if (!enter_level()) return cstack_overflow();
    const std::uint32_t start = end_off();
    Expr* lhs = nullptr;
    switch (t()) {
      case lex::TK_NOT: case '-': case '~': case '#': {
        const UnOp op = t() == lex::TK_NOT ? UnOp::Not
                      : t() == '-'         ? UnOp::Minus
                      : t() == '~'         ? UnOp::Bnot
                                           : UnOp::Len;
        LUA_TRYV(advance());
        LUA_TRY(e, subexpr(12));  // UNARY_PRIORITY
        auto* u = node<ast::UnE>(Kind::Un, start);
        u->op = op;
        u->e = e;
        u->span.end = end_off();
        lhs = u;
        break;
      }
      default: LUA_TRY(e, simpleexp()); lhs = e;
    }
    for (;;) {
      auto op = getbinopr(t());
      if (!op || prio(*op).left <= limit) break;
      LUA_TRYV(advance());
      LUA_TRY(rhs, subexpr(prio(*op).right));
      auto* b = node<ast::BinE>(Kind::Bin, start);
      b->op = *op;
      b->l = lhs;
      b->r = rhs;
      b->span.end = end_off();
      lhs = b;
    }
    leave_level();
    return lhs;
  }

  std::expected<Expr*, SyntaxError> simpleexp() {
    const std::uint32_t start = end_off();
    switch (t()) {
      case lex::TK_FLT: {
        auto* e = node<ast::FltE>(Kind::Flt, start);
        e->v = lx_.t().n;
        LUA_TRYV(advance());
        e->span.end = end_off();
        return e;
      }
      case lex::TK_INT: {
        auto* e = node<ast::IntE>(Kind::Int, start);
        e->v = lx_.t().i;
        LUA_TRYV(advance());
        e->span.end = end_off();
        return e;
      }
      case lex::TK_STRING: {
        auto* e = node<ast::StrE>(Kind::Str, start);
        e->v = ar_.dup(lx_.t().text);
        LUA_TRYV(advance());
        e->span.end = end_off();
        return e;
      }
      case lex::TK_NIL:
        LUA_TRYV(advance());
        return node(Kind::Nil, start);
      case lex::TK_TRUE:
        LUA_TRYV(advance());
        return node(Kind::True, start);
      case lex::TK_FALSE:
        LUA_TRYV(advance());
        return node(Kind::False, start);
      case lex::TK_DOTS:
        if (!funcs_.back().is_vararg)
          return serr("cannot use '...' outside a vararg function");
        LUA_TRYV(advance());
        return node(Kind::Vararg, start);
      case '{': return constructor();
      case lex::TK_FUNCTION: {
        LUA_TRYV(advance());
        return function_body(line(), false, end_off());
      }
      default: {
        LUA_TRY(e, suffixedexp());
        return e.node;
      }
    }
  }

  std::expected<E, SyntaxError> primaryexp() {
    const std::uint32_t start = end_off();
    switch (t()) {
      case '(': {
        const std::int64_t l = line();
        LUA_TRYV(advance());
        LUA_TRY(e, expr());
        LUA_TRYV(check_match(')', '(', l));
        auto* p = node<ast::ParenE>(Kind::Paren, start);
        p->e = e;
        p->span.end = end_off();
        return E{p, E::Other, kVdkReg, {}, false};
      }
      case lex::TK_NAME: {
        // 参考 singlevar：先消费 NAME 再 buildvar——错误 near 是下一个
        // token（可观测）
        LUA_TRY(name, str_checkname());
        LUA_TRY(e, buildvar(name));
        auto* n = node<ast::NameE>(Kind::Name, start);
        n->name = ar_.dup(name);
        n->span.end = end_off();
        e.node = n;
        return e;
      }
      default: return serr("unexpected symbol");
    }
  }

  std::expected<E, SyntaxError> suffixedexp() {
    LUA_TRY(v, primaryexp());
    for (;;) {
      const std::uint32_t start = v.node->span.start;
      switch (t()) {
        case '.': {
          LUA_TRYV(advance());
          LUA_TRY(name, str_checkname());
          auto* key = node<ast::StrE>(Kind::Str, end_off());
          key->v = ar_.dup(name);
          key->span.end = end_off();
          auto* x = node<ast::IndexE>(Kind::Index, start);
          x->obj = v.node;
          x->key = key;
          x->span.end = end_off();
          v.node = x;
          v.r = E::Other;
          v.is_var = true;
          break;
        }
        case '[': {
          LUA_TRYV(advance());
          LUA_TRY(key, expr());
          LUA_TRYV(checknext(']'));
          auto* x = node<ast::IndexE>(Kind::Index, start);
          x->obj = v.node;
          x->key = key;
          x->span.end = end_off();
          v.node = x;
          v.r = E::Other;
          v.is_var = true;
          break;
        }
        case ':': {
          LUA_TRYV(advance());
          LUA_TRY(name, str_checkname());
          auto* call = node<ast::CallE>(Kind::Call, start);
          call->fn = v.node;
          call->method = ar_.dup(name);
          LUA_TRYV(funcargs(call));
          v.node = call;
          v.r = E::Other;
          v.is_var = false;
          break;
        }
        case '(': case lex::TK_STRING: case '{': {
          auto* call = node<ast::CallE>(Kind::Call, start);
          call->fn = v.node;
          LUA_TRYV(funcargs(call));
          v.node = call;
          v.r = E::Other;
          v.is_var = false;
          break;
        }
        default:
          return v;
      }
    }
  }

  std::expected<void, SyntaxError> funcargs(ast::CallE* call) {
    switch (t()) {
      case '(': {
        const std::int64_t l = line();
        LUA_TRYV(advance());
        if (t() != ')') {
          LUA_TRY(args, explist_vec());
          call->args = args;
        }
        LUA_TRYV(check_match(')', '(', l));
        break;
      }
      case '{': {
        LUA_TRY(tab, constructor());
        call->args.push(ar_, tab);
        break;
      }
      case lex::TK_STRING: {
        auto* s = node<ast::StrE>(Kind::Str, end_off());
        s->v = ar_.dup(lx_.t().text);
        LUA_TRYV(advance());
        s->span.end = end_off();
        call->args.push(ar_, s);
        break;
      }
      default: return serr("function arguments expected");
    }
    call->span.end = end_off();
    return {};
  }

  std::expected<ast::Vec<Expr*>, SyntaxError> explist_vec() {
    ast::Vec<Expr*> v;
    LUA_TRY(e, expr());
    v.push(ar_, e);
    for (;;) {
      LUA_TRY(c, testnext(','));
      if (!c) break;
      LUA_TRY(e2, expr());
      v.push(ar_, e2);
    }
    return v;
  }

  std::expected<Expr*, SyntaxError> constructor() {
    const std::uint32_t start = end_off();
    const std::int64_t l = line();
    auto* tab = node<ast::TableE>(Kind::Table, start);
    LUA_TRYV(checknext('{'));
    for (;;) {
      if (t() == '}') break;
      bool rec = false;
      if (t() == lex::TK_NAME) {
        LUA_TRY(lk, lx_.peek());
        rec = lk == '=';
      } else if (t() == '[') {
        rec = true;
      }
      if (rec) {
        Expr* key = nullptr;
        if (t() == lex::TK_NAME) {
          LUA_TRY(name, str_checkname());
          auto* k = node<ast::StrE>(Kind::Str, end_off());
          k->v = ar_.dup(name);
          k->span.end = end_off();
          key = k;
        } else {
          LUA_TRYV(advance());  // '['
          LUA_TRY(k, expr());
          LUA_TRYV(checknext(']'));
          key = k;
        }
        LUA_TRYV(checknext('='));
        LUA_TRY(val, expr());
        tab->rec.push(ar_, ast::RecField{key, val});
      } else {
        LUA_TRY(e, expr());
        tab->list.push(ar_, e);
      }
      LUA_TRY(more, sepnext());
      if (!more) break;
    }
    LUA_TRYV(check_match('}', '{', l));
    tab->span.end = end_off();
    return tab;
  }
  std::expected<bool, SyntaxError> sepnext() {
    LUA_TRY(c, testnext(','));
    if (c) return true;
    return testnext(';');
  }

  // ---------- 函数体 ----------
  std::expected<FuncE*, SyntaxError> function_body(std::int64_t line,
                                                   bool ismethod,
                                                   std::uint32_t start) {
    // body -> '(' parlist ')' block END
    auto* fn = node<FuncE>(Kind::Func, start);
    auto* body = ar_.make<FuncBody>();
    fn->body = body;
    open_func(static_cast<int>(line), false);
    LUA_TRYV(checknext('('));
    if (ismethod) {
      new_var("self", kVdkReg);
      LUA_TRYV(adjust_localvars(1));
    }
    LUA_TRYV(parlist(body));
    LUA_TRYV(checknext(')'));
    LUA_TRY(b, statlist());
    body->body = b;
    LUA_TRYV(check_match(lex::TK_END, lex::TK_FUNCTION, line));
    LUA_TRYV(leave_block());
    pop_func();
    fn->span.end = end_off();
    return fn;
  }

  std::expected<void, SyntaxError> parlist(FuncBody* body) {
    int nparams = 0;
    bool dots = false;
    if (t() != ')') {
      for (;;) {
        switch (t()) {
          case lex::TK_NAME: {
            LUA_TRY(name, str_checkname());
            body->params.push(ar_, ar_.dup(name));
            new_var(name, kVdkReg);
            nparams++;
            break;
          }
          case lex::TK_DOTS: {
            dots = true;
            LUA_TRYV(advance());
            if (t() == lex::TK_NAME) {
              LUA_TRY(name, str_checkname());
              body->vararg = VarargKind::Named;
              body->vararg_name = ar_.dup(name);
              new_var(name, kRdkVavar);
            } else {
              body->vararg = VarargKind::Hidden;
              new_var("(vararg table)", kVdkReg);
            }
            break;
          }
          default: return serr("<name> or '...' expected");
        }
        if (dots) break;
        LUA_TRY(comma, testnext(','));
        if (!comma) break;
      }
    }
    LUA_TRYV(adjust_localvars(nparams));
    if (dots) {
      funcs_.back().is_vararg = true;  // setvararg
      LUA_TRYV(adjust_localvars(1));
    }
    return {};
  }

  // ---------- 语句 ----------
  std::expected<BlockStmt*, SyntaxError> statlist() {
    const std::uint32_t start = end_off();
    auto* blk = node<BlockStmt>(Kind::Block, start);
    for (;;) {
      if (block_follow(true)) break;
      const bool is_return = t() == lex::TK_RETURN;
      LUA_TRY(s, statement());
      if (s) blk->stats.push(ar_, s);
      if (is_return) break;  // return 必须是最后一条
    }
    blk->span.end = end_off();
    return blk;
  }
  bool block_follow(bool withuntil) {
    switch (t()) {
      case lex::TK_ELSE: case lex::TK_ELSEIF: case lex::TK_END:
      case lex::TK_EOS:
        return true;
      case lex::TK_UNTIL:
        return withuntil;
      default:
        return false;
    }
  }

  std::expected<BlockStmt*, SyntaxError> block() {
    enter_block(0);
    LUA_TRY(b, statlist());
    LUA_TRYV(leave_block());
    return b;
  }

  std::expected<Stmt*, SyntaxError> statement();  // 前向：定义在类内后段

  // 属性（getvarattribute）
  std::expected<Attr, SyntaxError> getvarattribute(Attr def) {
    LUA_TRY(lt, testnext('<'));
    if (!lt) return def;
    LUA_TRY(name, str_checkname());
    LUA_TRYV(checknext('>'));
    if (name == "const") return Attr::Const;
    if (name == "close") return Attr::Close;
    return semerror("unknown attribute '" + std::string(name) + "'");
  }
  std::expected<std::uint8_t, SyntaxError> getglobalattr(Attr def = Attr::Reg) {
    LUA_TRY(a, getvarattribute(def));
    if (a == Attr::Close)
      return semerror("global variables cannot be to-be-closed");
    return static_cast<std::uint8_t>(a == Attr::Const ? kGdkConst : kGdkReg);
  }

  // ----- 各语句 -----
  std::expected<Stmt*, SyntaxError> dostat(std::int64_t line) {
    const std::uint32_t start = end_off();
    LUA_TRYV(advance());
    LUA_TRY(b, block());
    LUA_TRYV(check_match(lex::TK_END, lex::TK_DO, line));
    auto* s = node<ast::DoStmt>(Kind::Do, start);
    s->body = b;
    s->span.end = end_off();
    return s;
  }

  std::expected<Stmt*, SyntaxError> ifstat(std::int64_t line) {
    const std::uint32_t start = end_off();
    auto* s = node<ast::IfStmt>(Kind::If, start);
    for (;;) {  // test_then_block
      LUA_TRYV(advance());  // IF / ELSEIF
      LUA_TRY(cond, expr());
      LUA_TRYV(checknext(lex::TK_THEN));
      LUA_TRY(b, block());
      s->clauses.push(ar_, ast::IfClause{cond, b});
      if (t() != lex::TK_ELSEIF) break;
    }
    LUA_TRY(haselse, testnext(lex::TK_ELSE));
    if (haselse) {
      LUA_TRY(eb, block());
      s->elsebody = eb;
    }
    LUA_TRYV(check_match(lex::TK_END, lex::TK_IF, line));
    s->span.end = end_off();
    return s;
  }

  std::expected<Stmt*, SyntaxError> whilestat(std::int64_t line) {
    const std::uint32_t start = end_off();
    LUA_TRYV(advance());
    LUA_TRY(cond, expr());
    enter_block(1);
    LUA_TRYV(checknext(lex::TK_DO));
    LUA_TRY(b, block());
    LUA_TRYV(check_match(lex::TK_END, lex::TK_WHILE, line));
    LUA_TRYV(leave_block());
    auto* s = node<ast::WhileStmt>(Kind::While, start);
    s->cond = cond;
    s->body = b;
    s->span.end = end_off();
    return s;
  }

  std::expected<Stmt*, SyntaxError> repeatstat(std::int64_t line) {
    const std::uint32_t start = end_off();
    enter_block(1);  // 循环块
    enter_block(0);  // scope 块
    LUA_TRYV(advance());
    LUA_TRY(b, statlist());
    LUA_TRYV(check_match(lex::TK_UNTIL, lex::TK_REPEAT, line));
    LUA_TRY(cond, expr());
    LUA_TRYV(leave_block());
    LUA_TRYV(leave_block());
    auto* s = node<ast::RepeatStmt>(Kind::Repeat, start);
    s->body = b;
    s->cond = cond;
    s->span.end = end_off();
    return s;
  }

  std::expected<Stmt*, SyntaxError> forstat(std::int64_t line) {
    const std::uint32_t start = end_off();
    enter_block(1);
    LUA_TRYV(advance());
    LUA_TRY(name, str_checkname());
    Stmt* s = nullptr;
    if (t() == '=') {
      LUA_TRY(f, fornum(name, line, start));
      s = f;
    } else if (t() == ',' || t() == lex::TK_IN) {
      LUA_TRY(f, forlist(name, start));
      s = f;
    } else {
      return serr("'=' or 'in' expected");
    }
    LUA_TRYV(check_match(lex::TK_END, lex::TK_FOR, line));
    LUA_TRYV(leave_block());
    s->span.end = end_off();
    return s;
  }
  std::expected<Stmt*, SyntaxError> fornum(std::string_view name,
                                           std::int64_t line,
                                           std::uint32_t start) {
    new_var("(for state)", kVdkReg);
    new_var("(for state)", kVdkReg);
    new_var(name, kRdkConst);  // 控制变量只读
    LUA_TRYV(checknext('='));
    LUA_TRY(from, expr());
    LUA_TRYV(checknext(','));
    LUA_TRY(limit, expr());
    Expr* step = nullptr;
    LUA_TRY(hasstep, testnext(','));
    if (hasstep) {
      LUA_TRY(e2, expr());
      step = e2;
    }
    LUA_TRYV(adjust_localvars(2));
    // forbody
    LUA_TRYV(checknext(lex::TK_DO));
    enter_block(0);
    LUA_TRYV(adjust_localvars(1));
    LUA_TRY(b, block());
    LUA_TRYV(leave_block());
    auto* s = node<ast::NumForStmt>(Kind::NumFor, start);
    s->name = ar_.dup(name);
    s->from = from;
    s->limit = limit;
    s->step = step;
    s->body = b;
    return s;
  }
  std::expected<Stmt*, SyntaxError> forlist(std::string_view name,
                                            std::uint32_t start) {
    new_var("(for state)", kVdkReg);
    new_var("(for state)", kVdkReg);
    new_var("(for state)", kVdkReg);
    new_var(name, kRdkConst);
    ast::Vec<std::string_view> names;
    names.push(ar_, ar_.dup(name));
    int nvars = 4;
    for (;;) {
      LUA_TRY(c, testnext(','));
      if (!c) break;
      LUA_TRY(n, str_checkname());
      new_var(n, kVdkReg);
      names.push(ar_, ar_.dup(n));
      nvars++;
    }
    LUA_TRYV(checknext(lex::TK_IN));
    LUA_TRY(exprs, explist_vec());
    LUA_TRYV(adjust_localvars(3));
    LUA_TRYV(checknext(lex::TK_DO));
    enter_block(0);
    LUA_TRYV(adjust_localvars(nvars - 3));
    LUA_TRY(b, block());
    LUA_TRYV(leave_block());
    auto* s = node<ast::GenForStmt>(Kind::GenFor, start);
    s->names = names;
    s->exprs = exprs;
    s->body = b;
    return s;
  }

  std::expected<Stmt*, SyntaxError> retstat() {
    const std::uint32_t start = end_off();
    LUA_TRYV(advance());  // skip 'return'（参考在 statement 里 next）
    auto* s = node<ast::ReturnStmt>(Kind::Return, start);
    if (!block_follow(true) && t() != ';') {
      LUA_TRY(e, explist_vec());
      s->exprs = e;
    }
    LUA_TRYV(testnext(';'));
    s->span.end = end_off();
    return s;
  }

  std::expected<Stmt*, SyntaxError> gotostat(std::int64_t line) {
    const std::uint32_t start = end_off();
    LUA_TRYV(advance());  // skip 'goto'
    LUA_TRY(name, str_checkname());
    gotos_.push_back(LabelDesc{ar_.dup(name), line, funcs_.back().nactvar});
    auto* s = node<ast::GotoStmt>(Kind::Goto, start);
    s->name = ar_.dup(name);
    s->span.end = end_off();
    return s;
  }

  std::expected<Stmt*, SyntaxError> breakstat(std::int64_t line) {
    const std::uint32_t start = end_off();
    BlockCnt* target = nullptr;
    for (auto* b = bl_; b != nullptr; b = b->prev)
      if (b->isloop) {
        target = b;
        break;
      }
    if (target == nullptr) return serr("break outside loop");
    target->isloop = 2;
    LUA_TRYV(advance());  // skip 'break'
    gotos_.push_back(
        LabelDesc{ar_.dup("break"), line, funcs_.back().nactvar});
    auto* s = node<ast::BreakStmt>(Kind::Break, start);
    s->span.end = end_off();
    return s;
  }

  std::expected<Stmt*, SyntaxError> labelstat(std::int64_t line) {
    const std::uint32_t start = end_off();
    LUA_TRYV(advance());  // skip '::'
    LUA_TRY(name, str_checkname());
    LUA_TRYV(checknext(lex::TK_DBCOLON));
    while (t() == ';' || t() == lex::TK_DBCOLON) LUA_TRYV(statement());
    LUA_TRYV(checkrepeated(name));
    create_label(name, line, block_follow(false));
    auto* s = node<ast::LabelStmt>(Kind::Label, start);
    s->name = ar_.dup(name);
    s->span.end = end_off();
    return s;
  }

  std::expected<Stmt*, SyntaxError> exprstat() {
    const std::uint32_t start = end_off();
    LUA_TRY(lh, suffixedexp());
    if (t() == '=' || t() == ',') {
      ast::Vec<Expr*> targets;
      LUA_TRY(exprs, restassign(lh, targets));
      auto* s = node<ast::AssignStmt>(Kind::Assign, start);
      s->targets = targets;
      s->exprs = exprs;
      s->span.end = end_off();
      return s;
    }
    if (lh.node->kind != Kind::Call) return serr("syntax error");
    auto* s = node<ast::ExprStmt>(Kind::ExprStmt, start);
    s->e = lh.node;
    s->span.end = end_off();
    return s;
  }
  std::expected<ast::Vec<Expr*>, SyntaxError> restassign(
      E lh, ast::Vec<Expr*>& targets) {
    if (!lh.is_var) return serr("syntax error");
    LUA_TRYV(check_readonly(lh));
    targets.push(ar_, lh.node);
    LUA_TRY(comma, testnext(','));
    if (comma) {
      LUA_TRY(nv, suffixedexp());
      if (!enter_level()) return cstack_overflow();
      auto r = restassign(nv, targets);
      leave_level();
      return r;
    }
    LUA_TRYV(checknext('='));
    return explist_vec();
  }

  std::expected<Stmt*, SyntaxError> localstat(std::int64_t line) {
    const std::uint32_t start = end_off();
    LUA_TRYV(advance());  // skip 'local'
    if (t() == lex::TK_FUNCTION) {
      LUA_TRYV(advance());
      return localfunc();
    }
    LUA_TRY(defattr, getvarattribute(Attr::Reg));
    auto* s = node<ast::LocalStmt>(Kind::Local, start);
    int nvars = 0;
    bool toclose = false;
    for (;;) {
      LUA_TRY(name, str_checkname());
      LUA_TRY(attr, getvarattribute(defattr));
      const std::uint8_t kind = attr == Attr::Const   ? kRdkConst
                                : attr == Attr::Close ? kRdkToClose
                                                      : kVdkReg;
      new_var(name, kind);
      if (attr == Attr::Close) {
        if (toclose)
          return semerror("multiple to-be-closed variables in local list");
        toclose = true;
      }
      s->decls.push(ar_, Decl{ar_.dup(name), attr});
      nvars++;
      LUA_TRY(c, testnext(','));
      if (!c) break;
    }
    LUA_TRY(eq, testnext('='));
    if (eq) {
      LUA_TRY(init, explist_vec());
      s->init = init;
    }
    LUA_TRYV(adjust_localvars(nvars));
    s->span.end = end_off();
    return s;
  }

  std::expected<Stmt*, SyntaxError> localfunc() {
    const std::uint32_t start = end_off();
    LUA_TRY(name, str_checkname());
    new_var(name, kVdkReg);
    LUA_TRYV(adjust_localvars(1));  // 先入 scope（可递归）
    LUA_TRY(fn, function_body(line(), false, start));
    auto* s = node<ast::LocalFuncStmt>(Kind::LocalFunc, start);
    s->name = ar_.dup(name);
    s->fn = fn;
    s->span.end = end_off();
    return s;
  }

  std::expected<Stmt*, SyntaxError> funcstat(std::int64_t line) {
    const std::uint32_t start = end_off();
    LUA_TRYV(advance());  // skip 'function'
    // funcname -> NAME {fieldsel} [':' NAME]
    ast::Vec<std::string_view> path;
    LUA_TRY(name, str_checkname());
    LUA_TRY(basev, buildvar(name));
    path.push(ar_, ar_.dup(name));
    bool simple = true;
    while (t() == '.') {
      LUA_TRYV(advance());
      LUA_TRY(n, str_checkname());
      path.push(ar_, ar_.dup(n));
      simple = false;
    }
    bool ismethod = false;
    std::string_view method;
    if (t() == ':') {
      LUA_TRYV(advance());
      LUA_TRY(n, str_checkname());
      ismethod = true;
      method = n;
      simple = false;
    }
    if (simple) LUA_TRYV(check_readonly(basev));
    LUA_TRY(fn, function_body(line, ismethod, start));
    auto* s = node<ast::FuncStmt>(Kind::FuncStat, start);
    s->path = path;
    s->ismethod = ismethod;
    s->method = ismethod ? ar_.dup(method) : std::string_view{};
    s->fn = fn;
    s->span.end = end_off();
    return s;
  }

  std::expected<Stmt*, SyntaxError> globalstatfunc(std::int64_t line) {
    const std::uint32_t start = end_off();
    LUA_TRYV(advance());  // skip 'global'
    if (t() == lex::TK_FUNCTION) {
      LUA_TRYV(advance());
      LUA_TRY(name, str_checkname());
      new_var(name, kGdkReg);
      funcs_.back().nactvar++;  // 先入 scope（可递归）
      LUA_TRYV(check_env(name));
      LUA_TRY(fn, function_body(this->line(), false, start));
      LUA_TRYV(check_env(name));  // checkglobal
      auto* s = node<ast::GlobalFuncStmt>(Kind::GlobalFunc, start);
      s->name = ar_.dup(name);
      s->fn = fn;
      s->span.end = end_off();
      return s;
    }
    // globalstat -> GLOBAL attrib '*' | GLOBAL attrib NAME attrib {,...}
    LUA_TRY(defkind, getglobalattr());
    auto* s = node<ast::GlobalStmt>(Kind::Global, start);
    LUA_TRY(star, testnext('*'));
    if (star) {
      new_var("", defkind, true);
      funcs_.back().nactvar++;
      s->collective = true;
      s->span.end = end_off();
      return s;
    }
    // globalnames
    const Attr defattr = defkind == kGdkConst ? Attr::Const : Attr::Reg;
    int nvars = 0;
    const size_t first_new = actvar_.size();
    for (;;) {
      LUA_TRY(name, str_checkname());
      LUA_TRY(kind, getglobalattr(defattr));  // 逐变量属性，前缀作默认
      new_var(name, kind);
      s->decls.push(ar_, Decl{ar_.dup(name), kind == kGdkConst
                                                         ? Attr::Const
                                                         : Attr::Reg});
      nvars++;
      LUA_TRY(c, testnext(','));
      if (!c) break;
    }
    LUA_TRY(eq, testnext('='));
    if (eq) {
      for (int i = 0; i < nvars; i++)
        LUA_TRYV(check_env(actvar_[first_new + i].name));  // initglobal 入口
      LUA_TRY(init, explist_vec());
      for (int i = nvars - 1; i >= 0; i--)
        LUA_TRYV(check_env(actvar_[first_new + i].name));  // checkglobal
      s->init = init;
    }
    funcs_.back().nactvar += nvars;  // 声明激活（init 之后）
    s->span.end = end_off();
    return s;
  }
};

inline std::expected<Stmt*, SyntaxError> Parser::statement() {
    const std::int64_t line = this->line();
    if (!enter_level()) return cstack_overflow();
    std::expected<Stmt*, SyntaxError> result = static_cast<Stmt*>(nullptr);
    switch (t()) {
      case ';':
        LUA_TRYV(advance());
        break;
      case lex::TK_IF: result = ifstat(line); break;
      case lex::TK_WHILE: result = whilestat(line); break;
      case lex::TK_DO: result = dostat(line); break;
      case lex::TK_FOR: result = forstat(line); break;
      case lex::TK_REPEAT: result = repeatstat(line); break;
      case lex::TK_FUNCTION: result = funcstat(line); break;
      case lex::TK_LOCAL: result = localstat(line); break;
      case lex::TK_DBCOLON: result = labelstat(line); break;
      case lex::TK_RETURN: result = retstat(); break;
      case lex::TK_BREAK: result = breakstat(line); break;
      case lex::TK_GOTO: result = gotostat(line); break;
      case lex::TK_NAME:
        if (lx_.t().text == "global") {  // Dialect: D2 compat 上下文识别
          LUA_TRY(lk, lx_.peek());
          if (lk == '<' || lk == lex::TK_NAME || lk == '*' ||
              lk == lex::TK_FUNCTION) {
            result = globalstatfunc(line);
            break;
          }
        }
        result = exprstat();
        break;
      default: result = exprstat(); break;
    }
    leave_level();
    return result;
  }


}  // namespace lua::parse
