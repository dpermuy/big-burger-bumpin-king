#include "gpu_trace.h"
#include "ppc_config.h"
#include "gpu_renderer.h"
#include <ppc_context.h>
#include <vector>

GpuCommandTracer g_gpuTracer;

namespace
{
    inline uint32_t LoadU32(uint8_t* base, uint32_t addr)
    {
        return __builtin_bswap32(*reinterpret_cast<volatile uint32_t*>(base + addr));
    }

    inline void StoreU32(uint8_t* base, uint32_t addr, uint32_t value)
    {
        *reinterpret_cast<volatile uint32_t*>(base + addr) = __builtin_bswap32(value);
    }
}

void GpuCommandTracer::EnsureLogOpen()
{
    if (traceEnabled_ && !logFile_)
    {
        logFile_ = fopen("gpu_trace.log", "w");
    }
    if (!startTimeSet_)
    {
        startTime_ = std::chrono::steady_clock::now();
        startTimeSet_ = true;
    }
}

void GpuCommandTracer::RegisterRingBuffer(uint32_t physAddr, uint32_t sizeLog2Raw)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    ringBufferBase_ = physAddr;
    // Finding 62: corrected against real Xenia source (CommandProcessor::
    // InitializeRingBuffer, command_processor.cc) -- primary_buffer_size_ =
    // 1 << (size_log2 + 3), not 8 << (size_log2 + 3). The previous formula was 8x
    // too large (1MB instead of the real 128KB with the observed sizeLog2Raw=14).
    // Initially suspected (and briefly implemented, then reverted -- Finding 62)
    // this explained the long-observed ~131000-byte plateau via ring wraparound;
    // live testing disproved that specifically (the "wrapped" region still held
    // stale, ancient content, and re-scanning it produced garbage) -- the real
    // cause is a separate deadlock (Finding 63/64). This formula correction is
    // kept regardless since it's independently verified correct against real
    // hardware semantics, wraparound relevance aside.
    ringBufferSize_ = 1u << (sizeLog2Raw + 3);
    lastParsedOffset_ = 0;
    frameCounter_ = 0;

    EnsureLogOpen();
    if (logFile_)
    {
        fprintf(logFile_, "[init] ring buffer base=0x%08X sizeLog2Raw=%u decodedSize=%u bytes\n",
            physAddr, sizeLog2Raw, ringBufferSize_);
        fflush(logFile_);
    }
}

void GpuCommandTracer::SetRptrWriteBackAddr(uint32_t addr)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    rptrWriteBackAddr_ = addr;
}

void GpuCommandTracer::SetIdentifierAddr(uint32_t addr)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    identifierAddr_ = addr;
}

void GpuCommandTracer::SetGraphicsInterruptCallback(uint32_t callback, uint32_t context)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    graphicsInterruptCallback_ = callback;
    graphicsInterruptContext_ = context;
}

bool GpuCommandTracer::HasRingBuffer()
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return ringBufferBase_ != 0;
}

uint32_t GpuCommandTracer::GraphicsInterruptCallback()
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return graphicsInterruptCallback_;
}

uint32_t GpuCommandTracer::GraphicsInterruptContext()
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    return graphicsInterruptContext_;
}

void GpuCommandTracer::ObserveWritePointer(uint32_t dwordIndex)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    if (wptrObserved_ && dwordIndex == lastWptrDwords_)
    {
        return; // no change since last poll -- don't spam the log every 1ms tick
    }

    EnsureLogOpen();
    if (logFile_)
    {
        // Logged unconditionally on every real change, independent of ScanAndTraceFrame's
        // own frame cadence -- this is the ground truth to diff against
        // lastParsedOffset_/newOffset in the frame log around it. If CP_RB_WPTR keeps
        // climbing past the point the zero-byte-padding heuristic stops finding new
        // content, that's direct evidence the heuristic is the bug, not real production
        // (Finding 65's open question). If it freezes at the same point the heuristic
        // does, that's direct evidence production really does stop upstream, exactly as
        // Finding 65 concluded.
        auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - startTime_).count();
        fprintf(logFile_, "[CP_RB_WPTR] t=%lldms observed %u -> %u dwords (%u -> %u bytes); heuristic offset currently %u bytes\n",
            (long long)elapsedMs, lastWptrDwords_, dwordIndex, lastWptrDwords_ * 4, dwordIndex * 4, lastParsedOffset_);
        fflush(logFile_);
    }

    lastWptrDwords_ = dwordIndex;
    wptrObserved_ = true;
}

