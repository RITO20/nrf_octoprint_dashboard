// OctoDash: XIAO nRF52840 + ST7735 (128x160) showing OctoPrint status sent by
// the Raspberry Pi over USB serial (tools/octoprint_bridge.py). No WiFi needed.
// UI follows "OctoPrint TFT Dashboard 160x128" (Boot, Idle, Printing, Paused,
// Done, No host). Frames are drawn into an off-screen canvas, then pushed in
// one go, so updates don't flicker.
//
// Protocol (one '\n'-terminated line per message, Pi -> XIAO):
//   PING                     -> "PONG"
//   S|key=value|key=value... -> "OK"
// Keys (all optional):
//   scr   idle | loaded | print | pause | done | cancel
//   state OctoPrint state text ("Operational", "Offline", ...)
//   prog  percent (float)          file  job file name
//   el    elapsed s   left  remaining s   tt  estimated total s
//   pz    paused s    tot   run time s (done/cancel)   at  ended HH:MM
//   mat   material ("PLA")         fil   filament ("3.2 m")
//   tm    clock HH:MM              dt    date ("Sun 22 Nov")
//   eta   expected finish HH:MM (printing)
//   lj    last job name   lt  last job run time s   lk  done | cancel
//   ta tb  wanted thumbnail ids for slots a (80px, current job) and b (56px,
//          last job); empty = none. Reply is "OK need=<slots>" when the XIAO
//          doesn't hold that id yet, otherwise "OK".
//   T|<slot>|<id>|<w>|<h>  followed by w*h*2 raw bytes (RGB565 little-endian)
//                          -> "TOK" (or "TERR" if the size is wrong)
#include <Arduino.h>
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Adafruit_ST7735.h>
#include "fonts.h"  // Mono12 / Mono22 / Mono30, from tools/make_fonts.py

#define TFT_CS   D2
#define TFT_DC   D3
#define TFT_RST  D4
#define TFT_LED  D5
#define TAB_VARIANT INITR_BLACKTAB

static const char    *FW_VERSION      = "v1.0";
static const uint32_t LINK_TIMEOUT_MS = 10000;  // Pi sends every ~2 s

// ---- palette (from the design) ----
constexpr uint16_t C(uint32_t rgb) {
  return ((rgb >> 8) & 0xF800) | ((rgb >> 5) & 0x07E0) | ((rgb >> 3) & 0x001F);
}
static const uint16_t BLACK  = C(0x000000);
static const uint16_t WHITE  = C(0xFFFFFF);
static const uint16_t CYAN   = C(0x00E0FF);
static const uint16_t GREEN  = C(0x00FF66);
static const uint16_t ORANGE = C(0xFFA500);
static const uint16_t RED    = C(0xFF2020);
static const uint16_t RED_TX = C(0xFF4040);
static const uint16_t GRAY   = C(0x9A9A9A);  // labels, footer text
static const uint16_t LIGHT  = C(0xC6C6C6);  // file names
static const uint16_t MID    = C(0x7B7D7B);  // bar border, icon stroke
static const uint16_t DIM    = C(0x4A4A4A);
static const uint16_t DARK   = C(0x333333);  // dividers
static const uint16_t PANEL  = C(0x141414);  // thumbnail box

static const int W = 128, H = 160;

Adafruit_ST7735 tft(TFT_CS, TFT_DC, TFT_RST);
GFXcanvas16 cv(W, H);  // 40 KB frame buffer

// ---- received state ----
enum Screen { SCR_IDLE, SCR_LOADED, SCR_PRINT, SCR_PAUSE, SCR_DONE, SCR_CANCEL };

struct Status {
  Screen scr     = SCR_IDLE;
  char state[20] = "";
  char file[48]  = "";
  char at[8]     = "--:--";
  char eta[8]    = "--:--";
  char mat[8]    = "";
  char fil[12]   = "";
  char tm[8]     = "--:--";
  char dt[16]    = "";
  char lj[48]    = "";
  bool ljCancel  = false;
  float prog     = 0;
  long el = -1, left = -1, tt = -1, pz = -1, tot = -1, lt = -1;
} st;

