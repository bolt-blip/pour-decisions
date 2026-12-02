// =====================================================================
//  TFT_eSPI setup for Pour Decisions
//  ESP32-DevKitC (38-pin) + 3.5" ILI9488 SPI touch screen
//
//  Copy this file over:  Documents/Arduino/libraries/TFT_eSPI/User_Setup.h
//  (replace the one that's there)
// =====================================================================

#define ILI9488_DRIVER

// --- Screen + touch share one SPI bus ---
#define TFT_MISO 19   // goes to the TOUCH T_DO pin only. Leave the screen's SDO(MISO) unconnected.
#define TFT_MOSI 23   // screen SDI(MOSI) + touch T_DIN
#define TFT_SCLK 18   // screen SCK + touch T_CLK
#define TFT_CS   15   // screen CS
#define TFT_DC    2   // screen DC/RS
#define TFT_RST   4   // screen RESET
#define TOUCH_CS 21   // touch T_CS

// --- Fonts ---
#define LOAD_GLCD
#define LOAD_FONT2
#define LOAD_FONT4
#define LOAD_FONT6
#define LOAD_FONT7
#define LOAD_FONT8
#define LOAD_GFXFF
#define SMOOTH_FONT

// --- Speeds ---
#define SPI_FREQUENCY        27000000
#define SPI_READ_FREQUENCY   16000000
#define SPI_TOUCH_FREQUENCY   2500000
