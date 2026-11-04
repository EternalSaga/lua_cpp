// llex.c（Lua 5.5.1）的忠实移植 + 0-based 方言改造（M3a，ADR-0010）。
//
// 方言改动（可观测面，全部锚定 `// Dialect:` 注释）：
//   D1 行号 0-based：linenumber 从 0 起（参考从 1）；错误消息里的行号
//      （前缀 `chunk:line:` 与 "starting at line N"）随之 0-based。
//   D2 默认 LUA_COMPAT_GLOBAL=1（luaconf.h:344）——"global" 不是保留字，
//      按 TK_NAME 出词法（参考 luaX_init 先标 reserved、setinput 再
//      glbn->extra=0，净效果恒非保留）。方言只支持默认构建，保留字表
//      直接不含 global；TK_GLOBAL 枚举保留给 M3b 解析器的上下文识别。
// 不移植（内部行为，ADR-0009 判据）：save 的 1.5x 扩容与
//   "lexical element too long"（std::string 下不可达）；字符串驻留/
//   anchorstr（GC 关注点，M4 常量池处理）；"chunk has too many lines"
//   （INT_MAX 不可达）。
// 错误通道：宪法 4——词法层用 std::expected，SyntaxError 携带渲染好的
//   完整消息（格式逐字节对齐 luaG_addinfo + lexerror：
//   "chunkid:line: msg near 'tok'"，chunkid 按 luaO_chunkid）。
module;
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <optional>
#include <string>
#include <string_view>

export module lua.lex;

import lua.err;
import lua.num;

export namespace lua::lex {

inline constexpr int kEoz = -1;               // EOZ（lzio.h:16）
inline constexpr int kFirstReserved = 256;    // UCHAR_MAX + 1（llex.h:20）

/// Token 编码逐值镜像 llex.h enum RESERVED（单字符 = 自身码值）。
enum Kind : int {
  TK_AND = kFirstReserved, TK_BREAK,
  TK_DO, TK_ELSE, TK_ELSEIF, TK_END, TK_FALSE, TK_FOR, TK_FUNCTION,
  TK_GLOBAL, TK_GOTO, TK_IF, TK_IN, TK_LOCAL, TK_NIL, TK_NOT, TK_OR,
  TK_REPEAT, TK_RETURN, TK_THEN, TK_TRUE, TK_UNTIL, TK_WHILE,
  TK_IDIV, TK_CONCAT, TK_DOTS, TK_EQ, TK_GE, TK_LE, TK_NE,
  TK_SHL, TK_SHR,
  TK_DBCOLON, TK_EOS,
  TK_FLT, TK_INT, TK_NAME, TK_STRING,
};

/// luaX_tokens（llex.c:45）——机械提取自参考源（gen_toknames.py 校验）。
inline constexpr const char* kTokenNames[] = {
    "and", "break", "do", "else", "elseif",
    "end", "false", "for", "function", "global", "goto", "if",
    "in", "local", "nil", "not", "or", "repeat",
    "return", "then", "true", "until", "while",
    "//", "..", "...", "==", ">=", "<=", "~=",
    "<<", ">>", "::", "<eof>",
    "<number>", "<integer>", "<name>", "<string>"};

/// luaX_token2str（llex.c:87）：单字符 "'c'" / 控制符 "'<\\%d>'"；
/// 保留字与符号加引号；EOS/数字/名字/串裸写。
inline std::string token_str(int token) {
  if (token < kFirstReserved) {
    if (token >= 0x20 && token < 0x7f)  // lisprint，C locale
      return std::string("'") + static_cast<char>(token) + "'";
    char buf[16];
    std::snprintf(buf, sizeof buf, "'<\\%d>'", token);
    return buf;
  }
  const char* s = kTokenNames[token - kFirstReserved];
  if (token < TK_EOS) return std::string("'") + s + "'";
  return s;
}

/// 词法错误：line 为方言 0-based；message 已渲染完整前缀（对拍面）。
struct SyntaxError {
  std::int64_t line;
  std::string body;     // "msg near 'tok'"（不含 chunk:line: 前缀）
  std::string message;  // 完整渲染
  /// 出错 token 的字节区间（半开）。**编辑器面**（LSP/DAP/高亮）用它把
  /// 0-based 行号落到精确的列上；差分网只看 message，不受影响。
  /// 0/0 = 这条错误没有 token 位置（例如语义错误通道），调用方按行首处理。
  std::size_t offset = 0, end = 0;
};

struct Token {
  int kind = TK_EOS;
  std::int64_t line = 0;  // 词法返回时的 linenumber（多行长串=结束行，
                          //  与参考 luaX_next 后读 ls.linenumber 一致）
  std::size_t offset = 0;  // token 首字符的字节偏移（AST Span 用；
                           //  TK_EOS = 源码长度）
  std::size_t end = 0;     // **半开的尾偏移**（= 首字符 + token 长度）。
                           //  AST 的 Span.end 用它：转换器要在原文上做定点
                           //  替换，端点含进空白/注释就会吃掉它们（M8 波 7）。
  std::string text;       // TK_NAME 词素 / TK_STRING 解码字节
  std::int64_t i = 0;     // TK_INT
  double n = 0;           // TK_FLT
};

/// luaO_utf8esc（lobject.c）：\u{XX} 码点 → UTF-8 字节（逆向写入 8 字节
/// 缓冲尾部）。>0x7F 的编码规则逐位照抄（含超范围码点的"合法"宽编码——
/// 5.5 词法不校验 U+D800/0x10FFFF，校验在 utf8lib 层）。
inline int utf8_esc(char* buff, std::uint32_t x) {
  int n = 1;
  if (x < 0x80)
    buff[7] = static_cast<char>(x);
  else {
    unsigned int mfb = 0x3f;
    do {
      buff[8 - (n++)] = static_cast<char>(0x80 | (x & 0x3f));
      x >>= 6;
      mfb >>= 1;
    } while (x > mfb);
    buff[8 - n] = static_cast<char>((~mfb << 1) | x);
  }
  return n;
}

/// 词法器（内存缓冲输入；流式 reader 与 BOM 跳过属加载层，M6/M7）。
class Lexer {
 public:
  Lexer(std::string_view source, std::string_view chunkname)
      : src_(source), chunkid_(chunk_id(chunkname)) {
    nextchar();  // current = 首字符（f_parser 的 zgetc 语义；BOM 不在此层）
  }

