// DESK-01 | ESP32-2432S028R | portrait touchscreen
#include <Arduino.h>
#include <WiFi.h>
#include <HTTPClient.h>
#include <ArduinoJson.h>
#include <SPI.h>
#include <TFT_eSPI.h>
#include <XPT2046_Touchscreen.h>
#include <esp_http_client.h>
#include <sdkconfig.h>
#if defined(CONFIG_MBEDTLS_CERTIFICATE_BUNDLE) && CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include <esp_crt_bundle.h>
#define DESK_TLS_BUNDLE 1
#else
#define DESK_TLS_BUNDLE 0
#endif
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/task.h>
#include <cmath>
#include <cstring>
#include <ctime>
#include <initializer_list>
#include <type_traits>

// Copy Desk01Example.h to Desk01Local.h to configure this device.
#if __has_include("Desk01Local.h")
#include "Desk01Local.h"
#else
#include "Desk01Example.h"
#endif
constexpr char WIFI_NAME[] = DESK_WIFI_NAME;
constexpr char WIFI_PASSWORD[] = DESK_WIFI_PASSWORD;
constexpr char PC_HOST[] = DESK_PC_HOST;
constexpr int PC_PORT = DESK_PC_PORT;
constexpr int PORTRAIT_ROTATION = DESK_PORTRAIT_ROTATION;
static_assert(PORTRAIT_ROTATION == 0 || PORTRAIT_ROTATION == 2, "Use 0 or 2");

struct PcReading {
  int cpu = -1, gpu = -1, ram = -1, gpuTemp = -1;
  float ramUsed = -1, ramTotal = -1;
};

struct WeatherReading {
  float temperature = 0;
  int humidity = -1, code = -1;
  char sunrise[6] = "--:--";
  char sunset[6] = "--:--";
};

constexpr size_t STATUS_LENGTH = 40;

struct DeskSnapshot {
  PcReading pc;
  WeatherReading weather;
  bool pcOnline = false;
  bool hasWeather = false;
  bool freshWeather = false;
  char pcStatus[STATUS_LENGTH] = "Connecting to Wi-Fi";
  char weatherStatus[STATUS_LENGTH] = "Connecting to Wi-Fi";
  uint32_t pcRevision = 0, weatherRevision = 0;
};

constexpr uint32_t STATS_PERIOD = 5000;
constexpr uint32_t WEATHER_PERIOD = 10 * 60 * 1000;
constexpr uint32_t WEATHER_RETRY = 30 * 1000;
constexpr char FORECAST_URL[] =
    "https://api.open-meteo.com/v1/forecast?latitude=24.4539&longitude=54.3773"
    "&current=temperature_2m,relative_humidity_2m,weather_code"
    "&daily=sunrise,sunset&timezone=Asia%2FDubai&forecast_days=1";

class DeskNetwork {
  QueueHandle_t updates = nullptr;
  DeskSnapshot state;
  static_assert(std::is_trivially_copyable<DeskSnapshot>::value, "Queue needs plain data");

  static void worker(void* context) {
    static_cast<DeskNetwork*>(context)->run();
    vTaskDelete(nullptr);
  }

  void publish() {
    xQueueOverwrite(updates, &state);
  }

  bool numberIn(JsonVariantConst value, double low, double high) {
    if (!value.is<double>()) return false;
    double n = value.as<double>();
    return std::isfinite(n) && n >= low && n <= high;
  }

  int percent(JsonVariantConst value) {
    return numberIn(value, 0, 100) ? static_cast<int>(lround(value.as<double>())) : -1;
  }

  bool readStats(JsonVariantConst root, PcReading& result) {
    PcReading sample;
    sample.cpu = percent(root["cpu"]);
    sample.ram = percent(root["ram"]);
    if (sample.cpu < 0 || sample.ram < 0) return false;
    sample.gpu = percent(root["gpu"]["usage"]);
    auto temperature = root["gpu"]["temperature_c"];
    if (numberIn(temperature, 0, 150)) sample.gpuTemp = lround(temperature.as<double>());
    if (numberIn(root["ram_total_gb"], 0.001, 1000000) &&
        numberIn(root["ram_used_gb"], 0, root["ram_total_gb"].as<double>())) {
      sample.ramUsed = root["ram_used_gb"].as<float>();
      sample.ramTotal = root["ram_total_gb"].as<float>();
    }
    result = sample;
    return true;
  }

