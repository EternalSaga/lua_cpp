cmake_minimum_required(VERSION 3.30)
project(lua_cpp LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_compile_options(-Wall -Wextra)

option(LUACPP_SANITIZERS "ASan + UBSan" OFF)
if(LUACPP_SANITIZERS)
  add_compile_options(-fsanitize=address,undefined -fno-omit-frame-pointer)
  add_link_options(-fsanitize=address,undefined)
endif()

# 模块粒度宁粗勿细（PLAN §3）；标准库走各 .cppm 的 GMF #include，无 import std
add_library(lua_core STATIC)
target_sources(lua_core PUBLIC FILE_SET CXX_MODULES FILES
  src/core/lua.core.cppm
  src/err/lua.err.cppm
  src/obj/lua.obj.cppm
  src/num/lua.num.cppm
  src/str/lua.str.cppm
  src/lex/lua.lex.cppm
  src/ast/lua.ast.cppm
  src/parse/lua.parse.cppm
  src/proto/lua.proto.cppm
  src/code/lua.dump.cppm
  src/code/lua.code.cppm
  src/gc/lua.gc.cppm
  src/state/lua.state.cppm
  src/ltm/lua.ltm.cppm
  src/vm/lua.vm.cppm
  src/load/lua.load.cppm
  src/lib/lua.libs.cppm
  src/ffi/lua.ffi.cppm
  src/embed/lua.embed.cppm
)

# lua.libs 的实现（ADR-0013）：模块实现单元，按普通源文件登记。
# **不能**放进上面的 FILE_SET CXX_MODULES——CMake 4.3.4 会把实现单元
# 当成接口单元，报 "does not provide a module interface unit or partition"。
target_sources(lua_core PRIVATE src/lib/lua.libs.impl.cpp)

add_executable(luacpp src/main.cpp)
target_link_libraries(luacpp PRIVATE lua_core)

# M5 spike：宪法 3/4/5 共存验证（PLAN §4，先于 M1）
add_executable(m5_spike spikes/m5/m5_spike.cpp)
target_link_libraries(m5_spike PRIVATE lua_core)

# M7 spike：FFI 的宿主侧验收（ADR-0015）。脚本自带断言，退出码即判据。
add_executable(ffi_host spikes/m7/ffi_host.cpp)
target_link_libraries(ffi_host PRIVATE lua_core)

# 三个方向的单次成本（**测量装置，不进 ./test.sh**：会漂的判据比没有判据更糟）。
# 它要直接拿 VM 搭回调桥，所以**不能**和宿主验收程序同一个文件——否则
# "窄接口够不够用"这条判据会被一次 import lua.state 悄悄废掉。
add_executable(ffi_bench spikes/m7/ffi_bench.cpp)
target_link_libraries(ffi_bench PRIVATE lua_core)

# M7 spike：加速通道（Lua 编排 + C++ 批量）。**默认关**：主构建不依赖任何外部库，
# 所以 ./test.sh 不需要 vcpkg。需要时用 vcpkg 的 toolchain 打开：
#   cmake -S . -B build-entt -G Ninja -DCMAKE_CXX_COMPILER=clang++ \
#     -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLUACPP_WITH_ENTT=ON \
#     -DCMAKE_TOOLCHAIN_FILE=$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake
option(LUACPP_WITH_ENTT "构建 ECS 加速通道 spike（需要 EnTT，经 vcpkg）" OFF)
if(LUACPP_WITH_ENTT)
  find_package(EnTT CONFIG REQUIRED)
  add_executable(ecs_host spikes/m7/ecs_host.cpp)
  target_link_libraries(ecs_host PRIVATE lua_core EnTT::EnTT)
endif()

# 单元测试（自研最小 harness，无外部依赖，PLAN §5）
add_executable(gc_tests tests/unit/gc_test.cpp)
target_link_libraries(gc_tests PRIVATE lua_core)
add_executable(str_tests tests/unit/str_test.cpp)
target_link_libraries(str_tests PRIVATE lua_core)
add_executable(num_tests tests/unit/num_test.cpp)
target_link_libraries(num_tests PRIVATE lua_core)
add_executable(lex_tests tests/unit/lex_test.cpp)
target_link_libraries(lex_tests PRIVATE lua_core)
add_executable(parse_tests tests/unit/parse_test.cpp)
target_link_libraries(parse_tests PRIVATE lua_core)
add_executable(dump_tests tests/unit/dump_test.cpp)
target_link_libraries(dump_tests PRIVATE lua_core)
add_executable(vm_tests tests/unit/vm_test.cpp)
target_link_libraries(vm_tests PRIVATE lua_core)
add_executable(code_tests tests/unit/code_test.cpp)
target_link_libraries(code_tests PRIVATE lua_core)

# 差分 harness 本侧驱动（tools/reftable/difftest.py 调用）
add_executable(ourdriver tools/reftable/ourdriver.cpp)
target_link_libraries(ourdriver PRIVATE lua_core)

# 浮点 I/O 差分本侧驱动（tools/reftable/floatdiff.py 调用）
add_executable(ourfloat tools/reftable/ourfloat.cpp)
target_link_libraries(ourfloat PRIVATE lua_core)

# 字符串位置差分本侧驱动（tools/reftable/strdiff.py 调用）
add_executable(ourstr tools/reftable/ourstr.cpp)
target_link_libraries(ourstr PRIVATE lua_core)

# 词法差分本侧驱动（tools/reftable/lexdiff.py 调用）
add_executable(ourtok tools/reftable/ourtok.cpp)
target_link_libraries(ourtok PRIVATE lua_core)

# 语法差分本侧驱动（tools/reftable/parsediff.py 调用）
add_executable(ourparse tools/reftable/ourparse.cpp)
target_link_libraries(ourparse PRIVATE lua_core)
# M8 波 7：方言转换器的输入（AST + 每个节点的字节 span）
add_executable(astdump tools/m8/astdump.cpp)
target_link_libraries(astdump PRIVATE lua_core)

# 字节码互斥/往返检查驱动（tools/reftable/dumpdiff.py 调用）
add_executable(ourdump tools/reftable/ourdump.cpp)
target_link_libraries(ourdump PRIVATE lua_core)

add_executable(vmrun tools/vmrun.cpp)
target_link_libraries(vmrun PRIVATE lua_core)

add_executable(vmdriver tools/reftable/vmdriver.cpp)
target_link_libraries(vmdriver PRIVATE lua_core)
