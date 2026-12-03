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

#ifndef FW_VERSION
#define FW_VERSION 0                     // USB builds are version 0; cloud builds stamp the build number
#endif

// ============================ SETTINGS ===============================

#define NUM_JARS 4                       // 4, 5 or 6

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
const int  VOLUME     = 24;              // 0-30

const bool FREE_PLAY  = true;            // Stage 2 turns this off for paid play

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

Jar jars[6] = {
  {"TOP SHELF",    "The good stuff. Savor it.",          TFT_GOLD,    SND_TOP,    DEFAULT_POUR_MS},
  {"STANDARD",     "Respectable. Drink up.",             TFT_SKYBLUE, SND_STD,    DEFAULT_POUR_MS},
  {"THE BAIT",     "Next player hits the button twice!", TFT_GREEN,   SND_BAIT,   DEFAULT_POUR_MS},
  {"THE PUNISHER", "Take a strike. No mercy.",           TFT_RED,     SND_PUNISH, DEFAULT_POUR_MS},
  {"JAR FIVE",     "Mystery jar.",                       TFT_MAGENTA, SND_STD,    DEFAULT_POUR_MS},
  {"JAR SIX",      "Mystery jar.",                       TFT_ORANGE,  SND_STD,    DEFAULT_POUR_MS},
};

// ============================ GLOBALS ================================

TFT_eSPI tft;
DFRobotDFPlayerMini df;
Preferences prefs;

bool soundOk = false;
int  credits = 0;                        // used in Stage 2

enum Mode { MODE_ROULETTE, MODE_MIXOLOGY };
Mode mode = MODE_ROULETTE;

const int W = 480, H = 320;

struct Btn { int x, y, w, h; };
const Btn MODE_BTN = {20, 262, 220, 46};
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

void drawBtn(const Btn& b, const char* label, uint16_t fill, uint16_t text = TFT_BLACK) {
  tft.fillRoundRect(b.x, b.y, b.w, b.h, 10, fill);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(text, fill);
  tft.drawString(label, b.x + b.w / 2, b.y + b.h / 2, 4);
}

