#include "crucible/util.hpp"

namespace crucible {

namespace dm = dmath;

void box_corners(const Box& b, double xs[4], double ys[4]) {
  double sh, ch;
  dm::sincos(b.heading, sh, ch);
  const double hl = b.length * 0.5, hw = b.width * 0.5;
  const double lx[4] = {hl, -hl, -hl, hl};
  const double ly[4] = {hw, hw, -hw, -hw};
  for (int i = 0; i < 4; ++i) {
    xs[i] = b.cx + lx[i] * ch - ly[i] * sh;
    ys[i] = b.cy + lx[i] * sh + ly[i] * ch;
  }
}

bool boxes_overlap(const Box& a, const Box& b) {
  // Cheap bounding-circle rejection first.
  const double dx = b.cx - a.cx, dy = b.cy - a.cy;
  const double ra = 0.5 * (a.length + a.width), rb = 0.5 * (b.length + b.width);
  if (dx * dx + dy * dy > (ra + rb) * (ra + rb)) return false;

  double as, ac, bs, bc;
  dm::sincos(a.heading, as, ac);
  dm::sincos(b.heading, bs, bc);
  const double axes[4][2] = {{ac, as}, {-as, ac}, {bc, bs}, {-bs, bc}};
  const double ahl = a.length * 0.5, ahw = a.width * 0.5;
  const double bhl = b.length * 0.5, bhw = b.width * 0.5;
  for (const auto& ax : axes) {
    const double dist = dm::abs(dx * ax[0] + dy * ax[1]);
    const double pa = ahl * dm::abs(ac * ax[0] + as * ax[1]) + ahw * dm::abs(-as * ax[0] + ac * ax[1]);
    const double pb = bhl * dm::abs(bc * ax[0] + bs * ax[1]) + bhw * dm::abs(-bs * ax[0] + bc * ax[1]);
    if (dist > pa + pb) return false;
  }
  return true;
}

}  // namespace crucible
