/*
 * ============================================================
 *  ROLLER SHUTTER CONTROLLER v2.0 — ESP32-C3
 *  MCU: ESP32-C3 SuperMini (RISC-V, single-core)
 * ============================================================
 *
 * Modbus RTU Holding Registers:
 *   HR 0 [W] Command       0=STOP, 2=OPEN, 4=CLOSE, 6=CALIBRATE
 *                           (auto-cleared to 0xFFFF after processing)
 *   HR 1 [R] State         0=STOP, 1=OPENING, 2=OPEN, 3=CLOSING,
 *                           4=CLOSED, 5=CALIBRATING
 *   HR 2 [W] Target Pos    0-100 (auto-cleared to 0xFFFF after processing)
 *   HR 3 [R] Current Pos   0-100 (real-time estimate)
 *   HR 4 [W] Address       50-80 (saved to EEPROM, auto-restart)
 *   HR 5 [R] UP_TIME       calibrated time in 100ms units
 *   HR 6 [R] DOWN_TIME     calibrated time in 100ms units
 *   HR 7 [R] ACS_UP_PP     ACS712 UP channel peak-to-peak ADC (0-4095)
 *   HR 8 [R] ACS_DOWN_PP   ACS712 DOWN channel peak-to-peak ADC (0-4095)
 *   HR 9 [R] ACS_STATUS    bit0=installed, bit1=flowing, bit2=grace, bit3=endstop
 *
 * EEPROM Layout (flash-backed):
 *   0x00 [1B]  Magic byte (0xA5 = valid data)
 *   0x01 [1B]  Modbus address (uint8_t)
 *   0x02 [4B]  UP_TIME in ms (uint32_t)
 *   0x06 [4B]  DOWN_TIME in ms (uint32_t)
 *
 * Pinout (HARDWARE_VERSION >= 42):
 *   GPIO 5  = UP SSR relay   (active HIGH, G3MB-202PL via BC547C)
 *   GPIO 1  = DOWN SSR relay (active HIGH, G3MB-202PL via BC547C)
 *   GPIO 2  = DOWN button    (active LOW, external 10k + internal pull-up)
 *   GPIO 3  = UP button      (active LOW, external 10k + internal pull-up)
 *   GPIO 4  = ACS712 current sensor — UP channel (ADC1_CH4)
 *   GPIO 0  = ACS712 current sensor — DOWN channel (ADC1_CH0)
 *   GPIO 10 = Modbus UART RX (RS-485 auto-direction)
 *   GPIO 20 = Modbus UART TX (RS-485 auto-direction)
 *   USB CDC = Debug serial (115200 baud)
 *   (For HARDWARE_VERSION < 42: GPIO 0 = UP relay, GPIO 5 = ACS DOWN)
 *
 * NOTE: GPIO 2 is a strapping pin on ESP32-C3. The board includes an
 *       external 10k pull-up, but holding DOWN during boot will pull
 *       GPIO 2 LOW and affect boot mode.
 *
 * Serials:
 *   Serial       (USB CDC) — Debug output (115200, when DEBUG_ENABLED)
 *   modbusSerial (UART1)   — Modbus RTU (9600, GPIO 10 RX / GPIO 20 TX)
 *
 * Libraries:
 *   ModbusSerial — https://github.com/epsilonrt/modbus-serial
 *   Bounce2      — https://github.com/thomasfredericks/Bounce2
 */

#include <WiFi.h>
#include <EEPROM.h>
#include <ModbusSerial.h>
#include <Bounce2.h>
#include <esp_task_wdt.h>
#include <esp_idf_version.h>

// ============================================================
// DEBUG CONFIGURATION
// When true, debug messages are printed to Serial (USB CDC).
// ============================================================
#define DEBUG_ENABLED    false
#define HARDWARE_VERSION 42

#if DEBUG_ENABLED
  #define DBG_PRINTF(...)  Serial.printf(__VA_ARGS__)
#else
  #define DBG_PRINTF(...)
#endif

// ============================================================
// PIN DEFINITIONS
// ============================================================
#if HARDWARE_VERSION < 42
    #define UP_RELAY_PIN    0
    #define DOWN_RELAY_PIN  1
    #define DOWN_BTN_PIN    2
    #define UP_BTN_PIN      3
    #define ACS_UP_PIN      4
    #define ACS_DOWN_PIN    5
#else
    #define UP_RELAY_PIN    5
    #define DOWN_RELAY_PIN  1
    #define DOWN_BTN_PIN    3
    #define UP_BTN_PIN      2
    #define ACS_UP_PIN      4
    #define ACS_DOWN_PIN    0
#endif

// ============================================================
// MODBUS SERIAL PINS (UART1)
// ============================================================
#define MODBUS_RX_PIN   10
#define MODBUS_TX_PIN   20

// ============================================================
// CONFIGURATION — DEFAULTS & LIMITS
// ============================================================
#define DEFAULT_UP_TIME    30000UL    // Default full-open time (ms)
#define DEFAULT_DOWN_TIME  30000UL    // Default full-close time (ms)
#define MIN_TRAVEL_TIME    1000UL     // Min valid calibrated/EEPROM travel time (ms)
#define MAX_TRAVEL_TIME    120000UL   // Max valid calibrated/EEPROM travel time (ms)
#define SLAT_CLOSE_PERCENT 25         // % of full travel time spent closing/opening slats at bottom (0-50)
                                      // e.g. 20% of 18.2s = ~3.6s slat compression/unstacking time
#define DEFAULT_ADDRESS    50         // Default Modbus slave address
#define MIN_ADDRESS        50
#define MAX_ADDRESS        80

// ============================================================
// ACS712 HARDWARE PRESENCE
// Set to false if ACS712 sensors are NOT installed on the board.
// When false: current sensing, end-stop detection and calibration
// are fully disabled. Only predefined/EEPROM travel times are used.
// ============================================================
#define ACS_INSTALLED      true

// ============================================================
// ACS712 CURRENT SENSING
// Adjust ACS_THRESHOLD experimentally for your motor/sensor!
// NOTE: ESP32-C3 uses 12-bit ADC (0-4095), so thresholds are
// ~4x larger than on ATmega328P (10-bit, 0-1023).
// ============================================================
#define ACS_THRESHOLD         60       // Min peak-to-peak ADC value for current detection
#define ACS_WINDOW_MS         200UL    // Measurement window in ms (10 cycles of 50Hz)
#define ACS_STARTUP_DELAY_MS  1000UL   // Ignore ACS this long after motor start
#define ACS_MIN_SAMPLES       10       // Min ADC samples required to evaluate a window

