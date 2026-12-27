#include "ppc_config.h"
#include <ppc_context.h>
#include <fmt/core.h>
#include "host_print.h"
#include "xdvdfs.h"
#include "gpu_trace.h"
#include "input.h"
#include "guest_heap.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <mutex>
#include <pthread.h>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

// Protects every piece of shared state below (handle table, critical
// sections, bump allocator) now that ExCreateThread (Task 2) spawns real
// host threads. Single coarse lock -- correctness over throughput at this
// stage; fine-grained locking would introduce lock-ordering bugs this
// project has no way to test for yet.
static std::mutex g_stateMutex;
static thread_local uint32_t g_currentThreadHandle = 0; // this thread's own ExCreateThread handle, 0 if not a guest-spawned thread

// Real per-listener notification queue (XamNotifyCreateListener/XNotifyGetNext),
// confirmed against Xenia's own XNotifyListener (src/xenia/kernel/xnotifylistener.h/.cc):
// a plain FIFO of (id, data) pairs, no cap. g_stateMutex guards this too -- same
// coarse-lock posture as every other piece of shared kernel state in this file.
struct NotifyListener
{
    uint64_t mask;
    std::deque<std::pair<uint32_t, uint32_t>> queue;
};
static std::unordered_map<uint32_t, NotifyListener> g_notifyListeners;
static bool g_notifiedStartup = false; // real Xenia: only the first mask&1 listener, ever, gets the startup push

PPC_FUNC(__imp__KeBugCheck)
{
    HostPrintln("[kernel] KeBugCheck: code=0x{:X} -- halting (real kernel never returns from this)", ctx.r3.u64);
    std::_Exit(3);
}

PPC_FUNC(__imp__HalReturnToFirmware)
{
    HostPrintln("[kernel] HalReturnToFirmware: routine=0x{:X} -- halting (real kernel never returns from this)", ctx.r3.u64);
    std::_Exit(4);
}

PPC_FUNC(__imp__KeGetCurrentProcessType)
{
    ctx.r3.u64 = 1; // PROCTYPE_TITLE
}

PPC_FUNC(__imp__RtlInitAnsiString)
{
    uint32_t destAddr = (uint32_t)ctx.r3.u64;
    uint32_t sourceAddr = (uint32_t)ctx.r4.u64;

    uint16_t length = 0;
    if (sourceAddr != 0)
    {
        while (PPC_LOAD_U8(sourceAddr + length) != 0)
        {
            length++;
        }
    }

    PPC_STORE_U16(destAddr + 0, length);
    PPC_STORE_U16(destAddr + 2, sourceAddr != 0 ? (uint16_t)(length + 1) : (uint16_t)0);
    PPC_STORE_U32(destAddr + 4, sourceAddr);
}

static std::unordered_map<uint32_t, std::unique_ptr<std::recursive_mutex>> g_criticalSections;

static std::recursive_mutex& GetCriticalSection(uint32_t csAddr)
{
    std::lock_guard<std::mutex> lock(g_stateMutex);
    auto& slot = g_criticalSections[csAddr];
    if (!slot)
    {
        slot = std::make_unique<std::recursive_mutex>();
    }
    return *slot;
}

PPC_FUNC(__imp__RtlInitializeCriticalSection)
{
    uint32_t csAddr = (uint32_t)ctx.r3.u64;
    GetCriticalSection(csAddr);
}

PPC_FUNC(__imp__RtlEnterCriticalSection)
{
    uint32_t csAddr = (uint32_t)ctx.r3.u64;
    GetCriticalSection(csAddr).lock();
}

PPC_FUNC(__imp__RtlLeaveCriticalSection)
{
    uint32_t csAddr = (uint32_t)ctx.r3.u64;
    GetCriticalSection(csAddr).unlock();
}

// Real spinlocks (Phase 3I). Kf{Acquire,Release}SpinLock only ever use r3
// (PKSPIN_LOCK) and, on release, r4 (KIRQL to restore) -- confirmed against
// the real NT signature; the generic stub's r5/r6 dump was leftover register
// noise, not real arguments. This project models no interrupt levels, so the
// "old IRQL" KfAcquireSpinLock returns in r3 is a meaningless placeholder --
// mutual exclusion by address is the only real behavior needed here.
static std::unordered_map<uint32_t, std::unique_ptr<std::recursive_mutex>> g_spinLocks;

static std::recursive_mutex& GetSpinLock(uint32_t addr)
{
    std::lock_guard<std::mutex> lock(g_stateMutex);
    auto& slot = g_spinLocks[addr];
    if (!slot)
    {
        slot = std::make_unique<std::recursive_mutex>();
    }
    return *slot;
}

PPC_FUNC(__imp__KfAcquireSpinLock)
{
    uint32_t spinLockAddr = (uint32_t)ctx.r3.u64;
    GetSpinLock(spinLockAddr).lock();
    ctx.r3.u64 = 0; // old IRQL -- not modeled
}

PPC_FUNC(__imp__KfReleaseSpinLock)
{
    uint32_t spinLockAddr = (uint32_t)ctx.r3.u64;
    GetSpinLock(spinLockAddr).unlock();
}

static thread_local uint64_t g_tlsSlots[64] = {};
static int g_tlsNextSlot = 0; // slot *numbering* is shared across threads; slot *values* (g_tlsSlots) are per-thread

PPC_FUNC(__imp__KeTlsAlloc)
{
    std::lock_guard<std::mutex> lock(g_stateMutex);
    if (g_tlsNextSlot >= 64)
    {
        HostPrintln("[kernel] KeTlsAlloc: out of TLS slots (64 max)");
        ctx.r3.u64 = 0xFFFFFFFF; // TLS_OUT_OF_INDEXES
        return;
    }
    ctx.r3.u64 = (uint64_t)g_tlsNextSlot++;
}

PPC_FUNC(__imp__KeTlsSetValue)
{
    uint32_t index = (uint32_t)ctx.r3.u64;
    uint64_t value = ctx.r4.u64;
    if (index < 64)
    {
        g_tlsSlots[index] = value;
    }
    ctx.r3.u64 = 1; // success
}

PPC_FUNC(__imp__XexCheckExecutablePrivilege)
{
    // Always grant -- no privilege-flag parser yet, and this is a personal
    // single-player backup, not a scenario with real DRM/multiplayer stakes.
    // Revisit only if a specific privilege check turns out to gate behavior
    // we actually want disabled.
    ctx.r3.u64 = 1;
}

// Virtual and physical memory are separate, as on the console: physical memory
// is one 512 MB window, shown again at 0xC0000000 (host/main.cpp), and only it
// is visible to the GPU. Both are guarded by g_stateMutex.
constexpr uint32_t kVirtualStart = 0x40000000;
constexpr uint32_t kVirtualEnd = 0x7F000000;
constexpr uint32_t kPhysicalStart = 0xA0000000;
constexpr uint32_t kPhysicalEnd = 0xC0000000;
static GuestHeap g_virtualHeap(kVirtualStart, kVirtualEnd);
static GuestHeap g_physicalHeap(kPhysicalStart, kPhysicalEnd);

// For allocations the host itself cannot do without.
static uint32_t AllocateOrExit(GuestHeap& heap, uint32_t size)
{
    uint32_t address = heap.Allocate(size);
    if (address == 0)
    {
        fprintf(stderr, "[kernel] out of guest memory: %u bytes\n", size);
        std::_Exit(3);
    }
    return address;
}

constexpr uint32_t kMemCommit = 0x1000;
constexpr uint32_t kMemDecommit = 0x4000;
constexpr uint32_t kMemRelease = 0x8000;
constexpr uint32_t kStatusNoMemory = 0xC0000017;
constexpr uint32_t kPageSize = 0x1000;

PPC_FUNC(__imp__NtAllocateVirtualMemory)
{
    uint32_t baseAddressPtr = (uint32_t)ctx.r3.u64;
    uint32_t regionSizePtr = (uint32_t)ctx.r4.u64;
    uint32_t allocationType = (uint32_t)ctx.r5.u64;
    uint32_t regionSize = PPC_LOAD_U32(regionSizePtr);

    // The title's heaps reserve a range first and then commit pages at fixed
    // addresses inside it. That commit must keep the address it asks for:
    // returning a new region instead corrupted the heap's list of uncommitted
    // ranges (Finding 195). All guest memory is already backed, so there is
    // nothing else to do.
    uint32_t requestedBase = PPC_LOAD_U32(baseAddressPtr);
    if (requestedBase >= kVirtualStart && requestedBase < kVirtualEnd && (allocationType & kMemCommit) != 0)
    {
        uint32_t start = requestedBase & ~(kPageSize - 1);
        uint32_t end = (requestedBase + regionSize + (kPageSize - 1)) & ~(kPageSize - 1);
        PPC_STORE_U32(baseAddressPtr, start);
        PPC_STORE_U32(regionSizePtr, end - start);
        ctx.r3.u64 = 0; // STATUS_SUCCESS
        return;
    }

    constexpr uint32_t kAllocGranularity = 0x10000; // 64 KiB, Xbox 360 allocation granularity
    uint32_t alignedSize = (regionSize + (kAllocGranularity - 1)) & ~(kAllocGranularity - 1);

    uint32_t allocatedAddress;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        allocatedAddress = g_virtualHeap.Allocate(alignedSize, kAllocGranularity);
    }
    if (allocatedAddress == 0)
    {
        HostPrintln("[kernel] NtAllocateVirtualMemory: no room for {} bytes", alignedSize);
        ctx.r3.u64 = kStatusNoMemory;
        return;
    }

    PPC_STORE_U32(baseAddressPtr, allocatedAddress);
    PPC_STORE_U32(regionSizePtr, alignedSize);

    HostPrintln("[kernel] NtAllocateVirtualMemory: {} bytes -> 0x{:X}", alignedSize, allocatedAddress);

    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__NtFreeVirtualMemory)
{
    uint32_t baseAddressPtr = (uint32_t)ctx.r3.u64;
    uint32_t regionSizePtr = (uint32_t)ctx.r4.u64;
    uint32_t freeType = (uint32_t)ctx.r5.u64;
    uint32_t address = PPC_LOAD_U32(baseAddressPtr);
    uint32_t regionSize = PPC_LOAD_U32(regionSizePtr);

    // Memory must read as zero when it is committed or allocated again.
    if ((freeType & kMemRelease) != 0)
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        uint32_t size = g_virtualHeap.Free(address);
        std::memset(base + address, 0, size);
        if (size == 0)
        {
            HostPrintln("[kernel] NtFreeVirtualMemory: 0x{:X} is not an allocation", address);
        }
        PPC_STORE_U32(regionSizePtr, size);
    }
    else if (address >= kVirtualStart && address < kVirtualEnd && (freeType & kMemDecommit) != 0 && regionSize != 0)
    {
        uint32_t start = address & ~(kPageSize - 1);
        uint32_t end = (address + regionSize + (kPageSize - 1)) & ~(kPageSize - 1);
        std::memset(base + start, 0, end - start);
        PPC_STORE_U32(baseAddressPtr, start);
        PPC_STORE_U32(regionSizePtr, end - start);
    }

    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

