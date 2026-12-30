// test_native_mod —— 阶段 4「受控 native shared library 加载」的最小测试插件。
//
// 一个 .so 导出三个入口（统一签名 `NativeModuleInitFn`）：
//   1. `luacpp_module_init`          正常模块：往 exports 表挂函数 + 注册
//                                    OwnedType（带 __gc / close），并导出
//                                    `luacpp_module_init_abi()` 供宿主预检；
//   2. `luacpp_module_init_bad_abi`  ABI 错配入口：`..._bad_abi_abi()` 声称
//                                    版本 999，宿主必须在调用 init 前拒绝；
//   3. `luacpp_module_init_fail`     init 返回 false 并在 err_out 报原因。
//
// 插件经 `State::ExternInto` 只写 `exports` 表，不污染脚本的全局表。
#include <cstdint>
#include <exception>
#include <string>

import lua.embed;

namespace {

std::int64_t g_init_calls = 0;

struct NativeBox : lua::Object {
  std::int64_t value = 0;
  explicit NativeBox(std::int64_t v) : value(v) {}
  std::int64_t get() const { return value; }
  void add(std::int64_t d) { value += d; }
};

std::int64_t native_mul(std::int64_t a, std::int64_t b) { return a * b; }
std::int64_t native_init_count() { return g_init_calls; }
lua::ffi::Owned<NativeBox> native_box_new(std::int64_t v) {
  return lua::ffi::Owned<NativeBox>(new NativeBox(v));
}

bool register_exports(std::uint32_t host_abi, lua::embed::State& state,
                      lua::embed::LuaTable& exports, std::string* err,
                      bool check_abi) noexcept {
  if (check_abi && host_abi != lua::embed::kNativeAbiVersion) {
    if (err != nullptr) {
      *err = "native module ABI mismatch: expected " +
             std::to_string(lua::embed::kNativeAbiVersion) + ", got " +
             std::to_string(host_abi);
    }
    return false;
  }
  ++g_init_calls;
  try {
    state.OwnedType<NativeBox>("NativeBox");
    state.Method<&NativeBox::get>("NativeBox", "get");
    state.Method<&NativeBox::add>("NativeBox", "add");
    state.Close<NativeBox>("NativeBox");
    state.ExternInto(exports, "mul", &native_mul);
    state.ExternInto(exports, "init_count", &native_init_count);
    state.ExternInto(exports, "new_box", &native_box_new);
  } catch (const std::exception& e) {
    if (err != nullptr)
      *err = std::string("plugin registration failed: ") + e.what();
    return false;
  } catch (...) {
    if (err != nullptr) *err = "plugin registration failed";
    return false;
  }
  return true;
}

}  // namespace

extern "C" std::uint32_t luacpp_module_init_abi() noexcept {
  return lua::embed::kNativeAbiVersion;
}

extern "C" bool luacpp_module_init(std::uint32_t host_abi,
                                   lua::embed::State& state,
                                   lua::embed::LuaTable& exports,
                                   std::string* err) noexcept {
  return register_exports(host_abi, state, exports, err, true);
}

// 模拟"按 ABI v2 构建的插件"：版本错配由 `<entry>_abi()` 暴露给宿主预检；
// 这个入口本身不检查版本，若宿主摘掉预检它会成功（负对照据此判红）。
extern "C" std::uint32_t luacpp_module_init_bad_abi_abi() noexcept {
  return 999;
}

extern "C" bool luacpp_module_init_bad_abi(std::uint32_t host_abi,
                                           lua::embed::State& state,
                                           lua::embed::LuaTable& exports,
                                           std::string* err) noexcept {
  return register_exports(host_abi, state, exports, err, false);
}

extern "C" std::uint32_t luacpp_module_init_fail_abi() noexcept {
  return lua::embed::kNativeAbiVersion;
}

extern "C" bool luacpp_module_init_fail(std::uint32_t, lua::embed::State&,
                                        lua::embed::LuaTable&,
                                        std::string* err) noexcept {
  if (err != nullptr) *err = "native module refused to initialize";
  return false;
}
