// mCOLD Foam V.1 -- product firmware.
//
// Every piece of work belongs to a task created here on purpose, with
// its own stack, its own priority and its own failure handling.
//
// That shape exists for one reason. A cold-chain box that stops logging
// temperature because the GNSS module went quiet has failed at its job;
// a box that logs temperature for a week and reports "no position" has
// done it. So no task waits on another, no task holds a bus across a
// long operation, and no device failure propagates past the task that
// owns it.
//
// The supervisor watches heartbeats and reports what is wrong. It does
// not restart anything: a box that reboots loses its state and its
// time, and a reboot loop costs far more than a sensor that limps.
#include <driver/gpio.h>
#include <driver/usb_serial_jtag.h>
#include <esp_app_desc.h>
#include <soc/rtc_cntl_reg.h>
#include <esp_mac.h>
#include <esp_attr.h>
#include <esp_heap_caps.h>
#include <esp_pm.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <nvs.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#include "accel.h"
#include "board.h"
#include "bus.h"
#include "buzzer.h"
#include "chargeled.h"
#include "config.h"
#include "flashlog.h"
#include "flashlog_test.h"
#include "door.h"
#include "features.h"
#include "record.h"
#include "trip.h"
#include "indicate.h"
#include "canvas.h"
#include "epd.h"
#include "screens.h"
#include "display.h"
#include "rpc.h"
#include "ble.h"
#include "auth.h"
#include "net.h"
#include "uplink.h"
#include "usbdrive.h"
#include "gnss.h"
#include "health.h"
#include "logrow.h"
#include "settings.h"
#include "leds.h"
#include "nfc.h"
#include "ota.h"
#include "pm.h"
#include "power.h"
#include "rails.h"
#include "rtcclock.h"
#include "soc.h"
#include "temp.h"
#include "timekeep.h"
#include "rxlog.h"
#include "factory.h"
#include "debug.h"

