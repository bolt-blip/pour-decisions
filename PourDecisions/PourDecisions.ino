// =====================================================================
//  POUR DECISIONS  -  Mystery Shot Machine
//  Stage 1 firmware: free play (Square payments are added in Stage 2)
//
//  Hardware: ESP32-DevKitC (WROOM-32U) on 38-pin expansion board,
//            4-6 channel relay module, 12V peristaltic pumps,
//            100mm arcade button, 3.5" ILI9488 SPI touch screen,
//            DFPlayer Mini + speaker.
//
//  Libraries (Arduino IDE > Library Manager):
//    - TFT_eSPI            by Bodmer   (then copy our User_Setup.h into it)
//    - DFRobotDFPlayerMini by DFRobot
//    - WiFiManager         by tzapu
//  Board package: "esp32 by Espressif" version 2.0.17
//  Tools > Partition Scheme: "Minimal SPIFFS (1.9MB APP with OTA)"  <- needed for updates
//
//  REMOTE UPDATES
//    Code lives at github.com/bolt-blip/pour-decisions. Every push builds a signed
//    firmware release. The machine checks for it over WiFi and installs it once it
//    has been idle for a few minutes (or right away from Settings > More > Update).
//    Only firmware signed with the project's private key is accepted.
//
//  CONTROLS
//    Tap arcade button ............ play a round
//    Tap MODE on screen ........... switch Roulette / Blind Mixology
//    Tap SETUP (or hold button 3 s) settings: password, then pour times,
//                                   prime, 3-step clean cycle, touch calibration
//    Hold button while powering on  re-calibrate touch screen
//    Button light ................. pulses when a drink is ready, dark during a round
// =====================================================================

#include <SPI.h>
#include <TFT_eSPI.h>
#include <DFRobotDFPlayerMini.h>
#include <Preferences.h>
#include <WiFi.h>
#include <WiFiManager.h>
#include <WiFiClientSecure.h>
#include <HTTPClient.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include "mbedtls/pk.h"
#include "mbedtls/sha256.h"
#include "mbedtls/md.h"
#include <time.h>
#include "qrcodegen.h"                   // QR codes for the payment link (Project Nayuki, MIT)

struct Btn { int x, y, w, h; };          // touch areas (declared early for Arduino's auto-prototypes)
#include "Fonts.h"                       // Speakeasy fonts, made by tools/make_fonts.py

#ifndef FW_VERSION
#define FW_VERSION 0                     // USB builds are version 0; cloud builds stamp the build number
#endif

// ============================ SETTINGS ===============================

#define NUM_JARS 5                       // 4, 5 or 6

const int  RELAY_PINS[6]    = {25, 26, 27, 32, 33, 13}; // jar 1..6
const bool RELAY_ACTIVE_LOW = true;      // most relay boards: true. If pumps run backwards-logic, flip it.
const int  BUTTON_PIN       = 22;        // arcade button: one leg here, other leg to GND

// Button light: on only when a drink can be poured, off while a round runs.
//   LED_MOSFET : MOSFET module on LED_PIN -> smooth "breathing" pulse (recommended)
//   LED_RELAY  : spare relay channel on LED_PIN -> steady on (relays click if flashed)
enum LedDriver { LED_MOSFET, LED_RELAY };
const LedDriver LED_DRIVER     = LED_MOSFET;
const int       LED_PIN        = 14;
const bool      LED_RELAY_FLASH = false; // true = relay blinks once a second (audible clicks)

const int  DF_RX_PIN  = 16;              // ESP32 RX  <- DFPlayer TX
const int  DF_TX_PIN  = 17;              // ESP32 TX  -> DFPlayer RX
const bool DF_USE_ACK = true;            // set false if your DFPlayer clone won't start
const int  VOLUME     = 16;              // 0-30 (24 drew enough current to reset the ESP32)

bool FREE_PLAY = true;                   // Settings > More > PLAY switches Free / Paid (saved on the machine)

const uint32_t DEFAULT_POUR_MS = 1800;   // ~1.5 oz at 1500 ml/min. Fine-tune per jar in operator menu.
const uint32_t PRIME_MS        = 3000;   // fill each line before the party
const uint32_t CLEAN_MS        = 15000;  // clean cycle, step 1: cleaning solution through each line
const uint32_t RINSE_MS        = 10000;  // clean cycle, step 2: fresh water through each line
const uint32_t PURGE_MS        = 8000;   // clean cycle, step 3: pump air to empty each line
const uint32_t LONG_PRESS_MS   = 3000;

const char* SETTINGS_PIN = "2580";       // first-boot settings password. Change it on the machine:
                                         // Settings > More > Password (saved on the machine, not here)

// ---- WiFi + remote updates ----
const char* SETUP_AP_NAME = "PourDecisions-Setup";   // hotspot the machine makes for WiFi setup
const char* SETUP_AP_PASS = "pourdecisions";
const char* UPDATE_URL    = "https://github.com/bolt-blip/pour-decisions/releases/latest/download/";
const uint32_t UPDATE_CHECK_EVERY_MS = 30UL * 60 * 1000;  // look for a new version every 30 min
const uint32_t UPDATE_IDLE_MS        = 5UL * 60 * 1000;   // auto-install after 5 min with nobody playing

// Public half of the signing key. Firmware not signed by the matching private key is rejected.
const char UPDATE_PUBKEY[] = R"KEY(-----BEGIN PUBLIC KEY-----
MFkwEwYHKoZIzj0CAQYIKoZIzj0DAQcDQgAEMY8HvNRvHpcXJVjv9YwQew9bjX90
jh8wAG5hJpSoTH3U9cpvE6D+X95VnCJB58Wmb3uUy595YgC6nwmDYXqL5g==
-----END PUBLIC KEY-----
)KEY";

struct Jar {
  const char* name;
  const char* line;      // shown under the result
  uint16_t    color;
  uint8_t     sound;     // sound file number for the result
  uint32_t    pourMs;    // loaded from memory, editable in operator menu
};

// Sound files on the SD card, in a folder named "mp3":  /mp3/0001.mp3 ...
enum Sound {
  SND_BOOT = 1,   // 0001 power-on jingle
  SND_PRESS,      // 0002 button slam / coin
  SND_SPIN,       // 0003 slot-machine spin (~2-3 sec)
  SND_POUR,       // 0004 pouring / bubbling
  SND_TOP,        // 0005 jackpot fanfare      - Top Shelf
  SND_STD,        // 0006 neutral ding         - Standard
  SND_BAIT,       // 0007 trickster laugh      - The Bait
  SND_PUNISH,     // 0008 game-over buzzer     - The Punisher
  SND_MIX,        // 0009 Blind Mixology intro
  SND_DENIED      // 0010 error / no credits
};

// ---- Speakeasy look: dark green, brass gold and cream (RGB565 colours) ----
const uint16_t BG       = 0x08E3;        // deep bottle green
const uint16_t PANEL    = 0x1185;        // slightly lighter green for buttons and the reel window
const uint16_t GOLD     = 0xCD09;        // brass
const uint16_t GOLD_DIM = 0x5AA6;        // inner frame line
const uint16_t RAY      = 0x3A06;        // sunburst rays (gold faded into the background)
const uint16_t CREAM    = 0xEEB4;
const uint16_t MUTED    = 0x9D52;        // small print
const uint16_t CRIMSON  = 0xE247;
const uint16_t JADE     = 0x7E71;
const uint16_t SKY      = 0x8E1B;
const uint16_t PLUM     = 0xB45A;
const uint16_t TOPSHELF = 0xF62B;
const uint16_t COPPER   = 0xDC49;

