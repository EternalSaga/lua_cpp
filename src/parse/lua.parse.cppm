// lparser.c（Lua 5.5.1）的移植（M3b AST + M4b codegen，ADR-0010/0007）。
//
// 与参考逐点对齐（可观测面 = luac -p 差分 + 第七张网指令级对拍）：
//   * 全部语法产生式、错误消息与错误时序（error_expected/check_match/
//     "unexpected symbol"/"syntax error"/"function arguments expected"…）；
//   * 解析期语义检查：const/close 属性与赋值只读检查、goto/label 块级
//     解析（closegoto/solvegotos/undefgoto/jumpscopeerror 逐点照抄）、
//     checkrepeated、"variable not declared"（global 三态扫描，含
//     preambular/-1/-2）、"_ENV is global"、"cannot use '...' outside a
//     vararg function"、"break outside loop"、C 栈深度（ERRRAW 通道）；
//   * codegen（lua.code）：FuncState 栈、expdesc、寄存器分配、常量池
//     顺序、lineinfo（lastline 快照）、locvars（startpc/endpc）、upvalue
//     创建顺序、跳转表与 CLOSE 交换、ERRNNIL（global 声明初始化）、
//     构造器 SETLIST 分批、for 循环内部变量、tailcall、luaK_finish。
// 方言：行号 0-based；linedefined 哨兵 -1（主 chunk）→ "…in main
//   function"；默认严格开关 default_strict（ADR-0011，初始 info -2）。
// leaveblock 次序（可观测）：CLOSE → freereg → removevars →
//   createlabel(break) → solvegotos（jumpscopeerror 读"已移除但物理仍在"
//   的 actvar 条目）→ undefgoto → 物理收缩。
// 错误通道：解析错误 = expected；codegen 限额/跳转越界 = CodegenError
//   异常（参考 longjmp 等价物），parse_chunk 边界捕获转换。
module;
#include <cassert>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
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
import lua.code;
import lua.proto;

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
using code::ExpDesc;
using code::ExpKind;
using code::FuncState;
using code::VarDesc;
using lex::SyntaxError;
using proto::Constant;
using proto::Instruction;
using proto::Proto;

/// luaL_loadfilex 的 skipcomment 语义（lauxlib.c:808-818 + 838）：跳开头 BOM；
/// 首字符是 '#' 则跳过整行 shebang，但**保留一个换行**以维持行号（参考是往
/// 读缓冲补一个 '\n'）。属加载层职责，不在词法器（lua.lex 文件头有注）。
/// luacpp CLI 与所有差分驱动都必须走这里——否则官方测试套件里以 `#!../lua`
/// 开头的文件会在驱动侧报 "unexpected symbol near '#'"（triage.py 抓出的
/// 驱动缺口：CLI 有、vmdriver 没有）。
/// **返回"是否跳过了 shebang 行"**：调用方要拿它决定那个补出来的 '\n' 留不留。
/// 参考 lauxlib.c:841 在"shebang 之后紧跟二进制签名"时把换行**撤掉**（`lf.n = 0`），
/// 否则签名不在首字节、走不到 undump。官方 files.lua 的
/// "loading binary file with initial comment" 一格测的就是这条。
inline bool loadfile_semantics(std::string& src) {
  if (src.starts_with("\xEF\xBB\xBF")) src.erase(0, 3);
  if (!src.empty() && src[0] == '#') {
    const auto nl = src.find('\n');
    src = (nl == std::string::npos) ? std::string("\n")
                                    : std::string("\n") + src.substr(nl + 1);
    return true;  // 跳过了 shebang 行（那个换行是"借"的，见函数头）
  }
  return false;
}

class Parser {
 public:
  struct Options {
    // 方言默认严格（ADR-0011）；false = 参考 5.5 默认（preambular 宽松）
    bool default_strict = false;
    /// 严格模式下**免声明**的名字集合。nullptr = 没有名单（只有 `global` 语句
    /// 声明过的名字可用）。**必须由驱动从"实际装上的全局"推导**，不要手写
    /// 一份名单——见 VM::collect_global_names 的注释。
    const std::set<std::string>* predeclared_globals = nullptr;
    // 收集全部未声明名（不报错）——M8 dialect_trans.py 的输入
    bool collect_undeclared = false;
  };

  Parser(std::string_view source, std::string_view chunkname, Arena& arena,
         Options opts)
      : lx_(source, chunkname), ar_(arena), opts_(opts),
        chunkname_(chunkname) {}
  Parser(std::string_view source, std::string_view chunkname, Arena& arena)
      : Parser(source, chunkname, arena, Options{}) {}

  std::set<std::string>& undeclared() { return undeclared_; }
  // 编译产物（parse_chunk 成功后有效；move 语义）
  std::unique_ptr<Proto> take_proto() { return std::move(main_proto_); }

  std::expected<Chunk*, SyntaxError> parse_chunk() {
    try {
      return parse_chunk_impl();
    } catch (const code::CodegenError& e) {
      return std::unexpected(e.err);
    }
  }

 private:
  // ---------- 内部状态（lparser.c 镜像） ----------
  struct LabelDesc {
    std::string_view name;
    int pc = 0;
    std::int64_t line = 0;
    int nactvar = 0;
    std::uint8_t close = 0;
  };
  struct BlockCnt {
    BlockCnt* prev;
    int firstlabel, firstgoto;
    int nactvar;
    std::uint8_t isloop;  // 0 普通 1 循环 2 循环+待接 break
    std::uint8_t upval = 0;
    std::uint8_t insidetbc = 0;
  };
  struct LHSAssign {
    LHSAssign* prev;
    ExpDesc v;
    Expr* node;  // AST
  };

  // 表达式结果：AST 节点 + expdesc（参考 expr(ls, &v) 的 C++ 形态）
  struct Ex {
    Expr* node = nullptr;
    ExpDesc d;
  };
  struct ExplistR {
    ast::Vec<Expr*> nodes;
    ExpDesc last;
    int n = 0;
  };

  static constexpr int kMaxVars = 200;         // MAXVARS（lparser.c:34）
  static constexpr int kMaxCCalls = 200;       // LUAI_MAXCCALLS（ldo.h:63）
  static constexpr int kMaxUpval = 255;        // MAXUPVAL
  static constexpr int kMaxCnst = 1073741823;  // MAX_CNST = INT_MAX/2
  static constexpr int kShrtMax = 32767;       // SHRT_MAX（growvector 限额）
  int ccalls_base_ = 0;  // parsediff 校准：参考进 parser 时的 nCcalls 起点

  lex::Lexer lx_;
  Arena& ar_;
  Options opts_;
  std::string chunkname_;
  std::set<std::string> undeclared_;
  std::uint32_t prev_end_ = 0;  // 见 last_end()
  std::unique_ptr<Proto> main_proto_;
  std::deque<FuncState> funcs_;
  std::deque<BlockCnt> blocks_;
  std::vector<VarDesc> actvar_;
  std::vector<LabelDesc> labels_, gotos_;
  int depth_ = 0;

