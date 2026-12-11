#include "ir_meter.h"

#if defined(FBH_IR_RX) && defined(FBH_IR_TX)

#include <Arduino.h>
#include <HardwareSerial.h>
#include <Preferences.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <time.h>

#include "api/serial_api.h"

namespace irm {
namespace {

constexpr size_t kRawMax = 4096;
constexpr size_t kMaxItems = 96;

struct Item {
  char code[16];
  char value[40];
};

struct Cfg {
  bool enabled = false;
  int8_t daily_hour = -1;  // -1: no automatic readout
  uint16_t wake_baud = 300;
  uint16_t data_baud = 2400;
};

HardwareSerial g_ser(1);
SemaphoreHandle_t g_mu = nullptr;
TaskHandle_t g_task = nullptr;
Cfg g_cfg;
volatile bool g_busy = false;
volatile bool g_req = false;
uint32_t g_gen = 0;
uint32_t g_reads = 0, g_fails = 0;
uint32_t g_last_ms = 0;        // uptime of last attempt
uint32_t g_last_ok_ms = 0;     // uptime of last success
time_t g_last_ok_epoch = 0;
int g_last_day = -1;           // tm_yday of last automatic read
char g_model[24] = "";
char g_error[64] = "";
char* g_raw = nullptr;         // PSRAM if available
size_t g_raw_len = 0;
Item* g_items = nullptr;
size_t g_n = 0;
uint32_t g_dur_ms = 0;

void loadCfg() {
  Preferences p;
  if (!p.begin("ms_ir", true)) return;
  g_cfg.enabled = p.getBool("en", false);
  g_cfg.daily_hour = p.getChar("hour", -1);
  g_cfg.wake_baud = p.getUShort("wb", 300);
  g_cfg.data_baud = p.getUShort("db", 2400);
  p.end();
}

void saveCfg() {
  Preferences p;
  if (!p.begin("ms_ir", false)) return;
  p.putBool("en", g_cfg.enabled);
  p.putChar("hour", g_cfg.daily_hour);
  p.putUShort("wb", g_cfg.wake_baud);
  p.putUShort("db", g_cfg.data_baud);
  p.end();
}

// Reads one line ending in '\n' (or the final '!'), returns length; 0 on timeout.
size_t readLine(char* buf, size_t cap, uint32_t timeout_ms) {
  size_t n = 0;
  uint32_t t0 = millis();
  while (millis() - t0 < timeout_ms) {
    while (g_ser.available()) {
      int c = g_ser.read();
      if (c < 0) break;
      c &= 0x7F;
      if (n + 1 < cap) buf[n++] = static_cast<char>(c);
      t0 = millis();
      if (c == '\n' || c == '!') {
        buf[n] = 0;
        return n;
      }
    }
    vTaskDelay(pdMS_TO_TICKS(5));
  }
  buf[n] = 0;
  return n;
}

// Splits "6.8(0326.062*MWh)6.26(07939.56*m3)" into items.
size_t parse(const char* raw, size_t len, Item* out, size_t cap) {
  size_t n = 0, i = 0;
  while (i < len && n < cap) {
    while (i < len && (raw[i] == '\r' || raw[i] == '\n' || raw[i] == ' ')) i++;
    size_t cs = i;
    while (i < len && raw[i] != '(' && raw[i] != '\n' && raw[i] != '!') i++;
    if (i >= len || raw[i] != '(') { i++; continue; }
    size_t ce = i++;
    size_t vs = i;
    while (i < len && raw[i] != ')') i++;
    if (i >= len) break;
    size_t ve = i++;
    if (ce == cs || raw[cs] == '/') continue;
    Item& it = out[n++];
    size_t cl = ce - cs < sizeof(it.code) - 1 ? ce - cs : sizeof(it.code) - 1;
    memcpy(it.code, raw + cs, cl);
    it.code[cl] = 0;
    size_t vl = ve - vs < sizeof(it.value) - 1 ? ve - vs : sizeof(it.value) - 1;
    memcpy(it.value, raw + vs, vl);
    it.value[vl] = 0;
  }
  return n;
}

void doRead() {
  const uint32_t t0 = millis();
  char err[64] = "";
  char model[24] = "";
  static char line[256];
  static char raw[kRawMax];
  size_t rl = 0;

  g_ser.begin(g_cfg.wake_baud, SERIAL_7E2, FBH_IR_RX, FBH_IR_TX);
  vTaskDelay(pdMS_TO_TICKS(50));
  while (g_ser.available()) g_ser.read();
  static const uint8_t wake[40] = {0};
  g_ser.write(wake, sizeof(wake));
  g_ser.write(reinterpret_cast<const uint8_t*>("/?!\r\n"), 5);
  g_ser.flush();  // waits until sent (~1.7 s at 300 Bd)

  // identification "/LUGCUH50" at wake baud; skip echoes of our own request
  bool ident = false;
  for (int k = 0; k < 6 && !ident; ++k) {
    size_t n = readLine(line, sizeof(line), 3000);
    if (n == 0) break;
    char* s = strchr(line, '/');
    if (s && s[1] != '?' && s[1] > ' ' && strlen(s) > 3) {
      size_t m = 0;
      for (const char* q = s + 1; *q && *q != '\r' && *q != '\n' && m + 1 < sizeof(model); ++q) model[m++] = *q;
      model[m] = 0;
      ident = true;
    }
  }
  if (!ident) {
    snprintf(err, sizeof(err), "keine Antwort vom Zaehler (Identifikation)");
  } else {
    g_ser.updateBaudRate(g_cfg.data_baud);
    uint32_t tl = millis();
    bool done = false;
    while (!done && millis() - tl < 8000 && rl < sizeof(raw) - 1) {
      size_t n = readLine(line, sizeof(line), 4000);
      if (n == 0) break;
      tl = millis();
      if (rl + n >= sizeof(raw)) n = sizeof(raw) - 1 - rl;
      memcpy(raw + rl, line, n);
      rl += n;
      if (strchr(line, '!')) done = true;
    }
    raw[rl] = 0;
    if (!done && rl == 0) snprintf(err, sizeof(err), "keine Daten nach Identifikation");
    else if (!done) snprintf(err, sizeof(err), "Telegramm ohne Endezeichen (%u Bytes)", (unsigned)rl);
  }
  g_ser.end();
  // TX pin back to idle-high input so the IR LED stays dark
  pinMode(FBH_IR_TX, INPUT_PULLUP);

  xSemaphoreTake(g_mu, portMAX_DELAY);
  g_reads++;
  g_last_ms = millis();
  g_dur_ms = g_last_ms - t0;
  strncpy(g_error, err, sizeof(g_error) - 1);
  g_error[sizeof(g_error) - 1] = 0;
  if (ident) strncpy(g_model, model, sizeof(g_model) - 1);
  if (rl > 0 && g_raw) {
    memcpy(g_raw, raw, rl + 1);
    g_raw_len = rl;
    g_n = parse(g_raw, g_raw_len, g_items, kMaxItems);
  }
  if (err[0]) {
    g_fails++;
  } else {
    g_last_ok_ms = g_last_ms;
    g_last_ok_epoch = time(nullptr);
    g_gen++;
  }
  xSemaphoreGive(g_mu);
  if (err[0]) api::serialLog("warn", "ir: %s", err);
  else api::serialLog("info", "ir: Auslesung ok, %s, %u Werte, %u ms", model, (unsigned)g_n, (unsigned)g_dur_ms);
}

void task(void*) {
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(1000));
    bool run = false;
    if (g_req) {
      g_req = false;
      run = true;
    } else if (g_cfg.enabled && g_cfg.daily_hour >= 0) {
      time_t now = time(nullptr);
      if (now > 1700000000) {
        struct tm lt;
        localtime_r(&now, &lt);
        if (lt.tm_hour == g_cfg.daily_hour && lt.tm_yday != g_last_day) {
          g_last_day = lt.tm_yday;
          run = true;
        }
      }
    }
    if (run) {
      g_busy = true;
      doRead();
      g_busy = false;
    }
  }
}

}  // namespace