Jar jars[6] = {
  {"TOP SHELF",    "The good stuff. Savor it.",          TOPSHELF, SND_TOP,    DEFAULT_POUR_MS},
  {"STANDARD",     "Respectable. Drink up.",             SKY,      SND_STD,    DEFAULT_POUR_MS},
  {"THE BAIT",     "Next player takes two shots!"      , JADE,     SND_BAIT,   DEFAULT_POUR_MS},
  {"THE PUNISHER", "Take a strike. No mercy.",           CRIMSON,  SND_PUNISH, DEFAULT_POUR_MS},
  {"HOUSE SPECIAL","The bartender's secret. Don't ask.", PLUM,     SND_STD,    DEFAULT_POUR_MS},
  {"JAR SIX",      "Mystery jar.",                       COPPER,   SND_STD,    DEFAULT_POUR_MS},
};

// ============================ GLOBALS ================================

TFT_eSPI tft;
DFRobotDFPlayerMini df;
Preferences prefs;

bool soundOk = false;

// The Bait rule: whoever plays after The Bait gets two separate shots. Their slam
// pours shot 1, then the machine waits for a second slam (free) to pour shot 2.
const int BAIT_JAR = 2;                  // index of THE BAIT in jars[]
bool baitOwed  = false;                  // the next player owes a double
int  freeShots = 0;                      // bonus shots waiting for a slam (no credit used)
int  credits = 0;                        // paid play: shots bought and not yet poured (saved on the machine)

// Payments (Stage 2). The service address and machine token are typed into the WiFi
// setup page and saved on the machine only. The link and price come from the service.
String payUrl, payToken, payLink, payPrice;
bool paymentsReady() { return payUrl.length() > 8 && payToken.length() >= 20; }
void saveCredits() { prefs.putInt("cred", credits); }

enum Mode { MODE_ROULETTE, MODE_MIXOLOGY };
Mode mode = MODE_ROULETTE;

const int W = 480, H = 320;

const Btn MODE_BTN = {32, 248, 200, 44};
const Btn SET_BTN  = {376, 18, 86, 34};   // small "SETUP" button, top right of the home screen

// ============================ HELPERS ================================

void setPump(int j, bool on) {
  digitalWrite(RELAY_PINS[j], (on != RELAY_ACTIVE_LOW) ? HIGH : LOW);
}

void allPumpsOff() {
  for (int j = 0; j < 6; j++) setPump(j, false);
}

// ---------- button light ----------
const int LED_CH = 0;                    // PWM channel for the MOSFET option

void ledRaw(uint8_t level) {             // 0 = off, 255 = full
  if (LED_DRIVER == LED_MOSFET) {
    ledcWrite(LED_CH, level);
  } else {
    bool on = level > 0;
    digitalWrite(LED_PIN, (on != RELAY_ACTIVE_LOW) ? HIGH : LOW);
  }
}

void ledSetup() {
  if (LED_DRIVER == LED_MOSFET) {
    ledcSetup(LED_CH, 500, 8);           // 500 Hz suits optocoupler-isolated modules
    ledcAttachPin(LED_PIN, LED_CH);
  } else {
    pinMode(LED_PIN, OUTPUT);
  }
  ledRaw(0);
}

bool canPour() {
  return FREE_PLAY || credits > 0;
}

// Call often while idle: pulses when a drink is available, dark when not.
void ledIdle() {
  if (!canPour()) { ledRaw(0); return; }
  uint32_t t = millis();
  if (LED_DRIVER == LED_MOSFET) {
    float phase = (t % 1600) / 1600.0f;  // 1.6 s per breath
    float b = 0.5f - 0.5f * cosf(phase * 2 * PI);
    ledRaw((uint8_t)(10 + b * 245));
  } else if (LED_RELAY_FLASH) {
    ledRaw((t / 1000) % 2 ? 255 : 0);
  } else {
    ledRaw(255);
  }
}

void play(uint8_t n) {
  if (soundOk) df.playMp3Folder(n);
}

bool hit(const Btn& b, uint16_t x, uint16_t y) {
  return x >= b.x && x < b.x + b.w && y >= b.y && y < b.y + b.h;
}

// ---- text: four built-in smooth fonts ----
// FontId (F_TITLE, F_HEAD, F_BODY, F_SMALL = Limelight 50 / 30 / 22, Josefin Sans 18) is in Fonts.h
int curFont = -1;

void useFont(FontId f) {
  if (curFont == f) return;
  tft.loadFont(FONT_DATA[f]);
  curFont = f;
}

int textW(const char* s, FontId f) { useFont(f); return tft.textWidth(s); }

// The largest of the given fonts that fits in maxW pixels.
FontId fitFont(const char* s, int maxW, FontId big, FontId small) {
  for (int f = big; f <= small; f++) if (textW(s, (FontId)f) <= maxW) return (FontId)f;
  return small;
}

// Always pass the colour underneath: the screen can't be read back to blend the edges.
void text(const char* s, int x, int y, FontId f, uint16_t color,
          uint8_t datum = MC_DATUM, uint16_t bg = BG) {
  useFont(f);
  tft.setTextDatum(datum);
  tft.setTextColor(color, bg);
  tft.drawString(s, x, y);
}

// Older screens ask for TFT_eSPI font 2 / font 4 (and size 2); map them onto the new fonts.
void centerText(const char* s, int y, int font, uint16_t color, uint8_t size = 1) {
  FontId f = (font == 2) ? F_SMALL : (size > 1) ? F_HEAD : F_BODY;
  if (f != F_SMALL) f = fitFont(s, W - 24, f, F_SMALL);
  useFont(f);
  int h = tft.fontHeight();
  tft.fillRect(0, y - h / 2 - 2, W, h + 4, BG);   // smooth text doesn't erase what was there
  text(s, W / 2, y, f, color);
}

// Brass-framed button on a dark panel; the label takes the accent colour.
void drawBtn(const Btn& b, const char* label, uint16_t accent) {
  tft.fillRect(b.x, b.y, b.w, b.h, PANEL);
  tft.drawRect(b.x, b.y, b.w, b.h, accent);
  tft.drawRect(b.x + 1, b.y + 1, b.w - 2, b.h - 2, accent);
  tft.drawRect(b.x + 4, b.y + 4, b.w - 8, b.h - 8, GOLD_DIM);
  FontId f = fitFont(label, b.w - 14, strlen(label) == 1 ? F_HEAD : F_BODY, F_SMALL);  // big - and +
  text(label, b.x + b.w / 2, b.y + b.h / 2 + 1, f, accent, MC_DATUM, PANEL);
}

// Gold diamond, the little ornament used on rules and frames.
void diamond(int cx, int cy, int r, uint16_t c) {
  tft.fillTriangle(cx - r, cy, cx, cy - r, cx + r, cy, c);
  tft.fillTriangle(cx - r, cy, cx, cy + r, cx + r, cy, c);
}

// Horizontal rule with a diamond in the middle.
void decoRule(int y, int halfW, uint16_t c) {
  tft.drawFastHLine(W / 2 - halfW, y, halfW * 2, c);
  tft.drawFastHLine(W / 2 - halfW, y + 1, halfW * 2, c);
  diamond(W / 2, y, 7, c);
}

// Double frame around the screen with diamonds at the corners.
void decoFrame(uint16_t c) {
  tft.drawRect(10, 10, W - 20, H - 20, c);
  tft.drawRect(11, 11, W - 22, H - 22, c);
  tft.drawRect(16, 16, W - 32, H - 32, GOLD_DIM);
  diamond(10, 10, 6, c); diamond(W - 11, 10, 6, c);
  diamond(10, H - 11, 6, c); diamond(W - 11, H - 11, 6, c);
}

// Art deco sunburst: thin rays fanning down from the top centre.
void sunburst(uint16_t c, int len) {
  const int cx = W / 2, cy = -20;
  for (int a = 14; a <= 166; a += 8) {
    float r1 = a * DEG_TO_RAD, r2 = (a + 2) * DEG_TO_RAD;
    tft.fillTriangle(cx, cy, cx + cosf(r1) * len, cy + sinf(r1) * len,
                     cx + cosf(r2) * len, cy + sinf(r2) * len, c);
  }
}

// Touch with a simple debounce
bool getTap(uint16_t& x, uint16_t& y) {
  static uint32_t last = 0;
  if (millis() - last < 250) return false;
  if (tft.getTouch(&x, &y)) { last = millis(); return true; }
  return false;
}

