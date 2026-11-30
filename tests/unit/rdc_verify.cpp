#include <windows.h>

#include <cstdio>
#include <cstring>
#include <string>

#define RIDERDUCK_PLATFORM_WIN32
#include "api/replay/riderduck_replay.h"

REPLAY_PROGRAM_MARKER()

namespace {

void PrintActionsRecursive(const rdcarray<ActionDescription>& actions,
                           const SDFile& sdfile,
                           int depth,
                           uint32_t& drawCount,
                           uint32_t& dispatchCount,
                           uint32_t& clearCount,
                           uint32_t& copyCount,
                           uint32_t& presentCount,
                           uint32_t& lastEventId,
                           ResourceId& presentDestId) {
    for (const ActionDescription& a : actions) {
        if (a.flags & ActionFlags::Drawcall) ++drawCount;
        if (a.flags & ActionFlags::Dispatch) ++dispatchCount;
        if (a.flags & ActionFlags::Clear)    ++clearCount;
        if (a.flags & ActionFlags::Copy)     ++copyCount;
        if (a.flags & ActionFlags::Present) {
            ++presentCount;
            if (a.copyDestination != ResourceId()) {
                presentDestId = a.copyDestination;
            }
        }
        if (a.eventId > lastEventId) {
            lastEventId = a.eventId;
        }
        if (drawCount + dispatchCount + clearCount + copyCount + presentCount <= 30) {
            rdcstr name = a.GetName(sdfile);
            std::printf("  %*s[EID %u] %s (indices=%u, instances=%u, flags=0x%x)\n",
                        depth * 2, "", a.eventId, name.c_str(),
                        a.numIndices, a.numInstances, static_cast<uint32_t>(a.flags));
        }
        if (!a.children.empty()) {
            PrintActionsRecursive(a.children, sdfile, depth + 1,
                                  drawCount, dispatchCount, clearCount, copyCount, presentCount,
                                  lastEventId, presentDestId);
        }
    }
}

} // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        std::printf("Usage: rdc_verify <capture.rdc> [--save-png out.png]\n");
        return 1;
    }

    const char* rdcPath = argv[1];
    const char* savePngPath = nullptr;
    bool apiValidation = false;
    for (int i = 2; i < argc; ++i) {
        if (std::strcmp(argv[i], "--save-png") == 0 && i + 1 < argc) {
            savePngPath = argv[++i];
        } else if (std::strcmp(argv[i], "--validate") == 0) {
            apiValidation = true;
        }
    }

    // Ensure riderduck.dll directory is searchable if invoked from anywhere
    GlobalEnvironment env = {};
    rdcarray<rdcstr> args;
    RIDERDUCK_InitialiseReplay(env, args);

    ICaptureFile* cap = RIDERDUCK_OpenCaptureFile();
    if (!cap) {
        std::printf("[FAIL] RIDERDUCK_OpenCaptureFile returned NULL\n");
        RIDERDUCK_ShutdownReplay();
        return 2;
    }

    ResultDetails openRes = cap->OpenFile(rdcPath, "rdc", nullptr);
    if (!openRes.OK()) {
        std::printf("[FAIL] OpenFile('%s') failed (code=%d): %s\n",
                    rdcPath, static_cast<int>(openRes.code), (openRes.internal_msg ? openRes.internal_msg->c_str() : ""));
        cap->Shutdown();
        RIDERDUCK_ShutdownReplay();
        return 3;
    }

    std::printf("[OK] Opened '%s' (driver=%s, localReplay=%d)\n",
                rdcPath, cap->DriverName().c_str(), static_cast<int>(cap->LocalReplaySupport()));

    ReplayOptions opts;
    opts.apiValidation = apiValidation;
    rdcpair<ResultDetails, IReplayController*> replayPair = cap->OpenCapture(opts, nullptr);
    ResultDetails replayRes = replayPair.first;
    IReplayController* ctrl = replayPair.second;

    if (!replayRes.OK() || !ctrl) {
        std::printf("[FAIL] OpenCapture (GPU replay) failed (code=%d): %s\n",
                    static_cast<int>(replayRes.code), (replayRes.internal_msg ? replayRes.internal_msg->c_str() : ""));
        rdcstr logText;
        RIDERDUCK_GetLogFileContents(0, logText);
        if (!logText.empty()) {
            std::printf("--- RenderDuck Replay Log ---\n%s\n-----------------------------\n", logText.c_str());
        }
        cap->Shutdown();
        RIDERDUCK_ShutdownReplay();
        return 4;
    }
    std::printf("[OK] GPU Replay initialized cleanly via RenderDuck v1.44!\n");

    const SDFile& sdfile = ctrl->GetStructuredFile();
    const rdcarray<ActionDescription>& roots = ctrl->GetRootActions();
    uint32_t drawCount = 0, dispatchCount = 0, clearCount = 0, copyCount = 0, presentCount = 0;
    uint32_t lastEventId = 0;
    ResourceId backbufId = ResourceId();

    std::printf("Actions (showing up to 30):\n");
    PrintActionsRecursive(roots, sdfile, 0, drawCount, dispatchCount, clearCount, copyCount,
                          presentCount, lastEventId, backbufId);
    std::printf("[OK] Action totals: draws=%u, dispatches=%u, clears=%u, copies=%u, presents=%u, lastEID=%u\n",
                drawCount, dispatchCount, clearCount, copyCount, presentCount, lastEventId);

    // Find swapchain / backbuffer texture
    const rdcarray<TextureDescription>& textures = ctrl->GetTextures();
    const TextureDescription* bbTex = nullptr;
    for (const TextureDescription& t : textures) {
        if (backbufId != ResourceId() && t.resourceId == backbufId) {
            bbTex = &t;
            break;
        }
        if ((t.creationFlags & TextureCategory::SwapBuffer) != TextureCategory::NoFlags) {
            bbTex = &t;
        }
    }

    if (lastEventId > 0) {
        ctrl->SetFrameEvent(lastEventId, true);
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
                std::printf("[WARN] SaveTexture failed (code=%d): %s\n",
                            static_cast<int>(saveRes.code), (saveRes.internal_msg ? saveRes.internal_msg->c_str() : ""));
            }
        }
    } else {
        std::printf("[WARN] No swapbuffer texture found (total textures=%zu)\n", textures.size());
    }

    // Check DebugMessages from replay
    const rdcarray<DebugMessage>& msgs = ctrl->GetDebugMessages();
    if (!msgs.empty()) {
        std::printf("Replay DebugMessages (%zu):\n", msgs.size());
        for (size_t i = 0; i < msgs.size() && i < 10; ++i) {
            std::printf("  [sev=%d] %s\n", static_cast<int>(msgs[i].severity), msgs[i].description.c_str());
        }
    }

    ctrl->Shutdown();
    cap->Shutdown();
    RIDERDUCK_ShutdownReplay();

    std::printf("=== RDC GPU REPLAY VERIFICATION PASSED ===\n");
    return 0;
}