// ============================================================
// TIMING & SAFETY
// ============================================================
#define RELAY_SWITCH_DELAY_MS  20      // Hardware interlock margin (> 11ms SSR turn-off @ 50Hz)
#define DIR_CHANGE_PAUSE_MS    500UL   // Non-blocking pause before reversing motor direction
#define DEBOUNCE_MS            25      // Button debounce interval (ms)
#define BOTH_BTN_WINDOW_MS     80UL    // Chord detection window for simultaneous button press
#define CAL_PAUSE_MS           500UL   // Pause between calibration direction changes (ms)
#define CAL_SAFETY_TIMEOUT_MS  90000UL // Max time per calibration movement phase (ms)
#define CAL_MIN_VALID_TIME_MS  1500UL  // Min valid measured travel time during calibration (ms)
#define WDT_TIMEOUT_S          5       // Task watchdog timeout (seconds)
#define IDLE_YIELD_INTERVAL_MS 50UL    // Periodic 1-tick yield so IDLE0 task stays fed

// ============================================================
// ESP32 ADC
// ============================================================
#define ADC_MAX_VALUE    4095          // 12-bit ADC resolution

// ============================================================
// DIRECTIONS
// ============================================================
#define DIR_UP    0
#define DIR_DOWN  1

// ============================================================
// DEVICE STATES (reported in Modbus HR 1)
// ============================================================
#define STATE_STOP        0
#define STATE_OPENING     1
#define STATE_OPEN        2
#define STATE_CLOSING     3
#define STATE_CLOSED      4
#define STATE_CALIBRATING 5

// ============================================================
// MODBUS COMMANDS (written to Modbus HR 0)
// ============================================================
#define CMD_STOP         0
#define CMD_OPEN         2
#define CMD_CLOSE        4
#define CMD_CALIBRATE    6
#define CMD_NONE         0xFFFF  // Idle sentinel value (allows detecting CMD_STOP = 0)
#define TARGET_POS_NONE  0xFFFF  // Idle sentinel for HR 2 (allows sending 0% or repeating target)

// ============================================================
// INTERNAL MOVE MODES
// ============================================================
#define MOVE_NONE       0    // Motor stopped
#define MOVE_MANUAL     1    // Button hold-to-run
#define MOVE_AUTO       2    // Timed movement (full travel or positioning)
#define MOVE_CALIBRATE  3    // Calibration in progress

// ============================================================
// CALIBRATION PHASES
// ============================================================
#define CAL_IDLE            0
#define CAL_PAUSE_INIT      1   // Optional pause if motor was just moving DOWN
#define CAL_GOING_UP_INIT   2   // Moving up to find top end-stop
#define CAL_PAUSE_1         3   // Pausing before going down
#define CAL_GOING_DOWN      4   // Moving down, measuring DOWN_TIME
#define CAL_PAUSE_2         5   // Pausing before going up
#define CAL_GOING_UP_FINAL  6   // Moving up, measuring UP_TIME

// ============================================================
// EEPROM LAYOUT (flash-backed on ESP32)
// ============================================================
#define EEPROM_SIZE          16  // bytes to allocate
#define EEPROM_MAGIC_ADDR    0   // 1 byte: magic value
#define EEPROM_ADDRESS_ADDR  1   // 1 byte: Modbus address
#define EEPROM_UPTIME_ADDR   2   // 4 bytes: UP_TIME (uint32_t)
#define EEPROM_DOWNTIME_ADDR 6   // 4 bytes: DOWN_TIME (uint32_t)
#define EEPROM_MAGIC_VALUE   0xA5

// ============================================================
// MODBUS REGISTER ADDRESSES
// ============================================================
#define HREG_COMMAND      0
#define HREG_STATE        1
#define HREG_TARGET_POS   2
#define HREG_CURRENT_POS  3
#define HREG_ADDRESS      4
#define HREG_UPTIME       5
#define HREG_DOWNTIME     6
#define HREG_ACS_UP_PP    7
#define HREG_ACS_DOWN_PP  8
#define HREG_ACS_STATUS   9
#define HREG_COUNT        10

// ============================================================
// GLOBAL VARIABLES
// ============================================================

// --- Modbus (UART1) ---
HardwareSerial modbusSerial(1);
ModbusSerial* slave = nullptr;
uint8_t modbusAddress = DEFAULT_ADDRESS;

// --- Buttons ---
Bounce upButton;
Bounce downButton;
bool btnUp = false;           // true = pressed
bool btnDown = false;
bool waitFlag = false;        // prevents repeat triggers until both buttons released
bool chordPending = false;    // brief window to detect simultaneous both-button press
uint8_t chordDir = DIR_UP;
unsigned long chordStartTime = 0;

// --- Motor state ---
uint8_t deviceState = STATE_STOP;
uint8_t moveMode = MOVE_NONE;
uint8_t lastDirection = DIR_UP;
unsigned long lastStopTime = 0;
bool hasStoppedOnce = false;

// --- Pending start (non-blocking direction-reversal pause) ---
bool pendingStart = false;
uint8_t pendingDirection = DIR_UP;
uint8_t pendingMoveMode = MOVE_NONE;
unsigned long pendingDuration = 0;
int16_t pendingTargetPos = -1;

// --- Position tracking (physical motor stroke 0..1000 permille) ---
// 0 = top end-stop (0% open), (1000 - slatPermille) = bottom bar at sill,
// 1000 = bottom end-stop with slats fully closed (100% closed)
int32_t currentStrokePermille = 0;
int16_t targetPosition = -1;    // -1 = no target (full travel), 0..100 = target %

// --- Timing ---
uint32_t upTime = DEFAULT_UP_TIME;
uint32_t downTime = DEFAULT_DOWN_TIME;
unsigned long moveStartTime = 0;
unsigned long moveTargetDuration = 0;
unsigned long lastYieldTime = 0;

// --- ACS712 current sensing ---
int16_t acsUpMax = 0;
int16_t acsUpMin = ADC_MAX_VALUE;
int16_t acsDownMax = 0;
int16_t acsDownMin = ADC_MAX_VALUE;
uint16_t acsLastUpPp = 0;
uint16_t acsLastDownPp = 0;
uint16_t acsSampleCount = 0;
unsigned long acsWindowStart = 0;
bool acsCurrentFlowing = true;
bool acsCurrentEverDetected = false;
bool acsStartupGrace = false;

// --- Calibration ---
uint8_t calPhase = CAL_IDLE;
unsigned long calPhaseStart = 0;
unsigned long calMeasureStart = 0;
uint32_t calMeasuredDownTime = 0;
uint32_t calMeasuredUpTime = 0;

// --- Modbus register change detection ---
uint16_t prevCommand = CMD_NONE;
uint16_t prevTargetPos = TARGET_POS_NONE;
uint16_t prevAddress = 0;