enum class HandleObjectType { Mutant, Event, Generic, Thread, File };

struct HandleObject
{
    HandleObjectType type;
    bool signaled;
    // Finding 71: real NT dispatcher-object semantics -- a Mutant is always
    // auto-reset (single-owner: a successful wait atomically claims ownership,
    // clearing signaled until NtReleaseMutant), and an Event's reset behavior
    // depends on its real EVENT_TYPE (confirmed against skate3recomp's
    // rexglue-sdk, xboxkrnl_threading.cc's NtCreateEvent_entry:
    // Initialize(!event_type, ...) -- event_type==0 is NotificationEvent
    // (manual-reset), nonzero is SynchronizationEvent (auto-reset)). Only
    // meaningful for Event; Mutant's auto-reset is unconditional and doesn't
    // read this field. Defaults false so every other HandleObjectType (and
    // any Event created before this field existed in an aggregate-init call
    // site) behaves exactly as before.
    bool autoReset = false;
};

static std::unordered_map<uint32_t, HandleObject> g_handleTable;
static uint32_t g_nextHandle = 0x1000; // avoid colliding with 0 / 0xFFFFFFFF sentinels
static std::condition_variable g_handleSignalCv;

// Suspend count per thread handle, and the condition variable a suspended thread
// waits on. Only self-suspension (what this title's WMV decoder workers use to
// sleep until they get a job) and CREATE_SUSPENDED block at once; there is no
// portable way to stop another running host thread.
static std::unordered_map<uint32_t, uint32_t> g_suspendCounts;
static std::condition_variable g_resumeCv;

static void WaitWhileSuspended(std::unique_lock<std::mutex>& lock, uint32_t handle)
{
    g_resumeCv.wait(lock, [handle] { return g_suspendCounts[handle] == 0; });
}

// Returns the previous suspend count.
static uint32_t ResumeThread(uint32_t handle)
{
    uint32_t previous;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        uint32_t& count = g_suspendCounts[handle];
        previous = count;
        if (count != 0)
        {
            count--;
        }
    }
    g_resumeCv.notify_all();
    return previous;
}

PPC_FUNC(__imp__NtSuspendThread)
{
    uint32_t handle = (uint32_t)ctx.r3.u64;
    uint32_t previousCountPtr = (uint32_t)ctx.r4.u64;

    std::unique_lock<std::mutex> lock(g_stateMutex);
    if (previousCountPtr != 0)
    {
        PPC_STORE_U32(previousCountPtr, g_suspendCounts[handle]);
    }
    g_suspendCounts[handle]++;
    if (handle == g_currentThreadHandle)
    {
        WaitWhileSuspended(lock, handle);
    }
    else
    {
        HostPrintln("[kernel] NtSuspendThread: thread 0x{:X} suspended by another thread -- not supported, keeps running", handle);
    }
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__NtResumeThread)
{
    uint32_t previousCountPtr = (uint32_t)ctx.r4.u64;
    uint32_t previous = ResumeThread((uint32_t)ctx.r3.u64);
    if (previousCountPtr != 0)
    {
        PPC_STORE_U32(previousCountPtr, previous);
    }
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

// Real per-thread small-data-area/TLS base (Phase 3K). r13 serves a dual
// role on real Xbox 360: it's the classic PowerPC EABI small-data-area base
// (signed 16-bit displacements reach the observed -21984..+20124 range
// around it) AND the base for compiler-emitted declspec(thread) TLS fields
// (confirmed against Xenia's XThread::Create, src/xenia/kernel/xthread.cc --
// real hardware gives every thread its own private KPCR/TLS block, seeded
// from a template, not a single shared address). This project previously
// hardcoded r13 identically for every thread ("same as main thread"), which
// silently collapsed every genuinely per-thread field (e.g. the byte at
// [r13+268] the game reads as its own queue-worker slot index) onto the
// same shared memory -- confirmed live: this is why every worker thread in
// the field4/completion-queue subsystem computed the same slot and waited
// on the same event handle (Finding 15), permanently missing every real
// completion signal.
//
// Fix: give every ExCreateThread'd thread its own private 64 KiB block,
// seeded by copying the current content of the shared small-data window
// (so any boot-time-initialized values other code relies on seeing are
// still visible, matching how real declspec(thread) storage is seeded from
// a template at thread creation) rather than aliasing the same memory.
// r13 points to the middle of the block so the same +/-32 KiB signed
// displacement range used throughout the game's compiled code still
// resolves correctly. [+268] is then overwritten with a real, unique,
// monotonically-increasing per-thread value (not a guess at the exact
// original Xbox 360 numbering scheme, which isn't recoverable from the
// recompiled code alone, but a principled, collision-free choice that
// directly fixes the confirmed bug).
static constexpr uint32_t kTlsBlockSize = 0x10000; // 64 KiB, covers the full observed r13-relative offset range with margin
static constexpr uint32_t kTlsBlockCenter = kTlsBlockSize / 2;
static uint32_t g_nextTlsSlotIndex = 1;

// Real user-mode APC queueing (Phase 3H). Xbox 360 worker threads (e.g. the
// XApiThreadStartup pool thread) block in an alertable NtWaitForSingleObjectEx
// waiting to be handed work via NtQueueApcThread; delivery happens when that
// wait wakes up (see TryDeliverOneApc / NtWaitForSingleObjectEx below), not here.
struct ApcEntry
{
    uint32_t routine;
    uint32_t context;
    uint32_t sysArg1;
    uint32_t sysArg2;
};
static std::unordered_map<uint32_t, std::deque<ApcEntry>> g_apcQueues; // keyed by target thread handle

struct FileHandleState
{
    XdvdfsEntry entry;
    uint64_t position = 0;
};
static std::unordered_map<uint32_t, FileHandleState> g_fileState;

PPC_FUNC(__imp__NtCreateMutant)
{
    uint32_t handleOutPtr = (uint32_t)ctx.r3.u64;
    bool initialOwner = ctx.r5.u64 != 0;

    uint32_t handle;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        handle = g_nextHandle++;
        g_handleTable[handle] = HandleObject{ HandleObjectType::Mutant, !initialOwner };
    }

    PPC_STORE_U32(handleOutPtr, handle);
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__NtCreateEvent)
{
    uint32_t handleOutPtr = (uint32_t)ctx.r3.u64;
    // Finding 71: real signature (confirmed against skate3recomp's rexglue-sdk,
    // xboxkrnl_threading.cc NtCreateEvent_entry) is (handle_ptr, obj_attributes_ptr,
    // event_type, initial_state) -- r5=event_type was never read before; 0 =
    // NotificationEvent (manual-reset), nonzero = SynchronizationEvent (auto-reset).
    bool autoReset = ctx.r5.u64 != 0;
    bool initialState = ctx.r6.u64 != 0;

    uint32_t handle;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        handle = g_nextHandle++;
        g_handleTable[handle] = HandleObject{ HandleObjectType::Event, initialState, autoReset };
    }

    PPC_STORE_U32(handleOutPtr, handle);
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__NtReleaseMutant)
{
    uint32_t handle = (uint32_t)ctx.r3.u64;
    uint32_t previousCountOutPtr = (uint32_t)ctx.r4.u64;

    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        auto it = g_handleTable.find(handle);
        if (it != g_handleTable.end())
        {
            it->second.signaled = true;
        }
    }

    if (previousCountOutPtr != 0)
    {
        PPC_STORE_U32(previousCountOutPtr, 0);
    }

    ctx.r3.u64 = 0;
}

// Real NT alertable-wait semantics (Phase 3G/3H): an alertable wait wakes and
// delivers a queued APC even when the waited-on object never becomes
// signaled -- the wait does NOT get satisfied by APC delivery, it returns
// STATUS_USER_APC early and the caller's own loop re-enters the wait to
// drain further APCs or keep waiting on the object. Confirmed live: the
// XApiThreadStartup worker thread (handle 0x1005) blocks forever in exactly
// this call (alertable=true, object never signaled) while NtQueueApcThread
// later targets it -- without APC-aware wakeup here, the queued APC (which
// is what's supposed to clear the stuck "pending work" counter downstream
// callers busy-poll on) never runs.
static bool TryDeliverOneApc(PPCContext& ctx, uint8_t* base, uint32_t threadHandle)
{
    ApcEntry apc;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        auto it = g_apcQueues.find(threadHandle);
        if (it == g_apcQueues.end() || it->second.empty())
        {
            return false;
        }
        apc = it->second.front();
        it->second.pop_front();
    }

    // Real delivery convention confirmed against Xenia's DeliverAPCs
    // (src/xenia/kernel/xthread.cc): normal_routine(normal_context, arg1,
    // arg2) -- i.e. r3=context, r4=sysArg1, r5=sysArg2. Previously hardcoded
    // r5=0; NtQueueApcThread's real 5th parameter (arg2) is now captured and
    // threaded through instead of silently dropped.
    ctx.r3.u64 = apc.context;
    ctx.r4.u64 = apc.sysArg1;
    ctx.r5.u64 = apc.sysArg2;
    PPC_CALL_INDIRECT_FUNC(apc.routine);
    return true;
}