  void copyTime(JsonVariantConst value, char (&out)[6]) {
    const char* s = value.as<const char*>();
    if (!s) return;
    const char* sep = strchr(s, 'T');
    if (sep) s = sep + 1;
    if (strlen(s) < 5 || s[2] != ':') return;
    for (int n : {0, 1, 3, 4}) if (s[n] < '0' || s[n] > '9') return;
    if ((s[0]-'0')*10 + s[1]-'0' > 23 || (s[3]-'0')*10 + s[4]-'0' > 59) return;
    memcpy(out, s, 5);
    out[5] = '\0';
  }

  bool readWeather(JsonVariantConst root, bool openMeteo, WeatherReading& result) {
    JsonVariantConst values = openMeteo ? root["current"] : root;
    auto temp = values[openMeteo ? "temperature_2m" : "temperature"];
    auto humidity = values[openMeteo ? "relative_humidity_2m" : "humidity"];
    JsonVariantConst code = values["weather_code"];
    if (code.isNull()) code = values["code"];  // Earlier Flask server
    if (!numberIn(temp, -100, 80) || percent(humidity) < 0 || !numberIn(code, 0, 99))
      return false;

    WeatherReading sample;
    sample.temperature = temp.as<float>();
    sample.humidity = percent(humidity);
    sample.code = code.as<int>();
    if (openMeteo) {
      copyTime(root["daily"]["sunrise"][0], sample.sunrise);
      copyTime(root["daily"]["sunset"][0], sample.sunset);
    } else {
      copyTime(root["sunrise"], sample.sunrise);
      copyTime(root["sunset"], sample.sunset);
    }
    result = sample;
    return true;
  }

  // Fetch a small JSON response from the configured Windows PC on the local network.
  bool pcJson(const char* path, uint16_t timeout, JsonDocument& doc,
              char (&status)[STATUS_LENGTH]) {
    if (!PC_HOST[0]) {
      snprintf(status, sizeof status, "Set PC_HOST in the sketch");
      return false;
    }
    WiFiClient client;
    HTTPClient http;
    http.useHTTP10(true);  // getStream() then supplies plain JSON, without chunk headers.
    http.setConnectTimeout(2000);
    http.setTimeout(timeout);
    String url = String("http://") + PC_HOST + ":" + String(PC_PORT) + path;
    if (!http.begin(client, url)) {
      snprintf(status, sizeof status, "Check the PC address");
      return false;
    }
    int code = http.GET();
    bool ok = false;
    if (code == HTTP_CODE_OK) {
      auto error = deserializeJson(doc, http.getStream());
      ok = !error;
      if (!ok) {
        snprintf(status, sizeof status, "Invalid JSON from %s", path);
        Serial.printf("%s JSON: %s\n", path, error.c_str());
      }
    } else if (code < 0) {
      snprintf(status, sizeof status, "PC server unreachable");
      Serial.printf("%s: %s (%d)\n", path, HTTPClient::errorToString(code).c_str(), code);
    } else {
      snprintf(status, sizeof status, "%s HTTP %d", path, code);
    }
    http.end();
    return ok;
  }

#if DESK_TLS_BUNDLE
  struct HttpBody {
    char text[4096];
    size_t used;
    bool full;
  };
  HttpBody body;

  static esp_err_t receiveForecast(esp_http_client_event_t* event) {
    auto& body = *static_cast<HttpBody*>(event->user_data);
    if (event->event_id == HTTP_EVENT_ON_DATA && event->data_len > 0) {
      const size_t count = static_cast<size_t>(event->data_len);
      if (count >= sizeof(body.text) - body.used) {
        body.full = true;
        return ESP_FAIL;
      }
      memcpy(body.text + body.used, event->data, count);
      body.used += count;
    }
    return ESP_OK;
  }
#endif