// --- Debug state tracking ---
#if DEBUG_ENABLED
uint8_t prevDebugState = 0xFF;
int16_t prevDebugPos = -1;
#endif

// ============================================================
// POSITION HELPERS (with slat closing/opening zone compensation)
// ============================================================
int32_t getTravelStrokePermille() {
    int32_t slatPct = SLAT_CLOSE_PERCENT;
    if (slatPct < 0) slatPct = 0;
    if (slatPct > 50) slatPct = 50;
    return 1000 - (slatPct * 10);
}

/**
 * Convert user position (0..100%) to physical motor stroke (0..1000 permille).
 *   0%      -> 0 (top end-stop)
 *   1..99%  -> linear window height across 0..(1000 - slatPermille)
 *   100%    -> 1000 (bottom end-stop with slats fully closed)
 */
int32_t percentToStrokePermille(int16_t percent) {
    if (percent <= 0) return 0;
    if (percent >= 100) return 1000;
    int32_t travelPermille = getTravelStrokePermille();
    return ((int32_t)percent * travelPermille + 50) / 100;
}

/**
 * Convert physical motor stroke (0..1000 permille) to user position (0..100%).
 */
int16_t strokePermilleToPercent(int32_t strokePermille) {
    if (strokePermille <= 0) return 0;
    if (strokePermille >= 1000) return 100;
    int32_t travelPermille = getTravelStrokePermille();
    if (strokePermille >= travelPermille) {
        return (travelPermille < 1000) ? 99 : 100;
    }
    int16_t pct = (int16_t)((strokePermille * 100 + travelPermille / 2) / travelPermille);
    if (pct > 99) pct = 99;
    return pct;
}

int16_t getCurrentPositionPercent() {
    return strokePermilleToPercent(currentStrokePermille);
}

// ============================================================
// EEPROM: Load & save settings
// ============================================================
void loadFromEEPROM() {
    if (EEPROM.read(EEPROM_MAGIC_ADDR) != EEPROM_MAGIC_VALUE) {
        DBG_PRINTF("[EEPROM] No valid data (magic=0x%02X), using defaults\n",
                   EEPROM.read(EEPROM_MAGIC_ADDR));
        return;
    }

    uint8_t addr = EEPROM.read(EEPROM_ADDRESS_ADDR);
    if (addr >= MIN_ADDRESS && addr <= MAX_ADDRESS) {
        modbusAddress = addr;
    }

    uint32_t t;
    EEPROM.get(EEPROM_UPTIME_ADDR, t);
    if (t >= MIN_TRAVEL_TIME && t <= MAX_TRAVEL_TIME) upTime = t;

    EEPROM.get(EEPROM_DOWNTIME_ADDR, t);
    if (t >= MIN_TRAVEL_TIME && t <= MAX_TRAVEL_TIME) downTime = t;

    DBG_PRINTF("[EEPROM] Loaded: addr=%d, UP=%lu ms, DOWN=%lu ms\n",
               modbusAddress, (unsigned long)upTime, (unsigned long)downTime);
}

void saveConfigToEEPROM(uint8_t addr) {
    EEPROM.write(EEPROM_MAGIC_ADDR, EEPROM_MAGIC_VALUE);
    EEPROM.write(EEPROM_ADDRESS_ADDR, addr);
    EEPROM.put(EEPROM_UPTIME_ADDR, upTime);
    EEPROM.put(EEPROM_DOWNTIME_ADDR, downTime);
    EEPROM.commit();
}

void saveTimesToEEPROM() {
    saveConfigToEEPROM(modbusAddress);
    DBG_PRINTF("[EEPROM] Saved times: UP=%lu ms, DOWN=%lu ms\n",
               (unsigned long)upTime, (unsigned long)downTime);
}

void saveAddressToEEPROM(uint8_t addr) {
    saveConfigToEEPROM(addr);
    DBG_PRINTF("[EEPROM] Saved address: %d\n", addr);
}

// ============================================================
// SOFTWARE RESET
// ============================================================
void softwareReset() {
    DBG_PRINTF("[RESET] Restarting ESP32...\n");
    modbusSerial.flush();
#if DEBUG_ENABLED
    Serial.flush();
#endif
    delay(100); // Allow TX buffers to finish transmitting
    ESP.restart();
}

// ============================================================
// RELAY CONTROL (G3MB-202PL SSRs — active HIGH via BC547C)
// ============================================================
void relayStop() {
    bool wasRunning = (digitalRead(UP_RELAY_PIN) == HIGH ||
                       digitalRead(DOWN_RELAY_PIN) == HIGH);
    digitalWrite(UP_RELAY_PIN, LOW);
    digitalWrite(DOWN_RELAY_PIN, LOW);
    if (wasRunning) {
        lastStopTime = millis();
        hasStoppedOnce = true;
    }
}

void relayUp() {
    if (digitalRead(DOWN_RELAY_PIN) == HIGH) {
        digitalWrite(DOWN_RELAY_PIN, LOW);
        delay(RELAY_SWITCH_DELAY_MS);
    }
    digitalWrite(UP_RELAY_PIN, HIGH);
}

void relayDown() {
    if (digitalRead(UP_RELAY_PIN) == HIGH) {
        digitalWrite(UP_RELAY_PIN, LOW);
        delay(RELAY_SWITCH_DELAY_MS);
    }
    digitalWrite(DOWN_RELAY_PIN, HIGH);
}

// ============================================================
// ACS712: Reset tracking for new movement
// ============================================================
void resetACS() {
#if ACS_INSTALLED
    acsUpMax = 0;
    acsUpMin = ADC_MAX_VALUE;
    acsDownMax = 0;
    acsDownMin = ADC_MAX_VALUE;
    acsSampleCount = 0;
    acsWindowStart = millis();
    acsCurrentFlowing = true;       // Assume current at start
    acsCurrentEverDetected = false; // Must observe real current in a window
    acsStartupGrace = true;         // Ignore readings during startup
#endif
}

// ============================================================
// MOTOR CONTROL: Helpers
// ============================================================
uint32_t getTimeForDirection(uint8_t dir) {
    return (dir == DIR_UP) ? upTime : downTime;
}

void cancelPendingStart() {
    pendingStart = false;
    pendingMoveMode = MOVE_NONE;
    pendingTargetPos = -1;
}

bool needsReversalPause(uint8_t newDirection) {
    if (!hasStoppedOnce) return false;
    if (newDirection == lastDirection) return false;
    return (millis() - lastStopTime) < DIR_CHANGE_PAUSE_MS;
}

void startMotorImmediate(uint8_t direction) {
    if (direction == DIR_UP) {
        relayUp();
        deviceState = STATE_OPENING;
    } else {
        relayDown();
        deviceState = STATE_CLOSING;
    }
    lastDirection = direction;
    moveStartTime = millis();
    resetACS();
}