PPC_FUNC(__imp__NtWaitForSingleObjectEx)
{
    uint32_t handle = (uint32_t)ctx.r3.u64;
    bool alertable = ctx.r5.u64 != 0;
    uint32_t timeoutPtr = (uint32_t)ctx.r6.u64;
    uint32_t selfHandle = g_currentThreadHandle;

    std::unique_lock<std::mutex> lock(g_stateMutex);
    auto it = g_handleTable.find(handle);
    if (it == g_handleTable.end())
    {
        HostPrintln("[kernel] NtWaitForSingleObjectEx: unknown handle 0x{:X}", handle);
        ctx.r3.u64 = 0xC0000008; // STATUS_INVALID_HANDLE
        return;
    }

    auto hasPendingApc = [&] {
        auto apcIt = g_apcQueues.find(selfHandle);
        return apcIt != g_apcQueues.end() && !apcIt->second.empty();
    };
    auto wakePredicate = [&] { return g_handleTable[handle].signaled || (alertable && hasPendingApc()); };

    // Finding 71: real NT dispatcher-object semantics -- a successful wait on a
    // Mutant (always) or an auto-reset Event (SynchronizationEvent) atomically
    // consumes the signal, leaving it non-signaled until explicitly released/
    // re-signaled. This host never did that (every object stayed signaled=true
    // forever once first set), which meant any real producer-consumer loop
    // waiting on a pre-signaled auto-reset event succeeded instantly and looped
    // right back with no actual wait ever happening -- a genuine, confirmed-live
    // busy-spin (millions of calls/sec, 100% host CPU, zero forward progress)
    // found live investigating the w_commonobjectshires.xen loading stall.
    // Manual-reset Events (NotificationEvent) and Generic/Thread/File handles
    // are unaffected -- they're supposed to stay signaled until something
    // explicit resets them.
    // Uses a fresh g_handleTable[handle] lookup rather than the `it` iterator taken
    // above -- condition_variable::wait releases the lock internally while blocked,
    // during which another thread could rehash the map and invalidate `it` (the
    // existing wakePredicate above already follows this same fresh-lookup pattern
    // for the same reason).
    auto consumeSignalOnAcquire = [&] {
        HandleObject& obj = g_handleTable[handle];
        if (obj.type == HandleObjectType::Mutant ||
            (obj.type == HandleObjectType::Event && obj.autoReset))
        {
            obj.signaled = false;
        }
    };

    if (timeoutPtr != 0)
    {
        int64_t timeoutValue = (int64_t)PPC_LOAD_U64(timeoutPtr);
        if (timeoutValue < 0)
        {
            // Same relative-timeout convention established for
            // KeWaitForSingleObject (Phase 2I): negative = relative 100ns ticks.
            auto durationMs = std::chrono::milliseconds(-timeoutValue / 10000);
            bool woke = g_handleSignalCv.wait_for(lock, durationMs, wakePredicate);
            if (alertable && hasPendingApc())
            {
                lock.unlock();
                TryDeliverOneApc(ctx, base, selfHandle);
                ctx.r3.u64 = 0xC0; // STATUS_USER_APC
                return;
            }
            if (woke)
            {
                consumeSignalOnAcquire();
            }
            ctx.r3.u64 = woke ? 0 : 258; // STATUS_SUCCESS or STATUS_TIMEOUT
            return;
        }
        // Positive (absolute time) -- not observed yet, fall through to the
        // unbounded wait rather than guess at handling.
    }

    g_handleSignalCv.wait(lock, wakePredicate);
    if (alertable && hasPendingApc())
    {
        lock.unlock();
        TryDeliverOneApc(ctx, base, selfHandle);
        ctx.r3.u64 = 0xC0; // STATUS_USER_APC
        return;
    }
    consumeSignalOnAcquire();
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

// Real APC queueing (Phase 3H). Full 5-parameter signature confirmed against
// Xenia's real NtQueueApcThread_entry (src/xenia/kernel/xboxkrnl/
// xboxkrnl_threading.cc): r3=target thread handle, r4=ApcRoutine,
// r5=ApcContext, r6=SystemArgument1, r7=SystemArgument2 -- previously only
// read r3-r6 and silently dropped SystemArgument2 (always delivered as 0
// regardless of what the caller actually passed). Real Xbox 360
// NtQueueApcThread is void (no real return value; the r3=0 write below is a
// harmless simplification, not a status real callers rely on). Delivery
// happens in NtWaitForSingleObjectEx above when the target thread's
// alertable wait wakes -- this call only enqueues and wakes any thread
// currently blocked there.
PPC_FUNC(__imp__NtQueueApcThread)
{
    uint32_t targetThreadHandle = (uint32_t)ctx.r3.u64;
    uint32_t apcRoutine = (uint32_t)ctx.r4.u64;
    uint32_t apcContext = (uint32_t)ctx.r5.u64;
    uint32_t sysArg1 = (uint32_t)ctx.r6.u64;
    uint32_t sysArg2 = (uint32_t)ctx.r7.u64;

    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_apcQueues[targetThreadHandle].push_back(ApcEntry{ apcRoutine, apcContext, sysArg1, sysArg2 });
    }
    g_handleSignalCv.notify_all();

    ctx.r3.u64 = 0; // real signature is void; harmless placeholder
}

PPC_FUNC(__imp__NtClose)
{
    uint32_t handle = (uint32_t)ctx.r3.u64;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        g_handleTable.erase(handle);
    }
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__XGetAVPack)
{
    // Real AV-pack enum value not independently confirmed; 0 is a
    // deliberate low-confidence default, not an asserted-correct constant.
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__ExGetXConfigSetting)
{
    uint32_t bufferPtr = (uint32_t)ctx.r5.u64;
    uint32_t bufferSize = (uint32_t)ctx.r6.u64;

    for (uint32_t i = 0; i < bufferSize; i++)
    {
        PPC_STORE_U8(bufferPtr + i, 0);
    }

    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__KeQuerySystemTime)
{
    uint32_t outPtr = (uint32_t)ctx.r3.u64;

    // Windows FILETIME: 100ns ticks since 1601-01-01. Unix epoch (1970-01-01)
    // is 11644473600 seconds after that.
    constexpr uint64_t kFiletimeEpochOffsetSeconds = 11644473600ULL;
    uint64_t unixSeconds = (uint64_t)time(nullptr);
    uint64_t filetime = (unixSeconds + kFiletimeEpochOffsetSeconds) * 10000000ULL;

    PPC_STORE_U64(outPtr, filetime);
}

PPC_FUNC(__imp__KeQueryPerformanceFrequency)
{
    // Finding 75: this must report the REAL frequency __rdtsc() (mftb) actually
    // ticks at on THIS host, not real Xbox 360 hardware's own documented 50MHz --
    // confirmed live, this was a genuine, measurable mismatch (this host's own
    // __rdtsc() is CNTVCT_EL0, confirmed 24,000,000 Hz via CNTFRQ_EL0 on this real
    // Apple Silicon Mac, not 50,000,000). Any real game code computing a wait
    // duration from "elapsed ticks vs this frequency" silently waited far longer
    // than intended wall-clock time -- root cause of a confirmed-live stall
    // (docs/superpowers/specs/phase3-past-loading-screen-investigation.txt,
    // Findings 74-75) well past all prior loading-screen fixes.
    //
    // Queried live via CNTFRQ_EL0 (not hardcoded) since this exact register is
    // what this host's own __rdtsc() (ppc_context.h) reads -- always correct by
    // construction on any AArch64 host, never a second hardcoded guess to drift
    // out of sync with the first.
#if defined(__aarch64__) || defined(_M_ARM64)
    uint64_t freq;
    asm volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    ctx.r3.u64 = freq;
#else
    // x86_64's __rdtsc() is the real RDTSC instruction (CPU-model-specific GHz-
    // range rate, not a fixed architectural constant like CNTFRQ_EL0) -- this
    // host's own target is AArch64 only, so this platform's own equivalent
    // mismatch is flagged, not guessed at, here.
    ctx.r3.u64 = 50000000ULL; // Xbox 360's documented hardware timebase frequency
#endif
}

PPC_FUNC(__imp__KeEnableFpuExceptions)
{
    // No-op -- FPU exception trapping isn't emulated.
}

PPC_FUNC(__imp__RtlNtStatusToDosError)
{
    uint32_t status = (uint32_t)ctx.r3.u64;

    constexpr uint32_t kStatusObjectNameNotFound = 0xC0000034;
    constexpr uint32_t kErrorFileNotFound = 2;
    constexpr uint32_t kErrorGenFailure = 31;

    if (status == kStatusObjectNameNotFound)
    {
        ctx.r3.u64 = kErrorFileNotFound;
    }
    else
    {
        ctx.r3.u64 = kErrorGenFailure;
    }
}

PPC_FUNC(__imp__RtlTimeToTimeFields)
{
    uint32_t inputTimePtr = (uint32_t)ctx.r3.u64;
    uint32_t outputFieldsPtr = (uint32_t)ctx.r4.u64;

    uint64_t filetime = PPC_LOAD_U64(inputTimePtr);

    constexpr uint64_t kFiletimeEpochOffsetSeconds = 11644473600ULL;
    time_t unixSeconds = (time_t)(filetime / 10000000ULL - kFiletimeEpochOffsetSeconds);
    uint32_t milliseconds = (uint32_t)((filetime / 10000ULL) % 1000ULL);

    std::tm tmValue{};
    gmtime_r(&unixSeconds, &tmValue);

    // TIME_FIELDS: Year, Month, Day, Hour, Minute, Second, Milliseconds, Weekday (8x int16)
    PPC_STORE_U16(outputFieldsPtr + 0, (uint16_t)(tmValue.tm_year + 1900));
    PPC_STORE_U16(outputFieldsPtr + 2, (uint16_t)(tmValue.tm_mon + 1));
    PPC_STORE_U16(outputFieldsPtr + 4, (uint16_t)tmValue.tm_mday);
    PPC_STORE_U16(outputFieldsPtr + 6, (uint16_t)tmValue.tm_hour);
    PPC_STORE_U16(outputFieldsPtr + 8, (uint16_t)tmValue.tm_min);
    PPC_STORE_U16(outputFieldsPtr + 10, (uint16_t)tmValue.tm_sec);
    PPC_STORE_U16(outputFieldsPtr + 12, (uint16_t)milliseconds);
    PPC_STORE_U16(outputFieldsPtr + 14, (uint16_t)tmValue.tm_wday);
}

constexpr uint32_t kStatusNoSuchDevice = 0xC000000E;
constexpr uint32_t kStatusInvalidHandle = 0xC0000008;
constexpr uint32_t kStatusObjectNameNotFound = 0xC0000034;

static std::string ReadGuestAnsiString(uint8_t* base, uint32_t objectAttributesPtr)
{
    uint32_t objectNamePtr = PPC_LOAD_U32(objectAttributesPtr + 4);
    uint16_t nameLength = PPC_LOAD_U16(objectNamePtr + 0);
    uint32_t nameBufferPtr = PPC_LOAD_U32(objectNamePtr + 4);
    std::string name;
    for (uint16_t i = 0; i < nameLength; i++)
    {
        name.push_back((char)PPC_LOAD_U8(nameBufferPtr + i));
    }
    return name;
}

static uint32_t OpenGuestFile(const std::string& path, uint32_t& outHandle)
{
    std::string lowerPath = path;
    std::transform(lowerPath.begin(), lowerPath.end(), lowerPath.begin(), [](unsigned char c) { return (char)std::tolower(c); });

    if (lowerPath.rfind("\\device\\", 0) == 0)
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        outHandle = g_nextHandle++;
        g_handleTable[outHandle] = HandleObject{ HandleObjectType::Generic, true };
        return 0; // STATUS_SUCCESS
    }

    if (lowerPath.rfind("d:\\", 0) == 0 || lowerPath.rfind("d:/", 0) == 0)
    {
        std::string subPath = path.substr(3);
        XdvdfsEntry entry;
        if (g_xdvdfsImage.ResolvePath(subPath, entry))
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            outHandle = g_nextHandle++;
            g_handleTable[outHandle] = HandleObject{ HandleObjectType::File, true };
            g_fileState[outHandle] = FileHandleState{ entry, 0 };
            return 0; // STATUS_SUCCESS
        }
        return kStatusObjectNameNotFound;
    }

    return kStatusNoSuchDevice;
}

