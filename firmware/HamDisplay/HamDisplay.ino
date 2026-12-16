/*
  HR4NT Shack Dashboard
  Board: ESP32-2432S028R "Cheap Yellow Display" (CYD), 2.8" 320x240, resistive touch

  Pages (tap the screen = next page, swipe left/right = next/previous):
    1  Shack        UTC + local clocks, SFI/SSN/A/K/X-ray, HF band conditions
    2  Space wx     NOAA R/S/G scales, solar wind, Bz, protons, 6-hour X-ray graph
    3  Gray line    world map with day, gray line and night, sun and moon spots
    4  POTA         latest Parks on the Air activator spots
    5  DX cluster   live DX spots (telnet cluster, logged in as the callsign)
    6  VHF          aurora and E-skip conditions
    7  Sun & moon   rise/set, civil twilight, moon phase, moon az/el for EME
    8  Weather      current conditions and 4-day forecast
    9  Satellites   ISS position now and next passes for amateur satellites
  The display returns to page 1 after 3 minutes without a touch.

  BOOT button (on the back):
    short press  = cycle screen fixes (colors inverted / flipped upside down)
    hold 5 sec   = forget Wi-Fi and restart into setup mode

  Data: N0NBH hamqsl.com, NOAA SWPC, api.pota.app, VE7CC DX cluster,
        Open-Meteo, CelesTrak.

  Arduino IDE settings:
    Board: "ESP32 Dev Module", Partition Scheme: "Minimal SPIFFS (1.9MB APP with OTA/190KB SPIFFS)"
  Libraries: LovyanGFX, WiFiManager (tzapu), ArduinoJson 7, Sgp4 (Hopperpop)
*/

// ---------------------------------------------------------------
// SCREEN TYPE: 0 = detect it at startup (normal), 1 = always ILI9341, 2 = always ST7789
#define SCREEN_TYPE 0
// ---------------------------------------------------------------

#include <Arduino.h>
#include <WiFi.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <WiFiManager.h>
#include <WebServer.h>
#include <ESPmDNS.h>
#include <HTTPUpdate.h>
#include <esp_ota_ops.h>
#include <Preferences.h>
#include <ArduinoJson.h>
#include <Sgp4.h>
#include <time.h>
#define LGFX_USE_V1
#include <LovyanGFX.hpp>
#include <esp_system.h>
#define ASTRO_YIELD() vTaskDelay(1)   // let the other tasks breathe during long math
#include "astro.h"
#include "landmask.h"
#include "logo_jpg.h"
#include "cabundle.h"   // every trusted root, so GitHub certificate changes never break updates
#include "types.h"
#include "prop.h"

static const char* FW_VERSION = "2.0.6";
static const char* SETUP_AP   = "HR4NT-Dashboard-Setup";
static const char* MDNS_NAME  = "hamdisplay";

// ---- station settings: entered by the owner on the settings page, kept in flash ----
static char   CALLSIGN[12]   = "";
static char   GRID[8]        = "";
static char   LOCAL_NAME[14] = "LOCAL";
static double SITE_LAT = 0, SITE_LON = 0;
static int    tzIndex  = -1;
static bool   metric   = false;
static bool   configured = false;

struct TzChoice { const char* label; const char* posix; };
static const TzChoice TZS[] = {
  {"US Eastern",                "EST5EDT,M3.2.0,M11.1.0"},
  {"US Central",                "CST6CDT,M3.2.0,M11.1.0"},
  {"US Mountain",               "MST7MDT,M3.2.0,M11.1.0"},
  {"Arizona (no DST)",          "MST7"},
  {"US Pacific",                "PST8PDT,M3.2.0,M11.1.0"},
  {"Alaska",                    "AKST9AKDT,M3.2.0,M11.1.0"},
  {"Hawaii",                    "HST10"},
  {"Puerto Rico / USVI",        "AST4"},
  {"Canada Atlantic",           "AST4ADT,M3.2.0,M11.1.0"},
  {"Newfoundland",              "NST3:30NDT,M3.2.0,M11.1.0"},
  {"UK / Ireland",              "GMT0BST,M3.5.0/1,M10.5.0"},
  {"Central Europe",            "CET-1CEST,M3.5.0,M10.5.0/3"},
  {"Eastern Europe",            "EET-2EEST,M3.5.0/3,M10.5.0/4"},
  {"India",                     "IST-5:30"},
  {"Japan",                     "JST-9"},
  {"Australia East (Sydney)",   "AEST-10AEDT,M10.1.0,M4.1.0/3"},
  {"Australia (Queensland)",    "AEST-10"},
  {"New Zealand",               "NZST-12NZDT,M9.5.0,M4.1.0/3"},
  {"UTC only",                  "UTC0"},
};
static const int NUM_TZ = sizeof(TZS) / sizeof(TZS[0]);

static const char* URL_HAMQSL  = "https://www.hamqsl.com/solarxml.php";
static const char* URL_SCALES  = "https://services.swpc.noaa.gov/products/noaa-scales.json";
static const char* URL_XRAY    = "https://services.swpc.noaa.gov/json/goes/primary/xrays-6-hour.json";
static const char* URL_POTA    = "https://api.pota.app/spot/activator";
static const char* URL_TLE     = "https://celestrak.org/NORAD/elements/gp.php?GROUP=amateur&FORMAT=tle";

struct ClusterHost { const char* host; uint16_t port; };
static const ClusterHost CLUSTERS[] = { {"dxc.ve7cc.net", 23}, {"dxc.nc7j.com", 7373} };

static const int   NUM_SATS = 5;
static const int   SAT_IDS[NUM_SATS]   = {25544, 27607, 44909, 7530, 53106};
static const char* SAT_NAMES[NUM_SATS] = {"ISS", "SO-50", "RS-44", "AO-7", "IO-117"};

static const uint32_t IDLE_RETURN_MS = 3UL * 60UL * 1000UL;
static const int PIN_BOOT = 0;
static const int PIN_LED_R = 4, PIN_LED_G = 16, PIN_LED_B = 17;

enum Page { P_MAIN, P_SPACE, P_MAP, P_PROP, P_POTA, P_DX, P_VHF, P_SUNMOON, P_WX, P_SATS, NUM_PAGES };
static const char* PAGE_TITLES[NUM_PAGES] = {
  "HAM SHACK", "SPACE WEATHER", "GRAY LINE", "BAND PREDICTIONS", "POTA SPOTS", "DX CLUSTER",
  "VHF CONDITIONS", "SUN & MOON", "WEATHER", "SATELLITES"
};

// ---------------- display driver ----------------
// The ESP32-2432S028R is sold with one of two screen chips. Both sit on the same pins;
// the ST7789 version is mounted the other way up, so it is turned 180 degrees here and its
// touch layer with it. The chip is identified at startup from its ID (see detectScreen).
class LGFX : public lgfx::LGFX_Device {
  lgfx::Panel_ILI9341 _ili;
  lgfx::Panel_ST7789  _st;
  lgfx::Bus_SPI _bus;
  lgfx::Light_PWM _light;
  lgfx::Touch_XPT2046 _touch;

  void setupPanel(lgfx::Panel_Device& p, int rotation) {
    auto cfg = p.config();
    cfg.pin_cs = 15;
    cfg.pin_rst = -1;
    cfg.pin_busy = -1;
    cfg.panel_width = 240;
    cfg.panel_height = 320;
    cfg.offset_x = 0;
    cfg.offset_y = 0;
    cfg.offset_rotation = rotation;
    cfg.dummy_read_pixel = 8;
    cfg.dummy_read_bits = 1;
    cfg.readable = true;
    cfg.invert = false;
    cfg.rgb_order = false;
    cfg.dlen_16bit = false;
    cfg.bus_shared = false;
    p.config(cfg);
    p.setBus(&_bus);
    p.setLight(&_light);
    p.setTouch(&_touch);
  }

public:
  bool isST7789 = false;

  LGFX(void) {
    {
      auto cfg = _bus.config();
      cfg.spi_host = SPI2_HOST;
      cfg.spi_mode = 0;
      cfg.freq_write = 40000000;
      cfg.freq_read = 16000000;
      cfg.spi_3wire = false;
      cfg.use_lock = true;
      cfg.dma_channel = SPI_DMA_CH_AUTO;
      cfg.pin_sclk = 14;
      cfg.pin_mosi = 13;
      cfg.pin_miso = 12;
      cfg.pin_dc = 2;
      _bus.config(cfg);
    }
    {
      auto cfg = _light.config();
      cfg.pin_bl = 21;
      cfg.invert = false;
      cfg.freq = 44100;
      cfg.pwm_channel = 7;
      _light.config(cfg);
    }
    {
      auto cfg = _touch.config();
      cfg.x_min = 300;
      cfg.x_max = 3900;
      cfg.y_min = 3700;            // reversed: this panel's axis runs the other way
      cfg.y_max = 200;
      cfg.pin_int = -1;            // poll instead of using the IRQ line
      cfg.bus_shared = false;
      cfg.offset_rotation = 0;
      cfg.spi_host = SPI3_HOST;    // touch has its own SPI pins on the CYD
      cfg.freq = 1000000;
      cfg.pin_sclk = 25;
      cfg.pin_mosi = 32;
      cfg.pin_miso = 39;
      cfg.pin_cs = 33;
      _touch.config(cfg);
    }
    setupPanel(_ili, 0);
    setPanel(&_ili);
  }

  void useST7789() {
    isST7789 = true;
    setupPanel(_st, 2);
    auto cfg = _touch.config();
    cfg.offset_rotation = 2;
    _touch.config(cfg);
    setPanel(&_st);
  }
};

LGFX hw;                    // the physical screen
LGFX_Sprite lcd(&hw);       // full-screen canvas: every page is drawn here, then sent in one go
bool canvasOk = false;
bool canvasDirty = false;   // something was drawn since the last send
int dirtyX0 = 320, dirtyY0 = 240, dirtyX1 = 0, dirtyY1 = 0;   // area that changed
// mark part of the screen as changed; with no arguments, the whole screen
void markDirty(int x = 0, int y = 0, int w = 320, int h = 240) {
  canvasDirty = true;
  if (x < dirtyX0) dirtyX0 = x;
  if (y < dirtyY0) dirtyY0 = y;
  if (x + w > dirtyX1) dirtyX1 = x + w;
  if (y + h > dirtyY1) dirtyY1 = y + h;
}
int  slideDir = 0;          // +1 new page slides in from the right, -1 from the left
Preferences prefs;
SemaphoreHandle_t dataLock;

// ---------------- colors ----------------
// Colors are slots in the canvas palette. A theme fills the slots, so changing
// the theme recolors every page without touching the drawing code.
enum : uint16_t {
  C_BG, C_HEADER, C_PANEL, C_LINE, C_WHITE, C_GREY, C_DIM, C_GREEN, C_YELLOW, C_ORANGE, C_RED, C_CYAN,
  C_DOT, C_MOONTXT, C_MOONDARK, C_MOONLIT,
  C_SEA0, C_SEA1, C_SEA2, C_SEA3, C_LAND0, C_LAND1, C_LAND2, C_LAND3,
  NUM_COLORS
};
struct RGB { uint8_t r, g, b; };
struct Theme { const char* name; RGB c[NUM_COLORS]; };
static const Theme THEMES[] = {
  {"Classic blue", {
    {8,10,16}, {10,74,216}, {28,30,40}, {60,64,80}, {255,255,255}, {165,165,165}, {100,104,116},
    {52,252,52}, {255,224,0}, {255,140,0}, {255,64,64}, {90,240,255},
    {150,180,255}, {220,220,220}, {40,40,48}, {235,235,210},
    {36,100,180}, {110,90,150}, {26,40,96}, {8,16,48}, {96,150,64}, {160,130,80}, {46,66,36}, {22,36,22}}},
  {"Gold and crimson", {
    {6,5,6}, {128,14,24}, {30,22,18}, {96,70,30}, {255,244,226}, {205,178,130}, {128,110,84},
    {90,232,120}, {255,206,48}, {255,150,30}, {255,70,70}, {255,196,64},
    {255,200,120}, {230,220,200}, {44,38,34}, {240,232,205},
    {40,84,140}, {120,84,120}, {28,36,80}, {10,14,40}, {104,140,60}, {170,128,70}, {48,62,32}, {24,32,20}}},
  {"Night red", {
    {0,0,0}, {96,0,0}, {28,0,0}, {70,0,0}, {255,70,60}, {190,40,36}, {120,20,20},
    {255,110,90}, {255,90,70}, {230,60,50}, {255,40,40}, {255,80,70},
    {170,40,40}, {200,50,46}, {40,0,0}, {220,60,56},
    {70,0,0}, {90,10,10}, {40,0,0}, {16,0,0}, {130,20,20}, {150,30,30}, {64,6,6}, {30,0,0}}},
};
static const int NUM_THEMES = sizeof(THEMES) / sizeof(THEMES[0]);
int themeIndex = 0;

