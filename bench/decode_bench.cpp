// Benchmark harness for the camera-client image path.
// Reproduces the per-frame costs of Client.cpp::onBlobUpdated():
//   1. inflate()                 (.stream.z BLOB)
//   2. Bayer -> RGBA demosaic    (cv::cvtColor(COLOR_BayerGB2RGBA))
//   3. RGB -> RGBA expansion     (extra pass a 4ch cvtColor performs)
//   4. HEAPU8.slice() equivalent (JS-side copy)
// plus a "skip the debayer" fast path for comparison.
//
// Build:  g++ -O0 -o bench_O0 decode_bench.cpp -l:libz.so.1
//         g++ -O2 -o bench_O2 decode_bench.cpp -l:libz.so.1

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <chrono>
#include <vector>

extern "C" {
int uncompress(unsigned char *dest, unsigned long *destLen,
               const unsigned char *source, unsigned long sourceLen);
}

typedef std::chrono::steady_clock Clock;

static double now_ms() {
  auto d = Clock::now().time_since_epoch();
  return (double)std::chrono::duration_cast<std::chrono::nanoseconds>(d).count() / 1e6;
}

static inline int clamp255(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }

//---------------------------------------------------------------------------
// Gradient-corrected bilinear (Malvar-class, 5x5 footprint) demosaic.
// Same footprint and comparable op mix as OpenCV's
// demosaicing_CFA_Bayer_Malvar2004_CN, scalar (no SIMD).
// Bayer layout: even rows = G B G B, odd rows = R G R G  (COLOR_BayerGB)
//---------------------------------------------------------------------------
template <int OUT_CH>
static void demosaic_malvar(const uint8_t *in, uint8_t *out, int w, int h) {
  auto P = [&](int x, int y) -> int {
    if (x < 0) x = -x;
    if (y < 0) y = -y;
    if (x >= w) x = 2 * (w - 1) - x;
    if (y >= h) y = 2 * (h - 1) - y;
    return in[y * w + x];
  };

  for (int y = 0; y < h; y++) {
    const bool greenRow = (y & 1) == 0;
    for (int x = 0; x < w; x++) {
      const bool greenCol = (x & 1) == 0;
      const int c = P(x, y);
      int g, r, b;

      if (greenRow == greenCol) {
        // ----- green sample: one colour horizontal, the other vertical
        const bool horizR = !greenRow;
        g = c;
        int hs = (P(x - 1, y) + P(x + 1, y)) / 2 - (P(x - 2, y) + P(x + 2, y)) / 4;
        int vs = (P(x, y - 1) + P(x, y + 1)) / 2 - (P(x, y - 2) + P(x, y + 2)) / 4;
        if (horizR) { r = c + hs; b = c + vs; }
        else        { b = c + hs; r = c + vs; }
        r = clamp255(r); b = clamp255(b);
      } else {
        // ----- red or blue sample: other two channels interpolated
        const bool isRed = (!greenRow && greenCol);
        int gsum  = P(x - 1, y) + P(x + 1, y) + P(x, y - 1) + P(x, y + 1);
        int gcorr = P(x - 2, y) + P(x + 2, y) + P(x, y - 2) + P(x, y + 2);
        g = clamp255((gsum * 2 + c * 4 - gcorr) / 8);
        int dsum  = P(x - 1, y - 1) + P(x + 1, y - 1) + P(x - 1, y + 1) + P(x + 1, y + 1);
        int opp   = clamp255(c + (dsum - gcorr) / 4);
        if (isRed) { r = c; b = opp; }
        else       { b = c; r = opp; }
      }

      uint8_t *o = out + (size_t)(y * w + x) * OUT_CH;
      o[0] = (uint8_t)r;
      o[1] = (uint8_t)g;
      o[2] = (uint8_t)b;
      if (OUT_CH == 4) o[3] = 255;
    }
  }
}

// ---------- cheap "preview" path: no debayer at all ----------
static void expand_gray_to_rgba(const uint8_t *in, uint8_t *out, int w, int h) {
  for (int i = 0, n = w * h; i < n; i++) {
    uint8_t v = in[i];
    uint8_t *o = out + (size_t)i * 4;
    o[0] = o[1] = o[2] = v;
    o[3] = 255;
  }
}

static void expand_rgb_to_rgba(const uint8_t *in, uint8_t *out, int w, int h) {
  for (int i = 0, n = w * h; i < n; i++) {
    uint8_t *o = out + (size_t)i * 4;
    const uint8_t *s = in + (size_t)i * 3;
    o[0] = s[0]; o[1] = s[1]; o[2] = s[2]; o[3] = 255;
  }
}

struct Result { double ms; };

