// M4a 字节码格式层单元测试：dump/undump 往返等价、方言头（0xD5/zigzag
// linedefined）、loader 错误消息族（参考同款措辞）、get_func_line、
// 反汇编器 golden（luac -l 格式方言化）。互斥方向（参考 chunk 拒收）在
// tools/reftable/dumpdiff.py 对拍。
#include <cstdint>
#include <cstdio>
#include <memory>
#include <optional>
#include <print>
#include <regex>
#include <string>
#include <vector>

import lua.dump;
import lua.proto;

static int g_total = 0, g_passed = 0;
#define CHECK(name, cond)                                      \
  do {                                                         \
    ++g_total;                                                 \
    if (cond) { ++g_passed; std::print("  PASS {}\n", name); } \
    else std::print("  FAIL {}\n", name);                      \
  } while (0)

using namespace lua;
using dump::read;
using dump::write;
using proto::Constant;
using proto::Proto;

static Constant mk_nil() { return Constant{}; }
static Constant mk_bool(bool v) {
  Constant c;
  c.tag = v ? Constant::True : Constant::False;
  return c;
}
static Constant mk_int(std::int64_t v) {
  Constant c;
  c.tag = Constant::Int;
  c.i = v;
  return c;
}
static Constant mk_flt(double v) {
  Constant c;
  c.tag = Constant::Flt;
  c.n = v;
  return c;
}
static Constant mk_str(std::string v) {
  Constant c;
  c.tag = Constant::Str;
  c.s = std::move(v);
  return c;
}

// 深度相等（往返等价判据）
static bool proto_equal(const Proto& a, const Proto& b) {
  auto opt_eq = [](const std::optional<std::string>& x,
                   const std::optional<std::string>& y) {
    return bool(x) == bool(y) && (!x || *x == *y);
  };
  if (a.code != b.code || a.lineinfo != b.lineinfo ||
      a.abslineinfo.size() != b.abslineinfo.size() || a.k.size() != b.k.size() ||
      a.p.size() != b.p.size() || a.upvalues.size() != b.upvalues.size() ||
      a.locvars.size() != b.locvars.size() ||
      !opt_eq(a.source, b.source) || a.linedefined != b.linedefined ||
      a.lastlinedefined != b.lastlinedefined || a.numparams != b.numparams ||
      a.flag != b.flag || a.maxstacksize != b.maxstacksize)
    return false;
  for (std::size_t i = 0; i < a.k.size(); i++) {
    const auto& x = a.k[i];
    const auto& y = b.k[i];
    if (x.tag != y.tag || x.i != y.i || x.n != y.n || x.s != y.s) return false;
  }
  for (std::size_t i = 0; i < a.abslineinfo.size(); i++)
    if (a.abslineinfo[i].pc != b.abslineinfo[i].pc ||
        a.abslineinfo[i].line != b.abslineinfo[i].line)
      return false;
  for (std::size_t i = 0; i < a.upvalues.size(); i++)
    if (a.upvalues[i].instack != b.upvalues[i].instack ||
        a.upvalues[i].idx != b.upvalues[i].idx ||
        a.upvalues[i].kind != b.upvalues[i].kind ||
        !opt_eq(a.upvalues[i].name, b.upvalues[i].name))
      return false;
  for (std::size_t i = 0; i < a.locvars.size(); i++)
    if (a.locvars[i].startpc != b.locvars[i].startpc ||
        a.locvars[i].endpc != b.locvars[i].endpc ||
        !opt_eq(a.locvars[i].varname, b.locvars[i].varname))
      return false;
  for (std::size_t i = 0; i < a.p.size(); i++)
    if (!proto_equal(*a.p[i], *b.p[i])) return false;
  return true;
}

static std::vector<std::uint8_t> do_dump(const Proto& f, bool strip = false) {
  std::vector<std::uint8_t> out;
  write(out, f, strip);
  return out;
}

