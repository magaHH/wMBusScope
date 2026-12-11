// wMBusScope – passive Wireless M-Bus diagnostics receiver.
//
// Boot sequence (this revision): serial protocol up -> hardware self test
// (radio SPI/RegVersion, OLED I2C presence) -> serial command task.
// Radio reception, network, web UI etc. follow in later steps; see
// docs/DECISIONS.md and docs/TEST_REPORT.md for the current status.

#include <Arduino.h>
#include <LittleFS.h>
#include <Wire.h>

#include "core/heap_watch.h"
#include "api/commands.h"
#include "api/http_api.h"
#include "api/serial_api.h"
#include "core/auth.h"
#include "core/resource_plan.h"
#include "display/oled.h"
#include "board/status_led.h"
#include "mqtt/mqtt_service.h"
#include "fbh/fbh.h"  // FHZ
#include "ir/ir_meter.h"  // FHZ
#include "mail/mail_service.h"
#include "storage/sd_log.h"
#include "network/net_manager.h"
#include "app_context.h"
#include "board_profile.h"
#include "board/frontend.h"
#include "radio/driver.h"
#include "scanner/discovery.h"
#include "scanner/meters.h"
#include <Preferences.h>
#include "scanner/processor.h"
#include "scanner/radio_settings.h"
#include "scanner/radio_task.h"
#include "scanner/telegram_store.h"

namespace app {

static Context g_ctx;
Context& ctx() { return g_ctx; }

const char* toString(State s) {
  switch (s) {
    case State::Boot: return "BOOT";
    case State::SelfTest: return "SELF_TEST";
    case State::Idle: return "IDLE";
    case State::Scanning: return "SCANNING";
    case State::Reconfiguring: return "RECONFIGURING";
    case State::Degraded: return "DEGRADED";
    case State::Maintenance: return "MAINTENANCE";
    case State::Error: return "ERROR";
  }
  return "UNKNOWN";
}

}  // namespace app

static radio::Driver& g_radio = radio::boardDriver();

// Crash-loop guard: survives software resets, not power loss.
RTC_NOINIT_ATTR static uint32_t g_crash_magic;
RTC_NOINIT_ATTR static uint32_t g_crash_count;
static constexpr uint32_t kCrashMagic = 0x4D53434Eu;
static constexpr uint32_t kSafeModeAfter = 3;
static constexpr uint32_t kStableAfterMs = 60000;

static bool crashLoopCheck() {
  const esp_reset_reason_t r = esp_reset_reason();
  const bool crash = r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT || r == ESP_RST_WDT;
  if (g_crash_magic != kCrashMagic || !crash) {
    g_crash_magic = kCrashMagic;
    g_crash_count = 0;
  }
  if (crash) g_crash_count++;
  return g_crash_count >= kSafeModeAfter;
}