namespace {

// ---- heartbeats ------------------------------------------------------
//
// Each supervised task bumps its own counter every pass; the supervisor
// only reads them. A counter that stops is a stuck task, which is a
// different fault from a device that will not answer, and the two want
// different responses -- so they are counted separately rather than
// collapsed into one "something is wrong".
enum class Job : uint8_t { Sensors = 0, Power, Gnss, Nfc, Trip, Console, Uplink, Count };

struct Beat {
  volatile uint32_t count;
  uint32_t last_seen;
  uint32_t stall_ms;      // how long one pass may legitimately take
  const char *name;
};

Beat g_beats[(int)Job::Count] = {
    {0, 0, 10000, "sensors"},
    {0, 0, 30000, "power"},
    {0, 0, 10000, "gnss"},
    {0, 0, 5000, "nfc"},
    {0, 0, 5000, "trip"},
    {0, 0, 5000, "console"},
    {0, 0, 10000, "uplink"},      // counted by uplink.cpp (uplink_passes)
};

// A job stuck this long is not slow, it is hung: the box restarts
// (decided 2026-10-05). A box in its case has SW1 out of reach and no
// BOOT button, and only running firmware can take an OTA -- so a hang
// must end in a restart, never in a wait for someone to press reset. A
// running trip carries on after it (a POWER_ON row says so). Long
// enough that no honest pass (a GNSS session, an OTA download, a panel
// refresh) comes near it.
const uint32_t HANG_RESTART_MS = 5 * 60000;

inline void beat(Job j) { g_beats[(int)j].count = g_beats[(int)j].count + 1; }

// Runs through deep sleep (timekeep.h), so times kept across one compare.
uint32_t now_ms(void) { return mono_ms(); }
// Since this boot or wake: esp_timer starts again at every wake.
uint32_t uptime_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

// The latest reading, and whether it is one. These are separate on
// purpose: a stale value with a flag beside it is honest, a stale
// value on its own is a lie that looks like data.
float g_temp_c = 0;
bool g_temp_valid = false;
TempStatus g_temp_status = TempStatus::NoData;
PowerStatus g_power = {};
bool g_accel_up = false;
AccelSample g_accel = {};
bool g_accel_valid = false;
uint32_t g_motion_blanked = 0;
// Bench: charger input off for a while, so the box runs from its cell
// with the cable in. Switched back on by itself: a box left in HIZ by a
// forgotten command would never charge again.
volatile uint32_t g_hiz_until = 0;   // uptime_ms(); 0: not in HIZ

// How long after a beep motion events are still the beep's own.
const uint32_t BUZZER_BLANK_MS = 250;

// Periods. P1 values: short enough to see each driver work on the
// bench, and nothing here is yet the sampling policy of a trip (P3).
const uint32_t SENSOR_PASS_MS = 5000;
const uint32_t GNSS_SESSION_MS = 120000;   // give up on a fix after this
// Until the first fix since power-up: a module starting cold, with no
// almanac, needs minutes of open sky, more than a routine session gives.
const uint32_t GNSS_COLD_SESSION_MS = 600000;
const int GNSS_FIXES_WANTED = 5;
// Console "gnss hold N": keep the module on for N minutes, for an antenna
// test by a window. A cold start can need longer than one session.
volatile uint32_t g_gnss_hold_until = 0;

// The best GNSS heard in a boot, in RTC memory: it survives a
// reset (opening the USB console is one) though not a power loss. So a
// box taken to a window on battery can be plugged back in and asked what
// it heard there.
struct GnssMemo {
  uint32_t magic;
  uint32_t boot;            // the boot it was recorded in
  uint32_t seconds;         // how long the module was on, that boot
  uint8_t in_view, heard, best_snr, sats;
  bool fix;
  double lat, lon;
};
const uint32_t GNSS_MEMO_MAGIC = 0x474E5353;   // "GNSS"
RTC_NOINIT_ATTR GnssMemo g_gnss_memo;
GnssMemo g_gnss_before = {};   // the memo as found at boot: before the reset
// On battery a GNSS session keeps the whole box awake, not just the
// module, so sessions are planned: only during a trip (or while the clock
// has no time and satellites are the way to get it), once every
// gnss_period_s. Kept through deep sleep.
//
// Every five minutes, failing or not (decided 2026-10-26): a position on
// every 5-minute row is what a trip is for, and boxes are not on trips
// all day, so the battery can take it. The default was 30 minutes,
// stretched x2..x16 while sessions failed; a box driven from Ratchaburi
// to Bangkok (2026-10-25) drew its route as straight lines 25-29 km long.
// Indoors a session still gives up after GNSS_NOTHING_HEARD_MS.
struct GnssPlan {
  uint32_t magic;
  uint32_t next_at;         // mono_ms(); 0: due now
  uint8_t misses;           // sessions in a row without a fix
  uint32_t long_trip;       // the trip that had its first, long session; 0: none
  uint32_t defer_trip;      // the trip whose first slot the phone's position took; 0: none
  uint32_t moves_at_end;    // g_moves when the last session ended
  uint32_t last_end;        // mono_ms() it ended; 0: none yet
  uint8_t deaf;             // sessions in a row that heard no satellite at all
};
const uint32_t GNSS_PLAN_MAGIC = 0x47504C35;   // "GPL5"
RTC_DATA_ATTR GnssPlan g_gnss_plan;

// A trip's first session searches up to ten minutes, and does not give
// up on hearing nothing (decided 2026-12-17): the box may be carried out
// of a building after the trip starts. Later sessions are the usual
// short ones. After a reset (RTC memory gone) the trip gets one again.
// Motion no longer brings a session forward: the accelerometer does not
// wake the box (decided 2026-12-17).
const uint32_t GNSS_FIRST_SESSION_MS = 600000;

// On battery, during a trip (decided 2026-12-18, balancing the position
// against the battery): trip 9 on box 002 sat still indoors for 20 h and
// searched every 5 minutes, a minute each at ~110 mA, 24 mA averaged: 30 %
// of the cell. Now
//  - a box that has not moved since the last search does not search
//    again for up to GNSS_STILL_MS: its position is the one it has. A
//    moving box searches every period, as before (the Ratchaburi route);
//  - a session hearing no satellite at all gives up after
//    GNSS_NOTHING_HEARD_MS (was a minute);
//  - after GNSS_DEAF_SESSIONS such sessions in a row (a closed truck, a
//    cold room), a moving box searches every GNSS_DEAF_SLOTS periods until
//    it hears one.
// Motion is the LIS2DW12's: counted awake, and latched while asleep (it
// does not wake the box). Rows of a still box carry its position as "last".
const uint32_t GNSS_STILL_MS = 30 * 60000;
const uint8_t GNSS_DEAF_SESSIONS = 3;
const uint32_t GNSS_DEAF_SLOTS = 3;

// Motion seen, through deep sleep (zero after a reset): the GNSS plan
// compares it with its value when the last session ended.
RTC_DATA_ATTR uint32_t g_moves;

void note_motion(const AccelEvent &ev) {
  g_moves++;
  trip_note_motion(ev);
}

bool trip_active(void) {
  TripStatus s;
  trip_status(&s);
  return s.active;
}

// On battery: a module that had a fix in the last four hours keeps its
// ephemeris in the backup domain (GNSS VBAT is on 3V3_MAIN) and fixes in
// seconds; a minute and a half is plenty. Without one, three minutes.
const uint32_t GNSS_HOT_MS = 4 * 3600000;
const uint32_t GNSS_BATT_SESSION_MS = 90000;
const uint32_t GNSS_BATT_COLD_SESSION_MS = 180000;
// Not one satellite heard in this long: the box is indoors (or in a
// container), and the rest of the session would only cost current. The
// night of 2026-10-02 spent ~3 mA on full-length sessions in a room.
const uint32_t GNSS_NOTHING_HEARD_MS = 30000;

// The next trip sample, through deep sleep.
struct SamplePlan {
  uint32_t magic;
  uint32_t trip;
  uint32_t next;            // mono_ms()
};
const uint32_t SAMPLE_PLAN_MAGIC = 0x53504C31;   // "SPL1"
RTC_DATA_ATTR SamplePlan g_sample_plan;

// When the next GNSS session starts: gnss_period_s from now, and during a
// trip moved onto the sample grid, GNSS_SAMPLE_LEAD_MS ahead of a sample
// -- a row is "fix" only with a fix younger than the sample period, and a
// session that ends just before the sample gives one. A hot fix takes
// seconds; the five in a row a session waits for, five more.
const uint32_t GNSS_SAMPLE_LEAD_MS = 40000;
uint32_t gnss_plan_next(uint32_t now) {
  const uint32_t period = (uint32_t)config().gnss_period_s * 1000;
  uint32_t at = now + period;
  TripStatus s;
  trip_status(&s);
  const uint32_t sp = (uint32_t)config().sample_period_s * 1000;
  if (s.active && sp && g_sample_plan.magic == SAMPLE_PLAN_MAGIC && g_sample_plan.trip == s.id) {
    // The first sample whose lead starts at least a period less one
    // sample from now (a period of one sample: the first still ahead).
    const uint32_t earliest = now + (period > sp ? period - sp : 0) + 5000;
    uint32_t start = g_sample_plan.next - GNSS_SAMPLE_LEAD_MS;
    for (int i = 0; i < 4096 && (int32_t)(start - earliest) < 0; i++) start += sp;
    at = start;
  }
  return at ? at : 1;
}

const uint32_t NFC_POLL_MS = 300;
const uint32_t FIRST_SAMPLE_WAIT_MS = 10000;   // uptime limit, see task_trip
const uint32_t CONSOLE_HOLD_MS = 120000;       // awake after a typed line
const uint32_t NFC_TAP_GAP_MS = 3000;            // field edges closer than this: one tap

// ---- sensors ---------------------------------------------------------

void report_motion(const AccelEvent &ev, const char *when) {
  printf("[accel] %lu ms%s%s%s%s%s  (src 0x%02X, tap 0x%02X, event %lu)\n",
         (unsigned long)now_ms(), when,
         ev.free_fall ? " free-fall" : " motion", ev.x ? " X" : "",
         ev.y ? " Y" : "", ev.z ? " Z" : "", ev.raw_src, ev.tap_src,
         (unsigned long)accel_event_count());
  fflush(stdout);
  // No attention window for motion (decided 2026-12-17): the lights save
  // the battery; a tap on the tag still opens one.
}

// ---- tap commands (tap_test: a bench aid, never in the product) ------
//
// The box has no button. With tap_test 1, a double tap is a command, and
// which one is told by how the box lies when tapped -- the part sees the
// double tap by itself, asleep or not, and the orientation reads cleanly
// with the box at rest:
//
//   lying as normal    start a trip, or stop the one running  1 / 2 beeps
//   on its left side   redraw the screen                       3 beeps
//   on its right side  a GNSS session, held 10 minutes         4 beeps
//   anything else      nothing                                 one long beep

enum class Face : uint8_t { Unknown, XPos, XNeg, YPos, YNeg, ZPos, ZNeg };

const char *face_name(Face f) {
  static const char *const N[] = {"unclear", "+X", "-X", "+Y", "-Y", "+Z", "-Z"};
  return N[(int)f];
}

// The axis gravity is on: one well over 0.7 g, the other two under 0.5 g.
Face face_of(const AccelSample &a) {
  const float v[3] = {a.x_mg, a.y_mg, a.z_mg};
  int k = 0;
  for (int i = 1; i < 3; i++) {
    if (fabsf(v[i]) > fabsf(v[k])) k = i;
  }
  if (fabsf(v[k]) < 700) return Face::Unknown;
  for (int i = 0; i < 3; i++) {
    if (i != k && fabsf(v[i]) > 500) return Face::Unknown;
  }
  return (Face)(1 + k * 2 + (v[k] < 0 ? 1 : 0));
}

// The axis gravity is on in each position, measured on box 002 with
// `accel` (2026-10-06): normal z -968 mg, left side y -993, right y +1025.
const Face TAP_FACE_NORMAL = Face::ZNeg;
const Face TAP_FACE_LEFT = Face::YNeg;
const Face TAP_FACE_RIGHT = Face::YPos;
const uint32_t TAP_GNSS_HOLD_MS = 10 * 60000;
// Taps within this long of a command are not one: four quick knocks made
// two double taps 1.7 s apart, and a trip started and stopped (2026-10-06).
const uint32_t TAP_COOLDOWN_MS = 3000;
uint32_t g_tap_last_cmd = 0;

void tap_beeps(int n, uint32_t ms) {
  for (int i = 0; i < n; i++) {
    buzzer_beep(ms);
    vTaskDelay(pdMS_TO_TICKS(ms + 200));
  }
}

void handle_tap(const AccelEvent &ev) {
  if (!ev.double_tap || !config().tap_test) return;
  if (g_tap_last_cmd && now_ms() - g_tap_last_cmd < TAP_COOLDOWN_MS) {
    printf("[tap] double tap ignored: within %lu s of the last command\n",
           (unsigned long)(TAP_COOLDOWN_MS / 1000));
    return;
  }
  // A few readings after the knock has died away.
  vTaskDelay(pdMS_TO_TICKS(60));
  AccelSample a = {}, s;
  int n = 0;
  for (int i = 0; i < 5; i++) {
    if (accel_read(&s)) {
      a.x_mg += s.x_mg;
      a.y_mg += s.y_mg;
      a.z_mg += s.z_mg;
      n++;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
  }
  if (n) {
    a.x_mg /= n;
    a.y_mg /= n;
    a.z_mg /= n;
  }
  const Face f = n ? face_of(a) : Face::Unknown;
  const char *what = "nothing (orientation not a command)";
  int beeps = 0;
  if (f == TAP_FACE_NORMAL) {
    TripStatus ts;
    trip_status(&ts);
    if (ts.active) {
      const TripErr e = trip_stop(1);
      what = e == TripErr::Ok ? "trip stopped" : trip_err_name(e);
      beeps = e == TripErr::Ok ? 2 : 0;
    } else {
      // 2..8 C, as `trip start`; the dwell and hysteresis are the box's
      TripParams p = {20, 80, (uint16_t)config().alarm_hyst_c10,
                      (uint16_t)config().alarm_dwell_s, 0};
      uint32_t id = 0;
      const TripErr e = trip_start(p, &id);
      what = e == TripErr::Ok ? "trip started" : trip_err_name(e);
      beeps = e == TripErr::Ok ? 1 : 0;
    }
  } else if (f == TAP_FACE_LEFT) {
    display_refresh();
    what = "screen redraw";
    beeps = 3;
  } else if (f == TAP_FACE_RIGHT) {
    g_gnss_hold_until = now_ms() + TAP_GNSS_HOLD_MS;
    pm_hold(Hold::Gnss, true);   // awake until the session takes it over
    what = "GNSS held 10 min";
    beeps = 4;
  }
  printf("[tap] double tap, %s up (x %+.0f y %+.0f z %+.0f mg): %s\n", face_name(f), a.x_mg,
         a.y_mg, a.z_mg, what);
  fflush(stdout);
  if (beeps) tap_beeps(beeps, 120);
  else tap_beeps(1, 600);
  g_tap_last_cmd = now_ms();   // after the beeps: they shake the box too
}

void task_sensors(void *) {
  accel_notify_task(xTaskGetCurrentTaskHandle());
  uint32_t last_pass = 0;
  bool first = true;

  for (;;) {
    // Wakes on the accelerometer's INT1 edge or after the pass period,
    // whichever is first. A motion event is handled within
    // milliseconds instead of waiting out the rest of a sleep.
    // Not before the first pass: on a wake from sleep this reading is
    // what the whole wake is waiting for.
    ulTaskNotifyTake(pdTRUE, first ? 0 : pdMS_TO_TICKS(SENSOR_PASS_MS));
    beat(Job::Sensors);
    const uint32_t t = now_ms();

    // Every wake, and every pass: a latched source with no edge to
    // announce it would otherwise sit there forever with INT1 held high.
    if (g_accel_up) {
      AccelEvent ev;
      if (accel_take_event(&ev)) {
        // The buzzer trips the detector by itself. An event during a
        // beep, or just after one, is counted but not believed. A real
        // knock in that window is lost with it, which is the lesser
        // error: the alternative logs every alarm beep as a shock.
        if (buzzer_recent(BUZZER_BLANK_MS)) {
          g_motion_blanked++;
        } else {
          report_motion(ev, "");
          note_motion(ev);
          handle_tap(ev);
        }
      }
    }

    if (!first && t - last_pass < SENSOR_PASS_MS) continue;
    first = false;
    last_pass = t;

    // Each device is asked only when the health registry says it is
    // worth asking. A failed part is retried on a slow schedule, so it
    // costs one transaction a minute rather than one per pass -- and
    // more to the point, it does not slow down the parts that work.
    if (health_should_try(Dev::Accel, t)) {
      if (!g_accel_up) {
        AccelEvent pending;
        g_accel_up = accel_begin((uint8_t)config().accel_wake_ths, &pending, config().tap_test);
      }
      AccelSample a;
      if (g_accel_up && accel_read(&a)) {
        g_accel = a;
        g_accel_valid = true;
      } else {
        g_accel_valid = false;
      }
    }
    if (health_should_try(Dev::Thermo, t)) {
      float c = 0;
      const TempStatus ts = temp_sample(&c);
      if (ts == TempStatus::Ok) {
        g_temp_c = c;
        g_temp_valid = true;
      } else {
        // Anything other than a conversion leaves the last value
        // alone and marks it stale. Nothing downstream is allowed to
        // see a number that was not measured.
        g_temp_valid = false;
      }
      g_temp_status = ts;
      trip_note_temp(ts, c);
    }
    pm_done(Duty::Sensors);
  }
}

// ---- gnss ------------------------------------------------------------
//
// Sessions, not a stream: the module draws tens of milliamps while it
// searches, so it is powered for a bounded window, kept only until it
// has a fix, and switched off. How often, and whether motion should
// trigger one, is trip policy (P3); these numbers only keep P1 honest
// about power and give the driver something real to do.

// A session is running: a held sample may wait for it (trip_sample).
volatile bool g_gnss_on = false;

// The running trip has not had its first, long session yet: one is about
// to start, and the GNSS task starts it at once.
//
// A trip started with the phone's position (START_TRIP lat/lon, decided
// 2026-12-17) has its first slot covered: the first session, still the
// long one, waits for the next slot.
bool gnss_first_pending(void) {
  TripStatus s;
  trip_status(&s);
  if (!s.active || g_gnss_plan.magic != GNSS_PLAN_MAGIC || g_gnss_plan.long_trip == s.id) return false;
  if (trip_app_position(nullptr)) {
    return g_gnss_plan.defer_trip == s.id && (int32_t)(now_ms() - g_gnss_plan.next_at) >= 0;
  }
  return true;
}

// GNSS task: a trip with the phone's position moves its first session to
// the next slot, once.
void gnss_defer_for_app(void) {
  TripStatus s;
  trip_status(&s);
  if (!s.active || g_gnss_plan.long_trip == s.id || g_gnss_plan.defer_trip == s.id) return;
  if (!trip_app_position(nullptr)) return;
  g_gnss_plan.defer_trip = s.id;
  g_gnss_plan.next_at = gnss_plan_next(now_ms());
  // The phone's position is where the box is now: still from here on
  // means no search (gnss_still).
  g_gnss_plan.moves_at_end = g_moves;
  g_gnss_plan.last_end = now_ms() ? now_ms() : 1;
  printf("[gnss] the phone gave the trip's position: first search in %lu s\n",
         (unsigned long)((g_gnss_plan.next_at - now_ms()) / 1000));
  fflush(stdout);
}

// On battery during a trip: the box has not moved since the last search
// (or since the phone gave its position), has a position to keep, and
// searched less than GNSS_STILL_MS ago. The trip's first session without
// the phone's position is never skipped.
bool gnss_still(uint32_t now) {
  TripStatus s;
  trip_status(&s);
  if (!s.active || g_moves != g_gnss_plan.moves_at_end || !g_gnss_plan.last_end) return false;
  const bool app = trip_app_position(nullptr);
  if (!app && g_gnss_plan.long_trip != s.id) return false;
  GnssFix f;
  if (!app && !(gnss_last_fix(&f) && f.at_ms)) return false;
  return now - g_gnss_plan.last_end < GNSS_STILL_MS;
}

bool gnss_wanted(bool battery) {
  if (!battery) return true;
  // On battery only during a trip (decided 2026-12-17: no trip, the box
  // sleeps). A clock with no time is set by the app's START_TRIP.
  TripStatus s;
  trip_status(&s);
  return s.active;
}

void task_gnss(void *) {
  if (!pm_warm() || g_gnss_plan.magic != GNSS_PLAN_MAGIC) g_gnss_plan = {GNSS_PLAN_MAGIC, 0, 0, 0};
  for (;;) {
    beat(Job::Gnss);
    gnss_defer_for_app();
    const bool battery = !pm_external_power();
    const bool wanted = gnss_wanted(battery);
    const uint32_t t0 = now_ms();
    const bool held = (int32_t)(g_gnss_hold_until - t0) > 0;
    const uint32_t next = g_gnss_plan.next_at;
    const bool due = held || (wanted && (!next || (int32_t)(t0 - next) >= 0 ||
                                         gnss_first_pending()));
    pm_next(Duty::Gnss, battery && wanted ? (next ? next : t0) : 0);
    if (due && !held && battery && gnss_still(t0)) {
      g_gnss_plan.next_at = gnss_plan_next(t0);
      printf("[gnss] not moved since the last search %lu s ago: none now, next in %lu s\n",
             (unsigned long)((t0 - g_gnss_plan.last_end) / 1000),
             (unsigned long)((g_gnss_plan.next_at - t0) / 1000));
      fflush(stdout);
      pm_next(Duty::Gnss, g_gnss_plan.next_at);
      pm_done(Duty::Gnss);
      vTaskDelay(pdMS_TO_TICKS(1000));
      continue;
    }
    if (!due || !health_should_try(Dev::Gnss, t0) || !gnss_power_on()) {
      if (due && gnss_first_pending()) {
        // The module cannot be had: no long session for this trip, or the
        // wait below would not wait.
        TripStatus ts;
        trip_status(&ts);
        g_gnss_plan.long_trip = ts.id;
      }
      if (due && battery && !held) {
        // Due, but the module cannot be had (failing, or its health is
        // backing off): try again a period from now. Left at a time
        // already past, the plan would keep the chip awake for it.
        g_gnss_plan.next_at = gnss_plan_next(t0);
        pm_next(Duty::Gnss, g_gnss_plan.next_at);
      }
      pm_done(Duty::Gnss);
      // A trip just started: its first session should not wait 5 s.
      for (int i = 0; i < 50 && !gnss_first_pending(); i++) vTaskDelay(pdMS_TO_TICKS(100));
      continue;
    }
    // The duty is the decision; the session that follows is a hold, and
    // ends on its own clock.
    pm_hold(Hold::Gnss, true);
    pm_no_light_sleep(true);    // the UART takes sentences while the CPU waits
    pm_done(Duty::Gnss);
    printf("[gnss] %lu ms session start\n", (unsigned long)uptime_ms());
    fflush(stdout);

    const uint32_t start = now_ms();
    GnssStats gs;
    gnss_stats(&gs);
    GnssFix prior;
    const bool hot = gnss_last_fix(&prior) && prior.at_ms && start - prior.at_ms < GNSS_HOT_MS;
    TripStatus ts;
    trip_status(&ts);
    // With the phone's position, the long first session waits for the box
    // to move: a still box keeps the phone's position (short sessions).
    const bool moved = g_moves != g_gnss_plan.moves_at_end;
    const bool first = ts.active && g_gnss_plan.long_trip != ts.id &&
                       (moved || !battery || !trip_app_position(nullptr));
    if (first) g_gnss_plan.long_trip = ts.id;
    const uint32_t limit = first ? GNSS_FIRST_SESSION_MS
                           : battery ? (hot ? GNSS_BATT_SESSION_MS : GNSS_BATT_COLD_SESSION_MS)
                                     : (gs.fixes ? GNSS_SESSION_MS : GNSS_COLD_SESSION_MS);
    if (first) printf("[gnss] the trip's first fix: up to %lu s\n", (unsigned long)(limit / 1000));
    g_gnss_on = true;
    int fixes = 0;
    bool heard_any = false;
    while (now_ms() - start < limit ||
           (int32_t)(g_gnss_hold_until - now_ms()) > 0) {
      beat(Job::Gnss);
      gnss_pump(1000);
      {
        GnssSky k;
        gnss_sky(&k);
        GnssMemo &m = g_gnss_memo;
        // The best of the whole boot, not of the latest session: a box
        // carried to a window and back must still say what it heard there.
        if (m.magic != GNSS_MEMO_MAGIC || m.boot != time_boot_count()) {
          m = {};
          m.magic = GNSS_MEMO_MAGIC;
          m.boot = time_boot_count();
        }
        m.seconds++;            // one pump per second: seconds of GNSS on
        if (k.heard) heard_any = true;
        if (k.in_view > m.in_view) m.in_view = k.in_view;
        if (k.heard > m.heard) m.heard = k.heard;
        if (k.best_snr > m.best_snr) m.best_snr = k.best_snr;
        GnssFix gf;
        if (gnss_last_fix(&gf) && gf.valid && now_ms() - gf.at_ms < 3000) {
          m.fix = true;
          m.lat = gf.lat_deg;
          m.lon = gf.lon_deg;
          if (gf.sats > m.sats) m.sats = gf.sats;
        }
      }

      if (battery && !first && now_ms() - start >= GNSS_NOTHING_HEARD_MS &&
          (int32_t)(g_gnss_hold_until - now_ms()) <= 0) {
        GnssSky k;
        gnss_sky(&k);
        if (!k.heard) {
          printf("[gnss] nothing heard in %lu s: indoors, giving up\n",
                 (unsigned long)(GNSS_NOTHING_HEARD_MS / 1000));
          break;
        }
      }

      GnssFix f;
      if (!gnss_last_fix(&f) || !f.valid || now_ms() - f.at_ms > 2000) continue;
      fixes++;

      // The RTC has no backup cell, so after any power loss its time is
      // gone. Satellite time is the most trustworthy source this box
      // has; the first status-A sentence puts the clock back.
      if (!rtc_time_valid() && f.time_valid) {
        TimeStamp before;
        time_now(&before);
        if (time_set(&f.utc, TimeSource::Gnss, false)) {
          // Recorded in the trip, so records stamped before this can be
          // re-timed against the clock that was wrong, not trusted.
          trip_note_time_set(TimeSource::Gnss,
                             before.quality == TimeSource::None
                                 ? 0 : (uint32_t)(before.utc_ms / 1000));
          printf("[gnss] clock set from satellite time\n");
          fflush(stdout);
        }
      }
      // A few consecutive fixes rather than the first: the first one
      // out of a cold start is the least accurate the module produces.
      if (fixes >= GNSS_FIXES_WANTED && (int32_t)(g_gnss_hold_until - now_ms()) <= 0) break;
    }
    g_gnss_on = false;
    gnss_power_off();
    pm_hold(Hold::Gnss, false);
    pm_no_light_sleep(false);

    GnssFix f;
    const bool have = gnss_last_fix(&f);
    const bool got = have && f.valid && now_ms() - f.at_ms < 5000;
    g_gnss_plan.misses = got ? 0 : (uint8_t)(g_gnss_plan.misses < 4 ? g_gnss_plan.misses + 1 : 4);
    // No stretching while sessions fail (2026-10-26): every period, on
    // battery or USB alike.
    g_gnss_plan.next_at = gnss_plan_next(now_ms());
    g_gnss_plan.moves_at_end = g_moves;
    g_gnss_plan.last_end = now_ms() ? now_ms() : 1;
    g_gnss_plan.deaf = heard_any ? 0 : (uint8_t)(g_gnss_plan.deaf < 255 ? g_gnss_plan.deaf + 1 : 255);
    if (battery && g_gnss_plan.deaf >= GNSS_DEAF_SESSIONS) {
      // Nothing heard, session after session: a closed space. Searched
      // every few periods until a satellite is heard again.
      const uint32_t period = (uint32_t)config().gnss_period_s * 1000;
      g_gnss_plan.next_at = gnss_plan_next(now_ms() + (GNSS_DEAF_SLOTS - 1) * period);
      printf("[gnss] %u sessions heard nothing: next in %lu s\n", (unsigned)g_gnss_plan.deaf,
             (unsigned long)((g_gnss_plan.next_at - now_ms()) / 1000));
    }
    if (got) {
      printf("[gnss] fix %.6f, %.6f  %u sats  hdop %.1f\n", f.lat_deg,
             f.lon_deg, f.sats, f.hdop);
    } else {
      GnssSky k;
      gnss_sky(&k);
      printf("[gnss] no fix this session (%s): %u satellites in view, %u"
             " heard, best SNR %u dB-Hz\n",
             health_state(Dev::Gnss) == DevState::Ok ? "module talking"
                                                     : "module silent",
             k.in_view, k.heard, k.best_snr);
    }
    fflush(stdout);
    pm_next(Duty::Gnss, battery ? g_gnss_plan.next_at : 0);
    pm_done(Duty::Gnss);
  }
}

// ---- nfc -------------------------------------------------------------

void task_nfc(void *) {
  bool up = false;
  uint32_t last_try = 0;
  for (;;) {
    beat(Job::Nfc);
    const uint32_t t = now_ms();
    if (!up && health_should_try(Dev::Nfc, t)) up = nfc_begin();

    if (up) {
      NfcPoll p;
      nfc_poll(&p);
      // A phone on the antenna: it is reading, or about to talk BLE.
      pm_hold(Hold::NfcField, p.field == NfcField::Present || p.field == NfcField::RfBusy);
      if (p.arrived) {
        printf("[nfc] phone on the tag (%s), tap %lu\n",
               p.field == NfcField::RfBusy ? "I2C refused" : "field",
               (unsigned long)nfc_tap_count());
        fflush(stdout);
        // "This is the box you tapped." Once a tap: a phone resting on the
        // tag turns its field on and off a dozen times while it reads
        // (2-21 times in a few seconds, 2026-10-07), each one a new edge.
        static uint32_t last_field = 0;
        const uint32_t tf = now_ms();
        if (!last_field || tf - last_field >= NFC_TAP_GAP_MS) {
          indicate_cue(Cue::NfcTap);
          rxlog_note("NFC tap");
        }
        last_field = tf ? tf : 1;
        // The tap is how a phone asks for the box: open BLE for it.
        ble_window(BLE_TAP_WINDOW_MS);
      }
      // The key goes on the tag when it is due and nothing is reading
      // it: a phone on the antenna holds the tag's RF side and the write
      // would only be refused. Not more than every few seconds either.
      if (p.field == NfcField::Absent && auth_needs_publish() &&
          (!last_try || t - last_try > 5000)) {
        last_try = t ? t : 1;
        printf("[nfc] %s\n", auth_publish() ? "new key on the tag" : "key write refused, will retry");
        fflush(stdout);
      }
    }
    // Done once the tag has been asked and the key, if one was due,
    // written -- a key rotated while the box sleeps would wait a whole
    // sample period on the tag.
    if (!up || !auth_needs_publish() || t - last_try < 5000) pm_done(Duty::Nfc);
    // Edges latch in the tag, so a slow poll still catches a quick tap.
    vTaskDelay(pdMS_TO_TICKS(NFC_POLL_MS));
  }
}

// ---- power -----------------------------------------------------------

// Below config batt_off_mv, on battery, three readings in a row: the box
// switches itself off (decided 2026-10-03). A LiPo run down past ~3.0 V
// is damaged and swells, and even asleep the box keeps drawing; the
// charger's ship mode cuts the cell off from everything but the fuel
// gauge. Plugging USB in brings it back. Three readings, 0.7 s apart,
// so one bad read cannot switch a box off in the middle of a trip.
RTC_DATA_ATTR uint8_t g_low_reads = 0;
[[noreturn]] void battery_off(float volts);

void battery_guard(const PowerStatus &ps) {
  if (pm_external_power() || ps.power_good || !ps.cell_valid ||
      ps.cell_volts < 2.5f || ps.cell_volts > 4.5f) {
    g_low_reads = 0;
    return;
  }
  const uint16_t mv = (uint16_t)lroundf(ps.cell_volts * 1000.0f);
  if (mv >= config().batt_off_mv) {
    g_low_reads = 0;
    return;
  }
  if (++g_low_reads < 3) return;
  printf("[power] cell %u mV, below %ld: switching off; plug in USB to restart\n", mv,
         (long)config().batt_off_mv);
  battery_off(ps.cell_volts);
}

// Also the console's "poweroff", to check the whole path on the bench.
void battery_off(float volts) {
  // Nothing may put the chip to sleep half way through this: a sleep
  // between the event and the picture would come back and do it again.
  // Never released -- this ends in sleep either way.
  pm_hold(Hold::Display, true);
  const uint16_t mv = (uint16_t)lroundf(volts * 1000.0f);
  fflush(stdout);
  soc_before_sleep(true);    // learns the capacity, if this ran from full
  trip_note_power_off(mv);
  trip_before_sleep();
  display_battery_off(volts);
  if (!power_ship_mode()) printf("[power] charger did not answer: sleeping instead\n");
  fflush(stdout);
  // Asleep with nothing to wake it but USB power, for the ten seconds
  // until the battery switch opens -- or for good, if the charger did not
  // take the command.
  pm_sleep_until_usb();
}

void task_power(void *) {
  uint32_t last_kick = 0;
  for (;;) {
    beat(Job::Power);
    const uint32_t t = now_ms();

    PowerStatus ps;
    power_read(&ps);
    soc_update(ps);      // the counted percent, before anyone sees the reading
    g_power = ps;
    if (ps.current_valid) pm_note_current(ps.battery_ma < 0 ? -ps.battery_ma : 0);
    chargeled_update(ps);
    trip_note_power(ps);
    display_note_power(ps);
    rpc_note_power(ps);

    // Kicked on its own clock, not once per read loop: the charger
    // gives about forty seconds and the sampling period may grow a
    // long way beyond that once this box starts sleeping between
    // samples.
    if (ps.charger_valid && (uint32_t)(t - last_kick) >= POWER_WATCHDOG_MS) {
      power_kick_watchdog();
      last_kick = t;
    }
    // The dock gives 15 W for six boxes: what each may draw and charge with
    // is the box's config (chg_in_ma, chg_ma), applied whenever the charger
    // has gone back to its own.
    if (ps.charger_valid &&
        power_apply_charge_limits((int)config().chg_in_ma, (int)config().chg_ma)) {
      printf("[power] charger limits set: input %ld mA, charge %ld mA\n",
             (long)config().chg_in_ma, (long)config().chg_ma);
    }

    if (health_should_try(Dev::Rtc, t)) {
      struct tm tmv;
      rtc_get(&tmv);
    }
    battery_guard(ps);
    pm_done(Duty::Power);
    if (g_hiz_until && (int32_t)(uptime_ms() - g_hiz_until) >= 0) {
      g_hiz_until = 0;
      power_set_hiz(false);
      printf("[power] charger input back on (hiz time over)\n");
    }
    // Twice in the first seconds of a wake, so even a short wake records
    // the current it costs; then every five seconds.
    vTaskDelay(pdMS_TO_TICKS(uptime_ms() < 3000 ? 700 : 5000));
  }
}

// ---- console ---------------------------------------------------------

// ---- trip -------------------------------------------------------------
//
// Wakes once a second (and on a door edge, when the door feature is on):
// time-based alarms are checked, and a sample is written when one is
// due. The first sample goes in at once -- on a new trip, and after a
// resume, where it marks the far side of the gap the reset made.

void task_trip(void *) {
#if MCOLD_DOOR
  door_notify_task(xTaskGetCurrentTaskHandle());
#endif
  bool was_active = false;
  uint32_t next_sample = 0;
  {
    TripStatus st;
    trip_status(&st);
    // Back from sleep in the same trip: the schedule carries on. Not a
    // resume -- no sample is due just because the chip woke.
    if (pm_warm() && st.active && g_sample_plan.magic == SAMPLE_PLAN_MAGIC &&
        g_sample_plan.trip == st.id) {
      next_sample = g_sample_plan.next;
      was_active = true;
    }
  }
  for (;;) {
    beat(Job::Trip);
    // Every 100 ms until this wake's sample is in: the chip waits on it.
    if (ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(pm_is_done(Duty::Trip) && !trip_sample_waiting(nullptr) ? 1000 : 100))) {
#if MCOLD_DOOR
      DoorState s;
      uint32_t lasted = 0;
      if (door_settle(&s, &lasted)) {
        printf("[door] %s (was the other way for %lu ms)\n",
               door_state_name(s), (unsigned long)lasted);
        fflush(stdout);
        trip_note_door(s, lasted);
      }
#endif
    }
    trip_tick();

    TripStatus st;
    trip_status(&st);
    const uint32_t t = now_ms();
    if (st.active && !was_active) {
      // Just started or resumed: the first sample is due now, but not
      // before the first temperature reading since boot has come in --
      // right after a reset that is about a second away, and a sample
      // written before it would record "no data" for no reason. Ten
      // seconds is the limit: a probe that never answers must not stop
      // the sample that says so.
      if (!st.temp_read_since_boot && uptime_ms() < FIRST_SAMPLE_WAIT_MS) continue;
      next_sample = t;
    }
    was_active = st.active;
    const uint32_t period = (uint32_t)config().sample_period_s * 1000;
    bool due = st.active && (int32_t)(t - next_sample) >= 0;
    // A sample is this wake's reading: wait for it (ten seconds at most,
    // the probe that never answers still gets its "no data" sample).
    if (due && !st.temp_read_since_boot && uptime_ms() < FIRST_SAMPLE_WAIT_MS) continue;
    if (due) {
      trip_sample();
      // On the grid, not from now: the wake takes a second, and adding
      // it to every period would walk the samples later all trip long.
      next_sample += period;
      if ((int32_t)(t - next_sample) >= 0 || (int32_t)(next_sample - t) > (int32_t)period) {
        next_sample = t + period;      // fell behind (or the period changed)
      }
      due = false;
    }
    // A sample held for its position (decided 2026-12-17): written when a
    // fix comes, when the session ends without one, or a minute on. The
    // temperature and the time are the sample's own either way.
    uint32_t taken = 0;
    bool held = trip_sample_waiting(&taken);
    if (held) {
      GnssFix f;
      const bool fix = gnss_last_fix(&f) && f.valid && f.at_ms &&
                       (int32_t)(f.at_ms - taken) >= 0;
      const bool session = g_gnss_on || gnss_first_pending();
      if (fix || !session || now_ms() - taken >= TRIP_GNSS_WAIT_MS) {
        if (!fix) {
          printf("[trip] sample written without a new fix (%s, waited %lu s)\n",
                 session ? "a minute passed" : "no GNSS session",
                 (unsigned long)((now_ms() - taken) / 1000));
        } else {
          printf("[trip] sample written with the fix that came %lu s after it\n",
                 (unsigned long)((f.at_ms - taken) / 1000));
        }
        fflush(stdout);
        trip_sample_commit();
        held = false;
      }
    }
    if (st.active) g_sample_plan = {SAMPLE_PLAN_MAGIC, st.id, next_sample};
    uint32_t wake = st.active ? next_sample : 0;
    const uint32_t check = trip_next_check();
    if (check && (!wake || (int32_t)(check - wake) < 0)) wake = check;
    pm_next(Duty::Trip, wake);
    if (!held) pm_done(Duty::Trip);
  }
}

void print_health(void) {
  printf("\n  %-9s %-9s %7s %7s %10s\n", "device", "state", "ok", "fail",
         "last ok");
  for (int i = 0; i < (int)Dev::Count; i++) {
    const Dev d = (Dev)i;
    const DevHealth *h = health_get(d);
    if (!h) continue;
    char age[16] = "never";
    if (h->last_ok_ms) {
      snprintf(age, sizeof(age), "%lus",
               (unsigned long)((now_ms() - h->last_ok_ms) / 1000));
    }
    printf("  %-9s %-9s %7lu %7lu %10s\n", health_name(d),
           health_state_name(h->state), (unsigned long)h->ok_count,
           (unsigned long)h->fail_count, age);
  }
  if (g_temp_valid) {
    printf("\n  temperature  %.2f C  (%s)\n", g_temp_c, temp_sensor_name(temp_sensor()));
  } else {
    printf("\n  temperature  -- (%s; %s)\n", temp_status_name(g_temp_status),
           temp_sensor_name(temp_sensor()));
  }
  struct tm tmv;
  if (rtc_get(&tmv)) {
    printf("  clock        %04d-%02d-%02d %02d:%02d:%02d  source %s%s\n",
           tmv.tm_year + 1900, tmv.tm_mon + 1, tmv.tm_mday, tmv.tm_hour,
           tmv.tm_min, tmv.tm_sec, rtc_source_name(rtc_source()),
           rtc_time_valid() ? "" : "  <- NOT USABLE for timestamps");
    printf("  RTC cell     %s%s (Control_3 was 0x%02X at boot)\n",
           rtc_backup_low() ? "LOW or absent" : "ok",
           rtc_ran_on_backup() ? ", carried the clock through a power-off" : "",
           rtc_control3_at_boot());
  } else {
    printf("  clock        no answer\n");
  }
  TimeStamp ts;
  time_now(&ts);
  printf("  order        boot %lu, %lu ms\n", (unsigned long)ts.boot,
         (unsigned long)ts.tick_ms);

  const PowerStatus &p = g_power;
  if (p.cell_valid) {
    printf("  cell         %.3f V  %.1f %% shown, %.1f %% gauge  %+.2f %%/hr\n",
           p.cell_volts, p.soc_percent, p.gauge_percent, p.rate_percent_hr);
  } else if (p.cell_absent) {
    printf("  cell         no battery (%.3f V is the charger's output)\n", p.cell_volts);
  } else {
    printf("  cell         -- (fuel gauge did not answer)\n");
  }
  if (p.current_valid) {
    printf("  battery      %+.1f mA  %s\n", p.battery_ma,
           p.battery_ma >= 0 ? "into the cell" : "out of the cell");
  } else {
    printf("  battery      -- (current monitor did not answer)\n");
  }
  if (p.charger_valid) {
    printf("  charger      %s, input %s, power-good %d\n",
           charge_state_name(p.charge), vbus_type_name(p.vbus), p.power_good);
    printf("  side light   %s\n", chargeled_name(chargeled_mode()));
#if MCOLD_DOOR
    printf("  door         %s\n", door_state_name(door_state()));
#endif
    if (p.watchdog_expired) {
      printf("               WATCHDOG expired: the charger reset its own"
             " registers\n");
    }
  } else {
    printf("  charger      -- (did not answer)\n");
  }

  int ok, deg, fail, unk;
  health_summary(&ok, &deg, &fail, &unk);
  printf("\n  %d ok, %d degraded, %d failed, %d not tried\n", ok, deg, fail,
         unk);
  for (int i = 0; i < (int)Rail::Count; i++) {
    const Rail r = (Rail)i;
    printf("  rail %-8s %s  %d holder%s\n", rail_name(r),
           rail_is_on(r) ? "on " : "off", rail_users(r),
           rail_users(r) == 1 ? "" : "s");
  }
  printf("\n");
  fflush(stdout);
}

void print_tasks(void) {
  printf("\n");
  for (int i = 0; i < (int)Job::Count; i++) {
    printf("  %-9s %8lu passes\n", g_beats[i].name,
           (unsigned long)g_beats[i].count);
  }
  printf("  free heap %u B, lowest ever %u B\n",
         (unsigned)esp_get_free_heap_size(),
         (unsigned)esp_get_minimum_free_heap_size());
  // The least stack each task has had left: the TinyUSB task overflowed
  // its 4 KB once (0.7.0-dev.13), with no warning beforehand.
  static const char *const STACKS[] = {"sensors", "power", "gnss", "nfc", "trip",
                                       "console", "super", "uplink", "TinyUSB",
                                       "display", "ble", "indicate"};
  printf("  stack never used:");
  for (const char *n : STACKS) {
    TaskHandle_t h = xTaskGetHandle(n);
    if (h) printf(" %s %u", n, (unsigned)uxTaskGetStackHighWaterMark(h));
  }
  printf(" B\n\n");
  fflush(stdout);
}

void print_version(void) {
  const esp_app_desc_t *app = esp_app_get_description();
  char sha[17];
  esp_app_get_elf_sha256(sha, sizeof(sha));
  printf("\n  firmware   %s\n", app->version);
  printf("  esp-idf    %s\n", app->idf_ver);
  printf("  elf sha256 %s...\n\n", sha);
}

void print_accel(void) {
  AccelSample a;
  if (g_accel_up && accel_read(&a)) {
    printf("\n  x %+8.1f  y %+8.1f  z %+8.1f mg   |a| %.0f mg\n", a.x_mg,
           a.y_mg, a.z_mg, a.magnitude_mg);
    printf("  (at rest |a| should be close to 1000 whatever the orientation)\n");
    printf("  face up %s%s\n", face_name(face_of(a)),
           config().tap_test ? "   (tap_test on: double tap = command)" : "");
  } else {
    printf("\n  accelerometer did not answer\n");
  }
  const uint32_t last = accel_last_event_ms();
  printf("  %lu motion events (%lu during the buzzer, ignored)",
         (unsigned long)(accel_event_count() - g_motion_blanked),
         (unsigned long)g_motion_blanked);
  if (last) printf(", last %lu s ago", (unsigned long)((now_ms() - last) / 1000));
  printf("   INT1 %s\n\n", accel_int_level() ? "HIGH" : "low");
}

void print_gnss(void) {
  GnssStats st;
  gnss_stats(&st);
  printf("\n  module     %s, %lu sessions\n", gnss_is_on() ? "on" : "off",
         (unsigned long)st.sessions);
  printf("  received   %lu bytes, %lu good sentences, %lu bad checksums\n",
         (unsigned long)st.bytes, (unsigned long)st.sentences,
         (unsigned long)st.bad_checksum);
  if (st.bad_checksum > st.sentences) {
    printf("             more bad than good: suspect the baud rate\n");
  }
  for (int i = 0; i < 2; i++) {
    const GnssMemo &m = i ? g_gnss_memo : g_gnss_before;
    if (m.magic != GNSS_MEMO_MAGIC || (i == 0 && m.boot == time_boot_count())) continue;
    printf("  %s %lu s, best %u in view, %u heard, SNR %u dB-Hz",
           i ? "this boot   " : "before reset", (unsigned long)m.seconds,
           m.in_view, m.heard, m.best_snr);
    if (m.fix) printf(", FIX %.6f, %.6f, %u sats", m.lat, m.lon, m.sats);
    printf("\n");
  }
  GnssSky k;
  gnss_sky(&k);
  if (k.at_ms) {
    printf("  sky        %u in view, %u heard, best SNR %u dB-Hz  (%lu s ago)\n",
           k.in_view, k.heard, k.best_snr,
           (unsigned long)((now_ms() - k.at_ms) / 1000));
    printf("             a fix generally needs four or more heard above"
           " ~30 dB-Hz\n");
  }
  GnssFix f;
  if (!gnss_last_fix(&f)) {
    printf("  position   none yet\n\n");
    return;
  }
  printf("  position   %.6f, %.6f   %u sats  hdop %.1f\n", f.lat_deg, f.lon_deg,
         f.sats, f.hdop);
  printf("             %lu s old -- the last known position, not the"
         " current one\n\n",
         (unsigned long)((now_ms() - f.at_ms) / 1000));
}

// The SN the factory gave the box (NVS "sys"/"sn"); until one is set,
// bring-up's MCOLD-xxxx from the MAC. iOS cannot see a BLE MAC, so this
// name is how the app finds the box after reading the tag.
bool sn_valid(const char *s) {
  const size_t n = strlen(s);
  if (n < 4 || n >= SN_LEN) return false;
  for (size_t i = 0; i < n; i++) {
    const char c = s[i];
    if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
          c == '-' || c == '_' || c == '.')) {
      return false;
    }
  }
  return true;
}

