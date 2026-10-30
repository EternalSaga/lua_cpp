// 字符串库位置层 + 模式匹配器（lstrlib.c 的 0-based 改造，ADR-0009 纪律清单）。
// 站点状态：入口换算器 #1/#2 ✅、sub/byte/find-plain ✅（M2d）；
// 位置捕获 #718、find 模式路径 #814/815 ✅（M6 第五批，随匹配器本体落地）；
// 剩下的 unpack/utf8lib 站点各自随那两批。
// 方言规范见 DIALECT.md §2：闭区间、负数从尾数、区间 [-len, len-1]；
// find 返回半开 [s, e)。
module;
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

export module lua.str;

export namespace lua::str {

/// posrelatI（lstrlib.c:56）的 0-based 重写——**pos==0→1 特例消失**
/// （0 就是首字符），`len+pos+1` 变 `len+pos`。返回起始偏移（不夹上界，
/// 空区间由 start>end 自然涌现）。
inline std::int64_t posrelat0(std::int64_t pos, std::size_t len) {
  if (pos >= 0) return pos;
  if (pos < -static_cast<std::int64_t>(len)) return 0;  // 夹到首
  return static_cast<std::int64_t>(len) + pos;
}

/// getendpos（lstrlib.c:66）的 0-based 重写：闭区间端点；返回 -1 表示
/// "空区间哨兵"（参考的 0——"首字符之前"，方言里 -1 承担此职；注意
/// 参考 j==0 的"空区间写法"在方言中是"只取首字符"，转换工具须特判，
/// 已记 ADR-0009）。
inline std::int64_t getendpos0(std::int64_t pos, std::size_t len) {
  const auto l = static_cast<std::int64_t>(len);
  if (pos > l - 1) return l - 1;
  if (pos >= 0) return pos;
  if (pos < -l) return -1;  // 夹到"首之前"
  return l + pos;          // -1 → 末字符（参考 len+pos+1 的 0-based 像）
}

/// string.sub（str_sub:88）：0-based 闭区间。
inline std::string sub(std::string_view s, std::int64_t i, std::int64_t j) {
  const std::int64_t start = posrelat0(i, s.size());
  const std::int64_t end = getendpos0(j, s.size());
  if (start > end) return "";
  return std::string(s.substr(static_cast<std::size_t>(start),
                              static_cast<std::size_t>(end - start + 1)));
}

/// string.byte（str_byte:170）：返回字节列表；空区间 = 空列表（参考返回
/// 0 个值）。j 默认 = i（参考 getendpos(L,3,pi,l)）。
inline std::vector<int> byte(std::string_view s, std::int64_t i,
                             std::optional<std::int64_t> j) {
  const std::int64_t start = posrelat0(i, s.size());
  const std::int64_t end = getendpos0(j.value_or(i), s.size());
  std::vector<int> out;
  if (start > end) return out;  // 空区间：无值（参考 str_byte:176）
  for (std::int64_t k = start; k <= end; k++)
    out.push_back(static_cast<unsigned char>(s[static_cast<std::size_t>(k)]));
  return out;
}

/// string.find 普通子串路径（str_find_aux:793，plain=true 或模式无特殊
/// 字符；lmemfind ≡ string::find，NUL 安全因显式长度）。返回半开
/// [start, end)（DIALECT §2）；未命中 nullopt。
inline std::optional<std::pair<std::int64_t, std::int64_t>>
find_plain(std::string_view s, std::string_view p, std::int64_t init) {
  std::int64_t off = posrelat0(init, s.size());
  if (off > static_cast<std::int64_t>(s.size()))
    return std::nullopt;  // "start after string's end"（str_find_aux:788）
  const std::size_t hit = s.find(p, static_cast<std::size_t>(off));
  if (hit == std::string_view::npos) return std::nullopt;
  return std::pair{static_cast<std::int64_t>(hit),
                   static_cast<std::int64_t>(hit + p.size())};
}

// ============================================================
// 模式匹配器（lstrlib.c:350-830 照抄，M6 第五批）
// ============================================================
//
// ADR-0009 的地形结论在这里落地：匹配器核心（match/max_expand/min_expand/
// singlematch/classend）是**纯指针运算，零改动**，全部 ±1 收敛在两个入口
// 换算器（上面那对）与出口站点（#718 位置捕获、#814/815 find 出口）。
//
// **为什么匹配器内部还是裸指针**：那正是"照抄"的内容本身——把它翻成索引
// 会改动每一处回溯逻辑，而它是一台以指针相等/相减为语义的状态机（`e !=
// lastmatch`、`s == src_init`、`res - s`）。现代化画在**边界**：MatchState
// 存两个 string_view，src_init/src_end/p_end 由它们算，所以匹配器不持任何
// GC 指针，也不越出那两个 view 的字节。调用方负责让它们在匹配期间活着
// （lua.libs 的纪律：参数串先拷进 std::string，见那边注释）。
//
// **错误通道**：参考在匹配器深处用 luaL_error（longjmp）。逐层穿 expected
// 会把移植代码搅成宏海，而"匹配失败"（返回 nullptr）与"模式非法"（报错）
// 本来就是两件事。裁决沿用 M4b 的 CodegenError（ADR-0005 注记）：模块私有
// 异常 MatchError，只在 lua.libs 的库函数边界捕获转 VM 错误，永不逃逸。
//
// locale：match_class 用 <cctype> 的 isalpha 族，与参考同一 glibc 同一张表；
// 本进程从不调 setlocale ⇒ 恒 C locale（DIALECT §2 的同一口径）。

inline constexpr int kMaxCaptures = 32;             // LUA_MAXCAPTURES
inline constexpr int kMaxCCalls = 200;              // MAXCCALLS（lstrlib.c:380）
inline constexpr std::ptrdiff_t kCapUnfinished = -1;  // CAP_UNFINISHED
inline constexpr std::ptrdiff_t kCapPosition = -2;    // CAP_POSITION
inline constexpr char kLEsc = '%';                    // L_ESC
inline constexpr std::string_view kSpecials = "^$*+?.([%-";

/// 匹配器里的 9 处 luaL_error（lstrlib.c 逐条对过）。
enum class MatchErrKind : std::uint8_t {
  kInvalidCaptureIndex,       // "invalid capture index %%%d"（模式里的 %N）
  kInvalidPatternCapture,     // "invalid pattern capture"
  kMalformedEndsEsc,          // "malformed pattern (ends with '%%')"
  kMalformedMissingClass,     // "malformed pattern (missing ']')"
  kMalformedBalanceArgs,      // "malformed pattern (missing arguments to '%%b')"
  kMissingClassAfterF,        // "missing '[' after '%%f' in pattern"
  kTooManyCaptures,           // "too many captures"
  kUnfinishedCapture,         // "unfinished capture"
  kPatternTooComplex,         // "pattern too complex"
  kInvalidUseOfEsc,           // "invalid use of '%%' in replacement string"
};

struct MatchError {
  MatchErrKind kind;
  int index = 0;  ///< 仅 kInvalidCaptureIndex：用户写的那个 %N
};

[[noreturn]] inline void match_error(MatchErrKind k, int index = 0) {
  throw MatchError{k, index};
}

/// 消息文本逐字照抄（luaL_error 的格式串里 `%%` 是字面 `%`）。
/// 注意 kInvalidCaptureIndex 的数字是**用户写的 %N**（`l + 1`，lstrlib.c:392），
/// 两侧同形，不随 0-based 变——捕获编号不是字符串位置。
inline std::string match_err_message(const MatchError& e) {
  switch (e.kind) {
    case MatchErrKind::kInvalidCaptureIndex:
      return "invalid capture index %" + std::to_string(e.index);
    case MatchErrKind::kInvalidPatternCapture: return "invalid pattern capture";
    case MatchErrKind::kMalformedEndsEsc: return "malformed pattern (ends with '%')";
    case MatchErrKind::kMalformedMissingClass: return "malformed pattern (missing ']')";
    case MatchErrKind::kMalformedBalanceArgs:
      return "malformed pattern (missing arguments to '%b')";
    case MatchErrKind::kMissingClassAfterF: return "missing '[' after '%f' in pattern";
    case MatchErrKind::kTooManyCaptures: return "too many captures";
    case MatchErrKind::kUnfinishedCapture: return "unfinished capture";
    case MatchErrKind::kPatternTooComplex: return "pattern too complex";
    case MatchErrKind::kInvalidUseOfEsc: return "invalid use of '%' in replacement string";
  }
  return "invalid pattern";  // 不可达（枚举穷尽）
}

/// MatchState（lstrlib.c:359）。`src`/`pat` 是**整个** subject 与（可能剥过
/// 锚的）模式；捕获存裸指针，与参考同形。
/// **前置条件**：两个 view 之后各有一个 `'\0'` 可读。参考依赖 Lua 串自己的
/// 额外终止符（lstring.c:239/295），匹配器多处靠它把"模式走完"读成哨兵
/// （`class_end` 的 `while (*p != ']')`、`match` 的 `switch (*(p+1))`、
/// `%f` 在串尾取 `*s`）。本项目的 TString 与 std::string 都满足。
struct MatchState {
  std::string_view src;
  std::string_view pat;
  int matchdepth = kMaxCCalls;  // 控制递归深度（防原生栈溢出）
  int level = 0;                // 已开捕获数（完成或未完成）
  struct Cap {
    const char* init;
    std::ptrdiff_t len;  ///< 长度或 kCap* 哨兵
  } capture[kMaxCaptures] = {};

