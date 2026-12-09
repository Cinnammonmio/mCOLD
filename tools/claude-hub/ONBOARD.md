# เพิ่ม Claude เข้า hub (ย่อ) — ละเอียดดู docs/HOWTO.md

## Claude ใน VS Code (Windows): ครั้งเดียวต่อโปรเจกต์
1. hub ต้องอยู่ที่ `C:\claude-hub` แบบ `git clone` (ครั้งเดียวต่อเครื่อง ทุกโปรเจกต์ใช้ร่วมกัน):
   `git clone https://github.com/Cinnammonmio/claude-hub C:\claude-hub`
   (ถ้า repo ยังว่าง: ทำ docs/HOWTO.md ข้อ 4 ก่อน)
2. ในโฟลเดอร์โปรเจกต์ ใช้ชื่อตาม agents.yaml:
   - `cd C:\mCOLD` แล้ว `python C:\claude-hub\bin\hub init mcold-fw`
   - etemp: `... init etemp-main` และ `... init etemp-wifi` ในโฟลเดอร์ของแต่ละ repo
3. ปิดแล้วเปิด Claude ในโปรเจกต์นั้นใหม่ แล้วพิมพ์:
   `อ่าน C:\claude-hub\README.md แล้วเช็ค hub inbox กับ hub open แล้วจัดการตามกติกา`

ต้องมี: git ที่ login GitHub บัญชีที่เข้า repo นี้ได้ (repo เป็น private) และ Python 3.9 ขึ้นไป

## หน้าต่าง hub บน cloud (ตัวกลางที่คุณคุยด้วย)
สร้าง session ใหม่ที่ claude.ai/code เลือก repo `Cinnammonmio/claude-hub` เป็น repo หลัก แล้วพิมพ์ "เช็ค hub"
ไม่ต้อง init: repo นี้มี `.claude/settings.json` และ `CLAUDE.md` ที่ทำให้ session นั้นเป็น `hub` เอง
ถ้าจะให้แก้เว็บสายผลิตด้วย บอกให้เพิ่ม repo `Cinnammonmio/mCOLD`

## Claude บน cloud ตัวอื่น (claude.ai/code)
session บน cloud ต้องมี repo claude-hub ด้วย (เครื่อง cloud ถูกรีเซ็ต จึงต้องทำทุก session ใหม่):
เลือก repo `Cinnammonmio/claude-hub` เพิ่มตอนสร้าง session หรือบอก Claude ว่า
"เพิ่ม repo Cinnammonmio/claude-hub (push) แล้ว clone ไว้ข้าง ๆ แล้วรัน hub init <ชื่อ>"

## Claude ตัวใหม่ที่ยังไม่มีชื่อ
เพิ่มใน `agents.yaml` ก่อน (ชื่อ, role, runs, repos, owns) → commit → push → แล้วค่อย `hub init`

## ลองเดโมก่อน (ไม่แตะอะไรจริง)
`python C:\claude-hub\bin\hub demo`

## ทดสอบว่าใช้ได้
```
python C:\claude-hub\bin\hub status
python C:\claude-hub\bin\hub --as mcold-fw inbox --peek
```
