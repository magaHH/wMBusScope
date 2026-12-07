#pragma once
// FHZ fork: RAM-only capture of raw on-air frames for reception diagnostics
// (T1 on the SX1262). Off until armed via the "rawcap" command; cleared at
// reboot. Holds raw bytes of any meter in range, so it is never persisted.
#include <ArduinoJson.h>
#include <stdint.h>
#include <stddef.h>

namespace scanner {
namespace rawcap {

enum class Result : uint8_t { HeaderInvalid = 1, Complete = 2, Overrun = 3, Timeout = 4 };

// Called by the radio task for every read attempt (cheap when disarmed).
void offer(Result r, int16_t rssi_dbm_x2, uint32_t uptime_ms, const uint8_t* air, size_t len);
// args: {arm: bool, min_rssi_dbm: int (-120..0), t1_only: bool, clear: bool}
void configure(JsonObjectConst args);
void fill(JsonObject out, bool with_frames);

}  // namespace rawcap
}  // namespace scanner
