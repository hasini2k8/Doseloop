/*
 * DoseLoop wearable for the Waveshare ESP32-S3-Touch-LCD-1.47 + MPU6050 + MAX30102, single file.
 *
 * Counts reps from an MPU6050 worn on the wrist, shows the count on the 1.47" screen, and
 * sends each rep over USB to the DoseLoop app's "Wearable" option (Chrome or Edge).
 *
 * Wiring (the board's I2C header, shared with its onboard IMU and clock):
 *   MPU6050 VCC -> 3V3 (never 5V)   GND -> GND
 *   MPU6050 SDA -> GPIO11           SCL -> GPIO10
 *   MPU6050 AD0 -> GND (address 0x68). XDA, XCL, INT: not connected.
 *   MAX30102 VIN -> 3V3, GND -> GND, SDA -> GPIO11, SCL -> GPIO10 (same pins as the MPU6050;
 *   address 0x57, INT not connected).
 *   Do not use GPIO21, 38-40, 45, 46 (screen) or 41, 42, 47, 48 (touch).
 *
 * Arduino IDE: board "ESP32S3 Dev Module", USB CDC On Boot: Enabled, Flash Size 16MB,
 *              Partition Scheme "16M Flash (3MB APP/9.9MB FATFS)" (not an "ESP SR" one).
 * Libraries: "GFX Library for Arduino" (moononournation) and "SparkFun MAX3010x Pulse and
 * Proximity Sensor Library" (used only to read the sensor). Nothing else to copy. (The SparkFun library prints an
 * "I2C_BUFFER_LENGTH redefined" warning on ESP32: harmless.)
 * Tools -> PSRAM: OPI PSRAM (the screen buffer uses it).
 *
 * Wi-Fi (optional): open the Serial Monitor at 115200 baud, type WIFI and follow the prompts
 * (pick your network by number, then type its password). The watch remembers it and then
 * sends its readings about once a second to DOSELOOP_URL/api/device, shown on the website's
 * "Wearable" page. Also: WIFI? (status), WIFI SCAN, WIFI ON / WIFI OFF, WIFI FORGET.
 * 2.4 GHz networks only; university networks that need a username (eduroam) will not work,
 * so use a phone hotspot or home Wi-Fi.
 *
 * Serial (115200):  board -> app  HELLO,DOSELOOP,1 | SET,START | REP,<n>,<tempo_ms>,<rom_deg>,<quality>
 *                                 PART,<rom_deg> | HR,<bpm> | SPO2,<percent> | WARN,HR_HIGH
 *                                 SET,STOP,<reps>,<partials> | WARN,MPU6050_NOT_FOUND | WARN,MAX30102_NOT_FOUND
 *                   app -> board  EX,<name> | CFG,<rom_deg>,<tempo_ms>,<target_reps>,<hr_max> | START | STOP
 */
#include <Arduino.h>
#include <Wire.h>
#include <math.h>
#include <WiFi.h>
#include <Preferences.h>
#include <time.h>
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <Arduino_GFX_Library.h>
#include "FreeSans9pt7b.h"  // smooth fonts (files next to this sketch)
#include "FreeSansBold9pt7b.h"
#include "FreeSansBold12pt7b.h"
#include "FreeSansBold24pt7b.h"
#include "MAX30105.h"
#include "hr_projection.h"  // projected heart rate, learned from this wearer's real readings
#include "body_rep.h"       // sit-to-stand: reps from the body rising, not the wrist tilting

// Heart-rate projection (hr_projection.h): replaces the flat 74 bpm on the "Measure pulse"
// screen and the website with an estimate that follows exertion, learned from this wearer's
// own reliable readings per exercise. Still display-only: never sent over USB or saved.
hrp::Projector hproj;
int projBpm = 0;          // projected bpm, updated once a second
int hpExert = 0;          // exertion level now: 0 rest, 1 light, 2 moderate, 3 hard
bool exNamed = false;     // the app has named the exercise (otherwise learned as "general")
uint32_t hpSavedAt = 0;
const char *HP_LEVEL_NAME[hrp::LEVELS] = {"rest", "light", "moderate", "hard"};

// ---------------- settings ----------------
// Wi-Fi details are not in this file: type WIFI in the Serial Monitor (115200 baud) to choose
// a network and enter its password. They are kept in the watch's own storage until changed
// there (WIFI) or cleared (WIFI FORGET), through power-offs, reboots and sketch uploads.
char wifiSsid[33] = "";
char wifiPass[64] = "";
volatile bool wifiChanged = false;  // new details saved: the Wi-Fi task reconnects with them
volatile bool wifiPaused = false;   // setting up from the serial monitor: the task stands aside
bool haveWifi() { return wifiSsid[0] != 0; }
portMUX_TYPE wifiMux = portMUX_INITIALIZER_UNLOCKED;  // guards the details and the reading sent
// The website the readings go to: the online one, or your computer running the app with
// HOST=0.0.0.0 (for example "http://192.168.1.20:4198").
const char *DOSELOOP_URL = "https://doseloop-tau.vercel.app";
// Changed without a new upload by typing URL,<address> in the Serial Monitor (kept until
// changed again, or URL RESET goes back to DOSELOOP_URL).
char doseUrl[100] = "";
volatile bool urlChanged = false;

// ---- the watch over Wi-Fi for a session: the same lines as over USB (see server/server.js) ----
// Every post carries the watch's most recent REP / PART / SET / MODE lines, numbered, and the
// server's reply carries the session's commands. Either may reach any copy of the hosted app,
// so both are repeated until the other side has them.
const int OUT_KEEP = 16;
struct OutLine { uint16_t seq; uint32_t ms; char text[64]; };
OutLine outLines[OUT_KEEP];
uint16_t outNext = 0;  // number of the next line
// Raw motion over Wi-Fi (MOTION,1 from the website): one batch of 50 readings a second.
const int ACC_KEEP = 3, ACC_PER = 50;
struct AccBatch { uint32_t ms; char data[1100]; };
AccBatch accBatches[ACC_KEEP];
uint16_t accDone = 0;  // batches finished so far
volatile bool wifiMotion = false;
// Commands from the website, run by loop() (only these: EX, CFG, START, STOP, MOTION).
char cmdQueue[8][48];
volatile uint8_t cmdPut = 0, cmdGet = 0;
bool cmdRemote = false;  // the command being run came over Wi-Fi
char bootId[12] = "";    // new each start: the server knows line numbers began again
volatile int wifiLastCode = 0;
volatile bool wifiWanted = true;  // the on-screen button turns Wi-Fi on and off (remembered)
Preferences prefs;  // last HTTP status (200 = the website got it); <0 = network error

// Board pins: Waveshare ESP32-S3-Touch-LCD-1.47 (Waveshare's Arduino example for the board).
#define LCD_DC 45
#define LCD_CS 21
#define LCD_SCK 38
#define LCD_MOSI 39
#define LCD_RST 40
#define LCD_BL 46
// The touch controller uses GPIO41, 42, 47 and 48: leave those alone.
#define I2C_SDA 11     // sensors (free header pins)
#define I2C_SCL 10
#define PIN_BUTTON 0   // BOOT button: start / stop a set
#define MPU 0x68

Arduino_DataBus *bus = new Arduino_ESP32SPI(LCD_DC, LCD_CS, LCD_SCK, LCD_MOSI, GFX_NOT_DEFINED);
Arduino_GFX *panel = new Arduino_ST7789(bus, LCD_RST, 0 /* rotation */, false /* IPS */, 172, 320, 34, 0, 34, 0);
Arduino_Canvas *canvas = new Arduino_Canvas(172, 320, panel);  // draw off-screen, then flush: no flicker
Arduino_GFX *gfx = canvas;  // what we draw on: the canvas, or the panel directly if the canvas cannot start
bool useCanvas = true;

// The screen controller on this board is a JD9853. Arduino_GFX drives it as an ST7789, but it
// needs this start-up sequence first (from Waveshare's example for the board), or it stays dark.
void jd9853Init() {
  static const uint8_t ops[] = {
    BEGIN_WRITE, WRITE_COMMAND_8, 0x11, END_WRITE, DELAY, 120,  // wake up
    BEGIN_WRITE,
    WRITE_C8_D16, 0xDF, 0x98, 0x53,
    WRITE_C8_D8, 0xB2, 0x23,
    WRITE_COMMAND_8, 0xB7, WRITE_BYTES, 4, 0x00, 0x47, 0x00, 0x6F,
    WRITE_COMMAND_8, 0xBB, WRITE_BYTES, 6, 0x1C, 0x1A, 0x55, 0x73, 0x63, 0xF0,
    WRITE_C8_D16, 0xC0, 0x44, 0xA4,
    WRITE_C8_D8, 0xC1, 0x16,
    WRITE_COMMAND_8, 0xC3, WRITE_BYTES, 8, 0x7D, 0x07, 0x14, 0x06, 0xCF, 0x71, 0x72, 0x77,
    WRITE_COMMAND_8, 0xC4, WRITE_BYTES, 12, 0x00, 0x00, 0xA0, 0x79, 0x0B, 0x0A, 0x16, 0x79, 0x0B, 0x0A, 0x16, 0x82,
    WRITE_COMMAND_8, 0xC8, WRITE_BYTES, 32,
    0x3F, 0x32, 0x29, 0x29, 0x27, 0x2B, 0x27, 0x28, 0x28, 0x26, 0x25, 0x17, 0x12, 0x0D, 0x04, 0x00,
    0x3F, 0x32, 0x29, 0x29, 0x27, 0x2B, 0x27, 0x28, 0x28, 0x26, 0x25, 0x17, 0x12, 0x0D, 0x04, 0x00,
    WRITE_COMMAND_8, 0xD0, WRITE_BYTES, 5, 0x04, 0x06, 0x6B, 0x0F, 0x00,
    WRITE_C8_D16, 0xD7, 0x00, 0x30,
    WRITE_C8_D8, 0xE6, 0x14,
    WRITE_C8_D8, 0xDE, 0x01,
    WRITE_COMMAND_8, 0xB7, WRITE_BYTES, 5, 0x03, 0x13, 0xEF, 0x35, 0x35,
    WRITE_COMMAND_8, 0xC1, WRITE_BYTES, 3, 0x14, 0x15, 0xC0,
    WRITE_C8_D16, 0xC2, 0x06, 0x3A,
    WRITE_C8_D16, 0xC4, 0x72, 0x12,
    WRITE_C8_D8, 0xBE, 0x00,
    WRITE_C8_D8, 0xDE, 0x02,
    WRITE_COMMAND_8, 0xE5, WRITE_BYTES, 3, 0x00, 0x02, 0x00,
    WRITE_COMMAND_8, 0xE5, WRITE_BYTES, 3, 0x01, 0x02, 0x00,
    WRITE_C8_D8, 0xDE, 0x00,
    WRITE_C8_D8, 0x35, 0x00,
    WRITE_C8_D8, 0x3A, 0x05,
    WRITE_COMMAND_8, 0x2A, WRITE_BYTES, 4, 0x00, 0x22, 0x00, 0xCD,
    WRITE_COMMAND_8, 0x2B, WRITE_BYTES, 4, 0x00, 0x00, 0x01, 0x3F,
    WRITE_C8_D8, 0xDE, 0x02,
    WRITE_COMMAND_8, 0xE5, WRITE_BYTES, 3, 0x00, 0x02, 0x00,
    WRITE_C8_D8, 0xDE, 0x00,
    WRITE_C8_D8, 0x36, 0x00,
    WRITE_COMMAND_8, 0x21,
    END_WRITE, DELAY, 10,
    BEGIN_WRITE, WRITE_COMMAND_8, 0x29, END_WRITE  // screen on
  };
  bus->batchOperation(ops, sizeof(ops));
}

