#include <Arduino.h>
#include <ArduinoOTA.h>
#include <ArduinoJson.h>
#include <ESPmDNS.h>
#include <WiFi.h>

#if __has_include("codex_status_config.h")
#include "codex_status_config.h"
#else
#include "config.example.h"
#endif

#define LGFX_USE_V1
#include <LovyanGFX.hpp>

#include <cstring>

namespace {

constexpr int SCREEN_W = 320;
constexpr int SCREEN_H = 240;
constexpr int TILE_W = 160;
constexpr int TILE_H = 120;
constexpr size_t MAX_SUBSCRIPTIONS = 3;
constexpr size_t MAX_QUOTA_WINDOWS = 3;
constexpr size_t MAX_HTTP_BYTES = 3072;
constexpr size_t MAX_JSON_BYTES = 2048;
constexpr uint32_t REQUEST_TIMEOUT_MS = 800;
constexpr uint32_t SLEEP_WAKE_MS = 10000;
constexpr uint32_t DONE_VISIBLE_MS = DONE_VISIBLE_SECONDS * 1000UL;
constexpr uint32_t STALE_AFTER_MS = SESSION_STALE_MINUTES * 60UL * 1000UL;

class CydDisplay : public lgfx::LGFX_Device {
#if defined(CYD_ST7789)
  lgfx::Panel_ST7789 panel_;
#elif defined(CYD_ILI9341)
  lgfx::Panel_ILI9341 panel_;
#else
#error "Select cyd-st7789 or cyd-ili9341"
#endif
  lgfx::Bus_SPI bus_;
  lgfx::Light_PWM light_;
  lgfx::Touch_XPT2046 touch_;

