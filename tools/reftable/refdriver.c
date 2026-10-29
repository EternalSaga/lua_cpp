/* refdriver — 差分 harness 参考端：以固定 seed 在真 Lua 5.5.1（liblua.a）
 * 上执行操作 DSL，输出可逐字节对拍的观测序列。
 *
 * 用法：refdriver <seed-hex> < ops.txt
 *
 * DSL（每行一 op；k/v 域：i:<int> | s:<str> | b:0|1 | f:<C99 hexfloat> | n）：
 *   new          t = {}（重置）
 *   s <k> <v>    t[k] = v（v=n 即删除）
 *   g <k>        输出 "V <v>"（v=n 表示 nil）
 *   pairs        按 next 序输出 "K <k>"（与 pairs() 同遍历）
 *   len          输出 "N <#t>"（rawlen，无元表 ⇒ 同 #t）
 *
 * 对拍协议（ADR-0009 / PLAN §5）：
 *   order 模式日志只用串/bool/非整浮点键——方言平移不触碰其哈希与桶位，
 *   双方输出必须逐字节一致（验证 hash/mainposition/rehash 布局/next 序，
 *   含 #t——哈希部分全同时 hash_search 探测亦同）；
 *   mixed 模式含整数键——数组归属随 0-based 平移，只对拍成员/取值
 *   （键经 k→k-1 映射）；#t 有洞时为"任一合法 border"且探测随哈希部分
 *   布局变，平移后合法地不可比（ltable.c:1241 hash_search 消费 seed）。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

static void* alloc_f(void* ud, void* ptr, size_t osize, size_t nsize) {
  (void)ud; (void)osize;
  if (nsize == 0) { free(ptr); return NULL; }
  return realloc(ptr, nsize);
}

/* 栈顶压入 DSL 词面值；返回 0 表示解析失败 */
static int push_lit(lua_State* L, const char* tok) {
  if (strcmp(tok, "n") == 0) lua_pushnil(L);
  else if (strncmp(tok, "i:", 2) == 0) lua_pushinteger(L, atoll(tok + 2));
  else if (strncmp(tok, "s:", 2) == 0) lua_pushstring(L, tok + 2);
  else if (strncmp(tok, "b:", 2) == 0) lua_pushboolean(L, tok[2] - '0');
  else if (strncmp(tok, "f:", 2) == 0) {  /* C99 hexfloat，往返精确 */
    lua_Number n;
    if (sscanf(tok + 2, "%la", &n) != 1) return 0;
    lua_pushnumber(L, n);
  }
  else return 0;
  return 1;
}

/* 栈顶值 → DSL 词面值 */
static void fmt_lit(lua_State* L, int idx, char* buf, size_t sz) {
  switch (lua_type(L, idx)) {
    case LUA_TNIL: snprintf(buf, sz, "n"); break;
    case LUA_TBOOLEAN:
      snprintf(buf, sz, "b:%d", lua_toboolean(L, idx) ? 1 : 0); break;
    case LUA_TNUMBER:
      if (lua_isinteger(L, idx))
        snprintf(buf, sz, "i:%lld", (long long)lua_tointeger(L, idx));
      else
        snprintf(buf, sz, "f:%a", lua_tonumber(L, idx));
      break;
    case LUA_TSTRING: {
      size_t l; const char* s = lua_tolstring(L, idx, &l);
      snprintf(buf, sz, "s:%.*s", (int)l, s); break;
    }
    default: snprintf(buf, sz, "t"); /* 键域外类型：显式可见 */ break;
  }
}

int main(int argc, char** argv) {
  if (argc < 2) { fprintf(stderr, "usage: refdriver <seed-hex>\n"); return 2; }
  unsigned seed = (unsigned)strtoul(argv[1], NULL, 16);
  lua_State* L = lua_newstate(alloc_f, NULL, seed);
  if (!L) { fprintf(stderr, "lua_newstate failed\n"); return 1; }
  lua_newtable(L);  /* 槽 1 = t */

  char line[512], a[300], b[300], buf[320];
  while (fgets(line, sizeof line, stdin)) {
    if (strncmp(line, "new", 3) == 0) {
      lua_newtable(L); lua_replace(L, 1);
    } else if (sscanf(line, "s %299s %299s", a, b) == 2) {
      if (!push_lit(L, a) || !push_lit(L, b)) { fprintf(stderr, "bad op: %s", line); return 1; }
      lua_settable(L, 1);
    } else if (sscanf(line, "g %299s", a) == 1) {
      if (!push_lit(L, a)) { fprintf(stderr, "bad op: %s", line); return 1; }
      lua_gettable(L, 1);
      fmt_lit(L, -1, buf, sizeof buf); printf("V %s\n", buf);
      lua_pop(L, 1);
    } else if (strncmp(line, "pairs", 5) == 0) {
      lua_pushnil(L);
      while (lua_next(L, 1) != 0) {  /* 同 pairs：next 序 */
        fmt_lit(L, -2, buf, sizeof buf); printf("K %s\n", buf);
        lua_pop(L, 1);  /* 弹值留键 */
      }
    } else if (strncmp(line, "len", 3) == 0) {
      printf("N %lld\n", (long long)lua_rawlen(L, 1));
    } else if (line[0] == '\n' || line[0] == '#') {
      /* 空行/注释 */
    } else { fprintf(stderr, "bad op: %s", line); return 1; }
  }
  lua_close(L);
  return 0;
}
