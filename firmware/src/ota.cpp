#include "ota.h"

#include <cJSON.h>
#include <ctype.h>
#include <esp_app_desc.h>
#include <esp_heap_caps.h>
#include <esp_image_format.h>
#include <esp_timer.h>
#include <esp_attr.h>
#include <esp_crt_bundle.h>
#include <esp_http_client.h>
#include <esp_https_ota.h>
#include <esp_ota_ops.h>
#include <esp_system.h>
#include <freertos/FreeRTOS.h>
#include <freertos/task.h>
#include <freertos/stream_buffer.h>
#include <nvs.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "net.h"
#include "pm.h"
#include "soc.h"
#include "timekeep.h"
#include "trip.h"

namespace {

const char *NS = "ota";
const uint32_t NET_WAIT_MS = 30000;   // for Wi-Fi, once a download is asked for
const uint32_t LOOK_MS = 60000;       // a waiting request looks again this often
const uint8_t MAX_TRIES = 3;          // downloads of one file that fail, before giving up on it

TaskHandle_t g_task = nullptr;
portMUX_TYPE g_mux = portMUX_INITIALIZER_UNLOCKED;

// One request at a time, handed over from the MQTT task or the console.
struct Request {
  bool on;
  bool from_server;
  bool force;
  char name[160];
};
Request g_req = {};

volatile bool g_busy = false;        // downloading
volatile bool g_pending = false;     // a new image, not confirmed yet
volatile bool g_connected = false;   // the broker answered since the task last looked
bool g_no_confirm = false;           // bench: let this new image roll back
uint32_t g_verify_by = 0;
char g_state[96] = "idle";           // the console's view

// What the server should hear, on ota/state. A final word (ok, failed,
// rolled back, waiting) is also kept in NVS until it has gone out, so a
// sleep or a reboot does not lose it; progress is not worth a flash write.
char g_out[200] = "";
uint32_t g_out_serial = 0;
bool g_out_kept = false;

// Failed downloads of one file, through deep sleep: a file the server
// keeps naming but that never arrives is given up after MAX_TRIES.
struct Tries {
  char name[64];
  uint8_t n;
};
RTC_DATA_ATTR Tries g_tries;

// The version check (ota.h): asked by the uplink, run by the task.
volatile OtaCheck g_check = OtaCheck::Idle;
volatile bool g_check_req = false;
char g_latest[32] = "";              // what the update server said is newest

// The image from the app over BLE (ota.h). The BLE host puts the chunks
// into a stream buffer; this module's task writes them to flash and does
// everything else with the OTA handle, so only one task ever touches it.
const size_t BLE_BUF = 32768;
struct BleRx {
  volatile bool on;
  volatile bool end_req, abort_req;
  volatile bool done;                // end or abort handled; result below
  uint32_t size;
  volatile uint32_t received;        // taken from the app, in order
  volatile uint32_t written;         // on flash
  esp_ota_handle_t h;
  const esp_partition_t *part;
  uint8_t head[sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t) +
               sizeof(esp_app_desc_t)];
  bool head_ok;
  char ver[32];
  const char *err;                   // the result's error code; nullptr: none
  char why[64];
};
BleRx g_ble = {};
StreamBufferHandle_t g_sb = nullptr;
char g_ble_failed[64] = "";
volatile uint32_t g_ble_serial = 0;
bool g_via_ble = false;              // this pending image came from the app
volatile bool g_app_auth = false;

// ---- NVS ---------------------------------------------------------------

bool get_str(const char *k, char *out, size_t n) {
  nvs_handle_t h;
  out[0] = 0;
  if (nvs_open(NS, NVS_READONLY, &h) != ESP_OK) return false;
  size_t len = n;
  const bool ok = nvs_get_str(h, k, out, &len) == ESP_OK;
  nvs_close(h);
  if (!ok) out[0] = 0;
  return ok && out[0];
}

// Empty or null erases the key.
void put_str(const char *k, const char *v) {
  nvs_handle_t h;
  if (nvs_open(NS, NVS_READWRITE, &h) != ESP_OK) return;
  if (v && *v) nvs_set_str(h, k, v);
  else nvs_erase_key(h, k);
  nvs_commit(h);
  nvs_close(h);
}

// ---- versions: a.b.c[-suffix] -------------------------------------------

// Digit runs compare as numbers, so 0.10 is after 0.9 and dev.10 after dev.9.
int natcmp(const char *a, const char *b) {
  while (*a && *b) {
    if (isdigit((unsigned char)*a) && isdigit((unsigned char)*b)) {
      char *ea, *eb;
      const unsigned long x = strtoul(a, &ea, 10), y = strtoul(b, &eb, 10);
      if (x != y) return x < y ? -1 : 1;
      a = ea;
      b = eb;
    } else {
      if (*a != *b) return (unsigned char)*a < (unsigned char)*b ? -1 : 1;
      a++;
      b++;
    }
  }
  return *a ? 1 : *b ? -1 : 0;
}

