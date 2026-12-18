// --demo: a made-up Photos library. Pictures are painted on request from a thumb recipe per photo
// (scene, light, people and where they stand), so a library of thousands costs nothing on disk and
// every thumbnail, full view and face crop agrees with the face boxes the model reports.
#include "demo.h"

#include "image.h"
#include "photos.h"
#include "util.h"

#include <algorithm>
#include <cmath>
#include <map>
#include <set>

namespace cr {
namespace {

// ---- randomness ------------------------------------------------------------------------------------
struct Rng {
  uint64_t s;
  explicit Rng(uint64_t seed) : s(seed * 0x9E3779B97F4A7C15ULL + 0x632BE59BD9B4E019ULL) { next(); }
  uint32_t next() {
    s = s * 6364136223846793005ULL + 1442695040888963407ULL;
    uint32_t x = static_cast<uint32_t>(((s >> 18) ^ s) >> 27), r = static_cast<uint32_t>(s >> 59);
    return (x >> r) | (x << ((32 - r) & 31));
  }
  float uni() { return static_cast<float>(next() / 4294967296.0); }
  float range(float a, float b) { return a + (b - a) * uni(); }
  int irange(int a, int b) { return a + static_cast<int>(next() % static_cast<uint32_t>(b - a + 1)); }
  bool chance(float p) { return uni() < p; }
  template <class T>
  const T& pick(const std::vector<T>& v) { return v[next() % v.size()]; }
};

// ---- painting --------------------------------------------------------------------------------------
struct Col {
  float r, g, b;
};
Col mix(Col a, Col b, float t) { return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t}; }
Col hex(uint32_t h) { return {((h >> 16) & 255) / 255.f, ((h >> 8) & 255) / 255.f, (h & 255) / 255.f}; }
Col shade(Col c, float k) { return {c.r * k, c.g * k, c.b * k}; }
float clamp01(float v) { return v < 0 ? 0 : v > 1 ? 1 : v; }

struct Canvas {
  int w, h;
  float u;  // the short side: sizes are fractions of it
  std::vector<Col> px;
  Canvas(int W, int H) : w(W), h(H), u(static_cast<float>(std::min(W, H))), px(static_cast<size_t>(W) * H, Col{0, 0, 0}) {}
  Col& at(int x, int y) { return px[static_cast<size_t>(y) * w + x]; }
  void put(int x, int y, Col c, float a) {
    if (x < 0 || y < 0 || x >= w || y >= h || a <= 0) return;
    Col& p = at(x, y);
    p = mix(p, c, std::min(a, 1.f));
  }
  void ellipse(float X, float Y, float RX, float RY, Col c, float a = 1) {
    if (RX <= 0 || RY <= 0) return;
    int x0 = std::max(0, static_cast<int>(X - RX - 2)), x1 = std::min(w - 1, static_cast<int>(X + RX + 2));
    int y0 = std::max(0, static_cast<int>(Y - RY - 2)), y1 = std::min(h - 1, static_cast<int>(Y + RY + 2));
    float m = std::min(RX, RY);
    for (int y = y0; y <= y1; y++)
      for (int x = x0; x <= x1; x++) {
        float dx = (x + 0.5f - X) / RX, dy = (y + 0.5f - Y) / RY;
        float d = std::sqrt(dx * dx + dy * dy);
        float cov = clamp01((1 - d) * m + 0.5f);
        if (cov > 0) put(x, y, c, cov * a);
      }
  }
  void rect(float x0, float y0, float x1, float y1, Col c, float a = 1) {
    for (int y = std::max(0, static_cast<int>(y0)); y < std::min(h, static_cast<int>(std::ceil(y1))); y++)
      for (int x = std::max(0, static_cast<int>(x0)); x < std::min(w, static_cast<int>(std::ceil(x1))); x++) put(x, y, c, a);
  }
  void triangle(float ax, float ay, float bx, float by, float cx, float cy, Col c, float a = 1) {
    int x0 = std::max(0, static_cast<int>(std::min({ax, bx, cx}) - 1)), x1 = std::min(w - 1, static_cast<int>(std::max({ax, bx, cx}) + 1));
    int y0 = std::max(0, static_cast<int>(std::min({ay, by, cy}) - 1)), y1 = std::min(h - 1, static_cast<int>(std::max({ay, by, cy}) + 1));
    float area = (bx - ax) * (cy - ay) - (by - ay) * (cx - ax);
    if (std::fabs(area) < 1e-3f) return;
    float sgn = area > 0 ? 1.f : -1.f;
    auto edge = [&](float px1, float py1, float px2, float py2, float x, float y) {
      float ex = px2 - px1, ey = py2 - py1, len = std::sqrt(ex * ex + ey * ey);
      return sgn * (ex * (y - py1) - ey * (x - px1)) / std::max(len, 1e-3f);
    };
    for (int y = y0; y <= y1; y++)
      for (int x = x0; x <= x1; x++) {
        float fx = x + 0.5f, fy = y + 0.5f;
        float d = std::min({edge(ax, ay, bx, by, fx, fy), edge(bx, by, cx, cy, fx, fy), edge(cx, cy, ax, ay, fx, fy)});
        float cov = clamp01(d + 0.5f);
        if (cov > 0) put(x, y, c, cov * a);
      }
  }
  void glow(float X, float Y, float R, Col c, float a) {
    int x0 = std::max(0, static_cast<int>(X - 3 * R)), x1 = std::min(w - 1, static_cast<int>(X + 3 * R));
    int y0 = std::max(0, static_cast<int>(Y - 3 * R)), y1 = std::min(h - 1, static_cast<int>(Y + 3 * R));
    for (int y = y0; y <= y1; y++)
      for (int x = x0; x <= x1; x++) {
        float dx = (x - X) / R, dy = (y - Y) / R;
        put(x, y, c, a * std::exp(-(dx * dx + dy * dy)));
      }
  }
  /** Fills everything below top[x] (pixels), with a soft top edge. */
  void fillBelow(const std::vector<float>& top, Col c, Col bottom, float a = 1) {
    for (int x = 0; x < w; x++) {
      float t = top[x];
      for (int y = std::max(0, static_cast<int>(t)); y < h; y++) {
        float cov = clamp01(y + 1 - t);
        put(x, y, mix(c, bottom, clamp01((y - t) / std::max(1.f, h - t))), cov * a);
      }
    }
  }
  void blur(int r) {
    if (r <= 0) return;
    std::vector<Col> tmp(px.size());
    for (int pass = 0; pass < 2; pass++) {
      // horizontal into tmp, then vertical back
      for (int y = 0; y < h; y++) {
        Col acc{0, 0, 0};
        for (int k = -r; k <= r; k++) {
          Col c = at(std::clamp(k, 0, w - 1), y);
          acc = {acc.r + c.r, acc.g + c.g, acc.b + c.b};
        }
        for (int x = 0; x < w; x++) {
          float n = 2.f * r + 1;
          tmp[static_cast<size_t>(y) * w + x] = {acc.r / n, acc.g / n, acc.b / n};
          Col in = at(std::min(w - 1, x + r + 1), y), out = at(std::max(0, x - r), y);
          acc = {acc.r + in.r - out.r, acc.g + in.g - out.g, acc.b + in.b - out.b};
        }
      }
      for (int x = 0; x < w; x++) {
        Col acc{0, 0, 0};
        for (int k = -r; k <= r; k++) {
          Col c = tmp[static_cast<size_t>(std::clamp(k, 0, h - 1)) * w + x];
          acc = {acc.r + c.r, acc.g + c.g, acc.b + c.b};
        }
        for (int y = 0; y < h; y++) {
          float n = 2.f * r + 1;
          at(x, y) = {acc.r / n, acc.g / n, acc.b / n};
          Col in = tmp[static_cast<size_t>(std::min(h - 1, y + r + 1)) * w + x], out = tmp[static_cast<size_t>(std::max(0, y - r)) * w + x];
          acc = {acc.r + in.r - out.r, acc.g + in.g - out.g, acc.b + in.b - out.b};
        }
      }
    }
  }
  Pixels pixels(uint32_t seed) const {
    Pixels p;
    p.w = w;
    p.h = h;
    p.px.resize(static_cast<size_t>(w) * h * 4);
    for (int y = 0; y < h; y++)
      for (int x = 0; x < w; x++) {
        const Col& c = px[static_cast<size_t>(y) * w + x];
        float dx = (x / static_cast<float>(w) - 0.5f) * 1.5f, dy = (y / static_cast<float>(h) - 0.5f) * 1.5f;
        float v = 1 - 0.22f * (dx * dx + dy * dy);
        uint32_t n = static_cast<uint32_t>(x) * 374761393u + static_cast<uint32_t>(y) * 668265263u + seed * 2246822519u;
        n = (n ^ (n >> 13)) * 1274126177u;
        float g = ((n >> 16) & 255) / 255.f - 0.5f;
        auto ch = [&](float f) { return static_cast<uint8_t>(clamp01(f * v + g * 0.022f) * 255.f + 0.5f); };
        uint8_t* o = &p.px[(static_cast<size_t>(y) * w + x) * 4];
        o[0] = ch(c.b);
        o[1] = ch(c.g);
        o[2] = ch(c.r);
        o[3] = 255;
      }
    return p;
  }
};

/** A ridge line: heights (pixels) across the width. */
std::vector<float> ridge(Rng& r, const Canvas& cv, float base, float amp, float roughness) {
  float f[4], ph[4], wt[4] = {0.55f, 0.25f, 0.13f * roughness, 0.07f * roughness};
  for (int i = 0; i < 4; i++) {
    f[i] = r.range(1.5f, 3.f) * static_cast<float>(1 << i);
    ph[i] = r.range(0, 6.283f);
  }
  std::vector<float> top(cv.w);
  for (int x = 0; x < cv.w; x++) {
    float t = x / static_cast<float>(cv.w), s = 0;
    for (int i = 0; i < 4; i++) s += wt[i] * std::sin(t * f[i] * 3.14159f + ph[i]);
    top[x] = (base - amp * s) * cv.h;
  }
  return top;
}

enum Scene { Coast, Mountains, City, Forest, Desert, Snow, Garden, Food, Lake, Screenshot };

struct Light {
  Col top, horizon, sun;
  float sunY;
};
Light lightFor(int t) {
  switch (t) {
    case 1: return {hex(0x2C4A8E), hex(0xF5B56E), hex(0xFFE2A8), 0.42f};  // golden hour
    case 2: return {hex(0x1A1840), hex(0xE9805A), hex(0xFFC08A), 0.5f};   // dusk
    default: return {hex(0x2F74D0), hex(0xBCD8F3), hex(0xFFFBEA), 0.2f};  // day
  }
}

void sky(Canvas& cv, const Light& L, float horizon) {
  for (int y = 0; y < cv.h; y++) {
    float t = clamp01(y / (horizon * cv.h));
    Col c = mix(L.top, L.horizon, std::pow(t, 0.85f));
    for (int x = 0; x < cv.w; x++) cv.at(x, y) = c;
  }
}

void sun(Canvas& cv, const Light& L, float x, float y, float r) {
  cv.glow(x * cv.w, y * cv.h, r * cv.u * 4, L.sun, 0.35f);
  cv.ellipse(x * cv.w, y * cv.h, r * cv.u, r * cv.u, L.sun, 0.95f);
}

void conifer(Canvas& cv, float X, float base, float H, Col c) {
  for (int k = 0; k < 3; k++) {
    float y0 = base - H * (0.35f + 0.3f * k), y1 = base - H * (0.05f + 0.28f * k) + H * 0.15f;
    float half = H * (0.32f - 0.07f * k);
    cv.triangle(X, y0 - H * 0.25f, X - half, y1, X + half, y1, c);
  }
  cv.rect(X - H * 0.03f, base - H * 0.12f, X + H * 0.03f, base, shade(c, 0.6f));
}

void paintScene(Canvas& cv, Rng& r, Scene s, int light) {
  Light L = lightFor(light);
  switch (s) {
    case Coast: {
      float hz = r.range(0.46f, 0.56f);
      sky(cv, L, hz);
      sun(cv, L, r.range(0.25f, 0.75f), light ? hz - 0.06f : L.sunY, 0.05f);
      auto head = ridge(r, cv, hz - 0.01f, 0.05f, 0.6f);
      for (int x = 0; x < cv.w; x++) head[x] = std::max(head[x], (hz - 0.002f) * cv.h + (x < cv.w * 0.45f ? 0.f : cv.h));
      cv.fillBelow(head, mix(L.horizon, hex(0x3A4A5A), 0.55f), mix(L.horizon, hex(0x3A4A5A), 0.55f));
      Col deep = mix(hex(0x0E4C78), L.top, 0.3f), shallow = mix(hex(0x2B8FB3), L.horizon, 0.25f);
      float shore = r.range(0.78f, 0.86f);
      for (int y = static_cast<int>(hz * cv.h); y < cv.h; y++) {
        float t = (y - hz * cv.h) / ((shore - hz) * cv.h);
        for (int x = 0; x < cv.w; x++) cv.at(x, y) = mix(deep, shallow, clamp01(t));
      }
      for (int i = 0; i < 260; i++) {
        float y = r.range(hz, shore) * cv.h, x = r.uni() * cv.w, len = r.range(0.01f, 0.05f) * cv.w * (y / cv.h);
        cv.rect(x, y, x + len, y + std::max(1.f, cv.h * 0.002f), L.sun, light ? 0.45f : 0.25f);
      }
      std::vector<float> sand(cv.w);
      float ph = r.range(0, 6.f);
      for (int x = 0; x < cv.w; x++) sand[x] = (shore + 0.012f * std::sin(x * 9.f / cv.w + ph)) * cv.h;
      cv.fillBelow(sand, hex(0xF4F1EA), hex(0xF4F1EA));
      for (int x = 0; x < cv.w; x++) sand[x] += cv.h * 0.012f;
      cv.fillBelow(sand, mix(hex(0xE3CB9C), L.horizon, 0.15f), hex(0xC9A877));
      break;
    }
    case Lake:
    case Mountains:
    case Snow: {
      bool snow = s == Snow, lake = s == Lake;
      float hz = lake ? r.range(0.55f, 0.62f) : r.range(0.6f, 0.7f);
      sky(cv, L, hz);
      if (!snow || light) sun(cv, L, r.range(0.2f, 0.8f), L.sunY + 0.05f, 0.04f);
      Col haze = mix(L.horizon, hex(0x7C8DA8), 0.45f), front = snow ? hex(0xE8EEF6) : hex(0x23402F);
      for (int k = 0; k < 4; k++) {
        float base = hz - 0.28f + k * 0.085f;
        auto top = ridge(r, cv, base, 0.14f - k * 0.02f, 1.f);
        Col c = snow ? mix(hex(0xF4F7FB), hex(0x9DB0C8), k / 3.f * 0.6f) : mix(haze, front, k / 3.f);
        cv.fillBelow(top, c, shade(c, snow ? 0.92f : 0.8f));
        if (!snow && k == 0)  // snow on the highest peaks
          for (int x = 0; x < cv.w; x++)
            if (top[x] < (base - 0.06f) * cv.h)
              for (int y = static_cast<int>(top[x]); y < static_cast<int>((base - 0.06f) * cv.h); y++) cv.put(x, y, hex(0xF2F5FA), 0.85f);
      }
      if (lake) {
        int H = static_cast<int>(hz * cv.h);
        for (int y = H; y < cv.h; y++)
          for (int x = 0; x < cv.w; x++) {
            int sy = std::max(0, 2 * H - y);
            cv.at(x, y) = mix(cv.at(x, sy), hex(0x1D4E63), 0.35f + 0.25f * (y - H) / static_cast<float>(cv.h - H));
          }
        for (int i = 0; i < 160; i++) {
          float y = r.range(hz, 1.f) * cv.h, x = r.uni() * cv.w;
          cv.rect(x, y, x + r.range(0.01f, 0.04f) * cv.w, y + std::max(1.f, cv.h * 0.0015f), hex(0xFFFFFF), 0.12f);
        }
      } else if (snow) {
        for (int i = 0; i < 14; i++) conifer(cv, r.uni() * cv.w, r.range(0.85f, 1.02f) * cv.h, r.range(0.12f, 0.22f) * cv.h, hex(0x1E3A2E));
      }
      break;
    }
    case Forest: {
      float hz = r.range(0.55f, 0.62f);
      sky(cv, L, hz);
      sun(cv, L, r.range(0.2f, 0.8f), L.sunY, 0.04f);
      cv.fillBelow(ridge(r, cv, hz - 0.08f, 0.08f, 1), mix(L.horizon, hex(0x5E7C6A), 0.6f), hex(0x4C6B58));
      for (int row = 0; row < 4; row++) {
        Col c = mix(mix(L.horizon, hex(0x355E45), 0.7f), hex(0x12261B), row / 3.f);
        int n = 10 + row * 4;
        for (int i = 0; i < n; i++) {
          float H = (0.16f + row * 0.09f) * cv.h * r.range(0.8f, 1.2f);
          conifer(cv, r.uni() * cv.w, (hz + 0.06f + row * 0.1f) * cv.h, H, c);
        }
      }
      std::vector<float> g(cv.w, (hz + 0.33f) * cv.h);
      cv.fillBelow(g, hex(0x2C4A2A), hex(0x1A2E19));
      break;
    }
    case City: {
      float hz = 0.8f;
      sky(cv, L, hz);
      if (light) sun(cv, L, r.range(0.6f, 0.85f), 0.55f, 0.045f);
      Col bld = light ? hex(0x232A3D) : hex(0x5C6C86);
      for (int layer = 0; layer < 2; layer++) {
        float x = -r.range(0, 0.05f);
        while (x < 1) {
          float bw = r.range(0.04f, 0.1f), bh = r.range(0.22f, 0.55f) * (layer ? 1.f : 0.8f);
          Col c = layer ? bld : mix(bld, L.horizon, 0.45f);
          float x0 = x * cv.w, x1 = (x + bw) * cv.w, y0 = (hz - bh) * cv.h;
          cv.rect(x0, y0, x1, hz * cv.h + 2, c);
          if (layer) {
            float ww = cv.u * 0.008f, gap = cv.u * 0.016f;
            for (float wy = y0 + gap; wy < hz * cv.h - gap; wy += gap * 1.4f)
              for (float wx = x0 + gap * 0.6f; wx < x1 - gap * 0.6f; wx += gap)
                if (r.chance(light ? 0.45f : 0.12f)) cv.rect(wx, wy, wx + ww, wy + ww * 1.3f, light ? hex(0xFFD58A) : hex(0xDDE8F5), 0.9f);
          }
          x += bw + r.range(0.002f, 0.02f);
        }
      }
      std::vector<float> street(cv.w, hz * cv.h);
      cv.fillBelow(street, light ? hex(0x1A1F2C) : hex(0x46505E), hex(0x14171F));
      if (light)
        for (int i = 0; i < 40; i++) {
          float x = r.uni() * cv.w, y = r.range(hz + 0.02f, 0.98f) * cv.h;
          cv.glow(x, y, cv.u * 0.012f, r.chance(0.5f) ? hex(0xFFB35C) : hex(0xFF5D5D), 0.6f);
        }
      break;
    }
    case Desert: {
      float hz = r.range(0.55f, 0.65f);
      Light D = L;
      D.horizon = mix(L.horizon, hex(0xF7C98B), 0.4f);
      sky(cv, D, hz);
      sun(cv, D, r.range(0.2f, 0.8f), D.sunY + 0.05f, 0.05f);
      cv.fillBelow(ridge(r, cv, hz - 0.03f, 0.05f, 0.5f), mix(D.horizon, hex(0x9A6A55), 0.5f), hex(0x9A6A55));
      for (int k = 0; k < 3; k++) {
        auto top = ridge(r, cv, hz + 0.08f + k * 0.12f, 0.06f, 0.3f);
        Col c = mix(hex(0xE0A96D), hex(0xC27C44), k / 2.f);
        cv.fillBelow(top, mix(c, D.sun, 0.15f), shade(c, 0.8f));
      }
      for (int i = 0; i < 3; i++) {
        float X = r.uni() * cv.w, B = r.range(0.8f, 0.95f) * cv.h, H = r.range(0.12f, 0.2f) * cv.h;
        Col g = hex(0x3E5B3A);
        cv.rect(X - H * 0.06f, B - H, X + H * 0.06f, B, g);
        cv.rect(X - H * 0.3f, B - H * 0.6f, X - H * 0.06f, B - H * 0.52f, g);
        cv.rect(X - H * 0.3f, B - H * 0.85f, X - H * 0.22f, B - H * 0.52f, g);
      }
      break;
    }
    case Garden: {
      float hz = r.range(0.3f, 0.4f);
      sky(cv, L, hz);
      cv.fillBelow(ridge(r, cv, hz + 0.02f, 0.04f, 1), hex(0x2F5A2C), hex(0x29502A));
      std::vector<float> lawn(cv.w, (hz + 0.08f) * cv.h);
      cv.fillBelow(lawn, hex(0x5E9A45), hex(0x3D7330));
      static const uint32_t petals[] = {0xF06292, 0xFFD54F, 0xFFFFFF, 0xE53935, 0xBA68C8, 0xFF8A65};
      Col pc = hex(petals[r.next() % 6]), pc2 = hex(petals[r.next() % 6]);
      for (int i = 0; i < 700; i++) {
        float y = r.range(hz + 0.1f, 1.02f), x = r.uni();
        float sz = cv.u * (0.004f + 0.022f * (y - hz)) * r.range(0.7f, 1.3f);
        Col c = r.chance(0.6f) ? pc : pc2;
        cv.ellipse(x * cv.w, y * cv.h, sz, sz * 0.8f, c);
        cv.ellipse(x * cv.w, y * cv.h, sz * 0.3f, sz * 0.3f, hex(0xF9C846));
      }
      break;
    }
    case Food: {
      // A table seen from above: wood, marble or slate; one to three plates, bowls and cups.
      int table = r.irange(0, 2);
      Col base = table == 0 ? hex(r.chance(0.5f) ? 0x8B5E3C : 0x6E4A33) : table == 1 ? hex(0xE7E3DC) : hex(0x2F3438);
      float ph = r.range(0, 6);
      for (int y = 0; y < cv.h; y++)
        for (int x = 0; x < cv.w; x++) {
          float grain = table == 0 ? 0.5f + 0.5f * std::sin(x * 0.02f + std::sin(y * 0.003f + ph) * 3.f)
                                   : 0.5f + 0.5f * std::sin((x + y * 0.6f) * 0.004f + std::sin(x * 0.011f + ph) * 2.f);
          cv.at(x, y) = shade(base, (table == 0 ? 0.85f : 0.93f) + (table == 0 ? 0.15f : 0.07f) * grain);
        }
      static const uint32_t foods[] = {0x6BAA3A, 0xE0452B, 0xF2C14E, 0xC8763A, 0x8E3B2E, 0xF7E7B4, 0x3F7D3A, 0xF08A4B};
      static const uint32_t plates[] = {0xF5F3EE, 0x2E3A4A, 0xD9C9AE, 0xF5F3EE};
      int dishes = r.irange(1, 3);
      for (int k = 0; k < dishes; k++) {
        float R = cv.u * (dishes == 1 ? r.range(0.3f, 0.38f) : r.range(0.17f, 0.26f));
        float X = dishes == 1 ? r.range(0.4f, 0.6f) * cv.w : r.range(0.22f, 0.78f) * cv.w;
        float Y = dishes == 1 ? r.range(0.42f, 0.58f) * cv.h : r.range(0.28f, 0.72f) * cv.h;
        bool bowl = r.chance(0.35f);
        Col plate = hex(plates[r.next() % 4]);
        cv.glow(X + R * 0.08f, Y + R * 0.1f, R * 0.9f, hex(0x000000), 0.3f);
        cv.ellipse(X, Y, R, R, plate);
        cv.ellipse(X, Y, R * (bowl ? 0.86f : 0.78f), R * (bowl ? 0.86f : 0.78f), shade(plate, bowl ? 0.8f : 0.96f));
        if (bowl) {
          Col soup = hex(foods[r.next() % 8]);
          cv.ellipse(X, Y, R * 0.8f, R * 0.8f, soup);
          for (int i = 0; i < 8; i++) {
            float a = r.range(0, 6.283f), d = R * 0.55f * std::sqrt(r.uni());
            cv.ellipse(X + std::cos(a) * d, Y + std::sin(a) * d, R * 0.07f, R * 0.07f, hex(foods[r.next() % 8]));
          }
        } else {
          int n = r.irange(10, 30);
          float spread = r.range(0.35f, 0.62f);
          for (int i = 0; i < n; i++) {
            float a = r.range(0, 6.283f), d = R * spread * std::sqrt(r.uni());
            float sz = R * r.range(0.07f, 0.18f);
            cv.ellipse(X + std::cos(a) * d, Y + std::sin(a) * d, sz, sz * r.range(0.6f, 1.f), hex(foods[r.next() % 8]));
          }
        }
      }
      if (r.chance(0.6f)) {
        float cx = r.pick(std::vector<float>{0.12f, 0.88f}) * cv.w, cy = r.range(0.15f, 0.85f) * cv.h, cr = cv.u * 0.1f;
        cv.ellipse(cx, cy, cr, cr, hex(0xFAFAFA));
        cv.ellipse(cx, cy, cr * 0.78f, cr * 0.78f, r.chance(0.5f) ? hex(0x5A3A22) : hex(0xC9A06B));
      }
      break;
    }
    case Screenshot: {
      Col bg = hex(r.chance(0.5f) ? 0xF2F2F7 : 0x1C1C1E);
      bool dark = bg.r < 0.5f;
      for (auto& p : cv.px) p = bg;
      Col card = dark ? hex(0x2C2C2E) : hex(0xFFFFFF), ink = dark ? hex(0x8E8E93) : hex(0xC7C7CC);
      Col accent = hex(r.pick(std::vector<uint32_t>{0x0A84FF, 0x30D158, 0xFF9F0A, 0xBF5AF2}));
      float y = 0.06f * cv.h;
      cv.rect(0.06f * cv.w, y, 0.5f * cv.w, y + 0.025f * cv.h, dark ? hex(0xF2F2F7) : hex(0x1C1C1E));
      y += 0.06f * cv.h;
      while (y < 0.92f * cv.h) {
        float hgt = r.range(0.08f, 0.2f) * cv.h;
        cv.rect(0.05f * cv.w, y, 0.95f * cv.w, y + hgt, card);
        cv.rect(0.09f * cv.w, y + 0.02f * cv.h, 0.2f * cv.w, y + 0.02f * cv.h + 0.11f * cv.w, accent, 0.85f);
        for (float ly = y + 0.025f * cv.h; ly < y + hgt - 0.02f * cv.h; ly += 0.022f * cv.h)
          cv.rect(0.26f * cv.w, ly, r.range(0.5f, 0.88f) * cv.w, ly + 0.009f * cv.h, ink);
        y += hgt + 0.02f * cv.h;
      }
      break;
    }
  }
}

// ---- people and pets -------------------------------------------------------------------------------
struct PersonDef {
  const char* name;
  uint32_t skin, hair, shirt;
  bool longHair;
};
const PersonDef kPeople[] = {
    {"Ava Martin", 0xE8B894, 0x3B2416, 0x2F6FDE, true},   {"Leo Martin", 0xD9A27A, 0x1E1612, 0xE0563B, false},
    {"Maya Patel", 0xB97E57, 0x0F0B0A, 0x2DBE8C, true},   {"Sam Rivera", 0xC68A60, 0x2A1A10, 0xF2C14E, false},
    {"Nora Kim", 0xF0C9A5, 0x14110F, 0x8E5BE8, true},     {"Oliver Brooks", 0x8D5A3B, 0x0E0A08, 0x3A9BD9, false},
    {"", 0xE2B08A, 0x6B4A2E, 0x7A8A99, false},
};
constexpr int kNamed = 6, kUnnamed = 6, kHumans = 7;
struct PetDef {
  const char* name;
  int kind;  // 1 dog, 2 cat
  uint32_t fur, dark;
};
const PetDef kPets[] = {{"Biscuit", 1, 0xC88B4A, 0x7A4A22}, {"Miso", 2, 0x8A8F98, 0x4E525A}};

struct Figure {
  int who;   // person 0..6, or 100 + pet
  float x, y, size;  // head centre (0..1 of width/height), head height as a fraction of the short side
};

/** The head's box in 0..1 of the picture: what Photos calls the face. */
void faceBox(const Figure& f, int w, int h, float& x, float& y, float& bw, float& bh) {
  float u = static_cast<float>(std::min(w, h)), H = f.size * u;
  bool pet = f.who >= 100;
  float rx = (pet ? 0.95f : 0.78f) * H, ry = (pet ? 0.85f : 1.f) * H;
  x = (f.x * w - rx) / w;
  y = (f.y * h - ry) / h;
  bw = 2 * rx / w;
  bh = 2 * ry / h;
}

void paintFigure(Canvas& cv, const Figure& f) {
  float X = f.x * cv.w, Y = f.y * cv.h, H = f.size * cv.u;
  if (f.who >= 100) {
    const PetDef& p = kPets[f.who - 100];
    Col fur = hex(p.fur), dark = hex(p.dark);
    cv.ellipse(X, Y + 2.0f * H, 1.35f * H, 1.15f * H, shade(fur, 0.92f));
    if (p.kind == 1) {
      cv.ellipse(X - 0.88f * H, Y + 0.05f * H, 0.32f * H, 0.7f * H, dark);
      cv.ellipse(X + 0.88f * H, Y + 0.05f * H, 0.32f * H, 0.7f * H, dark);
      cv.ellipse(X, Y, 0.92f * H, 0.82f * H, fur);
      cv.ellipse(X, Y + 0.4f * H, 0.46f * H, 0.33f * H, mix(fur, hex(0xFFFFFF), 0.45f));
      cv.ellipse(X, Y + 0.26f * H, 0.15f * H, 0.11f * H, hex(0x1A1412));
    } else {
      cv.triangle(X - 0.85f * H, Y - 0.25f * H, X - 0.65f * H, Y - 1.05f * H, X - 0.2f * H, Y - 0.6f * H, fur);
      cv.triangle(X + 0.85f * H, Y - 0.25f * H, X + 0.65f * H, Y - 1.05f * H, X + 0.2f * H, Y - 0.6f * H, fur);
      cv.ellipse(X, Y, 0.92f * H, 0.8f * H, fur);
      cv.ellipse(X, Y + 0.32f * H, 0.3f * H, 0.2f * H, mix(fur, hex(0xFFFFFF), 0.4f));
      cv.triangle(X - 0.08f * H, Y + 0.18f * H, X + 0.08f * H, Y + 0.18f * H, X, Y + 0.28f * H, hex(0xD98A8A));
    }
    Col eye = p.kind == 1 ? hex(0x1A1412) : hex(0x7FB04A);
    cv.ellipse(X - 0.33f * H, Y - 0.15f * H, 0.1f * H, 0.11f * H, eye);
    cv.ellipse(X + 0.33f * H, Y - 0.15f * H, 0.1f * H, 0.11f * H, eye);
    return;
  }
  const PersonDef& p = kPeople[f.who];
  Col skin = hex(p.skin), hair = hex(p.hair), shirt = hex(p.shirt);
  if (p.longHair) cv.ellipse(X, Y + 0.45f * H, 1.0f * H, 1.35f * H, hair);
  cv.ellipse(X, Y + 2.35f * H, 1.9f * H, 1.35f * H, shirt);
  cv.ellipse(X, Y + 1.25f * H, 0.62f * H, 0.25f * H, shade(shirt, 0.8f));
  cv.ellipse(X, Y + 0.95f * H, 0.33f * H, 0.55f * H, shade(skin, 0.88f));
  cv.ellipse(X, Y - 0.12f * H, 0.84f * H, 0.92f * H, hair);
  cv.ellipse(X, Y + 0.08f * H, 0.74f * H, 0.9f * H, skin);
  cv.ellipse(X - 0.28f * H, Y + 0.02f * H, 0.075f * H, 0.09f * H, hex(0x231A16));
  cv.ellipse(X + 0.28f * H, Y + 0.02f * H, 0.075f * H, 0.09f * H, hex(0x231A16));
  cv.ellipse(X - 0.42f * H, Y + 0.32f * H, 0.14f * H, 0.08f * H, hex(0xE88A7A), 0.25f);
  cv.ellipse(X + 0.42f * H, Y + 0.32f * H, 0.14f * H, 0.08f * H, hex(0xE88A7A), 0.25f);
  cv.ellipse(X, Y + 0.5f * H, 0.2f * H, 0.07f * H, hex(0xB5524A));
  cv.ellipse(X, Y + 0.46f * H, 0.2f * H, 0.05f * H, skin);
}

// ---- the library -----------------------------------------------------------------------------------
struct Recipe {
  Scene scene = Coast;
  int light = 0;
  uint32_t seed = 0;
  int w = 4032, h = 3024;  // what the "camera" recorded
  float blur = 0;          // background softness, fraction of the short side
  std::vector<Figure> figures;
};

Pixels paint(const Recipe& rc, int longEdge) {
  float k = static_cast<float>(longEdge) / std::max(rc.w, rc.h);
  int w = std::max(16, static_cast<int>(rc.w * k)), h = std::max(16, static_cast<int>(rc.h * k));
  Canvas cv(w, h);
  Rng r(rc.seed);
  paintScene(cv, r, rc.scene, rc.light);
  if (rc.blur > 0) cv.blur(std::max(1, static_cast<int>(rc.blur * cv.u)));
  std::vector<Figure> figs = rc.figures;
  std::sort(figs.begin(), figs.end(), [](const Figure& a, const Figure& b) { return a.size < b.size; });
  for (auto& f : figs) paintFigure(cv, f);
  return cv.pixels(rc.seed);
}

struct PlaceDef {
  std::string city, region, country;
  double lat, lon;
};
struct TripDef {
  std::string title, memory;
  PlaceDef place;
  int y, mo, d, days;
  std::vector<Scene> scenes;
  std::vector<std::string> pois;
  std::vector<int> company;
  int light;  // the light the memory remembers (0 day, 1 golden, 2 dusk)
};

std::vector<std::string> labelsFor(Scene s, int light) {
  switch (s) {
    case Coast: return light ? std::vector<std::string>{"Beach", "Ocean", "Sunset", "Sky"} : std::vector<std::string>{"Beach", "Ocean", "Sand", "Sky"};
    case Lake: return {"Lake", "Mountain", "Water", "Reflection"};
    case Mountains: return {"Mountain", "Landscape", "Hiking", "Sky"};
    case Snow: return {"Snow", "Mountain", "Winter", "Skiing"};
    case Forest: return {"Forest", "Tree", "Nature", "Hiking"};
    case City: return light ? std::vector<std::string>{"City", "Skyline", "Night", "Lights"} : std::vector<std::string>{"City", "Building", "Street", "Architecture"};
    case Desert: return {"Desert", "Sand", "Cactus", "Sky"};
    case Garden: return {"Flower", "Garden", "Plant", "Grass"};
    case Food: return {"Food", "Dish", "Dinner", "Table"};
    case Screenshot: return {"Screenshot", "Text"};
  }
  return {};
}

std::string uuidFrom(Rng& r) {
  return fmt("%08X-%04X-4%03X-A%03X-%04X%08X", r.next(), r.next() & 0xFFFF, r.next() & 0xFFF, r.next() & 0xFFF, r.next() & 0xFFFF, r.next());
}

class DemoSource : public Source {
 public:
  DemoSource(int seed, const std::string& nm, const std::string& sid, bool mac) : mac_(mac) {
    kind = mac ? Kind::Mac : Kind::Device;
    name = nm;
    id = sid;
    build(seed);
  }

