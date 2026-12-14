#include "diagnostics.h"
#include "shaders.h"
#include <d3d12.h>
#include <d3dcompiler.h>
#include <dxgi1_6.h>
#include <wrl/client.h>
#include <atomic>
#include <memory>
#include <thread>

using Microsoft::WRL::ComPtr;
using namespace diag;
namespace {
constexpr u32 chunkMiB = 16;
constexpr u32 chunkBytes = chunkMiB * u32(MiB);
constexpr u32 pageBytes = 4096;
constexpr u32 sampleBytes = 16 + pageBytes;
constexpr DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM;
using Resource = ComPtr<ID3D12Resource>;
using Pipeline = ComPtr<ID3D12PipelineState>;
using Blob = ComPtr<ID3DBlob>;
constexpr u32 streamBatch = 3;
constexpr u32 streamSlots = 2 * streamBatch;

void check(HRESULT hr, const char* operation) {
    if (FAILED(hr)) {
        char message[512];
        sprintf_s(message, "%s failed, HRESULT 0x%08lX", operation, DWORD(hr));
        throw std::runtime_error(message);
    }
}
#define DX(call) check((call), #call)

struct Config {
    u32 width = 1920, height = 1080, seconds = 3600, mib = 512, adapter = 0;
    bool render = true, compute = true, churn = true, vsync = false;
    bool list = false, self = false, stream = false;
    u32 ramMiB = 0;
    bool parse(int argc, char** argv) {
        for (int i = 1; i < argc; ++i) {
            std::string_view arg = argv[i];
            if (arg == "--width") width = number(i, argc, argv, 320, 3840);
            else if (arg == "--height") height = number(i, argc, argv, 180, 2160);
            else if (arg == "--seconds") seconds = number(i, argc, argv, 1, 86400);
            else if (arg == "--vram-mib") mib = number(i, argc, argv, chunkMiB, 16384);
            else if (arg == "--ram-mib") ramMiB = number(i, argc, argv, chunkMiB*streamSlots, 8192);
            else if (arg == "--adapter") adapter = number(i, argc, argv, 0, 255);
            else if (arg == "--mode") {
                if (++i == argc) throw std::runtime_error("Missing --mode value");
                std::string_view mode = argv[i];
                stream = mode == "stream";
                render = stream || mode == "mixed" || mode == "render";
                compute = stream || mode == "mixed" || mode == "compute";
                if (!render && !compute) throw std::runtime_error("Use mixed, render, compute or stream");
            } else if (arg == "--steady") churn = false;
            else if (arg == "--vsync") vsync = true;
            else if (arg == "--list") list = true;
            else if (arg == "--self-test") self = true;
            else if (arg == "--help") {
                puts("GpuLoad [--mode mixed|render|compute|stream] [--adapter 0] [--seconds 3600]\n"
                     "        [--width 1920] [--height 1080] [--vram-mib 512] [--steady] [--vsync]\n"
                     "        Rendering is borderless fullscreen on the primary display. Esc stops the run.\n"
                     "        --vram-mib accepts 16 to 16384 in steps of 16. Use 10240 for 10 GiB.\n"
                     "        stream uses --ram-mib 4096 (96 to 8192 in steps of 16) and >=96 MiB VRAM.\n"
                     "        --steady keeps allocations and pipelines fixed while data still streams.\n"
                     "        --list lists hardware adapters. --self-test uses software WARP.\n"
                     "Exit 0 completed, 1 setup/API error, 2 data mismatch, 3 stopped.");
                return false;
            } else throw std::runtime_error("Unknown argument " + std::string(arg));
        }
        if (mib % chunkMiB) throw std::runtime_error("--vram-mib must be a multiple of 16");
        if (ramMiB && !stream) throw std::runtime_error("--ram-mib requires --mode stream");
        if (stream) {
            if (self) throw std::runtime_error("--self-test uses the mixed workload. Omit --mode stream.");
            if (!ramMiB) ramMiB = 4096;
            if (ramMiB % chunkMiB) throw std::runtime_error("--ram-mib must be a multiple of 16");
            if (mib < chunkMiB*streamSlots) throw std::runtime_error("Streaming requires at least 96 MiB VRAM");
        }
        if (self) {
            render = compute = true;
            width = 320;
            height = 180;
            mib = chunkMiB;
        }
        return true;
    }
};

LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_DISPLAYCHANGE || msg == WM_DPICHANGED) {
        // The guest display can resize when the App Sandbox viewer changes size.
        // Keep the swap chain at the requested workload resolution.
        SetWindowPos(hwnd, nullptr, 0, 0, GetSystemMetrics(SM_CXSCREEN), GetSystemMetrics(SM_CYSCREEN),
                     SWP_NOACTIVATE | SWP_NOZORDER);
        return 0;
    }
    if (msg == WM_CLOSE || (msg == WM_KEYDOWN && wp == VK_ESCAPE)) {
        InterlockedExchange(&stopping, 1);
        return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

void pump() {
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
}

Blob compile(const char* source, const char* entry, const char* profile, u32 variant = 0) {
    Blob result, diagnostics;
    std::string value = std::to_string(variant);
    D3D_SHADER_MACRO defines[] = {{"VARIANT",value.c_str()}, {nullptr,nullptr}};
    HRESULT hr = D3DCompile(source, strlen(source), nullptr, defines, nullptr,
                            entry, profile, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &result, &diagnostics);
    if (FAILED(hr) && diagnostics)
        throw std::runtime_error(static_cast<const char*>(diagnostics->GetBufferPointer()));
    check(hr, entry);
    return result;
}

D3D12_SHADER_BYTECODE bytecode(const Blob& blob) {
    return {blob->GetBufferPointer(), blob->GetBufferSize()};
}

// CPU reference for the embedded compute shader, using modulo-2^32 arithmetic.
u32 reference(u32 i, u32 key) {
    u32 x = (i ^ 0xa3165b29u) + key;
    x ^= x >> 16;
    x *= 0x7feb352du;
    x ^= x >> 15;
    x *= 0x846ca68bu;
    return x ^ (x >> 16);
}

Resource create(ID3D12Device* device, const D3D12_RESOURCE_DESC& desc, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES props{};
    props.Type = heap;
    props.CreationNodeMask = props.VisibleNodeMask = 1;
    Resource resource;
    DX(device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state,
                                        nullptr, IID_PPV_ARGS(&resource)));
    return resource;
}
Resource buffer(ID3D12Device* device, u32 bytes, D3D12_HEAP_TYPE heap = D3D12_HEAP_TYPE_DEFAULT) {
    D3D12_RESOURCE_DESC desc{};
    desc.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    desc.Width = bytes;
    desc.Height = desc.SampleDesc.Count = 1;
    desc.DepthOrArraySize = desc.MipLevels = 1;
    desc.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (heap == D3D12_HEAP_TYPE_DEFAULT) desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    auto state = heap == D3D12_HEAP_TYPE_UPLOAD ? D3D12_RESOURCE_STATE_GENERIC_READ :
                 heap == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST :
                 D3D12_RESOURCE_STATE_COMMON;
    return create(device, desc, heap, state);
}