// A release is after its own pre-releases: 0.7.1 > 0.7.1-dev.
int vercmp(const char *a, const char *b) {
  if (*a == 'v') a++;
  if (*b == 'v') b++;
  char na[32], nb[32];
  snprintf(na, sizeof(na), "%.*s", (int)strcspn(a, "-"), a);
  snprintf(nb, sizeof(nb), "%.*s", (int)strcspn(b, "-"), b);
  const int c = natcmp(na, nb);
  if (c) return c;
  const char *sa = strchr(a, '-'), *sb = strchr(b, '-');
  if (!sa && !sb) return 0;
  if (!sa) return 1;
  if (!sb) return -1;
  return natcmp(sa + 1, sb + 1);
}

// ---- what the server hears ---------------------------------------------

void say(bool keep, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void say(bool keep, const char *fmt, ...) {
  char s[sizeof(g_out)];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(s, sizeof(s), fmt, ap);
  va_end(ap);
  printf("[ota] %s\n", s);
  portENTER_CRITICAL(&g_mux);
  memcpy(g_out, s, sizeof(g_out));
  g_out_serial++;
  g_out_kept = keep;
  portEXIT_CRITICAL(&g_mux);
  // Kept, or a newer word that makes the kept one stale.
  put_str("report", keep ? s : nullptr);
}

void set_state(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
void set_state(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(g_state, sizeof(g_state), fmt, ap);
  va_end(ap);
}

const char *running_version(void) { return esp_app_get_description()->version; }

// ---- the download ----------------------------------------------------------

// A name is a file on the base URL, nothing else: no slashes, so it cannot
// walk off the server's firmware folder. A whole URL is taken as it is --
// the signature, not the address, is what makes an image acceptable.
bool make_url(const char *name, char *url, size_t n, const char **why) {
  if (!strncmp(name, "http://", 7) || !strncmp(name, "https://", 8)) {
    if (strlen(name) >= n) { *why = "URL too long"; return false; }
    snprintf(url, n, "%s", name);
    return true;
  }
  if (!*name || strlen(name) > 63) { *why = "bad file name"; return false; }
  for (const char *p = name; *p; p++) {
    if (!isalnum((unsigned char)*p) && !strchr("._-+", *p)) { *why = "bad file name"; return false; }
  }
  char base[128];
  if (!get_str("base", base, sizeof(base))) { *why = "no base URL (ota base ...)"; return false; }
  const size_t bl = strlen(base);
  const bool slash = bl && base[bl - 1] == '/';
  if (bl + 1 + strlen(name) >= n) { *why = "URL too long"; return false; }
  snprintf(url, n, "%s%s%s", base, slash ? "" : "/", name);
  return true;
}

// A file the server named and that is settled one way or the other: not
// fetched again because a retained message names it at every session.
void settle(const Request &r) {
  if (r.from_server) put_str("done", r.name);
  put_str("want", nullptr);
  g_tries = {};
}

// A failure that may pass (Wi-Fi, a server down): tried again at the next
// request, up to MAX_TRIES for one file.
void failed_soft(const Request &r, const char *why) {
  if (strncmp(g_tries.name, r.name, sizeof(g_tries.name) - 1)) {
    snprintf(g_tries.name, sizeof(g_tries.name), "%s", r.name);
    g_tries.n = 0;
  }
  if (++g_tries.n >= MAX_TRIES) {
    say(true, "{\"file\":\"%s\",\"state\":\"failed\",\"reason\":\"%s\",\"tries\":%u}", r.name, why,
        g_tries.n);
    settle(r);
  } else {
    say(true, "{\"file\":\"%s\",\"state\":\"failed\",\"reason\":\"%s\",\"retry\":true}", r.name, why);
  }
  set_state("failed: %s", why);
}

void failed_hard(const Request &r, const char *why) {
  say(true, "{\"file\":\"%s\",\"state\":\"failed\",\"reason\":\"%s\"}", r.name, why);
  set_state("failed: %s", why);
  settle(r);
}

// Not now; once the trip is over or the battery is up. Said once per reason.
void defer(const Request &r, const char *why) {
  char want[160];
  get_str("want", want, sizeof(want));
  if (strcmp(want, r.name) || strstr(g_state, why) == nullptr) {
    say(true, "{\"file\":\"%s\",\"state\":\"deferred\",\"reason\":\"%s\"}", r.name, why);
  }
  put_str("want", r.name);
  put_str("want_srv", r.from_server ? "1" : nullptr);
  set_state("waiting (%s): %s", why, r.name);
}

const char *why_not_now(void) {
  TripStatus s;
  trip_status(&s);
  if (s.active) return "trip";
  if (!pm_external_power()) {
    SocStatus so;
    soc_status(&so);
    if (!so.valid || so.percent < OTA_MIN_SOC) return "battery";
  }
  return nullptr;
}

void finish_busy(void) {
  g_busy = false;
  pm_no_light_sleep(false);
  pm_hold(Hold::Ota, false);
}

void run(const Request &r) {
  char url[224];
  const char *why = nullptr;
  if (!make_url(r.name, url, sizeof(url), &why)) {
    failed_hard(r, why);
    return;
  }
  if (!r.force && (why = why_not_now()) != nullptr) {
    defer(r, why);
    return;
  }

  g_busy = true;
  pm_hold(Hold::Ota, true);
  pm_no_light_sleep(true);
  set_state("waiting for Wi-Fi");
  NetStatus ns;
  const uint32_t t0 = mono_ms();
  for (net_status(&ns); !ns.connected && mono_ms() - t0 < NET_WAIT_MS; net_status(&ns)) {
    vTaskDelay(pdMS_TO_TICKS(250));
  }
  if (!ns.connected) {
    failed_soft(r, "no network");
    finish_busy();
    return;
  }

  printf("[ota] fetching %s\n", url);
  set_state("connecting: %s", r.name);
  esp_http_client_config_t hc = {};
  hc.url = url;
  hc.crt_bundle_attach = esp_crt_bundle_attach;   // public CAs, for an https file server
  hc.timeout_ms = 15000;
  hc.keep_alive_enable = true;
  hc.buffer_size = 4096;
  hc.buffer_size_tx = 1024;
  esp_https_ota_config_t oc = {};
  oc.http_config = &hc;
  esp_https_ota_handle_t h = nullptr;
  esp_err_t e = esp_https_ota_begin(&oc, &h);
  if (e != ESP_OK) {
    failed_soft(r, "cannot fetch the file");
    finish_busy();
    return;
  }

  // 1. The header, from the first few KB: whose image, which version.
  esp_app_desc_t d;
  const esp_app_desc_t *me = esp_app_get_description();
  e = esp_https_ota_get_img_desc(h, &d);
  if (e != ESP_OK) {
    esp_https_ota_abort(h);
    failed_soft(r, "no image header");
    finish_busy();
    return;
  }
  d.version[sizeof(d.version) - 1] = 0;
  d.project_name[sizeof(d.project_name) - 1] = 0;
  printf("[ota] image: %s %s, built %s %s\n", d.project_name, d.version, d.date, d.time);
  if (strncmp(d.project_name, me->project_name, sizeof(d.project_name))) {
    esp_https_ota_abort(h);
    failed_hard(r, "not an mCOLD image");
    finish_busy();
    return;
  }
  if (!r.force && vercmp(d.version, me->version) <= 0) {
    esp_https_ota_abort(h);
    say(true, "{\"file\":\"%s\",\"ver\":\"%s\",\"state\":\"skipped\",\"reason\":\"not newer\",\"running\":\"%s\"}",
        r.name, d.version, me->version);
    set_state("skipped: %s is not newer than %s", d.version, me->version);
    settle(r);
    finish_busy();
    return;
  }

  // 2. The body, straight into the other slot. esp_ota_end checks the
  //    image's SHA-256 and (3.) the signature once it is all there.
  const int total = esp_https_ota_get_image_size(h);
  say(false, "{\"ver\":\"%s\",\"state\":\"downloading\",\"pct\":0}", d.version);
  int shown = 0;
  for (;;) {
    e = esp_https_ota_perform(h);
    if (e != ESP_ERR_HTTPS_OTA_IN_PROGRESS) break;
    const int got = esp_https_ota_get_image_len_read(h);
    const int pct = total > 0 ? (int)((int64_t)got * 100 / total) : 0;
    set_state("downloading %s: %d%%", d.version, pct);
    if (pct >= shown + 10) {
      shown = pct - pct % 10;
      say(false, "{\"ver\":\"%s\",\"state\":\"downloading\",\"pct\":%d}", d.version, shown);
    }
  }
  if (e != ESP_OK || !esp_https_ota_is_complete_data_received(h)) {
    esp_https_ota_abort(h);
    failed_soft(r, "download broke off");
    finish_busy();
    return;
  }
  e = esp_https_ota_finish(h);
  if (e == ESP_ERR_OTA_VALIDATE_FAILED) {
    failed_hard(r, "image check failed (signature or SHA-256)");
    finish_busy();
    return;
  }
  if (e != ESP_OK) {
    failed_soft(r, esp_err_to_name(e));
    finish_busy();
    return;
  }

  // 4. Booted next, on probation: see ota_start.
  put_str("from", me->version);
  put_str("to", d.version);
  settle(r);
  say(false, "{\"ver\":\"%s\",\"state\":\"rebooting\",\"from\":\"%s\"}", d.version, me->version);
  set_state("rebooting into %s", d.version);
  // A moment for the uplink to pass that on.
  vTaskDelay(pdMS_TO_TICKS(1500));
  fflush(stdout);
  esp_restart();
}

// ---- the version check -----------------------------------------------------

char g_sn[32] = "";

// The check URL, "<sn>" in it replaced by the box's SN.
bool check_url(char *url, size_t n) {
  char t[160];
  if (!get_str("check", t, sizeof(t))) snprintf(t, sizeof(t), "%s", OTA_CHECK_URL);
  const char *at = strstr(t, "<sn>");
  if (at) {
    snprintf(url, n, "%.*s%s%s", (int)(at - t), t, g_sn, at + 4);
  } else {
    snprintf(url, n, "%s", t);
  }
  return true;
}

// The first string member of o among names.
const char *pick(const cJSON *o, const char *const *names) {
  for (; *names; names++) {
    const cJSON *v = cJSON_GetObjectItemCaseSensitive(o, *names);
    if (cJSON_IsString(v) && v->valuestring[0]) return v->valuestring;
  }
  return nullptr;
}

// GET the check URL; a newer version named there is installed at once.
void run_check(void) {
  char url[200];
  if (!check_url(url, sizeof(url))) {
    printf("[ota] check: no URL (ota check URL, or ota base URL)\n");
    g_check = OtaCheck::NoUrl;
    return;
  }
  printf("[ota] check: %s\n", url);
  esp_http_client_config_t hc = {};
  hc.url = url;
  hc.crt_bundle_attach = esp_crt_bundle_attach;
  hc.timeout_ms = 10000;
  esp_http_client_handle_t c = esp_http_client_init(&hc);
  if (!c) {
    g_check = OtaCheck::Failed;
    return;
  }
  char body[1024];
  int got = 0, status = 0;
  if (esp_http_client_open(c, 0) == ESP_OK && esp_http_client_fetch_headers(c) >= 0) {
    status = esp_http_client_get_status_code(c);
    for (int k; got < (int)sizeof(body) - 1 &&
                (k = esp_http_client_read(c, body + got, sizeof(body) - 1 - got)) > 0;) {
      got += k;
    }
  }
  esp_http_client_cleanup(c);
  body[got] = 0;
  if (!status) {
    printf("[ota] check: no answer\n");
    g_check = OtaCheck::Failed;
    return;
  }
  // An answer of any kind came back from outside: the network is online.
  // The server team's answer is not fixed yet: the usual names are taken,
  // at the top or inside "data" / "firmware".
  static const char *const VER[] = {"version", "ver", "firmware_version", "fw_version",
                                    "latest_version", nullptr};
  static const char *const FILE_[] = {"file", "filename", "file_name", "url", "download_url",
                                      "firmware_url", "path", nullptr};
  cJSON *j = status >= 200 && status < 300 ? cJSON_Parse(body) : nullptr;
  const cJSON *o = j;
  const char *v = pick(o, VER), *f = pick(o, FILE_);
  static const char *const SUB[] = {"data", "firmware"};
  for (const char *in : SUB) {
    if (v && f) break;
    const cJSON *sub = cJSON_GetObjectItemCaseSensitive(j, in);
    if (cJSON_IsObject(sub)) {
      o = sub;
      v = pick(o, VER);
      f = pick(o, FILE_);
    }
  }
  if (!v || !f) {
    if (status == 404) {
      printf("[ota] check: HTTP 404: no firmware for this box on the server\n");
    } else {
      printf("[ota] check: HTTP %d, no version and file in: %.120s\n", status, body);
    }
    cJSON_Delete(j);
    g_check = OtaCheck::Online;
    return;
  }
  snprintf(g_latest, sizeof(g_latest), "%s", v);
  Request r = {true, true, false, ""};
  if (f[0] == '/') {
    // A path on the check URL's host.
    const char *host = strstr(url, "://");
    const char *end = host ? strchr(host + 3, '/') : nullptr;
    snprintf(r.name, sizeof(r.name), "%.*s%s", end ? (int)(end - url) : 0, url, f);
  } else {
    snprintf(r.name, sizeof(r.name), "%s", f);
  }
  cJSON_Delete(j);
  const bool newer = vercmp(g_latest, running_version()) > 0;
  say(false, "{\"state\":\"checked\",\"latest\":\"%s\",\"running\":\"%s\",\"newer\":%s}", g_latest,
      running_version(), newer ? "true" : "false");
  if (!newer) {
    g_check = OtaCheck::Online;
    return;
  }
  char done[sizeof(r.name)];
  if (get_str("done", done, sizeof(done)) && !strcmp(done, r.name)) {
    printf("[ota] check: %s was settled before; not again\n", r.name);
    g_check = OtaCheck::Online;
    return;
  }
  // Busy before the check reads as done, so the uplink keeps the radio up.
  g_busy = true;
  g_check = OtaCheck::Online;
  run(r);
  finish_busy();      // run() returned: deferred or failed (it reboots on success)
}

// ---- the image from the app --------------------------------------------------

void ble_cleanup(void) {
  g_ble.on = false;
  if (g_sb) {
    vStreamBufferDeleteWithCaps(g_sb);
    g_sb = nullptr;
  }
  finish_busy();
}

void ble_fail(const char *err, const char *why) {
  if (g_ble.h) esp_ota_abort(g_ble.h);
  g_ble.h = 0;
  g_ble.err = err;
  snprintf(g_ble.why, sizeof(g_ble.why), "%s", why);
  snprintf(g_ble_failed, sizeof(g_ble_failed), "%s", why);
  g_ble_serial = g_ble_serial + 1;
  say(true, "{\"via\":\"app\",\"state\":\"failed\",\"reason\":\"%s\"}", why);
  set_state("from the app: failed: %s", why);
  ble_cleanup();
}

// Chunks to flash, and the header checked as soon as it is in.
void ble_drain(void) {
  static uint8_t buf[4096];
  for (;;) {
    const size_t n = xStreamBufferReceive(g_sb, buf, sizeof(buf), 0);
    if (!n) return;
    const uint32_t w = g_ble.written;
    if (w < sizeof(g_ble.head)) {
      const size_t k = n < sizeof(g_ble.head) - w ? n : sizeof(g_ble.head) - w;
      memcpy(g_ble.head + w, buf, k);
    }
    if (esp_ota_write(g_ble.h, buf, n) != ESP_OK) {
      ble_fail("FLASH", "flash write failed");
      return;
    }
    g_ble.written = w + n;
    if (!g_ble.head_ok && g_ble.written >= sizeof(g_ble.head)) {
      esp_app_desc_t d;
      memcpy(&d, g_ble.head + sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t), sizeof(d));
      d.version[sizeof(d.version) - 1] = 0;
      d.project_name[sizeof(d.project_name) - 1] = 0;
      const esp_app_desc_t *me = esp_app_get_description();
      if (d.magic_word != ESP_APP_DESC_MAGIC_WORD ||
          strncmp(d.project_name, me->project_name, sizeof(d.project_name))) {
        ble_fail("IMAGE_INVALID", "not an mCOLD image");
        return;
      }
      if (vercmp(d.version, me->version) <= 0) {
        ble_fail("NOT_NEWER", "not newer than the running firmware");
        return;
      }
      snprintf(g_ble.ver, sizeof(g_ble.ver), "%s", d.version);
      g_ble.head_ok = true;
      printf("[ota] from the app: %s %s\n", d.project_name, d.version);
    }
  }
}

void ble_end(void) {
  ble_drain();
  if (!g_ble.on) return;                       // failed while draining
  if (g_ble.written != g_ble.size || !g_ble.head_ok) {
    g_ble.err = "BAD_ARGS";
    snprintf(g_ble.why, sizeof(g_ble.why), "%lu of %lu bytes", (unsigned long)g_ble.written,
             (unsigned long)g_ble.size);
    return;                                    // still receiving: the app may send the rest
  }
  set_state("from the app: checking %s", g_ble.ver);
  const esp_err_t e = esp_ota_end(g_ble.h);    // SHA-256 and signature
  g_ble.h = 0;
  if (e != ESP_OK) {
    ble_fail("IMAGE_INVALID", e == ESP_ERR_OTA_VALIDATE_FAILED ? "image check failed (signature or SHA-256)"
                                                               : esp_err_to_name(e));
    return;
  }
  if (esp_ota_set_boot_partition(g_ble.part) != ESP_OK) {
    ble_fail("FLASH", "cannot switch the boot slot");
    return;
  }
  put_str("from", running_version());
  put_str("to", g_ble.ver);
  put_str("via", "ble");
  say(true, "{\"ver\":\"%s\",\"via\":\"app\",\"state\":\"rebooting\",\"from\":\"%s\"}", g_ble.ver,
      running_version());
  set_state("from the app: rebooting into %s", g_ble.ver);
  g_ble.err = nullptr;
  g_ble.on = false;
  g_ble_serial = g_ble_serial + 1;
  esp_timer_create_args_t a = {};
  a.callback = [](void *) { esp_restart(); };
  a.name = "ota_reboot";
  esp_timer_handle_t t;
  if (esp_timer_create(&a, &t) == ESP_OK) esp_timer_start_once(t, OTA_BLE_REBOOT_MS * 1000ULL);
}

void ble_pass(void) {
  if (g_ble.abort_req) {
    if (g_ble.h) esp_ota_abort(g_ble.h);
    g_ble.h = 0;
    g_ble.abort_req = false;
    snprintf(g_ble_failed, sizeof(g_ble_failed), "%s", g_ble.why);
    g_ble_serial = g_ble_serial + 1;
    say(false, "{\"via\":\"app\",\"state\":\"aborted\",\"reason\":\"%s\"}", g_ble.why);
    set_state("from the app: aborted: %s", g_ble.why);
    ble_cleanup();
    g_ble.done = true;
    return;
  }
  if (g_ble.end_req) {
    g_ble.end_req = false;
    ble_end();
    g_ble.done = true;
    return;
  }
  ble_drain();
}

void confirm(void) {
  char from[32];
  get_str("from", from, sizeof(from));
  if (esp_ota_mark_app_valid_cancel_rollback() != ESP_OK) {
    printf("[ota] could not mark this image valid\n");
    return;
  }
  g_pending = false;
  pm_hold(Hold::Ota, false);
  put_str("from", nullptr);
  put_str("to", nullptr);
  put_str("via", nullptr);
  say(true, "{\"ver\":\"%s\",\"state\":\"ok\",\"from\":\"%s\"}", running_version(), from);
  set_state("idle; %s confirmed", running_version());
}

void task(void *) {
  for (;;) {
    ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(g_ble.on ? 20 : g_pending ? 1000 : LOOK_MS));

    if (g_ble.on || g_ble.end_req || g_ble.abort_req) {
      ble_pass();
      continue;
    }
    if (g_pending) {
      if ((g_connected || (g_via_ble && g_app_auth)) && !g_no_confirm) {
        confirm();
      } else if ((int32_t)(mono_ms() - g_verify_by) >= 0) {
        printf("[ota] this image never reached the broker: back to the last one\n");
        fflush(stdout);
        esp_ota_mark_app_invalid_rollback_and_reboot();
      }
      continue;
    }
    g_connected = false;

    if (g_check_req) {
      g_check_req = false;
      run_check();
      continue;
    }

    Request r;
    portENTER_CRITICAL(&g_mux);
    r = g_req;
    g_req.on = false;
    portEXIT_CRITICAL(&g_mux);
    if (!r.on) {
      // A request that had to wait: its turn yet?
      char want[160], srv[4];
      if (!get_str("want", want, sizeof(want)) || why_not_now()) continue;
      r = {true, get_str("want_srv", srv, sizeof(srv)), false, ""};
      snprintf(r.name, sizeof(r.name), "%s", want);
    }
    run(r);
  }
}

}  // namespace

