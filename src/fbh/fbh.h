#pragma once
// FBH: floor heating monitor (fork extension for the FHZ-Monitor board).
//
//  * Two 1-Wire buses with DS18B20 sensors (supply "VL" and return "RL"
//    manifold), up to 16 sensors in total.
//  * Up to 8 valve inputs (optocouplers on the 24 V actuator outputs of the
//    heating controller), active high with external pull-downs.
//  * Supply/return spread per heating circuit (VL - RL).
//
// Runs in its own low-priority task on core 0. The radio (core 1, prio 20)
// and processor tasks never call into this module. 1-Wire bit timing uses
// short critical sections (~70 us) on core 0 only, so the radio path on core 1
// is not affected.
//
// Only active in firmware built with -DFBH_ENABLED (env heltec_v4_fbh);
// otherwise every function is a no-op and enabled() returns false.

#include <ArduinoJson.h>
#include <stddef.h>
#include <stdint.h>

namespace fbh {

constexpr size_t kMaxSensors = 16;
constexpr size_t kMaxCircuits = 8;
constexpr size_t kMaxValves = 8;
constexpr size_t kNameLen = 32;

struct Result {
  const char* code = nullptr;  // nullptr = ok
  const char* message = nullptr;
};

// Read-only copy of everything MQTT needs (filled under a short lock).
struct Snapshot {
  uint32_t gen = 0;      // changes with every new reading, valve change or config change
  uint32_t cfg_gen = 0;  // changes only with a configuration change
  struct Sensor {
    char key[20];  // "t_<rom16>"
    char name[kNameLen];
    bool valid;
    float temp_c;
  } sensors[kMaxSensors];
  size_t n_sensors = 0;
  struct Circuit {
    char key[8];  // "s1".."s8"
    char name[kNameLen];
    bool valid;
    float spread_k;
  } circuits[kMaxCircuits];
  size_t n_circuits = 0;
  struct Valve {
    char key[8];  // "v1".."v8"
    char name[kNameLen];
    bool used;
    bool on;
  } valves[kMaxValves];
  size_t n_valves = 0;
};

// Load configuration from NVS and start the task.
void begin();
// Compiled in and switched on.
bool enabled();
// Live values, bus state and configuration for the API.
void fillStatus(JsonObject o);
// Validate and store a configuration change (see fillStatus "config").
Result applyConfig(JsonObjectConst in);
// Search both buses again (asynchronous, result in fillStatus).
Result requestScan();
// Copy the current values for MQTT.
void snapshot(Snapshot& s);
// Cheap change counter for pollers.
uint32_t generation();

}  // namespace fbh
