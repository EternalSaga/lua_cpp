// ourdump — 字节码格式差分驱动（tools/reftable/dumpdiff.py 调用）：
//   -c FILE      用本侧 loader 读入 FILE，打印 "OK" 或参考同款错误消息
//                （互斥方向一：参考 luac 产物 → 必报 version mismatch）
//   -d FILE      把手工 fixture Proto dump 到 FILE
//                （互斥方向二：本侧产物 → 参考 lua 必报 version mismatch）
//   -l FILE [-ll] 反汇编本侧 chunk（M4b 第七张网的打印端）
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <vector>

import lua.dump;
import lua.proto;

using namespace lua;

static std::vector<std::uint8_t> slurp(const char* path) {
  std::ifstream f(path, std::ios::binary);
  return {std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>()};
}

// 代表性 fixture：全类型常量 + 嵌套函数 + lineinfo + 上值
static std::unique_ptr<proto::Proto> fixture() {
  using proto::Constant;
  using proto::Proto;
  auto mk = [](Constant::Tag t) {
    Constant c;
    c.tag = t;
    return c;
  };
  auto inner = std::make_unique<Proto>();
  inner->source = "=fixture_inner";
  inner->linedefined = 1;
  inner->lastlinedefined = 3;
  inner->numparams = 1;
  inner->maxstacksize = 3;
  {
    auto c = mk(Constant::Str);
    c.s = "inner";
    inner->k = {std::move(c)};
  }
  inner->code = {proto::create_abx(proto::OP_LOADK, 0, 0),
                 proto::create_abc(proto::OP_RETURN1, 0, 0, 0)};
  inner->lineinfo = {0, 1};
  inner->upvalues = {{std::string("_ENV"), 0, 0, 0}};

  auto m = std::make_unique<Proto>();
  m->source = "@fixture";
  m->linedefined = -1;  // 方言主 chunk 哨兵（参考格式装不下 -1）
  m->lastlinedefined = 5;
  m->maxstacksize = 4;
  {
    auto ci = mk(Constant::Int);
    ci.i = -4660;
    auto cim = mk(Constant::Int);
    cim.i = INT64_MIN;
    auto cf = mk(Constant::Flt);
    cf.n = -0.0;
    auto cf2 = mk(Constant::Flt);
    cf2.n = 1.0 / 3.0;
    auto s1 = mk(Constant::Str);
    s1.s = "hello";
    auto s2 = mk(Constant::Str);
    s2.s = std::string(45, 'L');  // 长串
    auto s3 = mk(Constant::Str);
    s3.s = std::string();  // 空串
    auto s4 = mk(Constant::Str);
    s4.s = "hello";  // 去重
    m->k = {mk(Constant::Nil), mk(Constant::True), std::move(ci),
            std::move(cim),    std::move(cf),      std::move(cf2),
            std::move(s1),     std::move(s2),      std::move(s3),
            std::move(s4)};
  }
  m->code = {
      proto::create_abx(proto::OP_LOADK, 1, 6),
      proto::create_asbx(proto::OP_LOADI, 2, -5),
      proto::create_abc(proto::OP_CLOSURE, 3, 0, 0),
      proto::create_sj(proto::OP_JMP, 1, 0),
      proto::create_abc(proto::OP_RETURN1, 1, 0, 0),
  };
  m->lineinfo = {1, 0, 1, 0, 1};
  m->locvars = {{std::string("a"), 0, 5}};
  m->upvalues = {{std::string("_ENV"), 0, 0, 0}};
  m->p.push_back(std::move(inner));
  return m;
}

int main(int argc, char** argv) {
  if (argc < 3) {
    std::fprintf(stderr, "usage: ourdump -c FILE | -d FILE | -l FILE [-ll]\n");
    return 2;
  }
  const std::string mode = argv[1], path = argv[2];
  const bool full = argc > 3 && std::string(argv[3]) == "-ll";

  if (mode == "-d") {
    auto f = fixture();
    std::vector<std::uint8_t> bytes;
    dump::write(bytes, *f, /*strip=*/false);
    std::ofstream out(path, std::ios::binary);
    out.write(reinterpret_cast<const char*>(bytes.data()),
              static_cast<std::streamsize>(bytes.size()));
    return out ? 0 : 1;
  }

  auto bytes = slurp(path.c_str());
  if (mode == "-c") {
    auto r = dump::read(std::move(bytes), "@" + path);
    if (r) {
      std::printf("OK\n");
      return 0;
    }
    std::printf("%s\n", r.error().c_str());
    return 1;
  }
  if (mode == "-l") {
    auto r = dump::read(std::move(bytes), "@" + path);
    if (!r) {
      std::fprintf(stderr, "%s\n", r.error().c_str());
      return 1;
    }
    std::fputs(dump::print(**r, full).c_str(), stdout);
    return 0;
  }
  std::fprintf(stderr, "unknown mode %s\n", mode.c_str());
  return 2;
}