/**
 * Request motor start with automatic non-blocking reversal pause
 * if the opposite direction was active within DIR_CHANGE_PAUSE_MS.
 */
void requestMotorStart(uint8_t direction, uint8_t mode,
                       unsigned long duration, int16_t targetPos) {
    cancelPendingStart();

    if (needsReversalPause(direction)) {
        pendingStart = true;
        pendingDirection = direction;
        pendingMoveMode = mode;
        pendingDuration = duration;
        pendingTargetPos = targetPos;
        deviceState = STATE_STOP;
        moveMode = MOVE_NONE;
        targetPosition = -1;
        DBG_PRINTF("[MOVE] Reversal pause (%lu ms) before %s\n",
                   DIR_CHANGE_PAUSE_MS, direction == DIR_UP ? "UP" : "DOWN");
        return;
    }

    startMotorImmediate(direction);
    moveMode = mode;
    moveTargetDuration = duration;
    targetPosition = targetPos;
}

/**
 * Execute pending start once direction-reversal pause has elapsed.
 */
void updatePendingStart() {
    if (!pendingStart) return;
    if ((millis() - lastStopTime) < DIR_CHANGE_PAUSE_MS) return;

    uint8_t dir = pendingDirection;
    uint8_t mode = pendingMoveMode;
    unsigned long dur = pendingDuration;
    int16_t target = pendingTargetPos;
    cancelPendingStart();

    startMotorImmediate(dir);
    moveMode = mode;
    moveTargetDuration = dur;
    targetPosition = target;
}

/**
 * Stop motor and update position from elapsed time (0.1% resolution).
 * Used for normal stops (timeout, button release, Modbus STOP).
 */
void stopMotor() {
    cancelPendingStart();
    relayStop();

    uint8_t prevState = deviceState;

    // Update position based on how long the motor was running
    if (prevState == STATE_OPENING || prevState == STATE_CLOSING) {
        unsigned long elapsed = millis() - moveStartTime;
        uint32_t totalTime = getTimeForDirection(lastDirection);
        if (totalTime > 0) {
            int32_t permilleMoved = (int32_t)(((uint64_t)elapsed * 1000ULL) / totalTime);
            if (permilleMoved > 1000) permilleMoved = 1000;

            if (lastDirection == DIR_UP) {
                currentStrokePermille -= permilleMoved;
            } else {
                currentStrokePermille += permilleMoved;
            }
            if (currentStrokePermille < 0) currentStrokePermille = 0;
            if (currentStrokePermille > 1000) currentStrokePermille = 1000;
        }
    }

    if (prevState == STATE_OPENING && currentStrokePermille == 0) {
        deviceState = STATE_OPEN;
    } else if (prevState == STATE_CLOSING && currentStrokePermille == 1000) {
        deviceState = STATE_CLOSED;
    } else {
        deviceState = STATE_STOP;
    }

    moveMode = MOVE_NONE;
    targetPosition = -1;
}

/**
 * Stop motor at a mechanical end-stop (ACS712 detected zero current).
 * Sets position to 0 (open) or 100 (closed) definitively.
 */
void stopMotorAtEndStop() {
    cancelPendingStart();
    relayStop();

    if (lastDirection == DIR_UP) {
        currentStrokePermille = 0;
        deviceState = STATE_OPEN;
    } else {
        currentStrokePermille = 1000;
        deviceState = STATE_CLOSED;
    }

    moveMode = MOVE_NONE;
    targetPosition = -1;

    DBG_PRINTF("[ACS] End-stop reached: dir=%s, pos=%d%%\n",
               lastDirection == DIR_UP ? "UP" : "DOWN",
               getCurrentPositionPercent());
}

// ============================================================
// POSITION ESTIMATION (real-time, for Modbus register)
// ============================================================
int16_t getEstimatedPosition() {
    // Only estimate during active non-calibration movement
    if (deviceState != STATE_OPENING && deviceState != STATE_CLOSING) {
        return getCurrentPositionPercent();
    }

    uint32_t totalTime = getTimeForDirection(lastDirection);
    if (totalTime == 0) {
        return getCurrentPositionPercent();
    }

    unsigned long elapsed = millis() - moveStartTime;
    int32_t permilleMoved = (int32_t)(((uint64_t)elapsed * 1000ULL) / totalTime);
    if (permilleMoved > 1000) permilleMoved = 1000;

    int32_t strokePermille;
    if (lastDirection == DIR_UP) {
        strokePermille = currentStrokePermille - permilleMoved;
    } else {
        strokePermille = currentStrokePermille + permilleMoved;
    }

    if (strokePermille < 0) strokePermille = 0;
    if (strokePermille > 1000) strokePermille = 1000;
    return strokePermilleToPercent(strokePermille);
}

// ============================================================
// ACS712 CURRENT SENSING
// ============================================================

/**
 * Sample both ACS712 channels and update peak-to-peak tracking.
 * Runs continuously so Modbus HR 7/8 report live sensor values even when idle;
 * end-stop detection and debug logs are evaluated only when motorRunning is true.
 */
void updateACS(bool motorRunning) {
    int16_t valUp = analogRead(ACS_UP_PIN);
    int16_t valDown = analogRead(ACS_DOWN_PIN);

    if (valUp > acsUpMax) acsUpMax = valUp;
    if (valUp < acsUpMin) acsUpMin = valUp;
    if (valDown > acsDownMax) acsDownMax = valDown;
    if (valDown < acsDownMin) acsDownMin = valDown;
    if (acsSampleCount < 0xFFFF) acsSampleCount++;

    unsigned long now = millis();

    // Evaluate at end of each measurement window (only with enough samples)
    if ((now - acsWindowStart) >= ACS_WINDOW_MS) {
        if (acsSampleCount >= ACS_MIN_SAMPLES) {
            int16_t ppUp = (acsUpMax >= acsUpMin) ? (acsUpMax - acsUpMin) : 0;
            int16_t ppDown = (acsDownMax >= acsDownMin) ? (acsDownMax - acsDownMin) : 0;
            acsLastUpPp = (uint16_t)ppUp;
            acsLastDownPp = (uint16_t)ppDown;

            if (motorRunning) {
                int16_t activePp = (lastDirection == DIR_UP) ? ppUp : ppDown;
                acsCurrentFlowing = (activePp >= ACS_THRESHOLD);
                if (acsCurrentFlowing) {
                    acsCurrentEverDetected = true;
                }

                DBG_PRINTF("[ACS] up=%d down=%d thr=%d n=%u flowing=%s grace=%s\n",
                           ppUp, ppDown, ACS_THRESHOLD, acsSampleCount,
                           acsCurrentFlowing ? "YES" : "NO",
                           acsStartupGrace ? "YES" : "no");
            }
        }

        // Reset for next window
        acsUpMax = 0;
        acsUpMin = ADC_MAX_VALUE;
        acsDownMax = 0;
        acsDownMin = ADC_MAX_VALUE;
        acsSampleCount = 0;
        acsWindowStart = now;
    }

    // End startup grace period (only relevant while motor is running)
    if (motorRunning && acsStartupGrace && (now - moveStartTime) >= ACS_STARTUP_DELAY_MS) {
        acsStartupGrace = false;
        DBG_PRINTF("[ACS] Startup grace period ended\n");
    }
}