template <typename F>
static Result timeit(F f, int iters) {
  f();  // warmup
  double best = 1e30;
  for (int i = 0; i < iters; i++) {
    double t0 = now_ms();
    f();
    double t1 = now_ms();
    if (t1 - t0 < best) best = t1 - t0;
  }
  return Result{best};
}

static void report(const char *name, double ms, size_t pixels) {
  printf("%-40s %8.2f ms  %6.2f MP  %6.1f fps  %6.2f ns/px\n",
         name, ms, pixels / 1e6, ms > 0 ? 1000.0 / ms : 0.0,
         ms * 1e6 / (double)pixels);
}

int main(int argc, char **argv) {
  int w = argc > 1 ? atoi(argv[1]) : 680;
  int h = argc > 2 ? atoi(argv[2]) : 680;
  const char *zfile = argc > 3 ? argv[3] : nullptr;
  size_t npx = (size_t)w * h;

  printf("=== %dx%d (%.2f MP) ===\n", w, h, npx / 1e6);

  // synthetic noisy Bayer frame (sensor noise compresses badly, like reality)
  std::vector<uint8_t> bayer(npx);
  uint32_t seed = 12345;
  for (size_t i = 0; i < npx; i++) {
    seed = seed * 1664525u + 1013904223u;
    bayer[i] = (uint8_t)(((seed >> 24) ^ (i * 7)) & 0xff);
  }

  std::vector<uint8_t> rgb(npx * 3), rgba(npx * 4);

  Result r_malvar_rgb  = timeit([&] { demosaic_malvar<3>(bayer.data(), rgb.data(), w, h); }, 15);
  report("demosaic Malvar 5x5 -> RGB (3ch)", r_malvar_rgb.ms, npx);

  Result r_malvar_rgba = timeit([&] { demosaic_malvar<4>(bayer.data(), rgba.data(), w, h); }, 15);
  report("demosaic Malvar 5x5 -> RGBA (4ch)", r_malvar_rgba.ms, npx);

  Result r_expand = timeit([&] { expand_rgb_to_rgba(rgb.data(), rgba.data(), w, h); }, 15);
  report("RGB->RGBA expand pass (extra pass)", r_expand.ms, npx);

  Result r_gray = timeit([&] { expand_gray_to_rgba(bayer.data(), rgba.data(), w, h); }, 15);
  report("Bayer -> RGBA expand (no debayer)", r_gray.ms, npx);

  std::vector<uint8_t> copy1(npx);
  Result r_copy1 = timeit([&] { memcpy(copy1.data(), bayer.data(), npx); }, 20);
  report("memcpy 1 ch (HEAPU8.slice equiv)", r_copy1.ms, npx);

  std::vector<uint8_t> copy4(npx * 4);
  Result r_copy4 = timeit([&] { memcpy(copy4.data(), rgba.data(), npx * 4); }, 20);
  report("memcpy 4 ch (actual JS slice cost)", r_copy4.ms, npx);

  double zms = 0;
  if (zfile) {
    FILE *f = fopen(zfile, "rb");
    if (!f) { printf("cannot open %s\n", zfile); return 1; }
    fseek(f, 0, SEEK_END);
    long zlen = ftell(f);
    fseek(f, 0, SEEK_SET);
    std::vector<uint8_t> z((size_t)zlen);
    if (fread(z.data(), 1, (size_t)zlen, f) != (size_t)zlen) { printf("read fail\n"); return 1; }
    fclose(f);

    std::vector<uint8_t> out(npx);
    unsigned long outlen = npx;
    Result r_z = timeit([&] {
      outlen = npx;
      uncompress(out.data(), &outlen, z.data(), (unsigned long)zlen);
    }, 15);
    zms = r_z.ms;

    printf("--- zlib ---\n");
    printf("  compressed %ld -> %lu bytes (ratio %.3f)\n", zlen, outlen,
           (double)outlen / (double)zlen);
    report("zlib uncompress", r_z.ms, npx);
  }

  printf("\n--- realistic per-frame budget (single core) ---\n");
  double full = r_malvar_rgba.ms + r_copy4.ms + zms;
  printf("  full path   (inflate+debayer+copy) %7.2f ms -> %5.1f fps\n", full, 1000.0 / full);
  double fast = r_gray.ms + r_copy4.ms + zms;
  printf("  preview path (inflate+expand+copy) %7.2f ms -> %5.1f fps\n", fast, 1000.0 / fast);
  double nodebayer = zms + r_copy1.ms;
  printf("  raw pass-through (inflate+copy)    %7.2f ms -> %5.1f fps\n", nodebayer,
         nodebayer > 0 ? 1000.0 / nodebayer : 0.0);
  return 0;
}
