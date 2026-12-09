# Blue noise threshold map by the void-and-cluster method (Ulichney 1993), on a torus
import numpy as np, sys
N = 64
SIGMA = 1.9
rng = np.random.default_rng(20261210)
fy = np.fft.fftfreq(N)[:, None]; fx = np.fft.fftfreq(N)[None, :]
G = np.exp(-2.0 * (np.pi * SIGMA) ** 2 * (fx * fx + fy * fy))  # gaussian in the frequency domain
def energy(b): return np.real(np.fft.ifft2(np.fft.fft2(b.astype(np.float64)) * G))
def tightest(b): e = energy(b); e[~b] = -np.inf; return np.unravel_index(np.argmax(e), e.shape)
def largest_void(b): e = energy(b); e[b] = np.inf; return np.unravel_index(np.argmin(e), e.shape)
n0 = N * N // 10
b = np.zeros((N, N), bool); b.flat[rng.choice(N * N, n0, replace=False)] = True
while True:  # initial binary pattern: move the tightest cluster into the largest void until stable
    c = tightest(b); b[c] = False
    v = largest_void(b)
    b[v] = True
    if v == c: break
rank = np.zeros((N, N), np.int32)
p = b.copy()
for r in range(n0 - 1, -1, -1):  # phase 1
    c = tightest(p); p[c] = False; rank[c] = r
p = b.copy()
for r in range(n0, N * N):  # phase 2 and 3: energy is linear, so filling voids works for both halves
    v = largest_void(p); p[v] = True; rank[v] = r
assert sorted(rank.flatten().tolist()) == list(range(N * N))
np.save('bn64.npy', rank)
# quality: radially averaged power spectrum, low frequencies should be nearly empty
t = (rank + 0.5) / (N * N) - 0.5
P = np.abs(np.fft.fft2(t)) ** 2 / (N * N)
rad = np.sqrt((fx * N) ** 2 + (fy * N) ** 2)
lo = P[(rad > 0) & (rad < N * 0.125)].mean(); hi = P[(rad > N * 0.3) & (rad < N * 0.5)].mean()
w = (rng.random((N, N)) - 0.5); Pw = np.abs(np.fft.fft2(w)) ** 2 / (N * N)
print('blue noise: low band power %.5f, high band power %.5f, ratio %.1f' % (lo, hi, hi / lo))
print('white noise: low %.5f high %.5f' % (Pw[(rad > 0) & (rad < N * 0.125)].mean(), Pw[(rad > N * 0.3) & (rad < N * 0.5)].mean()))
