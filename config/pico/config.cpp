#include "comms/backend_init.hpp"
#include "config_defaults.hpp"
#include "core/CommunicationBackend.hpp"
#include "core/KeyboardMode.hpp"
#include "core/Persistence.hpp"
#include "core/mode_selection.hpp"
#include "core/pinout.hpp"
#include "core/state.hpp"
#include "input/DebouncedGpioButtonInput.hpp"
#include "input/NunchukInput.hpp"
#include "reboot.hpp"
#include "stdlib.hpp"

#include <config.pb.h>

Config config = default_config;

// Haute42 COSMOX 16-button boards (C16/E16/G16/M16/R16/S16/T16/U16/V16...), laid out for Ultimate.
// Pin numbers are from the GP2040-CE Haute42 board configs. Comments give the GP2040-CE button name.
GpioButtonMapping button_mappings[] = {
    // Left hand
    { BTN_LF3, 5  }, // Left      -> Left
    { BTN_LF2, 3  }, // Down      -> Down
    { BTN_LF1, 4  }, // Right     -> Right
    { BTN_LF5, 27 }, // Extra Up  -> SF6 720 + punch macro (see ApplySpinMacro)

    // Thumbs
    { BTN_LT1, 26 }, // Extra L3  -> Mod X
    { BTN_LT2, 2  }, // Up        -> Mod Y
    { BTN_RT1, 19 }, // R3        -> A

    // Right hand, bottom row
    { BTN_RF1, 6  }, // B1        -> B
    { BTN_RF2, 7  }, // B2        -> X (jump)
    { BTN_RF3, 8  }, // R2        -> R (grab)
    { BTN_RT5, 9  }, // L2        -> C-Right

    // Right hand, top row
    { BTN_RF5, 10 }, // B3        -> Shield (ZR)
    { BTN_RT2, 11 }, // B4        -> C-Down (hold while plugging in for bootloader)
    { BTN_RT3, 12 }, // R1        -> C-Left
    { BTN_RF4, 13 }, // L1        -> Up
    { BTN_RT4, 18 }, // L3        -> C-Up

    // Small buttons
    { BTN_MB1, 17 }, // S2        -> Start / Plus
    { BTN_MB2, 20 }, // A1        -> Home
    { BTN_MB3, 16 }, // S1        -> Select / Minus
};
const size_t button_count = sizeof(button_mappings) / sizeof(GpioButtonMapping);

DebouncedGpioButtonInput<button_count> gpio_input(button_mappings);

const Pinout pinout = {
    // GPIO 28 drives the Haute42 LEDs, so the GameCube/N64 data line is moved to an unused pin.
    .joybus_data = 22,
    .nes_data = -1,
    .nes_clock = -1,
    .nes_latch = -1,
    .mux = -1,
    .nunchuk_detect = -1,
    .nunchuk_sda = -1,
    .nunchuk_scl = -1,
};

CommunicationBackend **backends = nullptr;
size_t backend_count;
KeyboardMode *current_kb_mode = nullptr;

void setup() {
    static InputState inputs;

    // Create GPIO input source and use it to read button states for checking button holds.
    gpio_input.UpdateInputs(inputs);

    // Check bootsel button hold as early as possible for safety.
    if (inputs.rt2) {
        reboot_bootloader();
    }

    // Turn on LED to indicate firmware booted.
    gpio_init(PICO_DEFAULT_LED_PIN);
    gpio_set_dir(PICO_DEFAULT_LED_PIN, GPIO_OUT);
    gpio_put(PICO_DEFAULT_LED_PIN, 1);

    // Defaults used on first boot: Ultimate mode, as a Switch controller.
    // config index 0 = XInput (hold B while plugging in), index 2 = Switch (hold X). Mode 3 = Ultimate.
    config.default_backend_config = 3;
    config.default_usb_backend_config = 3;
    config.communication_backend_configs[0].default_mode_config = 3;
    config.communication_backend_configs[0].activation_binding_count = 1;
    config.communication_backend_configs[0].activation_binding[0] = BTN_RF1;

    // Attempt to load config, or write default config to flash if failed to load config.
    if (!persistence.LoadConfig(config)) {
        persistence.SaveConfig(config);
    }

    // Create array of input sources to be used.
    static InputSource *input_sources[] = {};
    size_t input_source_count = sizeof(input_sources) / sizeof(InputSource *);

    backend_count =
        initialize_backends(backends, inputs, input_sources, input_source_count, config, pinout);

    setup_mode_activation_bindings(config.game_mode_configs, config.game_mode_configs_count);
}

