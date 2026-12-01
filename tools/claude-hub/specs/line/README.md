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
config keys with ranges, test steps with fallbacks. A new product (etemp) needs its `specs/<product>/*` first.

## Rules the line keeps
- Never flash a box mid-trip; a chip erase only with the user's OK when the box holds data.
- A box whose firmware lacks a needed command **fails**; it is never passed untested.
- Passwords live only in the station's site.ini / settings page, never in git or the hub.
