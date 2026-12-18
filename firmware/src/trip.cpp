#include "trip.h"

#include <esp_app_desc.h>
#include <esp_attr.h>
#include <esp_random.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <math.h>
#include <nvs.h>
#include <stdio.h>
#include <string.h>

#include "board.h"
#include "config.h"
#include "features.h"
#include "flashlog.h"
#include "gnss.h"
#include "health.h"
#include "logrow.h"
#include "pm.h"
#include "record.h"
#include "timekeep.h"

void commit_held(void);

namespace {

const char *NS = "trip";

SemaphoreHandle_t g_mx = nullptr;
char g_sn[SN_LEN] = "";

// ---- trip state ------------------------------------------------------

bool g_active = false;
uint32_t g_id = 0;
uint32_t g_last_id = 0;
TripParams g_p = {};

// Running totals. Rebuilt from the log on resume, so they are never the
// only copy of anything.
struct Totals {
  uint32_t samples;
  bool have_temp;
  int16_t min_c100, max_c100;
  uint16_t alarms_raised;
  uint32_t motion;
  uint8_t last_alarm;       // Alarm, 0xFF none
  uint32_t last_alarm_utc;
};

uint8_t alarm_of(uint8_t ev) {
  switch (ev) {
    case RE_ALARM_HIGH:  return AL_TEMP_HIGH;
    case RE_ALARM_LOW:   return AL_TEMP_LOW;
    case RE_ALARM_PROBE: return AL_PROBE;
    case RE_BATTERY_LOW: return AL_BATTERY;
  }
  return 0xFF;
}
Totals g_t = {};

// Latest inputs.
TempStatus g_temp_st = TempStatus::NoData;
float g_temp_c = 0;
uint32_t g_temp_at = 0;
bool g_temp_this_wake = false;       // a reading since this boot or wake
uint32_t g_probe_bad_since = 0;      // 0: probe fine (or never seen bad)
bool g_probe_fault_logged = false;
PowerStatus g_pwr = {};
bool g_have_pwr = false;
uint16_t g_motion_since_row = 0;     // the motion column: since the previous row
int8_t g_usb = -1;                   // external power at the last look; -1 unknown
uint8_t g_link = LINK_OFFLINE;       // the internet column (uplink says)

// Alarm engine.
uint16_t g_alarms = 0;
bool g_acked = false;
uint32_t g_high_since = 0, g_low_since = 0;
uint32_t g_lost_trips = 0;

// Who the latest trip is, to the outside (decided 2026-10-07): a UUID the
// box makes at the start, the local date and the day's running number.
// Held in RAM for the active trip, or the last one; the log's own key (a
// counter) stays inside the box.
RowHeader g_hdr = {};

// The inputs above, carried through deep sleep. The totals and the alarm
// state come back from the log on every boot, sleep or not; these are the
// things the log does not hold -- how long the probe has been above the
// line, motion since the last sample -- and losing them every five
// minutes would mean a dwell time longer than the sample period could
// never raise its alarm.
struct Kept {
  uint32_t magic;
  uint32_t id;
  TempStatus temp_st;
  float temp_c;
  uint32_t temp_at, probe_bad_since;
  bool probe_fault_logged;
  uint16_t motion_since_row;
  int8_t usb;
  uint8_t link;
  uint32_t high_since, low_since;
};
const uint32_t KEPT_MAGIC = 0x54524B32;   // "TRK2"
RTC_DATA_ATTR Kept g_kept;

// Interval clock: runs through deep sleep, so the times above stay
// meaningful across one.
uint32_t now_ms(void) { return mono_ms(); }

struct Lock {
  Lock() { xSemaphoreTake(g_mx, portMAX_DELAY); }
  ~Lock() { xSemaphoreGive(g_mx); }
};

// ---- NVS: only the two facts needed to find the trip again -----------

uint32_t nvs_u32(const char *k, uint32_t def) {
  nvs_handle_t h;
  uint32_t v = def;
  if (nvs_open(NS, NVS_READONLY, &h) == ESP_OK) {
    nvs_get_u32(h, k, &v);
    nvs_close(h);
  }
  return v;
}

bool nvs_put(const char *k, uint32_t v) {
  nvs_handle_t h;
  if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return false;
  const bool ok = nvs_set_u32(h, k, v) == ESP_OK && nvs_commit(h) == ESP_OK;
  nvs_close(h);
  return ok;
}

// ---- who a trip is ---------------------------------------------------

bool hdr_visit(const LogRecord &r, void *ctx) {
  LogRow row;
  RowHeader t = {};
  if (row_decode(r.type, r.payload, r.len, &row, &t, nullptr) && t.valid) {
    *(RowHeader *)ctx = t;
  }
  return false;     // the first record is the header
}

// The local date as YYYYMMDD; 0 when the time is not known.
uint32_t today_ymd(void) {
  TimeStamp ts;
  time_now(&ts);
  if (ts.quality == TimeSource::None) return 0;
  const time_t local = (time_t)(ts.utc_ms / 1000) + config().tz_offset_min * 60;
  struct tm tm;
  gmtime_r(&local, &tm);
  return (uint32_t)(tm.tm_year + 1900) * 10000 + (uint32_t)(tm.tm_mon + 1) * 100 +
         (uint32_t)tm.tm_mday;
}

// ---- writing records -------------------------------------------------

float calibrated(float c);

// The state of the box now, as a row: every row -- a sample or an event
// -- carries it, so each one reads on its own (decided 2026-10-05).
// Takes the motion count with it.
// The phone's position from START_TRIP, through deep sleep (not a reset).
struct AppPos {
  uint32_t magic;
  uint32_t trip;
  uint32_t at;          // mono_ms()
  int32_t lat_e7, lon_e7;
};
const uint32_t APP_POS_MAGIC = 0x41505031;   // "APP1"
RTC_DATA_ATTR AppPos g_app;

// The trip being written (its header too, before g_active is set).
bool app_pos_on(void) { return g_app.magic == APP_POS_MAGIC && g_app.trip == g_id; }

// The position columns: the newest fix there is.
// Every row complete (decided 2026-12-18): the last battery percent and
// position a row of this trip carried stand in when a row has none of its
// own -- an event at a wake before the gauge was read, rows after a reset
// (the fix and the phone's position live in RAM and RTC memory). Kept
// through deep sleep; after a reset, from the trip's last rows.
struct Fallback {
  uint32_t magic;
  uint32_t trip;
  uint8_t batt;             // 0xFF: none yet
  bool pos;
  int32_t lat_e7, lon_e7;
};
const uint32_t FALLBACK_MAGIC = 0x46424B31;   // "FBK1"
RTC_DATA_ATTR Fallback g_fb;

bool fb_on(void) { return g_fb.magic == FALLBACK_MAGIC && g_fb.trip == g_id; }

void fb_learn(const LogRow &r) {
  if (!fb_on()) g_fb = {FALLBACK_MAGIC, g_id, 0xFF, false, 0, 0};
  if (r.battery != 0xFF) g_fb.batt = r.battery;
  if (r.gnss != GNSS_NONE) {
    g_fb.pos = true;
    g_fb.lat_e7 = r.lat_e7;
    g_fb.lon_e7 = r.lon_e7;
  }
}

// A temperature reading this old still stands for a row with none newer
// (an event at a wake, before the sensor pass): the box samples every
// few minutes, and the probe has not reported a fault.
const uint32_t TEMP_STAND_IN_MS = 10 * 60000;

void set_gnss(LogRow *r, uint32_t t) {
  // The phone's position, until GNSS has one newer.
  if (app_pos_on()) {
    GnssFix g;
    const bool newer = gnss_last_fix(&g) && g.at_ms && (int32_t)(g.at_ms - g_app.at) > 0;
    if (!newer) {
      r->gnss = t - g_app.at <= (uint32_t)config().sample_period_s * 1000 ? GNSS_APP : GNSS_LAST;
      r->lat_e7 = g_app.lat_e7;
      r->lon_e7 = g_app.lon_e7;
      return;
    }
  }
  // gnss_last_fix() is true once there has been a fix; its `valid` is the
  // latest sentence's, false as soon as the sky is lost, while the
  // position and at_ms stay those of the last real fix. Requiring `valid`
  // here gave null indoors right after a fix (box 002, 2026-10-05): the
  // last known position goes in, marked "last".
  GnssFix f;
  if (gnss_last_fix(&f)) {
    const uint32_t age = f.at_ms ? t - f.at_ms : UINT32_MAX;
    r->gnss = f.valid && age <= (uint32_t)config().sample_period_s * 1000 ? GNSS_FIX : GNSS_LAST;
    r->lat_e7 = (int32_t)llround(f.lat_deg * 1e7);
    r->lon_e7 = (int32_t)llround(f.lon_deg * 1e7);
  }
}

LogRow snapshot(uint8_t event, int32_t detail) {
  LogRow r = {};
  TimeStamp ts;
  time_now(&ts);
  r.utc = ts.quality == TimeSource::None ? 0 : (uint32_t)(ts.utc_ms / 1000);
  r.time_q = (uint8_t)ts.quality;
  r.boot = (uint16_t)ts.boot;
  r.tick_ms = ts.tick_ms;
  r.event = event;
  const uint32_t t = now_ms();
  // A reading more than a minute old is not this row's reading.
  const bool fresh = g_temp_at && t - g_temp_at <= 60000 && g_temp_st == TempStatus::Ok;
  const bool recent = g_temp_at && t - g_temp_at <= TEMP_STAND_IN_MS && g_temp_st == TempStatus::Ok;
  r.temp_c100 = fresh || recent ? (int16_t)lroundf(calibrated(g_temp_c) * 100.0f) : I16_NONE;
  r.alarms = (uint8_t)g_alarms;
  set_gnss(&r, t);
  if (r.gnss == GNSS_NONE && fb_on() && g_fb.pos) {
    r.gnss = GNSS_LAST;
    r.lat_e7 = g_fb.lat_e7;
    r.lon_e7 = g_fb.lon_e7;
  }
  r.motion = g_motion_since_row;
  r.battery = g_have_pwr && g_pwr.cell_valid ? (uint8_t)lroundf(g_pwr.soc_percent) : 0xFF;
  if (r.battery == 0xFF && fb_on()) r.battery = g_fb.batt;
  r.internet = g_link;
  r.detail = detail;
  return r;
}

// Deletes the oldest trip that is not running, to make room. Writes the
// loss into the running trip first: if power fails between the two, the
// log says a trip was lost that is in fact still there, which is the
// safe way round.
// A trip deleted to make room, and the notice that says so.
TripRetention g_ret = {};

struct Loss {
  uint32_t trip;
  uint32_t records;
  bool noted;          // the DATA_LOST row is in the log
  bool lost;           // false: the server had it all, nothing was lost
};

bool write_loss(const Loss &v) {
  uint8_t buf[LOG_PAYLOAD_MAX];
  const LogRow r = snapshot(RE_DATA_LOST, (int32_t)v.trip);
  const size_t n = row_encode(r, nullptr, nullptr, buf, sizeof(buf));
  if (!n || flashlog_append(g_id, REC_ROW, buf, n, nullptr) != LogErr::Ok) return false;
  g_motion_since_row = 0;
  return true;
}

// Deletes the oldest trip that is not this one, to make room.
//
// §9.6 wants the loss written before the data goes, and that is the
// order whenever it is possible: if power fails in between, the log
// claims a loss that did not happen, which is the safe way round. Two
// cases cannot: the log is so full that not even the notice fits, and
// a trip starting, whose header must be its first record. Then the
// notice follows the deletion (`noted` false), and the caller writes it.
bool evict_one(bool notice_first, Loss *out) {
  uint32_t trips[16];
  const int n = flashlog_trips(trips, 16);

  // First, a trip the server already has in full (§9.6 step 1): deleting
  // it gives the space back and loses nothing, so it is no loss event.
  if (g_ret.fully_acked) {
    for (int i = 0; i < n && i < 16; i++) {
      if (trips[i] == g_id || !g_ret.fully_acked(trips[i])) continue;
      if (flashlog_erase_trip(trips[i]) != LogErr::Ok) return false;
      if (g_ret.forget) g_ret.forget(trips[i]);
      printf("[trip] log full: reclaimed trip %08lX, already on the server\n",
             (unsigned long)trips[i]);
      *out = {trips[i], 0, true, false};
      return true;
    }
  }

  // Then the oldest finished trip, whole, as a loss.
  for (int i = 0; i < n && i < 16; i++) {
    if (trips[i] == g_id) continue;
    Loss v = {trips[i], flashlog_read(trips[i], 0, nullptr, nullptr, nullptr),
              false, true};
    if (notice_first) v.noted = write_loss(v);
    if (flashlog_erase_trip(v.trip) != LogErr::Ok) return false;
    if (g_ret.forget) g_ret.forget(v.trip);
    g_lost_trips++;
    nvs_put("lost", g_lost_trips);
    printf("[trip] log full: deleted trip %08lX (%lu records) to make room\n",
           (unsigned long)v.trip, (unsigned long)v.records);
    *out = v;
    return true;
  }
  return false;
}

// ---- room for a new trip (decided 2026-12-17) -------------------------

uint32_t room_need(void) {
  const uint32_t sp = config().sample_period_s ? (uint32_t)config().sample_period_s : 300;
  const uint32_t rows = TRIP_ROOM_DAYS * 86400u / sp;
  uint32_t need = (rows + LOG_SLOTS - 1) / LOG_SLOTS + 1;   // + the last part-filled one
  LogStats s;
  flashlog_stats(&s);
  return need < s.sectors ? need : s.sectors;
}

uint32_t room_free(void) {
  LogStats s;
  flashlog_stats(&s);
  return s.free + s.dirty;
}

bool acked(uint32_t trip) { return g_ret.fully_acked && g_ret.fully_acked(trip); }

// The trip ids present, oldest first, but the running one: every one.
struct Finished {
  TripList all;
  uint32_t *id;
  int n = 0;
  Finished() {
    id = all.id;    // filtered in place
    for (int i = 0; i < all.n; i++) {
      if (g_active && all.id[i] == g_id) continue;
      id[n++] = all.id[i];
    }
  }
};

void plan_room(TripRoom *o) {
  *o = {};
  o->need = room_need();
  o->free = room_free();
  const Finished f;
  const uint32_t *t = f.id;
  const int n = f.n;
  for (int i = 0; i < n; i++) {
    if (acked(t[i])) o->reclaimable += flashlog_trip_sectors(t[i]);
  }
  uint32_t have = o->free + o->reclaimable;
  for (int i = 0; i < n && have < o->need && o->n < 8; i++) {
    if (acked(t[i])) continue;
    o->trips[o->n] = t[i];
    o->rows[o->n] = flashlog_read(t[i], 0, nullptr, nullptr, nullptr);
    have += flashlog_trip_sectors(t[i]);
    o->n++;
  }
  o->enough = have >= o->need;
}

// `starting`: this is the trip's header, which must be record 0.
// A sample waiting for its position (trip_sample).
struct Held {
  bool on;
  uint32_t at;      // mono_ms() it was taken
  LogRow r;
};
Held g_held = {};

// The POWER_ON row of a trip resumed after a reset, taken at boot and
// written once the sensors have reported (the temperature and the gauge
// come a few seconds after the trip resumes), or before any other row.
struct PowerOn {
  bool on;
  LogRow r;
};
PowerOn g_pon = {};
void write_pon(void);

TripErr put(const LogRow &r, const RowHeader *h = nullptr, const RowSummary *sum = nullptr,
            bool starting = false) {
  // Rows stay in the order they were taken: a held sample goes first.
  if (g_held.on) commit_held();
  if (g_pon.on && r.event != RE_POWER_ON) write_pon();
  uint8_t buf[LOG_PAYLOAD_MAX];
  const size_t n = row_encode(r, h, sum, buf, sizeof(buf));
  if (!n) return TripErr::Flash;
  LogErr e = flashlog_append(g_id, REC_ROW, buf, n, nullptr);
  Loss v;
  if (e == LogErr::Full && evict_one(!starting, &v)) {
    e = flashlog_append(g_id, REC_ROW, buf, n, nullptr);
    if (e == LogErr::Ok && v.lost && !v.noted) write_loss(v);
  }
  switch (e) {
    case LogErr::Ok:
      g_motion_since_row = 0;   // counted into this row
      fb_learn(r);
      return TripErr::Ok;
    case LogErr::Full: return TripErr::LogFull;
    default:           return TripErr::Flash;
  }
}

void write_pon(void) {
  if (!g_pon.on) return;
  g_pon.on = false;
  LogRow r = g_pon.r;
  const LogRow now = snapshot(RE_POWER_ON, r.detail);
  if (r.temp_c100 == I16_NONE) r.temp_c100 = now.temp_c100;
  if (r.battery == 0xFF) r.battery = now.battery;
  if (r.gnss == GNSS_NONE && now.gnss != GNSS_NONE) {
    r.gnss = now.gnss;
    r.lat_e7 = now.lat_e7;
    r.lon_e7 = now.lon_e7;
  }
  put(r);
}

// An event row, during a trip.
void event(uint8_t ev, int32_t detail = 0) {
  if (!g_active) return;
  commit_held();          // before this row's snapshot takes the motion count
  put(snapshot(ev, detail));
}

// ---- alarms ----------------------------------------------------------

uint8_t raise_event(uint8_t a) {
  switch (a) {
    case AL_TEMP_HIGH: return RE_ALARM_HIGH;
    case AL_TEMP_LOW:  return RE_ALARM_LOW;
    case AL_PROBE:     return RE_ALARM_PROBE;
    case AL_BATTERY:   return RE_BATTERY_LOW;
  }
  return 0;
}

// `value` goes in the detail column where it says something the row's
// own columns do not (the battery's percent; a temperature is in `temp`).
void raise_alarm(uint8_t a, int16_t value) {
  if (g_alarms & (1u << a)) return;
  const uint8_t ev = raise_event(a);
  if (!ev) return;          // the door alarm: no door on this product
  g_alarms |= (uint16_t)(1u << a);
  g_acked = false;
  g_t.alarms_raised++;
  TimeStamp ts;
  time_now(&ts);
  g_t.last_alarm = a;
  g_t.last_alarm_utc = ts.quality == TimeSource::None ? 0 : (uint32_t)(ts.utc_ms / 1000);
  event(ev, a == AL_BATTERY ? value : 0);
  printf("[trip] ALARM %s\n", alarm_name(a));
}

void clear_alarm(uint8_t a) {
  if (!(g_alarms & (1u << a))) return;
  g_alarms &= (uint16_t)~(1u << a);
  event(RE_ALARM_CLEAR, a);
  printf("[trip] alarm cleared: %s\n", alarm_name(a));
}

float calibrated(float c) {
  const Config &k = config();
  // The factory calibration, then the user's adjustment on top (eTEMP's
  // tempAdj, decided 2026-10-05): the number on the glass and in every row.
  return c * (float)k.cal_gain_ppm / 1e6f + (float)k.cal_offset_c100 / 100.0f +
         (float)k.temp_adj_c100 / 100.0f;
}

void evaluate_temp(float c_cal, uint32_t t) {
  const float c10 = c_cal * 10.0f;
  const int16_t v = (int16_t)lroundf(c10);

  // Above high. Raised only after dwell; cleared only once back below
  // high minus hysteresis, so a reading that hovers on the line does not
  // raise and clear every five seconds.
  if (c10 > g_p.high_c10) {
    if (!g_high_since) g_high_since = t ? t : 1;
    if (t - g_high_since >= (uint32_t)g_p.dwell_s * 1000) raise_alarm(AL_TEMP_HIGH, v);
  } else {
    g_high_since = 0;
    if (c10 <= g_p.high_c10 - g_p.hyst_c10) clear_alarm(AL_TEMP_HIGH);
  }
  if (c10 < g_p.low_c10) {
    if (!g_low_since) g_low_since = t ? t : 1;
    if (t - g_low_since >= (uint32_t)g_p.dwell_s * 1000) raise_alarm(AL_TEMP_LOW, v);
  } else {
    g_low_since = 0;
    if (c10 >= g_p.low_c10 + g_p.hyst_c10) clear_alarm(AL_TEMP_LOW);
  }
}

// ---- rebuilding totals from the log ----------------------------------

struct Rebuild {
  Totals t;
  bool have_header;
  TripParams p;
  uint16_t alarms;     // active at the last row
  bool acked;
  uint8_t batt = 0xFF;   // the last battery and position a row carried
  bool pos = false;
  int32_t lat_e7 = 0, lon_e7 = 0;
};

bool rebuild_visit(const LogRecord &r, void *ctx) {
  Rebuild *b = (Rebuild *)ctx;
  LogRow row;
  RowHeader h;
  if (!row_decode(r.type, r.payload, r.len, &row, &h, nullptr)) return true;
  // Alarm state is replayed, not reset: an alarm that was raised and
  // acknowledged before the reset is still raised and still acknowledged
  // after it. Re-raising it would alert someone a second time for the
  // same excursion and count it twice. Every row carries the active
  // alarms, so the last row says which.
  b->alarms = row.alarms;
  b->t.motion += row.motion;
  if (row.battery != 0xFF) b->batt = row.battery;
  if (row.gnss != GNSS_NONE) {
    b->pos = true;
    b->lat_e7 = row.lat_e7;
    b->lon_e7 = row.lon_e7;
  }
  switch (row.event) {
    case RE_TRIP_START:
      if (h.valid) {
        b->p.low_c10 = h.tempmin_c10;
        b->p.high_c10 = h.tempmax_c10;
        b->p.hyst_c10 = h.hyst_c10;
        b->p.dwell_s = h.dwell_s;
        b->p.door_alarm_s = 0;
        b->have_header = true;
      }
      break;
    case RE_SAMPLE:
      b->t.samples++;
      if (row.temp_c100 != I16_NONE) {
        const int16_t c = row.temp_c100;
        if (!b->t.have_temp || c < b->t.min_c100) b->t.min_c100 = c;
        if (!b->t.have_temp || c > b->t.max_c100) b->t.max_c100 = c;
        b->t.have_temp = true;
      }
      break;
    case RE_ALARM_HIGH:
    case RE_ALARM_LOW:
    case RE_ALARM_PROBE:
    case RE_BATTERY_LOW:
      b->t.alarms_raised++;
      b->t.last_alarm = alarm_of(row.event);
      b->t.last_alarm_utc = row.time_q ? row.utc : 0;
      b->acked = false;
      break;
    case RE_ALARM_ACK:
      b->acked = true;
      break;
  }
  return true;
}

void reset_inputs(void) {
  g_alarms = 0;
  g_acked = false;
  g_high_since = g_low_since = 0;
  g_motion_since_row = 0;
  g_probe_bad_since = 0;
  g_probe_fault_logged = false;
}

// The next trip id: one past both the stored counter and every real trip
// already in the log. The log is the check on the counter -- NVS can be
// erased (config_init does it when NVS is unusable), and a counter that
// restarted at 1 would write into a trip that already exists.
uint32_t next_id(void) {
  uint32_t id = nvs_u32("next_id", 1);
  const TripList trips;
  for (int i = 0; i < trips.n; i++) {
    if (trips.id[i] <= TRIP_ID_REAL_MAX && trips.id[i] >= id) id = trips.id[i] + 1;
  }
  return id ? id : 1;
}

}  // namespace

