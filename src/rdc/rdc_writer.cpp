#include "rdc/rdc_writer.h"

#include "lz4.h"

#include <windows.h>

#include <algorithm>
#include <cstring>

namespace dcf {
namespace {

constexpr uint32_t MakeFourCC(char a, char b, char c, char d) {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

constexpr uint64_t kRdcMagic           = MakeFourCC('R', 'D', 'O', 'C');
constexpr uint32_t kRdcFileVersion     = 0x00000102u; // RDC v1.2
constexpr uint64_t kD3D11SectionVer    = 0x14ULL;     // D3D11InitParams::CurrentVersion in RenderDoc v1.x
constexpr uint64_t kD3D12SectionVer    = 0x20ULL; // RenderDoc 1.47 D3D12InitParams
constexpr size_t   kLz4BlockSize       = 1024u * 1024u;

// MachineIdent bits matching RenderDoc's MachineIdent_Windows | MachineIdent_Arch_x86 | MachineIdent_64bit
constexpr uint64_t kMachineIdentWin64  = 0x10100001ULL;

constexpr uint8_t  kDriverNameLen      = sizeof("D3D11"); // includes null terminator (6)
constexpr char     kSectionName[]      = "renderdoc/internal/framecapture";
constexpr uint32_t kSectionNameLen     = sizeof(kSectionName); // includes null terminator (32)

#pragma pack(push, 1)
struct RdcFileHeader {
    uint64_t magic;
    uint32_t version;
    uint32_t headerLength;
    char     progVersion[16];
};

struct RdcThumbHeader {
    uint16_t width;
    uint16_t height;
    uint32_t length;
};

struct RdcCaptureMetaData {
    uint64_t machineIdent;
    uint32_t driverID;
    uint8_t  driverNameLength;
};

struct RdcCaptureTimeBase {
    uint64_t timeBase;
    double   timeFreq;
};

struct RdcBinarySectionHeader {
    uint8_t  isASCII;
    uint8_t  zero[3];
    uint32_t sectionType;
    uint64_t compressedLength;
    uint64_t uncompressedLength;
    uint64_t sectionVersion;
    uint32_t sectionFlags;
    uint32_t sectionNameLength;
};
#pragma pack(pop)

static_assert(sizeof(RdcFileHeader) == 32, "RdcFileHeader size mismatch");
static_assert(sizeof(RdcThumbHeader) == 8, "RdcThumbHeader size mismatch");
static_assert(sizeof(RdcCaptureMetaData) == 13, "RdcCaptureMetaData size mismatch");
static_assert(sizeof(RdcCaptureTimeBase) == 16, "RdcCaptureTimeBase size mismatch");
static_assert(sizeof(RdcBinarySectionHeader) == 40, "RdcBinarySectionHeader size mismatch");

bool WriteAllToFile(HANDLE hFile, const void* data, size_t size) {
    const auto* ptr = static_cast<const uint8_t*>(data);
    while (size > 0) {
        DWORD toWrite = (size > 0x40000000u) ? 0x40000000u : static_cast<DWORD>(size);
        DWORD written = 0;
        if (!WriteFile(hFile, ptr, toWrite, &written, nullptr) || written == 0) {
            return false;
        }
        ptr += written;
        size -= written;
    }
    return true;
}

} // namespace

RdcStreamingWriter::~RdcStreamingWriter() {
    if (active_) {
        Abort();
    } else {
        CleanupHandles();
    }
}

void RdcStreamingWriter::CleanupHandles() {
    if (lz4Stream_) {
        LZ4_freeStream(static_cast<LZ4_stream_t*>(lz4Stream_));
        lz4Stream_ = nullptr;
    }
    if (hFile_ && hFile_ != INVALID_HANDLE_VALUE) {
        CloseHandle(static_cast<HANDLE>(hFile_));
    }
    hFile_ = nullptr;
    active_ = false;
}

bool RdcStreamingWriter::Begin(const std::wstring& filePath,
                               uint64_t timeBase,
                               double timeFreq,
                               const RdcFileWriter::Thumbnail* thumb,
                               bool compressLz4, RdcDriverId driver) {
    if (active_) {
        Abort();
    }
    if (filePath.empty() || (driver != kRdcDriver_D3D11 && driver != kRdcDriver_D3D12)) {
        return false;
    }

    HANDLE hFile = CreateFileW(filePath.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }

    filePath_          = filePath;
    hFile_             = hFile;
    compressLz4_       = compressLz4;
    uncompressedBytes_ = 0;
    compressedBytes_   = 0;
    pageFill_          = 0;

    if (compressLz4_) {
        LZ4_stream_t* st = LZ4_createStream();
        if (!st) {
            CleanupHandles();
            DeleteFileW(filePath_.c_str());
            return false;
        }
        lz4Stream_ = st;
        page0_.resize(kLz4BlockSize);
        page1_.resize(kLz4BlockSize);
        compBuf_.resize(static_cast<size_t>(LZ4_COMPRESSBOUND(static_cast<int>(kLz4BlockSize))));
    }

    RdcThumbHeader thumbHdr = {};
    const uint8_t* thumbPtr = nullptr;
    if (thumb && thumb->width > 0 && thumb->height > 0 && !thumb->jpgData.empty()) {
        thumbHdr.width  = thumb->width;
        thumbHdr.height = thumb->height;
        thumbHdr.length = static_cast<uint32_t>(thumb->jpgData.size());
        thumbPtr        = thumb->jpgData.data();
    }

    RdcCaptureMetaData meta = {};
    meta.machineIdent     = kMachineIdentWin64;
    const char* driverName = driver == kRdcDriver_D3D12 ? "D3D12" : "D3D11";
    sectionVersion_ = driver == kRdcDriver_D3D12 ? kD3D12SectionVer : kD3D11SectionVer;
    meta.driverID         = driver;
    meta.driverNameLength = kDriverNameLen;

    RdcCaptureTimeBase tb = {};
    tb.timeBase = timeBase;
    tb.timeFreq = (timeFreq > 0.0) ? timeFreq : 1.0;

    RdcFileHeader fileHdr = {};
    fileHdr.magic   = kRdcMagic;
    fileHdr.version = kRdcFileVersion;
    fileHdr.headerLength =
        static_cast<uint32_t>(sizeof(RdcFileHeader) + sizeof(RdcThumbHeader) + thumbHdr.length +
                              sizeof(RdcCaptureMetaData) + kDriverNameLen +
                              sizeof(RdcCaptureTimeBase));
    std::memset(fileHdr.progVersion, 0, sizeof(fileHdr.progVersion));
    static constexpr char kProgVer[] = "v1.47 dcfcap";
    std::memcpy(fileHdr.progVersion, kProgVer, sizeof(kProgVer));

    RdcBinarySectionHeader secHdr = {};
    secHdr.isASCII            = 0;
    secHdr.sectionType        = kRdcSection_FrameCapture;
    secHdr.compressedLength   = 0;
    secHdr.uncompressedLength = 0;
    secHdr.sectionVersion     = sectionVersion_;
    secHdr.sectionFlags       = compressLz4_ ? kRdcSectionFlag_LZ4Compressed : kRdcSectionFlag_NoFlags;
    secHdr.sectionNameLength  = kSectionNameLen;

    bool ok = true;
    ok = ok && WriteAllToFile(hFile, &fileHdr, sizeof(fileHdr));
    ok = ok && WriteAllToFile(hFile, &thumbHdr, sizeof(thumbHdr));
    if (ok && thumbHdr.length > 0 && thumbPtr) {
        ok = WriteAllToFile(hFile, thumbPtr, thumbHdr.length);
    }
    ok = ok && WriteAllToFile(hFile, &meta, sizeof(meta));
    ok = ok && WriteAllToFile(hFile, driverName, kDriverNameLen);
    ok = ok && WriteAllToFile(hFile, &tb, sizeof(tb));

    secHeaderOffset_ = sizeof(RdcFileHeader) + sizeof(RdcThumbHeader) + thumbHdr.length +
                       sizeof(RdcCaptureMetaData) + kDriverNameLen + sizeof(RdcCaptureTimeBase);

    ok = ok && WriteAllToFile(hFile, &secHdr, sizeof(secHdr));
    ok = ok && WriteAllToFile(hFile, kSectionName, kSectionNameLen);

    if (!ok) {
        CleanupHandles();
        DeleteFileW(filePath_.c_str());
        return false;
    }

    active_ = true;
    return true;
}

bool RdcStreamingWriter::FlushBlock(size_t blockLen) {
    HANDLE hFile = static_cast<HANDLE>(hFile_);
    auto* lz4Stream = static_cast<LZ4_stream_t*>(lz4Stream_);
    const int maxComp = static_cast<int>(compBuf_.size());

    const int32_t compSize = LZ4_compress_fast_continue(
        lz4Stream,
        reinterpret_cast<const char*>(page0_.data()),
        reinterpret_cast<char*>(compBuf_.data()),
        static_cast<int>(blockLen),
        maxComp,
        20);
    if (compSize < 0) {
        return false;
    }

    if (!WriteAllToFile(hFile, &compSize, sizeof(int32_t))) {
        return false;
    }
    if (compSize > 0 && !WriteAllToFile(hFile, compBuf_.data(), static_cast<size_t>(compSize))) {
        return false;
    }

    compressedBytes_ += sizeof(int32_t) + static_cast<uint64_t>(compSize);
    page0_.swap(page1_);
    pageFill_ = 0;
    return true;
}

bool RdcStreamingWriter::Write(const uint8_t* data, size_t size) {
    if (!active_) {
        return false;
    }
    if (size == 0) {
        return true;
    }
    if (!data) {
        return false;
    }

    uncompressedBytes_ += size;

    if (!compressLz4_) {
        if (!WriteAllToFile(static_cast<HANDLE>(hFile_), data, size)) {
            return false;
        }
        compressedBytes_ += size;
        return true;
    }

    size_t offset = 0;
    while (offset < size) {
        const size_t avail = kLz4BlockSize - pageFill_;
        const size_t take = std::min(avail, size - offset);
        std::memcpy(page0_.data() + pageFill_, data + offset, take);
        pageFill_ += take;
        offset += take;

        if (pageFill_ == kLz4BlockSize) {
            if (!FlushBlock(kLz4BlockSize)) {
                return false;
            }
        }
    }
    return true;
}

bool RdcStreamingWriter::Finish() {
    if (!active_) {
        return false;
    }

    bool ok = true;
    if (compressLz4_ && (pageFill_ > 0 || uncompressedBytes_ == 0)) {
        ok = FlushBlock(pageFill_);
    }

    HANDLE hFile = static_cast<HANDLE>(hFile_);
    if (ok) {
        LARGE_INTEGER pos = {};
        pos.QuadPart = static_cast<LONGLONG>(secHeaderOffset_);
        if (!SetFilePointerEx(hFile, pos, nullptr, FILE_BEGIN)) {
            ok = false;
        } else {
            RdcBinarySectionHeader secHdr = {};
            secHdr.isASCII            = 0;
            secHdr.sectionType        = kRdcSection_FrameCapture;
            secHdr.compressedLength   = compressedBytes_;
            secHdr.uncompressedLength = uncompressedBytes_;
            secHdr.sectionVersion     = sectionVersion_;
            secHdr.sectionFlags       = compressLz4_ ? kRdcSectionFlag_LZ4Compressed : kRdcSectionFlag_NoFlags;
            secHdr.sectionNameLength  = kSectionNameLen;
            ok = WriteAllToFile(hFile, &secHdr, sizeof(secHdr));
        }
    }

    CleanupHandles();
    if (!ok && !filePath_.empty()) {
        DeleteFileW(filePath_.c_str());
    }
    return ok;
}

void RdcStreamingWriter::Abort() {
    CleanupHandles();
    if (!filePath_.empty()) {
        DeleteFileW(filePath_.c_str());
    }
}

static bool WriteCaptureFile(RdcDriverId driver, const std::wstring& filePath,
                                          const uint8_t* frameCaptureData,
                                          size_t frameCaptureSize,
                                          uint64_t timeBase,
                                          double timeFreq,
                                          const RdcFileWriter::Thumbnail* thumb,
                                          bool compressLz4) {
    if (filePath.empty() || (!frameCaptureData && frameCaptureSize > 0)) {
        return false;
    }

    RdcStreamingWriter writer;
    if (!writer.Begin(filePath, timeBase, timeFreq, thumb, compressLz4, driver)) {
        return false;
    }
    if (frameCaptureSize > 0 && !writer.Write(frameCaptureData, frameCaptureSize)) {
        writer.Abort();
        return false;
    }
    return writer.Finish();
}

bool RdcFileWriter::WriteD3D11CaptureFile(const std::wstring& filePath,
                                          const uint8_t* frameCaptureData,
                                          size_t frameCaptureSize,
                                          uint64_t timeBase,
                                          double timeFreq,
                                          const Thumbnail* thumb,
                                          bool compressLz4) {
    return WriteCaptureFile(kRdcDriver_D3D11, filePath, frameCaptureData, frameCaptureSize,
                            timeBase, timeFreq, thumb, compressLz4);
}

bool RdcFileWriter::WriteD3D12CaptureFile(const std::wstring& filePath,
                                          const uint8_t* frameCaptureData,
                                          size_t frameCaptureSize,
                                          uint64_t timeBase,
                                          double timeFreq,
                                          const Thumbnail* thumb,
                                          bool compressLz4) {
    return WriteCaptureFile(kRdcDriver_D3D12, filePath, frameCaptureData, frameCaptureSize,
                            timeBase, timeFreq, thumb, compressLz4);
}

} // namespace dcf