void ota_start(const char *sn) {
  snprintf(g_sn, sizeof(g_sn), "%s", sn ? sn : "");
  char s[sizeof(g_out)];
  if (get_str("report", s, sizeof(s))) {      // not yet heard by the server
    memcpy(g_out, s, sizeof(g_out));
    g_out_serial = 1;
    g_out_kept = true;
  }

  const esp_partition_t *run = esp_ota_get_running_partition();
  esp_ota_img_states_t st;
  char to[32];
  const bool updating = get_str("to", to, sizeof(to));
  if (run && esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY) {
    // On probation. The pm hold keeps the chip from sleeping meanwhile:
    // a deep-sleep wake runs the bootloader, which takes a still-pending
    // image for one that failed and goes back.
    g_pending = true;
    char t[4];
    // From the app: the box may have no Wi-Fi at all, so the app passing
    // AUTH again (a tap, BLE, the tag's key) proves it too, and the person
    // gets longer to tap.
    g_via_ble = get_str("via", t, sizeof(t)) && !strcmp(t, "ble");
    const uint32_t window = g_via_ble ? OTA_VERIFY_BLE_MS : OTA_VERIFY_MS;
    g_verify_by = mono_ms() + window;
    pm_hold(Hold::Ota, true);
    if (get_str("noconfirm", t, sizeof(t))) {
      g_no_confirm = true;
      put_str("noconfirm", nullptr);
    }
    printf("[ota] new image %s on %s: %s within %lu s\n", running_version(), run->label,
           g_no_confirm ? "bench rollback test, will NOT confirm"
           : g_via_ble  ? "confirms itself on reaching the broker or on the app's AUTH"
                        : "confirms itself on reaching the broker",
           (unsigned long)(window / 1000));
    set_state("new image, waiting for the broker");
  } else if (updating) {
    if (strcmp(to, running_version())) {
      // Downloaded and rebooted into, but this is not it: the bootloader
      // came back here.
      say(true, "{\"ver\":\"%s\",\"state\":\"rolled_back\",\"running\":\"%s\"}", to, running_version());
      set_state("%s rolled back", to);
    }
    put_str("from", nullptr);
    put_str("to", nullptr);
    put_str("via", nullptr);
  }
  xTaskCreatePinnedToCore(task, "ota", 8192, nullptr, 2, &g_task, 0);
}

