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

# ---------------------------------------------------------------------------
# ThinLTO：**这不是"锦上添花的优化开关"，是把 modules 拿走的内联还回来。**
#
# 实测（2026-11-03，tools/perf，19 格语料，两侧同一份源码只差基常量 B，
# 比值 = ours/ref；**同一轮里交替跑、5 轮取 min**）：在同一份代码上只翻
# `-DLUACPP_LTO=OFF/ON` 这一个开关 ⇒ 几何均值 **5.10x → 2.96x**、
# 合计 6.64x → 3.56x（**1.72 倍**，是这一夜单项最大的账）。
# 根因在反汇编里看得见：`VM::s(int)`、`VM::cis()`、`VM::top()`、`VM::pending()`、
# `Collector::stress()/inv_check_on()/stopped()` 这些**一行的 getter**，跨模块
# （lua.state / lua.gc → lua.vm）调用时 clang **不内联**，每条 VM 指令的骨架里
# 就是 5-6 次真 `call`（`nm` 里它们是 `T` 不是 `W`）。C++20 modules 不把函数体
# 序列化进 BMI 供消费者内联，而本项目的热路径**全部**由跨模块小 getter 拼成
# （ADR-0013 的接口/实现分离同向加重它）。
#
# 代价实测：干净构建 10.0s → 10.8s（24 核）；negctl 源码档 345s → ~550s
# （每条变异一次 LTO 链接）。所以没有理由不开。
# 关掉它只有一种正当场景：怀疑 LTO 本身引入的误编译要 A/B。
#   cmake -DLUACPP_LTO=OFF …
# ---------------------------------------------------------------------------
option(LUACPP_LTO "ThinLTO（跨模块内联，实测几何均值 5.10x→2.96x，见上方注释）" ON)
if(LUACPP_LTO)
  include(CheckIPOSupported)
  check_ipo_supported(RESULT LUACPP_IPO_OK OUTPUT LUACPP_IPO_MSG LANGUAGES CXX)
  if(LUACPP_IPO_OK)
    set(CMAKE_INTERPROCEDURAL_OPTIMIZATION ON)
  else()
    message(WARNING "LUACPP_LTO=ON 但工具链不支持 IPO，退回不内联：${LUACPP_IPO_MSG}")
  endif()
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
  src/math/lua.vecmath.cppm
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
# vecmath 的测量装置（tools/perf/bg/）：**不进 ./test.sh**，与 ffi_bench 同一档。
add_executable(vecmath_bench tools/perf/bg/vecmath_bench.cpp)
target_link_libraries(vecmath_bench PRIVATE lua_core)

# object_host：选定类型 + 成员函数 + boxed Mat4 的最小验收（spike，不进 ./test.sh）。
add_executable(object_host spikes/m7/object_host.cpp)
target_link_libraries(object_host PRIVATE lua_core)

# table_host：宿主读取 Lua 返回 table 的验收（no table→struct 反射）。
add_executable(table_host spikes/m7/table_host.cpp)
target_link_libraries(table_host PRIVATE lua_core)

# multivm_host：同一线程两台 State 互不干扰（Collector::ctx，不是 current_vm）。
add_executable(multivm_host spikes/m7/multivm_host.cpp)
target_link_libraries(multivm_host PRIVATE lua_core)

# generated_api：**生成出来的类型表**的端到端验收（tools/ffi/apigen.py）。
# 注册代码不是手写的：`api_registration.gen.hpp` 由 libclang 的 AST 生成，
# 这个程序只 import 窄接口 + 调 `register_generated_api`，再用脚本验字段
# 真的可读写。`--dump-contract` 给 apigen.py 的 stub 生成器当语义来源。
add_executable(generated_api spikes/m7/generated_api.cpp)
target_include_directories(generated_api PRIVATE tests/ffi_shapes)
target_link_libraries(generated_api PRIVATE lua_core)