  /// **当前游标字符 cur_ 的字节偏移**。nextchar 的不变式是
  /// `cur_ == src[pos_ - 1]`（读一个、进一个），所以 cur_ 的偏移是 pos_-1；
  /// 到源码末尾时 nextchar 不再前进（cur_ = kEoz），偏移就是 pos_。
  /// token 的尾偏移（半开）= **第一个不属于它的字符的偏移** = cur_off()。
  /// （别写成 pos_：llex 返回时 cur_ 已经是 token 之后的那个字符，pos_ 比它
  /// 又大一 ⇒ 会把 token 后面那个字符算进节点。实测 `t ` 的 span 成了 [30,32)。）
  std::size_t cur_off() const { return cur_ == kEoz ? pos_ : pos_ - 1; }

  /// luaX_next：返回下一个 token；出错 unexpected（此后不可恢复续读，
  /// 与参考 longjmp 语义一致）。
  std::expected<Token, SyntaxError> next_token() {
    last_line_ = line_;  // luaX_next: lastline = linenumber
    auto t = llex();
    if (t) {
      t->line = line_;
      t->offset = tok_start_;
      t->end = cur_off();
    }
    return t;
  }

  // ---------- 解析器接口（luaX_next/luaX_lookahead 的有状态镜像） ----------
  /// luaX_next：消费到 t_。lookahead 存在则优先消费（llex 不再调用，
  /// 但 lastline 语义照参考：先置）。
  std::expected<void, SyntaxError> advance() {
    last_line_ = line_;
    if (has_look_) {
      t_ = std::move(look_);
      has_look_ = false;
      return {};
    }
    auto t = llex();
    if (!t) return std::unexpected(std::move(t.error()));
    t->line = line_;
    t->offset = tok_start_;
    // **token 尾偏移**（半开）。llex 的每条返回路径都恰好消费到 token 的最后一
    // 个字符（pos_ 已越过它），所以这里直接取 pos_。AST 的 Span.end 用它，
    // 而不是"下一个 token 的首字符"——后者会把 token 之间的空白/注释算进节点，
    // M8 的转换器要在原文上做定点替换，端点不精确就会吃掉注释。
    t->end = cur_off();
    t_ = std::move(*t);
    return {};
  }
  /// luaX_lookahead：预读一个 token（参考无双重 peek 防护——release 下
  /// 覆盖 lookahead；照抄）。⚠️ 副作用：llex 重置 buff_，peek 之后对
  /// 当前 token 渲染 near 文本会显示 peeked 的缓冲——参考同款 quirk，
  /// 差分网语料（parsegen）避开触发面。
  std::expected<int, SyntaxError> peek() {
    auto t = llex();
    if (!t) return std::unexpected(std::move(t.error()));
    t->line = line_;
    t->offset = tok_start_;
    t->end = cur_off();
    look_ = std::move(*t);
    has_look_ = true;
    return look_.kind;
  }
  const Token& t() const { return t_; }
  std::int64_t t_line() const { return t_.line; }