// ---- public ----------------------------------------------------------

void trip_init(const char *sn) {
  if (!g_mx) g_mx = xSemaphoreCreateMutex();
  Lock l;
  snprintf(g_sn, sizeof(g_sn), "%s", sn ? sn : "");
  g_lost_trips = nvs_u32("lost", 0);
  g_last_id = nvs_u32("last", 0);
  if (g_last_id) flashlog_read(g_last_id, 0, hdr_visit, &g_hdr, nullptr);

  const uint32_t id = nvs_u32("active", 0);
  if (!id) return;

  // A trip was running when the device last went down. Find its header
  // and carry on with it -- never start a new trip in its place (§8).
  Rebuild b = {};
  flashlog_read(id, 0, rebuild_visit, &b, nullptr);
  if (!b.have_header) {
    printf("[trip] trip %08lX was running but its header is gone; not"
           " resuming\n", (unsigned long)id);
    nvs_put("active", 0);
    return;
  }
  g_id = id;
  g_last_id = id;
  g_p = b.p;
  g_t = b.t;
  g_active = true;
  reset_inputs();
  g_alarms = b.alarms;     // after reset_inputs(), which zeroes them
  g_acked = b.acked;
  if (pm_warm() && g_kept.magic == KEPT_MAGIC && g_kept.id == id) {
    // Back from sleep: the same trip carrying on, not a resume. Nothing
    // was missed, so nothing goes in the log.
    g_temp_st = g_kept.temp_st;
    g_temp_c = g_kept.temp_c;
    g_temp_at = g_kept.temp_at;
    g_probe_bad_since = g_kept.probe_bad_since;
    g_probe_fault_logged = g_kept.probe_fault_logged;
    g_motion_since_row = g_kept.motion_since_row;
    g_usb = g_kept.usb;
    g_link = g_kept.link;
    g_high_since = g_kept.high_since;
    g_low_since = g_kept.low_since;
    return;
  }
  g_fb = {FALLBACK_MAGIC, id, b.batt, b.pos, b.lat_e7, b.lon_e7};
  g_pon = {true, snapshot(RE_POWER_ON, (int32_t)esp_reset_reason())};
  printf("[trip] resumed trip %08lX after a reset (%lu samples so far)\n",
         (unsigned long)id, (unsigned long)g_t.samples);
}

