// Band predictions: the Propagation Forge MUF model (hamradiofornontechies.com),
// ported for the display. Plain C++ with no Arduino code, so it can be tested on a PC.
//
// It is a MODEL driven by solar flux, K index and the sun's position, not measured
// ionosphere data, and the display labels it "predicted".
#pragma once
#include <math.h>
#include <time.h>
#include "astro.h"

namespace prop {

static const double RE = 6371.0;          // earth radius, km
static const double LAYER = 300.0;        // F2 reflection height, km
static const double M3000 = 3.0;          // MUF(3000)/foF2 convention

struct Sun { double lat, lon; };

inline Sun sunAt(time_t t) {
  double jd = astro::julian(t);
  Sun s;
  astro::subPoint(astro::sunPos(jd), jd, s.lat, s.lon);
  return s;
}

inline double cosZenith(double lat, double lon, const Sun& s) {
  const double D = astro::D2R;
  return sin(lat * D) * sin(s.lat * D) + cos(lat * D) * cos(s.lat * D) * cos((lon - s.lon) * D);
}

inline double sqr(double x) { return x * x; }

// critical frequency of the F2 layer over one point, MHz
inline double foF2(double lat, double lon, const Sun& s, double sfi, double kp) {
  double cz = cosZenith(lat, lon, s);
  double noon = 3.5 + 0.045 * sfi;
  double f = noon * pow(cz > 0 ? cz : 0, 0.25);
  if (f < 0.45 * noon) f = 0.45 * noon;                       // night floor
  double alat = fabs(lat);
  f *= 1 + 0.18 * exp(-sqr((alat - 15) / 12));                  // equatorial anomaly
  double hi = alat > 45 ? (alat - 45) / 45 : 0;
  f *= 1 - hi * (0.15 + 0.06 * (kp > 2 ? kp - 2 : 0));         // high-latitude depression
  // seasonal anomaly: mid-latitude daytime F2 is denser in local winter, nights hold up in summer
  double winter = -sin(s.lat * astro::D2R) / sin(23.44 * astro::D2R) * (lat < 0 ? -1 : 1);
  double midLat = exp(-sqr((alat - 45) / 25));
  double day = (cz + 0.1) / 0.2;                                // 0 at night, 1 in daylight
  if (day < 0) day = 0;
  if (day > 1) day = 1;
  f *= 1 + midLat * winter * (0.22 * day - 0.15 * (1 - day));
  return f;
}

inline double mufAt(double lat, double lon, const Sun& s, double sfi, double kp) {
  return foF2(lat, lon, s, sfi, kp) * M3000;
}

// obliquity factor for one hop of this length (thin layer, curved earth)
inline double mFactor(double hopKm) {
  double th = (hopKm / 2) / RE;
  double R2 = RE + LAYER;
  double ps = sqrt(RE * RE + R2 * R2 - 2 * RE * R2 * cos(th));
  double si = RE * sin(th) / ps;
  if (si > 0.999) si = 0.999;
  return 1 / sqrt(1 - si * si);
}

inline double gcDistKm(double la1, double lo1, double la2, double lo2) {
  const double D = astro::D2R;
  double a = sqr(sin((la2 - la1) * D / 2)) + cos(la1 * D) * cos(la2 * D) * sqr(sin((lo2 - lo1) * D / 2));
  return 2 * RE * asin(sqrt(a));
}

// point a fraction f of the way along the great circle
inline void gcPoint(double la1, double lo1, double la2, double lo2, double f, double& la, double& lo) {
  const double D = astro::D2R;
  double p1 = la1 * D, l1 = lo1 * D, p2 = la2 * D, l2 = lo2 * D;
  double d = gcDistKm(la1, lo1, la2, lo2) / RE;
  if (d < 1e-9) { la = la1; lo = lo1; return; }
  double A = sin((1 - f) * d) / sin(d), B = sin(f * d) / sin(d);
  double x = A * cos(p1) * cos(l1) + B * cos(p2) * cos(l2);
  double y = A * cos(p1) * sin(l1) + B * cos(p2) * sin(l2);
  double z = A * sin(p1) + B * sin(p2);
  la = atan2(z, sqrt(x * x + y * y)) / D;
  lo = atan2(y, x) / D;
}

struct PathResult { double muf; bool dayAtControl; double km; double sunHigh; };

// MUF for a whole path: the ionosphere at the middle of a hop decides it.
// Up to 4000 km one control point at the midpoint; longer paths use points 2000 km in
// from each end and take the worse one (control-point method).
inline PathResult pathMuf(double la1, double lo1, double la2, double lo2, const Sun& s, double sfi, double kp) {
  double d = gcDistKm(la1, lo1, la2, lo2);
  PathResult r;
  double hop;
  if (d <= 4000) {
    double la, lo;
    gcPoint(la1, lo1, la2, lo2, 0.5, la, lo);
    r.muf = mufAt(la, lo, s, sfi, kp);
    r.dayAtControl = cosZenith(la, lo, s) > 0.1;
    r.sunHigh = cosZenith(la, lo, s);
    hop = d;
  } else {
    double a1, b1, a2, b2;
    gcPoint(la1, lo1, la2, lo2, 2000 / d, a1, b1);
    gcPoint(la1, lo1, la2, lo2, 1 - 2000 / d, a2, b2);
    double m1 = mufAt(a1, b1, s, sfi, kp), m2 = mufAt(a2, b2, s, sfi, kp);
    r.muf = m1 < m2 ? m1 : m2;
    double c1 = cosZenith(a1, b1, s), c2 = cosZenith(a2, b2, s);
    r.dayAtControl = c1 > 0.1 || c2 > 0.1;
    r.sunHigh = c1 > c2 ? c1 : c2;
    int hops = (int)ceil(d / 4000);
    hop = d / hops;
  }
  r.km = d;
  r.muf = r.muf / M3000 * mFactor(hop);
  return r;
}

// 2 = open, 1 = marginal (between the usable frequency and the MUF), 0 = closed.
// Daytime absorption in the D layer:
//  - bands under 5 MHz lose one step while the sun is up along the path (as in Propagation Forge);
//  - on long DX paths (over 2500 km) with the sun well up along the path, 40 and 30 m lose one
//    step too, since the many daylit passes through the D layer soak them up. (Display only;
//    keeps it from promising 40 m to Asia at noon.)
inline int rate(double bandMHz, const PathResult& p) {
  double fot = 0.85 * p.muf;
  int r = bandMHz <= fot ? 2 : (bandMHz <= p.muf ? 1 : 0);
  if (bandMHz < 5 && p.dayAtControl && r > 0) r--;
  if (bandMHz < 11 && p.km > 2500 && p.sunHigh > 0.3 && r > 0) r--;
  return r;
}

}  // namespace prop