PPC_FUNC(__imp__NtCreateFile)
{
    uint32_t handleOutPtr = (uint32_t)ctx.r3.u64;
    uint32_t objectAttributesPtr = (uint32_t)ctx.r5.u64;
    uint32_t ioStatusBlockPtr = (uint32_t)ctx.r6.u64;

    std::string path = ReadGuestAnsiString(base, objectAttributesPtr);
    uint32_t handle = 0;
    uint32_t status = OpenGuestFile(path, handle);

    if (handleOutPtr != 0)
    {
        PPC_STORE_U32(handleOutPtr, status == 0 ? handle : 0);
    }
    if (ioStatusBlockPtr != 0)
    {
        PPC_STORE_U32(ioStatusBlockPtr + 0, status);
        PPC_STORE_U32(ioStatusBlockPtr + 4, status == 0 ? 1 : 0); // FILE_OPENED
    }

    HostPrintln("[kernel] NtCreateFile: \"{}\" -> status=0x{:X} handle=0x{:X}", path, status, handle);
    ctx.r3.u64 = status;
}

PPC_FUNC(__imp__NtOpenFile)
{
    uint32_t handleOutPtr = (uint32_t)ctx.r3.u64;
    uint32_t objectAttributesPtr = (uint32_t)ctx.r5.u64;

    std::string path = ReadGuestAnsiString(base, objectAttributesPtr);
    uint32_t handle = 0;
    uint32_t status = OpenGuestFile(path, handle);

    if (handleOutPtr != 0)
    {
        PPC_STORE_U32(handleOutPtr, status == 0 ? handle : 0);
    }

    HostPrintln("[kernel] NtOpenFile: \"{}\" -> status=0x{:X} handle=0x{:X}", path, status, handle);
    ctx.r3.u64 = status;
}

PPC_FUNC(__imp__NtReadFile)
{
    uint32_t handle = (uint32_t)ctx.r3.u64;
    uint32_t eventHandle = (uint32_t)ctx.r4.u64;
    uint32_t apcRoutine = (uint32_t)ctx.r5.u64;
    uint32_t apcContext = (uint32_t)ctx.r6.u64;
    uint32_t ioStatusBlockPtr = (uint32_t)ctx.r7.u64;
    uint32_t bufferPtr = (uint32_t)ctx.r8.u64;
    uint32_t length = (uint32_t)ctx.r9.u64;
    uint32_t byteOffsetPtr = (uint32_t)ctx.r10.u64;

    uint64_t offset = 0;
    uint32_t bytesToRead = 0;
    bool validHandle = true;

    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        auto it = g_fileState.find(handle);
        if (it == g_fileState.end())
        {
            validHandle = false;
        }
        else
        {
            FileHandleState& state = it->second;
            offset = (byteOffsetPtr != 0) ? PPC_LOAD_U64(byteOffsetPtr) : state.position;

            if (offset < state.entry.fileSize)
            {
                uint64_t remaining = state.entry.fileSize - offset;
                bytesToRead = (uint32_t)(remaining < length ? remaining : length);
            }

            if (bytesToRead > 0)
            {
                g_xdvdfsImage.ReadBytes(state.entry, offset, bytesToRead, base + bufferPtr);
            }
            state.position = offset + bytesToRead;
        }
    }

    if (!validHandle)
    {
        HostPrintln("[kernel] NtReadFile: unknown handle 0x{:X}", handle);
        if (ioStatusBlockPtr != 0)
        {
            PPC_STORE_U32(ioStatusBlockPtr + 0, kStatusInvalidHandle);
            PPC_STORE_U32(ioStatusBlockPtr + 4, 0);
        }
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }

    if (ioStatusBlockPtr != 0)
    {
        PPC_STORE_U32(ioStatusBlockPtr + 0, 0); // STATUS_SUCCESS
        PPC_STORE_U32(ioStatusBlockPtr + 4, bytesToRead);
    }

    HostPrintln("[kernel] NtReadFile: handle=0x{:X} offset={} requested={} read={} buffer=0x{:X}", handle, offset, length, bytesToRead, bufferPtr);

    // Real NT I/O completion APC (distinct from the user-mode APC queueing in
    // NtQueueApcThread, Phase 3H). Cross-referenced against Xenia's real
    // NtReadFile_entry (src/xenia/kernel/xboxkrnl/xboxkrnl_io.cc) -- confirms
    // every detail independently derived this investigation: parameter order
    // (handle, event, apcRoutine, apcContext, ioStatusBlock, buffer, length,
    // byteOffset), the ApcRoutine low-bit flag ("Low bit probably means do
    // not queue to IO ports" per Xenia's own comment) masked off with & ~1
    // before use, and the completion callback's real 3-arg convention
    // (context, sysArg1=IoStatusBlock, 0) -- matches TryDeliverOneApc's
    // existing calling convention exactly. Two real gaps Xenia's
    // implementation has that this one initially didn't: it requires
    // apcContext != 0 (not just apcRoutine != 0) before queuing, and it also
    // signals the caller's event handle (r4), independent of the APC.
    if ((apcRoutine & ~1u) != 0 && apcContext != 0)
    {
        uint32_t realApcRoutine = apcRoutine & ~1u;
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            g_apcQueues[g_currentThreadHandle].push_back(ApcEntry{ realApcRoutine, apcContext, ioStatusBlockPtr, 0 });
        }
        g_handleSignalCv.notify_all();
    }

    if (eventHandle != 0)
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        auto eventIt = g_handleTable.find(eventHandle);
        if (eventIt != g_handleTable.end())
        {
            eventIt->second.signaled = true;
        }
        g_handleSignalCv.notify_all();
    }

    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

// Real, observed FILE_INFORMATION_CLASS values (standard NT enum, confirmed via a live
// capture during Phase 3B): 0xE = FilePositionInformation (8-byte LARGE_INTEGER
// CurrentByteOffset), 0x22 = FileNetworkOpenInformation (56-byte struct: 4x LARGE_INTEGER
// timestamps we don't track [zeroed, no evidence anything reads them], AllocationSize,
// EndOfFile [the real file size], FileAttributes). Any other class: no evidence yet,
// not guessed at.
constexpr uint32_t kFilePositionInformation = 0xE;
constexpr uint32_t kFileNetworkOpenInformation = 0x22;

PPC_FUNC(__imp__NtQueryInformationFile)
{
    uint32_t handle = (uint32_t)ctx.r3.u64;
    uint32_t ioStatusBlockPtr = (uint32_t)ctx.r4.u64;
    uint32_t fileInformationPtr = (uint32_t)ctx.r5.u64;
    uint32_t infoClass = (uint32_t)ctx.r7.u64;

    std::lock_guard<std::mutex> lock(g_stateMutex);
    auto it = g_fileState.find(handle);
    if (it == g_fileState.end())
    {
        HostPrintln("[kernel] NtQueryInformationFile: unknown handle 0x{:X} class=0x{:X}", handle, infoClass);
        if (ioStatusBlockPtr != 0)
        {
            PPC_STORE_U32(ioStatusBlockPtr + 0, kStatusInvalidHandle);
            PPC_STORE_U32(ioStatusBlockPtr + 4, 0);
        }
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }

    FileHandleState& state = it->second;
    uint32_t written = 0;

    if (infoClass == kFilePositionInformation)
    {
        PPC_STORE_U64(fileInformationPtr, state.position);
        written = 8;
    }
    else if (infoClass == kFileNetworkOpenInformation)
    {
        PPC_STORE_U64(fileInformationPtr + 0, 0);  // CreationTime -- no evidence anything reads it
        PPC_STORE_U64(fileInformationPtr + 8, 0);  // LastAccessTime
        PPC_STORE_U64(fileInformationPtr + 16, 0); // LastWriteTime
        PPC_STORE_U64(fileInformationPtr + 24, 0); // ChangeTime
        PPC_STORE_U64(fileInformationPtr + 32, state.entry.fileSize); // AllocationSize
        PPC_STORE_U64(fileInformationPtr + 40, state.entry.fileSize); // EndOfFile
        PPC_STORE_U32(fileInformationPtr + 48, 0x20); // FileAttributes: FILE_ATTRIBUTE_ARCHIVE
        written = 56;
    }
    else
    {
        HostPrintln("[kernel] NtQueryInformationFile: handle=0x{:X} unhandled class=0x{:X}", handle, infoClass);
        if (ioStatusBlockPtr != 0)
        {
            PPC_STORE_U32(ioStatusBlockPtr + 0, kStatusNoSuchDevice);
            PPC_STORE_U32(ioStatusBlockPtr + 4, 0);
        }
        ctx.r3.u64 = kStatusNoSuchDevice;
        return;
    }

    if (ioStatusBlockPtr != 0)
    {
        PPC_STORE_U32(ioStatusBlockPtr + 0, 0); // STATUS_SUCCESS
        PPC_STORE_U32(ioStatusBlockPtr + 4, written);
    }

    HostPrintln("[kernel] NtQueryInformationFile: handle=0x{:X} class=0x{:X} -> {} bytes", handle, infoClass, written);
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__NtSetInformationFile)
{
    uint32_t handle = (uint32_t)ctx.r3.u64;
    uint32_t ioStatusBlockPtr = (uint32_t)ctx.r4.u64;
    uint32_t fileInformationPtr = (uint32_t)ctx.r5.u64;
    uint32_t infoClass = (uint32_t)ctx.r7.u64;

    std::lock_guard<std::mutex> lock(g_stateMutex);
    auto it = g_fileState.find(handle);
    if (it == g_fileState.end())
    {
        HostPrintln("[kernel] NtSetInformationFile: unknown handle 0x{:X} class=0x{:X}", handle, infoClass);
        if (ioStatusBlockPtr != 0)
        {
            PPC_STORE_U32(ioStatusBlockPtr + 0, kStatusInvalidHandle);
            PPC_STORE_U32(ioStatusBlockPtr + 4, 0);
        }
        ctx.r3.u64 = kStatusInvalidHandle;
        return;
    }

    FileHandleState& state = it->second;

    if (infoClass == kFilePositionInformation)
    {
        state.position = PPC_LOAD_U64(fileInformationPtr);
    }
    else
    {
        HostPrintln("[kernel] NtSetInformationFile: handle=0x{:X} unhandled class=0x{:X}", handle, infoClass);
        if (ioStatusBlockPtr != 0)
        {
            PPC_STORE_U32(ioStatusBlockPtr + 0, kStatusNoSuchDevice);
            PPC_STORE_U32(ioStatusBlockPtr + 4, 0);
        }
        ctx.r3.u64 = kStatusNoSuchDevice;
        return;
    }

    if (ioStatusBlockPtr != 0)
    {
        PPC_STORE_U32(ioStatusBlockPtr + 0, 0); // STATUS_SUCCESS
        PPC_STORE_U32(ioStatusBlockPtr + 4, 0);
    }

    HostPrintln("[kernel] NtSetInformationFile: handle=0x{:X} class=0x{:X} position={}", handle, infoClass, state.position);
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__NtWriteFile)
{
    ctx.r3.u64 = kStatusInvalidHandle;
}

