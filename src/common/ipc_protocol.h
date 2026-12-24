#pragma once

#include <windows.h>
#include <cstdint>

namespace dcf_drv {

static constexpr uint32_t kSharedMagic   = 0x31464344u; // 'DCF1'
static constexpr uint32_t kSharedVersion = 2u;
static constexpr uint32_t kMaxWhitelist  = 32u;
static constexpr uint32_t kMaxExeNameLen = 64u;
static constexpr uint32_t kMaxPathLen    = 260u;
static constexpr uint32_t kMaxProcs      = 64u;

static constexpr const wchar_t* kSharedMemName = L"Local\\DcfSharedCtl_v2";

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
    volatile LONG triggerApi; // 0 = any, otherwise only consumed by this API
    volatile LONG64 frameCount;
    volatile LONG64 lastHeartbeatMs;
    volatile LONG captureCount;
    volatile LONG api; // Presenting API, 11 or 12
    wchar_t exeName[kMaxExeNameLen];
    wchar_t lastCapturePath[kMaxPathLen];
};

struct DcfSharedControl {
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

inline bool IsSharedControlValid(const DcfSharedControl* ctl) {
    return ctl != nullptr &&
           ctl->magic == kSharedMagic &&
           ctl->version == kSharedVersion &&
           ctl->structSize == sizeof(DcfSharedControl);
}

// ============================================================================
// Out-of-process RDC streaming ring buffer (Scheme A+)
// ============================================================================

static constexpr const wchar_t* kDataRingMemName        = L"Local\\DcfDataRing_v2";
static constexpr const wchar_t* kDataRingDataEventName  = L"Local\\DcfRingDataReady_v2";
static constexpr const wchar_t* kDataRingSpaceEventName = L"Local\\DcfRingSpaceAvail_v2";

static constexpr uint32_t kDataRingMagic      = 0x47524644u; // 'DFRG'
static constexpr uint32_t kDataRingVersion    = 2u;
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

struct DcfDataRingHeader {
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
    uint32_t api; // Immutable between RING_ACTIVE and completion
    uint64_t timeBase;
    double   timeFreq;

    wchar_t exeName[kMaxExeNameLen];
    wchar_t outFilePath[kMaxPathLen];
};

static_assert(sizeof(DcfDataRingHeader) <= kDataRingHeaderSize,
              "DcfDataRingHeader exceeds kDataRingHeaderSize");

inline bool IsDataRingValid(const DcfDataRingHeader* hdr) {
    return hdr != nullptr &&
           hdr->magic == kDataRingMagic &&
           hdr->version == kDataRingVersion &&
           hdr->headerSize == kDataRingHeaderSize &&
           hdr->capacity == kDataRingCapacity;
}

} // namespace dcf_drv