  bool enumerate(const Batch& batch, const std::atomic<bool>& cancel, std::string&) override {
    std::vector<SourceFile> files;
    files.reserve(model_->assets.size());
    for (int i = 0; i < static_cast<int>(model_->assets.size()); i++) {
      if (cancel) return false;
      const PhotoAsset& a = model_->assets[i];
      SourceFile f;
      f.path = "/" + a.dir + "/" + a.file;
      f.name = a.file;
      f.size = a.size;
      f.modified = a.meta->taken;
      f.meta = a.meta;
      f.group = a.uuid;
      f.asset = i;
      f.thumbRef = "thumb:" + std::to_string(i);
      files.push_back(std::move(f));
    }
    batch(std::move(files));
    return true;
  }
  bool read(const SourceFile& f, Bytes& out, const std::string& ref) override {
    int i = indexOf(f);
    if (i < 0) return false;
    bool thumb = startsWith(ref, "thumb:");
    Pixels p = paint(recipes_[i], thumb ? 640 : 2400);
    return encodeJpeg(p, thumb ? 0.82f : 0.9f, out);
  }
  bool quickThumb(const SourceFile& f, Bytes& out) override { return read(f, out, "thumb:"); }
  bool remote() const override { return false; }
  std::shared_ptr<const PhotosModel> photos() override { return model_; }

