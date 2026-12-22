#include <Arduino.h>
#include <WiFi.h>
#include <SPI.h>
#include <Adafruit_GFX.h>
#include <Preferences.h>
#include <Fonts/FreeMonoBold9pt7b.h>
#include <Fonts/FreeSansBold9pt7b.h>
#include <Fonts/FreeSansBold18pt7b.h>
#include <math.h>
#include <stdarg.h>
#include <esp_sleep.h>
#include <driver/gpio.h>

#define TRICOLOR 1

#if TRICOLOR
  #include <GxEPD2_3C.h>
  #define EPD_CLASS GxEPD2_213_Z98c
#else
  #include <GxEPD2_BW.h>
  #define EPD_CLASS GxEPD2_213_B74
#endif

#define EPD_CS   5
#define EPD_DC   17
#define EPD_RST  16
#define EPD_BUSY 4
#define BTN_PIN  0
#define LED_PIN  2

#define USE_VIB_SENSOR 1
#define VIB_PIN        27
#define IDLE_MS        (3UL * 60 * 1000)
#define REST_SCAN_MS   (60UL * 1000)
#define SHAKE_EDGES    20

#define USE_SERVO      0
#define SERVO_PIN      13
#define SERVO_MIN_DEG  10
#define SERVO_MAX_DEG  170
#define SERVO_REVERSE  0

#if USE_SERVO
#include <ESP32Servo.h>
#endif

#if TRICOLOR
GxEPD2_3C<EPD_CLASS, EPD_CLASS::HEIGHT> display(EPD_CLASS(EPD_CS, EPD_DC, EPD_RST, EPD_BUSY));
#define RED   GxEPD_RED
#else
GxEPD2_BW<EPD_CLASS, EPD_CLASS::HEIGHT> display(EPD_CLASS(EPD_CS, EPD_DC, EPD_RST, EPD_BUSY));
#define RED   GxEPD_BLACK
#endif
Preferences prefs;

#define BLACK GxEPD_BLACK
#define WHITE GxEPD_WHITE

enum Screen { SCR_PET, SCR_LIST, SCR_CHAN, SCR_TRACK, SCR_COUNT };
Screen screen = SCR_PET;
static const char *SCR_NAMES[] = {"PET", "SITE", "KANALY", "LOV"};

enum Mood { M_HAPPY, M_EXCITED, M_BORED, M_SAD, M_SLEEPY, M_CURIOUS, M_COOL, M_YAWN, M_SURPRISED };
int forcedMood = -1;

struct Net {
  bool used;
  uint8_t bssid[6];
  char ssid[33];
  int8_t rssi;
  uint8_t ch;
  uint8_t enc;
  uint32_t lastSeen;
};

#define MAX_NETS 64
Net nets[MAX_NETS];
uint8_t order[MAX_NETS];
int netCount = 0;

#define MAX_SEEN 1000
uint32_t seen[MAX_SEEN];
uint16_t seenStored = 0, seenRing = 0;
uint32_t totalUnique = 0;
bool seenDirty = false;
uint32_t lastSave = 0;

bool scanning = false, scanIsChannel = false;
uint32_t scanStart = 0, scansDone = 0;

bool hasSel = false;
uint8_t selBssid[6];
char selSsid[33] = "";
uint8_t selCh = 1;
int8_t selRssi = -128;
int missCount = 0;
#define HIST_LEN 120
int8_t hist[HIST_LEN];
int histCount = 0;

uint32_t excitedUntil = 0, lastNewAt = 0;
int lookX = 0, lookY = 0;
char msg[64] = "Ahoj! Jdu cuchat wifiny...";
uint32_t msgAt = 0;
Mood lastDrawnMood = M_HAPPY;

volatile uint32_t vibEdges = 0;
bool resting = false;
uint32_t lastMotion = 0, lastShakeMsg = 0, restLastDraw = 0;
uint32_t vibRef = 0, vibWinAt = 0;
int screenBeforeRest = 0;

void IRAM_ATTR vibISR() { vibEdges++; }

#if USE_SERVO
Servo needle;
#endif
bool servoOn = false;
float needlePos = SERVO_MIN_DEG;
uint32_t lastServo = 0, servoParkAt = 0;

bool dirty = true;
uint32_t lastDraw = 0;
int partials = 0;
uint32_t ledOffAt = 0;

volatile uint32_t btnDownAt = 0;
volatile int btnEvent = 0;

void IRAM_ATTR btnISR() {
  uint32_t t = millis();
  if (digitalRead(BTN_PIN) == LOW) {
    btnDownAt = t;
  } else if (btnDownAt) {
    uint32_t d = t - btnDownAt;
    if (d > 40) btnEvent = (d > 700) ? 2 : 1;
    btnDownAt = 0;
  }
}

uint32_t hashBssid(const uint8_t *b) {
  uint32_t h = 2166136261u;
  for (int i = 0; i < 6; i++) { h ^= b[i]; h *= 16777619u; }
  return h;
}

