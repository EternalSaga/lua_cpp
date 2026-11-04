-- n-body：float 密集 + 7 元素小数组。只用 B 作为下标基，两侧同一份源码。
local B = 0
local N = 1000000
local PI = 3.141592653589793
local SOLAR_MASS = 4 * PI * PI
local DAYS = 365.24
local bodies = {}
local function mk(a,b,c,d,e,f,g)
  local t = {}
  t[B+0]=a t[B+1]=b t[B+2]=c t[B+3]=d t[B+4]=e t[B+5]=f t[B+6]=g
  return t
end
bodies[B+0] = mk(0,0,0,0,0,0, SOLAR_MASS)
bodies[B+1] = mk(4.84143144246472090e+00,-1.16032004402742839e+00,-1.03622044471123109e-01,
  1.66007664274403694e-03*DAYS,7.69901118419740425e-03*DAYS,-6.90460016972063023e-05*DAYS,
  9.54791938424326609e-04*SOLAR_MASS)
bodies[B+2] = mk(8.34336671824457987e+00,4.12479856412430479e+00,-4.03523417114321381e-01,
  -2.76742510726862411e-03*DAYS,4.99852801234917238e-03*DAYS,2.30417297573763929e-05*DAYS,
  2.85885980666130812e-04*SOLAR_MASS)
bodies[B+3] = mk(1.28943695621391310e+01,-1.51111514016986312e+01,-2.23307578892655734e-01,
  2.96460137564761618e-03*DAYS,2.37847173959480950e-03*DAYS,-2.96589568540237556e-05*DAYS,
  4.36624404335156298e-05*SOLAR_MASS)
bodies[B+4] = mk(1.53796971148509165e+01,-2.59193146099879641e+01,1.79258772950371181e-01,
  2.68067772490389322e-03*DAYS,1.62824170038242295e-03*DAYS,-9.51592254519715870e-05*DAYS,
  5.15138902046611451e-05*SOLAR_MASS)
local function advance(dt)
  for i = B, B+4 do
    local bi = bodies[i]
    local bix, biy, biz, bim = bi[B+0], bi[B+1], bi[B+2], bi[B+6]
    for j = i + 1, B+4 do
      local bj = bodies[j]
      local dx = bix - bj[B+0]
      local dy = biy - bj[B+1]
      local dz = biz - bj[B+2]
      local d2 = dx*dx + dy*dy + dz*dz
      local mag = dt / (d2 * math.sqrt(d2))
      local bm = bj[B+6] * mag
      bi[B+3] = bi[B+3] - dx * bm
      bi[B+4] = bi[B+4] - dy * bm
      bi[B+5] = bi[B+5] - dz * bm
      local bim2 = bim * mag
      bj[B+3] = bj[B+3] + dx * bim2
      bj[B+4] = bj[B+4] + dy * bim2
      bj[B+5] = bj[B+5] + dz * bim2
    end
  end
  for i = B, B+4 do
    local b = bodies[i]
    b[B+0] = b[B+0] + dt * b[B+3]
    b[B+1] = b[B+1] + dt * b[B+4]
    b[B+2] = b[B+2] + dt * b[B+5]
  end
end
local function energy()
  local e = 0.0
  for i = B, B+4 do
    local bi = bodies[i]
    local bi3, bi4, bi5, bim = bi[B+3], bi[B+4], bi[B+5], bi[B+6]
    e = e + 0.5 * bim * (bi3*bi3 + bi4*bi4 + bi5*bi5)
    for j = i + 1, B+4 do
      local bj = bodies[j]
      local dx = bi[B+0] - bj[B+0]
      local dy = bi[B+1] - bj[B+1]
      local dz = bi[B+2] - bj[B+2]
      e = e - (bim * bj[B+6]) / math.sqrt(dx*dx + dy*dy + dz*dz)
    end
  end
  return e
end
for _ = 1, N do advance(0.01) end
print(string.format("nbody %.9f", energy()))
