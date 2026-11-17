// generated_api —— **生成出来的类型表**的端到端验收（tools/ffi/apigen.py）。
//
// 它要证明的不是"生成器能打印字符串"，而是三件事一起成立：
//   1. 生成物**编得过**（`Field<&T::x>()` 的成员指针与类型都对）；
//   2. 生成物**语义对**（脚本读到的字段名/偏移/类型就是 C++ 结构体的）；
//   3. 生成物的语义来源**没漂移**（`--check` 重新生成后逐字节相同，
//      见 `tools/ffi/apigen.py check`）。
//
// 只 import 窄接口（ADR-0015 决策 11）；`hostsurface.py` 会检查这一条。
//
// 类型注册**全部来自生成物**；下面手写的只有 extern 的**名字**（那是策略，
// 不是可从 AST 推导的事实）。
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <string_view>

import lua.embed;

#include "api_types.hpp"
// **必须放在 `import lua.embed;` 之后**：生成物里用到 `lua::embed::State`，
// 而它自己不带 include/import（否则每个使用它的 TU 都要重复一遍装配）。
#include "api_registration.gen.hpp"

using namespace lua;

static const char* kScript = R"LUA(
-- 字段表完全由生成物提供：名字错了、偏移错了、类型 id 错了，下面都会红。
local v = make_vec3(1.0, 2.0, 3.0)
assert(type(v) == "Vec3", type(v))
assert(v.x == 1.0 and v.y == 2.0 and v.z == 3.0)
assert(vec3_len2(v) == 14.0)

-- 嵌套字段：Body.pos 的类型是 Vec3（生成器必须按依赖顺序注册）
local b = make_body(1.0, 2.0, 3.0, 7, true)
assert(type(b) == "Body", type(b))
assert(b.pos.x == 1.0 and b.pos.y == 2.0 and b.pos.z == 3.0)
assert(b.hp == 7)          -- int64 字段
assert(b.alive == true)    -- bool 字段
-- 聚合体按值：副本不可写（与 C++ 同规），但读得对就够了
local okc = pcall(function() b.hp = 9 end)
assert(not okc)

-- 强类型标量 + `@lua` 改名：脚本侧叫 entity_of，C++ 名是 entity_value
local e = make_entity(9)
assert(type(e) == "Entity", type(e))
assert(entity_of(e) == 9)
assert(slen("hello") == 5)

-- 上下文 extern：脚本面没有上下文这个参数
assert(bump_a() == 1)
assert(bump_a() == 2)

print("generated_api ok")
)LUA";

int main(int argc, char** argv) {
  embed::State st;
  register_generated_api(st);  // ← 生成的类型表

  // extern 的名字是**策略**（AST 不知道脚本侧该叫什么），所以仍在注册点写。
  // 但参数名/arity/类型由 C++ 签名唯一决定，这里不可能写错。
  st.Extern("make_vec3", &make_vec3);
  st.Extern("vec3_len2", &vec3_len2);
  st.Extern("make_body", &make_body);
  st.Extern("make_entity", &make_entity);
  st.Extern("entity_of", &entity_value);  // C++ 名 entity_value
  st.Extern("slen", &slen);
  ScriptContext ctx;
  st.Extern("bump_a", ctx, &bump_a);

  if (argc > 1 && std::string_view(argv[1]) == "--dump-contract") {
    std::fputs(st.dump_contract().c_str(), stdout);
    std::fputc('\n', stdout);
    return 0;
  }

  const auto r = st.run(kScript, "@generated_api");
  if (!r.ok) {
    std::fprintf(stderr, "generated_api: error: %s\n", r.message.c_str());
    return 1;
  }
  return 0;
}