static char lineBuf[512];
static size_t lineLen = 0;
static uint32_t lastMsgMs = 0;
static bool everLinked = false;
static bool linkUp = false;
static bool dirty = true;

// ---- thumbnails (sent by the Pi, decoded from the gcode's embedded preview) ----
enum { TH_JOB, TH_LAST, TH_N };  // slot a: 80px current job, b: 56px last job
static const int THUMB_SIZE[TH_N] = {80, 56};
static uint16_t thumbJob[80 * 80], thumbLast[56 * 56];
static uint16_t *const THUMB_BUF[TH_N] = {thumbJob, thumbLast};
static char thumbHave[TH_N][12];  // id currently stored in the slot
static char thumbWant[TH_N][12];  // id the Pi wants shown ("" = none)

// Binary receive state for a "T|..." transfer
static uint8_t *rxDst = nullptr;   // nullptr while discarding a bad transfer
static size_t rxLeft = 0, rxPos = 0;
static int rxSlot = -1;
static char rxId[12];
static uint32_t rxStartMs = 0;

// ---- drawing helpers ----
// Built-in 5x7 font: (x, y) is the top-left corner. Used for small text.
static int textW(const char *s, int size) {
  int n = strlen(s);
  return n ? n * 6 * size - size : 0;
}

static void text(int x, int y, const char *s, uint16_t c, int size = 1, bool bold = false) {
  cv.setTextSize(size);
  cv.setTextColor(c);
  cv.setCursor(x, y);
  cv.print(s);
  if (bold) { cv.setCursor(x + 1, y); cv.print(s); }
}

static void textC(int y, const char *s, uint16_t c, int size = 1, bool bold = false) {
  text((W - textW(s, size) - (bold ? 1 : 0)) / 2, y, s, c, size, bold);
}

static void textR(int xr, int y, const char *s, uint16_t c, int size = 1, bool bold = false) {
  text(xr - textW(s, size) - (bold ? 1 : 0), y, s, c, size, bold);
}

// Generated mono fonts: y is the baseline. Used for the big numbers.
static int fontW(const GFXfont &f, const char *s) {
  int w = 0;
  for (; *s; s++) {
    uint8_t c = *s;
    if (c >= f.first && c <= f.last) w += f.glyph[c - f.first].xAdvance;
  }
  return w;
}

static void textF(const GFXfont &f, int x, int base, const char *s, uint16_t c) {
  cv.setFont(&f);
  cv.setTextSize(1);
  cv.setTextColor(c);
  cv.setCursor(x, base);
  cv.print(s);
  cv.setFont(nullptr);
}

static void textFR(const GFXfont &f, int xr, int base, const char *s, uint16_t c) {
  textF(f, xr - fontW(f, s), base, s, c);
}

static void textFC(const GFXfont &f, int base, const char *s, uint16_t c) {
  textF(f, (W - fontW(f, s)) / 2, base, s, c);
}

static void fmtTime(char *out, size_t n, long s) {
  // < 1 min: "45s", < 1 h: "13m", otherwise "1:24" (h:mm)
  if (s < 0)          snprintf(out, n, "--");
  else if (s < 60)    snprintf(out, n, "%lds", s);
  else if (s < 3600)  snprintf(out, n, "%ldm", s / 60);
  else                snprintf(out, n, "%ld:%02ld", s / 3600, (s / 60) % 60);
}

// Copy at most maxChars of src (ASCII) into out.
static void clip(char *out, const char *src, int maxChars) {
  int n = 0;
  while (src[n] && n < maxChars) { out[n] = src[n]; n++; }
  out[n] = '\0';
  if (src[n] && maxChars >= 3) strcpy(out + maxChars - 2, "..");  // truncated
}

