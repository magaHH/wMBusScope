#include "rawcap.h"

#ifdef FHZ_RAWCAP

#include <freertos/FreeRTOS.h>
#include <string.h>

#include "rx_types.h"

namespace scanner {
namespace rawcap {
namespace {

constexpr size_t kSlots = 24;
// Bytes after the sync word kept per frame. Header-invalid reads stop after
// a few bytes; complete T1 frames are kept up to this length.
constexpr size_t kKeep = kMaxAirBytes;

struct Slot {
  uint32_t seq;
  uint32_t uptime_ms;
  int16_t rssi_dbm_x2;
  Result result;
  uint16_t len;
  uint8_t air[kKeep];
};

Slot* g_slots = nullptr;  // allocated on first arm (PSRAM if available)
volatile bool g_armed = false;
volatile int16_t g_min_x2 = -140;  // -70 dBm
volatile bool g_t1_only = true;
uint32_t g_seq = 0;
uint32_t g_seen = 0;
uint32_t g_kept = 0;
portMUX_TYPE g_mux = portMUX_INITIALIZER_UNLOCKED;

const char* resultName(Result r) {
  switch (r) {
    case Result::HeaderInvalid: return "header_invalid";
    case Result::Complete: return "complete";
    case Result::Overrun: return "overrun";
    case Result::Timeout: return "timeout";
  }
  return "?";
}

}  // namespace

void offer(Result r, int16_t rssi_dbm_x2, uint32_t uptime_ms, const uint8_t* air, size_t len) {
  if (!g_armed || g_slots == nullptr) return;
  if (rssi_dbm_x2 < g_min_x2) return;
  if (g_t1_only && len > 0 && air[0] == 0x54) return;  // C mode prefix
  if (len > kKeep) len = kKeep;
  portENTER_CRITICAL(&g_mux);
  g_seen++;
  Slot& s = g_slots[g_seq % kSlots];
  s.seq = ++g_seq;
  s.uptime_ms = uptime_ms;
  s.rssi_dbm_x2 = rssi_dbm_x2;
  s.result = r;
  s.len = static_cast<uint16_t>(len);
  memcpy(s.air, air, len);
  g_kept++;
  portEXIT_CRITICAL(&g_mux);
}

void configure(JsonObjectConst a) {
  if (a["clear"] | false) {
    portENTER_CRITICAL(&g_mux);
    g_seq = g_seen = g_kept = 0;
    if (g_slots) memset(g_slots, 0, sizeof(Slot) * kSlots);
    portEXIT_CRITICAL(&g_mux);
  }
  if (!a["min_rssi_dbm"].isNull()) {
    int v = a["min_rssi_dbm"] | -70;
    if (v < -120) v = -120;
    if (v > 0) v = 0;
    g_min_x2 = static_cast<int16_t>(v * 2);
  }
  if (!a["t1_only"].isNull()) g_t1_only = a["t1_only"] | true;
  if (!a["arm"].isNull()) {
    const bool arm = a["arm"] | false;
    if (arm && g_slots == nullptr) {
      g_slots = static_cast<Slot*>(heap_caps_calloc(kSlots, sizeof(Slot), MALLOC_CAP_SPIRAM));
      if (g_slots == nullptr) g_slots = static_cast<Slot*>(calloc(kSlots, sizeof(Slot)));
    }
    g_armed = arm && g_slots != nullptr;
  }
}

void fill(JsonObject o, bool with_frames) {
  o["available"] = true;
  o["armed"] = g_armed;
  o["min_rssi_dbm"] = g_min_x2 / 2;
  o["t1_only"] = g_t1_only;
  o["slots"] = kSlots;
  o["kept"] = g_kept;
  if (!with_frames || g_slots == nullptr) return;
  static char hex[kKeep * 2 + 1];
  JsonArray arr = o["frames"].to<JsonArray>();
  const uint32_t newest = g_seq;
  const uint32_t first = newest > kSlots ? newest - kSlots + 1 : 1;
  for (uint32_t q = first; q <= newest && q > 0; ++q) {
    Slot s;
    portENTER_CRITICAL(&g_mux);
    memcpy(&s, &g_slots[(q - 1) % kSlots], sizeof(Slot));
    portEXIT_CRITICAL(&g_mux);
    if (s.seq != q) continue;
    JsonObject e = arr.add<JsonObject>();
    e["seq"] = s.seq;
    e["uptime_ms"] = s.uptime_ms;
    e["rssi_dbm"] = s.rssi_dbm_x2 / 2.0f;
    e["result"] = resultName(s.result);
    e["len"] = s.len;
    static const char* const H = "0123456789ABCDEF";
    for (size_t i = 0; i < s.len; ++i) {
      hex[2 * i] = H[s.air[i] >> 4];
      hex[2 * i + 1] = H[s.air[i] & 15];
    }
    hex[2 * s.len] = 0;
    e["air"] = hex;
  }
}

}  // namespace rawcap
}  // namespace scanner

#endif  // FHZ_RAWCAP