PPC_FUNC(__imp__NtDeviceIoControlFile)
{
    ctx.r3.u64 = kStatusInvalidHandle;
}

PPC_FUNC(__imp__MmQueryStatistics)
{
    // Caller pre-fills Length for validation (standard NT convention;
    // observed value 0x68). No confirmed full MM_STATISTICS field layout,
    // so we acknowledge success without writing detailed statistics --
    // same conservative posture as the critical-section implementation in
    // Phase 2B. Revisit only if a future run's evidence shows the game
    // reading and acting on specific garbage field values.
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__MmAllocatePhysicalMemoryEx)
{
    // Real signature (Xenia's MmAllocatePhysicalMemoryEx_entry, xboxkrnl_memory.cc):
    // (flags, region_size, protect, min_addr_range, max_addr_range, alignment).
    // r4 really is the size: the title's very first call requests ~400 MB
    // (0x19000000) up front and runs its OWN internal heap inside that region
    // (audio streaming buffers, GPU ring buffer at base+~0x19000000-top, per-frame
    // command buffers -- all of it). The old stub capped every allocation at
    // 64 KiB on the assumption that size was stale register content, which left
    // the game's heap overlapping every later host-side allocation -- the true
    // root cause of the Finding 45/51 memory-corruption class (a 9.4 MB audio
    // stream landing on top of the GPU fence block, among others). Honor the
    // real size; the 4 GiB anonymous guest arena makes the pages lazy and free.
    uint32_t requestedSize = (uint32_t)ctx.r4.u64;
    uint32_t alignment = (uint32_t)ctx.r8.u64;
    constexpr uint32_t kMinGranularity = 0x10000;

    uint32_t alignedSize = (requestedSize + 0xFFFFu) & ~0xFFFFu;
    if (alignedSize < kMinGranularity || alignedSize > 0x20000000u)
    {
        // Zero/absurd sizes (beyond the real console's 512 MB) fall back to the
        // old fixed granularity rather than exhausting the guest arena.
        alignedSize = kMinGranularity;
    }

    uint32_t allocatedAddress;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        bool validAlignment = alignment > kPageSize && (alignment & (alignment - 1)) == 0;
        allocatedAddress = g_physicalHeap.Allocate(alignedSize, validAlignment ? alignment : kPageSize);
    }

    HostPrintln("[kernel] MmAllocatePhysicalMemoryEx: flags=0x{:X} size=0x{:X} protect=0x{:X} align=0x{:X} -> {} bytes at 0x{:X}",
        (uint32_t)ctx.r3.u64, requestedSize, (uint32_t)ctx.r5.u64, alignment, alignedSize, allocatedAddress);

    ctx.r3.u64 = allocatedAddress; // Mm* functions return the address directly (0 on failure), not a status code
}

PPC_FUNC(__imp__MmFreePhysicalMemory)
{
    uint32_t address = ctx.r4.u32;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    uint32_t size = g_physicalHeap.Free(address);
    std::memset(base + address, 0, size);
    if (size == 0)
    {
        HostPrintln("[kernel] MmFreePhysicalMemory: 0x{:X} is not an allocation", address);
    }
}

PPC_FUNC(__imp__KeDelayExecutionThread)
{
    // Finding 77: this used to return immediately without sleeping, on the
    // reasoning that "nothing else runs concurrently to change state while
    // we'd otherwise wait" (Phase 2C). That premise is stale -- this project
    // has real concurrent threads now (the GPU pump thread, real
    // ExCreateThread'd worker threads), and a tight caller loop (confirmed
    // live, Finding 76/77: sub_82451408's own real "wait for a ratio" loop,
    // which calls this indirectly on every pass with zero real yield in
    // between) genuinely starves them of any scheduling opportunity at all
    // on a host with limited real parallelism -- confirmed via a live A/B:
    // adding an unrelated, incidental real syscall (a temporary diagnostic
    // printf) let that exact wait progress much further, while the
    // unmodified no-op build stayed stuck at the identical point even after
    // 300 real seconds.
    //
    // Real NT signature: KeDelayExecutionThread(KPROCESSOR_MODE WaitMode,
    // BOOLEAN Alertable, PLARGE_INTEGER Interval) -- r3=WaitMode,
    // r4=Alertable, r5=&Interval (signed 64-bit, 100ns units, negative =
    // relative). Interval is read and honored, but capped tightly (matching
    // Finding 71/76's own established "bound a real wait, never let one
    // call burn meaningful watchdog budget" philosophy) -- the fix this
    // project actually needs is a real scheduling yield happening at all,
    // not honoring an arbitrarily long real requested duration literally.
    constexpr auto kMaxSleep = std::chrono::milliseconds(1);
    auto sleepDuration = std::chrono::nanoseconds(kMaxSleep);
    uint32_t intervalPtr = static_cast<uint32_t>(ctx.r5.u64);
    if (intervalPtr != 0)
    {
        int64_t interval = static_cast<int64_t>(PPC_LOAD_U64(intervalPtr));
        if (interval < 0)
        {
            auto requested = std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::duration<int64_t, std::ratio<1, 10000000>>(-interval));
            sleepDuration = std::min(requested, sleepDuration);
        }
    }
    std::this_thread::sleep_for(sleepDuration);
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__KeTlsGetValue)
{
    uint32_t index = (uint32_t)ctx.r3.u64;
    ctx.r3.u64 = (index < 64) ? g_tlsSlots[index] : 0;
}

constexpr uint32_t kErrorDeviceNotConnected = 0x48F;

// Writes an XINPUT_GAMEPAD (12 bytes).
static void StoreGamepad(uint8_t* base, uint32_t address, const GamepadState& state)
{
    PPC_STORE_U16(address, state.buttons);
    PPC_STORE_U8(address + 2, state.leftTrigger);
    PPC_STORE_U8(address + 3, state.rightTrigger);
    PPC_STORE_U16(address + 4, (uint16_t)state.leftX);
    PPC_STORE_U16(address + 6, (uint16_t)state.leftY);
    PPC_STORE_U16(address + 8, (uint16_t)state.rightX);
    PPC_STORE_U16(address + 10, (uint16_t)state.rightY);
}

// The user index is 0-3, or 0xFF (with flags in the upper bits) for any user.
static uint32_t InputPlayer(uint32_t userIndex)
{
    return (userIndex & 0xFF) == 0xFF ? 0 : userIndex;
}

// (user index, flags, XINPUT_CAPABILITIES*)
PPC_FUNC(__imp__XamInputGetCapabilities)
{
    GamepadState state;
    uint32_t address = ctx.r5.u32;
    if (!Input_GetState(InputPlayer(ctx.r3.u32), state))
    {
        ctx.r3.u64 = kErrorDeviceNotConnected;
        return;
    }
    if (address != 0)
    {
        // Every button and the full range of every axis are present.
        GamepadState all;
        all.buttons = 0xF3FF;
        all.leftTrigger = all.rightTrigger = 0xFF;
        all.leftX = all.leftY = all.rightX = all.rightY = -1;
        PPC_STORE_U8(address, 1);      // XINPUT_DEVTYPE_GAMEPAD
        PPC_STORE_U8(address + 1, 1);  // XINPUT_DEVSUBTYPE_GAMEPAD
        PPC_STORE_U16(address + 2, 0);
        StoreGamepad(base, address + 4, all);
        PPC_STORE_U32(address + 16, 0); // no vibration motors
    }
    ctx.r3.u64 = 0;
}

// (user index, flags, XINPUT_STATE*)
PPC_FUNC(__imp__XamInputGetState)
{
    GamepadState state;
    uint32_t address = ctx.r5.u32;
    if (!Input_GetState(InputPlayer(ctx.r3.u32), state))
    {
        ctx.r3.u64 = kErrorDeviceNotConnected;
        return;
    }
    if (address != 0)
    {
        // The packet number only has to differ when the state does.
        static std::atomic<uint32_t> packet{0};
        PPC_STORE_U32(address, ++packet);
        StoreGamepad(base, address + 4, state);
    }
    ctx.r3.u64 = 0;
}

// Finding 69 (handle validation/output-pointer contract) + Finding 73 (the real
// startup-notification producer) reconciled: Finding 69 established the real
// (handle, match_id, id_ptr, param_ptr) -> BOOL contract and validated the handle
// against the real handle table, but had no real producer yet -- "this project
// has no code anywhere that enqueues a real notification into a listener yet."
// Finding 73 supplies exactly that producer, confirmed against real Xenia source
// (src/xenia/kernel/kernel_state.cc, RegisterNotifyListener): the first-ever
// listener whose mask has bit 0 set gets 8 real startup notifications queued
// once -- confirmed real retail titles (e.g. Resident Evil 5) depend on receiving
// them. One ungated block: all 8 fire together, or none do.
PPC_FUNC(__imp__XamNotifyCreateListener)
{
    std::lock_guard<std::mutex> lock(g_stateMutex);
    uint32_t handle = g_nextHandle++;
    g_handleTable[handle] = HandleObject{ HandleObjectType::Generic, false };

    uint64_t mask = ctx.r3.u64;
    g_notifyListeners[handle] = NotifyListener{ mask, {} };

    if (!g_notifiedStartup && (mask & 0x1) != 0)
    {
        g_notifiedStartup = true;
        auto& queue = g_notifyListeners[handle].queue;
        queue.push_back({ 0x00000009, 1 }); // XN_SYS_UI on
        queue.push_back({ 0x00000009, 0 }); // XN_SYS_UI off
        queue.push_back({ 0x0000000A, 1 }); // XN_SYS_SIGNINCHANGED
        queue.push_back({ 0x0000000A, 1 }); // XN_SYS_SIGNINCHANGED
        queue.push_back({ 0x00000012, 0 }); // XN_SYS_INPUTDEVICESCHANGED
        queue.push_back({ 0x00000012, 0 }); // XN_SYS_INPUTDEVICESCHANGED
        queue.push_back({ 0x00000013, 0 }); // XN_SYS_INPUTDEVICECONFIGCHANGED
        queue.push_back({ 0x00000013, 0 }); // XN_SYS_INPUTDEVICECONFIGCHANGED
    }

    ctx.r3.u64 = handle;
}