constexpr uint16_t rgb565(uint8_t r, uint8_t g, uint8_t b) {
  return (uint16_t)(((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3));
}
// a palette slot's real color, for the few things drawn straight on the screen
uint16_t real(uint16_t c) { const RGB& v = THEMES[themeIndex].c[c]; return rgb565(v.r, v.g, v.b); }

void applyTheme() {
  for (int i = 0; i < NUM_COLORS; i++) {
    const RGB& v = THEMES[themeIndex].c[i];
    lcd.setPaletteColor(i, v.r, v.g, v.b);
  }
}

// ---------------- shared data (guarded by dataLock) ----------------
struct Solar {
  bool   valid = false;
  String sfi, ssn, aIdx, kIdx, xray, wind, geomag, noise, updated;
  String bz, proton, electron, aurora, latdeg, muf;
  String day[4], night[4];
  String vhfAurora, esNA, esEU, esEU6, esEU4;
} solar;

struct Scales { bool valid = false; String r, s, g, rText, sText, gText; } scales;

static const int XR_BUCKETS = 150;              // 6 hours, 144 s per bucket
struct Xray { bool valid = false; float flux[XR_BUCKETS]; time_t start = 0; } xray;

struct PotaSpot { char time[6]; char act[14]; char freq[9]; char mode[6]; char ref[11]; char loc[8]; char sortKey[20]; };
static const int POTA_MAX = 60;
struct Pota { bool valid = false; int n = 0; PotaSpot s[POTA_MAX]; } pota;

struct DxSpot { char time[6]; char dx[13]; char freq[10]; char de[11]; char note[22]; };
static const int DX_MAX = 9;
struct Dx { int n = 0; DxSpot s[DX_MAX]; bool connected = false; String host; uint32_t total = 0; } dxc;

struct Wx {
  bool valid = false;
  float temp = 0, feels = 0, hum = 0, wind = 0, press = 0;
  int wdir = 0, code = 0;
  int dCode[4]; float dMax[4], dMin[4]; int dPop[4]; int dWday[4];
} wx;

struct SatPass { bool has = false; time_t aos = 0, los = 0; float maxEl = 0, azAos = 0; };
struct Sats {
  bool tleOk = false; time_t tleAt = 0;
  SatPass pass[NUM_SATS];
  bool issOk = false; float issLat = 0, issLon = 0, issAlt = 0, issAz = 0, issEl = 0;
} sats;

// band predictions from this station to seven regions (computed in the background task)
static const int PR_REGIONS = 7, PR_BANDS = 8;
struct PropRegion { const char* name; double lat, lon; };
static const PropRegion PR_REG[PR_REGIONS] = {
  {"Regional", 0, 0},              // about 600 km from you, filled in from your grid
  {"N. America", 39.8, -98.6}, {"S. America", -23.5, -46.6}, {"Europe", 50.1, 8.7},
  {"Africa", -26.2, 28.0}, {"Japan / Asia", 35.7, 139.7}, {"Australia", -33.9, 151.2}};
static const char*  PR_BNAME[PR_BANDS] = {"80", "40", "30", "20", "17", "15", "12", "10"};
static const double PR_BMHZ[PR_BANDS]  = {3.6, 7.1, 10.1, 14.1, 18.1, 21.2, 24.9, 28.4};
struct Prop {
  bool valid = false; time_t at = 0; int sfi = 0, kp = 0;
  uint8_t rate[PR_REGIONS][PR_BANDS];
  int8_t best[PR_REGIONS];          // highest open band now, -1 if none
  time_t until[PR_REGIONS];         // when that band is predicted to close (0 = open 12 h or more)
  int8_t nextBand[PR_REGIONS];      // if nothing is open: the first band to open in the next 12 h
  time_t nextAt[PR_REGIONS];
} propData;

struct Astro {
  bool valid = false;
  time_t sunRise, sunSet, sunNoon, civDawn, civDusk, moonRise, moonSet;
  double sunAz, sunEl, moonAz, moonEl, moonDist, moonIllum, moonElong;
} astroData;

volatile uint32_t pageVersion[NUM_PAGES];   // bumped by the fetch task when data changes
volatile bool lastHamqslOk = false;
volatile int lastHttpCode = 0;              // result of the most recent download (200 = good)
struct FeedStat { const char* name; time_t okAt; time_t failAt; int code; };
FeedStat feedStats[] = {{"Solar data (N0NBH)", 0, 0, 0}, {"NOAA scales", 0, 0, 0}, {"NOAA X-ray", 0, 0, 0},
                        {"POTA spots", 0, 0, 0}, {"Weather", 0, 0, 0}, {"Satellite orbits", 0, 0, 0}};
volatile uint32_t fetchLoops = 0;           // shows the background download job is alive
bool fetchTaskOk = false;

// ---------------- UI state (main core only) ----------------
uint8_t  screenMode = 0;      // bit0 = invert colors, bit1 = rotate 180
int      page = P_MAIN;
int      drawnPage = -1;
uint32_t drawnVersion = 0;
uint32_t lastTouchMs = 0;
bool settingsShown = false;          // QR settings screen is on the display
// alerts (the rest of the alert code is in the ALERTS section)
bool    bannerOn = false;             // an alert banner is showing
uint8_t alertMask = 0x1F;           // which kinds are switched on
String  watchList = "";              // comma-separated callsigns or prefixes
uint32_t lastPeriodicDraw = 0;
int      lastSec = -1, lastMin = -1;
String   bootNote;

// ---------------- helpers ----------------
inline void lock()   { xSemaphoreTake(dataLock, portMAX_DELAY); }
inline void unlock() { xSemaphoreGive(dataLock); }
inline bool timeOk() { return time(nullptr) > 1700000000; }
void bump(int p) { pageVersion[p] = pageVersion[p] + 1; }

String tagValue(const String& xml, const char* tag) {
  String open = String("<") + tag + ">";
  String close = String("</") + tag + ">";
  int a = xml.indexOf(open);
  if (a < 0) return "";
  a += open.length();
  int b = xml.indexOf(close, a);
  if (b < 0) return "";
  String v = xml.substring(a, b);
  v.trim();
  return v;
}

String attrValue(const String& xml, const String& key) {   // text after an exact opening tag
  int a = xml.indexOf(key);
  if (a < 0) return "";
  a += key.length();
  int b = xml.indexOf('<', a);
  if (b < 0) return "";
  String v = xml.substring(a, b);
  v.trim();
  return v;
}

void copyStr(char* dst, size_t n, const char* src) {
  if (!src) src = "";
  strncpy(dst, src, n - 1);
  dst[n - 1] = 0;
}

String fmtLocal(time_t t, bool withDay) {
  if (!t) return "--:--";
  struct tm tm;
  localtime_r(&t, &tm);
  char buf[16];
  strftime(buf, sizeof(buf), withDay ? "%a %H:%M" : "%H:%M", &tm);
  return buf;
}

uint16_t condColor(const String& c) {
  if (c.equalsIgnoreCase("Good")) return C_GREEN;
  if (c.equalsIgnoreCase("Fair")) return C_YELLOW;
  if (c.equalsIgnoreCase("Poor")) return C_RED;
  return C_GREY;
}
uint16_t kColor(const String& v) {
  if (!v.length()) return C_GREY;
  int k = v.toInt();
  return k <= 2 ? C_GREEN : (k == 3 ? C_YELLOW : (k == 4 ? C_ORANGE : C_RED));
}
uint16_t aColor(const String& v) {
  if (!v.length()) return C_GREY;
  int a = v.toInt();
  return a < 10 ? C_GREEN : (a < 30 ? C_YELLOW : C_RED);
}
uint16_t sfiColor(const String& v) {
  if (!v.length()) return C_GREY;
  int s = v.toInt();
  return s >= 150 ? C_GREEN : (s >= 100 ? C_YELLOW : C_ORANGE);
}
uint16_t xrayColor(const String& v) {
  if (!v.length()) return C_GREY;
  char c = toupper(v.charAt(0));
  return c == 'X' ? C_RED : (c == 'M' ? C_YELLOW : C_GREEN);
}
uint16_t scaleColor(const String& v) {
  if (!v.length() || v == "null") return C_GREY;
  int s = v.toInt();
  return s == 0 ? C_GREEN : (s <= 2 ? C_YELLOW : C_RED);
}
uint16_t vhfColor(const String& v) {
  if (!v.length()) return C_GREY;
  String l = v; l.toLowerCase();
  return l.indexOf("closed") >= 0 ? C_RED : C_GREEN;
}

const char* compass16(int deg) {
  static const char* d[] = {"N","NNE","NE","ENE","E","ESE","SE","SSE","S","SSW","SW","WSW","W","WNW","NW","NNW"};
  return d[((deg % 360) + 360 + 11) % 360 / 22 % 16];
}

const char* wmoText(int c) {
  switch (c) {
    case 0: return "Clear";
    case 1: return "Mostly clear";
    case 2: return "Partly cloudy";
    case 3: return "Overcast";
    case 45: case 48: return "Fog";
    case 51: case 53: case 55: return "Drizzle";
    case 56: case 57: return "Freezing drizzle";
    case 61: return "Light rain";
    case 63: return "Rain";
    case 65: return "Heavy rain";
    case 66: case 67: return "Freezing rain";
    case 71: case 73: case 75: return "Snow";
    case 77: return "Snow grains";
    case 80: case 81: return "Showers";
    case 82: return "Heavy showers";
    case 85: case 86: return "Snow showers";
    case 95: return "Thunderstorms";
    case 96: case 99: return "T-storms, hail";
  }
  return "--";
}
const char* wmoShort(int c) {
  if (c == 0 || c == 1) return "Sun";
  if (c == 2) return "P.Cloudy";
  if (c == 3) return "Cloudy";
  if (c == 45 || c == 48) return "Fog";
  if (c >= 51 && c <= 67) return "Rain";
  if (c >= 71 && c <= 77) return "Snow";
  if (c >= 80 && c <= 82) return "Showers";
  if (c == 85 || c == 86) return "Snow";
  if (c >= 95) return "T-storm";
  return "--";
}

void ledsOff() {
  pinMode(PIN_LED_R, OUTPUT); digitalWrite(PIN_LED_R, HIGH);   // active-low
  pinMode(PIN_LED_G, OUTPUT); digitalWrite(PIN_LED_G, HIGH);
  pinMode(PIN_LED_B, OUTPUT); digitalWrite(PIN_LED_B, HIGH);
}

// Ask the screen chip for its ID. ST7789 answers 0x85, ILI9341 answers 0x00.
uint32_t screenId = 0;
void detectScreen() {
  hw.init();
#if SCREEN_TYPE == 2
  hw.useST7789(); hw.init();
#elif SCREEN_TYPE == 0
  screenId = hw.getPanel()->readCommand(0x04, 0, 4);
  if ((screenId & 0xFF) == 0x85) { hw.useST7789(); hw.init(); }
#endif
}

void applyScreenMode() {
  hw.invertDisplay(screenMode & 1);
  hw.setRotation((screenMode & 2) ? 3 : 1);
}

// =================================================================
//                         NETWORK FETCHES
// (run in the background task on core 0; never touch the display)
// =================================================================

bool beginHttps(HTTPClient& http, WiFiClientSecure& client, const char* url) {
  client.setInsecure();               // public read-only data feeds
  client.setTimeout(15);
  http.useHTTP10(true);               // no chunked encoding, so streams parse cleanly
  http.setTimeout(15000);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  if (!http.begin(client, url)) return false;
  http.setUserAgent(String("HR4NT-ShackDashboard/") + FW_VERSION + " (" + CALLSIGN + ")");
  return true;
}

// Reads the N0NBH XML a tag at a time as it arrives, so it needs almost no memory
// (holding the whole ~10 KB file at once failed when memory was fragmented).
bool fetchHamqsl() {
  WiFiClientSecure client; HTTPClient http;
  if (!beginHttps(http, client, URL_HAMQSL)) return false;
  int code = http.GET(); lastHttpCode = code;
  if (code != 200) { http.end(); return false; }
  Stream& st = http.getStream();
  st.setTimeout(8000);
  static const char* BANDS[4] = {"80m-40m", "30m-20m", "17m-15m", "12m-10m"};
  Solar s;
  bool seen = false, haveLt = false;
  for (int guard = 0; guard < 600; guard++) {
    if (!haveLt && !st.find('<')) break;
    haveLt = false;
    String tag = st.readStringUntil('>');
    if (!tag.length()) break;
    if (tag[0] == '/' || tag[0] == '?' || tag[0] == '!') continue;
    String val = st.readStringUntil('<');      // text up to the next tag; its '<' is now used up
    haveLt = true;
    val.trim();
    int sp = tag.indexOf(' ');
    String name = sp < 0 ? tag : tag.substring(0, sp);
    if (name == "solardata") seen = true;
    else if (name == "solarflux") s.sfi = val;
    else if (name == "sunspots") s.ssn = val;
    else if (name == "aindex") s.aIdx = val;
    else if (name == "kindex") s.kIdx = val;
    else if (name == "xray") s.xray = val;
    else if (name == "solarwind") s.wind = val;
    else if (name == "geomagfield") s.geomag = val;
    else if (name == "signalnoise") s.noise = val;
    else if (name == "updated") s.updated = val;
    else if (name == "magneticfield") s.bz = val;
    else if (name == "protonflux") s.proton = val;
    else if (name == "electonflux") s.electron = val;     // (sic) spelled this way in the feed
    else if (name == "aurora") s.aurora = val;
    else if (name == "latdegree") s.latdeg = val;
    else if (name == "muf") s.muf = val;
    else if (name == "band") {
      bool day = tag.indexOf("time=\"day\"") >= 0;
      for (int i = 0; i < 4; i++)
        if (tag.indexOf(String("name=\"") + BANDS[i] + "\"") >= 0) { if (day) s.day[i] = val; else s.night[i] = val; }
    } else if (name == "phenomenon") {
      if (tag.indexOf("\"vhf-aurora\"") >= 0) s.vhfAurora = val;
      else if (tag.indexOf("\"E-Skip\"") >= 0) {
        if (tag.indexOf("\"north_america\"") >= 0) s.esNA = val;
        else if (tag.indexOf("\"europe_6m\"") >= 0) s.esEU6 = val;
        else if (tag.indexOf("\"europe_4m\"") >= 0) s.esEU4 = val;
        else if (tag.indexOf("\"europe\"") >= 0) s.esEU = val;
      }
    }
  }
  http.end();
  if (!seen || !s.sfi.length()) { lastHttpCode = -100; return false; }   // -100: the file didn't read right
  s.valid = true;
  lock(); solar = s; unlock();
  bump(P_MAIN); bump(P_SPACE); bump(P_VHF);
  return true;
}

bool fetchScales() {
  WiFiClientSecure client; HTTPClient http;
  if (!beginHttps(http, client, URL_SCALES)) return false;
  int code = http.GET(); lastHttpCode = code;
  if (code != 200) { http.end(); return false; }
  JsonDocument filter;
  filter["0"] = true;
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, http.getStream(), DeserializationOption::Filter(filter));
  http.end();
  if (err) return false;
  JsonObject o = doc["0"];
  if (o.isNull()) return false;
  auto val = [](JsonVariant v) -> String { return v.isNull() ? String("") : v.as<String>(); };
  Scales s;
  s.r = val(o["R"]["Scale"]); s.rText = val(o["R"]["Text"]);
  s.s = val(o["S"]["Scale"]); s.sText = val(o["S"]["Text"]);
  s.g = val(o["G"]["Scale"]); s.gText = val(o["G"]["Text"]);
  s.valid = true;
  lock(); scales = s; unlock();
  bump(P_SPACE);
  return true;
}

time_t parseIsoUtc(const char* s) {   // "2026-12-14T16:56:00Z" or "2026-12-15T11:15:49"
  int y, mo, d, h, mi, se = 0;
  if (!s || sscanf(s, "%d-%d-%dT%d:%d:%d", &y, &mo, &d, &h, &mi, &se) < 5) return 0;
  return astro::civilToEpoch(y, mo, d, h, mi, se);
}

bool fetchXray() {
  if (!timeOk()) return false;
  WiFiClientSecure client; HTTPClient http;
  if (!beginHttps(http, client, URL_XRAY)) return false;
  int code = http.GET(); lastHttpCode = code;
  if (code != 200) { http.end(); return false; }
  Stream& st = http.getStream();
  time_t now = time(nullptr);
  time_t start = now - 6 * 3600;
  static float buf[XR_BUCKETS];
  for (int i = 0; i < XR_BUCKETS; i++) buf[i] = 0;
  JsonDocument filter;
  filter["time_tag"] = true; filter["flux"] = true; filter["energy"] = true;
  int count = 0;
  if (st.find("[")) {
    do {
      JsonDocument doc;
      if (deserializeJson(doc, st, DeserializationOption::Filter(filter))) break;
      const char* en = doc["energy"];
      if (!en || strcmp(en, "0.1-0.8nm") != 0) continue;
      time_t t = parseIsoUtc(doc["time_tag"].as<const char*>());
      float f = doc["flux"] | 0.0f;
      if (t < start || t > now + 300 || f <= 0) continue;
      int b = (int)((t - start) * XR_BUCKETS / (6 * 3600));
      if (b >= XR_BUCKETS) b = XR_BUCKETS - 1;
      if (f > buf[b]) buf[b] = f;
      count++;
    } while (st.findUntil(",", "]"));
  }
  http.end();
  if (count < 10) return false;
  lock();
  memcpy(xray.flux, buf, sizeof(buf));
  xray.start = start;
  xray.valid = true;
  unlock();
  bump(P_SPACE);
  return true;
}

bool fetchPota() {
  WiFiClientSecure client; HTTPClient http;
  if (!beginHttps(http, client, URL_POTA)) return false;
  int code = http.GET(); lastHttpCode = code;
  if (code != 200) { http.end(); return false; }
  Stream& st = http.getStream();
  JsonDocument filter;
  filter["activator"] = true; filter["frequency"] = true; filter["mode"] = true;
  filter["reference"] = true; filter["spotTime"] = true; filter["locationDesc"] = true;
  static Pota p;
  p.n = 0;
  if (st.find("[")) {
    do {
      JsonDocument doc;
      if (deserializeJson(doc, st, DeserializationOption::Filter(filter))) break;
      const char* tm = doc["spotTime"] | "";
      // keep the newest POTA_MAX spots, sorted newest first
      int pos = p.n;
      while (pos > 0 && strcmp(tm, p.s[pos - 1].sortKey) > 0) pos--;
      if (pos >= POTA_MAX) continue;
      int last = p.n < POTA_MAX ? p.n : POTA_MAX - 1;
      for (int i = last; i > pos; i--) p.s[i] = p.s[i - 1];
      if (p.n < POTA_MAX) p.n++;
      PotaSpot& s = p.s[pos];
      copyStr(s.sortKey, sizeof(s.sortKey), tm);
      // spotTime "2026-12-15T11:15:49" -> "11:15"
      s.time[0] = 0;
      if (strlen(tm) >= 16) { memcpy(s.time, tm + 11, 5); s.time[5] = 0; }
      copyStr(s.act, sizeof(s.act), doc["activator"] | "");
      JsonVariant fv = doc["frequency"];
      String f = fv.is<const char*>() ? String(fv.as<const char*>()) : String(fv.as<float>(), 1);
      if (f.endsWith(".0")) f.remove(f.length() - 2);
      copyStr(s.freq, sizeof(s.freq), f.c_str());
      copyStr(s.mode, sizeof(s.mode), doc["mode"] | "");
      copyStr(s.ref, sizeof(s.ref), doc["reference"] | "");
      String loc = doc["locationDesc"] | "";
      int comma = loc.indexOf(',');
      if (comma > 0) loc = loc.substring(0, comma);
      copyStr(s.loc, sizeof(s.loc), loc.c_str());
    } while (st.findUntil(",", "]"));
  }
  http.end();
  p.valid = true;
  lock(); pota = p; unlock();
  bump(P_POTA);
  return true;
}

bool fetchWeather() {
  WiFiClientSecure client; HTTPClient http;
  char url[420];
  snprintf(url, sizeof(url),
           "https://api.open-meteo.com/v1/forecast?latitude=%.3f&longitude=%.3f"
           "&current=temperature_2m,relative_humidity_2m,apparent_temperature,weather_code,"
           "wind_speed_10m,wind_direction_10m,pressure_msl"
           "&daily=weather_code,temperature_2m_max,temperature_2m_min,precipitation_probability_max"
           "&temperature_unit=%s&wind_speed_unit=%s&timezone=auto&forecast_days=4",
           SITE_LAT, SITE_LON, metric ? "celsius" : "fahrenheit", metric ? "kmh" : "mph");
  if (!beginHttps(http, client, url)) return false;
  int code = http.GET(); lastHttpCode = code;
  if (code != 200) { http.end(); return false; }
  JsonDocument doc;
  DeserializationError err = deserializeJson(doc, http.getStream());
  http.end();
  if (err) return false;
  JsonObject c = doc["current"];
  JsonObject d = doc["daily"];
  if (c.isNull() || d.isNull()) return false;
  Wx w;
  w.temp = c["temperature_2m"] | 0.0f;
  w.feels = c["apparent_temperature"] | 0.0f;
  w.hum = c["relative_humidity_2m"] | 0.0f;
  w.wind = c["wind_speed_10m"] | 0.0f;
  w.wdir = c["wind_direction_10m"] | 0;
  w.press = c["pressure_msl"] | 0.0f;                // hPa
  if (!metric) w.press *= 0.02953f;                  // -> inHg
  w.code = c["weather_code"] | 0;
  for (int i = 0; i < 4; i++) {
    w.dCode[i] = d["weather_code"][i] | 0;
    w.dMax[i] = d["temperature_2m_max"][i] | 0.0f;
    w.dMin[i] = d["temperature_2m_min"][i] | 0.0f;
    w.dPop[i] = d["precipitation_probability_max"][i] | 0;
    const char* date = d["time"][i] | "";
    int y = 0, m = 0, dd = 0;
    w.dWday[i] = sscanf(date, "%d-%d-%d", &y, &m, &dd) == 3 ? astro::weekday(y, m, dd) : -1;
  }
  w.valid = true;
  lock(); wx = w; unlock();
  bump(P_WX);
  return true;
}

// ---- satellites ----
Sgp4 sgp[NUM_SATS];
bool sgpReady[NUM_SATS];

bool fetchTle() {
  WiFiClientSecure client; HTTPClient http;
  if (!beginHttps(http, client, URL_TLE)) return false;
  int code = http.GET(); lastHttpCode = code;
  if (code != 200) { http.end(); return false; }
  Stream& st = http.getStream();
  st.setTimeout(5000);
  int found = 0;
  bool got[NUM_SATS] = {false};
  while (found < NUM_SATS) {
    String line = st.readStringUntil('\n');
    if (line.length() == 0 && !st.available() && !http.connected()) break;
    line.trim();
    if (!line.startsWith("1 ") || line.length() < 69) continue;
    int cat = line.substring(2, 7).toInt();
    for (int i = 0; i < NUM_SATS; i++) {
      if (SAT_IDS[i] != cat || got[i]) continue;
      String l2 = st.readStringUntil('\n');
      l2.trim();
      if (!l2.startsWith("2 ") || l2.length() < 69) break;
      char n[25], a[130], b[130];
      copyStr(n, sizeof(n), SAT_NAMES[i]);
      copyStr(a, sizeof(a), line.c_str());
      copyStr(b, sizeof(b), l2.c_str());
      sgp[i].site(SITE_LAT, SITE_LON, 20);
      sgpReady[i] = sgp[i].init(n, a, b);
      got[i] = sgpReady[i];
      if (got[i]) found++;
      break;
    }
  }
  http.end();
  if (!found) return false;
  lock(); sats.tleOk = true; sats.tleAt = time(nullptr); unlock();
  return true;
}

void computePasses() {
  if (!timeOk()) return;
  time_t now = time(nullptr);
  SatPass res[NUM_SATS];
  for (int i = 0; i < NUM_SATS; i++) {
    if (!sgpReady[i]) continue;
    // start 20 minutes back so a pass already in progress is found
    sgp[i].initpredpoint((unsigned long)(now - 1200), 0.0);
    for (int k = 0; k < 8; k++) {
      passinfo ps;
      bool ok = sgp[i].nextpass(&ps, 20);
      vTaskDelay(2);
      if (!ok) break;
      time_t los = (time_t)((ps.jdstop - 2440587.5) * 86400.0);
      if (los < now || ps.maxelevation < 5.0) continue;
      res[i].has = true;
      res[i].aos = (time_t)((ps.jdstart - 2440587.5) * 86400.0);
      res[i].los = los;
      res[i].maxEl = ps.maxelevation;
      res[i].azAos = ps.azstart;
      break;
    }
    vTaskDelay(2);
  }
  lock(); memcpy(sats.pass, res, sizeof(res)); unlock();
  bump(P_SATS);
}

void computeIss() {
  if (!timeOk() || !sgpReady[0]) return;
  sgp[0].findsat((unsigned long)time(nullptr));
  lock();
  sats.issOk = true;
  sats.issLat = sgp[0].satLat; sats.issLon = sgp[0].satLon; sats.issAlt = sgp[0].satAlt;
  sats.issAz = sgp[0].satAz; sats.issEl = sgp[0].satEl;
  unlock();
}

