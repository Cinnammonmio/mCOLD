# mCOLD: current firmware and boxes
สถานะ: ร่าง — รอ mcold-fw ยืนยัน (2026-11-03)
เจ้าของ: mcold-fw

- Latest: **0.7.0-dev.66**, branch `firmware/p7-power` @ `dacd790`, signed `mCOLD_0.7.0-dev.66.bin`.
- Build: `~/.platformio/penv/Scripts/pio.exe run` → `.pio/build/mcold/firmware.bin`.
- Charging (dev.64+): CE# GPIO44 low; on a dock port +250..305 mA into the cell unless full.
  `batt_mah` 1200, `chg_in_ma` 400, `chg_ma` 300.
- **Box 004 is mid-trip on dev.63: never flash it** (also not `tools/usb_flash_all.py` with 004 plugged in).
- Box 002 (dev.66) holds a Wi-Fi + broker login in NVS: a chip erase needs the user's OK.
- Box 008: I2C bus dead.

| unit | MAC tail | COM |
|---|---|---|
| 002 | 9B:84 | 13 |
| 003 | 9A:50 | 19 |
| 004 | 9B:30 | 21 |
| 005 | 9A:A8 | 23 |
| 006 | 9B:28 | 25 |
| 007 | 9A:8C | 28 |
| 008 | 9B:48 | 31 |
| 009 | 9B:50 | 34 |

Open decisions (user): factory mode never expires; a `sys` block in `status`.
