// tests/ffi_shapes/api_types.hpp — **类型表生成器**的语料。
//
// 这是一个**纯头文件**：没有 modules、没有 FFI 依赖、类型都是平凡的。
// `tools/ffi/sig_dump.cpp`（libclang）把它倒成 JSON，`tools/ffi/apigen.py`
// 再从 JSON 生成两样东西：
//
//   1. `api_registration.gen.hpp`：`Scalar/Aggregate` 的字段表。**字段名和顺序
//      都不是手抄的**——它们来自 AST。生成物由闸里的 `--check` 保证不漂移。
//   2. `tests/m7/api_stub.lua`：Lua 注解 stub。语义（名字/arity/返回值/可失败）
//      来自运行时契约清单（`generated_api --dump-contract`），这里只提供
//      **参数名**——C++ 的函数指针类型里没有参数名，这是唯一可靠来源。
//
// 两条注解是**策略**，不是事实（工具只倒事实）：
//   `/// @lua <name>`  脚本侧名字与 C++ 名不同时用
//   `/// @ffi skip`    这个类型/函数不进生成物
#pragma once

#include <cstdint>
#include <string_view>

/// 强类型标量（`enum class`）。
enum class Entity : std::uint32_t { invalid = 0 };

struct Vec3 {
  float x = 0.0f;
  float y = 0.0f;
  float z = 0.0f;
};

/// 嵌套字段（Body.pos 的类型是 Vec3）：生成器要按依赖顺序注册。
struct Body {
  Vec3 pos;
  std::int64_t hp = 0;
  bool alive = false;
};

/// 宿主上下文：**不是脚本可见类型**。生成器跳过它（`@ffi skip`），
/// 而带它的 extern 在清单里是 `has_context: true`、arity 不含它。
/// @ffi skip
struct ScriptContext {
  std::int64_t bumps = 0;
};

inline Vec3 make_vec3(double x, double y, double z) {
  return Vec3{static_cast<float>(x), static_cast<float>(y),
              static_cast<float>(z)};
}

inline double vec3_len2(Vec3 v) {
  return static_cast<double>(v.x * v.x + v.y * v.y + v.z * v.z);
}

inline Body make_body(double x, double y, double z, std::int64_t hp, bool alive) {
  Body b;
  b.pos = Vec3{static_cast<float>(x), static_cast<float>(y),
               static_cast<float>(z)};
  b.hp = hp;
  b.alive = alive;
  return b;
}

inline Entity make_entity(std::int64_t v) {
  return static_cast<Entity>(static_cast<std::uint32_t>(v));
}

/// 脚本侧叫 `entity_of`（与 C++ 名不同）：钉住 `@lua` 映射真的被用上。
/// @lua entity_of
inline std::int64_t entity_value(Entity e) {
  return static_cast<std::int64_t>(e);
}

/// 语料的字符串面：只测长度，无机器语义。
/// @ffi string:freeform
inline std::int64_t slen(std::string_view s) {
  return static_cast<std::int64_t>(s.size());
}

/// 带宿主上下文的 extern：脚本看到 `bump_a()`，宿主拿到 `ScriptContext&`。
inline std::int64_t bump_a(ScriptContext& c) { return ++c.bumps; }