// ---- sun and moon ----
void computeAstro() {
  if (!timeOk()) return;
  time_t now = time(nullptr);
  struct tm lt;
  localtime_r(&now, &lt);
  time_t midnight = now - (lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec);
  Astro a;
  time_t peak, dummy;
  astro::crossings(0, midnight, SITE_LAT, SITE_LON, -0.833, a.sunRise, a.sunSet, a.sunNoon);
  astro::crossings(0, midnight, SITE_LAT, SITE_LON, -6.0, a.civDawn, a.civDusk, dummy);
  astro::crossings(1, midnight, SITE_LAT, SITE_LON, -0.833, a.moonRise, a.moonSet, peak);
  double jd = astro::julian(now);
  astro::altAz(astro::sunPos(jd), jd, SITE_LAT, SITE_LON, a.sunEl, a.sunAz);
  astro::moonAltAz(jd, SITE_LAT, SITE_LON, a.moonEl, a.moonAz, &a.moonDist);
  astro::moonPhase(jd, a.moonElong, a.moonIllum);
  a.valid = true;
  lock(); astroData = a; unlock();
  bump(P_SUNMOON);
}

// ---- DX cluster (telnet) ----
WiFiClient dxClient;
uint32_t dxConnectAt = 0, dxLastTry = 0;
bool dxLoginSent = false;
int dxHostIdx = 0;
String dxLine;

void addDxSpot(const String& raw) {
  // "DX de W1AW-#:    14025.0  K1ABC        CW 18 dB 22 WPM CQ             1234Z"
  if (!raw.startsWith("DX de ")) return;
  int colon = raw.indexOf(':', 6);
  if (colon < 0) return;
  DxSpot s;
  copyStr(s.de, sizeof(s.de), raw.substring(6, colon).c_str());
  char* dash = strchr(s.de, '-'); if (dash) *dash = 0;
  String rest = raw.substring(colon + 1);
  rest.trim();
  int sp1 = rest.indexOf(' ');
  if (sp1 < 0) return;
  copyStr(s.freq, sizeof(s.freq), rest.substring(0, sp1).c_str());
  rest = rest.substring(sp1); rest.trim();
  int sp2 = rest.indexOf(' ');
  String call = sp2 < 0 ? rest : rest.substring(0, sp2);
  copyStr(s.dx, sizeof(s.dx), call.c_str());
  rest = sp2 < 0 ? String("") : rest.substring(sp2);
  rest.trim();
  // time is the last "1234Z" token; some clusters add a grid square after it
  s.time[0] = 0;
  for (int i = (int)rest.length() - 5; i >= 0; i--) {
    if (rest[i + 4] == 'Z' && isdigit(rest[i]) && isdigit(rest[i + 1]) && isdigit(rest[i + 2]) &&
        isdigit(rest[i + 3]) && (i == 0 || rest[i - 1] == ' ') &&
        (i + 5 == (int)rest.length() || rest[i + 5] == ' ')) {
      snprintf(s.time, sizeof(s.time), "%c%c%c%c", rest[i], rest[i + 1], rest[i + 2], rest[i + 3]);
      rest = rest.substring(0, i);
      rest.trim();
      break;
    }
  }
  // squeeze repeated spaces in the comment
  String note; bool spc = false;
  for (unsigned i = 0; i < rest.length(); i++) {
    char c = rest[i];
    if (c == ' ') { if (!spc) note += c; spc = true; } else { note += c; spc = false; }
  }
  copyStr(s.note, sizeof(s.note), note.c_str());
  if (!s.dx[0] || atof(s.freq) <= 0) return;

  lock();
  int n = dxc.n < DX_MAX ? dxc.n : DX_MAX - 1;
  for (int i = n; i > 0; i--) dxc.s[i] = dxc.s[i - 1];
  dxc.s[0] = s;
  if (dxc.n < DX_MAX) dxc.n++;
  dxc.total++;
  unlock();
  bump(P_DX);
}

// the cluster connection is only kept while someone is using the DX page,
// plus 10 minutes after they leave it, to go easy on the volunteer-run servers
uint32_t dxLastViewMs = 0;
bool dxViewedOnce = false;
void serviceCluster() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (page == P_DX) { dxLastViewMs = millis(); dxViewedOnce = true; }
  bool wanted = (dxViewedOnce && millis() - dxLastViewMs < 10UL * 60UL * 1000UL) ||
                (watchList.length() && (alertMask & 1));     // watching for callsigns needs live spots
  if (!wanted) {
    if (dxClient.connected()) dxClient.stop();
    if (dxc.connected) { lock(); dxc.connected = false; unlock(); bump(P_DX); }
    dxLastTry = 0;
    return;
  }
  if (!dxClient.connected()) {
    if (dxc.connected) { lock(); dxc.connected = false; unlock(); bump(P_DX); }
    if (millis() - dxLastTry < 60000 && dxLastTry != 0) return;
    dxLastTry = millis();
    const ClusterHost& h = CLUSTERS[dxHostIdx];
    if (dxClient.connect(h.host, h.port, 5000)) {
      dxConnectAt = millis();
      dxLoginSent = false;
      dxLine = "";
      lock(); dxc.connected = true; dxc.host = h.host; unlock();
      bump(P_DX);
    } else {
      dxHostIdx = (dxHostIdx + 1) % (sizeof(CLUSTERS) / sizeof(CLUSTERS[0]));
    }
    return;
  }
  int budget = 2048;
  while (dxClient.available() && budget-- > 0) {
    char c = dxClient.read();
    if (c == '\r') continue;
    if (c == '\n') {
      addDxSpot(dxLine);
      dxLine = "";
      continue;
    }
    if (dxLine.length() < 200) dxLine += c;
    if (!dxLoginSent) {
      String l = dxLine; l.toLowerCase();
      if (l.indexOf("call") >= 0 || l.indexOf("login") >= 0) {
        delay(200);
        dxClient.print(String(CALLSIGN) + "\r\n");
        dxLoginSent = true;
        dxLine = "";
      }
    }
  }
  if (!dxLoginSent && millis() - dxConnectAt > 6000) {
    dxClient.print(String(CALLSIGN) + "\r\n");
    dxLoginSent = true;
  }
}

// ---- background task ----

// =================================================================
//                     UPDATES OVER WI-FI (GitHub)
// Every release publishes version.txt and HR4NT-ShackDisplay-update.bin.
// =================================================================

static const char* UPDATE_BASE = "https://github.com/kcgtx/hr4nt-shack-display/releases/latest/download/";
static const char* UPDATE_BIN  = "HR4NT-ShackDisplay-update.bin";

enum UpdState : uint8_t { UPD_IDLE, UPD_RUNNING, UPD_DONE };
volatile UpdState updState = UPD_IDLE;
volatile int  updPct = 0;
volatile bool updCheckRequested = false, updInstallRequested = false;
bool   autoUpdate = true;
String updLatest = "";       // newest version on GitHub ("" until checked)
String updNote   = "";       // last result, shown on the settings page

// keep the new firmware only once it has run for a minute; a crash before that rolls back
extern "C" bool verifyRollbackLater() { return true; }
void confirmFirmwareIfStable() {
  static bool done = false;
  if (done || millis() < 60000) return;
  esp_ota_mark_app_valid_cancel_rollback();
  done = true;
}

void parseVer(const String& v, int out[3]) {
  out[0] = out[1] = out[2] = 0;
  sscanf(v.c_str(), "%d.%d.%d", &out[0], &out[1], &out[2]);
}
bool isNewer(const String& a, const String& b) {      // a newer than b?
  int x[3], y[3]; parseVer(a, x); parseVer(b, y);
  for (int i = 0; i < 3; i++) if (x[i] != y[i]) return x[i] > y[i];
  return false;
}
void setUpdNote(const String& n) { lock(); updNote = n; unlock(); }

// Fetches a file from GitHub one redirect at a time. GitHub sends every download on to
// a second server, and the ESP32's secure client forgets its certificate list each time
// a connection closes, so every hop gets a fresh client with the list attached again.
// Returns the last HTTP code. On 200, finalUrl is where the file really is and, when
// body is given, the file's text is read into it.
int githubGet(String url, String& finalUrl, String* body, char* err, size_t errLen) {
  if (err && errLen) err[0] = 0;
  for (int hop = 0; hop < 5; hop++) {
    // when only the link is wanted, stop once GitHub hands us off to its file server
    if (!body && hop > 0 && !url.startsWith("https://github.com/")) { finalUrl = url; return 200; }
    WiFiClientSecure client;
    client.setCACertBundle(CA_BUNDLE, sizeof(CA_BUNDLE));
    client.setTimeout(15);
    HTTPClient http;
    http.setTimeout(15000);
    http.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
    if (!http.begin(client, url)) return -1;
    const char* keys[] = {"Location"};
    http.collectHeaders(keys, 1);
    http.setUserAgent(String("HR4NT-ShackDashboard/") + FW_VERSION);
    int code = http.GET();
    if (code < 0 && err) client.lastError(err, errLen);
    if (code >= 300 && code < 400) {
      String loc = http.header("Location");
      http.end();
      if (!loc.startsWith("https://")) return code;
      url = loc;
      continue;
    }
    if (code == 200) { finalUrl = url; if (body) *body = http.getString(); }
    http.end();
    return code;
  }
  return -1;
}

bool checkLatestVersion() {
  String v, where; char e[80];
  int code = githubGet(String(UPDATE_BASE) + "version.txt", where, &v, e, sizeof(e));
  v.trim();
  bool ok = code == 200 && v.length() >= 5 && v.length() <= 12 && isdigit(v[0]);
  for (size_t i = 0; ok && i < v.length(); i++) ok = isdigit(v[i]) || v[i] == '.';
  if (!ok) {
    String why = code == 200 ? String("bad version file") : String(code);
    if (code < 0 && e[0]) why += String(": ") + e;
    setUpdNote("Update check failed (" + why + "). Trying again in a few minutes.");
    return false;
  }
  time_t now = time(nullptr); struct tm t; localtime_r(&now, &t);
  char when[24]; strftime(when, sizeof(when), "%b %d %H:%M", &t);
  lock();
  updLatest = v;
  updNote = String("Checked ") + when + (isNewer(v, FW_VERSION) ? " - update available" : " - you're up to date");
  unlock();
  return true;
}

volatile bool loopParked = false;     // the display loop has stopped drawing on the canvas
volatile bool parkReq = false;        // asks the display loop to pause for a moment

// A secure connection that checks GitHub's certificates needs about 40 KB in a few
// big pieces, and a display that has been running a while rarely has them. The
// screen canvas is the one big piece we own, so we lend it out for the few seconds
// the connection takes. The panel keeps showing the last picture meanwhile.
bool lendCanvas() {
  if (!canvasOk) return false;
  loopParked = false;
  parkReq = true;
  for (int i = 0; i < 100 && !loopParked; i++) vTaskDelay(pdMS_TO_TICKS(20));
  if (!loopParked) { parkReq = false; return false; }
  canvasOk = false;
  lcd.deleteSprite();
  return true;
}
volatile bool redrawReq = false;
void takeCanvasBack() {
  lcd.setColorDepth(8);
  if (lcd.createSprite(320, 240) == nullptr || !lcd.createPalette()) {
    prefs.putString("lastwhy", "memory (canvas)");
    ESP.restart();                     // a clean start gets the canvas back in one piece
  }
  applyTheme();
  canvasOk = true;
  redrawReq = true;
  parkReq = false;
}
void installUpdate() {
  updPct = 0;
  loopParked = false;
  updState = UPD_RUNNING;
  for (int i = 0; i < 100 && !loopParked; i++) vTaskDelay(pdMS_TO_TICKS(20));
  if (canvasOk) { canvasOk = false; lcd.deleteSprite(); }   // free ~77 KB for the download
  dxClient.stop();                    // free memory for the download
  // find where GitHub really keeps the file, then download it on one fresh connection
  String where; char e[80];
  int code = githubGet(String(UPDATE_BASE) + UPDATE_BIN, where, nullptr, e, sizeof(e));
  t_httpUpdate_return r = HTTP_UPDATE_FAILED;
  if (code == 200) {
    WiFiClientSecure client;
    client.setCACertBundle(CA_BUNDLE, sizeof(CA_BUNDLE));
    client.setTimeout(30);
    httpUpdate.rebootOnUpdate(false);
    httpUpdate.setFollowRedirects(HTTPC_DISABLE_FOLLOW_REDIRECTS);
    httpUpdate.onProgress([](int cur, int total) { if (total > 0) updPct = (int)((int64_t)cur * 100 / total); });
    r = httpUpdate.update(client, where);
  }
  if (r == HTTP_UPDATE_OK) {
    updState = UPD_DONE;
    vTaskDelay(pdMS_TO_TICKS(2500));
    ESP.restart();
  }
  String why = code == 200 ? httpUpdate.getLastErrorString() : String("download link (") + code + (e[0] ? String(": ") + e : String("")) + ")";
  setUpdNote("Update failed: " + why);
  prefs.putString("updfail", why);
  // the canvas was freed; restarting is the cleanest way to get it back in one piece
  vTaskDelay(pdMS_TO_TICKS(3000));
  ESP.restart();
}

// checks 2-10 minutes after startup, then about once an hour; each display picks its own
// random times so thousands of them never ask GitHub at the same moment
void serviceUpdates(uint32_t now) {
  static uint32_t nextCheck = 120000UL + esp_random() % 480000UL;
  if ((int32_t)(now - nextCheck) < 0 && !updCheckRequested && !updInstallRequested) return;
  bool wantInstall = updInstallRequested;
  updCheckRequested = updInstallRequested = false;
  nextCheck = now + 3000000UL + esp_random() % 1200000UL;    // 50 to 70 minutes
  bool lent = lendCanvas();
  bool ok = checkLatestVersion();
  lock(); String latest = updLatest; unlock();
  if (ok && isNewer(latest, FW_VERSION) && (wantInstall || autoUpdate)) installUpdate();   // restarts when done
  if (lent) takeCanvasBack();
  if (!ok) nextCheck = now + 240000UL + esp_random() % 120000UL;   // retry in 4-6 minutes
}

// work out band predictions from the latest solar flux and K index
void computeProp() {
  if (!timeOk()) return;
  lock(); int sfi = solar.sfi.toInt(); int kp = solar.kIdx.toInt(); unlock();
  if (sfi <= 0) return;
  Prop p;
  p.valid = true; p.at = time(nullptr); p.sfi = sfi; p.kp = kp;
  double rla[PR_REGIONS], rlo[PR_REGIONS];
  for (int r = 0; r < PR_REGIONS; r++) { rla[r] = PR_REG[r].lat; rlo[r] = PR_REG[r].lon; }
  rla[0] = SITE_LAT + (SITE_LAT < 80 ? 5.4 : -5.4); rlo[0] = SITE_LON;     // ~600 km away
  prop::Sun sun = prop::sunAt(p.at);
  for (int r = 0; r < PR_REGIONS; r++) {
    prop::PathResult pr = prop::pathMuf(SITE_LAT, SITE_LON, rla[r], rlo[r], sun, sfi, kp);
    p.best[r] = -1;
    for (int b = 0; b < PR_BANDS; b++) {
      p.rate[r][b] = prop::rate(PR_BMHZ[b], pr);
      if (p.rate[r][b] == 2) p.best[r] = b;
    }
    p.until[r] = 0; p.nextBand[r] = -1; p.nextAt[r] = 0;
    if (p.best[r] < 0) {                      // nothing open: when does something open?
      for (int k = 1; k <= 72 && p.nextBand[r] < 0; k++) {
        time_t t = p.at + k * 600;
        prop::PathResult f = prop::pathMuf(SITE_LAT, SITE_LON, rla[r], rlo[r], prop::sunAt(t), sfi, kp);
        for (int b = PR_BANDS - 1; b >= 0; b--)
          if (prop::rate(PR_BMHZ[b], f) == 2) { p.nextBand[r] = b; p.nextAt[r] = t; break; }
      }
    }
    if (p.best[r] >= 0) {                     // step ahead 10 minutes at a time to find when it closes
      for (int k = 1; k <= 72; k++) {
        time_t t = p.at + k * 600;
        prop::PathResult f = prop::pathMuf(SITE_LAT, SITE_LON, rla[r], rlo[r], prop::sunAt(t), sfi, kp);
        if (prop::rate(PR_BMHZ[p.best[r]], f) < 2) { p.until[r] = t; break; }
      }
    }
    vTaskDelay(1);
  }
  lock(); propData = p; unlock();
  bump(P_PROP);
}

// run one download and note how it went, for the Data status box on the settings page
bool track(int i, bool ok) {
  time_t now = time(nullptr);
  if (ok) { feedStats[i].okAt = now; feedStats[i].code = 200; }
  else    { feedStats[i].failAt = now; feedStats[i].code = lastHttpCode; }
  return ok;
}

// a wait of "ms" plus up to 20% more, chosen at random, so displays spread their requests out
uint32_t jitter(uint32_t ms) { return ms + esp_random() % (ms / 5 + 1); }

// If memory gets too chopped up for secure downloads (each needs a block of about 16 KB),
// restart cleanly instead of quietly showing old data. Settings are kept.
void guardMemory() {
  static uint32_t lowSince = 0;
  if (heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) >= 18 * 1024) { lowSince = 0; return; }
  if (lowSince == 0) { lowSince = millis(); return; }
  if (millis() - lowSince > 10UL * 60UL * 1000UL) {
    prefs.putString("lastwhy", "memory cleanup restart");
    ESP.restart();
  }
}