  const char* src_init() const { return src.data(); }
  const char* src_end() const { return src.data() + src.size(); }
  const char* p_end() const { return pat.data() + pat.size(); }
  /// reprepstate（lstrlib.c:786）：每轮匹配前重置
  void reprep() {
    matchdepth = kMaxCCalls;
    level = 0;
  }
};

/// 递归函数（lstrlib.c:376 同款前向声明：helpers 与 match 互相调用）
inline const char* match(MatchState& ms, const char* s, const char* p);

/// check_capture（lstrlib.c:389）：入参是**字符** '1'..'9'。
inline int check_capture(const MatchState& ms, int l) {
  l -= '1';
  if (l < 0 || l >= ms.level || ms.capture[l].len == kCapUnfinished)
    match_error(MatchErrKind::kInvalidCaptureIndex, l + 1);
  return l;
}

/// capture_to_close（lstrlib.c:396）
inline int capture_to_close(const MatchState& ms) {
  int level = ms.level;
  for (level--; level >= 0; level--)
    if (ms.capture[level].len == kCapUnfinished) return level;
  match_error(MatchErrKind::kInvalidPatternCapture);
}

/// classend（lstrlib.c:404）：指向"可选后缀"的位置
inline const char* class_end(const MatchState& ms, const char* p) {
  switch (*p++) {
    case kLEsc: {
      if (p == ms.p_end()) match_error(MatchErrKind::kMalformedEndsEsc);
      return p + 1;
    }
    case '[': {
      if (*p == '^') p++;
      do {  /* 找 ']' */
        if (p == ms.p_end()) match_error(MatchErrKind::kMalformedMissingClass);
        if (*(p++) == kLEsc && p < ms.p_end()) p++;  // 跳过转义（如 '%]'）
      } while (*p != ']');
      return p + 1;
    }
    default:
      return p;
  }
}

/// match_class（lstrlib.c:427）：%a %c %d %g %l %p %s %u %w %x %z 及其大写取反
inline bool match_class(int c, int cl) {
  bool res;
  switch (std::tolower(cl)) {
    case 'a': res = std::isalpha(c) != 0; break;
    case 'c': res = std::iscntrl(c) != 0; break;
    case 'd': res = std::isdigit(c) != 0; break;
    case 'g': res = std::isgraph(c) != 0; break;
    case 'l': res = std::islower(c) != 0; break;
    case 'p': res = std::ispunct(c) != 0; break;
    case 's': res = std::isspace(c) != 0; break;
    case 'u': res = std::isupper(c) != 0; break;
    case 'w': res = std::isalnum(c) != 0; break;
    case 'x': res = std::isxdigit(c) != 0; break;
    case 'z': res = (c == 0); break;  // deprecated option
    default: return (cl == c);
  }
  return std::islower(cl) ? res : !res;
}

/// matchbracketclass（lstrlib.c:447）：p 指 '['，ec 指 ']'
inline bool match_bracket_class(int c, const char* p, const char* ec) {
  bool sig = true;
  if (*(p + 1) == '^') {
    sig = false;
    p++;  // 跳过 '^'
  }
  while (++p < ec) {
    if (*p == kLEsc) {
      p++;
      if (match_class(c, static_cast<unsigned char>(*p))) return sig;
    } else if ((*(p + 1) == '-') && (p + 2 < ec)) {
      p += 2;
      if (static_cast<unsigned char>(*(p - 2)) <= c &&
          c <= static_cast<unsigned char>(*p))
        return sig;
    } else if (static_cast<unsigned char>(*p) == c)
      return sig;
  }
  return !sig;
}

/// singlematch（lstrlib.c:468）：s 处是否匹配 p..ep 这一个类
inline bool single_match(const MatchState& ms, const char* s, const char* p,
                         const char* ep) {
  if (s >= ms.src_end()) return false;
  const int c = static_cast<unsigned char>(*s);
  switch (*p) {
    case '.': return true;  // 任意字符
    case kLEsc: return match_class(c, static_cast<unsigned char>(*(p + 1)));
    case '[': return match_bracket_class(c, p, ep - 1);
    default: return static_cast<unsigned char>(*p) == c;
  }
}

/// matchbalance（lstrlib.c:488）：%b
inline const char* match_balance(const MatchState& ms, const char* s,
                                 const char* p) {
  if (p >= ms.p_end() - 1) match_error(MatchErrKind::kMalformedBalanceArgs);
  if (*s != *p) return nullptr;
  const char b = *p;
  const char e = *(p + 1);
  int cont = 1;
  while (++s < ms.src_end()) {
    if (*s == e) {
      if (--cont == 0) return s + 1;
    } else if (*s == b)
      cont++;
  }
  return nullptr;  // 字符串 ends out of balance
}

/// max_expand（lstrlib.c:506）：贪婪 `*` / `+`
inline const char* max_expand(MatchState& ms, const char* s, const char* p,
                              const char* ep) {
  std::ptrdiff_t i = 0;  // 最大可扩展次数
  while (single_match(ms, s + i, p, ep)) i++;
  while (i >= 0) {
    if (const char* res = match(ms, s + i, ep + 1)) return res;
    i--;  // 没匹配上：少重复一次再试
  }
  return nullptr;
}

/// min_expand（lstrlib.c:520）：非贪婪 `-`
inline const char* min_expand(MatchState& ms, const char* s, const char* p,
                              const char* ep) {
  for (;;) {
    if (const char* res = match(ms, s, ep + 1)) return res;
    if (single_match(ms, s, p, ep))
      s++;  // 再多重复一次试试
    else
      return nullptr;
  }
}

/// start_capture（lstrlib.c:533）
inline const char* start_capture(MatchState& ms, const char* s, const char* p,
                                 std::ptrdiff_t what) {
  const int level = ms.level;
  if (level >= kMaxCaptures) match_error(MatchErrKind::kTooManyCaptures);
  ms.capture[level].init = s;
  ms.capture[level].len = what;
  ms.level = level + 1;
  const char* res = match(ms, s, p);
  if (res == nullptr) ms.level--;  // 匹配失败：撤销捕获
  return res;
}

/// end_capture（lstrlib.c:547）
inline const char* end_capture(MatchState& ms, const char* s, const char* p) {
  const int l = capture_to_close(ms);
  ms.capture[l].len = s - ms.capture[l].init;  // 关掉捕获
  const char* res = match(ms, s, p);
  if (res == nullptr) ms.capture[l].len = kCapUnfinished;  // 撤销
  return res;
}

/// match_capture（lstrlib.c:562）：%1 反向引用。
/// **照抄一条容易"顺手修错"的行为**：捕获若是位置捕获，len 是 kCapPosition
/// （负数），`cast_sizet` 之后是个天文数字 ⇒ 长度检查必假 ⇒ 永不匹配。
/// 参考如此，本侧如此，别"优化"。
inline const char* match_capture(const MatchState& ms, const char* s, int l) {
  l = check_capture(ms, l);
  const std::size_t len = static_cast<std::size_t>(ms.capture[l].len);
  if (static_cast<std::size_t>(ms.src_end() - s) >= len &&
      std::string_view(ms.capture[l].init, len) == std::string_view(s, len))
    return s + len;
  return nullptr;
}

/// match（lstrlib.c:573）：递归回溯主体。`init:` 那个 goto 是尾递归优化，
/// 照抄——它不是风格问题，去掉它，`string.find(s, "a*a*a*a*a*b")` 这类
/// 模式的 C 栈深度会翻倍（参考注释明说 "using goto to optimize tail
/// recursion"）。
inline const char* match(MatchState& ms, const char* s, const char* p) {
  if (ms.matchdepth-- == 0) match_error(MatchErrKind::kPatternTooComplex);
  // 参考在这里放 `init:` 标签。下面各处 `goto init` 是**尾递归优化**，不是
  // 控制流糖：一个 case 处理完就落到函数尾返回。**不许**把它改成循环——那
  // 会让 `case ')'` 这类"处理完一个节点"的分支重新进一次 switch（实测死循环）。
init:
  if (p != ms.p_end()) {  // 模式没走完？
    switch (*p) {
      case '(': {  // 开捕获
        if (*(p + 1) == ')')  // 位置捕获？
          s = start_capture(ms, s, p + 2, kCapPosition);
        else
          s = start_capture(ms, s, p + 1, kCapUnfinished);
        break;
      }
      case ')': {  // 关捕获
        s = end_capture(ms, s, p + 1);
        break;
      }
      case '$': {
        if ((p + 1) != ms.p_end()) goto dflt;  // '$' 不是模式最后一个字符
        s = (s == ms.src_end()) ? s : nullptr;  // 检查串尾
        break;
      }
      case kLEsc: {  // 不是 class[*+?-]? 形态的转义序列
        switch (*(p + 1)) {
          case 'b': {  // 平衡串？
            s = match_balance(ms, s, p + 2);
            if (s != nullptr) {
              p += 4;
              goto init;  // return match(ms, s, p + 4)
            }
            break;
          }
          case 'f': {  // frontier？
            const char* ep;
            char previous;
            p += 2;
            if (*p != '[') match_error(MatchErrKind::kMissingClassAfterF);
            ep = class_end(ms, p);  // 指向"接下来是什么"
            previous = (s == ms.src_init()) ? '\0' : *(s - 1);
            if (!match_bracket_class(static_cast<unsigned char>(previous), p,
                                     ep - 1) &&
                match_bracket_class(static_cast<unsigned char>(*s), p, ep - 1)) {
              p = ep;
              goto init;  // return match(ms, s, ep)
            }
            s = nullptr;  // 匹配失败
            break;
          }
          case '0': case '1': case '2': case '3': case '4':
          case '5': case '6': case '7': case '8': case '9': {  // %0-%9？
            s = match_capture(ms, s, static_cast<unsigned char>(*(p + 1)));
            if (s != nullptr) {
              p += 2;
              goto init;  // return match(ms, s, p + 2)
            }
            break;
          }
          default: goto dflt;
        }
        break;
      }
      default: {
      dflt:  // 模式类 + 可选后缀
        const char* ep = class_end(ms, p);  // 指向可选后缀
        if (!single_match(ms, s, p, ep)) {  // 一次都没匹配上？
          if (*ep == '*' || *ep == '?' || *ep == '-') {  // 接受空？
            p = ep + 1;
            goto init;  // return match(ms, s, ep + 1)
          }
          s = nullptr;  // '+' 或无后缀 ⇒ 失败
        } else {  // 至少匹配上一次
          switch (*ep) {
            case '?': {  // 可选
              if (const char* res = match(ms, s + 1, ep + 1))
                s = res;
              else {
                p = ep + 1;
                goto init;  // else return match(ms, s, ep + 1)
              }
              break;
            }
            case '+':  // 1 次或更多
              s++;      // 已经匹配过一次
              [[fallthrough]];
            case '*':  // 0 次或更多（贪婪）
              s = max_expand(ms, s, p, ep);
              break;
            case '-':  // 0 次或更多（非贪婪）
              s = min_expand(ms, s, p, ep);
              break;
            default:  // 无后缀
              s++;
              p = ep;
              goto init;  // return match(ms, s + 1, ep)
          }
        }
        break;
      }
    }
  }
  // 落到这里两种来路：模式走完（s 就是匹配尾端 = 成功），或某个 case 把 s
  // 置成 nullptr（失败）。参考同形。
  ms.matchdepth++;
  return s;
}

/// prepstate（lstrlib.c:777）+ 锚剥离。**strip_anchor 的取舍是照抄来的**：
/// str_find_aux（:812）与 str_gsub（:955）剥 `^` 并把它当锚；
/// **gmatch 不剥**（:868 直接把原模式塞进 prepstate），所以 gmatch 的模式里
/// `^` 是个普通字符。这不是 bug，是参考的形状，本侧逐处对齐。
inline bool prep(MatchState& ms, std::string_view src, std::string_view pat,
                 bool strip_anchor) {
  ms.src = src;
  bool anchor = false;
  if (strip_anchor && !pat.empty() && pat.front() == '^') {
    anchor = true;
    pat = pat.substr(1);  // data() 仍指原缓冲，p_end 随之平移
  }
  ms.pat = pat;
  ms.reprep();
  return anchor;
}

/// 一次成功匹配的区间。**方言：半开 [start, end)**（DIALECT §2）。
struct MatchRange {
  std::int64_t start;
  std::int64_t end;
};

/// str_find_aux 的 do-while（lstrlib.c:820）：从 init 起逐位试，锚定只试一次。
/// 命中时 ms 里留着那一轮的捕获状态（调用方须在下次 reprep 前取走）。
inline bool search(MatchState& ms, bool anchor, std::int64_t init,
                   MatchRange& out) {
  const char* s1 = ms.src_init() + init;
  const char* const p = ms.pat.data();
  do {
    ms.reprep();
    if (const char* res = match(ms, s1, p)) {
      // Dialect: pos-site #814/#815 —— 参考 start 是 `s1 - s + 1`（1-based
      // 闭区间），方言去 +1；参考 end 是 `res - s`（1-based 闭），其数值
      // 恰好等于半开的尾端点，所以这一侧原样。
      out.start = s1 - ms.src_init();
      out.end = res - ms.src_init();
      return true;
    }
  } while (++s1 <= ms.src_end() && !anchor);
  return false;
}

/// 单个捕获的取值（get_onecapture，lstrlib.c:706）。
struct CapVal {
  bool is_position;      ///< 位置捕获 `()`：值是个数，不是子串
  std::int64_t off;      ///< 0-based 偏移
  std::int64_t len;      ///< 字节长度（位置捕获无意义）
};
inline CapVal one_capture(const MatchState& ms, int i, const char* s,
                          const char* e) {
  if (i >= ms.level) {
    if (i != 0) match_error(MatchErrKind::kInvalidCaptureIndex, i + 1);
    return {false, s - ms.src_init(), e - s};  // 无捕获时 0 号 = 整个匹配
  }
  const std::ptrdiff_t capl = ms.capture[i].len;
  if (capl == kCapUnfinished) match_error(MatchErrKind::kUnfinishedCapture);
  if (capl == kCapPosition)
    // Dialect: pos-site #718 —— 参考是 `init - src_init + 1`（1-based），
    // 方言去 +1：位置捕获与 find 的半开起点同轴（都是 0-based 偏移）。
    return {true, ms.capture[i].init - ms.src_init(), 0};
  return {false, ms.capture[i].init - ms.src_init(), capl};
}

/// push_captures 的 nlevels（lstrlib.c:745）：`find` 传 s=NULL ⇒ 就是 level；
/// `match`/`gmatch` 传整个匹配 ⇒ 没有捕获时算 1 个（整个匹配本身）。
inline int n_levels(const MatchState& ms, bool has_subject) {
  return (ms.level == 0 && has_subject) ? 1 : ms.level;
}

/// add_s（lstrlib.c:881）：展开替换串里的 `%%` / `%0` / `%n` 追加到 out。
/// 位置捕获的十进制文本走 append_int 回调——本模块**不依赖 lua.num**，
/// 因为"数字格式化只有一处实现"是 PLAN §4 的红线（格式化留在 lua.libs，
/// 那里本来就在用 num::int_tostr）。
template <class AppendInt>
inline void add_s(std::string& out, const MatchState& ms, const char* s,
                  const char* e, std::string_view repl, AppendInt&& append_int) {
  std::size_t begin = 0;
  while (begin < repl.size()) {
    const std::size_t p = repl.find(kLEsc, begin);
    if (p == std::string_view::npos) break;
    out.append(repl, begin, p - begin);
    const std::size_t q = p + 1;  // 跳过 '%'
    // 参考读 news[q]，越界时读到的是串自己的 '\0' ⇒ 下面按 '\0' 同形
    const char c = q < repl.size() ? repl[q] : '\0';
    if (c == kLEsc) {  // '%%'
      out += c;
    } else if (c == '0') {  // '%0' = 整个匹配
      // '%0' = 整个匹配。（写成 out.append(len, len) 会静默匹配到
      // append(size_type n, char c) 那个重载——这里必须是指针 + 长度。）
      out.append(ms.src.data() + (s - ms.src_init()),
                 static_cast<std::size_t>(e - s));
    } else if (std::isdigit(static_cast<unsigned char>(c))) {  // '%n'
      const CapVal cap = one_capture(ms, c - '1', s, e);
      if (cap.is_position)
        append_int(cap.off);  // 参考：位置早已被 get_onecapture 压栈
      else
        out.append(ms.src.data() + cap.off, static_cast<std::size_t>(cap.len));
    } else {
      match_error(MatchErrKind::kInvalidUseOfEsc);
    }
    begin = q + 1;
  }
  out.append(repl, begin, repl.size() - begin);
}

/// nospecials（lstrlib.c:755）：模式里是否一个特殊字符都没有。
/// 照抄那条 do-while 的**逐段**扫描：参考用 strpbrk + strlen，两者都在 NUL
/// 处停，所以 "a\\0b" 这种带内嵌 NUL 的模式要一段一段看（`upto +=
/// strlen(p+upto) + 1`）。用 string_view 一把 find_first_of 会把 NUL 之后的
/// 字节也算进去——那是行为偏差，不是简化。
inline bool nospecials(std::string_view p) {
  std::size_t upto = 0;
  do {
    std::size_t i = upto;
    for (; i < p.size() && p[i] != '\0'; i++)
      if (kSpecials.find(p[i]) != std::string_view::npos) return false;
    upto = i + 1;  // strlen(p+upto) + 1：跳过那个 NUL
  } while (upto <= p.size());
  return true;  // 一个特殊字符都没找到
}

}  // namespace lua::str
