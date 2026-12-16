#include "uplink.h"

#include <cJSON.h>
#include <esp_attr.h>
#include <esp_crt_bundle.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <freertos/task.h>
#include <mqtt_client.h>
#include <nvs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "board.h"
#include "flashlog.h"
#include "logrow.h"
#include "net.h"
#include "ota.h"
#include "pm.h"
#include "settings.h"
#include "config.h"
#include "factory.h"
#include "debug.h"
#include "timekeep.h"
#include "rpc.h"
#include "trip.h"
#include "secrets_gen.h"   // generated, gitignored: tools/secrets_gen.py

namespace {

char g_sn[SN_LEN] = "";
char g_host[64] = "";
uint16_t g_port = 1883;
char g_user[40] = "";
char g_pass[72] = "";
// As eTEMP does it (decided 2026-10-05): what the box subscribes to is
// under mcold/v1/<sn>/ -- the version of the commands it understands --
// and what it publishes is under mcold/<sn>/.
#define TOPIC_SUB "mcold/v1/"
#define TOPIC_PUB "mcold/"
char t_rec[64], t_ack[64], t_status[64], t_online[64], t_fw[64], t_ota[64], t_cfg[64],
    t_cfg_state[72], t_settings[72], t_rpc[64], t_rpc_reply[72], t_dbg_ctl[72], t_dbg_state[72];
uint32_t g_dbg_sent = 0;     // debug_state_serial() last published; 0: not on this connection

// Commands over MQTT (flasher/docs/firmware-mqtt-rpc.md): mcold/v1/<sn>/rpc
// in, mcold/<sn>/rpc/reply out, the same JSON as BLE and the console. Run
// one at a time by a task of their own -- FACTORY_TEST takes minutes --
// and, outside factory mode, only the commands that read.
QueueHandle_t g_rpc_q = nullptr;
struct RpcReq {
  char *req;          // malloc'd, NUL-terminated; the queue's to free
  bool debug;         // came on the debug broker: answered there (debug.h)
};
const int RPC_MAX = 1024;

// The box's settings as they stand, for the server (decided 2026-10-12):
// mcold/<sn>/settings, retained, sent once per connection and again
// whenever something changes -- from the app, the console or the server.
uint32_t g_settings_sent = 0;
bool g_settings_any = false;    // nothing sent on this connection yet

// The settings document from the server, handed from the MQTT task to
// ours, where it is applied.
char *g_cfg_doc = nullptr;
portMUX_TYPE g_cfg_mux = portMUX_INITIALIZER_UNLOCKED;
// What came of the last one: kept in NVS until it has gone out.
uint32_t g_cfg_serial = 0, g_cfg_sent = 0;


esp_mqtt_client_handle_t g_client = nullptr;
volatile bool g_mqtt = false;
volatile bool g_status_now = false;   // connected again: the status first
volatile bool g_started = false;
TaskHandle_t g_task = nullptr;
SemaphoreHandle_t g_mx = nullptr;

// The batch waiting for its ACK. One at a time: simple, and the server's
// answer to one batch is what decides where the next one starts.
struct Flight {
  bool on;
  uint32_t trip, from, to, sent_at;
};
Flight g_flight = {};

uint32_t g_batches = 0, g_acks = 0, g_rejected = 0;
uint32_t g_ack_wait = UPLINK_ACK_TIMEOUT_MS;   // grows while the server is silent

// Battery sessions, planned through deep sleep.
struct Plan {
  uint32_t magic;
  uint32_t next_at;         // mono_ms(); 0: due now
  uint8_t misses;           // sessions in a row that never reached the broker
  bool last_ok;
  uint32_t sessions;
  uint32_t last_ack;        // mono_ms() of the last ACK accepted
  uint32_t checkin_at;      // mono_ms() a session is due with nothing to send; 0: now
  uint8_t link;             // record.h Link: how the last session went
};
const uint32_t PLAN_MAGIC = 0x55504C33;   // "UPL3"
RTC_DATA_ATTR Plan g_plan;
#define g_last_ack g_plan.last_ack

const uint32_t SESSION_MAX_MS = 45000;    // join, broker, a few batches
const uint32_t SESSION_ACK_MS = 10000;    // an ACK later than this waits for the next
const uint32_t SESSION_BACKOFF_MAX_MS = 4 * 3600000;
// After the broker answers, long enough for a retained firmware message
// to arrive before a session with nothing to send ends.
const uint32_t SESSION_SETTLE_MS = 1500;

// Runs through deep sleep (timekeep.h), so times kept across one compare.
uint32_t now_ms(void) { return mono_ms(); }

// ---- the high-water marks, one NVS key per trip ------------------------

void ack_key(uint32_t trip, char *k) { snprintf(k, 12, "t%08lx", (unsigned long)trip); }

uint32_t ack_get(uint32_t trip) {
  nvs_handle_t h;
  uint32_t v = 0;
  char k[12];
  ack_key(trip, k);
  if (nvs_open("ack", NVS_READONLY, &h) == ESP_OK) {
    nvs_get_u32(h, k, &v);
    nvs_close(h);
  }
  return v;
}

void ack_put(uint32_t trip, uint32_t v) {
  nvs_handle_t h;
  char k[12];
  ack_key(trip, k);
  if (nvs_open("ack", NVS_READWRITE, &h) == ESP_OK) {
    nvs_set_u32(h, k, v);
    nvs_commit(h);
    nvs_close(h);
  }
}

// ---- server and login, from NVS ------------------------------------------

// The broker a box uses until `mqtt set` gives it one of its own: from
// secrets.ini at build time (tools/secrets_gen.py), never from git.
void load_default(void) {
#ifdef MQTT_DEFAULT_HOST
  snprintf(g_host, sizeof(g_host), "%s", MQTT_DEFAULT_HOST);
  snprintf(g_user, sizeof(g_user), "%s", MQTT_DEFAULT_USER);
  snprintf(g_pass, sizeof(g_pass), "%s", MQTT_DEFAULT_PASS);
  g_port = MQTT_DEFAULT_PORT;
#endif
}

void load(void) {
  nvs_handle_t h;
  g_host[0] = g_user[0] = g_pass[0] = 0;
  g_port = 1883;
  if (nvs_open("mqtt", NVS_READONLY, &h) != ESP_OK) {
    load_default();
    return;
  }
  size_t n = sizeof(g_host);
  if (nvs_get_str(h, "host", g_host, &n) != ESP_OK) g_host[0] = 0;
  n = sizeof(g_user);
  if (nvs_get_str(h, "user", g_user, &n) != ESP_OK) g_user[0] = 0;
  n = sizeof(g_pass);
  if (nvs_get_str(h, "pass", g_pass, &n) != ESP_OK) g_pass[0] = 0;
  uint16_t p;
  if (nvs_get_u16(h, "port", &p) == ESP_OK) g_port = p;
  nvs_close(h);
  if (!g_host[0]) load_default();
}

// ---- small NVS helpers for the config report ------------------------------

void cfg_put(const char *k, const char *v) {
  nvs_handle_t h;
  if (nvs_open("cfgdoc", NVS_READWRITE, &h) != ESP_OK) return;
  if (v) nvs_set_str(h, k, v);
  else nvs_erase_key(h, k);
  nvs_commit(h);
  nvs_close(h);
}

uint32_t cfg_rev(void) {
  nvs_handle_t h;
  uint32_t r = 0;
  if (nvs_open("cfgdoc", NVS_READONLY, &h) == ESP_OK) {
    nvs_get_u32(h, "rev", &r);
    nvs_close(h);
  }
  return r;
}

uint32_t cfg_frev(void) {
  nvs_handle_t h;
  uint32_t r = 0;
  if (nvs_open("cfgdoc", NVS_READONLY, &h) == ESP_OK) {
    nvs_get_u32(h, "frev", &r);
    nvs_close(h);
  }
  return r;
}

// "rev" for the server's documents, "frev" for the factory line's: the
// line's revisions never decide whether the customer's server is heard.
void cfg_set_rev(uint32_t r, const char *key = "rev") {
  nvs_handle_t h;
  if (nvs_open("cfgdoc", NVS_READWRITE, &h) != ESP_OK) return;
  nvs_set_u32(h, key, r);
  nvs_commit(h);
  nvs_close(h);
}

// A report for mcold/<sn>/config/state, kept until it is out.
void cfg_report(cJSON *o) {
  char *s = cJSON_PrintUnformatted(o);
  if (!s) return;
  cfg_put("report", s);
  printf("[config] %s\n", s);
  free(s);
  g_cfg_serial++;
}

// ---- incoming ACKs ---------------------------------------------------------

void on_ack(const char *data, int len) {
  // {"trip_id":"<uuid>","upto":N} (decided 2026-10-07): the UUID the box
  // sent with the rows. The box's own counter is not on the wire.
  cJSON *j = cJSON_ParseWithLength(data, len);
  const cJSON *jt = j ? cJSON_GetObjectItemCaseSensitive(j, "trip_id") : nullptr;
  const cJSON *ju = j ? cJSON_GetObjectItemCaseSensitive(j, "upto") : nullptr;
  uint32_t last;
  const uint32_t found = cJSON_IsString(jt) ? trip_find(jt->valuestring) : 0;
  if (!found || !cJSON_IsNumber(ju) || ju->valuedouble < 0 ||
      !flashlog_last_seq(found, &last) || ju->valuedouble > last) {
    // Not an ACK for anything in this log: a malformed message, someone
    // else's trip, or records never sent. It marks nothing stored.
    g_rejected++;
    printf("[uplink] ACK rejected: %.*s\n", len > 80 ? 80 : len, data);
    cJSON_Delete(j);
    return;
  }
  const uint32_t trip = found;
  const uint32_t upto = (uint32_t)ju->valuedouble;
  cJSON_Delete(j);

  xSemaphoreTake(g_mx, portMAX_DELAY);
  if (upto + 1 > ack_get(trip)) ack_put(trip, upto + 1);   // only ever forward
  if (g_flight.on && g_flight.trip == trip && upto >= g_flight.to) g_flight.on = false;
  g_ack_wait = UPLINK_ACK_TIMEOUT_MS;    // the server is answering again
  g_acks++;
  g_last_ack = now_ms();
  xSemaphoreGive(g_mx);
  if (g_task) xTaskNotifyGive(g_task);
}

void on_mqtt(void *, esp_event_base_t, int32_t id, void *data) {
  esp_mqtt_event_handle_t e = (esp_mqtt_event_handle_t)data;
  switch ((esp_mqtt_event_id_t)id) {
    case MQTT_EVENT_CONNECTED:
      g_mqtt = true;
      esp_mqtt_client_subscribe(g_client, t_ack, 1);
      esp_mqtt_client_subscribe(g_client, t_fw, 1);
      esp_mqtt_client_subscribe(g_client, t_cfg, 1);
      esp_mqtt_client_subscribe(g_client, t_rpc, 1);
      esp_mqtt_client_subscribe(g_client, t_dbg_ctl, 1);
      g_dbg_sent = 0;
      esp_mqtt_client_publish(g_client, t_online, "1", 1, 1, 1);
      printf("[uplink] connected to %s:%u\n", g_host, g_port);
      ota_on_connected();       // what a new image proves itself by
      g_status_now = true;      // what happened while out of reach, at once
      if (g_task) xTaskNotifyGive(g_task);
      break;
    case MQTT_EVENT_DISCONNECTED:
      if (g_mqtt) printf("[uplink] disconnected from the broker\n");
      g_mqtt = false;
      xSemaphoreTake(g_mx, portMAX_DELAY);
      g_flight.on = false;            // resent after reconnecting
      xSemaphoreGive(g_mx);
      break;
    case MQTT_EVENT_DATA:
      if (e->topic_len == (int)strlen(t_ack) && !strncmp(e->topic, t_ack, e->topic_len) &&
          e->data_len == e->total_data_len) {
        on_ack(e->data, e->data_len);
      } else if (e->topic_len == (int)strlen(t_cfg) && !strncmp(e->topic, t_cfg, e->topic_len) &&
                 e->data_len == e->total_data_len && e->data_len > 0) {
        // Applied in our task, not here: storing settings and reconnecting
        // are not for the MQTT task's own thread.
        char *d = (char *)malloc(e->data_len + 1);
        if (d) {
          memcpy(d, e->data, e->data_len);
          d[e->data_len] = 0;
          portENTER_CRITICAL(&g_cfg_mux);
          char *old = g_cfg_doc;
          g_cfg_doc = d;
          portEXIT_CRITICAL(&g_cfg_mux);
          free(old);
          if (g_task) xTaskNotifyGive(g_task);
        }
      } else if (e->topic_len == (int)strlen(t_rpc) && !strncmp(e->topic, t_rpc, e->topic_len) &&
                 e->data_len == e->total_data_len && e->data_len > 0 && e->data_len < RPC_MAX &&
                 g_rpc_q) {
        char *d = (char *)malloc(e->data_len + 1);
        if (d) {
          memcpy(d, e->data, e->data_len);
          d[e->data_len] = 0;
          const RpcReq q = {d, false};
          if (xQueueSend(g_rpc_q, &q, 0) != pdTRUE) free(d);   // busy: the station asks again
        }
      } else if (e->topic_len == (int)strlen(t_dbg_ctl) && !strncmp(e->topic, t_dbg_ctl, e->topic_len) &&
                 e->data_len == e->total_data_len && e->data_len > 0 && e->data_len < 512) {
        debug_ctl(e->data, e->data_len, e->retain);   // debug.h: a retained one is ignored
      } else if (e->topic_len == (int)strlen(t_fw) && !strncmp(e->topic, t_fw, e->topic_len) &&
                 e->data_len == e->total_data_len && e->data_len < 160) {
        // Just a file name (or a URL); everything else is the OTA module's.
        char name[160];
        memcpy(name, e->data, e->data_len);
        name[e->data_len] = 0;
        if (e->data_len) printf("[uplink] firmware named by the server: %s\n", name);
        ota_request(name, true, false);
      }
      break;
    default:
      break;
  }
}

void start_client(void) {
  // 8883 is MQTT over TLS by convention, and the only TLS port a broker
  // here has used (siamatic.co.th, 2026-12-16: no answer at all to plain
  // MQTT on it). The server's certificate is checked against the public
  // CAs, the bundle OTA already carries.
  const bool tls = g_port == 8883;
  char uri[96];
  snprintf(uri, sizeof(uri), "%s://%s:%u", tls ? "mqtts" : "mqtt", g_host, g_port);
  esp_mqtt_client_config_t c = {};
  c.broker.address.uri = uri;
  if (tls) c.broker.verification.crt_bundle_attach = esp_crt_bundle_attach;
  c.credentials.client_id = g_sn;
  c.credentials.username = g_user[0] ? g_user : nullptr;
  c.credentials.authentication.password = g_pass[0] ? g_pass : nullptr;
  // If the box drops off without a word, the broker says so for it.
  c.session.last_will.topic = t_online;
  c.session.last_will.msg = "0";
  c.session.last_will.msg_len = 1;
  c.session.last_will.qos = 1;
  c.session.last_will.retain = 1;
  c.buffer.size = 4096;               // a settings document comes in whole
  c.buffer.out_size = 12288;          // a full part: 20 rows of ~350 bytes
  g_client = esp_mqtt_client_init(&c);
  if (!g_client) return;
  esp_mqtt_client_register_event(g_client, MQTT_EVENT_ANY, on_mqtt, nullptr);
  if (esp_mqtt_client_start(g_client) == ESP_OK) g_started = true;
}

// The internet column of the trip's rows: how the last attempt went.
void set_link(uint8_t l) {
  if (l == g_plan.link) return;
  g_plan.link = l;
  trip_note_link(l);
}

// ---- outgoing batches -------------------------------------------------------

struct Batch {
  cJSON *arr;
  int n;
  uint32_t last;
  RowHeader h;
  int tz;
  uint32_t end;     // the part's last seq on the grid
};

// Each record as the row the server stores: the same columns as the CSV
// (logrow.h), nothing to decode.
bool collect(const LogRecord &r, void *ctx) {
  Batch *b = (Batch *)ctx;
  LogRow row;
  if (row_decode(r.type, r.payload, r.len, &row, nullptr, nullptr)) {
    cJSON_AddItemToArray(b->arr, row_json(row, r.seq, g_sn, b->h, b->tz));
  }
  b->last = r.seq;
  ++b->n;
  return r.seq < b->end;
}

// The trip's header row (its tempmin/tempmax and its identity go on every
// row). False for a trip from before header format 5 -- no trip_id -- which
// is not uploaded.
struct First {
  bool row;
  RowHeader h;
};
bool first_visit(const LogRecord &r, void *ctx) {
  First *f = (First *)ctx;
  LogRow row;
  f->row = row_decode(r.type, r.payload, r.len, &row, &f->h, nullptr) && f->h.valid &&
           f->h.has_id;
  return false;
}
bool trip_header(uint32_t trip, RowHeader *h) {
  First f = {};
  flashlog_read(trip, 0, first_visit, &f, nullptr);
  if (f.row) *h = f.h;
  return f.row;
}

// A trip from before the row format: marked as delivered, so it neither
// blocks the upload nor stays forever -- the space goes first when needed.
bool skip_legacy(uint32_t trip, uint32_t last) {
  RowHeader h;
  if (trip_header(trip, &h)) return false;
  ack_put(trip, last + 1);
  printf("[uplink] trip %08lX is in the old record format: not uploaded\n", (unsigned long)trip);
  return true;
}

// The next finished trip with rows the server has not confirmed, oldest
// first. The running trip is not uploaded: its rows go once it has ended,
// as a whole (decided 2026-10-05) -- while it runs, the server gets the
// status.
bool pick(uint32_t *trip, uint32_t *from, uint32_t *last_seq) {
  TripStatus s;
  trip_status(&s);
  uint32_t trips[64];
  const int n = flashlog_trips(trips, 64);
  uint32_t last;
  for (int i = 0; i < n && i < 64; i++) {
    if (trips[i] > TRIP_ID_REAL_MAX) continue;      // bench records stay home
    if (s.active && trips[i] == s.id) continue;
    const uint32_t a = ack_get(trips[i]);
    if (flashlog_last_seq(trips[i], &last) && last >= a && !skip_legacy(trips[i], last)) {
      *trip = trips[i];
      *from = a;
      *last_seq = last;
      return true;
    }
  }
  return false;
}

void send_batch(void) {
  uint32_t trip, from, last;
  if (!pick(&trip, &from, &last)) return;
  // A part is a slot on the 20-row grid; after a partial ACK the rest of
  // that slot goes, so the parts stay the same however the ACKs fell.
  const uint32_t part = from / UPLINK_BATCH;
  cJSON *o = cJSON_CreateObject();
  cJSON_AddStringToObject(o, "sn", g_sn);
  RowHeader th = {};
  trip_header(trip, &th);
  {
    char u[37];
    char d[10];
    uuid_str(th.uuid, u);
    snprintf(d, sizeof(d), "%08lu", (unsigned long)th.date);
    cJSON_AddStringToObject(o, "trip_id", u);
    cJSON_AddStringToObject(o, "trip_date", d);
    cJSON_AddNumberToObject(o, "trip_number", th.number);
  }
  cJSON_AddNumberToObject(o, "part", part + 1);
  cJSON_AddNumberToObject(o, "parts", last / UPLINK_BATCH + 1);
  Batch b = {cJSON_AddArrayToObject(o, "rows"), 0, from, {}, config().tz_offset_min,
             (part + 1) * UPLINK_BATCH - 1};
  trip_header(trip, &b.h);
  flashlog_read(trip, from, collect, &b, nullptr);
  if (!b.n) {
    cJSON_Delete(o);
    return;
  }
  cJSON_AddNumberToObject(o, "from", from);
  cJSON_AddNumberToObject(o, "to", b.last);
  cJSON_AddBoolToObject(o, "last", b.last >= last);
  char *s = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  if (!s) return;
  const int id = esp_mqtt_client_publish(g_client, t_rec, s, 0, 1, 0);
  free(s);
  if (id < 0) return;
  xSemaphoreTake(g_mx, portMAX_DELAY);
  g_flight = {true, trip, from, b.last, now_ms()};
  g_batches++;
  xSemaphoreGive(g_mx);
}

void publish_status(void) {
  char *st = rpc_handle("{\"id\":1,\"cmd\":\"GET_STATUS\"}", 27, nullptr);
  esp_mqtt_client_publish(g_client, t_status, st, 0, 0, 1);
  free(st);
}

// The settings document, applied once per rev: a retained message is seen
// at every connection, and only a newer rev is news.
void apply_cfg_doc(void) {
  portENTER_CRITICAL(&g_cfg_mux);
  char *d = g_cfg_doc;
  g_cfg_doc = nullptr;
  portEXIT_CRITICAL(&g_cfg_mux);
  if (!d) return;
  cJSON *doc = cJSON_Parse(d);
  free(d);
  const cJSON *jr = doc ? cJSON_GetObjectItemCaseSensitive(doc, "rev") : nullptr;
  // {"factory":true,...}: the line's rack, counted apart (frev).
  const bool fac = doc && cJSON_IsTrue(cJSON_GetObjectItemCaseSensitive(doc, "factory"));
  cJSON *rep = cJSON_CreateObject();
  if (!cJSON_IsNumber(jr) || jr->valuedouble < 1) {
    if (doc) {   // an empty retained message clears the topic: no news
      cJSON_AddNullToObject(rep, "rev");
      cJSON_AddStringToObject(rep, "state", "refused");
      cJSON_AddStringToObject(rep, "why", "needs rev, a whole number from 1, higher each time");
      cfg_report(rep);
    }
  } else if (fac && !factory_docs_ok()) {
    // A shipped box takes the line's documents no more: a retained one the
    // station forgot to clear, or anyone with the shared login, would
    // otherwise skip the server's revision order. (The hand-over's come
    // just after FACTORY_DONE: factory.h.)
    cJSON_AddNumberToObject(rep, "rev", jr->valuedouble);
    cJSON_AddTrueToObject(rep, "factory");
    cJSON_AddStringToObject(rep, "state", "refused");
    cJSON_AddStringToObject(rep, "why", "factory mode is off");
    cfg_report(rep);
  } else if ((uint32_t)jr->valuedouble <= (fac ? cfg_frev() : cfg_rev())) {
    // Seen before: nothing to do, nothing to say.
  } else {
    const uint32_t rev = (uint32_t)jr->valuedouble;
    cJSON_AddNumberToObject(rep, "rev", rev);
    if (fac) cJSON_AddTrueToObject(rep, "factory");
    const bool all = settings_apply(doc, rep);
    cJSON_AddStringToObject(rep, "state", all ? "ok" : "partial");
    cfg_set_rev(rev, fac ? "frev" : "rev");
    printf("[config] rev %lu from the %s\n", (unsigned long)rev, fac ? "factory line" : "server");
    cfg_report(rep);
  }
  cJSON_Delete(rep);
  cJSON_Delete(doc);
}

void publish_cfg(void) {
  // A new broker set just now drops the client: the report waits for it.
  if (g_cfg_serial == g_cfg_sent || !g_client || !g_mqtt) return;
  nvs_handle_t h;
  char s[1024];
  size_t n = sizeof(s);
  bool have = false;
  if (nvs_open("cfgdoc", NVS_READONLY, &h) == ESP_OK) {
    have = nvs_get_str(h, "report", s, &n) == ESP_OK;
    nvs_close(h);
  }
  if (!have) {
    g_cfg_sent = g_cfg_serial;
    return;
  }
  if (esp_mqtt_client_publish(g_client, t_cfg_state, s, 0, 1, 1) < 0) return;
  g_cfg_sent = g_cfg_serial;
  cfg_put("report", nullptr);
}

// What the app sees in its SETTINGS event, network included (no
// passwords), with the time it was taken.
void publish_settings(void) {
  if (!g_client || !g_mqtt) return;
  const uint32_t gen = settings_gen();
  if (g_settings_any && gen == g_settings_sent) return;
  cJSON *o = cJSON_CreateObject();
  settings_snapshot(o, true);
  TimeStamp t;
  time_now(&t);
  if (t.quality != TimeSource::None) cJSON_AddNumberToObject(o, "utc", (double)(t.utc_ms / 1000));
  else cJSON_AddNullToObject(o, "utc");
  char *s = cJSON_PrintUnformatted(o);
  cJSON_Delete(o);
  if (!s) return;
  const int id = esp_mqtt_client_publish(g_client, t_settings, s, 0, 1, 1);
  free(s);
  if (id < 0) return;
  g_settings_sent = gen;
  g_settings_any = true;
  printf("[uplink] settings sent (change %lu)\n", (unsigned long)gen);
}

// The OTA module's latest word, once each, retained.
uint32_t g_ota_sent = 0;
void publish_ota(void) {
  if (!g_client || !g_mqtt) return;
  char s[200];
  uint32_t serial;
  if (!ota_outbox(s, sizeof(s), &serial) || serial == g_ota_sent) return;
  if (esp_mqtt_client_publish(g_client, t_ota, s, 0, 1, 1) < 0) return;
  g_ota_sent = serial;
  ota_outbox_sent(serial);
}

void stop_client(void) {
  if (!g_client) return;
  esp_mqtt_client_stop(g_client);
  esp_mqtt_client_destroy(g_client);
  g_client = nullptr;
  g_mqtt = false;
  g_started = false;
  g_settings_any = false;
  xSemaphoreTake(g_mx, portMAX_DELAY);
  g_flight.on = false;
  xSemaphoreGive(g_mx);
}

uint32_t pending(void) {
  UplinkStatus us;
  uplink_status(&us);
  return us.records_pending;
}

// ---- around a trip (decided 2026-12-16) ----------------------------------
//
// While a trip runs the radio stays off: no sessions, not on USB power
// either. When it ends, Wi-Fi gets AFTER_FIND_MS to reach the internet:
// every known network in range in turn, and one that lets the box on but
// not out (neither the broker nor the update server answers within
// INET_WAIT_MS) is left for the next. Through the first that works the
// box sends what it can, asks the update server for a newer image (ota.h)
// and, on battery, goes off once that is done -- 30 s at the most after
// the last of it. On USB power it stays connected as before.
const uint32_t AFTER_FIND_MS = 5 * 60000;
const uint32_t INET_WAIT_MS = 20000;
const uint32_t IDLE_OFF_MS = 30000;

struct After {
  bool on;
  uint32_t at;              // the trip ended
  uint32_t ip_at;           // this network gave an address; 0: none yet
  uint32_t inet_at;         // the internet answered through it; 0: not yet
  bool asked;               // the version check asked on this network
};
After g_after = {};
bool g_quiet = false;       // the trip's radio silence is in force

bool check_settled(void) {
  const OtaCheck c = ota_check_state();
  return c != OtaCheck::Asked && c != OtaCheck::Idle;
}

// The network now: is the internet reachable through it? Moves on to the
// next network when it is not.
bool after_net(uint32_t t) {
  NetStatus ns;
  net_status(&ns);
  if (!ns.connected) {
    g_after.ip_at = 0;
    g_after.inet_at = 0;
    g_after.asked = false;
    return false;
  }
  if (!g_after.ip_at) g_after.ip_at = t ? t : 1;
  if (!g_started && g_host[0]) start_client();   // the broker is one way to tell
  if (!g_after.asked) {
    ota_check_now();          // also the test of the way out, if there is a URL
    g_after.asked = true;
  }
  if (g_after.inet_at) return true;
  if (g_mqtt || ota_check_state() == OtaCheck::Online) {
    g_after.inet_at = t ? t : 1;
    net_internet_ok();
    printf("[uplink] after the trip: online through %s (%s)\n", ns.ssid,
           g_mqtt ? "the broker answered" : "the update server answered");
    return true;
  }
  if (t - g_after.ip_at >= INET_WAIT_MS) {
    printf("[uplink] after the trip: %s gives no internet in %lu s; the next network\n", ns.ssid,
           (unsigned long)(INET_WAIT_MS / 1000));
    stop_client();
    net_skip_current();
    g_after.ip_at = 0;
    g_after.asked = false;
  }
  return false;
}

void quiet_for_trip(void);

// ---- on battery: one session, then the radio off -----------------------

struct Session {
  bool on;
  uint32_t at;
  bool reached;             // the broker answered
  bool status_sent;
  uint32_t acks_before;     // g_acks when it began
  uint32_t mqtt_at;         // when the broker answered; 0: not yet
  bool wifi;                // got onto Wi-Fi
};
Session g_ses = {};

void end_session(bool all_sent) {
  if (g_mqtt) {
    // Said in words, so the server need not wait for the last will: the
    // box is asleep, not lost.
    esp_mqtt_client_publish(g_client, t_online, "0", 1, 1, 1);
    vTaskDelay(pdMS_TO_TICKS(150));
  }
  stop_client();
  net_want(false);
  set_link(g_ses.reached ? LINK_ONLINE : g_ses.wifi ? LINK_WIFI_ONLY : LINK_OFFLINE);
  const uint32_t t = now_ms();
  g_plan.sessions++;
  // A session that got the server to confirm something -- or had nothing
  // left to confirm -- is a success. One that reached the broker and
  // heard nothing back is not: a server that is not answering costs a
  // whole session of radio every period, so it backs off like a network
  // that is not there. The records are safe in flash either way.
  const bool ok = g_ses.reached && (all_sent || g_acks != g_ses.acks_before);
  g_plan.last_ok = g_ses.reached;
  g_plan.misses = ok ? 0 : (uint8_t)(g_plan.misses < 8 ? g_plan.misses + 1 : 8);
  uint64_t wait = (uint64_t)config().upload_period_s * 1000;
  if (g_plan.misses) wait <<= g_plan.misses;
  if (wait > SESSION_BACKOFF_MAX_MS) wait = SESSION_BACKOFF_MAX_MS;
  g_plan.next_at = t + (uint32_t)wait;
  if (!g_plan.next_at) g_plan.next_at = 1;
  g_plan.checkin_at = t + UPLINK_CHECKIN_MS;
  if (!g_plan.checkin_at) g_plan.checkin_at = 1;
  printf("[uplink] session over after %lu ms: %s; next in %lu s\n",
         (unsigned long)(t - g_ses.at),
         !g_ses.reached ? "broker not reached" : all_sent ? "everything acknowledged"
                                                          : "server has not acknowledged",
         (unsigned long)(wait / 1000));
  g_ses = {};
  g_after.on = false;
  pm_hold(Hold::Uplink, false);
  pm_no_light_sleep(false);
}

void battery_pass(void) {
  const uint32_t t = now_ms();
  if (!g_ses.on) {
    // After this wake's sample, so the record just written goes now and
    // not one period later. Ten seconds at most: a trip task that never
    // reports must not stop the upload.
    if (!pm_is_done(Duty::Trip) && esp_timer_get_time() < 10000000) return;
    const bool can = g_host[0] && net_configured();
    const uint32_t n = can ? pending() : 0;
    // Records waiting, on their schedule (which backs off); a check-in now
    // and then with nothing to send, so a status and a firmware message
    // still reach a box that is not on a trip; and at once for a new image
    // that has to reach the broker to be kept.
    TripStatus ts;
    trip_status(&ts);
    // Rows of finished trips, and while a trip runs its status, on the
    // upload schedule (which backs off when nobody answers).
    // (A running trip never gets here: quiet_for_trip.)
    const bool sched = n && (!g_plan.next_at || (int32_t)(t - g_plan.next_at) >= 0);
    const bool records = can && sched;
    const bool checkin = can && (!g_plan.checkin_at || (int32_t)(t - g_plan.checkin_at) >= 0);
    const bool urgent = can && ota_needs_broker();
    const bool after = g_after.on && net_configured();
    if (!records && !checkin && !urgent && !after) {
      g_after.on = false;
      stop_client();          // left over from USB power
      if (!debug_on()) net_want(false);
      uint32_t at = n ? g_plan.next_at : 0;
      if (can && (!at || (int32_t)(g_plan.checkin_at - at) < 0)) at = g_plan.checkin_at;
      pm_next(Duty::Uplink, at);
      pm_done(Duty::Uplink);
      return;
    }
    g_ses = {true, t, false, false, g_acks, 0, false};
    // A batch left in flight from USB power is not this session's: without
    // this, the first look saw it overdue and ended the session at once,
    // counted as a server that does not answer.
    xSemaphoreTake(g_mx, portMAX_DELAY);
    g_flight.on = false;
    xSemaphoreGive(g_mx);
    pm_hold(Hold::Uplink, true);
    pm_no_light_sleep(true);    // Wi-Fi and the broker, without naps in between
    net_want(true);
    printf("[uplink] session: %lu rows waiting%s\n", (unsigned long)n,
           after ? " (the trip ended: up to 5 min to find the internet)"
           : urgent ? ", a new image to confirm"
           : !records ? " (check-in)" : "");
  }

  // After a trip: networks in turn until one reaches the internet, then the
  // version check before the radio may go off.
  bool after_done = true;
  if (g_after.on) {
    const bool inet = after_net(t);
    if (!inet) {
      if (ota_busy()) return;
      if (t - g_after.at >= AFTER_FIND_MS) {
        printf("[uplink] after the trip: no internet in %lu min\n", (unsigned long)(AFTER_FIND_MS / 60000));
        end_session(false);
      }
      return;
    }
    after_done = check_settled();
    // The broker out of reach though the internet is not: nothing more to
    // do here once the check is in.
    if (!g_mqtt && after_done && !ota_busy() && t - g_after.inet_at >= IDLE_OFF_MS) {
      end_session(false);
      return;
    }
  }

  NetStatus ns;
  net_status(&ns);
  if (ns.connected) g_ses.wifi = true;
  if (!g_started && ns.connected) start_client();
  if (g_mqtt) {
    g_ses.reached = true;
    if (!g_ses.mqtt_at) g_ses.mqtt_at = t ? t : 1;
    if (!g_ses.status_sent) {
      publish_status();
      g_ses.status_sent = true;
    }
    publish_ota();
    apply_cfg_doc();
    publish_cfg();
    publish_settings();
    // A download needs the radio; the OTA module has its own time limits.
    if (ota_busy()) return;
    xSemaphoreTake(g_mx, portMAX_DELAY);
    const Flight f = g_flight;
    xSemaphoreGive(g_mx);
    if (f.on && t - f.sent_at >= SESSION_ACK_MS) {
      end_session(false);
      return;
    }
    if (!f.on) {
      if (!pending()) {
        if (t - g_ses.mqtt_at < SESSION_SETTLE_MS || !after_done) return;
        end_session(true);
        return;
      }
      send_batch();
    }
  }
  if (ota_busy()) return;
  if (t - g_ses.at >= (g_after.on ? AFTER_FIND_MS : SESSION_MAX_MS)) end_session(false);
}

// The trip has started: off the broker and off the air at once, for as
// long as it runs (on USB power too). A last status first if the broker
// is there this instant, so the server knows why the box went quiet.
void quiet_for_trip(void) {
  if (!g_quiet) {
    g_quiet = true;
    if (g_mqtt) {
      publish_status();
      esp_mqtt_client_publish(g_client, t_online, "0", 1, 1, 1);
      vTaskDelay(pdMS_TO_TICKS(150));
    }
    printf("[uplink] trip running: Wi-Fi off until it ends\n");
  }
  g_after.on = false;
  if (g_ses.on) {
    g_ses = {};
    pm_hold(Hold::Uplink, false);
    pm_no_light_sleep(false);
  }
  stop_client();
  if (!debug_on()) net_want(false);     // the debug stream is a bench's choice
  set_link(LINK_OFFLINE);
  pm_next(Duty::Uplink, 0);
  pm_done(Duty::Uplink);
}

volatile uint32_t g_passes = 0;

void task(void *) {
  TripStatus prev = {};
  uint32_t status_at = 0;
  for (;;) {
    g_passes = g_passes + 1;
    // Quick while this wake is still deciding: the chip waits on it.
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(g_ses.on || !pm_is_done(Duty::Uplink) ? 100 : 1000));
    if (!config().uplink_en) {
      // Switched off at the console (bench, 2026-10-14): off the broker, and nothing waits on us.
      if (g_ses.on) {
        g_ses = {};
        pm_hold(Hold::Uplink, false);
        pm_no_light_sleep(false);
      }
      if (g_mqtt) {
        esp_mqtt_client_publish(g_client, t_online, "0", 1, 1, 1);   // said in words: not a lost box
        vTaskDelay(pdMS_TO_TICKS(150));
      }
      stop_client();
      if (!pm_external_power()) net_want(false);
      pm_next(Duty::Uplink, 0);
      pm_done(Duty::Uplink);
      continue;
    }
    {
      TripStatus ts;
      trip_status(&ts);
      if (ts.active) {
        quiet_for_trip();
        continue;
      }
      if (g_quiet) {          // it just ended
        g_quiet = false;
        g_after = {true, now_ms() ? now_ms() : 1, 0, 0, false};
        printf("[uplink] trip over: Wi-Fi on, up to %lu min to reach the internet\n",
               (unsigned long)(AFTER_FIND_MS / 60000));
      }
    }
    if (!pm_external_power()) {
      battery_pass();
      continue;
    }
    // On USB power: always connected; nothing here keeps the chip up.
    if (g_ses.on) {
      g_ses = {};
      pm_hold(Hold::Uplink, false);
      pm_no_light_sleep(false);
    }
    net_want(true);
    pm_next(Duty::Uplink, 0);
    pm_done(Duty::Uplink);
    NetStatus ns;
    net_status(&ns);
    if (!g_started && g_host[0] && ns.connected) start_client();
    if (g_after.on) {
      // Connected all along on USB; after a trip still the round of networks
      // for one that reaches the internet, and the version check.
      const uint32_t t = now_ms();
      const bool inet = after_net(t);
      if ((inet && check_settled()) || t - g_after.at >= AFTER_FIND_MS) g_after.on = false;
    }
    set_link(g_mqtt ? LINK_ONLINE : ns.connected ? LINK_WIFI_ONLY : LINK_OFFLINE);
      if (!g_mqtt) continue;
    publish_ota();
    apply_cfg_doc();
    publish_cfg();
    publish_settings();
    if (debug_state_serial() != g_dbg_sent) {
      char st[256];
      debug_state_json(st, sizeof(st));
      if (esp_mqtt_client_publish(g_client, t_dbg_state, st, 0, 1, 1) >= 0) g_dbg_sent = debug_state_serial();
    }

    // Status on change, and every five minutes regardless.
    TripStatus s;
    trip_status(&s);
    const uint32_t every = factory_mode() ? 30000 : 300000;   // the rack wants to see it soon
    if (g_status_now || !status_at || now_ms() - status_at > every ||
        s.active != prev.active || s.alarms_active != prev.alarms_active ||
        s.samples != prev.samples) {
      g_status_now = false;
      publish_status();
      status_at = now_ms();
      prev = s;
    }

    xSemaphoreTake(g_mx, portMAX_DELAY);
    const bool waiting = g_flight.on && now_ms() - g_flight.sent_at < g_ack_wait;
    if (g_flight.on && !waiting) {
      // No answer. Send it again, but wait twice as long next time, up to
      // five minutes: a server that is not answering at all should not
      // cost the battery a batch every fifteen seconds.
      if (g_ack_wait < UPLINK_ACK_WAIT_MAX_MS) g_ack_wait *= 2;
      printf("[uplink] no ACK for trip %lu %lu..%lu; again, then wait %lu s\n",
             (unsigned long)g_flight.trip, (unsigned long)g_flight.from,
             (unsigned long)g_flight.to, (unsigned long)(g_ack_wait / 1000));
      g_flight.on = false;
    }
    xSemaphoreGive(g_mx);
    if (!waiting) send_batch();
  }
}