void ota_request(const char *name, bool from_server, bool force) {
  if (!name) return;
  while (*name == ' ' || *name == '"') name++;
  char n[sizeof(g_req.name)];
  snprintf(n, sizeof(n), "%s", name);
  for (size_t l = strlen(n); l && strchr(" \"\r\n", n[l - 1]); l--) n[l - 1] = 0;
  if (!*n) return;             // the server clearing its retained message
  if (from_server) {
    char done[sizeof(n)];
    if (get_str("done", done, sizeof(done)) && !strcmp(done, n)) return;
  }
  if (g_busy || g_pending) {
    printf("[ota] busy; %s not taken\n", n);
    return;
  }
  portENTER_CRITICAL(&g_mux);
  g_req.on = true;
  g_req.from_server = from_server;
  g_req.force = force;
  memcpy(g_req.name, n, sizeof(g_req.name));
  portEXIT_CRITICAL(&g_mux);
  if (g_task) xTaskNotifyGive(g_task);
}

bool ota_busy(void) { return g_busy || g_pending || g_req.on; }

bool ota_needs_broker(void) { return g_pending; }

void ota_on_connected(void) {
  g_connected = true;
  if (g_task) xTaskNotifyGive(g_task);
}

bool ota_outbox(char *buf, size_t n, uint32_t *serial) {
  portENTER_CRITICAL(&g_mux);
  const bool any = g_out[0] != 0;
  if (any) snprintf(buf, n, "%s", g_out);
  *serial = g_out_serial;
  portEXIT_CRITICAL(&g_mux);
  return any;
}