void trip_note_power_off(uint16_t cell_mv) {
  if (!g_mx) return;
  Lock l;
  if (!g_active) return;
  event(RE_POWER_OFF, cell_mv);
}

void trip_before_sleep(void) {
  if (!g_mx) return;
  Lock l;
  commit_held();          // RAM does not survive deep sleep
  write_pon();
  g_kept = {KEPT_MAGIC, g_active ? g_id : 0, g_temp_st, g_temp_c, g_temp_at,
            g_probe_bad_since, g_probe_fault_logged, g_motion_since_row, g_usb, g_link,
            g_high_since, g_low_since};
}

uint32_t trip_next_check(void) {
  if (!g_mx) return 0;
  Lock l;
  if (!g_active) return 0;
  // An alarm waiting out its dwell time is due when the dwell ends, not
  // at the next sample: the sample period may be longer than the dwell.
  uint32_t at = 0;
  const uint32_t now = now_ms();
  auto earliest = [&at, now](uint32_t since, uint32_t len) {
    if (!since) return;
    const uint32_t due = since + len;
    // Already past: decided at the next reading, which the sample
    // schedule brings. A dwell that ran out while the probe gives no
    // readings would otherwise stay "due" -- in the past -- and keep the
    // chip awake waiting for a reading that is not coming.
    if ((int32_t)(due - now) <= 0) return;
    if (!at || (int32_t)(due - at) < 0) at = due ? due : 1;
  };
  if (!(g_alarms & (1u << AL_TEMP_HIGH))) earliest(g_high_since, (uint32_t)g_p.dwell_s * 1000);
  if (!(g_alarms & (1u << AL_TEMP_LOW))) earliest(g_low_since, (uint32_t)g_p.dwell_s * 1000);
  if (!(g_alarms & (1u << AL_PROBE))) earliest(g_probe_bad_since, TRIP_PROBE_ALARM_MS);
  return at;
}