void device_sn(char *out, size_t n) {
  nvs_handle_t h;
  if (nvs_open("sys", NVS_READONLY, &h) == ESP_OK) {
    char s[SN_LEN] = "";
    size_t len = sizeof(s);
    const bool ok = nvs_get_str(h, "sn", s, &len) == ESP_OK && sn_valid(s);
    nvs_close(h);
    if (ok) {
      snprintf(out, n, "%s", s);
      return;
    }
  }
  uint8_t m[6] = {0};
  esp_read_mac(m, ESP_MAC_WIFI_STA);
  snprintf(out, n, "MCOLD-%02X%02X", m[4], m[5]);
}

bool sn_store(const char *s) {
  // The label's pattern, exactly (logrow.h): a typo is refused here, not
  // found later in a file name or on the server.
  if (!sn_valid(s) || !sn_pattern_ok(s)) return false;
  nvs_handle_t h;
  if (nvs_open("sys", NVS_READWRITE, &h) != ESP_OK) return false;
  const bool ok = nvs_set_str(h, "sn", s) == ESP_OK && nvs_commit(h) == ESP_OK;
  nvs_close(h);
  return ok;
}

void print_nfc(void) {
  uint8_t uid[8];
  if (!nfc_uid(uid)) {
    printf("\n  tag did not answer\n\n");
    return;
  }
  printf("\n  UID        ");
  for (int i = 0; i < 8; i++) printf("%02X", uid[i]);
  printf("   IC_REF 0x%02X\n", nfc_ic_ref());
  printf("  taps       %lu since boot\n", (unsigned long)nfc_tap_count());
  // The whole record, so what a phone will read can be checked here.
  uint8_t b[128];
  if (nfc_read_user(0, b, sizeof(b))) {
    printf("  record     ");
    for (size_t i = 0; i < sizeof(b) && b[i] != 0xFE; i++) {
      if (b[i] >= 32 && b[i] < 127) putchar((char)b[i]);
    }
    printf("\n");
  }
  printf("  key        %s\n\n", auth_published() ? "on the tag, in force"
                                                 : "not yet on the tag: AUTH will refuse");
}

