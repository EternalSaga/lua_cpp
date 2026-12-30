// probe_host.cpp —— 固定宿主：用 Boost.DLL 加载探针插件（libprobe_<name>.so）。
//
// 为什么要有它：negctl 的每条变异都曾"改源码 → 重建 asan 树"。改成插件后，
// 探针本体和核心（liblua_core.so）只在常规构建时编一次；变异时只把一个被改过
// 的 TU 重新编成对象、重新链接 liblua_core.so（输出到临时目录），用
// LD_LIBRARY_PATH 让本次进程加载它。宿主/插件/核心都是同一编译器同一 C++ ABI，
// 不需要另设 C 接口层。
//
// `LUACPP_MUT_PLUGIN` 只对文件名匹配当前探针的插件生效（目前用于变异落在
// src/main.cpp 时替换 libprobe_luacpp.so，避免别的探针误加载它）。
//
// 退出码 0..127 透传自探针 main；208 = 共享库加载/取符号硬失败（不是"探针红"）。
#include <boost/dll.hpp>

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <string>
#include <system_error>

namespace {

namespace fs = std::filesystem;

fs::path exe_dir(const char* argv0) {
  std::error_code ec;
#if defined(__linux__)
  fs::path p = fs::canonical("/proc/self/exe", ec);
  if (!ec) return p.parent_path();
#endif
  p = argv0 != nullptr ? fs::absolute(argv0, ec) : fs::current_path(ec);
  if (ec || p.empty()) return fs::current_path(ec);
  return p.parent_path();
}

std::string stem_of(const char* argv0) {
  std::error_code ec;
  // 插件名必须跟着**真实可执行文件**走，不能跟 argv[0] 走：CLI 兼容档包装器
  // 用 `exec -a "$0" build/luacpp --lua55-compat ...` 保住 progname（m8diff 的
  // main/attrib/files 靠它做 argv[0] 断言），此时 argv[0] 是包装脚本名
  // `luacpp-compat.sh`，按它找 `libprobe_luacpp-compat.so` 必然 208。
#if defined(__linux__)
  const fs::path self = fs::canonical("/proc/self/exe", ec);
  if (!ec && !self.empty()) return self.filename().stem().string();
#endif
  const fs::path p = argv0 != nullptr ? fs::path(argv0).filename() : fs::path();
  return p.stem().string();
}

}  // namespace

int main(int argc, char** argv) {
  using fn_t = int(int, char**);
  const fs::path dir = exe_dir(argc > 0 ? argv[0] : "");
  const std::string stem = stem_of(argc > 0 ? argv[0] : "");
  const std::string plugin_name = std::string("libprobe_") + stem + ".so";
  fs::path plugin_path = dir / plugin_name;

  const char* override_plugin = std::getenv("LUACPP_MUT_PLUGIN");
  if (override_plugin != nullptr && override_plugin[0] != '\0') {
    const fs::path cand(override_plugin);
    if (cand.filename().string() == plugin_name) {
      std::error_code ec;
      if (fs::exists(cand, ec)) plugin_path = cand;
    }
  }

  try {
    // RTLD_NOW：未解析符号在加载时就报错（否则会被误读成探针自己失败）。
    boost::dll::shared_library plugin(plugin_path.string(),
                                      boost::dll::load_mode::rtld_now);
    return plugin.get<fn_t>("lua_probe_entry")(argc, argv);
  } catch (const std::exception& e) {
    std::fprintf(stderr, "LUACPP_PROBE_LOAD_FAIL: %s\n", e.what());
    return 208;
  }
}
