#include "wmbus_catalog.h"
#include "mqtt_service.h"

#include <Arduino.h>
#include <Preferences.h>
#include <PubSubClient.h>
#include <WiFi.h>
#include <esp_mac.h>
#include <string.h>
#include <sys/time.h>

#include "api/serial_api.h"
#include "board_profile.h"
#include "core/lazy_mutex.h"
#include "fbh/fbh.h"
#include "network/net_manager.h"
#include "scanner/meters.h"
#include "scanner/radio_task.h"
#include "scanner/rx_types.h"
#include "scanner/telegram_store.h"
#include "wmbus_flags.h"
#include "wmbus_header.h"
#include "wmbus_records.h"

namespace mqtt {

namespace {

// ---------------------------------------------------------------------------
// Configuration
// ---------------------------------------------------------------------------

struct Config {
  bool enabled = false;
  char host[65] = {0};
  uint16_t port = 1883;
  char user[65] = {0};
  char pass[65] = {0};       // write-only
  char client_id[33] = {0};  // empty -> default "wmbusscope-<mac6>"
  char prefix[33] = "wmbusscope";  // 0.9.18: was "wmbusradar", before "meterscope" (saved configs keep theirs)
  bool discovery = true;
  char disc_prefix[33] = "homeassistant";
  bool raw = false;          // forward own raw telegrams (for a local decoder)
};

constexpr const char* kNs = "ms_mqtt";
constexpr uint32_t kBackoffMinMs = 5000;
// 60 s: after a broker restart HA shows the broker's stale retained
// "online" until we reconnect (no LWT when the broker itself goes down);
// 5 min made that window too long (test 2026-12-03).
constexpr uint32_t kBackoffMaxMs = 60000;
constexpr uint32_t kGatewayStateEveryMs = 60000;
constexpr uint32_t kMeterPollEveryMs = 1000;
constexpr uint32_t kTestJobBase = 1000000;  // distinct from network scan job ids

SemaphoreHandle_t g_mux = nullptr;
struct Lock {
  Lock() { xSemaphoreTake(core::lazyMutex(g_mux), portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(g_mux); }
};

Config g_cfg;              // stored configuration (g_mux)
uint32_t g_cfg_gen = 1;    // incremented on every change (g_mux)
char g_node[24] = {0};     // "meterscope_<mac6>" (HA node / device id)
char g_mac6[7] = {0};
char g_default_cid[24] = {0};

inline uint32_t nowMs() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

// ---- validation -----------------------------------------------------------

bool validHost(const char* s) {
  const size_t n = strlen(s);
  if (n == 0 || n > 64) return false;
  if (s[0] == '.' || s[0] == '-' || s[n - 1] == '.' || s[n - 1] == '-') return false;
  for (size_t i = 0; i < n; ++i) {
    const char c = s[i];
    if (!(isalnum(static_cast<unsigned char>(c)) || c == '.' || c == '-')) return false;
  }
  return true;
}

bool validTopicPart(const char* s) {
  const size_t n = strlen(s);
  if (n == 0 || n > 32 || s[0] == '/' || s[n - 1] == '/') return false;
  for (size_t i = 0; i < n; ++i) {
    const char c = s[i];
    if (!(isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-' || c == '/')) return false;
    if (c == '/' && s[i + 1] == '/') return false;
  }
  return true;
}

bool validClientId(const char* s) {
  const size_t n = strlen(s);
  if (n > 32) return false;
  for (size_t i = 0; i < n; ++i) {
    const char c = s[i];
    if (!(isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '-')) return false;
  }
  return true;
}

// Printable text without control characters (UTF-8 allowed), max 64 bytes.
bool validText(const char* s) {
  const size_t n = strlen(s);
  if (n > 64) return false;
  for (size_t i = 0; i < n; ++i) {
    const unsigned char c = static_cast<unsigned char>(s[i]);
    if (c < 0x20 || c == 0x7F) return false;
  }
  return true;
}

void loadConfig(Config& c) {
  c = Config{};
  Preferences p;
  if (!p.begin(kNs, true)) return;  // namespace missing: defaults
  c.enabled = p.getBool("en", false);
  p.getString("host", c.host, sizeof(c.host));
  c.port = p.getUShort("port", 1883);
  p.getString("user", c.user, sizeof(c.user));
  p.getString("pass", c.pass, sizeof(c.pass));
  p.getString("cid", c.client_id, sizeof(c.client_id));
  if (p.isKey("pfx")) p.getString("pfx", c.prefix, sizeof(c.prefix));
  c.discovery = p.getBool("disc", true);
  if (p.isKey("dpfx")) p.getString("dpfx", c.disc_prefix, sizeof(c.disc_prefix));
  c.raw = p.getBool("raw", false);
  p.end();
  // Defensive: a corrupt entry must not break topic construction.
  if (!validTopicPart(c.prefix)) strlcpy(c.prefix, "wmbusscope", sizeof(c.prefix));
  if (!validTopicPart(c.disc_prefix)) strlcpy(c.disc_prefix, "homeassistant", sizeof(c.disc_prefix));
  if (!validClientId(c.client_id)) c.client_id[0] = 0;
  if (c.port == 0) c.port = 1883;
}

bool saveConfig(const Config& c) {
  Preferences p;
  if (!p.begin(kNs, false)) return false;
  bool ok = p.putBool("en", c.enabled) == 1;
  ok = ok && p.putString("host", c.host) == strlen(c.host);
  ok = ok && p.putUShort("port", c.port) == 2;
  ok = ok && p.putString("user", c.user) == strlen(c.user);
  ok = ok && p.putString("pass", c.pass) == strlen(c.pass);
  ok = ok && p.putString("cid", c.client_id) == strlen(c.client_id);
  ok = ok && p.putString("pfx", c.prefix) == strlen(c.prefix);
  ok = ok && p.putBool("disc", c.discovery) == 1;
  ok = ok && p.putString("dpfx", c.disc_prefix) == strlen(c.disc_prefix);
  ok = ok && p.putBool("raw", c.raw) == 1;
  p.end();
  return ok;
}

// Merge `in` into a copy of `base`. Shared by applyConfig and startTest.
Result buildCandidate(JsonObjectConst in, const Config& base, Config& c) {
  c = base;
  auto str = [&](const char* key, char* dst, size_t cap, bool (*valid)(const char*), const char* msg) -> Result {
    JsonVariantConst v = in[key];
    if (v.isNull()) return {};
    if (!v.is<const char*>()) return {"invalid_argument", msg};
    const char* s = v.as<const char*>();
    if (strlen(s) >= cap || !valid(s)) return {"invalid_argument", msg};
    strlcpy(dst, s, cap);
    return {};
  };
  auto flag = [&](const char* key, bool& dst) -> Result {
    JsonVariantConst v = in[key];
    if (v.isNull()) return {};
    if (!v.is<bool>()) return {"invalid_argument", "boolean expected"};
    dst = v.as<bool>();
    return {};
  };
  Result r;
  if ((r = flag("enabled", c.enabled)).code) return r;
  if ((r = flag("discovery", c.discovery)).code) return r;
  if ((r = flag("raw_telegrams", c.raw)).code) return r;
  if (!in["host"].isNull() && in["host"].is<const char*>() && !*in["host"].as<const char*>()) {
    c.host[0] = 0;  // explicit empty host = not configured
  } else if ((r = str("host", c.host, sizeof(c.host), validHost, "host: hostname or IPv4 address, max. 64 characters")).code) {
    return r;
  }
  if (!in["port"].isNull()) {
    if (!in["port"].is<int>() || in["port"].as<int>() < 1 || in["port"].as<int>() > 65535)
      return {"invalid_argument", "port: 1..65535"};
    c.port = static_cast<uint16_t>(in["port"].as<int>());
  }
  if ((r = str("username", c.user, sizeof(c.user), validText, "username: max. 64 characters, no control characters")).code)
    return r;
  if ((r = str("client_id", c.client_id, sizeof(c.client_id), validClientId, "client_id: max. 32 characters A-Z a-z 0-9 _ -")).code)
    return r;
  if ((r = str("topic_prefix", c.prefix, sizeof(c.prefix), validTopicPart, "topic_prefix: 1..32 characters A-Z a-z 0-9 _ - /, no wildcards")).code)
    return r;
  if ((r = str("discovery_prefix", c.disc_prefix, sizeof(c.disc_prefix), validTopicPart, "discovery_prefix: 1..32 characters A-Z a-z 0-9 _ - /")).code)
    return r;

  // Password: write-only. Empty/absent = unchanged; password_clear deletes it.
  bool pass_given = false;
  JsonVariantConst pv = in["password"];
  if (!pv.isNull()) {
    if (!pv.is<const char*>()) return {"invalid_argument", "password: string expected"};
    const char* s = pv.as<const char*>();
    if (*s) {
      if (strlen(s) >= sizeof(c.pass) || !validText(s))
        return {"invalid_argument", "password: max. 64 characters, no control characters"};
      strlcpy(c.pass, s, sizeof(c.pass));
      pass_given = true;
    }
  }
  bool clear = false;
  if ((r = flag("password_clear", clear)).code) return r;
  if (clear) c.pass[0] = 0;
  // A stored password is only ever sent to the broker it was entered for (D14).
  const bool target_changed = strcmp(c.host, base.host) != 0 || c.port != base.port || strcmp(c.user, base.user) != 0;
  if (base.pass[0] && target_changed && !pass_given && !clear)
    return {"password_required",
            "broker host, port or user changed: enter the password again (or set password_clear)"};
  if (c.enabled && !c.host[0]) return {"invalid_argument", "host required when MQTT is enabled"};
  return {};
}

// ---------------------------------------------------------------------------
// Runtime state (task-owned unless noted)
// ---------------------------------------------------------------------------

enum class State : uint8_t { Disabled, WaitingNetwork, Connecting, Connected, Error };

struct Stats {
  volatile State state = State::Disabled;
  const char* last_error = nullptr;  // static strings only
  uint32_t connects = 0, disconnects = 0, connect_failures = 0;
  uint32_t published = 0, publish_failed = 0;
  uint32_t discovery_messages = 0;
  uint32_t raw_published = 0, raw_dropped = 0;
  uint32_t connected_since_ms = 0;
  uint32_t next_try_ms = 0;
  uint32_t backoff_ms = kBackoffMinMs;
  bool network_was_up = false;
  volatile uint32_t down_since_ms = 0;  // enabled and not connected since (0 = n/a)
};
Stats g_st;

struct TestJob {
  uint32_t id = 0;
  uint8_t phase = 0;  // 0 none, 1 queued, 2 running, 3 done
  Config cfg;
  const char* code = nullptr;  // result: nullptr = ok
  const char* message = nullptr;
  uint32_t duration_ms = 0;
};
TestJob g_test;  // g_mux
uint32_t g_test_seq = 0;

WiFiClient g_net;
PubSubClient g_client(g_net);
Config g_cur;            // configuration of the current connection (task)
uint32_t g_cur_gen = 0;  // task
char g_base[64];         // "<prefix>/<mac6>"
char g_cid[33];
volatile bool g_ha_birth = false;  // HA restarted: re-announce

struct MeterPub {  // per own meter, task only
  char id[9];
  uint32_t pub_count;  // stats.updates at last state publish
  uint8_t dtype;       // device type announced (0xFF = not yet)
  char unit[8];        // unit of the announced value entity ("" = none)
  bool cfg_done;
  uint32_t ann_extras;  // announced additional entities (bit per extra slot, see kStatusBits)
};
MeterPub g_mp[scanner::kMaxMeters];
size_t g_mp_n = 0;
uint32_t g_meters_gen_seen = 0;

scanner::MeterEntry g_snap[scanner::kMaxMeters];
scanner::ExtrasSnapshot g_xs;  // extras of the meter being published (task only)
scanner::TelegramRecord g_raw[3];
uint32_t g_raw_after = 0;
bool g_raw_init = false;

char g_buf[1400];  // serialised payload (task only)

const char* stateStr(State s) {
  switch (s) {
    case State::Disabled: return "disabled";
    case State::WaitingNetwork: return "waiting_network";
    case State::Connecting: return "connecting";
    case State::Connected: return "connected";
    case State::Error: return "error";
  }
  return "unknown";
}

const char* rcString(int rc) {
  switch (rc) {
    case MQTT_CONNECTION_TIMEOUT: return "timeout";
    case MQTT_CONNECTION_LOST: return "connection_lost";
    case MQTT_CONNECT_FAILED: return "tcp_connect_failed";
    case MQTT_DISCONNECTED: return "disconnected";
    case MQTT_CONNECT_BAD_PROTOCOL: return "bad_protocol";
    case MQTT_CONNECT_BAD_CLIENT_ID: return "client_id_rejected";
    case MQTT_CONNECT_UNAVAILABLE: return "server_unavailable";
    case MQTT_CONNECT_BAD_CREDENTIALS: return "bad_credentials";
    case MQTT_CONNECT_UNAUTHORIZED: return "not_authorized";
  }
  return "error";
}

void isoUtc(int64_t ms, char* out, size_t cap) {
  const time_t sec = static_cast<time_t>(ms / 1000);
  struct tm t;
  gmtime_r(&sec, &t);
  strftime(out, cap, "%Y-%m-%dT%H:%M:%S+00:00", &t);
}

// ---- publishing -----------------------------------------------------------

bool pub(const char* topic, const char* payload, size_t len, bool retain) {
  if (!g_client.connected()) {
    g_st.publish_failed++;
    return false;
  }
  bool ok = g_client.beginPublish(topic, len, retain);
  if (ok && len) ok = g_client.write(reinterpret_cast<const uint8_t*>(payload), len) == len;
  if (ok) ok = g_client.endPublish() == 1;
  if (ok) g_st.published++;
  else g_st.publish_failed++;
  return ok;
}

bool pubJson(const char* topic, const JsonDocument& d, bool retain) {
  const size_t n = measureJson(d);
  if (n >= sizeof(g_buf)) {
    g_st.publish_failed++;
    return false;
  }
  serializeJson(d, g_buf, sizeof(g_buf));
  return pub(topic, g_buf, n, retain);
}

bool pubStr(const char* topic, const char* s, bool retain) { return pub(topic, s, strlen(s), retain); }

// Discovery comes in bursts (~15 retained messages per meter after boot).
// Sent back to back they filled the lwIP send buffers and pushed the 8-bit
// heap minimum from 10.8 KB to 4.7 KB while the web UI refreshed (0.9.1
// measurement). A short pause per message lets the broker acknowledge.
// Only called from the MQTT task (priority 2), never from the radio path.
void pubDiscovery(const char* topic, const JsonDocument& d) {
  if (pubJson(topic, d, true)) g_st.discovery_messages++;
  vTaskDelay(pdMS_TO_TICKS(40));
}

// ---- Home Assistant discovery -------------------------------------------------

const char* manufacturerName(const char* code) {
  // Short brand names; codes checked against the DLMS FLAG directory
  // (2026-12-05). Several brands send more than one code.
  static const char* const kMap[][2] = {
      {"QDS", "QUNDIS"},        {"TCH", "Techem"},        {"KAM", "Kamstrup"},   {"KAW", "Kamstrup"},
      {"EIE", "Ei Electronics"}, {"DME", "Diehl Metering"}, {"HYD", "Diehl Metering"}, {"SAP", "Diehl Metering"},
      {"SEN", "Sensus"},        {"SPX", "Sensus"},        {"ZRI", "Zenner"},     {"ZRM", "Zenner"},
      {"ITW", "Itron"},         {"IST", "ista"},          {"BMT", "BMETERS"},    {"BMP", "BMETERS"},
      {"APA", "Apator"},        {"APT", "Apator"},        {"LUG", "Landis+Gyr"}, {"EFE", "Engelmann"},
      {"ELS", "Elster"},        {"ELR", "Elster"},        {"GWF", "GWF"},        {"SON", "Sontex"},
      {"MWU", "Metrona"},       {"AXI", "Axioma"},        {"LAS", "Lansen"},     {"ELV", "Elvaco"}};
  for (const auto& m : kMap)
    if (!strcmp(m[0], code)) return m[1];
  // Full DLMS FLAG list (flash catalog) for all other manufacturers.
  if (const char* n = wmbus::manufacturerName(wmbus::encodeManufacturer(code))) return n;
  return code[0] ? code : "unbekannt";
}

const char* modelName(uint8_t t) {
  switch (t) {
    case 0x02: return "Stromzähler (wM-Bus)";
    case 0x03: return "Gaszähler (wM-Bus)";
    case 0x04: return "Wärmezähler (wM-Bus)";
    case 0x06: return "Warmwasserzähler (wM-Bus)";
    case 0x07: return "Wasserzähler (wM-Bus)";
    case 0x08: return "Heizkostenverteiler (wM-Bus)";
    case 0x15: return "Heißwasserzähler (wM-Bus)";
    case 0x16: return "Kaltwasserzähler (wM-Bus)";
    case 0x1A: return "Rauchwarnmelder (wM-Bus)";
  }
  return "wM-Bus-Gerät";
}

void addOrigin(JsonDocument& d) {
  JsonObject o = d["origin"].to<JsonObject>();
  o["name"] = "wMBusScope";
  o["sw_version"] = MS_FW_VERSION;
}

void addGatewayDevice(JsonObject dev) {
  dev["identifiers"].to<JsonArray>().add(g_node);
  dev["name"] = "wMBusScope";
  dev["manufacturer"] = "wMBusScope (DIY)";
  dev["model"] = board::kProfile.name;
  dev["sw_version"] = MS_FW_VERSION;
  if (net::staConnected()) {
    char url[40];
    snprintf(url, sizeof(url), "http://%s/", WiFi.localIP().toString().c_str());
    dev["configuration_url"] = url;
  }
  JsonArray cn = dev["connections"].to<JsonArray>();
  JsonArray mac = cn.add<JsonArray>();
  mac.add("mac");
  mac.add(WiFi.macAddress());
}

void meterNode(const char* id, char* out, size_t cap) { snprintf(out, cap, "%s_%s", g_node, id); }

void addMeterDevice(JsonObject dev, const scanner::MeterEntry& e) {
  char node[40];
  meterNode(e.cfg.id, node, sizeof(node));
  dev["identifiers"].to<JsonArray>().add(node);
  char name[40];
  if (e.cfg.name[0]) strlcpy(name, e.cfg.name, sizeof(name));
  else snprintf(name, sizeof(name), "Zähler %s", e.cfg.id);
  dev["name"] = name;
  {
    // Identified device family (catalog) if known, else the medium. Meters
    // behind a radio converter are named after the meter (identity triple).
    char man[4];
    if (!wmbus::decodeManufacturer(e.stats.ident_m, man)) strlcpy(man, e.stats.last_manufacturer, sizeof(man));
    dev["manufacturer"] = manufacturerName(man);
    const wmbus::Identification id = wmbus::identify(e.stats.ident_m, e.stats.ident_version, e.stats.ident_type);
    dev["model"] = id.certainty == wmbus::Certainty::Identified ? wmbus::familyAt(id.family).model
                                                                : modelName(e.stats.ident_type);
  }
  dev["serial_number"] = e.cfg.id;
  dev["via_device"] = g_node;
}

void topicCfg(char* out, size_t cap, const char* component, const char* node, const char* key) {
  snprintf(out, cap, "%s/%s/%s/%s/config", g_cur.disc_prefix, component, node, key);
}

struct SensorSpec {
  const char* key;
  const char* name;
  const char* tmpl;
  const char* unit;
  const char* device_class;
  const char* state_class;
  bool diagnostic;
};

constexpr SensorSpec kGatewaySensors[] = {
    {"uptime", "Laufzeit", "{{ value_json.uptime_s }}", "s", "duration", nullptr, true},
    {"wifi_rssi", "WLAN-Signal", "{{ value_json.wifi_rssi_dbm }}", "dBm", "signal_strength", "measurement", true},
    {"heap_free", "Freier Speicher", "{{ value_json.heap_free }}", "B", "data_size", "measurement", true},
    {"frames", "Empfangene Telegramme", "{{ value_json.frames }}", nullptr, nullptr, "total_increasing", true},
    {"crc_fail", "CRC-Fehler", "{{ value_json.crc_fail }}", nullptr, nullptr, "total_increasing", true},
    {"own_frames", "Eigene Telegramme", "{{ value_json.own_frames }}", nullptr, nullptr, "total_increasing", true},
    {"losses", "Empfangsverluste", "{{ value_json.losses }}", nullptr, nullptr, "total_increasing", true},
    {"ip", "IP-Adresse", "{{ value_json.ip }}", nullptr, nullptr, nullptr, true},
    {"profile", "Funkprofil", "{{ value_json.profile }}", nullptr, nullptr, nullptr, true},
};

constexpr SensorSpec kMeterSensors[] = {
    {"rssi", "Signalstärke", "{{ value_json.rssi_dbm }}", "dBm", "signal_strength", "measurement", true},
    {"last_seen", "Letzter Empfang", "{{ value_json.last_seen }}", nullptr, "timestamp", nullptr, true},
    {"count", "Empfangene Telegramme", "{{ value_json.count }}", nullptr, nullptr, "total_increasing", true},
    {"status", "Dekodierstatus", "{{ value_json.value_status }}", nullptr, nullptr, nullptr, true},
};
constexpr const char* kMeterValueKey = "value";

void fillSensor(JsonDocument& d, const SensorSpec& s, const char* uid_node, const char* state_topic) {
  char uid[64];
  snprintf(uid, sizeof(uid), "%s_%s", uid_node, s.key);
  d["name"] = s.name;
  d["unique_id"] = uid;
  d["state_topic"] = state_topic;
  d["value_template"] = s.tmpl;
  if (s.unit) d["unit_of_measurement"] = s.unit;
  if (s.device_class) d["device_class"] = s.device_class;
  if (s.state_class) d["state_class"] = s.state_class;
  if (s.diagnostic) d["entity_category"] = "diagnostic";
  addOrigin(d);
}

void announceGateway() {
  char topic[160], st[96];
  snprintf(st, sizeof(st), "%s/state", g_base);
  for (const auto& s : kGatewaySensors) {
    JsonDocument d;
    fillSensor(d, s, g_node, st);
    char avail[96];
    snprintf(avail, sizeof(avail), "%s/status", g_base);
    d["availability_topic"] = avail;
    addGatewayDevice(d["device"].to<JsonObject>());
    topicCfg(topic, sizeof(topic), "sensor", g_node, s.key);
    pubDiscovery(topic, d);
  }
  // Connectivity: reads the availability topic itself, so it has no availability.
  JsonDocument d;
  char uid[48], avail[96];
  snprintf(uid, sizeof(uid), "%s_online", g_node);
  snprintf(avail, sizeof(avail), "%s/status", g_base);
  d["name"] = "Verbindung";
  d["unique_id"] = uid;
  d["state_topic"] = avail;
  d["payload_on"] = "online";
  d["payload_off"] = "offline";
  d["device_class"] = "connectivity";
  d["entity_category"] = "diagnostic";
  addOrigin(d);
  addGatewayDevice(d["device"].to<JsonObject>());
  topicCfg(topic, sizeof(topic), "binary_sensor", g_node, "online");
  pubDiscovery(topic, d);
}


// ---- FBH (floor heating monitor, fork extension) -----------------------------
// Own HA device "Fußbodenheizung" (via the gateway). One retained state topic
// per entity: <base>/fbh/<key>. Sensors carry expire_after, so a sensor that
// stops answering becomes "unavailable" in HA instead of showing an old value.

fbh::Snapshot g_fbh;              // task only
uint32_t g_fbh_cfg_done = 0;      // cfg_gen of the last discovery (0 = none)
uint32_t g_fbh_pub_gen = 0;       // gen of the last state publish
uint32_t g_fbh_last_pub_ms = 0;
constexpr uint32_t kFbhRepublishMs = 5UL * 60UL * 1000UL;
constexpr size_t kFbhMaxKeys = fbh::kMaxSensors + fbh::kMaxCircuits + fbh::kMaxValves;
char g_fbh_keys[kFbhMaxKeys][24];  // "<component>:<key>" announced since boot
size_t g_fbh_nkeys = 0;

void fbhNode(char* out, size_t cap) { snprintf(out, cap, "%s_fbh", g_node); }

void addFbhDevice(JsonObject dev) {
  char node[40];
  fbhNode(node, sizeof(node));
  dev["identifiers"].to<JsonArray>().add(node);
  dev["name"] = "Fußbodenheizung";
  dev["manufacturer"] = "wMBusScope (DIY)";
  dev["model"] = "FHZ-Monitor (DS18B20 + Ventileingänge)";
  dev["sw_version"] = MS_FW_VERSION;
  dev["via_device"] = g_node;
}

void fbhStateTopic(char* out, size_t cap, const char* key) { snprintf(out, cap, "%s/fbh/%s", g_base, key); }

bool fbhKeyListed(const char* comp_key, const char* const* now, size_t n) {
  for (size_t i = 0; i < n; ++i)
    if (!strcmp(now[i], comp_key)) return true;
  return false;
}

void announceFbh(const fbh::Snapshot& s) {
  char node[40], topic[160], st[96], avail[96], uid[72];
  fbhNode(node, sizeof(node));
  snprintf(avail, sizeof(avail), "%s/status", g_base);
  static char cur[kFbhMaxKeys][24];
  const char* curp[kFbhMaxKeys];
  size_t ncur = 0;
  // expire: four missed cycles (interval unknown here: 30 s default, max 600 s)
  const uint32_t expire = 900;
  for (size_t i = 0; i < s.n_sensors; ++i) {
    JsonDocument d;
    fbhStateTopic(st, sizeof(st), s.sensors[i].key);
    snprintf(uid, sizeof(uid), "%s_%s", node, s.sensors[i].key);
    d["name"] = s.sensors[i].name;
    d["unique_id"] = uid;
    d["state_topic"] = st;
    d["availability_topic"] = avail;
    d["unit_of_measurement"] = "°C";
    d["device_class"] = "temperature";
    d["state_class"] = "measurement";
    d["suggested_display_precision"] = 2;
    d["expire_after"] = expire;
    addOrigin(d);
    addFbhDevice(d["device"].to<JsonObject>());
    topicCfg(topic, sizeof(topic), "sensor", node, s.sensors[i].key);
    pubDiscovery(topic, d);
    snprintf(cur[ncur], 24, "sensor:%s", s.sensors[i].key);
    curp[ncur] = cur[ncur];
    ncur++;
  }
  for (size_t i = 0; i < s.n_circuits; ++i) {
    JsonDocument d;
    char name[48];
    snprintf(name, sizeof(name), "Spreizung %s", s.circuits[i].name);
    fbhStateTopic(st, sizeof(st), s.circuits[i].key);
    snprintf(uid, sizeof(uid), "%s_%s", node, s.circuits[i].key);
    d["name"] = name;
    d["unique_id"] = uid;
    d["state_topic"] = st;
    d["availability_topic"] = avail;
    d["unit_of_measurement"] = "K";
    d["state_class"] = "measurement";
    d["suggested_display_precision"] = 1;
    d["expire_after"] = expire;
    d["icon"] = "mdi:thermometer-lines";
    addOrigin(d);
    addFbhDevice(d["device"].to<JsonObject>());
    topicCfg(topic, sizeof(topic), "sensor", node, s.circuits[i].key);
    pubDiscovery(topic, d);
    snprintf(cur[ncur], 24, "sensor:%s", s.circuits[i].key);
    curp[ncur] = cur[ncur];
    ncur++;
  }
  for (size_t i = 0; i < s.n_valves; ++i) {
    if (!s.valves[i].used) continue;
    JsonDocument d;
    char name[48];
    snprintf(name, sizeof(name), "Ventil %s", s.valves[i].name);
    fbhStateTopic(st, sizeof(st), s.valves[i].key);
    snprintf(uid, sizeof(uid), "%s_%s", node, s.valves[i].key);
    d["name"] = name;
    d["unique_id"] = uid;
    d["state_topic"] = st;
    d["availability_topic"] = avail;
    d["payload_on"] = "ON";
    d["payload_off"] = "OFF";
    d["device_class"] = "opening";
    addOrigin(d);
    addFbhDevice(d["device"].to<JsonObject>());
    topicCfg(topic, sizeof(topic), "binary_sensor", node, s.valves[i].key);
    pubDiscovery(topic, d);
    snprintf(cur[ncur], 24, "binary_sensor:%s", s.valves[i].key);
    curp[ncur] = cur[ncur];
    ncur++;
  }
  // Remove entities announced earlier (since boot) that are gone now.
  for (size_t i = 0; i < g_fbh_nkeys; ++i) {
    if (fbhKeyListed(g_fbh_keys[i], curp, ncur)) continue;
    char comp[16];
    const char* colon = strchr(g_fbh_keys[i], ':');
    if (!colon) continue;
    const size_t cl = static_cast<size_t>(colon - g_fbh_keys[i]);
    if (cl >= sizeof(comp)) continue;
    memcpy(comp, g_fbh_keys[i], cl);
    comp[cl] = 0;
    topicCfg(topic, sizeof(topic), comp, node, colon + 1);
    pub(topic, "", 0, true);
    fbhStateTopic(st, sizeof(st), colon + 1);
    pub(st, "", 0, true);
  }
  for (size_t i = 0; i < ncur; ++i) strlcpy(g_fbh_keys[i], cur[i], sizeof(g_fbh_keys[i]));
  g_fbh_nkeys = ncur;
}

void publishFbh(const fbh::Snapshot& s) {
  char st[96], v[16];
  for (size_t i = 0; i < s.n_sensors; ++i) {
    if (!s.sensors[i].valid) continue;  // expire_after turns it unavailable in HA
    fbhStateTopic(st, sizeof(st), s.sensors[i].key);
    snprintf(v, sizeof(v), "%.2f", s.sensors[i].temp_c);
    pubStr(st, v, true);
  }
  for (size_t i = 0; i < s.n_circuits; ++i) {
    if (!s.circuits[i].valid) continue;
    fbhStateTopic(st, sizeof(st), s.circuits[i].key);
    snprintf(v, sizeof(v), "%.2f", s.circuits[i].spread_k);
    pubStr(st, v, true);
  }
  for (size_t i = 0; i < s.n_valves; ++i) {
    if (!s.valves[i].used) continue;
    fbhStateTopic(st, sizeof(st), s.valves[i].key);
    pubStr(st, s.valves[i].on ? "ON" : "OFF", true);
  }
}

// Called about every second from the MQTT task while connected.
void pollFbh(bool force) {
  if (!fbh::enabled() && g_fbh_nkeys == 0) return;
  const uint32_t gen = fbh::generation();
  const uint32_t now = nowMs();
  if (!force && gen == g_fbh_pub_gen && now - g_fbh_last_pub_ms < kFbhRepublishMs) return;
  fbh::snapshot(g_fbh);
  if (g_cur.discovery && (force || g_fbh.cfg_gen != g_fbh_cfg_done)) {
    announceFbh(g_fbh);
    g_fbh_cfg_done = g_fbh.cfg_gen;
  }
  publishFbh(g_fbh);
  g_fbh_pub_gen = g_fbh.gen;
  g_fbh_last_pub_ms = now;
}

void removeGateway(const char* disc_prefix) {
  char topic[160];
  for (const auto& s : kGatewaySensors) {
    snprintf(topic, sizeof(topic), "%s/sensor/%s/%s/config", disc_prefix, g_node, s.key);
    pub(topic, "", 0, true);
  }
  snprintf(topic, sizeof(topic), "%s/binary_sensor/%s/online/config", disc_prefix, g_node);
  pub(topic, "", 0, true);
}

const char* valueDeviceClass(const scanner::MeterEntry& e) {
  const auto q = static_cast<wmbus::Quantity>(e.stats.value.quantity);
  const uint8_t t = e.stats.ident_type;
  if (q == wmbus::Quantity::Energy) return "energy";
  if (q == wmbus::Quantity::Volume) {
    if (t == 0x03) return "gas";
    if (t == 0x06 || t == 0x07 || t == 0x15 || t == 0x16) return "water";
  }
  return nullptr;  // e.g. heat cost allocator units: no HA device class
}

bool freshValue(const scanner::MeterEntry& e) { return e.stats.value.has_value && !e.stats.value.restored; }

// Received since boot: by telegram, or taken over from the device list.
bool seen(const scanner::MeterEntry& e) { return e.stats.count > 0 || e.stats.seeded; }

void announceMeter(const scanner::MeterEntry& e, MeterPub& mp) {
  char node[40], topic[160], st[96], avail[96];
  meterNode(e.cfg.id, node, sizeof(node));
  snprintf(avail, sizeof(avail), "%s/status", g_base);
  snprintf(st, sizeof(st), "%s/meter/%s/state", g_base, e.cfg.id);
  for (const auto& s : kMeterSensors) {
    JsonDocument d;
    fillSensor(d, s, node, st);
    d["availability_topic"] = avail;
    addMeterDevice(d["device"].to<JsonObject>(), e);
    topicCfg(topic, sizeof(topic), "sensor", node, s.key);
    pubDiscovery(topic, d);
  }
  mp.unit[0] = 0;
  if (freshValue(e)) {
    // Primary reading: only cumulative quantities are decoded as primary
    // value (volume, energy, HCA), hence total_increasing.
    char vt[96];
    snprintf(vt, sizeof(vt), "%s/meter/%s/value", g_base, e.cfg.id);
    const SensorSpec vs = {kMeterValueKey, "Zählerstand", "{{ value_json.value }}", e.stats.value.unit,
                           valueDeviceClass(e), "total_increasing", false};
    JsonDocument d;
    fillSensor(d, vs, node, vt);
    d["json_attributes_topic"] = vt;
    d["availability_topic"] = avail;
    if (!strcmp(e.stats.value.unit, "m³")) d["suggested_display_precision"] = 3;
    addMeterDevice(d["device"].to<JsonObject>(), e);
    topicCfg(topic, sizeof(topic), "sensor", node, kMeterValueKey);
    pubDiscovery(topic, d);
    strlcpy(mp.unit, e.stats.value.unit, sizeof(mp.unit));
  }
  mp.dtype = e.stats.ident_type;
  mp.cfg_done = true;
  mp.ann_extras = 0;  // (re)announce additional entities with the next publish
}

// ---- additional values (wmbus::Extra slots) -----------------------------------
// Fixed catalogue: entities are announced when their slot first carries
// data; removal iterates the whole catalogue, so nothing has to be stored.
struct ExtraSpec {
  const char* name;
  bool numeric;      // number (else date)
  bool cumulative;   // stored meter reading: device class of the primary value
  bool diagnostic;
};
constexpr ExtraSpec kExtraSpecs[wmbus::kExtraCount] = {
    {"Stichtagswert", true, true, false},       // DueValue
    {"Stichtag", false, false, false},          // DueDate
    {"Monatswert", true, true, false},          // MonthValue
    {"Monatsstichtag", false, false, false},    // MonthDate
    {"Volumen", true, false, false},            // Volume
    {"Durchfluss", true, false, false},         // Flow
    {"Vorlauftemperatur", true, false, false},  // FlowTemp
    {"Rücklauftemperatur", true, false, false}, // ReturnTemp
    {"Temperaturdifferenz", true, false, false},// TempDiff
    {"Externe Temperatur", true, false, false}, // ExtTemp
    {"Leistung", true, false, false},           // Power
    {"Fehlerdatum", false, false, true},        // ErrorDate
    {"Batterie Restlaufzeit", true, false, true},  // BatteryDays
    {"Batterie", true, false, true},               // BatteryPercent
    {"Batteriespannung", true, false, true},       // BatteryVoltage
};
constexpr uint32_t kBitBattery = 1u << 30;  // binary_sensor: TPL status bit or manufacturer battery flag
constexpr uint32_t kBitProblem = 1u << 31;

uint32_t extrasMask(const scanner::ExtrasSnapshot& x) {
  uint32_t m = 0;
  for (size_t k = 0; k < wmbus::kExtraCount; ++k)
    if (x.v[k].present) m |= 1u << k;
  if (x.has_status) m |= kBitBattery | kBitProblem;
  if (x.battery_known) m |= kBitBattery;
  return m;
}

const char* extraDeviceClass(const scanner::MeterEntry& e, size_t k, const char* unit, const char** state_class) {
  *state_class = nullptr;
  const auto slot = static_cast<wmbus::Extra>(k);
  if (!kExtraSpecs[k].numeric) return "date";
  if (kExtraSpecs[k].cumulative) return valueDeviceClass(e);  // historic reading: no state class
  switch (slot) {
    case wmbus::Extra::Volume:
      *state_class = "total_increasing";
      return !strcmp(unit, "m³") ? "water" : nullptr;
    case wmbus::Extra::Flow:
      *state_class = "measurement";
      return !strcmp(unit, "m³/h") ? "volume_flow_rate" : nullptr;
    case wmbus::Extra::FlowTemp:
    case wmbus::Extra::ReturnTemp:
    case wmbus::Extra::ExtTemp:
      *state_class = "measurement";
      return "temperature";
    case wmbus::Extra::TempDiff:
      *state_class = "measurement";
      return nullptr;
    case wmbus::Extra::Power:
      *state_class = "measurement";
      return !strcmp(unit, "kW") ? "power" : nullptr;
    case wmbus::Extra::BatteryDays:
      *state_class = "measurement";
      return !strcmp(unit, "d") ? "duration" : nullptr;
    case wmbus::Extra::BatteryPercent:
      *state_class = "measurement";
      return "battery";
    case wmbus::Extra::BatteryVoltage:
      *state_class = "measurement";
      return !strcmp(unit, "V") ? "voltage" : nullptr;
    default:
      return nullptr;
  }
}

void announceExtras(const scanner::MeterEntry& e, const scanner::ExtrasSnapshot& x, uint32_t mask) {
  char node[40], topic[160], st[96], avail[96], tmpl[96], uid[72];
  meterNode(e.cfg.id, node, sizeof(node));
  snprintf(avail, sizeof(avail), "%s/status", g_base);
  snprintf(st, sizeof(st), "%s/meter/%s/extra", g_base, e.cfg.id);
  for (size_t k = 0; k < wmbus::kExtraCount; ++k) {
    if (!(mask & (1u << k))) continue;
    const char* key = wmbus::key(static_cast<wmbus::Extra>(k));
    const scanner::ExtraSnap& v = x.v[k];
    const char* sc = nullptr;
    const char* dc = extraDeviceClass(e, k, v.unit, &sc);
    snprintf(tmpl, sizeof(tmpl), "{{ value_json.%s }}", key);
    const SensorSpec s = {key, kExtraSpecs[k].name, tmpl, kExtraSpecs[k].numeric ? v.unit : nullptr, dc, sc,
                          kExtraSpecs[k].diagnostic};
    JsonDocument d;
    fillSensor(d, s, node, st);
    d["availability_topic"] = avail;
    if (kExtraSpecs[k].numeric && !strcmp(v.unit, "m³")) d["suggested_display_precision"] = 3;
    addMeterDevice(d["device"].to<JsonObject>(), e);
    topicCfg(topic, sizeof(topic), "sensor", node, key);
    pubDiscovery(topic, d);
  }
  struct Bin { uint32_t bit; const char* key; const char* name; const char* dc; const char* tmpl; };
  static const Bin bins[] = {
      {kBitBattery, "battery_low", "Batterie schwach", "battery", "{{ 'ON' if value_json.battery_low else 'OFF' }}"},
      {kBitProblem, "problem", "Störung", "problem",
       "{{ 'ON' if value_json.status.permanent_error or value_json.status.temporary_error or "
       "value_json.status.application in ['error', 'abnormal'] else 'OFF' }}"},
  };
  for (const Bin& b : bins) {
    if (!(mask & b.bit)) continue;
    JsonDocument d;
    snprintf(uid, sizeof(uid), "%s_%s", node, b.key);
    d["name"] = b.name;
    d["unique_id"] = uid;
    d["state_topic"] = st;
    d["value_template"] = b.tmpl;
    d["device_class"] = b.dc;
    d["entity_category"] = "diagnostic";
    d["availability_topic"] = avail;
    addOrigin(d);
    addMeterDevice(d["device"].to<JsonObject>(), e);
    topicCfg(topic, sizeof(topic), "binary_sensor", node, b.key);
    pubDiscovery(topic, d);
  }
}

// Remove all discovery entries and retained topics of a meter.
void removeMeter(const char* id, const char* disc_prefix) {
  char node[40], topic[160];
  meterNode(id, node, sizeof(node));
  for (const auto& s : kMeterSensors) {
    snprintf(topic, sizeof(topic), "%s/sensor/%s/%s/config", disc_prefix, node, s.key);
    pub(topic, "", 0, true);
  }
  snprintf(topic, sizeof(topic), "%s/sensor/%s/%s/config", disc_prefix, node, kMeterValueKey);
  pub(topic, "", 0, true);
  snprintf(topic, sizeof(topic), "%s/meter/%s/state", g_base, id);
  pub(topic, "", 0, true);
  snprintf(topic, sizeof(topic), "%s/meter/%s/value", g_base, id);
  pub(topic, "", 0, true);
  for (size_t k = 0; k < wmbus::kExtraCount; ++k) {
    snprintf(topic, sizeof(topic), "%s/sensor/%s/%s/config", disc_prefix, node, wmbus::key(static_cast<wmbus::Extra>(k)));
    pub(topic, "", 0, true);
  }
  for (const char* b : {"battery_low", "problem"}) {
    snprintf(topic, sizeof(topic), "%s/binary_sensor/%s/%s/config", disc_prefix, node, b);
    pub(topic, "", 0, true);
  }
  snprintf(topic, sizeof(topic), "%s/meter/%s/extra", g_base, id);
  pub(topic, "", 0, true);
}

// ---- announced meters (NVS, written only when the set changes) ----------------

void loadAnnounced(char* out, size_t cap) {
  out[0] = 0;
  Preferences p;
  if (p.begin(kNs, true)) {
    p.getString("ann", out, cap);
    p.end();
  }
}

void saveAnnounced(const char* s) {
  char cur[96];
  loadAnnounced(cur, sizeof(cur));
  if (!strcmp(cur, s)) return;
  Preferences p;
  if (p.begin(kNs, false)) {
    p.putString("ann", s);
    p.end();
  }
}

bool listHas(const char* list, const char* id) {
  for (const char* p = list; *p;) {
    if (!strncmp(p, id, 8) && (p[8] == ',' || p[8] == 0)) return true;
    const char* c = strchr(p, ',');
    if (!c) break;
    p = c + 1;
  }
  return false;
}

void listAdd(char* list, size_t cap, const char* id) {
  if (listHas(list, id)) return;
  if (strlen(list) + 10 >= cap) return;
  if (*list) strlcat(list, ",", cap);
  strlcat(list, id, cap);
}

MeterPub& meterPub(const char* id) {
  for (size_t i = 0; i < g_mp_n; ++i)
    if (!strcmp(g_mp[i].id, id)) return g_mp[i];
  if (g_mp_n == scanner::kMaxMeters) g_mp_n = 0;  // cannot happen (whitelist max)
  MeterPub& m = g_mp[g_mp_n++];
  m = MeterPub{};
  strlcpy(m.id, id, sizeof(m.id));
  m.dtype = 0xFF;
  return m;
}

// Full discovery sync: remove meters that left the whitelist, (re)announce
// every meter seen since boot. Unseen meters keep their retained entries.
void syncDiscovery(size_t n) {
  if (!g_cur.discovery) return;
  char ann[96], next[96] = {0};
  loadAnnounced(ann, sizeof(ann));
  for (const char* p = ann; *p;) {
    char id[9] = {0};
    strncpy(id, p, 8);
    bool present = false;
    for (size_t i = 0; i < n; ++i) present = present || !strcmp(g_snap[i].cfg.id, id);
    if (!present && strlen(id) == 8) removeMeter(id, g_cur.disc_prefix);
    else if (present) listAdd(next, sizeof(next), id);
    const char* c = strchr(p, ',');
    if (!c) break;
    p = c + 1;
  }
  // Forget task state of removed meters.
  size_t k = 0;
  for (size_t i = 0; i < g_mp_n; ++i) {
    bool present = false;
    for (size_t j = 0; j < n; ++j) present = present || !strcmp(g_snap[j].cfg.id, g_mp[i].id);
    if (present) g_mp[k++] = g_mp[i];
  }
  g_mp_n = k;
  for (size_t i = 0; i < n; ++i) {
    if (!seen(g_snap[i])) continue;
    announceMeter(g_snap[i], meterPub(g_snap[i].cfg.id));
    listAdd(next, sizeof(next), g_snap[i].cfg.id);
  }
  saveAnnounced(next);
}

void removeAllDiscovery(const Config& old) {
  removeGateway(old.disc_prefix);
  char ann[96];
  loadAnnounced(ann, sizeof(ann));
  for (const char* p = ann; *p;) {
    char id[9] = {0};
    strncpy(id, p, 8);
    if (strlen(id) == 8) removeMeter(id, old.disc_prefix);
    const char* c = strchr(p, ',');
    if (!c) break;
    p = c + 1;
  }
  saveAnnounced("");
  for (size_t i = 0; i < g_mp_n; ++i) g_mp[i].cfg_done = false;
  // FBH entities (announced since boot)
  char node[40], topic[160];
  fbhNode(node, sizeof(node));
  for (size_t i = 0; i < g_fbh_nkeys; ++i) {
    const char* colon = strchr(g_fbh_keys[i], ':');
    if (!colon || colon - g_fbh_keys[i] >= 16) continue;
    char comp[16];
    memcpy(comp, g_fbh_keys[i], colon - g_fbh_keys[i]);
    comp[colon - g_fbh_keys[i]] = 0;
    snprintf(topic, sizeof(topic), "%s/%s/%s/%s/config", old.disc_prefix, comp, node, colon + 1);
    pub(topic, "", 0, true);
  }
  g_fbh_nkeys = 0;
  g_fbh_cfg_done = 0;
}

// ---- state topics ---------------------------------------------------------------

void publishGatewayState() {
  auto& c = scanner::counters();
  JsonDocument d;
  d["uptime_s"] = nowMs() / 1000;
  d["wifi_rssi_dbm"] = WiFi.RSSI();
  d["heap_free"] = ESP.getFreeHeap();
  d["frames"] = c.frames_complete.load();
  d["crc_fail"] = c.crc_fail.load();
  d["own_frames"] = c.own_frames.load();
  d["losses"] = c.fifo_overruns.load() + c.queue_drops.load();
  d["ip"] = WiFi.localIP().toString();
  const scanner::RadioStatus rs = scanner::radioStatus();
  d["profile"] = rs.profile ? rs.profile->id : "-";
  d["radio_state"] = scanner::toString(rs.state);
  char t[96];
  snprintf(t, sizeof(t), "%s/state", g_base);
  pubJson(t, d, true);
}

void publishMeter(const scanner::MeterEntry& e) {
  const scanner::MeterStats& s = e.stats;
  char t[96], ts[32];
  {
    JsonDocument d;
    const int64_t seen = net::utcMsForUptime(s.last_ms);
    if (seen > 0) {
      isoUtc(seen, ts, sizeof(ts));
      d["last_seen"] = ts;
    } else {
      d["last_seen"] = nullptr;  // time not synchronised
    }
    d["rssi_dbm"] = s.last_rssi_x2 / 2.0;
    d["count"] = s.count;
    d["crc_fail"] = s.crc_fail;
    d["mode"] = scanner::toString(static_cast<scanner::RxMode>(s.last_mode));
    d["manufacturer"] = s.last_manufacturer;
    d["version"] = s.last_version;
    if (s.last_security_mode >= 0) d["security_mode"] = s.last_security_mode;
    d["value_status"] = scanner::valueStatusString(s.value);
    snprintf(t, sizeof(t), "%s/meter/%s/state", g_base, e.cfg.id);
    pubJson(t, d, true);
  }
  // Additional values (RAM only, always from telegrams of this boot).
  if (scanner::metersExtras(e.cfg.id, g_xs) && extrasMask(g_xs)) {
    JsonDocument d;
    char b[24];
    for (size_t k = 0; k < wmbus::kExtraCount; ++k) {
      const scanner::ExtraSnap& v = g_xs.v[k];
      if (!v.present) continue;
      const char* key = wmbus::key(static_cast<wmbus::Extra>(k));
      if (v.is_date) {
        if (v.date_valid) {
          snprintf(b, sizeof(b), "%04u-%02u-%02u", v.year, v.month, v.day);
          d[key] = b;
        } else {
          d[key] = nullptr;  // date not set in the meter
        }
      } else {
        wmbus::formatDecimal(v.mantissa, v.exp10, b, sizeof(b));
        d[key] = serialized(String(b));
      }
    }
    if (g_xs.has_status) {
      JsonObject so = d["status"].to<JsonObject>();
      const uint8_t st = g_xs.status;
      snprintf(b, sizeof(b), "0x%02X", st);
      so["byte"] = b;
      static const char* const app[] = {"ok", "busy", "error", "abnormal"};
      so["application"] = app[st & 0x03];
      so["power_low"] = (st & 0x04) != 0;
      so["permanent_error"] = (st & 0x08) != 0;
      so["temporary_error"] = (st & 0x10) != 0;
    }
    // Battery warning from every source the device offers (TPL bit, flags).
    if (g_xs.has_status || g_xs.battery_known) d["battery_low"] = scanner::batteryWarning(g_xs);
    if (g_xs.has_flags) {
      char ft[96];
      if (wmbus::flagText(g_xs.flags_rule, g_xs.flags, ft, sizeof(ft))) d["meter_flags"] = ft;
    }
    snprintf(t, sizeof(t), "%s/meter/%s/extra", g_base, e.cfg.id);
    pubJson(t, d, true);
  }
  // The reading itself only when it was received in this boot (a restored
  // value is never re-published as fresh).
  if (!freshValue(e)) return;
  const scanner::ValueSnapshot& v = s.value;
  JsonDocument d;
  char num[32];
  wmbus::formatDecimal(v.mantissa, v.exp10, num, sizeof(num));
  d["value"] = serialized(num);  // exact decimal, JSON number
  d["unit"] = v.unit;
  d["quantity"] = wmbus::toString(static_cast<wmbus::Quantity>(v.quantity));
  if (v.has_dt) {
    char b[24];
    if (v.dt_has_time)
      snprintf(b, sizeof(b), "%04u-%02u-%02uT%02u:%02u", v.dt_year, v.dt_month, v.dt_day, v.dt_hour, v.dt_min);
    else
      snprintf(b, sizeof(b), "%04u-%02u-%02u", v.dt_year, v.dt_month, v.dt_day);
    d["meter_time"] = b;
  }
  const int64_t at = net::utcMsForUptime(v.at_ms);
  if (at > 0) {
    isoUtc(at, ts, sizeof(ts));
    d["received_at"] = ts;
  }
  snprintf(t, sizeof(t), "%s/meter/%s/value", g_base, e.cfg.id);
  pubJson(t, d, true);
}

void pollMeters(bool force_all) {
  const size_t n = scanner::metersSnapshot(g_snap, scanner::kMaxMeters);
  const uint32_t gen = scanner::metersGeneration();
  if (gen != g_meters_gen_seen || force_all) {
    g_meters_gen_seen = gen;
    syncDiscovery(n);
    if (force_all)
      for (size_t i = 0; i < g_mp_n; ++i) g_mp[i].pub_count = UINT32_MAX;
  }
  for (size_t i = 0; i < n; ++i) {
    const scanner::MeterEntry& e = g_snap[i];
    if (!seen(e)) continue;
    MeterPub& mp = meterPub(e.cfg.id);
    if (g_cur.discovery) {
      const bool unit_changed = freshValue(e) && strcmp(mp.unit, e.stats.value.unit) != 0;
      if (!mp.cfg_done || mp.dtype != e.stats.ident_type || unit_changed) {
        announceMeter(e, mp);
        char ann[96];
        loadAnnounced(ann, sizeof(ann));
        listAdd(ann, sizeof(ann), e.cfg.id);
        saveAnnounced(ann);
      }
    }
    if (mp.pub_count != e.stats.updates) {
      if (g_cur.discovery && mp.cfg_done && scanner::metersExtras(e.cfg.id, g_xs)) {
        const uint32_t m = extrasMask(g_xs);
        if (m & ~mp.ann_extras) {  // new slots carry data: announce before publishing
          announceExtras(e, g_xs, m);
          mp.ann_extras |= m;
        }
      }
      publishMeter(e);
      mp.pub_count = e.stats.updates;
    }
  }
}

void pollRaw() {
  if (!g_cur.raw) {
    g_raw_init = false;
    return;
  }
  if (!g_raw_init) {  // start with telegrams received from now on
    uint32_t o, nw;
    scanner::storeRange(o, nw);
    g_raw_after = nw;
    g_raw_init = true;
  }
  const size_t n = scanner::storeQuery(g_raw_after, -1, g_raw, 3);
  for (size_t i = 0; i < n; ++i) {
    const scanner::TelegramRecord& r = g_raw[i];
    if (r.seq > g_raw_after + 1) g_st.raw_dropped += r.seq - g_raw_after - 1;  // overwritten in the ring
    g_raw_after = r.seq;
    JsonDocument d;
    d["seq"] = r.seq;
    d["meter_id"] = r.hdr.id;
    d["manufacturer"] = r.hdr.manufacturer;
    d["rssi_dbm"] = r.rssi_dbm_x2 / 2.0;
    d["mode"] = scanner::toString(r.mode);
    d["frame_format"] = r.format == wmbus::FrameFormat::B ? "B" : "A";
    d["crc"] = r.crc == wmbus::CrcStatus::Valid ? "valid" : (r.crc == wmbus::CrcStatus::Invalid ? "invalid" : "not_checked");
    d["raw_format"] = "link_layer_with_crc";
    const int64_t at = net::utcMsForUptime(r.uptime_ms);
    if (at > 0) {
      char ts[32];
      isoUtc(at, ts, sizeof(ts));
      d["received_at"] = ts;
    }
    static char hex[2 * wmbus::kMaxRawFrame + 1];
    static const char* const kHex = "0123456789ABCDEF";
    size_t k = 0;
    for (size_t j = 0; j < r.raw_len && j < wmbus::kMaxRawFrame; ++j) {
      hex[k++] = kHex[r.raw[j] >> 4];
      hex[k++] = kHex[r.raw[j] & 0x0F];
    }
    hex[k] = 0;
    d["raw_hex"] = static_cast<const char*>(hex);
    char t[96];
    snprintf(t, sizeof(t), "%s/meter/%s/telegram", g_base, r.hdr.id);
    if (pubJson(t, d, false)) g_st.raw_published++;
    else g_st.raw_dropped++;
  }
}

void onMessage(char* topic, uint8_t* payload, unsigned int len) {
  // Only subscription: <discovery_prefix>/status (HA birth message).
  if (len == 6 && !memcmp(payload, "online", 6)) g_ha_birth = true;
  (void)topic;
}

// ---- connection -----------------------------------------------------------------

bool resolve(const char* host, IPAddress& ip) {
  if (ip.fromString(host)) return true;
  return WiFi.hostByName(host, ip) == 1;
}

void effectiveClientId(const Config& c, char* out, size_t cap) {
  strlcpy(out, c.client_id[0] ? c.client_id : g_default_cid, cap);
}

bool connectNow() {
  g_st.state = State::Connecting;
  IPAddress ip;
  if (!resolve(g_cur.host, ip)) {
    g_st.last_error = "dns_failed";
    return false;
  }
  effectiveClientId(g_cur, g_cid, sizeof(g_cid));
  snprintf(g_base, sizeof(g_base), "%s/%s", g_cur.prefix, g_mac6);
  char will[96];
  snprintf(will, sizeof(will), "%s/status", g_base);
  g_client.setServer(ip, g_cur.port);
  const char* user = g_cur.user[0] ? g_cur.user : nullptr;
  const char* pass = (user && g_cur.pass[0]) ? g_cur.pass : nullptr;
  if (!g_client.connect(g_cid, user, pass, will, 1, true, "offline", true)) {
    g_st.last_error = rcString(g_client.state());
    return false;
  }
  return true;
}

void onConnected() {
  g_st.state = State::Connected;
  g_st.last_error = nullptr;
  g_st.connects++;
  g_st.connected_since_ms = nowMs();
  g_st.backoff_ms = kBackoffMinMs;
  api::serialLog("info", "mqtt: connected");
  char t[96];
  snprintf(t, sizeof(t), "%s/status", g_base);
  pubStr(t, "online", true);
  if (g_cur.discovery) {
    char sub[48];
    snprintf(sub, sizeof(sub), "%s/status", g_cur.disc_prefix);
    g_client.subscribe(sub);
    announceGateway();
  }
  for (size_t i = 0; i < g_mp_n; ++i) g_mp[i].cfg_done = false;
  publishGatewayState();
  pollMeters(true);
  pollFbh(true);
}

void disconnectClean() {
  if (g_client.connected()) {
    char t[96];
    snprintf(t, sizeof(t), "%s/status", g_base);
    pubStr(t, "offline", true);
    g_client.disconnect();
  }
}

void runTest() {
  Config c;
  {
    Lock l;
    if (g_test.phase != 1) return;
    g_test.phase = 2;
    c = g_test.cfg;
  }
  const uint32_t t0 = nowMs();
  const char* code = nullptr;
  const char* msg = "connected and authenticated";
  if (!net::staConnected()) {
    code = "no_network";
    msg = "no WLAN connection (station mode)";
  } else {
    IPAddress ip;
    if (!resolve(c.host, ip)) {
      code = "dns_failed";
      msg = "broker host name could not be resolved";
    } else {
      WiFiClient net;
      PubSubClient cl(net);
      cl.setServer(ip, c.port);
      cl.setSocketTimeout(5);
      char cid[40];
      effectiveClientId(c, cid, sizeof(cid) - 2);
      strlcat(cid, "-t", sizeof(cid));
      const char* user = c.user[0] ? c.user : nullptr;
      const char* pass = (user && c.pass[0]) ? c.pass : nullptr;
      if (cl.connect(cid, user, pass)) {
        cl.disconnect();
      } else {
        code = rcString(cl.state());
        msg = code;
      }
    }
  }
  Lock l;
  g_test.code = code;
  g_test.message = msg;
  g_test.duration_ms = nowMs() - t0;
  g_test.phase = 3;
  memset(g_test.cfg.pass, 0, sizeof(g_test.cfg.pass));
}

void task(void*) {
  for (;;) {
    // configuration change -> clean disconnect and reconnect
    uint32_t gen;
    Config next;
    {
      Lock l;
      gen = g_cfg_gen;
      if (gen != g_cur_gen) next = g_cfg;
    }
    if (gen != g_cur_gen) {
      if (g_client.connected()) {
        if (g_cur.discovery && (!next.discovery || strcmp(g_cur.disc_prefix, next.disc_prefix) != 0))
          removeAllDiscovery(g_cur);  // HA entities disappear when discovery is turned off
        disconnectClean();
      }
      g_cur = next;
      g_cur_gen = gen;
      g_st.backoff_ms = kBackoffMinMs;
      g_st.next_try_ms = nowMs();
      g_raw_init = false;
    }
    runTest();

    const uint32_t now = nowMs();
    const bool net_up = net::staConnected();
    if (!g_cur.enabled) {
      if (g_client.connected()) disconnectClean();
      g_st.state = State::Disabled;
    } else if (!net_up) {
      if (g_st.state == State::Connected) g_st.disconnects++;
      if (g_client.connected()) g_client.disconnect();
      g_st.state = State::WaitingNetwork;
      g_st.network_was_up = false;
    } else {
      if (!g_st.network_was_up) {  // WLAN (re)connected: try soon
        g_st.network_was_up = true;
        g_st.backoff_ms = kBackoffMinMs;
        g_st.next_try_ms = now + 2000;
      }
      if (!g_client.connected()) {
        if (g_st.state == State::Connected) {
          g_st.disconnects++;
          g_st.last_error = rcString(g_client.state());
          api::serialLog("warn", "mqtt: connection lost (%s)", g_st.last_error);
          g_st.state = State::Error;
          g_st.next_try_ms = now + g_st.backoff_ms;
        }
        if (static_cast<int32_t>(now - g_st.next_try_ms) >= 0) {
          if (connectNow()) {
            onConnected();
          } else {
            g_st.connect_failures++;
            g_st.state = State::Error;
            g_st.next_try_ms = nowMs() + g_st.backoff_ms;
            api::serialLog("warn", "mqtt: connect failed (%s), retry in %lu s", g_st.last_error,
                          static_cast<unsigned long>(g_st.backoff_ms / 1000));
            g_st.backoff_ms = g_st.backoff_ms * 2 > kBackoffMaxMs ? kBackoffMaxMs : g_st.backoff_ms * 2;
          }
        } else if (g_st.state != State::Error) {
          g_st.state = State::Connecting;
        }
      } else {
        g_client.loop();
        static uint32_t last_meter = 0, last_gw = 0;
        if (g_ha_birth) {  // Home Assistant restarted
          g_ha_birth = false;
          if (g_cur.discovery) announceGateway();
          for (size_t i = 0; i < g_mp_n; ++i) g_mp[i].cfg_done = false;
          publishGatewayState();
          pollMeters(true);
          pollFbh(true);
          last_meter = now;
        }
        if (now - last_meter >= kMeterPollEveryMs) {
          last_meter = now;
          pollMeters(false);
          pollRaw();
          pollFbh(false);
        }
        if (now - last_gw >= kGatewayStateEveryMs) {
          last_gw = now;
          publishGatewayState();
        }
      }
    }
    if (!g_cur.enabled || g_st.state == State::Connected) g_st.down_since_ms = 0;
    else if (g_st.down_since_ms == 0) g_st.down_since_ms = nowMs() | 1;
    vTaskDelay(pdMS_TO_TICKS(100));
  }
}

}  // namespace

void begin() {
  core::lazyMutex(g_mux);  // may already exist: a command can arrive first
  uint8_t mac[6];
  esp_read_mac(mac, ESP_MAC_WIFI_STA);
  snprintf(g_mac6, sizeof(g_mac6), "%02x%02x%02x", mac[3], mac[4], mac[5]);
  // Node id stays "meterscope_<mac6>" after the renames to WMBusRadar and wMBusScope (D34, D37):
  // it is the HA device identifier and part of every unique_id; changing it
  // would create new devices and orphan the history in Home Assistant.
  snprintf(g_node, sizeof(g_node), "meterscope_%s", g_mac6);
  snprintf(g_default_cid, sizeof(g_default_cid), "wmbusscope-%s", g_mac6);
  {
    Lock l;
    loadConfig(g_cfg);
    g_cfg_gen++;
  }
  g_client.setKeepAlive(30);
  g_client.setSocketTimeout(5);
  g_client.setBufferSize(512);  // topics + incoming birth message; payloads are streamed
  g_client.setCallback(onMessage);
  // Core 0 next to WiFi/lwIP, below the network task: never competes with
  // the radio (core 1, prio 20) or the processor (core 1, prio 10).
  xTaskCreatePinnedToCore(task, "mqtt", 6144, nullptr, 2, nullptr, 0);
}

void fillStatus(JsonObject o) {
  Config c;
  {
    Lock l;
    c = g_cfg;
  }
  o["enabled"] = c.enabled;
  o["host"] = c.host;
  o["port"] = c.port;
  o["username"] = c.user;
  o["password_set"] = c.pass[0] != 0;  // the password itself is never returned
  o["client_id"] = c.client_id;
  char cid[33];
  effectiveClientId(c, cid, sizeof(cid));
  o["client_id_effective"] = cid;
  o["topic_prefix"] = c.prefix;
  char base[64];
  snprintf(base, sizeof(base), "%s/%s", c.prefix, g_mac6);
  o["base_topic"] = base;
  o["discovery"] = c.discovery;
  o["discovery_prefix"] = c.disc_prefix;
  o["raw_telegrams"] = c.raw;
  o["tls"] = "not_supported";
  o["node_id"] = g_node;
  JsonObject s = o["state"].to<JsonObject>();
  s["status"] = stateStr(g_st.state);
  s["last_error"] = g_st.last_error;
  const uint32_t now = nowMs();
  if (g_st.state == State::Connected) s["connected_for_ms"] = now - g_st.connected_since_ms;
  if (g_st.down_since_ms) s["disconnected_for_ms"] = now - g_st.down_since_ms;
  if (g_st.state == State::Error && c.enabled)
    s["retry_in_ms"] = static_cast<int32_t>(g_st.next_try_ms - now) > 0 ? g_st.next_try_ms - now : 0;
  s["connects"] = g_st.connects;
  s["disconnects"] = g_st.disconnects;
  s["connect_failures"] = g_st.connect_failures;
  s["published"] = g_st.published;
  s["publish_failed"] = g_st.publish_failed;
  s["discovery_messages"] = g_st.discovery_messages;
  s["raw_published"] = g_st.raw_published;
  s["raw_dropped"] = g_st.raw_dropped;
}

Result applyConfig(JsonObjectConst in) {
  Config base, cand;
  {
    Lock l;
    base = g_cfg;
  }
  Result r = buildCandidate(in, base, cand);
  if (r.code) return r;
  if (!saveConfig(cand)) return {"storage_error", "NVS write failed"};
  Lock l;
  g_cfg = cand;
  g_cfg_gen++;
  return {};
}

uint32_t startTest(JsonObjectConst in, Result& r) {
  Config base, cand;
  {
    Lock l;
    base = g_cfg;
  }
  r = buildCandidate(in, base, cand);
  if (r.code) return 0;
  if (!cand.host[0]) {
    r = {"invalid_argument", "host required"};
    return 0;
  }
  Lock l;
  if (g_test.phase == 1 || g_test.phase == 2) {
    r = {"busy", "a connection test is already running"};
    return 0;
  }
  g_test = TestJob{};
  g_test.id = kTestJobBase + ++g_test_seq;
  g_test.phase = 1;
  g_test.cfg = cand;
  return g_test.id;
}

bool fillTestJob(uint32_t id, JsonObject o) {
  Lock l;
  if (id == 0 || id != g_test.id) return false;
  o["id"] = id;
  o["type"] = "mqtt_test";
  o["state"] = g_test.phase == 3 ? "done" : (g_test.phase == 2 ? "running" : "queued");
  if (g_test.phase == 3) {
    JsonObject res = o["result"].to<JsonObject>();
    res["ok"] = g_test.code == nullptr;
    res["code"] = g_test.code;
    res["message"] = g_test.message;
    res["duration_ms"] = g_test.duration_ms;
  }
  return true;
}

const char* stateString() { return stateStr(g_st.state); }
bool isConnected() { return g_st.state == State::Connected; }
bool enabled() {
  Lock l;
  return g_cfg.enabled;
}
bool discoveryEnabled() {
  Lock l;
  return g_cfg.enabled && g_cfg.discovery;
}
uint32_t disconnectedForMs() {
  const uint32_t since = g_st.down_since_ms;
  return since ? nowMs() - since : 0;
}

}  // namespace mqtt
