# mCOLD: debug mode (client 2, broker 2)
สถานะ: ร่าง — รอ mcold-fw ยืนยัน (จาก 2026-11-02 17:10 และ 2026-11-03 13:40, dev.66)
เจ้าของ: mcold-fw · ใช้โดย: flasher (debug dialog, `mflash/sim.py`)

Switched by `debug/ctl` on broker 1 (mqtt.md). While on, client 2 connects to the debug broker
(`dbg/*` NVS, nvs.md). QoS 0, not retained, one message a second per channel; nothing buffered while
broker 2 is down (power rows dropped, log waits in its 8 KB ring). Switches itself off at expiry.

| topic (broker 2) | content |
|---|---|
| `mcold/<sn>/debug/power` | `{from: utc_ms|null, mono, period_ms 100..1000, mv?, soc?, charge?, pg?, fault?, rows:[{ma}] ≤10}` — `ma` 0.1 mA steps, **+ into the cell**, `null` = failed reading; mv/soc absent if the gauge did not answer; charge/pg/fault absent if the charger did not answer; `charge` ∈ "not charging", "pre-charge", "fast charge", "charge done", "unknown"; `fault` raw register, 0 = none. Sent only when it has rows. |
| `mcold/<sn>/debug/sys` | `{from, mono, period_ms:1000, rows:[{heap, min_heap, internal, psram, up_s, factory}]}` — bytes; `factory` is **0/1**; watch `internal` (~25 KB streaming, trouble < ~10 KB) |
| `mcold/<sn>/debug/net` | `{from, mono, period_ms:1000, rows:[{wifi (bool), rssi (absent when wifi false), broker1 (bool)}]}` |
| `mcold/<sn>/debug/log` | `{lines:[...], dropped?: bytes}` — whole console lines; not sent when nothing new |
| `mcold/v1/<sn>/debug/cmd` (in) | `DEBUG_SET {channels, period_ms}` or any rpc; changes things only in factory mode |
| `mcold/<sn>/debug/reply` | replies by `id` |

Not streamed in dev.66: accel, gnss, temp (temperature and GNSS fix only in `status`).
