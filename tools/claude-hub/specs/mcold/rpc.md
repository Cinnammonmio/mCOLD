# mCOLD: rpc commands (MQTT `mcold/v1/<sn>/rpc`, console `rpc ...`, BLE)
สถานะ: ร่าง — รอ mcold-fw ยืนยัน
เจ้าของ: mcold-fw · ใช้โดย: flasher (`profiles/mcold.yaml` steps)

Request `{id, cmd, ...args}`; reply on `mcold/<sn>/rpc/reply` `{id, ok, ...}`.
Errors: `UNKNOWN_CMD` (the line then falls back), `NOT_FACTORY` (write command outside factory mode).

| cmd | factory mode only | args | reply | since |
|---|---|---|---|---|
| `GET_STATUS` | no | — | = `status` | — |
| `GET_INFO` | no | — | sn, fw, mac ... | — |
| `GET_DEBUG` | no (read-only) **— to confirm after shipping** | — | reset, boot, uptime_s (since this reset), coredump, heap, min_heap, internal, min_internal, largest_internal, psram, factory_mode, fw, elf | internal*: dev.66 |
| `FACTORY_TEST` | yes | items [i2c,temp,gnss,logtest], gnss_s | raw values + `ok` per item; logtest refused during a trip `{"err":"a trip is running","ok":false}` | dev.65 |
| `IDENTIFY` | yes | s (seconds) | lights + beeps | dev.65 |
| `FACTORY_DONE` | yes | — | factory mode off (factory docs still taken 10 min, this boot) | dev.65 |
| `DIAG_RUN` | yes | items [i2c,temp,gnss,accel,nfc,charger,rails,logtest,leds,buzzer,epd] | FACTORY_TEST shape | **not built** (diag phase 1) |
| `START_TRIP`, `STOP_TRIP` | — | — | — | — |

Notes:
- `FACTORY_TEST` holds the rpc lock for its whole run (logtest ~2 min + gnss up to 75 s).
- On battery the box may deep-sleep during an MQTT rpc (no pm hold). Fine on a USB rack.