// ---- trip log ----------------------------------------------------------

FlashIf g_log_flash;
bool g_log_up = false;

// Records written from the console go to this trip and only this trip,
// so bench testing can never mix into a real one. P3 allocates real
// trip ids from a counter, which will never reach this value.
const uint32_t BENCH_TRIP = 0xBE5C0001;

void log_start(void) {
  const uint32_t t0 = now_ms();
  g_log_up = flashlog_partition(&g_log_flash) && flashlog_init(&g_log_flash);
  flashlog_set_cap(TRIP_LOG_CAP_BYTES / LOG_SECTOR);
  if (g_log_up) {
    printf("[log] %lu sectors scanned in %lu ms\n",
           (unsigned long)(g_log_flash.size / LOG_SECTOR),
           (unsigned long)(now_ms() - t0));
  } else {
    printf("[log] trip_log partition missing or unreadable: NOTHING WILL BE"
           " LOGGED\n");
  }
}

void print_log(void) {
  if (!g_log_up) {
    printf("\n  trip log not available\n\n");
    return;
  }
  LogStats s;
  flashlog_stats(&s);
  printf("\n  sectors    %lu (cap; partition %lu): %lu in use, %lu free, %lu dirty (reusable)\n",
         (unsigned long)s.sectors, (unsigned long)s.partition, (unsigned long)s.used,
         (unsigned long)s.free, (unsigned long)s.dirty);
  {
    TripRoom r;
    trip_room(&r);
    printf("  new trip   needs %lu sectors (%lu days): %lu free, %lu in trips on the server%s",
           (unsigned long)r.need, (unsigned long)TRIP_ROOM_DAYS, (unsigned long)r.free,
           (unsigned long)r.reclaimable,
           r.n ? "; LOG_FULL unless" : r.free < r.need ? "; those go first" : "; fine");
    if (r.n) printf(" %d unsent trip(s) go%s", r.n, r.enough ? "" : " (not enough)");
    printf("\n");
  }
  printf("  space      %lu of %lu records' worth used (%.1f%%)\n",
         (unsigned long)(s.used * LOG_SLOTS),
         (unsigned long)(s.sectors * LOG_SLOTS),
         100.0 * s.used / (s.sectors ? s.sectors : 1));
  // At the configured sample period, how long the free space lasts
  // with nothing uploaded: the offline-capacity question of §9.3.
  const double days = (double)(s.free + s.dirty) * LOG_SLOTS *
                      config().sample_period_s / 86400.0;
  printf("  offline    about %.0f days of samples at one per %ld s"
         " (samples only)\n",
         days, (long)config().sample_period_s);
  const TripList t;
  printf("  trips      %d%s", t.n, t.n > 8 ? ", the newest 8:" : "");
  for (int i = t.n > 8 ? t.n - 8 : 0, k = 0; i < t.n; i++, k++) {
    uint32_t last = 0;
    const bool any = flashlog_last_seq(t.id[i], &last);
    printf("%s%08lX (%s%lu)", k ? ", " : "  ", (unsigned long)t.id[i],
           any ? "last seq " : "no records", any ? (unsigned long)last : 0UL);
  }
  printf("\n\n");
}

