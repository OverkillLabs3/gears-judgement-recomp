// gowj - see gowj_button_art.h.

#include "gowj_button_art.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace rex::glue {

const IconTexture kIconTextures[] = {
    {"WarfareHUD_ActionIcons", 512, 262144, 0x03D94A31F455F388ull, 0x8A0, {0x13, 0xF8, 0x91, 0x79, 0x31, 0x13, 0x0F, 0x11, 0x84, 0x30, 0x00, 0x00, 0x95, 0xD5, 0x15, 0x95}},
    {"HUD_ActionIcons2", 256, 65536, 0x34C456DE6B2E90AFull, 0xC0, {0x07, 0x46, 0xE2, 0x49, 0x02, 0xD6, 0x00, 0x04, 0xF7, 0xBE, 0x08, 0x41, 0x55, 0x55, 0x00, 0xEB}},
    {"HUD_Dir_ButtonA", 32, 16384, 0x522E6FD2F52EE997ull, 0x230, {0x04, 0xFB, 0x32, 0x7E, 0xD0, 0xFA, 0x40, 0x0A, 0x54, 0x02, 0x00, 0x00, 0x55, 0x55, 0x70, 0x56}},
    {"HUD_Dir_ButtonB", 32, 16384, 0x472BC22B620A3671ull, 0x230, {0x04, 0xFB, 0x32, 0x7E, 0xD0, 0xFA, 0x40, 0x0A, 0xA8, 0xE3, 0x00, 0x00, 0x55, 0x55, 0x78, 0x57}},
    {"HUD_Dir_ButtonX", 32, 16384, 0xA89C2617206C928Cull, 0x230, {0x04, 0xFB, 0x32, 0x7E, 0xD0, 0xFA, 0x40, 0x0A, 0x23, 0x93, 0x00, 0x00, 0x55, 0x55, 0x70, 0x56}},
    {"HUD_Dir_ButtonY", 32, 16384, 0x13D687FED02DB98Cull, 0x230, {0x04, 0xFB, 0x32, 0x7E, 0xD0, 0xFA, 0x40, 0x0A, 0xAB, 0x80, 0x00, 0x20, 0x55, 0x55, 0x70, 0x57}},
    {"HUD_Dir_ButtonRS", 32, 16384, 0x1D2E87D9580CDF06ull, 0x110, {0x0D, 0xF8, 0x7D, 0xC9, 0x15, 0x53, 0x00, 0x20, 0x84, 0x10, 0x00, 0x00, 0x55, 0x55, 0x09, 0xB5}},
    {"dpad_buttons", 104, 16384, 0xE44DA4591E95FCD3ull, 0x190, {0x06, 0xFA, 0x98, 0x49, 0x29, 0x13, 0x01, 0x90, 0xFF, 0xFF, 0x08, 0x21, 0x55, 0x55, 0x25, 0x95}},
    {"Gears3_WeaponIcons", 512, 262144, 0x57A224F414D97AA5ull, 0x150, {0x0D, 0xC6, 0x92, 0x49, 0x79, 0xDC, 0x0E, 0xF9, 0xFF, 0xFF, 0x08, 0x61, 0x55, 0x55, 0x15, 0xD5}},
};
const size_t kIconTextureCount = std::size(kIconTextures);