void fetchTask(void*) {
  const uint32_t MIN = 60000UL;
  // next time each feed is due; 0 = fetch now
  uint32_t nHam = 0, nScale = 0, nXray = 0, nPota = 0, nWx = 0, nTle = 0, tPass = 0, tIss = 0, tAstro = 0, tWifi = 0;
  uint32_t lastPotaOk = 0;
  auto due = [](uint32_t next) { return next == 0 || (int32_t)(millis() - next) >= 0; };
  for (;;) {
    uint32_t now = millis();
    if (WiFi.status() != WL_CONNECTED) {
      if (now - tWifi > 30000) { tWifi = now; WiFi.reconnect(); }
      vTaskDelay(pdMS_TO_TICKS(500));
      continue;
    }
    // on success wait the full interval; on failure try again sooner
    // N0NBH's solar data changes every few hours, so once an hour is plenty
    if (due(nHam))   { lastHttpCode = -1; bool ok = track(0, fetchHamqsl()); lastHamqslOk = ok; nHam = millis() + (ok ? jitter(60 * MIN) : jitter(10 * MIN)); bump(P_MAIN); }
    if (due(nScale)) { nScale = millis() + (track(1, (lastHttpCode = -1, fetchScales())) ? jitter(15 * MIN) : jitter(5 * MIN)); }
    if (due(nXray))  { nXray  = millis() + (track(2, (lastHttpCode = -1, fetchXray())) ? jitter(10 * MIN) : jitter(5 * MIN)); }
    if (due(nWx))    { nWx    = millis() + (track(4, (lastHttpCode = -1, fetchWeather())) ? jitter(30 * MIN) : jitter(10 * MIN)); }
    if (due(nTle)) {
      // CelesTrak refuses (403/429) anyone asking more than about every 2 hours; wait it out
      // rather than retrying, so a display never ends up on its blocked list
      bool ok = track(5, (lastHttpCode = -1, fetchTle()));
      bool refused = lastHttpCode == 403 || lastHttpCode == 429;
      nTle = millis() + (ok ? jitter(720 * MIN) : refused ? jitter(130 * MIN) : jitter(30 * MIN));
      tPass = 0;
    }
    // POTA: every 2 minutes while the POTA page is on screen, every 15 minutes otherwise
    bool potaOpen = (page == P_POTA);
    if (potaOpen && lastPotaOk && millis() - lastPotaOk > 2 * MIN && !due(nPota) && nPota - millis() > 2 * MIN) nPota = millis();
    if (due(nPota)) {
      lastHttpCode = -1;
      bool ok = track(3, fetchPota());
      if (ok) lastPotaOk = millis();
      bool watching = watchList.length() && (alertMask & 1);
      nPota = millis() + (ok ? (potaOpen ? jitter(2 * MIN) : (watching ? jitter(5 * MIN) : jitter(15 * MIN))) : jitter(2 * MIN));
    }
    if (timeOk()) {
      if (tPass == 0 || now - tPass > 10 * MIN) { computePasses(); tPass = millis(); }
      if (now - tIss > 10000)                   { computeIss(); tIss = now; bump(P_SATS); }
      if (tAstro == 0 || now - tAstro > 10 * MIN) { computeAstro(); tAstro = millis(); }
      static uint32_t tProp = 0;
      if (lastHamqslOk && (tProp == 0 || now - tProp > 5 * MIN)) { computeProp(); tProp = millis(); }
    }
    serviceCluster();
    serviceUpdates(millis());
    guardMemory();
    fetchLoops++;
    vTaskDelay(pdMS_TO_TICKS(50));
  }
}

// =================================================================
//                              DRAWING
// =================================================================

void setFont(const lgfx::IFont* f, uint16_t fg, uint16_t bg, lgfx::textdatum_t d) {
  lcd.setFont(f);
  lcd.setTextColor(fg, bg);
  lcd.setTextDatum(d);
}
#define D_TL lgfx::textdatum_t::top_left
#define D_TC lgfx::textdatum_t::top_center
#define D_TR lgfx::textdatum_t::top_right
#define D_ML lgfx::textdatum_t::middle_left
#define D_MC lgfx::textdatum_t::middle_center
#define D_MR lgfx::textdatum_t::middle_right

void drawHeaderClock() {
  if (page == P_MAIN) return;
  char buf[10] = "--:--Z";
  if (timeOk()) {
    time_t now = time(nullptr); struct tm u; gmtime_r(&now, &u);
    strftime(buf, sizeof(buf), "%H:%MZ", &u);
  }
  markDirty(176, 2, 54, 18);
  lcd.fillRect(176, 2, 54, 18, C_HEADER);
  setFont(&fonts::Font2, C_WHITE, C_HEADER, D_MR);
  lcd.drawString(buf, 228, 11);
}

void drawHeader() {
  markDirty();
  lcd.fillRect(0, 0, 320, 22, C_HEADER);
  setFont(&fonts::Font2, C_WHITE, C_HEADER, D_ML);
  lcd.drawString(String(CALLSIGN) + "  " + PAGE_TITLES[page], 6, 11);
  // page dots
  for (int i = 0; i < NUM_PAGES; i++) {
    int x = 241 + i * 8;
    if (i == page) lcd.fillCircle(x, 11, 3, C_WHITE);
    else lcd.drawCircle(x, 11, 2, C_DOT);
  }
  // Wi-Fi dot
  bool up = WiFi.status() == WL_CONNECTED;
  lcd.fillRect(232, 8, 4, 7, up ? C_GREEN : C_RED);
  drawHeaderClock();
}

// ---------- sending the canvas to the screen ----------
// send what changed on the canvas to the screen (only the changed area, to keep it smooth)
void present() {
  bool full = dirtyX0 == 320 || slideDir || (dirtyX1 - dirtyX0) * (dirtyY1 - dirtyY0) > 320 * 120;
  int x0 = dirtyX0, y0 = dirtyY0, x1 = dirtyX1, y1 = dirtyY1;
  canvasDirty = false;
  dirtyX0 = 320; dirtyY0 = 240; dirtyX1 = 0; dirtyY1 = 0;
  if (!canvasOk) return;
  if (slideDir) {
    static const int16_t STEPS[] = {232, 164, 110, 68, 36, 14, 3};
    for (int16_t off : STEPS) { lcd.pushSprite(slideDir * off, 0); delay(4); }
    slideDir = 0;
  }
  if (full) { lcd.pushSprite(0, 0); return; }
  hw.setClipRect(x0, y0, x1 - x0, y1 - y0);
  lcd.pushSprite(0, 0);
  hw.clearClipRect();
}

void clearBody() { lcd.fillRect(0, 22, 320, 218, C_BG); markDirty(); }

void footer(const String& txt, uint16_t col = C_DIM) {
  markDirty();
  lcd.fillRect(0, 229, 320, 11, C_BG);
  setFont(&fonts::Font0, col, C_BG, D_TL);
  lcd.drawString(txt, 6, 230);
}

// ---------- page 1: main ----------
void drawClocks() {
  struct tm utc, loc;
  time_t now = time(nullptr);
  char u[12] = "--:--:--", l[12] = "--:--:--";
  if (timeOk()) {
    gmtime_r(&now, &utc); localtime_r(&now, &loc);
    strftime(u, sizeof(u), "%H:%M:%S", &utc);
    strftime(l, sizeof(l), "%H:%M:%S", &loc);
  }
  const char* vals[2] = {u, l};
  const uint16_t cols[2] = {C_CYAN, C_WHITE};
  markDirty(10, 37, 300, 28);
  for (int i = 0; i < 2; i++) {
    int x = i == 0 ? 10 : 170;
    lcd.fillRect(x, 37, 140, 28, C_BG);
    setFont(&fonts::Font4, cols[i], C_BG, D_MC);
    lcd.drawString(vals[i], x + 70, 51);
  }
}

// half-circle gauge: frac 0..1 fills the arc from left to right
void drawGauge(int x, int y, int w, int h, const char* label, const String& value, float frac, uint16_t color, const char* word) {
  lcd.fillRoundRect(x, y, w, h, 6, C_PANEL);
  int cx = x + w / 2, cy = y + h - 5, r1 = 40, r0 = 32;
  lcd.fillArc(cx, cy, r0, r1, 180, 360, C_LINE);
  if (value.length()) {
    if (frac < 0.03f) frac = 0.03f;
    if (frac > 1) frac = 1;
    lcd.fillArc(cx, cy, r0, r1, 180, 180 + frac * 180, color);
  }
  setFont(&fonts::Font0, C_GREY, C_PANEL, D_TL);
  lcd.drawString(label, x + 6, y + 4);
  setFont(&fonts::Font0, color, C_PANEL, D_TR);
  lcd.drawString(word, x + w - 6, y + 4);
  setFont(&fonts::Font4, value.length() ? color : C_GREY, C_PANEL, D_MC);
  lcd.drawString(value.length() ? value : String("--"), cx, cy - 13);
}

void drawTile(int x, int y, int w, int h, const char* label, const String& value, uint16_t color) {
  lcd.fillRoundRect(x, y, w, h, 6, C_PANEL);
  setFont(&fonts::Font0, C_GREY, C_PANEL, D_TC);
  lcd.drawString(label, x + w / 2, y + 5);
  bool small = value.length() > 4 || w < 56;
  setFont(small ? &fonts::Font2 : &fonts::Font4, color, C_PANEL, D_MC);
  lcd.drawString(value.length() ? value : String("--"), x + w / 2, y + h / 2 + 6);
}

void drawMain() {
  setFont(&fonts::Font0, C_GREY, C_BG, D_TC);
  lcd.drawString("UTC", 80, 26);
  lcd.drawString(LOCAL_NAME, 240, 26);
  drawClocks();

  lock();
  Solar s = solar;
  unlock();
  // two half-circle gauges, then a small box with the other three numbers
  int sfi = s.sfi.toInt(), k = s.kIdx.toInt();
  const char* sfiWord = !s.sfi.length() ? "" : (sfi < 90 ? "POOR" : (sfi < 150 ? "FAIR" : "GOOD"));
  const char* kWord = !s.kIdx.length() ? "" : (k <= 2 ? "QUIET" : (k == 3 ? "UNSETTLED" : (k == 4 ? "ACTIVE" : "STORM")));
  drawGauge(4, 69, 100, 52, "SFI", s.sfi, (sfi - 60) / 190.0f, sfiColor(s.sfi), sfiWord);
  drawGauge(108, 69, 100, 52, "K", s.kIdx, k / 9.0f, kColor(s.kIdx), kWord);
  lcd.fillRoundRect(212, 69, 104, 52, 6, C_PANEL);
  const char* labels[3] = {"SSN", "A-INDEX", "X-RAY"};
  const String* vals[3] = {&s.ssn, &s.aIdx, &s.xray};
  const uint16_t cols[3] = {C_WHITE, aColor(s.aIdx), xrayColor(s.xray)};
  for (int i = 0; i < 3; i++) {
    int y = 72 + i * 16;
    setFont(&fonts::Font0, C_GREY, C_PANEL, D_ML);
    lcd.drawString(labels[i], 220, y + 7);
    setFont(&fonts::Font2, cols[i], C_PANEL, D_MR);
    lcd.drawString(vals[i]->length() ? *vals[i] : String("--"), 308, y + 7);
  }

  static const char* BANDS[4] = {"80m-40m", "30m-20m", "17m-15m", "12m-10m"};
  const int top = 125;
  lcd.fillRoundRect(4, top, 312, 86, 6, C_PANEL);
  setFont(&fonts::Font2, C_GREY, C_PANEL, D_TL);
  lcd.drawString("HF BAND", 14, top + 3);
  lcd.setTextDatum(D_TC);
  lcd.drawString("DAY", 175, top + 3);
  lcd.drawString("NIGHT", 265, top + 3);
  lcd.drawFastHLine(10, top + 20, 300, C_BG);
  for (int i = 0; i < 4; i++) {
    int y = top + 23 + i * 15;
    setFont(&fonts::Font2, C_WHITE, C_PANEL, D_TL);
    lcd.drawString(BANDS[i], 14, y);
    String d = s.day[i].length() ? s.day[i] : String("--");
    String n = s.night[i].length() ? s.night[i] : String("--");
    setFont(&fonts::Font2, condColor(d), C_PANEL, D_TC);
    lcd.drawString(d, 175, y);
    lcd.setTextColor(condColor(n), C_PANEL);
    lcd.drawString(n, 265, y);
  }
  setFont(&fonts::Font0, C_WHITE, C_BG, D_TL);
  String line = "Geomag: " + (s.geomag.length() ? s.geomag : String("--")) +
                "   Noise: " + (s.noise.length() ? s.noise : String("--")) +
                "   Wind: " + (s.wind.length() ? s.wind + " km/s" : String("--"));
  lcd.fillRect(0, 214, 320, 12, C_BG);
  lcd.drawString(line, 6, 216);
  uint32_t crashes = prefs.getUInt("crashes", 0);
  if (crashes) footer("Crashes since update: " + String(crashes) + "  last: " + prefs.getString("lastwhy", ""), C_ORANGE);
  else if (lastHamqslOk && s.valid) footer("N0NBH hamqsl.com  upd " + s.updated);
  else if (s.valid) footer("Data update failed - retrying", C_ORANGE);
  else footer("Getting solar data...", C_GREY);
}

// ---------- page 2: space weather ----------
void drawSpace() {
  lock(); Solar s = solar; Scales sc = scales; Xray xr = xray; unlock();

  const char* names[3] = {"RADIO BLACKOUT", "SOLAR RADIATION", "GEOMAG STORM"};
  String vals[3]  = {sc.r, sc.s, sc.g};
  String texts[3] = {sc.rText, sc.sText, sc.gText};
  const char letters[3] = {'R', 'S', 'G'};
  for (int i = 0; i < 3; i++) {
    int x = 4 + i * 105, w = 102;
    lcd.fillRoundRect(x, 26, w, 44, 6, C_PANEL);
    setFont(&fonts::Font0, C_GREY, C_PANEL, D_TC);
    lcd.drawString(names[i], x + w / 2, 30);
    String v = (vals[i].length() && vals[i] != "null") ? String(letters[i]) + vals[i] : String(letters[i]) + "-";
    setFont(&fonts::Font4, scaleColor(vals[i]), C_PANEL, D_MC);
    lcd.drawString(sc.valid ? v : String("--"), x + w / 2, 55);
  }

  drawTile(4,   74, 60, 42, "WIND",   s.wind, C_WHITE);
  float bz = s.bz.toFloat();
  drawTile(67,  74, 60, 42, "BZ nT",  s.bz, !s.bz.length() ? C_GREY : (bz <= -10 ? C_RED : (bz <= -5 ? C_YELLOW : C_GREEN)));
  drawTile(130, 74, 60, 42, "PROTON", s.proton, C_WHITE);
  drawTile(193, 74, 60, 42, "K-IDX",  s.kIdx, kColor(s.kIdx));
  drawTile(256, 74, 60, 42, "AURORA", s.aurora, C_WHITE);

  // X-ray graph: 1e-8 (A) .. 1e-3 on a log scale
  const int gx = 24, gy = 122, gw = 290, gh = 98;
  lcd.fillRect(gx, gy, gw, gh, C_PANEL);
  const char* cls[5] = {"A", "B", "C", "M", "X"};
  const uint16_t clsCol[5] = {C_DIM, C_GREY, C_GREEN, C_YELLOW, C_RED};
  for (int k = 0; k < 5; k++) {
    int y = gy + gh - (int)((k + 1) * gh / 5.0);
    lcd.drawFastHLine(gx, y, gw, C_LINE);
    setFont(&fonts::Font0, clsCol[k], C_BG, D_MR);
    lcd.drawString(cls[k], gx - 6, y + gh / 10);
  }
  if (xr.valid) {
    int prevY = -1, prevX = 0;
    for (int i = 0; i < XR_BUCKETS; i++) {
      float f = xr.flux[i];
      if (f <= 0) { prevY = -1; continue; }
      float lg = log10f(f);              // -8 .. -3
      float frac = (lg + 8.0f) / 5.0f;
      if (frac < 0) frac = 0;
      if (frac > 1) frac = 1;
      int y = gy + gh - 1 - (int)(frac * (gh - 2));
      int x = gx + i * gw / XR_BUCKETS;
      uint16_t col = lg >= -4 ? C_RED : (lg >= -5 ? C_YELLOW : (lg >= -6 ? C_GREEN : C_CYAN));
      if (prevY >= 0) lcd.drawLine(prevX, prevY, x, y, col);
      else lcd.drawPixel(x, y, col);
      prevY = y; prevX = x;
    }
  } else {
    setFont(&fonts::Font2, C_GREY, C_PANEL, D_MC);
    lcd.drawString("Loading X-ray data...", gx + gw / 2, gy + gh / 2);
  }
  footer("GOES X-ray 0.1-0.8nm, last 6 h   NOAA SWPC + N0NBH");
}

// ---------- page 3: gray line map ----------
const int MAP_Y = 22, MAP_W = 320, MAP_H = 160;

inline bool isLand(int x, int y) {
  uint8_t b = pgm_read_byte(&LANDMASK[y * (MAP_W / 8) + (x >> 3)]);
  return b & (0x80 >> (x & 7));
}

void drawMap() {
  time_t now = time(nullptr);
  double jd = astro::julian(now);
  double sLat, sLon, mLat, mLon;
  astro::subPoint(astro::sunPos(jd), jd, sLat, sLon);
  astro::subPoint(astro::moonPos(jd), jd, mLat, mLon);
  double sd = sin(sLat * astro::D2R), cd = cos(sLat * astro::D2R);
  static float cosH[MAP_W];
  for (int x = 0; x < MAP_W; x++) {
    double lon = -180.0 + (x + 0.5) * 360.0 / MAP_W;
    cosH[x] = cos((lon - sLon) * astro::D2R);
  }
  // colors: [sea, land] for day, civil twilight (gray line), nautical, night
  const uint16_t sea[4]  = {C_SEA0, C_SEA1, C_SEA2, C_SEA3};
  const uint16_t land[4] = {C_LAND0, C_LAND1, C_LAND2, C_LAND3};
  const float T0 = 0.0f, T6 = -0.104528f, T12 = -0.207912f;   // sin(0), sin(-6), sin(-12)

  lcd.startWrite();
  for (int y = 0; y < MAP_H; y++) {
    double lat = 90.0 - (y + 0.5) * 180.0 / MAP_H;
    float sl = sin(lat * astro::D2R), cl = cos(lat * astro::D2R);
    float a = sl * sd, b = cl * cd;
    int runStart = 0; uint16_t runCol = 0;
    for (int x = 0; x <= MAP_W; x++) {
      uint16_t col = runCol;
      if (x < MAP_W) {
        float e = a + b * cosH[x];
        int z = e > T0 ? 0 : (e > T6 ? 1 : (e > T12 ? 2 : 3));
        col = isLand(x, y) ? land[z] : sea[z];
      }
      if (x == 0) { runCol = col; continue; }
      if (x == MAP_W || col != runCol) {
        lcd.drawFastHLine(runStart, MAP_Y + y, x - runStart, runCol);
        runStart = x; runCol = col;
      }
    }
  }
  lcd.endWrite();

  auto px = [](double lon) { return (int)((lon + 180.0) / 360.0 * MAP_W); };
  auto py = [](double lat) { return MAP_Y + (int)((90.0 - lat) / 180.0 * MAP_H); };
  // moon, sun, and home
  lcd.fillCircle(px(mLon), py(mLat), 4, C_MOONTXT);
  lcd.drawCircle(px(mLon), py(mLat), 4, C_BG);
  lcd.fillCircle(px(sLon), py(sLat), 6, C_YELLOW);
  lcd.drawCircle(px(sLon), py(sLat), 6, C_ORANGE);
  int hx = px(SITE_LON), hy = py(SITE_LAT);
  lcd.fillCircle(hx, hy, 3, C_RED);
  lcd.drawCircle(hx, hy, 4, C_WHITE);

  lcd.fillRect(0, MAP_Y + MAP_H, 320, 240 - MAP_Y - MAP_H, C_BG);
  char buf[64];
  snprintf(buf, sizeof(buf), "Sun over %.0f%c %.0f%c    Moon over %.0f%c %.0f%c",
           fabs(sLat), sLat >= 0 ? 'N' : 'S', fabs(sLon), sLon >= 0 ? 'E' : 'W',
           fabs(mLat), mLat >= 0 ? 'N' : 'S', fabs(mLon), mLon >= 0 ? 'E' : 'W');
  setFont(&fonts::Font0, C_WHITE, C_BG, D_TL);
  lcd.drawString(buf, 6, 188);

  lock(); Astro a = astroData; unlock();
  String gl = "Gray line here: dawn " + fmtLocal(a.civDawn, false) + "-" + fmtLocal(a.sunRise, false) +
              "  dusk " + fmtLocal(a.sunSet, false) + "-" + fmtLocal(a.civDusk, false);
  setFont(&fonts::Font0, C_CYAN, C_BG, D_TL);
  lcd.drawString(a.valid ? gl : String("Gray line times: calculating..."), 6, 201);

  // legend
  const char* lab[4] = {"Day", "Gray line", "Twilight", "Night"};
  int x = 6;
  for (int i = 0; i < 4; i++) {
    lcd.fillRect(x, 214, 10, 9, land[i]);
    setFont(&fonts::Font0, C_GREY, C_BG, D_TL);
    lcd.drawString(lab[i], x + 14, 215);
    x += 14 + lcd.textWidth(lab[i]) + 8;
  }
  lcd.fillCircle(x + 4, 218, 3, C_RED);
  lcd.drawString(GRID, x + 12, 215);
  footer("Map refreshes every 5 minutes");
}