  FuncState& cur() { return funcs_.back(); }
  // 每函数块链（参考 fs->bl——嵌套函数不破坏外层链）
  BlockCnt* bl() { return static_cast<BlockCnt*>(cur().bl); }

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
  std::unexpected<SyntaxError> cstack_overflow() {
    // luaG_runerror 通道：无 chunk:line: 前缀（对端表现为 ERRRAW）
    SyntaxError e;
    e.line = -1;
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
  /// **上一个已消费 token 的尾偏移**（半开）= 正在收尾的节点的真实末尾。
  /// 与 end_off()（= 下一个 token 的首字符，即"当前 lookahead"）成对：
  /// 节点的 start 用后者、end 用前者。用 end_off() 当 end 会把 token 之间的
  /// 空白与注释算进节点，M8 的转换器据此替换就会吃掉注释。
  std::uint32_t last_end() const { return prev_end_; }
  std::expected<void, SyntaxError> advance() {
    prev_end_ = static_cast<std::uint32_t>(lx_.t().end);
    return lx_.advance();
  }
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

  // ---------- expdesc 小工具（lparser.c 照抄） ----------
  static void init_exp(ExpDesc& e, ExpKind k, int i) {
    e.f = e.t = code::kNoJump;
    e.k = k;
    e.u.info = i;
  }
  static void codestring(ExpDesc& e, std::string_view s) {
    e.f = e.t = code::kNoJump;
    e.k = ExpKind::VKSTR;
    e.u.strval = s;
  }

  // ---------- 函数框架（open/close/addprototype/codeclosure 照抄） ----------
  Proto* addprototype() {
    FuncState& fs = cur();
    if (fs.np >= proto::kMaxArgBx)
      code::cg_run(lx_, "too many functions (limit is " +
                            std::to_string(proto::kMaxArgBx) + ")");
    auto sub = std::make_unique<Proto>();
    Proto* raw = sub.get();
    fs.f->p.push_back(std::move(sub));
    fs.np++;
    return raw;
  }
  void open_func(Proto* f) {
    funcs_.emplace_back();
    FuncState& fs = funcs_.back();
    fs.f = f;
    fs.prev = funcs_.size() > 1 ? &funcs_[funcs_.size() - 2] : nullptr;
    fs.lx = &lx_;
    fs.actvar = &actvar_;
    fs.firstlocal = static_cast<int>(actvar_.size());
    fs.firstlabel = static_cast<int>(labels_.size());
    fs.previousline = f->linedefined;
    f->source = chunkname_;
    f->maxstacksize = 2;  // 寄存器 0/1 恒有效
    fs.bl = nullptr;
    enter_block(0);
  }
  std::expected<void, SyntaxError> close_func() {
    FuncState& fs = cur();
    code::luaK_ret(fs, code::nvarstack(fs), 0);
    LUA_TRYV(leave_block());
    code::luaK_finish(fs);
    Proto* f = fs.f;
    f->code.resize(static_cast<std::size_t>(fs.pc));
    f->lineinfo.resize(static_cast<std::size_t>(fs.pc));
    f->abslineinfo.resize(static_cast<std::size_t>(fs.nabslineinfo));
    f->k.resize(static_cast<std::size_t>(fs.nk));
    f->p.resize(static_cast<std::size_t>(fs.np));
    f->locvars.resize(static_cast<std::size_t>(fs.ndebugvars));
    f->upvalues.resize(static_cast<std::size_t>(fs.nups));
    funcs_.pop_back();
    return {};
  }
  void setvararg() {
    cur().f->flag |= proto::kPfVaHid;
    code::luaK_code_abc(cur(), proto::OP_VARARGPREP, 0, 0, 0);
  }
  void codeclosure(ExpDesc& v) {
    FuncState& fs = *cur().prev;  // 外层函数
    init_exp(v, ExpKind::VRELOC,
             code::luaK_code_abx(fs, proto::OP_CLOSURE, 0, fs.np - 1));
    code::luaK_exp2nextreg(fs, v);  // 钉在最后可用寄存器
  }

  // ---------- 变量（lparser.c 照抄） ----------
  VarDesc& getlocalvardesc(FuncState& fs, int vidx) {
    return actvar_[fs.firstlocal + vidx];
  }
  int new_varkind(std::string_view name, std::uint8_t kind,
                  bool collective = false) {
    FuncState& fs = cur();
    if (static_cast<int>(actvar_.size()) >= kShrtMax)
      code::cg_run(lx_, "too many variable declarations (limit is " +
                            std::to_string(kShrtMax) + ")");
    actvar_.push_back(VarDesc{});
    VarDesc& v = actvar_.back();
    v.kind = kind;
    v.name = ar_.dup(name);  // dup：token 文本会被覆写
    v.collective = collective;
    return static_cast<int>(actvar_.size()) - 1 - fs.firstlocal;
  }
  int new_localvar(std::string_view name) {
    return new_varkind(name, code::kVdkReg);
  }
  int new_localvarliteral(std::string_view v) { return new_localvar(v); }

  int registerlocalvar(FuncState& fs, std::string_view varname) {
    if (fs.ndebugvars >= kShrtMax)
      code::cg_run(lx_, "too many local variables (limit is " +
                            std::to_string(kShrtMax) + ")");
    auto& lv = fs.f->locvars.emplace_back();
    lv.varname = std::string(varname);
    lv.startpc = fs.pc;
    return fs.ndebugvars++;
  }
  proto::LocVar* localdebuginfo(FuncState& fs, int vidx) {
    VarDesc& vd = getlocalvardesc(fs, vidx);
    if (!code::varinreg(vd)) return nullptr;  // const 无调试信息
    return &fs.f->locvars[vd.pidx];
  }
  void init_var(FuncState& fs, ExpDesc& e, int vidx) {
    init_exp(e, ExpKind::VLOCAL, 0);
    e.u.var.vidx = static_cast<std::int16_t>(vidx);
    e.u.var.ridx = getlocalvardesc(fs, vidx).ridx;
  }
  std::expected<void, SyntaxError> adjust_localvars(int nvars) {
    FuncState& fs = cur();
    int regl = code::nvarstack(fs);
    for (int i = 0; i < nvars; i++) {
      const int vidx = fs.nactvar++;
      VarDesc& var = getlocalvardesc(fs, vidx);
      var.ridx = static_cast<std::uint8_t>(regl++);
      var.pidx = static_cast<std::int16_t>(registerlocalvar(fs, var.name));
      code::luaY_checklimit(fs, regl, kMaxVars, "local variables");
    }
    return {};
  }
  void removevars(FuncState& fs, int tolevel) {
    while (fs.nactvar > tolevel) {
      auto* var = localdebuginfo(fs, --fs.nactvar);
      if (var) var->endpc = fs.pc;
    }
  }
  void markupval(FuncState& fs, int level) {
    auto* blk = static_cast<BlockCnt*>(fs.bl);
    while (blk->nactvar > level) blk = blk->prev;
    blk->upval = 1;
    fs.needclose = 1;
  }
  void marktobeclosed() {
    bl()->upval = 1;
    bl()->insidetbc = 1;
    cur().needclose = 1;
  }

  // ---------- upvalue（lparser.c 照抄） ----------
  int searchupvalue(FuncState& fs, std::string_view name) {
    for (int i = 0; i < fs.nups; i++)
      if (fs.f->upvalues[i].name == name) return i;
    return -1;
  }
  int allocupvalue(FuncState& fs) {
    code::luaY_checklimit(fs, fs.nups + 1, kMaxUpval, "upvalues");
    fs.f->upvalues.emplace_back();
    fs.nups++;
    return fs.nups - 1;
  }
  int newupvalue(FuncState& fs, std::string_view name, ExpDesc& v) {
    const int idx = allocupvalue(fs);
    FuncState* prev = fs.prev;
    proto::Upvaldesc& up = fs.f->upvalues[idx];
    if (v.k == ExpKind::VLOCAL) {
      up.instack = 1;
      up.idx = v.u.var.ridx;
      up.kind = getlocalvardesc(*prev, v.u.var.vidx).kind;
    } else {
      up.instack = 0;
      up.idx = static_cast<std::uint8_t>(v.u.info);
      up.kind = prev->f->upvalues[v.u.info].kind;
    }
    up.name = std::string(name);
    return idx;
  }

  // ---------- 变量解析（searchvar/singlevaraux/buildvar 照抄） ----------
  // var.u.info 三态：-1 preambular；-2 严格且无 collective；>=0 collective 下标
  int searchvar(FuncState& fs, std::string_view n, ExpDesc& var) {
    for (int i = fs.nactvar - 1; i >= 0; i--) {
      VarDesc& vd = getlocalvardesc(fs, i);
      if (code::varglobal(vd.kind)) {
        if (vd.collective) {
          if (var.u.info < 0) var.u.info = fs.firstlocal + i;
        } else if (vd.name == n) {
          init_exp(var, ExpKind::VGLOBAL, fs.firstlocal + i);
          return static_cast<int>(var.k);
        } else if (var.u.info == -1) {
          var.u.info = -2;  // 使 preambular 失效
        }
      } else if (vd.name == n) {
        if (vd.kind == code::kRdkCtc)
          init_exp(var, ExpKind::VCONST, fs.firstlocal + i);
        else {
          init_var(fs, var, i);
          if (vd.kind == code::kRdkVavar) var.k = ExpKind::VVARGVAR;
        }
        return static_cast<int>(var.k);
      }
    }
    return -1;
  }
  void singlevaraux(FuncState& fs, std::string_view n, ExpDesc& var,
                    bool base) {
    const int v = searchvar(fs, n, var);
    if (v >= 0) {
      if (!base) {
        if (var.k == ExpKind::VVARGVAR) code::luaK_vapar2local(fs, var);
        if (var.k == ExpKind::VLOCAL) markupval(fs, var.u.var.vidx);
      }
    } else {
      int idx = searchupvalue(fs, n);
      if (idx < 0) {
        if (fs.prev != nullptr) singlevaraux(*fs.prev, n, var, false);
        if (var.k == ExpKind::VLOCAL || var.k == ExpKind::VUPVAL)
          idx = newupvalue(fs, n, var);
        else
          return;  // global 或 constant
      }
      init_exp(var, ExpKind::VUPVAL, idx);
    }
  }
  std::expected<void, SyntaxError> buildglobal(std::string_view varname,
                                               ExpDesc& var) {
    FuncState& fs = cur();
    ExpDesc key;
    init_exp(var, ExpKind::VGLOBAL, -1);
    singlevaraux(fs, "_ENV", var, true);
    if (var.k == ExpKind::VGLOBAL)
      return semerror("_ENV is global when accessing variable '" +
                      std::string(varname) + "'");
    code::luaK_exp2anyregup(fs, var);
    codestring(key, varname);
    code::luaK_indexed(fs, var, key);
    return {};
  }
  std::expected<void, SyntaxError> buildvar(std::string_view varname,
                                            ExpDesc& var) {
    FuncState& fs = cur();
    init_exp(var, ExpKind::VGLOBAL, opts_.default_strict ? -2 : -1);
    singlevaraux(fs, varname, var, true);
    if (var.k == ExpKind::VGLOBAL) {
      const int info = var.u.info;
      // 预声明名单命中 ⇒ 当成一个普通（可写、非 const）全局放过。
      // **读与写都走这一条**（primaryexp 的赋值目标也调 buildvar），所以
      // `print = nil` 这类"参考允许、方言要拦"的判断口径与读一致。
      const bool predeclared =
          opts_.predeclared_globals != nullptr &&
          opts_.predeclared_globals->find(std::string(varname)) !=
              opts_.predeclared_globals->end();
      if (info == -2 && !predeclared && !opts_.collect_undeclared)
        return semerror("variable '" + std::string(varname) +
                        "' not declared");
      if (info == -2 && predeclared) {
        LUA_TRYV(buildglobal(varname, var));
        return {};
      }
      if (info == -2) undeclared_.insert(std::string(varname));
      LUA_TRYV(buildglobal(varname, var));
      if (info != -1 && info != -2 && actvar_[info].kind == code::kGdkConst)
        var.u.ind.ro = 1;  // 只读全局
    }
    return {};
  }

  // ---------- check_readonly（lparser.c:283 照抄） ----------
  std::expected<void, SyntaxError> check_readonly(ExpDesc& e) {
    FuncState& fs = cur();
    std::string varname;  // 非空 = const 违规
    switch (e.k) {
      case ExpKind::VCONST:
        varname = std::string(actvar_[e.u.info].name);
        break;
      case ExpKind::VLOCAL:
      case ExpKind::VVARGVAR: {
        VarDesc& vd = getlocalvardesc(fs, e.u.var.vidx);
        if (vd.kind != code::kVdkReg) varname = std::string(vd.name);
        break;
      }
      case ExpKind::VUPVAL: {
        auto& up = fs.f->upvalues[e.u.info];
        if (up.kind != code::kVdkReg && up.name) varname = *up.name;
        break;
      }
      case ExpKind::VVARGIND:
        fs.f->flag |= proto::kPfVaTab;  // needvatab
        e.k = ExpKind::VINDEXED;
        [[fallthrough]];
      case ExpKind::VINDEXUP:
      case ExpKind::VINDEXSTR:
      case ExpKind::VINDEXED:
        if (e.u.ind.ro) varname = fs.f->k[e.u.ind.keystr].s;
        break;
      default:
        return {};  // VINDEXI：整数索引不可能只读
    }
    if (!varname.empty())
      return semerror("attempt to assign to const variable '" + varname + "'");
    return {};
  }

  // ---------- label/goto（lparser.c 照抄） ----------
  int newlabelentry(std::vector<LabelDesc>& l, std::string_view name,
                    std::int64_t ln, int pc) {
    if (static_cast<int>(l.size()) >= kShrtMax)
      code::cg_run(lx_, "too many labels/gotos (limit is " +
                            std::to_string(kShrtMax) + ")");
    l.push_back(LabelDesc{ar_.dup(name), pc, ln, cur().nactvar, 0});
    return static_cast<int>(l.size()) - 1;
  }
  int newgotoentry(std::string_view name, std::int64_t ln) {
    FuncState& fs = cur();
    const int pc = code::luaK_jump(fs);
    code::luaK_code_abc(fs, proto::OP_CLOSE, 0, 1, 0);  // 死代码占位符
    return newlabelentry(gotos_, name, ln, pc);
  }
  void create_label(std::string_view name, std::int64_t ln, bool last) {
    const int l =
        newlabelentry(labels_, name, ln, code::luaK_getlabel(cur()));
    if (last) labels_[l].nactvar = bl()->nactvar;  // 局部视为已出 scope
  }
  int findlabel(std::string_view name, int ilb) {
    for (; ilb < static_cast<int>(labels_.size()); ilb++)
      if (labels_[ilb].name == name) return ilb;
    return -1;
  }
  std::unexpected<SyntaxError> jumpscopeerror(const LabelDesc& gt) {
    VarDesc& vd = getlocalvardesc(cur(), gt.nactvar);
    const std::string varname =
        (vd.collective || vd.name.empty()) ? "*" : std::string(vd.name);
    return semerror("<goto " + std::string(gt.name) + "> at line " +
                    std::to_string(gt.line) + " jumps into the scope of '" +
                    varname + "'");
  }
  std::expected<void, SyntaxError> closegoto(int g, int label_idx, int bup) {
    FuncState& fs = cur();
    LabelDesc& gt = gotos_[g];
    const LabelDesc lab = labels_[label_idx];
    if (gt.nactvar < lab.nactvar) return jumpscopeerror(gt);
    if (gt.close || (lab.nactvar < gt.nactvar && bup)) {
      const int stklevel = code::reglevel(fs, lab.nactvar);
      // CLOSE 挪到跳转之前：交换两条指令
      fs.f->code[gt.pc + 1] = fs.f->code[gt.pc];
      fs.f->code[gt.pc] =
          proto::create_abc(proto::OP_CLOSE, stklevel, 0, 0, 0);
      gt.pc++;
    }
    code::luaK_patchlist(fs, gt.pc, lab.pc);
    gotos_.erase(gotos_.begin() + g);
    return {};
  }
  std::expected<void, SyntaxError> solve_gotos(BlockCnt* bl) {
    FuncState& fs = cur();
    const int outlevel = code::reglevel(fs, bl->nactvar);
    int igt = bl->firstgoto;
    while (igt < static_cast<int>(gotos_.size())) {
      const LabelDesc gt = gotos_[igt];
      const int lb = findlabel(gt.name, bl->firstlabel);
      if (lb >= 0) {
        LUA_TRYV(closegoto(igt, lb, bl->upval));
      } else {
        if (bl->upval && code::reglevel(fs, gt.nactvar) > outlevel)
          gotos_[igt].close = 1;
        gotos_[igt].nactvar = bl->nactvar;  // 导出到外层块
        igt++;
      }
    }
    labels_.resize(static_cast<std::size_t>(bl->firstlabel));
    return {};
  }
  std::expected<void, SyntaxError> checkrepeated(std::string_view name) {
    const int ilb = cur().firstlabel;
    for (int i = ilb; i < static_cast<int>(labels_.size()); i++)
      if (labels_[i].name == name)
        return semerror("label '" + std::string(name) +
                        "' already defined on line " +
                        std::to_string(labels_[i].line));
    return {};
  }

  // ---------- 块 ----------
  void enter_block(std::uint8_t isloop) {
    FuncState& fs = cur();
    auto* outer = bl();
    blocks_.push_back(BlockCnt{
        outer, static_cast<int>(labels_.size()),
        static_cast<int>(gotos_.size()), fs.nactvar, isloop, 0,
        static_cast<std::uint8_t>(outer != nullptr && outer->insidetbc)});
    fs.bl = &blocks_.back();
  }
  std::expected<void, SyntaxError> leave_block() {
    FuncState& fs = cur();
    auto* blk = bl();
    const int stklevel = code::reglevel(fs, blk->nactvar);
    if (blk->prev != nullptr && blk->upval)
      code::luaK_code_abc(fs, proto::OP_CLOSE, stklevel, 0, 0);
    fs.freereg = static_cast<std::uint8_t>(stklevel);
    removevars(fs, blk->nactvar);
    if (blk->isloop == 2) create_label("break", 0, false);
    LUA_TRYV(solve_gotos(blk));
    if (blk->prev == nullptr &&
        blk->firstgoto < static_cast<int>(gotos_.size())) {
      const auto& gt = gotos_[blk->firstgoto];
      return semerror("no visible label '" + std::string(gt.name) +
                      "' for <goto> at line " + std::to_string(gt.line));
    }
    actvar_.resize(static_cast<std::size_t>(fs.firstlocal + blk->nactvar));
    fs.bl = blk->prev;
    blocks_.pop_back();
    return {};
  }

  // ---------- 表达式（lparser.c 照抄 + AST） ----------
  std::expected<Ex, SyntaxError> expr() {
    Ex v;
    LUA_TRYV(subexpr(0, v));
    return v;
  }

  static std::optional<code::BinOpr> getbinopr(int op) {
    switch (op) {
      case '+': return code::OAdd;
      case '-': return code::OSub;
      case '*': return code::OMul;
      case '%': return code::OMod;
      case '^': return code::OPow;
      case '/': return code::ODiv;
      case lex::TK_IDIV: return code::OIdiv;
      case '&': return code::OBand;
      case '|': return code::OBor;
      case '~': return code::OBxor;
      case lex::TK_SHL: return code::OShl;
      case lex::TK_SHR: return code::OShr;
      case lex::TK_CONCAT: return code::OConcat;
      case lex::TK_NE: return code::ONe;
      case lex::TK_EQ: return code::OEq;
      case '<': return code::OLt;
      case lex::TK_LE: return code::OLe;
      case '>': return code::OGt;
      case lex::TK_GE: return code::OGe;
      case lex::TK_AND: return code::OAnd;
      case lex::TK_OR: return code::OOr;
      default: return std::nullopt;
    }
  }
  static std::optional<code::UnOpr> getunopr(int op) {
    switch (op) {
      case lex::TK_NOT: return code::UNot;
      case '-': return code::UMinus;
      case '~': return code::UBnot;
      case '#': return code::ULen;
      default: return std::nullopt;
    }
  }
  struct Prio {
    int left, right;
  };
  static Prio prio(code::BinOpr op) {
    switch (op) {
      case code::OAdd: case code::OSub: return {10, 10};
      case code::OMul: case code::OMod: case code::ODiv: case code::OIdiv:
        return {11, 11};
      case code::OPow: return {14, 13};
      case code::OBand: return {6, 6};
      case code::OBor: return {4, 4};
      case code::OBxor: return {5, 5};
      case code::OShl: case code::OShr: return {7, 7};
      case code::OConcat: return {9, 8};
      case code::OEq: case code::OLt: case code::OLe: case code::ONe:
      case code::OGt: case code::OGe:
        return {3, 3};
      case code::OAnd: return {2, 2};
      case code::OOr: return {1, 1};
    }
    return {0, 0};
  }
  static BinOp ast_binop(code::BinOpr op) {
    switch (op) {
      case code::OAdd: return BinOp::Add; case code::OSub: return BinOp::Sub;
      case code::OMul: return BinOp::Mul; case code::OMod: return BinOp::Mod;
      case code::OPow: return BinOp::Pow; case code::ODiv: return BinOp::Div;
      case code::OIdiv: return BinOp::Idiv; case code::OBand: return BinOp::Band;
      case code::OBor: return BinOp::Bor; case code::OBxor: return BinOp::Bxor;
      case code::OShl: return BinOp::Shl; case code::OShr: return BinOp::Shr;
      case code::OConcat: return BinOp::Concat; case code::ONe: return BinOp::Ne;
      case code::OEq: return BinOp::Eq; case code::OLt: return BinOp::Lt;
      case code::OLe: return BinOp::Le; case code::OGt: return BinOp::Gt;
      case code::OGe: return BinOp::Ge; case code::OAnd: return BinOp::And;
      case code::OOr: return BinOp::Or;
    }
    return BinOp::Add;
  }
  static UnOp ast_unop(code::UnOpr op) {
    switch (op) {
      case code::UMinus: return UnOp::Minus;
      case code::UBnot: return UnOp::Bnot;
      case code::UNot: return UnOp::Not;
      case code::ULen: return UnOp::Len;
    }
    return UnOp::Not;
  }

  template <class T = Expr>
  T* node(Kind k, std::uint32_t start) {
    auto* p = ar_.make<T>();
    p->kind = k;
    p->span.start = start;
    // 单 token 节点在**还没消费它**的时候就被创建（如 simpleexp 里的字符串字面量
    // 走 node(StrE, end_off())），此时 last_end() 还是上一个 token 的末尾 ⇒ 取
    // max 兜住"空区间"。真正的末尾由随后的 `span.end = last_end()` 覆盖。
    p->span.end = last_end() > start ? last_end() : start;
    return p;
  }

  std::expected<void, SyntaxError> subexpr(int limit, Ex& v) {
    if (!enter_level()) return cstack_overflow();
    const std::uint32_t start = end_off();
    auto uop = getunopr(t());
    if (uop) {
      const std::int64_t ln = line();
      LUA_TRYV(advance());
      LUA_TRYV(subexpr(12, v));  // UNARY_PRIORITY
      code::luaK_prefix(cur(), *uop, v.d, static_cast<int>(ln));
      auto* u = node<ast::UnE>(Kind::Un, start);
      u->op = ast_unop(*uop);
      u->e = v.node;
      u->span.end = last_end();
      v.node = u;
    } else {
      LUA_TRYV(simpleexp(v));
    }
    auto op = getbinopr(t());
    while (op && prio(*op).left > limit) {
      Ex v2;
      const std::int64_t ln = line();
      const BinOp aop = ast_binop(*op);
      LUA_TRYV(advance());
      code::luaK_infix(cur(), *op, v.d);
      LUA_TRYV(subexpr(prio(*op).right, v2));
      code::luaK_posfix(cur(), *op, v.d, v2.d, static_cast<int>(ln));
      auto* b = node<ast::BinE>(Kind::Bin, start);
      b->op = aop;
      b->l = v.node;
      b->r = v2.node;
      b->span.end = last_end();
      v.node = b;
      op = getbinopr(t());
    }
    leave_level();
    return {};
  }

  std::expected<void, SyntaxError> simpleexp(Ex& v) {
    const std::uint32_t start = end_off();
    switch (t()) {
      case lex::TK_FLT: {
        init_exp(v.d, ExpKind::VKFLT, 0);
        v.d.u.nval = lx_.t().n;
        auto* e = node<ast::FltE>(Kind::Flt, start);
        e->v = lx_.t().n;
        LUA_TRYV(advance());
        e->span.end = last_end();
        v.node = e;
        return {};
      }
      case lex::TK_INT: {
        init_exp(v.d, ExpKind::VKINT, 0);
        v.d.u.ival = lx_.t().i;
        auto* e = node<ast::IntE>(Kind::Int, start);
        e->v = lx_.t().i;
        LUA_TRYV(advance());
        e->span.end = last_end();
        v.node = e;
        return {};
      }
      case lex::TK_STRING: {
        const std::string_view sv = ar_.dup(lx_.t().text);
        codestring(v.d, sv);
        auto* e = node<ast::StrE>(Kind::Str, start);
        e->v = sv;
        LUA_TRYV(advance());
        e->span.end = last_end();
        v.node = e;
        return {};
      }
      case lex::TK_NIL:
        init_exp(v.d, ExpKind::VNil, 0);
        LUA_TRYV(advance());
        v.node = node(Kind::Nil, start);
        return {};
      case lex::TK_TRUE:
        init_exp(v.d, ExpKind::VTrue, 0);
        LUA_TRYV(advance());
        v.node = node(Kind::True, start);
        return {};
      case lex::TK_FALSE:
        init_exp(v.d, ExpKind::VFalse, 0);
        LUA_TRYV(advance());
        v.node = node(Kind::False, start);
        return {};
      case lex::TK_DOTS: {
        FuncState& fs = cur();
        if (!proto::is_vararg(*fs.f))
          return serr("cannot use '...' outside a vararg function");
        init_exp(v.d, ExpKind::VVARARG,
                 code::luaK_code_abc(fs, proto::OP_VARARG, 0, fs.f->numparams,
                                     1));
        LUA_TRYV(advance());
        v.node = node(Kind::Vararg, start);
        return {};
      }
      case '{':
        return constructor(v);
      case lex::TK_FUNCTION: {
        // start 用 subexpr 在**消费 function 之前**捕获的偏移：FuncE 的 span 必须
        // 从 `function` 关键字开始，否则 `return <片段>` 重解析不出来（span 自证
        // 的第一版就是在这儿抓到"span 从 '(' 开始"的）。
        LUA_TRYV(advance());
        return body(v, false, static_cast<int>(line()), start);
      }
      default:
        return suffixedexp(v);
    }
  }

  std::expected<void, SyntaxError> primaryexp(Ex& v) {
    const std::uint32_t start = end_off();
    switch (t()) {
      case '(': {
        const std::int64_t ln = line();
        LUA_TRYV(advance());
        LUA_TRYV(subexpr(0, v));
        LUA_TRYV(check_match(')', '(', ln));
        code::luaK_dischargevars(cur(), v.d);
        auto* p = node<ast::ParenE>(Kind::Paren, start);
        p->e = v.node;
        p->span.end = last_end();
        v.node = p;
        return {};
      }
      case lex::TK_NAME: {
        // 参考 singlevar：先消费 NAME 再 buildvar——错误 near 是下一个
        // token（可观测）
        LUA_TRY(name, str_checkname());
        LUA_TRYV(buildvar(name, v.d));
        auto* n = node<ast::NameE>(Kind::Name, start);
        n->name = ar_.dup(name);
        n->span.end = last_end();
        v.node = n;
        return {};
      }
      default:
        return serr("unexpected symbol");
    }
  }

  std::expected<std::string_view, SyntaxError> fieldsel(Ex& v) {
    FuncState& fs = cur();
    const std::uint32_t start = v.node->span.start;
    ExpDesc key;
    code::luaK_exp2anyregup(fs, v.d);
    LUA_TRYV(advance());  // 点或冒号
    // 名字 token 的起点**必须在消费它之前**捕获：早先写的是 str_checkname() 之后
    // 再 end_off()，那已经是下一个 token ⇒ span 变成 [尾,尾) 空区间（span 自证
    // 抓到 3184 处）。A.b 的键存成 StrE（它就是字符串 "b"，与 A["b"] 同义），
    // 但它的**源码文本是个 name** ⇒ 自证器对 StrE 接受 str|name 两种形状。
    const std::uint32_t ks = end_off();
    LUA_TRY(name, str_checkname());
    codestring(key, name);
    code::luaK_indexed(fs, v.d, key);
    auto* k = node<ast::StrE>(Kind::Str, ks);
    k->v = ar_.dup(name);
    k->span.end = last_end();
    auto* x = node<ast::IndexE>(Kind::Index, start);
    x->obj = v.node;
    x->key = k;
    x->span.end = last_end();
    v.node = x;
    return name;
  }

  std::expected<void, SyntaxError> yindex(Ex& out) {
    LUA_TRYV(advance());  // '['
    LUA_TRYV(subexpr(0, out));
    code::luaK_exp2val(cur(), out.d);
    LUA_TRYV(checknext(']'));
    return {};
  }

  std::expected<void, SyntaxError> suffixedexp(Ex& v) {
    FuncState& fs = cur();
    LUA_TRYV(primaryexp(v));
    for (;;) {
      const std::uint32_t start = v.node->span.start;
      switch (t()) {
        case '.':
          LUA_TRYV(fieldsel(v));
          break;
        case '[': {
          code::luaK_exp2anyregup(fs, v.d);
          Ex key;
          LUA_TRYV(yindex(key));
          code::luaK_indexed(fs, v.d, key.d);
          auto* x = node<ast::IndexE>(Kind::Index, start);
          x->obj = v.node;
          x->key = key.node;
          x->span.end = last_end();
          v.node = x;
          break;
        }
        case ':': {
          ExpDesc key;
          LUA_TRYV(advance());
          LUA_TRY(name, str_checkname());
          codestring(key, name);
          code::luaK_self(fs, v.d, key);
          auto* call = node<ast::CallE>(Kind::Call, start);
          call->fn = v.node;
          call->method = ar_.dup(name);
          LUA_TRYV(funcargs(call, v));
          v.node = call;
          break;
        }
        case '(': case lex::TK_STRING: case '{': {
          code::luaK_exp2nextreg(fs, v.d);
          auto* call = node<ast::CallE>(Kind::Call, start);
          call->fn = v.node;
          LUA_TRYV(funcargs(call, v));
          v.node = call;
          break;
        }
        default:
          return {};
      }
    }
  }

  std::expected<void, SyntaxError> funcargs(ast::CallE* call, Ex& v) {
    FuncState& fs = cur();
    ExpDesc args;
    int base, nparams;
    const std::int64_t ln = line();
    switch (t()) {
      case '(': {
        LUA_TRYV(advance());
        if (t() == ')') {
          args.k = ExpKind::VVoid;  // 空参数表
        } else {
          ExplistR r;
          LUA_TRYV(explist(r));
          call->args = r.nodes;
          args = r.last;
          if (code::hasmultret(args.k)) code::luaK_setmultret(fs, args);
        }
        LUA_TRYV(check_match(')', '(', ln));
        break;
      }
      case '{': {
        Ex tab;
        LUA_TRYV(constructor(tab));
        call->args.push(ar_, tab.node);
        args = tab.d;
        break;
      }
      case lex::TK_STRING: {
        const std::string_view sv = ar_.dup(lx_.t().text);
        codestring(args, sv);
        auto* s = node<ast::StrE>(Kind::Str, end_off());
        s->v = sv;
        LUA_TRYV(advance());
        s->span.end = last_end();
        call->args.push(ar_, s);
        break;
      }
      default:
        return serr("function arguments expected");
    }
    assert(v.d.k == ExpKind::VNONRELOC);
    base = v.d.u.info;
    if (code::hasmultret(args.k))
      nparams = code::kMultRet;
    else {
      if (args.k != ExpKind::VVoid) code::luaK_exp2nextreg(fs, args);
      nparams = fs.freereg - (base + 1);
    }
    init_exp(v.d, ExpKind::VCALL,
             code::luaK_code_abc(fs, proto::OP_CALL, base, nparams + 1, 2));
    code::luaK_fixline(fs, static_cast<int>(ln));
    fs.freereg = static_cast<std::uint8_t>(base + 1);
    call->span.end = last_end();
    return {};
  }

  std::expected<int, SyntaxError> explist(ExplistR& r) {
    Ex v;
    LUA_TRYV(subexpr(0, v));
    r.nodes.push(ar_, v.node);
    r.last = v.d;
    int n = 1;
    for (;;) {
      LUA_TRY(c, testnext(','));
      if (!c) break;
      code::luaK_exp2nextreg(cur(), r.last);
      Ex v2;
      LUA_TRYV(subexpr(0, v2));
      r.nodes.push(ar_, v2.node);
      r.last = v2.d;
      n++;
    }
    r.n = n;
    return n;
  }

  // ---------- 构造器（lparser.c 照抄） ----------
  struct ConsControl {
    ExpDesc v;
    ExpDesc* t;
    int nh = 0, na = 0, tostore = 0, maxtostore = 0;
    ast::TableE* tab;  // AST
  };
  static int maxtostore(FuncState& fs) {
    const int numfreeregs = proto::kMaxFstack - fs.freereg;
    if (numfreeregs >= 160) return numfreeregs / 5;
    if (numfreeregs >= 80) return 10;
    return 1;
  }
  void closelistfield(ConsControl& cc) {
    assert(cc.tostore > 0);
    code::luaK_exp2nextreg(cur(), cc.v);
    cc.v.k = ExpKind::VVoid;
    if (cc.tostore >= cc.maxtostore) {
      code::luaK_setlist(cur(), cc.t->u.info, cc.na, cc.tostore);
      cc.na += cc.tostore;
      cc.tostore = 0;
    }
  }
  void lastlistfield(ConsControl& cc) {
    if (cc.tostore == 0) return;
    if (code::hasmultret(cc.v.k)) {
      code::luaK_setmultret(cur(), cc.v);
      code::luaK_setlist(cur(), cc.t->u.info, cc.na, code::kMultRet);
      cc.na--;
    } else {
      if (cc.v.k != ExpKind::VVoid) code::luaK_exp2nextreg(cur(), cc.v);
      code::luaK_setlist(cur(), cc.t->u.info, cc.na, cc.tostore);
    }
    cc.na += cc.tostore;
  }
  std::expected<void, SyntaxError> listfield(ConsControl& cc) {
    Ex v;
    LUA_TRYV(subexpr(0, v));
    cc.tab->list.push(ar_, v.node);
    cc.v = v.d;
    cc.tostore++;
    return {};
  }
  std::expected<void, SyntaxError> recfield(ConsControl& cc) {
    FuncState& fs = cur();
    const std::uint8_t reg = fs.freereg;
    ExpDesc tab, key;
    Expr* knode = nullptr;
    if (t() == lex::TK_NAME) {
      const std::uint32_t ks = end_off();
      LUA_TRY(name, str_checkname());
      codestring(key, name);
      auto* k = node<ast::StrE>(Kind::Str, ks);
      k->v = ar_.dup(name);
      k->span.end = last_end();
      knode = k;
    } else {
      Ex ke;
      LUA_TRYV(yindex(ke));
      key = ke.d;
      knode = ke.node;
    }
    cc.nh++;
    LUA_TRYV(checknext('='));
    tab = *cc.t;
    code::luaK_indexed(fs, tab, key);
    Ex ve;
    LUA_TRYV(subexpr(0, ve));
    code::luaK_storevar(fs, tab, ve.d);
    fs.freereg = reg;
    cc.tab->rec.push(ar_, ast::RecField{knode, ve.node});
    return {};
  }
  std::expected<void, SyntaxError> field(ConsControl& cc) {
    switch (t()) {
      case lex::TK_NAME: {
        LUA_TRY(lk, lx_.peek());
        if (lk != '=') return listfield(cc);
        return recfield(cc);
      }
      case '[':
        return recfield(cc);
      default:
        return listfield(cc);
    }
  }
  std::expected<void, SyntaxError> constructor(Ex& v) {
    FuncState& fs = cur();
    const std::uint32_t start = end_off();
    const std::int64_t ln = line();
    const int pc = code::luaK_code_vabc(fs, proto::OP_NEWTABLE, 0, 0, 0, 0);
    code::luaK_code(fs, 0);  // extra arg 占位
    ConsControl cc;
    cc.tab = node<ast::TableE>(Kind::Table, start);
    cc.t = &v.d;
    init_exp(v.d, ExpKind::VNONRELOC, fs.freereg);  // 表在栈顶
    code::luaK_reserveregs(fs, 1);
    init_exp(cc.v, ExpKind::VVoid, 0);
    LUA_TRYV(checknext('{'));
    cc.maxtostore = maxtostore(fs);
    for (;;) {
      if (t() == '}') break;
      if (cc.v.k != ExpKind::VVoid) closelistfield(cc);
      LUA_TRYV(field(cc));
      code::luaY_checklimit(fs, cc.tostore + cc.na + cc.nh, kMaxCnst,
                            "items in a constructor");
      LUA_TRY(c1, testnext(','));
      bool more = c1;
      if (!more) {
        LUA_TRY(c2, testnext(';'));
        more = c2;
      }
      if (!more) break;
    }
    LUA_TRYV(check_match('}', '{', ln));
    lastlistfield(cc);
    code::luaK_settablesize(fs, pc, v.d.u.info, cc.na, cc.nh);
    cc.tab->span.end = last_end();
    v.node = cc.tab;
    return {};
  }

  // ---------- 函数体（body/parlist 照抄 + AST） ----------
  std::expected<void, SyntaxError> body(Ex& e, bool ismethod, int ln,
                                        std::uint32_t start) {
    Proto* nproto = addprototype();
    nproto->linedefined = ln;
    open_func(nproto);
    auto* fn = node<FuncE>(Kind::Func, start);
    auto* fbody = ar_.make<FuncBody>();
    fn->body = fbody;
    LUA_TRYV(checknext('('));
    if (ismethod) {
      new_localvarliteral("self");
      LUA_TRYV(adjust_localvars(1));
    }
    LUA_TRYV(parlist(fbody));
    LUA_TRYV(checknext(')'));
    LUA_TRY(b, statlist());
    fbody->body = b;
    nproto->lastlinedefined = static_cast<int>(line());
    LUA_TRYV(check_match(lex::TK_END, lex::TK_FUNCTION, ln));
    codeclosure(e.d);
    LUA_TRYV(close_func());
    fn->span.end = last_end();
    e.node = fn;
    return {};
  }
  std::expected<void, SyntaxError> parlist(FuncBody* fbody) {
    FuncState& fs = cur();
    Proto* f = fs.f;
    int nparams = 0;
    bool varargk = false;
    if (t() != ')') {
      for (;;) {
        switch (t()) {
          case lex::TK_NAME: {
            LUA_TRY(name, str_checkname());
            fbody->params.push(ar_, ar_.dup(name));
            new_localvar(name);
            nparams++;
            break;
          }
          case lex::TK_DOTS: {
            varargk = true;
            LUA_TRYV(advance());
            if (t() == lex::TK_NAME) {
              LUA_TRY(name, str_checkname());
              fbody->vararg = VarargKind::Named;
              fbody->vararg_name = ar_.dup(name);
              new_varkind(name, code::kRdkVavar);
            } else {
              fbody->vararg = VarargKind::Hidden;
              new_localvarliteral("(vararg table)");
            }
            break;
          }
          default:
            return serr("<name> or '...' expected");
        }
        if (varargk) break;
        LUA_TRY(comma, testnext(','));
        if (!comma) break;
      }
    }
    LUA_TRYV(adjust_localvars(nparams));
    f->numparams = static_cast<std::uint8_t>(fs.nactvar);
    if (varargk) {
      setvararg();
      LUA_TRYV(adjust_localvars(1));
    }
    code::luaK_reserveregs(fs, fs.nactvar);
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
      if (is_return) break;
    }
    blk->span.end = last_end();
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

  std::expected<Stmt*, SyntaxError> statement();

  std::expected<Stmt*, SyntaxError> dostat(std::int64_t ln) {
    const std::uint32_t start = end_off();
    LUA_TRYV(advance());
    LUA_TRY(b, block());
    LUA_TRYV(check_match(lex::TK_END, lex::TK_DO, ln));
    auto* s = node<ast::DoStmt>(Kind::Do, start);
    s->body = b;
    s->span.end = last_end();
    return s;
  }

  std::expected<int, SyntaxError> cond(Expr** node_out) {
    Ex v;
    LUA_TRYV(subexpr(0, v));
    *node_out = v.node;
    if (v.d.k == ExpKind::VNil) v.d.k = ExpKind::VFalse;
    code::luaK_goiftrue(cur(), v.d);
    return v.d.f;
  }

  std::expected<Stmt*, SyntaxError> ifstat(std::int64_t ln) {
    const std::uint32_t start = end_off();
    auto* s = node<ast::IfStmt>(Kind::If, start);
    int escapelist = code::kNoJump;
    for (;;) {  // test_then_block
      LUA_TRYV(advance());
      Expr* cnode = nullptr;
      LUA_TRY(condtrue, cond(&cnode));
      LUA_TRYV(checknext(lex::TK_THEN));
      LUA_TRY(b, block());
      s->clauses.push(ar_, ast::IfClause{cnode, b});
      if (t() == lex::TK_ELSE || t() == lex::TK_ELSEIF)
        code::luaK_concat(cur(), &escapelist, code::luaK_jump(cur()));
      code::luaK_patchtohere(cur(), condtrue);
      if (t() != lex::TK_ELSEIF) break;
    }
    LUA_TRY(haselse, testnext(lex::TK_ELSE));
    if (haselse) {
      LUA_TRY(eb, block());
      s->elsebody = eb;
    }
    LUA_TRYV(check_match(lex::TK_END, lex::TK_IF, ln));
    code::luaK_patchtohere(cur(), escapelist);
    s->span.end = last_end();
    return s;
  }

  std::expected<Stmt*, SyntaxError> whilestat(std::int64_t ln) {
    const std::uint32_t start = end_off();
    FuncState& fs = cur();
    LUA_TRYV(advance());
    const int whileinit = code::luaK_getlabel(fs);
    Expr* cnode = nullptr;
    LUA_TRY(condexit, cond(&cnode));
    enter_block(1);
    LUA_TRYV(checknext(lex::TK_DO));
    LUA_TRY(b, block());
    code::luaK_jumpto(fs, whileinit);
    LUA_TRYV(check_match(lex::TK_END, lex::TK_WHILE, ln));
    LUA_TRYV(leave_block());
    code::luaK_patchtohere(fs, condexit);
    auto* s = node<ast::WhileStmt>(Kind::While, start);
    s->cond = cnode;
    s->body = b;
    s->span.end = last_end();
    return s;
  }

  std::expected<Stmt*, SyntaxError> repeatstat(std::int64_t ln) {
    const std::uint32_t start = end_off();
    FuncState& fs = cur();
    const int repeat_init = code::luaK_getlabel(fs);
    enter_block(1);  // 循环块
    enter_block(0);  // scope 块
    BlockCnt* bl2 = bl();
    LUA_TRYV(advance());
    LUA_TRY(b, statlist());
    LUA_TRYV(check_match(lex::TK_UNTIL, lex::TK_REPEAT, ln));
    Expr* cnode = nullptr;
    LUA_TRY(condexit, cond(&cnode));
    int exitcond = condexit;
    if (bl2->upval) {
      const int exit = code::luaK_jump(fs);
      code::luaK_patchtohere(fs, exitcond);
      code::luaK_code_abc(fs, proto::OP_CLOSE,
                          code::reglevel(fs, bl2->nactvar), 0, 0);
      exitcond = code::luaK_jump(fs);
      code::luaK_patchtohere(fs, exit);
    }
    code::luaK_patchlist(fs, exitcond, repeat_init);
    LUA_TRYV(leave_block());
    LUA_TRYV(leave_block());
    auto* s = node<ast::RepeatStmt>(Kind::Repeat, start);
    s->body = b;
    s->cond = cnode;
    s->span.end = last_end();
    return s;
  }

  void fixforjump(int pc, int dest, bool back) {
    Instruction* jmp = &cur().f->code[pc];
    int offset = dest - (pc + 1);
    if (back) offset = -offset;
    if (offset > proto::kMaxArgBx)
      code::cg_syntax(lx_, "control structure too long");
    proto::set_bx(*jmp, offset);
  }
  std::expected<BlockStmt*, SyntaxError> forbody(int base, int ln, int nvars,
                                                 int isgen) {
    FuncState& fs = cur();
    LUA_TRYV(checknext(lex::TK_DO));
    const int prep = code::luaK_code_abx(
        fs, isgen ? proto::OP_TFORPREP : proto::OP_FORPREP, base, 0);
    fs.freereg--;  // forprep 弹出一个寄存器
    enter_block(0);
    LUA_TRYV(adjust_localvars(nvars));
    code::luaK_reserveregs(fs, nvars);
    LUA_TRY(b, block());
    LUA_TRYV(leave_block());
    fixforjump(prep, code::luaK_getlabel(fs), false);
    if (isgen) {
      code::luaK_code_abc(fs, proto::OP_TFORCALL, base, 0, nvars);
      code::luaK_fixline(fs, ln);
    }
    const int endfor = code::luaK_code_abx(
        fs, isgen ? proto::OP_TFORLOOP : proto::OP_FORLOOP, base, 0);
    fixforjump(endfor, prep + 1, true);
    code::luaK_fixline(fs, ln);
    return b;
  }

  std::expected<Stmt*, SyntaxError> forstat(std::int64_t ln) {
    const std::uint32_t start = end_off();
    enter_block(1);
    LUA_TRYV(advance());
    LUA_TRY(name, str_checkname());
    Stmt* s = nullptr;
    if (t() == '=') {
      LUA_TRY(f, fornum(name, ln, start));
      s = f;
    } else if (t() == ',' || t() == lex::TK_IN) {
      LUA_TRY(f, forlist(name, start));
      s = f;
    } else {
      return serr("'=' or 'in' expected");
    }
    LUA_TRYV(check_match(lex::TK_END, lex::TK_FOR, ln));
    LUA_TRYV(leave_block());
    s->span.end = last_end();
    return s;
  }
  std::expected<Expr*, SyntaxError> exp1() {  // expr + exp2nextreg
    Ex v;
    LUA_TRYV(subexpr(0, v));
    code::luaK_exp2nextreg(cur(), v.d);
    assert(v.d.k == ExpKind::VNONRELOC);
    return v.node;
  }
  std::expected<Stmt*, SyntaxError> fornum(std::string_view name,
                                           std::int64_t ln,
                                           std::uint32_t start) {
    FuncState& fs = cur();
    const int base = fs.freereg;
    new_localvarliteral("(for state)");
    new_localvarliteral("(for state)");
    new_varkind(name, code::kRdkConst);
    LUA_TRYV(checknext('='));
    LUA_TRY(from, exp1());
    LUA_TRYV(checknext(','));
    LUA_TRY(limit, exp1());
    Expr* step = nullptr;
    LUA_TRY(hasstep, testnext(','));
    if (hasstep) {
      LUA_TRY(e2, exp1());
      step = e2;
    } else {
      code::luaK_int(fs, fs.freereg, 1);
      code::luaK_reserveregs(fs, 1);
    }
    LUA_TRYV(adjust_localvars(2));
    LUA_TRY(b, forbody(base, static_cast<int>(ln), 1, 0));
    auto* s = node<ast::NumForStmt>(Kind::NumFor, start);
    s->name = ar_.dup(name);
    s->from = from;
    s->limit = limit;
    s->step = step;
    s->body = b;
    return s;
  }
  std::expected<Stmt*, SyntaxError> forlist(std::string_view indexname,
                                            std::uint32_t start) {
    FuncState& fs = cur();
    const int base = fs.freereg;
    new_localvarliteral("(for state)");
    new_localvarliteral("(for state)");
    new_localvarliteral("(for state)");
    new_varkind(indexname, code::kRdkConst);
    ast::Vec<std::string_view> names;
    names.push(ar_, ar_.dup(indexname));
    int nvars = 4;
    for (;;) {
      LUA_TRY(c, testnext(','));
      if (!c) break;
      LUA_TRY(n, str_checkname());
      new_localvar(n);
      names.push(ar_, ar_.dup(n));
      nvars++;
    }
    LUA_TRYV(checknext(lex::TK_IN));
    const std::int64_t ln = line();
    ExplistR r;
    LUA_TRY(n, explist(r));
    adjust_assign(4, n, r.last);
    LUA_TRYV(adjust_localvars(3));
    marktobeclosed();
    code::luaK_checkstack(fs, 2);
    LUA_TRY(b, forbody(base, static_cast<int>(ln), nvars - 3, 1));
    auto* s = node<ast::GenForStmt>(Kind::GenFor, start);
    s->names = names;
    s->exprs = r.nodes;
    s->body = b;
    return s;
  }

  std::expected<Stmt*, SyntaxError> retstat() {
    const std::uint32_t start = end_off();
    FuncState& fs = cur();
    LUA_TRYV(advance());  // skip 'return'（参考在 statement 里 next）
    auto* s = node<ast::ReturnStmt>(Kind::Return, start);
    ExpDesc e;
    int nret;
    int first = code::nvarstack(fs);
    if (block_follow(true) || t() == ';') {
      nret = 0;
    } else {
      ExplistR r;
      LUA_TRY(n, explist(r));
      e = r.last;
      s->exprs = r.nodes;
      nret = n;
      if (code::hasmultret(e.k)) {
        code::luaK_setmultret(fs, e);
        if (e.k == ExpKind::VCALL && nret == 1 && !bl()->insidetbc) {
          proto::set_op(fs.f->code[e.u.info], proto::OP_TAILCALL);
          assert(proto::get_a(fs.f->code[e.u.info]) == code::nvarstack(fs));
        }
        nret = code::kMultRet;
      } else {
        if (nret == 1) {
          first = code::luaK_exp2anyreg(fs, e);
        } else {
          code::luaK_exp2nextreg(fs, e);
          assert(nret == fs.freereg - first);
        }
      }
    }
    code::luaK_ret(fs, first, nret);
    LUA_TRYV(testnext(';'));
    s->span.end = last_end();
    return s;
  }

  std::expected<Stmt*, SyntaxError> gotostat(std::int64_t ln) {
    const std::uint32_t start = end_off();
    LUA_TRYV(advance());
    LUA_TRY(name, str_checkname());
    newgotoentry(name, ln);
    auto* s = node<ast::GotoStmt>(Kind::Goto, start);
    s->name = ar_.dup(name);
    s->span.end = last_end();
    return s;
  }

  std::expected<Stmt*, SyntaxError> breakstat(std::int64_t ln) {
    const std::uint32_t start = end_off();
    BlockCnt* target = nullptr;
    for (auto* b = bl(); b != nullptr; b = b->prev)
      if (b->isloop) {
        target = b;
        break;
      }
    if (target == nullptr) return serr("break outside loop");
    target->isloop = 2;
    LUA_TRYV(advance());
    newgotoentry("break", ln);
    auto* s = node<ast::BreakStmt>(Kind::Break, start);
    s->span.end = last_end();
    return s;
  }

  std::expected<Stmt*, SyntaxError> labelstat(std::int64_t ln) {
    const std::uint32_t start = end_off();
    LUA_TRYV(advance());  // 第一个 '::'
    LUA_TRY(name, str_checkname());
    LUA_TRYV(checknext(lex::TK_DBCOLON));  // 第二个 '::'
    while (t() == ';' || t() == lex::TK_DBCOLON) LUA_TRYV(statement());
    LUA_TRYV(checkrepeated(name));
    create_label(name, ln, block_follow(false));
    auto* s = node<ast::LabelStmt>(Kind::Label, start);
    s->name = ar_.dup(name);
    s->span.end = last_end();
    return s;
  }

  // adjust_assign / storevartop / check_conflict（lparser.c 照抄）
  void adjust_assign(int nvars, int nexps, ExpDesc& e) {
    FuncState& fs = cur();
    const int needed = nvars - nexps;
    code::luaK_checkstack(fs, needed);
    if (code::hasmultret(e.k)) {
      int extra = needed + 1;
      if (extra < 0) extra = 0;
      code::luaK_setreturns(fs, e, extra);
    } else {
      if (e.k != ExpKind::VVoid) code::luaK_exp2nextreg(fs, e);
      if (needed > 0) code::luaK_nil(fs, fs.freereg, needed);
    }
    if (needed > 0)
      code::luaK_reserveregs(fs, needed);
    else
      fs.freereg = static_cast<std::uint8_t>(fs.freereg + needed);
  }
  void storevartop(ExpDesc& var) {
    ExpDesc e;
    init_exp(e, ExpKind::VNONRELOC, cur().freereg - 1);
    code::luaK_storevar(cur(), var, e);
  }
  void check_conflict(LHSAssign& lh, ExpDesc& v) {
    FuncState& fs = cur();
    const std::uint8_t extra = fs.freereg;
    int conflict = 0;
    for (LHSAssign* p = &lh; p != nullptr; p = p->prev) {
      if (code::vkisindexed(p->v.k)) {
        if (p->v.k == ExpKind::VINDEXUP) {
          if (v.k == ExpKind::VUPVAL && p->v.u.ind.t == v.u.info) {
            conflict = 1;
            p->v.k = ExpKind::VINDEXSTR;
            p->v.u.ind.t = extra;
          }
        } else {
          if (v.k == ExpKind::VLOCAL && p->v.u.ind.t == v.u.var.ridx) {
            conflict = 1;
            p->v.u.ind.t = extra;
          }
          if (p->v.k == ExpKind::VINDEXED && v.k == ExpKind::VLOCAL &&
              p->v.u.ind.idx == v.u.var.ridx) {
            conflict = 1;
            p->v.u.ind.idx = extra;
          }
        }
      }
    }
    if (conflict) {
      if (v.k == ExpKind::VLOCAL)
        code::luaK_code_abc(fs, proto::OP_MOVE, extra, v.u.var.ridx, 0);
      else
        code::luaK_code_abc(fs, proto::OP_GETUPVAL, extra, v.u.info, 0);
      code::luaK_reserveregs(fs, 1);
    }
  }

  std::expected<Stmt*, SyntaxError> exprstat() {
    const std::uint32_t start = end_off();
    FuncState& fs = cur();
    Ex lh;
    LUA_TRYV(suffixedexp(lh));
    if (t() == '=' || t() == ',') {
      LHSAssign v{nullptr, lh.d, lh.node};
      ast::Vec<Expr*> targets, exprs;
      LUA_TRYV(restassign(v, 1, targets, exprs));
      auto* s = node<ast::AssignStmt>(Kind::Assign, start);
      s->targets = targets;
      s->exprs = exprs;
      s->span.end = last_end();
      return s;
    }
    if (lh.d.k != ExpKind::VCALL) return serr("syntax error");
    proto::set_c(fs.f->code[lh.d.u.info], 1);  // 调用语句丢弃结果
    auto* s = node<ast::ExprStmt>(Kind::ExprStmt, start);
    s->e = lh.node;
    s->span.end = last_end();
    return s;
  }
  std::expected<void, SyntaxError> restassign(LHSAssign& lh, int nvars,
                                              ast::Vec<Expr*>& targets,
                                              ast::Vec<Expr*>& exprs) {
    FuncState& fs = cur();
    if (!code::vkisvar(lh.v.k)) return serr("syntax error");
    LUA_TRYV(check_readonly(lh.v));
    LUA_TRY(comma, testnext(','));
    if (comma) {
      targets.push(ar_, lh.node);
      Ex nv;
      LUA_TRYV(suffixedexp(nv));
      LHSAssign n{&lh, nv.d, nv.node};
      if (!code::vkisindexed(n.v.k)) check_conflict(lh, n.v);
      if (!enter_level()) return cstack_overflow();
      auto r = restassign(n, nvars + 1, targets, exprs);
      leave_level();
      LUA_TRYV(r);
    } else {
      targets.push(ar_, lh.node);
      LUA_TRYV(checknext('='));
      ExplistR r;
      LUA_TRY(n, explist(r));
      exprs = r.nodes;
      if (n != nvars) {
        adjust_assign(nvars, n, r.last);
      } else {
        code::luaK_setoneret(fs, r.last);
        code::luaK_storevar(fs, lh.v, r.last);
        return {};  // 参考 "avoid default"
      }
    }
    storevartop(lh.v);  // default：值数 > 变量数时逐个落栈
    return {};
  }

  // 属性（getvarattribute 照抄；Attr 供 AST）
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
    return static_cast<std::uint8_t>(a == Attr::Const ? code::kGdkConst
                                                      : code::kGdkReg);
  }
  void checktoclose(int level) {
    if (level != -1) {
      marktobeclosed();
      code::luaK_code_abc(cur(), proto::OP_TBC,
                          code::reglevel(cur(), level), 0, 0);
    }
  }