TripErr trip_start(const TripParams &p, uint32_t *id_out) {
  if (!g_mx) return TripErr::NoLog;
  Lock l;
  if (g_active) return TripErr::AlreadyActive;
  // Decided 2026-10-03: a trip is not started on a battery that cannot
  // carry it. Measured, on battery: a box on a charger may start one.
  if (g_have_pwr && g_pwr.cell_valid && !g_pwr.power_good &&
      g_pwr.cell_volts * 1000.0f < (float)config().batt_trip_mv) {
    return TripErr::BatteryLow;
  }
  if (p.low_c10 >= p.high_c10 || p.low_c10 < -400 || p.high_c10 > 1000 ||
      p.hyst_c10 > 100 || p.dwell_s > 3600) {
    return TripErr::BadParams;
  }
  LogStats s;
  flashlog_stats(&s);
  if (!s.sectors) return TripErr::NoLog;

  // Room for TRIP_ROOM_DAYS. Trips the server has in full go first, by
  // themselves; trips it has not only when the app says so.
  TripRoom room;
  plan_room(&room);
  Loss lost[8];
  int nlost = 0;
  if (room.free < room.need) {
    if (room.n && !p.delete_oldest) return TripErr::LogFull;
    const Finished f;
    const uint32_t *t = f.id;
    const int n = f.n;
    bool *was_acked = (bool *)calloc(n ? n : 1, sizeof(bool));
    if (!was_acked) return TripErr::Flash;
    struct Free {
      bool *p;
      ~Free() { free(p); }
    } fr = {was_acked};
    for (int i = 0; i < n; i++) was_acked[i] = acked(t[i]);
    for (int i = 0; i < n && room_free() < room.need; i++) {
      if (!was_acked[i]) continue;
      if (flashlog_erase_trip(t[i]) != LogErr::Ok) return TripErr::Flash;
      if (g_ret.forget) g_ret.forget(t[i]);
      printf("[trip] room for a new trip: reclaimed trip %08lX, already on the server\n",
             (unsigned long)t[i]);
    }
    for (int i = 0; p.delete_oldest && i < n && room_free() < room.need; i++) {
      if (was_acked[i]) continue;
      const uint32_t rows = flashlog_read(t[i], 0, nullptr, nullptr, nullptr);
      if (flashlog_erase_trip(t[i]) != LogErr::Ok) return TripErr::Flash;
      if (g_ret.forget) g_ret.forget(t[i]);
      if (nlost < 8) lost[nlost++] = {t[i], rows, false, true};
      g_lost_trips++;
      nvs_put("lost", g_lost_trips);
      printf("[trip] room for a new trip: deleted trip %08lX (%lu records, not on the server)\n",
             (unsigned long)t[i], (unsigned long)rows);
    }
    if (room_free() < room.need) return TripErr::LogFull;
  }

  const uint32_t id = next_id();
  g_id = id;
  g_p = p;
  g_app = {};
  if (p.has_pos) g_app = {APP_POS_MAGIC, id, now_ms(), p.lat_e7, p.lon_e7};
  g_p.door_alarm_s = 0;     // no door on this product (decided 2026-10-05)
  g_t = {};
  reset_inputs();

  RowHeader h = {};
  h.trip = id;
  h.tempmin_c10 = p.low_c10;
  h.tempmax_c10 = p.high_c10;
  h.hyst_c10 = p.hyst_c10;
  h.dwell_s = p.dwell_s;
  h.period_s = (uint16_t)config().sample_period_s;
  h.schema = (uint16_t)config_schema();
  h.cal_offset_c100 = config().cal_offset_c100;
  h.cal_gain_ppm = config().cal_gain_ppm;
  h.cal_version = (uint32_t)config().cal_version;
  h.temp_adj_c100 = config().temp_adj_c100;
  // Who this trip is: a random UUID (version 4), the local date, and the
  // day's running number -- from 1, and starting again when the date turns.
  h.has_id = true;
  esp_fill_random(h.uuid, sizeof(h.uuid));
  h.uuid[6] = (uint8_t)((h.uuid[6] & 0x0F) | 0x40);
  h.uuid[8] = (uint8_t)((h.uuid[8] & 0x3F) | 0x80);
  h.date = today_ymd();
  const uint32_t day_before = nvs_u32("day", 0xFFFFFFFF);
  h.number = (uint16_t)(day_before == h.date ? nvs_u32("daycnt", 0) + 1 : 1);
  snprintf(h.fw, sizeof(h.fw), "%s", esp_app_get_description()->version);
  snprintf(h.sn, sizeof(h.sn), "%s", g_sn);

  // Header first, then the NVS flag that says a trip is running. A crash
  // between the two leaves a header with no trip running, which reads as
  // a trip that was started and never used -- not as one to resume.
  const TripErr e = put(snapshot(RE_TRIP_START, 0), &h, nullptr, true);
  if (e != TripErr::Ok) return e;
  nvs_put("next_id", id + 1);
  nvs_put("day", h.date);
  nvs_put("daycnt", h.number);
  nvs_put("last", id);
  g_hdr = h;
  g_hdr.valid = true;
  nvs_put("active", id);
  g_active = true;
  g_last_id = id;
  // What was deleted for the room, said in the trip that took it (§9.6).
  for (int i = 0; i < nlost; i++) write_loss(lost[i]);
  if (id_out) *id_out = id;
  return TripErr::Ok;
}

