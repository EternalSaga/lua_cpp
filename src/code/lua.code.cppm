// lcode.c（Lua 5.5.1）的移植（M4b，ADR-0007/0010）：expdesc 状态机、
// FuncState、常量池（kcache 去重语义逐位照抄）、lineinfo、跳转表、
// 常量折叠、MMBIN 伴生指令、luaK_finish 终盘。
//
// 错误通道：codegen 内部用 CodegenError 异常（= 参考 luaX_THROW/longjmp
// 的等价物），在 parse_chunk 边界捕获转 expected，永不逃逸出编译器
// （ADR-0005 注记）。参考三个通道分别对应：
//   * luaX_syntaxerror → lx.syntax_error（带 near）；
//   * luaG_runerror（growaux 溢出）→ 裸消息（line=-1 哨兵，ERRRAW 对端）；
//   * luaK_semerror 在 parser 侧（本模块不产生）。
//
// 与参考的差异（方言）：行号 0-based（lastline 直接来自词法器）；
// linedefined 主 chunk 哨兵 -1（errorlimit 判据）；字符串用 arena
// string_view（interned 语义由词法器保证）；TValue → Constant；
// LUA_FLOORN2I = F2Ieq（默认配置，lvm.h:36）。
module;
#include <cassert>
#include <cmath>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

export module lua.code;

import lua.lex;
import lua.proto;

