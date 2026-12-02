# Pour Decisions

Firmware for the Pour Decisions mystery shot machine (ESP32).

Every push to `main` compiles the sketch, signs it, and publishes a release. The machine
checks the latest release over WiFi and installs it once it has been idle for 5 minutes,
or right away from **Settings > More > Install update**. It only accepts firmware signed
with the project's private key, which lives in this repo's Actions secrets and nowhere else.

No passwords are stored here: WiFi is set up through the machine's own hotspot, and the
settings password is changed on the machine.