void rpc_task(void *) {
  for (;;) {
    RpcReq q = {};
    if (xQueueReceive(g_rpc_q, &q, portMAX_DELAY) != pdTRUE || !q.req) continue;
    // Authorized only in factory mode: one broker login is shared by every
    // box, so outside the line the channel reads and never writes. The same
    // for the debug broker's, whose login is this one's.
    RpcSession sess = {};
    sess.authorized = factory_mode();
    char *resp = rpc_handle(q.req, strlen(q.req), &sess);
    free(q.req);
    if (q.debug) debug_reply(resp);
    else if (g_client && g_mqtt) esp_mqtt_client_publish(g_client, t_rpc_reply, resp, 0, 1, 0);
    free(resp);
  }
}

}  // namespace

void uplink_start(const char *sn) {
  snprintf(g_sn, sizeof(g_sn), "%s", sn ? sn : "MCOLD");
  snprintf(t_rec, sizeof(t_rec), TOPIC_PUB "%s/rec", g_sn);
  snprintf(t_ack, sizeof(t_ack), TOPIC_SUB "%s/ack", g_sn);
  snprintf(t_status, sizeof(t_status), TOPIC_PUB "%s/status", g_sn);
  snprintf(t_online, sizeof(t_online), TOPIC_PUB "%s/online", g_sn);
  snprintf(t_fw, sizeof(t_fw), TOPIC_SUB "%s/firmware", g_sn);
  snprintf(t_ota, sizeof(t_ota), TOPIC_PUB "%s/ota/state", g_sn);
  snprintf(t_cfg, sizeof(t_cfg), TOPIC_SUB "%s/config", g_sn);
  snprintf(t_cfg_state, sizeof(t_cfg_state), TOPIC_PUB "%s/config/state", g_sn);
  snprintf(t_settings, sizeof(t_settings), TOPIC_PUB "%s/settings", g_sn);
  snprintf(t_rpc, sizeof(t_rpc), TOPIC_SUB "%s/rpc", g_sn);
  snprintf(t_rpc_reply, sizeof(t_rpc_reply), TOPIC_PUB "%s/rpc/reply", g_sn);
  snprintf(t_dbg_ctl, sizeof(t_dbg_ctl), TOPIC_SUB "%s/debug/ctl", g_sn);
  snprintf(t_dbg_state, sizeof(t_dbg_state), TOPIC_PUB "%s/debug/state", g_sn);
  {
    // A report not yet sent before the reset goes out at the next connection.
    nvs_handle_t h;
    size_t n = 0;
    if (nvs_open("cfgdoc", NVS_READONLY, &h) == ESP_OK) {
      if (nvs_get_str(h, "report", nullptr, &n) == ESP_OK && n > 1) g_cfg_serial = 1;
      nvs_close(h);
    }
  }
  g_mx = xSemaphoreCreateMutex();
  load();
  if (!pm_warm() || g_plan.magic != PLAN_MAGIC) g_plan = {PLAN_MAGIC, 0, 0, false, 0, 0, 0, LINK_OFFLINE};
  xTaskCreatePinnedToCore(task, "uplink", 6144, nullptr, 2, &g_task, 0);
  g_rpc_q = xQueueCreate(4, sizeof(RpcReq));
  xTaskCreatePinnedToCore(rpc_task, "mqtt_rpc", 6144, nullptr, 2, nullptr, 0);
}

