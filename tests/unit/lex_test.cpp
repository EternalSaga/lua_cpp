// M3a 词法单元测试：钉住 llex.c 移植语义（lexdiff 已对参考验证），
// 供后续重构（peek 接入、M3b 解析器复用）作无参考回归。
#include <cstdint>
#include <expected>
#include <print>
#include <string>
#include <string_view>
#include <vector>

import lua.err;
import lua.lex;

static int g_total = 0, g_passed = 0;
#define CHECK(name, cond)                                      \
  do {                                                         \
    ++g_total;                                                 \
    if (cond) { ++g_passed; std::print("  PASS {}\n", name); } \
    else std::print("  FAIL {}\n", name);                      \
  } while (0)

using namespace lua::lex;

static std::expected<std::vector<Token>, SyntaxError> lexall(
    std::string_view src, std::string_view chunk = "=t") {
  Lexer lx(src, chunk);
  std::vector<Token> v;
  for (;;) {
    auto t = lx.next_token();
    if (!t) return std::unexpected(std::move(t.error()));
    v.push_back(std::move(*t));
    if (v.back().kind == TK_EOS) return v;
  }
}

static bool kinds(std::string_view src, const std::vector<int>& want) {
  auto r = lexall(src);
  if (!r) return false;
  if (r->size() != want.size()) return false;
  for (std::size_t i = 0; i < r->size(); i++)
    if ((*r)[i].kind != want[i]) return false;
  return true;
}

static std::string err_body(std::string_view src) {
  auto r = lexall(src);
  if (r) return "OK";
  return r.error().message;  // 含 "t:line: " 前缀（chunk "=t"）
}