  /// luaX_syntaxerror（llex.c:124）：以当前 token 渲染 near 文本。
  SyntaxError syntax_error(std::string msg) const {
    return error(std::move(msg), t_.kind);
  }
  /// luaK_semerror（lcode.c:43）通道：语义错误**去掉 near** 且行号回退到
  /// lastline（最后消费 token 的行）——与语法错误分通道。
  SyntaxError sem_error(std::string msg) const {
    SyntaxError e;
    e.line = last_line_;
    e.body = std::move(msg);
    e.message = chunkid_ + ":" + std::to_string(e.line) + ": " + e.body;
    // 语义错误没有 near token；用最后消费的 token 的位置兜底（编辑器面）。
    e.offset = t_.offset;
    e.end = t_.end;
    return e;
  }
  /// error_expected 用：以任意 token 渲染（不含 near）。
  SyntaxError error_at(std::string msg, int token) const {
    return error(std::move(msg), token);
  }

  std::int64_t line() const { return line_; }       // 方言：0-based
  std::int64_t last_line() const { return last_line_; }

 private:
  // ---------- 字符原语（zgetc/save/check_next*） ----------
  int cur_ = 0;
  std::size_t pos_ = 0;
  std::string_view src_;
  std::string buff_;  // 镜像 Mbuffer：错误消息 near 文本可观测
  std::int64_t line_ = 0;
  std::int64_t last_line_ = 0;
  std::string chunkid_;
  std::size_t tok_start_ = 0;  // 当前 token 首字符偏移（Span 用）
  Token t_;                    // 解析器接口的当前 token
  Token look_;                 // luaX_lookahead 缓冲
  bool has_look_ = false;

  void nextchar() {  // next(ls)
    cur_ = pos_ < src_.size() ? static_cast<unsigned char>(src_[pos_++])
                              : kEoz;
  }
  void save(int c) { buff_.push_back(static_cast<char>(c)); }
  void save_advance() {
    save(cur_);
    nextchar();
  }
  void buff_remove(std::size_t n) { buff_.resize(buff_.size() - n); }
  bool check_next1(int c) {
    if (cur_ == c) { nextchar(); return true; }
    return false;
  }
  bool check_next2(const char* set) {
    if (cur_ == static_cast<unsigned char>(set[0]) ||
        cur_ == static_cast<unsigned char>(set[1])) {
      save_advance();
      return true;
    }
    return false;
  }
  static bool is_nl(int c) { return c == '\n' || c == '\r'; }
  static bool is_alpha(int c) {  // lislalpha：C locale 字母 + '_'
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
  }
  static bool is_alnum(int c) { return is_alpha(c) || num::cisdigit(static_cast<char>(c)); }

  /// inclinenumber：\n、\r、\n\r、\r\n 均算一行。
  void incline() {
    const int old = cur_;
    nextchar();
    if (is_nl(cur_) && cur_ != old) nextchar();
    line_++;  // Dialect: D1（参考 ++linenumber 从 1；方言从 0）
  }

