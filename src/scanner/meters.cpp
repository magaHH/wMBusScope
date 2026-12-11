#include <stddef.h>
#include <atomic>
#include "meters.h"

#include "discovery.h"

#include <Arduino.h>
#include <Preferences.h>
#include <string.h>

namespace scanner {

namespace {

constexpr uint8_t kNvsVersion = 1;

// Persisted reading per own meter (independent of the config blob so that
// the frequent value writes never touch the whitelist entry).
constexpr uint8_t kValVersion = 1;
struct PersistValue {
  char id[9];
  char unit[8];
  uint8_t has_value, has_dt, dt_has_time, quantity;
  int8_t exp10;
  uint8_t dt_month, dt_day, dt_hour, dt_min;
  uint16_t dt_year;
  int64_t mantissa;
  int64_t utc_ms;
};
struct PersistBlob {
  uint8_t version;
  uint8_t count;
  PersistValue v[kMaxMeters];
};
bool g_val_dirty = false;
bool g_val_urgent = false;  // a meter got its first reading since boot (or a restored one changed)
std::atomic<uint32_t> g_gen{1};  // whitelist generation (add/remove/rename)
uint32_t g_last_persist_ms = 0;
bool g_persisted_once = false;
PersistBlob g_blob;  // static: avoids 600 bytes on the caller's stack
struct NvsBlob {
  uint8_t version;
  uint8_t count;
  MeterConfig cfg[kMaxMeters];
};

MeterEntry g_meters[kMaxMeters];
ExtrasSnapshot g_extras[kMaxMeters];  // parallel to g_meters (RAM only)
uint8_t g_keys[kMaxMeters][16];       // parallel to g_meters; valid if stats.key_set
constexpr const char* kKeyNs = "ms_keys";

void wipe(void* p, size_t n) {
  volatile uint8_t* v = static_cast<volatile uint8_t*>(p);
  while (n--) *v++ = 0;
}
size_t g_count = 0;
SemaphoreHandle_t g_mux = nullptr;

struct Lock {
  Lock() { xSemaphoreTake(g_mux, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(g_mux); }
};

// FHZ fork: blobs are stored with only `count` entries, so their size no
// longer depends on kMaxMeters; any blob with enough bytes for its count loads.
size_t nvsBytes(size_t count) { return offsetof(NvsBlob, cfg) + count * sizeof(MeterConfig); }
size_t valBytes(size_t count) { return offsetof(PersistBlob, v) + count * sizeof(PersistValue); }

bool save() {
  static NvsBlob b;
  b = NvsBlob{};
  b.version = kNvsVersion;
  b.count = static_cast<uint8_t>(g_count);
  for (size_t i = 0; i < g_count; ++i) b.cfg[i] = g_meters[i].cfg;
  Preferences p;
  if (!p.begin("ms_meters", false)) return false;
  const size_t want = nvsBytes(b.count);
  const size_t n = p.putBytes("list", &b, want);
  p.end();
  return n == want;
}

int findLocked(const char* id) {
  for (size_t i = 0; i < g_count; ++i)
    if (strcmp(g_meters[i].cfg.id, id) == 0) return static_cast<int>(i);
  return -1;
}

}  // namespace

const char* toString(MeterResult r) {
  switch (r) {
    case MeterResult::Ok: return "ok";
    case MeterResult::Invalid: return "invalid";
    case MeterResult::Exists: return "exists";
    case MeterResult::Full: return "full";
    case MeterResult::NotFound: return "not_found";
    case MeterResult::StorageError: return "storage_error";
  }
  return "unknown";
}

// UTF-8 validation (names come from browsers/CLIs; invalid bytes would make
// every JSON response invalid – seen 2026-12-01 with a Latin-1 shell).
static bool utf8Valid(const char* s) {
  const unsigned char* p = reinterpret_cast<const unsigned char*>(s);
  while (*p) {
    int n = 0;
    if (*p < 0x80) n = 0;
    else if ((*p & 0xE0) == 0xC0 && *p >= 0xC2) n = 1;
    else if ((*p & 0xF0) == 0xE0) n = 2;
    else if ((*p & 0xF8) == 0xF0 && *p <= 0xF4) n = 3;
    else return false;
    ++p;
    for (int i = 0; i < n; ++i, ++p)
      if ((*p & 0xC0) != 0x80) return false;
  }
  return true;
}

// Copy at most cap-1 bytes without cutting a multi-byte character.
static void utf8Copy(char* dst, const char* src, size_t cap) {
  size_t n = strlen(src);
  if (n >= cap) {
    n = cap - 1;
    while (n > 0 && (static_cast<unsigned char>(src[n]) & 0xC0) == 0x80) --n;  // back to a lead byte
  }
  memcpy(dst, src, n);
  dst[n] = 0;
}

bool normaliseMeterId(const char* in, char out[9]) {
  if (in == nullptr || strlen(in) != 8) return false;
  for (int i = 0; i < 8; ++i) {
    char c = in[i];
    if (c >= 'a' && c <= 'f') c = static_cast<char>(c - 32);
    if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'F'))) return false;
    out[i] = c;
  }
  out[8] = 0;
  return true;
}