// Finding 69: real contract (confirmed against skate3recomp's rexglue-sdk,
// src/kernel/xam/xam_notify.cpp -- itself Xenia's real XNotifyGetNext) is
// (handle, match_id, id_ptr, param_ptr) -> BOOL, dequeuing one notification
// from the listener object created by XamNotifyCreateListener above. Real
// Xenia semantics (XNotifyListener::DequeueNotification, both overloads):
// match_id==0 dequeues the oldest queued notification (FIFO); a nonzero
// match_id does a linear scan for the first queued entry with that exact id
// and dequeues only that one.
PPC_FUNC(__imp__XNotifyGetNext)
{
    uint32_t handle = (uint32_t)ctx.r3.u64;
    uint32_t matchId = (uint32_t)ctx.r4.u64;
    uint32_t idPtr = (uint32_t)ctx.r5.u64;
    uint32_t paramPtr = (uint32_t)ctx.r6.u64;

    if (paramPtr != 0)
    {
        PPC_STORE_U32(paramPtr, 0);
    }

    if (idPtr == 0)
    {
        ctx.r3.u64 = 0;
        return;
    }
    PPC_STORE_U32(idPtr, 0);

    std::lock_guard<std::mutex> lock(g_stateMutex);
    auto it = g_handleTable.find(handle);
    if (it == g_handleTable.end())
    {
        ctx.r3.u64 = 0; // unrecognized handle -- real XNotifyGetNext returns 0 here too
        return;
    }

    auto listenerIt = g_notifyListeners.find(handle);
    if (listenerIt == g_notifyListeners.end())
    {
        ctx.r3.u64 = 0;
        return;
    }

    auto& queue = listenerIt->second.queue;
    bool dequeued = false;
    uint32_t id = 0;
    uint32_t data = 0;

    if (matchId != 0)
    {
        for (auto queueIt = queue.begin(); queueIt != queue.end(); ++queueIt)
        {
            if (queueIt->first == matchId)
            {
                id = matchId;
                data = queueIt->second;
                queue.erase(queueIt);
                dequeued = true;
                break;
            }
        }
    }
    else if (!queue.empty())
    {
        id = queue.front().first;
        data = queue.front().second;
        queue.pop_front();
        dequeued = true;
    }

    if (dequeued)
    {
        PPC_STORE_U32(idPtr, id);
        if (paramPtr != 0)
        {
            PPC_STORE_U32(paramPtr, data);
        }
    }
    ctx.r3.u64 = dequeued ? 1 : 0;
}

PPC_FUNC(__imp__KeRaiseIrqlToDpcLevel)
{
    ctx.r3.u64 = 0; // old IRQL; no real interrupt masking under single-execution-context
}

PPC_FUNC(__imp__KfLowerIrql)
{
    // No-op -- argument (new IRQL) ignored, no real IRQL state tracked.
}

PPC_FUNC(__imp__KeAcquireSpinLockAtRaisedIrql)
{
    // No-op -- nothing can ever contend under single-execution-context, same
    // reasoning as critical sections (Phase 2B).
}

PPC_FUNC(__imp__KeReleaseSpinLockFromRaisedIrql)
{
    // No-op.
}

constexpr uint32_t kFakeObjectTag = 0xDEAD0000;

PPC_FUNC(__imp__ObReferenceObjectByHandle)
{
    uint32_t objectOutPtr = (uint32_t)ctx.r5.u64;

    // Nothing dereferences the object; it only comes back as the argument of
    // KeSetBasePriorityThread/KeResumeThread/ObDereferenceObject. Carry the
    // handle in it so KeResumeThread knows which thread it means.
    uint32_t object = kFakeObjectTag | ((uint32_t)ctx.r3.u64 & 0xFFFF);

    if (objectOutPtr != 0)
    {
        PPC_STORE_U32(objectOutPtr, object);
    }

    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__ObDereferenceObject)
{
    // No-op -- no real reference counting exists.
}

PPC_FUNC(__imp__KeSetBasePriorityThread)
{
    // No-op -- no real thread scheduling exists.
}

PPC_FUNC(__imp__KeResumeThread)
{
    uint32_t object = (uint32_t)ctx.r3.u64;
    bool isThread = (object & 0xFFFF0000) == kFakeObjectTag;
    ctx.r3.u64 = isThread ? ResumeThread(object & 0xFFFF) : 0; // previous suspend count
}

PPC_FUNC(__imp__ExRegisterTitleTerminateNotification)
{
    // No-op -- no evidence the registered notification needs to fire.
}

PPC_FUNC(__imp__XAudioRegisterRenderDriverClient)
{
    // No real audio driver semantics -- just unblocks the boot sequence.
    // Real audio is its own future phase.
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

static uint32_t g_nextThreadId = 1;

PPC_FUNC(__imp__ExCreateThread)
{
    uint32_t handleOutPtr = (uint32_t)ctx.r3.u64;
    uint32_t threadIdOutPtr = (uint32_t)ctx.r5.u64;
    uint32_t xApiThreadStartup = (uint32_t)ctx.r6.u64;
    uint32_t startAddress = (uint32_t)ctx.r7.u64;
    uint64_t startContext = ctx.r8.u64;
    bool createSuspended = (ctx.r9.u64 & 1) != 0;

    constexpr uint32_t kStackSize = 0x40000; // 256 KiB
    uint32_t entryAddress = (xApiThreadStartup != 0) ? xApiThreadStartup : startAddress;

    uint32_t stackBase;
    uint32_t handle;
    uint32_t threadId;
    uint32_t tlsBlockBase;
    uint32_t tlsSlotIndex;
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        stackBase = AllocateOrExit(g_virtualHeap, kStackSize);

        tlsBlockBase = AllocateOrExit(g_virtualHeap, kTlsBlockSize);

        handle = g_nextHandle++;
        g_handleTable[handle] = HandleObject{ HandleObjectType::Thread, false };
        g_suspendCounts[handle] = createSuspended ? 1 : 0;

        threadId = g_nextThreadId++;
        // Wrapped to [1,5]: the field4/completion-queue subsystem (Finding
        // 15) sizes its per-slot event-handle table for exactly 5 workers.
        // An unwrapped monotonic index handed a 6th XApiThreadStartup
        // thread (a separately-purposed worker, not one of the 5) slot 6 --
        // out of that table's bounds, reading an unset handle and busy-
        // spinning at full CPU on STATUS_INVALID_HANDLE (Finding 17) instead
        // of the pre-fix behavior of just blocking forever. Wrapping is a
        // pragmatic, collision-tolerant choice, not a recovered original
        // numbering scheme -- real Xbox 360 semantics for this field aren't
        // recoverable from the recompiled code alone.
        tlsSlotIndex = ((g_nextTlsSlotIndex++ - 1) % 5) + 1;
    }

    // Seed the new thread's private small-data/TLS block from the current
    // content of the shared window every thread used to alias (see the
    // g_nextTlsSlotIndex comment above) -- this preserves visibility of any
    // boot-time-initialized values other code expects to see via r13, matching
    // how real declspec(thread) storage is seeded from a template rather than
    // starting zeroed.
    std::memcpy(base + tlsBlockBase, base + (0x82670000 - kTlsBlockCenter), kTlsBlockSize);
    // Overwrite the one confirmed genuinely-per-thread field (Finding 15):
    // the queue-worker slot index at [r13+268].
    PPC_STORE_U8(tlsBlockBase + kTlsBlockCenter + 268, (uint8_t)tlsSlotIndex);

    HostPrintln("[kernel] ExCreateThread: entry=0x{:X} (via {}) stack=0x{:X}..0x{:X} handle=0x{:X} tlsSlot={}",
        entryAddress, xApiThreadStartup != 0 ? "XApiThreadStartup" : "StartAddress directly",
        stackBase, stackBase + kStackSize, handle, tlsSlotIndex);

    // XApiThreadStartup's calling convention (confirmed by reading its generated
    // code, sub_820ABCE8 in private/ppc/ppc_recomp.2.cpp): r3=StartAddress,
    // r4=StartContext -- it saves r3 into a non-volatile register, later moves
    // it into ctr, and does an indirect call (bctrl) passing StartContext (from
    // r4) in r3. Calling StartAddress directly (no trampoline) uses the plain
    // thread-entry convention instead: r3=StartContext only.
    bool viaTrampoline = xApiThreadStartup != 0;
    uint32_t tlsBase = tlsBlockBase + kTlsBlockCenter;
    std::thread hostThread([entryAddress, stackBase, kStackSize, startContext, startAddress, viaTrampoline, base, handle, tlsBase]()
    {
        g_currentThreadHandle = handle;
        {
            std::unique_lock<std::mutex> lock(g_stateMutex);
            WaitWhileSuspended(lock, handle);
        }

        PPCContext threadCtx{};
        threadCtx.r1.u64 = stackBase + kStackSize - 0x10;
        threadCtx.r13.u64 = tlsBase; // per-thread small-data/TLS base (Phase 3K, Finding 15 fix)
        if (viaTrampoline)
        {
            threadCtx.r3.u64 = startAddress;
            threadCtx.r4.u64 = startContext;
        }
        else
        {
            threadCtx.r3.u64 = startContext;
        }

        (PPC_LOOKUP_FUNC(base, entryAddress))(threadCtx, base);

        // Direct-entry threads (no XApiThreadStartup trampoline) return here
        // normally without ever calling ExTerminateThread -- mark completion
        // ourselves. Harmless no-op if ExTerminateThread already did it
        // (trampoline path, which never reaches this line since
        // ExTerminateThread calls pthread_exit).
        {
            std::lock_guard<std::mutex> lock(g_stateMutex);
            auto it = g_handleTable.find(handle);
            if (it != g_handleTable.end())
            {
                it->second.signaled = true;
            }
        }
        g_handleSignalCv.notify_all();
    });
    hostThread.detach(); // never joined -- storing a live std::thread in a
                          // long-lived container would call std::terminate()
                          // at process exit if still running

    if (handleOutPtr != 0)
    {
        PPC_STORE_U32(handleOutPtr, handle);
    }
    if (threadIdOutPtr != 0)
    {
        PPC_STORE_U32(threadIdOutPtr, threadId);
    }

    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

// Kernel dispatcher objects live in guest memory and are waited on by address:
// type byte at +0, signal state at +4 (Finding 199). They share g_stateMutex
// and g_handleSignalCv with the handle-based objects.
enum : uint8_t
{
    kDispatcherSynchronizationEvent = 1, // auto-reset
    kDispatcherSemaphore = 5,
};

// Both need g_stateMutex held.
static bool IsDispatcherSignaled(uint8_t* base, uint32_t object)
{
    if ((object & 0xFFFF0000u) == kFakeObjectTag)
    {
        // Came from ObReferenceObjectByHandle.
        auto it = g_handleTable.find(object & 0xFFFF);
        return it == g_handleTable.end() || it->second.signaled;
    }
    return (int32_t)PPC_LOAD_U32(object + 4) > 0;
}

static void AcquireDispatcher(uint8_t* base, uint32_t object)
{
    if ((object & 0xFFFF0000u) == kFakeObjectTag)
    {
        return;
    }
    switch (PPC_LOAD_U8(object))
    {
        case kDispatcherSynchronizationEvent:
            PPC_STORE_U32(object + 4, 0);
            break;
        case kDispatcherSemaphore:
            PPC_STORE_U32(object + 4, PPC_LOAD_U32(object + 4) - 1);
            break;
        default:
            break; // notification events and threads stay signaled
    }
}

// Returns false on timeout. Negative timeouts are relative, in 100 ns units;
// absolute ones have not been observed and wait without a limit.
template<typename Predicate>
static bool WaitForDispatcher(std::unique_lock<std::mutex>& lock, uint8_t* base, uint32_t timeoutPtr, Predicate ready)
{
    if (timeoutPtr != 0)
    {
        int64_t timeout = (int64_t)PPC_LOAD_U64(timeoutPtr);
        if (timeout <= 0)
        {
            return g_handleSignalCv.wait_for(lock, std::chrono::microseconds(-timeout / 10), ready);
        }
    }
    g_handleSignalCv.wait(lock, ready);
    return true;
}

PPC_FUNC(__imp__KeWaitForSingleObject)
{
    uint32_t object = ctx.r3.u32;
    std::unique_lock<std::mutex> lock(g_stateMutex);
    if (!WaitForDispatcher(lock, base, ctx.r7.u32, [&] { return IsDispatcherSignaled(base, object); }))
    {
        ctx.r3.u64 = 258; // STATUS_TIMEOUT
        return;
    }
    AcquireDispatcher(base, object);
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__KeWaitForMultipleObjects)
{
    uint32_t count = ctx.r3.u32;
    uint32_t objects = ctx.r4.u32;
    bool waitAny = ctx.r5.u32 != 0;
    uint32_t satisfied = 0;

    std::unique_lock<std::mutex> lock(g_stateMutex);
    bool woke = WaitForDispatcher(lock, base, ctx.r9.u32, [&]
    {
        for (uint32_t i = 0; i < count; i++)
        {
            bool signaled = IsDispatcherSignaled(base, PPC_LOAD_U32(objects + i * 4));
            if (signaled && waitAny)
            {
                satisfied = i;
                return true;
            }
            if (!signaled && !waitAny)
            {
                return false;
            }
        }
        return !waitAny;
    });
    if (!woke)
    {
        ctx.r3.u64 = 258; // STATUS_TIMEOUT
        return;
    }
    for (uint32_t i = 0; i < count; i++)
    {
        if (!waitAny || i == satisfied)
        {
            AcquireDispatcher(base, PPC_LOAD_U32(objects + i * 4));
        }
    }
    ctx.r3.u64 = satisfied; // STATUS_WAIT_0 + index
}

PPC_FUNC(__imp__KeSetEvent)
{
    uint32_t object = ctx.r3.u32;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    ctx.r3.u64 = PPC_LOAD_U32(object + 4);
    PPC_STORE_U32(object + 4, 1);
    g_handleSignalCv.notify_all();
}

PPC_FUNC(__imp__KeResetEvent)
{
    uint32_t object = ctx.r3.u32;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    ctx.r3.u64 = PPC_LOAD_U32(object + 4);
    PPC_STORE_U32(object + 4, 0);
}

PPC_FUNC(__imp__KeInitializeSemaphore)
{
    uint32_t object = ctx.r3.u32;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    PPC_STORE_U8(object, kDispatcherSemaphore);
    PPC_STORE_U32(object + 4, ctx.r4.u32);  // count
    PPC_STORE_U32(object + 16, ctx.r5.u32); // limit
}

PPC_FUNC(__imp__KeReleaseSemaphore)
{
    uint32_t object = ctx.r3.u32;
    std::lock_guard<std::mutex> lock(g_stateMutex);
    uint32_t previous = PPC_LOAD_U32(object + 4);
    PPC_STORE_U32(object + 4, std::min(previous + ctx.r5.u32, PPC_LOAD_U32(object + 16)));
    g_handleSignalCv.notify_all();
    ctx.r3.u64 = previous;
}

PPC_FUNC(__imp__RtlFillMemoryUlong)
{
    uint32_t dest = (uint32_t)ctx.r3.u64;
    uint32_t length = (uint32_t)ctx.r4.u64;
    uint32_t pattern = (uint32_t)ctx.r5.u64;

    for (uint32_t i = 0; i + 4 <= length; i += 4)
    {
        PPC_STORE_U32(dest + i, pattern);
    }
}

// Length in bytes of the leading run that matches the pattern.
PPC_FUNC(__imp__RtlCompareMemoryUlong)
{
    uint32_t source = (uint32_t)ctx.r3.u64;
    uint32_t length = (uint32_t)ctx.r4.u64 & ~3u;
    uint32_t pattern = (uint32_t)ctx.r5.u64;

    uint32_t matched = 0;
    while (matched < length && PPC_LOAD_U32(source + matched) == pattern)
    {
        matched += 4;
    }
    ctx.r3.u64 = matched;
}

PPC_FUNC(__imp__MmGetPhysicalAddress)
{
    // Identity mapping -- no real physical/virtual memory distinction in
    // this harness. ctx.r3.u64 already holds the virtual address; leave it
    // unchanged as the "physical" address.
}

PPC_FUNC(__imp__MmSetAddressProtect)
{
    // No-op -- no real page-protection enforcement.
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__KeEnterCriticalRegion)
{
    // No-op -- APC delivery isn't emulated, nothing to disable.
}

PPC_FUNC(__imp__KeLeaveCriticalRegion)
{
    // No-op -- APC delivery isn't emulated, nothing to re-enable.
}

PPC_FUNC(__imp__KiApcNormalRoutineNop)
{
    // No-op by design -- name states its own real behavior.
}

PPC_FUNC(__imp__XexGetModuleHandle)
{
    uint32_t moduleHandleOutPtr = (uint32_t)ctx.r4.u64;
    if (moduleHandleOutPtr != 0)
    {
        // Real convention: a module's "handle" is its own base load address.
        // Observed call has ModuleName=NULL (r3=0), meaning "the current
        // module" -- the only case seen.
        PPC_STORE_U32(moduleHandleOutPtr, (uint32_t)PPC_IMAGE_BASE);
    }
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__XexGetModuleSection)
{
    // No section-lookup infrastructure exists. Honestly report "not found"
    // rather than fabricate section data, matching the no-hard-disk
    // precedent (Phase 2D).
    constexpr uint32_t kStatusNotFound = 0xC0000225;
    ctx.r3.u64 = kStatusNotFound;
}

PPC_FUNC(__imp___vsnprintf)
{
    // No-op -- pure debug-formatting helper, no real PPC varargs support
    // implemented (nontrivial calling convention, zero bearing on game
    // logic correctness). Returns 0: no characters formatted.
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__DbgPrint)
{
    // No-op -- debug output only, no bearing on game logic.
    ctx.r3.u64 = 0;
}

PPC_FUNC(__imp__ExTerminateThread)
{
    HostPrintln("[kernel] ExTerminateThread: exitCode=0x{:X} -- terminating this thread", ctx.r3.u64);

    if (g_currentThreadHandle != 0)
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        auto it = g_handleTable.find(g_currentThreadHandle);
        if (it != g_handleTable.end())
        {
            it->second.signaled = true;
        }
    }
    g_handleSignalCv.notify_all();

    pthread_exit(nullptr);
}

