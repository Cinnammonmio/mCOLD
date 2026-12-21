# mCOLD: console strings the line parses (USB 303A:4003)
สถานะ: ร่าง — รอ mcold-fw ยืนยัน
เจ้าของ: mcold-fw · ใช้โดย: flasher (`static/usb.js` factoryOn, Dock tools)

| command | reply the line looks for | since |
|---|---|---|
| `factory on` | `factory mode on` (**to confirm**: exact text, and does `factory/on` survive a reboot? 15:40 says yes) | dev.65 |
| `factory` | on / off | dev.65 |
| `trip` | `  no trip running` / `  trip_id    <uuid>, running` | — |
| `health` | `unknown ... never` for an untried device; `  battery      +NNN.N mA  into the cell`; charger `fast charge` | — |
| `logtest` | `all passed`; during a trip `  not during a trip: its samples would be lost (trip stop first)` | dev.65 |
| `debug` | `  debug broker HOST:PORT` and `  state  {json}` | dev.66 |
| `debug on [MIN]`, `debug off` | — ; expiry prints `[debug] its time is up` then `[debug] off` | dev.66 |
| `debug server set H P [U PW]` | `  stored` | dev.66 |
| `debug server clear` | `  cleared: the default broker again` | dev.66 |
| `version`, `sn`, `wifi`, `mqtt set`, `config set`, `rpc GET_STATUS` | unchanged since dev.63 | — |

`health` right after boot: `display` stays `unknown` until the first refresh (~15 s), `gnss` until its first
session: wait and ask again (up to 60 s), not a fail.
