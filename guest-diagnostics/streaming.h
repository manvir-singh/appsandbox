#pragma once

// Included by GpuLoad.cpp alongside its D3D12 helpers. Each queue owns its
// timeline. No command allocator, staging buffer or pool entry is shared
// between transfers that can be in flight at the same time.
class Streaming {
    struct Command {
        ComPtr<ID3D12CommandAllocator> allocator;
        ComPtr<ID3D12GraphicsCommandList> list;

        void init(ID3D12Device* d, D3D12_COMMAND_LIST_TYPE type) {
            DX(d->CreateCommandAllocator(type, IID_PPV_ARGS(&allocator)));
            DX(d->CreateCommandList(0, type, allocator.Get(), nullptr, IID_PPV_ARGS(&list)));
            DX(list->Close());
        }
        void begin() {
            DX(allocator->Reset());
            DX(list->Reset(allocator.Get(), nullptr));
        }
    };
    struct Engine {
        ComPtr<ID3D12CommandQueue> queue;
        ComPtr<ID3D12Fence> fence;
        u64 tail = 0;

        void init(ID3D12Device* d, D3D12_COMMAND_LIST_TYPE type) {
            D3D12_COMMAND_QUEUE_DESC desc{};
            desc.Type = type;
            DX(d->CreateCommandQueue(&desc, IID_PPV_ARGS(&queue)));
            DX(d->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence)));
        }
        void submit(Command& cmd, u64 id, const Engine* dependency = nullptr) {
            if (dependency) DX(queue->Wait(dependency->fence.Get(), id));
            ID3D12CommandList* lists[] = {cmd.list.Get()};
            queue->ExecuteCommandLists(1, lists);
            DX(queue->Signal(fence.Get(), id));
            tail = id;
        }
        u64 completed() const { return fence ? fence->GetCompletedValue() : 0; }
        void wait(u64 id, const char* name) const {
            const u64 start = GetTickCount64();
            for (;;) {
                const u64 value = completed();
                if (value == UINT64_MAX)
                    throw std::runtime_error(std::string(name) + " fence reported device removal");
                if (value >= id) return;
                if (GetTickCount64() - start >= 15000)
                    throw std::runtime_error(std::string(name) + " fence timed out at transfer " +
                                             std::to_string(id));
                Sleep(1);
            }
        }
    };
    struct Slot {
        Command send, transform, receive;
        Resource upload, readback;
        u32 salt = 0;
    };
    struct Release {
        void operator()(u32* p) const { VirtualFree(p, 0, MEM_RELEASE); }
    };
    struct Asset {
        std::unique_ptr<u32, Release> data;
        u32 seed = 0;

        void replace(u64 generation) {
            data.reset();
            data.reset(static_cast<u32*>(VirtualAlloc(nullptr, chunkBytes,
                MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE)));
            if (!data) throw winError("VirtualAlloc streaming RAM");
            seed = u32(generation) * 0x9e3779b9u;
            u32* dst = data.get();
            for (u32 i = 0; i < chunkBytes/4; ++i) dst[i] = (i ^ 0xa3165b29u) + seed;
        }
    };

    ID3D12Device* device = nullptr;
    ID3D12RootSignature* root = nullptr;
    Pipeline pipeline;
    Engine uploads, compute, downloads;
    Slot slots[streamSlots];
    std::vector<Asset> ram;
    std::vector<Resource> vram;
    bool churn = true;
    std::thread worker;
    std::atomic<bool> quit{false};
    std::atomic<u64> submitted{0}, checked{0}, ramReplaced{0}, vramReplaced{0};
    std::exception_ptr error;
    char mismatch[512]{};

    void prepare(u64 id) {
        Slot& slot = slots[(id-1) % streamSlots];
        const auto& asset = ram[(id-1) % ram.size()];
        auto& gpu = vram[(id-1) % vram.size()];
        // Leave written buffers allocated until the next sweep. The pool
        // sizes are at least streamSlots, so the prior owner has retired.
        if (churn && id > vram.size()) {
            gpu.Reset();
            gpu = buffer(device, chunkBytes);
            ++vramReplaced;
        }
        D3D12_RANGE empty{};
        void* dst = nullptr;
        DX(slot.upload->Map(0, &empty, &dst));
        memcpy(dst, asset.data.get(), chunkBytes);
        slot.upload->Unmap(0, nullptr);
        slot.salt = u32(id) * 0x85ebca6bu;

        // COPY queues implicitly promote COMMON buffers to copy states.
        // They decay back to COMMON at the ExecuteCommandLists boundary.
        slot.send.begin();
        slot.send.list->CopyBufferRegion(gpu.Get(), 0, slot.upload.Get(), 0, chunkBytes);
        DX(slot.send.list->Close());

        slot.transform.begin();
        auto* list = slot.transform.list.Get();
        D3D12_RESOURCE_BARRIER barrier{};
        barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
        barrier.Transition = {gpu.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES,
                              D3D12_RESOURCE_STATE_COMMON, D3D12_RESOURCE_STATE_UNORDERED_ACCESS};
        list->ResourceBarrier(1, &barrier);
        list->SetPipelineState(pipeline.Get());
        list->SetComputeRootSignature(root);
        list->SetComputeRoot32BitConstant(0, slot.salt, 0);
        list->SetComputeRootUnorderedAccessView(1, gpu->GetGPUVirtualAddress());
        list->Dispatch(chunkBytes/(256*4), 1, 1);
        std::swap(barrier.Transition.StateBefore, barrier.Transition.StateAfter);
        list->ResourceBarrier(1, &barrier);
        DX(list->Close());

        slot.receive.begin();
        slot.receive.list->CopyBufferRegion(slot.readback.Get(), 0, gpu.Get(), 0, chunkBytes);
        DX(slot.receive.list->Close());
    }

    bool retire(u64 id, bool refill) {
        downloads.wait(id, "Download");
        const Slot& slot = slots[(id-1) % streamSlots];
        const u32 ramIndex = u32((id-1) % ram.size());
        Asset& asset = ram[ramIndex];
        D3D12_RANGE range{0, chunkBytes}, empty{};
        void* ptr = nullptr;
        DX(slot.readback->Map(0, &range, &ptr));
        const auto* words = static_cast<const u32*>(ptr);
        // Recompute from the seed, never from the potentially changed asset.
        const u32 key = asset.seed + slot.salt;
        for (u32 i = 0; i < chunkBytes/4; ++i) {
            const u32 expected = reference(i, key);
            if (words[i] == expected) continue;
            const u32 source = asset.data.get()[i];
            const u32 original = (i ^ 0xa3165b29u) + asset.seed;
            sprintf_s(mismatch, "FAIL STREAM_%s transfer=%llu ram_block=%u gpu_block=%u "
                      "byte_offset=%u page_offset=%u expected=0x%08X actual=0x%08X "
                      "source_expected=0x%08X source_now=0x%08X",
                      source == original ? "READBACK" : "SOURCE", id, ramIndex,
                      u32((id-1) % vram.size()), 4*i, (4*i)%pageBytes, expected, words[i],
                      original, source);
            break;
        }
        slot.readback->Unmap(0, &empty);
        if (mismatch[0]) return false;
        ++checked;
        if (churn && refill) {
            asset.replace(id + ram.size());
            ++ramReplaced;
        }
        return true;
    }

    void run() noexcept {
        try {
            u64 sent = 0, retired = 0;
            while (!quit && !stopped()) {
                // Double-buffer the batches. While the GPU works on one,
                // the CPU can verify and refill the previous one.
                while (sent - retired + streamBatch > streamSlots) {
                    if (!retire(++retired, true)) { quit = true; break; }
                }
                if (quit || stopped()) break;
                for (u32 i = 1; i <= streamBatch; ++i) prepare(sent+i);
                if (quit || stopped()) break;
                for (u32 i = 0; i < streamBatch; ++i) {
                    const u64 id = ++sent;
                    Slot& slot = slots[(id-1) % streamSlots];
                    uploads.submit(slot.send, id);
                    compute.submit(slot.transform, id, &uploads);
                    downloads.submit(slot.receive, id, &compute);
                    submitted = sent;
                }
            }
            while (!mismatch[0] && retired < sent) retire(++retired, false);
            if (mismatch[0]) downloads.wait(sent, "Drain");
        } catch (...) {
            error = std::current_exception();
            quit = true;
            // Submission may have failed between stages. Keep each list
            // and resource alive until its last successfully signaled use.
            for (const auto* engine : {&uploads, &compute, &downloads}) {
                try { engine->wait(engine->tail, "Drain"); } catch (...) {}
            }
        }
    }

    void join() {
        quit = true;
        if (worker.joinable()) worker.join();
    }
