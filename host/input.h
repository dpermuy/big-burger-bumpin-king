#pragma once
#include <cstdint>
#include <string>

// Controller state in the layout of XINPUT_GAMEPAD, host byte order.
struct GamepadState
{
    uint16_t buttons = 0;
    uint8_t leftTrigger = 0, rightTrigger = 0;
    int16_t leftX = 0, leftY = 0, rightX = 0, rightY = 0;
};

// Keyboard and controller input for the window. Main thread only.
void Input_Init();

// Presses buttons at given times, for runs without a window. The script is a
// comma-separated list of SECONDS:INPUT or BEGIN-END:INPUT, for example
// "25:start,30:a,50-60:rt". Without an end, a press lasts a quarter of a
// second. Inputs: a b x y start back up down left right lb rb lt rt stickleft
// stickright stickup stickdown. Returns false if the script cannot be read.
bool Input_SetScript(const std::string& script);

// Thread-safe. Player 0 always exists: it is the keyboard, the script and the
// first controller combined. Players 1-3 exist while a controller does.
bool Input_GetState(uint32_t player, GamepadState& state);
