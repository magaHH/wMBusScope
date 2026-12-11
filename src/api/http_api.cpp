#include <memory>
#include "core/heap_watch.h"
#include "http_api.h"

#include <ArduinoJson.h>
#include <ESPAsyncWebServer.h>
#include <LittleFS.h>
#include <Update.h>
#include <esp_heap_caps.h>
#include <esp_random.h>
#include <esp_timer.h>

#include "commands.h"
#include "serial_api.h"
#include "core/auth.h"
#include "core/system_info.h"
#include "mail/mail_service.h"
#include "mqtt/mqtt_service.h"
#include "network/net_manager.h"
#include "scanner/radio_task.h"
#include "scanner/telegram_store.h"
#include "storage/sd_log.h"
#include "core/resource_plan.h"

namespace api {

namespace {

AsyncWebServer g_server(80);
AsyncWebSocket g_ws("/ws/live");

constexpr size_t kMaxBody = 2048;
// Byte-addressable heap (MALLOC_CAP_8BIT). ESP.getFreeHeap()/getMaxAllocHeap()
// include the ~40 KB IRAM region that cannot hold byte buffers (found
// 2026-12-02), so they overstated the usable memory.
// Coarse pre-check only: sendJson() checks the real response size and the
// JSON document reports overflow. The 8-bit heap fragments (largest block
// ~8 KB with 26 KB free after some minutes of web use, 0.9.0): an 8 KB
// threshold then refused every request.
// Thresholds from the memory plan (no PSRAM: 4 KB block / 12 KB free).
// Internal RAM only: with PSRAM, MALLOC_CAP_8BIT would include it.
inline uint32_t heap8Free() { return core::internalFree(); }
inline uint32_t heap8Block() { return core::internalLargestBlock(); }
// JSON response bodies waiting to be sent (0.9.2). Several browser views
// loading at once held up to ~6 bodies plus their connections and pushed the
// byte heap to 5.6 KB; beyond this cap a request gets 503 and the web UI
// retries it shortly after. Only the async_tcp task changes the counter.
volatile uint8_t g_json_in_flight = 0;  // limit: resources().json_in_flight
uint32_t g_request_id = 0;

// ---- rate limiting: global token bucket (simple, bounded) ----------------
constexpr float kRatePerSec = 20.0f;
constexpr float kBurst = 40.0f;
float g_tokens = kBurst;
uint32_t g_last_refill = 0;

bool rateOk() {
  const uint32_t now = millis();
  g_tokens += (now - g_last_refill) * kRatePerSec / 1000.0f;
  if (g_tokens > kBurst) g_tokens = kBurst;
  g_last_refill = now;
  if (g_tokens < 1.0f) return false;
  g_tokens -= 1.0f;
  return true;
}

// ---- WebSocket tickets: single use, 30 s ----------------------------------
struct Ticket {
  char value[25];
  uint32_t expires;
};
Ticket g_tickets[4];
portMUX_TYPE g_ticket_mux = portMUX_INITIALIZER_UNLOCKED;

void newTicket(char out[25]) {
  static const char hx[] = "0123456789abcdef";
  for (int i = 0; i < 24; ++i) out[i] = hx[esp_random() & 0xF];
  out[24] = 0;
  portENTER_CRITICAL(&g_ticket_mux);
  size_t slot = 0;
  for (size_t i = 0; i < 4; ++i)
    if (static_cast<int32_t>(g_tickets[i].expires - g_tickets[slot].expires) < 0) slot = i;
  memcpy(g_tickets[slot].value, out, 25);
  g_tickets[slot].expires = millis() + 30000;
  portEXIT_CRITICAL(&g_ticket_mux);
}

bool useTicket(const char* t) {
  if (t == nullptr || strlen(t) != 24) return false;
  bool ok = false;
  portENTER_CRITICAL(&g_ticket_mux);
  for (auto& k : g_tickets) {
    if (k.value[0] && static_cast<int32_t>(millis() - k.expires) < 0 && memcmp(k.value, t, 24) == 0) {
      k.value[0] = 0;  // single use
      ok = true;
    }
  }
  portEXIT_CRITICAL(&g_ticket_mux);
  return ok;
}

// ---- helpers ----------------------------------------------------------------
int statusFor(const char* code) {
  struct M { const char* c; int s; };
  static const M map[] = {
      {"unknown_command", 404}, {"not_found", 404}, {"invalid_argument", 400}, {"bad_json", 400},
      {"validation_failed", 422}, {"confirmation_required", 428}, {"conflict", 409}, {"limit", 409},
      {"busy", 503}, {"hardware_error", 503}, {"storage_error", 500}, {"not_supported", 422},
      {"not_implemented", 501}, {"forbidden", 403}, {"unauthorized", 401}, {"rate_limited", 429},
      {"too_large", 413}, {"method_not_allowed", 405}, {"low_memory", 503}, {"unavailable", 503}};
  for (const auto& m : map)
    if (!strcmp(m.c, code)) return m.s;
  return 500;
}

void sendJson(AsyncWebServerRequest* req, int code, JsonDocument& doc) {
  // The JSON is serialised into one malloc'd buffer (NULL on shortage, no
  // exception) and sent from there in TCP-window sized chunks. A response
  // stream with a cbuf of the full size threw std::bad_alloc inside the web
  // server under concurrent requests (0.9.0, 2026-12-02): abort -> restart.
  if (doc.overflowed()) {  // ran out of heap while building the document
    apiCounters().low_memory_rejects++;
    req->send(503, "application/json",
              "{\"error\":{\"code\":\"low_memory\",\"message\":\"device is low on memory, retry later\"}}");
    return;
  }
  if (req->method() == HTTP_GET && g_json_in_flight >= core::resources().json_in_flight) {  // actions always pass
    apiCounters().low_memory_rejects++;
    req->send(503, "application/json",
              "{\"error\":{\"code\":\"low_memory\",\"message\":\"busy sending other responses, retry\"}}");
    return;
  }
  const size_t n = measureJson(doc);
  char* buf = static_cast<char*>(heap_caps_malloc(n + 1, MALLOC_CAP_8BIT));
  if (buf == nullptr || heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < 2 * 1024) {
    free(buf);
    apiCounters().low_memory_rejects++;
    req->send(503, "application/json",
              "{\"error\":{\"code\":\"low_memory\",\"message\":\"response too large for free heap, retry\"}}");
    return;
  }
  serializeJson(doc, buf, n + 1);
  // Free the document before the first TCP chunk is sent (0.9.17): send()
  // starts transmitting at once, and document + text + send buffer + lwIP
  // pbufs at the same time took the T3 down to 4 KB free heap with a 4.7 KB
  // response (/devices, /display). Callers do not use the document afterwards.
  doc.clear();
  g_json_in_flight++;
  heapwatch::setJsonInFlight(g_json_in_flight);
  std::shared_ptr<char> owner(buf, [](char* b) {  // response destroyed: sent or connection gone
    free(b);
    g_json_in_flight--;
    heapwatch::setJsonInFlight(g_json_in_flight);
    heapwatch::note("json_done");
  });
  AsyncWebServerResponse* res = req->beginResponse(
      "application/json", n, [owner, n](uint8_t* out, size_t max_len, size_t index) -> size_t {
        if (index >= n) return 0;
        const size_t k = (n - index) < max_len ? (n - index) : max_len;
        memcpy(out, owner.get() + index, k);
        return k;
      });
  res->setCode(code);
  res->addHeader("Cache-Control", "no-store");
  req->send(res);
}

void sendError(AsyncWebServerRequest* req, const char* code, const char* message, uint32_t rid) {
  JsonDocument d;
  JsonObject e = d["error"].to<JsonObject>();
  e["code"] = code;
  e["message"] = message ? message : code;
  e["details"] = nullptr;
  char b[12];
  snprintf(b, sizeof(b), "%08lx", static_cast<unsigned long>(rid));
  e["request_id"] = b;
  apiCounters().http_errors++;
  sendJson(req, statusFor(code), d);
}

bool authorized(AsyncWebServerRequest* req) {
  if (!req->hasHeader("Authorization")) return false;
  const String& h = req->getHeader("Authorization")->value();
  if (!h.startsWith("Bearer ")) return false;
  return core::authCheckToken(h.c_str() + 7, h.length() - 7);
}

struct Route {
  WebRequestMethodComposite method;
  const char* path;   // relative to /api/v1, "{id}" = one path segment
  const char* cmd;
};

const Route kRoutes[] = {
    {HTTP_GET, "/system", "system"},
    {HTTP_GET, "/capabilities", "capabilities"},
    {HTTP_GET, "/status", "status"},
    {HTTP_GET, "/health", "health"},
    {HTTP_GET, "/diagnostics", "diagnostics"},
    {HTTP_POST, "/diagnostics/selftest", "selftest"},
    {HTTP_GET, "/radio", "radio"},
    {HTTP_GET, "/radio/profiles", "radio_profiles"},
    {HTTP_PUT, "/radio", "radio_set"},
    {HTTP_POST, "/radio/defaults", "radio_defaults"},
    {HTTP_POST, "/radio/save", "radio_save"},
    {HTTP_POST, "/scan/start", "scan_start"},
    {HTTP_POST, "/scan/stop", "scan_stop"},
    {HTTP_GET, "/scan/status", "scan_status"},
    {HTTP_GET, "/meters", "meters_list"},
    {HTTP_POST, "/meters", "meters_add"},
    {HTTP_PUT, "/meters/{id}", "meters_rename"},
    {HTTP_DELETE, "/meters/{id}", "meters_remove"},
    {HTTP_PUT, "/meters/{id}/key", "meter_key_set"},
    {HTTP_DELETE, "/meters/{id}/key", "meter_key_clear"},
    {HTTP_GET, "/catalog", "catalog"},
    {HTTP_GET, "/catalog/manufacturers", "catalog_manufacturers"},
    {HTTP_GET, "/catalog/families", "catalog_families"},
    {HTTP_GET, "/catalog/lookup", "catalog_lookup"},
    {HTTP_GET, "/telegrams", "telegrams"},
    {HTTP_GET, "/telegrams/{seq}", "telegram_get"},
    {HTTP_GET, "/statistics", "stats"},
    {HTTP_GET, "/logs", "logs"},
    {HTTP_GET, "/network", "network"},
    {HTTP_POST, "/network/scan", "network_scan"},
    {HTTP_PUT, "/network", "network_set"},
    {HTTP_POST, "/network/confirm", "network_confirm"},
    {HTTP_POST, "/network/rollback", "network_rollback"},
    {HTTP_POST, "/network/reset", "network_reset"},
    {HTTP_GET, "/storage", "storage"},
    {HTTP_PUT, "/storage", "storage_set"},
    {HTTP_POST, "/storage/action", "storage_action"},
    {HTTP_POST, "/storage/format", "storage_format"},
    {HTTP_GET, "/storage/files", "storage_files"},
    {HTTP_GET, "/storage/download", "!sd_download"},
    {HTTP_GET, "/history", "history"},
    {HTTP_GET, "/mail", "mail"},
    {HTTP_PUT, "/mail", "mail_set"},
    {HTTP_POST, "/mail/test", "mail_test"},
    {HTTP_POST, "/mail/send", "mail_send"},
    {HTTP_GET, "/jobs/{id}", "job"},
    {HTTP_POST, "/system/restart", "restart"},
    {HTTP_POST, "/system/ota", "!not_implemented"},  // served by otaBody/otaDone (registered first)
    {HTTP_GET, "/access", "access"},
    {HTTP_PUT, "/access", "access_set"},
    {HTTP_GET, "/devices", "devices"},
    {HTTP_DELETE, "/devices", "devices_clear"},
    {HTTP_PUT, "/discovery", "discovery_set"},
    {HTTP_GET, "/mqtt", "mqtt"},
    {HTTP_PUT, "/mqtt", "mqtt_set"},
    {HTTP_POST, "/mqtt/test", "mqtt_test"},
    {HTTP_GET, "/fbh", "fbh"},
    {HTTP_PUT, "/fbh", "fbh_set"},
    {HTTP_POST, "/fbh/scan", "fbh_scan"},
    {HTTP_GET, "/diagnostics/rawcap", "rawcap"},
    {HTTP_GET, "/ir", "ir"},
    {HTTP_PUT, "/ir", "ir_set"},
    {HTTP_POST, "/ir/read", "ir_read"},
    {HTTP_PUT, "/diagnostics/rawcap", "rawcap_set"},
    {HTTP_GET, "/display", "display"},
    {HTTP_PUT, "/display", "display_set"},
    {HTTP_POST, "/display/action", "display_action"},
    {HTTP_POST, "/display/scan", "display_scan"},
    {HTTP_GET, "/led", "led"},
    {HTTP_PUT, "/led", "led_set"},
    {HTTP_POST, "/led/action", "led_action"},
    // Recordings: the SD log files (continuous logging, no separate captures)
    {HTTP_GET, "/captures", "storage_files"},
    {HTTP_GET, "/captures/{id}/download", "!not_implemented"},
    {HTTP_POST, "/capture/start", "!not_implemented"},
    {HTTP_POST, "/capture/stop", "!not_implemented"},
    // Special:
    {HTTP_POST, "/ws/ticket", "!ws_ticket"},
};

// Match "path" against pattern with {x} segments; captured segment -> seg.
bool matchPath(const char* pattern, const char* path, char* seg, size_t seg_cap) {
  seg[0] = 0;
  while (*pattern && *path) {
    if (*pattern == '{') {
      while (*pattern && *pattern != '}') ++pattern;
      if (*pattern) ++pattern;
      size_t n = 0;
      while (*path && *path != '/') {
        if (n + 1 >= seg_cap) return false;
        seg[n++] = *path++;
      }
      seg[n] = 0;
      if (n == 0) return false;
      continue;
    }
    if (*pattern++ != *path++) return false;
  }
  return *pattern == 0 && *path == 0;
}

struct Body {
  size_t len;
  bool too_large;
  char data[1];  // flexible
};

class ApiHandler : public AsyncWebHandler {
 public:
  bool canHandle(AsyncWebServerRequest* r) const override { return r->url().startsWith("/api/v1/"); }
  bool isRequestHandlerTrivial() const override { return false; }

