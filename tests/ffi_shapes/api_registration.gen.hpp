// 由 tools/ffi/apigen.py 从 C++ AST 生成；**不要手改**。
// 来源：tests/ffi_shapes/api_types.hpp
// 重新生成：python3 tools/ffi/apigen.py fields
//
// 字段名与顺序来自 AST（tools/ffi/sig_dump.cpp）；闸里的 `apigen check`
// 重新生成后逐字节比对，漂移即红。

#pragma once

// 调用点必须已经 `import lua.embed;`（这里不带 include/import：
// 否则每个使用它的 TU 都要重复一遍装配）。
inline void register_generated_api(lua::embed::State& st) {
  st.Aggregate<Vec3>("Vec3")
      .Field<&Vec3::x>()
      .Field<&Vec3::y>()
      .Field<&Vec3::z>();
  st.Boxed<Body>("Body")
      .Field<&Body::pos>()
      .Field<&Body::hp>()
      .Field<&Body::alive>();
  st.Scalar<Entity>("Entity");
}
