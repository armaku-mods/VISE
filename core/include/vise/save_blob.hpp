#pragma once

// One blob of our own in the title's story saves.
//
// A story save is an XGameSave container `SARC<nnnn>` whose blobs the title
// reads by name ("Save Game Data", "Save Game Header"); it ignores and keeps
// any other blob. The title reaches the game save API through the runtime:
// LoadLibraryExA("xgameruntime.dll") and GetProcAddress("QueryApiImpl") from
// its import table, then one object per (provider, interface id) whose method
// table follows the public API. We take the object the same way and wrap
// seven of its slots: on each update of a story save we write our blob (or
// delete it when we hold none), and when the title reads a story save's data
// we read our blob from the same container and start a new generation.
//
// The script side holds the payload: it reads the current generation and
// payload, and may replace the payload only for the generation it has seen,
// so a load that happened meanwhile is never overwritten by older data.

#include <cstddef>
#include <cstdint>
#include <string>

namespace vise::core {

using SaveBlobLog = void (*)(bool warn, const char* line);

inline constexpr std::size_t save_blob_max_bytes = 4096u;

// Finds the runtime through the title's imports and wraps the slots. Returns
// nullptr on success, else why not (nothing installed).
const char* install_save_blob(std::uint64_t image_base, SaveBlobLog log) noexcept;

bool save_blob_installed() noexcept;

// Generation 0 until the first story save is read. `present` is false when
// the loaded save had no blob of ours (and nothing was set since).
std::uint64_t save_blob_current(std::string& data, bool& present);

// False when `generation` is not the current one or `size` is too large.
bool save_blob_set(std::uint64_t generation, const void* data, std::size_t size);

} // namespace vise::core