void metersBegin() {
  g_mux = xSemaphoreCreateMutex();
  Preferences p;
  if (!p.begin("ms_meters", true)) return;  // namespace absent on first boot
  static NvsBlob b;
  b = NvsBlob{};
  const size_t n = p.getBytes("list", &b, sizeof(b));
  p.end();
  if (n < nvsBytes(0) || b.version != kNvsVersion || b.count > kMaxMeters || n < nvsBytes(b.count)) return;
  for (size_t i = 0; i < b.count; ++i) {
    char id[9];
    if (!normaliseMeterId(b.cfg[i].id, id)) continue;  // drop corrupt entries
    g_meters[g_count].cfg = b.cfg[i];
    g_meters[g_count].cfg.name[sizeof(b.cfg[i].name) - 1] = 0;
    g_meters[g_count].cfg.manufacturer[3] = 0;
    g_meters[g_count].stats = MeterStats{};
    g_extras[g_count] = ExtrasSnapshot{};
    g_count++;
  }
  // AES keys (NVS key = meter id). Absent namespace = no keys.
  {
    Preferences pk;
    if (pk.begin(kKeyNs, true)) {
      for (size_t i = 0; i < g_count; ++i)
        g_meters[i].stats.key_set = pk.getBytes(g_meters[i].cfg.id, g_keys[i], 16) == 16;
      pk.end();
    }
  }
  // Restore the last persisted readings.
  Preferences pv;
  if (!pv.begin("ms_mval", true)) return;
  const size_t nv = pv.getBytes("v1", &g_blob, sizeof(g_blob));
  pv.end();
  if (nv < valBytes(0) || g_blob.version != kValVersion || g_blob.count > kMaxMeters || nv < valBytes(g_blob.count))
    return;
  for (size_t k = 0; k < g_blob.count; ++k) {
    const PersistValue& pvv = g_blob.v[k];
    if (!pvv.has_value) continue;
    for (size_t i = 0; i < g_count; ++i) {
      if (strncmp(g_meters[i].cfg.id, pvv.id, 8) != 0) continue;
      ValueSnapshot& v = g_meters[i].stats.value;
      v = ValueSnapshot{};
      v.has_value = true;
      v.restored = true;
      v.status = 0;  // DecodeResult::Ok
      v.mantissa = pvv.mantissa;
      v.exp10 = pvv.exp10;
      v.quantity = pvv.quantity;
      memcpy(v.unit, pvv.unit, sizeof(v.unit));
      v.unit[sizeof(v.unit) - 1] = 0;
      v.utc_ms = pvv.utc_ms;
      v.has_dt = pvv.has_dt;
      v.dt_has_time = pvv.dt_has_time;
      v.dt_year = pvv.dt_year;
      v.dt_month = pvv.dt_month;
      v.dt_day = pvv.dt_day;
      v.dt_hour = pvv.dt_hour;
      v.dt_min = pvv.dt_min;
    }
  }
}