#include "streaming.h"

struct Block {
    Resource resource;
    u32 key = 0;
};

class Gpu {
    Log& log;
    const Config& cfg;
    HWND window = nullptr;
    HANDLE done = nullptr;
    ComPtr<IDXGIFactory6> factory;
    ComPtr<IDXGIAdapter1> adapter;
    ComPtr<IDXGIAdapter3> budget;
    ComPtr<ID3D12Device> device;
    ComPtr<ID3D12CommandQueue> queue;
    ComPtr<ID3D12CommandAllocator> allocator;
    ComPtr<ID3D12GraphicsCommandList> commands;
    ComPtr<ID3D12Fence> fence;
    ComPtr<IDXGISwapChain3> swap;
    ComPtr<ID3D12DescriptorHeap> rtvHeap;
    D3D12_CPU_DESCRIPTOR_HANDLE rtvs[2]{};
    Resource targets[2];
    ComPtr<ID3D12RootSignature> root;
    Pipeline graphics, compute;
    Blob vs;
    std::vector<Block> blocks;
    Resource upload, errorRecord, readback, testImage;
    u64 frames = 0, verified = 0;
    u32 rebuilds = 0;
    Streaming stream;

    void selectAdapter() {
        DX(CreateDXGIFactory2(0, IID_PPV_ARGS(&factory)));
        if (cfg.self && !cfg.list) {
            DX(factory->EnumWarpAdapter(IID_PPV_ARGS(&adapter)));
            log.write("SELF_TEST WARP software only, offscreen, intentional mismatch on final pass");
            return;
        }
        u32 count = 0;
        for (UINT i = 0; ; ++i) {
            ComPtr<IDXGIAdapter1> candidate;
            HRESULT hr = factory->EnumAdapterByGpuPreference(
                i, DXGI_GPU_PREFERENCE_HIGH_PERFORMANCE, IID_PPV_ARGS(&candidate));
            if (hr == DXGI_ERROR_NOT_FOUND) break;
            check(hr, "Enumerate adapters");
            DXGI_ADAPTER_DESC1 desc{};
            DX(candidate->GetDesc1(&desc));
            if ((desc.Flags & DXGI_ADAPTER_FLAG_SOFTWARE) ||
                FAILED(D3D12CreateDevice(candidate.Get(), D3D_FEATURE_LEVEL_11_0,
                                         __uuidof(ID3D12Device), nullptr))) continue;
            char name[512]{};
            WideCharToMultiByte(CP_UTF8, 0, desc.Description, -1, name, sizeof(name), nullptr, nullptr);
            LARGE_INTEGER version{};
            candidate->CheckInterfaceSupport(__uuidof(IDXGIDevice), &version);
            log.write("ADAPTER index=%u name=\"%s\" vendor=%04X device=%04X luid=%08lX:%08lX dedicated_MiB=%llu "
                      "driver=%u.%u.%u.%u%s", count, name, desc.VendorId, desc.DeviceId,
                      DWORD(desc.AdapterLuid.HighPart), desc.AdapterLuid.LowPart,
                      desc.DedicatedVideoMemory/MiB, HIWORD(version.HighPart), LOWORD(version.HighPart),
                      HIWORD(version.LowPart), LOWORD(version.LowPart),
                      !cfg.list && count == cfg.adapter ? " SELECTED" : "");
            if (count++ == cfg.adapter) adapter = candidate;
        }
        if (!count) throw std::runtime_error("No hardware D3D12 adapter. Check GPU-PV and guest drivers.");
        if (!cfg.list && !adapter) throw std::runtime_error("Requested adapter unavailable. See --list.");
    }