// ======================= rep detector (DoseLoop core) =======================
#define DL_SAMPLE_HZ 50
#define ANGLE_ALPHA 0.2f
#define CAL_SAMPLES 25     // 0.5 s of stillness at the start of a set defines "rest"
#define ENTER_FRAC 0.35f
#define EXIT_FRAC 0.15f
#define VALID_FRAC 0.50f   // under half the range counts as a partial rep

struct RepConfig {
  float target_rom_deg = 80;
  uint16_t target_tempo_ms = 2000;
  uint16_t min_rep_ms = 300;
  uint16_t max_rep_ms = 10000;
};

struct Rep {
  uint16_t count, tempo_ms, rom_deg;
  uint8_t quality;  // 0-100: 50% range, 30% tempo, 20% smoothness
};

enum RepEvent { EV_NONE, EV_REP, EV_PARTIAL };

struct RepDetector {
  RepConfig cfg;
  float angle_f = 0, rest_deg = 0, cal_sum = 0, peak_deg = 0, rough_sum = 0;
  uint16_t cal_n = 0, rough_n = 0, count = 0, partials = 0;
  bool moving = false;
  uint32_t t_rest_ms = 0;

  // Start a new set with this configuration (forgets the last set).
  void reset(const RepConfig &c) {
    *this = RepDetector();
    cfg = c;
  }

  static float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }

  uint8_t score(float peak, uint32_t tempo_ms, float roughness) const {
    float rom = clampf(peak / cfg.target_rom_deg, 0, 1) * 100;
    float r = (float)tempo_ms / cfg.target_tempo_ms, tempo;
    if (r < 0.7f) tempo = clampf((r - 0.3f) / 0.4f, 0, 1) * 100;
    else if (r > 1.5f) tempo = clampf((3.0f - r) / 1.5f, 0, 1) * 100;
    else tempo = 100;
    float smooth = clampf((0.5f - roughness) / 0.45f, 0, 1) * 100;
    return (uint8_t)(0.5f * rom + 0.3f * tempo + 0.2f * smooth + 0.5f);
  }

  RepEvent update(float ax, float ay, float az, uint32_t t_ms, Rep &out) {
    float mag = sqrtf(ax * ax + ay * ay + az * az);
    if (mag < 0.1f) return EV_NONE;
    float angle = atan2f(sqrtf(ay * ay + az * az), ax) * 57.29578f;

    if (cal_n < CAL_SAMPLES) {
      cal_sum += angle;
      cal_n++;
      rest_deg = angle_f = cal_sum / cal_n;
      t_rest_ms = t_ms;
      return EV_NONE;
    }
    angle_f += ANGLE_ALPHA * (angle - angle_f);
    float d = fabsf(angle_f - rest_deg), rom = cfg.target_rom_deg;

    if (!moving) {
      if (d < EXIT_FRAC * rom) t_rest_ms = t_ms;
      else if (d > ENTER_FRAC * rom) {
        moving = true;
        peak_deg = d;
        rough_sum = 0;
        rough_n = 0;
      }
      return EV_NONE;
    }
    if (d > peak_deg) peak_deg = d;
    rough_sum += fabsf(mag - 1.0f);
    rough_n++;
    if (d >= EXIT_FRAC * rom) return EV_NONE;

    moving = false;
    uint32_t tempo = t_ms - t_rest_ms;
    t_rest_ms = t_ms;
    if (tempo < cfg.min_rep_ms || tempo > cfg.max_rep_ms) return EV_NONE;
    out.tempo_ms = tempo;
    out.rom_deg = (uint16_t)(peak_deg + 0.5f);
    out.quality = score(peak_deg, tempo, rough_n ? rough_sum / rough_n : 0);
    if (peak_deg < VALID_FRAC * rom) {
      partials++;
      out.count = count;
      return EV_PARTIAL;
    }
    out.count = ++count;
    return EV_REP;
  }
};

// ======================= pulse detector =======================
// Heart rate and SpO2 from MAX30102 red/IR samples (about 100 a second).
//
// Heart rate comes from the repeating rhythm of the last 8 seconds of the infrared signal
// (autocorrelation), not from picking individual peaks: a real pulse wave has a second,
// smaller bump after each beat, and peak picking counts it as an extra beat (reading double).
// Once a second the detector asks "after what delay does this signal best repeat itself?";
// that delay is one heartbeat. A clear repeat also tells it the reading is trustworthy, so
// movement, pressing and an empty sensor give no number rather than a wrong one.
//
// SpO2 comes from how strongly the red signal pulses compared with the infrared one over the
// same 8 seconds (the "ratio of ratios"), mapped with Maxim's calibration curve.
//
// Same code as firmware/esp32/pulse_detector.h, which is tested on a computer
// (firmware/test/test_pulse.cpp).

struct PulseDetector {
  static constexpr float FINGER_IR = 10000;   // below this nothing is on the sensor (empty reads ~1,300)
  static constexpr float SATURATED = 250000;  // above this the sensor is flooded (bright light)
  static const int N = 800;                   // 8 s window at 100 samples/s
  static const int MIN_N = 500;               // first estimate after 5 s
  static constexpr float MIN_QUALITY = 0.45f; // rhythm strength needed to report (0-1)
  // A real pulse changes the light by roughly 0.1-2%. Below this it is sensor noise.
  static constexpr float MIN_PULSE = 0.0004f;
  static const uint32_t NO_PULSE_MS = 6000;   // light but no pulse for this long: no finger

  // Outputs.
  int bpm = 0;           // 0 until a clear rhythm is found
  int spo2 = 0;          // 0 until a clear rhythm is found
  bool finger = false;   // something is on the sensor AND it has a pulse
  bool contact = false;  // enough light comes back (a finger, or just a reflection)
  bool moving = false;   // light changing but no clear rhythm: movement or pressing
  bool faint = false;    // something is on the sensor but its pulse is too small to measure
  float quality = 0;     // rhythm strength of the last estimate, 0-1

  // State.
  float dcIr = 0, dcRed = 0, baseIr = 0, baseRed = 0, lpIr = 0, lpRed = 0;
  float x[N], y[N];      // filtered infrared and red; the newest is at head-1
  float cx[N], cy[N];    // the window being analysed, with movement bursts removed
  uint32_t tStamp[N];
  int head = 0, count = 0, sinceEstimate = 0;
  uint32_t contactT = 0, pulseT = 0, settleT = 0;
  int bpmHist[3] = {0}, nBpm = 0;
  float ratioHist[5] = {0};
  int nRatio = 0;

  // Forget everything (the finger was removed or the sensor restarted).
  void reset() {
    bpm = spo2 = 0;
    finger = contact = moving = faint = false;
    quality = 0;
    head = count = sinceEstimate = 0;
    contactT = pulseT = settleT = 0;
    nBpm = nRatio = 0;
    lpIr = lpRed = 0;
  }

  template <class T>
  static T median(const T *v, int n) {
    T s[8];
    for (int i = 0; i < n; i++) s[i] = v[i];
    for (int i = 1; i < n; i++)
      for (int j = i; j > 0 && s[j] < s[j - 1]; j--) {
        T t = s[j];
        s[j] = s[j - 1];
        s[j - 1] = t;
      }
    return n % 2 ? s[n / 2] : (s[n / 2 - 1] + s[n / 2]) / 2;
  }

  // One sample. Returns true when a new heart-rate estimate was made.
  bool update(uint32_t ir, uint32_t red, uint32_t t_ms) {
    if (ir < FINGER_IR || ir > SATURATED) {
      if (contact) reset();
      return false;
    }
    if (!contact) {  // something just arrived: start the filters at its level
      contact = true;
      contactT = settleT = t_ms;
      dcIr = baseIr = ir;
      dcRed = baseRed = red;
    }
    // A sudden change of level (the finger shifted or was pressed) spoils the window: start again.
    if (fabsf(ir - dcIr) > 0.08f * dcIr) {
      dcIr = baseIr = ir;
      dcRed = baseRed = red;
      lpIr = lpRed = 0;
      head = count = sinceEstimate = 0;
      nRatio = 0;  // oxygen measured before the shift no longer applies
      spo2 = 0;
      settleT = t_ms;
      moving = true;
    }
    finger = t_ms - contactT < NO_PULSE_MS || (pulseT && t_ms - pulseT < NO_PULSE_MS);
    if (!finger) bpm = spo2 = 0;

    dcIr += 0.01f * (ir - dcIr);  // level, about 1 s
    dcRed += 0.01f * (red - dcRed);
    baseIr += 0.04f * (ir - baseIr);  // baseline, about 0.25 s: follows pressure changes
    baseRed += 0.04f * (red - baseRed);
    lpIr += 0.3f * ((baseIr - ir) - lpIr);  // inverted (more blood = less light) and smoothed
    lpRed += 0.3f * ((baseRed - red) - lpRed);

    if (t_ms - settleT < 1500) return false;  // let the filters settle first
    x[head] = lpIr;
    y[head] = lpRed;
    tStamp[head] = t_ms;
    head = (head + 1) % N;
    if (count < N) count++;
    if (++sinceEstimate < 100 || count < MIN_N) return false;
    sinceEstimate = 0;
    return estimate();
  }


  // Heart rate and SpO2 from the samples in the window.
  bool estimate() {
    int n = count, start = (head - n + N) % N;
    // The real time between samples (the sensor's clock is not exactly 100 a second).
    float period = (float)(tStamp[(head - 1 + N) % N] - tStamp[start]) / (n - 1);
    float mx = 0, my = 0;
    for (int i = 0; i < n; i++) {
      cx[i] = x[(start + i) % N];
      cy[i] = y[(start + i) % N];
      mx += cx[i];
      my += cy[i];
    }
    mx /= n;
    my /= n;
    // Typical pulse size: the median of the size in each second of the window. A short jolt
    // only spoils one or two seconds, so it barely moves the median.
    float blk[8];
    int nb = 0;
    for (int b0 = 0; b0 + 100 <= n && nb < 8; b0 += 100, nb++) {
      float s = 0;
      for (int i = b0; i < b0 + 100; i++) s += (cx[i] - mx) * (cx[i] - mx);
      blk[nb] = sqrtf(s / 100);
    }
    float typical = median(blk, nb);
    faint = period > 0 && typical < MIN_PULSE * dcIr;  // usually a finger pressed too hard
    if (period <= 0 || faint) {  // flat: nothing pulsing (or not skin)
      quality = 0;
      moving = false;
      return false;
    }
    // Samples far bigger than that are movement: leave them out (as zero) of both channels.
    float sxx = 0, sxy = 0;
    for (int i = 0; i < n; i++) {
      float a = cx[i] - mx, b = cy[i] - my;
      if (fabsf(a) > 3 * typical) a = b = 0;
      cx[i] = a;
      cy[i] = b;
      sxx += a * a;
      sxy += a * b;
    }
    float sd = sqrtf(sxx / n);

    // Autocorrelation for delays between 40 and 180 beats a minute; the strongest repeat wins.
    int lagMin = (int)(60000.0f / 180 / period), lagMax = (int)(60000.0f / 40 / period) + 1;
    if (lagMax > n / 2) lagMax = n / 2;
    float r[260];
    if (lagMax + 1 >= 260) lagMax = 258;
    for (int lag = lagMin - 1; lag <= lagMax + 1; lag++) {
      float s = 0;
      for (int i = 0; i + lag < n; i++) s += cx[i] * cx[i + lag];
      r[lag] = s / ((n - lag) * sd * sd);
    }
    float best = -1;
    int bestLag = 0;
    for (int lag = lagMin; lag <= lagMax; lag++)
      if (r[lag] > r[lag - 1] && r[lag] >= r[lag + 1] && r[lag] > best) {
        best = r[lag];
        bestLag = lag;
      }
    // Half-rate check: a slow answer whose half-length also repeats strongly is really two
    // beats (the strongest repeat skipped one). Use the half-length beat instead.
    if (bestLag) {
      int half = (bestLag + 1) / 2;
      float rh = -1;
      int hl = 0;
      for (int lag = half - 2; lag <= half + 2; lag++)
        if (lag >= lagMin && lag <= lagMax && r[lag] > rh) {
          rh = r[lag];
          hl = lag;
        }
      if (hl && hl > lagMin && hl < lagMax && r[hl] >= r[hl - 1] && r[hl] >= r[hl + 1] && rh > 0.75f * best) {
        bestLag = hl;
        best = rh;
      }
    }
    quality = best > 0 ? best : 0;
    moving = quality < 0.25f;
    if (quality < MIN_QUALITY || !bestLag) return false;
    pulseT = tStamp[(head - 1 + N) % N];

    // Refine the beat length between samples with a parabola through the peak.
    float a = r[bestLag - 1], b = r[bestLag], c = r[bestLag + 1], den = a - 2 * b + c;
    float shift = den < 0 ? 0.5f * (a - c) / den : 0;
    int est = (int)(60000.0f / ((bestLag + shift) * period) + 0.5f);
    for (int k = 2; k > 0; k--) bpmHist[k] = bpmHist[k - 1];
    bpmHist[0] = est;
    if (nBpm < 3) nBpm++;
    bpm = median(bpmHist, nBpm);

    // SpO2: R = (red pulse / red level) / (infrared pulse / infrared level), with the red pulse
    // measured as how strongly it follows the infrared one (sensor noise averages out).
    float R = (sxy / sxx) * dcIr / dcRed;
    // Oxygen only from very clear stretches: a muddier rhythm still gives a sound heart rate,
    // but the red/infrared ratio is easily skewed by movement.
    if (quality >= 0.55f && R > 0.2f && R < 1.8f) {
      for (int k = 4; k > 0; k--) ratioHist[k] = ratioHist[k - 1];
      ratioHist[0] = R;
      if (nRatio < 5) nRatio++;
      float rr = median(ratioHist, nRatio);
      float s = -45.060f * rr * rr + 30.354f * rr + 94.845f;  // Maxim's calibration
      spo2 = s > 100 ? 100 : (s < 70 ? 0 : (int)(s + 0.5f));
    }
    return true;
  }
};

