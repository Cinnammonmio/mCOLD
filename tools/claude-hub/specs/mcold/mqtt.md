# mCOLD: MQTT topics
สถานะ: ร่าง — รอ mcold-fw ยืนยัน (จาก notes/firmware.md ถึง 2026-11-03 13:40; อ้างอิงหลัก firmware docs/server/mqtt-topics.md 1.4)
เจ้าของ: mcold-fw · ใช้โดย: flasher (`mflash/mqttlink.py`, `mflash/sim.py`)

## Broker 1 (production)
Box → out (`mcold/<sn>/...`):

| topic | retained | what | when |
|---|---|---|---|
| `online` | yes | `1` / `0` (will) | connect / drop |
| `status` | yes | = GET_STATUS: time, temp {ok,c}, power {soc,mv,ma,charge,external}, gnss, storage, fw {ver,slot}, net {connected,ssid,rssi,ip,mac}, trip | every 30 s in factory mode, every 5 min otherwise (**to confirm**) |
| `settings` | yes | `{config:{key:value}, editable:[keys], server_rev, factory_rev, network:{wifi:[{ssid,dhcp}]}}` | on change / connect |
| `config/state` | yes | `{rev, applied:[...], errors:{}, state: ok|refused, factory?, why?}` | after a config doc |
| `ota/state` | yes | OTA progress / result | during OTA |
| `rpc/reply` | no | `{id, ok, ...}` or `{id, ok:false, err}` | per rpc |
| `records` | — | trip records | during upload |
| `debug/state` | yes | `{on, until?, min_left, channels, period_ms, broker: connecting|connected|unreachable|not set}` or `{on:false, broker:"off"}` | on change |

Nothing else is sent all the time (13:40).

To the box (`mcold/v1/<sn>/...`):

| topic | retained | what |
|---|---|---|
| `rpc` | no | `{id, cmd, ...args}` → `mcold/<sn>/rpc/reply` (see rpc.md) |
| `config` | yes | settings document `{rev, config:{...}, wifi:{add:[{ssid,pass,dhcp,ip..}], del:[ssid]}, ota_base?, factory?:true}` |
| `firmware` | yes | file name under `ota/base` → OTA |
| `debug/ctl` | **no** (a retained one is ignored) | `{id, on, min, channels, period_ms}` / `{id, on:false}` |

**Config document revs**: a doc with `"factory":true` moves `factory_rev`, and is accepted only in factory mode
or within 10 min after FACTORY_DONE (this boot). A plain doc moves `server_rev`. A rev ≤ the current one is ignored.
Refused: `config/state` `{rev, factory:true, state:"refused", why:"factory mode is off"}`.

## Broker 2 (debug, client 2, dev.66): see debug.md