void waitButtonRelease() {
  while (digitalRead(BUTTON_PIN) == LOW) delay(10);
  delay(50);
}

// Returns 0 = nothing, 1 = tap, 2 = long hold
int pollButton() {
  static bool     wasDown   = false;
  static uint32_t downAt    = 0;
  static bool     longFired = false;

  bool down = digitalRead(BUTTON_PIN) == LOW;
  uint32_t now = millis();

  if (down && !wasDown) { downAt = now; longFired = false; }
  wasDown = down;

  if (down && !longFired && now - downAt > LONG_PRESS_MS) { longFired = true; return 2; }
  if (!down && downAt && !longFired && now - downAt > 30) { downAt = 0; return 1; }
  if (!down) downAt = 0;
  return 0;
}

// ============================ STORAGE ================================

// Odds: each jar has a weight (0-100, steps of 5). Its chance is its weight divided by
// the total, so the numbers don't have to add up to 100. 0 = that jar never comes up.
// Chris's starting odds: Top Shelf 20, Standard 25, Bait 10, Punisher 20, House Special 25.
const uint8_t DEFAULT_ODDS[6] = {20, 25, 10, 20, 25, 0};
const uint8_t ODDS_VERSION = 2;          // bump to push new DEFAULT_ODDS over saved ones
uint8_t jarOdds[6];

void loadSettings() {
  bool resetOdds = prefs.getUChar("oddsv", 0) != ODDS_VERSION;
  if (resetOdds) prefs.putUChar("oddsv", ODDS_VERSION);
  for (int j = 0; j < NUM_JARS; j++) {
    char ok[6]; snprintf(ok, sizeof(ok), "od%d", j);
    if (resetOdds) prefs.putUChar(ok, DEFAULT_ODDS[j]);
    jarOdds[j] = prefs.getUChar(ok, DEFAULT_ODDS[j]);
    char key[6]; snprintf(key, sizeof(key), "ms%d", j);
    jars[j].pourMs = prefs.getUInt(key, DEFAULT_POUR_MS);
  }
}

void saveOdds(int j) {
  char key[6]; snprintf(key, sizeof(key), "od%d", j);
  prefs.putUChar(key, jarOdds[j]);
}

int oddsTotal() {
  int t = 0;
  for (int j = 0; j < NUM_JARS; j++) t += jarOdds[j];
  return t;
}

// Pick a jar using the odds.
int pickJar() {
  int total = oddsTotal();
  if (total <= 0) return random(NUM_JARS);
  int r = random(total);
  for (int j = 0; j < NUM_JARS; j++) {
    if (r < jarOdds[j]) return j;
    r -= jarOdds[j];
  }
  return 0;
}

// Next jar shown on the spinning reel (skips jars that can't come up).
int nextReelJar(int idx) {
  for (int k = 1; k <= NUM_JARS; k++) {
    int j = (idx + k) % NUM_JARS;
    if (jarOdds[j] > 0 || oddsTotal() == 0) return j;
  }
  return (idx + 1) % NUM_JARS;
}

void savePourTime(int j) {
  char key[6]; snprintf(key, sizeof(key), "ms%d", j);
  prefs.putUInt(key, jars[j].pourMs);
}

void calibrateTouch() {
  uint16_t cal[5];
  tft.fillScreen(BG);
  centerText("TOUCH CALIBRATION", 120, 4, CREAM);
  centerText("Press firmly on each corner arrow", 170, 2, MUTED);
  delay(1500);
  tft.fillScreen(BG);
  tft.calibrateTouch(cal, GOLD, BG, 15);
  prefs.putBytes("cal", cal, sizeof(cal));
  tft.setTouch(cal);
}

void loadTouch(bool force) {
  uint16_t cal[5];
  if (!force && prefs.getBytesLength("cal") == sizeof(cal)) {
    prefs.getBytes("cal", cal, sizeof(cal));
    tft.setTouch(cal);
  } else {
    calibrateTouch();
  }
}

// ============================ SCREENS ================================

// QR code on a cream card. Returns false if the text is too long to fit.
bool drawQR(const char* txt, int x, int y, int box) {
  static uint8_t qr[qrcodegen_BUFFER_LEN_FOR_VERSION(10)], tmp[qrcodegen_BUFFER_LEN_FOR_VERSION(10)];
  if (!qrcodegen_encodeText(txt, tmp, qr, qrcodegen_Ecc_MEDIUM, 1, 10, qrcodegen_Mask_AUTO, true)) return false;
  int n = qrcodegen_getSize(qr);
  int m = (box - 8) / n;                 // pixels per module, with a quiet border
  int off = (box - n * m) / 2;
  tft.fillRect(x, y, box, box, CREAM);
  for (int r = 0; r < n; r++)
    for (int c = 0; c < n; c++)
      if (qrcodegen_getModule(qr, c, r)) tft.fillRect(x + off + c * m, y + off + r * m, m, m, BG);
  return true;
}

bool showQR() { return !FREE_PLAY && payLink.length() > 0; }

void drawIdle() {
  tft.fillScreen(BG);
  sunburst(RAY, 175);
  decoFrame(GOLD);

  text("SETUP", SET_BTN.x + SET_BTN.w / 2, SET_BTN.y + SET_BTN.h / 2 + 2, F_SMALL, GOLD);

  if (showQR()) {
    // Paid play: title on the left, QR code to buy shots on the right
    const int cx = 168;
    text("POUR",      cx, 86,  F_TITLE, CREAM);
    text("DECISIONS", cx, 134, F_HEAD,  GOLD);
    tft.drawFastHLine(cx - 110, 160, 220, GOLD);
    tft.drawFastHLine(cx - 110, 161, 220, GOLD);
    diamond(cx, 160, 7, GOLD);
    text(payPrice.c_str(), cx, 186, fitFont(payPrice.c_str(), 250, F_SMALL, F_SMALL), CREAM);
    drawQR(payLink.c_str(), 326, 34, 124);
    text("SCAN TO PLAY", 388, 176, F_SMALL, GOLD);
  } else {
    text("POUR",      W / 2, 86,  F_TITLE, CREAM);
    text("DECISIONS", W / 2, 134, F_HEAD,  GOLD);
    decoRule(160, 130, GOLD);
    text("MYSTERY SHOT MACHINE", W / 2, 186, F_SMALL, CREAM);
  }

  drawBtn(MODE_BTN, mode == MODE_ROULETTE ? "ROULETTE" : "MIXOLOGY",
          mode == MODE_ROULETTE ? GOLD : SKY);

  if (freeShots > 0) {
    text("SHOT 2 OF 2", W - 34, MODE_BTN.y + MODE_BTN.h / 2, F_BODY, JADE, MR_DATUM);
  } else if (baitOwed) {
    text("NEXT: 2 SHOTS", W - 34, MODE_BTN.y + MODE_BTN.h / 2, F_BODY, CRIMSON, MR_DATUM);
  } else if (FREE_PLAY) {
    text("FREE PLAY", W - 34, MODE_BTN.y + MODE_BTN.h / 2, F_BODY, CREAM, MR_DATUM);
  } else {
    char buf[20]; snprintf(buf, sizeof(buf), "CREDITS: %d", credits);
    text(buf, W - 34, MODE_BTN.y + MODE_BTN.h / 2, F_BODY, CREAM, MR_DATUM);
  }
}

void blinkPrompt() {
  static uint32_t last = 0;
  static bool on = true;
  if (millis() - last < 600) return;
  last = millis();
  on = !on;

  const char* prompt = freeShots > 0 ? "NEW GLASS, SLAM AGAIN"
                     : canPour()     ? "SLAM THE BUTTON"
                     :                 "SCAN THE CODE TO PLAY";
  const int y = 222;
  int half = textW(prompt, F_BODY) / 2 + 22;     // text plus a diamond on each side
  if (on) {
    text(prompt, W / 2, y, F_BODY, CREAM);
    diamond(W / 2 - half, y - 1, 5, GOLD);
    diamond(W / 2 + half, y - 1, 5, GOLD);
  } else {
    // Blank the whole area (spaces are narrower than letters, so never "draw spaces" over it)
    tft.fillRect(W / 2 - half - 7, y - 16, half * 2 + 15, 32, BG);
  }
}