# 编辑器集成（LSP / DAP）。**默认关**：主构建与 ./test.sh 仍然零外部依赖；
# 这一档需要 vcpkg 的 nlohmann-json（JSON 只在这一档里用，不污染解释器核心）。
#   cmake -S . -B build-editor -G Ninja -DCMAKE_CXX_COMPILER=clang++ \
#     -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLUACPP_WITH_EDITOR=ON \
#     -DCMAKE_TOOLCHAIN_FILE=$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake
option(LUACPP_WITH_EDITOR "构建 luapp-lsp / luapp-dap（需要 vcpkg 的 nlohmann-json）" OFF)
if(LUACPP_WITH_EDITOR)
  find_package(nlohmann_json CONFIG REQUIRED)
  add_executable(luapp-lsp src/editor/lsp_main.cpp)
  target_link_libraries(luapp-lsp PRIVATE lua_core nlohmann_json::nlohmann_json)

  add_executable(luapp-dap src/editor/dap_main.cpp)
  target_link_libraries(luapp-dap PRIVATE lua_core nlohmann_json::nlohmann_json)
endif()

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
# 采样剖析器（**测量装置，不进 ./test.sh**，与 ffi_bench 同一档）。
# -no-pie：运行期地址 == 文件 vaddr，addr2line 可以直接吃采样出来的 RIP。
add_executable(prof tools/perf/prof.cpp)
target_link_libraries(prof PRIVATE lua_core)
target_link_options(prof PRIVATE -no-pie)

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

# M7 类型表对账器（tools/ffi/reconcile.py）的**来源 A**：libclang 游标遍历。
# **为什么非得是 libclang，而不是省事的 `clang -Xclang -ast-dump=json`**：
# JSON dump **不输出基类说明符**（`struct D : B` 里 `grep -c CXXBaseSpecifier` = 0，
# clang 21/22 都一样，文本 dump 同样没有），拿它当字段清单的源，派生类型的基类
# 字段会**静默消失**。libclang 的游标看得见。语料 `Derived` 那一格钉这件事。
#
# 找不到 libclang 时**不失败 configure**（本仓多数目标不需要它），但
# `reconcile.py` 在缺 `shape_dump` 时**判红而不是跳过**——一张跑不了的网与一张
# 不存在的网在输出上一模一样，静默跳过就是假绿。
find_program(LLVM_CONFIG NAMES llvm-config llvm-config-22 llvm-config-21)
if(LLVM_CONFIG)
  execute_process(COMMAND ${LLVM_CONFIG} --includedir
                  OUTPUT_VARIABLE CLANG_INC OUTPUT_STRIP_TRAILING_WHITESPACE)
  execute_process(COMMAND ${LLVM_CONFIG} --libdir
                  OUTPUT_VARIABLE CLANG_LIB OUTPUT_STRIP_TRAILING_WHITESPACE)
  find_library(CLANG_LINK clang PATHS ${CLANG_LIB} NO_DEFAULT_PATH)
endif()
if(CLANG_LINK)
  add_executable(shape_dump tools/ffi/shape_dump.cpp)
  target_include_directories(shape_dump PRIVATE ${CLANG_INC})
  target_link_directories(shape_dump PRIVATE ${CLANG_LIB})
  target_link_libraries(shape_dump PRIVATE ${CLANG_LINK})
  target_compile_options(shape_dump PRIVATE -Wno-deprecated-declarations)

  # sig_dump：函数签名 + 聚合体字段的 AST 倒出（apigen.py 的输入）。
  # 和 shape_dump 同一套 libclang 发现逻辑，但**用途不同**：那个喂形状对账，
  # 这个喂类型表注册代码与 Lua stub 的参数名。
  add_executable(sig_dump tools/ffi/sig_dump.cpp)
  target_include_directories(sig_dump PRIVATE ${CLANG_INC})
  target_link_directories(sig_dump PRIVATE ${CLANG_LIB})
  target_link_libraries(sig_dump PRIVATE ${CLANG_LINK})
  target_compile_options(sig_dump PRIVATE -Wno-deprecated-declarations)
else()
  message(STATUS
    "没找到 libclang（llvm-config='${LLVM_CONFIG}'）：不建 shape_dump。"
    "shape-reconcile 会判红，不会跳过。")
endif()

# 字节码互斥/往返检查驱动（tools/reftable/dumpdiff.py 调用）
add_executable(ourdump tools/reftable/ourdump.cpp)
target_link_libraries(ourdump PRIVATE lua_core)

add_executable(vmrun tools/vmrun.cpp)
target_link_libraries(vmrun PRIVATE lua_core)

add_executable(vmdriver tools/reftable/vmdriver.cpp)
target_link_libraries(vmdriver PRIVATE lua_core)