void ota_outbox_sent(uint32_t serial) {
  portENTER_CRITICAL(&g_mux);
  const bool clear = serial == g_out_serial && g_out_kept;
  if (clear) g_out_kept = false;
  portEXIT_CRITICAL(&g_mux);
  if (clear) put_str("report", nullptr);
}

bool ota_set_base(const char *url) {
  if (!url || (strncmp(url, "http://", 7) && strncmp(url, "https://", 8)) || strlen(url) >= 128) {
    return false;
  }
  put_str("base", url);
  return true;
}

bool ota_get_base(char *out, size_t n) { return get_str("base", out, n); }

void ota_print(void) {
  const esp_partition_t *run = esp_ota_get_running_partition();
  const esp_partition_t *next = esp_ota_get_next_update_partition(nullptr);
  esp_ota_img_states_t st = ESP_OTA_IMG_UNDEFINED;
  if (run) esp_ota_get_state_partition(run, &st);
  const char *sn = st == ESP_OTA_IMG_VALID            ? "valid"
                   : st == ESP_OTA_IMG_PENDING_VERIFY ? "pending verify"
                   : st == ESP_OTA_IMG_NEW            ? "new"
                   : st == ESP_OTA_IMG_INVALID        ? "invalid"
                   : st == ESP_OTA_IMG_ABORTED        ? "aborted"
                                                      : "undefined (flashed over USB)";
  char base[128], done[160], want[160];
  get_str("base", base, sizeof(base));
  get_str("done", done, sizeof(done));
  get_str("want", want, sizeof(want));
  printf("  running %s on %s (%s); updates go to %s\n", running_version(), run ? run->label : "?", sn,
         next ? next->label : "?");
  printf("  base    %s\n", base[0] ? base : "(none: ota base URL)");
  char chk[200];
  const bool own = get_str("check", chk, sizeof(chk));
  check_url(chk, sizeof(chk));
  static const char *const CHK[] = {"not yet", "asked", "online", "no answer", "no URL"};
  printf("  check   %s (%s); last: %s%s%s\n", chk, own ? "set" : "default", CHK[(int)g_check],
         g_latest[0] ? ", newest " : "", g_latest);
  printf("  state   %s\n", g_state);
  if (g_pending) {
    printf("  confirm by reaching the broker%s in %ld s%s\n", g_via_ble ? " or the app's AUTH" : "",
           (long)((int32_t)(g_verify_by - mono_ms()) / 1000), g_no_confirm ? " (bench: will not)" : "");
  }
  if (want[0]) printf("  waiting %s\n", want);
  if (done[0]) printf("  last    %s (from the server; named again, it is ignored)\n", done);
  if (g_out[0]) printf("  told    %s%s\n", g_out, g_out_kept ? "  (not sent yet)" : "");
  const esp_partition_t *bad = esp_ota_get_last_invalid_partition();
  if (bad) printf("  rolled back from %s once\n", bad->label);
}