// ---------- page 4: POTA ----------
static const char* POTA_BANDS[6] = {"ALL", "80", "40", "20", "15", "10"};
static const char* POTA_MODES[4] = {"ALL MODES", "SSB", "CW", "DATA"};
int potaBand = 0, potaMode = 0, potaScroll = 0;
const int POTA_ROWS = 8, POTA_ROW_H = 20, POTA_LIST_Y = 62;
const int POTA_ARROW_X = 286;

int bandOf(const char* freqKhz) {
  float f = atof(freqKhz);
  if (f >= 3500 && f <= 4000) return 1;
  if (f >= 7000 && f <= 7300) return 2;
  if (f >= 14000 && f <= 14350) return 3;
  if (f >= 21000 && f <= 21450) return 4;
  if (f >= 28000 && f <= 29700) return 5;
  return 0;
}

bool modeMatches(const char* m) {
  if (potaMode == 0) return true;
  String u = m; u.toUpperCase();
  if (potaMode == 1) return u == "SSB" || u == "USB" || u == "LSB" || u == "PHONE";
  if (potaMode == 2) return u == "CW";
  return u == "FT8" || u == "FT4" || u == "DATA" || u == "RTTY" || u == "PSK31" || u == "JS8";
}

void drawPotaChips() {
  lcd.fillRect(0, 22, 320, 24, C_BG);
  for (int i = 0; i < 6; i++) {
    int x = 4 + i * 40, w = 36;
    bool on = potaBand == i;
    lcd.fillRoundRect(x, 24, w, 20, 5, on ? C_HEADER : C_PANEL);
    setFont(&fonts::Font2, on ? C_WHITE : C_GREY, on ? C_HEADER : C_PANEL, D_MC);
    lcd.drawString(POTA_BANDS[i], x + w / 2, 34);
  }
  bool on = potaMode != 0;
  lcd.fillRoundRect(246, 24, 70, 20, 5, on ? C_ORANGE : C_PANEL);
  setFont(&fonts::Font2, on ? C_BG : C_GREY, on ? C_ORANGE : C_PANEL, D_MC);
  lcd.drawString(potaMode == 0 ? "MODE" : POTA_MODES[potaMode], 281, 34);
}

void drawPota() {
  static Pota p;                       // static: too big for the loop stack
  lock(); p = pota; unlock();
  // filter
  static int idx[POTA_MAX];
  int n = 0;
  for (int i = 0; i < p.n; i++) {
    if (potaBand && bandOf(p.s[i].freq) != potaBand) continue;
    if (!modeMatches(p.s[i].mode)) continue;
    idx[n++] = i;
  }
  int maxScroll = n > POTA_ROWS ? n - POTA_ROWS : 0;
  if (potaScroll > maxScroll) potaScroll = maxScroll;
  if (potaScroll < 0) potaScroll = 0;

  drawPotaChips();
  const int cols[5] = {6, 44, 130, 184, 220};
  const char* heads[5] = {"UTC", "ACTIVATOR", "FREQ", "MODE", "PARK"};
  lcd.fillRect(0, 46, 320, 183, C_BG);
  setFont(&fonts::Font0, C_GREY, C_BG, D_TL);
  for (int i = 0; i < 5; i++) lcd.drawString(heads[i], cols[i], 49);
  lcd.drawFastHLine(4, 59, POTA_ARROW_X - 8, C_LINE);

  if (!p.valid || n == 0) {
    setFont(&fonts::Font2, C_GREY, C_BG, D_MC);
    lcd.drawString(!p.valid ? "Loading POTA spots..." : "No spots match this filter", 142, 140);
  }
  for (int r = 0; r < POTA_ROWS && potaScroll + r < n; r++) {
    PotaSpot& s = p.s[idx[potaScroll + r]];
    int y = POTA_LIST_Y + 2 + r * POTA_ROW_H;
    uint16_t bg = (r % 2) ? C_PANEL : C_BG;
    if (r % 2) lcd.fillRect(2, y - 2, POTA_ARROW_X - 6, POTA_ROW_H, C_PANEL);
    setFont(&fonts::Font2, C_GREY, bg, D_TL);   lcd.drawString(s.time, cols[0], y);
    setFont(&fonts::Font2, C_CYAN, bg, D_TL);   lcd.drawString(s.act, cols[1], y);
    setFont(&fonts::Font2, C_WHITE, bg, D_TL);  lcd.drawString(s.freq, cols[2], y);
    String m = s.mode; if (m.length() > 4) m = m.substring(0, 4);
    setFont(&fonts::Font2, C_YELLOW, bg, D_TL); lcd.drawString(m, cols[3], y);
    setFont(&fonts::Font2, C_GREEN, bg, D_TL);  lcd.drawString(s.ref, cols[4], y);
  }

  // scroll arrows on the right edge
  const int ax = POTA_ARROW_X, aw = 32, top = POTA_LIST_Y, h = POTA_ROWS * POTA_ROW_H;
  bool canUp = potaScroll > 0, canDn = potaScroll < maxScroll;
  lcd.fillRoundRect(ax, top, aw, h / 2 - 2, 5, C_PANEL);
  lcd.fillRoundRect(ax, top + h / 2 + 2, aw, h / 2 - 2, 5, C_PANEL);
  int cx = ax + aw / 2, uy = top + h / 4, dy = top + 3 * h / 4;
  lcd.fillTriangle(cx - 9, uy + 6, cx + 9, uy + 6, cx, uy - 8, canUp ? C_WHITE : C_LINE);
  lcd.fillTriangle(cx - 9, dy - 6, cx + 9, dy - 6, cx, dy + 8, canDn ? C_WHITE : C_LINE);

  String f = String(POTA_BANDS[potaBand]) + (potaBand ? "m" : " bands") + ", " + POTA_MODES[potaMode];
  if (n) f += "   " + String(potaScroll + 1) + "-" + String(min(n, potaScroll + POTA_ROWS)) + " of " + String(n);
  footer(f + "   api.pota.app");
}

// returns true if the touch was handled by the POTA page controls
bool potaTouch(int x, int y, int dy, bool isSwipeV) {
  if (isSwipeV) {
    potaScroll += dy < 0 ? POTA_ROWS - 1 : -(POTA_ROWS - 1);   // swipe up = later rows
    clearBody(); drawPota();
    return true;
  }
  if (y >= 22 && y < 46) {               // chip bar
    if (x >= 246) potaMode = (potaMode + 1) % 4;
    else {
      int i = (x - 4) / 40;
      if (i < 0) i = 0;
      if (i > 5) i = 5;
      potaBand = i;
    }
    potaScroll = 0;
    prefs.putUChar("potaBand", potaBand);
    prefs.putUChar("potaMode", potaMode);
    clearBody(); drawPota();
    return true;
  }
  if (x >= POTA_ARROW_X - 4 && y >= POTA_LIST_Y) {   // arrows
    potaScroll += (y < POTA_LIST_Y + POTA_ROWS * POTA_ROW_H / 2) ? -(POTA_ROWS - 1) : (POTA_ROWS - 1);
    clearBody(); drawPota();
    return true;
  }
  return false;
}

// ---------- page 5: DX cluster ----------
void drawDx() {
  lock(); Dx d = dxc; unlock();
  const int cols[5] = {6, 44, 128, 196, 262};
  const char* heads[5] = {"UTC", "DX", "FREQ", "SPOTTER", ""};
  setFont(&fonts::Font0, C_GREY, C_BG, D_TL);
  for (int i = 0; i < 4; i++) lcd.drawString(heads[i], cols[i], 27);
  lcd.drawFastHLine(4, 37, 312, C_LINE);
  if (d.n == 0) {
    setFont(&fonts::Font2, C_GREY, C_BG, D_MC);
    lcd.drawString(d.connected ? "Connected, waiting for spots..." : "Connecting to DX cluster...", 160, 120);
  }
  for (int i = 0; i < d.n; i++) {
    int y = 41 + i * 20;
    if (i % 2) lcd.fillRect(2, y - 1, 316, 20, C_PANEL);
    uint16_t bg = (i % 2) ? C_PANEL : C_BG;
    DxSpot& s = d.s[i];
    setFont(&fonts::Font2, C_GREY, bg, D_TL);   lcd.drawString(s.time, cols[0], y);
    setFont(&fonts::Font2, C_CYAN, bg, D_TL);   lcd.drawString(s.dx, cols[1], y);
    setFont(&fonts::Font2, C_WHITE, bg, D_TL);  lcd.drawString(s.freq, cols[2], y);
    setFont(&fonts::Font0, C_GREY, bg, D_TL);   lcd.drawString(s.de, cols[3], y + 1);
    setFont(&fonts::Font0, C_DIM, bg, D_TL);
    String note = s.note; if (note.length() > 9) note = note.substring(0, 9);
    lcd.drawString(note, cols[4], y + 1);
    setFont(&fonts::Font0, C_DIM, bg, D_TL);
  }
  footer(d.connected ? String("Live from ") + d.host + " as " + CALLSIGN : String("Connecting to DX cluster... (retries every minute)"),
         d.connected ? C_DIM : C_ORANGE);
}

// ---------- page 6: VHF ----------
void drawVhf() {
  lock(); Solar s = solar; unlock();
  struct Row { const char* label; String val; };
  Row rows[5] = {
    {"Aurora (VHF), N. hemisphere", s.vhfAurora},
    {"E-skip, North America",       s.esNA},
    {"E-skip, Europe",              s.esEU},
    {"E-skip, Europe 6 m",          s.esEU6},
    {"E-skip, Europe 4 m",          s.esEU4},
  };
  lcd.fillRoundRect(4, 26, 312, 112, 6, C_PANEL);
  for (int i = 0; i < 5; i++) {
    int y = 32 + i * 21;
    setFont(&fonts::Font2, C_WHITE, C_PANEL, D_TL);
    lcd.drawString(rows[i].label, 12, y);
    String v = rows[i].val.length() ? rows[i].val : String("--");
    setFont(&fonts::Font2, vhfColor(rows[i].val), C_PANEL, D_TR);
    lcd.drawString(v, 308, y);
  }
  drawTile(4,   144, 75, 48, "AURORA LVL", s.aurora, C_WHITE);
  drawTile(83,  144, 75, 48, "AUR LAT", s.latdeg, C_WHITE);
  float bz = s.bz.toFloat();
  drawTile(162, 144, 75, 48, "BZ nT", s.bz, !s.bz.length() ? C_GREY : (bz <= -10 ? C_RED : (bz <= -5 ? C_YELLOW : C_GREEN)));
  drawTile(241, 144, 75, 48, "MUF", s.muf, C_WHITE);
  setFont(&fonts::Font0, C_GREY, C_BG, D_TL);
  lcd.drawString("Strong negative Bz and high K favor VHF aurora.", 6, 200);
  lcd.drawString("Green = open or active, red = closed.", 6, 212);
  footer("N0NBH hamqsl.com calculated VHF conditions");
}

// ---------- page 7: sun and moon ----------
const char* phaseName(double e) {
  if (e < 22.5 || e >= 337.5) return "New moon";
  if (e < 67.5)  return "Waxing crescent";
  if (e < 112.5) return "First quarter";
  if (e < 157.5) return "Waxing gibbous";
  if (e < 202.5) return "Full moon";
  if (e < 247.5) return "Waning gibbous";
  if (e < 292.5) return "Last quarter";
  return "Waning crescent";
}

void drawMoonIcon(int cx, int cy, int r, double elong) {
  // lit part drawn row by row: terminator x = r * cos(phase angle)
  lcd.fillCircle(cx, cy, r, C_MOONDARK);
  double k = cos(elong * astro::D2R);   // +1 new, -1 full
  bool waxing = elong < 180.0;
  for (int dy = -r; dy <= r; dy++) {
    int half = (int)sqrt((double)(r * r - dy * dy));
    int term = (int)(k * half);
    int x0, x1;
    if (waxing) { x0 = term; x1 = half; }        // lit on the right
    else        { x0 = -half; x1 = -term; }      // lit on the left
    if (x1 > x0) lcd.drawFastHLine(cx + x0, cy + dy, x1 - x0, C_MOONLIT);
  }
  lcd.drawCircle(cx, cy, r, C_GREY);
}

void sunMoonRow(int x, int y, const char* label, const String& val, uint16_t bg) {
  setFont(&fonts::Font2, C_GREY, bg, D_TL);
  lcd.drawString(label, x, y);
  setFont(&fonts::Font2, C_WHITE, bg, D_TR);
  lcd.drawString(val, x + 142, y);
}

void drawSunMoon() {
  lock(); Astro a = astroData; unlock();
  lcd.fillRoundRect(4, 26, 154, 196, 6, C_PANEL);
  lcd.fillRoundRect(162, 26, 154, 196, 6, C_PANEL);
  setFont(&fonts::Font2, C_YELLOW, C_PANEL, D_TL);
  lcd.drawString("SUN", 12, 31);
  setFont(&fonts::Font2, C_MOONTXT, C_PANEL, D_TL);
  lcd.drawString("MOON", 170, 31);
  if (!a.valid) {
    setFont(&fonts::Font2, C_GREY, C_PANEL, D_MC);
    lcd.drawString("Calculating...", 160, 120);
    footer("Waiting for time sync");
    return;
  }
  char buf[24];
  int y = 54;
  sunMoonRow(10, y, "Civil dawn", fmtLocal(a.civDawn, false), C_PANEL); y += 20;
  sunMoonRow(10, y, "Sunrise", fmtLocal(a.sunRise, false), C_PANEL); y += 20;
  sunMoonRow(10, y, "Solar noon", fmtLocal(a.sunNoon, false), C_PANEL); y += 20;
  sunMoonRow(10, y, "Sunset", fmtLocal(a.sunSet, false), C_PANEL); y += 20;
  sunMoonRow(10, y, "Civil dusk", fmtLocal(a.civDusk, false), C_PANEL); y += 20;
  snprintf(buf, sizeof(buf), "%.0f", a.sunAz);  sunMoonRow(10, y, "Azimuth", buf, C_PANEL); y += 20;
  snprintf(buf, sizeof(buf), "%.0f", a.sunEl);  sunMoonRow(10, y, "Elevation", buf, C_PANEL);

  drawMoonIcon(290, 40, 11, a.moonElong);
  setFont(&fonts::Font0, C_WHITE, C_PANEL, D_TL);
  lcd.drawString(phaseName(a.moonElong), 170, 50);
  y = 64;
  snprintf(buf, sizeof(buf), "%.0f%%", a.moonIllum * 100); sunMoonRow(168, y, "Lit", buf, C_PANEL); y += 20;
  snprintf(buf, sizeof(buf), "%.1f d", a.moonElong / 360.0 * 29.53); sunMoonRow(168, y, "Age", buf, C_PANEL); y += 20;
  sunMoonRow(168, y, "Moonrise", fmtLocal(a.moonRise, false), C_PANEL); y += 20;
  sunMoonRow(168, y, "Moonset", fmtLocal(a.moonSet, false), C_PANEL); y += 20;
  snprintf(buf, sizeof(buf), "%.0f", a.moonAz); sunMoonRow(168, y, "Azimuth", buf, C_PANEL); y += 20;
  snprintf(buf, sizeof(buf), "%.0f", a.moonEl); sunMoonRow(168, y, "Elevation", buf, C_PANEL); y += 20;
  snprintf(buf, sizeof(buf), "%.0f km", a.moonDist); sunMoonRow(168, y, "Distance", buf, C_PANEL);
  lcd.fillRect(168, 204, 142, 12, C_PANEL);
  setFont(&fonts::Font0, a.moonEl > 0 ? C_GREEN : C_GREY, C_PANEL, D_TL);
  lcd.drawString(a.moonEl > 0 ? "EME: moon is up" : "EME: moon is down", 170, 207);
  footer(String(GRID) + "  local times  -  moon position approx +/-0.3 deg");
}

// ---------- page 8: weather ----------
void drawWeather() {
  lock(); Wx w = wx; unlock();
  if (!w.valid) {
    setFont(&fonts::Font2, C_GREY, C_BG, D_MC);
    lcd.drawString("Loading weather...", 160, 120);
    footer("Open-Meteo.com");
    return;
  }
  char buf[32];
  lcd.fillRoundRect(4, 26, 312, 92, 6, C_PANEL);
  snprintf(buf, sizeof(buf), "%.0f", w.temp);
  setFont(&fonts::Font7, C_WHITE, C_PANEL, D_TL);
  lcd.drawString(buf, 14, 36);
  int tw = lcd.textWidth(buf);
  lcd.drawCircle(20 + tw, 40, 3, C_WHITE);
  setFont(&fonts::Font4, C_WHITE, C_PANEL, D_TL);
  lcd.drawString(metric ? "C" : "F", 26 + tw, 36);
  setFont(&fonts::Font2, C_CYAN, C_PANEL, D_TL);
  lcd.drawString(wmoText(w.code), 14, 92);

  int x = 170, y = 34;
  setFont(&fonts::Font2, C_GREY, C_PANEL, D_TL);
  lcd.drawString("Feels like", x, y);
  lcd.drawString("Humidity", x, y + 20);
  lcd.drawString("Wind", x, y + 40);
  lcd.drawString("Pressure", x, y + 60);
  setFont(&fonts::Font2, C_WHITE, C_PANEL, D_TR);
  snprintf(buf, sizeof(buf), "%.0f%s", w.feels, metric ? "C" : "F"); lcd.drawString(buf, 308, y);
  snprintf(buf, sizeof(buf), "%.0f%%", w.hum);        lcd.drawString(buf, 308, y + 20);
  snprintf(buf, sizeof(buf), "%s %.0f %s", compass16(w.wdir), w.wind, metric ? "km/h" : "mph"); lcd.drawString(buf, 308, y + 40);
  if (metric) snprintf(buf, sizeof(buf), "%.0f hPa", w.press);
  else        snprintf(buf, sizeof(buf), "%.2f in", w.press);
  lcd.drawString(buf, 308, y + 60);

  static const char* DAYS[7] = {"SUN", "MON", "TUE", "WED", "THU", "FRI", "SAT"};
  for (int i = 0; i < 4; i++) {
    int bx = 4 + i * 79, bw = 75, by = 124, bh = 100;
    lcd.fillRoundRect(bx, by, bw, bh, 6, C_PANEL);
    const char* dn = i == 0 ? "TODAY" : (w.dWday[i] >= 0 ? DAYS[w.dWday[i]] : "--");
    setFont(&fonts::Font2, C_GREY, C_PANEL, D_TC);
    lcd.drawString(dn, bx + bw / 2, by + 6);
    setFont(&fonts::Font2, C_CYAN, C_PANEL, D_TC);
    lcd.drawString(wmoShort(w.dCode[i]), bx + bw / 2, by + 26);
    snprintf(buf, sizeof(buf), "%.0f", w.dMax[i]);
    setFont(&fonts::Font4, C_ORANGE, C_PANEL, D_TC);
    lcd.drawString(buf, bx + bw / 2, by + 46);
    snprintf(buf, sizeof(buf), "%.0f", w.dMin[i]);
    setFont(&fonts::Font2, C_CYAN, C_PANEL, D_TC);
    lcd.drawString(buf, bx + bw / 2, by + 72);
    snprintf(buf, sizeof(buf), "Rain %d%%", w.dPop[i]);
    setFont(&fonts::Font0, C_GREY, C_PANEL, D_TC);
    lcd.drawString(buf, bx + bw / 2, by + 89);
  }
  footer("Open-Meteo.com  " + String(LOCAL_NAME) + " (" + GRID + ")");
}