// ======================= sketch =======================
RepDetector rd;
// Sit-to-stand barely tilts the wrist, so it is counted from the body rising instead (body_rep.h).
body::Counter bc;
bool bodyMode = false;       // this set counts with bc (chosen from the exercise name at set start)
bool motionStream = false;   // MOTION,1 over USB: print every accelerometer reading (for tuning)
uint16_t repCount() { return bodyMode ? bc.count : rd.count; }
uint16_t partialCount() { return bodyMode ? bc.partials : rd.partials; }
RepConfig cfg;
bool mpuOk = false, setActive = false;
int targetReps = 10;
char exercise[40] = "Bicep curl";
uint8_t lastQuality = 0;
uint16_t lastTempo = 0, lastRom = 0;
uint32_t buzzUntil = 0;

// Live sensor readings, shown on the screen all the time.
float liveAx = 0, liveAy = 0, liveAz = 0;
float liveTilt = 0;     // tilt of the sensor's X axis from vertical, degrees (smoothed)
bool liveFresh = false; // a reading arrived in the last half second
uint32_t lastReadMs = 0;

// Heart rate and blood oxygen (MAX30102).
MAX30105 ox;
bool oxOk = false, finger = false;
int hr = 0, spo2 = 0;  // 0 = no reading yet
int hrMax = 130;       // the app sends the participant's limit in CFG

// Send one protocol line to the app over USB.
void send(const char *line) {
  Serial.print(line);
  Serial.print('\n');
  // The lines a session needs also go out over Wi-Fi.
  if (strncmp(line, "REP,", 4) && strncmp(line, "PART,", 5) && strncmp(line, "SET,", 4) && strncmp(line, "MODE,", 5)) return;
  portENTER_CRITICAL(&wifiMux);
  OutLine &o = outLines[outNext % OUT_KEEP];
  o.seq = outNext++;
  o.ms = millis();
  strncpy(o.text, line, sizeof(o.text) - 1);
  o.text[sizeof(o.text) - 1] = 0;
  portEXIT_CRITICAL(&wifiMux);
}

// (This board has no buzzer or spare LED, so feedback is on the screen only.)
void flash(uint8_t, uint8_t, uint8_t, uint32_t) {}

// Write one MPU6050 register.
void mpuWrite(uint8_t reg, uint8_t val) {
  Wire.beginTransmission(MPU);
  Wire.write(reg);
  Wire.write(val);
  Wire.endTransmission();
}

// Wake the MPU6050 and set its filter and range; false if it does not answer.
bool mpuInit() {
  Wire.beginTransmission(MPU);
  if (Wire.endTransmission() != 0) return false;
  mpuWrite(0x6B, 0x00);  // wake up
  mpuWrite(0x1A, 0x04);  // 20 Hz low-pass filter
  mpuWrite(0x1C, 0x08);  // +-4 g
  return true;
}

// Read the acceleration in g; false if the read failed.
bool mpuRead(float &ax, float &ay, float &az) {
  Wire.beginTransmission(MPU);
  Wire.write(0x3B);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(MPU, 6) != 6) return false;
  int16_t x = (Wire.read() << 8) | Wire.read();
  int16_t y = (Wire.read() << 8) | Wire.read();
  int16_t z = (Wire.read() << 8) | Wire.read();
  ax = x / 8192.0f;
  ay = y / 8192.0f;
  az = z / 8192.0f;
  return true;
}

// MAX30102: 400 samples a second averaged in fours = 100 a second, read from the sensor's
// buffer and fed to the pulse detector with their own timing (10 ms apart), so the screen
// drawing cannot distort the beat intervals.
PulseDetector pulse;
uint32_t lastIr = 0, lastRed = 0;  // latest raw readings, for the status line
uint32_t oxLastSample = 0;          // when the pulse sensor last delivered a reading
uint16_t oxRestarts = 0;
bool rawStream = false;  // RAW,1 over USB: print every pulse-sensor reading (for checking the signal)

bool oxReg(uint8_t reg, uint8_t &val);

// Start (or restart) the MAX30102 pulse sensor with the wrist settings.
void oxSetup() {
  oxLastSample = millis();
  if (!(oxOk = ox.begin(Wire, I2C_SPEED_STANDARD))) return;
  // Worn on the wrist (like a watch): the pulse there is 5-10x smaller than at a fingertip, so
  // the LEDs run brighter (about 16 mA) for a cleaner signal, with the 8192 nA range so the
  // brighter light does not hit the sensor's maximum.
  ox.setup(80 /* LED level */, 4 /* averaging */, 2 /* red + IR */, 400 /* samples/s */, 411 /* pulse width */, 8192 /* range */);
  uint8_t clear;
  oxReg(0x00, clear);  // clear the power-up flag, so a later one means a real power dip
}

// Reads the sensor's own 32-reading buffer directly. (The SparkFun library keeps only 4
// readings, so whenever the screen is being redrawn some would be overwritten and lost,
// which throws off the beat timing.) Readings the sensor itself had to drop are counted
// from its overflow register, so the time between readings stays right.
#define OX_ADDR 0x57
uint32_t oxLost = 0;
// The sensor's clock is not exactly 100 readings a second (this one runs at about 103.5), so
// the real time between readings is measured and used, keeping heart rate accurate.
double oxPeriod = 10.0, oxTf = 0;
uint32_t oxCalStart = 0, oxCalCount = 0;

// Read one MAX30102 register; false if the sensor did not answer.
bool oxReg(uint8_t reg, uint8_t &val) {
  Wire.beginTransmission(OX_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(OX_ADDR, 1) != 1) return false;
  val = Wire.read();
  return true;
}

// One pulse-sensor reading: timed at the measured rate and fed to the pulse detector.
void oxSample(uint32_t red, uint32_t ir) {
  lastIr = ir;
  lastRed = red;
  if (!oxCalStart) oxCalStart = millis();
  if (++oxCalCount >= 500) {  // every ~5 s: readings per millisecond since the last check
    double p = (double)(millis() - oxCalStart) / oxCalCount;
    if (p > 8.5 && p < 11.5) oxPeriod = 0.7 * oxPeriod + 0.3 * p;
    oxCalStart = millis();
    oxCalCount = 0;
  }
  oxTf += oxPeriod;
  pulse.update(ir, red, (uint32_t)oxTf);
  if (rawStream) {
    char r[32];
    snprintf(r, sizeof(r), "R,%lu,%lu", (unsigned long)ir, (unsigned long)red);
    send(r);
  }
}

// Read every new pulse-sensor reading; restart the sensor if readings stop.
void oxPoll() {
  if (!oxOk) return;
  // 100 readings a second are expected. None for a second means the connection dropped
  // (usually a loose SDA/SCL wire): forget the stale reading and restart the sensor.
  if (millis() - oxLastSample > 1000) {
    pulse.reset();
    finger = false;
    hr = spo2 = 0;
    lastIr = lastRed = 0;
    oxRestarts++;
    uint8_t st;
    if (!oxReg(0x00, st)) send("WARN,MAX30102_RESTART,reason=no_answer");  // wire or connection
    else if (st & 0x01) send("WARN,MAX30102_RESTART,reason=power_dip");  // the sensor lost power and reset
    else send("WARN,MAX30102_RESTART,reason=stalled");
    oxSetup();  // if the sensor does not answer, oxOk goes false and loop() retries every 3 s
    return;
  }
  uint8_t wr, ovf, rp;
  if (!oxReg(0x04, wr) || !oxReg(0x05, ovf) || !oxReg(0x06, rp)) return;
  int n = (wr - rp) & 0x1F;
  ovf &= 0x1F;
  if (ovf) {  // the buffer filled up and the sensor dropped this many readings
    n = 32;
    oxTf += oxPeriod * ovf;
    oxCalStart = 0;  // readings were dropped: restart the rate measurement
    oxLost += ovf;
  }
  if (!n) return;
  oxLastSample = millis();
  Wire.beginTransmission(OX_ADDR);
  Wire.write(0x07);  // FIFO data: 3 bytes red, then 3 bytes infrared, per reading
  if (Wire.endTransmission(false) != 0) return;
  while (n > 0) {
    int k = n > 5 ? 5 : n;  // 30 bytes at a time fits the I2C buffer
    if (Wire.requestFrom(OX_ADDR, k * 6) != k * 6) return;
    for (int i = 0; i < k; i++) {
      uint32_t red = ((uint32_t)Wire.read() << 16) | ((uint32_t)Wire.read() << 8) | Wire.read();
      uint32_t ir = ((uint32_t)Wire.read() << 16) | ((uint32_t)Wire.read() << 8) | Wire.read();
      oxSample(red & 0x3FFFF, ir & 0x3FFFF);
    }
    n -= k;
  }
  finger = pulse.finger;
  hr = pulse.bpm;
  spo2 = pulse.spo2;
}

// Start a set (from the app or the BOOT button).
void setStart() {
  rd.reset(cfg);
  bodyMode = body::usesBody(exercise);
  bc.reset(35, cfg.target_tempo_ms);  // the wrist rises about 35 cm standing up
  send(bodyMode ? "MODE,body" : "MODE,tilt");  // body: REP ranges are rise heights in cm
  setActive = true;
  lastQuality = 0;
  lastTempo = lastRom = 0;
  send("SET,START");
  flash(0, 0, 60, 120);  // blue: set started
}

