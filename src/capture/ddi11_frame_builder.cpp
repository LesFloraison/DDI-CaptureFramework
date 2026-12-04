#include "capture/ddi11_frame_builder.h"

#include "capture/ipc_client.h"
#include "capture/ring_client.h"
#include "common/logging.h"
#include "rdc/d3d11_chunk_writer.h"
#include "rdc/rdc_writer.h"

#include <algorithm>
#include <vector>

namespace dcf {

namespace {

void BuildSubresourcePayloads(const std::vector<SubresourceBytes>& src,
                              std::vector<TextureSubresourcePayload>& dst) {
    dst.clear();
    dst.reserve(src.size());
    for (const auto& s : src) {
        TextureSubresourcePayload p = {};
        p.data       = s.data.empty() ? nullptr : s.data.data();
        p.byteLength = static_cast<uint32_t>(s.data.size());
        p.rowPitch   = s.rowPitch;
        p.depthPitch = s.depthPitch;
        dst.push_back(p);
    }
}

bool NeedsTypelessPromotion(const ActiveFrameCapture& cap, const ResourceRecord& res) {
    if (res.format == DXGI_FORMAT_UNKNOWN) return false;
    const DXGI_FORMAT typeless = ddi_conv::ToTypelessFormat(res.format);
    if (typeless == res.format) return false;

    bool hasDifferentViewFmt = false;
    for (const auto& v : cap.capturedViews) {
        if (!v || v->resourceId != res.id) continue;
        DXGI_FORMAT vFmt = DXGI_FORMAT_UNKNOWN;
        switch (v->kind) {
            case ViewKind::SRV: vFmt = v->usesV1Desc ? v->srvDesc1.Format : v->srvDesc.Format; break;
            case ViewKind::RTV: vFmt = v->usesV1Desc ? v->rtvDesc1.Format : v->rtvDesc.Format; break;
            case ViewKind::DSV: vFmt = v->dsvDesc.Format; break;
            case ViewKind::UAV: vFmt = v->usesV1Desc ? v->uavDesc1.Format : v->uavDesc.Format; break;
        }
        if (vFmt == DXGI_FORMAT_UNKNOWN) {
            // A view with UNKNOWN format requires a concrete texture format
            return false;
        }
        if (vFmt != res.format) {
            hasDifferentViewFmt = true;
        }
    }
    return hasDifferentViewFmt;
}

void EmitResourceCreation(ByteStream& stream, DeviceContext& dev, const ResourceRecord& res) {
    if (res.id == dev.activeCap.presentSwapBufferId &&
        (res.dimension == D3D10DDIRESOURCE_TEXTURE2D || res.dimension == D3D10DDIRESOURCE_TEXTURECUBE)) {
        D3D11_TEXTURE2D_DESC bbDesc = res.tex2DDesc;
        // Ensure swapchain backbuffer is replayable as RTV + SRV with no shared/GDI flags
        bbDesc.BindFlags |= D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        bbDesc.Usage = D3D11_USAGE_DEFAULT;
        bbDesc.CPUAccessFlags = 0;
        bbDesc.MiscFlags = 0;
        d3d11_rdc::WriteCreateSwapBuffer(stream, 0, res.id, bbDesc);
        return;
    }

    const bool promoteTypeless = NeedsTypelessPromotion(dev.activeCap, res);

    switch (res.dimension) {
        case D3D10DDIRESOURCE_BUFFER:
        case D3D11DDIRESOURCE_BUFFEREX: {
            const void* initPtr = nullptr;
            bool hadInit = true;

            // Priority 1: Live pre-frame GPU readback snapshot
            auto itSnap = dev.activeCap.initialResources.find(res.id);
            if (itSnap != dev.activeCap.initialResources.end() &&
                itSnap->second.valid &&
                itSnap->second.bufferBytes.size() == res.bufDesc.ByteWidth) {
                initPtr = itSnap->second.bufferBytes.data();
                hadInit = true;
            }
            // Priority 2: Immutable creation data
            else if (res.immutableBufferBytes.size() == res.bufDesc.ByteWidth) {
                initPtr = res.immutableBufferBytes.data();
                hadInit = true;
            }
            // Priority 3: CPU shadow mirror
            else if (res.cpuShadow.size() == res.bufDesc.ByteWidth) {
                initPtr = res.cpuShadow.data();
                hadInit = true;
            } else {
                // Zero-initialized buffer
                initPtr = nullptr;
                hadInit = (res.usage == D3D11_USAGE_IMMUTABLE);
            }

            d3d11_rdc::WriteCreateBuffer(stream, res.bufDesc, res.id, initPtr, hadInit);
            break;
        }

        case D3D10DDIRESOURCE_TEXTURE1D: {
            std::vector<TextureSubresourcePayload> payloads;
            const std::vector<TextureSubresourcePayload>* pInit = nullptr;
            if ((res.usage == D3D11_USAGE_IMMUTABLE ||
                 (res.createdAtCaptureEpoch != 0 && res.createdAtCaptureEpoch == dev.activeCap.epoch)) &&
                !res.immutableTexSubresources.empty()) {
                BuildSubresourcePayloads(res.immutableTexSubresources, payloads);
                pInit = &payloads;
            }
            D3D11_TEXTURE1D_DESC desc = res.tex1DDesc;
            if (promoteTypeless) desc.Format = ddi_conv::ToTypelessFormat(desc.Format);
            d3d11_rdc::WriteCreateTexture1D(stream, desc, res.id, pInit);
            break;
        }

        case D3D10DDIRESOURCE_TEXTURE2D:
        case D3D10DDIRESOURCE_TEXTURECUBE: {
            std::vector<TextureSubresourcePayload> payloads;
            const std::vector<TextureSubresourcePayload>* pInit = nullptr;
            if ((res.usage == D3D11_USAGE_IMMUTABLE ||
                 (res.createdAtCaptureEpoch != 0 && res.createdAtCaptureEpoch == dev.activeCap.epoch)) &&
                !res.immutableTexSubresources.empty()) {
                BuildSubresourcePayloads(res.immutableTexSubresources, payloads);
                pInit = &payloads;
            }
            D3D11_TEXTURE2D_DESC desc = res.tex2DDesc;
            if (promoteTypeless) desc.Format = ddi_conv::ToTypelessFormat(desc.Format);
            d3d11_rdc::WriteCreateTexture2D(stream, desc, res.id, pInit);
            break;
        }

        case D3D10DDIRESOURCE_TEXTURE3D: {
            std::vector<TextureSubresourcePayload> payloads;
            const std::vector<TextureSubresourcePayload>* pInit = nullptr;
            if ((res.usage == D3D11_USAGE_IMMUTABLE ||
                 (res.createdAtCaptureEpoch != 0 && res.createdAtCaptureEpoch == dev.activeCap.epoch)) &&
                !res.immutableTexSubresources.empty()) {
                BuildSubresourcePayloads(res.immutableTexSubresources, payloads);
                pInit = &payloads;
            }
            D3D11_TEXTURE3D_DESC desc = res.tex3DDesc;
            if (promoteTypeless) desc.Format = ddi_conv::ToTypelessFormat(desc.Format);
            d3d11_rdc::WriteCreateTexture3D(stream, desc, res.id, pInit);
            break;
        }

        default:
            break;
    }
}

void EmitViewCreation(ByteStream& stream, const ViewRecord& view) {
    switch (view.kind) {
        case ViewKind::SRV:
            if (view.usesV1Desc) {
                d3d11_rdc::WriteCreateSRV1(stream, view.resourceId, &view.srvDesc1, view.id);
            } else {
                d3d11_rdc::WriteCreateSRV(stream, view.resourceId, &view.srvDesc, view.id);
            }
            break;
        case ViewKind::RTV:
            if (view.usesV1Desc) {
                d3d11_rdc::WriteCreateRTV1(stream, view.resourceId, &view.rtvDesc1, view.id);
            } else {
                d3d11_rdc::WriteCreateRTV(stream, view.resourceId, &view.rtvDesc, view.id);
            }
            break;
        case ViewKind::DSV:
            d3d11_rdc::WriteCreateDSV(stream, view.resourceId, &view.dsvDesc, view.id);
            break;
        case ViewKind::UAV:
            if (view.usesV1Desc) {
                d3d11_rdc::WriteCreateUAV1(stream, view.resourceId, &view.uavDesc1, view.id);
            } else {
                d3d11_rdc::WriteCreateUAV(stream, view.resourceId, &view.uavDesc, view.id);
            }
            break;
    }
}

void EmitShaderCreation(ByteStream& stream, const ShaderRecord& sh) {
    if (sh.dxbc.empty()) return;

    if (sh.stage == ShaderStageKind::Geometry && sh.hasStreamOut) {
        std::vector<D3D11_SO_DECLARATION_ENTRY> entries;
        entries.reserve(sh.soDecls.size());
        for (const auto& d : sh.soDecls) {
            D3D11_SO_DECLARATION_ENTRY e = {};
            e.Stream         = d.stream;
            e.SemanticName   = d.semanticName.empty() ? nullptr : d.semanticName.c_str();
            e.SemanticIndex  = d.semanticIndex;
            e.StartComponent = d.startComponent;
            e.ComponentCount = d.componentCount;
            e.OutputSlot     = d.outputSlot;
            entries.push_back(e);
        }
        d3d11_rdc::WriteCreateGeometryShaderWithStreamOutput(
            stream,
            sh.dxbc.data(), sh.dxbc.size(),
            entries.empty() ? nullptr : entries.data(),
            static_cast<uint32_t>(entries.size()),
            sh.soBufferStrides.empty() ? nullptr : sh.soBufferStrides.data(),
            static_cast<uint32_t>(sh.soBufferStrides.size()),
            sh.soRasterizedStream,
            sh.id,
            kNullResourceId);
    } else {
        d3d11_rdc::WriteCreateShader(stream, sh.stage, sh.dxbc.data(), sh.dxbc.size(), sh.id);
    }
}

void EmitInputLayoutCreation(ByteStream& stream, InputLayoutRecord& layout) {
    EnsureInputLayoutFallbackResolved(layout);
    if (layout.signatureDxbc.empty()) return;

    std::vector<D3D11_INPUT_ELEMENT_DESC> descs;
    descs.reserve(layout.elements.size());
    for (const auto& el : layout.elements) {
        D3D11_INPUT_ELEMENT_DESC d = {};
        d.SemanticName         = el.semanticName.c_str();
        d.SemanticIndex        = el.semanticIndex;
        d.Format               = el.format;
        d.InputSlot            = el.inputSlot;
        d.AlignedByteOffset    = el.alignedByteOffset;
        d.InputSlotClass       = el.inputSlotClass;
        d.InstanceDataStepRate = el.instanceDataStepRate;
        descs.push_back(d);
    }

    d3d11_rdc::WriteCreateInputLayout(stream,
                                      descs.empty() ? nullptr : descs.data(),
                                      static_cast<uint32_t>(descs.size()),
                                      layout.signatureDxbc.data(),
                                      layout.signatureDxbc.size(),
                                      layout.id);
}

bool FlushScratch(RingStreamClient& ring, ByteStream& scratch, uint64_t& totalStreamed) {
    if (scratch.Empty()) {
        return true;
    }
    scratch.AlignTo(kRdcChunkAlignment);
    const size_t bytes = scratch.Size();
    if (!ring.WriteBytes(scratch.Data(), bytes)) {
        return false;
    }
    totalStreamed += bytes;
    scratch.Clear();
    return true;
}

} // namespace

bool AssembleAndStreamRdcCapture(DeviceContext& dev, std::wstring& outSavedPath) {
    outSavedPath.clear();
    auto& cap = dev.activeCap;

    // Make sure any referenced InputLayout that still wasn't paired tries matching captured VSs first
    for (auto& layout : cap.capturedInputLayouts) {
        if (layout && !layout->resolved) {
            for (const auto& sh : cap.capturedShaders) {
                if (sh && sh->stage == ShaderStageKind::Vertex) {
                    if (ResolveInputLayoutAgainstVS(*layout, sh.get())) {
                        break;
                    }
                }
            }
        }
    }

    LARGE_INTEGER freq = {};
    QueryPerformanceFrequency(&freq);
    const double timeFreq = (freq.QuadPart > 0) ? (static_cast<double>(freq.QuadPart) / 1000.0) : 1.0;

    RingStreamClient& ring = RingStreamClient::Get();
    const std::wstring exeName = CaptureIpcClient::Get().GetExeName();
    if (!ring.BeginSession(cap.frameNumber, cap.startQpc, timeFreq, exeName.c_str())) {
        dcf_drv::DebugLog(CaptureIpcClient::Get().GetLogLevel(), 1, "ddi11cap",
                         "RingStreamClient::BeginSession failed (is dcf_ctl daemon running?)");
        return false;
    }

    ByteStream scratch(256 * 1024);
    uint64_t totalStreamed = 0;

    auto failAbort = [&]() -> bool {
        ring.AbortSession();
        dcf_drv::DebugLog(CaptureIpcClient::Get().GetLogLevel(), 1, "ddi11cap",
                         "Streamed RDC capture aborted (sent=%llu bytes)",
                         static_cast<unsigned long long>(totalStreamed));
        return false;
    };

    // 1. DriverInit
    d3d11_rdc::WriteDriverInit(scratch, dev.initParams);
    if (!FlushScratch(ring, scratch, totalStreamed)) return failAbort();

    // 2. DeviceInitialisation
    d3d11_rdc::WriteDeviceInitialisation(scratch, dev.immediateContextId);
    if (!FlushScratch(ring, scratch, totalStreamed)) return failAbort();

    // 3. Referenced Resource Creation Chunks (strict dependency order:
    //    Resources -> Shaders -> Views -> InputLayouts -> States -> Queries)
    for (const auto& res : cap.capturedResources) {
        if (!res) continue;
        EmitResourceCreation(scratch, dev, *res);
        if (!FlushScratch(ring, scratch, totalStreamed)) return failAbort();
    }
    for (const auto& sh : cap.capturedShaders) {
        if (!sh) continue;
        EmitShaderCreation(scratch, *sh);
        if (!FlushScratch(ring, scratch, totalStreamed)) return failAbort();
    }
    for (const auto& v : cap.capturedViews) {
        if (!v) continue;
        EmitViewCreation(scratch, *v);
        if (!FlushScratch(ring, scratch, totalStreamed)) return failAbort();
    }
    for (auto& il : cap.capturedInputLayouts) {
        if (!il) continue;
        EmitInputLayoutCreation(scratch, *il);
        if (!FlushScratch(ring, scratch, totalStreamed)) return failAbort();
    }
    for (const auto& bs : cap.capturedBlendStates) {
        if (!bs) continue;
        if (bs->usesV1) d3d11_rdc::WriteCreateBlendState1(scratch, bs->desc1, bs->id);
        else            d3d11_rdc::WriteCreateBlendState(scratch, bs->desc, bs->id);
    }
    if (!FlushScratch(ring, scratch, totalStreamed)) return failAbort();

    for (const auto& ds : cap.capturedDepthStates) {
        if (ds) d3d11_rdc::WriteCreateDepthStencilState(scratch, ds->desc, ds->id);
    }
    for (const auto& rs : cap.capturedRastStates) {
        if (!rs) continue;
        if (rs->usesV2) d3d11_rdc::WriteCreateRasterizerState2(scratch, rs->desc2, rs->id);
        else            d3d11_rdc::WriteCreateRasterizerState(scratch, rs->desc, rs->id);
    }
    for (const auto& sm : cap.capturedSamplers) {
        if (sm) d3d11_rdc::WriteCreateSamplerState(scratch, sm->desc, sm->id);
    }
    for (const auto& q : cap.capturedQueries) {
        if (!q) continue;
        if (q->isPredicate) d3d11_rdc::WriteCreatePredicate(scratch, q->desc, q->id);
        else                d3d11_rdc::WriteCreateQuery(scratch, q->desc, q->id);
    }
    if (!FlushScratch(ring, scratch, totalStreamed)) return failAbort();

    // 4. InitialContents Chunks (Textures & UAV Counters; Buffers embed data directly in CreateBuffer!)
    std::vector<InitialContentsNeededEntry> initNeeded;
    for (const auto& res : cap.capturedResources) {
        if (!res) continue;
        if (res->dimension == D3D10DDIRESOURCE_BUFFER || res->dimension == D3D11DDIRESOURCE_BUFFEREX) {
            continue;
        }

        auto it = cap.initialResources.find(res->id);
        if (it != cap.initialResources.end() && it->second.valid && !it->second.texSubresources.empty()) {
            std::vector<TextureSubresourcePayload> payloads;
            BuildSubresourcePayloads(it->second.texSubresources, payloads);

            if (res->dimension == D3D10DDIRESOURCE_TEXTURE1D) {
                d3d11_rdc::WriteInitialStateTexture1D(scratch, res->id, payloads);
                initNeeded.push_back({ res->id, true });
            } else if (res->dimension == D3D10DDIRESOURCE_TEXTURE2D ||
                       res->dimension == D3D10DDIRESOURCE_TEXTURECUBE) {
                d3d11_rdc::WriteInitialStateTexture2D(scratch, res->id, payloads);
                initNeeded.push_back({ res->id, true });
            } else if (res->dimension == D3D10DDIRESOURCE_TEXTURE3D) {
                d3d11_rdc::WriteInitialStateTexture3D(scratch, res->id, payloads);
                initNeeded.push_back({ res->id, true });
            }
            if (!FlushScratch(ring, scratch, totalStreamed)) return failAbort();
        } else if (res->id == cap.presentSwapBufferId) {
            initNeeded.push_back({ res->id, false });
        }
    }

    for (const auto& kv : cap.initialUavCounters) {
        d3d11_rdc::WriteInitialStateUAV(scratch, kv.first, kv.second);
        initNeeded.push_back({ kv.first, true });
        if (!FlushScratch(ring, scratch, totalStreamed)) return failAbort();
    }

    // 5. InitialContentsList
    d3d11_rdc::WriteInitialContentsList(scratch, initNeeded);

    // 6. CaptureScope
    d3d11_rdc::WriteCaptureScope(scratch, cap.frameNumber);

    // 7. CaptureBegin (Initial Pipeline State)
    d3d11_rdc::WriteCaptureBegin(scratch, cap.startState);
    if (!FlushScratch(ring, scratch, totalStreamed)) return failAbort();

    // 8. Recorded Frame Command Stream (stream directly without copying into a giant buffer)
    if (!cap.cmdStream.Empty()) {
        cap.cmdStream.AlignTo(kRdcChunkAlignment);
        const size_t cmdBytes = cap.cmdStream.Size();
        if (!ring.WriteBytes(cap.cmdStream.Data(), cmdBytes)) {
            return failAbort();
        }
        totalStreamed += cmdBytes;
    }

    // 9. SwapchainPresent + CaptureEnd
    d3d11_rdc::WriteSwapchainPresent(scratch, dev.immediateContextId,
                                     cap.presentSyncInterval, cap.presentFlags);
    d3d11_rdc::WriteCaptureEnd(scratch, dev.immediateContextId);
    if (!FlushScratch(ring, scratch, totalStreamed)) return failAbort();

    // 10. Commit out-of-process LZ4 compression & .rdc write on dcf_ctl.exe
    const bool ok = ring.EndSession(outSavedPath);

    dcf_drv::DebugLog(CaptureIpcClient::Get().GetLogLevel(), ok ? 2 : 1, "ddi11cap",
                     "%s RDC '%ls' via ring offload (uncompressed=%llu bytes, resources=%zu, views=%zu, shaders=%zu, initStates=%zu)",
                     ok ? "Streamed" : "FAILED streaming",
                     outSavedPath.c_str(),
                     static_cast<unsigned long long>(totalStreamed),
                     cap.capturedResources.size(),
                     cap.capturedViews.size(),
                     cap.capturedShaders.size(),
                     cap.initialResources.size());
    return ok;
}

} // namespace dcf