  bool directWeather(WeatherReading& sample, char (&status)[STATUS_LENGTH]) {
#if DESK_TLS_BUNDLE
    if (time(nullptr) < 1704067200) {
      snprintf(status, sizeof status, "Waiting for internet time");
      return false;
    }
    // ESP-IDF verifies the server certificate and decodes chunked data.
    body.used = 0;
    body.full = false;
    esp_http_client_config_t config = {};
    config.url = FORECAST_URL;
    config.timeout_ms = 8000;
    config.crt_bundle_attach = esp_crt_bundle_attach;
    config.event_handler = receiveForecast;
    config.user_data = &body;
    config.disable_auto_redirect = true;
    esp_http_client_handle_t client = esp_http_client_init(&config);
    if (!client) {
      snprintf(status, sizeof status, "Weather HTTPS init failed");
      return false;
    }
    esp_http_client_set_header(client, "Accept-Encoding", "identity");
    esp_err_t error = esp_http_client_perform(client);
    int httpStatus = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);
    bool ok = false;
    if (body.full) snprintf(status, sizeof status, "Forecast response too large");
    else if (error != ESP_OK) {
      snprintf(status, sizeof status, "Weather HTTPS failed");
      Serial.printf("Direct weather: %s\n", esp_err_to_name(error));
    } else if (httpStatus != 200) snprintf(status, sizeof status, "Forecast HTTP %d", httpStatus);
    else {
      body.text[body.used] = '\0';
      JsonDocument doc;
      ok = !deserializeJson(doc, body.text, body.used) && readWeather(doc.as<JsonVariantConst>(), true, sample);
      if (!ok) snprintf(status, sizeof status, "Invalid forecast data");
    }
    return ok;
#else
    (void)sample;
    snprintf(status, sizeof status, "Weather needs PC or CA bundle");
    return false;
#endif
  }

  void fetchPc() {
    JsonDocument doc;
    bool ok = pcJson("/stats", 6000, doc, state.pcStatus);
    if (ok) {
      ok = readStats(doc.as<JsonVariantConst>(), state.pc);
      if (!ok) snprintf(state.pcStatus, STATUS_LENGTH, "Missing CPU or RAM data");
    }
    state.pcOnline = ok;
    if (ok) snprintf(state.pcStatus, STATUS_LENGTH, "PC connected");
    else state.pc = PcReading{};
    Serial.printf("Stats: %s\n", state.pcStatus);
    ++state.pcRevision;
    publish();
  }

  void fetchWeather() {
    WeatherReading sample;
    bool fromPc = false;
    {
      JsonDocument doc;
      if (pcJson("/weather", 10500, doc, state.weatherStatus)) {
        fromPc = readWeather(doc.as<JsonVariantConst>(), false, sample) && !(doc["stale"] | false);
        if (!fromPc) snprintf(state.weatherStatus, STATUS_LENGTH, "Invalid or stale PC weather");
      }
    }
    if (!fromPc) Serial.printf("Weather relay: %s\n", state.weatherStatus);
    bool ok = fromPc || directWeather(sample, state.weatherStatus);
    if (ok) {
      state.weather = sample;
      state.hasWeather = true;
      snprintf(state.weatherStatus, STATUS_LENGTH, "%s", fromPc ? "Open-Meteo via PC" : "Open-Meteo via Wi-Fi");
    }
    state.freshWeather = ok;
    Serial.printf("Weather: %s\n", state.weatherStatus);
    ++state.weatherRevision;
    publish();
  }

  void linkDown(const char* message) {
    state.pc = PcReading{};
    state.pcOnline = false;
    state.freshWeather = false;
    snprintf(state.pcStatus, STATUS_LENGTH, "%s", message);
    snprintf(state.weatherStatus, STATUS_LENGTH, "%s", message);
    ++state.pcRevision;
    ++state.weatherRevision;
    publish();
  }

  void run() {
    if (!WIFI_NAME[0]) {
      linkDown("Set WIFI_NAME in the sketch");
      return;
    }
    WiFi.persistent(false);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    WiFi.begin(WIFI_NAME, WIFI_PASSWORD);
    bool connected = false;
    uint32_t lastStats = 0, lastWeather = 0, lastReconnect = millis();
    linkDown("Joining Wi-Fi");
    for (;;) {
      uint32_t now = millis();
      if (WiFi.status() == WL_CONNECTED) {
        bool justConnected = !connected;
        if (justConnected) {
          connected = true;
          configTime(4 * 3600, 0, "pool.ntp.org", "time.google.com");
          Serial.printf("Wi-Fi connected. Display IP: %s\n", WiFi.localIP().toString().c_str());
        }
        if (justConnected || now - lastStats >= STATS_PERIOD) {
          fetchPc();
          lastStats = millis();
        }
        if (justConnected || millis() - lastWeather >= (state.freshWeather ? WEATHER_PERIOD : WEATHER_RETRY)) {
          fetchWeather();
          lastWeather = millis();
        }
      } else {
        if (connected) {
          connected = false;
          lastReconnect = now;
          linkDown("Wi-Fi disconnected");
        }
        if (now - lastReconnect >= 20000) {
          lastReconnect = now;
          linkDown("Check 2.4 GHz Wi-Fi settings");
          WiFi.reconnect();
        }
      }
      vTaskDelay(pdMS_TO_TICKS(100));
    }
  }

