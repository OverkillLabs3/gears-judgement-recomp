// Frame warp: the camera of a finished picture, moved on by the input that arrived after the game drew it.
//
// Mouse: the game's look code says how far every frame turns, in its own units, and the finished pictures show how
// far the camera really turned. The two are matched up continuously, which gives the size of a unit (it changes with
// the zoom) and which of the turns a picture already contains. The rest of the turns and the mouse counts the game
// has not read yet are what the picture is behind by.
//
// Stick: the pictures show how fast the camera turns. It went on turning like that since the picture's input was
// read, faster or slower as the stick has moved since.
//
// The camera hangs behind the player's shoulder and swings around them. How it hangs is learned from the same
// pictures: a turn that moves the camera shows its distance to the pivot.

#include "gowj_aim.h"

#include "gowj_latency.h"
#include "gowj_platform.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstring>
#include <mutex>
#include <string>

#include <rex/cvar.h>
#include <rex/logging.h>

#ifdef _WIN32

extern "C" double GowjPendingLook(int axis);

namespace {

constexpr int kLags = 5;  // a picture contains the turn of frame number + lag - 2
constexpr double kPi = 3.14159265358979;

struct Fit {
  double uu[kLags]{}, uy[kLags]{}, yy = 0;
  int lag = 2;
  double gain = 0;
};

std::mutex g_mu;
double g_units[2][64]{};
double g_stick[2][64]{}, g_stick_now[2]{};
uint64_t g_units_frame[64]{};
uint64_t g_newest = 0;  // newest frame with a turn
double g_angle[2][64]{};
uint64_t g_angle_frame[64]{};
Fit g_fit[2];
double g_view[2][64]{};        // where the game pointed the camera of a frame
uint64_t g_view_frame[64]{};
int64_t g_view_offset = 0;     // the real number of a finished frame, less the counted one
double g_basis[9]{}, g_position[3]{};
uint64_t g_last = 0;
double g_normal[9]{}, g_right[3]{}, g_hang[3]{};  // least squares for the camera's place in its own axes

double Wrap(double a) { return a > kPi ? a - 2 * kPi : a < -kPi ? a + 2 * kPi : a; }

// Finished frames are only counted, and the count is off by a frame now and then. The camera of the picture tells which of
// the game's frames it really is; while the camera stands still, any answer will do.
uint64_t FrameOfView(const double angle[2], uint64_t counted) {
  const uint64_t started = rex::glue::LatencyFrame();
  int64_t best = INT64_MAX;
  int same = 0;
  for (uint64_t f = started > 14 ? started - 14 : 1; f <= started; ++f) {
    if (g_view_frame[f % 64] != f) continue;
    if (std::fabs(Wrap(g_view[0][f % 64] - angle[0])) > 2.5e-4 || std::fabs(g_view[1][f % 64] - angle[1]) > 2.5e-4) continue;
    ++same;
    const int64_t offset = int64_t(f) - int64_t(counted);
    if (best == INT64_MAX || std::abs(offset - g_view_offset) < std::abs(best - g_view_offset)) best = offset;
  }
  if (best != INT64_MAX) {
    g_view_offset = best;
    if (same == 1) rex::glue::LatencyTrueFrame(counted, uint64_t(int64_t(counted) + best));  // a camera at rest proves nothing
  }
  return uint64_t(std::max<int64_t>(1, int64_t(counted) + g_view_offset));
}

// Rows: right, up, forward.
void Basis(const float* vp, double b[9]) {
  for (int row = 0; row < 3; ++row) {
    const int column = row == 0 ? 0 : row == 1 ? 1 : 3;
    double v[3] = {vp[column], vp[4 + column], vp[8 + column]};
    const double n = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
    for (int i = 0; i < 3; ++i) b[row * 3 + i] = n > 0 ? v[i] / n : 0;
  }
}

double Units(int axis, uint64_t frame) { return g_units_frame[frame % 64] == frame ? g_units[axis][frame % 64] : 0.0; }

bool Solve(const double m[9], const double r[3], double out[3]) {
  double a[9];
  std::memcpy(a, m, sizeof a);
  const double weight = (a[0] + a[4] + a[8]) * 1e-3 + 1e-9;
  a[0] += weight; a[4] += weight; a[8] += weight;
  const double det = a[0] * (a[4] * a[8] - a[5] * a[7]) - a[1] * (a[3] * a[8] - a[5] * a[6]) + a[2] * (a[3] * a[7] - a[4] * a[6]);
  if (std::fabs(det) < 1e-18) return false;
  for (int i = 0; i < 3; ++i) {
    double c[9];
    std::memcpy(c, a, sizeof c);
    for (int k = 0; k < 3; ++k) c[k * 3 + i] = r[k];
    out[i] = (c[0] * (c[4] * c[8] - c[5] * c[7]) - c[1] * (c[3] * c[8] - c[5] * c[6]) + c[2] * (c[3] * c[7] - c[4] * c[6])) / det;
  }
  return true;
}

// The turn in radians that a picture of frame `frame`, drawn with this camera, does not contain yet.
bool Behind(uint64_t frame, const double angle[2], double out[2], double most = 0.2) {
  bool any = false;
  const double age = rex::glue::LatencySinceInput(frame);
  for (int a = 0; a < 2; ++a) {
    const Fit& f = g_fit[a];
    out[a] = 0;
    double units = GowjPendingLook(a);
    for (uint64_t k = frame + uint64_t(f.lag) - 1; k <= g_newest; ++k) units += Units(a, k);
    out[a] = units * f.gain;
    // The speed over the last frames in which the stick stood where it does now.
    const double held = g_stick[a][frame % 64], now = g_stick_now[a];
    if (std::fabs(held) > 0.2 && Units(a, frame + uint64_t(f.lag) - 2) == 0 && age < 0.25) {
      uint64_t first = frame;
      for (uint64_t f = frame - 1; f > frame - 12 && f > 0; --f) {
        if (g_angle_frame[f % 64] != f) continue;  // not every number becomes a picture
        if (std::fabs(g_stick[a][f % 64] - held) >= 0.1) break;
        first = f;
      }
      const double time = rex::glue::LatencySinceInput(first) - age;
      if (frame - first >= 3 && time > 0.005) {
        const double speed = Wrap(angle[a] - g_angle[a][first % 64]) / time;
        if (std::fabs(speed) < 8) out[a] += speed * std::min(age, time) * std::clamp(now / held, 0.0, 1.0);
      }
    }
#ifdef GOWJ_DEV_TOOLS
    if (a == 0 && std::fabs(now) > 0.2 && std::fabs(out[a]) < 1e-4) {
      static int said = 0;
      if (said++ % 40 == 0) {
        std::string l;
        for (uint64_t k = frame - 6; k <= frame + 1; ++k) l += std::to_string(g_angle_frame[k % 64] == k) + "/" + std::to_string(int(g_stick[a][k % 64] * 100)) + "/" + std::to_string(g_view_frame[k % 64] == k) + " ";
        REXLOG_WARN("NOPREDICT frame {} started {} offset {} held {:.2f} units {} age {:.3f}: seen/stick/view {}", frame, rex::glue::LatencyFrame(), g_view_offset, held, Units(a, frame + uint64_t(f.lag) - 2), age, l);
      }
    }
#endif
    out[a] = std::clamp(out[a], a ? -0.6 * most : -most, a ? 0.6 * most : most);
    any |= std::fabs(out[a]) > 1e-4;
  }
  return any;
}

// Positions relative to the old camera to positions relative to the new one, turned so that the old
// ViewProjection matrix fits them. Row vectors.
void Turn(const float* vp, const double turn[2], const double hang[3], float* target) {
  double b[9];
  Basis(vp, b);
  // World to camera of the new view: undo the yaw about the vertical, then the pitch about the right axis.
  const double cy = std::cos(turn[0]), sy = std::sin(turn[0]), cp = std::cos(turn[1]), sp = std::sin(turn[1]);
  const double* r = b;
  auto pitch = [&](const double v[3], double s, double o[3]) {  // Rodrigues about the right axis
    const double d = (r[0] * v[0] + r[1] * v[1] + r[2] * v[2]) * (1 - cp);
    const double c[3] = {r[1] * v[2] - r[2] * v[1], r[2] * v[0] - r[0] * v[2], r[0] * v[1] - r[1] * v[0]};
    for (int i = 0; i < 3; ++i) o[i] = v[i] * cp + c[i] * s + r[i] * d;
  };
  // Which way is up? Looking up has to raise the forward vector.
  double raised[3];
  pitch(b + 6, sp, raised);
  const double up = (raised[2] - b[8]) * turn[1] >= 0 ? sp : -sp;
  // Where the camera moves to: its place seen from the pivot swings along.
  double place[3], swung[3], moved[3];
  for (int i = 0; i < 3; ++i) place[i] = b[i] * hang[0] + b[3 + i] * hang[1] + b[6 + i] * hang[2];
  pitch(place, up, swung);
  moved[0] = cy * swung[0] - sy * swung[1] - place[0];
  moved[1] = sy * swung[0] + cy * swung[1] - place[1];
  moved[2] = swung[2] - place[2];
  for (int row = 0; row < 4; ++row) {
    double p[3] = {row == 0 ? 1.0 : 0.0, row == 1 ? 1.0 : 0.0, row == 2 ? 1.0 : 0.0};
    if (row == 3) for (int i = 0; i < 3; ++i) p[i] = -moved[i];
    const double q[3] = {cy * p[0] + sy * p[1], -sy * p[0] + cy * p[1], p[2]};
    double s[3];
    pitch(q, -up, s);
    for (int c = 0; c < 3; ++c) target[row * 4 + c] = float(s[c]);
    target[row * 4 + 3] = row == 3 ? 1.0f : 0.0f;
  }
}

}  // namespace

