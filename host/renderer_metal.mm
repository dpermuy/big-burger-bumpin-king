#include "renderer_metal.h"
#include "gpu_renderer.h"

#import <Cocoa/Cocoa.h>
#import <MetalKit/MetalKit.h>
#import <dispatch/dispatch.h>

#include <atomic>
#include <cstdio>

namespace {
// One triangle that covers the window, showing the game's front buffer.
const char* kShaderSource = R"(
#include <metal_stdlib>
using namespace metal;
struct Varyings { float4 position [[position]]; float2 uv; };
vertex Varyings vertex_main(uint id [[vertex_id]]) {
    float2 uv = float2((id << 1) & 2, id & 2);
    return { float4(uv.x * 2.0 - 1.0, 1.0 - uv.y * 2.0, 0.0, 1.0), uv };
}
fragment float4 fragment_main(Varyings in [[stage_in]], texture2d<float> picture [[texture(0)]]) {
    constexpr sampler linear(filter::linear);
    return float4(picture.sample(linear, in.uv).rgb, 1.0);
}
)";

id<MTLRenderPipelineState> g_pipelineState = nil;
std::atomic<uint64_t> g_drawnFrameCount{0};
std::atomic<bool> g_shutdownRequested{false};
std::atomic<bool> g_closedByUser{false};

// Shared by the display-link draw callback (normal shutdown path), the
// window-close delegate (user clicked the close button), and
// Renderer_RequestShutdown's own dispatch_async (see below) -- all three
// need to actually break [NSApp run] out of its wait, which only happens
// once another event is processed after -stop: is called.
void StopApplication() {
    [NSApp stop:nil];
    NSEvent *wake = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                        location:NSZeroPoint
                                   modifierFlags:0
                                       timestamp:0
                                    windowNumber:0
                                         context:nil
                                         subtype:0
                                           data1:0
                                           data2:0];
    [NSApp postEvent:wake atStart:YES];
}

} // namespace

@interface BigBumpinRendererDelegate : NSObject <MTKViewDelegate>
@property (nonatomic, strong) id<MTLCommandQueue> commandQueue;
@end

@implementation BigBumpinRendererDelegate

- (void)mtkView:(MTKView *)view drawableSizeWillChange:(CGSize)size {
    // Fixed window size for this milestone -- nothing to recompute.
}