TripErr trip_stop(uint8_t reason) {
  if (!g_mx) return TripErr::NotActive;
  Lock l;
  if (!g_active) return TripErr::NotActive;
  commit_held();          // the last sample counts in the summary

  RowSummary sum = {};
  sum.reason = reason;
  sum.samples = g_t.samples;
  sum.min_c100 = g_t.have_temp ? g_t.min_c100 : I16_NONE;
  sum.max_c100 = g_t.have_temp ? g_t.max_c100 : I16_NONE;
  sum.alarms_raised = g_t.alarms_raised;
  sum.motion = g_t.motion;
  const TripErr e = put(snapshot(RE_TRIP_STOP, 0), nullptr, &sum);
  if (e != TripErr::Ok) return e;
  nvs_put("active", 0);
  g_active = false;
  g_alarms = 0;
  return TripErr::Ok;
}

void trip_ack_alarms(void) {
  if (!g_mx) return;
  Lock l;
  if (!g_active || !g_alarms) return;
  g_acked = true;
  event(RE_ALARM_ACK, g_alarms);
}

void trip_note_temp(TempStatus st, float c) {
  if (!g_mx) return;
  Lock l;
  const uint32_t t = now_ms();
  if (st == TempStatus::Busy) return;    // no reading taken: no news
  g_temp_this_wake = true;
  g_temp_st = st;
  g_temp_c = c;
  g_temp_at = t;
  if (!g_active) return;
  if (g_pon.on && g_have_pwr) write_pon();

  if (st == TempStatus::Ok) {
    if (g_probe_fault_logged) event(RE_PROBE_OK);
    g_probe_bad_since = 0;
    g_probe_fault_logged = false;
    clear_alarm(AL_PROBE);
    evaluate_temp(calibrated(c), t);
  } else {
    if (!g_probe_bad_since) g_probe_bad_since = t ? t : 1;
    if (!g_probe_fault_logged) {
      event(RE_PROBE_FAULT, (int32_t)st);
      g_probe_fault_logged = true;
    }
  }
}

