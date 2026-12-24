#pragma once

#include "expected.h"

#include <windows.h>
#include <dxgi1_4.h>
#include <d3d12.h>
#include <wrl/client.h>

#include <cstdint>
#include <stdexcept>
#include <string>

namespace dcf_sample {

using Microsoft::WRL::ComPtr;
using Resource = ComPtr<ID3D12Resource>;
using List = ID3D12GraphicsCommandList;
constexpr DXGI_FORMAT colorFormat = DXGI_FORMAT_R8G8B8A8_UNORM;
constexpr unsigned backbufferCount = 2;

inline void check(HRESULT hr, const char* action) {
    if (FAILED(hr)) {
        char error[256];
        std::snprintf(error, sizeof(error), "%s failed (0x%08lX)", action, static_cast<ULONG>(hr));
        throw std::runtime_error(error);
    }
}

struct Options {
    unsigned frames = 1800;
    bool hidden = false;
    bool verify = false;
    bool warp = false;
    bool debug = false;
};

struct Commands {
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<List> list;

    void init(ID3D12Device* device, D3D12_COMMAND_LIST_TYPE type = D3D12_COMMAND_LIST_TYPE_DIRECT);
    List* begin();
    void end();
};

struct Queue {
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12Fence> fence;
    UINT64 value = 0;
    HANDLE event = nullptr;

    Queue() = default;
    Queue(const Queue&) = delete;
    Queue& operator=(const Queue&) = delete;
    ~Queue() { if (event) CloseHandle(event); }
    void init(ID3D12Device* device, D3D12_COMMAND_LIST_TYPE type);
    void execute(const Commands& commands);
    void signal();
    void waitFor(const Queue& other);
    void drain();
};

void transition(List* list, ID3D12Resource* resource,
                D3D12_RESOURCE_STATES before, D3D12_RESOURCE_STATES after);
Resource buffer(ID3D12Device* device, UINT64 size, D3D12_HEAP_TYPE heap,
                D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE);
Resource texture(ID3D12Device* device, UINT size, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags,
                 D3D12_RESOURCE_STATES initial, const D3D12_CLEAR_VALUE* clear = nullptr);
void* mapUpload(ID3D12Resource* resource);
ComPtr<ID3D12DescriptorHeap> makeHeap(ID3D12Device* device, D3D12_DESCRIPTOR_HEAP_TYPE type,
                                     unsigned count, bool visible = false);

struct Graphics {
    ComPtr<ID3D12Device> device;
    Queue direct;
    Commands render;
    ComPtr<IDXGISwapChain3> chain;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    Resource back[backbufferCount];
    UINT rtvStride = 0;
    Resource readback;
    Commands read;
    ComPtr<ID3D12InfoQueue> debugLog;

    Graphics(HWND hwnd, const Options& opt);
    D3D12_CPU_DESCRIPTOR_HANDLE rtv(UINT index) const;
    void verify(std::string_view scene, UINT index, ID3D12Resource* secondTarget,
                ID3D12Resource* depth, unsigned frame);
    void checkMessages();
};

void run(HWND hwnd, std::string_view scene, const Options& opt);
} // namespace dcf_sample
