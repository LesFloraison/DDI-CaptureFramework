#pragma once

#include "capture/ddi11_state.h"

namespace dcf {

// Performs pure-DDI staging readback of a live buffer or non-MSAA texture into activeCap.initialResources.
// Safe against driver errors via pfnSetErrorCb shielding + SEH.
// Caller must hold dev.ctxLock (or call on immediate context thread inside Begin/End capture).
bool SnapshotResourceInitialState(DeviceContext& dev, const std::shared_ptr<ResourceRecord>& res);

// Performs pure-DDI staging readback of a Counter/Append UAV hidden counter via pfnCopyStructureCount.
bool SnapshotUavCounterInitialState(DeviceContext& dev, const std::shared_ptr<ViewRecord>& uav);

// Copy-on-First-Write hook: if currently recording and `res` existed before this capture frame
// and hasn't been snapshotted yet, snapshot its pre-frame GPU contents BEFORE forwarding the write.
void EnsurePreWriteSnapshot(DeviceContext& dev, const std::shared_ptr<ResourceRecord>& res);

// Before Draw*/Dispatch*, ensure all currently bound write targets (RTVs, DSV, UAVs, SO buffers)
// have pre-frame snapshots captured if they existed before this frame.
void EnsureBoundWriteTargetsSnapshotted(DeviceContext& dev, bool isCompute);

// At CaptureEnd, read back all referenced pre-existing resources that were NEVER written during
// the captured frame (read-only textures/buffers whose live GPU data == frame-start data).
void SnapshotReadOnlyReferencedAtCaptureEnd(DeviceContext& dev);

// Packs a D3D10_DDIARG_SUBRESOURCE_UP (which may have arbitrary SysMemPitch) into tightly packed SubresourceBytes.
bool CopySubresourceUpTightly(const ResourceRecord& res, uint32_t subresource,
                              const void* srcPtr, uint32_t srcRowPitch, uint32_t srcDepthPitch,
                              SubresourceBytes& outBytes);

} // namespace dcf