  // ---------- 错误渲染（lexerror:116 + txtToken:104） ----------
  std::string txt_token(int token) const {
    switch (token) {
      case TK_NAME: case TK_STRING: case TK_FLT: case TK_INT:
        // luaO_pushfstring "%s"：buff_ 首个 NUL 截断（忠实照抄）
        return "'" + std::string(buff_.c_str()) + "'";
      default:
        return token_str(token);
    }
  }
  SyntaxError error(std::string msg, int token) const {
    SyntaxError e;
    e.line = line_;
    e.body = std::move(msg);
    if (token != 0) e.body += " near " + txt_token(token);
    e.message = chunkid_ + ":" + std::to_string(e.line) + ": " + e.body;
    e.offset = tok_start_;
    e.end = cur_off();
    return e;
  }

  // ---------- 数字（read_numeral:244） ----------
  std::expected<Token, SyntaxError> read_numeral() {
    const char* expo = "Ee";
    const int first = cur_;
    save_advance();
    if (first == '0' && check_next2("xX")) expo = "Pp";
    for (;;) {
      if (check_next2(expo))
        check_next2("-+");
      else if (num::cisxdigit(static_cast<char>(cur_)) || cur_ == '.')
        save_advance();
      else
        break;
    }
    if (cur_ >= 0 && is_alpha(cur_)) save_advance();  // 数字贴字母：强制错
    const auto r = num::str2num(buff_.c_str());
    if (r.kind == num::Num_result::none)
      return std::unexpected(error("malformed number", TK_FLT));
    Token t;
    if (r.kind == num::Num_result::integer) {
      t.kind = TK_INT;
      t.i = r.i;
    } else {
      t.kind = TK_FLT;
      t.n = r.n;
    }
    return t;
  }

  // ---------- 长括号（skip_sep:282 / read_long_string:297） ----------
  std::size_t skip_sep() {
    std::size_t count = 0;
    const int s = cur_;
    save_advance();
    while (cur_ == '=') { save_advance(); count++; }
    return (cur_ == s) ? count + 2 : (count == 0 ? 1 : 0);
  }

  /// out 非空 = 长字符串；空 = 长注释（跳过）。返回 nullopt = 成功。
  std::optional<SyntaxError> read_long_string(std::string* out,
                                              std::size_t sep) {
    const std::int64_t line = line_;  // 错误消息用起始行
    save_advance();                   // 跳过第 2 个 '['
    if (is_nl(cur_)) incline();       // 串首换行跳过
    for (;;) {
      switch (cur_) {
        case kEoz: {
          std::string msg =
              std::string("unfinished long ") + (out ? "string" : "comment") +
              " (starting at line " + std::to_string(line) + ")";  // Dialect: D1
          return error(msg, TK_EOS);
        }
        case ']':
          if (skip_sep() == sep) {
            save_advance();  // 跳过第 2 个 ']'
            if (out) *out = buff_.substr(sep, buff_.size() - 2 * sep);
            return std::nullopt;
          }
          break;
        case '\n':
        case '\r':
          save('\n');
          incline();
          if (!out) buff_.clear();  // 注释不留内容
          break;
        default:
          if (out) save_advance(); else nextchar();
      }
    }
  }