void log_bench_write(int n) {
  if (n < 1 || n > 2000) {
    printf("  log write N   (1..2000)\n");
    return;
  }
  const uint32_t t0 = now_ms();
  int ok = 0;
  LogErr e = LogErr::Ok;
  for (int i = 0; i < n; i++) {
    uint8_t p[32];
    uint32_t seq = 0;
    uint32_t last;
    const uint32_t next = flashlog_last_seq(BENCH_TRIP, &last) ? last + 1 : 0;
    for (int k = 0; k < (int)sizeof(p); k++) p[k] = (uint8_t)(next + k);
    e = flashlog_append(BENCH_TRIP, 0x7F, p, sizeof(p), &seq);
    if (e != LogErr::Ok) break;
    ok++;
    if (i % 50 == 49) beat(Job::Console);
  }
  printf("  %d of %d written in %lu ms%s%s\n", ok, n,
         (unsigned long)(now_ms() - t0), e == LogErr::Ok ? "" : ", stopped: ",
         e == LogErr::Ok ? "" : log_err_name(e));
}

bool bench_visit(const LogRecord &r, void *ctx) {
  uint32_t *bad = (uint32_t *)ctx;
  bool ok = r.len == 32 && r.type == 0x7F;
  for (int k = 0; k < 32 && ok; k++) ok = r.payload[k] == (uint8_t)(r.seq + k);
  if (!ok) (*bad)++;
  return true;
}

void log_bench_read(void) {
  uint32_t bad = 0, torn = 0;
  const uint32_t t0 = now_ms();
  const uint32_t n = flashlog_read(BENCH_TRIP, 0, bench_visit, &bad, &torn);
  printf("  %lu records, %lu wrong, %lu torn slots, read in %lu ms\n",
         (unsigned long)n, (unsigned long)bad, (unsigned long)torn,
         (unsigned long)(now_ms() - t0));
}

// ---- trip console ------------------------------------------------------

void print_trip(void) {
  TripStatus s;
  trip_status(&s);
  if (!s.active) {
    printf("\n  no trip running");
    if (s.id) {
      printf("; last was %s (%08lu #%u)", s.trip_id[0] ? s.trip_id : "no trip_id",
             (unsigned long)s.trip_date, (unsigned)s.trip_number);
    }
    printf("\n  deleted to make room since new: %lu\n\n",
           (unsigned long)s.lost_trips);
    return;
  }
  const TripParams &p = s.params;
  printf("\n  trip_id    %s, running\n  trip_date  %08lu, number %u\n",
         s.trip_id[0] ? s.trip_id : "(none: from before trip_id)",
         (unsigned long)s.trip_date, (unsigned)s.trip_number);
  printf("  alarms at  below %.1f C or above %.1f C, after %u s,"
         " clear %.1f C inside\n",
         p.low_c10 / 10.0, p.high_c10 / 10.0, p.dwell_s, p.hyst_c10 / 10.0);
#if MCOLD_DOOR
  printf("             door open over %u s%s\n", p.door_alarm_s,
         p.door_alarm_s ? "" : " (off)");
#endif
  printf("  samples    %lu, one per %ld s\n", (unsigned long)s.samples,
         (long)config().sample_period_s);
  if (s.have_temp) {
    printf("  range      %.2f .. %.2f C\n", s.min_c100 / 100.0, s.max_c100 / 100.0);
  }
#if MCOLD_DOOR
  printf("  door       opened %u times\n", s.door_opens);
#endif
  printf("  motion     %lu events\n", (unsigned long)s.motion_events);
  printf("  alarms     %u raised", s.alarms_raised);
  if (s.alarms_active) {
    printf(", active:");
    for (int a = 0; a < AL_COUNT; a++) {
      if (s.alarms_active & (1u << a)) printf(" [%s]", alarm_name((uint8_t)a));
    }
    printf("%s", s.acked ? " (acknowledged)" : "");
  }
  printf("\n\n");
}

// One row per line, decoded per record.h.
bool dump_visit(const LogRecord &r, void *) {
  LogRow row;
  RowHeader h;
  RowSummary sum;
  if (!row_decode(r.type, r.payload, r.len, &row, &h, &sum)) {
    printf("  %5lu  type %02X, %u bytes (old record format)\n", (unsigned long)r.seq, r.type,
           r.len);
    return true;
  }
  char when[24] = "no time", al[40], det[40];
  if (row.time_q) row_time_str(row.utc, config().tz_offset_min, when, sizeof(when));
  row_alarm_str(row.alarms, al, sizeof(al));
  row_detail_str(row, det, sizeof(det));
  printf("  %5lu  %-19s %-12s", (unsigned long)r.seq, when, row_event_name(row.event));
  if (row.temp_c100 != I16_NONE) printf(" %6.2f C", row.temp_c100 / 100.0);
  else printf("   --   ");
  printf("  m%-3u b%s%u%%  %s  %s", row.motion, row.battery == 0xFF ? "-" : "",
         row.battery == 0xFF ? 0 : row.battery, row_gnss_name(row.gnss), row_link_name(row.internet));
  if (al[0]) printf("  [%s]", al);
  if (det[0]) printf("  %s", det);
  if (h.valid) printf("  tempmin %.1f tempmax %.1f", h.tempmin_c10 / 10.0, h.tempmax_c10 / 10.0);
  if (sum.valid) printf("  %lu samples", (unsigned long)sum.samples);
  printf("\n");
  return true;
}

// The trip as the CSV file it will be (logrow.h): header line, then rows.
struct CsvCtx {
  RowHeader h;
  char sn[SN_LEN];
};
bool csv_visit(const LogRecord &r, void *ctx) {
  CsvCtx *c = (CsvCtx *)ctx;
  LogRow row;
  RowHeader h;
  if (!row_decode(r.type, r.payload, r.len, &row, &h, nullptr)) return true;
  if (h.valid) c->h = h;
  char line[400];
  row_csv(row, r.seq, c->sn, c->h, config().tz_offset_min, line, sizeof(line));
  printf("%s\n", line);
  return true;
}

void trip_dump(int n) {
  const uint32_t id = trip_last_id();
  uint32_t last;
  if (!id || !flashlog_last_seq(id, &last)) {
    printf("  no trip records\n");
    return;
  }
  if (n < 1) n = 15;
  const uint32_t from = last + 1 > (uint32_t)n ? last + 1 - (uint32_t)n : 0;
  printf("\n  trip %08lX, records %lu..%lu\n", (unsigned long)id,
         (unsigned long)from, (unsigned long)last);
  flashlog_read(id, from, dump_visit, nullptr, nullptr);
  printf("\n");
}

// The whole trip (the last, or `id`) as CSV, with the file name it gets.
struct FirstRow {
  LogRow r;
  RowHeader h;
  bool have;
};
bool first_row(const LogRecord &r, void *ctx) {
  FirstRow *f = (FirstRow *)ctx;
  f->have = row_decode(r.type, r.payload, r.len, &f->r, &f->h, nullptr) && f->h.valid;
  return false;
}

void trip_csv(uint32_t id) {
  if (!id) id = trip_last_id();
  CsvCtx c = {};
  device_sn(c.sn, sizeof(c.sn));
  FirstRow f = {};
  flashlog_read(id, 0, first_row, &f, nullptr);
  if (!f.have) {
    printf("  trip %08lX: no rows in this format\n", (unsigned long)id);
    return;
  }
  char name[48], head[200];
  row_file_name(c.sn, f.h, f.r, id, config().tz_offset_min, name, sizeof(name));
  row_csv_header(head, sizeof(head));
  printf("# %s\n%s\n", name, head);
  flashlog_read(id, 0, csv_visit, &c, nullptr);
}

// The same rows as the server gets them over MQTT (row_json), one per line.
bool json_visit(const LogRecord &r, void *ctx) {
  CsvCtx *c = (CsvCtx *)ctx;
  LogRow row;
  RowHeader h;
  if (!row_decode(r.type, r.payload, r.len, &row, &h, nullptr)) return true;
  if (h.valid) c->h = h;
  cJSON *o = row_json(row, r.seq, c->sn, c->h, config().tz_offset_min);
  char *s = cJSON_PrintUnformatted(o);
  if (s) printf("%s\n", s);
  free(s);
  cJSON_Delete(o);
  return true;
}

void trip_json(uint32_t id) {
  if (!id) id = trip_last_id();
  CsvCtx c = {};
  device_sn(c.sn, sizeof(c.sn));
  // The first batch's head as the server gets it (uplink.cpp send_batch),
  // then every row of the trip, though the box sends 20 to a message.
  RowHeader h;
  uint32_t last;
  if (trip_info(id, &h) && flashlog_last_seq(id, &last)) {
    char u[37];
    uuid_str(h.uuid, u);
    printf("{\"sn\":\"%s\",\"trip_id\":\"%s\",\"trip_date\":\"%08lu\",\"trip_number\":%u,"
           "\"part\":1,\"parts\":%lu,\"from\":0,\"to\":%lu,\"last\":%s,\"rows\":[...]}\n",
           c.sn, u, (unsigned long)h.date, (unsigned)h.number, (unsigned long)(last / 20 + 1),
           (unsigned long)(last < 19 ? last : 19), last < 20 ? "true" : "false");
  }
  flashlog_read(id, 0, json_visit, &c, nullptr);
}

// Settings that take effect the moment they are stored, from the console
// or the app alike; the rest are read where they are used.
void config_changed(const char *key, int32_t v) {
  settings_touch();     // the app's settings page follows
  if (!strcmp(key, "accel_wake_ths") && g_accel_up) {
    accel_set_threshold((uint8_t)v);
  } else if (!strcmp(key, "tap_test")) {
    AccelEvent pending;
    g_accel_up = accel_begin((uint8_t)config().accel_wake_ths, &pending, v != 0);
    printf("  double tap = command: %s\n", v ? "on (lying normal: trip, left: screen, "
                                               "right: GNSS)" : "off");
  } else if (!strcmp(key, "led_bright_pct")) {
    leds_set_brightness((int)v);
  } else if (!strcmp(key, "led_front_pct")) {
    leds_set_front_brightness((int)v);
  } else if (!strncmp(key, "epd_inset_", 10)) {
    display_apply_insets();
    display_refresh();
  }
}

// "SSID PASS", or "\"SSID WITH SPACES\" PASS". False if there is no SSID.
bool wifi_args(const char *s, char *ssid, size_t sn, char *pass, size_t pn) {
  while (*s == ' ') s++;
  size_t i = 0;
  if (*s == '"') {
    s++;
    while (*s && *s != '"' && i + 1 < sn) ssid[i++] = *s++;
    if (*s == '"') s++;
  } else {
    while (*s && *s != ' ' && i + 1 < sn) ssid[i++] = *s++;
  }
  ssid[i] = 0;
  while (*s == ' ') s++;
  snprintf(pass, pn, "%s", s);
  return i > 0;
}

void print_sync(void) {
  NetStatus n;
  net_status(&n);
  printf("\n  Wi-Fi      ");
  if (!n.configured) printf("no networks (wifi add SSID PASS)\n");
  else if (net_off()) printf("off (wifi on, or a reboot, to join again)\n");
  else if (n.connected) printf("%s, %s, %d dBm\n", n.ssid, n.ip, n.rssi);
  else printf("not connected (%lu attempts)\n", (unsigned long)n.reconnects);
  printf("  known      ");
  for (int i = 0; i < n.known; i++) {
    char s[33];
    if (net_known(i, s, sizeof(s))) printf("%s%s", i ? ", " : "", s);
  }
  printf("%s\n", n.known ? "" : "none");
  UplinkStatus u;
  uplink_status(&u);
  printf("  broker     ");
  if (!u.configured) printf("not set up (mqtt set HOST PORT USER PASS)\n");
  else printf("%s:%u, %s\n", u.host, u.port, u.connected ? "connected" : "not connected");
  printf("  upload     %lu batches sent, %lu ACKs from the server", (unsigned long)u.batches_sent,
         (unsigned long)u.acks);
  if (u.acks_rejected) printf(", %lu rejected", (unsigned long)u.acks_rejected);
  printf("\n  pending    %lu records not yet confirmed stored\n", (unsigned long)u.records_pending);
  if (u.last_ack_ms) {
    printf("  last ACK   %lu s ago\n", (unsigned long)((now_ms() - u.last_ack_ms) / 1000));
  }
  printf("\n");
}

void print_ble(void) {
  BleStatus b;
  ble_status(&b);
  printf("\n  BLE        %s, %s\n", b.enabled ? "enabled" : "off",
         b.connected ? "connected" : b.advertising ? "advertising" : "quiet");
  if (b.connected) {
    printf("  session    %s, MTU %u\n",
           b.authorized ? "authorized (AUTH with the tag's key)" : "read-only, no AUTH yet",
           b.mtu);
  }
  printf("  requests   %lu over BLE since boot\n\n", (unsigned long)b.requests);
}

// The protocol from the console: whoever has the cable has the box, so
// the request runs as authorized.
void rpc_command(const char *json) {
  RpcSession console = {};
  console.authorized = true;
  console.console = true;
  char *resp = rpc_handle(json, strlen(json), &console);
  printf("  %s\n", resp);
  free(resp);
}

// ---- display bench ------------------------------------------------------

EXT_RAM_BSS_ATTR Canvas g_canvas;   // demo pages; in PSRAM, as the live one is