#ifdef GOWJ_DEV_TOOLS
static double g_now_guess[64];
static double NowSeconds() {
  LARGE_INTEGER f, t;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t);
  return double(t.QuadPart) / double(f.QuadPart);
}
#endif

namespace rex::glue {

void AimMouse(int axis, uint64_t frame, double units) {
  std::lock_guard lock(g_mu);
  if (g_units_frame[frame % 64] != frame) {
    g_units_frame[frame % 64] = frame;
    g_units[0][frame % 64] = g_units[1][frame % 64] = 0;
  }
  g_units[axis][frame % 64] += units;
  g_newest = frame;
}

void AimStick(uint64_t frame, double x, double y) {
  std::lock_guard lock(g_mu);
  g_stick[0][frame % 64] = g_stick_now[0] = x;
  g_stick[1][frame % 64] = g_stick_now[1] = y;
}

bool AimStickHeld() {
  std::lock_guard lock(g_mu);
  return std::fabs(g_stick_now[0]) > 0.15 || std::fabs(g_stick_now[1]) > 0.15;
}

void AimView(int pitch, int yaw) {
  const uint64_t frame = LatencyFrame();
  std::lock_guard lock(g_mu);
  constexpr double kUnit = kPi / 32768;
  g_view[0][frame % 64] = Wrap(double(yaw & 0xFFFF) * kUnit);
  g_view[1][frame % 64] = double(int16_t(pitch)) * kUnit;
  g_view_frame[frame % 64] = frame;
}

void AimCamera(uint64_t frame, const float* camera) {
  std::lock_guard lock(g_mu);
  double b[9];
  Basis(camera, b);
  const double position[3] = {-camera[16], -camera[17], -camera[18]};
  const double angle[2] = {std::atan2(b[7], b[6]), std::asin(std::clamp(b[8], -1.0, 1.0))};
  frame = FrameOfView(angle, frame);
  const uint64_t f = frame % 64;
#ifdef GOWJ_DEV_TOOLS
  // Test: how evenly the camera turns from one of the game's frames to the next while the stick or mouse turns it.
  {
    static double last = 0, sum = 0, square = 0;
    static int n = 0;
    static std::string first;
    const double step = Wrap(angle[0] - last) * 180 / kPi;
    last = angle[0];
    if (std::fabs(step) > 0.01 && std::fabs(step) < 20) {
      sum += step;
      square += step * step;
      if (n < 24) first += std::to_string(int(std::lround(step * 1000))) + " ";
      if (++n == 120) {
        const double mean = sum / n;
        REXLOG_WARN("EVEN turn: {:.3f} degrees a frame, spread {:.0f}%: {}", mean, 100 * std::sqrt(std::max(0.0, square / n - mean * mean)) / std::fabs(mean), first);
        sum = square = 0;
        n = 0;
        first.clear();
      }
    }
  }
#endif
  g_angle_frame[f] = frame;
  for (int a = 0; a < 2; ++a) g_angle[a][f] = angle[a];
  // The turns of the two frames after this one may not be known yet, so what is fitted is a little older.
  const uint64_t old = frame - 3;
  if (frame > 8 && g_angle_frame[old % 64] == old && g_angle_frame[(old - 1) % 64] == old - 1) {
    for (int a = 0; a < 2; ++a) {
      Fit& fit = g_fit[a];
      const double y = Wrap(g_angle[a][old % 64] - g_angle[a][(old - 1) % 64]);
      if (std::fabs(y) > 0.25) continue;  // a cut
      double most = 0;
      for (int l = 0; l < kLags; ++l) most = std::max(most, std::fabs(Units(a, old + uint64_t(l) - 2)));
      if (std::fabs(y) < 2e-5 && most < 1e-7) continue;
      constexpr double kKeep = 0.98;
      fit.yy = fit.yy * kKeep + y * y;
      int best = fit.lag;
      double best_match = -1, current = 0;
      for (int l = 0; l < kLags; ++l) {
        const double u = Units(a, old + uint64_t(l) - 2);
        fit.uu[l] = fit.uu[l] * kKeep + u * u;
        fit.uy[l] = fit.uy[l] * kKeep + u * y;
        const double match = fit.uu[l] > 0 && fit.yy > 0 ? fit.uy[l] * fit.uy[l] / (fit.uu[l] * fit.yy) : 0;
        if (match > best_match) best_match = match, best = l;
        if (l == fit.lag) current = match;
      }
      // A steady turn fits every lag about as well: only a clearly better one is taken.
      if (best_match > current + 0.03) fit.lag = best;
      else best = fit.lag, best_match = current;
      fit.gain = best_match > 0.85 ? fit.uy[best] / fit.uu[best] : 0;
    }
  }
  if (g_last == frame - 1) {
    // position - last position = (axes - last axes) * hang
    double d[9], turned = 0;
    for (int row = 0; row < 3; ++row)
      for (int i = 0; i < 3; ++i) {
        d[i * 3 + row] = b[row * 3 + i] - g_basis[row * 3 + i];
        turned += std::fabs(d[i * 3 + row]);
      }
    const double m[3] = {position[0] - g_position[0], position[1] - g_position[1], position[2] - g_position[2]};
    if (turned > 2e-3 && turned < 0.5 && std::fabs(m[0]) + std::fabs(m[1]) + std::fabs(m[2]) < 100) {
      for (int i = 0; i < 3; ++i) {
        for (int k = 0; k < 3; ++k) {
          double s = 0;
          for (int j = 0; j < 3; ++j) s += d[j * 3 + i] * d[j * 3 + k];
          g_normal[i * 3 + k] = g_normal[i * 3 + k] * 0.99 + s;
        }
        double s = 0;
        for (int j = 0; j < 3; ++j) s += d[j * 3 + i] * m[j];
        g_right[i] = g_right[i] * 0.99 + s;
      }
      double hang[3];
      if (Solve(g_normal, g_right, hang) && std::fabs(hang[0]) < 400 && std::fabs(hang[1]) < 400 && std::fabs(hang[2]) < 600)
        std::memcpy(g_hang, hang, sizeof g_hang);
    }
  }
#ifdef GOWJ_DEV_TOOLS
  // Test: where the warp would have turned an older picture to, against the picture whose input was read at that
  // moment.
  {
    static struct Guess { uint64_t frame; double angle[2], place[3]; } guess[64];
    static double off = 0, stay = 0, place_off = 0;
    static int n = 0;
    double turn[2] = {0, 0};
    Behind(frame, angle, turn);
    Guess& g = guess[frame % 64];
    g.frame = frame;
    float move[16], t[16];
    Turn(camera, turn, g_hang, move);
    for (int row = 0; row < 4; ++row)
      for (int c = 0; c < 4; ++c) {
        t[row * 4 + c] = 0;
        for (int k = 0; k < 4; ++k) t[row * 4 + c] += move[row * 4 + k] * camera[k * 4 + c];
      }
    double tb[9];
    Basis(t, tb);
    for (int a = 0; a < 2; ++a) g.angle[a] = angle[a] + turn[a];
    for (int i = 0; i < 3; ++i) {
      g.place[i] = position[i];
      for (int k = 0; k < 3; ++k) g.place[i] += (tb[k * 3 + i] - b[k * 3 + i]) * g_hang[k];
    }
    g_now_guess[frame % 64] = NowSeconds();
    // Which older picture was finished when this one's input was read?
    const double read = NowSeconds() - LatencySinceInput(frame);
    for (uint64_t k = frame - 1; k > frame - 12 && k > 64; --k) {
      const Guess& o = guess[k % 64];
      if (o.frame != k || g_now_guess[k % 64] > read) continue;
      const double e = std::hypot(Wrap(o.angle[0] - angle[0]), o.angle[1] - angle[1]);
      const double s0 = std::hypot(Wrap(g_angle[0][k % 64] - angle[0]), g_angle[1][k % 64] - angle[1]);
      if (s0 < 2e-3) break;
      off += e; stay += s0;
      double p = 0;
      for (int i = 0; i < 3; ++i) p += (o.place[i] - position[i]) * (o.place[i] - position[i]);
      place_off += std::sqrt(p);
      if (++n % 200 == 0) {
        REXLOG_WARN("AIM {} pictures {} frames old: {:.3f} deg off with the warp, {:.3f} without; place {:.2f} off; unit {:.4f} {:.4f} lag {} {}; hang {:.1f} {:.1f} {:.1f}", n,
                    frame - k, off / 200 * 180 / kPi, stay / 200 * 180 / kPi, place_off / 200, g_fit[0].gain, g_fit[1].gain, g_fit[0].lag - 2, g_fit[1].lag - 2, g_hang[0], g_hang[1], g_hang[2]);
        off = stay = place_off = 0;
      }
      break;
    }
  }
#endif
  std::memcpy(g_basis, b, sizeof g_basis);
  std::memcpy(g_position, position, sizeof g_position);
  g_last = frame;
}

// `turn` is what a picture lacks to the newest aim, and it cannot grow without end: scenery beside the character bends by it.
// So small movements are followed at once and in full, and in a fast turn the pictures get the same lead all the time, which
// leaves their own even motion as it is.
static void Limit(const float* vp, double turn[2]) {
  // Never more than 20 pixels at 4K, zoomed in or not.
  const auto scale = [&](int i) { return std::sqrt(double(vp[i]) * vp[i] + double(vp[4 + i]) * vp[4 + i] + double(vp[8 + i]) * vp[8 + i]); };
  const double most = 0.0104 / std::max(scale(0) / std::max(scale(3), 1e-9), 0.2);
  const double size = std::hypot(turn[0], turn[1]) / most;
  if (size > 1e-6)
    for (int a = 0; a < 2; ++a) turn[a] *= std::tanh(size) / size;
  // A mouse moves in counts, and a slow one in few of them. Smoothed over 12 ms the lead does not shake, and the pictures are as
  // quick to follow as without (measured: 19 ms behind the mouse either way, 44 ms without the warp).
  static double lead[2] = {}, last = 0;
  LARGE_INTEGER f, t;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t);
  const double now = double(t.QuadPart) / double(f.QuadPart), part = now - last > 0.1 ? 1.0 : 1.0 - std::exp((last - now) / 0.012);
  last = now;
  for (int a = 0; a < 2; ++a) turn[a] = lead[a] += (turn[a] - lead[a]) * part;
}

