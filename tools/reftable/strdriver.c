/* strdriver — 字符串位置差分参考端：经真 Lua 的 string.sub/byte/find
 * （plain=true）执行，输出与 ourstr.cpp 逐字节对拍。位置为参考系（1-based）。
 * 协议（pos 十进制，"n" = 省略该参数）：
 *   u <hexs> <i> <j>       → U <hex(sub)>
 *   b <hexs> <i> <j>       → B <v1> <v2> ... | B -（空区间）
 *   f <hexs> <hexp> <init> → F <s> <e> | F -（1-based 闭区间，参考原样）
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"
#include "lualib.h"

static void* alloc_f(void* ud, void* p, size_t o, size_t n) {
  (void)ud; (void)o;
  if (n == 0) { free(p); return NULL; }
  return realloc(p, n);
}
static void hexout(const unsigned char* p, size_t n) {
  for (size_t i = 0; i < n; i++) printf("%02x", p[i]);
}
static char* unhex(const char* s, size_t* len) {
  if (strcmp(s, "-") == 0) { *len = 0; char* b = malloc(1); b[0] = 0; return b; }
  size_t n = strlen(s) / 2;
  char* b = malloc(n + 1);
  for (size_t i = 0; i < n; i++) {
    unsigned v;
    sscanf(s + 2 * i, "%2x", &v);
    b[i] = (char)v;
  }
  b[n] = '\0';
  *len = n;
  return b;
}
static void pushfn(lua_State* L, const char* fn) {  /* 栈上只留函数 */
  lua_getglobal(L, "string");
  lua_getfield(L, -1, fn);
  lua_remove(L, -2);
}
static int pushpos(lua_State* L, const char* tok) {  /* "n"→不压；返回压入数 */
  if (strcmp(tok, "n") == 0) return 0;
  lua_pushinteger(L, atoll(tok));
  return 1;
}
static void pushnil_(lua_State* L) { lua_pushnil(L); }

int main(void) {
  lua_State* L = lua_newstate(alloc_f, NULL, 0x5EED1234u);
  luaL_openlibs(L);
  char arg[8192], t1[4096], t2[2048], t3[2048];
  while (fgets(arg, sizeof arg, stdin)) {
    if (sscanf(arg, " u %4095s %2047s %2047s", t1, t2, t3) == 3) {
      size_t l; char* s = unhex(t1, &l);
      pushfn(L, "sub");
      lua_pushlstring(L, s, l);
      int n = 1 + pushpos(L, t2) + pushpos(L, t3);
      lua_call(L, n, LUA_MULTRET);
      size_t ol; const char* o = lua_tolstring(L, -1, &ol);
      printf("U "); hexout((const unsigned char*)o, ol); printf("\n");
      lua_pop(L, lua_gettop(L)); free(s);
    } else if (sscanf(arg, " b %4095s %2047s %2047s", t1, t2, t3) == 3) {
      size_t l; char* s = unhex(t1, &l);
      pushfn(L, "byte");
      lua_pushlstring(L, s, l);
      int n = 1 + pushpos(L, t2) + pushpos(L, t3);
      lua_call(L, n, LUA_MULTRET);
      int nret = lua_gettop(L);
      if (nret == 0) printf("B -\n");
      else {
        printf("B");
        for (int i = 1; i <= nret; i++)
          printf(" %lld", (long long)lua_tointeger(L, i));
        printf("\n");
      }
      lua_pop(L, nret); free(s);
    } else if (sscanf(arg, " f %4095s %2047s %2047s", t1, t2, t3) == 3) {
      size_t ls, lp; char* s = unhex(t1, &ls); char* p = unhex(t2, &lp);
      pushfn(L, "find");
      lua_pushlstring(L, s, ls);
      lua_pushlstring(L, p, lp);
      if (strcmp(t3, "n") == 0) pushnil_(L); else pushpos(L, t3);
      lua_pushboolean(L, 1);    /* plain = true */
      lua_call(L, 4, LUA_MULTRET);
      if (!lua_isnumber(L, -1)) printf("F -\n");  /* fail 是 false */
      else printf("F %lld %lld\n", (long long)lua_tointeger(L, -2),
                  (long long)lua_tointeger(L, -1));
      lua_pop(L, lua_gettop(L)); free(s); free(p);
    } else if (arg[0] != '\n') { fprintf(stderr, "bad: %s", arg); return 1; }
  }
  lua_close(L);
  return 0;
}
