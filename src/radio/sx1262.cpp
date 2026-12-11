#include "sx1262.h"

#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <string.h>

namespace radio {
namespace {

// Opcodes (datasheet chapter 13, RadioLib SX126x_commands.h)
namespace op {
constexpr uint8_t SetStandby = 0x80;
constexpr uint8_t SetRx = 0x82;
constexpr uint8_t SetRegulatorMode = 0x96;
constexpr uint8_t Calibrate = 0x89;
constexpr uint8_t CalibrateImage = 0x98;
constexpr uint8_t SetFallbackMode = 0x93;
constexpr uint8_t WriteRegister = 0x0D;
constexpr uint8_t ReadRegister = 0x1D;
constexpr uint8_t ReadBuffer = 0x1E;
constexpr uint8_t SetDioIrqParams = 0x08;
constexpr uint8_t GetIrqStatus = 0x12;
constexpr uint8_t ClearIrqStatus = 0x02;
constexpr uint8_t SetDio2AsRfSwitch = 0x9D;
constexpr uint8_t SetDio3AsTcxo = 0x97;
constexpr uint8_t SetRfFrequency = 0x86;
constexpr uint8_t SetPacketType = 0x8A;
constexpr uint8_t SetModulationParams = 0x8B;
constexpr uint8_t SetPacketParams = 0x8C;
constexpr uint8_t SetBufferBaseAddress = 0x8F;
constexpr uint8_t GetStatus = 0xC0;
constexpr uint8_t GetPacketStatus = 0x14;
constexpr uint8_t GetDeviceErrors = 0x17;
constexpr uint8_t ClearDeviceErrors = 0x07;
}  // namespace op

// Registers (RadioLib SX126x_registers.h)
namespace reg {
constexpr uint16_t VersionString = 0x0320;
constexpr uint16_t PayloadLength = 0x06BB;  // RX_TX_PLD_LEN, GFSK fixed length
constexpr uint16_t SyncWord0 = 0x06C0;
constexpr uint16_t RxAddrPtr = 0x0803;      // current write position in the RX buffer
constexpr uint16_t RxGain = 0x08AC;
}  // namespace reg

constexpr uint8_t kStandbyRc = 0x00;
constexpr uint8_t kStandbyXosc = 0x01;
constexpr uint8_t kPacketGfsk = 0x00;
constexpr uint8_t kRegulatorDcDc = 0x01;
constexpr uint8_t kCalibrateAll = 0x7F;
constexpr uint8_t kFallbackStdbyXosc = 0x30;
constexpr uint8_t kRxGainBoosted = 0x96;
constexpr uint16_t kIrqRxDone = 0x0002;
constexpr uint16_t kIrqSyncWordValid = 0x0008;
constexpr uint8_t kModeStdbyRc = 2, kModeStdbyXosc = 3, kModeRx = 5;  // status bits 6:4
// Preamble detector length (SetPacketParams, datasheet 13.4.6.3): 0x04 = 8 bit,
// 0x05 = 16 bit. 16 bit since 0.9.8: crossover test with two Heltec V4
// (2026-12-04, 2 x 10.6 min) gave +3/+10 % valid frames and 30-75 % fewer
// false starts than 8 bit (TEST_REPORT 0.9.8). C1 sends 32, T1 38 preamble
// chips. Kustonium/esphome-wmbus-bridge-rawonly also defaults to 16.
// Build flag MS_SX1262_PREAMBLE_DET overrides it for A/B tests.
#ifdef MS_SX1262_PREAMBLE_DET
constexpr uint8_t kPreambleDetector = MS_SX1262_PREAMBLE_DET;
#else
constexpr uint8_t kPreambleDetector = 0x05;
#endif
// GFSK pulse shape (SetModulationParams, datasheet 13.4.5): 0x00 = none,
// 0x09 = Gaussian BT 0.5. Build flag MS_SX1262_PULSE_SHAPE for A/B tests.
#ifdef MS_SX1262_PULSE_SHAPE
constexpr uint8_t kPulseShape = MS_SX1262_PULSE_SHAPE;
#else
constexpr uint8_t kPulseShape = 0x00;
#endif
constexpr uint32_t kTcxoDelay = 320;  // x 15.625 us = 5 ms
constexpr uint32_t kBusyTimeoutUs = 10000;
// SPI access while a frame arrives raises the noise floor and corrupts weak
// frames (SzczepanLeon/esphome-components #464): first access 8 ms after the
// sync word. At 100 kcps that is ~100 bytes, far below the 256-byte buffer.
constexpr uint32_t kQuietRxMs = 8;
// After the quiet window the buffer is read in sparse steps, not every tick:
// a tight SPI loop during reception cost the long-packet path most of its weak
// frames (Kustonium/esphome-wmbus-bridge-rawonly release 1.32, 2026-10-19,
// measured: 15 ms polling recovered the meter count). 12 ms = ~150 bytes at
// 100 kcps, below kMaxUnreadBytes even with one tick of scheduling jitter.
constexpr uint32_t kStreamPollMs = 12;
constexpr int64_t kStallTimeoutUs = 20000;  // no new byte for 20 ms -> abort
constexpr uint32_t kMaxUnreadBytes = 200;   // stay well behind a buffer wrap (256)

struct BwCode {
  uint8_t code;
  uint32_t dsb_hz;
};
// GFSK RX bandwidths in use (double sideband), RadioLib RADIOLIB_SX126X_GFSK_RX_BW_*
constexpr BwCode kBw[] = {{0x1A, 156200}, {0x12, 187200}, {0x0A, 234300}, {0x19, 312000}, {0x11, 373600}};

uint32_t bwDsbHz(uint8_t code) {
  for (const auto& b : kBw)
    if (b.code == code) return b.dsb_hz;
  return 0;
}

inline uint8_t modeOf(uint8_t status) { return (status >> 4) & 0x07; }

}  // namespace

Sx1262::Sx1262(const board::Profile& p)
    // Long packet read: no chip limit on frame length (0); RSSI latched at sync.
    : p_(p), info_{"SX1262", 0, true, p.radio_dio1}, spi_(kRadioSpiHost) {}

void Sx1262::begin() {
  if (begun_) return;
  pinMode(p_.radio_cs, OUTPUT);
  digitalWrite(p_.radio_cs, HIGH);
  if (p_.radio_busy >= 0) pinMode(p_.radio_busy, INPUT);
  if (p_.radio_dio1 >= 0) pinMode(p_.radio_dio1, INPUT);
  spi_.begin(p_.radio_sck, p_.radio_miso, p_.radio_mosi, p_.radio_cs);
  begun_ = true;
}

void Sx1262::hardReset() {
  if (p_.radio_rst < 0) return;
  // Datasheet 8.1: NRESET low for > 100 us; the chip is ready when BUSY drops.
  pinMode(p_.radio_rst, OUTPUT);
  digitalWrite(p_.radio_rst, LOW);
  delayMicroseconds(200);
  pinMode(p_.radio_rst, INPUT);  // release, NRESET has an internal pull-up
  delay(1);
  waitBusy(20000);
}

bool Sx1262::waitBusy(uint32_t timeout_us) {
  if (p_.radio_busy < 0) {
    delayMicroseconds(100);
    return true;
  }
  const uint32_t t0 = micros();
  for (;;) {
    const bool expired = micros() - t0 > timeout_us;
    if (digitalRead(p_.radio_busy) == LOW) return true;
    if (expired) return false;
    delayMicroseconds(2);
  }
}

bool Sx1262::cmd(uint8_t opcode, const uint8_t* args, size_t n) {
  if (!waitBusy(kBusyTimeoutUs)) return false;
  spi_.beginTransaction(settings_);
  digitalWrite(p_.radio_cs, LOW);
  spi_.transfer(opcode);
  for (size_t i = 0; i < n; ++i) spi_.transfer(args[i]);
  digitalWrite(p_.radio_cs, HIGH);
  spi_.endTransaction();
  return true;
}

bool Sx1262::readCmd(uint8_t opcode, const uint8_t* prefix, size_t np, uint8_t* out, size_t n, uint8_t* st) {
  if (!waitBusy(kBusyTimeoutUs)) return false;
  spi_.beginTransaction(settings_);
  digitalWrite(p_.radio_cs, LOW);
  spi_.transfer(opcode);
  for (size_t i = 0; i < np; ++i) spi_.transfer(prefix[i]);
  const uint8_t s = spi_.transfer(0x00);  // NOP, chip returns its status
  for (size_t i = 0; i < n; ++i) out[i] = spi_.transfer(0x00);
  digitalWrite(p_.radio_cs, HIGH);
  spi_.endTransaction();
  if (st) *st = s;
  return true;
}

bool Sx1262::writeRegs(uint16_t addr, const uint8_t* data, size_t n) {
  if (!waitBusy(kBusyTimeoutUs)) return false;
  spi_.beginTransaction(settings_);
  digitalWrite(p_.radio_cs, LOW);
  spi_.transfer(op::WriteRegister);
  spi_.transfer(static_cast<uint8_t>(addr >> 8));
  spi_.transfer(static_cast<uint8_t>(addr));
  for (size_t i = 0; i < n; ++i) spi_.transfer(data[i]);
  digitalWrite(p_.radio_cs, HIGH);
  spi_.endTransaction();
  return true;
}

bool Sx1262::readRegs(uint16_t addr, uint8_t* data, size_t n) {
  const uint8_t a[2] = {static_cast<uint8_t>(addr >> 8), static_cast<uint8_t>(addr)};
  return readCmd(op::ReadRegister, a, 2, data, n);
}

uint8_t Sx1262::readReg(uint16_t addr) {
  uint8_t v = 0;
  readRegs(addr, &v, 1);
  return v;
}

bool Sx1262::readBuffer(uint8_t offset, uint8_t* data, size_t n) {
  return readCmd(op::ReadBuffer, &offset, 1, data, n);
}

uint8_t Sx1262::status() {
  uint8_t s = 0;
  readCmd(op::GetStatus, nullptr, 0, nullptr, 0, &s);
  return s;
}

uint16_t Sx1262::irqStatus() {
  uint8_t b[2] = {0, 0};
  readCmd(op::GetIrqStatus, nullptr, 0, b, 2);
  return static_cast<uint16_t>(b[0] << 8 | b[1]);
}

uint16_t Sx1262::deviceErrors() {
  uint8_t b[2] = {0, 0};
  readCmd(op::GetDeviceErrors, nullptr, 0, b, 2);
  return static_cast<uint16_t>(b[0] << 8 | b[1]);
}

ProbeResult Sx1262::probe() {
  ProbeResult r;
  begin();
  hardReset();
  cmd1(op::SetStandby, kStandbyRc);
  uint8_t v[16] = {0};
  readRegs(reg::VersionString, v, sizeof(v));
  bool all00 = true, allFF = true;
  for (uint8_t b : v) {
    all00 = all00 && b == 0x00;
    allFF = allFF && b == 0xFF;
  }
  r.spi_ok = !all00 && !allFF;
  for (size_t i = 0; i < sizeof(v); ++i) r.ident[i] = (v[i] >= 0x20 && v[i] < 0x7F) ? static_cast<char>(v[i]) : '\0';
  r.ident[16] = '\0';
  // SX1261 and SX1262 both report "SX1261 ..." (RadioLib accepts "SX126").
  r.family_ok = strncmp(r.ident, "SX126", 5) == 0;
  if (r.family_ok) r.family = "SX1261/62";
  if (r.spi_ok) {
    // Non-destructive write/readback on the first sync word register (standby, no RF).
    const uint8_t old = readReg(reg::SyncWord0);
    writeReg(reg::SyncWord0, 0x5A);
    const uint8_t a = readReg(reg::SyncWord0);
    writeReg(reg::SyncWord0, 0xA5);
    const uint8_t b = readReg(reg::SyncWord0);
    writeReg(reg::SyncWord0, old);
    r.write_readback_ok = (a == 0x5A && b == 0xA5);
  }
  return r;
}

bool Sx1262::supports(const ProfileParams& p) const {
  // Image calibration below covers 863-870 MHz only; bandwidth must be validated
  // for the SX126x (profile field) and the sync word fits the 8 sync registers.
  return p.frequency_hz >= 863000000UL && p.frequency_hz <= 870000000UL && p.bitrate_bps >= 600 &&
         p.bitrate_bps <= 300000 && p.sync_len >= 1 && p.sync_len <= 3 && bwDsbHz(p.sx126x_bw) != 0;
}

void Sx1262::bandwidths(const ProfileParams& p, uint32_t& rx_hz, uint32_t& afc_hz) const {
  rx_hz = bwDsbHz(p.sx126x_bw) / 2;  // report single sideband like the SX1276
  afc_hz = 0;                        // no separate AFC filter
}

bool Sx1262::configure(const ProfileParams& prof) {
  begin();
  if (!cmd1(op::SetStandby, kStandbyRc)) return false;
  if (p_.sx126x_tcxo) {
    const uint8_t a[4] = {p_.sx126x_tcxo, static_cast<uint8_t>(kTcxoDelay >> 16),
                          static_cast<uint8_t>(kTcxoDelay >> 8), static_cast<uint8_t>(kTcxoDelay)};
    if (!cmd(op::SetDio3AsTcxo, a, 4)) return false;
  }
  // Calibrate with the TCXO configured (datasheet 13.1.12), takes up to ~3.5 ms.
  {
    const uint8_t z[2] = {0, 0};
    cmd(op::ClearDeviceErrors, z, 2);
  }
  if (!cmd1(op::Calibrate, kCalibrateAll) || !waitBusy(50000)) return false;
  cmd1(op::SetRegulatorMode, kRegulatorDcDc);
  cmd1(op::SetPacketType, kPacketGfsk);

  const uint32_t frf = static_cast<uint32_t>((static_cast<uint64_t>(prof.frequency_hz) << 25) / 32000000ULL);
  const uint8_t f[4] = {static_cast<uint8_t>(frf >> 24), static_cast<uint8_t>(frf >> 16),
                        static_cast<uint8_t>(frf >> 8), static_cast<uint8_t>(frf)};
  cmd(op::SetRfFrequency, f, 4);
  const uint8_t img[2] = {0xD7, 0xDB};  // 863-870 MHz
  if (!cmd(op::CalibrateImage, img, 2) || !waitBusy(50000)) return false;
  const uint8_t base[2] = {0x00, 0x00};
  cmd(op::SetBufferBaseAddress, base, 2);

  // BR = 32 * Fxtal / bitrate, Fdev = fdev * 2^25 / Fxtal (datasheet 13.4.5)
  const uint32_t br = static_cast<uint32_t>((32ULL * 32000000ULL + prof.bitrate_bps / 2) / prof.bitrate_bps);
  const uint32_t fdev = static_cast<uint32_t>((static_cast<uint64_t>(prof.fdev_hz) << 25) / 32000000ULL);
  const uint8_t mod[8] = {static_cast<uint8_t>(br >> 16), static_cast<uint8_t>(br >> 8), static_cast<uint8_t>(br),
                          kPulseShape,
                          prof.sx126x_bw,
                          static_cast<uint8_t>(fdev >> 16), static_cast<uint8_t>(fdev >> 8),
                          static_cast<uint8_t>(fdev)};
  cmd(op::SetModulationParams, mod, 8);
  byte_us_ = 8000000UL / prof.bitrate_bps;

  const uint8_t pkt[9] = {0x00, 0x10,  // preamble length 16 bit (TX only)
                          kPreambleDetector,
                          static_cast<uint8_t>(prof.sync_len * 8),
                          0x00,        // no address filtering
                          0x00,        // fixed length
                          0xFF,        // payload length (kept moving while reading)
                          0x01,        // no CRC
                          0x00};       // no whitening
  cmd(op::SetPacketParams, pkt, 9);
  uint8_t sync[8] = {0};
  memcpy(sync, prof.sync, prof.sync_len);
  writeRegs(reg::SyncWord0, sync, sizeof(sync));
  writeReg(reg::RxGain, kRxGainBoosted);
  if (p_.sx126x_dio2_rf_switch) cmd1(op::SetDio2AsRfSwitch, 0x01);

  // IRQ register: sync word and RX done; only the sync word drives DIO1.
  const uint16_t irq = kIrqSyncWordValid | kIrqRxDone;
  const uint8_t dio[8] = {static_cast<uint8_t>(irq >> 8), static_cast<uint8_t>(irq),
                          0x00, static_cast<uint8_t>(kIrqSyncWordValid), 0, 0, 0, 0};
  cmd(op::SetDioIrqParams, dio, 8);
  cmd1(op::SetFallbackMode, kFallbackStdbyXosc);
  if (!cmd1(op::SetStandby, kStandbyXosc) || !waitBusy(kBusyTimeoutUs)) return false;

  // XOSC_START_ERR (bit 5) is expected once with a TCXO started from STDBY_RC;
  // calibration (bits 0-4) and PLL lock (bit 6) errors are fatal.
  last_errors_ = deviceErrors();
  {
    const uint8_t z[2] = {0, 0};
    cmd(op::ClearDeviceErrors, z, 2);
  }
  if (last_errors_ & 0x5F) return false;
  if (modeOf(status()) != kModeStdbyXosc) return false;

  uint8_t rb[2] = {0, 0};
  readRegs(reg::SyncWord0, rb, 2);
  return rb[0] == prof.sync[0] && (prof.sync_len < 2 || rb[1] == prof.sync[1]) && readReg(reg::RxGain) == kRxGainBoosted;
}

bool Sx1262::startRx() {
  if (!cmd1(op::SetStandby, kStandbyXosc)) {
    arm_fail_ = {1, 0, 0};
    return false;
  }
  const uint8_t clr[2] = {0xFF, 0xFF};
  cmd(op::ClearIrqStatus, clr, 2);
  writeReg(reg::PayloadLength, 0xFF);  // restore after the long packet read
  const uint8_t to[3] = {0, 0, 0};     // single RX without timeout
  const uint32_t t0 = micros();
  if (!cmd(op::SetRx, to, 3) || !waitBusy(kBusyTimeoutUs)) {
    arm_fail_ = {1, status(), 0};  // BUSY stuck
    return false;
  }
  const uint8_t s = status();
  last_arm_us_ = micros() - t0;
  if (modeOf(s) != kModeRx) {
    arm_fail_ = {2, s, modeOf(s)};
    return false;
  }
  return true;
}

void Sx1262::standby() { cmd1(op::SetStandby, kStandbyXosc); }

bool Sx1262::isReceiving() {
  // DIO1 high = a frame is arriving: no SPI traffic then (noise, see above).
  if (p_.radio_dio1 >= 0 && digitalRead(p_.radio_dio1) == HIGH) return true;
  return modeOf(status()) == kModeRx;
}

PollEvent Sx1262::poll() {
  if (p_.radio_dio1 >= 0) {
    // DIO1 carries only SyncWordValid and stays high until cleared in startRx().
    return digitalRead(p_.radio_dio1) == HIGH ? PollEvent::FrameStart : PollEvent::None;
  }
  const uint16_t irq = irqStatus();
  if (irq & kIrqSyncWordValid) return PollEvent::FrameStart;
  return PollEvent::None;
}

ReadResult Sx1262::readFrame(uint8_t* buf, size_t cap, LengthFn len_fn, void* ctx, uint16_t& len,
                             int16_t& rssi_dbm_x2) {
  len = 0;
  rssi_dbm_x2 = 0;
  vTaskDelay(pdMS_TO_TICKS(kQuietRxMs));

  uint8_t ps[3] = {0, 0, 0};  // RxStatus, RssiSync, RssiAvg
  readCmd(op::GetPacketStatus, nullptr, 0, ps, 3);
  rssi_dbm_x2 = -static_cast<int16_t>(ps[1]);  // RssiSync = -value/2 dBm

  size_t got = 0;
  size_t total = 0;
  int64_t last_read = esp_timer_get_time() - static_cast<int64_t>(kQuietRxMs) * 1000;
  int64_t last_progress = esp_timer_get_time();
  const int64_t max_gap_us = static_cast<int64_t>(kMaxUnreadBytes) * byte_us_;
  for (;;) {
    const uint8_t wp = readReg(reg::RxAddrPtr);
    // Keep the end of the fixed length packet 255 bytes ahead (AN1200.53).
    writeReg(reg::PayloadLength, static_cast<uint8_t>(wp - 1));
    const int64_t now = esp_timer_get_time();
    size_t avail = static_cast<uint8_t>(wp - static_cast<uint8_t>(got));
    if (avail == 0) {
      if (now - last_progress > kStallTimeoutUs) {
        // The packet engine ended (payload length reached) or the receiver stopped.
        return (irqStatus() & kIrqRxDone) ? ReadResult::Overrun : ReadResult::Timeout;
      }
      vTaskDelay(1);
      continue;
    }
    if (now - last_read > max_gap_us) return ReadResult::Overrun;  // unread data may have wrapped

    const size_t limit = total ? total : cap;
    if (avail > limit - got) avail = limit - got;
    const uint8_t rp = static_cast<uint8_t>(got);
    const size_t first = avail < static_cast<size_t>(256 - rp) ? avail : static_cast<size_t>(256 - rp);
    readBuffer(rp, buf + got, first);
    if (avail > first) readBuffer(0, buf + got + first, avail - first);
    got += avail;
    last_read = last_progress = esp_timer_get_time();

    if (total == 0 && got >= kLengthBytes) {
      total = len_fn(buf, got, ctx);
      if (total == 0 || total > cap) {
        len = static_cast<uint16_t>(got);  // FHZ: bytes read, for rawcap diagnostics
        return ReadResult::HeaderInvalid;
      }
      if (got > total) got = total;  // bytes after the frame end are noise
    }
    if (total && got >= total) break;
    if (total == 0 && got >= cap) {
      len = static_cast<uint16_t>(got);  // FHZ
      return ReadResult::HeaderInvalid;
    }
    // Sleep until the rest of the frame has arrived, at most kStreamPollMs.
    uint32_t wait_ms = 1;  // length still unknown: only a few bytes are missing
    if (total) {
      const uint32_t rest_ms = static_cast<uint32_t>((total - got) * byte_us_ / 1000) + 1;
      wait_ms = rest_ms < kStreamPollMs ? rest_ms : kStreamPollMs;
    }
    vTaskDelay(pdMS_TO_TICKS(wait_ms));
  }
  len = static_cast<uint16_t>(total);
  return ReadResult::Complete;
}

void Sx1262::snapshot(RegSnapshot& out) {
  uint8_t* d = out.data;
  memset(d, 0, sizeof(out.data));
  d[0] = status();
  const uint16_t irq = irqStatus();
  d[1] = static_cast<uint8_t>(irq >> 8);
  d[2] = static_cast<uint8_t>(irq);
  const uint16_t err = deviceErrors();
  d[3] = static_cast<uint8_t>(err >> 8);
  d[4] = static_cast<uint8_t>(err);
  readCmd(op::GetPacketStatus, nullptr, 0, d + 5, 3);
  d[8] = readReg(reg::RxAddrPtr);
  d[9] = readReg(reg::PayloadLength);
  d[10] = readReg(reg::RxGain);
  readRegs(reg::SyncWord0, d + 11, 8);
  readRegs(reg::VersionString, d + 19, 16);
  // Registers RadioLib's fixGFSK() touches (RadioLib SX126x_registers.h: GFSK_FIX_1 0x06D1,
  // RSSI_AVG_WINDOW 0x089B, GFSK_FIX_3 0x08B8, GFSK_FIX_4 0x06AC). RadioLib changes them only
  // for 0.6/1.2 kbps and otherwise writes the reset values; read back to confirm the defaults.
  d[35] = readReg(0x06D1);
  d[36] = readReg(0x089B);
  d[37] = readReg(0x08B8);
  d[38] = readReg(0x06AC);
  out.len = 39;
  out.mode = modeOf(d[0]);
  out.alive = memcmp(d + 19, "SX126", 5) == 0;
}

}  // namespace radio
