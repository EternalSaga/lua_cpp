N = 600
def A(i, j):
    ij = i + j
    return 1.0 / (ij * (ij + 1) * 0.5)
def Av(x, y):
    for i in range(1, N + 1):
        a = 0.0
        for j in range(1, N + 1):
            a += A(i, j) * x[j]
        y[i] = a
def Atv(x, y):
    for i in range(1, N + 1):
        a = 0.0
        for j in range(1, N + 1):
            a += A(j, i) * x[j]
        y[i] = a
u = [0.0] * (N + 1); v = [0.0] * (N + 1); t = [0.0] * (N + 1)
for i in range(1, N + 1):
    u[i] = 1.0
for _ in range(10):
    Av(u, t); Atv(t, v); Av(v, t); Atv(t, u)
vBv = vv = 0.0
for i in range(1, N + 1):
    vBv += u[i] * v[i]
    vv += v[i] * v[i]
import math
print("spectral %.9f" % math.sqrt(vBv / vv))
