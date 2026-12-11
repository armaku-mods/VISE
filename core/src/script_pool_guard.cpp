#include <vise/script_pool_guard.hpp>

#include <vise/fault_guard.hpp>

#include <windows.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace vise::core {

namespace {

constexpr std::uint32_t assert_fn_rva = 0x3DDE870u;
constexpr std::uint32_t int3_rva = 0x3DDE8ADu;
constexpr std::uint32_t teardown_rva = 0x3DE0510u;

// +0x3DDE870 up to and including the int3: count of the bitmap words, the scan
// for a set word, the memset of the bitmap, the int3.
constexpr std::array<std::uint8_t, 0x3E> assert_bytes = {
    0x56, 0x57, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x44, 0x8B, 0x41, 0x28, 0x48, 0x89, 0xCE, 0x48, 0x8D,
    0x59, 0x20, 0x4D, 0x85, 0xC0, 0x74, 0x27, 0x48, 0x8B, 0x0B, 0x31, 0xC0, 0x83, 0x3C, 0x81, 0x00,
    0x75, 0x0A, 0x48, 0xFF, 0xC0, 0x49, 0x39, 0xC0, 0x75, 0xF2, 0xEB, 0x12, 0x83, 0x7E, 0x2C, 0x00,
    0x74, 0x0B, 0x49, 0xC1, 0xE0, 0x02, 0x31, 0xD2, 0xE8, 0xD3, 0x1C, 0x16, 0x02, 0xCC};

// +0x3DE0510: loads the pool count (rip+disp at +8), the table (rip+disp at
// +0x18) and calls +0x3DDE870 for each 0x30-byte pool.
constexpr std::array<std::uint8_t, 0x2C> teardown_bytes = {
    0x56, 0x57, 0x48, 0x83, 0xEC, 0x28, 0x8B, 0x05, 0xD0, 0x11, 0xAE, 0x05, 0x48, 0x85, 0xC0,
    0x74, 0x21, 0x48, 0xC1, 0xE0, 0x04, 0x48, 0x8D, 0x35, 0xC4, 0x11, 0xAE, 0x05, 0x48, 0x8D,
    0x3C, 0x40, 0x48, 0x89, 0xF1, 0xE8, 0x38, 0xE3, 0xFF, 0xFF, 0x48, 0x83, 0xC6, 0x30};

constexpr std::size_t pool_size = 0x30u;
constexpr std::uint32_t max_pools = 8u;
constexpr std::uint32_t max_words = 1u << 14;

#pragma pack(push, 1)
struct Pool {
    std::uint32_t id;
    std::uint32_t slots;
    std::uint32_t stride;
    std::uint32_t align;
    std::uint64_t tag;
    std::uint64_t storage;
    std::uint64_t bitmap;
    std::uint32_t words;
    std::uint32_t owns;
};
#pragma pack(pop)
static_assert(sizeof(Pool) == pool_size);

struct CopyCall {
    void* dst;
    const void* src;
    std::size_t size;
};

void copy_thunk(void* user)
{
    auto& call = *static_cast<CopyCall*>(user);
    std::memcpy(call.dst, call.src, call.size);
}

bool read(void* dst, std::uint64_t src, std::size_t size) noexcept
{
    if (src == 0u)
        return false;
    CopyCall call{dst, reinterpret_cast<const void*>(static_cast<std::uintptr_t>(src)), size};
    return !invoke_guarded(copy_thunk, &call).faulted;
}

struct Sample {
    Pool pool{};
    std::vector<std::uint32_t> bits;
    std::uint32_t taken = 0u;
};

PoolGuardLog g_log = nullptr;
std::uint64_t g_int3 = 0u;
std::uint64_t g_count = 0u;
std::uint64_t g_table = 0u;
std::mutex g_samples_mutex;
std::array<Sample, max_pools> g_samples{};
std::atomic<std::uint32_t> g_sampled_pools{0u};
std::atomic<std::uint32_t> g_asserts{0u};
PVOID g_handler = nullptr;

void say(bool warn, const char* line) noexcept
{
    if (g_log)
        g_log(warn, line);
}

std::uint32_t taken_slots(const std::vector<std::uint32_t>& bits) noexcept
{
    std::uint32_t taken = 0u;
    for (const std::uint32_t word : bits)
        taken += static_cast<std::uint32_t>(std::popcount(word));
    return taken;
}

// The pool that keeps a slot over a load (2 in every crash so far).
constexpr std::uint32_t watched_pool = 2u;
constexpr std::uint32_t max_slot_lines = 8u;

// "<prefix> pool N slot S: <0x30 bytes>", then 0x20 bytes at the pointer the
// slot holds at +8 (the object the handle keeps), when it reads.
void dump_slot(const char* prefix, std::uint32_t index, const Pool& pool, std::uint32_t slot) noexcept
{
    char line[320] = {};
    std::array<std::uint8_t, 0x30> bytes{};
    const std::size_t size = std::min<std::size_t>(bytes.size(), pool.stride);
    const bool ok = pool.stride != 0u &&
                    read(bytes.data(), pool.storage + static_cast<std::uint64_t>(slot) * pool.stride, size);
    int at = std::snprintf(line, sizeof(line), "%s pool %u slot %u:", prefix, index, slot);
    for (std::size_t b = 0u; ok && b < size && at > 0 && at < static_cast<int>(sizeof(line)) - 4; ++b)
        at += std::snprintf(line + at, sizeof(line) - static_cast<std::size_t>(at), "%s%02X",
                            b % 8u == 0u ? " " : "", bytes[b]);
    say(true, line);
    std::uint64_t object = 0u;
    if (!ok || size < 0x10u)
        return;
    std::memcpy(&object, bytes.data() + 8u, sizeof(object));
    std::array<std::uint8_t, 0x20> target{};
    if (object < 0x10000u || !read(target.data(), object, target.size()))
        return;
    at = std::snprintf(line, sizeof(line), "%s pool %u slot %u -> %016llX:", prefix, index, slot,
                       static_cast<unsigned long long>(object));
    for (std::size_t b = 0u; b < target.size() && at > 0 && at < static_cast<int>(sizeof(line)) - 4; ++b)
        at += std::snprintf(line + at, sizeof(line) - static_cast<std::size_t>(at), "%s%02X",
                            b % 8u == 0u ? " " : "", target[b]);
    say(true, line);
}

// Slots of the watched pool taken or given back since the last pass.
void report_watched(const std::vector<std::uint32_t>& before, const Sample& now) noexcept
{
    std::uint32_t lines = 0u;
    std::uint32_t freed = 0u;
    for (std::uint32_t w = 0u; w < now.bits.size(); ++w) {
        const std::uint32_t old = w < before.size() ? before[w] : 0u;
        freed += static_cast<std::uint32_t>(std::popcount(old & ~now.bits[w]));
        std::uint32_t fresh = now.bits[w] & ~old;
        while (fresh != 0u && lines < max_slot_lines) {
            const std::uint32_t bit = static_cast<std::uint32_t>(std::countr_zero(fresh));
            fresh &= fresh - 1u;
            dump_slot("script pool watch: taken", watched_pool, now.pool, w * 32u + bit);
            ++lines;
        }
    }
    if (freed != 0u) {
        char line[96] = {};
        std::snprintf(line, sizeof(line), "script pool watch: pool %u gave back %u slot(s), %u taken",
                      watched_pool, freed, now.taken);
        say(false, line);
    }
}

// One pass: every pool's bitmap; true when a taken count changed.
bool sample_pools(std::array<std::uint32_t, max_pools>& taken, std::uint32_t& pools) noexcept
{
    std::uint32_t count = 0u;
    if (!read(&count, g_count, sizeof(count)))
        return false;
    pools = count < max_pools ? count : max_pools;
    bool changed = pools != g_sampled_pools.load();
    std::lock_guard<std::mutex> guard(g_samples_mutex);
    for (std::uint32_t i = 0u; i < pools; ++i) {
        Sample& sample = g_samples[i];
        Pool pool{};
        if (!read(&pool, g_table + i * pool_size, sizeof(pool)) || pool.words > max_words ||
            pool.bitmap == 0u) {
            taken[i] = 0u;
            continue;
        }
        std::vector<std::uint32_t> bits(pool.words);
        if (!bits.empty() && !read(bits.data(), pool.bitmap, bits.size() * sizeof(std::uint32_t))) {
            taken[i] = 0u;
            continue;
        }
        taken[i] = taken_slots(bits);
        if (taken[i] != sample.taken)
            changed = true;
        std::vector<std::uint32_t> before;
        if (i == watched_pool)
            before = sample.bits;
        sample.pool = pool;
        sample.bits = std::move(bits);
        sample.taken = taken[i];
        if (i == watched_pool && before != sample.bits)
            report_watched(before, sample);
    }
    g_sampled_pools.store(pools);
    return changed;
}

void sampler() noexcept
{
    using namespace std::chrono;
    std::array<std::uint32_t, max_pools> previous{};
    auto last_line = steady_clock::now() - seconds(60);
    bool pending = false;
    for (;;) {
        std::this_thread::sleep_for(seconds(2));
        std::array<std::uint32_t, max_pools> taken{};
        std::uint32_t pools = 0u;
        if (sample_pools(taken, pools) || taken != previous)
            pending = true;
        previous = taken;
        if (!pending || steady_clock::now() - last_line < seconds(10))
            continue;
        char line[256] = {};
        int at = std::snprintf(line, sizeof(line), "script pools (taken/slots):");
        std::lock_guard<std::mutex> guard(g_samples_mutex);
        for (std::uint32_t i = 0u; i < pools && at > 0 && at < static_cast<int>(sizeof(line)); ++i) {
            at += std::snprintf(line + at, sizeof(line) - static_cast<std::size_t>(at), " %u:%u/%u", i,
                                taken[i], g_samples[i].pool.slots);
        }
        say(false, line);
        last_line = steady_clock::now();
        pending = false;
    }
}

// The pool the assert stopped on (rsi), with the slots taken at the last
// sample and the first bytes of each.
void report_assert(std::uint64_t pool_address) noexcept
{
    const std::uint32_t n = g_asserts.fetch_add(1u) + 1u;
    Pool pool{};
    read(&pool, pool_address, sizeof(pool));
    const std::uint64_t index =
        pool_address >= g_table ? (pool_address - g_table) / pool_size : 0xFFFFu;
    char line[320] = {};
    std::snprintf(line, sizeof(line),
                  "script pool guard: load teardown found taken slots in pool %llu (id=0x%08X "
                  "slots=%u stride=0x%X tag=0x%016llX); stepped over the game's assert (%u so far)",
                  static_cast<unsigned long long>(index), pool.id, pool.slots, pool.stride,
                  static_cast<unsigned long long>(pool.tag), n);
    say(true, line);
    std::unique_lock<std::mutex> guard(g_samples_mutex, std::try_to_lock);
    if (!guard.owns_lock() || index >= max_pools)
        return;
    const Sample& sample = g_samples[index];
    std::uint32_t listed = 0u;
    for (std::uint32_t w = 0u; w < sample.bits.size() && listed < 12u; ++w) {
        std::uint32_t word = sample.bits[w];
        while (word != 0u && listed < 12u) {
            const std::uint32_t bit = static_cast<std::uint32_t>(std::countr_zero(word));
            word &= word - 1u;
            dump_slot("script pool guard:", static_cast<std::uint32_t>(index), pool, w * 32u + bit);
            ++listed;
        }
    }
    if (listed == 0u)
        say(true, "script pool guard: the last sample had no taken slot in that pool");
}

LONG CALLBACK on_exception(EXCEPTION_POINTERS* info)
{
    if (info == nullptr || info->ExceptionRecord == nullptr || info->ContextRecord == nullptr)
        return EXCEPTION_CONTINUE_SEARCH;
    const auto* record = info->ExceptionRecord;
    if (record->ExceptionCode != EXCEPTION_BREAKPOINT ||
        reinterpret_cast<std::uint64_t>(record->ExceptionAddress) != g_int3)
        return EXCEPTION_CONTINUE_SEARCH;
    CONTEXT* context = info->ContextRecord;
    if (context->Rip != g_int3 && context->Rip != g_int3 + 1u)
        return EXCEPTION_CONTINUE_SEARCH;
    report_assert(context->Rsi);
    // The int3 is the last instruction of the check; the teardown goes on after it.
    context->Rip = g_int3 + 1u;
    return EXCEPTION_CONTINUE_EXECUTION;
}

std::uint64_t rip_target(std::uint64_t base, std::uint32_t insn_end_rva, const std::uint8_t* disp) noexcept
{
    std::int32_t d = 0;
    std::memcpy(&d, disp, sizeof(d));
    return base + insn_end_rva + static_cast<std::int64_t>(d);
}

} // namespace