  std::expected<Stmt*, SyntaxError> localstat() {
    const std::uint32_t start = end_off();
    FuncState& fs = cur();
    LUA_TRYV(advance());  // skip 'local'
    // `function` 关键字的偏移：LocalFuncStmt 的 span 从 `local` 起（start），
    // 它的 FuncE 从 `function` 起（fnstart）。两者都不许落在名字上——
    // 转换器要能"整条语句替换"和"整个函数体替换"。
    const std::uint32_t fnstart = end_off();
    LUA_TRY(isfn, testnext(lex::TK_FUNCTION));
    if (isfn) return localfunc(start, fnstart);
    int toclose = -1;
    auto* s = node<ast::LocalStmt>(Kind::Local, start);
    int nvars = 0;
    int vidx = 0;
    LUA_TRY(defattr, getvarattribute(Attr::Reg));
    for (;;) {
      LUA_TRY(name, str_checkname());
      LUA_TRY(attr, getvarattribute(defattr));
      const std::uint8_t kind = attr == Attr::Const   ? code::kRdkConst
                                : attr == Attr::Close ? code::kRdkToClose
                                                      : code::kVdkReg;
      vidx = new_varkind(name, kind);
      if (kind == code::kRdkToClose) {
        if (toclose != -1)
          return semerror("multiple to-be-closed variables in local list");
        toclose = fs.nactvar + nvars;
      }
      s->decls.push(ar_, Decl{ar_.dup(name), attr});
      nvars++;
      LUA_TRY(c, testnext(','));
      if (!c) break;
    }
    ExpDesc e;
    int nexps;
    LUA_TRY(eq, testnext('='));
    if (eq) {
      ExplistR r;
      LUA_TRY(n, explist(r));
      s->init = r.nodes;
      e = r.last;
      nexps = n;
    } else {
      e.k = ExpKind::VVoid;
      nexps = 0;
    }
    VarDesc& var = getlocalvardesc(fs, vidx);
    Constant cv;
    if (nvars == nexps && var.kind == code::kRdkConst &&
        code::luaK_exp2const(fs, e, &cv)) {
      var.val = cv;
      var.kind = code::kRdkCtc;
      LUA_TRYV(adjust_localvars(nvars - 1));
      fs.nactvar++;
    } else {
      adjust_assign(nvars, nexps, e);
      LUA_TRYV(adjust_localvars(nvars));
    }
    checktoclose(toclose);
    s->span.end = last_end();
    return s;
  }

