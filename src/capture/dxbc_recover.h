#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace dcf {

// WDK-independent representation of a DDI stage I/O signature entry
// (maps 1:1 from D3D10DDIARG_SIGNATURE_ENTRY / D3D11_1DDIARG_SIGNATURE_ENTRY2).
struct DxbcSigEntry {
    uint32_t systemValue   = 0;  // D3D10_SB_NAME / D3D_NAME
    uint32_t registerNum   = 0;  // Input/Output register index
    uint8_t  mask          = 0xF; // Component mask (bits 0..3 = xyzw)
    uint8_t  rwMask        = 0xF; // Always-reads / never-writes mask
    uint32_t componentType = 3;  // D3D_REGISTER_COMPONENT_FLOAT32 = 3 (1=UINT, 2=SINT, 3=FLOAT)
    uint32_t stream        = 0;
    uint32_t minPrecision  = 0;
    std::string semanticName;    // Optional override; if empty, auto-generated from systemValue/register
    uint32_t semanticIndex = 0;
};

struct DxbcSigParam {
    std::string semanticName;
    uint32_t semanticIndex = 0;
    uint32_t systemValue   = 0;
    uint32_t componentType = 3;
    uint32_t registerNum   = 0;
    uint8_t  mask          = 0;
    uint8_t  rwMask        = 0;
    uint32_t stream        = 0;
    uint32_t minPrecision  = 0;
};

struct DxbcRecoverResult {
    std::vector<uint8_t> bytecode;
    bool recoveredOriginal = false; // true = exact original DXBC recovered; false = synthesized
};

// Computes Microsoft's DXBC MD5-variant 16-byte checksum over a DXBC container buffer.
// Buffer must be at least 32 bytes and start with 'DXBC' with fileLength == size.
bool ComputeDxbcDigest(const void* dxbc, size_t size, uint32_t outDigest[4]);

// Writes the computed DXBC MD5-variant checksum into the DXBC FileHeader::hashValue[4].
bool HashDxbcContainer(void* dxbc, size_t size);

// Verifies that header->hashValue matches ComputeDxbcDigest(dxbc, size).
bool VerifyDxbcDigest(const void* dxbc, size_t size);

// Attempts to recover the complete original DXBC container (including RDEF/ISGN/OSGN/SDBG/SPDB)
// by scanning backwards from the DDI pCode pointer (which d3d11.dll points to &SHEX + 8 inside
// the caller's original DXBC blob). Safe against unmapped memory via VirtualQuery + SEH.
bool RecoverFullDxbcFromPCode(const uint32_t* pCode, std::vector<uint8_t>& outDxbc);

// Synthesizes a valid, D3D11-loadable DXBC container (ISGN + OSGN + optional PCSG + SHDR/SHEX)
// with a valid DXBC MD5-variant checksum when the original container cannot be recovered.
bool SynthesizeDxbcContainer(const uint32_t* pCode,
                             const DxbcSigEntry* inputs, uint32_t numInputs,
                             const DxbcSigEntry* outputs, uint32_t numOutputs,
                             const DxbcSigEntry* patchConsts, uint32_t numPatchConsts,
                             std::vector<uint8_t>& outDxbc);

// Combined entry point: tries RecoverFullDxbcFromPCode first, falls back to SynthesizeDxbcContainer.
DxbcRecoverResult RecoverOrSynthesizeDxbc(const uint32_t* pCode,
                                          const DxbcSigEntry* inputs, uint32_t numInputs,
                                          const DxbcSigEntry* outputs, uint32_t numOutputs,
                                          const DxbcSigEntry* patchConsts, uint32_t numPatchConsts);

// Parses ISGN or ISG1 from a DXBC container to resolve DDI InputRegister -> (SemanticName, SemanticIndex).
bool ParseDxbcInputSignature(const void* dxbc, size_t size, std::vector<DxbcSigParam>& outParams);

// Parses OSGN or OSG1 from a DXBC container (useful for Stream-Out / diagnostics).
bool ParseDxbcOutputSignature(const void* dxbc, size_t size, std::vector<DxbcSigParam>& outParams);

} // namespace dcf