// The reel window on the spin screen
const int REEL_X = 40, REEL_Y = 112, REEL_W = W - 80, REEL_H = 96;

void drawReelFrame(uint16_t c) {
  tft.drawRect(REEL_X, REEL_Y, REEL_W, REEL_H, c);
  tft.drawRect(REEL_X + 1, REEL_Y + 1, REEL_W - 2, REEL_H - 2, c);
  diamond(REEL_X - 14, REEL_Y + REEL_H / 2, 7, c);              // pay-line markers
  diamond(REEL_X + REEL_W + 13, REEL_Y + REEL_H / 2, 7, c);
}

void drawReel(int j, bool final) {
  tft.fillRect(REEL_X + 4, REEL_Y + 4, REEL_W - 8, REEL_H - 8, PANEL);
  uint16_t c = final ? jars[j].color : CREAM;
  if (final) drawReelFrame(c);
  FontId f = fitFont(jars[j].name, REEL_W - 30, F_HEAD, F_BODY);
  text(jars[j].name, W / 2, REEL_Y + REEL_H / 2 + 2, f, c, MC_DATUM, PANEL);
}

void spinTo(int winner, const char* header) {
  tft.fillScreen(BG);
  decoFrame(GOLD);
  text(header, W / 2, 56, fitFont(header, W - 60, F_HEAD, F_BODY), GOLD);
  decoRule(84, 110, GOLD_DIM);
  drawReelFrame(GOLD);
  play(SND_SPIN);

  int steps = 20 + random(6);
  int idx = pickJar();
  for (int s = 0; s < steps; s++) {
    bool last = (s == steps - 1);
    idx = last ? winner : nextReelJar(idx);
    drawReel(idx, last);
    delay(30 + (s * s) / 3);             // starts fast, slows to a stop
  }
}

void pourJar(int j) {
  const int bx = 64, by = 256, bw = W - 128, bh = 18;
  text("POURING...", W / 2, 236, F_SMALL, MUTED);
  tft.drawRect(bx - 3, by - 3, bw + 6, bh + 6, GOLD);
  diamond(bx - 14, by + bh / 2, 6, GOLD);
  diamond(bx + bw + 13, by + bh / 2, 6, GOLD);
  play(SND_POUR);

  uint32_t dur = jars[j].pourMs;
  uint32_t start = millis();
  setPump(j, true);
  while (millis() - start < dur) {
    int fill = (int)((millis() - start) * (uint32_t)bw / dur);
    tft.fillRect(bx, by, fill, bh, jars[j].color);
    delay(20);
  }
  setPump(j, false);
  tft.fillRect(bx, by, bw, bh, jars[j].color);
}

void showResult(int j, uint32_t holdMs) {
  play(jars[j].sound);
  uint16_t c = jars[j].color;
  tft.fillScreen(BG);
  sunburst(tft.alphaBlend(56, c, BG), 165);
  decoFrame(c);

  text("YOU GOT", W / 2, 58, F_SMALL, CREAM);
  text(jars[j].name, W / 2, 112, fitFont(jars[j].name, W - 70, F_TITLE, F_HEAD), c);
  decoRule(156, 120, c);
  text(jars[j].line, W / 2, 196, fitFont(jars[j].line, W - 50, F_BODY, F_SMALL), CREAM);
  text("Drink it.", W / 2, 256, F_SMALL, MUTED);

  uint32_t start = millis();
  while (millis() - start < holdMs) {     // a button slam skips ahead
    if (digitalRead(BUTTON_PIN) == LOW && millis() - start > 800) break;
    delay(10);
  }
  waitButtonRelease();
}

void denied() {
  play(SND_DENIED);
  tft.fillScreen(BG);
  decoFrame(CRIMSON);
  bool needMore = credits > 0;           // e.g. Mixology needs 3
  text(needMore ? "NOT ENOUGH" : "NO CREDITS", 160, 70, F_HEAD, CRIMSON);
  text(needMore ? "Mixology takes 3 credits." : "Scan the code to buy shots,", 160, 128,
       F_SMALL, CREAM);
  text(needMore ? "Buy more, or play Roulette." : "then slam the button.", 160, 154, F_SMALL, CREAM);
  if (payPrice.length()) text(payPrice.c_str(), 160, 200, fitFont(payPrice.c_str(), 270, F_SMALL, F_SMALL), GOLD);
  if (payLink.length()) drawQR(payLink.c_str(), 312, 60, 140);
  else text("Ask staff to set up payments.", 160, 240, F_SMALL, MUTED);
  delay(6000);
}

// ============================ GAME ===================================

void doubleTroubleIntro() {
  play(SND_BAIT);
  tft.fillScreen(BG);
  sunburst(tft.alphaBlend(56, CRIMSON, BG), 165);
  decoFrame(CRIMSON);
  text("DOUBLE", W / 2, 92,  F_TITLE, CRIMSON);
  text("TROUBLE", W / 2, 146, F_HEAD, CREAM);
  decoRule(176, 120, CRIMSON);
  text("The last player got The Bait.", W / 2, 208, F_SMALL, CREAM);
  text("You take two shots. Two glasses.", W / 2, 236, F_SMALL, CREAM);
  delay(3500);
}

void shotTwoPrompt() {
  play(SND_STD);
  tft.fillScreen(BG);
  decoFrame(JADE);
  text("ONE MORE", W / 2, 110, F_HEAD, JADE);
  decoRule(146, 110, JADE);
  text("New glass under the nozzle,", W / 2, 186, F_BODY, CREAM);
  text("then slam the button again.", W / 2, 220, F_BODY, CREAM);
  delay(3000);
}

void playRound() {
  bool bonus = freeShots > 0;            // shot 2 of a double: always one free Roulette pour
  bool doubleTrouble = !bonus && baitOwed;
  int pours = (!bonus && mode == MODE_MIXOLOGY) ? 3 : 1;

  if (bonus) {
    freeShots--;
  } else if (!FREE_PLAY) {
    if (credits < pours) { denied(); return; }
    credits -= pours;
    saveCredits();
  }

  play(SND_PRESS);
  delay(250);
  if (doubleTrouble) { baitOwed = false; doubleTroubleIntro(); }

  if (bonus || mode == MODE_ROULETTE) {
    int w = pickJar();
    spinTo(w, bonus ? "SHOT 2 OF 2" : doubleTrouble ? "SHOT 1 OF 2" : "FATE IS DECIDING...");
    pourJar(w);
    showResult(w, 5000);
    if (w == BAIT_JAR) baitOwed = true;  // the next player pays for it
    if (doubleTrouble) { freeShots = 1; shotTwoPrompt(); }
    return;
  }

  // Blind Mixology: three random pours into one glass
  play(SND_MIX);
  tft.fillScreen(BG);
  sunburst(RAY, 175);
  decoFrame(GOLD);
  text("BLIND",    W / 2, 100, F_TITLE, SKY);
  text("MIXOLOGY", W / 2, 152, F_HEAD,  CREAM);
  decoRule(182, 120, GOLD);
  text("Three pours. One glass. No refunds.", W / 2, 220, F_SMALL, MUTED);
  delay(2500);

  int picks[3];
  for (int p = 0; p < 3; p++) {
    picks[p] = pickJar();
    char hdr[20]; snprintf(hdr, sizeof(hdr), "POUR %d OF 3", p + 1);
    spinTo(picks[p], hdr);
    pourJar(picks[p]);
    delay(700);
  }

  play(SND_PUNISH);                      // the cocktail is always a threat
  tft.fillScreen(BG);
  decoFrame(GOLD);
  text("YOUR COCKTAIL", W / 2, 54, F_HEAD, GOLD);
  decoRule(82, 110, GOLD_DIM);
  for (int p = 0; p < 3; p++) {
    char line[32]; snprintf(line, sizeof(line), "%d.  %s", p + 1, jars[picks[p]].name);
    text(line, W / 2, 124 + p * 44, F_BODY, jars[picks[p]].color);
  }
  text("Finish it before the round ends.", W / 2, 270, F_SMALL, MUTED);

  uint32_t start = millis();
  while (millis() - start < 7000) {
    if (digitalRead(BUTTON_PIN) == LOW && millis() - start > 800) break;
    delay(10);
  }
  waitButtonRelease();
  if (doubleTrouble) { freeShots = 1; shotTwoPrompt(); }
}

