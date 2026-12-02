# Benchmark workload for CPython: pure-Python computation with no I/O and no
# clock. Prints checksums so that every engine's output can be compared.
def fannkuch(n):
    perm1 = list(range(n)); count = [0] * n; max_flips = 0; checksum = 0; r = n; nperm = 0
    while True:
        while r != 1:
            count[r - 1] = r; r -= 1
        perm = perm1[:]; flips = 0; k = perm[0]
        while k:
            perm[:k + 1] = perm[k::-1]; flips += 1; k = perm[0]
        max_flips = max(max_flips, flips); checksum += flips if nperm % 2 == 0 else -flips
        while True:
            if r == n:
                return checksum, max_flips
            p0 = perm1[0]; perm1[:r] = perm1[1:r + 1]; perm1[r] = p0
            count[r] -= 1
            if count[r] > 0:
                break
            r += 1
        nperm += 1

def words(n):
    seed = 12345; out = []
    for _ in range(n):
        seed = (seed * 1103515245 + 12345) & 0x7FFFFFFF
        out.append("w%x" % (seed % 5000))
    return out

print(fannkuch(8))
ws = words(120000)
freq = {}
for w in ws:
    freq[w] = freq.get(w, 0) + 1
top = sorted(freq.items(), key=lambda kv: (-kv[1], kv[0]))[:5]
print(len(freq), top)
print(len("".join(sorted(set(ws)))), sum(len(w) for w in ws))
acc = 0
for i in range(300000):
    acc = (acc * 31 + i * i) % 1000000007
print(acc)
print(sum(x * 0.5 for x in range(200000)), sorted([(i * 7919) % 10007 for i in range(60000)])[30000])