void centerText(const char* s, int y, int font, uint16_t color, uint8_t size = 1) {
  tft.setTextDatum(MC_DATUM);
  tft.setTextSize(size);
  tft.setTextColor(color, TFT_BLACK);
  tft.drawString(s, W / 2, y, font);
  tft.setTextSize(1);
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

void loadSettings() {
  for (int j = 0; j < NUM_JARS; j++) {
    char key[6]; snprintf(key, sizeof(key), "ms%d", j);
    jars[j].pourMs = prefs.getUInt(key, DEFAULT_POUR_MS);
  }
}

void savePourTime(int j) {
  char key[6]; snprintf(key, sizeof(key), "ms%d", j);
  prefs.putUInt(key, jars[j].pourMs);
}

void calibrateTouch() {
  uint16_t cal[5];
  tft.fillScreen(TFT_BLACK);
  centerText("TOUCH CALIBRATION", 120, 4, TFT_WHITE);
  centerText("Tap each corner arrow with the pen", 170, 2, TFT_LIGHTGREY);
  delay(1500);
  tft.fillScreen(TFT_BLACK);
  tft.calibrateTouch(cal, TFT_MAGENTA, TFT_BLACK, 15);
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

void drawIdle() {
  tft.fillScreen(TFT_BLACK);
  tft.drawRoundRect(4, 4, W - 8, H - 8, 14, TFT_GOLD);
  tft.drawRoundRect(8, 8, W - 16, H - 16, 12, TFT_GOLD);

  centerText("POUR",      62,  4, TFT_GOLD, 2);
  centerText("DECISIONS", 122, 4, TFT_WHITE, 2);
  centerText("Mystery Shot Machine", 170, 2, TFT_LIGHTGREY);

  drawBtn(MODE_BTN, mode == MODE_ROULETTE ? "ROULETTE" : "MIXOLOGY",
          mode == MODE_ROULETTE ? TFT_RED : TFT_CYAN);

  tft.fillRoundRect(SET_BTN.x, SET_BTN.y, SET_BTN.w, SET_BTN.h, 8, TFT_DARKGREY);
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(TFT_WHITE, TFT_DARKGREY);
  tft.drawString("SETUP", SET_BTN.x + SET_BTN.w / 2, SET_BTN.y + SET_BTN.h / 2, 2);

  tft.setTextDatum(MR_DATUM);
  tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  if (FREE_PLAY) {
    tft.drawString("FREE PLAY", W - 24, 285, 4);
  } else {
    char buf[20]; snprintf(buf, sizeof(buf), "CREDITS: %d", credits);
    tft.drawString(buf, W - 24, 285, 4);
  }
}

void blinkPrompt() {
  static uint32_t last = 0;
  static bool on = true;
  if (millis() - last < 600) return;
  last = millis();
  on = !on;
  const char* prompt = "SLAM THE BUTTON";
  if (on) {
    centerText(prompt, 218, 4, TFT_ORANGE);
  } else {
    // Blank the whole word area. Spaces are narrower than letters in this font,
    // so drawing a string of spaces only erased the middle of the text.
    tft.setTextSize(1);
    int w = tft.textWidth(prompt, 4) + 8;
    int h = tft.fontHeight(4) + 4;
    tft.fillRect(W / 2 - w / 2, 218 - h / 2, w, h, TFT_BLACK);
  }
}

void drawReel(int j, bool final) {
  tft.fillRoundRect(30, 105, W - 60, 90, 12, TFT_DARKGREY);
  tft.drawRoundRect(30, 105, W - 60, 90, 12, final ? jars[j].color : TFT_WHITE);
  tft.setTextDatum(MC_DATUM);
  tft.setTextSize(2);
  tft.setTextColor(final ? jars[j].color : TFT_WHITE, TFT_DARKGREY);
  tft.drawString(jars[j].name, W / 2, 152, 4);
  tft.setTextSize(1);
}

void spinTo(int winner, const char* header) {
  tft.fillScreen(TFT_BLACK);
  centerText(header, 50, 4, TFT_GOLD);
  play(SND_SPIN);

  int steps = 20 + random(6);
  int idx = random(NUM_JARS);
  for (int s = 0; s < steps; s++) {
    bool last = (s == steps - 1);
    idx = last ? winner : (idx + 1) % NUM_JARS;
    drawReel(idx, last);
    delay(30 + (s * s) / 3);             // starts fast, slows to a stop
  }
}

void pourJar(int j) {
  const int bx = 40, by = 240, bw = W - 80, bh = 26;
  centerText("POURING...", 222, 2, TFT_LIGHTGREY);
  tft.drawRect(bx - 2, by - 2, bw + 4, bh + 4, TFT_WHITE);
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
  tft.fillScreen(TFT_BLACK);
  for (int i = 0; i < 4; i++) tft.drawRoundRect(4 + i * 4, 4 + i * 4, W - 8 - i * 8, H - 8 - i * 8, 14, jars[j].color);
  centerText("YOU GOT", 70, 4, TFT_LIGHTGREY);
  centerText(jars[j].name, 140, 4, jars[j].color, 2);
  centerText(jars[j].line, 210, 4, TFT_WHITE);
  centerText("Drink it.", 262, 2, TFT_LIGHTGREY);

  uint32_t start = millis();
  while (millis() - start < holdMs) {     // a button slam skips ahead
    if (digitalRead(BUTTON_PIN) == LOW && millis() - start > 800) break;
    delay(10);
  }
  waitButtonRelease();
}

void denied() {
  play(SND_DENIED);
  tft.fillScreen(TFT_BLACK);
  centerText("NO CREDITS", 130, 4, TFT_RED, 2);
  centerText("Scan the code to play", 200, 4, TFT_WHITE);
  delay(2500);
}

// ============================ GAME ===================================

void playRound() {
  int pours = (mode == MODE_MIXOLOGY) ? 3 : 1;

  if (!FREE_PLAY) {
    if (credits < pours) { denied(); return; }
    credits -= pours;
  }

  play(SND_PRESS);
  delay(250);

  if (mode == MODE_ROULETTE) {
    int w = random(NUM_JARS);
    spinTo(w, "FATE IS DECIDING...");
    pourJar(w);
    showResult(w, 5000);
    return;
  }

  // Blind Mixology: three random pours into one glass
  play(SND_MIX);
  tft.fillScreen(TFT_BLACK);
  centerText("BLIND", 110, 4, TFT_CYAN, 2);
  centerText("MIXOLOGY", 170, 4, TFT_WHITE, 2);
  centerText("Three pours. One glass. No refunds.", 240, 2, TFT_LIGHTGREY);
  delay(2500);

  int picks[3];
  for (int p = 0; p < 3; p++) {
    picks[p] = random(NUM_JARS);
    char hdr[20]; snprintf(hdr, sizeof(hdr), "POUR %d OF 3", p + 1);
    spinTo(picks[p], hdr);
    pourJar(picks[p]);
    delay(700);
  }

  play(SND_PUNISH);                      // the cocktail is always a threat
  tft.fillScreen(TFT_BLACK);
  centerText("YOUR COCKTAIL", 50, 4, TFT_CYAN);
  for (int p = 0; p < 3; p++) {
    char line[32]; snprintf(line, sizeof(line), "%d.  %s", p + 1, jars[picks[p]].name);
    centerText(line, 115 + p * 50, 4, jars[picks[p]].color);
  }
  centerText("Finish it before the round ends.", 285, 2, TFT_LIGHTGREY);

  uint32_t start = millis();
  while (millis() - start < 7000) {
    if (digitalRead(BUTTON_PIN) == LOW && millis() - start > 800) break;
    delay(10);
  }
  waitButtonRelease();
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
  tft.fillScreen(TFT_BLACK);
  centerText("UPDATING", 70, 4, TFT_GOLD, 2);
  centerText(line, 150, 4, color);
  centerText("Don't unplug the machine.", 290, 2, TFT_LIGHTGREY);
}

// Downloads, verifies the signature, installs and restarts.
// Returns only if something went wrong (the old version keeps running).
void installUpdate() {
  allPumpsOff();
  ledRaw(0);
  updateScreen("Checking signature...", TFT_WHITE);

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
  if (sigLen < 8) { updateScreen("Couldn't download update.", TFT_RED); delay(3000); return; }

  // 2. stream the firmware into the spare flash slot, hashing it as it goes
  WiFiClientSecure client; client.setInsecure();
  HTTPClient http;
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);
  http.setTimeout(15000);
  if (!http.begin(client, String(UPDATE_URL) + "firmware.bin") || http.GET() != 200) {
    http.end(); updateScreen("Couldn't download update.", TFT_RED); delay(3000); return;
  }
  int total = http.getSize();
  if (total <= 0 || !Update.begin(total)) {
    http.end(); updateScreen("Not enough space for update.", TFT_RED); delay(3000); return;
  }

  mbedtls_sha256_context sha;
  mbedtls_sha256_init(&sha);
  mbedtls_sha256_starts(&sha, 0);

  WiFiClient* stream = http.getStreamPtr();
  uint8_t buf[1024];
  int done = 0;
  uint32_t lastData = millis();
  const int bx = 40, by = 200, bw = W - 80, bh = 22;
  tft.drawRect(bx - 2, by - 2, bw + 4, bh + 4, TFT_WHITE);
  centerText("Downloading...", 150, 4, TFT_WHITE);

  while (done < total && millis() - lastData < 15000) {
    size_t avail = stream->available();
    if (!avail) { delay(5); continue; }
    int n = stream->readBytes(buf, min(avail, sizeof(buf)));
    if (n <= 0) continue;
    mbedtls_sha256_update(&sha, buf, n);
    if (Update.write(buf, n) != (size_t)n) break;
    done += n;
    lastData = millis();
    tft.fillRect(bx, by, (int)((int64_t)done * bw / total), bh, TFT_GREEN);
  }
  http.end();

  uint8_t hash[32];
  mbedtls_sha256_finish(&sha, hash);
  mbedtls_sha256_free(&sha);

  if (done != total) { Update.abort(); updateScreen("Download interrupted.", TFT_RED); delay(3000); return; }

  // 3. only keep it if the signature matches our public key
  mbedtls_pk_context pk;
  mbedtls_pk_init(&pk);
  bool ok = mbedtls_pk_parse_public_key(&pk, (const unsigned char*)UPDATE_PUBKEY, sizeof(UPDATE_PUBKEY)) == 0 &&
            mbedtls_pk_verify(&pk, MBEDTLS_MD_SHA256, hash, sizeof(hash), sig, sigLen) == 0;
  mbedtls_pk_free(&pk);

  if (!ok) { Update.abort(); updateScreen("Update rejected: bad signature.", TFT_RED); delay(4000); return; }
  if (!Update.end(true)) { updateScreen("Install failed.", TFT_RED); delay(3000); return; }

  updateScreen("Installed! Restarting...", TFT_GREEN);
  delay(1500);
  ESP.restart();
}

// Called from loop() on the home screen.
void networkTick() {
  markAppGoodAfterUptime();
  if (!wifiUp()) return;
  bool due = (latestVersion < 0 && millis() > 60000) || millis() - lastCheck > UPDATE_CHECK_EVERY_MS;
  if (due) checkForUpdate();
  if (updateAvailable() && millis() - lastActivity > UPDATE_IDLE_MS) installUpdate();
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
  tft.fillRect(0, 18, W, 40, TFT_BLACK);
  if (n == 0) { centerText(prompt, 36, 4, TFT_GOLD); return; }
  int total = n * 28;
  for (int i = 0; i < n; i++) tft.fillCircle(W / 2 - total / 2 + 14 + i * 28, 36, 9, color);
}

// Lets the user type up to 8 digits. Returns false on CLR-from-empty or 20 s idle.
bool keypadEntry(const char* prompt, char* out) {
  tft.fillScreen(TFT_BLACK);
  for (int i = 0; i < 12; i++) {
    uint16_t c = (i == 9) ? TFT_DARKGREY : (i == 11) ? TFT_GREEN : TFT_NAVY;
    drawBtn(keyRect(i), KP_KEYS[i], c, i == 11 ? TFT_BLACK : TFT_WHITE);
  }
  int n = 0; out[0] = 0;
  drawPinDots(prompt, 0, TFT_WHITE);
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
      drawPinDots(prompt, n, TFT_WHITE);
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
    drawPinDots("", strlen(entry), TFT_RED);
    delay(700);
  }
  return false;
}

