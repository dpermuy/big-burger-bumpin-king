// Sends key events through the application's event queue and checks the
// controller state they produce.
#include "../host/input.h"
#import <AppKit/AppKit.h>
#include <cstdio>

static int g_failures = 0;
static void Check(bool ok, const char* what)
{
    if (!ok) { fprintf(stderr, "FAILED: %s\n", what); g_failures++; }
}

static void SendKey(unsigned short key, bool down)
{
    NSEvent* event = [NSEvent keyEventWithType:down ? NSEventTypeKeyDown : NSEventTypeKeyUp location:NSZeroPoint modifierFlags:0 timestamp:0
        windowNumber:0 context:nil characters:@"" charactersIgnoringModifiers:@"" isARepeat:NO keyCode:key];
    [NSApp postEvent:event atStart:NO];
    // The first event can take a moment to arrive, so wait for this one.
    NSEventType type = down ? NSEventTypeKeyDown : NSEventTypeKeyUp;
    NSDate* deadline = [NSDate dateWithTimeIntervalSinceNow:5];
    while (NSEvent* next = [NSApp nextEventMatchingMask:NSEventMaskAny untilDate:deadline inMode:NSDefaultRunLoopMode dequeue:YES])
    {
        [NSApp sendEvent:next];
        if (next.type == type && next.keyCode == key) return;
    }
    Check(false, "key event arrived");
}

int main()
{
    @autoreleasepool
    {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyProhibited];
        [NSApp finishLaunching];
        Input_Init();
        GamepadState s;
        const struct { unsigned short key; uint16_t button; const char* name; } buttons[] = {
            { 36, 0x0010, "return = Start" }, { 49, 0x1000, "space = A" }, { 7, 0x2000, "X = B" }, { 8, 0x4000, "C = X" }, { 9, 0x8000, "V = Y" },
            { 126, 0x0001, "up arrow" }, { 125, 0x0002, "down arrow" }, { 123, 0x0004, "left arrow" }, { 124, 0x0008, "right arrow" }, { 48, 0x0020, "tab = Back" },
        };
        for (auto& b : buttons)
        {
            SendKey(b.key, true);
            Check(Input_GetState(0, s) && s.buttons == b.button, b.name);
            SendKey(b.key, false);
            Check(Input_GetState(0, s) && s.buttons == 0, "released");
        }
        SendKey(13, true); SendKey(2, true);
        Input_GetState(0, s);
        Check(s.leftX == 32767 && s.leftY == 32767, "W + D = stick up and right");
        SendKey(13, false); SendKey(2, false); SendKey(0, true);
        Input_GetState(0, s);
        Check(s.leftX == -32767 && s.leftY == 0, "A = stick left");
    }
    if (g_failures == 0) printf("input_test: OK\n");
    return g_failures == 0 ? 0 : 1;
}