void screen_command(const char *args) {
  if (!*args || !strcmp(args, "live")) {
    display_refresh();
    printf("  live display, redrawing now\n");
    return;
  }
  if (!strcmp(args, "cal")) {
    // Measuring the bezel: count the frames visible on each side, then
    // config set epd_inset_t/b/l/r to (6 - count) x 3 for that side.
    display_hold(true);
    scr_calibrate(g_canvas);
    const bool ok = display_show(g_canvas);
    printf("  %s: count the frames on each side; inset = (6 - frames) x 3 px\n"
           "  config set epd_inset_t|b|l|r N, then 'screen' to go back (or wait 5 min)\n",
           ok ? "calibration frames shown" : "PANEL DID NOT ANSWER");
    return;
  }
  if (!strncmp(args, "rot ", 4)) {
    display_set_rotation(atoi(args + 4));
    printf("  rotation %d (screen live to redraw)\n", display_rotation());
    return;
  }
  const int p = atoi(args);
  if (p < 0 || p >= SCR_DEMO_PAGES || (*args < '0' || *args > '9')) {
    printf("  screen | screen N (0..%d, design demo) | screen rot 1|3\n",
           SCR_DEMO_PAGES - 1);
    return;
  }
  // Demo pages hold the live display off until 'screen' or 'screen live',
  // or for five minutes (display.h).
  display_hold(true);
  scr_demo(g_canvas, p);
  const uint32_t t0 = now_ms();
  const bool ok = display_show(g_canvas);
  printf("  %s: %s, BUSY %lu ms, %lu ms in all  (screen live to go back, or wait 5 min)\n",
         scr_demo_name(p), ok ? "shown" : "PANEL DID NOT ANSWER",
         (unsigned long)epd_last_refresh_ms(), (unsigned long)(now_ms() - t0));
}

void trip_command(const char *args) {
  if (!*args) {
    print_trip();
  } else if (!strncmp(args, "start", 5)) {
    // trip start [LOW HIGH [HYST DWELL]], in C and seconds; 2..8 C by
    // default, the hysteresis and dwell from the config (alarm_*). In the
    // product the app sends only low and high at START.
    float lo = 2, hi = 8, hyst = config().alarm_hyst_c10 / 10.0f;
    int dwell = (int)config().alarm_dwell_s;
    // sscanf gives EOF (-1) for no arguments at all: that means defaults.
    const int k = sscanf(args + 5, "%f %f %f %d", &lo, &hi, &hyst, &dwell);
    if (k == 1) {
      printf("  trip start [LOW HIGH [HYST DWELL_S]]   e.g. trip start 2 8\n");
      return;
    }
    TripParams p = {(int16_t)lroundf(lo * 10), (int16_t)lroundf(hi * 10),
                    (uint16_t)lroundf(hyst * 10), (uint16_t)dwell, 0};
    uint32_t id = 0;
    const TripErr e = trip_start(p, &id);
    if (e == TripErr::Ok) {
      printf("  trip %08lX started: alarms below %.1f or above %.1f C\n",
             (unsigned long)id, lo, hi);
    } else {
      printf("  not started: %s\n", trip_err_name(e));
    }
  } else if (!strcmp(args, "stop")) {
    const TripErr e = trip_stop(1);
    printf("  %s\n", e == TripErr::Ok ? "trip stopped" : trip_err_name(e));
  } else if (!strcmp(args, "ack")) {
    trip_ack_alarms();
    printf("  alarms acknowledged (they stay in the log)\n");
  } else if (!strncmp(args, "dump", 4)) {
    trip_dump(atoi(args + 4));
  } else if (!strncmp(args, "csv", 3)) {
    trip_csv((uint32_t)strtoul(args + 3, nullptr, 0));
  } else if (!strncmp(args, "json", 4)) {
    trip_json((uint32_t)strtoul(args + 4, nullptr, 0));
  } else if (!strncmp(args, "fill ", 5)) {
    // Test only: N sample rows now, all with this moment's readings, so a
    // long trip (the drive's 64-row checkpoints) takes seconds, not hours.
    const int n = atoi(args + 5);
    if (n < 1 || n > 500) {
      printf("  trip fill N (1..500): N sample rows now, for testing\n");
      return;
    }
    for (int i = 0; i < n; i++) {
      trip_sample();
      if (i % 50 == 49) beat(Job::Console);
    }
    TripStatus st;
    trip_status(&st);
    printf("  %d sample rows written; %lu samples in this trip\n", n,
           (unsigned long)st.samples);
  } else {
    printf("  trip | trip start LOW HIGH | trip stop | trip ack | trip dump [N] | trip csv [ID]\n");
  }
}

// The very last word, after the rails are off and the pins held: the
// accelerometer latches an "event" from that switching itself (seen as
// motion wakes 0 s after going to sleep, 2026-10-03), so whatever is
// latched now is ours and is dropped, not counted. INT1 is low after.
void before_sleep_quiet(void) {
  // With tap_test, INT1 carries double taps alone, and switching rails
  // makes none: what is latched is a knock, left for the wake it causes
  // (pm arms the pin even when it is already high, in that mode).
  if (config().tap_test) return;
  if (g_accel_up && accel_int_level()) {
    AccelEvent ev;
    accel_take_event(&ev);
    g_motion_blanked++;
  }
}

// The last word before deep sleep, from the pm task.
void before_sleep(void) {
  // Motion that came in while awake and was not yet read is real: count it.
  if (g_accel_up && accel_int_level()) {
    AccelEvent ev;
    if (accel_take_event(&ev) && !buzzer_recent(BUZZER_BLANK_MS)) {
      note_motion(ev);
      handle_tap(ev);    // a knock that came just before sleep (tap_test)
    }
  }
  trip_before_sleep();
  net_stop();
  soc_before_sleep(false);
  power_sleep(config().sleep_meas != 0);
}

// Bench: battery current, sampled for a while, with min/mean/max.
void amps(int seconds) {
  if (seconds < 1) seconds = 1;
  if (seconds > 60) seconds = 60;
  float lo = 1e9f, hi = -1e9f, sum = 0;
  int n = 0;
  for (uint32_t end = uptime_ms() + (uint32_t)seconds * 1000; (int32_t)(uptime_ms() - end) < 0;) {
    float ma;
    if (power_battery_ma(&ma)) {
      ma = -ma;                  // out of the cell, as the box draws it
      if (ma < lo) lo = ma;
      if (ma > hi) hi = ma;
      sum += ma;
      n++;
    }
    vTaskDelay(pdMS_TO_TICKS(40));
    beat(Job::Console);
  }
  if (n) {
    printf("  drawn from the cell over %d s: mean %.1f mA, min %.1f, max %.1f (%d readings)\n",
           seconds, sum / n, lo, hi, n);
  } else {
    printf("  current monitor did not answer\n");
  }
}


void print_help(void) {
  printf("\n  health          every device, its state, and the readings\n");
  printf("  tasks           heartbeats and heap\n");
  printf("  version         firmware version and image hash\n");
  printf("  accel           XYZ now, and the motion event count\n");
  printf("  gnss            receiver statistics and last fix\n");
  printf("  nfc             tag identity, taps, first bytes of memory\n");
  printf("  led I R G B     light pixel I (0-3) for a second\n");
  printf("  ledtest [S] [N] side red, left green, middle blue, right white;\n");
  printf("                  S seconds each (4), N rounds (1)\n");
  printf("  beep MS         sound the buzzer\n");
  printf("  config          every setting, its range and default\n");
  printf("  config set K V  change one setting (stored in NVS)\n");
  printf("  config reset    every setting back to its default\n");
  printf("  reboot          restart the firmware\n");
  printf("  log             trip log: sectors, trips, space\n");
  printf("  logtest         power-cut tests against a RAM image\n");
  printf("  log write N     append N records to the bench trip\n");
  printf("  log read        check the bench trip's records\n");
  printf("  log erase       delete the bench trip\n");
  printf("  trip            the running trip: alarms, samples, counts\n");
  printf("  trip start [L H [HYST DWELL]]  start a trip; alarms below L /\n");
  printf("                  above H C (default 2..8), clear HYST inside,\n");
  printf("                  raise after DWELL s out of range\n");
  printf("  trip stop       end it, with a summary record\n");
  printf("  trip ack        acknowledge alarms (history is kept)\n");
  printf("  trip dump [N]   the last N rows, decoded\n");
  printf("  trip csv [ID]   a trip (the last) as its CSV file, with the file name\n");
  printf("  screen          redraw the e-paper now (live view)\n");
  printf("  screen N        design demo page N (0-13); 'screen' to go back\n");
  printf("  screen rot 1|3  the two landscape orientations\n");
  printf("  screen cal      frames for measuring what the case hides (epd_inset_*)\n");
  printf("  rpc {json}      a protocol request (PROTOCOL.md), as authorized\n");
  printf("  ble [on|off]    BLE state; 'on' advertises for 60 s\n");
  printf("  sleep           power manager: why awake, next wake, recent wakes\n");
  printf("  sleep clear     start the wake record again\n");
  printf("  sleep test S    deep-sleep S seconds now, timer wake only (even on USB)\n");
  printf("  sn [set S]      the device serial number (factory: set, then reboot)\n");
  printf("  factory [on|off] the rack's commands over MQTT (factory line only)\n");
  printf("  debug [on [MIN]|off]  the debug stream to the debug broker (debug.h)\n");
  printf("  debug server set H P [U PW] | clear   the debug broker\n");
  printf("  uplink resend   send every finished trip to the server again\n");
  printf("  wifi off | on   bench: radio off as if no network in reach (RAM only)\n");
  printf("  flash           restart into download mode, for flashing over USB\n");
  printf("  soc             counted state of charge, capacity, anchor\n");
  printf("  soc set P       bench: set the count to P %%\n");
  printf("  amps [S]        battery current for S seconds: mean, min, max\n");
  printf("  hiz [S] | off   bench: charger input off S s (300), box runs on its cell\n");
  printf("  poweroff        bench: the battery-empty switch-off; replug USB to restart\n");
  printf("  ota             firmware slots, update state, base URL\n");
  printf("  ota base URL    where file names from the server are fetched (http/https)\n");
  printf("  ota check [URL|clear]  ask the update server for a newer image now; or\n");
  printf("                  set where to ask; <sn> becomes the SN (default %s)\n", OTA_CHECK_URL);
  printf("  ota FILE|URL [force]  install now; force skips the version and trip\n");
  printf("                  checks, never the signature\n");
  printf("  ota rollback-test  the next new image will not confirm: watch it roll back\n\n");
}

// Walks the pixels in physical order, so a person watching can check
// position and colour together without knowing the chain order.
void led_test(int hold_s, int rounds) {
  if (hold_s < 1) hold_s = 1;
  if (hold_s > 10) hold_s = 10;
  if (rounds < 1) rounds = 1;
  if (rounds > 5) rounds = 5;
  struct Step { int idx; const char *where; uint8_t r, g, b; const char *colour; };
  static const Step S[] = {
      {LED_SIDE, "side", 255, 0, 0, "RED"},
      {LED_CARGO, "front left", 0, 255, 0, "GREEN"},
      {LED_ALIVE, "front middle", 0, 0, 255, "BLUE"},
      {LED_DEVICE, "front right", 255, 255, 255, "WHITE"},
  };
  for (int r = 0; r < rounds; r++) {
    for (const Step &s : S) {
      printf("  %-13s (index %d)  %s\n", s.where, s.idx, s.colour);
      fflush(stdout);
      // Held by renewing a short pulse each second, so the light is
      // still bounded by the pulse limit if this task were to stall.
      for (int k = 0; k < hold_s; k++) {
        leds_pulse(s.idx, s.r, s.g, s.b, 1200);
        vTaskDelay(pdMS_TO_TICKS(1000));
        beat(Job::Console);   // longer than the console's stall limit
      }
      vTaskDelay(pdMS_TO_TICKS(1200));   // dark gap between steps
    }
  }
}