void setMsg(const char *fmt, ...) {
  va_list a; va_start(a, fmt);
  vsnprintf(msg, sizeof(msg), fmt, a);
  va_end(a);
  msgAt = millis();
  dirty = true;
}

void copySsid(char *dst, const String &s) {
  size_t n = 0;
  for (size_t i = 0; i < s.length() && n < 32; i++) {
    uint8_t c = (uint8_t)s[i];
    if (c >= 0x80 && c < 0xC0) continue;
    dst[n++] = (c >= 32 && c < 127) ? (char)c : '?';
  }
  dst[n] = 0;
}

const char *encStr(uint8_t e) {
  switch (e) {
    case WIFI_AUTH_OPEN: return "OPEN";
    case WIFI_AUTH_WEP: return "WEP";
    case WIFI_AUTH_WPA_PSK: return "WPA";
    case WIFI_AUTH_WPA2_PSK: return "WPA2";
    case WIFI_AUTH_WPA_WPA2_PSK: return "WPA2";
    case WIFI_AUTH_WPA2_ENTERPRISE: return "ENT";
    case WIFI_AUTH_WPA3_PSK: return "WPA3";
    case WIFI_AUTH_WPA2_WPA3_PSK: return "WPA3";
    default: return "?";
  }
}

void levelInfo(int &lvl, float &prog) {
  uint32_t xp = totalUnique * 10;
  int L = (int)sqrtf(xp / 25.0f);
  uint32_t a = 25u * L * L, b = 25u * (L + 1) * (L + 1);
  lvl = L + 1;
  prog = (float)(xp - a) / (float)(b - a);
  if (prog < 0) prog = 0;
  if (prog > 1) prog = 1;
}

int textW(const char *s) {
  int16_t x1, y1; uint16_t w, h;
  display.getTextBounds(s, 0, 0, &x1, &y1, &w, &h);
  return w;
}

void fitText(char *s, int maxW) {
  int len = strlen(s);
  while (len > 0 && textW(s) > maxW) s[--len] = 0;
}

bool isSeen(uint32_t h) {
  for (int i = 0; i < seenStored; i++) if (seen[i] == h) return true;
  return false;
}

void addSeen(uint32_t h) {
  seen[seenRing] = h;
  seenRing = (seenRing + 1) % MAX_SEEN;
  if (seenStored < MAX_SEEN) seenStored++;
  totalUnique++;
  seenDirty = true;
}

void loadSeen() {
  prefs.begin("wgotchi", false);
  totalUnique = prefs.getUInt("total", 0);
  seenStored = prefs.getUShort("stored", 0);
  seenRing = prefs.getUShort("ring", 0);
  if (seenStored > MAX_SEEN) seenStored = 0;
  if (seenRing >= MAX_SEEN) seenRing = 0;
  if (seenStored) {
    size_t got = prefs.getBytes("seen", seen, seenStored * 4);
    if (got != (size_t)seenStored * 4) { seenStored = 0; seenRing = 0; }
  }
}

void saveSeen() {
  prefs.putUInt("total", totalUnique);
  prefs.putUShort("stored", seenStored);
  prefs.putUShort("ring", seenRing);
  prefs.putBytes("seen", seen, seenStored * 4);
  seenDirty = false;
  lastSave = millis();
}

int findNet(const uint8_t *b) {
  for (int i = 0; i < MAX_NETS; i++)
    if (nets[i].used && memcmp(nets[i].bssid, b, 6) == 0) return i;
  return -1;
}

int freeSlot() {
  for (int i = 0; i < MAX_NETS; i++) if (!nets[i].used) return i;
  int w = 0; int8_t wr = 127;
  for (int i = 0; i < MAX_NETS; i++) if (nets[i].rssi < wr) { wr = nets[i].rssi; w = i; }
  return w;
}

void pushHist(int8_t v) {
  if (histCount < HIST_LEN) hist[histCount++] = v;
  else { memmove(hist, hist + 1, HIST_LEN - 1); hist[HIST_LEN - 1] = v; }
}

void buildOrder() {
  int k = 0;
  for (int i = 0; i < MAX_NETS; i++) if (nets[i].used) order[k++] = i;
  netCount = k;
  for (int i = 1; i < k; i++) {
    uint8_t v = order[i]; int j = i - 1;
    while (j >= 0 && nets[order[j]].rssi < nets[v].rssi) { order[j + 1] = order[j]; j--; }
    order[j + 1] = v;
  }
}