uint16_t getAcsStatusRegister(bool motorRunning) {
    uint16_t status = 0;
#if ACS_INSTALLED
    status |= 0x01; // bit 0: ACS installed
    if (motorRunning) {
        if (acsCurrentFlowing) status |= 0x02; // bit 1: current flowing
        if (acsStartupGrace)   status |= 0x04; // bit 2: startup grace active
        if (isEndStopReached()) status |= 0x08; // bit 3: end-stop reached
    }
#else
    (void)motorRunning;
#endif
    return status;
}

/**
 * Check if mechanical end-stop has been reached.
 * Only valid after startup grace period and during active movement.
 */
bool isEndStopReached() {
#if !ACS_INSTALLED
    return false;
#else
    if (acsStartupGrace) return false;
    if (moveMode == MOVE_NONE && calPhase == CAL_IDLE) return false;
    return !acsCurrentFlowing;
#endif
}

// ============================================================
// CALIBRATION STATE MACHINE
// ============================================================

void abortCalibration() {
    cancelPendingStart();
    relayStop();
    calPhase = CAL_IDLE;
    deviceState = STATE_STOP;
    moveMode = MOVE_NONE;
    targetPosition = -1;
    DBG_PRINTF("[CAL] Calibration aborted\n");
}

void startCalibration() {
#if !ACS_INSTALLED
    DBG_PRINTF("[CAL] Calibration skipped (ACS not installed)\n");
    return;
#else
    cancelPendingStart();
    DBG_PRINTF("[CAL] Starting calibration sequence\n");
    moveMode = MOVE_CALIBRATE;
    targetPosition = -1;
    calMeasuredDownTime = 0;
    calMeasuredUpTime = 0;

    if (needsReversalPause(DIR_UP)) {
        // Motor was just running DOWN → pause before reversing UP
        calPhase = CAL_PAUSE_INIT;
        deviceState = STATE_CALIBRATING;
        calPhaseStart = millis();
        DBG_PRINTF("[CAL] Pausing before GOING_UP_INIT...\n");
    } else {
        calPhase = CAL_GOING_UP_INIT;
        startMotorImmediate(DIR_UP);
        deviceState = STATE_CALIBRATING;
        calPhaseStart = millis();
    }
#endif
}

/**
 * Non-blocking calibration state machine.
 * Sequence: [pause] → UP→top → pause → DOWN (measure) → pause → UP (measure) → done.
 */
void updateCalibration() {
    if (calPhase == CAL_IDLE) return;

    unsigned long now = millis();

    // --- Handle pause phases (non-blocking timers) ---
    if (calPhase == CAL_PAUSE_INIT) {
        if ((now - calPhaseStart) >= CAL_PAUSE_MS) {
            DBG_PRINTF("[CAL] Phase: GOING_UP_INIT\n");
            calPhase = CAL_GOING_UP_INIT;
            startMotorImmediate(DIR_UP);
            deviceState = STATE_CALIBRATING;
            calPhaseStart = millis();
        }
        return;
    }

    if (calPhase == CAL_PAUSE_1) {
        if ((now - calPhaseStart) >= CAL_PAUSE_MS) {
            DBG_PRINTF("[CAL] Phase: GOING_DOWN (measuring DOWN_TIME)\n");
            calPhase = CAL_GOING_DOWN;
            startMotorImmediate(DIR_DOWN);
            deviceState = STATE_CALIBRATING;
            unsigned long startedAt = millis();
            calPhaseStart = startedAt;
            calMeasureStart = startedAt;
        }
        return;
    }

    if (calPhase == CAL_PAUSE_2) {
        if ((now - calPhaseStart) >= CAL_PAUSE_MS) {
            DBG_PRINTF("[CAL] Phase: GOING_UP_FINAL (measuring UP_TIME)\n");
            calPhase = CAL_GOING_UP_FINAL;
            startMotorImmediate(DIR_UP);
            deviceState = STATE_CALIBRATING;
            unsigned long startedAt = millis();
            calPhaseStart = startedAt;
            calMeasureStart = startedAt;
        }
        return;
    }

    // --- Safety timeout for movement phases ---
    if ((now - calPhaseStart) > CAL_SAFETY_TIMEOUT_MS) {
        DBG_PRINTF("[CAL] Safety timeout! Phase=%d\n", calPhase);
        abortCalibration();
        return;
    }

    // --- Wait for ACS712 to detect end-stop ---
    if (!isEndStopReached()) return;

    // --- End-stop reached: advance to next phase ---
    switch (calPhase) {
        case CAL_GOING_UP_INIT:
            // Reached top end-stop → pause before going down
            relayStop();
            DBG_PRINTF("[CAL] Top end-stop reached, pausing...\n");
            calPhase = CAL_PAUSE_1;
            calPhaseStart = millis();
            break;

        case CAL_GOING_DOWN: {
            // Reached bottom end-stop → validate and store temporarily
            unsigned long rawMeasured = now - calMeasureStart;
            relayStop();

            if (!acsCurrentEverDetected || rawMeasured < CAL_MIN_VALID_TIME_MS ||
                rawMeasured > MAX_TRAVEL_TIME) {
                DBG_PRINTF("[CAL] Invalid DOWN measurement (raw=%lu ms, currentSeen=%s) — aborting\n",
                           rawMeasured, acsCurrentEverDetected ? "YES" : "NO");
                abortCalibration();
                break;
            }

            // Compensate 1-window ACS end-stop detection lag
            calMeasuredDownTime = (uint32_t)(rawMeasured - ACS_WINDOW_MS);
            if (calMeasuredDownTime < MIN_TRAVEL_TIME) calMeasuredDownTime = MIN_TRAVEL_TIME;

            DBG_PRINTF("[CAL] Bottom end-stop reached, DOWN_TIME=%lu ms (raw=%lu ms)\n",
                       (unsigned long)calMeasuredDownTime, rawMeasured);
            calPhase = CAL_PAUSE_2;
            calPhaseStart = millis();
            break;
        }

        case CAL_GOING_UP_FINAL: {
            // Reached top end-stop → validate, commit both times, save, done
            unsigned long rawMeasured = now - calMeasureStart;
            relayStop();

            if (!acsCurrentEverDetected || rawMeasured < CAL_MIN_VALID_TIME_MS ||
                rawMeasured > MAX_TRAVEL_TIME) {
                DBG_PRINTF("[CAL] Invalid UP measurement (raw=%lu ms, currentSeen=%s) — aborting\n",
                           rawMeasured, acsCurrentEverDetected ? "YES" : "NO");
                abortCalibration();
                break;
            }

            // Compensate 1-window ACS end-stop detection lag
            calMeasuredUpTime = (uint32_t)(rawMeasured - ACS_WINDOW_MS);
            if (calMeasuredUpTime < MIN_TRAVEL_TIME) calMeasuredUpTime = MIN_TRAVEL_TIME;

            // Commit both calibrated times atomically only on full success
            downTime = calMeasuredDownTime;
            upTime = calMeasuredUpTime;
            DBG_PRINTF("[CAL] Top end-stop reached, UP_TIME=%lu ms (raw=%lu ms)\n",
                       (unsigned long)upTime, rawMeasured);
            saveTimesToEEPROM();
            currentStrokePermille = 0;
            deviceState = STATE_OPEN;
            moveMode = MOVE_NONE;
            calPhase = CAL_IDLE;
            DBG_PRINTF("[CAL] Calibration complete!\n");
            break;
        }
    }
}