void run_command(char *line) {
  if (!strcmp(line, "health")) print_health();
  else if (!strcmp(line, "tasks")) print_tasks();
  else if (!strcmp(line, "version")) print_version();
  else if (!strcmp(line, "accel")) print_accel();
  else if (!strcmp(line, "gnss")) print_gnss();
  else if (!strncmp(line, "gnss hold", 9)) {
    const int m = atoi(line + 9);
    const int mins = m > 0 && m <= 60 ? m : 10;
    g_gnss_hold_until = now_ms() + (uint32_t)mins * 60000;
    printf("  GNSS kept on for %d min (gnss to see the sky)\n", mins);
  } else if (!strncmp(line, "gnss raw", 8)) {
    const int s = atoi(line + 8);
    gnss_echo((uint32_t)(s > 0 && s <= 120 ? s : 5) * 1000);
    printf("  raw NMEA for %d s%s\n", s > 0 && s <= 120 ? s : 5,
           gnss_is_on() ? "" : " (module is off between sessions: nothing will come)");
  }
  else if (!strcmp(line, "nfc")) print_nfc();
  else if (!strcmp(line, "help")) print_help();
  else if (!strcmp(line, "log")) print_log();
  else if (!strncmp(line, "rpc ", 4)) rpc_command(line + 4);
  else if (!strcmp(line, "ble")) print_ble();
  else if (!strcmp(line, "sleep")) pm_print();
  else if (!strcmp(line, "sn")) {
    char sn[SN_LEN], label[12];
    device_sn(sn, sizeof(sn));
    sn_usb_label(sn, label, sizeof(label));
    printf("  %s   (USB drive %s%s)\n", sn, label,
           sn_pattern_ok(sn) ? "" : "; not the factory pattern");
  } else if (!strcmp(line, "factory")) {
    printf("  factory mode %s\n", factory_mode() ? "on" : "off");
  } else if (!strcmp(line, "factory on") || !strcmp(line, "factory off")) {
    // The line's rack (flasher/docs/firmware-mqtt-rpc.md): on at the dock,
    // off by the box itself at the hand-over (FACTORY_DONE).
    factory_set(line[9] == 'n');
    printf("  factory mode %s\n", factory_mode() ? "on" : "off");
  } else if (!strncmp(line, "sn set ", 7)) {
    // Factory: the name on the label. Everything that carries the SN
    // read it at boot, so it takes effect at the next one.
    if (sn_store(line + 7)) {
      printf("  SN %s stored; reboot to use it everywhere\n", line + 7);
    } else {
      printf("  refused: the label's pattern, e.g. mCDV1-L0169-1069-001\n"
             "  (product+V+version, L+lot+year, month+year, unit 001-999)\n");
    }
  }
  else if (!strcmp(line, "soc")) {
    SocStatus s;
    soc_status(&s);
    if (!s.valid) {
      printf("  not counting yet (no cell reading)\n");
    } else {
      printf("  counted  %.1f %%  %.0f of %.0f mAh (%s)  anchor: %s\n", s.percent,
             s.remaining_mah, s.capacity_mah,
             s.capacity_learned ? "learned" : "rated, config batt_mah", s.anchor);
      if (s.voltage_percent >= 0) printf("  voltage  %.1f %% (OCV table)\n", s.voltage_percent);
      printf("  shown    %s\n", config().soc_source ? "counted" : "voltage, counted on a charger");
      if (s.ocv_percent >= 0) printf("  last rested voltage reads %.0f %%\n", s.ocv_percent);
      if (s.ref_percent >= 0) {
        printf("  capacity measured from the %.0f %% point on%s\n", s.ref_percent,
               s.last_capacity_estimate > 0 ? "" : " (needs a second point 30 % away)");
      }
      if (s.last_capacity_estimate > 0) {
        printf("  last capacity estimate %.0f mAh\n", s.last_capacity_estimate);
      }
      if (s.drawn_since_full_mah >= 0) {
        printf("  drawn since the last full charge: %.0f mAh\n", s.drawn_since_full_mah);
      } else {
        printf("  no full charge seen yet (charge to full to anchor)\n");
      }
    }
  } else if (!strncmp(line, "soc set ", 8)) {
    soc_set((float)atof(line + 8));
    printf("  counted charge set to %.0f %%\n", atof(line + 8));
  }
  else if (!strcmp(line, "poweroff")) {
    // Bench: the battery-empty path, whatever the cell says. The box
    // stays off until USB power is plugged in (unplug and plug back).
    printf("  switching off as if the battery were empty\n");
    battery_off(g_power.cell_valid ? g_power.cell_volts : 0.0f);
  }
  else if (!strncmp(line, "time skew", 9)) {
    // Bench: put the clock N seconds off (forced, over satellite or network
    // time too), to see START_TRIP's clock check set it right. The next
    // network sync undoes it.
    const long n = atol(line + 9);
    TimeStamp t;
    time_now(&t);
    if (t.quality == TimeSource::None) {
      printf("  no time to skew\n");
    } else {
      const time_t s = (time_t)(t.utc_ms / 1000) + n;
      struct tm tm;
      gmtime_r(&s, &tm);
      time_set(&tm, TimeSource::Host, true);
      printf("  clock moved %ld s\n", n);
    }
  }
  else if (!strncmp(line, "tap ths", 7)) {
    // Bench (tap_test): the double-tap threshold, live, for finding one
    // that a knock on the case reaches. Not kept across a reboot.
    const int n = atoi(line + 7);
    if (n && !accel_set_tap_threshold((uint8_t)n)) {
      printf("  tap ths N   (1..31, x 62.5 mg)\n");
    } else {
      printf("  tap threshold %u (%u mg)%s\n", accel_tap_threshold(),
             accel_tap_threshold() * 625 / 10, config().tap_test ? "" : "  (tap_test is off)");
    }
  }
  else if (!strcmp(line, "i2c")) {
    // Bench: what is on the bus. Expected: 18 36 40 42 53 57 68 6B.
    uint8_t found[32];
    int sda = 0, scl = 0;
    const int n = i2c_scan(found, 32, &sda, &scl);
    if (n < 0) {
      printf("  bus busy\n");
    } else {
      printf("  SDA (GPIO%d) %s, SCL (GPIO%d) %s\n  answered:", PIN_SDA,
             sda ? "high" : "LOW -- held down", PIN_SCL, scl ? "high" : "LOW -- held down");
      for (int i = 0; i < n; i++) printf(" %02X", found[i]);
      printf("%s\n  expected: 18 accel, 36 fuel, 40 current, 42 pd, 53/57 nfc, 68 rtc, 6B charger\n",
             n ? "" : " nothing");
    }
  }
  else if (!strncmp(line, "pin ", 4)) {
    // Bench: one pin taken over as a plain GPIO, for finding what a pin
    // left high feeds. Whatever driver owned it does not get it back until
    // a reboot.
    int n = -1;
    char how[4] = "";
    if (sscanf(line + 4, "%d %3s", &n, how) == 2 && n >= 0 && n <= 48 &&
        GPIO_IS_VALID_GPIO((gpio_num_t)n)) {
      gpio_config_t c = {};
      c.pin_bit_mask = 1ULL << n;
      c.mode = strcmp(how, "in") ? GPIO_MODE_OUTPUT : GPIO_MODE_INPUT;
      gpio_config(&c);
      if (c.mode == GPIO_MODE_OUTPUT) gpio_set_level((gpio_num_t)n, atoi(how) ? 1 : 0);
      printf("  GPIO%d %s\n", n, c.mode == GPIO_MODE_INPUT ? "input, no pull" : atoi(how) ? "high" : "low");
    } else {
      printf("  pin N 0|1|in\n");
    }
  }
  else if (!strncmp(line, "cpu ", 4)) {
    // Bench: CPU clock and automatic light sleep while awake, to measure
    // what each costs. Not kept: the next boot is back to the default.
    int mx = 160, mn = 160, ls = 0;
    sscanf(line + 4, "%d %d %d", &mx, &mn, &ls);
    esp_pm_config_t c = {};
    c.max_freq_mhz = mx;
    c.min_freq_mhz = mn;
    c.light_sleep_enable = ls != 0;
    const esp_err_t e = esp_pm_configure(&c);
    printf("  cpu max %d MHz, min %d MHz, light sleep %s: %s\n", mx, mn, ls ? "on" : "off",
           esp_err_to_name(e));
  }
  else if (!strncmp(line, "amps", 4)) amps(atoi(line + 4) > 0 ? atoi(line + 4) : 5);
  else if (!strcmp(line, "hiz off")) {
    g_hiz_until = 0;
    printf("  %s\n", power_set_hiz(false) ? "charger input back on" : "charger did not answer");
  } else if (!strncmp(line, "hiz", 3)) {
    const int s = atoi(line + 3);
    const int secs = s > 0 && s <= 1800 ? s : 300;
    if (power_set_hiz(true)) {
      g_hiz_until = uptime_ms() + (uint32_t)secs * 1000;
      printf("  charger input off for %d s: running on the cell (hiz off to end)\n", secs);
    } else {
      printf("  charger did not answer\n");
    }
  }
  else if (!strcmp(line, "sleep clear")) {
    pm_trace_clear();
    printf("  wake record cleared\n");
  } else if (!strncmp(line, "sleep test", 10)) {
    const int s = atoi(line + 10);
    printf("  sleeping %d s; the console drops and comes back after\n", s > 0 ? s : 10);
    fflush(stdout);
    before_sleep();
    pm_sleep_test((uint32_t)(s > 0 ? s : 10));
  }
  else if (!strcmp(line, "wifi") || !strcmp(line, "sync")) print_sync();
  else if (!strcmp(line, "wifi off") || !strcmp(line, "wifi on")) {
    net_set_off(line[6] == 'f');
    print_sync();
  }
  else if (!strncmp(line, "cfgdoc ", 7)) {
    // Bench only: a settings document as though the server had sent it.
    uplink_inject_config(line + 7);
    printf("  handed to the uplink; the report follows\n");
  }
  else if (!strncmp(line, "ack ", 4)) {
    // Bench only: what the server will send, before the server does.
    uplink_inject_ack(line + 4);
    print_sync();
  }
  else if (!strcmp(line, "uplink resend")) {
    // Every finished trip in the log goes to the server again from its
    // first record, as if never confirmed: for a server that lost them or
    // was not there yet. The server takes (trip_id, seq) as idempotent, so
    // rows it already has are harmless. The running trip goes when it ends,
    // as always; bench records never leave the box.
    TripStatus ts;
    trip_status(&ts);
    const TripList trips;
    int k = 0;
    for (int i = 0; i < trips.n; i++) {
      if (trips.id[i] > TRIP_ID_REAL_MAX || (ts.active && trips.id[i] == ts.id)) continue;
      uplink_forget(trips.id[i]);
      k++;
    }
    uplink_kick();
    printf("  %d trip%s marked unsent; they go up from their first record\n", k, k == 1 ? "" : "s");
    print_sync();
  }
  else if (!strncmp(line, "wifi add ", 9) || !strncmp(line, "wifi set ", 9)) {
    char ssid[40] = "", pass[72] = "";
    if (!wifi_args(line + 9, ssid, sizeof(ssid), pass, sizeof(pass))) {
      printf("  wifi add SSID PASS   (\"quotes\" around an SSID with spaces)\n");
    } else if (net_add(ssid, pass)) {
      settings_touch();     // the app's Wi-Fi list follows
      printf("  %s stored (%d known); joins the strongest in range\n", ssid, net_count());
    } else {
      printf("  refused: SSID 1-32, password 8-63 or none, at most %d networks\n", NET_MAX);
    }
  } else if (!strncmp(line, "wifi ip ", 8)) {
    // wifi ip SSID dhcp | wifi ip SSID IP GATEWAY SUBNET [DNS]
    char ssid[40] = "";
    NetIp ip = {};
    char a[4][24] = {};
    const int n = sscanf(line + 8, "%39s %23s %23s %23s %23s", ssid, a[0], a[1], a[2], a[3]);
    ip.dhcp = n == 2 && !strcmp(a[0], "dhcp");
    snprintf(ip.ip, sizeof(ip.ip), "%s", a[0]);
    snprintf(ip.gateway, sizeof(ip.gateway), "%s", a[1]);
    snprintf(ip.subnet, sizeof(ip.subnet), "%s", a[2]);
    snprintf(ip.dns, sizeof(ip.dns), "%s", a[3]);
    if ((ip.dhcp || n >= 4) && net_set_ip(ssid, ip)) {
      settings_touch();
      printf("  %s: %s\n", ssid, ip.dhcp ? "DHCP" : "fixed address; used at the next join");
    } else {
      printf("  wifi ip SSID dhcp | wifi ip SSID IP GATEWAY SUBNET [DNS]  (a known SSID)\n");
    }
  } else if (!strncmp(line, "wifi del ", 9)) {
    char ssid[40] = "", pass[2];
    wifi_args(line + 9, ssid, sizeof(ssid), pass, sizeof(pass));
    const bool gone = net_remove(ssid);
    if (gone) settings_touch();
    printf("  %s\n", gone ? "removed" : "not a known network");
  } else if (!strcmp(line, "debug")) {
    debug_print();
  } else if (!strcmp(line, "debug off")) {
    debug_set(false, 0, 0, 0);
    printf("  debug off\n");
  } else if (!strcmp(line, "debug on") || !strncmp(line, "debug on ", 9)) {
    debug_set(true, line[8] ? (uint32_t)atoi(line + 9) : 0, 0, 0);
    debug_print();
  } else if (!strncmp(line, "debug server set ", 17)) {
    // The debug broker (debug.h): only from here or the station's NVS image.
    char host[64] = "", user[40] = "", pass[72] = "";
    int port = 0;
    sscanf(line + 17, "%63s %d %39s %71s", host, &port, user, pass);
    printf("  %s\n", port > 0 && port < 65536 && debug_set_server(host, (uint16_t)port, user, pass)
                         ? "stored" : "debug server set HOST PORT [USER PASS]");
  } else if (!strcmp(line, "debug server clear")) {
    printf("  %s\n", debug_clear_server() ? "cleared: the default broker again" : "could not clear");
  } else if (!strncmp(line, "mqtt set ", 9)) {
    char host[64] = "", user[40] = "", pass[72] = "";
    int port = 0;
    sscanf(line + 9, "%63s %d %39s %71s", host, &port, user, pass);
    printf("  %s\n", port > 0 && port < 65536 && uplink_set_server(host, (uint16_t)port, user, pass)
                         ? "stored; connecting" : "mqtt set HOST PORT [USER PASS]");
  }
  else if (!strcmp(line, "ota")) ota_print();
  else if (!strcmp(line, "ota check")) {
    ota_check_now();
    printf("  asked: see `ota` in a few seconds (needs Wi-Fi)\n");
  } else if (!strcmp(line, "ota check clear")) {
    ota_set_check(nullptr);
    printf("  cleared: %s\n", OTA_CHECK_URL);
  } else if (!strncmp(line, "ota check ", 10)) {
    printf("  %s\n", ota_set_check(line + 10) ? "stored" : "ota check http(s)://host/path (under 160)");
  } else if (!strncmp(line, "ota base ", 9)) {
    const bool saved = ota_set_base(line + 9);
    if (saved) settings_touch();
    printf("  %s\n", saved ? "stored" : "ota base http(s)://host/path (under 128)");
  } else if (!strcmp(line, "ota rollback-test")) {
    ota_test_rollback();
    printf("  the next new image will not confirm itself; it rolls back after %lu s\n",
           (unsigned long)(OTA_VERIFY_MS / 1000));
  } else if (!strncmp(line, "ota ", 4)) {
    char name[160];
    char opt[8] = "";
    if (sscanf(line + 4, "%159s %7s", name, opt) < 1) {
      printf("  ota FILE|URL [force]\n");
    } else {
      ota_request(name, false, !strcmp(opt, "force"));
      printf("  asked; 'ota' shows how it goes\n");
    }
  }
  else if (!strcmp(line, "epd probe")) {
    epd_probe();
  } else if (!strcmp(line, "epd probe init")) {
    epd_probe_init();
  } else if (!strcmp(line, "screen inks")) {
    display_hold(true);
    const bool shown = epd_test_inks();
    printf("  %s\n", shown ? "four bands: black, white, yellow, red" : "not a four-ink panel, or it did not answer");
    printf("  refresh %lu ms; the live screen comes back in 5 min, or now with 'screen'\n",
           (unsigned long)epd_last_refresh_ms());
  } else if (!strcmp(line, "rail epd on") || !strcmp(line, "rail epd off")) {
    // Bench: the panel's 3V3_EPD held on (GPIO42) for a meter, until 'off'.
    static bool held = false;
    const bool on = !strcmp(line, "rail epd on");
    if (on && !held) rail_acquire(Rail::Epd);
    if (!on && held) rail_release(Rail::Epd);
    held = on;
    printf("  3V3_EPD %s (held by the console: %s)\n", on ? "on" : "back to its users", held ? "yes" : "no");
  }
  else if (!strcmp(line, "ble on")) {
    ble_enable(true);
    ble_window(BLE_TAP_WINDOW_MS);
    printf("  BLE on, advertising for %lu s\n", (unsigned long)(BLE_TAP_WINDOW_MS / 1000));
  } else if (!strcmp(line, "ble off")) {
    ble_enable(false);
    printf("  BLE off\n");
  }
  else if (!strcmp(line, "screen")) screen_command("");
  else if (!strncmp(line, "screen ", 7)) screen_command(line + 7);
  else if (!strcmp(line, "trip")) trip_command("");
  else if (!strncmp(line, "trip ", 5)) trip_command(line + 5);
  else if (!strcmp(line, "logtest") && trip_active()) {
    // It points the log at a RAM image for two minutes (flashlog_test.cpp).
    printf("  not during a trip: its samples would be lost (trip stop first)\n");
  } else if (!strcmp(line, "logtest")) {
    printf("\n");
    const int f = flashlog_selftest();
    printf("\n  %s\n\n", f == 0 ? "all passed" : "FAILURES above");
  } else if (!strncmp(line, "log write ", 10)) log_bench_write(atoi(line + 10));
  else if (!strcmp(line, "log read")) log_bench_read();
  else if (!strcmp(line, "log erase")) {
    printf("  %s\n", log_err_name(flashlog_erase_trip(BENCH_TRIP)));
  } else if (!strcmp(line, "hang")) {
    // Bench: the console task stops answering, to watch the supervisor
    // restart the box (HANG_RESTART_MS). Nothing else can be typed after.
    printf("  hanging the console task; the supervisor restarts the box in %lu s\n",
           (unsigned long)(HANG_RESTART_MS / 1000));
    fflush(stdout);
    for (;;) vTaskDelay(pdMS_TO_TICKS(1000));
  } else if (!strcmp(line, "flash")) {
    // Into the ROM's download mode, for esptool: the way to flash once the
    // USB port is a drive and a serial port of our own, and this board has
    // no BOOT button (GPIO0 is not brought out). The flag lasts one reset;
    // SW1 (EN) gets back to the firmware.
    printf("  into download mode: flash now (pio run -t upload), or press reset to come back\n");
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(100));
    usbdrive_stop();      // the port back to the USB-Serial-JTAG first
    REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
    esp_restart();
  } else if (!strcmp(line, "reboot")) {
    printf("  restarting\n");
    fflush(stdout);
    vTaskDelay(pdMS_TO_TICKS(100));
    esp_restart();
  } else if (!strcmp(line, "config")) config_print();
  else if (!strcmp(line, "config reset")) {
    config_reset();
    printf("  every setting back to its default\n");
  } else if (!strncmp(line, "config set ", 11)) {
    char key[24];
    long v;
    if (sscanf(line + 11, "%23s %ld", key, &v) != 2) {
      printf("  config set KEY VALUE\n");
    } else if (!config_set(key, (int32_t)v)) {
      printf("  refused: unknown key or out of range (see 'config')\n");
    } else {
      printf("  %s = %ld, stored\n", key, v);
    }
  } else if (!strncmp(line, "ledtest", 7)) {
    int hold = 4, rounds = 1;
    sscanf(line + 7, "%d %d", &hold, &rounds);
    led_test(hold, rounds);
  }
  else if (!strncmp(line, "led ", 4)) {
    int i, r, g, b;
    if (sscanf(line + 4, "%d %d %d %d", &i, &r, &g, &b) == 4 && i >= 0 &&
        i < LED_COUNT) {
      leds_pulse(i, (uint8_t)r, (uint8_t)g, (uint8_t)b, 1000);
    } else {
      printf("  led I R G B   (I 0..3, colours 0..255)\n");
    }
  } else if (!strncmp(line, "beep ", 5)) {
    buzzer_beep((uint32_t)atoi(line + 5));
  } else if (*line) {
    printf("  unknown: %s   (help)\n", line);
  }
}