void processScan(int n, bool channelOnly) {
  uint32_t now = millis();
  bool selFound = false;
  int newOnes = 0;
  char newName[33] = "";

  for (int i = 0; i < n; i++) {
    uint8_t *b = WiFi.BSSID(i);
    if (!b) continue;
    int idx = findNet(b);
    if (idx < 0) {
      idx = freeSlot();
      nets[idx].used = true;
      memcpy(nets[idx].bssid, b, 6);
    }
    Net &nt = nets[idx];
    copySsid(nt.ssid, WiFi.SSID(i));
    nt.rssi = WiFi.RSSI(i);
    nt.ch = WiFi.channel(i);
    nt.enc = WiFi.encryptionType(i);
    nt.lastSeen = now;

    uint32_t h = hashBssid(b);
    if (!isSeen(h)) {
      addSeen(h);
      newOnes++;
      strncpy(newName, nt.ssid[0] ? nt.ssid : "<skryta>", 32);
      newName[32] = 0;
    }
    if (hasSel && memcmp(b, selBssid, 6) == 0) {
      selFound = true;
      selRssi = nt.rssi;
      selCh = nt.ch;
    }
  }

  if (!channelOnly) {
    for (int i = 0; i < MAX_NETS; i++)
      if (nets[i].used && now - nets[i].lastSeen > 45000) nets[i].used = false;
  }

  if (hasSel && screen == SCR_TRACK) {
    if (selFound) missCount = 0;
    else { selRssi = -128; missCount++; }
    if (!channelOnly && !selFound) missCount = 3;
    pushHist(selRssi);
  }

  if (newOnes > 0) {
    lastNewAt = now;
    excitedUntil = now + 5000;
    digitalWrite(LED_PIN, HIGH);
    ledOffAt = now + 300;
    if (newOnes == 1) setMsg("Juchu! Nova sit: %s", newName);
    else setMsg("Juchu! %d novych siti!", newOnes);
  }
  scansDone++;
  buildOrder();
  dirty = true;
}

void startScan() {
  bool chan = hasSel && screen == SCR_TRACK && missCount < 6;
  if (chan) WiFi.scanNetworks(true, true, false, 80, selCh);
  else      WiFi.scanNetworks(true, true, false, 110);
  scanning = true;
  scanIsChannel = chan;
  scanStart = millis();
}

void pollScan() {
  if (!scanning) { startScan(); return; }
  int16_t n = WiFi.scanComplete();
  if (n == WIFI_SCAN_RUNNING) {
    if (millis() - scanStart > 8000) { WiFi.scanDelete(); scanning = false; }
    return;
  }
  if (n >= 0) processScan(n, scanIsChannel);
  WiFi.scanDelete();
  scanning = false;
}

int bestChannel() {
  const int cands[3] = {1, 6, 11};
  float best = 1e9; int bc = 1;
  for (int c : cands) {
    float s = 0;
    for (int k = 0; k < netCount; k++) {
      Net &n = nets[order[k]];
      int d = abs((int)n.ch - c);
      if (d < 5) s += (n.rssi + 100) * (5 - d) / 5.0f;
    }
    if (s < best) { best = s; bc = c; }
  }
  return bc;
}

int selPos() {
  if (!hasSel) return -1;
  for (int k = 0; k < netCount; k++)
    if (memcmp(nets[order[k]].bssid, selBssid, 6) == 0) return k;
  return -1;
}

void selectNet(int k) {
  if (k < 0 || k >= netCount) return;
  Net &n = nets[order[k]];
  memcpy(selBssid, n.bssid, 6);
  strcpy(selSsid, n.ssid);
  selCh = n.ch;
  selRssi = n.rssi;
  hasSel = true;
  histCount = 0;
  missCount = 0;
}

Mood currentMood() {
  uint32_t now = millis();
  if (forcedMood >= 0) return (Mood)forcedMood;
  if (resting) return M_SLEEPY;
  if (now < excitedUntil) return M_EXCITED;
  if (screen == SCR_TRACK && hasSel) return M_CURIOUS;
  if (scansDone == 0) return M_HAPPY;
  if (netCount == 0) return M_SAD;
  if (lastNewAt ? (now - lastNewAt > 300000) : (now > 300000)) return M_SLEEPY;
  if (netCount < 4) return M_BORED;
  if (netCount >= 20) return M_COOL;
  return M_HAPPY;
}

const char *currentMsg(Mood m) {
  static char idle[64];
  if (millis() - msgAt < 8000) return msg;
  switch (m) {
    case M_SAD:     return "Nikde nikdo... :(";
    case M_SLEEPY:  return "Zzz... uz dlouho nic noveho.";
    case M_BORED:   snprintf(idle, sizeof idle, "Jen %d site... nuda.", netCount); return idle;
    case M_COOL:    snprintf(idle, sizeof idle, "%d siti! Rajske hody!", netCount); return idle;
    case M_CURIOUS: snprintf(idle, sizeof idle, "Stopuju %s", selSsid[0] ? selSsid : "skrytou sit"); return idle;
    default:        snprintf(idle, sizeof idle, "Kolem je %d siti. Pohoda.", netCount); return idle;
  }
}