public:
    ~Streaming() { join(); }
    void init(ID3D12Device* d, ID3D12RootSignature* signature, const Config& cfg, Log& log) {
        device = d;
        root = signature;
        churn = cfg.churn;
        log.write("STREAM ram_MiB=%u buffer_MiB=%u staging_MiB=%u batch=%u slots=%u "
                  "queues=direct,upload,compute,download churn=%d", cfg.ramMiB, cfg.mib,
                  2*streamSlots*chunkMiB, streamBatch, streamSlots, churn);
        Blob shader = compile(computeSource, "StreamCS", "cs_5_0");
        D3D12_COMPUTE_PIPELINE_STATE_DESC desc{};
        desc.pRootSignature = root;
        desc.CS = bytecode(shader);
        DX(device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pipeline)));
        uploads.init(device, D3D12_COMMAND_LIST_TYPE_COPY);
        compute.init(device, D3D12_COMMAND_LIST_TYPE_COMPUTE);
        downloads.init(device, D3D12_COMMAND_LIST_TYPE_COPY);
        for (auto& slot : slots) {
            slot.send.init(device, D3D12_COMMAND_LIST_TYPE_COPY);
            slot.transform.init(device, D3D12_COMMAND_LIST_TYPE_COMPUTE);
            slot.receive.init(device, D3D12_COMMAND_LIST_TYPE_COPY);
            slot.upload = buffer(device, chunkBytes, D3D12_HEAP_TYPE_UPLOAD);
            slot.readback = buffer(device, chunkBytes, D3D12_HEAP_TYPE_READBACK);
        }
        ram.resize(cfg.ramMiB/chunkMiB);
        vram.resize(cfg.mib/chunkMiB);
        for (u32 i = 0; i < ram.size(); ++i) {
            pump();
            if (stopped()) return;
            ram[i].replace(i+1);
            if ((i+1)%64 == 0 || i+1 == ram.size())
                log.write("ALLOCATED ram_MiB=%u requested_MiB=%u", (i+1)*chunkMiB, cfg.ramMiB);
        }
        for (u32 i = 0; i < vram.size(); ++i) {
            pump();
            if (stopped()) return;
            vram[i] = buffer(device, chunkBytes);
            if ((i+1)%64 == 0 || i+1 == vram.size())
                log.write("ALLOCATED buffer_MiB=%u requested_MiB=%u", (i+1)*chunkMiB, cfg.mib);
        }
    }
    void start() { worker = std::thread(&Streaming::run, this); }
    bool stopRequested() const { return quit.load(); }
    u64 verified() const { return checked.load(); }
    void progress(Log& log) const {
        const u64 count = verified();
        // Sample the timelines in reverse dependency order. More work may
        // finish during the snapshot, including before the CPU logs it.
        const u64 received = downloads.completed();
        const u64 transformed = compute.completed();
        const u64 uploaded = uploads.completed();
        log.write("STREAM_PROGRESS submitted=%llu checked=%llu roundtrip_MiB=%llu "
                  "ram_replacements=%llu gpu_replacements=%llu "
                  "upload_fence=%llu compute_fence=%llu download_fence=%llu",
                  submitted.load(), count, count*chunkMiB, ramReplaced.load(), vramReplaced.load(),
                  uploaded, transformed, received);
    }
    bool finish(Log& log) {
        join();
        progress(log);
        if (mismatch[0]) log.write("%s", mismatch);
        if (error) std::rethrow_exception(error);
        return !mismatch[0];
    }
};
