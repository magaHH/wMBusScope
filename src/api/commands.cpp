#include "core/heap_watch.h"
#include "commands.h"

#include "capabilities.h"

#include <Arduino.h>
#include <esp_heap_caps.h>
#include <esp_timer.h>

#include <LittleFS.h>
#include <time.h>

#include "app_context.h"
#include "board_profile.h"
#include "core/auth.h"
#include "core/flash_wear.h"
#include "core/log_ring.h"
#include "core/system_info.h"
#include "display/oled.h"
#include "board/status_led.h"
#include "mail/mail_service.h"
#include "mqtt/mqtt_service.h"
#include "fbh/fbh.h"  // FHZ
#include "network/net_manager.h"
#include "scanner/discovery.h"
#include <Preferences.h>
#include "scanner/meters.h"
#include "scanner/processor.h"
#include "scanner/radio_settings.h"
#include "scanner/radio_task.h"
#include "scanner/rawcap.h"  // FHZ
#include "ir/ir_meter.h"  // FHZ
#include "storage/sd_log.h"
#include "wmbus_catalog.h"
#include "wmbus_crypto.h"
#include "wmbus_flags.h"
#include "wmbus_values.h"
#include "core/resource_plan.h"

namespace api {

namespace {

bool g_stream = false;
SemaphoreHandle_t g_guard = nullptr;
ApiCounters g_api_counters{};
esp_timer_handle_t g_restart_timer = nullptr;
core::LogEntry g_log_snap[24];
// Page buffers, sized by the memory plan and allocated once in commandsBegin().
scanner::DeviceEntry* g_dev_snap = nullptr;
size_t g_dev_snap_cap = 0;

// Static buffers for snapshot copies (serial task only; the API is served by
// one task at a time).
scanner::MeterEntry g_meter_snap[scanner::kMaxMeters];
scanner::TelegramRecord* g_tel_snap = nullptr;
size_t g_tel_snap_cap = 0;

CmdError err(const char* code, const char* msg) { return CmdError{code, msg}; }

void hexString(const uint8_t* b, size_t n, char* out, size_t cap) {
  static const char hx[] = "0123456789ABCDEF";
  size_t o = 0;
  for (size_t i = 0; i < n && o + 2 < cap; ++i) {
    out[o++] = hx[b[i] >> 4];
    out[o++] = hx[b[i] & 0x0F];
  }
  out[o] = 0;
}

uint32_t nowMs() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

// Built into this firmware and receivable by the board's transceiver.
bool profileSupported(const radio::ProfileParams& p) { return p.implemented && radio::boardDriver().supports(p); }

void fillProfile(JsonObject o, const radio::ProfileParams& p) {
  o["id"] = p.id;
  o["description"] = p.description;
  o["modes"] = p.modes;
  o["frequency_hz"] = p.frequency_hz;
  o["chip_rate_cps"] = p.bitrate_bps;
  o["fdev_hz"] = p.fdev_hz;
  uint32_t rx_bw = 0, afc_bw = 0;
  radio::boardDriver().bandwidths(p, rx_bw, afc_bw);
  o["rx_bw_hz"] = rx_bw;  // single sideband, as used by this board's chip
  if (afc_bw) o["afc_bw_hz"] = afc_bw; else o["afc_bw_hz"] = nullptr;
  char sync[8];
  hexString(p.sync, p.sync_len, sync, sizeof(sync));
  o["sync_word"] = sync;
  o["supported"] = profileSupported(p);
  o["source"] = p.source;
}

void fillScanStatus(JsonObject o) {
  const scanner::RadioStatus s = scanner::radioStatus();
  o["state"] = scanner::toString(s.state);
  o["profile"] = s.profile ? s.profile->id : nullptr;
  if (s.profile) {
    o["frequency_hz"] = s.profile->frequency_hz;
    o["modes"] = s.profile->modes;
  }
  const uint32_t now = nowMs();
  o["scan_running_ms"] = s.scan_started_ms ? now - s.scan_started_ms : 0;
  o["scan_total_ms"] = s.scan_total_ms + (s.scan_started_ms ? now - s.scan_started_ms : 0);
  o["gaps"] = s.gaps;
  o["gap_total_ms"] = s.gap_total_ms;
  o["last_gap_reason"] = s.last_gap_reason;
  o["last_error"] = s.last_error;
  const auto& c = scanner::counters();
  o["frames_complete"] = c.frames_complete.load();
  o["own_frames"] = c.own_frames.load();
  o["crc_ok"] = c.crc_ok.load();
  o["crc_fail"] = c.crc_fail.load();
}

void fillCounters(JsonObject o) {
  const auto& c = scanner::counters();
#define C(name) o[#name] = c.name.load(std::memory_order_relaxed)
  C(irq); C(rx_attempts); C(frames_complete); C(header_invalid); C(fifo_overruns); C(rx_timeouts);
  C(queue_drops); C(queue_max_depth); C(preamble_restarts); C(reinits); C(radio_errors); C(arm_retries);
  C(latency_max_us); C(frame_read_max_us); C(rx_gap_max_us); C(arm_fsrx_max_us);
  C(crc_ok); C(crc_fail); C(decode_errors); C(mode_c1); C(mode_t1); C(frame_a); C(frame_b);
  C(foreign_frames); C(foreign_qds); C(own_frames); C(own_crc_fail); C(ring_overwrites); C(values_decoded); C(value_flash_writes);
  C(value_flash_write_max_us);
  C(hi_c_prefix_near); C(hi_c_prefix_far); C(hi_c_length); C(hi_t_sym1); C(hi_t_sym2plus); C(hi_t_length);
  C(c_prefix_fixed); C(c_prefix_fixed_crc_ok);
#undef C
}

// RSSI at sync of rejected starts vs. complete frames, 10 dB bins (see rx_types.h).
void fillRssiHistograms(JsonObject o) {
  const auto& c = scanner::counters();
  o["bin_low_dbm"] = -120;
  o["bin_width_db"] = 10;
  JsonArray hi = o["header_invalid"].to<JsonArray>();
  JsonArray co = o["complete"].to<JsonArray>();
  for (size_t i = 0; i < scanner::Counters::kRssiBins; ++i) {
    hi.add(c.rssi_header_invalid[i].load(std::memory_order_relaxed));
    co.add(c.rssi_complete[i].load(std::memory_order_relaxed));
  }
}

void fillValue(JsonObject o, const scanner::ValueSnapshot& v, uint32_t now) {
  o["value_status"] = scanner::valueStatusString(v);
  if (v.has_value) {
    char b[32];
    wmbus::formatDecimal(v.mantissa, v.exp10, b, sizeof(b));
    o["value"] = b;  // exact decimal text
    o["unit"] = v.unit;
    o["quantity"] = wmbus::toString(static_cast<wmbus::Quantity>(v.quantity));
    o["value_restored"] = v.restored;  // true: last reading from before the restart
    if (!v.restored) {
      o["value_age_ms"] = now - v.at_ms;
    } else if (v.utc_ms > 0 && net::timeSynced()) {
      struct timeval tv;
      gettimeofday(&tv, nullptr);
      const int64_t now_utc = static_cast<int64_t>(tv.tv_sec) * 1000 + tv.tv_usec / 1000;
      o["value_age_ms"] = now_utc > v.utc_ms ? now_utc - v.utc_ms : 0;
    } else {
      o["value_age_ms"] = nullptr;
    }
    if (v.utc_ms > 0) {
      char ts[32];
      const time_t sec = static_cast<time_t>(v.utc_ms / 1000);
      struct tm tmv;
      gmtime_r(&sec, &tmv);
      strftime(ts, sizeof(ts), "%Y-%m-%dT%H:%M:%SZ", &tmv);
      o["value_received_at_utc"] = ts;
    }
  } else {
    o["value"] = nullptr;
  }
  if (v.has_dt) {
    char b[24];
    if (v.dt_has_time)
      snprintf(b, sizeof(b), "%04u-%02u-%02uT%02u:%02u", v.dt_year, v.dt_month, v.dt_day, v.dt_hour, v.dt_min);
    else
      snprintf(b, sizeof(b), "%04u-%02u-%02u", v.dt_year, v.dt_month, v.dt_day);
    o["meter_time"] = b;  // meter's own clock, local time of the meter
  }
}

// TPL status byte (EN 13757-7): bits 0-1 application status, bit 2 power
// low, bit 3 permanent error, bit 4 temporary error, bits 5-7 manufacturer.
void fillMeterStatus(JsonObject o, uint8_t st) {
  char b[6];
  snprintf(b, sizeof(b), "0x%02X", st);
  o["byte"] = b;
  static const char* const app[] = {"ok", "busy", "error", "abnormal"};
  o["application"] = app[st & 0x03];
  o["power_low"] = (st & 0x04) != 0;
  o["permanent_error"] = (st & 0x08) != 0;
  o["temporary_error"] = (st & 0x10) != 0;
  o["manufacturer_bits"] = (st >> 5) & 0x07;
}

void toExtrasSnapshot(const wmbus::Extras& in, uint32_t at_ms, scanner::ExtrasSnapshot& out) {
  out = scanner::ExtrasSnapshot{};
  for (size_t k = 0; k < wmbus::kExtraCount; ++k) {
    const wmbus::ExtraValue& v = in.v[k];
    if (!v.present) continue;
    scanner::ExtraSnap& d = out.v[k];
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
    d.at_ms = at_ms;
  }
  out.has_status = in.has_status;
  out.status = in.status;
  out.status_at_ms = at_ms;
  out.has_flags = in.has_flags;
  out.flags_rule = in.flags_rule;
  out.flags = in.flags;
  out.flags_at_ms = at_ms;
  out.battery_known = in.battery_known;
  out.battery_low = in.battery_low;
}

// Battery summary: only what the device sends (D43). Omitted if nothing.
void fillBattery(JsonObject o, const scanner::ExtrasSnapshot& x) {
  const scanner::ExtraSnap& d = x.v[static_cast<size_t>(wmbus::Extra::BatteryDays)];
  const scanner::ExtraSnap& p = x.v[static_cast<size_t>(wmbus::Extra::BatteryPercent)];
  const scanner::ExtraSnap& v = x.v[static_cast<size_t>(wmbus::Extra::BatteryVoltage)];
  if (!x.has_status && !x.battery_known && !d.present && !p.present && !v.present) return;
  JsonObject b = o["battery"].to<JsonObject>();
  b["warning"] = scanner::batteryWarning(x);
  JsonArray src = b["sources"].to<JsonArray>();
  if (x.has_status) src.add("status_byte");
  if (x.battery_known) src.add("manufacturer_flags");
  if (d.present) b["days"] = d.mantissa;
  if (p.present) b["percent"] = p.mantissa;
  if (v.present) {
    char t[16];
    wmbus::formatDecimal(v.mantissa, v.exp10, t, sizeof(t));
    b["voltage"] = t;
  }
}

// Additional values (see wmbus::Extra). with_age: per-value age (meter view).
void fillExtras(JsonObject o, const scanner::ExtrasSnapshot& x, uint32_t now, bool with_age) {
  JsonObject e = o["extras"].to<JsonObject>();
  for (size_t k = 0; k < wmbus::kExtraCount; ++k) {
    const scanner::ExtraSnap& v = x.v[k];
    if (!v.present) continue;
    JsonObject j = e[wmbus::key(static_cast<wmbus::Extra>(k))].to<JsonObject>();
    char b[24];
    if (v.is_date) {
      if (v.date_valid) {
        snprintf(b, sizeof(b), "%04u-%02u-%02u", v.year, v.month, v.day);
        j["date"] = b;
      } else {
        j["date"] = nullptr;  // record present, date not set in the meter
      }
    } else {
      wmbus::formatDecimal(v.mantissa, v.exp10, b, sizeof(b));
      j["value"] = b;
      j["unit"] = v.unit;
    }
    if (v.storage) j["storage"] = v.storage;
    if (with_age) j["age_ms"] = now - v.at_ms;
  }
  if (x.has_status) {
    JsonObject s = o["meter_status"].to<JsonObject>();
    fillMeterStatus(s, x.status);
    if (with_age) s["age_ms"] = now - x.status_at_ms;
  }
  char ft[96] = "";
  if (x.has_flags) {
    JsonObject f = o["meter_flags"].to<JsonObject>();
    const wmbus::FlagRule* r = wmbus::flagRule(x.flags_rule);
    f["field"] = r ? r->field : "";
    char b[12];
    snprintf(b, sizeof(b), "0x%08lX", static_cast<unsigned long>(x.flags));
    f["value"] = b;
    wmbus::flagText(x.flags_rule, x.flags, ft, sizeof(ft));
    f["text"] = ft;
    if (with_age) f["age_ms"] = now - x.flags_at_ms;
  }
  fillBattery(o, x);
}

uint32_t median(uint32_t* v, size_t n) {
  // small n (<= 32): insertion sort on a copy
  for (size_t i = 1; i < n; ++i) {
    uint32_t x = v[i];
    size_t j = i;
    while (j > 0 && v[j - 1] > x) { v[j] = v[j - 1]; --j; }
    v[j] = x;
  }
  return n ? (n % 2 ? v[n / 2] : (v[n / 2 - 1] + v[n / 2]) / 2) : 0;
}

// Identification from the header triple (flash catalog, see wmbus_catalog.h).
// compact: device list pages (heap) - no family id, certainty only with a model.
// inner: the triple comes from the long TPL header (meter behind a radio
// converter, wmbus::Header::ident_inner).
void fillIdentity(JsonObject o, uint16_t m, uint8_t version, uint8_t type, uint8_t driver_hint, bool compact = false,
                  bool inner = false) {
  const wmbus::Identification id = wmbus::identify(m, version, type, static_cast<wmbus::Driver>(driver_hint));
  if (inner) o["identity_from_tpl"] = true;
  if (id.manufacturer_name) o["manufacturer_name"] = id.manufacturer_name;
  else o["manufacturer_name"] = nullptr;
  o["device_class"] = wmbus::toString(id.cls);
  if (id.family >= 0) {
    const wmbus::FamilyRow& f = wmbus::familyAt(static_cast<size_t>(id.family));
    o["model"] = f.model;
    if (!compact) o["family"] = f.id;
    // compact: "identified" is the default and omitted
    if (!compact || id.certainty != wmbus::Certainty::Identified) o["model_certainty"] = wmbus::toString(id.certainty);
  } else if (!compact) {
    o["model"] = nullptr;
    o["family"] = nullptr;
    o["model_certainty"] = wmbus::toString(id.certainty);
  }
  o["driver"] = wmbus::toString(id.driver);
  o["support_level"] = id.level;
}

// Encryption state (wmbus::Security): none | key_missing | decrypted |
// decryption_failed | method_not_supported | unknown.
void fillSecurity(JsonObject o, uint8_t sec) {
  o["encryption"] = wmbus::toString(static_cast<wmbus::Security>(sec));
}

void fillMeter(JsonObject o, const scanner::MeterEntry& e) {
  const scanner::MeterStats& s = e.stats;
  o["id"] = e.cfg.id;
  o["manufacturer_filter"] = e.cfg.manufacturer[0] ? e.cfg.manufacturer : nullptr;
  o["name"] = e.cfg.name;
  o["count"] = s.count;
  o["crc_fail"] = s.crc_fail;
  const uint32_t now = nowMs();
  o["seeded_from_device_list"] = s.seeded && s.count == 0;
  o["key_set"] = s.key_set;
  if (s.count == 0 && !s.seeded) {
    // Nothing received since this boot; a reading restored from flash is
    // still reported (value_restored = true).
    o["last_seen_ms_ago"] = nullptr;
    if (s.value.has_value) fillValue(o, s.value, now);
    return;
  }
  o["first_seen_uptime_ms"] = s.first_ms;
  o["last_seen_uptime_ms"] = s.last_ms;
  o["last_seen_ms_ago"] = now - s.last_ms;
  o["last_rssi_dbm"] = s.last_rssi_x2 / 2.0;
  o["last_mode"] = scanner::toString(static_cast<scanner::RxMode>(s.last_mode));
  o["manufacturer"] = s.last_manufacturer;
  o["version"] = s.last_version;
  char t[5];
  snprintf(t, sizeof(t), "0x%02X", s.last_type);
  o["device_type"] = t;
  o["device_type_name"] = wmbus::mediumName(wmbus::encodeManufacturer(s.last_manufacturer), s.last_type);
  snprintf(t, sizeof(t), "0x%02X", s.last_ci);
  o["ci"] = t;
  if (s.last_security_mode >= 0) o["security_mode"] = s.last_security_mode;
  else o["security_mode"] = nullptr;
  o["address_changes"] = s.address_changes;
  fillSecurity(o, s.last_security);
  fillIdentity(o, s.ident_m, s.ident_version, s.ident_type, s.last_driver, false, s.ident_inner);
  fillValue(o, s.value, now);
  if (s.value.has_value && !s.value.restored)
    o["value_source"] = s.value.from_walk_by ? "qds_walk_by" : "data_record";
  {
    static scanner::ExtrasSnapshot xs;  // dispatch is serialised
    if (scanner::metersExtras(e.cfg.id, xs)) fillExtras(o, xs, now, true);
  }
  if (s.n_intervals) {
    uint32_t tmp[scanner::kIntervalHistory];
    uint32_t mn = UINT32_MAX, mx = 0;
    for (size_t i = 0; i < s.n_intervals; ++i) {
      tmp[i] = s.intervals_ms[i];
      mn = tmp[i] < mn ? tmp[i] : mn;
      mx = tmp[i] > mx ? tmp[i] : mx;
    }
    JsonObject iv = o["interval_ms"].to<JsonObject>();
    iv["min"] = mn;
    iv["max"] = mx;
    iv["median"] = median(tmp, s.n_intervals);
    iv["samples"] = s.n_intervals;
  }
  JsonArray rh = o["rssi_history_dbm"].to<JsonArray>();
  for (size_t i = 0; i < s.n_rssi; ++i) {  // oldest first
    const size_t k = (s.r_head + scanner::kRssiHistory - s.n_rssi + i) % scanner::kRssiHistory;
    rh.add(s.rssi_hist_x2[k] / 2.0);
  }
}

const char* argStr(JsonObjectConst a, const char* k) { return a[k].is<const char*>() ? a[k].as<const char*>() : nullptr; }

CmdError meterResult(scanner::MeterResult r) {
  switch (r) {
    case scanner::MeterResult::Ok: return {};
    case scanner::MeterResult::Invalid: return err("invalid_argument", "meter id must be 8 hex/BCD digits; manufacturer 3 letters");
    case scanner::MeterResult::Exists: return err("conflict", "meter already on whitelist");
    case scanner::MeterResult::Full: return err("limit", "whitelist full");
    case scanner::MeterResult::NotFound: return err("not_found", "meter not on whitelist");
    default: return err("storage_error", "NVS write failed");
  }
}

}  // namespace

Guard::Guard() {
  // Created on first use from setup() before any other task uses the API.
  if (g_guard == nullptr) g_guard = xSemaphoreCreateRecursiveMutex();
  xSemaphoreTakeRecursive(g_guard, portMAX_DELAY);
}
Guard::~Guard() { xSemaphoreGiveRecursive(g_guard); }

ApiCounters& apiCounters() { return g_api_counters; }

bool streamEnabled() { return g_stream; }

void scheduleRestart(uint32_t delay_ms) {
  scanner::metersPersistIfDue(true);  // keep the latest own readings across the restart
  storage::requestFlush();            // flash log: write the waiting telegrams (loop task, within 1 s)
  if (g_restart_timer == nullptr) {
    esp_timer_create_args_t a = {};
    a.callback = [](void*) { ESP.restart(); };
    a.name = "restart";
    esp_timer_create(&a, &g_restart_timer);
  }
  esp_timer_start_once(g_restart_timer, static_cast<uint64_t>(delay_ms) * 1000ULL);
}

void fillTelegram(JsonObject o, const scanner::TelegramRecord& r, bool with_values, bool with_records,
                  bool with_decoded) {
  scanner::MeterEntry* me = nullptr;
  const size_t n = scanner::metersSnapshot(g_meter_snap, scanner::kMaxMeters);
  if (r.meter_index < n) me = &g_meter_snap[r.meter_index];
  const radio::ProfileParams* prof = scanner::radioStatus().profile;
  const wmbus::Header& h = r.hdr;
  char t[8];
  o["schema_version"] = 1;
  o["boot_id"] = core::bootId();
  o["seq"] = r.seq;
  const int64_t utc = net::utcMsForUptime(r.uptime_ms);
  if (utc > 0) {
    char ts[40];
    const time_t sec = static_cast<time_t>(utc / 1000);
    struct tm tmv;
    gmtime_r(&sec, &tmv);
    const size_t k = strftime(ts, sizeof(ts) - 6, "%Y-%m-%dT%H:%M:%S", &tmv);
    snprintf(ts + k, sizeof(ts) - k, ".%03uZ", static_cast<unsigned>(utc % 1000));
    o["received_at_utc"] = ts;
    o["time_quality"] = "ntp";  // uptime mapped with the current NTP offset
  } else {
    o["received_at_utc"] = nullptr;
    o["time_quality"] = "unsynced";
  }
  o["uptime_ms"] = r.uptime_ms;
  o["meter_id"] = h.id;
  o["meter_name"] = me ? me->cfg.name : "";
  o["manufacturer"] = h.manufacturer[0] ? h.manufacturer : nullptr;
  snprintf(t, sizeof(t), "0x%04X", h.m_field);
  o["manufacturer_code"] = t;
  o["version"] = h.version;
  snprintf(t, sizeof(t), "0x%02X", h.device_type);
  o["device_type"] = t;
  o["device_type_name"] = wmbus::mediumName(h.m_field, h.device_type);
  o["mode"] = scanner::toString(r.mode);
  o["frequency_hz"] = prof ? prof->frequency_hz : 0;
  o["rssi_dbm"] = r.rssi_dbm_x2 / 2.0;
  o["length"] = r.raw_len;
  o["l_field"] = h.l_field;
  o["frame_format"] = wmbus::toString(r.format);
  o["raw_format"] = r.mode == scanner::RxMode::T1
                        ? "t1_3of6_decoded_link_layer_with_crc"
                        : (r.format == wmbus::FrameFormat::B ? "c1_frame_b_link_layer_with_crc"
                                                             : "c1_frame_a_link_layer_with_crc");
  o["crc_status"] = wmbus::toString(r.crc);
  snprintf(t, sizeof(t), "0x%02X", h.c_field);
  o["c_field"] = t;
  if (h.has_ci) { snprintf(t, sizeof(t), "0x%02X", h.ci); o["ci"] = t; } else o["ci"] = nullptr;
  if (h.has_tpl_ci) { snprintf(t, sizeof(t), "0x%02X", h.tpl_ci); o["tpl_ci"] = t; } else o["tpl_ci"] = nullptr;
  o["ell"] = h.has_ell;
  if (h.security_mode >= 0) o["security_mode"] = h.security_mode; else o["security_mode"] = nullptr;
  if (h.encrypted_blocks >= 0) o["encrypted_blocks"] = h.encrypted_blocks; else o["encrypted_blocks"] = nullptr;
  if (h.has_cfg) { snprintf(t, sizeof(t), "0x%04X", h.cfg); o["config_field"] = t; }
  o["access_no"] = h.access_no;
  o["decode_status"] = scanner::toString(r.decode);
  fillSecurity(o, r.security);
  fillIdentity(o, h.ident_m, h.ident_version, h.ident_type, r.driver, false, h.ident_inner);
  // Decoded data (own telegrams): re-strip the stored link layer and decrypt
  // it again with the stored key (RAM only, the key is never returned).
  if (!with_decoded) {
    o["records_status"] = "omitted";  // brief form: details via GET /telegrams/{seq}
  } else {
    static uint8_t data[wmbus::kMaxData];
    static wmbus::Header hd;
    size_t data_len = 0;
    wmbus::Security sec;
    const bool ok = scanner::restoreTelegram(r, data, sizeof(data), data_len, hd, sec);
    size_t apl = 0;
    wmbus::DecodeResult why = wmbus::DecodeResult::NoApplicationData;
    if (ok && with_values) {
      // Named values (generic EN 13757-3 + manufacturer specific decoders).
      JsonArray va = o["values"].to<JsonArray>();
      struct VCtx { JsonArray a; int n; };
      VCtx vc{va, 0};
      const wmbus::ValueResult vr = wmbus::forEachValue(
          data, data_len, hd,
          [](const wmbus::Value& v, void* cp) {
            VCtx& c = *static_cast<VCtx*>(cp);
            if (++c.n > 40) return false;
            JsonObject x = c.a.add<JsonObject>();
            x["key"] = v.key;
            x["quantity"] = wmbus::toString(v.quantity);
            x["kind"] = wmbus::toString(v.kind);
            char b[40];
            switch (v.kind) {
              case wmbus::ValueKind::Number:
                wmbus::formatDecimal(v.mantissa, v.exp10, b, sizeof(b));
                x["value"] = b;
                if (v.unit && v.unit[0]) x["unit"] = v.unit;
                break;
              case wmbus::ValueKind::Date:
              case wmbus::ValueKind::DateTime:
                if (!v.valid) {
                  x["value"] = nullptr;
                } else if (v.kind == wmbus::ValueKind::DateTime) {
                  snprintf(b, sizeof(b), "%04u-%02u-%02uT%02u:%02u", v.year, v.month, v.day, v.hour, v.minute);
                  x["value"] = b;
                } else {
                  snprintf(b, sizeof(b), "%04u-%02u-%02u", v.year, v.month, v.day);
                  x["value"] = b;
                }
                break;
              default:
                x["value"] = v.text;
                if (!v.valid) x["raw"] = true;
                break;
            }
            if (v.storage) x["storage"] = v.storage;
            if (v.tariff) x["tariff"] = v.tariff;
            if (v.subunit) x["subunit"] = v.subunit;
            if (v.function != wmbus::RecordFunction::Instantaneous) {
              static const char* const fn[] = {"instantaneous", "maximum", "minimum", "during_error"};
              x["function"] = fn[static_cast<int>(v.function) & 3];
            }
            if (v.synthetic) x["source"] = "driver";
            return true;
          },
          &vc);
      o["values_status"] = wmbus::toString(vr.result);
      o["values_driver"] = wmbus::toString(vr.driver);
    }
    if (!with_records) {
      // records omitted (event): see GET /telegrams/{seq}
    } else if (ok && hd.tpl != wmbus::TplType::Mfct && wmbus::locateApl(data, data_len, hd, apl, why)) {
      JsonArray recs = o["records"].to<JsonArray>();
      struct Ctx { JsonArray a; int n; };
      Ctx ctx{recs, 0};
      const wmbus::DecodeResult pr = wmbus::parseRecords(
          data + apl, data_len - apl,
          [](const wmbus::Record& rec, void* cp) {
            Ctx& c = *static_cast<Ctx*>(cp);
            if (++c.n > 24) return false;
            JsonObject x = c.a.add<JsonObject>();
            char b[32];
            snprintf(b, sizeof(b), "%02X/%02X", rec.dif, rec.vif);
            x["dif_vif"] = b;
            x["vife"] = rec.vife_count;
            if (rec.vife_count) {
              snprintf(b, sizeof(b), "%02X", rec.vife0);
              x["vife_first"] = b;
            }
            x["storage"] = rec.storage;
            x["tariff"] = rec.tariff;
            x["subunit"] = rec.subunit;
            static const char* const fn[] = {"instantaneous", "maximum", "minimum", "during_error"};
            x["function"] = fn[static_cast<int>(rec.function) & 3];
            x["quantity"] = rec.vif_ext_table ? "extension_or_manufacturer" : wmbus::toString(rec.quantity);
            if (rec.is_date) {
              if (rec.date_valid) {
                if (rec.quantity == wmbus::Quantity::DateTime)
                  snprintf(b, sizeof(b), "%04u-%02u-%02uT%02u:%02u", rec.year, rec.month, rec.day, rec.hour, rec.minute);
                else
                  snprintf(b, sizeof(b), "%04u-%02u-%02u", rec.year, rec.month, rec.day);
                x["value"] = b;
              } else {
                x["value"] = nullptr;
              }
            } else if (rec.has_value) {
              wmbus::formatDecimal(rec.mantissa, rec.exp10, b, sizeof(b));
              x["value"] = b;
              x["unit"] = rec.unit;
            } else {
              x["value"] = nullptr;
            }
            return true;
          },
          &ctx);
      o["records_status"] = wmbus::toString(pr);
    } else {
      o["records_status"] = ok ? (hd.tpl == wmbus::TplType::Mfct ? "manufacturer_specific" : wmbus::toString(why))
                               : "not_decoded";
    }
    if (ok) {
      // Primary value and additional values as wMBusScope interprets them.
      static wmbus::Reading rd;
      rd = wmbus::decodeReading(data, data_len, hd);
      if (rd.value_from_walk_by || rd.walk_by_encrypted)
        o["qds_walk_by"] = rd.walk_by_encrypted ? "key_required" : "decoded";
      static scanner::ExtrasSnapshot xs;
      toExtrasSnapshot(rd.extras, r.uptime_ms, xs);
      fillExtras(o, xs, r.uptime_ms, false);
    }
  }
  static char hex[wmbus::kMaxRawFrame * 2 + 1];
  hexString(r.raw, r.raw_len, hex, sizeof(hex));
  o["raw_hex"] = hex;
}

static CmdError netResult(const net::Result& r) {
  static char msg[96];
  if (!r.code) return {};
  strlcpy(msg, r.message, sizeof(msg));
  return err(r.code, msg);
}

CmdError dispatch(const char* cmd, JsonObjectConst args, JsonObject data, Transport tr, bool* accepted) {
  auto& app = app::ctx();
  if (accepted) *accepted = false;

  // ---- USB-only commands (physical access required) -------------------
  if (!strcmp(cmd, "auth_show") || !strcmp(cmd, "auth_rotate_token") || !strcmp(cmd, "auth_rotate_ap_password")) {
    if (tr != Transport::Serial) return err("forbidden", "only available via USB serial");
    if (!strcmp(cmd, "auth_rotate_token") && !core::authRotateToken()) return err("storage_error", "NVS write failed");
    if (!strcmp(cmd, "auth_rotate_ap_password") && !core::authRotateApPassword())
      return err("storage_error", "NVS write failed");
    // Secrets leave the device only here, over the local USB cable.
    data["api_token"] = core::authApiToken();
    data["ap_password_generated"] = core::authApPassword();
    data["note"] = "secret values - do not log or share";
    return {};
  }

  if (!strcmp(cmd, "access")) {
    data["mode"] = core::toString(core::authAccessMode());
    data["token_auth"] = core::kTokenAuthEnabled;
    JsonArray p = data["token_required_for"].to<JsonArray>();
    if (core::kTokenAuthEnabled)
      for (const char* c : {"network_set", "network_confirm", "network_rollback", "network_reset", "restart", "access_set",
                            "meter_key_set", "meter_key_clear"})
        p.add(c);
    data["note"] = !core::kTokenAuthEnabled ? "token authentication is switched off in this firmware (local network only)"
                   : core::authAccessMode() == core::AccessMode::Open
                       ? "open: no token needed in the local network except for the listed actions"
                       : "token: every API call requires the bearer token";
    return {};
  }
  if (!strcmp(cmd, "access_set")) {
    if (!core::kTokenAuthEnabled) return err("not_supported", "token authentication is switched off in this firmware");
    const char* m = args["mode"] | "";
    core::AccessMode mode;
    if (!strcmp(m, "open")) mode = core::AccessMode::Open;
    else if (!strcmp(m, "token")) mode = core::AccessMode::Token;
    else return err("invalid_argument", "mode must be open|token");
    if (!core::authSetAccessMode(mode)) return err("storage_error", "NVS write failed");
    data["mode"] = core::toString(mode);
    return {};
  }
  if (!strcmp(cmd, "devices")) {
    uint32_t evicted = 0;
    const size_t nm = scanner::metersSnapshot(g_meter_snap, scanner::kMaxMeters);
    const uint32_t now = nowMs();
    data["enabled"] = scanner::discoveryEnabled();
    data["capacity"] = scanner::discoveryCapacity();
    data["evicted"] = evicted;
    data["note"] = "RAM only, cleared at reboot; values only from unencrypted telegrams";
    // Paginated: a full table as one JSON document would not fit the heap.
    const uint32_t offset = args["offset"] | 0u;
    // Without PSRAM 8 per page keeps the JSON around 4-5 KB: with the
    // identification fields of 0.9.0, 16 per page aborted the web server
    // (heap, 2026-12-02). The page size comes from the memory plan.
    if (!g_dev_snap_cap) return err("low_memory", "page buffer not allocated");
    uint32_t limit = args["limit"] | 8u;
    if (limit == 0 || limit > g_dev_snap_cap) limit = g_dev_snap_cap;
    size_t n = 0;
    const size_t got = scanner::discoverySnapshot(g_dev_snap, offset, limit, n, evicted);
    data["total"] = n;
    data["offset"] = offset;
    JsonArray a = data["devices"].to<JsonArray>();
    char t[12];
    for (size_t i = 0; i < got; ++i) {
      const scanner::DeviceEntry& d = g_dev_snap[i];
      JsonObject o = a.add<JsonObject>();
      char id[9];
      snprintf(id, sizeof(id), "%02X%02X%02X%02X", d.id_bcd[3], d.id_bcd[2], d.id_bcd[1], d.id_bcd[0]);
      o["id"] = id;
      char man[4];
      if (wmbus::decodeManufacturer(d.m_field, man)) o["manufacturer"] = man;
      else o["manufacturer"] = nullptr;
      if (!man[0]) {
        snprintf(t, sizeof(t), "0x%04X", d.m_field);
        o["manufacturer_code"] = t;
      }
      o["version"] = d.version;
      snprintf(t, sizeof(t), "0x%02X", d.device_type);
      o["device_type"] = t;
      o["device_type_name"] = wmbus::mediumName(d.m_field, d.device_type);
      o["mode"] = scanner::toString(static_cast<scanner::RxMode>(d.mode));
      if (d.security_mode >= 0) o["security_mode"] = d.security_mode; else o["security_mode"] = nullptr;
      // encrypted: true/false only if the header (or the walk-by block) says
      // so; proprietary formats stay null ("unknown").
      const auto sec = static_cast<wmbus::Security>(d.security);
      if (d.count && d.security_mode >= 0 && d.security_mode != 0 && d.encrypted_blocks != 0) o["encrypted"] = true;
      else if (sec == wmbus::Security::Encrypted || sec == wmbus::Security::Unsupported) o["encrypted"] = true;
      else if (sec == wmbus::Security::None) o["encrypted"] = false;
      else o["encrypted"] = nullptr;
      fillSecurity(o, d.security);
      fillIdentity(o, d.ident_m, d.ident_version, d.ident_type, d.driver, true,
                   d.ident_m != (d.m_field & 0x7FFF) || d.ident_version != d.version || d.ident_type != d.device_type);
      if (d.has_status) {  // TPL status byte; decoded form via /telegrams (own meters)
        snprintf(t, sizeof(t), "0x%02X", d.tpl_status);
        o["status_byte"] = t;
      }
      o["count"] = d.count;
      o["crc_fail"] = d.crc_fail;
      o["last_seen_ms_ago"] = now - d.last_ms;
      if (d.iv_min_ms) o["interval_min_ms"] = d.iv_min_ms; else o["interval_min_ms"] = nullptr;
      o["rssi_dbm"] = d.rssi_last_x2 / 2.0;
      o["rssi_min_dbm"] = d.rssi_min_x2 / 2.0;
      o["rssi_max_dbm"] = d.rssi_max_x2 / 2.0;
      fillValue(o, d.value, now);
      bool own = false;
      for (size_t k = 0; k < nm && !own; ++k)
        own = !strcmp(g_meter_snap[k].cfg.id, id) &&
              (!g_meter_snap[k].cfg.manufacturer[0] || !strcmp(g_meter_snap[k].cfg.manufacturer, man));
      o["own"] = own;
    }
    return {};
  }
  if (!strcmp(cmd, "meter_key_set")) {
    // Write-only: the key is never echoed, logged or returned.
    const char* id = argStr(args, "id");
    const char* hex = argStr(args, "key");
    uint8_t key[16];
    bool ok = hex && strlen(hex) == 32;
    for (int i = 0; ok && i < 16; ++i) {
      auto nib = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
      };
      const int a = nib(hex[2 * i]), b = nib(hex[2 * i + 1]);
      ok = a >= 0 && b >= 0;
      key[i] = static_cast<uint8_t>((a << 4) | b);
    }
    if (!ok) {
      wmbus::secureZero(key, sizeof(key));
      return err("invalid_argument", "key must be 32 hex digits (AES-128)");
    }
    const CmdError e = meterResult(scanner::metersSetKey(id, key));
    wmbus::secureZero(key, sizeof(key));
    if (e.code) return e;
    data["id"] = id;
    data["key_set"] = true;
    data["note"] = "key stored (write-only); used to decrypt this meter's telegrams (OMS mode 5, QUNDIS walk-by)";
    return {};
  }
  if (!strcmp(cmd, "meter_key_clear")) {
    const CmdError e = meterResult(scanner::metersClearKey(argStr(args, "id")));
    if (e.code) return e;
    data["id"] = argStr(args, "id");
    data["key_set"] = false;
    return {};
  }
  if (!strcmp(cmd, "catalog")) {
    data["manufacturers"] = wmbus::manufacturerCount();
    data["families"] = wmbus::familyCount();
    data["models"] = wmbus::modelCount();
    data["source"] = "wmbusmeters detection data (facts) + DLMS FLAG manufacturer list (CC0); docs/COMPATIBILITY.md";
    JsonArray dr = data["drivers"].to<JsonArray>();
    for (uint8_t i = 0; i < static_cast<uint8_t>(wmbus::Driver::Count); ++i) {
      JsonObject x = dr.add<JsonObject>();
      x["id"] = wmbus::toString(static_cast<wmbus::Driver>(i));
      x["name"] = wmbus::driverDescription(static_cast<wmbus::Driver>(i));
    }
    JsonArray cl = data["classes"].to<JsonArray>();
    for (uint8_t i = 0; i < static_cast<uint8_t>(wmbus::DeviceClass::Count); ++i)
      cl.add(wmbus::toString(static_cast<wmbus::DeviceClass>(i)));
    JsonObject lv = data["support_levels"].to<JsonObject>();
    lv["1"] = "manufacturer known";
    lv["2"] = "device type recognised";
    lv["3"] = "model identified";
    lv["4"] = "decoder implemented";
    lv["5"] = "decoder tested with reference telegrams";
    lv["6"] = "decoder verified with real hardware";
    uint16_t per[7] = {0};
    for (size_t i = 0; i < wmbus::familyCount(); ++i) per[wmbus::familyAt(i).level % 7]++;
    JsonObject fl = data["families_per_level"].to<JsonObject>();
    for (int i = 3; i <= 6; ++i) fl[String(i)] = per[i];
    JsonArray enc = data["encryption_states"].to<JsonArray>();
    for (const char* s : {"none", "key_missing", "decrypted", "decryption_failed", "method_not_supported", "unknown"})
      enc.add(s);
    JsonArray sm = data["decryption_supported"].to<JsonArray>();
    sm.add("oms_mode5_aes128_cbc");
    sm.add("qundis_walk_by_aes128_cbc");
    return {};
  }
  if (!strcmp(cmd, "catalog_manufacturers")) {
    const char* q = argStr(args, "q");
    const uint32_t offset = args["offset"] | 0u;
    uint32_t limit = args["limit"] | 50u;
    if (limit == 0 || limit > 100) limit = 100;
    auto ciContains = [](const char* hay, const char* needle) {
      if (!needle || !*needle) return true;
      const size_t n = strlen(needle);
      for (const char* p = hay; *p; ++p)
        if (strncasecmp(p, needle, n) == 0) return true;
      return false;
    };
    JsonArray a = data["manufacturers"].to<JsonArray>();
    uint32_t matched = 0;
    for (size_t i = 0; i < wmbus::manufacturerCount(); ++i) {
      uint16_t m;
      const char* name;
      wmbus::manufacturerAt(i, m, name);
      char code[4];
      wmbus::decodeManufacturer(m, code);
      if (!ciContains(code, q) && !ciContains(name, q)) continue;
      if (matched++ < offset || a.size() >= limit) continue;
      JsonObject x = a.add<JsonObject>();
      x["code"] = code;
      char t[8];
      snprintf(t, sizeof(t), "0x%04X", m);
      x["m_field"] = t;
      x["name"] = name;
    }
    data["total"] = matched;
    data["offset"] = offset;
    return {};
  }
  if (!strcmp(cmd, "catalog_families")) {
    const char* cls = argStr(args, "class");
    const char* man = argStr(args, "manufacturer");
    const char* q = argStr(args, "q");
    const uint32_t min_level = args["min_level"] | 0u;
    const uint32_t offset = args["offset"] | 0u;
    uint32_t limit = args["limit"] | 15u;
    if (limit == 0 || limit > 15) limit = 15;  // keeps the JSON below ~6 KB
    const uint16_t mf = man ? wmbus::encodeManufacturer(man) : 0;
    JsonArray a = data["families"].to<JsonArray>();
    uint32_t matched = 0;
    for (size_t i = 0; i < wmbus::familyCount(); ++i) {
      const wmbus::FamilyRow& f = wmbus::familyAt(i);
      if (cls && *cls && strcmp(cls, wmbus::toString(static_cast<wmbus::DeviceClass>(f.cls)))) continue;
      if (f.level < min_level) continue;
      if (q && *q && !strcasestr(f.model, q) && !strcasestr(f.id, q) && !strcasestr(f.brand, q)) continue;
      if (mf) {
        bool hit = false;
        for (size_t k = 0; k < wmbus::modelCount() && !hit; ++k)
          hit = wmbus::modelAt(k).family == i && wmbus::modelAt(k).m == mf;
        if (!hit) continue;
      }
      if (matched++ < offset || a.size() >= limit) continue;
      JsonObject x = a.add<JsonObject>();
      x["id"] = f.id;
      x["model"] = f.model;
      x["brand"] = f.brand;
      x["class"] = wmbus::toString(static_cast<wmbus::DeviceClass>(f.cls));
      x["driver"] = wmbus::toString(static_cast<wmbus::Driver>(f.driver));
      x["support_level"] = f.level;
      x["reference_telegrams"] = f.ref_tests;
      JsonArray mv = x["detect"].to<JsonArray>();
      for (size_t k = 0; k < wmbus::modelCount(); ++k) {
        const wmbus::ModelRow& r = wmbus::modelAt(k);
        if (r.family != i) continue;
        char code[4], t[16];
        wmbus::decodeManufacturer(r.m, code);
        if (r.version_any) snprintf(t, sizeof(t), "%s,*,%02X", code, r.type);
        else snprintf(t, sizeof(t), "%s,%02X,%02X", code, r.version, r.type);
        mv.add(t);
      }
    }
    data["total"] = matched;
    data["offset"] = offset;
    return {};
  }
  if (!strcmp(cmd, "catalog_lookup")) {
    // manufacturer: 3 letters; version/type: hex ("1A", "0x1A") or decimal number
    const char* man = argStr(args, "manufacturer");
    const uint16_t m = man ? wmbus::encodeManufacturer(man) : 0;
    auto num = [&](const char* k, long& out) {
      if (args[k].is<int>()) { out = args[k].as<int>(); return true; }
      const char* s = argStr(args, k);
      if (!s || !*s) return false;
      char* end = nullptr;
      out = strtol(s, &end, 16);
      return end && *end == 0;
    };
    long v = -1, t = -1;
    if (!m || !num("version", v) || !num("type", t) || v < 0 || v > 255 || t < 0 || t > 255)
      return err("invalid_argument", "manufacturer (3 letters), version and type (hex) required");
    data["manufacturer"] = man;
    fillIdentity(data, m, static_cast<uint8_t>(v), static_cast<uint8_t>(t), 0);
    return {};
  }
  if (!strcmp(cmd, "devices_clear")) {
    scanner::discoveryClear();
    data["cleared"] = true;
    return {};
  }
  if (!strcmp(cmd, "discovery_set")) {
    if (!args["enabled"].is<bool>()) return err("invalid_argument", "enabled must be true|false");
    const bool on = args["enabled"];
    Preferences p;
    if (!p.begin("ms_disc", false)) return err("storage_error", "NVS open failed");
    p.putBool("on", on);
    p.end();
    scanner::discoverySetEnabled(on);
    data["enabled"] = on;
    return {};
  }
  if (!strcmp(cmd, "health")) {
    const auto s = scanner::radioStatus();
    const auto& c = scanner::counters();
    JsonArray w = data["warnings"].to<JsonArray>();
    JsonArray e = data["errors"].to<JsonArray>();
    JsonArray info = data["info"].to<JsonArray>();  // normal conditions, do not degrade status
    if (!app.hw.radio.family_ok) e.add("radio_not_detected");
    if (app.safe_mode) e.add("safe_mode_after_crashes");
    if (s.state == scanner::RadioState::Error) e.add("radio_error");
    if (s.state == scanner::RadioState::Stopped) w.add("scan_stopped");
    if (c.queue_drops.load()) w.add("radio_queue_drops");
    if (c.fifo_overruns.load()) w.add("fifo_overruns");
    // The RAM ring keeps the newest 32 own telegrams; overwriting older ones
    // is normal in continuous operation (was a false "degraded" until 0.5.2).
    if (c.ring_overwrites.load()) info.add("telegram_ring_overwrites");
    if (mqtt::disconnectedForMs() >= 5UL * 60UL * 1000UL) w.add("mqtt_disconnected");
    if (!net::timeSynced()) w.add("time_not_synced");
    if (ESP.getMinFreeHeap() < 30000) w.add("low_heap");
    data["status"] = e.size() ? "error" : (w.size() ? "degraded" : "ok");
    return {};
  }
  if (!strcmp(cmd, "capabilities")) {
    data["board_profile"] = board::kProfile.id;
    data["radio_chip"] = board::kProfile.radio_family;
    data["radio_detected"] = app.hw.radio.family_ok;
    JsonArray a = data["radio_profiles"].to<JsonArray>();
    for (size_t i = 0; i < radio::kProfileCount; ++i) {
      JsonObject p = a.add<JsonObject>();
      p["id"] = radio::kProfiles[i].id;
      p["modes"] = radio::kProfiles[i].modes;
      p["supported"] = profileSupported(radio::kProfiles[i]) && app.hw.radio.family_ok;
    }
    JsonObject m = data["modes"].to<JsonObject>();
    m["C1"] = "supported";
    m["T1"] = "supported";
    m["S1"] = "not_implemented";
    m["transmit"] = "never";  // RX-only by design
    JsonObject i = data["interfaces"].to<JsonObject>();
    i["usb_serial_ndjson"] = true;
    i["http_api"] = true;
    i["websocket"] = true;
    i["oled"] = app.hw.oled_present;
    i["display_settings"] = true;  // /display: pages, on-time, night mode, button, custom hardware
    i["status_led"] = true;        // /led: patterns, brightness, night, custom GPIO, "find device"
    i["sd_logging"] = board::kProfile.sd_cs >= 0;
    i["history"] = board::kProfile.sd_cs >= 0;  // daily/monthly consumption from the SD card
    i["email_reports"] = true;
    i["mqtt"] = true;
    i["fbh"] = fbh::enabled();  // FHZ
    i["mqtt_tls"] = false;
    i["home_assistant_discovery"] = true;
    i["ota"] = true;
    i["payload_decoding_on_device"] = true;  // unencrypted EN 13757-3 records
    // Phase 1 (0.9.2): detected hardware and every feature with state/reason.
    // The booleans above stay for older clients.
    fillCapabilityHardware(data["hardware"].to<JsonObject>());
    fillCapabilityFeatures(data["features"].to<JsonObject>());
    fillCapabilityResources(data["resources"].to<JsonObject>());
    return {};
  }
  if (!strcmp(cmd, "selftest")) {
    // Non-destructive: radio register read via the radio task, FS, heap.
    static scanner::RegDump d;
    const bool radio_ok = scanner::requestRegDump(d) && d.snap.alive;
    data["radio_task_responds"] = radio_ok;
    data["radio_opmode"] = d.valid ? d.snap.mode : -1;
    data["littlefs_mounted"] = LittleFS.totalBytes() > 0;
    data["heap_free"] = ESP.getFreeHeap();
    data["heap_min_free"] = ESP.getMinFreeHeap();
    data["result"] = radio_ok ? "pass" : "fail";
    return {};
  }
  if (!strcmp(cmd, "logs")) {
    const uint32_t after = args["after_seq"] | 0u;
    uint32_t limit = args["limit"] | 24u;
    if (limit == 0 || limit > 24) limit = 24;
    const size_t n = core::logRingQuery(after, g_log_snap, limit);
    data["newest_seq"] = core::logRingNewest();
    JsonArray a = data["items"].to<JsonArray>();
    for (size_t i = 0; i < n; ++i) {
      JsonObject e = a.add<JsonObject>();
      e["seq"] = g_log_snap[i].seq;
      e["uptime_ms"] = g_log_snap[i].uptime_ms;
      e["level"] = g_log_snap[i].level;
      e["msg"] = g_log_snap[i].msg;
    }
    return {};
  }
  if (!strcmp(cmd, "telegram_get")) {
    static scanner::TelegramRecord rec;
    const uint32_t seq = args["seq"] | 0u;
    if (!scanner::storeGet(seq, rec)) return err("not_found", "telegram no longer in ring buffer");
    fillTelegram(data, rec, true);
    return {};
  }
  if (app.safe_mode && !strncmp(cmd, "network", 7)) {
    return err("unavailable", "network is disabled in safe mode (repeated crashes); restart to leave safe mode");
  }
  if (!strcmp(cmd, "network")) {
    net::fillStatus(data);
    return {};
  }
  if (!strcmp(cmd, "network_set")) {
    const CmdError e = netResult(net::applyCandidate(args));
    if (e.code) return e;
    if (accepted) *accepted = true;
    net::fillStatus(data);
    return {};
  }
  if (!strcmp(cmd, "network_confirm")) {
    const CmdError e = netResult(net::confirm());
    if (e.code) return e;
    data["confirmed"] = true;
    return {};
  }
  if (!strcmp(cmd, "network_rollback")) {
    const CmdError e = netResult(net::rollback());
    if (e.code) return e;
    if (accepted) *accepted = true;
    data["rollback"] = "started";
    return {};
  }
  if (!strcmp(cmd, "network_reset")) {
    // Sensitive: requires an explicit confirmation word in the request.
    const char* c = args["confirm"] | "";
    if (strcmp(c, "RESET")) return err("confirmation_required", "send {\"confirm\":\"RESET\"}");
    net::resetNetwork();
    data["reset"] = "started";
    data["note"] = "meters and radio settings are not affected";
    return {};
  }
  if (!strcmp(cmd, "network_scan")) {
    const uint32_t id = net::startScan();
    if (id == 0) return err("busy", "scan already running");
    if (accepted) *accepted = true;
    data["job_id"] = id;
    return {};
  }
  if (!strcmp(cmd, "job")) {
    const uint32_t id = args["id"] | 0u;
    if (!net::fillScanJob(id, data) && !mqtt::fillTestJob(id, data) && !display::fillScanJob(id, data) &&
        !storage::fillJob(id, data) && !mail::fillJob(id, data))
      return err("not_found", "unknown job");
    return {};
  }
  if (!strcmp(cmd, "mqtt")) {
    mqtt::fillStatus(data);
    return {};
  }
  if (!strcmp(cmd, "fbh")) {
    fbh::fillStatus(data);
    return {};
  }
  if (!strcmp(cmd, "fbh_set")) {
    const fbh::Result r = fbh::applyConfig(args);
    if (r.code) return err(r.code, r.message);
    fbh::fillStatus(data);
    return {};
  }
  // FHZ: IR head, raw capture and floor heating commands
  if (!strcmp(cmd, "ir")) {
    irm::fill(data, args["raw"] | true);
    return {};
  }
  if (!strcmp(cmd, "ir_read")) {
    if (!irm::available()) return err("not_available", "ir head not compiled in");
    if (!irm::requestRead()) return err("busy", "readout already running");
    data["read"] = "requested";
    return {};
  }
  if (!strcmp(cmd, "ir_set")) {
    const char* e = nullptr;
    if (!irm::configure(args, &e)) return err("invalid_argument", e);
    irm::fill(data, false);
    return {};
  }
  if (!strcmp(cmd, "rawcap")) {
    scanner::rawcap::fill(data, true);
    return {};
  }
  if (!strcmp(cmd, "rawcap_set")) {
    scanner::rawcap::configure(args);
    scanner::rawcap::fill(data, false);
    return {};
  }
  if (!strcmp(cmd, "fbh_scan")) {
    const fbh::Result r = fbh::requestScan();
    if (r.code) return err(r.code, r.message);
    data["scan"] = "requested";
    return {};
  }
  if (!strcmp(cmd, "display")) {
    display::fillStatus(data, (args["gpio"] | 1) != 0);  // ?gpio=0: without the GPIO overview
    return {};
  }
  if (!strcmp(cmd, "display_set") || !strcmp(cmd, "display_action") || !strcmp(cmd, "display_scan")) {
    if (app.safe_mode) return err("unavailable", "safe mode: display is disabled");
    if (!strcmp(cmd, "display_set")) {
      const display::Result r = display::applyConfig(args);
      if (r.code) return err(r.code, r.message);
      display::fillStatus(data);
      return {};
    }
    if (!strcmp(cmd, "display_action")) {
      const display::Result r = display::action(argStr(args, "action"));
      if (r.code) return err(r.code, r.message);
      data["action"] = argStr(args, "action");
      return {};
    }
    display::Result r;
    const uint32_t id = display::startScan(args, r);
    if (!id) return err(r.code, r.message);
    data["job_id"] = id;
    if (accepted) *accepted = true;
    return {};
  }
  if (!strcmp(cmd, "led")) {
    led::fillStatus(data);
    return {};
  }
  if (!strcmp(cmd, "led_set")) {
    const led::Result r = led::applyConfig(args);
    if (r.code) return err(r.code, r.message);
    led::fillStatus(data);
    return {};
  }
  if (!strcmp(cmd, "led_action")) {
    const led::Result r = led::action(argStr(args, "action"));
    if (r.code) return err(r.code, r.message);
    data["action"] = argStr(args, "action");
    return {};
  }
  if (!strcmp(cmd, "mqtt_set") || !strcmp(cmd, "mqtt_test")) {
    if (app.safe_mode) return err("unavailable", "safe mode: MQTT is disabled");
    if (!strcmp(cmd, "mqtt_set")) {
      const mqtt::Result r = mqtt::applyConfig(args);
      if (r.code) return err(r.code, r.message);
      mqtt::fillStatus(data);
      return {};
    }
    mqtt::Result r;
    const uint32_t id = mqtt::startTest(args, r);
    if (!id) return err(r.code, r.message);
    data["job_id"] = id;
    if (accepted) *accepted = true;
    return {};
  }
  if (!strcmp(cmd, "storage")) {
    JsonObject f = data["littlefs"].to<JsonObject>();
    f["total_bytes"] = LittleFS.totalBytes();
    f["used_bytes"] = LittleFS.usedBytes();
    storage::fillStatus(data["sd"].to<JsonObject>());
    data["ram_ring"]["capacity"] = scanner::storeCapacity();
    uint32_t o, n;
    scanner::storeRange(o, n);
    data["ram_ring"]["oldest_seq"] = o;
    data["ram_ring"]["newest_seq"] = n;
    core::fillFlashWear(data["flash_wear"].to<JsonObject>());
    data["logging"] = !storage::mounted() ? "ram_only" : (strcmp(storage::medium(), "flash") ? "ram_and_sd" : "ram_and_flash");
    return {};
  }
  if (app.safe_mode && (!strcmp(cmd, "storage_set") || !strcmp(cmd, "storage_action") || !strcmp(cmd, "storage_format"))) {
    return err("unavailable", "safe mode: storage logging is disabled");
  }
  if (!strcmp(cmd, "storage_set")) {
    const storage::Result r = storage::applyConfig(args);
    if (r.code) return err(r.code, r.message);
    storage::fillStatus(data["sd"].to<JsonObject>());
    return {};
  }
  if (!strcmp(cmd, "storage_action")) {
    const storage::Result r = storage::action(args["action"] | "");
    if (r.code) return err(r.code, r.message);
    data["requested"] = args["action"] | "";
    return {};
  }
  if (!strcmp(cmd, "storage_format")) {
    storage::Result r;
    const uint32_t id = storage::startFormat(args, r);
    if (!id) return err(r.code, r.message);
    data["job_id"] = id;
    if (accepted) *accepted = true;
    return {};
  }
  if (!strcmp(cmd, "storage_files")) {
    const storage::Result r = storage::listFiles(args["dir"] | "", data);
    if (r.code) return err(r.code, r.message);
    return {};
  }
  if (!strcmp(cmd, "history")) {
    const storage::Result r =
        storage::fillHistory(argStr(args, "meter_id"), args["resolution"] | "day", args["count"] | 0u, data);
    if (r.code) return err(r.code, r.message);
    return {};
  }
  if (!strcmp(cmd, "mail")) {
    mail::fillStatus(data);
    return {};
  }
  if (app.safe_mode && (!strcmp(cmd, "mail_set") || !strcmp(cmd, "mail_test") || !strcmp(cmd, "mail_send"))) {
    return err("unavailable", "safe mode: e-mail is disabled");
  }
  if (!strcmp(cmd, "mail_set")) {
    const mail::Result r = mail::applyConfig(args);
    if (r.code) return err(r.code, r.message);
    mail::fillStatus(data);
    return {};
  }
  if (!strcmp(cmd, "mail_test") || !strcmp(cmd, "mail_send")) {
    mail::Result r;
    const uint32_t id = !strcmp(cmd, "mail_test") ? mail::startTest(args, r) : mail::sendNow(args["report"] | "", r);
    if (!id) return err(r.code, r.message);
    data["job_id"] = id;
    if (accepted) *accepted = true;
    return {};
  }