void thickLineC(int x0, int y0, int x1, int y1, int t, uint16_t c) {
  for (int dx = -t / 2; dx <= t / 2; dx++)
    for (int dy = -t / 2; dy <= t / 2; dy++)
      display.drawLine(x0 + dx, y0 + dy, x1 + dx, y1 + dy, c);
}

void thickLine(int x0, int y0, int x1, int y1, int t) {
  thickLineC(x0, y0, x1, y1, t, BLACK);
}

void drawHeart(int x, int y, int s, uint16_t c) {
  display.fillCircle(x - s / 2, y, s / 2 + 1, c);
  display.fillCircle(x + s / 2, y, s / 2 + 1, c);
  display.fillTriangle(x - s - 1, y + 1, x + s + 1, y + 1, x, y + s + 3, c);
}

void curve(int cx, int cy, int w, int depth, int t) {
  int px = 0, py = 0;
  for (int i = 0; i <= 12; i++) {
    float u = -1.0f + 2.0f * i / 12;
    int x = cx + (int)(u * w / 2);
    int y = cy + (int)(depth * (1 - u * u));
    if (i) thickLine(px, py, x, y, 3);
    px = x; py = y;
  }
}

void drawEye(int x, int y, Mood m, bool right) {
  int hx = x - 4 + lookX, hy = y - 4 + lookY;
  switch (m) {
    case M_HAPPY:
      thickLine(x - 12, y + 5, x, y - 7, 3);
      thickLine(x, y - 7, x + 12, y + 5, 3);
      break;
    case M_EXCITED:
      display.fillCircle(x, y, 14, BLACK);
      display.fillCircle(hx, hy, 5, WHITE);
      display.fillCircle(x + 5, y + 5, 2, WHITE);
      break;
    case M_BORED:
      display.fillCircle(x, y, 12, BLACK);
      display.fillCircle(hx, y + 3, 3, WHITE);
      display.fillRect(x - 13, y - 13, 27, 12, WHITE);
      display.fillRect(x - 13, y - 2, 27, 3, BLACK);
      break;
    case M_SAD:
      display.fillCircle(x, y + 2, 11, BLACK);
      display.fillCircle(hx, hy + 4, 3, WHITE);
      if (right) thickLine(x - 11, y - 17, x + 10, y - 13, 2);
      else       thickLine(x - 10, y - 13, x + 11, y - 17, 2);
      break;
    case M_SLEEPY:
      display.fillRoundRect(x - 12, y - 2, 25, 5, 2, BLACK);
      break;
    case M_CURIOUS: {
      int r = right ? 15 : 10;
      display.fillCircle(x, y, r, BLACK);
      display.fillCircle(x - r / 3 + lookX, y - r / 3 + lookY, r / 3, WHITE);
      break;
    }
    case M_YAWN:
      if (!right) display.fillRoundRect(x - 12, y - 2, 25, 5, 2, BLACK);
      else {
        display.fillCircle(x, y, 12, BLACK);
        display.fillCircle(hx, y + 4, 3, WHITE);
        display.fillRect(x - 13, y - 13, 27, 10, WHITE);
        display.fillRect(x - 13, y - 4, 27, 3, BLACK);
      }
      break;
    case M_SURPRISED:
      display.fillCircle(x, y, 16, BLACK);
      display.fillCircle(x, y, 12, WHITE);
      display.fillCircle(x + lookX, y + lookY, 5, BLACK);
      break;
    case M_COOL:
      display.fillRoundRect(x - 17, y - 10, 34, 20, 6, BLACK);
      display.drawLine(x - 10, y + 3, x - 3, y - 5, WHITE);
      display.drawLine(x - 9, y + 3, x - 2, y - 5, WHITE);
      break;
  }
}

void drawMouth(int x, int y, Mood m) {
  switch (m) {
    case M_HAPPY:   curve(x, y, 36, 9, 3); break;
    case M_COOL:    curve(x, y, 44, 11, 3); break;
    case M_EXCITED:
      display.fillCircle(x, y, 11, BLACK);
      display.fillRect(x - 12, y - 12, 25, 12, WHITE);
      display.fillCircle(x, y + 6, 4, RED);
      break;
    case M_BORED:   thickLine(x - 14, y + 4, x + 14, y + 4, 3); break;
    case M_SAD:     curve(x, y + 9, 32, -8, 3); break;
    case M_SLEEPY:  display.drawCircle(x, y + 4, 5, BLACK); display.drawCircle(x, y + 4, 4, BLACK); break;
    case M_CURIOUS: display.fillCircle(x + 7, y + 4, 5, BLACK); display.fillCircle(x + 7, y + 4, 2, WHITE); break;
    case M_YAWN:
      display.fillRoundRect(x - 9, y - 4, 19, 24, 9, BLACK);
      display.fillCircle(x, y + 13, 4, RED);
      break;
    case M_SURPRISED:
      display.fillCircle(x, y + 5, 7, BLACK);
      display.fillCircle(x, y + 5, 4, WHITE);
      break;
  }
}