void ota_test_rollback(void) { put_str("noconfirm", "1"); }

// ---- the version check -------------------------------------------------------

void ota_check_now(void) {
  if (g_check == OtaCheck::Asked) return;
  g_check = OtaCheck::Asked;
  g_check_req = true;
  if (g_task) xTaskNotifyGive(g_task);
}

OtaCheck ota_check_state(void) { return g_check; }

bool ota_set_check(const char *url) {
  if (!url || !*url) {
    put_str("check", nullptr);
    return true;
  }
  if ((strncmp(url, "http://", 7) && strncmp(url, "https://", 8)) || strlen(url) >= 160) return false;
  put_str("check", url);
  return true;
}

bool ota_get_check(char *out, size_t n) { return check_url(out, n); }

// ---- the image from the app ----------------------------------------------------

const char *ota_ble_begin(uint32_t size, const char *version) {
  if (g_busy || g_pending || g_ble.on || g_req.on) return "BUSY";
  const char *why = why_not_now();
  if (why) return !strcmp(why, "trip") ? "ALREADY_ACTIVE" : "LOW_BATTERY";
  if (version && *version && vercmp(version, running_version()) <= 0) return "NOT_NEWER";
  const esp_partition_t *part = esp_ota_get_next_update_partition(nullptr);
  if (!part || !size || size > part->size) return "BAD_ARGS";
  g_sb = xStreamBufferCreateWithCaps(BLE_BUF, 1, MALLOC_CAP_SPIRAM);
  if (!g_sb) return "NO_MEMORY";
  esp_ota_handle_t h = 0;
  // Sequential: each sector erased as it is reached, not the whole slot
  // first (seconds the app would wait for an answer).
  if (esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &h) != ESP_OK) {
    vStreamBufferDeleteWithCaps(g_sb);
    g_sb = nullptr;
    return "FLASH";
  }
  g_busy = true;
  pm_hold(Hold::Ota, true);
  pm_no_light_sleep(true);
  g_ble.end_req = false;
  g_ble.abort_req = false;
  g_ble.done = false;
  g_ble.size = size;
  g_ble.received = 0;
  g_ble.written = 0;
  g_ble.h = h;
  g_ble.part = part;
  g_ble.head_ok = false;
  g_ble.ver[0] = 0;
  g_ble.err = nullptr;
  g_ble.why[0] = 0;
  g_ble_failed[0] = 0;
  g_ble.on = true;
  g_ble_serial = g_ble_serial + 1;
  say(false, "{\"via\":\"app\",\"state\":\"receiving\",\"size\":%lu}", (unsigned long)size);
  set_state("from the app: receiving %lu bytes", (unsigned long)size);
  if (g_task) xTaskNotifyGive(g_task);
  return nullptr;
}

