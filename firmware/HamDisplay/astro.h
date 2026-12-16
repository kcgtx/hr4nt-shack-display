// astro.h - low-precision sun and moon positions (Meeus / Astronomical Almanac)
// Accuracy: sun ~0.01 deg, moon ~0.3 deg geocentric (no topocentric parallax).
#pragma once
#include <math.h>
#include <stdint.h>
#include <time.h>

#ifndef ASTRO_YIELD
#define ASTRO_YIELD()
#endif

namespace astro {

static const double D2R = M_PI / 180.0;
static const double R2D = 180.0 / M_PI;

inline double norm360(double a) { a = fmod(a, 360.0); return a < 0 ? a + 360.0 : a; }
inline double norm180(double a) { a = norm360(a); return a > 180.0 ? a - 360.0 : a; }

inline double julian(time_t t) { return (double)t / 86400.0 + 2440587.5; }

// days since 1970-01-01 for a civil date (Howard Hinnant's algorithm)
inline int64_t daysFromCivil(int y, unsigned m, unsigned d) {
  y -= m <= 2;
  const int64_t era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yoe = (unsigned)(y - era * 400);
  const unsigned doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1;
  const unsigned doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
  return era * 146097 + (int64_t)doe - 719468;
}

inline time_t civilToEpoch(int y, int mo, int d, int hh, int mm, int ss) {
  return (time_t)(daysFromCivil(y, mo, d) * 86400 + hh * 3600 + mm * 60 + ss);
}

// 0 = Sunday
inline int weekday(int y, int m, int d) {
  int64_t days = daysFromCivil(y, m, d);
  return (int)(((days % 7) + 11) % 7);   // 1970-01-01 was a Thursday
}

inline double gmstDeg(double jd) {
  double n = jd - 2451545.0;
  return norm360(280.46061837 + 360.98564736629 * n);
}

struct Equ { double ra, dec, lambda, beta, dist; };   // degrees, km for moon

inline Equ sunPos(double jd) {
  double n = jd - 2451545.0;
  double L = norm360(280.460 + 0.9856474 * n);
  double g = norm360(357.528 + 0.9856003 * n) * D2R;
  double lam = L + 1.915 * sin(g) + 0.020 * sin(2 * g);
  double eps = (23.439 - 0.0000004 * n) * D2R;
  double l = lam * D2R;
  Equ e;
  e.ra = norm360(atan2(cos(eps) * sin(l), cos(l)) * R2D);
  e.dec = asin(sin(eps) * sin(l)) * R2D;
  e.lambda = norm360(lam);
  e.beta = 0;
  e.dist = 0;
  return e;
}

inline Equ moonPos(double jd) {
  double d = jd - 2451545.0;
  double L  = norm360(218.316 + 13.176396 * d);
  double M  = norm360(134.963 + 13.064993 * d) * D2R;   // moon mean anomaly
  double F  = norm360(93.272 + 13.229350 * d) * D2R;    // argument of latitude
  double D  = norm360(297.850 + 12.190749 * d) * D2R;   // mean elongation
  double Ms = norm360(357.529 + 0.985600 * d) * D2R;    // sun mean anomaly
  double lam = L
      + 6.289 * sin(M)
      - 1.274 * sin(M - 2 * D)
      + 0.658 * sin(2 * D)
      - 0.186 * sin(Ms)
      - 0.059 * sin(2 * M - 2 * D)
      - 0.057 * sin(M - 2 * D + Ms)
      + 0.053 * sin(M + 2 * D)
      + 0.046 * sin(2 * D - Ms)
      + 0.041 * sin(M - Ms)
      - 0.035 * sin(D)
      - 0.031 * sin(M + Ms)
      - 0.015 * sin(2 * F - 2 * D)
      + 0.011 * sin(M - 4 * D);
  double bet = 5.128 * sin(F)
      + 0.281 * sin(M + F)
      + 0.278 * sin(M - F)
      + 0.173 * sin(2 * D - F)
      + 0.055 * sin(2 * D - M + F)
      - 0.046 * sin(2 * D - M - F)
      + 0.033 * sin(2 * D + F)
      + 0.017 * sin(2 * M + F);
  double dist = 385001.0 - 20905.0 * cos(M) - 3699.0 * cos(2 * D - M) - 2956.0 * cos(2 * D)
      - 570.0 * cos(2 * M) + 246.0 * cos(2 * M - 2 * D);
  double eps = (23.439 - 0.0000004 * d) * D2R;
  double l = norm360(lam) * D2R, b = bet * D2R;
  Equ e;
  e.ra = norm360(atan2(sin(l) * cos(eps) - tan(b) * sin(eps), cos(l)) * R2D);
  e.dec = asin(sin(b) * cos(eps) + cos(b) * sin(eps) * sin(l)) * R2D;
  e.lambda = norm360(lam);
  e.beta = bet;
  e.dist = dist;
  return e;
}

// altitude/azimuth (degrees, azimuth from north through east)
inline void altAz(const Equ& e, double jd, double latDeg, double lonDeg, double& alt, double& az) {
  double H = norm360(gmstDeg(jd) + lonDeg - e.ra) * D2R;
  double phi = latDeg * D2R, dec = e.dec * D2R;
  double sa = sin(phi) * sin(dec) + cos(phi) * cos(dec) * cos(H);
  alt = asin(sa) * R2D;
  az = norm360(atan2(-sin(H), tan(dec) * cos(phi) - sin(phi) * cos(H)) * R2D);
}

// moon altitude corrected from Earth's center to the observer's spot (parallax)
inline void moonAltAz(double jd, double latDeg, double lonDeg, double& alt, double& az, double* distKm = nullptr) {
  Equ m = moonPos(jd);
  altAz(m, jd, latDeg, lonDeg, alt, az);
  alt -= asin(6378.14 / m.dist * cos(alt * D2R)) * R2D;
  if (distKm) *distKm = m.dist;
}

// point on Earth directly below the body
inline void subPoint(const Equ& e, double jd, double& lat, double& lon) {
  lat = e.dec;
  lon = norm180(e.ra - gmstDeg(jd));
}

// moon phase: elongation 0..360 (0 = new, 180 = full), illuminated fraction 0..1
inline void moonPhase(double jd, double& elong, double& illum) {
  Equ s = sunPos(jd), m = moonPos(jd);
  elong = norm360(m.lambda - s.lambda);
  double cosE = cos(m.beta * D2R) * cos(elong * D2R);
  illum = (1.0 - cosE) / 2.0;
}

// scan a 24 h window in 1-minute steps for the times a body crosses an altitude
// body: 0 = sun, 1 = moon. Returns 0 when there is no crossing.
inline void crossings(int body, time_t start, double lat, double lon, double h0,
                      time_t& rise, time_t& set, time_t& peak) {
  rise = set = peak = 0;
  double prevAlt = 0, best = -999, az;
  for (int i = 0; i <= 1440; i++) {
    if (i % 30 == 0) ASTRO_YIELD();
    time_t t = start + (time_t)i * 60;
    double jd = julian(t), alt;
    if (body == 0) altAz(sunPos(jd), jd, lat, lon, alt, az);
    else moonAltAz(jd, lat, lon, alt, az);
    if (alt > best) { best = alt; peak = t; }
    if (i > 0) {
      if (prevAlt < h0 && alt >= h0 && !rise) {
        double f = (h0 - prevAlt) / (alt - prevAlt);
        rise = t - 60 + (time_t)(f * 60);
      }
      if (prevAlt >= h0 && alt < h0 && !set) {
        double f = (prevAlt - h0) / (prevAlt - alt);
        set = t - 60 + (time_t)(f * 60);
      }
    }
    prevAlt = alt;
  }
}

}  // namespace astro