// Status bar: colored band, black bold label, USB icon on the right.
static void header(const char *label, uint16_t bg, bool usbOk = true) {
  cv.fillRect(0, 0, W, 14, bg);
  text(4, 3, label, BLACK, 1, true);
  int x = W - 4 - 14;
  if (usbOk) {
    cv.fillRect(x, 4, 8, 6, BLACK);
    cv.drawRect(x + 8, 5, 5, 4, BLACK);
  } else {
    cv.drawRect(x, 4, 8, 6, BLACK);
    cv.drawLine(x + 9, 3, x + 13, 10, BLACK);
    cv.drawLine(x + 13, 3, x + 9, 10, BLACK);
  }
}

static void footerLine() { cv.drawFastHLine(0, 146, W, DARK); }

static void footer(const char *l, const char *r, uint16_t lc = GRAY, uint16_t rc = GRAY) {
  footerLine();
  text(4, 150, l, lc);
  textR(W - 4, 150, r, rc);
}

static void footerC(const char *s, uint16_t c) {
  footerLine();
  textC(150, s, c);
}

// Footer "ELAPSED 1:24" (time in bold white) + right-hand text.
static void footerElapsed(const char *r, uint16_t rc) {
  footerLine();
  char t[12];
  fmtTime(t, sizeof t, st.el);
  text(4, 150, "ELAPSED", GRAY);
  text(4 + textW("ELAPSED ", 1), 150, t, WHITE, 1, true);
  textR(W - 4, 150, r, rc);
}

// Isometric cube placeholder icon, drawn in an s x s box.
static void cube(int x0, int y0, int s, uint16_t c) {
  static const int8_t P[6][2] = {{12, 2}, {21, 7}, {21, 17}, {12, 22}, {3, 17}, {3, 7}};
  auto X = [&](int v) { return x0 + v * s / 24; };
  auto Y = [&](int v) { return y0 + v * s / 24; };
  for (int i = 0; i < 6; i++) {
    int j = (i + 1) % 6;
    cv.drawLine(X(P[i][0]), Y(P[i][1]), X(P[j][0]), Y(P[j][1]), c);
  }
  cv.drawLine(X(3), Y(7), X(12), Y(12), c);
  cv.drawLine(X(21), Y(7), X(12), Y(12), c);
  cv.drawLine(X(12), Y(12), X(12), Y(22), c);
}

static bool thumbReady(int slot) {
  return thumbWant[slot][0] && !strcmp(thumbWant[slot], thumbHave[slot]);
}

// Thumbnail box: the real preview if we have it, else the cube placeholder.
// dim halves the brightness (paused / cancelled).
static void thumb(int x, int y, int slot, int icon, uint16_t ic, bool dim = false) {
  const int s = THUMB_SIZE[slot];
  if (thumbReady(slot)) {
    const uint16_t *src = THUMB_BUF[slot];
    for (int j = 0; j < s; j++)
      for (int i = 0; i < s; i++) {
        uint16_t c = src[j * s + i];
        cv.drawPixel(x + i, y + j, dim ? (uint16_t)((c >> 1) & 0x7BEF) : c);
      }
  } else {
    cv.fillRect(x, y, s, s, PANEL);
    cube(x + (s - icon) / 2, y + (s - icon) / 2, icon, ic);
  }
  cv.drawRect(x, y, s, s, DARK);
}

// Small gray label with a bold value under it (value baseline = y + 18).
static void stat(int x, int y, const char *label, const char *val, uint16_t vc = WHITE,
                 bool right = false) {
  if (right) {
    textR(x, y, label, GRAY);
    textFR(Mono12, x, y + 18, val, vc);
  } else {
    text(x, y, label, GRAY);
    textF(Mono12, x, y + 18, val, vc);
  }
}

// Big "67%" with a small percent sign on the same baseline.
static void percent(int x, int base, uint16_t c) {
  char b[6];
  snprintf(b, sizeof b, "%d", (int)(constrain(st.prog, 0.0f, 100.0f) + 0.5f));
  textF(Mono22, x, base, b, c);
  int xe = x + fontW(Mono22, b);
  if (xe + 6 <= W) text(xe, base - 7, "%", LIGHT);  // no room at "100"
}

