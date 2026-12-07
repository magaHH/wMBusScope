// FBH: floor heating monitor, see fbh.h.

#include "fbh/fbh.h"

#include <Arduino.h>
#include <Preferences.h>
#include <string.h>

#include "api/serial_api.h"
#include "core/lazy_mutex.h"

#ifdef FBH_ENABLED
#include <OneWire.h>
#endif

namespace fbh {

#ifndef FBH_ENABLED

void begin() {}
bool enabled() { return false; }
void fillStatus(JsonObject o) {
  o["available"] = false;
  o["reason"] = "firmware built without FBH (env heltec_v4_fbh)";
}
Result applyConfig(JsonObjectConst) { return {"unavailable", "firmware built without FBH"}; }
Result requestScan() { return {"unavailable", "firmware built without FBH"}; }
void snapshot(Snapshot& s) { s = Snapshot{}; }
uint32_t generation() { return 0; }

#else  // FBH_ENABLED

#ifndef FBH_OW_VL
#error "FBH_OW_VL (GPIO of the supply 1-Wire bus) missing"
#endif
#ifndef FBH_OW_RL
#error "FBH_OW_RL (GPIO of the return 1-Wire bus) missing"
#endif
#ifndef FBH_VALVE_PINS
#error "FBH_VALVE_PINS, e.g. {38,39,40,41,42,47,48,3}"
#endif

namespace {

constexpr uint8_t kBusPins[2] = {FBH_OW_VL, FBH_OW_RL};
constexpr const char* kBusNames[2] = {"VL", "RL"};
constexpr int8_t kValvePins[kMaxValves] = FBH_VALVE_PINS;
constexpr uint32_t kValvePollMs = 100;
constexpr uint8_t kValveDebounce = 3;          // samples (300 ms)
constexpr uint32_t kConversionMs = 800;        // 12 bit: 750 ms max
constexpr uint32_t kRescanEveryMs = 10UL * 60UL * 1000UL;
constexpr uint32_t kStaleAfterReadings = 3;    // invalid after 3 failed reads in a row
constexpr size_t kMaxFound = 24;               // per both buses

// ---- configuration ----------------------------------------------------------

struct SensorCfg {
  uint64_t rom;
  char name[kNameLen];
};
struct CircuitCfg {
  char name[kNameLen];
  uint64_t vl;  // 0 = none
  uint64_t rl;
};
struct ValveCfg {
  char name[kNameLen];
  bool used;
  bool invert;
};
struct Config {
  bool enabled = true;
  uint16_t interval_s = 30;
  SensorCfg sensors[kMaxSensors];
  size_t n_sensors = 0;
  CircuitCfg circuits[kMaxCircuits];
  size_t n_circuits = 0;
  ValveCfg valves[kMaxValves];
};

// ---- live state -------------------------------------------------------------

struct SensorLive {
  int8_t bus = -1;   // where it was found, -1 = not found
  bool valid = false;
  float temp_c = 0;
  uint32_t fails = 0;     // consecutive
  uint32_t reads = 0;
  uint32_t crc_errors = 0;
  uint32_t last_ok_ms = 0;
};
struct Found {
  uint64_t rom;
  uint8_t bus;
};

SemaphoreHandle_t g_mux = nullptr;
struct Lock {
  Lock() { xSemaphoreTake(core::lazyMutex(g_mux), portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(g_mux); }
};

Config g_cfg;             // g_mux
uint32_t g_cfg_gen = 1;   // g_mux
volatile uint32_t g_gen = 1;
SensorLive g_live[kMaxSensors];  // index = g_cfg.sensors index (g_mux)
Found g_found[kMaxFound];        // last bus search (g_mux)
size_t g_n_found = 0;
bool g_bus_present[2] = {false, false};  // presence pulse on last reset
uint32_t g_last_scan_ms = 0;
uint32_t g_cycles = 0;
volatile bool g_scan_req = true;
bool g_valve_on[kMaxValves] = {};
uint8_t g_valve_cnt[kMaxValves] = {};
bool g_started = false;

OneWire g_ow[2] = {OneWire(kBusPins[0]), OneWire(kBusPins[1])};

inline uint32_t nowMs() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }
void bump() { g_gen = g_gen + 1; }

// ROM <-> text: ESPHome style, 64-bit value with the family code (0x28) in
// the lowest byte, e.g. "dc00000075c03f28" (same as the "address" in YAML).
void romHex(uint64_t rom, char* out) { snprintf(out, 17, "%016llx", static_cast<unsigned long long>(rom)); }
bool parseRom(const char* s, uint64_t& rom) {
  if (!s) return false;
  if (s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) s += 2;
  if (strlen(s) != 16) return false;
  uint64_t v = 0;
  for (int i = 0; i < 16; ++i) {
    const char c = s[i];
    uint8_t d;
    if (c >= '0' && c <= '9') d = c - '0';
    else if (c >= 'a' && c <= 'f') d = c - 'a' + 10;
    else if (c >= 'A' && c <= 'F') d = c - 'A' + 10;
    else return false;
    v = (v << 4) | d;
  }
  uint8_t b[8];
  for (int i = 0; i < 8; ++i) b[i] = static_cast<uint8_t>(v >> (8 * i));
  if (OneWire::crc8(b, 7) != b[7]) return false;
  rom = v;
  return true;
}
void romBytes(uint64_t rom, uint8_t* b) {
  for (int i = 0; i < 8; ++i) b[i] = static_cast<uint8_t>(rom >> (8 * i));
}
uint64_t romValue(const uint8_t* b) {
  uint64_t v = 0;
  for (int i = 7; i >= 0; --i) v = (v << 8) | b[i];
  return v;
}

bool validName(const char* s) {
  const size_t n = strlen(s);
  if (n == 0 || n >= kNameLen) return false;
  for (size_t i = 0; i < n; ++i)
    if (static_cast<uint8_t>(s[i]) < 0x20 || s[i] == '"' || s[i] == '\\') return false;
  return true;
}

// Defaults = the FHZ-Monitor ESPHome configuration of 2026-10 (addresses and
// names), so the new firmware reports the same sensors right away.
void defaults(Config& c) {
  c = Config{};
  struct {
    const char* rom;
    const char* name;
  } const s[] = {
      {"c200000072651528", "VL Hauptstrang"},          {"dc00000075c03f28", "RL Bad"},
      {"790000007511bb28", "VL Wohnen (6)"},           {"5300000076296f28", "RL Wohnen (5)"},
      {"e400000075141528", "VL Wohnen (5)"},           {"e20000006fc27a28", "RL Wohnen (6)"},
      {"c80000006f023628", "VL Bad"},                  {"38000000714b7028", "RL Hauptstrang"},
      {"910000007631cb28", "VL Arbeitszimmer (Kind2)"}, {"ac00000074d57028", "RL Arbeitszimmer (Kind2)"},
      {"b500000075dbe728", "VL Schlafzimmer (Kind1)"},  {"4e0000006fbbd828", "RL Flur/WC"},
      {"470000007614e628", "VL Flur/WC"},              {"ea0000006ee05728", "RL Schlafzimmer (Kind1)"},
  };
  for (const auto& e : s) {
    uint64_t r;
    if (!parseRom(e.rom, r) || c.n_sensors >= kMaxSensors) continue;
    c.sensors[c.n_sensors].rom = r;
    strlcpy(c.sensors[c.n_sensors].name, e.name, kNameLen);
    c.n_sensors++;
  }
  struct {
    const char* name;
    const char* vl;
    const char* rl;
  } const k[] = {
      {"Flur/WC", "470000007614e628", "4e0000006fbbd828"},
      {"Schlafzimmer (Kind1)", "b500000075dbe728", "ea0000006ee05728"},
      {"Arbeitszimmer (Kind2)", "910000007631cb28", "ac00000074d57028"},
      {"Bad", "c80000006f023628", "dc00000075c03f28"},
      {"Wohnen (5)", "e400000075141528", "5300000076296f28"},
      {"Wohnen (6)", "790000007511bb28", "e20000006fc27a28"},
      {"Hauptstrang", "c200000072651528", "38000000714b7028"},
  };
  for (const auto& e : k) {
    CircuitCfg& cc = c.circuits[c.n_circuits];
    strlcpy(cc.name, e.name, kNameLen);
    parseRom(e.vl, cc.vl);
    parseRom(e.rl, cc.rl);
    c.n_circuits++;
  }
  const char* vn[kMaxValves] = {"Flur/WC",      "Schlafzimmer (Kind1)", "Arbeitszimmer (Kind2)", "Bad",
                                "Wohnzimmer 1", "Wohnzimmer 2",         "Reserve 7",             "Reserve 8"};
  for (size_t i = 0; i < kMaxValves; ++i) {
    strlcpy(c.valves[i].name, vn[i], kNameLen);
    c.valves[i].used = i < 6 && kValvePins[i] >= 0;
    c.valves[i].invert = false;
  }
}

void toJson(const Config& c, JsonObject o) {
  o["enabled"] = c.enabled;
  o["interval_s"] = c.interval_s;
  char h[17];
  JsonArray s = o["sensors"].to<JsonArray>();
  for (size_t i = 0; i < c.n_sensors; ++i) {
    JsonObject e = s.add<JsonObject>();
    romHex(c.sensors[i].rom, h);
    e["rom"] = h;
    e["name"] = c.sensors[i].name;
  }
  JsonArray k = o["circuits"].to<JsonArray>();
  for (size_t i = 0; i < c.n_circuits; ++i) {
    JsonObject e = k.add<JsonObject>();
    e["name"] = c.circuits[i].name;
    if (c.circuits[i].vl) { romHex(c.circuits[i].vl, h); e["vl"] = h; } else e["vl"] = nullptr;
    if (c.circuits[i].rl) { romHex(c.circuits[i].rl, h); e["rl"] = h; } else e["rl"] = nullptr;
  }
  JsonArray v = o["valves"].to<JsonArray>();
  for (size_t i = 0; i < kMaxValves; ++i) {
    JsonObject e = v.add<JsonObject>();
    e["name"] = c.valves[i].name;
    e["used"] = c.valves[i].used;
    e["invert"] = c.valves[i].invert;
    e["gpio"] = kValvePins[i];
  }
}

// Strict parser: every error names the field. Missing top-level keys keep
// the value of base (partial updates).
Result fromJson(JsonObjectConst in, const Config& base, Config& c) {
  c = base;
  if (!in["enabled"].isNull()) {
    if (!in["enabled"].is<bool>()) return {"invalid_argument", "enabled: true/false"};
    c.enabled = in["enabled"].as<bool>();
  }
  if (!in["interval_s"].isNull()) {
    const int v = in["interval_s"] | -1;
    if (v < 10 || v > 600) return {"invalid_argument", "interval_s: 10..600"};
    c.interval_s = static_cast<uint16_t>(v);
  }
  if (!in["sensors"].isNull()) {
    JsonArrayConst a = in["sensors"].as<JsonArrayConst>();
    if (a.isNull() || a.size() > kMaxSensors) return {"invalid_argument", "sensors: array, max 16 entries"};
    c.n_sensors = 0;
    for (JsonObjectConst e : a) {
      uint64_t r;
      if (!parseRom(e["rom"] | "", r)) return {"invalid_argument", "sensors[].rom: 16 hex digits with valid CRC (e.g. dc00000075c03f28)"};
      const char* n = e["name"] | "";
      if (!validName(n)) return {"invalid_argument", "sensors[].name: 1..31 characters, no quotes"};
      for (size_t j = 0; j < c.n_sensors; ++j)
        if (c.sensors[j].rom == r) return {"invalid_argument", "sensors: ROM listed twice"};
      c.sensors[c.n_sensors].rom = r;
      strlcpy(c.sensors[c.n_sensors].name, n, kNameLen);
      c.n_sensors++;
    }
  }
  if (!in["circuits"].isNull()) {
    JsonArrayConst a = in["circuits"].as<JsonArrayConst>();
    if (a.isNull() || a.size() > kMaxCircuits) return {"invalid_argument", "circuits: array, max 8 entries"};
    c.n_circuits = 0;
    for (JsonObjectConst e : a) {
      CircuitCfg& cc = c.circuits[c.n_circuits];
      const char* n = e["name"] | "";
      if (!validName(n)) return {"invalid_argument", "circuits[].name: 1..31 characters, no quotes"};
      strlcpy(cc.name, n, kNameLen);
      cc.vl = cc.rl = 0;
      if (!e["vl"].isNull() && !parseRom(e["vl"] | "", cc.vl)) return {"invalid_argument", "circuits[].vl: ROM or null"};
      if (!e["rl"].isNull() && !parseRom(e["rl"] | "", cc.rl)) return {"invalid_argument", "circuits[].rl: ROM or null"};
      c.n_circuits++;
    }
  }
  if (!in["valves"].isNull()) {
    JsonArrayConst a = in["valves"].as<JsonArrayConst>();
    if (a.isNull() || a.size() > kMaxValves) return {"invalid_argument", "valves: array, max 8 entries"};
    size_t i = 0;
    for (JsonObjectConst e : a) {
      ValveCfg& v = c.valves[i];
      if (!e["name"].isNull()) {
        const char* n = e["name"] | "";
        if (!validName(n)) return {"invalid_argument", "valves[].name: 1..31 characters, no quotes"};
        strlcpy(v.name, n, kNameLen);
      }
      if (!e["used"].isNull()) v.used = e["used"] | false;
      if (!e["invert"].isNull()) v.invert = e["invert"] | false;
      if (kValvePins[i] < 0) v.used = false;
      ++i;
    }
  }
  return {};
}

void load(Config& c) {
  defaults(c);
  Preferences p;
  if (!p.begin("ms_fbh", true)) return;
  const String s = p.getString("cfg", "");
  p.end();
  if (!s.length()) return;
  JsonDocument d;
  if (deserializeJson(d, s)) {
    api::serialLog("warn", "fbh: stored configuration unreadable, using defaults");
    return;
  }
  Config tmp;
  const Result r = fromJson(d.as<JsonObjectConst>(), c, tmp);
  if (r.code) {
    api::serialLog("warn", "fbh: stored configuration invalid (%s), using defaults", r.message);
    return;
  }
  c = tmp;
}

bool save(const Config& c) {
  JsonDocument d;
  toJson(c, d.to<JsonObject>());
  String s;
  serializeJson(d, s);
  Preferences p;
  if (!p.begin("ms_fbh", false)) return false;
  const bool ok = p.putString("cfg", s) == s.length();
  p.end();
  return ok;
}

// ---- 1-Wire -----------------------------------------------------------------

void scanBuses() {
  Found f[kMaxFound];
  size_t n = 0;
  bool present[2];
  for (uint8_t b = 0; b < 2; ++b) {
    OneWire& ow = g_ow[b];
    present[b] = ow.reset() == 1;
    ow.reset_search();
    uint8_t addr[8];
    while (n < kMaxFound && ow.search(addr)) {
      if (OneWire::crc8(addr, 7) != addr[7]) continue;
      if (addr[0] != 0x28) continue;  // DS18B20 family only
      f[n].rom = romValue(addr);
      f[n].bus = b;
      ++n;
    }
  }
  Lock l;
  memcpy(g_found, f, sizeof(Found) * n);
  g_n_found = n;
  g_bus_present[0] = present[0];
  g_bus_present[1] = present[1];
  g_last_scan_ms = nowMs() | 1;
  for (size_t i = 0; i < g_cfg.n_sensors; ++i) {
    g_live[i].bus = -1;
    for (size_t j = 0; j < n; ++j)
      if (f[j].rom == g_cfg.sensors[i].rom) g_live[i].bus = f[j].bus;
  }
  bump();
  api::serialLog("info", "fbh: bus search: %u sensor(s) (VL presence=%d, RL presence=%d)", static_cast<unsigned>(n),
                 present[0], present[1]);
}

// Read one scratchpad. Returns false on CRC error or missing device.
bool readTemp(OneWire& ow, uint64_t rom, float& t, bool& crc_err) {
  uint8_t a[8], d[9];
  romBytes(rom, a);
  crc_err = false;
  if (!ow.reset()) return false;
  ow.select(a);
  ow.write(0xBE);
  for (int i = 0; i < 9; ++i) d[i] = ow.read();
  bool all_ff = true;
  for (int i = 0; i < 9; ++i) all_ff = all_ff && d[i] == 0xFF;
  if (all_ff) return false;  // nobody answered
  if (OneWire::crc8(d, 8) != d[8]) {
    crc_err = true;
    return false;
  }
  const int16_t raw = static_cast<int16_t>((d[1] << 8) | d[0]);
  if (raw == 0x0550) return false;  // 85.0 °C: power-on value, no conversion done
  t = raw / 16.0f;
  return t > -55.0f && t < 125.0f;
}

void startConversion() {
  for (uint8_t b = 0; b < 2; ++b) {
    OneWire& ow = g_ow[b];
    if (!ow.reset()) continue;
    ow.skip();
    ow.write(0x44, 0);  // convert T, normal (not parasitic) power
  }
}

void readAll() {
  // Copy the ROM list, then read without holding the lock (1-Wire is slow).
  uint64_t roms[kMaxSensors];
  int8_t bus[kMaxSensors];
  size_t n;
  uint32_t gen;
  {
    Lock l;
    n = g_cfg.n_sensors;
    gen = g_cfg_gen;
    for (size_t i = 0; i < n; ++i) {
      roms[i] = g_cfg.sensors[i].rom;
      bus[i] = g_live[i].bus;
    }
  }
  for (size_t i = 0; i < n; ++i) {
    float t = 0;
    bool crc = false, ok = false;
    // Unknown bus (not found in the last search): try both.
    for (uint8_t b = 0; b < 2 && !ok; ++b) {
      if (bus[i] >= 0 && bus[i] != b) continue;
      ok = readTemp(g_ow[b], roms[i], t, crc);
      if (ok) bus[i] = b;
    }
    Lock l;
    if (gen != g_cfg_gen || i >= g_cfg.n_sensors || g_cfg.sensors[i].rom != roms[i]) return;  // config changed
    SensorLive& s = g_live[i];
    s.reads++;
    if (crc) s.crc_errors++;
    if (ok) {
      s.valid = true;
      s.temp_c = t;
      s.fails = 0;
      s.bus = bus[i];
      s.last_ok_ms = nowMs();
    } else if (++s.fails >= kStaleAfterReadings) {
      s.valid = false;
    }
  }
  Lock l;
  g_cycles++;
  bump();
}

// ---- valves -----------------------------------------------------------------

void pollValves() {
  bool changed = false;
  {
    Lock l;
    for (size_t i = 0; i < kMaxValves; ++i) {
      if (kValvePins[i] < 0 || !g_cfg.valves[i].used) continue;
      bool v = digitalRead(kValvePins[i]) == HIGH;
      if (g_cfg.valves[i].invert) v = !v;
      if (v == g_valve_on[i]) {
        g_valve_cnt[i] = 0;
      } else if (++g_valve_cnt[i] >= kValveDebounce) {
        g_valve_on[i] = v;
        g_valve_cnt[i] = 0;
        changed = true;
      }
    }
  }
  if (changed) bump();
}

void task(void*) {
  for (size_t i = 0; i < kMaxValves; ++i)
    if (kValvePins[i] >= 0) pinMode(kValvePins[i], INPUT);  // external pull-downs on the board
  // First valve state without debounce delay.
  {
    Lock l;
    for (size_t i = 0; i < kMaxValves; ++i)
      if (kValvePins[i] >= 0) g_valve_on[i] = (digitalRead(kValvePins[i]) == HIGH) != g_cfg.valves[i].invert;
  }
  uint32_t next_cycle = nowMs() + 2000;
  for (;;) {
    bool en;
    uint16_t interval;
    {
      Lock l;
      en = g_cfg.enabled;
      interval = g_cfg.interval_s;
    }
    pollValves();
    const uint32_t now = nowMs();
    if (en && (g_scan_req || now - g_last_scan_ms >= kRescanEveryMs)) {
      g_scan_req = false;
      scanBuses();
    }
    if (en && static_cast<int32_t>(now - next_cycle) >= 0) {
      next_cycle = now + interval * 1000UL;
      startConversion();
      // keep polling the valves during the conversion
      const uint32_t until = nowMs() + kConversionMs;
      while (static_cast<int32_t>(nowMs() - until) < 0) {
        vTaskDelay(pdMS_TO_TICKS(kValvePollMs));
        pollValves();
      }
      readAll();
    }
    vTaskDelay(pdMS_TO_TICKS(kValvePollMs));
  }
}

int findSensor(const Config& c, uint64_t rom) {
  for (size_t i = 0; i < c.n_sensors; ++i)
    if (c.sensors[i].rom == rom) return static_cast<int>(i);
  return -1;
}

}  // namespace

void begin() {
  if (g_started) return;
  {
    Lock l;
    load(g_cfg);
    g_cfg_gen++;
  }
  g_started = xTaskCreatePinnedToCore(task, "fbh", 4096, nullptr, 2, nullptr, 0) == pdPASS;
  api::serialLog(g_started ? "info" : "error", "fbh: %s (VL GPIO%d, RL GPIO%d)", g_started ? "started" : "task start failed",
                 FBH_OW_VL, FBH_OW_RL);
}

bool enabled() {
  Lock l;
  return g_started && g_cfg.enabled;
}

uint32_t generation() { return g_gen; }

Result requestScan() {
  if (!g_started) return {"unavailable", "FBH task not running"};
  g_scan_req = true;
  return {};
}

void fillStatus(JsonObject o) {
  Lock l;
  char h[17];
  o["available"] = g_started;
  o["enabled"] = g_cfg.enabled;
  o["cycles"] = g_cycles;
  if (g_last_scan_ms) o["last_scan_ago_s"] = (nowMs() - g_last_scan_ms) / 1000; else o["last_scan_ago_s"] = nullptr;
  JsonArray buses = o["buses"].to<JsonArray>();
  for (uint8_t b = 0; b < 2; ++b) {
    JsonObject e = buses.add<JsonObject>();
    e["name"] = kBusNames[b];
    e["gpio"] = kBusPins[b];
    e["presence"] = g_bus_present[b];
    uint32_t cnt = 0;
    for (size_t j = 0; j < g_n_found; ++j) cnt += g_found[j].bus == b;
    e["found"] = cnt;
  }
  JsonArray s = o["sensors"].to<JsonArray>();
  for (size_t i = 0; i < g_cfg.n_sensors; ++i) {
    const SensorLive& L = g_live[i];
    JsonObject e = s.add<JsonObject>();
    romHex(g_cfg.sensors[i].rom, h);
    e["rom"] = h;
    e["name"] = g_cfg.sensors[i].name;
    e["bus"] = L.bus >= 0 ? kBusNames[L.bus] : nullptr;
    if (L.valid) e["temp_c"] = roundf(L.temp_c * 100) / 100; else e["temp_c"] = nullptr;
    e["state"] = L.valid ? "ok" : (L.bus < 0 && g_last_scan_ms ? "missing" : (L.reads ? "error" : "waiting"));
    e["reads"] = L.reads;
    e["crc_errors"] = L.crc_errors;
    if (L.last_ok_ms) e["age_s"] = (nowMs() - L.last_ok_ms) / 1000; else e["age_s"] = nullptr;
  }
  JsonArray u = o["unassigned"].to<JsonArray>();
  for (size_t j = 0; j < g_n_found; ++j) {
    if (findSensor(g_cfg, g_found[j].rom) >= 0) continue;
    JsonObject e = u.add<JsonObject>();
    romHex(g_found[j].rom, h);
    e["rom"] = h;
    e["bus"] = kBusNames[g_found[j].bus];
  }
  JsonArray k = o["circuits"].to<JsonArray>();
  for (size_t i = 0; i < g_cfg.n_circuits; ++i) {
    const CircuitCfg& c = g_cfg.circuits[i];
    JsonObject e = k.add<JsonObject>();
    e["name"] = c.name;
    const int a = c.vl ? findSensor(g_cfg, c.vl) : -1, b = c.rl ? findSensor(g_cfg, c.rl) : -1;
    if (a >= 0 && g_live[a].valid) e["vl_c"] = roundf(g_live[a].temp_c * 100) / 100; else e["vl_c"] = nullptr;
    if (b >= 0 && g_live[b].valid) e["rl_c"] = roundf(g_live[b].temp_c * 100) / 100; else e["rl_c"] = nullptr;
    if (a >= 0 && b >= 0 && g_live[a].valid && g_live[b].valid)
      e["spread_k"] = roundf((g_live[a].temp_c - g_live[b].temp_c) * 100) / 100;
    else e["spread_k"] = nullptr;
  }
  JsonArray v = o["valves"].to<JsonArray>();
  for (size_t i = 0; i < kMaxValves; ++i) {
    JsonObject e = v.add<JsonObject>();
    e["channel"] = i + 1;
    e["name"] = g_cfg.valves[i].name;
    e["gpio"] = kValvePins[i];
    e["used"] = g_cfg.valves[i].used;
    if (g_cfg.valves[i].used) e["on"] = g_valve_on[i]; else e["on"] = nullptr;
  }
  toJson(g_cfg, o["config"].to<JsonObject>());
}

Result applyConfig(JsonObjectConst in) {
  Config base, next;
  {
    Lock l;
    base = g_cfg;
  }
  const Result r = fromJson(in, base, next);
  if (r.code) return r;
  if (!save(next)) return {"storage_error", "could not write NVS"};
  {
    Lock l;
    // keep live values of sensors that stay configured
    SensorLive live[kMaxSensors];
    for (size_t i = 0; i < next.n_sensors; ++i) {
      const int old = findSensor(g_cfg, next.sensors[i].rom);
      live[i] = old >= 0 ? g_live[old] : SensorLive{};
      if (old < 0)
        for (size_t j = 0; j < g_n_found; ++j)
          if (g_found[j].rom == next.sensors[i].rom) live[i].bus = g_found[j].bus;
    }
    memcpy(g_live, live, sizeof(live));
    g_cfg = next;
    g_cfg_gen++;
  }
  bump();
  api::serialLog("info", "fbh: configuration saved (%u sensors, %u circuits)", static_cast<unsigned>(next.n_sensors),
                 static_cast<unsigned>(next.n_circuits));
  return {};
}

void snapshot(Snapshot& s) {
  Lock l;
  s.gen = g_gen;
  s.cfg_gen = g_cfg_gen;
  char h[17];
  s.n_sensors = g_cfg.n_sensors;
  for (size_t i = 0; i < s.n_sensors; ++i) {
    romHex(g_cfg.sensors[i].rom, h);
    snprintf(s.sensors[i].key, sizeof(s.sensors[i].key), "t_%s", h);
    strlcpy(s.sensors[i].name, g_cfg.sensors[i].name, kNameLen);
    s.sensors[i].valid = g_live[i].valid;
    s.sensors[i].temp_c = g_live[i].temp_c;
  }
  s.n_circuits = g_cfg.n_circuits;
  for (size_t i = 0; i < s.n_circuits; ++i) {
    const CircuitCfg& c = g_cfg.circuits[i];
    snprintf(s.circuits[i].key, sizeof(s.circuits[i].key), "s%u", static_cast<unsigned>(i + 1));
    strlcpy(s.circuits[i].name, c.name, kNameLen);
    const int a = c.vl ? findSensor(g_cfg, c.vl) : -1, b = c.rl ? findSensor(g_cfg, c.rl) : -1;
    s.circuits[i].valid = a >= 0 && b >= 0 && g_live[a].valid && g_live[b].valid;
    s.circuits[i].spread_k = s.circuits[i].valid ? g_live[a].temp_c - g_live[b].temp_c : 0;
  }
  s.n_valves = kMaxValves;
  for (size_t i = 0; i < kMaxValves; ++i) {
    snprintf(s.valves[i].key, sizeof(s.valves[i].key), "v%u", static_cast<unsigned>(i + 1));
    strlcpy(s.valves[i].name, g_cfg.valves[i].name, kNameLen);
    s.valves[i].used = g_cfg.valves[i].used && g_cfg.enabled;
    s.valves[i].on = g_valve_on[i];
  }
  if (!g_cfg.enabled) {
    s.n_sensors = 0;
    s.n_circuits = 0;
  }
}

#endif  // FBH_ENABLED

}  // namespace fbh
