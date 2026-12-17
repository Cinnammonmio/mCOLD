// The trip: what the box is for.
//
// A trip begins with START (from the app over BLE in P5; from the
// console until then), writes a header record carrying that trip's own
// alarm thresholds, then a sample every sample period and an event
// whenever something happens, and ends with STOP and a summary record.
// Everything goes to the trip log first (§9.5); nothing here keeps a
// value only in RAM that the log does not also have.
//
// The rules this module exists to keep (§8):
//
//   A reset in the middle of a trip resumes that trip and says so in the
//   log (a POWER_ON row). It never quietly starts a new one, and never drops
//   the old one.
//
//   An alarm is raised, cleared and acknowledged as events. Acknowledging
//   silences; it never erases. The history stays in the log.
//
//   Nothing starts a trip by itself -- not an NFC tap, not motion, not
//   plugging into the dock.
//
//   When the log is full, the oldest finished trip is deleted whole and a
//   loss event is written first (§9.6). The running trip is never touched.
//
// The operational state is only Idle / Active here. Power, connectivity
// and storage states are separate axes held by their own modules, as §8
// asks; a box can be on a trip and charging at once.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "accel.h"
#include "door.h"
#include "logrow.h"
#include "power.h"
#include "rtcclock.h"
#include "temp.h"

// Set by the app at START, per trip (decided 2026-10-02).
struct TripParams {
  int16_t low_c10;          // alarm below this, 0.1 C
  int16_t high_c10;         // alarm above this, 0.1 C
  uint16_t hyst_c10;        // must come back this far inside to clear
  uint16_t dwell_s;         // must stay outside this long to raise
  uint16_t door_alarm_s;    // door open longer than this raises; 0 = never
  // START_TRIP only: finished trips the server does not have yet may be
  // deleted to make room (the app asked the person first). See trip_room.
  bool delete_oldest;
  // START_TRIP only (decided 2026-12-17): the phone's position, one value.
  // The trip's first rows carry it (gnssstate "app") and GNSS skips its
  // first slot, searching from the next one (trip_app_position).
  bool has_pos;
  int32_t lat_e7, lon_e7;
};

// The log is capped at 6 MiB of its 9.75 MiB partition (decided
// 2026-12-17), and a trip starts only with room for TRIP_ROOM_DAYS at
// the sample period. Trips the server has in full are deleted for that
// room by themselves, oldest first; trips it has not are deleted only
// when START_TRIP says delete_oldest (LOG_FULL otherwise). A trip that
// fills the log while it runs still takes the oldest trip, as before
// (§9.6), with a DATA_LOST row.
static const uint32_t TRIP_LOG_CAP_BYTES = 6u * 1024 * 1024;
static const uint32_t TRIP_ROOM_DAYS = 30;

enum class TripErr : uint8_t {
  Ok = 0,
  AlreadyActive,
  NotActive,
  BadParams,
  NoLog,          // the trip log is not available: nothing can be recorded
  LogFull,        // full, and nothing that may be deleted to make room
  Flash,
  BatteryLow,     // below config batt_trip_mv, on battery: charge first
};

struct TripStatus {
  bool active;
  uint32_t id;
  TripParams params;
  uint32_t samples;
  uint16_t alarms_active;   // bit per Alarm
  uint16_t alarms_raised;   // since the start of the trip
  bool acked;
  uint16_t door_opens;
  uint32_t motion_events;
  bool have_temp;
  bool temp_read_since_boot;   // an attempt has completed since this boot or wake
  bool temp_ok;                // the latest reading is a reading, and fresh
  float temp_c;                // calibrated; meaningless unless temp_ok
  bool out_of_band;            // outside the thresholds now, alarm or not
  int16_t min_c100, max_c100;
  uint32_t lost_trips;      // deleted to make room, since the device was new
  // The latest alarm raised in this trip (0xFF: none) and when, UTC s
  // (0: unknown): with alarms_raised, what a server that was out of reach
  // learns from the status when the box gets through again.
  uint8_t last_alarm;
  uint32_t last_alarm_utc;
  // Who the trip is (empty when it has no identity: a trip from before
  // header format 5, or none yet).
  char trip_id[37];       // UUID
  uint32_t trip_date;     // YYYYMMDD, local
  uint16_t trip_number;   // the day's running number
};

