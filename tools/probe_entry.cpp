// probe_entry.cpp —— 探针插件（.so）的稳定入口。
//
// 探针源文件里的 `main` 由 CMake 的 `-Dmain=lua_probe_main` 改名成普通 C++
// 函数；这里用 extern "C" 包一个入口给 Boost.DLL 按名字取。宿主与插件是同
// 编译器/同 ABI，函数体内部照常走 C++ 调用，不需要任何 C 接口描述符。
//
// 两种 main 签名都有：无参探针（多数单测）与 argc/argv 探针（驱动/CLI），
// 由 CMake 给对应目标加 LUACPP_PROBE_MAIN_NOARGS——否则声明与定义的 C++
// 修饰名对不上，链接期允许未定义符号、运行期 dlopen(RTLD_NOW) 才炸。
#if defined(LUACPP_PROBE_MAIN_NOARGS)
int lua_probe_main();

extern "C" int lua_probe_entry(int /*argc*/, char** /*argv*/) {
  return lua_probe_main();
}
#else
int lua_probe_main(int argc, char** argv);

extern "C" int lua_probe_entry(int argc, char** argv) {
  return lua_probe_main(argc, argv);
}
#endif