bool uplink_set_server(const char *host, uint16_t port, const char *user,
                       const char *pass) {
  if (!host || !*host || strlen(host) >= sizeof(g_host) || !port ||
      (user && strlen(user) >= sizeof(g_user)) || (pass && strlen(pass) >= sizeof(g_pass))) {
    return false;
  }
  nvs_handle_t h;
  if (nvs_open("mqtt", NVS_READWRITE, &h) != ESP_OK) return false;
  const bool ok = nvs_set_str(h, "host", host) == ESP_OK &&
                  nvs_set_u16(h, "port", port) == ESP_OK &&
                  nvs_set_str(h, "user", user ? user : "") == ESP_OK &&
                  nvs_set_str(h, "pass", pass ? pass : "") == ESP_OK &&
                  nvs_commit(h) == ESP_OK;
  nvs_close(h);
  if (!ok) return false;
  if (g_client) {               // reconnect with the new settings
    esp_mqtt_client_stop(g_client);
    esp_mqtt_client_destroy(g_client);
    g_client = nullptr;
    g_mqtt = false;
    g_started = false;
  }
  load();
  if (g_task) xTaskNotifyGive(g_task);
  return true;
}

bool uplink_configured(void) { return g_host[0] != 0; }
bool uplink_connected(void) { return g_mqtt; }

