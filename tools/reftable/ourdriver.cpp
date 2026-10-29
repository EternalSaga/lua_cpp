// ourdriver — 差分 harness 本侧：以同一 DSL 驱动 lua_cpp 的 Collector +
// UTable，输出与 refdriver 同格式观测。键按方言语义解释（difftest 已把
// 整数键 k→k-1 平移进来；输出 K 行由 difftest 反向映射回参考系）。
//
// 用法：ourdriver <seed-hex> < dialect_ops.txt
#include <cstdio>
#include <cstdlib>
#include <cstring>

import lua.core;
import lua.err;
import lua.gc;
import lua.obj;

using namespace lua;
using gc::Collector;
using gc::RootTable;

static Value parse_lit(const char* tok, Collector& c) {
  Value v;
  if (std::strcmp(tok, "n") == 0)
    set_nil(&v);
  else if (std::strncmp(tok, "i:", 2) == 0)
  {
    set_int(&v, std::atoll(tok + 2));
  }
  else if (std::strncmp(tok, "s:", 2) == 0)
    set_gc(&v, c.new_string(tok + 2));
  else if (std::strncmp(tok, "b:", 2) == 0)
    set_bool(&v, tok[2] != '0');
  else if (std::strncmp(tok, "f:", 2) == 0)
    set_flt(&v, std::strtod(tok + 2, nullptr));  // C99 hexfloat
  else {
    std::fprintf(stderr, "bad literal: %s\n", tok);
    std::exit(1);
  }
  return v;
}

static void fmt_lit(const Value* v, char* buf, std::size_t sz) {
  switch (tt::novariant(v->tt)) {
    case tt::TNIL: std::snprintf(buf, sz, "n"); break;
    case tt::TBOOLEAN:
      std::snprintf(buf, sz, "b:%d", v->tt == tt::VTRUE ? 1 : 0);
      break;
    case tt::TNUMBER:
      if (v->tt == tt::VNUMINT)
        std::snprintf(buf, sz, "i:%lld", static_cast<long long>(v->payload.i));
      else
        std::snprintf(buf, sz, "f:%a", v->payload.n);  // 与 refdriver 同 libc
      break;
    case tt::TSTRING: {
      auto sv = obj::gco2ts(gc_value(v))->view();
      std::snprintf(buf, sz, "s:%.*s", static_cast<int>(sv.size()), sv.data());
      break;
    }
    default: std::snprintf(buf, sz, "t"); break;
  }
}

int main(int argc, char** argv) {
  if (argc < 2) {
    std::fprintf(stderr, "usage: ourdriver <seed-hex>\n");
    return 2;
  }
  const unsigned seed = static_cast<unsigned>(std::strtoul(argv[1], nullptr, 16));
  RootTable rt;
  Collector c(rt, seed);
  c.stop();  // 确定性优先：GC 不参与日志执行（关闭时统一回收）
  obj::Table* t = c.new_table();

  char line[512], a[300], b[300], buf[320];
  while (std::fgets(line, sizeof line, stdin)) {
    try {
      if (std::strncmp(line, "new", 3) == 0) {
        t = c.new_table();  // 旧表成垃圾（无 GC 运行，close 时释放）
      } else if (std::sscanf(line, " s %299s %299s", a, b) == 2) {
        Value k = parse_lit(a, c), v = parse_lit(b, c);
        c.t_set(t, k, v);
      } else if (std::sscanf(line, " g %299s", a) == 1) {
        Value k = parse_lit(a, c);
        const Value* v = c.t_get(t, k);
        if (v != nullptr)
          fmt_lit(v, buf, sizeof buf);
        else
          std::snprintf(buf, sizeof buf, "n");
        std::printf("V %s\n", buf);
      } else if (std::strncmp(line, "pairs", 5) == 0) {
        Value k, nk, nv;
        set_nil(&k);
        while (c.t_next(t, k, nk, nv)) {
          fmt_lit(&nk, buf, sizeof buf);
          std::printf("K %s\n", buf);
          k = nk;
        }
      } else if (std::strncmp(line, "len", 3) == 0) {
        std::printf("N %llu\n", static_cast<unsigned long long>(c.t_len(t)));
      } else if (line[0] != '\n' && line[0] != '#') {
        std::fprintf(stderr, "bad op: %s", line);
        return 1;
      }
    } catch (const lua::Raise&) {  // 调试钩子：打印肇事 op
      std::fprintf(stderr, "RAISE at op: %s", line);
      return 3;
    }
  }
  return 0;
}
// 调试钩子：Raise 逃逸时打印肇事 op（正式版由 M5 保护边界兜底）
