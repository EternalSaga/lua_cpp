// 数字↔字符串转换（lobject.c 忠实移植）。ADR-0009 判据：**算法是规格，
// 引擎可换**——本模块的算法（`%.15g`→读回→`%.17g`、整数外观补 ".0"、
// int-first 解析、strpbrk 模式检测）逐位照抄 5.5.1；格式化/解析**引擎**
// 经 gfmt/pstrtod 两个薄层间接，默认后端 = snprintf/strtod（与参考字节
// 相同——参考就跑在同一 glibc 上）。dragon4 定精度正确舍入 + fast_float
// 后端属 M7 性能冲刺，接入的验收条件 = 通过同一套差分 fuzz
// （tools/reftable/floatdiff.py），算法层零改动。
//
// 方言（DIALECT.md §2）：浮点 I/O **恒 C locale**——小数点恒 '.'，
// l_str2d 的 locale 回退分支（点号替换重试）在 C locale 下是恒等操作
// （同串重试同结果），不移植，理由注记在 str2num。
module;
#include <cstdarg>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>

export module lua.num;

export namespace lua::num {

inline constexpr const char* kNumberFmt = "%.15g";   // LUA_NUMBER_FMT（double 分支，
inline constexpr const char* kNumberFmtN = "%.17g";  //  luaconf.h:452——注意 419 行的
                                                     //  %.7g 是**单精度分支**，勿抄错）
inline constexpr std::size_t kN2SBuf = 64;           // LUA_N2SBUFFSZ (lua.h:374)

// ---------- 引擎薄层（M7 替换点，签名即接缝） ----------
/// 定精度 %g 格式化。TODO(M7): dragon4（正确舍入 + tie half-even 对齐
/// glibc），差分 fuzz 必须位相同。
inline int gfmt(char* buf, std::size_t sz, const char* fmt, double n) {
  return std::snprintf(buf, sz, fmt, n);
}
/// **通用** snprintf 薄层（M6 波 4 起给 string.format 用）。
///
/// 为什么单开一条而不是让调用方直接 `std::snprintf`：模块接口里用 libc 格式化
/// 函数会触发 `-WTU-local-entity-exposure`（AGENTS §6 那条规矩），所以 libc 的
/// 出码入口在本仓**只有这一个**（`gfmt` 是它的定精度特例）。
///
/// **M7 换引擎时这条不许换成 dragon4**：`string.format("%g", x)` 的判据是
/// "与参考逐字节同"，而参考跑的就是 libc 的 `l_sprintf`（luaconf.h:570），
/// 且它支持 `%[flags][width][.prec][hlL]` 全套——那是 libc 的行为规格，不是
/// 本仓 `float_tostr` 的"最短可回读"语义。两条路第 17 位就会分叉。
inline int sfmt(char* buf, std::size_t sz, const char* fmt, ...)
    __attribute__((format(printf, 3, 4)));
inline int sfmt(char* buf, std::size_t sz, const char* fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  const int n = std::vsnprintf(buf, sz, fmt, ap);
  va_end(ap);
  return n;
}
/// 十进制/十六进制浮点解析（strtod 语义：0x 十六进制、inf/nan 词）。
/// TODO(M7): fast_float 快路径 + hex/inf/nan 回退 strtod。
inline double pstrtod(const char* s, char** end) { return std::strtod(s, end); }

// ---------- C locale 手写 ctype（方言钉死 C，不用 locale 的 <cctype>） ----------
inline bool cisspace(char c) {
  return c == ' ' || (c >= '\t' && c <= '\r');  // \t\n\v\f\r
}
inline bool cisdigit(char c) { return c >= '0' && c <= '9'; }
inline bool cisxdigit(char c) {
  return cisdigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}
inline int hexval(char c) {
  if (cisdigit(c)) return c - '0';
  return (c | 0x20) - 'a' + 10;
}

// ---------- 数 → 串 ----------

/// lua_integer2str（lobject.c）：%lld。
inline std::size_t int_tostr(std::int64_t v, char* buf, std::size_t sz) {
  const int len = std::snprintf(buf, sz, "%lld", static_cast<long long>(v));
  return static_cast<std::size_t>(len);
}

/// tostringbuffFloat（lobject.c:427）：先 `%.15g`（消噪，1.1 不出
/// 1.1000000000000001），strtod 读回不等则 `%.17g`；结果"长得像整数"
/// （只有 [+-]数字）则补 ".0"。NaN：读回恒不等 → 恒走 17g（与参考同）。
inline std::size_t float_tostr(double n, char* buf, std::size_t sz) {
  std::size_t len = static_cast<std::size_t>(gfmt(buf, sz, kNumberFmt, n));
  const double check = pstrtod(buf, nullptr);  // lua_str2number(buff, NULL)
  if (check != n)
    len = static_cast<std::size_t>(gfmt(buf, sz, kNumberFmtN, n));
  // strspn 与 locale 无关；小数点恒 '.'（方言）
  if (buf[std::strspn(buf, "-0123456789")] == '\0') {
    buf[len++] = '.';
    buf[len++] = '0';
  }
  return len;
}

// ---------- 串 → 数（luaO_str2num:371，int 优先再 float） ----------

struct Num_result {
  enum Kind : std::uint8_t { none, integer, flt } kind = none;
  std::int64_t i = 0;
  double n = 0;
};

/// isneg（lobject.c）：'-' 置位并前进；'+' 前进。
inline int isneg(const char** s) {
  if (**s == '-') {
    *s = *s + 1;
    return 1;
  }
  if (**s == '+') *s = *s + 1;
  return 0;
}

/// l_str2int（lobject.c:344）：手写解析。前导空白、符号、0x 十六进制
/// （**回绕不检查**，照抄）；十进制溢出 → 拒整数（落浮点路径）；
/// 尾随空白；必须全消费。
inline const char* l_str2int(const char* s, std::int64_t* out) {
  std::uint64_t a = 0;
  bool empty = true;
  while (cisspace(*s)) s++;
  const int neg = isneg(&s);
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
    s += 2;
    for (; cisxdigit(*s); s++) {
      a = a * 16 + static_cast<std::uint64_t>(hexval(*s));
      empty = false;
    }
  } else {
    constexpr std::uint64_t MAXBY10 =
        static_cast<std::uint64_t>(INT64_MAX) / 10;
    constexpr int MAXLASTD = static_cast<int>(INT64_MAX % 10);
    for (; cisdigit(*s); s++) {
      const int d = *s - '0';
      if (a >= MAXBY10 &&
          (a > MAXBY10 || d > MAXLASTD + neg))  // 溢出：整数路径拒收
        return nullptr;
      a = a * 10 + static_cast<std::uint64_t>(d);
      empty = false;
    }
  }
  while (cisspace(*s)) s++;
  if (empty || *s != '\0') return nullptr;
  *out = static_cast<std::int64_t>(neg ? std::uint64_t{0} - a : a);
  return s;
}

