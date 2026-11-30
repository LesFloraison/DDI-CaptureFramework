#include "rdc/rdc_writer.h"

#include "lz4.h"

#include <windows.h>

#include <algorithm>
#include <cstring>
#include <utility>

namespace rd {
namespace {

constexpr uint32_t MakeFourCC(char a, char b, char c, char d) {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

constexpr uint64_t kRdcMagic           = MakeFourCC('R', 'D', 'O', 'C');
constexpr uint32_t kRdcFileVersion     = 0x00000102u; // RDC v1.2
constexpr uint64_t kD3D11SectionVer    = 0x14ULL;     // D3D11InitParams::CurrentVersion in RenderDuck v1.44

// MachineIdent bits matching RenderDoc's MachineIdent_Windows | MachineIdent_Arch_x86 | MachineIdent_64bit
// See RenderDoc core/core.h: Windows = 0x10000000, Arch_x86 = 0x00000001, 64bit = 0x00100000
constexpr uint64_t kMachineIdentWin64 = 0x10100001ULL;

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

inline uint32_t AlignUp4(uint32_t v) {
    return (v + 3u) & ~3u;
}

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

bool CompressLz4Stream(const uint8_t* src, size_t srcSize, std::vector<uint8_t>& outCompressed) {
    constexpr size_t kLz4BlockSize = 1024u * 1024u;
    const int maxCompSize = LZ4_COMPRESSBOUND(static_cast<int>(kLz4BlockSize));

    std::vector<uint8_t> page0(kLz4BlockSize);
    std::vector<uint8_t> page1(kLz4BlockSize);
    std::vector<uint8_t> compBuf(static_cast<size_t>(maxCompSize));

    LZ4_stream_t* lz4Stream = LZ4_createStream();
    if (!lz4Stream) {
        return false;
    }

    outCompressed.clear();
    outCompressed.reserve(srcSize / 2 + 64);

    size_t offset = 0;
    bool ok = true;
    do {
        const size_t chunkLen = std::min(kLz4BlockSize, srcSize - offset);
        if (chunkLen > 0) {
            std::memcpy(page0.data(), src + offset, chunkLen);
        }

        const int32_t compSize = LZ4_compress_fast_continue(
            lz4Stream,
            reinterpret_cast<const char*>(page0.data()),
            reinterpret_cast<char*>(compBuf.data()),
            static_cast<int>(chunkLen),
            maxCompSize,
            20);
        if (compSize < 0) {
            ok = false;
            break;
        }

        const size_t prevOut = outCompressed.size();
        outCompressed.resize(prevOut + sizeof(int32_t) + static_cast<size_t>(compSize));
        std::memcpy(outCompressed.data() + prevOut, &compSize, sizeof(int32_t));
        if (compSize > 0) {
            std::memcpy(outCompressed.data() + prevOut + sizeof(int32_t),
                        compBuf.data(), static_cast<size_t>(compSize));
        }

        // Swap pages so previous uncompressed block stays intact for LZ4 dictionary history
        page0.swap(page1);
        offset += chunkLen;
    } while (offset < srcSize);

    LZ4_freeStream(lz4Stream);
    return ok;
}

} // namespace

ScopedRdcChunk::ScopedRdcChunk(ByteStream& stream, uint32_t chunkId,
                               uint32_t threadId, int64_t durationMicro, int64_t timestampMicro,
                               bool includeMetadata, bool use64BitSize)
    : stream_(stream), use64BitSize_(use64BitSize) {
    // Every chunk must begin at a 64-byte aligned offset
    stream_.AlignTo(kRdcChunkAlignment);

    uint32_t control = chunkId & 0xFFFFu;
    if (includeMetadata) {
        control |= kChunkFlag_ThreadID | kChunkFlag_Duration | kChunkFlag_Timestamp;
    }
    if (use64BitSize_) {
        control |= kChunkFlag_64BitSize;
    }

    stream_.Write<uint32_t>(control);

    if (includeMetadata) {
        stream_.Write<uint64_t>(threadId);
        stream_.Write<int64_t>(durationMicro);
        stream_.Write<int64_t>(timestampMicro);
    }

    sizeFieldOffset_ = stream_.Size();
    if (use64BitSize_) {
        stream_.Write<uint64_t>(0);
    } else {
        stream_.Write<uint32_t>(0);
    }

    payloadStart_ = stream_.Size();
}

ScopedRdcChunk::~ScopedRdcChunk() {
    if (!ended_) {
        End();
    }
}

void ScopedRdcChunk::End() {
    if (ended_) {
        return;
    }
    ended_ = true;

    const uint64_t payloadLen = static_cast<uint64_t>(stream_.Size() - payloadStart_);
    if (use64BitSize_) {
        stream_.WriteAt<uint64_t>(sizeFieldOffset_, payloadLen);
    } else {
        stream_.WriteAt<uint32_t>(sizeFieldOffset_, static_cast<uint32_t>(payloadLen));
    }

    stream_.AlignTo(kRdcChunkAlignment);
}

bool RdcFileWriter::WriteD3D11CaptureFile(const std::wstring& filePath,
                                          const uint8_t* frameCaptureData,
                                          size_t frameCaptureSize,
                                          uint64_t timeBase,
                                          double timeFreq,
                                          const Thumbnail* thumb,
                                          bool compressLz4) {
    if (filePath.empty() || (!frameCaptureData && frameCaptureSize > 0)) {
        return false;
    }

    std::vector<uint8_t> compressedData;
    const uint8_t* payloadPtr = frameCaptureData;
    size_t payloadLen = frameCaptureSize;
    uint32_t secFlags = kRdcSectionFlag_NoFlags;

    if (compressLz4 && frameCaptureSize > 0) {
        if (CompressLz4Stream(frameCaptureData, frameCaptureSize, compressedData)) {
            payloadPtr = compressedData.data();
            payloadLen = compressedData.size();
            secFlags   = kRdcSectionFlag_LZ4Compressed;
        }
    }

    HANDLE hFile = CreateFileW(filePath.c_str(), GENERIC_WRITE, 0, nullptr,
                               CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        return false;
    }

    static constexpr char kDriverName[] = "D3D11";
    static constexpr uint8_t kDriverNameLen = sizeof(kDriverName); // includes null terminator (6)

    static constexpr char kSectionName[] = "riderduck/internal/framecapture";
    static constexpr uint32_t kSectionNameLen = sizeof(kSectionName); // includes null terminator (32)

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
    meta.driverID         = kRdcDriver_D3D11;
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
    static constexpr char kProgVer[] = "v1.44 drvcap";
    std::memcpy(fileHdr.progVersion, kProgVer, sizeof(kProgVer));

    RdcBinarySectionHeader secHdr = {};
    secHdr.isASCII            = 0;
    secHdr.sectionType        = kRdcSection_FrameCapture;
    secHdr.compressedLength   = static_cast<uint64_t>(payloadLen);
    secHdr.uncompressedLength = static_cast<uint64_t>(frameCaptureSize);
    secHdr.sectionVersion     = kD3D11SectionVer;
    secHdr.sectionFlags       = secFlags;
    secHdr.sectionNameLength  = kSectionNameLen;

    bool ok = true;
    ok = ok && WriteAllToFile(hFile, &fileHdr, sizeof(fileHdr));
    ok = ok && WriteAllToFile(hFile, &thumbHdr, sizeof(thumbHdr));
    if (ok && thumbHdr.length > 0 && thumbPtr) {
        ok = WriteAllToFile(hFile, thumbPtr, thumbHdr.length);
    }
    ok = ok && WriteAllToFile(hFile, &meta, sizeof(meta));
    ok = ok && WriteAllToFile(hFile, kDriverName, kDriverNameLen);
    ok = ok && WriteAllToFile(hFile, &tb, sizeof(tb));
    ok = ok && WriteAllToFile(hFile, &secHdr, sizeof(secHdr));
    ok = ok && WriteAllToFile(hFile, kSectionName, kSectionNameLen);
    if (ok && payloadLen > 0) {
        ok = WriteAllToFile(hFile, payloadPtr, payloadLen);
    }

    CloseHandle(hFile);
    return ok;
}

bool IsDxgiBlockFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC2_TYPELESS:
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC4_TYPELESS:
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC4_SNORM:
        case DXGI_FORMAT_BC5_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC5_SNORM:
        case DXGI_FORMAT_BC6H_TYPELESS:
        case DXGI_FORMAT_BC6H_UF16:
        case DXGI_FORMAT_BC6H_SF16:
        case DXGI_FORMAT_BC7_TYPELESS:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB:
            return true;
        default:
            return false;
    }
}