void drawBlush(int x, int y) {
  for (int i = 0; i < 3; i++) display.drawLine(x + i * 4, y + 4, x + i * 4 + 3, y, RED);
}

void drawWrapped(const char *s, int x, int y, int maxChars, int maxLines) {
  char line[48];
  int len = strlen(s), pos = 0;
  for (int l = 0; l < maxLines && pos < len; l++) {
    int end = pos + maxChars;
    if (end >= len) end = len;
    else {
      int sp = end;
      while (sp > pos && s[sp] != ' ') sp--;
      if (sp > pos) end = sp;
    }
    int n = min(end - pos, (int)sizeof(line) - 1);
    memcpy(line, s + pos, n);
    line[n] = 0;
    display.setCursor(x, y + l * 11);
    display.print(line);
    pos = end;
    while (pos < len && s[pos] == ' ') pos++;
  }
}

void drawTopBar() {
  display.setFont(NULL);
  display.setTextSize(1);
  display.setTextColor(BLACK);
  char b[40];
  if (scanIsChannel) snprintf(b, sizeof b, "CH %d", selCh); else strcpy(b, "CH *");
  display.setCursor(2, 3);
  display.print(b);
  snprintf(b, sizeof b, "SITE %d (%lu)", netCount, (unsigned long)totalUnique);
  display.setCursor(44, 3);
  display.print(b);
  uint32_t s = millis() / 1000;
  snprintf(b, sizeof b, "UP %02lu:%02lu", (unsigned long)(s / 3600), (unsigned long)((s / 60) % 60));
  display.setCursor(display.width() - 2 - textW(b), 3);
  display.print(b);
  display.drawFastHLine(0, 13, display.width(), BLACK);
}

void drawBottomBar() {
  int lvl; float prog; levelInfo(lvl, prog);
  int y = display.height() - 14;
  display.drawFastHLine(0, y, display.width(), BLACK);
  display.setFont(NULL);
  char b[24];
  snprintf(b, sizeof b, "LV %d", lvl);
  display.setCursor(2, y + 4);
  display.print(b);
  display.drawRect(36, y + 4, 70, 7, BLACK);
  display.fillRect(37, y + 5, (int)(68 * prog), 5, RED);
  snprintf(b, sizeof b, "%s %d/4", SCR_NAMES[screen], (int)screen + 1);
  display.setCursor(display.width() - 2 - textW(b), y + 4);
  display.print(b);
}

void drawPet() {
  Mood m = currentMood();
  lastDrawnMood = m;
  lookX = random(-2, 3);
  lookY = random(-2, 3);

  int cy = 52;
  drawEye(35, cy, m, false);
  drawEye(85, cy, m, true);
  if (m == M_COOL) thickLine(52, cy - 4, 68, cy - 4, 2);
  if (m == M_HAPPY || m == M_EXCITED || m == M_COOL) { drawBlush(14, cy + 14); drawBlush(96, cy + 14); }
  drawMouth(60, cy + 24, m);
  if (m == M_EXCITED) { drawHeart(14, 24, 6, RED); drawHeart(106, 22, 5, RED); }
  if (m == M_SAD) display.fillCircle(92, cy + 18, 3, RED);
  if (m == M_SURPRISED) {
    display.fillRect(57, 16, 6, 13, RED);
    display.fillRect(57, 31, 6, 5, RED);
  }
  if (m == M_YAWN) {
    display.setFont(&FreeSansBold9pt7b);
    display.setCursor(100, 30); display.print("z");
  }
  if (m == M_SLEEPY) {
    display.setFont(&FreeSansBold9pt7b);
    display.setCursor(98, 34); display.print("z");
    display.setCursor(108, 26); display.print("Z");
  }

  display.setFont(&FreeMonoBold9pt7b);
  display.setCursor(124, 32);
  display.print("wifigotchi>");
  display.setFont(NULL);
  drawWrapped(currentMsg(m), 126, 42, 20, 5);
}

void drawList() {
  display.setFont(NULL);
  display.setCursor(10, 17);
  display.print("SSID                 CH  dBm SEC");
  display.drawFastHLine(0, 26, display.width(), BLACK);

  const int ROWS = 6, Y0 = 29, RH = 13;
  int sp = selPos();
  int top = 0;
  if (sp >= ROWS) top = sp - ROWS + 1;

  for (int r = 0; r < ROWS; r++) {
    int k = top + r;
    if (k >= netCount) break;
    Net &n = nets[order[k]];
    int y = Y0 + r * RH;
    bool sel = (k == sp);
    if (sel) display.fillRect(0, y - 2, display.width(), RH, BLACK);
    display.setTextColor(sel ? WHITE : (n.enc == WIFI_AUTH_OPEN ? RED : BLACK));
    char line[48];
    snprintf(line, sizeof line, "%c%-20.20s %2d %4d %s", sel ? '>' : ' ',
             n.ssid[0] ? n.ssid : "<skryta>", n.ch, n.rssi, encStr(n.enc));
    display.setCursor(4, y);
    display.print(line);
  }
  display.setTextColor(BLACK);
  if (netCount == 0) { display.setCursor(60, 60); display.print("Zatim nic... hledam"); }
  else if (netCount > ROWS) {
    char b[16];
    snprintf(b, sizeof b, "%d-%d/%d", top + 1, min(top + ROWS, netCount), netCount);
    display.setCursor(display.width() - 2 - textW(b), 17);
    display.print(b);
  }
}