// 10px outlined progress bar, 1px gap around the fill.
static void bar(int y, uint16_t accent) {
  int p = (int)(constrain(st.prog, 0.0f, 100.0f) + 0.5f);
  cv.drawRect(4, y, W - 8, 10, MID);
  cv.fillRect(6, y + 2, (W - 12) * p / 100, 6, accent);
}

// Square badge hanging off the bottom-right corner of the 80px thumbnail at
// (24, 19); BX/BY is its top-left corner.
static const int BADGE = 20, BX = 24 + 80 + 6 - BADGE, BY = 19 + 80 + 6 - BADGE;

// ---- screens ----
static void drawBoot() {
  // USB plug icon, 36x24 centered at top
  const int ix = (W - 36) / 2, iy = 28;
  cv.drawRect(ix + 2, iy + 6, 20, 12, CYAN);
  cv.drawRect(ix + 3, iy + 7, 18, 10, CYAN);
  cv.drawRect(ix + 22, iy + 9, 12, 6, CYAN);
  cv.drawRect(ix + 23, iy + 10, 10, 4, CYAN);
  cv.fillRect(ix + 25, iy + 11, 2, 2, CYAN);
  cv.fillRect(ix + 29, iy + 11, 2, 2, CYAN);

  textC(63, "OCTODASH", WHITE, 2);
  textC(92, "Waiting for host", GRAY);
  textC(105, "USB 115200", CYAN);

  // 5 progress dots, animated
  int lit = (millis() / 400) % 6;
  const int dx = (W - (5 * 6 + 4 * 4)) / 2;
  for (int i = 0; i < 5; i++)
    cv.fillRect(dx + i * 10, 125, 6, 6, i < lit ? CYAN : DARK);

  footer("no data", FW_VERSION);
}

static void drawIdle() {
  bool ok = !strcmp(st.state, "Operational") || st.state[0] == '\0';
  char label[12];
  if (ok) strcpy(label, "READY");
  else {
    clip(label, st.state, 10);
    for (char *p = label; *p; p++) *p = toupper(*p);
  }
  header(label, ok ? WHITE : RED);

  // Big clock + date
  textFC(Mono30, 45, st.tm, WHITE);
  textC(56, st.dt, GRAY);

  // Last job: 56px thumbnail, name (up to 3 lines) + result
  cv.drawFastHLine(4, 72, W - 8, DARK);
  text(4, 76, "LAST JOB", GRAY);
  thumb(4, 86, TH_LAST, 24, MID);

  const int tx = 4 + 56 + 5, perLine = (W - 4 - tx + 1) / 6;  // 10 chars
  if (st.lj[0]) {
    char name[3 * 10 + 1];
    clip(name, st.lj, 3 * perLine);
    int len = strlen(name), lines = (len + perLine - 1) / perLine;
    int y = 86 + (56 - (lines * 9 + 3 + 8)) / 2;  // center the block on the thumb
    for (int i = 0; i < lines; i++) {
      char ln[11];
      strncpy(ln, name + i * perLine, perLine);
      ln[perLine] = '\0';
      text(tx, y + i * 9, ln, LIGHT);
    }
    char t[12], buf[24];
    fmtTime(t, sizeof t, st.lt);
    snprintf(buf, sizeof buf, st.ljCancel ? "Cancel %s" : "Done %s", t);
    text(tx, y + lines * 9 + 3, buf, st.ljCancel ? RED_TX : GREEN, 1, true);
  } else {
    text(tx, 86 + 24, "none yet", GRAY);
  }

  footer(st.state[0] ? st.state : "Operational", "USB");
}

