// LSP / DAP 共用的 JSON 词汇表。
//
// **不自己造 JSON**：用 vcpkg 的 nlohmann-json（CMake 的 LUACPP_WITH_EDITOR
// 档才需要它，主构建与 ./test.sh 仍然零外部依赖）。协议 framing 只有几十行，
// 而且 LSP 与 DAP 的握手/暂停语义需要我们自己控制，所以只复用 JSON 数据类型。
#pragma once

#include <nlohmann/json.hpp>

namespace editor {

using Json = nlohmann::json;

/// 整数/浮点都按数值写；`Json(3)` 不会变成 3.0（id、行号、列号必须原样回写）。
inline Json jint(std::int64_t v) { return Json(v); }

}  // namespace editor
