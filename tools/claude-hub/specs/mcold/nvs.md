# mCOLD: NVS keys the line writes
สถานะ: ร่าง — รอ mcold-fw ยืนยัน (ร่างโดย flasher จาก notes/firmware.md 2026-11-02 16:10, 17:10)
เจ้าของ: mcold-fw · ใช้โดย: flasher (`flasher/mflash/nvsimage.py`)

Partition `nvs` at **0x9000**, size **0x4000**. The line builds it with esp-idf-nvs-partition-gen v2.

| ns/key | type | written by | meaning | since |
|---|---|---|---|---|
| `sys/sn` | str | line | serial number `<lot>-<unit>` | — |
| `mqtt/host` | str | line | broker 1 host | — |
| `mqtt/port` | u16 | line | broker 1 port | — |
| `mqtt/user`, `mqtt/pass` | str | line | broker 1 login | — |
| `net/s0..s4` | str | line | Wi-Fi SSIDs, 5 slots; the box joins any it finds | — |
| `net/p0..p4` | str | line | Wi-Fi passwords | — |
| `net/i0..i4` | blob 16 | line | static IP: four uint32 ip, gw, mask, dns (`esp_ip4_addr_t` order); absent = DHCP | — |
| `ota/base` | str | line | firmware file server base URL | — |
| `cfg/<key>` | i32 | line | config values (see mqtt.md `settings` for the keys) | — |
| `cfg/schema` | u32 | line | **3**; goes up when `cfg` keys change meaning | — |
| `factory/on` | u8 | line, console `factory on` | factory mode; cleared by `FACTORY_DONE` | dev.65 |
| `dbg/host` | str | line | debug broker (client 2) host; absent: the build's default | dev.66 |
| `dbg/port` | u16 | line | absent: broker 1's port | dev.66 |
| `dbg/user`, `dbg/pass` | str | line | absent: broker 1's login | dev.66 |
| `dbg/tls` | u8 | — | reserved, **not read** in dev.66 | — |

Written by the firmware itself (the line leaves them out): `sys/hang`, `cfgdoc/rev`, `cfgdoc/frev`, `ack/*`, `rpc/*`.
A change to any key above: the owner edits this file and `hub publish`es it first.