 private:
  int indexOf(const SourceFile& f) const {
    if (f.asset >= 0 && f.asset < static_cast<int>(recipes_.size())) return f.asset;
    auto it = byPath_.find(f.path);
    return it == byPath_.end() ? -1 : it->second;
  }

  void build(int seed);

  bool mac_;
  std::shared_ptr<PhotosModel> model_;
  std::vector<Recipe> recipes_;
  std::unordered_map<std::string, int> byPath_;
};

void DemoSource::build(int seed) {
  Rng r(static_cast<uint64_t>(seed) * 7919u + 17u);
  auto M = std::make_shared<PhotosModel>();
  PlaceDef home = mac_ ? PlaceDef{"Brooklyn", "New York", "United States", 40.6782, -73.9442}
                       : PlaceDef{"Portland", "Oregon", "United States", 45.5152, -122.6784};
  std::vector<std::string> homePois = mac_ ? std::vector<std::string>{"Home", "Prospect Park", "DUMBO", "Williamsburg", "Brooklyn Bridge Park"}
                                           : std::vector<std::string>{"Home", "Laurelhurst Park", "Pearl District", "Mount Tabor", "Forest Park", "Alberta Street"};
  PlaceDef beach = mac_ ? PlaceDef{"Montauk", "New York", "United States", 41.0359, -71.9545}
                        : PlaceDef{"Cannon Beach", "Oregon", "United States", 45.8918, -123.9615};
  std::vector<TripDef> trips = {
      {"Lisbon & Sintra", "Summer in Lisbon", {"Lisbon", "", "Portugal", 38.7223, -9.1393}, 2025, 6, 12, 6, {City, Coast, Food},
       {"Alfama", "Belém", "Sintra", "Cascais", "Bairro Alto"}, {0, 1}, 1},
      {"Big Sur", "Big Sur Road Trip", {"Big Sur", "California", "United States", 36.2704, -121.8081}, 2026, 11, 26, 5, {Coast, Mountains, Forest},
       {"McWay Falls", "Bixby Bridge", "Pfeiffer Beach"}, {0, 3}, 1},
      {"Kyoto", "Kyoto in Spring", {"Kyoto", "", "Japan", 35.0116, 135.7681}, 2025, 4, 2, 7, {City, Garden, Forest, Food},
       {"Arashiyama", "Gion", "Fushimi Inari", "Philosopher's Path"}, {0, 2}, 0},
      {"Iceland", "Iceland Ring Road", {"Reykjavík", "", "Iceland", 64.1466, -21.9426}, 2023, 9, 14, 6, {Mountains, Snow, Coast, Lake},
       {"Þingvellir", "Vík", "Jökulsárlón", "Snæfellsnes"}, {1, 3}, 0},
      {"Lake Como", "Summer at Lake Como", {"Bellagio", "Lombardy", "Italy", 45.9852, 9.2577}, 2026, 7, 8, 5, {Lake, Mountains, Food, Garden},
       {"Bellagio", "Varenna", "Villa del Balbianello"}, {0, 1, 4}, 1},
      {"Joshua Tree", "Desert Weekend", {"Joshua Tree", "California", "United States", 34.1347, -116.3131}, 2026, 3, 20, 3, {Desert},
       {"Hidden Valley", "Cholla Garden", "Keys View"}, {3, 5}, 2},
      {"Whistler", "Snow Days", {"Whistler", "British Columbia", "Canada", 50.1163, -122.9574}, 2025, 12, 27, 5, {Snow, Mountains, Forest},
       {"Whistler Village", "Peak 2 Peak", "Blackcomb"}, {0, 1}, 0},
      {"Mexico City", "Día de Muertos", {"Mexico City", "", "Mexico", 19.4326, -99.1332}, 2024, 11, 1, 4, {City, Food, Garden},
       {"Coyoacán", "Roma Norte", "Chapultepec"}, {2, 4}, 2},
  };
  if (mac_) trips = {trips[0], trips[3], trips[7], trips[4]};

  struct Pending {
    Recipe rc;
    Wall when;
    PlaceDef place;
    std::string poi;
    int trip;  // index into trips, -1 home
    int moment;
    bool favorite, selfie, portrait, pano, screenshot, edited;
  };
  std::vector<Pending> photos;
  struct MomentDef {
    std::string poi;
    int trip;
  };
  std::vector<MomentDef> moments;

  auto makePhoto = [&](Wall when, const PlaceDef& place, const std::string& poi, int trip, int moment, Scene scene, int light,
                       const std::vector<int>& company, float peopleOdds) {
    Pending p{};
    p.when = when;
    p.place = place;
    p.poi = poi;
    p.trip = trip;
    p.moment = moment;
    p.rc.seed = r.next();
    p.rc.scene = scene;
    p.rc.light = light;
    p.favorite = r.chance(0.07f);
    p.edited = r.chance(0.08f);
    if (scene != Food && scene != Screenshot && r.chance(0.08f)) {
      p.pano = true;
      p.rc.w = 8064;
      p.rc.h = 2420;
    } else if (scene != Screenshot && scene != Food && r.chance(peopleOdds)) {
      // People (or the pet) in front of the place.
      int n = r.chance(0.5f) ? 1 : r.chance(0.7f) ? 2 : 3;
      std::vector<int> who;
      std::vector<int> pool = company;
      if (pool.empty()) pool = {0, 1};
      for (int k = 0; k < n; k++) {
        int c = r.chance(0.12f) && trip < 0 ? r.irange(2, kHumans - 1) : pool[r.next() % pool.size()];
        if (std::find(who.begin(), who.end(), c) == who.end()) who.push_back(c);
      }
      bool pet = trip < 0 && r.chance(0.35f);
      if (pet) {
        if (r.chance(0.6f)) who.clear();
        who.push_back(100 + (mac_ ? 1 : r.chance(0.75f) ? 0 : 1));
      }
      bool tall = who.size() == 1 && r.chance(0.6f);
      if (tall) {
        p.rc.w = 3024;
        p.rc.h = 4032;
        p.portrait = r.chance(0.6f) && who[0] < 100;
        p.selfie = !p.portrait && who[0] == 0 && r.chance(0.5f);
      }
      p.rc.blur = p.portrait ? 0.02f : 0.004f;
      float aspect = static_cast<float>(p.rc.w) / p.rc.h;
      for (size_t k = 0; k < who.size(); k++) {
        Figure f;
        f.who = who[k];
        float span = who.size() == 1 ? 0 : 0.5f / aspect * 1.33f;
        f.x = who.size() == 1 ? r.range(0.4f, 0.6f) : 0.5f - span / 2 + span * k / (who.size() - 1);
        f.size = (tall ? 0.2f : 0.17f) * r.range(0.85f, 1.1f) * (who[k] >= 100 ? 0.9f : 1.f);
        f.y = (tall ? 0.45f : 0.5f) + r.range(-0.03f, 0.03f) + (who[k] >= 100 ? 0.08f : 0.f);
        p.rc.figures.push_back(f);
      }
    } else if (scene == Screenshot) {
      p.screenshot = true;
      p.rc.w = 1179;
      p.rc.h = 2556;
    }
    photos.push_back(std::move(p));
  };

  auto addMoment = [&](Wall start, const PlaceDef& place, const std::string& poi, int trip, const std::vector<Scene>& scenes,
                       const std::vector<int>& company, int n, float peopleOdds, int light) {
    int m = static_cast<int>(moments.size());
    moments.push_back({poi, trip});
    Scene main = scenes[r.next() % scenes.size()];
    Wall t = start;
    for (int k = 0; k < n; k++) {
      Scene s = r.chance(0.75f) ? main : scenes[r.next() % scenes.size()];
      makePhoto(t, place, poi, trip, m, s, light, company, peopleOdds);
      t += r.irange(20, 600);
    }
  };

  // Trips.
  std::set<int64_t> tripDays;
  for (int ti = 0; ti < static_cast<int>(trips.size()); ti++) {
    const TripDef& tr = trips[ti];
    Wall day0 = wallFrom(tr.y, tr.mo, tr.d);
    for (int d = 0; d < tr.days; d++) {
      Wall day = day0 + static_cast<Wall>(d) * 86400;
      tripDays.insert(day / 86400);
      int nm = r.irange(1, 3);
      for (int k = 0; k < nm; k++) {
        int hour = 9 + k * 4 + r.irange(0, 2);
        int light = hour >= 18 ? tr.light ? tr.light : 1 : (k == nm - 1 && r.chance(0.4f) ? 1 : 0);
        addMoment(day + hour * 3600 + r.irange(0, 3000), tr.place, tr.pois[(d + k) % tr.pois.size()], ti, tr.scenes, tr.company,
                  r.irange(3, 12), 0.45f, light);
      }
    }
  }
  // Life at home, a few times a week.
  Wall from = wallFrom(mac_ ? 2023 : 2021, 3, 1), to = wallFrom(2026, 11, 22);
  // What each everyday place looks like.
  auto scenesAt = [&](const std::string& poi) -> std::vector<Scene> {
    if (poi == "Home") return {Food, Garden};
    if (poi == "Forest Park") return {Forest};
    if (poi.find("Park") != std::string::npos || poi == "Mount Tabor") return {Garden, Forest, Lake};
    return {City, Food, City};
  };
  for (Wall day = from; day <= to; day += 86400) {
    if (tripDays.count(day / 86400) || !r.chance(mac_ ? 0.1f : 0.17f)) continue;
    Civil c = civil(day);
    bool winter = c.mo == 12 || c.mo <= 2;
    bool beachDay = !winter && r.chance(0.06f);
    int hour = r.irange(9, 19);
    int light = hour >= 18 ? 1 + r.irange(0, 1) : 0;
    if (beachDay) {
      addMoment(day + hour * 3600, beach, beach.city, -1, {Coast}, {0, 1}, r.irange(4, 10), 0.5f, light);
    } else if (r.chance(0.08f)) {
      addMoment(day + hour * 3600, home, "Home", -1, {Screenshot}, {}, r.irange(1, 2), 0, 0);
    } else {
      const std::string& poi = homePois[r.next() % homePois.size()];
      std::vector<Scene> sc = scenesAt(poi);
      if (winter && r.chance(0.3f)) sc = {Snow};
      addMoment(day + hour * 3600, home, poi, -1, sc, {0, 1}, r.irange(1, 9), 0.55f, light);
    }
  }
  std::sort(photos.begin(), photos.end(), [](const Pending& a, const Pending& b) { return a.when < b.when; });

  // ---- assets --------------------------------------------------------------------------------
  int N = static_cast<int>(photos.size());
  M->assets.resize(N);
  recipes_.resize(N);
  static const char* models[] = {"iPhone 12 Pro", "iPhone 13 Pro", "iPhone 14 Pro", "iPhone 15 Pro", "iPhone 16 Pro", "iPhone 17 Pro"};
  for (int i = 0; i < N; i++) {
    Pending& p = photos[i];
    PhotoAsset& a = M->assets[i];
    a.pk = i + 1;
    a.uuid = uuidFrom(r);
    Civil c = civil(p.when);
    a.dir = fmt("DCIM/%d%02dAPPLE", 100 + (c.y - 2020), c.mo);
    a.file = p.screenshot ? fmt("IMG_%04d.PNG", 1000 + i % 9000) : fmt("IMG_%04d.HEIC", 1000 + i % 9000);
    a.original = a.file;
    a.kind = 0;
    a.size = p.screenshot ? r.irange(300000, 900000) : r.irange(1600000, 4800000) * (p.pano ? 3 : 1);
    a.adjusted = p.edited;
    auto m = std::make_shared<Meta>();
    m->taken = p.when;
    m->width = p.rc.w;
    m->height = p.rc.h;
    m->complete = true;
    if (!p.screenshot) {
      int gen = std::clamp(c.y - 2021 + (c.mo >= 9 ? 1 : 0), 0, 5);
      m->make = "Apple";
      m->model = models[gen];
      m->lens = std::string(models[gen]) + (p.selfie ? " front camera 2.69mm f/1.9" : " back triple camera 6.86mm f/1.78");
      m->fnumber = p.selfie ? 1.9 : 1.78;
      m->focal = p.selfie ? 2.7 : 6.9;
      m->iso = p.rc.light == 2 ? r.irange(400, 1600) : r.irange(32, 200);
      m->exposure = fmt("1/%ds", p.rc.light == 2 ? r.irange(30, 60) : r.irange(120, 2000));
      m->hasLocation = true;
      m->lat = std::round((p.place.lat + r.range(-0.02f, 0.02f)) * 1e6) / 1e6;
      m->lon = std::round((p.place.lon + r.range(-0.02f, 0.02f)) * 1e6) / 1e6;
      std::string region = p.place.region.empty() ? "" : ", " + p.place.region;
      m->place = (p.poi == "Home" || p.poi == p.place.city ? "" : p.poi + ", ") + p.place.city + region + ", " + p.place.country;
    } else {
      m->importedBy = "Screenshots";
    }
    uint32_t f = AF_FROM_PHOTOS;
    if (p.favorite) f |= AF_FAVORITE;
    if (p.portrait) f |= AF_PORTRAIT;
    if (p.selfie) f |= AF_SELFIE;
    if (p.pano) f |= AF_PANO;
    if (p.screenshot) f |= AF_SCREENSHOT;
    if (p.edited) f |= AF_EDITED;
    m->apple = f;
    m->favorite = p.favorite;
    m->panorama = p.pano;
    auto labels = labelsFor(p.rc.scene, p.rc.light);
    for (auto& fg : p.rc.figures) {
      if (fg.who >= 100) {
        labels.push_back(kPets[fg.who - 100].kind == 1 ? "Dog" : "Cat");
        labels.push_back("Pet");
      } else if (std::find(labels.begin(), labels.end(), "People") == labels.end()) {
        labels.push_back("People");
        labels.push_back("Smile");
      }
    }
    for (auto& l : labels) m->labels += (m->labels.empty() ? "" : ", ") + l;
    m->words = lower(m->labels + " " + m->place + " " + p.poi);
    a.meta = m;
    a.city = p.screenshot ? "" : p.place.city;
    a.country = p.screenshot ? "" : p.place.country;
    recipes_[i] = p.rc;
    byPath_["/" + a.dir + "/" + a.file] = i;
    M->byUuid[a.uuid] = i;
  }

  // ---- people and faces -------------------------------------------------------------------------
  int nPeople = kHumans + 2;
  M->people.resize(nPeople);
  for (int k = 0; k < nPeople; k++) {
    PhotoPerson& pp = M->people[k];
    pp.pk = k + 1;
    pp.uuid = uuidFrom(r);
    if (k < kHumans) {
      pp.name = kPeople[k].name;
    } else {
      pp.name = kPets[k - kHumans].name;
      pp.kind = kPets[k - kHumans].kind;
    }
    pp.favorite = k == 0 || k == kHumans;
  }
  auto personOf = [&](int who) { return who >= 100 ? kHumans + (who - 100) : who; };
  for (int i = 0; i < N; i++) {
    for (auto& fg : recipes_[i].figures) {
      PhotoFace fc;
      fc.asset = i;
      fc.person = personOf(fg.who);
      fc.pet = fg.who >= 100;
      faceBox(fg, recipes_[i].w, recipes_[i].h, fc.x, fc.y, fc.w, fc.h);
      int fi = static_cast<int>(M->faces.size());
      M->faces.push_back(fc);
      PhotoAsset& a = M->assets[i];
      a.faces.push_back(fi);
      if (std::find(a.people.begin(), a.people.end(), fc.person) == a.people.end()) a.people.push_back(fc.person);
      PhotoPerson& pp = M->people[fc.person];
      pp.faceCount++;
      // The clearest face: the biggest one, alone in the picture if possible.
      if (pp.keyFace < 0 || (recipes_[i].figures.size() == 1 && fc.w * fc.h > M->faces[pp.keyFace].w * M->faces[pp.keyFace].h)) pp.keyFace = fi;
    }
  }
  for (int i = N - 1; i >= 0; i--)
    for (int p : M->assets[i].people) M->people[p].assets.push_back(i);
  for (auto& a : M->assets)
    for (int p : a.people)
      if (!M->people[p].name.empty()) {
        a.meta->people.push_back(M->people[p].name);
        a.meta->words += " " + lower(M->people[p].name);
      }
  // Photos lists people by how often they appear; keep that order, dropping no one.
  {
    std::vector<int> order(nPeople);
    for (int k = 0; k < nPeople; k++) order[k] = k;
    std::stable_sort(order.begin(), order.end(), [&](int x, int y) {
      bool ex = M->people[x].assets.empty(), ey = M->people[y].assets.empty();
      if (ex != ey) return ey;  // nobody without photos before somebody with
      bool nx = !M->people[x].name.empty(), ny = !M->people[y].name.empty();
      if (nx != ny) return nx;
      return M->people[x].assets.size() > M->people[y].assets.size();
    });
    std::vector<int> newIndex(nPeople);
    std::vector<PhotoPerson> sorted;
    for (int k = 0; k < nPeople; k++) {
      newIndex[order[k]] = k;
      sorted.push_back(std::move(M->people[order[k]]));
    }
    M->people = std::move(sorted);
    for (auto& fc : M->faces) fc.person = newIndex[fc.person];
    for (auto& a : M->assets)
      for (int& p : a.people) p = newIndex[p];
    M->people.erase(std::remove_if(M->people.begin(), M->people.end(), [](const PhotoPerson& p) { return p.assets.empty(); }), M->people.end());
  }

  // ---- collections ------------------------------------------------------------------------------
  auto keyOf = [&](const std::vector<int>& v) {
    int best = v[v.size() / 2], score = -1;
    for (int i : v) {
      int s = (M->assets[i].meta->favorite ? 4 : 0) + (M->assets[i].people.empty() ? 0 : 2) + (M->assets[i].meta->apple & AF_SCREENSHOT ? -10 : 0) +
              static_cast<int>(recipes_[i].seed % 3);
      if (s > score) { score = s; best = i; }
    }
    return best;
  };
  auto add = [&](PhotoCollection::Kind kind, std::string title, std::string sub, std::vector<int> assets) {
    if (assets.empty()) return -1;
    std::sort(assets.begin(), assets.end());
    assets.erase(std::unique(assets.begin(), assets.end()), assets.end());
    PhotoCollection c;
    c.kind = kind;
    c.pk = static_cast<int64_t>(M->collections.size()) + 1;
    c.uuid = uuidFrom(r);
    c.title = std::move(title);
    c.sub = std::move(sub);
    c.start = M->assets[assets.front()].meta->taken;
    c.end = M->assets[assets.back()].meta->taken;
    c.key = keyOf(assets);
    c.assets = std::move(assets);
    M->collections.push_back(std::move(c));
    return static_cast<int>(M->collections.size()) - 1;
  };
  // Moments and days.
  std::map<int, std::vector<int>> byMoment;
  std::map<int64_t, std::vector<int>> byDay;
  for (int i = 0; i < N; i++) {
    byMoment[photos[i].moment].push_back(i);
    byDay[photos[i].when / 86400].push_back(i);
  }
  for (auto& [m, v] : byMoment) {
    const Pending& p = photos[v.front()];
    std::string title = p.poi == "Home" ? "" : p.poi == p.place.city ? p.place.city : p.poi;
    if (p.rc.scene == Screenshot) title.clear();
    int c = add(PhotoCollection::Moment, title, p.place.city, v);
    for (int i : v) M->assets[i].moment = c;
  }
  for (auto& [d, v] : byDay) {
    const Pending& p = photos[v.front()];
    int c = add(PhotoCollection::Day, p.poi == "Home" ? p.place.city : p.poi, {}, v);
    for (int i : v) M->assets[i].day = c;
  }
  // Trips and their memories.
  std::vector<int> best, together, pets, snow, golden, cooking, garden;
  std::map<int, std::vector<int>> bestOf;
  for (int ti = 0; ti < static_cast<int>(trips.size()); ti++) {
    std::vector<int> v;
    for (int i = 0; i < N; i++)
      if (photos[i].trip == ti) v.push_back(i);
    int c = add(PhotoCollection::Trip, trips[ti].title, {}, v);
    for (int i : v) M->assets[i].trip = c;
    std::vector<int> mem;
    for (int i : v)
      if (r.chance(0.55f) || M->assets[i].meta->favorite) mem.push_back(i);
    Civil s = civil(M->assets[v.front()].meta->taken);
    int mc = add(PhotoCollection::Memory, trips[ti].memory, fmt("%s %d", monthName(s.mo), s.y), mem);
    if (mc >= 0) M->collections[mc].favorite = ti == 0;
    for (int i : mem) M->assets[i].in.push_back(mc);
  }
  for (int i = 0; i < N; i++) {
    const PhotoAsset& a = M->assets[i];
    if (a.meta->favorite || (!a.people.empty() && r.chance(0.08f))) bestOf[civil(a.meta->taken).y].push_back(i);
    bool ava = false, leo = false, pet = false;
    for (int p : a.people) {
      if (M->people[p].name == "Ava Martin") ava = true;
      if (M->people[p].name == "Leo Martin") leo = true;
      if (M->people[p].kind) pet = true;
    }
    if (ava && leo) together.push_back(i);
    if (pet) pets.push_back(i);
    if (recipes_[i].scene == Snow) snow.push_back(i);
    if (recipes_[i].light == 1 && (recipes_[i].scene == Coast || recipes_[i].scene == Lake || recipes_[i].scene == Mountains)) golden.push_back(i);
    if (recipes_[i].scene == Food && photos[i].trip < 0) cooking.push_back(i);
    if (recipes_[i].scene == Garden && photos[i].trip < 0) garden.push_back(i);
  }
  auto memory = [&](const std::string& title, const std::string& sub, const std::vector<int>& v) {
    int c = add(PhotoCollection::Memory, title, sub, v);
    if (c >= 0)
      for (int i : M->collections[c].assets) M->assets[i].in.push_back(c);
  };
  for (auto& [y, v] : bestOf) memory(fmt("Best of %d", y), fmt("%d", y), v);
  memory("Ava & Leo", "Together", together);
  memory(mac_ ? "Miso Through the Years" : "Biscuit Through the Years", "Pets", pets);
  memory("Golden Hours", "Over the Years", golden);
  memory("Cooking at Home", "Over the Years", cooking);
  if (!snow.empty()) memory("Winter Wonderland", "Over the Years", snow);

  // Albums, a folder, a shared album.
  auto album = [&](const std::string& title, const std::vector<int>& v, PhotoCollection::Kind k, int parent) {
    int c = add(k, title, {}, v);
    if (c < 0) return c;
    M->collections[c].parent = parent;
    for (int i : M->collections[c].assets) {
      M->assets[i].in.push_back(c);
      M->assets[i].meta->albums.push_back(title);
    }
    return c;
  };
  std::vector<int> favs, roadTrips, family;
  for (int i = 0; i < N; i++) {
    if (M->assets[i].meta->favorite) favs.push_back(i);
    if (photos[i].trip >= 0 && (trips[photos[i].trip].place.country == "United States" || trips[photos[i].trip].place.country == "Canada") &&
        r.chance(0.4f))
      roadTrips.push_back(i);
    if (M->assets[i].people.size() >= 2 && r.chance(0.5f)) family.push_back(i);
  }
  album("Favourites to Print", favs, PhotoCollection::Album, -1);
  album("Kitchen Garden", garden, PhotoCollection::Album, -1);
  int travel = add(PhotoCollection::Folder, "Travel", {}, roadTrips);
  album("Road Trips", roadTrips, PhotoCollection::Album, travel);
  album("Family", family, PhotoCollection::SharedAlbum, -1);

  // Places: one per town.
  std::map<std::string, std::vector<int>> byCity;
  std::map<std::string, std::string> countryOf;
  for (int i = 0; i < N; i++) {
    if (M->assets[i].city.empty()) continue;
    byCity[M->assets[i].city].push_back(i);
    countryOf[M->assets[i].city] = M->assets[i].country;
  }
  for (auto& [city, v] : byCity) add(PhotoCollection::Place, city, countryOf[city], v);

  M->modelVersion = 0;
  M->summary = fmt("demo: %d items, %zu faces, %zu people, %zu collections", N, M->faces.size(), M->people.size(), M->collections.size());
  model_ = M;
}

}  // namespace

std::shared_ptr<Source> openDemo(int seed, const std::string& name, const std::string& id, bool mac) {
  return std::make_shared<DemoSource>(seed, name, id, mac);
}

}  // namespace cr
