# etemp: specs (2 CPUs)
etemp has two CPUs: **main** (`Cinnammonmio/etemp-v2-main`, agent `etemp-main`) and **Wi-Fi**
(`Cinnammonmio/etemp-v2-wifi`, agent `etemp-wifi`). Fill these so the production line web
(agent `flasher`) can flash, test and ship etemp the way it does mCOLD:

| file | owner | what the line needs |
|---|---|---|
| `main.md` | etemp-main | chip, how to flash it (port, tool, offsets, boot mode), versions, console/test commands |
| `wifi.md` | etemp-wifi | the same for the Wi-Fi CPU |
| `inter-cpu.md` | etemp-main + etemp-wifi | the link between the two CPUs: wires, protocol, who owns what |
| `nvs.md` | etemp-main | settings stored at flash time (SN, Wi-Fi, broker, ...) and where |
| `mqtt.md` | etemp-main | topics in/out, status, commands, config documents, OTA |

Look at `specs/mcold/*` for the shape the line already uses. Status line at the top of each file.
