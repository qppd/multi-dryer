# Flow Charts

Control-flow diagrams (Mermaid — renders on GitHub).

---

## 1. Controller Boot Flow

```mermaid
flowchart TD
    A["Power on / reset"] --> B["setup()<br/>1. SSR pins forced LOW (fail-safe)"]
    B --> C["2. initLoadCell() — UART2 to Arduino Uno<br/>restore calibration factor from Uno (9600 baud)"]
    C --> D["3. initSHT31() — I2C @100 kHz<br/>auto-detect 0x44 / 0x45<br/>(Adafruit_SHT31, soft reset)"]
    D --> E["4. initPID() — MANUAL (off)"]
    E --> F["5. initDrying() — restore<br/>session + config from NVS"]
    F --> G["6. initEspNow() — pair peer<br/>+ register callbacks"]
    G --> H{"Saved session?"}
    H -->|"PAUSED"| I["Stay PAUSED — all outputs off"]
    H -->|"DRYING"| J["Resume DRYING — PID back on,<br/>HX711 offset re-applied from NVS"]
    H -->|"none / COMPLETE"| K["IDLE — config restored<br/>(setpoint + water-loss target)"]
    I --> L["loop()"]
    J --> L
    K --> L
```

---

## 2. Main Loop (every iteration)

```mermaid
flowchart TD
    A["loop()"] --> B["updateSHT31()<br/>rate-limited 2 s poll<br/>(readBoth, re-probe after 3 fails)"]
    B --> C["pidCOMPUTE()<br/>heat or vent — SHT31 vent guard<br/>(PID_v1 throttles to 2 s)"]
    C --> D["updateDrying()<br/>1 Hz tick — weight cache, water loss,<br/>EDT, auto-complete, session save"]
    D --> E["espnowUpdate()<br/>dequeue 1 cmd + 1 Hz status"]
    E --> F["5 s debug status print"]
    F --> A
```

---

## 3. Drying State Machine

```mermaid
stateDiagram-v2
    [*] --> IDLE: boot — no saved session
    [*] --> DRYING: boot — saved DRYING
    [*] --> PAUSED: boot — saved PAUSED
    IDLE --> DRYING: START_DRYING
    DRYING --> PAUSED: PAUSE_DRYING
    PAUSED --> DRYING: RESUME_DRYING
    DRYING --> COMPLETE: water loss ≥ target
    COMPLETE --> IDLE: STOP_DRYING
    COMPLETE --> DRYING: START_DRYING
    PAUSED --> IDLE: STOP_DRYING
    DRYING --> IDLE: STOP_DRYING / manual override
    IDLE --> IDLE: manual HEATER/FAN/EXHAUST
```

> **Boot-resume:** `initDrying()` restores a saved session from NVS — a DRYING
> session re-enables the PID; a PAUSED session stays off. Completed sessions
> clear the NVS marker, so a finished cycle always boots to IDLE.

---

## 4. PID + Sensor-Fail Decision

```mermaid
flowchart TD
    A["pidCOMPUTE()"] --> B{"PID mode == AUTOMATIC?"}
    B -->|"NO (MANUAL)"| Z["Return — outputs untouched"]
    B -->|"YES"| C{"SHT31 valid?"}
    C -->|"NO"| V["VENT SAFETY:<br/>heater OFF, inlet OFF<br/>exhaust fan ON"]
    C -->|"YES"| D["pid.Compute()"]
    D --> E{"PID_OUTPUT > 0?"}
    E -->|"YES"| H["HEAT:<br/>SSR1 PTC + SSR3 inlet ON<br/>SSR4 OFF"]
    E -->|"NO"| V2["VENT:<br/>SSR1 + SSR3 OFF<br/>SSR4 exhaust fan ON"]
    V --> Z
    H --> Z
    V2 --> Z
```

---

## 5. ESP-NOW Command Path (HMI → Controller)

```mermaid
sequenceDiagram
    participant UI as LVGL screen (HMI)
    participant H as serial_protocol (HMI)
    participant C as espnow_link (Controller)
    participant S as State machine / PID

    UI->>H: button callback
    H->>H: optimistic UI state (instant)
    H->>C: EspNowCmdPacket (7 B)
    C->>C: validate + enqueue (8-slot ring)
    C->>C: dequeue 1 per loop
    C->>S: handleCmd()
    S-->>C: effect (start/pause/…)
    C-->>H: status packet (1 Hz, corrects UI)
```

---

## 6. Load Cell Node Protocol Flow (Controller → Uno)

```mermaid
sequenceDiagram
    participant E as ESP32 Controller
    participant U as Arduino Uno (HX711)

    E->>U: "get-weight" every ~150 ms
    U->>E: "WEIGHT_KG:<kg>" (3 decimals)

    E->>U: "tare" (when HMI requests)
    U->>E: "TARE:STARTED", "TARE:OK", "TARE_OFFSET:<n>"

    E->>U: "calibrate:<grams>" (when HMI requests)
    U->>E: "CALIBRATION:CALCULATING", "CALIBRATION:SUCCESS", "CAL_FACTOR:<f>", "EEPROM:SAVED", "CALIBRATION:COMPLETE"

    E->>U: "factor:get" / "factor:<f>"
    U->>E: "CAL_FACTOR:<f>" / "CAL_FACTOR_SET:<f>"

    E->>U: "offset:get" / "offset:set:<n>"
    U->>E: "TARE_OFFSET:<n>" / "OFFSET:OK"
```

---

## 7. ESP-NOW Pairing Flow

```mermaid
sequenceDiagram
    participant Serial1 as Controller Serial
    participant Serial2 as HMI Serial
    participant C as Controller
    participant H as HMI

    Serial1->>C: "[ESP-NOW] Controller MAC: XX:XX:XX:XX:XX:XX"
    C->>H: (user pastes MAC into HMI CONTROLLER_PEER_MAC)
    Serial2->>H: "[HMI] HMI MAC: YY:YY:YY:YY:YY:YY"
    H->>C: (user pastes MAC into controller HMI_PEER_MAC)
    C->>C: ESP-NOW add_peer OK
    H->>H: ESP-NOW add_peer OK
```

---

> Related: [`../system-architecture.md`](../system-architecture.md) ·
> [`api/espnow-protocol.md`](../api/espnow-protocol.md) ·
> [`guides/bring-up-checklist.md`](../guides/bring-up-checklist.md)