namespace
{
    // Real IT_OPCODE values for the ATI/AMD R500-family PM4 command format Xenos
    // belongs to. Confirmed against this game's own real call sites and live payload
    // shape (Phase 3K/3L), not assumed from generic docs alone:
    //   0x48 ME_INIT           -- one-time, first-ever packet, fixed-size config
    //                              payload copied from static XEX data (confirmed:
    //                              private/ppc/ppc_recomp.4.cpp:14982-15013).
    //   0x3F INDIRECT_BUFFER   -- always exactly 2 payload dwords in every real
    //                              instance observed; textbook IB shape is
    //                              {address, dwordCount}, and the addresses seen live
    //                              in the same 0x18Dxxxxx family as other real
    //                              GPU-adjacent context addresses (Phase 3I spinlock
    //                              addresses), not random data.
    constexpr uint32_t kOpcodeMeInit = 0x48;
    constexpr uint32_t kOpcodeIndirectBuffer = 0x3F;
    constexpr int kMaxIndirectDepth = 3;

    // Real Type3Opcode values (src/xenia/gpu/xenos.h), cross-referenced live against
    // this project's actual trace output (Finding 36, phase3 spec) -- every opcode ever
    // observed in a real run now has a confirmed real identity, not a guess.
    constexpr uint32_t kOpcodeInterrupt = 0x54;      // PM4_INTERRUPT
    constexpr uint32_t kOpcodeEventWriteShd = 0x58;  // PM4_EVENT_WRITE_SHD
    constexpr uint32_t kOpcodeSetConstant = 0x2D;    // PM4_SET_CONSTANT
    constexpr uint32_t kOpcodeDrawIndx = 0x22;       // PM4_DRAW_INDX
    constexpr uint32_t kOpcodeDrawIndx2 = 0x36;      // PM4_DRAW_INDX_2
    constexpr uint32_t kOpcodeEventWriteExt = 0x5A;  // PM4_EVENT_WRITE_EXT
    constexpr uint32_t kOpcodeSetBinMaskLo = 0x60;
    constexpr uint32_t kOpcodeSetBinMaskHi = 0x61;
    constexpr uint32_t kOpcodeSetBinSelectLo = 0x62;
    constexpr uint32_t kOpcodeSetBinSelectHi = 0x63;
    constexpr uint32_t kOpcodeImLoad = 0x27;           // PM4_IM_LOAD
    constexpr uint32_t kOpcodeImLoadImmediate = 0x2B;  // PM4_IM_LOAD_IMMEDIATE
    constexpr uint32_t kOpcodeLoadAluConstant = 0x2F;  // PM4_LOAD_ALU_CONSTANT
    constexpr uint32_t kOpcodeSetConstant2 = 0x55;     // PM4_SET_CONSTANT2
    constexpr uint32_t kOpcodeSwap = kPm4OpcodeSwap;   // written by our VdSwap
}

template <typename ReadDword>
void GpuCommandTracer::LoadShader(uint32_t type, uint32_t startSize, uint32_t available, ReadDword&& read)
{
    uint32_t dwords = startSize & 0xFFFF;
    if (type > 1 || (startSize >> 16) != 0 || dwords > available)
    {
        if (logFile_) fprintf(logFile_, "-> shader load skipped: type=%u startSize=0x%08X\n", type, startSize);
        return;
    }
    if (!GpuRenderer_IsActive())
    {
        return;
    }
    std::vector<uint32_t> microcode(dwords);
    for (uint32_t i = 0; i < dwords; i++)
    {
        microcode[i] = read(i);
    }
    GpuRenderer_SetShader(type == 1, std::move(microcode));
}

