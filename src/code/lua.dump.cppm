// 字节码序列化与反汇编（ADR-0007）：ldump.c/lundump.c/luac.c 的移植。
//
// 线上格式 = 5.5.1 格式（MSB varint、zigzag 整数、字符串去重表、对齐
// 填充、原生字节序 + 探针自检），方言差异三处（版本号 0xD5 隔离）：
//   1. 版本字节 0xD5（=13*16+5，参考任何版本都到不了）——参考 chunk 与
//      方言 chunk 互斥，双向报 "version mismatch"；
//   2. linedefined/lastlinedefined 用 zigzag（方言主 chunk 哨兵 -1，
//      参考的无符号 dumpInt 装不下）；
//   3. 行号语义 0-based（lineinfo 增量不变，abslineinfo 绝对值 0-based；
//      无行哨兵 -1 同参考 luaG_getfuncline）。
// 反汇编器 = luac -l 逐字符同格式（仅方言化：pc 列 0-based、行哨兵判据
// line>=0、locals 的 startpc/endpc 去 +1、跳转目标注释随 pc 平移 -1、
// main/function 判据 linedefined==-1）。第七张网（指令级对拍）按
// "参考值 -1" 机械映射并剥除 %p 指针。
module;
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

export module lua.dump;

import lua.proto;

export namespace lua::dump {

using proto::Constant;
using proto::Instruction;
using proto::Proto;

inline constexpr std::string_view kSignature = "\x1bLua";
inline constexpr std::uint8_t kVersion = 0xD5;  // 方言版本（见头注）
inline constexpr std::uint8_t kFormat = 0;
inline constexpr std::string_view kData = "\x19\x93\r\n\x1a\n";
inline constexpr std::int32_t kProbeInt = -0x5678;
inline constexpr std::uint32_t kProbeInst = 0x12345678;
inline constexpr double kProbeNum = -370.5;

// ---------- dump（ldump.c 照抄） ----------
class Writer {
 public:
  explicit Writer(std::vector<std::uint8_t>& out) : out_(out) {}

  void run(const Proto& f, bool strip) {
    header();
    byte(static_cast<int>(f.upvalues.size()));
    function(f, strip);
  }

 private:
  std::vector<std::uint8_t>& out_;
  std::size_t offset_ = 0;
  std::unordered_map<std::string, std::uint64_t> saved_;  // 字符串去重表
  std::uint64_t nstr_ = 0;

  void block(const void* b, std::size_t n) {
    const auto* p = static_cast<const std::uint8_t*>(b);
    out_.insert(out_.end(), p, p + n);
    offset_ += n;
  }
  void byte(int y) {
    const std::uint8_t x = static_cast<std::uint8_t>(y);
    block(&x, 1);
  }
  template <class T>
  void raw(T x) {
    block(&x, sizeof(x));
  }
  void align(unsigned a) {  // 填充零（参考 paddingContent=0，内容不参与校验）
    const unsigned padding = a - static_cast<unsigned>(offset_ % a);
    if (padding < a) {
      const std::int64_t zero = 0;
      block(&zero, padding);
    }
  }
  void varint(std::uint64_t x) {  // MSB-first（dumpVarint 逐位同）
    std::uint8_t buf[10];
    unsigned n = 1;
    buf[9] = static_cast<std::uint8_t>(x & 0x7f);
    while ((x >>= 7) != 0)
      buf[10 - (++n)] = static_cast<std::uint8_t>((x & 0x7f) | 0x80);
    block(buf + (10 - n), n);
  }
  void integer(std::int64_t x) {  // zigzag：非负 2x，负 -2x-1
    const std::uint64_t cx =
        x >= 0 ? 2u * static_cast<std::uint64_t>(x)
               : 2u * ~static_cast<std::uint64_t>(x) + 1;
    varint(cx);
  }
  void str(const std::optional<std::string>& s) {
    if (!s) {
      varint(0);
      varint(0);  // NULL 的特殊索引
      return;
    }
    if (const auto it = saved_.find(*s); it != saved_.end()) {
      varint(0);
      varint(it->second);
    } else {
      varint(static_cast<std::uint64_t>(s->size()) + 1);
      block(s->data(), s->size());
      byte(0);  // 含结尾 '\0'
      saved_[*s] = ++nstr_;
    }
  }