int chX(float ch) { return 22 + (int)((ch + 1.0f) * (224.0f / 16.0f)); }
int rssiY(int r) { r = constrain(r, -100, -30); return 96 - (r + 100) * 76 / 70; }

void drawChan() {
  display.setFont(NULL);
  for (int r = -90; r <= -50; r += 20) {
    int y = rssiY(r);
    for (int x = 22; x < display.width(); x += 4) display.drawPixel(x, y, BLACK);
    char b[6]; snprintf(b, sizeof b, "%d", r);
    display.setCursor(0, y - 3);
    display.print(b);
  }
  display.drawFastHLine(22, 96, display.width() - 22, BLACK);
  for (int c = 1; c <= 13; c++) {
    int x = chX(c);
    display.drawFastVLine(x, 96, 2, BLACK);
    char b[4]; snprintf(b, sizeof b, "%d", c);
    display.setCursor(x - textW(b) / 2, 99);
    display.print(b);
  }

  for (int k = netCount - 1; k >= 0; k--) {
    Net &n = nets[order[k]];
    if (n.ch < 1 || n.ch > 14) continue;
    int peak = rssiY(n.rssi);
    int px = 0, py = 0;
    for (int i = 0; i <= 16; i++) {
      float u = -1.0f + 2.0f * i / 16;
      int x = chX(n.ch + 2 * u);
      int y = 96 - (int)((96 - peak) * (1 - u * u));
      uint16_t c = (k == 0) ? RED : BLACK;
      if (i) { display.drawLine(px, py, x, y, c); if (k < 3) display.drawLine(px, py - 1, x, y - 1, c); }
      px = x; py = y;
    }
    if (k < 3) {
      char s[10];
      strncpy(s, n.ssid[0] ? n.ssid : "?", 9);
      s[9] = 0;
      int tx = constrain(chX(n.ch) - textW(s) / 2, 22, display.width() - textW(s));
      display.fillRect(tx - 1, peak - 11, textW(s) + 2, 9, WHITE);
      display.setCursor(tx, peak - 10);
      display.print(s);
    }
  }

  if (netCount > 0) {
    char b[24];
    snprintf(b, sizeof b, "nejlepsi kanal: %d", bestChannel());
    int w = textW(b);
    display.fillRect(display.width() - w - 4, 15, w + 4, 10, RED);
    display.setTextColor(WHITE);
    display.setCursor(display.width() - w - 2, 16);
    display.print(b);
    display.setTextColor(BLACK);
  }
}

void drawTrack() {
  if (!hasSel) {
    display.setFont(NULL);
    display.setCursor(20, 50);
    display.print("Zadna sit. Podrz BOOT pro vyber.");
    return;
  }
  char b[48];
  strcpy(b, selSsid[0] ? selSsid : "<skryta>");
  display.setFont(&FreeSansBold9pt7b);
  fitText(b, 240);
  display.setCursor(4, 30);
  display.print(b);

  bool have = selRssi > -128;
  if (have) snprintf(b, sizeof b, "%d", selRssi); else strcpy(b, "--");
  display.setFont(&FreeSansBold18pt7b);
  display.setCursor(4, 66);
  display.print(b);
  int w = textW(b);
  display.setFont(NULL);
  display.setCursor(10 + w, 58);
  display.print("dBm");

  int q = have ? constrain(2 * (selRssi + 100), 0, 100) : 0;
  display.drawRect(120, 38, 126, 12, BLACK);
  display.fillRect(122, 40, 122 * q / 100, 8, RED);
  snprintf(b, sizeof b, "kvalita %d%%  ch %d", q, selCh);
  display.setCursor(120, 54);
  display.print(b);

  const int gx = 4, gy = 70, gw = 242, gh = 36;
  display.drawRect(gx, gy, gw, gh, BLACK);
  float step = (float)(gw - 2) / (HIST_LEN - 1);
  int px = -1, py = -1;
  for (int i = 0; i < histCount; i++) {
    int v = hist[i];
    int x = gx + 1 + (int)(i * step);
    if (v == -128) { px = -1; continue; }
    int y = gy + gh - 2 - (constrain(v, -100, -30) + 100) * (gh - 3) / 70;
    if (i % 2 == 0) display.drawFastVLine(x, y, gy + gh - 1 - y, BLACK);
    if (px >= 0) thickLineC(px, py, x, y, 2, RED);
    px = x; py = y;
  }
}