bool uplink_rpc_submit(char *req, bool debug) {
  const RpcReq q = {req, debug};
  if (req && g_rpc_q && xQueueSend(g_rpc_q, &q, 0) == pdTRUE) return true;
  free(req);
  return false;
}

void uplink_login(uint16_t *port, char *user, size_t un, char *pass, size_t pn) {
  if (port) *port = g_port;
  if (user && un) snprintf(user, un, "%s", g_user);
  if (pass && pn) snprintf(pass, pn, "%s", g_pass);
}


uint32_t uplink_acked(uint32_t trip) { return ack_get(trip); }

bool uplink_mark_delivered(uint32_t trip, uint32_t *last_seq) {
  uint32_t last;
  if (!flashlog_last_seq(trip, &last)) return false;
  xSemaphoreTake(g_mx, portMAX_DELAY);
  if (last + 1 > ack_get(trip)) ack_put(trip, last + 1);
  if (g_flight.on && g_flight.trip == trip) g_flight.on = false;
  xSemaphoreGive(g_mx);
  if (last_seq) *last_seq = last;
  printf("[uplink] trip %08lX delivered by the app: not uploaded\n", (unsigned long)trip);
  return true;
}

bool uplink_fully_acked(uint32_t trip) {
  uint32_t last;
  if (!flashlog_last_seq(trip, &last)) return true;   // nothing left to send
  return ack_get(trip) > last;
}