bool available() { return true; }

void begin() {
  g_mu = xSemaphoreCreateMutex();
  g_raw = static_cast<char*>(heap_caps_malloc(kRawMax, MALLOC_CAP_SPIRAM));
  if (!g_raw) g_raw = static_cast<char*>(malloc(kRawMax));
  g_items = static_cast<Item*>(heap_caps_calloc(kMaxItems, sizeof(Item), MALLOC_CAP_SPIRAM));
  if (!g_items) g_items = static_cast<Item*>(calloc(kMaxItems, sizeof(Item)));
  loadCfg();
  pinMode(FBH_IR_TX, INPUT_PULLUP);
  xTaskCreatePinnedToCore(task, "ir", 6144, nullptr, 2, &g_task, 0);
}

bool requestRead() {
  if (g_busy || g_req) return false;
  g_req = true;
  return true;
}

uint32_t generation() { return g_gen; }

bool configure(JsonObjectConst a, const char** err) {
  Cfg c = g_cfg;
  if (!a["enabled"].isNull()) c.enabled = a["enabled"] | false;
  if (!a["daily_hour"].isNull()) {
    int h = a["daily_hour"] | -1;
    if (h < -1 || h > 23) { *err = "daily_hour must be -1..23"; return false; }
    c.daily_hour = static_cast<int8_t>(h);
  }
  if (!a["wake_baud"].isNull()) {
    int b = a["wake_baud"] | 300;
    if (b != 300 && b != 2400) { *err = "wake_baud must be 300 or 2400"; return false; }
    c.wake_baud = b;
  }
  if (!a["data_baud"].isNull()) {
    int b = a["data_baud"] | 2400;
    if (b != 300 && b != 2400 && b != 4800 && b != 9600) { *err = "data_baud must be 300/2400/4800/9600"; return false; }
    c.data_baud = b;
  }
  g_cfg = c;
  saveCfg();
  return true;
}