  void header() {
    block(kSignature.data(), kSignature.size());
    byte(kVersion);
    byte(kFormat);
    block(kData.data(), kData.size());
    byte(sizeof(int));
    raw(static_cast<int>(kProbeInt));
    byte(sizeof(Instruction));
    raw(kProbeInst);
    byte(sizeof(std::int64_t));
    raw(static_cast<std::int64_t>(kProbeInt));
    byte(sizeof(double));
    raw(kProbeNum);
  }

  void code(const Proto& f) {
    varint(static_cast<std::uint64_t>(f.code.size()));
    align(sizeof(Instruction));
    if (!f.code.empty())
      block(f.code.data(), f.code.size() * sizeof(Instruction));
  }

  void constants(const Proto& f) {
    varint(static_cast<std::uint64_t>(f.k.size()));
    for (const auto& o : f.k) {
      switch (o.tag) {
        case Constant::Nil: byte(proto::kTagNil); break;
        case Constant::False: byte(proto::kTagFalse); break;
        case Constant::True: byte(proto::kTagTrue); break;
        case Constant::Flt:
          byte(proto::kTagNumFlt);
          raw(o.n);
          break;
        case Constant::Int:
          byte(proto::kTagNumInt);
          integer(o.i);
          break;
        case Constant::Str:  // 短/长 tag 按长度重推（与参考 intern 规则一致）
          byte(o.s.size() <= static_cast<std::size_t>(proto::kMaxShortLen)
                   ? proto::kTagShrStr
                   : proto::kTagLngStr);
          str(o.s);
          break;
      }
    }
  }

  void upvalues(const Proto& f) {
    varint(static_cast<std::uint64_t>(f.upvalues.size()));
    for (const auto& u : f.upvalues) {
      byte(u.instack);
      byte(u.idx);
      byte(u.kind);
    }
  }

  void debug(const Proto& f, bool strip) {
    std::size_t n = strip ? 0 : f.lineinfo.size();
    varint(n);
    if (n) block(f.lineinfo.data(), n);
    n = strip ? 0 : f.abslineinfo.size();
    varint(n);
    if (n > 0) {
      align(sizeof(int));
      block(f.abslineinfo.data(), n * sizeof(proto::AbsLineInfo));
    }
    n = strip ? 0 : f.locvars.size();
    varint(n);
    for (std::size_t i = 0; i < n; i++) {
      str(f.locvars[i].varname);
      varint(static_cast<std::uint64_t>(f.locvars[i].startpc));
      varint(static_cast<std::uint64_t>(f.locvars[i].endpc));
    }
    n = strip ? 0 : f.upvalues.size();
    varint(n);
    for (std::size_t i = 0; i < n; i++) str(f.upvalues[i].name);
  }

  void function(const Proto& f, bool strip) {
    integer(f.linedefined);      // 方言：zigzag（主 chunk -1）
    integer(f.lastlinedefined);  // 方言
    byte(f.numparams);
    byte(f.flag & ~4u);  // 滤掉 PF_FIXED 位（参考同款防护）
    byte(f.maxstacksize);
    code(f);
    constants(f);
    upvalues(f);
    varint(static_cast<std::uint64_t>(f.p.size()));
    for (const auto& sub : f.p) function(*sub, strip);
    str(strip ? std::nullopt : f.source);
    debug(f, strip);
  }
};

inline void write(std::vector<std::uint8_t>& out, const Proto& f, bool strip) {
  Writer(out).run(f, strip);
}

// ---------- undump（lundump.c 照抄，非 fixed 模式） ----------
// 错误通道：fail() 抛 Fail 展开到 read()（= 参考 longjmp 语义，首个错误
// 为准），渲染为参考同款 "%s: bad binary format (%s)"。
class Reader {
 public:
  struct Fail {};