  std::expected<Stmt*, SyntaxError> localfunc(std::uint32_t start,
                                              std::uint32_t fnstart) {
    FuncState& fs = cur();
    LUA_TRY(name, str_checkname());
    const int fvar = fs.nactvar;
    new_localvar(name);
    LUA_TRYV(adjust_localvars(1));  // 先入 scope（可递归）
    Ex b;
    LUA_TRYV(body(b, false, static_cast<int>(line()), fnstart));
    if (auto* lv = localdebuginfo(fs, fvar)) lv->startpc = fs.pc;
    auto* s = node<ast::LocalFuncStmt>(Kind::LocalFunc, start);
    s->name = ar_.dup(name);
    s->fn = static_cast<FuncE*>(b.node);
    s->span.end = last_end();
    return s;
  }

  std::expected<Stmt*, SyntaxError> funcstat(std::int64_t ln) {
    const std::uint32_t start = end_off();
    FuncState& fs = cur();
    LUA_TRYV(advance());
    // funcname -> NAME {fieldsel} [':' NAME]
    ast::Vec<std::string_view> path;
    Ex v;
    LUA_TRY(name, str_checkname());
    LUA_TRYV(buildvar(name, v.d));
    {
      auto* n = node<ast::NameE>(Kind::Name, start);
      n->name = ar_.dup(name);
      n->span.end = last_end();
      v.node = n;
    }
    path.push(ar_, ar_.dup(name));
    bool simple = true;
    while (t() == '.') {
      LUA_TRY(fn, fieldsel(v));
      path.push(ar_, ar_.dup(fn));
      simple = false;
    }
    bool ismethod = false;
    std::string_view method;
    if (t() == ':') {
      LUA_TRY(fn, fieldsel(v));
      ismethod = true;
      method = fn;
      simple = false;
    }
    if (simple) LUA_TRYV(check_readonly(v.d));
    Ex b;
    LUA_TRYV(body(b, ismethod, static_cast<int>(ln), start));
    code::luaK_storevar(fs, v.d, b.d);
    code::luaK_fixline(fs, static_cast<int>(ln));
    auto* s = node<ast::FuncStmt>(Kind::FuncStat, start);
    s->path = path;
    s->ismethod = ismethod;
    s->method = ismethod ? ar_.dup(method) : std::string_view{};
    s->fn = static_cast<FuncE*>(b.node);
    s->span.end = last_end();
    return s;
  }