void fill(JsonObject o, bool with_raw) {
  xSemaphoreTake(g_mu, portMAX_DELAY);
  o["available"] = true;
  o["rx_gpio"] = FBH_IR_RX;
  o["tx_gpio"] = FBH_IR_TX;
  JsonObject c = o["config"].to<JsonObject>();
  c["enabled"] = g_cfg.enabled;
  c["daily_hour"] = g_cfg.daily_hour;
  c["wake_baud"] = g_cfg.wake_baud;
  c["data_baud"] = g_cfg.data_baud;
  o["busy"] = g_busy || g_req;
  o["reads"] = g_reads;
  o["fails"] = g_fails;
  o["model"] = g_model;
  if (g_error[0]) o["last_error"] = g_error; else o["last_error"] = nullptr;
  if (g_last_ms) o["last_attempt_ago_s"] = (millis() - g_last_ms) / 1000; else o["last_attempt_ago_s"] = nullptr;
  if (g_last_ok_ms) o["last_ok_ago_s"] = (millis() - g_last_ok_ms) / 1000; else o["last_ok_ago_s"] = nullptr;
  if (g_last_ok_epoch > 1700000000) o["last_ok_epoch"] = static_cast<uint32_t>(g_last_ok_epoch);
  o["duration_ms"] = g_dur_ms;
  JsonArray arr = o["values"].to<JsonArray>();
  for (size_t i = 0; i < g_n; ++i) {
    JsonObject e = arr.add<JsonObject>();
    e["obis"] = g_items[i].code;
    e["value"] = g_items[i].value;
  }
  if (with_raw && g_raw) o["raw"] = g_raw_len ? g_raw : "";
  xSemaphoreGive(g_mu);
}

}  // namespace irm

#else  // no pins: stubs

namespace irm {
void begin() {}
bool available() { return false; }
bool requestRead() { return false; }
void fill(JsonObject o, bool) { o["available"] = false; }
bool configure(JsonObjectConst, const char** err) { *err = "ir not available"; return false; }
uint32_t generation() { return 0; }
}  // namespace irm

#endif