const char* install_script_pool_guard(std::uint64_t image_base,
                                      std::uint32_t image_size,
                                      PoolGuardLog log) noexcept
{
    if (g_handler != nullptr)
        return "already installed";
    if (image_base == 0u || image_size <= teardown_rva + teardown_bytes.size())
        return "no game image";
    std::array<std::uint8_t, assert_bytes.size()> seen_assert{};
    std::array<std::uint8_t, teardown_bytes.size()> seen_teardown{};
    if (!read(seen_assert.data(), image_base + assert_fn_rva, seen_assert.size()) ||
        !read(seen_teardown.data(), image_base + teardown_rva, seen_teardown.size()))
        return "the game's code could not be read";
    if (seen_assert != assert_bytes)
        return "the pool assert's bytes differ from 1.0.2.1";
    if (seen_teardown != teardown_bytes)
        return "the pool teardown's bytes differ from 1.0.2.1";
    g_log = log;
    g_int3 = image_base + int3_rva;
    g_count = rip_target(image_base, teardown_rva + 0x0Cu, seen_teardown.data() + 0x08u);
    g_table = rip_target(image_base, teardown_rva + 0x1Cu, seen_teardown.data() + 0x18u);
    g_handler = AddVectoredExceptionHandler(1u, on_exception);
    if (g_handler == nullptr)
        return "AddVectoredExceptionHandler failed";
    try {
        std::thread(sampler).detach();
    } catch (...) {
        say(true, "script pool guard: the sampler thread did not start; the guard runs without it");
    }
    return nullptr;
}

} // namespace vise::core
