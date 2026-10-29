// M2c 数字 I/O 单元测试：钉住 5.5 算法语义（floatdiff 已对参考验证），
// 供 M7 引擎替换（dragon4/fast_float）作无参考回归。
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <print>

import lua.num;

static int g_total = 0, g_passed = 0;
#define CHECK(name, cond)                                       \
  do {                                                          \
    ++g_total;                                                  \
    if (cond) { ++g_passed; std::print("  PASS {}\n", name); }  \
    else std::print("  FAIL {}\n", name);                       \
  } while (0)

using lua::num::float_tostr;
using lua::num::int_tostr;
using lua::num::str2num;
using R = lua::num::Num_result;

static const char* f2s(double d, char (&buf)[128]) {
  const std::size_t len = float_tostr(d, buf, sizeof buf);
  buf[len] = '\0';
  return buf;
}
static const char* i2s(long long i, char (&buf)[128]) {
  const std::size_t len = int_tostr(i, buf, sizeof buf);
  buf[len] = '\0';
  return buf;
}

int main() {
  std::print("== M2c num ==\n");
  char buf[128];

  // N1: tostring(float)——%.15g 读回验证 + 整数外观补 ".0"
  CHECK("N1a 0.1 → 0.1（15g 读回成功，无噪音）",
        std::strcmp(f2s(0.1, buf), "0.1") == 0);
  CHECK("N1b 1/3 → 17g（15g 读回失败）",
        std::strcmp(f2s(1.0 / 3.0, buf), "0.33333333333333331") == 0);
  CHECK("N1c -0.0 → -0.0", std::strcmp(f2s(-0.0, buf), "-0.0") == 0);
  CHECK("N1d 42.0 → 42.0（整数外观补 .0）",
        std::strcmp(f2s(42.0, buf), "42.0") == 0);
  CHECK("N1e 1e15 → 1e+15（e 形不算整数外观）",
        std::strcmp(f2s(1e15, buf), "1e+15") == 0);
  CHECK("N1f 最小次正规 → 15g 保真",
        std::strcmp(f2s(std::bit_cast<double>(1ULL), buf),
                    "4.94065645841247e-324") == 0);
  CHECK("N1g inf/nan 无 .0 后缀",
        std::strcmp(f2s(HUGE_VAL, buf), "inf") == 0 &&
        std::strcmp(f2s(std::nan(""), buf), "nan") == 0);
  CHECK("N1h 1234567 → 定点+补 .0（15g 科学计数阈值是指数≥15）",
        std::strcmp(f2s(1234567.0, buf), "1234567.0") == 0);

  // N2: tostring(int)
  CHECK("N2a INT64_MIN",
        std::strcmp(i2s(-9223372036854775807LL - 1, buf),
                    "-9223372036854775808") == 0);
  CHECK("N2b 0", std::strcmp(i2s(0, buf), "0") == 0);

  // N3: tonumber——int 优先、5.5 手写解析器语义
  CHECK("N3a inf/nan 拒收（strpbrk 'n' 规则）",
        str2num("inf").kind == R::none && str2num("nan").kind == R::none &&
        str2num("N.5").kind == R::none);
  {
    const auto r = str2num("42");
    CHECK("N3b 整数", r.kind == R::integer && r.i == 42);
  }
  {
    const auto r = str2num(" 42 \n");
    CHECK("N3c 前后空白容忍", r.kind == R::integer && r.i == 42);
  }
  {
    const auto r = str2num("0x1p3");
    CHECK("N3d 十六进制浮点 → float",
          r.kind == R::flt && r.n == 8.0);
  }
  {
    const auto r = str2num("-0x10");
    CHECK("N3e 带符号十六进制整数", r.kind == R::integer && r.i == -16);
  }
  {
    const auto r = str2num("0xFFFFFFFFFFFFFFFF");
    CHECK("N3f 十六进制回绕不检查（照抄 C）",
          r.kind == R::integer && r.i == -1);
  }
  {
    const auto r = str2num("9223372036854775808");  // 2^63：整数溢出
    CHECK("N3g 十进制溢出落浮点", r.kind == R::flt && r.n == 9223372036854775808.0);
  }
  CHECK("N3h 尾随垃圾/空串/纯符号拒收",
        str2num("1e").kind == R::none && str2num("").kind == R::none &&
        str2num("+").kind == R::none && str2num("12 34").kind == R::none &&
        str2num("1.5x").kind == R::none);
  {
    const auto r = str2num("5.");
    CHECK("N3i '5.' 合法浮点（strtod 语义）", r.kind == R::flt && r.n == 5.0);
  }
  {
    const auto r = str2num("1e999");
    CHECK("N3j 上溢 → inf（strtod 行为即规格）",
          r.kind == R::flt && std::isinf(r.n) && r.n > 0);
  }

  std::print("== M2c num: {}/{} ==\n", g_passed, g_total);
  return g_passed == g_total ? 0 : 1;
}