namespace {

struct Point { float x, y; };

// One painted button: its middle and radius, and the little rings around it that show where it sits on the pad.
struct Place {
  int texture;
  ButtonId button;
  float x, y, r;
  Point rings[3];        // {0, 0} = none
  float box[4];          // cleared instead of a circle: left, top, right, bottom
};
const Place kPlaces[] = {
    {0, kButtonY, 192, 349.7f, 12.3f, {{182.3f, 362.3f}, {202.5f, 362.3f}, {192.5f, 370.7f}}, {}},
    {0, kButtonA, 229.7f, 343.5f, 12.3f, {{220.3f, 329}, {230, 320.3f}, {240, 329}}, {}},
    {0, kButtonA, 266, 344.3f, 11.5f, {{256.2f, 329}, {266, 320.3f}, {276.2f, 329}}, {}},
    {0, kButtonB, 313.8f, 329.3f, 12.3f, {{300, 320.3f}, {292, 329.5f}, {300, 339.7f}}, {}},
    {0, kButtonX, 345, 329.3f, 12.3f, {{360, 320.3f}, {368, 329.5f}, {360, 339.7f}}, {}},
    {0, kButtonX, 391.2f, 330.5f, 11.5f, {{405.8f, 320.3f}, {414, 329.5f}, {405.8f, 339.7f}}, {}},
    {0, kButtonY, 405.7f, 434.7f, 12, {{396, 448}, {416.3f, 448}, {406.3f, 456.7f}}, {}},
    {0, kButtonRS, 443, 460, 14, {}, {}},
    {0, kButtonRS, 478.3f, 460.7f, 12.7f, {}, {}},
    {1, kButtonB, 112.6f, 15.4f, 13, {{98, 6.6f}, {90, 15.4f}, {98, 26}}, {}},
    {1, kButtonB, 112.4f, 46.8f, 11.5f, {{98, 38.4f}, {90, 47.6f}, {98, 58}}, {}},
    {1, kButtonLT, 17, 147, 12, {}, {0, 129, 35, 165}},
    {1, kButtonLT, 17.5f, 185.5f, 11, {}, {3, 168, 33, 202}},
    {1, kButtonRT, 65.5f, 147.5f, 11, {}, {49, 130, 81, 164}},
    {1, kButtonRT, 65.5f, 185.5f, 12, {}, {47, 167, 82, 204}},
    {1, kButtonY, 19, 222, 11.5f, {{9.4f, 235.6f}, {29.4f, 235.6f}, {19.6f, 244}}, {}},
    {1, kButtonY, 59, 222, 11, {{49.6f, 235.6f}, {69.2f, 235.6f}, {59.4f, 244}}, {}},
    {2, kButtonA, 16, 16.5f, 12.5f, {}, {0, 0, 32, 32}},
    {3, kButtonB, 16, 16.5f, 12.5f, {}, {0, 0, 32, 32}},
    {4, kButtonX, 16, 16.5f, 12.5f, {}, {0, 0, 32, 32}},
    {5, kButtonY, 16, 16.5f, 12.5f, {}, {0, 0, 32, 32}},
    {6, kButtonRS, 16, 16.5f, 12.5f, {}, {0, 0, 32, 32}},
    {7, kButtonRight, 25, 26, 18, {}, {0, 0, 52, 52}},
    {7, kButtonUp, 79, 26, 18, {}, {52, 0, 104, 52}},
    {7, kButtonLeft, 25, 78, 18, {}, {0, 52, 52, 104}},
    {7, kButtonDown, 79, 78, 18, {}, {52, 52, 104, 104}},
    {8, kButtonRB, 306, 255, 11, {}, {290, 241, 322, 269}},
    {8, kButtonLB, 352, 255, 11, {}, {336, 243, 368, 267}},
};

struct Pixel { float r = 0, g = 0, b = 0, a = 0; };  // 0..255, not multiplied

// ---- The texture ----

size_t BlockAt(int bx, int by, int width) {  // the console's tiling, for blocks of 16 bytes
  const int pitch = ((width / 4) + 31) & ~31;
  const uint32_t macro = uint32_t((bx >> 5) + (by >> 5) * (pitch >> 5)) << 11;
  const uint32_t micro = uint32_t((bx & 7) + ((by & 6) << 2)) << 4;
  const uint32_t o = macro + ((micro & ~15u) << 1) + (micro & 15) + (uint32_t(by & 8) << 7) + (uint32_t(by & 1) << 4);
  return ((o & ~511u) << 3) + ((o & 448) << 2) + (o & 63) + (uint32_t(by & 16) << 7) + (uint32_t((((by & 8) >> 2) + (bx >> 3)) & 3) << 6);
}

Pixel From565(uint32_t c) { return {float((c >> 11) * 255) / 31, float((c >> 5 & 63) * 255) / 63, float((c & 31) * 255) / 31, 255}; }
uint32_t To565(const Pixel& p) {
  const auto part = [](float v, int most) { return uint32_t(std::clamp(int(std::lround(v * float(most) / 255)), 0, most)); };
  return part(p.r, 31) << 11 | part(p.g, 63) << 5 | part(p.b, 31);
}

void ReadBlock(const uint8_t* block, Pixel out[16]) {
  uint8_t b[16];
  for (int i = 0; i < 16; ++i) b[i] = block[i ^ 1];
  float alpha[8] = {float(b[0]), float(b[1])};
  for (int i = 1; i < 7; ++i) alpha[i + 1] = b[0] > b[1] ? float(b[0] * (7 - i) + b[1] * i) / 7 : i < 5 ? float(b[0] * (5 - i) + b[1] * i) / 5 : i == 5 ? 0.0f : 255.0f;
  uint64_t which = 0;
  for (int i = 0; i < 6; ++i) which |= uint64_t(b[2 + i]) << (8 * i);
  const Pixel c0 = From565(uint32_t(b[8] | b[9] << 8)), c1 = From565(uint32_t(b[10] | b[11] << 8));
  const auto mix = [&](float t) { return Pixel{c0.r + (c1.r - c0.r) * t, c0.g + (c1.g - c0.g) * t, c0.b + (c1.b - c0.b) * t, 0}; };
  const Pixel color[4] = {c0, c1, mix(1.0f / 3), mix(2.0f / 3)};
  const uint32_t index = uint32_t(b[12] | b[13] << 8 | b[14] << 16) | uint32_t(b[15]) << 24;
  for (int i = 0; i < 16; ++i) {
    out[i] = color[index >> (2 * i) & 3];
    out[i].a = alpha[which >> (3 * i) & 7];
  }
}

void WriteBlock(const Pixel in[16], uint8_t* block) {
  uint8_t b[16] = {};
  float least = 255, most = 0;
  for (int i = 0; i < 16; ++i) least = std::min(least, in[i].a), most = std::max(most, in[i].a);
  b[0] = uint8_t(std::lround(most));
  b[1] = uint8_t(std::lround(least));
  uint64_t which = 0;
  if (b[0] > b[1])
    for (int i = 0; i < 16; ++i) {
      const int step = int(std::lround((float(b[0]) - in[i].a) * 7 / float(b[0] - b[1])));
      which |= uint64_t(step <= 0 ? 0 : step >= 7 ? 1 : step + 1) << (3 * i);
    }
  for (int i = 0; i < 6; ++i) b[2 + i] = uint8_t(which >> (8 * i));
  // The two colours that lie farthest apart; what cannot be seen does not count.
  int from = -1, to = -1;
  float far = -1;
  const auto apart = [](const Pixel& p, const Pixel& q) { return (p.r - q.r) * (p.r - q.r) + 2 * (p.g - q.g) * (p.g - q.g) + (p.b - q.b) * (p.b - q.b); };
  for (int i = 0; i < 16; ++i)
    for (int k = i; k < 16; ++k)
      if (in[i].a > 4 && in[k].a > 4 && apart(in[i], in[k]) > far) far = apart(in[i], in[k]), from = i, to = k;
  uint32_t c0 = from < 0 ? 0 : To565(in[from]), c1 = from < 0 ? 0 : To565(in[to]);
  if (c0 < c1) std::swap(c0, c1);
  uint32_t index = 0;
  if (c0 != c1) {
    const Pixel p = From565(c0), q = From565(c1);
    for (int i = 0; i < 16; ++i) {
      float best = 1e9f;
      uint32_t pick = 0;
      for (uint32_t k = 0; k < 4; ++k) {
        const float t = k == 0 ? 0.0f : k == 1 ? 1.0f : k == 2 ? 1.0f / 3 : 2.0f / 3;
        const float d = apart(in[i], {p.r + (q.r - p.r) * t, p.g + (q.g - p.g) * t, p.b + (q.b - p.b) * t, 0});
        if (d < best) best = d, pick = k;
      }
      index |= pick << (2 * i);
    }
  }
  b[8] = uint8_t(c0), b[9] = uint8_t(c0 >> 8), b[10] = uint8_t(c1), b[11] = uint8_t(c1 >> 8);
  for (int i = 0; i < 4; ++i) b[12 + i] = uint8_t(index >> (8 * i));
  for (int i = 0; i < 16; ++i) block[i ^ 1] = b[i];
}

// ---- Drawing ----

struct Canvas {
  int x0, y0, w, h;
  std::vector<Pixel> pixels;