  // ---------- 短串转义（llex.c:336-401） ----------
  /// esccheck（llex.c:336）：失败时把当前字符入缓冲（near 文本用），再出错。
  std::optional<SyntaxError> esc_check(bool ok, std::string_view msg) {
    if (ok) return std::nullopt;
    if (cur_ != kEoz) save_advance();
    return error(std::string(msg), TK_STRING);
  }
  std::expected<int, SyntaxError> gethexa() {
    save_advance();
    if (auto e = esc_check(num::cisxdigit(static_cast<char>(cur_)),
                           "hexadecimal digit expected"))
      return std::unexpected(std::move(*e));
    return num::hexval(static_cast<char>(cur_));
  }
  std::expected<int, SyntaxError> readhexaesc() {
    auto r = gethexa();
    if (!r) return r;
    auto r2 = gethexa();
    if (!r2) return std::unexpected(std::move(r2.error()));
    const int v = (*r << 4) + *r2;
    buff_remove(2);  // 移除已存的两个十六进制字符
    return v;
  }
  std::expected<std::uint32_t, SyntaxError> readutf8esc() {
    save_advance();    // 跳过 'u'
    std::size_t i = 4;  // 待移除字符数："\u{X"
    if (auto e = esc_check(cur_ == '{', "missing '{'"))
      return std::unexpected(std::move(*e));
    auto r0 = gethexa();  // 至少一个数字
    if (!r0) return std::unexpected(std::move(r0.error()));
    std::uint32_t r = static_cast<std::uint32_t>(*r0);
    for (save_advance(); num::cisxdigit(static_cast<char>(cur_));
         save_advance()) {
      i++;
      if (auto e = esc_check(r <= (0x7FFFFFFFu >> 4), "UTF-8 value too large");
          e)
        return std::unexpected(std::move(*e));
      r = (r << 4) + static_cast<std::uint32_t>(num::hexval(static_cast<char>(cur_)));
    }
    if (auto e = esc_check(cur_ == '}', "missing '}'"))
      return std::unexpected(std::move(*e));
    nextchar();  // 跳过 '}'
    buff_remove(i);
    return r;
  }
  std::expected<int, SyntaxError> readdecesc() {
    int r = 0, i = 0;
    for (; i < 3 && num::cisdigit(static_cast<char>(cur_)); i++) {
      r = 10 * r + cur_ - '0';
      save_advance();
    }
    if (auto e = esc_check(r <= 0xFF /*UCHAR_MAX*/, "decimal escape too large");
        e)
      return std::unexpected(std::move(*e));
    buff_remove(static_cast<std::size_t>(i));
    return r;
  }

  // ---------- 短串（read_string:404） ----------
  std::optional<SyntaxError> read_string(std::string* out, int del) {
    save_advance();  // 保留定界符（错误消息用）
    while (cur_ != del) {
      switch (cur_) {
        case kEoz: return error("unfinished string", TK_EOS);
        case '\n':
        case '\r': return error("unfinished string", TK_STRING);
        case '\\': {
          save_advance();  // 保留 '\\'（错误消息用）
          int c = 0;
          bool only_save = false, no_save = false;
          switch (cur_) {
            case 'a': c = '\a'; break;
            case 'b': c = '\b'; break;
            case 'f': c = '\f'; break;
            case 'n': c = '\n'; break;
            case 'r': c = '\r'; break;
            case 't': c = '\t'; break;
            case 'v': c = '\v'; break;
            case 'x': {
              auto v = readhexaesc();
              if (!v) return std::move(v.error());
              c = *v;
              break;
            }
            case 'u': {
              auto v = readutf8esc();
              if (!v) return std::move(v.error());
              char u8buf[8];  // UTF8BUFFSZ
              for (int n = utf8_esc(u8buf, *v); n > 0; n--)
                save(u8buf[8 - n]);
              no_save = true;  // goto no_save
              break;
            }
            case '\n':
            case '\r':
              incline();
              c = '\n';
              only_save = true;
              break;
            case '\\': case '"': case '\'': c = cur_; break;
            case kEoz: no_save = true; break;  // 下轮循环报错
            case 'z': {
              buff_remove(1);  // 移除 '\\'
              nextchar();       // 跳过 'z'
              while (cur_ == ' ' || (cur_ >= '\t' && cur_ <= '\r')) {
                if (is_nl(cur_)) incline(); else nextchar();
              }
              no_save = true;
              break;
            }
            default: {
              if (auto e = esc_check(cur_ >= 0 && num::cisdigit(static_cast<char>(cur_)),
                                     "invalid escape sequence"))
                return std::move(*e);
              auto v = readdecesc();
              if (!v) return std::move(v.error());
              c = *v;
              only_save = true;
              break;
            }
          }
          if (!no_save) {
            if (!only_save) nextchar();  // read_save: next(ls)
            buff_remove(1);             // 移除 '\\'
            save(c);
          }
          break;
        }
        default: save_advance();
      }
    }
    save_advance();  // 跳过定界符
    *out = buff_.substr(1, buff_.size() - 2);
    return std::nullopt;
  }