PPC_FUNC(__imp__KeSetAffinityThread)
{
    uint32_t previousAffinityOutPtr = (uint32_t)ctx.r5.u64;
    if (previousAffinityOutPtr != 0)
    {
        PPC_STORE_U32(previousAffinityOutPtr, 0);
    }
    // Processor affinity ignored, matching ExCreateThread's CreationFlags
    // handling (Phase 2H) -- the OS scheduler handles real placement.
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__VdInitializeEngines)
{
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__VdShutdownEngines)
{
    // No-op -- void real signature.
}

PPC_FUNC(__imp__VdSetGraphicsInterruptCallback)
{
    // Real semantics: registers a callback a GPU interrupt handler (e.g.
    // vblank) would invoke. Stored and now actually invoked from VdSwap --
    // see the call site there and phase3 Finding 32/33 for why this was
    // the missing piece behind several dispatcher-object stalls.
    g_gpuTracer.SetGraphicsInterruptCallback((uint32_t)ctx.r3.u64, (uint32_t)ctx.r4.u64);
}

// Real signature confirmed live (private/ppc/ppc_recomp.4.cpp:14684-14686,14977-14981):
// called once at startup with r3=0 (reset) and again with a real address once the ring
// buffer is set up (offset+8 into the same buffer struct VdInitializeRingBuffer uses).
// Looks like a fence/identifier slot, not the ring buffer itself -- stored but not yet
// acted on (Phase 3K design spec).
PPC_FUNC(__imp__VdSetSystemCommandBufferGpuIdentifierAddress)
{
    uint32_t addr = (uint32_t)ctx.r3.u64;
    if (addr != 0)
    {
        g_gpuTracer.SetIdentifierAddr(addr);
    }
}

// Real signature confirmed live (private/ppc/ppc_recomp.4.cpp:14842-14856): r3 is the
// physical address of a buffer the game itself allocated via MmAllocatePhysicalMemoryEx
// (already real in this project) and resolved through MmGetPhysicalAddress (already an
// identity mapping, Phase 2J) -- so r3 is already a valid, already-owned guest address.
// The kernel doesn't allocate the ring buffer, it's told where one already is.
PPC_FUNC(__imp__VdInitializeRingBuffer)
{
    uint32_t physAddr = (uint32_t)ctx.r3.u64;
    uint32_t sizeLog2Raw = (uint32_t)ctx.r4.u64;
    g_gpuTracer.RegisterRingBuffer(physAddr, sizeLog2Raw);
}

// Real semantics: the GPU writes its "consumed up to here" read pointer to this address
// so the CPU knows how much ring space is free. Handled in GpuCommandTracer::
// ScanAndTraceFrame. The title passes a true physical address, without the window bits
// (Finding 203).
PPC_FUNC(__imp__VdEnableRingBufferRPtrWriteBack)
{
    uint32_t addr = (uint32_t)ctx.r3.u64;
    g_gpuTracer.SetRptrWriteBackAddr(addr | kPhysicalStart);
}

PPC_FUNC(__imp__VdQueryVideoMode)
{
    // No confirmed struct layout; return success without writing data,
    // same conservative posture as MmQueryStatistics (Phase 2E).
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__VdCallGraphicsNotificationRoutines)
{
    // No-op.
}

PPC_FUNC(__imp__VdRetrainEDRAM)
{
    // No-op -- hardware-specific EDRAM calibration, no real hardware to calibrate.
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__VdRetrainEDRAMWorker)
{
    // No-op.
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__VdIsHSIOTrainingSucceeded)
{
    // Report success -- no real EDRAM hardware to fail training.
    ctx.r3.u64 = 1;
}

static uint32_t g_systemCommandBufferAddr = 0;
static constexpr uint32_t kSystemCommandBufferSize = 65536;