// ============================================================
// MODBUS COMMAND PROCESSING
// ============================================================
void processModbus() {
    uint16_t command   = slave->hreg(HREG_COMMAND);
    uint16_t targetPos = slave->hreg(HREG_TARGET_POS);
    uint16_t address   = slave->hreg(HREG_ADDRESS);

    bool manualActive = (btnUp || btnDown || moveMode == MOVE_MANUAL ||
                         (pendingStart && pendingMoveMode == MOVE_MANUAL));

    // --- HR 0: Command register ---
    if (command != prevCommand) {
        switch (command) {
            case CMD_STOP:
                DBG_PRINTF("[CMD] STOP\n");
                if (calPhase != CAL_IDLE) {
                    abortCalibration();
                } else if (moveMode != MOVE_NONE || pendingStart) {
                    if (moveMode == MOVE_MANUAL ||
                        (pendingStart && pendingMoveMode == MOVE_MANUAL)) {
                        waitFlag = true; // Keep stopped until held button is released
                    }
                    stopMotor();
                }
                break;

            case CMD_OPEN:
                DBG_PRINTF("[CMD] OPEN\n");
                if (manualActive) {
                    DBG_PRINTF("[CMD] Ignored (physical button active)\n");
                } else if (calPhase == CAL_IDLE) {
                    if (moveMode != MOVE_NONE || pendingStart) stopMotor();
                    requestMotorStart(DIR_UP, MOVE_AUTO, upTime, -1);
                }
                break;

            case CMD_CLOSE:
                DBG_PRINTF("[CMD] CLOSE\n");
                if (manualActive) {
                    DBG_PRINTF("[CMD] Ignored (physical button active)\n");
                } else if (calPhase == CAL_IDLE) {
                    if (moveMode != MOVE_NONE || pendingStart) stopMotor();
                    requestMotorStart(DIR_DOWN, MOVE_AUTO, downTime, -1);
                }
                break;

            case CMD_CALIBRATE:
                DBG_PRINTF("[CMD] CALIBRATE\n");
#if ACS_INSTALLED
                if (manualActive) {
                    DBG_PRINTF("[CMD] Calibration ignored (physical button active)\n");
                } else {
                    if (calPhase != CAL_IDLE) abortCalibration();
                    if (moveMode != MOVE_NONE || pendingStart) stopMotor();
                    startCalibration();
                }
#else
                DBG_PRINTF("[CMD] Calibration ignored (ACS not installed)\n");
#endif
                break;

            case CMD_NONE:
                break;

            default:
                DBG_PRINTF("[CMD] Unknown command: %d\n", command);
                break;
        }

        // Auto-clear to sentinel CMD_NONE (0xFFFF) so every command —
        // including CMD_STOP (0) — can be sent repeatedly
        slave->setHreg(HREG_COMMAND, CMD_NONE);
        prevCommand = CMD_NONE;
    }

    // --- HR 2: Target position register ---
    if (targetPos != prevTargetPos) {
        DBG_PRINTF("[POS] Target position received: %d (current=%d%%, state=%d, cal=%d)\n",
                   targetPos, getEstimatedPosition(), deviceState, calPhase);

        if (targetPos == TARGET_POS_NONE) {
            // Idle sentinel — nothing to do
        } else if (manualActive) {
            DBG_PRINTF("[POS] Ignored (physical button active)\n");
        } else if (calPhase != CAL_IDLE) {
            DBG_PRINTF("[POS] Ignored (calibration active)\n");
        } else if (targetPos > 100) {
            DBG_PRINTF("[POS] Ignored (out of range: %d)\n", targetPos);
        } else {
            int16_t target = (int16_t)targetPos;
            int16_t current = getEstimatedPosition();

            if (target == current) {
                if (moveMode != MOVE_NONE || pendingStart) {
                    stopMotor();
                    DBG_PRINTF("[POS] Already at target (%d%%), stopping\n", current);
                } else {
                    DBG_PRINTF("[POS] Already at target (%d%%), ignoring\n", current);
                }
            } else {
                if (moveMode != MOVE_NONE || pendingStart) stopMotor();

                // Recompute from exact stopped stroke position (with slat zone compensation)
                int32_t targetStroke = percentToStrokePermille(target);
                int32_t diffStroke = targetStroke - currentStrokePermille;

                if (diffStroke != 0) {
                    uint8_t direction = (diffStroke < 0) ? DIR_UP : DIR_DOWN;
                    uint32_t absDiffStroke = (uint32_t)((diffStroke < 0)
                                                        ? -diffStroke
                                                        : diffStroke);
                    unsigned long duration = (unsigned long)(
                        ((uint64_t)absDiffStroke * getTimeForDirection(direction)) / 1000ULL
                    );
                    if (duration == 0) duration = 1;

                    requestMotorStart(direction, MOVE_AUTO, duration, target);

                    DBG_PRINTF("[POS] Moving %s: %d%% -> %d%% (stroke %ld -> %ld, %lu ms)\n",
                               direction == DIR_UP ? "UP" : "DOWN",
                               getCurrentPositionPercent(), target,
                               (long)currentStrokePermille, (long)targetStroke, duration);
                } else {
                    DBG_PRINTF("[POS] diffStroke == 0 after stop, ignoring\n");
                }
            }
        }

        // Auto-clear to sentinel TARGET_POS_NONE (0xFFFF) so every write —
        // including 0% or repeating the same value after OPEN/CLOSE/manual — triggers
        slave->setHreg(HREG_TARGET_POS, TARGET_POS_NONE);
        prevTargetPos = TARGET_POS_NONE;
    }

    // --- HR 4: Address register ---
    if (address != prevAddress) {
        prevAddress = address;

        if (address >= MIN_ADDRESS && address <= MAX_ADDRESS &&
            (uint8_t)address != modbusAddress) {
            DBG_PRINTF("[ADDR] Changing address: %d -> %d\n", modbusAddress, address);
            // Stop everything before saving and restarting
            if (calPhase != CAL_IDLE) {
                abortCalibration();
            } else if (moveMode != MOVE_NONE || pendingStart) {
                stopMotor();
            }
            relayStop();
            modbusSerial.flush();
            saveAddressToEEPROM((uint8_t)address);
            softwareReset(); // Does not return
        }
    }
}

