#pragma once
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <mutex>

#include "gpu_state.h"

struct PPCContext;

// Not a hardware packet: VdSwap puts it in the command stream to show the
// texture in fetch constant 0 (same number as Xenia's PM4_XE_SWAP).
constexpr uint32_t kPm4OpcodeSwap = 0x64;

class GpuCommandTracer
{
public:
    void RegisterRingBuffer(uint32_t physAddr, uint32_t sizeLog2Raw);
    void SetRptrWriteBackAddr(uint32_t addr);
    void SetIdentifierAddr(uint32_t addr);
    void SetGraphicsInterruptCallback(uint32_t callback, uint32_t context);
    // Finding 66: real hardware/Xenia's CP_RB_WPTR MMIO register write is the
    // authoritative "CPU has produced real content up to here" doorbell -- this
    // project's GPU register block is untrapped plain memory (host/main.cpp), so a
    // write can't be intercepted, but the pump thread polls the register's current
    // value every tick and reports it here. Used to bound ScanAndTraceFrame's main-ring
    // scan instead of trusting the zero-byte-padding heuristic alone, and logged on
    // every change as a live cross-check against that heuristic's own derived offset.
    void ObserveWritePointer(uint32_t dwordIndex);
    void ScanAndTraceFrame(PPCContext& ctx, uint8_t* base);
    bool HasRingBuffer();
    uint32_t GraphicsInterruptCallback();
    uint32_t GraphicsInterruptContext();
    // Returns a snapshot (a copy), not a live reference -- gpuState_ is
    // written from the GPU pump thread under mutex_ (see the note on
    // mutex_ below), so a caller on another thread (e.g. sub-project 2's
    // renderer, reading this from the main thread) must not read through
    // an unlocked reference while a write is in progress. Final review
    // finding I3.
    GpuRegisterState RegisterState()
    {
        std::lock_guard<std::recursive_mutex> lock(mutex_);
        return gpuState_;
    }
    // Writes every packet to gpu_trace.log (about 3 MB per second). Call
    // before the ring buffer is registered.
    void EnableTrace() { traceEnabled_ = true; }

private:
    // Findings 55/56/57: ring-space wait loops (sub_820B4EE8) deadlocked because
    // this tracer's scan/fence-advance only ever ran synchronously inside VdSwap,
    // on the same CPU thread that could get stuck waiting on it. Scanning now runs
    // from a dedicated pump thread (host/main.cpp) independent of VdSwap, so every
    // field below is genuinely cross-thread: VdXxx setters write from the main
    // thread, ScanAndTraceFrame reads/writes from the pump thread. One mutex over
    // all of it -- writes are init-time-rare, so lock contention is a non-issue.
    // Recursive: ScanAndTraceFrame holds the lock while PM4_INTERRUPT invokes real
    // guest code (the registered interrupt callback), which could in principle call
    // back into another VdXxx export on the same (pump) thread.
    std::recursive_mutex mutex_;
    void EnsureLogOpen();
    // Parses PM4 packets starting at (bufferAddr, startOffsetBytes) up to sizeBytes,
    // logs them (indented by depth), and returns the offset reached. Used for the main
    // ring buffer (depth 0, resumed from the last frame's offset) and recursively for
    // PM4_INDIRECT_BUFFER (opcode 0x3F) targets, which are short-lived "call into this
    // other buffer" jumps -- always scanned fresh from 0 rather than incrementally
    // tracked like the main ring. depth is capped to guard against a malformed or
    // cyclic indirect-buffer chain. ctx is threaded through so PM4_INTERRUPT (0x54) can
    // invoke the registered graphics interrupt callback for real, matching real hardware
    // (Xenia's ExecutePacketType3_INTERRUPT), instead of only the synthetic per-VdSwap
    // vblank firing.
    uint32_t ScanBuffer(PPCContext& ctx, uint8_t* base, uint32_t bufferAddr, uint32_t startOffsetBytes, uint32_t sizeBytes, int depth, uint32_t ringMask = 0xFFFFFFFFu);

    // Register write from the command stream, including the memory side
    // effect of the scratch registers.
    void WriteGpuRegister(uint8_t* base, uint32_t index, uint32_t value);

    // `read(i)` returns dword i of the packet's payload or of the microcode.
    template <typename ReadDword>
    void ExecuteDraw(uint8_t* base, uint32_t count, ReadDword&& read);
    template <typename ReadDword>
    void LoadShader(uint32_t type, uint32_t startSize, uint32_t available, ReadDword&& read);

    GpuRegisterState gpuState_;
    uint32_t ringBufferBase_ = 0;
    uint32_t ringBufferSize_ = 0;
    uint32_t rptrWriteBackAddr_ = 0;
    uint32_t identifierAddr_ = 0;
    uint32_t graphicsInterruptCallback_ = 0;
    uint32_t graphicsInterruptContext_ = 0;
    uint32_t lastParsedOffset_ = 0;
    uint32_t frameCounter_ = 0;
    uint32_t vblankCounter_ = 0;
    // Predicated tiling state, set by the SET_BIN_* packets.
    uint64_t binMask_ = 0xFFFFFFFFull;
    uint64_t binSelect_ = 0xFFFFFFFFull;
    // Finding 66: last CP_RB_WPTR value polled from the GPU register block, in dwords
    // (matches the real hardware register's units, and this project's own newOffset/4
    // rptr writeback units). wptrObserved_ distinguishes "never written" from a real 0.
    uint32_t lastWptrDwords_ = 0;
    bool wptrObserved_ = false;
    // Finding 66 follow-up: wall-clock anchor for [CP_RB_WPTR] log lines, so a frozen
    // period's real duration is readable directly from gpu_trace.log instead of having to
    // correlate frame counters against an external clock by hand.
    std::chrono::steady_clock::time_point startTime_{};
    bool startTimeSet_ = false;
    bool traceEnabled_ = false;
    FILE* logFile_ = nullptr;
};

extern GpuCommandTracer g_gpuTracer;
