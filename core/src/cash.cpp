#include <vise/cash.hpp>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdio>
#include <cstring>

#ifndef NOMINMAX
#  define NOMINMAX
#endif
#include <windows.h>

namespace vise::core {
namespace {

constexpr uintptr_t kRvaLocalPlayerInventory = 0x02EDE700u;
constexpr uintptr_t kRvaItemDefLookup = 0x03338D40u;
constexpr uintptr_t kRvaInventoryForEach = 0x02EB7360u;
constexpr uintptr_t kRvaInventoryFindFirst = 0x02EB7310u;
// (inventory, item name, pathset) -> the summed quantity of the matching items
constexpr uintptr_t kRvaItemQuantitySum = 0x00B1EF00u;
// Script memory: the natives' pointer checks read its base here (sub rcx, [rip + 0x06D44971] at 0x03E89870).
constexpr uintptr_t kRvaScriptMemoryBase = 0x0ABCE1E8u;
constexpr uintptr_t kRvaScriptMemoryCheck = 0x03E89870u;
constexpr std::size_t kScriptMemorySize = 0x1000000u;
// The HUD script's money object: class pointer, then wallet and bank (int32); the class has the type at +0x18.
constexpr uint32_t kMoneyClassType = 0x8DEBFB98u;
constexpr std::size_t kClassType = 0x18u;

constexpr uint32_t kCurrencyCash = 0x7C407083u;
constexpr uint32_t kPathsetWallet = 0x96F2DE61u;
constexpr uint32_t kPathsetBank = 0x545AA73Au;
constexpr int64_t kMaxBalance = 999999999LL;

struct CodeCheck {
    uintptr_t rva;
    std::size_t size;
    unsigned char bytes[8];
};

constexpr CodeCheck kCode[] = {
    {kRvaLocalPlayerInventory, 8, {0x48, 0x8B, 0x05, 0x31, 0x87, 0xC7, 0x07, 0x48}},
    {kRvaItemDefLookup, 8, {0x56, 0x48, 0x8B, 0x05, 0x58, 0xE8, 0x87, 0x07}},
    {kRvaInventoryForEach, 8, {0x41, 0x56, 0x56, 0x57, 0x53, 0x48, 0x81, 0xEC}},
    {kRvaInventoryFindFirst, 8, {0x56, 0x48, 0x83, 0xEC, 0x20, 0x8B, 0x41, 0x08}},
    {kRvaItemQuantitySum, 7, {0x56, 0x57, 0x53, 0x48, 0x81, 0xEC, 0xA0}},
    {kRvaScriptMemoryCheck, 7, {0x48, 0x2B, 0x0D, 0x71, 0x49, 0xD4, 0x06}},
};

std::atomic<uint64_t> g_money_field{0u};

struct InventoryItem {
    uint8_t pad[0x18];
    int64_t quantity;
};
static_assert(offsetof(InventoryItem, quantity) == 0x18);

// The for-each hands every item of the definition to `callback`, which stores
// the first whose name hash matches into *out_item.
struct alignas(16) FindContext {
    InventoryItem** out_item;
    uint32_t key_filter;
    uint32_t name_hash;
    uint8_t pad[0x40];
    bool (*callback)(FindContext*, void*, uint32_t);
    uint64_t pad_tail;
};
static_assert(offsetof(FindContext, name_hash) == 0x0C);
static_assert(offsetof(FindContext, callback) == 0x50);
static_assert(sizeof(FindContext) == 0x60);

InventoryItem* find_cash_item(uintptr_t base, uint32_t pathset) noexcept
{
    InventoryItem* item = nullptr;
#if defined(_MSC_VER)
    __try {
#endif
        const auto local_inventory = reinterpret_cast<void* (*)()>(base + kRvaLocalPlayerInventory);
        const auto item_def = reinterpret_cast<const void* (*)(uint32_t)>(base + kRvaItemDefLookup);
        const auto for_each =
            reinterpret_cast<void (*)(void*, const void*, FindContext*)>(base + kRvaInventoryForEach);
        void* inventory = local_inventory();
        if (!inventory)
            return nullptr;
        const void* def = item_def(pathset);
        if (!def)
            return nullptr;
        FindContext ctx{};
        ctx.out_item = &item;
        ctx.name_hash = kCurrencyCash;
        ctx.callback = reinterpret_cast<decltype(ctx.callback)>(base + kRvaInventoryFindFirst);
        for_each(inventory, def, &ctx);
#if defined(_MSC_VER)
    } __except (1) {
        return nullptr;
    }
#endif
    return item;
}

bool add_to_item(InventoryItem* item, int64_t delta, int64_t& out_balance) noexcept
{
#if defined(_MSC_VER)
    __try {
#endif
        const int64_t current = std::clamp<int64_t>(item->quantity, 0, kMaxBalance);
        int64_t target = 0;
        if (delta > 0)
            target = current > kMaxBalance - delta ? kMaxBalance : current + delta;
        else
            target = current < -delta ? 0 : current + delta;
        if (delta != 0)
            item->quantity = target;
        out_balance = item->quantity;
        return true;
#if defined(_MSC_VER)
    } __except (1) {
        return false;
    }
#endif
}

bool quantity_sum(uintptr_t base, uint32_t pathset, int64_t& out) noexcept
{
#if defined(_MSC_VER)
    __try {
#endif
        const auto local_inventory = reinterpret_cast<void* (*)()>(base + kRvaLocalPlayerInventory);
        const auto sum = reinterpret_cast<int64_t (*)(void*, uint32_t, uint32_t)>(base + kRvaItemQuantitySum);
        void* inventory = local_inventory();
        if (!inventory)
            return false;
        out = sum(inventory, kCurrencyCash, pathset);
        return true;
#if defined(_MSC_VER)
    } __except (1) {
        return false;
    }
#endif
}

bool read_pair(uint64_t field, int32_t& wallet, int32_t& bank) noexcept
{
#if defined(_MSC_VER)
    __try {
#endif
        const auto* cell = reinterpret_cast<const int32_t*>(static_cast<uintptr_t>(field));
        wallet = cell[-1];
        bank = cell[0];
        return true;
#if defined(_MSC_VER)
    } __except (1) {
        return false;
    }
#endif
}

bool write_cell(uint64_t field, int32_t value) noexcept
{
#if defined(_MSC_VER)
    __try {
#endif
        *reinterpret_cast<int32_t*>(static_cast<uintptr_t>(field)) = value;
        return true;
#if defined(_MSC_VER)
    } __except (1) {
        return false;
    }
#endif
}

bool pair_matches(uint64_t field, int64_t wallet, int64_t bank) noexcept
{
    if (field < 4u)
        return false;
    int32_t w = 0, b = 0;
    return read_pair(field, w, b) && w == wallet && b == bank;
}

bool money_header(const int32_t* wallet_cell) noexcept
{
    const auto* klass = *reinterpret_cast<const uint8_t* const*>(reinterpret_cast<const uint8_t*>(wallet_cell) - 8);
    if (reinterpret_cast<uintptr_t>(klass) < 0x10000u)
        return false;
    MEMORY_BASIC_INFORMATION info{};
    if (VirtualQuery(klass + kClassType, &info, sizeof(info)) == 0 || info.State != MEM_COMMIT ||
        (info.Protect & (PAGE_READONLY | PAGE_READWRITE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE)) == 0)
        return false;
    return *reinterpret_cast<const uint32_t*>(klass + kClassType) == kMoneyClassType;
}

// Searches the committed script memory for the money object holding these totals; the bank field, or 0.
uint64_t search_script_memory(uintptr_t base, int32_t wallet, int32_t bank) noexcept
{
#if defined(_MSC_VER)
    __try {
#endif
        const auto start = *reinterpret_cast<const uintptr_t*>(base + kRvaScriptMemoryBase);
        if (start == 0u)
            return 0u;
        uintptr_t at = start;
        const uintptr_t stop = start + kScriptMemorySize;
        while (at < stop) {
            MEMORY_BASIC_INFORMATION info{};
            if (VirtualQuery(reinterpret_cast<const void*>(at), &info, sizeof(info)) == 0)
                break;
            const uintptr_t region_end = std::min<uintptr_t>(
                reinterpret_cast<uintptr_t>(info.BaseAddress) + info.RegionSize, stop);
            if (info.State == MEM_COMMIT && (info.Protect & PAGE_READWRITE) != 0) {
                const auto* cells = reinterpret_cast<const int32_t*>(at);
                const std::size_t count = (region_end - at) / 4u;
                // wallet sits 8-aligned right after the class pointer
                for (std::size_t i = 2u; i + 1u < count; i += 2u) {
                    if (cells[i] == wallet && cells[i + 1u] == bank && money_header(cells + i))
                        return reinterpret_cast<uintptr_t>(cells + i + 1u);
                }
            }
            at = region_end;
        }
#if defined(_MSC_VER)
    } __except (1) {
    }
#endif
    return 0u;
}

// The money display's bank field while it holds both totals; 0 when none does.
uint64_t find_money_field(uintptr_t base, int64_t wallet, int64_t bank) noexcept
{
    const uint64_t last = g_money_field.load(std::memory_order_acquire);
    if (last != 0u && pair_matches(last, wallet, bank))
        return last;
    if (wallet < 0 || bank < 0 || wallet > kMaxBalance || bank > kMaxBalance)
        return 0u;
    const uint64_t field =
        search_script_memory(base, static_cast<int32_t>(wallet), static_cast<int32_t>(bank));
    if (field != 0u)
        g_money_field.store(field, std::memory_order_release);
    return field;
}

void logf(const CashNative& native, bool warn, const char* format, long long a, long long b,
          long long c = 0) noexcept
{
    if (!native.log)
        return;
    char line[160];
    std::snprintf(line, sizeof(line), format, a, b, c);
    native.log(warn, line);
}

// After a booking: puts the new totals into the money display, when its field held the old ones.
void refresh_money_display(const CashNative& native, int64_t wallet_before, int64_t bank_before) noexcept
{
    int64_t wallet = 0, bank = 0;
    if (!quantity_sum(native.image_base, kPathsetWallet, wallet) ||
        !quantity_sum(native.image_base, kPathsetBank, bank))
        return;
    const uint64_t field = find_money_field(native.image_base, wallet_before, bank_before);
    if (field == 0u) {
        logf(native, false, "VISE::_ADD_CASH: money display not refreshed (no field held %lld / %lld)",
             wallet_before, bank_before);
        return;
    }
    bool ok = true;
    if (wallet != wallet_before)
        ok = write_cell(field - 4u, static_cast<int32_t>(wallet)) && native.notify_field &&
             native.notify_field(field - 4u);
    if (ok && bank != bank_before)
        ok = write_cell(field, static_cast<int32_t>(bank)) && native.notify_field &&
             native.notify_field(field);
    if (!ok)
        logf(native, true, "VISE::_ADD_CASH: money display refresh failed (%lld / %lld)", wallet, bank);
}

} // namespace

const char* cash_check_code(uintptr_t image_base) noexcept
{
    if (image_base == 0u)
        return "no image base";
#if defined(_MSC_VER)
    __try {
#endif
        for (const auto& check : kCode) {
            if (std::memcmp(reinterpret_cast<const void*>(image_base + check.rva), check.bytes,
                            check.size) != 0)
                return "the inventory code's bytes differ from 1.0.2.1";
        }
#if defined(_MSC_VER)
    } __except (1) {
        return "the inventory code could not be read";
    }
#endif
    return nullptr;
}

vise_status_t cash_native(void* user, NativeCallContext& ctx) noexcept
{
    const auto& native = *static_cast<const CashNative*>(user);
    if (native.image_base == 0u)
        return VISE_ERR_UNAVAILABLE;
    if (ctx.arg_count < cash_native_args)
        return VISE_ERR_INVALID_ARG;
    const auto pathset = static_cast<uint32_t>(ctx.arg_u64(0));
    const int64_t delta = ctx.arg_i64(1);
    int64_t wallet_before = 0, bank_before = 0;
    const bool shown = delta != 0 && (pathset == kPathsetWallet || pathset == kPathsetBank) &&
                       quantity_sum(native.image_base, kPathsetWallet, wallet_before) &&
                       quantity_sum(native.image_base, kPathsetBank, bank_before);
    InventoryItem* item = find_cash_item(native.image_base, pathset);
    int64_t balance = -1;
    if (item == nullptr || !add_to_item(item, delta, balance))
        balance = -1;
    else if (shown)
        refresh_money_display(native, wallet_before, bank_before);
    ctx.set_return_i64(balance);
    return VISE_OK;
}

} // namespace vise::core