  Reader(std::vector<std::uint8_t> bytes, std::string name)
      : b_(std::move(bytes)), name_(std::move(name)) {}

  const std::string& error_of() const { return err_; }

  std::unique_ptr<Proto> run() {
    check_header();
    const int nup = byte();
    auto f = function();
    if (nup != static_cast<int>(f->upvalues.size())) fail("corrupted chunk");
    return f;
  }

 private:
  std::vector<std::uint8_t> b_;
  std::string name_;
  std::size_t pos_ = 0, offset_ = 0;
  std::vector<std::string> saved_;  // 去重表（1-based 索引）
  std::string err_;
  bool first_ = true;

  [[noreturn]] void fail(std::string_view why) {
    if (first_) {  // 首个错误为准
      first_ = false;
      err_ = name_ + ": bad binary format (" + std::string(why) + ")";
    }
    throw Fail{};
  }

  std::uint8_t byte() {
    if (pos_ >= b_.size()) fail("truncated chunk");
    offset_++;
    return b_[pos_++];
  }
  void block(void* p, std::size_t n) {
    if (b_.size() - pos_ < n) fail("truncated chunk");
    std::memcpy(p, b_.data() + pos_, n);
    pos_ += n;
    offset_ += n;
  }
  template <class T>
  T raw() {
    T x;
    block(&x, sizeof(x));
    return x;
  }
  void align(unsigned a) {
    const unsigned padding = a - static_cast<unsigned>(offset_ % a);
    if (padding < a) {
      std::int64_t sink = 0;
      block(&sink, padding);
    }
  }
  std::uint64_t varint(std::uint64_t limit) {  // loadVarint 照抄
    const std::uint64_t lim = limit >> 7;
    std::uint64_t x = 0;
    int b;
    do {
      b = byte();
      if (x > lim) fail("integer overflow");
      x = (x << 7) | static_cast<std::uint64_t>(b & 0x7f);
    } while ((b & 0x80) != 0);
    return x;
  }
  std::size_t size() { return static_cast<std::size_t>(varint(SIZE_MAX)); }
  int sint() { return static_cast<int>(varint(0x7fffffffu)); }
  std::int64_t integer() {  // zigzag 解码
    const std::uint64_t cx = varint(~std::uint64_t{0});
    if (cx & 1) return ~static_cast<std::int64_t>(cx >> 1);
    return static_cast<std::int64_t>(cx >> 1);
  }
  std::optional<std::string> str() {
    const std::size_t sz = size();
    if (sz == 0) {  // 复用已存字符串
      const std::uint64_t idx = varint(~std::uint64_t{0});
      if (idx == 0) return std::nullopt;
      if (idx > saved_.size()) fail("invalid string index");
      return saved_[idx - 1];
    }
    const std::size_t len = sz - 1;
    std::string s(len, '\0');
    if (len) block(s.data(), len);
    byte();  // 结尾 '\0'（参考不校验其值）
    saved_.push_back(s);
    return s;
  }

  void check_literal(std::string_view s, std::string_view msg) {
    std::vector<std::uint8_t> buff(s.size());
    if (!buff.empty()) block(buff.data(), buff.size());
    if (std::memcmp(s.data(), buff.data(), s.size()) != 0) fail(msg);
  }
  template <class T>
  void check_num(T value, std::string_view tname) {
    if (static_cast<int>(sizeof(T)) != byte())
      fail(std::string(tname) + " size mismatch");
    const T i = raw<T>();
    if (!(i == value)) fail(std::string(tname) + " format mismatch");
  }
  void check_header() {
    if (b_.empty() || b_[0] != 0x1b) fail("not a binary chunk");
    pos_ = 1;
    offset_ = 1;  // 首字节已由调用方消费（参考 f_parser 语义）
    check_literal(kSignature.substr(1), "not a binary chunk");
    if (byte() != kVersion) fail("version mismatch");
    if (byte() != kFormat) fail("format mismatch");
    check_literal(kData, "corrupted chunk");
    check_num<std::int32_t>(kProbeInt, "int");
    check_num<std::uint32_t>(kProbeInst, "instruction");
    check_num<std::int64_t>(kProbeInt, "Lua integer");
    check_num<double>(kProbeNum, "Lua number");
  }

