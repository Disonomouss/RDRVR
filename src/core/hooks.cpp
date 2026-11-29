#include "core/hooks.h"

#include <windows.h>

#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>

#include <safetyhook.hpp>

#include "core/log.h"

namespace rdrvr::hooks {
namespace {

struct Entry {
    const char* name;
    void* target;
    safetyhook::InlineHook hook;
};

std::mutex g_mutex;
std::deque<Entry> g_entries;  // deque: stable addresses, hooks are never moved after install
bool g_refuse_shared = false;  // ([Debug] PixCapturer, set at startup before any install)

void describe_address(void* p, char* out, size_t len) {
    HMODULE mod = nullptr;
    char path[MAX_PATH] = "?";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           static_cast<LPCSTR>(p), &mod) &&
        mod) {
        GetModuleFileNameA(mod, path, MAX_PATH);
        const char* base = std::strrchr(path, '\\');
        std::snprintf(out, len, "%s+%#llx", base ? base + 1 : path,
                      static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(p) - reinterpret_cast<uintptr_t>(mod)));
    } else {
        std::snprintf(out, len, "%p", p);
    }
}

}  // namespace

bool install(const char* name, void* target, void* detour, void** original) {
    char where[160];
    describe_address(target, where, sizeof(where));
    if (!target) {
        log::error("[hook] %s: no target", name);
        return false;
    }
    if (g_refuse_shared) {
        std::lock_guard lock(g_mutex);
        for (const Entry& e : g_entries)
            if (e.target == target) {
                log::error("[hook] %s at %s: REFUSED, the target is already hooked as %s (one function behind two slots: PIX's wrappers?)", name,
                           where, e.name);
                return false;
            }
    }
    auto created = safetyhook::InlineHook::create(target, detour, safetyhook::InlineHook::StartDisabled);
    if (!created) {
        log::error("[hook] %s at %s: create failed (error type %d)", name, where, static_cast<int>(created.error().type));
        return false;
    }
    std::lock_guard lock(g_mutex);
    g_entries.push_back({name, target, std::move(*created)});
    Entry& e = g_entries.back();
    *original = e.hook.original<void*>();
    if (auto enabled = e.hook.enable(); !enabled) {
        log::error("[hook] %s at %s: enable failed (error type %d)", name, where, static_cast<int>(enabled.error().type));
        *original = nullptr;
        g_entries.pop_back();
        return false;
    }
    log::info("[hook] %s installed at %s", name, where);
    return true;
}

namespace {

// `name`'s RVA in the export table of the image mapped at `base` (image layout); 0: not found, forwarded, or outside the
// image (*outside true: the table names a place outside the module: a patched table)
DWORD export_rva(const uint8_t* base, const char* name, bool* outside) {
    *outside = false;
    DWORD out = 0;
    __try {
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) return 0;
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) return 0;
        const IMAGE_DATA_DIRECTORY& dd = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
        const DWORD size_img = nt->OptionalHeader.SizeOfImage;
        if (!dd.VirtualAddress || !dd.Size || dd.VirtualAddress >= size_img) return 0;
        const auto* ex = reinterpret_cast<const IMAGE_EXPORT_DIRECTORY*>(base + dd.VirtualAddress);
        const auto* names = reinterpret_cast<const DWORD*>(base + ex->AddressOfNames);
        const auto* ords = reinterpret_cast<const WORD*>(base + ex->AddressOfNameOrdinals);
        const auto* funcs = reinterpret_cast<const DWORD*>(base + ex->AddressOfFunctions);
        for (DWORD i = 0; i < ex->NumberOfNames; ++i) {
            if (names[i] >= size_img || std::strcmp(reinterpret_cast<const char*>(base + names[i]), name) != 0) continue;
            if (ords[i] >= ex->NumberOfFunctions) break;
            const DWORD rva = funcs[ords[i]];
            const bool forwarded = rva >= dd.VirtualAddress && rva < dd.VirtualAddress + dd.Size;  // "dll.name" text
            if (rva >= size_img) *outside = true;
            else if (rva && !forwarded) out = rva;
            break;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out = 0;
    }
    return out;
}

// the RVA from the module's file on disk, mapped apart as an image (no one in this process has patched it; (the review)
// not LoadLibraryEx's data-file load: for a module already loaded it hands back the loaded one)
DWORD export_rva_on_disk(HMODULE module, const char* name) {
    wchar_t path[MAX_PATH];
    const DWORD n = GetModuleFileNameW(module, path, MAX_PATH);
    if (!n || n >= MAX_PATH) return 0;
    HANDLE file = CreateFileW(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) return 0;
    DWORD rva = 0;
    if (HANDLE map = CreateFileMappingW(file, nullptr, PAGE_READONLY | SEC_IMAGE_NO_EXECUTE, 0, 0, nullptr)) {
        if (const void* view = MapViewOfFile(map, FILE_MAP_READ, 0, 0, 0)) {
            bool outside = false;
            rva = export_rva(static_cast<const uint8_t*>(view), name, &outside);
            UnmapViewOfFile(view);
        }
        CloseHandle(map);
    }
    CloseHandle(file);
    return rva;
}

}  // namespace

void* module_export(void* module, const char* name) {
    auto* base = static_cast<uint8_t*>(module);
    HMODULE const hm = static_cast<HMODULE>(module);
    void* const asked = module ? reinterpret_cast<void*>(GetProcAddress(hm, name)) : nullptr;
    if (!base || !name) return asked;
    bool outside = false;
    DWORD rva = export_rva(base, name, &outside);
    const char* how = "GetProcAddress answered";
    if (outside) {  // (the review) the table itself patched to point elsewhere: the file's own entry
        rva = export_rva_on_disk(hm, name);
        how = "the module's export table points to";
        if (!rva) {
            char a[160];
            describe_address(asked, a, sizeof(a));
            log::warn("[hook] %s: the module's export table points outside it (%s: an overlay?) and its file could not be read: that "
                      "is used", name, a);
        }
    }
    if (!rva) return asked;
    void* const own = base + rva;
    if (own != asked || outside) {
        char a[160], o[160];
        describe_address(asked, a, sizeof(a));
        describe_address(own, o, sizeof(o));
        log::warn("[hook] %s: %s %s (another program's wrapper: an overlay?); the module's own %s is used instead", name, how, a, o);
    }
    return own;
}

void set_refuse_shared(bool on) { g_refuse_shared = on; }

void describe_target(void* target, char* out, size_t len) { describe_address(target, out, len); }

const char* hooked_name(void* target) {
    std::lock_guard lock(g_mutex);
    for (const Entry& e : g_entries)
        if (e.target == target) return e.name;
    return nullptr;
}

int count() {
    std::lock_guard lock(g_mutex);
    return static_cast<int>(g_entries.size());
}

void describe(char* out, size_t out_len) {
    std::lock_guard lock(g_mutex);
    size_t used = 0;
    out[0] = 0;
    for (const Entry& e : g_entries) {
        int n = std::snprintf(out + used, out_len - used, "%s%s", used ? "," : "", e.name);
        if (n < 0 || static_cast<size_t>(n) >= out_len - used) break;
        used += static_cast<size_t>(n);
    }
}

}  // namespace rdrvr::hooks
