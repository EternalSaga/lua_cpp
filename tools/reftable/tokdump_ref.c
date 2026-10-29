/* tokdump_ref — 词法差分参考端：直接驱动 liblua 内部的 luaX_setinput/
 * luaX_next（f_parser 同款初始化：anchor 表 + Mbuffer + zgetc 首字符），
 * 输出与 ourtok.cpp 逐字节对拍。行号为参考系（1-based，lexdiff 映射）。
 * 协议（stdin 每行一个用例，hex 编码可带任意字节）：
 *   C <hexchunkname> <hexsource>
 * 输出：
 *   = <hexchunkname>
 *   T <token2str> <line> <info>   （含 <eof>；info: NAME/STRING=hex,
 *                                   INT=十进制, FLT=double 位模式 hex, 其余 -）
 *   OK | ERR <line> <hex(body)>   （body = 去掉 "chunkid:line: " 前缀）
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lua.h"

#include "llex.h"
#include "llimits.h"
#include "lobject.h"
#include "lstate.h"
#include "lstring.h"
#include "ltable.h"
#include "lzio.h"

static void* alloc_f(void* ud, void* p, size_t o, size_t n) {
  (void)ud; (void)o;
  if (n == 0) { free(p); return NULL; }
  return realloc(p, n);
}

typedef struct { const char* p; size_t len; int done; } Buf;
static Buf g_buf;
static char g_chunkname[4096];
static LexState g_ls;
static Mbuffer g_buff = {NULL, 0, 0};

static const char* reader(lua_State* L, void* ud, size_t* sz) {
  Buf* b = (Buf*)ud;
  if (b->done) { *sz = 0; return NULL; }
  b->done = 1; *sz = b->len;
  return b->p;
}

static void hexout(const unsigned char* p, size_t n) {
  for (size_t i = 0; i < n; i++) printf("%02x", p[i]);
}

static void print_token(lua_State* L, int t, int line) {
  int top = lua_gettop(L);
  const char* nm = luaX_token2str(&g_ls, t);
  printf("T %s %d ", nm, line);
  switch (t) {
    case TK_NAME: case TK_STRING: {
      size_t l; const char* s = getlstr(g_ls.t.seminfo.ts, l);
      hexout((const unsigned char*)s, l);
      break;
    }
    case TK_INT: printf("%lld", (long long)g_ls.t.seminfo.i); break;
    case TK_FLT: {
      double r = g_ls.t.seminfo.r;
      unsigned long long b;
      memcpy(&b, &r, 8);
      printf("%016llx", b);
      break;
    }
    default: printf("-");
  }
  printf("\n");
  lua_settop(L, top);  /* 回收 token2str 的 pushfstring */
}

static int dump_one(lua_State* L) {
  ZIO z;
  Table* anchor;
  TString* src;
  int c;
  lua_checkstack(L, 32);
  luaZ_init(L, &z, reader, &g_buf);
  anchor = luaH_new(L);  /* f_parser 模式：anchor 表压栈锚定 */
  sethvalue2s(L, L->top.p++, anchor);
  src = luaS_new(L, g_chunkname);
  setsvalue2s(L, L->top.p++, src);
  memset(&g_ls, 0, sizeof g_ls);
  g_ls.buff = &g_buff;
  g_ls.h = anchor;
  c = zgetc(&z);  /* f_parser：先读首字符 */
  luaX_setinput(L, &g_ls, &z, src, c);
  for (;;) {
    luaX_next(&g_ls);
    print_token(L, g_ls.t.token, g_ls.linenumber);
    if (g_ls.t.token == TK_EOS) break;
  }
  L->top.p -= 2;
  return 0;
}

static char* unhex(const char* s, size_t* len) {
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

int main(void) {
  lua_State* L = lua_newstate(alloc_f, NULL, 0x5EED1234u);
  char* line = NULL;
  size_t cap = 0;
  ssize_t nread;
  while ((nread = getline(&line, &cap, stdin)) > 0) {
    if (nread == 1 && line[0] == '\n') continue;
    if (line[0] != 'C' || line[1] != ' ') { fprintf(stderr, "bad: %.20s\n", line); return 1; }
    char* sp1 = line + 1;                        /* 第一个空格 */
    char* sp2 = strchr(sp1 + 1, ' ');            /* chunk 与 src 之间 */
    if (sp1 == NULL || sp2 == NULL) { fprintf(stderr, "bad fields\n"); return 1; }
    *sp2 = '\0';
    size_t lc, sc;
    char* chunk = unhex(sp1 + 1, &lc);
    char* src = unhex(sp2 + 1, &sc);  /* unhex 只认完整 hex 对，行尾 \n 自然丢弃 */
    snprintf(g_chunkname, sizeof g_chunkname, "%s", chunk);
    g_buf.p = src; g_buf.len = sc; g_buf.done = 0;
    printf("= %s\n", sp1 + 1);
    lua_pushcfunction(L, dump_one);
    if (lua_pcall(L, 0, 0, 0) != LUA_OK) {
      const char* msg = lua_tostring(L, -1);
      char cid[LUA_IDSIZE];
      luaO_chunkid(cid, g_chunkname, strlen(g_chunkname));
      size_t cl = strlen(cid);
      if (msg != NULL && strncmp(msg, cid, cl) == 0 && msg[cl] == ':') {
        long ln = strtol(msg + cl + 1, NULL, 10);
        const char* sep = strstr(msg + cl, ": ");
        const char* body = sep ? sep + 2 : "";
        printf("ERR %ld ", ln);
        hexout((const unsigned char*)body, strlen(body));
        printf("\n");
      } else {
        printf("ERRRAW ");
        hexout((const unsigned char*)(msg ? msg : "?"), msg ? strlen(msg) : 1);
        printf("\n");
      }
    } else
      printf("OK\n");
    lua_settop(L, 0);
    free(chunk); free(src);
  }
  free(line);
  lua_close(L);
  return 0;
}
