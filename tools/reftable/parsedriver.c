/* parsedriver — 语法差分参考端：luaL_loadbufferx（mode "t"，即 luac -p 的
 * 完整编译路径：语法 + 解析期语义 + codegen 限制），输出与 ourparse.cpp
 * 逐字节对拍。行号为参考系（1-based，parsediff 映射）。
 * 协议：C <hexchunkname> <hexsource>；输出：
 *   = <hexchunkname>
 *   OK | ERR <line> <hex(body)> | ERRRAW <hex(msg)>（无 chunk:line: 前缀）
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lua.h"
#include "lauxlib.h"

static void* alloc_f(void* ud, void* p, size_t o, size_t n) {
  (void)ud; (void)o;
  if (n == 0) { free(p); return NULL; }
  return realloc(p, n);
}
static void hexout(const unsigned char* p, size_t n) {
  for (size_t i = 0; i < n; i++) printf("%02x", p[i]);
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

int main(int argc, char** argv) {
  const int strict = argc > 1 && strcmp(argv[1], "--strict") == 0;
  lua_State* L = lua_newstate(alloc_f, NULL, 0x5EED1234u);
  char* line = NULL;
  size_t cap = 0;
  ssize_t nread;
  while ((nread = getline(&line, &cap, stdin)) > 0) {
    if (nread == 1 && line[0] == '\n') continue;
    if (line[0] != 'C' || line[1] != ' ') { fprintf(stderr, "bad: %.20s\n", line); return 1; }
    char* sp1 = line + 1;
    char* sp2 = strchr(sp1 + 1, ' ');
    if (sp2 == NULL) { fprintf(stderr, "bad fields\n"); return 1; }
    *sp2 = '\0';
    size_t lc, sc;
    char* chunk = unhex(sp1 + 1, &lc);
    char* src = unhex(sp2 + 1, &sc);  /* 只认完整 hex 对，行尾 \n 自然丢弃 */
    printf("= %s\n", sp1 + 1);
    /* 参考无"默认严格"，但机制现成：首个具名 global 声明即激活严格模式。
     * 同行前置探针声明（不移动行号）；探针名避开语料。 */
    static const char probe[] = "global __strict_probe__; ";  /* 分号终结声明，防与源码首 token 粘连 */
    char* sbuf = NULL;
    const char* load_src = src;
    size_t load_len = sc;
    if (strict) {
      size_t pl = strlen(probe);
      sbuf = malloc(pl + sc);
      memcpy(sbuf, probe, pl);
      memcpy(sbuf + pl, src, sc);
      load_src = sbuf; load_len = pl + sc;
    }
    int rc = luaL_loadbufferx(L, load_src, load_len, chunk, "t");
    free(sbuf);
    if (rc == LUA_OK) {
      printf("OK\n");
      lua_pop(L, 1);
    } else {
      const char* msg = lua_tostring(L, -1);
      /* chunkid 前缀：'@x'→'x'，'=x'→'x'，否则 [string "..."]（截断规则
       * 同 luaO_chunkid；对拍语料 chunkname 短，直接处理 @/= 两形态） */
      const char* cid = chunk[0] == '@' || chunk[0] == '=' ? chunk + 1 : NULL;
      size_t cl = cid ? strlen(cid) : 0;
      if (msg && cid && strncmp(msg, cid, cl) == 0 && msg[cl] == ':') {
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
      lua_pop(L, 1);
    }
    free(chunk); free(src);
  }
  free(line);
  lua_close(L);
  return 0;
}
