/* refrun.c — 参考侧 runner，**锁死 hash 种子**。
 *
 * 为什么需要它：G->seed（lstate.c:359）是 lua_newstate 的第三参，官方 CLI 走
 * luaL_newstate() → luai_makeseed()，**每个进程都不一样**。而 seed 恰好是两件
 * 可观测行为的上游：
 *   * luaS_hash（lstring.c:218）→ 短串桶位 → luaH_next 物理序 = pairs 顺序
 *   * hash_search（ltable.c:1241）→ 带洞表 #t 的探测随机源
 * ADR-0009 把这两样宣布成差分对拍面，但只要参考侧用 CLI 跑，它们就不可复现，
 * 那个"对拍面"是空的。本文件用固定种子建 VM，把它们变成真可拍。
 *
 * 种子默认 0x55aa1234，与本侧 Collector 的默认值一致（lua.gc.cppm:110）；
 * 环境变量 LUA_SEED 可覆盖（0x 前缀走 strtoul base 0）。
 *
 * 命令行形状刻意贴着官方 lua：`refrun [-e code]... [脚本 参数...]`。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

static void *al(void *ud, void *ptr, size_t osize, size_t nsize) {
  (void)ud;
  (void)osize;
  if (nsize == 0) {
    free(ptr);
    return NULL;
  }
  void *nptr = realloc(ptr, nsize);
  return nptr; /* NULL 时保留原块，与官方 luaL_alloc 的保守约定一致 */
}

static int run(lua_State *L, const char *src, const char *name, int argc,
               char **argv) {
  int status = luaL_loadbuffer(L, src, strlen(src), name);
  if (status == LUA_OK) {
    for (int i = 0; i < argc; i++) lua_pushstring(L, argv[i]);
    status = lua_pcall(L, argc, 0, 0);
  }
  return status;
}

static void traceback(lua_State *L) {
  luaL_traceback(L, L, lua_tostring(L, -1), 1);
  fputs(lua_tostring(L, -1), stderr);
  fputc('\n', stderr);
}

int main(int argc, char **argv) {
  const char *s = getenv("LUA_SEED");
  unsigned seed = 0x55aa1234u;
  if (s != NULL) seed = (unsigned)strtoul(s, NULL, 0);
  lua_State *L = lua_newstate(al, NULL, seed);
  if (L == NULL) {
    fputs("refrun: not enough memory\n", stderr);
    return 1;
  }
  luaL_openlibs(L);

  int i = 1;
  int status = LUA_OK;
  for (; i < argc && strcmp(argv[i], "-e") == 0; i += 2) {
    if (i + 1 >= argc) {
      fputs("refrun: missing argument after '-e'\n", stderr);
      status = 1;
      goto done;
    }
    status = run(L, argv[i + 1], "=cmdline", 0, NULL);
    if (status != LUA_OK) {
      traceback(L);
      goto done;
    }
  }
  if (i < argc) {
    /* 脚本：把剩余参数作为 ... 传进去（vmref.lua 靠 ... 拿路径） */
    const char *file = argv[i];
    FILE *f = fopen(file, "rb");
    if (f == NULL) {
      fprintf(stderr, "refrun: cannot open %s\n", file);
      status = 1;
      goto done;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = (char *)malloc((size_t)n + 1);
    if (buf == NULL || fread(buf, 1, (size_t)n, f) != (size_t)n) {
      fputs("refrun: cannot read script\n", stderr);
      fclose(f);
      status = 1;
      goto done;
    }
    buf[n] = '\0';
    fclose(f);
    char name[1024];
    snprintf(name, sizeof(name), "@%s", file);
    status = run(L, buf, name, argc - i - 1, argv + i + 1);
    free(buf);
    if (status != LUA_OK) {
      traceback(L);
      goto done;
    }
  }
done:
  lua_close(L);
  return status == LUA_OK ? 0 : 1;
}