  void code(Proto* f) {
    const int n = sint();
    align(sizeof(Instruction));
    f->code.resize(static_cast<std::size_t>(n));
    if (n) block(f->code.data(), n * sizeof(Instruction));
  }
  void constants(Proto* f) {
    const int n = sint();
    f->k.resize(static_cast<std::size_t>(n));
    for (int i = 0; i < n; i++) {
      const int t = byte();
      Constant o;
      switch (t) {
        case proto::kTagNil: break;
        case proto::kTagFalse: o.tag = Constant::False; break;
        case proto::kTagTrue: o.tag = Constant::True; break;
        case proto::kTagNumFlt:
          o.tag = Constant::Flt;
          o.n = raw<double>();
          break;
        case proto::kTagNumInt:
          o.tag = Constant::Int;
          o.i = integer();
          break;
        case proto::kTagShrStr:
        case proto::kTagLngStr: {
          o.tag = Constant::Str;
          auto s = str();
          if (!s) fail("bad format for constant string");
          o.s = std::move(*s);
          break;
        }
        default: fail("invalid constant");
      }
      f->k[i] = std::move(o);
    }
  }
  void upvalues(Proto* f) {
    const int n = sint();
    f->upvalues.resize(static_cast<std::size_t>(n));
    for (int i = 0; i < n; i++) {
      f->upvalues[i].instack = byte();
      f->upvalues[i].idx = byte();
      f->upvalues[i].kind = byte();
    }
  }
  std::unique_ptr<Proto> function() {
    auto f = std::make_unique<Proto>();
    f->linedefined = static_cast<int>(integer());       // 方言：zigzag
    f->lastlinedefined = static_cast<int>(integer());   // 方言
    f->numparams = byte();
    f->flag = static_cast<std::uint8_t>(byte() & ~4u);
    f->maxstacksize = byte();
    code(f.get());
    constants(f.get());
    upvalues(f.get());
    const int np = sint();
    for (int i = 0; i < np; i++) f->p.push_back(function());
    f->source = str();
    debug(f.get());
    return f;
  }
  void debug(Proto* f) {
    int n = sint();
    f->lineinfo.resize(static_cast<std::size_t>(n));
    if (n) block(f->lineinfo.data(), n);
    n = sint();
    if (n > 0) {
      align(sizeof(int));
      f->abslineinfo.resize(static_cast<std::size_t>(n));
      block(f->abslineinfo.data(), n * sizeof(proto::AbsLineInfo));
    } else
      f->abslineinfo.clear();
    n = sint();
    f->locvars.resize(static_cast<std::size_t>(n));
    for (int i = 0; i < n; i++) {
      f->locvars[i].varname = str();
      f->locvars[i].startpc = sint();
      f->locvars[i].endpc = sint();
    }
    n = sint();
    if (n != 0) n = static_cast<int>(f->upvalues.size());  // 必须这么多
    for (int i = 0; i < n; i++) f->upvalues[i].name = str();
  }
};

inline std::expected<std::unique_ptr<Proto>, std::string>
read(std::vector<std::uint8_t> bytes, std::string chunkname) {
  // 参考 f_parser 命名语义：NULL/空 或 '\x1b' 前缀 → "binary string"；
  // '@'/'=' 前缀剥掉
  if (chunkname.empty() || chunkname[0] == '\x1b')
    chunkname = "binary string";
  else if (chunkname[0] == '@' || chunkname[0] == '=')
    chunkname = chunkname.substr(1);
  Reader r(std::move(bytes), std::move(chunkname));
  try {
    return r.run();
  } catch (const Reader::Fail&) {
    return std::unexpected(r.error_of());
  }
}

// ---------- 反汇编（luac.c PrintFunction 照抄，方言 0-based） ----------
class Printer {
 public:
  std::string run(const Proto& f, bool full) {
    function(f, full);
    return out_;
  }