// ---------- page 9: satellites ----------
void drawSats() {
  lock(); Sats s = sats; unlock();
  char buf[64];
  lcd.fillRoundRect(4, 26, 312, 40, 6, C_PANEL);
  if (s.issOk) {
    bool up = s.issEl > 0;
    setFont(&fonts::Font2, up ? C_GREEN : C_CYAN, C_PANEL, D_TL);
    lcd.drawString(up ? "ISS is ABOVE YOUR HORIZON" : "ISS right now", 12, 30);
    snprintf(buf, sizeof(buf), "%.1f%c %.1f%c   alt %.0f km   az %.0f el %.0f",
             fabs(s.issLat), s.issLat >= 0 ? 'N' : 'S', fabs(s.issLon), s.issLon >= 0 ? 'E' : 'W',
             s.issAlt, s.issAz, s.issEl);
    setFont(&fonts::Font0, C_WHITE, C_PANEL, D_TL);
    lcd.drawString(buf, 12, 50);
  } else {
    setFont(&fonts::Font2, C_GREY, C_PANEL, D_TL);
    lcd.drawString(s.tleOk ? "Calculating ISS position..." : "Loading orbit data...", 12, 38);
  }

  const int cols[5] = {8, 70, 170, 222, 270};
  const char* heads[5] = {"SAT", "NEXT PASS", "MAX EL", "AOS AZ", "MINS"};
  setFont(&fonts::Font0, C_GREY, C_BG, D_TL);
  for (int i = 0; i < 5; i++) lcd.drawString(heads[i], cols[i], 74);
  lcd.drawFastHLine(4, 84, 312, C_LINE);
  time_t now = time(nullptr);
  for (int i = 0; i < NUM_SATS; i++) {
    int y = 90 + i * 26;
    if (i % 2) lcd.fillRect(2, y - 3, 316, 24, C_PANEL);
    uint16_t bg = (i % 2) ? C_PANEL : C_BG;
    setFont(&fonts::Font2, C_CYAN, bg, D_TL);
    lcd.drawString(SAT_NAMES[i], cols[0], y);
    SatPass& p = s.pass[i];
    if (!p.has) {
      setFont(&fonts::Font2, C_DIM, bg, D_TL);
      lcd.drawString(s.tleOk ? "no pass found" : "--", cols[1], y);
      continue;
    }
    bool nowUp = p.aos <= now && now <= p.los;
    setFont(&fonts::Font2, nowUp ? C_GREEN : C_WHITE, bg, D_TL);
    if (nowUp) lcd.drawString("UP NOW", cols[1], y);
    else {
      struct tm a, n; localtime_r(&p.aos, &a); localtime_r(&now, &n);
      lcd.drawString(fmtLocal(p.aos, a.tm_yday != n.tm_yday), cols[1], y);
    }
    snprintf(buf, sizeof(buf), "%.0f", p.maxEl);
    setFont(&fonts::Font2, p.maxEl >= 45 ? C_GREEN : (p.maxEl >= 20 ? C_YELLOW : C_GREY), bg, D_TL);
    lcd.drawString(buf, cols[2], y);
    snprintf(buf, sizeof(buf), "%.0f", p.azAos);
    setFont(&fonts::Font2, C_WHITE, bg, D_TL);
    lcd.drawString(buf, cols[3], y);
    snprintf(buf, sizeof(buf), "%ld", (long)((p.los - p.aos) / 60));
    lcd.drawString(buf, cols[4], y);
  }
  footer(s.tleOk ? "CelesTrak orbits, loaded " + fmtLocal(s.tleAt, false) + "   passes above 5 deg"
                 : String("Waiting for CelesTrak orbit data..."));
}

// ---------- band predictions ----------
void drawProp() {
  lock(); Prop p = propData; unlock();
  if (!p.valid) {
    setFont(&fonts::Font2, C_GREY, C_BG, D_MC);
    lcd.drawString("Waiting for solar data...", 160, 120);
    footer("Predicted from solar flux, K index and the sun's position");
    return;
  }
  const int X0 = 116, CW = 25, Y0 = 46, RH = 25;
  setFont(&fonts::Font0, C_GREY, C_BG, D_MC);
  lcd.drawString("FROM YOU TO", 58, 34);
  for (int b = 0; b < PR_BANDS; b++) lcd.drawString(String(PR_BNAME[b]) + "m", X0 + b * CW + CW / 2, 34);
  for (int r = 0; r < PR_REGIONS; r++) {
    int y = Y0 + r * RH;
    lcd.fillRoundRect(2, y, 112, RH - 2, 4, C_PANEL);
    setFont(&fonts::Font2, C_WHITE, C_PANEL, D_TL);
    lcd.drawString(PR_REG[r].name, 7, y + 1);
    auto shortTime = [](time_t when) {
      struct tm t; localtime_r(&when, &t);
      char hm[12]; strftime(hm, sizeof(hm), "%I:%M%p", &t);
      String h = hm[0] == '0' ? String(hm + 1) : String(hm);
      h.toLowerCase();
      return h.substring(0, h.length() - 1);                         // "3:40p"
    };
    String sub;
    if (p.best[r] < 0) sub = p.nextBand[r] < 0 ? String("closed for now")
                                               : String(PR_BNAME[p.nextBand[r]]) + "m opens " + shortTime(p.nextAt[r]);
    else if (!p.until[r]) sub = String(PR_BNAME[p.best[r]]) + "m open 12h+";
    else sub = String(PR_BNAME[p.best[r]]) + "m until " + shortTime(p.until[r]);
    setFont(&fonts::Font0, p.best[r] < 0 ? C_GREY : C_CYAN, C_PANEL, D_TL);
    lcd.drawString(sub, 7, y + 14);
    for (int b = 0; b < PR_BANDS; b++) {
      uint16_t c = p.rate[r][b] == 2 ? C_GREEN : (p.rate[r][b] == 1 ? C_YELLOW : C_PANEL);
      lcd.fillRoundRect(X0 + b * CW + 1, y, CW - 2, RH - 2, 3, c);
    }
  }
  footer("PREDICTED  SFI " + String(p.sfi) + " K" + String(p.kp) + "   green open, yellow fringe");
}

void drawPage() {
  markDirty();
  switch (page) {
    case P_MAIN:    drawMain(); break;
    case P_SPACE:   drawSpace(); break;
    case P_MAP:     drawMap(); break;
    case P_PROP:    drawProp(); break;
    case P_POTA:    drawPota(); break;
    case P_DX:      drawDx(); break;
    case P_VHF:     drawVhf(); break;
    case P_SUNMOON: drawSunMoon(); break;
    case P_WX:      drawWeather(); break;
    case P_SATS:    drawSats(); break;
  }
}

void fullRedraw() {
  drawHeader();
  clearBody();
  drawPage();
  drawnPage = page;
  drawnVersion = pageVersion[page];
  lastPeriodicDraw = millis();
  if (bannerOn && !settingsShown) drawBanner();
}

void drawMessage(const String& l1, const String& l2, const String& l3) {
  lcd.fillScreen(C_BG);
  lcd.fillRect(0, 0, 320, 22, C_HEADER);
  setFont(&fonts::Font2, C_WHITE, C_HEADER, D_ML);
  lcd.drawString(String(configured ? CALLSIGN : "HR4NT") + "  SHACK DASHBOARD", 6, 11);
  setFont(&fonts::Font2, C_WHITE, C_BG, D_MC);
  lcd.drawString(l1, 160, 90);
  lcd.setTextColor(C_CYAN, C_BG);
  lcd.drawString(l2, 160, 120);
  lcd.setTextColor(C_GREY, C_BG);
  lcd.drawString(l3, 160, 150);
  present();
}



// =================================================================
//                              ALERTS
// A banner across the top of the screen, the light on the back blinking,
// and a chime if a speaker is plugged into the SPEAK connector.
// =================================================================

static const int PIN_SPK = 26;
static const char* AL_NAMES[5] = {"A watched callsign is spotted", "10 meters opens up", "A geomagnetic storm starts (K5 or higher)",
                                  "A radio blackout (strong solar flare, R2 or higher)", "A satellite pass starts in 5 minutes"};
bool    alertSound = true;
uint8_t alertVol = 2;                // 1 quiet, 2 medium, 3 loud
int     quietFrom = 22, quietTo = 7; // no sound between these hours (-1 = never quiet)
int     satMinEl = 20;               // only passes at least this high

String   bannerText;
uint16_t bannerColor = C_ORANGE;
uint32_t bannerAt = 0;
AlertKind bannerKind = AL_TEST;

// chime player: a few notes per alert kind, played without blocking
struct Note { uint16_t hz, ms; };
static const Note CH_WATCH[]   = {{880,120},{0,40},{1320,220}};
static const Note CH_TEN[]     = {{660,110},{880,110},{1100,240}};
static const Note CH_STORM[]   = {{520,200},{780,200},{520,200},{780,300}};
static const Note CH_BLACK[]   = {{1200,150},{0,60},{600,350}};
static const Note CH_SAT[]     = {{1000,80},{0,60},{1000,80},{0,60},{1000,80}};
const Note* chNotes = nullptr; int chLen = 0, chIdx = 0; uint32_t chAt = 0;
bool spkReady = false;

void toneOut(uint16_t hz) {
  if (!spkReady) return;
  if (!hz) { ledcWrite(PIN_SPK, 0); return; }
  ledcWriteTone(PIN_SPK, hz);
  static const uint8_t DUTY[4] = {0, 6, 30, 128};   // a narrower pulse plays quieter
  ledcWrite(PIN_SPK, DUTY[alertVol & 3]);
}

bool quietNow() {
  if (quietFrom < 0 || quietFrom == quietTo || !timeOk()) return false;
  time_t now = time(nullptr); struct tm t; localtime_r(&now, &t);
  int h = t.tm_hour;
  return quietFrom < quietTo ? (h >= quietFrom && h < quietTo) : (h >= quietFrom || h < quietTo);
}

void playChime(AlertKind k) {
  if (!alertSound || (k != AL_TEST && quietNow())) return;
  switch (k) {
    case AL_WATCH:    chNotes = CH_WATCH; chLen = 3; break;
    case AL_TEN:      chNotes = CH_TEN;   chLen = 3; break;
    case AL_STORM:    chNotes = CH_STORM; chLen = 4; break;
    case AL_BLACKOUT: chNotes = CH_BLACK; chLen = 3; break;
    default:          chNotes = CH_SAT;   chLen = 5; break;
  }
  chIdx = 0; chAt = millis();
  toneOut(chNotes[0].hz);
}

void drawBanner() {
  lcd.fillRect(0, 0, 320, 30, bannerColor);
  setFont(&fonts::Font2, C_BG, bannerColor, D_ML);
  lcd.drawString(bannerText, 8, 15);
  setFont(&fonts::Font0, C_BG, bannerColor, D_MR);
  lcd.drawString("tap to close", 314, 24);
  markDirty(0, 0, 320, 30);
}

void raiseAlert(AlertKind k, const String& text) {
  if (k != AL_TEST && !(alertMask & (1 << k))) return;
  bannerText = text.length() > 40 ? text.substring(0, 40) : text;
  bannerKind = k;
  bannerColor = (k == AL_STORM || k == AL_BLACKOUT) ? C_RED : (k == AL_WATCH ? C_YELLOW : (k == AL_SAT ? C_CYAN : C_GREEN));
  bannerOn = true;
  bannerAt = millis();
  lastTouchMs = millis();              // wakes a dimmed screen for 30 seconds
  if (!settingsShown) drawBanner();
  playChime(k);
}

void closeBanner() {
  if (!bannerOn) return;
  bannerOn = false;
  ledsOff();
  if (!settingsShown) fullRedraw();
}

// does this callsign match the watch list? entries match the start of a call ("VP8" matches VP8PJ)
bool watched(const char* call) {
  if (!watchList.length() || !call[0]) return false;
  int start = 0;
  while (start < (int)watchList.length()) {
    int end = watchList.indexOf(',', start);
    if (end < 0) end = watchList.length();
    String w = watchList.substring(start, end); w.trim();
    if (w.length() >= 2 && strncmp(call, w.c_str(), w.length()) == 0) return true;
    start = end + 1;
  }
  return false;
}

// don't repeat an alert for the same station within 30 minutes
bool recentlyAlerted(const char* call) {
  static char calls[8][14]; static uint32_t at[8]; static int next = 0;
  for (int i = 0; i < 8; i++)
    if (calls[i][0] && strcmp(calls[i], call) == 0 && millis() - at[i] < 30UL * 60UL * 1000UL) return true;
  strlcpy(calls[next], call, sizeof(calls[next])); at[next] = millis(); next = (next + 1) % 8;
  return false;
}

void checkAlerts() {
  static uint32_t lastDxTotal = 0, lastPotaVer = 0;
  static String lastTen = "", lastK = "", lastR = "";
  static time_t satAlerted[NUM_SATS] = {0};
  static bool primed = false;

  // DX cluster spots
  lock(); Dx d = dxc; unlock();
  if (!primed) lastDxTotal = d.total;
  uint32_t fresh = d.total - lastDxTotal;
  lastDxTotal = d.total;
  for (int i = 0; i < (int)fresh && i < d.n; i++) {
    if (watched(d.s[i].dx) && !recentlyAlerted(d.s[i].dx))
      raiseAlert(AL_WATCH, String("DX: ") + d.s[i].dx + " on " + d.s[i].freq);
  }
  // POTA activators
  if (pageVersion[P_POTA] != lastPotaVer) {
    lastPotaVer = pageVersion[P_POTA];
    if (primed && watchList.length()) {
      lock();
      static Pota pc; pc = pota;
      unlock();
      for (int i = 0; i < pc.n; i++)
        if (watched(pc.s[i].act) && !recentlyAlerted(pc.s[i].act))
          raiseAlert(AL_WATCH, String("POTA: ") + pc.s[i].act + " " + pc.s[i].ref + " " + pc.s[i].freq);
    }
  }
  // band, storm, and flare changes (an alert only when the condition starts)
  lock();
  bool day = astroData.valid ? astroData.sunEl > 0 : true;
  String ten = day ? solar.day[3] : solar.night[3];
  String k = solar.kIdx, r = scales.valid ? scales.r : String("");
  unlock();
  if (primed && ten.length() && lastTen.length() && lastTen.equalsIgnoreCase("Poor") && !ten.equalsIgnoreCase("Poor"))
    raiseAlert(AL_TEN, "10 meters is opening: " + ten);
  if (ten.length()) lastTen = ten;
  if (primed && k.length() && lastK.length() && k.toInt() >= 5 && lastK.toInt() < 5)
    raiseAlert(AL_STORM, "Geomagnetic storm: K index " + k);
  if (k.length()) lastK = k;
  if (primed && r.length() && lastR.length() && r.toInt() >= 2 && lastR.toInt() < 2)
    raiseAlert(AL_BLACKOUT, "Radio blackout R" + r + " - strong solar flare");
  if (r.length()) lastR = r;
  // satellite passes starting within 5 minutes
  if (timeOk()) {
    lock(); SatPass ps[NUM_SATS]; memcpy(ps, sats.pass, sizeof(ps)); unlock();
    time_t now = time(nullptr);
    for (int i = 0; i < NUM_SATS; i++) {
      if (!ps[i].has || ps[i].maxEl < satMinEl || satAlerted[i] == ps[i].aos) continue;
      long dt = (long)(ps[i].aos - now);
      if (dt > 0 && dt <= 300) {
        satAlerted[i] = ps[i].aos;
        raiseAlert(AL_SAT, String(SAT_NAMES[i]) + " pass in " + String((dt + 30) / 60) + " min, up to " + String((int)ps[i].maxEl) + " deg");
      }
    }
  }
  primed = true;
}

void serviceAlerts() {
  static uint32_t tCheck = 0, tBlink = 0;
  uint32_t now = millis();
  if (now - tCheck > 2000) { tCheck = now; checkAlerts(); }
  // chime
  if (chNotes && now - chAt >= chNotes[chIdx].ms) {
    chAt = now;
    if (++chIdx >= chLen) { chNotes = nullptr; toneOut(0); }
    else toneOut(chNotes[chIdx].hz);
  }
  // banner and light
  if (bannerOn) {
    if (now - bannerAt > 20000) { closeBanner(); return; }
    if (now - tBlink > 400 && now - bannerAt < 10000) {
      tBlink = now;
      static bool on = false; on = !on;
      bool red = bannerColor == C_RED, green = bannerColor == C_GREEN || bannerColor == C_CYAN;
      digitalWrite(PIN_LED_R, (on && !green) ? LOW : HIGH);
      digitalWrite(PIN_LED_G, (on && !red) ? LOW : HIGH);
    } else if (now - bannerAt >= 10000) ledsOff();
  }
}

void loadAlertSettings() {
  alertMask = prefs.getUChar("al_mask", 0x1F);
  watchList = prefs.getString("al_watch", "");
  alertSound = prefs.getBool("al_sound", true);
  alertVol = prefs.getUChar("al_vol", 2);
  quietFrom = prefs.getInt("al_qf", 22);
  quietTo = prefs.getInt("al_qt", 7);
  satMinEl = prefs.getUChar("al_sat", 20);
}