 public:
  CydDisplay() {
    {
      auto cfg = bus_.config();
      cfg.spi_host = SPI2_HOST;
      cfg.spi_mode = TFT_SPI_MODE;
      cfg.freq_write = 40000000;
      cfg.freq_read = 16000000;
      cfg.spi_3wire = false;
      cfg.use_lock = true;
      cfg.dma_channel = 1;
      cfg.pin_sclk = 14;
      cfg.pin_mosi = 13;
      cfg.pin_miso = 12;
      cfg.pin_dc = 2;
      bus_.config(cfg);
      panel_.setBus(&bus_);
    }
    {
      auto cfg = panel_.config();
      cfg.pin_cs = 15;
      cfg.pin_rst = -1;
      cfg.pin_busy = -1;
      cfg.memory_width = 240;
      cfg.memory_height = 320;
      cfg.panel_width = 240;
      cfg.panel_height = 320;
      cfg.offset_x = 0;
      cfg.offset_y = 0;
      cfg.offset_rotation = 0;
      cfg.readable = true;
      cfg.invert = TFT_INVERT;
      cfg.rgb_order = TFT_RGB_ORDER;
      cfg.bus_shared = false;
      panel_.config(cfg);
    }
    {
      auto cfg = light_.config();
      cfg.pin_bl = 21;
      cfg.invert = false;
      cfg.freq = 44100;
      cfg.pwm_channel = 7;
      light_.config(cfg);
      panel_.setLight(&light_);
    }
    {
      auto cfg = touch_.config();
      cfg.x_min = TOUCH_X_MIN;
      cfg.x_max = TOUCH_X_MAX;
      cfg.y_min = TOUCH_Y_MIN;
      cfg.y_max = TOUCH_Y_MAX;
      cfg.pin_int = 36;
      cfg.bus_shared = false;
      cfg.offset_rotation = TOUCH_ROTATION_OFFSET;
      cfg.spi_host = SPI3_HOST;
      cfg.freq = 1000000;
      cfg.pin_sclk = 25;
      cfg.pin_mosi = 32;
      cfg.pin_miso = 39;
      cfg.pin_cs = 33;
      touch_.config(cfg);
      panel_.setTouch(&touch_);
    }
    setPanel(&panel_);
  }
};

struct Tile {
  char id[65]{};
  char source[9]{};
  char project[25]{};
  char state[11]{};
  uint32_t updated{};
  bool acknowledged{};
};

struct TileRect {
  int x;
  int y;
  int w;
  int h;
};

struct QuotaWindow {
  char label[9]{};
  uint8_t used{};
  uint16_t minutes{};
};

struct Quota {
  char source[9]{};
  QuotaWindow windows[MAX_QUOTA_WINDOWS]{};
  uint8_t count{};
  uint32_t updated{};
};

CydDisplay lcd;
Tile tiles[4];
Quota quotas[MAX_SUBSCRIPTIONS];
size_t tileCount = 0;
size_t quotaCount = 0;
int detailTile = -1;
bool wifiOnline = false;
bool servicesOnline = false;
bool otaOnline = false;
bool mdnsOnline = false;
bool backlightOn = true;
bool emptyWakeActive = false;
WiFiServer eventServer(EVENT_PORT);
WiFiClient eventClient;
String requestBuffer;
uint32_t requestStarted = 0;
uint32_t lastWifiAttempt = 0;
uint32_t lastPaint = 0;
uint32_t lastStaleCheck = 0;
uint32_t emptyWakeStarted = 0;

bool touchWasDown = false;
bool longPressFired = false;
int pressedTile = -1;
uint32_t touchStarted = 0;
uint32_t lastTouchDebug = 0;

void copyText(char* target, size_t size, const char* value) {
  if (!value) value = "";
  std::strncpy(target, value, size - 1);
  target[size - 1] = '\0';
}

bool validText(const char* value, size_t maximum, bool allowEmpty = false) {
  if (!value) return false;
  size_t length = std::strlen(value);
  if ((!allowEmpty && !length) || length > maximum) return false;
  for (size_t index = 0; index < length; ++index) {
    if (static_cast<unsigned char>(value[index]) < 32) return false;
  }
  return true;
}

bool isSource(const char* source) {
  return std::strcmp(source, "codex") == 0 || std::strcmp(source, "claude") == 0;
}

int findQuotaIndex(const char* source) {
  for (size_t index = 0; index < quotaCount; ++index) {
    if (std::strcmp(quotas[index].source, source) == 0) return static_cast<int>(index);
  }
  return -1;
}

const Quota* findQuota(const char* source) {
  int index = findQuotaIndex(source);
  return index < 0 ? nullptr : &quotas[index];
}

const char* subscriptionName(const char* source) {
  if (std::strcmp(source, "codex") == 0) return "CHATGPT";
  if (std::strcmp(source, "claude") == 0) return "CLAUDE";
  return source;
}

bool isState(const char* state) {
  static const char* states[] = {"idle", "working", "attention", "done", "error", "offline"};
  for (const char* allowed : states) {
    if (std::strcmp(state, allowed) == 0) return true;
  }
  return false;
}

uint16_t stateColor(const Tile& tile) {
  if (std::strcmp(tile.state, "working") == 0) return lcd.color565(0, 74, 112);
  if (std::strcmp(tile.state, "attention") == 0) return lcd.color565(185, 105, 0);
  if (std::strcmp(tile.state, "done") == 0) return lcd.color565(0, 105, 52);
  if (std::strcmp(tile.state, "error") == 0) return lcd.color565(145, 20, 25);
  if (std::strcmp(tile.state, "idle") == 0) return lcd.color565(50, 55, 60);
  return lcd.color565(25, 28, 30);
}

String clipped(const char* value, size_t length) {
  String text(value);
  if (text.length() > length) text = text.substring(0, length - 1) + "~";
  return text;
}

String ageText(uint32_t updated) {
  uint32_t seconds = (millis() - updated) / 1000;
  if (seconds < 60) return String(seconds) + "s";
  if (seconds < 3600) return String(seconds / 60) + "m";
  if (seconds < 86400) return String(seconds / 3600) + "h";
  return String(seconds / 86400) + "d";
}

String ageText(const Tile& tile) { return ageText(tile.updated); }

String windowLabel(uint16_t minutes) {
  if (!minutes) return "?";
  if (minutes % 10080 == 0) return String(minutes / 10080) + "w";
  if (minutes % 1440 == 0) return String(minutes / 1440) + "d";
  if (minutes % 60 == 0) return String(minutes / 60) + "h";
  return String(minutes) + "m";
}

TileRect adaptiveRect(size_t count, int index, int top, int height) {
  int halfHeight = height / 2;
  if (count <= 1) return {0, top, SCREEN_W, height};
  if (count == 2) return {index * TILE_W, top, TILE_W, height};
  if (count == 3) {
    if (index == 0) return {0, top, SCREEN_W, halfHeight};
    return {(index - 1) * TILE_W, top + halfHeight, TILE_W, height - halfHeight};
  }
  return {(index % 2) * TILE_W, top + (index / 2) * halfHeight, TILE_W, halfHeight};
}

TileRect tileRect(int index) { return adaptiveRect(tileCount, index, 0, SCREEN_H); }

uint16_t quotaColor(uint8_t used) {
  if (used >= 85) return lcd.color565(240, 55, 45);
  if (used >= 60) return lcd.color565(245, 170, 25);
  return lcd.color565(50, 220, 130);
}

void drawQuotaBars(const TileRect& area, const Quota* quota, uint16_t background, int bottom) {
  if (!quota || !quota->count) return;
  const int rowHeight = 10;
  const int start = bottom - quota->count * rowHeight;
  const int trackX = area.x + 31;
  const int trackW = area.w - 67;
  lcd.setTextSize(1);
  for (uint8_t index = 0; index < quota->count; ++index) {
    const QuotaWindow& window = quota->windows[index];
    int y = start + index * rowHeight;
    String label = *window.label ? window.label : windowLabel(window.minutes);
    lcd.setTextColor(TFT_WHITE, background);
    lcd.setTextDatum(ML_DATUM);
    lcd.drawString(label, area.x + 5, y + 4);
    lcd.fillRect(trackX, y + 1, trackW, 6, lcd.color565(28, 32, 35));
    lcd.fillRect(trackX, y + 1, trackW * window.used / 100, 6, quotaColor(window.used));
    lcd.drawRect(trackX, y + 1, trackW, 6, lcd.color565(190, 195, 200));
    lcd.setTextDatum(MR_DATUM);
    lcd.drawString(String(window.used) + "%", area.x + area.w - 5, y + 4);
  }
}

void drawFace(int x, int y, int radius, const Tile& tile) {
  const uint16_t color = TFT_WHITE;
  lcd.drawCircle(x, y, radius, color);
  const int eyeX = radius / 3;
  const int eyeY = radius / 4;
  if (std::strcmp(tile.state, "error") == 0) {
    for (int side : {-1, 1}) {
      int ex = x + side * eyeX;
      lcd.drawLine(ex - 3, y - eyeY - 3, ex + 3, y - eyeY + 3, color);
      lcd.drawLine(ex + 3, y - eyeY - 3, ex - 3, y - eyeY + 3, color);
    }
  } else if (std::strcmp(tile.state, "offline") == 0) {
    lcd.drawLine(x - eyeX - 3, y - eyeY, x - eyeX + 3, y - eyeY, color);
    lcd.drawLine(x + eyeX - 3, y - eyeY, x + eyeX + 3, y - eyeY, color);
  } else {
    lcd.fillCircle(x - eyeX, y - eyeY, radius > 20 ? 3 : 2, color);
    lcd.fillCircle(x + eyeX, y - eyeY, radius > 20 ? 3 : 2, color);
  }

  int mouthY = y + radius / 3;
  if (std::strcmp(tile.state, "done") == 0) {
    lcd.drawLine(x - radius / 3, mouthY - 2, x, mouthY + 4, color);
    lcd.drawLine(x, mouthY + 4, x + radius / 3, mouthY - 2, color);
  } else if (std::strcmp(tile.state, "attention") == 0) {
    lcd.drawCircle(x, mouthY, radius > 20 ? 5 : 3, color);
  } else if (std::strcmp(tile.state, "error") == 0) {
    lcd.drawLine(x - radius / 3, mouthY + 3, x, mouthY - 3, color);
    lcd.drawLine(x, mouthY - 3, x + radius / 3, mouthY + 3, color);
  } else {
    lcd.drawLine(x - radius / 3, mouthY, x + radius / 3, mouthY, color);
  }
}

void drawTile(int index) {
  TileRect area = tileRect(index);
  const Tile& tile = tiles[index];
  uint16_t background = stateColor(tile);
  bool tall = area.h > TILE_H;
  bool large = tall && area.w > TILE_W;
  lcd.fillRect(area.x, area.y, area.w, area.h, background);
  lcd.drawRect(area.x, area.y, area.w, area.h, TFT_LIGHTGREY);
  lcd.setTextColor(TFT_WHITE, background);
  lcd.setTextDatum(TL_DATUM);
  lcd.setTextSize(1);
  String source = tile.source;
  source.toUpperCase();
  lcd.drawString(source, area.x + 7, area.y + 6);
  lcd.setTextDatum(TR_DATUM);
  lcd.drawString(clipped(tile.id, area.w > TILE_W ? 16 : 8), area.x + area.w - 7, area.y + 6);
  lcd.setTextDatum(TL_DATUM);
  lcd.setTextSize(large ? 3 : 2);
  lcd.drawString(clipped(tile.project, area.w > TILE_W ? 18 : 12), area.x + 7, area.y + 22);
  const Quota* quota = findQuota(tile.source);
  uint8_t windowCount = quota ? quota->count : 0;
  drawFace(area.x + area.w / 2, area.y + (tall ? 105 : windowCount >= 3 ? 56 : 61),
           tall ? (large ? 34 : 27) : windowCount >= 3 ? 12 : 14, tile);
  drawQuotaBars(area, quota, background, area.y + area.h - 21);
  lcd.setTextSize(1);
  lcd.setTextDatum(BL_DATUM);
  String state = tile.state;
  state.toUpperCase();
  if (tile.acknowledged) state += " ACK";
  lcd.drawString(state, area.x + 7, area.y + area.h - 7);
  lcd.setTextDatum(BR_DATUM);
  lcd.drawString(ageText(tile), area.x + area.w - 7, area.y + area.h - 7);
}

void drawNetworkBanner() {
  if (MOCK_MODE || wifiOnline || !tileCount) return;
  uint16_t color = lcd.color565(55, 25, 25);
  lcd.fillRect(0, SCREEN_H - 16, SCREEN_W, 16, color);
  lcd.setTextColor(TFT_WHITE, color);
  lcd.setTextDatum(MC_DATUM);
  lcd.setTextSize(1);
  lcd.drawString("WI-FI OFFLINE", SCREEN_W / 2, SCREEN_H - 8);
}

void drawEmptyWakeScreen() {
  lcd.fillScreen(TFT_BLACK);
  lcd.setTextColor(TFT_WHITE, TFT_BLACK);
  lcd.setTextDatum(TC_DATUM);
  lcd.setTextSize(2);
  lcd.drawString("NO ACTIVE SESSIONS", SCREEN_W / 2, 3);
  lcd.setTextSize(1);
  String network = wifiOnline ? String(DEVICE_HOSTNAME) + ".local  " + WiFi.localIP().toString()
                              : "WI-FI OFFLINE";
  lcd.drawString(network, SCREEN_W / 2, 22);

  if (!quotaCount) {
    lcd.setTextDatum(MC_DATUM);
    lcd.setTextSize(2);
    lcd.drawString("NO USAGE DATA YET", SCREEN_W / 2, 128);
    return;
  }

  for (size_t index = 0; index < quotaCount; ++index) {
    const Quota& quota = quotas[index];
    TileRect area = adaptiveRect(quotaCount, static_cast<int>(index), 34, SCREEN_H - 34);
    uint16_t background = std::strcmp(quota.source, "claude") == 0 ? lcd.color565(72, 42, 28)
                                                                   : lcd.color565(20, 52, 68);
    lcd.fillRect(area.x, area.y, area.w, area.h, background);
    lcd.drawRect(area.x, area.y, area.w, area.h, TFT_DARKGREY);
    bool tall = area.h > 150;
    lcd.setTextColor(TFT_WHITE, background);
    lcd.setTextDatum(TL_DATUM);
    lcd.setTextSize(tall ? 2 : 1);
    lcd.drawString(subscriptionName(quota.source), area.x + 7, area.y + 6);
    lcd.setTextSize(1);
    lcd.drawString(String("updated ") + ageText(quota.updated) + " ago", area.x + 7,
                   area.y + (tall ? 27 : 18));

    int headerHeight = tall ? 43 : 31;
    int rowHeight = (area.h - headerHeight - 5) / quota.count;
    for (uint8_t windowIndex = 0; windowIndex < quota.count; ++windowIndex) {
      const QuotaWindow& window = quota.windows[windowIndex];
      int rowY = area.y + headerHeight + rowHeight * windowIndex;
      bool roomy = rowHeight >= 34;
      lcd.setTextSize(roomy ? 2 : 1);
      lcd.setTextDatum(TL_DATUM);
      String label = *window.label ? window.label : windowLabel(window.minutes);
      lcd.drawString(label, area.x + 7, rowY);
      lcd.setTextDatum(TR_DATUM);
      lcd.drawString(String(window.used) + "%", area.x + area.w - 7, rowY);
      int trackY = rowY + (roomy ? 20 : 11);
      int trackHeight = roomy ? 10 : 6;
      int trackWidth = area.w - 14;
      lcd.fillRect(area.x + 7, trackY, trackWidth, trackHeight, lcd.color565(28, 32, 35));
      lcd.fillRect(area.x + 7, trackY, trackWidth * window.used / 100, trackHeight,
                   quotaColor(window.used));
      lcd.drawRect(area.x + 7, trackY, trackWidth, trackHeight, TFT_LIGHTGREY);
    }
  }
}

void updateBacklight() {
  bool shouldBeOn = MOCK_MODE || tileCount > 0 || emptyWakeActive;
  if (shouldBeOn == backlightOn) return;
  backlightOn = shouldBeOn;
  lcd.setBrightness(backlightOn ? DISPLAY_BRIGHTNESS : 0);
  Serial.println(backlightOn ? "display awake" : "display sleeping (no sessions)");
}

void render() {
  lcd.startWrite();
  if (detailTile >= 0 && detailTile < static_cast<int>(tileCount)) {
    const Tile& tile = tiles[detailTile];
    uint16_t background = stateColor(tile);
    lcd.fillScreen(background);
    lcd.setTextColor(TFT_WHITE, background);
    lcd.setTextDatum(TC_DATUM);
    lcd.setTextSize(1);
    String source = tile.source;
    source.toUpperCase();
    lcd.drawString(source + "  " + clipped(tile.id, 16), SCREEN_W / 2, 10);
    lcd.setTextSize(3);
    lcd.drawString(clipped(tile.project, 18), SCREEN_W / 2, 28);
    drawFace(SCREEN_W / 2, 108, 34, tile);
    lcd.setTextSize(2);
    String state = tile.state;
    state.toUpperCase();
    if (tile.acknowledged) state += " ACK";
    lcd.drawString(state, SCREEN_W / 2, 153);
    lcd.setTextSize(1);
    lcd.drawString(String("updated ") + ageText(tile) + " ago", SCREEN_W / 2, 174);
    lcd.drawString(std::strcmp(tile.state, "attention") == 0 && !tile.acknowledged
                       ? "hold to acknowledge - tap to return"
                       : "tap to return",
                   SCREEN_W / 2, 188);
    drawQuotaBars({0, 0, SCREEN_W, SCREEN_H}, findQuota(tile.source), background, SCREEN_H - 5);
  } else {
    detailTile = -1;
    if (emptyWakeActive && !tileCount) {
      drawEmptyWakeScreen();
    } else {
      lcd.fillScreen(TFT_BLACK);
      for (size_t index = 0; index < tileCount; ++index) drawTile(index);
    }
  }
  drawNetworkBanner();
  lcd.endWrite();
  updateBacklight();
  lastPaint = millis();
}

void drawAges() {
  if (!tileCount) {
    lastPaint = millis();
    return;
  }
  lcd.startWrite();
  if (detailTile >= 0 && detailTile < static_cast<int>(tileCount)) {
    const Tile& tile = tiles[detailTile];
    uint16_t background = stateColor(tile);
    lcd.fillRect(55, 169, 210, 15, background);
    lcd.setTextColor(TFT_WHITE, background);
    lcd.setTextDatum(TC_DATUM);
    lcd.setTextSize(1);
    lcd.drawString(String("updated ") + ageText(tile) + " ago", SCREEN_W / 2, 174);
  } else {
    for (size_t index = 0; index < tileCount; ++index) {
      TileRect area = tileRect(index);
      if (!wifiOnline && area.y + area.h > SCREEN_H - 16) continue;
      uint16_t background = stateColor(tiles[index]);
      lcd.fillRect(area.x + area.w - 39, area.y + area.h - 17, 34, 14, background);
      lcd.setTextColor(TFT_WHITE, background);
      lcd.setTextDatum(BR_DATUM);
      lcd.setTextSize(1);
      lcd.drawString(ageText(tiles[index]), area.x + area.w - 7, area.y + area.h - 7);
    }
  }
  lcd.endWrite();
  lastPaint = millis();
}

bool constantTimeEquals(const String& supplied, const char* expected) {
  size_t expectedLength = std::strlen(expected);
  size_t suppliedLength = supplied.length();
  size_t maximum = suppliedLength > expectedLength ? suppliedLength : expectedLength;
  uint32_t difference = suppliedLength ^ expectedLength;
  for (size_t index = 0; index < maximum; ++index) {
    unsigned char left = index < suppliedLength ? supplied[index] : 0;
    unsigned char right = index < expectedLength ? expected[index] : 0;
    difference |= left ^ right;
  }
  return difference == 0;
}

String headerValue(const String& request, const char* wanted, int headerEnd) {
  int lineStart = request.indexOf("\r\n") + 2;
  while (lineStart > 1 && lineStart < headerEnd) {
    int lineEnd = request.indexOf("\r\n", lineStart);
    if (lineEnd < 0 || lineEnd > headerEnd) break;
    int colon = request.indexOf(':', lineStart);
    if (colon > lineStart && colon < lineEnd) {
      String name = request.substring(lineStart, colon);
      if (name.equalsIgnoreCase(wanted)) {
        String value = request.substring(colon + 1, lineEnd);
        value.trim();
        return value;
      }
    }
    lineStart = lineEnd + 2;
  }
  return "";
}

void sendResponse(int code, const char* reason) {
  if (!eventClient) return;
  eventClient.print(F("HTTP/1.1 "));
  eventClient.print(code);
  eventClient.print(' ');
  eventClient.print(reason);
  eventClient.print(F("\r\nContent-Type: application/json\r\nContent-Length: 2\r\nConnection: close\r\n\r\n{}"));
  eventClient.flush();
  eventClient.stop();
  requestBuffer = "";
}

bool applyLimits(JsonVariantConst variant, const char* source, bool& changed, bool& supplied) {
  changed = false;
  supplied = false;
  if (variant.isNull()) return true;
  if (!variant.is<JsonArrayConst>()) return false;
  JsonArrayConst limits = variant.as<JsonArrayConst>();
  if (limits.size() > MAX_QUOTA_WINDOWS) return false;
  supplied = true;
  Quota next{};
  copyText(next.source, sizeof(next.source), source);
  next.updated = millis();
  for (JsonObjectConst item : limits) {
    const char* label = item["label"] | "";
    JsonVariantConst usedValue = item["used"];
    JsonVariantConst minutesValue = item["minutes"];
    if (!validText(label, 8, true) || !usedValue.is<int>() ||
        (!minutesValue.isNull() && !minutesValue.is<int>()))
      return false;
    int used = usedValue.as<int>();
    int minutes = minutesValue | 0;
    if (used < 0 || used > 100 || minutes < 0 || minutes > 65535) return false;
    QuotaWindow& window = next.windows[next.count++];
    copyText(window.label, sizeof(window.label), label);
    window.used = static_cast<uint8_t>(used);
    window.minutes = static_cast<uint16_t>(minutes);
  }
  int existing = findQuotaIndex(source);
  if (!next.count) {
    if (existing < 0) return true;
    for (size_t index = existing; index + 1 < quotaCount; ++index) quotas[index] = quotas[index + 1];
    quotas[--quotaCount] = Quota{};
    changed = true;
    return true;
  }

  changed = existing < 0 || quotas[existing].count != next.count;
  for (uint8_t window = 0; !changed && window < next.count; ++window) {
    changed = std::strcmp(quotas[existing].windows[window].label, next.windows[window].label) != 0 ||
              quotas[existing].windows[window].used != next.windows[window].used ||
              quotas[existing].windows[window].minutes != next.windows[window].minutes;
  }
  size_t keep = existing >= 0 ? static_cast<size_t>(existing)
                              : quotaCount < MAX_SUBSCRIPTIONS ? quotaCount : MAX_SUBSCRIPTIONS - 1;
  for (size_t index = keep; index > 0; --index) quotas[index] = quotas[index - 1];
  quotas[0] = next;
  if (existing < 0 && quotaCount < MAX_SUBSCRIPTIONS) ++quotaCount;
  return true;
}

int findTile(const char* source, const char* id) {
  for (size_t index = 0; index < tileCount; ++index) {
    if (std::strcmp(tiles[index].source, source) == 0 && std::strcmp(tiles[index].id, id) == 0)
      return static_cast<int>(index);
  }
  return -1;
}

bool removeTile(const char* source, const char* id) {
  int existing = findTile(source, id);
  if (existing < 0) return false;
  char detailSource[9]{};
  char detailId[65]{};
  if (detailTile >= 0 && detailTile < static_cast<int>(tileCount)) {
    copyText(detailSource, sizeof(detailSource), tiles[detailTile].source);
    copyText(detailId, sizeof(detailId), tiles[detailTile].id);
  }
  for (size_t index = existing; index + 1 < tileCount; ++index) tiles[index] = tiles[index + 1];
  tiles[--tileCount] = Tile{};
  if (!tileCount) emptyWakeActive = false;
  detailTile = *detailId ? findTile(detailSource, detailId) : -1;
  pressedTile = -1;
  return true;
}

void updateTile(const char* source, const char* id, const char* project, const char* state) {
  emptyWakeActive = false;
  char detailSource[9]{};
  char detailId[65]{};
  if (detailTile >= 0 && detailTile < static_cast<int>(tileCount)) {
    copyText(detailSource, sizeof(detailSource), tiles[detailTile].source);
    copyText(detailId, sizeof(detailId), tiles[detailTile].id);
  }

  int existing = findTile(source, id);
  bool acknowledged = existing >= 0 && tiles[existing].acknowledged &&
                      std::strcmp(tiles[existing].state, "attention") == 0 &&
                      std::strcmp(state, "attention") == 0;
  if (existing >= 0) {
    for (size_t index = existing; index + 1 < tileCount; ++index) tiles[index] = tiles[index + 1];
    --tileCount;
  }
  size_t keep = tileCount < 4 ? tileCount : 3;
  for (size_t index = keep; index > 0; --index) tiles[index] = tiles[index - 1];
  if (tileCount < 4) ++tileCount;
  Tile& tile = tiles[0];
  tile = Tile{};
  copyText(tile.source, sizeof(tile.source), source);
  copyText(tile.id, sizeof(tile.id), id);
  copyText(tile.project, sizeof(tile.project), project);
  copyText(tile.state, sizeof(tile.state), state);
  tile.updated = millis();
  tile.acknowledged = acknowledged;

  detailTile = *detailId ? findTile(detailSource, detailId) : -1;
}

bool acceptEvent(const String& body) {
  if (body.length() > MAX_JSON_BYTES) return false;
  JsonDocument document;
  if (deserializeJson(document, body)) return false;
  JsonObjectConst root = document.as<JsonObjectConst>();
  if (root.isNull()) return false;
  const char* source = root["source"] | "";
  if (!isSource(source)) return false;

  JsonVariantConst removeValue = root["remove"];
  if (!removeValue.isNull() && !removeValue.is<bool>()) return false;
  bool removing = removeValue | false;
  JsonVariantConst stateValue = root["state"];
  bool hasState = stateValue.is<const char*>();
  if (!stateValue.isNull() && !hasState) return false;
  const char* id = root["id"] | "";
  const char* project = root["project"] | "";
  const char* state = root["state"] | "";
  uint32_t updated = root["updated"] | 0UL;
  if (removing) {
    if (hasState || !validText(id, 64) || !updated) return false;
    bool removed = removeTile(source, id);
    Serial.printf("remove %s %.12s%s\n", source, id, removed ? "" : " (not present)");
    if (removed) render();
    return true;
  }
  if (hasState && (!validText(id, 64) || !validText(project, 24) || !isState(state) || !updated)) return false;

  bool quotaChanged = false;
  bool quotaSupplied = false;
  if (!applyLimits(root["limits"], source, quotaChanged, quotaSupplied)) return false;
  if (!hasState) {
    if (!quotaSupplied) return false;
    if (quotaChanged || (!tileCount && emptyWakeActive)) render();
    Serial.printf("%s limits updated\n", source);
    return true;
  }

  updateTile(source, id, project, state);
  Serial.printf("event %s %.12s %s %s\n", source, id, project, state);
  render();
  return true;
}

void finishRequestIfComplete() {
  int headerEnd = requestBuffer.indexOf("\r\n\r\n");
  if (headerEnd < 0) return;
  if (!requestBuffer.startsWith("POST /event HTTP/1.")) {
    sendResponse(404, "Not Found");
    return;
  }
  String lengthText = headerValue(requestBuffer, "Content-Length", headerEnd);
  if (!lengthText.length()) {
    sendResponse(411, "Length Required");
    return;
  }
  for (size_t index = 0; index < lengthText.length(); ++index) {
    if (!isDigit(lengthText[index])) {
      sendResponse(400, "Bad Request");
      return;
    }
  }
  long contentLength = lengthText.toInt();
  if (contentLength <= 0 || contentLength > static_cast<long>(MAX_JSON_BYTES)) {
    sendResponse(413, "Payload Too Large");
    return;
  }
  size_t bodyAt = headerEnd + 4;
  if (requestBuffer.length() < bodyAt + static_cast<size_t>(contentLength)) return;
  String expected = "Bearer ";
  expected += EVENT_TOKEN;
  if (!EVENT_TOKEN[0] || !constantTimeEquals(headerValue(requestBuffer, "Authorization", headerEnd), expected.c_str())) {
    sendResponse(401, "Unauthorized");
    return;
  }
  String body = requestBuffer.substring(bodyAt, bodyAt + contentLength);
  bool accepted = acceptEvent(body);
  sendResponse(accepted ? 200 : 400, accepted ? "OK" : "Bad Request");
}

void serviceEvents() {
  if (!servicesOnline) return;
  if (!eventClient || !eventClient.connected()) {
    eventClient.stop();
    eventClient = eventServer.available();
    if (eventClient) {
      eventClient.setNoDelay(true);
      requestBuffer = "";
      requestBuffer.reserve(MAX_HTTP_BYTES);
      requestStarted = millis();
    }
  }
  if (!eventClient) return;
  int budget = 256;
  while (budget-- > 0 && eventClient.available()) {
    if (requestBuffer.length() >= MAX_HTTP_BYTES) {
      sendResponse(413, "Payload Too Large");
      return;
    }
    requestBuffer += static_cast<char>(eventClient.read());
  }
  finishRequestIfComplete();
  if (eventClient && millis() - requestStarted > REQUEST_TIMEOUT_MS) sendResponse(408, "Request Timeout");
}

void startOta() {
  if (otaOnline || !OTA_PASSWORD[0]) return;
  ArduinoOTA.setHostname(DEVICE_HOSTNAME);
  ArduinoOTA.setPassword(OTA_PASSWORD);
  ArduinoOTA.setMdnsEnabled(false);
  ArduinoOTA.onStart([]() {
    eventClient.stop();
    lcd.setBrightness(DISPLAY_BRIGHTNESS);
    backlightOn = true;
    lcd.startWrite();
    lcd.fillScreen(TFT_BLACK);
    lcd.setTextColor(TFT_WHITE, TFT_BLACK);
    lcd.setTextDatum(MC_DATUM);
    lcd.setTextSize(2);
    lcd.drawString("UPDATING FIRMWARE", SCREEN_W / 2, SCREEN_H / 2);
    lcd.endWrite();
    Serial.println("OTA update started");
  });
  ArduinoOTA.onEnd([]() { Serial.println("OTA update complete; rebooting"); });
  ArduinoOTA.onError([](ota_error_t error) {
    Serial.printf("OTA error: %u\n", static_cast<unsigned>(error));
    render();
  });
  ArduinoOTA.begin();
  if (mdnsOnline) MDNS.enableArduino(3232, true);
  otaOnline = true;
  Serial.print("OTA ready: ");
  Serial.print(DEVICE_HOSTNAME);
  Serial.println(".local:3232");
}

void startServices() {
  if (servicesOnline) return;
  eventServer.begin();
  eventServer.setNoDelay(true);
  servicesOnline = true;
  mdnsOnline = MDNS.begin(DEVICE_HOSTNAME);
  if (mdnsOnline) MDNS.addService("http", "tcp", EVENT_PORT);
  startOta();
  Serial.print("event receiver: http://");
  Serial.print(DEVICE_HOSTNAME);
  Serial.print(".local:");
  Serial.print(EVENT_PORT);
  Serial.println("/event");
}

void stopServices() {
  eventClient.stop();
  eventServer.end();
  servicesOnline = false;
  if (otaOnline) ArduinoOTA.end();
  otaOnline = false;
  if (mdnsOnline) MDNS.end();
  mdnsOnline = false;
}

void serviceWifi() {
  bool connected = WiFi.status() == WL_CONNECTED;
  if (connected && !wifiOnline) {
    wifiOnline = true;
    Serial.print("Wi-Fi connected: ");
    Serial.println(WiFi.localIP());
    startServices();
    render();
  } else if (!connected && wifiOnline) {
    stopServices();
    wifiOnline = false;
    Serial.println("Wi-Fi disconnected");
    render();
  }
  if (!connected && WIFI_SSID[0] && millis() - lastWifiAttempt >= 10000) {
    lastWifiAttempt = millis();
    Serial.println("Wi-Fi reconnecting");
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
  }
}

void removeExpiredTiles() {
  bool changed = false;
  for (size_t index = 0; index < tileCount;) {
    uint32_t retention = std::strcmp(tiles[index].state, "done") == 0 ? DONE_VISIBLE_MS : STALE_AFTER_MS;
    if (millis() - tiles[index].updated < retention) {
      ++index;
      continue;
    }
    char source[9]{};
    char id[65]{};
    copyText(source, sizeof(source), tiles[index].source);
    copyText(id, sizeof(id), tiles[index].id);
    Serial.printf("expire %s %.12s %s\n", source, id, tiles[index].state);
    changed |= removeTile(source, id);
  }
  if (changed) render();
}

int tileAt(int32_t x, int32_t y) {
  for (size_t index = 0; index < tileCount; ++index) {
    TileRect area = tileRect(index);
    if (x >= area.x && x < area.x + area.w && y >= area.y && y < area.y + area.h)
      return static_cast<int>(index);
  }
  return -1;
}

void handleTouch() {
  int32_t x = 0;
  int32_t y = 0;
  bool down = lcd.getTouch(&x, &y);
  uint32_t now = millis();
  if (TOUCH_DEBUG && down && now - lastTouchDebug >= 100) {
    lastTouchDebug = now;
    Serial.printf("touch x=%ld y=%ld\n", static_cast<long>(x), static_cast<long>(y));
  }
  if (!MOCK_MODE && !tileCount) {
    if (down && !touchWasDown) {
      touchWasDown = true;
      emptyWakeActive = true;
      emptyWakeStarted = now;
      Serial.println("touch wake (10 seconds)");
      render();
    } else if (!down) {
      touchWasDown = false;
    }
    return;
  }
  if (down && !touchWasDown) {
    touchWasDown = true;
    longPressFired = false;
    touchStarted = now;
    pressedTile = detailTile >= 0 ? detailTile : tileAt(x, y);
  } else if (down && touchWasDown && !longPressFired && now - touchStarted >= TOUCH_LONG_PRESS_MS &&
             pressedTile >= 0 && std::strcmp(tiles[pressedTile].state, "attention") == 0) {
    tiles[pressedTile].acknowledged = true;
    longPressFired = true;
    Serial.print("acknowledged locally: ");
    Serial.println(tiles[pressedTile].id);
    render();
  } else if (!down && touchWasDown) {
    touchWasDown = false;
    if (!longPressFired && pressedTile >= 0) {
      detailTile = detailTile >= 0 ? -1 : pressedTile;
      render();
    }
  }
}

void setMockTile(int index, const char* id, const char* source, const char* project, const char* state,
                 uint32_t age) {
  copyText(tiles[index].id, sizeof(tiles[index].id), id);
  copyText(tiles[index].source, sizeof(tiles[index].source), source);
  copyText(tiles[index].project, sizeof(tiles[index].project), project);
  copyText(tiles[index].state, sizeof(tiles[index].state), state);
  tiles[index].updated = millis() - age * 1000UL;
}

void loadMockData() {
  tileCount = 4;
  setMockTile(0, "thr-a1b2c3", "codex", "SessionSprites", "working", 3);
  setMockTile(1, "claude-d4e5", "claude", "web-client", "attention", 18);
  setMockTile(2, "thr-f6a7b8", "codex", "firmware", "done", 72);
  setMockTile(3, "claude-c9d0", "claude", "api-server", "error", 360);
  quotaCount = 2;
  copyText(quotas[0].source, sizeof(quotas[0].source), "codex");
  quotas[0].count = 3;
  quotas[0].updated = millis() - 45000;
  copyText(quotas[0].windows[0].label, sizeof(quotas[0].windows[0].label), "5h");
  quotas[0].windows[0].used = 38;
  quotas[0].windows[0].minutes = 300;
  copyText(quotas[0].windows[1].label, sizeof(quotas[0].windows[1].label), "1d");
  quotas[0].windows[1].used = 52;
  quotas[0].windows[1].minutes = 1440;
  copyText(quotas[0].windows[2].label, sizeof(quotas[0].windows[2].label), "1w");
  quotas[0].windows[2].used = 61;
  quotas[0].windows[2].minutes = 10080;
  copyText(quotas[1].source, sizeof(quotas[1].source), "claude");
  quotas[1].count = 2;
  quotas[1].updated = millis() - 120000;
  copyText(quotas[1].windows[0].label, sizeof(quotas[1].windows[0].label), "5h");
  quotas[1].windows[0].used = 24;
  quotas[1].windows[0].minutes = 300;
  copyText(quotas[1].windows[1].label, sizeof(quotas[1].windows[1].label), "7d");
  quotas[1].windows[1].used = 41;
  quotas[1].windows[1].minutes = 10080;
  wifiOnline = true;
}

}  // namespace

