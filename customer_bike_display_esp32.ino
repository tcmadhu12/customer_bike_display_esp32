
#include <Arduino.h>

// ============================================================
// Bike Display - ESP32-C3 Power Controller
// USB automatic start / USB removal shutdown
// Battery 5-second button start / shutdown
// ============================================================

// ---------------- GPIO configuration ----------------

#define USB_DETECT_PIN       7   // D7 - USB presence input
#define BUTTON_SENSE_PIN     6   // D6 - SW2 button sense input

#define PI_RUNNING_PIN       4   // D4 - Pi BCM GPIO17 status
#define PI_SHUTDOWN_REQ_PIN  5   // D5 - Pi BCM GPIO27 request

#define LATCH_CONTROL_PIN    10  // D10 - Q2 control

// ---------------- Timing configuration ----------------

#define MONITOR_INTERVAL_MS       50
#define INPUT_DEBOUNCE_MS         100
#define BUTTON_HOLD_MS            5000
#define SHUTDOWN_SAFETY_MS         10000

// If Pi does not report shutdown, keep power ON.
// No automatic power cut on timeout.
#define SHUTDOWN_TIMEOUT_MS       120000

// ============================================================
// Power states
// ============================================================

enum PowerState {
    POWER_BOOT,
    POWER_USB_START,
    POWER_BATTERY_START,
    POWER_WAIT_BUTTON_RELEASE,
    POWER_RUNNING_USB,
    POWER_RUNNING_BATTERY,
    POWER_SHUTDOWN_REQUESTED,
    POWER_WAITING_FOR_SHUTDOWN,
    POWER_SAFETY_DELAY,
    POWER_RELEASE_LATCH,
    POWER_FAULT
};

PowerState powerState = POWER_BOOT;

// ============================================================
// Runtime variables
// ============================================================

bool usbMode = false;
bool previousPiReady = false;
bool piWasEverReady = false;

bool buttonStableState = false;
bool buttonLastReading = false;

unsigned long buttonChangeTime = 0;
unsigned long buttonPressStart = 0;

unsigned long lastMonitorTime = 0;
unsigned long shutdownRequestTime = 0;
unsigned long shutdownDetectedTime = 0;

bool shutdownRequestSent = false;

// ============================================================
// State names
// ============================================================

const char* getStateName(PowerState state) {
    switch (state) {
        case POWER_BOOT:                  return "BOOT";
        case POWER_USB_START:             return "USB_START";
        case POWER_BATTERY_START:         return "BATTERY_START";
        case POWER_WAIT_BUTTON_RELEASE:   return "WAIT_BUTTON_RELEASE";
        case POWER_RUNNING_USB:           return "RUNNING_USB";
        case POWER_RUNNING_BATTERY:       return "RUNNING_BATTERY";
        case POWER_SHUTDOWN_REQUESTED:    return "SHUTDOWN_REQUESTED";
        case POWER_WAITING_FOR_SHUTDOWN:  return "WAITING_FOR_SHUTDOWN";
        case POWER_SAFETY_DELAY:          return "SAFETY_DELAY";
        case POWER_RELEASE_LATCH:         return "RELEASE_LATCH";
        case POWER_FAULT:                 return "FAULT";
        default:                          return "UNKNOWN";
    }
}

// ============================================================
// State management
// ============================================================

void setPowerState(PowerState newState) {
    if (powerState == newState) {
        return;
    }

    powerState = newState;

    Serial.print("[POWER] State: ");
    Serial.println(getStateName(powerState));
}

// ============================================================
// Output control
// ============================================================

void setLatch(bool enabled) {
    digitalWrite(LATCH_CONTROL_PIN, enabled ? HIGH : LOW);

    Serial.print("[LATCH] Q2 = ");
    Serial.println(enabled ? "ON" : "OFF");
}

void requestPiShutdown() {
    if (shutdownRequestSent) {
        return;
    }

    // Hold HIGH for the Pi GPIO27 listener.
    digitalWrite(PI_SHUTDOWN_REQ_PIN, HIGH);

    shutdownRequestSent = true;
    shutdownRequestTime = millis();

    Serial.println("[PI] Shutdown request asserted HIGH");

    setPowerState(POWER_WAITING_FOR_SHUTDOWN);
}