void initSpeaker() {
  // The display library attaches the backlight to the first free PWM channel (0, timer 0).
  // Channel 4 runs on timer 2, so changing the chime's pitch never touches the backlight.
  spkReady = ledcAttachChannel(PIN_SPK, 1000, 8, 4);
  if (spkReady) ledcWrite(PIN_SPK, 0);
}

// =================================================================
//                 AUTO-DIM (light sensor on GPIO 34)
// The owner teaches it two readings on the settings page: lights on and lights off.
// =================================================================

static const int PIN_LDR = 34;
float ldrLevel = -1;            // smoothed sensor reading
bool  autoDim = false;
int   ldrBright = -1, ldrDark = -1;
uint8_t dimLevel = 40;          // backlight level in the dark, out of 255
uint8_t curBright = 255, targetBright = 255;

bool dimReady() { return ldrBright >= 0 && ldrDark >= 0 && abs(ldrDark - ldrBright) >= 20; }

void serviceBrightness() {
  static uint32_t tRead = 0, tStep = 0;
  uint32_t now = millis();
  if (now - tRead >= 250) {
    tRead = now;
    int r = analogRead(PIN_LDR);
    ldrLevel = ldrLevel < 0 ? r : ldrLevel * 0.9f + r * 0.1f;
    if (autoDim && dimReady()) {
      float mid = (ldrBright + ldrDark) / 2.0f, band = abs(ldrDark - ldrBright) * 0.15f;
      bool darkHigher = ldrDark > ldrBright;
      float v = darkHigher ? ldrLevel : -ldrLevel, m = darkHigher ? mid : -mid;
      if (v > m + band) targetBright = dimLevel;          // clearly dark
      else if (v < m - band) targetBright = 255;          // clearly light
    } else {
      targetBright = 255;
    }
    if (millis() - lastTouchMs < 30000) targetBright = 255;   // a touch wakes it to full for 30 s
  }
  if (curBright != targetBright && now - tStep >= 30) {   // fade instead of jumping
    tStep = now;
    int d = (int)targetBright - curBright;
    curBright += d > 0 ? min(d, 8) : max(d, -8);
    hw.setBrightness(curBright);
  }
}

// =================================================================
//                    STATION SETTINGS + WEB PAGE
// =================================================================

WebServer server(80);

// ---------------- screenshot: sends the screen canvas as a .bmp picture ----------------
static const char* PAGE_FILE[NUM_PAGES] = {"main","space-weather","map","band-predictions","pota","dx-cluster",
                                           "vhf","sun-moon","weather","satellites"};
static void put16(uint8_t* b, uint16_t v) { b[0] = v; b[1] = v >> 8; }
static void put32(uint8_t* b, uint32_t v) { b[0] = v; b[1] = v >> 8; b[2] = v >> 16; b[3] = v >> 24; }

void handleScreenshot() {
  if (!canvasOk || settingsShown || updState != UPD_IDLE) {
    server.send(503, "text/plain", "The screen can't be captured right now. Close the settings screen on the display and try again.");
    return;
  }
  const int W = 320, H = 240;
  const uint8_t* px = (const uint8_t*)lcd.getBuffer();
  if (!px) { server.send(503, "text/plain", "Screen not ready."); return; }
  const uint32_t palBytes = 256 * 4, off = 14 + 40 + palBytes, size = off + (uint32_t)W * H;
  uint8_t hdr[54]; memset(hdr, 0, sizeof(hdr));
  hdr[0] = 'B'; hdr[1] = 'M'; put32(hdr + 2, size); put32(hdr + 10, off);
  put32(hdr + 14, 40); put32(hdr + 18, W); put32(hdr + 22, H); put16(hdr + 26, 1); put16(hdr + 28, 8);
  put32(hdr + 34, (uint32_t)W * H); put32(hdr + 38, 2835); put32(hdr + 42, 2835); put32(hdr + 46, 256);
  String fn = String("HR4NT-") + (CALLSIGN[0] ? String(CALLSIGN) + "-" : String("")) + PAGE_FILE[page] + ".bmp";
  server.sendHeader("Content-Disposition", "attachment; filename=\"" + fn + "\"");
  server.sendHeader("Cache-Control", "no-store");
  server.setContentLength(size);
  server.send(200, "image/bmp", "");
  WiFiClient c = server.client();
  c.write(hdr, sizeof(hdr));
  uint8_t pal[palBytes]; memset(pal, 0, palBytes);
  for (int i = 0; i < NUM_COLORS; i++) {
    const RGB& v = THEMES[themeIndex].c[i];
    pal[i * 4] = v.b; pal[i * 4 + 1] = v.g; pal[i * 4 + 2] = v.r;
  }
  c.write(pal, palBytes);
  for (int y = H - 1; y >= 0; y--) c.write(px + y * W, W);   // BMP rows go bottom to top
}

// Maidenhead grid (4 or 6 characters) to the latitude/longitude of its center
bool gridToLatLon(const char* g, double& lat, double& lon) {
  size_t n = strlen(g);
  if (n != 4 && n != 6) return false;
  char a = toupper(g[0]), b = toupper(g[1]);
  if (a < 'A' || a > 'R' || b < 'A' || b > 'R') return false;
  if (!isdigit(g[2]) || !isdigit(g[3])) return false;
  lon = (a - 'A') * 20.0 - 180.0 + (g[2] - '0') * 2.0;
  lat = (b - 'A') * 10.0 - 90.0 + (g[3] - '0') * 1.0;
  if (n == 4) { lon += 1.0; lat += 0.5; return true; }
  char c = tolower(g[4]), d = tolower(g[5]);
  if (c < 'a' || c > 'x' || d < 'a' || d > 'x') return false;
  lon += (c - 'a') * (5.0 / 60.0) + 2.5 / 60.0;
  lat += (d - 'a') * (2.5 / 60.0) + 1.25 / 60.0;
  return true;
}

// grid in its standard form: AB12 or AB12cd
String normalGrid(String g) {
  g.trim();
  String o;
  for (size_t i = 0; i < g.length(); i++) o += (i < 2) ? (char)toupper(g[i]) : (i < 4 ? g[i] : (char)tolower(g[i]));
  return o;
}

bool validCall(const String& c) {
  if (c.length() < 3 || c.length() > 10) return false;
  bool digit = false;
  for (size_t i = 0; i < c.length(); i++) {
    char ch = c[i];
    if (isdigit(ch)) digit = true;
    else if (!(isupper(ch) || ch == '/')) return false;
  }
  return digit;
}

void loadSettings() {
  String c = prefs.getString("call", ""), g = prefs.getString("grid", ""), pl = prefs.getString("place", "");
  tzIndex = prefs.getInt("tz", -1);
  metric = prefs.getBool("metric", false);
  autoUpdate = prefs.getBool("autoupd", true);
  autoDim = prefs.getBool("autodim", false);
  loadAlertSettings();
  ldrBright = prefs.getInt("ldrB", -1);
  ldrDark = prefs.getInt("ldrD", -1);
  dimLevel = prefs.getUChar("dimlvl", 40);
  { String f = prefs.getString("updfail", ""); if (f.length()) { updNote = "Last update failed: " + f; prefs.remove("updfail"); } }
  double la, lo;
  configured = validCall(c) && gridToLatLon(g.c_str(), la, lo) && tzIndex >= 0 && tzIndex < NUM_TZ;
  if (!configured) return;
  strlcpy(CALLSIGN, c.c_str(), sizeof(CALLSIGN));
  strlcpy(GRID, g.c_str(), sizeof(GRID));
  strlcpy(LOCAL_NAME, pl.length() ? pl.c_str() : "LOCAL", sizeof(LOCAL_NAME));
  SITE_LAT = la; SITE_LON = lo;
}

String htmlEsc(const String& in) {
  String o;
  for (size_t i = 0; i < in.length(); i++) {
    char ch = in[i];
    if (ch == '&') o += F("&amp;"); else if (ch == '<') o += F("&lt;");
    else if (ch == '>') o += F("&gt;"); else if (ch == '"') o += F("&quot;");
    else o += ch;
  }
  return o;
}

String settingsUrl() { return "http://" + WiFi.localIP().toString() + "/"; }