 private:
  std::string out_;
  static constexpr const char* kEventNames[] = {
      "__index",  "__newindex", "__gc",     "__mode", "__len", "__eq",
      "__add",    "__sub",      "__mul",    "__mod",  "__pow", "__div",
      "__idiv",   "__band",     "__bor",    "__bxor", "__shl", "__shr",
      "__unm",    "__bnot",     "__lt",     "__le",   "__concat", "__call",
      "__close"};

  template <class... Args>
  void pf(std::string_view fmt, Args... args) {  // snprintf 进 out_
    char buf[256];
    const int n = std::snprintf(buf, sizeof buf, std::string(fmt).c_str(), args...);
    if (n > 0) out_.append(buf, static_cast<std::size_t>(n));
  }
  static std::string ptr(const void* p) {
    char buf[32];
    std::snprintf(buf, sizeof buf, "%p", p);
    return buf;
  }
  void constant(const Proto& f, int i) {
    if (i < 0 || i >= static_cast<int>(f.k.size())) {
      out_ += "?";
      return;
    }
    const auto& o = f.k[i];
    switch (o.tag) {
      case Constant::Nil: out_ += "nil"; break;
      case Constant::False: out_ += "false"; break;
      case Constant::True: out_ += "true"; break;
      case Constant::Flt: {
        char buf[100];
        std::snprintf(buf, sizeof buf, "%.15g", o.n);  // LUA_NUMBER_FMT
        out_ += buf;                                    // + 整数外观补 ".0"
        if (buf[std::strspn(buf, "-0123456789")] == '\0') out_ += ".0";
        break;
      }
      case Constant::Int: out_ += std::to_string(o.i); break;
      case Constant::Str: str_esc(o.s); break;
    }
  }
  void str_esc(std::string_view s) {  // PrintString 照抄
    out_ += '"';
    for (const char ch : s) {
      const auto c = static_cast<unsigned char>(ch);
      switch (c) {
        case '"': out_ += "\\\""; break;
        case '\\': out_ += "\\\\"; break;
        case '\a': out_ += "\\a"; break;
        case '\b': out_ += "\\b"; break;
        case '\f': out_ += "\\f"; break;
        case '\n': out_ += "\\n"; break;
        case '\r': out_ += "\\r"; break;
        case '\t': out_ += "\\t"; break;
        case '\v': out_ += "\\v"; break;
        default:
          if (c >= 0x20 && c < 0x7f) out_ += ch;  // isprint（C locale）
          else pf("\\%03u", static_cast<unsigned>(c));
      }
    }
    out_ += '"';
  }
  void type_char(const Proto& f, int i) {  // PrintType 照抄
    switch (f.k[i].tag) {
      case Constant::Nil: out_ += "N"; break;
      case Constant::False: case Constant::True: out_ += "B"; break;
      case Constant::Flt: out_ += "F"; break;
      case Constant::Int: out_ += "I"; break;
      case Constant::Str: out_ += "S"; break;
    }
    out_ += '\t';
  }
  std::string upvalname(const Proto& f, int i) {  // UPVALNAME 宏
    if (i < 0 || i >= static_cast<int>(f.upvalues.size()) ||
        !f.upvalues[i].name)
      return "-";
    return *f.upvalues[i].name;
  }

