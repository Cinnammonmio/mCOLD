// BLE transport for the device protocol (PROTOCOL.md section 2).
//
// One GATT service: INFO and STATUS to read, COMMAND to write requests,
// RESPONSE, STATUS and EVENT notified back, every message cut into
// fragments that fit whatever MTU the phone negotiated. No pairing: a
// connection becomes authorized with AUTH, proving it read the key from
// the NFC tag (auth.h), and stays so until it closes.
//
// The radio advertises only while it has a reason to: for a window after
// a phone taps the NFC tag, and while the box is on external power. It
// does not start a trip, change a setting or wake anything by itself;
// it carries requests to rpc and answers back.
#pragma once

#include <stdbool.h>
#include <stdint.h>

void ble_start(const char *sn);

// Advertise for `ms` (a phone tapped the tag, say). Extends a window
// already open; does nothing while connected.
void ble_window(uint32_t ms);

// Off: no advertising even on external power, and any link dropped.
// For the console and for power policy later.
void ble_enable(bool on);

struct BleStatus {
  bool enabled;
  bool advertising;
  bool connected;
  bool authorized;      // this connection passed AUTH
  uint16_t mtu;
  uint32_t requests;
};
void ble_status(BleStatus *out);

// ---- trips pushed to the app (SEND_TRIPS) ---------------------------------
//
// A box with no Wi-Fi hands its unsent trips to the app over BLE (decided
// 2026-12-16): after AUTH it says what it holds (event TRIPS_PENDING), and
// on SEND_TRIPS it streams the rows itself as SEND events on EVENT, each
// with the progress so far, instead of the app asking chunk by chunk.
// Nothing is marked sent: the app still calls MARK_DELIVERED once the
// server has the trip.

// One trip to stream: the log's own id, the rows from..last (inclusive),
// and the trip as the app names it.
struct BleSendTrip {
  uint32_t trip;
  uint32_t from, last;
  char uuid[37];
  uint32_t date;
  uint16_t number;
};
static const int BLE_SEND_MAX = 16;        // trips in one SEND_TRIPS

enum class BleSend { Ok, Busy, NoEvents };
// From rpc (SEND_TRIPS, on the BLE worker): start streaming. Busy: a
// stream runs already; NoEvents: the app does not listen on EVENT.
BleSend ble_send_start(const BleSendTrip *t, int n);
// SEND_TRIPS_CANCEL: true if a stream was running (it ends with a
// "cancelled" event).
bool ble_send_cancel(void);

static const uint32_t BLE_TAP_WINDOW_MS = 60000;
// After a phone disconnects: advertising for this long, then off until the
// next tap (also on external power).
static const uint32_t BLE_AFTER_DROP_MS = 5000;