  Pixel& At(int x, int y) { return pixels[size_t(y - y0) * size_t(w) + size_t(x - x0)]; }

  // Lays a colour over every pixel by how much of it lies inside (4 x 4 samples).
  template <typename Inside>
  void Fill(Pixel color, const Inside& inside) {
    for (int y = y0; y < y0 + h; ++y)
      for (int x = x0; x < x0 + w; ++x) {
        int in = 0;
        for (int i = 0; i < 16; ++i) in += inside(float(x) + (float(i % 4) + 0.5f) / 4, float(y) + (float(i / 4) + 0.5f) / 4);
        if (!in) continue;
        Pixel& p = At(x, y);
        const float over = color.a / 255 * float(in) / 16, under = p.a / 255 * (1 - over), all = over + under;
        p = {(color.r * over + p.r * under) / all, (color.g * over + p.g * under) / all, (color.b * over + p.b * under) / all, all * 255};
      }
  }
  template <typename Inside>
  void Clear(const Inside& inside) {
    for (int y = y0; y < y0 + h; ++y)
      for (int x = x0; x < x0 + w; ++x)
        if (inside(float(x) + 0.5f, float(y) + 0.5f)) At(x, y) = {};
  }
};

// Distance to a box with round corners, negative inside.
float RoundBox(float x, float y, float cx, float cy, float hw, float hh, float r) {
  const float dx = std::fabs(x - cx) - hw + r, dy = std::fabs(y - cy) - hh + r;
  return std::hypot(std::max(dx, 0.0f), std::max(dy, 0.0f)) + std::min(std::max(dx, dy), 0.0f) - r;
}
float ToLine(float x, float y, Point a, Point b) {
  const float dx = b.x - a.x, dy = b.y - a.y, l = dx * dx + dy * dy;
  const float t = l > 0 ? std::clamp(((x - a.x) * dx + (y - a.y) * dy) / l, 0.0f, 1.0f) : 0.0f;
  return std::hypot(x - a.x - dx * t, y - a.y - dy * t);
}

const Pixel kDark{30, 31, 35, 255}, kLight{232, 232, 232, 255}, kShade{0, 0, 0, 200};

// Letters as strokes on a grid of 5 x 7 points, two digits a point.
const char* Strokes(char c) {
  switch (c) {
    case 'A': return "060220424 6;0444";
    case 'B': return "000636454433 03;33424130 00";
    case 'C': return "4130100105163645";
    case 'D': return "00063645413000";
    case 'E': return "40000646;0333";
    case 'F': return "400006;0333";
    case 'G': return "41301001051636454323";
    case 'H': return "0006;4046;0343";
    case 'I': return "2026;1030;1636";
    case 'J': return "4045361605";
    case 'K': return "0006;4003;1346";
    case 'L': return "000646";
    case 'M': return "0600234046";
    case 'N': return "06004640";
    case 'O': case '0': return "103041453616050110";
    case 'P': return "06003041423303";
    case 'Q': return "103041453616050110;2446";
    case 'R': return "06003041423303;2346";
    case 'S': return "413010010213334445361605";
    case 'T': return "0040;2026";
    case 'U': return "000516364540";
    case 'V': return "002640";
    case 'W': return "0016233640";
    case 'X': return "0046;4006";
    case 'Y': return "002340;2326";
    case 'Z': return "00400646";
    case '1': return "112026;1636";
    case '2': return "01103041420646";
    case '3': return "011030414233444536 1605;2333";
    case '4': return "36300444";
    case '5': return "400003334445360 6";
    case '6': return "3010010516364544330 3";
    case '7': return "004016";
    case '8': return "13020110304142331304051636454433";
    case '9': return "431302011030414536 16";
    case '/': return "4006";
    case '-': return "0343";
    case '=': return "0242;0444";
    case '[': return "30101636";
    case ']': return "10303616";
    case ';': return "2222;2415";
    case ',': return "2516";
    case '.': return "2626";
    case '\'': return "2022";
    case '^': return "032043;2026";
    case 'v': return "032643;2026";
    case '<': return "200326;0343";
    case '>': return "204326;0343";
    default: return "";
  }
}

float TextWidth(const std::string& text) { return text.empty() ? 0 : float(text.size()) * 5.6f - 1.6f; }  // in grid units, 6 high

void Text(Canvas* c, const std::string& text, float cx, float cy, float unit, float thick, Pixel color) {
  float left = cx - TextWidth(text) * unit / 2;
  const float top = cy - 3 * unit;
  std::vector<std::pair<Point, Point>> lines;
  for (const char ch : text) {
    Point last{};
    bool open = false;
    char x = 0;
    for (const char* s = Strokes(ch); *s; ++s) {
      if (*s == ' ') continue;
      if (*s == ';') { open = false; continue; }
      if (!x) { x = *s; continue; }
      const Point p{left + float(x - '0') * unit, top + float(*s - '0') * unit};
      x = 0;
      if (open) lines.push_back({last, p});
      last = p;
      open = true;
    }
    left += 5.6f * unit;
  }
  c->Fill(color, [&](float px, float py) {
    for (const auto& l : lines)
      if (ToLine(px, py, l.first, l.second) < thick / 2) return true;
    return false;
  });
}

// A key: a dark cap with a light rim, wider for longer names.
void Key(Canvas* c, const std::string& name, float cx, float cy, float r, float widest) {
  const float half = r - 0.5f;
  float unit = half * 2 * 0.52f / 6;
  const float room = widest - 8;
  if (TextWidth(name) * unit > room) unit = room / TextWidth(name);
  const float hw = std::clamp((TextWidth(name) * unit + 7) / 2, half, widest / 2);
  const float hh = name.size() > 2 ? half * 0.78f : half, corner = r * 0.28f;
  c->Fill(kShade, [&](float x, float y) { return RoundBox(x, y, cx, cy, hw + 1, hh + 1, corner + 1) < 0; });
  c->Fill(kLight, [&](float x, float y) { return RoundBox(x, y, cx, cy, hw, hh, corner) < 0; });
  c->Fill(kDark, [&](float x, float y) { return RoundBox(x, y, cx, cy, hw - 1.5f, hh - 1.5f, corner - 1) < 0; });
  Text(c, name, cx, cy, unit, std::max(unit * 1.15f, 1.15f), {255, 255, 255, 255});
}

// A mouse with the button in question lit: 0 left, 1 right, 2 wheel.
void Mouse(Canvas* c, int button, float cx, float cy, float r) {
  const float hw = r * 0.72f, hh = r, corner = hw * 0.9f, split = cy - hh * 0.12f;
  c->Fill(kShade, [&](float x, float y) { return RoundBox(x, y, cx, cy, hw + 1, hh + 1, corner + 1) < 0; });
  c->Fill(kLight, [&](float x, float y) { return RoundBox(x, y, cx, cy, hw, hh, corner) < 0; });
  c->Fill(kDark, [&](float x, float y) { return RoundBox(x, y, cx, cy, hw - 1.4f, hh - 1.4f, corner - 1.4f) < 0; });
  c->Fill(kLight, [&](float x, float y) {
    if (RoundBox(x, y, cx, cy, hw, hh, corner) >= 0) return false;
    if (std::fabs(y - split) < 0.6f || (y < split && std::fabs(x - cx) < 0.6f)) return true;
    return y < split && (button == 0 ? x < cx : button == 1 ? x > cx : false);
  });
  if (button == 2) c->Fill(kLight, [&](float x, float y) { return RoundBox(x, y, cx, cy - hh * 0.5f, hw * 0.3f, hh * 0.32f, hw * 0.28f) < 0; });
}

void PlayStation(Canvas* c, ButtonId button, float cx, float cy, float r) {
  static const char* const kNames[] = {nullptr, nullptr, nullptr, nullptr, "L1", "R1", "L2", "R2", "R3"};
  if (button >= kButtonLB && button != kButtonRS) return Key(c, kNames[button], cx, cy, r, r * 2 + 4);
  const auto disc = [&](float radius, Pixel color) { c->Fill(color, [&](float x, float y) { return std::hypot(x - cx, y - cy) < radius; }); };
  disc(r + 1, kShade);
  disc(r, {150, 152, 158, 255});
  disc(r - 1.2f, kDark);
  const float s = r * 0.46f, thick = std::max(r * 0.17f, 1.6f);
  if (button == kButtonRS) return Text(c, kNames[button], cx, cy, r * 0.95f / 6, std::max(r * 0.15f, 1.3f), {255, 255, 255, 255});
  const auto lines = [&](std::initializer_list<Point> p, bool closed, Pixel color) {
    const std::vector<Point> v(p);
    c->Fill(color, [&](float x, float y) {
      for (size_t i = 0; i + (closed ? 0 : 1) < v.size(); i += closed ? 1 : 2)
        if (ToLine(x, y, {cx + v[i].x * s, cy + v[i].y * s}, {cx + v[(i + 1) % v.size()].x * s, cy + v[(i + 1) % v.size()].y * s}) < thick / 2) return true;
      return false;
    });
  };
  if (button == kButtonA) lines({{-1, -1}, {1, 1}, {1, -1}, {-1, 1}}, false, {124, 178, 232, 255});
  if (button == kButtonB) c->Fill({255, 102, 102, 255}, [&](float x, float y) { return std::fabs(std::hypot(x - cx, y - cy) - s * 1.12f) < thick / 2; });
  if (button == kButtonX) lines({{-1, -1}, {1, -1}, {1, 1}, {-1, 1}}, true, {255, 105, 200, 255});
  if (button == kButtonY) lines({{0, -1.25f}, {1.15f, 0.75f}, {-1.15f, 0.75f}}, true, {64, 226, 160, 255});
}

}  // namespace

