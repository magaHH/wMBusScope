#include "radio_task.h"

#include <Arduino.h>
#include <esp_timer.h>
#include "rawcap.h"  // FHZ

namespace scanner {

const char* toString(RxMode m) {
  switch (m) {
    case RxMode::C1: return "C1";
    case RxMode::T1: return "T1";
    case RxMode::S1: return "S1";
    default: return "unknown";
  }
}

const char* toString(RadioState s) {
  switch (s) {
    case RadioState::Stopped: return "stopped";
    case RadioState::Scanning: return "scanning";
    case RadioState::Reconfiguring: return "reconfiguring";
    case RadioState::Error: return "error";
  }
  return "unknown";
}

static Counters g_counters;
Counters& counters() { return g_counters; }

namespace {

enum class CmdType : uint8_t { Start, Stop, Profile, Dump };
struct Cmd {
  CmdType type;
  const radio::ProfileParams* profile;
};

radio::Driver* g_radio = nullptr;
QueueHandle_t g_out = nullptr;
QueueHandle_t g_cmd = nullptr;
TaskHandle_t g_task = nullptr;
portMUX_TYPE g_status_mux = portMUX_INITIALIZER_UNLOCKED;
RadioStatus g_status = {RadioState::Stopped, &radio::defaultProfile(), 0, 0, 0, 0, 0, nullptr, nullptr};
volatile uint32_t g_cmd_applied = 0;
uint32_t g_cmd_sent = 0;
portMUX_TYPE g_cmd_mux = portMUX_INITIALIZER_UNLOCKED;

volatile int64_t g_isr_us = 0;
RxFrame g_frame;  // scratch buffer, radio task only (not on the stack)
RegDump g_dump;

inline uint32_t uptimeMs() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

void IRAM_ATTR dio1Isr() {
  g_isr_us = esp_timer_get_time();
  g_counters.irq.fetch_add(1, std::memory_order_relaxed);
  BaseType_t hpw = pdFALSE;
  if (g_task) vTaskNotifyGiveFromISR(g_task, &hpw);
  if (hpw) portYIELD_FROM_ISR();
}

void setStatus(RadioState st, const char* err = nullptr) {
  portENTER_CRITICAL(&g_status_mux);
  const uint32_t now = uptimeMs();
  if (g_status.state == RadioState::Scanning && st != RadioState::Scanning && g_status.scan_started_ms) {
    g_status.scan_total_ms += now - g_status.scan_started_ms;
    g_status.scan_started_ms = 0;
  }
  if (st == RadioState::Scanning && g_status.state != RadioState::Scanning) g_status.scan_started_ms = now;
  g_status.state = st;
  if (err) g_status.last_error = err;
  portEXIT_CRITICAL(&g_status_mux);
}

void recordGap(const char* reason, uint32_t dur_ms) {
  portENTER_CRITICAL(&g_status_mux);
  g_status.gaps++;
  g_status.gap_total_ms += dur_ms;
  g_status.last_gap_reason = reason;
  g_status.last_gap_reason_ms = uptimeMs();
  portEXIT_CRITICAL(&g_status_mux);
}

bool applyProfile(const radio::ProfileParams* p) {
  if (p == nullptr || !p->implemented) return false;
  if (!g_radio->supports(*p) || !g_radio->configure(*p)) return false;
  portENTER_CRITICAL(&g_status_mux);
  g_status.profile = p;
  portEXIT_CRITICAL(&g_status_mux);
  return true;
}

radio::ArmFailure g_last_arm_fail;  // state after the retry also failed

bool armRx() {
  if (!g_radio->startRx()) {
    // One immediate retry before declaring a radio error.
    g_counters.arm_retries.fetch_add(1, std::memory_order_relaxed);
    if (g_radio->startRx()) {
      atomicMax(g_counters.arm_fsrx_max_us, g_radio->lastArmUs());
      return true;
    }
    g_last_arm_fail = g_radio->lastArmFailure();
    g_counters.radio_errors.fetch_add(1, std::memory_order_relaxed);
    return false;
  }
  atomicMax(g_counters.arm_fsrx_max_us, g_radio->lastArmUs());
  return true;
}

// C mode frame-type byte after 0x54: 0xCD = frame A, 0x3D = frame B. The two
// differ in 4 bits, so one bit error can be corrected unambiguously. The byte
// is outside every CRC block; the block CRCs still decide whether the frame is
// valid. Measured 2026-12-04 (TEST_REPORT, candidate 3): about half of the SX1262
// false starts were C frames with exactly this one bit error.
// Build flag MS_STRICT_C_PREFIX restores the exact match for A/B tests.
#ifdef MS_STRICT_C_PREFIX
constexpr int kCPrefixMaxBitErrors = 0;
#else
constexpr int kCPrefixMaxBitErrors = 1;
#endif

// Determine total on-air length from the first 3 bytes after the sync word.
// Returns 0 if the start does not form a valid C1/T1 frame.
size_t frameLength(const uint8_t* b, RxMode& mode, wmbus::FrameFormat& fmt, bool& fixed) {
  fixed = false;
  if (b[0] == 0x54) {  // C mode: 0x54 is no valid 3-of-6 start
    mode = RxMode::C1;
    const int err_a = __builtin_popcount(b[1] ^ 0xCD);
    const int err_b = __builtin_popcount(b[1] ^ 0x3D);
    if (err_a <= kCPrefixMaxBitErrors) {
      fixed = err_a != 0;
      fmt = wmbus::FrameFormat::A;
      const size_t n = wmbus::rawLengthFrameA(b[2]);
      return n ? n + 2 : 0;
    }
    if (err_b <= kCPrefixMaxBitErrors) {
      fixed = err_b != 0;
      fmt = wmbus::FrameFormat::B;
      const size_t n = wmbus::rawLengthFrameB(b[2]);
      return n ? n + 2 : 0;
    }
    return 0;
  }
  uint8_t dec[2];
  if (!wmbus::decode3of6(b, 3, dec, 2)) return 0;
  mode = RxMode::T1;
  fmt = wmbus::FrameFormat::A;  // T1 Frame B not observed in reference drivers
  const size_t n = wmbus::rawLengthFrameA(dec[0]);
  if (n == 0) return 0;
  const size_t enc = wmbus::encoded3of6Len(n);
  return enc <= kMaxAirBytes ? enc : 0;
}

size_t rssiBin(int16_t dbm_x2) {
  const int dbm = dbm_x2 / 2;
  if (dbm < -110) return 0;
  const int i = (dbm + 120) / 10;
  return i >= static_cast<int>(Counters::kRssiBins) ? Counters::kRssiBins - 1 : static_cast<size_t>(i);
}

// Sort a rejected frame start into causes (docs/ISSUE_HELTEC_EMPFANG.md,
// candidate 3). Mirrors frameLength(); only counters change.
void classifyHeaderInvalid(const uint8_t* b) {
  if (b[0] == 0x54) {
    if (__builtin_popcount(b[1] ^ 0xCD) <= kCPrefixMaxBitErrors ||
        __builtin_popcount(b[1] ^ 0x3D) <= kCPrefixMaxBitErrors) {
      g_counters.hi_c_length.fetch_add(1, std::memory_order_relaxed);
    } else if (__builtin_popcount(b[1] ^ 0xCD) <= 1 || __builtin_popcount(b[1] ^ 0x3D) <= 1) {
      g_counters.hi_c_prefix_near.fetch_add(1, std::memory_order_relaxed);
    } else {
      g_counters.hi_c_prefix_far.fetch_add(1, std::memory_order_relaxed);
    }
    return;
  }
  const size_t bad = wmbus::invalid3of6Symbols(b, radio::kLengthBytes, 4);
  if (bad == 0) g_counters.hi_t_length.fetch_add(1, std::memory_order_relaxed);
  else if (bad == 1) g_counters.hi_t_sym1.fetch_add(1, std::memory_order_relaxed);
  else g_counters.hi_t_sym2plus.fetch_add(1, std::memory_order_relaxed);
}

// radio::LengthFn adapter: mode and frame format go into the RxFrame.
size_t frameLengthCb(const uint8_t* b, size_t n, void* ctx) {
  if (n < radio::kLengthBytes) return 0;
  RxFrame* f = static_cast<RxFrame*>(ctx);
  return frameLength(b, f->mode, f->format, f->prefix_fixed);
}

// Read one frame after PollEvent::FrameStart.
void readFrame() {
  const int64_t t_service = esp_timer_get_time();
  const int64_t isr = g_isr_us;
  if (isr > 0 && t_service >= isr && t_service - isr < 100000) {
    atomicMax(g_counters.latency_max_us, static_cast<uint32_t>(t_service - isr));
  }
  g_counters.rx_attempts.fetch_add(1, std::memory_order_relaxed);
  RxFrame& f = g_frame;
  f.sync_us = isr;
  f.uptime_ms = uptimeMs();
  f.prefix_fixed = false;

  uint16_t len = 0;
  const radio::ReadResult r = g_radio->readFrame(f.air, sizeof(f.air), frameLengthCb, &f, len, f.rssi_dbm_x2);
  switch (r) {
    case radio::ReadResult::Complete: break;
    case radio::ReadResult::HeaderInvalid:
      g_counters.header_invalid.fetch_add(1, std::memory_order_relaxed);
      g_counters.rssi_header_invalid[rssiBin(f.rssi_dbm_x2)].fetch_add(1, std::memory_order_relaxed);
      classifyHeaderInvalid(f.air);
      rawcap::offer(rawcap::Result::HeaderInvalid, f.rssi_dbm_x2, f.uptime_ms, f.air, len > radio::kLengthBytes ? len : radio::kLengthBytes);  // FHZ
      armRx();
      return;
    case radio::ReadResult::Overrun:
      g_counters.fifo_overruns.fetch_add(1, std::memory_order_relaxed);
      armRx();
      return;
    case radio::ReadResult::Timeout:
      g_counters.rx_timeouts.fetch_add(1, std::memory_order_relaxed);
      armRx();
      return;
  }
  const int64_t t_done = esp_timer_get_time();
  atomicMax(g_counters.frame_read_max_us, static_cast<uint32_t>(t_done - t_service));
  armRx();
  atomicMax(g_counters.rx_gap_max_us, static_cast<uint32_t>(esp_timer_get_time() - t_done));
  g_counters.frames_complete.fetch_add(1, std::memory_order_relaxed);
  g_counters.rssi_complete[rssiBin(f.rssi_dbm_x2)].fetch_add(1, std::memory_order_relaxed);

  f.len = len;
  rawcap::offer(rawcap::Result::Complete, f.rssi_dbm_x2, f.uptime_ms, f.air, len);  // FHZ
  if (f.prefix_fixed) g_counters.c_prefix_fixed.fetch_add(1, std::memory_order_relaxed);
  if (xQueueSend(g_out, &f, 0) != pdTRUE) {
    g_counters.queue_drops.fetch_add(1, std::memory_order_relaxed);
  } else {
    atomicMax(g_counters.queue_max_depth, uxQueueMessagesWaiting(g_out));
  }
}

void handleCommand(const Cmd& c) {
  const uint32_t t0 = uptimeMs();
  switch (c.type) {
    case CmdType::Start:
      if (g_status.state != RadioState::Scanning) {
        if (applyProfile(g_status.profile) && armRx()) setStatus(RadioState::Scanning);
        else setStatus(RadioState::Error, "start_failed");
      }
      break;
    case CmdType::Stop:
      if (g_status.state != RadioState::Stopped) {
        g_radio->standby();
        setStatus(RadioState::Stopped);
      }
      break;
    case CmdType::Dump:
      g_dump.uptime_ms = uptimeMs();
      g_radio->snapshot(g_dump.snap);
      g_dump.valid = true;
      break;
    case CmdType::Profile: {
      const bool was_scanning = g_status.state == RadioState::Scanning;
      setStatus(RadioState::Reconfiguring);
      const bool ok = applyProfile(c.profile);
      if (!ok) {
        g_counters.radio_errors.fetch_add(1, std::memory_order_relaxed);
        // fall back to the last good profile
        applyProfile(g_status.profile);
      }
      if (was_scanning) {
        if (armRx()) setStatus(RadioState::Scanning);
        else setStatus(RadioState::Error, "rearm_failed");
        recordGap("profile_change", uptimeMs() - t0);
      } else {
        setStatus(RadioState::Stopped, ok ? nullptr : "profile_apply_failed");
      }
      break;
    }
  }
  g_cmd_applied = g_cmd_applied + 1;
}

void radioTask(void*) {
  uint32_t last_health_ms = uptimeMs();
  for (;;) {
    Cmd c;
    while (xQueueReceive(g_cmd, &c, 0) == pdTRUE) handleCommand(c);

    if (g_status.state != RadioState::Scanning) {
      ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(50));
      continue;
    }

    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(5));
    switch (g_radio->poll()) {
      case radio::PollEvent::FrameStart:
        readFrame();
        continue;
      case radio::PollEvent::Overrun:
        g_counters.fifo_overruns.fetch_add(1, std::memory_order_relaxed);
        armRx();
        continue;
      case radio::PollEvent::PreambleRestart:
        g_counters.preamble_restarts.fetch_add(1, std::memory_order_relaxed);
        break;
      case radio::PollEvent::None: break;
    }