void changePassword() {
  char a[9], b[9];
  if (!keypadEntry("NEW PASSWORD", a)) return;
  if (strlen(a) < 4) { showMessage("TOO SHORT", "Use at least 4 digits.", TFT_RED); return; }
  if (!keypadEntry("TYPE IT AGAIN", b)) return;
  if (strcmp(a, b) != 0) { showMessage("DIDN'T MATCH", "Password not changed.", TFT_RED); return; }
  prefs.putString("pin", a);
  showMessage("SAVED", "New password is set.", TFT_GREEN);
}

// ---- running pumps from the settings screens ----
const Btn STOP_BTN = {170, 262, 140, 46};

bool runPumpTimed(int j, uint32_t ms, const char* label) {
  tft.fillRect(0, 130, W, 120, TFT_BLACK);
  char buf[40]; snprintf(buf, sizeof(buf), "%s  %d / %d", label, j + 1, NUM_JARS);
  centerText(buf, 150, 4, TFT_YELLOW);
  centerText(jars[j].name, 190, 4, jars[j].color);
  const int bx = 40, by = 222, bw = W - 80, bh = 20;
  tft.drawRect(bx - 2, by - 2, bw + 4, bh + 4, TFT_WHITE);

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
  drawBtn(STOP_BTN, "STOP", TFT_RED, TFT_WHITE);
  for (int j = 0; j < NUM_JARS; j++) {
    if (!runPumpTimed(j, ms, label)) return false;
    delay(300);
  }
  return true;
}

