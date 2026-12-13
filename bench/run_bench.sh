#!/usr/bin/env bash
# Reproduces the image-path measurements in README.md.
#
# Answers: how much of the original "slow image decode" was build config and
# algorithm choice, versus a hardware limit?
#
# Needs: g++, python3 (stdlib only), and the zlib runtime. No -dev package is
# required -- decode_bench.cpp declares uncompress() itself and we link against
# whatever libz the system has.
set -euo pipefail
cd "$(dirname "$0")"

# Prefer the usual dev symlink; fall back to the versioned runtime library.
if printf 'int main(){return 0;}' | g++ -x c++ - -o /dev/null -lz 2>/dev/null; then
  ZLIB="-lz"
else
  ZLIB="-l:libz.so.1"
fi
echo "linking zlib as: $ZLIB"

echo "== generating test frames =="
python3 - <<'PY'
import zlib, random, math

def gen_sky(w, h, name, seed=7, base=40, noise=8, nstars=60):
    rnd = random.Random(seed)

    # background: constant sky + gaussian read noise
    b = bytearray(max(0, min(255, int(base + noise * rnd.gauss(0, 1))))
                  for _ in range(w * h))

    # stars: only touch each star's own bounding box, not every pixel
    for _ in range(nstars):
        sx, sy = rnd.randrange(w), rnd.randrange(h)
        amp, sig = rnd.uniform(60, 220), rnd.uniform(0.8, 2.5)
        r = int(3 * sig) + 1
        for y in range(max(0, sy - r), min(h, sy + r + 1)):
            for x in range(max(0, sx - r), min(w, sx + r + 1)):
                d2 = (x - sx) ** 2 + (y - sy) ** 2
                i = y * w + x
                b[i] = max(0, min(255, int(b[i] + amp * math.exp(-d2 / (2 * sig * sig)))))

    for lvl in (1, 6):
        c = zlib.compress(bytes(b), lvl)
        fn = f"{name}_{w}x{h}_l{lvl}.z"
        open(fn, "wb").write(c)
        print(f"  {fn}: {len(b)} -> {len(c)} bytes (ratio {len(b)/len(c):.3f})")

# 680x680 = the ROI hardcoded in Client.cpp main(); 1936x1096 = full IMX290
gen_sky(680, 680, "sky")
gen_sky(1936, 1096, "sky", nstars=200)
PY

echo "== building (-O0 matches the project's CMakeLists, -O2 is the fix) =="
g++ -O0 -o bench_O0 decode_bench.cpp "$ZLIB"
g++ -O2 -o bench_O2 decode_bench.cpp "$ZLIB"

for size in "680 680" "1936 1096"; do
  set -- $size
  for opt in O0 O2; do
    zf="sky_${1}x${2}_l6.z"
    echo
    echo "########## ${1}x${2}  -$opt  ##########"
    ./bench_$opt "$1" "$2" "$zf"
  done
done

echo
echo "== base64 decode (INDI wraps every BLOB in base64 inside XML) =="
g++ -O2 -o b64_O2 b64bench.cpp
./b64_O2 680 680
./b64_O2 1936 1096
