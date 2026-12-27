#pragma once
#include "gpu_state.h"
#include <cstdint>
#include <string>
#include <vector>

// Executes Xenos draws with Metal. Everything here runs on the GPU pump
// thread, except GpuRenderer_FrontBuffer, which the window calls.
//
// Draws go to host textures that stand in for EDRAM. A resolve keeps its result
// on the GPU, remembered by guest address; texture fetches and the swap find it
// there. It is written to guest memory only when a fetch reads it in another
// layout. The CPU does not see resolved pixels.

// physicalMemory: start of the 512 MB of guest physical memory in the host.
// screenshotDirectory: when not empty, the picture shown is saved there as a
// PNG once per second.
bool GpuRenderer_Init(uint8_t* physicalMemory, const std::string& screenshotDirectory);
bool GpuRenderer_IsActive();

void GpuRenderer_SetShader(bool pixelShader, std::vector<uint32_t>&& microcode);

// primitiveType is the raw Xenos value; indices are the final vertex indices.
void GpuRenderer_Draw(const GpuRegisterState& regs, uint32_t primitiveType, const std::vector<uint32_t>& indices);

// Waits until all submitted work is done. Called before the title is told, by
// a fence or an interrupt, that the GPU has reached a point in the stream.
void GpuRenderer_Finish();

// Shows the texture described by a fetch constant.
void GpuRenderer_Swap(const uint32_t fetchConstant[6]);

void GpuRenderer_PrintStatistics();

#ifdef __OBJC__
#import <Metal/Metal.h>
id<MTLDevice> GpuRenderer_Device();
// Thread-safe. The last picture swapped to, or nil.
id<MTLTexture> GpuRenderer_FrontBuffer();
#endif