// ============================================================
// BUTTON PROCESSING
// ============================================================
void processButtons() {
    upButton.update();
    downButton.update();

    if (upButton.changed())   btnUp   = (upButton.read() == LOW);
    if (downButton.changed()) btnDown = (downButton.read() == LOW);

    // --- Both buttons released ---
    if (!btnUp && !btnDown) {
        chordPending = false;
        if (moveMode == MOVE_MANUAL ||
            (pendingStart && pendingMoveMode == MOVE_MANUAL)) {
            stopMotor();
        }
        waitFlag = false;
        return;
    }

    // Block repeated actions until both buttons are released
    if (waitFlag) return;

    // --- Any button during calibration → abort immediately ---
    if (calPhase != CAL_IDLE) {
        chordPending = false;
        abortCalibration();
        waitFlag = true;
        return;
    }

    // --- Both buttons pressed → full travel in last direction ---
    if (btnUp && btnDown) {
        chordPending = false;
        uint8_t dir = lastDirection;
        if (moveMode != MOVE_NONE || pendingStart) stopMotor();
        requestMotorStart(dir, MOVE_AUTO, getTimeForDirection(dir), -1);
        waitFlag = true;
        DBG_PRINTF("[BTN] Both pressed: full travel %s\n",
                   dir == DIR_UP ? "UP" : "DOWN");
        return;
    }

    // --- Single button pressed ---
    uint8_t pressedDir = btnUp ? DIR_UP : DIR_DOWN;

    // If auto-move (or pending auto-move) is active → stop immediately (toggle)
    if (moveMode == MOVE_AUTO || (pendingStart && pendingMoveMode == MOVE_AUTO)) {
        chordPending = false;
        stopMotor();
        waitFlag = true;
        DBG_PRINTF("[BTN] Auto-move interrupted\n");
        return;
    }

    // If manual hold is active in the opposite direction → reverse safely
    if (moveMode == MOVE_MANUAL && lastDirection != pressedDir) {
        chordPending = false;
        stopMotor();
        requestMotorStart(pressedDir, MOVE_MANUAL,
                          getTimeForDirection(pressedDir), -1);
        return;
    }
    if (pendingStart && pendingMoveMode == MOVE_MANUAL &&
        pendingDirection != pressedDir) {
        chordPending = false;
        requestMotorStart(pressedDir, MOVE_MANUAL,
                          getTimeForDirection(pressedDir), -1);
        return;
    }

    // Start manual hold-to-run after brief chord-detection window
    // (allows pressing both buttons without overwriting lastDirection)
    if (moveMode == MOVE_NONE && !pendingStart) {
        if (!chordPending) {
            chordPending = true;
            chordDir = pressedDir;
            chordStartTime = millis();
        } else if (chordDir != pressedDir) {
            chordDir = pressedDir;
            chordStartTime = millis();
        } else if ((millis() - chordStartTime) >= BOTH_BTN_WINDOW_MS) {
            chordPending = false;
            requestMotorStart(pressedDir, MOVE_MANUAL,
                              getTimeForDirection(pressedDir), -1);
        }
    }
}

// ============================================================
// SETUP
// ============================================================
void setup() {
    // --- Debug serial (USB CDC, only when DEBUG_ENABLED) ---
#if DEBUG_ENABLED
    Serial.begin(115200);
    delay(500); // Allow USB CDC serial to initialize
#endif

    // Ensure Wi-Fi radio is off (saves power, avoids ADC noise)
    WiFi.mode(WIFI_OFF);

    DBG_PRINTF("\n========================================\n");
    DBG_PRINTF(" ROLLER SHUTTER CONTROLLER v2.0\n");
    DBG_PRINTF(" MCU: ESP32-C3 (HW v%d)\n", HARDWARE_VERSION);
    DBG_PRINTF("========================================\n");

    // --- Relay pins OFF first ---
    pinMode(UP_RELAY_PIN, OUTPUT);
    pinMode(DOWN_RELAY_PIN, OUTPUT);
    digitalWrite(UP_RELAY_PIN, LOW);
    digitalWrite(DOWN_RELAY_PIN, LOW);
    DBG_PRINTF("[BOOT] Relays initialized OFF (UP=GPIO%d, DOWN=GPIO%d)\n",
               UP_RELAY_PIN, DOWN_RELAY_PIN);

    // --- Buttons with internal pull-ups (board also has 10k external pull-ups) ---
    upButton.attach(UP_BTN_PIN, INPUT_PULLUP);
    upButton.interval(DEBOUNCE_MS);
    downButton.attach(DOWN_BTN_PIN, INPUT_PULLUP);
    downButton.interval(DEBOUNCE_MS);
    DBG_PRINTF("[BOOT] Buttons initialized (UP=GPIO%d, DOWN=GPIO%d)\n",
               UP_BTN_PIN, DOWN_BTN_PIN);

    // --- EEPROM (flash-backed) ---
    EEPROM.begin(EEPROM_SIZE);
    loadFromEEPROM();
    DBG_PRINTF("[BOOT] Config: addr=%d, UP=%lu ms, DOWN=%lu ms\n",
               modbusAddress, (unsigned long)upTime, (unsigned long)downTime);

    // --- Modbus RTU (UART1, auto-direction RS-485) ---
    slave = new ModbusSerial(modbusSerial, modbusAddress, -1);
    slave->config(9600);
    modbusSerial.begin(9600, SERIAL_8N1, MODBUS_RX_PIN, MODBUS_TX_PIN);
    slave->setAdditionalServerData("BLIND");

    // Register holding registers
    for (uint8_t i = 0; i < HREG_COUNT; i++) {
        slave->addHreg(i);
    }

    // Set initial register values
    slave->setHreg(HREG_COMMAND, CMD_NONE);
    slave->setHreg(HREG_STATE, deviceState);
    slave->setHreg(HREG_TARGET_POS, TARGET_POS_NONE);
    slave->setHreg(HREG_CURRENT_POS, (uint16_t)getCurrentPositionPercent());
    slave->setHreg(HREG_ADDRESS, modbusAddress);
    slave->setHreg(HREG_UPTIME, (uint16_t)(upTime / 100UL));
    slave->setHreg(HREG_DOWNTIME, (uint16_t)(downTime / 100UL));
    slave->setHreg(HREG_ACS_UP_PP, 0);
    slave->setHreg(HREG_ACS_DOWN_PP, 0);
    slave->setHreg(HREG_ACS_STATUS, getAcsStatusRegister(false));

    // Initialize change detection baselines
    prevCommand = CMD_NONE;
    prevTargetPos = TARGET_POS_NONE;
    prevAddress = modbusAddress;

    // --- Task Watchdog Timer (Core 2.x & 3.x compatible) ---
#if ESP_IDF_VERSION_MAJOR >= 5
    esp_task_wdt_config_t wdtConfig = {};
    wdtConfig.timeout_ms = WDT_TIMEOUT_S * 1000;
    wdtConfig.idle_core_mask = (1 << portNUM_PROCESSORS) - 1;
    wdtConfig.trigger_panic = true;
    if (esp_task_wdt_reconfigure(&wdtConfig) == ESP_ERR_INVALID_STATE) {
        esp_task_wdt_init(&wdtConfig);
    }
#else
    esp_task_wdt_init(WDT_TIMEOUT_S, true);
#endif
    esp_task_wdt_add(NULL);
    lastYieldTime = millis();

    DBG_PRINTF("[BOOT] Modbus initialized: addr=%d, UART1 RX=%d TX=%d\n",
               modbusAddress, MODBUS_RX_PIN, MODBUS_TX_PIN);
    DBG_PRINTF("[BOOT] Watchdog enabled (%ds). ACS installed: %s\n",
               WDT_TIMEOUT_S, ACS_INSTALLED ? "YES" : "NO");
    DBG_PRINTF("========================================\n\n");
}