  void handleBody(AsyncWebServerRequest* r, uint8_t* data, size_t len, size_t index, size_t total) override {
    if (index == 0) {
      if (total > kMaxBody) {
        Body* b = static_cast<Body*>(malloc(sizeof(Body)));
        if (b) { b->len = 0; b->too_large = true; }
        r->_tempObject = b;
        return;
      }
      Body* b = static_cast<Body*>(malloc(sizeof(Body) + total));
      if (b) { b->len = 0; b->too_large = false; }
      r->_tempObject = b;
    }
    Body* b = static_cast<Body*>(r->_tempObject);
    if (b == nullptr || b->too_large) return;
    if (b->len + len > kMaxBody) { b->too_large = true; return; }
    memcpy(b->data + b->len, data, len);
    b->len += len;
    b->data[b->len] = 0;
  }

  void handleRequest(AsyncWebServerRequest* req) override {
    const uint32_t rid = ++g_request_id;
    apiCounters().http_requests++;
    // Memory guard: refuse work instead of risking bad_alloc -> abort.
    if (mail::busy() || heap8Block() < core::resources().web_min_block ||
        heap8Free() < core::resources().web_min_free) {
      apiCounters().low_memory_rejects++;
      req->send(503, "application/json", "{\"error\":{\"code\":\"low_memory\",\"message\":\"device is low on memory, retry later\"}}");
      return;
    }
    if (!rateOk()) {
      apiCounters().rate_limited++;
      sendError(req, "rate_limited", "too many requests", rid);
      return;
    }
    const char* path = req->url().c_str() + 7;  // strip "/api/v1"
    if (!strcmp(path, "/openapi.json") && req->method() == HTTP_GET) {
      // API description contains no secrets: served without authentication.
      if (LittleFS.exists("/www/openapi.json.gz") || LittleFS.exists("/www/openapi.json"))
        req->send(LittleFS, "/www/openapi.json", "application/json");
      else
        sendError(req, "not_found", "openapi.json missing in filesystem image", rid);
      return;
    }
    char seg[24];
    const Route* route = nullptr;
    bool path_known = false;
    for (const auto& rt : kRoutes) {
      if (matchPath(rt.path, path, seg, sizeof(seg))) {
        path_known = true;
        if (rt.method.matches(req->method())) {
          route = &rt;
          break;
        }
      }
    }
    heapwatch::note(route ? route->cmd : "api_unknown");
    if (!route) {
      sendError(req, path_known ? "method_not_allowed" : "not_found", path_known ? "method not allowed" : "unknown endpoint", rid);
      return;
    }
    // Critical actions always need the token; in "open" access mode everything
    // else is available without it (docs/DECISIONS.md D11).
    static const char* const kProtected[] = {"network_set", "network_confirm", "network_rollback", "network_reset",
                                             "restart",     "access_set",      "meter_key_set",    "meter_key_clear"};
    bool is_protected = false;
    for (const char* p : kProtected) is_protected = is_protected || !strcmp(route->cmd, p);
    const bool is_public = !strcmp(route->cmd, "health") || !strcmp(route->cmd, "access");
    const bool need_token = core::kTokenAuthEnabled &&
                            (is_protected || (!is_public && core::authAccessMode() == core::AccessMode::Token));
    if (need_token) {
      if (core::authLockedOut()) {
        apiCounters().rate_limited++;
        sendError(req, "rate_limited", "too many failed authentications, retry later", rid);
        return;
      }
      if (!authorized(req)) {
        core::authRecordFailure();
        apiCounters().auth_failures++;
        sendError(req, "unauthorized", "missing or invalid bearer token", rid);
        return;
      }
    }

    if (!strcmp(route->cmd, "!not_implemented")) {
      sendError(req, "not_implemented", "use the continuous SD logging: /storage/files and /storage/download", rid);
      return;
    }
    if (!strcmp(route->cmd, "!sd_download")) {
      const AsyncWebParameter* pp = req->getParam("path");
      if (!pp || !storage::validPath(pp->value().c_str())) {
        sendError(req, "invalid_argument", "path: file below /meterscope", rid);
        return;
      }
      if (!storage::mounted()) {
        sendError(req, "unavailable", "log medium not mounted", rid);
        return;
      }
      const String path = pp->value();
      if (!storage::fs().exists(path)) {
        sendError(req, "not_found", "file not found", rid);
        return;
      }
      // Streams the file in chunks (no full copy in RAM).
      AsyncWebServerResponse* res = req->beginResponse(storage::fs(), path, "text/csv", true);
      res->addHeader("Cache-Control", "no-store");
      req->send(res);
      return;
    }
    if (!strcmp(route->cmd, "!ws_ticket")) {
      JsonDocument d;
      char t[25];
      newTicket(t);
      d["ticket"] = t;
      d["expires_in_s"] = 30;
      sendJson(req, 200, d);
      return;
    }

    // Build args from query parameters, path segment and JSON body.
    JsonDocument args;
    Body* body = static_cast<Body*>(req->_tempObject);
    if (body && body->too_large) {
      sendError(req, "too_large", "request body exceeds 2048 bytes", rid);
      return;
    }
    if (body && body->len) {
      if (deserializeJson(args, body->data, body->len) || !args.is<JsonObject>()) {
        sendError(req, "bad_json", "body must be a JSON object", rid);
        return;
      }
    } else {
      args.to<JsonObject>();
    }
    const size_t np = req->params();
    for (size_t i = 0; i < np; ++i) {
      const AsyncWebParameter* p = req->getParam(i);
      if (p->isPost() || p->isFile()) continue;
      const String& v = p->value();
      char* end = nullptr;
      const unsigned long num = strtoul(v.c_str(), &end, 10);
      // Meter ids are digit strings with significant leading zeros: keep as text.
      const bool text_only = p->name() == "meter_id" || p->name() == "dir" || p->name() == "path" ||
                             p->name() == "q" || p->name() == "manufacturer" || p->name() == "version" ||
                             p->name() == "type";
      if (!text_only && v.length() && end && *end == 0) args[p->name()] = num;
      else args[p->name()] = v;
    }
    if (seg[0]) {
      if (!strcmp(route->cmd, "telegram_get") || !strcmp(route->cmd, "job")) {
        args[!strcmp(route->cmd, "job") ? "id" : "seq"] = strtoul(seg, nullptr, 10);
      } else {
        args["id"] = seg;
      }
    }

    JsonDocument out;
    JsonObject data = out.to<JsonObject>();
    bool accepted = false;
    CmdError e;
    {
      Guard g;
      e = dispatch(route->cmd, args.as<JsonObjectConst>(), data, Transport::Http, &accepted);
    }
    args.clear();  // not needed for the response (0.9.17, heap peak)
    if (e.code) {
      sendError(req, e.code, e.message, rid);
      return;
    }
    sendJson(req, accepted ? 202 : 200, out);
  }
};

ApiHandler* g_api = nullptr;

// ---- WebSocket ------------------------------------------------------------
uint32_t g_ws_seq = 0;

// Connected live views in connection order (own list: the library's client
// list lock is private, iterating it from the publisher task would race).
constexpr size_t kMaxViewIds = 8;
static_assert(kMaxViewIds > core::kMaxLiveViewsBound, "view list must hold the planned live views + 1");
uint32_t g_view_ids[kMaxViewIds];
size_t g_view_count = 0;
portMUX_TYPE g_view_mux = portMUX_INITIALIZER_UNLOCKED;

void viewAdd(uint32_t id) {
  portENTER_CRITICAL(&g_view_mux);
  if (g_view_count == kMaxViewIds) {  // should not happen (limited every second): drop oldest entry
    memmove(g_view_ids, g_view_ids + 1, (kMaxViewIds - 1) * sizeof(uint32_t));
    --g_view_count;
  }
  g_view_ids[g_view_count++] = id;
  portEXIT_CRITICAL(&g_view_mux);
}

void viewRemove(uint32_t id) {
  portENTER_CRITICAL(&g_view_mux);
  for (size_t i = 0; i < g_view_count; ++i) {
    if (g_view_ids[i] == id) {
      memmove(g_view_ids + i, g_view_ids + i + 1, (g_view_count - i - 1) * sizeof(uint32_t));
      --g_view_count;
      break;
    }
  }
  portEXIT_CRITICAL(&g_view_mux);
}

void wsEvent(AsyncWebSocket*, AsyncWebSocketClient* client, AwsEventType type, void*, uint8_t*, size_t) {
  if (type == WS_EVT_CONNECT) {
    viewAdd(client->id());
    apiCounters().ws_clients = g_ws.count();
    heapwatch::note("ws_connect");
    heapwatch::setWsClients(apiCounters().ws_clients);
    JsonDocument d;
    d["schema_version"] = 1;
    d["type"] = "hello";
    d["boot_id"] = core::bootId();
    uint32_t o, n;
    scanner::storeRange(o, n);
    d["data"]["newest_telegram_seq"] = n;
    String s;
    serializeJson(d, s);
    client->text(s);
  } else if (type == WS_EVT_DISCONNECT) {
    viewRemove(client->id());
    apiCounters().ws_clients = g_ws.count();
    heapwatch::note("ws_disconnect");
    heapwatch::setWsClients(apiCounters().ws_clients);
  }
}

void wsBroadcast(JsonDocument& d) {
  if (g_ws.count() == 0) return;
  // Allocation failures abort inside the web server: skip UI events while a
  // mail is sent (TLS) or the heap is low; counted as dropped.
  if (mail::busy() || heap8Free() < 12 * 1024 || d.overflowed()) {
    apiCounters().ws_events_dropped++;
    return;
  }
  d["schema_version"] = 1;
  d["boot_id"] = core::bootId();
  d["seq"] = ++g_ws_seq;
  // One exact malloc'd buffer (NULL instead of an exception); textAll()
  // copies it once more into a shared buffer that is allocated with new and
  // aborts on failure (crash 0.9.0): require a large enough block for that.
  const size_t n = measureJson(d);
  char* buf = static_cast<char*>(heap_caps_malloc(n + 1, MALLOC_CAP_8BIT));
  if (buf == nullptr || heap_caps_get_largest_free_block(MALLOC_CAP_8BIT) < n + 4 * 1024) {
    free(buf);
    apiCounters().ws_events_dropped++;
    return;
  }
  {
    const char* t = d["type"] | "";
    heapwatch::note(!strcmp(t, "telegram") ? "ws:telegram" : !strcmp(t, "status") ? "ws:status"
                    : !strcmp(t, "statistics") ? "ws:statistics" : "ws:other");
  }
  serializeJson(d, buf, n + 1);
  const auto st = g_ws.textAll(buf, n);
  free(buf);
  if (st == AsyncWebSocket::ENQUEUED) apiCounters().ws_events_sent++;
  else apiCounters().ws_events_dropped++;  // a slow client lost this UI event
}

// At most resources().live_views live views (heap). The oldest one is closed with its
// own close code so the browser shows "paused" instead of reconnecting at
// once and displacing another view in turn (PLAN_HARDWARE 0.3).
// The limit comes from the memory plan (no PSRAM: 2).
constexpr uint16_t kCloseOtherViewActive = 4001;

void limitClients() {
  uint32_t oldest = 0;
  portENTER_CRITICAL(&g_view_mux);
  if (g_view_count > core::resources().live_views) oldest = g_view_ids[0];
  portEXIT_CRITICAL(&g_view_mux);
  // close(id) takes the library's client list lock; the client stays in our
  // list until its DISCONNECT event arrives.
  if (oldest) {
    viewRemove(oldest);  // no longer counted, even if the close handshake hangs
    g_ws.close(oldest, kCloseOtherViewActive, "other_view_active");
  }
  g_ws.cleanupClients(kMaxViewIds);  // frees disconnected entries only (closing is done above)
  apiCounters().ws_clients = g_ws.count();
}

void publisherTask(void*) {
  uint32_t last_tel = 0;
  bool first = true;
  uint32_t last_status = 0, last_stats = 0, last_ping = 0, last_cleanup = 0;
  static scanner::TelegramRecord rec;
  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(200));
    const uint32_t now = millis();
    uint32_t oldest, newest;
    scanner::storeRange(oldest, newest);
    if (first) {
      last_tel = newest;
      first = false;
    }
    if (g_ws.count() == 0) {
      last_tel = newest;
    } else {
      if (oldest > last_tel + 1 && last_tel != 0) {
        JsonDocument g;
        g["type"] = "gap";
        g["data"]["missed_from_seq"] = last_tel + 1;
        g["data"]["missed_to_seq"] = oldest - 1;
        g["data"]["reason"] = "ring_buffer_overrun";
        wsBroadcast(g);
        last_tel = oldest - 1;
      }
      while (last_tel < newest && scanner::storeQuery(last_tel, -1, &rec, 1) == 1) {
        JsonDocument ev;
        ev["type"] = "telegram";
        {
          Guard gd;
          fillTelegram(ev["data"].to<JsonObject>(), rec, false, false, false);  // brief (PLAN_HARDWARE 0.7)
        }
        wsBroadcast(ev);
        last_tel = rec.seq;
      }
      if (now - last_status >= 2000) {
        last_status = now;
        JsonDocument ev;
        ev["type"] = "status";
        {
          Guard gd;
          dispatch("scan_status", JsonObjectConst(), ev["data"].to<JsonObject>(), Transport::Http);
        }
        ev["data"]["uptime_ms"] = static_cast<uint32_t>(esp_timer_get_time() / 1000);
        ev["data"]["sta_connected"] = net::staConnected();
        ev["data"]["time_synced"] = net::timeSynced();
        ev["data"]["mqtt_state"] = mqtt::stateString();
        wsBroadcast(ev);
      }
      if (now - last_stats >= 10000) {
        last_stats = now;
        JsonDocument ev;
        ev["type"] = "statistics";
        {
          Guard gd;
          dispatch("stats", JsonObjectConst(), ev["data"].to<JsonObject>(), Transport::Http);
        }
        wsBroadcast(ev);
      }
      if (now - last_ping >= 15000) {
        last_ping = now;
        g_ws.pingAll();
      }
    }
    if (now - last_cleanup >= 1000) {
      last_cleanup = now;
      limitClients();
    }
  }
}

}  // namespace


