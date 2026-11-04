-- binary-trees：分配 + GC 密集，**只用命名字段**（与下标基无关）⇒ 两侧同一份源码。
local N = 16
local function bottomUpTree(depth)
  if depth > 0 then
    depth = depth - 1
    local t = {}
    t.left = bottomUpTree(depth)
    t.right = t.left
    return t
  end
  return {}
end
local function itemCheck(tree)
  local l = tree.left
  if l ~= nil then
    return 1 + itemCheck(l) + itemCheck(tree.right)
  end
  return 1
end
local check = 0
for d = 4, N, 2 do
  local iterations = 2 ^ (N - d + 4)
  local c2 = 0
  for _ = 1, iterations do
    c2 = c2 + itemCheck(bottomUpTree(d))
  end
  check = check + c2
end
print(string.format("trees %d", check))
