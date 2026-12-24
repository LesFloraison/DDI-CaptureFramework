#include "capture/dxbc_recover.h"

#include <windows.h>

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace dcf {
namespace {

constexpr uint32_t MakeFourCC(char a, char b, char c, char d) {
    return static_cast<uint32_t>(static_cast<uint8_t>(a)) |
           (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8) |
           (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16) |
           (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

constexpr uint32_t kFourCC_DXBC = MakeFourCC('D', 'X', 'B', 'C');
constexpr uint32_t kFourCC_SHDR = MakeFourCC('S', 'H', 'D', 'R');
constexpr uint32_t kFourCC_SHEX = MakeFourCC('S', 'H', 'E', 'X');
constexpr uint32_t kFourCC_ISGN = MakeFourCC('I', 'S', 'G', 'N');
constexpr uint32_t kFourCC_ISG1 = MakeFourCC('I', 'S', 'G', '1');
constexpr uint32_t kFourCC_OSGN = MakeFourCC('O', 'S', 'G', 'N');
constexpr uint32_t kFourCC_OSG1 = MakeFourCC('O', 'S', 'G', '1');
constexpr uint32_t kFourCC_PCSG = MakeFourCC('P', 'C', 'S', 'G');
constexpr uint32_t kFourCC_PSG1 = MakeFourCC('P', 'S', 'G', '1');

#pragma pack(push, 1)
struct DxbcFileHeader {
    uint32_t fourcc;           // 'DXBC'
    uint32_t hashValue[4];     // MD5-variant checksum
    uint32_t containerVersion; // 1
    uint32_t fileLength;       // total size in bytes
    uint32_t numChunks;
};

struct DxbcPartHeader {
    uint32_t fourcc;
    uint32_t partLength;
};

struct DxbcSigHeader {
    uint32_t paramCount;
    uint32_t paramOffset; // usually 8
};

struct DxbcSigElem24 {
    uint32_t nameOffset;
    uint32_t semanticIndex;
    uint32_t systemValueType;
    uint32_t componentType;
    uint32_t registerNum;
    uint8_t  mask;
    uint8_t  rwMask;
    uint16_t pad;
};

struct DxbcSigElem32 {
    uint32_t stream;
    uint32_t nameOffset;
    uint32_t semanticIndex;
    uint32_t systemValueType;
    uint32_t componentType;
    uint32_t registerNum;
    uint8_t  mask;
    uint8_t  rwMask;
    uint16_t pad;
    uint32_t minPrecision;
};
#pragma pack(pop)

static_assert(sizeof(DxbcFileHeader) == 32, "DxbcFileHeader must be 32 bytes");
static_assert(sizeof(DxbcPartHeader) == 8, "DxbcPartHeader must be 8 bytes");
static_assert(sizeof(DxbcSigElem24) == 24, "DxbcSigElem24 must be 24 bytes");
static_assert(sizeof(DxbcSigElem32) == 32, "DxbcSigElem32 must be 32 bytes");

// ============================================================================
// Self-contained RFC 1321 MD5 core (no external library dependency)
// ============================================================================
struct Md5Ctx {
    uint32_t a, b, c, d;
    uint8_t  buf[64];
    uint32_t bufLen;
};

inline uint32_t RotL(uint32_t x, uint32_t s) {
    return (x << s) | (x >> (32u - s));
}

void Md5Init(Md5Ctx& ctx) {
    ctx.a = 0x67452301u;
    ctx.b = 0xefcdab89u;
    ctx.c = 0x98badcfeu;
    ctx.d = 0x10325476u;
    ctx.bufLen = 0;
}

void Md5Transform(Md5Ctx& ctx, const uint8_t blockBytes[64]) {
    static constexpr uint32_t kT[64] = {
        0xd76aa478u, 0xe8c7b756u, 0x242070dbu, 0xc1bdceeeu,
        0xf57c0fafu, 0x4787c62au, 0xa8304613u, 0xfd469501u,
        0x698098d8u, 0x8b44f7afu, 0xffff5bb1u, 0x895cd7beu,
        0x6b901122u, 0xfd987193u, 0xa679438eu, 0x49b40821u,
        0xf61e2562u, 0xc040b340u, 0x265e5a51u, 0xe9b6c7aau,
        0xd62f105du, 0x02441453u, 0xd8a1e681u, 0xe7d3fbc8u,
        0x21e1cde6u, 0xc33707d6u, 0xf4d50d87u, 0x455a14edu,
        0xa9e3e905u, 0xfcefa3f8u, 0x676f02d9u, 0x8d2a4c8au,
        0xfffa3942u, 0x8771f681u, 0x6d9d6122u, 0xfde5380cu,
        0xa4beea44u, 0x4bdecfa9u, 0xf6bb4b60u, 0xbebfbc70u,
        0x289b7ec6u, 0xeaa127fau, 0xd4ef3085u, 0x04881d05u,
        0xd9d4d039u, 0xe6db99e5u, 0x1fa27cf8u, 0xc4ac5665u,
        0xf4292244u, 0x432aff97u, 0xab9423a7u, 0xfc93a039u,
        0x655b59c3u, 0x8f0ccc92u, 0xffeff47du, 0x85845dd1u,
        0x6fa87e4fu, 0xfe2ce6e0u, 0xa3014314u, 0x4e0811a1u,
        0xf7537e82u, 0xbd3af235u, 0x2ad7d2bbu, 0xeb86d391u,
    };
    static constexpr uint32_t kS[64] = {
        7, 12, 17, 22,  7, 12, 17, 22,  7, 12, 17, 22,  7, 12, 17, 22,
        5,  9, 14, 20,  5,  9, 14, 20,  5,  9, 14, 20,  5,  9, 14, 20,
        4, 11, 16, 23,  4, 11, 16, 23,  4, 11, 16, 23,  4, 11, 16, 23,
        6, 10, 15, 21,  6, 10, 15, 21,  6, 10, 15, 21,  6, 10, 15, 21,
    };

    uint32_t M[16];
    std::memcpy(M, blockBytes, 64);

    uint32_t A = ctx.a;
    uint32_t B = ctx.b;
    uint32_t C = ctx.c;
    uint32_t D = ctx.d;

    for (uint32_t i = 0; i < 64; ++i) {
        uint32_t F = 0;
        uint32_t g = 0;
        if (i < 16) {
            F = (B & C) | ((~B) & D);
            g = i;
        } else if (i < 32) {
            F = (D & B) | ((~D) & C);
            g = (5 * i + 1) & 15;
        } else if (i < 48) {
            F = B ^ C ^ D;
            g = (3 * i + 5) & 15;
        } else {
            F = C ^ (B | (~D));
            g = (7 * i) & 15;
        }

        uint32_t temp = D;
        D = C;
        C = B;
        B = B + RotL(A + F + kT[i] + M[g], kS[i]);
        A = temp;
    }

    ctx.a += A;
    ctx.b += B;
    ctx.c += C;
    ctx.d += D;
}

void Md5Update(Md5Ctx& ctx, const void* data, size_t len) {
    const auto* p = static_cast<const uint8_t*>(data);
    while (len > 0) {
        if (ctx.bufLen == 0 && len >= 64) {
            Md5Transform(ctx, p);
            p += 64;
            len -= 64;
        } else {
            size_t take = std::min<size_t>(64 - ctx.bufLen, len);
            std::memcpy(ctx.buf + ctx.bufLen, p, take);
            ctx.bufLen += static_cast<uint32_t>(take);
            p += take;
            len -= take;
            if (ctx.bufLen == 64) {
                Md5Transform(ctx, ctx.buf);
                ctx.bufLen = 0;
            }
        }
    }
}

// ============================================================================
// Plain-C SEH helper (no C++ objects with destructors inside __try)
// ============================================================================
struct RawDxbcScanResult {
    const uint8_t* base;
    uint32_t       fileLength;
    bool           found;
};

RawDxbcScanResult ScanForDxbcHeaderSEH(const uint32_t* pCode, uintptr_t scanFloor) {
    RawDxbcScanResult res = { nullptr, 0, false };

    __try {
        if (!pCode || (reinterpret_cast<uintptr_t>(pCode) & 3u) != 0) {
            return res;
        }

        const uint32_t* partPtr = pCode - 2;
        if (reinterpret_cast<uintptr_t>(partPtr) < scanFloor) {
            return res;
        }

        const uint32_t partFourCC = partPtr[0];
        const uint32_t partLen    = partPtr[1];
        if (partFourCC != kFourCC_SHDR && partFourCC != kFourCC_SHEX &&
            partFourCC != MakeFourCC('D', 'X', 'I', 'L')) {
            return res;
        }

        // Token stream starts with [versionToken, lengthInDwords, ...]
        const uint32_t codeDwords = pCode[1];
        if (codeDwords < 2 || codeDwords > (16u * 1024u * 1024u)) {
            return res;
        }
        // The D3D12 runtime's DXBC to DXIL conversion may align the
        // enclosing part to a 16-byte boundary while SizeInUint32 excludes padding.
        const uint32_t programBytes = codeDwords * 4u;
        const bool dxil = partFourCC == MakeFourCC('D', 'X', 'I', 'L');
        if (partLen != programBytes && !(dxil && partLen >= programBytes && partLen - programBytes < 16 && !(partLen & 3u))) {
            return res;
        }
        if (dxil && (codeDwords < 6 || pCode[2] != partFourCC ||
            pCode[4] < 16u || pCode[4] > programBytes - 8u ||
            pCode[5] > programBytes - 8u - pCode[4])) return res;

        const uintptr_t partAddr = reinterpret_cast<uintptr_t>(partPtr);
        const uint32_t* cursor = partPtr;

        // Scan backwards in 4-byte steps for 'DXBC'
        while (reinterpret_cast<uintptr_t>(cursor) >= scanFloor + sizeof(uint32_t)) {
            --cursor;
            if (*cursor != kFourCC_DXBC) {
                continue;
            }

            const auto* hdr = reinterpret_cast<const DxbcFileHeader*>(cursor);
            if (hdr->containerVersion != 1u) {
                continue;
            }
            if (hdr->numChunks == 0u || hdr->numChunks >= 255u) {
                continue;
            }

            const uintptr_t baseAddr = reinterpret_cast<uintptr_t>(hdr);
            const uintptr_t relPartOffset = partAddr - baseAddr;
            const uint32_t minHeaderSize = sizeof(DxbcFileHeader) + hdr->numChunks * sizeof(uint32_t);
            if (relPartOffset < minHeaderSize || relPartOffset > 0x10000000u) {
                continue;
            }
            if (hdr->fileLength < relPartOffset + sizeof(DxbcPartHeader) + partLen ||
                hdr->fileLength > 64u * 1024u * 1024u) {
                continue;
            }

            // Confirm the chunk offset table actually references our SHDR/SHEX part
            const uint32_t* chunkOffsets = reinterpret_cast<const uint32_t*>(hdr + 1);
            bool matchesChunk = false;
            bool offsetsValid = true;
            for (uint32_t i = 0; i < hdr->numChunks; ++i) {
                uint32_t off = chunkOffsets[i];
                if (off < minHeaderSize || off > hdr->fileLength - sizeof(DxbcPartHeader)) {
                    offsetsValid = false;
                    break;
                }
                if (off == static_cast<uint32_t>(relPartOffset)) {
                    matchesChunk = true;
                }
            }
            if (!offsetsValid || !matchesChunk) {
                continue;
            }

            // Verify digest (or accept zeroed hash if all chunk sizes sum within fileLength)
            uint32_t computed[4] = {};
            if (!ComputeDxbcDigest(hdr, hdr->fileLength, computed)) {
                continue;
            }

            const bool isZeroHash =
                (hdr->hashValue[0] == 0 && hdr->hashValue[1] == 0 &&
                 hdr->hashValue[2] == 0 && hdr->hashValue[3] == 0);
            const bool hashMatches =
                (std::memcmp(computed, hdr->hashValue, sizeof(computed)) == 0);

            if (hashMatches || isZeroHash) {
                res.base = reinterpret_cast<const uint8_t*>(hdr);
                res.fileLength = hdr->fileLength;
                res.found = true;
                return res;
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        res.found = false;
    }

    return res;
}

bool CopyBytesSEH(const void* src, void* dst, size_t size) {
    __try {
        std::memcpy(dst, src, size);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

const char* DefaultSemanticForSystemValue(uint32_t sv, bool isOutput, uint32_t regNum,
                                          uint32_t& outIndex) {
    outIndex = 0;
    switch (sv) {
        case 1:  return "SV_Position";
        case 2:  outIndex = regNum; return "SV_ClipDistance";
        case 3:  outIndex = regNum; return "SV_CullDistance";
        case 4:  return "SV_RenderTargetArrayIndex";
        case 5:  return "SV_ViewportArrayIndex";
        case 6:  return "SV_VertexID";
        case 7:  return "SV_PrimitiveID";
        case 8:  return "SV_InstanceID";
        case 9:  return "SV_IsFrontFace";
        case 10: return "SV_SampleIndex";
        case 11: outIndex = 0; return "SV_TessFactor";
        case 12: outIndex = 1; return "SV_TessFactor";
        case 13: outIndex = 2; return "SV_TessFactor";
        case 14: outIndex = 3; return "SV_TessFactor";
        case 15: outIndex = 0; return "SV_InsideTessFactor";
        case 16: outIndex = 1; return "SV_InsideTessFactor";
        case 17: outIndex = 0; return "SV_TessFactor";
        case 18: outIndex = 1; return "SV_TessFactor";
        case 19: outIndex = 2; return "SV_TessFactor";
        case 20: outIndex = 0; return "SV_InsideTessFactor";
        case 21: outIndex = 0; return "SV_TessFactor";
        case 22: outIndex = 1; return "SV_TessFactor";
        case 64: outIndex = regNum; return "SV_Target";
        case 65: return "SV_Depth";
        case 66: return "SV_Coverage";
        case 67: return "SV_DepthGreaterEqual";
        case 68: return "SV_DepthLessEqual";
        case 69: return "SV_StencilRef";
        case 70: return "SV_InnerCoverage";
        default:
            outIndex = regNum;
            return isOutput ? "TEXCOORD" : "TEXCOORD";
    }
}

// Builds an ISGN/OSGN/PCSG (or ISG1/OSG1/PSG1 if streams/minPrecision are used) chunk payload.
void BuildSignatureChunk(const DxbcSigEntry* entries, uint32_t count, bool isOutput,
                         uint32_t fourccV0, uint32_t fourccV1,
                         uint32_t& outFourcc, std::vector<uint8_t>& outPayload) {
    bool needV1 = false;
    for (uint32_t i = 0; i < count; ++i) {
        if (entries[i].stream != 0 || entries[i].minPrecision != 0) {
            needV1 = true;
            break;
        }
    }

    outFourcc = needV1 ? fourccV1 : fourccV0;
    const size_t elemSize = needV1 ? sizeof(DxbcSigElem32) : sizeof(DxbcSigElem24);
    const size_t tableEnd = sizeof(DxbcSigHeader) + count * elemSize;

    // Gather semantic names and their offsets
    std::vector<uint32_t> nameOffsets(count, 0);
    std::vector<uint32_t> semIndices(count, 0);
    std::vector<uint8_t> stringBlob;

    for (uint32_t i = 0; i < count; ++i) {
        const DxbcSigEntry& e = entries[i];
        std::string name = e.semanticName;
        uint32_t semIdx = e.semanticIndex;
        if (name.empty()) {
            name = DefaultSemanticForSystemValue(e.systemValue, isOutput, e.registerNum, semIdx);
        }
        nameOffsets[i] = static_cast<uint32_t>(tableEnd + stringBlob.size());
        semIndices[i] = semIdx;
        stringBlob.insert(stringBlob.end(), name.begin(), name.end());
        stringBlob.push_back(0);
    }

    // Pad string table to 4-byte alignment
    while ((stringBlob.size() & 3u) != 0) {
        stringBlob.push_back(0xAB);
    }

    outPayload.clear();
    outPayload.resize(tableEnd + stringBlob.size(), 0);

    DxbcSigHeader hdr = { count, 8u };
    std::memcpy(outPayload.data(), &hdr, sizeof(hdr));

    for (uint32_t i = 0; i < count; ++i) {
        const DxbcSigEntry& e = entries[i];
        const uint32_t compType = e.componentType ? e.componentType : 3u; // FLOAT32 default
        // DXBC spec: ISGN rwMask = AlwaysReadsMask (1 = read); OSGN rwMask = NeverWritesMask (0 = written).
        const uint8_t mask   = e.mask & 0xFu;
        const uint8_t rwMask = isOutput ? static_cast<uint8_t>((~mask) & 0xFu)
                                        : static_cast<uint8_t>((e.rwMask ? e.rwMask : mask) & mask);
        if (needV1) {
            DxbcSigElem32 el = {};
            el.stream          = e.stream;
            el.nameOffset      = nameOffsets[i];
            el.semanticIndex   = semIndices[i];
            el.systemValueType = e.systemValue;
            el.componentType   = compType;
            el.registerNum     = e.registerNum;
            el.mask            = mask;
            el.rwMask          = rwMask;
            el.minPrecision    = e.minPrecision;
            std::memcpy(outPayload.data() + sizeof(hdr) + i * sizeof(el), &el, sizeof(el));
        } else {
            DxbcSigElem24 el = {};
            el.nameOffset      = nameOffsets[i];
            el.semanticIndex   = semIndices[i];
            el.systemValueType = e.systemValue;
            el.componentType   = compType;
            el.registerNum     = e.registerNum;
            el.mask            = mask;
            el.rwMask          = rwMask;
            std::memcpy(outPayload.data() + sizeof(hdr) + i * sizeof(el), &el, sizeof(el));
        }
    }

    if (!stringBlob.empty()) {
        std::memcpy(outPayload.data() + tableEnd, stringBlob.data(), stringBlob.size());
    }
}

bool ParseSignatureFromDxbc(const void* dxbc, size_t size, uint32_t fourccV0, uint32_t fourccV1,
                            std::vector<DxbcSigParam>& outParams) {
    outParams.clear();
    if (!dxbc || size < sizeof(DxbcFileHeader)) {
        return false;
    }

    const auto* bytes = static_cast<const uint8_t*>(dxbc);
    const auto* hdr   = reinterpret_cast<const DxbcFileHeader*>(bytes);
    if (hdr->fourcc != kFourCC_DXBC || hdr->fileLength > size || hdr->numChunks >= 255u) {
        return false;
    }

    const size_t minHeader = sizeof(DxbcFileHeader) + hdr->numChunks * sizeof(uint32_t);
    if (size < minHeader) {
        return false;
    }

    const uint32_t* offsets = reinterpret_cast<const uint32_t*>(hdr + 1);
    for (uint32_t i = 0; i < hdr->numChunks; ++i) {
        uint32_t off = offsets[i];
        if (off < minHeader || off + sizeof(DxbcPartHeader) > size) {
            continue;
        }

        const auto* part = reinterpret_cast<const DxbcPartHeader*>(bytes + off);
        if (part->fourcc != fourccV0 && part->fourcc != fourccV1) {
            continue;
        }
        if (off + sizeof(DxbcPartHeader) + part->partLength > size ||
            part->partLength < sizeof(DxbcSigHeader)) {
            return false;
        }

        const uint8_t* payload = bytes + off + sizeof(DxbcPartHeader);
        const auto* sigHdr = reinterpret_cast<const DxbcSigHeader*>(payload);
        const bool isV1 = (part->fourcc == fourccV1);
        const size_t elemSize = isV1 ? sizeof(DxbcSigElem32) : sizeof(DxbcSigElem24);

        if (sigHdr->paramOffset + static_cast<size_t>(sigHdr->paramCount) * elemSize > part->partLength) {
            return false;
        }

        outParams.reserve(sigHdr->paramCount);
        for (uint32_t p = 0; p < sigHdr->paramCount; ++p) {
            const uint8_t* elemPtr = payload + sigHdr->paramOffset + p * elemSize;
            DxbcSigParam param;
            uint32_t nameOff = 0;

            if (isV1) {
                DxbcSigElem32 el = {};
                std::memcpy(&el, elemPtr, sizeof(el));
                nameOff             = el.nameOffset;
                param.stream        = el.stream;
                param.semanticIndex = el.semanticIndex;
                param.systemValue   = el.systemValueType;
                param.componentType = el.componentType;
                param.registerNum   = el.registerNum;
                param.mask          = el.mask;
                param.rwMask        = el.rwMask;
                param.minPrecision  = el.minPrecision;
            } else {
                DxbcSigElem24 el = {};
                std::memcpy(&el, elemPtr, sizeof(el));
                nameOff             = el.nameOffset;
                param.semanticIndex = el.semanticIndex;
                param.systemValue   = el.systemValueType;
                param.componentType = el.componentType;
                param.registerNum   = el.registerNum;
                param.mask          = el.mask;
                param.rwMask        = el.rwMask;
            }

            if (nameOff < part->partLength) {
                const char* nameStr = reinterpret_cast<const char*>(payload + nameOff);
                size_t maxLen = part->partLength - nameOff;
                size_t actualLen = strnlen(nameStr, maxLen);
                param.semanticName.assign(nameStr, actualLen);
            }

            outParams.push_back(std::move(param));
        }

        return true;
    }

    return false;
}

} // namespace

bool ComputeDxbcDigest(const void* dxbc, size_t size, uint32_t outDigest[4]) {
    if (!dxbc || !outDigest || size < sizeof(DxbcFileHeader)) {
        return false;
    }

    const auto* hdr = static_cast<const DxbcFileHeader*>(dxbc);
    if (hdr->fourcc != kFourCC_DXBC || hdr->fileLength != static_cast<uint32_t>(size)) {
        return false;
    }

    Md5Ctx ctx;
    Md5Init(ctx);

    const uint8_t* data = reinterpret_cast<const uint8_t*>(&hdr->containerVersion);
    const uint32_t length = static_cast<uint32_t>(size - offsetof(DxbcFileHeader, containerVersion));

    const uint32_t numBits = length * 8u;
    const uint32_t numBitsPart2 = (numBits >> 2u) | 1u;

    const uint32_t leftover = length % 64u;
    const uint32_t whole = length - leftover;
    if (whole > 0) {
        Md5Update(ctx, data, whole);
    }
    data += whole;

    uint32_t block[16] = {};
    if (leftover >= 56u) {
        Md5Update(ctx, data, leftover);
        block[0] = 0x80u;
        Md5Update(ctx, block, 64u - leftover);

        std::memset(block, 0, sizeof(block));
        block[0]  = numBits;
        block[15] = numBitsPart2;
        Md5Update(ctx, block, 64u);
    } else {
        Md5Update(ctx, &numBits, sizeof(numBits));
        if (leftover > 0) {
            Md5Update(ctx, data, leftover);
        }
        const uint32_t padBytes = 64u - leftover - 4u;
        block[0] = 0x80u;
        std::memcpy(reinterpret_cast<uint8_t*>(block) + padBytes - 4u, &numBitsPart2, 4u);
        Md5Update(ctx, block, padBytes);
    }

    outDigest[0] = ctx.a;
    outDigest[1] = ctx.b;
    outDigest[2] = ctx.c;
    outDigest[3] = ctx.d;
    return true;
}

bool HashDxbcContainer(void* dxbc, size_t size) {
    uint32_t digest[4] = {};
    if (!ComputeDxbcDigest(dxbc, size, digest)) {
        return false;
    }
    auto* hdr = static_cast<DxbcFileHeader*>(dxbc);
    std::memcpy(hdr->hashValue, digest, sizeof(digest));
    return true;
}

bool VerifyDxbcDigest(const void* dxbc, size_t size) {
    uint32_t digest[4] = {};
    if (!ComputeDxbcDigest(dxbc, size, digest)) {
        return false;
    }
    const auto* hdr = static_cast<const DxbcFileHeader*>(dxbc);
    return std::memcmp(hdr->hashValue, digest, sizeof(digest)) == 0;
}

bool RecoverFullDxbcFromPCode(const uint32_t* pCode, std::vector<uint8_t>& outDxbc) {
    outDxbc.clear();
    if (!pCode) {
        return false;
    }

    // Clamp backward scan to the containing committed region to avoid unnecessary AVs
    constexpr uintptr_t kMaxScanBack = 4u * 1024u * 1024u;
    const uintptr_t pCodeAddr = reinterpret_cast<uintptr_t>(pCode);
    uintptr_t scanFloor = (pCodeAddr > kMaxScanBack) ? (pCodeAddr - kMaxScanBack) : 0;

    MEMORY_BASIC_INFORMATION mbi = {};
    uintptr_t curAddr = pCodeAddr;
    while (curAddr > scanFloor &&
           VirtualQuery(reinterpret_cast<const void*>(curAddr), &mbi, sizeof(mbi)) == sizeof(mbi)) {
        if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_NOACCESS | PAGE_GUARD)) != 0) {
            // Do not scan below an uncommitted or inaccessible region
            const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
            if (regionEnd > scanFloor) {
                scanFloor = regionEnd;
            }
            break;
        }
        const uintptr_t regionBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
        if (regionBase <= scanFloor) {
            break;
        }
        curAddr = regionBase - 1;
    }

    RawDxbcScanResult scan = ScanForDxbcHeaderSEH(pCode, scanFloor);
    if (!scan.found || !scan.base || scan.fileLength < sizeof(DxbcFileHeader)) {
        return false;
    }

    std::vector<uint8_t> copy(scan.fileLength);
    if (!CopyBytesSEH(scan.base, copy.data(), scan.fileLength)) {
        return false;
    }

    outDxbc = std::move(copy);
    return true;
}

bool SynthesizeDxbcContainer(const uint32_t* pCode,
                             const DxbcSigEntry* inputs, uint32_t numInputs,
                             const DxbcSigEntry* outputs, uint32_t numOutputs,
                             const DxbcSigEntry* patchConsts, uint32_t numPatchConsts,
                             std::vector<uint8_t>& outDxbc) {
    outDxbc.clear();
    if (!pCode) {
        return false;
    }

    const uint32_t versionToken = pCode[0];
    const uint32_t codeDwords   = pCode[1];
    if (codeDwords < 2u || codeDwords > (16u * 1024u * 1024u)) {
        return false;
    }

    const uint32_t shaderType = (versionToken >> 16u) & 0xFFFFu;
    const uint32_t majorVer   = (versionToken >> 4u) & 0xFu;
    const bool isCompute      = (shaderType == 5u); // D3D11_SHVER_COMPUTE_SHADER

    struct ChunkEntry {
        uint32_t fourcc;
        std::vector<uint8_t> payload;
    };
    std::vector<ChunkEntry> chunks;

    if (!isCompute) {
        ChunkEntry isgn;
        BuildSignatureChunk(inputs, numInputs, false, kFourCC_ISGN, kFourCC_ISG1,
                            isgn.fourcc, isgn.payload);
        chunks.push_back(std::move(isgn));

        ChunkEntry osgn;
        BuildSignatureChunk(outputs, numOutputs, true, kFourCC_OSGN, kFourCC_OSG1,
                            osgn.fourcc, osgn.payload);
        chunks.push_back(std::move(osgn));

        if (numPatchConsts > 0 && patchConsts) {
            ChunkEntry pcsg;
            BuildSignatureChunk(patchConsts, numPatchConsts, true, kFourCC_PCSG, kFourCC_PSG1,
                                pcsg.fourcc, pcsg.payload);
            chunks.push_back(std::move(pcsg));
        }
    }

    // Shader code chunk (SHEX for SM5+, SHDR for SM4)
    {
        ChunkEntry code;
        code.fourcc = (majorVer >= 5u) ? kFourCC_SHEX : kFourCC_SHDR;
        const size_t codeBytes = static_cast<size_t>(codeDwords) * 4u;
        code.payload.resize(codeBytes);
        std::memcpy(code.payload.data(), pCode, codeBytes);
        chunks.push_back(std::move(code));
    }

    // Assemble full DXBC container
    const uint32_t numChunks = static_cast<uint32_t>(chunks.size());
    const uint32_t headerPlusTable =
        static_cast<uint32_t>(sizeof(DxbcFileHeader) + numChunks * sizeof(uint32_t));

    std::vector<uint32_t> chunkOffsets(numChunks, 0);
    uint32_t totalSize = headerPlusTable;
    for (uint32_t i = 0; i < numChunks; ++i) {
        chunkOffsets[i] = totalSize;
        totalSize += static_cast<uint32_t>(sizeof(DxbcPartHeader) + chunks[i].payload.size());
    }

    outDxbc.resize(totalSize, 0);

    DxbcFileHeader hdr = {};
    hdr.fourcc           = kFourCC_DXBC;
    hdr.containerVersion = 1u;
    hdr.fileLength       = totalSize;
    hdr.numChunks        = numChunks;
    std::memcpy(outDxbc.data(), &hdr, sizeof(hdr));
    std::memcpy(outDxbc.data() + sizeof(hdr), chunkOffsets.data(), numChunks * sizeof(uint32_t));

    for (uint32_t i = 0; i < numChunks; ++i) {
        DxbcPartHeader part = { chunks[i].fourcc, static_cast<uint32_t>(chunks[i].payload.size()) };
        uint8_t* dst = outDxbc.data() + chunkOffsets[i];
        std::memcpy(dst, &part, sizeof(part));
        if (!chunks[i].payload.empty()) {
            std::memcpy(dst + sizeof(part), chunks[i].payload.data(), chunks[i].payload.size());
        }
    }

    return HashDxbcContainer(outDxbc.data(), outDxbc.size());
}

DxbcRecoverResult RecoverOrSynthesizeDxbc(const uint32_t* pCode,
                                          const DxbcSigEntry* inputs, uint32_t numInputs,
                                          const DxbcSigEntry* outputs, uint32_t numOutputs,
                                          const DxbcSigEntry* patchConsts, uint32_t numPatchConsts) {
    DxbcRecoverResult result;
    if (RecoverFullDxbcFromPCode(pCode, result.bytecode)) {
        result.recoveredOriginal = true;
        return result;
    }

    result.recoveredOriginal = false;
    SynthesizeDxbcContainer(pCode, inputs, numInputs, outputs, numOutputs,
                            patchConsts, numPatchConsts, result.bytecode);
    return result;
}

bool ParseDxbcInputSignature(const void* dxbc, size_t size, std::vector<DxbcSigParam>& outParams) {
    return ParseSignatureFromDxbc(dxbc, size, kFourCC_ISGN, kFourCC_ISG1, outParams);
}

bool ParseDxbcOutputSignature(const void* dxbc, size_t size, std::vector<DxbcSigParam>& outParams) {
    return ParseSignatureFromDxbc(dxbc, size, kFourCC_OSGN, kFourCC_OSG1, outParams);
}

} // namespace dcf
