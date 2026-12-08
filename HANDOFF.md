# Pour Decisions: Project Handoff

As of 2026-12-02. Owner: Chris Bolt.

Pour Decisions is a retro arcade "mystery shot" machine. Slam a big arcade button, a slot reel
spins on a touch screen, and one of 4 hidden jars pours a 1.5 oz shot through a single nozzle.
Tiers: Top Shelf, Standard, The Bait (water/mixer), The Punisher (pickle juice, Malort...).
Game modes: Roulette (one pour) and Blind Mixology (three random pours into one glass).

Live docs:
- Build guide with wiring pictures: https://claude.ai/artifact/QzMQmpTwGvS56BujYL6UQx
- This handoff as a doc: https://claude.ai/artifact/BZpHMcEDZnXzM1YkZgr8LE
- Code + releases: https://github.com/bolt-blip/pour-decisions (public)

## Status

| Area | Status |
| --- | --- |
| Parts | All bought |
| Wiring | Done except the 4 pumps |
| Firmware | Written; compiles in GitHub Actions (1.07 MB of 1.97 MB app slot) |
| Remote updates | Built; waiting on the FIRMWARE_SIGNING_KEY secret in the GitHub repo |
| Sounds | 10 synthesized effects on the SD card (128 GB, FAT32, named POURSOUNDS) |
| Payments (Stage 2) | Not started |

