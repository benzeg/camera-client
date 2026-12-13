// Measures base64-decode cost for the INDI BLOB path: every frame arrives as
// base64 inside the XML <oneBlob> element, so a 680x680 RAW8 frame is ~617 KB
// of text that has to be decoded before anything else can touch it.
//
// Build: g++ -O2 -o b64_O2 b64bench.cpp
//        g++ -O0 -o b64_O0 b64bench.cpp

#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

static double now_ms() {
  const auto d = std::chrono::steady_clock::now().time_since_epoch();
  return std::chrono::duration_cast<std::chrono::nanoseconds>(d).count() / 1e6;
}

static const char ALPHABET[] =
    "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

// -1 = invalid, -2 = '=' padding, otherwise the 6-bit value
static int8_t DECODE[256];

static void init_decode_table() {
  for (int i = 0; i < 256; i++) DECODE[i] = -1;
  for (int i = 0; i < 64; i++) DECODE[(unsigned char)ALPHABET[i]] = (int8_t)i;
  DECODE[(unsigned char)'='] = -2;
}

int main(int argc, char **argv) {
  const int w = argc > 1 ? atoi(argv[1]) : 680;
  const int h = argc > 2 ? atoi(argv[2]) : 680;
  const size_t raw = (size_t)w * h;
  const size_t enc_len = ((raw + 2) / 3) * 4;

  init_decode_table();

  std::vector<uint8_t> base64(enc_len);
  std::vector<uint8_t> out(raw);

  // encode synthetic noisy sensor data
  uint32_t seed = 12345;
  for (size_t i = 0, j = 0; i < raw; i += 3, j += 4) {
    uint8_t v[3] = {0, 0, 0};
    for (int k = 0; k < 3; k++) {
      if (i + k < raw) {
        seed = seed * 1664525u + 1013904223u;
        v[k] = (uint8_t)(seed >> 24);
      }
    }
    base64[j + 0] = ALPHABET[v[0] >> 2];
    base64[j + 1] = ALPHABET[((v[0] & 0x03) << 4) | (v[1] >> 4)];
    base64[j + 2] = (i + 1 < raw) ? ALPHABET[((v[1] & 0x0f) << 2) | (v[2] >> 6)] : '=';
    base64[j + 3] = (i + 2 < raw) ? ALPHABET[v[2] & 0x3f] : '=';
  }

  auto decode = [&]() {
    size_t o = 0;
    int acc = 0, bits = 0;
    for (size_t i = 0; i < enc_len; i++) {
      const int8_t d = DECODE[base64[i]];
      if (d < 0) continue;
      acc = (acc << 6) | d;
      bits += 6;
      if (bits >= 8) {
        bits -= 8;
        out[o++] = (uint8_t)((acc >> bits) & 0xff);
      }
    }
  };

  decode();  // warmup
  double best = 1e30;
  for (int k = 0; k < 15; k++) {
    const double t0 = now_ms();
    decode();
    const double t1 = now_ms();
    if (t1 - t0 < best) best = t1 - t0;
  }

  printf("%dx%d: %zu raw bytes -> %zu base64 chars\n", w, h, raw, enc_len);
  printf("base64 decode: %.2f ms (%.1f MB/s of decoded output)\n", best,
         (double)raw / 1e6 / (best / 1e3));
  return 0;
}
