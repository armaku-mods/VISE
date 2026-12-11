#include <vise/save_blob.hpp>

#include <windows.h>
#include <intrin.h>

#include <array>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

namespace vise::core {

namespace {

using HR = long;

// The game save provider and the interface id the 1.0.2.1 title asks for.
constexpr GUID provider_id = {0x704c3f58u, 0xe629u, 0x4cc2u,
                              {0xb1, 0x97, 0x30, 0x51, 0x1b, 0x99, 0x6f, 0xe2}};
constexpr GUID interface_id = {0x1bfff3afu, 0xf14au, 0x40a3u,
                               {0x8e, 0x35, 0x9a, 0xda, 0x90, 0x65, 0x93, 0xf9}};

constexpr std::size_t slot_create_container = 0x80u / 8u;
constexpr std::size_t slot_close_container = 0x88u / 8u;
constexpr std::size_t slot_read_blobs = 0xA0u / 8u;
constexpr std::size_t slot_read_async = 0xA8u / 8u;
constexpr std::size_t slot_create_update = 0xB8u / 8u;
constexpr std::size_t slot_close_update = 0xC0u / 8u;
constexpr std::size_t slot_write_blob = 0xC8u / 8u;
constexpr std::size_t slot_delete_blob = 0xD0u / 8u;
constexpr std::size_t slot_submit_async = 0xE0u / 8u;

constexpr char blob_name[] = "Ober Stats";
constexpr char data_blob[] = "Save Game Data";
constexpr char story_prefix[] = "SARC";
// The public API's blob entry: name, size (u32), data.
constexpr std::size_t blob_entry = 24u;
// A read right after our own submit of the same save is the title checking
// what it wrote, not a load.
constexpr ULONGLONG own_write_ms = 10000u;
// The first load after the game starts reads the same save up to three times
// (the last one ~20 s on); the same bytes again this soon are the same load.
constexpr ULONGLONG same_load_ms = 60000u;

using CreateContainerFn = HR(__stdcall*)(void*, void*, const char*, void**);
using CloseFn = void(__stdcall*)(void*, void*);
using ReadBlobsFn = HR(__stdcall*)(void*, void*, const char* const*, std::uint32_t*,
                                   std::size_t, std::uint8_t*);
using ReadAsyncFn = HR(__stdcall*)(void*, void*, const char* const*, std::uint32_t, void*);
using CreateUpdateFn = HR(__stdcall*)(void*, void*, const char*, void**);
using WriteBlobFn = HR(__stdcall*)(void*, void*, const char*, const std::uint8_t*,
                                   std::size_t);
using DeleteBlobFn = HR(__stdcall*)(void*, void*, const char*);
using SubmitAsyncFn = HR(__stdcall*)(void*, void*, void*);
using LoadLibraryExAFn = void*(__stdcall*)(const char*, void*, DWORD);
using GetProcAddressFn = void*(__stdcall*)(void*, const char*);
using QueryApiImplFn = HR(__stdcall*)(const GUID*, const GUID*, void**);

CreateContainerFn g_create_container = nullptr;
CloseFn g_close_container = nullptr;
ReadBlobsFn g_read_blobs = nullptr;
ReadAsyncFn g_read_async = nullptr;
CreateUpdateFn g_create_update = nullptr;
CloseFn g_close_update = nullptr;
WriteBlobFn g_write_blob = nullptr;
DeleteBlobFn g_delete_blob = nullptr;
SubmitAsyncFn g_submit_async = nullptr;

SaveBlobLog g_log = nullptr;
std::uint64_t g_image_base = 0u;
std::atomic<bool> g_installed{false};

std::mutex g_mutex;
std::unordered_map<void*, std::string> g_containers;
std::unordered_map<void*, std::string> g_updates;
std::uint64_t g_generation = 0u;
std::string g_data;
bool g_present = false;
std::string g_last_written;
ULONGLONG g_last_written_at = 0u;
std::string g_last_read_name;
std::string g_last_read;
bool g_last_read_present = false;
ULONGLONG g_last_read_at = 0u;

void logf(bool warn, const char* format, ...)
{
    if (!g_log)
        return;
    char line[256];
    va_list args;
    va_start(args, format);
    std::vsnprintf(line, sizeof(line), format, args);
    va_end(args);
    g_log(warn, line);
}

bool is_story(const std::string& name)
{
    return name.rfind(story_prefix, 0) == 0;
}

std::string container_name(void* container)
{
    std::lock_guard lock(g_mutex);
    const auto it = g_containers.find(container);
    return it == g_containers.end() ? std::string{} : it->second;
}

bool reads_data(const char* const* names, std::uint32_t count)
{
    if (!names || count == 0u)
        return true;
    for (std::uint32_t i = 0; i < count; ++i) {
        if (names[i] && std::strcmp(names[i], data_blob) == 0)
            return true;
    }
    return false;
}

// Reads our blob from the container the title just read a story save from.
void on_story_read(void* self, void* container, const std::string& name, const char* how,
                   void* caller)
{
    std::vector<std::uint8_t> buffer(save_blob_max_bytes + 256u);
    const char* names[] = {blob_name};
    std::uint32_t count = 1u;
    const HR hr = g_read_blobs(self, container, names, &count, buffer.size(), buffer.data());
    std::string data;
    bool present = false;
    if (hr >= 0 && count == 1u) {
        std::uint32_t size = 0u;
        const std::uint8_t* at = nullptr;
        std::memcpy(&size, buffer.data() + 8u, sizeof(size));
        std::memcpy(&at, buffer.data() + 16u, sizeof(at));
        if (at && size <= save_blob_max_bytes) {
            data.assign(reinterpret_cast<const char*>(at), size);
            present = true;
        }
    }

    const ULONGLONG now = GetTickCount64();
    const auto from = reinterpret_cast<std::uint64_t>(caller);
    logf(false, "save blob: %s read by the title (%s, caller +0x%llX)", name.c_str(), how,
         static_cast<unsigned long long>(from >= g_image_base ? from - g_image_base : from));
    std::lock_guard lock(g_mutex);
    const bool same_load = name == g_last_read_name && present == g_last_read_present &&
                           data == g_last_read && now - g_last_read_at < same_load_ms;
    g_last_read_name = name;
    g_last_read = data;
    g_last_read_present = present;
    g_last_read_at = now;
    if (same_load) {
        logf(false, "save blob: %s read again within the same load, no new generation", name.c_str());
        return;
    }
    if (present && data == g_last_written &&
        GetTickCount64() - g_last_written_at < own_write_ms) {
        logf(false, "save blob: %s read back after our write (%zu bytes), no new generation",
             name.c_str(), data.size());
        return;
    }
    ++g_generation;
    g_data = std::move(data);
    g_present = present;
    if (present) {
        logf(false, "save blob: %s loaded, generation %llu, %zu bytes", name.c_str(),
             static_cast<unsigned long long>(g_generation), g_data.size());
    } else {
        logf(false, "save blob: %s loaded, generation %llu, none (hr 0x%08lX)", name.c_str(),
             static_cast<unsigned long long>(g_generation), static_cast<unsigned long>(hr));
    }
}

HR __stdcall create_container(void* self, void* provider, const char* name, void** out)
{
    const HR hr = g_create_container(self, provider, name, out);
    if (hr >= 0 && out && *out && name) {
        std::lock_guard lock(g_mutex);
        g_containers[*out] = name;
    }
    return hr;
}

void __stdcall close_container(void* self, void* container)
{
    {
        std::lock_guard lock(g_mutex);
        g_containers.erase(container);
    }
    g_close_container(self, container);
}

HR __stdcall read_blobs(void* self, void* container, const char* const* names,
                        std::uint32_t* count, std::size_t size, std::uint8_t* out)
{
    const std::uint32_t wanted = count ? *count : 0u;
    const HR hr = g_read_blobs(self, container, names, count, size, out);
    if (hr >= 0 && reads_data(names, wanted)) {
        const std::string name = container_name(container);
        if (is_story(name))
            on_story_read(self, container, name, "read_blobs", _ReturnAddress());
    }
    return hr;
}

HR __stdcall read_async(void* self, void* container, const char* const* names,
                        std::uint32_t count, void* block)
{
    const HR hr = g_read_async(self, container, names, count, block);
    if (hr >= 0 && reads_data(names, count)) {
        const std::string name = container_name(container);
        if (is_story(name))
            on_story_read(self, container, name, "read_async", _ReturnAddress());
    }
    return hr;
}

HR __stdcall create_update(void* self, void* container, const char* display, void** out)
{
    const HR hr = g_create_update(self, container, display, out);
    if (hr >= 0 && out && *out) {
        std::lock_guard lock(g_mutex);
        const auto it = g_containers.find(container);
        if (it != g_containers.end())
            g_updates[*out] = it->second;
    }
    return hr;
}

void __stdcall close_update(void* self, void* update)
{
    {
        std::lock_guard lock(g_mutex);
        g_updates.erase(update);
    }
    g_close_update(self, update);
}

HR __stdcall submit_async(void* self, void* update, void* block)
{
    std::string name;
    std::string data;
    bool present = false;
    {
        std::lock_guard lock(g_mutex);
        const auto it = g_updates.find(update);
        if (it != g_updates.end())
            name = it->second;
        data = g_data;
        present = g_present;
    }
    if (is_story(name)) {
        HR hr = 0;
        if (present) {
            hr = g_write_blob(self, update, blob_name,
                              reinterpret_cast<const std::uint8_t*>(data.data()), data.size());
        } else {
            hr = g_delete_blob(self, update, blob_name);
        }
        if (hr >= 0 && present) {
            std::lock_guard lock(g_mutex);
            g_last_written = data;
            g_last_written_at = GetTickCount64();
        }
        logf(hr < 0, "save blob: %s saved, %s (hr 0x%08lX)", name.c_str(),
             present ? (std::to_string(data.size()) + " bytes").c_str() : "none",
             static_cast<unsigned long>(hr));
    }
    return g_submit_async(self, update, block);
}

// The table is the runtime's and stays for the process's life; the slots are
// never put back.
bool swap_slot(void** vtable, std::size_t slot, void* detour)
{
    DWORD old_protect = 0;
    if (!VirtualProtect(&vtable[slot], sizeof(void*), PAGE_READWRITE, &old_protect))
        return false;
    InterlockedExchangePointer(&vtable[slot], detour);
    DWORD ignored = 0;
    (void)VirtualProtect(&vtable[slot], sizeof(void*), old_protect, &ignored);
    return true;
}

bool plausible(const IMAGE_IMPORT_DESCRIPTOR& d, std::uint32_t image_size)
{
    return d.Name != 0u && d.Name < image_size && d.OriginalFirstThunk != 0u &&
           d.OriginalFirstThunk < image_size && d.FirstThunk != 0u && d.FirstThunk < image_size;
}

void* find_in_descriptor(const std::uint8_t* base, std::uint32_t image_size,
                         const IMAGE_IMPORT_DESCRIPTOR& desc, const char* function)
{
    const auto* names = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + desc.OriginalFirstThunk);
    const auto* bound = reinterpret_cast<const IMAGE_THUNK_DATA64*>(base + desc.FirstThunk);
    for (; names->u1.AddressOfData != 0u; ++names, ++bound) {
        if (IMAGE_SNAP_BY_ORDINAL64(names->u1.Ordinal) || names->u1.AddressOfData >= image_size)
            continue;
        const auto* by_name =
            reinterpret_cast<const IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
        if (std::strcmp(reinterpret_cast<const char*>(by_name->Name), function) == 0)
            return reinterpret_cast<void*>(static_cast<uintptr_t>(bound->u1.Function));
    }
    return nullptr;
}

// The bound address of an import by name, from the title's import table.
// larp maps the title with its import directory pointing at the table's
// empty terminator (it binds the slots itself), so an empty directory is
// read backwards from there.
void* find_import(std::uint64_t image_base, const char* function)
{
    const auto* base = reinterpret_cast<const std::uint8_t*>(static_cast<uintptr_t>(image_base));
    const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic != IMAGE_DOS_SIGNATURE)
        return nullptr;
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE)
        return nullptr;
    const std::uint32_t image_size = nt->OptionalHeader.SizeOfImage;
    const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (dir.VirtualAddress == 0u || dir.VirtualAddress >= image_size)
        return nullptr;
    const auto* first = reinterpret_cast<const IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress);
    if (first->Name != 0u) {
        for (const auto* desc = first; plausible(*desc, image_size); ++desc) {
            if (void* found = find_in_descriptor(base, image_size, *desc, function))
                return found;
        }
        return nullptr;
    }
    constexpr std::uint32_t max_descriptors = 1024u;
    for (std::uint32_t i = 1u; i <= max_descriptors &&
                               i * sizeof(IMAGE_IMPORT_DESCRIPTOR) <= dir.VirtualAddress;
         ++i) {
        const auto& desc = first[-static_cast<std::ptrdiff_t>(i)];
        if (!plausible(desc, image_size))
            break;
        if (void* found = find_in_descriptor(base, image_size, desc, function))
            return found;
    }
    return nullptr;
}

} // namespace

