---
name: OTA
lang: th
version: 1.1
status: draft
date: 2026-12-16
firmware: 0.7.0-dev.75
---

# mCOLD — อัปเดต firmware (OTA)

เอกสารนี้สำหรับ**ทีมแอป**และ**ทีม server** เขียนโดยฝั่ง firmware ตกลงกันเมื่อ 16 ธ.ค. 2026 ทุกอย่างในนี้ทดสอบกับกล่อง 002 แล้ว (ข้อ 8)

## 1. สามทางที่ firmware ใหม่เข้ากล่อง

| ทาง | ใครเริ่ม | ต้องมี | ใครต้องทำอะไร |
|---|---|---|---|
| **A. กล่องเช็คเองหลังจบ trip** | กล่อง อัตโนมัติ | Wi-Fi ที่ออกเน็ตได้ | **server**: endpoint `…/devices/<sn>/firmware/latest` + ไฟล์ firmware (ข้อ 4) |
| **B. server สั่งทาง MQTT** | server | Wi-Fi ที่ออกเน็ตได้ | server: ส่งชื่อไฟล์ที่ `mcold/v1/<sn>/firmware` (มีอยู่แล้ว, [`server/server-mqtt-brief.md`](server/server-mqtt-brief.md)) |
| **C. แอปส่งไฟล์ทาง BLE** | ผู้ใช้กดใน popup ของแอป | มือถือแตะ NFC (กล่องไม่ต้องมี Wi-Fi) | **แอป**: popup + ส่งไฟล์ (ข้อ 5) |

ทั้งสามทางใช้ไฟล์เดียวกัน คือไฟล์ที่ build แล้ว sign แล้ว ชื่อ `mCOLD_<version>.bin` เช่น `mCOLD_0.7.0-dev.73.bin` (ราว 1.6 MB) โฟลเดอร์ที่ตกลงกับ server ไว้คือ `https://drive.siamatic.co.th/media/firmwares/` ([`server/server-mqtt-brief.md`](server/server-mqtt-brief.md) ข้อ 8) ซึ่งตั้งเป็น `ota_base` ของกล่อง

## 2. สิ่งที่กล่องตรวจทุกครั้ง (ทุกทาง)

ไม่มีทางไหนข้ามได้ ไฟล์จะมาจาก server ไหนหรือแอปไหนก็ตาม

1. **เป็น image ของ mCOLD** (ชื่อ project ใน header)
2. **เวอร์ชันใหม่กว่าที่รันอยู่** เทียบแบบตัวเลข: `0.10` ใหม่กว่า `0.9`, `dev.10` ใหม่กว่า `dev.9` และ release ใหม่กว่า pre-release ของตัวเอง (`0.7.1` > `0.7.1-dev.5`) เวอร์ชันเท่าเดิมหรือเก่ากว่าไม่ติดตั้ง
3. **SHA-256 ของไฟล์** ไฟล์ขาดหรือเสียไม่ถูกบูต
4. **ลายเซ็น (RSA-3072)** ต้อง sign ด้วย key ของโปรเจกต์ (`tools/sign_app.py` key ไม่อยู่ใน repo) ไฟล์ที่ไม่ได้ sign หรือ sign ด้วย key อื่นเข้าไม่ได้
5. **ไม่ระหว่าง trip และแบตต้อง ≥ 30%** (หรือเสียบ USB) ถ้าไม่ผ่าน ทาง A/B จะรอแล้วทำเองเมื่อพร้อม ทาง C ได้ error ทันที
6. **ทดลองใช้หลังรีบูต (rollback)** image ใหม่บูตแบบ "รอยืนยัน" ถ้าไม่ได้ยืนยันในเวลาที่กำหนด หรือ crash ก่อน กล่องกลับไปใช้ตัวเดิมเอง
   - ทาง A/B: ยืนยันเมื่อต่อ broker ได้ ภายใน 3 นาที
   - ทาง C: ยืนยันเมื่อต่อ broker ได้ **หรือแอปต่อ BLE แล้ว AUTH ผ่าน** ภายใน 10 นาที

## 3. Wi-Fi และ BLE รอบ trip (ใหม่ใน dev.71)