bool metersPersistIfDue(bool force) {
  const uint32_t now = millis();
  {
    Lock l;
    if (!g_val_dirty) return false;
    if (!force && !g_val_urgent && g_persisted_once && now - g_last_persist_ms < kPersistIntervalMs) return false;
    g_val_urgent = false;
    g_blob = PersistBlob{};
    g_blob.version = kValVersion;
    for (size_t i = 0; i < g_count; ++i) {
      const ValueSnapshot& v = g_meters[i].stats.value;
      PersistValue& o = g_blob.v[g_blob.count++];
      memcpy(o.id, g_meters[i].cfg.id, sizeof(o.id));
      o.has_value = v.has_value;
      if (!v.has_value) continue;
      memcpy(o.unit, v.unit, sizeof(o.unit));
      o.mantissa = v.mantissa;
      o.exp10 = v.exp10;
      o.quantity = v.quantity;
      o.utc_ms = v.utc_ms;
      o.has_dt = v.has_dt;
      o.dt_has_time = v.dt_has_time;
      o.dt_year = v.dt_year;
      o.dt_month = v.dt_month;
      o.dt_day = v.dt_day;
      o.dt_hour = v.dt_hour;
      o.dt_min = v.dt_min;
    }
    g_val_dirty = false;
  }
  // Flash write outside the lock (readers must not wait for it).
  const uint32_t t0 = micros();
  Preferences p;
  bool ok = p.begin("ms_mval", false);
  if (ok) {
    const size_t want = valBytes(g_blob.count);
    ok = p.putBytes("v1", &g_blob, want) == want;
    p.end();
  }
  const uint32_t dt = micros() - t0;
  counters().value_flash_writes.fetch_add(1, std::memory_order_relaxed);
  atomicMax(counters().value_flash_write_max_us, dt);
  Lock l;
  if (!ok) g_val_dirty = true;  // retry at the next interval
  g_last_persist_ms = now;
  g_persisted_once = true;
  return ok;
}

MeterResult metersAdd(const char* id_in, const char* manufacturer, const char* name) {
  char id[9];
  if (!normaliseMeterId(id_in, id)) return MeterResult::Invalid;
  char man[4] = {0};
  if (name && !utf8Valid(name)) return MeterResult::Invalid;
  if (manufacturer && *manufacturer) {
    if (wmbus::encodeManufacturer(manufacturer) == 0) return MeterResult::Invalid;
    for (int i = 0; i < 3; ++i) man[i] = static_cast<char>(toupper(manufacturer[i]));
  }
  Lock l;
  if (findLocked(id) >= 0) return MeterResult::Exists;
  if (g_count >= kMaxMeters) return MeterResult::Full;
  g_extras[g_count] = ExtrasSnapshot{};
  MeterEntry& e = g_meters[g_count];
  e = MeterEntry{};
  memcpy(e.cfg.id, id, 9);
  memcpy(e.cfg.manufacturer, man, 4);
  if (name) utf8Copy(e.cfg.name, name, sizeof(e.cfg.name));
  g_count++;
  if (!save()) {
    g_count--;
    return MeterResult::StorageError;
  }
  g_gen++;
  return MeterResult::Ok;
}

MeterResult metersRemove(const char* id_in) {
  char id[9];
  if (!normaliseMeterId(id_in, id)) return MeterResult::Invalid;
  Lock l;
  const int i = findLocked(id);
  if (i < 0) return MeterResult::NotFound;
  {  // a removed meter also loses its key
    Preferences pk;
    if (pk.begin(kKeyNs, false)) {
      pk.remove(id);
      pk.end();
    }
  }
  for (size_t k = static_cast<size_t>(i); k + 1 < g_count; ++k) {
    g_meters[k] = g_meters[k + 1];
    g_extras[k] = g_extras[k + 1];
    memcpy(g_keys[k], g_keys[k + 1], 16);
  }
  wipe(g_keys[g_count - 1], 16);
  g_count--;
  g_val_dirty = true;  // drop its persisted reading at the next save
  g_gen++;
  return save() ? MeterResult::Ok : MeterResult::StorageError;
}

MeterResult metersRename(const char* id_in, const char* name) {
  char id[9];
  if (!normaliseMeterId(id_in, id) || name == nullptr || !utf8Valid(name)) return MeterResult::Invalid;
  Lock l;
  const int i = findLocked(id);
  if (i < 0) return MeterResult::NotFound;
  utf8Copy(g_meters[i].cfg.name, name, sizeof(g_meters[i].cfg.name));
  g_gen++;
  return save() ? MeterResult::Ok : MeterResult::StorageError;
}