// ============================================================
// MAIN LOOP
// ============================================================
void loop() {
    esp_task_wdt_reset();

    // 1. Process incoming Modbus frames
    slave->task();

    // 2. Execute pending motor start after non-blocking reversal pause
    updatePendingStart();

    // 3. Update ACS712 current sensing (samples both channels continuously for HR 7/8)
    bool motorRunning = (moveMode == MOVE_AUTO || moveMode == MOVE_MANUAL ||
                         calPhase == CAL_GOING_UP_INIT ||
                         calPhase == CAL_GOING_DOWN ||
                         calPhase == CAL_GOING_UP_FINAL);
#if ACS_INSTALLED
    updateACS(motorRunning);
#endif

    // 4. Run calibration state machine
    if (calPhase != CAL_IDLE) {
        updateCalibration();
    }

    // 5. Process physical buttons (higher priority — updates btnUp/btnDown first)
    processButtons();

    // 6. Process Modbus register changes (respects active manual button holds)
    processModbus();

    // 7. Check auto-move timeout (full travel or positioning)
    if (moveMode == MOVE_AUTO) {
        if ((millis() - moveStartTime) >= moveTargetDuration) {
            relayStop();
            if (targetPosition >= 0) {
                // Position move completed → set exact target stroke & consistent state
                currentStrokePermille = percentToStrokePermille(targetPosition);
                if (targetPosition == 0) {
                    deviceState = STATE_OPEN;
                } else if (targetPosition == 100) {
                    deviceState = STATE_CLOSED;
                } else {
                    deviceState = STATE_STOP;
                }
                DBG_PRINTF("[MOVE] Position target reached: %d%%\n", targetPosition);
            } else {
                // Full travel completed → set end position
                if (lastDirection == DIR_UP) {
                    currentStrokePermille = 0;
                    deviceState = STATE_OPEN;
                } else {
                    currentStrokePermille = 1000;
                    deviceState = STATE_CLOSED;
                }
                DBG_PRINTF("[MOVE] Full travel completed: pos=%d%%\n",
                           getCurrentPositionPercent());
            }
            moveMode = MOVE_NONE;
            targetPosition = -1;
        }
    }

    // 8. Check manual movement safety timeout
    if (moveMode == MOVE_MANUAL) {
        if ((millis() - moveStartTime) >= moveTargetDuration) {
            DBG_PRINTF("[MOVE] Manual safety timeout\n");
            stopMotor();
            waitFlag = true; // Do not restart until held button is released
        }
    }

    // 9. Check ACS712 end-stop detection (normal movement only)
#if ACS_INSTALLED
    if ((moveMode == MOVE_AUTO || moveMode == MOVE_MANUAL) && isEndStopReached()) {
        if (moveMode == MOVE_MANUAL) {
            waitFlag = true; // Do not restart until held button is released
        }
        stopMotorAtEndStop();
    }
#endif

    // 10. Update Modbus output registers
    bool motorNowRunning = (moveMode == MOVE_AUTO || moveMode == MOVE_MANUAL ||
                            calPhase == CAL_GOING_UP_INIT ||
                            calPhase == CAL_GOING_DOWN ||
                            calPhase == CAL_GOING_UP_FINAL);
    slave->setHreg(HREG_STATE, deviceState);
    slave->setHreg(HREG_CURRENT_POS, (uint16_t)getEstimatedPosition());
    slave->setHreg(HREG_ADDRESS, modbusAddress);
    slave->setHreg(HREG_UPTIME, (uint16_t)(upTime / 100UL));
    slave->setHreg(HREG_DOWNTIME, (uint16_t)(downTime / 100UL));
    slave->setHreg(HREG_ACS_UP_PP, acsLastUpPp);
    slave->setHreg(HREG_ACS_DOWN_PP, acsLastDownPp);
    slave->setHreg(HREG_ACS_STATUS, getAcsStatusRegister(motorNowRunning));

    // 11. Debug: print state/position changes
#if DEBUG_ENABLED
    uint8_t curState = deviceState;
    int16_t curPos = getEstimatedPosition();
    if (curState != prevDebugState || curPos != prevDebugPos) {
        static const char* stateNames[] = {
            "STOP", "OPENING", "OPEN", "CLOSING", "CLOSED", "CALIBRATING"
        };
        const char* name = (curState <= 5) ? stateNames[curState] : "?";
        DBG_PRINTF("[REG] state=%d(%s) pos=%d%%\n", curState, name, curPos);
        prevDebugState = curState;
        prevDebugPos = curPos;
    }
#endif

    // 12. Periodically yield 1 tick so IDLE0 task feeds its watchdog on single-core ESP32-C3
    if ((millis() - lastYieldTime) >= IDLE_YIELD_INTERVAL_MS) {
        lastYieldTime = millis();
        vTaskDelay(1);
    }
}