public:
  bool start() {
    updates = xQueueCreate(1, sizeof(DeskSnapshot));
    if (!updates) return false;
    if (xTaskCreatePinnedToCore(worker, "DeskNet", 12288, this, 1, nullptr, 0) == pdPASS)
      return true;
    vQueueDelete(updates);
    updates = nullptr;
    return false;
  }

  bool take(DeskSnapshot& snapshot) {
    return updates && xQueueReceive(updates, &snapshot, 0) == pdTRUE;
  }
};

DeskNetwork network;
#define YELLOW TFT_YELLOW
#define WHITE TFT_WHITE
#define GREY 0x8410
#define BG TFT_BLACK
#define PANEL 0x2104

TFT_eSPI tft;
SPIClass touchSPI(VSPI);
XPT2046_Touchscreen ts(33, 36);
DeskSnapshot screenState;
int currentPage = 0;
int drawnDate = -2;

// Calibration from the user's working landscape sketch, at touch rotation 1.
constexpr int X_MIN = 284, X_MAX = 3624, Y_MIN = 460, Y_MAX = 3749;

void drawText(const String& s, int x, int y, int font, uint16_t fg, uint16_t bg) {
  tft.setTextDatum(TL_DATUM);
  tft.setTextColor(fg, bg);
  tft.drawString(s, x, y, font);
}

void drawCenter(const String& s, int x, int y, int font, uint16_t fg, uint16_t bg) {
  tft.setTextDatum(MC_DATUM);
  tft.setTextColor(fg, bg);
  tft.drawString(s, x, y, font);
}

void drawRight(const String& s, int x, int y, int font, uint16_t fg, uint16_t bg) {
  tft.setTextDatum(TR_DATUM);
  tft.setTextColor(fg, bg);
  tft.drawString(s, x, y, font);
}

void panel(int top, int height) {
  tft.fillRoundRect(8, top, tft.width() - 16, height, 6, PANEL);
}

void drawHeader(const char* name) {
  tft.fillScreen(BG);
  drawText("DESK-01", 10, 11, 2, YELLOW, BG);
  drawRight(name, tft.width() - 10, 11, 2, WHITE, BG);
  tft.drawFastHLine(10, 37, tft.width() - 20, YELLOW);
  drawCenter("SWIPE    " + String(currentPage + 1) + " / 3",
             tft.width() / 2, tft.height() - 12, 1, GREY, BG);
}

bool localClock(struct tm& out) {
  time_t now = time(nullptr);
  return now >= 1704067200 && localtime_r(&now, &out);
}

int minutesOfDay(const char* s) {
  if (s[0] < '0' || s[0] > '2' || s[2] != ':') return -1;
  return ((s[0] - '0') * 10 + s[1] - '0') * 60 + (s[3] - '0') * 10 + s[4] - '0';
}