void drawScreen(bool full) {
  if (TRICOLOR || full) display.setFullWindow();
  else display.setPartialWindow(0, 0, display.width(), display.height());
  display.firstPage();
  do {
    display.fillScreen(WHITE);
    display.setTextColor(BLACK);
    drawTopBar();
    switch (screen) {
      case SCR_PET:   drawPet(); break;
      case SCR_LIST:  drawList(); break;
      case SCR_CHAN:  drawChan(); break;
      case SCR_TRACK: drawTrack(); break;
      default: break;
    }
    drawBottomBar();
  } while (display.nextPage());
}

void handleButton() {
  int ev = btnEvent;
  if (!ev) return;
  btnEvent = 0;
  if (ev == 1) {
    screen = (Screen)((screen + 1) % SCR_COUNT);
    if (screen == SCR_TRACK) {
      if (!hasSel && netCount > 0) selectNet(0);
      histCount = 0;
      missCount = 0;
    }
  } else {
    if (screen == SCR_LIST || screen == SCR_TRACK) {
      if (netCount > 0) selectNet((selPos() + 1) % netCount);
    } else if (screen == SCR_PET) {
      excitedUntil = millis() + 3000;
      setMsg("Hihi, to lechta!");
    }
  }
  lastMotion = millis();
  dirty = true;
  lastDraw = 0;
}

void setup() {
  Serial.begin(115200);
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LOW);
  pinMode(BTN_PIN, INPUT_PULLUP);
  attachInterrupt(digitalPinToInterrupt(BTN_PIN), btnISR, CHANGE);
#if USE_VIB_SENSOR
  pinMode(VIB_PIN, INPUT);
  attachInterrupt(digitalPinToInterrupt(VIB_PIN), vibISR, CHANGE);
#endif
  lastMotion = millis();

  display.init(115200, true, 2, false);
  display.setRotation(1);

  loadSeen();
  randomSeed(esp_random());

  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  delay(100);

#if USE_SERVO
  needle.setPeriodHertz(50);
  needle.attach(SERVO_PIN, 500, 2400);
  servoWrite(SERVO_MIN_DEG); delay(600);
  servoWrite(SERVO_MAX_DEG); delay(800);
  servoWrite(SERVO_MIN_DEG); delay(800);
  needle.detach();
#endif

  msgAt = millis();
  drawScreen(true);
  lastDraw = millis();
}

void servoWrite(float deg) {
  int d = (int)(deg + 0.5f);
  if (SERVO_REVERSE) d = 180 - d;
#if USE_SERVO
  needle.write(d);
#endif
}

void servoTick() {
#if USE_SERVO
  uint32_t now = millis();
  if (now - lastServo < 20) return;
  lastServo = now;

  bool active = (screen == SCR_TRACK && hasSel && !resting);
  float target = SERVO_MIN_DEG;
  if (active && selRssi > -128) {
    int r = constrain((int)selRssi, -95, -30);
    target = SERVO_MIN_DEG + (r + 95) * (SERVO_MAX_DEG - SERVO_MIN_DEG) / 65.0f;
  }

  if (active) {
    if (!servoOn) { needle.attach(SERVO_PIN, 500, 2400); servoOn = true; }
    servoParkAt = 0;
  } else if (servoOn) {
    if (!servoParkAt) servoParkAt = now + 1500;
    if (now > servoParkAt) { needle.detach(); servoOn = false; servoParkAt = 0; return; }
  }
  if (!servoOn) return;

  needlePos += (target - needlePos) * 0.15f;
  servoWrite(needlePos);
#endif
}

void sleepFor(uint32_t ms) {
  detachInterrupt(digitalPinToInterrupt(BTN_PIN));
  detachInterrupt(digitalPinToInterrupt(VIB_PIN));
  gpio_wakeup_enable((gpio_num_t)VIB_PIN, digitalRead(VIB_PIN) ? GPIO_INTR_LOW_LEVEL : GPIO_INTR_HIGH_LEVEL);
  gpio_wakeup_enable((gpio_num_t)BTN_PIN, GPIO_INTR_LOW_LEVEL);
  esp_sleep_enable_gpio_wakeup();
  esp_sleep_enable_timer_wakeup((uint64_t)ms * 1000ULL);
  Serial.flush();
  esp_light_sleep_start();
  gpio_wakeup_disable((gpio_num_t)VIB_PIN);
  gpio_wakeup_disable((gpio_num_t)BTN_PIN);
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_GPIO);
  attachInterrupt(digitalPinToInterrupt(BTN_PIN), btnISR, CHANGE);
  attachInterrupt(digitalPinToInterrupt(VIB_PIN), vibISR, CHANGE);
}

