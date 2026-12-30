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
# 代价实测：干净构建 10.0s → 10.8s（24 核）。所以没有理由不开；只有验证变异
# 构建（test.sh negctl）显式关掉 ThinLTO（只验行为、只编单 TU，不走 LTO 链接）。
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

# ---------------------------------------------------------------------------
# 插件式变异工装（negctl 的共享库路径）
#
# 目标：每条变异只编译**被改的那一个 TU** 成一个小的 libmut.so，经 Boost.DLL
# 装进固定宿主；核心（liblua_core.so）与探针插件（libprobe_*.so）只在常规构建
# 时编一次。源码树里不再插桩（没有 MUT() 站点 / 生成头），也不在变异时改写源码。
#
# 作为子项目（RGL 的 add_subdirectory）时默认 OFF：RGL 侧仍拿静态 lua_core，
# 不引入运行时 .so 依赖；独立构建默认 ON，所以 ./build.sh / ./test.sh 也持续
# 验证这条工装路径。
# ---------------------------------------------------------------------------
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
  set(LUACPP_PLUGIN_RIG_DEFAULT ON)
else()
  set(LUACPP_PLUGIN_RIG_DEFAULT OFF)
endif()
option(LUACPP_PLUGIN_RIG
       "共享库探针工装：lua_core SHARED + 探针插件 + Boost.DLL 宿主" ${LUACPP_PLUGIN_RIG_DEFAULT})

if(LUACPP_PLUGIN_RIG)
  find_package(Boost REQUIRED)
  if(TARGET Boost::headers)
    set(LUACPP_BOOST_HEADERS Boost::headers)
  elseif(TARGET Boost::boost)
    set(LUACPP_BOOST_HEADERS Boost::boost)
  else()
    message(FATAL_ERROR "找到 Boost 但没有 Boost::headers / Boost::boost 目标")
  endif()

  # 固定宿主：所有探针可执行文件共用这一份编译产物（argv[0] 决定加载哪个插件）。
  add_library(probe_host_obj OBJECT tools/probe_host.cpp)
  target_compile_features(probe_host_obj PRIVATE cxx_std_23)
  target_compile_definitions(probe_host_obj PRIVATE BOOST_DLL_USE_STD_FS)
  target_compile_options(probe_host_obj PRIVATE -w)
  target_link_libraries(probe_host_obj PRIVATE ${LUACPP_BOOST_HEADERS} ${CMAKE_DL_LIBS})
endif()

# main() 无参的探针源（probe_entry.cpp 按这个选声明，见其注释）。
set(LUACPP_PROBES_NOARGS
  gc_tests str_tests num_tests lex_tests parse_tests dump_tests vm_tests code_tests
  data_tests data_bridge_tests m5_spike ourfloat ourstr ourtok multivm_host table_host ecs_host)

# 探针目标：普通模式 = 直接链接 lua_core 的可执行文件；
# 插件模式 = libprobe_<name>.so（探针源，main 改名 lua_probe_main）+ 同名 shim 可执行。
function(lua_probe name src)
  if(LUACPP_PLUGIN_RIG)
    add_library(lua_probe_${name} SHARED ${src} tools/probe_entry.cpp)
    target_compile_features(lua_probe_${name} PRIVATE cxx_std_23)
    target_compile_definitions(lua_probe_${name} PRIVATE main=lua_probe_main)
    if(name IN_LIST LUACPP_PROBES_NOARGS)
      target_compile_definitions(lua_probe_${name} PRIVATE LUACPP_PROBE_MAIN_NOARGS)
    endif()
    set_target_properties(lua_probe_${name} PROPERTIES
      PREFIX "libprobe_"
      OUTPUT_NAME "${name}")
    target_link_libraries(lua_probe_${name} PRIVATE lua_core ${ARGN})

    add_executable(${name} $<TARGET_OBJECTS:probe_host_obj>)
    target_link_libraries(${name} PRIVATE ${CMAKE_DL_LIBS})
    add_dependencies(${name} lua_probe_${name})
  else()
    add_executable(${name} ${src})
    target_link_libraries(${name} PRIVATE lua_core ${ARGN})
  endif()
endfunction()

# 模块粒度宁粗勿细（PLAN §3）；标准库走各 .cppm 的 GMF #include，无 import std
if(LUACPP_PLUGIN_RIG)
  add_library(lua_core SHARED)