  void code(const Proto& f) {  // PrintCode 照抄；方言 = pc 0-based、行 >=0
    const int n = static_cast<int>(f.code.size());
    for (int pc = 0; pc < n; pc++) {
      const Instruction i = f.code[pc];
      const int op = proto::get_op(i);
      const int a = proto::get_a(i), b = proto::get_b(i), c = proto::get_c(i);
      const int ax = proto::get_ax(i), bx = proto::get_bx(i);
      const int sb = proto::get_sbc(i), sc = proto::get_scc(i);
      const int vb = proto::get_vb(i), vc = proto::get_vc(i);
      const int sbx = proto::get_sbx(i), sj = proto::get_sj(i);
      const int isk = proto::get_k(i);
      const int line = proto::get_func_line(f, pc);
      pf("\t%d\t", pc);  // 方言：pc 0-based（参考打印 pc+1）
      if (line >= 0) pf("[%d]\t", line);  // 方言：0 是合法行
      else out_ += "[-]\t";
      const char* name = proto::op_name(op);
      pf("%-9s\t", name);
      const char* iskw = isk ? "k" : "";
      const int extraarg = pc + 1 < n ? proto::get_ax(f.code[pc + 1]) : 0;
      // 参考 EXTRAARGC 是 int 乘法（溢出 UB）；本侧无符号确定性回绕，
      // 合法 Proto（EXTRAARG 仅随 LOADKX/NEWTABLE/SETLIST）两者同值
      const int extraargc = static_cast<int>(static_cast<unsigned>(extraarg) *
                                             static_cast<unsigned>(proto::kMaxArgC + 1));
      auto com = [&] { out_ += "\t; "; };
      auto s = [](int v) { return std::to_string(v); };
      switch (op) {
        case proto::OP_MOVE:
          out_ += s(a) + " " + s(b);  // 参考 MOVE 只打 A B（luac.c:360）
          break;
        case proto::OP_GETI: case proto::OP_GETVARG:
        case proto::OP_ADD: case proto::OP_SUB: case proto::OP_MUL:
        case proto::OP_MOD: case proto::OP_POW: case proto::OP_DIV:
        case proto::OP_IDIV: case proto::OP_BAND: case proto::OP_BOR:
        case proto::OP_BXOR: case proto::OP_SHL: case proto::OP_SHR:
          out_ += s(a) + " " + s(b) + " " + s(c);
          break;
        case proto::OP_TFORCALL:
          out_ += s(a) + " " + s(c);  // 参考打 A C（B 恒 0，luac.c:630）
          break;
        case proto::OP_GETUPVAL: case proto::OP_SETUPVAL:
          out_ += s(a) + " " + s(b);
          com();
          out_ += upvalname(f, b);
          break;
        case proto::OP_LOADI: case proto::OP_LOADF:
          out_ += s(a) + " " + s(sbx);
          break;
        case proto::OP_LOADK:
          out_ += s(a) + " " + s(bx);
          com();
          constant(f, bx);
          break;
        case proto::OP_LOADKX:
          out_ += s(a);
          com();
          constant(f, extraarg);
          break;
        case proto::OP_LOADFALSE: case proto::OP_LFALSESKIP:
        case proto::OP_LOADTRUE: case proto::OP_RETURN1:
        case proto::OP_CLOSE: case proto::OP_TBC: case proto::OP_VARARGPREP:
          out_ += s(a);
          break;
        case proto::OP_LOADNIL:
          out_ += s(a) + " " + s(b);
          com();
          out_ += s(b + 1) + " out";
          break;
        case proto::OP_GETTABUP:
          out_ += s(a) + " " + s(b) + " " + s(c);
          com();
          out_ += upvalname(f, b) + " ";
          constant(f, c);
          break;
        case proto::OP_GETTABLE:
          out_ += s(a) + " " + s(b) + " " + s(c);
          break;
        case proto::OP_GETFIELD:
          out_ += s(a) + " " + s(b) + " " + s(c);
          com();
          constant(f, c);
          break;
        case proto::OP_SETTABUP:
          out_ += s(a) + " " + s(b) + " " + s(c) + iskw;
          com();
          out_ += upvalname(f, a) + " ";
          constant(f, b);
          if (isk) { out_ += " "; constant(f, c); }
          break;
        case proto::OP_SETTABLE: case proto::OP_SETI: case proto::OP_SELF:
          out_ += s(a) + " " + s(b) + " " + s(c) + iskw;
          if (isk) { com(); constant(f, c); }
          break;
        case proto::OP_SETFIELD:
          out_ += s(a) + " " + s(b) + " " + s(c) + iskw;
          com();
          constant(f, b);
          if (isk) { out_ += " "; constant(f, c); }
          break;
        case proto::OP_NEWTABLE:
          out_ += s(a) + " " + s(vb) + " " + s(vc) + iskw;
          com();
          out_ += s(vc + extraargc);
          break;
        case proto::OP_ADDI: case proto::OP_SHLI: case proto::OP_SHRI:
          out_ += s(a) + " " + s(b) + " " + s(sc);
          break;
        case proto::OP_ADDK: case proto::OP_SUBK: case proto::OP_MULK:
        case proto::OP_MODK: case proto::OP_POWK: case proto::OP_DIVK:
        case proto::OP_IDIVK: case proto::OP_BANDK: case proto::OP_BORK:
        case proto::OP_BXORK:
          out_ += s(a) + " " + s(b) + " " + s(c);
          com();
          constant(f, c);
          break;
        case proto::OP_MMBIN:
          out_ += s(a) + " " + s(b) + " " + s(c);
          com();
          out_ += kEventNames[c % 25];
          break;
        case proto::OP_MMBINI:
          out_ += s(a) + " " + s(sb) + " " + s(c) + " " + s(isk);
          com();
          out_ += kEventNames[c % 25];
          if (isk) out_ += " flip";
          break;
        case proto::OP_MMBINK:
          out_ += s(a) + " " + s(b) + " " + s(c) + " " + s(isk);
          com();
          out_ += std::string(kEventNames[c % 25]) + " ";
          constant(f, b);
          if (isk) out_ += " flip";
          break;
        case proto::OP_UNM: case proto::OP_BNOT: case proto::OP_NOT:
        case proto::OP_LEN: case proto::OP_CONCAT:
          out_ += s(a) + " " + s(b);
          break;
        case proto::OP_JMP:
          out_ += s(sj);
          com();
          out_ += "to " + s(sj + pc + 1);  // 方言（参考 pc+2 系 1-based）
          break;
        case proto::OP_EQ: case proto::OP_LT: case proto::OP_LE:
        case proto::OP_TESTSET:
          out_ += s(a) + " " + s(b) + " " + s(isk);
          break;
        case proto::OP_EQK:
          out_ += s(a) + " " + s(b) + " " + s(isk);
          com();
          constant(f, b);
          break;
        case proto::OP_EQI: case proto::OP_LTI: case proto::OP_LEI:
        case proto::OP_GTI: case proto::OP_GEI:
          out_ += s(a) + " " + s(sb) + " " + s(isk);
          break;
        case proto::OP_TEST:
          out_ += s(a) + " " + s(isk);
          break;
        case proto::OP_CALL:
          out_ += s(a) + " " + s(b) + " " + s(c);
          com();
          out_ += b == 0 ? "all in " : s(b - 1) + " in ";
          out_ += c == 0 ? "all out" : s(c - 1) + " out";
          break;
        case proto::OP_TAILCALL:
          out_ += s(a) + " " + s(b) + " " + s(c) + iskw;
          com();
          out_ += s(b - 1) + " in";
          break;
        case proto::OP_RETURN:
          out_ += s(a) + " " + s(b) + " " + s(c) + iskw;
          com();
          out_ += b == 0 ? "all out" : s(b - 1) + " out";
          break;
        case proto::OP_RETURN0:
          break;
        case proto::OP_FORLOOP: case proto::OP_TFORLOOP:
          out_ += s(a) + " " + s(bx);
          com();
          out_ += "to " + s(pc - bx + 1);  // 方言
          break;
        case proto::OP_FORPREP:
          out_ += s(a) + " " + s(bx);
          com();
          out_ += "exit to " + s(pc + bx + 2);  // 方言
          break;
        case proto::OP_TFORPREP:
          out_ += s(a) + " " + s(bx);
          com();
          out_ += "to " + s(pc + bx + 1);  // 方言
          break;
        case proto::OP_SETLIST:
          out_ += s(a) + " " + s(vb) + " " + s(vc) + iskw;
          if (isk) { com(); out_ += s(c + extraargc); }
          break;
        case proto::OP_CLOSURE:
          out_ += s(a) + " " + s(bx);
          com();
          out_ += ptr(bx >= 0 && bx < static_cast<int>(f.p.size())
                          ? static_cast<const void*>(f.p[bx].get())
                          : nullptr);
          break;
        case proto::OP_VARARG:
          out_ += s(a) + " " + s(b) + " " + s(c) + iskw;
          com();
          out_ += c == 0 ? "all out" : s(c - 1) + " out";
          break;
        case proto::OP_ERRNNIL:
          out_ += s(a) + " " + s(bx);
          com();
          if (bx == 0) out_ += "?";
          else constant(f, bx - 1);
          break;
        case proto::OP_EXTRAARG:
          out_ += s(ax);
          break;
        default:
          out_ += "?";
          break;
      }
      out_ += '\n';
    }
  }

