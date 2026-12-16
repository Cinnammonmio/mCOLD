// Firmware updates over the air: "controlled update, rollback" (§7).
//
// The server names a file and the box fetches it itself, the way eTEMP
// V2 does it: a message on mcold/v1/<sn>/firmware carries just the file
// name (`mCOLD_0.7.1.bin`), the box joins it to the base URL it keeps in
// NVS and downloads the image over HTTP(S) straight into the other OTA
// slot. A whole http(s) URL is taken as it is.
//
// Nothing about the file is trusted because of where it came from. The
// box checks, in order:
//
//   1. the image header (esp_app_desc_t, in the first few KB): the same
//      project as the running firmware, and a newer version -- an older
//      or the same one is not installed (the console can force it);
//   2. while writing: the image's own SHA-256, appended at build time,
//      so a truncated or damaged download is never booted;
//   3. the signature (RSA-3072, the Secure Boot V2 scheme without
//      hardware secure boot): signed with the project key, kept off the
//      repository (tools/sign_app.py). The key to check it with is taken
//      from the RUNNING image's own signature block, so an unsigned or
//      foreign image cannot get in even through a broker or file server
//      someone else controls;
//   4. after the reboot: rollback. The new image starts "pending" and
//      has OTA_VERIFY_MS to reach the broker. If it does, it is kept; if
//      it does not, or it crashes first, the bootloader goes back to the
//      image it came from, and that one reports the rollback.
//
// Not during a trip, and not on a low battery: the request waits and
// runs once both allow it. What happened goes back on
// mcold/<sn>/ota/state (retained), so the server can see which boxes
// took an update.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

// Early, after NVS and before the uplink: settles the first boot of a
// new image, or notices a rollback.
void ota_start(const char *sn);   // sn: for <sn> in the check URL

// A file to install: a name (joined to the base URL) or a whole URL.
// From the server, a name already handled is ignored, so a retained
// message seen at every session does nothing the second time. `force`
// (console only) skips the version and trip checks -- never the
// signature.
void ota_request(const char *name, bool from_server, bool force);

// Downloading, or a new image still to prove itself: keep the session up.
bool ota_busy(void);
// Wants the broker now, records or not: a new image to confirm. (A result
// the server has not heard yet waits for the next session as it comes.)
bool ota_needs_broker(void);
// The broker answered (uplink's MQTT task): what a new image proves itself by.
void ota_on_connected(void);

// For the uplink, which does all the publishing: the latest word for
// ota/state, numbered so each goes out once. False when there is none.
bool ota_outbox(char *buf, size_t n, uint32_t *serial);
// It went out (retained): a kept word need not be kept any longer.
void ota_outbox_sent(uint32_t serial);

bool ota_set_base(const char *url);
bool ota_get_base(char *out, size_t n);

// ---- is there a newer image? (decided 2026-12-16) -------------------------
//
// After a trip, once Wi-Fi is up, the uplink asks: GET the check URL (NVS
// "check"; without one, OTA_CHECK_URL), "<sn>" in it replaced by the box's
// SN, for
//   {"version":"0.7.1","file":"mCOLD_0.7.1.bin"}
// (other usual names are taken too, also inside "data": see run_check) and
// if that version is newer than the running one, the file is fetched and
// installed at once, as if the server had named it. Any HTTP answer at all,
// a 404 too, also proves the network reaches the internet.
static const char OTA_CHECK_URL[] = "https://api.siamatic.work/tlog/api/v1/devices/<sn>/firmware/latest";
enum class OtaCheck : uint8_t { Idle, Asked, Online, Failed, NoUrl };
void ota_check_now(void);
OtaCheck ota_check_state(void);
// Empty or null: back to OTA_CHECK_URL.
bool ota_set_check(const char *url);
bool ota_get_check(char *out, size_t n);    // the URL in use; false if none

// ---- the image from the app, over BLE (decided 2026-12-16) -----------------
//
// The app has the signed .bin and sends it: OTA_BEGIN (size), the bytes on
// the OTA_DATA characteristic as [u32 offset][data], OTA_END. The same
// checks as a download (project, newer version, SHA-256, signature), then
// a reboot on probation: the new image is kept once the broker answers or
// the app connects again and passes AUTH, within OTA_VERIFY_BLE_MS.
// Error codes are the protocol's (`err`), nullptr for none.
const char *ota_ble_begin(uint32_t size, const char *version);
// From the BLE host: one chunk. False if not taken (wrong offset, no room,
// not receiving): the app goes on from the last `received` it was told.
bool ota_ble_write(uint32_t offset, const uint8_t *data, size_t n);
// Blocks until the image is checked: nullptr and the version, or an error
// (`why` says more). On success the box reboots OTA_BLE_REBOOT_MS later.
const char *ota_ble_end(char *version, size_t vn, char *why, size_t wn);
bool ota_ble_abort(const char *why);        // true if one was running
struct OtaBleState {
  bool on;            // receiving
  uint32_t size, received, written;
  char failed[64];    // why the last one stopped, "" if it did not
  uint32_t serial;    // changes with each of the above that matters
};
void ota_ble_state(OtaBleState *out);
// The app passed AUTH over BLE: what an image the app installed proves
// itself by.
void ota_on_app_auth(void);

static const uint32_t OTA_VERIFY_BLE_MS = 600000;
static const uint32_t OTA_BLE_REBOOT_MS = 1500;
void ota_print(void);
// Bench: the next new image will not confirm itself, to watch a rollback.
void ota_test_rollback(void);

static const uint32_t OTA_VERIFY_MS = 180000;
static const int OTA_MIN_SOC = 30;       // % on battery to start a download
