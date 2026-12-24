#pragma once

#include <array>
#include <cmath>
#include <cstdio>
#include <string_view>

// Shared only by the sample's GPU readback and the offline replay verifier.
// The capture driver must have no dependency on these reference values.
namespace dcf_sample {

inline constexpr unsigned extent = 512;

template<class Pick>
bool verifyPixels(std::string_view scene, unsigned width, unsigned height, Pick pick) {
    if (width != extent || height != extent) {
        std::fprintf(stderr, "[FAIL] Expected 512x512 backbuffer, got %ux%u\n", width, height);
        return false;
    }
    bool ok = true;
    auto check = [&](unsigned x, unsigned y, int r, int g, int b) {
        const std::array<float, 4> pixel = pick(x, y);
        const int rgba[] = {r, g, b, 255};
        for (unsigned c = 0; c < 4; ++c) {
            // Input is in linear RGBA8 UNORM units, not sRGB. Also reject NaN.
            if (!(std::fabs(pixel[c] * 255.0f - rgba[c]) <= 2.0f)) {
                std::fprintf(stderr, "[FAIL] (%u,%u) expected (%d,%d,%d,255), got "
                             "(%.1f,%.1f,%.1f,%.1f)\n", x, y, r, g, b,
                             pixel[0]*255, pixel[1]*255, pixel[2]*255, pixel[3]*255);
                ok = false;
                break;
            }
        }
    };
    check(2, 2, 16, 32, 64);
    if (scene == "triangle") {
        check(256, 256, 128, 128, 64);
        check(160, 352, 64, 192, 64);
        check(352, 352, 192, 192, 64);
        check(128, 128, 16, 32, 64);
    } else if (scene == "advanced") {
        check(144, 256, 224, 80, 48);
        check(368, 256, 32, 192, 240);
        check(256, 256, 176, 96, 224);
        check(204, 256, 224, 80, 48); // The center quad should fail depth here.
        check(308, 256, 32, 192, 240);
    } else if (scene == "hot_trigger") {
        check(128, 128, 42, 42, 180);
        check(256, 256, 128, 128, 180);
        check(384, 128, 213, 42, 180);
        check(128, 384, 42, 213, 180);
    } else if (scene == "queues") {
        check(144, 256, 240, 96, 32);
        check(368, 256, 48, 160, 224);
        check(256, 256, 16, 32, 64);
    } else {
        std::fprintf(stderr, "[FAIL] Unknown D3D12 reference scene\n");
        return false;
    }
    return ok;
}

} // namespace dcf_sample