else()
  add_library(lua_core STATIC)
endif()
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
  src/header/lua.header.cppm
  src/data/lua.data.cppm
  src/embed/lua.embed.cppm
  src/data/lua.data_embed.cppm
)

# lua.libs 的实现（ADR-0013）：模块实现单元，按普通源文件登记。
# **不能**放进上面的 FILE_SET CXX_MODULES——CMake 4.3.4 会把实现单元
# 当成接口单元，报 "does not provide a module interface unit or partition"。
target_sources(lua_core PRIVATE src/lib/lua.libs.impl.cpp)

# 阶段 4：受控 native shared library 加载直接走 POSIX dlopen/dlsym/dlclose，
# 不把 Boost.DLL 强绑进 lua_core（见 docs/规范-文件头与受控导入.md §5）。
target_link_libraries(lua_core PRIVATE ${CMAKE_DL_LIBS})

lua_probe(luacpp src/main.cpp)

# M5 spike：宪法 3/4/5 共存验证（git:PLAN.md §4，先于 M1）
lua_probe(m5_spike spikes/m5/m5_spike.cpp)

# 阶段 4 测试插件：受控 native shared library 加载的最小 .so（不是探针目标）。
# 只在共享库工装下验证（docs/规范-文件头与受控导入.md §5）：插件直接链接共享的 lua_core，与宿主用
# 同一份进程内核心；若 lua_core 是静态库，跨 DSO 会各有一份核心副本。
if(LUACPP_PLUGIN_RIG)
  add_library(test_native_mod SHARED tests/native/test_native_mod.cpp)
  target_compile_features(test_native_mod PRIVATE cxx_std_23)
  target_link_libraries(test_native_mod PRIVATE lua_core)
endif()

# M7 spike：FFI 的宿主侧验收（ADR-0015）。脚本自带断言，退出码即判据。
lua_probe(ffi_host spikes/m7/ffi_host.cpp)
if(LUACPP_PLUGIN_RIG)
  add_dependencies(lua_probe_ffi_host test_native_mod)
  target_compile_definitions(lua_probe_ffi_host PRIVATE LUACPP_HAVE_TEST_NATIVE_MOD)
endif()

# 三个方向的单次成本（**测量装置，不进 ./test.sh**：会漂的判据比没有判据更糟）。
# 它要直接拿 VM 搭回调桥，所以**不能**和宿主验收程序同一个文件——否则
# "窄接口够不够用"这条判据会被一次 import lua.state 悄悄废掉。
lua_probe(ffi_bench spikes/m7/ffi_bench.cpp)
# vecmath 的测量装置（tools/perf/bg/）：**不进 ./test.sh**，与 ffi_bench 同一档。
lua_probe(vecmath_bench tools/perf/bg/vecmath_bench.cpp)

# object_host：选定类型 + 成员函数 + boxed Mat4 的最小验收（spike，不进 ./test.sh）。
lua_probe(object_host spikes/m7/object_host.cpp)

# table_host：宿主读取 Lua 返回 table 的验收（no table→struct 反射）。
lua_probe(table_host spikes/m7/table_host.cpp)

# multivm_host：同一线程两台 State 互不干扰（Collector::ctx，不是 current_vm）。
lua_probe(multivm_host spikes/m7/multivm_host.cpp)

# generated_api：**生成出来的类型表**的端到端验收（tools/ffi/apigen.py）。
# 注册代码不是手写的：`api_registration.gen.hpp` 由 libclang 的 AST 生成，
# 这个程序只 import 窄接口 + 调 `register_generated_api`，再用脚本验字段
# 真的可读写。`--dump-contract` 给 apigen.py 的 stub 生成器当语义来源。
lua_probe(generated_api spikes/m7/generated_api.cpp)
if(LUACPP_PLUGIN_RIG)
  target_include_directories(lua_probe_generated_api PRIVATE tests/ffi_shapes)
else()
  target_include_directories(generated_api PRIVATE tests/ffi_shapes)
endif()