Next steps, in order:
1. Add the `FIRMWARE_SIGNING_KEY` secret (repo Settings > Secrets and variables > Actions), then re-run the latest build (Actions tab > latest run > Re-run jobs).
2. Flash once by USB from Chrome (First install, below).
3. Settings > More > WiFi Setup. Change the settings password from 2580.
4. Wire the pumps with their diodes; calibrate each jar to 1.5 oz in Settings.
5. Cut an electronics plate on the Makera Z1 (needs each board's mounting-hole spacing).
6. Stage 2: Square payments.

## Parts

| Part | Notes |
| --- | --- |
| 4x Jauarta G1016 12V peristaltic pumps | 1500 mL/min, 1.5 A each, tube 7.9 mm ID / 11.1 mm OD. Not submersible: mount outside jars |
| ESP32-DevKitC, WROOM-32U (external antenna) | Aideepen 2-pack with 38-pin expansion boards |
| 38-pin expansion board | DC jack 6.5-16V. VCC jumper set to 5V. Each GPIO has yellow signal / red power / black ground pins |
| 8-channel relay module (Songle SRD-05VDC) | K1-K4 = pumps 1-4, K5-K8 spare. Middle screw = COM, NO = normally open |
| 12V 5A supply, 5.5x2.1 | One pump runs at a time |
| 1-to-2 DC splitter | Plug A = expansion board DC jack. Plug B = pump power |
| 5.5x2.1 female pigtails, 14 AWG | Plug B pigtail: red 12V+ to Wago A, black to Wago B |
| 4x 1N4007 diodes | Across each pump, stripe on the + wire |
| 100 mm arcade button, 12V LED | 4 tabs: 2 switch, 2 LED |
| AOD4184 isolated MOSFET module | Input: PWM, GND. Output: +, -, LOAD |
| Hosyond 3.5" ILI9488 SPI touch screen | 480x320, 3.3V logic, 14-pin single row |
| DFPlayer Mini + DWEII 3W speaker | Speaker plug cut off, joined to jumpers with Wagos |
| Food-grade silicone tube 5/16" ID x 7/16" OD, ~5 m | |
| 1.25" stainless tube nozzle sleeve | Tubes bundled side by side, no shared chamber |
| Dupont F-F jumpers, 22 AWG wire, Wago 221 kit | |
| 16 oz wide-mouth mason jars, 7/16" ID grommets, drip tray, housing | Each lid: tube hole + small vent hole |

## Pin map (ESP32 GPIO)

| Part | Pin | GPIO |
| --- | --- | --- |
| Relays IN1-IN4 | jars 1-4 | 25, 26, 27, 32 |
| Relays IN5, IN6 | jars 5, 6 (future) | 33, 13 |
| Arcade button switch | other tab to GND | 22 |
| Button light | MOSFET PWM | 14 |
| Screen | CS / DC / RESET | 15 / 2 / 4 |
| Screen + touch (shared, Wago splice) | MOSI (SDI + T_DIN) / SCK (SCK + T_CLK) | 23 / 18 |
| Touch | T_CS / T_DO | 21 / 19 |
| DFPlayer | TX / RX | 16 / 17 |

Wiring rules:
- 12V only goes into the round DC jack, relay COM screws, pumps and the MOSFET module. Never a header pin (red header pins are 5V).
- Relay COM <- 12V+ (Wago A). Relay NO -> pump +. Pump - -> Wago B. Never use NC.
- Pump grounds go to Wago B, not the board. Small grounds (relay, screen, DFPlayer, MOSFET) can use board black pins.
- Screen SDO (MISO) and T_IRQ stay unconnected.
- DFPlayer, metal SD socket facing you, card opening at the bottom: LEFT row top to bottom = VCC, RX, TX, DAC_R, DAC_L, SPK1, GND, SPK2. Right row (BUSY, USB-, USB+, ADKEY2, ADKEY1, IO2, GND, IO1) stays empty. From the chip side everything is mirrored.
- MOSFET module: PWM -> GPIO 14, GND -> board GND. + -> 12V (2nd wire under relay COM 3), - -> ground, LOAD -> LED - tab. LED + tab -> 12V (2nd wire under COM 4). Two grounds because the module is optically isolated.
- Mount boards on nylon M3 standoffs over a non-metal plate, above and walled off from the jars; drip loops on tubes and wires.

## Software

Repo layout: `PourDecisions/PourDecisions.ino`, `PourDecisions/User_Setup.h` (TFT_eSPI pin config),
`PourDecisions/signing_pub.pem`, `.github/workflows/build.yml`.

Build: ESP32 core 2.0.17, FQBN `esp32:esp32:esp32:PartitionScheme=min_spiffs`. Libraries: TFT_eSPI 2.5.43
(with the repo's User_Setup.h copied in), DFRobotDFPlayerMini 1.0.6, WiFiManager 2.0.17.
FW_VERSION is stamped from the Actions run number.

Features:
- Roulette and Blind Mixology modes; slot-reel animation; result screen + sound per tier.
- Button light pulses (PWM breathing) when a drink is available, off during a round.
- FREE_PLAY = true for now (Stage 2 adds credits).
- Settings: tap SETUP (top right) or hold the button 3 s, then password (default 2580; changed on the machine,
  stored in NVS). Main page: pour time per jar (-/+ 50 ms, TEST), PRIME (3 s per pump), CLEAN
  (3 guided steps: cleaner 15 s, water 10 s, air 8 s per pump; STOP button), MORE.
- More page: WiFi Setup (hotspot PourDecisions-Setup / pourdecisions, 5 min), Check/Install Update,
  Password, Touch calibration.
- Hold the button while powering on to force touch calibration.

Sounds (SD card folder `mp3`, made by sounds/make_sounds.py):
0001 boot jingle, 0002 coin, 0003 slot spin, 0004 pouring, 0005 jackpot (Top Shelf), 0006 ding (Standard),
0007 laugh (The Bait), 0008 game over (The Punisher), 0009 drumroll (Blind Mixology), 0010 error buzz.
Eject the card before removing it so macOS doesn't add hidden `._` files (they confuse the DFPlayer).

## Remote updates

1. Push code to `main` (from any Claude chat with access to the repo).
2. GitHub Actions compiles, signs (ECDSA P-256, SHA-256) with the FIRMWARE_SIGNING_KEY secret, and publishes
   release `v<run number>` with firmware.bin, firmware.sig, version.txt and full-install.bin.
3. The machine checks `releases/latest/download/version.txt` every 30 min on WiFi.
4. If newer, it installs after 5 idle minutes (or right away from Settings > More), only if the signature
   verifies against the public key in the code. Otherwise the current version keeps running.
5. A new version that crashes within its first 2 minutes rolls back on restart.

Secrets:
- Private signing key: GitHub Actions secret FIRMWARE_SIGNING_KEY + Chris's own safe copy. Never in code or chats.
  If lost: generate a new key pair, put the new public key in the code, add the new secret, reflash once by USB.
- WiFi and the settings password are stored on the machine only.

## First install (USB, once)

1. Download full-install.bin from the latest release.
2. Unplug 12V. Connect the ESP32's own USB-C port to the Mac with a data cable.
3. Chrome: https://espressif.github.io/esptool-js/ > Connect > pick the serial port.
4. Flash address 0x0, file full-install.bin, Program. Hold BOOT if it won't connect.
5. Press EN (reset). Calibrate touch. Settings > More > WiFi Setup. Change the password.
6. Plug in 12V and TEST each jar with water.

## Decisions and why

- Peristaltic over submersible pumps: food-safe, repeatable, no drips/siphon.
- Separate tube paths in the nozzle (no manifold): no cross-contamination between jars.
- ESP32 over Arduino Uno: WiFi for payments and updates.
- One pump at a time: ~1.5 A peak on a 5 A supply.
- Public repo + signed firmware: machine isn't on Chris's WiFi; no secrets in the repo.

## Open items

- Stage 2 payments: Square payment link QR shown on screen; Square webhook -> Cloudflare Worker -> machine
  polls for credits. Sell bundles (e.g. $10 for 6) to keep card fees down. Check state alcohol laws first
  (selling by the shot needs a license; some states restrict self-serve machines).
- Electronics plate cut file for the Makera Z1 (needs board mounting-hole spacings).
- DFPlayer officially supports up to 32 GB cards; if the 128 GB card stays silent, use a 16 GB card.