// 全特征 fixture：6 种常量（含 INT64_MIN/2^62/-0.0/嵌入 NUL/空串/长串）、
// lineinfo 增量 + ABSLINEINFO、abslineinfo、locvars、upvalues、嵌套两层
static std::unique_ptr<Proto> make_full() {
  auto inner = std::make_unique<Proto>();
  inner->source = "=inner";
  inner->linedefined = 1;  // 方言 0-based：第 2 行
  inner->lastlinedefined = 3;
  inner->numparams = 2;
  inner->flag = proto::kPfVaHid;
  inner->maxstacksize = 5;
  inner->k = {mk_str("inner_k"), mk_int(-7)};
  inner->code = {proto::create_abc(proto::OP_GETVARG, 0, 1, 2),
                 proto::create_abc(proto::OP_RETURN1, 0, 0, 0)};
  inner->lineinfo = {0, 1};
  inner->upvalues = {{std::string("_ENV"), 0, 0, 0}};

  auto m = std::make_unique<Proto>();
  m->source = "@test.lua";
  m->linedefined = -1;  // 方言主 chunk 哨兵（zigzag 路径）
  m->lastlinedefined = 4;
  m->maxstacksize = 3;
  m->k = {mk_nil(), mk_bool(true), mk_int(42), mk_int(INT64_MIN),
          mk_int(1LL << 62), mk_flt(-0.0), mk_flt(1.0 / 3.0), mk_str("hello"),
          mk_str(std::string(45, 'L')),          // > MAXSHORTLEN → LNGSTR
          mk_str(std::string()),                 // 空串
          mk_str(std::string("N\0UL", 5))};      // 嵌入 NUL
  m->code = {
      proto::create_abx(proto::OP_LOADK, 1, 7),
      proto::create_asbx(proto::OP_LOADF, 0, -3),
      proto::create_sj(proto::OP_JMP, 2, 0),
      proto::create_abx(proto::OP_LOADKX, 2, 0),
      proto::create_ax(proto::OP_EXTRAARG, 8),
      proto::create_abc(proto::OP_RETURN1, 1, 0, 0),
  };
  m->lineinfo = {0, 1, -1, proto::kAbsLineInfo, 5, 0};
  m->abslineinfo = {{3, 100}};
  m->locvars = {{std::string("x"), 0, 3}, {std::string("y"), 1, 6}};
  m->upvalues = {{std::string("_ENV"), 0, 0, 0}};
  m->p.push_back(std::move(inner));
  return m;
}