```
START_TRIP ──► กล่องตอบ + event TRIP_START ──► ตัด BLE ของแอป (~0.5 วินาที) และปิด Wi-Fi
   │
   │  ระหว่าง trip: ไม่มี Wi-Fi เลย (เสียบ USB ก็ไม่เปิด) และไม่ประกาศ BLE
   │  แตะ NFC ยังเปิด BLE 60 วินาทีได้เหมือนเดิม (ดูสถานะ / จบ trip)
   ▼
STOP_TRIP ──► แอปที่ต่ออยู่ต่อได้ต่อ (ส่ง trip ทาง BLE ได้), กล่องหยุดประกาศ BLE
   │          แอปตัดเมื่อไร BLE ปิดทันที (ไม่ค้าง 5 วินาทีแบบเดิม) ครั้งต่อไปต้องแตะ NFC
   │
   │  Wi-Fi เปิด มีเวลา 5 นาทีหาเน็ต:
   │   - ลองทุกเครือข่ายที่ตั้งไว้ที่อยู่ในระยะ ทีละตัว จากแรงสุด
   │   - ต่อได้แล้วต้องออกเน็ตได้ (broker หรือ server อัปเดตตอบ) ภายใน 20 วินาที ไม่งั้นข้ามไปตัวถัดไป
   │   - ได้เน็ต: ส่ง status + แถวของ trip, เช็คเวอร์ชัน (ทาง A) และอัปเดตถ้ามีตัวใหม่
   ▼
ใช้แบต: งานเสร็จแล้วปิด Wi-Fi (ภายใน 30 วินาที) · หาเน็ตไม่ได้ใน 5 นาทีก็ปิด แล้วหลับยาวจนกว่าจะมีทริปใหม่ (ตั้งแต่ dev.76 ไม่มีรอบเช็คอิน)
เสียบ USB: ต่อค้างไว้เหมือนเดิม
```

ผลที่ทีมอื่นต้องรู้:

- **server ไม่เห็น `status` ระหว่าง trip แล้ว** (เดิมได้ทุก 5 นาที) ตอนเริ่ม trip ถ้ากล่องต่อ broker อยู่จะส่ง `status` (`trip.active: true`) และ `online: "0"` ก่อนปิด หลังจบ trip ได้ `status` ทันทีที่ต่อเน็ตได้ alarm ที่เกิดระหว่างทางยังรู้ได้จาก `alarms_raised` และ `last_alarm` ใน `status`
- **แอป:** หลัง `STOP_TRIP` กล่องยังไม่มี Wi-Fi ในวินาทีนั้น จึงส่ง event `TRIPS_PENDING` แทบทุกครั้ง แอปเสนอผู้ใช้ "ส่งข้อมูลทางแอป" (`SEND_TRIPS`, [`app/ble-protocol.md`](app/ble-protocol.md) ข้อ 7) หรือปล่อยให้กล่องส่งเองทาง Wi-Fi ก็ได้ ถ้าส่งทั้งสองทาง server กรองซ้ำด้วย `(trip_id, seq)`
- **แอป:** หลัง `START_TRIP` การเชื่อมต่อจะถูกตัดเสมอ ให้แสดงว่าเริ่ม trip สำเร็จจากคำตอบ แล้วไม่ต้องลองต่อใหม่เอง

## 4. ทาง A: กล่องเช็คเวอร์ชันเองหลังจบ trip (สำหรับทีม server)

เมื่อจบ trip และกล่องต่อ Wi-Fi ได้ กล่องเรียก HTTP GET **ครั้งเดียวต่อเครือข่าย**:

```
GET https://api.siamatic.work/tlog/api/v1/devices/<sn>/firmware/latest
```

`<sn>` คือ SN ของกล่อง เช่น `.../devices/mCDV1-L0169-1069-002/firmware/latest` (path จากทีม server 16 ธ.ค. 2026 ฝังใน firmware ตั้งแต่ 0.7.0-dev.74) ตั้ง URL อื่นเองได้ที่ console ด้วย `ota check <URL>` (ใส่ `<sn>` ได้) และ `ota check clear` กลับไปใช้ค่านี้

คำตอบที่กล่องต้องการ (HTTP 2xx, JSON):

```json
{"version":"0.7.1","file":"mCOLD_0.7.1.bin"}
```

| ช่อง | ความหมาย |
|---|---|
| `version` | เวอร์ชันล่าสุดที่ให้กล่องนี้ใช้ ตรงกับใน image (`PROJECT_VER`) |
| `file` | URL เต็ม `https://…` ของไฟล์ (แนะนำ) หรือ path บน host เดียวกัน `/…` หรือชื่อไฟล์ใน `ota_base` (ตัวอักษร ตัวเลข `._-+` เท่านั้น) |