// Real signature confirmed live (private/ppc/ppc_recomp.6.cpp:24604-24625): writes an
// address and a size back through two caller-stack out-pointers (r3, r4), and also
// returns the address directly in r3 -- the caller saves that return value separately
// right after the call. A second, smaller, kernel-owned buffer distinct from the game's
// main ring buffer; given a real, non-crashing region here rather than treated as a
// primary command stream (Phase 3K design spec).
PPC_FUNC(__imp__VdGetSystemCommandBuffer)
{
    uint32_t addrOutPtr = (uint32_t)ctx.r3.u64;
    uint32_t sizeOutPtr = (uint32_t)ctx.r4.u64;

    if (g_systemCommandBufferAddr == 0)
    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        if (g_systemCommandBufferAddr == 0)
        {
            g_systemCommandBufferAddr = AllocateOrExit(g_physicalHeap, kSystemCommandBufferSize);
        }
    }

    if (addrOutPtr != 0)
    {
        PPC_STORE_U32(addrOutPtr, g_systemCommandBufferAddr);
    }
    if (sizeOutPtr != 0)
    {
        PPC_STORE_U32(sizeOutPtr, kSystemCommandBufferSize);
    }

    ctx.r3.u64 = g_systemCommandBufferAddr;
}

PPC_FUNC(__imp__VdSwap)
{
    // Placeholder for the display-setup completion signal (Phase 3 Findings
    // 127-140). The game's display setup latches display field+92 to 1 and a
    // later teardown waits for it to read 0; nothing in this build's guest code
    // clears it, so the teardown spins forever. Clearing it here, on the first
    // VdSwap after the setup, is what lets the game reach its idle state. The
    // real signal is not identified; this is not verified against real hardware
    // timing and should be replaced when it is.
    {
        constexpr uint32_t kDisplayFieldPlus92 = 0x826E216C;
        if (PPC_LOAD_U32(kDisplayFieldPlus92) != 0)
        {
            PPC_STORE_U32(kDisplayFieldPlus92, 0);
        }
    }
    // Real semantics confirmed against Xenia's VdSwap_entry (src/xenia/kernel/
    // xboxkrnl/xboxkrnl_video.cc:352-436): VdSwap is not just a "present" call --
    // the KERNEL is responsible for writing real PM4 content into a small region
    // the caller passes in (buffer_ptr, r3; 64 dwords / 256 bytes). Real content: a
    // TYPE0 packet writing the 6-dword texture fetch constant (from fetch_ptr, r4)
    // to register 0x4800 (confirmed: XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0, Xenia's
    // register_table.inc:2697 -- this exact register already appears in this
    // project's own captured real trace data, Finding 35's verification run), then
    // NOP-fills the rest. Real, correct kernel behavior regardless of the buffer's
    // actual purpose -- implementing it is not optional.
    //
    // Checked live whether buffer_ptr sits inside the main ring buffer this project
    // already traces, hoping it explained Finding 38/49's "ring buffer goes quiet
    // after frame 2" mystery: it does not (Finding 50, phase3 spec) -- buffer_ptr is
    // always several MB below the traced ring buffer's own base, in the same
    // 0xB8Dxxxxx-family address range as other per-frame scratch data this project
    // has seen (Finding 35's indirect-buffer targets), growing substantially every
    // call. Real, but a genuinely separate per-frame scratch allocation, not literally
    // "into the primary ring buffer" for this title -- this fix is still correct and
    // worth keeping, it just doesn't explain the ring-buffer-quiet mystery.
    uint32_t swapBufferPtr = (uint32_t)ctx.r3.u64;
    uint32_t fetchPtr = (uint32_t)ctx.r4.u64;
    if (swapBufferPtr != 0)
    {
        for (uint32_t i = 0; i < 64; i++)
        {
            PPC_STORE_U32(swapBufferPtr + i * 4, 0);
        }

        constexpr uint32_t kRegShaderConstantFetch00_0 = 0x4800;
        constexpr uint32_t kFetchDwordCount = 6;
        uint32_t type0Header = ((kFetchDwordCount - 1) & 0x3FFF) << 16 | (kRegShaderConstantFetch00_0 & 0x7FFF);
        PPC_STORE_U32(swapBufferPtr + 0, type0Header);
        for (uint32_t i = 0; i < kFetchDwordCount; i++)
        {
            uint32_t value = fetchPtr != 0 ? PPC_LOAD_U32(fetchPtr + i * 4) : 0;
            if (i == 1)
            {
                value &= 0x1FFFFFFF; // the caller passes a virtual address here
            }
            PPC_STORE_U32(swapBufferPtr + 4 + i * 4, value);
        }
        // Tells our command processor to show that texture, once it has
        // executed everything before it (Finding 207).
        constexpr uint32_t kSwapPacketAt = 1 + kFetchDwordCount;
        PPC_STORE_U32(swapBufferPtr + kSwapPacketAt * 4, 0xC0000000u | (kPm4OpcodeSwap << 8));
        PPC_STORE_U32(swapBufferPtr + kSwapPacketAt * 4 + 4, 0);
        for (uint32_t i = kSwapPacketAt + 2; i < 64; i++)
        {
            PPC_STORE_U32(swapBufferPtr + i * 4, 0x80000000u); // TYPE2 NOP
        }
    }

    // Real hardware fires a GPU/vblank interrupt once per presented frame, delivered
    // to whatever callback the title registered via VdSetGraphicsInterruptCallback.
    // Nothing here previously invoked it (Finding 32, phase3 spec). source=0 is the
    // real vblank convention -- confirmed against Xenia's GraphicsSystem::MarkVblank,
    // which dispatches DispatchInterruptCallback(0, 2) (source=0) for the real
    // periodic vblank event; source=1 is reserved for the separate, command-stream-
    // triggered PM4_INTERRUPT opcode (0x54), not vblank (Finding 33 fired source=1
    // here, which was wrong -- corrected in Finding 36).
    uint32_t callback = g_gpuTracer.GraphicsInterruptCallback();
    if (callback != 0)
    {
        ctx.r3.u64 = 0; // source: vblank
        ctx.r4.u64 = g_gpuTracer.GraphicsInterruptContext();
        PPC_CALL_INDIRECT_FUNC(callback);
    }
}

PPC_FUNC(__imp__VdGetCurrentDisplayGamma)
{
    // No confirmed struct layout; return success without writing data.
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__VdSetDisplayMode)
{
    // No-op -- accept whatever mode is requested.
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__VdGetCurrentDisplayInformation)
{
    // No confirmed struct layout; return success without writing data.
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__VdInitializeScalerCommandBuffer)
{
    // No-op.
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__VdPersistDisplay)
{
    // No-op.
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__XGetVideoMode)
{
    // No confirmed struct layout; return success without writing data,
    // same conservative posture as VdQueryVideoMode.
    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

PPC_FUNC(__imp__NtSetEvent)
{
    uint32_t handle = (uint32_t)ctx.r3.u64;
    uint32_t previousStateOutPtr = (uint32_t)ctx.r4.u64;

    {
        std::lock_guard<std::mutex> lock(g_stateMutex);
        auto it = g_handleTable.find(handle);
        if (it != g_handleTable.end())
        {
            it->second.signaled = true;
        }
    }
    g_handleSignalCv.notify_all();

    if (previousStateOutPtr != 0)
    {
        PPC_STORE_U32(previousStateOutPtr, 0);
    }

    ctx.r3.u64 = 0; // STATUS_SUCCESS
}

// Real sprintf (Phase 3J). The XEX doesn't link real libc, so this is a
// genuine kernel-surface gap, not a libc passthrough. Variadic args after
// r3 (buffer) and r4 (format) follow the standard PPC EABI integer-argument
// register sequence r5..r10 -- confirmed sufficient for every real call site
// observed live so far (at most 2 variadic args). Floating-point conversions
// are not observed live yet and are deliberately left unhandled (consumes
// one GPR slot to keep later specifiers aligned, emits the literal specifier
// text) rather than guessing at FPR-based argument passing.
PPC_FUNC(__imp__sprintf)
{
    uint32_t bufferPtr = (uint32_t)ctx.r3.u64;
    uint32_t formatPtr = (uint32_t)ctx.r4.u64;

    std::string format;
    for (uint32_t i = 0; ; i++)
    {
        uint8_t c = PPC_LOAD_U8(formatPtr + i);
        if (c == 0) break;
        format.push_back((char)c);
    }

    uint64_t gprArgs[6] = { ctx.r5.u64, ctx.r6.u64, ctx.r7.u64, ctx.r8.u64, ctx.r9.u64, ctx.r10.u64 };
    int nextGpr = 0;

    std::string result;
    for (size_t i = 0; i < format.size(); i++)
    {
        char c = format[i];
        if (c != '%')
        {
            result.push_back(c);
            continue;
        }

        size_t specStart = i;
        i++;
        while (i < format.size() && (format[i] == '-' || format[i] == '+' || format[i] == '0' ||
               format[i] == ' ' || format[i] == '#' || (format[i] >= '0' && format[i] <= '9') || format[i] == '.'))
        {
            i++;
        }
        while (i < format.size() && (format[i] == 'l' || format[i] == 'h' || format[i] == 'L'))
        {
            i++;
        }

        if (i >= format.size())
        {
            result += format.substr(specStart);
            break;
        }

        char conv = format[i];
        std::string spec = format.substr(specStart, i - specStart + 1);
        char specBuf[64];

        switch (conv)
        {
        case '%':
            result.push_back('%');
            break;
        case 'd': case 'i':
        {
            int32_t v = (int32_t)(nextGpr < 6 ? gprArgs[nextGpr++] : 0);
            snprintf(specBuf, sizeof(specBuf), spec.c_str(), v);
            result += specBuf;
            break;
        }
        case 'u': case 'x': case 'X': case 'o':
        {
            uint32_t v = (uint32_t)(nextGpr < 6 ? gprArgs[nextGpr++] : 0);
            snprintf(specBuf, sizeof(specBuf), spec.c_str(), v);
            result += specBuf;
            break;
        }
        case 'c':
        {
            int v = (int)(nextGpr < 6 ? gprArgs[nextGpr++] : 0);
            snprintf(specBuf, sizeof(specBuf), spec.c_str(), v);
            result += specBuf;
            break;
        }
        case 's':
        {
            uint32_t strPtr = (uint32_t)(nextGpr < 6 ? gprArgs[nextGpr++] : 0);
            std::string arg;
            if (strPtr != 0)
            {
                for (uint32_t k = 0; ; k++)
                {
                    uint8_t ch = PPC_LOAD_U8(strPtr + k);
                    if (ch == 0) break;
                    arg.push_back((char)ch);
                }
            }
            std::vector<char> tmp(arg.size() + 64);
            snprintf(tmp.data(), tmp.size(), spec.c_str(), arg.c_str());
            result += tmp.data();
            break;
        }
        case 'p':
        {
            uint32_t v = (uint32_t)(nextGpr < 6 ? gprArgs[nextGpr++] : 0);
            snprintf(specBuf, sizeof(specBuf), "0x%X", v);
            result += specBuf;
            break;
        }
        default:
            if (nextGpr < 6) nextGpr++;
            result += spec;
            break;
        }
    }

    for (size_t i = 0; i < result.size(); i++)
    {
        PPC_STORE_U8(bufferPtr + (uint32_t)i, (uint8_t)result[i]);
    }
    PPC_STORE_U8(bufferPtr + (uint32_t)result.size(), 0);

    ctx.r3.u64 = (uint32_t)result.size();
}