void uplink_forget(uint32_t trip) {
  nvs_handle_t h;
  char k[12];
  ack_key(trip, k);
  if (nvs_open("ack", NVS_READWRITE, &h) == ESP_OK) {
    nvs_erase_key(h, k);
    nvs_commit(h);
    nvs_close(h);
  }
}

void uplink_kick(void) {
  if (g_task) xTaskNotifyGive(g_task);
}

void uplink_status(UplinkStatus *out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  out->configured = g_host[0] != 0;
  out->connected = g_mqtt;
  snprintf(out->host, sizeof(out->host), "%s", g_host);
  out->port = g_port;
  out->batches_sent = g_batches;
  out->acks = g_acks;
  out->acks_rejected = g_rejected;
  out->last_ack_ms = g_last_ack;
  out->sessions = g_plan.sessions;
  out->last_session_ok = g_plan.last_ok;
  out->next_session_ms = g_plan.next_at;
  uint32_t trips[64];
  const int n = flashlog_trips(trips, 64);
  TripStatus s;
  trip_status(&s);
  for (int i = 0; i < n && i < 64; i++) {
    uint32_t last;
    if (trips[i] > TRIP_ID_REAL_MAX || !flashlog_last_seq(trips[i], &last)) continue;
    if (s.active && trips[i] == s.id) continue;     // sent once it has ended
    const uint32_t a = ack_get(trips[i]);
    if (last + 1 > a) out->records_pending += last + 1 - a;
  }
}

void uplink_inject_ack(const char *json) { on_ack(json, (int)strlen(json)); }

uint32_t uplink_passes(void) { return g_passes; }

void uplink_inject_config(const char *json) {
  char *d = strdup(json);
  if (!d) return;
  portENTER_CRITICAL(&g_cfg_mux);
  char *old = g_cfg_doc;
  g_cfg_doc = d;
  portEXIT_CRITICAL(&g_cfg_mux);
  free(old);
  // Applied by the uplink task's next pass, as one from the broker would be
  // (it needs the broker up, as the report goes out on it).
  if (g_task) xTaskNotifyGive(g_task);
}