bool isNight() {
  struct tm now;
  if (!localClock(now)) return false;
  int rise = minutesOfDay(screenState.weather.sunrise);
  int set = minutesOfDay(screenState.weather.sunset);
  int minutes = now.tm_hour * 60 + now.tm_min;
  if (rise >= 0 && set > rise) return minutes < rise || minutes >= set;
  return now.tm_hour < 6 || now.tm_hour >= 18;
}

const char* weatherDescription(int code) {
  switch (code) {
    case 0: return "CLEAR SKY";
    case 1: return "MAINLY CLEAR";
    case 2: return "PARTLY CLOUDY";
    case 3: return "OVERCAST";
    case 45: case 48: return "FOGGY";
    case 51: case 53: case 55: case 56: case 57: return "DRIZZLE";
    case 61: case 63: case 65: case 66: case 67: return "RAIN";
    case 71: case 73: case 75: case 77: return "SNOW";
    case 80: case 81: case 82: return "RAIN SHOWERS";
    case 85: case 86: return "SNOW SHOWERS";
    case 95: case 96: case 99: return "THUNDERSTORM";
    default: return "UNKNOWN";
  }
}

void skyIcon(int x, int y) {
  if (isNight()) {
    tft.fillCircle(x, y, 17, YELLOW);
    tft.fillCircle(x + 9, y - 7, 16, PANEL);
    tft.fillCircle(x + 21, y - 17, 2, WHITE);
    tft.fillCircle(x - 15, y - 19, 1, WHITE);
  } else {
    tft.fillCircle(x, y, 10, YELLOW);
    for (int a = 0; a < 360; a += 45) {
      float angle = a * PI / 180.0f;
      tft.drawLine(x + cos(angle)*15, y + sin(angle)*15,
                   x + cos(angle)*22, y + sin(angle)*22, YELLOW);
    }
  }
}

void cloudIcon(int x, int y) {
  tft.fillCircle(x - 12, y + 2, 10, WHITE);
  tft.fillCircle(x, y - 5, 14, WHITE);
  tft.fillCircle(x + 14, y + 3, 10, WHITE);
  tft.fillRoundRect(x - 22, y, 46, 13, 5, WHITE);
}

void drawWeatherIcon(int code, int x, int y) {
  if (code <= 1) { skyIcon(x, y); return; }
  if (code == 3) { cloudIcon(x, y); return; }
  skyIcon(x - 11, y - 10);
  cloudIcon(x + 7, y + 2);
  if (code == 45 || code == 48) {
    for (int i = 0; i < 3; ++i) tft.drawFastHLine(x - 20, y + 18 + 6*i, 40, GREY);
  } else if ((code >= 71 && code <= 77) || code == 85 || code == 86) {
    for (int i = -12; i <= 12; i += 12) {
      tft.drawFastHLine(x + i - 4, y + 22, 9, WHITE);
      tft.drawFastVLine(x + i, y + 18, 9, WHITE);
    }
  } else if ((code >= 51 && code <= 67) || (code >= 80 && code <= 82) || code >= 95) {
    for (int i = -14; i <= 14; i += 14)
      tft.drawLine(x + i, y + 16, x + i - 4, y + 27, TFT_CYAN);
    if (code >= 95) {
      tft.fillTriangle(x+5, y+9, x-5, y+23, x+3, y+23, YELLOW);
      tft.fillTriangle(x, y+21, x+8, y+21, x-4, y+34, YELLOW);
    }
  }
}

void drawClockArea() {
  panel(48, 83);
  struct tm now;
  char clockText[18] = "--:--";
  char dateText[36] = "Waiting for internet time";
  if (localClock(now)) {
    strftime(clockText, sizeof clockText, "%I:%M:%S %p", &now);
    strftime(dateText, sizeof dateText, "%a, %d %b %Y", &now);
  }
  drawCenter(clockText, tft.width() / 2, 77, 4, YELLOW, PANEL);
  drawCenter(dateText, tft.width() / 2, 112, 2, WHITE, PANEL);
}