bool ota_ble_write(uint32_t offset, const uint8_t *data, size_t n) {
  if (!g_ble.on || g_ble.end_req || g_ble.abort_req || !g_sb) return false;
  if (offset != g_ble.received || !n || offset + n > g_ble.size) return false;
  if (xStreamBufferSpacesAvailable(g_sb) < n) return false;
  if (xStreamBufferSend(g_sb, data, n, 0) != n) return false;
  g_ble.received = offset + n;
  if (g_task) xTaskNotifyGive(g_task);
  return true;
}

// Hands the request to the task and waits for it: the handle is the task's.
static void ble_request(volatile bool *flag, uint32_t wait_ms) {
  g_ble.done = false;
  *flag = true;
  if (g_task) xTaskNotifyGive(g_task);
  for (uint32_t t = 0; !g_ble.done && t < wait_ms; t += 20) vTaskDelay(pdMS_TO_TICKS(20));
}

const char *ota_ble_end(char *version, size_t vn, char *why, size_t wn) {
  if (!g_ble.on) {
    snprintf(why, wn, "%s", g_ble_failed[0] ? g_ble_failed : "nothing being received");
    return "NOT_ACTIVE";
  }
  ble_request(&g_ble.end_req, 30000);
  if (!g_ble.done) {
    snprintf(why, wn, "the check took too long");
    return "FLASH";
  }
  snprintf(version, vn, "%s", g_ble.ver);
  snprintf(why, wn, "%s", g_ble.why);
  return g_ble.err;
}

bool ota_ble_abort(const char *why) {
  if (!g_ble.on) return false;
  snprintf(g_ble.why, sizeof(g_ble.why), "%s", why ? why : "aborted");
  ble_request(&g_ble.abort_req, 5000);
  return true;
}

void ota_ble_state(OtaBleState *out) {
  out->on = g_ble.on;
  out->size = g_ble.size;
  out->received = g_ble.received;
  out->written = g_ble.written;
  snprintf(out->failed, sizeof(out->failed), "%s", g_ble_failed);
  out->serial = g_ble_serial;
}

void ota_on_app_auth(void) {
  g_app_auth = true;
  if (g_task) xTaskNotifyGive(g_task);
}