// The payload is the draw initiator, then for an indexed draw the address and
// the size of the index buffer (Xenia's ExecutePacketType3Draw).
template <typename ReadDword>
void GpuCommandTracer::ExecuteDraw(uint8_t* base, uint32_t count, ReadDword&& read)
{
    gpuState_.WriteRegister(GpuRegisterState::kDrawInitiatorRegister, read(0));
    DrawInitiator di = gpuState_.GetDrawInitiator();
    if (logFile_)
    {
        fprintf(logFile_, "-> DRAW: primType=%u sourceSelect=%u numIndices=%u\n", di.primType, di.sourceSelect, di.numIndices);
    }
    if (!GpuRenderer_IsActive())
    {
        return;
    }

    constexpr uint32_t kVgtIndexOffset = 0x2102;
    uint32_t indexOffset = gpuState_.ReadRegister(kVgtIndexOffset);
    std::vector<uint32_t> indices(di.numIndices);
    if (di.sourceSelect == 2) // auto index
    {
        for (uint32_t i = 0; i < di.numIndices; i++)
        {
            indices[i] = i + indexOffset;
        }
    }
    else if (di.sourceSelect == 0 && count >= 3) // index buffer in memory
    {
        uint32_t address = (read(1) & 0x1FFFFFFF) | 0xA0000000u;
        uint32_t endian = read(2) >> 30;
        uint32_t resetIndex = gpuState_.ReadRegister(0x2103);
        for (uint32_t i = 0; i < di.numIndices; i++)
        {
            uint32_t value;
            if (di.indexSize == 1)
            {
                value = *reinterpret_cast<volatile uint32_t*>(base + address + i * 4);
                if (endian == 1) value = ((value & 0x00FF00FFu) << 8) | ((value >> 8) & 0x00FF00FFu);
                else if (endian == 2) value = __builtin_bswap32(value);
                else if (endian == 3) value = (value << 16) | (value >> 16);
            }
            else
            {
                uint16_t half = *reinterpret_cast<volatile uint16_t*>(base + address + i * 2);
                value = endian == 1 || endian == 2 ? __builtin_bswap16(half) : half;
            }
            indices[i] = value == resetIndex ? value : value + indexOffset;
        }
    }
    else
    {
        if (logFile_) fprintf(logFile_, "-> DRAW: unsupported sourceSelect=%u, skipped\n", di.sourceSelect);
        return;
    }
    GpuRenderer_Draw(gpuState_, di.primType, indices);
}

void GpuCommandTracer::WriteGpuRegister(uint8_t* base, uint32_t index, uint32_t value)
{
    gpuState_.WriteRegister(index, value);
    uint32_t physicalAddress = 0;
    if (gpuState_.GetScratchWriteBack(index, physicalAddress))
    {
        StoreU32(base, physicalAddress | 0xA0000000u, value);
    }
}

