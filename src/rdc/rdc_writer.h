#pragma once

#include <dxgiformat.h>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace dcf {

constexpr uint32_t kRdcChunkAlignment = 64;

// Chunk flag bits matching RenderDoc serialiser.h
enum ChunkFlags : uint32_t {
    kChunkFlag_None        = 0x00000000u,
    kChunkFlag_Callstack   = 0x00010000u,
    kChunkFlag_ThreadID    = 0x00020000u,
    kChunkFlag_Duration    = 0x00040000u,
    kChunkFlag_Timestamp   = 0x00080000u,
    kChunkFlag_64BitSize   = 0x00100000u,
};

enum RdcDriverId : uint32_t {
    kRdcDriver_Unknown = 0,
    kRdcDriver_D3D11   = 1,
    kRdcDriver_D3D12   = 4,
};

enum RdcSectionType : uint32_t {
    kRdcSection_Unknown      = 0,
    kRdcSection_FrameCapture = 1,
};

enum RdcSectionFlags : uint32_t {
    kRdcSectionFlag_NoFlags        = 0x0u,
    kRdcSectionFlag_ASCIIStored    = 0x1u,
    kRdcSectionFlag_LZ4Compressed  = 0x2u,
    kRdcSectionFlag_ZstdCompressed = 0x4u,
};

// Binary stream matching RenderDoc WriteSerialiser framing exactly.
// Invariant: each chunk begins at an offset aligned to kRdcChunkAlignment (64 bytes),
// so standalone chunk ByteStreams (starting at offset 0) can be concatenated directly
// into the FrameCapture section stream without breaking internal 64-byte alignment.
class ByteStream {
public:
    ByteStream() = default;
    explicit ByteStream(size_t reserveBytes) { data_.reserve(reserveBytes); }

    void Clear() { data_.clear(); }
    size_t Size() const { return data_.size(); }
    bool Empty() const { return data_.empty(); }
    const uint8_t* Data() const { return data_.data(); }
    uint8_t* Data() { return data_.data(); }
    const std::vector<uint8_t>& Bytes() const { return data_; }
    std::vector<uint8_t> TakeBytes() { return std::move(data_); }

    void WriteRaw(const void* ptr, size_t size) {
        if (size == 0) {
            return;
        }
        const size_t oldSize = data_.size();
        data_.resize(oldSize + size);
        std::memcpy(data_.data() + oldSize, ptr, size);
    }

    template <typename T>
    void Write(const T& val) {
        static_assert(std::is_trivially_copyable_v<T>, "Write<T> requires trivially copyable T");
        WriteRaw(&val, sizeof(T));
    }

    template <typename T>
    void WriteAt(size_t offset, const T& val) {
        static_assert(std::is_trivially_copyable_v<T>, "WriteAt<T> requires trivially copyable T");
        if (offset + sizeof(T) <= data_.size()) {
            std::memcpy(data_.data() + offset, &val, sizeof(T));
        }
    }

    void WriteBool(bool v) {
        uint8_t b = v ? 1u : 0u;
        Write(b);
    }

    void AlignTo(size_t alignment) {
        const size_t rem = data_.size() % alignment;
        if (rem != 0) {
            const size_t pad = alignment - rem;
            data_.insert(data_.end(), pad, 0u);
        }
    }

    // Serialise(name, byte*&, uint64_t byteSize):
    // Always writes uint64_t byteSize, ALWAYS aligns to 64 bytes (even if size == 0!),
    // then writes byteSize raw bytes.
    void WriteByteBuffer(const void* ptr, uint64_t byteSize) {
        if (!ptr) {
            byteSize = 0;
        }
        Write<uint64_t>(byteSize);
        AlignTo(kRdcChunkAlignment);
        if (ptr && byteSize > 0) {
            WriteRaw(ptr, static_cast<size_t>(byteSize));
        }
    }

    // Serialise(name, rdcstr&): uint32_t length + UTF-8 bytes (NO null terminator)
    void WriteRdcStr(const std::string& s) {
        const uint32_t len = static_cast<uint32_t>(s.size());
        Write<uint32_t>(len);
        if (len > 0) {
            WriteRaw(s.data(), len);
        }
    }

    // Serialise(name, const char*&): int32_t length (-1 if NULL) + bytes (NO null terminator)
    void WriteCStr(const char* s) {
        if (!s) {
            Write<int32_t>(-1);
            return;
        }
        const int32_t len = static_cast<int32_t>(std::strlen(s));
        Write<int32_t>(len);
        if (len > 0) {
            WriteRaw(s, static_cast<size_t>(len));
        }
    }

    // Serialise typed dynamic or fixed array of trivially copyable scalars/IDs
    template <typename T>
    void WriteScalarArray(const T* ptr, uint64_t count) {
        if (!ptr) {
            count = 0;
        }
        Write<uint64_t>(count);
        if (ptr && count > 0) {
            WriteRaw(ptr, static_cast<size_t>(count) * sizeof(T));
        }
    }