void DrawButtons(size_t index, ButtonStyle style, const std::string keys[kButtonCount], std::vector<uint8_t>* data) {
  if (style == ButtonStyle::kXbox || index >= kIconTextureCount || data->size() != kIconTextures[index].bytes) return;
  const int size = kIconTextures[index].size;
  for (const Place& p : kPlaces) {
    if (size_t(p.texture) != index || (style == ButtonStyle::kPlayStation && p.button >= kButtonUp)) continue;
    const std::string& key = keys[p.button];
    if (style == ButtonStyle::kKeyboard && key.empty()) continue;
    const bool rings = p.rings[0].x > 0, box = p.box[2] > 0;
    float left = p.x - p.r - 3, top = p.y - p.r - 3, right = p.x + p.r + 3, bottom = p.y + p.r + 3;
    if (box) left = p.box[0], top = p.box[1], right = p.box[2], bottom = p.box[3];
    if (rings)
      for (const Point& q : p.rings) left = std::min(left, q.x - 7), top = std::min(top, q.y - 7), right = std::max(right, q.x + 7), bottom = std::max(bottom, q.y + 7);
    Canvas c;
    c.x0 = std::max(0, int(left)) & ~3;
    c.y0 = std::max(0, int(top)) & ~3;
    c.w = (std::min(size, int(std::ceil(right))) - c.x0 + 3) & ~3;
    c.h = (std::min(size, int(std::ceil(bottom))) - c.y0 + 3) & ~3;
    c.pixels.resize(size_t(c.w) * size_t(c.h));
    Pixel block[16];
    for (int y = 0; y < c.h; y += 4)
      for (int x = 0; x < c.w; x += 4) {
        ReadBlock(&(*data)[BlockAt((c.x0 + x) / 4, (c.y0 + y) / 4, size)], block);
        for (int i = 0; i < 16; ++i) c.At(c.x0 + x + i % 4, c.y0 + y + i / 4) = block[i];
      }
    const std::vector<Pixel> before = c.pixels;
    if (box) c.Clear([&](float x, float y) { return x > p.box[0] && x < p.box[2] && y > p.box[1] && y < p.box[3]; });
    else c.Clear([&](float x, float y) { return std::hypot(x - p.x, y - p.y) < p.r + 2.5f; });
    if (style == ButtonStyle::kPlayStation) {
      PlayStation(&c, p.button, p.x, p.y, p.r);
    } else {
      // The rings say where a button sits on a pad. A key needs their room.
      if (rings) c.Clear([&](float x, float y) {
        for (const Point& q : p.rings)
          if (std::hypot(x - q.x, y - q.y) < 6.8f) return true;
        return false;
      });
      const float widest = rings ? std::max(p.r * 2 + 4, std::min(right - left - 8, 29.0f)) : box ? p.box[2] - p.box[0] - 3 : p.r * 2 + 6;
      if (key == "LMB" || key == "RMB" || key == "MMB" || key == "WHEEL") Mouse(&c, key == "LMB" ? 0 : key == "RMB" ? 1 : 2, p.x, p.y, p.r);
      else Key(&c, key, p.x, p.y, p.r, widest);
    }
    for (int y = 0; y < c.h; y += 4)
      for (int x = 0; x < c.w; x += 4) {
        bool changed = false;
        for (int i = 0; i < 16; ++i) {
          const size_t at = size_t(y + i / 4) * size_t(c.w) + size_t(x + i % 4);
          block[i] = c.pixels[at];
          changed |= std::memcmp(&block[i], &before[at], sizeof(Pixel)) != 0;
        }
        if (changed) WriteBlock(block, &(*data)[BlockAt((c.x0 + x) / 4, (c.y0 + y) / 4, size)]);
      }
  }
}

}  // namespace rex::glue
