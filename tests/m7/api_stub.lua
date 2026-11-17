-- 由 tools/ffi/apigen.py 生成；**不要手改**。
-- 语义来自运行时契约清单（generated_api --dump-contract），
-- 参数名来自 C++ AST（tests/ffi_shapes/api_types.hpp）。重新生成：
--   python3 tools/ffi/apigen.py stub
-- 闸里的 `apigen check` 重新生成后逐字节比对，漂移即红。

---@meta

---@class Vec3
---@field x number
---@field y number
---@field z number
local Vec3 = {}

---@class Body
---@field pos Vec3
---@field hp number
---@field alive boolean
local Body = {}

---@class Entity

---@param x number
---@param y number
---@param z number
---@return Vec3
function make_vec3(x, y, z) end

---@param v Vec3
---@return number
function vec3_len2(v) end

---@param x number
---@param y number
---@param z number
---@param hp number
---@param alive boolean
---@return Body
function make_body(x, y, z, hp, alive) end

---@param v number
---@return Entity
function make_entity(v) end

---@param e Entity
---@return number
function entity_of(e) end

---@param s string
---@return number
function slen(s) end

---@return number
function bump_a() end
