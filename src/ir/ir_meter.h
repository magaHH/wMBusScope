#pragma once
// FHZ fork: optical readout (IEC 62056-21) of a Landis+Gyr Ultraheat T550/UH50
// heat meter through a TTL IR read/write head (e.g. Hichi IR TTL).
// Every readout costs the meter some battery, so reads happen only on demand
// or once a day at a configured hour.
#include <ArduinoJson.h>
#include <stdint.h>

namespace irm {

void begin();
bool available();                 // compiled in (pins defined)
bool requestRead();               // false if a read is already running
// with_raw: include the raw telegram text
void fill(JsonObject out, bool with_raw);
// {enabled: bool, daily_hour: -1..23, wake_baud: int, data_baud: int}
bool configure(JsonObjectConst args, const char** err);
uint32_t generation();            // increments after each successful read

}  // namespace irm