uint32_t GpuCommandTracer::ScanBuffer(PPCContext& ctx, uint8_t* base, uint32_t bufferAddr, uint32_t startOffsetBytes, uint32_t sizeBytes, int depth, uint32_t ringMask)
{
    // The main ring wraps, also in the middle of a packet. ringMask keeps
    // offsets inside it; indirect buffers pass all ones (Finding 201).
    auto at = [&](uint32_t offset) { return bufferAddr + (offset & ringMask); };
    const char* indent = depth == 0 ? "" : (depth == 1 ? "  " : (depth == 2 ? "    " : "      "));
    uint32_t offsetBytes = startOffsetBytes;
    uint32_t packetsParsed = 0;

    while (offsetBytes + 4 <= sizeBytes)
    {
        uint32_t header = LoadU32(base, at(offsetBytes));
        if (header == 0)
        {
            // A zero dword is a no-op. Both kinds of buffer have an exact end
            // (CP_RB_WPTR, or the length in the INDIRECT_BUFFER packet), so it
            // does not mark the end of the data.
            offsetBytes += 4;
            continue;
        }

        uint32_t type = (header >> 30) & 0x3;

        if (type == 0x2)
        {
            // Type 2: single-dword filler/no-op, no payload.
            if (logFile_) fprintf(logFile_, "%sTYPE2 (filler)\n", indent);
            offsetBytes += 4;
            packetsParsed++;
            continue;
        }

        if (type == 0x0)
        {
            uint32_t count = ((header >> 16) & 0x3FFF) + 1;
            uint32_t baseIndex = header & 0x7FFF;
            uint32_t payloadBytes = count * 4;
            if (offsetBytes + 4 + payloadBytes > sizeBytes)
            {
                break; // count runs past the buffer -- not a real packet, stop here
            }
            if (logFile_) fprintf(logFile_, "%sTYPE0 reg=0x%04X count=%u\n", indent, baseIndex, count);
            // Real semantics (Xenia's ExecutePacketType0): header bit 15
            // ("write one register") means every payload dword targets
            // baseIndex itself, not baseIndex+i -- not observed live in
            // this project yet, but a header that does set it would
            // otherwise corrupt neighboring registers. Final review
            // finding M4.
            bool writeOneReg = (header & 0x8000) != 0;
            for (uint32_t i = 0; i < count; i++)
            {
                uint32_t value = LoadU32(base, at(offsetBytes + 4 + i * 4));
                uint32_t targetIndex = writeOneReg ? baseIndex : (baseIndex + i);
                WriteGpuRegister(base, targetIndex, value);
            }
            offsetBytes += 4 + payloadBytes;
            packetsParsed++;
            continue;
        }

        if (type == 0x3)
        {
            uint32_t count = ((header >> 16) & 0x3FFF) + 1;
            uint32_t opcode = (header >> 8) & 0x7F;
            uint32_t payloadBytes = count * 4;
            if (offsetBytes + 4 + payloadBytes > sizeBytes)
            {
                break;
            }

            // Predicated tiling: a packet with header bit 0 set only runs when the
            // current tile (bin select) is among those it touches (bin mask).
            if ((header & 1) != 0 && (binMask_ & binSelect_) == 0)
            {
                if (logFile_) fprintf(logFile_, "%sTYPE3 opcode=0x%02X count=%u skipped (other tile)\n", indent, opcode, count);
                offsetBytes += 4 + payloadBytes;
                packetsParsed++;
                continue;
            }

            const char* name = (opcode == kOpcodeMeInit) ? " (ME_INIT)"
                : (opcode == kOpcodeIndirectBuffer) ? " (INDIRECT_BUFFER)"
                : (opcode == kOpcodeSetConstant) ? " (SET_CONSTANT)"
                : (opcode == kOpcodeImLoadImmediate) ? " (IM_LOAD_IMMEDIATE)" : "";
            if (logFile_) fprintf(logFile_, "%sTYPE3 opcode=0x%02X count=%u%s\n", indent, opcode, count, name);

            if (opcode == kOpcodeIndirectBuffer && count == 2 && depth < kMaxIndirectDepth)
            {
                // The game computes this target address as a true physical address (its own
                // inline "& 0x1FFFFFFF"-style conversion, confirmed present in the sibling
                // VdEnableRingBufferRPtrWriteBack address-mangling call site at
                // private/ppc/ppc_recomp.4.cpp:14873-14889), not a guest virtual address --
                // real Xenos hardware GPU commands reference physical RAM directly. This
                // project's guest memory model needs the same 0xA0000000 uncached
                // direct-map segment offset its own allocators already use (confirmed:
                // physical offset 0 == guest virtual 0xA0000000, NtAllocateVirtualMemory's
                // very first allocation) to resolve it to the right location in `base`.
                // Empirically confirmed live (Finding 35): reading raw or with +0x80000000
                // always reads zero; +0xA0000000 reads real, well-formed PM4 packet headers
                // at every single observed target.
                uint32_t targetAddr = LoadU32(base, at(offsetBytes + 4)) | 0xA0000000u;
                uint32_t targetDwordCount = LoadU32(base, at(offsetBytes + 8));
                if (logFile_)
                {
                    fprintf(logFile_, "%s-> following indirect buffer at 0x%08X (%u dwords)\n",
                        indent, targetAddr, targetDwordCount);
                }
                ScanBuffer(ctx, base, targetAddr, 0, targetDwordCount * 4, depth + 1);
            }

            if (opcode >= kOpcodeSetBinMaskLo && opcode <= kOpcodeSetBinSelectHi && count == 1)
            {
                uint64_t value = LoadU32(base, at(offsetBytes + 4));
                uint64_t& target = opcode <= kOpcodeSetBinMaskHi ? binMask_ : binSelect_;
                bool high = opcode == kOpcodeSetBinMaskHi || opcode == kOpcodeSetBinSelectHi;
                target = high ? (target & 0xFFFFFFFFull) | (value << 32) : (target & ~0xFFFFFFFFull) | value;
            }

            if (opcode == kOpcodeEventWriteExt && count == 2)
            {
                // The GPU reports the screen area the last draw covered, as six
                // big-endian 16-bit values: min/max x and y in units of 8 pixels,
                // then min/max z. The title derives each draw's bin mask from it.
                // Report the whole screen, so every draw runs in every tile.
                uint32_t address = (LoadU32(base, at(offsetBytes + 8)) & ~0x3u) | 0xA0000000u;
                const uint16_t extents[] = { 0, 8192 >> 3, 0, 8192 >> 3, 0, 1 };
                for (uint32_t i = 0; i < 6; i++)
                {
                    *reinterpret_cast<volatile uint16_t*>(base + address + i * 2) = __builtin_bswap16(extents[i]);
                }
            }

            if ((opcode == kOpcodeEventWriteShd || opcode == kOpcodeInterrupt) && GpuRenderer_IsActive())
            {
                // The title reuses memory once it sees either of these.
                GpuRenderer_Finish();
            }

            if (opcode == kOpcodeEventWriteShd && count == 3)
            {
                // Real semantics (Xenia's ExecutePacketType3_EVENT_WRITE_SHD,
                // command_processor.cc): payload is {initiator, address, value}.
                // Bit 31 of initiator selects "write the GPU's own vblank counter"
                // instead of the literal value dword. address's low 2 bits select an
                // endianness/swap mode on real hardware -- not yet distinguished here
                // (every address observed live so far has them clear); masked off
                // before use either way. address is a physical address, same
                // 0xA0000000 segment-offset translation as INDIRECT_BUFFER (Finding 35).
                uint32_t initiator = LoadU32(base, at(offsetBytes + 4));
                uint32_t address = (LoadU32(base, at(offsetBytes + 8)) & ~0x3u) | 0xA0000000u;
                uint32_t value = LoadU32(base, at(offsetBytes + 12));
                uint32_t dataValue = (initiator & 0x80000000u) ? vblankCounter_ : value;
                StoreU32(base, address, dataValue);
                if (logFile_)
                {
                    fprintf(logFile_, "%s-> EVENT_WRITE_SHD: wrote 0x%08X to 0x%08X (initiator=0x%08X)\n",
                        indent, dataValue, address, initiator);
                    fflush(logFile_);
                }
            }

            if (opcode == kOpcodeInterrupt && count == 1)
            {
                // Real semantics (Xenia's ExecutePacketType3_INTERRUPT): payload is a
                // single cpu_mask dword; real hardware dispatches one interrupt per set
                // bit (0-5), each targeting a specific hardware thread
                // (DispatchInterruptCallback(1, n)). All of them run here, on the GPU
                // pump thread's own ctx (Finding 57). source=1, matching Finding 36's confirmed real convention
                // (source=0 is the separate vblank path, still dispatched once per VdSwap
                // in kernel_impl.cpp, on the main thread).
                uint32_t cpuMask = LoadU32(base, at(offsetBytes + 4));
                if (cpuMask != 0 && graphicsInterruptCallback_ != 0)
                {
                    if (logFile_)
                    {
                        fprintf(logFile_, "%s-> INTERRUPT: dispatching source=1 cpuMask=0x%X\n", indent, cpuMask);
                        fflush(logFile_);
                    }
                    // One interrupt per set bit, each on its own processor. The
                    // handler reads the processor number from [r13+268] to
                    // acknowledge the interrupt and to pick a worker (Finding 198).
                    for (uint32_t cpu = 0; cpu < 6; cpu++)
                    {
                        if ((cpuMask & (1u << cpu)) == 0)
                        {
                            continue;
                        }
                        PPC_STORE_U8(ctx.r13.u32 + 268, cpu);
                        ctx.r3.u64 = 1; // source
                        ctx.r4.u64 = graphicsInterruptContext_;
                        PPC_CALL_INDIRECT_FUNC(graphicsInterruptCallback_);
                    }
                }
            }

            if (opcode == kOpcodeSetConstant && count >= 1)
            {
                // Real semantics (Xenia's ExecutePacketType3_SET_CONSTANT):
                // first payload dword's low 11 bits are the sub-bank index,
                // bits 16-23 select which real register sub-bank it's
                // relative to. An undefined type (anything but the 5 real
                // cases) is skipped entirely rather than guessed at --
                // matches this project's established posture toward
                // unparsed data.
                uint32_t offsetType = LoadU32(base, at(offsetBytes + 4));
                uint32_t subIndex = offsetType & 0x7FF;
                uint32_t subType = (offsetType >> 16) & 0xFF;
                uint32_t baseRegister = 0;
                bool validType = true;
                switch (subType)
                {
                    case 0: baseRegister = subIndex + 0x4000; break; // ALU
                    case 1: baseRegister = subIndex + 0x4800; break; // FETCH
                    case 2: baseRegister = subIndex + 0x4900; break; // BOOL
                    case 3: baseRegister = subIndex + 0x4908; break; // LOOP
                    case 4: baseRegister = subIndex + 0x2000; break; // REGISTERS
                    default: validType = false; break;
                }
                if (validType)
                {
                    for (uint32_t i = 0; i < count - 1; i++)
                    {
                        uint32_t value = LoadU32(base, at(offsetBytes + 8 + i * 4));
                        WriteGpuRegister(base, baseRegister + i, value);
                    }
                    if (logFile_)
                    {
                        fprintf(logFile_, "%s-> SET_CONSTANT: subType=%u subIndex=0x%X -> base=0x%X, %u dwords\n",
                            indent, subType, subIndex, baseRegister, count - 1);
                    }
                }
                else if (logFile_)
                {
                    fprintf(logFile_, "%s-> SET_CONSTANT: undefined subType=%u, skipped\n", indent, subType);
                }
            }

            if (opcode == kOpcodeSetConstant2 && count >= 1)
            {
                uint32_t baseRegister = LoadU32(base, at(offsetBytes + 4)) & 0xFFFF;
                for (uint32_t i = 0; i < count - 1; i++)
                {
                    WriteGpuRegister(base, baseRegister + i, LoadU32(base, at(offsetBytes + 8 + i * 4)));
                }
            }

            if (opcode == kOpcodeLoadAluConstant && count == 3)
            {
                // {address, type and index as in SET_CONSTANT, dword count}: the
                // constants come from memory (Finding 206).
                uint32_t address = (LoadU32(base, at(offsetBytes + 4)) & 0x1FFFFFFC) | 0xA0000000u;
                uint32_t offsetType = LoadU32(base, at(offsetBytes + 8));
                uint32_t dwords = LoadU32(base, at(offsetBytes + 12)) & 0xFFF;
                static constexpr uint32_t kBanks[] = { 0x4000, 0x4800, 0x4900, 0x4908, 0x2000 };
                uint32_t bank = (offsetType >> 16) & 0xFF;
                for (uint32_t i = 0; bank < 5 && i < dwords; i++)
                {
                    WriteGpuRegister(base, kBanks[bank] + (offsetType & 0x7FF) + i, LoadU32(base, address + i * 4));
                }
            }

            if (opcode == kOpcodeDrawIndx && count >= 2)
            {
                // A viz query dword comes before the draw initiator.
                ExecuteDraw(base, count - 1, [&](uint32_t i) { return LoadU32(base, at(offsetBytes + 8 + i * 4)); });
            }
            else if (opcode == kOpcodeDrawIndx2 && count >= 1)
            {
                ExecuteDraw(base, count, [&](uint32_t i) { return LoadU32(base, at(offsetBytes + 4 + i * 4)); });
            }

            if (opcode == kOpcodeImLoad && count == 2)
            {
                // {address | shader type, start << 16 | dword count}
                uint32_t addressType = LoadU32(base, at(offsetBytes + 4));
                uint32_t startSize = LoadU32(base, at(offsetBytes + 8));
                uint32_t address = (addressType & 0x1FFFFFFC) | 0xA0000000u;
                LoadShader(addressType & 3, startSize, startSize & 0xFFFF, [&](uint32_t i) { return LoadU32(base, address + i * 4); });
            }
            else if (opcode == kOpcodeImLoadImmediate && count >= 2)
            {
                // {shader type, start << 16 | dword count, microcode...}
                uint32_t startSize = LoadU32(base, at(offsetBytes + 8));
                LoadShader(LoadU32(base, at(offsetBytes + 4)), startSize, count - 2, [&](uint32_t i) { return LoadU32(base, at(offsetBytes + 12 + i * 4)); });
            }

            if (opcode == kOpcodeSwap && GpuRenderer_IsActive())
            {
                uint32_t fetch[6];
                for (uint32_t i = 0; i < 6; i++)
                {
                    fetch[i] = gpuState_.ReadRegister(GpuRegisterState::kVertexFetchConstantBase + i);
                }
                GpuRenderer_Swap(fetch);
            }

            offsetBytes += 4 + payloadBytes;
            packetsParsed++;
            continue;
        }

        // Type 1 (legacy two-register write, not expected on Xenos) or anything else
        // that didn't decode above: stop and dump raw bytes for manual inspection
        // rather than guessing further, matching the project's established posture
        // toward unparsed data (see xdvdfs.cpp's BST padding handling).
        break;
    }

    if (offsetBytes < sizeBytes && offsetBytes == startOffsetBytes && packetsParsed == 0)
    {
        // Nothing new parsed at all -- dump a small raw window so the header format
        // can be checked by hand instead of silently producing an empty trace.
        if (logFile_)
        {
            fprintf(logFile_, "%sRAW (unparsed) at offset %u:", indent, offsetBytes);
            uint32_t dumpBytes = (sizeBytes - offsetBytes < 64) ? (sizeBytes - offsetBytes) : 64;
            for (uint32_t i = 0; i < dumpBytes; i += 4)
            {
                fprintf(logFile_, " %08X", LoadU32(base, at(offsetBytes + i)));
            }
            fprintf(logFile_, "\n");
        }
    }

    if (logFile_)
    {
        fprintf(logFile_, "%s(parsed %u packets, offset %u -> %u)\n", indent, packetsParsed, startOffsetBytes, offsetBytes);
        fflush(logFile_);
    }

    return offsetBytes;
}