bool confirmStep(const char* title, const char* l1, const char* l2, const char* l3) {
  tft.fillScreen(TFT_BLACK);
  centerText(title, 34, 4, TFT_GOLD);
  centerText(l1, 100, 4, TFT_WHITE);
  centerText(l2, 140, 4, TFT_WHITE);
  centerText(l3, 190, 2, TFT_LIGHTGREY);
  const Btn cancel = {30, 252, 190, 54}, next = {260, 252, 190, 54};
  drawBtn(cancel, "CANCEL", TFT_DARKGREY, TFT_WHITE);
  drawBtn(next, "NEXT", TFT_GREEN);
  while (true) {
    uint16_t x, y;
    if (!getTap(x, y)) { delay(10); continue; }
    if (hit(next, x, y))   { play(SND_PRESS); return true; }
    if (hit(cancel, x, y)) return false;
  }
}

void showMessage(const char* title, const char* line, uint16_t color) {
  tft.fillScreen(TFT_BLACK);
  centerText(title, 120, 4, color, 2);
  centerText(line, 200, 4, TFT_WHITE);
  delay(2500);
}

void showDone(const char* title, const char* line) {
  play(SND_STD);
  showMessage(title, line, TFT_GREEN);
}

void showStopped() {
  allPumpsOff();
  showMessage("STOPPED", "Pumps are off.", TFT_RED);
}

