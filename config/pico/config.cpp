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
    { BTN_LF5, 27 }, // Extra Up  -> Taunt jet upper macro (see below)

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

/* Tekken 8 Bryan taunt jet upper macro: 1+3+4, wait for the knee, forward, neutral, back+2.
 * Uses Tekken's default Xbox buttons: 1 = X, 2 = Y, 3 = A, 4 = B.
 * Side: hold towards the opponent while pressing it. That side is remembered until it is changed.
 * Timing: Mod X + macro = forward 1 frame earlier, Mod Y + macro = 1 frame later (no attack comes
 * out). Unplugging goes back to TJU_FORWARD_FRAME. */

const uint32_t TJU_FORWARD_FRAME = 27; // Frames from the taunt press to forward. The knee is i28.
const uint32_t TJU_TAUNT_HOLD = 3; // Frames to hold 1+3+4.
const uint32_t TJU_PUNCH_HOLD = 3; // Frames to hold back+2.

void ApplyTauntJetUpperMacro(InputState &inputs) {
    static bool active = false;
    static bool was_pressed = false;
    static bool facing_left = false;
    static uint32_t forward_frame = TJU_FORWARD_FRAME;
    static uint32_t start_us = 0;

    bool pressed = inputs.lf5;
    bool just_pressed = pressed && !was_pressed;
    was_pressed = pressed;
    inputs.lf5 = false;

    if (just_pressed && !active) {
        if (inputs.lt1 != inputs.lt2) {
            if (inputs.lt1 && forward_frame > 15) {
                forward_frame--;
            } else if (inputs.lt2 && forward_frame < 45) {
                forward_frame++;
            }
        } else {
            if (inputs.lf3 != inputs.lf1) {
                facing_left = inputs.lf3;
            }
            active = true;
            start_us = micros();
        }
    }

    if (!active) {
        return;
    }

    // Exact 60 fps frames, because forward and neutral must each last a single frame.
    uint32_t frame = (micros() - start_us) * 60 / 1000000;
    if (frame >= forward_frame + 2 + TJU_PUNCH_HOLD) {
        active = false;
        return;
    }

    bool taunt = frame < TJU_TAUNT_HOLD;
    bool forward = frame == forward_frame;
    bool back_punch = frame >= forward_frame + 2;

    // Any stray input cancels the taunt, so everything else is blocked until the macro ends.
    inputs.lf1 = facing_left ? back_punch : forward;
    inputs.lf3 = facing_left ? forward : back_punch;
    inputs.lf2 = false;
    inputs.rf4 = false;
    inputs.lt1 = false;
    inputs.lt2 = false;
    inputs.rf3 = false;
    inputs.rf5 = false;
    inputs.rf2 = taunt; // 1
    inputs.rt1 = taunt; // 3
    inputs.rf1 = taunt; // 4
    inputs.rf6 = back_punch; // 2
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
        ApplyTauntJetUpperMacro(processed_inputs);
        backends[0]->GetInputs().buttons = processed_inputs.buttons;
    }
}
