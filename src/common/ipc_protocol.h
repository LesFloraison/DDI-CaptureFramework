#pragma once

#include <windows.h>
#include <cstdint>

namespace rd_drv {

static constexpr uint32_t kSharedMagic   = 0x52444431u; // 'RDD1'
static constexpr uint32_t kSharedVersion = 1u;
static constexpr uint32_t kMaxWhitelist  = 32u;
static constexpr uint32_t kMaxExeNameLen = 64u;
static constexpr uint32_t kMaxPathLen    = 260u;
static constexpr uint32_t kMaxProcs      = 64u;

static constexpr const wchar_t* kSharedMemName = L"Local\\RdDrvSharedCtl_v1";

enum FilterMode : LONG {
    MODE_DISABLED  = 0,
    MODE_WHITELIST = 1,
    MODE_WILDCARD  = 2,
};

enum CaptureState : LONG {
    CAP_IDLE      = 0,
    CAP_ARMED     = 1,
    CAP_RECORDING = 2,
    CAP_FLUSHING  = 3,
    CAP_ERROR     = 4,
};

struct ActiveProcessEntry {
    volatile LONG inUse;
    volatile LONG pid;
    volatile LONG captureState;
    volatile LONG triggerSeq;
    volatile LONG64 frameCount;
    volatile LONG64 lastHeartbeatMs;
    volatile LONG captureCount;
    volatile LONG reserved;
    wchar_t exeName[kMaxExeNameLen];
    wchar_t lastCapturePath[kMaxPathLen];
};

struct RdDrvSharedControl {
    uint32_t magic;
    uint32_t version;
    uint32_t structSize;
    uint32_t reserved0;

    volatile LONG mode;             // FilterMode
    volatile LONG globalTriggerSeq; // Incremented on global hotkey / --all capture
    volatile LONG hotkeyVk;         // Default VK_F12 (0x7B)
    volatile LONG logLevel;         // 0=Off, 1=Error, 2=Info, 3=Debug
    volatile LONG whitelistCount;
    volatile LONG reserved1;

    wchar_t captureDir[kMaxPathLen];
    wchar_t whitelist[kMaxWhitelist][kMaxExeNameLen];

    ActiveProcessEntry procs[kMaxProcs];
};

inline bool IsSharedControlValid(const RdDrvSharedControl* ctl) {
    return ctl != nullptr &&
           ctl->magic == kSharedMagic &&
           ctl->version == kSharedVersion &&
           ctl->structSize == sizeof(RdDrvSharedControl);
}

// ============================================================================
// Out-of-process RDC streaming ring buffer (Scheme A+)
// ============================================================================

static constexpr const wchar_t* kDataRingMemName        = L"Local\\RdDrvDataRing_v1";
static constexpr const wchar_t* kDataRingDataEventName  = L"Local\\RdDrvRingDataReady_v1";
static constexpr const wchar_t* kDataRingSpaceEventName = L"Local\\RdDrvRingSpaceAvail_v1";

static constexpr uint32_t kDataRingMagic      = 0x52445247u; // 'RDRG'
static constexpr uint32_t kDataRingVersion    = 1u;
static constexpr uint32_t kDataRingHeaderSize = 4096u;
static constexpr uint32_t kDataRingCapacity   = 32u * 1024u * 1024u; // 32 MiB circular data region
static constexpr uint32_t kDataRingMask       = kDataRingCapacity - 1u;
static constexpr uint64_t kDataRingTotalBytes = static_cast<uint64_t>(kDataRingHeaderSize) + kDataRingCapacity;

enum RingSessionState : LONG {
    RING_IDLE     = 0,
    RING_ACTIVE   = 1,
    RING_EOF      = 2,
    RING_ABORT    = 3,
    RING_DONE_OK  = 4,
    RING_DONE_ERR = 5,
};

struct RdDrvDataRingHeader {
    uint32_t magic;
    uint32_t version;
    uint32_t headerSize;
    uint32_t capacity;

    volatile LONG activePid;
    volatile LONG sessionState; // RingSessionState
    volatile LONG sessionSeq;
    volatile LONG reserved0;

    volatile LONG64 daemonAliveTickMs;
    volatile LONG64 writePos; // Monotonic total bytes produced in current session
    volatile LONG64 readPos;  // Monotonic total bytes consumed in current session

    uint32_t frameNumber;
    uint32_t reserved1;
    uint64_t timeBase;
    double   timeFreq;

    wchar_t exeName[kMaxExeNameLen];
    wchar_t outFilePath[kMaxPathLen];
};

static_assert(sizeof(RdDrvDataRingHeader) <= kDataRingHeaderSize,
              "RdDrvDataRingHeader exceeds kDataRingHeaderSize");

inline bool IsDataRingValid(const RdDrvDataRingHeader* hdr) {
    return hdr != nullptr &&
           hdr->magic == kDataRingMagic &&
           hdr->version == kDataRingVersion &&
           hdr->headerSize == kDataRingHeaderSize &&
           hdr->capacity == kDataRingCapacity;
}

} // namespace rd_drv
