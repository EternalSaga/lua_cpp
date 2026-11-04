-- spectral-norm（Benchmarks Game 的经典题）：纯 double 数学 + 显式下标表。
-- 不碰 #t / ipairs / 字符串下标 ⇒ 0-based 方言与参考跑的是同一份程序。
local N = 600
local function A(i, j)
  local ij = i + j
  return 1.0 / (ij * (ij + 1) * 0.5)
end
local function Av(x, y)
  for i = 1, N do
    local a = 0.0
    for j = 1, N do a = a + A(i, j) * x[j] end
    y[i] = a
  end
end
local function Atv(x, y)
  for i = 1, N do
    local a = 0.0
    for j = 1, N do a = a + A(j, i) * x[j] end
    y[i] = a
  end
end
local function AtAv(x, y, t)
  Av(x, t)
  Atv(t, y)
end
local u, v, t = {}, {}, {}
for i = 1, N do u[i] = 1.0 end
for _ = 1, 10 do AtAv(u, v, t) AtAv(v, u, t) end
local vBv, vv = 0.0, 0.0
for i = 1, N do
  local ui, vi = u[i], v[i]
  vBv = vBv + ui * vi
  vv = vv + vi * vi
end
print(string.format("spectral %.9f", math.sqrt(vBv / vv)))