// Called by the plugin right before the picture goes out, on the graphics thread: vp is the camera it was drawn
// with, target receives Turn's matrix to the camera of this moment. False: the picture is right as it is.
static bool Target(const float* vp, float* target) {
  const uint64_t frame = LatencyNextFinished();
  std::lock_guard lock(g_mu);
  if (!frame) return false;
  double b[9], turn[2];
  Basis(vp, b);
  const double angle[2] = {std::atan2(b[7], b[6]), std::asin(std::clamp(b[8], -1.0, 1.0))};
  Behind(FrameOfView(angle, frame), angle, turn, 1.0);
  Limit(vp, turn);
  if (std::fabs(turn[0]) + std::fabs(turn[1]) < 1e-4) return false;
  // NVIDIA's warp knows the depth of everything and turns the camera about its pivot. The built-in one turns it on the spot.
  static const double kNone[3] = {0, 0, 0};
  Turn(vp, turn, rex::cvar::GetFlagByName("gowj_frame_warp_test") == "nvidia" ? g_hang : kNone, target);
  return true;
}

uint64_t AimFrame(uint64_t counted, const float* vp) {
  std::lock_guard lock(g_mu);
  double b[9];
  Basis(vp, b);
  const double angle[2] = {std::atan2(b[7], b[6]), std::asin(std::clamp(b[8], -1.0, 1.0))};
  return FrameOfView(angle, counted);
}

