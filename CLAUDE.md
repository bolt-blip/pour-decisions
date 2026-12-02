# Pour Decisions (ESP32 mystery shot machine)

Read HANDOFF.md first: current status, parts, pin map, wiring rules, update system and next steps.

- Sketch: PourDecisions/PourDecisions.ino. Pins and TFT config must stay in sync with PourDecisions/User_Setup.h.
- Build target: ESP32 core 2.0.17, FQBN esp32:esp32:esp32:PartitionScheme=min_spiffs.
- Every push to main is compiled, signed and released by .github/workflows/build.yml, and the
  machine installs it over WiFi. Check the Actions run after pushing; a broken build never ships.
- Never change UPDATE_PUBKEY, the signature check, or the rollback code without a USB reflash plan.
- No secrets in this repo (it's public).