// End the set and report its reps and partial reps.
void setStop() {
  char buf[40];
  setActive = false;
  snprintf(buf, sizeof(buf), "SET,STOP,%u,%u", repCount(), partialCount());
  send(buf);
}

extern bool pulseMode;  // defined with the pulse screen below
extern uint32_t simStartMs;

// ---------- Wi-Fi setup from the Serial Monitor ----------
// WIFI          list the networks in range, pick one by number or name, then type its password
// WIFI?         what is saved and whether it is connected (never shows the password)
// WIFI SCAN     list the networks in range
// WIFI ON/OFF   same as tapping the pill at the top of the screen
// WIFI FORGET   clear the saved network
// The app never sends these, and it ignores the watch's replies.
enum WifiStep { WF_IDLE, WF_NAME, WF_PASS };
WifiStep wfStep = WF_IDLE;
uint32_t wfSince = 0;
char wfName[33];
char scanNames[15][33];
int scanCount = 0;

// Names that differ only in apostrophe style or letter case are the same network to a person
// (an iPhone's hotspot is "name’s iPhone" with a curly apostrophe); not to Wi-Fi.
void looseName(const char *in, char *out, size_t n) {
  size_t o = 0;
  for (size_t i = 0; in[i] && o + 1 < n; i++) {
    unsigned char c = in[i];
    if (c == 0xE2 && (unsigned char)in[i + 1] == 0x80 && ((unsigned char)in[i + 2] == 0x98 || (unsigned char)in[i + 2] == 0x99)) {
      out[o++] = '\'';  // UTF-8 curly apostrophes
      i += 2;
    } else if (c == '`') {
      out[o++] = '\'';
    } else {
      out[o++] = tolower(c);
    }
  }
  out[o] = 0;
}

// List the 2.4 GHz networks in range (numbered, for picking one).
void wifiScan() {
  wifiPaused = true;
  vTaskDelay(pdMS_TO_TICKS(400));  // let the Wi-Fi task stand aside
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  send("Looking for networks (2.4 GHz only)...");
  int n = WiFi.scanNetworks();
  scanCount = 0;
  for (int i = 0; i < n && scanCount < 15; i++) {
    String s = WiFi.SSID(i);
    if (!s.length()) continue;  // hidden network
    bool dup = false;
    for (int k = 0; k < scanCount; k++) dup |= strcmp(scanNames[k], s.c_str()) == 0;
    if (dup) continue;
    strncpy(scanNames[scanCount], s.c_str(), 32);
    scanNames[scanCount][32] = 0;
    char m[80];
    snprintf(m, sizeof(m), "  %d. %s  (signal %d dBm)", scanCount + 1, scanNames[scanCount], (int)WiFi.RSSI(i));
    send(m);
    scanCount++;
  }
  WiFi.scanDelete();
  if (!scanCount) send("  No networks found. Turn the hotspot on (iPhone: Maximize Compatibility on) and type WIFI again.");
}

// Report the saved network and the connection (never the password).
void wifiStatus() {
  char m[140];
  if (!haveWifi()) {
    send("WIFI? No network saved. Type WIFI to set one up.");
    return;
  }
  snprintf(m, sizeof(m), "WIFI? Saved network: %s | password: %u characters | switch: %s", wifiSsid, (unsigned)strlen(wifiPass), wifiWanted ? "on" : "off");
  send(m);
  if (WiFi.status() == WL_CONNECTED) snprintf(m, sizeof(m), "WIFI? Connected: %s, signal %d dBm, last upload %d", WiFi.localIP().toString().c_str(), (int)WiFi.RSSI(), (int)wifiLastCode);
  else snprintf(m, sizeof(m), "WIFI? Not connected (%s)", !wifiWanted ? "switched off" : WiFi.status() == WL_NO_SSID_AVAIL ? "network not in range or not 2.4 GHz" : WiFi.status() == WL_CONNECT_FAILED ? "password rejected" : "trying");
  send(m);
}

// Save a network on the board and connect to it.
void wifiSave(const char *name, const char *pass) {
  prefs.putString("ssid", name);
  prefs.putString("pass", pass);
  portENTER_CRITICAL(&wifiMux);
  strncpy(wifiSsid, name, sizeof(wifiSsid) - 1);
  wifiSsid[sizeof(wifiSsid) - 1] = 0;
  strncpy(wifiPass, pass, sizeof(wifiPass) - 1);
  wifiPass[sizeof(wifiPass) - 1] = 0;
  portEXIT_CRITICAL(&wifiMux);
  wifiWanted = true;
  prefs.putBool("wifi", true);
  wifiChanged = true;
  wifiPaused = false;
}

// Leave Wi-Fi setup with a message.
void wifiSetupEnd(const char *msg) {
  wfStep = WF_IDLE;
  wifiPaused = false;
  if (msg) send(msg);
}

// Cancel Wi-Fi setup after a minute without an answer.
void wifiSetupTimeout(uint32_t now) {
  if (wfStep != WF_IDLE && now - wfSince > 60000) wifiSetupEnd("Wi-Fi setup timed out; nothing changed. Type WIFI to start again.");
}

// Returns true when the line was for Wi-Fi setup.
bool wifiCommand(const char *line) {
  if (wfStep == WF_NAME) {
    wfSince = millis();
    if (!strcasecmp(line, "cancel")) return wifiSetupEnd("Cancelled; nothing changed."), true;
    char want[40], have[40];
    const char *pick = nullptr;
    int k = atoi(line);
    bool number = k > 0 && k <= scanCount && strspn(line, "0123456789") == strlen(line);
    if (number) pick = scanNames[k - 1];
    for (int i = 0; !pick && i < scanCount; i++)
      if (!strcmp(scanNames[i], line)) pick = scanNames[i];
    looseName(line, want, sizeof(want));
    for (int i = 0; !pick && i < scanCount; i++) {
      looseName(scanNames[i], have, sizeof(have));
      if (!strcmp(want, have)) {
        pick = scanNames[i];
        char m[90];
        snprintf(m, sizeof(m), "Using the exact name the network broadcasts: %s", pick);
        send(m);
      }
    }
    if (!pick) {
      if (strlen(line) > 32) return send("That name is too long (32 characters at most). Type the number or the name:"), true;
      pick = line;
      send("That network is not in range right now; saving the name as typed.");
    }
    strncpy(wfName, pick, sizeof(wfName) - 1);
    wfName[sizeof(wfName) - 1] = 0;
    wfStep = WF_PASS;
    char m[100];
    snprintf(m, sizeof(m), "Password for %s? (8-63 characters; type NONE for an open network, or cancel)", wfName);
    send(m);
    return true;
  }
  if (wfStep == WF_PASS) {
    wfSince = millis();
    if (!strcasecmp(line, "cancel")) return wifiSetupEnd("Cancelled; nothing changed."), true;
    const char *pass = !strcmp(line, "NONE") ? "" : line;
    size_t n = strlen(pass);
    if (n && (n < 8 || n > 63)) return send("A Wi-Fi password is 8 to 63 characters. Type it again (or cancel):"), true;
    wifiSave(wfName, pass);
    wfStep = WF_IDLE;
    char m[100];
    snprintf(m, sizeof(m), "WIFI,SAVED,%s (connecting now; it stays saved until you change it)", wfName);
    send(m);
    return true;
  }
  // Commands, ignoring case and "WIFI ON" vs "WIFI,ON".
  char cmd[24];
  size_t n = strlen(line);
  if (n > sizeof(cmd) - 1 || strncasecmp(line, "WIFI", 4)) return false;
  for (size_t i = 0; i <= n; i++) cmd[i] = line[i] == ',' ? ' ' : toupper((unsigned char)line[i]);
  if (!strcmp(cmd, "WIFI")) {
    wifiScan();
    wfStep = WF_NAME;
    wfSince = millis();
    send("Type the number of your network (or its exact name), then press Enter. Type cancel to stop.");
  } else if (!strcmp(cmd, "WIFI?") || !strcmp(cmd, "WIFI STATUS")) {
    wifiStatus();
  } else if (!strcmp(cmd, "WIFI SCAN")) {
    wifiScan();
    wifiPaused = false;
  } else if (!strcmp(cmd, "WIFI ON") || !strcmp(cmd, "WIFI OFF")) {
    wifiWanted = cmd[6] == 'N';
    prefs.putBool("wifi", wifiWanted);
    send(wifiWanted ? "WIFI,ON" : "WIFI,OFF");
  } else if (!strcmp(cmd, "WIFI FORGET")) {
    prefs.remove("ssid");
    prefs.remove("pass");
    portENTER_CRITICAL(&wifiMux);
    wifiSsid[0] = wifiPass[0] = 0;
    portEXIT_CRITICAL(&wifiMux);
    wifiChanged = true;
    send("WIFI,FORGOTTEN: no network saved. Type WIFI to set one up.");
  } else {
    return false;  // e.g. the watch's own WIFI,ON lines echoed back: not a command
  }
  return true;
}

// HRMODEL?: what the projection has learned (median bpm and readings per exertion level).
void hrModelReport() {
  char b[160];
  snprintf(b, sizeof(b), "HRMODEL? now: %s (%s), exertion %s, projected %d bpm, real %d bpm, resting %.0f bpm",
           exNamed ? exercise : "general", exNamed ? "named by the app" : "no exercise named", HP_LEVEL_NAME[hpExert], projBpm, hr, hproj.rest());
  send(b);
  for (int e = 0; e < hrp::EXERCISES; e++) {
    if (e && !hproj.m.names[e][0]) continue;
    int len = snprintf(b, sizeof(b), "HRMODEL? %s:", e ? hproj.m.names[e] : "general");
    for (int l = 0; l < hrp::LEVELS; l++) {
      const hrp::Slot &sl = hproj.m.slot[e][l];
      if (sl.n >= 3) len += snprintf(b + len, sizeof(b) - len, " %s %.0f (n=%d)", HP_LEVEL_NAME[l], hrp::medianOf(sl.bpm, sl.n), sl.n);
      else len += snprintf(b + len, sizeof(b) - len, " %s %.0f* (n=%d)", HP_LEVEL_NAME[l], hproj.target(e, l), sl.n);
    }
    send(b);
  }
  send("HRMODEL? * = default (fewer than 3 real readings yet)");
}