// ======================= WIFI + REMOTE UPDATES =======================

void showMessage(const char* title, const char* line, uint16_t color);

uint32_t lastActivity  = 0;              // last button press / screen tap / round
uint32_t lastCheck     = 0;
int      latestVersion = -1;             // -1 = not checked yet
bool     appMarkedGood = false;

// Lets a new version prove itself before it is kept: if it crashes within its
// first 2 minutes, the ESP32 falls back to the previous version on restart.
extern "C" bool verifyRollbackLater() { return true; }

void markAppGoodAfterUptime() {
  if (!appMarkedGood && millis() > 120000) {
    esp_ota_mark_app_valid_cancel_rollback();
    appMarkedGood = true;
  }
}

void wifiStart() {
  WiFi.mode(WIFI_STA);
  WiFi.setAutoReconnect(true);
  WiFi.begin();                          // uses the network saved by the setup hotspot
  configTime(0, 0, "pool.ntp.org", "time.google.com");   // payment requests carry the time
}

bool wifiUp() { return WiFi.status() == WL_CONNECTED; }

// Fetch a small text file from the latest release. Returns "" on failure.
String fetchText(const char* name) {
  if (!wifiUp()) return "";
  WiFiClientSecure client;
  client.setInsecure();                  // the download is trusted by its signature, not the connection
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(8000);
  String url = String(UPDATE_URL) + name;
  if (!http.begin(client, url)) return "";
  int code = http.GET();
  String body = (code == 200) ? http.getString() : "";
  http.end();
  body.trim();
  return body;
}

void checkForUpdate() {
  lastCheck = millis();
  String v = fetchText("version.txt");
  if (v.length()) latestVersion = v.toInt();
}

bool updateAvailable() { return latestVersion > FW_VERSION; }

void updateScreen(const char* line, uint16_t color) {
  tft.fillScreen(BG);
  centerText("UPDATING", 70, 4, GOLD, 2);
  centerText(line, 150, 4, color);
  centerText("Don't unplug the machine.", 290, 2, MUTED);
}

// Downloads, verifies the signature, installs and restarts.
// Returns only if something went wrong (the old version keeps running).
void installUpdate() {
  allPumpsOff();
  ledRaw(0);
  updateScreen("Checking signature...", CREAM);

  // 1. the signature file (an ECDSA signature over the firmware)
  uint8_t sig[80]; size_t sigLen = 0;
  {
    WiFiClientSecure c; c.setInsecure();
    HTTPClient http; http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS); http.setTimeout(8000);
    if (http.begin(c, String(UPDATE_URL) + "firmware.sig") && http.GET() == 200) {
      WiFiClient* st = http.getStreamPtr();
      int len = http.getSize();
      if (len <= 0 || len > (int)sizeof(sig)) len = sizeof(sig);
      uint32_t t0 = millis();
      while ((int)sigLen < len && sigLen < sizeof(sig) && millis() - t0 < 8000) {
        if (st->available()) sig[sigLen++] = st->read(); else delay(2);
      }
    }
    http.end();
  }
  if (sigLen < 8) { updateScreen("Couldn't download update.", CRIMSON); delay(3000); return; }

  // 2. stream the firmware into the spare flash slot, hashing it as it goes
  WiFiClientSecure client; client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(15000);
  if (!http.begin(client, String(UPDATE_URL) + "firmware.bin") || http.GET() != 200) {
    http.end(); updateScreen("Couldn't download update.", CRIMSON); delay(3000); return;
  }
  int total = http.getSize();
  if (total <= 0 || !Update.begin(total)) {
    http.end(); updateScreen("Not enough space for update.", CRIMSON); delay(3000); return;
  }

  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  mbedtls_sha256_starts(&sha, 0);

  WiFiClient* stream = http.getStreamPtr();
  uint8_t buf[1024];
  int done = 0;
  uint32_t lastData = millis();
  const int bx = 40, by = 200, bw = W - 80, bh = 22;
  tft.drawRect(bx - 2, by - 2, bw + 4, bh + 4, CREAM);
  centerText("Downloading...", 150, 4, CREAM);

  while (done < total && millis() - lastData < 15000) {
    size_t avail = stream->available();
    if (!avail) { delay(5); continue; }
    int n = stream->readBytes(buf, min(avail, sizeof(buf)));
    if (n <= 0) continue;
    mbedtls_sha256_update(&sha, buf, n);
    if (Update.write(buf, n) != (size_t)n) break;
    done += n;
    lastData = millis();
    tft.fillRect(bx, by, (int)((int64_t)done * bw / total), bh, JADE);
  }
  http.end();

  uint8_t hash[32];
  mbedtls_sha256_finish(&sha, hash);
  mbedtls_sha256_free(&sha);

  if (done != total) { Update.abort(); updateScreen("Download interrupted.", CRIMSON); delay(3000); return; }

  // 3. only keep it if the signature matches our public key
  mbedtls_pk_context pk;
  mbedtls_pk_init(&pk);
  bool ok = mbedtls_pk_parse_public_key(&pk, (const unsigned char*)UPDATE_PUBKEY, sizeof(UPDATE_PUBKEY)) == 0 &&
            mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, hash, sizeof(hash), sig, sigLen) == 0;
  mbedtls_pk_free(&pk);

  if (!ok) { Update.abort(); updateScreen("Update rejected: bad signature.", CRIMSON); delay(4000); return; }
  if (!Update.end(true)) { updateScreen("Install failed.", CRIMSON); delay(3000); return; }

  updateScreen("Installed! Restarting...", JADE);
  delay(1500);
  ESP.restart();
}

// Called from loop() on the home screen.
void networkTick() {
  markAppGoodAfterUptime();
  if (!wifiUp()) return;
  bool due = (latestVersion < 0 && millis() > 60000) || millis() - lastCheck > UPDATE_CHECK_EVERY_MS;
  if (due) checkForUpdate();
  if (updateAvailable() && freeShots == 0 && millis() - lastActivity > UPDATE_IDLE_MS) installUpdate();
}

// ======================= PAYMENTS (STAGE 2) ==========================
// The machine never talks to Square. Square tells our Cloudflare service (worker/ in the
// repo) about each payment; the machine asks the service for new credits every few seconds.
// Both directions are signed with the machine token (HMAC-SHA256), so the answers can't be
// faked and an old request can't be replayed.

String hmacHex(const String& msg) {
  uint8_t out[32];
  mbedtls_md_hmac(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
                  (const uint8_t*)payToken.c_str(), payToken.length(),
                  (const uint8_t*)msg.c_str(), msg.length(), out);
  char hex[65];
  for (int i = 0; i < 32; i++) sprintf(hex + i * 2, "%02x", out[i]);
  return String(hex);
}

// Pulls "key":"value" or "key":number out of a small JSON answer.
String jsonField(const String& body, const char* key) {
  String k = String("\"") + key + "\":";
  int i = body.indexOf(k);
  if (i < 0) return "";
  i += k.length();
  if (body[i] != '"') {
    int e = i;
    while (e < (int)body.length() && (isDigit(body[e]) || body[e] == '-')) e++;
    return body.substring(i, e);
  }
  String v;
  for (int j = i + 1; j < (int)body.length(); j++) {
    char c = body[j];
    if (c == '\\' && j + 1 < (int)body.length()) { v += body[++j]; continue; }
    if (c == '"') return v;
    v += c;
  }
  return "";
}

