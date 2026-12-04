#include "capture/ddi11_state.h"

#include <algorithm>
#include <cstdio>
#include <cstring>

namespace dcf {

thread_local bool    tls_inInternalDdiCall = false;
thread_local bool    tls_suppressSetError  = false;
thread_local HRESULT tls_lastInternalError = S_OK;

DeviceContext::DeviceContext() {
    InitializeCriticalSection(&ctxLock);
    liveState.Clear();
    immediateContextId = AllocId();
}

DeviceContext::~DeviceContext() {
    DeleteCriticalSection(&ctxLock);
}

void DeviceContext::MarkReferencedResource(const std::shared_ptr<ResourceRecord>& rec) {
    if (!rec || rec->id == kNullResourceId) return;
    if (activeCap.referencedIds.insert(rec->id).second) {
        activeCap.capturedResources.push_back(rec);
    }
}

void DeviceContext::MarkReferencedView(const std::shared_ptr<ViewRecord>& rec) {
    if (!rec || rec->id == kNullResourceId) return;
    if (rec->resource) {
        MarkReferencedResource(rec->resource);
    }
    if (activeCap.referencedIds.insert(rec->id).second) {
        activeCap.capturedViews.push_back(rec);
    }
}

void DeviceContext::MarkReferencedShader(const std::shared_ptr<ShaderRecord>& rec) {
    if (!rec || rec->id == kNullResourceId) return;
    if (activeCap.referencedIds.insert(rec->id).second) {
        activeCap.capturedShaders.push_back(rec);
    }
}

void DeviceContext::MarkReferencedInputLayout(const std::shared_ptr<InputLayoutRecord>& rec) {
    if (!rec || rec->id == kNullResourceId) return;
    if (activeCap.referencedIds.insert(rec->id).second) {
        activeCap.capturedInputLayouts.push_back(rec);
    }
}

void DeviceContext::MarkReferencedBlendState(const std::shared_ptr<BlendStateRecord>& rec) {
    if (!rec || rec->id == kNullResourceId) return;
    if (activeCap.referencedIds.insert(rec->id).second) {
        activeCap.capturedBlendStates.push_back(rec);
    }
}

void DeviceContext::MarkReferencedDepthState(const std::shared_ptr<DepthStencilStateRecord>& rec) {
    if (!rec || rec->id == kNullResourceId) return;
    if (activeCap.referencedIds.insert(rec->id).second) {
        activeCap.capturedDepthStates.push_back(rec);
    }
}

void DeviceContext::MarkReferencedRastState(const std::shared_ptr<RasterizerStateRecord>& rec) {
    if (!rec || rec->id == kNullResourceId) return;
    if (activeCap.referencedIds.insert(rec->id).second) {
        activeCap.capturedRastStates.push_back(rec);
    }
}

void DeviceContext::MarkReferencedSampler(const std::shared_ptr<SamplerRecord>& rec) {
    if (!rec || rec->id == kNullResourceId) return;
    if (activeCap.referencedIds.insert(rec->id).second) {
        activeCap.capturedSamplers.push_back(rec);
    }
}

void DeviceContext::MarkReferencedQuery(const std::shared_ptr<QueryRecord>& rec) {
    if (!rec || rec->id == kNullResourceId) return;
    if (activeCap.referencedIds.insert(rec->id).second) {
        activeCap.capturedQueries.push_back(rec);
    }
}

void DeviceContext::MarkSnapshotReferenced(const D3D11PipelineStateSnapshot& st) {
    AcquireSRWLockShared(&objLock);

    auto refRes = [&](ResourceId id) {
        if (id == kNullResourceId) return;
        auto it = resourcesById.find(id);
        if (it != resourcesById.end()) MarkReferencedResource(it->second);
    };
    auto refView = [&](ResourceId id) {
        if (id == kNullResourceId) return;
        auto it = viewsById.find(id);
        if (it != viewsById.end()) MarkReferencedView(it->second);
    };
    auto refShader = [&](ResourceId id) {
        if (id == kNullResourceId) return;
        auto it = shadersById.find(id);
        if (it != shadersById.end()) MarkReferencedShader(it->second);
    };
    auto refLayout = [&](ResourceId id) {
        if (id == kNullResourceId) return;
        auto it = inputLayoutsById.find(id);
        if (it != inputLayoutsById.end()) MarkReferencedInputLayout(it->second);
    };
    auto refSampler = [&](ResourceId id) {
        if (id == kNullResourceId) return;
        auto it = samplersById.find(id);
        if (it != samplersById.end()) MarkReferencedSampler(it->second);
    };

    // IA
    refLayout(st.ia.layout);
    for (uint32_t i = 0; i < D3D11PipelineStateSnapshot::kNumVBs; ++i) {
        refRes(st.ia.vbs[i]);
    }
    refRes(st.ia.indexBuffer);

    // Shader stages
    const D3D11PipelineStateSnapshot::ShaderState* stages[6] = {
        &st.vs, &st.hs, &st.ds, &st.gs, &st.ps, &st.cs
    };
    for (const auto* s : stages) {
        refShader(s->object);
        for (uint32_t i = 0; i < D3D11PipelineStateSnapshot::kNumCBs; ++i) refRes(s->constantBuffers[i]);
        for (uint32_t i = 0; i < D3D11PipelineStateSnapshot::kNumSRVs; ++i) refView(s->srvs[i]);
        for (uint32_t i = 0; i < D3D11PipelineStateSnapshot::kNumSamplers; ++i) refSampler(s->samplers[i]);
    }

    for (uint32_t i = 0; i < D3D11PipelineStateSnapshot::kNumUAVs; ++i) refView(st.csUavs[i]);
    for (uint32_t i = 0; i < D3D11PipelineStateSnapshot::kNumSO; ++i) refRes(st.so.buffers[i]);

    // RS
    if (st.rs.state != kNullResourceId) {
        auto it = rastStatesById.find(st.rs.state);
        if (it != rastStatesById.end()) MarkReferencedRastState(it->second);
    }

    // OM
    if (st.om.depthStencilState != kNullResourceId) {
        auto it = depthStatesById.find(st.om.depthStencilState);
        if (it != depthStatesById.end()) MarkReferencedDepthState(it->second);
    }
    if (st.om.blendState != kNullResourceId) {
        auto it = blendStatesById.find(st.om.blendState);
        if (it != blendStatesById.end()) MarkReferencedBlendState(it->second);
    }
    refView(st.om.depthView);
    for (uint32_t i = 0; i < D3D11PipelineStateSnapshot::kNumRTVs; ++i) refView(st.om.renderTargets[i]);
    for (uint32_t i = 0; i < D3D11PipelineStateSnapshot::kNumUAVs; ++i) refView(st.om.uavs[i]);

    // Predicate
    if (st.predicate != kNullResourceId) {
        auto it = queriesById.find(st.predicate);
        if (it != queriesById.end()) MarkReferencedQuery(it->second);
    }

    ReleaseSRWLockShared(&objLock);
}

void DeviceContext::EnsureBoundInputLayoutResolved() {
    if (liveState.ia.layout == kNullResourceId || liveState.vs.object == kNullResourceId) {
        return;
    }

    std::shared_ptr<InputLayoutRecord> layout;
    std::shared_ptr<ShaderRecord> vs;
    AcquireSRWLockShared(&objLock);
    auto itL = inputLayoutsById.find(liveState.ia.layout);
    if (itL != inputLayoutsById.end()) layout = itL->second;
    auto itV = shadersById.find(liveState.vs.object);
    if (itV != shadersById.end()) vs = itV->second;
    ReleaseSRWLockShared(&objLock);

    if (layout && !layout->resolved && vs) {
        ResolveInputLayoutAgainstVS(*layout, vs.get());
    }
}

std::shared_ptr<ResourceRecord> DeviceContext::FindResource(void* pDrv) {
    if (!pDrv) return nullptr;
    AcquireSRWLockShared(&objLock);
    auto it = resources.find(pDrv);
    auto res = (it != resources.end()) ? it->second : nullptr;
    ReleaseSRWLockShared(&objLock);
    return res;
}

std::shared_ptr<ViewRecord> DeviceContext::FindView(void* pDrv) {
    if (!pDrv) return nullptr;
    AcquireSRWLockShared(&objLock);
    auto it = views.find(pDrv);
    auto res = (it != views.end()) ? it->second : nullptr;
    ReleaseSRWLockShared(&objLock);
    return res;
}

std::shared_ptr<ShaderRecord> DeviceContext::FindShader(void* pDrv) {
    if (!pDrv) return nullptr;
    AcquireSRWLockShared(&objLock);
    auto it = shaders.find(pDrv);
    auto res = (it != shaders.end()) ? it->second : nullptr;
    ReleaseSRWLockShared(&objLock);
    return res;
}

std::shared_ptr<InputLayoutRecord> DeviceContext::FindInputLayout(void* pDrv) {
    if (!pDrv) return nullptr;
    AcquireSRWLockShared(&objLock);
    auto it = inputLayouts.find(pDrv);
    auto res = (it != inputLayouts.end()) ? it->second : nullptr;
    ReleaseSRWLockShared(&objLock);
    return res;
}

std::shared_ptr<BlendStateRecord> DeviceContext::FindBlendState(void* pDrv) {
    if (!pDrv) return nullptr;
    AcquireSRWLockShared(&objLock);
    auto it = blendStates.find(pDrv);
    auto res = (it != blendStates.end()) ? it->second : nullptr;
    ReleaseSRWLockShared(&objLock);
    return res;
}

std::shared_ptr<DepthStencilStateRecord> DeviceContext::FindDepthState(void* pDrv) {
    if (!pDrv) return nullptr;
    AcquireSRWLockShared(&objLock);
    auto it = depthStates.find(pDrv);
    auto res = (it != depthStates.end()) ? it->second : nullptr;
    ReleaseSRWLockShared(&objLock);
    return res;
}

std::shared_ptr<RasterizerStateRecord> DeviceContext::FindRastState(void* pDrv) {
    if (!pDrv) return nullptr;
    AcquireSRWLockShared(&objLock);
    auto it = rastStates.find(pDrv);
    auto res = (it != rastStates.end()) ? it->second : nullptr;
    ReleaseSRWLockShared(&objLock);
    return res;
}

std::shared_ptr<SamplerRecord> DeviceContext::FindSampler(void* pDrv) {
    if (!pDrv) return nullptr;
    AcquireSRWLockShared(&objLock);
    auto it = samplers.find(pDrv);
    auto res = (it != samplers.end()) ? it->second : nullptr;
    ReleaseSRWLockShared(&objLock);
    return res;
}

std::shared_ptr<QueryRecord> DeviceContext::FindQuery(void* pDrv) {
    if (!pDrv) return nullptr;
    AcquireSRWLockShared(&objLock);
    auto it = queries.find(pDrv);
    auto res = (it != queries.end()) ? it->second : nullptr;
    ReleaseSRWLockShared(&objLock);
    return res;
}

// ============================================================================
// Global Registry
// ============================================================================

DdiRegistry& DdiRegistry::Get() {
    static DdiRegistry inst;
    return inst;
}

void DdiRegistry::RegisterAdapter(void* hDrvAdapter, std::shared_ptr<AdapterRecord> rec) {
    AcquireSRWLockExclusive(&lock_);
    adapters_[hDrvAdapter] = std::move(rec);
    ReleaseSRWLockExclusive(&lock_);
}

std::shared_ptr<AdapterRecord> DdiRegistry::FindAdapter(void* hDrvAdapter) {
    AcquireSRWLockShared(&lock_);
    auto it = adapters_.find(hDrvAdapter);
    auto res = (it != adapters_.end()) ? it->second : nullptr;
    ReleaseSRWLockShared(&lock_);
    return res;
}

std::shared_ptr<AdapterRecord> DdiRegistry::UnregisterAdapter(void* hDrvAdapter) {
    AcquireSRWLockExclusive(&lock_);
    std::shared_ptr<AdapterRecord> res;
    auto it = adapters_.find(hDrvAdapter);
    if (it != adapters_.end()) {
        res = std::move(it->second);
        adapters_.erase(it);
    }
    ReleaseSRWLockExclusive(&lock_);
    return res;
}

void DdiRegistry::RegisterDevice(void* hDrvDevice, void* hRTCoreLayer, std::shared_ptr<DeviceContext> ctx) {
    AcquireSRWLockExclusive(&lock_);
    devices_[hDrvDevice] = ctx;
    if (hRTCoreLayer) {
        coreLayerToDevice_[hRTCoreLayer] = std::move(ctx);
    }
    ReleaseSRWLockExclusive(&lock_);
}

std::shared_ptr<DeviceContext> DdiRegistry::FindDevice(void* hDrvDevice) {
    AcquireSRWLockShared(&lock_);
    auto it = devices_.find(hDrvDevice);
    auto res = (it != devices_.end()) ? it->second : nullptr;
    ReleaseSRWLockShared(&lock_);
    return res;
}

std::shared_ptr<DeviceContext> DdiRegistry::FindDeviceByCoreLayer(void* hRTCoreLayer) {
    AcquireSRWLockShared(&lock_);
    auto it = coreLayerToDevice_.find(hRTCoreLayer);
    auto res = (it != coreLayerToDevice_.end()) ? it->second : nullptr;
    ReleaseSRWLockShared(&lock_);
    return res;
}

std::shared_ptr<DeviceContext> DdiRegistry::UnregisterDevice(void* hDrvDevice) {
    AcquireSRWLockExclusive(&lock_);
    std::shared_ptr<DeviceContext> res;
    auto it = devices_.find(hDrvDevice);
    if (it != devices_.end()) {
        res = std::move(it->second);
        devices_.erase(it);
        if (res && res->hRTCoreLayer.handle) {
            coreLayerToDevice_.erase(res->hRTCoreLayer.handle);
        }
    }
    ReleaseSRWLockExclusive(&lock_);
    return res;
}

VOID APIENTRY Hook_SetErrorCb(D3D10DDI_HRTCORELAYER hRTCoreLayer, HRESULT hr) {
    if (tls_suppressSetError) {
        if (FAILED(hr) && SUCCEEDED(tls_lastInternalError)) {
            tls_lastInternalError = hr;
        }
        return;
    }

    auto dev = DdiRegistry::Get().FindDeviceByCoreLayer(hRTCoreLayer.handle);
    if (dev && dev->origUMCallbacks.pfnSetErrorCb) {
        dev->origUMCallbacks.pfnSetErrorCb(hRTCoreLayer, hr);
    }
}

// ============================================================================
// InputLayout Semantic Resolution (DDI InputRegister -> ISGN SemanticName/Index)
// ============================================================================

namespace {

// Minimal valid vs_4_0 SHEX token stream (just `ret`) for synthesizing a dummy VS signature blob
// when an InputLayout was never paired with a VS before capture end.
static const uint32_t kDummyVsShexTokens[] = {
    0x00010040u, // vs_4_0 (type=1, major=4, minor=0)
    3u,          // length in DWORDs
    0x0100003Eu, // OPCODE_RET (len=1, opcode=0x3E)
};

} // namespace

bool ResolveInputLayoutAgainstVS(InputLayoutRecord& layout, const ShaderRecord* vs) {
    if (!vs || vs->dxbc.empty()) {
        return false;
    }

    // Check that every non-unused element's InputRegister exists in vs->inputSigParams
    bool allMatched = true;
    for (const auto& el : layout.elements) {
        bool found = false;
        for (const auto& p : vs->inputSigParams) {
            if (p.registerNum == el.ddiInputRegister && p.systemValue == 0) {
                found = true;
                break;
            }
        }
        if (!found) {
            // Also check system values (e.g., SV_VertexID isn't in IA elements, so non-zero SV rare)
            for (const auto& p : vs->inputSigParams) {
                if (p.registerNum == el.ddiInputRegister) {
                    found = true;
                    break;
                }
            }
        }
        if (!found) {
            allMatched = false;
            break;
        }
    }

    if (!allMatched && !layout.elements.empty()) {
        return false;
    }

    for (auto& el : layout.elements) {
        for (const auto& p : vs->inputSigParams) {
            if (p.registerNum == el.ddiInputRegister) {
                el.semanticName  = p.semanticName;
                el.semanticIndex = p.semanticIndex;
                break;
            }
        }
    }

    layout.signatureDxbc = vs->dxbc;
    layout.resolved      = true;
    return true;
}

void EnsureInputLayoutFallbackResolved(InputLayoutRecord& layout) {
    if (layout.resolved && !layout.signatureDxbc.empty()) {
        return;
    }

    // Build synthetic ISGN entries matching each element's ddiInputRegister -> TEXCOORD<reg>
    std::vector<DxbcSigEntry> inputs;
    std::unordered_set<uint32_t> seenRegs;
    for (auto& el : layout.elements) {
        if (el.semanticName.empty()) {
            el.semanticName  = "TEXCOORD";
            el.semanticIndex = el.ddiInputRegister;
        }
        if (seenRegs.insert(el.ddiInputRegister).second) {
            DxbcSigEntry e = {};
            e.systemValue   = 0;
            e.registerNum   = el.ddiInputRegister;
            e.mask          = 0xFu;
            e.rwMask        = 0xFu;
            e.componentType = 3; // FLOAT32
            e.semanticName  = el.semanticName;
            e.semanticIndex = el.semanticIndex;
            inputs.push_back(std::move(e));
        }
    }

    DxbcSigEntry outPos = {};
    outPos.systemValue   = 1; // D3D_NAME_POSITION (SV_Position)
    outPos.registerNum   = 0;
    outPos.mask          = 0xFu;
    outPos.rwMask        = 0x0u;
    outPos.componentType = 3;
    outPos.semanticName  = "SV_Position";
    outPos.semanticIndex = 0;

    std::vector<uint8_t> synthDxbc;
    if (SynthesizeDxbcContainer(kDummyVsShexTokens,
                                inputs.data(), static_cast<uint32_t>(inputs.size()),
                                &outPos, 1,
                                nullptr, 0,
                                synthDxbc)) {
        layout.signatureDxbc = std::move(synthDxbc);
        layout.resolved      = true;
    }
}

} // namespace dcf
