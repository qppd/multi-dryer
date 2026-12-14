# Block Diagram

System block diagram (Mermaid — renders on GitHub).

```mermaid
flowchart TB
    subgraph AC["220 VAC Mains"]
        M[AC-L / AC-N]
    end

    subgraph PWR["Power"]
        PSU["220 V → 12 V 5 A PSU"]
        BUCK["12 V → 5 V 3 A buck"]
        F1["Fuse 10A"] & F2["Fuse 2A"] & F3["Fuse 2A"]
        TCO["Thermal cutoff<br/>(heater branch)"]
    end

    subgraph CTRL["CONTROLLER — ESP32 38-pin (WROOM-32)"]
        direction TB
        ESP["ESP32 SoC"]
        subgraph MOD["Firmware modules"]
            SHT["SHT31_CONFIG.h"]
            LC["DRYER_STATE.h"]
            PID["PID_CONFIG.h<br/>+ vent guard"]
            LNK["espnow_link.h"]
            SHARED["espnow_protocol.h<br/>(shared, byte-identical)"]
        end
    end

    subgraph UNODE["LOAD-CELL NODE — Arduino Uno"]
        UNO["Arduino Uno"]
        HX["HX711 ADC<br/>(DOUT 34 → D4, SCK 35 → D5)"]
        CELL["Load cells 4× 50 kg<br/>(summed bridge)"]
    end

    subgraph SENS["Sensors"]
        S31["SHT31<br/>temp/humidity<br/>(I2C 21/22)"]
    end

    subgraph SSR["SSR Bank — 3× SSR-40DA 40 A (3–32 VDC in)"]
        R1["SSR1 — PTC heater<br/>(GPIO 25)"]
        R3["SSR3 — inlet fan<br/>(GPIO 26)"]
        R4["SSR4 — exhaust fan<br/>(GPIO 27)"]
    end

    subgraph LOADS["AC Loads"]
        HTR["PTC heater 1500 W"]
        IF["Inlet fan"]
        EF["Exhaust fan"]
    end

    subgraph HMI["HMI — ESP32-S3 + 7″ touch LCD"]
        HMI_ESP["ESP32-S3"]
        DSP["RGB LCD 800×480<br/>(ST7262)"]
        TCH["GT911 touch"]
        subgraph HMI_MOD["Firmware modules"]
            PROTO["serial_protocol.*<br/>(ESP-NOW)"]
            PRESETS["drying_presets.*<br/>(NVS presets)"]
            OPT["ui_optimistic_state.*<br/>(instant feedback)"]
            SM["screen_manager.*<br/>6 screens + alerts"]
        end
        LVGL["LVGL 8.x UI"]
    end

    M --> PSU --> BUCK --> ESP
    ESP --> S31
    ESP --> UNO
    UNO --> HX
    CELL --> HX
    S31 -.->|I2C| SHT
    HX -.->|kg| LC
    SHT --> PID
    PID --> LC
    LC --> LNK
    LNK -. "ESP-NOW 1 Hz status" .-> PROTO
    PROTO -. "commands" .-> LNK
    PRESETS --> LVGL
    OPT --> LVGL
    SM --> LVGL
    PROTO --> LVGL
    LVGL --> DSP
    TCH --> LVGL
    HMI_ESP --> DSP & TCH
    M --> F1 --> TCO --> R1
    M --> F2 --> R3
    M --> F3 --> R4
    R1 --> HTR
    R3 --> IF
    R4 --> EF
```

## Legend

| Block | Notes |
|---|---|
| Mains | 220 VAC, fused per branch (10/2/2 A) |
| PSU | 220 V → 12 V 5 A PSU + 12 V → 5 V 3 A buck (5 V rail → ESP32; onboard regulator makes 3.3 V) |
| Thermal cutoff | Mandatory, in series with the PTC heater branch |
| SSR bank | 3× SSR-40DA 40 A (SSR1 heater, SSR3 inlet, SSR4 exhaust); opto-isolated 3–32 VDC input; firmware forces inputs LOW at boot |
| Controller | ESP32; runs state machine, PID, safety; owns SHT31, ESP-NOW, UART2 to Uno |
| Load-cell node | Arduino Uno; owns HX711, tare/calibrate; EEPROM persists factor+offset |
| ESP-NOW | Wireless, channel 1, packed binary packets — `espnow_protocol.h` is byte-identical on both boards (see `api/espnow-protocol.md`) |
| Sensors | SHT31 on I2C (Adafruit_SHT31, 2 s poll, 0x44/0x45 auto-detect); HX711 is on the Uno |
| HMI | ESP32-S3 + 7″ RGB LCD (ST7262) + GT911 touch; LVGL 8.x; 6 screens (boot, dashboard, control, analytics, diagnostics, HOW TO USE); drying presets in NVS; optimistic button feedback; alerts |