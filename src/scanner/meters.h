#pragma once
// Whitelist of the user's own meters plus per-meter reception statistics.
// Only frames whose DLL address matches an entry are ever stored or shown.
// Configuration is persisted in NVS on explicit change only.

#include <stdint.h>

#include "rx_types.h"
#include "wmbus_header.h"

namespace scanner {

constexpr size_t kMaxMeters = 16;  // FHZ fork: was 8 (NVS blobs are stored compact, old 8-entry blobs still load)
constexpr size_t kIntervalHistory = 32;
constexpr size_t kRssiHistory = 32;

struct MeterConfig {
  char id[9];            // 8 hex/BCD digits, upper case, leading zeros kept
  char manufacturer[4];  // optional 3-letter code, "" = any
  char name[25];
};

struct MeterStats {
  uint32_t count = 0;
  uint32_t crc_fail = 0;          // own address (block 1 ok) but later block bad
  uint32_t first_ms = 0;
  uint32_t last_ms = 0;
  int16_t last_rssi_x2 = 0;
  uint8_t last_mode = 0;          // RxMode
  int8_t last_security_mode = -1;
  uint8_t last_version = 0;
  uint8_t last_type = 0;
  uint8_t last_ci = 0;
  char last_manufacturer[4] = {0};
  // Identity triple (wmbus::Header::ident_*), for model and device class.
  uint16_t ident_m = 0;
  uint8_t ident_version = 0;
  uint8_t ident_type = 0;
  bool ident_inner = false;  // identity from the long TPL header
  uint32_t address_changes = 0;   // version/type/manufacturer differs from first frame
  uint32_t intervals_ms[kIntervalHistory] = {0};
  uint8_t n_intervals = 0, i_head = 0;
  int16_t rssi_hist_x2[kRssiHistory] = {0};
  uint8_t n_rssi = 0, r_head = 0;
  ValueSnapshot value;  // last decoded reading
  uint32_t updates = 0;  // incremented on every change (telegram, CRC error, seed)
  bool seeded = false;   // header/value taken over from the device list (count may be 0)
  bool key_set = false;  // an AES key is stored for this meter (the key itself never leaves meters.cpp)
  uint8_t last_security = 5;  // wmbus::Security of the last valid telegram (5 = Unknown)
  uint8_t last_driver = 0;    // wmbus::Driver used for it
};

struct MeterEntry {
  MeterConfig cfg;
  MeterStats stats;
};

enum class MeterResult : uint8_t { Ok, Invalid, Exists, Full, NotFound, StorageError };
const char* toString(MeterResult r);

void metersBegin();  // load from NVS

// Normalises the id (upper case, must be exactly 8 hex digits).
bool normaliseMeterId(const char* in, char out[9]);

MeterResult metersAdd(const char* id, const char* manufacturer, const char* name);
MeterResult metersRemove(const char* id);
MeterResult metersRename(const char* id, const char* name);

// Take over what the device list already knows about a just-added meter
// (header data, RSSI, last seen, last reading), so it is complete at once
// instead of only after its next telegram. Returns true if data was found.
bool metersSeedFromDiscovery(const char* id);

// Returns index of the matching meter or -1. Used by the processor only.
int metersMatch(const wmbus::Header& h);
void metersRecord(int idx, const wmbus::Header& h, uint32_t uptime_ms, int16_t rssi_x2, uint8_t mode, bool crc_ok,
                  const ValueSnapshot* value, const wmbus::Extras* extras, uint8_t security = 0,
                  uint8_t driver = 0);

// AES-128 key of an own meter (OMS mode 5 / QUNDIS walk-by), provided by
// the user (CLAUDE.md §5: only legitimately provided, device specific keys).
// Stored in NVS "ms_keys" (not encrypted, see docs/DECISIONS.md D22), held in
// RAM for the processor. Write-only towards the API: no function returns it
// except the copy-out for decryption, which the caller must wipe.
MeterResult metersSetKey(const char* id, const uint8_t key[16]);
MeterResult metersClearKey(const char* id);
bool metersKeyByIndex(int idx, uint8_t out[16]);    // processor
bool metersKeyById(const char* id, uint8_t out[16]);  // API (re-decoding stored telegrams)

// Additional values of one own meter (copy-out). Returns false if unknown id.
bool metersExtras(const char* id, ExtrasSnapshot& out);

// Persist the last readings of own meters (NVS "ms_mval"): only if changed,
// at most every kPersistIntervalMs (except the first reading of each meter
// after boot, which is saved promptly), all meters in one blob. force=true
// writes immediately (controlled restart). Returns true if written.
constexpr uint32_t kPersistIntervalMs = 15UL * 60UL * 1000UL;
bool metersPersistIfDue(bool force);

// Incremented on every whitelist change (add/remove/rename); lets consumers
// such as the MQTT publisher detect configuration changes cheaply.
uint32_t metersGeneration();

// Copy-out snapshot for readers (API). Returns number of entries.
size_t metersSnapshot(MeterEntry* out, size_t cap);

}  // namespace scanner