static const char PAGE_HEAD[] PROGMEM = R"HTML(<!DOCTYPE html><html lang="en"><head>
<meta charset="utf-8"><meta name="viewport" content="width=device-width,initial-scale=1">
<title>HR4NT Shack Dashboard</title><style>
body{margin:0;font-family:-apple-system,Segoe UI,Roboto,Arial,sans-serif;background:#f3f6fa;color:#1b2533}
header{background:#0b3d6e;color:#fff;padding:18px 20px}header h1{margin:0;font-size:20px}
header p{margin:4px 0 0;opacity:.85;font-size:14px}
main{max-width:520px;margin:0 auto;padding:16px}
.card{background:#fff;border-radius:12px;padding:18px;box-shadow:0 1px 4px rgba(0,0,0,.08);margin-bottom:16px}
label{display:block;font-weight:600;margin:14px 0 6px}label:first-child{margin-top:0}
input,select{width:100%;box-sizing:border-box;font-size:17px;padding:11px;border:1px solid #b8c4d4;border-radius:8px;background:#fff}
.hint{font-size:13px;color:#5a6779;margin-top:5px}
.row{display:flex;gap:18px;margin-top:6px}.row label{font-weight:400;margin:0;display:flex;align-items:center;gap:6px}
.row input{width:auto}
button{width:100%;margin-top:20px;font-size:18px;font-weight:700;padding:14px;border:0;border-radius:10px;background:#e8731a;color:#fff}
.err{background:#fdecea;color:#9b1c13;border-radius:8px;padding:12px;margin-bottom:14px}
.ok{background:#e7f6ec;color:#17643a;border-radius:8px;padding:12px}
footer{text-align:center;font-size:13px;color:#7a8595;padding:8px 0 24px}
</style></head><body><header><h1>HR4NT Shack Dashboard</h1><p>Station settings</p></header><main>)HTML";

void sendSettingsPage(const String& err, const String& call, const String& grid, const String& place, int tz, bool met) {
  String h = FPSTR(PAGE_HEAD);
  h += F("<form class='card' method='post' action='/save'>");
  if (err.length()) h += "<div class='err'>" + htmlEsc(err) + "</div>";
  h += F("<label for='call'>Your callsign</label><input id='call' name='call' maxlength='10' autocapitalize='characters' autocomplete='off' required value='");
  h += htmlEsc(call);
  h += F("'><label for='grid'>Your grid square</label><input id='grid' name='grid' maxlength='6' autocomplete='off' required placeholder='EM12 or EM12kx' value='");
  h += htmlEsc(grid);
  h += F("'><div class='hint'>4 or 6 characters. Don't know it? Look up your address at <b>qrz.com/gridmapper</b>.</div>"
         "<label for='tz'>Your time zone</label><select id='tz' name='tz' required><option value=''>Choose one...</option>");
  for (int i = 0; i < NUM_TZ; i++) {
    h += "<option value='" + String(i) + "'" + (i == tz ? " selected" : "") + ">" + TZS[i].label + "</option>";
  }
  h += F("</select><label for='place'>Name for your local clock</label><input id='place' name='place' maxlength='12' placeholder='DALLAS' value='");
  h += htmlEsc(place);
  h += F("'><div class='hint'>Shown above the local time. Up to 12 letters.</div><label>Weather units</label><div class='row'>");
  h += String("<label><input type='radio' name='units' value='us'") + (met ? "" : " checked") + "> &deg;F, mph, inches</label>";
  h += String("<label><input type='radio' name='units' value='metric'") + (met ? " checked" : "") + "> &deg;C, km/h, hPa</label>";
  h += F("</div><label for='theme'>Display colors</label><select id='theme' name='theme'>");
  for (int i = 0; i < NUM_THEMES; i++)
    h += "<option value='" + String(i) + "'" + (i == themeIndex ? " selected" : "") + ">" + THEMES[i].name + "</option>";
  h += F("</select><div class='hint'>Night red keeps your eyes adjusted to the dark.</div>"
         "<label>Screen brightness</label><div class='row'><label><input type='checkbox' name='autodim' value='1'");
  if (autoDim) h += F(" checked");
  h += F("> Dim the screen when the room is dark</label></div><label for='dimlvl'>How dim at night</label><select id='dimlvl' name='dimlvl'>");
  const uint8_t LV[3] = {80, 40, 12};
  const char* LN[3] = {"A little dim", "Dim", "Very dim"};
  for (int i = 0; i < 3; i++)
    h += "<option value='" + String(LV[i]) + "'" + (dimLevel == LV[i] ? " selected" : "") + ">" + LN[i] + "</option>";
  h += F("</select><div class='hint'>After you save, use the two buttons in the Light sensor box below to teach the display your room.</div><label>Alerts</label>");
  for (int i = 0; i < 5; i++) {
    h += "<div class='row'><label><input type='checkbox' name='al" + String(i) + "' value='1'" + ((alertMask & (1 << i)) ? " checked" : "") + "> " + AL_NAMES[i] + "</label></div>";
  }
  h += F("<label for='watch'>Callsigns to watch for</label><input id='watch' name='watch' maxlength='80' autocapitalize='characters' autocomplete='off' placeholder='VP8, 3Y0J, K1ABC' value='");
  h += htmlEsc(watchList);
  h += F("'><div class='hint'>Separate them with commas. A short entry like VP8 matches every call that starts with it. Spots from the DX cluster and POTA both count.</div>"
         "<div class='row'><label><input type='checkbox' name='alsound' value='1'");
  if (alertSound) h += F(" checked");
  h += F("> Play a chime (needs a small speaker plugged into SPEAK on the back)</label></div><label for='alvol'>Chime volume</label><select id='alvol' name='alvol'>");
  const char* VN[3] = {"Quiet", "Medium", "Loud"};
  for (int i = 1; i <= 3; i++) h += "<option value='" + String(i) + "'" + (alertVol == i ? " selected" : "") + ">" + VN[i - 1] + "</option>";
  h += F("</select><label for='qf'>No chimes at night, from</label><div class='row'><select id='qf' name='qf' style='width:auto'>");
  auto hourName = [](int hr) { return hr < 0 ? String("Never quiet") : String(hr == 0 ? 12 : (hr > 12 ? hr - 12 : hr)) + (hr < 12 ? " AM" : " PM"); };
  for (int hr = -1; hr < 24; hr++) h += "<option value='" + String(hr) + "'" + (quietFrom == hr ? " selected" : "") + ">" + hourName(hr) + "</option>";
  h += F("</select> to <select name='qt' style='width:auto'>");
  for (int hr = 0; hr < 24; hr++) h += "<option value='" + String(hr) + "'" + (quietTo == hr ? " selected" : "") + ">" + hourName(hr) + "</option>";
  h += F("</select></div><div class='hint'>The banner and light still show during these hours.</div>"
         "<label>Updates</label><div class='row'><label><input type='checkbox' name='autoupd' value='1'");
  if (autoUpdate) h += F(" checked");
  h += F("> Install new versions automatically</label></div><button type='submit'>Save and restart</button></form>");
  h += F("<div class='card'><label style='margin-top:0'>Data status</label>");
  if (!fetchTaskOk) h += F("<div class='err'>The background download job did not start. Restart the display.</div>");
  for (auto& f : feedStats) {
    String line = String(f.name) + ": ";
    if (f.okAt && f.okAt >= f.failAt) line += "<span style='color:#17643a'>OK</span> " + fmtLocal(f.okAt, false);
    else if (f.failAt) line += "<span style='color:#9b1c13'>failed</span> " + fmtLocal(f.failAt, false) + " (code " + String(f.code) + ")" +
                               (f.okAt ? ", last OK " + fmtLocal(f.okAt, false) : String(""));
    else line += "not tried yet";
    h += "<div style='font-size:15px;margin:4px 0'>" + line + "</div>";
  }
  lock(); bool dxOn = dxc.connected; String dxHost = dxc.host; unlock();
  h += "<div style='font-size:15px;margin:4px 0'>DX cluster: " + String(dxOn ? "connected to " + htmlEsc(dxHost) : String("not connected (it connects while the DX page is in use)")) + "</div>";
  h += "<div class='hint'>Background job cycles: " + String(fetchLoops) + "</div></div>";
  h += F("<div class='card'><label style='margin-top:0'>Try the alerts</label><div class='hint'>Shows a sample alert on the display and plays its chime, even during quiet hours.</div>"
         "<form method='post' action='/testalert'><button type='submit' style='background:#0b3d6e'>Test alert</button></form></div>");
  h += F("<div class='card'><label style='margin-top:0'>Light sensor</label>");
  h += "<div>Reading right now: <b>" + String((int)ldrLevel) + "</b>";
  if (dimReady()) h += "<br>Learned: lights on " + String(ldrBright) + ", lights off " + String(ldrDark);
  h += F("</div>");
  if (ldrBright >= 0 && ldrDark >= 0 && !dimReady())
    h += F("<div class='err' style='margin-top:10px'>The two readings are too close together. Try again with the room as dark as it gets at night.</div>");
  else if (!dimReady())
    h += F("<div class='hint'>Not set up yet. With your shack lights on, tap the first button. Then turn the lights off, wait 5 seconds, and tap the second one.</div>");
  if (server.hasArg("learned")) h += F("<div class='hint'><b>Saved.</b></div>");
  h += F("<form method='post' action='/ldr?which=on'><button type='submit' style='background:#0b3d6e'>Lights are ON now</button></form>"
         "<form method='post' action='/ldr?which=off'><button type='submit' style='background:#1b2533'>Lights are OFF now</button></form></div>");
  h += F("<div class='card'><label style='margin-top:0'>Screenshot</label>"
         "<div class='hint'>Saves a picture of whatever page the display is showing right now. "
         "To get a different page, swipe to it on the display first, then tap the button again.</div>"
         "<a href='/screenshot.bmp' download style='display:block;box-sizing:border-box;text-align:center;text-decoration:none;"
         "margin-top:20px;font-size:18px;font-weight:700;padding:14px;border-radius:10px;background:#0b3d6e;color:#fff'>"
         "Save a screenshot</a></div>");
  lock(); String latest = updLatest, note = updNote; unlock();
  h += F("<div class='card'><label style='margin-top:0'>Firmware</label>");
  h += "<div>Installed: <b>" + String(FW_VERSION) + "</b>" + (latest.length() ? "<br>Newest: <b>" + htmlEsc(latest) + "</b>" : String("")) + "</div>";
  if (note.length()) h += "<div class='hint'>" + htmlEsc(note) + "</div>";
  if (server.hasArg("checking")) h += F("<div class='hint'>Checking now. Refresh this page in a few seconds.</div>");
  if (updState == UPD_RUNNING || server.hasArg("installing")) h += F("<div class='hint'><b>Installing. Watch the display; it restarts when done.</b></div>");
  h += F("<form method='post' action='/checkupdate'><button type='submit' style='background:#0b3d6e'>Check for updates</button></form>");
  if (latest.length() && isNewer(latest, FW_VERSION) && updState != UPD_RUNNING)
    h += "<form method='post' action='/installupdate'><button type='submit'>Install " + htmlEsc(latest) + " now</button></form>";
  h += F("</div>");
  h += "<footer>Firmware " + String(FW_VERSION) + " &middot; hamradiofornontechies.com<br>Memory free " +
       String(ESP.getFreeHeap() / 1024) + " KB, lowest " + String(ESP.getMinFreeHeap() / 1024) + " KB, largest block " +
       String(heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) / 1024) + " KB" + (canvasOk ? "" : ", canvas FAILED") +
       "<br>Screen chip " + (hw.isST7789 ? "ST7789" : "ILI9341") + " (ID " + String(screenId, HEX) + ")" +
       "</footer></main></body></html>";
  server.send(200, "text/html", h);
}

void handleRoot() {
  sendSettingsPage("", CALLSIGN, GRID, configured ? String(LOCAL_NAME) : String(""), configured ? tzIndex : -1, metric);
}

void handleSave() {
  String call = server.arg("call"); call.trim(); call.toUpperCase();
  String grid = normalGrid(server.arg("grid"));
  String place = server.arg("place"); place.trim(); place.toUpperCase();
  int tz = server.arg("tz").length() ? server.arg("tz").toInt() : -1;
  bool met = server.arg("units") == "metric";
  double la, lo;
  String err;
  if (!validCall(call)) err = "That callsign doesn't look right. Use letters, numbers, and at most one slash.";
  else if (!gridToLatLon(grid.c_str(), la, lo)) err = "The grid square should look like EM12 or EM12kx.";
  else if (tz < 0 || tz >= NUM_TZ) err = "Please choose your time zone.";
  if (err.length()) { sendSettingsPage(err, call, grid, place, tz, met); return; }

  prefs.putString("call", call);
  prefs.putString("grid", grid);
  prefs.putString("place", place.substring(0, 12));
  prefs.putInt("tz", tz);
  prefs.putBool("metric", met);
  prefs.putBool("autoupd", server.hasArg("autoupd"));
  if (server.hasArg("theme")) prefs.putUChar("theme", server.arg("theme").toInt() % NUM_THEMES);
  prefs.putBool("autodim", server.hasArg("autodim"));
  { uint8_t m = 0; for (int i = 0; i < 5; i++) if (server.hasArg("al" + String(i))) m |= 1 << i; prefs.putUChar("al_mask", m); }
  { String w = server.arg("watch"); w.toUpperCase(); w.replace(" ", ""); prefs.putString("al_watch", w.substring(0, 80)); }
  prefs.putBool("al_sound", server.hasArg("alsound"));
  if (server.hasArg("alvol")) prefs.putUChar("al_vol", constrain(server.arg("alvol").toInt(), 1, 3));
  if (server.hasArg("qf")) prefs.putInt("al_qf", constrain(server.arg("qf").toInt(), -1, 23));
  if (server.hasArg("qt")) prefs.putInt("al_qt", constrain(server.arg("qt").toInt(), 0, 23));
  if (server.hasArg("dimlvl")) prefs.putUChar("dimlvl", constrain(server.arg("dimlvl").toInt(), 8, 200));
  String h = FPSTR(PAGE_HEAD);
  h += "<div class='card ok'><b>Saved.</b> The display is restarting with your settings for " + htmlEsc(call) +
       ". You can close this page.</div></main></body></html>";
  server.send(200, "text/html", h);
  esp_ota_mark_app_valid_cancel_rollback();   // the owner is using it, so this version works
  delay(1500);
  ESP.restart();
}

void startWebServer() {
  if (MDNS.begin(MDNS_NAME)) MDNS.addService("http", "tcp", 80);
  server.on("/", HTTP_GET, handleRoot);
  server.on("/save", HTTP_POST, handleSave);
  server.on("/testalert", HTTP_POST, []() {
    settingsShown = false;
    fullRedraw();
    raiseAlert(AL_TEST, "Test alert - your display is working");
    server.sendHeader("Location", "/"); server.send(303, "text/plain", "");
  });
  server.on("/ldr", HTTP_POST, []() {
    int v = (int)ldrLevel;
    if (server.arg("which") == "on") { ldrBright = v; prefs.putInt("ldrB", v); }
    else                             { ldrDark = v;   prefs.putInt("ldrD", v); }
    server.sendHeader("Location", "/?learned=1"); server.send(303, "text/plain", "");
  });
  server.on("/screenshot.bmp", HTTP_GET, handleScreenshot);
  server.on("/checkupdate", HTTP_POST, []() {
    updCheckRequested = true;
    server.sendHeader("Location", "/?checking=1"); server.send(303, "text/plain", "");
  });
  server.on("/installupdate", HTTP_POST, []() {
    updInstallRequested = true;
    server.sendHeader("Location", "/?installing=1"); server.send(303, "text/plain", "");
  });
  server.onNotFound([]() { server.sendHeader("Location", "/"); server.send(302, "text/plain", ""); });
  server.begin();
}


int updShown = -1;
// drawn straight on the screen: the canvas is freed during an update so the download has memory
void drawUpdateScreen() {
  int& shown = updShown;
  int pct = updPct;
  if (shown < 0) {
    hw.fillScreen(real(C_BG));
    hw.fillRect(0, 0, 320, 22, real(C_HEADER));
    hw.setFont(&fonts::Font2); hw.setTextColor(real(C_WHITE), real(C_HEADER)); hw.setTextDatum(D_ML);
    hw.drawString("UPDATING", 6, 11);
    hw.setFont(&fonts::Font4); hw.setTextColor(real(C_WHITE), real(C_BG)); hw.setTextDatum(D_MC);
    hw.drawString("Installing update", 160, 80);
    hw.setFont(&fonts::Font2); hw.setTextColor(real(C_ORANGE), real(C_BG));
    hw.drawString("Please don't unplug the display", 160, 180);
    hw.drawRect(30, 115, 260, 24, real(C_GREY));
  }
  if (pct == shown) return;
  shown = pct;
  hw.fillRect(32, 117, 256 * pct / 100, 20, real(C_CYAN));
  hw.fillRect(110, 146, 100, 18, real(C_BG));
  hw.setFont(&fonts::Font2); hw.setTextColor(real(C_WHITE), real(C_BG)); hw.setTextDatum(D_MC);
  hw.drawString(updState == UPD_DONE ? String("Done - restarting") : String(pct) + "%", 160, 155);
}

// QR code and address for the settings page
void drawSettingsScreen(bool firstRun) {
  settingsShown = true;
  lcd.fillScreen(C_BG);
  lcd.fillRect(0, 0, 320, 22, C_HEADER);
  setFont(&fonts::Font2, C_WHITE, C_HEADER, D_ML);
  lcd.drawString(firstRun ? "ALMOST DONE - STATION SETUP" : "SETTINGS", 6, 11);
  String url = settingsUrl();
  setFont(&fonts::Font2, C_WHITE, C_BG, D_TL);
  lcd.drawString("Scan with your phone", 166, 40);
  lcd.drawString("camera, or open:", 166, 58);
  setFont(&fonts::Font2, C_CYAN, C_BG, D_TL);
  lcd.drawString(url.substring(7), 166, 82);
  setFont(&fonts::Font0, C_GREY, C_BG, D_TL);
  lcd.drawString(String("or http://") + MDNS_NAME + ".local", 166, 104);
  lcd.drawString("Your phone must be on", 166, 124);
  lcd.drawString("the same Wi-Fi network:", 166, 136);
  setFont(&fonts::Font2, C_WHITE, C_BG, D_TL);
  String ssid = WiFi.SSID();
  if (ssid.length() > 18) ssid = ssid.substring(0, 17) + "~";
  lcd.drawString(ssid, 166, 152);
  setFont(&fonts::Font2, C_ORANGE, C_BG, D_MC);
  if (firstRun) lcd.drawString("Enter your callsign, grid, and time zone", 160, 200);
  else          lcd.drawString("Tap the screen to go back", 160, 200);
  setFont(&fonts::Font0, C_DIM, C_BG, D_MC);
  lcd.drawString(String("v") + FW_VERSION, 160, 228);
  present();
  hw.fillRect(8, 32, 148, 148, TFT_WHITE);
  hw.qrcode(url, 12, 36, 140, 3);
}

// =================================================================
//                          INPUT
// =================================================================

void goPage(int p, int slide = 0) {
  page = (p + NUM_PAGES) % NUM_PAGES;
  fullRedraw();
  slideDir = slide;
  present();
}

void checkTouch() {
  static bool down = false;
  static int x0 = 0, y0 = 0, xLast = 0, yLast = 0, upCount = 0;
  static uint32_t t0 = 0;
  int32_t x, y;
  bool touched = hw.getTouch(&x, &y);
  static bool consumed = false;         // this press already did its job (opened settings)
  if (touched) {
    upCount = 0;
    if (!down) { down = true; consumed = false; x0 = x; y0 = y; t0 = millis(); }
    xLast = x; yLast = y;
    lastTouchMs = millis();
    // holding still for 1.5 s opens settings right away, without waiting for the finger to lift
    if (!consumed && !settingsShown && millis() - t0 > 1500 && abs(x - x0) < 25 && abs(y - y0) < 25) {
      consumed = true;
      drawSettingsScreen(false);
    }
  } else if (down) {
    if (++upCount < 3) return;          // debounce release
    down = false;
    if (consumed) return;
    uint32_t held = millis() - t0;
    if (held < 30) return;              // ignore noise
    int dx = xLast - x0, dy = yLast - y0;
    if (settingsShown) { settingsShown = false; fullRedraw(); return; }
    if (bannerOn && y0 < 34 && abs(dx) < 50 && abs(dy) < 40) { closeBanner(); return; }
    bool swipeH = abs(dx) > 50 && abs(dx) >= abs(dy);
    bool swipeV = abs(dy) > 40 && abs(dy) > abs(dx);
    if (page == P_POTA && !swipeH && potaTouch(x0, y0, dy, swipeV)) return;
    if (swipeH) goPage(dx < 0 ? page + 1 : page - 1, dx < 0 ? 1 : -1);   // swipe left = next, right = previous
    else if (!swipeV) goPage(page + 1, 1);                               // tap = next
  }
}

void checkButton() {
  if (digitalRead(PIN_BOOT) != LOW) return;
  uint32_t t0 = millis();
  while (digitalRead(PIN_BOOT) == LOW) {
    if (millis() - t0 > 5000) {
      drawMessage("Forgetting Wi-Fi...", "Restarting into setup", "");
      WiFiManager wm;
      wm.resetSettings();
      delay(1500);
      ESP.restart();
    }
    delay(20);
  }
  if (millis() - t0 > 50) {
    screenMode = (screenMode + 1) & 3;
    prefs.putUChar("mode", screenMode);
    applyScreenMode();
    if (settingsShown) drawSettingsScreen(!configured);
    else fullRedraw();
  }
}

const char* resetReasonText() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "power on";
    case ESP_RST_SW:       return "restart";
    case ESP_RST_PANIC:    return "CRASH (panic)";
    case ESP_RST_INT_WDT:  return "CRASH (interrupt watchdog)";
    case ESP_RST_TASK_WDT: return "CRASH (task watchdog)";
    case ESP_RST_WDT:      return "CRASH (watchdog)";
    case ESP_RST_BROWNOUT: return "LOW POWER (brownout)";
    case ESP_RST_EXT:      return "reset button";
    default:               return "other";
  }
}

// startup screen: HR4NT emblem with a status line under it
void drawBoot(const String& status) {
  static bool logoDrawn = false;
  if (!logoDrawn) {
    hw.fillScreen(real(C_BG));
    hw.drawJpg(LOGO_JPG, sizeof(LOGO_JPG), 58, 4);
    logoDrawn = true;
  }
  hw.fillRect(0, 210, 320, 30, real(C_BG));
  hw.setFont(&fonts::Font2); hw.setTextColor(real(C_CYAN), real(C_BG)); hw.setTextDatum(D_MC);
  hw.drawString(status, 160, 220);
  hw.setFont(&fonts::Font0); hw.setTextColor(real(C_DIM), real(C_BG));
  hw.drawString(String(configured ? CALLSIGN : "HR4NT") + "  " + bootNote, 160, 233);
}

bool portalRan = false;
void onPortalStart(WiFiManager*) {
  portalRan = true;
  // two QR codes: the first joins the setup network, the second opens the setup page
  lcd.fillScreen(C_BG);
  lcd.fillRect(0, 0, 320, 22, C_HEADER);
  setFont(&fonts::Font2, C_WHITE, C_HEADER, D_ML);
  lcd.drawString("WI-FI SETUP", 6, 11);
  for (int i = 0; i < 2; i++) {
    int x = i == 0 ? 22 : 178;
    setFont(&fonts::Font2, C_ORANGE, C_BG, D_MC);
    lcd.drawString(i == 0 ? "1. Join this Wi-Fi" : "2. Open setup page", x + 60, 36);
  }
  setFont(&fonts::Font2, C_WHITE, C_BG, D_MC);
  lcd.drawString(String("Or join ") + SETUP_AP, 160, 186);
  lcd.drawString("then open 192.168.4.1 in your browser", 160, 204);
  setFont(&fonts::Font0, C_GREY, C_BG, D_MC);
  lcd.drawString("Pick your 2.4 GHz home network, enter its password", 160, 226);
  present();
  for (int i = 0; i < 2; i++) {
    int x = i == 0 ? 22 : 178;
    hw.fillRect(x, 48, 120, 120, TFT_WHITE);
    if (i == 0) hw.qrcode(String("WIFI:T:nopass;S:") + SETUP_AP + ";;", x + 4, 52, 112, 3);
    else        hw.qrcode("http://192.168.4.1/", x + 4, 52, 112, 3);
  }
}

// =================================================================
//                          MAIN
// =================================================================

void setup() {
  Serial.begin(115200);
  ledsOff();
  pinMode(PIN_BOOT, INPUT_PULLUP);
  dataLock = xSemaphoreCreateMutex();

  prefs.begin("hamdisp", false);
  screenMode = prefs.getUChar("mode", 0);
  potaBand = prefs.getUChar("potaBand", 0) % 6;
  potaMode = prefs.getUChar("potaMode", 0) % 4;
  loadSettings();
  if (prefs.getString("fw", "") != FW_VERSION) {
    prefs.putString("fw", FW_VERSION);
    prefs.putUInt("crashes", 0);
    prefs.putString("lastwhy", "");
  }

  detectScreen();
  applyScreenMode();
  hw.setBrightness(255);
  analogSetPinAttenuation(PIN_LDR, ADC_0db);
  initSpeaker();   // most sensitive range; the sensor's swing is small
  // the canvas is allocated first, while memory is still in one piece
  lcd.setColorDepth(8);
  canvasOk = lcd.createSprite(320, 240) != nullptr && lcd.createPalette();
  themeIndex = prefs.getUChar("theme", 0) % NUM_THEMES;
  if (canvasOk) applyTheme();
  else Serial.println("Canvas allocation failed");

  // remember how the last restart happened, so a crash can be reported
  String why = resetReasonText();
  uint32_t crashes = prefs.getUInt("crashes", 0);
  if (why.startsWith("CRASH") || why.startsWith("LOW")) {
    crashes++;
    prefs.putUInt("crashes", crashes);
    prefs.putString("lastwhy", why);
  }
  bootNote = String("v") + FW_VERSION + "  last restart: " + why;
  drawBoot("Connecting to Wi-Fi...");
  uint32_t logoShown = millis();

  WiFiManager wm;
  wm.setAPCallback(onPortalStart);
  wm.setConfigPortalTimeout(0);
  wm.setTitle("HR4NT Shack Dashboard");
  if (!wm.autoConnect(SETUP_AP)) ESP.restart();
  if (portalRan) {                   // start clean after Wi-Fi setup so the settings page answers right away
    drawMessage("Wi-Fi saved", "Restarting...", "");
    esp_ota_mark_app_valid_cancel_rollback();
    delay(1500);
    ESP.restart();
  }

  startWebServer();
  if (!configured) {                 // first run: wait here until the owner saves settings
    drawSettingsScreen(true);
    for (;;) { server.handleClient(); checkButton(); confirmFirmwareIfStable(); delay(5); }
  }

  configTzTime(TZS[tzIndex].posix, "pool.ntp.org", "time.nist.gov");
  disableCore0WDT();   // long orbit math runs on core 0; WiFi still has priority
  while (millis() - logoShown < 1500) delay(20);   // let the emblem be seen
  drawBoot("Connected - getting data...");

  fetchTaskOk = xTaskCreatePinnedToCore(fetchTask, "fetch", 24576, nullptr, 1, nullptr, 0) == pdPASS;

  // give the first fetch a moment so page 1 is not empty
  uint32_t t = millis();
  while (millis() - t < 8000 && !lastHamqslOk) delay(100);
  lastTouchMs = millis();
  fullRedraw();
}

void loop() {
  if (parkReq && updState == UPD_IDLE) { loopParked = true; delay(10); return; }   // canvas is lent out
  if (redrawReq) { redrawReq = false; if (!settingsShown) fullRedraw(); }   // the settings QR is drawn straight on the panel
  server.handleClient();
  serviceBrightness();
  serviceAlerts();
  confirmFirmwareIfStable();
  static bool wasUpdating = false;
  if (updState != UPD_IDLE) { wasUpdating = true; loopParked = true; drawUpdateScreen(); delay(50); return; }
  if (wasUpdating) { wasUpdating = false; updShown = -1; settingsShown = false; fullRedraw(); }
  checkButton();
  checkTouch();

  if (settingsShown) {                         // settings QR stays up until tapped or idle
    if (millis() - lastTouchMs > IDLE_RETURN_MS) { settingsShown = false; goPage(P_MAIN); }
    delay(15);
    return;
  }

  // back to page 1 after a while without touches
  if (page != P_MAIN && millis() - lastTouchMs > IDLE_RETURN_MS) goPage(P_MAIN);

  // new data for the page on screen
  if (pageVersion[page] != drawnVersion) {
    bool live = (page == P_SATS || page == P_DX);
    if (!live || millis() - lastPeriodicDraw > 5000) {
      drawnVersion = pageVersion[page];
      if (page == P_MAIN) { drawPage(); }
      else if (page != P_MAP) { clearBody(); drawPage(); lastPeriodicDraw = millis(); }
    }
  }

  // clocks and periodic refreshes
  time_t now = time(nullptr);
  struct tm t;
  localtime_r(&now, &t);
  if (t.tm_sec != lastSec) {
    lastSec = t.tm_sec;
    if (page == P_MAIN) drawClocks();
    if (t.tm_min != lastMin) {
      lastMin = t.tm_min;
      drawHeaderClock();
      if (page == P_SUNMOON) { clearBody(); drawPage(); }
    }
  }
  if (page == P_MAP && millis() - lastPeriodicDraw > 5UL * 60UL * 1000UL) {
    drawPage();
    lastPeriodicDraw = millis();
  }
  if (bannerOn && canvasDirty && dirtyY0 < 30) drawBanner();   // keep the banner on top of fresh drawing
  if (canvasDirty) present();
  delay(15);
}
