#pragma once

// The script VM's handle pools and the assert at their teardown (1.0.2.1).
//
// The VM keeps a table of small fixed-size pools (game_scarlett_master.exe
// table at +0x98C16F0, count at +0x98C16EC, five pools sized from the game's
// config) whose slots the collector scans as roots. Loading a save shuts the
// VM down: +0x3DE0510 runs +0x3DDE870 on every pool, which asserts (int3 at
// +0x3DDE8AD) when a slot is still taken, after it cleared the slot bitmap,
// and then frees the pool as usual. A slot that something outside the VM's
// own frames took and never gave back crashes the game on the next load.
//
// The guard steps over that one int3 (a vectored handler matching its exact
// address and bytes) and logs the pool. A sampler thread logs each pool's
// taken slots whenever they change, so the log shows what takes them, and
// the last sample names the slots that were still taken at the load.

#include <cstdint>

namespace vise::core {

using PoolGuardLog = void (*)(bool warn, const char* line);

// Checks the game's bytes at the assert and at the teardown loop, then
// installs the handler and starts the sampler. Returns nullptr on success,
// else why not (nothing installed).
const char* install_script_pool_guard(std::uint64_t image_base,
                                      std::uint32_t image_size,
                                      PoolGuardLog log) noexcept;

} // namespace vise::core