  // ---------- 主循环（llex:467） ----------
  std::expected<Token, SyntaxError> llex() {
    buff_.clear();  // luaZ_resetbuffer
    for (;;) {
      // token 首字符偏移：空白/注释分支会循环回来刷新它
      tok_start_ = pos_ > 0 ? pos_ - 1 : 0;
      switch (cur_) {
        case '\n': case '\r': incline(); break;
        case ' ': case '\f': case '\t': case '\v': nextchar(); break;
        case '-': {
          nextchar();
          if (cur_ != '-') return token_of('-');
          nextchar();
          if (cur_ == '[') {  // 长注释？
            const std::size_t sep = skip_sep();
            buff_.clear();  // skip_sep 可能脏了缓冲
            if (sep >= 2) {
              if (auto e = read_long_string(nullptr, sep); e)
                return std::unexpected(std::move(*e));
              buff_.clear();
              break;
            }
          }
          while (!is_nl(cur_) && cur_ != kEoz) nextchar();  // 短注释
          break;
        }
        case '[': {
          const std::size_t sep = skip_sep();
          if (sep >= 2) {
            Token t;
            if (auto e = read_long_string(&t.text, sep); e)
              return std::unexpected(std::move(*e));
            t.kind = TK_STRING;
            return t;
          } else if (sep == 0)
            return std::unexpected(
                error("invalid long string delimiter", TK_STRING));
          return token_of('[');
        }
        case '=':
          nextchar();
          if (check_next1('=')) return token_of(TK_EQ);
          return token_of('=');
        case '<':
          nextchar();
          if (check_next1('=')) return token_of(TK_LE);
          if (check_next1('<')) return token_of(TK_SHL);
          return token_of('<');
        case '>':
          nextchar();
          if (check_next1('=')) return token_of(TK_GE);
          if (check_next1('>')) return token_of(TK_SHR);
          return token_of('>');
        case '/':
          nextchar();
          if (check_next1('/')) return token_of(TK_IDIV);
          return token_of('/');
        case '~':
          nextchar();
          if (check_next1('=')) return token_of(TK_NE);
          return token_of('~');
        case ':':
          nextchar();
          if (check_next1(':')) return token_of(TK_DBCOLON);
          return token_of(':');
        case '"': case '\'': {
          Token t;
          if (auto e = read_string(&t.text, cur_); e)
            return std::unexpected(std::move(*e));
          t.kind = TK_STRING;
          return t;
        }
        case '.': {
          save_advance();
          if (check_next1('.')) {
            if (check_next1('.')) return token_of(TK_DOTS);
            return token_of(TK_CONCAT);
          } else if (!num::cisdigit(static_cast<char>(cur_)))
            return token_of('.');
          return read_numeral();
        }
        case '0': case '1': case '2': case '3': case '4':
        case '5': case '6': case '7': case '8': case '9':
          return read_numeral();
        case kEoz:
          return token_of(TK_EOS);
        default: {
          if (cur_ >= 0 && is_alpha(cur_)) {  // 名字或保留字
            do save_advance(); while (cur_ >= 0 && is_alnum(cur_));
            if (auto kw = reserved_of(buff_))  // Dialect: D2（无 global）
              return token_of(*kw);
            Token t;
            t.kind = TK_NAME;
            t.text = buff_;
            return t;
          } else {  // 单字符 token（'+' '*' '%' '{' '}' ...）
            const int c = cur_;
            nextchar();
            return token_of(c);
          }
        }
      }
    }
  }

  static std::optional<int> reserved_of(std::string_view s) {
    // luaX_tokens 前 23 项去 "global"（Dialect: D2）
    struct Kw { std::string_view name; int kind; };
    static constexpr Kw kTable[] = {
        {"and", TK_AND},   {"break", TK_BREAK}, {"do", TK_DO},
        {"else", TK_ELSE}, {"elseif", TK_ELSEIF}, {"end", TK_END},
        {"false", TK_FALSE}, {"for", TK_FOR},   {"function", TK_FUNCTION},
        {"goto", TK_GOTO}, {"if", TK_IF},       {"in", TK_IN},
        {"local", TK_LOCAL}, {"nil", TK_NIL},   {"not", TK_NOT},
        {"or", TK_OR},     {"repeat", TK_REPEAT}, {"return", TK_RETURN},
        {"then", TK_THEN}, {"true", TK_TRUE},   {"until", TK_UNTIL},
        {"while", TK_WHILE},
    };
    for (const auto& k : kTable)
      if (k.name == s) return k.kind;
    return std::nullopt;
  }

  static Token token_of(int kind) {
    Token t;
    t.kind = kind;
    return t;
  }
};

}  // namespace lua::lex