  // ---------- global 语句（initglobal/checkglobal 照抄） ----------
  std::expected<void, SyntaxError> checkglobal(std::string_view varname,
                                               int ln) {
    ExpDesc var;
    LUA_TRYV(buildglobal(varname, var));
    code::luaK_codecheckglobal(cur(), var, var.u.ind.keystr, ln);
    return {};
  }
  std::expected<void, SyntaxError> initglobal(int nvars, int firstidx, int n,
                                              int ln,
                                              ast::Vec<Expr*>& out) {
    if (n == nvars) {
      ExplistR r;
      LUA_TRY(ne, explist(r));
      adjust_assign(nvars, ne, r.last);
      out = r.nodes;
      return {};
    }
    FuncState& fs = cur();
    const std::string_view varname = getlocalvardesc(fs, firstidx + n).name;
    ExpDesc var;
    LUA_TRYV(buildglobal(varname, var));
    if (!enter_level()) return cstack_overflow();
    LUA_TRYV(initglobal(nvars, firstidx, n + 1, ln, out));
    leave_level();
    LUA_TRYV(checkglobal(varname, ln));
    storevartop(var);
    return {};
  }
  std::expected<void, SyntaxError> globalnames(std::uint8_t defkind,
                                               ast::GlobalStmt* s) {
    FuncState& fs = cur();
    int nvars = 0;
    int lastidx = 0;
    const Attr defattr = defkind == code::kGdkConst ? Attr::Const : Attr::Reg;
    for (;;) {
      LUA_TRY(name, str_checkname());
      // **`getglobalattr` 而不是 `getvarattribute`**：参考的 globalnames 走
      // `getglobalattribute`，它带"global variables cannot be to-be-closed"
      // 这条检查。少了它，`global X<close>` 会被接受（goto.lua:302 的
      // checkerr 期望解析期报 "cannot be"）。
      LUA_TRY(kind, getglobalattr(defattr));
      const Attr attr = kind == code::kGdkConst ? Attr::Const : Attr::Reg;
      lastidx = new_varkind(name, kind);
      s->decls.push(ar_, Decl{ar_.dup(name), attr});
      nvars++;
      LUA_TRY(c, testnext(','));
      if (!c) break;
    }
    LUA_TRY(eq, testnext('='));
    if (eq) {
      LUA_TRYV(initglobal(nvars, lastidx - nvars + 1, 0,
                          static_cast<int>(line()), s->init));
    }
    fs.nactvar = static_cast<int>(fs.nactvar + nvars);
    return {};
  }
  std::expected<Stmt*, SyntaxError> globalstatfunc(std::int64_t ln) {
    const std::uint32_t start = end_off();
    FuncState& fs = cur();
    LUA_TRYV(advance());  // skip 'global'
    LUA_TRY(isfn, testnext(lex::TK_FUNCTION));
    if (isfn) {
      // globalfunc -> GLOBAL FUNCTION NAME body
      LUA_TRY(fname, str_checkname());
      new_varkind(fname, code::kGdkReg);
      fs.nactvar++;
      ExpDesc var;
      LUA_TRYV(buildglobal(fname, var));
      Ex b;
      LUA_TRYV(body(b, false, static_cast<int>(line()), start));
      LUA_TRYV(checkglobal(fname, static_cast<int>(ln)));
      code::luaK_storevar(fs, var, b.d);
      code::luaK_fixline(fs, static_cast<int>(ln));
      auto* s = node<ast::GlobalFuncStmt>(Kind::GlobalFunc, start);
      s->name = ar_.dup(fname);
      s->fn = static_cast<FuncE*>(b.node);
      s->span.end = last_end();
      return s;
    }
    LUA_TRY(defkind, getglobalattr());
    auto* s = node<ast::GlobalStmt>(Kind::Global, start);
    LUA_TRY(star, testnext('*'));
    if (star) {
      new_varkind("", defkind, true);
      fs.nactvar++;
      s->collective = true;
      s->span.end = last_end();
      return s;
    }
    LUA_TRYV(globalnames(defkind, s));
    s->span.end = last_end();
    return s;
  }

