// Display test: XIAO nRF52840 + 1.8" ST7735 (128x160), hardware SPI
// Wiring: SCK->D8, MOSI->D10, CS->D2, DC->D3, RST->D4, LED->3V3 (or D5 via NPN)
#include <Arduino.h>
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>

#define TFT_CS   D2
#define TFT_DC   D3
#define TFT_RST  D4
#define TFT_LED  D5   // only used if backlight goes through an NPN on D5

// If colors/offsets look wrong, try INITR_GREENTAB or INITR_REDTAB
#define TAB_VARIANT INITR_BLACKTAB

Adafruit_ST7735 tft(TFT_CS, TFT_DC, TFT_RST);  // hardware SPI (D8/D10)

void showTitle(const char *msg) {
  tft.fillScreen(ST77XX_BLACK);
  tft.setCursor(4, 4);
  tft.setTextColor(ST77XX_WHITE);
  tft.setTextSize(1);
  tft.println(msg);
}

void testColors() {
  const uint16_t c[] = {ST77XX_RED, ST77XX_GREEN, ST77XX_BLUE,
                        ST77XX_YELLOW, ST77XX_CYAN, ST77XX_MAGENTA, ST77XX_WHITE};
  for (uint16_t col : c) { tft.fillScreen(col); delay(300); }
}

void testFrame() {
  // 1px border: if any edge is missing/garbled, the tab variant is wrong
  tft.fillScreen(ST77XX_BLACK);
  tft.drawRect(0, 0, tft.width(), tft.height(), ST77XX_WHITE);
  tft.drawLine(0, 0, tft.width() - 1, tft.height() - 1, ST77XX_RED);
  tft.drawLine(tft.width() - 1, 0, 0, tft.height() - 1, ST77XX_GREEN);
  tft.setCursor(20, tft.height() / 2 - 4);
  tft.setTextColor(ST77XX_YELLOW);
  tft.print("Border check");
  delay(2000);
}

void testText() {
  showTitle("ST7735 OK!");
  tft.setTextSize(2);
  tft.setTextColor(ST77XX_RED);   tft.println("RED");
  tft.setTextColor(ST77XX_GREEN); tft.println("GREEN");
  tft.setTextColor(ST77XX_BLUE);  tft.println("BLUE");
  tft.setTextSize(1);
  tft.setTextColor(ST77XX_WHITE);
  tft.printf("\n%dx%d px\nXIAO nRF52840\n", tft.width(), tft.height());
  delay(2500);
}

void testShapes() {
  tft.fillScreen(ST77XX_BLACK);
  for (int r = 4; r < 60; r += 8)
    tft.drawCircle(tft.width() / 2, tft.height() / 2, r, ST77XX_CYAN);
  tft.fillRoundRect(10, 10, 40, 25, 6, ST77XX_MAGENTA);
  tft.fillTriangle(90, 140, 120, 140, 105, 110, ST77XX_ORANGE);
  delay(2000);
}

void setup() {
  Serial.begin(115200);
  pinMode(TFT_LED, OUTPUT);
  digitalWrite(TFT_LED, HIGH);      // harmless if LED is tied to 3V3

  tft.initR(TAB_VARIANT);
  tft.setSPISpeed(16000000);
  tft.setRotation(0);               // portrait 128x160
  Serial.println("ST7735 init done");
}

void loop() {
  testColors();
  testFrame();
  testText();
  testShapes();
  static uint32_t n = 0;
  showTitle("Loop");
  tft.setTextSize(2);
  tft.setCursor(4, 30);
  tft.printf("#%lu", (unsigned long)++n);
  tft.setCursor(4, 60);
  tft.printf("%lus", millis() / 1000);
  Serial.printf("loop %lu\n", (unsigned long)n);
  delay(1500);
}
