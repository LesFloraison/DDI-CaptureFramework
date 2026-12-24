#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>
#include "../d3d12_samples/expected.h"

#define RENDERDOC_PLATFORM_WIN32
#include "api/replay/renderdoc_replay.h"

REPLAY_PROGRAM_MARKER()

namespace {

struct Actions {
    uint32_t draws = 0, dispatches = 0, clears = 0, copies = 0, presents = 0;
    uint32_t lastEventId = 0, indexed = 0, triangles = 0, printed = 0;
    bool indirectInstances = false;
    ResourceId presented, auxiliary, depth;
};

void PrintActionsRecursive(const rdcarray<ActionDescription>& actions, const SDFile& sdfile,
                           int depth, Actions& seen) {
    for (const ActionDescription& a : actions) {
        if (a.flags & ActionFlags::Drawcall) {
            ++seen.draws;
            if (a.flags & ActionFlags::Indexed) {
                ++seen.indexed;
                if ((a.flags & ActionFlags::Indirect) && a.numIndices == 6 && a.numInstances == 2)
                    seen.indirectInstances = true;
            } else if (a.numIndices == 3 && a.numInstances > 0) {
                ++seen.triangles;
            }
            seen.auxiliary = a.outputs[1];
            seen.depth = a.depthOut;
        }
        if (a.flags & ActionFlags::Dispatch) ++seen.dispatches;
        if (a.flags & ActionFlags::Clear)    ++seen.clears;
        if (a.flags & ActionFlags::Copy)     ++seen.copies;
        if (a.flags & ActionFlags::Present) {
            ++seen.presents;
            if (a.copyDestination != ResourceId()) {
                seen.presented = a.copyDestination;
            }
        }
        if (a.eventId > seen.lastEventId) seen.lastEventId = a.eventId;
        if (seen.printed++ < 30) {
            rdcstr name = a.GetName(sdfile);
            std::printf("  %*s[EID %u] %s (indices=%u, instances=%u, flags=0x%x)\n",
                        depth * 2, "", a.eventId, name.c_str(),
                        a.numIndices, a.numInstances, static_cast<uint32_t>(a.flags));
        }
        if (!a.children.empty()) {
            PrintActionsRecursive(a.children, sdfile, depth + 1, seen);
        }
    }
}

bool CheckActions(const Actions& a, std::string_view scene) {
    if (a.presents == 0 || a.clears == 0 || a.draws == 0) return false;
    if (scene == "triangle") return a.triangles == a.draws;
    if (scene == "advanced")
        return a.indirectInstances && a.indexed >= 2 && a.dispatches && a.clears >= 3 &&
               a.auxiliary != ResourceId() && a.depth != ResourceId();
    if (scene == "hot_trigger") return a.indexed > 0;
    if (scene == "queues") return a.indexed >= 2 && a.copies >= 2;
    return false;
}

bool CheckAuxiliaryTargets(IReplayController* ctrl, const Actions& a) {
    if (a.auxiliary == ResourceId() || a.depth == ResourceId()) return false;
    const auto aux = ctrl->PickPixel(a.auxiliary, 144, 256, {}, CompType::Typeless);
    const auto z = [&](uint32_t x, uint32_t y) {
        return ctrl->PickPixel(a.depth, x, y, {}, CompType::Depth).floatValue[0];
    };
    // Inverted foreground color in MRT1, foreground/background intersection and
    // untouched corner in the D32 depth buffer.
    return std::fabs(aux.floatValue[0] * 255.f - 31.f) <= 2.f &&
           std::fabs(aux.floatValue[1] * 255.f - 175.f) <= 2.f &&
           std::fabs(aux.floatValue[2] * 255.f - 207.f) <= 2.f &&
           z(204, 256) == .25f && z(256, 256) == .75f && z(2, 2) == 1.f;
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("Usage: rdc_verify <capture.rdc> [--validate] [--warp] [--save-png out.png] "
                    "[--expect-api D3D12] [--sample triangle|advanced|hot_trigger|queues]\n");
        return 1;
    }