void drawWeatherArea() {
  int center = tft.width() / 2;
  panel(140, 155);
  if (!screenState.hasWeather) {
    drawCenter("ABU DHABI WEATHER", center, 190, 2, YELLOW, PANEL);
    drawCenter(screenState.weatherStatus, center, 221, 1, WHITE, PANEL);
    return;
  }
  const WeatherReading& w = screenState.weather;
  drawWeatherIcon(w.code, 48, 181);
  drawText(String(w.temperature, 1) + " C", 91, 154, 4, YELLOW, PANEL);
  drawText(weatherDescription(w.code), 91, 188, 2, WHITE, PANEL);
  drawText("Humidity " + String(w.humidity) + "%", 91, 211, 2, WHITE, PANEL);
  tft.drawFastHLine(18, 237, tft.width() - 36, GREY);
  drawCenter("SUNRISE", center / 2, 249, 1, YELLOW, PANEL);
  drawCenter("SUNSET", center + center / 2, 249, 1, YELLOW, PANEL);
  drawCenter(w.sunrise, center / 2, 264, 2, WHITE, PANEL);
  drawCenter(w.sunset, center + center / 2, 264, 2, WHITE, PANEL);
  if (screenState.freshWeather) drawCenter(screenState.weatherStatus, center, 285, 1, WHITE, PANEL);
  else {
    drawCenter("Last reading", center, 279, 1, YELLOW, PANEL);
    drawCenter(screenState.weatherStatus, center, 289, 1, WHITE, PANEL);
  }
}

void statRow(const char* label, int value, int y) {
  int left = 18, width = tft.width() - 2 * left;
  drawText(label, left, y, 2, YELLOW, PANEL);
  drawRight(value < 0 ? String("--") : String(value) + "%", tft.width() - left, y, 2, WHITE, PANEL);
  tft.drawRoundRect(left, y + 21, width, 12, 3, GREY);
  if (value > 0) {
    int fill = (width - 4) * constrain(value, 0, 100) / 100;
    if (fill > 0) tft.fillRect(left + 2, y + 23, fill, 8, YELLOW);
  }
}

void drawPCBody() {
  panel(48, 247);
  int statusFont = tft.textWidth(screenState.pcStatus, 2) <= tft.width() - 36 ? 2 : 1;
  drawText(screenState.pcStatus, 18, 62, statusFont, screenState.pcOnline ? TFT_GREEN : YELLOW, PANEL);
  drawText(screenState.pcOnline ? "WINDOWS 11" : "Check /stats on the PC", 18, 85, 1, WHITE, PANEL);
  const PcReading& p = screenState.pc;
  statRow("CPU", p.cpu, 105);
  statRow("GPU", p.gpu, 153);
  statRow("RAM", p.ram, 201);
  String memory = p.ramTotal > 0 ? String(p.ramUsed, 1) + " / " + String(p.ramTotal, 1) + " GiB" : String("--");
  drawText("Memory  " + memory, 18, 252, 2, WHITE, PANEL);
  drawText(p.gpuTemp < 0 ? String("GPU temp  --") : String("GPU temp  ") + String(p.gpuTemp) + " C",
           18, 276, 1, WHITE, PANEL);
}

bool leapYear(int year) {
  return year % 400 == 0 || (year % 4 == 0 && year % 100 != 0);
}