  void header(const Proto& f) {  // PrintHeader 照抄；方言 main 判据 -1
    std::string s = f.source ? *f.source : "=?";
    if (!s.empty() && (s[0] == '@' || s[0] == '=')) s = s.substr(1);
    else if (!s.empty() && s[0] == '\x1b') s = "(bstring)";
    else s = "(string)";
    const auto ncode = static_cast<long>(f.code.size());
    out_ += "\n";
    out_ += f.linedefined == -1 ? "main" : "function";  // 方言哨兵
    pf(" <%s:%d,%d> (%ld instruction%s at %s)\n", s.c_str(), f.linedefined,
       f.lastlinedefined, ncode, ncode == 1 ? "" : "s", ptr(&f).c_str());
    const auto nloc = static_cast<long>(f.locvars.size());
    const auto nk = static_cast<long>(f.k.size());
    const auto np = static_cast<long>(f.p.size());
    pf("%d%s param%s, %d slot%s, %d upvalue%s, ", f.numparams,
       proto::is_vararg(f) ? "+" : "", f.numparams == 1 ? "" : "s",
       f.maxstacksize, f.maxstacksize == 1 ? "" : "s",
       static_cast<int>(f.upvalues.size()),
       f.upvalues.size() == 1 ? "" : "s");
    pf("%ld local%s, %ld constant%s, %ld function%s\n", nloc,
       nloc == 1 ? "" : "s", nk, nk == 1 ? "" : "s", np, np == 1 ? "" : "s");
  }

