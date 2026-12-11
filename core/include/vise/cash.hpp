#pragma once

// VISE::_ADD_CASH: adds to (or takes from) one of the local player's money
// buckets and returns the new balance.
//
// Lua:
//   local ok, balance = vise.native.call("VISE::_ADD_CASH", "u32,i64->i64", pathset, delta)
//   pathset  the bucket: 0x96F2DE61 wallet (PATHSET_PLAYER_CURRENCY),
//            0x545AA73A bank (PATHSET_PLAYER_CURRENCY_BANK),
//            0xA1768710 stash (PATHSET_PLAYER_CURRENCY_STASH)
//   delta    the amount to add; negative takes money, 0 only reads
//   returns  the new balance (clamped to 0..999,999,999), or -1 when the
//            bucket or the player's inventory is not there
//
// 1.0.2.1 has no MONEY:: natives: money is the inventory item CURRENCY_CASH
// (0x7C407083) with an int64 quantity at +0x18, one per bucket. The item is
// found the way vise-menu's wallet editor finds it (local player inventory,
// item definition of the bucket, the inventory's for-each with its find-first
// callback) and its quantity is written.
//
// The money display (HUD, map, wheel menu) shows the HUD script's own copy of
// the wallet and bank totals: two int32 script fields, bank right after
// wallet, which the script moves only by the game's own bookings and fills
// afresh on a save load or a shop visit, notifying the UI each time. VISE
// notes the fields scripts notify; the one holding the bank total with the
// wallet total 4 bytes before it is the money field. After a booking both
// fields get the new totals and the UI is notified, as the script does. After a
// save load the script registers its data object instead of notifying, so the
// data of registered objects is searched for the pair when no noted field
// holds it. When nothing matches the totals exactly nothing is written.

#include <vise.h>
#include <vise/native_registry.hpp>

#include <cstdint>

namespace vise::core {

inline constexpr uint64_t cash_native_hash = 0x5649534543415331ull; // "VISECAS1"
inline constexpr const char* cash_native_name = "VISE::_ADD_CASH";
inline constexpr uint32_t cash_native_args = 2u; // pathset, delta

using CashLog = void (*)(bool warn, const char* line);
using CashNotifyField = bool (*)(uint64_t field) noexcept;

struct CashNative {
    uintptr_t image_base = 0u;
    CashNotifyField notify_field = nullptr;
    CashLog log = nullptr;
};


// Null when the game's code at the functions used is what 1.0.2.1 has there;
// else why the native is not offered.
const char* cash_check_code(uintptr_t image_base) noexcept;

vise_status_t cash_native(void* user, NativeCallContext& ctx) noexcept;

} // namespace vise::core