    void makeTargets() {
        if (!cfg.self) {
            WNDCLASSW wc{};
            wc.hInstance = GetModuleHandleW(nullptr);
            wc.lpfnWndProc = wndProc;
            wc.lpszClassName = L"AppSandboxGpuLoad";
            wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
            if (!RegisterClassW(&wc)) throw winError("RegisterClass");
            const int width = GetSystemMetrics(SM_CXSCREEN);
            const int height = GetSystemMetrics(SM_CYSCREEN);
            window = CreateWindowW(wc.lpszClassName, L"GpuLoad | Direct3D 12 | Esc to stop",
                WS_POPUP, 0, 0, width, height, nullptr, nullptr, wc.hInstance, nullptr);
            if (!window) throw winError("CreateWindow");
            log.write("DISPLAY borderless_fullscreen=1 primary=%dx%d render=%ux%u",
                      width, height, cfg.width, cfg.height);
            DXGI_SWAP_CHAIN_DESC1 desc{};
            desc.Width = cfg.width;
            desc.Height = cfg.height;
            desc.BufferCount = 2;
            desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
            desc.Format = format;
            desc.SampleDesc.Count = 1;
            desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
            desc.Scaling = DXGI_SCALING_STRETCH;
            ComPtr<IDXGISwapChain1> sc;
            DX(factory->CreateSwapChainForHwnd(queue.Get(), window, &desc, nullptr, nullptr, &sc));
            DX(sc.As(&swap));
            DX(factory->MakeWindowAssociation(window, DXGI_MWA_NO_ALT_ENTER));
            ShowWindow(window, SW_SHOW);
        } else {
            D3D12_RESOURCE_DESC d{};
            d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            d.Width = cfg.width;
            d.Height = cfg.height;
            d.DepthOrArraySize = d.MipLevels = 1;
            d.Format = format;
            d.SampleDesc.Count = 1;
            d.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
            targets[0] = create(device.Get(), d, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COMMON);
            testImage = buffer(device.Get(), cfg.width * cfg.height * 4, D3D12_HEAP_TYPE_READBACK);
        }
        D3D12_DESCRIPTOR_HEAP_DESC heap{};
        heap.Type = D3D12_DESCRIPTOR_HEAP_TYPE_RTV;
        heap.NumDescriptors = swap ? 2 : 1;
        DX(device->CreateDescriptorHeap(&heap, IID_PPV_ARGS(&rtvHeap)));
        for (UINT i = 0; i < heap.NumDescriptors; ++i) {
            if (swap) DX(swap->GetBuffer(i, IID_PPV_ARGS(&targets[i])));
            rtvs[i] = rtvHeap->GetCPUDescriptorHandleForHeapStart();
            rtvs[i].ptr += i*device->GetDescriptorHandleIncrementSize(heap.Type);
            device->CreateRenderTargetView(targets[i].Get(), nullptr, rtvs[i]);
        }
    }
    void makeRoot() {
        D3D12_ROOT_PARAMETER params[4]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0, 0, 4};
        params[1].ParameterType = params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[2].Descriptor.ShaderRegister = 1;
        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        D3D12_ROOT_SIGNATURE_DESC desc{};
        desc.NumParameters = ARRAYSIZE(params);
        desc.pParameters = params;
        Blob data, errors;
        DX(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &data, &errors));
        DX(device->CreateRootSignature(0, data->GetBufferPointer(), data->GetBufferSize(),
                                       IID_PPV_ARGS(&root)));
    }
    void makeGraphics() {
        Blob ps = compile(renderSource, "PS", "ps_5_0", rebuilds % 64);
        D3D12_GRAPHICS_PIPELINE_STATE_DESC d{};
        d.pRootSignature = root.Get();
        d.VS = bytecode(vs);
        d.PS = bytecode(ps);
        d.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        d.NumRenderTargets = 1;
        d.RTVFormats[0] = format;
        d.SampleDesc.Count = 1;
        d.SampleMask = UINT_MAX;
        d.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        d.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        d.RasterizerState.DepthClipEnable = TRUE;
        auto& rt = d.BlendState.RenderTarget[0];
        rt.SrcBlend = rt.SrcBlendAlpha = D3D12_BLEND_ONE;
        rt.DestBlend = rt.DestBlendAlpha = D3D12_BLEND_ZERO;
        rt.BlendOp = rt.BlendOpAlpha = D3D12_BLEND_OP_ADD;
        rt.LogicOp = D3D12_LOGIC_OP_NOOP;
        rt.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
        Pipeline next;
        DX(device->CreateGraphicsPipelineState(&d, IID_PPV_ARGS(&next)));
        graphics = std::move(next);
    }
    void makeCompute() {
        Blob cs = compile(computeSource, "CS", "cs_5_0");
        D3D12_COMPUTE_PIPELINE_STATE_DESC d{};
        d.pRootSignature = root.Get();
        d.CS = bytecode(cs);
        DX(device->CreateComputePipelineState(&d, IID_PPV_ARGS(&compute)));
        upload = buffer(device.Get(), chunkBytes+16, D3D12_HEAP_TYPE_UPLOAD);
        errorRecord = buffer(device.Get(), 16);
        readback = buffer(device.Get(), sampleBytes, D3D12_HEAP_TYPE_READBACK);
        D3D12_RANGE empty{};
        void* ptr = nullptr;
        DX(upload->Map(0, &empty, &ptr));
        auto p = static_cast<u32*>(ptr);
        for (u32 i = 0; i < chunkBytes/4; ++i) p[i] = i ^ 0xa3165b29u;
        memset(p + chunkBytes/4, 0, 16);
        upload->Unmap(0, nullptr);
        blocks.resize(cfg.mib/chunkMiB);
        for (u32 i = 0; i < blocks.size(); ++i) {
            if (i % 16 == 0) {
                pump();
                if (stopped()) return;
            }
            blocks[i].resource = buffer(device.Get(), chunkBytes);
            const u32 allocated = (i + 1) * chunkMiB;
            if (allocated % 1024 == 0 || allocated == cfg.mib)
                log.write("ALLOCATED buffer_MiB=%u requested_MiB=%u", allocated, cfg.mib);
        }
    }
    void transition(const Resource& resource, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
        D3D12_RESOURCE_BARRIER b{};
        b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        b.Transition = {resource.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
        commands->ResourceBarrier(1, &b);
    }
    void draw(float seconds) {
        UINT i = swap ? swap->GetCurrentBackBufferIndex() : 0;
        transition(targets[i], D3D12_RESOURCE_STATE_PRESENT, D3D12_RESOURCE_STATE_RENDER_TARGET);
        commands->OMSetRenderTargets(1, &rtvs[i], FALSE, nullptr);
        D3D12_VIEWPORT viewport{0,0,float(cfg.width),float(cfg.height),0,1};
        D3D12_RECT rect{0,0,LONG(cfg.width),LONG(cfg.height)};
        commands->RSSetViewports(1, &viewport);
        commands->RSSetScissorRects(1, &rect);
        commands->SetGraphicsRootSignature(root.Get());
        commands->SetPipelineState(graphics.Get());
        float view[] = {seconds, float(cfg.width)/cfg.height, 1.0f/cfg.width, 1.0f/cfg.height};
        commands->SetGraphicsRoot32BitConstants(0, 4, view, 0);
        commands->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        commands->DrawInstanced(3, 1, 0, 0);
        if (cfg.self && frames == 0) {
            transition(targets[i], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
            D3D12_TEXTURE_COPY_LOCATION dest{}, src{};
            dest.pResource = testImage.Get();
            dest.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
            // The fixed self-test width of 320 gives a 256-byte aligned row pitch.
            dest.PlacedFootprint.Footprint = {format, cfg.width, cfg.height, 1, cfg.width*4};
            src.pResource = targets[i].Get();
            src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
            commands->CopyTextureRegion(&dest, 0, 0, 0, &src, nullptr);
            transition(targets[i], D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_COMMON);
        } else {
            transition(targets[i], D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PRESENT);
        }
    }
    void verifyImage() {
        D3D12_RANGE range{0, cfg.width*cfg.height*4}, empty{};
        void* ptr = nullptr;
        DX(testImage->Map(0, &range, &ptr));
        const auto* pixels = static_cast<const BYTE*>(ptr);
        u32 lo = 765, hi = 0, opaque = 0;
        for (size_t i = 0; i < range.End; i += 4) {
            const u32 light = pixels[i] + pixels[i+1] + pixels[i+2];
            lo = std::min(lo, light);
            hi = std::max(hi, light);
            opaque += pixels[i+3] == 255;
        }
        testImage->Unmap(0, &empty);
        if (opaque != cfg.width*cfg.height || hi - lo < 64)
            throw std::runtime_error("Self-test image empty or incomplete");
        log.write("RENDER_CHECK pixels=%u min_rgb_sum=%u max_rgb_sum=%u", opaque, lo, hi);
    }
    void dispatch(const Block& block, u32 key, u32 sample) {
        constexpr auto common = D3D12_RESOURCE_STATE_COMMON;
        constexpr auto uav = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
        constexpr auto src = D3D12_RESOURCE_STATE_COPY_SOURCE;
        constexpr auto dst = D3D12_RESOURCE_STATE_COPY_DEST;
        transition(errorRecord, common, dst);
        commands->CopyBufferRegion(errorRecord.Get(), 0, upload.Get(), chunkBytes, 16);
        transition(errorRecord, dst, uav);
        transition(block.resource, common, uav);
        commands->SetPipelineState(compute.Get());
        commands->SetComputeRootSignature(root.Get());
        u32 keys[] = {key, block.key, u32(cfg.self && frames == 2), 0};
        commands->SetComputeRoot32BitConstants(0, 4, keys, 0);
        commands->SetComputeRootUnorderedAccessView(1, block.resource->GetGPUVirtualAddress());
        commands->SetComputeRootUnorderedAccessView(2, errorRecord->GetGPUVirtualAddress());
        commands->SetComputeRootShaderResourceView(3, upload->GetGPUVirtualAddress());
        commands->Dispatch(chunkBytes/(256*4), 1, 1);
        transition(block.resource, uav, src);
        transition(errorRecord, uav, src);
        commands->CopyBufferRegion(readback.Get(), 0, errorRecord.Get(), 0, 16);
        commands->CopyBufferRegion(readback.Get(), 16, block.resource.Get(), sample, pageBytes);
        transition(block.resource, src, common);
        transition(errorRecord, src, common);
    }
    void submit() {
        DX(commands->Close());
        ID3D12CommandList* lists[] = {commands.Get()};
        queue->ExecuteCommandLists(1, lists);
        if (swap) DX(swap->Present(cfg.vsync ? 1 : 0, 0));
        const u64 value = frames + 1;
        DX(queue->Signal(fence.Get(), value));
        // Only the direct queue waits here. Streaming has independent fences.
        if (fence->GetCompletedValue() < value) {
            DX(fence->SetEventOnCompletion(value, done));
            u64 start = GetTickCount64();
            for (;;) {
                DWORD result = WaitForSingleObject(done, 50);
                if (result == WAIT_OBJECT_0) break;
                if (result != WAIT_TIMEOUT) throw winError("Wait for GPU");
                pump();
                if (GetTickCount64()-start >= 15000)
                    throw std::runtime_error("GPU fence timed out after 15 seconds");
            }
        }
        if (fence->GetCompletedValue() == UINT64_MAX) {
            DX(device->GetDeviceRemovedReason());
            throw std::runtime_error("GPU fence reported device removal");
        }
    }
    bool verify(u32 slot, u32 key, u32 sample) {
        D3D12_RANGE range{0,sampleBytes}, empty{};
        void* ptr = nullptr;
        DX(readback->Map(0, &range, &ptr));
        u32 words[sampleBytes/4];
        memcpy(words, ptr, sizeof(words));
        readback->Unmap(0, &empty);
        if (words[0]) {
            u32 offset = (words[0]-1)*4;
            const bool injected = cfg.self && frames == 3 && offset == pageBytes &&
                words[1] == reference(1024, blocks[slot].key) && words[2] == (words[1]^1u);
            log.write("%s GPU_COMPARE frame=%llu block=%u byte_offset=%u page_offset=%u "
                      "expected=0x%08X actual=0x%08X", injected ? "SIMULATED" : "FAIL",
                      frames, slot, offset, offset%pageBytes, words[1], words[2]);
            if (!injected) return false;
        } else if (cfg.self && frames == 3) throw std::runtime_error("Self-test missed GPU mismatch");
        for (u32 i = 0; i < pageBytes/4; ++i) {
            u32 want = reference(sample/4+i, key);
            if (words[4+i] != want) {
                log.write("FAIL CPU_READBACK frame=%llu block=%u byte_offset=%u page_offset=%u "
                          "expected=0x%08X actual=0x%08X",frames,slot,sample+4*i,4*i,want,words[4+i]);
                return false;
            }
        }
        if (blocks[slot].key) ++verified;
        blocks[slot].key = key;
        return true;
    }
    void status(double fps) {
        DXGI_QUERY_VIDEO_MEMORY_INFO local{}, shared{};
        const bool measured = budget &&
            SUCCEEDED(budget->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &local)) &&
            SUCCEEDED(budget->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_NON_LOCAL, &shared));
        char usage[180] = "video_budget=unavailable";
        if (measured)
            sprintf_s(usage, "local_MiB=%llu/%llu nonlocal_MiB=%llu/%llu",
                      local.CurrentUsage/MiB,local.Budget/MiB,shared.CurrentUsage/MiB,shared.Budget/MiB);
        if (cfg.stream) stream.progress(log);
        const u64 count = cfg.stream ? stream.verified() : verified;
        log.write("PROGRESS frames=%llu fps=%.1f verified_MiB=%llu rebuilds=%u %s %s",
                  frames, fps, count*chunkMiB, rebuilds, usage, memoryStatus().c_str());
    }