    const uint32_t now = uptimeMs();
    if (now - last_health_ms >= 1000) {
      last_health_ms = now;
      if (!g_radio->isReceiving()) {  // unexpected mode -> re-init
        g_counters.reinits.fetch_add(1, std::memory_order_relaxed);
        const uint32_t t0 = uptimeMs();
        if (!(applyProfile(g_status.profile) && armRx())) setStatus(RadioState::Error, "reinit_failed");
        recordGap("reinit", uptimeMs() - t0);
      }
    }
  }
}

bool enqueue(const Cmd& c, uint32_t wait_ms) {
  if (g_cmd == nullptr) return false;
  uint32_t target;
  portENTER_CRITICAL(&g_cmd_mux);
  target = ++g_cmd_sent;
  portEXIT_CRITICAL(&g_cmd_mux);
  if (xQueueSend(g_cmd, &c, 0) != pdTRUE) return false;
  if (g_task) xTaskNotifyGive(g_task);
  const uint32_t t0 = millis();
  while (wait_ms && static_cast<int32_t>(g_cmd_applied - target) < 0) {
    if (millis() - t0 > wait_ms) return false;
    vTaskDelay(pdMS_TO_TICKS(5));
  }
  return true;
}

}  // namespace

bool startRadioTask(radio::Driver* r, QueueHandle_t out_queue) {
  g_radio = r;
  g_out = out_queue;
  g_cmd = xQueueCreate(4, sizeof(Cmd));
  if (!g_cmd) return false;
  // Priority above the WiFi/LwIP tasks would starve core-0 system tasks, so
  // the radio task is pinned to core 1 (Arduino loop/app core, WiFi runs on
  // core 0) with high priority. It never busy-waits for long.
  if (xTaskCreatePinnedToCore(radioTask, "radio", 4096, nullptr, 20, &g_task, 1) != pdPASS) return false;
  const int8_t irq = r->info().irq_pin;
  if (irq >= 0) {
    pinMode(irq, INPUT);
    attachInterrupt(digitalPinToInterrupt(irq), dio1Isr, RISING);
  }
  return true;
}

bool requestStart(uint32_t w) { return enqueue({CmdType::Start, nullptr}, w); }
bool requestStop(uint32_t w) { return enqueue({CmdType::Stop, nullptr}, w); }
bool requestProfile(const radio::ProfileParams* p, uint32_t w) {
  if (p == nullptr || !p->implemented || (g_radio && !g_radio->supports(*p))) return false;
  return enqueue({CmdType::Profile, p}, w);
}

radio::ArmFailure lastArmFailure() { return g_last_arm_fail; }

bool requestRegDump(RegDump& out, uint32_t w) {
  g_dump.valid = false;
  if (!enqueue({CmdType::Dump, nullptr}, w) || !g_dump.valid) return false;
  out = g_dump;
  return true;
}

RadioStatus radioStatus() {
  portENTER_CRITICAL(&g_status_mux);
  RadioStatus s = g_status;
  portEXIT_CRITICAL(&g_status_mux);
  return s;
}

uint32_t radioTaskStackFree() { return g_task ? uxTaskGetStackHighWaterMark(g_task) : 0; }

}  // namespace scanner
