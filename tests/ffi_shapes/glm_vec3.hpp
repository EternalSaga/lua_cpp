// 真实宿主类型：`src/math/lua.vecmath.cppm` 里 `.Aggregate<glm::vec3>("Vec3")`
// 注册的就是它。这个 TU 只做一件事——**强制实例化** `glm::vec<3, float, defaultp>`。
//
// 为什么需要这一行 `sizeof`（实测）：只写 `glm::vec3 keep();` **不会**实例化
// 模板，AST 里那个类型是 Incomplete（`clang_Type_getSizeOf` 报 **-2**，不是 12），
// 于是对账拿不到布局。`sizeof` 要求完整类型，实例化才真的发生。
#pragma once
#include <glm/glm.hpp>

static_assert(sizeof(glm::vec3) == 12,
              "glm::vec3 的布局变了：对账器与 .Field<&glm::vec3::x>() 都要重新看");

glm::vec3 keep_vec3();