**รูปแบบคำตอบยังไม่ตกลงกับทีม server** กล่องจึงรับชื่ออื่นที่ใช้กันบ่อยด้วย ทั้งที่ระดับบนสุดหรือข้างใน `data` / `firmware`:
`version`, `ver`, `firmware_version`, `fw_version`, `latest_version` และ `file`, `filename`, `file_name`, `url`, `download_url`, `firmware_url`, `path`
เช่น `{"data":{"firmware_version":"0.7.1","download_url":"https://…/mCOLD_0.7.1.bin"}}` ใช้ได้ (ทดสอบแล้ว)

**HTTP 404** (ตอนนี้ server ตอบ `{"error":"not found"}`) = ยังไม่มี firmware สำหรับกล่องนี้ กล่องไม่ทำอะไร

- `version` ใหม่กว่าที่รันอยู่ → กล่องดาวน์โหลด `file` ทันที แล้วตรวจตามข้อ 2 และรีบูต
- เท่าเดิมหรือเก่ากว่า → ไม่ทำอะไร
- ไฟล์ที่เคยจัดการไปแล้ว (ติดตั้ง ข้าม หรือพังจนเลิกลอง) ไม่โหลดซ้ำแม้ server ยังชี้อยู่
- https ใช้ใบรับรองจาก CA สาธารณะ (เช่น Let's Encrypt) ได้เลย
- **คำตอบ HTTP แบบไหนก็ได้ (แม้ 404) ถือว่าเครือข่ายนี้ออกเน็ตได้** กล่องใช้ GET นี้เป็นตัวเช็คเน็ตด้วย ควรตอบเร็ว (กล่องรอ 10 วินาที)

กล่องรายงานผลที่ `mcold/<sn>/ota/state` (retained) เหมือนทาง B และมีสถานะใหม่:

```json
{"state":"checked","latest":"0.7.1","running":"0.7.0","newer":true}
{"ver":"0.7.1","state":"downloading","pct":40}
{"ver":"0.7.1","state":"rebooting","from":"0.7.0"}
{"ver":"0.7.1","state":"ok","from":"0.7.0"}
{"ver":"0.7.1","state":"rolled_back","running":"0.7.0"}
{"file":"mCOLD_0.7.1.bin","state":"deferred","reason":"battery"}
```

ทาง C มี `"via":"app"`: `{"via":"app","state":"receiving","size":1642496}`, `{"ver":"0.7.1","via":"app","state":"rebooting","from":"0.7.0"}`, `{"via":"app","state":"failed","reason":"..."}` ส่งขึ้นเมื่อกล่องได้ต่อ broker ครั้งถัดไป

## 5. ทาง C: แอปอัปเดตทาง BLE (สำหรับทีมแอป)

### เมื่อไรแสดง popup

1. แอปถาม server ที่เดียวกับข้อ 4 (`…/devices/<sn>/firmware/latest` ด้วย SN จาก NFC/INFO) แล้วโหลด `file` มาเก็บไว้ในเครื่อง
2. แตะ NFC แล้วต่อ BLE เทียบ `fw` จาก INFO/`GET_INFO` กับ `version` ตามกฎข้อ 2.2 ถ้าของ server ใหม่กว่า ให้ขึ้น popup **"มี firmware ใหม่ X.Y.Z อัปเดตเลยไหม"** ผู้ใช้กดเอง ไม่อัปเดตเงียบๆ
3. ไม่ขึ้น popup ถ้า trip กำลังวิ่ง (`GET_STATUS` → `trip.active`) และควรบอกถ้าแบตต่ำกว่า 30% และไม่ได้เสียบ USB (`power.soc`, `power.external`) เพราะกล่องจะปฏิเสธ

### ลำดับ

```
แตะ NFC → ต่อ BLE → subscribe RESPONSE + EVENT → AUTH
  │
  ├─ OTA_BEGIN {"size":1642496,"version":"0.7.1"}
  │     ← {"ok":true,"running":"0.7.0","chunk":240,"window":16384}
  │
  ├─ เขียน OTA_DATA (d2a50006) ซ้ำๆ: [offset 4 ไบต์ little-endian][ข้อมูล ≤ chunk ไบต์]
  │     ← EVENT {"ev":"OTA","state":"receiving","received":16384,"size":1642496,"pct":1} …
  │
  ├─ OTA_END
  │     ← {"ok":true,"version":"0.7.1","from":"0.7.0","reboot_ms":1500}
  │     กล่องรีบูต 1.5 วินาทีต่อมา (BLE หลุด)
  │
  └─ ให้ผู้ใช้ "แตะกล่องอีกครั้ง" (key เปลี่ยนเมื่อรีบูต) → ต่อ BLE → AUTH
        กล่องยืนยัน image ใหม่ · GET_INFO → fw ต้องเป็น 0.7.1 = สำเร็จ
        ถ้าไม่มีใครต่อ (และกล่องไม่ได้ต่อ broker) ใน 10 นาที กล่องกลับเป็น 0.7.0 เอง
```

### characteristic ใหม่: OTA_DATA

| UUID | คุณสมบัติ | ค่า |
|---|---|---|
| `d2a50006-3818-4667-a205-b3ed9c37b8a5` | write, write without response | `[u32 offset LE][ข้อมูล]` ยาวไม่เกิน MTU − 3 (`chunk` คือส่วนข้อมูล = MTU − 7) |

- ต้อง AUTH แล้ว และต้องเรียก `OTA_BEGIN` ก่อน
- กล่องรับเฉพาะชิ้นที่ `offset` ตรงกับ `received` ปัจจุบันพอดี ชิ้นอื่นถูกทิ้ง (write with response จะได้ ATT error)
- **flow control:** ส่งล่วงหน้าได้ไม่เกิน `window` ไบต์ (16 KB) จาก `received` ล่าสุดที่กล่องบอก แล้วรอ event `OTA` ถัดไป
- ถ้าไม่มี event เกิน 3 วินาที: เรียก `GET_OTA` เอา `received` แล้วส่งต่อจากตรงนั้น
- ใช้ write without response เร็วกว่า (วัดได้ ~15 KB/s, 1.6 MB ราว 110 วินาทีที่ MTU 247)

### คำสั่ง

| คำสั่ง | ✎ | Argument | ผลลัพธ์ |
|---|---|---|---|
| `OTA_BEGIN` | ✎ | `size` (ไบต์ จำเป็น), `version` (แนะนำ: ปฏิเสธทันทีถ้าไม่ใหม่กว่า ไม่ต้องส่งไฟล์ก่อน) | `running`, `chunk`, `window` |
| `OTA_END` | ✎ | | `version`, `from`, `reboot_ms` แล้วกล่องรีบูต |
| `OTA_ABORT` | ✎ | | `aborted`: มีการรับค้างอยู่ไหม |
| `GET_OTA` | | | `running`, `receiving`, `received` / `size` (ระหว่างรับ), `last_failed` (ถ้าครั้งล่าสุดพัง) |

error ของ `OTA_BEGIN` / `OTA_END`:

| `err` | เมื่อ |
|---|---|
| `NOT_SUPPORTED` | ไม่ได้มาทาง BLE |
| `NOT_AUTHORIZED` | ยังไม่ AUTH |
| `BUSY` | กำลังอัปเดตอยู่ (ทางไหนก็ตาม) หรือ image ใหม่ยังรอยืนยัน |
| `ALREADY_ACTIVE` | trip กำลังวิ่ง |
| `LOW_BATTERY` | แบต < 30% และไม่ได้เสียบ USB |
| `NOT_NEWER` | `version` (หรือเวอร์ชันใน header ของไฟล์) ไม่ใหม่กว่าที่รันอยู่ |
| `BAD_ARGS` | `size` ผิด หรือ `OTA_END` ก่อนส่งครบ (มี `received` บอก ส่งที่เหลือแล้วเรียกใหม่ได้) |
| `IMAGE_INVALID` | ไม่ใช่ image ของ mCOLD หรือ SHA-256 / ลายเซ็นไม่ผ่าน ต้องเริ่มใหม่ |
| `NOT_ACTIVE` | `OTA_END` โดยไม่ได้ `OTA_BEGIN` หรือการรับถูกยกเลิกไปแล้ว (`msg` บอกสาเหตุ) |
| `NO_MEMORY`, `FLASH` | ฝั่งกล่องมีปัญหา ลองใหม่ได้ |

### event `OTA` (ช่อง EVENT)

```json
{"ev":"OTA","state":"receiving","received":16384,"size":1642496,"pct":1}
{"ev":"OTA","state":"failed","reason":"not newer than the running firmware"}
```

- `receiving` มาทุก 4 KB หรือทุกครึ่งวินาที `received` คือไบต์ที่กล่องรับแล้วตามลำดับ ใช้ทั้งแสดง % และ flow control
- `failed` มาเมื่อกล่องเลิกรับเอง เช่น header ไม่ผ่าน (รู้ตั้งแต่ ~300 ไบต์แรก) หรือเขียน flash ไม่ได้ แอปต้องเริ่ม `OTA_BEGIN` ใหม่

### ถ้าหลุดกลางทาง

การรับถูกยกเลิก (ไม่มี resume ข้ามการเชื่อมต่อ) กล่องยังรันตัวเดิมปกติ แตะใหม่แล้วเริ่ม `OTA_BEGIN` ตั้งแต่ต้น

## 6. ทาง B: server สั่งทาง MQTT (มีอยู่แล้ว)

server publish ชื่อไฟล์ (retained) ที่ `mcold/v1/<sn>/firmware` กล่องโหลดจาก `ota_base` แล้วตรวจตามข้อ 2 (กล่องที่ใช้แบตเห็นคำสั่งตอนจบ trip ครั้งถัดไป หรือตอนเสียบสาย: ตั้งแต่ dev.76 นอก trip กล่องหลับยาว) รายละเอียดใน [`server/server-mqtt-brief.md`](server/server-mqtt-brief.md) และ `firmware/PROTOCOL.md` หมายเหตุ: ตั้งแต่ dev.71 กล่องไม่ต่อ Wi-Fi ระหว่าง trip คำสั่งนี้จึงถึงกล่องหลังจบ trip เท่านั้น (ซึ่งเป็นเวลาที่อัปเดตได้อยู่แล้ว)

## 7. คำสั่ง console (bench)

| คำสั่ง | ทำอะไร |
|---|---|
| `ota` | เวอร์ชันที่รัน, slot, URL ที่ใช้เช็ค, ผลเช็คล่าสุด, สถานะ |
| `ota check` | เช็คเวอร์ชันเดี๋ยวนี้ (ต้องมี Wi-Fi) |
| `ota check <URL>` / `ota check clear` | ตั้ง URL ที่ใช้เช็ค (`<sn>` แทนด้วย SN) / กลับไปใช้ค่าในข้อ 4 |
| `ota base <URL>` | โฟลเดอร์ไฟล์ firmware |
| `wifi off` / `wifi on` | จำลองไม่มี Wi-Fi (ใน RAM รีบูตแล้วกลับมา) |

## 8. ทดสอบแล้ว (กล่อง 002, 16 ธ.ค. 2026)

| ทดสอบ | ผล |
|---|---|
| `START_TRIP` ทาง BLE | แอปถูกตัด 0.6 วินาทีหลังได้คำตอบ, Wi-Fi ปิด, 60 วินาทีระหว่าง trip ไม่มีการต่อ Wi-Fi และไม่ประกาศ BLE |
| แตะ (`ble on`) ระหว่าง trip แล้ว `STOP_TRIP` | แอปต่ออยู่ต่อ, ได้ `TRIPS_PENDING`, `SEND_TRIPS` ครบ 100%, กล่องหยุดประกาศ |
| หลังจบ trip | Wi-Fi ต่อ, broker ตอบ, เช็ค (`latest.json` บน PC) เจอ 0.7.0-dev.71 ใหม่กว่า → โหลด 1.6 MB ใน 14 วินาที → รีบูต → ต่อ broker → ยืนยัน |
| `OTA_BEGIN` เวอร์ชันเก่า | `NOT_NEWER` |
| แอปส่ง 0.7.0-dev.72 ทาง BLE (ปิด uplink ไว้) | 1,642,496 ไบต์ใน 108 วินาที, `OTA_END` ok, รีบูต, แตะใหม่ + AUTH → ยืนยัน |
| แอปส่ง 0.7.0-dev.73 ทาง BLE (เปิด uplink) | 114 วินาที, รีบูต, ยืนยันด้วย broker |

ยังไม่ได้ทดสอบกับเครื่องจริง: โหมดแบต (ปิด Wi-Fi ภายใน 30 วินาทีหลังงานเสร็จ) และการข้ามเครือข่ายที่ต่อได้แต่ไม่ออกเน็ต (ต้องมีเครือข่ายแบบนั้นในระยะ)

## 9. รอคำตอบ

1. ~~path~~ ได้แล้ว (ข้อ 4) · **ทีม server:** รูปแบบคำตอบ (ชื่อช่อง `version` และ `file`) เมื่อมี firmware ให้กล่อง
2. **ทีม server:** URL ที่แอปใช้โหลดไฟล์ firmware (ใช้ที่เดียวกับ `ota_base` ได้ไหม)
3. **ทีมแอป:** รับลำดับข้อ 5 ไหม โดยเฉพาะการให้ผู้ใช้แตะอีกครั้งหลังรีบูตเพื่อยืนยัน