// Handle one command line from the app or the Serial Monitor.
void handleLine(const char *line) {
  unsigned rom, tempo, reps, hrLimit;
  if (wifiCommand(line)) return;
  if (!strcasecmp(line, "HRMODEL?") || !strcasecmp(line, "HRMODEL")) return hrModelReport();
  if (!strcasecmp(line, "HRMODEL FORGET")) {
    hproj.clear();
    prefs.putBytes("hrp", &hproj.m, sizeof(hproj.m));
    hproj.dirty = false;
    send("HRMODEL,FORGOTTEN: projections start again from the defaults");
    return;
  }
  if (strcmp(line, "PULSE,1") == 0 || strcmp(line, "PULSE,0") == 0) {  // same as the Measure pulse button
    pulseMode = line[6] == '1';
    if (pulseMode) simStartMs = millis();
    return;
  }
  if (strncmp(line, "BL,", 3) == 0) {  // backlight brightness 0-255 (for testing)
    analogWrite(LCD_BL, constrain(atoi(line + 3), 0, 255));
    return;
  }
  if (strcmp(line, "MOTION,1") == 0 || strcmp(line, "MOTION,0") == 0) {  // raw accelerometer readings on/off
    if (cmdRemote) wifiMotion = line[7] == '1';  // from the website: batches over Wi-Fi
    else motionStream = line[7] == '1';          // from the Serial Monitor: ACC lines over USB
    return;
  }
  if (!strcasecmp(line, "URL?")) {
    char b[140];
    snprintf(b, sizeof(b), "URL,%s", doseUrl);
    return send(b);
  }
  if (!strncasecmp(line, "URL,", 4) || !strcasecmp(line, "URL RESET")) {
    const char *u = !strcasecmp(line, "URL RESET") ? DOSELOOP_URL : line + 4;
    if (strncmp(u, "http://", 7) && strncmp(u, "https://", 8)) return send("URL,ERROR,the address must start with http:// or https://");
    portENTER_CRITICAL(&wifiMux);
    strncpy(doseUrl, u, sizeof(doseUrl) - 1);
    doseUrl[sizeof(doseUrl) - 1] = 0;
    size_t n = strlen(doseUrl);
    while (n && doseUrl[n - 1] == '/') doseUrl[--n] = 0;
    portEXIT_CRITICAL(&wifiMux);
    if (u == DOSELOOP_URL) prefs.remove("url");
    else prefs.putString("url", doseUrl);
    urlChanged = true;
    char b[140];
    snprintf(b, sizeof(b), "URL,SAVED,%s", doseUrl);
    return send(b);
  }
  if (strcmp(line, "RAW,1") == 0 || strcmp(line, "RAW,0") == 0) {  // raw pulse readings on/off
    rawStream = line[4] == '1';
    return;
  }
  if (strncmp(line, "EX,", 3) == 0) {  // exercise name, shown on the screen
    strncpy(exercise, line + 3, sizeof(exercise) - 1);
    exercise[sizeof(exercise) - 1] = 0;
    exNamed = true;
  } else if (strcmp(line, "START") == 0) {
    if (!setActive) setStart();
  } else if (strcmp(line, "STOP") == 0) {
    if (setActive) setStop();
  } else if (sscanf(line, "CFG,%u,%u,%u,%u", &rom, &tempo, &reps, &hrLimit) == 4 && rom >= 5 && rom <= 180 && tempo >= 300 && tempo <= 10000 && reps <= 500) {
    cfg.target_rom_deg = rom;
    cfg.target_tempo_ms = tempo;
    targetReps = reps;
    hrMax = hrLimit;
  }
}

// ---------- screen (172 x 320, portrait) ----------
// Smooth FreeSans fonts (from the Adafruit GFX library) for everything people read; the small
// built-in font only for long hints. Text with these fonts is placed by its baseline.
const int SW = 172, SH = 320;
char deviceId[24] = "";
constexpr uint16_t rgb(uint8_t r, uint8_t g, uint8_t b) { return ((r & 0xF8) << 8) | ((g & 0xFC) << 3) | (b >> 3); }
const uint16_t BG = rgb(11, 18, 32);       // deep navy
const uint16_t CARD = rgb(24, 33, 52);     // raised card
const uint16_t TRACK = rgb(44, 56, 80);    // empty part of rings and bars
const uint16_t INK = rgb(244, 246, 250);   // main text
const uint16_t MUTED = rgb(138, 151, 173); // labels
const uint16_t ACCENT = rgb(46, 196, 160); // teal: progress, buttons
const uint16_t GOOD = rgb(74, 222, 128);   // green: done
const uint16_t WARN = rgb(255, 179, 71);   // amber
const uint16_t ALERT = rgb(255, 77, 109);  // red: heart, warnings

const GFXfont *F_SMALL = &FreeSans9pt7b;
const GFXfont *F_SMALLB = &FreeSansBold9pt7b;
const GFXfont *F_MED = &FreeSansBold12pt7b;
const GFXfont *F_BIG = &FreeSansBold24pt7b;

// Width of text in a font (and size), for centring and right-aligning.
int textW(const char *s, const GFXfont *f, int size, int16_t *xoff = nullptr) {
  int16_t x1, y1;
  uint16_t w, h;
  gfx->setFont(f);
  gfx->setTextSize(size);
  gfx->getTextBounds(s, 0, 0, &x1, &y1, &w, &h);
  if (xoff) *xoff = x1;
  return w;
}

// Text centred on cx with its baseline at y (f = nullptr: the small built-in font, y = top).
void textC(const char *s, int cx, int y, const GFXfont *f, int size, uint16_t color) {
  int16_t x1;
  int w = textW(s, f, size, &x1);
  gfx->setTextColor(color);
  gfx->setCursor(cx - w / 2 - x1, y);
  gfx->print(s);
  gfx->setFont((const GFXfont *)nullptr);
  gfx->setTextSize(1);
}
// Text starting at x, baseline y.
void textL(const char *s, int x, int y, const GFXfont *f, uint16_t color) {
  gfx->setFont(f);
  gfx->setTextSize(1);
  gfx->setTextColor(color);
  gfx->setCursor(x, y);
  gfx->print(s);
  gfx->setFont((const GFXfont *)nullptr);
}
// Text ending at xr, baseline y (right-aligned).
void textR(const char *s, int xr, int y, const GFXfont *f, uint16_t color) {
  int16_t x1;
  int w = textW(s, f, 1, &x1);
  textL(s, xr - w - x1, y, f, color);
}
// Older helper still used for one-line hints: small built-in font, centred, y = top.
void centered(const char *s, int y, int size, uint16_t color) { textC(s, SW / 2, y, nullptr, size, color); }

void card(int x, int y, int w, int h) { gfx->fillRoundRect(x, y, w, h, 14, CARD); }

// A heart shape centred on (cx, cy), about 2*s wide.
void drawHeart(int cx, int cy, int s, uint16_t c) {
  gfx->fillCircle(cx - s / 2, cy - s / 4, s / 2 + 1, c);
  gfx->fillCircle(cx + s / 2, cy - s / 4, s / 2 + 1, c);
  gfx->fillTriangle(cx - s - 1, cy - s / 8, cx + s + 1, cy - s / 8, cx, cy + s, c);
}

// Ring from 12 o'clock, clockwise, frac 0..1.
void ring(int cx, int cy, int ro, int ri, float frac, uint16_t c) {
  gfx->fillArc(cx, cy, ro, ri, 0, 360, TRACK);
  if (frac <= 0) return;
  float end = 270 + 360 * (frac > 1 ? 1 : frac);
  if (end <= 360) gfx->fillArc(cx, cy, ro, ri, 270, end, c);
  else {
    gfx->fillArc(cx, cy, ro, ri, 270, 360, c);
    gfx->fillArc(cx, cy, ro, ri, 0, end - 360, c);
  }
}

// Status row at the top: a coloured dot and a word; on the exercise screen, the time first.
void wifiLine(bool withTime) {
  char w[40], t[8] = "";
  uint16_t c;
  struct tm now;
  if (withTime && getLocalTime(&now, 0)) strftime(t, sizeof(t), "%H:%M  ", &now);
  const char *state;
  if (!haveWifi()) state = "Wi-Fi not set up", c = MUTED;
  else if (!wifiWanted) state = "Offline", c = MUTED;
  else if (WiFi.status() != WL_CONNECTED) state = "Connecting", c = WARN;
  else if (wifiLastCode == 200) state = "Online", c = ACCENT;
  else if (wifiLastCode == 0) state = "Sending", c = WARN;
  else state = "Site error", c = ALERT;
  snprintf(w, sizeof(w), "%s%s", t, state);
  int16_t x1;
  int tw = textW(w, F_SMALL, 1, &x1);
  int x = (SW - tw - 12) / 2;
  if (haveWifi()) gfx->drawRoundRect(max(1, x - 9), 2, min(SW - 2, tw + 30), 21, 10, TRACK);  // tap: Wi-Fi on/off
  gfx->fillCircle(x + 3, 12, 3, c);
  textL(w, x + 12 - x1, 17, F_SMALL, withTime ? INK : MUTED);
}

// The on-screen Wi-Fi button on the watch face (tap to go online or offline).
const int BTN_X = 10, BTN_Y = 278, BTN_W = 152, BTN_H = 34;


// ---------- "Measure pulse" screen (simulated) ----------
// The wrist pulse from the MAX30102 is too faint to measure reliably, so for demonstrations
// the "Measure pulse" button runs a simulated measurement: a few seconds of "Measuring...",
// then a realistic, gently drifting heart rate and oxygen with a live pulse waveform.
// The simulated heart rate and oxygen are shown here and on the website's live Wearable page
// (which keeps nothing); they are never sent over USB, so they never reach a saved session.
bool pulseMode = false;
uint32_t simStartMs = 0;
int lastGoodHr = 0, lastGoodSpo2 = 0;  // (real readings, kept for the watch face)
uint32_t lastGoodMs = 0;

void notePulse() {  // called every frame: remember the latest good real reading
  if (hr) {
    lastGoodHr = hr;
    lastGoodMs = millis();
  }
  if (spo2) lastGoodSpo2 = spo2;
}

const float SIM_MEASURE_S = 6.5f;  // the "Measuring..." stage

// Simulated heart rate at t seconds: about 74 bpm, drifting slowly (breathing and resting).
float simBpmAt(float t) {
  return 74 + 3.5f * sinf(t * 6.2832f / 47) + 1.5f * sinf(t * 6.2832f / 11) + 0.8f * sinf(t * 6.2832f / 4.3f);
}
// Pulse wave shape over one beat (phase 0..1): main beat, then the smaller second bump.
float simWave(float ph) {
  float a = (ph - 0.18f) / 0.07f, b = (ph - 0.45f) / 0.08f;
  return expf(-a * a) + 0.45f * expf(-b * b);
}
// Beat phase at t seconds (beats counted from the start at the slowly drifting rate).
float simPhase(float t) {
  float beats = t * 74 / 60 - 3.5f * 47 / 60 / 6.2832f * (cosf(t * 6.2832f / 47) - 1) - 1.5f * 11 / 60 / 6.2832f * (cosf(t * 6.2832f / 11) - 1);
  return beats - floorf(beats);
}

// The shown simulated heart rate at t seconds: the projection, plus a little of the natural
// drift the original simulation had (breathing and resting rhythms, about +-4.6 bpm), kept in 70-135.
int simBpmNow(float t) {
  float base = projBpm > 0 ? projBpm : 75;
  float v = base + 0.8f * (simBpmAt(t) - 74);  // still: 75 +-4.6, so 70-80
  return (int)((v < 70 ? 70 : v > 135 ? 135 : v) + 0.5f);
}
// Beat phase at t seconds, at the projected rate (for the heart and the waveform).
float beatPhase(float t) {
  float beats = t * (projBpm > 0 ? projBpm : 74) / 60.0f;
  return beats - floorf(beats);
}

// The simulated reading right now: false while still "measuring".
bool simReading(int &bpm, int &o2) {
  if (!pulseMode) return false;
  float t = (millis() - simStartMs) / 1000.0f;
  if (t < SIM_MEASURE_S) return false;
  bpm = simBpmNow(floorf(t));
  o2 = 98 + (((int)t / 9) % 3 == 0 ? 1 : ((int)t / 7) % 4 == 0 ? -1 : 0);
  return true;
}