// Finding 57: called from the dedicated GPU pump thread (host/main.cpp), on a
// ~1ms cadence, independent of VdSwap. Previously this only ran synchronously
// inside VdSwap on the main CPU thread, which meant the fence it advances here
// could never move while that same thread was stuck in a ring-space wait loop
// (sub_820B4EE8) -- a real, confirmed-live deadlock (Finding 56). Running it
// off a separate thread with its own PPCContext matches real hardware, where
// the GPU retires ring backlog continuously and independently of CPU state.
void GpuCommandTracer::ScanAndTraceFrame(PPCContext& ctx, uint8_t* base)
{
    std::lock_guard<std::recursive_mutex> lock(mutex_);
    EnsureLogOpen();
    frameCounter_++;
    vblankCounter_++;

    // Everything between the last position and CP_RB_WPTR is new. The write
    // pointer is smaller than the last position once the ring has wrapped.
    uint32_t newOffset = lastParsedOffset_;
    if (wptrObserved_ && ringBufferSize_ != 0)
    {
        uint32_t ringMask = ringBufferSize_ - 1;
        uint32_t end = (lastWptrDwords_ * 4) & ringMask;
        if (end < lastParsedOffset_)
        {
            end += ringBufferSize_;
        }
        if (end != lastParsedOffset_)
        {
            if (logFile_) fprintf(logFile_, "--- frame %u (starting offset %u) ---\n", frameCounter_, lastParsedOffset_);
            newOffset = ScanBuffer(ctx, base, ringBufferBase_, lastParsedOffset_, end, 0, ringMask) & ringMask;
            if (logFile_)
            {
                fprintf(logFile_, "--- frame %u done ---\n", frameCounter_);
                fflush(logFile_);
            }
        }
    }

    lastParsedOffset_ = newOffset;

    // Real semantics: the GPU writes its "consumed up to here" read pointer so the CPU
    // knows how much ring space is free. Units are dwords, like CP_RB_WPTR.
    if (rptrWriteBackAddr_ != 0)
    {
        StoreU32(base, rptrWriteBackAddr_, newOffset / 4);
    }
}