bool IsDxgiYuvPlanarFormat(DXGI_FORMAT fmt) {
    switch (fmt) {
        case DXGI_FORMAT_NV12:
        case DXGI_FORMAT_P010:
        case DXGI_FORMAT_P016:
        case DXGI_FORMAT_420_OPAQUE:
        case DXGI_FORMAT_NV11:
        case DXGI_FORMAT_P208:
            return true;
        default:
            return false;
    }
}

uint32_t GetDxgiYuvNumRows(DXGI_FORMAT fmt, uint32_t height) {
    switch (fmt) {
        case DXGI_FORMAT_NV12:
        case DXGI_FORMAT_P010:
        case DXGI_FORMAT_P016:
        case DXGI_FORMAT_420_OPAQUE:
        case DXGI_FORMAT_NV11:
            return height + height / 2u;
        case DXGI_FORMAT_P208:
            return height * 2u;
        default:
            return height;
    }
}

uint32_t CalcMipLevels(uint32_t width, uint32_t height, uint32_t depth) {
    uint32_t maxDim = std::max({ width, height, depth, 1u });
    uint32_t mips = 1;
    while (maxDim > 1u) {
        maxDim >>= 1u;
        ++mips;
    }
    return mips;
}

uint32_t GetDxgiByteSize(uint32_t width, uint32_t height, uint32_t depth,
                         DXGI_FORMAT fmt, uint32_t mip) {
    const uint32_t w = std::max(width >> mip, 1u);
    const uint32_t h = std::max(height >> mip, 1u);
    const uint32_t d = std::max(depth >> mip, 1u);
    uint32_t ret = w * h * d;

    switch (fmt) {
        case DXGI_FORMAT_R32G32B32A32_TYPELESS:
        case DXGI_FORMAT_R32G32B32A32_FLOAT:
        case DXGI_FORMAT_R32G32B32A32_UINT:
        case DXGI_FORMAT_R32G32B32A32_SINT:
            return ret * 16u;

        case DXGI_FORMAT_R32G32B32_TYPELESS:
        case DXGI_FORMAT_R32G32B32_FLOAT:
        case DXGI_FORMAT_R32G32B32_UINT:
        case DXGI_FORMAT_R32G32B32_SINT:
            return ret * 12u;

        case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        case DXGI_FORMAT_R16G16B16A16_FLOAT:
        case DXGI_FORMAT_R16G16B16A16_UNORM:
        case DXGI_FORMAT_R16G16B16A16_UINT:
        case DXGI_FORMAT_R16G16B16A16_SNORM:
        case DXGI_FORMAT_R16G16B16A16_SINT:
        case DXGI_FORMAT_R32G32_TYPELESS:
        case DXGI_FORMAT_R32G32_FLOAT:
        case DXGI_FORMAT_R32G32_UINT:
        case DXGI_FORMAT_R32G32_SINT:
        case DXGI_FORMAT_R32G8X24_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT_S8X24_UINT:
        case DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS:
        case DXGI_FORMAT_X32_TYPELESS_G8X24_UINT:
        case DXGI_FORMAT_Y416:
            return ret * 8u;

        case DXGI_FORMAT_R10G10B10A2_TYPELESS:
        case DXGI_FORMAT_R10G10B10A2_UNORM:
        case DXGI_FORMAT_R10G10B10A2_UINT:
        case DXGI_FORMAT_R11G11B10_FLOAT:
        case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        case DXGI_FORMAT_R8G8B8A8_UNORM:
        case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
        case DXGI_FORMAT_R8G8B8A8_UINT:
        case DXGI_FORMAT_R8G8B8A8_SNORM:
        case DXGI_FORMAT_R8G8B8A8_SINT:
        case DXGI_FORMAT_R16G16_TYPELESS:
        case DXGI_FORMAT_R16G16_FLOAT:
        case DXGI_FORMAT_R16G16_UNORM:
        case DXGI_FORMAT_R16G16_UINT:
        case DXGI_FORMAT_R16G16_SNORM:
        case DXGI_FORMAT_R16G16_SINT:
        case DXGI_FORMAT_R32_TYPELESS:
        case DXGI_FORMAT_D32_FLOAT:
        case DXGI_FORMAT_R32_FLOAT:
        case DXGI_FORMAT_R32_UINT:
        case DXGI_FORMAT_R32_SINT:
        case DXGI_FORMAT_R24G8_TYPELESS:
        case DXGI_FORMAT_D24_UNORM_S8_UINT:
        case DXGI_FORMAT_R24_UNORM_X8_TYPELESS:
        case DXGI_FORMAT_X24_TYPELESS_G8_UINT:
        case DXGI_FORMAT_R9G9B9E5_SHAREDEXP:
        case DXGI_FORMAT_R8G8_B8G8_UNORM:
        case DXGI_FORMAT_G8R8_G8B8_UNORM:
        case DXGI_FORMAT_B8G8R8A8_UNORM:
        case DXGI_FORMAT_B8G8R8X8_UNORM:
        case DXGI_FORMAT_R10G10B10_XR_BIAS_A2_UNORM:
        case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
        case DXGI_FORMAT_B8G8R8X8_TYPELESS:
        case DXGI_FORMAT_B8G8R8X8_UNORM_SRGB:
        case DXGI_FORMAT_AYUV:
        case DXGI_FORMAT_Y410:
        case DXGI_FORMAT_Y210:
        case DXGI_FORMAT_Y216:
            return ret * 4u;

        case DXGI_FORMAT_R8G8_TYPELESS:
        case DXGI_FORMAT_R8G8_UNORM:
        case DXGI_FORMAT_R8G8_UINT:
        case DXGI_FORMAT_R8G8_SNORM:
        case DXGI_FORMAT_R8G8_SINT:
        case DXGI_FORMAT_R16_TYPELESS:
        case DXGI_FORMAT_R16_FLOAT:
        case DXGI_FORMAT_D16_UNORM:
        case DXGI_FORMAT_R16_UNORM:
        case DXGI_FORMAT_R16_UINT:
        case DXGI_FORMAT_R16_SNORM:
        case DXGI_FORMAT_R16_SINT:
        case DXGI_FORMAT_B5G6R5_UNORM:
        case DXGI_FORMAT_B5G5R5A1_UNORM:
        case DXGI_FORMAT_B4G4R4A4_UNORM:
        case DXGI_FORMAT_YUY2:
        case DXGI_FORMAT_P208:
            return ret * 2u;

        case DXGI_FORMAT_R8_TYPELESS:
        case DXGI_FORMAT_R8_UNORM:
        case DXGI_FORMAT_R8_UINT:
        case DXGI_FORMAT_R8_SNORM:
        case DXGI_FORMAT_R8_SINT:
        case DXGI_FORMAT_A8_UNORM:
            return ret;

        case DXGI_FORMAT_R1_UNORM:
            return std::max(ret / 8u, 1u);

        case DXGI_FORMAT_BC1_TYPELESS:
        case DXGI_FORMAT_BC1_UNORM:
        case DXGI_FORMAT_BC1_UNORM_SRGB:
        case DXGI_FORMAT_BC4_TYPELESS:
        case DXGI_FORMAT_BC4_UNORM:
        case DXGI_FORMAT_BC4_SNORM:
            return (AlignUp4(w) * AlignUp4(h) * d) / 2u;

        case DXGI_FORMAT_BC2_TYPELESS:
        case DXGI_FORMAT_BC2_UNORM:
        case DXGI_FORMAT_BC2_UNORM_SRGB:
        case DXGI_FORMAT_BC3_TYPELESS:
        case DXGI_FORMAT_BC3_UNORM:
        case DXGI_FORMAT_BC3_UNORM_SRGB:
        case DXGI_FORMAT_BC5_TYPELESS:
        case DXGI_FORMAT_BC5_UNORM:
        case DXGI_FORMAT_BC5_SNORM:
        case DXGI_FORMAT_BC6H_TYPELESS:
        case DXGI_FORMAT_BC6H_UF16:
        case DXGI_FORMAT_BC6H_SF16:
        case DXGI_FORMAT_BC7_TYPELESS:
        case DXGI_FORMAT_BC7_UNORM:
        case DXGI_FORMAT_BC7_UNORM_SRGB:
            return AlignUp4(w) * AlignUp4(h) * d;

        case DXGI_FORMAT_NV12:
        case DXGI_FORMAT_420_OPAQUE:
            return ret + ret / 2u;

        case DXGI_FORMAT_P010:
        case DXGI_FORMAT_P016:
            return (ret + ret / 2u) * 2u;

        default:
            return ret * 4u;
    }
}

uint32_t GetDxgiRowPitch(uint32_t width, DXGI_FORMAT fmt, uint32_t mip) {
    uint32_t pitch = GetDxgiByteSize(width, 1, 1, fmt, mip);
    if (IsDxgiBlockFormat(fmt)) {
        // GetDxgiByteSize(w, 1, 1, BCn) computes a 4-row block strip; for BCn row pitch is 1 block row!
        // Note: RenderDoc's GetRowPitch(w, fmt, mip) actually returns GetByteSize(w, 1, 1, fmt, mip)
        // because AlignUp4(1) = 4 -> (AlignUp4(w)*4)/2 = (AlignUp4(w)/4)*8 bytes (BC1/BC4)
        // and AlignUp4(w)*4 = (AlignUp4(w)/4)*16 bytes (BC2/BC3/BC5/BC6H/BC7)!
        return pitch;
    }
    return pitch;
}

} // namespace rd