void trip_note_motion(const AccelEvent &ev) {
  if (!g_mx) return;
  Lock l;
  if (!g_active) return;
  // Counted, not logged: the motion column of the next row says how many.
  // Ordinary handling is not an event (decided 2026-10-05); a SHOCK row
  // waits for a shock threshold.
  (void)ev;
  if (g_motion_since_row < 0xFFFF) g_motion_since_row++;
  g_t.motion++;
}

void trip_note_power(const PowerStatus &ps) {
  if (!g_mx) return;
  Lock l;
  g_pwr = ps;
  g_have_pwr = true;
  if (g_active && g_pon.on && g_temp_at && now_ms() - g_temp_at <= 60000) write_pon();
  // Power plugged in or pulled out during a trip: a row each way. The
  // first look after a reset only learns the state.
  if (ps.charger_valid) {
    const int8_t usb = ps.power_good ? 1 : 0;
    if (g_usb >= 0 && usb != g_usb) event(usb ? RE_USB_IN : RE_USB_OUT);
    g_usb = usb;
  }
  if (!g_active || !ps.cell_valid) return;
  if (ps.soc_percent < TRIP_BATT_LOW_PCT) raise_alarm(AL_BATTERY, (int16_t)ps.soc_percent);
  else if (ps.soc_percent >= TRIP_BATT_OK_PCT) clear_alarm(AL_BATTERY);
}