void drawCalendarBody() {
  int center = tft.width() / 2;
  tft.fillRect(0, 45, tft.width(), 250, BG);
  struct tm now;
  if (!localClock(now)) {
    drawnDate = -1;
    drawCenter("Waiting for internet time", center, 162, 2, YELLOW, BG);
    return;
  }
  drawnDate = now.tm_year * 366 + now.tm_yday;
  char monthName[26];
  strftime(monthName, sizeof monthName, "%B %Y", &now);
  drawCenter(monthName, center, 68, 4, YELLOW, BG);
  panel(94, 201);
  const char* labels[] = {"Su", "Mo", "Tu", "We", "Th", "Fr", "Sa"};
  int cellWidth = (tft.width() - 16) / 7;
  int firstCenter = (tft.width() - 7 * cellWidth) / 2 + cellWidth / 2;
  for (int col = 0; col < 7; ++col)
    drawCenter(labels[col], firstCenter + col * cellWidth, 110, 2, YELLOW, PANEL);
  const int monthLengths[] = {31,28,31,30,31,30,31,31,30,31,30,31};
  int days = monthLengths[now.tm_mon] + ((now.tm_mon == 1 && leapYear(now.tm_year + 1900)) ? 1 : 0);
  int firstWeekday = (now.tm_wday - (now.tm_mday - 1) % 7 + 7) % 7;
  for (int day = 1; day <= days; ++day) {
    int slot = firstWeekday + day - 1;
    int x = firstCenter + (slot % 7) * cellWidth;
    int y = 139 + (slot / 7) * 27;  // six rows fit, including 31-day months starting Saturday
    bool today = day == now.tm_mday;
    if (today) tft.fillRoundRect(x - 13, y - 11, 26, 22, 4, YELLOW);
    drawCenter(String(day), x, y, 2, today ? BG : WHITE, today ? YELLOW : PANEL);
  }
}

void drawPage() {
  const char* titles[] = {"ABU DHABI", "PC MONITOR", "CALENDAR"};
  drawHeader(titles[currentPage]);
  if (currentPage == 0) { drawClockArea(); drawWeatherArea(); }
  else if (currentPage == 1) drawPCBody();
  else drawCalendarBody();
}

void handleTouch() {
  static bool pressed = false, handled = false;
  static int startX = 0, startY = 0;
  if (!ts.touched()) { pressed = false; handled = false; return; }
  TS_Point p = ts.getPoint();
  // Keep touch rotation 1 and transform the original calibrated axes exactly once.
  int lx = constrain(map(p.x, X_MIN, X_MAX, 0, 319), 0L, 319L);
  int ly = constrain(map(p.y, Y_MIN, Y_MAX, 0, 239), 0L, 239L);
  int x = PORTRAIT_ROTATION == 0 ? 239 - ly : ly;
  int y = PORTRAIT_ROTATION == 0 ? lx : 319 - lx;
  if (!pressed) { startX = x; startY = y; pressed = true; return; }
  int dx = x - startX;
  if (!handled && abs(dx) >= tft.width() / 5 && abs(dx) > abs(y - startY)) {
    handled = true;
    currentPage = (currentPage + (dx < 0 ? 1 : 2)) % 3;
    drawPage();
  }
}

void setup() {
  Serial.begin(115200);
  pinMode(21, OUTPUT);
  digitalWrite(21, HIGH);
  tft.init();
  tft.setRotation(PORTRAIT_ROTATION);
  touchSPI.begin(25, 39, 32, 33);
  ts.begin(touchSPI);
  ts.setRotation(1);
  if (!network.start()) {
    snprintf(screenState.pcStatus, STATUS_LENGTH, "Network task could not start");
    snprintf(screenState.weatherStatus, STATUS_LENGTH, "Network task could not start");
    Serial.println("Network task could not start");
  }
  drawPage();
}

void loop() {
  static uint32_t lastTick = 0;
  static bool lastNight = false;
  handleTouch();
  uint32_t prevWeather = screenState.weatherRevision, prevPc = screenState.pcRevision;
  if (network.take(screenState)) {
    if (currentPage == 0 && screenState.weatherRevision != prevWeather) drawWeatherArea();
    if (currentPage == 1 && screenState.pcRevision != prevPc) drawPCBody();
  }
  uint32_t now = millis();
  if (now - lastTick >= 1000) {
    lastTick = now;
    if (currentPage == 0) {
      drawClockArea();
      bool night = isNight();
      if (screenState.hasWeather && night != lastNight) drawWeatherArea();
      lastNight = night;
    } else if (currentPage == 2) {
      struct tm current;
      int date = localClock(current) ? current.tm_year * 366 + current.tm_yday : -1;
      if (date != drawnDate) drawCalendarBody();
    }
  }
  delay(10);
}
