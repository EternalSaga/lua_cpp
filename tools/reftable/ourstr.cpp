// ourstr — 字符串位置差分本侧：lua::str（方言原生）。输入位置为方言系
// （strdiff 已平移），find 输出半开区间（strdiff 映回参考系）。
// 默认参数（方言）：sub i=0 j=-1；byte i=0 j=i；find init=0。
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <string>

import lua.str;

static void hexout(const unsigned char* p, std::size_t n) {
  for (std::size_t i = 0; i < n; i++) std::printf("%02x", p[i]);
}
static std::string unhex(const char* s) {
  if (std::strcmp(s, "-") == 0) return "";
  std::string out;
  for (std::size_t i = 0; s[2 * i] != '\0'; i++) {
    char b[3] = {s[2 * i], s[2 * i + 1], 0};
    out += static_cast<char>(std::strtol(b, nullptr, 16));
  }
  return out;
}
static bool isnum(const char* t) { return std::strcmp(t, "n") != 0; }
static long long num(const char* t) { return std::atoll(t); }

int main() {
  char arg[8192], t1[4096], t2[2048], t3[2048];
  while (std::fgets(arg, sizeof arg, stdin)) {
    if (std::sscanf(arg, " u %4095s %2047s %2047s", t1, t2, t3) == 3) {
      const std::string s = unhex(t1);
      const auto r = lua::str::sub(
          s, isnum(t2) ? num(t2) : 0, isnum(t3) ? num(t3) : -1);
      std::printf("U ");
      hexout(reinterpret_cast<const unsigned char*>(r.data()), r.size());
      std::printf("\n");
    } else if (std::sscanf(arg, " b %4095s %2047s %2047s", t1, t2, t3) == 3) {
      const std::string s = unhex(t1);
      const long long i = isnum(t2) ? num(t2) : 0;
      const auto r = lua::str::byte(
          s, i, isnum(t3) ? std::optional<long long>{num(t3)} : std::nullopt);
      if (r.empty())
        std::printf("B -\n");
      else {
        std::printf("B");
        for (int v : r) std::printf(" %d", v);
        std::printf("\n");
      }
    } else if (std::sscanf(arg, " f %4095s %2047s %2047s", t1, t2, t3) == 3) {
      const std::string s = unhex(t1), p = unhex(t2);
      const auto r = lua::str::find_plain(s, p, isnum(t3) ? num(t3) : 0);
      if (!r)
        std::printf("F -\n");
      else
        std::printf("F %lld %lld\n", r->first, r->second);
    } else if (arg[0] != '\n') {
      std::fprintf(stderr, "bad: %s", arg);
      return 1;
    }
  }
  return 0;
}