// This product has no door (decided 2026-10-05): nothing is logged.
void trip_note_door(DoorState, uint32_t) {}

void trip_note_link(uint8_t link) {
  if (!g_mx) return;
  Lock l;
  g_link = link;
}

void trip_note_time_set(TimeSource src, uint32_t before) {
  if (!g_mx) return;
  Lock l;
  (void)src;
  event(RE_TIME_SET, (int32_t)before);
}

void trip_tick(void) {
  if (!g_mx) return;
  Lock l;
  if (!g_active) return;
  const uint32_t t = now_ms();
  if (g_probe_bad_since && t - g_probe_bad_since >= TRIP_PROBE_ALARM_MS) {
    raise_alarm(AL_PROBE, (int16_t)g_temp_st);
  }
}

void commit_held(void) {
  if (!g_held.on) return;
  g_held.on = false;
  LogRow r = g_held.r;
  set_gnss(&r, now_ms());
  r.motion = g_motion_since_row;    // what came while it waited counts too
  if (put(r) != TripErr::Ok) return;
  g_t.samples++;
  if (r.temp_c100 != I16_NONE) {
    if (!g_t.have_temp || r.temp_c100 < g_t.min_c100) g_t.min_c100 = r.temp_c100;
    if (!g_t.have_temp || r.temp_c100 > g_t.max_c100) g_t.max_c100 = r.temp_c100;
    g_t.have_temp = true;
  }
}

