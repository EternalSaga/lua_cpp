/* refdbg.c — **测试版**参考解释器（ltests.c 装好 `T` 的那一款，债-7）。
 *
 * 与 refrun.c 的差别只有一句话：它按官方测试套件的方式建 VM —— 用 ltests.c 的
 * `debug_realloc`/`l_memcontrol` 建状态（`luaB_opentests` 里断言的就是这两样），
 * 再走 `luai_openlibs`（ltests.h 把它重定义成"开全部库 + requiref T"）。
 * 编译时必须 `-DLUA_USER_H='"ltests.h"' -I<ltests 目录>`：lua.h:149 有
 * `#if defined(LUA_USER_H) #include LUA_USER_H`，官方测试版就是这么把
 * LUA_DEBUG / LUAI_ASSERT / 一堆改小过的常量注进**每一个**编译单元的
 * （lauxlib.c 里写的是 `lua_State *(luaL_newstate) (void)`，那个括号正是为了
 * 让 ltests.h 的函数式宏不展开到定义上——**官方机制，不是我们的发明**）。
 *
 * 它**不是**差分对拍的基线，别拿它替换 refrun：
 *   * 种子仍锁（与 refrun 同值），但 `LUAI_MAXSTACK` 被 ltests.h 改成 68000、
 *     `LUAI_MAXCCALLS` 改成 180 ⇒ "C stack overflow" 的触发深度与参考不同；
 *   * 分配器换成带计数的 debug_realloc ⇒ `collectgarbage("count")` 口径不同；
 *   * 断言全开（这是它的用途之一：官方套件在**断言开着**的参考上跑通，
 *     才说明我们的对拍基线本身没踩到参考的内部不变式）。
 * 它的用途是**量化 T 门后的测试面**：官方 34 个文件里有 459 处 `T.` 调用，
 * 两侧都把 `T = nil` 时那些段落一起跳过（差分判据上不可观察，gaps.json 的
 * ltests-T 就是这么登记的）。要知道那个口子到底多大，只能让参考侧真的装上 T
 * 再跑一遍，把"装上 T 之后多出来的输出/多出来的失败"量出来。
 *
 * 命令行形状与 refrun 一致：`refdbg [-e code]... [脚本 参数...]`。
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "lauxlib.h"
#include "lua.h"
#include "lualib.h"

/* ltests.h 经 lua.h 的 LUA_USER_H 进来，带来 debug_realloc / l_memcontrol /
 * luaB_opentests / luai_openlibs / luaL_newstate 宏。没进来的话这里就编不过
 * ——那是刻意的：**构建方式错了必须当场炸，不许静默退化成普通解释器**。 */
#ifndef LUA_DEBUG
#error "refdbg 必须带 -DLUA_USER_H='\"ltests.h\"' 编译（否则它只是第二个 refrun）"
#endif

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
  /* 与 ltests.h 的 luaL_newstate() 同参，只是把随机的 luaL_makeseed(NULL)
   * 换成锁死的种子（理由与 refrun 完全相同：G->seed 是 pairs 顺序与带洞表
   * #t 的上游，不锁就没有对拍面）。 */
  lua_State *L = lua_newstate(debug_realloc, &l_memcontrol, seed);
  if (L == NULL) {
    fputs("refdbg: not enough memory\n", stderr);
    return 1;
  }
  luai_openlibs(L); /* = luaL_openlibs + requiref("T", luaB_opentests) */

  int i = 1;
  int status = LUA_OK;
  for (; i < argc && strcmp(argv[i], "-e") == 0; i += 2) {
    if (i + 1 >= argc) {
      fputs("refdbg: missing argument after '-e'\n", stderr);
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
    const char *file = argv[i];
    FILE *f = fopen(file, "rb");
    if (f == NULL) {
      fprintf(stderr, "refdbg: cannot open %s\n", file);
      status = 1;
      goto done;
    }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    char *buf = (char *)malloc((size_t)n + 1);
    if (buf == NULL || fread(buf, 1, (size_t)n, f) != (size_t)n) {
      fputs("refdbg: cannot read script\n", stderr);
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
  /* **必须 close**：ltests.c 的 luaB_opentests 挂了 atexit(checkfinalmem)，
   * 它断言"退出时一个内存块都不剩"。不 close 就是启动期泄漏 ⇒ 退出时 abort，
   * 看着像解释器崩了，其实是我们没收尾。 */
  lua_close(L);
  return status == LUA_OK ? 0 : 1;
}