void primePumps() {
  if (!confirmStep("PRIME", "Fill the jars with your drinks.", "Glass under the nozzle.",
                   "Each pump runs for a few seconds to fill its line.")) return;
  tft.fillScreen(TFT_BLACK);
  centerText("PRIMING", 50, 4, TFT_WHITE, 2);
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
    tft.fillScreen(TFT_BLACK);
    centerText(steps[s].title, 50, 4, TFT_WHITE);
    if (!runAllPumps(steps[s].ms, steps[s].label)) { showStopped(); return; }
  }
  showDone("ALL CLEAN", "Washed, rinsed and empty.");
}

// ---- WiFi setup through the machine's own hotspot ----
void wifiSetup() {
  WiFiManager wm;
  wm.setConfigPortalBlocking(false);
  wm.setConfigPortalTimeout(300);
  wm.startConfigPortal(SETUP_AP_NAME, SETUP_AP_PASS);

  tft.fillScreen(TFT_BLACK);
  centerText("WIFI SETUP", 30, 4, TFT_GOLD);
  centerText("On your phone, join this WiFi:", 80, 2, TFT_LIGHTGREY);
  centerText(SETUP_AP_NAME, 108, 4, TFT_WHITE);
  centerText("Password:", 142, 2, TFT_LIGHTGREY);
  centerText(SETUP_AP_PASS, 168, 4, TFT_WHITE);
  centerText("Then pick your WiFi on the page that opens.", 206, 2, TFT_LIGHTGREY);
  const Btn cancel = {170, 252, 140, 50};
  drawBtn(cancel, "CANCEL", TFT_DARKGREY, TFT_WHITE);

  uint32_t start = millis();
  while (millis() - start < 300000) {
    wm.process();
    if (wifiUp()) {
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
  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(TFT_GOLD, TFT_BLACK);
  tft.drawString("MORE SETTINGS", 12, 8, 4);

  char line[64];
  tft.setTextColor(TFT_WHITE, TFT_BLACK);
  if (wifiUp()) snprintf(line, sizeof(line), "WiFi: %s", WiFi.SSID().c_str());
  else          snprintf(line, sizeof(line), "WiFi: not connected");
  tft.drawString(line, 12, 50, 4);

  if (latestVersion < 0) snprintf(line, sizeof(line), "Version %d  (latest: not checked)", FW_VERSION);
  else if (updateAvailable()) snprintf(line, sizeof(line), "Version %d  (version %d available)", FW_VERSION, latestVersion);
  else snprintf(line, sizeof(line), "Version %d  (up to date)", FW_VERSION);
  tft.drawString(line, 12, 90, 4);

  drawBtn({10,  150, 225, 50}, "WIFI SETUP", TFT_CYAN);
  drawBtn({245, 150, 225, 50}, updateAvailable() ? "INSTALL UPDATE" : "CHECK UPDATE", TFT_GREEN);
  drawBtn({10,  210, 225, 50}, "PASSWORD", TFT_GOLD);
  drawBtn({245, 210, 225, 50}, "TOUCH", TFT_MAGENTA);
  drawBtn({10,  268, 460, 46}, "BACK", TFT_DARKGREY, TFT_WHITE);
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
        tft.fillRect(0, 120, W, 26, TFT_BLACK);
        centerText(wifiUp() ? "Checking..." : "No WiFi - set it up first", 132, 2, TFT_LIGHTGREY);
        checkForUpdate();
      }
      drawMore();
    }
    else if (hit({10, 210, 225, 50}, x, y))  { changePassword(); drawMore(); }
    else if (hit({245, 210, 225, 50}, x, y)) { calibrateTouch(); drawMore(); }
    else if (hit({10, 268, 460, 46}, x, y))  return;
  }
}