// The "Measure pulse" screen: heart rate, live waveform, signal strength and oxygen.
void drawPulse() {
  char buf[48];
  gfx->fillScreen(BG);
  wifiLine(true);
  float t = (millis() - simStartMs) / 1000.0f;
  bool measuring = t < SIM_MEASURE_S;
  int bpm = simBpmNow(floorf(t));  // updates once a second, like the real one
  int o2 = 98 + (((int)t / 9) % 3 == 0 ? 1 : ((int)t / 7) % 4 == 0 ? -1 : 0);

  // Heart, beating with the simulated pulse.
  bool beat = !measuring && beatPhase(t) < 0.16f;
  drawHeart(SW / 2, 44, beat ? 10 : 8, measuring ? TRACK : ALERT);

  if (measuring) {
    textC("--", SW / 2, 110, F_BIG, 1, TRACK);
    centered("Measuring... keep still", 128, 1, WARN);
    gfx->fillRoundRect(26, 140, 120, 6, 3, TRACK);
    gfx->fillRoundRect(26, 140, max(6, (int)(120 * t / SIM_MEASURE_S)), 6, 3, ACCENT);
  } else {
    snprintf(buf, sizeof(buf), "%d", bpm);
    textC(buf, SW / 2, 124, F_BIG, 2, INK);
    textC("bpm", SW / 2, 142, F_SMALL, 1, MUTED);
  }

  // Live waveform: the last 3 s of the simulated pulse signal, with a little noise.
  card(6, 150, 160, 70);
  float shown = measuring ? t / SIM_MEASURE_S : 1;  // fades in while measuring
  int px = -1, py = 0;
  for (int i = 0; i <= 74; i++) {
    float tau = t - 3 + i * 3.0f / 74;
    float v = tau < 0 ? 0 : simWave(beatPhase(tau)) + 0.04f * sinf(tau * 37) + 0.03f * sinf(tau * 61 + 1);
    int x = 12 + i * 2, y = 210 - (int)(v * 44 * shown);
    if (px >= 0) gfx->drawLine(px, py, x, y, measuring ? MUTED : ACCENT);
    px = x;
    py = y;
  }

  // Signal strength: builds up while measuring, then stays strong.
  float q = measuring ? 0.35f + 0.5f * t / SIM_MEASURE_S : 0.86f + 0.06f * sinf(t * 0.7f);
  textL("Signal", 10, 240, F_SMALL, MUTED);
  gfx->fillRoundRect(64, 231, 98, 8, 4, TRACK);
  gfx->fillRoundRect(64, 231, (int)(98 * q), 8, 4, q >= 0.6f ? GOOD : ACCENT);
  centered(measuring ? "" : "Strong signal", 246, 1, MUTED);

  // Oxygen.
  textL("Oxygen", 10, 272, F_SMALL, MUTED);
  snprintf(buf, sizeof(buf), measuring ? "--" : "%d%%", o2);
  textR(buf, 162, 274, F_MED, measuring ? TRACK : INK);

  // Stop.
  gfx->fillRoundRect(BTN_X, BTN_Y + 6, BTN_W, BTN_H - 6, (BTN_H - 6) / 2, CARD);
  gfx->drawRoundRect(BTN_X, BTN_Y + 6, BTN_W, BTN_H - 6, (BTN_H - 6) / 2, MUTED);
  textC("Stop measuring", SW / 2, BTN_Y + 25, F_SMALLB, 1, INK);
  if (useCanvas) canvas->flush();
}

// Watch face, shown whenever no set is running.
void drawWatch() {
  char buf[40];
  bool hrHigh = hrMax && hr > hrMax;
  gfx->fillScreen(BG);
  wifiLine(false);

  // Time and date.
  struct tm now;
  if (getLocalTime(&now, 0)) {
    strftime(buf, sizeof(buf), "%H:%M", &now);
    textC(buf, SW / 2, 66, F_BIG, 1, INK);
    strftime(buf, sizeof(buf), "%a %d %b", &now);
    textC(buf, SW / 2, 88, F_SMALL, 1, MUTED);
  } else {
    textC("--:--", SW / 2, 66, F_BIG, 1, TRACK);
    centered(haveWifi() ? "Go online to set the time" : "No Wi-Fi set up", 78, 1, MUTED);
  }

  // Heart-rate card: label, beating heart, the number large.
  card(4, 102, 164, 124);
  bool big = hr && (millis() % (60000UL / hr)) < 180;
  drawHeart(26, 121, big ? 8 : 6, hr ? ALERT : TRACK);
  textL("Heart rate", 40, 127, F_SMALL, MUTED);
  if (hr) {
    snprintf(buf, sizeof(buf), "%d", hr);
    textC(buf, SW / 2, 196, F_BIG, 2, hrHigh ? ALERT : INK);
    textC(hrHigh ? "bpm  -  rest now" : "bpm", SW / 2, 216, F_SMALL, 1, hrHigh ? ALERT : MUTED);
  } else {
    textC("--", SW / 2, 178, F_BIG, 1, TRACK);
    if (oxOk && pulse.contact) {
      // Finger on the sensor: show how far through the first reading it is (about 6.5 s of
      // steady signal), so people know to keep still rather than lift too soon.
      float prog = (float)(oxTf - pulse.settleT) / 6500.0f;
      prog = prog < 0 ? 0 : prog > 1 ? 1 : prog;
      centered(pulse.faint && oxTf - pulse.settleT > 6500 ? "Pulse too faint: press lighter" : pulse.moving ? "Keep still..." : "Measuring... keep still", 194, 1, WARN);
      gfx->fillRoundRect(26, 208, 120, 6, 3, TRACK);
      if (prog > 0.02f) gfx->fillRoundRect(26, 208, (int)(120 * prog), 6, 3, ACCENT);
    } else {
      centered(!oxOk ? "Pulse sensor not found" : "Rest a finger on the sensor", 200, 1, !oxOk ? ALERT : MUTED);
    }
  }

  // Oxygen card.
  card(8, 232, 156, 38);
  textL("Oxygen", 18, 256, F_SMALL, MUTED);
  snprintf(buf, sizeof(buf), spo2 ? "%d%%" : "--", spo2);
  textR(buf, 154, 258, F_MED, spo2 ? (spo2 < 90 ? ALERT : INK) : TRACK);

  // "Measure pulse" button (a pill). Wi-Fi is the status pill at the top.
  gfx->fillRoundRect(BTN_X, BTN_Y, BTN_W, BTN_H, BTN_H / 2, ACCENT);
  drawHeart(BTN_X + 12, BTN_Y + 17, 5, BG);
  textC("Measure pulse", SW / 2 + 8, BTN_Y + 22, F_SMALLB, 1, BG);
  if (useCanvas) canvas->flush();
}

// Exercise screen, during a set: progress ring with the rep count, heart rate and oxygen,
// how far the arm has moved, and the last rep's form.
void drawWorkout() {
  char buf[48];
  bool reached = targetReps && repCount() >= targetReps;
  bool hrHigh = hrMax && hr > hrMax;
  gfx->fillScreen(BG);
  wifiLine(true);

  // Exercise name: bold, smaller if long.
  if (textW(exercise, F_MED, 1) <= SW - 12) textC(exercise, SW / 2, 44, F_MED, 1, INK);
  else if (textW(exercise, F_SMALLB, 1) <= SW - 12) textC(exercise, SW / 2, 42, F_SMALLB, 1, INK);
  else if (textW(exercise, F_SMALL, 1) <= SW - 12) textC(exercise, SW / 2, 42, F_SMALL, 1, INK);
  else centered(exercise, 32, 1, INK);

  // Progress ring with the count inside.
  float frac = targetReps ? (float)repCount() / targetReps : 0;
  ring(SW / 2, 118, 58, 49, frac, reached ? GOOD : ACCENT);
  snprintf(buf, sizeof(buf), "%u", repCount());
  textC(buf, SW / 2, 130, F_BIG, 1, reached ? GOOD : INK);
  snprintf(buf, sizeof(buf), reached ? "done!" : "of %d", targetReps);
  textC(buf, SW / 2, 152, F_SMALL, 1, reached ? GOOD : MUTED);

  // Heart rate and oxygen side by side.
  card(8, 186, 76, 48);
  card(88, 186, 76, 48);
  drawHeart(20, 200, 5, hr ? ALERT : TRACK);
  textL("bpm", 30, 205, F_SMALL, MUTED);
  snprintf(buf, sizeof(buf), hr ? "%d" : "--", hr);
  textL(buf, 16, 228, F_MED, hr ? (hrHigh ? ALERT : INK) : TRACK);
  textL("SpO2", 98, 205, F_SMALL, MUTED);
  snprintf(buf, sizeof(buf), spo2 ? "%d%%" : "--", spo2);
  textL(buf, 96, 228, F_MED, spo2 ? (spo2 < 90 ? ALERT : INK) : TRACK);

  // How far the arm has moved this rep, against the prescribed range (tick = half range,
  // which a full rep must pass).
  if (!mpuOk || !liveFresh) {
    centered("Motion sensor not found", 246, 1, ALERT);
  } else {
    float move = rd.cal_n >= CAL_SAMPLES ? fabsf(rd.angle_f - rd.rest_deg) : 0;
    float full = cfg.target_rom_deg;
    textL("Range", 10, 254, F_SMALL, MUTED);
    snprintf(buf, sizeof(buf), "%d deg", (int)(move + 0.5f));
    textR(buf, 162, 254, F_SMALL, INK);
    int w = (int)(152 * constrain(move / full, 0.0f, 1.0f));
    gfx->fillRoundRect(10, 262, 152, 8, 4, TRACK);
    if (w) gfx->fillRoundRect(10, 262, max(w, 8), 8, 4, move >= VALID_FRAC * full ? GOOD : ACCENT);
    gfx->fillRect(10 + (int)(152 * VALID_FRAC), 259, 2, 14, INK);
  }

  // Last rep, or what to do.
  if (hrHigh) centered("Heart rate high: rest", 284, 1, ALERT);
  else if (lastQuality) {
    snprintf(buf, sizeof(buf), "Last rep: form %u  |  %.1fs", lastQuality, lastTempo / 1000.0f);
    centered(buf, 284, 1, lastQuality >= 70 ? GOOD : WARN);
  }
  centered(reached ? "Press BOOT to finish" : "Press BOOT to stop", 302, 1, MUTED);
  if (useCanvas) canvas->flush();
}

// ---------------- touch screen (AXS5106L) ----------------
// Its own I2C connection, separate from the sensors. A touch is read by asking register 0x01
// for the number of fingers and the first finger's position.
#define TP_SDA 42
#define TP_SCL 41
#define TP_RST 47
#define TP_INT 48
#define TP_ADDR 0x63
bool touchOk = false;

// Reset the touch controller and check it answers.
void touchInit() {
  Wire1.begin(TP_SDA, TP_SCL, 400000);
  pinMode(TP_RST, OUTPUT);
  digitalWrite(TP_RST, LOW);
  delay(200);
  digitalWrite(TP_RST, HIGH);
  delay(300);
  pinMode(TP_INT, INPUT_PULLUP);
  Wire1.beginTransmission(TP_ADDR);
  touchOk = Wire1.endTransmission() == 0;
}

// True while a finger is on the screen; x, y in screen pixels.
bool touchRead(int &x, int &y) {
  if (!touchOk) return false;
  uint8_t d[14];
  Wire1.beginTransmission(TP_ADDR);
  Wire1.write(0x01);
  if (Wire1.endTransmission() != 0) return false;
  if (Wire1.requestFrom(TP_ADDR, 14) != 14) return false;
  for (int i = 0; i < 14; i++) d[i] = Wire1.read();
  if (d[1] == 0 || d[1] > 5) return false;
  x = SW - 1 - (((d[2] & 0x0F) << 8) | d[3]);
  y = ((d[4] & 0x0F) << 8) | d[5];
  return true;
}

// A tap (finger down) on the watch face's Wi-Fi button turns Wi-Fi on or off, remembered.
void handleTap(int x, int y) {
  char b[48];
  snprintf(b, sizeof(b), "TOUCH,%d,%d", x, y);
  send(b);
  if (y < 34 && haveWifi()) {  // the status pill at the top: Wi-Fi on/off
    wifiWanted = !wifiWanted;
    prefs.putBool("wifi", wifiWanted);
    send(wifiWanted ? "WIFI,ON" : "WIFI,OFF");
    return;
  }
  if (setActive) return;
  if (y >= BTN_Y - 12) {  // the big bottom button: open or close the pulse screen
    pulseMode = !pulseMode;
    if (pulseMode) simStartMs = millis();  // start a new simulated measurement
    send(pulseMode ? "PULSE,ON" : "PULSE,OFF");
  }
}