// ============================================================
// GPIO initialization
// ============================================================

void initializeGPIO() {

    // Inputs
    pinMode(USB_DETECT_PIN, INPUT_PULLDOWN);
    pinMode(BUTTON_SENSE_PIN, INPUT_PULLDOWN);
    pinMode(PI_RUNNING_PIN, INPUT_PULLDOWN);

    // Outputs
    pinMode(PI_SHUTDOWN_REQ_PIN, OUTPUT);
    pinMode(LATCH_CONTROL_PIN, OUTPUT);

    digitalWrite(PI_SHUTDOWN_REQ_PIN, LOW);
    digitalWrite(LATCH_CONTROL_PIN, LOW);

    Serial.println("[GPIO] Initialization complete");
    Serial.println("[GPIO] GPIO7  = USB detect");
    Serial.println("[GPIO] GPIO6  = Button sense");
    Serial.println("[GPIO] GPIO4  = Pi running input");
    Serial.println("[GPIO] GPIO5  = Pi shutdown request");
    Serial.println("[GPIO] GPIO10 = Q2 latch control");
}

// ============================================================
// Button debounce
// ============================================================

void updateButton() {

    bool reading = (digitalRead(BUTTON_SENSE_PIN) == HIGH);

    if (reading != buttonLastReading) {
        buttonLastReading = reading;
        buttonChangeTime = millis();
    }

    if ((millis() - buttonChangeTime) >= INPUT_DEBOUNCE_MS) {
        buttonStableState = reading;
    }
}

// ============================================================
// USB detection
// ============================================================

bool isUSBConnected() {
    return digitalRead(USB_DETECT_PIN) == HIGH;
}

// ============================================================
// Pi status monitoring
// ============================================================

void monitorPiStatus() {

    bool piReady = (digitalRead(PI_RUNNING_PIN) == HIGH);

    if (piReady == previousPiReady) {
        return;
    }

    previousPiReady = piReady;

    if (piReady) {

        piWasEverReady = true;

        Serial.println("[PI] GPIO17 HIGH - Linux operational");

    } else {

        if (piWasEverReady) {
            Serial.println("[PI] GPIO17 LOW - Linux shutdown transition");
        } else {
            Serial.println("[PI] GPIO17 LOW - Linux not ready yet");
        }
    }
}

// ============================================================
// Boot decision
// ============================================================

void initializePowerMode() {

    usbMode = isUSBConnected();

    Serial.print("[BOOT] USB detected: ");
    Serial.println(usbMode ? "YES" : "NO");

    if (usbMode) {

        // USB powers the Pi directly.
        // Latch battery path for seamless takeover.
        setLatch(true);

        Serial.println("[BOOT] USB mode - latching battery path");

        setPowerState(POWER_USB_START);

    } else {

        // Battery startup requires a held button.
        Serial.println("[BOOT] Battery mode - waiting for 5-second hold");

        buttonPressStart = buttonStableState ? millis() : 0;

        setPowerState(POWER_BATTERY_START);
    }
}

// ============================================================
// Shutdown monitoring
// ============================================================

void monitorShutdown() {

    if (powerState != POWER_WAITING_FOR_SHUTDOWN) {
        return;
    }

    // Only accept LOW after Pi was observed operational.
    if (piWasEverReady && digitalRead(PI_RUNNING_PIN) == LOW) {

        Serial.println("[PI] Shutdown signal confirmed");

        shutdownDetectedTime = millis();

        setPowerState(POWER_SAFETY_DELAY);

        return;
    }

    // Fail-safe timeout: never cut power if Pi shutdown
    // cannot be confirmed.
    if (millis() - shutdownRequestTime >= SHUTDOWN_TIMEOUT_MS) {

        Serial.println("[FAULT] Pi shutdown not confirmed.");
        Serial.println("[FAULT] Keeping Q1 latched ON.");

        setPowerState(POWER_FAULT);
    }
}

// ============================================================
// Main power controller
// ============================================================