void enterRest() {
  if (scanning) {
    uint32_t t = millis();
    while (WiFi.scanComplete() == WIFI_SCAN_RUNNING && millis() - t < 5000) delay(10);
    WiFi.scanDelete();
    scanning = false;
  }
#if USE_SERVO
  if (servoOn) { needle.detach(); servoOn = false; }
#endif
  resting = true;
  screenBeforeRest = (int)screen;
  screen = SCR_PET;
  setMsg("Zzz... setrim baterku. Zatres se mnou!");
  digitalWrite(LED_PIN, LOW);
  ledOffAt = 0;
  if (seenDirty) saveSeen();
  drawScreen(true);
  display.hibernate();
  WiFi.mode(WIFI_OFF);
  restLastDraw = millis();
}

void servoWiggle() {
#if USE_SERVO
  needle.attach(SERVO_PIN, 500, 2400);
  for (int i = 0; i < 3; i++) { servoWrite(70); delay(120); servoWrite(110); delay(120); }
  servoWrite(SERVO_MIN_DEG); delay(250);
  needle.detach();
  servoOn = false;
  needlePos = SERVO_MIN_DEG;
#endif
}

void wakeAnimation() {
  for (int i = 0; i < 3; i++) { digitalWrite(LED_PIN, HIGH); delay(80); digitalWrite(LED_PIN, LOW); delay(80); }
  digitalWrite(LED_PIN, HIGH);
  servoWiggle();

  screen = SCR_PET;
  lookX = 0; lookY = 0;

  forcedMood = M_YAWN;
  setMsg("*ziv*... Co? Kdo to se mnou trese?");
  drawScreen(true);

#if !TRICOLOR
  delay(700);
  forcedMood = M_SURPRISED;
  setMsg("!!! Uz te vidim!");
  drawScreen(false);
  delay(700);
#endif

  forcedMood = -1;
  excitedUntil = millis() + 8000;
  setMsg("Uaaa! Jsem vzhuru!");
  drawScreen(TRICOLOR ? true : false);

  digitalWrite(LED_PIN, LOW);
  partials = 0;
  dirty = false;
  lastDraw = millis();
}

void exitRest() {
  resting = false;
  WiFi.mode(WIFI_STA);
  WiFi.disconnect();
  lastMotion = millis();
  btnEvent = 0;
  wakeAnimation();
  lastMotion = millis();
  vibRef = vibEdges;
  lastShakeMsg = millis();
}

void restCycle() {
  sleepFor(REST_SCAN_MS);
  if (esp_sleep_get_wakeup_cause() == ESP_SLEEP_WAKEUP_GPIO) { exitRest(); return; }

  uint32_t before = totalUnique;
  WiFi.mode(WIFI_STA);
  int n = WiFi.scanNetworks(false, true, false, 110);
  if (n >= 0) processScan(n, false);
  WiFi.scanDelete();
  WiFi.mode(WIFI_OFF);
  digitalWrite(LED_PIN, LOW);
  ledOffAt = 0;
  if (seenDirty) saveSeen();

  if (totalUnique > before && millis() - restLastDraw > 600000) {
    drawScreen(true);
    display.hibernate();
    restLastDraw = millis();
  }
}

void checkMotion() {
#if USE_VIB_SENSOR
  uint32_t now = millis();
  if (now - vibWinAt < 500) return;
  uint32_t e = vibEdges, d = e - vibRef;
  vibRef = e;
  vibWinAt = now;
  if (d > 0) lastMotion = now;
  if (d >= SHAKE_EDGES && now - lastShakeMsg > 10000) {
    lastShakeMsg = now;
    excitedUntil = now + 3000;
    setMsg("Hej! Netres se mnou!");
    lastDraw = 0;
  }
  if (screen != SCR_TRACK && now - lastMotion > IDLE_MS) enterRest();
#endif
}

void loop() {
  if (resting) { restCycle(); return; }
  handleButton();
  checkMotion();
  if (resting) return;
  pollScan();
  servoTick();

  uint32_t now = millis();
  if (ledOffAt && now >= ledOffAt) { digitalWrite(LED_PIN, LOW); ledOffAt = 0; }
  if (seenDirty && now - lastSave > 30000) saveSeen();

#if TRICOLOR
  uint32_t minInterval = (screen == SCR_TRACK) ? (USE_SERVO ? 120000 : 20000) : 60000;
  uint32_t idleRefresh = 120000;
#else
  uint32_t minInterval = (screen == SCR_TRACK) ? (USE_SERVO ? 3000 : 700) : (screen == SCR_PET ? 3000 : 2000);
  uint32_t idleRefresh = 30000;
#endif
  if (screen == SCR_PET && currentMood() != lastDrawnMood) { dirty = true; if (TRICOLOR && currentMood() == M_EXCITED) minInterval = 15000; }
  if (now - lastDraw > idleRefresh) dirty = true;

  if (dirty && now - lastDraw >= minInterval) {
    bool full = (++partials >= 60);
    if (full) partials = 0;
    drawScreen(full);
    dirty = false;
    lastDraw = millis();
  }
  delay(5);
}
