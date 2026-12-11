#include "capabilities.h"

#include <LittleFS.h>
#include <esp_heap_caps.h>
#include <stdio.h>
#include <string.h>

#include "app_context.h"
#include "board_profile.h"
#include "display/oled.h"
#include "board/status_led.h"
#include "mail/mail_service.h"
#include "mail/smtp_client.h"
#include "mqtt/mqtt_service.h"
#include "scanner/discovery.h"
#include "core/resource_plan.h"
#include "board/frontend.h"
#include "radio/driver.h"
#include "scanner/rx_types.h"
#include "scanner/telegram_store.h"
#include "storage/sd_log.h"

namespace api {
namespace {

constexpr const char* kSafeMode = "Abgesicherter Modus nach wiederholten Abstürzen – nur Funk und USB aktiv";

// reason may be a temporary buffer: char* is copied by ArduinoJson.
void feat(JsonObject f, const char* key, const char* state, char* reason) {
  JsonObject o = f[key].to<JsonObject>();
  o["state"] = state;
  if (reason && reason[0]) o["reason"] = reason;
}
void feat(JsonObject f, const char* key, const char* state, const char* reason = nullptr) {
  JsonObject o = f[key].to<JsonObject>();
  o["state"] = state;
  if (reason) o["reason"] = reason;  // static literal
}

bool radioUsable() {
  const auto& hw = app::ctx().hw;
  return hw.radio_probed && hw.radio.family_ok && hw.radio.write_readback_ok;
}

// Byte heap after start (inventory), or the current value during the first 30 s.
void heapAfterStart(uint32_t& free8, uint32_t& block8) {
  const auto& inv = app::ctx().inv;
  if (inv.heap_captured) {
    free8 = inv.heap8_free;
    block8 = inv.heap8_block;
  } else {
    free8 = heap_caps_get_free_size(MALLOC_CAP_8BIT);
    block8 = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
  }
}

bool tlsFits() {
  if (app::ctx().inv.psram_size > 0) return true;
  uint32_t f, b;
  heapAfterStart(f, b);
  return f >= mail::kTlsMinFreeHeap && b >= mail::kTlsMinBlock;
}

void tlsReason(char* buf, size_t cap) {
  uint32_t f, b;
  heapAfterStart(f, b);
  snprintf(buf, cap, "TLS braucht ca. %u KB freien RAM (Block %u KB); nach dem Start frei: %u KB, größter Block %u KB, kein PSRAM",
           static_cast<unsigned>(mail::kTlsMinFreeHeap / 1024), static_cast<unsigned>(mail::kTlsMinBlock / 1024),
           static_cast<unsigned>(f / 1024), static_cast<unsigned>(b / 1024));
}

// SD card based features: logging and history.
void sdFeature(JsonObject f, const char* key, bool needs_logging) {
  const char* st = storage::stateString();
  if (!strcmp(st, "not_in_profile"))
    return feat(f, key, "no_hardware", "Board hat keinen SD-Slot und keinen Aufzeichnungsbereich im Flash");
  if (!strcmp(storage::medium(), "flash")) {  // internal flash partition
    if (!strcmp(st, "no_filesystem")) return feat(f, key, "error", "Aufzeichnungsbereich im Flash beschädigt (Formatieren nötig)");
    if (!strcmp(st, "formatting")) return feat(f, key, "disabled", "Aufzeichnungsbereich wird formatiert");
    if (!strcmp(st, "error") || !strcmp(st, "no_card")) return feat(f, key, "error", "Aufzeichnungsbereich im Flash nicht verfügbar");
    if (needs_logging && !storage::loggingEnabled()) return feat(f, key, "disabled", "Aufzeichnung in den Einstellungen ausgeschaltet");
    if (needs_logging && !strcmp(st, "full")) return feat(f, key, "error", "Aufzeichnungsbereich voll, Aufzeichnung pausiert");
    return feat(f, key, "available");
  }
  if (!strcmp(st, "no_card")) return feat(f, key, "no_hardware", "Keine SD-Karte erkannt");
  if (!strcmp(st, "no_filesystem")) return feat(f, key, "error", "SD-Karte ohne lesbares Dateisystem (Formatieren nötig)");
  if (!strcmp(st, "ejected")) return feat(f, key, "disabled", "SD-Karte wurde sicher ausgeworfen");
  if (!strcmp(st, "formatting")) return feat(f, key, "disabled", "SD-Karte wird formatiert");
  if (!strcmp(st, "error")) return feat(f, key, "error", "SD-Karte: Schreib- oder Lesefehler");
  if (needs_logging && !storage::loggingEnabled()) return feat(f, key, "disabled", "Aufzeichnung in den Einstellungen ausgeschaltet");
  if (needs_logging && !strcmp(st, "full")) return feat(f, key, "error", "SD-Karte voll, Aufzeichnung pausiert");
  feat(f, key, "available");
}

}  // namespace

void fillCapabilityFeatures(JsonObject f) {
  const auto& a = app::ctx();
  const auto& p = board::kProfile;
  const bool safe = a.safe_mode;
  char buf[200];

  // ---- radio ----
  if (radioUsable()) {
    feat(f, "radio_rx", "available");
    feat(f, "mode_c1", "available");
    feat(f, "mode_t1", "available");
  } else {
    if (a.hw.radio.ident[0])
      snprintf(buf, sizeof(buf), "Funkchip %s antwortet nicht wie erwartet an den Pins des Boardprofils (Kennung \"%s\")",
               p.radio_family, a.hw.radio.ident);
    else
      snprintf(buf, sizeof(buf), "Funkchip %s antwortet nicht an den Pins des Boardprofils (RegVersion 0x%02X)",
               p.radio_family, a.hw.radio.version);
    feat(f, "radio_rx", "no_hardware", buf);
    feat(f, "mode_c1", "no_hardware", buf);
    feat(f, "mode_t1", "no_hardware", buf);
  }
  feat(f, "mode_s1", "not_built", "S1-Empfang ist noch nicht implementiert");
  feat(f, "payload_decoding", "available");
  feat(f, "device_list", scanner::discoveryEnabled() ? "available" : "disabled",
       scanner::discoveryEnabled() ? nullptr : "Geräteliste in den Einstellungen ausgeschaltet");

  // ---- interfaces ----
  feat(f, "usb_serial", "available");
  if (safe) {
    for (const char* k : {"wifi", "http_api", "websocket", "web_ui"}) feat(f, k, "disabled", kSafeMode);
  } else {
    feat(f, "wifi", "available");
    feat(f, "http_api", "available");
    feat(f, "websocket", "available");
    if (LittleFS.totalBytes() > 0) feat(f, "web_ui", "available");
    else feat(f, "web_ui", "not_built", "Web-Dateien nicht auf das Gerät geladen (LittleFS-Abbild fehlt)");
  }

  // ---- display ----
  if (safe) {
    feat(f, "oled", "disabled", kSafeMode);
  } else {
    const char* ds = display::stateString();
    if (!strcmp(ds, "disabled")) feat(f, "oled", "disabled", "Display in den Einstellungen ausgeschaltet");
    else if (!strcmp(ds, "not_found")) feat(f, "oled", "no_hardware", "Kein Display am I²C-Bus gefunden");
    else if (!strcmp(ds, "no_hardware")) feat(f, "oled", "no_hardware", "Kein Display im Boardprofil und keine eigene Hardware eingestellt");
    else feat(f, "oled", "available");
  }

  // ---- status LED ----
  {
    const char* ls = led::stateString();
    if (!strcmp(ls, "disabled")) feat(f, "status_led", "disabled", "LED in den Einstellungen ausgeschaltet");
    else if (!strcmp(ls, "no_hardware")) feat(f, "status_led", "no_hardware", "Keine LED im Boardprofil und kein eigener GPIO eingestellt");
    else feat(f, "status_led", "available");
  }

  // ---- storage ----
  if (safe) {
    feat(f, "sd_logging", "disabled", kSafeMode);
    feat(f, "history", "disabled", kSafeMode);
  } else {
    sdFeature(f, "sd_logging", true);
    sdFeature(f, "history", false);
  }

  // ---- MQTT / Home Assistant ----
  if (safe) {
    feat(f, "mqtt", "disabled", kSafeMode);
    feat(f, "home_assistant_discovery", "disabled", kSafeMode);
  } else {
    feat(f, "mqtt", mqtt::enabled() ? "available" : "disabled", mqtt::enabled() ? nullptr : "MQTT ist ausgeschaltet");
    if (!mqtt::enabled()) feat(f, "home_assistant_discovery", "disabled", "MQTT ist ausgeschaltet");
    else if (!mqtt::discoveryEnabled()) feat(f, "home_assistant_discovery", "disabled", "Discovery in den MQTT-Einstellungen ausgeschaltet");
    else feat(f, "home_assistant_discovery", "available");
  }
  feat(f, "mqtt_tls", "not_built", "MQTT über TLS ist in dieser Firmware nicht enthalten");

  // ---- e-mail ----
  const bool tls_ok = tlsFits();
  if (tls_ok) {
    feat(f, "email_tls", "available");
  } else {
    tlsReason(buf, sizeof(buf));
    feat(f, "email_tls", "insufficient_memory", buf);
  }
  if (safe) {
    feat(f, "email", "disabled", kSafeMode);
  } else if (!mail::enabled()) {
    feat(f, "email", "disabled", "E-Mail ist ausgeschaltet");
  } else if (mail::usesTls() && !tls_ok) {
    tlsReason(buf, sizeof(buf));
    feat(f, "email", "insufficient_memory", buf);
  } else {
    feat(f, "email", "available");
  }

  // ---- misc ----
  feat(f, "ota", "available");  // FHZ: POST /system/ota
  if (p.bat_adc < 0) feat(f, "battery", "no_hardware", "Board hat laut Profil keine Akkumessung");
  else feat(f, "battery", "not_built", "Akkumessung ist noch nicht kalibriert und wird nicht angezeigt");
}

void fillCapabilityResources(JsonObject o) {
  core::fillResourcePlan(o);
  // Actually allocated (fewer than planned only if an allocation failed).
  JsonObject a = o["allocated"].to<JsonObject>();
  a["devices"] = scanner::discoveryCapacity();
  a["devices_bytes"] = scanner::discoveryCapacity() * sizeof(scanner::DeviceEntry);
  a["telegram_ring"] = scanner::storeCapacity();
  a["telegram_ring_bytes"] = scanner::storeCapacity() * sizeof(scanner::TelegramRecord);
}

void fillCapabilityHardware(JsonObject o) {
  const auto& a = app::ctx();
  const auto& p = board::kProfile;
  core::fillInventory(o, a.inv);
  JsonObject r = o["radio"].to<JsonObject>();
  r["expected_family"] = p.radio_family;
  r["detected"] = radioUsable();
  if (!strcmp(p.radio_family, "SX1276")) {
    char v[5];
    snprintf(v, sizeof(v), "0x%02X", a.hw.radio.version);
    r["reg_version"] = v;  // char[] is copied
  } else {
    r["ident"] = a.hw.radio.ident;
  }
  r["frontend"] = board::frontend().type;
  r["frontend_rx_lna"] = board::frontend().lna;
  // Limits reported by the driver (PLAN_HARDWARE phase 4).
  const radio::DriverInfo& di = radio::boardDriver().info();
  JsonObject d = r["driver"].to<JsonObject>();
  d["family"] = di.family;
  // 0 = no driver limit: the FIFO is drained while the frame is on air, the
  // receive buffer (kMaxAirBytes) covers every wM-Bus frame.
  d["max_frame_bytes"] = di.max_frame_bytes ? di.max_frame_bytes : scanner::kMaxAirBytes;
  d["frame_length_limited_by_chip"] = di.max_frame_bytes != 0;
  d["rssi"] = di.rssi;
  d["irq"] = di.irq_pin >= 0 ? "interrupt" : "polling";
  JsonObject ol = o["oled"].to<JsonObject>();
  ol["in_profile"] = p.i2c_sda >= 0;
  ol["detected"] = a.hw.oled_present;
  JsonObject sd = o["sd"].to<JsonObject>();
  sd["slot_in_profile"] = p.sd_cs >= 0;
  sd["state"] = storage::stateString();
  sd["log_medium"] = storage::medium();
  o["battery_adc_in_profile"] = p.bat_adc >= 0;
}

}  // namespace api
