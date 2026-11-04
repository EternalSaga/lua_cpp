import math
PI = 3.141592653589793
SOLAR_MASS = 4*PI*PI
DAYS = 365.24
bodies = [
 [0,0,0,0,0,0, SOLAR_MASS],
 [4.84143144246472090e+00,-1.16032004402742839e+00,-1.03622044471123109e-01,
  1.66007664274403694e-03*DAYS,7.69901118419740425e-03*DAYS,-6.90460016972063023e-05*DAYS,
  9.54791938424326609e-04*SOLAR_MASS],
 [8.34336671824457987e+00,4.12479856412430479e+00,-4.03523417114321381e-01,
  -2.76742510726862411e-03*DAYS,4.99852801234917238e-03*DAYS,2.30417297573763929e-05*DAYS,
  2.85885980666130812e-04*SOLAR_MASS],
 [1.28943695621391310e+01,-1.51111514016986312e+01,-2.23307578892655734e-01,
  2.96460137564761618e-03*DAYS,2.37847173959480950e-03*DAYS,-2.96589568540237556e-05*DAYS,
  4.36624404335156298e-05*SOLAR_MASS],
 [1.53796971148509165e+01,-2.59193146099879641e+01,1.79258772950371181e-01,
  2.68067772490389322e-03*DAYS,1.62824170038242295e-03*DAYS,-9.51592254519715870e-05*DAYS,
  5.15138902046611451e-05*SOLAR_MASS],
]
def advance(dt):
    for i in range(5):
        bi = bodies[i]
        bix, biy, biz, bim = bi[0], bi[1], bi[2], bi[6]
        for j in range(i+1, 5):
            bj = bodies[j]
            dx = bix - bj[0]; dy = biy - bj[1]; dz = biz - bj[2]
            d2 = dx*dx + dy*dy + dz*dz
            mag = dt / (d2 * math.sqrt(d2))
            bm = bj[6] * mag
            bi[3] -= dx*bm; bi[4] -= dy*bm; bi[5] -= dz*bm
            bim2 = bim * mag
            bj[3] += dx*bim2; bj[4] += dy*bim2; bj[5] += dz*bim2
    for i in range(5):
        b = bodies[i]
        b[0] += dt*b[3]; b[1] += dt*b[4]; b[2] += dt*b[5]
def energy():
    e = 0.0
    for i in range(5):
        bi = bodies[i]
        e += 0.5*bi[6]*(bi[3]*bi[3] + bi[4]*bi[4] + bi[5]*bi[5])
        for j in range(i+1, 5):
            bj = bodies[j]
            dx = bi[0]-bj[0]; dy = bi[1]-bj[1]; dz = bi[2]-bj[2]
            e -= (bi[6]*bj[6]) / math.sqrt(dx*dx+dy*dy+dz*dz)
    return e
for _ in range(1000000):
    advance(0.01)
print("nbody %.9f" % energy())