void processPowerController() {

    switch (powerState) {

        // ----------------------------------------------------
        case POWER_BOOT:
            initializePowerMode();
            break;

        // ----------------------------------------------------
        case POWER_USB_START:

            // Wait for the Pi to become operational.
            if (digitalRead(PI_RUNNING_PIN) == HIGH) {

                piWasEverReady = true;

                Serial.println("[USB] Pi operational");

                setPowerState(POWER_RUNNING_USB);
            }

            // If USB disappears during startup, request
            // shutdown. Keep latch ON until confirmed.
            if (!isUSBConnected()) {

                Serial.println("[USB] USB removed during startup");

                requestPiShutdown();
            }

            break;

        // ----------------------------------------------------
        case POWER_BATTERY_START:

            // USB has priority if connected during startup.
            if (isUSBConnected()) {

                usbMode = true;
                setLatch(true);

                setPowerState(POWER_USB_START);
                break;
            }

            if (buttonStableState) {

                if (buttonPressStart == 0) {
                    buttonPressStart = millis();
                }

                if (millis() - buttonPressStart >= BUTTON_HOLD_MS) {

                    Serial.println("[BUTTON] 5-second hold confirmed");

                    setLatch(true);

                    setPowerState(POWER_WAIT_BUTTON_RELEASE);
                }

            } else {

                buttonPressStart = 0;
            }

            break;

        // ----------------------------------------------------
        case POWER_WAIT_BUTTON_RELEASE:

            // Do not interpret the startup hold as shutdown.
            if (!buttonStableState) {

                Serial.println("[BUTTON] Released");

                setPowerState(POWER_RUNNING_BATTERY);
            }

            break;

        // ----------------------------------------------------
        case POWER_RUNNING_USB:

            // USB removal triggers automatic shutdown.
            if (!isUSBConnected()) {

                Serial.println("[USB] Disconnected");
                Serial.println("[POWER] Starting automatic shutdown");

                requestPiShutdown();
            }

            break;

        // ----------------------------------------------------
        case POWER_RUNNING_BATTERY:

            // USB insertion changes to USB mode.
            if (isUSBConnected()) {

                usbMode = true;

                Serial.println("[USB] Connected during battery operation");

                setPowerState(POWER_RUNNING_USB);
                break;
            }

            // Battery operation: 5-second button hold
            // requests graceful Pi shutdown.
            if (buttonStableState) {

                if (buttonPressStart == 0) {
                    buttonPressStart = millis();
                }

                if (millis() - buttonPressStart >= BUTTON_HOLD_MS) {

                    Serial.println("[BUTTON] Shutdown hold confirmed");

                    requestPiShutdown();
                }

            } else {

                buttonPressStart = 0;
            }

            break;

        // ----------------------------------------------------
        case POWER_WAITING_FOR_SHUTDOWN:

            monitorShutdown();
            break;

        // ----------------------------------------------------
        case POWER_SAFETY_DELAY:

            if (millis() - shutdownDetectedTime >= SHUTDOWN_SAFETY_MS) {

                Serial.println("[POWER] Safety delay complete");

                setPowerState(POWER_RELEASE_LATCH);
            }

            break;

        // ----------------------------------------------------
        case POWER_RELEASE_LATCH:

            Serial.println("[POWER] Releasing Q1 latch");

            setLatch(false);

            // Do not continue executing normal logic.
            setPowerState(POWER_FAULT);

            break;

        // ----------------------------------------------------
        case POWER_FAULT:

            // Fail-safe: no automatic latch release.
            // Outputs remain in their last commanded states.
            break;
    }
}

// ============================================================
// Setup
// ============================================================

void setup() {

    Serial.begin(115200);
    delay(1000);

    Serial.println();
    Serial.println("====================================");
    Serial.println(" Bike Display Power Controller");
    Serial.println(" ESP32-C3 SuperMini");
    Serial.println("====================================");

    initializeGPIO();

    previousPiReady = (digitalRead(PI_RUNNING_PIN) == HIGH);
    piWasEverReady = previousPiReady;

    updateButton();

    setPowerState(POWER_BOOT);

    Serial.println("[POWER] Controller initialized");
}

// ============================================================
// Main loop
// ============================================================

void loop() {

    unsigned long now = millis();

    updateButton();

    if (now - lastMonitorTime >= MONITOR_INTERVAL_MS) {

        lastMonitorTime = now;

        monitorPiStatus();
        processPowerController();
    }
}