int main() {
  std::print("== M4a dump ==\n");

  // D1: 全特征往返等价
  {
    auto m = make_full();
    auto bytes = do_dump(*m);
    auto r = read(bytes, "@test.lua");
    CHECK("D1a 往返可加载", r.has_value());
    CHECK("D1b 往返深度相等", r && proto_equal(*m, **r));
  }

  // D2: strip 往返——调试信息清空、代码/常量/上值描述保留
  {
    auto m = make_full();
    auto bytes = do_dump(*m, /*strip=*/true);
    auto r = read(bytes, "s");
    bool ok = r && !r->get()->source && r->get()->lineinfo.empty() &&
              r->get()->abslineinfo.empty() && r->get()->locvars.empty() &&
              !r->get()->upvalues[0].name &&
              r->get()->code == m->code &&
              r->get()->k.size() == m->k.size() &&
              r->get()->linedefined == -1 &&
              r->get()->p[0]->code == m->p[0]->code;
    CHECK("D2 strip 往返", ok);
  }

  // D3: 字符串去重——同一串只出现一次，复用索引
  {
    Proto m;
    m.source = "DUPDUP";
    m.k = {mk_str("DUPDUP"), mk_str("DUPDUP"), mk_str("DUPDUP")};
    auto bytes = do_dump(m);
    std::string s(bytes.begin(), bytes.end());
    std::size_t first = s.find("DUPDUP");
    CHECK("D3a 内容仅存一份", first != std::string::npos &&
                                  s.find("DUPDUP", first + 1) == std::string::npos);
    auto r = read(bytes, "d");
    CHECK("D3b 去重往返", r && proto_equal(m, **r));
  }

  // D4: 空 Proto / 空串常量边界
  {
    Proto m;
    auto r = read(do_dump(m), "");
    CHECK("D4a 空 Proto 往返", r && proto_equal(m, **r));
    Proto e;
    e.k = {mk_str(std::string())};
    auto r2 = read(do_dump(e), "");
    CHECK("D4b 空串常量往返", r2 && proto_equal(e, **r2));
  }

  // D5: 方言头——主 chunk linedefined=-1 → zigzag 字节 1（头 42 + nup 1）
  {
    Proto m;
    m.linedefined = -1;
    m.lastlinedefined = -1;
    auto bytes = do_dump(m);
    CHECK("D5a zigzag(-1)=1 上线（头 40 + nup 1）", bytes.size() > 42 && bytes[41] == 1);
    CHECK("D5b 版本字节 0xD5", bytes[4] == 0xD5);
    CHECK("D5c 签名保留 \\x1bLua", bytes[0] == 0x1b && bytes[1] == 'L' &&
                                       bytes[2] == 'u' && bytes[3] == 'a');
  }

  // D6: varint 边界（127/128 长度串、大整数）
  {
    Proto m;
    m.k = {mk_str(std::string(127, 'a')), mk_str(std::string(128, 'b')),
           mk_int(INT64_MAX), mk_int(INT64_MIN + 1)};
    auto r = read(do_dump(m), "");
    CHECK("D6 varint 边界往返", r && proto_equal(m, **r));
  }

  // D7-D20: loader 错误消息族（参考同款措辞，包装 "%s: bad binary format (%s)"）
  {
    Proto m;
    m.linedefined = -1;
    m.lastlinedefined = 2;
    m.code = {proto::create_abc(proto::OP_RETURN0, 0, 0, 0)};
    m.lineinfo = {0};
    auto B = do_dump(m);
    auto mutate = [&](auto fn) {
      auto b = B;
      fn(b);
      return b;
    };
    auto err = [&](std::vector<std::uint8_t> b, std::string name = "f.lua") {
      auto r = read(b, name);
      return r ? std::string("<OK>") : r.error();
    };
    CHECK("D7 空输入 → not a binary chunk",
          err({}) == "f.lua: bad binary format (not a binary chunk)");
    CHECK("D8 文本 → not a binary chunk",
          err(std::vector<std::uint8_t>{'h', 'e', 'l', 'l', 'o'}) ==
          "f.lua: bad binary format (not a binary chunk)");
    CHECK("D9 头截断 → truncated chunk",
          err(std::vector<std::uint8_t>(B.begin(), B.begin() + 2)) ==
          "f.lua: bad binary format (truncated chunk)");
    CHECK("D10 参考版本号 → version mismatch",
          err(mutate([](auto& b) { b[4] = 0x55; })) ==
          "f.lua: bad binary format (version mismatch)");
    CHECK("D11 format → format mismatch",
          err(mutate([](auto& b) { b[5] = 1; })) ==
          "f.lua: bad binary format (format mismatch)");
    CHECK("D12 LUAC_DATA → corrupted chunk",
          err(mutate([](auto& b) { b[6] ^= 0xff; })) ==
          "f.lua: bad binary format (corrupted chunk)");
    CHECK("D13 int 宽度 → int size mismatch",
          err(mutate([](auto& b) { b[12] = 8; })) ==
          "f.lua: bad binary format (int size mismatch)");
    CHECK("D14 指令探针 → instruction format mismatch",
          err(mutate([](auto& b) { b[18] ^= 0x01; })) ==
          "f.lua: bad binary format (instruction format mismatch)");
    CHECK("D15 浮点探针 → Lua number format mismatch",
          err(mutate([](auto& b) { b[32] ^= 0x01; })) ==
          "f.lua: bad binary format (Lua number format mismatch)");
    CHECK("D16 尾截断 → truncated chunk",
          err(std::vector<std::uint8_t>(B.begin(), B.end() - 1)) ==
          "f.lua: bad binary format (truncated chunk)");
    CHECK("D17 nup 不符 → corrupted chunk",
          err(mutate([](auto& b) { b[40] = 1; })) ==
          "f.lua: bad binary format (corrupted chunk)");
    // 无效常量 tag：定位 "MARKERSTR" 内容，tag 字节在其 varint 之前
    {
      Proto c;
      c.k = {mk_str("MARKERSTR")};
      auto cb = do_dump(c);
      std::string s(cb.begin(), cb.end());
      auto pos = s.find("MARKERSTR");
      cb[pos - 2] = 99;
      CHECK("D18 无效常量 → invalid constant",
            err(cb).find("invalid constant") != std::string::npos);
    }
    // 无效复用索引：DUPDUP 第二次出现编码为 [tag, 0x00, idx]
    {
      Proto c;
      c.k = {mk_str("DUPDUP"), mk_str("DUPDUP")};
      auto cb = do_dump(c);
      std::string s(cb.begin(), cb.end());
      auto pos = s.find(std::string("\x04\x00\x01", 3));
      cb[pos + 2] = 0x63;
      CHECK("D19 无效串索引 → invalid string index",
            err(cb).find("invalid string index") != std::string::npos);
    }
    // 命名包装：空名 → "binary string"
    CHECK("D20 无名 chunk 命名",
          err(std::vector<std::uint8_t>{'x'}, "")
              .find("binary string: bad binary format") == 0);
  }

  // D21: get_func_line——增量 + ABSLINEINFO 绝对条目（方言 0-based 行）
  {
    auto m = make_full();
    // lineinfo {0,1,-1,-128,5,0}，abslineinfo {3,100}，linedefined=-1：
    // pc<3 基线走 linedefined 路径（fixture 行号是人为的，只钉机制）
    CHECK("D21a 基线=linedefined(-1)+增量",
          proto::get_func_line(*m, 0) == -1 &&
          proto::get_func_line(*m, 1) == 0 &&
          proto::get_func_line(*m, 2) == -1);
    CHECK("D21b ABSLINEINFO 绝对跳转", proto::get_func_line(*m, 3) == 100);
    CHECK("D21c 绝对条目后增量",
          proto::get_func_line(*m, 4) == 105 && proto::get_func_line(*m, 5) == 105);
    Proto stripped;
    CHECK("D21d 无行信息 → -1", proto::get_func_line(stripped, 0) == -1);
  }

  // D22: 反汇编 golden（luac -l -l 格式，方言 0-based；指针归一化）
  {
    Proto m;
    m.source = "@g.lua";
    m.linedefined = -1;
    m.lastlinedefined = 2;
    m.maxstacksize = 2;
    m.k = {mk_str("x"), mk_int(7), mk_flt(2.0), mk_flt(1.0 / 3.0),
           mk_str(std::string("a\n\"b\x01"))};
    m.code = {
        proto::create_asbx(proto::OP_LOADI, 1, 7),
        proto::create_abc(proto::OP_SETTABUP, 0, 0, 1, 1),
        proto::create_sj(proto::OP_JMP, -1, 0),
        proto::create_abx(proto::OP_LOADK, 2, 2),
        proto::create_abx(proto::OP_LOADK, 3, 4),
        proto::create_abc(proto::OP_RETURN0, 0, 0, 0),
    };
    m.lineinfo = {1, 0, 0, 1, 0, -1};  // 行 0,0,0,1,1,0（基线 -1 + 首增量）
    m.locvars = {{std::string("v"), 0, 5}};
    m.upvalues = {{std::string("_ENV"), 0, 0, 0}};
    auto out = dump::print(m, true);
    out = std::regex_replace(out, std::regex("0x[0-9a-f]+"), "PTR");
    const std::string want =
        "\nmain <g.lua:-1,2> (6 instructions at PTR)\n"
        "0 params, 2 slots, 1 upvalue, 1 local, 5 constants, 0 functions\n"
        "\t0\t[0]\tLOADI    \t1 7\n"
        "\t1\t[0]\tSETTABUP \t0 0 1k\t; _ENV \"x\" 7\n"
        "\t2\t[0]\tJMP      \t-1\t; to 2\n"
        "\t3\t[1]\tLOADK    \t2 2\t; 2.0\n"
        "\t4\t[1]\tLOADK    \t3 4\t; \"a\\n\\\"b\\001\"\n"
        "\t5\t[0]\tRETURN0  \t\n"
        "constants (5) for PTR:\n"
        "\t0\tS\t\"x\"\n"
        "\t1\tI\t7\n"
        "\t2\tF\t2.0\n"
        "\t3\tF\t0.333333333333333\n"
        "\t4\tS\t\"a\\n\\\"b\\001\"\n"
        "locals (1) for PTR:\n"
        "\t0\tv\t0\t5\n"
        "upvalues (1) for PTR:\n"
        "\t0\t_ENV\t0\t0\n";
    if (out != want) std::print("  --- got ---\n{}\n", out);
    CHECK("D22 反汇编 golden（0-based pc/行/locals）", out == want);
  }

  // D23: 负对照——0xD5 与 0x55 仅差高位，若版本检查缺席则混跑事故
  {
    Proto m;
    auto bytes = do_dump(m);
    bytes[4] = 0x55;  // 参考版本号
    auto r = read(bytes, "x");
    CHECK("D23 参考版本必拒（互斥正向）",
          !r.has_value() && r.error().find("version mismatch") != std::string::npos);
  }

  std::print("=== M4a dump: {}/{} ===\n", g_passed, g_total);
  return g_passed == g_total ? 0 : 1;
}