// ---- OTA update over WLAN (FHZ-Monitor fork) ----------------------------------
// POST /api/v1/system/ota?target=app|web[&md5=<32 hex>], body = raw image
// (application/octet-stream): app = firmware.bin, web = web.bin (LittleFS "spiffs").
// Always needs the API token, also in the "open" access mode. Flash writes pause
// the radio briefly (maintenance state); the device restarts after success.
struct OtaState {
  bool active = false;
  bool failed = false;
  bool web = false;
  bool authed = false;
  char err[64] = {0};
  size_t written = 0;
};
OtaState g_ota;

void otaBody(AsyncWebServerRequest* r, uint8_t* data, size_t len, size_t index, size_t total) {
  if (index == 0) {
    g_ota = OtaState{};
    g_ota.authed = authorized(r);
    if (!g_ota.authed) {
      core::authRecordFailure();
      g_ota.failed = true;
      strlcpy(g_ota.err, "missing or invalid bearer token", sizeof(g_ota.err));
      return;
    }
    const AsyncWebParameter* t = r->getParam("target");
    g_ota.web = t && t->value() == "web";
    if (g_ota.web) LittleFS.end();
    const bool ok = g_ota.web ? Update.begin(total, U_SPIFFS, -1, LOW, "spiffs") : Update.begin(total, U_FLASH);
    if (!ok) {
      g_ota.failed = true;
      snprintf(g_ota.err, sizeof(g_ota.err), "begin failed (%s)", Update.errorString());
      return;
    }
    const AsyncWebParameter* m = r->getParam("md5");
    if (m && m->value().length() == 32) Update.setMD5(m->value().c_str());
    g_ota.active = true;
    api::serialLog("info", "ota: %s update started, %u bytes", g_ota.web ? "web" : "firmware", static_cast<unsigned>(total));
  }
  if (g_ota.failed || !g_ota.active) return;
  if (Update.write(data, len) != len) {
    g_ota.failed = true;
    snprintf(g_ota.err, sizeof(g_ota.err), "write failed (%s)", Update.errorString());
    Update.abort();
    return;
  }
  g_ota.written += len;
  if (index + len == total) {
    if (!Update.end(true)) {
      g_ota.failed = true;
      snprintf(g_ota.err, sizeof(g_ota.err), "end failed (%s)", Update.errorString());
    }
    g_ota.active = false;
  }
}