const char* install_save_blob(std::uint64_t image_base, SaveBlobLog log) noexcept
{
    if (g_installed.load())
        return "already installed";
    g_log = log;
    g_image_base = image_base;
    const auto load = reinterpret_cast<LoadLibraryExAFn>(find_import(image_base, "LoadLibraryExA"));
    const auto proc = reinterpret_cast<GetProcAddressFn>(find_import(image_base, "GetProcAddress"));
    if (!load || !proc)
        return "LoadLibraryExA/GetProcAddress not in the title's imports";
    void* runtime = load("xgameruntime.dll", nullptr, 0u);
    if (!runtime)
        return "xgameruntime.dll did not load through the title's loader";
    const auto query = reinterpret_cast<QueryApiImplFn>(proc(runtime, "QueryApiImpl"));
    if (!query)
        return "QueryApiImpl not found";
    void* object = nullptr;
    if (query(&provider_id, &interface_id, &object) < 0 || !object)
        return "the runtime has no game save object for this interface id";
    void** vtable = *reinterpret_cast<void***>(object);
    if (!vtable || !vtable[slot_write_blob] || !vtable[slot_delete_blob])
        return "game save method table incomplete";
    g_write_blob = reinterpret_cast<WriteBlobFn>(vtable[slot_write_blob]);
    g_delete_blob = reinterpret_cast<DeleteBlobFn>(vtable[slot_delete_blob]);
    // Originals are set before each slot swaps, as the detours call them.
    g_create_container = reinterpret_cast<CreateContainerFn>(vtable[slot_create_container]);
    g_close_container = reinterpret_cast<CloseFn>(vtable[slot_close_container]);
    g_read_blobs = reinterpret_cast<ReadBlobsFn>(vtable[slot_read_blobs]);
    g_read_async = reinterpret_cast<ReadAsyncFn>(vtable[slot_read_async]);
    g_create_update = reinterpret_cast<CreateUpdateFn>(vtable[slot_create_update]);
    g_close_update = reinterpret_cast<CloseFn>(vtable[slot_close_update]);
    g_submit_async = reinterpret_cast<SubmitAsyncFn>(vtable[slot_submit_async]);

    const std::array<std::pair<std::size_t, void*>, 7> slots = {{
        {slot_create_container, reinterpret_cast<void*>(&create_container)},
        {slot_close_container, reinterpret_cast<void*>(&close_container)},
        {slot_create_update, reinterpret_cast<void*>(&create_update)},
        {slot_close_update, reinterpret_cast<void*>(&close_update)},
        {slot_read_blobs, reinterpret_cast<void*>(&read_blobs)},
        {slot_read_async, reinterpret_cast<void*>(&read_async)},
        {slot_submit_async, reinterpret_cast<void*>(&submit_async)},
    }};
    std::size_t swapped = 0;
    for (; swapped < slots.size(); ++swapped) {
        if (!swap_slot(vtable, slots[swapped].first, slots[swapped].second))
            break;
    }
    if (swapped != slots.size()) {
        const std::array<void*, 7> originals = {
            reinterpret_cast<void*>(g_create_container), reinterpret_cast<void*>(g_close_container),
            reinterpret_cast<void*>(g_create_update), reinterpret_cast<void*>(g_close_update),
            reinterpret_cast<void*>(g_read_blobs), reinterpret_cast<void*>(g_read_async),
            reinterpret_cast<void*>(g_submit_async)};
        for (std::size_t i = 0; i < swapped; ++i)
            (void)swap_slot(vtable, slots[i].first, originals[i]);
        return "a game save slot could not be swapped";
    }
    g_installed.store(true);
    return nullptr;
}

bool save_blob_installed() noexcept
{
    return g_installed.load();
}

std::uint64_t save_blob_current(std::string& data, bool& present)
{
    std::lock_guard lock(g_mutex);
    data = g_data;
    present = g_present;
    return g_generation;
}

bool save_blob_set(std::uint64_t generation, const void* data, std::size_t size)
{
    if (size > save_blob_max_bytes || (!data && size != 0u))
        return false;
    std::lock_guard lock(g_mutex);
    if (generation != g_generation)
        return false;
    if (size == 0u)
        g_data.clear();
    else
        g_data.assign(static_cast<const char*>(data), size);
    g_present = true;
    return true;
}

} // namespace vise::core