public:
    Gpu(Log& l, const Config& c) : log(l), cfg(c) {}
    ~Gpu() {
        if (done) CloseHandle(done);
        if (window) DestroyWindow(window);
    }
    void reportFailure() {
        if (device) {
            log.write("DEVICE frame=%llu removal_reason=0x%08lX", frames,
                      DWORD(device->GetDeviceRemovedReason()));
            status(0);
        }
    }
    int run() {
        if (cfg.render && !cfg.self && !cfg.list)
            SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
        selectAdapter();
        if (cfg.list) return 0;
        log.write("CONFIG render=%d compute=%d size=%ux%u buffer_MiB=%u seconds=%u churn=%d vsync=%d %s",
                  cfg.render,cfg.compute,cfg.width,cfg.height,cfg.compute ? cfg.mib : 0,
                  cfg.seconds,cfg.churn,cfg.vsync,memoryStatus().c_str());
        DX(D3D12CreateDevice(adapter.Get(), D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device)));
        adapter.As(&budget);
        D3D12_COMMAND_QUEUE_DESC queueDesc{};
        DX(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue)));
        DX(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&allocator)));
        DX(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator.Get(),
                                     nullptr, IID_PPV_ARGS(&commands)));
        DX(commands->Close());
        DX(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
        done = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        if (!done) throw winError("CreateEvent");
        makeRoot();
        if (cfg.render) {
            makeTargets();
            vs = compile(renderSource, "VS", "vs_5_0");
            makeGraphics();
        }
        const bool legacyCompute = cfg.compute && !cfg.stream;
        if (cfg.stream) stream.init(device.Get(), root.Get(), cfg, log);
        if (legacyCompute) makeCompute();
        if (stopped()) {
            log.write("STOPPED during initialization");
            return 3;
        }
        log.write("READY hardware=%d", !cfg.self);
        status(0);
        if (cfg.stream) stream.start();
        const u64 start = GetTickCount64();
        u64 last = start, count = 0, nextLog = start+5000, nextChange = start+2000;
        while (!stopped() && !stream.stopRequested()) {
            pump();
            u64 now = GetTickCount64();
            if (stopped() || (cfg.self ? frames >= 4 : now-start >= cfg.seconds*1000ull)) break;
            if (cfg.churn && (cfg.self ? frames == 2 : now >= nextChange)) {
                ++rebuilds;
                if (cfg.render) makeGraphics();
                if (legacyCompute && !cfg.self && blocks.size() > 1) {
                    // Replace only an idle, already checked allocation. No stale key.
                    auto& old = blocks[(frames + blocks.size() - 1) % blocks.size()];
                    old.resource.Reset();
                    old.key = 0;
                    old.resource = buffer(device.Get(), chunkBytes);
                }
                nextChange = now+2000;
            }
            DX(allocator->Reset());
            DX(commands->Reset(allocator.Get(), nullptr));
            u32 slot = 0, sample = 0, key = u32(frames % 0xfffffffeULL) + 1;
            if (legacyCompute) {
                slot = u32(frames%blocks.size());
                sample = u32((frames/blocks.size() + slot*73ull)%(chunkBytes/pageBytes))*pageBytes;
                dispatch(blocks[slot], key, sample);
            }
            if (cfg.render) draw(float(now-start)*0.001f);
            submit();
            if (cfg.self && frames == 0) verifyImage();
            if (legacyCompute && !verify(slot,key,sample)) return 2;
            ++frames;
            now = GetTickCount64();
            if (now-last >= 1000) {
                double fps = double(frames-count)*1000.0/double(now-last);
                if (window) {
                    wchar_t title[200];
                    swprintf_s(title, L"GpuLoad  |  %u x %u  |  %.1f FPS  |  %llu s  |  Esc to stop",
                               cfg.width,cfg.height,fps,(now-start)/1000);
                    SetWindowTextW(window,title);
                }
                if (now >= nextLog) { status(fps); nextLog = now + 5000; }
                count = frames;
                last = now;
            }
        }
        if (cfg.stream) {
            if (!stream.finish(log)) return 2;
            verified = stream.verified();
            const u32 sweep = std::max(cfg.mib, cfg.ramMiB) / chunkMiB;
            if (!stopped() && verified < sweep + u32(cfg.churn))
                throw std::runtime_error("Run too short to stream through both pools. Increase --seconds.");
        }
        const bool interrupted = stopped();
        if (!interrupted && legacyCompute && verified == 0)
            throw std::runtime_error("Run too short to revisit a GPU block. Increase --seconds.");
        log.write("%s frames=%llu verified_MiB=%llu rebuilds=%u",
                  interrupted ? "STOPPED" : cfg.self ? "SELF_TEST_PASS" : "PASS",
                  frames, verified*chunkMiB, rebuilds);
        return interrupted ? 3 : 0;
    }
};
}

int main(int argc, char** argv) {
    Log log;
    try {
        Config cfg;
        if (!cfg.parse(argc, argv)) return 0;
        if (!cfg.list) log.open(cfg.self ? "GpuLoad-test" : "GpuLoad");
        Gpu gpu(log, cfg);
        try { return gpu.run(); }
        catch (...) { gpu.reportFailure(); throw; }
    } catch (const std::exception& e) { log.error(e); return 1; }
}