void setup() {
  Serial.begin(115200);
  delay(100);
  Serial.println("\nSessionSprites CYD boot (direct mode)");
#if defined(CYD_ST7789)
  Serial.println("display controller: ST7789");
#else
  Serial.println("display controller: ILI9341");
#endif
  Serial.print("display SPI mode: ");
  Serial.println(TFT_SPI_MODE);
  Serial.println("TFT 14/13/12 CS15 DC2 BL21; touch 25/32/39 CS33 IRQ36");

  lcd.init();
  lcd.setRotation(TFT_ROTATION);
  lcd.setBrightness(DISPLAY_BRIGHTNESS);
  lcd.fillScreen(TFT_BLACK);

  if (MOCK_MODE) {
    Serial.println("mock mode: four local tiles");
    loadMockData();
    render();
    return;
  }

  render();
  WiFi.mode(WIFI_STA);
  if (WIFI_SSID[0]) {
    Serial.print("connecting to Wi-Fi; direct receiver port ");
    Serial.println(EVENT_PORT);
    if (!EVENT_TOKEN[0]) Serial.println("WARNING: EVENT_TOKEN is empty; all events will be rejected");
    WiFi.begin(WIFI_SSID, WIFI_PASSWORD);
    lastWifiAttempt = millis();
  } else {
    Serial.println("WIFI_SSID is empty; copy include/config.example.h to include/codex_status_config.h and edit it");
  }
}

void loop() {
  handleTouch();
  if (!MOCK_MODE) {
    serviceWifi();
    if (otaOnline) ArduinoOTA.handle();
    serviceEvents();
  }

  uint32_t now = millis();
  if (emptyWakeActive && !tileCount && now - emptyWakeStarted >= SLEEP_WAKE_MS) {
    emptyWakeActive = false;
    render();
  }
  if (!MOCK_MODE && now - lastStaleCheck >= 1000) {
    lastStaleCheck = now;
    removeExpiredTiles();
  }
  if (now - lastPaint >= 1000) drawAges();
  delay(5);
}
