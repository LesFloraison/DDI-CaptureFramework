#include "common/ipc_protocol.h"
#include "capture/ring_client.h"
#include "ctl/ring_sink.h"
#include "rdc/rdc_writer.h"

#include <windows.h>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {

bool VerifyFileMagicAndSize(const std::wstring& path, uint64_t expectedUncompressed, uint32_t api) {
    HANDLE hFile = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ,
                               nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
        fprintf(stderr, "FAIL: Cannot open output RDC '%ls'\n", path.c_str());
        return false;
    }

    LARGE_INTEGER fileSize = {};
    GetFileSizeEx(hFile, &fileSize);

    char header[128] = {};
    DWORD readBytes = 0;
    ReadFile(hFile, header, sizeof(header), &readBytes, nullptr);
    CloseHandle(hFile);

    // Verify the finished, patched section header as well as the file identifier.
    auto read = [&](size_t pos, auto& value) { std::memcpy(&value, header + pos, sizeof(value)); };
    uint32_t driver = 0, section = 0;
    uint64_t size = 0, version = 0;
    read(12, section);
    read(48, driver);
    if (section > sizeof(header) - 32) return false;
    read(section + 16, size);
    read(section + 24, version);
    if (size != expectedUncompressed || version != (api == 12 ? 0x20 : 0x14) ||
        driver != (api == 12 ? 4u : 1u) ||
        std::memcmp(header + 53, api == 12 ? "D3D12" : "D3D11", 6) != 0) return false;
    if (readBytes != sizeof(header) || std::memcmp(header, "RDOC", 4) != 0) {
        fprintf(stderr, "FAIL: Invalid RDOC header in '%ls'\n", path.c_str());
        return false;
    }
    if (fileSize.QuadPart <= 128) {
        fprintf(stderr, "FAIL: RDC file unexpectedly tiny (%lld bytes)\n", fileSize.QuadPart);
        return false;
    }
    printf("  [OK] Output '%ls' size=%lld bytes (from raw=%llu bytes, RDOC magic valid)\n",
           path.c_str(), fileSize.QuadPart, static_cast<unsigned long long>(expectedUncompressed));
    return true;
}

} // namespace

int main() {
    wchar_t tempDir[MAX_PATH] = {};
    GetTempPathW(MAX_PATH, tempDir);
    std::wstring outDir = std::wstring(tempDir) + L"dcf_ring_test_out";
    CreateDirectoryW(outDir.c_str(), nullptr);

    dcf_drv::DcfSharedControl ctl = {};
    ctl.magic      = dcf_drv::kSharedMagic;
    ctl.version    = dcf_drv::kSharedVersion;
    ctl.structSize = sizeof(ctl);
    wcsncpy_s(ctl.captureDir, outDir.c_str(), _TRUNCATE);

    dcf_ctl::CaptureRingSink sink;
    if (!sink.Start(&ctl)) {
        fprintf(stderr, "FAIL: CaptureRingSink::Start failed\n");
        return 1;
    }

    // Stream > 40 MiB (forces multiple wrap-arounds on the 32 MiB circular ring!)
    constexpr uint64_t kTotalTestBytes = 42ULL * 1024ULL * 1024ULL;
    constexpr size_t   kSliceSize      = 512u * 1024u;
    static_assert((kTotalTestBytes % 64) == 0, "Aligned test payload");

    std::vector<uint8_t> slice(kSliceSize);
    for (size_t i = 0; i < kSliceSize; ++i) {
        slice[i] = static_cast<uint8_t>((i * 131u + 17u) & 0xFFu);
    }

    auto& client = dcf::RingStreamClient::Get();
    if (client.BeginSession(0, 0, 1.0, nullptr, 99)) return 6;
    for (uint32_t api : {11u, 12u, 11u}) {
        if (!client.BeginSession(77, 123456ULL, 1000.0, L"test_ring_stream.exe", api)) {
            fprintf(stderr, "FAIL: RingStreamClient::BeginSession failed\n");
            sink.Stop();
            return 2;
        }

        uint64_t sent = 0;
        while (sent < kTotalTestBytes) {
            // Vary payload slightly per slice so LZ4 doesn't collapse everything identically
            slice[0] = static_cast<uint8_t>((sent >> 16) & 0xFFu);
            if (!client.WriteBytes(slice.data(), slice.size())) {
                fprintf(stderr, "FAIL: RingStreamClient::WriteBytes failed at %llu bytes\n",
                        static_cast<unsigned long long>(sent));
                client.AbortSession();
                sink.Stop();
                return 3;
            }
            sent += slice.size();
        }

        std::wstring savedPath;
        if (!client.EndSession(savedPath)) {
            fprintf(stderr, "FAIL: RingStreamClient::EndSession failed\n");
            sink.Stop();
            return 4;
        }

        bool ok = VerifyFileMagicAndSize(savedPath, kTotalTestBytes, api);
        DeleteFileW(savedPath.c_str());
        if (!ok) return 5;
    }
    RemoveDirectoryW(outDir.c_str());

    client.Shutdown();
    sink.Stop();

    printf("PASS: Multi-wrap 42 MiB ring offload & streaming LZ4 RDC test succeeded.\n");
    return 0;
}