// Signed GET to the payment service. Returns the body ("" on failure) and the nonce used.
String payRequest(const char* action, String& nonce) {
  time_t now = time(nullptr);
  if (!paymentsReady() || !wifiUp() || now < 1700000000) return "";   // no clock yet
  char n[33];
  for (int i = 0; i < 16; i++) sprintf(n + i * 2, "%02x", (unsigned)(esp_random() & 0xFF));
  nonce = n;
  String t = String((uint32_t)now);
  String url = payUrl + "/" + action + "?n=" + nonce + "&t=" + t +
               "&sig=" + hmacHex(String(action) + ":" + nonce + ":" + t);
  static WiFiClientSecure client;
  client.setInsecure();                  // trust comes from the HMAC signatures, not TLS
  HTTPClient http;
  http.setReuse(true);
  http.setTimeout(5000);
  if (!http.begin(client, url)) return "";
  int code = http.GET();
  String body = (code == 200) ? http.getString() : "";
  http.end();
  return body;
}

void fetchPayConfig() {
  String nonce, body = payRequest("config", nonce);
  if (!body.length()) return;
  String link = jsonField(body, "link"), price = jsonField(body, "price");
  if (jsonField(body, "sig") != hmacHex("config:" + nonce + ":" + link + "|" + price)) return;
  if (link != payLink || price != payPrice) {
    payLink = link; payPrice = price;
    prefs.putString("plink", payLink);
    prefs.putString("pprice", payPrice);
    if (!FREE_PLAY) drawIdle();
  }
}

// Called from loop() on the home screen. Returns true if credits arrived.
bool payTick() {
  static uint32_t lastPoll = 0, lastConfig = 0;
  if (FREE_PLAY || !paymentsReady() || !wifiUp()) return false;
  if (lastConfig == 0 || millis() - lastConfig > 10UL * 60 * 1000) {
    lastConfig = millis();
    fetchPayConfig();
  }
  if (millis() - lastPoll < 5000) return false;
  lastPoll = millis();
  String nonce, body = payRequest("claim", nonce);
  if (!body.length()) return false;
  String got = jsonField(body, "credits");
  if (jsonField(body, "sig") != hmacHex("credits:" + nonce + ":" + got)) return false;
  int n = got.toInt();
  if (n <= 0 || n > 200) return false;
  credits += n;
  saveCredits();
  play(SND_PRESS);
  return true;
}

void loadPayments() {
  FREE_PLAY = !prefs.getBool("paid", false);
  credits   = prefs.getInt("cred", 0);
  payUrl    = prefs.getString("purl", "");
  payToken  = prefs.getString("ptok", "");
  payLink   = prefs.getString("plink", "");
  payPrice  = prefs.getString("pprice", "");
}

// ======================= SETTINGS (PASSWORD) =========================

// ---- number keypad ----
const int KP_W = 100, KP_H = 52, KP_GAP = 8;
const int KP_X = (480 - 3 * KP_W - 2 * KP_GAP) / 2, KP_Y = 66;
const char* KP_KEYS[12] = {"1","2","3","4","5","6","7","8","9","CLR","0","OK"};

Btn keyRect(int i) {
  return { KP_X + (i % 3) * (KP_W + KP_GAP), KP_Y + (i / 3) * (KP_H + KP_GAP), KP_W, KP_H };
}

void drawPinDots(const char* prompt, int n, uint16_t color) {
  tft.fillRect(0, 18, W, 40, BG);
  if (n == 0) { centerText(prompt, 36, 4, GOLD); return; }
  int total = n * 28;
  for (int i = 0; i < n; i++) tft.fillCircle(W / 2 - total / 2 + 14 + i * 28, 36, 9, color);
}

// Lets the user type up to 8 digits. Returns false on CLR-from-empty or 20 s idle.
bool keypadEntry(const char* prompt, char* out) {
  tft.fillScreen(BG);
  for (int i = 0; i < 12; i++) {
    uint16_t c = (i == 9) ? CRIMSON : (i == 11) ? JADE : GOLD;
    drawBtn(keyRect(i), KP_KEYS[i], c);
  }
  int n = 0; out[0] = 0;
  drawPinDots(prompt, 0, CREAM);
  uint32_t lastTap = millis();
  while (millis() - lastTap < 20000) {
    uint16_t x, y;
    if (!getTap(x, y)) { delay(10); continue; }
    lastTap = millis();
    for (int i = 0; i < 12; i++) {
      if (!hit(keyRect(i), x, y)) continue;
      if (i == 9)  { if (n == 0) return false; n = 0; out[0] = 0; }
      else if (i == 11) { if (n > 0) return true; }
      else if (n < 8) { out[n++] = KP_KEYS[i][0]; out[n] = 0; }
      drawPinDots(prompt, n, CREAM);
    }
  }
  return false;
}

String storedPin() { return prefs.getString("pin", SETTINGS_PIN); }

bool askPassword() {
  char entry[9];
  for (int tries = 0; tries < 3; tries++) {
    if (!keypadEntry("ENTER PASSWORD", entry)) return false;
    if (storedPin() == entry) { play(SND_PRESS); return true; }
    play(SND_DENIED);
    drawPinDots("", strlen(entry), CRIMSON);
    delay(700);
  }
  return false;
}

void changePassword() {
  char a[9], b[9];
  if (!keypadEntry("NEW PASSWORD", a)) return;
  if (strlen(a) < 4) { showMessage("TOO SHORT", "Use at least 4 digits.", CRIMSON); return; }
  if (!keypadEntry("TYPE IT AGAIN", b)) return;
  if (strcmp(a, b) != 0) { showMessage("DIDN'T MATCH", "Password not changed.", CRIMSON); return; }
  prefs.putString("pin", a);
  showMessage("SAVED", "New password is set.", JADE);
}

// ---- running pumps from the settings screens ----
const Btn STOP_BTN = {170, 262, 140, 46};

bool runPumpTimed(int j, uint32_t ms, const char* label) {
  tft.fillRect(0, 130, W, 120, BG);
  char buf[40]; snprintf(buf, sizeof(buf), "%s  %d / %d", label, j + 1, NUM_JARS);
  centerText(buf, 150, 4, GOLD);
  centerText(jars[j].name, 190, 4, jars[j].color);
  const int bx = 40, by = 222, bw = W - 80, bh = 20;
  tft.drawRect(bx - 2, by - 2, bw + 4, bh + 4, CREAM);

  uint32_t start = millis();
  setPump(j, true);
  while (millis() - start < ms) {
    tft.fillRect(bx, by, (int)((millis() - start) * (uint32_t)bw / ms), bh, jars[j].color);
    uint16_t x, y;
    if (getTap(x, y) && hit(STOP_BTN, x, y)) { allPumpsOff(); return false; }
    delay(20);
  }
  setPump(j, false);
  return true;
}

bool runAllPumps(uint32_t ms, const char* label) {
  drawBtn(STOP_BTN, "STOP", CRIMSON);
  for (int j = 0; j < NUM_JARS; j++) {
    if (!runPumpTimed(j, ms, label)) return false;
    delay(300);
  }
  return true;
}

bool confirmStep(const char* title, const char* l1, const char* l2, const char* l3) {
  tft.fillScreen(BG);
  centerText(title, 34, 4, GOLD);
  centerText(l1, 100, 4, CREAM);
  centerText(l2, 140, 4, CREAM);
  centerText(l3, 190, 2, MUTED);
  const Btn cancel = {30, 252, 190, 54}, next = {260, 252, 190, 54};
  drawBtn(cancel, "CANCEL", CREAM);
  drawBtn(next, "NEXT", JADE);
  while (true) {
    uint16_t x, y;
    if (!getTap(x, y)) { delay(10); continue; }
    if (hit(next, x, y))   { play(SND_PRESS); return true; }
    if (hit(cancel, x, y)) return false;
  }
}

void showMessage(const char* title, const char* line, uint16_t color) {
  tft.fillScreen(BG);
  centerText(title, 120, 4, color, 2);
  centerText(line, 200, 4, CREAM);
  delay(2500);
}