int main() {
  std::print("== M3a lex ==\n");

  // L1: 基本 token 流与 seminfo
  {
    auto r = lexall("local x = 1.5 .. 'a'");
    bool ok = r && r->size() == 7;
    ok = ok && (*r)[0].kind == TK_LOCAL && (*r)[1].kind == TK_NAME &&
         (*r)[1].text == "x" && (*r)[2].kind == '=' &&
         (*r)[3].kind == TK_FLT && (*r)[3].n == 1.5 &&
         (*r)[4].kind == TK_CONCAT && (*r)[5].kind == TK_STRING &&
         (*r)[5].text == "a" && (*r)[6].kind == TK_EOS;
    CHECK("L1 token 流 + seminfo", ok);
  }

  // L2: 行号 0-based（方言 D1），四种换行序列各算一行
  {
    auto r = lexall("a\nb\r\nc\n\rd\n\ne");
    static constexpr int kWant[] = {0, 1, 2, 3, 5, 5};  // d 后两个换行；EOS 停末行
    bool ok = r && r->size() == 6;
    for (std::size_t i = 0; ok && i < 6; i++)
      ok = ok && (*r)[i].line == kWant[i];
    CHECK("L2 行号 0-based（\\n \\r\\n \\n\\r \\r）", ok);
  }

  // L3: 保留字表（D2：global 不是保留字）
  {
    bool ok = kinds("and", {TK_AND, TK_EOS}) &&
              kinds("while", {TK_WHILE, TK_EOS}) &&
              kinds("function", {TK_FUNCTION, TK_EOS}) &&
              kinds("global", {TK_NAME, TK_EOS}) &&
              kinds("and_", {TK_NAME, TK_EOS}) && kinds("_and", {TK_NAME, TK_EOS});
    CHECK("L3 保留字 + global 非保留（compat）", ok);
  }

  // L4: 短串转义族
  {
    auto r = lexall(R"("\x41\u{e9}\123\z
 x""\\\"\'")");
    bool ok = r && r->size() == 3 && (*r)[0].text == "A\xc3\xa9" "{x" &&
              // \123 = 十进制 123 = '{'（非 'S'！83 才是 \083）
              (*r)[1].kind == TK_STRING && (*r)[1].text == "\\\"'";
    CHECK("L4 转义族 \\x \\u \\ddd \\z \\\\ \\\" \\'", ok);
  }
  {
    auto r = lexall("\"\\\n\"");  // 反斜杠+真实换行 → '\n'
    CHECK("L4b 换行续行转义", r && r->size() == 2 && (*r)[0].text == "\n");
  }

  // L5: 长串/长注释
  {
    auto r = lexall("[[a]b]] [==[\nabc]==] [[x\r\ny]]");
    bool ok = r && r->size() == 4 && (*r)[0].text == "a]b" &&
              (*r)[1].text == "abc" && (*r)[2].text == "x\ny";
    CHECK("L5 长串层级/首换行/CRLF 归一", ok);
  }
  {
    bool ok = kinds("--[==[ ]]] ]==] 1", {TK_INT, TK_EOS}) &&
              kinds("-- x 1", {TK_EOS}) && kinds("--1", {TK_EOS}) &&
              kinds("-1", {'-', TK_INT, TK_EOS});
    CHECK("L5b 长注释跳过、短注释到行尾", ok);
  }

  // L6: 数字分类（与 str2num 一致；malformed 报错）
  {
    bool ok = kinds("0x1p4", {TK_FLT, TK_EOS}) &&
              kinds(".5", {TK_FLT, TK_EOS}) && kinds("3.", {TK_FLT, TK_EOS}) &&
              kinds("0xFFFFFFFFFFFFFFFF", {TK_INT, TK_EOS});
    auto r = lexall("12a");
    ok = ok && !r && r.error().body == "malformed number near '12a'";
    CHECK("L6 数字分类 + malformed", ok);
  }

  // L7: token_str 渲染（luaX_token2str 对照）
  CHECK("L7 token_str",
        token_str('+') == "'+'" && token_str(10) == "'<\\10>'" &&
            token_str(TK_AND) == "'and'" && token_str(TK_EOS) == "<eof>" &&
            token_str(TK_NAME) == "<name>" && token_str(TK_SHL) == "'<<'");

  // L8: chunk_id（luaO_chunkid 对照，LUA_IDSIZE=60）
  // **期望值全部来自参考实测**（/tmp/opencode/cid.c：直接链 liblua.a 调
  // luaO_chunkid）。这一组曾经"自洽地错着"：实现里 kFree 写成 60-13-1=46，
  // 断言照抄 46，两边一起错、网永远绿。参考的 bufflen 是
  // `60 - LL(PRE RETS POS) - 1 = 60 - 14 - 1 = 45`（LL 是 sizeof-1，而
  // PRE RETS POS 拼起来是 14 个字符），所以**保留 45 个**。
  {
    CHECK("L8a chunk_id 三形态",
      lua::chunk_id("=x") == "x" && lua::chunk_id("@a/b.lua") == "a/b.lua" &&
      lua::chunk_id("abc") == "[string \"abc\"]" &&
      lua::chunk_id("=?") == "?");  // 无 source 的 Proto 走 "=?"
    const std::string longat = "@" + std::string(70, 'q');
    CHECK("L8b chunk_id @ 截断（...+56，总长 59）",
      lua::chunk_id(longat) == "..." + std::string(56, 'q'));
    const std::string longeq = "=" + std::string(70, 'w');
    CHECK("L8c chunk_id = 截断（取前 59）",
      lua::chunk_id(longeq) == std::string(59, 'w'));
    CHECK("L8d chunk_id string 换行截断",
      lua::chunk_id("a\nb") == "[string \"a...\"]");
    // 45/44 是**保留与截断的分界**（参考实测：45 个仍带 "..."，44 个不带）
    CHECK("L8e chunk_id string 的 45/44 边界",
      lua::chunk_id(std::string(50, 'z')) == "[string \"" + std::string(45, 'z') + "...\"]" &&
      lua::chunk_id(std::string(45, 'z')) == "[string \"" + std::string(45, 'z') + "...\"]" &&
      lua::chunk_id(std::string(44, 'z')) == "[string \"" + std::string(44, 'z') + "\"]");
  }

  // L9: utf8_esc（luaO_utf8esc 对照）
  {
    auto enc = [](std::uint32_t x) {
      char b[8] = {};
      const int n = utf8_esc(b, x);
      return std::string(b + 8 - n, b + 8);
    };
    CHECK("L9 utf8_esc",
          enc(0x41) == "A" && enc(0x80) == "\xc2\x80" &&
              enc(0xe9) == "\xc3\xa9" && enc(0x7FF) == "\xdf\xbf" &&
              enc(0x800) == "\xe0\xa0\x80" && enc(0xFFFF) == "\xef\xbf\xbf" &&
              enc(0x10000) == "\xf0\x90\x80\x80");
  }

  // L10: 错误消息渲染（格式 = luaG_addinfo + lexerror，行 0-based）
  CHECK("L10a unfinished string",
        err_body("\"abc") == "t:0: unfinished string near <eof>");
  CHECK("L10b string 含换行（near 显示部分缓冲）",
        err_body("x = \"a\nb\"") == "t:0: unfinished string near '\"a'");
  CHECK("L10c unfinished long string（起始行）",
        err_body("[[abc") ==
            "t:0: unfinished long string (starting at line 0) near <eof>");
  CHECK("L10d 多行后错误行号",
        err_body("\n\n  \"abc") == "t:2: unfinished string near <eof>");
  CHECK("L10e invalid escape",
        err_body("\"\\q\"") == "t:0: invalid escape sequence near '\"\\q'");
  CHECK("L10f decimal escape 越界",
        err_body("\"\\256\"") == "t:0: decimal escape too large near '\"\\256\"'");
  CHECK("L10g \\u 缺右括号",
        err_body("\"\\u{41\"") == "t:0: missing '}' near '\"\\u{41\"'");
  CHECK("L10h 长串定界符残缺",
        err_body("[=x") == "t:0: invalid long string delimiter near '[='");
  CHECK("L10i 长注释未闭合",
        err_body("--[[") ==
            "t:0: unfinished long comment (starting at line 0) near <eof>");
  CHECK("L10j hex 数字期待",
        err_body("\"\\xg\"") == "t:0: hexadecimal digit expected near '\"\\xg'");

  // L11: near 文本在首个 NUL 截断（luaO_pushfstring %s 语义照抄）
  CHECK("L11 near 文本 NUL 截断",
        err_body("\"a\\x00b\n") == "t:0: unfinished string near '\"a'");

  // L12: 运算符组合（5.5：<< >> 存在；& | 不是运算符但词法照出单字符）
  CHECK("L12 运算符",
        kinds("a<<b>>c~d//e",
              {TK_NAME, TK_SHL, TK_NAME, TK_SHR, TK_NAME, '~', TK_NAME,
               TK_IDIV, TK_NAME, TK_EOS}) &&
            kinds("x&y|z", {TK_NAME, '&', TK_NAME, '|', TK_NAME, TK_EOS}));

  // L13: EOS 幂等
  {
    Lexer lx("", "=t");
    auto a = lx.next_token(), b = lx.next_token();
    CHECK("L13 EOS 后恒 EOS", a && b && a->kind == TK_EOS && b->kind == TK_EOS);
  }

  std::print("=== M3a lex: {}/{} ===\n", g_passed, g_total);
  return g_passed == g_total ? 0 : 1;
}