bool metersSeedFromDiscovery(const char* id_in) {
  char id[9];
  if (!normaliseMeterId(id_in, id)) return false;
  char man[4] = {0};
  {
    Lock l;
    const int i = findLocked(id);
    if (i < 0) return false;
    memcpy(man, g_meters[i].cfg.manufacturer, 4);
  }
  DeviceEntry d;
  if (!discoveryFind(id, man, d)) return false;  // outside the lock: discovery has its own
  Lock l;
  const int i = findLocked(id);
  if (i < 0) return false;
  MeterStats& s = g_meters[i].stats;
  if (s.count > 0) return false;  // a real telegram arrived meanwhile
  wmbus::decodeManufacturer(d.m_field, s.last_manufacturer);
  s.last_version = d.version;
  s.last_type = d.device_type;
  s.ident_m = d.ident_m;
  s.ident_version = d.ident_version;
  s.ident_type = d.ident_type;
  s.ident_inner = d.ident_m != (d.m_field & 0x7FFF) || d.ident_version != d.version || d.ident_type != d.device_type;
  s.last_ci = d.ci;
  s.last_mode = d.mode;
  s.last_security_mode = d.security_mode;
  s.last_rssi_x2 = d.rssi_last_x2;
  s.first_ms = d.first_ms;
  s.last_ms = d.last_ms;
  if (d.value.has_value) {
    s.value = d.value;
    s.value.restored = false;
    g_val_dirty = true;   // own meter now: keep its reading across restarts
    g_val_urgent = true;
  } else if (!s.value.has_value) {
    s.value = d.value;
  }
  s.seeded = true;
  s.updates++;
  g_gen++;  // consumers (MQTT) re-read the meter
  return true;
}

uint32_t metersGeneration() { return g_gen.load();
}

MeterResult metersSetKey(const char* id_in, const uint8_t key[16]) {
  char id[9];
  if (!normaliseMeterId(id_in, id) || key == nullptr) return MeterResult::Invalid;
  Lock l;
  const int i = findLocked(id);
  if (i < 0) return MeterResult::NotFound;
  Preferences pk;
  if (!pk.begin(kKeyNs, false)) return MeterResult::StorageError;
  const bool ok = pk.putBytes(id, key, 16) == 16;
  pk.end();
  if (!ok) return MeterResult::StorageError;
  memcpy(g_keys[i], key, 16);
  g_meters[i].stats.key_set = true;
  g_meters[i].stats.updates++;
  g_gen++;
  return MeterResult::Ok;
}

MeterResult metersClearKey(const char* id_in) {
  char id[9];
  if (!normaliseMeterId(id_in, id)) return MeterResult::Invalid;
  Lock l;
  const int i = findLocked(id);
  if (i < 0) return MeterResult::NotFound;
  Preferences pk;
  if (pk.begin(kKeyNs, false)) {
    pk.remove(id);
    pk.end();
  }
  wipe(g_keys[i], 16);
  g_meters[i].stats.key_set = false;
  g_meters[i].stats.updates++;
  g_gen++;
  return MeterResult::Ok;
}

bool metersKeyByIndex(int idx, uint8_t out[16]) {
  Lock l;
  if (idx < 0 || static_cast<size_t>(idx) >= g_count || !g_meters[idx].stats.key_set) return false;
  memcpy(out, g_keys[idx], 16);
  return true;
}

bool metersKeyById(const char* id_in, uint8_t out[16]) {
  char id[9];
  if (!normaliseMeterId(id_in, id)) return false;
  Lock l;
  const int i = findLocked(id);
  if (i < 0 || !g_meters[i].stats.key_set) return false;
  memcpy(out, g_keys[i], 16);
  return true;
}

int metersMatch(const wmbus::Header& h) {
  if (!h.valid) return -1;
  Lock l;
  for (size_t i = 0; i < g_count; ++i) {
    const MeterConfig& c = g_meters[i].cfg;
    if (strcmp(c.id, h.id) != 0) continue;
    if (c.manufacturer[0] && strcmp(c.manufacturer, h.manufacturer) != 0) continue;
    return static_cast<int>(i);
  }
  return -1;
}