# 编辑器集成（LSP / DAP）。**默认关**：主构建与 ./test.sh 仍然零外部依赖；
# 这一档需要 vcpkg 的 nlohmann-json（JSON 只在这一档里用，不污染解释器核心）。
#   cmake -S . -B build-editor -G Ninja -DCMAKE_CXX_COMPILER=clang++ \
#     -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLUACPP_WITH_EDITOR=ON \
#     -DCMAKE_TOOLCHAIN_FILE=$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake
option(LUACPP_WITH_EDITOR "构建 luapp-lsp / luapp-dap（需要 vcpkg 的 nlohmann-json）" OFF)
if(LUACPP_WITH_EDITOR)
  find_package(nlohmann_json CONFIG REQUIRED)
  lua_probe(luapp-lsp src/editor/lsp_main.cpp nlohmann_json::nlohmann_json)
  lua_probe(luapp-dap src/editor/dap_main.cpp nlohmann_json::nlohmann_json)
endif()

# M7 spike：加速通道（Lua 编排 + C++ 批量）。**默认关**：主构建不依赖任何外部库，
# 所以 ./test.sh 不需要 vcpkg。需要时用 vcpkg 的 toolchain 打开：
#   cmake -S . -B build-entt -G Ninja -DCMAKE_CXX_COMPILER=clang++ \
#     -DCMAKE_BUILD_TYPE=RelWithDebInfo -DLUACPP_WITH_ENTT=ON \
#     -DCMAKE_TOOLCHAIN_FILE=$VCPKG_ROOT/scripts/buildsystems/vcpkg.cmake
option(LUACPP_WITH_ENTT "构建 ECS 加速通道 spike（需要 EnTT，经 vcpkg）" OFF)
if(LUACPP_WITH_ENTT)
  find_package(EnTT CONFIG REQUIRED)
  lua_probe(ecs_host spikes/m7/ecs_host.cpp EnTT::EnTT)
endif()

# 单元测试（自研最小 harness，无外部依赖，PLAN §5）
lua_probe(gc_tests tests/unit/gc_test.cpp)
lua_probe(str_tests tests/unit/str_test.cpp)
lua_probe(num_tests tests/unit/num_test.cpp)
lua_probe(lex_tests tests/unit/lex_test.cpp)
lua_probe(parse_tests tests/unit/parse_test.cpp)
lua_probe(dump_tests tests/unit/dump_test.cpp)
lua_probe(vm_tests tests/unit/vm_test.cpp)
lua_probe(code_tests tests/unit/code_test.cpp)
lua_probe(data_tests tests/unit/data_test.cpp)
lua_probe(data_bridge_tests tests/unit/data_bridge_test.cpp)

# 差分 harness 本侧驱动（tools/reftable/difftest.py 调用）
# 采样剖析器（**测量装置，不进 ./test.sh**，与 ffi_bench 同一档）。
# -no-pie：运行期地址 == 文件 vaddr，addr2line 可以直接吃采样出来的 RIP。
# prof 是采样剖析器（非探针）：直接链 lua_core；插件模式下它也不是被测路径。
add_executable(prof tools/perf/prof.cpp)
target_link_libraries(prof PRIVATE lua_core)
target_link_options(prof PRIVATE -no-pie)

lua_probe(ourdriver tools/reftable/ourdriver.cpp)

# 浮点 I/O 差分本侧驱动（tools/reftable/floatdiff.py 调用）
lua_probe(ourfloat tools/reftable/ourfloat.cpp)

# 字符串位置差分本侧驱动（tools/reftable/strdiff.py 调用）
lua_probe(ourstr tools/reftable/ourstr.cpp)

# 词法差分本侧驱动（tools/reftable/lexdiff.py 调用）
lua_probe(ourtok tools/reftable/ourtok.cpp)

# 语法差分本侧驱动（tools/reftable/parsediff.py 调用）
lua_probe(ourparse tools/reftable/ourparse.cpp)
# M8 波 7：方言转换器的输入（AST + 每个节点的字节 span）
lua_probe(astdump tools/m8/astdump.cpp)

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
lua_probe(ourdump tools/reftable/ourdump.cpp)

lua_probe(vmrun tools/vmrun.cpp)

lua_probe(vmdriver tools/reftable/vmdriver.cpp)
# vmdriver 的全局 operator new/delete 必须在**宿主可执行文件**里（符号优先级：
# exe > 插件的 .so），否则插件里那份会被 ASan 运行时的 new 抢占而 delete 走本地 ⇒
# alloc-dealloc-mismatch。所以单独一个源文件，挂到可执行目标上。
target_sources(vmdriver PRIVATE tools/reftable/vmdriver_alloc.cpp)