/// l_str2dloc（lobject.c:291）：strtod；须有消费、尾随空白后须到串尾。
/// mode=='x' 在 luaconf 里就是同一个 strtod（glibc 自动认 0x），不分叉。
inline const char* l_str2dloc(const char* s, double* result) {
  char* endptr;
  *result = pstrtod(s, &endptr);
  if (endptr == s) return nullptr;  // 什么都没认
  while (cisspace(*endptr)) endptr++;
  return *endptr == '\0' ? endptr : nullptr;  // 尾随字符：拒
}

/// l_str2d（lobject.c:314）：strpbrk(".xXnN") 模式检测——**'n' 显式拒
/// inf/nan**（5.5 语义）。mode 的其余取值只影响 lua_strx2number，而
/// luaconf 把它定义为同一个 strtod（glibc 自动认 0x），故唯一可观测
/// 效果就是 'n' 拒收；locale 回退分支在 C locale 恒等，不移植。
inline const char* l_str2d(const char* s, double* result) {
  const char* pmode = std::strpbrk(s, ".xXnN");
  if (pmode != nullptr && (*pmode == 'n' || *pmode == 'N'))
    return nullptr;  // "inf"/"nan" 不是数字（5.5 定死）
  return l_str2dloc(s, result);
}

/// luaO_str2num（lobject.c:371）：int 优先，float 其次。输入 NUL 结尾
/// （TString 恒有终止符，内嵌 NUL 即截断——与 C 的 strtod 语义一致）。
inline Num_result str2num(const char* s) {
  Num_result r;
  if (const char* e = l_str2int(s, &r.i)) {
    r.kind = Num_result::integer;
    (void)e;
  } else if (const char* e = l_str2d(s, &r.n)) {
    r.kind = Num_result::flt;
    (void)e;
  }
  return r;
}

}  // namespace lua::num