void showDone(const char* title, const char* line) {
  play(SND_STD);
  showMessage(title, line, JADE);
}

void showStopped() {
  allPumpsOff();
  showMessage("STOPPED", "Pumps are off.", CRIMSON);
}

void primePumps() {
  if (!confirmStep("PRIME", "Fill the jars with your drinks.", "Glass under the nozzle.",
                   "Each pump runs for a few seconds to fill its line.")) return;
  tft.fillScreen(BG);
  centerText("PRIMING", 50, 4, CREAM, 2);
  if (runAllPumps(PRIME_MS, "PRIME")) showDone("PRIMED", "Ready to pour.");
  else showStopped();
}

void cleanCycle() {
  struct Step { const char *title, *l1, *l2, *l3, *label; uint32_t ms; };
  const Step steps[3] = {
    {"CLEAN 1 OF 3", "Cleaning solution in every jar.", "Bucket under the nozzle.",
     "Runs cleaning solution through each line.", "WASH", CLEAN_MS},
    {"CLEAN 2 OF 3", "Empty the jars, then fill", "each one with fresh water.",
     "Rinses the cleaner out of each line.", "RINSE", RINSE_MS},
    {"CLEAN 3 OF 3", "Take every tube out of its jar", "so the pumps pull air.",
     "Pushes the water out so the lines are left empty.", "EMPTY", PURGE_MS},
  };
  for (int s = 0; s < 3; s++) {
    if (!confirmStep(steps[s].title, steps[s].l1, steps[s].l2, steps[s].l3)) return;
    tft.fillScreen(BG);
    centerText(steps[s].title, 50, 4, CREAM);
    if (!runAllPumps(steps[s].ms, steps[s].label)) { showStopped(); return; }
  }
  showDone("ALL CLEAN", "Washed, rinsed and empty.");
}

// ---- WiFi setup through the machine's own hotspot ----
void wifiSetup() {
  WiFiManager wm;
  // Payment settings live on the page's "Setup" tab. Blank boxes keep what's saved.
  WiFiManagerParameter pUrl("purl", "Payment service address (https://...workers.dev)", payUrl.c_str(), 120);
  WiFiManagerParameter pTok("ptok", "Machine token (leave blank to keep the saved one)", "", 100);
  wm.addParameter(&pUrl);
  wm.addParameter(&pTok);
  bool wifiSaved = false, paramsSaved = false;
  wm.setParamsPage(true);
  wm.setSaveConfigCallback([&]() { wifiSaved = true; });
  wm.setSaveParamsCallback([&]() { paramsSaved = true; });
  wm.setConfigPortalBlocking(false);
  wm.setConfigPortalTimeout(300);
  wm.startConfigPortal(SETUP_AP_NAME, SETUP_AP_PASS);

  tft.fillScreen(BG);
  centerText("WIFI SETUP", 30, 4, GOLD);
  centerText("On your phone, join this WiFi:", 80, 2, MUTED);
  centerText(SETUP_AP_NAME, 108, 4, CREAM);
  centerText("Password:", 142, 2, MUTED);
  centerText(SETUP_AP_PASS, 168, 4, CREAM);
  centerText("Then pick your WiFi on the page that opens.", 206, 2, MUTED);
  const Btn cancel = {170, 252, 140, 50};
  drawBtn(cancel, "CANCEL", CREAM);

  uint32_t start = millis();
  while (millis() - start < 300000) {
    wm.process();
    if (paramsSaved) {
      paramsSaved = false;
      String u = String(pUrl.getValue()); u.trim();
      while (u.endsWith("/")) u.remove(u.length() - 1);
      String t = String(pTok.getValue()); t.trim();
      if (u.length()) { payUrl = u; prefs.putString("purl", payUrl); }
      if (t.length()) { payToken = t; prefs.putString("ptok", payToken); }
      payLink = ""; prefs.putString("plink", "");      // re-fetched from the new service
      wm.stopConfigPortal();
      showDone("SAVED", "Payment settings stored.");
      wifiStart();
      return;
    }
    if (wifiSaved && wifiUp()) {
      wm.stopConfigPortal();
      showDone("CONNECTED", WiFi.SSID().c_str());
      lastCheck = 0; latestVersion = -1;
      return;
    }
    uint16_t x, y;
    if (getTap(x, y) && hit(cancel, x, y)) break;
    delay(10);
  }
  wm.stopConfigPortal();
  wifiStart();
}

// ---- "More" page: WiFi, update, password, touch ----
void drawMore() {
  tft.fillScreen(BG);
  text("MORE SETTINGS", 12, 24, F_HEAD, GOLD, ML_DATUM);
  tft.drawFastHLine(12, 44, W - 24, GOLD_DIM);

  char line[64];
  if (wifiUp()) snprintf(line, sizeof(line), "WiFi: %s", WiFi.SSID().c_str());
  else          snprintf(line, sizeof(line), "WiFi: not connected");
  text(line, 12, 72, fitFont(line, W - 24, F_BODY, F_SMALL), CREAM, ML_DATUM);

  if (latestVersion < 0) snprintf(line, sizeof(line), "Version %d  (latest: not checked)", FW_VERSION);
  else if (updateAvailable()) snprintf(line, sizeof(line), "Version %d  (version %d available)", FW_VERSION, latestVersion);
  else snprintf(line, sizeof(line), "Version %d  (up to date)", FW_VERSION);
  text(line, 12, 108, fitFont(line, W - 24, F_BODY, F_SMALL), CREAM, ML_DATUM);

  drawBtn({10,  150, 225, 50}, "WIFI SETUP", SKY);
  drawBtn({245, 150, 225, 50}, updateAvailable() ? "INSTALL UPDATE" : "CHECK UPDATE", JADE);
  drawBtn({10,  210, 225, 50}, "PASSWORD", GOLD);
  drawBtn({245, 210, 225, 50}, "TOUCH", PLUM);
  drawBtn({10,  268, 225, 46}, FREE_PLAY ? "PLAY: FREE" : "PLAY: PAID", FREE_PLAY ? CREAM : JADE);
  drawBtn({245, 268, 225, 46}, "BACK", CREAM);
}

void moreMenu() {
  drawMore();
  while (true) {
    uint16_t x, y;
    if (!getTap(x, y)) { delay(10); continue; }
    if (hit({10, 150, 225, 50}, x, y)) { wifiSetup(); drawMore(); }
    else if (hit({245, 150, 225, 50}, x, y)) {
      if (updateAvailable()) installUpdate();
      else {
        tft.fillRect(0, 120, W, 26, BG);
        centerText(wifiUp() ? "Checking..." : "No WiFi - set it up first", 132, 2, MUTED);
        checkForUpdate();
      }
      drawMore();
    }
    else if (hit({10, 210, 225, 50}, x, y))  { changePassword(); drawMore(); }
    else if (hit({245, 210, 225, 50}, x, y)) { calibrateTouch(); drawMore(); }
    else if (hit({10, 268, 225, 46}, x, y)) {
      if (FREE_PLAY && !paymentsReady()) {
        showMessage("NOT SET UP", "Add payment details in WiFi Setup.", CRIMSON);
      } else {
        FREE_PLAY = !FREE_PLAY;
        prefs.putBool("paid", !FREE_PLAY);
      }
      drawMore();
    }
    else if (hit({245, 268, 225, 46}, x, y)) return;
  }
}

// ---- odds page: how likely each jar is ----
const Btn ODDS_BACK = {10, 268, 460, 46};

int oddsRowH() { return (NUM_JARS > 4) ? 42 : 50; }
Btn oddsMinus(int j) { return {300, 46 + j * oddsRowH() + 3, 76, oddsRowH() - 8}; }
Btn oddsPlus(int j)  { return {390, 46 + j * oddsRowH() + 3, 76, oddsRowH() - 8}; }