void otaDone(AsyncWebServerRequest* r) {
  JsonDocument d;
  if (!g_ota.authed) {
    sendError(r, "unauthorized", g_ota.err[0] ? g_ota.err : "missing or invalid bearer token", ++g_request_id);
    return;
  }
  if (g_ota.failed || g_ota.active || g_ota.written == 0) {
    if (g_ota.active) Update.abort();
    if (g_ota.web) LittleFS.begin(false);
    sendError(r, "update_failed", g_ota.err[0] ? g_ota.err : "incomplete upload", ++g_request_id);
    return;
  }
  d["data"]["updated"] = g_ota.web ? "web" : "firmware";
  d["data"]["bytes"] = g_ota.written;
  d["data"]["restarting"] = true;
  sendJson(r, 200, d);
  api::serialLog("info", "ota: %s update ok, restarting", g_ota.web ? "web" : "firmware");
  api::scheduleRestart(1500);
}

void httpBegin() {
  g_ws.onEvent(wsEvent);
  // Authentication at handshake via single-use ticket (POST /api/v1/ws/ticket).
  // Note: ESPAsyncWebServer evaluates handler filters for EVERY request before
  // canHandle(), so the ticket check must only apply to the WebSocket path.
  // (Found on hardware 2026-12-01: every page request counted as a failed
  // authentication and triggered the lockout.)
  g_ws.setFilter([](AsyncWebServerRequest* r) {
    if (r->url() != "/ws/live") return true;  // not ours; canHandle() rejects it
    const AsyncWebParameter* p = r->getParam("ticket");
    const bool ok = p && useTicket(p->value().c_str());
    if (!ok) core::authRecordFailure();
    return ok;
  });
  g_server.addHandler(&g_ws);

  // OTA before the generic API handler (that one buffers bodies only up to kMaxBody).
  g_server.on("/api/v1/system/ota", HTTP_POST, otaDone, nullptr, otaBody);
  g_api = new ApiHandler();
  g_server.addHandler(g_api);

  // Versioned assets (name contains the content hash, tools/build_web.py):
  // cached by the browser for a year, a reload costs no request at all
  // (PLAN_HARDWARE 0.6). Must be registered before the "/" handler.
  g_server.serveStatic("/a/", LittleFS, "/www/a/")
      .setCacheControl("public, max-age=31536000, immutable")
      .setFilter([](AsyncWebServerRequest* r) {
        const bool ok = !mail::busy() && heap8Free() >= 12 * 1024;
        if (ok && r->url().startsWith("/a/")) heapwatch::note("static:/a/");
        return ok;
      });
  g_server.serveStatic("/", LittleFS, "/www/").setDefaultFile("index.html").setCacheControl("no-cache").setFilter(
      [](AsyncWebServerRequest* r) {
        const bool ok = !mail::busy() && heap8Free() >= 12 * 1024;
        const String& u = r->url();
        if (ok && !u.startsWith("/api/") && !u.startsWith("/ws") && !u.startsWith("/a/")) heapwatch::note("static:/");
        return ok;
      });
  g_server.onNotFound([](AsyncWebServerRequest* r) {
    // Page and assets refused by the memory filter above: "retry", not "not
    // found" (0.9.15: a 404 left the page without its script; index.html
    // reloads itself after a short pause on a failed asset).
    const String& u = r->url();
    if (r->method() == HTTP_GET && (u == "/" || u == "/index.html" || u.startsWith("/a/")) &&
        (mail::busy() || heap8Free() < 12 * 1024)) {
      apiCounters().low_memory_rejects++;
      heapwatch::note("reject_static_503");
      AsyncWebServerResponse* res = r->beginResponse(503, "text/plain", "busy, retry");
      res->addHeader("Retry-After", "2");
      res->addHeader("Cache-Control", "no-store");
      r->send(res);
      return;
    }
    r->send(404, "application/json", "{\"error\":{\"code\":\"not_found\",\"message\":\"unknown path\"}}");
  });
  DefaultHeaders::Instance().addHeader("X-Content-Type-Options", "nosniff");
  DefaultHeaders::Instance().addHeader("X-Frame-Options", "DENY");
  g_server.begin();
  xTaskCreatePinnedToCore(publisherTask, "ws_pub", 4608, nullptr, 2, nullptr, 0);
}

}  // namespace api