// Printing / Paused: 80px thumbnail, percent + two stats beside it, file
// name and progress bar under it.
static void drawJob(bool paused) {
  const uint16_t accent = paused ? ORANGE : CYAN;
  header(paused ? "PAUSED" : "PRINTING", accent);

  thumb(4, 18, TH_JOB, 34, paused ? DIM : MID, paused);
  if (paused) {  // orange pause bars over the thumbnail
    cv.fillRect(35, 46, 6, 23, ORANGE);
    cv.fillRect(47, 46, 6, 23, ORANGE);
  }

  const int cx = 4 + 80 + 4;  // right column, 36px wide
  percent(cx, 36, paused ? LIGHT : WHITE);
  char t[12];
  if (paused) {
    fmtTime(t, sizeof t, st.pz);   stat(cx, 50, "PAUSED", t, ORANGE);
    fmtTime(t, sizeof t, st.left); stat(cx, 79, "LEFT", t);
  } else {
    fmtTime(t, sizeof t, st.left); stat(cx, 50, "LEFT", t, CYAN);
    stat(cx, 79, "ETA", st.eta);
  }

  char buf[24];
  clip(buf, st.file, 20);
  text(4, 103, buf, LIGHT);
  bar(115, accent);

  if (paused) footerElapsed("Resume", ORANGE);
  else        footerElapsed(st.fil, GRAY);
}

// Done / Loaded / Cancelled: centered 80px thumbnail with a corner badge,
// file name, two stats side by side.
static void endBlock(bool dim, uint16_t badge) {
  thumb(24, 19, TH_JOB, 34, dim ? DIM : MID, dim);
  cv.fillRect(BX, BY, BADGE, BADGE, badge);
  char buf[24];
  clip(buf, st.file, 20);
  textC(107, buf, LIGHT);
}

static void drawDone() {
  header("COMPLETE", GREEN);
  endBlock(false, GREEN);
  for (int d = 0; d < 2; d++) {  // check mark
    cv.drawLine(BX + 6, BY + 10 + d, BX + 9, BY + 13 + d, BLACK);
    cv.drawLine(BX + 9, BY + 13 + d, BX + 14, BY + 7 + d, BLACK);
  }
  char t[12];
  fmtTime(t, sizeof t, st.tot);
  stat(4, 120, "TOTAL", t);
  stat(W - 4, 120, "DONE AT", st.at, GREEN, true);
  footerC("Remove print", GRAY);
}

// File selected in OctoPrint, print not started yet.
static void drawLoaded() {
  header("LOADED", WHITE);
  endBlock(false, CYAN);
  cv.fillTriangle(BX + 7, BY + 5, BX + 7, BY + 14, BX + 14, BY + 9, BLACK);  // play
  char t[12];
  fmtTime(t, sizeof t, st.tt);
  stat(4, 120, "EST TIME", t, CYAN);
  stat(W - 4, 120, "FILAMENT", st.fil[0] ? st.fil : "--", WHITE, true);
  footer("Ready to print", st.mat);
}

static void drawCancel() {
  header("CANCELLED", RED);
  endBlock(true, RED);
  for (int d = 0; d < 2; d++) {  // X
    cv.drawLine(BX + 5 + d, BY + 5, BX + 13 + d, BY + 14, BLACK);
    cv.drawLine(BX + 13 + d, BY + 5, BX + 5 + d, BY + 14, BLACK);
  }
  char t[12], buf[24];
  fmtTime(t, sizeof t, st.tot);
  stat(4, 120, "RAN FOR", t);
  stat(W - 4, 120, "STOPPED", st.at, RED_TX, true);
  snprintf(buf, sizeof buf, "Stopped at %d%%", (int)(st.prog + 0.5f));
  footerC(buf, GRAY);
}

static void drawNoHost() {
  header("NO HOST", RED, false);

  // Warning triangle: filled red, hollowed with black, plus "!"
  cv.fillTriangle(64, 25, 82, 58, 46, 58, RED);
  cv.fillTriangle(64, 32, 77, 55, 51, 55, BLACK);
  cv.fillRect(63, 37, 3, 10, RED);
  cv.fillRect(63, 49, 3, 3, RED);

  textC(71, "Host", WHITE, 1, true);
  textC(82, "disconnected", WHITE, 1, true);

  char buf[24];
  uint32_t s = (millis() - lastMsgMs) / 1000;
  if (s < 120) snprintf(buf, sizeof buf, "No data %lus", (unsigned long)s);
  else         snprintf(buf, sizeof buf, "No data %lum", (unsigned long)(s / 60));
  textC(98, buf, GRAY);
  textC(111, "Check USB / script", GRAY);

  snprintf(buf, sizeof buf, "Last %s", st.tm);
  footer(buf, "USB", GRAY, RED_TX);
}