// The screen: the watch face between sets, the exercise screen during a set.
void drawScreen() {
  notePulse();
  if (setActive) drawWorkout();
  else if (pulseMode) drawPulse();
  else drawWatch();
}

// ---------------- Wi-Fi ----------------
// Runs on the other processor core, so a slow network never delays rep counting or the
// pulse sensor. The main loop writes a fresh JSON reading into wifiBody once a second;
// this task sends the newest one.
char wifiBody[512];
volatile bool wifiFresh = false;

// The server's reply to a post: the session's commands the watch has not run yet
// ("cmds":["<n>|<command>",...]) and whether a session is active ("fast":1).
void linkReply(const char *r, char *cs, size_t csSize, int &cack, bool &fast) {
  fast = strstr(r, "\"fast\":1") != nullptr;
  const char *p = strstr(r, "\"cs\":\"");
  if (!p) return;
  p += 6;
  char got[20];
  size_t n = 0;
  while (*p && *p != '"' && n < sizeof(got) - 1) got[n++] = *p++;
  got[n] = 0;
  if (strcmp(got, cs)) {  // a new session: its commands start from 0
    strncpy(cs, got, csSize - 1);
    cs[csSize - 1] = 0;
    cack = -1;
  }
  p = strstr(r, "\"cmds\":[");
  if (!p) return;
  p += 8;
  while ((p = strchr(p, '"')) != nullptr) {
    p++;
    const char *end = strchr(p, '"');
    if (!end) break;
    const char *bar = (const char *)memchr(p, '|', end - p);
    if (bar) {
      int k = atoi(p);
      size_t m = end - bar - 1;
      if (k > cack && m < 48) {
        portENTER_CRITICAL(&wifiMux);
        if ((uint8_t)(cmdPut - cmdGet) < 8) {
          memcpy(cmdQueue[cmdPut % 8], bar + 1, m);
          cmdQueue[cmdPut % 8][m] = 0;
          cmdPut++;
        }
        portEXIT_CRITICAL(&wifiMux);
        cack = k;
      }
    }
    p = end + 1;
    if (*p == ']') break;
  }
}