- (void)drawInMTKView:(MTKView *)view {
    if (g_shutdownRequested.load(std::memory_order_relaxed)) {
        StopApplication();
        return;
    }

    MTLRenderPassDescriptor *pass = view.currentRenderPassDescriptor;
    id<CAMetalDrawable> drawable = view.currentDrawable;
    if (!pass || !drawable) {
        return;
    }

    pass.colorAttachments[0].clearColor = MTLClearColorMake(0.0, 0.0, 0.0, 1.0);
    pass.colorAttachments[0].loadAction = MTLLoadActionClear;
    pass.colorAttachments[0].storeAction = MTLStoreActionStore;

    id<MTLCommandBuffer> commandBuffer = [self.commandQueue commandBuffer];
    id<MTLRenderCommandEncoder> encoder = [commandBuffer renderCommandEncoderWithDescriptor:pass];
    if (id<MTLTexture> picture = GpuRenderer_FrontBuffer()) {
        [encoder setRenderPipelineState:g_pipelineState];
        [encoder setFragmentTexture:picture atIndex:0];
        [encoder drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    }

    [encoder endEncoding];
    [commandBuffer presentDrawable:drawable];
    [commandBuffer commit];

    g_drawnFrameCount.fetch_add(1, std::memory_order_relaxed);
}

@end

@interface BigBumpinWindowDelegate : NSObject <NSWindowDelegate>
@end

@implementation BigBumpinWindowDelegate
- (void)windowWillClose:(NSNotification *)notification {
    // Real, expected behavior: closing the window ends the program
    // immediately (see Renderer_WasClosedByUser() and its caller in
    // main.cpp), not just its rendering -- a reasonable person who closes
    // the window does not expect the process to keep running invisibly
    // for up to the remaining watchdog bound.
    g_closedByUser.store(true, std::memory_order_relaxed);
    g_shutdownRequested.store(true, std::memory_order_relaxed);
    StopApplication();
}
@end

namespace {
NSWindow *g_window = nil;
MTKView *g_view = nil;
BigBumpinRendererDelegate *g_renderDelegate = nil;
BigBumpinWindowDelegate *g_windowDelegate = nil;
}

bool Renderer_Init(int width, int height) {
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];

        id<MTLDevice> device = GpuRenderer_Device();
        if (!device) {
            return false;
        }

        NSRect frame = NSMakeRect(0, 0, width, height);
        g_window = [[NSWindow alloc] initWithContentRect:frame
                                                styleMask:(NSWindowStyleMaskTitled |
                                                           NSWindowStyleMaskClosable |
                                                           NSWindowStyleMaskMiniaturizable)
                                                  backing:NSBackingStoreBuffered
                                                    defer:NO];
        [g_window setTitle:@"Big Bumpin' (recompiled)"];
        [g_window center];
        // Programmatically-created NSWindows default to YES here, which
        // under ARC can leave this strong global dangling once the window
        // closes (the window releases itself on close, ARC's own strong
        // reference then points at deallocated memory). Keep ARC as the
        // sole owner instead.
        g_window.releasedWhenClosed = NO;

        g_windowDelegate = [[BigBumpinWindowDelegate alloc] init];
        g_window.delegate = g_windowDelegate;

        g_view = [[MTKView alloc] initWithFrame:frame device:device];
        g_view.colorPixelFormat = MTLPixelFormatBGRA8Unorm;

        g_renderDelegate = [[BigBumpinRendererDelegate alloc] init];
        g_renderDelegate.commandQueue = [device newCommandQueue];
        g_view.delegate = g_renderDelegate;

        NSError *libraryError = nil;
        id<MTLLibrary> library = [device newLibraryWithSource:@(kShaderSource)
                                                        options:nil
                                                          error:&libraryError];
        if (!library) {
            fprintf(stderr, "[renderer] failed to compile window shader: %s\n",
                libraryError.localizedDescription.UTF8String);
            return false;
        }

        MTLRenderPipelineDescriptor *pipelineDescriptor = [[MTLRenderPipelineDescriptor alloc] init];
        pipelineDescriptor.vertexFunction = [library newFunctionWithName:@"vertex_main"];
        pipelineDescriptor.fragmentFunction = [library newFunctionWithName:@"fragment_main"];
        pipelineDescriptor.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;

        NSError *pipelineError = nil;
        g_pipelineState = [device newRenderPipelineStateWithDescriptor:pipelineDescriptor error:&pipelineError];
        if (!g_pipelineState) {
            fprintf(stderr, "[renderer] failed to create window pipeline state: %s\n",
                pipelineError.localizedDescription.UTF8String);
            return false;
        }

        [g_window setContentView:g_view];
        [g_window makeKeyAndOrderFront:nil];
        [NSApp activateIgnoringOtherApps:YES];

        return true;
    }
}

void Renderer_RunEventLoop() {
    [NSApp run];
    fprintf(stderr, "[renderer] event loop stopped -- drawn frames: %llu\n",
        (unsigned long long)g_drawnFrameCount.load(std::memory_order_relaxed));
}

void Renderer_RequestShutdown() {
    g_shutdownRequested.store(true, std::memory_order_relaxed);
    // Call StopApplication() on the main queue directly, rather than
    // relying solely on the next drawInMTKView: tick noticing the flag
    // above. MTKView's display-link callbacks can pause (window
    // minimized, fully occluded, display asleep) independent of whether
    // the window is still open -- the main queue is serviced by the
    // AppKit run loop regardless, so this guarantees the watchdog's own
    // "terminate the run loop" requirement is met even in those states.
    dispatch_async(dispatch_get_main_queue(), ^{
        StopApplication();
    });
}

bool Renderer_WasClosedByUser() {
    return g_closedByUser.load(std::memory_order_relaxed);
}