void setup() {
  api::serialBegin();
  { api::Guard init_guard; }  // create the API mutex before any task uses it
  core::initBootId();
  heapwatch::begin();  // heap dip recorder for /diagnostics (0.9.17)
  auto& c = app::ctx();
  const bool safe_mode = crashLoopCheck();
  c.state = app::State::SelfTest;

  core::captureInventory(c.inv);
  core::planResources(c.inv);  // before any module sizes its buffers
  board::powerOnPeripherals();  // Vext: OLED supply
  board::initFrontend();        // RF front end in its receive path before the radio starts
  c.hw.radio = g_radio.probe();
  c.hw.radio_probed = true;
  display::probe(c.hw);  // settings from NVS (board or custom OLED)

  const bool radio_ok = c.hw.radio.family_ok && c.hw.radio.write_readback_ok;
  c.state = radio_ok ? app::State::Idle : app::State::Error;

  api::serialLog("info", "wMBusScope %s boot_id=%s profile=%s reset=%s", MS_FW_VERSION, core::bootId(),
                 board::kProfile.id, core::resetReasonString());
  api::serialLog(radio_ok ? "info" : "error", "radio %s RegVersion=0x%02X ident=\"%s\" spi_ok=%d readback_ok=%d frontend=%s",
                 board::kProfile.radio_family, c.hw.radio.version, c.hw.radio.ident, c.hw.radio.spi_ok,
                 c.hw.radio.write_readback_ok, board::frontend().type);
  api::serialLog("info", "oled %s", c.hw.oled_present ? "found" : "not found");

  fbh::begin();  // FHZ: floor heating sensors (own task, core 0); no-op without FBH_ENABLED
  irm::begin();  // FHZ: optical heat meter readout (idle until requested)
  scanner::metersBegin();
  scanner::discoveryBegin();
  {
    Preferences p;
    bool disc_on = true;  // default: list devices in range (user decision D10)
    if (p.begin("ms_disc", true)) {
      disc_on = p.getBool("on", true);
      p.end();
    }
    scanner::discoverySetEnabled(disc_on);
  }
  scanner::storeBegin();
  api::commandsBegin();  // API page buffers (memory plan)
  QueueHandle_t rxq = scanner::createRxQueue();
  bool tasks_ok = scanner::startProcessorTask(rxq);
  if (radio_ok) tasks_ok = tasks_ok && scanner::startRadioTask(&g_radio, rxq);
  api::startSerialTask();

  if (!tasks_ok) {
    c.state = app::State::Error;
    api::serialLog("error", "task start failed");
    return;
  }
  if (radio_ok) {
    const scanner::RadioSettings rs = scanner::loadRadioSettings();
    const bool prof_ok = scanner::requestProfile(rs.profile, 1000);
    if (rs.autostart && prof_ok && scanner::requestStart(1000) &&
        scanner::radioStatus().state == scanner::RadioState::Scanning) {
      c.state = app::State::Scanning;
      api::serialLog("info", "scanning profile=%s freq=%lu", rs.profile->id,
                     static_cast<unsigned long>(rs.profile->frequency_hz));
    } else {
      c.state = prof_ok ? app::State::Idle : app::State::Error;
      api::serialLog(prof_ok ? "info" : "error", "radio idle (autostart=%d profile_ok=%d)", rs.autostart, prof_ok);
    }
  }

  led::begin(safe_mode);  // status LED, also shows the safe mode

  if (safe_mode) {
    // Repeated crashes: keep reception and USB recovery, skip network/UI.
    c.state = app::State::Degraded;
    c.safe_mode = true;
    api::serialLog("error", "SAFE MODE after %lu consecutive crash resets: network, web and OLED disabled",
                   static_cast<unsigned long>(g_crash_count));
    return;
  }
  // ---- secondary services: never block reception ----------------------
  core::authBegin();  // before WiFi: secrets need the bootloader RNG source
  // Mount without formatting: a missing/corrupt web image disables only the UI.
  const bool fs_ok = LittleFS.begin(false);
  api::serialLog(fs_ok ? "info" : "warn", "littlefs %s", fs_ok ? "mounted" : "not mounted (web UI unavailable)");
  net::begin(api::httpBegin);  // HTTP server starts once the TCP/IP stack is up
  mqtt::begin();               // waits for the WLAN station itself
  display::begin();  // also without display: settings can be changed live
  storage::begin();  // SD card (own SPI bus), logging of own telegrams
  mail::begin();     // e-mail reports and alerts
}

void loop() {
  // Arduino loop task is not used for application work, except clearing the
  // crash-loop counter once the system has been stable for a while.
  if (g_crash_count && !app::ctx().safe_mode && millis() > kStableAfterMs) g_crash_count = 0;
  if (!app::ctx().inv.heap_captured && millis() > core::kInventoryHeapAfterMs) core::captureInventoryHeap(app::ctx().inv);
  // Low-priority services share this otherwise idle task (priority 1, 8 KB
  // stack): SD logging and e-mail. The radio (20) and processor (10) tasks
  // preempt them at any time; they never call back into the radio path.
  led::loopOnce();
  storage::loopOnce();
  mail::loopOnce();
  vTaskDelay(pdMS_TO_TICKS(200));
}