static void render() {
  cv.fillScreen(BLACK);
  if (!everLinked)  drawBoot();
  else if (!linkUp) drawNoHost();
  else switch (st.scr) {
    case SCR_PRINT:  drawJob(false); break;
    case SCR_PAUSE:  drawJob(true);  break;
    case SCR_LOADED: drawLoaded();   break;
    case SCR_DONE:   drawDone();     break;
    case SCR_CANCEL: drawCancel();   break;
    default:         drawIdle();     break;
  }
  tft.drawRGBBitmap(0, 0, cv.getBuffer(), W, H);
}

// ---- protocol ----
static void copyField(char *dst, size_t n, const char *src) {
  strncpy(dst, src, n - 1);
  dst[n - 1] = '\0';
}

static void parseStatus(char *p) {
  for (char *tok = strtok(p, "|"); tok; tok = strtok(nullptr, "|")) {
    char *eq = strchr(tok, '=');
    if (!eq) continue;
    *eq = '\0';
    const char *k = tok, *v = eq + 1;
    if (!strcmp(k, "scr")) {
      st.scr = !strcmp(v, "print") ? SCR_PRINT
             : !strcmp(v, "pause") ? SCR_PAUSE
             : !strcmp(v, "done")  ? SCR_DONE
             : !strcmp(v, "cancel") ? SCR_CANCEL
             : !strcmp(v, "loaded") ? SCR_LOADED : SCR_IDLE;
    }
    else if (!strcmp(k, "state")) copyField(st.state, sizeof st.state, v);
    else if (!strcmp(k, "file"))  copyField(st.file, sizeof st.file, v);
    else if (!strcmp(k, "at"))    copyField(st.at, sizeof st.at, v);
    else if (!strcmp(k, "eta"))   copyField(st.eta, sizeof st.eta, v);
    else if (!strcmp(k, "mat"))   copyField(st.mat, sizeof st.mat, v);
    else if (!strcmp(k, "fil"))   copyField(st.fil, sizeof st.fil, v);
    else if (!strcmp(k, "tm"))    copyField(st.tm, sizeof st.tm, v);
    else if (!strcmp(k, "dt"))    copyField(st.dt, sizeof st.dt, v);
    else if (!strcmp(k, "lj"))    copyField(st.lj, sizeof st.lj, v);
    else if (!strcmp(k, "prog"))  st.prog = atof(v);
    else if (!strcmp(k, "el"))    st.el = atol(v);
    else if (!strcmp(k, "left"))  st.left = atol(v);
    else if (!strcmp(k, "pz"))    st.pz = atol(v);
    else if (!strcmp(k, "tot"))   st.tot = atol(v);
    else if (!strcmp(k, "lt"))    st.lt = atol(v);
    else if (!strcmp(k, "tt"))    st.tt = atol(v);
    else if (!strcmp(k, "lk"))    st.ljCancel = !strcmp(v, "cancel");
    else if (k[0] == 't' && k[1] >= 'a' && k[1] < 'a' + TH_N && !k[2])
      copyField(thumbWant[k[1] - 'a'], sizeof thumbWant[0], v);
  }
}

