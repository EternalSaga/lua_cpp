/* floatdriver — 浮点 I/O 差分参考端：tostring 走 lua_pushnumber +
 * lua_tolstring（即 luaO_tostring → tostringbuffFloat 本尊）；tonumber 走
 * luaO_str2num（int 优先再 float，5.5 手写解析器）。
 * 协议（与 ourfloat.cpp 逐字节对拍）：
 *   f <u64dec>  → T <hex(tostring(float) bytes)>
 *   i <u64dec>  → T <hex(tostring(int) bytes)>
 *   p <hexstr>  → P i <u64dec> | P f <u64dec> | P -
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lua.h"
#include "llimits.h"
#include "lobject.h"

static void* alloc_f(void* ud, void* ptr, size_t o, size_t n) {
  (void)ud; (void)o;
  if (n == 0) { free(ptr); return NULL; }
  return realloc(ptr, n);
}

static void hexout(const unsigned char* p, size_t n) {
  for (size_t i = 0; i < n; i++) printf("%02x", p[i]);
}

static char* unhex(const char* s) {  /* 偶长 hex → NUL 结尾新串；"-" = 空串 */
  size_t n = strcmp(s, "-") == 0 ? 0 : strlen(s) / 2;
  char* b = malloc(n + 1);
  for (size_t i = 0; i < n; i++) {
    unsigned v;
    sscanf(s + 2 * i, "%2x", &v);
    b[i] = (char)v;
  }
  b[n] = '\0';
  return b;
}

int main(void) {
  lua_State* L = lua_newstate(alloc_f, NULL, 0x5EED1234u);
  char arg[4096], hexs[4096];
  unsigned long long v;
  while (fgets(arg, sizeof arg, stdin)) {
    if (sscanf(arg, " f %llu", &v) == 1) {
      union { unsigned long long u; double d; } cv;
      cv.u = v;
      lua_pushnumber(L, cv.d);
      size_t len; const char* s = lua_tolstring(L, -1, &len);
      printf("T "); hexout((const unsigned char*)s, len); printf("\n");
      lua_pop(L, 1);
    } else if (sscanf(arg, " i %llu", &v) == 1) {
      union { unsigned long long u; long long i; } cv;
      cv.u = v;
      lua_pushinteger(L, cv.i);
      size_t len; const char* s = lua_tolstring(L, -1, &len);
      printf("T "); hexout((const unsigned char*)s, len); printf("\n");
      lua_pop(L, 1);
    } else if (sscanf(arg, " p %4095s", hexs) == 1) {
      char* s = unhex(hexs);
      TValue tv;
      if (luaO_str2num(s, &tv) == 0)
        printf("P -\n");
      else if (ttisinteger(&tv)) {
        union { unsigned long long u; long long i; } cv;
        cv.i = ivalue(&tv);
        printf("P i %llu\n", cv.u);
      } else {
        union { unsigned long long u; double d; } cv;
        cv.d = fltvalue(&tv);
        printf("P f %llu\n", cv.u);
      }
      free(s);
    } else if (arg[0] != '\n') {
      fprintf(stderr, "bad line: %s", arg);
      return 1;
    }
  }
  lua_close(L);
  return 0;
}