constexpr double kOnTheSpot[3] = {0, 0, 0};

bool AimTurn(uint64_t frame, const float* vp, double before, double when, float* target) {
  std::lock_guard lock(g_mu);
  if (!frame) return false;
  double b[9], turn[2] = {0, 0}, back[2] = {0, 0};
  Basis(vp, b);
  const double angle[2] = {std::atan2(b[7], b[6]), std::asin(std::clamp(b[8], -1.0, 1.0))};
  Behind(frame, angle, turn, 1.0);
  if (before > 0)
    for (uint64_t f = frame - 1; f > 0 && f > frame - 4; --f) {
      if (g_angle_frame[f % 64] != f) continue;
      for (int a = 0; a < 2; ++a)
        if (const double step = Wrap(angle[a] - g_angle[a][f % 64]); std::fabs(step) < 0.25) back[a] = -step * before;
      break;
    }
#ifdef GOWJ_DEV_TOOLS
  const double aim = turn[0];
#endif
  for (int a = 0; a < 2; ++a) turn[a] -= back[a];
  Limit(vp, turn);
#ifdef GOWJ_DEV_TOOLS
  {
    static std::string line;
    static int seen = 0;
    char c[120];
    std::snprintf(c, sizeof c, "%.2f,%.5f,%.5f,%.5f,%.2f ", std::fmod(when, 1000.0) * 1000, angle[0] + aim, angle[0] + back[0], angle[0] + back[0] + turn[0], before);
    line += c;
    if (++seen % 40 == 0) REXLOG_WARN("AIMLOG {}", line);
    if (seen % 40 == 0) line.clear();
  }
#endif
  Turn(vp, turn, kOnTheSpot, target);
  return std::fabs(turn[0]) + std::fabs(turn[1]) > 1e-4;
}

void AimConnect() {
  using Connect = void (*)(bool (*)(const float*, float*));
  if (HMODULE m = GetModuleHandleA("rexgpu-xenos.dll"))
    if (const auto connect = reinterpret_cast<Connect>(GetProcAddress(m, "gowj_connect_aim"))) connect(&Target);
}

}  // namespace rex::glue

#else

namespace rex::glue {
void AimMouse(int, uint64_t, double) {}
void AimStick(uint64_t, double, double) {}
void AimView(int, int) {}
bool AimStickHeld() { return false; }
void AimCamera(uint64_t, const float*) {}
bool AimTurn(uint64_t, const float*, double, double, float*) { return false; }
uint64_t AimFrame(uint64_t counted, const float*) { return counted; }
void AimConnect() {}
}  // namespace rex::glue

#endif