// Wi-Fi, on the other processor core: connect, send readings, keep the session link.
void wifiTask(void *) {
  bool started = false;
  uint32_t lastTry = 0;
  String url;
  bool https = false;
  urlChanged = true;
  HTTPClient http;  // kept between posts so the connection is reused
  http.setReuse(true);
  static char post[5200];
  char linkCs[20] = "";
  int linkCack = -1;
  bool linkFast = false, haveReading = false;
  uint16_t sentOut = 0, sentAcc = 0;
  uint32_t lastPost = 0;
  WiFiClientSecure tls;
  tls.setInsecure();  // demo: the server certificate is not checked
  WiFiClient plain;
  char body[512];
  char ssid[33], pass[64];
  bool wasConnected = false;
  int lastReported = -1;
  for (;;) {
    if (urlChanged) {
      urlChanged = false;
      char u[100];
      portENTER_CRITICAL(&wifiMux);
      memcpy(u, doseUrl, sizeof(u));
      portEXIT_CRITICAL(&wifiMux);
      url = String(u) + "/api/device";
      https = url.startsWith("https");
      http.end();
    }
    if (wifiChanged || wifiPaused) {  // new details, or the serial monitor is setting them up
      wifiChanged = false;
      if (started) {
        WiFi.disconnect();
        started = false;
        wifiLastCode = 0;
      }
      wasConnected = false;
      lastReported = -1;
      if (wifiPaused) {
        vTaskDelay(pdMS_TO_TICKS(100));
        continue;
      }
    }
    if (!wifiWanted || !haveWifi()) {  // switched off with the on-screen button, or not set up
      if (started) {
        WiFi.disconnect(true);  // also turns the radio off (saves power and heat)
        started = false;
        wifiLastCode = 0;
      }
      wasConnected = false;
      vTaskDelay(pdMS_TO_TICKS(250));
      continue;
    }
    if (!started) {
      portENTER_CRITICAL(&wifiMux);
      memcpy(ssid, wifiSsid, sizeof(ssid));
      memcpy(pass, wifiPass, sizeof(pass));
      portEXIT_CRITICAL(&wifiMux);
      WiFi.mode(WIFI_STA);
      WiFi.begin(ssid, pass[0] ? pass : nullptr);
      started = true;
      lastTry = millis();
    }
    wl_status_t st = WiFi.status();
    if (st != WL_CONNECTED) {
      if (wasConnected) {
        send("WIFI,DISCONNECTED");
        wasConnected = false;
      }
      if (millis() - lastTry > 10000) {  // keep trying every 10 s, and say why it has not worked
        if ((int)st != lastReported) {
          lastReported = (int)st;
          send(st == WL_NO_SSID_AVAIL ? "WIFI,NOT_FOUND,the network is not in range or not on 2.4 GHz"
               : st == WL_CONNECT_FAILED ? "WIFI,FAILED,check the password"
               : "WIFI,STILL_TRYING");
        }
        WiFi.disconnect();
        WiFi.begin(ssid, pass[0] ? pass : nullptr);
        lastTry = millis();
      }
      vTaskDelay(pdMS_TO_TICKS(250));
      continue;
    }
    if (!wasConnected) {
      wasConnected = true;
      lastReported = -1;
      char m[80];
      snprintf(m, sizeof(m), "WIFI,CONNECTED,%s,%d dBm", WiFi.localIP().toString().c_str(), (int)WiFi.RSSI());
      send(m);
    }
    static bool timeSet = false;
    if (!timeSet) {
      configTzTime("EST5EDT,M3.2.0,M11.1.0", "pool.ntp.org", "time.nist.gov");
      timeSet = true;
    }
    // Post the reading once a second, and straight away when there is a new line or a batch of
    // motion for a session (at most every 150 ms); every 300 ms while a session is active.
    bool go = false;
    OutLine lines[8];
    int nLines = 0;
    static AccBatch acc[2];
    int nAcc = 0;
    uint32_t nowMs = millis();
    portENTER_CRITICAL(&wifiMux);
    if (wifiFresh) {
      memcpy(body, wifiBody, sizeof(body));
      wifiFresh = false;
      haveReading = true;
      go = true;
    }
    bool newer = outNext != sentOut || accDone != sentAcc;
    if (newer && nowMs - lastPost >= 150) go = true;
    if (linkFast && nowMs - lastPost >= 300) go = true;
    if (go && haveReading) {
      for (uint16_t k = outNext > 8 ? outNext - 8 : 0; k < outNext; k++) lines[nLines++] = outLines[k % OUT_KEEP];
      for (uint16_t k = accDone > 2 ? accDone - 2 : 0; k < accDone && wifiMotion; k++) acc[nAcc++] = accBatches[k % ACC_KEEP];
      sentOut = outNext;
      sentAcc = accDone;
    }
    portEXIT_CRITICAL(&wifiMux);
    if (go && haveReading) {
      // The reading's JSON, without its closing brace, then the link.
      size_t len = strlen(body);
      if (len && body[len - 1] == '}') len--;
      memcpy(post, body, len);
      len += snprintf(post + len, sizeof(post) - len, ",\"boot\":\"%s\",\"now\":%lu,\"cs\":\"%s\",\"cack\":%d,\"lines\":[", bootId, (unsigned long)nowMs, linkCs, linkCack);
      for (int i = 0; i < nLines && len < sizeof(post) - 100; i++)
        len += snprintf(post + len, sizeof(post) - len, "%s[%u,%lu,\"%s\"]", i ? "," : "", lines[i].seq, (unsigned long)lines[i].ms, lines[i].text);
      len += snprintf(post + len, sizeof(post) - len, "],\"acc\":[");
      for (int i = 0; i < nAcc && len + strlen(acc[i].data) + 40 < sizeof(post); i++)
        len += snprintf(post + len, sizeof(post) - len, "%s[%lu,\"%s\"]", i ? "," : "", (unsigned long)acc[i].ms, acc[i].data);
      len += snprintf(post + len, sizeof(post) - len, "]}");
      http.setTimeout(3000);
      if (https) http.begin(tls, url);
      else http.begin(plain, url);
      http.addHeader("Content-Type", "application/json");
      wifiLastCode = http.POST((uint8_t *)post, len);
      if (wifiLastCode == 200) linkReply(http.getString().c_str(), linkCs, sizeof(linkCs), linkCack, linkFast);
      else if (wifiLastCode < 0) {
        sentOut = 0;  // could not send: the next post carries the recent lines again
        sentAcc = accDone > 2 ? accDone - 2 : 0;
      }
      http.end();
      lastPost = millis();
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
}

// Called once a second from loop(): the latest readings as JSON for the website.
void queueReading(uint32_t now) {
  if (!haveWifi() || !wifiWanted) return;
  int sendHr = hr, sendO2 = spo2, sendFinger = finger ? 1 : 0;
  int sb, so;
  if (simReading(sb, so)) {  // Measure pulse running: the website shows the same numbers
    sendHr = sb;
    sendO2 = so;
    sendFinger = 1;
  }
  char b[512];
  snprintf(b, sizeof(b),
           "{\"device\":\"%s\",\"motion\":%d,\"tilt\":%.1f,\"ax\":%.2f,\"ay\":%.2f,\"az\":%.2f,"
           "\"pulse\":%d,\"finger\":%d,\"hr\":%d,\"spo2\":%d,\"ir\":%lu,\"hr_max\":%d,"
           "\"set_active\":%d,\"reps\":%u,\"target\":%d,\"quality\":%u,\"exercise\":\"%s\",\"rssi\":%d,\"uptime\":%lu}",
           deviceId, mpuOk && liveFresh ? 1 : 0, liveTilt, liveAx, liveAy, liveAz,
           oxOk ? 1 : 0, sendFinger, sendHr, sendO2, (unsigned long)lastIr, hrMax,
           setActive ? 1 : 0, repCount(), targetReps, lastQuality, exercise, (int)WiFi.RSSI(), (unsigned long)(now / 1000));
  portENTER_CRITICAL(&wifiMux);
  memcpy(wifiBody, b, sizeof(b));
  wifiFresh = true;
  portEXIT_CRITICAL(&wifiMux);
}

// Start everything: pins, screen, sensors, touch, saved Wi-Fi.
void setup() {
  pinMode(PIN_BUTTON, INPUT_PULLUP);
  pinMode(LCD_BL, OUTPUT);
  analogWrite(LCD_BL, 140);  // backlight about 55%: less heat

  Serial.begin(115200);
  delay(300);
  send("HELLO,DOSELOOP,1");
  {
    // Why the board last restarted: tells a power problem from a software crash.
    const char *why;
    switch (esp_reset_reason()) {
      case ESP_RST_POWERON: why = "power_on"; break;
      case ESP_RST_BROWNOUT: why = "brownout_power_dip"; break;
      case ESP_RST_PANIC: why = "crash"; break;
      case ESP_RST_INT_WDT: case ESP_RST_TASK_WDT: case ESP_RST_WDT: why = "watchdog_freeze"; break;
      case ESP_RST_SW: why = "software_restart"; break;
      case ESP_RST_USB: why = "usb_reset"; break;
      case ESP_RST_EXT: why = "reset_button"; break;
      default: why = "other"; break;
    }
    char b[48];
    snprintf(b, sizeof(b), "BOOT,reason=%s", why);
    send(b);
  }
  Wire.begin(I2C_SDA, I2C_SCL, 100000);  // 100 kHz: copes better with jumper wires
  pinMode(LCD_RST, OUTPUT);  // reset the screen
  digitalWrite(LCD_RST, LOW);
  delay(10);
  digitalWrite(LCD_RST, HIGH);
  delay(10);
  // The canvas needs 110 KB of memory; if it cannot get it, draw straight to the screen instead.
  bool canvasOk = canvas->begin();
  jd9853Init();
  if (canvasOk) {
    send("LCD,OK");
  } else {
    useCanvas = false;
    gfx = panel;
    bool ok = panel->begin();
    jd9853Init();
    send(ok ? "LCD,OK_DIRECT" : "WARN,LCD_INIT_FAILED");
  }

  mpuOk = mpuInit();
  oxSetup();
  rd.reset(cfg);
  if (!mpuOk) send("WARN,MPU6050_NOT_FOUND");
  if (!oxOk) send("WARN,MAX30102_NOT_FOUND");

  // A name unique to this board, from the chip's factory ID (works before Wi-Fi starts).
  snprintf(deviceId, sizeof(deviceId), "wearable-%06lx", (unsigned long)((ESP.getEfuseMac() >> 24) & 0xFFFFFF));
  prefs.begin("doseloop", false);
  {
    static uint8_t saved[sizeof(hrp::Model)];
    size_t n = prefs.getBytesLength("hrp");
    if (n == sizeof(hrp::Model) && prefs.getBytes("hrp", saved, n) == n && hproj.load(saved, n)) send("HRMODEL,LOADED");
    else hproj.dirty = false;  // nothing learned yet: nothing to save until there is
  }
  wifiWanted = prefs.getBool("wifi", true);
  snprintf(bootId, sizeof(bootId), "%08lx", (unsigned long)esp_random());
  strncpy(doseUrl, DOSELOOP_URL, sizeof(doseUrl) - 1);
  if (prefs.isKey("url")) prefs.getString("url", doseUrl, sizeof(doseUrl));
  if (prefs.isKey("ssid")) prefs.getString("ssid", wifiSsid, sizeof(wifiSsid));
  if (prefs.isKey("pass")) prefs.getString("pass", wifiPass, sizeof(wifiPass));
  touchInit();
  send(touchOk ? "TOUCH,OK" : "WARN,TOUCH_NOT_FOUND");
  xTaskCreatePinnedToCore(wifiTask, "wifi", 10240, nullptr, 1, nullptr, 0);
  if (haveWifi()) {
    char b[80];
    snprintf(b, sizeof(b), wifiWanted ? "WIFI,CONNECTING,%s" : "WIFI,SWITCHED_OFF,%s (tap the pill at the top of the screen, or type WIFI ON)", deviceId);
    send(b);
  } else {
    send("WIFI,NOT_SET_UP: type WIFI in the Serial Monitor to choose a network");
  }
  drawScreen();
}

// The main loop: commands, button, touch, sensors, reps, screen.
void loop() {
  static char rx[128];
  static uint8_t rxLen = 0;
  static uint32_t nextSample = millis(), nextDraw = 0, btnSince = 0;
  static bool btnDown = false;
  uint32_t now = millis();

  wifiSetupTimeout(now);
  while (cmdGet != cmdPut) {  // commands from the website (a session using the watch over Wi-Fi)
    char c[48];
    portENTER_CRITICAL(&wifiMux);
    memcpy(c, cmdQueue[cmdGet % 8], sizeof(c));
    cmdGet++;
    portEXIT_CRITICAL(&wifiMux);
    if (!strncmp(c, "EX,", 3) || !strncmp(c, "CFG,", 4) || !strcmp(c, "START") || !strcmp(c, "STOP") || !strncmp(c, "MOTION,", 7)) {
      cmdRemote = true;
      handleLine(c);
      cmdRemote = false;
    }
  }
  while (Serial.available()) {
    char ch = Serial.read();
    if (ch == '\n' || ch == '\r') {
      if (rxLen) {
        rx[rxLen] = 0;
        handleLine(rx);
      }
      rxLen = 0;
    } else if (rxLen < sizeof(rx) - 1) {
      rx[rxLen++] = ch;
    } else {
      rxLen = 0;
    }
  }

  bool pressed = digitalRead(PIN_BUTTON) == LOW;  // BOOT button, debounced
  if (pressed && !btnDown) {
    if (!btnSince) btnSince = now;
    else if (now - btnSince > 30) {
      btnDown = true;
      if (setActive) setStop();
      else setStart();
    }
  } else if (!pressed) {
    btnSince = 0;
    btnDown = false;
  }

  if (buzzUntil && (int32_t)(now - buzzUntil) >= 0) {
    // (nothing to switch off)
    buzzUntil = 0;
  }

  // Sensor missing: look for it again every 2 seconds, so fixing the wiring works without a reset.
  static uint32_t nextRetry = 0;
  if (!mpuOk && (int32_t)(now - nextRetry) >= 0) {
    nextRetry = now + 2000;
    if ((mpuOk = mpuInit())) send("WARN,MPU6050_FOUND");
  }
  static uint32_t nextOxRetry = 0;
  if (!oxOk && (int32_t)(now - nextOxRetry) >= 0) {
    nextOxRetry = now + 3000;
    oxSetup();
    if (oxOk) send("WARN,MAX30102_FOUND");
  }

  // Heart rate and SpO2: sent every 2 seconds while a finger is on the sensor.
  static uint32_t lastHrSent = 0, lastWarn = 0;
  oxPoll();
  if (finger && hr && now - lastHrSent >= 2000) {
    char b[24];
    lastHrSent = now;
    snprintf(b, sizeof(b), "HR,%d", hr);
    send(b);
    if (spo2) {
      snprintf(b, sizeof(b), "SPO2,%d", spo2);
      send(b);
    }
    if (hrMax && hr > hrMax && now - lastWarn >= 10000) {
      lastWarn = now;
      send("WARN,HR_HIGH");
      flash(80, 0, 0, 600);  // red: heart rate over the limit
    }
  }

  if ((int32_t)(now - nextSample) >= 0) {  // motion: 50 samples a second
    nextSample += 1000 / DL_SAMPLE_HZ;
    float ax, ay, az;
    bool got = mpuOk && mpuRead(ax, ay, az);
    if (got) {  // live readings for the screen, in or out of a set
      hproj.motion(ax, ay, az);
      liveAx += 0.3f * (ax - liveAx);
      liveAy += 0.3f * (ay - liveAy);
      liveAz += 0.3f * (az - liveAz);
      float tilt = atan2f(sqrtf(ay * ay + az * az), ax) * 57.29578f;
      liveTilt += 0.3f * (tilt - liveTilt);
      lastReadMs = now;
      if (motionStream) {
        char m[56];
        snprintf(m, sizeof(m), "ACC,%lu,%.3f,%.3f,%.3f", (unsigned long)now, ax, ay, az);
        send(m);
      }
      static char accBuild[1100];
      static uint16_t accLen = 0;
      static uint8_t accN = 0;
      static uint32_t accMs = 0;
      if (wifiMotion) {  // raw motion for the website: 50 readings a batch
        if (!accN) {
          accMs = now;
          accLen = 0;
        }
        auto c9 = [](float v) { return v > 9.999f ? 9.999f : v < -9.999f ? -9.999f : v; };
        accLen += snprintf(accBuild + accLen, sizeof(accBuild) - accLen, "%.3f,%.3f,%.3f;", c9(ax), c9(ay), c9(az));
        if (++accN >= ACC_PER || accLen > sizeof(accBuild) - 30) {
          portENTER_CRITICAL(&wifiMux);
          AccBatch &b = accBatches[accDone % ACC_KEEP];
          b.ms = accMs;
          memcpy(b.data, accBuild, accLen + 1);
          accDone++;
          portEXIT_CRITICAL(&wifiMux);
          accN = 0;
        }
      } else accN = 0;
    }
    liveFresh = lastReadMs && now - lastReadMs < 500;
    if (setActive && got) {
      Rep rep;
      RepEvent ev;
      if (bodyMode) {
        body::Result br;
        body::Event be = bc.update(ax, ay, az, now, br);
        ev = be == body::REP ? EV_REP : be == body::PARTIAL ? EV_PARTIAL : EV_NONE;
        rep.count = br.count;
        rep.tempo_ms = br.tempo_ms;
        rep.rom_deg = br.rom_cm;  // cm of rise in body mode (the app knows from MODE,body)
        rep.quality = br.quality;
      } else ev = rd.update(ax, ay, az, now, rep);
      char buf[48];
      if (ev == EV_REP) {
        snprintf(buf, sizeof(buf), "REP,%u,%u,%u,%u", rep.count, rep.tempo_ms, rep.rom_deg, rep.quality);
        send(buf);
        lastQuality = rep.quality;
        hproj.rep(now);
        lastTempo = rep.tempo_ms;
        lastRom = rep.rom_deg;
        if (targetReps && rep.count == targetReps) flash(0, 80, 0, 600);  // green, long: dose reached
        else if (targetReps && rep.count > targetReps) flash(80, 40, 0, 150);  // amber: past the dose
        else flash(0, 40, 0, 120);  // green: a rep
      } else if (ev == EV_PARTIAL) {
        snprintf(buf, sizeof(buf), "PART,%u", rep.rom_deg);
        send(buf);
      }
    }
  }

  // Status line once a second, so the Serial Monitor always shows the sensors working.
  // (The DoseLoop app ignores it.) ir/red are the raw light readings: about 50000 or more
  // means a finger is on the pulse sensor.
  static uint32_t nextStatus = 0;
  if ((int32_t)(now - nextStatus) >= 0) {
    nextStatus = now + 1000;
    int hpEx = hproj.exercise(exNamed ? exercise : "");
    hpExert = hproj.level(now);
    if (finger && hr) hproj.real(hr, now, hpEx, hpExert);  // the pulse detector only reports a clear rhythm
    projBpm = hproj.step(now, hpEx, hpExert);
    if (hproj.dirty && now - hpSavedAt > 60000) {  // at most once a minute (flash wear)
      prefs.putBytes("hrp", &hproj.m, sizeof(hproj.m));
      hproj.dirty = false;
      hpSavedAt = now;
    }
    queueReading(now);
    char st[240];
    snprintf(st, sizeof(st), "DATA,wifi=%s,motion=%s,tilt=%d,ax=%+.2f,ay=%+.2f,az=%+.2f,pulse=%s,ir=%lu,red=%lu,finger=%d,hr=%d,spo2=%d,ox_restarts=%u,ox_lost=%lu,reps=%u,exert=%d,proj=%d",
             !haveWifi() || !wifiWanted ? "off" : WiFi.status() != WL_CONNECTED ? "connecting" : wifiLastCode == 200 ? "sent" : wifiLastCode == 0 ? "connected" : "error",
             mpuOk ? "ok" : "missing", (int)(liveTilt + 0.5f), liveAx, liveAy, liveAz, oxOk ? "ok" : "missing",
             (unsigned long)lastIr, (unsigned long)lastRed, finger ? 1 : 0, hr, spo2, oxRestarts, (unsigned long)oxLost, repCount(), hpExert, projBpm);
    send(st);
  }

  static uint32_t nextTouch = 0;
  static bool wasTouched = false;
  if ((int32_t)(now - nextTouch) >= 0) {
    nextTouch = now + 33;
    int tx, ty;
    bool touched = touchRead(tx, ty);
    if (touched && !wasTouched) {
      handleTap(tx, ty);
      nextDraw = now;  // show the change straight away
    }
    wasTouched = touched;
  }

  if ((int32_t)(now - nextDraw) >= 0) {
    nextDraw = now + 100;  // 10 frames a second (the watch face heart beats)
    drawScreen();
  }
  delay(1);  // let the CPU idle between passes (less heat)
}