static void handleLine(char *line) {
  lastMsgMs = millis();
  everLinked = true;
  if (!linkUp) { linkUp = true; dirty = true; }

  if (!strcmp(line, "PING")) {
    Serial.println("PONG");
  } else if (!strncmp(line, "S|", 2)) {
    // Fields not sent this time keep their previous value; reset per-job ones.
    strcpy(st.at, "--:--");
    strcpy(st.eta, "--:--");
    st.el = st.left = st.tt = st.pz = st.tot = -1;
    for (int i = 0; i < TH_N; i++) thumbWant[i][0] = '\0';
    parseStatus(line + 2);
    dirty = true;
    char need[TH_N + 1];
    int n = 0;
    for (int i = 0; i < TH_N; i++)
      if (thumbWant[i][0] && strcmp(thumbWant[i], thumbHave[i])) need[n++] = 'a' + i;
    need[n] = '\0';
    if (n) { Serial.print("OK need="); Serial.println(need); }
    else   Serial.println("OK");
  } else if (!strncmp(line, "T|", 2)) {
    // T|<slot>|<id>|<w>|<h>, then w*h*2 raw bytes
    char *slot = strtok(line + 2, "|"), *id = strtok(nullptr, "|");
    char *ws = strtok(nullptr, "|"), *hs = strtok(nullptr, "|");
    int w = ws ? atoi(ws) : 0, h = hs ? atoi(hs) : 0;
    int s = slot ? slot[0] - 'a' : -1;
    rxLeft = (size_t)w * h * 2;
    rxPos = 0;
    rxStartMs = millis();
    if (id && s >= 0 && s < TH_N && w == THUMB_SIZE[s] && h == THUMB_SIZE[s]) {
      rxSlot = s;
      rxDst = (uint8_t *)THUMB_BUF[s];
      thumbHave[s][0] = '\0';  // invalid until fully received
      copyField(rxId, sizeof rxId, id);
    } else {
      rxSlot = -1;
      rxDst = nullptr;  // wrong size: swallow the bytes, then report error
    }
    if (!rxLeft) Serial.println("TERR");
  } else {
    Serial.print("ERR unknown: ");
    Serial.println(line);
  }
}

static void pollSerial() {
  // Abort a stalled binary transfer
  if (rxLeft && millis() - rxStartMs > 3000) { rxLeft = 0; Serial.println("TERR"); }

  while (Serial.available()) {
    if (rxLeft) {  // receiving thumbnail bytes
      uint8_t tmp[64];
      size_t want = rxLeft < sizeof tmp ? rxLeft : sizeof tmp;
      size_t got = Serial.readBytes(tmp, min((size_t)Serial.available(), want));
      if (rxDst) memcpy(rxDst + rxPos, tmp, got);
      rxPos += got;
      rxLeft -= got;
      lastMsgMs = millis();
      if (!rxLeft) {
        if (rxDst) {
          copyField(thumbHave[rxSlot], sizeof thumbHave[0], rxId);
          dirty = true;
          Serial.println("TOK");
        } else {
          Serial.println("TERR");
        }
      }
      continue;
    }
    char c = Serial.read();
    if (c == '\r') continue;
    if (c == '\n') {
      lineBuf[lineLen] = '\0';
      if (lineLen) handleLine(lineBuf);
      lineLen = 0;
    } else if (lineLen < sizeof lineBuf - 1) {
      lineBuf[lineLen++] = c;
    } else {
      lineLen = 0;  // overlong line: drop it
    }
  }
}

void setup() {
  Serial.begin(115200);  // USB CDC: baud is ignored but required
  pinMode(TFT_LED, OUTPUT);
  digitalWrite(TFT_LED, HIGH);

  tft.initR(TAB_VARIANT);
  tft.setSPISpeed(16000000);
  tft.setRotation(0);  // portrait 128x160
  cv.setTextWrap(false);
  if (!cv.getBuffer()) {  // 40 KB frame buffer failed to allocate
    tft.fillScreen(ST77XX_RED);
    tft.setCursor(4, 4);
    tft.print("No RAM for canvas");
    while (true) delay(1000);
  }
  render();
}

void loop() {
  static uint32_t lastAnim = 0;
  pollSerial();

  if (linkUp && millis() - lastMsgMs > LINK_TIMEOUT_MS) {
    linkUp = false;
    dirty = true;
  }
  // Boot dots animate; No-host counter ticks each second.
  uint32_t period = !everLinked ? 400 : (!linkUp ? 1000 : 0);
  if (period && millis() - lastAnim >= period) {
    lastAnim = millis();
    dirty = true;
  }
  if (dirty) {
    dirty = false;
    render();
  }
  delay(5);
}