void trip_sample(void) {
  if (!g_mx) return;
  Lock l;
  if (!g_active) return;
  if (g_held.on) commit_held();
  g_held = {true, now_ms(), snapshot(RE_SAMPLE, 0)};
  // A fix from the last minute is this sample's: no wait. The phone's
  // position from START_TRIP counts as one.
  GnssFix f;
  if ((gnss_last_fix(&f) && f.valid && f.at_ms && g_held.at - f.at_ms <= TRIP_GNSS_WAIT_MS) ||
      (app_pos_on() && g_held.at - g_app.at <= TRIP_GNSS_WAIT_MS)) {
    commit_held();
  }
}

bool trip_app_position(uint32_t *at_ms) {
  if (!g_mx) return false;
  Lock l;
  if (!g_active || !app_pos_on()) return false;
  if (at_ms) *at_ms = g_app.at;
  return true;
}

bool trip_sample_waiting(uint32_t *taken_at) {
  if (!g_mx) return false;
  Lock l;
  if (g_held.on && taken_at) *taken_at = g_held.at;
  return g_held.on;
}

void trip_sample_commit(void) {
  if (!g_mx) return;
  Lock l;
  commit_held();
}

void trip_status(TripStatus *out) {
  if (!out) return;
  memset(out, 0, sizeof(*out));
  if (!g_mx) return;
  Lock l;
  out->active = g_active;
  out->id = g_active ? g_id : g_last_id;
  out->params = g_p;
  out->samples = g_t.samples;
  out->alarms_active = g_alarms;
  out->alarms_raised = g_t.alarms_raised;
  out->acked = g_acked;
  out->door_opens = 0;
  out->motion_events = g_t.motion;
  out->have_temp = g_t.have_temp;
  out->temp_read_since_boot = g_temp_this_wake;
  out->temp_ok = g_temp_st == TempStatus::Ok && g_temp_at &&
                 now_ms() - g_temp_at <= 60000;
  out->temp_c = out->temp_ok ? calibrated(g_temp_c) : 0;
  out->out_of_band = g_active && out->temp_ok &&
                     (out->temp_c * 10 > g_p.high_c10 || out->temp_c * 10 < g_p.low_c10);
  out->min_c100 = g_t.min_c100;
  out->max_c100 = g_t.max_c100;
  out->lost_trips = g_lost_trips;
  out->last_alarm = g_t.alarms_raised ? g_t.last_alarm : 0xFF;
  out->last_alarm_utc = g_t.alarms_raised ? g_t.last_alarm_utc : 0;
  if (g_hdr.has_id && g_hdr.trip == out->id) {
    uuid_str(g_hdr.uuid, out->trip_id);
    out->trip_date = g_hdr.date;
    out->trip_number = g_hdr.number;
  }
}

bool trip_info(uint32_t id, RowHeader *out) {
  if (!id || !out) return false;
  if (g_mx) {
    Lock l;
    if (g_hdr.has_id && g_hdr.trip == id) {
      *out = g_hdr;
      return true;
    }
  }
  RowHeader h = {};
  flashlog_read(id, 0, hdr_visit, &h, nullptr);
  if (!h.valid || !h.has_id) return false;
  *out = h;
  return true;
}

uint32_t trip_find(const char *uuid) {
  uint8_t want[16];
  if (!uuid_parse(uuid, want)) return 0;
  const TripList trips;
  for (int i = trips.n - 1; i >= 0; i--) {    // newest first: the likely one
    if (trips.id[i] > TRIP_ID_REAL_MAX) continue;
    RowHeader h;
    if (trip_info(trips.id[i], &h) && !memcmp(h.uuid, want, 16)) return trips.id[i];
  }
  return 0;
}

uint32_t trip_last_id(void) { return g_active ? g_id : g_last_id; }

const char *trip_err_name(TripErr e) {
  switch (e) {
    case TripErr::Ok:            return "ok";
    case TripErr::AlreadyActive: return "a trip is already running";
    case TripErr::NotActive:     return "no trip is running";
    case TripErr::BadParams:     return "parameters out of range";
    case TripErr::NoLog:         return "trip log unavailable";
    case TripErr::LogFull:       return "no room for a trip: delete_oldest deletes trips the server lacks (room)";
    case TripErr::Flash:         return "flash error";
    case TripErr::BatteryLow:    return "battery too low to start a trip: charge first";
  }
  return "?";
}

const char *alarm_name(uint8_t a) {
  switch (a) {
    case AL_TEMP_HIGH: return "temperature high";
    case AL_TEMP_LOW:  return "temperature low";
    case AL_PROBE:     return "no temperature";
    case AL_BATTERY:   return "battery low";
  }
  return "?";
}

void trip_set_retention(const TripRetention &r) { g_ret = r; }

void trip_room(TripRoom *out) {
  if (!out) return;
  *out = {};
  if (!g_mx) return;
  Lock l;
  plan_room(out);
}