void task_console(void *) {
  char line[256];   // room for an rpc request typed or pasted in one line
  int n = 0;
  char prev = 0;
  uint8_t c;
  uint32_t usb_look = 0;
  for (;;) {
    beat(Job::Console);
    // USB power: the port becomes the drive and this console's serial
    // port (usbdrive.h) -- at boot, or when the cable goes in later.
    if (now_ms() - usb_look > 1000) {
      usb_look = now_ms();
      if (usbdrive_active() && !config().usb_drive) {
        // Turned off (the way back if the drive ever misbehaved): a clean
        // restart, so the port comes up as the USB-Serial-JTAG again.
        printf("[usb] usb_drive 0: restarting with the port as before\n");
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(2000));    // the settings report gets out first
        usbdrive_stop();
        esp_restart();
      }
      if (!usbdrive_active() && pm_external_power() && config().usb_drive) {
        char sn[SN_LEN];
        device_sn(sn, sizeof(sn));
        usbdrive_start(sn);
      }
    }
    while (usbdrive_console_read(&c, 20)) {
      pm_hold_until(mono_ms() + CONSOLE_HOLD_MS);
      if (c == '\n' && prev == '\r') { prev = (char)c; continue; }
      prev = (char)c;
      if (c == '\r' || c == '\n') {
        printf("\n");
        line[n] = 0;
        n = 0;
        run_command(line);
        fflush(stdout);
      } else if (c == 8 || c == 127) {
        if (n > 0) { n--; printf("\b \b"); fflush(stdout); }
      } else if (c >= ' ' && n < (int)sizeof(line) - 1) {
        line[n++] = (char)c;
        putchar(c);
        fflush(stdout);
      }
    }
    vTaskDelay(pdMS_TO_TICKS(10));
  }
}

// ---- supervisor -------------------------------------------------------

void task_supervisor(void *) {
  {
    // The restart before this one, if a hang caused it.
    nvs_handle_t h;
    char name[16];
    size_t n = sizeof(name);
    if (nvs_open("sys", NVS_READWRITE, &h) == ESP_OK) {
      if (nvs_get_str(h, "hang", name, &n) == ESP_OK) {
        printf("[supervisor] the last restart was a hang: %s\n", name);
        nvs_erase_key(h, "hang");
        nvs_commit(h);
      }
      nvs_close(h);
    }
  }
  uint32_t last[(int)Job::Count] = {0};
  for (int i = 0; i < (int)Job::Count; i++) g_beats[i].last_seen = now_ms();

  for (;;) {
    vTaskDelay(pdMS_TO_TICKS(5000));
    const uint32_t t = now_ms();
    g_beats[(int)Job::Uplink].count = uplink_passes();
    for (int i = 0; i < (int)Job::Count; i++) {
      const uint32_t c = g_beats[i].count;
      if (c != last[i]) {
        last[i] = c;
        g_beats[i].last_seen = t;
        continue;
      }
      const uint32_t stuck = t - g_beats[i].last_seen;
      if (stuck > g_beats[i].stall_ms) {
        printf("[supervisor] %s has not run for %lu ms\n", g_beats[i].name,
               (unsigned long)stuck);
        fflush(stdout);
      }
      if (stuck > HANG_RESTART_MS) {
        // Said at the next boot as well (NVS), since this console line is
        // most likely read by nobody.
        nvs_handle_t h;
        if (nvs_open("sys", NVS_READWRITE, &h) == ESP_OK) {
          nvs_set_str(h, "hang", g_beats[i].name);
          nvs_commit(h);
          nvs_close(h);
        }
        printf("[supervisor] %s hung for %lu s: restarting\n", g_beats[i].name,
               (unsigned long)(stuck / 1000));
        fflush(stdout);
        vTaskDelay(pdMS_TO_TICKS(100));
        esp_restart();
      }
    }
  }
}

}  // namespace

void gnss_hold_for(uint32_t ms) { g_gnss_hold_until = now_ms() + ms; }

extern "C" void app_main(void) {
  // The port is the USB-Serial-JTAG's until usbdrive takes it (usbdrive.h).
  usbdrive_phy_to_usj();
  usb_serial_jtag_driver_config_t ucfg = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
  usb_serial_jtag_driver_install(&ucfg);
  // Before any pin is touched: why the chip woke, and the pins held
  // through the sleep let go of at the levels they were held at.
  pm_init();
  // Time for a host to open the console after a reset. A wake from sleep
  // has none waiting (the box sleeps on battery only) and no reason to wait.
  if (!pm_warm()) vTaskDelay(pdMS_TO_TICKS(300));

  // Before any session can overwrite it: what GNSS heard before the reset.
  if (g_gnss_memo.magic == GNSS_MEMO_MAGIC) g_gnss_before = g_gnss_memo;
  health_init();
  rails_init();
  bus_init();
  leds_init();
  buzzer_init();
  epd_init();
  chargeled_start();
  config_init();
#if MCOLD_DOOR
  door_init(MCOLD_DOOR_CLOSED_LEVEL);
#endif
  rtc_begin();
  time_init();
  log_start();
  power_init();
  {
    float sm;     // the sleep just ended, if it was measured (config sleep_meas)
    if (power_sleep_mean(&sm)) pm_note_sleep_current(sm);
  }
  soc_init();          // after config and power_init, before the first reading
  {
    char sn[SN_LEN];
    device_sn(sn, sizeof(sn));
    trip_init(sn);     // resumes a trip a reset interrupted
    display_start(sn); // like indicate: reads state, owns none
    rpc_init(sn);
    auth_init(sn);     // a new key; the NFC task puts it on the tag
    ble_start(sn);     // after NVS (bonds) and rpc (what it carries)
    net_start();       // Wi-Fi, if credentials are set
    ota_start(sn);     // a new image on probation, or a rollback to report
    uplink_start(sn);  // MQTT once Wi-Fi is up
    debug_start(sn);   // after uplink: its broker login is the default
    // A full log gives up what the server already has first.
    trip_set_retention({uplink_fully_acked, uplink_forget});
    config_on_change(config_changed);
  }
  indicate_start();    // boot sweep, then status; reads state, owns no state

  // Armed here, not by a console command: opening and closing the
  // serial port resets the board, so anything a command switches on is
  // gone before anyone can tap the box. Bring-up lost three motion
  // tests to that before it was understood.
  AccelEvent pending;
  g_accel_up = accel_begin((uint8_t)config().accel_wake_ths, &pending, config().tap_test);

  const esp_app_desc_t *app = esp_app_get_description();
  printf("\n\nmCOLD Foam V.1   firmware %s   reset %d   %s (wake %lu)   heap %u B\n",
         app->version, (int)esp_reset_reason(), pm_wake_name(pm_wake()),
         (unsigned long)pm_wakes(), (unsigned)esp_get_free_heap_size());
  if (pending.wake || pending.free_fall) {
    report_motion(pending, pm_wake() == Wake::Motion ? " woke the box:" : " before boot:");
    // Latched while the chip slept (that is what woke it) or before a
    // reset: motion all the same, and the trip counts it.
    note_motion(pending);
  }
  handle_tap(pending);   // a double tap that woke the box (tap_test)
  printf("type: help\n");
  fflush(stdout);

  // Stacks are generous for now and will be trimmed to measured high
  // water marks once these tasks do their real work. Guessing them
  // small this early buys nothing and costs an overflow that presents
  // as a random crash somewhere else entirely.
  // A task that cannot get its stack is never created, and nothing else
  // says so -- the console simply never answers. So every one is checked.
  struct Spawn { TaskFunction_t fn; const char *name; uint32_t stack; UBaseType_t prio; int core; };
  static const Spawn TASKS[] = {
      {task_sensors, "sensors", 4096, 5, 1}, {task_power, "power", 4096, 4, 1},
      {task_gnss, "gnss", 4096, 3, 1},       {task_nfc, "nfc", 4096, 3, 0},
      {task_trip, "trip", 4096, 4, 1},       {task_console, "console", 8192, 2, 0},
      {task_supervisor, "super", 3072, 6, 0},
  };
  for (const Spawn &t : TASKS) {
    if (xTaskCreatePinnedToCore(t.fn, t.name, t.stack, nullptr, t.prio, nullptr, t.core) != pdPASS) {
      printf("TASK %s NOT CREATED: no %lu bytes of internal RAM for its stack\n", t.name,
             (unsigned long)t.stack);
    }
  }
  printf("internal RAM free %u B (largest block %u B)\n",
         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
         (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
  fflush(stdout);

  // Last: it may put the chip to sleep as soon as every task has done
  // its first pass.
  pm_on_sleep(before_sleep);
  pm_on_quiet(before_sleep_quiet);
  pm_start();

  // app_main returns and the tasks it created carry on. Nothing is left
  // here to become the place where work quietly accumulates.
}