// After the log, config and time are up. Resumes a trip that a reset
// interrupted.
void trip_init(const char *sn);

TripErr trip_start(const TripParams &p, uint32_t *id);
TripErr trip_stop(uint8_t reason);
void trip_ack_alarms(void);
void trip_status(TripStatus *out);

// Inputs, from whichever task owns each source. All thread-safe.
void trip_note_temp(TempStatus st, float celsius);
void trip_note_motion(const AccelEvent &ev);
void trip_note_power(const PowerStatus &ps);
void trip_note_door(DoorState now, uint32_t previous_lasted_ms);
void trip_note_time_set(TimeSource src, uint32_t utc_before);
// The result of the last upload attempt (record.h Link): the internet
// column of every row from now on.
void trip_note_link(uint8_t link);

// Time-based alarms (door held open, probe gone). Call about once a
// second.
void trip_tick(void);

// The battery is about to be cut off (batt_off_mv): one last event, so
// the gap that follows in the trip has its reason.
void trip_note_power_off(uint16_t cell_mv);

// Before deep sleep: keeps what the log does not hold (dwell timers,
// motion since the last sample) for the wake that follows.
void trip_before_sleep(void);

// mono_ms() at which an alarm waiting out its dwell time comes due; 0 if
// none is waiting. The box must be awake then to raise it on time.
uint32_t trip_next_check(void);

// Takes a sample if a trip is running: the time, the temperature and
// the rest are this moment's. The caller decides when. The row is held
// (in RAM) for its position: written at once if a fix is fresh, else
// when one comes or TRIP_GNSS_WAIT_MS has passed (decided 2026-12-17) --
// see trip_sample_waiting. Any other row, a stop, or sleep writes it
// first, as it is.
void trip_sample(void);
static const uint32_t TRIP_GNSS_WAIT_MS = 60000;
// A sample is held: true, with the mono_ms() it was taken at.
bool trip_sample_waiting(uint32_t *taken_at);
// The running trip started with the phone's position: true, and when
// (mono_ms()). GNSS then skips its first slot.
bool trip_app_position(uint32_t *at_ms);
// Writes the held sample with the newest position there is.
void trip_sample_commit(void);

// The room a new trip needs, and what START_TRIP would have to delete to
// find it: finished trips the server does not have, oldest first.
struct TripRoom {
  uint32_t need;          // sectors a trip needs (TRIP_ROOM_DAYS)
  uint32_t free;          // sectors free now, within the cap
  uint32_t reclaimable;   // in trips the server has in full
  int n;                  // trips that would be deleted (0: none needed)
  bool enough;            // deleting those n makes the room
  uint32_t trips[8];      // their ids, oldest first
  uint32_t rows[8];
};
void trip_room(TripRoom *out);

// A trip's identity from its header, by the log's own id (false: not
// found, or from before format 5), and the other way round from the
// UUID's text (0: none). The ids are the box's own: only the UUID, the
// date and the number leave it.
bool trip_info(uint32_t id, RowHeader *out);
uint32_t trip_find(const char *uuid);

// Last trip id used, for the console's record dump.
uint32_t trip_last_id(void);

// What retention asks the uploader, so a full log gives up trips the
// server already has before it gives up any it has not (§9.6 step 1).
// Either may be null: without them, every deletion counts as a loss.
struct TripRetention {
  bool (*fully_acked)(uint32_t trip);
  void (*forget)(uint32_t trip);     // the trip is gone from the log
};
void trip_set_retention(const TripRetention &r);

const char *trip_err_name(TripErr e);
const char *alarm_name(uint8_t a);

// Ids at or above this are not real trips (the console's bench trip
// lives up there) and never affect numbering.
static const uint32_t TRIP_ID_REAL_MAX = 0x7FFFFFFF;

// No valid temperature for this long raises the probe alarm.
static const uint32_t TRIP_PROBE_ALARM_MS = 60000;

// Low battery: raise below, clear at or above.
static const float TRIP_BATT_LOW_PCT = 15.0f;
static const float TRIP_BATT_OK_PCT = 20.0f;