void loop() {
    select_mode(backends, backend_count, config);

    for (size_t i = 0; i < backend_count; i++) {
        backends[i]->SendReport();
    }

    if (current_kb_mode != nullptr) {
        current_kb_mode->SendReport(backends[0]->GetInputs());
    }
}

/* Street Fighter 6 720 + punch macro: forward, down, back, up, forward, down, back + heavy punch.
 * No diagonals, and only 3 steps after up, so that the punch lands as soon as possible after it.
 * Forward is the held left/right direction, or the last one pressed if neither is held.
 * Runs once per press. The punch is the R button: heavy punch in SF6, grab in Smash. */

const uint32_t SPIN_STEP_MS = 18; // Just over 1 frame at 60 fps, so the game sees every direction.
const uint32_t SPIN_LAST_STEP = 6; // The 7th direction, pressed together with punch.
const uint32_t SPIN_PUNCH_MS = 50; // Hold the last direction and punch for 3 frames.

void ApplySpinMacro(InputState &inputs) {
    static bool active = false;
    static bool was_pressed = false;
    static bool facing_left = false;
    static bool macro_left = false;
    static uint32_t start_ms = 0;

    bool pressed = inputs.lf5;
    inputs.lf5 = false;

    if (inputs.lf3 != inputs.lf1) {
        facing_left = inputs.lf3;
    }

    if (pressed && !was_pressed && !active) {
        active = true;
        macro_left = facing_left;
        start_ms = millis();
    }
    was_pressed = pressed;

    if (!active) {
        return;
    }

    uint32_t elapsed = millis() - start_ms;
    if (elapsed >= SPIN_LAST_STEP * SPIN_STEP_MS + SPIN_PUNCH_MS) {
        active = false;
        return;
    }

    uint32_t step = elapsed / SPIN_STEP_MS;
    if (step > SPIN_LAST_STEP) {
        step = SPIN_LAST_STEP;
    }

    // 0 = forward, 1 = down, 2 = back, 3 = up.
    uint32_t position = step % 4;
    bool forward = position == 0;
    bool back = position == 2;

    inputs.lf3 = macro_left ? forward : back;
    inputs.lf1 = macro_left ? back : forward;
    inputs.lf2 = position == 1;
    inputs.rf4 = position == 3;
    inputs.rf3 = step == SPIN_LAST_STEP;
    inputs.lt1 = false;
    inputs.lt2 = false;
}
/* Button inputs are read from the second core */

// Physical button states, kept separate so that the macro never overwrites them.
InputState physical_inputs;

void setup1() {
    while (backends == nullptr) {
        tight_loop_contents();
    }
}

void loop1() {
    if (backends != nullptr) {
        // Carry over any buttons that were held while plugging in. This must stay behind the null
        // check above: the compiler may optimise away the wait loop in setup1().
        static bool initialized = false;
        if (!initialized) {
            physical_inputs.buttons = backends[0]->GetInputs().buttons;
            initialized = true;
        }

        gpio_input.UpdateInputs(physical_inputs);

        InputState processed_inputs = physical_inputs;
        ApplySpinMacro(processed_inputs);
        backends[0]->GetInputs().buttons = processed_inputs.buttons;
    }
}