  // ---------- 编译入口（mainfunc 照抄） ----------
  std::expected<Chunk*, SyntaxError> parse_chunk_impl() {
    main_proto_ = std::make_unique<Proto>();
    main_proto_->linedefined = -1;  // 方言主 chunk 哨兵
    open_func(main_proto_.get());
    setvararg();  // 主函数恒 vararg
    {
      FuncState& fs = cur();
      const int idx = allocupvalue(fs);
      auto& env = fs.f->upvalues[idx];
      env.instack = 1;
      env.idx = 0;
      env.kind = code::kVdkReg;
      env.name = "_ENV";
    }
    LUA_TRYV(advance());  // luaX_next：读第一个 token
    LUA_TRY(blk, statlist());
    if (t() != lex::TK_EOS) return err_expected(lex::TK_EOS);
    LUA_TRYV(close_func());
    auto* chunk = ar_.make<Chunk>();
    chunk->body = blk;
    return chunk;
  }
};

// （testnext 的条件位置一律先 LUA_TRY 取值——advance 的词法错误只可能
// 来自未闭合长串等，已在 token 消费点暴露，与参考 luaX_next 一致。）
inline std::expected<Stmt*, SyntaxError> Parser::statement() {
  const std::int64_t ln = this->line();
  if (!enter_level()) return cstack_overflow();
  std::expected<Stmt*, SyntaxError> result = static_cast<Stmt*>(nullptr);
  switch (t()) {
    case ';':
      LUA_TRYV(advance());
      break;
    case lex::TK_IF: result = ifstat(ln); break;
    case lex::TK_WHILE: result = whilestat(ln); break;
    case lex::TK_DO: result = dostat(ln); break;
    case lex::TK_FOR: result = forstat(ln); break;
    case lex::TK_REPEAT: result = repeatstat(ln); break;
    case lex::TK_FUNCTION: result = funcstat(ln); break;
    case lex::TK_LOCAL: result = localstat(); break;
    case lex::TK_DBCOLON: result = labelstat(ln); break;
    case lex::TK_RETURN: result = retstat(); break;

    case lex::TK_BREAK: result = breakstat(ln); break;
    case lex::TK_GOTO: result = gotostat(ln); break;
    case lex::TK_NAME:
      if (lx_.t().text == "global") {  // Dialect: D2 compat 上下文识别
        LUA_TRY(lk, lx_.peek());
        if (lk == '<' || lk == lex::TK_NAME || lk == '*' ||
            lk == lex::TK_FUNCTION) {
          result = globalstatfunc(ln);
          break;
        }
      }
      result = exprstat();
      break;
    default: result = exprstat(); break;
  }
  if (result)
    cur().freereg = static_cast<std::uint8_t>(code::nvarstack(cur()));
  leave_level();
  return result;
}

}  // namespace lua::parse