    // Append another already-64-byte-aligned chunk stream
    void AppendAligned(const ByteStream& other) {
        AlignTo(kRdcChunkAlignment);
        WriteRaw(other.Data(), other.Size());
    }

    void AppendAligned(const std::vector<uint8_t>& chunkBytes) {
        AlignTo(kRdcChunkAlignment);
        WriteRaw(chunkBytes.data(), chunkBytes.size());
    }

private:
    std::vector<uint8_t> data_;
};

// RAII scoped chunk framing matching RenderDoc's ScopedChunk / WriteSerialiser::BeginChunk/EndChunk.
class ScopedRdcChunk {
public:
    ScopedRdcChunk(ByteStream& stream, uint32_t chunkId,
                   uint32_t threadId = 0, int64_t durationMicro = 0, int64_t timestampMicro = 0,
                   bool includeMetadata = false, bool use64BitSize = false);
    ~ScopedRdcChunk();

    ScopedRdcChunk(const ScopedRdcChunk&) = delete;
    ScopedRdcChunk& operator=(const ScopedRdcChunk&) = delete;

    void End();

private:
    ByteStream& stream_;
    size_t      sizeFieldOffset_ = 0;
    size_t      payloadStart_    = 0;
    bool        use64BitSize_    = false;
    bool        ended_           = false;
};

// Self-contained RDC v1.2 file writer ('RDOC' magic, FrameCapture D3D11 or D3D12 section).
class RdcFileWriter {
public:
    struct Thumbnail {
        uint16_t width  = 0;
        uint16_t height = 0;
        std::vector<uint8_t> jpgData;
    };

    // Writes a complete .rdc file to disk with the given FrameCapture chunk stream.
    // Supports LZ4 streaming compression (SectionFlags::LZ4Compressed, 1 MiB blocks)
    // matching RenderDoc's lz4io.cpp exactly.
    static bool WriteD3D11CaptureFile(const std::wstring& filePath,
                                      const uint8_t* frameCaptureData,
                                      size_t frameCaptureSize,
                                      uint64_t timeBase = 0,
                                      double timeFreq = 1.0,
                                      const Thumbnail* thumb = nullptr,
                                      bool compressLz4 = true);
    static bool WriteD3D12CaptureFile(const std::wstring& filePath,
                                      const uint8_t* frameCaptureData,
                                      size_t frameCaptureSize,
                                      uint64_t timeBase = 0,
                                      double timeFreq = 1.0,
                                      const Thumbnail* thumb = nullptr,
                                      bool compressLz4 = true);
};

// Incremental out-of-process streaming RDC v1.2 writer with 1 MiB ping-pong LZ4 compression.
class RdcStreamingWriter {
public:
    RdcStreamingWriter() = default;
    ~RdcStreamingWriter();

    RdcStreamingWriter(const RdcStreamingWriter&) = delete;
    RdcStreamingWriter& operator=(const RdcStreamingWriter&) = delete;

    bool Begin(const std::wstring& filePath,
               uint64_t timeBase = 0,
               double timeFreq = 1.0,
               const RdcFileWriter::Thumbnail* thumb = nullptr,
               bool compressLz4 = true,
               RdcDriverId driver = kRdcDriver_D3D11);

    bool Write(const uint8_t* data, size_t size);
    bool Finish();
    void Abort();

    uint64_t UncompressedBytes() const { return uncompressedBytes_; }
    uint64_t CompressedBytes() const { return compressedBytes_; }
    const std::wstring& FilePath() const { return filePath_; }

private:
    bool FlushBlock(size_t blockLen);
    void CleanupHandles();

    std::wstring         filePath_;
    void*                hFile_             = nullptr; // HANDLE
    void*                lz4Stream_         = nullptr; // LZ4_stream_t*
    bool                 compressLz4_       = true;
    bool                 active_            = false;
    uint64_t             sectionVersion_    = 0;
    uint64_t             secHeaderOffset_   = 0;
    uint64_t             uncompressedBytes_ = 0;
    uint64_t             compressedBytes_   = 0;
    std::vector<uint8_t> page0_;
    std::vector<uint8_t> page1_;
    std::vector<uint8_t> compBuf_;
    size_t               pageFill_          = 0;
};

// DXGI format size/pitch helpers matching RenderDoc's dxgi_common.cpp
bool     IsDxgiBlockFormat(DXGI_FORMAT fmt);
bool     IsDxgiYuvPlanarFormat(DXGI_FORMAT fmt);
uint32_t GetDxgiYuvNumRows(DXGI_FORMAT fmt, uint32_t height);
uint32_t CalcMipLevels(uint32_t width, uint32_t height, uint32_t depth);
uint32_t GetDxgiByteSize(uint32_t width, uint32_t height, uint32_t depth,
                         DXGI_FORMAT fmt, uint32_t mip);
uint32_t GetDxgiRowPitch(uint32_t width, DXGI_FORMAT fmt, uint32_t mip);

} // namespace dcf