  void debug(const Proto& f) {  // PrintDebug 照抄；方言 locals 去 +1
    pf("constants (%d) for %s:\n", static_cast<int>(f.k.size()),
       ptr(&f).c_str());
    for (std::size_t i = 0; i < f.k.size(); i++) {
      pf("\t%d\t", static_cast<int>(i));
      type_char(f, static_cast<int>(i));
      constant(f, static_cast<int>(i));
      out_ += '\n';
    }
    pf("locals (%d) for %s:\n", static_cast<int>(f.locvars.size()),
       ptr(&f).c_str());
    for (std::size_t i = 0; i < f.locvars.size(); i++) {
      pf("\t%d\t%s\t%d\t%d\n", static_cast<int>(i),
         f.locvars[i].varname ? f.locvars[i].varname->c_str() : "",
         f.locvars[i].startpc, f.locvars[i].endpc);  // 方言 0-based
    }
    pf("upvalues (%d) for %s:\n", static_cast<int>(f.upvalues.size()),
       ptr(&f).c_str());
    for (std::size_t i = 0; i < f.upvalues.size(); i++) {
      pf("\t%d\t%s\t%d\t%d\n", static_cast<int>(i),
         upvalname(f, static_cast<int>(i)).c_str(), f.upvalues[i].instack,
         f.upvalues[i].idx);
    }
  }

  void function(const Proto& f, bool full) {
    header(f);
    code(f);
    if (full) debug(f);
    for (const auto& sub : f.p) function(*sub, full);
  }
};

inline std::string print(const Proto& f, bool full) {
  return Printer().run(f, full);
}

}  // namespace lua::dump
