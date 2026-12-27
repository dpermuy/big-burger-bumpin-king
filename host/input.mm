#include "input.h"

#import <AppKit/AppKit.h>
#import <GameController/GameController.h>

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <mutex>
#include <set>
#include <sstream>
#include <vector>

namespace
{
enum Button : uint16_t
{
    kUp = 0x0001, kDown = 0x0002, kLeft = 0x0004, kRight = 0x0008, kStart = 0x0010, kBack = 0x0020,
    kLeftThumb = 0x0040, kRightThumb = 0x0080, kLeftShoulder = 0x0100, kRightShoulder = 0x0200,
    kA = 0x1000, kB = 0x2000, kX = 0x4000, kY = 0x8000,
};

struct NamedButton { const char* name; uint16_t button; int8_t stickX = 0, stickY = 0; bool leftTrigger = false, rightTrigger = false; };
const NamedButton kNames[] = {
    { "up", kUp }, { "down", kDown }, { "left", kLeft }, { "right", kRight }, { "start", kStart }, { "back", kBack },
    { "lb", kLeftShoulder }, { "rb", kRightShoulder }, { "a", kA }, { "b", kB }, { "x", kX }, { "y", kY },
    { "lt", 0, 0, 0, true, false }, { "rt", 0, 0, 0, false, true },
    { "stickleft", 0, -1, 0 }, { "stickright", 0, 1, 0 }, { "stickup", 0, 0, 1 }, { "stickdown", 0, 0, -1 },
};

// macOS virtual key codes.
struct KeyButton { uint16_t key; uint16_t button; };
const KeyButton kKeys[] = {
    { 126, kUp }, { 125, kDown }, { 123, kLeft }, { 124, kRight }, // arrows
    { 36, kStart }, { 48, kBack }, { 49, kA },                     // return, tab, space
    { 7, kB }, { 8, kX }, { 9, kY }, { 12, kLeftShoulder }, { 14, kRightShoulder }, // X C V, Q E
};
constexpr uint16_t kKeyW = 13, kKeyA = 0, kKeyS = 1, kKeyD = 2, kKeyLeftShift = 56, kKeyLeftControl = 59;

struct Press { double begin, end; const NamedButton* input; };

std::mutex g_mutex;
std::set<uint16_t> g_keysDown;
std::vector<Press> g_script;
std::chrono::steady_clock::time_point g_startTime = std::chrono::steady_clock::now();
id g_keyMonitor;

void AddController(GCController* controller, GamepadState& state)
{
    GCExtendedGamepad* pad = controller.extendedGamepad;
    if (!pad) return;
    auto add = [&](GCControllerButtonInput* input, uint16_t button) { if (input.pressed) state.buttons |= button; };
    add(pad.dpad.up, kUp); add(pad.dpad.down, kDown); add(pad.dpad.left, kLeft); add(pad.dpad.right, kRight);
    add(pad.buttonMenu, kStart); add(pad.buttonOptions, kBack);
    add(pad.leftThumbstickButton, kLeftThumb); add(pad.rightThumbstickButton, kRightThumb);
    add(pad.leftShoulder, kLeftShoulder); add(pad.rightShoulder, kRightShoulder);
    add(pad.buttonA, kA); add(pad.buttonB, kB); add(pad.buttonX, kX); add(pad.buttonY, kY);
    state.leftTrigger = std::max(state.leftTrigger, uint8_t(pad.leftTrigger.value * 255));
    state.rightTrigger = std::max(state.rightTrigger, uint8_t(pad.rightTrigger.value * 255));
    auto axis = [](int16_t& value, float input) { if (value == 0) value = int16_t(input * 32767); };
    axis(state.leftX, pad.leftThumbstick.xAxis.value); axis(state.leftY, pad.leftThumbstick.yAxis.value);
    axis(state.rightX, pad.rightThumbstick.xAxis.value); axis(state.rightY, pad.rightThumbstick.yAxis.value);
}
}

void Input_Init()
{
    g_keyMonitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskKeyDown | NSEventMaskKeyUp | NSEventMaskFlagsChanged handler:^NSEvent*(NSEvent* event) {
        std::lock_guard<std::mutex> lock(g_mutex);
        uint16_t key = event.keyCode;
        if (event.type == NSEventTypeFlagsChanged)
        {
            NSEventModifierFlags flag = key == kKeyLeftShift ? NSEventModifierFlagShift : key == kKeyLeftControl ? NSEventModifierFlagControl : 0;
            if (event.modifierFlags & flag) g_keysDown.insert(key); else g_keysDown.erase(key);
            return event;
        }
        if (event.type == NSEventTypeKeyUp) { g_keysDown.erase(key); return event; }
        if (event.modifierFlags & NSEventModifierFlagCommand) return event; // leave shortcuts alone
        g_keysDown.insert(key);
        return nil; // handled: no system beep
    }];
    // Key-up events go elsewhere while another window is in front.
    [[NSNotificationCenter defaultCenter] addObserverForName:NSApplicationDidResignActiveNotification object:nil queue:nil usingBlock:^(NSNotification*) {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_keysDown.clear();
    }];
}

bool Input_SetScript(const std::string& script)
{
    std::vector<Press> presses;
    std::stringstream stream(script);
    for (std::string item; std::getline(stream, item, ',');)
    {
        size_t colon = item.find(':');
        if (colon == std::string::npos) return false;
        std::string name = item.substr(colon + 1);
        auto found = std::find_if(std::begin(kNames), std::end(kNames), [&](const NamedButton& n) { return name == n.name; });
        if (found == std::end(kNames)) return false;
        double begin = std::atof(item.c_str());
        size_t dash = item.find('-');
        double end = dash < colon ? std::atof(item.c_str() + dash + 1) : begin + 0.25;
        presses.push_back({ begin, end, found });
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    g_script = std::move(presses);
    return true;
}

bool Input_GetState(uint32_t player, GamepadState& state)
{
    state = GamepadState{};
    @autoreleasepool
    {
        NSArray<GCController*>* controllers = [GCController controllers];
        if (player != 0 && player >= controllers.count) return false;
        if (player == 0)
        {
            std::lock_guard<std::mutex> lock(g_mutex);
            auto down = [](uint16_t key) { return g_keysDown.count(key) != 0; };
            for (const KeyButton& k : kKeys) if (down(k.key)) state.buttons |= k.button;
            state.leftX = int16_t(32767 * (int(down(kKeyD)) - int(down(kKeyA))));
            state.leftY = int16_t(32767 * (int(down(kKeyW)) - int(down(kKeyS))));
            state.rightTrigger = down(kKeyLeftShift) ? 255 : 0;
            state.leftTrigger = down(kKeyLeftControl) ? 255 : 0;
            double now = std::chrono::duration<double>(std::chrono::steady_clock::now() - g_startTime).count();
            for (const Press& p : g_script)
            {
                if (now < p.begin || now >= p.end) continue;
                state.buttons |= p.input->button;
                if (p.input->stickX) state.leftX = int16_t(32767 * p.input->stickX);
                if (p.input->stickY) state.leftY = int16_t(32767 * p.input->stickY);
                if (p.input->leftTrigger) state.leftTrigger = 255;
                if (p.input->rightTrigger) state.rightTrigger = 255;
            }
        }
        if (player < controllers.count) AddController(controllers[player], state);
    }
    return true;
}