void drawOdds() {
  tft.fillScreen(BG);
  text("ODDS", 12, 22, F_HEAD, GOLD, ML_DATUM);
  text("chance each jar comes up", W - 12, 24, F_SMALL, MUTED, MR_DATUM);
  tft.drawFastHLine(12, 40, W - 24, GOLD_DIM);
  int total = oddsTotal();
  for (int j = 0; j < NUM_JARS; j++) {
    int y = 46 + j * oddsRowH() + oddsRowH() / 2;
    text(jars[j].name, 12, y, F_SMALL, jars[j].color, ML_DATUM);
    char pct[8];
    if (jarOdds[j] == 0) snprintf(pct, sizeof(pct), "OFF");
    else snprintf(pct, sizeof(pct), "%d%%", total ? (jarOdds[j] * 100 + total / 2) / total : 0);
    text(pct, 288, y, F_BODY, jarOdds[j] ? CREAM : MUTED, MR_DATUM);
    drawBtn(oddsMinus(j), "-", CREAM);
    drawBtn(oddsPlus(j),  "+", CREAM);
  }
  drawBtn(ODDS_BACK, "BACK", CREAM);
}

void oddsMenu() {
  drawOdds();
  while (true) {
    uint16_t x, y;
    if (!getTap(x, y)) { delay(10); continue; }
    for (int j = 0; j < NUM_JARS; j++) {
      if (hit(oddsMinus(j), x, y) && jarOdds[j] >= 5) { jarOdds[j] -= 5; saveOdds(j); drawOdds(); }
      if (hit(oddsPlus(j), x, y) && jarOdds[j] <= 95) { jarOdds[j] += 5; saveOdds(j); drawOdds(); }
    }
    if (hit(ODDS_BACK, x, y)) return;
  }
}

// ---- the main settings menu ----
const Btn MENU_PRIME = {10,  266, 86, 46};
const Btn MENU_CLEAN = {104, 266, 86, 46};
const Btn MENU_ODDS  = {198, 266, 86, 46};
const Btn MENU_MORE  = {292, 266, 86, 46};
const Btn MENU_EXIT  = {386, 266, 84, 46};

void drawMenu() {
  tft.fillScreen(BG);
  text("SETTINGS", 12, 22, F_HEAD, GOLD, ML_DATUM);
  text("pour time per jar", W - 12, 24, F_SMALL, MUTED, MR_DATUM);
  tft.drawFastHLine(12, 40, W - 24, GOLD_DIM);

  int rowH = (NUM_JARS > 4) ? 38 : 48;
  for (int j = 0; j < NUM_JARS; j++) {
    int y = 42 + j * rowH;
    text(jars[j].name, 12, y + rowH / 2, F_SMALL, jars[j].color, ML_DATUM);
    char ms[12]; snprintf(ms, sizeof(ms), "%lu.%02lu s", (unsigned long)(jars[j].pourMs / 1000),
                          (unsigned long)(jars[j].pourMs % 1000 / 10));     // 1800 ms shows as 1.80 s
    text(ms, 262, y + rowH / 2, F_BODY, CREAM, MR_DATUM);
    drawBtn({270, y + 3, 56, rowH - 8}, "-",    CREAM);
    drawBtn({332, y + 3, 56, rowH - 8}, "+",    CREAM);
    drawBtn({394, y + 3, 76, rowH - 8}, "TEST", GOLD);
  }
  drawBtn(MENU_PRIME, "PRIME", JADE);
  drawBtn(MENU_CLEAN, "CLEAN", SKY);
  drawBtn(MENU_ODDS,  "ODDS",  GOLD);
  drawBtn(MENU_MORE,  "MORE",  updateAvailable() ? JADE : PLUM);
  drawBtn(MENU_EXIT,  "EXIT",  CRIMSON);
}

void operatorMenu() {
  ledRaw(0);
  waitButtonRelease();
  if (!askPassword()) { drawIdle(); return; }
  drawMenu();
  int rowH = (NUM_JARS > 4) ? 38 : 48;

  while (true) {
    uint16_t x, y;
    if (!getTap(x, y)) { delay(10); continue; }

    for (int j = 0; j < NUM_JARS; j++) {
      int ry = 42 + j * rowH;
      if (hit({270, ry + 3, 56, rowH - 8}, x, y) && jars[j].pourMs > 200) {
        jars[j].pourMs -= 50; savePourTime(j); drawMenu();
      } else if (hit({332, ry + 3, 56, rowH - 8}, x, y) && jars[j].pourMs < 10000) {
        jars[j].pourMs += 50; savePourTime(j); drawMenu();
      } else if (hit({394, ry + 3, 76, rowH - 8}, x, y)) {
        tft.fillScreen(BG);
        centerText("TEST POUR", 80, 4, CREAM);
        pourJar(j);
        delay(800);
        drawMenu();
      }
    }

    if (hit(MENU_PRIME, x, y)) { primePumps(); drawMenu(); }
    if (hit(MENU_CLEAN, x, y)) { cleanCycle(); drawMenu(); }
    if (hit(MENU_ODDS, x, y))  { oddsMenu(); drawMenu(); }
    if (hit(MENU_MORE, x, y))  { moreMenu(); drawMenu(); }
    if (hit(MENU_EXIT, x, y))  break;
  }
  allPumpsOff();
  lastActivity = millis();
  drawIdle();
}

// ============================ SETUP / LOOP ===========================

void setup() {
  // Pumps OFF before anything else happens
  for (int j = 0; j < 6; j++) {
    pinMode(RELAY_PINS[j], OUTPUT);
    setPump(j, false);
  }
  pinMode(BUTTON_PIN, INPUT_PULLUP);
  ledSetup();

  Serial.begin(115200);
  Serial.printf("Pour Decisions firmware version %d\n", FW_VERSION);
  randomSeed(esp_random());
  prefs.begin("pour", false);

  tft.init();
  tft.setRotation(1);                    // landscape. Use 3 if the image is upside down.
  tft.fillScreen(BG);

  bool forceCal = digitalRead(BUTTON_PIN) == LOW;
  loadTouch(forceCal);
  if (forceCal) waitButtonRelease();
  loadSettings();
  loadPayments();

  Serial2.begin(9600, SERIAL_8N1, DF_RX_PIN, DF_TX_PIN);
  delay(500);
  soundOk = df.begin(Serial2, DF_USE_ACK, true);
  if (!soundOk) {
    // Say why, then try once more without waiting for replies: some DFPlayer copies
    // never send the acknowledgement but play fine anyway.
    uint8_t type = df.readType();
    int value = df.read();
    if (type == TimeOut)
      Serial.println("DFPlayer gave no answer: check the TX/RX wires (16/17 cross over) and its 5V/GND");
    else if (type == DFPlayerError && value == Busy)
      Serial.println("DFPlayer can't read the SD card: use a 32 GB or smaller card, FAT32, files in /mp3");
    else
      Serial.printf("DFPlayer start-up reply: type %u, value %d\n", type, value);
    delay(1500);
    soundOk = df.begin(Serial2, false, true);
    Serial.println("DFPlayer: trying without acknowledgements");
  }
  if (soundOk) {
    df.volume(VOLUME);
    delay(200);
    play(SND_BOOT);
  } else {
    Serial.println("DFPlayer not found - running silent");
  }

  wifiStart();
  lastActivity = millis();
  drawIdle();
}

void loop() {
  int b = pollButton();
  if (b == 1) { ledRaw(0); waitButtonRelease(); playRound(); allPumpsOff(); lastActivity = millis(); drawIdle(); }
  if (b == 2) { ledRaw(0); operatorMenu(); }
  if (b) lastActivity = millis();

  ledIdle();

  uint16_t x, y;
  if (getTap(x, y)) {
    lastActivity = millis();
    if (hit(MODE_BTN, x, y)) {
      mode = (mode == MODE_ROULETTE) ? MODE_MIXOLOGY : MODE_ROULETTE;
      play(SND_PRESS);
      drawIdle();
    } else if (hit(SET_BTN, x, y)) {
      operatorMenu();
    }
  }

  networkTick();
  if (payTick()) drawIdle();             // new credits: update the count on screen
  blinkPrompt();
  delay(5);
}
