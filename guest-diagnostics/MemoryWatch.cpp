#include "diagnostics.h"

using namespace diag;
namespace {
constexpr u32 seed = 0x92d68ca3;
constexpr u32 wordsPerPage = 4096 / sizeof(u32);

// Independently derive the value for every address. No reference buffer can
// be corrupted along with the data. Reserve 1 for the observed signature.
u32 expected(u32 index) {
    u32 v = index ^ seed;
    v ^= v >> 16;
    v *= 0x7feb352du;
    v ^= v >> 15;
    v *= 0x846ca68bu;
    v ^= v >> 16;
    return v == 1 ? 0xdeadbeefu : v;
}

struct Region {
    u32* data;
    explicit Region(size_t bytes) : data(static_cast<u32*>(
        VirtualAlloc(nullptr, bytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE))) {
        if (!data) throw winError("VirtualAlloc");
    }
    ~Region() { VirtualFree(data, 0, MEM_RELEASE); }
    Region(const Region&) = delete;
    Region& operator=(const Region&) = delete;
};

struct Watch {
    Log& log;
    const volatile u32* data;
    u32 words;
    bool selfTest;
    u32 errors = 0, signatures = 0;
    u64 passes = 0;
    void mismatch(u32 i, u32 want, u32 saw) {
        const u32 again = data[i];
        const u32 offset = (i % wordsPerPage) * sizeof(u32);
        const bool signature = offset == 0 && saw == 1;
        ++errors;
        if (signature) ++signatures;
        log.write("%s %s pass=%llu page=%u page_offset=%u byte_index=%llu address=%p "
                  "expected=0x%08X actual=0x%08X reread=0x%08X xor=0x%08X",
                  selfTest ? "SIMULATED" : "CORRUPTION", signature ? "PAGE_START_ONE" : "WORD_MISMATCH",
                  passes + 1, i / wordsPerPage, offset, u64(i) * sizeof(u32),
                  const_cast<const u32*>(data + i), want, saw, again, want ^ saw);
    }
    // Check all page starts first. Skip them in the subsequent full sweep
    // so one persistent fault gets a single record. Never repair the data.
    bool scan() {
        for (u32 i = 0; i < words; i += wordsPerPage) {
            const u32 saw = data[i], want = expected(i);
            if (saw != want) mismatch(i, want, saw);
            if (errors >= 16 || ((i & 0xffffff) == 0 && stopped())) return false;
        }
        for (u32 page = 0; page < words; page += wordsPerPage) {
            if ((page & 0x3ffff) == 0 && stopped()) return false;
            for (u32 i = page + 1; i < page + wordsPerPage; ++i) {
                const u32 saw = data[i], want = expected(i);
                if (saw != want) mismatch(i, want, saw);
                if (errors >= 16) return false;
            }
        }
        ++passes;
        return true;
    }
};

int run(int argc, char** argv, Log& log) {
    u32 mib = 512, seconds = 3600, pause = 250;
    bool self = false;
    for (int i = 1; i < argc; ++i) {
        std::string_view arg = argv[i];
        if (arg == "--mib") mib = number(i, argc, argv, 1, 8192);
        else if (arg == "--seconds") seconds = number(i, argc, argv, 1, 86400);
        else if (arg == "--pause-ms") pause = number(i, argc, argv, 0, 60000);
        else if (arg == "--self-test") self = true;
        else if (arg == "--help") {
            puts("MemoryWatch [--mib 512] [--seconds 3600] [--pause-ms 250] [--self-test]\n"
                 "Checks private RAM. Exit 0 clean, 1 setup error, 2 corruption, 3 stopped.");
            return 0;
        } else throw std::runtime_error("Unknown argument " + std::string(arg));
    }
    if (self) mib = 2;
    log.open(self ? "MemoryWatch-test" : "MemoryWatch");
    SYSTEM_INFO sys{};
    GetSystemInfo(&sys);
    if (sys.dwPageSize != 4096) throw std::runtime_error("Requires 4096-byte system pages");
    const size_t bytes = mib * MiB;
    const u32 words = u32(bytes / sizeof(u32));
    log.write("ALLOCATE MiB=%u pages=%u seconds=%u pause_ms=%u seed=0x%08X %s",
              mib, words / wordsPerPage, seconds, pause, seed, memoryStatus().c_str());
    Region region(bytes);
    Watch watch{log, region.data, words, self};
    for (u32 i = 0; i < words; ++i) {
        if ((i & 0xfffff) == 0 && stopped()) { log.write("STOPPED during initialization"); return 3; }
        region.data[i] = expected(i);
    }
    if (self) {
        if (!watch.scan() || watch.errors) throw std::runtime_error("Self-test clean pass failed");
        region.data[wordsPerPage] = 1;
        region.data[words - 1] ^= 0x80000000u;
    }
    DWORD oldProtect;
    if (!VirtualProtect(region.data, bytes, PAGE_READONLY, &oldProtect))
        throw winError("Protect private memory");
    log.write("READY base=%p page_bytes=4096 read_only=1 %s", region.data, memoryStatus().c_str());
    const u64 start = GetTickCount64(), end = start + 1000ull * seconds;
    u64 next = start;
    do {
        bool complete = watch.scan();
        if (self) {
            if (!complete || watch.errors != 2 || watch.signatures != 1)
                throw std::runtime_error("Self-test missed a simulated fault");
            log.write("SELF_TEST_PASS detected both injected changes");
            return 0;
        }
        if (watch.errors) {
            log.write("FAIL reported=%u page_start_one=%u limit=16 %s",
                      watch.errors, watch.signatures, memoryStatus().c_str());
            return 2;
        }
        if (!complete) break;
        const u64 now = GetTickCount64();
        if (now >= next) {
            log.write("CHECK passes=%llu checked_MiB=%llu errors=0 %s",
                      watch.passes, watch.passes * mib, memoryStatus().c_str());
            next = now + 10000;
        }
        const u64 wake = std::min(end, now + pause);
        while (!stopped()) {
            const u64 t = GetTickCount64();
            if (t >= wake) break;
            Sleep(DWORD(std::min<u64>(wake - t, 100)));
        }
    } while (!stopped() && GetTickCount64() < end);
    const bool interrupted = stopped();
    log.write("%s passes=%llu errors=0", interrupted ? "STOPPED" : "PASS", watch.passes);
    return interrupted ? 3 : 0;
}
}

int main(int argc, char** argv) {
    Log log;
    try { return run(argc, argv, log); }
    catch (const std::exception& e) { log.error(e); return 1; }
}
