# Production line web (`mflash web`)
สถานะ: ใช้งานใน demo; ยังไม่ได้ลองกับกล่องจริง
เจ้าของ: flasher · repo Cinnammonmio/mCOLD `flasher/` (branch `claude/lucid-galileo-sb8exi`)
Full docs: `flasher/docs/web.md` there. This file is what firmware sessions need to know.

## Stages a box goes through
| stage | how | needs from the firmware |
|---|---|---|
| `usb` | browser flashes over Web Serial (esptool-js): bootloader, partitions, otadata, firmware, **NVS image** | NVS keys (`specs/<product>/nvs.md`), flash layout |
| `line` | over Wi-Fi → MQTT, many boxes at once: online + IP, status, DIAG_RUN (or FACTORY_TEST), a person confirms identify/LEDs/buzzer/screen, debug pull, config doc, OTA to the final firmware | rpc in factory mode, status, settings, config docs, OTA |
| `ship` | FACTORY_DONE, customer Wi-Fi in, factory Wi-Fi kept as DHCP | factory docs in the 10-min window |
| `retest` | the line set again, before or after shipping; after: USB console `factory on` first | console `factory on`, GET_DEBUG `factory_mode` |
| `soak` | long test: status + GET_DEBUG every 60 s until stopped, then findings (offline > 5 min, restart, new core dump, temp read failures, internal RAM < 10 KB) | GET_DEBUG answered outside factory mode |
| `config` | one box's config values from the page: a settings doc with the changed keys; `factory` in factory mode, plain after shipping (moves server_rev) | `settings.editable`, `config/state` |

## Per product
A product = a profile yaml in `flasher/profiles/` (mcold.yaml today): flash layout, NVS keys,
config keys with ranges, test steps with fallbacks. A new product needs its `specs/<product>/*` first.

| product | specs | line profile |
|---|---|---|
| mCOLD | `specs/mcold/` | `mcold.yaml`: done (demo; not yet tried on boards) |
| etemp v2 | `specs/etemp/` | not started: needs the USB connector + download mode of both CPUs, and factory test commands (none exist in 2.1.6e) |
| e-temp v3 | `specs/etemp-v3/` (= etemp + pinout) | after etemp: a variant of the etemp profile (own firmware files, product name/SN, board-model check before flashing and after boot) |

## Rules the line keeps
- Never flash a box mid-trip; a chip erase only with the user's OK when the box holds data.
- A box whose firmware lacks a needed command **fails**; it is never passed untested.
- Passwords live only in the station's site.ini / settings page, never in git or the hub.

## State and open items (kept current by `hub`)
Updated 2026-12-09, when the hub window took over the line from the `flasher` session.

**Done** (branch `claude/lucid-galileo-sb8exi`, PR Cinnammonmio/mCOLD#5; 70 tests; demo `python3 -m mflash.web --demo`):
add a box over USB in the browser (NVS image), line tests over MQTT with questions in each tile,
OTA to the final firmware, ship (factory off, customer Wi-Fi), retest before/after shipping
(after: USB `factory on`), long test (soak) with findings, per-device settings, debug view + stream,
SN summary/CSV, firmware library, settings page. **Never tried on a real box yet.**

**Open**
1. **User decision:** per-device settings after shipping. The web sends a *plain* settings doc
   (moves the box's `server_rev`); mcold-fw says that goes against the firmware's design and
   recommends factory docs only, i.e. factory mode on over USB first, like the retest. If the user
   agrees: `flasher/mflash/web/line.py` `set_device_config` + the settings dialog in
   `flasher/mflash/web/static/app.js` must require factory mode (reuse the retest's factoryOn flow).
2. Small fixes from mcold-fw's confirmed specs (dev.66): the sim answers `NOT_FACTORY` where the
   firmware answers `NOT_AUTHORIZED` over MQTT (`flasher/mflash/sim.py`); `config/state` may be
   `partial` (now treated as a failure); GET_INFO fields (proto, hw "Foam V.1", idf, authorized).
3. Try the web on one real mCOLD box (dev.66+; **not box 004**, mid-trip; box 002 erase only with
   the user's OK). Needs the station's site.ini / settings page filled (Wi-Fi, broker; never in git).
4. **etemp v2 profile** blocked on: the USB connector + download mode of both CPUs (etemp users to
   confirm), and factory test commands (none in 2.1.6e; new firmware needs their users' OK).
   Facts in specs/etemp/: both CPUs flashed over USB; main also needs a LittleFS image at 0xAF0000;
   per-box data = main's EEPROM blob (nvs.md); the SN must exist on the server first.
5. **e-temp v3**: a variant of the etemp profile; no board id in the firmware today
   (specs/etemp-v3/README.md proposals), so the line cannot tell v2 from v3 until it reports one.