    const char* rdcPath = argv[1];
    const char* savePngPath = nullptr;
    bool apiValidation = false;
    bool warp = false;
    const char* expectedAPI = nullptr;
    std::string_view sample;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--save-png") == 0 && i + 1 < argc) {
            savePngPath = argv[++i];
        } else if (std::strcmp(argv[i], "--validate") == 0) {
            apiValidation = true;
        } else if (std::strcmp(argv[i], "--warp") == 0) {
            warp = true;
        } else if (std::strcmp(argv[i], "--expect-api") == 0 && i + 1 < argc) {
            expectedAPI = argv[++i];
        } else if (std::strcmp(argv[i], "--sample") == 0 && i + 1 < argc) {
            sample = argv[++i];
        } else {
            std::fprintf(stderr, "[FAIL] Unknown or incomplete option: %s\n", argv[i]);
            return 1;
        }
    }

    GlobalEnvironment env = {};
    rdcarray<rdcstr> args;
    RENDERDOC_InitialiseReplay(env, args);

    ICaptureFile* cap = RENDERDOC_OpenCaptureFile();
    if (!cap) {
        std::printf("[FAIL] RENDERDOC_OpenCaptureFile returned NULL\n");
        RENDERDOC_ShutdownReplay();
        return 2;
    }

    ResultDetails openRes = cap->OpenFile(rdcPath, "rdc", nullptr);
    if (!openRes.OK()) {
        std::printf("[FAIL] OpenFile('%s') failed (code=%d): %s\n",
                    rdcPath, static_cast<int>(openRes.code), (openRes.internal_msg ? openRes.internal_msg->c_str() : ""));
        cap->Shutdown();
        RENDERDOC_ShutdownReplay();
        return 3;
    }

    std::printf("[OK] Opened '%s' (driver=%s, localReplay=%d)\n",
                rdcPath, cap->DriverName().c_str(), static_cast<int>(cap->LocalReplaySupport()));
    if ((expectedAPI && cap->DriverName() != expectedAPI) ||
        (!sample.empty() && cap->DriverName() != "D3D12")) {
        std::fprintf(stderr, "[FAIL] Unexpected capture driver: %s\n", cap->DriverName().c_str());
        cap->Shutdown();
        RENDERDOC_ShutdownReplay();
        return 5;
    }

    ReplayOptions opts;
    opts.apiValidation = apiValidation;
    if (warp) opts.forceGPUVendor = GPUVendor::Software;
    rdcpair<ResultDetails, IReplayController*> replayPair = cap->OpenCapture(opts, nullptr);
    ResultDetails replayRes = replayPair.first;
    IReplayController* ctrl = replayPair.second;

    if (!replayRes.OK() || !ctrl) {
        std::printf("[FAIL] OpenCapture (GPU replay) failed (code=%d): %s\n",
                    static_cast<int>(replayRes.code), (replayRes.internal_msg ? replayRes.internal_msg->c_str() : ""));
        rdcstr logText;
        RENDERDOC_GetLogFileContents(0, logText);
        if (!logText.empty()) {
            std::printf("--- RenderDoc Replay Log ---\n%s\n----------------------------\n", logText.c_str());
        }
        cap->Shutdown();
        RENDERDOC_ShutdownReplay();
        return 4;
    }
    const auto api = ctrl->GetAPIProperties();
    if ((warp && api.vendor != GPUVendor::Software) ||
        (cap->DriverName() == "D3D12" && api.pipelineType != GraphicsAPI::D3D12)) {
        std::fprintf(stderr, "[FAIL] Unexpected replay API or adapter (vendor=%u).\n",
                     static_cast<unsigned>(api.vendor));
        ctrl->Shutdown();
        cap->Shutdown();
        RENDERDOC_ShutdownReplay();
        return 5;
    }
    std::printf("[OK] RenderDoc replay initialized (vendor=%u%s).\n",
                static_cast<unsigned>(api.vendor), warp ? ", WARP" : "");

    const SDFile& sdfile = ctrl->GetStructuredFile();
    const rdcarray<ActionDescription>& roots = ctrl->GetRootActions();
    Actions seen;

    std::printf("Actions (showing up to 30):\n");
    PrintActionsRecursive(roots, sdfile, 0, seen);
    const auto backbufId = seen.presented;
    std::printf("[OK] Action totals: draws=%u, dispatches=%u, clears=%u, copies=%u, presents=%u, lastEID=%u\n",
                seen.draws, seen.dispatches, seen.clears, seen.copies, seen.presents, seen.lastEventId);

    bool valid = true;
    if (!sample.empty() && !CheckActions(seen, sample)) {
        std::fprintf(stderr, "[FAIL] Missing reference scene actions.\n");
        valid = false;
    }

    // Find swapchain / backbuffer texture
    const rdcarray<TextureDescription>& textures = ctrl->GetTextures();
    const TextureDescription* bbTex = nullptr;
    for (const TextureDescription& t : textures) {
        if (backbufId != ResourceId() && t.resourceId == backbufId) {
            bbTex = &t;
            break;
        }
        if (backbufId == ResourceId() &&
            (t.creationFlags & TextureCategory::SwapBuffer) != TextureCategory::NoFlags) {
            bbTex = &t;
        }
    }

    if (seen.lastEventId > 0) {
        ctrl->SetFrameEvent(seen.lastEventId, true);
    }

    if (bbTex) {
        std::printf("[OK] Backbuffer: ResourceId=%llu, %ux%u, format=%s\n",
                    static_cast<unsigned long long>(*reinterpret_cast<const uint64_t*>(&bbTex->resourceId)),
                    bbTex->width, bbTex->height, bbTex->format.Name().c_str());

        Subresource sub = { 0, 0, 0 };
        PixelValue corner = ctrl->PickPixel(bbTex->resourceId, 2, 2, sub, CompType::Typeless);
        PixelValue center = ctrl->PickPixel(bbTex->resourceId, bbTex->width / 2, bbTex->height / 2,
                                            sub, CompType::Typeless);
        std::printf("[OK] Corner pixel (2,2): RGBA = (%.3f, %.3f, %.3f, %.3f)\n",
                    corner.floatValue[0], corner.floatValue[1], corner.floatValue[2], corner.floatValue[3]);
        std::printf("[OK] Center pixel (%u,%u): RGBA = (%.3f, %.3f, %.3f, %.3f)\n",
                    bbTex->width / 2, bbTex->height / 2,
                    center.floatValue[0], center.floatValue[1], center.floatValue[2], center.floatValue[3]);

        if (!sample.empty()) {
            const bool matches = dcf_sample::verifyPixels(sample, bbTex->width, bbTex->height,
                [&](unsigned x, unsigned y) {
                    auto p = ctrl->PickPixel(bbTex->resourceId, x, y, sub, CompType::Typeless);
                    return std::array<float, 4>{p.floatValue[0], p.floatValue[1],
                                                p.floatValue[2], p.floatValue[3]};
                });
            valid &= matches;
            if (sample == "advanced" && !CheckAuxiliaryTargets(ctrl, seen)) {
                std::fprintf(stderr, "[FAIL] Secondary render target or depth pixels differ.\n");
                valid = false;
            }
        }

        if (savePngPath) {
            TextureSave save = {};
            save.resourceId = bbTex->resourceId;
            save.destType   = FileType::PNG;
            save.mip        = 0;
            save.slice.sliceIndex = 0;
            save.alpha      = AlphaMapping::Preserve;
            ResultDetails saveRes = ctrl->SaveTexture(save, savePngPath);
            if (saveRes.OK()) {
                std::printf("[OK] Saved backbuffer PNG to '%s'\n", savePngPath);
            } else {
                valid = false;
                std::printf("[FAIL] SaveTexture failed (code=%d): %s\n",
                            static_cast<int>(saveRes.code), (saveRes.internal_msg ? saveRes.internal_msg->c_str() : ""));
            }
        }
    } else {
        if (savePngPath || !sample.empty()) valid = false;
        std::printf("[WARN] No swapbuffer texture found (total textures=%zu)\n", textures.size());
    }

    // Check DebugMessages from replay
    const rdcarray<DebugMessage>& msgs = ctrl->GetDebugMessages();
    if (!msgs.empty()) {
        std::printf("Replay DebugMessages (%zu):\n", msgs.size());
        for (const auto& msg : msgs) {
            if (apiValidation && msg.severity == MessageSeverity::High) valid = false;
        }
        for (size_t i = 0; i < msgs.size() && i < 10; ++i) {
            std::printf("  [sev=%d] %s\n", static_cast<int>(msgs[i].severity), msgs[i].description.c_str());
        }
    }

    ctrl->Shutdown();
    cap->Shutdown();
    RENDERDOC_ShutdownReplay();

    if (!valid) {
        std::fprintf(stderr, "=== RDC GPU REPLAY VERIFICATION FAILED ===\n");
        return 6;
    }
    std::printf("=== RDC GPU REPLAY VERIFICATION PASSED ===\n");
    return 0;
}