void metersRecord(int idx, const wmbus::Header& h, uint32_t now, int16_t rssi, uint8_t mode, bool crc_ok,
                  const ValueSnapshot* value, const wmbus::Extras* extras, uint8_t security, uint8_t driver) {
  Lock l;
  if (idx < 0 || static_cast<size_t>(idx) >= g_count) return;
  MeterStats& s = g_meters[idx].stats;
  s.updates++;
  if (!crc_ok) {
    s.crc_fail++;
    return;  // statistics only from fully valid frames
  }
  s.last_security = security;
  s.last_driver = driver;
  s.ident_m = h.ident_m;
  s.ident_version = h.ident_version;
  s.ident_type = h.ident_type;
  s.ident_inner = h.ident_inner;
  if (s.count == 0) {
    s.first_ms = now;
    s.last_version = h.version;
    s.last_type = h.device_type;
    memcpy(s.last_manufacturer, h.manufacturer, 4);
  } else {
    const uint32_t iv = now - s.last_ms;
    s.intervals_ms[s.i_head] = iv;
    s.i_head = static_cast<uint8_t>((s.i_head + 1) % kIntervalHistory);
    if (s.n_intervals < kIntervalHistory) s.n_intervals++;
    if (h.version != s.last_version || h.device_type != s.last_type || strcmp(h.manufacturer, s.last_manufacturer))
      s.address_changes++;
    s.last_version = h.version;
    s.last_type = h.device_type;
    memcpy(s.last_manufacturer, h.manufacturer, 4);
  }
  if (value) {
    if (value->has_value) {
      const bool changed = !s.value.has_value || s.value.mantissa != value->mantissa ||
                           s.value.exp10 != value->exp10 || strcmp(s.value.unit, value->unit) != 0;
      if (changed) {
        g_val_dirty = true;
        // First reading of this meter since boot: save promptly instead of
        // waiting for the 15 min window (bounded: once per meter and boot).
        if (!s.value.has_value || s.value.restored) g_val_urgent = true;
      }
      s.value = *value;
    } else if (!s.value.has_value) {
      s.value = *value;
    } else {
      s.value.status = value->status;
    }
  }
  if (extras) {
    ExtrasSnapshot& x = g_extras[idx];
    for (size_t k = 0; k < wmbus::kExtraCount; ++k) {
      const wmbus::ExtraValue& v = extras->v[k];
      if (!v.present) continue;  // keep what an earlier telegram type carried
      ExtraSnap& d = x.v[k];
      d.present = true;
      d.is_date = v.is_date;
      d.date_valid = v.date_valid;
      d.mantissa = v.mantissa;
      d.exp10 = v.exp10;
      d.unit = v.unit;
      d.year = v.year;
      d.month = v.month;
      d.day = v.day;
      d.storage = v.storage;
      d.at_ms = now;
    }
    if (extras->has_status) {
      x.has_status = true;
      x.status = extras->status;
      x.status_at_ms = now;
    }
    if (extras->has_flags) {
      x.has_flags = true;
      x.flags_rule = extras->flags_rule;
      x.flags = extras->flags;
      x.flags_at_ms = now;
    }
    if (extras->battery_known) {
      x.battery_known = true;
      x.battery_low = extras->battery_low;
    }
  }
  s.count++;
  s.last_ms = now;
  s.last_rssi_x2 = rssi;
  s.last_mode = mode;
  s.last_security_mode = static_cast<int8_t>(h.security_mode);
  s.last_ci = h.ci;
  s.rssi_hist_x2[s.r_head] = rssi;
  s.r_head = static_cast<uint8_t>((s.r_head + 1) % kRssiHistory);
  if (s.n_rssi < kRssiHistory) s.n_rssi++;
}

bool metersExtras(const char* id, ExtrasSnapshot& out) {
  Lock l;
  const int i = findLocked(id);
  if (i < 0) return false;
  out = g_extras[i];
  return true;
}

size_t metersSnapshot(MeterEntry* out, size_t cap) {
  Lock l;
  const size_t n = g_count < cap ? g_count : cap;
  for (size_t i = 0; i < n; ++i) out[i] = g_meters[i];
  return n;
}

}  // namespace scanner