export namespace lua::code {

using lex::Lexer;
using lex::SyntaxError;
using proto::Constant;
using proto::Instruction;
using proto::Proto;

inline constexpr int kNoJump = -1;
inline constexpr int kNoReg = proto::kNoReg;
inline constexpr int kMultRet = -1;

inline Constant mk_int_c(std::int64_t v) {
  Constant c;
  c.tag = Constant::Int;
  c.i = v;
  return c;
}
inline Constant mk_flt_c(double v) {
  Constant c;
  c.tag = Constant::Flt;
  c.n = v;
  return c;
}

// 编译器内部 longjmp（见文件头注记）
struct CodegenError {
  SyntaxError err;
};
[[noreturn]] inline void cg_syntax(Lexer& lx, std::string msg) {
  throw CodegenError{lx.syntax_error(std::move(msg))};
}
// luaG_runerror 通道（解析期 L->ci 是 C 帧 → 无位置前缀，ERRRAW 对端）
[[noreturn]] inline void cg_run(Lexer& lx, std::string msg) {
  (void)lx;
  SyntaxError e;
  e.line = -1;
  e.body = std::move(msg);
  e.message = e.body;
  throw CodegenError{std::move(e)};
}

// ---------- expdesc（lparser.h 照抄） ----------
enum class ExpKind : std::uint8_t {
  VVoid, VNil, VTrue, VFalse, VK, VKFLT, VKINT, VKSTR,
  VNONRELOC, VLOCAL, VVARGVAR, VGLOBAL, VUPVAL, VCONST,
  VINDEXED, VVARGIND, VINDEXUP, VINDEXI, VINDEXSTR,
  VJMP, VRELOC, VCALL, VVARARG,
};
inline bool vkisvar(ExpKind k) {
  return k >= ExpKind::VLOCAL && k <= ExpKind::VINDEXSTR;
}
inline bool vkisindexed(ExpKind k) {
  return k >= ExpKind::VINDEXED && k <= ExpKind::VINDEXSTR;
}

struct ExpDesc {
  ExpKind k = ExpKind::VVoid;
  union U {
    std::int64_t ival;
    double nval;
    std::string_view strval;
    int info;
    struct {
      std::int16_t idx;
      std::uint8_t t;
      std::uint8_t ro;
      int keystr;
    } ind;
    struct {
      std::uint8_t ridx;
      std::int16_t vidx;
    } var;
    U() : info(0) {}
  } u;
  int t = kNoJump, f = kNoJump;
};
inline bool hasjumps(const ExpDesc& e) { return e.t != e.f; }
inline bool hasmultret(ExpKind k) {
  return k == ExpKind::VCALL || k == ExpKind::VVARARG;
}

// ---------- 变量描述（lparser.h Vardesc；TValue k → Constant） ----------
inline constexpr std::uint8_t kVdkReg = 0, kRdkConst = 1, kRdkVavar = 2,
                              kRdkToClose = 3, kRdkCtc = 4, kGdkReg = 5,
                              kGdkConst = 6;
inline bool varglobal(std::uint8_t kind) { return kind >= kGdkReg; }

struct VarDesc {
  Constant val;              // RDKCTC 的编译期常量值
  std::uint8_t kind = kVdkReg;
  std::uint8_t ridx = 0;
  std::int16_t pidx = 0;     // locvars 下标
  std::string_view name;     // collective（'*'）时为空
  bool collective = false;
};
inline bool varinreg(const VarDesc& v) { return v.kind <= kRdkToClose; }

// ---------- kcache（luaH 表 → 等价映射；去重语义逐位照抄） ----------
struct KKey {
  std::uint8_t tag = 0;  // 0=nil(表自身) 1=false 2=true 3=int 4=float
                         // 5=str 6=零浮点(FuncState 指针)
  std::int64_t i = 0;
  double r = 0;
  std::string_view s;
  bool operator==(const KKey& o) const {
    if (tag != o.tag) return false;
    switch (tag) {
      case 3: return i == o.i;
      case 4: return r == o.r;  // NaN 不可达；±0 走 tag 6
      case 5: return s == o.s;
      default: return true;
    }
  }
};
struct KKeyHash {
  std::size_t operator()(const KKey& k) const {
    std::size_t h = std::size_t(k.tag) * 1315423911u;
    switch (k.tag) {
      case 3: h ^= std::hash<std::int64_t>{}(k.i); break;
      case 4: h ^= std::hash<double>{}(k.r); break;
      case 5: h ^= std::hash<std::string_view>{}(k.s); break;
      default: break;
    }
    return h;
  }
};

// ---------- FuncState（lparser.h 照抄；GC/anchor 字段删除） ----------
struct FuncState {
  Proto* f = nullptr;
  FuncState* prev = nullptr;
  Lexer* lx = nullptr;
  void* bl = nullptr;  // 本函数块链栈顶（parser 的 BlockCnt*；luaK 不触碰）
  std::vector<VarDesc>* actvar = nullptr;  // 全函数共享（dyd->actvar）
  std::unordered_map<KKey, int, KKeyHash> kcache;
  int firstlocal = 0;   // actvar 基址
  int firstlabel = 0;   // dyd->label 基址
  int pc = 0, lasttarget = 0, previousline = 0, nk = 0, np = 0;
  int nabslineinfo = 0, ndebugvars = 0;
  int nactvar = 0;
  int nups = 0;
  std::uint8_t freereg = 0, iwthabs = 0, needclose = 0;
};

// ---------- 算术（luaV_flttointeger/luaO_rawarith 照抄，lvm.c/lobject.c） ----------
enum ArithOp {
  AAdd, ASub, AMul, AMod, APow, ADiv, AIdiv,
  ABand, ABor, ABxor, AShl, AShr, AUnm, ABnot
};

inline bool flt_to_int_eq(double n, std::int64_t* p) {  // F2Ieq
  const double f = std::floor(n);
  if (n != f) return false;
  // lua_numbertointeger：[-2^63, 2^63) 半开区间
  constexpr double kMin = -9223372036854775808.0;
  if (!(n >= kMin && n < -kMin)) return false;
  *p = static_cast<std::int64_t>(n);
  return true;
}
inline std::int64_t iwrap(std::uint64_t x) {  // intop：回绕语义
  return static_cast<std::int64_t>(x);
}
inline std::int64_t int_arith(int op, std::int64_t v1, std::int64_t v2) {
  switch (op) {
    case AAdd: return iwrap(std::uint64_t(v1) + std::uint64_t(v2));
    case ASub: return iwrap(std::uint64_t(v1) - std::uint64_t(v2));
    case AMul: return iwrap(std::uint64_t(v1) * std::uint64_t(v2));
    case AMod:
      if (v2 == -1) return 0;  // 0x8000..0 % -1 == 0（除零由 validop 挡）
      {
        const std::int64_t r = v1 % v2;
        return (r != 0 && (r ^ v2) < 0) ? iwrap(std::uint64_t(r) + std::uint64_t(v2)) : r;
      }
    case AIdiv:
      if (v2 == -1) return iwrap(0 - std::uint64_t(v1));
      {
        const std::int64_t q = v1 / v2;
        return ((v1 ^ v2) < 0 && v1 % v2 != 0) ? iwrap(std::uint64_t(q) - 1) : q;
      }
    case ABand: return v1 & v2;
    case ABor: return v1 | v2;
    case ABxor: return v1 ^ v2;
    case AShl:
    case AShr: {
      // intop：操作数先转无符号（逻辑移位语义，llimits.h）
      const std::int64_t y = op == AShl ? v2 : iwrap(0 - std::uint64_t(v2));
      const std::uint64_t xu = static_cast<std::uint64_t>(v1);
      if (y < 0) return y <= -64 ? 0 : iwrap(xu >> -y);
      return y >= 64 ? 0 : iwrap(xu << y);
    }
    case AUnm: return iwrap(0 - std::uint64_t(v1));
    case ABnot: return ~v1;
    default: assert(false); return 0;
  }
}
inline double num_modf(double m, double n) {
  double r = std::fmod(m, n);
  if ((r > 0) ? (n < 0) : (r < 0 && n > 0)) r += n;
  return r;
}
inline double num_arith(int op, double v1, double v2) {
  switch (op) {
    case AAdd: return v1 + v2;
    case ASub: return v1 - v2;
    case AMul: return v1 * v2;
    case ADiv: return v1 / v2;
    case APow: return v2 == 2 ? v1 * v1 : std::pow(v1, v2);
    case AIdiv: return std::floor(v1 / v2);
    case AUnm: return -v1;
    case AMod: return num_modf(v1, v2);
    default: assert(false); return 0;
  }
}
// luaO_rawarith（折叠所需子集）：false = 不可原始求值
inline bool raw_arith(int op, const Constant& p1, const Constant& p2,
                      Constant& res) {
  auto to_int_ns = [](const Constant& c, std::int64_t* p) {  // LUA_FLOORN2I=F2Ieq
    if (c.tag == Constant::Flt) return flt_to_int_eq(c.n, p);
    if (c.tag == Constant::Int) { *p = c.i; return true; }
    return false;
  };
  auto to_num = [](const Constant& c, double* p) {
    if (c.tag == Constant::Flt) { *p = c.n; return true; }
    if (c.tag == Constant::Int) { *p = static_cast<double>(c.i); return true; }
    return false;
  };
  switch (op) {
    case ABand: case ABor: case ABxor: case AShl: case AShr: case ABnot: {
      std::int64_t i1 = 0, i2 = 0;
      if (to_int_ns(p1, &i1) && to_int_ns(p2, &i2)) {
        res = mk_int_c(int_arith(op, i1, i2));
        return true;
      }
      return false;
    }
    case ADiv: case APow: {
      double n1 = 0, n2 = 0;
      if (to_num(p1, &n1) && to_num(p2, &n2)) {
        res = mk_flt_c(num_arith(op, n1, n2));
        return true;
      }
      return false;
    }
    default: {
      double n1 = 0, n2 = 0;
      if (p1.tag == Constant::Int && p2.tag == Constant::Int) {
        res = mk_int_c(int_arith(op, p1.i, p2.i));
        return true;
      }
      if (to_num(p1, &n1) && to_num(p2, &n2)) {
        res = mk_flt_c(num_arith(op, n1, n2));
        return true;
      }
      return false;
    }
  }
}

inline std::uint8_t ceil_log2(unsigned x) {  // luaO_ceillog2（lobject.c）
  static const std::uint8_t log_2[256] = {
      0, 1, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 4, 4, 4, 4, 5, 5, 5, 5, 5, 5, 5, 5,
      5, 5, 5, 5, 5, 5, 5, 5, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6,
      6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 6, 7, 7, 7, 7, 7, 7, 7, 7,
      7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
      7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7, 7,
      7, 7, 7, 7, 7, 7, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8,
      8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8,
      8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8,
      8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8,
      8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8, 8,
      8, 8, 8, 8, 8, 8, 8, 8};
  int l = 0;
  x--;
  while (x >= 256) { l += 8; x >>= 8; }
  return static_cast<std::uint8_t>(l + log_2[x]);
}

inline bool const_equal(const Constant& a, const Constant& b) {  // rawequalobj 子集
  if (a.tag != b.tag) return false;
  switch (a.tag) {
    case Constant::Int: return a.i == b.i;
    case Constant::Flt: return a.n == b.n;
    case Constant::Str: return a.s == b.s;
    default: return true;
  }
}

// ---------- 前向 ----------
inline int luaK_jump(FuncState& fs);
inline void luaK_patchlist(FuncState& fs, int list, int target);
inline int luaK_getlabel(FuncState& fs);
inline void luaK_patchtohere(FuncState& fs, int list);
inline void luaK_concat(FuncState& fs, int* l1, int l2);
inline void luaK_nil(FuncState& fs, int from, int n);
inline void luaK_fixline(FuncState& fs, int line);
inline int condjump(FuncState& fs, int op, int a, int b, int c, int k);
inline void luaK_setoneret(FuncState& fs, ExpDesc& e);
inline void luaK_vapar2local(FuncState& fs, ExpDesc& var);
inline void luaK_dischargevars(FuncState& fs, ExpDesc& e);
inline int luaK_exp2anyreg(FuncState& fs, ExpDesc& e);
inline void luaK_exp2nextreg(FuncState& fs, ExpDesc& e);
inline bool luaK_exp2k(FuncState& fs, ExpDesc& e);
inline bool exp2rk(FuncState& fs, ExpDesc& e);
inline void discharge2anyreg(FuncState& fs, ExpDesc& e);
inline void exp2reg(FuncState& fs, ExpDesc& e, int reg);
inline Instruction* getjumpcontrol(FuncState& fs, int pc);
inline int getjump(FuncState& fs, int pc);

// ---------- 行号（lcode.c:305-360 照抄） ----------
inline constexpr int kLimLineDiff = 0x80;
inline constexpr std::int8_t kAbsLineInfo = proto::kAbsLineInfo;
inline constexpr int kMaxIwthAbs = 128;  // MAXIWTHABS（ldebug.h）

inline void savelineinfo(FuncState& fs, int line) {
  const int linedif = line - fs.previousline;
  const int pc = fs.pc - 1;  // 最后一条已编码指令
  if (std::abs(linedif) >= kLimLineDiff || fs.iwthabs++ >= kMaxIwthAbs) {
    fs.f->abslineinfo.resize(static_cast<std::size_t>(fs.nabslineinfo + 1));
    fs.f->abslineinfo[fs.nabslineinfo].pc = pc;
    fs.f->abslineinfo[fs.nabslineinfo++].line = line;
    fs.iwthabs = 1;
    fs.f->lineinfo.resize(static_cast<std::size_t>(fs.pc));
    fs.f->lineinfo[pc] = kAbsLineInfo;
    fs.previousline = line;
    return;
  }
  fs.f->lineinfo.resize(static_cast<std::size_t>(fs.pc));
  fs.f->lineinfo[pc] = static_cast<std::int8_t>(linedif);
  fs.previousline = line;
}
inline void removelastlineinfo(FuncState& fs) {
  const int pc = fs.pc - 1;
  if (fs.f->lineinfo[pc] != kAbsLineInfo) {
    fs.previousline -= fs.f->lineinfo[pc];
    fs.iwthabs--;
  } else {
    assert(fs.f->abslineinfo[fs.nabslineinfo - 1].pc == pc);
    fs.nabslineinfo--;
    fs.iwthabs = kMaxIwthAbs + 1;  // 强制下一条也用绝对行号
  }
}
inline void removelastinstruction(FuncState& fs) {
  removelastlineinfo(fs);
  fs.pc--;
}

// ---------- 指令发射 ----------
inline int luaK_code(FuncState& fs, Instruction i) {
  fs.f->code.resize(static_cast<std::size_t>(fs.pc + 1));
  fs.f->code[fs.pc++] = i;
  savelineinfo(fs, static_cast<int>(fs.lx->last_line()));
  return fs.pc - 1;
}
inline int luaK_code_abc(FuncState& fs, int o, int a, int b, int c, int k = 0) {
  assert(proto::op_mode(o) == proto::OpMode::iABC);
  assert(a <= proto::kMaxArgA && b <= proto::kMaxArgB &&
         c <= proto::kMaxArgC && (k & ~1) == 0);
  return luaK_code(fs, proto::create_abc(o, a, b, c, k));
}
inline int luaK_code_vabc(FuncState& fs, int o, int a, int b, int c, int k) {
  assert(proto::op_mode(o) == proto::OpMode::ivABC);
  assert(a <= proto::kMaxArgA && b <= proto::kMaxArgVB &&
         c <= proto::kMaxArgVC && (k & ~1) == 0);
  return luaK_code(fs, proto::create_vabc(o, a, b, c, k));
}
inline int luaK_code_abx(FuncState& fs, int o, int a, int bc) {
  assert(proto::op_mode(o) == proto::OpMode::iABx);
  assert(a <= proto::kMaxArgA && bc <= proto::kMaxArgBx);
  return luaK_code(fs, proto::create_abx(o, a, bc));
}
inline int code_asbx(FuncState& fs, int o, int a, int bc) {
  const int b = bc + proto::kOffsetSbX;
  assert(proto::op_mode(o) == proto::OpMode::iAsBx);
  assert(a <= proto::kMaxArgA && b <= proto::kMaxArgBx);
  return luaK_code(fs, proto::create_abx(o, a, b));
}
inline int codes_j(FuncState& fs, int o, int sj, int k) {
  const int j = sj + proto::kOffsetSj;
  assert(proto::op_mode(o) == proto::OpMode::isJ);
  assert(j <= proto::kMaxArgSj && (k & ~1) == 0);
  return luaK_code(fs, proto::create_sj(o, sj, k));
}
inline int codeextraarg(FuncState& fs, int a) {
  assert(a <= proto::kMaxArgAx);
  return luaK_code(fs, proto::create_ax(proto::OP_EXTRAARG, a));
}
inline int luaK_codek(FuncState& fs, int reg, int k) {
  if (k <= proto::kMaxArgBx) return luaK_code_abx(fs, proto::OP_LOADK, reg, k);
  const int p = luaK_code_abx(fs, proto::OP_LOADKX, reg, 0);
  codeextraarg(fs, k);
  return p;
}

// ---------- 寄存器堆与限额 ----------
inline int reglevel(const FuncState& fs, int nvar) {
  while (nvar-- > 0) {
    const VarDesc& vd = (*fs.actvar)[fs.firstlocal + nvar];
    if (varinreg(vd)) return vd.ridx + 1;
  }
  return 0;
}
inline int nvarstack(const FuncState& fs) { return reglevel(fs, fs.nactvar); }

inline void luaY_checklimit(FuncState& fs, int v, int l, std::string_view what) {
  if (v > l) {
    const int line = fs.f->linedefined;
    const std::string where =
        line == -1  // 方言主 chunk 哨兵（参考 == 0）
            ? "main function"
            : "function at line " + std::to_string(line);
    cg_syntax(*fs.lx, "too many " + std::string(what) + " (limit is " +
                          std::to_string(l) + ") in " + where);
  }
}
inline void luaK_checkstack(FuncState& fs, int n) {
  const int newstack = fs.freereg + n;
  if (newstack > fs.f->maxstacksize) {
    luaY_checklimit(fs, newstack, proto::kMaxFstack, "registers");
    fs.f->maxstacksize = static_cast<std::uint8_t>(newstack);
  }
}
inline void luaK_reserveregs(FuncState& fs, int n) {
  luaK_checkstack(fs, n);
  fs.freereg = static_cast<std::uint8_t>(fs.freereg + n);
}
inline void freereg(FuncState& fs, int reg) {
  if (reg >= nvarstack(fs)) {
    fs.freereg--;
    assert(reg == fs.freereg);
  }
}
inline void freeregs(FuncState& fs, int r1, int r2) {
  if (r1 > r2) {
    freereg(fs, r1);
    freereg(fs, r2);
  } else {
    freereg(fs, r2);
    freereg(fs, r1);
  }
}
inline void freeexp(FuncState& fs, ExpDesc& e) {
  if (e.k == ExpKind::VNONRELOC) freereg(fs, e.u.info);
}
inline void freeexps(FuncState& fs, ExpDesc& e1, ExpDesc& e2) {
  const int r1 = e1.k == ExpKind::VNONRELOC ? e1.u.info : -1;
  const int r2 = e2.k == ExpKind::VNONRELOC ? e2.u.info : -1;
  freeregs(fs, r1, r2);
}

// ---------- 常量池（k2proto/stringK/... 照抄） ----------
inline int addk(FuncState& fs, const Constant& v) {
  const int k = fs.nk;
  if (k >= proto::kMaxArgAx)
    cg_run(*fs.lx, "too many constants (limit is " +
                       std::to_string(proto::kMaxArgAx) + ")");
  fs.f->k.resize(static_cast<std::size_t>(k + 1));
  fs.f->k[k] = v;
  fs.nk++;
  return k;
}
inline int k2proto(FuncState& fs, const KKey& key, const Constant& v) {
  if (const auto it = fs.kcache.find(key); it != fs.kcache.end())
    return it->second;
  const int k = addk(fs, v);
  fs.kcache[key] = k;
  return k;
}
inline int string_k(FuncState& fs, std::string_view s) {
  Constant o;
  o.tag = Constant::Str;
  o.s = s;
  return k2proto(fs, KKey{.tag = 5, .s = s}, o);
}
inline int int_k(FuncState& fs, std::int64_t n) {
  return k2proto(fs, KKey{.tag = 3, .i = n}, mk_int_c(n));
}
inline int number_k(FuncState& fs, double r) {
  const Constant o = mk_flt_c(r);
  if (r == 0) return k2proto(fs, KKey{.tag = 6}, o);  // ±0：fs 指针做键
  const double q = std::ldexp(1.0, -52);
  const double k = r * (1 + q);
  std::int64_t ik;
  if (!flt_to_int_eq(k, &ik)) {  // 键不是整数值？
    const int n = k2proto(fs, KKey{.tag = 4, .r = k}, o);
    if (const_equal(fs.f->k[n], o)) return n;  // 值正确？
  }
  return addk(fs, o);  // 键仍是整数或有碰撞：不复用，直接新增
}
inline int bool_f(FuncState& fs) {
  Constant o;
  o.tag = Constant::False;
  return k2proto(fs, KKey{.tag = 1}, o);
}
inline int bool_t(FuncState& fs) {
  Constant o;
  o.tag = Constant::True;
  return k2proto(fs, KKey{.tag = 2}, o);
}
inline int nil_k(FuncState& fs) {
  Constant o;
  return k2proto(fs, KKey{.tag = 0}, o);
}

inline bool fits_c(std::int64_t i) {  // sC 可编码（无溢出风险版）
  return static_cast<std::uint64_t>(i) + proto::kOffsetSc <=
         static_cast<std::uint64_t>(proto::kMaxArgC);
}
inline bool fits_bx(std::int64_t i) {
  return -proto::kOffsetSbX <= i && i <= proto::kMaxArgBx - proto::kOffsetSbX;
}
inline void luaK_int(FuncState& fs, int reg, std::int64_t i) {
  if (fits_bx(i))
    code_asbx(fs, proto::OP_LOADI, reg, static_cast<int>(i));
  else
    luaK_codek(fs, reg, int_k(fs, i));
}
inline void luaK_float(FuncState& fs, int reg, double f) {
  std::int64_t fi;
  if (flt_to_int_eq(f, &fi) && fits_bx(fi))
    code_asbx(fs, proto::OP_LOADF, reg, static_cast<int>(fi));
  else
    luaK_codek(fs, reg, number_k(fs, f));
}

// ---------- 跳转表 ----------
inline int getjump(FuncState& fs, int pc) {
  const int offset = proto::get_sj(fs.f->code[pc]);
  return offset == kNoJump ? kNoJump : (pc + 1) + offset;
}
inline void fixjump(FuncState& fs, int pc, int dest) {
  Instruction* jmp = &fs.f->code[pc];
  const int offset = dest - (pc + 1);
  assert(dest != kNoJump);
  if (!(-proto::kOffsetSj <= offset &&
        offset <= proto::kMaxArgSj - proto::kOffsetSj))
    cg_syntax(*fs.lx, "control structure too long");
  assert(proto::get_op(*jmp) == proto::OP_JMP);
  proto::set_sj(*jmp, offset);
}
inline void luaK_concat(FuncState& fs, int* l1, int l2) {
  if (l2 == kNoJump) return;
  if (*l1 == kNoJump)
    *l1 = l2;
  else {
    int list = *l1, next;
    while ((next = getjump(fs, list)) != kNoJump) list = next;
    fixjump(fs, list, l2);
  }
}
inline int luaK_jump(FuncState& fs) { return codes_j(fs, proto::OP_JMP, kNoJump, 0); }
inline void luaK_jumpto(FuncState& fs, int t) {
  luaK_patchlist(fs, luaK_jump(fs), t);
}
inline void luaK_ret(FuncState& fs, int first, int nret) {
  int op;
  switch (nret) {
    case 0: op = proto::OP_RETURN0; break;
    case 1: op = proto::OP_RETURN1; break;
    default: op = proto::OP_RETURN; break;
  }
  luaY_checklimit(fs, nret + 1, proto::kMaxArgB, "returns");
  luaK_code_abc(fs, op, first, nret + 1, 0);
}
inline int condjump(FuncState& fs, int op, int a, int b, int c, int k) {
  luaK_code_abc(fs, op, a, b, c, k);
  return luaK_jump(fs);
}
inline int luaK_getlabel(FuncState& fs) {
  fs.lasttarget = fs.pc;
  return fs.pc;
}
inline Instruction* getjumpcontrol(FuncState& fs, int pc) {
  Instruction* pi = &fs.f->code[pc];
  if (pc >= 1 && proto::op_test(proto::get_op(*(pi - 1)))) return pi - 1;
  return pi;
}
inline int patchtestreg(FuncState& fs, int node, int reg) {
  Instruction* i = getjumpcontrol(fs, node);
  if (proto::get_op(*i) != proto::OP_TESTSET) return 0;
  if (reg != kNoReg && reg != proto::get_b(*i))
    proto::set_a(*i, reg);
  else
    *i = proto::create_abc(proto::OP_TEST, proto::get_b(*i), 0, 0,
                           proto::get_k(*i));
  return 1;
}
inline void removevalues(FuncState& fs, int list) {
  for (; list != kNoJump; list = getjump(fs, list))
    patchtestreg(fs, list, kNoReg);
}
inline void patchlistaux(FuncState& fs, int list, int vtarget, int reg,
                         int dtarget) {
  while (list != kNoJump) {
    const int next = getjump(fs, list);
    if (patchtestreg(fs, list, reg))
      fixjump(fs, list, vtarget);
    else
      fixjump(fs, list, dtarget);
    list = next;
  }
}
inline void luaK_patchlist(FuncState& fs, int list, int target) {
  assert(target <= fs.pc);
  patchlistaux(fs, list, target, kNoReg, target);
}
inline void luaK_patchtohere(FuncState& fs, int list) {
  const int hr = luaK_getlabel(fs);
  luaK_patchlist(fs, list, hr);
}

// ---------- 表达式状态转换 ----------
inline void luaK_setreturns(FuncState& fs, ExpDesc& e, int nresults) {
  Instruction* pc = &fs.f->code[e.u.info];
  luaY_checklimit(fs, nresults + 1, proto::kMaxArgC, "multiple results");
  if (e.k == ExpKind::VCALL)
    proto::set_c(*pc, nresults + 1);
  else {
    assert(e.k == ExpKind::VVARARG);
    proto::set_c(*pc, nresults + 1);
    proto::set_a(*pc, fs.freereg);
    luaK_reserveregs(fs, 1);
  }
}
inline void luaK_setmultret(FuncState& fs, ExpDesc& e) {
  luaK_setreturns(fs, e, kMultRet);
}
inline void luaK_setoneret(FuncState& fs, ExpDesc& e) {
  if (e.k == ExpKind::VCALL) {
    assert(proto::get_c(fs.f->code[e.u.info]) == 2);
    e.k = ExpKind::VNONRELOC;
    e.u.info = proto::get_a(fs.f->code[e.u.info]);
  } else if (e.k == ExpKind::VVARARG) {
    proto::set_c(fs.f->code[e.u.info], 2);
    e.k = ExpKind::VRELOC;
  }
}
inline void luaK_vapar2local(FuncState& fs, ExpDesc& var) {
  fs.f->flag |= proto::kPfVaTab;  // needvatab
  var.k = ExpKind::VLOCAL;
}

inline void const2exp(const Constant& v, ExpDesc& e) {
  switch (v.tag) {
    case Constant::Int: e.k = ExpKind::VKINT; e.u.ival = v.i; break;
    case Constant::Flt: e.k = ExpKind::VKFLT; e.u.nval = v.n; break;
    case Constant::False: e.k = ExpKind::VFalse; break;
    case Constant::True: e.k = ExpKind::VTrue; break;
    case Constant::Nil: e.k = ExpKind::VNil; break;
    case Constant::Str: e.k = ExpKind::VKSTR; e.u.strval = v.s; break;
  }
}
inline const Constant& const2val(FuncState& fs, const ExpDesc& e) {
  assert(e.k == ExpKind::VCONST);
  return (*fs.actvar)[e.u.info].val;
}
inline bool tonumeral(const ExpDesc& e, Constant* v) {
  if (hasjumps(e)) return false;
  if (e.k == ExpKind::VKINT) {
    if (v) *v = mk_int_c(e.u.ival);
    return true;
  }
  if (e.k == ExpKind::VKFLT) {
    if (v) *v = mk_flt_c(e.u.nval);
    return true;
  }
  return false;
}
inline bool luaK_exp2const(FuncState& fs, const ExpDesc& e, Constant* v) {
  if (hasjumps(e)) return false;
  switch (e.k) {
    case ExpKind::VFalse: v->tag = Constant::False; return true;
    case ExpKind::VTrue: v->tag = Constant::True; return true;
    case ExpKind::VNil: v->tag = Constant::Nil; return true;
    case ExpKind::VKSTR:
      v->tag = Constant::Str;
      v->s = e.u.strval;
      return true;
    case ExpKind::VCONST: *v = const2val(fs, e); return true;
    default: return tonumeral(e, v);
  }
}

inline void luaK_dischargevars(FuncState& fs, ExpDesc& e) {
  switch (e.k) {
    case ExpKind::VCONST: const2exp(const2val(fs, e), e); break;
    case ExpKind::VVARGVAR:
      luaK_vapar2local(fs, e);
      [[fallthrough]];
    case ExpKind::VLOCAL: {
      const int temp = e.u.var.ridx;
      e.u.info = temp;
      e.k = ExpKind::VNONRELOC;
      break;
    }
    case ExpKind::VUPVAL:
      e.u.info = luaK_code_abc(fs, proto::OP_GETUPVAL, 0, e.u.info, 0);
      e.k = ExpKind::VRELOC;
      break;
    case ExpKind::VINDEXUP:
      e.u.info =
          luaK_code_abc(fs, proto::OP_GETTABUP, 0, e.u.ind.t, e.u.ind.idx);
      e.k = ExpKind::VRELOC;
      break;
    case ExpKind::VINDEXI: {
      freereg(fs, e.u.ind.t);
      e.u.info = luaK_code_abc(fs, proto::OP_GETI, 0, e.u.ind.t, e.u.ind.idx);
      e.k = ExpKind::VRELOC;
      break;
    }
    case ExpKind::VINDEXSTR: {
      freereg(fs, e.u.ind.t);
      e.u.info =
          luaK_code_abc(fs, proto::OP_GETFIELD, 0, e.u.ind.t, e.u.ind.idx);
      e.k = ExpKind::VRELOC;
      break;
    }
    case ExpKind::VINDEXED: {
      freeregs(fs, e.u.ind.t, e.u.ind.idx);
      e.u.info =
          luaK_code_abc(fs, proto::OP_GETTABLE, 0, e.u.ind.t, e.u.ind.idx);
      e.k = ExpKind::VRELOC;
      break;
    }
    case ExpKind::VVARGIND: {
      freeregs(fs, e.u.ind.t, e.u.ind.idx);
      e.u.info = luaK_code_abc(fs, proto::OP_GETVARG, 0, e.u.ind.t, e.u.ind.idx);
      e.k = ExpKind::VRELOC;
      break;
    }
    case ExpKind::VVARARG:
    case ExpKind::VCALL:
      luaK_setoneret(fs, e);
      break;
    default: break;
  }
}

inline void discharge2reg(FuncState& fs, ExpDesc& e, int reg) {
  luaK_dischargevars(fs, e);
  switch (e.k) {
    case ExpKind::VNil: luaK_nil(fs, reg, 1); break;
    case ExpKind::VFalse:
      luaK_code_abc(fs, proto::OP_LOADFALSE, reg, 0, 0);
      break;
    case ExpKind::VTrue:
      luaK_code_abc(fs, proto::OP_LOADTRUE, reg, 0, 0);
      break;
    case ExpKind::VKSTR:
      e.u.info = string_k(fs, e.u.strval);
      [[fallthrough]];
    case ExpKind::VK: luaK_codek(fs, reg, e.u.info); break;
    case ExpKind::VKFLT: luaK_float(fs, reg, e.u.nval); break;
    case ExpKind::VKINT: luaK_int(fs, reg, e.u.ival); break;
    case ExpKind::VRELOC:
      proto::set_a(fs.f->code[e.u.info], reg);
      break;
    case ExpKind::VNONRELOC:
      if (reg != e.u.info) luaK_code_abc(fs, proto::OP_MOVE, reg, e.u.info, 0);
      break;
    default:
      assert(e.k == ExpKind::VJMP);
      return;
  }
  e.u.info = reg;
  e.k = ExpKind::VNONRELOC;
}
inline void discharge2anyreg(FuncState& fs, ExpDesc& e) {
  if (e.k != ExpKind::VNONRELOC) {
    luaK_reserveregs(fs, 1);
    discharge2reg(fs, e, fs.freereg - 1);
  }
}
inline int code_loadbool(FuncState& fs, int a, int op) {
  luaK_getlabel(fs);
  return luaK_code_abc(fs, op, a, 0, 0);
}
inline int need_value(FuncState& fs, int list) {
  for (; list != kNoJump; list = getjump(fs, list))
    if (proto::get_op(*getjumpcontrol(fs, list)) != proto::OP_TESTSET) return 1;
  return 0;
}
inline void exp2reg(FuncState& fs, ExpDesc& e, int reg) {
  discharge2reg(fs, e, reg);
  if (e.k == ExpKind::VJMP) luaK_concat(fs, &e.t, e.u.info);
  if (hasjumps(e)) {
    int final, p_f = kNoJump, p_t = kNoJump;
    if (need_value(fs, e.t) || need_value(fs, e.f)) {
      const int fj = e.k == ExpKind::VJMP ? kNoJump : luaK_jump(fs);
      p_f = code_loadbool(fs, reg, proto::OP_LFALSESKIP);
      p_t = code_loadbool(fs, reg, proto::OP_LOADTRUE);
      luaK_patchtohere(fs, fj);
    }
    final = luaK_getlabel(fs);
    patchlistaux(fs, e.f, final, reg, p_f);
    patchlistaux(fs, e.t, final, reg, p_t);
  }
  e.f = e.t = kNoJump;
  e.u.info = reg;
  e.k = ExpKind::VNONRELOC;
}
inline void luaK_exp2nextreg(FuncState& fs, ExpDesc& e) {
  luaK_dischargevars(fs, e);
  freeexp(fs, e);
  luaK_reserveregs(fs, 1);
  exp2reg(fs, e, fs.freereg - 1);
}
inline int luaK_exp2anyreg(FuncState& fs, ExpDesc& e) {
  luaK_dischargevars(fs, e);
  if (e.k == ExpKind::VNONRELOC) {
    if (!hasjumps(e)) return e.u.info;
    if (e.u.info >= nvarstack(fs)) {
      exp2reg(fs, e, e.u.info);
      return e.u.info;
    }
  }
  luaK_exp2nextreg(fs, e);
  return e.u.info;
}
inline void luaK_exp2anyregup(FuncState& fs, ExpDesc& e) {
  if ((e.k != ExpKind::VUPVAL && e.k != ExpKind::VVARGVAR) || hasjumps(e))
    luaK_exp2anyreg(fs, e);
}
inline void luaK_exp2val(FuncState& fs, ExpDesc& e) {
  if (e.k == ExpKind::VJMP || hasjumps(e))
    luaK_exp2anyreg(fs, e);
  else
    luaK_dischargevars(fs, e);
}
inline bool luaK_exp2k(FuncState& fs, ExpDesc& e) {
  if (!hasjumps(e)) {
    int info;
    switch (e.k) {
      case ExpKind::VTrue: info = bool_t(fs); break;
      case ExpKind::VFalse: info = bool_f(fs); break;
      case ExpKind::VNil: info = nil_k(fs); break;
      case ExpKind::VKINT: info = int_k(fs, e.u.ival); break;
      case ExpKind::VKFLT: info = number_k(fs, e.u.nval); break;
      case ExpKind::VKSTR: info = string_k(fs, e.u.strval); break;
      case ExpKind::VK: info = e.u.info; break;
      default: return false;
    }
    if (info <= proto::kMaxIndexRk) {
      e.k = ExpKind::VK;
      e.u.info = info;
      return true;
    }
  }
  return false;
}
inline bool exp2rk(FuncState& fs, ExpDesc& e) {
  if (luaK_exp2k(fs, e)) return true;
  luaK_exp2anyreg(fs, e);
  return false;
}
inline void codeabrk(FuncState& fs, int o, int a, int b, ExpDesc& ec) {
  const int k = exp2rk(fs, ec) ? 1 : 0;
  luaK_code_abc(fs, o, a, b, ec.u.info, k);
}

inline void luaK_nil(FuncState& fs, int from, int n) {
  int l = from + n - 1;  // 最后一条置 nil 的寄存器
  static const Instruction invalid_instruction = ~Instruction(0);
  const Instruction* prev_i =
      fs.pc > fs.lasttarget ? &fs.f->code[fs.pc - 1] : &invalid_instruction;
  if (proto::get_op(*prev_i) == proto::OP_LOADNIL) {
    const int pfrom = proto::get_a(*prev_i);
    const int pl = pfrom + proto::get_b(*prev_i);
    if ((pfrom <= from && from <= pl + 1) ||
        (from <= pfrom && pfrom <= l + 1)) {
      if (pfrom < from) from = pfrom;
      if (pl > l) l = pl;
      Instruction* previous = &fs.f->code[fs.pc - 1];
      proto::set_a(*previous, from);
      proto::set_b(*previous, l - from);
      return;
    }
  }
  luaK_code_abc(fs, proto::OP_LOADNIL, from, n - 1, 0);
}

inline void luaK_storevar(FuncState& fs, ExpDesc& var, ExpDesc& ex) {
  switch (var.k) {
    case ExpKind::VLOCAL:
      freeexp(fs, ex);
      exp2reg(fs, ex, var.u.var.ridx);
      return;
    case ExpKind::VUPVAL: {
      const int e = luaK_exp2anyreg(fs, ex);
      luaK_code_abc(fs, proto::OP_SETUPVAL, e, var.u.info, 0);
      break;
    }
    case ExpKind::VINDEXUP:
      codeabrk(fs, proto::OP_SETTABUP, var.u.ind.t, var.u.ind.idx, ex);
      break;
    case ExpKind::VINDEXI:
      codeabrk(fs, proto::OP_SETI, var.u.ind.t, var.u.ind.idx, ex);
      break;
    case ExpKind::VINDEXSTR:
      codeabrk(fs, proto::OP_SETFIELD, var.u.ind.t, var.u.ind.idx, ex);
      break;
    case ExpKind::VVARGIND:
      fs.f->flag |= proto::kPfVaTab;  // needvatab
      [[fallthrough]];
    case ExpKind::VINDEXED:
      codeabrk(fs, proto::OP_SETTABLE, var.u.ind.t, var.u.ind.idx, ex);
      break;
    default: assert(false);  // invalid var kind to store
  }
  freeexp(fs, ex);
}

// ---------- 条件/布尔 ----------
inline void negatecondition(FuncState& fs, ExpDesc& e) {
  Instruction* pc = getjumpcontrol(fs, e.u.info);
  assert(proto::op_test(proto::get_op(*pc)) &&
         proto::get_op(*pc) != proto::OP_TESTSET &&
         proto::get_op(*pc) != proto::OP_TEST);
  proto::set_k(*pc, proto::get_k(*pc) ^ 1);
}
inline int jumponcond(FuncState& fs, ExpDesc& e, int cond) {
  if (e.k == ExpKind::VRELOC) {
    const Instruction ie = fs.f->code[e.u.info];
    if (proto::get_op(ie) == proto::OP_NOT) {
      removelastinstruction(fs);  // 撤掉上一条 OP_NOT
      return condjump(fs, proto::OP_TEST, proto::get_b(ie), 0, 0, !cond);
    }
  }
  discharge2anyreg(fs, e);
  freeexp(fs, e);
  return condjump(fs, proto::OP_TESTSET, kNoReg, e.u.info, 0, cond);
}
inline void luaK_goiftrue(FuncState& fs, ExpDesc& e) {
  int pc;
  luaK_dischargevars(fs, e);
  switch (e.k) {
    case ExpKind::VJMP:
      negatecondition(fs, e);
      pc = e.u.info;
      break;
    case ExpKind::VK: case ExpKind::VKFLT: case ExpKind::VKINT:
    case ExpKind::VKSTR: case ExpKind::VTrue:
      pc = kNoJump;  // 恒真，什么都不做
      break;
    default: pc = jumponcond(fs, e, 0); break;
  }
  luaK_concat(fs, &e.f, pc);
  luaK_patchtohere(fs, e.t);
  e.t = kNoJump;
}
inline void luaK_goiffalse(FuncState& fs, ExpDesc& e) {
  int pc;
  luaK_dischargevars(fs, e);
  switch (e.k) {
    case ExpKind::VJMP: pc = e.u.info; break;
    case ExpKind::VNil: case ExpKind::VFalse: pc = kNoJump; break;
    default: pc = jumponcond(fs, e, 1); break;
  }
  luaK_concat(fs, &e.t, pc);
  luaK_patchtohere(fs, e.f);
  e.f = kNoJump;
}
inline void codenot(FuncState& fs, ExpDesc& e) {
  switch (e.k) {
    case ExpKind::VNil: case ExpKind::VFalse: e.k = ExpKind::VTrue; break;
    case ExpKind::VK: case ExpKind::VKFLT: case ExpKind::VKINT:
    case ExpKind::VKSTR: case ExpKind::VTrue:
      e.k = ExpKind::VFalse;
      break;
    case ExpKind::VJMP: negatecondition(fs, e); break;
    case ExpKind::VRELOC:
    case ExpKind::VNONRELOC: {
      discharge2anyreg(fs, e);
      freeexp(fs, e);
      e.u.info = luaK_code_abc(fs, proto::OP_NOT, 0, e.u.info, 0);
      e.k = ExpKind::VRELOC;
      break;
    }
    default: assert(false);
  }
  const int temp = e.f;
  e.f = e.t;
  e.t = temp;
  removevalues(fs, e.f);
  removevalues(fs, e.t);
}

// ---------- 索引/self ----------
inline bool iskstr(FuncState& fs, const ExpDesc& e) {
  return e.k == ExpKind::VK && !hasjumps(e) && e.u.info <= proto::kMaxIndexRk &&
         fs.f->k[e.u.info].tag == Constant::Str &&
         fs.f->k[e.u.info].s.size() <=
             static_cast<std::size_t>(proto::kMaxShortLen);
}
inline bool iskint(const ExpDesc& e) {
  return e.k == ExpKind::VKINT && !hasjumps(e);
}
inline bool iscient(const ExpDesc& e) {  // 无符号 ≤ MAXARG_C（VINDEXI 用）
  return iskint(e) && static_cast<std::uint64_t>(e.u.ival) <=
                          static_cast<std::uint64_t>(proto::kMaxArgC);
}
inline bool isscint(const ExpDesc& e) { return iskint(e) && fits_c(e.u.ival); }
inline bool isscnumber(const ExpDesc& e, int* pi, int* isfloat) {
  std::int64_t i;
  if (e.k == ExpKind::VKINT)
    i = e.u.ival;
  else if (e.k == ExpKind::VKFLT && flt_to_int_eq(e.u.nval, &i))
    *isfloat = 1;
  else
    return false;
  if (!hasjumps(e) && fits_c(i)) {
    *pi = static_cast<int>(i) + proto::kOffsetSc;  // int2sC
    return true;
  }
  return false;
}
inline int str2k(FuncState& fs, ExpDesc& e) {
  assert(e.k == ExpKind::VKSTR);
  e.u.info = string_k(fs, e.u.strval);
  e.k = ExpKind::VK;
  return e.u.info;
}
inline void luaK_self(FuncState& fs, ExpDesc& e, ExpDesc& key) {
  luaK_exp2anyreg(fs, e);
  const int ereg = e.u.info;  // 接收者所在寄存器
  freeexp(fs, e);
  const int base = e.u.info = fs.freereg;
  e.k = ExpKind::VNONRELOC;
  luaK_reserveregs(fs, 2);  // 方法与 self
  assert(key.k == ExpKind::VKSTR);
  if (key.u.strval.size() <= static_cast<std::size_t>(proto::kMaxShortLen) &&
      luaK_exp2k(fs, key)) {
    luaK_code_abc(fs, proto::OP_SELF, base, ereg, key.u.info, 0);
  } else {
    luaK_exp2anyreg(fs, key);
    luaK_code_abc(fs, proto::OP_MOVE, base + 1, ereg, 0);
    luaK_code_abc(fs, proto::OP_GETTABLE, base, ereg, key.u.info);
  }
  freeexp(fs, key);
}
inline void fillidxk(ExpDesc& t, int idx, ExpKind k) {
  t.u.ind.idx = static_cast<std::uint8_t>(idx);  // cast_byte（参考同款截断）
  t.k = k;
}
inline void luaK_indexed(FuncState& fs, ExpDesc& t, ExpDesc& k) {
  int keystr = -1;
  if (k.k == ExpKind::VKSTR) keystr = str2k(fs, k);
  assert(!hasjumps(t) &&
         (t.k == ExpKind::VLOCAL || t.k == ExpKind::VVARGVAR ||
          t.k == ExpKind::VNONRELOC || t.k == ExpKind::VUPVAL));
  if (t.k == ExpKind::VUPVAL && !iskstr(fs, k)) luaK_exp2anyreg(fs, t);
  if (t.k == ExpKind::VUPVAL) {
    const std::uint8_t temp = t.u.info;
    t.u.ind.t = temp;
    assert(iskstr(fs, k));
    fillidxk(t, k.u.info, ExpKind::VINDEXUP);
  } else if (t.k == ExpKind::VVARGVAR) {
    const int kreg = luaK_exp2anyreg(fs, k);
    const std::uint8_t vreg = t.u.var.ridx;
    assert(vreg == fs.f->numparams);
    t.u.ind.t = vreg;
    fillidxk(t, kreg, ExpKind::VVARGIND);
  } else {
    const std::uint8_t temp = t.k == ExpKind::VLOCAL ? t.u.var.ridx : t.u.info;
    t.u.ind.t = temp;
    if (iskstr(fs, k))
      fillidxk(t, k.u.info, ExpKind::VINDEXSTR);
    else if (iscient(k))
      fillidxk(t, static_cast<int>(k.u.ival), ExpKind::VINDEXI);
    else
      fillidxk(t, luaK_exp2anyreg(fs, k), ExpKind::VINDEXED);
  }
  t.u.ind.keystr = keystr;
  t.u.ind.ro = 0;
}

// ---------- 折叠与二元/一元运算 ----------
inline bool validop(int op, const Constant& v1, const Constant& v2) {
  switch (op) {
    case ABand: case ABor: case ABxor: case AShl: case AShr: case ABnot: {
      std::int64_t i = 0;
      auto to_ns = [&](const Constant& c) {
        if (c.tag == Constant::Flt) return flt_to_int_eq(c.n, &i);  // F2Ieq
        if (c.tag == Constant::Int) { i = c.i; return true; }
        return false;
      };
      return to_ns(v1) && to_ns(v2);
    }
    case ADiv: case AIdiv: case AMod: {
      double n2 = 0;
      if (v2.tag == Constant::Flt) n2 = v2.n;
      else if (v2.tag == Constant::Int) n2 = static_cast<double>(v2.i);
      else return true;  // 非数值：raw_arith 会失败
      return n2 != 0;
    }
    default: return true;
  }
}
inline bool constfolding(FuncState& fs, int op, ExpDesc& e1,
                         const ExpDesc& e2) {
  (void)fs;
  Constant v1, v2, res;
  if (!tonumeral(e1, &v1) || !tonumeral(e2, &v2) || !validop(op, v1, v2))
    return false;
  if (!raw_arith(op, v1, v2, res)) return false;
  if (res.tag == Constant::Int) {
    e1.k = ExpKind::VKINT;
    e1.u.ival = res.i;
  } else {
    const double n = res.n;
    if (std::isnan(n) || n == 0) return false;  // 不折 NaN/0（-0.0 问题）
    e1.k = ExpKind::VKFLT;
    e1.u.nval = n;
  }
  return true;
}

// BinOpr/UnOpr（lcode.h ORDER OPR 照抄）
enum BinOpr {
  OAdd, OSub, OMul, OMod, OPow, ODiv, OIdiv,
  OBand, OBor, OBxor, OShl, OShr, OConcat,
  OEq, OLt, OLe, ONe, OGt, OGe, OAnd, OOr
};
enum UnOpr { UMinus, UBnot, UNot, ULen };
inline int binopr2op(int opr, int base_r, int base_op) {
  return (opr - base_r) + base_op;
}
// TM 事件号（MMBIN 的 C 操作数；ltm.c ORDER TM：__add 在 6 号位）
inline constexpr int kTmAdd = 6;
inline int binopr2tm(int opr) { return opr - OAdd + kTmAdd; }

inline void finishbinexpval(FuncState& fs, ExpDesc& e1, ExpDesc& e2, int op,
                            int v2, int flip, int line, int mmop, int event) {
  const int v1 = luaK_exp2anyreg(fs, e1);
  const int pc = luaK_code_abc(fs, op, 0, v1, v2, 0);
  freeexps(fs, e1, e2);
  e1.u.info = pc;
  e1.k = ExpKind::VRELOC;
  luaK_fixline(fs, line);
  luaK_code_abc(fs, mmop, v1, v2, event, flip);
  luaK_fixline(fs, line);
}
inline void codebinexpval(FuncState& fs, int opr, ExpDesc& e1, ExpDesc& e2,
                          int line) {
  const int op = binopr2op(opr, OAdd, proto::OP_ADD);
  const int v2 = luaK_exp2anyreg(fs, e2);  // e2 必须在寄存器
  assert(op >= proto::OP_ADD && op <= proto::OP_SHR);
  finishbinexpval(fs, e1, e2, op, v2, 0, line, proto::OP_MMBIN, binopr2tm(opr));
}
inline void codebini(FuncState& fs, int op, ExpDesc& e1, ExpDesc& e2, int flip,
                     int line, int event) {
  const int v2 = static_cast<int>(e2.u.ival) + proto::kOffsetSc;  // int2sC
  assert(e2.k == ExpKind::VKINT);
  finishbinexpval(fs, e1, e2, op, v2, flip, line, proto::OP_MMBINI, event);
}
inline void codebink(FuncState& fs, int opr, ExpDesc& e1, ExpDesc& e2, int flip,
                     int line) {
  const int event = binopr2tm(opr);
  const int v2 = e2.u.info;  // K 下标
  const int op = binopr2op(opr, OAdd, proto::OP_ADDK);
  finishbinexpval(fs, e1, e2, op, v2, flip, line, proto::OP_MMBINK, event);
}
inline int finishbinexpneg(FuncState& fs, ExpDesc& e1, ExpDesc& e2, int op,
                           int line, int event) {
  if (!iskint(e2)) return false;
  const std::int64_t i2 = e2.u.ival;
  if (!(fits_c(i2) && fits_c(-i2))) return false;
  const int v2 = static_cast<int>(i2);
  finishbinexpval(fs, e1, e2, op, (-v2) + proto::kOffsetSc, 0, line,
                  proto::OP_MMBINI, event);
  proto::set_b(fs.f->code[fs.pc - 1], v2 + proto::kOffsetSc);  // 修正元方法参数
  return true;
}
inline void swapexps(ExpDesc& e1, ExpDesc& e2) {
  const ExpDesc temp = e1;
  e1 = e2;
  e2 = temp;
}
inline void codebinnoK(FuncState& fs, int opr, ExpDesc& e1, ExpDesc& e2,
                       int flip, int line) {
  if (flip) swapexps(e1, e2);
  codebinexpval(fs, opr, e1, e2, line);
}
inline void codearith(FuncState& fs, int opr, ExpDesc& e1, ExpDesc& e2,
                      int flip, int line) {
  Constant tmp;
  if (tonumeral(e2, &tmp) && luaK_exp2k(fs, e2))
    codebink(fs, opr, e1, e2, flip, line);
  else
    codebinnoK(fs, opr, e1, e2, flip, line);
}
inline void codecommutative(FuncState& fs, int op, ExpDesc& e1, ExpDesc& e2,
                            int line) {
  int flip = 0;
  Constant tmp;
  if (tonumeral(e1, &tmp)) {
    swapexps(e1, e2);
    flip = 1;
  }
  if (op == OAdd && isscint(e2))
    codebini(fs, proto::OP_ADDI, e1, e2, flip, line, binopr2tm(OAdd));
  else
    codearith(fs, op, e1, e2, flip, line);
}
inline void codebitwise(FuncState& fs, int opr, ExpDesc& e1, ExpDesc& e2,
                        int line) {
  int flip = 0;
  if (e1.k == ExpKind::VKINT) {
    swapexps(e1, e2);
    flip = 1;
  }
  if (e2.k == ExpKind::VKINT && luaK_exp2k(fs, e2))
    codebink(fs, opr, e1, e2, flip, line);
  else
    codebinnoK(fs, opr, e1, e2, flip, line);
}
inline void codeorder(FuncState& fs, int opr, ExpDesc& e1, ExpDesc& e2) {
  int r1, r2, im, isfloat = 0;
  int op;
  if (isscnumber(e2, &im, &isfloat)) {
    r1 = luaK_exp2anyreg(fs, e1);
    r2 = im;
    op = binopr2op(opr, OLt, proto::OP_LTI);
  } else if (isscnumber(e1, &im, &isfloat)) {
    // (A < B) → (B > A)；(A <= B) → (B >= A)
    r1 = luaK_exp2anyreg(fs, e2);
    r2 = im;
    op = binopr2op(opr, OLt, proto::OP_GTI);
  } else {
    r1 = luaK_exp2anyreg(fs, e1);
    r2 = luaK_exp2anyreg(fs, e2);
    op = binopr2op(opr, OLt, proto::OP_LT);
  }
  freeexps(fs, e1, e2);
  e1.u.info = condjump(fs, op, r1, r2, isfloat, 1);
  e1.k = ExpKind::VJMP;
}
inline void codeeq(FuncState& fs, int opr, ExpDesc& e1, ExpDesc& e2) {
  int r1, r2, im, isfloat = 0;
  int op;
  if (e1.k != ExpKind::VNONRELOC) {
    assert(e1.k == ExpKind::VK || e1.k == ExpKind::VKINT ||
           e1.k == ExpKind::VKFLT);
    swapexps(e1, e2);
  }
  r1 = luaK_exp2anyreg(fs, e1);
  if (isscnumber(e2, &im, &isfloat)) {
    op = proto::OP_EQI;
    r2 = im;
  } else if (exp2rk(fs, e2)) {
    op = proto::OP_EQK;
    r2 = e2.u.info;
  } else {
    op = proto::OP_EQ;
    r2 = luaK_exp2anyreg(fs, e2);
  }
  freeexps(fs, e1, e2);
  e1.u.info = condjump(fs, op, r1, r2, isfloat, opr == OEq);
  e1.k = ExpKind::VJMP;
}

inline void codeunexpval(FuncState& fs, int op, ExpDesc& e, int line) {
  const int r = luaK_exp2anyreg(fs, e);
  freeexp(fs, e);
  e.u.info = luaK_code_abc(fs, op, 0, r, 0);
  e.k = ExpKind::VRELOC;
  luaK_fixline(fs, line);
}
inline void luaK_prefix(FuncState& fs, int opr, ExpDesc& e, int line) {
  static const ExpDesc ef = [] {
    ExpDesc d;
    d.k = ExpKind::VKINT;
    d.u.ival = 0;
    d.t = d.f = kNoJump;
    return d;
  }();
  luaK_dischargevars(fs, e);
  switch (opr) {
    case UMinus:
      if (constfolding(fs, AUnm, e, ef)) break;
      codeunexpval(fs, proto::OP_UNM, e, line);
      break;
    case UBnot:
      if (constfolding(fs, ABnot, e, ef)) break;
      codeunexpval(fs, proto::OP_BNOT, e, line);
      break;
    case ULen:
      codeunexpval(fs, proto::OP_LEN, e, line);
      break;
    case UNot: codenot(fs, e); break;
    default: assert(false);
  }
}

inline void luaK_infix(FuncState& fs, int op, ExpDesc& v) {
  luaK_dischargevars(fs, v);
  switch (op) {
    case OAnd: luaK_goiftrue(fs, v); break;
    case OOr: luaK_goiffalse(fs, v); break;
    case OConcat: luaK_exp2nextreg(fs, v); break;
    case OAdd: case OSub: case OMul: case ODiv: case OIdiv: case OMod:
    case OPow: case OBand: case OBor: case OBxor: case OShl: case OShr: {
      Constant tmp;
      if (!tonumeral(v, &tmp)) luaK_exp2anyreg(fs, v);
      break;
    }
    case OEq: case ONe: {
      Constant tmp;
      if (!tonumeral(v, &tmp)) exp2rk(fs, v);
      break;
    }
    case OLt: case OLe: case OGt: case OGe: {
      int dummy = 0, dummy2 = 0;
      if (!isscnumber(v, &dummy, &dummy2)) luaK_exp2anyreg(fs, v);
      break;
    }
    default: assert(false);
  }
}
inline void codeconcat(FuncState& fs, ExpDesc& e1, ExpDesc& e2, int line) {
  static const Instruction invalid_instruction = ~Instruction(0);
  const Instruction* ie2c =
      fs.pc > fs.lasttarget ? &fs.f->code[fs.pc - 1] : &invalid_instruction;
  if (proto::get_op(*ie2c) == proto::OP_CONCAT) {
    const int n = proto::get_b(*ie2c);
    assert(e1.u.info + 1 == proto::get_a(*ie2c));
    freeexp(fs, e2);
    Instruction* ie2 = &fs.f->code[fs.pc - 1];
    proto::set_a(*ie2, e1.u.info);
    proto::set_b(*ie2, n + 1);
  } else {
    luaK_code_abc(fs, proto::OP_CONCAT, e1.u.info, 2, 0);
    freeexp(fs, e2);
    luaK_fixline(fs, line);
  }
}
inline void luaK_posfix(FuncState& fs, int opr, ExpDesc& e1, ExpDesc& e2,
                        int line) {
  luaK_dischargevars(fs, e2);
  // foldbinop(opr) = opr <= OPR_SHR；BinOpr 前 12 项与 ArithOp 同序
  if (opr <= OShr && constfolding(fs, opr, e1, e2)) return;
  switch (opr) {
    case OAnd:
      assert(e1.t == kNoJump);
      luaK_concat(fs, &e2.f, e1.f);
      e1 = e2;
      break;
    case OOr:
      assert(e1.f == kNoJump);
      luaK_concat(fs, &e2.t, e1.t);
      e1 = e2;
      break;
    case OConcat:
      luaK_exp2nextreg(fs, e2);
      codeconcat(fs, e1, e2, line);
      break;
    case OAdd: case OMul:
      codecommutative(fs, opr, e1, e2, line);
      break;
    case OSub:
      if (finishbinexpneg(fs, e1, e2, proto::OP_ADDI, line, binopr2tm(OSub)))
        break;  // 编码为 (r1 + -I)
      [[fallthrough]];
    case ODiv: case OIdiv: case OMod: case OPow:
      codearith(fs, opr, e1, e2, 0, line);
      break;
    case OBand: case OBor: case OBxor:
      codebitwise(fs, opr, e1, e2, line);
      break;
    case OShl:
      if (isscint(e1)) {
        swapexps(e1, e2);
        codebini(fs, proto::OP_SHLI, e1, e2, 1, line, binopr2tm(OShl));  // I << r2
      } else if (finishbinexpneg(fs, e1, e2, proto::OP_SHRI, line,
                                 binopr2tm(OShl))) {  // (r1 >> -I)
      } else
        codebinexpval(fs, opr, e1, e2, line);
      break;
    case OShr:
      if (isscint(e2))
        codebini(fs, proto::OP_SHRI, e1, e2, 0, line, binopr2tm(OShr));
      else
        codebinexpval(fs, opr, e1, e2, line);
      break;
    case OEq: case ONe:
      codeeq(fs, opr, e1, e2);
      break;
    case OGt: case OGe:
      swapexps(e1, e2);
      opr = (opr - OGt) + OLt;
      [[fallthrough]];
    case OLt: case OLe:
      codeorder(fs, opr, e1, e2);
      break;
    default: assert(false);
  }
}

// ---------- 行号修正 / 表构造 / SETLIST / ERRNNIL ----------
inline void luaK_fixline(FuncState& fs, int line) {
  removelastlineinfo(fs);
  savelineinfo(fs, line);
}
inline void luaK_settablesize(FuncState& fs, int pc, int ra, int asize,
                              int hsize) {
  Instruction* inst = &fs.f->code[pc];
  const int extra = asize / (proto::kMaxArgVC + 1);
  const int rc = asize % (proto::kMaxArgVC + 1);
  const int k = extra > 0;
  const int hs = hsize != 0 ? static_cast<int>(ceil_log2(
                                  static_cast<unsigned>(hsize))) + 1
                            : 0;
  *inst = proto::create_vabc(proto::OP_NEWTABLE, ra, hs, rc, k);
  *(inst + 1) = proto::create_ax(proto::OP_EXTRAARG, extra);
}
inline void luaK_setlist(FuncState& fs, int base, int nelems, int tostore) {
  assert(tostore != 0);
  if (tostore == kMultRet) tostore = 0;
  if (nelems <= proto::kMaxArgVC)
    luaK_code_vabc(fs, proto::OP_SETLIST, base, tostore, nelems, 0);
  else {
    const int extra = nelems / (proto::kMaxArgVC + 1);
    nelems %= proto::kMaxArgVC + 1;
    luaK_code_vabc(fs, proto::OP_SETLIST, base, tostore, nelems, 1);
    codeextraarg(fs, extra);
  }
  fs.freereg = static_cast<std::uint8_t>(base + 1);
}
inline void luaK_codecheckglobal(FuncState& fs, ExpDesc& var, int k, int line) {
  luaK_exp2anyreg(fs, var);
  luaK_fixline(fs, line);
  k = k >= proto::kMaxArgBx ? 0 : k + 1;
  luaK_code_abx(fs, proto::OP_ERRNNIL, var.u.info, k);
  luaK_fixline(fs, line);
  freeexp(fs, var);
}

// ---------- luaK_finish（终盘照抄） ----------
inline int finaltarget(const std::vector<Instruction>& code, int i) {
  for (int count = 0; count < 100; count++) {  // 防环
    if (proto::get_op(code[i]) != proto::OP_JMP) break;
    i += proto::get_sj(code[i]) + 1;
  }
  return i;
}
inline void luaK_finish(FuncState& fs) {
  Proto* p = fs.f;
  if (p->flag & proto::kPfVaTab)
    p->flag = static_cast<std::uint8_t>(p->flag & ~proto::kPfVaHid);
  for (int i = 0; i < fs.pc; i++) {
    Instruction* pc = &p->code[i];
    switch (proto::get_op(*pc)) {
      case proto::OP_RETURN0:
      case proto::OP_RETURN1: {
        if (!(fs.needclose || (p->flag & proto::kPfVaHid))) break;
        proto::set_op(*pc, proto::OP_RETURN);
        [[fallthrough]];
      }
      case proto::OP_RETURN:
      case proto::OP_TAILCALL: {
        if (fs.needclose) proto::set_k(*pc, 1);
        if (p->flag & proto::kPfVaHid)
          proto::set_c(*pc, p->numparams + 1);
        break;
      }
      case proto::OP_GETVARG:
        if (p->flag & proto::kPfVaTab) proto::set_op(*pc, proto::OP_GETTABLE);
        break;
      case proto::OP_VARARG:
        if (p->flag & proto::kPfVaTab) proto::set_k(*pc, 1);
        break;
      case proto::OP_JMP: {
        const int target = finaltarget(p->code, i);
        fixjump(fs, i, target);
        break;
      }
      default: break;
    }
  }
}

}  // namespace lua::code