// ---- the main settings menu ----
void drawMenu() {
  tft.fillScreen(TFT_BLACK);
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(TFT_GOLD, TFT_BLACK);
  tft.drawString("SETTINGS", 12, 8, 4);
  tft.setTextColor(TFT_LIGHTGREY, TFT_BLACK);
  tft.drawString("pour time per jar", 180, 14, 2);

  int rowH = (NUM_JARS > 4) ? 38 : 48;
  for (int j = 0; j < NUM_JARS; j++) {
    int y = 42 + j * rowH;
    tft.setTextDatum(ML_DATUM);
    tft.setTextColor(jars[j].color, TFT_BLACK);
    tft.drawString(jars[j].name, 12, y + rowH / 2 - 2, 2);
    char ms[12]; snprintf(ms, sizeof(ms), "%lu ms   ", (unsigned long)jars[j].pourMs);
    tft.setTextColor(TFT_WHITE, TFT_BLACK);
    tft.drawString(ms, 150, y + rowH / 2 - 2, 4);
    drawBtn({270, y + 3, 56, rowH - 8}, "-",    TFT_DARKGREY, TFT_WHITE);
    drawBtn({332, y + 3, 56, rowH - 8}, "+",    TFT_DARKGREY, TFT_WHITE);
    drawBtn({394, y + 3, 76, rowH - 8}, "TEST", TFT_GOLD);
  }
  drawBtn({10,  266, 110, 46}, "PRIME", TFT_GREEN);
  drawBtn({128, 266, 110, 46}, "CLEAN", TFT_CYAN);
  drawBtn({246, 266, 110, 46}, "MORE",  updateAvailable() ? TFT_GREEN : TFT_MAGENTA);
  drawBtn({364, 266, 106, 46}, "EXIT",  TFT_RED);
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
        tft.fillScreen(TFT_BLACK);
        centerText("TEST POUR", 80, 4, TFT_WHITE);
        pourJar(j);
        delay(800);
        drawMenu();
      }
    }

    if (hit({10, 266, 110, 46}, x, y))  { primePumps(); drawMenu(); }
    if (hit({128, 266, 110, 46}, x, y)) { cleanCycle(); drawMenu(); }
    if (hit({246, 266, 110, 46}, x, y)) { moreMenu(); drawMenu(); }
    if (hit({364, 266, 106, 46}, x, y)) break;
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
  tft.fillScreen(TFT_BLACK);

  bool forceCal = digitalRead(BUTTON_PIN) == LOW;
  loadTouch(forceCal);
  if (forceCal) waitButtonRelease();
  loadSettings();

  Serial2.begin(9600, SERIAL_8N1, DF_RX_PIN, DF_TX_PIN);
  delay(500);
  soundOk = df.begin(Serial2, DF_USE_ACK, true);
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
  blinkPrompt();
  delay(5);
}