  if (!strcmp(cmd, "ping")) {
    data["pong"] = true;
    data["boot_id"] = core::bootId();
    return {};
  }
  if (!strcmp(cmd, "system")) {
    core::fillSystem(data);
    return {};
  }
  if (!strcmp(cmd, "status")) {
    data["app_state"] = app::toString(app.state);
    data["safe_mode"] = app.safe_mode;
    data["boot_id"] = core::bootId();
    data["uptime_ms"] = nowMs();
    fillScanStatus(data["scan"].to<JsonObject>());
    JsonObject n = data["network"].to<JsonObject>();
    n["sta_connected"] = net::staConnected();
    n["ap_active"] = net::apActive();
    n["time_synced"] = net::timeSynced();
    // 0.9.2: the web UI starts with /status alone (no /system, /network).
    n["transaction_state"] = net::transactionState();
    data["board_name"] = board::kProfile.name;
    data["mqtt"]["state"] = mqtt::stateString();
    data["heap_free"] = ESP.getFreeHeap();
    data["heap_min_free"] = ESP.getMinFreeHeap();
    // Byte-addressable heap (without IRAM): the limit that matters for buffers.
    data["heap_8bit_min_free"] = heap_caps_get_minimum_free_size(MALLOC_CAP_8BIT);
    return {};
  }
  if (!strcmp(cmd, "diagnostics")) {
    core::fillSystem(data["system"].to<JsonObject>());
    core::fillHardware(data["hardware"].to<JsonObject>(), app.hw);
    core::fillInventory(data["hardware"]["inventory"].to<JsonObject>(), app.inv);
    fillCounters(data["counters"].to<JsonObject>());
    JsonObject st = data["task_stack_free_bytes"].to<JsonObject>();
    st["radio"] = scanner::radioTaskStackFree();
    st["processor"] = scanner::processorTaskStackFree();
    st["current"] = uxTaskGetStackHighWaterMark(nullptr);
    for (const char* n : {"loopTask", "async_tcp", "serial_api", "ws_pub", "mqtt", "net", "oled", "tiT", "wifi"})
      if (TaskHandle_t h = xTaskGetHandle(n)) st[n] = uxTaskGetStackHighWaterMark(h);
    JsonObject ac = data["api"].to<JsonObject>();
    ac["http_requests"] = g_api_counters.http_requests;
    ac["http_errors"] = g_api_counters.http_errors;
    ac["auth_failures"] = core::authFailures();
    ac["rate_limited"] = g_api_counters.rate_limited;
    ac["ws_clients"] = g_api_counters.ws_clients;
    ac["ws_events_sent"] = g_api_counters.ws_events_sent;
    ac["ws_events_dropped"] = g_api_counters.ws_events_dropped;
    ac["low_memory_rejects"] = g_api_counters.low_memory_rejects;
    data["heap_max_alloc"] = ESP.getMaxAllocHeap();
    heapwatch::fill(data["heap_watch"].to<JsonObject>());
    return {};
  }
  if (!strcmp(cmd, "stats")) {
    fillCounters(data["counters"].to<JsonObject>());
    fillRssiHistograms(data["rssi_at_sync"].to<JsonObject>());
    fillScanStatus(data["scan"].to<JsonObject>());
    uint32_t oldest, newest;
    scanner::storeRange(oldest, newest);
    data["ring"]["oldest_seq"] = oldest;
    data["ring"]["newest_seq"] = newest;
    data["ring"]["capacity"] = scanner::storeCapacity();
    data["heap_min_free"] = ESP.getMinFreeHeap();
    return {};
  }
  if (!strcmp(cmd, "scan_start")) {
    if (!app.hw.radio.family_ok) return err("hardware_error", "radio not detected");
    if (!scanner::requestStart()) return err("busy", "radio task did not confirm");
    fillScanStatus(data);
    return {};
  }
  if (!strcmp(cmd, "scan_stop")) {
    if (!scanner::requestStop()) return err("busy", "radio task did not confirm");
    fillScanStatus(data);
    return {};
  }
  if (!strcmp(cmd, "scan_status")) {
    fillScanStatus(data);
    return {};
  }
  if (!strcmp(cmd, "radio_profiles")) {
    JsonArray a = data["profiles"].to<JsonArray>();
    for (size_t i = 0; i < radio::kProfileCount; ++i) fillProfile(a.add<JsonObject>(), radio::kProfiles[i]);
    data["default"] = radio::defaultProfile().id;
    return {};
  }
  if (!strcmp(cmd, "radio")) {
    const scanner::RadioStatus s = scanner::radioStatus();
    if (s.profile) fillProfile(data["active"].to<JsonObject>(), *s.profile);
    const scanner::RadioSettings saved = scanner::loadRadioSettings();
    data["saved"]["profile"] = saved.profile->id;
    data["saved"]["autostart"] = saved.autostart;
    data["state"] = scanner::toString(s.state);
    return {};
  }
  if (!strcmp(cmd, "radio_regs")) {
    static scanner::RegDump d;
    if (!scanner::requestRegDump(d)) return err("busy", "radio task did not respond");
    const radio::DriverInfo& di = radio::boardDriver().info();
    data["family"] = di.family;
    static char hex[sizeof(d.snap.data) * 2 + 1];
    if (!strcmp(di.family, "SX1276") && d.snap.len == 0x45) {
      // Field names unchanged since 0.5: registers 0x00..0x43 plus 0x5D.
      hexString(d.snap.data, 0x44, hex, sizeof(hex));
      data["regs_0x00_0x43"] = hex;
      data["reg_0x5d"] = d.snap.data[0x44];
    } else {
      hexString(d.snap.data, d.snap.len, hex, sizeof(hex));
      data["regs"] = hex;
    }
    data["uptime_ms"] = d.uptime_ms;
    const radio::ArmFailure af = scanner::lastArmFailure();
    data["last_failed_arm"]["irq_flags1"] = af.status;
    data["last_failed_arm"]["opmode"] = af.mode;
    data["last_failed_arm"]["reason"] =
        af.reason == 1 ? "no_pll_lock" : (af.reason == 2 ? "unexpected_opmode" : "none");
    return {};
  }
  if (!strcmp(cmd, "radio_set") || !strcmp(cmd, "radio_defaults")) {
    const radio::ProfileParams* p =
        !strcmp(cmd, "radio_defaults") ? &radio::defaultProfile() : radio::findProfile(argStr(args, "profile"));
    if (p == nullptr) return err("invalid_argument", "unknown profile");
    if (!p->implemented) return err("not_supported", "profile not implemented on this firmware");
    if (!radio::boardDriver().supports(*p)) return err("not_supported", "profile not supported by this radio chip");
    if (!scanner::requestProfile(p)) return err("busy", "radio task did not confirm");
    fillScanStatus(data);
    return {};
  }
  if (!strcmp(cmd, "radio_save")) {
    scanner::RadioSettings s = scanner::loadRadioSettings();
    s.profile = scanner::radioStatus().profile;
    if (args["autostart"].is<bool>()) s.autostart = args["autostart"].as<bool>();
    if (!scanner::saveRadioSettings(s)) return err("storage_error", "NVS write failed");
    data["profile"] = s.profile->id;
    data["autostart"] = s.autostart;
    return {};
  }
  if (!strcmp(cmd, "meters_list")) {
    const size_t n = scanner::metersSnapshot(g_meter_snap, scanner::kMaxMeters);
    JsonArray a = data["meters"].to<JsonArray>();
    for (size_t i = 0; i < n; ++i) fillMeter(a.add<JsonObject>(), g_meter_snap[i]);
    data["capacity"] = scanner::kMaxMeters;
    const auto& c = scanner::counters();
    data["foreign_frames_aggregate"] = c.foreign_frames.load();
    data["discovery_enabled"] = scanner::discoveryEnabled();
    return {};
  }
  if (!strcmp(cmd, "meters_add")) {
    const CmdError e = meterResult(scanner::metersAdd(argStr(args, "id"), argStr(args, "manufacturer"), argStr(args, "name")));
    if (e.code) return e;
    data["added"] = argStr(args, "id");
    // Taken over from the device list: start with what is already known.
    data["seeded_from_device_list"] = scanner::metersSeedFromDiscovery(argStr(args, "id"));
    return {};
  }
  if (!strcmp(cmd, "meters_remove")) {
    const CmdError e = meterResult(scanner::metersRemove(argStr(args, "id")));
    if (e.code) return e;
    data["removed"] = argStr(args, "id");
    return {};
  }
  if (!strcmp(cmd, "meters_rename")) {
    return meterResult(scanner::metersRename(argStr(args, "id"), argStr(args, "name")));
  }
  if (!strcmp(cmd, "telegrams")) {
    const uint32_t after = args["after_seq"] | 0u;
    uint32_t limit = args["limit"] | 4u;
    if (!g_tel_snap_cap) return err("low_memory", "page buffer not allocated");
    if (limit == 0 || limit > g_tel_snap_cap) limit = g_tel_snap_cap;
    // ?values=1 / true (query strings arrive as number or text)
    const JsonVariantConst vq = args["values"];
    const bool with_values = vq.is<bool>() ? vq.as<bool>()
                             : vq.is<int>() ? vq.as<int>() == 1
                             : (vq.is<const char*>() && !strcmp(vq.as<const char*>(), "true"));
    if (with_values) limit = 1;  // heap: the value list is large
    // ?records=0: list without the data record list (~1.5 KB less per
    // telegram; the web UI uses it, PLAN_HARDWARE 0.1). Default 1 (compatible).
    const JsonVariantConst rq = args["records"];
    bool with_records = !((rq.is<int>() && rq.as<int>() == 0) || (rq.is<bool>() && !rq.as<bool>()) ||
                          (rq.is<const char*>() && !strcmp(rq.as<const char*>(), "false")));
    // ?brief=1: header fields and raw HEX only, like the WebSocket event
    // (~1.0 KB instead of ~2.6 KB per telegram; measured 0.9.1).
    const JsonVariantConst bq = args["brief"];
    const bool brief = (bq.is<int>() && bq.as<int>() == 1) || (bq.is<bool>() && bq.as<bool>()) ||
                       (bq.is<const char*>() && !strcmp(bq.as<const char*>(), "true"));
    if (brief) with_records = false;
    int midx = -1;
    if (const char* mid = argStr(args, "meter_id")) {
      char id[9];
      if (!scanner::normaliseMeterId(mid, id)) return err("invalid_argument", "meter_id");
      const size_t n = scanner::metersSnapshot(g_meter_snap, scanner::kMaxMeters);
      for (size_t i = 0; i < n; ++i)
        if (!strcmp(g_meter_snap[i].cfg.id, id)) midx = static_cast<int>(i);
      if (midx < 0) return err("not_found", "meter not on whitelist");
    }
    const size_t n = scanner::storeQuery(after, midx, g_tel_snap, limit);
    uint32_t oldest, newest;
    scanner::storeRange(oldest, newest);
    data["oldest_seq"] = oldest;
    data["newest_seq"] = newest;
    data["gap"] = (after != 0 && oldest > after + 1);  // records lost since after_seq
    JsonArray a = data["items"].to<JsonArray>();
    for (size_t i = 0; i < n; ++i) fillTelegram(a.add<JsonObject>(), g_tel_snap[i], with_values && !brief, with_records, !brief);
    return {};
  }
  if (!strcmp(cmd, "stream")) {
    g_stream = args["on"] | false;
    data["stream"] = g_stream;
    return {};
  }
  if (!strcmp(cmd, "restart")) {
    data["restarting"] = true;
    scheduleRestart(500);  // after the response has been sent
    return {};
  }
  if (!strcmp(cmd, "help")) {
    JsonArray a = data["commands"].to<JsonArray>();
    for (const char* c : {"ping", "system", "status", "diagnostics", "stats", "scan_start", "scan_stop", "scan_status",
                          "radio", "radio_profiles", "radio_set", "radio_defaults", "radio_save", "radio_regs", "meters_list",
                          "meters_add", "meters_remove", "meters_rename", "telegrams", "telegram_get", "stream", "restart",
                          "health", "capabilities", "selftest", "logs", "network", "network_set", "network_confirm",
                          "network_rollback", "network_reset", "network_scan", "job", "storage", "auth_show",
                          "auth_rotate_token", "auth_rotate_ap_password", "access", "access_set", "devices",
                          "devices_clear", "discovery_set", "mqtt", "mqtt_set", "mqtt_test", "display", "display_set",
                          "display_action", "display_scan", "led", "led_set", "led_action", "storage_set", "storage_action",
                          "storage_format", "storage_files", "history", "mail", "mail_set", "mail_test", "mail_send",
                          "meter_key_set", "meter_key_clear", "catalog", "catalog_manufacturers", "catalog_families",
                          "catalog_lookup", "fbh", "fbh_set", "fbh_scan", "rawcap", "rawcap_set", "ir", "ir_read", "ir_set", "help"})
      a.add(c);
    return {};
  }
  return err("unknown_command", cmd);
}

void commandsBegin() {
  const auto& rp = core::resources();
  if (!g_tel_snap) {
    if (void* p = core::planAlloc(rp.telegrams_per_page * sizeof(scanner::TelegramRecord))) {
      g_tel_snap = static_cast<scanner::TelegramRecord*>(p);
      g_tel_snap_cap = rp.telegrams_per_page;
    }
  }
  if (!g_dev_snap) {
    if (void* p = core::planAlloc(rp.devices_per_page * sizeof(scanner::DeviceEntry))) {
      g_dev_snap = static_cast<scanner::DeviceEntry*>(p);
      g_dev_snap_cap = rp.devices_per_page;
    }
  }
}

}  // namespace api
